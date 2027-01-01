# CoRCCC 研发与实验进度

**2027-01-01（609-12，UTC+8） · Stage 1 复审收尾（P1/P2/P3 全量补齐与原生/修正采样双环境复测）通过，停在 Stage 1。**

项目为 `jakiro-ns3`，ns-3.40，CMake/Ninja，分支 `feat/jakiro`。本轮以 `ba93f2549` 为基线。复现实验请使用包含本轮修复的版本。原始实验结果和 UE 规范 PDF 保留在本地。依据为合同、`DESIGN(CORCCC).md` 第 5.2 节、`AGENTS.md` 以及本地 `UE-Specification-1.1.pdf`。UE 细节以规范正文及表格为准。本轮验证协议行为与实验计量，不代表完整 UET 互操作认证。

| 阶段 | 状态 | 本次结果 |
| --- | --- | --- |
| Stage 0 | 基线复测通过（原生 ns-3.40 默认） | 100G 回归 21/21，3 项参考统计逐字段一致，800G/1.6T 共 20 个场景（C++ 默认恢复原生 ns-3.40 采样器，与既有基线一致） |
| Stage 1 | 复审收尾与双口径复测通过 | 75 项状态/序列化/TCP-DSCP/负例检查，8 个冒烟、12 个 MMU 准入触发 Trim 诊断、5 个 ECN/端口对照、4 个 512 KiB 固定队列阈值触发 Trim 对照、2 个原生 ns-3.40 采样器对照，全部通过独立复核 |
| Stage 2 | 未启动 | 未实现 Enhanced DHTB、租户级 `credit_rate_iso` 或隔离控制 |
| Stage 3 | 未启动 | FCT 优化及协同消融待后续评审 |
| Stage 4 | 未启动 | 全规模、鲁棒性及超卖矩阵待后续评审 |


诊断通过表示运行数据有效，基线仍存在饥饿、丢包和带宽波动。本文的数字替代旧版结论。历史文档、工作区快照及结果备份位于 `output/review-s01-ihgQyShn/before/`。

## Stage 0 · Jakiro 基线

### 实现与复现边界

- `scripts/stage0_eval.py` 通过 `--output-parent` 隔离 100G 回归目录，保留本次证据，移除对全局临时目录的通配清理。指定场景时只汇总选中的实验，未知名称及配置不匹配会报错。
- `DcbFcHelper` 按交换机、端口和实际队列预留计算 buffer。新配置显式给出 `sharedPoolBytes`，旧配置沿用原逻辑。`json-outputs.cc` 导出每台交换机 `GetSharedSize()`，逐例断言。800G 同速与 2× 接收链路均为 8,388,608 B，1.6T 为 16,777,216 B，incast 为 4,194,304 B。修复 2× 原多出 2,400,000 B、整数取整误差和跨设备累加。star17 只支持单一链路速率，传入异速接收参数会报错。
- 保留原生 RoCEv2 RC/DCQCN、TCP Cubic/BBR、DHTB 计量和交换机队列调度算法。UET 特殊优先级映射限定在携带 UET DATA 标志的路径，`rocev2-socket.cc` 与 HEAD 一致。保留 1.6T 速率解析、TCP ECN 开关、BBR 速率上限配置及 PFC/队列观测。
- `config/stage0-corccc/` 内含 14 个原场景、4 个固定桶深与发送量的 η 对照及 2 个 ECN 阈值匹配对照。种子 42。η 对照生成时逐字段比较，除 VM3 带宽和输出文件名外必须相同。

### 代码索引

| 模块 | 核心文件 | 核心类 / 关键函数 |
| :--- | :--- | :--- |
| Jakiro RX/TX 总控 | `src/dcb/model/jakiro-traffic-control.{h,cc}` | `JakiroTrafficControl`: `Send`, `Receive`, `RunM4Pipeline`, `DrainVnicRxQueue` |
| Jakiro vNIC & DHTB | `src/dcb/model/jakiro-vnic.{h,cc}`, `jakiro-dhtb-meter.{h,cc}` | `JakiroVnic`, `DhtbMeter`: `MeterRxPacket`, `MeterPacket`, `RefillBucket` |
| VxLAN & ECN 透传 | `src/dcb/utils/vxlan-header.{h,cc}`, `src/dcb/model/jakiro-parser.{h,cc}` | `VxlanHeader`, `JakiroParser`: `Encapsulate`, `ParseRx`, `AddOuterEct`, `InheritEcnToInner` |
| RCFT & M4 流表 | `src/dcb/model/jakiro-rcft-table.{h,cc}`, `jakiro-flow-tables.{h,cc}` | `RcftTable`, `RnicQpcCacheModel`, `SgRuleList`, `NftTable`, `VltTable` |
| RDMA / DCQCN | `src/dcb/model/rocev2-socket.{h,cc}`, `rocev2-dcqcn.{h,cc}`, `rocev2-l4-protocol.{h,cc}` | `RoCEv2Socket`, `RoCEv2Dcqcn`, `RoCEv2L4Protocol`: `SendPendingPacket`, `HandleDataPacket`, `ReactToCnp` |
| 交换机队列 / MMU / PFC | `src/dcb/model/dcb-traffic-control.{h,cc}`, `pausable-queue-disc.{h,cc}`, `fifo-queue-disc-ecn.{h,cc}`, `dcb-pfc-port.{h,cc}`, `dcb-pfc-mmu-queue.{h,cc}` | `DcbTrafficControl::Send`, `PausableQueueDisc::SetPaused`, `DcbPfcPort::DoSendPause`, `DcbPfcMmuQueue::CheckIngressAdmission` |
| 拓扑 / 流量 / 输出 | `src/json-util/helper/json-topology-helper.cc`, `json-application-helper.cc`, `src/dcb/model/dcb-traffic-gen-application.cc`, `src/json-util/model/json-outputs.cc` | `BuildTopology`, `InstallApplications`, `SetFlowCdf`, `OutputStats` |


