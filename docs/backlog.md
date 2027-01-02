# Backlog Produit, Services & Évolutions Architecturales — GatewaySEM6000

## 0. Rôle & Gouvernance de ce Document

Ce document constitue la **mémoire vivante et horodatée des idées, scénarios métier, services futurs et points d'ancrage logiciels** du projet **GatewaySEM6000**, en complément strict de `docs/architecture.md` :

* **`docs/architecture.md` (SSOT Technique)** consigne **ce qui est expérimentalement prouvé, tranché et scellé** (protocole BLE, comportement matériel `HW 2.0` / `HW 3.0`, algorithmes en vigueur).
* **`docs/backlog.md` (ce fichier)** capture **ce qui est en gestation ou différé volontairement**, afin de :
  1. Ne perdre aucune idée de service ni aucun cas aux limites discuté en séance ;
  2. Anticiper l'impact des services futurs sur l'architecture des Couches 2 (`ManagedSEM6000`) et 3 (`SEMControlTower` / MQTT / Domoticz) sans sur-concevoir trop tôt (*éviter les points d'ancrage codés à l'aveugle avant d'avoir posé le consommateur réel*) ;
  3. **Permettre le recul critique dans le temps :** chaque fiche embarque obligatoirement un **cartouche de contexte technique d'époque** (date, versions exactes des composants, état d'avancement de `docs/architecture.md` et `GEMINI.md`). Lorsqu'une fiche mûrit pour être implémentée, ce cartouche permet de juger ce qui relevait d'un fait physique immuable ou d'une hypothèse formulée alors que certains briques (ex. MQTT / Domoticz) n'existaient pas encore.

### Cycle de Maturité d'une Fiche
1. `IDÉE / RÉFLEXION` — Vision métier formulée, premières pistes et ordres de grandeur posés.
2. `ANALYSÉE (ATTENTE ANCRAGE)` — Compromis techniques pesés, points d'ancrage identifiés, en attente de la brique consommatrice (ex. Couche 3 MQTT/Domoticz) pour figer les signatures exactes.
3. `PRÊTE À SPÉCIFIER / CODER` — Interfaces d'entrée/sortie tranchées de bout en bout.
4. `IMPLÉMENTÉE & INTÉGRÉE SSOT` — Basculée dans `docs/architecture.md` et validée sur banc.

---

## Index Rapide des Fiches

