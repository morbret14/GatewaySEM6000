"""
Contrôleur central SEMNetworkController (webapp/controller.py).
Connecté au broker Mosquitto comme source de vérité d'état (messages Retained) :
  - Agrège en temps réel les observations des Tours ESP32-S3 (status, config/current, telemetry, passive_scan).
  - Gère les 4 Piliers de Gouvernance : État Observé, Politiques, Recommandations explicables, Décisions réversibles.
  - Pilote le paramétrage des Tours et la pré-configuration matérielle des prises SEM6000 (LED Ring, Pmax, Tarif 0.10 €/kWh).
"""

from __future__ import annotations

import asyncio
import copy
import hashlib
import json
import os
import re
import secrets
import socket
import threading
import time
from datetime import datetime
from pathlib import Path
from typing import Any, Dict, List, Optional, Set, Tuple

import paho.mqtt.client as mqtt

from diagnostics import (
    collect_host_health,
    evaluate_system_invariants,
    reconcile_domoticz_sqlite,
    resolve_domoticz_db_path,
)
from scoring import SLEEP_MODES, compute_affinity_score
from storage import LocalHistoryStore, now_iso_local
from vault import (
    FleetBackupVault,
    build_restore_preview,
    resolve_backup_root_dir,
    verify_and_normalize_backup,
)

CONSOLE_VERSION = "0.2.9"


DEFAULT_OBSERVABILITY_POLICY: Dict[str, Any] = {
    "schema_version": 1,
    "updated_at": "",
    "updated_by": "system_default",
    "check_period_min": 5,
    "domoticz_wh_tolerance": 15,
    "gatt_warn_fail_pct": 15,
    "learning_mode": "OFF",        # "OFF" | "TTL_24H" | "TTL_7D" | "PERMANENT"
    "learning_active": False,
    "learning_scope": "all",       # "all" | "<tower_uid>" | "<plug_uid>"
    "learning_expires_epoch": 0,
}


def derive_default_network_policy(broker_hosts: List[str], broker_port: int) -> Dict[str, Any]:
    loopbacks = {"127.0.0.1", "localhost", "::1", "0.0.0.0"}
    lan_hosts: List[str] = []
    for raw in broker_hosts:
        h = str(raw or "").strip()
        if h and h.lower() not in loopbacks and h not in lan_hosts:
            lan_hosts.append(h)
    return {
        "schema_version": 1,
        "updated_at": "",
        "updated_by": "system_default",
        "broker_primary_host": lan_hosts[0] if len(lan_hosts) >= 1 else "",
        "broker_secondary_host": lan_hosts[1] if len(lan_hosts) >= 2 else "",
        "broker_port": int(broker_port or 1883),
    }


DEFAULT_GLOBAL_POLICY: Dict[str, Any] = {
    "schema_version": 1,
    "updated_at": "",
    "updated_by": "system_default",
    "radio_rules": {
        "min_manageable_rssi_dbm": -90,
        "good_rssi_dbm": -82,
        "handover_min_gain_db": 8,
        "handover_observation_window_min": 20,
    },
    "capacity_rules": {
        "max_plugs_per_tower": 6,
        "max_ble_channel_busy_pct": 35,
        "rebalance_min_diff_plugs": 2,
    },
    "lifecycle_rules": {
        "tower_offline_failover_sec": 180,
        "plug_inactive_warning_hours": 24,
        "plug_abandon_recommend_days": 14,
    },
    "autonomy_modes": {
        "new_plug_adoption": "MANUAL_ONLY",
        "better_rssi_transfer": "RECOMMEND_ONLY",
        "load_rebalancing": "RECOMMEND_ONLY",
        "tower_crash_failover": "RECOMMEND_ONLY",
        "tower_recovery_failback": "RECOMMEND_ONLY",
        "inactive_plug_abandon": "RECOMMEND_ONLY",
    },
}


def default_plug_hardware_config() -> Dict[str, Any]:
    """Valeurs matérielles par défaut adaptées au contexte français (HC désactivées + tarif pivot 0.10 €/kWh)."""
    return {
        "sync_ble_name": True,
        "led_ring_enabled": True,
        "overload_pmax_w": 3680,
        "tariff_policy": {
            "reduced_period_enabled": False,
            "standard_eur_per_kwh": 0.10,
            "reduced_eur_per_kwh": 0.10,
            "single_window_start": "22:00",
            "single_window_end": "06:00",
        },
    }


def mac_to_plug_uid(mac: str) -> str:
    clean = "".join(c for c in mac.lower() if c in "0123456789abcdef")
    return f"sem_plug_{clean}"


def normalize_mac(mac: str) -> str:
    clean = "".join(c for c in mac.lower() if c in "0123456789abcdef")
    if len(clean) == 12:
        return ":".join(clean[i : i + 2] for i in range(0, 12, 2))
    return mac.lower().strip()


def parse_pin_hex32(pin_hex: str) -> int:
    s = str(pin_hex or "").strip()
    if s.lower().startswith("0x"):
        s = s[2:]
    if len(s) != 8 or any(c not in "0123456789abcdefABCDEF" for c in s):
        raise ValueError("Le code PIN 32 bits doit comporter exactement 8 caractères hexadécimaux (0..F), ex: A7F39C12.")
    return int(s, 16) & 0xFFFFFFFF


def compute_pin_fingerprint_tag(pin: int) -> str:
    """Empreinte FNV-1a salée non réversible, strictement identique à SEMTowerMqttNode::computePinFingerprintTag()."""
    pin32 = int(pin) & 0xFFFFFFFF
    if pin32 == 0:
        return "0000_USINE"
    h = 2166136261
    salt = (0x5E, 0x46, 0x32, 0xB9)
    for _ in range(2):
        for b in (3, 2, 1, 0):
            byte_val = ((pin32 >> (b * 8)) & 0xFF) ^ salt[b]
            h = ((h ^ byte_val) * 16777619) & 0xFFFFFFFF
    tag16 = ((h >> 16) ^ h) & 0xFFFF
    return f"PIN32-#{tag16:04X}"


def pin_has_non_bcd_hex_digit(pin_hex: str) -> bool:
    s = str(pin_hex or "").strip().upper()
    if s.startswith("0X"):
        s = s[2:]
    return any(c in "ABCDEF" for c in s)


