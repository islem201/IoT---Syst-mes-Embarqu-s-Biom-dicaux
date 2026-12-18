# Pilulier connecté intelligent : la partie TinyML (Edge Impulse)

**Mini-projet Systèmes Embarqués Biomédicaux, ISIS 2026 · Entraînement et évaluation des 3 modèles d'IA embarquée**

Cette page raconte comment nous avons entraîné les **trois modèles TinyML** du pilulier connecté avec **Edge Impulse** : un modèle pour les constantes vitales (`MAX30102`), un modèle pour le geste d'ouverture de la boîte (`MPU6050`) et un modèle de vision pour reconnaître le médicament (caméra `XIAO ESP32S3 Sense`). Pour chaque capteur, on montre les captures de nos entraînements dans l'ordre où on les a faits, on explique **pourquoi on a choisi chaque paramètre**, puis on **interprète les résultats** (ce qui marche, ce qui ne marche pas, et pourquoi).

> **Cadre pédagogique.** Ce projet est un prototype d'enseignement, pas un dispositif médical. Les classes et les seuils utilisés sont des valeurs de démonstration.

---

## Sommaire
0. [Pourquoi ce projet : contexte, cas clinique et architecture](#0-pourquoi-ce-projet--contexte-cas-clinique-et-architecture)
1. [La démarche Edge Impulse, en bref](#1-la-démarche-edge-impulse-en-bref)
2. [Modèle 1 : constantes vitales (MAX30102)](#2-modèle-1--constantes-vitales-max30102)
3. [Modèle 2 : geste d'ouverture de la boîte (MPU6050)](#3-modèle-2--geste-douverture-de-la-boîte-mpu6050)
4. [Modèle 3 : reconnaissance des médicaments (caméra XIAO ESP32S3)](#4-modèle-3--reconnaissance-des-médicaments-caméra-xiao-esp32s3)
5. [Bilan comparatif des 3 modèles](#5-bilan-comparatif-des-3-modèles)
6. [Ce qu'on retient et pistes d'amélioration](#6-ce-quon-retient-et-pistes-damélioration)

---

## 0. Pourquoi ce projet : contexte, cas clinique et architecture

### 0.1 Le problème en chiffres

Avant de parler d'IA, il faut comprendre **à quoi sert le pilulier**. Il répond à deux problèmes très fréquents du suivi à domicile : **oublier** une prise (inobservance) et **se tromper** de médicament.

| Chiffre | Ce que ça veut dire pour nous | Source |
| :--- | :--- | :--- |
| **≈ 14 millions** de personnes hypertendues en France | Une maladie très fréquente, avec un traitement à prendre tous les jours et à vie | HAS |
| **1 hypertendu traité sur 2** a une pression mal contrôlée | Le traitement est souvent mal suivi, trop intense ou mal adapté : c'est l'observance qui pose problème | HAS |
| **5 à 7 médicaments** par jour en moyenne après 70 ans | Plus il y a de boîtes, plus le risque d'oubli ou de confusion est grand | ANSM / Revue du Praticien |
| **≈ 1 hospitalisation sur 4** après 80 ans est liée aux médicaments (iatrogénie) | Une erreur de prise peut avoir des conséquences graves | Revue du Praticien |
| Les **troubles de la mémoire** sont un facteur de risque de mauvaise prise | Notre public a besoin de rappels et de vérifications automatiques | HAS |
| La HAS conseille de **ne pas changer de marque** en cours de traitement | Quand l'aspect d'un comprimé change (générique), la personne peut se tromper : une vérification **visuelle** du médicament a donc un vrai intérêt | HAS |

### 0.2 Le cas clinique (fictif)

> **Attention : ce cas clinique est entièrement fictif.** Il sert de fil rouge pédagogique pour notre démonstration. Il ne décrit pas un vrai patient et ne remplace pas un avis médical.

**Madame D., 78 ans**, vit seule à son domicile.
- Elle est suivie pour une **pathologie cardiovasculaire** et prend **plusieurs médicaments** chaque jour.
- Elle a de **légers troubles de la mémoire** : il lui arrive d'oublier si elle a déjà pris ses comprimés, ou de confondre deux boîtes.
- Sa **fille**, qui habite loin, souhaite être prévenue en cas de problème (constantes anormales, prise oubliée, mauvais médicament).

**Problématique** : comment aider Madame D. à prendre **le bon médicament au bon moment**, et prévenir un aidant quand quelque chose ne va pas ?

**Ce que le pilulier fait pour elle :**
1. Il **mesure** en continu son pouls et sa SpO2 (MAX30102), et l'IA classe son état.
2. Il **l'alerte** (buzzer, LED, tableau de bord) à l'heure du rappel ou en cas d'anomalie.
3. Il **vérifie** qu'elle ouvre et referme bien la boîte (MPU6050).
4. Il **contrôle** par caméra qu'elle prend **le bon** médicament (FOMO).

Une boîte ouverte ne prouve pas que le bon médicament a été pris : c'est pour ça que la caméra est indispensable en plus du MPU6050.

### 0.3 Les médicaments choisis et le scénario de démonstration

Pour la démo, on a besoin de **trois médicaments** que la caméra doit apprendre à reconnaître. On a choisi des boîtes **faciles à trouver** et **visuellement différentes** :

| Médicament | Ce que c'est en réalité | Aspect dans notre jeu de données | Pourquoi on l'a choisi |
| :--- | :--- | :--- | :--- |
| **DAFALGAN** | Paracétamol (antidouleur, contre la fièvre) | Gélule bicolore rouge et blanche | Forme et couleur très reconnaissables |
| **Doliprane** | Paracétamol aussi, d'une autre marque | Comprimé blanc allongé | Même molécule que DAFALGAN mais un aspect différent : c'est exactement le cas « changement de marque » qui crée des erreurs de prise chez les personnes âgées |
| **PREDNISOLONE** | Corticoïde (anti-inflammatoire) | Petit comprimé blanc rond | Un comprimé blanc lui aussi : c'est le cas le plus difficile à distinguer du Doliprane pour la caméra |

Chaque anomalie détectée par le MAX30102 est associée à un médicament « attendu », pour que la caméra ait une cible à vérifier :

| Classe MAX30102 | Seuil (démo) | Médicament attendu (démo) | Priorité |
| :--- | :--- | :--- | :--- |
| `hypoxie` | SpO2 < 94 % | DAFALGAN | Critique |
| `hypertension` | systolique ≥ 140 ou diastolique ≥ 90 mmHg (tension **simulée**) | Doliprane | Élevée (classe apprise par le modèle, mais ignorée par Node-RED dans la version actuelle, voir 0.8) |
| `tachycardie` | BPM > 100 | PREDNISOLONE | Élevée |
| `normal` | valeurs dans la norme | aucun | Veille |

> **Cette association est fictive et médicalement fausse, volontairement.** Aucun de ces trois médicaments ne traite une hypoxie, une hypertension ou une tachycardie. On s'en sert uniquement pour donner trois « cibles » différentes à la caméra et tester la vérification croisée « anomalie → bon médicament ». Dans un vrai dispositif, le médicament à prendre est fixé par l'**ordonnance** du médecin, jamais déduit d'une mesure. Les seuils sont aussi des valeurs de démonstration : une hypertension se confirme sur plusieurs mesures dans le temps, pas sur une seule. Enfin, ce pilulier est un **prototype pédagogique**, pas un dispositif médical (il faudrait un marquage CE et une validation clinique).

**Le scénario de démo, en une phrase** : le MAX30102 détecte une hypoxie → l'alarme sonne → Madame D. ouvre la boîte (MPU6050 : `ouverture`) → la caméra voit le DAFALGAN attendu (conforme) → elle referme la boîte (MPU6050 : `fermeture`) → la prise est validée, l'alarme s'arrête et l'événement est enregistré.

### 0.4 L'architecture du système

![Architecture du pilulier connecté : Raspberry Pi au centre, entouré des 4 cartes ESP32](https://raw.githubusercontent.com/islem201/IoT---Syst-mes-Embarqu-s-Biom-dicaux/main/wiki/images/tinyml/architecture-pilulier.png)

*Schéma : le Raspberry Pi au centre (broker Mosquitto, Node-RED, Dashboard 2.0), entouré des 4 cartes.*

- **3 cartes FireBeetle ESP32** : la carte 1 (MPU6050, geste d'ouverture), la carte 2 (MAX30102, constantes vitales) et la carte 4 (alarme : buzzer, LED, bouton). Elles parlent au broker en **Wi-Fi**.
- **1 carte Seeed XIAO ESP32S3 Sense** (carte 3, caméra et modèle FOMO). Elle est reliée en **USB** à un PC, et le script `pont_cam.ps1` republie ses résultats dans le broker, car le Wi-Fi de l'école isolait la carte.
- Chaque carte **publie** ses résultats sur ses propres topics MQTT (`esp32/sante/mpu6050/...`, `esp32/sante/max30102/...`, `esp32/sante/medicaments`) et **écoute** ceux qui la concernent (`esp32/alarme/commande` pour l'alarme).
- **Node-RED** reçoit tout, applique les règles de la machine à états et décide quand sonner ou arrêter l'alarme : **l'IA perçoit, Node-RED décide**.
- **Une carte par modèle** : deux bibliothèques Edge Impulse sur la même carte créaient des conflits de compilation, et une panne d'une carte n'arrête pas les autres.

### 0.5 Le câblage des cartes

Sur les **FireBeetle ESP32**, les broches I2C sont marquées **`D/T`** (`GPIO 21`, SDA) et **`C/R`** (`GPIO 22`, SCL). Chaque capteur a **son propre bus I2C** sur sa carte : on ne relie jamais deux ESP32 entre elles.

```mermaid
flowchart LR
    subgraph C1["Carte 1 : FireBeetle ESP32"]
        direction TB
        C1_3V["3V3"]
        C1_GND["GND"]
        C1_SDA["D/T (GPIO 21) SDA"]
        C1_SCL["C/R (GPIO 22) SCL"]
    end
    subgraph MPU["MPU6050 (I2C 0x68, 100 kHz)"]
        direction TB
        M_VCC["VCC"]
        M_GND["GND"]
        M_SDA["SDA"]
        M_SCL["SCL"]
    end
    C1_3V --- M_VCC
    C1_GND --- M_GND
    C1_SDA --- M_SDA
    C1_SCL --- M_SCL

    subgraph C2["Carte 2 : FireBeetle ESP32"]
        direction TB
        C2_3V["3V3"]
        C2_GND["GND"]
        C2_SDA["D/T (GPIO 21) SDA"]
        C2_SCL["C/R (GPIO 22) SCL"]
    end
    subgraph MAX["DFRobot BloodOxygen_S / MAX30102 (I2C 0x57)"]
        direction TB
        X_VCC["VCC"]
        X_GND["GND"]
        X_SDA["SDA"]
        X_SCL["SCL"]
    end
    C2_3V --- X_VCC
    C2_GND --- X_GND
    C2_SDA --- X_SDA
    C2_SCL --- X_SCL
```

| Carte | Composant | Broche du composant | Broche de l'ESP32 |
| :--- | :--- | :--- | :--- |
| **Carte 4 : alarme** | LED rouge (avec résistance 220 Ω) | anode | `GPIO 25` |
| | Buzzer passif GT520 | `S` | `GPIO 27` |
| | Bouton poussoir (acquittement) | une patte vers `GPIO 26`, l'autre vers `GND` | `GPIO 26` en `INPUT_PULLUP` |
| **Carte 3 : caméra** | Caméra OV2640 | déjà intégrée à la XIAO ESP32S3 Sense | câble USB-C vers le PC (`COM6`) |

### 0.6 Le contrat MQTT

Toutes les cartes parlent au même **broker Mosquitto** (`172.18.32.42:1883`). Chacune a **ses propres topics**, ce qui permet de savoir tout de suite d'où vient une information.

| Carte | Topic | Sens | Contenu |
| :--- | :--- | :---: | :--- |
| **MPU6050** | `esp32/sante/mpu6050/etat` | publie | `ouverture`, `fermeture`, `maintenu ouvert`, `maintenue fermet` |
| **MAX30102** | `esp32/sante/max30102/etat` | publie | `normal`, `hypoxie`, `tachycardie`, `hypertension` |
| | `esp32/sante/max30102/bpm` · `.../spo2` · `.../confiance` | publie | valeurs mesurées et confiance de l'IA |
| | `esp32/sante/max30102/sys_bp` · `.../dia_bp` | publie | tension **simulée** |
| | `esp32/sante/max30102/doigt` | publie | `present` / `absent` |
| | `esp32/sante/max30102/online` | publie (LWT) | `1` en ligne, `0` si la carte se déconnecte brutalement |
| | `esp32/sante/max30102/json` | publie | tout regroupé, par exemple `{"classe":"normal","bpm":74,"spo2":98,...}` |
| | `esp32/sante/max30102/tension` | écoute | commande de simulation, par exemple `"150,95"` ou `"reset"` |
| **Caméra** (via `pont_cam.ps1`) | `esp32/sante/medicaments` | publie | JSON : temps d'inférence, FPS, nombre de médicaments par classe, détections |
| | `esp32/sante/camera/image` | publie | image JPEG `240 × 240` pour le direct |
| **Alarme** | `esp32/alarme/commande` | écoute | `ON` / `OFF` envoyé par Node-RED |
| | `esp32/alarme/etat` | publie | `ACTIVE`, `VEILLE`, `ACQUITTEE`, `HORS_LIGNE` |
| | `esp32/alarme/command` | publie | `on` / `off` quand on appuie sur le bouton physique |

> **Petit piège** : `commande` (avec un « e ») va de Node-RED vers l'alarme, et `command` (sans « e ») va du bouton physique vers Node-RED.

Les messages d'état sont envoyés en **retained** : quand Node-RED redémarre, il récupère tout de suite le dernier état connu de chaque carte.

### 0.7 Node-RED et la machine à états

Node-RED est le **cerveau** du système. Les modèles d'IA disent ce qu'ils perçoivent (état du patient, état de la boîte, médicament vu), mais **ce sont des règles fixes dans Node-RED qui décident** de déclencher ou d'arrêter l'alarme. On a choisi des règles plutôt qu'une IA pour cette partie, parce qu'une décision d'alerte doit être **prévisible et explicable**.

```mermaid
stateDiagram-v2
    [*] --> VEILLE
    VEILLE --> ALARME_PROGRAMMEE : heure du rappel (5 s en démo)
    VEILLE --> ALARME_MEDICALE : MAX30102 anormal (hypoxie, hypertension, tachycardie)
    ALARME_PROGRAMMEE --> ALARME_MEDICALE : anomalie vitale prioritaire
    ALARME_PROGRAMMEE --> BOITE_OUVERTE : MPU6050 = ouverture
    ALARME_MEDICALE --> BOITE_OUVERTE : MPU6050 = ouverture
    BOITE_OUVERTE --> VERIFICATION_CAM : la caméra voit un médicament
    VERIFICATION_CAM --> PRISE_VALIDEE : bon médicament puis MPU6050 = fermeture
    VERIFICATION_CAM --> BOITE_OUVERTE : mauvais médicament (l'alarme continue)
    ALARME_PROGRAMMEE --> ACQUITTEE : bouton physique ou bouton du dashboard
    ALARME_MEDICALE --> ACQUITTEE : bouton physique ou bouton du dashboard
    PRISE_VALIDEE --> VEILLE : enregistrement CSV
    ACQUITTEE --> VEILLE : pause anti-rebond (10 s en démo)
```

En clair :
1. **VEILLE** : tout va bien, on attend.
2. Une **alarme** démarre soit à l'heure du rappel, soit parce que le MAX30102 détecte une anomalie. L'anomalie médicale est **prioritaire** sur le simple rappel.
3. Quand le MPU6050 détecte une **ouverture**, on passe en **BOITE_OUVERTE**.
4. La caméra vérifie le médicament. Si c'est **le bon** et que la boîte est **refermée**, la prise est **validée**, l'alarme s'arrête et l'événement est enregistré dans un fichier CSV.
5. Si c'est **le mauvais**, l'alarme continue.
6. À tout moment, on peut **acquitter** l'alarme avec le bouton physique ou depuis le dashboard.

![Flow Node-RED « Pilulier connecté »](https://raw.githubusercontent.com/islem201/IoT---Syst-mes-Embarqu-s-Biom-dicaux/main/wiki/images/tinyml/nodered-flow.png)

*Capture : le flow Node-RED complet du pilulier.*

Comment lire ce flow, de gauche à droite :
- **À gauche, les entrées MQTT** (nœuds violets, tous « Connecté ») : l'état du pilulier (MPU6050), les constantes et la classe IA (MAX30102), le comptage FOMO de la caméra, le statut de l'alarme et le bouton physique. Les images JPEG de la caméra arrivent par une entrée séparée.
- **« Normalisation entrées »** : un seul nœud remet tous les messages au même format avant de les passer au cerveau. Son statut affiche la dernière info reçue (« MAX30102 : tachycardie »).
- **« Cerveau — machine à états »** : c'est ici que tourne la machine à états décrite juste au-dessus. Son statut montre l'état courant : `ALARME_MEDICALE · PREDNISOLONE · 5 s`.
- **« Horloge 1 s »** relance le cerveau chaque seconde pour gérer les minuteurs (rappel, délai avant ouverture, pause anti-rebond). **« Initialisation »** remet tout à zéro au démarrage.
- **« Relais images caméra »** envoie les images directement au dashboard **sans passer par le cerveau** : les images sont lourdes, et la logique n'a besoin que du comptage.
- **À droite, les sorties** : les 5 pages du dashboard (Accueil, Biomédical, Caméra, Pilulier et alarme, Historique), les commandes MQTT vers l'alarme et vers la tension simulée, et l'écriture du **fichier CSV** sur le Raspberry Pi (avec un nœud « Erreur CSV » qui signale si l'écriture échoue).
- **« Routeur actions UI »** renvoie au cerveau les clics sur les boutons du dashboard (acquitter, valider la prise, couper la sonnerie).

### 0.8 Le tableau de bord, page par page

En haut de chaque page, une barre indique **depuis quand chaque carte a envoyé un message** (Pilulier, MAX30102, Caméra, Alarme) avec une pastille verte ou rouge. On voit donc tout de suite si une carte est déconnectée.

#### Page « Constantes » (MAX30102)

![Dashboard : page Constantes](https://raw.githubusercontent.com/islem201/IoT---Syst-mes-Embarqu-s-Biom-dicaux/main/wiki/images/tinyml/dashboard-constantes.png)

- **Les 3 jauges** : fréquence cardiaque `137 bpm` (seuil de tachycardie à 100), SpO2 `95 %` (seuil d'hypoxie à 94 %) et tension `120/80 mmHg`, **simulée** depuis Node-RED.
- **Le cadre « Classification »** : la classe donnée par le modèle Edge Impulse (`tachycardie`) avec une **confiance de 99,6 %**, l'état du capteur (en ligne, doigt posé) et le médicament associé pour la démo (PREDNISOLONE, compartiment 3).
- **Les courbes « Évolution »** sur 5 minutes : les traits pointillés sont les seuils. La courbe du BPM monte au-dessus de 100 à chaque fois qu'on pose le doigt, puis retombe à 0 quand on le retire : ce sont les moments **sans mesure**, pas une vraie chute du pouls.
- **« Tension simulée »** : comme le MAX30102 ne mesure pas la tension, on envoie la valeur à la carte sur `esp32/sante/max30102/tension` pour alimenter le modèle. Dans cette version, Node-RED **ne déclenche pas d'alarme sur la classe `hypertension`**, puisqu'elle repose sur une valeur simulée.
- **« Dernière trame »** : le JSON exact reçu de la carte (`classe`, `bpm`, `spo2`, `sys_bp`, `dia_bp`, `confiance`), utile pour le débogage.

#### Page « Accueil » pendant une alerte

![Dashboard : alerte tachycardie sur la page d'accueil](https://raw.githubusercontent.com/islem201/IoT---Syst-mes-Embarqu-s-Biom-dicaux/main/wiki/images/tinyml/dashboard-accueil-alerte.png)

- **Le bandeau d'alerte** : « Tachycardie détectée », priorité **élevée**. Le médicament à prendre pour la démo est **PREDNISOLONE**, compartiment 3, et l'alarme sonne depuis **01:45**.
- **Les badges** croisent les 3 IA :
  - « Pilulier : fermeture » (MPU6050) ;
  - « Caméra : mauvais médicament (Doliprane) » ;
  - « PREDNISOLONE vu par la caméra : 0 ».
  
  Le système a donc vu un **mauvais** médicament et **pas encore le bon** : la prise n'est pas validée et l'alarme continue. C'est exactement le rôle de la vérification croisée.
- **Le panneau « Pilulier »** montre l'historique du MPU6050 : ouverture à 15:57:11, fermeture à 15:57:18, puis une nouvelle ouverture et fermeture. Les gestes sont bien détectés en quelques secondes.
- **Le panneau « Caméra »** montre l'image en direct avec les détections FOMO : un **point** au centre de chaque médicament reconnu (pas de boîte, voir la section 4.3).
- **Point à améliorer** : la ligne sous le titre indique « pouls à 0 bpm, SpO2 0 % ». Elle reprend la dernière trame reçue au moment de l'alerte, quand le doigt n'était pas posé, alors que le panneau « Constantes » affiche bien `151 bpm`. Il faudrait garder la dernière mesure **valide** dans ce bandeau.

#### Page « Caméra »

![Dashboard : page Caméra avec détection FOMO](https://raw.githubusercontent.com/islem201/IoT---Syst-mes-Embarqu-s-Biom-dicaux/main/wiki/images/tinyml/dashboard-camera.png)

- **L'image en direct** (`240 × 240`) de l'intérieur du pilulier, avec les détections FOMO : ici **DAFALGAN** est détecté (point orange au centre de la gélule). Les étiquettes « Doliprane » plus pâles sont des détections récentes qui s'effacent.
- **« Détections en direct »** : un compartiment par médicament (Doliprane 1, DAFALGAN 2, PREDNISOLONE 3) et la confiance la plus haute pour chacun.
- **« Flux vidéo »**, les chiffres qui comptent pour le TinyML :
  - **Analyse caméra : 5,1 images/s, 106 ms par image.** C'est le temps d'inférence de **FOMO sur la XIAO ESP32S3**, à comparer aux **26 517 ms** de YOLO-Pro : FOMO est environ **250 fois plus rapide**, ce qui confirme le choix de la section 4.3.
  - Images reçues par le dashboard : `4 img/s` (régularité ± 36 ms), délai estimé `≈ 375 ms` entre la caméra et l'écran, `0` reconnexion.
- **« Réglages »** : on peut choisir le nombre d'images envoyées par seconde en MQTT (ici 8). Sans adresse IP, l'image passe par MQTT via le PC relais.

### 0.9 Le scénario réel, vu dans l'historique

![Dashboard : page Historique et observance](https://raw.githubusercontent.com/islem201/IoT---Syst-mes-Embarqu-s-Biom-dicaux/main/wiki/images/tinyml/dashboard-historique.png)

La page **Historique** enregistre chaque événement dans `/home/pi/pilulier_historique.csv` sur le Raspberry Pi (export CSV possible). Elle calcule aussi des **indicateurs d'observance**, ici sur les 33 derniers événements de notre séance de test :

| Indicateur | Valeur | Ce que ça veut dire |
| :--- | :---: | :--- |
| Prises conformes | `50 %` | La moitié des alertes se sont terminées par une prise du **bon** médicament |
| Alarmes | `2` | 2 alertes déclenchées pendant le test |
| Prises validées | `1` | 1 prise validée automatiquement (bon médicament + boîte refermée) |
| Temps de réaction moyen | `50,1 s` | Délai entre le début de l'alarme et la prise validée |
| Mauvais médicament | `2` | 2 fois, la caméra a vu un médicament qui n'était pas celui attendu |
| Tachycardie / Hypoxie | `2` / `0` | Les 2 alertes venaient de tachycardies |
| Rappels pilulier | `1` | 1 relance « pilulier pas encore ouvert » |

**Le scénario complet, lu de bas en haut dans le tableau :**
1. **15:57:37, prise validée** : tachycardie détectée, pilulier refermé et PREDNISOLONE reconnu. Temps de réaction : **50,1 s**. La boucle complète fonctionne.
2. **15:57:51, nouvelle alerte médicale** : une nouvelle tachycardie démarre une deuxième alarme.
3. **15:57:52** : la caméra reconnaît PREDNISOLONE (bon médicament), mais voit aussi un **DAFALGAN**, enregistré comme « mauvais médicament présenté » : le système ne valide pas tant qu'un médicament non attendu est visible.
4. **15:58:02, rappel pilulier** : 10 s après le début de l'alarme, la boîte n'a pas été rouverte, donc Node-RED relance l'utilisateur.
5. **15:58:30 à 16:00:33** : le MAX30102 passe plusieurs fois « hors ligne » puis « de nouveau en ligne ». La surveillance de connexion (LWT et délai sans message) détecte chaque coupure, et les valeurs `0 bpm` correspondent à ces périodes sans capteur. Ça montre que le système sait **signaler une carte qui décroche** au lieu d'afficher de fausses valeurs.

**Ce qu'on en conclut** : la chaîne complète marche de bout en bout (détection d'anomalie, alarme, geste, reconnaissance du médicament, validation, historique), avec un temps de réaction mesuré. Les points faibles visibles sont les **coupures du MAX30102**, probablement des faux contacts ou le doigt retiré trop longtemps, et le cas où **plusieurs médicaments sont visibles en même temps**, qui bloque la validation.

---

## 1. La démarche Edge Impulse, en bref

Pour les trois capteurs, on a suivi le même chemin dans Edge Impulse :

```mermaid
flowchart LR
    A["<b>1. Dataset</b><br/>collecte + étiquetage<br/>découpage train / test"]
    B["<b>2. Impulse</b><br/>fenêtre, fréquence,<br/>entrées / sorties"]
    C["<b>3. Bloc de traitement</b><br/>Raw Data<br/>(features)"]
    D["<b>4. Bloc d'apprentissage</b><br/>réseau de neurones<br/>+ hyperparamètres"]
    E["<b>5. Model testing</b><br/>évaluation sur des données<br/>jamais vues"]
    F["<b>6. Déploiement</b><br/>bibliothèque Arduino<br/>quantifiée int8"]
    A --> B --> C --> D --> E --> F
```

### Petit lexique pour lire les captures

| Terme Edge Impulse | Ce que ça veut dire, simplement |
| :--- | :--- |
| **Training / Test** | Les données d'entraînement servent à apprendre. Les données de test sont mises de côté et ne sont **jamais** montrées au modèle pendant l'apprentissage : c'est notre « examen final ». |
| **Validation set size** | Une partie des données d'entraînement (ici `20 %`) est retirée à chaque entraînement pour vérifier en direct que le modèle ne fait pas que du par cœur. |
| **Training cycles (epochs)** | Le nombre de fois où le modèle revoit toutes les données d'entraînement. Trop peu : il n'a pas fini d'apprendre. Trop : il apprend par cœur (sur-apprentissage). |
| **Learning rate** | La taille des « pas » que fait le modèle pour corriger ses erreurs. Trop grand : il saute partout et ne converge pas. Trop petit : il apprend très lentement. |
| **Batch size** | Le nombre d'exemples traités avant chaque correction des poids. |
| **Quantized (int8)** | Les poids du réseau sont stockés sur 8 bits au lieu de 32 bits : le modèle devient environ 4 fois plus léger et plus rapide, ce qui est indispensable sur un ESP32. |
| **Accuracy** | Le pourcentage de bonnes réponses. |
| **Matrice de confusion** | Un tableau qui montre, pour chaque vraie classe (ligne), ce que le modèle a répondu (colonne). La diagonale verte = les bonnes réponses. |
| **Précision / Rappel / F1** | Précision : « quand le modèle dit X, a-t-il raison ? ». Rappel : « parmi tous les vrais X, combien en a-t-il trouvé ? ». F1 : la moyenne des deux (1,00 = parfait). |
| **mAP@50** | Score des modèles de détection d'objets : une détection compte comme juste si la boîte prédite recouvre au moins `50 %` de la vraie boîte. |

---

## 2. Modèle 1 : constantes vitales (MAX30102)

**Objectif** : à partir de 4 valeurs (`heart_rate`, `spo2`, `sys_bp`, `dia_bp`), classer l'état du patient en `normal`, `hypoxie`, `tachycardie` ou `hypertension`.

### 2.1 Le jeu de données

![Dataset MAX30102 dans Edge Impulse : 6 000 échantillons, 80/20](https://raw.githubusercontent.com/islem201/IoT---Syst-mes-Embarqu-s-Biom-dicaux/main/wiki/images/tinyml/max30102-01-dataset.png)

*Capture 1 : le dataset MAX30102 (4 786 échantillons d'entraînement, 1 214 de test).*

- **6 000 échantillons** au total, **1 500 par classe** : le jeu est parfaitement **équilibré**. Chaque échantillon est une ligne de 4 valeurs (le compteur « 1h 40m 0s » correspond simplement à 6 000 lignes comptées comme 1 seconde chacune).
- Les échantillons sont des **données tabulaires importées en CSV** (noms du type `hypoxie.sample.s106`), construites à partir des plages physiologiques de chaque classe. On a fait ce choix parce qu'il est impossible, en TP, de provoquer une vraie hypoxie ou une vraie tachycardie chez un volontaire, et que le MAX30102 ne mesure pas la tension artérielle (voir la partie limites).
- **Découpage 80 % / 20 %** : 4 786 échantillons pour apprendre, 1 214 pour l'examen final. C'est le découpage classique proposé par Edge Impulse ; avec 6 000 lignes, 20 % de test donnent déjà plus de 300 exemples par classe pour juger le modèle.

### 2.2 L'impulse et le bloc de traitement

![Impulse MAX30102 : 4 features, Raw Data, Classification, 4 classes](https://raw.githubusercontent.com/islem201/IoT---Syst-mes-Embarqu-s-Biom-dicaux/main/wiki/images/tinyml/max30102-02-impulse.png)

*Capture 2 : l'impulse du modèle vital.*

- **Entrée « Features » (pas « Time series »)** : nos 4 valeurs ne sont pas un signal qui évolue dans le temps, mais une photo instantanée de l'état du patient. On utilise donc l'entrée tabulaire, sans fenêtre glissante.
- **Bloc de traitement `Raw Data`** : on n'a pas besoin de FFT ni de filtre, puisque les valeurs sont déjà des grandeurs physiologiques « propres » (BPM, %, mmHg). Les envoyer telles quelles au réseau suffit.
- **Bloc d'apprentissage `Classification`** avec **4 sorties** : `hypertension`, `hypoxie`, `normal`, `tachycardie`.

![Bloc Raw Data du MAX30102 : features d'un échantillon tachycardie](https://raw.githubusercontent.com/islem201/IoT---Syst-mes-Embarqu-s-Biom-dicaux/main/wiki/images/tinyml/max30102-03-raw-data.png)

*Capture 3 : un échantillon `tachycardie` vu par le bloc Raw Data.*

- Sur cet exemple (`tachycardie.sample.s1500`), les features sont `159 BPM, 94,02 % SpO2, 111 / 66 mmHg` : le BPM très élevé est bien ce qui caractérise la tachycardie.
- Avec `Scale axes = 1`, les valeurs sortent du bloc sans modification (*Raw features* = *Processed features*). La remise à l'échelle des 4 grandeurs (StandardScaler) est donc faite au niveau de l'apprentissage.
- **Coût sur la carte : `1 ms` et `16 octets` de RAM** pour ce bloc, c'est négligeable pour un ESP32.

### 2.3 L'entraînement : paramètres choisis et pourquoi

![Entraînement MAX30102 : réglages, architecture Dense 32/16 et résultats](https://raw.githubusercontent.com/islem201/IoT---Syst-mes-Embarqu-s-Biom-dicaux/main/wiki/images/tinyml/max30102-04-entrainement.png)

*Capture 4 : réglages du réseau (à gauche) et performance sur le jeu de validation (à droite).*

| Paramètre | Valeur | Pourquoi ce choix (en clair) |
| :--- | :---: | :--- |
| Training cycles | `100` | Le modèle est tout petit et les données sont simples : 100 passages suffisent pour que la loss descende à 0 sans perdre de temps. Notre premier essai à 30 cycles n'avait pas fini d'apprendre. |
| Learning rate | `0.005` | Assez grand pour converger vite sur un petit réseau. Au premier essai, `0.0005` était trop lent : le modèle stagnait. |
| Batch size | `32` | Valeur standard. Avec 4 786 lignes, cela fait environ 120 corrections par cycle, ce qui donne un apprentissage stable. Le premier essai à `128` corrigeait trop rarement les poids. |
| Validation set | `20 %` | Pour surveiller le sur-apprentissage pendant l'entraînement. |
| Auto-weight classes | désactivé | Inutile : les 4 classes ont exactement 1 500 échantillons chacune. |
| Training processor | `GPU` | Juste pour entraîner plus vite, ça ne change rien au modèle final. |
| Profile int8 model | activé | Pour connaître les performances du modèle quantifié, celui qui tournera vraiment sur l'ESP32. |
| Architecture | `4 → Dense 32 → Dense 16 → 4` | Nos entrées sont 4 nombres indépendants, pas une courbe. Des couches `Dense` (chaque neurone regarde toutes les entrées) sont faites pour ça. Les couches `1D Conv` cherchent des motifs dans une suite de valeurs : elles n'ont aucun sens sur 4 nombres. 32 puis 16 neurones suffisent pour tracer les frontières entre 4 classes. |

### 2.4 Interprétation des résultats

| Configuration | Normalisation | Architecture | Cycles / LR / Batch | Accuracy (validation) | Loss |
| :--- | :--- | :--- | :--- | :---: | :---: |
| Essai 1 (abandonné) | aucune | `1D Conv` + `Dropout` + `Flatten` | `30` / `0.0005` / `128` | `77,2 %` | `0.50` |
| **Essai 2 (retenu)** | **StandardScaler** | **`Dense 32 → Dense 16`** | **`100` / `0.005` / `32`** | **`100 %`** | **`0.00`** |

- **Le modèle retenu atteint `100 %` d'accuracy** sur le jeu de validation, modèle **quantifié int8**. La matrice de confusion est parfaitement diagonale et le **F1 vaut `1,00` pour les 4 classes**. L'aire sous la courbe ROC, la précision, le rappel et le F1 moyens valent tous `1,00`.
- **Le Data explorer** (nuage de points en bas à droite) montre 4 groupes bien séparés, sans aucun point rouge (aucune erreur).
- **Pourquoi on est passé de 77 % à 100 %** : au premier essai, `sys_bp` (105 à 185) avait des valeurs bien plus grandes que `spo2` (82 à 99). Sans normalisation, le réseau « écoutait » surtout la tension et ignorait presque la SpO2, donc il confondait `hypoxie` et `normal` (rappel de `hypoxie` à seulement `35,3 %`). En ramenant les 4 grandeurs à la même échelle et en passant à des couches Dense, chaque variable compte autant.
- **Attention, 100 % ne veut pas dire « modèle parfait »** : nos classes sont définies par des seuils simples (par exemple `SpO2 < 94 %` = hypoxie). Le réseau a donc appris ces seuils, ce qui est facile. Ce score montre que la chaîne TinyML fonctionne de bout en bout (données, entraînement, quantification, déploiement), mais il ne prouve pas que le modèle serait aussi bon sur de vrais patients, avec du bruit de mesure.
- **Sur la carte** : environ `1 ms` d'inférence, `1,3 Ko` de RAM et `14,4 Ko` de Flash. Le modèle est minuscule, il laisse toute la place au Wi-Fi et au MQTT.

---

## 3. Modèle 2 : geste d'ouverture de la boîte (MPU6050)

**Objectif** : à partir de l'accélération sur 3 axes, reconnaître si le couvercle est en train de s'**ouvrir**, de se **fermer**, ou s'il reste **maintenu ouvert** ou **maintenu fermé**.

### 3.1 Le jeu de données

![Dataset MPU6050 : 72 enregistrements de 3 s](https://raw.githubusercontent.com/islem201/IoT---Syst-mes-Embarqu-s-Biom-dicaux/main/wiki/images/tinyml/mpu6050-01-dataset.png)

*Capture 5 : le dataset MPU6050 (60 enregistrements d'entraînement, 12 de test).*

- Ici, ce sont de **vraies mesures** : on a enregistré nous-mêmes les gestes avec le MPU6050 fixé sur la boîte.
- **72 enregistrements de 3 s** (3 min 36 s au total), sur **4 classes** : `ouverture`, `fermeture`, `maintenu ouvert`, `maintenue fermet` (libellé tel qu'il a été saisi dans Edge Impulse, à harmoniser en `maintenue fermée` dans une prochaine version).
- **Découpage 83 % / 17 %** : 60 enregistrements pour l'entraînement, 12 pour le test (3 par classe).
- **Pourquoi 3 s par enregistrement** : un geste d'ouverture ou de fermeture dure environ 1 s. Avec 3 s, on est sûr de capter le geste en entier, avec un peu de calme avant et après.

### 3.2 L'impulse : fenêtre et fréquence

![Impulse MPU6050 : fenêtre 1500 ms, pas 250 ms, 62,5 Hz](https://raw.githubusercontent.com/islem201/IoT---Syst-mes-Embarqu-s-Biom-dicaux/main/wiki/images/tinyml/mpu6050-02-impulse.png)

*Capture 6 : l'impulse du modèle de geste.*

| Paramètre | Valeur | Pourquoi ce choix (en clair) |
| :--- | :---: | :--- |
| Entrées | `accX, accY, accZ` | L'ouverture du couvercle change surtout son orientation par rapport à la gravité : l'accéléromètre suffit, sans gyroscope. Moins d'entrées = modèle plus léger. |
| Window size | `1 500 ms` | Assez long pour contenir un geste complet (environ 1 s), assez court pour réagir vite. |
| Window increase (stride) | `250 ms` | On fait glisser la fenêtre de 250 ms en 250 ms. Chaque enregistrement de 3 s donne ainsi **7 fenêtres** (`(3000 − 1500) / 250 + 1`) : nos 60 enregistrements deviennent environ **420 exemples** d'entraînement. C'est une façon simple de multiplier nos données sans refaire de mesures. |
| Frequency | `62,5 Hz` | Fréquence détectée automatiquement par Edge Impulse à partir de nos enregistrements (une mesure toutes les 16 ms). Un geste humain ne dépasse pas quelques hertz : 62,5 Hz est largement suffisant. |
| Zero-pad data | activé | Si un enregistrement est un peu plus court, on complète avec des zéros au lieu de le jeter. |
| Bloc de traitement | `Raw Data` | On garde la forme du signal telle quelle : c'est elle qui distingue une ouverture (pic puis changement de niveau) d'un état maintenu (signal plat). |
| Sorties | 4 classes | `fermeture`, `maintenue fermet`, `maintenu ouvert`, `ouverture`. |

![Bloc Raw Data du MPU6050 : signal d'une ouverture](https://raw.githubusercontent.com/islem201/IoT---Syst-mes-Embarqu-s-Biom-dicaux/main/wiki/images/tinyml/mpu6050-03-raw-data.png)

*Capture 7 : un enregistrement `ouverture` (la zone grise est une fenêtre de 1,5 s).*

- On voit très bien le geste : au début, `accZ` (bleu) est autour de `+10 m/s²` (la gravité, boîte à plat) ; pendant l'ouverture, la gravité se répartit sur les autres axes et `accX` (rouge) monte vers `+10 m/s²`. Le pic vers `2 300 ms` correspond au couvercle qui arrive en butée.
- **Coût sur la carte : `1 ms` et `1 Ko` de RAM** pour le bloc de traitement.

### 3.3 L'entraînement : paramètres choisis et pourquoi

![Entraînement MPU6050 : réglages, réseau 1D Conv et résultats](https://raw.githubusercontent.com/islem201/IoT---Syst-mes-Embarqu-s-Biom-dicaux/main/wiki/images/tinyml/mpu6050-04-entrainement.png)

*Capture 8 : réglages du réseau et performance sur le jeu de validation.*

| Paramètre | Valeur | Pourquoi ce choix (en clair) |
| :--- | :---: | :--- |
| Training cycles | `120` | Un peu plus que pour le MAX30102, car le réseau est plus gros (convolutions) et les données réelles sont plus bruitées. |
| Learning rate | `0.001` | Plus prudent que pour le MAX30102 : avec peu de données réelles, de petits pas évitent que le modèle « saute » d'une solution à l'autre et apprenne n'importe quoi. |
| Batch size | `32` | Valeur standard, adaptée à nos environ 420 fenêtres. |
| Validation set | `20 %` | Pour surveiller le sur-apprentissage, important avec un petit jeu de données. |
| Training processor | `CPU` | Le modèle est petit, le CPU suffit. |
| Entrée du réseau | `279 features` | 1,5 s × 62,5 Hz ≈ 93 mesures, × 3 axes = 279 valeurs. |
| Architecture | `Reshape (3 colonnes) → 1D Conv 8 filtres → Dropout 0,25 → 1D Conv 16 filtres → Flatten → 4 sorties` | Ici, c'est **le bon cas pour les convolutions** : les données sont une courbe dans le temps, et une `1D Conv` sait repérer un motif (un pic, une montée) où qu'il soit dans la fenêtre. Le `Reshape` remet les 279 valeurs en 93 lignes × 3 axes. Le `Dropout 0,25` éteint au hasard 25 % des neurones pendant l'apprentissage pour éviter le par cœur, très utile avec seulement 60 enregistrements. 8 puis 16 filtres : assez pour reconnaître 4 gestes, tout en restant léger pour l'ESP32. |
| Profile int8 model | activé | Pour mesurer la version quantifiée qui sera embarquée. |

**Résultat sur le jeu de validation (modèle int8)** : accuracy `100 %`, loss `0.00`, F1 de `1,00` pour les 4 classes. Dans le Data explorer, on voit 4 groupes bien séparés, avec un seul point rouge (`fermeture - incorrect`) placé juste entre `fermeture` et `maintenue fermet`.

### 3.4 Le test final et son interprétation

![Model testing MPU6050 : 95,24 % sur le jeu de test](https://raw.githubusercontent.com/islem201/IoT---Syst-mes-Embarqu-s-Biom-dicaux/main/wiki/images/tinyml/mpu6050-05-test.png)

*Capture 9 : résultats sur les 12 enregistrements de test, jamais vus pendant l'entraînement.*

| Métrique (jeu de test) | Valeur |
| :--- | :---: |
| **Accuracy** | **`95,24 %`** |
| Aire sous la courbe ROC | `0,98` |
| Précision moyenne pondérée | `0,96` |
| Rappel moyen pondéré | `0,95` |
| F1 moyen pondéré | `0,95` |

| Vraie classe ↓ / Prédiction → | fermeture | maintenu ouvert | maintenue fermet | ouverture | F1 |
| :--- | :---: | :---: | :---: | :---: | :---: |
| **fermeture** | **89,3 %** | 0 % | 10,7 % | 0 % | `0,94` |
| **maintenu ouvert** | 0 % | **100 %** | 0 % | 0 % | `0,97` |
| **maintenue fermet** | 0 % | 0 % | **100 %** | 0 % | `0,90` |
| **ouverture** | 0 % | 3,6 % | 0 % | **96,4 %** | `0,98` |

**Ce qu'on en comprend :**

- **Le modèle généralise bien** : on passe de `100 %` en validation à `95,24 %` sur des gestes qu'il n'a jamais vus. Une petite baisse est normale ; si on était tombé à 60 %, ça aurait voulu dire qu'il avait appris par cœur.
- **Les 2 erreurs ont la même logique : la fin d'un geste ressemble à un état maintenu.**
  - `fermeture_35` n'est reconnue qu'à `57 %` (4 fenêtres `fermeture`, 3 fenêtres `maintenue fermet`). Les dernières fenêtres de cet enregistrement arrivent après la fermeture : la boîte est déjà posée et immobile, ce qui ressemble exactement à `maintenue fermet`.
  - `ouverture_57` est à `86 %` (6 fenêtres `ouverture`, 1 fenêtre `maintenu ouvert`) : même phénomène, la dernière fenêtre voit une boîte déjà ouverte et immobile.
- **Ce n'est pas gênant pour le pilulier** : ces confusions restent « du bon côté ». Une fermeture lue comme « maintenue fermée » mène au même état final de la boîte. Le modèle ne confond **jamais** une ouverture avec une fermeture, ce qui serait la vraie erreur dangereuse.
- **Le modèle n'est jamais indécis** (colonne `uncertain` à `0 %`), ce qui simplifie la logique côté Node-RED.
- **Côté firmware**, pour ne pas réagir à une seule fenêtre isolée, Node-RED ne change d'état qu'à la publication d'une nouvelle classe par la carte (section 0.7). On pourrait aller plus loin en exigeant 2 fenêtres consécutives identiques avant de valider un geste.

---

## 4. Modèle 3 : reconnaissance des médicaments (caméra XIAO ESP32S3)

**Objectif** : repérer dans l'image de la caméra **quel médicament** est présenté parmi `DAFALGAN`, `Doliprane` et `PREDNISOLONE`, pour vérifier que c'est le bon.

### 4.1 Le jeu de données et l'étiquetage

![Dataset caméra : exemple PREDNISOLONE annoté](https://raw.githubusercontent.com/islem201/IoT---Syst-mes-Embarqu-s-Biom-dicaux/main/wiki/images/tinyml/camera-01-dataset-prednisolone.png)

*Capture 10 : le dataset image (253 images) et une annotation `PREDNISOLONE` (petit comprimé rond).*

![Dataset caméra : exemple Doliprane annoté](https://raw.githubusercontent.com/islem201/IoT---Syst-mes-Embarqu-s-Biom-dicaux/main/wiki/images/tinyml/camera-02-dataset-doliprane.png)

*Capture 11 : une annotation `Doliprane` (comprimé blanc allongé).*

![Annotation DAFALGAN](https://raw.githubusercontent.com/islem201/IoT---Syst-mes-Embarqu-s-Biom-dicaux/main/wiki/images/tinyml/camera-03-annotation-dafalgan.png)

*Capture 12 : une annotation `DAFALGAN` (gélule rouge et blanche).*

- **253 images** prises par nos soins, **200 pour l'entraînement et 53 pour le test** (79 % / 21 %).
- Chaque image a été **annotée à la main** : on trace une boîte autour du médicament et on lui donne son nom. C'est ce qu'il faut pour un modèle de **détection d'objets** (savoir *quoi* et *où*), et pas seulement de classification.
- **Pourquoi plusieurs médicaments sur la même photo** : dans la vraie boîte, les comprimés sont mélangés. On a donc photographié les trois médicaments ensemble, sur le même fond (table en bois), pour que le modèle apprenne à les distinguer les uns des autres et pas juste à reconnaître « un objet blanc sur du bois ».
- **Les trois médicaments sont visuellement distincts** : gélule bicolore rouge et blanche (`DAFALGAN`), comprimé blanc allongé (`Doliprane`), petit comprimé blanc rond (`PREDNISOLONE`). Les deux comprimés blancs sont les plus difficiles à séparer.

### 4.2 Premier essai : YOLO-Pro

![Entraînement YOLO-Pro : réglages et résultats](https://raw.githubusercontent.com/islem201/IoT---Syst-mes-Embarqu-s-Biom-dicaux/main/wiki/images/tinyml/camera-04-entrainement-yolo.png)

*Capture 13 : réglages du modèle YOLO-Pro (à gauche) et résultats en validation et sur la carte (à droite).*

| Paramètre | Valeur | Pourquoi ce choix (en clair) |
| :--- | :---: | :--- |
| Modèle | `YOLO-Pro small (6.9M)` | YOLO est la référence en détection d'objets : on voulait d'abord voir ce qu'un « vrai » détecteur pouvait faire sur nos images. |
| Use pretrained weights | activé | Le modèle a déjà appris à voir des formes sur des millions d'images ; on ne fait que l'adapter à nos 3 médicaments (*transfer learning*). Indispensable avec seulement 200 images. |
| Freeze backbone | désactivé | On laisse tout le réseau s'adapter, car nos objets (petits comprimés blancs) sont très différents des images génériques. |
| Training cycles | `120` | Les modèles de vision apprennent plus lentement que les petits réseaux des capteurs. |
| Early stopping start epoch | `10` | L'entraînement peut s'arrêter tout seul après l'époque 10 si le score ne progresse plus, pour éviter le sur-apprentissage. |
| Learning rate | `0.0005` | Petit, car on ajuste un modèle pré-entraîné : de gros pas « casseraient » ce qu'il sait déjà. |
| Batch size | `16` | Plus petit que pour les capteurs, car chaque image prend beaucoup de mémoire sur le GPU. |
| Spatial augmentation | `Low (RandomCropAndResize)` | Edge Impulse recadre et redimensionne un peu les images au hasard, pour simuler un médicament plus ou moins centré ou proche. Ça crée de la variété sans nouvelles photos. |
| Color space augmentation | `Low` | Petites variations de couleur et de luminosité, pour supporter les changements d'éclairage. Réglé sur « faible » pour ne pas transformer la gélule rouge en autre chose. |
| Architecture type | `No Attention with ReLU` | Version la plus simple et la plus légère proposée, la plus adaptée à un microcontrôleur. |
| Entrée | `96 × 96` RGB (`27 648 features`) | 96 × 96 × 3 couleurs. On avait choisi une petite image pour tenir dans la mémoire de l'ESP32. |

**Résultats YOLO-Pro :**

| Métrique | Validation (int8) | Test (float32) |
| :--- | :---: | :---: |
| **mAP@50** | **`0,74`** | **`0,91`** |
| mAP (moyenne sur IoU 0,50 à 0,95) | `0,32` | `0,50` |
| mAP@75 | `0,22` | `0,50` |
| Rappel (`max_detections = 100`) | `0,47` | `0,57` |
| Précision (legacy) | `73,5 %` | `54,0 %` |

| Coût sur la carte (EON Compiler, RAM optimisé) | Valeur |
| :--- | :---: |
| **Temps d'inférence** | **`26 517 ms`** |
| RAM maximale | `296 Ko` |
| Flash | `7,1 Mo` |

![Model testing YOLO-Pro sur le jeu de test](https://raw.githubusercontent.com/islem201/IoT---Syst-mes-Embarqu-s-Biom-dicaux/main/wiki/images/tinyml/camera-05-test-yolo.png)

*Capture 14 : résultats image par image sur le jeu de test.*

**Ce qu'on en comprend :**

- **Le modèle reconnaît bien *quel* médicament c'est** : sur le jeu de test, la plupart des images `DAFALGAN` sont à `99 %` et les images `Doliprane` entre `80 %` et `99 %`. Le mAP@50 de `0,91` sur le test confirme que, quand il trouve un médicament, il le place au bon endroit et lui donne le bon nom.
- **Mais il en rate beaucoup** : le rappel n'est que de `0,47` en validation et `0,57` en test. Concrètement, le modèle ne trouve qu'environ **un médicament sur deux**. Une image `DAFALGAN` est même complètement ratée (`0 %`, ligne rouge).
- **Pourquoi ce rappel faible ?**
  1. **L'image `96 × 96` est trop petite** : nos comprimés n'y occupent que quelques pixels. Le score `mAP@[area=small]` (`0,33` en validation) le montre : tous nos objets sont classés « petits », et les petits objets sont justement les plus durs à détecter.
  2. **Annotations incomplètes** : sur plusieurs images, on n'a encadré que le médicament « cible » alors que les deux autres sont aussi visibles (voir les captures 10 à 12). Pour le modèle, les comprimés non encadrés sont du « fond ». On lui apprend donc à ignorer des médicaments qu'il devrait trouver, ce qui fait baisser le rappel.
  3. **Peu d'images** : 200 images pour 3 classes, c'est peu pour un détecteur de cette taille.
- **Les valeurs `-1,00`** (`area = medium` ou `large`) ne sont pas des erreurs : elles indiquent simplement qu'il n'y a aucun objet de cette taille dans le jeu.
- **Le vrai problème, c'est la carte** : `26,5 secondes` par image et `7,1 Mo` de Flash. Une seule analyse prendrait presque une demi-minute, et le modèle ne tient pas dans la mémoire Flash de la XIAO ESP32S3 aux côtés du firmware. **YOLO-Pro n'est donc pas déployable**, même avec de bons scores.

### 4.3 Le modèle retenu : FOMO

Ces résultats nous ont fait passer à **FOMO (`MobileNetV2 0.35`)**, le détecteur d'objets d'Edge Impulse pensé pour les microcontrôleurs.

| Choix | Pourquoi (en clair) |
| :--- | :--- |
| **FOMO au lieu de YOLO** | FOMO ne dessine pas de boîte : il découpe l'image en une grille et dit, case par case, quel objet s'y trouve (il donne le **centre** de chaque objet). Pour le pilulier, savoir **quel** médicament est présent et **combien** il y en a suffit : on n'a pas besoin de la boîte exacte. En échange, le modèle est beaucoup plus petit et plus rapide. |
| **`MobileNetV2 0.35`** | Le « 0.35 » veut dire qu'on garde 35 % des filtres du MobileNetV2 complet : c'est la version légère, faite pour tenir dans la RAM et la Flash d'un ESP32-S3. |
| **Image `160 × 160` au lieu de `96 × 96`** | FOMO coûte beaucoup moins cher que YOLO, ce qui nous permet d'agrandir l'image. Avec FOMO, la grille de sortie fait 1/8 de l'image : en `160 × 160`, on obtient une grille de `20 × 20` cases, contre `12 × 12` en `96 × 96`. Nos petits comprimés sont donc beaucoup mieux « vus », ce qui répond directement au problème de rappel de YOLO. |
| **Mode `Squash`** | La caméra donne une image `240 × 240` qu'on réduit en `160 × 160` sans la recadrer : on ne risque pas de couper un médicament placé au bord de l'image. |
| **Quantification `int8`** | Obligatoire pour la vitesse et la mémoire sur la XIAO. |

- **Mesure sur la carte** : le dashboard affiche une analyse caméra de **5,1 images/s, soit environ 106 ms par image** (section 0.8). C'est environ **250 fois plus rapide** que YOLO-Pro (26 517 ms) : FOMO rend la détection utilisable en temps réel.
- Le modèle FOMO tourne en continu sur la XIAO ESP32S3 : la carte envoie à chaque image le temps d'inférence (`inf_ms`), les images par seconde (`fps`) et le nombre de médicaments détectés par classe (`counts`, `dets`), affichés en direct dans le tableau de bord « Caméra Live IA » de Node-RED (section 0.8).
- Pour la suite, on vise un jeu de **400 à 600 images** où **tous** les médicaments visibles sont annotés, ce qui corrige les deux causes principales du rappel faible observé avec YOLO.

---

## 5. Bilan comparatif des 3 modèles

| | MAX30102 (constantes) | MPU6050 (geste) | Caméra (médicaments) |
| :--- | :--- | :--- | :--- |
| **Type de tâche** | Classification tabulaire | Classification de série temporelle | Détection d'objets |
| **Données** | 6 000 lignes CSV générées à partir de plages physiologiques | 72 enregistrements réels de 3 s | 253 photos annotées à la main |
| **Entrée du réseau** | 4 valeurs | 279 valeurs (1,5 s × 3 axes) | Image RGB |
| **Architecture** | `Dense 32 → Dense 16` | `1D Conv 8 → Dropout → 1D Conv 16` | YOLO-Pro testé, **FOMO MobileNetV2 0.35** retenu |
| **Cycles / LR / Batch** | `100` / `0.005` / `32` | `120` / `0.001` / `32` | `120` / `0.0005` / `16` (YOLO) |
| **Résultat clé** | `100 %` en validation (int8) | `100 %` en validation, **`95,24 %` en test** | YOLO : mAP@50 `0,74` (val), `0,91` (test), rappel `0,47` à `0,57` |
| **Sur la carte** | ~`1 ms`, `1,3 Ko` RAM, `14,4 Ko` Flash | `1 ms` de traitement, `1 Ko` RAM | YOLO : `26 517 ms`, `7,1 Mo` Flash → non déployable · **FOMO : ~`106 ms` (5,1 img/s)** |

**Ce que montre ce tableau** : plus la donnée est « riche » (4 nombres → une courbe → une image), plus le modèle doit être gros, plus il faut de données, et plus il est difficile de le faire tenir sur un microcontrôleur. Le choix de l'architecture dépend d'abord **de la forme des données** : `Dense` pour des nombres indépendants, `1D Conv` pour une courbe dans le temps, réseau de vision pré-entraîné pour une image.

---

## 6. Ce qu'on retient et pistes d'amélioration

**Ce qu'on a appris**

- **Normaliser les données change tout** quand les grandeurs n'ont pas la même échelle (MAX30102 : de `77,2 %` à `100 %`).
- **Choisir l'architecture selon la forme des données** : les convolutions sont inutiles sur 4 nombres, mais idéales sur un signal d'accéléromètre.
- **La fenêtre glissante multiplie les données** : 60 enregistrements réels deviennent environ 420 exemples, ce qui a suffi pour atteindre `95 %` en test sur le MPU6050.
- **Toujours regarder le jeu de test, pas seulement la validation** : le MPU6050 passe de `100 %` à `95,24 %`, et c'est ce second chiffre qui est honnête.
- **Un bon score ne suffit pas en TinyML** : YOLO-Pro reconnaissait correctement les médicaments, mais `26 s` par image et `7,1 Mo` de Flash le rendent inutilisable sur la carte. Il faut toujours regarder la ligne *On-device performance*.
- **La qualité des annotations compte autant que la quantité d'images** : un médicament visible mais non encadré apprend au modèle à l'ignorer.

**Pistes d'amélioration**

- **MAX30102** : entraîner le modèle sur de vrais signaux PPG (bruités, avec des mouvements du doigt) plutôt que sur des valeurs générées, pour qu'il apporte plus qu'une simple règle de seuils. La tension, non mesurée par le MAX30102, devrait venir d'un vrai tensiomètre.
- **MPU6050** : enregistrer plus de gestes, par plusieurs personnes et à différentes vitesses, et lisser la décision sur 2 ou 3 fenêtres consécutives pour supprimer les confusions de fin de geste.
- **Caméra** : annoter tous les médicaments visibles sur chaque image, atteindre 400 à 600 images, varier l'éclairage et le fond, et ajouter une classe pour chaque nouveau médicament ou changement de marque.
- **Uniformiser les libellés** : `maintenue fermet` → `maintenu ferme` dans Edge Impulse, le firmware et Node-RED.

---

**Équipe** : GHAZOUANI Mohamed Islem · DAHEN Dhouha · SAMB Aminata · ISIS Castres, FIE4 (2026-2027)

**Références** : [Documentation Edge Impulse](https://docs.edgeimpulse.com/) · [FOMO : Object detection for constrained devices](https://docs.edgeimpulse.com/docs/edge-impulse-studio/learning-blocks/object-detection/fomo-object-detection-for-constrained-devices) · [DFRobot MAX30102](https://wiki.dfrobot.com/sen0344/docs/19237) · [HAS : hypertension artérielle de l'adulte](https://www.has-sante.fr/jcms/c_2680281/fr/hypertension-arterielle-de-l-adulte-depister-tot-traiter-mieux) · [HAS : risques liés à la prise des médicaments](https://www.has-sante.fr/upload/docs/application/pdf/2018-03/fiche_repere_prise_de_medicaments_volet_resi_aut_decembre_2016_pdf.pdf) · [Revue du Praticien : médicaments chez les personnes âgées](https://www.larevuedupraticien.fr/article/bon-usage-des-medicaments-chez-les-personnes-agees) · [ANSM : bon usage chez les personnes âgées](https://ansm.sante.fr/dossiers-thematiques/bon-usage-du-medicament/bon-usage-des-medicaments-chez-les-personnes-agees)