### 100G 回归

21 项 Jakiro 检查通过。DHTB、STB、Inter-Jakiro 三份 `jakiroStatistics` 与修复前逐字段一致，新增 `uetDeliveredBytes`、`uetTrimWireBytes`、`uetDupBytes` 全为零。参考场景两个既有观测区间的 RoCE/TCP 均值分别为 DHTB 61.54/37.95、61.09/40.01 Gbps，STB 1.52/98.48、9.53/90.47 Gbps。Inter-Jakiro 三段各 VM 合计速率为 49.14/30.93/18.72、49.66/40.90/8.99、49.07/50.86/0.00 Gbps。

### 20 组实测

吞吐为接收 vNIC 的链路字节速率，单位 Gbps。稳态和混合流按业务期 25%–98% 的采样窗统计，incast 取总接收速率超过 1 Gbps 的窗口。峰值覆盖整个采样期。完成数按仿真终点统计，长流限时场景保留未完成流。

| 场景 | RoCE | TCP | 峰值合计 | PFC 次数 | 交换机丢包 | 重传包 | 完成/总流 |
| --- | --- | --- | --- | --- | --- | --- | --- |
| `800g_m1_cubic_steady_10_100` | 481.49 | 316.47 | 1018.03 | 0 | 0 | 36297 | 0/110 |
| `800g_m1_bbr_steady_10_100` | 481.21 | 319.99 | 1018.03 | 0 | 0 | 23958 | 0/110 |
| `800g_m1_cubic_congested_10_100` | 800.0 | 0.0 | 800.35 | 0 | 0 | 185 | 0/110 |
| `800g_m2_cubic_congested_10_100` | 8.09 | 791.91 | 800.21 | 0 | 1570 | 1936 | 0/110 |
| `800g_m2_bbr_congested_10_100` | 8.09 | 791.91 | 800.21 | 0 | 1136 | 3404 | 0/110 |
| `800g_m2_cubic_ecn_congested_10_100` | 121.34 | 678.66 | 800.65 | 0 | 514 | 880 | 0/110 |
| `800g_m1_vpc2x_mixed_websearch` | 279.75 | 378.0 | 1002.42 | 0 | 0 | 8739 | 476/490 |
| `800g_m1_cubic_mixed_websearch` | 800.0 | 0.0 | 800.61 | 0 | 0 | 210 | 303/490 |
| `800g_m2_cubic_mixed_websearch` | 203.15 | 596.84 | 800.64 | 0 | 9684 | 23173 | 463/490 |
| `800g_m1_incast_16to1` | 188.53 | 188.6 | 801.36 | 8 | 0 | 0 | 32/32 |
| `800g_m2_incast_16to1` | 137.73 | 120.77 | 801.36 | 0 | 2288 | 3442 | 32/32 |
| `1600g_m1_cubic_steady_10_10` | 962.22 | 622.91 | 1944.6 | 0 | 0 | 733 | 0/20 |
| `800g_m1_cubic_mtu256_steady` | 367.79 | 395.06 | 882.95 | 0 | 0 | 5996 | 0/20 |
| `800g_m1_cubic_ratio_1_1000` | 476.68 | 323.32 | 819.45 | 0 | 0 | 49906 | 0/1001 |
| `800g_m1_cubic_congested_10_100_eta098` | 471.71 | 313.6 | 800.35 | 0 | 2427 | 7030 | 0/110 |
| `800g_m1_cubic_congested_10_100_matched` | 800.0 | 0.0 | 800.35 | 0 | 0 | 185 | 0/110 |
| `800g_m2_cubic_congested_10_100_eta098` | 124.17 | 659.83 | 800.21 | 0 | 1127 | 6188 | 0/110 |
| `800g_m2_bbr_congested_10_100_eta098` | 8.09 | 775.9 | 800.21 | 0 | 1034 | 8932 | 0/110 |
| `800g_m1_cubic_mixed_websearch_matched` | 800.0 | 0.0 | 800.61 | 0 | 0 | 210 | 303/490 |
| `800g_m2_cubic_mixed_websearch_eta098` | 266.12 | 448.19 | 800.55 | 0 | 88 | 1217 | 478/490 |

