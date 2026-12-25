/*
 * =====================================================================
 *  Projet 2 – Réseau de capteurs ESP-NOW avec passerelle
 *  Firmware : NŒUD CAPTEUR ESP32 + DHT11 (deep sleep, ESP-NOW, ACK)
 *  SUP'COM – 3e année MIT – Projets IoT 2026
 * =====================================================================
 *
 *  Cycle normal (RANGE_TEST = 0) :
 *   réveil -> lecture des DHT11
 *   -> envoi ESP-NOW -> attente de l'ACK (retransmissions si besoin) -> deep sleep
 *
 *  Mode test de portée (RANGE_TEST = 1) : le nœud reste éveillé et envoie une
 *  trame toutes les RANGE_PERIOD_MS, sans retransmission, pour tracer la
 *  courbe « taux de perte en fonction de la distance » (voir les lignes
 *  {"type":"stats"} de la passerelle, champ loss_pct).
 *
 *  Câblage (ESP32 DevKit) :
 *   3 DHT11 : DATA -> GPIO 4, GPIO 5 et GPIO 18 (tableau DHT_PINS)
 *             VCC  -> 3V3 (DHT_PWR_PIN = -1 : capteurs alimentés en permanence)
 *             GND  -> GND
 *   Option basse consommation : VCC des capteurs sur GPIO 27 et DHT_PWR_PIN = 27
 *   (module DHT11 3 broches : la résistance de tirage est déjà sur le module)
 *   Batterie (optionnel) -> diviseur 100k/100k -> GPIO 35, puis VBAT_PIN = 35
 *
 *  Pour CHAQUE nœud : changer NODE_ID (1, 2, 3) et, en mode chiffré, LMK_KEY.
 *  Bibliothèques : "DHT sensor library" (Adafruit) + "Adafruit Unified Sensor".
 *  Carte : "ESP32 Dev Module", core esp32 2.x ou 3.x.
 *  Pour les mesures d'énergie : DEBUG = 0 (la série allonge le temps d'éveil).
 */

#include <WiFi.h>
#include <esp_now.h>
#include <esp_wifi.h>
#include <esp_arduino_version.h>
#include <esp_system.h>
#include <DHT.h>

// =====================================================================
//  CONFIGURATION
// =====================================================================
#define NODE_ID          1           // 1, 2 ou 3 : UNIQUE pour chaque nœud
#define USE_ENCRYPTION   1           // identique à la passerelle
#define WIFI_CHANNEL     1           // identique à la passerelle
#define SLEEP_SECONDS    30          // période de mesure en fonctionnement normal

#define DHT_PWR_PIN      -1          // -1 = VCC du DHT11 sur 3V3 (votre cablage) ; ex. 27 pour l'alimenter par GPIO
#define DHT_TYPE         DHT11
// Broches DATA des DHT11 (1 à 3 capteurs). Pour un seul capteur : {4}
const uint8_t DHT_PINS[] = {4, 5, 18};
#define DHT_WARMUP_MS    1500        // stabilisation après mise sous tension

#define VBAT_PIN         -1          // ex. 35 ; -1 = pas de mesure de batterie
#define VBAT_DIVIDER     2.0f        // rapport du diviseur

#define MAX_RETRIES      3           // retransmissions max sans ACK
#define ACK_TIMEOUT_MS   60          // attente de l'ACK par tentative

#define RANGE_TEST       0           // 1 = mode test de portée (pas de sommeil)
#define RANGE_PERIOD_MS  200         // une trame toutes les 200 ms en test de portée

#define DEBUG            1           // 0 pour les mesures d'énergie

// Réduction des pics de courant (alimentation faible -> chutes de tension)
#define LOW_POWER_MODE   1           // 1 = CPU à 80 MHz + puissance d'émission réduite
#define TX_POWER_QDBM    34          // puissance radio en 1/4 dBm : 34 = 8,5 dBm (max 84 = 21 dBm)

// MAC de la passerelle (relevée avec votre code de test).
const uint8_t GATEWAY_MAC[6] = {0x58, 0xBF, 0x25, 0x18, 0x0A, 0x38};

#if USE_ENCRYPTION
#include "secrets.h"                        // PMK_TXT et LMK_TXT (non versionné, voir secrets.example.h)
const char PMK_KEY[] = PMK_TXT;              // 16 caractères, comme la passerelle
const char LMK_KEY[] = LMK_TXT;              // 16 caractères, propre à CE nœud
#else
#define LMK_TXT ""
#endif

