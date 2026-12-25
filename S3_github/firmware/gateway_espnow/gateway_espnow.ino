/*
 * =====================================================================
 *  Projet 2 – Réseau de capteurs ESP-NOW avec passerelle
 *  Firmware : PASSERELLE ESP32   (ESP-NOW  ->  série USB  ->  Raspberry Pi)
 *  SUP'COM – 3e année MIT – Projets IoT 2026
 * =====================================================================
 *
 *  Rôle :
 *   1. Recevoir les mesures des nœuds en ESP-NOW (chiffré si USE_ENCRYPTION = 1).
 *   2. Renvoyer un accusé de réception (ACK) à chaque mesure.
 *   3. Détecter les doublons (retransmissions) et les pertes (trous de séquence).
 *   4. Horodater (heure envoyée par le Raspberry Pi : "TIME <epoch_ms>").
 *   5. Écrire chaque événement en JSON, une ligne par message, sur la série USB.
 *
 *  MISE EN ROUTE EN DEUX ÉTAPES
 *   Étape 1 : USE_ENCRYPTION = 0 (ici ET dans les nœuds). Rien d'autre à régler :
 *             la passerelle apprend automatiquement la MAC de chaque nœud.
 *   Étape 2 : USE_ENCRYPTION = 1 partout, puis recopier dans NODES[] la MAC
 *             de chaque nœud (affichée par la passerelle : {"type":"new_node",...}
 *             à l'étape 1, ou par le nœud lui-même au démarrage).
 *
 *  Carte : "ESP32 Dev Module", core esp32 2.x ou 3.x. Aucune bibliothèque externe.
 *  Le protocole (DataMsg, AckMsg, canal, clés) doit être identique dans node_espnow.ino.
 */

#include <WiFi.h>
#include <esp_now.h>
#include <esp_wifi.h>
#include <esp_arduino_version.h>

// =====================================================================
//  CONFIGURATION
// =====================================================================
#define USE_ENCRYPTION   1          // 0 = test sans chiffrement, 1 = chiffré
#define WIFI_CHANNEL     1          // identique sur tous les nœuds
#define SERIAL_BAUD      115200
#define STATS_PERIOD_MS  30000UL    // statistiques automatiques
#define MAX_NODES        10         // identifiants de nœud acceptés : 1 à 10
#define RX_QUEUE_LEN     32
#define AFFICHAGE_LISIBLE 0         // 1 = affiche aussi les mesures en clair (ignoré par le Raspberry Pi)

#if USE_ENCRYPTION
// Clé maître (PMK) : exactement 16 caractères, identique partout.
#include "secrets.h"                 // PMK_TXT, LMK_NODE1 (non versionné, voir secrets.example.h)
const char PMK_KEY[] = PMK_TXT;

// Un nœud = identifiant + MAC + clé locale LMK (16 caractères, identique au nœud).
struct NodeConfig {
  uint8_t     id;
  uint8_t     mac[6];
  const char *lmk;
};

// MAC du nœud relevée dans la ligne "new_node" (mode non chiffré)
// Exemple : A4:CF:12:9B:3E:10  ->  {0xA4, 0xCF, 0x12, 0x9B, 0x3E, 0x10}
const NodeConfig NODES[] = {
  { 1, {0x58, 0xBF, 0x25, 0x83, 0x54, 0x78}, LMK_NODE1 },   // nœud 1 : 58:BF:25:83:54:78
};
const int NODE_COUNT = sizeof(NODES) / sizeof(NODES[0]);
#endif

// =====================================================================
//  PROTOCOLE (identique dans node_espnow.ino)
// =====================================================================
#define PROTO_VERSION  2
#define MAX_SENSORS    3          // jusqu'à 3 DHT11 par nœud
#define MSG_DATA       0x01
#define MSG_ACK        0x02

typedef struct __attribute__((packed)) {
  uint8_t  type;           // MSG_DATA
  uint8_t  version;        // PROTO_VERSION
  uint8_t  node_id;        // 1..MAX_NODES
  uint8_t  flags;          // bit i = 1 : lecture du DHT11 n° i+1 valide
  uint16_t session;        // aléatoire, change à chaque mise sous tension du nœud
  uint32_t seq;            // numéro de séquence
  int16_t  temp_x10[MAX_SENSORS]; // température x10 (°C) de chaque DHT11
  uint16_t hum_x10[MAX_SENSORS];  // humidité x10 (%) de chaque DHT11
  uint16_t vbat_mv;        // batterie (mV), 0 si non mesurée
  uint16_t prev_awake_ms;  // durée d'éveil du cycle précédent
  uint8_t  prev_retries;   // retransmissions du cycle précédent
  uint8_t  prev_acked;     // 1 si le message précédent a été acquitté
} DataMsg;

