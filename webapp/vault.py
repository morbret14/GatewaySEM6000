"""
Coffre-Fort d'État MQTT Retained & Sauvegardes Jumelles Domoticz (BKL-014 — webapp/vault.py).

Principes directeurs :
  - Zéro dépendance tierce supplémentaire (bibliothèque standard Python uniquement).
  - Zéro secret en clair dans les archives JSON (ni mot de passe Wi-Fi/MQTT, ni PIN 32 bits : seule l'empreinte
    irréversible park_pin_tag est scellée).
  - Écritures atomiques (.json.tmp -> os.replace) dans ~/sem6000-backups/{latest.json, hourly/, daily/, monthly/}.
  - Synchronisation en « Ombre Portée » des sauvegardes natives Domoticz (~/domoticz/backups/{hourly,daily,monthly}/)
    avec garde-fou anti-anachronisme (seuls les fichiers .db générés depuis <= 15 min déclenchent un jumeau).
  - Scellement cryptographique SHA-256 et vérification croisée avec domoticz.db avant toute restauration d'index Wh.
"""

from __future__ import annotations

import calendar
import copy
import hashlib
import json
import os
import re
import subprocess
import threading
import time
from datetime import datetime
from pathlib import Path
from typing import Any, Dict, List, Optional, Tuple

BACKUP_SCHEMA_V1 = "sem6000_fleet_backup_v1"

# Seuil strict de synchronisation en ZONE_GRISE : un fichier .db Domoticz (écrit à HH:00:01) ne déclenche un jumeau
# JSON que s'il a été généré il y a <= 60 secondes, garantissant que jamais un redémarrage du service en cours d'heure
# (ex. HH:13) n'associe des index ayant avancé à un backup Domoticz figé à HH:00.
MAX_SHADOW_TWIN_LAG_SEC = 60

TIER_SPECS: Tuple[Tuple[str, str, re.Pattern[str]], ...] = (
    ("hourly", "hour", re.compile(r"^backup-hour-(\d{2})-(.+)\.db$")),
    ("daily", "day", re.compile(r"^backup-day-(\d{2})-(.+)\.db$")),
    ("monthly", "month", re.compile(r"^backup-month-(\d{2})-(.+)\.db$")),
)

SAFE_ARCHIVE_ID_RE = re.compile(
    r"^(latest\.json|(hourly/backup-hour-\d{2}-sem6000\.json)|(daily/backup-day-\d{2}-sem6000\.json)|(monthly/backup-month-\d{2}-sem6000\.json))$"
)


def now_iso_local() -> str:
    return datetime.now().astimezone().isoformat(timespec="seconds")


def epoch_to_iso_local(ep: float) -> str:
    return datetime.fromtimestamp(ep).astimezone().isoformat(timespec="seconds")


def resolve_backup_root_dir(
    *,
    explicit_dir: str = "",
    domoticz_db_path: Optional[Path] = None,
    project_root: Optional[Path] = None,
) -> Path:
    env_dir = (explicit_dir or os.environ.get("SEM_BACKUP_DIR", "")).strip()
    if env_dir:
        return Path(env_dir).expanduser().resolve()
    if domoticz_db_path and domoticz_db_path.exists():
        # Ex: /home/pi/domoticz/domoticz.db -> /home/pi/sem6000-backups (voisin exact de /home/pi/domoticz/backups)
        return (domoticz_db_path.resolve().parent.parent / "sem6000-backups").resolve()
    rpi_home = Path("/home/pi")
    if os.name != "nt" and rpi_home.is_dir():
        return (rpi_home / "sem6000-backups").resolve()
    base = project_root.resolve() if project_root else Path.cwd().resolve()
    return (base / "backups" / "sem6000-backups").resolve()


def resolve_domoticz_backups_dir(domoticz_db_path: Optional[Path] = None) -> Optional[Path]:
    env_d = os.environ.get("SEM_DOMOTICZ_BACKUPS_DIR", "").strip()
    if env_d:
        p = Path(env_d).expanduser()
        return p if p.is_dir() else None
    candidates: List[Path] = []
    if domoticz_db_path:
        candidates.append(domoticz_db_path.parent / "backups")
    candidates.extend(
        [
            Path("/home/pi/domoticz/backups"),
            Path("/opt/domoticz/backups"),
            Path("/var/lib/domoticz/backups"),
        ]
    )
    for c in candidates:
        try:
            if c.is_dir():
                return c
        except OSError:
            continue
    return None