// =====================================================================
//  PROTOCOLE (identique dans gateway_espnow.ino)
// =====================================================================
#define PROTO_VERSION  2
#define MAX_SENSORS    3
#define MSG_DATA       0x01
#define MSG_ACK        0x02

typedef struct __attribute__((packed)) {
  uint8_t  type;
  uint8_t  version;
  uint8_t  node_id;
  uint8_t  flags;
  uint16_t session;
  uint32_t seq;
  int16_t  temp_x10[MAX_SENSORS];
  uint16_t hum_x10[MAX_SENSORS];
  uint16_t vbat_mv;
  uint16_t prev_awake_ms;
  uint8_t  prev_retries;
  uint8_t  prev_acked;
} DataMsg;

typedef struct __attribute__((packed)) {
  uint8_t  type;
  uint8_t  version;
  uint8_t  node_id;
  uint8_t  reserved;
  uint32_t seq;
} AckMsg;

// =====================================================================
//  MÉMOIRE RTC
// =====================================================================
// RTC_NOINIT_ATTR : zone de la mémoire RTC qui n'est PAS réinitialisée au
// démarrage. Elle survit au deep sleep ET aux redémarrages logiciels
// (rst:0x3 SW_RESET) que certaines cartes font juste après le réveil.
// Un « nombre magique » indique si son contenu est valide.
#define RTC_MAGIC 0x50524A32UL       // "PRJ2"
RTC_NOINIT_ATTR uint32_t rtcMagic;
RTC_NOINIT_ATTR uint32_t rtcSeq;
RTC_NOINIT_ATTR uint16_t rtcSession;
RTC_NOINIT_ATTR uint16_t rtcPrevAwakeMs;
RTC_NOINIT_ATTR uint8_t  rtcPrevRetries;
RTC_NOINIT_ATTR uint8_t  rtcPrevAcked;

// =====================================================================
//  VARIABLES
// =====================================================================
volatile bool     ackReceived = false;
volatile uint32_t waitedSeq   = 0;

const int NUM_DHT = sizeof(DHT_PINS) / sizeof(DHT_PINS[0]);
static_assert(NUM_DHT >= 1 && NUM_DHT <= MAX_SENSORS, "1 a 3 capteurs DHT11");

DHT     *dhtSensors[MAX_SENSORS];
float    lastTemp[MAX_SENSORS];
float    lastHum[MAX_SENSORS];
uint8_t  lastOkMask = 0;          // bit i = capteur i lu correctement
uint16_t lastVbat   = 0;

uint32_t rangeSent  = 0;
uint32_t rangeAcked = 0;
uint32_t lastSendMs = 0;

