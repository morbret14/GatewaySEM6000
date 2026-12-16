/* GatewaySEM6000 — Console Web Temps Réel (ES6 natif, zéro dépendance externe) */
"use strict";

let appState = {
  mqtt: { connected: false, broker_host: "", broker_port: 1883 },
  towers: [],
  plugs: [],
  policy: null,
  recommendations: [],
};

let currentPlugFilter = "ALL";
let currentEditingPlugUid = null;
let policyFormDirty = false;
let towersGridPointerDown = false;
let deferredTowersRender = false;
const pendingTowerCommands = new Map(); // tower_uid -> { checkFn, label, expiresAt }

function setPendingTowerCommand(towerUid, label, checkFn, ttlMs = 7000) {
  pendingTowerCommands.set(towerUid, {
    label,
    checkFn,
    expiresAt: Date.now() + ttlMs,
  });
  const timer = setTimeout(() => {
    const cur = pendingTowerCommands.get(towerUid);
    if (cur && Date.now() >= cur.expiresAt) {
      pendingTowerCommands.delete(towerUid);
      renderTowers();
    }
  }, ttlMs + 80);
  return timer;
}

function getActivePendingTowerCommand(tower) {
  const pend = pendingTowerCommands.get(tower.tower_uid);
  if (!pend) return null;
  if (Date.now() >= pend.expiresAt || pend.checkFn(tower)) {
    pendingTowerCommands.delete(tower.tower_uid);
    return null;
  }
  return pend;
}

