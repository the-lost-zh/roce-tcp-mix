# Jakiro-ns3: ByteDance Jakiro (SIGCOMM '25) Software Datapath Prototype & Reproduction

本仓库基于开源数据中心网络仿真器 **OSCAR**（NSDI '26，构建于 `ns-3.40` / PrioPlus EuroSys '25 之上），完整实现了字节跳动 **Jakiro**（*ByteDance Jakiro: Enabling RDMA and TCP over Virtual Private Cloud*, **ACM SIGCOMM 2025**）的宿主机统一虚拟交换（vSwitch）软件数据面原型与论文核心实验复现套件。

所有新增逻辑均由独立的模块化配置开关控制：当关闭 `jakiroConfig.enabled` 时，系统 **100% 退回原版 OSCAR / ns-3.40 Baseline**，对原有协议栈与实验零侵入。Jakiro 复现架构映射请参阅 [DESIGN（复现jakiro）.md](./DESIGN（复现jakiro）.md)；当前 `feat/jakiro` 分支上正在推进的 **800Gbps / 1.6Tbps CoRCCC（UET RCCC + TCP 混跑协同控制）** 设计与阶段进展请参阅 [DESIGN(CORCCC).md](./DESIGN(CORCCC).md) 与 [PROGRESS.md](./PROGRESS.md)。

---

## 核心特性与架构映射（论文 Figure 2b）

Jakiro 通过基于标准包头（VxLAN）的无拦截（Interception-free）数据面设计，在同一套物理以太网与同一个 PCIe VF / vNIC 上同时承载云租户的 **RoCEv2（RDMA）** 与 **TCP** 流量：

```text
[TX Pipeline]
  RoCEv2 / TCP from VM ──> [① NFT / SG (M4)] ──> (RC?) ──Y──> [② RCFT (M3)] ──> [④ add ECT + ③ VLT VxLAN Encap (M1)] ──> Physical Network
                                                    └────N──────────────────┘

[RX Pipeline]
  VxLAN Frame from NIC ──> [VxLAN Decap (M1)] ──> [① NFT / SG (M4)] ──> (RC?) ──Y──> [② RCFT (M3)] ──> [④' ECN Inherit (M1)] ──> [⑤ DHTB (M2)] ──> To RNIC / VM
                                                                           └────N──────────────────┘
```

| 模块 | 独立配置开关 | 对应论文章节与职责 | 核心源码位置 |
| :--- | :--- | :--- | :--- |
| **M1** | `enableM1Vxlan` | **§3.2 & §4.1**：标准 8B VxLAN（`UDP 4789` + 24-bit `VNI`）封装/解封装、内层 `TCP / RoCEv2 (UDP 4791 + 12B IB BTH)` 零拷贝边界检查解析、外层 UDP 熵源端口哈希、TX `④ add ECT` 与 RX `④' ECN inherit`（含 RFC 6040 校验）及 `③ VLT` RCU 快照表 | `src/dcb/utils/vxlan-header.{h,cc}`<br>`src/dcb/model/jakiro-pkt-meta.h`<br>`src/dcb/model/jakiro-parser.{h,cc}` |
| **M2** | `enableM2Dhtb` | **§4.2 & Fig. 3 / Fig. 4**：64B Cache-Line 对齐的三节点无队列分布式分层令牌桶（`DHTB`：2 个保底 Leaf TB + 1 个总带宽上限 Root TB）与选择性背压（仅对 `Yellow & Red` Greedy 流触发反馈：RoCEv2 标内层 `ECN_CE` 驱动硬件 DCQCN 降速，TCP 执行 `Drop`）；内置单桶 `STB` 对照模式 | `src/dcb/model/jakiro-dhtb-meter.{h,cc}` |
| **M3** | `enableM3Rcft` | **§5 Eq.(1) & Fig. 5 / Fig. 14**：不依赖 `sQPN`、按 3-tuple `(VIP_i, dVIP, dQPN)` 匹配的 64B 对齐开放寻址 `RCFT` 流表 + $O(1)$ 侵入式双向超时老化链表（运行期零堆分配），支持每连接独立 `dQPN` 与宿主机共享 `RnicQpcCacheModel` | `src/dcb/model/jakiro-rcft-table.{h,cc}`<br>`src/dcb/model/rocev2-l4-protocol.{h,cc}` |
| **M4** | `enableM4SgNft` | **§6 & Fig. 8**：跨 `TCP / RoCEv2` 统一 VPC 安全组（`SgRuleList`），支持 `SEQUENTIAL_PROACTIVE`（`① NFT -> ② RCFT -> ③ VLT` 三表流水线 + 控制面主动增量更新）与传统单一大表基线 `FLAT_FULL_UPCALL`（全表失效 + 慢路径重学限速）对照 | `src/dcb/model/jakiro-flow-tables.{h,cc}` |
| **vNIC & TC** | `enabled` | 宿主机多租户 `(VIP, VNI)` 挂载、100% 节点私有无锁并发（兼容 `ns-3` MTP 多线程）、滑动窗口实时吞吐时序采样与全维度计数器 JSON 导出 | `src/dcb/model/jakiro-vnic.{h,cc}`<br>`src/dcb/model/jakiro-traffic-control.{h,cc}` |