// =====================================================================
//  CALLBACK DE RÉCEPTION DE L'ACK (signature selon la version du core)
// =====================================================================
#if ESP_ARDUINO_VERSION_MAJOR >= 3
void onDataRecv(const esp_now_recv_info_t *info, const uint8_t *data, int len) {
  const uint8_t *mac = info->src_addr;
#else
void onDataRecv(const uint8_t *mac, const uint8_t *data, int len) {
#endif
  if (len != (int)sizeof(AckMsg)) return;
  if (memcmp(mac, GATEWAY_MAC, 6) != 0) return;
  AckMsg a;
  memcpy(&a, data, sizeof(a));
  if (a.type == MSG_ACK && a.version == PROTO_VERSION &&
      a.node_id == NODE_ID && a.seq == waitedSeq) {
    ackReceived = true;
  }
}

// =====================================================================
//  MESURES
// =====================================================================
// Lit tous les DHT11 ; renvoie un masque (bit i = capteur i valide).
uint8_t readSensors() {
#if DHT_PWR_PIN >= 0
  pinMode(DHT_PWR_PIN, OUTPUT);
  digitalWrite(DHT_PWR_PIN, HIGH);
#endif
  for (int i = 0; i < NUM_DHT; i++) {
    dhtSensors[i] = new DHT(DHT_PINS[i], DHT_TYPE);
    dhtSensors[i]->begin();
  }
#if DHT_PWR_PIN >= 0
  delay(DHT_WARMUP_MS);       // capteurs qui viennent d'etre alimentes
#else
  delay(50);                  // capteurs deja alimentes en permanence
#endif

  uint8_t mask = 0;
  for (int i = 0; i < NUM_DHT; i++) {
    lastTemp[i] = NAN;
    lastHum[i]  = NAN;
    for (int attempt = 0; attempt < 2; attempt++) {
      float t = dhtSensors[i]->readTemperature(false, true);   // lecture forcée
      float h = dhtSensors[i]->readHumidity();                 // même trame
      if (!isnan(t) && !isnan(h)) {
        lastTemp[i] = t;
        lastHum[i]  = h;
        mask |= (1 << i);
        break;
      }
      delay(1100);            // le DHT11 exige ~1 s entre deux lectures
    }
  }

#if DHT_PWR_PIN >= 0
  digitalWrite(DHT_PWR_PIN, LOW);                 // coupe les capteurs
  for (int i = 0; i < NUM_DHT; i++) pinMode(DHT_PINS[i], INPUT);
#endif
  return mask;
}

uint16_t readBatteryMv() {
#if VBAT_PIN >= 0
  uint32_t sum = 0;
  for (int i = 0; i < 8; i++) sum += analogReadMilliVolts(VBAT_PIN);
  return (uint16_t)((sum / 8) * VBAT_DIVIDER);
#else
  return 0;
#endif
}

// =====================================================================
//  RADIO
// =====================================================================
bool radioInit() {
  WiFi.mode(WIFI_STA);
  WiFi.disconnect();
  esp_wifi_set_channel(WIFI_CHANNEL, WIFI_SECOND_CHAN_NONE);

#if LOW_POWER_MODE
  esp_wifi_set_max_tx_power(TX_POWER_QDBM);   // même valeur que la variante Wi-Fi
#endif
  if (esp_now_init() != ESP_OK) return false;
  esp_now_register_recv_cb(onDataRecv);

  esp_now_peer_info_t peer;
  memset(&peer, 0, sizeof(peer));
  memcpy(peer.peer_addr, GATEWAY_MAC, 6);
  peer.channel = WIFI_CHANNEL;
  peer.ifidx   = WIFI_IF_STA;
#if USE_ENCRYPTION
  esp_now_set_pmk((const uint8_t *)PMK_KEY);
  peer.encrypt = true;
  memcpy(peer.lmk, LMK_KEY, ESP_NOW_KEY_LEN);
#else
  peer.encrypt = false;
#endif
  return esp_now_add_peer(&peer) == ESP_OK;
}

void buildMsg(DataMsg &msg, uint32_t seq) {
  memset(&msg, 0, sizeof(msg));
  msg.type          = MSG_DATA;
  msg.version       = PROTO_VERSION;
  msg.node_id       = NODE_ID;
  msg.flags         = lastOkMask;
  msg.session       = rtcSession;
  msg.seq           = seq;
  for (int i = 0; i < NUM_DHT; i++) {
    if (lastOkMask & (1 << i)) {
      msg.temp_x10[i] = (int16_t)lroundf(lastTemp[i] * 10.0f);
      msg.hum_x10[i]  = (uint16_t)lroundf(lastHum[i] * 10.0f);
    }
  }
  msg.vbat_mv       = lastVbat;
  msg.prev_awake_ms = rtcPrevAwakeMs;
  msg.prev_retries  = rtcPrevRetries;
  msg.prev_acked    = rtcPrevAcked;
}

// Envoie et attend l'ACK ; renvoie le nombre de retransmissions utilisées.
uint8_t sendWithRetries(const DataMsg &msg, uint8_t maxRetries, bool &acked) {
  acked = false;
  uint8_t attempt = 0;
  for (attempt = 0; attempt <= maxRetries; attempt++) {
    ackReceived = false;
    waitedSeq   = msg.seq;
    if (esp_now_send(GATEWAY_MAC, (const uint8_t *)&msg, sizeof(msg)) == ESP_OK) {
      uint32_t t0 = millis();
      while (!ackReceived && (millis() - t0) < ACK_TIMEOUT_MS) {
        delay(1);
      }
    }
    if (ackReceived) {
      acked = true;
      return attempt;
    }
    if (attempt < maxRetries) delay(5 + (esp_random() % 20));   // attente aléatoire
  }
  return maxRetries;
}

void goToSleep() {
  esp_now_deinit();
  WiFi.mode(WIFI_OFF);

  uint32_t awake = millis();
  rtcPrevAwakeMs = (uint16_t)(awake > 65535 ? 65535 : awake);

#if DEBUG
  Serial.printf("Eveil : %lu ms -> deep sleep %d s\n\n", (unsigned long)awake, SLEEP_SECONDS);
  Serial.flush();
#endif
  esp_sleep_enable_timer_wakeup((uint64_t)SLEEP_SECONDS * 1000000ULL);
  esp_deep_sleep_start();
}

// =====================================================================
//  SETUP
// =====================================================================
void setup() {
#if LOW_POWER_MODE
  setCpuFrequencyMhz(80);                      // moins de courant, largement suffisant ici
#endif
#if DEBUG
  Serial.begin(115200);
  delay(100);
#endif

  // On garde le compteur après un réveil (DEEPSLEEP) ou un redémarrage
  // logiciel (SW) ; on repart de zéro seulement après une vraie mise sous
  // tension, un reset par le bouton EN, ou si la mémoire RTC n'est pas valide.
  esp_reset_reason_t rr = esp_reset_reason();
  // BROWNOUT : chute de tension au réveil (alimentation USB trop faible) ;
  // la mémoire RTC est conservée, on garde donc aussi le compteur.
  bool keepState = (rtcMagic == RTC_MAGIC) &&
                   (rr == ESP_RST_DEEPSLEEP || rr == ESP_RST_SW ||
                    rr == ESP_RST_BROWNOUT);
  if (!keepState) {
    rtcMagic   = RTC_MAGIC;
    rtcSession = (uint16_t)(esp_random() & 0xFFFF);
    if (rtcSession == 0) rtcSession = 1;
    rtcSeq         = 0;
    rtcPrevAwakeMs = 0;
    rtcPrevRetries = 0;
    rtcPrevAcked   = 1;
  }

  // 1. Mesures avant d'allumer la radio.
  lastOkMask = readSensors();
  lastVbat  = readBatteryMv();

  // 2. Radio.
  bool radioOk = radioInit();

#if DEBUG
  const char *rrName = (rr == ESP_RST_DEEPSLEEP) ? "reveil normal" :
                       (rr == ESP_RST_BROWNOUT)  ? "CHUTE DE TENSION" :
                       (rr == ESP_RST_POWERON)   ? "mise sous tension" :
                       (rr == ESP_RST_SW)        ? "redemarrage logiciel" : "autre";
  Serial.printf("Noeud %d | session %u | seq %lu | demarrage : %s (%d)%s\n", NODE_ID,
                (unsigned)rtcSession, (unsigned long)rtcSeq, rrName, (int)rr,
                keepState ? "" : " -> nouvelle session");
  Serial.printf("  Chiffrement : %s | MAC du noeud : %s\n",
                USE_ENCRYPTION ? "OUI (LMK " LMK_TXT ")" : "NON", WiFi.macAddress().c_str());
  for (int i = 0; i < NUM_DHT; i++) {
    if (lastOkMask & (1 << i))
      Serial.printf("  DHT11 n%d (GPIO %d) : T = %.1f C  H = %.1f %%\n",
                    i + 1, DHT_PINS[i], lastTemp[i], lastHum[i]);
    else
      Serial.printf("  DHT11 n%d (GPIO %d) : lecture impossible (verifier le cablage)\n",
                    i + 1, DHT_PINS[i]);
  }
  if (!radioOk)  Serial.println("  ERREUR : initialisation ESP-NOW");
#endif

#if RANGE_TEST
  // Mode portée : on reste éveillé, tout se passe dans loop().
  (void)radioOk;
  return;
#else
  // 3. Envoi avec ACK et retransmissions.
  bool acked = false;
  if (radioOk) {
    DataMsg msg;
    buildMsg(msg, rtcSeq);
    rtcPrevRetries = sendWithRetries(msg, MAX_RETRIES, acked);
  } else {
    rtcPrevRetries = 0;
  }
  rtcPrevAcked = acked ? 1 : 0;

#if DEBUG
  Serial.printf("  ACK %s (%u retransmission(s))\n", acked ? "recu" : "ABSENT", rtcPrevRetries);
#endif

  // Le numéro avance toujours : un message abandonné devient un trou,
  // compté comme perte par la passerelle.
  rtcSeq++;

  // 4. Sommeil.
  goToSleep();
#endif
}

// =====================================================================
//  LOOP : utilisée seulement en mode test de portée
// =====================================================================
void loop() {
#if RANGE_TEST
  if (millis() - lastSendMs >= RANGE_PERIOD_MS) {
    lastSendMs = millis();
    DataMsg msg;
    buildMsg(msg, rtcSeq);
    bool acked = false;
    sendWithRetries(msg, 0, acked);          // aucune retransmission : perte brute
    rtcSeq++;
    rangeSent++;
    if (acked) rangeAcked++;
#if DEBUG
    if (rangeSent % 50 == 0) {
      Serial.printf("Portee : %lu envoyes, %lu acquittes (%.1f %% de perte vue du noeud)\n",
                    (unsigned long)rangeSent, (unsigned long)rangeAcked,
                    100.0f * (rangeSent - rangeAcked) / rangeSent);
    }
#endif
  }
#else
  // Jamais atteint : le nœud repart de setup() à chaque réveil.
#endif
}