class SEMNetworkController:
    def __init__(
        self,
        *,
        broker_hosts: List[str],
        broker_port: int,
        mqtt_user: str,
        mqtt_password: str,
        db_path: Path,
        known_macs_file: Optional[Path] = None,
        env_file: Optional[Path] = None,
        initial_park_pin_hex: str = "",
        ota_staging_dir: Optional[Path] = None,
        pio_default_bin_path: Optional[Path] = None,
        http_port: int = 8090,
    ) -> None:
        self.broker_hosts = [h.strip() for h in broker_hosts if h.strip()] or ["127.0.0.1"]
        self.broker_port = broker_port
        self.mqtt_user = mqtt_user
        self.mqtt_password = mqtt_password
        self.known_macs_file = known_macs_file
        self.env_file = env_file
        self.ota_staging_dir = ota_staging_dir
        self.pio_default_bin_path = pio_default_bin_path
        self.http_port = int(http_port or 8090)
        self._ota_tokens: Dict[str, float] = {}

        # Secret PIN 32 bits du parc (chargé depuis webapp/.env, jamais exposé sur MQTT Retained ni dans l'API)
        self._park_pin_hex: str = "00000000"
        self._park_pin_int: int = 0
        if initial_park_pin_hex.strip():
            try:
                val = parse_pin_hex32(initial_park_pin_hex)
                self._park_pin_int = val
                self._park_pin_hex = f"{val:08X}"
            except ValueError:
                pass
        if self.env_file and self.env_file.exists():
            try:
                os.chmod(self.env_file, 0o600)
            except OSError:
                pass

        self.store = LocalHistoryStore(db_path)
        self._lock = threading.RLock()

        # État en mémoire vive (hydraté à 100 % depuis Mosquitto Retained)
        self.mqtt_connected: bool = False
        self.active_broker_host: str = ""
        self.last_mqtt_rx_ts: float = 0.0

        self.towers: Dict[str, Dict[str, Any]] = {}
        self.plug_Observations: Dict[str, Dict[str, Dict[str, Any]]] = {}  # plug_uid -> {tower_uid -> obs}
        self.plug_meta_seen: Dict[str, Dict[str, Any]] = {}  # plug_uid -> {mac, hw, first_seen_ts, last_seen_ts}
        self.plug_registry: Dict[str, Dict[str, Any]] = {}  # plug_uid -> registry JSON
        self.plug_hw_desired: Dict[str, Dict[str, Any]] = {}  # plug_uid -> hardware_config
        self.plug_hw_reported: Dict[str, Dict[str, Any]] = {}  # plug_uid -> hardware_config/current
        self.plug_live_telemetry: Dict[str, Dict[str, Any]] = {}  # plug_uid -> state/telemetry + rx_ts
        self.plug_energy_mirror: Dict[str, Dict[str, Any]] = {}  # plug_uid -> energy_mirror JSON
        self.plug_availability: Dict[str, str] = {}  # plug_uid -> "online" | "offline"
        self.plug_observed_relay: Dict[str, str] = {}  # plug_uid -> "ON" | "OFF"
        self.plug_sanitized_once: Set[str] = set()
        self._pending_pin_release_by_tower: Dict[str, Set[str]] = {}
        self._last_pin_autopush_by_tower: Dict[str, float] = {}
        self._last_mains_voltage_pub_ts: float = 0.0
        self._mains_voltage_v: Optional[float] = None
        self.decisions: Dict[str, Dict[str, Any]] = {}  # plug_uid -> decision JSON
        self.recommendations: Dict[str, Dict[str, Any]] = {}  # rec_id -> recommendation JSON
        self.policy: Dict[str, Any] = copy.deepcopy(DEFAULT_GLOBAL_POLICY)
        self._policy_seen_on_broker: bool = False
        self.observability_policy: Dict[str, Any] = copy.deepcopy(DEFAULT_OBSERVABILITY_POLICY)
        self._obs_policy_seen_on_broker: bool = False
        self.network_policy: Dict[str, Any] = derive_default_network_policy(self.broker_hosts, self.broker_port)
        self._net_policy_seen_on_broker: bool = False
        self._started_ts: float = time.time()
        self._mqtt_disconnect_count: int = 0
        self._had_mqtt_once: bool = False
        self._domoticz_db_path: Optional[Path] = resolve_domoticz_db_path()
        self._last_diag_check_ts: float = 0.0
        self._last_alert_ids_logged: Set[str] = set()
        self._last_diagnostics_state: Dict[str, Any] = {}

        # Coffre-Fort d'État MQTT Retained & Sauvegardes Jumelles Domoticz (BKL-014)
        backup_root = resolve_backup_root_dir(
            domoticz_db_path=self._domoticz_db_path,
            project_root=db_path.resolve().parent.parent,
        )
        self.vault = FleetBackupVault(
            backup_root=backup_root,
            domoticz_db_path=self._domoticz_db_path,
        )
        self._mqtt_connected_since_ts: float = 0.0
        self._broker_virgin_checked: bool = False
        self._broker_virgin_alert: bool = False
        self._broker_virgin_note_fr: str = ""
        self._initial_latest_written: bool = False
        self._first_hourly_twin_logged: bool = False

        # Diffusion SSE temps réel vers les onglets navigateurs ouverts
        self._loop: Optional[asyncio.AbstractEventLoop] = None
        self._sse_subscribers: Set[asyncio.Queue] = set()
        self._last_matrix_pub_ts: float = 0.0

        client_id = f"sem_net_ctrl_{os.getpid()}"
        if hasattr(mqtt, "CallbackAPIVersion"):
            self._client = mqtt.Client(mqtt.CallbackAPIVersion.VERSION2, client_id=client_id)
        else:
            self._client = mqtt.Client(client_id=client_id)

        if self.mqtt_user:
            self._client.username_pw_set(self.mqtt_user, self.mqtt_password)

        self._client.reconnect_delay_set(min_delay=2, max_delay=15)
        self._client.on_connect = self._on_connect
        self._client.on_disconnect = self._on_disconnect
        self._client.on_message = self._on_message

        self._bg_stop = threading.Event()
        self._bg_thread: Optional[threading.Thread] = None

    # ------------------------------------------------------------------
    # Cycle de vie & Sélection du meilleur hôte Broker (Local / Ethernet / Wi-Fi)
    # ------------------------------------------------------------------
    def _select_reachable_broker(self) -> str:
        for host in self.broker_hosts:
            try:
                with socket.create_connection((host, self.broker_port), timeout=0.8):
                    return host
            except OSError:
                continue
        return self.broker_hosts[0]

    def start(self, loop: asyncio.AbstractEventLoop) -> None:
        self._loop = loop
        chosen = self._select_reachable_broker()
        self.active_broker_host = chosen
        self._client.connect_async(chosen, self.broker_port, keepalive=30)
        self._client.loop_start()

        self._bg_stop.clear()
        self._bg_thread = threading.Thread(target=self._periodic_worker, name="sem-ctrl-worker", daemon=True)
        self._bg_thread.start()

    def stop(self) -> None:
        self._bg_stop.set()
        try:
            self._client.loop_stop()
            self._client.disconnect()
        except Exception:
            pass

    def _periodic_worker(self) -> None:
        """Évalue périodiquement les recommandations, rafraîchit radio_matrix, gère BKL-014 et exécute les sondes BKL-013."""
        time.sleep(2.5)
        while not self._bg_stop.is_set():
            try:
                now = time.time()
                if self.mqtt_connected:
                    # 0. Bouclier Broker Vierge & Ombre Portée Domoticz (BKL-014) après hydratation Retained (>= 5 s)
                    self._check_empty_broker_guard_and_sync_vault(now)

                    with self._lock:
                        hydrated_ready = (
                            self._mqtt_connected_since_ts > 0.0
                            and (now - self._mqtt_connected_since_ts) >= 5.0
                            and not self._broker_virgin_alert
                        )

                    if hydrated_ready:
                        if not self._policy_seen_on_broker:
                            with self._lock:
                                self._policy_seen_on_broker = True
                                if not self.policy.get("updated_at"):
                                    self.policy["updated_at"] = now_iso_local()
                                pol_copy = copy.deepcopy(self.policy)
                            self._publish_json("sem6000/policies/global", pol_copy, retain=True)

                        if not self._obs_policy_seen_on_broker:
                            with self._lock:
                                self._obs_policy_seen_on_broker = True
                                if not self.observability_policy.get("updated_at"):
                                    self.observability_policy["updated_at"] = now_iso_local()
                                obs_copy = copy.deepcopy(self.observability_policy)
                            self._publish_json("sem6000/policies/observability", obs_copy, retain=True)

                        if not self._net_policy_seen_on_broker:
                            with self._lock:
                                self._net_policy_seen_on_broker = True
                                if not self.network_policy.get("updated_at"):
                                    self.network_policy["updated_at"] = now_iso_local()
                                net_copy = copy.deepcopy(self.network_policy)
                            if net_copy.get("broker_primary_host") or net_copy.get("broker_secondary_host"):
                                self._publish_json("sem6000/policies/network", net_copy, retain=True)

                        self._check_observability_ttl_expiration(now)
                        self._evaluate_recommendations_and_publish_matrix()

                # Exécution permanente Niveau 1 : premier passage rapide à T+6s puis selon check_period_min (défaut 5 min)
                with self._lock:
                    period_sec = max(60, int(self.observability_policy.get("check_period_min", 5)) * 60)
                    last_chk = self._last_diag_check_ts
                if last_chk == 0.0 and (now - self._started_ts) >= 6.0:
                    self.run_diagnostics_check(record_snapshot=True)
                elif last_chk > 0.0 and (now - last_chk) >= period_sec:
                    self.run_diagnostics_check(record_snapshot=True)
            except Exception:
                pass
            self._bg_stop.wait(15.0)

    # ------------------------------------------------------------------
    # Gestionnaires MQTT (compatibles paho-mqtt v1.6 et v2.x)
    # ------------------------------------------------------------------
    def _on_connect(self, client: mqtt.Client, userdata: Any, flags: Any, rc: Any, *args: Any) -> None:
        ok = (rc == 0) or (hasattr(rc, "is_failure") and not rc.is_failure)
        with self._lock:
            self.mqtt_connected = bool(ok)
        if ok:
            with self._lock:
                self._had_mqtt_once = True
                self._mqtt_connected_since_ts = time.time()
                self._broker_virgin_checked = False
            client.subscribe(
                [
                    ("sem6000/towers/+/status", 1),
                    ("sem6000/towers/+/config/current", 1),
                    ("sem6000/towers/+/ota/status", 1),
                    ("sem6000/towers/+/health", 1),
                    ("sem6000/towers/+/telemetry", 0),
                    ("sem6000/towers/+/passive_scan", 0),
                    ("sem6000/towers/+/assigned_pool", 1),
                    ("sem6000/towers/+/active_pool", 1),
                    ("sem6000/plugs/+/registry", 1),
                    ("sem6000/plugs/+/hardware_config", 1),
                    ("sem6000/plugs/+/hardware_config/current", 1),
                    ("sem6000/plugs/+/availability", 1),
                    ("sem6000/plugs/+/energy_mirror", 1),
                    ("sem6000/plugs/+/state/relay", 1),
                    ("sem6000/plugs/+/state/telemetry", 1),
                    ("sem6000/policies/global", 1),
                    ("sem6000/policies/observability", 1),
                    ("sem6000/policies/network", 1),
                    ("sem6000/recommendations/+", 1),
                    ("sem6000/decisions/assignments/+", 1),
                ]
            )
            self._publish_mains_voltage_autodiscovery()
            self.store.add_audit_event(
                pillar="OBSERVED",
                category="BROKER_CONNECTED",
                actor="controller",
                summary_fr=f"Contrôleur connecté au broker MQTT {self.active_broker_host}:{self.broker_port}.",
            )
        self._notify_sse("mqtt_status")

    def _on_disconnect(self, client: mqtt.Client, userdata: Any, *args: Any) -> None:
        with self._lock:
            if self.mqtt_connected and self._had_mqtt_once:
                self._mqtt_disconnect_count += 1
            self.mqtt_connected = False
        self._notify_sse("mqtt_status")

    def _on_message(self, client: mqtt.Client, userdata: Any, msg: mqtt.MQTTMessage) -> None:
        topic = msg.topic
        raw = msg.payload.decode("utf-8", errors="replace").strip()
        now = time.time()
        with self._lock:
            self.last_mqtt_rx_ts = now

        parts = topic.split("/")
        try:
            # 1. Topics Tours : sem6000/towers/<tower_uid>/...
            if len(parts) >= 4 and parts[0] == "sem6000" and parts[1] == "towers":
                tower_uid = parts[2]
                sub = "/".join(parts[3:])
                self._handle_tower_message(tower_uid, sub, raw, now, is_retained=bool(msg.retain))
                return

            # 2. Topics Prises : sem6000/plugs/<plug_uid>/...
            if len(parts) >= 4 and parts[0] == "sem6000" and parts[1] == "plugs":
                plug_uid = parts[2]
                sub = "/".join(parts[3:])
                self._handle_plug_message(plug_uid, sub, raw, now, is_retained=bool(msg.retain))
                return

            # 3. Politique Globale : sem6000/policies/global
            if topic == "sem6000/policies/global" and raw:
                data = json.loads(raw)
                with self._lock:
                    self._policy_seen_on_broker = True
                    self.policy = self._merge_policy(data)
                self._notify_sse("policy_updated")
                return

            # 3-bis. Politique d'Observabilité & Sondes (BKL-013) : sem6000/policies/observability
            if topic == "sem6000/policies/observability" and raw:
                data = json.loads(raw)
                with self._lock:
                    self._obs_policy_seen_on_broker = True
                    self.observability_policy = self._merge_observability_policy(data)
                self._notify_sse("observability_updated")
                return

            # 3-ter. Politique Réseau Multi-Interfaces Broker (BKL-009) : sem6000/policies/network
            if topic == "sem6000/policies/network" and raw:
                data = json.loads(raw)
                with self._lock:
                    self._net_policy_seen_on_broker = True
                    self.network_policy = self._merge_network_policy(data)
                self._notify_sse("network_policy_updated")
                return

            # 4. Recommandations : sem6000/recommendations/<rec_id>
            if len(parts) == 3 and parts[0] == "sem6000" and parts[1] == "recommendations":
                rec_id = parts[2]
                with self._lock:
                    if not raw:
                        self.recommendations.pop(rec_id, None)
                    else:
                        self.recommendations[rec_id] = json.loads(raw)
                self._notify_sse("recommendations_updated")
                return

            # 5. Décisions d'affectation : sem6000/decisions/assignments/<plug_uid>
            if len(parts) == 4 and parts[0] == "sem6000" and parts[1] == "decisions" and parts[2] == "assignments":
                plug_uid = parts[3]
                with self._lock:
                    if not raw:
                        self.decisions.pop(plug_uid, None)
                    else:
                        self.decisions[plug_uid] = json.loads(raw)
                        if self._broker_virgin_alert:
                            self._broker_virgin_alert = False
                            self._broker_virgin_note_fr = ""
                self._notify_sse("decisions_updated")
                return
        except Exception:
            pass

    @staticmethod
    def _normalize_tower_mode(raw_mode: str) -> Tuple[str, str]:
        if raw_mode in SLEEP_MODES:
            return "Sommeil_Reserve", "Sommeil (Réserve auto-réveillable)"
        if raw_mode == "Pause_BLE_15m":
            return "Pause_BLE_15m", "En service · Pause GATT 15m"
        return "Nominal", "En service · Nominal"

    def _ensure_tower_slot(self, tower_uid: str) -> Dict[str, Any]:
        t = self.towers.get(tower_uid)
        if t is None:
            t = {
                "tower_uid": tower_uid,
                "friendly_name": tower_uid,
                "status": "unknown",
                "config_current": {},
                "telemetry": {},
                "assigned_pool": [],
                "active_pool": [],
                "unassigned_count": 0,
                "last_seen_ts": 0.0,
                "offline_since_ts": 0.0,
                "observed_mode": "",
                "observed_ble_active": None,
                "observed_wifi_ssid": "",
                "observed_broker": "",
                "ota_status": {},
                "health": {},
            }
            self.towers[tower_uid] = t
        return t

    def _record_observed_tower_mode_if_changed(
        self,
        tower_uid: str,
        raw_mode: Optional[str],
        raw_ble_active: Optional[bool],
        *,
        is_retained: bool = False,
    ) -> None:
        if not raw_mode:
            return
        norm_mode, new_label = self._normalize_tower_mode(str(raw_mode))
        eff_ble = False if norm_mode == "Sommeil_Reserve" else (True if raw_ble_active is None else bool(raw_ble_active))

        should_emit = False
        prev_label = ""
        fname = tower_uid

        with self._lock:
            t = self._ensure_tower_slot(tower_uid)
            fname = t.get("friendly_name", tower_uid)
            prev_mode = str(t.get("observed_mode") or "")
            prev_ble = t.get("observed_ble_active")

            if not prev_mode:
                t["observed_mode"] = norm_mode
                t["observed_ble_active"] = eff_ble
                if not is_retained:
                    should_emit = True
            elif prev_mode != norm_mode or prev_ble != eff_ble:
                _, prev_label = self._normalize_tower_mode(prev_mode)
                t["observed_mode"] = norm_mode
                t["observed_ble_active"] = eff_ble
                should_emit = True

        if should_emit:
            ble_txt = "scanner BLE actif" if eff_ble else "scanner BLE coupé (0 % scan)"
            if prev_label:
                summary = (
                    f"Tour {fname} ({tower_uid}) : bascule effective confirmée "
                    f"'{prev_label}' -> '{new_label}' ({ble_txt})."
                )
            else:
                summary = f"Tour {fname} ({tower_uid}) observée à l'état '{new_label}' ({ble_txt})."

            ev = self.store.add_audit_event(
                pillar="OBSERVED",
                category="TOWER_MODE_OBSERVED",
                actor=tower_uid,
                target_uid=tower_uid,
                summary_fr=summary,
                details={
                    "tower_uid": tower_uid,
                    "friendly_name": fname,
                    "observed_mode": norm_mode,
                    "ble_scan_active": eff_ble,
                },
            )
            self._publish_json("sem6000/events/governance", ev, retain=False)

    def _handle_tower_message(
        self,
        tower_uid: str,
        sub: str,
        raw: str,
        now: float,
        *,
        is_retained: bool = False,
    ) -> None:
        if sub == "status":
            prev_status = None
            mode_suffix = ""
            with self._lock:
                t = self._ensure_tower_slot(tower_uid)
                prev_status = t["status"]
                new_status = raw.lower() if raw else "offline"
                t["status"] = new_status
                t["last_seen_ts"] = now
                if new_status == "offline":
                    if prev_status != "offline" or not t.get("offline_since_ts"):
                        t["offline_since_ts"] = now
                else:
                    t["offline_since_ts"] = 0.0
                fname = t.get("friendly_name", tower_uid)
                obs_m = str(t.get("observed_mode") or t.get("config_current", {}).get("operating_mode") or "")
                if new_status == "online" and obs_m:
                    _, m_lbl = self._normalize_tower_mode(obs_m)
                    ble_on = t.get("observed_ble_active")
                    ble_str = ", BLE coupé" if ble_on is False else (", BLE actif" if ble_on is True else "")
                    mode_suffix = f" [état actif : {m_lbl}{ble_str}]"
            if prev_status in ("online", "offline") and prev_status != (raw.lower() if raw else "offline"):
                ev = self.store.add_audit_event(
                    pillar="OBSERVED",
                    category="TOWER_STATUS_CHANGED",
                    actor=tower_uid,
                    target_uid=tower_uid,
                    summary_fr=f"Tour {fname} ({tower_uid}) passée à l'état '{raw.lower()}'{mode_suffix}.",
                )
                self._publish_json("sem6000/events/governance", ev, retain=False)
            self._notify_sse("tower_status")

        elif sub == "config/current" and raw:
            data = json.loads(raw)
            should_autopush_pin = False
            pin_hex_to_push = ""
            expected_tag = ""
            fname_for_log = tower_uid
            wifi_switch_ev = None
            broker_switch_ev = None
            ota_done_ev = None
            with self._lock:
                t = self._ensure_tower_slot(tower_uid)
                prev_broker = str(t.get("observed_broker") or t.get("config_current", {}).get("broker") or "")
                t["config_current"] = data
                if data.get("friendly_name"):
                    t["friendly_name"] = str(data["friendly_name"])
                fname_for_log = t.get("friendly_name", tower_uid)
                t["last_seen_ts"] = now
                new_broker = str(data.get("broker") or "").strip()
                if new_broker:
                    t["observed_broker"] = new_broker
                    if not is_retained and prev_broker and prev_broker != new_broker:
                        b_slot = str(data.get("broker_slot") or "?")
                        broker_switch_ev = (
                            f"Tour {fname_for_log} ({tower_uid}) : liaison MQTT basculée de {prev_broker} vers {new_broker} [interface : {b_slot}].",
                            {"tower_uid": tower_uid, "previous_broker": prev_broker, "new_broker": new_broker, "broker_slot": b_slot},
                        )
                if not is_retained and t.get("ota_status", {}).get("state") == "rebooting":
                    fw_v = str(data.get("fw_version") or "?")
                    part_lbl = str(data.get("ota_partition") or "?")
                    done_msg = f"Mise à jour réussie : v{fw_v} ({part_lbl})"
                    t["ota_status"] = {
                        "tower_uid": tower_uid,
                        "state": "done",
                        "progress_pct": 100,
                        "fw_version": fw_v,
                        "message": done_msg,
                        "_rx_ts": now,
                    }
                    ota_done_ev = (
                        f"Tour {fname_for_log} ({tower_uid}) redémarrée après OTA : firmware v{fw_v} sur partition {part_lbl}.",
                        {"tower_uid": tower_uid, "fw_version": fw_v, "ota_partition": part_lbl},
                    )
                new_wifi = str(data.get("active_wifi_ssid") or "")
                prev_wifi = str(t.get("observed_wifi_ssid") or "")
                if new_wifi:
                    if not prev_wifi:
                        t["observed_wifi_ssid"] = new_wifi
                    elif prev_wifi != new_wifi:
                        t["observed_wifi_ssid"] = new_wifi
                        if not is_retained:
                            slot_lbl = "Secondaire" if data.get("active_wifi_slot") == "secondary" else "Primaire"
                            wifi_switch_ev = (
                                f"Tour {fname_for_log} ({tower_uid}) connectée au Wi-Fi '{new_wifi}' "
                                f"(profil {slot_lbl}, IP {data.get('ip', '—')}).",
                                {
                                    "tower_uid": tower_uid,
                                    "previous_wifi_ssid": prev_wifi,
                                    "active_wifi_ssid": new_wifi,
                                    "active_wifi_slot": data.get("active_wifi_slot", "primary"),
                                    "ip": data.get("ip", ""),
                                },
                            )
                reported_tag = str(data.get("park_pin_tag") or "")
                expected_tag = compute_pin_fingerprint_tag(self._park_pin_int)
                if (
                    self._park_pin_int != 0
                    and t.get("status") == "online"
                    and reported_tag
                    and reported_tag != expected_tag
                    and (now - self._last_pin_autopush_by_tower.get(tower_uid, 0.0)) >= 15.0
                ):
                    self._last_pin_autopush_by_tower[tower_uid] = now
                    should_autopush_pin = True
                    pin_hex_to_push = self._park_pin_hex
            self._record_observed_tower_mode_if_changed(
                tower_uid,
                data.get("operating_mode"),
                data.get("ble_scan_active"),
                is_retained=is_retained,
            )
            if wifi_switch_ev:
                ev_w = self.store.add_audit_event(
                    pillar="OBSERVED",
                    category="TOWER_WIFI_OBSERVED",
                    actor=tower_uid,
                    target_uid=tower_uid,
                    summary_fr=wifi_switch_ev[0],
                    details=wifi_switch_ev[1],
                )
                self._publish_json("sem6000/events/governance", ev_w, retain=False)
            if ota_done_ev:
                ev_o = self.store.add_audit_event(
                    pillar="OBSERVED",
                    category="TOWER_OTA_COMPLETED",
                    actor=tower_uid,
                    target_uid=tower_uid,
                    summary_fr=ota_done_ev[0],
                    details=ota_done_ev[1],
                )
                self._publish_json("sem6000/events/governance", ev_o, retain=False)
            if broker_switch_ev:
                ev_brk = self.store.add_audit_event(
                    pillar="OBSERVED",
                    category="TOWER_BROKER_SWITCHED",
                    actor=tower_uid,
                    target_uid=tower_uid,
                    summary_fr=broker_switch_ev[0],
                    details=broker_switch_ev[1],
                )
                self._publish_json("sem6000/events/governance", ev_brk, retain=False)
            if should_autopush_pin and pin_hex_to_push:
                self._publish_json(
                    f"sem6000/towers/{tower_uid}/cmd/pin",
                    {"new_pin_hex": pin_hex_to_push},
                    retain=False,
                    qos=1,
                )
                ev = self.store.add_audit_event(
                    pillar="POLICY",
                    category="TOWER_PIN_AUTOPROVISIONED",
                    actor="controller",
                    target_uid=tower_uid,
                    summary_fr=(
                        f"Auto-provisionnement NVS du PIN 32 bits ({expected_tag}) envoyé à la Tour "
                        f"'{fname_for_log}' ({tower_uid}) en non-retained."
                    ),
                    details={"tower_uid": tower_uid, "target_pin_tag": expected_tag},
                )
                self._publish_json("sem6000/events/governance", ev, retain=False)
            self._notify_sse("tower_config")

        elif sub == "ota/status" and raw:
            data = json.loads(raw)
            data["_rx_ts"] = now
            state = str(data.get("state") or "")
            audit_ota = None
            with self._lock:
                t = self._ensure_tower_slot(tower_uid)
                t["ota_status"] = data
                fname = t.get("friendly_name", tower_uid)
                if not is_retained and state in ("rebooting", "error"):
                    audit_ota = (
                        f"OTA Tour {fname} ({tower_uid}) [{state}] : {data.get('message', '')}",
                        data,
                    )
            if audit_ota:
                ev_ota = self.store.add_audit_event(
                    pillar="OBSERVED",
                    category="TOWER_OTA_STATUS",
                    actor=tower_uid,
                    target_uid=tower_uid,
                    summary_fr=audit_ota[0],
                    details=audit_ota[1],
                )
                self._publish_json("sem6000/events/governance", ev_ota, retain=False)
            self._notify_sse("tower_ota")

        elif sub == "health" and raw:
            data = json.loads(raw)
            data["_rx_ts"] = now
            with self._lock:
                t = self._ensure_tower_slot(tower_uid)
                t["health"] = data
                if data.get("name"):
                    t["friendly_name"] = str(data["name"])
                t["last_seen_ts"] = now
            self._notify_sse("tower_health")

        elif sub == "telemetry" and raw:
            data = json.loads(raw)
            with self._lock:
                t = self._ensure_tower_slot(tower_uid)
                t["telemetry"] = data
                if data.get("name"):
                    t["friendly_name"] = str(data["name"])
                if t["status"] == "unknown":
                    t["status"] = "online"
                t["last_seen_ts"] = now
            self._record_observed_tower_mode_if_changed(
                tower_uid,
                data.get("mode"),
                data.get("ble_scan_active"),
                is_retained=False,
            )
            self._notify_sse("tower_telemetry")

        elif sub == "passive_scan" and raw:
            data = json.loads(raw)
            unassigned = data.get("unassigned", [])
            managed = data.get("managed", [])
            scan_active = data.get("ble_scan_active", True)
            if isinstance(unassigned, list):
                combined_obs = [x for x in (managed if isinstance(managed, list) else []) if isinstance(x, dict)] + [
                    x for x in unassigned if isinstance(x, dict)
                ]
                with self._lock:
                    t = self._ensure_tower_slot(tower_uid)
                    t_mode = str(
                        t.get("config_current", {}).get("operating_mode")
                        or t.get("telemetry", {}).get("mode")
                        or "Nominal"
                    )
                    is_sleeping = (t_mode in SLEEP_MODES) or (scan_active is False)
                    t["ble_scan_active"] = not is_sleeping
                    t["unassigned_count"] = int(data.get("unassigned_count", len(unassigned)))
                    t["last_seen_ts"] = now

                if not is_sleeping and combined_obs:
                    self.store.record_rssi_batch(tower_uid, combined_obs)
                    with self._lock:
                        for item in combined_obs:
                            mac = normalize_mac(str(item.get("mac", "")))
                            if not mac:
                                continue
                            p_uid = mac_to_plug_uid(mac)
                            hw = str(item.get("hw", "2.0"))
                            meta = self.plug_meta_seen.setdefault(
                                p_uid,
                                {
                                    "plug_uid": p_uid,
                                    "mac": mac,
                                    "hw": hw,
                                    "first_seen_ts": now,
                                    "last_seen_ts": now,
                                },
                            )
                            meta["hw"] = hw
                            age_s = int(item.get("age_s", 0))
                            if age_s <= 60:
                                meta["last_seen_ts"] = now - age_s

                            self.plug_Observations.setdefault(p_uid, {})[tower_uid] = {
                                "rssi": int(item.get("rssi", -100)),
                                "avg_rssi": round(float(item.get("avg_rssi", item.get("rssi", -100))), 1),
                                "frames": int(item.get("frames", 0)),
                                "age_s": age_s,
                                "rx_ts": now,
                            }
            self._notify_sse("passive_scan")

        elif sub in ("assigned_pool", "active_pool"):
            parsed = json.loads(raw) if raw else []
            arr = parsed.get("plugs", []) if isinstance(parsed, dict) else (parsed if isinstance(parsed, list) else [])
            with self._lock:
                t = self._ensure_tower_slot(tower_uid)
                t[sub] = arr
            self._notify_sse("tower_pool")

    def _publish_mains_voltage_autodiscovery(self) -> None:
        """Déclare dans Domoticz v2026.3 l'unique capteur consolidé 'Réseau Électrique - Tension Secteur (V)'."""
        cfg = {
            "name": "Réseau Électrique - Tension Secteur",
            "unique_id": "sem6000_mains_grid_voltage",
            "state_topic": "sem6000/network/state/mains_voltage_v",
            "unit_of_measurement": "V",
            "device_class": "voltage",
            "state_class": "measurement",
            "device": {
                "identifiers": ["sem6000_mains_grid"],
                "name": "Réseau Électrique SEM6000",
                "model": "Tension Secteur Consolidée",
                "manufacturer": "GatewaySEM6000",
            },
        }
        self._publish_json("homeassistant/sensor/sem6000_mains_grid/voltage/config", cfg, retain=True)

    def _recompute_and_publish_mains_voltage(self, now: float) -> None:
        voltages: List[float] = []
        with self._lock:
            for p_uid, tel in self.plug_live_telemetry.items():
                rx_ts = float(tel.get("_rx_ts", 0.0))
                v = float(tel.get("voltage_v", 0))
                avail = self.plug_availability.get(p_uid, "online")
                if avail == "online" and (now - rx_ts) <= 180.0 and 150.0 <= v <= 275.0:
                    voltages.append(v)
            if not voltages:
                self._mains_voltage_v = None
                return
            avg_v = round(sum(voltages) / len(voltages), 1)
            self._mains_voltage_v = avg_v
            if (now - self._last_mains_voltage_pub_ts) < 15.0:
                return
            self._last_mains_voltage_pub_ts = now

        # Publication en retain=False pour que Domoticz MQTTAutoDiscover.cpp:3652 enregistre chaque point !
        self._publish_raw("sem6000/network/state/mains_voltage_v", f"{avg_v:.1f}", retain=False, qos=0)

    def _handle_plug_message(
        self,
        plug_uid: str,
        sub: str,
        raw: str,
        now: float,
        *,
        is_retained: bool = False,
    ) -> None:
        if sub == "registry":
            with self._lock:
                if not raw:
                    self.plug_registry.pop(plug_uid, None)
                else:
                    data = json.loads(raw)
                    self.plug_registry[plug_uid] = data
                    if self._broker_virgin_alert:
                        self._broker_virgin_alert = False
                        self._broker_virgin_note_fr = ""
                    mac = normalize_mac(str(data.get("mac", "")))
                    if mac:
                        self.plug_meta_seen.setdefault(
                            plug_uid,
                            {
                                "plug_uid": plug_uid,
                                "mac": mac,
                                "hw": str(data.get("hw", "?")),
                                "first_seen_ts": now,
                                "last_seen_ts": 0.0,
                            },
                        )
            self._notify_sse("plug_registry")

        elif sub == "hardware_config":
            with self._lock:
                if not raw:
                    self.plug_hw_desired.pop(plug_uid, None)
                else:
                    self.plug_hw_desired[plug_uid] = json.loads(raw)
            self._notify_sse("plug_hw_config")

        elif sub == "hardware_config/current":
            log_ev = None
            pin_ev = None
            with self._lock:
                if not raw:
                    self.plug_hw_reported.pop(plug_uid, None)
                else:
                    rep = json.loads(raw)
                    self.plug_hw_reported[plug_uid] = rep
                    fname = self.plug_registry.get(plug_uid, {}).get("friendly_name", plug_uid)
                    t_uid = str(rep.get("tower_uid", "tower"))
                    t_name = self.towers.get(t_uid, {}).get("friendly_name", t_uid)

                    if not is_retained and rep.get("pin_release_attempted"):
                        ok_rel = bool(rep.get("pin_released_to_default"))
                        pin_ev = (
                            "PLUG_PIN_RELEASED",
                            t_uid,
                            (
                                f"Prise '{fname}' ({plug_uid}) exclue volontairement : code PIN remis à 0000 par {t_name} "
                                f"(🔓 déverrouillée pour l'application mobile constructeur)."
                                if ok_rel
                                else f"Prise '{fname}' ({plug_uid}) exclue de {t_name}, mais non joignable en BLE pour remettre le PIN à 0000 "
                                     f"(maintenir le bouton physique 10 s si besoin)."
                            ),
                            rep,
                        )
                    elif not is_retained and rep.get("pin_changed_this_cycle"):
                        locked = bool(rep.get("pin_locked_32"))
                        pin_ev = (
                            "PLUG_PIN_LOCKED" if locked else "PLUG_PIN_RESET",
                            t_uid,
                            (
                                f"Prise '{fname}' ({plug_uid}) verrouillée par {t_name} avec le code PIN 32 bits du parc "
                                f"({compute_pin_fingerprint_tag(self._park_pin_int)})."
                                if locked
                                else f"Prise '{fname}' ({plug_uid}) ramenée au code PIN d'usine 0000 par {t_name}."
                            ),
                            rep,
                        )

                    first_seen = plug_uid not in self.plug_sanitized_once
                    if not rep.get("pin_release_attempted"):
                        self.plug_sanitized_once.add(plug_uid)
                    san_action = bool(
                        rep.get("settings_modified")
                        or int(rep.get("schedulers_purged", 0)) > 0
                        or rep.get("random_was_disabled")
                        or rep.get("timer_was_stopped")
                    )
                    if (
                        not is_retained
                        and not rep.get("pin_release_attempted")
                        and (san_action or (first_seen and rep.get("sanitized_this_cycle")))
                    ):
                        led_s = "ON" if rep.get("led_ring_enabled") else "OFF"
                        hc_s = "ON" if rep.get("reduced_period_enabled") else "OFF"
                        pmax = rep.get("overload_pmax_w", 3680)
                        price = float(rep.get("standard_eur_per_kwh", 0.10))
                        purged = int(rep.get("schedulers_purged", 0))
                        pin_s = "🔒 PIN32" if rep.get("pin_locked_32") else "🔓 0000"
                        rnd_txt = "coupé->OFF" if rep.get("random_was_disabled") else ("OFF" if rep.get("random_clean") else "?")
                        tmr_txt = "stoppé->OFF" if rep.get("timer_was_stopped") else ("OFF" if rep.get("timer_clean") else "?")
                        log_ev = (
                            t_uid,
                            f"Prise '{fname}' ({plug_uid}) contrôlée par {t_name} [{pin_s}] : "
                            f"LED={led_s}, Pmax={pmax}W, HC={hc_s}, tarif={price:.2f} €/kWh | "
                            f"Hygiène : Schedulers=0 (purgés={purged}), Random={rnd_txt}, Timer={tmr_txt}.",
                            rep,
                        )
            if pin_ev:
                ev_p = self.store.add_audit_event(
                    pillar="OBSERVED",
                    category=pin_ev[0],
                    actor=pin_ev[1],
                    target_uid=plug_uid,
                    summary_fr=pin_ev[2],
                    details=pin_ev[3],
                )
                self._publish_json("sem6000/events/governance", ev_p, retain=False)
            if log_ev:
                ev = self.store.add_audit_event(
                    pillar="OBSERVED",
                    category="PLUG_HARDWARE_SYNCED",
                    actor=log_ev[0],
                    target_uid=plug_uid,
                    summary_fr=log_ev[1],
                    details=log_ev[2],
                )
                self._publish_json("sem6000/events/governance", ev, retain=False)
            self._notify_sse("plug_hw_config")

        elif sub == "availability":
            with self._lock:
                self.plug_availability[plug_uid] = raw.lower() if raw else "offline"
            self._notify_sse("plug_availability")

        elif sub == "energy_mirror":
            with self._lock:
                if not raw:
                    self.plug_energy_mirror.pop(plug_uid, None)
                else:
                    self.plug_energy_mirror[plug_uid] = json.loads(raw)

        elif sub == "state/relay" and raw:
            val = raw.upper()
            should_log = False
            fname = plug_uid
            with self._lock:
                prev = self.plug_observed_relay.get(plug_uid)
                self.plug_observed_relay[plug_uid] = val
                fname = self.plug_registry.get(plug_uid, {}).get("friendly_name", plug_uid)
                if prev is not None and prev != val and not is_retained:
                    should_log = True
            if should_log:
                ev = self.store.add_audit_event(
                    pillar="OBSERVED",
                    category="PLUG_RELAY_OBSERVED",
                    actor=plug_uid,
                    target_uid=plug_uid,
                    summary_fr=f"Prise '{fname}' ({plug_uid}) : état physique du relais confirmé à '{val}'.",
                )
                self._publish_json("sem6000/events/governance", ev, retain=False)
            self._notify_sse("plug_relay")

        elif sub == "state/telemetry" and raw:
            data = json.loads(raw)
            data["_rx_ts"] = now
            with self._lock:
                self.plug_live_telemetry[plug_uid] = data
                if "relay_on" in data:
                    self.plug_observed_relay.setdefault(plug_uid, "ON" if data["relay_on"] else "OFF")
                if data.get("hw"):
                    mac = normalize_mac(str(data.get("mac", "")))
                    if mac:
                        meta = self.plug_meta_seen.setdefault(
                            plug_uid,
                            {"plug_uid": plug_uid, "mac": mac, "hw": str(data["hw"]), "first_seen_ts": now, "last_seen_ts": now},
                        )
                        meta["hw"] = str(data["hw"])
            self._recompute_and_publish_mains_voltage(now)
            self._notify_sse("plug_telemetry")

    # ------------------------------------------------------------------
    # Construction de l'État Consolidé (4 Piliers) pour l'API & SSE
    # ------------------------------------------------------------------
    def _merge_policy(self, incoming: Dict[str, Any]) -> Dict[str, Any]:
        merged = copy.deepcopy(DEFAULT_GLOBAL_POLICY)
        for section in ("radio_rules", "capacity_rules", "lifecycle_rules", "autonomy_modes"):
            if isinstance(incoming.get(section), dict):
                merged[section].update(incoming[section])
        for k in ("schema_version", "updated_at", "updated_by"):
            if k in incoming:
                merged[k] = incoming[k]
        return merged

    def build_network_snapshot(self) -> Dict[str, Any]:
        now = time.time()
        with self._lock:
            policy = copy.deepcopy(self.policy)
            window_min = int(policy.get("radio_rules", {}).get("handover_observation_window_min", 20))
            towers_list = sorted(
                [copy.deepcopy(t) for t in self.towers.values()],
                key=lambda x: (0 if x.get("status") == "online" else 1, x.get("friendly_name", "")),
            )
            all_plug_uids = sorted(
                set(self.plug_meta_seen.keys())
                | set(self.plug_registry.keys())
                | set(self.decisions.keys())
            )
            obs_copy = copy.deepcopy(self.plug_Observations)
            meta_copy = copy.deepcopy(self.plug_meta_seen)
            reg_copy = copy.deepcopy(self.plug_registry)
            hw_des_copy = copy.deepcopy(self.plug_hw_desired)
            hw_rep_copy = copy.deepcopy(self.plug_hw_reported)
            live_tel_copy = copy.deepcopy(self.plug_live_telemetry)
            avail_copy = copy.deepcopy(self.plug_availability)
            mains_v = self._mains_voltage_v
            pin_configured = self._park_pin_int != 0
            pin_tag = compute_pin_fingerprint_tag(self._park_pin_int)
            pin_exclusive = pin_configured and pin_has_non_bcd_hex_digit(self._park_pin_hex)
            dec_copy = copy.deepcopy(self.decisions)
            rec_copy = copy.deepcopy(self.recommendations)

        # Comptage du nombre de prises assignées à chaque Tour
        assigned_counts: Dict[str, int] = {t["tower_uid"]: 0 for t in towers_list}
        for p_uid, dec in dec_copy.items():
            t_uid = str(dec.get("assigned_tower_uid", ""))
            if dec.get("admin_state") == "MANAGED" and t_uid in assigned_counts:
                assigned_counts[t_uid] += 1

        for t in towers_list:
            t["assigned_count"] = assigned_counts.get(t["tower_uid"], 0)
            t_mode = str(
                t.get("config_current", {}).get("operating_mode")
                or t.get("telemetry", {}).get("mode")
                or "Nominal"
            )
            t_ble_active = (t_mode not in SLEEP_MODES) and (
                t.get("telemetry", {}).get("ble_scan_active", t.get("config_current", {}).get("ble_scan_active", True))
                is not False
            )
            t["is_sleeping"] = not t_ble_active
            t["ble_scan_active"] = t_ble_active

        plugs_out: List[Dict[str, Any]] = []
        for p_uid in all_plug_uids:
            meta = meta_copy.get(p_uid, {})
            reg = reg_copy.get(p_uid, {})
            dec = dec_copy.get(p_uid, {})
            mac = str(meta.get("mac") or reg.get("mac") or dec.get("mac") or p_uid.replace("sem_plug_", ""))
            mac = normalize_mac(mac)
            hw = str(meta.get("hw") or reg.get("hw") or "?")

            admin_state = str(reg.get("admin_state") or dec.get("admin_state") or "DISCOVERED")
            short_suffix = mac.replace(":", "")[-4:].upper() if len(mac) >= 4 else p_uid[-4:].upper()
            friendly_name = str(reg.get("friendly_name") or f"SEM6000 [{short_suffix}]")
            profile = str(reg.get("profile") or "IT_MEDIA")
            pinned_tower_uid = str(reg.get("pinned_tower_uid") or ("sem" if False else ""))
            if not pinned_tower_uid and dec.get("pinned") and dec.get("assigned_tower_uid"):
                pinned_tower_uid = str(dec.get("assigned_tower_uid"))

            assigned_tower_uid = str(dec.get("assigned_tower_uid") or "") if admin_state == "MANAGED" else ""

            per_tower: Dict[str, Dict[str, Any]] = {}
            best_tower_uid: str = ""
            best_score: int = -1

            for t in towers_list:
                t_uid = t["tower_uid"]
                t_online = t.get("status") == "online"
                t_mode = str(
                    t.get("config_current", {}).get("operating_mode")
                    or t.get("telemetry", {}).get("mode")
                    or "Nominal"
                )
                t_ble_active = (t_mode not in SLEEP_MODES) and (
                    t.get("telemetry", {}).get("ble_scan_active", t.get("config_current", {}).get("ble_scan_active", True))
                    is not False
                )
                t["is_sleeping"] = not t_ble_active
                raw_obs = obs_copy.get(p_uid, {}).get(t_uid)
                if raw_obs and t_ble_active:
                    extra_age = max(0, int(now - float(raw_obs.get("rx_ts", now))))
                    eff_age_s = int(raw_obs.get("age_s", 0)) + extra_age
                    avg_rssi = float(raw_obs.get("avg_rssi", -100.0))
                    last_rssi = int(raw_obs.get("rssi", round(avg_rssi)))
                    frames = int(raw_obs.get("frames", 0))
                    stab = self.store.get_window_stability(t_uid, mac, window_minutes=window_min)
                    std_db = stab.get("std_db")
                else:
                    eff_age_s = None
                    avg_rssi = None
                    last_rssi = None
                    frames = 0
                    std_db = None

                # Ne pas pénaliser une Tour par sa propre prise déjà gérée lors du calcul comparatif
                other_load = max(
                    0,
                    assigned_counts.get(t_uid, 0) - (1 if assigned_tower_uid == t_uid else 0),
                )
                score_info = compute_affinity_score(
                    tower_online=t_online,
                    tower_mode=t_mode,
                    tower_ble_active=t_ble_active,
                    tower_managed_count=other_load,
                    avg_rssi_dbm=avg_rssi,
                    age_s=eff_age_s,
                    std_db=std_db,
                    policy=policy,
                )

                cell = {
                    "seen": raw_obs is not None,
                    "avg_rssi": avg_rssi,
                    "last_rssi": last_rssi,
                    "age_s": eff_age_s,
                    "frames": frames,
                    "std_db": std_db,
                    "score": score_info,
                }
                per_tower[t_uid] = cell

                if score_info["eligible"] and score_info["total"] > best_score:
                    best_score = score_info["total"]
                    best_tower_uid = t_uid

            hw_cfg = copy.deepcopy(default_plug_hardware_config())
            if p_uid in hw_des_copy and isinstance(hw_des_copy[p_uid], dict):
                hw_cfg.update({k: v for k, v in hw_des_copy[p_uid].items() if k != "tariff_policy"})
                if isinstance(hw_des_copy[p_uid].get("tariff_policy"), dict):
                    hw_cfg["tariff_policy"].update(hw_des_copy[p_uid]["tariff_policy"])

            plugs_out.append(
                {
                    "plug_uid": p_uid,
                    "mac": mac,
                    "hw": hw,
                    "friendly_name": friendly_name,
                    "has_custom_name": bool(reg.get("friendly_name")),
                    "admin_state": admin_state,
                    "profile": profile,
                    "notes": str(reg.get("notes", "")),
                    "assigned_tower_uid": assigned_tower_uid,
                    "previous_tower_uid": str(dec.get("previous_tower_uid", "")),
                    "pinned_tower_uid": pinned_tower_uid,
                    "best_tower_uid": best_tower_uid,
                    "best_score": max(0, best_score),
                    "per_tower": per_tower,
                    "hardware_config": hw_cfg,
                    "hardware_reported": hw_rep_copy.get(p_uid, {}),
                    "live_telemetry": live_tel_copy.get(p_uid, {}),
                    "availability": avail_copy.get(p_uid, "unknown"),
                    "decision": dec,
                }
            )

        # Tri métier 100 % stable (insensible aux fluctuations RSSI dBm) :
        # MANAGED d'abord (groupées par nom de Tour porteuse puis nom de prise), puis DISCOVERED, puis IGNORED
        state_rank = {"MANAGED": 0, "DISCOVERED": 1, "IGNORED": 2}
        tower_name_map = {
            t["tower_uid"]: str(t.get("friendly_name") or t["tower_uid"]).lower()
            for t in towers_list
        }
        plugs_out.sort(
            key=lambda p: (
                state_rank.get(p["admin_state"], 1),
                tower_name_map.get(p["assigned_tower_uid"], ""),
                p["friendly_name"].lower(),
                p["mac"],
            )
        )

        open_recs = sorted(
            [r for r in rec_copy.values() if r.get("status", "OPEN") == "OPEN"],
            key=lambda r: str(r.get("created_at", "")),
            reverse=True,
        )

        ota_info = self.get_ota_catalog_info()
        vault_status = self.vault.get_status_summary()
        with self._lock:
            obs_pol = copy.deepcopy(self.observability_policy)
            net_pol = copy.deepcopy(self.network_policy)
            diag_cached = copy.deepcopy(self._last_diagnostics_state)
            virgin_alert = bool(self._broker_virgin_alert)
            virgin_note = str(self._broker_virgin_note_fr)
        vault_status["broker_virgin_alert"] = virgin_alert
        vault_status["broker_virgin_note_fr"] = virgin_note
        exp_ep = int(obs_pol.get("learning_expires_epoch", 0) or 0)
        obs_pol["learning_remaining_s"] = max(0, int(exp_ep - now)) if (obs_pol.get("learning_active") and exp_ep > 0) else 0

        return {
            "generated_at": now_iso_local(),
            "console_version": CONSOLE_VERSION,
            "mqtt": {
                "connected": self.mqtt_connected,
                "broker_host": self.active_broker_host,
                "broker_port": self.broker_port,
                "configured_hosts": self.broker_hosts,
            },
            "towers": towers_list,
            "plugs": plugs_out,
            "policy": policy,
            "network_policy": net_pol,
            "observability_policy": obs_pol,
            "diagnostics": diag_cached,
            "vault": vault_status,
            "recommendations": open_recs,
            "mains_voltage_v": mains_v,
            "ota": ota_info,
            "security": {
                "park_pin_configured": pin_configured,
                "park_pin_tag": pin_tag,
                "locks_mobile_app": pin_exclusive,
                "env_file_present": bool(self.env_file and self.env_file.exists()),
            },
        }

    # ------------------------------------------------------------------
    # Moteur d'Évaluation des Recommandations Explicables & Matrice MQTT
    # ------------------------------------------------------------------
    def _evaluate_recommendations_and_publish_matrix(self) -> None:
        snap = self.build_network_snapshot()
        now = time.time()
        policy = snap["policy"]
        radio_rules = policy.get("radio_rules", {})
        lifecycle_rules = policy.get("lifecycle_rules", {})
        modes = policy.get("autonomy_modes", {})
        min_gain_db = float(radio_rules.get("handover_min_gain_db", 8.0))
        min_rssi = float(radio_rules.get("min_manageable_rssi_dbm", -90.0))
        failover_grace_sec = max(15, int(lifecycle_rules.get("tower_offline_failover_sec", 180)))

        towers_by_uid = {t["tower_uid"]: t for t in snap["towers"]}

        # 1. Publication de sem6000/observed/radio_matrix (Retained, condensé)
        matrix_summary = {
            "updated_at": snap["generated_at"],
            "towers_online": [t["tower_uid"] for t in snap["towers"] if t.get("status") == "online"],
            "plugs": [
                {
                    "plug_uid": p["plug_uid"],
                    "mac": p["mac"],
                    "name": p["friendly_name"],
                    "admin_state": p["admin_state"],
                    "assigned_tower_uid": p["assigned_tower_uid"],
                    "best_tower_uid": p["best_tower_uid"],
                    "best_score": p["best_score"],
                    "rssi_by_tower": {
                        t_uid: cell["avg_rssi"]
                        for t_uid, cell in p["per_tower"].items()
                        if cell["avg_rssi"] is not None
                    },
                }
                for p in snap["plugs"]
            ],
        }
        self._publish_json("sem6000/observed/radio_matrix", matrix_summary, retain=True)

        # 2. Détection de recommandations explicables sur les prises MANAGED
        active_auto_rec_ids: Set[str] = set()
        for p in snap["plugs"]:
            if p["admin_state"] != "MANAGED":
                continue
            p_uid = p["plug_uid"]
            curr_t_uid = p["assigned_tower_uid"]
            best_t_uid = p["best_tower_uid"]
            if p["pinned_tower_uid"]:
                continue

            curr_tower = towers_by_uid.get(curr_t_uid)
            best_tower = towers_by_uid.get(best_t_uid)
            off_since = float((curr_tower or {}).get("offline_since_ts") or 0.0)
            offline_dur_s = max(0, int(now - off_since)) if (curr_tower and curr_tower.get("status") == "offline" and off_since > 0.0) else 0
            tower_confirmed_down = bool(
                curr_tower
                and curr_tower.get("status") == "offline"
                and off_since > 0.0
                and (now - off_since) >= failover_grace_sec
            )

            # Cas A : La Tour porteuse est confirmée hors ligne (>= tower_offline_failover_sec) et une autre Tour capte la prise
            if (
                tower_confirmed_down
                and best_tower
                and best_t_uid != curr_t_uid
                and modes.get("tower_crash_failover") != "DISABLED"
            ):
                rec_id = f"rec_failover_{p_uid}"
                active_auto_rec_ids.add(rec_id)
                best_cell = p["per_tower"][best_t_uid]
                self._upsert_recommendation(
                    rec_id=rec_id,
                    category="TOWER_CRASH_FAILOVER",
                    plug=p,
                    from_tower=curr_tower,
                    to_tower=best_tower,
                    score_current=0,
                    score_recommended=int(best_cell["score"]["total"]),
                    summary_fr=(
                        f"Tour {curr_tower['friendly_name']} hors ligne ({offline_dur_s} s) : basculer {p['friendly_name']} "
                        f"vers {best_tower['friendly_name']} ({best_cell['avg_rssi']} dBm)."
                    ),
                    explanation_fr=(
                        f"La tour porteuse actuelle ({curr_tower['friendly_name']}) est hors ligne (LWT) depuis {offline_dur_s} s "
                        f"(>= délai de grâce {failover_grace_sec} s), tandis que {best_tower['friendly_name']} reçoit {p['friendly_name']} à "
                        f"{best_cell['avg_rssi']} dBm (>= {min_rssi:.0f} dBm, score {best_cell['score']['total']}/100)."
                    ),
                    policy_key="tower_crash_failover",
                    policy_mode=str(modes.get("tower_crash_failover", "RECOMMEND_ONLY")),
                )

            # Cas A-bis : La Tour porteuse est confirmée hors ligne (>= tower_offline_failover_sec), aucune Tour active ne capte la prise,
            #             MAIS une Tour connectée est en Sommeil (Réserve auto-réveillable) !
            elif (
                tower_confirmed_down
                and not best_tower
                and modes.get("tower_crash_failover") != "DISABLED"
            ):
                sleeping_reserves = [
                    t for t in snap["towers"]
                    if t.get("status") == "online" and t.get("is_sleeping") and t["tower_uid"] != curr_t_uid
                ]
                for res_t in sleeping_reserves:
                    rec_id = f"rec_wake_{res_t['tower_uid']}"
                    active_auto_rec_ids.add(rec_id)
                    pol_mode = str(modes.get("tower_crash_failover", "RECOMMEND_ONLY"))
                    if pol_mode == "AUTO_EXECUTE":
                        self.send_tower_mode(
                            res_t["tower_uid"],
                            "Nominal",
                            actor="policy:tower_crash_failover",
                            custom_reason=(
                                f"[Auto-Réveil Urgence] Réveil automatique de la réserve {res_t['friendly_name']} "
                                f"suite à la perte de {curr_tower['friendly_name']} (prise orpheline {p['friendly_name']})."
                            ),
                        )
                    else:
                        with self._lock:
                            already = rec_id in self.recommendations
                        if not already:
                            rec_obj = {
                                "rec_id": rec_id,
                                "created_at": now_iso_local(),
                                "status": "OPEN",
                                "category": "WAKE_RESERVE_TOWER",
                                "action_type": "WAKE_TOWER",
                                "plug_uid": p_uid,
                                "plug_name": p["friendly_name"],
                                "mac": p["mac"],
                                "current_tower_uid": curr_t_uid,
                                "current_tower_name": curr_tower["friendly_name"],
                                "recommended_tower_uid": res_t["tower_uid"],
                                "recommended_tower_name": res_t["friendly_name"],
                                "score_current": 0,
                                "score_recommended": 100,
                                "summary_fr": (
                                    f"Tour {curr_tower['friendly_name']} hors ligne : réveiller la Tour en réserve "
                                    f"{res_t['friendly_name']} pour secourir {p['friendly_name']}."
                                ),
                                "explanation_fr": (
                                    f"Aucune Tour actuellement en service ne reçoit {p['friendly_name']} (>= {min_rssi:.0f} dBm), "
                                    f"mais {res_t['friendly_name']} est connectée en sommeil (réserve auto-réveillable). "
                                    f"La réveiller rallumera son scan BLE pour évaluer la reprise."
                                ),
                                "policy_applied": f"autonomy_modes.tower_crash_failover = {pol_mode}",
                            }
                            with self._lock:
                                self.recommendations[rec_id] = rec_obj
                            self._publish_json(f"sem6000/recommendations/{rec_id}", rec_obj, retain=True)
                            self._notify_sse("recommendations_updated")

            # Cas B : Meilleure qualité radio durable sur une autre Tour (+8 dB d'hystérésis)
            elif (
                curr_tower
                and best_tower
                and best_t_uid
                and curr_t_uid
                and best_t_uid != curr_t_uid
                and modes.get("better_rssi_transfer") not in ("DISABLED", "MANUAL_ONLY")
            ):
                curr_cell = p["per_tower"].get(curr_t_uid, {})
                best_cell = p["per_tower"].get(best_t_uid, {})
                curr_rssi = curr_cell.get("avg_rssi")
                best_rssi = best_cell.get("avg_rssi")
                gain = (
                    (float(best_rssi) - float(curr_rssi))
                    if (best_rssi is not None and curr_rssi is not None)
                    else (99.0 if best_rssi is not None else 0.0)
                )
                if best_rssi is not None and gain >= min_gain_db:
                    rec_id = f"rec_rssi_{p_uid}"
                    active_auto_rec_ids.add(rec_id)
                    curr_txt = f"{curr_rssi:.1f} dBm" if curr_rssi is not None else "non reçue"
                    self._upsert_recommendation(
                        rec_id=rec_id,
                        category="BETTER_RSSI_TRANSFER",
                        plug=p,
                        from_tower=curr_tower,
                        to_tower=best_tower,
                        score_current=int(curr_cell.get("score", {}).get("total", 0)),
                        score_recommended=int(best_cell.get("score", {}).get("total", 0)),
                        summary_fr=(
                            f"{best_tower['friendly_name']} offre un meilleur signal (+{gain:.1f} dB) "
                            f"pour {p['friendly_name']}."
                        ),
                        explanation_fr=(
                            f"{p['friendly_name']} est reçue à {best_rssi:.1f} dBm par {best_tower['friendly_name']} "
                            f"contre {curr_txt} sur {curr_tower['friendly_name']}. "
                            f"L'écart (+{gain:.1f} dB) franchit l'hystérésis politique (+{min_gain_db:.0f} dB)."
                        ),
                        policy_key="better_rssi_transfer",
                        policy_mode=str(modes.get("better_rssi_transfer", "RECOMMEND_ONLY")),
                    )

        # Nettoyage automatique des recommandations dynamiques devenues obsolètes
        with self._lock:
            existing_ids = [
                rid
                for rid in self.recommendations.keys()
                if rid.startswith("rec_rssi_") or rid.startswith("rec_failover_") or rid.startswith("rec_wake_")
            ]
        for rid in existing_ids:
            if rid not in active_auto_rec_ids:
                self.dismiss_recommendation(rid, actor="controller_auto_clear", log_event=False)

    def _upsert_recommendation(
        self,
        *,
        rec_id: str,
        category: str,
        plug: Dict[str, Any],
        from_tower: Dict[str, Any],
        to_tower: Dict[str, Any],
        score_current: int,
        score_recommended: int,
        summary_fr: str,
        explanation_fr: str,
        policy_key: str,
        policy_mode: str,
    ) -> None:
        with self._lock:
            existing = self.recommendations.get(rec_id)
            if existing and existing.get("recommended_tower_uid") == to_tower["tower_uid"]:
                return  # Déjà ouverte pour cette même cible

        if policy_mode == "AUTO_EXECUTE":
            self.assign_plug(
                plug_uid=plug["plug_uid"],
                assigned_tower_uid=to_tower["tower_uid"],
                pinned=False,
                actor=f"policy:{policy_key}",
                trigger="AUTO_POLICY_EXECUTION",
                reason_fr=f"[Auto] {summary_fr} ({explanation_fr})",
            )
            return

        rec_obj = {
            "rec_id": rec_id,
            "created_at": now_iso_local(),
            "status": "OPEN",
            "category": category,
            "plug_uid": plug["plug_uid"],
            "plug_name": plug["friendly_name"],
            "mac": plug["mac"],
            "current_tower_uid": from_tower["tower_uid"],
            "current_tower_name": from_tower["friendly_name"],
            "recommended_tower_uid": to_tower["tower_uid"],
            "recommended_tower_name": to_tower["friendly_name"],
            "score_current": score_current,
            "score_recommended": score_recommended,
            "summary_fr": summary_fr,
            "explanation_fr": explanation_fr,
            "policy_applied": f"autonomy_modes.{policy_key} = {policy_mode}",
        }
        with self._lock:
            self.recommendations[rec_id] = rec_obj
        self._publish_json(f"sem6000/recommendations/{rec_id}", rec_obj, retain=True)
        ev = self.store.add_audit_event(
            pillar="RECOMMENDATION",
            category=category,
            actor="controller",
            target_uid=plug["plug_uid"],
            summary_fr=summary_fr,
            details=rec_obj,
        )
        self._publish_json("sem6000/events/governance", ev, retain=False)
        self._notify_sse("recommendations_updated")

    # ------------------------------------------------------------------
    # Commandes d'Administration (Tours, Prises, Politiques, Gouvernance)
    # ------------------------------------------------------------------
    def _publish_raw(self, topic: str, payload: str, *, retain: bool = False, qos: int = 1) -> None:
        self._client.publish(topic, payload=payload, qos=qos, retain=retain)

    def _publish_json(self, topic: str, obj: Dict[str, Any], *, retain: bool = False, qos: int = 1) -> None:
        payload = json.dumps(obj, ensure_ascii=False, separators=(",", ":"))
        self._client.publish(topic, payload=payload, qos=qos, retain=retain)

    def update_tower_config(self, tower_uid: str, payload: Dict[str, Any]) -> Dict[str, Any]:
        clean: Dict[str, Any] = {}
        if "friendly_name" in payload and str(payload["friendly_name"]).strip():
            clean["friendly_name"] = str(payload["friendly_name"]).strip()[:39]
        if "poll_period_sec" in payload:
            val = int(payload["poll_period_sec"])
            if 5 <= val <= 600:
                clean["poll_period_sec"] = val
        if "adv_silence_sec" in payload:
            val = int(payload["adv_silence_sec"])
            if 2 <= val <= 120:
                clean["adv_silence_sec"] = val
        if "operating_mode" in payload and str(payload["operating_mode"]).strip():
            clean["operating_mode"] = str(payload["operating_mode"]).strip()

        if not clean:
            raise ValueError("Aucun paramètre valide fourni pour la Tour.")

        # Envoi sans retain pour éviter qu'un vieux message config ne réécrase un futur réglage unitaire
        self._publish_json(f"sem6000/towers/{tower_uid}/config", clean, retain=False)
        ev = self.store.add_audit_event(
            pillar="DECISION",
            category="TOWER_CONFIG_UPDATED",
            actor="admin",
            target_uid=tower_uid,
            summary_fr=f"Paramètres envoyés à la Tour {tower_uid} : {json.dumps(clean, ensure_ascii=False)}",
            details=clean,
        )
        self._publish_json("sem6000/events/governance", ev, retain=False)
        self._save_vault_latest_safe(f"tower_config_updated:{tower_uid}")
        return clean

    def send_tower_mode(
        self,
        tower_uid: str,
        mode: str,
        *,
        actor: str = "admin",
        custom_reason: str = "",
    ) -> None:
        allowed = {"Nominal", "Pause_BLE_15m", "Scan_Passif", "Veille_Secours", "Sommeil_Reserve", "Reveiller", "Reboot"}
        if mode not in allowed:
            raise ValueError(f"Mode opératoire inconnu : {mode}")

        # Garde-fou de gouvernance : interdire l'endormissement direct si des prises sont gérées par cette Tour
        if mode in SLEEP_MODES:
            snap = self.build_network_snapshot()
            managed_here = [
                p for p in snap["plugs"]
                if p["admin_state"] == "MANAGED" and p["assigned_tower_uid"] == tower_uid
            ]
            if managed_here:
                names = ", ".join(p["friendly_name"] for p in managed_here)
                raise ValueError(
                    f"Mise en sommeil refusée : cette Tour gère encore {len(managed_here)} prise(s) ({names}). "
                    f"Utilisez l'évacuation préalable du pool."
                )

        wire_mode = "Veille_Secours" if mode == "Sommeil_Reserve" else ("Nominal" if mode == "Reveiller" else mode)
        self._publish_raw(f"sem6000/towers/{tower_uid}/cmd/mode", wire_mode, retain=False)
        ev = self.store.add_audit_event(
            pillar="DECISION",
            category="TOWER_MODE_COMMAND",
            actor=actor,
            target_uid=tower_uid,
            summary_fr=custom_reason or f"Commande '{mode}' envoyée à la Tour {tower_uid}.",
        )
        self._publish_json("sem6000/events/governance", ev, retain=False)

    def request_tower_sleep(self, tower_uid: str, *, drain_confirmed: bool = False) -> Dict[str, Any]:
        """Met une Tour en sommeil (réserve auto-réveillable) après vérification ou évacuation de son pool."""
        snap = self.build_network_snapshot()
        tower = next((t for t in snap["towers"] if t["tower_uid"] == tower_uid), None)
        if not tower:
            raise ValueError("Tour introuvable.")

        managed_here = [
            p for p in snap["plugs"]
            if p["admin_state"] == "MANAGED" and p["assigned_tower_uid"] == tower_uid
        ]
        if not managed_here:
            self.send_tower_mode(
                tower_uid,
                "Sommeil_Reserve",
                custom_reason=f"Tour '{tower['friendly_name']}' placée en Sommeil (réserve auto-réveillable, pool vide).",
            )
            return {"status": "SLEEPING", "transfers": []}

        # Calcul du plan d'évacuation vers les autres Tours actives éligibles
        towers_by_uid = {t["tower_uid"]: t for t in snap["towers"]}
        transfers: List[Dict[str, Any]] = []
        blocked: List[str] = []

        for p in managed_here:
            candidates = [
                (t_uid, cell)
                for t_uid, cell in p["per_tower"].items()
                if t_uid != tower_uid and cell.get("score", {}).get("eligible")
            ]
            candidates.sort(key=lambda item: int(item[1]["score"]["total"]), reverse=True)
            if not candidates:
                blocked.append(p["friendly_name"])
            else:
                best_uid, best_cell = candidates[0]
                transfers.append(
                    {
                        "plug_uid": p["plug_uid"],
                        "plug_name": p["friendly_name"],
                        "to_tower_uid": best_uid,
                        "to_tower_name": towers_by_uid[best_uid]["friendly_name"],
                        "avg_rssi": best_cell["avg_rssi"],
                        "score": best_cell["score"]["total"],
                    }
                )

        if blocked:
            return {
                "status": "BLOCKED_NO_TARGET",
                "blocked_plugs": blocked,
                "message_fr": (
                    f"Mise en sommeil impossible : {len(blocked)} prise(s) gérée(s) par {tower['friendly_name']} "
                    f"({', '.join(blocked)}) n'ont aucune autre Tour en service à portée fiable "
                    f"(>= {snap['policy']['radio_rules']['min_manageable_rssi_dbm']} dBm). "
                    f"Réveillez d'abord une autre Tour ou désaffectez ces prises."
                ),
            }

        if not drain_confirmed:
            return {
                "status": "CONFIRM_DRAIN",
                "tower_name": tower["friendly_name"],
                "transfers": transfers,
            }

        # Exécution séquentielle de l'évacuation puis mise en sommeil
        for tr in transfers:
            self.assign_plug(
                plug_uid=tr["plug_uid"],
                assigned_tower_uid=tr["to_tower_uid"],
                pinned=False,
                actor="admin",
                trigger="DRAIN_BEFORE_TOWER_SLEEP",
                reason_fr=(
                    f"Évacuation préalable à la mise en sommeil de {tower['friendly_name']} "
                    f"-> {tr['to_tower_name']} ({tr['avg_rssi']} dBm, score {tr['score']}/100)."
                ),
            )

        self.send_tower_mode(
            tower_uid,
            "Sommeil_Reserve",
            custom_reason=(
                f"Tour '{tower['friendly_name']}' placée en Sommeil (réserve auto-réveillable) "
                f"après évacuation de {len(transfers)} prise(s)."
            ),
        )
        return {"status": "DRAINED_AND_SLEEPING", "transfers": transfers}

    def update_tower_wifi(self, tower_uid: str, payload: Dict[str, Any]) -> Dict[str, Any]:
        cmd: Dict[str, Any] = {}
        audit_safe: Dict[str, Any] = {}
        with self._lock:
            t_cfg = self.towers.get(tower_uid, {}).get("config_current", {})
            t_fname = self.towers.get(tower_uid, {}).get("friendly_name", tower_uid)
            has_sec_in_cfg = bool(t_cfg.get("wifi_secondary_configured") or t_cfg.get("wifi_secondary_ssid"))

        if "wifi1_ssid" in payload and str(payload["wifi1_ssid"]).strip():
            cmd["wifi1_ssid"] = str(payload["wifi1_ssid"]).strip()[:32]
            audit_safe["wifi1_ssid"] = cmd["wifi1_ssid"]
            if "wifi1_pass" in payload and str(payload["wifi1_pass"]):
                cmd["wifi1_pass"] = str(payload["wifi1_pass"])[:64]
                audit_safe["wifi1_pass_updated"] = True
        if payload.get("wifi2_clear"):
            cmd["wifi2_ssid"] = ""
            cmd["wifi2_pass"] = ""
            audit_safe["wifi2_ssid"] = "(effacé)"
            has_sec_in_cfg = False
        elif "wifi2_ssid" in payload:
            s2 = str(payload["wifi2_ssid"]).strip()[:32]
            cmd["wifi2_ssid"] = s2
            audit_safe["wifi2_ssid"] = s2 or "(désactivé)"
            has_sec_in_cfg = bool(s2)
            if "wifi2_pass" in payload:
                cmd["wifi2_pass"] = str(payload["wifi2_pass"])[:64]
                audit_safe["wifi2_pass_updated"] = bool(cmd["wifi2_pass"])

        pref_val = str(payload.get("wifi_prefer", "") or "").strip().lower()
        if pref_val:
            if pref_val not in ("primary", "secondary"):
                raise ValueError("Préférence Wi-Fi invalide (valeurs acceptées : primary, secondary).")
            if pref_val == "secondary" and not has_sec_in_cfg:
                raise ValueError("Aucun profil Wi-Fi secondaire n'est configuré sur cette Tour.")
            cmd["wifi_prefer"] = pref_val
            audit_safe["wifi_prefer"] = pref_val

        if payload.get("reconnect_now"):
            cmd["reconnect_now"] = True
            audit_safe["reconnect_now"] = True

        if not cmd:
            raise ValueError("Aucun profil ou paramètre Wi-Fi valide fourni.")

        # SÉCURITÉ : strictement retain=False pour ne laisser aucun mot de passe sur Mosquitto !
        self._publish_json(f"sem6000/towers/{tower_uid}/cmd/wifi", cmd, retain=False)
        if pref_val and not ("wifi1_ssid" in cmd or "wifi2_ssid" in cmd):
            slot_fr = "Secondaire" if pref_val == "secondary" else "Primaire"
            summary_fr = (
                f"Bascule Wi-Fi demandée vers le profil {slot_fr} sur {t_fname} ({tower_uid})"
                + (" avec reconnexion immédiate." if cmd.get("reconnect_now") else ".")
            )
        else:
            summary_fr = f"Profils Wi-Fi NVS mis à jour pour {t_fname} ({tower_uid}) (sans exposition de secret)."

        ev = self.store.add_audit_event(
            pillar="DECISION",
            category="TOWER_WIFI_UPDATED",
            actor="admin",
            target_uid=tower_uid,
            summary_fr=summary_fr,
            details=audit_safe,
        )
        self._publish_json("sem6000/events/governance", ev, retain=False)
        return audit_safe

    def update_plug_registry_and_hw(
        self,
        plug_uid: str,
        *,
        registry_patch: Optional[Dict[str, Any]] = None,
        hw_patch: Optional[Dict[str, Any]] = None,
    ) -> Dict[str, Any]:
        with self._lock:
            meta = self.plug_meta_seen.get(plug_uid, {})
            cur_reg = copy.deepcopy(self.plug_registry.get(plug_uid, {}))
            cur_hw = copy.deepcopy(default_plug_hardware_config())
            if plug_uid in self.plug_hw_desired:
                cur_hw.update({k: v for k, v in self.plug_hw_desired[plug_uid].items() if k != "tariff_policy"})
                if isinstance(self.plug_hw_desired[plug_uid].get("tariff_policy"), dict):
                    cur_hw["tariff_policy"].update(self.plug_hw_desired[plug_uid]["tariff_policy"])

        mac = normalize_mac(str(cur_reg.get("mac") or meta.get("mac") or plug_uid.replace("sem_plug_", "")))
        cur_reg["plug_uid"] = plug_uid
        cur_reg["mac"] = mac
        if meta.get("hw"):
            cur_reg["hw"] = meta["hw"]

        if registry_patch:
            if "friendly_name" in registry_patch:
                cur_reg["friendly_name"] = str(registry_patch["friendly_name"]).strip()[:39]
            if "admin_state" in registry_patch:
                st = str(registry_patch["admin_state"]).upper()
                if st in {"DISCOVERED", "MANAGED", "IGNORED"}:
                    cur_reg["admin_state"] = st
            if "profile" in registry_patch:
                cur_reg["profile"] = str(registry_patch["profile"]).upper()
            if "pinned_tower_uid" in registry_patch:
                cur_reg["pinned_tower_uid"] = str(registry_patch["pinned_tower_uid"] or "").strip()
            if "notes" in registry_patch:
                cur_reg["notes"] = str(registry_patch["notes"])[:160]
            cur_reg["updated_at"] = now_iso_local()

            with self._lock:
                self.plug_registry[plug_uid] = cur_reg
            self._publish_json(f"sem6000/plugs/{plug_uid}/registry", cur_reg, retain=True)

            # Si on passe la prise en IGNORED ou DISCOVERED, on libère toute affectation active
            if cur_reg.get("admin_state") in ("IGNORED", "DISCOVERED"):
                with self._lock:
                    had_assigned = bool(self.decisions.get(plug_uid, {}).get("assigned_tower_uid"))
                if had_assigned:
                    self.assign_plug(
                        plug_uid=plug_uid,
                        assigned_tower_uid="",
                        pinned=False,
                        actor="admin",
                        trigger="ADMIN_UNASSIGNED",
                        reason_fr=f"Prise basculée au statut {cur_reg['admin_state']}.",
                        target_admin_state=str(cur_reg["admin_state"]),
                    )

        if hw_patch:
            if "sync_ble_name" in hw_patch:
                cur_hw["sync_ble_name"] = bool(hw_patch["sync_ble_name"])
            if "led_ring_enabled" in hw_patch:
                cur_hw["led_ring_enabled"] = bool(hw_patch["led_ring_enabled"])
            if "overload_pmax_w" in hw_patch:
                pmax = max(100, min(3680, int(hw_patch["overload_pmax_w"])))
                cur_hw["overload_pmax_w"] = pmax
            tp = hw_patch.get("tariff_policy", hw_patch)
            if isinstance(tp, dict):
                if "reduced_period_enabled" in tp:
                    cur_hw["tariff_policy"]["reduced_period_enabled"] = bool(tp["reduced_period_enabled"])
                if "standard_eur_per_kwh" in tp:
                    cur_hw["tariff_policy"]["standard_eur_per_kwh"] = round(float(tp["standard_eur_per_kwh"]), 4)
                if "reduced_eur_per_kwh" in tp:
                    cur_hw["tariff_policy"]["reduced_eur_per_kwh"] = round(float(tp["reduced_eur_per_kwh"]), 4)
                if "single_window_start" in tp:
                    cur_hw["tariff_policy"]["single_window_start"] = str(tp["single_window_start"])[:5]
                if "single_window_end" in tp:
                    cur_hw["tariff_policy"]["single_window_end"] = str(tp["single_window_end"])[:5]
            cur_hw["updated_at"] = now_iso_local()

            with self._lock:
                self.plug_hw_desired[plug_uid] = cur_hw
            self._publish_json(f"sem6000/plugs/{plug_uid}/hardware_config", cur_hw, retain=True)

        ev = self.store.add_audit_event(
            pillar="DECISION",
            category="PLUG_FICHE_UPDATED",
            actor="admin",
            target_uid=plug_uid,
            summary_fr=(
                f"Fiche prise '{cur_reg.get('friendly_name', plug_uid)}' mise à jour "
                f"(statut={cur_reg.get('admin_state', 'DISCOVERED')}, LED={'ON' if cur_hw['led_ring_enabled'] else 'OFF'}, "
                f"Pmax={cur_hw['overload_pmax_w']}W, HC={'ON' if cur_hw['tariff_policy']['reduced_period_enabled'] else 'OFF'}, "
                f"tarif={cur_hw['tariff_policy']['standard_eur_per_kwh']:.2f} €/kWh)."
            ),
            details={"registry": cur_reg, "hardware_config": cur_hw},
        )
        self._publish_json("sem6000/events/governance", ev, retain=False)
        self._save_vault_latest_safe(f"plug_fiche_updated:{plug_uid}")
        self._notify_sse("plug_updated")
        return {"registry": cur_reg, "hardware_config": cur_hw}

    def assign_plug(
        self,
        *,
        plug_uid: str,
        assigned_tower_uid: str,
        pinned: bool = False,
        actor: str = "admin",
        trigger: str = "ADMIN_MANUAL_ASSIGNMENT",
        reason_fr: str = "",
        source_rec_id: str = "",
        target_admin_state: Optional[str] = None,
    ) -> Dict[str, Any]:
        with self._lock:
            prev_dec = self.decisions.get(plug_uid, {})
            prev_tower = str(prev_dec.get("assigned_tower_uid", ""))
            meta = self.plug_meta_seen.get(plug_uid, {})
            reg = copy.deepcopy(self.plug_registry.get(plug_uid, {}))

        mac = normalize_mac(str(reg.get("mac") or meta.get("mac") or plug_uid.replace("sem_plug_", "")))
        new_state = target_admin_state or ("MANAGED" if assigned_tower_uid else "DISCOVERED")

        reg["plug_uid"] = plug_uid
        reg["mac"] = mac
        reg["admin_state"] = new_state
        reg["pinned_tower_uid"] = assigned_tower_uid if (pinned and assigned_tower_uid) else ""
        reg["updated_at"] = now_iso_local()

        dec_obj = {
            "decision_id": f"dec_{int(time.time() * 1000)}",
            "decided_at": now_iso_local(),
            "plug_uid": plug_uid,
            "mac": mac,
            "admin_state": new_state,
            "assigned_tower_uid": assigned_tower_uid,
            "previous_tower_uid": prev_tower,
            "pinned": bool(pinned and assigned_tower_uid),
            "origin": {
                "trigger": trigger,
                "actor": actor,
                "source_rec_id": source_rec_id,
                "reason_fr": reason_fr or (
                    f"Affectation à {assigned_tower_uid}" if assigned_tower_uid else "Désaffectation de la prise"
                ),
            },
            "handover_status": "PUBLISHED_TO_BROKER",
        }

        with self._lock:
            self.plug_registry[plug_uid] = reg
            self.decisions[plug_uid] = dec_obj
            # Si la prise quitte le périmètre géré (désaffectation / exclusion volontaire), demander à son ancienne Tour
            # de remettre son code PIN à 0000 avant de libérer le slot. En cas de transfert inter-tours, si elle est
            # réaffectée immédiatement, s'assurer qu'elle n'est pas marquée à réinitialiser.
            if prev_tower and not assigned_tower_uid and mac:
                self._pending_pin_release_by_tower.setdefault(prev_tower, set()).add(mac)
            elif assigned_tower_uid and mac:
                for rel_set in self._pending_pin_release_by_tower.values():
                    rel_set.discard(mac)
            if plug_uid not in self.plug_hw_desired:
                hw_def = default_plug_hardware_config()
                self.plug_hw_desired[plug_uid] = hw_def
            else:
                hw_def = None

        self._publish_json(f"sem6000/plugs/{plug_uid}/registry", reg, retain=True)
        if hw_def is not None:
            self._publish_json(f"sem6000/plugs/{plug_uid}/hardware_config", hw_def, retain=True)
        self._publish_json(f"sem6000/decisions/assignments/{plug_uid}", dec_obj, retain=True)
        self._republish_tower_assigned_pools()

        if source_rec_id:
            self.dismiss_recommendation(source_rec_id, actor=actor, log_event=False)

        fname = reg.get("friendly_name", mac)
        ev = self.store.add_audit_event(
            pillar="DECISION",
            category="PLUG_ASSIGNMENT_DECIDED",
            actor=actor,
            target_uid=plug_uid,
            summary_fr=(
                f"Prise '{fname}' ({mac}) -> "
                + (f"affectée à {assigned_tower_uid}" if assigned_tower_uid else f"désaffectée ({new_state})")
                + (f" [précédente: {prev_tower}]" if prev_tower else "")
                + f". Motif : {dec_obj['origin']['reason_fr']}"
            ),
            details=dec_obj,
        )
        self._publish_json("sem6000/events/governance", ev, retain=False)
        self._save_vault_latest_safe(f"plug_assigned:{plug_uid}")
        self._notify_sse("decisions_updated")
        return dec_obj

    def send_plug_relay(self, plug_uid: str, turn_on: bool, *, actor: str = "admin") -> Dict[str, Any]:
        with self._lock:
            dec = self.decisions.get(plug_uid, {})
            reg = self.plug_registry.get(plug_uid, {})
        if dec.get("admin_state") != "MANAGED" or not dec.get("assigned_tower_uid"):
            raise ValueError("Seule une prise actuellement Gérée par une Tour peut être commutée.")
        cmd = "ON" if turn_on else "OFF"
        fname = reg.get("friendly_name", plug_uid)
        self._publish_raw(f"sem6000/plugs/{plug_uid}/cmd/relay", cmd, retain=False, qos=1)
        ev = self.store.add_audit_event(
            pillar="DECISION",
            category="PLUG_RELAY_COMMAND",
            actor=actor,
            target_uid=plug_uid,
            summary_fr=f"Ordre relais '{cmd}' envoyé à la prise '{fname}' ({plug_uid}).",
        )
        self._publish_json("sem6000/events/governance", ev, retain=False)
        return {"plug_uid": plug_uid, "command": cmd}

    def set_plug_index_wh(
        self,
        plug_uid: str,
        new_index_wh: int,
        *,
        reason_fr: str = "",
        actor: str = "admin",
    ) -> Dict[str, Any]:
        val_wh = int(new_index_wh)
        if val_wh < 0 or val_wh > 999_999_999:
            raise ValueError("L'index énergétique doit être compris entre 0 Wh et 999 999 999 Wh.")

        with self._lock:
            reg = self.plug_registry.get(plug_uid, {})
            meta = self.plug_meta_seen.get(plug_uid, {})
            dec = self.decisions.get(plug_uid, {})
            tel = copy.deepcopy(self.plug_live_telemetry.get(plug_uid, {}))
            mir = copy.deepcopy(self.plug_energy_mirror.get(plug_uid, {}))
            assigned_t = str(dec.get("assigned_tower_uid") or "") if dec.get("admin_state") == "MANAGED" else ""
            carrier_online = bool(assigned_t and self.towers.get(assigned_t, {}).get("status") == "online")

        fname = str(reg.get("friendly_name") or plug_uid)
        mac = normalize_mac(str(reg.get("mac") or meta.get("mac") or dec.get("mac") or plug_uid.replace("sem_plug_", "")))
        prev_wh = tel.get("energy_wh", mir.get("perpetual_wh"))

        # 1. Envoi non-retained à toutes les Tours en ligne : la Tour porteuse met à jour RAM+NVS+Domoticz+energy_mirror,
        #    et toutes les autres Tours abaissent leur éventuel ancien plafond NVS local pour cette MAC !
        self._publish_json(
            f"sem6000/plugs/{plug_uid}/cmd/set_index_wh",
            {"perpetual_wh": val_wh},
            retain=False,
            qos=1,
        )

        # 2. Si aucune Tour porteuse n'est actuellement en ligne pour cette prise, mettre à jour directement le miroir Retained
        if not carrier_online:
            now_ep = int(time.time())
            new_mir = {
                "plug_uid": plug_uid,
                "mac": mac,
                "perpetual_wh": val_wh,
                "last_0400_wh": int(mir.get("last_0400_wh", 0)),
                "last_h23_wh": int(mir.get("last_h23_wh", 0)),
                "last_epoch": now_ep,
                "updated_by_tower": "controller_recalibration",
            }
            with self._lock:
                self.plug_energy_mirror[plug_uid] = new_mir
                if plug_uid in self.plug_live_telemetry:
                    self.plug_live_telemetry[plug_uid]["energy_wh"] = val_wh
                    self.plug_live_telemetry[plug_uid]["energy_kwh"] = round(val_wh / 1000.0, 3)
            self._publish_json(f"sem6000/plugs/{plug_uid}/energy_mirror", new_mir, retain=True, qos=1)
            if tel:
                tel_clean = {k: v for k, v in tel.items() if not str(k).startswith("_")}
                tel_clean["energy_wh"] = val_wh
                tel_clean["energy_kwh"] = round(val_wh / 1000.0, 3)
                self._publish_json(f"sem6000/plugs/{plug_uid}/state/telemetry", tel_clean, retain=True, qos=1)

        prev_txt = f"{int(prev_wh)} Wh ({int(prev_wh) / 1000.0:.3f} kWh)" if prev_wh is not None else "inconnu"
        note_txt = f" — Motif : {reason_fr.strip()}" if reason_fr.strip() else ""
        ev = self.store.add_audit_event(
            pillar="DECISION",
            category="PLUG_INDEX_RECALIBRATED",
            actor=actor,
            target_uid=plug_uid,
            summary_fr=(
                f"Index perpétuel de '{fname}' ({mac}) recalé : {prev_txt} -> "
                f"{val_wh} Wh ({val_wh / 1000.0:.3f} kWh) sur l'ensemble des Tours{note_txt}."
            ),
            details={"plug_uid": plug_uid, "mac": mac, "previous_wh": prev_wh, "new_wh": val_wh, "reason_fr": reason_fr},
        )
        self._publish_json("sem6000/events/governance", ev, retain=False)
        self._save_vault_latest_safe(f"plug_index_recalibrated:{plug_uid}")
        self._notify_sse("plug_telemetry")
        return {"plug_uid": plug_uid, "previous_wh": prev_wh, "new_wh": val_wh, "new_kwh": round(val_wh / 1000.0, 3)}

    def rollback_plug_decision(self, plug_uid: str) -> Dict[str, Any]:
        with self._lock:
            cur = self.decisions.get(plug_uid)
        if not cur:
            raise ValueError("Aucune décision active à annuler pour cette prise.")
        prev_tower = str(cur.get("previous_tower_uid", ""))
        curr_tower = str(cur.get("assigned_tower_uid", ""))
        return self.assign_plug(
            plug_uid=plug_uid,
            assigned_tower_uid=prev_tower,
            pinned=False,
            actor="admin",
            trigger="ADMIN_ROLLBACK",
            reason_fr=f"Annulation (Rollback) de l'affectation '{curr_tower or 'aucune'}' -> retour à '{prev_tower or 'non affectée'}'.",
        )

    def _republish_tower_assigned_pools(self) -> None:
        with self._lock:
            if self._broker_virgin_alert:
                raise ValueError(
                    "Protection Broker Vierge active : restaurez d'abord le coffre-fort (ou acquittez l'alerte) "
                    "pour ne pas écraser les pools locaux des Tours avec une liste vide."
                )
            tower_uids = list(self.towers.keys())
            decisions_vals = list(self.decisions.values())
            reg_map = copy.deepcopy(self.plug_registry)
            release_by_tower = {
                t_uid: sorted(list(macs))
                for t_uid, macs in self._pending_pin_release_by_tower.items()
                if macs
            }
            self._pending_pin_release_by_tower.clear()

        pools: Dict[str, List[Dict[str, Any]]] = {t_uid: [] for t_uid in tower_uids}
        for t_uid in release_by_tower.keys():
            pools.setdefault(t_uid, [])
        for d in decisions_vals:
            t_uid = str(d.get("assigned_tower_uid", ""))
            p_uid = str(d.get("plug_uid", ""))
            if d.get("admin_state") == "MANAGED" and t_uid:
                reg = reg_map.get(p_uid, {})
                pools.setdefault(t_uid, []).append(
                    {
                        "plug_uid": p_uid,
                        "mac": d.get("mac", ""),
                        "friendly_name": reg.get("friendly_name", p_uid),
                        "profile": reg.get("profile", "IT_MEDIA"),
                    }
                )

        for t_uid, items in pools.items():
            payload_obj: Dict[str, Any] = {"plugs": items}
            rel_macs = release_by_tower.get(t_uid)
            if rel_macs:
                payload_obj["release_pin_macs"] = rel_macs
            self._publish_json(f"sem6000/towers/{t_uid}/assigned_pool", payload_obj, retain=True)

    def _persist_park_pin_in_env_file(self, clean_hex: str) -> None:
        if not self.env_file:
            return
        lines: List[str] = []
        found = False
        if self.env_file.exists():
            for raw_line in self.env_file.read_text(encoding="utf-8", errors="replace").splitlines():
                stripped = raw_line.strip()
                if stripped.startswith("SEM_PARK_PIN_HEX="):
                    lines.append(f"SEM_PARK_PIN_HEX='{clean_hex}'")
                    found = True
                else:
                    lines.append(raw_line)
        else:
            lines.extend(
                [
                    "# Configuration locale sécurisée SEMNetworkController (permissions 0600, hors Git)",
                    f"SEM_MQTT_HOSTS={','.join(self.broker_hosts)}",
                    f"SEM_MQTT_PORT={self.broker_port}",
                    f"SEM_MQTT_USER={self.mqtt_user}",
                ]
            )
            if self.mqtt_password:
                lines.append(f"SEM_MQTT_PASSWORD='{self.mqtt_password}'")
        if not found:
            lines.append(f"SEM_PARK_PIN_HEX='{clean_hex}'")
        self.env_file.write_text("\n".join(lines) + "\n", encoding="utf-8")
        try:
            os.chmod(self.env_file, 0o600)
        except OSError:
            pass

    def set_park_pin_hex(self, new_pin_hex: str, *, actor: str = "admin") -> Dict[str, Any]:
        """Met à jour le secret PIN 32 bits du parc dans webapp/.env (0600) et le pousse en non-retained aux Tours."""
        pin_int = parse_pin_hex32(new_pin_hex)
        clean_hex = f"{pin_int:08X}"
        new_tag = compute_pin_fingerprint_tag(pin_int)
        locks_app = (pin_int != 0) and pin_has_non_bcd_hex_digit(clean_hex)

        with self._lock:
            prev_tag = compute_pin_fingerprint_tag(self._park_pin_int)
            self._park_pin_int = pin_int
            self._park_pin_hex = clean_hex
            os.environ["SEM_PARK_PIN_HEX"] = clean_hex
            tower_uids = list(self.towers.keys())
            now = time.time()
            for t_uid in tower_uids:
                self._last_pin_autopush_by_tower[t_uid] = now

        self._persist_park_pin_in_env_file(clean_hex)

        # SÉCURITÉ : Envoi strictement en retain=False pour qu'aucun secret ne réside sur Mosquitto !
        for t_uid in tower_uids:
            self._publish_json(
                f"sem6000/towers/{t_uid}/cmd/pin",
                {"new_pin_hex": clean_hex},
                retain=False,
                qos=1,
            )

        summary = (
            f"Code PIN 32 bits du parc mis à jour ({prev_tag} -> {new_tag}) : sauvegardé dans webapp/.env (0600) "
            f"et poussé en non-retained à {len(tower_uids)} Tour(s)."
            if pin_int != 0
            else f"Code PIN du parc ramené à la valeur d'usine 0000 ({prev_tag} -> 0000_USINE) sur {len(tower_uids)} Tour(s)."
        )
        ev = self.store.add_audit_event(
            pillar="POLICY",
            category="PARK_PIN_UPDATED",
            actor=actor,
            summary_fr=summary,
            details={
                "previous_pin_tag": prev_tag,
                "park_pin_tag": new_tag,
                "locks_mobile_app": locks_app,
                "towers_notified": tower_uids,
            },
        )
        self._publish_json("sem6000/events/governance", ev, retain=False)
        self._save_vault_latest_safe("park_pin_updated")
        self._notify_sse("security_updated")
        return {
            "park_pin_configured": pin_int != 0,
            "park_pin_tag": new_tag,
            "locks_mobile_app": locks_app,
            "towers_notified": len(tower_uids),
        }

    def approve_recommendation(self, rec_id: str, pin_after: bool = False) -> Dict[str, Any]:
        with self._lock:
            rec = copy.deepcopy(self.recommendations.get(rec_id))
        if not rec:
            raise ValueError("Recommandation introuvable ou déjà clôturée.")
        if rec.get("action_type") == "WAKE_TOWER":
            target_t = str(rec["recommended_tower_uid"])
            self.send_tower_mode(
                target_t,
                "Nominal",
                actor="admin",
                custom_reason=f"Réveil de la réserve {rec.get('recommended_tower_name', target_t)} approuvé par l'administrateur.",
            )
            self.dismiss_recommendation(rec_id, actor="admin", log_event=False)
            return {"action": "WAKE_TOWER", "tower_uid": target_t}
        return self.assign_plug(
            plug_uid=str(rec["plug_uid"]),
            assigned_tower_uid=str(rec["recommended_tower_uid"]),
            pinned=pin_after,
            actor="admin",
            trigger="ADMIN_APPROVED_RECOMMENDATION",
            source_rec_id=rec_id,
            reason_fr=str(rec.get("summary_fr", "Recommandation approuvée par l'administrateur.")),
        )

    def dismiss_recommendation(self, rec_id: str, *, actor: str = "admin", pin_current: bool = False, log_event: bool = True) -> None:
        with self._lock:
            rec = self.recommendations.pop(rec_id, None)
        self._publish_raw(f"sem6000/recommendations/{rec_id}", "", retain=True)

        if rec and pin_current and rec.get("plug_uid") and rec.get("current_tower_uid"):
            self.update_plug_registry_and_hw(
                str(rec["plug_uid"]),
                registry_patch={"pinned_tower_uid": str(rec["current_tower_uid"])},
            )

        if rec and log_event:
            ev = self.store.add_audit_event(
                pillar="RECOMMENDATION",
                category="RECOMMENDATION_DISMISSED",
                actor=actor,
                target_uid=str(rec.get("plug_uid", "")),
                summary_fr=(
                    f"Recommandation '{rec.get('summary_fr', rec_id)}' refusée"
                    + (" (prise épinglée sur sa Tour actuelle)." if pin_current else ".")
                ),
            )
            self._publish_json("sem6000/events/governance", ev, retain=False)
        self._notify_sse("recommendations_updated")

    def update_global_policy(self, new_policy: Dict[str, Any]) -> Dict[str, Any]:
        merged = self._merge_policy(new_policy)
        merged["updated_at"] = now_iso_local()
        merged["updated_by"] = "admin"
        with self._lock:
            self.policy = merged
            self._policy_seen_on_broker = True
        self._publish_json("sem6000/policies/global", merged, retain=True)
        ev = self.store.add_audit_event(
            pillar="POLICY",
            category="GLOBAL_POLICY_UPDATED",
            actor="admin",
            summary_fr=(
                f"Politique globale mise à jour (seuil GATT={merged['radio_rules']['min_manageable_rssi_dbm']} dBm, "
                f"hystérésis=+{merged['radio_rules']['handover_min_gain_db']} dB, "
                f"max={merged['capacity_rules']['max_plugs_per_tower']} prises/Tour)."
            ),
            details=merged,
        )
        self._publish_json("sem6000/events/governance", ev, retain=False)
        self._save_vault_latest_safe("global_policy_updated")
        self._notify_sse("policy_updated")
        return merged

    # ------------------------------------------------------------------
    # Observabilité, Sondes Déterministes & Réconciliation Domoticz (BKL-013)
    # ------------------------------------------------------------------
    def _merge_observability_policy(self, incoming: Dict[str, Any]) -> Dict[str, Any]:
        merged = copy.deepcopy(DEFAULT_OBSERVABILITY_POLICY)
        if not isinstance(incoming, dict):
            return merged

        chk = int(incoming.get("check_period_min", merged["check_period_min"]))
        merged["check_period_min"] = chk if chk in (5, 15, 30, 60) else max(5, min(60, chk))
        merged["domoticz_wh_tolerance"] = max(2, min(500, int(incoming.get("domoticz_wh_tolerance", 15))))
        merged["gatt_warn_fail_pct"] = max(2, min(80, int(incoming.get("gatt_warn_fail_pct", 15))))

        mode = str(incoming.get("learning_mode", "OFF") or "OFF").upper()
        if mode not in ("OFF", "TTL_24H", "TTL_7D", "PERMANENT"):
            mode = "OFF"
        merged["learning_mode"] = mode

        scope = str(incoming.get("learning_scope", "all") or "all").strip()
        merged["learning_scope"] = scope or "all"

        exp_ep = int(incoming.get("learning_expires_epoch", 0) or 0)
        now_ep = int(time.time())
        if mode == "OFF":
            merged["learning_active"] = False
            merged["learning_expires_epoch"] = 0
        elif mode == "PERMANENT":
            merged["learning_active"] = True
            merged["learning_expires_epoch"] = 0
        else:
            if exp_ep <= 0:
                ttl_s = 86400 if mode == "TTL_24H" else (7 * 86400)
                exp_ep = now_ep + ttl_s
            if exp_ep <= now_ep:
                merged["learning_mode"] = "OFF"
                merged["learning_active"] = False
                merged["learning_expires_epoch"] = 0
            else:
                merged["learning_active"] = True
                merged["learning_expires_epoch"] = exp_ep

        for k in ("schema_version", "updated_at", "updated_by"):
            if k in incoming:
                merged[k] = incoming[k]
        return merged

    def _check_observability_ttl_expiration(self, now: float) -> None:
        expired_pol: Optional[Dict[str, Any]] = None
        with self._lock:
            pol = self.observability_policy
            exp_ep = int(pol.get("learning_expires_epoch", 0) or 0)
            if pol.get("learning_active") and exp_ep > 0 and int(now) >= exp_ep:
                pol["learning_mode"] = "OFF"
                pol["learning_active"] = False
                pol["learning_expires_epoch"] = 0
                pol["updated_at"] = now_iso_local()
                pol["updated_by"] = "ttl_auto_off"
                expired_pol = copy.deepcopy(pol)
        if expired_pol:
            self._publish_json("sem6000/policies/observability", expired_pol, retain=True)
            ev = self.store.add_audit_event(
                pillar="POLICY",
                category="OBSERVABILITY_TTL_EXPIRED",
                actor="controller",
                summary_fr="Fenêtre d'observation Niveau 2 (Débogage / Apprentissage) arrivée à échéance -> retour automatique en Surveillance sobre Niveau 1.",
                details=expired_pol,
            )
            self._publish_json("sem6000/events/governance", ev, retain=False)
            self._notify_sse("observability_updated")

    def _merge_network_policy(self, incoming: Dict[str, Any]) -> Dict[str, Any]:
        merged = derive_default_network_policy(self.broker_hosts, self.broker_port)
        loopbacks = {"127.0.0.1", "localhost", "::1", "0.0.0.0"}
        if "broker_primary_host" in incoming:
            pri = str(incoming.get("broker_primary_host") or "").strip()[:63]
            if pri.lower() in loopbacks:
                raise ValueError("L'adresse Broker Primaire destinée aux Tours ESP32 ne peut pas être 127.0.0.1 / localhost.")
            merged["broker_primary_host"] = pri
        if "broker_secondary_host" in incoming:
            sec = str(incoming.get("broker_secondary_host") or "").strip()[:63]
            if sec.lower() in loopbacks:
                raise ValueError("L'adresse Broker Secours destinée aux Tours ESP32 ne peut pas être 127.0.0.1 / localhost.")
            merged["broker_secondary_host"] = sec
        if "broker_port" in incoming and incoming.get("broker_port") is not None:
            port = int(incoming["broker_port"])
            if not (1 <= port <= 65535):
                raise ValueError("Port TCP MQTT invalide (1..65535).")
            merged["broker_port"] = port
        for k in ("schema_version", "updated_at", "updated_by"):
            if k in incoming:
                merged[k] = incoming[k]
        return merged

    def update_network_policy(self, patch: Dict[str, Any]) -> Dict[str, Any]:
        with self._lock:
            base = copy.deepcopy(self.network_policy)
        incoming = copy.deepcopy(base)
        incoming.update(patch or {})
        merged = self._merge_network_policy(incoming)
        if not merged.get("broker_primary_host"):
            raise ValueError("Indiquez au moins l'adresse IP LAN Primaire (Ethernet) du broker MQTT.")
        merged["updated_at"] = now_iso_local()
        merged["updated_by"] = "admin"
        with self._lock:
            self.network_policy = merged
            self._net_policy_seen_on_broker = True

        self._publish_json("sem6000/policies/network", merged, retain=True)
        ev = self.store.add_audit_event(
            pillar="POLICY",
            category="NETWORK_POLICY_UPDATED",
            actor="admin",
            summary_fr=(
                f"Routage Broker LAN des Tours mis à jour : Primaire (Ethernet) = {merged['broker_primary_host']}:{merged['broker_port']} | "
                f"Secours (Wi-Fi) = {merged['broker_secondary_host'] or '(aucun)'}."
            ),
            details=merged,
        )
        self._publish_json("sem6000/events/governance", ev, retain=False)
        self._save_vault_latest_safe("network_policy_updated")
        self._notify_sse("network_policy_updated")
        return merged

    def update_observability_policy(self, patch: Dict[str, Any]) -> Dict[str, Any]:
        with self._lock:
            base = copy.deepcopy(self.observability_policy)
        incoming = copy.deepcopy(base)
        incoming.update(patch or {})

        # Si l'admin ré-arme explicitement un mode TTL, recalculer l'échéance à partir de maintenant
        new_mode = str((patch or {}).get("learning_mode", "")).upper()
        if new_mode in ("TTL_24H", "TTL_7D"):
            ttl_s = 86400 if new_mode == "TTL_24H" else (7 * 86400)
            incoming["learning_expires_epoch"] = int(time.time()) + ttl_s

        merged = self._merge_observability_policy(incoming)
        merged["updated_at"] = now_iso_local()
        merged["updated_by"] = "admin"
        with self._lock:
            self.observability_policy = merged
            self._obs_policy_seen_on_broker = True

        self._publish_json("sem6000/policies/observability", merged, retain=True)
        ev = self.store.add_audit_event(
            pillar="POLICY",
            category="OBSERVABILITY_POLICY_UPDATED",
            actor="admin",
            summary_fr=(
                f"Observabilité mise à jour : contrôle Niveau 1 toutes les {merged['check_period_min']} min, "
                f"tolérance Domoticz ±{merged['domoticz_wh_tolerance']} Wh, alerte GATT {merged['gatt_warn_fail_pct']} %, "
                f"sondes Niveau 2 = {merged['learning_mode']} (cible={merged['learning_scope']})."
            ),
            details=merged,
        )
        self._publish_json("sem6000/events/governance", ev, retain=False)
        self._save_vault_latest_safe("observability_policy_updated")
        # Rafraîchir immédiatement le bilan de cohérence avec les nouveaux seuils
        self.run_diagnostics_check(record_snapshot=False, force_tower_refresh=True)
        return merged

    def reset_learning_counters(self, target_tower_uid: str = "all") -> Dict[str, Any]:
        with self._lock:
            if target_tower_uid and target_tower_uid != "all":
                if target_tower_uid not in self.towers:
                    raise ValueError(f"Tour '{target_tower_uid}' introuvable.")
                targets = [target_tower_uid]
            else:
                targets = [uid for uid, t in self.towers.items() if t.get("status") == "online"]

        for t_uid in targets:
            self._publish_json(f"sem6000/towers/{t_uid}/cmd/diag", {"action": "reset_l2"}, retain=False, qos=1)

        ev = self.store.add_audit_event(
            pillar="DECISION",
            category="DIAG_L2_COUNTERS_RESET",
            actor="admin",
            target_uid=target_tower_uid,
            summary_fr=f"Remise à zéro des compteurs de session GATT demandée sur {len(targets)} Tour(s) ({target_tower_uid}).",
        )
        self._publish_json("sem6000/events/governance", ev, retain=False)
        return {"towers_notified": targets}

    def clear_crash_counters(self, target_tower_uid: str = "all") -> Dict[str, Any]:
        with self._lock:
            if target_tower_uid and target_tower_uid != "all":
                if target_tower_uid not in self.towers:
                    raise ValueError(f"Tour '{target_tower_uid}' introuvable.")
                targets = [target_tower_uid]
            else:
                targets = [uid for uid, t in self.towers.items() if t.get("status") == "online"]

        for t_uid in targets:
            self._publish_json(f"sem6000/towers/{t_uid}/cmd/diag", {"action": "clear_crashes"}, retain=False, qos=1)

        ev = self.store.add_audit_event(
            pillar="DECISION",
            category="DIAG_NVS_CRASHES_CLEARED",
            actor="admin",
            target_uid=target_tower_uid,
            summary_fr=f"Acquittement et remise à zéro du compteur de crashs NVS demandés sur {len(targets)} Tour(s) ({target_tower_uid}).",
        )
        self._publish_json("sem6000/events/governance", ev, retain=False)
        return {"towers_notified": targets}

    def run_diagnostics_check(
        self,
        *,
        record_snapshot: bool = True,
        force_tower_refresh: bool = False,
    ) -> Dict[str, Any]:
        if force_tower_refresh and self.mqtt_connected:
            with self._lock:
                online_uids = [uid for uid, t in self.towers.items() if t.get("status") == "online"]
            for t_uid in online_uids:
                self._publish_json(f"sem6000/towers/{t_uid}/cmd/diag", {"action": "refresh"}, retain=False, qos=0)

        snap = self.build_network_snapshot()
        with self._lock:
            obs_pol = copy.deepcopy(self.observability_policy)
            mirrors_copy = copy.deepcopy(self.plug_energy_mirror)
            mqtt_disc = self._mqtt_disconnect_count
            virgin_alert = bool(self._broker_virgin_alert)
            virgin_note = str(self._broker_virgin_note_fr)
            dom_db = self._domoticz_db_path
            if dom_db is None or not dom_db.exists():
                dom_db = resolve_domoticz_db_path()
                self._domoticz_db_path = dom_db
                self.vault.update_domoticz_db_path(dom_db)

        host_h = collect_host_health(
            sem_db_path=self.store.db_path,
            domoticz_db_path=dom_db,
            controller_started_ts=self._started_ts,
            mqtt_connected=self.mqtt_connected,
            mqtt_disconnect_count=mqtt_disc,
        )
        dom_recon = reconcile_domoticz_sqlite(
            domoticz_db_path=dom_db,
            plugs_snapshot=snap["plugs"],
            energy_mirrors=mirrors_copy,
            wh_tolerance=int(obs_pol.get("domoticz_wh_tolerance", 15)),
        )
        invariants = evaluate_system_invariants(
            mqtt_connected=self.mqtt_connected,
            towers=snap["towers"],
            plugs=snap["plugs"],
            host_health=host_h,
            domoticz_recon=dom_recon,
            gatt_warn_fail_pct=float(obs_pol.get("gatt_warn_fail_pct", 15)),
            broker_virgin_alert=virgin_alert,
            broker_virgin_note_fr=virgin_note,
        )

        # Journalisation automatique des transitions vers ALERT dans le journal de gouvernance
        current_alert_ids = {c["id"] for c in invariants["checks"] if c["status"] == "ALERT"}
        with self._lock:
            new_alerts = current_alert_ids - self._last_alert_ids_logged
            self._last_alert_ids_logged = current_alert_ids
        for chk in invariants["checks"]:
            if chk["id"] in new_alerts:
                ev_a = self.store.add_audit_event(
                    pillar="OBSERVED",
                    category="HEALTH_INVARIANT_ALERT",
                    actor="diagnostics",
                    target_uid=chk["id"],
                    summary_fr=f"[Sonde {chk['title']}] {chk['summary_fr']}",
                    details=chk,
                )
                if self.mqtt_connected:
                    self._publish_json("sem6000/events/governance", ev_a, retain=False)

        if record_snapshot:
            compact_towers: Dict[str, Any] = {}
            for t in snap["towers"]:
                h = t.get("health") or {}
                hp = h.get("heap") or {}
                bt = h.get("boot") or {}
                gt = h.get("gatt") or {}
                compact_towers[t["tower_uid"]] = {
                    "online": t.get("status") == "online",
                    "free_kb": round(float(hp["free_b"]) / 1024.0, 1) if hp.get("free_b") is not None else None,
                    "min_free_kb": round(float(hp["min_free_b"]) / 1024.0, 1) if hp.get("min_free_b") is not None else None,
                    "frag_pct": hp.get("frag_pct"),
                    "crashes": bt.get("crash_count"),
                    "gatt_ok": gt.get("ok_total"),
                    "gatt_fail": gt.get("fail_total"),
                }
            compact_metrics = {
                "host": {
                    "cpu_temp_c": host_h.get("cpu_temp_c"),
                    "disk_free_gb": (host_h.get("storage") or {}).get("free_gb"),
                    "sem_db_kb": (host_h.get("storage") or {}).get("sem_network_db_kb"),
                    "under_voltage": bool((host_h.get("power_throttled") or {}).get("under_voltage_now")),
                },
                "domoticz": {
                    "available": dom_recon.get("available"),
                    "synced": dom_recon.get("synced_count"),
                    "drifts": dom_recon.get("drift_count"),
                    "timeouts": dom_recon.get("timeout_count"),
                    "max_abs_delta_wh": dom_recon.get("max_abs_delta_wh"),
                },
                "towers": compact_towers,
            }
            self.store.record_health_snapshot(invariants["overall_status"], compact_metrics)

        trends_24h = self.store.get_health_history_summary(hours=24)
        trends_30d = self.store.get_health_history_summary(hours=24 * 30)

        diag_obj = {
            "checked_at": now_iso_local(),
            "checked_at_epoch": int(time.time()),
            "invariants": invariants,
            "host": host_h,
            "domoticz": dom_recon,
            "trends_24h": trends_24h,
            "trends_30d": trends_30d,
        }
        with self._lock:
            self._last_diag_check_ts = time.time()
            self._last_diagnostics_state = diag_obj

        self._notify_sse("diagnostics_updated")
        return diag_obj

    def build_diagnostics_bundle(self) -> Dict[str, Any]:
        """Construit le bundle JSON auto-porteur complet ('Raw API' esprit SixBack) pour inspection ou archivage."""
        diag = self.run_diagnostics_check(record_snapshot=False, force_tower_refresh=False)
        snap = self.build_network_snapshot()
        with self._lock:
            mirrors_copy = copy.deepcopy(self.plug_energy_mirror)

        return {
            "bundle_schema": "sem6000_diagnostics_bundle_v1",
            "console_version": CONSOLE_VERSION,
            "generated_at": now_iso_local(),
            "vault": snap.get("vault", {}),
            "network_policy": snap.get("network_policy", {}),
            "observability_policy": snap.get("observability_policy", {}),
            "invariants": diag["invariants"],
            "host": diag["host"],
            "domoticz_reconciliation": diag["domoticz"],
            "history_trends": {
                "last_24h": diag["trends_24h"],
                "last_7d": self.store.get_health_history_summary(hours=24 * 7),
                "last_30d": diag["trends_30d"],
                "recent_snapshots": self.store.list_recent_health_snapshots(limit=48),
            },
            "mqtt": snap["mqtt"],
            "towers": snap["towers"],
            "plugs": snap["plugs"],
            "energy_mirrors": mirrors_copy,
            "global_policy": snap["policy"],
            "open_recommendations": snap["recommendations"],
            "recent_audit_events": self.store.list_audit_events(limit=60),
        }

    def seed_known_equipment_names(self) -> int:
        """Option à la demande : importe les noms humains depuis docs/SEM6000 - adresses MAC de mes equipements.txt."""
        if not self.known_macs_file or not self.known_macs_file.exists():
            raise ValueError("Fichier docs/SEM6000 - adresses MAC de mes equipements.txt introuvable.")

        mapping: Dict[str, str] = {}
        for line in self.known_macs_file.read_text(encoding="utf-8", errors="replace").splitlines():
            s = line.strip()
            if not s or ":" not in s:
                continue
            tokens = s.split()
            mac_cand = normalize_mac(tokens[-1])
            if len(mac_cand) == 17 and mac_cand.count(":") == 5:
                label = s[: s.rfind(tokens[-1])].strip()
                if label:
                    mapping[mac_cand] = label

        updated_count = 0
        snap = self.build_network_snapshot()
        for p in snap["plugs"]:
            mac = p["mac"]
            if mac in mapping and not p["has_custom_name"]:
                self.update_plug_registry_and_hw(
                    p["plug_uid"],
                    registry_patch={"friendly_name": mapping[mac]},
                )
                updated_count += 1

        return updated_count

    # ------------------------------------------------------------------
    # Mise à jour Firmware Sans Fil (OTA HTTP + Manifeste Scellé + Jeton Éphémère)
    # ------------------------------------------------------------------
    def _extract_embedded_fw_manifest(self, raw_bytes: bytes) -> Dict[str, Any]:
        """
        Extrait de manière 100 % déterministe le cartouche binaire scellé en .rodata :
          @@SEM6000_FW_MANIFEST|fw=X.Y.Z|tower=A.B.C|managed=D.E.F|device=G.H.I|END@@
        Fallback strict (uniquement pour les images pré-v0.2.4 dépourvues de manifeste) :
          chaîne C isolée par octets nuls \\x000.2.x\\x00.
        """
        m = re.search(
            rb"@@SEM6000_FW_MANIFEST"
            rb"\|fw=([0-9]+\.[0-9]+\.[0-9]+)"
            rb"\|tower=([0-9]+\.[0-9]+\.[0-9]+)"
            rb"\|managed=([0-9]+\.[0-9]+\.[0-9]+)"
            rb"\|device=([0-9]+\.[0-9]+\.[0-9]+)"
            rb"\|END@@",
            raw_bytes,
        )
        if m:
            fw = m.group(1).decode("ascii")
            tw = m.group(2).decode("ascii")
            mg = m.group(3).decode("ascii")
            dv = m.group(4).decode("ascii")
            return {
                "fw_version_hint": fw,
                "manifest_verified": True,
                "layers": {"node": fw, "tower": tw, "managed": mg, "device": dv},
            }

        # Repli strict uniquement pour un binaire antérieur à v0.2.4 (ex: v0.2.3 déjà présent sur disque)
        legacy_candidates = re.findall(rb"\x00(0\.[2-9]\.[0-9]+)\x00", raw_bytes)
        if legacy_candidates:
            best = max(
                (c.decode("ascii") for c in legacy_candidates),
                key=lambda s: tuple(int(x) for x in s.split(".")),
            )
            return {"fw_version_hint": best, "manifest_verified": False, "layers": {}}

        return {"fw_version_hint": "", "manifest_verified": False, "layers": {}}

    def stage_ota_firmware_bytes(self, raw_bytes: bytes, source_name: str = "firmware.bin") -> Dict[str, Any]:
        if not self.ota_staging_dir:
            raise ValueError("Répertoire OTA non configuré.")
        size_b = len(raw_bytes)
        if size_b < 200_000 or size_b > 3_145_728:
            raise ValueError(
                f"Taille binaire invalide ({size_b} octets) : un firmware ESP32-S3 doit faire entre 200 Ko et 3 Mo."
            )
        if raw_bytes[0] != 0xE9:
            raise ValueError("Fichier invalide : octet magique ESP32 (0xE9) absent en tête du binaire.")

        self.ota_staging_dir.mkdir(parents=True, exist_ok=True)
        bin_path = self.ota_staging_dir / "firmware.bin"
        meta_path = self.ota_staging_dir / "firmware.json"

        md5_hex = hashlib.md5(raw_bytes).hexdigest()
        sha256_short = hashlib.sha256(raw_bytes).hexdigest()[:12]
        manifest = self._extract_embedded_fw_manifest(raw_bytes)
        fw_hint = manifest["fw_version_hint"]
        clean_name = Path(source_name or "firmware.bin").name[:80]

        meta = {
            "filename": clean_name,
            "source_name": source_name,
            "size_bytes": size_b,
            "md5": md5_hex,
            "sha256_short": sha256_short,
            "fw_version_hint": fw_hint,
            "manifest_verified": manifest["manifest_verified"],
            "layers": manifest["layers"],
            "staged_at": now_iso_local(),
        }
        bin_path.write_bytes(raw_bytes)
        meta_path.write_text(json.dumps(meta, ensure_ascii=False, indent=2), encoding="utf-8")

        if manifest["manifest_verified"]:
            ver_txt = f" (manifeste scellé v{fw_hint})"
        elif fw_hint:
            ver_txt = f" (image pré-v0.2.4 : v{fw_hint})"
        else:
            ver_txt = ""
        ev = self.store.add_audit_event(
            pillar="DECISION",
            category="OTA_FIRMWARE_STAGED",
            actor="admin",
            summary_fr=f"Firmware OTA '{clean_name}'{ver_txt} prêt au déploiement ({size_b // 1024} Ko, MD5 {md5_hex[:8]}…).",
            details=meta,
        )
        self._publish_json("sem6000/events/governance", ev, retain=False)
        self._notify_sse("ota_staged")
        return meta

    def stage_ota_from_local_pio_build(self) -> Dict[str, Any]:
        if not self.pio_default_bin_path or not self.pio_default_bin_path.exists():
            raise ValueError(
                "Aucun binaire PlatformIO local trouvé (.pio/build/exp-27-tower-domoticz/firmware.bin)."
            )
        raw = self.pio_default_bin_path.read_bytes()
        return self.stage_ota_firmware_bytes(raw, source_name="build PlatformIO (exp-27-tower-domoticz)")

    def get_ota_catalog_info(self) -> Dict[str, Any]:
        staged: Optional[Dict[str, Any]] = None
        if self.ota_staging_dir:
            bin_path = self.ota_staging_dir / "firmware.bin"
            meta_path = self.ota_staging_dir / "firmware.json"
            if bin_path.exists() and meta_path.exists():
                try:
                    staged = json.loads(meta_path.read_text(encoding="utf-8"))
                    # Migration transparente d'un firmware.json généré par l'ancienne heuristique v0.2.3
                    if isinstance(staged, dict) and "manifest_verified" not in staged:
                        manifest = self._extract_embedded_fw_manifest(bin_path.read_bytes())
                        staged.update(manifest)
                        meta_path.write_text(json.dumps(staged, ensure_ascii=False, indent=2), encoding="utf-8")
                except Exception:
                    staged = None

        local_pio: Dict[str, Any] = {"available": False}
        if self.pio_default_bin_path and self.pio_default_bin_path.exists():
            try:
                st = self.pio_default_bin_path.stat()
                raw_local = self.pio_default_bin_path.read_bytes()
                manifest_local = self._extract_embedded_fw_manifest(raw_local)
                local_pio = {
                    "available": True,
                    "size_bytes": int(st.st_size),
                    "mtime_iso": datetime.fromtimestamp(st.st_mtime).astimezone().isoformat(timespec="seconds"),
                    "md5": hashlib.md5(raw_local).hexdigest(),
                    **manifest_local,
                }
            except Exception:
                local_pio = {"available": False}

        return {"staged": staged, "local_pio_build": local_pio}

    def _detect_lan_ip_for_target(self, target_ip: str) -> str:
        override = os.environ.get("SEM_OTA_PUBLIC_HOST", "").strip()
        if override:
            return override
        probe_target = target_ip if (target_ip and target_ip != "0.0.0.0") else self.active_broker_host
        for cand in (probe_target, self.active_broker_host, "192.168.2.38", "8.8.8.8"):
            if not cand or cand == "127.0.0.1":
                continue
            try:
                s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
                try:
                    s.connect((cand, 1883))
                    local_ip = s.getsockname()[0]
                finally:
                    s.close()
                if local_ip and not local_ip.startswith("127."):
                    return local_ip
            except OSError:
                continue
        raise ValueError(
            "Impossible de déterminer l'IP réseau locale de cette machine pour servir le firmware OTA "
            "(renseignez SEM_OTA_PUBLIC_HOST ou lancez la Console hors 127.0.0.1)."
        )

    def trigger_tower_ota(self, tower_uid: str, *, host_override: str = "") -> Dict[str, Any]:
        if not self.ota_staging_dir:
            raise ValueError("Répertoire OTA non configuré.")
        bin_path = self.ota_staging_dir / "firmware.bin"
        meta_path = self.ota_staging_dir / "firmware.json"
        if not bin_path.exists() or not meta_path.exists():
            raise ValueError("Aucun firmware OTA n'est chargé. Importez un .bin ou chargez le build PlatformIO local.")

        meta = json.loads(meta_path.read_text(encoding="utf-8"))
        with self._lock:
            t = self.towers.get(tower_uid)
            if not t:
                raise ValueError(f"Tour '{tower_uid}' introuvable.")
            if t.get("status") != "online":
                raise ValueError(f"La Tour '{t.get('friendly_name', tower_uid)}' est hors ligne.")
            cfg = t.get("config_current", {})
            if not cfg.get("fw_version"):
                raise ValueError(
                    f"La Tour '{t.get('friendly_name', tower_uid)}' exécute un firmware antérieur à v0.2.3 : "
                    f"un dernier flash USB est nécessaire pour activer l'OTA."
                )
            tower_ip = str(cfg.get("ip") or "")
            fname = t.get("friendly_name", tower_uid)

        server_ip = host_override.strip() or self._detect_lan_ip_for_target(tower_ip)
        token = secrets.token_urlsafe(18)
        now = time.time()
        with self._lock:
            # Purger les jetons expirés et enregistrer le nouveau jeton valable 10 minutes
            self._ota_tokens = {k: exp for k, exp in self._ota_tokens.items() if exp > now}
            self._ota_tokens[token] = now + 600.0

        ota_url = f"http://{server_ip}:{self.http_port}/api/ota/firmware.bin?token={token}"
        cmd_payload = {
            "url": ota_url,
            "md5": meta["md5"],
            "size": int(meta["size_bytes"]),
        }

        with self._lock:
            self.towers[tower_uid]["ota_status"] = {
                "tower_uid": tower_uid,
                "state": "queued",
                "progress_pct": 0,
                "message": f"Ordre OTA envoyé ({server_ip}:{self.http_port})...",
                "_rx_ts": now,
            }

        self._publish_json(f"sem6000/towers/{tower_uid}/cmd/ota", cmd_payload, retain=False, qos=1)
        ev = self.store.add_audit_event(
            pillar="DECISION",
            category="TOWER_OTA_TRIGGERED",
            actor="admin",
            target_uid=tower_uid,
            summary_fr=(
                f"Mise à jour OTA déclenchée sur {fname} ({tower_uid}) depuis http://{server_ip}:{self.http_port} "
                f"({meta['size_bytes'] // 1024} Ko, MD5 {meta['md5'][:8]}…)."
            ),
            details={"tower_uid": tower_uid, "server_host": server_ip, "md5": meta["md5"], "size_bytes": meta["size_bytes"]},
        )
        self._publish_json("sem6000/events/governance", ev, retain=False)
        self._notify_sse("tower_ota")
        return {"tower_uid": tower_uid, "server_host": server_ip, "md5": meta["md5"], "size_bytes": meta["size_bytes"]}

    def validate_ota_token(self, token: str) -> Optional[Path]:
        if not token or not self.ota_staging_dir:
            return None
        now = time.time()
        with self._lock:
            self._ota_tokens = {k: exp for k, exp in self._ota_tokens.items() if exp > now}
            exp = self._ota_tokens.get(token)
        if not exp or exp <= now:
            return None
        bin_path = self.ota_staging_dir / "firmware.bin"
        return bin_path if bin_path.exists() else None

    # ------------------------------------------------------------------
    # Coffre-Fort d'État MQTT Retained, Jumeaux Domoticz & Restauration (BKL-014)
    # ------------------------------------------------------------------
    def _capture_domoticz_devices_snapshot(self) -> Dict[str, Any]:
        """Photographie en lecture seule (/dev/shm) les index Domoticz au moment du scellement d'un backup."""
        try:
            snap = self.build_network_snapshot()
            with self._lock:
                dom_db = self._domoticz_db_path
                if dom_db is None or not dom_db.exists():
                    dom_db = resolve_domoticz_db_path()
                    self._domoticz_db_path = dom_db
                    self.vault.update_domoticz_db_path(dom_db)
                mirrors_copy = copy.deepcopy(self.plug_energy_mirror)
                tol = int(self.observability_policy.get("domoticz_wh_tolerance", 15))
            recon = reconcile_domoticz_sqlite(
                domoticz_db_path=dom_db,
                plugs_snapshot=snap["plugs"],
                energy_mirrors=mirrors_copy,
                wh_tolerance=tol,
            )
            if not recon.get("available"):
                return {}
            out: Dict[str, Any] = {}
            for it in recon.get("items") or []:
                p_uid = str(it.get("plug_uid") or "")
                if p_uid:
                    out[p_uid] = {
                        "idx": it.get("idx"),
                        "domoticz_name": it.get("domoticz_name"),
                        "domoticz_wh": it.get("domoticz_wh"),
                        "tour_wh": it.get("tour_wh"),
                        "delta_wh": it.get("delta_wh"),
                        "last_update": it.get("last_update"),
                    }
            return out
        except Exception:
            return {}

    def _build_current_vault_bundle(
        self,
        *,
        reason: str,
        domoticz_twin: Optional[Dict[str, Any]] = None,
    ) -> Dict[str, Any]:
        with self._lock:
            pin_tag = compute_pin_fingerprint_tag(self._park_pin_int)
            policies = {
                "global": copy.deepcopy(self.policy),
                "observability": copy.deepcopy(self.observability_policy),
                "network": copy.deepcopy(self.network_policy),
            }
            towers_cfg: Dict[str, Any] = {}
            for t_uid, t_obj in self.towers.items():
                cc = t_obj.get("config_current") or {}
                entry: Dict[str, Any] = {
                    "tower_uid": t_uid,
                    "friendly_name": str(t_obj.get("friendly_name") or cc.get("friendly_name") or t_uid),
                }
                if cc.get("poll_period_sec") is not None:
                    entry["poll_period_sec"] = int(cc["poll_period_sec"])
                if cc.get("adv_silence_sec") is not None:
                    entry["adv_silence_sec"] = int(cc["adv_silence_sec"])
                if cc.get("operating_mode"):
                    entry["operating_mode"] = str(cc["operating_mode"])
                towers_cfg[t_uid] = entry

            reg_copy = copy.deepcopy(self.plug_registry)
            hw_copy = copy.deepcopy(self.plug_hw_desired)
            dec_copy = copy.deepcopy(self.decisions)
            mir_copy = copy.deepcopy(self.plug_energy_mirror)
            for p_uid, tel in self.plug_live_telemetry.items():
                if p_uid not in mir_copy and tel.get("energy_wh") is not None:
                    reg_p = reg_copy.get(p_uid) or {}
                    mir_copy[p_uid] = {
                        "plug_uid": p_uid,
                        "mac": reg_p.get("mac", ""),
                        "perpetual_wh": int(tel["energy_wh"]),
                        "last_0400_wh": 0,
                        "last_h23_wh": 0,
                        "last_epoch": int(tel.get("_rx_ts") or time.time()),
                        "updated_by_tower": str(tel.get("tower_uid") or "live_telemetry"),
                    }

        return self.vault.build_backup_bundle(
            console_version=CONSOLE_VERSION,
            reason=reason,
            park_pin_tag=pin_tag,
            policies=policies,
            towers_config=towers_cfg,
            plug_registry=reg_copy,
            plug_hw_desired=hw_copy,
            decisions=dec_copy,
            energy_mirrors=mir_copy,
            domoticz_twin=domoticz_twin,
        )

    def _save_vault_latest_safe(self, reason: str) -> None:
        try:
            with self._lock:
                if self._broker_virgin_alert:
                    return
            bundle = self._build_current_vault_bundle(reason=reason)
            self.vault.save_latest(bundle)
        except Exception:
            pass

    def _check_empty_broker_guard_and_sync_vault(self, now: float) -> None:
        """
        1. Après 5 s de connexion MQTT (fin de livraison des messages Retained par Mosquitto),
           vérifie si le broker est anormalement vierge alors que latest.json contient un parc.
        2. Sinon, initialise latest.json si absent et exécute l'ombre portée Domoticz (hourly/daily/monthly).
        """
        trigger_virgin_audit: Optional[str] = None
        should_write_initial_latest = False

        with self._lock:
            if not self.mqtt_connected or self._mqtt_connected_since_ts <= 0.0:
                return
            if (now - self._mqtt_connected_since_ts) < 5.0:
                return

            has_live_park = bool(self.plug_registry or self.decisions)
            if has_live_park and self._broker_virgin_alert:
                self._broker_virgin_alert = False
                self._broker_virgin_note_fr = ""

            if not self._broker_virgin_checked:
                self._broker_virgin_checked = True
                if not has_live_park:
                    latest_b = self.vault.load_latest_backup()
                    if latest_b:
                        s = latest_b.get("summary") or {}
                        b_man = int(s.get("managed_plugs_count") or 0)
                        b_reg = int(s.get("registry_plugs_count") or 0)
                        if b_man > 0 or b_reg > 0:
                            self._broker_virgin_alert = True
                            self._broker_virgin_note_fr = (
                                f"Broker Mosquitto vierge détecté au démarrage (0 prise Retained reçue), alors que le coffre-fort "
                                f"latest.json du {latest_b.get('created_at', '?')} contient {b_reg} prise(s) dont {b_man} gérée(s). "
                                f"Les assigned_pool des Tours sont gelés : restaurez en 1 clic depuis l'onglet Santé & Sondes."
                            )
                            trigger_virgin_audit = self._broker_virgin_note_fr

            if not self._broker_virgin_alert and has_live_park and not self._initial_latest_written:
                self._initial_latest_written = True
                if self.vault.load_latest_backup() is None:
                    should_write_initial_latest = True

            virgin_now = self._broker_virgin_alert

        if trigger_virgin_audit:
            self.store.add_audit_event(
                pillar="OBSERVED",
                category="BROKER_VIRGIN_GUARD_ARMED",
                actor="vault",
                summary_fr=trigger_virgin_audit,
            )
            self._notify_sse("vault_alert")
            return

        if virgin_now:
            return

        if should_write_initial_latest:
            dom_snap = self._capture_domoticz_devices_snapshot()
            bundle = self._build_current_vault_bundle(
                reason="initial_hydration",
                domoticz_twin={"mode": "initial_hydration", "domoticz_devices": dom_snap},
            )
            self.vault.save_latest(bundle)
            self._notify_sse("vault_updated")

        created_twins = self.vault.sync_periodic_twins(
            now_ts=now,
            bundle_builder_fn=self._build_current_vault_bundle,
            domoticz_devices_snapshot_fn=self._capture_domoticz_devices_snapshot,
            broker_virgin_alert=virgin_now,
        )
        if created_twins:
            for tw in created_twins:
                tier = tw.get("tier", "")
                should_log = tier in ("daily", "monthly")
                if tier == "hourly" and not self._first_hourly_twin_logged:
                    self._first_hourly_twin_logged = True
                    should_log = True
                if should_log:
                    db_part = f" (jumeau de {tw['domoticz_db_file']})" if tw.get("domoticz_db_file") else ""
                    self.store.add_audit_event(
                        pillar="OBSERVED",
                        category="VAULT_TWIN_SEALED",
                        actor="vault",
                        target_uid=str(tw.get("archive_id") or ""),
                        summary_fr=f"Sauvegarde jumelle '{tw['archive_id']}' scellée en ZONE_GRISE{db_part}.",
                        details=tw,
                    )
            self._notify_sse("vault_updated")

    def create_manual_vault_backup(self, note_fr: str = "") -> Dict[str, Any]:
        with self._lock:
            if self._broker_virgin_alert:
                raise ValueError(
                    "Impossible d'écraser latest.json pendant une alerte Broker Vierge : restaurez ou acquittez d'abord l'alerte."
                )
        dom_snap = self._capture_domoticz_devices_snapshot()
        reason = f"manual:{note_fr.strip()[:80]}" if note_fr.strip() else "manual_admin_snapshot"
        bundle = self._build_current_vault_bundle(
            reason=reason,
            domoticz_twin={"mode": "manual_snapshot", "domoticz_devices": dom_snap},
        )
        saved_p = self.vault.save_latest(bundle, allow_empty_overwrite=False)
        if saved_p is None:
            raise ValueError("Refus d'écraser latest.json avec un parc vide (0 prise enregistrée).")
        s = bundle.get("summary") or {}
        ev = self.store.add_audit_event(
            pillar="DECISION",
            category="VAULT_MANUAL_SNAPSHOT",
            actor="admin",
            target_uid="latest.json",
            summary_fr=(
                f"Coffre-fort sauvegardé manuellement dans latest.json "
                f"({s.get('managed_plugs_count', 0)} prise(s) gérée(s), SHA-256 {bundle['payload_sha256'][:10]}…)."
            ),
            details={"archive_id": "latest.json", "summary": s, "sha256": bundle["payload_sha256"]},
        )
        if self.mqtt_connected:
            self._publish_json("sem6000/events/governance", ev, retain=False)
        self._notify_sse("vault_updated")
        return {
            "archive_id": "latest.json",
            "path": str(saved_p),
            "created_at": bundle["created_at"],
            "summary": s,
            "payload_sha256": bundle["payload_sha256"],
        }

    def list_vault_archives(self) -> Dict[str, Any]:
        status = self.vault.get_status_summary()
        with self._lock:
            status["broker_virgin_alert"] = bool(self._broker_virgin_alert)
            status["broker_virgin_note_fr"] = str(self._broker_virgin_note_fr)
        return {
            "status": status,
            "archives": self.vault.list_archives(),
        }

    def get_vault_archive_bundle(self, archive_id: str = "latest.json") -> Dict[str, Any]:
        return self.vault.load_archive_by_id(archive_id)

    def dismiss_broker_virgin_alert(self) -> Dict[str, Any]:
        """Permet à l'administrateur d'acquitter volontairement un départ à neuf sur broker vide."""
        with self._lock:
            self._broker_virgin_alert = False
            self._broker_virgin_note_fr = ""
        ev = self.store.add_audit_event(
            pillar="DECISION",
            category="BROKER_VIRGIN_GUARD_DISMISSED",
            actor="admin",
            summary_fr="Alerte Broker Vierge acquittée manuellement par l'administrateur (démarrage sur parc vierge autorisé).",
        )
        if self.mqtt_connected:
            self._publish_json("sem6000/events/governance", ev, retain=False)
        self.run_diagnostics_check(record_snapshot=False)
        self._notify_sse("vault_updated")
        return {"dismissed": True}

    def _resolve_restore_source_bundle(
        self,
        *,
        archive_id: str = "",
        uploaded_bundle: Optional[Dict[str, Any]] = None,
    ) -> Tuple[str, Dict[str, Any]]:
        if uploaded_bundle is not None:
            return ("fichier_importe.json", verify_and_normalize_backup(uploaded_bundle))
        arc = str(archive_id or "latest.json").strip()
        return (arc, self.vault.load_archive_by_id(arc))

    def preview_vault_restore(
        self,
        *,
        archive_id: str = "",
        uploaded_bundle: Optional[Dict[str, Any]] = None,
    ) -> Dict[str, Any]:
        source_label, bundle = self._resolve_restore_source_bundle(
            archive_id=archive_id,
            uploaded_bundle=uploaded_bundle,
        )
        snap = self.build_network_snapshot()
        with self._lock:
            pin_tag = compute_pin_fingerprint_tag(self._park_pin_int)
            mirrors_copy = copy.deepcopy(self.plug_energy_mirror)
            reg_copy = copy.deepcopy(self.plug_registry)
            tol = int(self.observability_policy.get("domoticz_wh_tolerance", 15))
            dom_db = self._domoticz_db_path
            if dom_db is None or not dom_db.exists():
                dom_db = resolve_domoticz_db_path()
                self._domoticz_db_path = dom_db

        # Bâtir la liste synthétique de toutes les prises (live + archive) pour interroger domoticz.db sur les 10 prises
        b_reg = (bundle.get("governance") or {}).get("plug_registry") or {}
        b_dec = (bundle.get("governance") or {}).get("decisions") or {}
        plugs_for_recon = list(snap["plugs"])
        known_uids = {p["plug_uid"] for p in plugs_for_recon}
        for p_uid, r_obj in b_reg.items():
            if p_uid not in known_uids and isinstance(r_obj, dict):
                d_obj = b_dec.get(p_uid) or {}
                plugs_for_recon.append(
                    {
                        "plug_uid": p_uid,
                        "mac": r_obj.get("mac", ""),
                        "friendly_name": r_obj.get("friendly_name", p_uid),
                        "admin_state": d_obj.get("admin_state") or r_obj.get("admin_state", "MANAGED"),
                        "assigned_tower_uid": d_obj.get("assigned_tower_uid", ""),
                    }
                )

        dom_recon = reconcile_domoticz_sqlite(
            domoticz_db_path=dom_db,
            plugs_snapshot=plugs_for_recon,
            energy_mirrors=mirrors_copy,
            wh_tolerance=tol,
        )
        preview = build_restore_preview(
            backup_bundle=bundle,
            current_pin_tag=pin_tag,
            live_mirrors=mirrors_copy,
            live_registry=reg_copy,
            domoticz_recon=dom_recon,
            wh_tolerance=tol,
        )
        preview["source_label"] = source_label
        return preview

    def execute_vault_restore(
        self,
        *,
        mode: str,
        archive_id: str = "",
        uploaded_bundle: Optional[Dict[str, Any]] = None,
        force_ack: bool = False,
    ) -> Dict[str, Any]:
        clean_mode = str(mode or "").strip().upper()
        if clean_mode not in ("CONFIG_ONLY", "FULL_DISASTER"):
            raise ValueError("Mode de restauration invalide (attendu : CONFIG_ONLY ou FULL_DISASTER).")
        if not self.mqtt_connected:
            raise ValueError("Broker MQTT non connecté : impossible de publier la restauration sur Mosquitto.")

        source_label, bundle = self._resolve_restore_source_bundle(
            archive_id=archive_id,
            uploaded_bundle=uploaded_bundle,
        )
        preview = self.preview_vault_restore(
            archive_id=archive_id,
            uploaded_bundle=uploaded_bundle,
        )

        if clean_mode == "FULL_DISASTER":
            m2 = preview["mode2_full_disaster"]
            if m2.get("blocked"):
                raise ValueError(str(m2.get("block_reason_fr") or "Mode 2 bloqué par la protection anti-rebond Domoticz."))
            if m2.get("requires_force_ack") and not force_ack:
                raise ValueError(
                    "Confirmation explicite requise : domoticz.db sur disque possède encore des index supérieurs à cette archive. "
                    "Restaurez d'abord le fichier .db Domoticz jumeau (ou cochez la case de forçage Domoticz arrêté)."
                )

        gov = bundle.get("governance") or {}
        met = bundle.get("metrology") or {}
        policies_in = gov.get("policies") or {}
        towers_in: Dict[str, Any] = gov.get("towers_config") or {}
        reg_in: Dict[str, Any] = gov.get("plug_registry") or {}
        hw_in: Dict[str, Any] = gov.get("plug_hardware_config") or {}
        dec_in: Dict[str, Any] = gov.get("decisions") or {}
        mir_in: Dict[str, Any] = met.get("energy_mirrors") or {}

        # 1. Désarmer le bouclier Broker Vierge et restaurer l'état mémoire + politiques
        with self._lock:
            self._broker_virgin_alert = False
            self._broker_virgin_note_fr = ""

            if isinstance(policies_in.get("global"), dict):
                self.policy = self._merge_policy(policies_in["global"])
                self._policy_seen_on_broker = True
            if isinstance(policies_in.get("observability"), dict):
                self.observability_policy = self._merge_observability_policy(policies_in["observability"])
                self._obs_policy_seen_on_broker = True
            if isinstance(policies_in.get("network"), dict):
                self.network_policy = self._merge_network_policy(policies_in["network"])
                self._net_policy_seen_on_broker = True

            pol_glob_pub = copy.deepcopy(self.policy)
            pol_obs_pub = copy.deepcopy(self.observability_policy)
            pol_net_pub = copy.deepcopy(self.network_policy)

            for t_uid, t_cfg in towers_in.items():
                if not isinstance(t_cfg, dict):
                    continue
                slot = self._ensure_tower_slot(t_uid)
                if t_cfg.get("friendly_name"):
                    slot["friendly_name"] = str(t_cfg["friendly_name"])[:39]

            for p_uid, r_obj in reg_in.items():
                if not isinstance(r_obj, dict):
                    continue
                clean_r = copy.deepcopy(r_obj)
                clean_r["plug_uid"] = p_uid
                self.plug_registry[p_uid] = clean_r
                mac = normalize_mac(str(clean_r.get("mac") or ""))
                if mac:
                    self.plug_meta_seen.setdefault(
                        p_uid,
                        {
                            "plug_uid": p_uid,
                            "mac": mac,
                            "hw": str(clean_r.get("hw") or "?"),
                            "first_seen_ts": time.time(),
                            "last_seen_ts": 0.0,
                        },
                    )

            for p_uid, h_obj in hw_in.items():
                if isinstance(h_obj, dict):
                    self.plug_hw_desired[p_uid] = copy.deepcopy(h_obj)

            for p_uid, d_obj in dec_in.items():
                if isinstance(d_obj, dict):
                    clean_d = copy.deepcopy(d_obj)
                    clean_d["plug_uid"] = p_uid
                    self.decisions[p_uid] = clean_d

        # 2. Réhydratation Retained sur Mosquitto (Politiques, Registre, Hardware Desired, Décisions, Pools)
        self._publish_json("sem6000/policies/global", pol_glob_pub, retain=True)
        self._publish_json("sem6000/policies/observability", pol_obs_pub, retain=True)
        if pol_net_pub.get("broker_primary_host") or pol_net_pub.get("broker_secondary_host"):
            self._publish_json("sem6000/policies/network", pol_net_pub, retain=True)

        for t_uid, t_cfg in towers_in.items():
            if not isinstance(t_cfg, dict):
                continue
            t_cmd: Dict[str, Any] = {}
            if t_cfg.get("friendly_name"):
                t_cmd["friendly_name"] = str(t_cfg["friendly_name"])[:39]
            if t_cfg.get("poll_period_sec") is not None:
                p_sec = int(t_cfg["poll_period_sec"])
                if 5 <= p_sec <= 600:
                    t_cmd["poll_period_sec"] = p_sec
            if t_cfg.get("adv_silence_sec") is not None:
                a_sec = int(t_cfg["adv_silence_sec"])
                if 2 <= a_sec <= 120:
                    t_cmd["adv_silence_sec"] = a_sec
            if t_cmd:
                self._publish_json(f"sem6000/towers/{t_uid}/config", t_cmd, retain=False)

        for p_uid, r_obj in reg_in.items():
            if isinstance(r_obj, dict):
                self._publish_json(f"sem6000/plugs/{p_uid}/registry", r_obj, retain=True)

        for p_uid, h_obj in hw_in.items():
            if isinstance(h_obj, dict):
                self._publish_json(f"sem6000/plugs/{p_uid}/hardware_config", h_obj, retain=True)

        for p_uid, d_obj in dec_in.items():
            if isinstance(d_obj, dict):
                self._publish_json(f"sem6000/decisions/assignments/{p_uid}", d_obj, retain=True)

        self._republish_tower_assigned_pools()

        # 3. Compartiment Métrologique (UNIQUEMENT en Mode 2 FULL_DISASTER)
        restored_indexes_count = 0
        if clean_mode == "FULL_DISASTER":
            for p_uid, m_obj in mir_in.items():
                if not isinstance(m_obj, dict) or m_obj.get("perpetual_wh") is None:
                    continue
                val_wh = int(m_obj["perpetual_wh"])
                clean_m = copy.deepcopy(m_obj)
                clean_m["plug_uid"] = p_uid
                clean_m["perpetual_wh"] = val_wh
                with self._lock:
                    self.plug_energy_mirror[p_uid] = clean_m
                    if p_uid in self.plug_live_telemetry:
                        self.plug_live_telemetry[p_uid]["energy_wh"] = val_wh
                        self.plug_live_telemetry[p_uid]["energy_kwh"] = round(val_wh / 1000.0, 3)
                self._publish_json(f"sem6000/plugs/{p_uid}/energy_mirror", clean_m, retain=True, qos=1)
                self._publish_json(
                    f"sem6000/plugs/{p_uid}/cmd/set_index_wh",
                    {"perpetual_wh": val_wh},
                    retain=False,
                    qos=1,
                )
                restored_indexes_count += 1

        self._save_vault_latest_safe(f"restored_{clean_mode.lower()}:{source_label}")

        mode_fr = (
            "Mode 1 (Configuration & Affectations seules — index Wh préservés)"
            if clean_mode == "CONFIG_ONLY"
            else f"Mode 2 (Catastrophe Coordonnée — Config + {restored_indexes_count} compteur(s) Wh forcés)"
        )
        ev = self.store.add_audit_event(
            pillar="DECISION",
            category="VAULT_RESTORED",
            actor="admin",
            target_uid=source_label,
            summary_fr=(
                f"Restauration du coffre-fort '{source_label}' ({bundle.get('created_at', '?')}) exécutée en {mode_fr} : "
                f"{len(reg_in)} prise(s), {len(dec_in)} décision(s), {len(towers_in)} Tour(s)."
            ),
            details={
                "source": source_label,
                "mode": clean_mode,
                "archive_created_at": bundle.get("created_at"),
                "restored_plugs": len(reg_in),
                "restored_decisions": len(dec_in),
                "restored_indexes_count": restored_indexes_count,
            },
        )
        self._publish_json("sem6000/events/governance", ev, retain=False)
        self.run_diagnostics_check(record_snapshot=False, force_tower_refresh=True)
        self._notify_sse("vault_restored")

        return {
            "source": source_label,
            "mode": clean_mode,
            "restored_plugs": len(reg_in),
            "restored_decisions": len(dec_in),
            "restored_towers": len(towers_in),
            "restored_indexes_count": restored_indexes_count,
        }

    # ------------------------------------------------------------------
    # Diffusion Temps Réel Server-Sent Events (SSE)
    # ------------------------------------------------------------------
    def subscribe_sse(self) -> asyncio.Queue:
        q: asyncio.Queue = asyncio.Queue(maxsize=16)
        self._sse_subscribers.add(q)
        return q

    def unsubscribe_sse(self, q: asyncio.Queue) -> None:
        self._sse_subscribers.discard(q)

    def _notify_sse(self, event_type: str) -> None:
        if not self._loop or not self._sse_subscribers:
            return

        def _push() -> None:
            for q in list(self._sse_subscribers):
                if q.full():
                    try:
                        q.get_nowait()
                    except asyncio.QueueEmpty:
                        pass
                try:
                    q.put_nowait(event_type)
                except asyncio.QueueFull:
                    pass

        try:
            self._loop.call_soon_threadsafe(_push)
        except RuntimeError:
            pass
