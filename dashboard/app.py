"""
Tableau de bord du local technique
----------------------------------
- Recoit les mesures de l'ESP32 sur le topic MQTT  local/mesures
- Analyse les mesures avec des regles (seuils)
- Affiche un tableau de bord web sur le port 5000
- Envoie des commandes a l'ESP32 sur le topic      local/commandes
- Demande un diagnostic a l'IA locale (Gemma via llama-server)
  a chaque nouvelle alarme, ou sur demande depuis le site
- Enregistre les mesures et les evenements dans une base SQLite
  (historique.db) consultable sur la page /historique
- Suit le ventilateur (relais) : il demarre avec l'alarme et s'arrete
  quand on arrete l'alarme

Lancement :  python3 app.py
Puis ouvrir : http://ADRESSE_DU_RASPBERRY:5000

Gemma doit tourner a part (dans un autre terminal) :
  ~/llama.cpp/build/bin/llama-server -hf ggml-org/gemma-3-1b-it-GGUF:Q4_K_M \
      -c 1024 -t 4 --host 127.0.0.1 --port 8080
"""

import csv
import io
import json
import os
import sqlite3
import threading
import time
import urllib.error
import urllib.request
from collections import deque
from contextlib import contextmanager
from getpass import getpass

import paho.mqtt.client as mqtt
from flask import Flask, Response, jsonify, request, send_from_directory

# -------------------- CONFIGURATION --------------------

BROKER = "localhost"
PORT = 1883
USERNAME = "esp32client"

# Code a taper sur le site pour arreter l'alarme (meme code que le clavier de l'ESP32).
# Modifiable sans toucher au programme : CODE_ARRET=xxxx dans /etc/dashboard.env
CODE_ARRET = os.environ.get("CODE_ARRET", "0000")

TOPIC_MESURES = "local/mesures"
TOPIC_COMMANDES = "local/commandes"

PORT_WEB = 5000

# Memes seuils que dans le code ESP32
SEUILS = {
    "temperature": 35,
    "humidite": 80,
    "son": 1000,
    "lumiere": 500,   # obscurite si inferieure
    "flamme": 1000,   # flamme si inferieure
}

# Delais de confirmation appliques par l'ESP32 avant de declencher l'alarme
# (affiches sur le site et donnes a l'IA)
CONFIRMATIONS = {
    "temperature": "pendant 10 s",
    "humidite": "pendant 10 s",
    "son": "4 fois en 2 s",
    "lumiere": "pendant 3 s",
    "flamme": "pendant 1 s",
    "gaz": "pendant 2 s",
}

# L'ESP32 est considere hors ligne apres ce delai sans message
DELAI_HORS_LIGNE = 6  # secondes

COMMANDES_AUTORISEES = {
    "test": "Test de l'alarme",
    "on": "Surveillance activee",
    "off": "Surveillance desactivee",
}

DOSSIER = os.path.dirname(os.path.abspath(__file__))

# IA locale : llama-server (Gemma 3 1B) sur le Raspberry Pi
LLAMA_URL = "http://127.0.0.1:8080"
IA_DELAI_MAX = 300        # secondes maximum pour une reponse
IA_MAX_TOKENS = 220       # longueur maximale de la reponse

# Historique SQLite
DB_FICHIER = os.path.join(DOSSIER, "historique.db")
PERIODE_ENREGISTREMENT = 10   # une mesure enregistree toutes les 10 s
CONSERVATION_JOURS = 30       # les donnees plus anciennes sont effacees

PERIODES = {"10s": 10, "1h": 3600, "24h": 86400, "7j": 7 * 86400, "30j": 30 * 86400}
PERIODES_MEMOIRE = {"10s"}   # servies depuis la memoire (1 mesure par seconde)

# -------------------- BASE DE DONNEES SQLITE --------------------

@contextmanager
def connexion_db():
    """Ouvre la base, valide les modifications et ferme toujours la connexion."""
    db = sqlite3.connect(DB_FICHIER, timeout=10)
    db.row_factory = sqlite3.Row
    try:
        yield db
        db.commit()
    finally:
        db.close()


