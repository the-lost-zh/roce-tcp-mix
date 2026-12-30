#!/usr/bin/env python3
"""
CoRCCC Stage 0 - Unified Experiment Harness, Metrics CSV Exporter, and Plotter.

Supports contract-aligned scenario parameters without modifying Jakiro DHTB / RoCEv2 / TCP core algorithms:
  - Link rates: 100Gbps (regression), 800Gbps, 1.6Tbps (1600Gbps)
  - MTU: 256B / 512B / 1KB (1024) / 2KB (2048) / 4KB (4096)
  - Dual queue modes:
      * mode1: separated queues (RoCEv2 prio 3 lossless + PFC, TCP prio 0 lossy)
      * mode2: shared lossy queue (RoCEv2 + TCP both prio 0, PFC disabled)
  - TCP CC: TcpCubic (with optional RFC 3168 ECN on/off) and TcpBbr (zero host-code mods)
  - Workloads:
      * steady: flow-count-ratio fairness (e.g. 1:1, 10:10, 10:100, 1:1000, 1000:1)
      * mixed:  long-short CDF flows (WebSearch, Facebook CacheFollower, or custom CDF)
      * incast: multi-sender mixed RDMA + TCP Incast (star17.txt, up to 16 senders -> 1 RX)

Outputs:
  - <out-dir>/summary.csv
  - <out-dir>/throughput_timeseries.csv   (10-100 us granularity)
  - <out-dir>/fct_buckets.csv             (<10KB, 10-100KB, 100KB-1MB, >1MB, ALL)
  - <out-dir>/plots/*.png
"""

import argparse
import concurrent.futures
import csv
import json
import math
import statistics
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
SIM_BIN = ROOT / "build/scratch/ns3.40-rdma-simulator"
REF_CFG_DIR = ROOT / "config/stage0-corccc"

CDF_ALIASES = {
    "websearch": "config/trace/WebSearch_distribution.txt",
    "cache": "config/trace/Facebook_CacheFollowerDist_IntraCluster.txt",
    "webserver": "config/trace/Facebook_WebServerDist_IntraCluster.txt",
    "alistorage": "config/trace/AliStorage2019.txt",
    "hadoop": "config/trace/FbHdp_distribution.txt",
}

FCT_BUCKETS = [
    ("<10KB", 0, 10 * 1024),
    ("10-100KB", 10 * 1024, 100 * 1024),
    ("100KB-1MB", 100 * 1024, 1024 * 1024),
    (">1MB", 1024 * 1024, 1 << 62),
]


def parse_rate_bps(rate_str: str) -> int:
    s = rate_str.strip()
    if s.endswith("Tbps") or s.endswith("Tb/s"):
        return int(round(float(s[:-4]) * 1e12))
    if s.endswith("Gbps") or s.endswith("Gb/s"):
        return int(round(float(s[:-4]) * 1e9))
    if s.endswith("Mbps") or s.endswith("Mb/s"):
        return int(round(float(s[:-4]) * 1e6))
    if s.endswith("bps"):
        return int(round(float(s[:-3])))
    return int(round(float(s)))


def format_ns3_rate(bps: int) -> str:
    """Format DataRate safely for NS-3 Config::SetDefault (max unit Gbps)."""
    if bps % 1_000_000_000 == 0:
        return f"{bps // 1_000_000_000}Gbps"
    if bps % 1_000_000 == 0:
        return f"{bps // 1_000_000}Mbps"
    return f"{bps}bps"


def parse_mtu(mtu_arg) -> int:
    s = str(mtu_arg).strip().upper()
    mapping = {
        "256": 256, "256B": 256,
        "512": 512, "512B": 512,
        "1024": 1024, "1KB": 1024, "1K": 1024,
        "2048": 2048, "2KB": 2048, "2K": 2048,
        "4096": 4096, "4KB": 4096, "4K": 4096,
    }
    if s not in mapping:
        raise ValueError(f"Unsupported MTU '{mtu_arg}'; expected 256B/512B/1KB/2KB/4KB")
    return mapping[s]


def compute_switch_buffer_bytes(num_ports: int, rate_bps: int, link_delay_us: float,
                                num_lossless_q: int, target_shared_bytes: int,
                                reserve_bytes: int = 65536, num_q_per_port: int = 8, rx_rate_bps=None) -> int:
    """
    Match DcbFcHelper's shared buffer formula so Mode 1 & Mode 2 get identical shared pool sizes
    without triggering ExclusiveBuffer > BufferSize assertions.
    """
    def headroom(rate):
        return int(3.0 * rate * (link_delay_us * 1e-6) / 8.0)
    total_headroom = (num_ports - 1) * headroom(rate_bps) + headroom(rx_rate_bps or rate_bps)
    # Net exclusive buffer subtracted by GetSharedSize() after DcbFcHelper's compensation:
    # num_ports * (num_q_per_port * reserve_bytes + num_lossless_q * headroom)
    net_exclusive = num_ports * num_q_per_port * reserve_bytes + num_lossless_q * total_headroom
    return int(net_exclusive + target_shared_bytes)


