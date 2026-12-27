# CoRCCC 阶段研发与实验进度文档（Stage 0 – Stage 4）

> **优先级约定**：公司委托研究合同（第一优先级） > `DESIGN(CORCCC).md` > `AGENTS.md`  
> **仓库路径**：`jakiro-ns3`（`ns-3.40` / CMake + Ninja）  
> **当前基线提交**：`d22292a50`（`main` / `jakiro-update` / `feat/jakiro` 及远端 `origin/*` 已同步；Stage 0 改动当前位于 `feat/jakiro` 工作区待确认入库）  
> **最后更新时间**：2026-12-27

---

## 总进度总览

| 阶段 | 阶段名称 | 状态 | 核心交付物 | 关键验收结论 |
| :--- | :--- | :--- | :--- | :--- |
| **Stage 0** | 代码库摸底与 Jakiro 800G/1.6T 基线迁移 | ✅ **已完成（待确认入库）** | `AGENTS.md`、无侵入观测与 `1.6Tbps` 解析、`scripts/stage0_eval.py`、14 份 `config/stage0-corccc/*.json`、CSV 与对比图 | 100G 回归 21/21 PASS；800G/1.6T 基线完整跑通并量化暴露 4 类核心瓶颈 |
| **Stage 1** | UET RCCC 底座接入与朴素拼接矛盾暴露 | ⏳ 未开始 | `UetRcccSender/Receiver`、`UetPcmLoadBalancer`、Switch Trim/CSIG 开关、原生 NSCC 基线 | 量化朴素打假 ECN 引起的 `invalid_lb_switch_count` 激增与多 RTT 震荡 |
| **Stage 2** | CoRCCC 核心解耦上线（Enhanced DHTB + Per-VM `credit_rate_iso`） | ⏳ 未开始 | `CoRcccDhtbArbiter`（Variant A/B）、禁 RX 假 ECN、物理队列消融对照 | 6:4/8:2/2:8 动态借用、`1:1`–`1:1000`/`1000:1` 流数无关隔离、对抗 BBR |
| **Stage 3** | FCT 深度优化与四项端侧协同消融 | ⏳ 未开始 | `core_csig_rc`、`adaptive_spec`、`sird_reclaim`、`pure_signal_lb` | 超订阅 + Mode 2 + 长短流 + Incast 下分档 FCT 全面突破目标线 |
| **Stage 4** | 合同全维度压测与鲁棒性/超卖扩展 | ⏳ 未开始 | 800G/1.6T、256B–4KB MTU、8K QP、无 Trim/CSIG 降级、多 VM 端口超卖矩阵 | 形成最终交付报告、代码与复现图表 |

---

## Stage 0：代码库摸底与 Jakiro 基线迁移

**完成时间**：2026-12-27  
**约束遵守情况**：未改动 Jakiro DHTB / RoCEv2 / TCP 核心拥塞控制与调度算法；仅新增无侵入统计观测、`1.6Tbps` 解析及统一实验/采集/绘图底座。

### 1. 合同与设计文档冲突梳理（已同步至 `AGENTS.md`）
- 统一根目录设计文档引用名称为 `DESIGN(CORCCC).md`（修正全角括号拼写）。
- 补齐合同第一优先级参数：`800Gbps / 1.6Tbps`、`MTU 256B / 512B / 1KB / 2KB / 4KB`、最大连接 `1M` / 并发活跃 QP `8K`、`Mode 1`（分离队列 + PFC）与 `Mode 2`（共享有损队列，关 PFC）、可获取信号清单（`ECN`、`RTT`、`ACK/NACK`、`TX 发包量`、`CSIG maxdelay`、`vSwitch 内部信息`）。
- 明确协议兼容边界：保留原版 RoCEv2 RC/DCQCN 不动，与 UEC 模块并列可配置切换；RoCEv2 UD（及 UET RUDI/UUD）入口旁路，不进入 RCCC 信用池；主方案聚焦 UET RCCC（后续可扩展联动 NSCC 窗口环路）。
- 备忘：`DESIGN(CORCCC).md` §1.1 写明 FCT 优于原生 UEC `50%` 以上，而 §5.2 Stage 3 笔误为 `>5%`，后续评审时确认口径。

