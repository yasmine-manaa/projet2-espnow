#!/usr/bin/env python3
"""
Projet 2 – Analyse des mesures (livrables 3 et 4)
SUP'COM – 3e année MIT – Projets IoT 2026

1) Tableau comparatif ESP-NOW vs Wi-Fi + MQTT, à partir des CSV du pont :
       python3 analyse.py comparaison ~/projet2_mesures/mesures_*.csv \
               --courant-actif-ma 120 --tension-v 3.3

   - temps éveillé moyen par cycle (champ prev_awake_ms)
   - taux de perte (trous dans les numéros de séquence)
   - RSSI moyen
   - énergie par message ≈ courant actif x tension x temps éveillé
     (mesurer le courant actif avec un INA219 / multimètre, puis le donner ici)

2) Courbe « taux de perte en fonction de la distance » :
       python3 analyse.py portee portee.csv

   portee.csv est rempli à la main pendant la campagne (une ligne par point),
   avec le loss_pct lu dans les statistiques de la passerelle en mode RANGE_TEST :
       distance_m,environnement,loss_pct
       5,interieur,0.0
       10,interieur,0.4
       5,exterieur,0.0
"""

import argparse
import csv
import statistics
import sys
from collections import defaultdict


def to_float(v):
    try:
        return float(v)
    except (TypeError, ValueError):
        return None


def load_rows(paths):
    rows = []
    for p in paths:
        with open(p, newline="") as f:
            rows.extend(csv.DictReader(f))
    return rows


def loss_for(rows):
    """Pertes par (nœud, session) à partir des trous de séquence."""
    seqs = defaultdict(set)
    for r in rows:
        node, session, seq = r.get("node"), r.get("session"), to_float(r.get("seq"))
        if node and session and seq is not None:
            seqs[(node, session)].add(int(seq))
    received = expected = 0
    for s in seqs.values():
        received += len(s)
        expected += max(s) - min(s) + 1
    return received, expected


def comparaison(args):
    rows = load_rows(args.csv)
    if not rows:
        sys.exit("Aucune ligne dans les CSV.")
    print(f"{'Technologie':<16}{'Mesures':>9}{'Éveil moyen (ms)':>18}{'Écart-type':>12}"
          f"{'Perte (%)':>11}{'RSSI (dBm)':>12}{'Énergie/msg (mJ)':>18}")
    print("-" * 96)
    for tech, label in (("espnow", "ESP-NOW"), ("wifi", "Wi-Fi + MQTT")):
        sub = [r for r in rows if r.get("tech") == tech]
        if not sub:
            print(f"{label:<16}{'(aucune donnée)':>9}")
            continue
        # prev_awake_ms = durée du cycle précédent ; 0 au premier réveil -> ignoré
        awake = [v for v in (to_float(r.get("prev_awake_ms")) for r in sub) if v]
        rssi = [v for v in (to_float(r.get("rssi")) for r in sub) if v]
        rec, exp = loss_for(sub)
        loss = 100.0 * (exp - rec) / exp if exp else 0.0
        m = statistics.mean(awake) if awake else float("nan")
        sd = statistics.stdev(awake) if len(awake) > 1 else 0.0
        energy = args.courant_actif_ma * args.tension_v * m / 1000.0   # mA*V*ms/1000 = mJ
        r_m = statistics.mean(rssi) if rssi else float("nan")
        print(f"{label:<16}{len(sub):>9}{m:>18.1f}{sd:>12.1f}{loss:>11.2f}{r_m:>12.1f}{energy:>18.2f}")
    print("\nÉnergie/msg = courant actif moyen x tension x temps éveillé (approximation ;"
          " affiner avec le profil de courant mesuré).")


def portee(args):
    import matplotlib
    matplotlib.use("Agg")
    import matplotlib.pyplot as plt

    series = defaultdict(list)
    with open(args.csv[0], newline="") as f:
        for r in csv.DictReader(f):
            d, l = to_float(r.get("distance_m")), to_float(r.get("loss_pct"))
            if d is not None and l is not None:
                series[r.get("environnement", "")].append((d, l))
    if not series:
        sys.exit("Aucun point valide (colonnes attendues : distance_m, environnement, loss_pct).")

    plt.figure(figsize=(7, 4.5))
    for env, pts in sorted(series.items()):
        pts.sort()
        plt.plot([p[0] for p in pts], [p[1] for p in pts], marker="o", label=env or "mesures")
    plt.xlabel("Distance nœud – passerelle (m)")
    plt.ylabel("Taux de perte (%)")
    plt.title("ESP-NOW : taux de perte en fonction de la distance")
    plt.grid(True, alpha=0.3)
    plt.legend()
    plt.tight_layout()
    plt.savefig(args.out, dpi=200)
    print(f"Courbe enregistrée : {args.out}")


def main():
    p = argparse.ArgumentParser(description="Analyse des mesures du projet 2")
    sp = p.add_subparsers(dest="cmd", required=True)

    c = sp.add_parser("comparaison", help="tableau ESP-NOW vs Wi-Fi + MQTT")
    c.add_argument("csv", nargs="+")
    c.add_argument("--courant-actif-ma", type=float, default=120.0)
    c.add_argument("--tension-v", type=float, default=3.3)
    c.set_defaults(func=comparaison)

    r = sp.add_parser("portee", help="courbe perte / distance")
    r.add_argument("csv", nargs=1)
    r.add_argument("--out", default="courbe_portee.png")
    r.set_defaults(func=portee)

    args = p.parse_args()
    args.func(args)


if __name__ == "__main__":
    main()