def build_config(
    *,
    name: str,
    rate: str = "800Gbps",
    vm_bw: str = None,
    rx_link_rate: str = "same",
    link_delay_us: float = 2.0,
    mtu: int = 4096,
    queue_mode: str = "mode1",
    tcp_cc: str = "cubic",
    tcp_ecn: str = "off",
    workload: str = "steady",
    ratio: str = "10:100",
    weights: str = "0.6:0.4",
    cdf: str = "websearch",
    load: float = 0.85,
    incast_senders: int = 16,
    incast_size_bytes: int = 524288,
    sample_interval: str = "50us",
    duration_ms: float = None,
    seed: int = 42,
    dt_shift: int = None,
    shared_pool_mb: float = None,
    root_burst_bytes: int = None,
    leaf_burst_bytes: int = None,
    matched_ecn: bool = False,
    result_file: str = None,
) -> dict:
    rate_bps = parse_rate_bps(rate)
    vm_bw_bps = parse_rate_bps(vm_bw) if vm_bw else rate_bps
    if rx_link_rate == "same":
        rx_link_bps = rate_bps
    elif rx_link_rate == "2x":
        rx_link_bps = rate_bps * 2
    else:
        rx_link_bps = parse_rate_bps(rx_link_rate)

    w_roce, w_tcp = [float(x) for x in weights.split(":")]
    w_sum = w_roce + w_tcp
    w_roce, w_tcp = w_roce / w_sum, w_tcp / w_sum

    mtu_val = parse_mtu(mtu)
    # RoCEv2 payload PMTU = mtu_val; TCP MSS = mtu_val - 40 (L3 <= mtu_val); outer VxLAN headroom = +160B
    roce_mss = mtu_val
    tcp_mss = max(128, mtu_val - 40)
    outer_mtu = mtu_val + 160

    # Scale defaults proportionally to line rate (100G reference -> 800G / 1.6T)
    scale = max(1.0, rate_bps / 100e9)
    base_rtt_s = 4.0 * link_delay_us * 1e-6  # 2-hop RTT
    bdp_bytes = int(vm_bw_bps * base_rtt_s / 8.0)

    if root_burst_bytes is None:
        # Reference: 256 KiB @ 100G; scale reasonably with BDP (~0.5 * BDP, min 256 KiB)
        root_burst_bytes = max(262144, int(round(0.5 * bdp_bytes / 4096.0) * 4096))
    if leaf_burst_bytes is None:
        leaf_burst_bytes = max(65536, root_burst_bytes // 4)

    if duration_ms is None:
        if workload == "incast":
            duration_ms = 6.0 if rate_bps >= 400e9 else 15.0
        elif rate_bps >= 1_200_000_000_000:
            duration_ms = 5.0
        elif rate_bps >= 400_000_000_000:
            duration_ms = 2.0 if mtu_val <= 512 else 10.0
        else:
            duration_ms = 30.0

    start_s = 0.100
    stop_s = start_s + duration_ms / 1000.0
    # Add short drain tail for mixed/incast so late short flows complete cleanly
    sim_stop_s = stop_s + (0.004 if workload in ("mixed", "incast") else 0.0)

    is_mode1 = (queue_mode.lower() == "mode1")
    roce_prio = 3 if is_mode1 else 0
    tcp_prio = 0
    fc_enabled = is_mode1
    enable_vec = 72 if is_mode1 else 0
    num_lossless = 2 if is_mode1 else 0

    # Topology selection
    if workload == "incast":
        if rx_link_bps != rate_bps:
            raise ValueError("star17 uses one link class; incast requires same RX rate")
        topo_file = "config/topo/star17.txt"
        num_sw_ports = 17
        rx_node = 16
        n_senders = min(max(2, incast_senders), 16)
        n_roce_senders = max(1, n_senders // 2)
        n_tcp_senders = max(1, n_senders - n_roce_senders)
    else:
        topo_file = "config/topo/jakiro-3host.txt"
        num_sw_ports = 3
        rx_node = 2

    # Switch MMU & ECN thresholds scaled cleanly to rate & topology
    if shared_pool_mb is None:
        if workload == "incast":
            shared_pool_mb = max(4.0, 2.0 * scale)  # e.g. 16 MiB @ 800G shared across 17 ports
        else:
            shared_pool_mb = max(4.0, 1.0 * scale)  # e.g. 8 MiB @ 800G across 3 ports
    if dt_shift is None:
        dt_shift = 3 if workload == "incast" else 2  # ~2 MiB per active queue @ 800G

    reserve_bytes = 65536
    resume_offset = 49152
    sw_buffer_bytes = compute_switch_buffer_bytes(
        num_ports=num_sw_ports,
        rate_bps=rate_bps, rx_rate_bps=rx_link_bps,
        link_delay_us=link_delay_us,
        num_lossless_q=num_lossless,
        target_shared_bytes=int(shared_pool_mb * 1024 * 1024),
        reserve_bytes=reserve_bytes,
    )
    ecn_kmin = int(400 * 1024 * min(scale, 4.0))  # 400KiB @ 100G -> 1.6MiB @ 800G
    ecn_kmax = int(ecn_kmin * 3)
    if not is_mode1 or matched_ecn:
        # In Mode 2 shared lossy queue, keep ECN threshold below shared drop threshold
        ecn_kmin = max(256 * 1024, int(shared_pool_mb * 1024 * 1024) >> (dt_shift + 2))
        ecn_kmax = ecn_kmin * 3

    # TCP stack defaults (ZERO host-source changes)
    sock_type = "ns3::TcpBbr" if tcp_cc.lower() == "bbr" else "ns3::TcpCubic"
    use_ecn_str = "On" if tcp_ecn.lower() == "on" else "Off"
    max_pacing_bps = max(rate_bps, rx_link_bps) * 2

    default_cfg = {
        "TcpL4Protocol": {
            "SocketType": sock_type,
        },
        "TcpSocket": {
            "DelAckCount": 1,
            "InitialCwnd": 10,
            "SndBufSize": 67108864,
            "RcvBufSize": 67108864,
            "SegmentSize": tcp_mss,
            "ConnTimeout": "200us",
            "ConnCount": 100,
            "DataRetries": 100,
        },
        "TcpSocketBase": {
            "Timestamp": False,
            "MinRto": "200us",
            "ClockGranularity": "1us",
            "UseEcn": use_ecn_str,
        },
        "TcpSocketState": {
            "EnablePacing": (tcp_cc.lower() == "bbr"),
            "MaxPacingRate": format_ns3_rate(max_pacing_bps),
        },
        "RoCEv2Socket": {
            "RetxMode": "GBN",
            "CNPInterval": "10us",
            "Rto": "400us",
        },
        "RoCEv2Dcqcn": {
            "RateAIRatio": 0.0005,
            "HraiRatio": 0.002,
            "BytesThreshold": max(262144, int(262144 * min(scale, 4.0))),
            "AlphaTimerDelay": "50us",
            "RateTimerDelay": "50us",
        },
        "RoCEv2SocketState": {
            "MinRateRatio": 0.001,
        },
    }

    # Build vNICs & Applications
    vnics = []
    apps = []
    vni = 1001

    if workload == "incast":
        for h in range(17):
            vip = f"172.16.10.{h + 1}"
            vnics.append({
                "name": f"VM{h + 1}" if h < rx_node else "VM_RX",
                "hostNode": h,
                "vni": vni,
                "vip": vip,
                "bw": format_ns3_rate(vm_bw_bps) if h == rx_node else rate,
                "roceWeight": w_roce,
                "tcpWeight": w_tcp,
            })
        rx_vip = f"172.16.10.{rx_node + 1}"
        # 1) Incast RoCEv2 senders (hosts 0 .. n_roce_senders-1) launching simultaneously
        for h in range(n_roce_senders):
            apps.append({
                "appType": "ns3::DcbTrafficGenApplication",
                "nodes": f"[{h}]",
                "protocolGroup": "RoCEv2",
                "applicationConfig": {
                    "CongestionType": "ns3::RoCEv2Dcqcn",
                    "SendEnabled": True,
                    "ReceiveEnabled": False,
                    "FlowPriority": roce_prio,
                    "TrafficPattern": "SendOnce",
                    "ConcurrentFlows": 2,
                    "IncastFlowInterval": "0us",
                    "CustomMss": roce_mss,
                    "TrafficSizeBytes": incast_size_bytes,
                    "TrafficLoad": 0.0,
                    "DestFixed": True,
                    "DestinationNode": rx_node,
                    "LocalVip": f"172.16.10.{h + 1}",
                    "DestVip": rx_vip,
                },
                "startTime": f"{start_s:.4f}s",
                "stopTime": f"{stop_s:.4f}s",
            })
        # 2) Incast TCP senders (hosts n_roce_senders .. n_roce_senders + n_tcp_senders - 1)
        for h in range(n_roce_senders, n_roce_senders + n_tcp_senders):
            apps.append({
                "appType": "ns3::DcbTrafficGenApplication",
                "nodes": f"[{h}]",
                "protocolGroup": "TCP",
                "applicationConfig": {
                    "SendEnabled": True,
                    "ReceiveEnabled": False,
                    "EcnEnabled": False,
                    "FlowPriority": tcp_prio,
                    "TrafficPattern": "SendOnce",
                    "ConcurrentFlows": 2,
                    "IncastFlowInterval": "0us",
                    "CustomMss": tcp_mss,
                    "TrafficSizeBytes": incast_size_bytes,
                    "TrafficLoad": 0.0,
                    "DestFixed": True,
                    "DestinationNode": rx_node,
                    "LocalVip": f"172.16.10.{h + 1}",
                    "DestVip": rx_vip,
                    "TcpDstPort": 201,
                },
                "startTime": f"{start_s:.4f}s",
                "stopTime": f"{stop_s:.4f}s",
            })
        # 3) Receivers on host 16
        apps.append({
            "appType": "ns3::DcbTrafficGenApplication",
            "nodes": f"[{rx_node}]",
            "protocolGroup": "TCP",
            "applicationConfig": {
                "SendEnabled": False,
                "EcnEnabled": False,
                "LocalVip": rx_vip,
                "TcpDstPort": 201,
            },
            "startTime": "0.099s",
        })
        apps.append({
            "appType": "ns3::DcbTrafficGenApplication",
            "nodes": f"[{rx_node}]",
            "protocolGroup": "RoCEv2",
            "applicationConfig": {
                "SendEnabled": False,
                "RecvPriority": roce_prio,
                "LocalVip": rx_vip,
            },
            "startTime": "0.099s",
        })
        link_cfg = [
            {"links": "0", "rate": rate, "delay": f"{link_delay_us:g}us"},
        ]
    else:
        # 3-host topology: Host 0 (TCP), Host 1 (RoCEv2), Host 2 (RX VM3)
        vnics = [
            {"name": "VM1", "hostNode": 0, "vni": vni, "vip": "172.16.1.1", "bw": rate,
             "roceWeight": w_roce, "tcpWeight": w_tcp},
            {"name": "VM2", "hostNode": 1, "vni": vni, "vip": "172.16.1.2", "bw": rate,
             "roceWeight": w_roce, "tcpWeight": w_tcp},
            {"name": "VM3", "hostNode": 2, "vni": vni, "vip": "172.16.1.3", "bw": format_ns3_rate(vm_bw_bps),
             "roceWeight": w_roce, "tcpWeight": w_tcp},
        ]
        link_cfg = [
            {"links": "0", "rate": rate, "delay": f"{link_delay_us:g}us"},
            {"links": "1", "rate": format_ns3_rate(rx_link_bps), "delay": f"{link_delay_us:g}us"},
        ]

        if workload == "steady":
            n_roce, n_tcp = [int(x) for x in ratio.split(":")]
            # Size offered traffic by link rate, independent of the RX cap.
            est_total_bytes = int(rate_bps * (duration_ms / 1000.0) / 8.0 * 1.6)
            roce_flow_bytes = max(4_000_000, min(2_000_000_000, est_total_bytes // max(1, min(n_roce, 20))))
            tcp_flow_bytes = max(4_000_000, min(2_000_000_000, est_total_bytes // max(1, min(n_tcp, 20))))
            apps.append({
                "appType": "ns3::DcbTrafficGenApplication",
                "nodes": "[0]",
                "protocolGroup": "TCP",
                "applicationConfig": {
                    "SendEnabled": True,
                    "ReceiveEnabled": False,
                    "EcnEnabled": False,
                    "FlowPriority": tcp_prio,
                    "TrafficPattern": "SendOnce",
                    "ConcurrentFlows": n_tcp,
                    "CustomMss": tcp_mss,
                    "TrafficSizeBytes": tcp_flow_bytes,
                    "TrafficLoad": 0.0,
                    "DestFixed": True,
                    "DestinationNode": 2,
                    "LocalVip": "172.16.1.1",
                    "DestVip": "172.16.1.3",
                    "TcpDstPort": 201,
                },
                "startTime": f"{start_s:.4f}s",
                "stopTime": f"{stop_s:.4f}s",
            })
            apps.append({
                "appType": "ns3::DcbTrafficGenApplication",
                "nodes": "[1]",
                "protocolGroup": "RoCEv2",
                "applicationConfig": {
                    "CongestionType": "ns3::RoCEv2Dcqcn",
                    "SendEnabled": True,
                    "ReceiveEnabled": False,
                    "FlowPriority": roce_prio,
                    "TrafficPattern": "SendOnce",
                    "ConcurrentFlows": n_roce,
                    "CustomMss": roce_mss,
                    "TrafficSizeBytes": roce_flow_bytes,
                    "TrafficLoad": 0.0,
                    "DestFixed": True,
                    "DestinationNode": 2,
                    "LocalVip": "172.16.1.2",
                    "DestVip": "172.16.1.3",
                },
                "startTime": f"{start_s:.4f}s",
                "stopTime": f"{stop_s:.4f}s",
            })
        elif workload == "mixed":
            cdf_path = CDF_ALIASES.get(cdf.lower(), cdf)
            roce_load = max(0.05, load * w_roce)
            tcp_load = max(0.05, load * w_tcp)
            # Split offered load across Host 0 (TCP CDF) and Host 1 (RoCEv2 CDF), plus optional 2 background long flows
            apps.append({
                "appType": "ns3::DcbTrafficGenApplication",
                "nodes": "[0]",
                "protocolGroup": "TCP",
                "cdf": {"cdfFile": cdf_path, "avgSize": 0, "scaleFactor": 0},
                "applicationConfig": {
                    "SendEnabled": True,
                    "ReceiveEnabled": False,
                    "EcnEnabled": False,
                    "FlowPriority": tcp_prio,
                    "TrafficPattern": "CDF",
                    "CustomMss": tcp_mss,
                    "TrafficLoad": round(tcp_load, 4),
                    "DestFixed": True,
                    "DestinationNode": 2,
                    "LocalVip": "172.16.1.1",
                    "DestVip": "172.16.1.3",
                    "TcpDstPort": 201,
                },
                "startTime": f"{start_s:.4f}s",
                "stopTime": f"{stop_s:.4f}s",
            })
            apps.append({
                "appType": "ns3::DcbTrafficGenApplication",
                "nodes": "[1]",
                "protocolGroup": "RoCEv2",
                "cdf": {"cdfFile": cdf_path, "avgSize": 0, "scaleFactor": 0},
                "applicationConfig": {
                    "CongestionType": "ns3::RoCEv2Dcqcn",
                    "SendEnabled": True,
                    "ReceiveEnabled": False,
                    "FlowPriority": roce_prio,
                    "TrafficPattern": "CDF",
                    "CustomMss": roce_mss,
                    "TrafficLoad": round(roce_load, 4),
                    "DestFixed": True,
                    "DestinationNode": 2,
                    "LocalVip": "172.16.1.2",
                    "DestVip": "172.16.1.3",
                },
                "startTime": f"{start_s:.4f}s",
                "stopTime": f"{stop_s:.4f}s",
            })
            # Add 4 persistent long TCP + 4 persistent long RoCE flows to keep the shared link contended
            # while short/medium CDF flows traverse the same queue!
            bg_bytes = max(8_000_000, int(rate_bps * (duration_ms / 1000.0) / 8.0 * 0.35))
            apps.append({
                "appType": "ns3::DcbTrafficGenApplication",
                "nodes": "[0]",
                "protocolGroup": "TCP",
                "applicationConfig": {
                    "SendEnabled": True,
                    "ReceiveEnabled": False,
                    "EcnEnabled": False,
                    "FlowPriority": tcp_prio,
                    "TrafficPattern": "SendOnce",
                    "ConcurrentFlows": 4,
                    "CustomMss": tcp_mss,
                    "TrafficSizeBytes": bg_bytes,
                    "TrafficLoad": 0.0,
                    "DestFixed": True,
                    "DestinationNode": 2,
                    "LocalVip": "172.16.1.1",
                    "DestVip": "172.16.1.3",
                    "TcpDstPort": 201,
                },
                "startTime": f"{start_s:.4f}s",
                "stopTime": f"{stop_s:.4f}s",
            })
            apps.append({
                "appType": "ns3::DcbTrafficGenApplication",
                "nodes": "[1]",
                "protocolGroup": "RoCEv2",
                "applicationConfig": {
                    "CongestionType": "ns3::RoCEv2Dcqcn",
                    "SendEnabled": True,
                    "ReceiveEnabled": False,
                    "FlowPriority": roce_prio,
                    "TrafficPattern": "SendOnce",
                    "ConcurrentFlows": 4,
                    "CustomMss": roce_mss,
                    "TrafficSizeBytes": bg_bytes,
                    "TrafficLoad": 0.0,
                    "DestFixed": True,
                    "DestinationNode": 2,
                    "LocalVip": "172.16.1.2",
                    "DestVip": "172.16.1.3",
                },
                "startTime": f"{start_s:.4f}s",
                "stopTime": f"{stop_s:.4f}s",
            })
        else:
            raise ValueError(f"Unknown workload '{workload}'")

        apps.append({
            "appType": "ns3::DcbTrafficGenApplication",
            "nodes": "[2]",
            "protocolGroup": "TCP",
            "applicationConfig": {
                "SendEnabled": False,
                "EcnEnabled": False,
                "LocalVip": "172.16.1.3",
                "TcpDstPort": 201,
            },
            "startTime": "0.099s",
        })
        apps.append({
            "appType": "ns3::DcbTrafficGenApplication",
            "nodes": "[2]",
            "protocolGroup": "RoCEv2",
            "applicationConfig": {
                "SendEnabled": False,
                "RecvPriority": roce_prio,
                "LocalVip": "172.16.1.3",
            },
            "startTime": "0.099s",
        })

    cfg = {
        "inputFile": {"topo": topo_file},
        "outputFile": {"resultFile": result_file or f"output/stage0-baseline/{name}.json"},
        "runtimeConfig": {
            "seed": seed,
            "runningTime": f"{(sim_stop_s - start_s):.4f}s",
            "stopTime": f"{sim_stop_s:.4f}s",
        },
        "defaultConfig": default_cfg,
        "globalConfig": {
            "detailedSenderStats": False,
            "detailedRetxStats": False,
            "detailedQlengthStats": False,
            "qlengthRecordInterval": "10us",
            "detailedThroughputStats": False,
            "deviceThroughputRecordInterval": "10us",
        },
        "jakiroConfig": {
            "enabled": True,
            "enableM1Vxlan": True,
            "enableM2Dhtb": True,
            "enableM3Rcft": False,
            "enableM4SgNft": False,
            "preserveSwitchEcnConfig": True,
            "meterMode": "DHTB",
            "dhtbRootBurstBytes": root_burst_bytes,
            "dhtbMinLeafBurstBytes": leaf_burst_bytes,
            "mtu": outer_mtu,
            "defaultVni": vni,
            "sampleInterval": sample_interval,
            "vnics": vnics,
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
                        "EnableIngressControl": fc_enabled,
                        "EnableEgressControl": fc_enabled,
                        "EnableVec": enable_vec,
                    },
                    "outerQueueDisc": "ns3::PausableQueueDisc",
                    "outerQueueDiscConfig": {"FcEnabled": fc_enabled},
                    "innerQueueDisc": "ns3::FifoQueueDiscEcn",
                    "innerQueueDiscConfig": {"MaxSize": "64MiB"},
                },
                {
                    "nodes": "switch",
                    "bufferSize": f"{sw_buffer_bytes}B",
                    "sharedPoolBytes": int(shared_pool_mb * 1024 * 1024),
                    "bufferPerPort": "0B",
                    "numQueuePerPort": 8,
                    "numLosslessQueue": num_lossless,
                    "trafficControlLayer": "ns3::DcbTrafficControl",
                    "trafficControlLayerConfig": {},
                    "flowControlPort": "ns3::DcbPfcPort",
                    "flowControlPortConfig": {
                        "EnableIngressControl": fc_enabled,
                        "EnableEgressControl": fc_enabled,
                        "EnableVec": enable_vec,
                    },
                    "flowControlMmuQueue": "ns3::DcbPfcMmuQueue",
                    "flowControlMmuQueueConfig": {
                        "ReserveSize": f"{reserve_bytes}B",
                        "ResumeOffset": f"{resume_offset}B",
                        "IsDynamicThreshold": True,
                        "DtShift": dt_shift,
                    },
                    "outerQueueDisc": "ns3::PausableQueueDisc",
                    "outerQueueDiscConfig": {"FcEnabled": fc_enabled},
                    "innerQueueDisc": "ns3::FifoQueueDiscEcn",
                    "innerQueueDiscConfig": {
                        "MaxSize": "64MiB",
                        "EcnKMin": f"{ecn_kmin}B",
                        "EcnKMax": f"{ecn_kmax}B",
                        "EcnPMax": 0.2,
                    },
                },
            ],
            "linkConfig": link_cfg,
        },
        "applicationConfig": apps,
    }
    return cfg


def quantile(vals, q):
    if not vals:
        return 0.0
    s = sorted(vals)
    idx = (len(s) - 1) * q
    lo = int(idx)
    hi = min(len(s) - 1, lo + 1)
    frac = idx - lo
    return s[lo] * (1.0 - frac) + s[hi] * frac


def extract_metrics(name: str, meta: dict, doc: dict):
    expected_config = build_config(result_file=doc["config"]["outputFile"]["resultFile"], **meta)
    if doc["config"] != expected_config:
        raise ValueError(f"{name}: result configuration differs from requested case")
    ov = doc["overallStatistics"]
    js = doc["jakiroStatistics"]
    vnics = js["vnics"]
    cfg_vnics = {vc["name"]: parse_rate_bps(vc.get("bw", "0bps")) / 1e9
                 for vc in doc.get("config", {}).get("jakiroConfig", {}).get("vnics", [])}
    receiver = expected_config["jakiroConfig"]["vnics"][-1]["name"]
    rx_vnic = next((v for v in vnics if v["name"] == receiver), None)
    if not rx_vnic or not rx_vnic["throughputSeries"] or not ov["flowCount"]:
        raise ValueError(f"{name}: missing receiver samples or flows")

    ts_rows = []
    roce_rates, tcp_rates, tot_rates, overshoots = [], [], [], []
    bw_ceil_gbps = cfg_vnics.get(rx_vnic["name"], parse_rate_bps(meta.get("vm_bw") or meta.get("rate", "0bps")) / 1e9) if rx_vnic else 0.0
    t0_ns = 100_000_000
    duration_us = (meta.get("duration_ms") or
                   (float(expected_config["applicationConfig"][0]["stopTime"].rstrip("s")) - 0.1)
                   * 1000) * 1000.0
    steady_lo_us = duration_us * 0.25
    steady_hi_us = duration_us * 0.98

    for v in vnics:
        v_ceil = cfg_vnics.get(v["name"], bw_ceil_gbps)
        for s in v.get("throughputSeries", []):
            if s["timeNs"] <= t0_ns:
                continue
            t_us = (s["timeNs"] - t0_ns) / 1000.0
            r_g = s["roceRxBps"] / 1e9
            t_g = s["tcpRxBps"] / 1e9
            tot_g = r_g + t_g
            over_g = max(0.0, tot_g - v_ceil)
            ts_rows.append({
                "scenario": name,
                "vm": v["name"],
                "host": v["hostNode"],
                "time_us": round(t_us, 2),
                "window_us": round(s["windowNs"] / 1000.0, 2),
                "roce_rx_gbps": round(r_g, 4),
                "tcp_rx_gbps": round(t_g, 4),
                "total_rx_gbps": round(tot_g, 4),
                "bw_ceiling_gbps": round(v_ceil, 4),
                "overshoot_gbps": round(over_g, 4),
                "roce_tx_gbps": round(s["roceTxBps"] / 1e9, 4),
                "tcp_tx_gbps": round(s["tcpTxBps"] / 1e9, 4),
            })
            if rx_vnic and v["name"] == rx_vnic["name"]:
                overshoots.append(over_g)
                if meta.get("workload") == "incast":
                    if tot_g > 1.0:
                        roce_rates.append(r_g)
                        tcp_rates.append(t_g)
                        tot_rates.append(tot_g)
                elif steady_lo_us <= t_us <= steady_hi_us:
                    roce_rates.append(r_g)
                    tcp_rates.append(t_g)
                    tot_rates.append(tot_g)

    # FCT buckets per protocol
    flows = doc["flowStatistics"]
    if len(flows) != ov["flowCount"] or not tot_rates and not ts_rows:
        raise ValueError(f"{name}: incomplete flow or sample data")
    fct_rows = []
    short_p99_all = None
    all_avg_fct = None
    for proto in ["RoCEv2", "TCP", "ALL"]:
        p_flows = flows if proto == "ALL" else [f for f in flows if f.get("protocolGroup") == proto]
        for b_name, lo_b, hi_b in FCT_BUCKETS + [("ALL", 0, 1 << 62)]:
            b_flows = [f for f in p_flows if lo_b <= f.get("totalSizeBytes", 0) < hi_b]
            done = [f["fctNs"] / 1000.0 for f in b_flows if f.get("completed") and f.get("fctNs", 0) > 0]
            avg_u = statistics.mean(done) if done else 0.0
            p50_u = quantile(done, 0.50) if done else 0.0
            p99_u = quantile(done, 0.99) if done else 0.0
            p999_u = quantile(done, 0.999) if done else 0.0
            fct_rows.append({
                "scenario": name,
                "protocol": proto,
                "size_bucket": b_name,
                "flow_count": len(b_flows),
                "completed_count": len(done),
                "avg_fct_us": round(avg_u, 3) if done else None,
                "p50_fct_us": round(p50_u, 3) if done else None,
                "p99_fct_us": round(p99_u, 3) if done else None,
                "p999_fct_us": round(p999_u, 3) if done else None,
            })
            if proto == "ALL" and b_name == "<10KB":
                short_p99_all = p99_u if done else None
            if proto == "ALL" and b_name == "ALL":
                all_avg_fct = avg_u if done else None

    # Fallback if steady window had no samples (e.g. very short incast)
    if not tot_rates and rx_vnic:
        for row in ts_rows:
            if row["vm"] == rx_vnic["name"] and row["total_rx_gbps"] > 0:
                roce_rates.append(row["roce_rx_gbps"])
                tcp_rates.append(row["tcp_rx_gbps"])
                tot_rates.append(row["total_rx_gbps"])

    peak_rx = max((r["total_rx_gbps"] for r in ts_rows if rx_vnic and r["vm"] == rx_vnic["name"]), default=0.0)
    max_over = max(overshoots, default=0.0)
    sum_js = js.get("summary", {})
    pools = ov["switchSharedPoolsBytes"]
    default_mb = max(4, (2 if meta.get("workload") == "incast" else 1) *
                     max(1,parse_rate_bps(meta.get("rate", "800Gbps"))/1e11))
    budget = int((meta.get("shared_pool_mb") or default_mb)*1024*1024)
    if pools != [budget]:
        raise ValueError(f"{name}: switch shared pool {pools}, expected {budget}")
    if meta.get("workload") == "incast":
        senders = [a["applicationConfig"] for a in doc["config"]["applicationConfig"]
                   if a["applicationConfig"]["SendEnabled"]]
        expected = sum(a["ConcurrentFlows"] for a in senders)
        offered = sum(a["ConcurrentFlows"] * a["TrafficSizeBytes"] for a in senders)
        if not expected or len(flows) != expected or ov["offeredPayloadBytes"] != offered:
            raise ValueError(f"{name}: missing incast senders or wrong offered bytes")
        if any(not fl["completed"] or
                            fl["totalSizeBytes"] != fl["acknowledgedPayloadBytes"] for fl in flows):
            raise ValueError(f"{name}: incast did not finish or bytes lost")
        if not (ov["offeredPayloadBytes"] == ov["firstSentPayloadBytes"] == ov["acknowledgedPayloadBytes"]):
            raise ValueError(f"{name}: incast byte conservation failed")
    summary_row = {
        "scenario": name,
        "shared_pool_bytes": pools[0],
        "rate": meta.get("rate", ""),
        "vm_bw": meta.get("vm_bw") or meta.get("rate", ""),
        "rx_link_rate": meta.get("rx_link_rate", "same"),
        "mtu": meta.get("mtu", 4096),
        "queue_mode": meta.get("queue_mode", "mode1"),
        "tcp_cc": meta.get("tcp_cc", "cubic"),
        "tcp_ecn": meta.get("tcp_ecn", "off"),
        "workload": meta.get("workload", "steady"),
        "ratio": meta.get("ratio", ""),
        "roce_mean_gbps": round(statistics.mean(roce_rates), 2) if roce_rates else 0.0,
        "tcp_mean_gbps": round(statistics.mean(tcp_rates), 2) if tcp_rates else 0.0,
        "total_mean_gbps": round(statistics.mean(tot_rates), 2) if tot_rates else 0.0,
        "bw_ceiling_gbps": round(bw_ceil_gbps, 2),
        "peak_rx_gbps": round(peak_rx, 2),
        "max_overshoot_gbps": round(max_over, 2),
        "max_overshoot_pct": round((max_over / bw_ceil_gbps * 100.0) if bw_ceil_gbps > 0 else 0.0, 2),
        "switch_max_q_bytes": ov["maxSwitchQueueBytes"],
        "pfc_pause_count": ov["totalPfcPauseCount"],
        "pfc_pause_duration_us": round(ov["totalPfcPauseDurationNs"] / 1000.0, 2),
        "switch_drop_pkts": ov["totalSwitchDropPkts"],
        "switch_drop_bytes": ov["totalSwitchDropBytes"],
        "qos_drop_pkts": rx_vnic.get("qosDropPkts", 0) if rx_vnic else sum_js.get("qosDropPkts", 0),
        "qos_ecn_marks": rx_vnic.get("qosEcnMarkPkts", 0) if rx_vnic else sum_js.get("qosEcnMarkPkts", 0),
        "retx_pkts": ov["retransmittedPayloadPackets"],
        "retx_bytes": ov["retransmittedPayloadBytes"],
        "first_sent_bytes": ov["firstSentPayloadBytes"],
        "acked_bytes": ov["acknowledgedPayloadBytes"],
        "completed_flows": ov["completedFlowCount"],
        "total_flows": ov["flowCount"],
        "short_lt10k_p99_us": round(short_p99_all, 2) if short_p99_all is not None else None,
        "all_avg_fct_us": round(all_avg_fct, 2) if all_avg_fct is not None else None,
    }
    return summary_row, ts_rows, fct_rows


def write_csv(path: Path, rows: list):
    if not rows:
        return
    path.parent.mkdir(parents=True, exist_ok=True)
    with path.open("w", newline="", encoding="utf-8") as f:
        w = csv.DictWriter(f, fieldnames=list(rows[0].keys()))
        w.writeheader()
        w.writerows(rows)


def run_scenario(spec: dict, out_dir: Path):
    name = spec["name"]
    cfg_dir = out_dir / "configs"
    raw_dir = out_dir / "raw"
    cfg_dir.mkdir(parents=True, exist_ok=True)
    raw_dir.mkdir(parents=True, exist_ok=True)
    res_path = raw_dir / f"{name}.json"
    cfg = build_config(result_file=str(res_path), **spec)
    cfg_path = cfg_dir / f"{name}.json"
    cfg_path.write_text(json.dumps(cfg, indent=2), encoding="utf-8")
    proc = subprocess.run(
        [str(SIM_BIN), str(cfg_path)],
        cwd=str(ROOT),
        capture_output=True,
        text=True,
        check=True,
    )
    (raw_dir / f"{name}.log").write_text(proc.stdout + "\n" + proc.stderr, encoding="utf-8")
    doc = json.loads(res_path.read_text(encoding="utf-8"))
    return extract_metrics(name, spec, doc)


def stage0_800g_specs():
    cases = [
        # 1. VPC oversubscribed-NIC (rxLink=1600G, vm_bw=800G): exposes 800G DCQCN slow-convergence VM overshoot
        dict(name="800g_m1_cubic_steady_10_100", rate="800Gbps", vm_bw="800Gbps", rx_link_rate="2x",
             mtu=4096, queue_mode="mode1", tcp_cc="cubic", tcp_ecn="off", workload="steady",
             ratio="10:100", weights="0.6:0.4", sample_interval="50us", duration_ms=10.0),
        dict(name="800g_m1_bbr_steady_10_100", rate="800Gbps", vm_bw="800Gbps", rx_link_rate="2x",
             mtu=4096, queue_mode="mode1", tcp_cc="bbr", tcp_ecn="off", workload="steady",
             ratio="10:100", weights="0.6:0.4", sample_interval="50us", duration_ms=12.0),
        # 2. Congested 800G receiver port (rxLink=800G, shared_pool=8MiB, DtShift=2 -> ~2MiB/queue):
        #    Mode 1 (separate queues + PFC) vs Mode 2 (shared lossy queue, PFC OFF)
        dict(name="800g_m1_cubic_congested_10_100", rate="800Gbps", vm_bw="800Gbps", rx_link_rate="same",
             mtu=4096, queue_mode="mode1", tcp_cc="cubic", tcp_ecn="off", workload="steady",
             ratio="10:100", weights="0.6:0.4", sample_interval="50us", duration_ms=10.0,
             shared_pool_mb=8.0, dt_shift=2),
        dict(name="800g_m2_cubic_congested_10_100", rate="800Gbps", vm_bw="800Gbps", rx_link_rate="same",
             mtu=4096, queue_mode="mode2", tcp_cc="cubic", tcp_ecn="off", workload="steady",
             ratio="10:100", weights="0.6:0.4", sample_interval="50us", duration_ms=10.0,
             shared_pool_mb=8.0, dt_shift=2),
        dict(name="800g_m2_bbr_congested_10_100", rate="800Gbps", vm_bw="800Gbps", rx_link_rate="same",
             mtu=4096, queue_mode="mode2", tcp_cc="bbr", tcp_ecn="off", workload="steady",
             ratio="10:100", weights="0.6:0.4", sample_interval="50us", duration_ms=12.0,
             shared_pool_mb=8.0, dt_shift=2),
        dict(name="800g_m2_cubic_ecn_congested_10_100", rate="800Gbps", vm_bw="800Gbps", rx_link_rate="same",
             mtu=4096, queue_mode="mode2", tcp_cc="cubic", tcp_ecn="on", workload="steady",
             ratio="10:100", weights="0.6:0.4", sample_interval="50us", duration_ms=10.0,
             shared_pool_mb=8.0, dt_shift=2),
        # 3. Long-short mixed WebSearch CDF under Mode 1 (VPC 2x NIC & congested port) vs Mode 2 (4-bucket FCT baseline)
        dict(name="800g_m1_vpc2x_mixed_websearch", rate="800Gbps", vm_bw="800Gbps", rx_link_rate="2x",
             mtu=4096, queue_mode="mode1", tcp_cc="cubic", tcp_ecn="off", workload="mixed",
             cdf="websearch", load=0.85, weights="0.6:0.4", sample_interval="50us", duration_ms=10.0,
             shared_pool_mb=8.0, dt_shift=2),
        dict(name="800g_m1_cubic_mixed_websearch", rate="800Gbps", vm_bw="800Gbps", rx_link_rate="same",
             mtu=4096, queue_mode="mode1", tcp_cc="cubic", tcp_ecn="off", workload="mixed",
             cdf="websearch", load=0.85, weights="0.6:0.4", sample_interval="50us", duration_ms=10.0,
             shared_pool_mb=8.0, dt_shift=2),
        dict(name="800g_m2_cubic_mixed_websearch", rate="800Gbps", vm_bw="800Gbps", rx_link_rate="same",
             mtu=4096, queue_mode="mode2", tcp_cc="cubic", tcp_ecn="off", workload="mixed",
             cdf="websearch", load=0.85, weights="0.6:0.4", sample_interval="50us", duration_ms=10.0,
             shared_pool_mb=8.0, dt_shift=2),
        # 4. 16-to-1 Multi-sender Simultaneous Mixed Incast (8 RDMA + 8 TCP -> Host 16, 2MB/flow) under Mode 1 vs Mode 2
        dict(name="800g_m1_incast_16to1", rate="800Gbps", vm_bw="800Gbps", rx_link_rate="same",
             mtu=4096, queue_mode="mode1", tcp_cc="cubic", tcp_ecn="off", workload="incast",
             incast_senders=16, incast_size_bytes=2097152, weights="0.6:0.4", sample_interval="20us",
             duration_ms=4.0, shared_pool_mb=4.0, dt_shift=2),
        dict(name="800g_m2_incast_16to1", rate="800Gbps", vm_bw="800Gbps", rx_link_rate="same",
             mtu=4096, queue_mode="mode2", tcp_cc="cubic", tcp_ecn="off", workload="incast",
             incast_senders=16, incast_size_bytes=2097152, weights="0.6:0.4", sample_interval="20us",
             duration_ms=4.0, shared_pool_mb=4.0, dt_shift=2),
        # 5. Contract capability smoke: 1.6Tbps, 256B MTU, and 1:1000 extreme ratio
        dict(name="1600g_m1_cubic_steady_10_10", rate="1.6Tbps", vm_bw="1.6Tbps", rx_link_rate="2x",
             mtu=4096, queue_mode="mode1", tcp_cc="cubic", tcp_ecn="off", workload="steady",
             ratio="10:10", weights="0.6:0.4", sample_interval="50us", duration_ms=4.0),
        dict(name="800g_m1_cubic_mtu256_steady", rate="800Gbps", vm_bw="800Gbps", rx_link_rate="2x",
             mtu=256, queue_mode="mode1", tcp_cc="cubic", tcp_ecn="off", workload="steady",
             ratio="10:10", weights="0.6:0.4", sample_interval="50us", duration_ms=1.5),
        dict(name="800g_m1_cubic_ratio_1_1000", rate="800Gbps", vm_bw="800Gbps", rx_link_rate="2x",
             mtu=4096, queue_mode="mode1", tcp_cc="cubic", tcp_ecn="off", workload="steady",
             ratio="1:1000", weights="0.6:0.4", sample_interval="50us", duration_ms=6.0),
    ]
    # Keep burst capacities constant when varying the cap. Vary only the ECN
    # thresholds in the matched controls, without changing switch algorithms.
    for spec in list(cases):
        name = spec["name"]
        if name in ("800g_m1_cubic_congested_10_100","800g_m2_cubic_congested_10_100",
                    "800g_m2_bbr_congested_10_100","800g_m2_cubic_mixed_websearch"):
            cases.append(dict(spec, name=name+"_eta098", vm_bw="784Gbps",
                              root_burst_bytes=401408, leaf_burst_bytes=100352))
        if name in ("800g_m1_cubic_mixed_websearch","800g_m1_cubic_congested_10_100"):
            cases.append(dict(spec, name=name+"_matched", matched_ecn=True))
    # Paired runs must differ only in the RX cap and output path.
    original = {sp["name"]: sp for sp in cases}
    for sp in cases:
        if sp["name"].endswith("_eta098"):
            baseline = build_config(**original[sp["name"][:-len("_eta098")]])
            control = build_config(**sp)
            control["outputFile"] = baseline["outputFile"]
            control["jakiroConfig"]["vnics"][2]["bw"] = baseline["jakiroConfig"]["vnics"][2]["bw"]
            if control != baseline:
                raise ValueError(f"{sp['name']}: unexpected difference besides receiver rate")
    return cases


def generate_plots(out_dir: Path, summary_rows: list, ts_rows: list, fct_rows: list):
    try:
        import matplotlib
        matplotlib.use("Agg")
        import matplotlib.pyplot as plt
    except ImportError:
        print("[stage0_eval] matplotlib unavailable; skipping plot generation.")
        return

    plot_dir = out_dir / "plots"
    plot_dir.mkdir(parents=True, exist_ok=True)

    # Plot 1: VPC link vs matched congested Mode 1 / Mode 2, 50 us samples
    panel_names = [
        ("800g_m1_cubic_steady_10_100", "800G Mode 1 (VPC 2x NIC) - Cubic"),
        ("800g_m1_bbr_steady_10_100", "800G Mode 1 (VPC 2x NIC) - BBR"),
        ("800g_m1_cubic_congested_10_100_matched", "800G Mode 1 (Congested Port + PFC) - Cubic"),
        ("800g_m2_cubic_congested_10_100", "800G Mode 2 (Shared Lossy Queue) - Cubic"),
    ]
    avail = [p for p in panel_names if any(r["scenario"] == p[0] for r in ts_rows)]
    if avail:
        fig, axes = plt.subplots(2, 2, figsize=(13, 7.2), dpi=150)
        axes_flat = axes.ravel()
        for ax, (sc, title) in zip(axes_flat, avail):
            vm_name = "VM3"
            pts = [r for r in ts_rows if r["scenario"] == sc and r["vm"] == vm_name]
            xs = [r["time_us"] / 1000.0 for r in pts]
            rr = [r["roce_rx_gbps"] for r in pts]
            tr = [r["tcp_rx_gbps"] for r in pts]
            sr = [r["total_rx_gbps"] for r in pts]
            ax.plot(xs, sr, color="#80868b", lw=0.9, alpha=0.65, label="Total RX")
            ax.plot(xs, rr, color="#1a73e8", lw=1.4, label="RoCEv2 RX (target 480G)")
            ax.plot(xs, tr, color="#e37400", lw=1.3, ls="--", label="TCP RX (target 320G)")
            ax.axhline(800, color="#202124", lw=0.8, ls=":")
            ax.axhline(480, color="#1a73e8", lw=0.7, ls=":", alpha=0.6)
            ax.axhline(320, color="#e37400", lw=0.7, ls=":", alpha=0.6)
            ax.set_title(title, fontsize=10.5)
            ax.set_xlabel("Time (ms)")
            ax.set_ylabel("Throughput (Gbps)")
            ax.grid(True, alpha=0.3, ls="--")
            ax.legend(loc="upper right", fontsize=8)
        fig.suptitle("Stage 0 Baseline: 800Gbps Jakiro (DCQCN + Cubic/BBR) Mode 1 vs Mode 2 (50us granularity)", fontsize=12)
        fig.tight_layout()
        fig.savefig(plot_dir / "stage0_800g_throughput.png", bbox_inches="tight")
        plt.close(fig)

    # Plot 2: Mixed WebSearch FCT buckets (Mode 1 vs Mode 2) & Incast Mode 1 vs Mode 2 drops/retx/PFC
    m1_mix = [r for r in fct_rows if r["scenario"] == "800g_m1_cubic_mixed_websearch_matched" and r["protocol"] == "RoCEv2" and r["size_bucket"] != "ALL"]
    m2_mix = [r for r in fct_rows if r["scenario"] == "800g_m2_cubic_mixed_websearch" and r["protocol"] == "RoCEv2" and r["size_bucket"] != "ALL"]
    if m1_mix and m2_mix:
        fig, (ax0, ax1) = plt.subplots(1, 2, figsize=(12.5, 4.6), dpi=150)
        labels = [r["size_bucket"] for r in m1_mix]
        x = list(range(len(labels)))
        w = 0.36
        ax0.bar([i - w / 2 for i in x], [r["p99_fct_us"] if r["completed_count"] else float("nan") for r in m1_mix], width=w, color="#1a73e8", label="Mode 1 (PFC Lossless)")
        ax0.bar([i + w / 2 for i in x], [r["p99_fct_us"] if r["completed_count"] else float("nan") for r in m2_mix], width=w, color="#d93025", label="Mode 2 (Shared Lossy)")
        ax0.set_xticks(x)
        ax0.set_xticklabels(labels)
        ax0.set_ylabel("RoCEv2 P99 FCT (us)")
        ax0.set_title("800G Mixed WebSearch: RoCEv2 P99 FCT by Flow Size")
        ax0.set_yscale("log")
        ax0.grid(True, axis="y", alpha=0.3, ls="--")
        ax0.legend()

        # Right panel: Switch Drops & Retx across Mode 1 vs Mode 2 (Congested, Mixed, Incast)
        pairs = [
            ("Steady\n10:100", "800g_m1_cubic_congested_10_100_matched", "800g_m2_cubic_congested_10_100"),
            ("Mixed\nWebSearch", "800g_m1_cubic_mixed_websearch_matched", "800g_m2_cubic_mixed_websearch"),
            ("Incast\n16-to-1", "800g_m1_incast_16to1", "800g_m2_incast_16to1"),
        ]
        by_name = {r["scenario"]: r for r in summary_rows}
        pairs = [pair for pair in pairs if pair[1] in by_name and pair[2] in by_name]
        px = list(range(len(pairs)))
        m1_retx = [by_name.get(p[1], {}).get("retx_pkts", 0) + 1 for p in pairs]
        m2_retx = [by_name.get(p[2], {}).get("retx_pkts", 0) + 1 for p in pairs]
        ax1.bar([i - w / 2 for i in px], m1_retx, width=w, color="#1a73e8", label="Mode 1 Retx Pkts (+1)")
        ax1.bar([i + w / 2 for i in px], m2_retx, width=w, color="#d93025", label="Mode 2 Retx Pkts (+1)")
        ax1.set_xticks(px)
        ax1.set_xticklabels([p[0] for p in pairs])
        ax1.set_ylabel("Retransmitted Packets (log scale)")
        ax1.set_title("800G Mode 1 vs Mode 2: Retransmission Explosion")
        ax1.set_yscale("log")
        ax1.grid(True, axis="y", alpha=0.3, ls="--")
        ax1.legend()
        fig.tight_layout()
        fig.savefig(plot_dir / "stage0_800g_mode1_vs_mode2_degradation.png", bbox_inches="tight")
        plt.close(fig)


def print_summary_table(summary_rows: list):
    print("\n" + "=" * 142)
    print(
        f"{'Scenario':32s} | {'RoCE/TCP(G)':>13s} | {'Peak/Over%':>12s} | "
        f"{'SwQMax':>8s} | {'PFC(cnt/us)':>14s} | {'SwDrop':>7s} | {'QoSDrop':>7s} | {'RetxPkt':>8s} | {'<10K P99':>9s}"
    )
    print("-" * 142)
    for r in summary_rows:
        rt = f"{r['roce_mean_gbps']:5.1f}/{r['tcp_mean_gbps']:5.1f}"
        po = f"{r['peak_rx_gbps']:5.0f}/{r['max_overshoot_pct']:4.1f}%"
        qm = f"{r['switch_max_q_bytes']/1024.0:6.0f}KB"
        pf = f"{r['pfc_pause_count']:4d}/{r['pfc_pause_duration_us']:7.1f}"
        f99 = f"{r['short_lt10k_p99_us']:7.1f}us" if r["short_lt10k_p99_us"] is not None else "      -"
        print(
            f"{r['scenario']:32s} | {rt:>13s} | {po:>12s} | "
            f"{qm:>8s} | {pf:>14s} | {r['switch_drop_pkts']:7d} | {r['qos_drop_pkts']:7d} | "
            f"{r['retx_pkts']:8d} | {f99:>9s}"
        )
    print("=" * 142)


def run_regression_100g(out_dir: Path):
    print("[stage0_eval] Running 21-check Jakiro boundary & regression test suite...")
    out_dir.mkdir(parents=True, exist_ok=True)
    subprocess.run([sys.executable, str(ROOT / "scripts/test_jakiro_regressions.py"),
                    "--output-parent", str(out_dir.resolve())], cwd=str(ROOT), check=True)

    print("\n[stage0_eval] Running 100Gbps Fig. 4c (DHTB vs STB) & Fig. 4d (Inter-Jakiro) reference configs...")
    reg_dir = out_dir / "regression-100g"
    reg_dir.mkdir(parents=True, exist_ok=True)
    refs = [
        ("smoke-m2-dhtb", ROOT / "config/jakiro-sigcomm25/smoke-m2-dhtb.json"),
        ("smoke-m2-stb", ROOT / "config/jakiro-sigcomm25/smoke-m2-stb.json"),
        ("smoke-m2-inter-jakiro", ROOT / "config/jakiro-sigcomm25/smoke-m2-inter-jakiro.json"),
    ]
    def _run_ref(item):
        n, src = item
        data = json.loads(src.read_text(encoding="utf-8"))
        res = reg_dir / f"{n}.json"
        data["outputFile"]["resultFile"] = str(res)
        cfg = reg_dir / f"{n}.cfg.json"
        cfg.write_text(json.dumps(data, indent=2), encoding="utf-8")
        subprocess.run([str(SIM_BIN), str(cfg)], cwd=str(ROOT), capture_output=True, text=True, check=True)
        return n, json.loads(res.read_text(encoding="utf-8"))

    with concurrent.futures.ThreadPoolExecutor(max_workers=3) as ex:
        results = dict(ex.map(_run_ref, refs))

    def mean_win(ts, lo, hi, field):
        vals = [s[field] / 1e9 for s in ts if lo <= (s["timeNs"] - 100_000_000) / 1e6 < hi]
        return statistics.mean(vals) if vals else 0.0

    for n in ["smoke-m2-dhtb", "smoke-m2-stb"]:
        doc = results[n]
        vm3 = next(v for v in doc["jakiroStatistics"]["vnics"] if v["name"] == "VM3")
        ts = vm3["throughputSeries"]
        ov = doc["overallStatistics"]
        s2r, s2t = mean_win(ts, 20, 30, "roceRxBps"), mean_win(ts, 20, 30, "tcpRxBps")
        s3r, s3t = mean_win(ts, 35, 45, "roceRxBps"), mean_win(ts, 35, 45, "tcpRxBps")
        print(f"  [100G {n:22s}] Stage2={s2r:5.2f}:{s2t:5.2f}G (Sum {s2r+s2t:5.2f}G) | "
              f"Stage3={s3r:5.2f}:{s3t:5.2f}G (Sum {s3r+s3t:5.2f}G) | PFC={ov.get('totalPfcPauseCount', 0)}")

    doc = results["smoke-m2-inter-jakiro"]
    vnames = [v["name"] for v in doc["jakiroStatistics"]["vnics"] if v["hostNode"] == 2]
    for lbl, lo, hi in [("50/30/20", 5, 15), ("50/40/10", 20, 30), ("50/50/0", 35, 45)]:
        parts = []
        for vn in vnames:
            v = next(x for x in doc["jakiroStatistics"]["vnics"] if x["name"] == vn)
            tot = mean_win(v["throughputSeries"], lo, hi, "roceRxBps") + mean_win(v["throughputSeries"], lo, hi, "tcpRxBps")
            parts.append(f"{vn}={tot:5.2f}G")
        print(f"  [100G inter-jakiro {lbl:8s}] " + " | ".join(parts))


def export_reference_configs():
    REF_CFG_DIR.mkdir(parents=True, exist_ok=True)
    for spec in stage0_800g_specs():
        cfg = build_config(**spec)
        path = REF_CFG_DIR / f"{spec['name']}.json"
        path.write_text(json.dumps(cfg, indent=2), encoding="utf-8")
    print(f"Exported {len(stage0_800g_specs())} Stage 0 reference configs to {REF_CFG_DIR}")


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = parser.add_subparsers(dest="cmd", required=True)

    p_exp = sub.add_parser("export-configs", help="Export reference Stage 0 JSON configs under config/stage0-corccc/")

    p_run = sub.add_parser("run", help="Run a single custom Stage 0 scenario and export CSVs")
    p_run.add_argument("--name", default="custom_stage0")
    p_run.add_argument("--rate", default="800Gbps", help="Link rate: 100Gbps | 800Gbps | 1.6Tbps")
    p_run.add_argument("--vm-bw", default=None, help="Receiver VM ceiling rate (defaults to --rate)")
    p_run.add_argument("--rx-link-rate", default="same", help="Receiver link rate: same | 2x | explicit rate")
    p_run.add_argument("--link-delay-us", type=float, default=2.0)
    p_run.add_argument("--mtu", default="4096", help="MTU: 256B | 512B | 1KB | 2KB | 4KB")
    p_run.add_argument("--queue-mode", choices=["mode1", "mode2"], default="mode1")
    p_run.add_argument("--tcp-cc", choices=["cubic", "bbr"], default="cubic")
    p_run.add_argument("--tcp-ecn", choices=["off", "on"], default="off")
    p_run.add_argument("--workload", choices=["steady", "mixed", "incast"], default="steady")
    p_run.add_argument("--ratio", default="10:100", help="RDMA:TCP flow count ratio for steady workload")
    p_run.add_argument("--weights", default="0.6:0.4", help="RDMA:TCP weight ratio A:B")
    p_run.add_argument("--cdf", default="websearch", help="websearch | cache | webserver | alistorage | path")
    p_run.add_argument("--load", type=float, default=0.85, help="Combined load for mixed CDF workload")
    p_run.add_argument("--incast-senders", type=int, default=16)
    p_run.add_argument("--incast-size-bytes", type=int, default=524288)
    p_run.add_argument("--sample-interval", default="50us", help="Throughput sampling granularity (10-100us)")
    p_run.add_argument("--duration-ms", type=float, default=None)
    p_run.add_argument("--shared-pool-mb", type=float, default=None)
    p_run.add_argument("--dt-shift", type=int, default=None)
    p_run.add_argument("--seed", type=int, default=42)
    p_run.add_argument("--out-dir", type=Path, default=ROOT / "output/stage0-baseline")

    p_suite = sub.add_parser("suite", help="Run Stage 0 regression or 800Gbps baseline suite")
    p_suite.add_argument("--which", choices=["regression-100g", "stage0-800g", "all"], default="all")
    p_suite.add_argument("--jobs", "-j", type=int, default=6)
    p_suite.add_argument("--analyze-only", action="store_true", help="Re-extract CSVs & plots from existing raw JSONs")
    p_suite.add_argument("--only", nargs="*", default=None, help="Run and aggregate only named scenarios")
    p_suite.add_argument("--out-dir", type=Path, default=ROOT / "output/stage0-baseline")

    args = parser.parse_args()

    if args.cmd == "export-configs":
        export_reference_configs()
        return

    if args.cmd == "run":
        spec = dict(
            name=args.name, rate=args.rate, vm_bw=args.vm_bw, rx_link_rate=args.rx_link_rate,
            link_delay_us=args.link_delay_us, mtu=parse_mtu(args.mtu), queue_mode=args.queue_mode,
            tcp_cc=args.tcp_cc, tcp_ecn=args.tcp_ecn, workload=args.workload, ratio=args.ratio,
            weights=args.weights, cdf=args.cdf, load=args.load, incast_senders=args.incast_senders,
            incast_size_bytes=args.incast_size_bytes, sample_interval=args.sample_interval,
            duration_ms=args.duration_ms, shared_pool_mb=args.shared_pool_mb, dt_shift=args.dt_shift,
            seed=args.seed,
        )
        s_row, ts_rows, fct_rows = run_scenario(spec, args.out_dir)
        write_csv(args.out_dir / f"{args.name}_summary.csv", [s_row])
        write_csv(args.out_dir / f"{args.name}_timeseries.csv", ts_rows)
        write_csv(args.out_dir / f"{args.name}_fct_buckets.csv", fct_rows)
        print_summary_table([s_row])
        return

    if args.cmd == "suite":
        args.out_dir.mkdir(parents=True, exist_ok=True)
        if args.which in ("regression-100g", "all"):
            run_regression_100g(args.out_dir)
        if args.which in ("stage0-800g", "all"):
            specs = stage0_800g_specs()
            if args.only:
                unknown = set(args.only) - {sp["name"] for sp in specs}
                if unknown:
                    raise SystemExit(f"Unknown Stage 0 cases: {sorted(unknown)}")
                specs = [s for s in specs if s["name"] in args.only]
                args.out_dir = args.out_dir / "filtered"
            summary_rows, ts_rows, fct_rows = [], [], []
            if args.analyze_only:
                results = {}
                for sp in specs:
                    raw_path = args.out_dir / "raw" / f"{sp['name']}.json"
                    doc = json.loads(raw_path.read_text(encoding="utf-8"))
                    results[sp["name"]] = extract_metrics(sp["name"], sp, doc)
            else:
                only_set = set(args.only) if args.only else None
                to_run = [sp for sp in specs if (only_set is None or sp["name"] in only_set)]
                results = {}
                with concurrent.futures.ThreadPoolExecutor(max_workers=args.jobs) as ex:
                    futs = {ex.submit(run_scenario, sp, args.out_dir): sp["name"] for sp in to_run}
                    for fut in concurrent.futures.as_completed(futs):
                        nm = futs[fut]
                        results[nm] = fut.result()
                        print(f"[stage0_eval] Finished {nm}")
            for sp in specs:
                s_row, t_rows, f_rows = results[sp["name"]]
                summary_rows.append(s_row)
                ts_rows.extend(t_rows)
                fct_rows.extend(f_rows)
            write_csv(args.out_dir / "summary.csv", summary_rows)
            write_csv(args.out_dir / "throughput_timeseries.csv", ts_rows)
            write_csv(args.out_dir / "fct_buckets.csv", fct_rows)
            generate_plots(args.out_dir, summary_rows, ts_rows, fct_rows)
            print_summary_table(summary_rows)
            print(f"\nCSVs written to {args.out_dir}: summary.csv, throughput_timeseries.csv, fct_buckets.csv")


if __name__ == "__main__":
    main()