### 2. NS-3.40 代码库体检与关键坑点排查
- **版本与构建**：`ns-3.40`，CMake + Ninja，`Time::SetResolution(Time::PS)`（1.6Tbps 下 1B = 5 ps）。
- **原生 TCP 核实**：
  - `ns3::TcpCubic`（`src/internet/model/tcp-cubic.{h,cc}`）与 `ns3::TcpBbr`（`src/internet/model/tcp-bbr.{h,cc}`）均原生存在，零源码修改即可切换。
  - **关键发现 1**：`TcpSocketState::MaxPacingRate` 默认仅 **`4Gb/s`**，必须在配置中显式设为 `1600Gbps`+（否则 BBR 在 800G/1.6T 下会被静默限速在 4G）。
  - **关键发现 2**：`TcpSocketBase::UseEcn` 原生支持 `Off | On | AcceptOnly`（RFC 3168），但 `DcbBaseApplication` 原默认强制给所有连接 ToS 打 `ECT1`；现已将 `EcnEnabled` 暴露为 Attribute（默认 `true` 保持兼容，Stage 0 TCP 置 `false` 使 `UseEcn` 真实生效）。
  - **关键发现 3**：NS-3.40 `DataRate::DoParse` 不支持 `"1.6Tbps"` 单位；已在 `json-topology-helper.cc` 增加 `ParseDataRate` 转换（不改 NS-3 内核）。
  - **关键发现 4**：`DcbFcHelper` 中 `bufferPerPort != 0B` 会静默覆盖 `bufferSize`；Stage 0 统一置 `bufferPerPort = "0B"` 并按端口数与 headroom 精确计算 `bufferSize`，保证 Mode 1 与 Mode 2 共享缓冲池完全对齐。

#### 核心架构映射表
| 模块 | 核心文件 | 核心类 / 关键函数 |
| :--- | :--- | :--- |
| Jakiro RX/TX 总控 | `src/dcb/model/jakiro-traffic-control.{h,cc}` | `JakiroTrafficControl`: `Send`, `Receive`, `RunM4Pipeline`, `DrainVnicRxQueue` |
| Jakiro vNIC & DHTB | `src/dcb/model/jakiro-vnic.{h,cc}`, `jakiro-dhtb-meter.{h,cc}` | `JakiroVnic`, `DhtbMeter`: `MeterRxPacket`, `MeterPacket`, `RefillBucket` |
| VxLAN & ECN 透传 | `src/dcb/utils/vxlan-header.{h,cc}`, `src/dcb/model/jakiro-parser.{h,cc}` | `VxlanHeader`, `JakiroParser`: `Encapsulate`, `ParseRx`, `AddOuterEct`, `InheritEcnToInner` |
| RCFT & M4 流表 | `src/dcb/model/jakiro-rcft-table.{h,cc}`, `jakiro-flow-tables.{h,cc}` | `RcftTable`, `RnicQpcCacheModel`, `SgRuleList`, `NftTable`, `VltTable` |
| RDMA / DCQCN | `src/dcb/model/rocev2-socket.{h,cc}`, `rocev2-dcqcn.{h,cc}`, `rocev2-l4-protocol.{h,cc}` | `RoCEv2Socket`, `RoCEv2Dcqcn`, `RoCEv2L4Protocol`: `SendPendingPacket`, `HandleDataPacket`, `ReactToCnp` |
| 交换机队列 / MMU / PFC | `src/dcb/model/dcb-traffic-control.{h,cc}`, `pausable-queue-disc.{h,cc}`, `fifo-queue-disc-ecn.{h,cc}`, `dcb-pfc-port.{h,cc}`, `dcb-pfc-mmu-queue.{h,cc}` | `DcbTrafficControl::Send`, `PausableQueueDisc::SetPaused`, `DcbPfcPort::DoSendPause`, `DcbPfcMmuQueue::CheckIngressAdmission` |
| 拓扑 / 流量 / 输出 | `src/json-util/helper/json-topology-helper.cc`, `json-application-helper.cc`, `src/dcb/model/dcb-traffic-gen-application.cc`, `src/json-util/model/json-outputs.cc` | `BuildTopology`, `InstallApplications`, `SetFlowCdf`, `OutputStats` |