---

## 快速开始

### 1. 环境依赖与编译

本项目依赖支持 `C++17` 的编译器、`CMake`、`Python 3`（可选安装 `matplotlib` 用于出图）以及 **`Boost >= 1.75`**（`src/json-util` 依赖 `boost::json`）：

```bash
# 配置 ns-3（将 /path/to/your/boost 替换为本机 Boost 1.75+ 安装路径，如系统默认已满足可省略 --cmake-prefix-path）
./ns3 configure -d release --enable-examples --enable-tests --disable-gtk --cmake-prefix-path '/path/to/your/boost/' --enable-mtp

# 编译仿真器主程序
./ns3 build rdma-simulator
```

### 2. 一键运行全部 Jakiro 冒烟与论文复现实验

所有实验配置位于 [`config/jakiro-sigcomm25/`](./config/jakiro-sigcomm25/)，可通过一键脚本顺序执行全部 12 组测试并自动生成汇总表与对比图（单机总耗时约 1~2 分钟）：

```bash
bash config/jakiro-sigcomm25/run_all.sh
```

也可单独运行任意一个模块配置并调用出图脚本：

```bash
./build/scratch/ns3.40-rdma-simulator config/jakiro-sigcomm25/smoke-m2-dhtb.json
./build/scratch/ns3.40-rdma-simulator config/jakiro-sigcomm25/smoke-m2-stb.json
python3 scripts/plot_jakiro.py
```

仿真统计 JSON 默认输出至 `output/jakiro-sigcomm25/*.json`，复现图表输出至 `output/jakiro-sigcomm25/plots/`。

---

## 论文实验复现结果

### 1. Intra-Jakiro 协议间加权公平性：`DHTB` vs `STB`（复现论文 Fig. 4c）

配置 $C^3 = 100\text{ Gbps}$，$w_{\text{RoCEv2}} = 0.6, w_{\text{TCP}} = 0.4$，经历“空闲带宽借用（`80G : 20G`）$\rightarrow$ `10 RC QPs + 10 TCP` 竞争 $\rightarrow$ `10 RC QPs + 100 TCP` 高并发冲击”三阶段：
- **Jakiro `DHTB`**：在 `10 RC QPs + 10 TCP` 与 `10 RC QPs + 100 TCP` 高并发冲击下分别稳定收敛于 **`61.54 Gbps : 37.95 Gbps`** 与 **`61.09 Gbps : 40.01 Gbps`**（高度贴合 `60 : 40` 目标配比）；
- **单桶 `STB` 基线**：TCP 流量抢占共享桶令牌，将无损 RoCEv2 在两阶段分别挤压至 **`1.52 Gbps : 98.48 Gbps`** 与 **`9.53 Gbps : 90.47 Gbps`**。

![Intra-Jakiro DHTB vs STB](./docs/figures/fig4c_intra_jakiro_dhtb_vs_stb.png)

### 2. Inter-Jakiro 多租户动态带宽分配（复现论文 Fig. 4d）

同宿主机挂载 3 台异构流量 VM（`VM3-1` 混合 RoCEv2+TCP、`VM3-2` 纯 RoCEv2、`VM3-3` 纯 TCP），在运行中通过控制面事件动态将配额切换为 `(50, 30, 20) Gbps` $\rightarrow$ `(50, 40, 10) Gbps` $\rightarrow$ `(50, 50, 0) Gbps`，各租户吞吐均平滑跟随预设上限：

