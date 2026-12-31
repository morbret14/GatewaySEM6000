# Architecture & Spécifications du Protocole — Passerelle Domoticz SEM6000

Ce document consigne l'état de l'art des connaissances acquises par rétro-ingénierie sur les prises connectées **Voltcraft SEM6000-FR** — couvrant les **deux générations matérielles coexistant dans le parc (`Hardware v2.0 / Firmware v1.24` et `Hardware v3.0 / Firmware v1.30`)** — et définit l'architecture logicielle de la passerelle **ESP32-S3** sous **PlatformIO / Framework Arduino**.

---

## 1. Environnement Matériel & Logiciel

* **Microcontrôleur :** ESP32-S3 (Flash 16 Mo, PSRAM OPI, USB CDC actif au démarrage).
* **Environnement de développement :** PlatformIO Core (VS Code / Google Antigravity) — Framework Arduino.
* **Pile Bluetooth Low Energy :** `h2zero/NimBLE-Arduino` verrouillée en version **`2.5.2`**.
* **Cible Domotique :** Domoticz (hébergé sur Raspberry Pi 4) via API HTTP/JSON ou MQTT.

### Configuration `platformio.ini` de référence

    [env:esp32-s3-devkitc-1]
    platform = espressif32
    board = esp32-s3-devkitc-1
    framework = arduino

    board_build.arduino.memory_type = qio_opi
    board_build.flash_mode = qio
    board_build.partitions = app3M_fat9M_16MB.csv
    board_upload.flash_size = 16MB

    build_flags = 
        -DBOARD_HAS_PSRAM
        -DARDUINO_USB_MODE=1
        -DARDUINO_USB_CDC_ON_BOOT=1

    lib_deps = 
        h2zero/NimBLE-Arduino @ ^2.5.2

    monitor_speed = 115200

---

## 2. Rétro-ingénierie du Protocole BLE (Voltcraft SEM6000)

### 2.1 Authentification (`authenticate32`)
* L'accès aux commandes d'état, de télémétrie complète et d'historiques nécessite l'envoi d'un code PIN sur 32 bits (valeur par défaut : `(uint32_t)0x00000000`).
* **Note C++ :** Toujours typer explicitement le paramètre `(uint32_t)0x00000000` lors de l'appel à `authenticate32()` pour éviter toute ambiguïté de surcharge avec `const uint8_t*`.

### 2.2 Caractéristique `FFF2` (`HW 2.0` uniquement — Non retenue en Couche 2)
Présente uniquement sur `Hardware 2.0` (supprimée sur `Hardware 3.0`), accessible en lecture directe (`READ`) sans authentification préalable, cette caractéristique retourne une trame brute de **4 octets** (`uint8_t[4]`) dont les deux mots de 16 bits sont exprimés en **milliampères (mA)** :

* **Octets `[0..1]` (`uint16_t` Big-Endian) — Courant maximal admissible ($I_{\max}$) :**
  * **En régime synchronisé :** Seuil de courant de surcharge en **mA**, recalculé dynamiquement à partir de $P_{\max}$ et de la tension secteur $U$ :
    $$I_{\max}\text{ (mA)} = \frac{P_{\max}\text{ (W)}}{U\text{ (V)}} \times 1000$$
    *(Ex. `0x14C6` = $5318\text{ mA}$ pour $P_{\max} = 1234\text{ W}$ sous $232\text{ V}$ ; `0x3F0C` = $16\,140\text{ mA}$ pour $P_{\max} = 3680\text{ W}$ sous $228\text{ V}$).*
  * **En état amnésique post-coupure (`exp_25_1` & `exp_25_2`) :** Contrairement à une observation isolée (`0xFFFF` dans `exp_04`), une prise `HW 2.0` configurée au nominal $P_{\max} = 3680\text{ W}$ et en amnésie avérée (anneau LED clignotant bleu) retourne de façon reproductible la constante par défaut **`0x41A0` (`16 800 mA`)** et **non `0xFFFF`**.
* **Octets `[2..3]` (`uint16_t` Big-Endian) — Courant instantané mesuré ($I_{\text{mesuré}}$) en mA.**

> [!NOTE]
> **Décision architecturale :** `0xFFF2` étant absente sur `HW 3.0` et sa valeur `0xFFFF` n'étant pas garantie en amnésie sur `HW 2.0`, la Couche 2 (`ManagedSEM6000`) **n'utilise plus `0xFFF2`**, s'appuyant exclusivement sur `0x0400` et `0x1000` communs aux deux générations.