typedef struct __attribute__((packed)) {
  uint8_t  type;           // MSG_ACK
  uint8_t  version;
  uint8_t  node_id;
  uint8_t  reserved;
  uint32_t seq;            // numéro acquitté
} AckMsg;

// =====================================================================
//  ÉTAT
// =====================================================================
// Le callback ESP-NOW (tâche Wi-Fi) copie la trame dans une file ;
// tout le traitement (ACK, JSON, série) se fait dans loop().
typedef struct {
  uint8_t  mac[6];
  int8_t   rssi;
  uint32_t rx_ms;
  uint8_t  data[sizeof(DataMsg)];
} RxItem;

struct NodeState {
  bool     peerAdded;     // pair ESP-NOW enregistré (pour l'ACK)
  uint8_t  mac[6];
  bool     seen;          // au moins une mesure reçue
  uint16_t session;
  uint32_t last_seq;
  uint32_t rx;            // mesures uniques reçues
  uint32_t dup;           // doublons (retransmissions déjà reçues)
  uint32_t lost;          // mesures manquantes (trous de séquence)
  uint32_t resets;        // redémarrages du nœud
  uint32_t ack_fail;      // ACK impossibles à envoyer
  int8_t   last_rssi;
  uint32_t last_rx_ms;
};

NodeState     nodes[MAX_NODES + 1];   // indice = identifiant du nœud (0 inutilisé)
QueueHandle_t rxQueue = NULL;

volatile uint32_t cntBadLen    = 0;   // longueur de trame invalide
volatile uint32_t cntQueueDrop = 0;   // file pleine
uint32_t cntUnknown = 0;              // nœud refusé (MAC inconnue)
uint32_t cntBadMsg  = 0;              // type / version / identifiant invalides

bool     timeSynced    = false;
uint64_t epochOffsetMs = 0;           // epoch_ms = epochOffsetMs + millis()
uint32_t lastStatsMs   = 0;

char   cmdBuf[64];
size_t cmdLen = 0;