def init_db():
    with connexion_db() as db:
        db.execute("PRAGMA journal_mode=WAL")
        db.execute("""
            CREATE TABLE IF NOT EXISTS mesures (
                id INTEGER PRIMARY KEY AUTOINCREMENT,
                t REAL NOT NULL,
                temperature REAL,
                humidite REAL,
                son INTEGER,
                lumiere INTEGER,
                flamme INTEGER,
                obscurite INTEGER,
                flamme_detectee INTEGER,
                alarme INTEGER,
                ventilateur INTEGER
            )""")

        # Base creee par une version precedente : ajouter la colonne ventilateur
        colonnes = [c[1] for c in db.execute("PRAGMA table_info(mesures)")]
        if "ventilateur" not in colonnes:
            db.execute("ALTER TABLE mesures ADD COLUMN ventilateur INTEGER")
            print("Base SQLite mise a jour : colonne ventilateur ajoutee")
        db.execute("""
            CREATE TABLE IF NOT EXISTS evenements (
                id INTEGER PRIMARY KEY AUTOINCREMENT,
                t REAL NOT NULL,
                type TEXT NOT NULL,
                niveau TEXT NOT NULL,
                texte TEXT NOT NULL,
                details TEXT
            )""")
        db.execute("CREATE INDEX IF NOT EXISTS idx_mesures_t ON mesures(t)")
        db.execute("CREATE INDEX IF NOT EXISTS idx_evenements_t ON evenements(t)")


def enregistrer_mesure(t, m):
    try:
        with connexion_db() as db:
            db.execute(
                "INSERT INTO mesures (t, temperature, humidite, son, lumiere, flamme,"
                " obscurite, flamme_detectee, alarme, ventilateur)"
                " VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?)",
                (t, m.get("temperature"), m.get("humidite"), m.get("son"),
                 m.get("lumiere"), m.get("flamme"), int(bool(m.get("obscurite"))),
                 int(bool(m.get("flamme_detectee"))), int(bool(m.get("alarme"))),
                 int(bool(m.get("ventilateur")))))
    except sqlite3.Error as e:
        print("Erreur SQLite (mesure) :", e)


def purger_anciennes_donnees():
    limite = time.time() - CONSERVATION_JOURS * 86400
    try:
        with connexion_db() as db:
            db.execute("DELETE FROM mesures WHERE t < ?", (limite,))
            db.execute("DELETE FROM evenements WHERE t < ?", (limite,))
    except sqlite3.Error as e:
        print("Erreur SQLite (purge) :", e)

# -------------------- ETAT PARTAGE --------------------

verrou = threading.Lock()

etat = {
    "mqtt_connecte": False,
    "derniere_mesure": None,
    "heure_derniere_mesure": 0.0,
    "alarme_precedente": False,
    "ventilateur_precedent": False,
    "dernier_enregistrement": 0.0,
    "derniere_purge": 0.0,
}

ia = {
    "texte": None,       # dernier diagnostic
    "heure": None,       # heure du dernier diagnostic
    "en_cours": False,   # analyse en cours
    "erreur": None,
    "duree": None,       # duree de la derniere analyse (s)
}

historique = deque(maxlen=300)   # 5 dernieres minutes en memoire (page principale)


def ajouter_evenement(texte, niveau="info", type_="systeme", details=None):
    """Enregistre un evenement dans la base SQLite.
    type_ : alarme, arret, ventilateur, commande, ia ou systeme."""
    try:
        with connexion_db() as db:
            db.execute(
                "INSERT INTO evenements (t, type, niveau, texte, details) VALUES (?, ?, ?, ?, ?)",
                (time.time(), type_, niveau, texte, details))
    except sqlite3.Error as e:
        print("Erreur SQLite (evenement) :", e)


# -------------------- ANALYSE PAR REGLES --------------------

