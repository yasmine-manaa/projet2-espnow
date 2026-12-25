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

## 1. Organisation du dépôt

```
projet2-espnow/
├── README.md                    ce fichier
├── .gitignore                   exclut secrets.h, .env, CSV bruts, fichiers de compilation
├── docs/
│   ├── S1_cahier_des_charges_architecture.pdf   compte rendu semaine 1 (cahier des charges, architecture, choix)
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

## 5. Avancement

| Semaine | Livrable | État |
|---|---|---|
| S1 | Cahier des charges, architecture, choix argumentés, dépôt Git | fait – [compte rendu](docs/S1_cahier_des_charges_architecture.pdf) |
| S2 | Premier échange nœud -> passerelle en ESP-NOW, lecture des DHT11 | à venir |
| S3 | ACK, retransmissions, séquences, deep sleep, chiffrement | à venir |
| S4 | Plateforme Raspberry Pi : pont série, MQTT, InfluxDB, Grafana | à venir |
| S5 | Variante Wi-Fi + MQTT, campagne de mesures | à venir |
| S6 | Analyse, rapport, vidéo, poster | à venir |
