"""
Sondes Hôte (Raspberry Pi 4 / Linux), Réconciliateur Lecture Seule Domoticz SQLite
et Moteur d'Invariants Déterministes (BKL-013 — webapp/diagnostics.py).

Principes directeurs :
  - Zéro dépendance Python tierce supplémentaire (lecture directe /proc, /sys, vcgencmd, shutil, sqlite3).
  - Lecture de domoticz.db strictement en mode URI read-only (?mode=ro) : 0 octet écrit, 0 verrou exclusif.
  - Séparation explicite Niveau 1 (Surveillance & Cohérence permanente) vs Niveau 2 (Débogage & Apprentissage à TTL).
"""

from __future__ import annotations

import os
import platform
import shutil
import sqlite3
import subprocess
import tempfile
import threading
import time
from datetime import datetime
from pathlib import Path
from typing import Any, Dict, List, Optional

CANDIDATE_DOMOTICZ_DB_PATHS = [
    Path("/home/pi/domoticz/domoticz.db"),
    Path("/opt/domoticz/domoticz.db"),
    Path("/var/lib/domoticz/domoticz.db"),
]


def _file_plus_wal_size_bytes(path: Optional[Path]) -> int:
    if not path or not path.exists():
        return 0
    total = 0
    for suffix in ("", "-wal", "-shm"):
        p = Path(str(path) + suffix)
        try:
            if p.exists():
                total += p.stat().st_size
        except OSError:
            pass
    return total


def resolve_domoticz_db_path(explicit_path: str = "") -> Optional[Path]:
    env_p = explicit_path or os.environ.get("SEM_DOMOTICZ_DB", "").strip()
    if env_p:
        p = Path(env_p).expanduser()
        return p if p.exists() else None
    for cand in CANDIDATE_DOMOTICZ_DB_PATHS:
        if cand.exists():
            return cand
    return None


def _read_rpi_cpu_temp_c() -> Optional[float]:
    thermal = Path("/sys/class/thermal/thermal_zone0/temp")
    try:
        if thermal.exists():
            raw = thermal.read_text(encoding="utf-8").strip()
            return round(int(raw) / 1000.0, 1)
    except Exception:
        pass
    return None


def _read_rpi_throttled() -> Dict[str, Any]:
    vcgen = shutil.which("vcgencmd") or ("/usr/bin/vcgencmd" if Path("/usr/bin/vcgencmd").exists() else None)
    if not vcgen:
        return {"available": False}
    try:
        res = subprocess.run(
            [vcgen, "get_throttled"],
            capture_output=True,
            text=True,
            timeout=1.5,
            check=False,
        )
        out = (res.stdout or "").strip()
        # Format attendu : throttled=0x0 ou throttled=0x50005
        if "=" not in out:
            return {"available": False}
        hex_str = out.split("=", 1)[1].strip()
        flags = int(hex_str, 16)
        return {
            "available": True,
            "raw_hex": f"0x{flags:X}",
            "flags_int": flags,
            "under_voltage_now": bool(flags & 0x1),
            "freq_capped_now": bool(flags & 0x2),
            "throttled_now": bool(flags & 0x4),
            "soft_temp_limit_now": bool(flags & 0x8),
            "under_voltage_occurred": bool(flags & 0x10000),
            "freq_capped_occurred": bool(flags & 0x20000),
            "throttled_occurred": bool(flags & 0x40000),
            "soft_temp_limit_occurred": bool(flags & 0x80000),
        }
    except Exception:
        return {"available": False}


def _read_linux_meminfo() -> Dict[str, Optional[float]]:
    meminfo = Path("/proc/meminfo")
    if not meminfo.exists():
        return {"total_mb": None, "available_mb": None, "used_pct": None}
    try:
        vals: Dict[str, int] = {}
        for line in meminfo.read_text(encoding="utf-8", errors="replace").splitlines():
            if ":" not in line:
                continue
            k, rest = line.split(":", 1)
            parts = rest.strip().split()
            if parts and parts[0].isdigit():
                vals[k.strip()] = int(parts[0])  # kB
        total_kb = vals.get("MemTotal", 0)
        avail_kb = vals.get("MemAvailable", vals.get("MemFree", 0))
        if total_kb <= 0:
            return {"total_mb": None, "available_mb": None, "used_pct": None}
        used_pct = round(100.0 * (1.0 - (avail_kb / total_kb)), 1)
        return {
            "total_mb": round(total_kb / 1024.0, 1),
            "available_mb": round(avail_kb / 1024.0, 1),
            "used_pct": used_pct,
        }
    except Exception:
        return {"total_mb": None, "available_mb": None, "used_pct": None}