### 3. 本阶段改动文件清单
- **文档与配置**：`AGENTS.md`、`PROGRESS.md`（本文件）、`config/.gitignore`、`config/stage0-corccc/*.json`（14 份基线参考配置）
- **无侵入观测与配置解析**：
  - `src/dcb/model/dcb-base-application.cc`：暴露 `EcnEnabled` Attribute（默认 `true`）
  - `src/dcb/model/pausable-queue-disc.{h,cc}`：常开轻量 per-priority PFC pause 次数与时长累计
  - `src/dcb/model/dcb-traffic-control.{h,cc}`：交换机 MMU 溢出丢包与字节计数
  - `src/json-util/helper/json-topology-helper.cc`：`ParseDataRate` 支持 `Tbps`
  - `src/json-util/model/json-outputs.cc`：导出流级 `protocolGroup`、全网/分队列 PFC pause 次数与时长、交换机 MMU/Qdisc 丢包与队列峰值、修复 `pfcTime` 空键保护
- **统一实验与绘图脚本**：`scripts/stage0_eval.py`

### 4. 编译与复现命令
```bash
# 编译
cd /home/zhguo/.gemini/antigravity/scratch/jakiro-ns3
CCACHE_DIR=/home/zhguo/.gemini/antigravity/scratch/.ccache ./ns3 build rdma-simulator

# 导出 14 份参考 JSON 并运行完整 Stage 0 套件（100G 回归 + 800G/1.6T 基线矩阵 + CSV + 出图）
python3 scripts/stage0_eval.py export-configs
MPLBACKEND=Agg python3 scripts/stage0_eval.py suite --which all -j 8

# 单场景自由调参示例
python3 scripts/stage0_eval.py run --rate 800Gbps --mtu 4096 --queue-mode mode2 --tcp-cc bbr --tcp-ecn off --workload steady --ratio 10:100 --sample-interval 50us
```

### 5. 实测结果记录

#### (1) 100Gbps 原版回归验证（全部一致）
- `scripts/test_jakiro_regressions.py`：**21 / 21 项 `PASS`**。
- Fig. 4(c) `smoke-m2-dhtb`（Root 桶有界负债务 `-burstScaled`）：
  - Stage 2 (`10RC+10TCP`, 60:40)：**`61.54 : 37.95 Gbps`**（Sum `99.49G`）
  - Stage 3 (`10RC+100TCP`, 60:40)：**`61.09 : 40.01 Gbps`**（Sum `101.10G`）
  - `PFC = 0`
- Fig. 4(c) `smoke-m2-stb`：Stage 2 = `1.52 : 98.48G`，Stage 3 = `9.53 : 90.47G`，`PFC = 0`。
- Fig. 4(d) `smoke-m2-inter-jakiro`：`49.14 / 30.93 / 18.72G` → `49.66 / 40.90 / 8.99G` → `49.07 / 50.86 / 0.00G`。

