#include <WiFi.h>
#include <PubSubClient.h>
#include "DHT.h"
#include <esp_system.h>
#include <Keypad.h>

// -------------------- BROCHES --------------------

#define DHTPIN 4
#define DHTTYPE DHT22

#define SON_PIN 35
#define LDR_PIN 34
#define FLAMME_PIN 32
#define GAZ_PIN 33             // MQ-8 (AO via diviseur 10k / 20k)
#define BOUTON_PIN 26
#define BUZZER_PIN 25
#define LED_VERTE 18
#define LED_ROUGE 19
#define RELAIS_PIN 27          // relais du ventilateur (broche S du module)

// Clavier matriciel 4x3 (7 broches : 4 lignes + 3 colonnes)
const byte CLAV_LIGNES = 4;
const byte CLAV_COLONNES = 3;
char touchesClavier[CLAV_LIGNES][CLAV_COLONNES] = {
  {'1', '2', '3'},
  {'4', '5', '6'},
  {'7', '8', '9'},
  {'*', '0', '#'}
};
byte pinsLignesClavier[CLAV_LIGNES] = {13, 14, 16, 17};
byte pinsColonnesClavier[CLAV_COLONNES] = {21, 22, 23};
Keypad clavier = Keypad(makeKeymap(touchesClavier), pinsLignesClavier, pinsColonnesClavier, CLAV_LIGNES, CLAV_COLONNES);

#define CODE_ARRET "0000"      // code du clavier pour arreter l'alarme

// Beaucoup de modules relais s'activent quand IN/S est a LOW.
// Si le ventilateur tourne a l'envers (allume quand il devrait etre
// eteint), mettre false.
#define RELAIS_ACTIF_A_LOW false

// -------------------- SEUILS --------------------

#define SEUIL_TEMPERATURE 35
#define SEUIL_HUMIDITE 80
#define SEUIL_SON 1000
#define SEUIL_LDR 500
#define SEUIL_FLAMME 1000   // plus bas = moins sensible (il faut une vraie flamme)
#define FLAMME_INVERSEE false  // true si la valeur MONTE devant une flamme

// Ventilateur : il demarre quand l'alarme se declenche et reste en marche
// jusqu'a l'appui sur le bouton (ou "Arreter l'alarme" sur le site).
// Securite optionnelle : mettre true pour l'arreter en cas de flamme
// (ventiler attise le feu).
#define VENTIL_ARRET_SI_FLAMME false

// Capteur de gaz MQ-8 (hydrogene)
#define GAZ_ACTIF true         // false si le MQ-8 n'est pas branche
#define CHAUFFE_GAZ 120000     // 2 min de chauffe avant de surveiller le gaz
#define MARGE_GAZ 500          // alarme si la valeur depasse la reference de 500
#define CONFIRM_GAZ 2000       // gaz present pendant 2 s

// Confirmation : une anomalie doit durer avant de declencher l'alarme
#define CONFIRM_OBSCURITE 3000     // obscurite continue pendant 3 s
#define CONFIRM_FLAMME 1000        // flamme continue pendant 1 s
#define CONFIRM_CLIMAT 10000       // temperature/humidite pendant 10 s
#define NB_DETECTIONS_BRUIT 4      // bruit detecte au moins 4 fois...
#define FENETRE_BRUIT 2000         // ...en moins de 2 s

// -------------------- REGLAGES --------------------

#define PERIODE_AFFICHAGE 800     // une mesure affichee toutes les 0,8 s
#define PERIODE_MQTT 1000         // envoi au Raspberry Pi toutes les 1 s
// Motifs du signal LED rouge + buzzer (en ms : allume, eteint, allume, ...)
const unsigned long MOTIF_GRAVE[2] = {120, 120};             // gaz, flamme, temperature, humidite : bips rapides
const unsigned long MOTIF_LEGER[4] = {250, 150, 250, 900};   // bruit, obscurite : 2 bips puis pause
#define PERIODE_DHT 2000          // lecture temperature/humidite toutes les 2 s
#define PAUSE_ECOUTE 500          // pause d'ecoute du bruit apres une alarme (ms)