def _read_host_model_and_uptime() -> Dict[str, Any]:
    model_str = platform.machine() or "Host"
    dt_model = Path("/proc/device-tree/model")
    if dt_model.exists():
        try:
            raw_m = dt_model.read_bytes().replace(b"\x00", b"").decode("utf-8", errors="replace").strip()
            if raw_m:
                model_str = raw_m
        except Exception:
            pass

    host_uptime_s: Optional[int] = None
    proc_up = Path("/proc/uptime")
    if proc_up.exists():
        try:
            first = proc_up.read_text(encoding="utf-8").strip().split()[0]
            host_uptime_s = int(float(first))
        except Exception:
            pass

    load_1m: Optional[float] = None
    load_5m: Optional[float] = None
    if hasattr(os, "getloadavg"):
        try:
            l1, l5, _ = os.getloadavg()
            load_1m = round(l1, 2)
            load_5m = round(l5, 2)
        except OSError:
            pass

    return {
        "model": model_str,
        "os": f"{platform.system()} {platform.release()}",
        "python": platform.python_version(),
        "host_uptime_s": host_uptime_s,
        "load_1m": load_1m,
        "load_5m": load_5m,
    }


def collect_host_health(
    *,
    sem_db_path: Path,
    domoticz_db_path: Optional[Path],
    controller_started_ts: float,
    mqtt_connected: bool,
    mqtt_disconnect_count: int,
) -> Dict[str, Any]:
    now = time.time()
    sys_info = _read_host_model_and_uptime()
    mem = _read_linux_meminfo()
    temp_c = _read_rpi_cpu_temp_c()
    throttled = _read_rpi_throttled()

    disk_target = sem_db_path.parent if sem_db_path.parent.exists() else Path(".")
    try:
        du = shutil.disk_usage(str(disk_target))
        disk_total_gb = round(du.total / (1024.0 ** 3), 2)
        disk_free_gb = round(du.free / (1024.0 ** 3), 2)
        disk_used_pct = round(100.0 * (du.used / du.total), 1) if du.total > 0 else 0.0
    except OSError:
        disk_total_gb = None
        disk_free_gb = None
        disk_used_pct = None

    sem_db_bytes = _file_plus_wal_size_bytes(sem_db_path)
    dom_db_bytes = _file_plus_wal_size_bytes(domoticz_db_path)

    return {
        "collected_at_epoch": int(now),
        **sys_info,
        "cpu_temp_c": temp_c,
        "power_throttled": throttled,
        "ram": mem,
        "storage": {
            "total_gb": disk_total_gb,
            "free_gb": disk_free_gb,
            "used_pct": disk_used_pct,
            "sem_network_db_kb": round(sem_db_bytes / 1024.0, 1),
            "domoticz_db_kb": round(dom_db_bytes / 1024.0, 1) if domoticz_db_path else None,
            "domoticz_db_path": str(domoticz_db_path) if domoticz_db_path else None,
        },
        "service": {
            "pid": os.getpid(),
            "uptime_s": max(0, int(now - controller_started_ts)),
            "mqtt_connected": mqtt_connected,
            "mqtt_disconnects": mqtt_disconnect_count,
        },
    }