#### (2) 800Gbps / 1.6Tbps 基线矩阵汇总（`output/stage0-baseline/summary.csv`）
| 场景（权重 `60:40`） | 速率 / MTU | 队列 / TCP | RoCE / TCP 均值 (G) | 峰值 / 超限% | 交换机队列峰值 | PFC (次 / µs) | 交换机丢包 | DHTB 丢包 | 重传包 | `<10KB` P99 FCT |
| :--- | :--- | :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `800g_m1_cubic_steady_10_100` | 800G (2x NIC) / 4K | M1 / Cubic | `481.49 / 316.47` | **`1018.03 / +27.25%`** | `4,236 B` | `0 / 0.0` | `0` | `36,724` | `36,297` | — |
| `800g_m1_bbr_steady_10_100` | 800G (2x NIC) / 4K | M1 / BBR | `481.21 / 319.99` | **`1018.03 / +27.25%`** | `4,236 B` | `0 / 0.0` | `0` | `24,061` | `23,958` | — |
| `800g_m1_cubic_congested_10_100` | 800G (1x 瓶颈) / 4K | M1 / Cubic | **`800.00 / 0.00`** | `800.35 / +0.04%` | `2,341,404 B` | `0 / 0.0` | `0` | `0` | `185` | — |
| `800g_m2_cubic_congested_10_100` | 800G (1x 瓶颈) / 4K | M2 / Cubic | **`8.09 / 791.91`** | `800.21 / +0.03%` | `4,145,424 B` | `0 / 0.0` | **`1,570`** | `0` | **`1,936`** | — |
| `800g_m2_bbr_congested_10_100` | 800G (1x 瓶颈) / 4K | M2 / BBR | **`8.09 / 791.91`** | `800.21 / +0.03%` | `4,145,424 B` | `0 / 0.0` | **`1,136`** | `0` | **`3,404`** | — |
| `800g_m2_cubic_ecn_congested_10_100` | 800G (1x 瓶颈) / 4K | M2 / Cubic+ECN | **`121.34 / 678.66`** | `800.65 / +0.08%` | `4,145,424 B` | `0 / 0.0` | `514` | `0` | `880` | — |
| `800g_m1_vpc2x_mixed_websearch` | 800G (2x NIC) / 4K | M1 / Cubic | `279.75 / 378.00` | `1002.42 / +25.30%` | `5,852 B` | `0 / 0.0` | `0` | `8,113` | `8,739` | `217.63 µs` |
| `800g_m1_cubic_mixed_websearch` | 800G (1x 瓶颈) / 4K | M1 / Cubic | **`800.00 / 0.00`** | `800.61 / +0.08%` | `2,207,192 B` | `0 / 0.0` | `0` | `0` | `210` | `9.37 µs` *(TCP 0/183)* |
| `800g_m2_cubic_mixed_websearch` | 800G (1x 瓶颈) / 4K | M2 / Cubic | `203.15 / 596.84` | `800.64 / +0.08%` | `4,368,434 B` | `0 / 0.0` | **`9,684`** | `0` | **`23,173`** | `92.30 µs` |
| `800g_m1_incast_16to1` | 800G (16→1) / 4K | M1 / Cubic | `188.53 / 188.60` | `801.36 / +0.17%` | `6,170,164 B` | **`8 / 278.88`** | `0` | `0` | `0` | *(>1MB RoCE avg `802.41µs`)* |
| `800g_m2_incast_16to1` | 800G (16→1) / 4K | M2 / Cubic | `137.73 / 120.77` | `801.36 / +0.17%` | `8,819,128 B` | `0 / 0.0` | **`2,288`** | `0` | **`3,442`** | *(>1MB RoCE avg `2422.01µs`)* |
| `1600g_m1_cubic_steady_10_10` | **1.6T** (2x NIC) / 4K | M1 / Cubic | `962.22 / 622.91` | **`1944.60 / +21.54%`** | `4,236 B` | `0 / 0.0` | `0` | `733` | `733` | — |
| `800g_m1_cubic_mtu256_steady` | 800G (2x NIC) / **256B** | M1 / Cubic | `367.79 / 395.06` | `882.95 / +10.37%` | `396 B` | `0 / 0.0` | `0` | `6,062` | `5,996` | — |
| `800g_m1_cubic_ratio_1_1000` | 800G (2x NIC) / 4K | M1 / Cubic (`1:1000`) | `476.68 / 323.32` | `819.45 / +2.43%` | `4,236 B` | `0 / 0.0` | `0` | `52,405` | `49,906` | — |