两组 16 对 1 incast 均完成 32/32，逐流确认完整，提供量、首次发送量和确认量均为 67,108,864 B。Mode 1 有 8 次 PFC 暂停，Mode 2 有 2,288 次交换机丢包和 3,442 次重传。800G 的 2× 接收链路 Cubic 场景峰值 1,018.03 Gbps，超过 VM 上限 27.25%。

### WebSearch 同条件比较

比较 `800g_m1_cubic_mixed_websearch_matched` 与 `800g_m2_cubic_mixed_websearch`。接收链路均为 800G，共享池 8 MiB，ECN 阈值均为 512/1536 KiB。Mode 1 使用分队列及 PFC，Mode 2 使用共享有损队列。P99 只取完成流，单位 µs。无完成流的 FCT 留空。

| RoCEv2 桶 | M1 完成/总流 | M1 P99 | M2 完成/总流 | M2 P99 | M2 / M1 |
| --- | --- | --- | --- | --- | --- |
| <10KB | 50/50 | 9.369 | 50/50 | 48.068 | 5.13× |
| 10-100KB | 114/114 | 18.014 | 114/114 | 433.224 | 24.05× |
| 100KB-1MB | 58/58 | 104.093 | 58/58 | 6235.177 | 59.90× |
| >1MB | 81/85 | 1969.322 | 63/85 | 12476.455 | 6.34× |

撤回原跨链路配置的 42.5×、187.3× 单因素归因。Mode 1 的 TCP 完成 0/183，不能把空分位数当作 0 µs，长流完成率差异会影响分位数比较。

η 对照固定根桶 401,408 B、叶桶 100,352 B，固定每流字节量、负载、拓扑、阈值、种子与 TCP 类型。只将接收 VM 上限从 800 降为 784 Gbps，Mode 1 Cubic 的交换机丢包从 0 变为 2,427，Mode 2 Cubic 的 RoCE 均值从 8.09 变为 124.17 Gbps，BBR 下仍为 8.09 Gbps。撤回“100% 由单一因素导致”的结论，未独立改变重传策略。上游 WDRR 的分组和 MMU 记账疑点按 `AGENTS.md` 约束保留，不修改调度器，旧 DRR 探索数值不作为验收依据。
## Stage 1 · UE 1.1 拥塞控制与多路径诊断

### 2027-01-01 · UE 1.1 规范对齐、ns-3.40 采样器双缺陷修正与双环境/双触发口径复测

针对 `d65fe765c` 与 `ba93f2549` 两轮深度审查及隔离 A/B 闭环对照，落实以下修复（C++ 侧 `TcpRateLinux` 默认值保持 `false` 以严格保留原生 ns-3.40 基线行为；全部 Stage 1 JSON 配置显式落盘 `FixAckElapsedOrder`、`ResetInvalidDeliveryRate` 和 `FixedBatchCreditCadence`，并附带原生 ns-3.40 配对对照组）：

| 项目 | 代码位置与开关 | 修复内容及验证 |
| --- | --- | --- |
| 外层 IPv4 截断长度（UE 1.1 §4.1） | `src/dcb/model/dcb-traffic-control.cc` (`TryTrimPacket`) | Trim 后显式调用 `newIpHdr.SetPayloadSize(keepBytes)`，直连与 VXLAN 截断包外层 IP 总长与实际线长精确一致（`72/72 B`、`122/122 B`），且不改动 UDP 头以保留原 UDP Length（UE 1.1 §4.1.3）。 |
| Trim 后 CSIG 冻结与 UDP 保长（UE 1.1 §4.2.4.1.8） | `src/dcb/model/dcb-traffic-control.cc` (`UpdateInbandCsig` / 出队 CSIG 路径) | 对已携带 `IsTrimmed()` 标记的报文直接冻结 CSIG（后续跳不再改写 `csigDelayNs` 也不误记 `m_csigMarkedPkts`），同时避免重序列化 UDP 破坏原长（探针验证 `UDP 4148/4148`、`4198/4148`，`CSIG 100→100 ns`）。 |
| 已 Trim UET 报文免除交换机新增 ECN（UE 1.1 §4.1.1） | `src/dcb/model/fifo-queue-disc-ecn.cc` (`DoDequeue` / `IsUetTrimmedPacketByWire`) | 仅对携带 `IsTrimmed()` 标签或外层协议为 UDP 且目的端口匹配 UET（4793）/ VXLAN 内层 UET 的已 Trim DSCP 报文排除新增 ECN。单测遍历普通 IPv4 TCP 全部 64 个 DSCP（0–63）及 VXLAN-TCP，确认 0 误伤，同时保留无标签 UET Trim 报文的准确识别。 |
| RCCC 接收端 `k×MTU` 发证节拍（UE 1.1 §3.6.14.6） | `src/dcb/model/uet-rccc.{h,cc}`, `uet-l4-protocol.{h,cc}` (`FixedBatchCreditCadence`, 默认 `true`，JSON 显式落盘) | `OnCreditTimer` 按整批 `k×MTU`（256 B 量化对齐）推进服务周期，Mode 1 Credit CP 从 `135,251` 降至 `35,487`（**-73.8%**）。保留 `FixedBatchCreditCadence=false` 供消融。 |
| ns-3.40 上游 `TcpRateLinux` 双采样缺陷（非主机 TCP 算法改动） | `src/internet/model/tcp-rate-ops.{h,cc}` (`FixAckElapsedOrder`, `ResetInvalidDeliveryRate`，C++ 默认均为 `false`，Stage 1 JSON 显式配置并配对原生对照) | ① `FixAckElapsedOrder`：修正 `SkbDelivered` 中先算 `m_ackElapsed` 再写 `m_priorTime` 的次序错误，消除 18 ms BBR 单 MSS 在途固定点锁死（`13.7 Gbps`）；② `ResetInvalidDeliveryRate`：在 `GenerateSample` 返回无效样本（`m_priorTime==0 \|\| is_sack_reneg`、`m_interval < minRtt`）及新有效样本计算前清零旧 `m_deliveryRate`，防止 `TcpBbr::UpdateBtlBw` 复用上一次 ACK 的残留速率。因 C++ 默认保持 `false`，原生 Stage 0 20 组基线与 100G 3 份参考统计保持逐字段不变；仅在显式开启采样器修复的 Stage 0 BBR 对照下，稳态吞吐份额不变（`481.2:320.0`、`8.09:791.91`、`8.09:775.9`），交换机丢包由 `1,136/1,034` 增至 `3,672/3,458`。 |