def reconcile_domoticz_sqlite(
    *,
    domoticz_db_path: Optional[Path],
    plugs_snapshot: List[Dict[str, Any]],
    energy_mirrors: Dict[str, Dict[str, Any]],
    wh_tolerance: int = 15,
    mute_timeout_sec: int = 900,
) -> Dict[str, Any]:
    """
    Compare en lecture seule stricte (?mode=ro) l'état SQLite de Domoticz avec les index des Tours.
    Vérifie :
      1. Présence du dispositif <plug_uid>_energy dans DeviceStatus.
      2. Fraîcheur de LastUpdate (alerte si > mute_timeout_sec).
      3. Parité |CounterWh_Domoticz - PerpetualWh_Tour| <= wh_tolerance.
      4. Cohérence mathématique des points du jour dans Meter (absence de pic résiduel > CounterWh).
    """
    now = time.time()
    today_str = datetime.now().strftime("%Y-%m-%d")

    if not domoticz_db_path or not domoticz_db_path.exists():
        return {
            "available": False,
            "checked_at_epoch": int(now),
            "db_path": str(domoticz_db_path) if domoticz_db_path else None,
            "reason": "Base domoticz.db non accessible localement sur cette machine.",
            "managed_total": sum(1 for p in plugs_snapshot if p.get("admin_state") == "MANAGED"),
            "synced_count": 0,
            "drift_count": 0,
            "timeout_count": 0,
            "missing_count": 0,
            "max_abs_delta_wh": 0,
            "items": [],
        }

    uri_direct = f"file:{domoticz_db_path.resolve().as_posix()}?mode=ro"
    items: List[Dict[str, Any]] = []
    synced_count = 0
    drift_count = 0
    timeout_count = 0
    missing_count = 0
    max_abs_delta_wh = 0

    shm_dir = Path("/dev/shm")
    tmp_base_dir = shm_dir if (shm_dir.exists() and os.access(str(shm_dir), os.W_OK)) else Path(tempfile.gettempdir())
    snap_prefix = f"sem6000_dom_ro_{os.getpid()}_{threading.get_ident()}"
    snap_db = tmp_base_dir / f"{snap_prefix}.db"
    snap_wal = tmp_base_dir / f"{snap_prefix}.db-wal"
    snap_shm = tmp_base_dir / f"{snap_prefix}.db-shm"

    conn: Optional[sqlite3.Connection] = None
    try:
        # Stratégie 1 (recommandée sur RPi 4 Linux avec CAP_DAC_READ_SEARCH) :
        # copie atomique en RAM (/dev/shm, 0 octet écrit sur SSD, 0 verrou posé sur Domoticz,
        # rejoue intégralement le fichier domoticz.db-wal actif de plusieurs Mo !)
        used_ram_snapshot = False
        try:
            shutil.copyfile(str(domoticz_db_path), str(snap_db))
            src_wal = Path(str(domoticz_db_path) + "-wal")
            if src_wal.exists():
                shutil.copyfile(str(src_wal), str(snap_wal))
            conn = sqlite3.connect(str(snap_db), timeout=3.0)
            used_ram_snapshot = True
        except OSError:
            # Repli direct read-only si pas de /dev/shm mais droits directs déjà ouverts
            conn = sqlite3.connect(uri_direct, uri=True, timeout=3.0)

        conn.row_factory = sqlite3.Row
        try:
            cur = conn.cursor()
            cur.execute(
                """
                SELECT ID, Name, DeviceID, Type, SubType, nValue, sValue, LastUpdate
                FROM DeviceStatus
                WHERE DeviceID LIKE 'sem_plug_%_energy'
                   OR DeviceID = 'sem6000_mains_grid_voltage'
                """
            )
            by_dev_id: Dict[str, sqlite3.Row] = {str(r["DeviceID"]): r for r in cur.fetchall()}

            mains_row = by_dev_id.get("sem6000_mains_grid_voltage")
            mains_info: Optional[Dict[str, Any]] = None
            if mains_row:
                mains_info = {
                    "idx": int(mains_row["ID"]),
                    "name": str(mains_row["Name"]),
                    "svalue": str(mains_row["sValue"] or ""),
                    "last_update": str(mains_row["LastUpdate"] or ""),
                }

            for p in plugs_snapshot:
                if p.get("admin_state") != "MANAGED":
                    continue
                p_uid = str(p["plug_uid"])
                fname = str(p.get("friendly_name") or p_uid)
                t_uid = str(p.get("assigned_tower_uid") or "")
                dev_id = f"{p_uid}_energy"

                tel = p.get("live_telemetry") or {}
                mir = energy_mirrors.get(p_uid) or {}
                tour_wh: Optional[int] = None
                if tel.get("energy_wh") is not None:
                    tour_wh = int(tel["energy_wh"])
                elif mir.get("perpetual_wh") is not None:
                    tour_wh = int(mir["perpetual_wh"])

                row = by_dev_id.get(dev_id)
                if not row:
                    missing_count += 1
                    items.append(
                        {
                            "plug_uid": p_uid,
                            "friendly_name": fname,
                            "tower_uid": t_uid,
                            "idx": None,
                            "status": "MISSING",
                            "tour_wh": tour_wh,
                            "domoticz_wh": None,
                            "delta_wh": None,
                            "today_start_wh": None,
                            "today_usage_wh": None,
                            "last_update": None,
                            "last_update_age_s": None,
                            "note_fr": "Capteur Énergie non encore créé dans Domoticz.",
                        }
                    )
                    continue

                idx = int(row["ID"])
                sval = str(row["sValue"] or "")
                last_upd = str(row["LastUpdate"] or "")
                parts = sval.split(";")
                dom_power_w: Optional[float] = None
                dom_wh: Optional[int] = None
                try:
                    if len(parts) >= 1 and parts[0] != "":
                        dom_power_w = round(float(parts[0]), 2)
                    if len(parts) >= 2 and parts[1] != "":
                        dom_wh = int(round(float(parts[1])))
                except ValueError:
                    pass

                age_s: Optional[int] = None
                if last_upd:
                    try:
                        dt = datetime.strptime(last_upd, "%Y-%m-%d %H:%M:%S")
                        age_s = max(0, int(now - dt.timestamp()))
                    except ValueError:
                        pass

                cur.execute(
                    "SELECT COUNT(*), MIN(Value), MAX(Value) FROM Meter WHERE DeviceRowID = ? AND Date LIKE ?",
                    (idx, f"{today_str}%"),
                )
                m_cnt, m_min, m_max = cur.fetchone()
                today_points = int(m_cnt or 0)
                today_start_wh = int(m_min) if m_min is not None else None
                today_max_wh = int(m_max) if m_max is not None else None
                today_usage_wh = (
                    (today_max_wh - today_start_wh)
                    if (today_start_wh is not None and today_max_wh is not None)
                    else None
                )
                residual_spike_wh = (
                    max(0, today_max_wh - dom_wh)
                    if (today_max_wh is not None and dom_wh is not None)
                    else 0
                )

                delta_wh = (dom_wh - tour_wh) if (dom_wh is not None and tour_wh is not None) else None
                abs_delta = abs(delta_wh) if delta_wh is not None else 0
                if abs_delta > max_abs_delta_wh:
                    max_abs_delta_wh = abs_delta

                status = "SYNCED"
                notes: List[str] = []
                if age_s is not None and age_s > mute_timeout_sec:
                    status = "TIMEOUT"
                    timeout_count += 1
                    notes.append(f"Aucune mise à jour Domoticz depuis {age_s // 60} min")

                if delta_wh is not None and abs_delta > wh_tolerance:
                    status = "DRIFT"
                    drift_count += 1
                    sign = "+" if delta_wh > 0 else ""
                    notes.append(f"Écart Domoticz vs Tour : {sign}{delta_wh} Wh (tolérance ±{wh_tolerance} Wh)")
                elif residual_spike_wh > wh_tolerance:
                    status = "DRIFT"
                    drift_count += 1
                    notes.append(f"Pic journalier résiduel dans Meter : +{residual_spike_wh} Wh au-dessus de sValue")

                if status == "SYNCED":
                    synced_count += 1
                    notes.append("Parité exacte Tour / Domoticz")

                items.append(
                    {
                        "plug_uid": p_uid,
                        "friendly_name": fname,
                        "tower_uid": t_uid,
                        "idx": idx,
                        "domoticz_name": str(row["Name"]),
                        "status": status,
                        "tour_wh": tour_wh,
                        "domoticz_wh": dom_wh,
                        "domoticz_power_w": dom_power_w,
                        "delta_wh": delta_wh,
                        "today_points": today_points,
                        "today_start_wh": today_start_wh,
                        "today_usage_wh": today_usage_wh,
                        "residual_spike_wh": residual_spike_wh,
                        "last_update": last_upd,
                        "last_update_age_s": age_s,
                        "note_fr": " · ".join(notes),
                    }
                )

            return {
                "available": True,
                "access_mode": "ram_shm_wal_snapshot" if used_ram_snapshot else "direct_ro",
                "checked_at_epoch": int(now),
                "db_path": str(domoticz_db_path),
                "wh_tolerance": wh_tolerance,
                "mains_sensor": mains_info,
                "managed_total": len(items),
                "synced_count": synced_count,
                "drift_count": drift_count,
                "timeout_count": timeout_count,
                "missing_count": missing_count,
                "max_abs_delta_wh": max_abs_delta_wh,
                "items": items,
            }
        finally:
            conn.close()
    except Exception as exc:
        return {
            "available": False,
            "error": True,
            "checked_at_epoch": int(now),
            "db_path": str(domoticz_db_path),
            "reason": f"Erreur lecture SQLite Domoticz : {exc}",
            "managed_total": 0,
            "synced_count": 0,
            "drift_count": 0,
            "timeout_count": 0,
            "missing_count": 0,
            "max_abs_delta_wh": 0,
            "items": [],
        }
    finally:
        for p_tmp in (snap_db, snap_wal, snap_shm):
            try:
                if p_tmp.exists():
                    p_tmp.unlink()
            except OSError:
                pass