// -------------------- WIFI --------------------

const char* ssid = "MAHDI8220";
const char* password = "VOTRE_MOT_DE_PASSE_WIFI";

// -------------------- MQTT --------------------

const char* mqtt_server = "192.168.137.135";
const int mqtt_port = 1883;

const char* mqtt_user = "esp32client";
const char* mqtt_password = "VOTRE_MOT_DE_PASSE_MQTT";

const char* mqtt_topic = "local/mesures";
const char* mqtt_topic_commandes = "local/commandes";

WiFiClient espClient;
PubSubClient mqttClient(espClient);

DHT dht(DHTPIN, DHTTYPE);

// -------------------- VARIABLES --------------------

// Surveillance activee/desactivee depuis le site web
bool surveillanceActive = true;

// Alarme verrouillee : reste active jusqu'au bouton (ou au site web)
bool alarmeVerrouillee = false;

// Apres un arret : chaque cause encore presente est ignoree
// jusqu'a ce qu'ELLE redevienne normale. Les autres causes
// (bruit, flamme...) peuvent toujours declencher l'alarme.
bool coupeeObscurite = false;
bool coupeeFlamme = false;
bool coupeeTemperature = false;
bool coupeeHumidite = false;
bool coupeeGaz = false;

// Causes memorisees depuis le declenchement
bool causeObscurite = false;
bool causeFlamme = false;
bool causeBruit = false;
bool causeTemperature = false;
bool causeHumidite = false;
bool causeTest = false;
bool causeGaz = false;

// Gaz : valeur lissee, reference mesuree apres la chauffe
int gaz = 0;
float gazLisse = -1;
int gazReference = -1;        // -1 tant que le capteur chauffe
bool gazPret = false;
bool gazDetecte = false;
unsigned long depuisGaz = 0;

// Saisie du clavier (les 4 derniers caracteres tapes)
String saisieClavier = "";

// Commandes recues du site web (traitees dans loop)
bool demandeReset = false;
bool demandeTest = false;

// Ventilateur
bool ventilateurAllume = false;
bool ventilateurVerrouille = false;   // reste vrai jusqu'au bouton
const char* raisonVentilateur = "pas d'alarme";

unsigned long finDerniereAlarme = 0;

// Debut de chaque anomalie (0 = pas d'anomalie en cours)
unsigned long depuisObscurite = 0;
unsigned long depuisFlamme = 0;
unsigned long depuisTemperature = 0;
unsigned long depuisHumidite = 0;

// Comptage des bruits dans une fenetre de temps
int compteurBruit = 0;
unsigned long debutFenetreBruit = 0;

unsigned long dernierTempsBouton = 0;
bool ancienEtatBouton = HIGH;

unsigned long dernierEssaiWiFi = 0;
unsigned long dernierEssaiMQTT = 0;

unsigned long dernierClignotement = 0;
bool etatClignotement = false;
int pasMotif = 0;          // etape du motif en cours
int typeMotif = -1;        // 1 = alarme grave, 0 = alarme legere, -1 = pas d'alarme

unsigned long dernierAffichage = 0;
int etapeAffichage = 0;

unsigned long dernierEnvoiMQTT = 0;

unsigned long derniereLectureDHT = 0;

float temperature = NAN;
float humidite = NAN;
int sonMax = 0;       // plus fort son depuis le dernier affichage
int sonMaxMQTT = 0;   // plus fort son depuis le dernier envoi MQTT

// -------------------- MESURE DU SON (50 ms) --------------------

