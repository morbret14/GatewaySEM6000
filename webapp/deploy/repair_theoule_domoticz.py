#!/usr/bin/env python3
"""
Réparation chirurgicale sans perte dans domoticz.db pour un compteur General / kWh (MQTT Auto-Discovery).
- Préserve 100 % de l'historique des jours précédents (Meter_Calendar intact).
- Crée automatiquement une copie de sauvegarde horodatée domoticz.db.bak_YYYYMMDD_HHMMSS.
- Mode --auto-tour-wh : interroge directement l'API locale de la Console Web (127.0.0.1:8090/api/state)
  pour récupérer l'entier Wh exact détenu par la Tour à la seconde présente (zéro décalage de saisie).
- Mode --clamp : plafonne en place les points du jour courant (Value > target_wh -> target_wh) dans Meter
  pour corriger un micro-offset résiduel sans créer de trou dans la courbe 5 minutes de la journée.
- Mode par défaut (sans --clamp) : supprime les points aberrants (pics Value > target_wh) du jour courant.
- Aligne DeviceStatus.sValue en format entier strict '.000' ("Watts;target_wh.000") et LastLevel=0 pendant
  que Domoticz est arrêté, purgeant ainsi m_CounterOffset (CounterHelper en RAM) au redémarrage.
"""

from __future__ import annotations

import argparse
import base64
import json
import shutil
import sqlite3
import subprocess
import sys
import urllib.request
from datetime import datetime
from pathlib import Path
from typing import Dict, Optional

CANDIDATE_DB_PATHS = [
    Path("/home/pi/domoticz/domoticz.db"),
    Path("/opt/domoticz/domoticz.db"),
    Path("/var/lib/domoticz/domoticz.db"),
]


def is_domoticz_running() -> bool:
    try:
        res = subprocess.run(["systemctl", "is-active", "--quiet", "domoticz"], check=False)
        if res.returncode == 0:
            return True
    except FileNotFoundError:
        pass
    try:
        res2 = subprocess.run(["pgrep", "-x", "domoticz"], stdout=subprocess.DEVNULL, check=False)
        return res2.returncode == 0
    except FileNotFoundError:
        return False


def find_domoticz_db(explicit_path: str) -> Path:
    if explicit_path:
        p = Path(explicit_path).expanduser().resolve()
        if not p.exists():
            raise FileNotFoundError(f"Base introuvable : {p}")
        return p
    for cand in CANDIDATE_DB_PATHS:
        if cand.exists():
            return cand
    raise FileNotFoundError(
        "Impossible de localiser automatiquement domoticz.db. Passez --db /chemin/vers/domoticz.db"
    )


def load_local_webapp_env() -> Dict[str, str]:
    here = Path(__file__).resolve().parent
    candidates = [
        here / ".env",
        here.parent / ".env",
        Path("/home/pi/sem6000-web/.env"),
    ]
    env_map: Dict[str, str] = {}
    for p in candidates:
        if p.is_file():
            for raw_line in p.read_text(encoding="utf-8", errors="ignore").splitlines():
                line = raw_line.strip()
                if not line or line.startswith("#") or "=" not in line:
                    continue
                k, v = line.split("=", 1)
                k = k.strip()
                v = v.strip()
                if len(v) >= 2 and ((v[0] == "'" and v[-1] == "'") or (v[0] == '"' and v[-1] == '"')):
                    v = v[1:-1]
                env_map[k] = v
            break
    return env_map