| ID | Titre | Catégorie | Priorité | Statut actuel | Créée le |
| :--- | :--- | :--- | :---: | :---: | :---: |
| **[BKL-001](#bkl-001--scène-1--prise--kidnappée--absence-anormale--arbitrage-hold_domoticz)** | Scène 1 : Prise « Kidnappée » / Absence anormale & Arbitrage `HOLD_DOMOTICZ` à 3 compartiments | Résilience & Intégrité Index | Basse | `ANALYSÉE (NON URGENT)` | 2026-12-06 |
| **[BKL-002](#bkl-002--scène-2--découplage-idx--mac--esp32-tare-de-remplacement--miroir-mqtt)** | Scène 2 : Découplage `IDX <-> MAC <-> ESP32`, Tare de remplacement d'une prise HS & Miroir d'état MQTT | Cycle de Vie Matériel | Basse | `PARTIELLEMENT IMPLÉMENTÉE` *(Miroir & migration ESP32 livrés ; reste remplacement prise HS)* | 2026-12-06 |
| **[BKL-003](#bkl-003--enrôlement-sécurité-par-pin-binaire-32-bits--procédure-de-secours-bouton-10-s)** | Enrôlement sécurité par PIN binaire 32 bits & Procédure de secours physique (bouton ~10 s) | Sécurité & Exclusivité | — | `IMPLÉMENTÉE & INTÉGRÉE SSOT` | 2026-12-06 |
| **[BKL-004](#bkl-004--polling-dynamique-adaptatif-par-profil-de-charge--poll-léger-0x0400)** | Polling Dynamique Adaptatif par profil de charge & séparation Poll Léger / Poll Complet | Ordonnanceur BLE & Radio | **Normale** | `IDÉE / RÉFLEXION` | 2026-12-06 |
| **[BKL-005](#bkl-005--services-métier-intelligents-dérivés-des-profils-énergétiques)** | Services métier secondaires (Fin de cycle LL/SL, Charge VE, Mode Labo/Loupe, Délestage — *volet Froid promu en `BKL-015`*) | Services Domotiques | Basse | `IDÉE NON PRIORITAIRE` | 2026-12-06 |
| **[BKL-006](#bkl-006--polissages-techniques-différés-sur-lexistant-couche-2)** | Polissages techniques différés identifiés sur `ManagedSEM6000` (`nearPostBascule`) | Qualité Code Embarqué | Basse | `ANALYSÉE (NON URGENT)` | 2026-12-06 |
| **[BKL-007](#bkl-007--supervision--pilotage-des-semcontroltower-dans-domoticz--failover-autonome-multi-tours)** | Supervision & Pilotage des `SEMControlTower` + Réorganisation Multi-Tours (Tour HS / Réserve) | Architecture Réseau & Haute Dispo | — | `CLÔTURÉE (COUVERTE PAR BKL-010 & v0.2.8)` | 2026-12-07 |
| **[BKL-008](#bkl-008--bootstrap-zéro-config-uid-matériel-immuable-double-wi-fi-mdns-avahi--lexique-sobre)** | Bootstrap « Zéro Config » (UID matériel immuable, double Wi-Fi NVS/MQTT, découverte broker `mDNS` Avahi, config JSON `Retained` & Lexique sobre) | Architecture Système & Exploitation | — | `IMPLÉMENTÉE & INTÉGRÉE SSOT` | 2026-12-08 |
| **[BKL-009](#bkl-009--sélection-multi-interfaces-du-serveur-mqtt-ethernet-vs-wi-fi-portabilité--bascule-semcontroltower)** | Sélection multi-interfaces du serveur MQTT (`Ethernet` vs `Wi-Fi` dual-homed), portabilité multi-hôtes & impact `SEMControlTower` | Réseau, Portabilité & Résilience | — | `IMPLÉMENTÉE & INTÉGRÉE SSOT (v0.2.8)` | 2026-12-09 |
| **[BKL-010](#bkl-010--console-web-semnetworkcontroller--gouvernance-mqtt-à-4-piliers)** | Console Web dédiée (`SEMNetworkController`) & Gouvernance autonome supervisée à 4 piliers (*Observé / Politiques / Recommandations / Décisions*) | Supervision, Gouvernance & IHM | — | `IMPLÉMENTÉE (Jalons 1–3 en Prod RPi4, v0.2.5)` | 2026-12-15 |
| **[BKL-011](#bkl-011--import-rétroactif-des-historiques-excel-historiques-dans-domoticz-sqlite)** | Import rétroactif des historiques mensuels Excel dans la base SQLite de Domoticz | Historique & Métrologie | Basse | `IDÉE EN MATURATION (NON URGENT)` | 2026-12-16 |
| **[BKL-012](#bkl-012--résorption-des-baisses-dindex-face-à-total_increasing-domoticz-gel-monotone--durcissements-rpi-4)** | Pause Maintenance GATT ciblée par prise (**Priorité Normale**) + Gel monotone & HTTPS/ACL (**Priorité Basse**) | Métrologie, Sécurité & Exploitation | **Normale** *(Pause GATT 1 prise)* / Basse *(reste)* | `PARTIELLEMENT IMPLÉMENTÉE` | 2026-12-23 |
| **[BKL-013](#bkl-013--observabilité-système-sondes-déterministes-réconciliation-domoticz--bundle-diagnostic-json)** | Observabilité complète, Sondes déterministes (Tours + GATT + RPi 4), Réconciliateur Domoticz & Bundle Diagnostic JSON | Observabilité, Fiabilité & Qualité | — | `IMPLÉMENTÉE & INTÉGRÉE SSOT (v0.2.7)` | 2026-12-24 |
| **[BKL-014](#bkl-014--coffre-fort-détat-mqtt-retained-sauvegardes-jumelles-domoticz-hourly--daily--monthly--restauration-catastrophe-1-clic)** | Coffre-Fort d'État `MQTT Retained`, Sauvegardes Jumelles Domoticz (`hourly / daily / monthly`) & Restauration Catastrophe 1-Clic | Résilience, Sauvegarde & Exploitation | — | `IMPLÉMENTÉE & INTÉGRÉE (v0.2.9)` | 2026-12-31 |
| **[BKL-015](#bkl-015--sentinelle-santé-froid-auto-apprenante-profil_froid-protection-relais--widget-dalerte-domoticz)** | Sentinelle Santé Froid Auto-Apprenante (`PROFIL_FROID` multi-congélateurs *Cuisine* & *Cave*, cycles *No-Frost*, protection Relais & Widget `Alert` Domoticz) | Services Domotiques & Sécurité Alimentaire | **Élevée (#1)** | `PRÊTE À SPÉCIFIER / CODER` | 2026-12-31 |

---

## Détail des Fiches

---

### BKL-001 — Scène 1 : Prise « Kidnappée » / Absence anormale & Arbitrage `HOLD_DOMOTICZ`

* **Statut :** `ANALYSÉE (ATTENTE ANCRAGE)`
* **Contexte Technique à la Date d'Enregistrement (`2026-12-06`) :**
  * `SEM6000Device` : **`v0.4.1`** (scellé, bi-génération `HW 2.0 / FW 1.24` et `HW 3.0 / FW 1.30`).
  * `ManagedSEM6000` : **`v0.2.0`** (validé sur absence 16h30 et coupures en charge ; ne possède pour l'instant qu'un unique entier `m_perpetualIndexWh` et un booléen muet `m_needsDecision`).
  * `SEMControlTower` / `MQTT` / `Domoticz` (Couche 3) : **Non démarrés** (aucun broker ni contrat de topics encore posé).
  * `docs/architecture.md` : Campagne `exp_25_1` à `exp_25_6` intégrée (persistance Flash de `H[0..22]`, `J[0..29]`, `M[0..11]` prouvée ; `resetConsumptionData 0x0F0002` prouvé destructeur pour `totalKwhWh` sur `HW 3.0`).
  * `GEMINI.md` : Directives mémoire statique stricte (zéro `String`, zéro allocation volatile).

#### 1. Problème Métier & Scénario (« Se jouer le film »)
Lorsqu'une prise réapparaît après une absence prolongée ou avec des compteurs incohérents (prise empruntée ponctuellement ailleurs, ESP32 resté éteint longtemps, `totalKwhWh` retombé à `0` après un reset, ou profil d'énergie accumulé pendant l'absence aberrant vis-à-vis du poste habituel) :
1. **Irréversibilité statistique dans Domoticz :** Domoticz consolide les index reçus en pas de **5 minutes** (sur 3 à 7 jours), puis en barres **journalières** (sur ~30 jours) et enfin en totaux **mensuels / annuels** dans sa base SQLite. Si l'ESP32 envoie d'office un saut d'index douteux, ce pic polluera définitivement toutes les échelles statistiques (mois et année compris).
2. **Asynchronisme humain :** L'utilisateur peut être absent (vacances, déplacement) et ne trancher (« Accepter » ou « Rejeter » cet historique d'absence) que plusieurs heures, jours ou semaines plus tard. Pendant tout ce temps, la prise physique est rebranchée à sa place légitime, continue de consommer des Wh sains et enchaîne ses bascules horaires.

#### 2. Solution Retenue : État `ATTENTE_ARBITRAGE` + Rétention `HOLD_DOMOTICZ` à 3 Compartiments
* Dès détection d'un cas douteux au retour, la prise passe en `ATTENTE_ARBITRAGE` :
  * **Côté réseau / Domoticz :** Émission d'une alerte qualifiée vers l'utilisateur, et **gel de la publication de l'index énergétique cumulé vers Domoticz (`holdDomoticzPublish = true`)** afin de garder la base SQLite Domoticz intacte.
  * **Côté prise / ESP32 :** La prise continue d'être synchronisée (`setDateTime`) et relevée normalement à chaque cycle, mais `ManagedSEM6000` répartit les Wh en **3 compartiments NVS étanches** :
    1. `m_confirmedBaseWh` : dernier index perpétuel sain connu et déjà envoyé à Domoticz avant l'incident ;
    2. `m_pendingDoubtfulWh` : bloc d'énergie reconstitué sur la fenêtre d'absence douteuse (figé en quarantaine) ;
    3. `m_cleanSinceReturnWh` : énergie saine comptabilisée en continu par l'ESP32 **depuis le retour** de la prise.
* **Dénouement sans perte lors de la décision humaine :**
  * **Choix « Rejeter l'historique douteux » :** `m_perpetualIndexWh = m_confirmedBaseWh + m_cleanSinceReturnWh` (`m_pendingDoubtfulWh` purgé), levée de `HOLD_DOMOTICZ` et reprise immédiate des publications Domoticz.
  * **Choix « Accepter l'historique d'absence » :** `m_perpetualIndexWh = m_confirmedBaseWh + m_pendingDoubtfulWh + m_cleanSinceReturnWh`, levée de `HOLD_DOMOTICZ` et reprise des publications.

#### 3. Audit d'Écart par rapport à `ManagedSEM6000 v0.2.0` (Points d'ancrage à ajouter plus tard)
* Aujourd'hui, `ManagedSEM6000.cpp` (ligne 593) exécute directement `m_perpetualIndexWh += deltaWh` en sortie d'absence, ce qui interdit un rejet ultérieur.
* Il manque également :
  * Un code motif explicite (`ManagedAnomalyReason` : `PIN_AUTH_FAILED`, `RAW_COUNTER_RESET`, `ABSENCE_OVERFLOW`, `SUSPICIOUS_ENERGY_PROFILE`).
  * L'exploitation du registre mensuel `0x0C00` (`monthlyWh[12]`) pour étendre la reconstitution post-absence sur `HW 2.0` au-delà de `29 jours` (jusqu'à `11 mois`).
* **Pourquoi différé volontairement :** La signature exacte des commandes d'arbitrage (`resolveArbitrationAccept` / `Reject` ou tarif partiel) dépendra directement du canal de commande retenu dans MQTT / Domoticz lors de la construction de la Couche 3.

---

### BKL-002 — Scène 2 : Découplage `IDX <-> MAC <-> ESP32`, Tare de Remplacement & Miroir MQTT

* **Statut :** `ANALYSÉE (ATTENTE ANCRAGE)`
* **Contexte Technique à la Date d'Enregistrement (`2026-12-06`) :**
  * `SEM6000Device v0.4.1` | `ManagedSEM6000 v0.2.0` | Couche 3 (`SEMControlTower`, MQTT, Domoticz) non démarrée.
  * Parc réel inventorié dans `docs/SEM6000 - adresses MAC de mes equipements.txt` : **10 prises** mixtes (`7 x HW 2.0` + `3 x HW 3.0`).

#### 1. Problème Métier & Scénarios couverts
Dans la vie réelle d'une installation domotique sur plusieurs années, trois événements matériels surviennent inévitablement :
1. **Remplacement d'une prise SEM6000 grillée sur un poste existant** (ex. « Congélateur » à `12 000 Wh` dans Domoticz) :
   * Soit par une **prise neuve** (`0 Wh`),
   * Soit par une **prise d'occasion déjà utilisée ailleurs** (ex. une `HW 3.0` affichant `50 000 Wh` dans `0x0400`, ou une `HW 2.0` ayant `800 Wh` dans ses 24h).
   * *Piège identifié dans `ManagedSEM6000 v0.2.0` (ligne 521) :* au 1ᵉʳ démarrage (`!m_nvsInitialized`), `seedWh = max(domoticzFloorWh, rawPlugApparentWh)` provoquerait un bond catastrophique de `+38 000 Wh` dans Domoticz si la prise de remplacement affiche `50 000 Wh` !
2. **Remplacement d'un ESP32-S3 défaillant par un ESP32-S3 neuf (Flash NVS vierge).**
3. **Bascule (migration) d'une prise connue d'un ESP32-S3 vers un autre ESP32-S3** pour équilibrer la couverture radio BLE du logement.

#### 2. Solution Retenue : Architecture Tripartite + Tare d'Accostage + Miroir `MQTT Retained`
* **L'identité persistante est le Poste Métier (`Domoticz IDX` / nom fonctionnel)**, pas la `MAC` de la prise ni l'ESP32 :
  * **Tare d'accostage lors d'un remplacement de prise :** À l'affectation d'une nouvelle `MAC` sur un `IDX` existant, la passerelle photographie l'état interne courant de la prise entrante (`raw0400_initial`, `h23_initial`, `hourlySnap_initial`) comme **référence zéro**, tout en initialisant `m_perpetualIndexWh = Index_Actuel_Poste_Domoticz`. Qu'elle affiche `0 Wh` ou `50 000 Wh` à l'arrivée, seul son $\Delta\text{Wh}$ futur fera grimper l'index du poste.
  * **Miroir d'état externe (`MQTT Retained`) pour la survie hors NVS :** Chaque sauvegarde NVS publie en miroir sur un topic dédié (ex. `sem6000/state/<idx>`) la structure compacte d'état (`mac`, `perpetualIndexWh`, `lastCounterEpoch`, `lastTotalKwh0400`, `lastH23`). Un ESP32 neuf ou repreneur hydrate instantanément sa NVS depuis ce message `Retained` sans même perdre la fraction d'heure en cours dans `H[23]` !

#### 3. Questions à trancher lors de la conception Couche 3
* Format de la table d'affectation `IDX <-> MAC <-> ESP32 maître` : fichier de configuration statique compilé dans un premier temps, ou configuration dynamique pilotable via MQTT Retained ?

---

### BKL-003 — Enrôlement Sécurité par PIN Binaire 32 bits & Procédure de Secours Bouton ~10 s

* **Statut :** `IMPLÉMENTÉE & INTÉGRÉE SSOT` *(Livré le `2026-12-17` dans `ManagedSEM6000 v0.2.3`, `SEMControlTower v0.3.1`, `SEMTowerMqttNode v0.2.1` — PIN unique du parc dans `webapp/.env`, empreinte FNV-1a salée `#XXXX`, auto-provisionnement non-retained `cmd/pin` et remise automatique à `0000` sur exclusion volontaire `IGNORED`)*
* **Contexte Technique à la Date d'Enregistrement (`2026-12-06`) :**
  * **Validé expérimentalement le `2026-12-05` dans `exp_25_6`** sur *Vélo* (`HW 3.0 / FW 1.30`) avec correction du pilote en **`SEM6000Device v0.4.1`** (`RX[5] = 0x00` sur `HW 3.0` pour `0x1700`).

#### 1. Faits acquis & Opportunité de Sécurité (Double tranchant)
* Poser un **PIN binaire 32 bits contenant des octets hors `0..9`** (ex. `0xA5C3F17E`) affiche la prise en **rouge avec un cadenas rouge 🔒** dans l'application mobile Voltcraft et désactive le bouton ON/OFF global.
* Comme l'authentification `0x1700` précède systématiquement `0x0100` (`setDateTime`), **aucun smartphone** ne peut ni couper le relais, ni lancer un `resetConsumptionData()` destructeur, ni écraser l'horloge monotone de la prise avec une heure d'été (DST).
* *Effet miroir (« outil de terreur » sur le PIN `0000` par défaut) :* Toute prise laissée en `0000` à portée radio BLE peut être verrouillée en une fraction de seconde par un tiers ; verrouiller nos propres prises dès l'enrôlement est donc aussi une **mesure d'autodéfense**.
* **Filet de sécurité matériel validé (`exp_25_6`) :** Un appui maintenu **~10 secondes** sur le bouton physique de la prise déclenche un Factory Reset complet et ramène le PIN à `0000` (`0x00000000`), au prix de l'effacement des compteurs internes de la prise (sans impact sur l'index perpétuel déjà sauvegardé côté ESP32/Domoticz !).

#### 2. Points à concevoir en Couche 3
* **Stratégie de génération/stockage du PIN 32 bits :** PIN 32 bits unique du parc stocké en configuration secrète (`secrets.h` hors Git), ou PIN 32 bits déterministe dérivé par hachage `(Secret_Maison + MAC_Prise)` (zéro table de mots de passe à maintenir, recalculable automatiquement par n'importe quel ESP32 de la maison !).
* Séquence d'enrôlement automatique : tenter d'abord `authenticate32(PIN32_Parc)` ; en cas de rejet, tenter `0x00000000` (prise neuve ou sortant d'un reset bouton 10 s) et appliquer automatiquement `changePin32(0x00000000, PIN32_Parc)` + configuration standard.

---

### BKL-004 — Polling Dynamique Adaptatif par Profil de Charge & Poll Léger (`0x0400`)

* **Statut :** `IDÉE / RÉFLEXION` — **Priorité : Normale**
* **Contexte Technique à la Date d'Enregistrement (`2026-12-06`) :**
  * `SEM6000Device v0.4.1` | `ManagedSEM6000 v0.2.0` (actuellement 1 seul mode `pollCycle()` complet exécuté à période fixe dans `exp_24` : 15 s / 30 s / 60 s).
  * Parc cible : **10 prises** mixtes (`HW 2.0` MTU 23 + `HW 3.0` MTU 160) partageant l'antenne 2,4 GHz de l'ESP32-S3 avec le Wi-Fi.
  * Fait physique clé acquis (`exp_25_5` du `2026-12-05`) : une micro-coupure $\le 400\text{ ms}$ suffit à effacer `H[23]` en RAM et bloquer la RTC.

#### 1. Vision & Problématique
Adapter dynamiquement et individuellement la période de scrutation $T_{\text{poll}}$ de chaque prise selon **la nature de l'équipement raccordé** et **son état électrique instantané constaté**, plutôt que d'infliger une période fixe uniforme à tout le parc.

#### 2. Les 5 Critères Objectifs gouvernant le $T_{\text{poll}}$ optimal
1. **Critère Thermique / Surcharge ($P / P_{\max}$) [Priorité #1] :** Accélération immédiate dès que la charge approche du seuil critique (ex. $> 75..85\%$) pour permettre l'alerte ou le délestage avant coupure matérielle.
2. **Critère d'Exposition à la Perte RAM `H[23]` sur Micro-Coupure ($\propto P$) :**
   * En cas de micro-coupure secteur en cours d'heure, l'énergie perdue est bornée par $E_{\text{perdue max}} \approx P \times T_{\text{poll}}$.
   * À **$2200\text{ W}$** (*Smart EQ* : $36,7\text{ Wh/min}$, soit $1\text{ Wh}$ toutes les $1,63\text{ s}$), un poll trop espacé ($15\text{ min}$) risquerait de perdre jusqu'à **$550\text{ Wh}$** sur une micro-coupure, alors qu'un poll à **$60..90\text{ s}$** plafonne ce risque à **$37..55\text{ Wh}$** tout en économisant la radio.
   * À **$0..80\text{ W}$** (*Congélateur* : $\le 1,3\text{ Wh/min}$), un poll à $120..180\text{ s}$ n'expose au pire qu'à $0..4\text{ Wh}$.
3. **Critère de Résolution Graphique Domoticz ($300\text{ s} = 5\text{ min}$) :** Impose un plafond $T_{\max} \approx 180..240\text{ s}$ même en veille afin de garantir au moins un point par tranche de 5 minutes dans Domoticz et d'éviter tout *Sensor Timeout*.
4. **Critère Cinématique ($|\Delta P / \Delta t|$ — Fronts vs Plateaux) :** Ce sont les variations brusques de puissance qui portent les événements métier. Règle : **resserrer immédiatement $T_{\text{poll}}$ sur front $|\Delta P| > \text{seuil}$**, puis **relâcher progressivement (backoff)** lorsque la puissance reste stable sur $N$ mesures consécutives.
5. **Critère de Budget Radio 2,4 GHz & Découplage « Poll Léger » vs « Poll Complet » :**
   * Maintenir le taux d'occupation BLE global $\le 30..40\%$ pour préserver la fluidité Wi-Fi/MQTT et la réactivité (< 1 s) aux ordres `ON/OFF`.
   * **Idée clé d'architecture Couche 2 :** Pour les scrutations rapides ($5..20\text{ s}$), inutile d'écrire `setDateTime` ni de transférer les 55 octets de `0x0A00` (3 paquets BLE sur `HW 2.0`) à chaque passage ! Séparer :
     * **`pollFastTelemetry()` (`0x0400` seul)** : lecture ultra-légère de `W, V, A, Relais, totalKwhWh` ;
     * **`pollCycle()` (Complet : `Sync + 0x0400 + 0x0A00 + Index Perpétuel`)** : cadencé toutes les `60..180 s` (et systématiquement après `ZONE_GRISE`).

#### 3. Matrice Initiale des 5 Profils Types du Parc

| Profil de Poste | Équipements cibles du parc | Dynamique de charge | Cadencement adaptatif envisagé |
| :--- | :--- | :--- | :--- |
| **`PROFIL_VE`** | *Smart EQ* (`2,2 kW` HW2), *Vélo* (HW3) | Bistable long : veille `0 W` (18h) / plateau `2200 W` (4-8h) / queue BMS. | Veille : `180 s` \| Front début/fin : `15..20 s` \| Plateau établi (> 3 min) : **`60 s`** (HW2) / **`90 s`** (HW3). |
| **`PROFIL_CYCLIQUE`** | *Lave-linge* (HW3), *Sèche-linge* (HW3), *Lave-vaisselle* (HW2) | Multi-phases 1h à 3h : chauffe `2000 W`, moteur `100..600 W`, pauses `2..5 W` trompeuses. | Éteint : `180..240 s` \| Cycle actif ($P > 10\text{ W}$) : **`20..30 s`** \| Maintien post-baisse (`< 8 W`) à **`30 s` pendant 10 min** avant retour veille. |
| **`PROFIL_FROID`** | *Congélateur cuisine* (HW2) | Thermostatique lent : `0 W` (35 min) / `80 W` (20 min). | Normal (ON ou OFF) : **`120..180 s`** \| Marche continue anormale ($> 90\text{ min}$) : **`30 s`** + alerte. |
| **`PROFIL_IT_MEDIA`** | *Bureau* (HW2), *Chambre Cédric* (HW2), *Salon* (HW2) | Fond `20..40 W`, pointes calcul/jeu `300..500 W`. | Éteint (`< 8 W`) : `180..240 s` \| Idle stable : `60..90 s` \| Pointe ou $|\Delta P| > 40\text{ W}$ : **`20..30 s`**. |
| **`PROFIL_LABO_LOUPE`** | *Théoule* (HW2) ou toute prise ciblée à la demande | Campagne d'observation fine ponctuelle (« ne rien rater »). | Repos : `180 s` \| **Mode Loupe activé à la demande (avec auto-expiration TTL ex. 30 min / 2 h)** : **`5..10 s`** en `pollFastTelemetry()` + `pollCycle()` toutes les `60 s`. |

---

### BKL-005 — Services Métier Intelligents Dérivés des Profils Énergétiques

* **Statut :** `IDÉE NON PRIORITAIRE` — **Priorité : Basse** *(Arbitrage du `2027-01-02` : le volet à forte valeur ajoutée « Santé Congélateur » a été promu et détaillé dans **`BKL-015`**. Les autres pistes — fin de cycle LL/SL/LV dont les appareils bipent déjà, ou fin de charge Smart EQ qui dispose de son propre programmateur embarqué pouvant fractionner ses passes — n'apportent qu'une valeur marginale au quotidien.)*
* **Contexte Technique à la Date d'Enregistrement (`2026-12-06`) :**
  * Idées issues des discussions des `05/12/2026` et `06/12/2026` autour de la valorisation des mesures temps réel et des historiques en Couche 3 / Domoticz.

#### Catalogue d'Idées de Services Futurs à Préserver
1. **Détection fiable de fin de cycle Électroménager (*Lave-linge, Sèche-linge, Lave-vaisselle*) :**
   * Machine à états filtrant les pauses intermédiaires de trempage/refroidissement à basse puissance afin de notifier l'utilisateur uniquement lorsque le cycle est réellement achevé (avec bilan en Wh et coût € de la tournée !).
2. **Sentinelle Santé & Sécurité Alimentaire du *Congélateur* :**
   * Suivi glissant du **rapport cyclique (duty-cycle)** et de la durée continue des phases ON / OFF :
     * *Alerte Porte Ouverte / Givre / Compresseur bloqué ON :* si phase ON continue $> T_{\text{max ON}}$ (ex. 90-120 min) ou duty-cycle 24h en forte dérive.
     * *Alerte Panne Froid / Disjonction :* si puissance reste à `0 W` pendant $> T_{\text{max OFF}}$ (ex. 2 à 3 heures) ou si la prise devient injoignable en BLE !
3. **Suivi de Session de Charge *Smart EQ* & *Vélo* :**
   * Compteur de session automatique (Wh injectés depuis le branchement, durée, détection de fin d'équilibrage BMS) et possibilité d'arrêt programmé ou d'autorisation conditionnée aux heures creuses / production solaire éventuelle.
4. **Délestage Préventif Intelligent (Intra-prise et Inter-prises) :**
   * Exploitation de `loadPercent` ($P / P_{\max}$) pour alerter ou couper proprement une charge secondaire différable (ex. suspendre *Smart EQ* ou *Vélo*) avant déclenchement de la sécurité thermique matérielle d'une prise ou dépassement de l'abonnement général.
5. **Détecteur d'Anomalie de Profil au Retour d'Absence (Couplage avec `BKL-001`) :**
   * Comparer l'énergie moyenne horaire constatée pendant une absence de l'ESP32 ($\Delta\text{Wh}_{\text{absence}} / \Delta T$) à l'enveloppe habituelle du poste (ex. un *Congélateur* qui reviendrait d'absence avec l'équivalent de `2000 W` continus lève automatiquement `SUSPICIOUS_ENERGY_PROFILE` -> `ATTENTE_ARBITRAGE`).
6. **Prise « Renifleuse / Banc Métrologique » à la demande (`Mode Loupe` à TTL) :**
   * Permettre depuis Domoticz / MQTT de placer temporairement une prise en acquisition haute fréquence (`5..10 s`) pendant une fenêtre bornée (TTL auto-expirant) pour diagnostiquer le comportement électrique fin d'un appareil.

---

### BKL-006 — Polissages Techniques Différés sur l'Existant (Couche 2)

* **Statut :** `ANALYSÉE (ATTENTE ANCRAGE)`
* **Contexte Technique à la Date d'Enregistrement (`2026-12-06`) :**
  * `ManagedSEM6000 v0.2.0` (`src/ManagedSEM6000.cpp`, 672 lignes).

#### Points notés pour intégration groupée lors de la future passe `ManagedSEM6000 v0.3.0`
1. **Optimisation de `nearPostBascule` (`src/ManagedSEM6000.cpp`, ligne 384) :**
   * Actuellement : `bool nearPostBascule = m_inGreyZone || (secInHour >= 30 && secInHour < 90);` déclenche `verifyPlugReadyPastBascule()` (Sonde Timer `0x0800/0x0900`) à chaque poll tombant entre `HH:00:30` et `HH:01:30`, même si la prise a déjà été vérifiée et resynchronisée à `HH:00:32` (soit un 2ᵉ sondage superflu à `HH:01:02` quand la période vaut 30 s).
   * *Correctif simple prévu :* Mémoriser `m_lastUnblockedHourEpoch` (l'heure entière `espEpoch / 3600` déjà validée post-bascule) pour n'exécuter la Sonde Timer **qu'au plus une seule fois par heure** lors de la sortie de `ZONE_GRISE`.
2. **Mise à niveau de l'assertion d'en-tête `@requires` :** *(Fait le `2026-12-06` lors du passage en `ManagedSEM6000 v0.2.1` avec `acknowledgeAnomaly()`).*

---

### BKL-007 — Supervision & Pilotage des `SEMControlTower` dans Domoticz + Failover Autonome Multi-Tours

* **Statut :** `CLÔTURÉE (COUVERTE PAR BKL-010, BKL-013 & v0.2.8)` *(Clôturée le `2027-01-02` : le pilotage opérateur des Tours — `Nominal`, `Pause_BLE_15m`, `Sommeil_Reserve`, `Reboot` —, la supervision santé `LWT / Heap / Uptime`, la matrice Radar multi-tours, le transfert d'état via `energy_mirror` et le failover sur perte de Tour avec délai de grâce `180 s` + réveil de réserve sont intégralement assurés par la Console Web `SEMNetworkController`.)*
* **Contexte Technique à la Date d'Enregistrement (`2026-12-07`) :**
  * `SEM6000Device` : **`v0.4.1`** (scellé).
  * `ManagedSEM6000` : **`v0.2.1`** (ajout `acknowledgeAnomaly()` validé sur banc réel).
  * `SEMControlTower` : **`v0.1.1`** (Radar Passif continu Core 0 `0 % TX`, coupe-circuit Radar, réveil `PRIO3_WAKE` et débusquage des cibles furtives validés sur banc réel dans `exp_26`).
  * `MQTT` & `Domoticz` : **Page vierge** côté infrastructure (Raspberry Pi 4 hôte de Domoticz ; installation de `Mosquitto` à venir ; parc cible de **2 ESP32-S3 actifs + 1 ESP32-S3 de secours** exécutant un binaire unique).

#### 1. Vision Métier : Faire de chaque Tour un Équipement de 1ᵉʳ Rang dans Domoticz
Plutôt que de laisser les ESP32-S3 invisibles sous forme de simples ponts transparents, chaque `SEMControlTower` est exposée et pilotable directement dans Domoticz (créée automatiquement si `MQTT Auto-Discovery` est retenu) :

* **A. Télémétrie & Supervision d'une Tour dans Domoticz :**
  1. **État de Vie (`Online` / `Offline` immédiat via MQTT *Last Will & Testament*) :** Permet de distinguer en 1 seconde la chute d'un ESP32 (alim USB / Wi-Fi) d'une disjonction électrique d'un groupe de prises, et de déclencher une alerte Domoticz dédiée.
  2. **Météo Radio & Charge Piste :** `RSSI Wi-Fi (dBm)` de l'ESP32, taux d'occupation de la piste BLE (`%`), nombre de prises gérées `Actives / Muettes`.
  3. **Santé Système Longue Durée (`Free Heap` en Ko & Uptime) :** Courbe Domoticz prouvant visuellement l'absence totale de fuite mémoire ou de fragmentation sur plusieurs mois.
  4. **Bandeau Texte Radar (`Text Sensor`) :** Synthèse lisible d'un coup d'œil dans Domoticz (ex. `"Escadrille: 5/5 OK | 🎯 1 cible SEM6000 non assignée: a3:00:00:xx:xx:xx (HW 3.0, -68 dBm)"`).

* **B. Commandes Opérateur d'une Tour depuis Domoticz (`Selector Switch`) :**
  1. **`Nominal`** : Scrutation normale du secteur assigné.
  2. **`Pause Maintenance Smartphone (TTL auto-expirant 15 min)`** : Libère 100 % de la piste GATT pendant 15 minutes pour permettre à l'utilisateur d'interroger une prise (en PIN `0000`) avec l'application mobile Voltcraft sans conflit de canal BLE, avec retour automatique en `Nominal` à expiration du TTL.
  3. **`Scan / Inventaire Radar`** : Rafraîchit immédiatement le rapport complet des cibles vues et de leurs `RSSI` sur MQTT et dans le bandeau texte Domoticz.
  4. **`Veille / Réserve (Cold-Warm Standby)`** : Mode nominal du 3ᵉ ESP32 de secours lorsqu'il est sous tension (Radar passif actif à `0 % TX`, prêt à reprendre un secteur à chaud, zéro connexion GATT engagée).
  5. **`Reboot Tour`** : Redémarrage propre à distance (`ESP.restart()`).

* **C. Frontière ergonomique assumée :**
  * Domoticz porte 100 % de la supervision visuelle et des commandes par états/boutons.
  * La saisie textuelle libre (déclaration initiale d'une adresse MAC `"94:a9:a8:..."` dans le manifeste du parc) reste opérée côté MQTT (`Retained` JSON via *MQTT Explorer* ou outil léger dédié).

#### 2. Élasticité du Parc & Réorganisation Autonome (« Une prise de plus, hop ! » / « Tour HS -> Reprise autonome »)
La combinaison **Binaire Unique + Radar Passif croisé sur chaque Tour + États Miroirs `MQTT Retained`** ouvre la voie à un réseau auto-cicatrisant :
1. **Ajout fluide (« Une de plus, hop ») :**
   * Une nouvelle prise SEM6000 branchée n'importe où est immédiatement détectée en passif par les Radars des Tours à portée, chacune publiant le `RSSI (dBm)` auquel elle la reçoit $\rightarrow$ affectation naturelle (assistée ou automatique) à la Tour offrant le meilleur bilan radio.
2. **Failover Autonome sur Chute d'une Tour (`Tour HS -> Réorganisation autonome`) :**
   * Si `tower-1` passe `offline` (LWT MQTT) et le reste au-delà d'un délai de grâce anti-micro-coupure Wi-Fi (ex. `2 à 3 minutes`) :
     * Soit la **`tower-secours`** (si sous tension en veille), soit la **Tour active survivante (`tower-2`)** consulte la matrice de scan passif des prises orphelines de `tower-1` qu'elle capte au-dessus du **plancher d'éligibilité radio de `-90 dBm`** *(validé expérimentalement lors d'`exp_27` le `2026-12-09` : au-dessus de `-90 dBm`, réception continue à `Âge = 0s` > 20 000 trames garantissant la fiabilité GATT ; en dessous de `-90 dBm` [-97 à -100 dBm], réception sporadique impropre au GATT -> signaler la prise comme « Entendue hors portée fiable » sans l'adopter automatiquement)*,
     * Hydrate instantanément leur état exact (`perpetualIndexWh`, `last0400`, `lastH23`, `lastEpoch`, `anomaly`) depuis les topics `sem6000/posts/<post_id>/mirror` (`Retained`),
     * Et **prend automatiquement le relais de leur scrutation** (sans perte d'index ni trou dans Domoticz !), avant de restituer proprement le secteur à `tower-1` lorsque celle-ci revient en ligne !
   * *Garde-fou critique à concevoir le moment venu (Anti-Split-Brain) :* Mécanisme de bail / jeton de propriété dans MQTT (`owner_tower` + `lease_epoch`) garantissant que deux Tours ne scrutent jamais simultanément la même prise lors d'un retour réseau instable.

---

### BKL-008 — Bootstrap « Zéro Config » (UID Matériel Immuable, Double Wi-Fi, `mDNS` Avahi & Lexique Sobre)

* **Statut :** `IMPLÉMENTÉE & INTÉGRÉE SSOT`
* **Contexte Technique à la Date d'Enregistrement (`2026-12-08`) :**
  * `SEM6000Device` : **`v0.4.1`** | `ManagedSEM6000` : **`v0.2.1`** | `SEMControlTower` : **`v0.2.0`** (refactorisée avec le lexique technique sobre).
  * Infrastructure RPi 4 opérationnelle : **`Domoticz v2026.3 (build 18349)`** connecté en local à **`Mosquitto`** (`127.0.0.1:1883`) via **`MQTT Auto Discovery Client Gateway with LAN interface`** + annonce réseau **`avahi-daemon`** (`_sem6000-mqtt._tcp` sur port `1883`).

#### Décisions Architecturales Scellées (Points 1, 2 & 3 du `2026-12-08`)
1. **Standardisation du Lexique Technique (Lisibilité Open-Source) :**
   * Conservation du nom de classe `SEMControlTower`, mais remplacement intégral du vocabulaire imagé interne par les termes standards BLE/systèmes : **Pool de prises gérées** (`ManagedPlugSlot`), **Prises hors pool / non assignées** (`TowerUnassignedPlug`), **Canal BLE** (`BleChannel`), **Session GATT** (`TowerSessionReason`, `gattSessionCount`), **Scan passif BLE** (`startPassiveScan`, écoute passive `0 % TX` type sonar).
2. **Politique de Paramétrage Domoticz vs MQTT :**
   * Pas d'usage généralisé des *Variables Utilisateur* Domoticz (réservées à l'exceptionnel car non poussées nativement sur MQTT sans script `dzVents`).
   * **Réglages opérationnels directs :** exposés via les composants natifs bidirectionnels **`MQTT Auto Discovery`** de Domoticz `v2026.3` (`select` pour les modes, `number` pour les consignes numériques telles que la période de scrutation ou $P_{\max}$).
   * **Configurations riches / structurées :** portées par un topic JSON **`Retained`** par équipement (`sem6000/towers/<uid>/config` et `sem6000/posts/<uid>/config`), lisible/éditable directement sur le broker.
3. **UID Technique Immuable vs Nom Humain Affiché :**
   * Chaque équipement génère automatiquement un identifiant technique unique invariant dérivé du matériel (ex. `sem_tower_XXXXXX` depuis l'eFuse MAC de l'ESP32-S3).
   * Au **bootstrap initial**, cet UID sert de nom affichable par défaut dans Domoticz (`SEMControlTower [XXXXXX]`). Dès qu'un `friendly_name` (ex. `"Tour Bureau"`) est fourni dans `config`, l'étiquette humaine remplace le nom affiché tandis que l'UID reste la **clé interne permanente (`unique_id`)**, préservant l'historique Domoticz à travers tout renommage.
4. **Résilience Réseau (Double Wi-Fi NVS + Auto-Découverte Broker `mDNS`) :**
   * **Double couple Wi-Fi (`Primaire` + `Secondaire`)** persisté en NVS locale et sélectionnable par scan rapide au boot ; modifiable à distance via `config` (permettant de pré-charger une nouvelle Box ou une rotation de mot de passe Wi-Fi sans accès USB, sans jamais republier les secrets en clair).
   * **Découverte sans IP codée en dur :** Résolution `mDNS / DNS-SD` (`_sem6000-mqtt._tcp`) vers `avahi-daemon` sur le RPi 4, doublée d'un cache NVS (`last_mqtt_ip`) en repli.

---

### BKL-009 — Sélection Multi-Interfaces du Serveur MQTT (`Ethernet` vs `Wi-Fi`), Portabilité & Bascule `SEMControlTower`

* **Statut :** `IMPLÉMENTÉE & INTÉGRÉE SSOT` *(Livré le `2026-12-31` dans `SEMTowerMqttNode v0.2.8` & `Console Web v0.2.8` via la Piste B zéro-modification Linux : politique `sem6000/policies/network` auto-dérivée de `SEM_MQTT_HOSTS` hors loopback, sonde TCP LWIP non bloquante `750-800 ms`, bascule à chaud sans reboot vers l'interface Ethernet Primaire `.38`, failover `25 s` vers le Wi-Fi Secours `.58`, failback automatique `5 min`, plus respect effectif du délai de grâce `tower_offline_failover_sec = 180 s` dans `SEMNetworkController`. Validé sur 24h via les sondes `BKL-013` le `2027-01-01` : `mqtt_disconnects = 0` et `wifi_disconnects = 0` sur les 3 Tours.)*
* **Contexte Technique à la Date d'Enregistrement (`2026-12-09`) :**
  * `SEM6000Device` : **`v0.4.1`** | `ManagedSEM6000` : **`v0.2.1`** | `SEMControlTower` : **`v0.2.0`** | `SEMTowerMqttNode` : **`v0.1.0`** (client `<mqtt_client.h>` et résolution `<mdns.h>` natifs ESP-IDF, validés en endurance 46 min dans `exp_27` avec `Heap libre = 141.0 Ko` strictement stable sur >107 000 trames BLE).
  * Serveur hôte actuel : **Raspberry Pi 4** sous Raspberry Pi OS (*Bookworm*, `NetworkManager` actif), raccordé simultanément au même sous-réseau LAN `192.168.2.0/24` par **Ethernet Gigabit (`eth0 = .38`)** et par **Wi-Fi (`wlan0 = .58`, éloigné de la box)**, hébergeant `Mosquitto` (`0.0.0.0:1883`), `avahi-daemon` et `Domoticz v2026.3 (build 18349)`.

#### 1. Constat Terrain & Problématique (`exp_27` du `2026-12-09`)
* Par défaut, `avahi-daemon` annonce `_sem6000-mqtt._tcp` sur toutes les interfaces actives du RPi 4 (IPv4 et IPv6, `eth0` et `wlan0`).
* Dans `SEMTowerMqttNode v0.1.0`, `discoverMqttBrokerMdns()` retient la **première adresse IPv4 non nulle** rencontrée dans la réponse `mdns_query_ptr()`. Lors du test `exp_27`, la Tour a ainsi accroché `192.168.2.58:1883` (`wlan0`).
* **Impact physique :** Bien que la liaison fonctionne, le flux emprunte un **double saut Wi-Fi** (`Tour -> Wi-Fi -> Box -> Wi-Fi lointain -> RPi 4`) au lieu du chemin optimal (`Tour -> Wi-Fi -> Box -> Ethernet Gigabit .38 -> RPi 4`), tout en souhaitant **conserver le Wi-Fi `.58` en second choix de secours** si le câble RJ45 du RPi 4 venait à être débranché.

#### 2. Pistes Techniques Explorées en Séance
1. **Piste A — Enrichissement DNS-SD côté hôte + Sonde TCP côté Tour :**
   * Restreindre le service Avahi à `protocol="ipv4"` et publier l'ordre de préférence via des enregistrements standards `<txt-record>` (`pref_ip=@IP(eth0)`, `backup_ip=@IP(wlan0)`), générés dynamiquement par un hook `NetworkManager-dispatcher`, complétés par un réglage noyau Linux anti-*ARP Flux* (`arp_ignore=1`, `arp_announce=2`).
   * Côté `SEMTowerMqttNode`, trier les candidats (`pref_ip`, puis `backup_ip` / enregistrements `A`), tester l'ouverture TCP `:1883` (`timeout ~800 ms`), basculer automatiquement sur le second choix en cas de perte prolongée (`> 30 s`, *Failover*), et revenir périodiquement sur `pref_ip` lorsqu'elle redevient joignable (*Failback*).
2. **Piste B — Approches Alternatives Non-Intrusives pour l'OS Hôte (à étudier pour la portabilité) :**
   * Permettre de surcharger optionnellement dans la configuration MQTT/NVS des Tours une liste ordonnée `broker_hosts: ["192.168.2.38", "192.168.2.58"]` issue d'un message de configuration global du parc (`sem6000/network/config` Retained), **zéro modification Linux requise** sur le serveur !
   * Ou évaluer côté ESP32 toutes les adresses IPv4 `A` retournées par `mdns_query_ptr()` sans toucher à l'OS hôte.

#### 3. Motifs du Report Volontaire & Critères à Vérifier Avant Implémentation
* **Priorité mesurée :** Optimisation non bloquante (le canal MQTT actuel est stable à 100 % pour qualifier fonctionnellement la Tour et les prises).
* **Maîtrise opérationnelle & Réversibilité Linux :** Éviter d'empiler à la hâte des configurations système bas niveau (`sysctl` ARP, scripts root dans `/etc/NetworkManager/dispatcher.d/`) dont la maintenance, le diagnostic ou la désinstallation propre ne seraient pas triviaux.
* **Portabilité multi-utilisateurs / multi-matériels :** Avant de trancher, vérifier le comportement sur des hébergements variés de Mosquitto/Domoticz (noms d'interfaces Linux prédictibles `end0` / `enp3s0` / `wlan0`, conteneurs Docker en mode `bridge` ou `host`, NAS Synology/QNAP, VM Proxmox/Freebox, serveur monocarte Ethernet seul).

---

### BKL-010 — Console Web `SEMNetworkController` & Gouvernance MQTT à 4 Piliers

* **Statut :** `IMPLÉMENTÉE (Jalons 1–3 en Production sur Raspberry Pi 4, v0.2.5)` *(Reste du Jalon 4 : arbitrage `HOLD_DOMOTICZ`)*
* **Contexte Technique à la Date d'Enregistrement (`2026-12-15`) :**
  * `SEM6000Device v0.4.1` | `ManagedSEM6000 v0.2.1` | `SEMControlTower v0.2.0` | `SEMTowerMqttNode v0.1.1` (en fonctionnement continu stable depuis 5 jours sur `SEMTower ETAGE`).
  * Spécification complète consignée dans `docs/web_console_architecture.md`.

#### Synthèse des Décisions Architecturales Validées
1. **Console Web métier autonome (`webapp/`, Python `FastAPI` + `paho-mqtt` + `SQLite` + Frontend ES6 « Zéro-Build »)** connectée à Mosquitto comme source de vérité temps réel, laissant Domoticz épuré (dédié aux usages domotiques : kWh, Watts, ON/OFF).
2. **Séparation explicite des 4 Piliers :** État Observé (`passive_scan` / `radio_matrix`), Politiques de l'administrateur (`policies/global`), Recommandations explicables (`recommendations/<id>`) et Décisions traçables & réversibles (`decisions/assignments/<plug_uid>`).
3. **Paramétrage matériel interne des prises (`hardware_config`) :** Pilotage de l'anneau LED (`setLedRing`), de $P_{\max}$ et de la politique tarifaire avec défaut adapté à la réforme française à 2 plages HC (**option Heures Creuses désactivée par défaut + tarif pivot `0,10 €/kWh`**).
4. **Trajectoire en 4 Jalons :** Jalon 1 (Matrice Sonar + Flotte & Paramétrage Tours + Socle Politiques), Jalon 2 (Affectation GATT dynamique & Handover atomique en 3 temps), Jalon 3 (Recommandations explicables & Rollback), Jalon 4 (Autonomie graduée `AUTO_EXECUTE` & Arbitrage `HOLD_DOMOTICZ`).

---

### BKL-011 — Import Rétroactif des Historiques Excel Historiques dans Domoticz (`SQLite`)

* **Statut :** `IDÉE EN MATURATION / NON PRIORITAIRE`
* **Contexte Technique à la Date d'Enregistrement (`2026-12-16`) :**
  * `SEM6000Device v0.4.1` | `ManagedSEM6000 v0.2.2` | `SEMControlTower v0.3.0` | `SEMTowerMqttNode v0.2.0` | `Console Web v0.2.0`.
  * Domoticz `v2026.3 (build 18349)` (première prise *Théoule* enrôlée et opérationnelle).

#### Besoin & Pistes Techniques à Vérifier
* **Contexte utilisateur :** Avant la mise en place de la passerelle `GatewaySEM6000`, le suivi des 10 prises SEM6000 était effectué manuellement via l'application constructeur, avec un relevé mensuel consolidé dans un fichier Excel (1 entrée/mois/prise sur plusieurs années).
* **Objectif :** Pouvoir réinjecter proprement ces consommations mensuelles historiques des dernières années dans la base SQLite de Domoticz (`Meter_Calendar` / tables long terme) afin de retrouver la continuité pluriannuelle dans les graphiques Domoticz sans raccorder artificiellement les anciens index manuels aux nouveaux compteurs perpétuels.
* **Point de vigilance SQLite Domoticz :** Vérifier si les tables calendrier mensuelles/journalières de Domoticz (`Meter_Calendar`) stockent directement des **quantités consommées par jour/mois** (`Value` / `Counter`) ou un couple `(index début, index fin)` nécessitant le cas échéant un décalage d'index négatif en amont de la date d'enrôlement.

---

### BKL-012 — Résorption des Baisses d'Index face à `total_increasing` Domoticz (« Gel Monotone ») & Durcissements RPi 4

* **Statut :** `PARTIELLEMENT IMPLÉMENTÉE` — **Priorité : Normale** *(uniquement pour le point 2 : Pause Maintenance GATT ciblée par prise)* / **Basse** *(points 1 et 4, réévalués le `2027-01-02` : la Tour étant l'unique référence monotone d'index, toute divergence avec Domoticz relèverait d'un bug à éradiquer plutôt que d'un gel monotone de rattrapage, et `repair_theoule_domoticz.py` couvre déjà la chirurgie SQLite ; quant au reverse-proxy HTTPS / ACL Mosquitto, le risque sur LAN domestique résidentiel privé déjà protégé par mot de passe Console et `PIN32` est marginal).*
* **Contexte Technique à la Date d'Enregistrement (`2026-12-23`) :**
  * `SEM6000Device v0.4.1` | `ManagedSEM6000 v0.2.4` | `SEMControlTower v0.3.2` | `SEMTowerMqttNode v0.2.5` | `Console Web v0.2.5` (en service `systemd` `sem6000-web` sur Raspberry Pi 4 avec authentification HTTP Basic et déploiement OTA HTTP à manifeste déterministe).
  * Fait avéré sur `Domoticz v2026.3 (build 18349)` lors de l'incident *Théoule* (`Idx=89`) du `2026-12-23` : les capeurs `MQTT Auto-Discovery` déclarés en `"state_class": "total_increasing"` interprètent toute **diminution** d'index reçue à chaud sur MQTT comme une remise à zéro matérielle du compteur et **additionnent** la nouvelle valeur au précédent maximum (`Max_précédent + Nouvel_index`), provoquant un rebond catastrophique.

#### Points à Arbitrer & Consolider
1. **Politique sur une demande de baisse d'index dans `🎯 Maintenance Compteur` (Approche retenue pour implémentation) :**
   * *Règle d'arbitrage par délai max (`24 h` / `48 h` / `72 h` au choix de l'admin) :* Lors d'une demande de baisse d'index, la Console Web calcule l'écart $\Delta E$ et estime le temps de rattrapage d'après la consommation récente du poste.
   * *Si $\text{temps estimé} \le \text{seuil choisi}$ — « Gel monotone à chaud » :* La Tour descend son index réel interne `perpetual_wh` à la vraie valeur (qui continue de compter en silence), mais maintient un plafond gelé `domoticz_floor_wh` publié à chaque cycle sur MQTT (`state/energy_kwh`) pour garder le capteur Domoticz vert (pas de *Sensor Timeout*) sans faire bouger son compteur jusqu'à résorption complète de la dette.
   * *Si $\text{temps estimé} > \text{seuil choisi}$ — « Mode Script SQLite » :* Blocage de la baisse à chaud et bascule vers la séquence propre `stop domoticz` -> recalage -> `repair_theoule_domoticz.py --auto-tour-wh` (`--clamp` pour un micro-offset ou mode purge par défaut pour un pic) -> `start domoticz`.
   * *Enseignement expérimental scellé le `2026-12-30` (`Théoule`, `Idx=89`, élimination d'un offset résiduel de `+3.248 Wh` $\rightarrow$ `0 Wh`) :* Dans Domoticz `v2026.3`, `MQTTAutoDiscover` (`m_kwh_counter_helper` / `CounterHelper`) ne stocke aucun offset dans `Preferences` ou `UserVariables`, mais entretient une boucle entre `m_CounterOffset` **en RAM** et `DeviceStatus.sValue` **sur disque** (réinitialisant `m_CounterOffset = max(0, sValue_DB - premier_MQTT)` au boot). Il ne faut donc **jamais** tenter de rattraper une avance de Domoticz en augmentant l'index de la Tour *à chaud* (Domoticz additionnerait le delta et garderait son avance), mais exécuter `repair_theoule_domoticz.py --auto-tour-wh --clamp` pendant que Domoticz est arrêté afin d'aligner `DeviceStatus.sValue` en `.000` exact sur la Tour au moment où la RAM de Domoticz repart à vierge.
2. **Pause Maintenance GATT ciblée par prise (évolution proposée) :**
   * Pouvoir mettre en pause GATT (15 min) **une seule prise** au lieu de toute la Tour (les autres prises continuent leur télémétrie normale), avec passage automatique du PIN de cette prise à `0000` pendant la pause puis reverrouillage en `PIN32` à l'expiration.
3. **Arrêt rapide de `sem6000-web` malgré les connexions SSE ouvertes :**
   * Ajouter `--timeout-graceful-shutdown 2` à `uvicorn` dans `webapp/deploy/install_rpi4.sh` afin qu'un `sudo systemctl restart sem6000-web` n'attende pas les `90 s` de `TimeoutStopSec` lorsqu'un navigateur maintient `/api/events` ouvert.
4. **Sécurité Réseau Complémentaire sur Raspberry Pi 4 :**
   * Terminaison **HTTPS** locale par reverse-proxy léger (`Caddy` ou `Nginx` avec certificat auto-signé / CA locale) devant `127.0.0.1:8090` pour chiffrer l'en-tête HTTP Basic sur le Wi-Fi local.
   * Durcissement **Mosquitto** par authentification dédiée et **ACL** (`sem6000/towers/<uid>/...` en écriture restreinte aux Tours, `sem6000/decisions/...` et `cmd/...` réservés au contrôleur Web).

---

### BKL-013 — Observabilité Système, Sondes Déterministes, Réconciliation Domoticz & Bundle Diagnostic JSON

* **Statut :** `IMPLÉMENTÉE & INTÉGRÉE SSOT` *(Livré et validé en production le `2026-12-29` dans `ManagedSEM6000 v0.2.5`, `SEMControlTower v0.3.3`, `SEMTowerMqttNode v0.2.6/v0.2.7` & `Console Web v0.2.7` sur les 3 Tours et les 10 prises SEM6000 : a immédiatement débusqué et résolu le dépassement de pile `loopTask` de 8 Ko lors des rafales initiales `MQTT Retained`, désormais stabilisé avec `12,7 Ko` de marge libre sur pile `16 Ko`, et confirmé la parité SQLite Domoticz via `/dev/shm` + `CAP_DAC_READ_SEARCH` à `6 OK / 0 WARN / 0 ALERT`)*
* **Contexte Technique à la Date d'Enregistrement (`2026-12-24`) :**
  * `SEM6000Device v0.4.1` | `ManagedSEM6000 v0.2.4` | `SEMControlTower v0.3.2` | `SEMTowerMqttNode v0.2.5` | `Console Web v0.2.5`.
  * Parc en production : **3 Tours ESP32-S3** déployées + démon `sem6000-web` (`systemd`) et `Domoticz v2026.3 (build 18349)` sur **Raspberry Pi 4**.
  * Philosophie inspirée de la vue *System / Raw API* de *SixBack* (ESP32-S3), adaptée aux exigences métrologiques et radio BLE/GATT de `GatewaySEM6000`.

#### 1. Objectif Métier & Ingénierie
Substituer à la vérification visuelle ponctuelle un **système de sondes objectives, d'invariants déterministes et d'historisation légère** couvrant l'intégralité de la chaîne (**Tours ESP32-S3 $\rightarrow$ Sessions BLE GATT $\rightarrow$ Bus MQTT $\rightarrow$ Hôte RPi 4 $\rightarrow$ Base SQLite Domoticz**), interrogeable à tout instant via une interface synthétique et un **bundle JSON brut unique** pour audit assisté régulier.

#### 2. Périmètre Retenu des 4 Familles de Sondes
1. **Sondes Firmware ESP32-S3 (« Boîte Noire » Matérielle & Système — par Tour, zéro `Arduino String`) :**
   * **Boot & Stabilité (`NVS`, 1 écriture au démarrage) :** `boot_count`, `crash_count` (incrémenté si `esp_reset_reason()` anormal : `PANIC`, `TASK_WDT`, `INT_WDT`, `BROWNOUT`), `last_reset_reason`, `last_crash_reason`.
   * **Santé Mémoire & Anti-Fragmentation :** `heap_free_b`, `heap_min_free_b` (plancher historique atteint depuis le boot), `heap_largest_block_b` (`heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL)` -> calcul du taux de fragmentation SRAM), `psram_free_b`.
   * **Continuité Réseau :** `wifi_disconnects`, `mqtt_disconnects`, statut de synchronisation `NTP`.
2. **Sondes Radio BLE GATT & Déterminisme Couche 2 (par Prise gérée + agrégat Tour) :**
   * **Fiabilité réelle des sessions GATT :** `gatt_ok`, `gatt_fail_connect`, `gatt_fail_auth`, `gatt_fail_cmd`, `consec_failures` (indispensable pour qualifier objectivement les liaisons limites à `-90..-95 dBm`).
   * **Coût d'occupation radio :** durées de session `last_dur_ms`, `avg_dur_ms`, `max_dur_ms`.
   * **Traçabilité algorithmique :** compteur de reports `ZONE_GRISE` (protection des bascules d'heure pile), compteur de rattrapages post-absence `RÉGIME B2`, et `max_single_delta_wh` (plus grand incrément unitaire observé sur un cycle).
3. **Sondes Hôte Raspberry Pi 4 & Démon `sem6000-web` :**
   * Température SoC (°C), registre matériel d'alimentation/throttling (`vcgencmd get_throttled` : détection de sous-tension présente ou passée), espace disque libre SD, RAM libre, taille de `sem_network.db` et `domoticz.db`, uptime du service Python et reconnexions Mosquitto.
4. **Sonde de Réconciliation Croisée `Tours <-> MQTT <-> Domoticz SQLite` :**
   * Lecture périodique (toutes les 30 min + à la demande) **strictement en mode `ro` (read-only)** de `domoticz.db` sur le RPi 4 pour chaque prise `MANAGED` :
     * Présence de l'`Idx` Domoticz et fraîcheur de `LastUpdate` (détection proactive de tout *Sensor Timeout* rouge),
     * Parité d'index `|CounterWh_Domoticz - PerpetualWh_Tour| <= tolérance`,
     * Cohérence mathématique de la journée en cours (`Min_00h00 + Usage_Jour == Counter_Actuel`).

#### 3. Historisation Sobre, Moteur d'Invariants & Export Diagnostic
* **Historisation horaire légère (`health_snapshots` dans `sem_network.db`) :** 1 point consolidé par heure, rétention 90 jours (< 2 Mo sur disque, préservation maximale de la carte SD).
* **Moteur d'Invariants (`OK` / `WARN` / `ALERT`) :** évaluation automatique de règles explicites (*Zéro crash inattendu*, *Zéro dérive/fragmentation Heap*, *Taux succès GATT*, *Santé thermique/alim RPi 4*, *Parité exacte des compteurs Domoticz*).
* **Vue Console Web `🩺 Santé & Sondes` + Endpoint `/api/diagnostics/bundle` (`▶ Show raw JSON`) + Script local `tools\fetch_diag.ps1` :** permet en 1 clic ou 1 commande de rapatrier l'état complet et l'historique de santé du système pour analyse approfondie en session.

---

### BKL-014 — Coffre-Fort d'État `MQTT Retained`, Sauvegardes Jumelles Domoticz (`hourly / daily / monthly`) & Restauration Catastrophe 1-Clic

* **Statut :** `IMPLÉMENTÉE & INTÉGRÉE` *(Livré et validé en production sur le Raspberry Pi 4 le `2027-01-01` dans **`Console Web v0.2.9`** — `webapp/vault.py`, `webapp/controller.py`, `webapp/diagnostics.py`, `webapp/app.py` & UI Web : coffre-fort atomique `~/sem6000-backups/{latest.json, hourly/, daily/, monthly/}`, ombre portée Domoticz à fenêtre stricte `<= 60 s` en `ZONE_GRISE` validée à `18:00`, scellement `SHA-256`, bouclier « Broker Mosquitto Vierge » et restauration à 2 modes avec protection anti-rebond `total_increasing`)*
* **Contexte Technique à la Date d'Enregistrement (`2026-12-31`) :**
  * `SEM6000Device v0.4.1` | `ManagedSEM6000 v0.2.5` | `SEMControlTower v0.3.3` | `SEMTowerMqttNode v0.2.8` | `Console Web v0.2.8`.
  * Parc en production : **3 Tours ESP32-S3** connectées en Ethernet Primaire (`192.168.2.38:1883`) + **10 prises SEM6000** (`10/10` alignées à `0 Wh` d'écart avec `Domoticz v2026.3`).
  * Infrastructure de sauvegarde existante sur le Raspberry Pi 4 (SSD USB PNY PRO ELITE 250 Go) :
    * Sauvegardes rotatives natives de Domoticz activées dans `~/domoticz/backups/{hourly,daily,monthly}/` (`backup-hour-XX-morbret.db`, `backup-day-DD-morbret.db` avec purge des jours `29..31` sur mois courts, `backup-month-MM-morbret.db` généré le `01` de chaque mois à `00:00`).
    * Tâche `cron` existante toutes les 30 minutes (à **`H:30`**) externalisant `~/domoticz/backups/` — prête à embarquer conjointement `~/sem6000-backups/`.

#### 1. Problème Métier & Point Unique de Fragilité Identifié
Toute la « mémoire administrative et métrologique centrale » du parc (`plug_registry` des 10 noms humains et profils, `decisions/assignments` et `assigned_pool` des 3 Tours, consignes matérielles `hardware_config` LED/$P_{\max}$/Tarif, politiques `global` / `network` / `observability`, empreinte `park_pin_tag` et les 10 `energy_mirrors`) réside aujourd'hui dans la persistance interne des messages `Retained` de **Mosquitto** (`/var/lib/mosquitto/mosquitto.db`).
* En cas de perte ou corruption de `mosquitto.db`, d'écrasement de `mosquitto.conf` (`persistence false`), de migration matérielle vers un nouveau Raspberry Pi, ou de nécessité de restaurer une sauvegarde antérieure de `domoticz.db` (*Point-in-Time Recovery*), il est critique de pouvoir **retrouver un couple `(Domoticz, GatewaySEM6000)` 100 % synchrone et cohérent** sans devoir réaffecter le parc à la main ni subir de sauts d'index `total_increasing`.

#### 2. Architecture Retenue : « Jumeaux Miroirs `hourly / daily / monthly` » en `ZONE_GRISE`

1. **Convergence temporelle naturelle avec la `ZONE_GRISE` (`HH:58:30` $\rightarrow$ `HH:00:30`) :**
   * À chaque heure pile (`HH:00:00`), instant précis où Domoticz génère ses sauvegardes `hourly`, `daily` (`00:00`) et `monthly` (`01` du mois à `00:00`), les 3 Tours sont déjà en `ZONE_GRISE` et gèlent toute publication d'index Wh : **les compteurs Tours et Domoticz sont strictement au repos (`0 Wh` en transit)**.

2. **Arborescence miroir dans `~/sem6000-backups/` (< 1 Mo total sur SSD, collectée à `H:30` par le `cron` utilisateur) :**
   * `~/sem6000-backups/hourly/backup-hour-XX-sem6000.json`
   * `~/sem6000-backups/daily/backup-day-DD-sem6000.json` *(avec purge identique des jours hors calendrier sur les mois de 28, 29 ou 30 jours)*
   * `~/sem6000-backups/monthly/backup-month-MM-sem6000.json`
   * `~/sem6000-backups/latest.json` *(écriture atomique `.tmp` $\rightarrow$ `os.replace` à chaque modification de gouvernance/configuration en cours d'heure, plus export/import manuel depuis le navigateur).*

3. **Déclenchement en « Ombre Portée » des fichiers Domoticz (avec repli horloge autonome) :**
   * Grâce à `CAP_DAC_READ_SEARCH`, `sem6000-web` surveille le `mtime` des fichiers créés/rafraîchis par Domoticz dans `~/domoticz/backups/{hourly,daily,monthly}/` : dès que Domoticz écrit un slot (`hour-XX`, `day-DD`, `month-MM`) ou nettoie un jour de mois court, `sem6000-web` génère immédiatement le JSON jumeau correspondant et réplique le même nettoyage.
   * Si `~/domoticz/backups/` est absent (installation distante), un ordonnanceur horaire/journalier/mensuel interne prend automatiquement le relais à `HH:00:05`.

4. **Scellement d'appariement anti-erreur (`domoticz_twin`) & 2 Modes de Restauration Sûrs :**
   * Chaque JSON scelle deux compartiments séparés (**1. Configuration & Gouvernance** vs **2. État Métrologique `energy_mirrors`**) ainsi que la carte d'identité exacte du backup Domoticz jumeau (`domoticz_twin`: chemin relatif, date ISO complète, taille octets, et photo des 10 index `DeviceStatus.sValue` de Domoticz à cet instant) + somme de contrôle SHA-256.
   * **Protection anti-écrasement sur « Broker Vierge » au boot :** si `sem6000-web` démarre face à un Mosquitto vide (`0` prise dans `registry`/`decisions`) alors que `~/sem6000-backups/latest.json` contient un parc géré, le contrôleur **s'interdit de publier des `assigned_pool` vides** (qui désenrôleraient les Tours) et affiche une bannière d'alerte proposant la restauration en 1 clic.
   * **Deux modes explicites à la restauration dans la Console Web :**
     1. **Mode « Configuration & Affectations seules » (sûr à chaud sur toute archive ancienne) :** restaure noms, affectations aux Tours, profils, consignes matérielles LED/$P_{\max}$/Tarif et politiques, **sans jamais abaisser les index Wh actuels** (`max(live_wh, backup_wh)`).
     2. **Mode « Restauration Catastrophe Coordonnée (Config + Index Wh) » :** vérifie la concordance de date et d'index avec le fichier `.db` Domoticz restauré (impossible de croiser par erreur le `day-15` de deux mois différents) et réhydrate intégralement Mosquitto + les Tours.

---

### BKL-015 — Sentinelle Santé Froid Auto-Apprenante (`PROFIL_FROID`), Protection Relais & Widget d'Alerte Domoticz

* **Statut :** `PRÊTE À SPÉCIFIER / CODER` *(Validée le `2026-12-31`)*
* **Contexte Technique à la Date d'Enregistrement (`2026-12-31`) :**
  * `SEM6000Device v0.4.1` | `ManagedSEM6000 v0.2.5` | `SEMControlTower v0.3.3` | `SEMTowerMqttNode v0.2.8` | `Console Web v0.2.8`.
  * Parc cible : **2 congélateurs domestiques aux signatures thermiques/électriques distinctes** :
    1. **Congélateur cuisine** (`sem_plug_94a9a818dbfd`, `Idx=103`, déjà en production sur `SEMTower GARAGE`) : signature réelle mesurée avec cycles compresseur réguliers à **`~85–95 W`** (`~0,9–1,1 kWh/j`) + **pointes de dégivrage automatique *No-Frost* à `~250 W`** toutes les ~24–30 h suivies d'une pause d'égouttage à `0 W` et d'un rattrapage thermique plus long.
    2. **Congélateur cave** (poste distant hors passage quotidien, qui sera équipé en recyclant/renommant une prise existante du parc telle que *Vélo* ou *Théoule*, soumise aux variations saisonnières été/hiver de la température ambiante de la cave).

#### 1. Objectif Métier
Assurer une surveillance autonome, sans faux positifs et zéro-réglage fastidieux de tous les postes affectés au profil **`FROID` (`PROFIL_FROID`)**, afin de prévenir toute perte alimentaire (porte mal refermée, disjonction, relais coupé par erreur, panne compresseur/thermostat ou dérive lente d'isolation/fluide).

#### 2. Les 5 Piliers Retenus

1. **Auto-Apprentissage Individuel par Congélateur (`48–72 h` glissants + réinitialisation au changement de poste) :**
   * Caractérisation automatique à partir du flux `state/telemetry` de chaque prise `FROID` : puissance nominale compresseur $P_{\text{comp}}$, détection automatique de la présence ou non de cycles de dégivrage *No-Frost* ($P_{\text{defrost}} \gg P_{\text{comp}}$, ex. `~250 W`) pour immuniser la pause d'égouttage et la relance post-dégivrage contre les fausses alertes, médiane et percentiles des durées `T_on` / `T_off`, et rapport cyclique glissant (`Duty-Cycle %` sur `24 h` / `7 j`) s'adaptant progressivement aux saisons (cave été/hiver).
   * *Recyclage propre d'une prise existante (ex. Théoule ou Vélo $\rightarrow$ Congélateur cave) :* le passage d'une prise au profil `FROID` (ou un bouton « Réinitialiser l'apprentissage Froid ») repart sur une base d'apprentissage vierge afin de ne jamais mélanger l'ancien profil du poste précédent (ex. bouilloire `2000 W`) avec le nouveau congélateur.

2. **Détection Déterministe des 4 Modes de Défaillance :**
   * 🚨 **Critique 1 — Coupure d'alimentation / Relais `OFF` / Silence radio BLE :** alerte rapide si une prise `FROID` devient muette au-delà de `15–20 min` ou si son relais physique passe à `OFF`.
   * 🚨 **Critique 2 — Panne de production de froid (`0 W` prolongé) :** puissance restée sous le seuil compresseur (`< 10 W`) au-delà de $K \times T_{\text{off habituel}}$ (hors fenêtre post-dégivrage *No-Frost*) $\rightarrow$ thermostat HS, relais/klixon compresseur défaillant.
   * ⚠️ **Avertissement / Alerte 3 — Marche continue anormale (Porte entrouverte / Fuite / Givrage) :** compresseur actif sans interruption au-delà de $K \times T_{\text{on habituel}}$, avec bouton/temporisation **« Mode Courses / Super-Frost »** (ex. suspension d'alerte `4–6 h` auto-expirante lors d'un chargement important).
   * 📈 **Maintenance Préventive 4 — Dérive lente sur 7 / 30 jours :** dérive anormale du *Duty-Cycle* ou de la consommation journalière (joint fatigué, condenseur encrassé) ou disparition des cycles *No-Frost* attendus.

3. **Verrouillage « Relais Protégé Froid » (Anti-extinction accidentelle) :**
   * Sur toute prise `FROID`, protection dans la Console Web contre tout clic `OFF` involontaire (confirmation dédiée), et surveillance active côté contrôleur : si un ordre `OFF` accidentel survient depuis Domoticz/mobile, levée d'alerte immédiate (et option de ré-enclenchement automatique de sauvegarde `Auto-Restore ON` configurable par l'admin).

4. **Intégration Native Domoticz (`MQTT Auto-Discovery` — Capteur `Alert` par congélateur) :**
   * Exposition automatique dans Domoticz d'un dispositif d'alerte dédié par congélateur (`Niveau 1 Vert : Nominal` / `2 Jaune : Surveillance ou Super-Frost` / `3 Orange : Marche continue - vérifier porte` / `4 Rouge : Panne Froid ou Coupure`) affichant en clair la synthèse temps réel (ex. `"Nominal · Duty 41% (ON 21m / OFF 30m)"`), directement exploitable par le système de notifications natif de Domoticz (Email, Telegram, Push).

5. **Vue synthétique dans la Console Web :**
   * Encart Santé Froid sur la fiche de chaque prise `FROID` et intégration aux invariants de l'onglet `🩺 Santé & Sondes`.







