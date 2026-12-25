# Projet 2 – Réseau de capteurs ESP-NOW avec passerelle

**SUP'COM – 3e année MIT – Projets IoT 2026-2027 – Matière : Plateforme IoT**
Enseignant : M. Mohamed Ould-Elhassen Aoueileyine
Binôme : **Ikram Ben Mohamed** et **Yasmine Manaa**
Thème : basse consommation

Des nœuds ESP32 équipés de capteurs DHT11 envoient leurs mesures en **ESP-NOW chiffré** à une
**passerelle ESP32** reliée en série USB à un **Raspberry Pi**, qui publie en **MQTT**, stocke dans
**InfluxDB** et affiche dans **Grafana**.

**Défi ingénieur :** comparaison chiffrée ESP-NOW vs Wi-Fi + MQTT (temps éveillé par mesure,
énergie par message, portée, taux de perte), avec accusés de réception, retransmissions et
chiffrement ESP-NOW.

![Architecture du système](docs/figures/architecture.png)

## Sommaire

1. [Organisation du dépôt](#1-organisation-du-dépôt)
2. [Répartition des tâches dans le binôme](#2-répartition-des-tâches-dans-le-binôme)
3. [Conventions Git](#3-conventions-git)
4. [Matériel et câblage](#4-matériel-et-câblage)
5. [Installation des firmwares (Arduino IDE)](#5-installation-des-firmwares-arduino-ide)
6. [Plateforme Raspberry Pi](#6-plateforme-raspberry-pi)
7. [Campagne de mesures](#7-campagne-de-mesures)
8. [Format des messages](#8-format-des-messages)

## 1. Organisation du dépôt

```
projet2-espnow/
├── README.md                    ce fichier
├── .gitignore                   exclut secrets.h, .env, CSV bruts, fichiers de compilation
├── docs/
│   ├── S1_cahier_des_charges_architecture.pdf   compte rendu semaine 1
│   └── figures/                 schéma de blocs, courbes
├── firmware/
│   ├── gateway_espnow/          passerelle : réception, ACK, pertes, doublons, JSON sur USB
│   ├── node_espnow/             nœud : 3 × DHT11, ESP-NOW + ACK + retransmissions, deep sleep
│   └── node_wifi_mqtt/          variante de référence Wi-Fi + MQTT (même cycle de mesure)
├── raspberry/
│   ├── bridge/                  pont série -> MQTT (Python) + service systemd
│   ├── stack/                   docker-compose : Mosquitto, InfluxDB 2, Telegraf, Grafana
│   └── analyse/                 tableau comparatif et courbe perte / distance
└── mesures/                     résultats de mesure (portee.csv…)
```

**Secrets :** les clés ESP-NOW, le mot de passe Wi-Fi et les mots de passe InfluxDB/Grafana ne
sont **jamais** versionnés. Chaque dossier fournit un modèle à copier :

| Modèle versionné | Fichier local (ignoré par Git) |
|---|---|
| `firmware/*/secrets.example.h` | `firmware/*/secrets.h` |
| `raspberry/stack/.env.example` | `raspberry/stack/.env` |

## 2. Répartition des tâches dans le binôme

| Lot | Tâches | Responsable | Appui |
|---|---|---|---|
| L1 – Cahier des charges | besoins, exigences, critères de validation, planning | Ikram | Yasmine |
| L2 – Architecture | schéma de blocs, choix des technologies et du matériel | Yasmine | Ikram |
| L3 – Firmware nœud | lecture DHT11, ESP-NOW, ACK, retransmissions, deep sleep, chiffrement | Ikram | Yasmine |
| L4 – Firmware passerelle | réception, ACK, détection pertes/doublons, sortie JSON | Ikram | Yasmine |
| L5 – Variante Wi-Fi + MQTT | firmware de référence pour la comparaison | Yasmine | Ikram |
| L6 – Plateforme Raspberry Pi | pont série -> MQTT, Docker (Mosquitto, InfluxDB, Telegraf, Grafana) | Yasmine | Ikram |
| L7 – Mesures | temps d'éveil, énergie, taux de perte, portée intérieur/extérieur | les deux | – |
| L8 – Livrables | rapport, vidéo 3 min, poster, tenue du dépôt Git | les deux | – |

Chaque membre fait ses commits sous son propre compte GitHub pour que la contribution de
chacune soit visible dans l'historique.

## 3. Conventions Git

- Branche `main` : version qui fonctionne toujours.
- Une branche par lot : `firmware-noeud`, `plateforme-rpi`, `mesures`… fusionnée dans `main` quand elle est testée.
- Messages de commit courts et au présent, préfixés par la partie touchée :
  `noeud: ajoute les retransmissions`, `rpi: ajoute le service systemd`, `docs: cahier des charges S1`.
- Une étiquette par livrable hebdomadaire : `S1`, `S2`…

## 4. Matériel et câblage

| Élément | Modèle | Rôle |
|---|---|---|
| Nœud | ESP32 Dev Module (CP2102) | mesure, ESP-NOW, deep sleep |
| Capteurs | 3 × module DHT11 | température, humidité |
| Passerelle | ESP32 Dev Module (CP2102) | réception, ACK, JSON sur USB |
| Plateforme | Raspberry Pi 4 Model B, Raspberry Pi OS Lite 64 bits | pont, Docker |

| DHT11 | DATA | VCC | GND |
|---|---|---|---|
| n° 1 | GPIO 4 | 3V3 | GND |
| n° 2 | GPIO 5 | 3V3 | GND |
| n° 3 | GPIO 18 | 3V3 | GND |

Les broches se changent dans `const uint8_t DHT_PINS[] = {4, 5, 18};` (1 à 3 capteurs).

## 5. Installation des firmwares (Arduino IDE)

1. Arduino IDE : https://www.arduino.cc/en/software
2. Gestionnaire de cartes : **esp32 by Espressif** (2.x ou 3.x). Carte : **ESP32 Dev Module**.
3. Bibliothèques : **DHT sensor library** (Adafruit), **Adafruit Unified Sensor**,
   **PubSubClient** (variante Wi-Fi seulement).
4. Dans chaque dossier de firmware, copier `secrets.example.h` en `secrets.h` et y mettre les valeurs
   (clés de 16 caractères identiques entre passerelle et nœud ; SSID, mot de passe et IP pour la variante Wi-Fi).

**Mise en route**

1. Flasher `gateway_espnow`. Moniteur série 115200 : la ligne `{"type":"info",...}` donne la MAC de la passerelle,
   à recopier dans `GATEWAY_MAC` du nœud.
2. Flasher `node_espnow`. Le moniteur du nœud affiche `ACK recu (0 retransmission(s))`,
   la passerelle affiche `{"type":"data",...}`.
3. Mode chiffré : `USE_ENCRYPTION 1` des **deux** côtés ; la MAC du nœud doit figurer dans `NODES[]` de la passerelle.

| Symptôme | Cause probable |
|---|---|
| `ACK ABSENT` au nœud, rien à la passerelle | `GATEWAY_MAC` fausse, canal différent, ou chiffrement activé d'un seul côté |
| `ACK ABSENT` en mode chiffré seulement | MAC du nœud absente de `NODES[]` ou LMK différente |
| `DHT11 nX (GPIO Y) : lecture impossible` | câblage de ce capteur, ou broche différente de `DHT_PINS` |

## 6. Plateforme Raspberry Pi

```bash
# Docker (une seule fois)
curl -fsSL https://get.docker.com | sh && sudo usermod -aG docker $USER   # puis se reconnecter

# Pile Mosquitto / InfluxDB / Telegraf / Grafana
cd projet2-espnow/raspberry/stack
cp .env.example .env && nano .env     # changer mots de passe et jeton
docker compose up -d

# Pont série -> MQTT
cd ../bridge
python3 -m venv venv && venv/bin/pip install -r requirements.txt
sudo usermod -aG dialout $USER
venv/bin/python serial_mqtt_bridge.py --port /dev/ttyUSB0
```

Démarrage automatique : `bridge/espnow-bridge.service`.
Grafana : `http://<ip-du-raspberry>:3000`, dossier **Projet 2**.
Vérifier les messages : `docker exec -it mosquitto mosquitto_sub -t '#' -v`.
Commandes vers la passerelle : `docker exec mosquitto mosquitto_pub -t espnow/gateway/cmd -m RESET` (aussi `STATS`, `INFO`).

## 7. Campagne de mesures

**ESP-NOW vs Wi-Fi + MQTT**

1. `DEBUG 0` dans les deux firmwares de nœud.
2. Faire tourner chaque variante, `RESET` au début.
3. `python3 raspberry/analyse/analyse.py comparaison ~/projet2_mesures/mesures_*.csv --courant-actif-ma 120`

**Taux de perte en fonction de la distance**

1. Nœud avec `RANGE_TEST 1` (une trame toutes les 200 ms, sans retransmission).
2. À chaque distance : `RESET`, relever le taux de perte, le noter dans `mesures/portee.csv`.
3. `python3 raspberry/analyse/analyse.py portee mesures/portee.csv`

## 8. Format des messages

Trame ESP-NOW `DataMsg` (28 octets, protocole v2) : type, version, node_id, flags (bit i = capteur i valide),
session, seq, temp ×10 [3], hum ×10 [3], vbat_mv, prev_awake_ms, prev_retries, prev_acked.
ACK `AckMsg` (8 octets) : type, version, node_id, seq.

```json
{"type":"data","node":1,"seq":12,"session":4321,"temp1":23.4,"hum1":45.0,"temp2":23.1,"hum2":46.0,"temp3":22.7,"hum3":44.0,"sensors_ok":3,"rssi":-55,"prev_awake_ms":350,"prev_retries":0,"prev_acked":1,"ts_ms":1765100000000}
{"type":"stats","node":1,"rx":120,"dup":2,"lost":1,"loss_pct":0.83,"resets":0,"ack_fail":0,"rssi":-55,"last_seen_s":12}
```
