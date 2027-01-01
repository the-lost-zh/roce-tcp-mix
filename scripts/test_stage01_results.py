"""Audit Stage 0/1 experiment artifacts independently of the simulator and plotting code."""
import argparse
import csv
import json
from copy import deepcopy
from pathlib import Path

from stage0_eval import stage0_800g_specs, build_config
from stage1_eval import ROOT, build_all_cases


def check(condition, name):
    if not condition:
        raise ValueError(name)


def read(path):
    return json.loads(path.read_text())


def rows(path):
    with path.open(newline="") as f:
        return list(csv.DictReader(f))


def verify_stage0(root, reference):
    runs = rows(root / "summary.csv")
    specs = stage0_800g_specs()
    check([r["scenario"] for r in runs] == [s["name"] for s in specs], "Stage 0 case coverage")
    for row, spec in zip(runs, specs):
        name = spec["name"]
        doc = read(root / "raw" / (name + ".json"))
        cfg = read(ROOT / "config/stage0-corccc" / (name + ".json"))
        check(cfg == build_config(**spec), name + " reference")
        cfg["outputFile"] = doc["config"]["outputFile"]
        check(cfg == doc["config"], name + " raw configuration")
        ov = doc["overallStatistics"]
        expected = cfg["topologyConfig"]["flowControlConfig"][1]["sharedPoolBytes"]
        check(ov["switchSharedPoolsBytes"] == [expected] == [int(row["shared_pool_bytes"])], name)
        if spec["workload"] == "incast":
            check(ov["completedFlowCount"] == ov["flowCount"] == 32, name)
            check(ov["offeredPayloadBytes"] == ov["acknowledgedPayloadBytes"] ==
                  ov["firstSentPayloadBytes"] == 32 * 2 * 1024**2, name)
        if int(row["completed_flows"]) == 0:
            check(row["all_avg_fct_us"] == "", name + " FCT")
    for row in rows(root / "fct_buckets.csv"):
        if not int(row["completed_count"]):
            check(not any(row[k] for k in row if k.endswith("_fct_us")), row)
    print(f"PASS Stage 0: {len(runs)} raw configs, shared pool sizes, completed-flow FCTs and incast")
    if reference:
        for tag in ("dhtb", "stb", "inter-jakiro"):
            file = f"smoke-m2-{tag}.json"
            current = read(root / "regression-100g" / file)["jakiroStatistics"]
            previous = read(reference / "regression-100g" / file)["jakiroStatistics"]
            for src in (current, previous):
                for v in src["vnics"]:
                    for s in v["throughputSeries"]:
                        for key in ("uetDeliveredBytes", "uetTrimWireBytes", "uetDupBytes"):
                            check(s.pop(key, 0) == 0, file + " nonzero UET data")
            check(previous == current, file + " changed legacy Jakiro data")
            print("PASS legacy Jakiro statistics", tag)