#### (3) Mixed WebSearch 800G 分档 FCT（`output/stage0-baseline/fct_buckets.csv`，单位 `µs`）
| 协议 | 流大小分档 | Mode 1 (VPC-2x) Avg / P99 / P999 | Mode 2 (共享有损) Avg / P99 / P999 | 恶化倍数 (P99) |
| :--- | :--- | ---: | ---: | ---: |
| **RoCEv2** | `<10KB` | `8.094 / 8.338 / 8.361` | `27.807 / 48.068 / 50.817` | **5.8×** |
| **RoCEv2** | `10-100KB` | `8.745 / 10.196 / 10.483` | `46.846 / 433.224 / 437.968` | **42.5×** |
| **RoCEv2** | `100KB-1MB` | `15.937 / 33.287 / 36.525` | `290.402 / 6235.177 / 7466.017` | **187.3×** |
| **RoCEv2** | `>1MB` | `1225.492 / 6916.707 / 7577.509` | `4862.686 / 12476.455 / 13073.069` | 完结率 `76/85 → 63/85` |
| **TCP** | `<10KB` | `27.348 / 219.359 / 220.353` | `38.278 / 204.650 / 269.362` | — |
| **TCP** | `10-100KB` | `36.379 / 358.894 / 590.544` | `48.344 / 171.141 / 233.204` | — |
| **TCP** | `100KB-1MB` | `79.332 / 493.921 / 573.708` | `164.428 / 415.788 / 431.615` | — |
| **TCP** | `>1MB` | `1582.967 / 8013.001 / 9013.768` | `1436.742 / 6147.061 / 6537.470` | 完结率 `48/53 → 48/53` |

#### (4) 字节守恒检查
- `800g_m1_incast_16to1`：`32/32` 流全部完结，`first_sent = acked = 67,108,864 B`（**100.00%**），`Retx = 0`。
- `800g_m2_incast_16to1`：`32/32` 流全部完结，`first_sent = acked = 67,108,864 B`（**100.00%**），`SwDrop = 2,288`、`Retx = 3,442`。
- `800g_*_mixed_websearch`：`acked / first_sent = 99.85%–99.93%`（差额仅为仿真结束时刻在途未确认尾流）。

#### (5) 产出数据与图表路径
- CSV：`output/stage0-baseline/summary.csv`、`output/stage0-baseline/throughput_timeseries.csv`、`output/stage0-baseline/fct_buckets.csv`
- 图表：`output/stage0-baseline/plots/stage0_800g_throughput.png`、`output/stage0-baseline/plots/stage0_800g_mode1_vs_mode2_degradation.png`

### 6. Stage 0 暴露的四大核心问题（直接驱动 Stage 1–3）
1. **800G / 1.6T 下 DCQCN 慢收敛引起的瞬时超限与锯齿**：`50 µs` 窗口峰值冲至 **`1018.03 Gbps (+27.25%)`** 与 **`1944.60 Gbps (+21.54%)`**，随后 DCQCN 暴跌至 `~270G` 并耗时 `~1 ms` 才缓慢爬回，稳态伴随周期锯齿及 `2.4万–5.2万` 次 TCP 丢包。
2. **Mode 2（共享有损队列）下 RoCEv2 崩溃与尾延迟爆炸**：TCP（Cubic / BBR）填满共享 `4 MB` 队列并触发持续交换机 ECN + 尾丢包（`1,136–9,684` 次），RoCEv2 叠加 GBN 重传放大后稳态跌至 **`8.09 Gbps`（目标 480G，-98.3%）**；即便开启 RFC 3168 ECN-Cubic 也仅恢复至 `121.34G`。混流场景 RoCEv2 `10–100KB` / `100KB–1MB` P99 FCT 恶化 **`42.5×` / `187.3×`**；16→1 Incast RoCEv2 平均 FCT 恶化 **`3.02×`**。
3. **Mode 1 严格优先级交换机瓶颈下的反向 TCP 饿死**：物理口 `800G == VM 上限` 时，未受信用约束的 Prio 3 RoCEv2 打满链路导致 Prio 0 TCP **100% 饿死（`0.00 Gbps`，混流完成 `0/183`）**，接收端 DHTB 因看不到被困在交换机的 TCP 包而误判其空闲。
4. **Incast 下 Mode 1 PFC 代价与 256B 小 MTU 退化**：Mode 1 16→1 Incast 触发 `8` 次 PFC pause（累计 `278.88 µs`、队列峰值 `6.17 MB`）；`256B` MTU 下 RoCEv2 吞吐降至 `367.79G`（低于 `480G` 目标 `-23.4%`）。

---

## Stage 1：UET RCCC 底座接入与矛盾暴露（待启动）
*(待用户确认后开始实施并补充记录)*