def analyser(m):
    """Retourne la liste des alertes pour une mesure."""
    alertes = []

    t = m.get("temperature")
    h = m.get("humidite")

    if t is None or h is None:
        alertes.append({"niveau": "attention",
                        "texte": "Capteur DHT : lecture impossible"})
    else:
        if t > SEUILS["temperature"]:
            alertes.append({"niveau": "grave",
                            "texte": f"Temperature elevee : {t:.1f} °C"})
        elif t < 5:
            alertes.append({"niveau": "attention",
                            "texte": f"Temperature suspecte ({t:.1f} °C) : verifier le capteur DHT"})

        if h > SEUILS["humidite"]:
            alertes.append({"niveau": "grave",
                            "texte": f"Humidite elevee : {h:.1f} %"})

    if m.get("son", 0) > SEUILS["son"]:
        alertes.append({"niveau": "attention",
                        "texte": f"Bruit detecte : {m['son']}"})

    if m.get("obscurite"):
        alertes.append({"niveau": "grave",
                        "texte": "Obscurite dans le local"})

    if m.get("flamme_detectee"):
        alertes.append({"niveau": "grave",
                        "texte": "FLAMME DETECTEE"})

    if m.get("gaz_detecte"):
        alertes.append({"niveau": "grave",
                        "texte": f"GAZ DETECTE (MQ-8) : valeur {m.get('gaz')}"})

    return alertes


def causes_alarme(m):
    noms = {
        "cause_obscurite": "obscurite",
        "cause_flamme": "flamme",
        "cause_bruit": "bruit",
        "cause_temperature": "temperature",
        "cause_humidite": "humidite",
        "cause_test": "test",
        "cause_gaz": "gaz",
    }
    return [nom for cle, nom in noms.items() if m.get(cle)]


# -------------------- IA LOCALE (GEMMA) --------------------

def ia_disponible():
    try:
        with urllib.request.urlopen(LLAMA_URL + "/health", timeout=2) as r:
            return r.status == 200
    except (urllib.error.URLError, OSError):
        return False


def construire_question(m, alertes, causes):
    def val(v, unite):
        return "inconnue" if v is None else f"{v:.1f}{unite}"

    lignes = [
        f"- Temperature : {val(m.get('temperature'), ' °C')} (seuil {SEUILS['temperature']} °C)",
        f"- Humidite : {val(m.get('humidite'), ' %')} (seuil {SEUILS['humidite']} %)",
        f"- Niveau sonore : {m.get('son')} (seuil {SEUILS['son']}, valeur brute sans unite)",
        f"- Luminosite : {m.get('lumiere')} sur 4095 (obscurite sous {SEUILS['lumiere']})",
        f"- Capteur de flamme : {m.get('flamme')} sur 4095 (flamme sous {SEUILS['flamme']})",
        f"- Gaz (MQ-8) : {m.get('gaz')} (reference {m.get('gaz_reference') or 'pas encore mesuree'})",
        f"- Ventilateur : {'en marche' if m.get('ventilateur') else 'arrete'}"
        + (f" ({m.get('raison_ventilateur')})" if m.get('raison_ventilateur') else ""),
    ]

    noms = {"temperature": "temperature", "humidite": "humidite", "son": "bruit",
            "lumiere": "obscurite", "flamme": "flamme"}
    regles = ", ".join(f"{noms.get(cle, cle)} {duree}" for cle, duree in CONFIRMATIONS.items())

    texte_alertes = "\n".join("- " + a["texte"] for a in alertes) or "- aucune"
    texte_causes = ", ".join(causes) if causes else "aucune alarme en cours"

    return (
        "Mesures actuelles du local technique :\n" + "\n".join(lignes) +
        "\n\nAlertes detectees par les regles :\n" + texte_alertes +
        "\n\nCause de l'alarme : " + texte_causes +
        "\n\nL'alarme ne se declenche que si l'anomalie dure : " + regles + ". "
        "Le ventilateur demarre seulement avec une alarme gaz, flamme, temperature ou humidite (pas bruit ni obscurite) et s'arrete quand l'alarme est arretee ; "
        "il reste arrete en cas de flamme pour ne pas attiser le feu." +
        "\n\nDonne en francais : 1) un diagnostic en une ou deux phrases, "
        "2) deux conseils concrets pour le technicien. "
        "Si une valeur semble venir d'un capteur defectueux, dis-le. "
        "Reste court, sans titre ni mise en forme."
    )


