#!/usr/bin/env python3
"""
Stage 1 Evaluation Harness: UET RCCC / NSCC Base + Switch Trim/CSIG + Naive Jakiro Conflict Diagnostics
Generates JSON configs under config/stage1-corccc/, executes rdma-simulator, verifies byte conservation,
and exports CSV metrics + diagnostic figures under output/stage1-uet/.
"""

import argparse
import csv
import concurrent.futures
import copy
import statistics
import json
import math
import os
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
BIN = ROOT / "build" / "scratch" / "ns3.40-rdma-simulator"
CFG_DIR = ROOT / "config" / "stage1-corccc"
OUT_DIR = ROOT / "output" / "stage1-uet"


def base_config(
    name: str,
    topo: str,
    link_configs: list,
    mode: int,
    cc_mode: str = "RCCC",
    tcp_cc: str = "ns3::TcpCubic",
    enable_dhtb: bool = False,
    enable_vxlan: bool = True,
    enable_trim: bool = True,
    trim_thresh_bytes: int = 262144,
    enable_csig: bool = True,
    csig_quantized: bool = False,
    lb_mode: str = "ECN_AWARE",
    run_s: float = 0.010,
    vm_bw: str = "784Gbps",
    roce_weight: float = 0.6,
    tcp_weight: float = 0.4,
    switch_ecn_kmin: str = "524288B",
    switch_ecn_kmax: str = "1572864B",
    switch_buf: str = "16777216B",
    credit_batch_k: int = 4,
    mtu: int = 4096,
    sample_interval: str = "50us",
):
    is_mode1 = (mode == 1)
    host_fc_enable = is_mode1
    host_pfc_vec = 72 if is_mode1 else 0  # priority 3 (bit 3 = 8) + priority 6 (64)
    sw_num_lossless = 2 if is_mode1 else 0

    cfg = {
        "inputFile": {"topo": topo},
        "outputFile": {"resultFile": f"output/stage1-uet/{name}.json"},
        "runtimeConfig": {
            "seed": 42,
            "runningTime": f"{run_s:.4f}s",
            "stopTime": f"{0.1000 + run_s:.4f}s",
        },
        "defaultConfig": {
            "Ipv4GlobalRouting": {"RandomEcmpRouting": "PerFlow"},
            "TcpL4Protocol": {"SocketType": tcp_cc},
            "TcpSocket": {
                "DelAckCount": 1,
                "InitialCwnd": 10,
                "SndBufSize": 67108864,
                "RcvBufSize": 67108864,
                "SegmentSize": max(256, mtu - 40),
                "ConnTimeout": "200us",
                "ConnCount": 100,
                "DataRetries": 100,
            },
            "TcpSocketBase": {
                "Timestamp": False,
                "MinRto": "200us",
                "ClockGranularity": "1us",
                "UseEcn": "Off",
            },
            "TcpSocketState": {
                "EnablePacing": (tcp_cc == "ns3::TcpBbr"),
                "MaxPacingRate": "3200Gbps",
            },
            "TcpRateLinux": {
                # Explicit simulator sampler flags (C++ defaults remain false for stock ns-3.40)
                "FixAckElapsedOrder": True,
                "ResetInvalidDeliveryRate": True,
            },
            "UetL4Protocol": {
                "CcMode": cc_mode,
                "Delivery": "RUD",
                "MtuBytes": mtu,
                "BaseRtt": "12us",
                "CreditBatchK": credit_batch_k,
                "FixedBatchCreditCadence": True,
                "CreditRate": 1.0,
                "EnableTrimDscp": enable_trim,
                "QuantizeCredit256B": True,
                "LbMode": lb_mode,
                "LbEntropyCount": 16,
                "Rto": "200us",
                "SourceCreditTimeout": "200us",
                "ControlPriority": 7,
                "NsccUseCsig": enable_csig,
                "EnableIdlePreCredit": False,
            },
        },
        "globalConfig": {
            "detailedSenderStats": False,
            "detailedRetxStats": False,
            "detailedQlengthStats": False,
            "qlengthRecordInterval": "20us",
            "detailedThroughputStats": False,
            "deviceThroughputRecordInterval": "20us",
        },
        "uetSwitchConfig": {
            # UE 1.1 §3.6.14. Use the same port policy for the NSCC comparison.
            "disableLastHopUetEcn": True,
            "enableTrim": enable_trim,
            "trimThreshBytes": trim_thresh_bytes,
            "trimHighPriority": 7,
            "enableCsig": enable_csig,
            "csigQuantized": csig_quantized,
        },
        "jakiroConfig": {
            "enabled": True,
            "enableM1Vxlan": enable_vxlan,
            "enableM2Dhtb": enable_dhtb,
            "enableM3Rcft": False,
            "enableM4SgNft": False,
            "preserveSwitchEcnConfig": True,
            "meterMode": "DHTB",
            "dhtbRootBurstBytes": 401408,
            "dhtbMinLeafBurstBytes": 100352,
            "mtu": mtu + 160,
            "defaultVni": 1001,
            "sampleInterval": sample_interval,
            "vnics": [],
            "events": [],
        },
        "topologyConfig": {
            "flowControlConfig": [
                {
                    "nodes": "host",
                    "trafficControlLayer": "ns3::TrafficControlLayer",
                    "trafficControlLayerConfig": {},
                    "flowControlPort": "ns3::DcbPfcPort",
                    "flowControlPortConfig": {
                        "EnableIngressControl": host_fc_enable,
                        "EnableEgressControl": host_fc_enable,
                        "EnableVec": host_pfc_vec,
                    },
                    "outerQueueDisc": "ns3::PausableQueueDisc",
                    "outerQueueDiscConfig": {"FcEnabled": host_fc_enable},
                    "innerQueueDisc": "ns3::FifoQueueDiscEcn",
                    "innerQueueDiscConfig": {"MaxSize": "64MiB"},
                },
                {
                    "nodes": "switch",
                    "bufferSize": switch_buf,
                    "sharedPoolBytes": 14 * 1024 * 1024,
                    "bufferPerPort": "0B",
                    "numQueuePerPort": 8,
                    "numLosslessQueue": sw_num_lossless,
                    "trafficControlLayer": "ns3::DcbTrafficControl",
                    "trafficControlLayerConfig": {},
                    "flowControlPort": "ns3::DcbPfcPort",
                    "flowControlPortConfig": {
                        "EnableIngressControl": host_fc_enable,
                        "EnableEgressControl": host_fc_enable,
                        "EnableVec": host_pfc_vec,
                    },
                    "flowControlMmuQueue": "ns3::DcbPfcMmuQueue",
                    "flowControlMmuQueueConfig": {
                        "ReserveSize": "65536B",
                        "ResumeOffset": "49152B",
                        "IsDynamicThreshold": True,
                        "DtShift": 2,
                    },
                    "outerQueueDisc": "ns3::PausableQueueDisc",
                    "outerQueueDiscConfig": {"FcEnabled": host_fc_enable},
                    "innerQueueDisc": "ns3::FifoQueueDiscEcn",
                    "innerQueueDiscConfig": {
                        "MaxSize": "64MiB",
                        "EcnKMin": switch_ecn_kmin,
                        "EcnKMax": switch_ecn_kmax,
                        "EcnPMax": 0.2,
                    },
                },
            ],
            "linkConfig": link_configs,
        },
        "applicationConfig": [],
    }
    return cfg