def verify_stage1(root):
    defs = build_all_cases()
    runs = rows(root / "stage1_summary.csv")
    check([r["case"] for r in runs] == [d[0] for d in defs], "Stage 1 case coverage")
    configs = {name: cfg for name, _, cfg in defs}
    for row, (name, group, cfg) in zip(runs, defs):
        doc = read(root / (name + ".json"))
        check(doc["config"] == cfg == read(ROOT / "config/stage1-corccc" / (name + ".json")), name)
        stats = doc["uetStatistics"]["summary"]
        vnic = next(v for v in doc["jakiroStatistics"]["vnics"]
                    if v["vip"] == cfg["applicationConfig"][0]["applicationConfig"]["DestVip"])
        ts = vnic["throughputSeries"]
        check(sum(t["uetDeliveredBytes"] for t in ts) == stats["rxDeliveredBytes"], name)
        # VXLAN/IPv4 + Ethernet + UDP/UET, incl. every 136-byte trimmed header.
        check(vnic["roceRxBytes"] == stats["rxDeliveredBytes"] +
              sum(t["uetDupBytes"] + t["uetTrimWireBytes"] for t in ts) +
              136 * stats["rxDataPkts"], name + " wire bytes")
        if group == "smoke":
            sizes = sum(f["totalSizeBytes"] for f in doc["flowStatistics"] if f["protocolGroup"] == "UET")
            check(int(row["uet_acked_bytes"]) == stats["rxDeliveredBytes"] == sizes, name)
            check(stats["rxTrimmedPkts"] == stats["switchTrimPkts"] == stats["retxPkts"] ==
                  stats["nackRxPkts"] and not stats["rtoLossCount"], name)
        else:
            selected = [t for t in ts if 101000000 < t["timeNs"] <= 105900000]
            check(len(selected) == int(row["window_count"]) == 98, name)
            for key, col in (("uetDeliveredBytes", "uet_goodput_gbps"),
                             ("uetTrimWireBytes", "trim_wire_gbps"), ("uetDupBytes", "dup_payload_gbps")):
                check(round(8 * sum(t[key] for t in selected) / 4900000, 4) == float(row[col]), name + col)
            check(row["byte_conserved"] == "N/A" and row["inflight_consistent"] == "True", name)
        if name.startswith("control_noce_"):
            matched = deepcopy(configs[name.replace("control_noce_", "diag_grpB_")])
            matched["outputFile"] = cfg["outputFile"]
            matched["jakiroConfig"]["markUetEcn"] = False
            check(matched == cfg and not int(row["lb_invalid_switch"]), name)
        if name.startswith("diag_thresh512k_"):
            matched = deepcopy(configs[name.replace("diag_thresh512k_", "diag_")])
            matched["outputFile"] = cfg["outputFile"]
            matched["uetSwitchConfig"]["trimThreshBytes"] = 524288
            check(matched == cfg, name + " fixed-threshold paired control")
        if name == "control_stockns3_m2_rccc_bbr":
            matched = deepcopy(configs["diag_grpB_m2_rccc_bbr"])
            matched["outputFile"] = cfg["outputFile"]
            matched["defaultConfig"]["TcpRateLinux"] = {
                "FixAckElapsedOrder": False,
                "ResetInvalidDeliveryRate": False,
            }
            check(matched == cfg, name + " stock-ns3 paired control")
        if name == "control_stockns3_thresh512k_m2_rccc_bbr":
            matched = deepcopy(configs["diag_thresh512k_grpB_m2_rccc_bbr"])
            matched["outputFile"] = cfg["outputFile"]
            matched["defaultConfig"]["TcpRateLinux"] = {
                "FixAckElapsedOrder": False,
                "ResetInvalidDeliveryRate": False,
            }
            check(matched == cfg, name + " stock-ns3 thresh512k paired control")
        # Require explicit recording of simulator sampler & credit cadence flags in every Stage 1 config
        check("TcpRateLinux" in cfg["defaultConfig"] and
              "FixAckElapsedOrder" in cfg["defaultConfig"]["TcpRateLinux"] and
              "ResetInvalidDeliveryRate" in cfg["defaultConfig"]["TcpRateLinux"] and
              "FixedBatchCreditCadence" in cfg["defaultConfig"]["UetL4Protocol"],
              name + " explicit sampler/cadence flags")
        if name in ("smoke_nscc_standalone", "smoke_nscc_rccc_joint"):
            matched = deepcopy(configs["smoke_rccc_matched"])
            matched["outputFile"] = cfg["outputFile"]
            matched["defaultConfig"]["UetL4Protocol"]["CcMode"] = row["cc_mode"]
            check(matched == cfg, name + " NSCC paired control")
    print(f"PASS Stage 1: {len(runs)} raw configs, wire and payload bytes, 98-bin windows and paired controls")


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--reference-stage0", type=Path, help="Optional old Stage 0 output directory")
    opts = parser.parse_args()
    verify_stage0(ROOT / "output/stage0-baseline", opts.reference_stage0)
    verify_stage1(ROOT / "output/stage1-uet")