**P1（`ResetInvalidDeliveryRate`）独立闭环对照（`FixAckElapsedOrder=true`，种子 42）：**

| Mode 2 B 组 BBR 场景 | `ResetInvalidDeliveryRate=false`（W1 / W3） | `ResetInvalidDeliveryRate=true`（W1 / W3） | 结论 |
| --- | --- | --- | --- |
| MMU 准入失败触发 Trim (6 ms) | UET 有效 `415.65`（线速 `429.45`）/ TCP `354.55` (CV `0.0146`) | UET 有效 `410.20`（线速 `423.81`）/ TCP `360.18` (CV `0.0140`) | BBR 小幅增至 `360.2`（+5.6 Gbps），方向一致 |
| MMU 准入失败触发 Trim (18 ms W3) | UET 有效 `414.97`（线速 `428.75`）/ TCP `355.25` (CV `0.0170`) | UET 有效 `407.44`（线速 `420.97`）/ TCP `363.03` (CV `0.0099`) | 18 ms 后段更稳，BBR 保持约 46.3% 超占 |
| 固定阈值 512 KiB 触发 Trim (6 ms / 18 ms W3) | UET 有效 `0.60` / `0.02` Gbps，TCP `757.70` / `758.27` | UET 有效 **`0.00` / `0.00`** Gbps，TCP **`758.29` / `758.29`** (CV `0.0033`/`0.0032`) | 观测窗口内 UET 持续零有效交付，完全消除偶发抖动 |

### 2026-12-30 · 边界复核

在上一版代码上复现四个问题，补充 19 项检查。修复后重新构建并复跑 Stage 0、Stage 1 和 10 µs 配对实验。修复前的代码与数据快照在 `output/s01-boundary-73zARvnF/before/`，变化明细在 `output/s01-boundary-73zARvnF/changes.csv`。

| 问题 | 修复及复验 |
| --- | --- |
| VXLAN 解封装 | `JakiroParser::ParseRx` 保存外层 6 位 DSCP，`JakiroTrafficControl::Receive` 仅对 UET DATA 继承 Trim 类别和实际优先级，ECN 独立按 RFC 6040 处理。不附加仿真标签，检查普通与末跳 Trim、非默认优先级、非 UET 和未裁剪数据。 |
| NSCC 快速调整 | 按 UE 1.1 第 3.6.13.5 节第 485 页，两类 Trim NACK 都在 Quick Adapt 判断前按名义长度推进 `bytes_ignored`。无 ACK 的连续 Trim 可退出忽略期。联合 RCCC 的末跳 Trim 仍不直接减窗。普通 NACK 不推进该计数。 |
| RCCC 调速 | `SetCreditRate` 在前一批发证周期已经结束时清零余数。提前调速时保留尚未支付的发送间隔。覆盖降速时仍有定时器、暂时无需求但仍在周期内、周期已经结束三种状态。 |
| 多次 Send | 未发短尾可合并，只按新增 PSN 数量计名义头开销。已发尾包长度固定，后续数据使用新 PSN。验证跨 MSS 追加、204 B 尾包重传、乱序 ACK 和完成后再次写入，累计确认 8,519 B，在途与积压归零。 |

**实验差异。** 25 个 Stage 1 场景中 23 个的汇总和吞吐时序均与上版一致，变化集中在两组独立 NSCC。相同配置、种子 42 下的数据如下。

