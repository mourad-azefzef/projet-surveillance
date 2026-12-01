# Surveillance intelligente d'un local technique

Système IoT qui surveille un local technique (température, humidité, bruit, lumière, flamme, gaz), déclenche une alarme verrouillée avec ventilateur, et présente les mesures sur un site web avec historique et diagnostic par une IA locale.

**Auteurs :** Mahdi Bousnina, Mourad Azefzef

**Statut :** prototype pédagogique. Les seuils de flamme et de gaz restent à calibrer avec des tests réels.

---

## Sommaire

1. [Fonctionnalités](#1-fonctionnalités)
2. [Architecture](#2-architecture)
3. [Matériel](#3-matériel)
4. [Câblage](#4-câblage)
5. [Logique de l'alarme](#5-logique-de-lalarme)
6. [Communication MQTT](#6-communication-mqtt)
7. [Raspberry Pi : services et fichiers](#7-raspberry-pi--services-et-fichiers)
8. [API du site](#8-api-du-site)
9. [Intelligence artificielle](#9-intelligence-artificielle)
10. [Installation](#10-installation)
11. [Utilisation au quotidien](#11-utilisation-au-quotidien)
12. [Dépannage](#12-dépannage)
13. [Sécurité](#13-sécurité)
14. [Limites et améliorations](#14-limites-et-améliorations)
15. [Structure du dépôt](#15-structure-du-dépôt)

---

## 1. Fonctionnalités

- Surveillance continue de six mesures : température, humidité, niveau sonore, luminosité, flamme et gaz (hydrogène).
- **Alarme verrouillée** : une fois déclenchée, elle reste active, même si la cause disparaît, jusqu'à un arrêt volontaire.
- **Deux niveaux d'alarme**, avec des signaux LED rouge et buzzer différents :
  - grave (gaz, flamme, température, humidité) : bips rapides ;
  - léger (bruit, obscurité) : deux bips, puis une pause.
- **Ventilateur** commandé par relais : il démarre seulement pour une alarme grave, et s'arrête seulement à l'arrêt de l'alarme.
- **Trois façons d'arrêter l'alarme** : bouton physique, clavier à code, site web avec code.
- **Confirmation** des seuils par une durée, pour éviter les fausses alarmes dues à des pics brefs.
- **Silence par cause** : après un arrêt, seule la cause présente est mise en silence. Une autre cause redéclenche l'alarme.
- Site web : tableau de bord en direct, page Historique (10 s, 1 h, 24 h, 7 j, 30 j), export CSV, journal des événements.
- Diagnostic écrit par une IA locale (Gemma 3 1B), séparée de la sécurité.
- Affichage numéroté des mesures dans le Moniteur série (115200 bauds).

---

## 2. Architecture

```
 Capteurs ──► ESP32 ──Wi-Fi / MQTT──► Raspberry Pi ──► Navigateur
                ▲                       │
 Bouton, clavier                        ├─ Mosquitto  (broker MQTT)
 LED, buzzer, relais  ◄─────────────────├─ Flask      (site + API, app.py)
                                        ├─ SQLite     (historique 30 jours)
                                        └─ Gemma 3 1B (diagnostic, llama.cpp)
```

**Principe de séparation :**
- L'**ESP32** mesure, décide et agit en temps réel, avec des règles fixes.
- Le **Raspberry Pi** reçoit, stocke, affiche et explique. Il ne décide pas de l'alarme.
- L'**IA** n'intervient pas dans la sécurité : si elle est lente, fausse ou arrêtée, l'alarme et le ventilateur fonctionnent quand même.

---

## 3. Matériel

| Composant | Rôle |
|---|---|
| ESP32 WROOM-32 (carte de développement) | Lit les capteurs, décide de l'alarme, publie en MQTT |
| DHT22 | Température et humidité |
| KY-038 | Niveau sonore (sortie analogique) |
| LDR | Luminosité |
| Capteur de flamme | Détection de flamme |
| MQ-8 | Gaz (hydrogène), alimenté en 5 V |
| LED verte, LED rouge | Verte : pas d'alarme. Rouge : alarme |
| Buzzer | Signal sonore |
| Module relais 5 V | Commande du ventilateur |
| Ventilateur 5 V | Ventilation en cas de risque |
| Bouton KY-004 | Arrêt physique de l'alarme |
| Clavier matriciel 4×3 (7 broches) | Arrêt par code |
| 2 résistances de 10 kΩ | Pont diviseur du MQ-8 |
| Raspberry Pi 4 (Debian 13) | Broker MQTT, site, base de données, IA |

---

## 4. Câblage

Les entrées analogiques utilisent des broches **ADC1** (32 à 39), car l'ADC2 ne fonctionne pas quand le Wi-Fi est actif. Les GPIO 34 et 35 sont des entrées seulement.

| Élément | Broche ESP32 | Remarque |
|---|---|---|
| DHT22 | GPIO 4 | Alimenté en 3,3 V |
| KY-038 (AO) | GPIO 35 | Mesure de l'amplitude sur 50 ms |
| LDR | GPIO 34 | Entrée seulement |
| Capteur de flamme | GPIO 32 | |
| MQ-8 (AO) | GPIO 33 | Par pont diviseur, voir ci-dessous |
| Bouton KY-004 | GPIO 26 | |
| Buzzer (+) | GPIO 25 | |
| LED verte | GPIO 18 | |
| LED rouge | GPIO 19 | |
| Relais (S) | GPIO 27 | Relais actif à l'état haut |
| Clavier, lignes 1 à 4 | GPIO 13, 14, 16, 17 | |
| Clavier, colonnes 1 à 3 | GPIO 21, 22, 23 | |

### MQ-8 (gaz)

- VCC sur **VIN** (5 V), GND sur GND, DO non branché.
- Pont diviseur pour protéger l'ESP32 (3,3 V maximum) :

```
AO ──[10 kΩ]──┬── GPIO 33
              │
            [10 kΩ]
              │
             GND
```

- Avec ce pont, GPIO 33 reçoit environ 2,5 V quand AO sort 5 V.
- Le capteur a besoin d'environ 2 minutes de chauffe avant une lecture stable.

### Relais et ventilateur

- Module relais : VIN sur +, GND sur −, GPIO 27 sur S.
- COM sur le 5 V, NO sur le fil rouge du ventilateur, fil noir du ventilateur sur GND, NC non branché.
- Constante du sketch : `RELAIS_ACTIF_A_LOW false` (module actif à l'état haut).

### Clavier 4×3

Le brochage varie selon le fabricant. Repère lignes et colonnes avec un multimètre en test de continuité avant de câbler.

---

## 5. Logique de l'alarme

### Seuils et confirmations

| Cause | Condition | Confirmation | Niveau |
|---|---|---|---|
| Température | supérieure à 35 °C | 10 s | grave |
| Humidité | supérieure à 80 % | 10 s | grave |
| Flamme | valeur inférieure à 1000 | 1 s | grave |
| Gaz (MQ-8) | valeur supérieure à la référence + 500 | 2 s | grave |
| Bruit | amplitude supérieure à 1000, 4 détections en 2 s | fenêtre de 2 s | léger |
| Obscurité | seuil 500 | 3 s | léger |

La référence du gaz est mesurée une fois la chauffe terminée (`CHAUFFE_GAZ`, 120 s).

### Déclenchement, verrouillage et arrêt

1. Une condition reste vraie pendant sa durée de confirmation : l'alarme se déclenche et se **verrouille**.
2. LED rouge et buzzer jouent le motif correspondant au niveau (grave si au moins une cause grave est présente).
3. Si une cause grave est présente, le **ventilateur** démarre et reste en marche.
4. L'arrêt se fait par :
   - le **bouton** physique ;
   - le **clavier** : taper `0000` (`*` ou `#` efface la saisie) ;
   - le **site web** : saisir le code dans la boîte qui apparaît pendant l'alarme.
5. À l'arrêt : LED rouge et buzzer s'éteignent, le ventilateur s'arrête, la LED verte revient.
6. Les causes présentes à ce moment sont mises en silence. Une nouvelle cause redéclenche l'alarme.

### Signaux

| Niveau | LED rouge et buzzer |
|---|---|
| Grave | 120 ms allumé, 120 ms éteint, en boucle |
| Léger | 250 ms allumé, 150 ms éteint, 250 ms allumé, 900 ms éteint |

### Autres comportements

- Le bruit n'est plus écouté pendant que l'alarme est verrouillée, ni pendant 500 ms après, pour ne pas réagir au buzzer.
- Au démarrage, le sketch indique la cause du dernier redémarrage (utile pour repérer une coupure d'alimentation, par exemple au démarrage du ventilateur).
- Dans le Moniteur série, les mesures s'affichent une par ligne, numérotées de 1 à 9 : température, humidité, bruit, luminosité, flamme, gaz, alarme, ventilateur, état Wi-Fi et MQTT.

---

## 6. Communication MQTT

- Broker : Mosquitto sur le Raspberry Pi, port 1883, avec identifiant et mot de passe.
- L'ESP32 publie un message JSON **chaque seconde** sur `local/mesures`.
- Le site envoie des commandes sur `local/commandes` : `reset`, `test`, `on`, `off`.

Le JSON contient notamment les mesures, l'état de l'alarme et ses causes, et l'état du ventilateur et sa raison (`ventilateur`, `raison_ventilateur`, `gaz`, `gaz_reference`, `gaz_pret`, `gaz_detecte`, `cause_gaz`…).

---

## 7. Raspberry Pi : services et fichiers

| Élément | Emplacement | Rôle |
|---|---|---|
| `app.py` | `~/dashboard/` | Serveur Flask : réception MQTT, base SQLite, API, appel de l'IA, arrêt par code |
| `index.html` | `~/dashboard/static/` | Tableau de bord |
| `historique.html` | `~/dashboard/static/` | Page Historique |
| Base SQLite (`.db`) | `~/dashboard/` | Tables `mesures` et `evenements`, conservées 30 jours |
| `dashboard.service` | `/etc/systemd/system/` | Lance le site au démarrage |
| `gemma.service` | `/etc/systemd/system/` | Lance `llama-server` sur `127.0.0.1:8080` |
| `/etc/dashboard.env` | `/etc/` | Mots de passe et `CODE_ARRET` (droits 600) |
| `/etc/mosquitto/passwd` | `/etc/mosquitto/` | Utilisateurs MQTT |
| Modèle Gemma 3 1B (`.gguf`) | dossier llama.cpp | Modèle de l'IA (Q4_K_M) |

### Ce que fait `app.py`

1. Se connecte à Mosquitto et s'abonne à `local/mesures`.
2. Garde l'état courant et un historique récent en mémoire.
3. Enregistre une mesure toutes les 10 s (ou à chaque changement) et chaque événement (alarme, ventilateur, commande, diagnostic IA).
4. Supprime les données de plus de 30 jours.
5. Sert les pages web et l'API.
6. Envoie les commandes à l'ESP32.
7. Demande un diagnostic à Gemma.

### Tableau de bord

- Cartes : température, humidité, son, lumière, flamme, gaz (MQ-8), ventilateur.
- Bandeau d'alarme avec boîte de saisie du code (visible seulement quand l'alarme est active).
- Boutons : arrêter l'alarme, tester l'alarme, désactiver la surveillance.
- Carte du diagnostic de l'IA, graphiques, page adaptée aux téléphones.

### Historique

- Périodes : 10 s, 1 h, 24 h, 7 j, 30 j.
- Statistiques, courbes avec zones d'alarme et bandeau du ventilateur.
- Journal des événements filtrable (alarmes, ventilateur, commandes, IA, système).
- Export CSV.

---

## 8. API du site

| Route | Méthode | Rôle |
|---|---|---|
| `/` | GET | Tableau de bord |
| `/api/etat` | GET | Dernières mesures, alertes, seuils, état MQTT |
| `/api/ia` | GET, POST | Diagnostic de l'IA |
| `/api/commande` | POST | Commandes à l'ESP32 (test, etc.) |
| `/api/arret` | POST | Arrêt de l'alarme **si le code est correct** |
| `/historique` | GET | Page Historique |
| `/api/historique/mesures` | GET | Mesures d'une période |
| `/api/historique/evenements` | GET | Journal, avec filtre par type |
| `/api/historique/export.csv` | GET | Export CSV |

Le code d'arrêt est vérifié **côté serveur** (`/api/arret`). La page seule ne peut pas contourner la vérification.

---

## 9. Intelligence artificielle

- **Modèle :** Gemma 3 1B (quantifié Q4_K_M), exécuté en local avec llama.cpp (`llama-server`).
- **Rôle :** à chaque alarme, et à la demande, `app.py` envoie au modèle les mesures, les seuils, l'état du ventilateur et les règles du système. Le modèle écrit un diagnostic en français.
- **Performance sur le Raspberry Pi 4 :** environ 4 jetons par seconde, soit 30 à 40 secondes par diagnostic.
- **Place dans le système :** hors de la boucle de sécurité. L'alarme, le ventilateur et l'arrêt ne dépendent que des règles fixes de l'ESP32.
- **Limites :** petit modèle, il peut se tromper ou inventer. Son texte est une aide à la lecture, pas une vérité. Il ne prédit rien et n'apprend pas des données : il reformule ce qu'on lui donne.

---

## 10. Installation

### 10.1 ESP32

1. Installer l'Arduino IDE (version 2.x) et le support des cartes ESP32.
2. Installer les bibliothèques : **PubSubClient**, **DHT sensor library** (Adafruit, avec son Adafruit Unified Sensor) et **Keypad** (Mark Stanley).
3. Ouvrir `surveillance_local_mqtt/surveillance_local_mqtt.ino`.
4. Renseigner dans le sketch, sans les publier : le nom et le mot de passe du Wi-Fi, l'adresse du broker MQTT, l'utilisateur et le mot de passe MQTT.
5. Choisir la carte **ESP32 Dev Module** et le port, puis téléverser.
6. Ouvrir le Moniteur série à **115200 bauds** pour lire les mesures.

### 10.2 Raspberry Pi

1. Installer les paquets : `mosquitto`, `mosquitto-clients`, Python 3 avec `flask` et `paho-mqtt`.
2. Configurer Mosquitto avec un utilisateur et un mot de passe (`mosquitto_passwd`), et autoriser les connexions du réseau local.
3. Copier `app.py` dans `~/dashboard/`, et `index.html` et `historique.html` dans `~/dashboard/static/`.
4. Créer `/etc/dashboard.env` (droits 600) avec les mots de passe MQTT et, si besoin, `CODE_ARRET=...` (par défaut `0000`).
5. Installer llama.cpp et le modèle Gemma 3 1B, puis créer `gemma.service`.
6. Créer `dashboard.service`, puis :

```bash
sudo systemctl enable --now mosquitto gemma dashboard
```

### 10.3 Réseau

L'ESP32 et le Raspberry Pi doivent être sur **le même réseau**. Dans notre montage, il s'agit du point d'accès Wi-Fi du PC (`MAHDI8220`), avec le Raspberry Pi à l'adresse `192.168.137.135`. Le Pi doit être configuré pour se connecter à ce réseau en priorité (commande `nmcli`), sinon il peut rejoindre un autre Wi-Fi et l'ESP32 ne le trouve plus.

---

## 11. Utilisation au quotidien

Les services démarrent seuls, il n'y a aucune commande à taper.

**Démarrage :**
1. Allumer le PC et activer le point d'accès Wi-Fi.
2. Brancher le Raspberry Pi, attendre 1 à 2 minutes.
3. Brancher l'ESP32.
4. Ouvrir `http://192.168.137.135:5000` dans le navigateur.

**Arrêt :**
1. Éteindre le Pi proprement : `sudo shutdown -h now`.
2. Débrancher l'ESP32 et les alimentations.

**Commandes utiles sur le Pi :**

```bash
sudo systemctl status dashboard gemma mosquitto --no-pager   # état des services
sudo systemctl restart dashboard                             # relancer le site
journalctl -u dashboard -n 20 --no-pager                     # messages du site
python3 -m py_compile ~/dashboard/app.py && echo "app.py OK" # vérifier app.py
```

---

## 12. Dépannage

| Problème | Cause probable | Action |
|---|---|---|
| Le site ne répond pas | Pi sur un autre réseau, ou service arrêté | Vérifier l'IP du Pi, `systemctl status dashboard` |
| MQTT code -2 depuis l'ESP32 | ESP32 et Pi sur des réseaux différents | Mettre les deux sur le même réseau |
| MQTT « not authorised » | Droits du fichier de mots de passe | `chown root:mosquitto` et `chmod 640` sur `/etc/mosquitto/passwd` |
| MQ-8 bloqué à 4095 | Pont diviseur absent ou mal câblé | Reprendre le pont : 10 kΩ en haut, 10 kΩ en bas vers GND |
| KY-038 toujours à 0 | AO non branché sur GPIO 35 | Vérifier le fil AO |
| Le ventilateur ne marche pas | Polarité du relais | Régler `RELAIS_ACTIF_A_LOW` |
| L'ESP32 redémarre au démarrage du ventilateur | Chute de tension sur l'USB | Alimenter le ventilateur séparément |
| `Keypad.h` introuvable | Bibliothèque non installée | Installer **Keypad** dans le gestionnaire de bibliothèques |
| Valeurs de température irréalistes | DHT22 près d'une source de chaleur ou défaillant | Éloigner le capteur du MQ-8, vérifier le câblage |
| Fichier tronqué après copier-coller | Fichier trop long | Copier avec `scp` plutôt que par collage dans nano |

---

## 13. Sécurité

- **Ne jamais publier** les mots de passe Wi-Fi et MQTT. Ils sont dans le sketch : les remplacer par des valeurs factices avant de publier le dépôt, et les changer sur le réseau et dans Mosquitto.
- Ne pas publier `/etc/dashboard.env`, la base SQLite ni le modèle `.gguf`.
- Changer le code d'arrêt `0000` (clavier dans le sketch, site via `CODE_ARRET`).
- Le site n'utilise pas HTTPS : il est prévu pour un réseau local de confiance, pas pour Internet.
- Le code d'arrêt est vérifié côté serveur, et l'ancienne commande directe `reset` de `/api/commande` a été retirée.

---

## 14. Limites et améliorations

**Limites actuelles**
- Les seuils de flamme et de gaz doivent être calibrés avec des tests réels (`SEUIL_FLAMME`, `MARGE_GAZ`).
- Les mesures du DHT22 doivent être vérifiées (valeurs réalistes attendues, environ 20 à 30 °C et 30 à 70 %).
- Le clavier et le code `0000` sont à valider sur le montage final.
- Le Raspberry Pi doit être sur le bon réseau à chaque démarrage.
- Le modèle Gemma 3 1B est petit : diagnostics parfois approximatifs et lents.

**Améliorations possibles**
- Courbe du gaz dans l'historique.
- Notifications par SMS ou e-mail.
- Alimentation de secours et alimentation séparée du ventilateur.
- Protection des secrets (fichier de configuration hors du code).
- HTTPS et authentification sur le site.
- Modèle d'IA plus puissant, avec l'historique récent en contexte.

---

## 15. Structure du dépôt

```
projet-surveillance/
├── README.md
├── esp32/
│   └── surveillance_local_mqtt/
│       └── surveillance_local_mqtt.ino
├── dashboard/
│   ├── app.py
│   └── static/
│       ├── index.html
│       └── historique.html
└── docs/
    ├── rapport.pdf
    └── captures/
```

À ne pas versionner : `/etc/dashboard.env`, fichiers `.db`, modèles `.gguf`, mots de passe en clair.