def add_vnics_4host(cfg, vm_bw="784Gbps", rw=0.6, tw=0.4):
    cfg["jakiroConfig"]["vnics"] = [
        {"name": f"VM{i+1}", "hostNode": i, "vni": 1001, "vip": f"172.16.1.{i+1}",
         "bw": vm_bw, "roceWeight": rw, "tcpWeight": tw}
        for i in range(4)
    ]


def add_vnics_8host(cfg, vm_bw="784Gbps", rw=0.6, tw=0.4):
    cfg["jakiroConfig"]["vnics"] = [
        {"name": f"VM{i+1}", "hostNode": i, "vni": 1001, "vip": f"172.16.1.{i+1}",
         "bw": vm_bw, "roceWeight": rw, "tcpWeight": tw}
        for i in range(8)
    ]


def make_uet_sender_app(src_node, dst_node, size_bytes, concurrent, prio, mtu=4096,
                        start="0.1000s", stop="0.1100s"):
    return {
        "appType": "ns3::DcbTrafficGenApplication",
        "nodes": f"[{src_node}]",
        "protocolGroup": "UET",
        "applicationConfig": {
            "SendEnabled": True,
            "ReceiveEnabled": False,
            "FlowPriority": prio,
            "TrafficPattern": "SendOnce",
            "ConcurrentFlows": concurrent,
            "CustomMss": mtu,
            "TrafficSizeBytes": size_bytes,
            "TrafficLoad": 0.0,
            "DestFixed": True,
            "DestinationNode": dst_node,
            "LocalVip": f"172.16.1.{src_node+1}",
            "DestVip": f"172.16.1.{dst_node+1}",
        },
        "startTime": start,
        "stopTime": stop,
    }


def make_uet_receiver_app(dst_node, prio=0):
    return {
        "appType": "ns3::DcbTrafficGenApplication",
        "nodes": f"[{dst_node}]",
        "protocolGroup": "UET",
        "applicationConfig": {
            "SendEnabled": False,
            "ReceiveEnabled": True,
            "RecvPriority": prio,
            "LocalVip": f"172.16.1.{dst_node+1}",
        },
        "startTime": "0.099s",
    }


def make_tcp_sender_app(src_node, dst_node, size_bytes, concurrent, prio=0, mtu=4056,
                        port=201, start="0.1000s", stop="0.1100s"):
    return {
        "appType": "ns3::DcbTrafficGenApplication",
        "nodes": f"[{src_node}]",
        "protocolGroup": "TCP",
        "applicationConfig": {
            "SendEnabled": True,
            "ReceiveEnabled": False,
            "EcnEnabled": False,
            "FlowPriority": prio,
            "TrafficPattern": "SendOnce",
            "ConcurrentFlows": concurrent,
            "CustomMss": mtu,
            "TrafficSizeBytes": size_bytes,
            "TrafficLoad": 0.0,
            "DestFixed": True,
            "DestinationNode": dst_node,
            "LocalVip": f"172.16.1.{src_node+1}",
            "DestVip": f"172.16.1.{dst_node+1}",
            "TcpDstPort": port,
        },
        "startTime": start,
        "stopTime": stop,
    }


def make_tcp_receiver_app(dst_node, port=201):
    return {
        "appType": "ns3::DcbTrafficGenApplication",
        "nodes": f"[{dst_node}]",
        "protocolGroup": "TCP",
        "applicationConfig": {
            "SendEnabled": False,
            "ReceiveEnabled": True,
            "EcnEnabled": False,
            "LocalVip": f"172.16.1.{dst_node+1}",
            "TcpDstPort": port,
        },
        "startTime": "0.099s",
    }