| 场景 | 统计量 | 修复前 | 修复后 |
| --- | --- | --- | --- |
| 四源 NSCC 冒烟 | Trim 包数 | 2,271 | 2,252 |
| M2 B 组 NSCC/Cubic | 有效吞吐 Gbps | 426.7196 | 388.5817 |
| M2 B 组 NSCC/Cubic | Trim 包数 | 2,079 | 2,367 |
| M2 B 组 NSCC/Cubic | UET 线速 CV | 0.3670 | 0.4081 |

这两组变化说明此前遗漏会影响基线，单种子结果不代表普遍性能趋势。Stage 0 的汇总、FCT 分桶、吞吐时序和 8 组 10 µs 复测的两份 CSV 均与修复前逐字节一致。未启动 Stage 2。

### 规范对照与修复

| UE 1.1 依据 | 修复内容与检查 |
| --- | --- |
| 3.6.9.1–3、3.6.14，表 3-100 | `uet-header.*`、`uet-rccc.*` 使用 24 位、256 B 单位的模累计信用，内部使用 64 位字节。半模范围内拒绝陈旧、重复 CP，跨 2³² B 继续推进。非量化 32 位仅用于模拟对照。初始投机量取表中 MaxWnd。按 3.6.9.3.1 发送前检查整包名义长度，禁止信用透支。末包需求按 256 B 向上对齐，防止不足一包的余量造成停发。 |
| 3.6.14.3–7 | `UetRcccReceiver` 在队列清空时保留发证截止时刻，128 位整数计算皮秒间隔并保留余数，速率下调时重算剩余时间。多源轮转、空闲重激活、丢失 Credit CP 及重复请求均有覆盖。MTU 来自配置，短首包不改变批次。 |
| 3.6.12.2–3 | `uet-socket.*` 和 `uet-l4-protocol.*` 将载荷、CC 名义长度和物理节拍拆开。名义开销为 UDP 8 B、模型 UET 44 B 加 40 B，线长开销为直连 86 B 或 VXLAN 136 B。RTO 后迟到 ACK 撤销重传需求，只结算一次在途量。按 PSN 与时间戳识别失效 NACK。 |
| 3.6.13.4–6 | `uet-nscc.*` 修正低时延 CE、高时延无 CE 的公平增加、按 RTT 限制乘性减窗、周期增加及 quick adapt 实收量门控。推断丢包扣一包，联合 RCCC 的末跳 Trim 不直接减窗。按 PDC 累计接收反馈驱动增窗，按 PSN 实际生命周期结算在途量。CSIG 缺失达阈值后回退 RTT。 |
| 3.6.14.1 | CCC_ID 按源目的 FEP 对分配，限制为 8 位。RUD 同对同 TC 聚合，ROD 每 PDC 独立绑定。模拟期内 ID 耗尽显式拒绝。RUDI/UUD 配置不接入信用池，当前未实现其完整数据面。 |
| 3.5 及 3.6.14、4.2.9.3 | 普通 Trim 和末跳 Trim 使用不同 DSCP，转高优先级。`disableLastHopUetEcn=true` 只禁止末跳新增 UET CE，保留核心网已打标记和 TCP 行为。NSCC 对照沿用相同端口配置。只更新正向 DATA 的 CSIG，直连和 VXLAN 都验证了回程无法改写或凭空产生反射样本。 |
| 3.6.12–14，设计文档 5.2 | `uet-pcm-load-balancer.*` 分开记录反馈惩罚、自然轮转、反馈强制变化的实际 UDP 源端口及首台叶交换机实测出口变化。来源标签只用于诊断，决策只读协议事件。`jakiro-vnic.*` 按采样窗口分别输出线长、Trim 头、重复载荷和去重后的新交付量。 |


**专项检查共 75 项**（含 `stage1_state_tests.cc` 72 项断言与 `test_stage1_state.py` 3 项负例拒绝；新增直连/VXLAN Trim 线级序列化与 CSIG 冻结、普通 TCP 0–63 全 DSCP 与 VXLAN-TCP ECN 保护、无标签 UET Trim 排除、`k×MTU` 批量合并，以及 `TcpRateLinux` 默认值与 `FixAckElapsedOrder` / `ResetInvalidDeliveryRate` 正反开关单测）。`TestExpiredRemainder` 在 `k×MTU` 固定节拍（`16384 B / 560 Gbps = 234.1 ns`）下同时断言 100 ns 未过期与 300 ns 已过期清零。800G、CreditRate=0.1、k=4、测试名义 MTU 4,096 B 下的分片/整批授信、1.6T、双源降速和已挂定时器的降速检查均通过。接收窗口为 65,536 个 PSN，区间端点合并避免按包扫描，哈希查找是平均 O(1)，不作最坏情况硬件时延保证。

### 8 组冒烟

各组须满足预期流数及 CCC 数、逐流确认、供给等于确认等于去重交付、交换机 Trim 等于接收 Trim 等于 NACK 等于重传，以及无残余重传、RTO、信用超时或交换机丢包。通过时返回 0，断言失败返回非零。速率均为 Gbps，活跃窗口取 50 µs 样本内总速率至少 1 Gbps，FCT 列按总载荷除以首发至最后完成时间计算。