def analyser_avec_ia(m, alertes, causes):
    """Execute dans un thread : interroge Gemma et stocke la reponse."""
    debut = time.time()

    corps = json.dumps({
        "messages": [
            {"role": "system",
             "content": "Tu es un assistant de maintenance pour un local technique "
                        "(serveurs, armoires electriques). Tu reponds en francais, "
                        "de facon breve et prudente. Tu ne remplaces pas les alarmes."},
            {"role": "user", "content": construire_question(m, alertes, causes)},
        ],
        "max_tokens": IA_MAX_TOKENS,
        "temperature": 0.3,
    }).encode("utf-8")

    requete = urllib.request.Request(
        LLAMA_URL + "/v1/chat/completions",
        data=corps,
        headers={"Content-Type": "application/json"},
    )

    texte, erreur = None, None

    try:
        with urllib.request.urlopen(requete, timeout=IA_DELAI_MAX) as r:
            reponse = json.loads(r.read().decode("utf-8"))
        texte = reponse["choices"][0]["message"]["content"].strip()
    except (urllib.error.URLError, OSError):
        erreur = "IA injoignable : lance llama-server (voir le haut de app.py)."
    except (KeyError, IndexError, ValueError):
        erreur = "Reponse de l'IA illisible."

    duree = round(time.time() - debut)

    with verrou:
        ia["en_cours"] = False
        ia["duree"] = duree
        if texte:
            ia["texte"] = texte
            ia["heure"] = time.strftime("%H:%M:%S")
            ia["erreur"] = None
            ajouter_evenement(f"Diagnostic IA recu ({duree} s)", "ok", "ia", details=texte)
        else:
            ia["erreur"] = erreur
            ajouter_evenement(erreur, "attention", "ia")

    print("IA :", texte or erreur)


def lancer_analyse_ia():
    """Demarre une analyse si aucune n'est en cours. A appeler sous verrou."""
    m = etat["derniere_mesure"]

    if ia["en_cours"] or not m:
        return False

    ia["en_cours"] = True
    ia["erreur"] = None

    threading.Thread(
        target=analyser_avec_ia,
        args=(dict(m), analyser(m), causes_alarme(m)),
        daemon=True,
    ).start()

    return True


# -------------------- MQTT --------------------

def on_connect(client, userdata, flags, reason_code, properties):
    with verrou:
        if reason_code == 0:
            etat["mqtt_connecte"] = True
            client.subscribe(TOPIC_MESURES)
            ajouter_evenement("Connecte au broker MQTT")
            print("Connecte au broker Mosquitto, abonne a", TOPIC_MESURES)
        else:
            etat["mqtt_connecte"] = False
            ajouter_evenement(f"Echec de connexion MQTT ({reason_code})", "grave")
            print("Erreur de connexion MQTT :", reason_code)


def on_disconnect(client, userdata, flags, reason_code, properties):
    with verrou:
        etat["mqtt_connecte"] = False
        ajouter_evenement("Deconnecte du broker MQTT", "attention")
    print("Deconnecte du broker MQTT :", reason_code)