def build_all_cases():
    cases = []

    links_4host_800g = [
        {"links": "host", "rate": "800Gbps", "delay": "1us"},
        {"links": "switch", "rate": "800Gbps", "delay": "1us"},
    ]
    links_8host_800g = [
        {"links": "0", "rate": "800Gbps", "delay": "1us"},
    ]

    # ---------------- PART 1: SMOKE & BYTE-CONSERVATION TESTS ----------------
    # 1. Pure UET RCCC single flow (40 MB on 800Gbps Leaf-Spine)
    c = base_config(
        "smoke_rccc_single",
        "config/topo/spine-leaf222.txt",
        links_4host_800g,
        mode=2,
        cc_mode="RCCC",
        enable_dhtb=False,
        enable_trim=True,
        trim_thresh_bytes=524288,
        enable_csig=True,
        csig_quantized=False,
        run_s=0.005,
        vm_bw="800Gbps",
    )
    add_vnics_4host(c, vm_bw="800Gbps")
    c["applicationConfig"] = [
        make_uet_sender_app(0, 2, 40_000_000, 1, prio=0, stop="0.1050s"),
        make_uet_receiver_app(2, prio=0),
    ]
    cases.append(("smoke_rccc_single", "smoke", c))

    # 2. Pure UET RCCC dual-sender + multi-flow CCC aggregation (4 PDCs on h0 -> 1 CCC; 1 PDC on h1 -> 1 CCC)
    c = base_config(
        "smoke_rccc_dual_ccc_agg",
        "config/topo/spine-leaf222.txt",
        links_4host_800g,
        mode=2,
        cc_mode="RCCC",
        enable_dhtb=False,
        enable_trim=True,
        trim_thresh_bytes=524288,
        enable_csig=True,
        csig_quantized=False,
        run_s=0.005,
        vm_bw="800Gbps",
    )
    add_vnics_4host(c, vm_bw="800Gbps")
    c["applicationConfig"] = [
        make_uet_sender_app(0, 2, 10_000_000, 4, prio=0, stop="0.1050s"),
        make_uet_sender_app(1, 2, 40_000_000, 1, prio=0, stop="0.1050s"),
        make_uet_receiver_app(2, prio=0),
    ]
    cases.append(("smoke_rccc_dual_ccc_agg", "smoke", c))

    # 3. Pure UET RCCC 4-to-1 Incast Trim & CSIG recovery stress (tight trim threshold -> heavy Trimming + NACK)
    c = base_config(
        "smoke_rccc_trim_recovery",
        "config/topo/spine2-leaf4-2.txt",
        links_8host_800g,
        mode=2,
        cc_mode="RCCC",
        enable_dhtb=False,
        enable_trim=True,
        trim_thresh_bytes=131072,  # 128 KB -> guarantees heavy trimming under 4x 1-BDP speculative start
        enable_csig=True,
        csig_quantized=True,       # also exercises 5-bit quantized CSIG buckets
        run_s=0.005,
        vm_bw="800Gbps",
    )
    add_vnics_8host(c, vm_bw="800Gbps")
    c["applicationConfig"] = [
        make_uet_sender_app(0, 7, 20_000_000, 1, prio=0, stop="0.1050s"),
        make_uet_sender_app(1, 7, 20_000_000, 1, prio=0, stop="0.1050s"),
        make_uet_sender_app(2, 7, 20_000_000, 1, prio=0, stop="0.1050s"),
        make_uet_sender_app(3, 7, 20_000_000, 1, prio=0, stop="0.1050s"),
        make_uet_receiver_app(7, prio=0),
    ]
    cases.append(("smoke_rccc_trim_recovery", "smoke", c))

    # 4. Standalone UET NSCC (4-to-1 Incast on 800G Mode 2 + Trim + CSIG)
    c = base_config(
        "smoke_nscc_standalone",
        "config/topo/spine2-leaf4-2.txt",
        links_8host_800g,
        mode=2,
        cc_mode="NSCC",
        enable_dhtb=False,
        enable_trim=True,
        trim_thresh_bytes=262144,
        enable_csig=True,
        csig_quantized=False,
        run_s=0.005,
        vm_bw="800Gbps",
    )
    add_vnics_8host(c, vm_bw="800Gbps")
    c["applicationConfig"] = [
        make_uet_sender_app(0, 7, 20_000_000, 1, prio=0, stop="0.1050s"),
        make_uet_sender_app(1, 7, 20_000_000, 1, prio=0, stop="0.1050s"),
        make_uet_sender_app(2, 7, 20_000_000, 1, prio=0, stop="0.1050s"),
        make_uet_sender_app(3, 7, 20_000_000, 1, prio=0, stop="0.1050s"),
        make_uet_receiver_app(7, prio=0),
    ]
    cases.append(("smoke_nscc_standalone", "smoke", c))

    # 5. Joint UET NSCC+RCCC (4-to-1 Incast on 800G Mode 2 + Trim + CSIG)
    c = base_config(
        "smoke_nscc_rccc_joint",
        "config/topo/spine2-leaf4-2.txt",
        links_8host_800g,
        mode=2,
        cc_mode="NSCC_RCCC",
        enable_dhtb=False,
        enable_trim=True,
        trim_thresh_bytes=262144,
        enable_csig=True,
        csig_quantized=False,
        run_s=0.005,
        vm_bw="800Gbps",
    )
    add_vnics_8host(c, vm_bw="800Gbps")
    c["applicationConfig"] = [
        make_uet_sender_app(0, 7, 20_000_000, 1, prio=0, stop="0.1050s"),
        make_uet_sender_app(1, 7, 20_000_000, 1, prio=0, stop="0.1050s"),
        make_uet_sender_app(2, 7, 20_000_000, 1, prio=0, stop="0.1050s"),
        make_uet_sender_app(3, 7, 20_000_000, 1, prio=0, stop="0.1050s"),
        make_uet_receiver_app(7, prio=0),
    ]
    cases.append(("smoke_nscc_rccc_joint", "smoke", c))

    # ---------------- PART 2: GROUP A (BARE) vs GROUP B (NAIVE JAKIRO + UET) ----------------
    # Symmetric 2-Spine / 2-Leaf 800Gbps multipath topology (spine-leaf222.txt)
    # h0 -> h2 (UET, 4 flows), h1 -> h2 (TCP, 20 flows), target VM3 cap = 784Gbps (eta=0.98), 60:40
    # Run 6ms steady window (long enough to observe steady-state split, oscillation & invalid LB switches)
    diag_specs = [
        # (case_name, group, mode, cc_mode, tcp_cc, enable_dhtb)
        ("diag_grpA_m1_rccc_cubic", "GroupA_Bare", 1, "RCCC", "ns3::TcpCubic", False),
        ("diag_grpB_m1_rccc_cubic", "GroupB_NaiveJakiro", 1, "RCCC", "ns3::TcpCubic", True),
        ("diag_grpB_m1_nsccrccc_cubic", "GroupB_NaiveJakiro", 1, "NSCC_RCCC", "ns3::TcpCubic", True),
        ("diag_grpA_m1_rccc_bbr", "GroupA_Bare", 1, "RCCC", "ns3::TcpBbr", False),
        ("diag_grpB_m1_rccc_bbr", "GroupB_NaiveJakiro", 1, "RCCC", "ns3::TcpBbr", True),
        ("diag_grpA_m2_rccc_cubic", "GroupA_Bare", 2, "RCCC", "ns3::TcpCubic", False),
        ("diag_grpB_m2_rccc_cubic", "GroupB_NaiveJakiro", 2, "RCCC", "ns3::TcpCubic", True),
        ("diag_grpB_m2_nsccrccc_cubic", "GroupB_NaiveJakiro", 2, "NSCC_RCCC", "ns3::TcpCubic", True),
        ("diag_grpA_m2_rccc_bbr", "GroupA_Bare", 2, "RCCC", "ns3::TcpBbr", False),
        ("diag_grpB_m2_rccc_bbr", "GroupB_NaiveJakiro", 2, "RCCC", "ns3::TcpBbr", True),
        # Also include standalone NSCC bare vs Naive Jakiro in Mode 2 for baseline reference
        ("diag_grpA_m2_nscc_cubic", "GroupA_Bare", 2, "NSCC", "ns3::TcpCubic", False),
        ("diag_grpB_m2_nscc_cubic", "GroupB_NaiveJakiro", 2, "NSCC", "ns3::TcpCubic", True),
    ]

    for cname, grp, mode, cc_mode, tcp_cc, en_dhtb in diag_specs:
        uet_prio = 3 if mode == 1 else 0
        c = base_config(
            cname,
            "config/topo/spine-leaf222.txt",
            links_4host_800g,
            mode=mode,
            cc_mode=cc_mode,
            tcp_cc=tcp_cc,
            enable_dhtb=en_dhtb,
            enable_trim=True,
            # UE 1.1 §4.1: Trim on MMU buffer admission failure (fixed 512 KiB queue threshold paired separately).
            trim_thresh_bytes=0,
            enable_csig=True,
            csig_quantized=False,
            run_s=0.006,
            vm_bw="784Gbps",
            roce_weight=0.6,
            tcp_weight=0.4,
            switch_ecn_kmin="524288B",
            switch_ecn_kmax="1572864B",
            sample_interval="50us",
        )
        add_vnics_4host(c, vm_bw="784Gbps", rw=0.6, tw=0.4)
        # Offer enough bytes to stay saturated for the full 6ms window (6ms @ 800Gbps = 600MB)
        c["applicationConfig"] = [
            make_uet_sender_app(0, 2, 180_000_000, 4, prio=uet_prio, stop="0.1060s"),
            make_tcp_sender_app(1, 2, 35_000_000, 20, prio=0, port=201, stop="0.1060s"),
            make_uet_receiver_app(2, prio=uet_prio),
            make_tcp_receiver_app(2, port=201),
        ]
        cases.append((cname, grp, c))

    # Matched controls keep queue, TCP enforcement and PCM policy identical.
    def clone(source, name, group):
        c = copy.deepcopy(next(x[2] for x in cases if x[0] == source))
        c["outputFile"]["resultFile"] = f"output/stage1-uet/{name}.json"
        cases.append((name, group, c))
        return c
    # 256 B payloads plus a 123 B tail exercise nominal/wire accounting at 1.6 Tb/s.
    c = clone("smoke_rccc_single", "smoke_rccc_1600g_mtu256", "smoke")
    for link in c["topologyConfig"]["linkConfig"]:
        link["rate"] = "1600Gbps"
    add_vnics_4host(c, vm_bw="1600Gbps")
    c["defaultConfig"]["UetL4Protocol"]["MtuBytes"] = 256
    c["jakiroConfig"]["mtu"] = 416
    c["applicationConfig"][0]["applicationConfig"].update(CustomMss=256, TrafficSizeBytes=4_000_123)
    c = clone("smoke_rccc_trim_recovery","smoke_rccc_matched","smoke")
    c["uetSwitchConfig"].update(trimThreshBytes=262144, csigQuantized=False)
    c = clone("smoke_rccc_dual_ccc_agg","smoke_rod_binding","smoke")
    c["defaultConfig"]["UetL4Protocol"]["Delivery"] = "ROD"
    for mode in (1, 2):
        for tcp in ("cubic","bbr"):
            suffix = f"m{mode}_rccc_{tcp}"
            c = clone("diag_grpB_"+suffix,"control_noce_"+suffix,"Control_NoLocalCE")
            c["jakiroConfig"]["markUetEcn"] = False
    c = clone("diag_grpB_m1_rccc_cubic","control_single_port","Control_SinglePort")
    c["defaultConfig"]["UetL4Protocol"]["LbEntropyCount"] = 1
    # Fixed queue-threshold Trim (512 KiB) paired against MMU buffer-admission Trim (0)
    for src in (
        "diag_grpA_m2_rccc_cubic",
        "diag_grpA_m2_rccc_bbr",
        "diag_grpB_m2_rccc_cubic",
        "diag_grpB_m2_rccc_bbr",
    ):
        thresh_name = src.replace("diag_", "diag_thresh512k_")
        c = clone(src, thresh_name, "FixedThresh512K")
        c["uetSwitchConfig"]["trimThreshBytes"] = 524288
    # Stock ns-3.40 TcpRateLinux paired controls (explicitly disables simulator sampler fixes)
    for src, ctrl_name in (
        ("diag_grpB_m2_rccc_bbr", "control_stockns3_m2_rccc_bbr"),
        ("diag_thresh512k_grpB_m2_rccc_bbr", "control_stockns3_thresh512k_m2_rccc_bbr"),
    ):
        c = clone(src, ctrl_name, "Control_StockNs3Rate")
        c["defaultConfig"]["TcpRateLinux"]["FixAckElapsedOrder"] = False
        c["defaultConfig"]["TcpRateLinux"]["ResetInvalidDeliveryRate"] = False
    return cases