def is_domoticz_service_running() -> Optional[bool]:
    """Détecte sans privilège si le processus/service Domoticz tourne actuellement sur l'hôte Linux."""
    if os.name == "nt":
        return None
    try:
        res = subprocess.run(
            ["systemctl", "is-active", "domoticz"],
            capture_output=True,
            text=True,
            timeout=1.5,
            check=False,
        )
        out = (res.stdout or "").strip().lower()
        if out == "active":
            return True
        if out in ("inactive", "failed", "deactivating"):
            return False
    except Exception:
        pass
    # Fallback lecture /proc
    proc = Path("/proc")
    if proc.is_dir():
        for entry in proc.iterdir():
            if not entry.name.isdigit():
                continue
            try:
                comm = (entry / "comm").read_text(encoding="utf-8", errors="ignore").strip().lower()
                if comm == "domoticz":
                    return True
            except OSError:
                continue
        return False
    return None


def compute_backup_sha256(bundle: Dict[str, Any]) -> str:
    canonical_obj = {
        "backup_schema": bundle.get("backup_schema", BACKUP_SCHEMA_V1),
        "governance": bundle.get("governance", {}),
        "metrology": bundle.get("metrology", {}),
        "domoticz_twin": bundle.get("domoticz_twin", {}),
    }
    raw = json.dumps(canonical_obj, ensure_ascii=False, sort_keys=True, separators=(",", ":")).encode("utf-8")
    return hashlib.sha256(raw).hexdigest()


def verify_and_normalize_backup(data: Any) -> Dict[str, Any]:
    if not isinstance(data, dict):
        raise ValueError("Format JSON invalide : objet racine attendu.")
    schema = str(data.get("backup_schema") or "")
    if schema != BACKUP_SCHEMA_V1:
        raise ValueError(f"Schéma de sauvegarde non reconnu : '{schema or 'absent'}' ({BACKUP_SCHEMA_V1} attendu).")
    if not isinstance(data.get("governance"), dict) or not isinstance(data.get("metrology"), dict):
        raise ValueError("Archive incomplète : compartiments 'governance' et 'metrology' requis.")

    expected_sha = str(data.get("payload_sha256") or "").strip().lower()
    computed_sha = compute_backup_sha256(data).lower()
    if not expected_sha or expected_sha != computed_sha:
        raise ValueError(
            "Échec de vérification d'intégrité SHA-256 : le fichier de sauvegarde a été altéré ou tronqué."
        )
    return data