![Inter-Jakiro Dynamic QoS](./docs/figures/fig4d_inter_jakiro_qos.png)

### 3. 多租户 RC QP 配额控制与片上 QPC Cache 隔离（复现论文 §5 & Fig. 14c）

当同卡恶意邻居 `VM1-1-Noisy` 超额发起 `80` 条并发 RC QP（配额 `10`）时：
- **开启 `M3 RCFT`**：超额 `70` 条 QP 首包即在慢路径拦截丢弃（`rcftQuotaDrops = 33,880`），同机无辜租户 `VM1-2-Innocent` 稳定维持 **`48.37 Gbps`**；
- **关闭 `M3 RCFT`**：整机并发活跃 QP 突破片上缓存阈值，无辜租户吞吐下跌 **`37.0%`** 至 **`30.46 Gbps`**（对应论文实测 `33%~40%` 退化区间）。

![RCFT QPC Cache Isolation](./docs/figures/fig14c_rcft_qpc_isolation.png)

### 4. 安全组规则动态变更：`Proactive Update` vs `Full Up-call`（复现论文 Fig. 8b）

`VM1`（`150 Gbps`）向 `VM2-1`、`VM2-2`、`VM3` 各建 `100` 条 RC QP（共 `300` 条），在中途动态下发安全组规则阻断 `VM1 <-> VM2-1`：
- **三表顺序流水线 + `Proactive Update`**：Host 0 的 `① NFT` 仅占 **`6` 条主机对表项**（相比单一大表的 **`600` 条宽表项** 压缩 **100×**），更新时 `0` 次 Up-call，发往 `VM2-2` 与 `VM3` 的 `200` 条无辜连接零抖动稳定在 `101.4 Gbps`；
- **传统单一大表 + `Full Up-call`**：全表失效触发 `51,978` 个报文上送软件慢路径重学，总吞吐瞬间跌至 **`18 Gbps`** 后逐步爬升恢复至 `101.4 Gbps`。

![SG Proactive Update vs Full Up-call](./docs/figures/fig8b_sg_proactive_vs_upcall.png)

### 5. 12 组验证场景核心计数器汇总

| 配置文件 | RoCE RX 包数 | TCP RX 包数 | QoS 丢包 | RCFT 命中 | 超配额拦截 | SG 拦截 | Up-call 包数 |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `smoke-m1-baseline-off.json` | `94.48 Gbps` (Baseline) | — | — | — | — | — | — |
| `smoke-m1-vxlan.json` | 16,000 | 11,068 | 0 | 0 | 0 | 0 | 0 |
| `smoke-m1-ecn-inherit.json` | 32,080 | 0 | 0 | 0 | 0 | 0 | 0 |
| `smoke-m2-dhtb.json` | 196,691 | 91,721 | 18,801 | 0 | 0 | 0 | 0 |
| `smoke-m2-stb.json` | 95,212 | 193,544 | 6,017 | 0 | 0 | 0 | 0 |
| `smoke-m2-inter-jakiro.json` | 210,446 | 78,158 | 13,125 | 0 | 0 | 0 | 0 |
| `smoke-m3-rcft-quota.json` | 5,331 | 1,144 | 59 | 10,520 | 1,980 | 0 | 0 |
| `smoke-m3-noisy-with-rcft.json` | 87,107 | 0 | 0 | 174,184 | 33,880 | 0 | 0 |
| `smoke-m3-noisy-without-rcft.json` | 97,581 | 0 | 0 | 0 | 0 | 0 | 0 |
| `smoke-m4-unified-sg-tcp-roce.json` | 2,112 | 1,062 | 0 | 4,216 | 0 | 1,068 | 0 |
| `smoke-m4-proactive.json` | 345,805 | 0 | 0 | 661,265 | 0 | 53,530 | 0 |
| `smoke-m4-full-upcall.json` | 311,463 | 0 | 0 | 598,282 | 0 | 53,530 | 51,978 |