def on_message(client, userdata, msg):
    try:
        m = json.loads(msg.payload.decode("utf-8"))
    except (json.JSONDecodeError, UnicodeDecodeError):
        print("Message invalide :", msg.payload[:200])
        return

    maintenant = time.time()

    with verrou:
        etat["derniere_mesure"] = m
        etat["heure_derniere_mesure"] = maintenant

        historique.append({
            "t": maintenant,
            "temperature": m.get("temperature"),
            "humidite": m.get("humidite"),
            "son": m.get("son"),
            "lumiere": m.get("lumiere"),
            "flamme": m.get("flamme"),
            "obscurite": int(bool(m.get("obscurite"))),
            "flamme_detectee": int(bool(m.get("flamme_detectee"))),
            "alarme": int(bool(m.get("alarme"))),
            "ventilateur": int(bool(m.get("ventilateur"))),
        })

        alarme = bool(m.get("alarme"))
        alarme_change = alarme != etat["alarme_precedente"]

        if alarme and not etat["alarme_precedente"]:
            causes = ", ".join(causes_alarme(m)) or "inconnue"
            ajouter_evenement(f"ALARME declenchee (cause : {causes})", "grave", "alarme",
                              details=json.dumps(m, ensure_ascii=False))
            lancer_analyse_ia()
        elif not alarme and etat["alarme_precedente"]:
            ajouter_evenement("Alarme arretee", "ok", "arret")

        etat["alarme_precedente"] = alarme

        # Ventilateur : evenement a chaque demarrage ou arret
        ventilateur = bool(m.get("ventilateur"))
        ventilateur_change = ventilateur != etat["ventilateur_precedent"]
        raison = m.get("raison_ventilateur") or ""

        if ventilateur_change:
            if ventilateur:
                ajouter_evenement(f"Ventilateur demarre ({raison or 'alarme active'})",
                                  "info", "ventilateur")
            else:
                ajouter_evenement(f"Ventilateur arrete ({raison or 'pas d alarme'})",
                                  "ok", "ventilateur")
        etat["ventilateur_precedent"] = ventilateur

        # Historique SQLite : une mesure toutes les 10 s,
        # et immediatement a chaque changement d'alarme ou de ventilateur
        if (maintenant - etat["dernier_enregistrement"] >= PERIODE_ENREGISTREMENT
                or alarme_change or ventilateur_change):
            etat["dernier_enregistrement"] = maintenant
            enregistrer_mesure(maintenant, m)

        # Effacement des donnees trop anciennes, une fois par heure
        if maintenant - etat["derniere_purge"] >= 3600:
            etat["derniere_purge"] = maintenant
            purger_anciennes_donnees()


client = mqtt.Client(callback_api_version=mqtt.CallbackAPIVersion.VERSION2)
client.on_connect = on_connect
client.on_disconnect = on_disconnect
client.on_message = on_message

# -------------------- SITE WEB --------------------

app = Flask(__name__, static_folder=os.path.join(DOSSIER, "static"))


@app.get("/")
def page():
    return send_from_directory(app.static_folder, "index.html")


@app.get("/api/etat")
def api_etat():
    with verrou:
        m = etat["derniere_mesure"]
        age = time.time() - etat["heure_derniere_mesure"] if m else None

        return jsonify({
            "mqtt_connecte": etat["mqtt_connecte"],
            "esp32_en_ligne": age is not None and age < DELAI_HORS_LIGNE,
            "age_mesure": age,
            "mesure": m,
            "alertes": analyser(m) if m else [],
            "causes_alarme": causes_alarme(m) if m else [],
            "seuils": SEUILS,
            "confirmations": CONFIRMATIONS,
            "ia": dict(ia),
        })


@app.post("/api/ia")
def api_ia():
    with verrou:
        if not etat["derniere_mesure"]:
            return jsonify({"ok": False, "erreur": "Aucune mesure recue"}), 409
        if ia["en_cours"]:
            return jsonify({"ok": False, "erreur": "Analyse deja en cours"}), 409

    if not ia_disponible():
        with verrou:
            ia["erreur"] = "IA injoignable : lance llama-server (voir le haut de app.py)."
        return jsonify({"ok": False, "erreur": ia["erreur"]}), 503

    with verrou:
        lancer_analyse_ia()
        ajouter_evenement("Diagnostic IA demande", "info", "ia")

    return jsonify({"ok": True})


@app.post("/api/arret")
def api_arret():
    """Arret de l'alarme depuis le site : il faut le bon code."""
    donnees = request.get_json(silent=True) or {}
    code = str(donnees.get("code", "")).strip()

    if code != CODE_ARRET:
        with verrou:
            ajouter_evenement("Code d'arret incorrect saisi sur le site", "attention", "commande")
        return jsonify({"ok": False, "erreur": "Code incorrect"}), 403

    if not etat["mqtt_connecte"]:
        return jsonify({"ok": False, "erreur": "MQTT non connecte"}), 503

    resultat = client.publish(TOPIC_COMMANDES, "reset")

    with verrou:
        ajouter_evenement("Alarme arretee depuis le site (code)", "info", "commande")

    print("Arret de l'alarme demande depuis le site (code)")
    return jsonify({"ok": resultat.rc == mqtt.MQTT_ERR_SUCCESS})


@app.get("/api/historique")
def api_historique():
    with verrou:
        return jsonify(list(historique))


