#!/usr/bin/env python3
"""
ByteDance Jakiro (SIGCOMM '25) - Reproduction Summary & Plotting Script
Generates paper-aligned figures and tabular counter summaries from
`output/jakiro-sigcomm25/*.json`:
  1. Fig. 4(c): Intra-Jakiro Weighted Fairness (DHTB vs STB)
  2. Fig. 4(d): Inter-Jakiro Multi-Tenant Dynamic Bandwidth Allocation
  3. Fig. 5 & Fig. 14(c): RCFT Quota Control & RNIC QPC Cache Isolation
  4. Fig. 8(b): Dynamic Security Group Update (Proactive Update vs Full Up-call)
"""

import json
import os
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
OUT_DIR = os.path.join(ROOT, "output", "jakiro-sigcomm25")
PLOT_DIR = os.path.join(OUT_DIR, "plots")


def load_json(filename):
    path = os.path.join(OUT_DIR, filename)
    if not os.path.exists(path):
        return None
    with open(path, "r", encoding="utf-8") as f:
        return json.load(f)


def find_vnic(data, name):
    for v in data.get("jakiroStatistics", {}).get("vnics", []):
        if v.get("name") == name:
            return v
    return None


def extract_series(vnic, t0_ns=100_000_000):
    ts = vnic.get("throughputSeries", [])
    xs, roce_rx, tcp_rx, roce_tx, tcp_tx = [], [], [], [], []
    for s in ts:
        if s["timeNs"] >= t0_ns:
            xs.append((s["timeNs"] - t0_ns) / 1e6)
            roce_rx.append(s["roceRxBps"] / 1e9)
            tcp_rx.append(s["tcpRxBps"] / 1e9)
            roce_tx.append(s["roceTxBps"] / 1e9)
            tcp_tx.append(s["tcpTxBps"] / 1e9)
    return xs, roce_rx, tcp_rx, roce_tx, tcp_tx


def print_summary_table():
    files = [
        "smoke-m1-baseline-off.json",
        "smoke-m1-vxlan.json",
        "smoke-m1-ecn-inherit.json",
        "smoke-m2-dhtb.json",
        "smoke-m2-stb.json",
        "smoke-m2-inter-jakiro.json",
        "smoke-m3-rcft-quota.json",
        "smoke-m3-noisy-with-rcft.json",
        "smoke-m3-noisy-without-rcft.json",
        "smoke-m4-unified-sg-tcp-roce.json",
        "smoke-m4-proactive.json",
        "smoke-m4-full-upcall.json",
    ]
    print("=" * 116)
    print(
        "%-34s | %9s | %9s | %8s | %9s | %9s | %8s | %8s"
        % ("Scenario", "RoCE RX", "TCP RX", "QoS Drop", "RCFT Hit", "QuotaDrop", "SG Drop", "Upcalls")
    )
    print("-" * 116)
    for fn in files:
        d = load_json(fn)
        if not d:
            continue
        js = d.get("jakiroStatistics", {}).get("summary")
        if not js:
            tp = d.get("overallStatistics", {}).get("totalThroughputBitps", 0.0) / 1e9
            print("%-34s | %8.2fG | %9s | %8s | %9s | %9s | %8s | %8s" % (fn, tp, "-", "-", "-", "-", "-", "-"))
            continue
        print(
            "%-34s | %9d | %9d | %8d | %9d | %9d | %8d | %8d"
            % (
                fn,
                js.get("roceRxPkts", 0),
                js.get("tcpRxPkts", 0),
                js.get("qosDropPkts", 0),
                js.get("rcftHits", 0),
                js.get("rcftQuotaDrops", 0),
                js.get("sgDropPkts", 0),
                js.get("upcallPkts", 0),
            )
        )
    print("=" * 116)