int mesurerSon() {

  int minimum = 4095;
  int maximum = 0;

  unsigned long debut = millis();

  while (millis() - debut < 50) {

    int valeur = analogRead(SON_PIN);

    if (valeur < minimum) {
      minimum = valeur;
    }

    if (valeur > maximum) {
      maximum = valeur;
    }
  }

  return maximum - minimum;
}

// -------------------- CONFIRMATION DES ANOMALIES --------------------

// Vrai seulement si la condition est vraie sans interruption depuis "duree" ms
bool confirmer(bool condition, unsigned long &depuis, unsigned long duree) {

  if (!condition) {
    depuis = 0;
    return false;
  }

  if (depuis == 0) {
    depuis = millis();
  }

  return millis() - depuis >= duree;
}

// -------------------- CAPTEUR DE GAZ MQ-8 --------------------

// Moyenne de 16 lectures pour reduire le bruit de mesure
int lireGaz() {

  long somme = 0;

  for (int i = 0; i < 16; i++) {
    somme += analogRead(GAZ_PIN);
  }

  return somme / 16;
}

// Lecture, chauffe puis comparaison a la reference de la piece
void mettreAJourGaz() {

  if (!GAZ_ACTIF) {
    gazDetecte = false;
    return;
  }

  gaz = lireGaz();

  // Valeur lissee (moyenne glissante) pour une reference stable
  if (gazLisse < 0) {
    gazLisse = gaz;
  } else {
    gazLisse = gazLisse * 0.95 + gaz * 0.05;
  }

  // Fin de la chauffe : la valeur actuelle devient la reference
  if (!gazPret && millis() >= CHAUFFE_GAZ) {
    gazPret = true;
    gazReference = (int)gazLisse;
    Serial.println();
    Serial.print(">>> MQ-8 PRET. Valeur de reference du gaz : ");
    Serial.println(gazReference);
  }

  gazDetecte = gazPret && gaz > gazReference + MARGE_GAZ;
}

// -------------------- RELAIS DU VENTILATEUR --------------------

void commanderRelais(bool allumer) {

  bool niveau = RELAIS_ACTIF_A_LOW ? !allumer : allumer;
  digitalWrite(RELAIS_PIN, niveau ? HIGH : LOW);
}

// -------------------- COMMANDES DU SITE WEB --------------------

void recevoirCommande(char* topic, byte* payload, unsigned int longueur) {

  String commande = "";

  for (unsigned int i = 0; i < longueur; i++) {
    commande += (char)payload[i];
  }

  commande.trim();

  Serial.println();
  Serial.print(">>> COMMANDE RECUE DU SITE : ");
  Serial.println(commande);

  if (commande == "reset") {

    demandeReset = true;

  } else if (commande == "test") {

    demandeTest = true;

  } else if (commande == "on") {

    surveillanceActive = true;
    Serial.println(">>> SURVEILLANCE ACTIVEE");

  } else if (commande == "off") {

    surveillanceActive = false;
    demandeReset = true;
    Serial.println(">>> SURVEILLANCE DESACTIVEE");

  }
}

// -------------------- CONNEXION WIFI --------------------

void connecterWiFi() {

  if (WiFi.status() == WL_CONNECTED) {
    return;
  }

  if (millis() - dernierEssaiWiFi >= 10000) {

    dernierEssaiWiFi = millis();

    Serial.println("Connexion au Wi-Fi...");

    WiFi.reconnect();
  }
}

// -------------------- CONNEXION MQTT --------------------

void connecterMQTT() {

  if (WiFi.status() != WL_CONNECTED) {
    return;
  }

  if (mqttClient.connected()) {
    return;
  }

  if (millis() - dernierEssaiMQTT >= 5000) {

    dernierEssaiMQTT = millis();

    Serial.println("Connexion au broker MQTT...");

    if (mqttClient.connect("ESP32_Local", mqtt_user, mqtt_password)) {

      Serial.println("MQTT connecte avec succes !");

      mqttClient.subscribe(mqtt_topic_commandes);

    } else {

      Serial.print("Echec MQTT. Code : ");
      Serial.println(mqttClient.state());
    }
  }
}