// =====================================================================
//  OUTILS
// =====================================================================
void macToStr(const uint8_t *mac, char *out) {
  sprintf(out, "%02X:%02X:%02X:%02X:%02X:%02X",
          mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
}

uint64_t timestampMs(uint32_t rx_ms) {
  return timeSynced ? (epochOffsetMs + rx_ms) : 0;
}

void printError(const char *msg) {
  Serial.print("{\"type\":\"error\",\"msg\":\"");
  Serial.print(msg);
  Serial.println("\"}");
}

// Ajoute un pair ESP-NOW (nécessaire pour lui renvoyer l'ACK).
bool addPeer(const uint8_t *mac, bool encrypt, const char *lmk) {
  if (esp_now_is_peer_exist(mac)) return true;
  esp_now_peer_info_t peer;
  memset(&peer, 0, sizeof(peer));
  memcpy(peer.peer_addr, mac, 6);
  peer.channel = WIFI_CHANNEL;
  peer.ifidx   = WIFI_IF_STA;
  peer.encrypt = encrypt;
  if (encrypt && lmk != NULL) memcpy(peer.lmk, lmk, ESP_NOW_KEY_LEN);
  return esp_now_add_peer(&peer) == ESP_OK;
}

// =====================================================================
//  CALLBACK DE RÉCEPTION (signature différente selon la version du core)
// =====================================================================
#if ESP_ARDUINO_VERSION_MAJOR >= 3
void onDataRecv(const esp_now_recv_info_t *info, const uint8_t *data, int len) {
  const uint8_t *mac  = info->src_addr;
  int8_t         rssi = (info->rx_ctrl != NULL) ? (int8_t)info->rx_ctrl->rssi : 0;
#else
void onDataRecv(const uint8_t *mac, const uint8_t *data, int len) {
  int8_t rssi = 0;   // RSSI non disponible avec le core 2.x
#endif
  if (len != (int)sizeof(DataMsg)) {
    cntBadLen = cntBadLen + 1;
    return;
  }
  RxItem it;
  memcpy(it.mac, mac, 6);
  it.rssi  = rssi;
  it.rx_ms = millis();
  memcpy(it.data, data, sizeof(DataMsg));
  if (xQueueSend(rxQueue, &it, 0) != pdTRUE) {
    cntQueueDrop = cntQueueDrop + 1;
  }
}

// =====================================================================
//  ACK
// =====================================================================
void sendAck(uint8_t nodeId, uint32_t seq) {
  AckMsg ack;
  ack.type     = MSG_ACK;
  ack.version  = PROTO_VERSION;
  ack.node_id  = nodeId;
  ack.reserved = 0;
  ack.seq      = seq;
  if (esp_now_send(nodes[nodeId].mac, (const uint8_t *)&ack, sizeof(ack)) != ESP_OK) {
    nodes[nodeId].ack_fail++;
  }
}

// =====================================================================
//  TRAITEMENT D'UNE MESURE
// =====================================================================
void handleItem(const RxItem &it) {
  DataMsg m;
  memcpy(&m, it.data, sizeof(m));
  if (m.type != MSG_DATA || m.version != PROTO_VERSION ||
      m.node_id < 1 || m.node_id > MAX_NODES) {
    cntBadMsg++;
    return;
  }

  NodeState &s = nodes[m.node_id];
  char macStr[18];
  macToStr(it.mac, macStr);

#if USE_ENCRYPTION
  // Seuls les nœuds déclarés dans NODES[] sont acceptés.
  if (!s.peerAdded || memcmp(s.mac, it.mac, 6) != 0) {
    cntUnknown++;
    return;
  }
#else
  // Mode test : la passerelle apprend la MAC du nœud au premier message.
  if (!s.peerAdded || memcmp(s.mac, it.mac, 6) != 0) {
    if (!addPeer(it.mac, false, NULL)) {
      cntUnknown++;
      printError("ajout du pair impossible");
      return;
    }
    memcpy(s.mac, it.mac, 6);
    s.peerAdded = true;
    Serial.printf("{\"type\":\"new_node\",\"node\":%u,\"mac\":\"%s\"}\n", m.node_id, macStr);
  }
#endif

  // ACK immédiat (aussi pour un doublon : son ACK précédent a été perdu).
  sendAck(m.node_id, m.seq);

  s.last_rssi  = it.rssi;
  s.last_rx_ms = it.rx_ms;

  bool duplicate = false;
  if (!s.seen || m.session != s.session) {
    if (s.seen) s.resets++;           // nœud redémarré : nouvelle session
    s.seen    = true;
    s.session = m.session;
  } else if (m.seq <= s.last_seq) {
    duplicate = true;                 // retransmission déjà reçue
  } else if (m.seq > s.last_seq + 1) {
    s.lost += m.seq - s.last_seq - 1; // trou de séquence = pertes
  }

  uint64_t ts = timestampMs(it.rx_ms);

  if (duplicate) {
    s.dup++;
    Serial.printf("{\"type\":\"dup\",\"node\":%u,\"seq\":%lu,\"rssi\":%d,\"ts_ms\":%llu}\n",
                  m.node_id, (unsigned long)m.seq, (int)it.rssi, (unsigned long long)ts);
    return;
  }

  s.last_seq = m.seq;
  s.rx++;

  // Valeurs de chaque capteur ("null" si la lecture a échoué) et moyennes.
  char sensors[200];
  size_t pos = 0;
  float sumT = 0, sumH = 0;
  int nOk = 0;
  for (int i = 0; i < MAX_SENSORS; i++) {
    if (m.flags & (1 << i)) {
      float t = m.temp_x10[i] / 10.0f, h = m.hum_x10[i] / 10.0f;
      pos += snprintf(sensors + pos, sizeof(sensors) - pos,
                      "\"temp%d\":%.1f,\"hum%d\":%.1f,", i + 1, t, i + 1, h);
      sumT += t; sumH += h; nOk++;
    } else {
      pos += snprintf(sensors + pos, sizeof(sensors) - pos,
                      "\"temp%d\":null,\"hum%d\":null,", i + 1, i + 1);
    }
  }
  char avg[48];
  if (nOk > 0) snprintf(avg, sizeof(avg), "\"temp_avg\":%.1f,\"hum_avg\":%.1f", sumT / nOk, sumH / nOk);
  else         strcpy(avg, "\"temp_avg\":null,\"hum_avg\":null");

  char line[480];
  snprintf(line, sizeof(line),
           "{\"type\":\"data\",\"node\":%u,\"mac\":\"%s\",\"seq\":%lu,\"session\":%u,"
           "%s%s,\"sensors_ok\":%d,\"vbat_mv\":%u,\"rssi\":%d,"
           "\"prev_awake_ms\":%u,\"prev_retries\":%u,\"prev_acked\":%u,"
           "\"ts_ms\":%llu,\"up_ms\":%lu}",
           m.node_id, macStr, (unsigned long)m.seq, (unsigned)m.session,
           sensors, avg, nOk, (unsigned)m.vbat_mv, (int)it.rssi,
           (unsigned)m.prev_awake_ms, (unsigned)m.prev_retries, (unsigned)m.prev_acked,
           (unsigned long long)ts, (unsigned long)it.rx_ms);
  Serial.println(line);

#if AFFICHAGE_LISIBLE
  // Même mesure, en clair pour le moniteur série (lignes sans '{' : ignorées par le pont).
  Serial.printf("--- Noeud %u | message n %lu | RSSI %d dBm | retransmissions %u ---\n",
                m.node_id, (unsigned long)m.seq, (int)it.rssi, (unsigned)m.prev_retries);
  for (int i = 0; i < MAX_SENSORS; i++) {
    if (m.flags & (1 << i)) {
      Serial.printf("    Capteur %d : Temperature = %5.1f C   Humidite = %5.1f %%\n",
                    i + 1, m.temp_x10[i] / 10.0f, m.hum_x10[i] / 10.0f);
    } else {
      Serial.printf("    Capteur %d : pas de mesure\n", i + 1);
    }
  }
  if (nOk > 0) {
    Serial.printf("    Moyenne    : Temperature = %5.1f C   Humidite = %5.1f %%\n",
                  sumT / nOk, sumH / nOk);
  }
  Serial.println();
#endif
}

// =====================================================================
//  STATISTIQUES
// =====================================================================
void printStats() {
  uint32_t now = millis();
  for (int id = 1; id <= MAX_NODES; id++) {
    const NodeState &s = nodes[id];
    if (!s.seen) continue;
    uint32_t expected = s.rx + s.lost;
    float lossPct = expected ? (100.0f * s.lost / expected) : 0.0f;
    Serial.printf("{\"type\":\"stats\",\"node\":%d,\"rx\":%lu,\"dup\":%lu,\"lost\":%lu,"
                  "\"loss_pct\":%.2f,\"resets\":%lu,\"ack_fail\":%lu,\"rssi\":%d,"
                  "\"last_seen_s\":%lu}\n",
                  id, (unsigned long)s.rx, (unsigned long)s.dup, (unsigned long)s.lost,
                  lossPct, (unsigned long)s.resets, (unsigned long)s.ack_fail,
                  (int)s.last_rssi, (unsigned long)((now - s.last_rx_ms) / 1000));
  }
  Serial.printf("{\"type\":\"gw\",\"up_s\":%lu,\"unknown\":%lu,\"bad_msg\":%lu,"
                "\"bad_len\":%lu,\"queue_drop\":%lu,\"time_sync\":%s,\"heap\":%lu}\n",
                (unsigned long)(now / 1000), (unsigned long)cntUnknown,
                (unsigned long)cntBadMsg, (unsigned long)cntBadLen,
                (unsigned long)cntQueueDrop, timeSynced ? "true" : "false",
                (unsigned long)ESP.getFreeHeap());
}

// Remet les compteurs à zéro (début d'une campagne de mesures) sans oublier les pairs.
void resetStats() {
  for (int id = 0; id <= MAX_NODES; id++) {
    NodeState &s = nodes[id];
    s.seen = false;
    s.session = 0;
    s.last_seq = 0;
    s.rx = s.dup = s.lost = s.resets = s.ack_fail = 0;
    s.last_rssi = 0;
    s.last_rx_ms = 0;
  }
  cntUnknown = 0;
  cntBadMsg  = 0;
  cntBadLen    = 0;
  cntQueueDrop = 0;
}

void printInfo() {
  // Liste des nœuds déclarés (mode chiffré) : permet de vérifier la MAC d'un coup d'œil.
  char list[160] = "";
#if USE_ENCRYPTION
  size_t pos = 0;
  for (int i = 0; i < NODE_COUNT && pos < sizeof(list) - 32; i++) {
    char m[18];
    macToStr(NODES[i].mac, m);
    pos += snprintf(list + pos, sizeof(list) - pos, "%s\"%u=%s\"", i ? "," : "", NODES[i].id, m);
  }
#endif
  Serial.printf("{\"type\":\"info\",\"fw\":\"gateway-espnow\",\"version\":\"2.1\","
                "\"mac\":\"%s\",\"channel\":%d,\"encryption\":%s,\"nodes\":[%s],\"proto\":%d}\n",
                WiFi.macAddress().c_str(), WIFI_CHANNEL,
                USE_ENCRYPTION ? "true" : "false", list, PROTO_VERSION);
}

// =====================================================================
//  COMMANDES SÉRIE (envoyées par le Raspberry Pi)
// =====================================================================
void handleCommand(const char *cmd) {
  if (strncmp(cmd, "TIME ", 5) == 0) {
    uint64_t epochMs = strtoull(cmd + 5, NULL, 10);
    if (epochMs > 1600000000000ULL) {        // après 2020, en millisecondes
      epochOffsetMs = epochMs - millis();
      timeSynced    = true;
      Serial.println("{\"type\":\"ack_cmd\",\"cmd\":\"TIME\"}");
    } else {
      printError("TIME attend un epoch en millisecondes");
    }
  } else if (strcmp(cmd, "STATS") == 0) {
    printStats();
  } else if (strcmp(cmd, "RESET") == 0) {
    resetStats();
    Serial.println("{\"type\":\"ack_cmd\",\"cmd\":\"RESET\"}");
  } else if (strcmp(cmd, "INFO") == 0) {
    printInfo();
  } else {
    printError("commande inconnue");
  }
}

void pollSerial() {
  while (Serial.available() > 0) {
    char c = (char)Serial.read();
    if (c == '\n' || c == '\r') {
      if (cmdLen > 0) {
        cmdBuf[cmdLen] = '\0';
        handleCommand(cmdBuf);
        cmdLen = 0;
      }
    } else if (cmdLen < sizeof(cmdBuf) - 1) {
      cmdBuf[cmdLen++] = c;
    }
  }
}

// =====================================================================
//  SETUP / LOOP
// =====================================================================
void setup() {
  Serial.begin(SERIAL_BAUD);
  delay(500);

  memset(nodes, 0, sizeof(nodes));
  rxQueue = xQueueCreate(RX_QUEUE_LEN, sizeof(RxItem));

  // Wi-Fi en station, non connecté, canal fixe.
  WiFi.mode(WIFI_STA);
  WiFi.disconnect();
  delay(100);
  esp_wifi_set_ps(WIFI_PS_NONE);       // passerelle sur secteur : radio toujours à l'écoute
  esp_wifi_set_channel(WIFI_CHANNEL, WIFI_SECOND_CHAN_NONE);

  if (esp_now_init() != ESP_OK) {
    printError("esp_now_init a echoue, redemarrage");
    delay(2000);
    ESP.restart();
  }

#if USE_ENCRYPTION
  if (strlen(PMK_KEY) != ESP_NOW_KEY_LEN) {
    printError("PMK_KEY doit faire 16 caracteres");
  }
  esp_now_set_pmk((const uint8_t *)PMK_KEY);
  for (int i = 0; i < NODE_COUNT; i++) {
    const NodeConfig &n = NODES[i];
    if (n.id < 1 || n.id > MAX_NODES || strlen(n.lmk) != ESP_NOW_KEY_LEN) {
      printError("NODES[] : identifiant ou LMK invalide");
      continue;
    }
    if (addPeer(n.mac, true, n.lmk)) {
      memcpy(nodes[n.id].mac, n.mac, 6);
      nodes[n.id].peerAdded = true;
    } else {
      printError("ajout d'un pair chiffre impossible");
    }
  }
#endif

  esp_now_register_recv_cb(onDataRecv);

  printInfo();
  lastStatsMs = millis();
}

void loop() {
  RxItem it;
  while (xQueueReceive(rxQueue, &it, pdMS_TO_TICKS(10)) == pdTRUE) {
    handleItem(it);
  }

  pollSerial();

  if (millis() - lastStatsMs >= STATS_PERIOD_MS) {
    lastStatsMs = millis();
    printStats();
  }
}