class FleetBackupVault:
    """Gestionnaire thread-safe du coffre-fort ~/sem6000-backups/ et des jumeaux Domoticz."""

    def __init__(
        self,
        *,
        backup_root: Path,
        domoticz_db_path: Optional[Path] = None,
    ) -> None:
        self.backup_root = backup_root
        self._domoticz_db_path = domoticz_db_path
        self._lock = threading.RLock()
        # Mémoire des mtime Domoticz déjà scellés : (tier, slot) -> int(mtime_epoch)
        self._sealed_domoticz_mtimes: Dict[Tuple[str, str], int] = {}
        # Fallback horloge autonome si Domoticz backups absent
        self._last_auto_hour_bucket: int = -1
        self._last_twin_info: Optional[Dict[str, Any]] = None
        self._ensure_dirs()
        self._hydrate_existing_twins_state()

    def _ensure_dirs(self) -> None:
        self.backup_root.mkdir(parents=True, exist_ok=True)
        for tier, _, _ in TIER_SPECS:
            (self.backup_root / tier).mkdir(parents=True, exist_ok=True)

    def _hydrate_existing_twins_state(self) -> None:
        """Relit au boot les métadonnées des jumeaux existants pour ne pas réécrire un slot déjà scellé."""
        newest_ep = 0
        newest_summary: Optional[Dict[str, Any]] = None
        for tier, _, _ in TIER_SPECS:
            t_dir = self.backup_root / tier
            if not t_dir.is_dir():
                continue
            for jf in sorted(t_dir.glob("backup-*-sem6000.json")):
                m = re.match(r"^backup-(?:hour|day|month)-(\d{2})-sem6000\.json$", jf.name)
                if not m:
                    continue
                slot = m.group(1)
                try:
                    obj = json.loads(jf.read_text(encoding="utf-8"))
                    twin = obj.get("domoticz_twin") or {}
                    db_ep = int(twin.get("db_mtime_epoch") or 0)
                    if db_ep > 0:
                        self._sealed_domoticz_mtimes[(tier, slot)] = db_ep
                    c_ep = int(obj.get("created_at_epoch") or 0)
                    if c_ep >= newest_ep:
                        newest_ep = c_ep
                        newest_summary = {
                            "archive_id": f"{tier}/{jf.name}",
                            "tier": tier,
                            "slot": slot,
                            "created_at": obj.get("created_at", ""),
                            "created_at_epoch": c_ep,
                            "mode": twin.get("mode", "unknown"),
                            "domoticz_db_file": twin.get("db_rel_path", ""),
                            "domoticz_db_mtime_iso": twin.get("db_mtime_iso", ""),
                        }
                except Exception:
                    continue
        self._last_twin_info = newest_summary

    def update_domoticz_db_path(self, domoticz_db_path: Optional[Path]) -> None:
        with self._lock:
            self._domoticz_db_path = domoticz_db_path

    def _atomic_write_json(self, target: Path, payload: Dict[str, Any]) -> None:
        target.parent.mkdir(parents=True, exist_ok=True)
        tmp = target.with_name(f".{target.name}.{os.getpid()}.tmp")
        txt = json.dumps(payload, ensure_ascii=False, indent=2) + "\n"
        tmp.write_text(txt, encoding="utf-8")
        os.replace(str(tmp), str(target))

    def load_latest_backup(self) -> Optional[Dict[str, Any]]:
        p = self.backup_root / "latest.json"
        if not p.is_file():
            return None
        try:
            raw = json.loads(p.read_text(encoding="utf-8"))
            return verify_and_normalize_backup(raw)
        except Exception:
            return None

    def load_archive_by_id(self, archive_id: str) -> Dict[str, Any]:
        clean = str(archive_id or "").strip().lstrip("/")
        if not SAFE_ARCHIVE_ID_RE.match(clean):
            raise ValueError(f"Identifiant d'archive invalide : '{archive_id}'.")
        p = (self.backup_root / clean).resolve()
        if not str(p).startswith(str(self.backup_root.resolve())) or not p.is_file():
            raise ValueError(f"Archive introuvable : '{clean}'.")
        raw = json.loads(p.read_text(encoding="utf-8"))
        return verify_and_normalize_backup(raw)

    def build_backup_bundle(
        self,
        *,
        console_version: str,
        reason: str,
        park_pin_tag: str,
        policies: Dict[str, Any],
        towers_config: Dict[str, Any],
        plug_registry: Dict[str, Any],
        plug_hw_desired: Dict[str, Any],
        decisions: Dict[str, Any],
        energy_mirrors: Dict[str, Any],
        domoticz_twin: Optional[Dict[str, Any]] = None,
    ) -> Dict[str, Any]:
        now_ep = int(time.time())
        managed_cnt = sum(
            1
            for p_uid, dec in decisions.items()
            if isinstance(dec, dict) and dec.get("admin_state") == "MANAGED" and dec.get("assigned_tower_uid")
        )
        total_wh = sum(
            int((m or {}).get("perpetual_wh") or 0)
            for m in energy_mirrors.values()
            if isinstance(m, dict)
        )

        governance = {
            "park_pin_tag": str(park_pin_tag or "0000_USINE"),
            "policies": copy.deepcopy(policies),
            "towers_config": copy.deepcopy(towers_config),
            "plug_registry": copy.deepcopy(plug_registry),
            "plug_hardware_config": copy.deepcopy(plug_hw_desired),
            "decisions": copy.deepcopy(decisions),
        }
        metrology = {
            "total_park_wh": total_wh,
            "energy_mirrors": copy.deepcopy(energy_mirrors),
        }
        twin_obj = copy.deepcopy(domoticz_twin) if domoticz_twin else {"mode": "live_manual_or_event"}

        bundle: Dict[str, Any] = {
            "backup_schema": BACKUP_SCHEMA_V1,
            "console_version": console_version,
            "created_at": now_iso_local(),
            "created_at_epoch": now_ep,
            "trigger_reason": reason,
            "summary": {
                "towers_count": len(towers_config),
                "registry_plugs_count": len(plug_registry),
                "managed_plugs_count": managed_cnt,
                "energy_mirrors_count": len(energy_mirrors),
                "total_park_wh": total_wh,
                "park_pin_tag": str(park_pin_tag or "0000_USINE"),
            },
            "governance": governance,
            "metrology": metrology,
            "domoticz_twin": twin_obj,
        }
        bundle["payload_sha256"] = compute_backup_sha256(bundle)
        return bundle

    def save_latest(self, bundle: Dict[str, Any], *, allow_empty_overwrite: bool = False) -> Optional[Path]:
        """Écrit atomiquement latest.json (refuse d'écraser un parc connu par un état vide)."""
        with self._lock:
            new_reg_cnt = int((bundle.get("summary") or {}).get("registry_plugs_count") or 0)
            new_man_cnt = int((bundle.get("summary") or {}).get("managed_plugs_count") or 0)
            if not allow_empty_overwrite and new_reg_cnt == 0 and new_man_cnt == 0:
                existing = self.load_latest_backup()
                if existing:
                    ex_man = int((existing.get("summary") or {}).get("managed_plugs_count") or 0)
                    ex_reg = int((existing.get("summary") or {}).get("registry_plugs_count") or 0)
                    if ex_man > 0 or ex_reg > 0:
                        return None
            target = self.backup_root / "latest.json"
            self._atomic_write_json(target, bundle)
            return target

    def sync_periodic_twins(
        self,
        *,
        now_ts: float,
        bundle_builder_fn: Any,
        domoticz_devices_snapshot_fn: Any,
        broker_virgin_alert: bool,
    ) -> List[Dict[str, Any]]:
        """
        Exécuté périodiquement (toutes les 15 s) par SEMNetworkController :
          1. Si ~/domoticz/backups/ est présent : scelle en ombre portée tout nouveau slot hourly/daily/monthly
             écrit par Domoticz depuis <= 15 minutes, et réplique le nettoyage des jours > fin de mois court.
          2. Sinon (mode autonome) : génère les slots sur l'horloge locale à chaque changement d'heure.
        Ne scelle RIEN si le contrôleur est en alerte Broker Vierge (pour préserver les archives saines).
        """
        if broker_virgin_alert:
            return []

        created_twins: List[Dict[str, Any]] = []
        with self._lock:
            dom_backups_dir = resolve_domoticz_backups_dir(self._domoticz_db_path)
            dt_now = datetime.fromtimestamp(now_ts).astimezone()
            _, days_in_month = calendar.monthrange(dt_now.year, dt_now.month)

            if dom_backups_dir is not None:
                devices_map: Optional[Dict[str, Any]] = None
                for tier, unit, regex in TIER_SPECS:
                    src_dir = dom_backups_dir / tier
                    dst_dir = self.backup_root / tier
                    if not src_dir.is_dir():
                        continue

                    seen_slots_in_domoticz: set[str] = set()
                    try:
                        entries = sorted(src_dir.iterdir())
                    except OSError:
                        continue

                    for entry in entries:
                        m = regex.match(entry.name)
                        if not m:
                            continue
                        slot = m.group(1)
                        seen_slots_in_domoticz.add(slot)
                        try:
                            st = entry.stat()
                        except OSError:
                            continue
                        mtime_ep = int(round(st.st_mtime))
                        lag_s = abs(now_ts - st.st_mtime)
                        prev_sealed = self._sealed_domoticz_mtimes.get((tier, slot), 0)

                        # Déjà scellé pour ce mtime exact (tolérance 2 s) -> rien à faire
                        if prev_sealed > 0 and abs(mtime_ep - prev_sealed) <= 2:
                            continue

                        # Garde-fou anti-anachronisme : ignorer les vieux backups Domoticz (> 15 min)
                        if lag_s > MAX_SHADOW_TWIN_LAG_SEC:
                            continue

                        if devices_map is None:
                            devices_map = domoticz_devices_snapshot_fn()

                        twin_meta = {
                            "mode": "domoticz_shadow",
                            "tier": tier,
                            "slot": slot,
                            "db_rel_path": f"{tier}/{entry.name}",
                            "db_filename": entry.name,
                            "db_size_bytes": int(st.st_size),
                            "db_mtime_epoch": mtime_ep,
                            "db_mtime_iso": epoch_to_iso_local(st.st_mtime),
                            "sealed_lag_s": round(now_ts - st.st_mtime, 1),
                            "domoticz_devices": devices_map,
                        }
                        twin_filename = f"backup-{unit}-{slot}-sem6000.json"
                        bundle = bundle_builder_fn(
                            reason=f"domoticz_shadow_{tier}_{slot}",
                            domoticz_twin=twin_meta,
                        )
                        # Ne pas sceller un jumeau vide si le broker n'a pas encore livré le parc
                        if int((bundle.get("summary") or {}).get("registry_plugs_count") or 0) == 0:
                            continue

                        self._atomic_write_json(dst_dir / twin_filename, bundle)
                        self.save_latest(bundle)
                        self._sealed_domoticz_mtimes[(tier, slot)] = mtime_ep
                        info = {
                            "archive_id": f"{tier}/{twin_filename}",
                            "tier": tier,
                            "slot": slot,
                            "created_at": bundle["created_at"],
                            "created_at_epoch": bundle["created_at_epoch"],
                            "mode": "domoticz_shadow",
                            "domoticz_db_file": f"{tier}/{entry.name}",
                            "domoticz_db_mtime_iso": twin_meta["db_mtime_iso"],
                        }
                        self._last_twin_info = info
                        created_twins.append(info)

                    # Réplication du nettoyage de fin de mois court (jours 29..31 purgés par Domoticz)
                    if tier == "daily" and dst_dir.is_dir():
                        for jf in list(dst_dir.glob("backup-day-*-sem6000.json")):
                            mj = re.match(r"^backup-day-(\d{2})-sem6000\.json$", jf.name)
                            if not mj:
                                continue
                            dd_str = mj.group(1)
                            dd_int = int(dd_str)
                            if dd_int > days_in_month and dd_str not in seen_slots_in_domoticz:
                                try:
                                    jf.unlink()
                                    self._sealed_domoticz_mtimes.pop(("daily", dd_str), None)
                                except OSError:
                                    pass
            else:
                # Repli autonome sur horloge locale (ex. dev PC ou Domoticz sur autre machine)
                hour_bucket = int(now_ts // 3600)
                if self._last_auto_hour_bucket < 0:
                    self._last_auto_hour_bucket = hour_bucket
                elif hour_bucket != self._last_auto_hour_bucket:
                    self._last_auto_hour_bucket = hour_bucket
                    hh = f"{dt_now.hour:02d}"
                    slots_to_write = [("hourly", "hour", hh)]
                    if dt_now.hour == 0:
                        slots_to_write.append(("daily", "day", f"{dt_now.day:02d}"))
                        if dt_now.day == 1:
                            slots_to_write.append(("monthly", "month", f"{dt_now.month:02d}"))
                    devices_map = domoticz_devices_snapshot_fn()
                    for tier, unit, slot in slots_to_write:
                        twin_meta = {
                            "mode": "autonomous_clock",
                            "tier": tier,
                            "slot": slot,
                            "domoticz_devices": devices_map,
                        }
                        twin_filename = f"backup-{unit}-{slot}-sem6000.json"
                        bundle = bundle_builder_fn(
                            reason=f"autonomous_{tier}_{slot}",
                            domoticz_twin=twin_meta,
                        )
                        if int((bundle.get("summary") or {}).get("registry_plugs_count") or 0) == 0:
                            continue
                        self._atomic_write_json(self.backup_root / tier / twin_filename, bundle)
                        self.save_latest(bundle)
                        info = {
                            "archive_id": f"{tier}/{twin_filename}",
                            "tier": tier,
                            "slot": slot,
                            "created_at": bundle["created_at"],
                            "created_at_epoch": bundle["created_at_epoch"],
                            "mode": "autonomous_clock",
                            "domoticz_db_file": "",
                            "domoticz_db_mtime_iso": "",
                        }
                        self._last_twin_info = info
                        created_twins.append(info)

                    # Purge mois court en mode autonome
                    daily_dir = self.backup_root / "daily"
                    for dd_int in range(days_in_month + 1, 32):
                        cand = daily_dir / f"backup-day-{dd_int:02d}-sem6000.json"
                        if cand.exists():
                            try:
                                cand.unlink()
                            except OSError:
                                pass

        return created_twins

    def get_status_summary(self) -> Dict[str, Any]:
        with self._lock:
            dom_dir = resolve_domoticz_backups_dir(self._domoticz_db_path)
            latest_p = self.backup_root / "latest.json"
            latest_meta: Optional[Dict[str, Any]] = None
            if latest_p.is_file():
                try:
                    obj = json.loads(latest_p.read_text(encoding="utf-8"))
                    s = obj.get("summary") or {}
                    latest_meta = {
                        "archive_id": "latest.json",
                        "created_at": obj.get("created_at", ""),
                        "created_at_epoch": int(obj.get("created_at_epoch") or 0),
                        "trigger_reason": obj.get("trigger_reason", ""),
                        "managed_plugs_count": int(s.get("managed_plugs_count") or 0),
                        "registry_plugs_count": int(s.get("registry_plugs_count") or 0),
                        "total_park_wh": int(s.get("total_park_wh") or 0),
                        "park_pin_tag": str(s.get("park_pin_tag") or ""),
                        "size_bytes": int(latest_p.stat().st_size),
                    }
                except Exception:
                    latest_meta = None

            counts: Dict[str, int] = {}
            total_bytes = int(latest_p.stat().st_size) if latest_p.is_file() else 0
            for tier, _, _ in TIER_SPECS:
                t_dir = self.backup_root / tier
                files = list(t_dir.glob("backup-*-sem6000.json")) if t_dir.is_dir() else []
                counts[tier] = len(files)
                for f in files:
                    try:
                        total_bytes += int(f.stat().st_size)
                    except OSError:
                        pass

            return {
                "backup_dir": str(self.backup_root),
                "domoticz_backups_dir": str(dom_dir) if dom_dir else "",
                "domoticz_shadow_enabled": dom_dir is not None,
                "latest": latest_meta,
                "counts": counts,
                "total_size_kb": round(total_bytes / 1024.0, 1),
                "last_twin_sealed": copy.deepcopy(self._last_twin_info),
            }

    def list_archives(self) -> List[Dict[str, Any]]:
        """Retourne le catalogue complet des archives locales disponibles (latest + hourly + daily + monthly)."""
        items: List[Dict[str, Any]] = []
        with self._lock:
            candidates: List[Tuple[str, str, Path]] = []
            latest_p = self.backup_root / "latest.json"
            if latest_p.is_file():
                candidates.append(("latest", "latest.json", latest_p))
            for tier, _, _ in TIER_SPECS:
                t_dir = self.backup_root / tier
                if not t_dir.is_dir():
                    continue
                for jf in sorted(t_dir.glob("backup-*-sem6000.json")):
                    candidates.append((tier, f"{tier}/{jf.name}", jf))

            for tier, arc_id, path in candidates:
                try:
                    st = path.stat()
                    obj = json.loads(path.read_text(encoding="utf-8"))
                    sha_ok = False
                    try:
                        verify_and_normalize_backup(obj)
                        sha_ok = True
                    except ValueError:
                        sha_ok = False
                    s = obj.get("summary") or {}
                    twin = obj.get("domoticz_twin") or {}
                    items.append(
                        {
                            "archive_id": arc_id,
                            "tier": tier,
                            "filename": path.name,
                            "created_at": str(obj.get("created_at") or epoch_to_iso_local(st.st_mtime)),
                            "created_at_epoch": int(obj.get("created_at_epoch") or st.st_mtime),
                            "trigger_reason": str(obj.get("trigger_reason") or ""),
                            "managed_plugs_count": int(s.get("managed_plugs_count") or 0),
                            "registry_plugs_count": int(s.get("registry_plugs_count") or 0),
                            "towers_count": int(s.get("towers_count") or 0),
                            "total_park_wh": int(s.get("total_park_wh") or 0),
                            "park_pin_tag": str(s.get("park_pin_tag") or ""),
                            "size_bytes": int(st.st_size),
                            "sha256_ok": sha_ok,
                            "domoticz_twin": {
                                "mode": str(twin.get("mode") or ""),
                                "db_rel_path": str(twin.get("db_rel_path") or ""),
                                "db_mtime_iso": str(twin.get("db_mtime_iso") or ""),
                                "db_size_bytes": int(twin.get("db_size_bytes") or 0),
                            },
                        }
                    )
                except Exception:
                    continue

        # Tri : latest.json toujours en tête, puis les jumeaux du plus récent au plus ancien
        items.sort(
            key=lambda x: (0 if x["archive_id"] == "latest.json" else 1, -int(x["created_at_epoch"])),
        )
        return items


def build_restore_preview(
    *,
    backup_bundle: Dict[str, Any],
    current_pin_tag: str,
    live_mirrors: Dict[str, Dict[str, Any]],
    live_registry: Dict[str, Dict[str, Any]],
    domoticz_recon: Dict[str, Any],
    wh_tolerance: int = 15,
) -> Dict[str, Any]:
    """
    Analyse déterministe pré-restauration :
      - Vérifie le SHA-256 et la concordance de park_pin_tag.
      - Compare chaque prise de l'archive avec les compteurs actuels (Tours/Mirrors + domoticz.db active).
      - Bloque par défaut le Mode 2 (FULL_DISASTER) si Domoticz tourne avec des index supérieurs à l'archive,
        empêchant tout rebond catastrophique total_increasing.
    """
    verified = verify_and_normalize_backup(backup_bundle)
    gov = verified.get("governance") or {}
    met = verified.get("metrology") or {}
    twin = verified.get("domoticz_twin") or {}

    b_reg: Dict[str, Any] = gov.get("plug_registry") or {}
    b_dec: Dict[str, Any] = gov.get("decisions") or {}
    b_mir: Dict[str, Any] = met.get("energy_mirrors") or {}
    b_towers: Dict[str, Any] = gov.get("towers_config") or {}
    b_pin_tag = str(gov.get("park_pin_tag") or "0000_USINE")

    pin_matches = (b_pin_tag == current_pin_tag)
    dom_running = is_domoticz_service_running()
    dom_available = bool(domoticz_recon.get("available"))
    dom_by_uid: Dict[str, Dict[str, Any]] = {
        str(it.get("plug_uid")): it
        for it in (domoticz_recon.get("items") or [])
        if it.get("plug_uid")
    }

    plug_comparisons: List[Dict[str, Any]] = []
    domoticz_ahead_plugs: List[Dict[str, Any]] = []
    live_tour_ahead_plugs: List[Dict[str, Any]] = []

    all_uids = sorted(set(b_reg.keys()) | set(b_dec.keys()) | set(b_mir.keys()))
    for p_uid in all_uids:
        reg_item = b_reg.get(p_uid) or {}
        dec_item = b_dec.get(p_uid) or {}
        mir_item = b_mir.get(p_uid) or {}
        fname = str(
            reg_item.get("friendly_name")
            or (live_registry.get(p_uid) or {}).get("friendly_name")
            or p_uid
        )
        b_state = str(dec_item.get("admin_state") or reg_item.get("admin_state") or "DISCOVERED")
        b_tower = str(dec_item.get("assigned_tower_uid") or "")
        b_wh = mir_item.get("perpetual_wh")
        b_wh_int = int(b_wh) if b_wh is not None else None

        live_wh_raw = (live_mirrors.get(p_uid) or {}).get("perpetual_wh")
        live_wh_int = int(live_wh_raw) if live_wh_raw is not None else None

        dom_it = dom_by_uid.get(p_uid) or {}
        dom_wh_raw = dom_it.get("domoticz_wh")
        dom_wh_int = int(dom_wh_raw) if dom_wh_raw is not None else None

        delta_vs_dom = (b_wh_int - dom_wh_int) if (b_wh_int is not None and dom_wh_int is not None) else None
        delta_vs_live = (b_wh_int - live_wh_int) if (b_wh_int is not None and live_wh_int is not None) else None

        row = {
            "plug_uid": p_uid,
            "friendly_name": fname,
            "backup_admin_state": b_state,
            "backup_tower_uid": b_tower,
            "backup_wh": b_wh_int,
            "live_wh": live_wh_int,
            "domoticz_wh": dom_wh_int,
            "delta_backup_minus_domoticz_wh": delta_vs_dom,
            "delta_backup_minus_live_wh": delta_vs_live,
        }
        plug_comparisons.append(row)

        if b_state == "MANAGED" and b_wh_int is not None:
            if dom_wh_int is not None and (dom_wh_int - b_wh_int) > max(2, wh_tolerance):
                domoticz_ahead_plugs.append(row)
            if live_wh_int is not None and (live_wh_int - b_wh_int) > 0:
                live_tour_ahead_plugs.append(row)

    warnings_fr: List[str] = []
    if not pin_matches:
        warnings_fr.append(
            f"Empreinte PIN du parc différente : l'archive porte '{b_pin_tag}' alors que webapp/.env actif porte '{current_pin_tag}'. "
            f"Vérifiez SEM_PARK_PIN_HEX si vous restaurez sur un nouveau Raspberry Pi."
        )

    mode2_blocked = False
    mode2_block_reason_fr = ""
    if domoticz_ahead_plugs:
        sample = ", ".join(
            f"{r['friendly_name']} (Domoticz={r['domoticz_wh']} Wh > Archive={r['backup_wh']} Wh)"
            for r in domoticz_ahead_plugs[:3]
        )
        if dom_running is not False:
            mode2_blocked = True
            twin_hint = f" ('{twin.get('db_rel_path')}')" if twin.get("db_rel_path") else ""
            mode2_block_reason_fr = (
                f"Protection anti-rebond total_increasing : la base domoticz.db active possède des index supérieurs à cette archive "
                f"sur {len(domoticz_ahead_plugs)} prise(s) [{sample}] alors que Domoticz est en cours d'exécution. "
                f"Pour revenir dans le passé (Mode 2), arrêtez d'abord Domoticz (sudo systemctl stop domoticz) et restaurez "
                f"la base jumelle{twin_hint}. Sinon, utilisez le Mode 1 (Configuration & Affectations seules) qui est 100 % sûr à chaud."
            )
        else:
            warnings_fr.append(
                f"Domoticz est arrêté, mais domoticz.db sur disque est encore en avance sur {len(domoticz_ahead_plugs)} prise(s) [{sample}]. "
                f"Assurez-vous de copier le fichier .db Domoticz jumeau avant de relancer Domoticz."
            )

    managed_in_backup = sum(
        1 for d in b_dec.values() if isinstance(d, dict) and d.get("admin_state") == "MANAGED" and d.get("assigned_tower_uid")
    )

    return {
        "valid": True,
        "sha256_verified": True,
        "payload_sha256": verified.get("payload_sha256", ""),
        "created_at": verified.get("created_at", ""),
        "trigger_reason": verified.get("trigger_reason", ""),
        "console_version": verified.get("console_version", ""),
        "backup_pin_tag": b_pin_tag,
        "current_pin_tag": current_pin_tag,
        "pin_matches": pin_matches,
        "domoticz_running": dom_running,
        "domoticz_db_available": dom_available,
        "domoticz_twin": {
            "mode": twin.get("mode", ""),
            "db_rel_path": twin.get("db_rel_path", ""),
            "db_mtime_iso": twin.get("db_mtime_iso", ""),
            "db_size_bytes": twin.get("db_size_bytes", 0),
        },
        "counts": {
            "towers": len(b_towers),
            "registry_plugs": len(b_reg),
            "managed_plugs": managed_in_backup,
            "energy_mirrors": len(b_mir),
            "domoticz_ahead": len(domoticz_ahead_plugs),
            "live_tour_ahead": len(live_tour_ahead_plugs),
        },
        "mode1_config_only": {
            "allowed": True,
            "summary_fr": (
                f"Restaure à chaud {len(b_reg)} fiche(s) prises, {managed_in_backup} affectation(s), "
                f"{len(b_towers)} Tour(s) et les 3 politiques, sans jamais diminuer aucun compteur Wh."
            ),
        },
        "mode2_full_disaster": {
            "allowed": not mode2_blocked,
            "blocked": mode2_blocked,
            "block_reason_fr": mode2_block_reason_fr,
            "requires_force_ack": bool(domoticz_ahead_plugs and dom_running is False),
            "summary_fr": (
                f"Réhydrate toute la configuration + force les {len(b_mir)} compteurs Wh de l'archive sur Mosquitto et sur toutes les Tours."
            ),
        },
        "warnings_fr": warnings_fr,
        "plug_comparisons": plug_comparisons,
    }