// -------------------- ENVOI MQTT --------------------

void envoyerMQTT(
  int son,
  int lumiere,
  int flamme,
  bool obscurite,
  bool flammeDetectee,
  bool temperatureGrave,
  bool humiditeGrave
) {

  if (!mqttClient.connected()) {
    return;
  }

  char tempStr[16];
  char humiditeStr[16];

  if (isnan(temperature)) {
    strcpy(tempStr, "null");
  } else {
    snprintf(tempStr, sizeof(tempStr), "%.2f", temperature);
  }

  if (isnan(humidite)) {
    strcpy(humiditeStr, "null");
  } else {
    snprintf(humiditeStr, sizeof(humiditeStr), "%.2f", humidite);
  }

  char gazRefStr[12];

  if (gazReference < 0) {
    strcpy(gazRefStr, "null");
  } else {
    snprintf(gazRefStr, sizeof(gazRefStr), "%d", gazReference);
  }

  char message[1000];

  snprintf(
    message,
    sizeof(message),
    "{\"temperature\":%s,\"humidite\":%s,\"son\":%d,\"lumiere\":%d,\"flamme\":%d,"
    "\"obscurite\":%s,\"flamme_detectee\":%s,\"temperature_grave\":%s,\"humidite_grave\":%s,"
    "\"surveillance\":%s,\"alarme\":%s,\"cause_obscurite\":%s,\"cause_flamme\":%s,"
    "\"cause_bruit\":%s,\"cause_temperature\":%s,\"cause_humidite\":%s,\"cause_test\":%s,"
    "\"ventilateur\":%s,\"raison_ventilateur\":\"%s\","
    "\"gaz\":%d,\"gaz_reference\":%s,\"gaz_pret\":%s,\"gaz_detecte\":%s,\"cause_gaz\":%s}",
    tempStr,
    humiditeStr,
    son,
    lumiere,
    flamme,
    obscurite ? "true" : "false",
    flammeDetectee ? "true" : "false",
    temperatureGrave ? "true" : "false",
    humiditeGrave ? "true" : "false",
    surveillanceActive ? "true" : "false",
    alarmeVerrouillee ? "true" : "false",
    causeObscurite ? "true" : "false",
    causeFlamme ? "true" : "false",
    causeBruit ? "true" : "false",
    causeTemperature ? "true" : "false",
    causeHumidite ? "true" : "false",
    causeTest ? "true" : "false",
    ventilateurAllume ? "true" : "false",
    raisonVentilateur,
    GAZ_ACTIF ? gaz : -1,
    gazRefStr,
    gazPret ? "true" : "false",
    gazDetecte ? "true" : "false",
    causeGaz ? "true" : "false"
  );

  if (!mqttClient.publish(mqtt_topic, message)) {
    Serial.println("Erreur d'envoi MQTT");
  }
}

// -------------------- RAISON DU DEMARRAGE --------------------

// Aide a savoir si l'ESP32 a redemarre tout seul (par exemple a cause d'une
// baisse de tension quand le ventilateur demarre)
void afficherRaisonRedemarrage() {

  esp_reset_reason_t raison = esp_reset_reason();

  Serial.print("Raison du demarrage : ");

  switch (raison) {
    case ESP_RST_POWERON:  Serial.println("mise sous tension (normal)"); break;
    case ESP_RST_SW:       Serial.println("redemarrage logiciel"); break;
    case ESP_RST_EXT:      Serial.println("bouton EN/RST"); break;
    case ESP_RST_BROWNOUT:
      Serial.println("BAISSE DE TENSION (brownout) !");
      Serial.println(">>> L'alimentation est trop faible : le ventilateur ou le relais");
      Serial.println(">>> tire trop de courant. Alimente le ventilateur a part.");
      break;
    case ESP_RST_PANIC:    Serial.println("erreur du programme"); break;
    case ESP_RST_INT_WDT:
    case ESP_RST_TASK_WDT:
    case ESP_RST_WDT:      Serial.println("chien de garde (programme bloque)"); break;
    default:               Serial.println("autre"); break;
  }
}

