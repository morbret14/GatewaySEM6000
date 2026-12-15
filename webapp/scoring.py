"""
Moteur de calcul du Score d'Affinité Explicable (/100) entre une Tour et une Prise SEM6000.
Implémente la formule transparente documentée dans docs/web_console_architecture.md § 3 :
  - Une Tour hors ligne OU en mode Sommeil/Réserve (radio BLE éteinte) est inéligible (Score = 0).
  - Niveau RSSI moyen : 0 à 60 points (éliminatoire sous min_manageable_rssi_dbm, -90 dBm par défaut)
  - Stabilité & Présence : 0 à 20 points (âge de la dernière annonce + faible écart-type RSSI)
  - Marge de Capacité de la Tour : 0 à 20 points (disponibilité du pool)
"""

from __future__ import annotations

from typing import Any, Dict, Optional

SLEEP_MODES = {"Veille_Secours", "Sommeil_Reserve"}


def compute_affinity_score(
    *,
    tower_online: bool,
    tower_mode: str,
    tower_ble_active: bool = True,
    tower_managed_count: int,
    avg_rssi_dbm: Optional[float],
    age_s: Optional[int],
    std_db: Optional[float],
    policy: Dict[str, Any],
) -> Dict[str, Any]:
    radio_rules = policy.get("radio_rules", {})
    cap_rules = policy.get("capacity_rules", {})

    min_rssi = float(radio_rules.get("min_manageable_rssi_dbm", -90.0))
    good_rssi = float(radio_rules.get("good_rssi_dbm", -82.0))
    max_plugs = max(1, int(cap_rules.get("max_plugs_per_tower", 6)))

    if not tower_online:
        return {
            "eligible": False,
            "total": 0,
            "rssi_pts": 0,
            "stability_pts": 0,
            "capacity_pts": 0,
            "quality_tier": "offline",
            "reason_fr": "Tour hors ligne (LWT offline).",
        }

    if tower_mode in SLEEP_MODES or not tower_ble_active:
        return {
            "eligible": False,
            "total": 0,
            "rssi_pts": 0,
            "stability_pts": 0,
            "capacity_pts": 0,
            "quality_tier": "sleeping",
            "reason_fr": "Tour en sommeil (réserve auto-réveillable — scanner BLE éteint).",
        }

    if avg_rssi_dbm is None or age_s is None:
        return {
            "eligible": False,
            "total": 0,
            "rssi_pts": 0,
            "stability_pts": 0,
            "capacity_pts": 0,
            "quality_tier": "unseen",
            "reason_fr": "Prise non reçue par le scan passif de cette Tour.",
        }

    if age_s > 120:
        return {
            "eligible": False,
            "total": 0,
            "rssi_pts": 0,
            "stability_pts": 0,
            "capacity_pts": 0,
            "quality_tier": "stale",
            "reason_fr": f"Silence radio depuis {age_s} s (prise débranchée, occupée ou hors portée).",
        }

    if avg_rssi_dbm < min_rssi:
        return {
            "eligible": False,
            "total": 0,
            "rssi_pts": 0,
            "stability_pts": 0,
            "capacity_pts": 0,
            "quality_tier": "below_threshold",
            "reason_fr": (
                f"RSSI moyen ({avg_rssi_dbm:.1f} dBm) inférieur au plancher politique GATT ({min_rssi:.0f} dBm)."
            ),
        }

    # 1. Score RSSI (15 à 60 points entre min_rssi [-90] et -65 dBm)
    top_rssi = -65.0
    span = max(5.0, top_rssi - min_rssi)
    clamped = min(max(avg_rssi_dbm, min_rssi), top_rssi)
    rssi_pts = round(15.0 + 45.0 * ((clamped - min_rssi) / span))

    # 2. Score Stabilité & Fraîcheur (0 à 20 points)
    freshness_pts = 12 if age_s <= 8 else (8 if age_s <= 30 else 3)
    if std_db is None:
        variance_pts = 6
    elif std_db <= 1.8:
        variance_pts = 8
    elif std_db <= 3.5:
        variance_pts = 5
    else:
        variance_pts = 2
    stability_pts = min(20, freshness_pts + variance_pts)

    # 3. Score Capacité de la Tour (0 à 20 points)
    free_ratio = max(0.0, float(max_plugs - tower_managed_count) / float(max_plugs))
    capacity_pts = round(20.0 * free_ratio)
    mode_note = f"Charge pool {tower_managed_count}/{max_plugs}"

    total = int(rssi_pts + stability_pts + capacity_pts)
    tier = "excellent" if avg_rssi_dbm >= good_rssi else "acceptable"

    std_txt = f", σ={std_db:.1f} dB" if std_db is not None else ""
    reason_fr = (
        f"Score {total}/100 — RSSI {avg_rssi_dbm:.1f} dBm ({rssi_pts}/60 pts){std_txt}, "
        f"âge {age_s}s ({stability_pts}/20 pts), {mode_note} ({capacity_pts}/20 pts)."
    )

    return {
        "eligible": True,
        "total": total,
        "rssi_pts": int(rssi_pts),
        "stability_pts": int(stability_pts),
        "capacity_pts": int(capacity_pts),
        "quality_tier": tier,
        "reason_fr": reason_fr,
    }