def fetch_live_tour_wh(device_id: str) -> int:
    plug_uid = device_id[:-7] if device_id.endswith("_energy") else device_id
    env_map = load_local_webapp_env()
    port = env_map.get("SEM_HTTP_PORT", "8090") or "8090"
    user = env_map.get("SEM_WEB_USER", "admin") or "admin"
    pwd = env_map.get("SEM_WEB_PASSWORD", "")

    url = f"http://127.0.0.1:{port}/api/state"
    req = urllib.request.Request(url, method="GET")
    if pwd:
        token = base64.b64encode(f"{user}:{pwd}".encode("utf-8")).decode("ascii")
        req.add_header("Authorization", f"Basic {token}")

    with urllib.request.urlopen(req, timeout=5.0) as resp:
        payload = json.loads(resp.read().decode("utf-8"))

    mirror = (payload.get("energy_mirrors") or {}).get(plug_uid) or {}
    mirror_wh: Optional[int] = mirror.get("perpetual_wh")
    tele_wh: Optional[int] = None
    for p in payload.get("plugs") or []:
        if p.get("plug_uid") == plug_uid:
            lt = p.get("live_telemetry") or {}
            if lt.get("energy_wh") is not None:
                tele_wh = int(lt["energy_wh"])
            break

    chosen = int(mirror_wh) if mirror_wh is not None else tele_wh
    if chosen is None:
        raise RuntimeError(
            f"Impossible de trouver l'index live de '{plug_uid}' via {url}. Utilisez --wh <VALEUR>."
        )

    print(
        f"📡 Index Tour temps réel lu sur Console Web ({plug_uid}) : "
        f"{chosen} Wh (mirror={mirror_wh} Wh, live_telemetry={tele_wh} Wh, tour={mirror.get('updated_by_tower', '?')})"
    )
    return chosen


