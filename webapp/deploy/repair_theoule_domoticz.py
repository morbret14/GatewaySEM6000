#!/usr/bin/env python3
"""
Réparation chirurgicale sans perte dans domoticz.db pour un compteur General / kWh (MQTT Auto-Discovery).
- Préserve 100 % de l'historique des jours précédents (Meter_Calendar intact).
- Crée automatiquement une copie de sauvegarde horodatée domoticz.db.bak_YYYYMMDD_HHMMSS.
- Supprime uniquement les points aberrants du jour courant (Value > target_wh) dans la table Meter.
- Aligne DeviceStatus.sValue sur target_wh pendant que Domoticz est arrêté (évitant tout rebond total_increasing).
"""

from __future__ import annotations

import argparse
import shutil
import sqlite3
import subprocess
import sys
from datetime import datetime
from pathlib import Path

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
        required=True,
        help="Nouvel index exact en Wh (ex: 1953 pour 1.953 kWh, doit être identique à la Console Web)",
    )
    parser.add_argument(
        "--date",
        default=datetime.now().strftime("%Y-%m-%d"),
        help="Date du jour à purger des pics > --wh (format YYYY-MM-DD, défaut: aujourd'hui)",
    )
    parser.add_argument("--db", default="", help="Chemin explicite vers domoticz.db (optionnel)")
    args = parser.parse_args()

    if is_domoticz_running():
        print("❌ ERREUR : Le service Domoticz est encore en cours d'exécution !")
        print("   Arrêtez-le d'abord avec : sudo systemctl stop domoticz")
        return 1

    db_path = find_domoticz_db(args.db)
    ts = datetime.now().strftime("%Y%m%d_%H%M%S")
    bak_path = db_path.with_name(f"{db_path.name}.bak_{ts}")
    shutil.copy2(db_path, bak_path)
    print(f"✅ Sauvegarde complète créée : {bak_path}")

    conn = sqlite3.connect(str(db_path))
    try:
        cur = conn.cursor()
        cur.execute(
            "SELECT ID, Name, DeviceID, Type, SubType, sValue, LastUpdate FROM DeviceStatus WHERE DeviceID = ?",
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

        idx, name, dev_id, dtype, dsub, svalue, last_upd = rows[0]
        print(f"🔎 Dispositif trouvé : Idx={idx} | Nom='{name}' | Type={dtype}/{dsub} | sValue actuel='{svalue}'")

        # Conserver la puissance instantanée actuelle de sValue ("Watts;CounterWh")
        parts = str(svalue or "0.0;0").split(";")
        watts_str = parts[0] if len(parts) >= 1 else "0.0"
        old_wh_str = parts[1] if len(parts) >= 2 else "0"
        if "." in old_wh_str:
            decimals = len(old_wh_str.split(".", 1)[1])
            new_svalue = f"{watts_str};{args.wh:.{decimals}f}"
        else:
            new_svalue = f"{watts_str};{args.wh}"

        day_prefix = f"{args.date}%"
        cur.execute(
            "SELECT COUNT(*), MIN(Value), MAX(Value) FROM Meter WHERE DeviceRowID = ? AND Date LIKE ?",
            (idx, day_prefix),
        )
        cnt_all, min_v, max_v = cur.fetchone()
        print(f"📊 Points du {args.date} dans Meter avant nettoyage : {cnt_all} point(s) (min={min_v} Wh, max={max_v} Wh)")

        # Supprimer uniquement les points aberrants (> args.wh) du jour ciblé, en préservant la base de 00h00 (1849 Wh)
        cur.execute(
            "DELETE FROM Meter WHERE DeviceRowID = ? AND Date LIKE ? AND Value > ?",
            (idx, day_prefix, args.wh),
        )
        deleted_meter = cur.rowcount

        # Supprimer une éventuelle consolidation prématurée du jour même dans Meter_Calendar (les jours 16..22 restent intacts)
        cur.execute(
            "DELETE FROM Meter_Calendar WHERE DeviceRowID = ? AND Date = ?",
            (idx, args.date),
        )
        deleted_cal = cur.rowcount

        now_sql = datetime.now().strftime("%Y-%m-%d %H:%M:%S")
        cur.execute(
            "UPDATE DeviceStatus SET sValue = ?, LastUpdate = ? WHERE ID = ?",
            (new_svalue, now_sql, idx),
        )

        # Insérer un point propre à l'heure actuelle dans Meter pour ancrer immédiatement la courbe du jour
        cur.execute(
            "INSERT INTO Meter (DeviceRowID, Value, Usage, Date) VALUES (?, ?, ?, ?)",
            (idx, args.wh, 0, now_sql),
        )

        conn.commit()

        cur.execute(
            "SELECT COUNT(*), MIN(Value), MAX(Value) FROM Meter WHERE DeviceRowID = ? AND Date LIKE ?",
            (idx, day_prefix),
        )
        cnt_after, min_after, max_after = cur.fetchone()
        used_today_kwh = ((max_after - min_after) / 1000.0) if (min_after is not None and max_after is not None) else 0.0

        print(f"🧹 Points aberrants supprimés sur {args.date} : {deleted_meter} dans Meter (Meter_Calendar purgés={deleted_cal})")
        print(f"✅ Nouveau sValue enregistré : '{new_svalue}'")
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