| 场景 | 完成/总流 | CCC | 守恒字节 | Trim | Credit CP | 活跃窗线速 | 活跃窗载荷 | 按完成时间的载荷速率 |
| --- | --- | --- | --- | --- | --- | --- | --- | --- |
| `smoke_rccc_single` | 1/1 | 1 | 40000000 | 0 | 2378 | 734.72 | 711.1111 | 759.1087 |
| `smoke_rccc_dual_ccc_agg` | 5/5 | 2 | 80000000 | 278 | 4823 | 778.30 | 752.9412 | 758.9053 |
| `smoke_rccc_trim_recovery` | 4/4 | 4 | 80000000 | 781 | 4883 | 778.94 | 752.9412 | 757.2701 |
| `smoke_nscc_standalone` | 4/4 | 4 | 80000000 | 2252 | 0 | 780.82 | 752.9412 | 756.5262 |
| `smoke_nscc_rccc_joint` | 4/4 | 4 | 80000000 | 754 | 4871 | 778.91 | 752.9412 | 759.4979 |
| `smoke_rccc_1600g_mtu256` | 1/1 | 1 | 4000123 | 0 | 2732 | 980.04 | 640.0197 | 828.1828 |
| `smoke_rccc_matched` | 4/4 | 4 | 80000000 | 745 | 4876 | 778.90 | 752.9412 | 759.9154 |
| `smoke_rod_binding` | 5/5 | 5 | 80000000 | 163 | 4822 | 778.15 | 752.9412 | 766.3533 |

单流的 734.72、711.11 和 759.11 Gbps 来自不同计量口径。1.6T 小包场景含 15,626 个包和 123 B 尾包，6,125,259 B 线长恰好等于 4,000,123 B 载荷加每包 136 B。该项检查短流字节核算，不能用作 1.6T 饱和吞吐结论。

四源对照统一 Trim 阈值 256 KiB、非量化 CSIG，除拥塞控制模式和输出路径外配置相同。RCCC、NSCC、联合模式 Trim 分别为 745、2,252、754，NSCC/RCCC 约 3.02×。

### 12 组 MMU 准入触发 Trim 诊断、5 组 ECN/端口对照、4 组固定阈值（512 KiB）触发 Trim 对照与 2 组原生 ns-3.40 采样器对照

四主机 Leaf-Spine，800G，VM 上限 784 Gbps，4 条 UET 长流与 20 条 TCP 长流，种子 42。UE 1.1 §4.1 允许在静态或动态缓冲区准入失败时触发 Trim，因此同时评估两种合法触发口径：**MMU 准入失败触发 Trim（`trimThreshBytes = 0`，`diag_*`）** 与 **固定队列阈值触发 Trim（`trimThreshBytes = 512 KiB`，`diag_thresh512k_*`）**。主矩阵显式启用修正后的 `TcpRateLinux` 采样器（`FixAckElapsedOrder=true, ResetInvalidDeliveryRate=true`），并附带两组原生 ns-3.40 采样器配对对照（`control_stockns3_*`，双开关显式为 `false`）。A 组关闭 DHTB，B 组沿用朴素 Jakiro。`control_noce` 相对对应 B 组仅关闭本地 UET 标记，TCP 丢包策略、PCM 算法与末跳配置不变。`control_single_port` 仅将熵端口数设为 1。未使用每 VM 信用调节。

速率与线速 CV 统计业务开始后 (1.0, 5.9] ms 的 98 个 50 µs 窗，包含零载荷窗口。单位 Gbps，TCP 为线速。Trim、CP、惩罚和切换计数覆盖整段 6 ms。受限于截止时间，诊断只验证确认量 ≤ 去重交付 ≤ 提供量，`byte_conserved` 记为 N/A。下表的“本地端口/出口”分别是仅由本地 CE 引起的强制换端口次数和可观测的首叶换出口次数（不含自然轮转）。