def main() -> int:
    parser = argparse.ArgumentParser(description="Réparation sans perte d'un compteur kWh SEM6000 dans Domoticz.")
    parser.add_argument(
        "--device-id",
        default="sem_plug_94a9a81a370c_energy",
        help="DeviceID MQTT Auto-Discovery dans DeviceStatus (défaut: Théoule sem_plug_94a9a81a370c_energy)",
    )
    parser.add_argument(
        "--wh",
        type=int,
        default=None,
        help="Nouvel index exact en Wh (ex: 3830 pour 3.830 kWh). Optionnel si --auto-tour-wh est activé.",
    )
    parser.add_argument(
        "--auto-tour-wh",
        action="store_true",
        help="Lit automatiquement l'index Wh temps réel de la Tour auprès de la Console Web locale (127.0.0.1:8090).",
    )
    parser.add_argument(
        "--clamp",
        action="store_true",
        help="Plafonne en place les points du jour > target_wh dans Meter (idéal pour purger un petit offset sans trou de courbe).",
    )
    parser.add_argument(
        "--date",
        default=datetime.now().strftime("%Y-%m-%d"),
        help="Date du jour à traiter (format YYYY-MM-DD, défaut: aujourd'hui)",
    )
    parser.add_argument("--db", default="", help="Chemin explicite vers domoticz.db (optionnel)")
    args = parser.parse_args()

    if args.wh is None and not args.auto_tour_wh:
        print("❌ ERREUR : Spécifiez soit --auto-tour-wh, soit --wh <VALEUR_EN_WH>.")
        return 1

    if is_domoticz_running():
        print("❌ ERREUR : Le service Domoticz est encore en cours d'exécution !")
        print("   Arrêtez-le d'abord avec : sudo systemctl stop domoticz")
        return 1

    target_wh = int(args.wh) if args.wh is not None else fetch_live_tour_wh(args.device_id)

    db_path = find_domoticz_db(args.db)
    ts = datetime.now().strftime("%Y%m%d_%H%M%S")
    bak_path = db_path.with_name(f"{db_path.name}.bak_{ts}")
    shutil.copy2(db_path, bak_path)
    wal_path = Path(f"{db_path}-wal")
    if wal_path.exists():
        shutil.copy2(wal_path, Path(f"{bak_path}-wal"))
    print(f"✅ Sauvegarde complète créée : {bak_path}")

    conn = sqlite3.connect(str(db_path))
    try:
        cur = conn.cursor()
        cur.execute(
            "SELECT ID, Name, DeviceID, Type, SubType, sValue, LastLevel, LastUpdate FROM DeviceStatus WHERE DeviceID = ?",
            (args.device_id,),
        )
        rows = cur.fetchall()
        if not rows:
            print(f"❌ Aucun dispositif trouvé avec DeviceID = '{args.device_id}'.")
            cur.execute(
                "SELECT ID, Name, DeviceID, sValue FROM DeviceStatus WHERE DeviceID LIKE 'sem_plug_%_energy'"
            )
            for r in cur.fetchall():
                print(f"   Dispositif SEM6000 disponible : Idx={r[0]} | Nom='{r[1]}' | DeviceID='{r[2]}' | sValue='{r[3]}'")
            return 1

        idx, name, dev_id, dtype, dsub, svalue, last_level, last_upd = rows[0]
        print(
            f"🔎 Dispositif trouvé : Idx={idx} | Nom='{name}' | Type={dtype}/{dsub} | "
            f"sValue actuel='{svalue}' | LastLevel={last_level}"
        )

        # Conserver la puissance instantanée actuelle et forcer un entier Wh strict en '.000' (purge toute fraction type .248)
        parts = str(svalue or "0.000;0.000").split(";")
        watts_str = parts[0] if len(parts) >= 1 and parts[0] != "" else "0.000"
        new_svalue = f"{watts_str};{target_wh:.3f}"

        day_prefix = f"{args.date}%"
        cur.execute(
            "SELECT COUNT(*), MIN(Value), MAX(Value) FROM Meter WHERE DeviceRowID = ? AND Date LIKE ?",
            (idx, day_prefix),
        )
        cnt_all, min_v, max_v = cur.fetchone()
        print(f"📊 Points du {args.date} dans Meter avant correction : {cnt_all} point(s) (min={min_v} Wh, max={max_v} Wh)")

        if args.clamp:
            cur.execute(
                "UPDATE Meter SET Value = ? WHERE DeviceRowID = ? AND Date LIKE ? AND Value > ?",
                (target_wh, idx, day_prefix, target_wh),
            )
            affected_meter = cur.rowcount
            action_label = "Points plafonnés en place (--clamp)"
        else:
            cur.execute(
                "DELETE FROM Meter WHERE DeviceRowID = ? AND Date LIKE ? AND Value > ?",
                (idx, day_prefix, target_wh),
            )
            affected_meter = cur.rowcount
            action_label = "Points aberrants supprimés"

        # Supprimer une éventuelle consolidation prématurée du jour même dans Meter_Calendar (les jours antérieurs restent intacts)
        cur.execute(
            "DELETE FROM Meter_Calendar WHERE DeviceRowID = ? AND Date = ?",
            (idx, args.date),
        )
        deleted_cal = cur.rowcount

        now_sql = datetime.now().strftime("%Y-%m-%d %H:%M:%S")
        cur.execute(
            "UPDATE DeviceStatus SET sValue = ?, LastLevel = 0, LastUpdate = ? WHERE ID = ?",
            (new_svalue, now_sql, idx),
        )

        # En mode purge (ou si aucun point n'existe encore aujourd'hui), ancrer un point propre dans Meter
        cur.execute(
            "SELECT COUNT(*) FROM Meter WHERE DeviceRowID = ? AND Date LIKE ?",
            (idx, day_prefix),
        )
        rem_cnt = int(cur.fetchone()[0] or 0)
        if not args.clamp or rem_cnt == 0:
            cur.execute(
                "INSERT INTO Meter (DeviceRowID, Value, Usage, Date) VALUES (?, ?, ?, ?)",
                (idx, target_wh, 0, now_sql),
            )

        conn.commit()
        try:
            cur.execute("PRAGMA wal_checkpoint(TRUNCATE);")
        except sqlite3.Error:
            pass

        cur.execute(
            "SELECT COUNT(*), MIN(Value), MAX(Value) FROM Meter WHERE DeviceRowID = ? AND Date LIKE ?",
            (idx, day_prefix),
        )
        cnt_after, min_after, max_after = cur.fetchone()
        used_today_kwh = ((max_after - min_after) / 1000.0) if (min_after is not None and max_after is not None) else 0.0

        print(f"🧹 {action_label} sur {args.date} : {affected_meter} dans Meter (Meter_Calendar du jour purgés={deleted_cal})")
        print(f"✅ Nouveau sValue enregistré : '{new_svalue}' (LastLevel=0)")
        print(
            f"✅ État final du {args.date} dans Meter : {cnt_after} point(s), "
            f"début={min_after} Wh -> fin={max_after} Wh (Utilisation du jour = {used_today_kwh:.3f} kWh)"
        )
        print("🚀 Vous pouvez maintenant relancer Domoticz : sudo systemctl start domoticz")
        return 0
    finally:
        conn.close()


if __name__ == "__main__":
    sys.exit(main())