function esc(val) {
  return String(val ?? "")
    .replace(/&/g, "&amp;")
    .replace(/</g, "&lt;")
    .replace(/>/g, "&gt;")
    .replace(/"/g, "&quot;");
}

function showToast(msg, isError = false) {
  const box = document.getElementById("toastContainer");
  const el = document.createElement("div");
  el.className = "toast" + (isError ? " error" : "");
  el.textContent = msg;
  box.appendChild(el);
  setTimeout(() => el.remove(), 4200);
}

async function apiPost(url, payload = {}) {
  const resp = await fetch(url, {
    method: "POST",
    headers: { "Content-Type": "application/json" },
    body: JSON.stringify(payload),
  });
  const data = await resp.json().catch(() => ({}));
  if (!resp.ok) {
    throw new Error(data.detail || `Erreur HTTP ${resp.status}`);
  }
  return data;
}

function formatDuration(sec) {
  const s = Number(sec || 0);
  if (s < 60) return `${s}s`;
  if (s < 3600) return `${Math.floor(s / 60)}m ${s % 60}s`;
  const h = Math.floor(s / 3600);
  const m = Math.floor((s % 3600) / 60);
  if (h < 48) return `${h}h ${m}m`;
  return `${Math.floor(h / 24)}j ${h % 24}h`;
}

function towerNameByUid(uid) {
  if (!uid) return "Aucune";
  const t = appState.towers.find((x) => x.tower_uid === uid);
  return t ? t.friendly_name : uid;
}

function towerModeInfo(tower) {
  const mode =
    tower.config_current?.operating_mode ||
    tower.telemetry?.mode ||
    "Nominal";
  if (tower.status !== "online") {
    return { label: "⚫ Hors ligne", cls: "", isSleeping: false };
  }
  if (mode === "Veille_Secours" || mode === "Sommeil_Reserve" || tower.is_sleeping) {
    return { label: "🌙 Sommeil (Réserve)", cls: "sleeping", isSleeping: true };
  }
  if (mode === "Pause_BLE_15m") {
    const rem = tower.telemetry?.pause_rem_s;
    return {
      label: rem ? `🟢 En service · Pause GATT (${rem}s)` : "🟢 En service · Pause GATT",
      cls: "pause",
      isSleeping: false,
    };
  }
  return { label: "🟢 En service · Nominal", cls: "nominal", isSleeping: false };
}

/* ---------------- RENDU BANDEAU & KPIs ---------------- */
function renderHeaderAndKpis() {
  const mqttBadge = document.getElementById("mqttBadge");
  if (appState.mqtt?.connected) {
    mqttBadge.className = "conn-badge online";
    mqttBadge.textContent = `🟢 MQTT : ${appState.mqtt.broker_host}:${appState.mqtt.broker_port}`;
  } else {
    mqttBadge.className = "conn-badge offline";
    mqttBadge.textContent = `🔴 MQTT déconnecté (${appState.mqtt?.broker_host || "?"})`;
  }

  const totalT = appState.towers.length;
  const onlineT = appState.towers.filter((t) => t.status === "online").length;
  document.getElementById("kpiTowers").textContent = `${onlineT} / ${totalT}`;
  document.getElementById("kpiTowersSub").textContent =
    totalT === 0
      ? "En attente d'annonces sur sem6000/towers/..."
      : `${onlineT} en ligne · ${totalT - onlineT} hors ligne`;

  const managedP = appState.plugs.filter((p) => p.admin_state === "MANAGED").length;
  const discP = appState.plugs.filter((p) => p.admin_state === "DISCOVERED").length;
  const ignP = appState.plugs.filter((p) => p.admin_state === "IGNORED").length;
  const mainsStr =
    appState.mains_voltage_v !== null && appState.mains_voltage_v !== undefined
      ? ` · ⚡ Secteur ${Number(appState.mains_voltage_v).toFixed(1)} V`
      : "";
  document.getElementById("kpiPlugs").textContent = `${appState.plugs.length}`;
  document.getElementById("kpiPlugsSub").textContent = `${managedP} gérée(s) · ${discP} découverte(s) · ${ignP} hors périmètre${mainsStr}`;

  const recCount = appState.recommendations.length;
  document.getElementById("kpiRecs").textContent = `${recCount}`;
  document.getElementById("kpiRecsSub").textContent =
    recCount > 0 ? `${recCount} décision(s) suggérée(s)` : "Réseau conforme aux politiques";

  const recBadge = document.getElementById("recTabCount");
  if (recCount > 0) {
    recBadge.textContent = String(recCount);
    recBadge.classList.remove("hidden");
  } else {
    recBadge.classList.add("hidden");
  }

  if (appState.policy) {
    const minR = appState.policy.radio_rules?.min_manageable_rssi_dbm ?? -90;
    const gain = appState.policy.radio_rules?.handover_min_gain_db ?? 8;
    const maxP = appState.policy.capacity_rules?.max_plugs_per_tower ?? 6;
    document.getElementById("kpiPolicy").textContent = `${minR} dBm`;
    document.getElementById("kpiPolicySub").textContent = `Hystérésis +${gain} dB · Max ${maxP} prises/Tour`;
  }
}

/* ---------------- ONGLET 1 : MATRICE SONAR ---------------- */
function renderMatrix() {
  const thead = document.getElementById("matrixHead");
  const tbody = document.getElementById("matrixBody");
  const towers = appState.towers;

  let hdrHtml = `<tr>
    <th>Prise (Nom / MAC)</th>
    <th>Gén.</th>
    <th>Périmètre</th>`;

  for (const t of towers) {
    const mInfo = towerModeInfo(t);
    const dot = t.status === "online" ? "🟢" : "⚫";
    hdrHtml += `<th class="tower-col-hdr">
      <div>${dot} ${esc(t.friendly_name)}</div>
      <span class="tower-hdr-mode ${mInfo.cls}">${esc(mInfo.label)}</span>
    </th>`;
  }

  hdrHtml += `<th>Tour Porteuse &amp; Actions</th></tr>`;
  thead.innerHTML = hdrHtml;

  const filtered = appState.plugs.filter((p) =>
    currentPlugFilter === "ALL" ? true : p.admin_state === currentPlugFilter
  );

  if (filtered.length === 0) {
    tbody.innerHTML = `<tr><td colspan="${4 + towers.length}" class="muted" style="text-align:center;padding:26px;">
      Aucune prise SEM6000 dans ce filtre pour le moment.
    </td></tr>`;
    return;
  }

  const stateLabels = {
    MANAGED: "🟢 Gérée",
    DISCOVERED: "🔵 Découverte",
    IGNORED: "⚪ Hors périmètre",
  };

  let rowsHtml = "";
  for (const p of filtered) {
    const hwCls = p.hw === "3.0" ? "hw-pill hw3" : "hw-pill";
    const repLed = p.hardware_reported?.led_ring_enabled;
    const desLed = p.hardware_config?.led_ring_enabled;
    const ledIcon =
      repLed !== undefined
        ? repLed
          ? "💡 LED ON"
          : "🌑 LED OFF"
        : desLed === false
        ? "🌑 LED off (consigne)"
        : "";
    rowsHtml += `<tr>
      <td class="plug-title-cell">
        <strong data-open-plug="${esc(p.plug_uid)}">${esc(p.friendly_name)}</strong>
        ${p.pinned_tower_uid ? '<span title="Épinglée sur sa Tour">📌</span>' : ""}
        <div class="mono muted">${esc(p.mac)} ${ledIcon ? "· " + ledIcon : ""}</div>
      </td>
      <td><span class="${hwCls}">HW ${esc(p.hw)}</span></td>
      <td><span class="state-pill ${esc(p.admin_state)}">${stateLabels[p.admin_state] || esc(p.admin_state)}</span></td>`;

    for (const t of towers) {
      const mInfo = towerModeInfo(t);
      const cell = p.per_tower?.[t.tower_uid];
      const isAssignedHere = p.admin_state === "MANAGED" && p.assigned_tower_uid === t.tower_uid;
      const isBest = p.best_tower_uid === t.tower_uid && cell?.score?.eligible;

      if (t.status !== "online") {
        rowsHtml += `<td class="rssi-cell" data-open-plug="${esc(p.plug_uid)}">
          <div class="rssi-box offline">—<span class="rssi-sub">Tour hors ligne</span></div>
        </td>`;
      } else if (mInfo.isSleeping) {
        rowsHtml += `<td class="rssi-cell" data-open-plug="${esc(p.plug_uid)}" title="Tour en sommeil (réserve dormante auto-réveillable — radio BLE coupée)">
          <div class="rssi-box sleeping"><span class="rssi-val">🌙 Sommeil</span><span class="rssi-sub">BLE éteint · Réserve</span></div>
        </td>`;
      } else if (!cell || !cell.seen || cell.avg_rssi === null) {
        rowsHtml += `<td class="rssi-cell" data-open-plug="${esc(p.plug_uid)}">
          <div class="rssi-box unseen">Non reçue</div>
        </td>`;
      } else {
        const tier = cell.score?.quality_tier || "unseen";
        const star = isBest ? " ★" : "";
        const subText = cell.score?.eligible
          ? `Score ${cell.score.total}/100 · âge ${cell.age_s}s`
          : cell.age_s > 120
          ? `Silence ${formatDuration(cell.age_s)}`
          : `Hors seuil GATT (< ${appState.policy?.radio_rules?.min_manageable_rssi_dbm ?? -90})`;

        rowsHtml += `<td class="rssi-cell" data-open-plug="${esc(p.plug_uid)}" title="${esc(cell.score?.reason_fr || "")}">
          <div class="rssi-box ${tier} ${isAssignedHere ? "is-assigned" : ""}">
            <span class="rssi-val">${cell.avg_rssi.toFixed(1)} dBm${star}</span>
            <span class="rssi-sub">${esc(subText)}</span>
          </div>
        </td>`;
      }
    }

    let actionCol = "";
    if (p.admin_state === "MANAGED") {
      const tLabel = towerNameByUid(p.assigned_tower_uid);
      const tel = p.live_telemetry || {};
      const hasTel = tel.energy_kwh !== undefined || tel.power_w !== undefined;
      const relayOn = Boolean(tel.relay_on);
      const liveLine = hasTel
        ? `<div class="mono" style="font-size:0.78rem;margin-top:3px;color:#cbd5e1;">
            ⚡ <strong>${Number(tel.power_w || 0).toFixed(1)} W</strong> · ${Number(tel.energy_kwh || 0).toFixed(3)} kWh · ${tel.voltage_v || "—"} V
           </div>`
        : `<div class="muted" style="font-size:0.76rem;margin-top:3px;">⏳ 1er relevé GATT &amp; purge en cours…</div>`;
      const relayBtn = hasTel
        ? `<button class="btn ${relayOn ? "btn-success" : "btn-secondary"} btn-sm" data-toggle-relay="${esc(p.plug_uid)}" data-next-on="${relayOn ? "0" : "1"}">
             ${relayOn ? "🟢 Relais ON" : "⚪ Relais OFF"}
           </button>`
        : "";
      actionCol = `<div><strong>🗼 ${esc(tLabel)}</strong></div>
        ${liveLine}
        <div style="margin-top:6px;display:flex;gap:5px;flex-wrap:wrap;">
          ${relayBtn}
          <button class="btn btn-secondary btn-sm" data-open-plug="${esc(p.plug_uid)}">⚙️ Fiche / Transférer</button>
        </div>`;
    } else if (p.admin_state === "IGNORED") {
      actionCol = `<div class="muted" style="margin-bottom:5px;">Exclue volontairement</div>
        <button class="btn btn-secondary btn-sm" data-open-plug="${esc(p.plug_uid)}">Réintégrer / Éditer</button>`;
    } else {
      const recTower = p.best_tower_uid
        ? `Suggérée : ${towerNameByUid(p.best_tower_uid)} (${p.best_score}/100)`
        : "Hors portée fiable (< -90 dBm)";
      actionCol = `<div class="muted" style="font-size:0.78rem;margin-bottom:5px;">${esc(recTower)}</div>
        <div style="display:flex;gap:5px;flex-wrap:wrap;">
          <button class="btn btn-primary btn-sm" data-open-plug="${esc(p.plug_uid)}">➕ Intégrer / Configurer</button>
          <button class="btn btn-secondary btn-sm" data-ignore-plug="${esc(p.plug_uid)}">🚫 Ignorer</button>
        </div>`;
    }

    rowsHtml += `<td>${actionCol}</td></tr>`;
  }

  tbody.innerHTML = rowsHtml;
}

/* ---------------- ONGLET 2 : FLOTTE DES TOURS ---------------- */
function isEditingInsideTowersGrid() {
  const grid = document.getElementById("towersGrid");
  if (!grid) return false;
  if (grid.contains(document.activeElement) && ["INPUT", "SELECT"].includes(document.activeElement.tagName)) {
    return true;
  }
  if (grid.querySelector("details.wifi-drawer[open]")) {
    return true;
  }
  return false;
}

function buildTowerTelemetryHtml(t) {
  const cfg = t.config_current || {};
  const tel = t.telemetry || {};
  const heapKb = tel.free_heap_b ? (tel.free_heap_b / 1024).toFixed(1) + " Ko" : "—";
  const wifiSsid = tel.wifi_ssid || cfg.active_wifi_ssid || "—";
  const wifiRssi = tel.wifi_rssi !== undefined ? `${tel.wifi_rssi} dBm` : "—";
  const wifi2 = cfg.wifi_secondary_configured ? "✅ Configuré en NVS" : "Non configuré";
  const uptime = tel.uptime_s ? formatDuration(tel.uptime_s) : "—";
  const mInfo = towerModeInfo(t);
  const frames = mInfo.isSleeping
    ? "🌙 Radio BLE éteinte (0 % scan)"
    : tel.ble_frames !== undefined
    ? `${tel.sem_frames || 0} SEM / ${tel.ble_frames} BLE`
    : "—";

  return `
    <div class="kv-item"><span>Adresse IP &amp; Broker</span><strong>${esc(cfg.ip || "—")} &rarr; ${esc(cfg.broker || "—")}</strong></div>
    <div class="kv-item"><span>Wi-Fi Actif &amp; Signal</span><strong>${esc(wifiSsid)} (${esc(wifiRssi)})</strong></div>
    <div class="kv-item"><span>Wi-Fi Secondaire (Secours)</span><strong>${wifi2}</strong></div>
    <div class="kv-item"><span>Mémoire SRAM Libre &amp; Uptime</span><strong>${heapKb} · ${uptime}</strong></div>
    <div class="kv-item"><span>État Radio Bluetooth (BLE)</span><strong>${frames}</strong></div>
    <div class="kv-item"><span>Pool Géré / Prises Vues</span><strong>${t.assigned_count || 0} gérée(s) · ${mInfo.isSleeping ? "—" : (t.unassigned_count || 0) + " hors pool"}</strong></div>
  `;
}

function renderTowers() {
  const grid = document.getElementById("towersGrid");
  if (!grid) return;

  // Anti-perte de clic : ne jamais remplacer innerHTML pendant qu'un bouton souris est maintenu enfoncé
  if (towersGridPointerDown) {
    deferredTowersRender = true;
    return;
  }

  if (appState.towers.length === 0) {
    grid.innerHTML = `<div class="card"><p class="muted">Aucune Tour détectée sur <code>sem6000/towers/+</code>.</p></div>`;
    return;
  }

  // Si l'utilisateur édite un champ ou a ouvert le tiroir Wi-Fi, mettre à jour en place télémétrie + badge de mode
  if (isEditingInsideTowersGrid()) {
    for (const t of appState.towers) {
      const liveBox = grid.querySelector(`[data-live-tower="${CSS.escape(t.tower_uid)}"]`);
      if (liveBox) liveBox.innerHTML = buildTowerTelemetryHtml(t);
      const badgeEl = grid.querySelector(`[data-mode-badge="${CSS.escape(t.tower_uid)}"]`);
      if (badgeEl) {
        const mInfo = towerModeInfo(t);
        badgeEl.className = `tower-hdr-mode ${mInfo.cls}`;
        badgeEl.textContent = mInfo.label;
      }
    }
    return;
  }

  let html = "";
  for (const t of appState.towers) {
    const cfg = t.config_current || {};
    const mInfo = towerModeInfo(t);
    const pend = getActivePendingTowerCommand(t);
    const disAttr = pend ? "disabled" : "";
    const pollSec = cfg.poll_period_sec ?? 30;
    const silSec = cfg.adv_silence_sec ?? 8;

    html += `<div class="card">
      <div class="tower-card-hdr">
        <div>
          <h3>${t.status === "online" ? "🟢" : "🔴"} ${esc(t.friendly_name)}</h3>
          <div class="mono muted">UID immuable : ${esc(t.tower_uid)}</div>
        </div>
        <span class="tower-hdr-mode ${pend ? "pause" : mInfo.cls}" data-mode-badge="${esc(t.tower_uid)}">${
      pend ? "⏳ " + esc(pend.label) : esc(mInfo.label)
    }</span>
      </div>

      <div class="kv-grid" data-live-tower="${esc(t.tower_uid)}">
        ${buildTowerTelemetryHtml(t)}
      </div>

      <div class="op-group-box">
        <div class="op-group-title">État Global &amp; Cycle de Vie (Réserve Auto-Réveillable)</div>
        <div class="mode-btn-bar" style="margin-bottom:0;">
          ${
            pend
              ? `<button class="btn btn-secondary btn-sm" disabled>⏳ ${esc(pend.label)}</button>`
              : mInfo.isSleeping
              ? `<button class="btn btn-success btn-sm" data-tower-cmd="${esc(t.tower_uid)}" data-mode="Reveiller">☀️ Réveiller la Tour (Remettre en service)</button>`
              : `<button class="btn btn-warning btn-sm" data-tower-sleep="${esc(t.tower_uid)}">🌙 Mettre en sommeil (Réserve)</button>`
          }
          <button class="btn btn-danger btn-sm" data-tower-cmd="${esc(t.tower_uid)}" data-mode="Reboot" ${disAttr}>🔄 Redémarrer (Reboot)</button>
        </div>
      </div>

      <div class="op-group-box">
        <div class="op-group-title">Opérations Radio Bluetooth (BLE)</div>
        ${
          mInfo.isSleeping
            ? `<div class="muted" style="font-size:0.8rem;">🌙 Scanner BLE coupé tant que la Tour est en sommeil.</div>`
            : `<div class="mode-btn-bar" style="margin-bottom:0;">
                <button class="btn btn-secondary btn-sm" data-tower-cmd="${esc(t.tower_uid)}" data-mode="Nominal" ${disAttr}>▶️ Scan + GATT Nominal</button>
                <button class="btn btn-secondary btn-sm" data-tower-cmd="${esc(t.tower_uid)}" data-mode="Pause_BLE_15m" ${disAttr}>⏸️ Pause GATT 15m (Smartphone)</button>
                <button class="btn btn-secondary btn-sm" data-tower-cmd="${esc(t.tower_uid)}" data-mode="Scan_Passif" ${disAttr}>📡 Rafraîchir Scan</button>
              </div>`
        }
      </div>

      <form class="tower-cfg-form" data-tower-uid="${esc(t.tower_uid)}">
        <div class="tower-form-grid">
          <label>Nom affiché (friendly_name)
            <input type="text" name="friendly_name" value="${esc(t.friendly_name)}" maxlength="39" required />
          </label>
          <label>Période poll prises (s)
            <input type="number" name="poll_period_sec" value="${pollSec}" min="10" max="300" step="5" required />
          </label>
          <label>Seuil silence Adv (s)
            <input type="number" name="adv_silence_sec" value="${silSec}" min="3" max="60" step="1" required />
          </label>
        </div>
        <button type="submit" class="btn btn-primary btn-sm">💾 Appliquer en NVS via MQTT</button>
      </form>

      <details class="wifi-drawer">
        <summary>🔐 Configurer le Double Profil Wi-Fi NVS (envoi sécurisé non-retained)</summary>
        <form class="tower-wifi-form" data-tower-uid="${esc(t.tower_uid)}" style="margin-top:10px;">
          <div class="form-row-2">
            <label>SSID Wi-Fi Primaire
              <input type="text" name="wifi1_ssid" value="${esc(cfg.wifi_primary_ssid || "")}" placeholder="Laisser vide pour ne pas modifier" />
            </label>
            <label>Mot de passe Primaire
              <input type="password" name="wifi1_pass" placeholder="Nouveau mot de passe primaire" />
            </label>
          </div>
          <div class="form-row-2">
            <label>SSID Wi-Fi Secondaire (Secours)
              <input type="text" name="wifi2_ssid" placeholder="SSID Box de secours / Partage 4G" />
            </label>
            <label>Mot de passe Secondaire
              <input type="password" name="wifi2_pass" placeholder="Mot de passe secondaire" />
            </label>
          </div>
          <button type="submit" class="btn btn-warning btn-sm">🔐 Pousser en NVS (0 trace sur Broker)</button>
        </form>
      </details>
    </div>`;
  }

  grid.innerHTML = html;
}

/* ---------------- ONGLET 3 : RECOMMANDATIONS EXPLICABLES ---------------- */
function renderRecommendations() {
  const box = document.getElementById("recommendationsList");
  const recs = appState.recommendations;
  if (!recs || recs.length === 0) {
    box.innerHTML = `<div class="card">
      <h3>✅ Aucune recommandation en attente d'arbitrage</h3>
      <p class="muted">
        Toutes les prises gérées respectent actuellement les seuils radio et la politique d'autonomie configurée.
        Dès qu'une Tour offrira un meilleur signal durable (+${appState.policy?.radio_rules?.handover_min_gain_db ?? 8} dB) ou qu'une anomalie sera détectée, l'explication détaillée s'affichera ici.
      </p>
    </div>`;
    return;
  }

  let html = "";
  for (const r of recs) {
    html += `<div class="rec-card">
      <div class="muted" style="font-size:0.76rem;margin-bottom:4px;">
        ${esc(r.created_at)} · Catégorie : <code>${esc(r.category)}</code> · Règle : <code>${esc(r.policy_applied)}</code>
      </div>
      <h4>💡 ${esc(r.summary_fr)}</h4>
      <p style="margin:6px 0;font-size:0.9rem;">${esc(r.explanation_fr)}</p>
      <div class="mono muted" style="font-size:0.8rem;">
        Prise : ${esc(r.plug_name)} (${esc(r.mac)}) · Score actuel : ${r.score_current}/100 &rarr; Score cible : <strong>${r.score_recommended}/100</strong>
      </div>
      <div class="rec-actions">
        <button class="btn btn-success btn-sm" data-rec-approve="${esc(r.rec_id)}">✅ Approuver &amp; Exécuter</button>
        <button class="btn btn-secondary btn-sm" data-rec-pin="${esc(r.rec_id)}">📌 Refuser &amp; Épingler sur la Tour actuelle</button>
        <button class="btn btn-secondary btn-sm" data-rec-dismiss="${esc(r.rec_id)}">✖ Ignorer</button>
      </div>
    </div>`;
  }
  box.innerHTML = html;
}

/* ---------------- ONGLET 4 : POLITIQUES & AUDIT ---------------- */
function populatePolicyFormIfClean() {
  if (policyFormDirty || !appState.policy) return;
  const p = appState.policy;
  document.getElementById("polMinRssi").value = p.radio_rules?.min_manageable_rssi_dbm ?? -90;
  document.getElementById("polGoodRssi").value = p.radio_rules?.good_rssi_dbm ?? -82;
  document.getElementById("polGainDb").value = p.radio_rules?.handover_min_gain_db ?? 8;
  document.getElementById("polWindowMin").value = p.radio_rules?.handover_observation_window_min ?? 20;
  document.getElementById("polMaxPlugs").value = p.capacity_rules?.max_plugs_per_tower ?? 6;
  document.getElementById("polFailoverSec").value = p.lifecycle_rules?.tower_offline_failover_sec ?? 180;
  document.getElementById("polAbandonDays").value = p.lifecycle_rules?.plug_abandon_recommend_days ?? 14;

  const m = p.autonomy_modes || {};
  document.getElementById("modeAdoption").value = m.new_plug_adoption || "MANUAL_ONLY";
  document.getElementById("modeBetterRssi").value = m.better_rssi_transfer || "RECOMMEND_ONLY";
  document.getElementById("modeRebalance").value = m.load_rebalancing || "RECOMMEND_ONLY";
  document.getElementById("modeFailover").value = m.tower_crash_failover || "RECOMMEND_ONLY";
  document.getElementById("modeFailback").value = m.tower_recovery_failback || "RECOMMEND_ONLY";
  document.getElementById("modeAbandon").value = m.inactive_plug_abandon || "RECOMMEND_ONLY";
}

async function loadAuditEvents() {
  const pillar = document.getElementById("auditPillarFilter").value;
  const url = pillar ? `/api/audit?limit=100&pillar=${encodeURIComponent(pillar)}` : "/api/audit?limit=100";
  try {
    const resp = await fetch(url);
    const data = await resp.json();
    const list = document.getElementById("auditList");
    const events = data.events || [];
    if (events.length === 0) {
      list.innerHTML = `<div class="muted">Aucun événement enregistré pour ce filtre.</div>`;
      return;
    }
    list.innerHTML = events
      .map(
        (ev) => `<div class="audit-item">
        <div class="audit-meta">
          <span><span class="pillar-tag ${esc(ev.pillar)}">${esc(ev.pillar)}</span> · <code>${esc(ev.category)}</code> · par <strong>${esc(ev.actor)}</strong></span>
          <span>${esc(ev.ts_iso)}</span>
        </div>
        <div>${esc(ev.summary_fr)}</div>
      </div>`
      )
      .join("");
  } catch (err) {
    console.error(err);
  }
}

/* ---------------- MODAL FICHE PRISE & COURBE SVG RSSI ---------------- */
function drawRssiChartSvg(seriesByTower) {
  const svg = document.getElementById("modalRssiSvg");
  const W = 560, H = 150, padL = 36, padR = 12, padT = 12, padB = 22;
  const minY = -105, maxY = -55;
  const threshold = appState.policy?.radio_rules?.min_manageable_rssi_dbm ?? -90;

  const yOf = (dbm) => {
    const clamped = Math.max(minY, Math.min(maxY, dbm));
    return padT + ((maxY - clamped) / (maxY - minY)) * (H - padT - padB);
  };

  const allPts = [];
  for (const pts of Object.values(seriesByTower || {})) {
    for (const pt of pts) allPts.push(pt.ts);
  }

  let out = `<rect x="0" y="0" width="${W}" height="${H}" fill="#0b1120" />`;
  for (const gridDb of [-60, -75, -90, -100]) {
    const gy = yOf(gridDb).toFixed(1);
    const isThresh = gridDb === threshold;
    out += `<line x1="${padL}" y1="${gy}" x2="${W - padR}" y2="${gy}" stroke="${isThresh ? "#ef4444" : "#1e293b"}" stroke-dasharray="${isThresh ? "4,3" : ""}" />`;
    out += `<text x="4" y="${Number(gy) + 4}" fill="${isThresh ? "#fca5a5" : "#64748b"}" font-size="10">${gridDb}</text>`;
  }

  if (allPts.length === 0) {
    out += `<text x="${W / 2}" y="${H / 2}" fill="#64748b" font-size="12" text-anchor="middle">Échantillons RSSI en cours de collecte (1 point / min)…</text>`;
    svg.innerHTML = out;
    return;
  }

  const minTs = Math.min(...allPts);
  const maxTs = Math.max(...allPts, minTs + 60);
  const xOf = (ts) => padL + ((ts - minTs) / (maxTs - minTs)) * (W - padL - padR);

  const palette = ["#38bdf8", "#22c55e", "#f59e0b", "#c084fc"];
  let colorIdx = 0;

  for (const [tUid, pts] of Object.entries(seriesByTower)) {
    if (!pts || pts.length === 0) continue;
    const color = palette[colorIdx++ % palette.length];
    const poly = pts.map((pt) => `${xOf(pt.ts).toFixed(1)},${yOf(pt.avg_rssi).toFixed(1)}`).join(" ");
    out += `<polyline fill="none" stroke="${color}" stroke-width="2" points="${poly}" />`;
    const last = pts[pts.length - 1];
    out += `<circle cx="${xOf(last.ts).toFixed(1)}" cy="${yOf(last.avg_rssi).toFixed(1)}" r="3.5" fill="${color}" />`;
    out += `<text x="${padL + 6 + (colorIdx - 1) * 145}" y="${H - 6}" fill="${color}" font-size="10">■ ${esc(towerNameByUid(tUid))}</text>`;
  }

  svg.innerHTML = out;
}

function renderModalLiveHardwareBox(p) {
  const box = document.getElementById("modalLiveHardwareBox");
  if (!box || !p) return;
  const tel = p.live_telemetry || {};
  const rep = p.hardware_reported || {};
  const des = p.hardware_config || {};
  const hasTel = tel.power_w !== undefined || tel.energy_kwh !== undefined;
  const hasRep = rep.led_ring_enabled !== undefined;

  if (p.admin_state !== "MANAGED" && !hasTel && !hasRep) {
    box.innerHTML = `<div class="muted" style="font-size:0.82rem;">
      ℹ️ Prise non encore enrôlée en GATT. Dès son affectation à une Tour, celle-ci détruira automatiquement tous les Schedulers/Timers/Random internes, appliquera la consigne LED Ring &amp; Tarif, et créera les widgets dans Domoticz.
    </div>`;
    return;
  }

  const elecHtml = hasTel
    ? `<strong>${tel.relay_on ? "🟢 Relais ON" : "⚪ Relais OFF"}</strong> · Puissance : <strong>${Number(tel.power_w || 0).toFixed(2)} W</strong> · Index : <strong>${Number(tel.energy_kwh || 0).toFixed(3)} kWh</strong> (${tel.energy_wh || 0} Wh) · Secteur : ${tel.voltage_v || "—"} V / ${Number(tel.current_a || 0).toFixed(3)} A / ${tel.freq_hz || "—"} Hz`
    : `⏳ En attente du premier relevé GATT par la Tour porteuse…`;

  let ledHtml = "⏳ En attente de lecture 0x1000";
  if (hasRep) {
    const syncMatch = Boolean(rep.led_ring_enabled) === Boolean(des.led_ring_enabled);
    ledHtml = rep.led_ring_enabled
      ? `💡 Confirmé ON sur la prise${syncMatch ? "" : " (⏳ synchro vers OFF en cours…)"}`
      : `🌑 Confirmé OFF sur la prise${syncMatch ? "" : " (⏳ synchro vers ON en cours…)"}`;
  }

  const hygieneHtml = hasRep
    ? rep.schedulers_clean && rep.random_clean && rep.timer_clean
      ? `✅ Conforme (0 Scheduler interne · Mode Random OFF · Timer OFF) · Pmax=${rep.overload_pmax_w} W · HC=${rep.reduced_period_enabled ? "ON" : "OFF"} (${Number(rep.standard_eur_per_kwh || 0.1).toFixed(2)} €/kWh)`
      : `⏳ Nettoyage des automatismes internes en cours…`
    : `⏳ Sera vérifié dès la 1re session GATT`;

  box.innerHTML = `
    <div class="op-group-title">État Matériel Réel &amp; Hygiène Confirmés (Lecture GATT)</div>
    <div style="font-size:0.83rem;line-height:1.55;">
      <div>⚡ <strong>Mesures live :</strong> ${elecHtml}</div>
      <div>💡 <strong>Statut Anneau LED :</strong> ${ledHtml}</div>
      <div>🧹 <strong>Hygiène Automatismes :</strong> ${hygieneHtml}</div>
    </div>
  `;
}

async function openPlugModal(plugUid) {
  const p = appState.plugs.find((x) => x.plug_uid === plugUid);
  if (!p) return;
  currentEditingPlugUid = plugUid;

  document.getElementById("modalPlugTitle").textContent = p.friendly_name;
  document.getElementById("modalPlugSub").textContent = `UID: ${p.plug_uid} · MAC: ${p.mac} · Hardware ${p.hw}`;
  renderModalLiveHardwareBox(p);

  // Explication détaillée des scores par Tour
  const scoresBox = document.getElementById("modalTowerScores");
  scoresBox.innerHTML = appState.towers
    .map((t) => {
      const c = p.per_tower?.[t.tower_uid];
      const badge = p.best_tower_uid === t.tower_uid && c?.score?.eligible ? " ★ Recommandée" : "";
      return `<div class="score-row">
        <strong>${esc(t.friendly_name)}${badge} :</strong> ${esc(c?.score?.reason_fr || "Aucune donnée")}
      </div>`;
    })
    .join("");

  // Remplissage de la liste des Tours pour affectation
  const selTower = document.getElementById("mpAssignedTower");
  let opts = `<option value="">— Non assignée —</option>`;
  for (const t of appState.towers) {
    const c = p.per_tower?.[t.tower_uid];
    const sc = c?.score?.eligible ? `Score ${c.score.total}/100 (${c.avg_rssi} dBm)` : "Non éligible / Hors portée";
    const bestMark = p.best_tower_uid === t.tower_uid && c?.score?.eligible ? " ★" : "";
    opts += `<option value="${esc(t.tower_uid)}">${esc(t.friendly_name)}${bestMark} — ${esc(sc)}</option>`;
  }
  selTower.innerHTML = opts;

  document.getElementById("mpName").value = p.has_custom_name ? p.friendly_name : "";
  document.getElementById("mpProfile").value = p.profile || "IT_MEDIA";
  document.getElementById("mpAdminState").value = p.admin_state || "DISCOVERED";
  selTower.value = p.assigned_tower_uid || (p.best_tower_uid || "");
  document.getElementById("mpPinned").checked = Boolean(p.pinned_tower_uid);
  document.getElementById("mpReason").value = p.notes || "";

  // Bannière Rollback si une décision existe avec un état antérieur différent
  const rbBanner = document.getElementById("mpRollbackBanner");
  if (p.decision?.decision_id && p.decision.previous_tower_uid !== p.decision.assigned_tower_uid) {
    const prevName = p.decision.previous_tower_uid ? towerNameByUid(p.decision.previous_tower_uid) : "Non assignée";
    document.getElementById("mpRollbackText").textContent = `Dernière décision réversible : revenir à « ${prevName} »`;
    rbBanner.classList.remove("hidden");
  } else {
    rbBanner.classList.add("hidden");
  }

  // Paramètres matériels internes SEM6000
  const hw = p.hardware_config || {};
  const tp = hw.tariff_policy || {};
  document.getElementById("mpLedRing").checked = hw.led_ring_enabled !== false;
  document.getElementById("mpSyncBleName").checked = hw.sync_ble_name !== false;
  document.getElementById("mpPmax").value = hw.overload_pmax_w ?? 3680;
  document.getElementById("mpPriceStd").value = tp.standard_eur_per_kwh ?? 0.1;
  document.getElementById("mpHcEnabled").checked = Boolean(tp.reduced_period_enabled);
  document.getElementById("mpPriceHc").value = tp.reduced_eur_per_kwh ?? 0.1;
  document.getElementById("mpHcStart").value = tp.single_window_start || "22:00";
  document.getElementById("mpHcEnd").value = tp.single_window_end || "06:00";
  document.getElementById("mpHcDetails").classList.toggle("hidden", !tp.reduced_period_enabled);

  document.getElementById("plugModalBackdrop").classList.remove("hidden");

  try {
    const resp = await fetch(`/api/plugs/${encodeURIComponent(plugUid)}/rssi-history?hours=24`);
    const hist = await resp.json();
    drawRssiChartSvg(hist.series_by_tower || {});
  } catch (err) {
    drawRssiChartSvg({});
  }
}

function closePlugModal() {
  currentEditingPlugUid = null;
  document.getElementById("plugModalBackdrop").classList.add("hidden");
}

/* ---------------- GESTION GLOBALE & ÉVÉNEMENTS ---------------- */
function applySnapshot(snap) {
  appState = snap;
  renderHeaderAndKpis();
  renderMatrix();
  renderTowers();
  renderRecommendations();
  populatePolicyFormIfClean();
  if (currentEditingPlugUid) {
    const curP = appState.plugs.find((x) => x.plug_uid === currentEditingPlugUid);
    if (curP) renderModalLiveHardwareBox(curP);
  }
  if (document.getElementById("tab-policies")?.classList.contains("active")) {
    loadAuditEvents();
  }
}

function connectSse() {
  const sseBadge = document.getElementById("sseBadge");
  const es = new EventSource("/api/events");

  es.addEventListener("snapshot", (ev) => {
    sseBadge.className = "conn-badge online";
    sseBadge.textContent = "⚡ Temps réel actif";
    try {
      applySnapshot(JSON.parse(ev.data));
    } catch (e) {
      console.error(e);
    }
  });

  es.onerror = () => {
    sseBadge.className = "conn-badge offline";
    sseBadge.textContent = "⏳ Reconnexion flux…";
  };
}

document.addEventListener("DOMContentLoaded", () => {
  // Navigation par onglets
  document.querySelectorAll(".tab-btn").forEach((btn) => {
    btn.addEventListener("click", () => {
      document.querySelectorAll(".tab-btn").forEach((b) => b.classList.remove("active"));
      document.querySelectorAll(".tab-panel").forEach((p) => p.classList.remove("active"));
      btn.classList.add("active");
      document.getElementById(btn.dataset.tab).classList.add("active");
      if (btn.dataset.tab === "tab-policies") {
        loadAuditEvents();
      }
    });
  });

  // Filtres prises
  document.getElementById("plugFilterGroup").addEventListener("click", (ev) => {
    const chip = ev.target.closest(".chip");
    if (!chip) return;
    document.querySelectorAll("#plugFilterGroup .chip").forEach((c) => c.classList.remove("active"));
    chip.classList.add("active");
    currentPlugFilter = chip.dataset.filter;
    renderMatrix();
  });

  // Pré-remplissage des noms connus
  document.getElementById("btnSeedNames").addEventListener("click", async () => {
    try {
      const res = await apiPost("/api/plugs/seed-known-names");
      showToast(`${res.updated_count} prise(s) baptisée(s) depuis le référentiel MAC.`);
    } catch (err) {
      showToast(err.message, true);
    }
  });

  // Clics délégués dans la Matrice Sonar
  document.getElementById("matrixTable").addEventListener("click", async (ev) => {
    const relBtn = ev.target.closest("[data-toggle-relay]");
    if (relBtn) {
      const pUid = relBtn.dataset.toggleRelay;
      const nextOn = relBtn.dataset.nextOn === "1";
      relBtn.disabled = true;
      relBtn.textContent = "⏳ Envoi…";
      try {
        await apiPost(`/api/plugs/${encodeURIComponent(pUid)}/relay`, { on: nextOn });
        showToast(`Ordre relais ${nextOn ? "ON" : "OFF"} envoyé en Priorité 1 BLE.`);
      } catch (err) {
        relBtn.disabled = false;
        showToast(err.message, true);
      }
      return;
    }
    const ignBtn = ev.target.closest("[data-ignore-plug]");
    if (ignBtn) {
      const pUid = ignBtn.dataset.ignorePlug;
      try {
        await apiPost(`/api/plugs/${encodeURIComponent(pUid)}/fiche`, {
          registry: { admin_state: "IGNORED" },
        });
        showToast("Prise classée hors périmètre (IGNORED).");
      } catch (err) {
        showToast(err.message, true);
      }
      return;
    }
    const openEl = ev.target.closest("[data-open-plug]");
    if (openEl) {
      openPlugModal(openEl.dataset.openPlug);
    }
  });

  // Clics délégués dans la Flotte des Tours (avec verrou anti-écrasement SSE pendant pointerdown)
  const towersGrid = document.getElementById("towersGrid");
  towersGrid.addEventListener("pointerdown", (ev) => {
    if (ev.target.closest("button")) {
      towersGridPointerDown = true;
    }
  });
  const releaseTowersPointerLock = () => {
    if (!towersGridPointerDown) return;
    towersGridPointerDown = false;
    setTimeout(() => {
      if (deferredTowersRender && !towersGridPointerDown) {
        deferredTowersRender = false;
        renderTowers();
      }
    }, 50);
  };
  window.addEventListener("pointerup", releaseTowersPointerLock);
  window.addEventListener("pointercancel", releaseTowersPointerLock);

  towersGrid.addEventListener("click", async (ev) => {
    const sleepBtn = ev.target.closest("[data-tower-sleep]");
    if (sleepBtn) {
      const tUid = sleepBtn.dataset.towerSleep;
      if (document.activeElement && towersGrid.contains(document.activeElement)) {
        document.activeElement.blur();
      }
      setPendingTowerCommand(tUid, "Mise en sommeil…", (tw) => towerModeInfo(tw).isSleeping);
      renderTowers();
      try {
        const res = await apiPost(`/api/towers/${encodeURIComponent(tUid)}/sleep`, {
          drain_confirmed: false,
        });
        if (res.status === "SLEEPING") {
          showToast(`Ordre de sommeil envoyé à ${tUid} — attente confirmation OBSERVED…`);
        } else if (res.status === "BLOCKED_NO_TARGET") {
          pendingTowerCommands.delete(tUid);
          renderTowers();
          alert(res.message_fr);
        } else if (res.status === "CONFIRM_DRAIN") {
          const lines = res.transfers
            .map((tr) => `• ${tr.plug_name}  ➜  ${tr.to_tower_name} (${tr.avg_rssi} dBm, score ${tr.score}/100)`)
            .join("\n");
          const ok = confirm(
            `La Tour « ${res.tower_name} » gère actuellement ${res.transfers.length} prise(s).\n\n` +
              `Plan d'évacuation automatique proposé avant mise en sommeil :\n${lines}\n\n` +
              `Confirmer le transfert de ces prises puis la mise en sommeil ?`
          );
          if (ok) {
            setPendingTowerCommand(tUid, "Évacuation & sommeil…", (tw) => towerModeInfo(tw).isSleeping);
            renderTowers();
            await apiPost(`/api/towers/${encodeURIComponent(tUid)}/sleep`, {
              drain_confirmed: true,
            });
            showToast(`Pool évacué (${res.transfers.length} prise(s)) — mise en sommeil de ${tUid} en cours…`);
          } else {
            pendingTowerCommands.delete(tUid);
            renderTowers();
          }
        }
      } catch (err) {
        pendingTowerCommands.delete(tUid);
        renderTowers();
        showToast(err.message, true);
      }
      return;
    }

    const cmdBtn = ev.target.closest("[data-tower-cmd]");
    if (!cmdBtn) return;
    const tUid = cmdBtn.dataset.towerCmd;
    const mode = cmdBtn.dataset.mode;
    if (mode === "Reboot" && !confirm(`Redémarrer à distance la Tour ${tUid} ?`)) return;

    if (document.activeElement && towersGrid.contains(document.activeElement)) {
      document.activeElement.blur();
    }
    if (mode === "Reveiller") {
      setPendingTowerCommand(tUid, "Réveil radio BLE…", (tw) => !towerModeInfo(tw).isSleeping);
      renderTowers();
    } else if (mode === "Pause_BLE_15m") {
      setPendingTowerCommand(
        tUid,
        "Passage en Pause GATT…",
        (tw) => (tw.config_current?.operating_mode || tw.telemetry?.mode) === "Pause_BLE_15m"
      );
      renderTowers();
    } else if (mode === "Nominal") {
      setPendingTowerCommand(
        tUid,
        "Passage en Nominal…",
        (tw) => (tw.config_current?.operating_mode || tw.telemetry?.mode) === "Nominal" && !towerModeInfo(tw).isSleeping
      );
      renderTowers();
    } else if (mode === "Reboot") {
      setPendingTowerCommand(tUid, "Redémarrage…", (tw) => tw.status === "offline", 10000);
      renderTowers();
    }

    try {
      await apiPost(`/api/towers/${encodeURIComponent(tUid)}/mode`, { mode });
      showToast(
        mode === "Reveiller"
          ? `Ordre de réveil envoyé à ${tUid} — attente confirmation OBSERVED…`
          : `Commande '${mode}' envoyée à ${tUid}.`
      );
    } catch (err) {
      pendingTowerCommands.delete(tUid);
      renderTowers();
      showToast(err.message, true);
    }
  });

  towersGrid.addEventListener("submit", async (ev) => {
    ev.preventDefault();
    const form = ev.target;
    const tUid = form.dataset.towerUid;
    if (form.classList.contains("tower-cfg-form")) {
      const fd = new FormData(form);
      try {
        await apiPost(`/api/towers/${encodeURIComponent(tUid)}/config`, {
          friendly_name: fd.get("friendly_name"),
          poll_period_sec: Number(fd.get("poll_period_sec")),
          adv_silence_sec: Number(fd.get("adv_silence_sec")),
        });
        document.activeElement?.blur();
        showToast(`Configuration MQTT envoyée à ${tUid}.`);
      } catch (err) {
        showToast(err.message, true);
      }
    } else if (form.classList.contains("tower-wifi-form")) {
      const fd = new FormData(form);
      const body = {};
      if (fd.get("wifi1_ssid")) {
        body.wifi1_ssid = fd.get("wifi1_ssid");
        if (fd.get("wifi1_pass")) body.wifi1_pass = fd.get("wifi1_pass");
      }
      if (fd.get("wifi2_ssid") !== null && String(fd.get("wifi2_ssid")).trim() !== "") {
        body.wifi2_ssid = fd.get("wifi2_ssid");
        body.wifi2_pass = fd.get("wifi2_pass") || "";
      }
      try {
        await apiPost(`/api/towers/${encodeURIComponent(tUid)}/wifi`, body);
        form.reset();
        form.closest("details")?.removeAttribute("open");
        showToast(`Profils Wi-Fi poussés en NVS sur ${tUid} (aucun secret conservé sur le broker).`);
      } catch (err) {
        showToast(err.message, true);
      }
    }
  });

  // Clics délégués dans les Recommandations
  document.getElementById("recommendationsList").addEventListener("click", async (ev) => {
    const appBtn = ev.target.closest("[data-rec-approve]");
    const pinBtn = ev.target.closest("[data-rec-pin]");
    const disBtn = ev.target.closest("[data-rec-dismiss]");
    try {
      if (appBtn) {
        await apiPost(`/api/recommendations/${encodeURIComponent(appBtn.dataset.recApprove)}/approve`);
        showToast("Recommandation approuvée et décision publiée sur MQTT.");
      } else if (pinBtn) {
        await apiPost(`/api/recommendations/${encodeURIComponent(pinBtn.dataset.recPin)}/dismiss`, {
          pin_current: true,
        });
        showToast("Recommandation refusée et prise épinglée sur sa Tour actuelle.");
      } else if (disBtn) {
        await apiPost(`/api/recommendations/${encodeURIComponent(disBtn.dataset.recDismiss)}/dismiss`, {
          pin_current: false,
        });
        showToast("Recommandation ignorée.");
      }
    } catch (err) {
      showToast(err.message, true);
    }
  });

  // Formulaire Politiques
  const polForm = document.getElementById("policyForm");
  polForm.addEventListener("input", () => {
    policyFormDirty = true;
  });
  polForm.addEventListener("submit", async (ev) => {
    ev.preventDefault();
    try {
      await apiPost("/api/policies/global", {
        radio_rules: {
          min_manageable_rssi_dbm: Number(document.getElementById("polMinRssi").value),
          good_rssi_dbm: Number(document.getElementById("polGoodRssi").value),
          handover_min_gain_db: Number(document.getElementById("polGainDb").value),
          handover_observation_window_min: Number(document.getElementById("polWindowMin").value),
        },
        capacity_rules: {
          max_plugs_per_tower: Number(document.getElementById("polMaxPlugs").value),
        },
        lifecycle_rules: {
          tower_offline_failover_sec: Number(document.getElementById("polFailoverSec").value),
          plug_abandon_recommend_days: Number(document.getElementById("polAbandonDays").value),
        },
        autonomy_modes: {
          new_plug_adoption: document.getElementById("modeAdoption").value,
          better_rssi_transfer: document.getElementById("modeBetterRssi").value,
          load_rebalancing: document.getElementById("modeRebalance").value,
          tower_crash_failover: document.getElementById("modeFailover").value,
          tower_recovery_failback: document.getElementById("modeFailback").value,
          inactive_plug_abandon: document.getElementById("modeAbandon").value,
        },
      });
      policyFormDirty = false;
      showToast("Politique globale enregistrée en MQTT Retained.");
      loadAuditEvents();
    } catch (err) {
      showToast(err.message, true);
    }
  });

  document.getElementById("auditPillarFilter").addEventListener("change", loadAuditEvents);
  document.getElementById("btnRefreshAudit").addEventListener("click", loadAuditEvents);

  // Modal Fiche Prise
  document.getElementById("btnCloseModal").addEventListener("click", closePlugModal);
  document.getElementById("btnCancelModal").addEventListener("click", closePlugModal);
  document.getElementById("mpHcEnabled").addEventListener("change", (ev) => {
    document.getElementById("mpHcDetails").classList.toggle("hidden", !ev.target.checked);
  });

  // Bascule automatique du statut en MANAGED si l'utilisateur choisit une Tour alors que le statut était DISCOVERED
  document.getElementById("mpAssignedTower").addEventListener("change", (ev) => {
    const stSel = document.getElementById("mpAdminState");
    if (ev.target.value && stSel.value === "DISCOVERED") {
      stSel.value = "MANAGED";
    }
  });

  document.getElementById("btnModalRollback").addEventListener("click", async () => {
    if (!currentEditingPlugUid) return;
    try {
      await apiPost(`/api/plugs/${encodeURIComponent(currentEditingPlugUid)}/rollback`);
      showToast("Annulation (Rollback) appliquée avec succès.");
      closePlugModal();
    } catch (err) {
      showToast(err.message, true);
    }
  });

  document.getElementById("modalPlugForm").addEventListener("submit", async (ev) => {
    ev.preventDefault();
    if (!currentEditingPlugUid) return;
    const adminState = document.getElementById("mpAdminState").value;
    const assignedTower = adminState === "MANAGED" ? document.getElementById("mpAssignedTower").value : "";
    const pinned = adminState === "MANAGED" && document.getElementById("mpPinned").checked;

    if (adminState === "MANAGED" && !assignedTower) {
      showToast("Veuillez sélectionner une Tour porteuse pour une prise Gérée.", true);
      return;
    }

    try {
      await apiPost(`/api/plugs/${encodeURIComponent(currentEditingPlugUid)}/fiche`, {
        registry: {
          friendly_name: document.getElementById("mpName").value,
          profile: document.getElementById("mpProfile").value,
          admin_state: adminState,
          pinned_tower_uid: pinned ? assignedTower : "",
          notes: document.getElementById("mpReason").value,
        },
        hardware_config: {
          led_ring_enabled: document.getElementById("mpLedRing").checked,
          sync_ble_name: document.getElementById("mpSyncBleName").checked,
          overload_pmax_w: Number(document.getElementById("mpPmax").value),
          tariff_policy: {
            reduced_period_enabled: document.getElementById("mpHcEnabled").checked,
            standard_eur_per_kwh: Number(document.getElementById("mpPriceStd").value),
            reduced_eur_per_kwh: Number(document.getElementById("mpPriceHc").value),
            single_window_start: document.getElementById("mpHcStart").value,
            single_window_end: document.getElementById("mpHcEnd").value,
          },
        },
      });

      if (adminState === "MANAGED") {
        await apiPost(`/api/plugs/${encodeURIComponent(currentEditingPlugUid)}/assign`, {
          assigned_tower_uid: assignedTower,
          pinned,
          reason_fr: document.getElementById("mpReason").value || "Affectation depuis la Console Web",
          admin_state: "MANAGED",
        });
      }

      showToast("Fiche prise et décision enregistrées sur Mosquitto.");
      closePlugModal();
    } catch (err) {
      showToast(err.message, true);
    }
  });

  connectSse();
});
