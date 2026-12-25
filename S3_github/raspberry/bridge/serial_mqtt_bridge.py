#!/usr/bin/env python3
"""
Projet 2 – Pont série -> MQTT (Raspberry Pi)
SUP'COM – 3e année MIT – Projets IoT 2026

- Lit les lignes JSON écrites par la passerelle ESP32 sur le port série USB.
- Les publie sur Mosquitto :
      espnow/node/<id>/data | dup | stats | new_node
      espnow/gateway/info | gw | error | ack_cmd
- Envoie l'heure à la passerelle ("TIME <epoch_ms>") à la connexion puis toutes les 10 min.
- Relaie vers la passerelle les commandes publiées sur  espnow/gateway/cmd
  (ex. : mosquitto_pub -t espnow/gateway/cmd -m RESET  au début d'une campagne).
- Variante Wi-Fi + MQTT : s'abonne à wifi/node/+/data, calcule pertes et doublons
  (même méthode que la passerelle) et publie wifi/node/<id>/stats.
- Enregistre toutes les mesures dans des CSV (un fichier par jour) pour l'analyse.

Usage :
    python3 serial_mqtt_bridge.py --port /dev/ttyUSB0 --mqtt-host localhost
"""

import argparse
import csv
import json
import logging
import os
import queue
import signal
import termios
import threading
import time
from datetime import datetime

import paho.mqtt.client as mqtt
import serial

TIME_SYNC_PERIOD_S = 600
WIFI_STATS_PERIOD_S = 30
NODE_TYPES = {"data", "dup", "stats", "new_node"}

CSV_FIELDS = [
    "recv_time", "tech", "node", "seq", "session",
    "temp1", "hum1", "temp2", "hum2", "temp3", "hum3", "temp_avg", "hum_avg", "sensors_ok",
    "vbat_mv", "rssi",
    "prev_awake_ms", "prev_retries", "prev_acked", "prev_ok", "connect_ms", "ts_ms",
]

log = logging.getLogger("bridge")


# ---------------------------------------------------------------------------
#  Suivi des pertes (pour la variante Wi-Fi ; même logique que la passerelle)
# ---------------------------------------------------------------------------
class LossTracker:
    def __init__(self):
        self.nodes = {}

    def update(self, node, session, seq):
        """Renvoie 'new', 'ok', 'dup' ou 'gap'."""
        s = self.nodes.get(node)
        if s is None or s["session"] != session:
            resets = 0 if s is None else s["resets"] + 1
            rx = 0 if s is None else s["rx"]
            lost = 0 if s is None else s["lost"]
            dup = 0 if s is None else s["dup"]
            self.nodes[node] = {"session": session, "last_seq": seq, "rx": rx + 1,
                                "lost": lost, "dup": dup, "resets": resets}
            return "new"
        if seq <= s["last_seq"]:
            s["dup"] += 1
            return "dup"
        status = "ok"
        if seq > s["last_seq"] + 1:
            s["lost"] += seq - s["last_seq"] - 1
            status = "gap"
        s["last_seq"] = seq
        s["rx"] += 1
        return status

    def stats(self):
        out = []
        for node, s in sorted(self.nodes.items()):
            expected = s["rx"] + s["lost"]
            loss = 100.0 * s["lost"] / expected if expected else 0.0
            out.append({"type": "wifi_stats", "node": node, "rx": s["rx"], "dup": s["dup"],
                        "lost": s["lost"], "loss_pct": round(loss, 2), "resets": s["resets"]})
        return out


# ---------------------------------------------------------------------------
#  Enregistrement CSV
# ---------------------------------------------------------------------------
class CsvLogger:
    def __init__(self, directory):
        self.directory = directory
        self.lock = threading.Lock()  # appelé depuis le thread MQTT et le thread principal
        if directory:
            os.makedirs(directory, exist_ok=True)

    def write(self, tech, msg):
        if not self.directory:
            return
        path = os.path.join(self.directory, f"mesures_{datetime.now():%Y-%m-%d}.csv")
        row = dict(msg)
        row["tech"] = tech
        row["recv_time"] = datetime.now().isoformat(timespec="milliseconds")
        with self.lock, open(path, "a", newline="") as f:
            w = csv.DictWriter(f, fieldnames=CSV_FIELDS, extrasaction="ignore")
            if f.tell() == 0:
                w.writeheader()
            w.writerow(row)


# ---------------------------------------------------------------------------
#  Outils
# ---------------------------------------------------------------------------
def topic_for(prefix, msg):
    """Choisit le topic MQTT d'une ligne JSON de la passerelle."""
    mtype = msg.get("type", "unknown")
    if mtype in NODE_TYPES and "node" in msg:
        return f"{prefix}/node/{msg['node']}/{mtype}"
    return f"{prefix}/gateway/{mtype}"


def parse_line(raw):
    """Décode une ligne série ; renvoie un dict ou None (texte de démarrage, bruit...)."""
    line = raw.decode("utf-8", errors="ignore").strip()
    if not line.startswith("{"):
        return None
    try:
        msg = json.loads(line)
    except json.JSONDecodeError:
        return None
    return msg if isinstance(msg, dict) else None


def make_mqtt_client(client_id):
    try:  # paho-mqtt 2.x
        return mqtt.Client(mqtt.CallbackAPIVersion.VERSION2, client_id=client_id)
    except AttributeError:  # paho-mqtt 1.x
        return mqtt.Client(client_id=client_id)


