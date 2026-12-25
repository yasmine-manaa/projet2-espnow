/*
 * =====================================================================
 *  Projet 2 – VARIANTE DE RÉFÉRENCE : nœud ESP32 + DHT11 en Wi-Fi + MQTT
 *  SUP'COM – 3e année MIT – Projets IoT 2026
 * =====================================================================
 *
 *  Même matériel (3 DHT11 sur GPIO 4, 5 et 18, VCC sur 3V3), même cycle et même mesure du temps d'éveil que node_espnow,
 *  mais l'envoi se fait en Wi-Fi + MQTT directement vers Mosquitto (Raspberry Pi).
 *  Sert au tableau comparatif ESP-NOW vs Wi-Fi + MQTT
 *  (temps éveillé, énergie par message, portée, taux de perte).
 *
 *  Optimisations de connexion (pour une comparaison honnête) :
 *   - canal et BSSID du point d'accès mémorisés en RTC (reconnexion rapide)
 *   - IP fixe optionnelle (évite le DHCP)
 *
 *  Topic publié : wifi/node/<NODE_ID>/data   (JSON, même champs que la passerelle)
 *
 *  Bibliothèques : "PubSubClient" (Nick O'Leary), "DHT sensor library" (Adafruit),
 *                  "Adafruit Unified Sensor".
 *  Carte : "ESP32 Dev Module", core esp32 2.x ou 3.x.
 */

#include <WiFi.h>
#include <esp_wifi.h>
#include <esp_system.h>
#include <PubSubClient.h>
#include <DHT.h>

// =====================================================================
//  CONFIGURATION
// =====================================================================
#define NODE_ID          1
#define SLEEP_SECONDS    30

#include "secrets.h"                         // non versionné, voir secrets.example.h
const char *WIFI_SSID = SECRET_WIFI_SSID;    // point d'accès
const char *WIFI_PASS = SECRET_WIFI_PASS;
const char *MQTT_HOST = SECRET_MQTT_HOST;    // adresse IP du Raspberry Pi
const uint16_t MQTT_PORT = 1883;

#define USE_STATIC_IP    0                    // 1 = IP fixe (plus rapide que DHCP)
IPAddress STATIC_IP(192, 168, 1, 201);
IPAddress GATEWAY_IP(192, 168, 1, 1);
IPAddress SUBNET(255, 255, 255, 0);

#define DHT_PWR_PIN      -1          // -1 = VCC du DHT11 sur 3V3 (votre cablage) ; ex. 27 pour l'alimenter par GPIO
#define DHT_TYPE         DHT11
// Broches DATA des DHT11 (mêmes que le nœud ESP-NOW)
const uint8_t DHT_PINS[] = {4, 5, 18};
#define MAX_SENSORS      3
#define DHT_WARMUP_MS    1500

#define VBAT_PIN         -1
#define VBAT_DIVIDER     2.0f

#define WIFI_TIMEOUT_MS  10000
#define DEBUG            1

// Réduction des pics de courant : mêmes réglages que le nœud ESP-NOW (comparaison équitable)
#define LOW_POWER_MODE   1           // 1 = CPU à 80 MHz + puissance d'émission réduite
#define TX_POWER_QDBM    34          // 34 = 8,5 dBm

// =====================================================================
//  MÉMOIRE RTC (survit au deep sleep ET aux redémarrages par chute de tension)
// =====================================================================
#define RTC_MAGIC 0x57494649UL       // "WIFI"
RTC_NOINIT_ATTR uint32_t rtcMagic;
RTC_NOINIT_ATTR uint32_t rtcSeq;
RTC_NOINIT_ATTR uint16_t rtcSession;
RTC_NOINIT_ATTR uint16_t rtcPrevAwakeMs;
RTC_NOINIT_ATTR uint8_t  rtcPrevOk;
RTC_NOINIT_ATTR uint8_t  rtcChannel;     // 0 = inconnu
RTC_NOINIT_ATTR uint8_t  rtcBssid[6];

