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
import json
import os
import socket
import threading
import time
from pathlib import Path
from typing import Any, Dict, List, Optional, Set, Tuple

import paho.mqtt.client as mqtt

from scoring import SLEEP_MODES, compute_affinity_score
from storage import LocalHistoryStore, now_iso_local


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
    ) -> None:
        self.broker_hosts = [h.strip() for h in broker_hosts if h.strip()] or ["127.0.0.1"]
        self.broker_port = broker_port
        self.mqtt_user = mqtt_user
        self.mqtt_password = mqtt_password
        self.known_macs_file = known_macs_file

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
        self.plug_availability: Dict[str, str] = {}  # plug_uid -> "online" | "offline"
        self.plug_observed_relay: Dict[str, str] = {}  # plug_uid -> "ON" | "OFF"
        self.plug_sanitized_once: Set[str] = set()
        self._last_mains_voltage_pub_ts: float = 0.0
        self._mains_voltage_v: Optional[float] = None
        self.decisions: Dict[str, Dict[str, Any]] = {}  # plug_uid -> decision JSON
        self.recommendations: Dict[str, Dict[str, Any]] = {}  # rec_id -> recommendation JSON
        self.policy: Dict[str, Any] = copy.deepcopy(DEFAULT_GLOBAL_POLICY)
        self._policy_seen_on_broker: bool = False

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
        """Évalue périodiquement les recommandations et rafraîchit sem6000/observed/radio_matrix."""
        time.sleep(2.5)
        while not self._bg_stop.is_set():
            try:
                if self.mqtt_connected:
                    if not self._policy_seen_on_broker:
                        with self._lock:
                            self._policy_seen_on_broker = True
                            if not self.policy.get("updated_at"):
                                self.policy["updated_at"] = now_iso_local()
                            pol_copy = copy.deepcopy(self.policy)
                        self._publish_json("sem6000/policies/global", pol_copy, retain=True)

                    self._evaluate_recommendations_and_publish_matrix()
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
            client.subscribe(
                [
                    ("sem6000/towers/+/status", 1),
                    ("sem6000/towers/+/config/current", 1),
                    ("sem6000/towers/+/telemetry", 0),
                    ("sem6000/towers/+/passive_scan", 0),
                    ("sem6000/towers/+/assigned_pool", 1),
                    ("sem6000/towers/+/active_pool", 1),
                    ("sem6000/plugs/+/registry", 1),
                    ("sem6000/plugs/+/hardware_config", 1),
                    ("sem6000/plugs/+/hardware_config/current", 1),
                    ("sem6000/plugs/+/availability", 1),
                    ("sem6000/plugs/+/state/relay", 1),
                    ("sem6000/plugs/+/state/telemetry", 1),
                    ("sem6000/policies/global", 1),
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
                "observed_mode": "",
                "observed_ble_active": None,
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
            with self._lock:
                t = self._ensure_tower_slot(tower_uid)
                t["config_current"] = data
                if data.get("friendly_name"):
                    t["friendly_name"] = str(data["friendly_name"])
                t["last_seen_ts"] = now
            self._record_observed_tower_mode_if_changed(
                tower_uid,
                data.get("operating_mode"),
                data.get("ble_scan_active"),
                is_retained=is_retained,
            )
            self._notify_sse("tower_config")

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
            with self._lock:
                if not raw:
                    self.plug_hw_reported.pop(plug_uid, None)
                else:
                    rep = json.loads(raw)
                    self.plug_hw_reported[plug_uid] = rep
                    first_seen = plug_uid not in self.plug_sanitized_once
                    self.plug_sanitized_once.add(plug_uid)
                    san_action = bool(
                        rep.get("settings_modified")
                        or int(rep.get("schedulers_purged", 0)) > 0
                        or rep.get("random_was_disabled")
                        or rep.get("timer_was_stopped")
                    )
                    if not is_retained and (san_action or (first_seen and rep.get("sanitized_this_cycle"))):
                        fname = self.plug_registry.get(plug_uid, {}).get("friendly_name", plug_uid)
                        t_uid = str(rep.get("tower_uid", "tower"))
                        t_name = self.towers.get(t_uid, {}).get("friendly_name", t_uid)
                        led_s = "ON" if rep.get("led_ring_enabled") else "OFF"
                        hc_s = "ON" if rep.get("reduced_period_enabled") else "OFF"
                        pmax = rep.get("overload_pmax_w", 3680)
                        price = float(rep.get("standard_eur_per_kwh", 0.10))
                        purged = int(rep.get("schedulers_purged", 0))
                        rnd_txt = "coupé->OFF" if rep.get("random_was_disabled") else ("OFF" if rep.get("random_clean") else "?")
                        tmr_txt = "stoppé->OFF" if rep.get("timer_was_stopped") else ("OFF" if rep.get("timer_clean") else "?")
                        log_ev = (
                            t_uid,
                            f"Prise '{fname}' ({plug_uid}) contrôlée par {t_name} : "
                            f"LED={led_s}, Pmax={pmax}W, HC={hc_s}, tarif={price:.2f} €/kWh | "
                            f"Hygiène : Schedulers=0 (purgés={purged}), Random={rnd_txt}, Timer={tmr_txt}.",
                            rep,
                        )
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

        # Tri métier lisible : MANAGED d'abord, puis DISCOVERED (par meilleur score décroissant), puis IGNORED
        state_rank = {"MANAGED": 0, "DISCOVERED": 1, "IGNORED": 2}
        plugs_out.sort(
            key=lambda p: (
                state_rank.get(p["admin_state"], 1),
                -int(p["best_score"]),
                -max(
                    [
                        float(c["avg_rssi"])
                        for c in p["per_tower"].values()
                        if c.get("avg_rssi") is not None
                    ]
                    or [-120.0]
                ),
                p["friendly_name"],
            )
        )

        open_recs = sorted(
            [r for r in rec_copy.values() if r.get("status", "OPEN") == "OPEN"],
            key=lambda r: str(r.get("created_at", "")),
            reverse=True,
        )

        return {
            "generated_at": now_iso_local(),
            "mqtt": {
                "connected": self.mqtt_connected,
                "broker_host": self.active_broker_host,
                "broker_port": self.broker_port,
                "configured_hosts": self.broker_hosts,
            },
            "towers": towers_list,
            "plugs": plugs_out,
            "policy": policy,
            "recommendations": open_recs,
            "mains_voltage_v": mains_v,
        }

    # ------------------------------------------------------------------
    # Moteur d'Évaluation des Recommandations Explicables & Matrice MQTT
    # ------------------------------------------------------------------
    def _evaluate_recommendations_and_publish_matrix(self) -> None:
        snap = self.build_network_snapshot()
        policy = snap["policy"]
        radio_rules = policy.get("radio_rules", {})
        modes = policy.get("autonomy_modes", {})
        min_gain_db = float(radio_rules.get("handover_min_gain_db", 8.0))
        min_rssi = float(radio_rules.get("min_manageable_rssi_dbm", -90.0))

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

            # Cas A : La Tour porteuse est tombée (offline) et une autre Tour capte la prise >= -90 dBm
            if (
                curr_tower
                and curr_tower.get("status") == "offline"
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
                        f"Tour {curr_tower['friendly_name']} hors ligne : basculer {p['friendly_name']} "
                        f"vers {best_tower['friendly_name']} ({best_cell['avg_rssi']} dBm)."
                    ),
                    explanation_fr=(
                        f"La tour porteuse actuelle ({curr_tower['friendly_name']}) est signalée hors ligne (LWT), "
                        f"tandis que {best_tower['friendly_name']} reçoit {p['friendly_name']} à "
                        f"{best_cell['avg_rssi']} dBm (>= {min_rssi:.0f} dBm, score {best_cell['score']['total']}/100)."
                    ),
                    policy_key="tower_crash_failover",
                    policy_mode=str(modes.get("tower_crash_failover", "RECOMMEND_ONLY")),
                )

            # Cas A-bis : La Tour porteuse est hors ligne, aucune Tour active ne capte la prise >= -90 dBm,
            #             MAIS une Tour connectée est en Sommeil (Réserve auto-réveillable) !
            elif (
                curr_tower
                and curr_tower.get("status") == "offline"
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
        cmd: Dict[str, str] = {}
        audit_safe: Dict[str, Any] = {}
        if "wifi1_ssid" in payload and str(payload["wifi1_ssid"]).strip():
            cmd["wifi1_ssid"] = str(payload["wifi1_ssid"]).strip()[:32]
            audit_safe["wifi1_ssid"] = cmd["wifi1_ssid"]
            if "wifi1_pass" in payload and str(payload["wifi1_pass"]):
                cmd["wifi1_pass"] = str(payload["wifi1_pass"])[:64]
                audit_safe["wifi1_pass_updated"] = True
        if "wifi2_ssid" in payload:
            cmd["wifi2_ssid"] = str(payload["wifi2_ssid"]).strip()[:32]
            audit_safe["wifi2_ssid"] = cmd["wifi2_ssid"] or "(désactivé)"
            if "wifi2_pass" in payload:
                cmd["wifi2_pass"] = str(payload["wifi2_pass"])[:64]
                audit_safe["wifi2_pass_updated"] = bool(cmd["wifi2_pass"])

        if not cmd:
            raise ValueError("Aucun profil Wi-Fi fourni.")

        # SÉCURITÉ : strictement retain=False pour ne laisser aucun mot de passe sur Mosquitto !
        self._publish_json(f"sem6000/towers/{tower_uid}/cmd/wifi", cmd, retain=False)
        ev = self.store.add_audit_event(
            pillar="DECISION",
            category="TOWER_WIFI_UPDATED",
            actor="admin",
            target_uid=tower_uid,
            summary_fr=f"Profils Wi-Fi NVS mis à jour pour {tower_uid} (sans exposition de secret).",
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
            tower_uids = list(self.towers.keys())
            decisions_vals = list(self.decisions.values())
            reg_map = copy.deepcopy(self.plug_registry)

        pools: Dict[str, List[Dict[str, Any]]] = {t_uid: [] for t_uid in tower_uids}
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
            self._publish_json(f"sem6000/towers/{t_uid}/assigned_pool", {"plugs": items}, retain=True)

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
        self._notify_sse("policy_updated")
        return merged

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