| 场景 | UET 线速 | 有效载荷 | Trim 线速 | 线速 CV | TCP | Trim 包 | Credit CP | 惩罚 | 强制换端口 | 本地端口/出口 |
| --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- |
| `diag_grpA_m1_rccc_cubic` | 800.00 | 774.2878 | 0.0 | 0.0004 | 0.00 | 0 | 35487 | 0 | 0 | 0/0 |
| `diag_grpB_m1_rccc_cubic` | 800.00 | 774.2878 | 0.0 | 0.0004 | 0.00 | 0 | 35487 | 56399 | 295 | 295/157 |
| `diag_grpB_m1_nsccrccc_cubic` | 800.00 | 774.2878 | 0.0 | 0.0004 | 0.00 | 0 | 35487 | 56399 | 295 | 295/157 |
| `diag_grpA_m1_rccc_bbr` | 800.00 | 774.2878 | 0.0 | 0.0004 | 0.00 | 0 | 35487 | 0 | 0 | 0/0 |
| `diag_grpB_m1_rccc_bbr` | 800.00 | 774.2878 | 0.0 | 0.0004 | 0.00 | 0 | 35487 | 56399 | 295 | 295/157 |
| `diag_grpA_m2_rccc_cubic` | 404.84 | 389.8188 | 2.0787 | 0.5128 | 395.15 | 10444 | 27346 | 0 | 0 | 0/0 |
| `diag_grpB_m2_rccc_cubic` | 477.76 | 462.4100 | 0.0 | 0.1485 | 318.08 | 0 | 33818 | 4059 | 201 | 201/95 |
| `diag_grpB_m2_nsccrccc_cubic` | 450.04 | 435.5737 | 0.0 | 0.1372 | 335.17 | 0 | 27160 | 2028 | 87 | 87/47 |
| `diag_grpA_m2_rccc_bbr` | 402.91 | 389.9593 | 0.0 | 0.0053 | 397.10 | 0 | 35283 | 0 | 0 | 0/0 |
| `diag_grpB_m2_rccc_bbr` | 423.81 | 410.1952 | 0.0 | 0.0140 | 360.18 | 0 | 35329 | 0 | 0 | 0/0 |
| `diag_grpA_m2_nscc_cubic` | 101.38 | 97.9496 | 0.1814 | 0.7187 | 698.61 | 821 | 0 | 0 | 0 | 0/0 |
| `diag_grpB_m2_nscc_cubic` | 460.38 | 445.5846 | 0.0 | 0.1237 | 327.36 | 0 | 0 | 2320 | 128 | 128/59 |
| `control_noce_m1_rccc_cubic` | 800.00 | 774.2878 | 0.0 | 0.0004 | 0.00 | 0 | 35487 | 0 | 0 | 0/0 |
| `control_noce_m1_rccc_bbr` | 800.00 | 774.2878 | 0.0 | 0.0004 | 0.00 | 0 | 35487 | 0 | 0 | 0/0 |
| `control_noce_m2_rccc_cubic` | 462.48 | 447.4036 | 0.2207 | 0.2558 | 324.32 | 994 | 31167 | 341 | 2 | 0/0 |
| `control_noce_m2_rccc_bbr` | 423.81 | 410.1952 | 0.0 | 0.0140 | 360.18 | 0 | 35329 | 0 | 0 | 0/0 |
| `control_single_port` | 800.00 | 774.2878 | 0.0 | 0.0004 | 0.00 | 0 | 35487 | 56400 | 0 | 0/0 |
| `diag_thresh512k_grpA_m2_rccc_cubic` | 25.71 | 0.0000 | 25.7068 | 0.0160 | 774.30 | 141323 | 35484 | 16244 | 205 | 0/0 |
| `diag_thresh512k_grpA_m2_rccc_bbr` | 25.71 | 0.0000 | 25.7090 | 0.0022 | 774.29 | 140723 | 35479 | 0 | 0 | 0/0 |
| `diag_thresh512k_grpB_m2_rccc_cubic` | 461.68 | 436.0083 | 11.1984 | 0.1647 | 328.18 | 65656 | 35250 | 2465 | 162 | 161/80 |
| `diag_thresh512k_grpB_m2_rccc_bbr` | 25.71 | 0.0000 | 25.7074 | 0.0033 | 758.29 | 140721 | 35478 | 0 | 0 | 0/0 |
| `control_stockns3_m2_rccc_bbr` | 472.86 | 457.6686 | 0.0 | 0.0127 | 314.43 | 0 | 35431 | 452 | 20 | 20/12 |
| `control_stockns3_thresh512k_m2_rccc_bbr` | 305.85 | 280.2132 | 16.3353 | 0.8903 | 483.46 | 96064 | 35426 | 9467 | 176 | 176/100 |

- **Mode 1**：严格优先级 + 满速 RCCC 使 A/B 两组 TCP 稳态均为 `0.00 Gbps` 饥饿；B 组朴素 DHTB 对超限 UET 产生 `56,438` 次本地 CE、`56,399` 次惩罚、`295` 次强制换源端口及 `157` 次首叶无效换出口，但无任何限速效果。关闭本地 CE 或锁定单端口后无效换路归零，TCP 仍完全饥饿。
- **Mode 2（MMU 准入失败触发 Trim，`trimThreshBytes=0`）**：
  - **A 组裸跑**：无隔离机制。UET vs BBR 约 50:50（`402.91 : 397.10`）；UET vs Cubic 为 `404.84 : 395.15`，伴随队列锯齿（CV `0.5128`）、`10,444` 次 Trim 与 `3,205` 次交换机丢包；独立 NSCC 被 Cubic 压制至 `101.38 : 698.61`。
  - **B 组朴素 Jakiro + BBR（修正采样器 vs 原生 ns-3.40）**：开启采样器修正后，20 条 BBR 在共享队列中使 UET 仅拿到 `423.81 Gbps`（低于 `470.4 Gbps` 配额），BBR 借 Work-conserving 根桶超占至 `360.18 Gbps`（超出 `313.6 Gbps` 目标 **+14.9%**，实得 54.1%:45.9%，18 ms 后段维持 `420.97 : 363.03`）；而在原生 ns-3.40 采样器对照（`control_stockns3_m2_rccc_bbr`）中因时间戳错位 BBR 退让至 `314.43 Gbps`。
  - **B 组朴素 Jakiro + Cubic**：均值接近 60:40（`477.76 : 318.08`），但触发 `4,009` 次本地 CE 与 `201/95` 次无效换端口/出口，线速 CV `0.1485`（10 µs 窗 `0.2065`）。