def compute_series_stats(ts_list, t_start_ns, t_end_ns, nonzero_only=False):
    """Compute steady-state mean, std, CV, and peak Gbps for UET (roce) and TCP."""
    uet_vals = []
    tcp_vals = []
    tot_vals = []
    for pt in ts_list:
        t = pt["timeNs"]
        if t <= t_start_ns or t > t_end_ns:
            continue
        u = pt["roceRxBps"] / 1e9
        tc = pt["tcpRxBps"] / 1e9
        if nonzero_only and (u + tc) < 1.0:
            continue
        uet_vals.append(u)
        tcp_vals.append(tc)
        tot_vals.append(u + tc)

    def stats(arr):
        if not arr:
            return 0.0, 0.0, 0.0, 0.0
        mean = sum(arr) / len(arr)
        var = sum((x - mean) ** 2 for x in arr) / len(arr)
        std = math.sqrt(var)
        cv = (std / mean) if mean > 1e-6 else 0.0
        return mean, std, cv, max(arr)

    return stats(uet_vals), stats(tcp_vals), stats(tot_vals)


def analyze_result(name, group, json_path, expected_cfg=None):
    with open(json_path, "r") as f:
        doc = json.load(f)

    if expected_cfg is not None and doc["config"] != expected_cfg:
        raise ValueError(f"{name}: output configuration differs from requested case")
    ov = doc["overallStatistics"]
    uet = doc["uetStatistics"]["summary"]
    jak = doc["jakiroStatistics"]
    jak_sum = jak["summary"]
    flows = doc["flowStatistics"]

    # Receiver vNIC throughput time series (VM3 on 4host or VM8 on 8host)
    vnics = jak.get("vnics", [])
    rx_vnic = max(vnics, key=lambda v: v.get("roceRxBytes", 0) + v.get("tcpRxBytes", 0)) if vnics else {}
    ts = rx_vnic.get("throughputSeries", [])

    # Steady window: skip first 1.0ms warmup for diag cases; active non-zero samples for smoke tests
    t_start_ns = 101_000_000 if group != "smoke" else 100_000_000
    t_end_ns = int(float(doc["config"]["runtimeConfig"]["stopTime"].rstrip("s")) * 1e9) - 100_000
    (u_mean, u_std, u_cv, u_peak), (t_mean, t_std, t_cv, t_peak), (tot_mean, tot_std, tot_cv, tot_peak) = (
        compute_series_stats(ts, t_start_ns, t_end_ns, nonzero_only=(group == "smoke"))
    )

    uet_flows = [fl for fl in flows if fl.get("protocolGroup") == "UET"]
    uet_offered = sum(fl["totalSizeBytes"] for fl in uet_flows)
    uet_acked = sum(fl["acknowledgedPayloadBytes"] for fl in uet_flows)
    uet_completed = sum(1 for fl in uet_flows if fl["completed"])
    uet_rx_deliv = uet["rxDeliveredBytes"]
    uet_fcts_us = [fl["fctNs"] / 1000.0 for fl in uet_flows if fl["completed"]]
    avg_uet_fct_us = (sum(uet_fcts_us) / len(uet_fcts_us)) if uet_fcts_us else 0.0

    # Byte conservation is only established for finished flows.
    if not uet_flows or not ts or not uet:
        raise ValueError(f"{name}: missing UET data or samples")
    cfg = doc["config"]
    pools = ov["switchSharedPoolsBytes"]
    if not pools or any(p != cfg["topologyConfig"]["flowControlConfig"][1]["sharedPoolBytes"] for p in pools):
        raise ValueError(f"{name}: unexpected MMU pools {pools}")
    consistent = 0 <= uet_acked <= uet_rx_deliv <= uet_offered
    byte_conserved = (uet_completed == len(uet_flows) and
                      all(fl["totalSizeBytes"] == fl["acknowledgedPayloadBytes"] for fl in uet_flows)
                      and uet_offered == uet_acked == uet_rx_deliv)
    if (not consistent or
            uet["invalidLbSwitchCount"] + uet["validLbSwitchCount"] != uet["lbEntropySwitchCount"] or
            (cfg["uetSwitchConfig"].get("disableLastHopUetEcn", False)
             and uet["invalidLbLastHopSwitchCount"]) or
            uet["invalidPathChanges"] > uet["lbPathChanges"] or
            uet["lbPathChanges"] > uet["lbEntropySwitchCount"] or
            (cfg["uetSwitchConfig"]["enableCsig"] and not uet["switchCsigMarkedPkts"]) or
            (name.startswith("control_noce_") and jak_sum["qosEcnMarkPkts"])):
        raise ValueError(f"{name}: inconsistent counters")
    apps = [a["applicationConfig"] for a in cfg["applicationConfig"]
            if a["protocolGroup"] == "UET" and a["applicationConfig"]["SendEnabled"]]
    n = sum(a["ConcurrentFlows"] for a in apps)
    expected = sum(a["TrafficSizeBytes"]*a["ConcurrentFlows"] for a in apps)
    proto = cfg["defaultConfig"]["UetL4Protocol"]
    n_ccc = n if proto["Delivery"] == "ROD" else len({
        (a["LocalVip"], a["DestVip"], a["FlowPriority"]) for a in apps})
    if len(uet_flows) != n or uet_offered != expected or uet["activeCccCount"] != n_ccc:
        raise ValueError(f"{name}: unexpected flow count, offered bytes or CCC count")
    if group == "smoke":
        if not (byte_conserved and uet["creditTimeoutCount"] == 0
                and uet["creditCpTxPkts"] == uet["creditCpRxPkts"]
                and (uet["creditCpTxPkts"] > 0) == (proto["CcMode"] != "NSCC") and
                uet["switchTrimPkts"] == uet["rxTrimmedPkts"] == uet["nackRxPkts"] == uet["retxPkts"]
                and not any([uet["rtoLossCount"],ov["totalSwitchDropPkts"],uet["pendingRetxBytes"],
                             uet["inflightPkts"],uet["rxDupDataPkts"]])
                and ((uet["switchTrimPkts"] == 0) ==
                     (name in {"smoke_rccc_single", "smoke_rccc_1600g_mtu256"}))):
            raise ValueError(f"{name}: smoke failed {uet_completed}/{n} {uet_offered=} {uet_acked=} {uet_rx_deliv=} {uet}")
    window = [p for p in ts if t_start_ns < p["timeNs"] <= t_end_ns]
    if (not window or (group != "smoke" and
            ([p["timeNs"] for p in window] != list(range(t_start_ns + 50_000, t_end_ns+1, 50_000))
             or any(p["windowNs"] != 50_000 for p in window)))):
        raise ValueError(f"{name}: missing or misaligned samples")
    if group == "smoke":
        window = [p for p in window if p["roceRxBps"]+p["tcpRxBps"] >= 1e9]
    if not window:
        raise ValueError(f"{name}: empty measurement window")
    if sum(p["uetDeliveredBytes"] for p in ts) != uet_rx_deliv:
        raise ValueError(f"{name}: sampled payload differs from RX")
    if name == "control_single_port" and (
            not uet["lbPenaltyCount"] or uet["lbEntropySwitchCount"] or
            uet["lbPathChanges"] or uet["lbNaturalChanges"]):
        raise ValueError("single-port control must see penalties without switching")
    def mean_rate(field):
        return round(8*sum(p[field] for p in window)/sum(p["windowNs"] for p in window), 4)
    goodput = [8*p["uetDeliveredBytes"]/p["windowNs"] for p in window]


    row = {
        "case": name,
        "group": group,
        "cc_mode": doc["config"]["defaultConfig"]["UetL4Protocol"]["CcMode"],
        "tcp_cc": doc["config"]["defaultConfig"]["TcpL4Protocol"]["SocketType"].split("::")[-1],
        "mode": "Mode1" if doc["config"]["topologyConfig"]["flowControlConfig"][1]["numLosslessQueue"] > 0 else "Mode2",
        "dhtb_on": doc["config"]["jakiroConfig"]["enableM2Dhtb"],
        "uet_flows": len(uet_flows),
        "uet_completed": uet_completed,
        "active_cccs": uet["activeCccCount"],
        "uet_offered_bytes": uet_offered,
        "uet_acked_bytes": uet_acked,
        "uet_rx_delivered_bytes": uet_rx_deliv,
        "byte_conserved": byte_conserved if group == "smoke" else "N/A",
        "inflight_consistent": consistent,
        "uet_goodput_gbps": mean_rate("uetDeliveredBytes"),
        "goodput_std_gbps": round(statistics.pstdev(goodput),4),
        "trim_wire_gbps": mean_rate("uetTrimWireBytes"),
        "dup_payload_gbps": mean_rate("uetDupBytes"),
        "window_count": len(window),
        "fct_goodput_gbps": round(uet_offered*8/(max(f["finishNs"] for f in uet_flows)-
                                min(f["startNs"] for f in uet_flows)),4) if byte_conserved else None,
        "lb_penalties": uet["lbPenaltyCount"],
        "lb_natural": uet["lbNaturalChanges"],
        "lb_path_changes": uet["lbPathChanges"],
        "invalid_path_changes": uet["invalidPathChanges"],
        "unresolved_paths": uet["unresolvedPathChanges"],
        "credit_timeouts": uet["creditTimeoutCount"],
        "avg_uet_fct_us": round(avg_uet_fct_us, 2) if uet_fcts_us else None,
        "uet_mean_gbps": round(u_mean, 2),
        "uet_std_gbps": round(u_std, 2),
        "uet_cv": round(u_cv, 4),
        "tcp_mean_gbps": round(t_mean, 2),
        "tcp_std_gbps": round(t_std, 2),
        "tot_mean_gbps": round(tot_mean, 2),
        "tot_peak_gbps": round(tot_peak, 2),
        "uet_share_pct": round(100.0 * u_mean / tot_mean, 2) if tot_mean > 1e-6 else 0.0,
        "sw_trim_pkts": uet["switchTrimPkts"],
        "rx_trimmed_pkts": uet["rxTrimmedPkts"],
        "uet_nack_rx": uet["nackRxPkts"],
        "uet_retx_pkts": uet["retxPkts"],
        "uet_rto_losses": uet["rtoLossCount"],
        "credit_cp_tx": uet["creditCpTxPkts"],
        "credit_cp_rx": uet["creditCpRxPkts"],
        "csig_max_delay_us": round(uet["maxObservedCsigDelayNs"] / 1000.0, 3),
        "dhtb_ecn_marks": jak_sum["qosEcnMarkPkts"],
        "dhtb_drops": jak_sum["qosDropPkts"],
        "ack_ecn_rx": uet["ackEcnRxPkts"],
        "lb_switch_total": uet["lbEntropySwitchCount"],
        "lb_switch_per_ms": round(uet["lbEntropySwitchPerMs"], 1),
        "lb_valid_switch": uet["validLbSwitchCount"],
        "lb_invalid_switch": uet["invalidLbSwitchCount"],
        "lb_invalid_dhtb": uet["invalidLbDhtbSwitchCount"],
        "lb_invalid_lasthop": uet["invalidLbLastHopSwitchCount"],
        "lb_invalid_per_ms": round(uet["invalidLbSwitchPerMs"], 1),
        "pfc_pauses": ov["totalPfcPauseCount"],
        "sw_drops": ov["totalSwitchDropPkts"],
        "max_sw_q_kb": round(ov["maxSwitchQueueBytes"] / 1024.0, 1),
    }
    return row, ts