# ---------------------------------------------------------------------------
#  Pont
# ---------------------------------------------------------------------------
class Bridge:
    def __init__(self, args):
        self.args = args
        self.running = True
        self.commands = queue.Queue()
        self.wifi = LossTracker()
        self.csv = CsvLogger(args.csv_dir)
        self.ser = None

        self.client = make_mqtt_client(f"espnow-bridge-{os.getpid()}")
        if args.mqtt_user:
            self.client.username_pw_set(args.mqtt_user, args.mqtt_pass)
        self.client.on_connect = self.on_connect
        self.client.on_message = self.on_message
        self.client.reconnect_delay_set(min_delay=1, max_delay=30)

    # --- MQTT -------------------------------------------------------------
    def on_connect(self, client, userdata, *args):
        log.info("Connecte a MQTT %s:%d", self.args.mqtt_host, self.args.mqtt_port)
        client.subscribe(f"{self.args.prefix}/gateway/cmd")
        client.subscribe("wifi/node/+/data")

    def on_message(self, client, userdata, message):
        payload = message.payload.decode("utf-8", errors="ignore").strip()
        if message.topic.endswith("/gateway/cmd"):
            if payload:
                self.commands.put(payload)
            return
        if message.topic.startswith("wifi/node/"):
            try:
                msg = json.loads(payload)
                status = self.wifi.update(int(msg["node"]), int(msg["session"]), int(msg["seq"]))
            except (ValueError, KeyError, TypeError):
                log.warning("Message Wi-Fi invalide : %s", payload)
                return
            if status != "dup":
                self.csv.write("wifi", msg)

    def publish(self, topic, msg):
        self.client.publish(topic, json.dumps(msg), qos=0)

    # --- Série ------------------------------------------------------------
    def open_serial(self):
        while self.running:
            ser = None
            try:
                ser = serial.Serial(self.args.port, self.args.baud, timeout=1)
                log.info("Port serie %s ouvert", self.args.port)
                time.sleep(2)  # l'ouverture du port peut redémarrer l'ESP32
                ser.reset_input_buffer()
                return ser
            except (serial.SerialException, OSError, termios.error) as exc:
                # câble USB qui se déconnecte, port disparu... : on réessaie
                if ser is not None:
                    try:
                        ser.close()
                    except Exception:
                        pass
                log.error("Port serie indisponible (%s), nouvel essai dans 5 s", exc)
                time.sleep(5)
        return None

    def send_command(self, cmd):
        if self.ser is not None:
            self.ser.write((cmd.strip() + "\n").encode())
            log.info("Commande envoyee a la passerelle : %s", cmd.strip())

    def handle_gateway_msg(self, msg):
        self.publish(topic_for(self.args.prefix, msg), msg)
        mtype = msg.get("type")
        if mtype == "data":
            self.csv.write("espnow", msg)
            log.info("Noeud %s seq %s : T=%s/%s/%s H=%s/%s/%s RSSI=%s", msg.get("node"), msg.get("seq"),
                     msg.get("temp1"), msg.get("temp2"), msg.get("temp3"),
                     msg.get("hum1"), msg.get("hum2"), msg.get("hum3"), msg.get("rssi"))
        elif mtype in ("error", "new_node", "info"):
            log.info("Passerelle : %s", msg)

    # --- Boucle principale -------------------------------------------------
    def run(self):
        self.client.connect_async(self.args.mqtt_host, self.args.mqtt_port, keepalive=60)
        self.client.loop_start()

        last_time_sync = 0.0
        last_wifi_stats = time.time()

        while self.running:
            if self.ser is None:
                self.ser = self.open_serial()
                last_time_sync = 0.0
                if self.ser is None:
                    break
            try:
                now = time.time()
                if now - last_time_sync > TIME_SYNC_PERIOD_S:
                    self.send_command(f"TIME {int(now * 1000)}")
                    last_time_sync = now

                while not self.commands.empty():
                    self.send_command(self.commands.get_nowait())

                raw = self.ser.readline()
                if raw:
                    msg = parse_line(raw)
                    if msg is not None:
                        self.handle_gateway_msg(msg)
                    elif self.args.verbose:
                        log.debug("Ligne ignoree : %r", raw)

                if now - last_wifi_stats > WIFI_STATS_PERIOD_S:
                    last_wifi_stats = now
                    for st in self.wifi.stats():
                        self.publish(f"wifi/node/{st['node']}/stats", st)

            except (serial.SerialException, OSError, termios.error) as exc:
                log.error("Connexion serie perdue : %s", exc)
                try:
                    self.ser.close()
                except Exception:
                    pass
                self.ser = None
                time.sleep(2)

        self.client.loop_stop()
        self.client.disconnect()
        if self.ser is not None:
            self.ser.close()

    def stop(self, *_):
        self.running = False


def main():
    p = argparse.ArgumentParser(description="Pont serie (passerelle ESP-NOW) -> MQTT")
    p.add_argument("--port", default="/dev/ttyUSB0", help="port serie de la passerelle")
    p.add_argument("--baud", type=int, default=115200)
    p.add_argument("--mqtt-host", default="localhost")
    p.add_argument("--mqtt-port", type=int, default=1883)
    p.add_argument("--mqtt-user", default=None)
    p.add_argument("--mqtt-pass", default=None)
    p.add_argument("--prefix", default="espnow", help="prefixe des topics ESP-NOW")
    p.add_argument("--csv-dir", default=os.path.expanduser("~/projet2_mesures"),
                   help="dossier des CSV ('' pour desactiver)")
    p.add_argument("-v", "--verbose", action="store_true")
    args = p.parse_args()

    logging.basicConfig(level=logging.DEBUG if args.verbose else logging.INFO,
                        format="%(asctime)s %(levelname)s %(message)s")

    bridge = Bridge(args)
    signal.signal(signal.SIGINT, bridge.stop)
    signal.signal(signal.SIGTERM, bridge.stop)
    bridge.run()


if __name__ == "__main__":
    main()