def generate_plots():
    try:
        import matplotlib

        matplotlib.use("Agg")
        import matplotlib.pyplot as plt
    except ImportError:
        print("[plot_jakiro] matplotlib not installed; skipping PNG generation.")
        return

    os.makedirs(PLOT_DIR, exist_ok=True)

    # 1. Fig. 4(c): DHTB vs STB
    dhtb = load_json("smoke-m2-dhtb.json")
    stb = load_json("smoke-m2-stb.json")
    if dhtb and stb:
        v_dhtb = find_vnic(dhtb, "VM3")
        v_stb = find_vnic(stb, "VM3")
        if v_dhtb and v_stb:
            fig, axes = plt.subplots(1, 2, figsize=(11, 4.2), sharey=True)
            t1, r1, c1, _, _ = extract_series(v_dhtb)
            t2, r2, c2, _, _ = extract_series(v_stb)
            axes[0].plot(t1, r1, label="RoCEv2 RX (w=0.6)", linewidth=2.0)
            axes[0].plot(t1, c1, label="TCP RX (w=0.4)", linewidth=2.0, linestyle="--")
            axes[0].set_title("Jakiro DHTB (Fig. 4c)")
            axes[0].set_xlabel("Time since 0.100s (ms)")
            axes[0].set_ylabel("Throughput (Gbps)")
            axes[0].grid(True, alpha=0.3)
            axes[0].legend()

            axes[1].plot(t2, r2, label="RoCEv2 RX", linewidth=2.0)
            axes[1].plot(t2, c2, label="TCP RX", linewidth=2.0, linestyle="--")
            axes[1].set_title("Single Token Bucket STB Baseline (Fig. 4c)")
            axes[1].set_xlabel("Time since 0.100s (ms)")
            axes[1].grid(True, alpha=0.3)
            axes[1].legend()

            fig.tight_layout()
            fig.savefig(os.path.join(PLOT_DIR, "fig4c_intra_jakiro_dhtb_vs_stb.png"), dpi=160)
            plt.close(fig)

    # 2. Fig. 4(d): Inter-Jakiro Dynamic Allocation
    inter = load_json("smoke-m2-inter-jakiro.json")
    if inter:
        fig, ax = plt.subplots(figsize=(7.5, 4.2))
        for vm_name in ["VM3-1", "VM3-2", "VM3-3"]:
            v = find_vnic(inter, vm_name)
            if v:
                t, r_rx, c_rx, _, _ = extract_series(v)
                tot_rx = [a + b for a, b in zip(r_rx, c_rx)]
                ax.plot(t, tot_rx, label=vm_name, linewidth=2.0)
        ax.set_title("Inter-Jakiro Dynamic QoS Allocation (Fig. 4d)")
        ax.set_xlabel("Time since 0.100s (ms)")
        ax.set_ylabel("VM Aggregate RX Throughput (Gbps)")
        ax.grid(True, alpha=0.3)
        ax.legend()
        fig.tight_layout()
        fig.savefig(os.path.join(PLOT_DIR, "fig4d_inter_jakiro_qos.png"), dpi=160)
        plt.close(fig)

    # 3. Fig. 14(c): Noisy Neighbor QPC Cache Isolation (With vs Without RCFT)
    m3_on = load_json("smoke-m3-noisy-with-rcft.json")
    m3_off = load_json("smoke-m3-noisy-without-rcft.json")
    if m3_on and m3_off:
        v_on = find_vnic(m3_on, "VM1-2-Innocent")
        v_off = find_vnic(m3_off, "VM1-2-Innocent")
        if v_on and v_off:
            fig, ax = plt.subplots(figsize=(7.0, 4.2))
            t_on, _, _, tx_on, _ = extract_series(v_on)
            t_off, _, _, tx_off, _ = extract_series(v_off)
            ax.plot(t_on, tx_on, label="Innocent VM (With RCFT)", linewidth=2.2)
            ax.plot(t_off, tx_off, label="Innocent VM (Without RCFT)", linewidth=2.2, linestyle="--")
            ax.set_title("Multi-Tenant RNIC QPC Cache Isolation (Fig. 14c)")
            ax.set_xlabel("Time since 0.100s (ms)")
            ax.set_ylabel("Innocent VM RoCEv2 Throughput (Gbps)")
            ax.grid(True, alpha=0.3)
            ax.legend()
            fig.tight_layout()
            fig.savefig(os.path.join(PLOT_DIR, "fig14c_rcft_qpc_isolation.png"), dpi=160)
            plt.close(fig)

    # 4. Fig. 8(b): Security Rule Update (Proactive Update vs Full Up-call)
    m4_pro = load_json("smoke-m4-proactive.json")
    m4_upc = load_json("smoke-m4-full-upcall.json")
    if m4_pro and m4_upc:
        vp1 = find_vnic(m4_pro, "VM1")
        vu1 = find_vnic(m4_upc, "VM1")
        if vp1 and vu1:
            fig, ax = plt.subplots(figsize=(7.5, 4.2))
            tp, _, _, tx_p, _ = extract_series(vp1)
            tu, _, _, tx_u, _ = extract_series(vu1)
            ax.plot(tp, tx_p, label="Sequential Tables + Proactive Update", linewidth=2.2)
            ax.plot(tu, tx_u, label="Single Megaflow + Full Up-call", linewidth=2.2, linestyle="--")
            ax.axvline(x=12.0, color="red", linestyle=":", label="SG Rule Update (Block VM1<->VM2-1)")
            ax.set_title("Dynamic Security Rule Synchronization Overhead (Fig. 8b)")
            ax.set_xlabel("Time since 0.100s (ms)")
            ax.set_ylabel("VM1 Total RoCEv2 TX Throughput (Gbps)")
            ax.grid(True, alpha=0.3)
            ax.legend()
            fig.tight_layout()
            fig.savefig(os.path.join(PLOT_DIR, "fig8b_sg_proactive_vs_upcall.png"), dpi=160)
            plt.close(fig)

    print(f"[plot_jakiro] Saved plots to {PLOT_DIR}")


if __name__ == "__main__":
    print_summary_table()
    generate_plots()