def generate_plots(rows, ts_rows):
    try:
        import matplotlib
        matplotlib.use("Agg")
        import matplotlib.pyplot as plt
    except Exception as e:
        print(f"[WARN] matplotlib unavailable, skipping plots: {e}")
        return

    # Figure: 2x2 diagnostic summary (Mode 1 & Mode 2 Group A vs Group B + Invalid LB Switch Bar)
    fig, axes = plt.subplots(2, 2, figsize=(14, 9))

    def plot_ts(ax, case_name, title):
        pts = [r for r in ts_rows if r["case"] == case_name and 0.0 <= r["time_ms"] <= 6.0]
        if not pts:
            ax.set_title(title + " (no data)")
            return
        t = [p["time_ms"] for p in pts]
        u = [p["uet_gbps"] for p in pts]
        tc = [p["tcp_gbps"] for p in pts]
        ax.plot(t, [p["uet_goodput_gbps"] for p in pts], label="UET payload", color="#218c63")
        ax.plot(t, u, label="UET wire", linewidth=1.4, color="#1f77b4")
        ax.plot(t, tc, label="TCP", linewidth=1.4, color="#d62728")
        ax.axhline(470.4, linestyle="--", color="#1f77b4", alpha=0.45, linewidth=0.9, label="Target UET (60%)")
        ax.axhline(313.6, linestyle="--", color="#d62728", alpha=0.45, linewidth=0.9, label="Target TCP (40%)")
        ax.set_title(title, fontsize=10)
        ax.set_xlabel("Time (ms)")
        ax.set_ylabel("RX Throughput (Gbps)")
        ax.set_ylim(-20, 850)
        ax.grid(True, alpha=0.25)
        ax.legend(fontsize=8, loc="upper right")

    plot_ts(axes[0, 0], "diag_grpB_m1_nsccrccc_cubic", "Mode 1: Naive Jakiro + NSCC+RCCC vs Cubic")
    plot_ts(axes[0, 1], "diag_grpB_m2_rccc_bbr", "Mode 2 (MMU-Admission Trim): Naive Jakiro + RCCC vs BBR")
    plot_ts(axes[1, 0], "diag_thresh512k_grpB_m2_rccc_bbr", "Mode 2 (Fixed 512KiB Threshold Trim): Naive Jakiro + RCCC vs BBR")

    # Bottom-right: Valid vs Invalid LB Entropy Switches across Group A vs Group B
    ax = axes[1, 1]
    diag_rows = [r for r in rows if r["group"] != "smoke"]
    labels = [r["case"].replace("diag_", "").replace("_", "\n") for r in diag_rows]
    valid_vals = [r["lb_valid_switch"] for r in diag_rows]
    inv_vals = [r["lb_invalid_switch"] for r in diag_rows]
    x = list(range(len(diag_rows)))
    ax.bar(x, valid_vals, label="Other feedback-driven port changes", color="#2ca02c")
    ax.bar(x, inv_vals, bottom=valid_vals, label="Local / last-hop CE port changes", color="#d62728")
    ax.set_xticks(x)
    ax.set_xticklabels(labels, fontsize=6.5, rotation=30, ha="right")
    ax.set_ylabel("LB Entropy Switch Count (6ms)")
    ax.set_title("Observed UDP source-port changes after feedback", fontsize=10)
    ax.grid(True, axis="y", alpha=0.25)
    ax.legend(fontsize=8)

    fig.tight_layout()
    plot_path = OUT_DIR / "stage1_diag_plots.png"
    fig.savefig(plot_path, dpi=150)
    plt.close(fig)
    print(f"Saved diagnostic plot: {plot_path}")


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--only", default="all", choices=["all", "smoke", "diag"])
    parser.add_argument("--filter", default="")
    parser.add_argument("--reanalyze", action="store_true", help="Verify and re-aggregate matching JSONs for the selected cases")
    parser.add_argument("--jobs", type=int, default=4)
    args = parser.parse_args()

    CFG_DIR.mkdir(parents=True, exist_ok=True)
    OUT_DIR.mkdir(parents=True, exist_ok=True)

    all_cases = build_all_cases()
    cases = list(all_cases)
    if args.only == "smoke":
        cases = [c for c in cases if c[1] == "smoke"]
    elif args.only == "diag":
        cases = [c for c in cases if c[1] != "smoke"]
    if args.filter:
        cases = [c for c in cases if args.filter in c[0]]

    if not cases:
        raise SystemExit("No matching Stage 1 cases")
    report_dir = OUT_DIR if len(cases) == len(all_cases) else OUT_DIR / "filtered"
    report_dir.mkdir(parents=True, exist_ok=True)
    def run_case(case):
        name, group, cfg = case
        cfg_path = CFG_DIR / f"{name}.json"
        path = OUT_DIR / f"{name}.json"
        cfg_path.write_text(json.dumps(cfg, indent=2)+"\n")
        print(f"[RUN] {name}", flush=True)
        res = subprocess.run([str(BIN),str(cfg_path)],cwd=ROOT,capture_output=True,text=True)
        if res.returncode:
            raise RuntimeError(f"{name}: {res.stdout[-500:]} {res.stderr[-1000:]}")
        row, _ = analyze_result(name,group,path,cfg)
        print(f"[PASS] {name}: wire={row['uet_mean_gbps']} payload={row['uet_goodput_gbps']} "
              f"trim={row['sw_trim_pkts']} forced={row['lb_switch_total']}", flush=True)
    if not args.reanalyze:
        with concurrent.futures.ThreadPoolExecutor(max_workers=args.jobs) as pool:
            list(pool.map(run_case,cases))

    rows = []
    ts_rows = []
    for name, grp, cfg in cases:
        out_path = OUT_DIR / f"{name}.json"
        if not out_path.exists():
            raise FileNotFoundError(out_path)
        row, ts = analyze_result(name, grp, out_path, cfg)
        rows.append(row)
        for pt in ts:
            t_ms = (pt["timeNs"] - 100_000_000) / 1e6
            if t_ms < -0.1:
                continue
            u_g = pt["roceRxBps"] / 1e9
            tc_g = pt["tcpRxBps"] / 1e9
            ts_rows.append({
                "case": name,
                "group": grp,
                "time_ms": round(t_ms, 4),
                "uet_gbps": round(u_g, 2),
                "uet_goodput_gbps": round(pt["uetDeliveredBytes"]*8/pt["windowNs"], 4),
                "trim_wire_gbps": round(pt["uetTrimWireBytes"]*8/pt["windowNs"], 4),
                "dup_payload_gbps": round(pt["uetDupBytes"]*8/pt["windowNs"], 4),
                "tcp_gbps": round(tc_g, 2),
                "tot_gbps": round(u_g + tc_g, 2),
            })

    if rows:
        sum_csv = report_dir / "stage1_summary.csv"
        with open(sum_csv, "w", newline="") as f:
            w = csv.DictWriter(f, fieldnames=list(rows[0].keys()))
            w.writeheader()
            w.writerows(rows)
        print(f"\nSaved summary CSV: {sum_csv} ({len(rows)} cases)")

    if ts_rows:
        ts_csv = report_dir / "stage1_timeseries.csv"
        with open(ts_csv, "w", newline="") as f:
            w = csv.DictWriter(f, fieldnames=list(ts_rows[0].keys()))
            w.writeheader()
            w.writerows(ts_rows)
        print(f"Saved timeseries CSV: {ts_csv}")
        if report_dir == OUT_DIR:
            generate_plots(rows, ts_rows)


if __name__ == "__main__":
    main()