// -------------------- SETUP --------------------

void setup() {

  // Relais coupe des le demarrage (avant tout le reste)
  pinMode(RELAIS_PIN, OUTPUT);
  commanderRelais(false);

  Serial.begin(115200);

  dht.begin();

  pinMode(BOUTON_PIN, INPUT_PULLUP);
  pinMode(BUZZER_PIN, OUTPUT);
  pinMode(LED_VERTE, OUTPUT);
  pinMode(LED_ROUGE, OUTPUT);

  analogReadResolution(12);

  // Par defaut : LED verte allumee, pas d'alarme
  digitalWrite(BUZZER_PIN, LOW);
  digitalWrite(LED_ROUGE, LOW);
  digitalWrite(LED_VERTE, HIGH);

  WiFi.mode(WIFI_STA);
  WiFi.begin(ssid, password);

  mqttClient.setServer(mqtt_server, mqtt_port);
  mqttClient.setCallback(recevoirCommande);
  mqttClient.setBufferSize(1100);
  mqttClient.setKeepAlive(30);

  Serial.println("==============================");
  Serial.println(" SURVEILLANCE DU LOCAL TECHNIQUE");
  Serial.println("==============================");

  afficherRaisonRedemarrage();
}

// -------------------- LOOP --------------------

void loop() {

  // 1. Connexions (et reception des commandes du site)

  connecterWiFi();
  connecterMQTT();

  if (mqttClient.connected()) {
    mqttClient.loop();
  }

  // 2. Lumiere et flamme

  int lumiere = analogRead(LDR_PIN);
  int flamme = analogRead(FLAMME_PIN);

  mettreAJourGaz();

  bool obscurite = lumiere < SEUIL_LDR;
  bool flammeDetectee = FLAMME_INVERSEE ? flamme > SEUIL_FLAMME
                                         : flamme < SEUIL_FLAMME;

  // 3. Temperature et humidite (toutes les 2 s)

  if (millis() - derniereLectureDHT >= PERIODE_DHT) {

    derniereLectureDHT = millis();

    temperature = dht.readTemperature();
    humidite = dht.readHumidity();
  }

  bool temperatureGrave = !isnan(temperature) && temperature > SEUIL_TEMPERATURE;
  bool humiditeGrave = !isnan(humidite) && humidite > SEUIL_HUMIDITE;

  // 4. Bruit : ecoute uniquement quand le buzzer est silencieux

  int sonInstant = mesurerSon();
  bool bruitDetecte = false;

  bool ecouteAutorisee = !alarmeVerrouillee
                         && millis() - finDerniereAlarme > PAUSE_ECOUTE;

  if (ecouteAutorisee) {

    if (sonInstant > sonMax) {
      sonMax = sonInstant;
    }

    if (sonInstant > sonMaxMQTT) {
      sonMaxMQTT = sonInstant;
    }

    // Un bruit isole ne suffit pas : il faut plusieurs detections
    // rapprochees (bruit fort qui dure)
    if (sonInstant > SEUIL_SON) {

      if (millis() - debutFenetreBruit > FENETRE_BRUIT) {
        debutFenetreBruit = millis();
        compteurBruit = 0;
      }

      compteurBruit++;

      if (compteurBruit >= NB_DETECTIONS_BRUIT) {
        bruitDetecte = true;
        compteurBruit = 0;
      }
    }
  }

  // 5. Conditions anormales en ce moment

  // Chaque cause se rearme quand elle redevient normale
  if (!obscurite) coupeeObscurite = false;
  if (!flammeDetectee) coupeeFlamme = false;
  if (!temperatureGrave) coupeeTemperature = false;
  if (!humiditeGrave) coupeeHumidite = false;
  if (!gazDetecte) coupeeGaz = false;

  // L'anomalie doit durer avant d'etre prise en compte
  bool obscuriteConfirmee = confirmer(obscurite, depuisObscurite, CONFIRM_OBSCURITE);
  bool flammeConfirmee = confirmer(flammeDetectee, depuisFlamme, CONFIRM_FLAMME);
  bool temperatureConfirmee = confirmer(temperatureGrave, depuisTemperature, CONFIRM_CLIMAT);
  bool humiditeConfirmee = confirmer(humiditeGrave, depuisHumidite, CONFIRM_CLIMAT);
  bool gazConfirme = confirmer(gazDetecte, depuisGaz, CONFIRM_GAZ);

  // Causes qui peuvent declencher l'alarme en ce moment
  bool declencheObscurite = obscuriteConfirmee && !coupeeObscurite;
  bool declencheFlamme = flammeConfirmee && !coupeeFlamme;
  bool declencheTemperature = temperatureConfirmee && !coupeeTemperature;
  bool declencheHumidite = humiditeConfirmee && !coupeeHumidite;
  bool declencheGaz = gazConfirme && !coupeeGaz;

  bool conditionAlarme = declencheObscurite || declencheFlamme || bruitDetecte
                         || declencheTemperature || declencheHumidite || declencheGaz;

  // 6. Declenchement et verrouillage de l'alarme

  if (surveillanceActive && conditionAlarme) {

    if (!alarmeVerrouillee) {
      Serial.println();
      Serial.println(">>> ALARME DECLENCHEE (bouton ou site web pour l'arreter)");
    }

    alarmeVerrouillee = true;

    if (declencheObscurite) causeObscurite = true;
    if (declencheFlamme) causeFlamme = true;
    if (bruitDetecte) causeBruit = true;
    if (declencheTemperature) causeTemperature = true;
    if (declencheHumidite) causeHumidite = true;
    if (declencheGaz) causeGaz = true;

    // Ventilateur : seulement pour gaz, flamme, temperature et humidite
    if (declencheGaz || declencheFlamme || declencheTemperature || declencheHumidite) {
      ventilateurVerrouille = true;
    }
  }

  // 7. Test de l'alarme demande par le site

  if (demandeTest) {

    demandeTest = false;

    if (surveillanceActive) {
      alarmeVerrouillee = true;
      causeTest = true;
      Serial.println(">>> TEST DE L'ALARME");
    }
  }

  // 8. Bouton physique ou commande "reset" : arret de l'alarme

  // Clavier : taper 0000 arrete l'alarme comme le bouton
  bool appuiClavier = false;

  char touche = clavier.getKey();

  if (touche) {

    Serial.print("Clavier : ");
    Serial.println(touche);

    if (touche == '*' || touche == '#') {

      saisieClavier = "";

    } else {

      saisieClavier += touche;

      if (saisieClavier.length() > 4) {
        saisieClavier = saisieClavier.substring(saisieClavier.length() - 4);
      }

      if (saisieClavier == CODE_ARRET) {
        appuiClavier = true;
        saisieClavier = "";
      }
    }
  }

  int bouton = digitalRead(BOUTON_PIN);

  bool appuiBouton = bouton == LOW && ancienEtatBouton == HIGH
                     && millis() - dernierTempsBouton > 200;

  if (appuiBouton) {
    dernierTempsBouton = millis();
  }

  ancienEtatBouton = bouton;

  if (appuiBouton || appuiClavier || demandeReset) {

    if (alarmeVerrouillee) {
      finDerniereAlarme = millis();
    }

    alarmeVerrouillee = false;
    ventilateurVerrouille = false;   // seul le bouton (ou le site) arrete le ventilateur

    causeObscurite = false;
    causeFlamme = false;
    causeBruit = false;
    causeTemperature = false;
    causeHumidite = false;
    causeTest = false;
    causeGaz = false;

    // Seules les causes presentes maintenant sont mises en silence.
    // Une nouvelle cause pourra toujours declencher l'alarme.
    coupeeObscurite = obscurite;
    coupeeFlamme = flammeDetectee;
    coupeeTemperature = temperatureGrave;
    coupeeHumidite = humiditeGrave;
    coupeeGaz = gazDetecte;

    Serial.println();
    if (appuiBouton) {
      Serial.println(">>> BOUTON : ALARME ARRETEE, SYSTEME REMIS A ZERO");
    } else if (appuiClavier) {
      Serial.println(">>> CLAVIER (code 0000) : ALARME ARRETEE, SYSTEME REMIS A ZERO");
    } else {
      Serial.println(">>> SITE WEB : ALARME ARRETEE, SYSTEME REMIS A ZERO");
    }

    demandeReset = false;
  }

  // 9. Signal : LED rouge + buzzer clignotants

  if (alarmeVerrouillee) {

    digitalWrite(LED_VERTE, LOW);

    // Motif different selon la gravite de l'alarme
    int typeCourant = (causeGaz || causeFlamme || causeTemperature || causeHumidite) ? 1 : 0;

    if (typeCourant != typeMotif) {
      typeMotif = typeCourant;
      pasMotif = 0;
      dernierClignotement = millis();
      digitalWrite(LED_ROUGE, HIGH);
      digitalWrite(BUZZER_PIN, HIGH);
    }

    int longueur = (typeMotif == 1) ? 2 : 4;
    unsigned long duree = (typeMotif == 1) ? MOTIF_GRAVE[pasMotif] : MOTIF_LEGER[pasMotif];

    if (millis() - dernierClignotement >= duree) {

      dernierClignotement = millis();
      pasMotif = (pasMotif + 1) % longueur;

      bool allume = (pasMotif % 2 == 0);
      digitalWrite(LED_ROUGE, allume ? HIGH : LOW);
      digitalWrite(BUZZER_PIN, allume ? HIGH : LOW);
    }

  } else {

    etatClignotement = false;
    typeMotif = -1;

    digitalWrite(LED_ROUGE, LOW);
    digitalWrite(BUZZER_PIN, LOW);

    // LED verte : allumee si surveillance active, eteinte sinon
    digitalWrite(LED_VERTE, surveillanceActive ? HIGH : LOW);
  }

  // 10. Ventilateur : suit l'alarme

  bool voulu = ventilateurVerrouille;
  raisonVentilateur = ventilateurVerrouille ? "alarme active" : "pas d'alarme";

  // Securite : pas de ventilation devant une flamme (elle attise le feu)
  if (VENTIL_ARRET_SI_FLAMME && voulu && flammeDetectee) {
    voulu = false;
    raisonVentilateur = "flamme detectee";
  }

  if (voulu != ventilateurAllume) {

    ventilateurAllume = voulu;
    commanderRelais(ventilateurAllume);

    Serial.println();
    Serial.print(ventilateurAllume ? ">>> VENTILATEUR ALLUME (" : ">>> VENTILATEUR ETEINT (");
    Serial.print(raisonVentilateur);
    Serial.println(")");
  }

  // 11. Envoi au Raspberry Pi toutes les secondes

  if (millis() - dernierEnvoiMQTT >= PERIODE_MQTT) {

    dernierEnvoiMQTT = millis();

    envoyerMQTT(
      sonMaxMQTT,
      lumiere,
      flamme,
      obscurite,
      flammeDetectee,
      temperatureGrave,
      humiditeGrave
    );

    sonMaxMQTT = 0;
  }

  // 12. Affichage des mesures une par une

  if (millis() - dernierAffichage >= PERIODE_AFFICHAGE) {

    dernierAffichage = millis();

    switch (etapeAffichage) {

      case 0:
        Serial.println();
        Serial.println("------ MESURES DU LOCAL ------");
        Serial.print("1. Temperature : ");
        Serial.print(temperature);
        Serial.println(temperatureGrave ? " °C  -> GRAVE" : " °C  -> normale");
        break;

      case 1:
        Serial.print("2. Humidite : ");
        Serial.print(humidite);
        Serial.println(humiditeGrave ? " %  -> GRAVE" : " %  -> normale");
        break;

      case 2:
        Serial.print("3. Niveau sonore (max) : ");
        if (alarmeVerrouillee) {
          Serial.println("ecoute en pause (buzzer actif)");
        } else {
          Serial.print(sonMax);
          Serial.println(sonMax > SEUIL_SON ? "  -> BRUIT" : "  -> calme");
        }
        sonMax = 0;
        break;

      case 3:
        Serial.print("4. Luminosite : ");
        Serial.print(lumiere);
        Serial.println(obscurite ? "  -> OBSCURITE" : "  -> lumiere presente");
        break;

      case 4:
        Serial.print("5. Flamme : ");
        Serial.print(flamme);
        Serial.println(flammeDetectee ? "  -> FLAMME DETECTEE" : "  -> pas de flamme");
        break;

      case 5:
        Serial.print("6. Gaz (MQ-8) : ");
        if (!GAZ_ACTIF) {
          Serial.println("desactive");
        } else if (!gazPret) {
          Serial.print(gaz);
          Serial.print("  -> prechauffage, encore ");
          Serial.print((CHAUFFE_GAZ - millis()) / 1000);
          Serial.println(" s");
        } else {
          Serial.print(gaz);
          Serial.print(" (reference ");
          Serial.print(gazReference);
          Serial.print(")");
          Serial.println(gazDetecte ? "  -> GAZ DETECTE" : "  -> normal");
        }
        break;

      case 6:

        Serial.print("7. Alarme : ");

        if (!surveillanceActive) {

          Serial.println("SURVEILLANCE DESACTIVEE (depuis le site)");

        } else if (alarmeVerrouillee) {

          Serial.print("ACTIVE, attend le bouton  (cause :");
          if (causeObscurite) Serial.print(" obscurite");
          if (causeFlamme) Serial.print(" flamme");
          if (causeBruit) Serial.print(" bruit");
          if (causeTemperature) Serial.print(" temperature");
          if (causeHumidite) Serial.print(" humidite");
          if (causeGaz) Serial.print(" gaz");
          if (causeTest) Serial.print(" test");
          Serial.println(")");

        } else if (coupeeObscurite || coupeeFlamme
                   || coupeeTemperature || coupeeHumidite || coupeeGaz) {

          Serial.print("SURVEILLE (en silence jusqu'au retour a la normale :");
          if (coupeeObscurite) Serial.print(" obscurite");
          if (coupeeFlamme) Serial.print(" flamme");
          if (coupeeTemperature) Serial.print(" temperature");
          if (coupeeHumidite) Serial.print(" humidite");
          if (coupeeGaz) Serial.print(" gaz");
          Serial.println(")");

        } else {

          Serial.println("AUCUNE (LED verte)");
        }

        Serial.print("8. Ventilateur : ");
        Serial.print(ventilateurAllume ? "ON" : "OFF");
        Serial.print("  (");
        Serial.print(raisonVentilateur);
        Serial.println(")");

        Serial.print("9. Wi-Fi : ");
        Serial.print(WiFi.status() == WL_CONNECTED ? "CONNECTE" : "DECONNECTE");
        Serial.print("   MQTT : ");
        Serial.println(mqttClient.connected() ? "CONNECTE" : "DECONNECTE");

        Serial.println("------------------------------");
        break;
    }

    etapeAffichage = (etapeAffichage + 1) % 7;
  }

  delay(5);
}