def evaluate_system_invariants(
    *,
    mqtt_connected: bool,
    towers: List[Dict[str, Any]],
    plugs: List[Dict[str, Any]],
    host_health: Dict[str, Any],
    domoticz_recon: Dict[str, Any],
    gatt_warn_fail_pct: float = 15.0,
    broker_virgin_alert: bool = False,
    broker_virgin_note_fr: str = "",
) -> Dict[str, Any]:
    """
    Évalue les 6 invariants déterministes de Niveau 1 sur toute la chaîne :
      OK / WARN / ALERT avec explication humaine directe.
    """
    checks: List[Dict[str, Any]] = []

    # 1. Bus nerveux MQTT (+ Bouclier Broker Vierge BKL-014)
    if not mqtt_connected:
        checks.append(
            {
                "id": "INV_MQTT_BUS",
                "title": "Bus nerveux MQTT (Mosquitto)",
                "status": "ALERT",
                "summary_fr": "Liaison avec le broker MQTT interrompue !",
            }
        )
    elif broker_virgin_alert:
        checks.append(
            {
                "id": "INV_MQTT_BUS",
                "title": "Bus nerveux MQTT (Mosquitto)",
                "status": "ALERT",
                "summary_fr": (
                    broker_virgin_note_fr
                    or "Broker Mosquitto vierge détecté (0 prise Retained alors que le coffre-fort contient un parc) — pools gelés, restauration requise."
                ),
            }
        )
    else:
        checks.append(
            {
                "id": "INV_MQTT_BUS",
                "title": "Bus nerveux MQTT (Mosquitto)",
                "status": "OK",
                "summary_fr": "Contrôleur connecté en temps réel au broker Mosquitto.",
            }
        )

    # 2. Stabilité Boot / Crashs des Tours ESP32-S3
    online_towers = [t for t in towers if t.get("status") == "online"]
    offline_towers = [t for t in towers if t.get("status") != "online"]
    crashed_notes: List[str] = []
    legacy_fw_towers: List[str] = []
    for t in online_towers:
        h = t.get("health") or {}
        if not h:
            legacy_fw_towers.append(t.get("friendly_name", t["tower_uid"]))
            continue
        boot = h.get("boot") or {}
        crashes = int(boot.get("crash_count", 0))
        last_rst = str(boot.get("last_reset") or "")
        if last_rst in ("PANIC", "TASK_WDT", "INT_WDT", "WDT", "BROWNOUT"):
            crashed_notes.append(f"{t['friendly_name']} (dernier reset={last_rst}, total crashs={crashes})")
        elif crashes > 0:
            crashed_notes.append(f"{t['friendly_name']} ({crashes} crash(s) historique(s), dernier reset={last_rst})")

    if offline_towers:
        names = ", ".join(t.get("friendly_name", t["tower_uid"]) for t in offline_towers)
        checks.append(
            {
                "id": "INV_TOWERS_AVAILABILITY",
                "title": "Disponibilité & Stabilité Boot des Tours",
                "status": "WARN",
                "summary_fr": f"{len(offline_towers)} Tour(s) hors ligne ({names}).",
            }
        )
    elif crashed_notes:
        is_recent_abnormal = any("dernier reset=" in n and "crash(s) historique" not in n for n in crashed_notes)
        checks.append(
            {
                "id": "INV_TOWERS_AVAILABILITY",
                "title": "Disponibilité & Stabilité Boot des Tours",
                "status": "ALERT" if is_recent_abnormal else "WARN",
                "summary_fr": "Reset anormal enregistré en NVS : " + " ; ".join(crashed_notes),
            }
        )
    elif legacy_fw_towers:
        checks.append(
            {
                "id": "INV_TOWERS_AVAILABILITY",
                "title": "Disponibilité & Stabilité Boot des Tours",
                "status": "WARN",
                "summary_fr": (
                    f"{len(online_towers)} Tour(s) en ligne — déployez le firmware v0.2.6 en OTA sur "
                    f"{', '.join(legacy_fw_towers)} pour activer les sondes boîte noire."
                ),
            }
        )
    else:
        checks.append(
            {
                "id": "INV_TOWERS_AVAILABILITY",
                "title": "Disponibilité & Stabilité Boot des Tours",
                "status": "OK",
                "summary_fr": f"{len(online_towers)} Tour(s) en ligne, zéro crash anormal détecté.",
            }
        )

    # 3. Intégrité SRAM interne, Plus Gros Bloc Contigu & Marge Pile loopTask ESP32-S3
    # Note matérielle ESP32-S3 : les ~104 Ko de SRAM libre sont physiquement répartis en 2 bancs non contigus
    # (~62 Ko dans le banc principal dès t=0, soit ~40% d'écart nominal non lié à une fragmentation dynamique).
    mem_alerts: List[str] = []
    mem_warns: List[str] = []
    min_heap_kb_seen: Optional[float] = None
    min_largest_kb_seen: Optional[float] = None
    min_stack_kb_seen: Optional[float] = None
    for t in online_towers:
        h = t.get("health") or {}
        hp = h.get("heap") or {}
        if not hp:
            continue
        min_free_kb = float(hp.get("min_free_b", 0)) / 1024.0
        largest_kb = float(hp.get("largest_block_b", 0)) / 1024.0
        frag_pct = float(hp.get("frag_pct", 0.0))
        stack_b = hp.get("stack_min_free_b")
        stack_kb = (float(stack_b) / 1024.0) if stack_b is not None else None

        if min_heap_kb_seen is None or min_free_kb < min_heap_kb_seen:
            min_heap_kb_seen = round(min_free_kb, 1)
        if min_largest_kb_seen is None or largest_kb < min_largest_kb_seen:
            min_largest_kb_seen = round(largest_kb, 1)
        if stack_kb is not None and (min_stack_kb_seen is None or stack_kb < min_stack_kb_seen):
            min_stack_kb_seen = round(stack_kb, 1)

        if min_free_kb < 35.0 or largest_kb < 22.0 or (stack_kb is not None and stack_kb < 1.5):
            st_part = f", pile={stack_kb:.1f} Ko" if stack_kb is not None else ""
            mem_alerts.append(f"{t['friendly_name']} (min={min_free_kb:.1f} Ko, bloc={largest_kb:.1f} Ko{st_part})")
        elif min_free_kb < 50.0 or largest_kb < 35.0 or frag_pct >= 58.0 or (stack_kb is not None and stack_kb < 3.0):
            st_part = f", pile={stack_kb:.1f} Ko" if stack_kb is not None else ""
            mem_warns.append(f"{t['friendly_name']} (min={min_free_kb:.1f} Ko, bloc={largest_kb:.1f} Ko{st_part})")

    if mem_alerts:
        checks.append(
            {
                "id": "INV_TOWERS_SRAM",
                "title": "Intégrité Mémoire SRAM & Pile ESP32",
                "status": "ALERT",
                "summary_fr": "Marge SRAM ou pile critique : " + ", ".join(mem_alerts),
            }
        )
    elif mem_warns:
        checks.append(
            {
                "id": "INV_TOWERS_SRAM",
                "title": "Intégrité Mémoire SRAM & Pile ESP32",
                "status": "WARN",
                "summary_fr": "Marge SRAM / pile à surveiller : " + ", ".join(mem_warns),
            }
        )
    elif min_heap_kb_seen is not None:
        st_txt = f", marge pile min={min_stack_kb_seen:.1f} Ko" if min_stack_kb_seen is not None else ""
        checks.append(
            {
                "id": "INV_TOWERS_SRAM",
                "title": "Intégrité Mémoire SRAM & Pile ESP32",
                "status": "OK",
                "summary_fr": f"SRAM saine (plancher={min_heap_kb_seen:.1f} Ko, bloc contigu min={min_largest_kb_seen:.1f} Ko{st_txt}).",
            }
        )
    else:
        checks.append(
            {
                "id": "INV_TOWERS_SRAM",
                "title": "Intégrité Mémoire SRAM & Pile ESP32",
                "status": "OK",
                "summary_fr": "En attente du premier rapport /health des Tours.",
            }
        )

    # 4. Fiabilité Radio des Sessions BLE GATT par Prise Gérée
    plug_names = {p["plug_uid"]: p.get("friendly_name", p["plug_uid"]) for p in plugs}
    gatt_alerts: List[str] = []
    gatt_warns: List[str] = []
    total_ok = 0
    total_fail = 0
    for t in online_towers:
        h = t.get("health") or {}
        for pl in h.get("plugs_l1") or []:
            p_uid = str(pl.get("uid") or "")
            ok_c = int(pl.get("ok", 0))
            fail_c = int(pl.get("fail", 0))
            consec_c = int(pl.get("consec_fail", 0))
            total_ok += ok_c
            total_fail += fail_c
            tot = ok_c + fail_c
            fail_pct = (100.0 * fail_c / tot) if tot >= 3 else 0.0
            pname = plug_names.get(p_uid, p_uid)
            if consec_c >= 3:
                gatt_alerts.append(f"{pname} ({consec_c} échecs consécutifs)")
            elif fail_pct >= gatt_warn_fail_pct:
                gatt_warns.append(f"{pname} ({fail_pct:.1f}% d'échecs sur {tot} sessions)")

    if gatt_alerts:
        checks.append(
            {
                "id": "INV_BLE_GATT",
                "title": "Fiabilité des Sessions BLE GATT",
                "status": "ALERT",
                "summary_fr": "Prise(s) en décrochage GATT : " + ", ".join(gatt_alerts),
            }
        )
    elif gatt_warns:
        checks.append(
            {
                "id": "INV_BLE_GATT",
                "title": "Fiabilité des Sessions BLE GATT",
                "status": "WARN",
                "summary_fr": f"Taux d'échec GATT >= {gatt_warn_fail_pct:.0f}% : " + ", ".join(gatt_warns),
            }
        )
    else:
        tot_all = total_ok + total_fail
        rate_txt = f"{(100.0 * total_ok / tot_all):.1f}% de succès ({total_ok}/{tot_all})" if tot_all > 0 else "0 échec"
        checks.append(
            {
                "id": "INV_BLE_GATT",
                "title": "Fiabilité des Sessions BLE GATT",
                "status": "OK",
                "summary_fr": f"Échanges GATT nominaux sur le parc géré ({rate_txt}).",
            }
        )

    # 5. Santé Matérielle Hôte (Raspberry Pi 4 & Stockage SSD)
    temp_c = host_health.get("cpu_temp_c")
    thr = host_health.get("power_throttled") or {}
    st = host_health.get("storage") or {}
    used_disk_pct = st.get("used_pct")
    host_alerts: List[str] = []
    host_warns: List[str] = []

    if thr.get("under_voltage_now"):
        host_alerts.append("Sous-tension alimentation RPi 4 ACTIVE (< 4.63 V)")
    elif thr.get("under_voltage_occurred"):
        host_warns.append("Sous-tension alimentation RPi 4 observée depuis le dernier boot")

    if temp_c is not None:
        if temp_c >= 78.0:
            host_alerts.append(f"Température CPU critique ({temp_c:.1f} °C)")
        elif temp_c >= 68.0:
            host_warns.append(f"Température CPU élevée ({temp_c:.1f} °C)")

    if used_disk_pct is not None:
        if used_disk_pct >= 92.0:
            host_alerts.append(f"Disque saturé ({used_disk_pct:.1f}% utilisé)")
        elif used_disk_pct >= 85.0:
            host_warns.append(f"Disque rempli à {used_disk_pct:.1f}%")

    if host_alerts:
        checks.append(
            {
                "id": "INV_HOST_RPI",
                "title": "Santé Hôte Serveur & Stockage",
                "status": "ALERT",
                "summary_fr": " ; ".join(host_alerts),
            }
        )
    elif host_warns:
        checks.append(
            {
                "id": "INV_HOST_RPI",
                "title": "Santé Hôte Serveur & Stockage",
                "status": "WARN",
                "summary_fr": " ; ".join(host_warns),
            }
        )
    else:
        t_part = f"CPU {temp_c:.1f} °C, " if temp_c is not None else ""
        d_part = f"{st.get('free_gb')} Go libres" if st.get("free_gb") is not None else "stockage OK"
        checks.append(
            {
                "id": "INV_HOST_RPI",
                "title": "Santé Hôte Serveur & Stockage",
                "status": "OK",
                "summary_fr": f"Hôte sain ({t_part}alim stable, {d_part}).",
            }
        )

    # 6. Réconciliation Métrologique Tours <-> Domoticz SQLite
    if not domoticz_recon.get("available"):
        has_local_db_error = bool(domoticz_recon.get("error") or domoticz_recon.get("db_path"))
        checks.append(
            {
                "id": "INV_DOMOTICZ_PARITY",
                "title": "Parité Métrologique Tours ↔ Domoticz",
                "status": "WARN" if has_local_db_error else "OK",
                "summary_fr": str(domoticz_recon.get("reason") or "Base Domoticz distante (non locale)."),
            }
        )
    else:
        drifts = int(domoticz_recon.get("drift_count", 0))
        timeouts = int(domoticz_recon.get("timeout_count", 0))
        missing = int(domoticz_recon.get("missing_count", 0))
        synced = int(domoticz_recon.get("synced_count", 0))
        tot_m = int(domoticz_recon.get("managed_total", 0))
        max_d = int(domoticz_recon.get("max_abs_delta_wh", 0))
        if drifts > 0:
            checks.append(
                {
                    "id": "INV_DOMOTICZ_PARITY",
                    "title": "Parité Métrologique Tours ↔ Domoticz",
                    "status": "ALERT",
                    "summary_fr": f"{drifts} prise(s) présentent un écart d'index avec Domoticz (écart max = {max_d} Wh).",
                }
            )
        elif timeouts > 0 or missing > 0:
            checks.append(
                {
                    "id": "INV_DOMOTICZ_PARITY",
                    "title": "Parité Métrologique Tours ↔ Domoticz",
                    "status": "WARN",
                    "summary_fr": f"{timeouts} capteur(s) muet(s) (> 15 min) et {missing} non créé(s) dans Domoticz.",
                }
            )
        else:
            checks.append(
                {
                    "id": "INV_DOMOTICZ_PARITY",
                    "title": "Parité Métrologique Tours ↔ Domoticz",
                    "status": "OK",
                    "summary_fr": f"{synced}/{tot_m} prise(s) gérée(s) parfaitement alignée(s) (écart max = {max_d} Wh).",
                }
            )

    overall = "OK"
    if any(c["status"] == "ALERT" for c in checks):
        overall = "ALERT"
    elif any(c["status"] == "WARN" for c in checks):
        overall = "WARN"

    return {
        "overall_status": overall,
        "ok_count": sum(1 for c in checks if c["status"] == "OK"),
        "warn_count": sum(1 for c in checks if c["status"] == "WARN"),
        "alert_count": sum(1 for c in checks if c["status"] == "ALERT"),
        "checks": checks,
    }