const int NUM_DHT = sizeof(DHT_PINS) / sizeof(DHT_PINS[0]);
static_assert(NUM_DHT >= 1 && NUM_DHT <= MAX_SENSORS, "1 a 3 capteurs DHT11");
DHT         *dhtSensors[MAX_SENSORS];
WiFiClient   net;
PubSubClient mqtt(net);

// =====================================================================
//  MESURES
// =====================================================================
// Lit tous les DHT11 ; renvoie un masque (bit i = capteur i valide).
uint8_t readSensors(float *t, float *h) {
#if DHT_PWR_PIN >= 0
  pinMode(DHT_PWR_PIN, OUTPUT);
  digitalWrite(DHT_PWR_PIN, HIGH);
#endif
  for (int i = 0; i < NUM_DHT; i++) {
    dhtSensors[i] = new DHT(DHT_PINS[i], DHT_TYPE);
    dhtSensors[i]->begin();
  }
#if DHT_PWR_PIN >= 0
  delay(DHT_WARMUP_MS);
#else
  delay(50);
#endif
  uint8_t mask = 0;
  for (int i = 0; i < NUM_DHT; i++) {
    t[i] = NAN;
    h[i] = NAN;
    for (int attempt = 0; attempt < 2; attempt++) {
      float tt = dhtSensors[i]->readTemperature(false, true);
      float hh = dhtSensors[i]->readHumidity();
      if (!isnan(tt) && !isnan(hh)) {
        t[i] = tt;
        h[i] = hh;
        mask |= (1 << i);
        break;
      }
      delay(1100);
    }
  }
#if DHT_PWR_PIN >= 0
  digitalWrite(DHT_PWR_PIN, LOW);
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
//  WI-FI
// =====================================================================
bool connectWifi() {
  WiFi.persistent(false);
  WiFi.mode(WIFI_STA);
#if LOW_POWER_MODE
  esp_wifi_set_max_tx_power(TX_POWER_QDBM);
#endif
#if USE_STATIC_IP
  WiFi.config(STATIC_IP, GATEWAY_IP, SUBNET);
#endif

  if (rtcChannel != 0) {
    WiFi.begin(WIFI_SSID, WIFI_PASS, rtcChannel, rtcBssid);   // reconnexion rapide
  } else {
    WiFi.begin(WIFI_SSID, WIFI_PASS);
  }

  uint32_t t0 = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - t0 < WIFI_TIMEOUT_MS) {
    delay(10);
  }

  if (WiFi.status() != WL_CONNECTED) {
    rtcChannel = 0;              // informations périmées : scan complet au prochain réveil
    return false;
  }
  rtcChannel = (uint8_t)WiFi.channel();
  memcpy(rtcBssid, WiFi.BSSID(), 6);
  return true;
}

