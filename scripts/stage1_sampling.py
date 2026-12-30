"""Stage 1 only: check sensitivity to sampling near the 8 us propagation RTT."""
import argparse
import csv
import json
import statistics
import subprocess
from concurrent.futures import ThreadPoolExecutor
from stage1_eval import BIN, OUT_DIR, ROOT, build_all_cases

FINE = OUT_DIR / "fine-10us"


def run(case):
    name, _, cfg = case
    cfg["jakiroConfig"]["sampleInterval"] = "10us"
    cfg_path = FINE / f"{name}.cfg.json"
    result = FINE / f"{name}.json"
    cfg["outputFile"]["resultFile"] = str(result.relative_to(ROOT))
    cfg_path.write_text(json.dumps(cfg, indent=2) + "\n")
    subprocess.run([str(BIN), str(cfg_path)], cwd=ROOT, capture_output=True, check=True)
    doc = json.loads(result.read_text())
    if doc["config"] != cfg:
        raise ValueError("stale output " + name)
    rx = next(v for v in doc["jakiroStatistics"]["vnics"] if v["name"] == "VM3")
    samples = [s for s in rx["throughputSeries"] if 101000000 < s["timeNs"] <= 105900000]
    if ([s["timeNs"] for s in samples] != list(range(101010000, 105900001, 10000))
            or any(s["windowNs"] != 10000 for s in samples)):
        raise ValueError("bad windows " + name)
    main_doc = json.loads((OUT_DIR / f"{name}.json").read_text())
    old = main_doc["config"]
    old["outputFile"] = cfg["outputFile"]
    old["jakiroConfig"]["sampleInterval"] = "10us"
    main_rx = next(v for v in main_doc["jakiroStatistics"]["vnics"] if v["name"] == "VM3")
    ref = [s for s in main_rx["throughputSeries"] if 101000000 < s["timeNs"] <= 105900000]
    if old != cfg or len(ref) != 98:
        raise ValueError("not paired " + name)
    if main_doc["uetStatistics"]["summary"] != doc["uetStatistics"]["summary"]:
        raise ValueError("sampling modified transport counters " + name)
    for i, large in enumerate(ref):
        for k in ("uetDeliveredBytes", "uetTrimWireBytes", "uetDupBytes"):
            if sum(t[k] for t in samples[5*i:5*i+5]) != large[k]:
                raise ValueError(f"sampling discrepancy {name} {i} {k}")
    rows = [dict(case=name, time_us=(s["timeNs"]-100000000)//1000,
                 uet_wire_gbps=s["roceRxBps"]/1e9, tcp_gbps=s["tcpRxBps"]/1e9,
                 uet_goodput_gbps=s["uetDeliveredBytes"]*8/10000,
                 trim_wire_gbps=s["uetTrimWireBytes"]*8/10000) for s in samples]
    summary = dict(case=name, window_us=10, windows=len(samples))
    for metric in ("uet_wire_gbps", "uet_goodput_gbps"):
        values = [r[metric] for r in rows]
        mean = statistics.mean(values)
        summary[metric] = round(mean, 4)
        summary[metric + "_cv"] = round(statistics.pstdev(values)/mean, 4) if mean else None
    print("PASS", name, summary["uet_wire_gbps_cv"], flush=True)
    return summary, rows


def write_csv(name, rows):
    with (FINE / name).open("w", newline="") as f:
        writer = csv.DictWriter(f, fieldnames=list(rows[0]))
        writer.writeheader()
        writer.writerows(rows)


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--jobs", type=int, default=4)
    args = parser.parse_args()
    FINE.mkdir(exist_ok=True, parents=True)
    cases = [c for c in build_all_cases() if c[0].startswith(("diag_grpB_", "control_noce_"))
             and "_rccc_" in c[0]]
    with ThreadPoolExecutor(max_workers=args.jobs) as pool:
        results = list(pool.map(run, cases))
    write_csv("summary.csv", [s for s, _ in results])
    write_csv("timeseries.csv", [r for _, series in results for r in series])