> **仿真边界说明**：`M1`、`M2`、`M3` 流表准入与老化、`M4` 表项压缩与主动阻断均为 100% 包级协议栈真实闭环行为；物理 RNIC 片上 SRAM QPC Cache 缺失退化（`RnicQpcCacheModel`）与 ARM 慢路径单流重学速率采用 [DESIGN（复现jakiro）.md](./DESIGN（复现jakiro）.md) §5.2 中标定的参数化模型，硬件微秒级 ASIC 管线常数与 PCIe Root Complex GDR 瓶颈不在离散事件包级仿真范围内。

---

## `jakiroConfig` 配置示例

在任意仿真 JSON 配置中加入 `"jakiroConfig"` 即可按需启用 `M1`–`M4` 子模块：

```json
"jakiroConfig": {
    "enabled": true,
    "enableM1Vxlan": true,
    "enableM2Dhtb": true,
    "enableM3Rcft": true,
    "enableM4SgNft": true,
    "offloadMode": "SEQUENTIAL_PROACTIVE",
    "mtu": 4200,
    "sampleInterval": "1ms",
    "vnics": [
        {
            "name": "VM1",
            "hostNode": 0,
            "vni": 8001,
            "vip": "172.16.8.11",
            "bw": "100Gbps",
            "roceWeight": 0.6,
            "tcpWeight": 0.4,
            "rcQpQuota": 100
        }
    ],
    "sgRules": [
        {
            "ruleId": 1,
            "priority": 100,
            "dir": "BOTH",
            "proto": "ANY",
            "allow": true
        }
    ],
    "events": [
        {
            "time": "0.112s",
            "type": "addSgRule",
            "ruleId": 101,
            "priority": 200,
            "dir": "BOTH",
            "proto": "ROCEV2",
            "srcVip": "172.16.8.11",
            "dstVip": "172.16.8.21",
            "allow": false
        }
    ]
}
```

---

## 原版 OSCAR / PrioPlus 基线说明

本仓库底层完整保留了 NASA-NJU 开源的 **OSCAR**（NSDI '26）与 **PrioPlus**（EuroSys '25）协议栈源码与基线功能（关闭 `jakiroConfig.enabled` 即可 100% 退回原版基线行为）。

## License

本项目遵循原仓库的 **GNU General Public License v2.0 only (GPL-2.0-only)** 开源协议，详见 [LICENSE](./LICENSE)。

## References & Citation

```bibtex
@inproceedings{liu2025jakiro,
  author    = {Liu, Yirui and Jiang, Lidong and Li, Deguo and Kang, Daxiang and Wei, Zhaoyang and Chai, Yuqi and Niu, Bin and Lin, Ke and Ding, Xiaoning and Pi, Jianwen and Luo, Hao},
  title     = {{ByteDance Jakiro}: Enabling {RDMA} and {TCP} over Virtual Private Cloud},
  booktitle = {Proceedings of the ACM SIGCOMM 2025 Conference (SIGCOMM '25)},
  pages     = {115--129},
  year      = {2025},
  address   = {Coimbra, Portugal},
  publisher = {Association for Computing Machinery}
}

@inproceedings{316752,
  author    = {Zhaochen Zhang and Feiyang Xue and Rui Ning and Keqiang He and Gianni Antichi and Jiaqi Gao and Zhimeng Yin and Kexin Liu and Rui Li and Zhengqi Cui and Zhehao Lin and Peirui Cao and Guihai Chen and Chen Tian},
  title     = {{OSCAR}: {O(1)-Step} Convergence and Readily-deployable Congestion Control},
  booktitle = {23rd USENIX Symposium on Networked Systems Design and Implementation (NSDI 26)},
  year      = {2026},
  pages     = {543--570},
  publisher = {USENIX Association}
}

@inproceedings{10.1145/3689031.3717463,
  author    = {Zhang, Zhaochen and Xue, Feiyang and He, Keqiang and Yin, Zhimeng and Antichi, Gianni and Gao, Jiaqi and Wang, Yizhi and Ning, Rui and Nan, Haixin and Zhang, Xu and Cao, Peirui and Wang, Xiaoliang and Dou, Wanchun and Chen, Guihai and Tian, Chen},
  title     = {Enabling Virtual Priority in Data Center Congestion Control},
  booktitle = {Proceedings of the Twentieth European Conference on Computer Systems (EuroSys '25)},
  pages     = {396--412},
  year      = {2025},
  publisher = {Association for Computing Machinery}
}
```