@app.post("/api/commande")
def api_commande():
    donnees = request.get_json(silent=True) or {}
    commande = donnees.get("commande")

    if commande not in COMMANDES_AUTORISEES:
        return jsonify({"ok": False, "erreur": "Commande inconnue"}), 400

    if not etat["mqtt_connecte"]:
        return jsonify({"ok": False, "erreur": "MQTT non connecte"}), 503

    resultat = client.publish(TOPIC_COMMANDES, commande)

    with verrou:
        ajouter_evenement(f"Commande envoyee : {COMMANDES_AUTORISEES[commande]}", "info", "commande")

    print("Commande envoyee :", commande)
    return jsonify({"ok": resultat.rc == mqtt.MQTT_ERR_SUCCESS})


# -------------------- PAGE HISTORIQUE (SQLITE) --------------------

def lire_periode():
    nom = request.args.get("periode", "24h")
    duree = PERIODES.get(nom, PERIODES["24h"])
    return nom, time.time() - duree, duree


@app.get("/historique")
def page_historique():
    return send_from_directory(app.static_folder, "historique.html")


@app.get("/api/historique/mesures")
def api_historique_mesures():
    """Mesures regroupees en environ 300 points pour les graphiques,
    plus les statistiques de la periode."""
    nom, debut, duree = lire_periode()

    if nom in PERIODES_MEMOIRE:
        return jsonify(mesures_en_memoire(nom, debut))

    pas = max(PERIODE_ENREGISTREMENT, duree // 300)

    with connexion_db() as db:
        points = db.execute("""
            SELECT CAST(t / :pas AS INTEGER) * :pas AS t,
                   ROUND(AVG(temperature), 1) AS temperature,
                   ROUND(AVG(humidite), 1)    AS humidite,
                   MAX(son)                   AS son,
                   ROUND(AVG(lumiere))        AS lumiere,
                   MIN(flamme)                AS flamme,
                   MAX(alarme)                AS alarme,
                   MAX(ventilateur)           AS ventilateur
            FROM mesures WHERE t >= :debut
            GROUP BY CAST(t / :pas AS INTEGER) ORDER BY t
        """, {"pas": pas, "debut": debut}).fetchall()

        stats = db.execute("""
            SELECT COUNT(*) AS nb,
                   MIN(temperature) AS t_min, AVG(temperature) AS t_moy, MAX(temperature) AS t_max,
                   MIN(humidite) AS h_min, AVG(humidite) AS h_moy, MAX(humidite) AS h_max,
                   MAX(son) AS son_max, MIN(lumiere) AS lum_min, MIN(flamme) AS flamme_min,
                   MIN(t) AS premiere, MAX(t) AS derniere
            FROM mesures WHERE t >= ?
        """, (debut,)).fetchone()

        nb_alarmes = db.execute(
            "SELECT COUNT(*) FROM evenements WHERE type = 'alarme' AND t >= ?",
            (debut,)).fetchone()[0]

        nb_ventilateur = compter_demarrages_ventilateur(db, debut)

    return jsonify({
        "periode": nom,
        "pas": pas,
        "points": [dict(p) for p in points],
        "stats": dict(stats),
        "nb_alarmes": nb_alarmes,
        "nb_ventilateur": nb_ventilateur,
        "seuils": SEUILS,
    })


def compter_demarrages_ventilateur(db, debut):
    return db.execute(
        "SELECT COUNT(*) FROM evenements WHERE type = 'ventilateur'"
        " AND texte LIKE 'Ventilateur demarre%' AND t >= ?", (debut,)).fetchone()[0]


def mesures_en_memoire(nom, debut):
    """Periodes courtes : mesures recues chaque seconde, gardees en memoire."""
    with verrou:
        points = [dict(p) for p in historique if p["t"] >= debut]

    def valeurs(cle):
        return [p[cle] for p in points if p.get(cle) is not None]

    temp, hum, son = valeurs("temperature"), valeurs("humidite"), valeurs("son")
    lum, fla = valeurs("lumiere"), valeurs("flamme")
    moyenne = lambda v: sum(v) / len(v) if v else None

    with connexion_db() as db:
        nb_alarmes = db.execute(
            "SELECT COUNT(*) FROM evenements WHERE type = 'alarme' AND t >= ?",
            (debut,)).fetchone()[0]
        nb_ventilateur = compter_demarrages_ventilateur(db, debut)

    return {
        "periode": nom,
        "pas": 1,
        "points": points,
        "stats": {
            "nb": len(points),
            "t_min": min(temp, default=None), "t_moy": moyenne(temp), "t_max": max(temp, default=None),
            "h_min": min(hum, default=None), "h_moy": moyenne(hum), "h_max": max(hum, default=None),
            "son_max": max(son, default=None), "lum_min": min(lum, default=None),
            "flamme_min": min(fla, default=None),
            "premiere": points[0]["t"] if points else None,
            "derniere": points[-1]["t"] if points else None,
        },
        "nb_alarmes": nb_alarmes,
        "nb_ventilateur": nb_ventilateur,
        "seuils": SEUILS,
        "en_direct": True,
    }


@app.get("/api/historique/evenements")
def api_historique_evenements():
    nom, debut, _ = lire_periode()
    type_ = request.args.get("type", "tous")

    requete = "SELECT t, type, niveau, texte, details FROM evenements WHERE t >= ?"
    params = [debut]

    if type_ == "alarmes":
        requete += " AND type IN ('alarme', 'arret')"
    elif type_ in ("ventilateur", "commande", "ia", "systeme"):
        requete += " AND type = ?"
        params.append(type_)

    requete += " ORDER BY t DESC LIMIT 500"

    with connexion_db() as db:
        lignes = db.execute(requete, params).fetchall()

    return jsonify([dict(l) for l in lignes])


@app.get("/api/historique/export.csv")
def api_historique_export():
    nom, debut, _ = lire_periode()

    if nom in PERIODES_MEMOIRE:
        with verrou:
            lignes = [dict(p) for p in historique if p["t"] >= debut]
    else:
        with connexion_db() as db:
            lignes = db.execute(
                "SELECT t, temperature, humidite, son, lumiere, flamme, obscurite,"
                " flamme_detectee, alarme, ventilateur FROM mesures WHERE t >= ? ORDER BY t",
                (debut,)).fetchall()

    def arrondi(v):
        return "" if v is None else str(round(v, 1)).replace(".", ",")   # virgule pour Excel

    sortie = io.StringIO()
    ecrivain = csv.writer(sortie, delimiter=";")
    ecrivain.writerow(["date", "heure", "temperature", "humidite", "son", "lumiere",
                       "flamme", "obscurite", "flamme_detectee", "alarme", "ventilateur"])
    for l in lignes:
        moment = time.localtime(l["t"])
        ecrivain.writerow([time.strftime("%d/%m/%Y", moment), time.strftime("%H:%M:%S", moment),
                           arrondi(l["temperature"]), arrondi(l["humidite"]), l["son"], l["lumiere"], l["flamme"],
                           l["obscurite"], l["flamme_detectee"], l["alarme"],
                           "" if l["ventilateur"] is None else l["ventilateur"]])

    return Response(
        "﻿" + sortie.getvalue(),   # BOM : accents corrects dans Excel
        mimetype="text/csv",
        headers={"Content-Disposition": f"attachment; filename=historique_{nom}.csv"},
    )


# -------------------- DEMARRAGE --------------------

def main():
    init_db()
    purger_anciennes_donnees()
    print("Historique SQLite :", DB_FICHIER)

    mot_de_passe = os.environ.get("MQTT_PASSWORD") or getpass("Mot de passe MQTT : ")
    client.username_pw_set(USERNAME, mot_de_passe)

    print("Connexion au broker MQTT...")
    client.connect_async(BROKER, PORT, 60)
    client.loop_start()

    print("IA locale (Gemma) :", "disponible" if ia_disponible()
          else "non lancee (le site marche quand meme, sans diagnostic IA)")

    print(f"Tableau de bord : http://<adresse du Raspberry>:{PORT_WEB}")
    app.run(host="0.0.0.0", port=PORT_WEB, threaded=True)


if __name__ == "__main__":
    main()