- **Mode 2（固定队列阈值 512 KiB 触发 Trim）**：
  - **A 组**：队列常驻 512 KiB 以上导致 UET 在 Cubic 和 BBR 下均落入持续 Trim 重传循环，稳态有效载荷 `0.00 Gbps`（`25.71 Gbps` 纯 Trim 头）。
  - **B 组 + BBR（修正采样器 vs 原生 ns-3.40）**：原生 ns-3.40 采样器对照（`control_stockns3_thresh512k_m2_rccc_bbr`）在 6 ms 窗出现高 CV `0.8903` 并在 18 ms 后段因单 MSS 固定点缺陷跌至 `13.80 Gbps`；修正采样器后，提前 Trim 使到达 VM3 的 UET 流量仅 `25.71 Gbps`，Work-conserving DHTB 误判 UET 空闲并将剩余 `758.29 Gbps` 配给 BBR（仅丢 2.1% 超限包），导致在 6 ms 与 18 ms 观测窗口内 UET 持续饥饿（有效载荷 `0.00 Gbps`，Trim `140,721` / `424,269` 次）。
- 所有诊断的未解析换路与信用超时均为 0。首叶出口由本拓扑的固定 PerFlow ECMP 映射观测，不外推为任意网络的完整逐跳路径。

### 10 µs 采样复核

在 8 组 MMU 准入触发 Trim 的 RCCC 本地 ECN 开关配对实验中，额外按 10 µs 采样，接近该拓扑四跳往返的 8 µs 传播时延。每组 490 个窗口，逐五窗合并后，载荷、Trim 和重复字节与主实验 98 个窗口逐项相等，传输层汇总计数全部一致。Mode 1 四组线速 CV 均为 `0.0019`；Mode 2 Cubic 开启/关闭本地 CE 分别为 `0.2065` / `0.3015`；Mode 2 BBR 两组均为 `0.0295`。

## 复现与证据

在项目根目录执行。测试专用 C++ 翻译单元使用 `-fno-access-control` 直接校验内部状态，仿真目标沿用项目构建设置。

```bash
CCACHE_DIR="$PWD/../.ccache" ./ns3 build rdma-simulator -j 16
python3 scripts/stage0_eval.py export-configs
python3 scripts/stage0_eval.py suite --jobs 20
python3 scripts/test_stage1_state.py
python3 scripts/stage1_eval.py --jobs 24
python3 scripts/test_stage01_results.py --reference-stage0 output/review-s01-ihgQyShn/before/stage0-baseline
python3 scripts/stage1_sampling.py --jobs 8
```

- Stage 0 的 `output/stage0-baseline/` 保存 `summary.csv`、`throughput_timeseries.csv`、`fct_buckets.csv`、`plots/`、`configs/`、`raw/` 和 `regression-100g/`。仅重算用 `python3 scripts/stage0_eval.py suite --which stage0-800g --analyze-only`。
- Stage 1 的 `config/stage1-corccc/` 保存 31 个配置（8 冒烟 + 12 MMU 准入触发诊断 + 5 ECN/端口对照 + 4 固定 512 KiB 阈值触发对照 + 2 原生 ns-3.40 采样器对照），全部显式声明 `TcpRateLinux` 与 `FixedBatchCreditCadence` 开关。`output/stage1-uet/` 保存原始 JSON、`stage1_summary.csv`、`stage1_timeseries.csv` 和 `stage1_diag_plots.png`。仅重算用 `python3 scripts/stage1_eval.py --reanalyze`。
- 10 µs 补充实验的独立配置、原始 JSON、`summary.csv` 与 `timeseries.csv` 见 `output/stage1-uet/fine-10us/`。
- 复核脚本对全部 51 组配置（Stage 0 20 组 + Stage 1 31 组）及原始 JSON 做一致性校验，重新计算每组链路字节、去重载荷、Trim 与重复字节，对照全部 98 个稳态窗口，并校验全部配对单变量配置及显式采样器/节拍开关字段。

### 能力边界

当前为 ns-3 的 UET 行为仿真，使用 44 B 逻辑头与模拟标签。ROD 仅覆盖独立 CCC 绑定，未验证完整有序交付、FEP 连接关闭及 ID 循环复用、主机服务时延与接收端限窗的全部组合。未运行完整 OSCAR 或大规模压力矩阵。设计文档 1.1 与 5.2 的后续 FCT 目标 50% 和 5% 存在差异，本轮未据此判定。

## Stage 2 · 未启动

停在 Stage 1，等待用户确认。
