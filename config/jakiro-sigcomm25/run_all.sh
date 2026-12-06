#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
cd "${ROOT_DIR}"

SIM_BIN="./build/scratch/ns3.40-rdma-simulator"
if [[ ! -x "${SIM_BIN}" ]]; then
    echo "[Jakiro] Building rdma-simulator..."
    ./ns3 build rdma-simulator
fi

CONFIGS=(
    "config/jakiro-sigcomm25/smoke-m1-baseline-off.json"
    "config/jakiro-sigcomm25/smoke-m1-vxlan.json"
    "config/jakiro-sigcomm25/smoke-m1-ecn-inherit.json"
    "config/jakiro-sigcomm25/smoke-m2-dhtb.json"
    "config/jakiro-sigcomm25/smoke-m2-stb.json"
    "config/jakiro-sigcomm25/smoke-m2-inter-jakiro.json"
    "config/jakiro-sigcomm25/smoke-m3-rcft-quota.json"
    "config/jakiro-sigcomm25/smoke-m3-noisy-with-rcft.json"
    "config/jakiro-sigcomm25/smoke-m3-noisy-without-rcft.json"
    "config/jakiro-sigcomm25/smoke-m4-unified-sg-tcp-roce.json"
    "config/jakiro-sigcomm25/smoke-m4-proactive.json"
    "config/jakiro-sigcomm25/smoke-m4-full-upcall.json"
)

for cfg in "${CONFIGS[@]}"; do
    echo "================================================================"
    echo "[Jakiro] Running ${cfg}"
    "${SIM_BIN}" "${cfg}"
done

echo "================================================================"
echo "[Jakiro] Generating summary table and plots..."
python3 scripts/plot_jakiro.py