### 2.3 Télémétrie Instantanée (`0x0400`)
* Fournit en temps réel : état du relais (`ON/OFF`), puissance active (W), tension (V), intensité (mA) et facteur de puissance.
* **Invariance des octets 13 et 14 (Zone 1) :** Restent invariablement à `[0x00 0x00]` en toutes circonstances (à vide, sous forte charge, à l'approche de la coupure, en dépassement et après disjonction matérielle). Ils ne fournissent aucun préavis ni statut de surcharge (cf. Section 2.5 §10).
* **Absence d'index perpétuel natif :** Sur Hardware v2.0, les octets 15 à 18 (`totalKwhWh`) restent figés à `[0x00 0x00 0x00 0x00]`. La prise ne maintient aucun index global survivant aux cycles glissants ou coupures secteur.

### 2.4 Registres d'Historiques (`0x0A00`, `0x0B00`, `0x0C00`)
Validés par croisement entre captures BLE et exports CSV de l'application constructeur. **Les trois tableaux suivent strictement la même logique d'indexation chronologique :** le dernier index représente toujours la période en cours, et décrémenter l'index de N permet de remonter de N périodes dans le passé.

| Registre | Méthode `SEM6000Device` | Type & Taille | Période en cours (Présent) | Période précédente (N-1) | Cinématique de mise à jour |
| :--- | :--- | :--- | :--- | :--- | :--- |
| **Horaire (`0x0A00`)** | `requestDayHistory` | `uint16_t[24]` (2 octets/slot) | **Slot `[23]`** | Slot `[22]` (H-1) | S'incrémente en continu (Wh). À chaque heure pile (`HH:00:00`), décale vers la gauche et repart à `0`. |
| **Journalier (`0x0B00`)** | `requestMonthHistory` | `uint32_t[30]` (4 octets/slot) | **Slot `[29]`** | Slot `[28]` (Hier) | Mis à jour **à chaque heure pile (`HH:00:00`)** par addition de l'heure qui vient de se fermer. |
| **Mensuel (`0x0C00`)** | `requestYearHistory` | `uint32_t[12]` (4 octets/slot) | **Slot `[11]`** | Slot `[10]` (M-1) | Mis à jour **à chaque heure pile (`HH:00:00`)** par addition de l'heure qui vient de se fermer. |

#### Structure Quadri-Octets des Historiques Journaliers et Mensuels (`0x0B00` & `0x0C00`)
Chaque tranche historique (jour ou mois) est encodée sur **4 octets bruts `[B0, B1, B2, B3]`** :
* **Octets `[B0, B1, B2]` (24 bits Big-Endian) — Énergie Totale (Wh) :**
  $$E_{\text{total}} = (B_0 \ll 16) \mid (B_1 \ll 8) \mid B_2$$
  C'est cette valeur que la méthode `SEM6000Device::requestMonthHistory()` et `requestYearHistory()` extrait directement.
* **Octet `B3` (8 bits non signé) — Ratio d'Heures Creuses (0 à 100 %) :**
  * `B3` représente formellement le **pourcentage d'énergie consommé durant le créneau Heures Creuses (HC)** de la période considérée ($0 \le B_3 \le 100$).
  * Démontré empiriquement sur banc de test (`exp_08` & `exp_09`) à travers 42 points de mesures sur plusieurs prises (charge purement nocturne de véhicule électrique mesurée à 98-99%, consommations diurnes mixtes à 54-68%, charges exclusivement en heures pleines à 0%).

#### Algorithme de Calcul des Coûts de l'Application Mobile
La prise SEM6000 ne stocke **aucun centime d'euro en mémoire**. C'est l'application smartphone qui calcule dynamiquement à l'affichage les coûts de chaque jour et mois sur la base des tarifs configurés :
$$E_{\text{HC}} = E_{\text{total}} \times \frac{B_3}{100} \quad ; \quad E_{\text{HP}} = E_{\text{total}} \times \left(1 - \frac{B_3}{100}\right)$$
$$\text{Coût (€)} = \frac{E_{\text{HC}} \times P_{\text{HC}} + E_{\text{HP}} \times P_{\text{HP}}}{1000 \times 100}$$
*(où $P_{\text{HC}}$ et $P_{\text{HP}}$ sont les tarifs en centimes d'euro par kWh).*

Ce mécanisme explique pourquoi la modification des tarifs dans l'application mobile recalcule instantanément l'intégralité des coûts affichés sur 30 jours et 12 mois sans aucune écriture en mémoire sur la prise.

### 2.5 Comportement du Firmware : Synchronisation, Heure Pile, Surcharge & Coupure Secteur
Les expérimentations menées sur banc de test réel (`experiments/exp_02` à `exp_07`) ont permis d'établir avec une certitude absolue la cinématique interne du microprogramme du SEM6000 :

#### 1. Changement d'heure (`setDateTime`)
* L'envoi d'une nouvelle heure via `setDateTime()` ne provoque **aucun recalcul ni décalage immédiat** des slots d'historiques.
* Le firmware ne fait pas de différentiel temporel sur la commande reçue : toute énergie consommée continue de s'additionner dans le slot courant `hourlyWh[23]` sans interruption.

#### 2. Cinématique atomique du franchissement d'Heure Pile (`XX:59:59 -> (XX+1):00:00`)
* Le décalage des historiques est asservi **exclusivement au passage matériel de la frontière `59m 59s -> 00m 00s`** du compteur RTC interne.
* À cet instant précis, de manière atomique :
  1. `hourlyWh[23]` (l'heure fermée) glisse vers la gauche dans `hourlyWh[22]` (`H-1`).
  2. `hourlyWh[23]` (la nouvelle heure qui démarre) est réinitialisé à `0 Wh`.
  3. L'énergie de l'heure qui vient de se fermer est ajoutée au cumul du jour en cours : `dailyWh[29] += hourlyWh[22]`.
  4. Cette même valeur est ajoutée au cumul du mois en cours : `monthlyWh[11] += hourlyWh[22]`.

#### 3. Coupure Secteur, Seuil Critique de Micro-Coupure ($\le 400\text{ ms}$), Persistance Flash (`H[0..22]`, `J`, `M`) vs Volatilité RAM (`H[23]`) & État Amnésique (`exp_04`, `exp_05`, `exp_22`, `exp_24`, `exp_25_2`, `exp_25_3`, `exp_25_5`)
* **Seuil critique de micro-coupure secteur, Fin du « mythe du condensateur » & Limite électromécanique du banc (`exp_25_5`) :**
  * Un balayage automatisé de coupures calibrées ($5000\text{ ms} \rightarrow 300\text{ ms}$ de consigne, soit $\Delta t_{\text{réel}} = 5100\text{ ms} \rightarrow 400\text{ ms}$ mesuré entre acquittements BLE `OFF` et `ON`), à vide ($0\text{ W}$) comme sous charge ($5,5\text{ W}$), démontre qu'**une micro-coupure secteur de $400\text{ ms}$ suffit dans 100 % des cas à faire perdre l'horloge RTC d'une prise `HW 2.0`** (retour immédiat au `01/01/2000 00:00:00`), enterrant définitivement le mythe d'une réserve capacitive de maintien de plusieurs secondes.
  * **Borne supérieure liée aux contraintes électromécaniques :** Il n'a pas été possible de descendre en dessous de $400\text{ ms}$ réels ($300\text{ ms}$ de consigne + $100\text{ ms}$ d'aller-retour BLE incompressibles) en raison des **contraintes de réaction électromécaniques du relais coupeur** (inertie d'ouverture/fermeture des contacts, risque de rebond et d'arc électrique en commutation ultra-rapide). Ces $400\text{ ms}$ constituent donc un **majorant expérimental**, le seuil réel d'effondrement électronique interne étant probablement encore plus court : la moindre micro-coupure réseau impose par conséquent un `setDateTime()` systématique par la passerelle.
* **Réinitialisation de la RTC au `01/01/2000 00:00:00` (`exp_25_2`) :**
  * Lors d'une coupure secteur vidant les condensateurs internes, l'anneau LED clignote en **bleu** au retour secteur et la RTC interne démarre au **`01/01/2000 00:00:00`** sur **`HW 2.0` comme sur `HW 3.0`** (démontré sans ambiguïté de modulo 24 bits en armant un timer cible au `02/01/2000 00:00:00` : $\Delta t = 86\,373\text{ s}$ sur `HW 2.0` dont les secondes s'écoulent, et $\Delta t = 86\,400\text{ s}$ sur `HW 3.0`).
* **Calendrier Grégorien Interne & Ignorance Totale du DST (`exp_25_3`) :**
  * Les deux générations (`HW 2.0` et `HW 3.0`) implémentent un calendrier grégorien matériel complet incluant les **mois de 31 jours** (`31/01 -> 01/02`) et les **années bissextiles** (`28/02/2024 -> 29/02/2024 -> 01/03/2024` vs `28/02/2026 -> 01/03/2026`).
  * En revanche, la RTC **ignore totalement les changements d'heure saisonniers (DST été/hiver)** : au passage du dimanche `29/03/2026 01:59:59`, elle avance linéairement à `02:00:00` ; au passage du dimanche `25/10/2026 02:59:59`, elle avance linéairement à `03:00:00`.
* **Vraie frontière Flash vs RAM dans les historiques (`exp_22` & `exp_24`) :**
  * **Persistés en mémoire Flash non volatile** (sur `HW 2.0` comme sur `HW 3.0`) :
    * Les **23 heures révolues `hourlyWh[0..22]`** (scellées en Flash à chaque franchissement d'heure pile `HH:00:00`),
    * Les **30 jours `dailyWh[0..29]`**,
    * Les **12 mois `monthlyWh[0..11]`**,
    * Et sur `HW 3.0`, l'accumulateur global **`totalKwhWh`** (`0x0400[14..17]`).
  * **En RAM volatile uniquement :** Seul l'accumulateur de **l'heure en cours non révolue `hourlyWh[23]`** (et tout timer actif `0x0800`) réside en RAM et retombe à `0 Wh` lors d'une coupure secteur.
* **Comportement en état amnésique avant `setDateTime()` (`exp_25_2`) :**
  * **Gel du comptage :** Tant que la prise n'a pas reçu `setDateTime()`, **aucun Wh consommé n'est intégré** (perte sèche tant que l'amnésie dure).
  * **Masquage sur `HW 2.0` :** Les trois requêtes `0x0A00` (24h), `0x0B00` (30j) et `0x0C00` (12m) renvoient **100 % d'octets à `0x00`** tant que `setDateTime()` n'a pas été reçu, puis **restituent immédiatement l'intégralité des données Flash (`H[0..22]`, `J`, `M`)** dès réception de `setDateTime()`.
  * **Non-masquage des périodes révolues sur `HW 3.0` :** Sur `HW 3.0`, `0x0B00` (jours passés) et `0x0C00` (mois passés) restent lisibles même pendant que l'anneau clignote bleu ; seuls `H[23]` (effacé en RAM) et le cumul du jour/mois courant (`J[29]`, `M[11]` rattachés à l'an 2000) valent `0` jusqu'à `setDateTime()`.

#### 4. Disjonction par Surcharge vs Coupure Secteur (`exp_06`)
* **Comportement de `Word0` :** En cas de disjonction par dépassement de seuil ($I_{\text{mesuré}} > I_{\max}$), **`Word0` ne passe PAS à `0xFFFF`** mais reste figé à sa valeur nominale $I_{\max}$ (ex. `5318 mA`). L'alimentation 3.3V interne du microcontrôleur reste active : la RTC ne perd jamais l'heure.
* **Temporisation thermique interne :** Le microprogramme applique une temporisation de sécurité d'environ **1,5 seconde** avant d'ouvrir le relais, afin d'absorber les courants d'appel transitoires des moteurs.
* **Absence de flag persistant de surcharge :** La prise ne mémorise aucun code d'erreur dédié pour indiquer qu'elle a disjoncté. L'état `Relais == OFF` ne prouve donc pas une surcharge (l'utilisateur ou un planning a pu couper le relais manuellement).

#### 5. Trigger de Rotation Journalière : Le Verdict de Minuit (`exp_07`)
* **Démonstration empirique formelle :** Le basculement du buffer journalier `dailyWh[30]` n'est **pas** conditionné par un compteur modulo 24 heures, mais **strictement par le front montant calendaire de Minuit (`23:59:59 -> 00:00:00`)**.
* À minuit pile, de manière atomique :
  1. `dailyWh[29]` (énergie du jour J) est scellé et bascule dans `dailyWh[28]` (`J-1`).
  2. `dailyWh[29]` est réinitialisé à `0 Wh` pour entamer la nouvelle journée.
  3. L'historique des 30 jours glisse d'un cran vers la gauche (`[28] -> [27]`, etc.).

#### 6. Recul d'Horloge & Phénomène de Double Rotation (`exp_07`)
* **Démonstration de la cascade d'interruption :** Chaque franchissement de `HH:00:00` déclenche inconditionnellement la rotation du buffer horaire `hourlyWh[24]`.
* Si une commande `setDateTime()` recule l'horloge en arrière d'une heure pile déjà franchie (ex. passage de `02:01:30` à `01:58:30`) :
  * Le créneau horaire est rejoué.
  * Au second passage de `02:00:00`, la prise déclenche une **seconde rotation prématurée**.
  * Le slot fermé lors du premier passage (`hourlyWh[22]`) est violemment poussé dans `hourlyWh[21]`, créant un **slot fantôme artificiel** et faussant l'ensemble de l'historique horaire.

#### 7. Intégration Heures Creuses (HC) & Octet Ratio B3 (`exp_08` & `exp_09`)
* **Décompte des HC :** Lorsque le mode réduit est configuré (`setReducedPeriod`), le firmware comptabilise en interne la quote-part d'énergie consommée pendant ce créneau.
* **Scellement du Ratio :** À chaque franchissement d'heure pile et lors de la fermeture de la journée à minuit, le firmware calcule le ratio $B_3 = \text{round}\left(100 \times \frac{E_{\text{HC}}}{E_{\text{total}}}\right)$ et le stocke dans le 4ᵉ octet du slot historique journalier (`0x0B00`) et mensuel (`0x0C00`).
* **Conservation à l'échelle :** Ce ratio est strictement borné entre 0 et 100 %, sans aucune corruption possible de l'énergie totale qui reste isolée sur les 3 premiers octets `[B0, B1, B2]`.

#### 8. Encodage du Créneau Heures Creuses, Borne d'Exclusion & Bug UI Constructeur (`exp_10`)
* **Format mémoire interne de la prise :** Les heures de début et de fin du créneau Heures Creuses (`setReducedPeriod` / `0x0F0001` et `requestSettings` / `0x1000`) sont stockées sous la forme d'un **nombre entier de minutes écoulées depuis 00h00 en 16 bits Big-Endian** :
  $$T = (\text{Octet}_{\text{MSB}} \ll 8) \mid \text{Octet}_{\text{LSB}}$$
  Exemples :
  * $22\text{h}00 = 1320\text{ min} = \text{0x0528}$ (`[0x05, 0x28]`)
  * $06\text{h}00 = 360\text{ min} = \text{0x0168}$ (`[0x01, 0x68]`)
* **Cinématique de comptage (Intervalle semi-ouvert $[T_{\text{début}}, T_{\text{fin}}[$) :**
  Le firmware de la prise considère $T_{\text{fin}}$ comme une **borne d'exclusion stricte**. Tant que l'horloge interne $t < T_{\text{fin}}$, l'énergie est imputée au sous-total Heures Creuses. Dès la seconde exacte $t = T_{\text{fin}}$ (ex: $06\text{h}00\text{m}00\text{s}$), l'imputation bascule immédiatement en Heures Pleines.
* **Règle d'affichage de l'application mobile & Décalage d'une minute :**
  Pour afficher un intervalle fermé convivial à l'utilisateur, l'application smartphone soustrait une minute à la borne de fin stockée :
  $$\text{Fin}_{\text{affichée}} = T_{\text{fin}} - 1\text{ min}$$
  * Pour obtenir l'affichage contractuel français **`22:00 -> 05:59`**, la prise doit stocker la borne d'exclusion **`06h00`** (`360 min` = `0x0168`).
  * Si l'on injecte directement `05h59` (`359 min` = `0x0167`) comme borne de fin, l'application soustrait une tranche et affiche `22:00 -> 04:59`.
* **Élucidation du Bug de blocage de l'application mobile :**
  * Dans l'application, configurer une fin de créneau égale au début (ou bouclant sur 24h) enregistre en Flash $T_{\text{début}} = T_{\text{fin}} = 22\text{h}00$ (`[0x05, 0x28]`), ce qui affichait `22:00 -> 21:59`.
  * La prise accepte cette trame sans erreur, mais le composant graphique de l'application (slider circulaire / validation d'amplitude $\Delta > 0$) entre en conflit d'assertion : l'amplitude horaire étant nulle ($1320 - 1320 = 0$), l'UI refuse de sauvegarder ou de déplacer les curseurs.
  * **Solution :** Une écriture BLE directe via `setReducedPeriod(1, 0x05, 0x28, 0x01, 0x68)` (Début 22h00, Fin 06h00) restaure une amplitude saine en Flash et débloque instantanément l'interface graphique de l'application mobile.
* **Notification de réponse aux commandes 3 octets (`CMD_SET_3B`) :**
  Pour les commandes `0x0F00` comportant une sous-commande (`0x01` période HC, `0x04` prix, `0x05` LED), la notification de réponse retournée sur `0xFFF4` est `0F 05 0F 00 [SubCmd] [Status] [Checksum] FF FF`. L'octet de statut d'exécution (`0x00` = Succès) réside à l'index 5 (`m_rxBuffer[5]`), l'index 4 contenant l'écho de la sous-commande.

#### 9. Cycle de Vie Complet du Timer (`0x0800` / `0x0900`), Notification `0x0300` & Interaction `0x0100` (`exp_11`, `exp_20` à `exp_22`, `exp_25_1`, `exp_25_2`)
* **Codage universel et STATIQUE des octets `[B11..B13]` (Entier 24 bits Big-Endian en SECONDES) :**
  Les octets 11 à 13 (`m_rxBuffer[11..13]`) de `0x0900` (`getTimerStatus`) forment sur **`HW 2.0` comme sur `HW 3.0`** un **entier non signé 24 bits Big-Endian en SECONDES** ($0 \le \Delta t < 2^{24} = 16\,777\,216\text{ s} \approx 194,18\text{ jours}$) :
  $$\texttt{presetSeconds} = (\texttt{m\_rxBuffer[11]} \ll 16) \mid (\texttt{m\_rxBuffer[12]} \ll 8) \mid \texttt{m\_rxBuffer[13]}$$
  * **Valeur statique sur les deux générations (`exp_25_1`) :** Pendant que le décompte s'effectue, les lectures successives de `0x0900` ($t+2\text{ s}, t+7\text{ s}, t+12\text{ s}$) retournent **la durée initiale figée** calculée par la prise à l'instant exact de la réception de `setTimerAbs` (`0x0800`) : $\Delta t = (T_{\text{cible}} - T_{\text{interne}}) \pmod{2^{24}}$.
* **Comportement à l'expiration naturelle du Timer (sans `stopTimer()`, `exp_25_1`) :**
  * Dès que $T_{\text{interne}} = T_{\text{cible}}$, les deux générations commutent de manière **100 % autonome** le relais matériel vers l'action programmée.
  * **Sur `Hardware 2.0` :** Aucune notification spontanée n'est émise sur `0xFFF4` ; dans `0x0900`, l'octet d'action `m_rxBuffer[4]` repasse automatiquement à **`0x00` (INACTIF)** tandis que la cible `[B5..B10]` et `presetSeconds` restent présents jusqu'au prochain `stopTimer()`.
  * **Sur `Hardware 3.0` :** La prise émet **spontanément** à l'échéance la notification de bascule relais **`0F 04 03 00 00 04 FF FF` (`0x0300`)** sur `0xFFF4` (identique à un appui sur le bouton physique), **MAIS laisse `m_rxBuffer[4]` non nul (`0x01` ou `0x02`)** dans `0x0900` après expiration ! Sur `HW 3.0`, un timer n'est donc réellement en attente d'exécution future que si `action != 0x00` **et** que sa date cible `[B5..B10]` est postérieure à $T_{\text{interne}}$.
* **Effet de `stopTimer()` (`0x0800` avec `action = 0x00`) et de `setDateTime()` (`0x0100`) (`exp_25_1`) :**
  * **Sur `Hardware 2.0` :** `stopTimer()` remet tous les octets `[B4..B13]` à `0x00` (`00/00/2000`, `0 s`).
  * **Sur `Hardware 3.0` :** `stopTimer()` remet `action` (`[B4]`) et `presetSeconds` (`[B11..B13]`) à `0`, mais **préserve la date cible `[B5..B10]` en RAM** (alors qu'un boot à froid post-coupure affiche invariablement `00 00 00 00 00 30`, soit `00/00/2048`).
  * **Indépendance vis-à-vis de `setDateTime` (`0x0100`) :** L'envoi de `0x0100` ne modifie **jamais** le contenu RAM de `0x0900` (ni au boot à froid, ni lorsqu'une date cible y est stockée).
  * **Effet de bord de `0x0800` sur `HW 3.0` (`exp_24`) :** Chaque écriture `0x0800` (`setTimerAbs` / `stopTimer`) sur `HW 3.0` réinitialise le prédiviseur de sous-seconde de la RTC (perte moyenne de $-0,5\text{ s}$ par cycle si appelée en boucle sans recalage `setDateTime`).

#### 10. Invariance des Octets 13-14 de Télémétrie (`0x0400`) & Surveillance Tactique de Surcharge par `FFF2` (`exp_12`)
* **Protocole expérimental formel (`exp_12`) :**
  Conduit sur la prise *Théoule* (`94:a9:a8:1a:37:0c`, HW v2.0, FW v1.0.8) sous charge résistive réelle de ~895 W ($I \approx 4,32\text{ A}$, $U \approx 227\text{ V}$). La puissance maximale admissible $P_{\max}$ (`setOverloadPower`) a été abaissée de manière dichotomique de 2000 W à 913 W jusqu'à franchissement du seuil limite de courant ($4326\text{ mA} > 4022\text{ mA}$) provoquant la disjonction matérielle.
* **Invariance stricte des Octets 13 et 14 de `0x0400` :**
  Tout au long du protocole, les octets 13 et 14 (`m_rxBuffer[13..14]`) sont demeurés strictement figés à **`[0x00 0x00]`** :
  * À vide ($P = 0\text{ W}$, relais ON ou OFF),
  * En charge intermédiaire ($P \approx 490\text{ W}$, marge $> 1500\text{ W}$),
  * En charge nominale ($P \approx 895\text{ W}$),
  * En approche critique immédiate du seuil de coupure (marge $\Delta P = 18\text{ W}$),
  * À l'instant du dépassement de seuil ($I_{\text{mesuré}} > I_{\max}$),
  * Après disjonction effective et ouverture du relais (`0x02` = OFF).
  * **Verdict certain :** Sur Hardware v2.0, les octets 13 et 14 ne constituent ni un préavis d'alarme, ni une jauge dynamique de proximité de coupure, ni un flag d'erreur de disjonction.
* **Invariance des Octets 15 à 18 (`totalKwhWh`) :**
  Les octets 15 à 18 sont restés figés à `[0x00 0x00 0x00 0x00]`, confirmant à 100% l'absence de compteur cumulatif dans la trame `0x0400` sur Hardware v2.0 et validant le rôle fondamental de la Couche 2 (`ManagedSEM6000`) pour reconstruire un index perpétuel fiable.
* **Cinématique de disjonction matérielle :**
  * Dès que $I_{\text{mesuré}} > I_{\max}$ (dans l'expérimentation : $4326\text{ mA} > 4022\text{ mA}$), la temporisation thermique interne d'environ **1,5 à 2 secondes** s'écoule avant ouverture mécanique du relais.
  * L'état du relais bascule de `0x01` (ON) à `0x02` (OFF).
  * `Word0` de `FFF2` conserve sa valeur limite ($4022\text{ mA}$) sans passer à `0xFFFF` (la logique 3.3V reste alimentée).
* **Exploitation tactique de `FFF2` pour la surveillance « à la culotte » :**
  * Alors que la télémétrie `0x0400` exige une session GATT authentifiée complète (lourde en bande passante et en temps de cycle), la caractéristique `FFF2` expose en **4 octets bruts sans authentification** :
    * `Word0` : Seuil de coupure calculé $I_{\max}$ (mA).
    * `Word1` : Courant actif instantané mesuré $I_{\text{mesuré}}$ (mA).
  * **Surveillance continue à coût zéro :** La passerelle peut scruter `FFF2` à haute fréquence sans verrouiller le protocole.
  * **Prévention et délestage préventif :** La comparaison temps réel $I_{\text{mesuré}} \ge I_{\max}$ (ou un seuil d'alerte, ex: $90\%$ de $I_{\max}$) permet à la passerelle de remonter une alerte proactive à Domoticz ou d'ordonner le délestage d'une charge secondaire sur une autre prise du parc **avant** l'ouverture irréversible du relais par la prise.

#### 11. Périmètres d'Action des Mécanismes de Réinitialisation (`0x0F0002`, `0x0F0000`, Bouton ~10 s) & Verrouillage PIN 32 bits (`exp_13`, `exp_25_6`)
Les expérimentations différentielles sur `HW 2.0` (`exp_13`) et `HW 3.0` (`exp_25_6`) ont cartographié avec certitude l'effet exact des trois modes de remise à zéro :

* **Reset des Données de Consommation (`resetConsumptionData` / `0x0F0002`) — Purge Énergétique Totale :**
  * **Périmètre d'effacement :** Réinitialise intégralement à **`0 Wh`** :
    * `hourlyWh[24]`, `dailyWh[30]` (cumuls et ratios HC) et `monthlyWh[12]` sur les deux générations,
    * **ET sur `Hardware 3.0`, remet également l'accumulateur Flash `totalKwhWh` (`0x0400[14..17]`) à `0 Wh` (`exp_25_6` : `34 378 Wh -> 0 Wh`) !** `totalKwhWh` n'est donc **pas** un odomètre inviolable : un simple « Effacer les données » depuis l'application mobile suffit à l'annuler.
  * **Préservation garantie :** Ne modifie ni l'horloge `RTC` (qui reste synchronisée), ni le code `PIN`, ni le nom GATT, ni $P_{\max}$, ni les tarifs HP/HC, ni les créneaux HC, ni les plannings, ni l'anneau LED, ni le mode aléatoire.

* **Reset d'Usine Global — Logiciel (`factoryReset` / `0x0F0000`) OU Matériel (Appui long ~10 s sur le bouton physique du relais) (`exp_13`, `exp_25_6`) :**
  * L'appui maintenu **~10 secondes** sur le bouton physique de la prise déclenche **exactement la même restauration d'usine intégrale** que la commande logicielle `0x0F0000` :
    * **Code PIN :** Réinitialisé au code d'usine **`0000` (`(uint32_t)0x00000000`)** — y compris lorsque la prise était verrouillée par un **PIN binaire 32 bits** (`0xA5C3F17E`). C'est la procédure universelle de reprise de contrôle physique en cas de perte du PIN.
    * **Horloge RTC :** Réinitialisée en état amnésique au **`01/01/2000 00:00:00`**.
    * **Nom GATT :** Rétabli au nom usine constructeur (`'Voltcraft'`).
    * **Relais :** Bascule immédiatement à **`ON`** (fermé par défaut à la livraison).
    * **Seuil de Surcharge :** Rétabli au standard physique maximal de **`3680 W`** (16 A sous 230 V).
    * **Tarifs :** Tarif Normal $\rightarrow$ **`200 centimes/kWh`** ; Tarif Réduit $\rightarrow$ **`100 centimes/kWh`** sur `HW 2.0` et **`255` (`0xFF`)** sur `HW 3.0`.
    * **Créneau HC, Anneau LED & Plannings :** Créneau HC désactivé, anneau LED réactivé (`0x01`), table des plannings purgée (`0 programmation`).
    * **Compteurs & Historiques :** `totalKwhWh` (`HW 3.0`) et tous les historiques (`24h`, `30j`, `12m`) remis à **`0 Wh`**.

* **Forteresse d'Exclusivité par PIN Binaire 32 bits (`authenticate32` / `changePin32`, `exp_25_6`) :**
  * L'affectation d'un code PIN binaire hors chiffres décimaux `0..9` (ex. `0xA5C3F17E`) verrouille la prise dans l'application mobile officielle (affichage en rouge avec icône **cadenas rouge 🔒** et désactivation du bouton ON/OFF global). Comme `0x1700` précède systématiquement `0x0100` à la connexion mobile, aucun smartphone tiers ne peut ni basculer le relais, ni effacer `totalKwhWh`, ni injecter un `setDateTime()` parasite soumis au DST.

#### 12. Architecture Bi-Génération des Plannings (`0x1300` / `0x1400`) & du Mode Aléatoire (`0x1500` / `0x1600`) (`exp_23`)
Le stress-test comparatif des plannings (création de 13 schedulers $\rightarrow$ 12 acceptés et 13ᵉ rejeté, modification en place de 2 slots, lecture multi-pages et purge complète) et du mode aléatoire sur *Théoule* (`HW 2.0 / FW 1.24`) et *Vélo* (`HW 3.0 / FW 1.30`) a établi les règles exactes suivantes :

* **Capacité maximale & Rejet du 13ᵉ planning (`0x1300`) :**
  * Les deux générations acceptent un maximum strict de **12 plannings** simultanés en mémoire Flash.
  * Toute tentative de créer un 13ᵉ planning est rejetée par la prise avec un acquittement négatif (`RX[4] = 0x01` $\rightarrow$ `SEM_ERR_RESPONSE_REJECTED`) sans altérer les 12 plannings existants.
* **Allocation des `SlotId` et règle universelle de création (`slotId = 0x00`) :**
  * **Sur `Hardware 2.0 / FW 1.24` :** Les `SlotId` sont numérotés de **`1` à `12` (`0x01..0x0C`)** et alloués en **ordre décroissant (LIFO : `12`, puis `11`, ..., jusqu'à `1`)**. Lors d'un appel `0x1300`, si l'octet `slotId` (`frame[5]`) correspond à un `SlotId` déjà existant dans la table, le `HW 2.0` **modifie ce slot en place** au lieu d'en créer un nouveau. Pour créer un nouveau slot sur `HW 2.0`, il est donc impératif de transmettre **`slotId = 0x00`** (avec `mode = 0x00`).
  * **Sur `Hardware 3.0 / FW 1.30` :** Les `SlotId` sont numérotés de **`0` à `11` (`0x00..0x0B`)** et alloués en **ordre croissant (FIFO : `0`, puis `1`, ..., jusqu'à `11`)**. L'octet `mode` (`frame[4]`) gouverne strictement l'opération : `0x00` crée un nouveau slot (quel que soit `slotId`), `0x01` modifie en place le `slotId` indiqué, et `0x02` supprime le `slotId` indiqué.
  * **Convention universelle bi-génération (`SEM6000Device::setScheduler`) :** Toujours passer **`mode = 0x00` (`SCHED_ONCE`) et `slotId = 0x00`** pour créer un planning (unitaire si `dayMask == 0x00`, hebdomadaire si `dayMask != 0x00`), et **`mode = 0x01` (`SCHED_REPEAT_WEEKLY`) avec le `slotId` réel** lu via `requestAllSchedulers()` pour modifier un planning existant.
* **Différence de représentation des plannings hebdomadaires et de la clef de tri (`SortKey`) dans `0x1400` :**
  * **Sur `Hardware 2.0` :** Conserve la date initiale (`year, month, day`) même lorsque `dayMask != 0x00`, et calcule un octet `SortKey` non nul (`block[11]`, recalculé à chaque modification).
  * **Sur `Hardware 3.0` :** Dès que `dayMask != 0x00` (planning hebdomadaire), le firmware force les octets de date à `00/00/00` (`2000/00/00`) et maintient `SortKey = 0x00` sur tous les slots.
* **Pagination 3 pages $\times$ 56 octets (`HW 2.0`) vs Trame monolithique 152 octets (`HW 3.0`) sur `0x1400` :**
  * L'octet `m_rxBuffer[4]` de `0x1400` indique toujours le **nombre total de plannings enregistrés dans la prise** (`0` à `12`), et non le nombre de slots dans la page courante.
  * **Sur `Hardware 2.0` (`MTU = 23`) :** La lecture est paginée par **4 slots maximum par page** (`56 octets` par page pleine : `0F 34 14 00 [Total] [4 x 12 o] [CS] FF FF`, assemblés en 3 fragments BLE) sur les pages `0`, `1` et `2`.
  * **Sur `Hardware 3.0` (`MTU = 160`) :** **Aucune pagination !** Dès la requête de la `Page 0`, la prise retourne **l'intégralité des plannings enregistrés (jusqu'à 12 slots) en 1 seule trame monolithique de 152 octets** (`0F 94 14 00 0C [12 x 12 o = 144 o] [CS] FF FF`, avec **`CS_Valid = OUI`** !). `requestAllSchedulers()` s'arrête donc dès que `list.size() >= totalSchedulers`.
* **Rafale de double notification `0x1300` + `0x1400` sur `HW 3.0` :**
  * Sur `HW 2.0`, une écriture `0x1300` renvoie un acquittement de **10 octets** (`0F 06 13 00 [Status] 00 00 [CS] FF FF`).
  * Sur `HW 3.0`, une écriture `0x1300` renvoie un acquittement de **8 octets** (`0F 04 13 00 [Status] [CS] FF FF`) suivi **~1 ms plus tard d'une notification spontanée `0x1400`** contenant la table complète des plannings mise à jour. Le verrouillage de `m_rxBuffer` par `m_expectedCmd` et `m_rxReady` dans `SEM6000Device::handleNotification()` garantit que cette notification spontanée `0x1400` n'écrase jamais l'acquittement `0x1300`.
* **Mode Aléatoire (`0x1500` / `0x1600`) :**
  * Format de requête et de réponse (15 octets, `CS_Valid = OUI`) **100 % identique** entre `HW 2.0` et `HW 3.0`.
  * Valeur d'usine au repos (`active = 0x00`) : `00:00 -> 00:00 (mask = 0x00)` sur `HW 2.0`, contre `20:00 -> 08:00 (mask = 0xFF)` préconfiguré par défaut sur `HW 3.0`.
* **Opcodes additionnels observés via trace nRF Connect de l'application officielle (`02/12/2026`) :**
  * **`0x0600` (SET — Activation/Désactivation de la protection contre les surcharges) :** Acquittement standard `0F 04 06 00 [Status=0x00] 07 FF FF`.
  * **`0x0700` (GET — Statut firmware / OTA sur la page Paramètres) :** Réponse atypique de 9 octets `0F 08 07 00 01 00 08 FF FF` (`Byte[1]=0x08` et checksum non standard). **Règle de sécurité stricte :** ne jamais émettre de variante d'écriture sur `0x07xx`.

---

### 2.6 Stratégie Maîtresse de Synchronisation d'Horloge (Plus précise que le constructeur)

L'application mobile officielle du constructeur présente des lacunes de conception sévères :
1. Elle injecte brutalement l'heure locale du smartphone à chaque connexion, sans se soucier des frontières d'heures.
2. Lors du passage à l'heure d'hiver en octobre (`03:00 -> 02:00`), elle recule l'horloge de 1 heure, provoquant la corruption de l'historique horaire par double rotation.
3. Le protocole ne fournit **aucune commande de lecture d'horloge (`getDateTime`)** : la commande `0x0100` est un setter aveugle. De plus, à consommation nulle (relais OFF), 0 Wh glissant vers 0 Wh rend toute dérive invisible à l'observation passive.

Pour surpasser le constructeur et garantir une précision temporelle absolue sans aucun artefact d'historique, la passerelle applique les **3 Règles d'Or** suivantes :

#### Règle 1 : Temps Monotone Invariant (UTC ou UTC+1 Fixe)
* La prise est synchronisée exclusivement dans un référentiel horaire **invariant sans changement d'heure saisonnier (DST)** (ex. UTC+1 permanent, calé sur l'heure normale d'hiver française).
* Chaque journée compte strictement 24 heures et aucune heure n'est jamais rejouée ni sautée.

#### Règle 2 : Synchronisation en « Havre de Paix » (`HH:30:00`)
* Un quartz de montre standard (32,768 kHz) dérive naturellement de **2 à 4 secondes par 24 heures** (soit au pire ~1 minute par mois).
* La passerelle n'envoie de trame périodique de recalage NTP **qu'au milieu exact d'une heure**, idéalement à **`HH:30:00`**.
* À la 30ᵉ minute, la correction de quelques secondes s'opère à **30 minutes pleines de toute heure pile**. Il est ainsi **mathématiquement impossible** de déclencher une double rotation ou de sauter une heure pile.

#### Règle 3 : Remise à l'Heure Immédiate sur Détection Amnésique
* Si `FFF2 == 0xFFFF` (retour secteur après coupure), l'horloge est amnésique (an 2000) et le comptage est bloqué.
* Dans ce cas unique, la passerelle injecte immédiatement l'heure NTP à la première seconde de connexion sans attendre `HH:30`, afin de démasquer la Flash et de relancer le comptage au plus vite.

#### Règle 4 : Sonde Temporelle Furtive — Lecture Indirecte d'Horloge via le Registre Timer (Couche 2)
Bien que le microprogramme du SEM6000 ne dispose d'aucune commande native de lecture d'horloge (`getDateTime`), la cinématique du Timer (`0x0800` / `0x0900`, cf. Section 2.5 §9) fournit un mécanisme détourné pour **mesurer l'horloge interne matérielle à la seconde près** sans modifier l'heure de la prise :
* **Principe arithmétique :**
  Lors d'un armement de timer (`setTimerAbs`), la prise calcule la différence en secondes entre la date cible absolue $T_{\text{cible}}$ fournie et son horloge interne instantanée $T_{\text{interne}}$ :
  $$\Delta t = T_{\text{cible}} - T_{\text{interne}}$$
  Cette durée $\Delta t$, encodée sous forme d'**entier 24 bits Big-Endian en secondes** dans `[B11..B13]` (`(B11 << 16) | (B12 << 8) | B13`), est immédiatement lisible via `getTimerStatus()` (`0x0900`). On en déduit directement la date et l'heure de la RTC interne à la seconde près (`deltaDays = deltaSec24 / 86400`, `secOfDay = secCible - (deltaSec24 % 86400)`) :
  $$T_{\text{interne}} = T_{\text{cible}} - \Delta t$$
* **Cinématique de la sonde furtive (< 150 ms) :**
  1. **Politesse d'accès :** Interrogation préalable de `getTimerStatus()`. Si `action != 0x00`, un timer physique utilisateur est en cours (ex. programmé via l'app mobile) $\rightarrow$ la passerelle n'y touche pas.
  2. **Armement sécurisé :** Si `action == 0x00` (inactif), armement d'un timer éphémère vers une cible lointaine ($T_{\text{NTP}} + 24\text{ h}$), en conservant l'action identique à l'état actuel du relais (`ON` si allumé, `OFF` si éteint) pour garantir un risque matériel strictement nul.
  3. **Capture & Déduction :** Lecture immédiate de `0x0900`, extraction de $\Delta t$ et calcul de l'écart de dérive par rapport à l'heure NTP référence :
     $$\text{Dérive} = T_{\text{NTP}} - T_{\text{interne}}$$
  4. **Désarmement immédiat :** Émission immédiate de `stopTimer()` pour libérer le registre.
* **Gouvernance d'architecture :**
  Cette mécanique d'auscultation requiert l'enchaînement de plusieurs commandes BLE et une comparaison avec le temps réseau NTP. Elle est **exclusivement implémentée dans la Couche 2 (`ManagedSEM6000`)**, préservant ainsi la Couche 1 (`SEM6000Device`) comme un pilote GATT bas niveau pur et autonome.

> [!WARNING]
> **Règle 5 (Point d'Attention Critique) : Multiplicité des Référentiels Temporels (`SEM6000` vs `ESP32` vs `MQTT` vs `Domoticz` vs `Smartphone`)**
> Dans l'écosystème complet de la passerelle, **cinq horloges indépendantes** coexistent et ne doivent **jamais** être confondues sous peine de décisions algorithmiques erronées (doubles rotations, sauts de bascule ou corruption d'index) :
> 1. **$T_{\text{SEM6000}}$ (Horloge RTC interne propre à chaque prise)** : C'est **elle seule** qui déclenche matériellement les rotations d'historiques à `XX:59:59 -> (XX+1):00:00`, les bascules journalières à `23:59:59 -> 00:00:00`, l'imputation tarifaire Heures Creuses/Pleines (`0x0F0001`), les plannings (`0x1300`) et le timer (`0x0800`). Tant qu'elle n'a pas été mesurée par la Sonde Temporelle Furtive ($T_{\text{SEM6000}} = T_{\text{ESP32}} + \text{Dérive}$), elle peut diverger de plusieurs secondes, minutes ou années (`01/01/2020`) par rapport à l'ESP32.
> 2. **$T_{\text{ESP32}}$ (Horloge système de la passerelle ESP32-S3, synchronisée par NTP en `UTC+1` fixe permanent sans DST)** : Référentiel maître monotone utilisé pour piloter l'ordonnanceur et recaler les prises.
> 3. **$T_{\text{MQTT}}$ (Temporisation de transport / Broker MQTT / Files de messages)** : Introduit une latence asynchrone entre l'instant physique de la mesure sur la prise et la livraison du message au consommateur.
> 4. **$T_{\text{Domoticz}}$ (Horloge du serveur Raspberry Pi 4 / Base SQLite Domoticz)** : Soumise au fuseau local civil (`Europe/Paris` avec bascules d'heure d'été/hiver DST en mars et octobre), utilisée par Domoticz pour horodater ses réceptions et construire ses propres graphes horaires/journaliers.
> 5. **$T_{\text{Smartphone}}$ (Horloge locale du téléphone exécutant l'application Voltcraft)** : Soumise au DST civil ; toute connexion de l'application mobile officielle écrase silencieusement $T_{\text{SEM6000}}$ avec l'heure locale du téléphone.
>
> **Corollaire impératif pour tout recalage d'horloge (`ManagedSEM6000`) :**
> Dès qu'une dérive $|\text{Dérive}| \ge 3\text{ s}$ est détectée, le recalage immédiat (`setDateTime`) fait sauter la prise de son heure interne actuelle **$T_{\text{SEM6000}}$ (état de départ)** vers **$T_{\text{ESP32}}$ (état d'arrivée)**. Pour éviter toute collision avec la zone critique d'heure pile (`59:59 -> 00:00`), la condition de sécurité **`01 <= tm_min <= 58`** (exclusion des minutes `59` et `00`) doit obligatoirement être vérifiée sur **l'horloge interne actuelle du SEM6000 ($T_{\text{SEM6000}}$)** **ET** sur **l'horloge cible de l'ESP32 ($T_{\text{ESP32}}$)**. Si l'une des deux horloges se trouve en minute `59` ou `00`, le recalage est différé au cycle suivant (`m_pendingClockResync`).

---

### 2.7 Taxonomie des Commandes SET/GET & Cartographie des Octets de Statut dans les Notifications

Lors de l'émission d'une commande de configuration ou d'action (`SET`) sur la caractéristique `0xFFF3`, la prise répond par une notification asynchrone sur la caractéristique `0xFFF4`.
Dans le microprogramme Voltcraft SEM6000, l'ordonnancement interne des octets au sein de ces notifications présente des **asymétries historiques selon les familles de commandes** qu'il est capital de formaliser.

#### Convention d'indexation
Toutes les positions ci-dessous sont exprimées en **index 0 (C-style)** dans le tampon de réception (`m_rxBuffer[i]`) :
* `m_rxBuffer[0]` = `0x0F` (Start byte statique)
* `m_rxBuffer[1]` = Longueur de la payload incluant la checksum
* `m_rxBuffer[2..3]` = Identifiant de la commande 16 bits (Big-Endian)
* `m_rxBuffer[4]` = **Position 4**
* `m_rxBuffer[5]` = **Position 5**

#### Les 3 Familles Universelles de Notifications de Réponses

1. **Famille PIN (`0x1700`) — Statut en Position 4 (10 octets sur `HW 2.0` et `HW 3.0`) :**
   * Format : `0F 06 17 00 [STATUT] [OCTET_5] 00 [Checksum] FF FF`
   * **`m_rxBuffer[4]` = STATUT D'EXÉCUTION** (`0x00` = Succès, `0x01` = Échec) sur les deux générations.
   * **Polymorphisme de `m_rxBuffer[5]` (`exp_25_6` / `SEM6000Device v0.4.1`) :**
     * Sur **`HW 2.0`** : `m_rxBuffer[5]` renvoie l'écho de la sous-commande (`0x00` = auth, `0x01` = changePin, `0x02` = resetPin).
     * Sur **`HW 3.0`** : **`m_rxBuffer[5]` reste toujours à `0x00`** quelle que soit la sous-commande (`0F 06 17 00 00 00 00 18 FF FF`).
   * ⚠️ **Garde-fou absolu :** Ne **jamais** exiger `m_rxBuffer[5] == subCmd` sur `HW 3.0` (ni chercher le statut en position 5), sous peine de rejeter avec un faux négatif un `changePin32` ou `resetPinToDefault` pourtant exécuté avec succès par la prise !

2. **Famille Commandes 3 octets (`0x0F00` — LED, Prix, Période HC, Reset Conso, Factory Reset) — Statut en Position 5 :**
   * Format : `0F 05 0F 00 [SOUS_CMD] [STATUT] [Checksum] FF FF`
   * `m_rxBuffer[4]` = Écho de la sous-commande (`0x00` = Factory Reset, `0x01` = Période HC, `0x02` = Reset Conso, `0x04` = Prix, `0x05` = LED Ring).
   * **`m_rxBuffer[5]` = STATUT D'EXÉCUTION** (`0x00` = Succès, `0x01` = Échec).
   * ℹ️ L'ensemble de la famille `0x0F00` est **100 % homogène sans exception** : le statut est toujours à l'index 5.

3. **Commandes Standard à Opcode 2 octets — Statut en Position 4 :**
   * Format : `0F 04/06 [CMD_16] [STATUT] ... [Checksum] FF FF`
   * **`m_rxBuffer[4]` = STATUT D'EXÉCUTION** (`0x00` = Succès, `0x01` = Échec).
   * Concerne : `setDateTime` (`0x0100`), `setDeviceName` (`0x0200`), `setRelayState` (`0x0300`), `setOverloadPower` (`0x0500`), `setTimer` / `stopTimer` (`0x0800`), `setScheduler` / `deleteScheduler` / `resetScheduler` (`0x1300`), `setRandomMode` (`0x1500`).

#### Tableau de Référence Exhaustif des Méthodes de l'Interface

| Méthode C++ (`SEM6000Device`) | Opcode émis | Nature | Index Statut | Contenu Index 4 | Contenu Index 5 |
| :--- | :---: | :---: | :---: | :--- | :--- |
| `authenticate` / `authenticate32` | `0x1700` (`sub 00`) | **SET** | **4** | **Statut (`0x00` = OK)** | `0x00` (`HW 2.0` & `HW 3.0`) |
| `changePin` / `changePin32` | `0x1700` (`sub 01`) | **SET** | **4** | **Statut (`0x00` = OK)** | `0x01` (`HW 2.0`) / `0x00` (`HW 3.0`) |
| `resetPinToDefault` | `0x1700` (`sub 02`) | **SET** | **4** | **Statut (`0x00` = OK)** | `0x02` (`HW 2.0`) / `0x00` (`HW 3.0`) |
| `setDateTime` | `0x0100` | **SET** | **4** | **Statut (`0x00` = OK)** | Checksum |
| `requestSettings` | `0x1000` | **GET** | - | Données de configuration | Données de configuration |
| `setLedRing` | `0x0F0005` | **SET** | **5** | Écho sous-cmd (`0x05`) | **Statut (`0x00` = OK)** |
| `setOverloadPower` | `0x0500` | **SET** | **4** | **Statut (`0x00` = OK)** | Checksum |
| `setPrices` | `0x0F0004` | **SET** | **5** | Écho sous-cmd (`0x04`) | **Statut (`0x00` = OK)** |
| `setReducedPeriod` | `0x0F0001` | **SET** | **5** | Écho sous-cmd (`0x01`) | **Statut (`0x00` = OK)** |
| `setRelayState` | `0x0300` | **SET** | **4** | **Statut (`0x00` = OK)** | Checksum |
| `getTimerStatus` | `0x0900` | **GET** | - | Données Timer | Données Timer |
| `setTimerAbs` / `setTimerRel` | `0x0800` | **SET** | **4** | **Statut (`0x00` = OK)** | Checksum |
| `stopTimer` | `0x0800` | **SET** | **4** | **Statut (`0x00` = OK)** | Checksum |
| `requestSchedulerPage` / `requestAllSchedulers` | `0x1400` | **GET** | - | Nombre et liste des schedulers | Liste schedulers |
| `setScheduler` | `0x1300` | **SET** | **4** | **Statut (`0x00` = OK)** | Padding `0x00` |
| `deleteScheduler` / `resetScheduler` | `0x1300` (`sub 02`) | **SET** | **4** | **Statut (`0x00` = OK)** | Padding `0x00` |
| `getRandomMode` | `0x1600` | **GET** | - | Configuration Aléatoire | Configuration Aléatoire |
| `setRandomMode` | `0x1500` | **SET** | **4** | **Statut (`0x00` = OK)** | Checksum |
| `captureMeasurement` | `0x0400` | **GET** | - | Télémétrie instantanée (W, V, mA, Hz) | Télémétrie |
| `requestDayHistory` (24h) | `0x0A00` | **GET** | - | Historique horaire `uint16_t[24]` | Historique |
| `requestMonthHistory` (30j) | `0x0B00` | **GET** | - | Historique journalier `uint32_t[30]` | Historique |
| `requestYearHistory` (12m) | `0x0C00` | **GET** | - | Historique mensuel `uint32_t[12]` | Historique |
| `factoryReset` | `0x0F0000` | **SET** | **5** | Écho sous-cmd (`0x00`) | **Statut (`0x00` = OK)** |
| `resetConsumptionData` | `0x0F0002` | **SET** | **5** | Écho sous-cmd (`0x02`) | **Statut (`0x00` = OK)** |
| `getDeviceVendorAndVersions` | `0xFFF1` | **GET** | - | Lecture directe ASCII constructeur & FW/HW | Données versions |
| `getDeviceNameGATT` | `0x2A00` | **GET** | - | Lecture directe nom GATT | Nom GATT |
| `setDeviceName` | `0x0200` | **SET** | **4** | **Statut (`0x00` = OK)** | Checksum |
| `getSerialNumber` | `0x1100` | **GET** | - | Numéro de série ASCII (16 octets, `HW 2.0` uniquement) | Série |

---

### 2.8 Dualité Matérielle du Parc : `Hardware 2.0 (FW 1.24)` vs `Hardware 3.0 (FW 1.30)` (`exp_14` à `exp_22`)

Les campagnes de qualification radio, protocolaires et temporelles (`exp_14` à `exp_22`) sur le parc réel de 10 prises ont révélé la coexistence de **deux générations matérielles et logicielles distinctes** sous la même référence commerciale Voltcraft SEM6000 :
* **Génération `HW 2.0 / FW 1.24` (7 prises du parc) :** Préfixes MAC `b0:b1:13:...` et `94:a9:a8:...` (*Bureau, Chambre Cédric, Salon, Smart EQ, Congélateur cuisine, Lave Vaisselle, Théoule*).
* **Génération `HW 3.0 / FW 1.30` (3 prises du parc) :** Préfixe MAC `a3:00:00:...` (*Lave linge, Sèche linge, Vélo / Wattmètre mobile*).

#### 1. Identification Passive en Advertising BLE & Signature Miroir `Manufacturer Data` (`exp_14` & `exp_15`)
Sans établir aucune connexion GATT, l'écoute passive des trames d'annonce BLE (*Advertising*) permet d'authentifier une prise SEM6000 et d'identifier instantanément sa génération matérielle grâce au champ `Manufacturer Data` de **8 octets** :
* **Octets `Mfg[2..7]` (6 octets) — Signature Miroir MAC (Little-Endian) :**
  Contiennent très exactement les **6 octets de l'adresse MAC BLE publique de la prise en ordre inversé**. Cette propriété offre un filtre d'authenticité infaillible à 100 % lors des scans passifs.
* **Octets `Mfg[0..1]` (2 octets) — Signature de Génération Matérielle & Cadence Radio :**
  * **`01 18` $\rightarrow$ `Hardware 2.0 / Firmware 1.24` :** Cadence d'émission des annonces BLE de **`60 ms`** (~16,6 paquets/s, soit ~1 000 trames par minute).
  * **`00 00` $\rightarrow$ `Hardware 3.0 / Firmware 1.30` :** Cadence d'émission des annonces BLE de **`120 ms`** (~8,3 paquets/s, soit ~500 trames par minute — deux fois plus sobre au repos).

#### 2. Comparaison des Tables GATT & Paramètres Radio Connectés (`exp_16`)
Le dump intégral comparatif des tables GATT entre *Chambre Cédric* (`HW 2.0`) et *Vélo* (`HW 3.0`) met en évidence une refonte profonde de la pile BLE sur le `HW 3.0` :

| Propriété / Service GATT | **`Hardware 2.0 / Firmware 1.24`** | **`Hardware 3.0 / Firmware 1.30`** | Impact Technique Passerelle |
| :--- | :--- | :--- | :--- |
| **MTU GATT négocié** | **`23 octets`** (fixe $\rightarrow$ fragmente toute trame $> 20\text{ o}$ en 3 ou 7 paquets) | **`160 octets`** (trames de 55 et 127 o reçues en **1 seul paquet BLE atomique** !) | Zéro fragmentation multi-paquets sur `HW 3.0` |
| **Paramètres GAP préférés (`0x2A04`)** | `50 00 A0 00 00 00 E8 03` (Intervalle **`100..200 ms`**, timeout `10 s`) | `08 00 0A 00 00 00 58 02` (Intervalle **`10..12,5 ms`**, timeout `6 s`) | Échanges GATT **~10x plus rapides** une fois connecté sur `HW 3.0` |
| **Nom GATT (`0x2A00`)** | `READ` seul | `READ \| WRITE` (supporte l'UTF-8, ex. `"Wattmètre mobile"`) | Compatible `getDeviceNameGATT()` |
| **Service `0x180A` (*Device Info*)** | **Présent** (9 caractéristiques `0x2A23..0x2A50`) | **Supprimé** | Sans impact (non utilisé) |
| **Caractéristique `0xFFF1` (Versions)** | `56 4F 4C 43 46 54 ... 01 18 02 00 13` (`FW 1.24`, `HW 2.0`, Byte16 `0x13`) | `56 4F 4C 43 46 54 ... 01 1E 03 00 0C` (`FW 1.30`, `HW 3.0`, Byte16 `0x0C`) | Permet l'identification formelle post-connexion |
| **Service `0xFFF0` (Voltcraft)** | **6 caractéristiques** : `0xFFF1`, **`0xFFF2`**, `0xFFF3`, `0xFFF4`, `0xFFF5`, `0xFFF6` | **3 caractéristiques** : `0xFFF1`, `0xFFF3`, `0xFFF4` (**`0xFFF2`, `0xFFF5`, `0xFFF6` supprimées !**) | **`m_pCharFFF2 == nullptr` sur `HW 3.0`** (`readRawFFF2()` renvoie `false`) |

#### 3. Différences Protocolaires sur `0xFFF3 / 0xFFF4` (`exp_15`, `exp_16`, `exp_18` à `exp_21`)
1. **Bourrage (Padding `00 00`) sur `requestSettings` (`0x1000`) :**
   * Sur `HW 3.0`, la réponse à `0x1000` est envoyée dans un paquet GATT de **20 octets** contenant 2 octets `00 00` après le marqueur `FF FF` :
     `0F 0E 10 00 01 12 0D 05 28 01 68 01 00 0E 60 36 FF FF 00 00`
   * **Loi universelle de longueur logique :** Pour toute trame standard terminée par `FF FF`, la longueur utile exacte de la trame est :
     $$L_{\text{logique}} = \texttt{m\_rxBuffer[1]} + 4$$
     *(Sur `0x1000` : `0x0E + 4 = 18 octets`, checksum `0x36` à l'index 15, `FF FF` aux index 16-17, octets de padding 18-19 ignorés).*
2. **Harmonisation de l'acquittement des commandes `0x0F00` (`CMD_SET_3B`) en 8 octets :**
   * Sur `HW 2.0`, toute commande `0x0F00` (`setLedRing`, `setPrices`, `setReducedPeriod`, `resetConsumptionData`, `factoryReset`) répond sur **9 octets** avec écho de la sous-commande en index 4 et statut en **index 5** (`0F 05 0F 00 [SubCmd] [Status] [CS] FF FF`).
   * Sur `HW 3.0`, la prise répond sur **8 octets** sans écho de sous-commande, plaçant le statut directement en **index 4** (`0F 04 0F 00 [Status=0x00] [CS=0x10] FF FF`), comme un `CMD_SET_2B`.
3. **Suppression de `getSerialNumber` (`0x1100`) :**
   * L'opcode `0x1100` est ignoré par le `HW 3.0` (aucune notification émise sur `0xFFF4`).
4. **Comportement des Checksums d'Historiques (`0x0A00`, `0x0B00`, `0x0C00`) sur `HW 3.0 / FW 1.30` (`exp_18` à `exp_22`) :**
   * **Alignement structurel 100 % identique :** Les trames `0x0A00` (`55 octets`, `Byte[1]=0x33`), `0x0B00` (`127 octets`, `Byte[1]=0x7B`) et `0x0C00` (`55 octets`, `Byte[1]=0x33`) ont exactement la même structure, les mêmes longueurs et le même marqueur final `FF FF` que sur `HW 2.0`. Les valeurs d'énergie en Wh et les ratios HC `B3` y sont strictement exacts.
   * **`0x0B00` (30 jours, 127 o) :** `CS_Got == CS_Exp` (`Écart = 0x00`) sur 100 % des captures (`exp_16` à `exp_22`) lorsque les jours récents `Slot[26..29]` sont actifs (`Slot[00..25] = 0 Wh`).
   * **`0x0A00` (24 heures, 55 o) — Omission des premiers slots de gauche dans `CS_Got` :**
     * Tous les slots récents de la moitié droite (`Slot[15..23]`) sont normalement inclus dans `CS_Got` (dès que `Slot[00..14] = 0`, `CS_Got == CS_Exp`, `Écart = 0x00`, démontré au Cliché #3 d'`exp_21`).
     * En revanche, lorsqu'une consommation glisse dans les premiers slots à gauche (`Slot[00..04]`), la boucle interne de calcul de checksum du `FW 1.30` omet de la sommer dans `CS_Got` : l'écart `CS_Exp - CS_Got` est alors très exactement égal à la somme des octets des slots situés à gauche (`45 -> 27 -> 9 -> 0` lors de la sortie de `[00..02]` dans `exp_21` ; `6 + 10 = 16 = 0x10` lorsque les 6 Wh et 10 Wh d'`exp_21` ont glissé en `Slot[00..01]` dans `exp_22`).
   * **`0x0C00` (12 mois, 55 o) — Biais calendaire dépendant de la date RTC dans `CS_Got` :**
     * Tout au long d'une même journée calendaire, toute variation de `Slot[11]` (Wh et ratio HC `B3`) incrémente `CS_Got` du même delta exact que `CS_Exp` ($\Delta\texttt{CS\_Got} = \Delta\texttt{CS\_Exp}$, écart `CS_Exp - CS_Got` strictement constant : `0x92` le 26/11, `0x9A` le 27/11, `0x62` le 28/11, `0x91` le 30/11, `0xE2` le 01/12 et au reset `01/01/2020`).
     * Toutefois, à payload de 52 octets `buf[0..51]` strictement constante (`CS_Exp = 0x08` invariant dans `exp_19` Clichés #0 à #4), le simple changement de la date RTC via `setDateTime()` modifie `CS_Got`, prouvant que le firmware `1.30` calcule la checksum de `0x0C00` sur sa structure interne en mémoire (incluant la date) et non sur le tampon BLE `tx_buf[2..51]`.
   * **Stratégie de validation en Couche 1 (`SEM6000Device::handleNotification`) :**
     Sur `HW 3.0`, les trames `0x0A00` et `0x0C00` étant transmises chacune en **1 seul paquet BLE atomique (`MTU = 160`)** protégé au niveau radio par le **CRC matériel 24 bits du Link Layer BLE** (aucun risque de perte ou de mélange de fragments contrairement au `HW 2.0`), `handleNotification()` valide ces trames sur leur intégrité structurelle stricte (`m_rxBuffer[0] == 0x0F`, `expectedLen == (size_t)m_rxBuffer[1] + 4 == 55`, et `m_rxBuffer[53..54] == 0xFF 0xFF`).

> [!IMPORTANT]
> **Points Ouverts & Limites Connues (TODO avant publication publique de la librairie `SEM6000Device`) :**
> Dans le cadre d'une diffusion open-source future de `SEM6000Device` auprès d'utilisateurs tiers susceptibles d'exploiter l'ensemble des méthodes d'historiques :
> 1. **`0x0A00` (`HW 3.0 / FW 1.30`) :** Déterminer l'index frontière exact (situé entre `Slot[04]` exclu et `Slot[15]` inclus, ex. boucle bornée à tort sur 12 slots `[12..23]`) à partir duquel le firmware `1.30` commence à sommer les slots dans `CS_Got`.
> 2. **`0x0B00` (`HW 3.0 / FW 1.30`) :** Vérifier le comportement de `CS_Got` lorsque des consommations non nulles glissent dans les premiers index `Slot[00..25]` (au-delà de `J-4`).
> 3. **`0x0C00` (`HW 3.0 / FW 1.30`) :** Établir la formule exacte du biais calendaire injecté par la date RTC dans `CS_Got`, ou documenter explicitement cette anomalie du firmware `1.30` dans les notes de version publiques de la bibliothèque.

#### 4. Cinématique de Comptage d'Énergie & Rotations Calendaires sur `HW 3.0 / FW 1.30` (`exp_17` & `exp_21`)
Le suivi haute cadence (~1 Hz) sous charge réelle (`exp_17`) et les tests de rotations Horaire, Journalière et Mensuelle (`exp_21`) ont établi les lois de comptage du `HW 3.0` :

* **Loi n°1 (`HW 3.0`) — Intégration événementielle en RAM au quantum `+1 Wh` (*« Pas de conso, pas de calcul »*) :**
  Sur `HW 3.0`, le report vers le jour courant `dailyWh[29]` et le mois courant `monthlyWh[11]` n'attend **pas l'heure pile (`HH:00:00`)**. À l'instant précis où l'intégrateur franchit `+1 Wh`, les trois registres `hourlyWh[23]`, `dailyWh[29]` et `monthlyWh[11]` sont mis à jour simultanément en temps réel :
  $$\begin{aligned}
  \texttt{hourlyWh[23]} &\mathrel{+}= 1\text{ Wh} \quad (\text{accumulateur de l'heure en cours en RAM volatile}) \\
  \texttt{dailyWh[29]} &= \sum (\text{heures révolues du jour en Flash}) + \texttt{hourlyWh[23]} \\
  \texttt{monthlyWh[11]} &= \sum (\text{jours révolus du mois en Flash}) + \texttt{dailyWh[29]}
  \end{aligned}$$
  * ⚠️ **Corollaire critique (Anti-Double Comptage) :** Sur `HW 3.0`, `dailyWh[29]` et `monthlyWh[11]` **incluent déjà l'heure en cours `hourlyWh[23]`** à chaque instant.
* **Loi n°2 (`HW 3.0`) — Cinématique atomique de `totalKwhWh` (`0x0400[14..17]`) à l'heure pile (`HH:00:00`) :**
  Le registre 32 bits `totalKwhWh` de la trame `0x0400` représente le **cumul en mémoire Flash de toutes les heures révolues** :
  * Pendant toute la durée d'une heure en cours, `totalKwhWh` reste **strictement constant** (aucune écriture Flash à chaque Wh).
  * Au franchissement d'une heure pile (`HH:00:00`), le firmware ajoute atomiquement l'heure qui vient de se fermer dans `totalKwhWh` (`totalKwhWh += H_fermée`), décale `hourlyWh[23]` dans `hourlyWh[22]` (sauvegardé en Flash) et remet `hourlyWh[23]` à `0 Wh`.
* **Loi n°3 (`HW 3.0`) — Pré-condition de déclenchement des rotations en test accéléré (`exp_19` vs `exp_21`) :**
  Lors d'un saut temporel par `setDateTime()`, injecter une heure à seulement 2 secondes de la frontière (`XX:59:58`) ne laisse pas à la tâche périodique du firmware `1.30` le temps d'échantillonner l'état pré-bascule. Une marge d'environ **15 secondes avant l'échéance (`XX:59:45`)** suivie d'un écoulement naturel jusqu'à `(XX+1):00:10` déclenche à 100 % les rotations Horaire (`0x0A00` + `0x0400`), Journalière (`0x0B00`) et Mensuelle (`0x0C00`).

#### 5. Micro-Coupure / Coupure Secteur sur `HW 3.0` (`exp_22`) & Critique Architecturale de `totalKwhWh`
L'expérience de coupure secteur complète avec charge active avant coupure, à froid après coupure, puis après remise à l'heure + 30 s (`exp_22` v1 & v2) a révélé le comportement exact du `HW 3.0` :

1. **Reset et Gel de la RTC interne au `01/01/2020 00:00:00` :**
   * Après une coupure secteur (~10 s), la RTC interne du `HW 3.0` est réinitialisée à la date d'usine **`01/01/2020 à 00:00:00`** et **reste totalement figée à `00:00:00` (les secondes n'avancent pas)** tant que la prise n'a pas reçu une trame `setDateTime` (`0x0100`).
   * *Preuves arithmétiques directes par la Sonde Timer (`exp_22`) :*
     * Cible `02/01/2020 23:59:59` $\rightarrow$ $\Delta t = \texttt{0x02A2FF} = 172\,799\text{ s} = 2 \times 86\,400 - 1\text{ s}$ (soit très exactement `01/01/2020 00:00:00` à la seconde près !).
     * Cible `31/12/2026 23:59:59` $\rightarrow$ $\Delta t_{24\text{b}} = \texttt{0x2B0B7F} = (2\,557 \times 86\,400 - 1) \ \& \ \texttt{0xFFFFFF}$ (`0x0D2B0B7F` tronqué sur 24 bits).
2. **Arrêt total du comptage tant que la prise n'est pas remise à l'heure :**
   * Tant que la RTC est figée au `01/01/2020 00:00:00`, **aucun Wh n'est comptabilisé** (même sous une charge de `895 W`) : `hourlyWh[23]` reste bloqué à `0 Wh`, et comme l'horloge ne franchit jamais `HH:00:00`, **`totalKwhWh` (`0x0400`) reste lui aussi indéfiniment figé**.
   * Une prise `HW 3.0` subissant une micro-coupure secteur sans qu'une passerelle ou l'application mobile ne se reconnecte pour lui envoyer `setDateTime()` cesse donc définitivement de compter l'énergie.
3. **Persistance Flash vs Perte RAM & Phénomène de Masquage par la Date :**
   * **Conservés à 100 % en Flash :** `totalKwhWh` (`0x0400`), les heures révolues (`0x0A00`), les jours révolus (`0x0B00`), les mois révolus (`0x0C00`), les paramètres (`0x1000`), les plannings (`0x1400`) et le mode aléatoire (`0x1600`), ainsi que l'état du relais (`ON`).
   * **Perdus en RAM volatile :** L'énergie de **l'heure entamée `hourlyWh[23]`** (non encore versée dans `totalKwhWh` à `HH:00:00`) et tout **Timer unitaire actif (`0x0800`)** sont effacés à `0`.
   * **Masquage temporaire de `M[11]` et `J[29]` sous amnésie :** Tant que la RTC pointe sur `01/01/2020`, `M[11]` et `J[29]` affichent `0 Wh`. Dès que `setDateTime()` restaure la date courante et que le 1ᵉʳ Wh est consommé, les jours révolus du mois en cours (stockés en Flash dans `0x0B00`) et les heures révolues du jour en cours **réapparaissent immédiatement** dans `M[11]` et `J[29]` (*dans `exp_22` v2 : `M[11]` passe de `130 Wh (116 Flash + 14 RAM)` avant coupure $\rightarrow$ `0 Wh` masqué après coupure $\rightarrow$ `117 Wh (116 Flash + 1 RAM)` dès `[+5s]` après remise à l'heure, puis `123 Wh (116 Flash + 7 RAM)` à `[+30s]`*).
4. **Détecteur rapide de coupure secteur en 1 seule requête `GET` (`0x0900` $\rightarrow$ `00 00 00 00 00 30`) :**
   * Alors que `0xFFF1`, `0x0400[12..13]` (`0x0100`), `0x1000`, `0x1400` et `0x1600` restent strictement inchangés après une coupure secteur, la lecture à froid de `getTimerStatus()` (`0x0900`) retourne invariablement la signature d'initialisation RAM du boot :
     $$\texttt{0F 0E 09 00 00 } \mathbf{\texttt{00 00 00 00 00 30}} \texttt{ 00 00 00 00 3A FF FF}$$
     où **`targetDay == 0x00 && targetMonth == 0x00 && targetYear == 0x30`** (`00/00/2048 00:00:00`).
   * En s'assurant après chaque `setDateTime()` que les octets `targetDay/targetMonth` de `0x0900` en RAM contiennent une date valide non nulle (via un cycle furtif `setTimerAbs` + `stopTimer` si aucun timer n'était déjà mémorisé), une simple lecture passive `getTimerStatus()` (`0x0900`) détecte à 100 % toute micro-coupure secteur en **1 seule commande GET**, sans jamais perturber un éventuel timer actif (`action != 0x00`).
5. **Critique Architecturale du Compteur `totalKwhWh` (« traité à l'économie ») :**
   * Au lieu de faire de `totalKwhWh` le compteur maître incrémenté à chaque `+1 Wh` indépendamment de la RTC, le constructeur a subordonné `totalKwhWh` à l'accumulateur horaire volatile `hourlyWh[23]` (versé en Flash une seule fois par heure à `HH:00:00`).
   * **Piège de régression d'index lors d'une coupure secteur :** Si la passerelle envoyait naïvement `totalKwhWh + hourlyWh[23]` à Domoticz, alors dans le cas d'`exp_22 (v2)` :
     * Avant coupure : $34\,075 + 14 = \mathbf{34\,089\text{ Wh}}$ transmis à Domoticz.
     * Après coupure + remise à l'heure + 30 s (`14 Wh` perdus en RAM côté prise, `7 Wh` nouveaux) : la prise affiche $34\,075 + 7 = \mathbf{34\,082\text{ Wh}}$ ($< 34\,089\text{ Wh}$ !).
   * **Conclusion :** L'ESP32-S3 (`ManagedSEM6000`, Couche 2) doit obligatoirement maintenir son propre **« Vrai Index Perpétuel Monotone » en NVS (`m_perpetualIndexWh`)** pour chaque prise `HW 3.0` comme `HW 2.0`, en intégrant les deltas positifs de `hourlyWh[23]` au fil de l'eau et en utilisant `totalKwhWh` comme **ancre de rattrapage longue durée** lorsque c'est l'ESP32-S3 qui a été interrompu pendant plusieurs heures ou jours.

#### 6. Tableau Récapitulatif Exhaustif des Différences Protocolaires et Fonctionnelles (`HW 2.0` vs `HW 3.0`)

| Domaine / Fonction | **`Hardware 2.0 / Firmware 1.24`** | **`Hardware 3.0 / Firmware 1.30`** |
| :--- | :--- | :--- |
| **Préfixes MAC observés** | `b0:b1:13:...`, `94:a9:a8:...` | `a3:00:00:...` |
| **Advertising `Mfg[0..1]` & Cadence** | `01 18` — Annonce toutes les **`60 ms`** | `00 00` — Annonce toutes les **`120 ms`** |
| **Advertising `Mfg[2..7]`** | Adresse MAC inversée (Little-Endian) | Adresse MAC inversée (Little-Endian) |
| **MTU GATT & Fragmentation** | **`23 octets`** (trames 55/127 o fragmentées en 3 ou 7 paquets) | **`160 octets`** (toutes les trames reçues en **1 seul paquet**) |
| **Intervalle de connexion GAP (`0x2A04`)** | `100..200 ms` | **`10..12,5 ms`** (~10x plus rapide) |
| **Service `0x180A` (*Device Info*)** | Présent | **Supprimé** |
| **Caractéristiques du service `0xFFF0`** | `0xFFF1`, **`0xFFF2`**, `0xFFF3`, `0xFFF4`, `0xFFF5`, `0xFFF6` | `0xFFF1`, `0xFFF3`, `0xFFF4` (**`0xFFF2`, `0xFFF5`, `0xFFF6` absentes**) |
| **Identification `0xFFF1` (`[11..15]`)** | `01 18 02 00 13` (`FW 1.24`, `HW 2.0`) | `01 1E 03 00 0C` (`FW 1.30`, `HW 3.0`) |
| **Numéro de série `0x1100`** | Supporté (25 octets, 16 caractères ASCII) | **Supprimé** (aucune notification) |
| **Réponse `requestSettings` (`0x1000`)** | **18 octets** (`0F 0E 10 00 ... CS FF FF`), tarifs usine `200/100 c` | **20 octets** avec padding `00 00` (`0F 0E 10 00 ... CS FF FF 00 00`), tarifs usine `200/255 c` |
| **Acquittement `0x1700` (`PIN`, 10 o)** | `0F 06 17 00 [Status] [SubCmd] 00 [CS] FF FF` (`RX[5]` = `00/01/02`) | `0F 06 17 00 [Status] 00 00 [CS] FF FF` (**`RX[5]` reste toujours à `0x00`**) |
| **Acquittement `CMD_SET_3B` (`0x0F00`)** | **9 octets** : `0F 05 0F 00 [SubCmd] [Status] [CS] FF FF` (**Statut index 5**) | **8 octets** : `0F 04 0F 00 [Status] [CS] FF FF` (**Statut index 4**) |
| **Durée Timer `0x0900[11..13]` (`exp_25_1`)** | Entier **24 bits Big-Endian en secondes** (**statique** après SET, `Act=00` à l'expiration) | Entier **24 bits Big-Endian en secondes** (**statique** après SET, notif `0x0300` à l'expiration, `Act` reste non nul) |
| **Lecture Plannings (`0x1400`)** | **Paginée en 3 pages $\times$ 56 o** (4 slots max/page, `CS_Valid = OUI`) | **Non paginée : 1 trame monolithique de 152 o** dès Page 0 (12 slots, `CS_Valid = OUI`) |
| **Allocation `SlotId` Plannings (`0x1300`)** | **`12..1` (LIFO décroissant)**, calcule un `SortKey` non nul, conserve la date en hebdo | **`0..11` (FIFO croissant)**, `SortKey = 0`, force la date à `00/00/00` en hebdo |
| **Acquittement `0x1300` (`setScheduler`)** | **10 octets** (`0F 06 13 00 [Status] 00 00 [CS] FF FF`) | **8 octets** (`0F 04 13 00 [Status] [CS] FF FF`) **+ notif spontanée `0x1400` ~1 ms après** |
| **Mode Aléatoire (`0x1500` / `0x1600`)** | 15 octets (`CS_Valid = OUI`), défaut usine `00:00->00:00 (mask=0x00)` | 15 octets (`CS_Valid = OUI`), défaut usine `20:00->08:00 (mask=0xFF)` |
| **Octets `[12..13]` de `0x0400`** | Toujours `0x0000` | Toujours `0x0100` |
| **Compteur `totalKwhWh` (`0x0400[14..17]`)** | Inactif (`0 Wh` permanent) | **Actif en Flash**, mis à jour **1 fois/heure à `HH:00:00`** (`+= H_fermée`), **remis à `0` par `0x0F0002`, `0x0F0000` et bouton 10 s** (`exp_25_6`) |
| **Stockage `H[0..22]` vs `H[23]` (`0x0A00`)** | **`H[0..22]` en Flash** (heures closes) ; **`H[23]` en RAM** (`+1 Wh` temps réel) | **`H[0..22]` en Flash** (heures closes) ; **`H[23]` en RAM** (`+1 Wh` temps réel) |
| **Mise à jour de `J[29]` & `M[11]`** | **À l'heure pile (`HH:00:00`)** uniquement | **Temps réel à chaque `+1 Wh`** ($J[29]$ et $M[11]$ incluent déjà $H[23]$) |
| **Calendrier & DST (`exp_25_3`)** | Grégorien complet (31j + bissextile OK), **ignore totalement le DST été/hiver** | Grégorien complet (31j + bissextile OK), **ignore totalement le DST été/hiver** |
| **Checksum `0x0A00` (24h, 55 o)** | Standard `(1 + sum(buf[2..51])) & 0xFF` sur les 24 slots | **Anomalie `FW 1.30`** : omet les premiers slots à gauche (`Slot[00..04]`) |
| **Checksum `0x0B00` (30j, 127 o)** | Standard `(1 + sum(buf[2..123])) & 0xFF` | Standard vérifiée sur `[26..29]` (à confirmer sur `[00..25]`) |
| **Checksum `0x0C00` (12m, 55 o)** | Standard `(1 + sum(buf[2..51])) & 0xFF` | **Anomalie `FW 1.30`** : inclut un biais interne lié à la date RTC |
| **Tenue aux micro-coupures (`exp_25_5`)** | **Aucune réserve capacitive** : amnésie à 100 % dès **$400\text{ ms}$ réels** (plancher électromécanique du banc à relais ; vrai seuil interne $\le 400\text{ ms}$) | Non dotée de pile/supercapa RTC (amnésie identique sur coupure secteur) |
| **État RTC après coupure (`exp_25_2`)** | Démarre au **`01/01/2000 00:00:00`** (`0xFFF2 = 0x41A0`), comptage bloqué | Figée au **`01/01/2000 00:00:00`** (`0x0900 = 00/00/48`), comptage bloqué |
| **Impact coupure secteur sur les Wh** | `H[23]` perdu (RAM) ; `H[0..22]`, `J`, `M` (Flash) **masqués à `0`** jusqu'à `setDateTime` | `H[23]` perdu (RAM) ; `totalKwhWh`, `H[0..22]`, `J[0..28]`, `M[0..10]` restent lisibles |

---

## 3. Architecture Logicielle Cible & Stratégie Bi-Génération (`HW 2.0` + `HW 3.0`)

L'architecture est découpée en trois couches distinctes pour isoler le protocole BLE bas niveau de la logique métier et du réseau, permettant **au même binaire ESP32-S3 de piloter de manière transparente un parc mixte de prises `HW 2.0` et `HW 3.0`** :

    GatewaySEM6000/
    ├── docs/
    │   └── architecture.md          # Spécifications techniques (ce fichier - SSOT)
    ├── lib/
    │   └── SEM600Device/            # Couche 1 : Pilote BLE pur bi-génération (NimBLE)
    │       ├── SEM6000Device.h
    │       └── SEM6000Device.cpp
    └── src/
        ├── ManagedSEM6000.h/.cpp    # Couche 2 : Machine à états, horloge & Index Perpétuel
        ├── SEMControlTower.h/.cpp   # Couche 3 : Tour de contrôle locale (piste BLE, radar & priorités)
        └── main.cpp                 # Wi-Fi, NTP, Client Domoticz/MQTT & Boucle principale

### Couche 1 : `SEM6000Device` (Pilote BLE Unifié `HW 2.0` / `HW 3.0` — Version `v0.4.1` « La Grande Réunification »)
* Encapsule uniquement la communication GATT/NimBLE avec une prise (connexion, authentification 32 bits, commandes ON/OFF, synchronisation horloge, lecture `FFF2` si présente, `0x0400`, `0x0900` et historiques).
* **Adaptations bi-génération transparentes (`v0.4.0` / `v0.4.1`) :**
  1. **Auto-détection de la génération matérielle dès `connect()` :** L'absence de la caractéristique `0xFFF2` (`m_pCharFFF2 == nullptr`) identifie immédiatement une prise `HW 3.0` (`isHardwareV3()`).
  2. **Décodage par longueur logique dans `handleNotification()` :** Utilisation de `expectedLen = (size_t)m_rxBuffer[1] + 4` pour localiser le marqueur `FF FF` et la checksum, éliminant automatiquement le padding `00 00` des paquets de 20 octets du `HW 3.0` (`0x1000`).
  3. **Acquittements polymorphes `CMD_SET_3B` (`0x0F00`) et `PIN` (`0x1700`, `v0.4.1`) :**
     * Sur `0x0F00` : validation de `m_rxBuffer[5] == 0x00` lorsque la réponse fait 9 octets (`HW 2.0`) ou de `m_rxBuffer[4] == 0x00` lorsqu'elle fait 8 octets (`HW 3.0`).
     * Sur `0x1700` (`changePin32` / `resetPinToDefault`, `v0.4.1`) : validation de `m_rxBuffer[4] == 0x00` sur les deux générations, et contrôle de l'écho sous-commande `m_rxBuffer[5]` restreint à `!isHardwareV3()` (`m_rxBuffer[5]` restant à `0x00` sur `HW 3.0`).
  4. **Décodage 24 bits Big-Endian en secondes dans `getTimerStatus()` (`0x0900`) :** `presetSeconds = (B11 << 16) | (B12 << 8) | B13`, et extraction systématique des octets cibles `targetSec..targetYear` même lorsque `active == false` (`action == 0x00`) pour permettre l'inspection de la sentinelle RAM post-coupure.
  5. **Validation structurelle des historiques `0x0A00` / `0x0C00` sur `HW 3.0` :** Acceptation des trames `0x0A00` et `0x0C00` sur `HW 3.0` dès lors que `m_rxBuffer[0] == 0x0F`, `m_rxLength == expectedLen` (`55`) et `m_rxBuffer[53..54] == 0xFF 0xFF`, avec mémorisation d'un indicateur de diagnostic `m_lastChecksumValid`.
  6. **Détection et correction de perte d'horloge bi-génération (`checkAndFixClockLoss`) :**
     * Sur `HW 2.0` : via `readRawFFF2()` (`word0 == 0xFFFF`).
     * Sur `HW 3.0` : via `getTimerStatus()` (`0x0900` : `targetDay == 0 && targetMonth == 0`), suivie de `setDateTime()` et de l'armement/désarmement immédiat de la sentinelle RAM (`setTimerAbs` + `stopTimer`).
  7. **Filtrage des notifications spontanées par `m_expectedCmd` & Lecture bi-génération des plannings (`0x1300` / `0x1400`) :**
     * Verrouillage de `m_rxBuffer` dans `handleNotification()` (`if (length == 0 || m_rxReady || m_expectedCmd == 0) return;` et vérification `incomingCmd == m_expectedCmd`) pour ignorer la notification spontanée `0x1400` émise par le `HW 3.0` ~1 ms après chaque acquittement `0x1300`.
     * Arrêt automatique de pagination dans `requestAllSchedulers()` dès que `list.size() >= totalSchedulers` (traitant aussi bien la trame monolithique de 152 octets du `HW 3.0` que les 3 pages de 56 octets du `HW 2.0`).
* Accesseurs standardisés sur les historiques :
  * `hourlyWh[23 - hoursAgo]`
  * `dailyWh[29 - daysAgo]`
  * `monthlyWh[11 - monthsAgo]`

### Couche 2 : `ManagedSEM6000` (`v0.2.5` — Architecture Simplifiée, Déterministe & Monotone Bi-Génération)

Nous abandonnons les heuristiques complexes de détection de micro-coupures et l'usage de `0xFFF2` au profit d'une architecture déterministe alignée sur le fonctionnement réel de la SEM6000. `ManagedSEM6000` encapsule par **composition forte** une instance `SEM6000Device` et maintient en **NVS (`Preferences`)** le couple **`(m_perpetualIndexWh, m_lastCounterEpoch)`** de chaque prise :

1. **Exclusivité d'Accès :**
   * Une prise appairée à la passerelle ESP32-S3 est pilotée **exclusivement** par la passerelle (plus d'accès concurrent via l'application mobile constructeur susceptible d'écraser l'horloge avec un fuseau DST ou de réinitialiser des compteurs).

2. **Cycle de Relevé Unifié (`Connect -> Auth -> Sync -> Collect -> Disconnect`) & Gestion de la `ZONE_GRISE` (Point A) :**
   * **Référentiel temporel monotone :** Temps invariant sans changement d'heure saisonnier (ex. `UTC` ou `UTC+1` fixe permanent).
   * **Hors fenêtre de bascule horaire (`01:30 <= mm:ss < 58:30` sur $T_{\text{ESP32}}$) :**
     À chaque polling séquentiel, la passerelle exécute :
     1. Connexion BLE & Authentification PIN 32 bits (`0x1700`),
     2. **Synchronisation horaire systématique `setDateTime(T_ESP32)` (`0x0100`)** — ce qui guérit automatiquement toute éventuelle coupure secteur survenue depuis le poll précédent et démasque immédiatement les historiques Flash sur `HW 2.0`, sans aucune écriture `0x0800` perturbatrice,
     3. Collecte de `0x0400` (télémétrie + `totalKwhWh`), `0x1000` (`P_max` mis en cache) et `0x0A00` (`hourlyWh[24]`, complété par `0x0B00` / `0x0C00` uniquement en cas de rattrapage post-absence sur `HW 2.0`),
     4. Mise à jour monotone de l'Index Perpétuel NVS et déconnexion propre.
   * **Aux abords d'une bascule d'heure pile (`58:30 -> 01:30`) — État `ZONE_GRISE` (Polling Prioritaire Différé) :**
     1. **Pré-filtre $T_{\text{ESP32}}$ :** Tant que $T_{\text{ESP32}}$ se situe dans la fenêtre d'approche/bascule (`58:30` à `00:30`), l'ESP32 diffère la synchronisation et place la prise en état **`ZONE_GRISE` (prioritaire dès que $T_{\text{ESP32}}$ a dépassé la bascule)**.
     2. **Débouclage sécurisé post-bascule par lecture de $T_{\text{prise}}$ :** Dès que $T_{\text{ESP32}}$ a franchi l'heure pile (`>= HH:00:30`), la prise en `ZONE_GRISE` est interrogée en priorité :
        * On mesure $T_{\text{prise}}$ via la Sonde Timer (`0x0800` / `0x0900`) pour vérifier où en est l'horloge interne de la prise.
        * **Si $T_{\text{prise}}$ est en l'an `2000` (amnésie post-coupure) OU si $T_{\text{prise}}$ a elle aussi déjà franchi `HH:00:00`** (aucun risque de reculer $T_{\text{prise}}$ avant la bascule !) $\rightarrow$ envoi de `setDateTime(T_ESP32)`, sortie de `ZONE_GRISE` et collecte de l'index.
        * **Si $T_{\text{prise}}$ retarde de quelques secondes et se trouve encore avant `HH:00:00` (ex. `(HH-1):59:57`)** $\rightarrow$ interdiction formelle de recaler ou de collecter prématurément ; la prise reste en `ZONE_GRISE` prioritaire pour être reprise quelques secondes plus tard (après traitement d'une autre prise) dès qu'elle aura franchi naturellement sa propre bascule `HH:00:00`.

3. **Calcul Monotone de l'Index Perpétuel piloté à 100 % par les Données & Rattrapage Post-Absence (Point B) :**
   L'horloge de l'ESP32 n'est **jamais** utilisée pour deviner si une rotation horaire a eu lieu (éliminant tout double comptage) ; seules les données des registres de la prise font foi, selon deux régimes gouvernés par l'écart $\Delta T = T_{\text{ESP32}} - m\_\text{lastCounterEpoch}$ :
   * **Plancher de monotonie absolu :**
     $$\text{Plancher} = \max\big(m\_\text{perpetualIndexWh (NVS)},\ \text{lastDomoticzWh}\big)$$
     Le nouvel index calculé est garanti $\ge \text{Plancher}$ en toutes circonstances.
   * **Régime B1 — Scrutation Nominale ($\Delta T \le \text{Seuil\_Absence}$, ex. $3600\text{ s}$ paramétrable) :**
     * **Sur `Hardware 3.0` :**
       * Si `totalKwhWh > m_lastTotalKwh0400` (une heure pile a tourné) :
         $$\Delta\text{Wh} = \max\Big(0,\ (\texttt{totalKwhWh} - m\_\texttt{lastTotalKwh0400}) + H[23] - m\_\text{lastH23}\Big)$$
       * Sinon (`totalKwhWh == m_lastTotalKwh0400`) :
         * Si $H[23] \ge m\_\text{lastH23}$ (même heure en cours) : $\Delta\text{Wh} = H[23] - m\_\text{lastH23}$.
         * Si $H[23] < m\_\text{lastH23}$ (effacement de $H[23]$ en RAM lors d'une coupure en cours d'heure, les Wh antérieurs étant déjà acquis dans l'index NVS) : $\Delta\text{Wh} = H[23]$.
     * **Sur `Hardware 2.0` (`totalKwhWh == 0`) :**
       * **Même heure en cours** ($H[23] \ge m\_\text{lastH23}$ et pas de signature de décalage de `H[0..22]`) :
         $$\Delta\text{Wh} = H[23] - m\_\text{lastH23}$$
       * **Rotation d'heure pile détectée dans les données** (signature de décalage d'un cran vers la gauche du vecteur `H[0..22]` ou $H[23] < m\_\text{lastH23}$ avec $H[22] \ge m\_\text{lastH23}$) :
         $$\Delta\text{Wh} = (H[22] - m\_\text{lastH23}) + H[23]$$
       * **Coupure secteur en cours d'heure** ($H[23] < m\_\text{lastH23}$ et $H[22] < m\_\text{lastH23}$ sans décalage de `H[0..22]`) :
         $H[23]$ d'avant coupure étant déjà acquis en NVS, $\Delta\text{Wh} = H[23]$.
   * **Régime B2 — Reconstitution Post-Absence ($\Delta T > \text{Seuil\_Absence}$, paramétrable) :**
     Lorsque l'ESP32 retrouve une prise après une absence prolongée ($\Delta T > 1\text{ h}$ : coupure ESP32, panne Wi-Fi, éloignement radio) :
     * **Sur `Hardware 3.0` :** Reconstitution exacte directe par l'accumulateur Flash `totalKwhWh` :
       $$\Delta\text{Wh} = \max\Big(0,\ (\texttt{totalKwhWh} - m\_\texttt{lastTotalKwh0400}) + H[23] - m\_\text{lastH23}\Big)$$
     * **Sur `Hardware 2.0` :** Reconstitution multi-échelles à partir des registres Flash démasqués par `setDateTime` en sommant le nombre entier d'heures révolues écoulées $K_h$ ($\Delta T \le 23\text{ h}$ via `H[23 - K_h .. 22]` en Flash) ou de jours révolus $K_j$ ($1\text{ j} \le \Delta T \le 29\text{ j}$ via `J[29 - K_j .. 29]` dans `0x0B00`), retranché du `m_lastH23` déjà compté avant l'absence et augmenté du nouveau `H[23]`.

4. **Surveillance Unifiée de Surcharge :**
   * Identique sur `HW 2.0` et `HW 3.0` : comparaison directe entre $P_{\text{mesurée}}$ (`0x0400`) et $P_{\max}$ (`0x1000` mis en cache).

5. **Politique d'Usure Flash NVS :**
   * Persistance en NVS (`Preferences`) de `(perp_wh, last_epoch, last_0400, last_h23, h_snap)` déclenchée sur rotation horaire, rattrapage post-absence, $\Delta \ge 10\text{ Wh}$ ou toutes les 30 minutes.

6. **Cycle de Vie PIN 32 bits, Hydratation Complète du Miroir Inter-Tours & Recalage d'Index (`v0.2.3` – `v0.2.4`) :**
   * **Cascade d'authentification PIN 32 bits (`v0.2.3`) :** À chaque session GATT, `ManagedSEM6000` tente successivement `m_pin` (PIN 32 bits du parc), puis `m_prevPin` (lors d'une rotation de clé), puis `(uint32_t)0x00000000UL` (`0000` usine), et aligne automatiquement le PIN interne de la prise via `changePin32()`. Lors d'une exclusion volontaire (`IGNORED`), la Tour exécute une passe dédiée (`release_pin_macs`) qui remet le PIN de la prise à `0000` avant retrait du pool, la rendant immédiatement utilisable avec l'application constructeur.
   * **Hydratation atomique du miroir énergétique (`ManagedEnergyMirrorState`, `v0.2.4`) :**
     * *Piège éliminé (bug « aller-retour inter-tours » constaté sur `HW 2.0` le `2026-12-23`) :* Lorsqu'une prise revenait sur une Tour `A` qui l'avait déjà gérée plusieurs jours plus tôt, la NVS locale de `A` conservait un ancien `last_ep` et un ancien `h_snap`. N'hydrater que `perpetual_wh` déclenchait à tort le `RÉGIME B2` sur `HW 2.0` et recomptait en double les journées déjà accumulées par la Tour `B` !
     * *Règle scellée :* Dès réception de `sem6000/plugs/<uid>/energy_mirror` avec `mirror.lastCounterEpoch > m_lastCounterEpoch` (ou NVS locale vierge), `applyEnergyMirrorState()` écrase atomiquement `(m_perpetualIndexWh, m_lastTotalKwh0400, m_lastH23, m_lastCounterEpoch)` en RAM **et** en NVS, et purge `h_snap` périmé (`m_hasHourlySnapshot = false`).
   * **Garde-fou d'époque NTP (`v0.2.4`) :** `pollCycle()` refuse toute exécution tant que l'horloge système ESP32 n'est pas synchronisée (`tm_year + 1900 >= 2025`), empêchant toute corruption de `m_lastCounterEpoch` au démarrage.
   * **Recalage administratif & anatomie interne de `CounterHelper` (`total_increasing`) dans Domoticz (`v0.2.4` – vérifié sur `domoticz.db` le `2026-12-30`) :**
     * `forceSetPerpetualIndexWh(newWh)` recale immédiatement `m_perpetualIndexWh` tout en ancrant `m_lastTotalKwh0400`, `m_lastH23` et `m_lastCounterEpoch` sur l'état courant.
     * **Mécanisme interne exact de `Domoticz v2026.3` (`MQTTAutoDiscover.cpp` $\rightarrow$ `m_kwh_counter_helper` / `CounterHelper::CheckTotalCounter`) :**
       1. Pour tout capteur MQTT déclaré en `"state_class": "total_increasing"`, Domoticz ne stocke **aucun** offset persistant dans `Preferences`, `UserVariables` ni `KWHStats`. Toute sa persistance sur disque réside exclusivement dans `DeviceStatus.sValue` (`"Watts;CounterWh"`, ex. `'0.280;3830.000'`) et dans l'historique `Meter` (5 min, entiers Wh) / `Meter_Calendar` (`Value` = conso du jour en Wh, `Counter` = index de fin de journée en Wh).
       2. En fonctionnement continu, `m_kwh_counter_helper[unique_id]` maintient **en RAM** deux variables : `m_nLastCounterValue` (dernier index brut reçu en kWh) et `m_CounterOffset` (offset cumulé en kWh), puis écrit à chaque trame :
          $$\text{sValue\_Wh} = \big(\text{Index\_MQTT\_kWh} + m\_\text{CounterOffset}\big) \times 1000$$
       3. **Comportement asymétrique face aux écarts :**
          * *Hausse à chaud ($\text{Nouveau} > m\_\text{nLastCounterValue}$)* : interprétée comme une consommation réelle ; `sValue` augmente d'autant. **Piège critique :** si Domoticz possède déjà une avance de $+\Delta\text{Wh}$ sur la Tour (ex. $+3\text{ Wh}$), ajouter $+\Delta\text{Wh}$ *à chaud* sur la Tour augmente aussi Domoticz de $+\Delta\text{Wh}$ et conserve l'écart intact !
          * *Baisse à chaud ($\text{Nouveau} < m\_\text{nLastCounterValue}$)* : interprétée comme une remise à zéro du capteur physique ; `CounterHelper` augmente `m_CounterOffset` en RAM pour empêcher `sValue` de reculer (provoquant soit un rebond géant `Max_précédent + Nouvel_index` sur forte baisse, soit un offset positif permanent de quelques Wh — parfois fractionnaire ex. `.248` — sur micro-recul avant sauvegarde NVS).
       4. **Boucle d'auto-entretien RAM $\leftrightarrow$ Disque au redémarrage de Domoticz :** si Domoticz redémarre alors que `DeviceStatus.sValue` sur disque est supérieur de $+\Delta\text{Wh}$ à l'index envoyé par la Tour au 1ᵉʳ message MQTT, `CounterHelper::Init()` recrée immédiatement `m_CounterOffset = +\Delta\text{kWh}` en RAM à partir de `DeviceStatus.sValue` !
     * **Procédure déterministe de réalignement à `0 Wh` sans perte d'historique ([repair_theoule_domoticz.py](file:///c:/Users/yakha/OneDrive/Documents/PlatformIO/Projects/GatewaySEM6000/webapp/deploy/repair_theoule_domoticz.py)) :**
       1. `sudo systemctl stop domoticz` *(détruit l'instance `m_kwh_counter_helper` et son `m_CounterOffset` en RAM)*.
       2. `sudo python3 ~/sem6000-web/repair_theoule_domoticz.py --auto-tour-wh --clamp` *(sauvegarde `domoticz.db` + `-wal`, lit en direct l'entier `perpetual_wh` temps réel de la Tour via l'API locale `127.0.0.1:8090/api/state`, force `DeviceStatus.sValue` au format entier strict `"Watts;tour_wh.000"` + `LastLevel = 0`, et plafonne `--clamp` ou purge les points `Meter > tour_wh` du jour courant sans toucher à `Meter_Calendar`)*.
       3. `sudo systemctl start domoticz` *(au 1ᵉʳ message MQTT reçu, `DeviceStatus.sValue == Index_MQTT` $\rightarrow$ `m_CounterOffset = 0.000` en RAM et parité `0 Wh` durable)*.

### Couche 3 : `SEMControlTower` (`v0.3.3`) & `SEMTowerMqttNode` (`v0.2.8`)
Ordonnance dynamiquement le parc de prises par ESP32-S3, publie l'écoute BLE passive vers la Console Web `SEMNetworkController` et alimente Domoticz via MQTT :
* **Séquencement Radio Strict, Scan Passif Continu (`0 % TX`) & Priorité `ZONE_GRISE` :** Une seule connexion GATT BLE à la fois ; entre les sessions GATT, le scanner passif écoute les trames d'annonces SEM6000 et alimente `sem6000/towers/<uid>/passive_scan`. En mode `Sommeil (Réserve auto-réveillable)`, la radio BLE est intégralement coupée (`0 %` scan, `0` session GATT, autorisé uniquement si `Pool == 0`).
* **Pool Dynamique Piloté par `MQTT Retained` :** Chaque Tour exécute les affectations de `sem6000/towers/<uid>/assigned_pool`, acquitte dans `active_pool`, applique les consignes matérielles (`LED`, $P_{\max}$, tarif, purge systématique des schedulers/timers/random internes) et publie `sem6000/plugs/<uid>/energy_mirror` après chaque cycle.
* **Double Profil Wi-Fi Pilotable & Empreinte PIN Salée :** Bascule à distance entre Wi-Fi primaire et secondaire (`wifi_preferred`) avec repli automatique de sécurité à 10 s ; vérification de cohérence inter-tours du PIN 32 bits via une empreinte FNV-1a salée non réversible (`PIN32-#XXXX`).
* **Sélection Multi-Interfaces du Broker MQTT, Failover & Failback TCP (`v0.2.8`, `BKL-009`) :** Préservation intégrale du bootstrap Zéro-Config `mDNS` (`_sem6000-mqtt._tcp` multi-IPv4 testé par sonde TCP LWIP non bloquante `750 ms`), combinée à la politique `sem6000/policies/network` (`Retained`, dérivée automatiquement de `SEM_MQTT_HOSTS` hors `127.0.0.1`) qui redirige à chaud les Tours vers l'interface **Ethernet Primaire** (`.38`), bascule sur l'interface **Wi-Fi Secours** (`.58`) après `25 s` de perte TCP, et revient automatiquement sur l'Ethernet toutes les `5 min` dès sa réapparition (*Failback*), sans incrémenter `mqtt_disconnects` lors d'une bascule volontaire. Côté `SEMNetworkController`, application stricte du délai de grâce `tower_offline_failover_sec` (`180 s`) avant toute recommandation `TOWER_CRASH_FAILOVER`.
* **Mise à Jour Firmware OTA HTTP Sans `Arduino String` (`v0.2.3` – `v0.2.4`) :** Téléchargement HTTP streaming (`<esp_http_client.h>` + `<Update.h>`), suspension temporaire du scan BLE, contrôle de l'octet magique `0xE9` et du `MD5`, anti-rollback au premier `MQTT_EVENT_CONNECTED`, et manifeste déterministe scellé en `.rodata` (`@@SEM6000_FW_MANIFEST|fw=...|tower=...|managed=...|device=...|END@@`) garantissant la cohérence de version entre binaire stagé et Tours en ligne.
* **Observabilité Embarquée à 2 Niveaux & Durcissement Pile `loopTask` (`v0.2.6` – `v0.2.7`, `BKL-013`) :**
  * **Boîte noire NVS & Sondes Niveau 1 permanentes (`sem6000/towers/<uid>/health` Retained, 60 s) :** compteurs persistants `boot_count` / `crash_count` / `last_reset` / `last_crash` (`esp_reset_reason()`), métriques mémoire SRAM fine (`free_b`, `min_free_b`, `largest_block_b`, `psram_free_b`, `stack_min_free_b`), coupures `Wi-Fi` / `MQTT` et compteurs `GATT OK / KO` par prise.
  * **Sondes Niveau 2 débrayables à chaud (`sem6000/policies/observability`) :** autopsie par étape d'échec (`fail_conn`, `fail_auth`, `fail_cmd`), chronométrage GATT (`last_ms`, `avg_ms`, `max_ms`), reports `ZONE_GRISE`, rattrapages `RÉGIME B2`, saut unitaire max Wh et dérive d'horloge interne prise (`drift_s`).
  * **Immunité contre le dépassement de pile au boot (`v0.2.7`) :** tous les tampons de sérialisation JSON Core 1 résident en SRAM statique hors pile et `loopTask` est dimensionnée à `16 Ko` (`SET_LOOP_TASK_STACK_SIZE(16384)`), maintenant **`~12,7 Ko` de marge libre de pile** même sous rafale initiale `MQTT Retained`.

---

## 4. Chantiers Ouverts — Gouvernance du Cycle de Vie du Parc, Arbitrage & Remplacements (Point C)

> [!IMPORTANT]
> ** Principes d'Architecture Retenus (Point C — À implémenter en Couche 3 après qualification d'endurance) :**
>
> 1. **Découplage Tripartite : Poste Métier (`Domoticz IDX`) $\leftrightarrow$ Prise Physique (`MAC`) $\leftrightarrow$ Releveur (`ESP32`)**
>    * L'historique énergétique continu appartient au **Poste Métier** (ex. « Chargeur Vélo », « Lave-Linge », identifié par son `IDX` Domoticz), et non au boîtier plastique SEM6000 ni à la carte ESP32-S3 qui le scrute.
>    * Un état miroir externe (topics **MQTT `Retained`** et/ou dernier index `sValue` lu depuis **Domoticz**) sauvegarde le couple `(IDX, MAC active, perpetualIndexWh, tareOffsetWh, lastEpoch)` hors de la NVS locale d'un ESP32.
>    * **Conséquences directes :**
>      * **Remplacement d'un ESP32-S3 défaillant ou migration d'une prise d'un ESP32 vers un autre :** Le nouvel ESP32 récupère automatiquement le dernier index du poste depuis le miroir MQTT / Domoticz sans remise à zéro ni saut.
>      * **Remplacement d'une prise défaillante par une autre prise (neuve ou ayant déjà servi ailleurs) :** Opération de **Tare d'accostage** à l'enrôlement sur le poste (`Offset_Poste = Index_Poste_Actuel - Compteur_Interne_Nouvelle_Prise`), assurant une continuité 100 % transparente dans Domoticz.
>
> 2. **Enrôlement Sécurisé par PIN Binaire 32 bits & Procédure de Secours Matériel (`exp_25_6`)**
>    * Dès l'enrôlement d'une prise dans le parc de la passerelle, l'ESP32 remplace le PIN usine `0000` par un **PIN binaire 32 bits hors BCD** (ex. dérivé d'un secret passerelle ou configuré, affichant un cadenas rouge 🔒 dans l'application mobile). Cela élimine à la racine tout `setDateTime` sauvage (DST smartphone) et tout `resetConsumptionData` accidentel.
>    * En cas de perte totale des identifiants ou de retrait définitif d'une prise du parc, un **appui long ~10 secondes sur le bouton physique du relais** restaure l'état d'usine et ramène le code PIN à `0000` (`HW 2.0` comme `HW 3.0`).
>
> 3. **État `ATTENTE_ARBITRAGE` avec Rétention `HOLD_DOMOTICZ` à Deux Compartiments (Protection des Statistiques SQLite Domoticz)**
>    * **Problème métier :** Domoticz agrège irréversiblement tout saut d'index reçu dans ses tables court terme (pas de 5 min sur 3 à 7 jours), moyen terme (30 jours) et long terme (totaux mensuels et annuels). Injecter à tort une consommation douteuse polluerait durablement les bilans mensuels et annuels. Parallèlement, la prise physique continue de tourner et d'enchaîner ses bascules horaires pendant que l'humain (potentiellement à distance) prend connaissance de l'alerte.
>    * **Déclencheurs d'arbitrage :** Retour après absence dépassant la profondeur d'historique exploitable, recul du compteur brut `totalKwhWh` (`resetConsumptionData` / `factoryReset`), profil énergétique d'absence aberrant au regard du poste, ou échec d'authentification PIN.
>    * **Mécanique à deux compartiments sous `HOLD_DOMOTICZ` :**
>      Dès l'entrée en `ATTENTE_ARBITRAGE`, la passerelle lève une alerte vers l'utilisateur (notification / capteur d'état Domoticz / MQTT), **suspend l'envoi des index `sValue` du compteur vers Domoticz (`HOLD_DOMOTICZ`)**, mais **continue de relever et de synchroniser normalement la prise** à chaque cycle en séparant trois grandeurs en NVS :
>      1. `m_confirmedBaseWh` : dernier index sain confirmé avant l'incident (déjà connu de Domoticz),
>      2. `m_pendingDoubtfulWh` : énergie reconstruite pendant la fenêtre d'absence douteuse (figée en attente de verdict),
>      3. `m_cleanSinceReturnWh` : énergie saine comptabilisée en temps réel par l'ESP32 **depuis le retour** de la prise (qui continue de s'incrémenter normalement d'heure en heure sans aucune perte, même si l'utilisateur répond plusieurs jours ou semaines plus tard).
>    * **Dénouement à la décision de l'utilisateur (zéro perte du post-retour, zéro pollution SQLite) :**
>      * **Décision « Rejeter l'absence douteuse » :** `m_pendingDoubtfulWh` est écarté ; la passerelle reprend immédiatement les publications vers Domoticz à `m_confirmedBaseWh + m_cleanSinceReturnWh`.
>      * **Décision « Accepter l'historique d'absence » :** `m_pendingDoubtfulWh` est validé ; la passerelle publie vers Domoticz `m_confirmedBaseWh + m_pendingDoubtfulWh + m_cleanSinceReturnWh`.


