"""
Stockage SQLite léger pour SEMNetworkController (webapp/storage.py).
Rôle strictement circonscrit à la profondeur temporelle (conformément à docs/web_console_architecture.md § 1.2) :
  1. Échantillons glissants RSSI (calcul d'écart-type / stabilité radio et courbe 24h).
  2. Journal chronologique d'audit (événements, recommandations, décisions, changements de configuration).
La vérité de l'état présent reste portée à 100 % par les messages MQTT Retained sur Mosquitto.
"""

from __future__ import annotations

import json
import math
import sqlite3
import threading
import time
from datetime import datetime, timezone
from pathlib import Path
from typing import Any, Dict, List, Optional, Tuple


def now_iso_local() -> str:
    return datetime.now().astimezone().isoformat(timespec="seconds")


class LocalHistoryStore:
    # Échantillonnage max en base : 1 point toutes les 60 s par couple (tour, prise) pour préserver le disque
    MIN_SAMPLE_INTERVAL_SEC = 60
    RETENTION_DAYS_RSSI = 15
    RETENTION_DAYS_HEALTH_FINE = 30
    RETENTION_DAYS_HEALTH_HOURLY = 180
    MAX_AUDIT_ROWS = 2000

    def __init__(self, db_path: Path) -> None:
        self.db_path = db_path
        self._lock = threading.Lock()
        self._last_sample_ts: Dict[Tuple[str, str], float] = {}
        self._last_purge_ts: float = 0.0
        self._last_hourly_health_bucket: int = -1
        self._init_schema()

    def _connect(self) -> sqlite3.Connection:
        conn = sqlite3.connect(str(self.db_path), timeout=10.0)
        conn.row_factory = sqlite3.Row
        conn.execute("PRAGMA journal_mode=WAL;")
        conn.execute("PRAGMA synchronous=NORMAL;")
        return conn

    def _init_schema(self) -> None:
        with self._lock, self._connect() as conn:
            conn.executescript(
                """
                CREATE TABLE IF NOT EXISTS rssi_samples (
                    ts_epoch INTEGER NOT NULL,
                    tower_uid TEXT NOT NULL,
                    plug_mac TEXT NOT NULL,
                    avg_rssi REAL NOT NULL,
                    last_rssi INTEGER NOT NULL
                );
                CREATE INDEX IF NOT EXISTS idx_rssi_pair_ts
                    ON rssi_samples(tower_uid, plug_mac, ts_epoch);

                CREATE TABLE IF NOT EXISTS audit_events (
                    id INTEGER PRIMARY KEY AUTOINCREMENT,
                    ts_iso TEXT NOT NULL,
                    ts_epoch INTEGER NOT NULL,
                    pillar TEXT NOT NULL,
                    category TEXT NOT NULL,
                    actor TEXT NOT NULL,
                    target_uid TEXT,
                    summary_fr TEXT NOT NULL,
                    details_json TEXT
                );
                CREATE INDEX IF NOT EXISTS idx_audit_ts
                    ON audit_events(ts_epoch DESC);

                CREATE TABLE IF NOT EXISTS health_snapshots (
                    id INTEGER PRIMARY KEY AUTOINCREMENT,
                    ts_epoch INTEGER NOT NULL,
                    ts_iso TEXT NOT NULL,
                    overall_status TEXT NOT NULL,
                    is_hourly_anchor INTEGER NOT NULL DEFAULT 0,
                    metrics_json TEXT NOT NULL
                );
                CREATE INDEX IF NOT EXISTS idx_health_ts
                    ON health_snapshots(ts_epoch DESC);
                """
            )

    def record_rssi_batch(self, tower_uid: str, items: List[Dict[str, Any]]) -> None:
        now = time.time()
        to_insert: List[Tuple[int, str, str, float, int]] = []
        for it in items:
            mac = str(it.get("mac", "")).lower().strip()
            age_s = int(it.get("age_s", 9999))
            if not mac or age_s > 60:
                continue
            key = (tower_uid, mac)
            last_t = self._last_sample_ts.get(key, 0.0)
            if (now - last_t) < self.MIN_SAMPLE_INTERVAL_SEC:
                continue
            self._last_sample_ts[key] = now
            avg_rssi = float(it.get("avg_rssi", it.get("rssi", -100)))
            last_rssi = int(it.get("rssi", round(avg_rssi)))
            to_insert.append((int(now), tower_uid, mac, avg_rssi, last_rssi))

        if not to_insert:
            return

        with self._lock, self._connect() as conn:
            conn.executemany(
                "INSERT INTO rssi_samples(ts_epoch, tower_uid, plug_mac, avg_rssi, last_rssi) VALUES (?, ?, ?, ?, ?)",
                to_insert,
            )
            if (now - self._last_purge_ts) > 3600:
                self._last_purge_ts = now
                cutoff = int(now - self.RETENTION_DAYS_RSSI * 86400)
                conn.execute("DELETE FROM rssi_samples WHERE ts_epoch < ?", (cutoff,))

    def get_window_stability(
        self, tower_uid: str, plug_mac: str, window_minutes: int = 20
    ) -> Dict[str, Optional[float]]:
        cutoff = int(time.time() - max(5, window_minutes) * 60)
        mac = plug_mac.lower().strip()
        with self._lock, self._connect() as conn:
            rows = conn.execute(
                "SELECT avg_rssi FROM rssi_samples WHERE tower_uid=? AND plug_mac=? AND ts_epoch>=? ORDER BY ts_epoch ASC",
                (tower_uid, mac, cutoff),
            ).fetchall()

        vals = [float(r["avg_rssi"]) for r in rows]
        if not vals:
            return {"samples": 0, "mean_dbm": None, "std_db": None, "min_dbm": None, "max_dbm": None}

        mean_v = sum(vals) / len(vals)
        if len(vals) >= 2:
            variance = sum((v - mean_v) ** 2 for v in vals) / len(vals)
            std_v = round(math.sqrt(variance), 2)
        else:
            std_v = 0.0

        return {
            "samples": len(vals),
            "mean_dbm": round(mean_v, 1),
            "std_db": std_v,
            "min_dbm": round(min(vals), 1),
            "max_dbm": round(max(vals), 1),
        }

    def get_rssi_series(
        self, plug_mac: str, hours: int = 24
    ) -> Dict[str, List[Dict[str, Any]]]:
        cutoff = int(time.time() - max(1, min(hours, 336)) * 3600)
        mac = plug_mac.lower().strip()
        with self._lock, self._connect() as conn:
            rows = conn.execute(
                """
                SELECT ts_epoch, tower_uid, avg_rssi, last_rssi
                FROM rssi_samples
                WHERE plug_mac=? AND ts_epoch>=?
                ORDER BY ts_epoch ASC
                """,
                (mac, cutoff),
            ).fetchall()

        by_tower: Dict[str, List[Dict[str, Any]]] = {}
        for r in rows:
            t_uid = str(r["tower_uid"])
            by_tower.setdefault(t_uid, []).append(
                {
                    "ts": int(r["ts_epoch"]),
                    "avg_rssi": round(float(r["avg_rssi"]), 1),
                    "last_rssi": int(r["last_rssi"]),
                }
            )
        return by_tower

    def add_audit_event(
        self,
        pillar: str,
        category: str,
        actor: str,
        summary_fr: str,
        target_uid: str = "",
        details: Optional[Dict[str, Any]] = None,
    ) -> Dict[str, Any]:
        ts_iso = now_iso_local()
        ts_epoch = int(time.time())
        details_str = json.dumps(details or {}, ensure_ascii=False)
        with self._lock, self._connect() as conn:
            cur = conn.execute(
                """
                INSERT INTO audit_events(ts_iso, ts_epoch, pillar, category, actor, target_uid, summary_fr, details_json)
                VALUES (?, ?, ?, ?, ?, ?, ?, ?)
                """,
                (ts_iso, ts_epoch, pillar, category, actor, target_uid, summary_fr, details_str),
            )
            row_id = int(cur.lastrowid or 0)
            conn.execute(
                """
                DELETE FROM audit_events
                WHERE id NOT IN (SELECT id FROM audit_events ORDER BY id DESC LIMIT ?)
                """,
                (self.MAX_AUDIT_ROWS,),
            )

        return {
            "id": row_id,
            "ts_iso": ts_iso,
            "ts_epoch": ts_epoch,
            "pillar": pillar,
            "category": category,
            "actor": actor,
            "target_uid": target_uid,
            "summary_fr": summary_fr,
            "details": details or {},
        }

    def list_audit_events(self, limit: int = 80, pillar: Optional[str] = None) -> List[Dict[str, Any]]:
        lim = max(1, min(limit, 500))
        with self._lock, self._connect() as conn:
            if pillar:
                rows = conn.execute(
                    "SELECT * FROM audit_events WHERE pillar=? ORDER BY id DESC LIMIT ?",
                    (pillar, lim),
                ).fetchall()
            else:
                rows = conn.execute(
                    "SELECT * FROM audit_events ORDER BY id DESC LIMIT ?",
                    (lim,),
                ).fetchall()

        out: List[Dict[str, Any]] = []
        for r in rows:
            try:
                det = json.loads(r["details_json"]) if r["details_json"] else {}
            except Exception:
                det = {}
            out.append(
                {
                    "id": int(r["id"]),
                    "ts_iso": str(r["ts_iso"]),
                    "ts_epoch": int(r["ts_epoch"]),
                    "pillar": str(r["pillar"]),
                    "category": str(r["category"]),
                    "actor": str(r["actor"]),
                    "target_uid": str(r["target_uid"] or ""),
                    "summary_fr": str(r["summary_fr"]),
                    "details": det,
                }
            )
        return out

    def record_health_snapshot(self, overall_status: str, metrics: Dict[str, Any]) -> None:
        now = int(time.time())
        ts_iso = now_iso_local()
        hour_bucket = now // 3600
        is_anchor = 0
        with self._lock, self._connect() as conn:
            if self._last_hourly_health_bucket < 0:
                row = conn.execute(
                    "SELECT ts_epoch FROM health_snapshots WHERE is_hourly_anchor = 1 ORDER BY ts_epoch DESC LIMIT 1"
                ).fetchone()
                if row:
                    self._last_hourly_health_bucket = int(row["ts_epoch"]) // 3600
            if hour_bucket != self._last_hourly_health_bucket:
                is_anchor = 1
                self._last_hourly_health_bucket = hour_bucket

            payload_str = json.dumps(metrics, ensure_ascii=False, separators=(",", ":"))
            conn.execute(
                """
                INSERT INTO health_snapshots(ts_epoch, ts_iso, overall_status, is_hourly_anchor, metrics_json)
                VALUES (?, ?, ?, ?, ?)
                """,
                (now, ts_iso, overall_status, is_anchor, payload_str),
            )
            # Rétention étagée :
            #  - 30 jours complets au pas fin (ex. 5 min)
            #  - 30 à 180 jours condensés à 1 point d'ancrage par heure
            fine_cutoff = now - self.RETENTION_DAYS_HEALTH_FINE * 86400
            hourly_cutoff = now - self.RETENTION_DAYS_HEALTH_HOURLY * 86400
            conn.execute(
                "DELETE FROM health_snapshots WHERE ts_epoch < ? AND is_hourly_anchor = 0",
                (fine_cutoff,),
            )
            conn.execute(
                "DELETE FROM health_snapshots WHERE ts_epoch < ?",
                (hourly_cutoff,),
            )

    def get_health_history_summary(self, hours: int = 24) -> Dict[str, Any]:
        cutoff = int(time.time() - max(1, min(hours, 24 * 180)) * 3600)
        with self._lock, self._connect() as conn:
            rows = conn.execute(
                """
                SELECT ts_epoch, ts_iso, overall_status, metrics_json
                FROM health_snapshots
                WHERE ts_epoch >= ?
                ORDER BY ts_epoch ASC
                """,
                (cutoff,),
            ).fetchall()

        total = len(rows)
        ok_cnt = 0
        warn_cnt = 0
        alert_cnt = 0
        max_cpu_temp: Optional[float] = None
        min_heap_by_tower: Dict[str, float] = {}
        max_frag_by_tower: Dict[str, float] = {}
        max_domoticz_delta_wh = 0

        for r in rows:
            st = str(r["overall_status"])
            if st == "OK":
                ok_cnt += 1
            elif st == "WARN":
                warn_cnt += 1
            else:
                alert_cnt += 1

            try:
                m = json.loads(r["metrics_json"])
            except Exception:
                continue

            cpu_t = m.get("host", {}).get("cpu_temp_c")
            if cpu_t is not None:
                val_t = float(cpu_t)
                if max_cpu_temp is None or val_t > max_cpu_temp:
                    max_cpu_temp = round(val_t, 1)

            dom_d = int(m.get("domoticz", {}).get("max_abs_delta_wh", 0) or 0)
            if dom_d > max_domoticz_delta_wh:
                max_domoticz_delta_wh = dom_d

            for t_uid, tm in (m.get("towers") or {}).items():
                min_kb = tm.get("min_free_kb")
                frag_p = tm.get("frag_pct")
                if min_kb is not None:
                    v_kb = float(min_kb)
                    if t_uid not in min_heap_by_tower or v_kb < min_heap_by_tower[t_uid]:
                        min_heap_by_tower[t_uid] = round(v_kb, 1)
                if frag_p is not None:
                    v_fg = float(frag_p)
                    if t_uid not in max_frag_by_tower or v_fg > max_frag_by_tower[t_uid]:
                        max_frag_by_tower[t_uid] = round(v_fg, 1)

        return {
            "window_hours": hours,
            "samples_count": total,
            "ok_samples": ok_cnt,
            "warn_samples": warn_cnt,
            "alert_samples": alert_cnt,
            "max_host_cpu_temp_c": max_cpu_temp,
            "max_domoticz_abs_delta_wh": max_domoticz_delta_wh,
            "min_heap_kb_by_tower": min_heap_by_tower,
            "max_frag_pct_by_tower": max_frag_by_tower,
        }

    def list_recent_health_snapshots(self, limit: int = 72) -> List[Dict[str, Any]]:
        lim = max(1, min(limit, 500))
        with self._lock, self._connect() as conn:
            rows = conn.execute(
                """
                SELECT id, ts_epoch, ts_iso, overall_status, is_hourly_anchor, metrics_json
                FROM health_snapshots
                ORDER BY ts_epoch DESC
                LIMIT ?
                """,
                (lim,),
            ).fetchall()

        out: List[Dict[str, Any]] = []
        for r in rows:
            try:
                m = json.loads(r["metrics_json"])
            except Exception:
                m = {}
            out.append(
                {
                    "id": int(r["id"]),
                    "ts_epoch": int(r["ts_epoch"]),
                    "ts_iso": str(r["ts_iso"]),
                    "overall_status": str(r["overall_status"]),
                    "is_hourly_anchor": bool(r["is_hourly_anchor"]),
                    "metrics": m,
                }
            )
        return out