void goToSleep() {
  mqtt.disconnect();
  WiFi.disconnect(true);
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
  setCpuFrequencyMhz(80);
#endif
#if DEBUG
  Serial.begin(115200);
  delay(100);
#endif

  esp_reset_reason_t rr = esp_reset_reason();
  bool keepState = (rtcMagic == RTC_MAGIC) &&
                   (rr == ESP_RST_DEEPSLEEP || rr == ESP_RST_SW || rr == ESP_RST_BROWNOUT);
  if (!keepState) {
    rtcMagic   = RTC_MAGIC;
    rtcSession = (uint16_t)(esp_random() & 0xFFFF);
    if (rtcSession == 0) rtcSession = 1;
    rtcSeq = 0;
    rtcPrevAwakeMs = 0;
    rtcPrevOk = 1;
    rtcChannel = 0;
  }
#if DEBUG
  Serial.printf("Noeud Wi-Fi %d | session %u | seq %lu | demarrage : %s (%d)\n", NODE_ID,
                (unsigned)rtcSession, (unsigned long)rtcSeq,
                rr == ESP_RST_DEEPSLEEP ? "reveil normal" :
                rr == ESP_RST_BROWNOUT  ? "CHUTE DE TENSION" :
                rr == ESP_RST_POWERON   ? "mise sous tension" : "autre", (int)rr);
#endif

  float t[MAX_SENSORS], h[MAX_SENSORS];
  uint8_t okMask = readSensors(t, h);
  uint16_t vbat = readBatteryMv();

  uint32_t tRadio = millis();
  bool ok = false;
  int rssi = 0;
  uint32_t connectMs = 0;

  if (connectWifi()) {
    rssi = WiFi.RSSI();
    mqtt.setServer(MQTT_HOST, MQTT_PORT);
    mqtt.setBufferSize(512);   // le message JSON (3 capteurs) dépasse les 256 octets par défaut
    char clientId[24];
    snprintf(clientId, sizeof(clientId), "wifi-node-%d", NODE_ID);
    if (mqtt.connect(clientId)) {
      connectMs = millis() - tRadio;

      // Mêmes champs que la passerelle ESP-NOW : temp1..3, hum1..3, moyennes.
      char sensors[200];
      size_t pos = 0;
      float sumT = 0, sumH = 0;
      int nOk = 0;
      for (int i = 0; i < MAX_SENSORS; i++) {
        if (i < NUM_DHT && (okMask & (1 << i))) {
          pos += snprintf(sensors + pos, sizeof(sensors) - pos,
                          "\"temp%d\":%.1f,\"hum%d\":%.1f,", i + 1, t[i], i + 1, h[i]);
          sumT += t[i]; sumH += h[i]; nOk++;
        } else {
          pos += snprintf(sensors + pos, sizeof(sensors) - pos,
                          "\"temp%d\":null,\"hum%d\":null,", i + 1, i + 1);
        }
      }
      char avg[48];
      if (nOk > 0) snprintf(avg, sizeof(avg), "\"temp_avg\":%.1f,\"hum_avg\":%.1f", sumT / nOk, sumH / nOk);
      else         strcpy(avg, "\"temp_avg\":null,\"hum_avg\":null");

      char payload[420];
      snprintf(payload, sizeof(payload),
               "{\"type\":\"wifi_data\",\"node\":%d,\"seq\":%lu,\"session\":%u,"
               "%s%s,\"sensors_ok\":%d,\"vbat_mv\":%u,\"rssi\":%d,"
               "\"prev_awake_ms\":%u,\"prev_ok\":%u,\"connect_ms\":%lu}",
               NODE_ID, (unsigned long)rtcSeq, (unsigned)rtcSession, sensors, avg, nOk,
               (unsigned)vbat, rssi, (unsigned)rtcPrevAwakeMs, (unsigned)rtcPrevOk,
               (unsigned long)connectMs);

      char topic[40];
      snprintf(topic, sizeof(topic), "wifi/node/%d/data", NODE_ID);
      ok = mqtt.publish(topic, payload);
      mqtt.loop();
      delay(10);                 // laisse partir le paquet TCP avant de couper
#if DEBUG
      Serial.printf("Noeud Wi-Fi %d | seq %lu | connexion %lu ms | publication %s (%u octets)\n",
                    NODE_ID, (unsigned long)rtcSeq, (unsigned long)connectMs, ok ? "OK" : "ECHEC",
                    (unsigned)strlen(payload));
      Serial.println(payload);
#endif
    }
#if DEBUG
    else Serial.println("Connexion MQTT impossible (verifier MQTT_HOST)");
#endif
  }
#if DEBUG
  else Serial.println("Connexion Wi-Fi impossible (verifier SSID / mot de passe)");
#endif

  rtcPrevOk = ok ? 1 : 0;
  rtcSeq++;
  goToSleep();
}

void loop() {
  // Jamais atteint.
}
