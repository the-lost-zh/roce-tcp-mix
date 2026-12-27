# ByteDance Jakiro (`SIGCOMM '25`) 软件数据面架构设计与映射文档 (`DESIGN.md`)

> **目标论文**：Yirui Liu et al., *ByteDance Jakiro: Enabling RDMA and TCP over Virtual Private Cloud*, ACM SIGCOMM 2025（已核对全文 15 页及 Appendices A/B/C：`/home/zhguo/.gemini/antigravity/scratch/字节jakiro.pdf`）
> **基础代码库**：`OSCAR` (`ns-3.40` 离散事件网络仿真器，工作区 `/home/zhguo/.gemini/antigravity/scratch/jakiro-ns3`，分支 `feat/jakiro`)
> **当前阶段**：阶段二（软件数据面架构映射与修改清单，**尚未修改任何 C++ 源文件**）

---

## 0. Step 1 代码库探测与论文对齐缺口清单（先读不改结论）

结合论文全文（§1–§9 及 Appendices A–C）与当前工作区 `ns-3.40` 代码库扫描，结论如下：

### 0.1 现有基础设施可复用性确认
1. **双协议同节点共存链路**：
   - 当前代码库使用 `DcbNetDevice` + `DcbChannel`（替代旧版 `ns-3.19` 的 `QbbNetDevice`）和 `RoCEv2Socket` + `RoCEv2L4Protocol`（替代 `RdmaHw`）。
   - `DcbStackHelper::InstallHostStack()`（`src/dcb/helper/dcb-stack-helper.cc:353-362`）已在每个 Host 节点同时挂载 **RoCEv2 栈**（内置 `RoCEv2Dcqcn`）与 **原生 TCP 栈**（`TcpSocketBase`，内置 `TcpCubic`、`TcpDctcp`、`TcpLinuxReno`）。两者在 `Ipv4L3Protocol` 之下汇入同一个 `TrafficControlLayer` 和同一个物理 `DcbNetDevice`，与论文 Figure 2(a) 中“单块 Jakiro PCIe VF 同时抽象出 Ethernet 接口（TCP）与 RDMA 接口（RoCEv2）并接入同一 vSwitch 数据面”的模型天然同构。
2. **物理网络双优先级隔离支持**：
   - 论文 §9（*Congestion control and in-network traffic handling*，p.124）明确指出：字节跳动生产网在物理交换机内将 **TCP 与 RoCEv2 分配至两个独立的优先级频段（distinct priority bands）**，不同租户共享同一优先级频段并由 DCQCN 保证流级公平。现有 `PausableQueueDisc` + `DcbPfcPort`（`EnableVec` 位图）天然支持为 RoCEv2 开启无损优先级（如 Priority `3`）而为 TCP 使用有损优先级（Priority `0`）。

### 0.2 现存缺口与兼容性障碍（架构设计解决清单）
| 编号 | 代码库现状与位置 | 与论文机制的冲突 / 障碍 | 本设计解决方案 |
| :--- | :--- | :--- | :--- |
| **G1** | `1 Host = 1 IP`，无 VPC 隧道与多 vNIC 抽象 | 无法表达论文中的 `(VIP, VNI)` 租户隔离、VXLAN 封装及同一物理机挂载多块 `Jakiro`（如 Fig. 4b 的 `VM3-1/2/3`、Fig. 14a 的单机 3 VM）。 | 派生宿主机 `JakiroTrafficControl : public TrafficControlLayer`，利用 `Ipv4Interface` 多地址能力在同一物理 `DcbNetDevice` 上绑定 1 个物理 VTEP `PIP` + 多个租户 `VIP`（每个 `VIP` 对应一个 `JakiroVnic` 实例），零虚拟节点跳数污染。 |
| **G2** | `switch-node.cc:112`<br>`ipv4-global-routing.cc:646`<br>`dcb-hpcc-port.cc:117` | 原代码硬编码 `udpH.GetSourcePort() == 4791` 识别 RoCEv2。开启 VXLAN 后外层为 `UDP DstPort=4789`、外层 `SrcPort` 为内层流哈希熵，物理交换机自动走标准 UDP ECMP 分支；但内层分类必须按 `DstPort == 4791` 识别。 | `JakiroParser` 按 `Inner UDP DstPort == 4791` + `12B BTH` 识别 RoCEv2；关闭 `M1` 时原路径零改动。 |
| **G3** | `dcb-net-device.h:263`<br>`ipv4-l3-protocol.cc:1010` | 默认 `MTU = 1500B`（论文 §7.3 测试使用 `4KB` MTU）。若在客机 IP 层之上加 `50B` VXLAN 会触发 IPv4 分片。 | 在 `Ipv4L3Protocol` 之下（`JakiroTrafficControl`）做 VXLAN 封装/解封装，客机不分片；开启 `M1` 时底层物理口 MTU 支持设为 `4096B`（或 `9000B`），`+50B` VXLAN 开销真实计入物理链路发包时延与交换机缓存统计。 |
| **G4** | `rocev2-header.h:95`<br>`rocev2-l4-protocol.h:35`<br>`dcb-base-application.cc:254` | 1) 论文 §5 Eq.(1) 证明标准 BTH 不含 `sQPN`，故 `RCFT` 必须以 `(VIP_i, dVIP, dQPN)` 为 3-tuple Key；但 OSCAR 默认接收端所有流共用 `DEFAULT_DST_QP = 100`，导致不同 RC QP 的 `dQPN` 相同；<br>2) TCP 接收端硬编码绑定 `:200`，单机多 VM TCP 会冲突。 | 1) 在 `RoCEv2L4Protocol` / `DcbBaseApplication` 增加可选每连接独立 `dQPN` 分配（接收端解复用兼容映射回监听 Socket），使 BTH 中的 `dQPN` 与真实 RNIC 一样具备 VF 内唯一性，严格复现论文 Eq.(1) 的 `(VIP_i, dVIP, dQPN)` 1:1 映射！<br>2) 支持 TCP 按 `(LocalVip, TcpDstPort)` 独立绑定监听。 |
| **G5** | `json-outputs.cc:221` 缺少 RX 实时吞吐采样 | 1) 持续流在 `stopTime` 截断时 `nFct == 0` 除零崩溃；<br>2) 论文 Fig. 4(c)/(d)、Fig. 8(b)、Fig. 13 均需测量 VM 端 `RoCEv2_RX` / `TCP_RX` / `TX` 随时间变化的吞吐曲线。 | 修复 `nFct > 0` 保护；在每个 `JakiroVnic` 内置滑动时间窗计数器，直接输出 `RoCEv2_TX/RX` 与 `TCP_TX/RX` 时序数据到 JSON。 |

---

## 1. 硬件到软件的等价映射表与物理排除边界

### 1.1 论文 Figure 2(b) 硬件卸载流水线 $\rightarrow$ 软件等价映射表

对照论文 **Figure 2(b)（p.117）** 中编号 `① ~ ⑤` 的核心硬件卸载组件（NVIDIA BlueField-3 / ConnectX-7 ASAP² eSwitch + ARM SoC 慢路径）：

```
[论文 Figure 2(b) TX Pipeline]
  RoCEv2 from RNIC ──> [① NFT] ──> (RC?) ──Y──> [② RCFT] ──> [④ add ECT] ──> [③ VLT (VXLAN Encap)] ──> Physical Network
                          │                  N ─────────────────┘                  │
                       (miss)               (miss -> SW quota check/drop)       (miss)
                          └──> [SW Path: SG -> VRT -> NFT / RCFT / VLT] <──────────┘
  TCP from VM      ──> [TCP Pipeline: SG -> VRT -> TX Shaper -> VLT (VXLAN Encap)] ───────────────────> Physical Network

[论文 Figure 2(b) RX Pipeline]
  RoCEv2 + VXLAN   ──> [VXLAN Decap + ① NFT] ──> (RC?) ──Y──> [② RCFT] ──> [④' ECN inherit] ──┐
  TCP + VXLAN      ──> [TCP Pipeline: VXLAN Decap + SG/NFT + ECN inherit] ─────────────────────┼──> [⑤ DHTB] ──> To RNIC / VM
```

| 论文硬件/SoC 组件 (Fig. 2b 编号) | 论文中的硬件卸载职责 | `jakiro-ns3` 软件等价实现与数据结构 | 代码挂载点 |
| :--- | :--- | :--- | :--- |
| **Jakiro PCIe VF & TX Hardware Shaper** (§2.3, §4.2) | 单块 VF 同时承载 VM 的 TCP 与 RoCEv2；TX 端通过 RNIC 硬件 Shaper 限制单块 Jakiro 的总发送带宽 $C^i$（§4.2 指出 TX 端无需 DHTB，协议间发送占比由租户应用自行决定）。 | `class JakiroVnic`：绑定唯一 `(vnicId, vni, vip, innerMac, C_tx, C_rx)`；TX 侧可选启用单桶总速率上限器模拟 RNIC TX Hardware Shaper（如 Fig. 4c 前 20s 的 `80G/20G` 发送限速）。 | `JakiroTrafficControl` 内的 `m_vnics` 容器。 |
| **① `NFT` (Normal Flow Table)** + 慢路径 `SG` / `VRT` (§3.2, §6) | 硬件快路径第 1 级流表，承载由软件慢路径 Security Group (`SG`) 与 VPC Routing Table (`VRT`) 编译下发的匹配规则。 | `class NftTable`：快路径哈希流表缓存 + 慢路径 `SgRuleList` / `VrtTable`；支持控制面 `ProactiveUpdate`（直接同步更新快表）与传统 `FullUpCall` 对照模式。 | `M4` 模块（TX/RX 首级匹配）。 |
| **② `RCFT` (RC Flow Table)** + 硬件流老化定时器 (§5 Eq.1) | 硬件快路径第 2 级流表：按 BTH Opcode 过滤出 RC 报文，匹配 3-tuple `(VIP_i, dVIP, dQPN)`；首包 Miss 上送软件路径检查该 Jakiro 的 RC QP 配额，超额直接丢包，未超额下发硬件表并挂载超时定时器回收。 | `class RcftTable`：`alignas(64) RcftEntry` 开放寻址哈希表 + $O(1)$ 侵入式双向超时链表；首包 Miss 检查 `activeQpCount < qpQuota`，超额 `DROP` 并向日志上报事件（对应 §9 *Event reporting*）。 | `M3` 模块（仅对 BTH RC Opcode 生效，UD/DCT/TCP 自动旁路）。 |
| **③ `VLT` (VM Location Table)** & VXLAN 引擎 (§2.2, §3.2) | 硬件快路径第 3 级流表：查询 `dVIP -> (DstHostPIP, VNI, DstMAC)`，完成外层 VXLAN 封装并将元数据中的 ECT 写入外层 IP 头。 | `class VltTable`（RCU 只读快照表）+ `class VxlanHeader` (8B) + `JakiroParser`。 | `M1` 模块（TX 封装出口 / RX 解封装入口）。 |
| **④ `add ECT` (TX) & ④' `ECN inherit` (RX)** (§3.2, §4.1) | TX 侧在 `RCFT` 后向元数据打 `'10'` 或 `'01'` ECT 并在 `VLT` 写入外层 VXLAN IP 头，使物理交换机可在外层标 `CE`；RX 侧在进入 `DHTB` 前将外层 IP ECN 继承至内层 IP 头。 | `JakiroParser::AddOuterEct()`（TX 置 `ECT(1)`/`ECT(0)` 到外层 `Ipv4Header`）与 `JakiroParser::InheritEcnToInner()`（RX 合并外层 `CE` 到内层 `Ipv4Header`）。 | `M1` 模块（串联物理交换机 ECN 与端侧 DHTB ECN）。 |
| **⑤ `DHTB` (Distributed Hierarchical Token Bucket)** (§4.2, Fig. 3) | RX 侧 3 节点无队列双色令牌桶（2 个 Leaf TB `Green/Yellow` + 1 个 Root TB `Green/Red`）+ 选择性背压决策器：仅对 `"Yellow & Red"`（Greedy 态）触发反馈——RoCEv2 内层标 `ECN_CE`（驱动硬件 DCQCN 回 CNP 降速），TCP 执行 `drop`。 | `class DhtbMeter`：3 个独立 `alignas(64) TwoColorTokenBucket`（零物理排队缓冲、无父子桶状态依赖）+ `SelectiveFeedback()`；内置 `STB`（单桶）模式供 Fig. 4(c) 直接对比。 | `M2` 模块（位于 RX Pipeline `④' ECN inherit` 之后、上交 RNIC/VM 之前）。 |
| **RNIC On-Chip QPC/Flow Cache Contention** (§5, Appendix C) | 物理 RNIC 片上缓存有限，当并发活跃 RC QP 超过阈值时缓存缺失率上升，导致同卡其他正常 VM 吞吐下降 33%~40%（Fig. 14c）。 | `class RnicQpcCacheModel`（宿主机物理 RNIC 级共享组件）：基于整机已放行活跃 RC QP 总数计算缓存缺失率惩罚，校准复现 Fig. 5 与 Fig. 14(c)。 | `M3` 模块宿主机共享层。 |

### 1.2 不在本次软件原型范围内的底层物理特性（显式排除项）
1. **IOMMU + 直接 MTT 物理地址翻译与 SR-IOV VF 内核驱动 GID-to-VIP 替换**（§2.3）：ns-3 中 `RoCEv2Socket` 原生已直接使用 IPv4 地址（即 `VIP`）构造包头，无需模拟客户机内核 `mlx5_ib` 驱动的 GID 表映射与物理页表 DMA。
2. **PCIe Root Complex 拓扑与 GPU Direct RDMA (GDR) 带宽退化**（§9 Fig. 10，2×200G CX7 下 GDR 降至 255Gbps 的 PCIe 根复合体瓶颈）及 **RDMA READ/WRITE/SEND 微秒级绝对硬件流水线延迟差**（§7.3 Fig. 6 的 `0.68 us` / `1.28 us` ASIC 管线常数）。
3. **用户态 Verbs 拦截库（KRCORE / Justitia / Libfabric / NCCL）二进制共部署**（§2.1）：架构上严格保持数据面纯包头操作（Interception-free），不引入外部 C 库。
4. **生产网异构服务器/RNIC 微秒级主机内部抖动引发的额外 PFC**（§8 *Higher than expected PFCs*）：物理链路 PFC 直接使用现有 `DcbPfcPort` 标准模型，不人为注入硬件周期性 Cache Flush 抖动（除非专门做扩展实验）。

---

## 2. 模块化拆解、Feature Flag 与精确算法公式

所有新增逻辑受 4 个独立模块开关控制，置于 JSON `"jakiroConfig"` 中；关闭开关时 **100% 退回原版 OSCAR Baseline**。

### 2.1 Feature Flag 配置结构
```json
"jakiroConfig": {
    "enabled": false,
    "enableM1Vxlan": false,
    "enableM2Dhtb": false,
    "enableM3Rcft": false,
    "enableM4SgNft": false
}
```
- 当 `enabled == false`（或 `M1~M4` 全 `false`）时，Host 节点安装原版 `ns3::TrafficControlLayer`，代码零介入。
- 当任一子模块单独开启时，统一通过栈上 `JakiroPktMeta` 传递解析结果（例如关闭 `M1` 仅开 `M2` 时，可直接在纯裸 IPv4 拓扑上复现论文 Fig. 4(a)/(c) 的 *"plain test environment"* DHTB 实验！）。

---

### 2.2 四大模块精确算法设计

#### M1：`VxLAN` + 内层 `TCP / RoCEv2 (UDP 4791 + 12B IB BTH)` 解析分类与 `④ / ④'` ECN 传递
1. **协议分类准则**：
   - 外层识别：`Outer IPv4 Proto == 17 (UDP)` 且 `Outer UDP DstPort == 4789` $\rightarrow$ 判定为 VXLAN 报文，提取 24-bit `VNI`。
   - 内层识别（或 `M1` 关闭时的裸包识别）：
     - `Inner IPv4 Proto == 6` $\rightarrow$ `JakiroProto::TCP`；
     - `Inner IPv4 Proto == 17` 且 `Inner UDP DstPort == 4791` $\rightarrow$ `JakiroProto::ROCEV2`，继续解析紧随其后的 `12B RoCEv2Header (IB BTH)`。
2. **BTH RC 报文判定准则（严格遵循论文 §5 与 IB Spec Vol.1 R1.2.1 p.238）**：
   - IB BTH `Opcode` 高 3 位（`opcode >> 5`）定义传输服务类型：`0b000` (`0x00..0x1F`) 为 **RC (Reliable Connection)**，`0b001` 为 UC，`0b010` 为 RD，`0b011` (`0x64` `UD_SEND_ONLY`) 为 **UD**，`0b100` (`0x80` `CNP`) 为拥塞控制帧。
   - 因此判定条件为：`isRcPacket = ((bthOpcode >> 5) == 0b000)`（涵盖 `RC_SEND_ONLY = 0x04`、`RC_ACK = 0x11`、RDMA WRITE/READ 等全部 RC 操作码），而 `UD`（`0x64`）与 `CNP`（`0x80`）自动走 Figure 2(b) 的 `RC? -> N` 分支旁路 `RCFT`！
3. **`④ add ECT` 与 `④' ECN inherit` 逻辑（§4.1）**：
   - **TX `④ add ECT`**：对经过 `RCFT` 后的 RoCEv2 报文确保内/外层 IPv4 ECN 置为 `ECT(1) (0b01)` 或 `ECT(0) (0b10)`，并在 `VLT` 封装 VXLAN 时写入外层 IPv4 头（TCP 若启用 DCTCP/ECN 同样复制内层 ECN 至外层）。
   - **RX `④' ECN inherit`**：在到达 `DHTB` 之前，若 `Outer IPv4 ECN == CE (0b11)`，将 `CE (0b11)` 覆写至 `Inner IPv4 Header`（若内层为 `Not-ECT` 则按 RFC 6040 丢弃），随后交由 `⑤ DHTB` 按需进一步打 `CE` 标。

---

#### M2：`DHTB` 分布式分层令牌桶与加权公平 QoS（§4.2，Figure 3）
1. **参数与权重计算公式（对齐论文 §4.2 符号体系）**：
   对第 $i$ 块 Jakiro vNIC，设预定义总带宽上限为 $C^i$（bps），RoCEv2 与 TCP 的归一化预定义权重分别为 $w^i_{\text{RoCEv2}} \in [0, 1]$、$w^i_{\text{TCP}} \in [0, 1]$ 且满足：
   $$w^i_{\text{RoCEv2}} + w^i_{\text{TCP}} = 1 \quad \left(\text{若输入任意正权重 } \tilde{w}_1, \tilde{w}_2 \text{ 则自动归一化 } w^i_k = \frac{\tilde{w}_k}{\tilde{w}_1 + \tilde{w}_2}\right)$$
   3 节点 DHTB 中三个双色令牌桶（Two-Color TB）的速率配置精确为：
   - **Leaf Bucket 1（RoCEv2 保底桶）**：承诺速率 $R^i_{1,\text{assured}} = w^i_{\text{RoCEv2}} \cdot C^i$，输出颜色 $\text{Tag}_1 \in \{\text{Green (borrowed)}, \text{Yellow (borrowing)}\}$；
   - **Leaf Bucket 2（TCP 保底桶）**：承诺速率 $R^i_{2,\text{assured}} = w^i_{\text{TCP}} \cdot C^i$，输出颜色 $\text{Tag}_1 \in \{\text{Green (borrowed)}, \text{Yellow (borrowing)}\}$；
   - **Root Bucket（Jakiro 总带宽上限桶）**：峰值速率 $R^i_{\text{ceiling}} = C^i$，输出颜色 $\text{Tag}_2 \in \{\text{Green (unsaturated)}, \text{Red (saturated)}\}$。
2. **分布式无队列双色打色与 Selective Feedback 决策函数**：
   每个桶独立按懒时钟补充令牌 $T \leftarrow \min(B, T + R \cdot \Delta t / 8)$，**绝不缓存排队数据包**：
   - **Leaf TB 打色**：若对应协议桶 $T_{\text{leaf}} \ge L$，扣减 $T_{\text{leaf}} \leftarrow T_{\text{leaf}} - L$ 并打标 **`Green`**（处于 *Borrowed state*：$r^i_{\text{class}} < w^i_{\text{class}} C^i$）；否则不扣减并打标 **`Yellow`**（处于 *Borrowing state*：$r^i_{\text{class}} > w^i_{\text{class}} C^i$）。
   - **Root TB 扣减下限**：Root 桶保留一个桶深的有限负债务下限（$-B_{\text{root}}$），所有实际放行包（`PASS` 与 `MARK_ECN`）均记账扣减至多到 $-B_{\text{root}}$，丢弃包（`DROP`）不扣减；Leaf 桶下限始终为 0。
   - **Root TB 打色**：若 $T_{\text{root}} \ge L$，打标 **`Green`**（未饱和）；否则打标 **`Red`**（总带宽饱和）。
   - **Greedy 态判定与选择性反馈（Figure 3）**：
     $$\text{isGreedy} \iff (\text{Tag}_1 == \text{Yellow}) \land (\text{Tag}_2 == \text{Red})$$
     - 若 `isGreedy == false`：**静默放行（`PASS`）**，扣减 $T_{\text{root}} \leftarrow \max(-B_{\text{root}}, T_{\text{root}} - L)$（允许空闲带宽跨协议自由借用，且保护未超标的 `Green` 类继续提速夺回保底带宽）；
     - 若 `isGreedy == true` 且为 **RoCEv2**：执行 **`mark ECN`**（将内层 IPv4 头置为 `ECN_CE`，放行报文并扣减 $T_{\text{root}}$，接收端 RNIC/`RoCEv2Socket` 立即生成 `CNP` 驱动发送端硬件 `DCQCN` 降速，零丢包）；
     - 若 `isGreedy == true` 且为 **TCP**：执行 **`drop`**（丢弃该 TCP 数据包，不扣减 $T_{\text{root}}$，驱动发送端 TCP 降窗；可选支持对 DCTCP 打 ECN）。
   - **与现有调度器的映射关系**：现有 `PausableQueueDisc`（SP/WDRR）负责物理网卡出向无损/有损优先级队列调度；新增 `DhtbMeter` 负责 RX 端（及可选对比实验）无队列协议间加权速率限制，并提供一键降级为单桶 **`STB`（Single Token Bucket，仅保留 `Root TB`）** 的开关用于复现 Figure 4(c)。

---

#### M3：`RCFT` (RC QP 配额控制流表) 与 QPC Cache 抖动模型（§5，Equation 1）
1. **哈希 Key 定义（严格对齐论文 §5 Eq. 1）**：
   - 论文 Eq. (1) 定义第 $i$ 块 Jakiro（虚拟 IP 为 $\text{VIP}_i$）上的 RC 流双射集合为：
     $$\mathcal{RC}_{\text{VIP}_i} = \{ (\text{VIP}_i, \text{dVIP}, \text{dQPN}) \}$$
   - 在软件实现中，统一规范化为 16 字节对齐结构 `RcftKey`：
     - **TX 方向**：`(localVip = innerSrcVip, remoteVip = innerDstVip, targetQpn = bthDstQpn, vnicId, dir = EGRESS)`；
     - **RX 方向**：`(localVip = innerDstVip, remoteVip = innerSrcVip, targetQpn = bthDstQpn, vnicId, dir = INGRESS)`（因 RX 方向 BTH 中的 `dQPN` 即本端 VF 分配的唯一 QPN，`QP(VIP_i, dQPN)` 同样天然唯一！）。
2. **Value 结构体、内存占用与 64B Cache Line 对齐**：
   - 采用开放寻址哈希表 + 数组下标构成的侵入式双向 LRU/超时链表，每槽位 `RcftEntry` 精确 **64 Bytes（1 条 Cache Line）**。
   - 默认单块 `JakiroVnic` 分配 `4096` 槽位（支持论文 Appendix C 中最高 `1000` RC QP 配额且保持负载因子 `< 0.25`，单表内存仅 **`256 KiB`**）。
3. **配额超限动作与超时回收策略**：
   - 首包 Miss 进入慢路径判定：先执行 $O(1)$ 链表头超时惰性清理；若当前 vNIC 活跃 RC 流数 `activeRcFlows >= rcQpQuota`，**直接丢弃该 RoCEv2 包**（阻止该 QP 消耗 RNIC 硬件流水线缓存资源）并记录超限告警事件；若未超限，插入 `RCFT` 并启动流超时计时。
   - 每个活跃表项关联超时阈值 `agingTimeout`：通过“Miss 时惰性回收链表头 + 周期性增量扫描链表头”释放闲置 RC 流表项。

---

#### M4：统一 VPC 安全组（`SG` $\rightarrow$ `① NFT`）与三表顺序流水线（§6，Figure 8）
1. **统一 VPC 安全组规则匹配（Match-Action）**：
   - 支持针对 `(vnicId, direction, proto [ANY/TCP/ROCEV2], srcVipPrefix/Mask, dstVipPrefix/Mask, dstPortOrQpnRange)` 配置 `ALLOW / DENY` 规则（如论文 Fig. 8a 在 `Time = 1s` 动态下发阻断 `VM1 <-> VM2-1` 的安全组规则）。
2. **两种流表卸载同步模式对比建模（§6，Figure 8b）**：
   - **`SEQUENTIAL_PROACTIVE`（Jakiro `① NFT -> ② RCFT -> ③ VLT` 三表模式）**：
     - 硬件快路径拆分为独立 `NFT`（按 `(sVIP, dVIP, proto)` 匹配安全组/路由）、`RCFT`（按 `(VIP_i, dVIP, dQPN)` 匹配 QP 配额）与 `VLT`（按 `dVIP` 匹配宿主 VTEP）。例如 Fig. 8 中 `VM1` 向 3 个目标 VM 建立 `300` 条 RC QP 时，`NFT` 仅需 `3` 条主机对表项、`VLT` 仅需 `3` 条位置表项、`RCFT` 存 `300` 条窄表项；
     - 当安全组规则更新阻断 `VM1 -> VM2-1` 时，控制面直接 **Proactive Update** 主动删除/修改 `NFT` 中对应的 1 条表项，其余发往 `VM2-2` 与 `VM3` 的 `200` 条无辜连接零 Up-call、零吞吐凹坑。
   - **`FLAT_FULL_UPCALL`（传统单一大哈希表基线）**：
     - 快路径维护合并了 `SG + RCFT + VLT` 全字段的单一大表（`300` 条宽表项）；
     - 当安全组或路由规则变更时，触发 **Full Up-call**：将当前所有已卸载流标记失效，后续报文全部重定向至软件慢路径排队重查所有 MATs（受软件慢路径处理吞吐上限与 Up-call 延迟约束，且持续时间随卸载流数线性增长），复现 Fig. 8(b) 中无辜流吞吐暴跌与慢收敛现象。

---

## 3. 精确报文字段字节偏移、边界检查与完整数据结构定义

### 3.1 外层 `Eth/IP/UDP/VxLAN` 到内层 `TCP / RoCEv2(BTH)` 字节偏移表

| 协议层 | 物理线速偏移 (Wire) | TC 层偏移 (剥离外层 Eth 后) | 字节长度 | 字段布局与边界检查条件 |
| :--- | :---: | :---: | :---: | :--- |
| **Outer Eth** | `0 .. 13` | — | `14B` | DstMAC(6B) + SrcMAC(6B) + Type(`0x0800`, 2B) |
| **Outer IPv4** | `14 .. 33` | `0 .. 19` | `20B` (`outerIhl`) | `Ver=4`, `outerIhl >= 20`, `Tos` (含 ④ 写入的 `ECT` 或交换机打标的 `CE`), `Proto == 17`, `SrcPIP`(4B), `DstPIP`(4B) |
| **Outer UDP** | `34 .. 41` | `20 .. 27` | `8B` | `SrcPort`(熵值 `49152..65535`), **`DstPort == 4789`**, `Len >= 50` |
| **VxLAN** | `42 .. 49` | `28 .. 35` | `8B` | `Flags == 0x08` (`I`-bit=1), `Rsvd`(3B), **`VNI`(24b)**, `Rsvd`(1B) |
| **Inner Eth** | `50 .. 63` | `36 .. 49` | `14B` | `InnerDstMAC`(6B) + `InnerSrcMAC`(6B) + `InnerType == 0x0800`(2B) |
| **Inner IPv4** | `64 .. 83` | `50 .. 69` | `20B` (`innerIhl`) | `Ver=4`, `innerIhl >= 20`, `InnerTos` (④' 继承外层 ECN & ⑤ DHTB 标 `CE` 位), `InnerProto` (`6` 或 `17`), `SrcVIP`(4B), `DstVIP`(4B) |
| **Inner TCP** *(分支 1)* | `84 .. 103+` | `70 .. 89+` | `20B .. 60B` | `InnerProto == 6`：检查 `pktLen >= l4Off + 20` 及 `pktLen >= l4Off + tcpDataOff*4`；提取 `SrcPort`(2B), `DstPort`(2B), `Flags`(1B) |
| **Inner UDP** *(分支 2a)* | `84 .. 91` | `70 .. 77` | `8B` | `InnerProto == 17`：检查 `pktLen >= l4Off + 8`；要求 **`InnerDstPort == 4791`** |
| **IB BTH** *(分支 2b)* | `92 .. 103` | `78 .. 89` | `12B` | 紧跟 UDP 4791：检查 `pktLen >= l4Off + 20`（即 `Wire >= 104B`, `TC >= 90B`）；提取 `[+0] Opcode`(1B), `[+1] SE/M/Pad/TVer`(1B), `[+2..3] PKey`(2B), `[+4..7] QPN`(4B), `[+8..11] AckQ + PSN`(4B) |

### 3.2 核心新增数据结构完整字段类型定义

```cpp
namespace ns3 {

// 1. 标准 8B VXLAN 头 (src/dcb/utils/vxlan-header.h)
class VxlanHeader : public Header {
  public:
    static constexpr uint16_t UDP_DST_PORT = 4789;
    static constexpr uint8_t  FLAG_I_BIT   = 0x08;
    static TypeId GetTypeId();
    uint32_t GetSerializedSize() const override { return 8; }
    void Serialize(Buffer::Iterator start) const override;
    uint32_t Deserialize(Buffer::Iterator start) override;
    void Print(std::ostream& os) const override;
    void SetFlags(uint8_t flags) { m_flags = flags; }
    uint8_t GetFlags() const { return m_flags; }
    void SetVni(uint32_t vni) { m_vni = vni & 0x00FFFFFFu; }
    uint32_t GetVni() const { return m_vni; }
  private:
    uint8_t  m_flags{FLAG_I_BIT};
    uint32_t m_vni{0};
};

// 2. 栈上报文解析元数据 (src/dcb/model/jakiro-pkt-meta.h)
enum class JakiroStreamClass : uint8_t { OTHER = 0, ROCEV2 = 1, TCP = 2 };

struct JakiroPktMeta {
    bool              isVxlan{false};
    bool              isRcRoce{false};     // (bthOpcode >> 5) == 0b000
    bool              isControlPkt{false}; // CNP (0x80) 或 TCP SYN/FIN/RST
    JakiroStreamClass streamClass{JakiroStreamClass::OTHER};
    uint8_t           outerEcn{0};
    uint8_t           innerEcn{0};
    uint8_t           bthOpcode{0};
    uint8_t           tcpFlags{0};
    uint16_t          vnicId{0};
    uint32_t          vni{0};
    uint32_t          outerSrcPip{0};
    uint32_t          outerDstPip{0};
    uint32_t          srcVip{0};
    uint32_t          dstVip{0};
    uint16_t          srcPort{0};
    uint16_t          dstPort{0};
    uint32_t          srcQpn{0};
    uint32_t          dstQpn{0};
    uint32_t          psn{0};
    uint32_t          wireBytes{0};        // 计量用完整帧字节数
};

// 3. M2: 64B Cache-Line 对齐双色令牌桶与 3 节点 DHTB (src/dcb/model/jakiro-dhtb-meter.h)
enum class TbTagColor : uint8_t { GREEN = 0, YELLOW = 1, RED = 2 };
enum class DhtbDecision : uint8_t { PASS = 0, MARK_ECN = 1, DROP = 2 };

struct alignas(64) TwoColorTokenBucket {
    int64_t  tokensScaled{0};      // 1/1024 Byte 精度定点数
    int64_t  burstScaled{0};       // 桶容量上限 B * 1024
    int64_t  minFloorScaled{0};    // Leaf 桶为 0；Root 桶（DHTB 与 STB）为 -burstScaled
    uint64_t rateBps{0};           // R_{assured} 或 R_{ceiling} (bps)
    uint64_t lastNs{0};            // 上次更新时间戳 (ns)
    uint64_t passCount{0};
    uint64_t exceedCount{0};       // Leaf Yellow 或 Root Red 次数
    uint8_t  pad[8]{};
};
static_assert(sizeof(TwoColorTokenBucket) == 64);

// 4. M3: 论文 §5 Eq.(1) 16B Key 与 64B Cache-Line 对齐 RCFT 表项 (src/dcb/model/jakiro-rcft-table.h)
struct RcftKey {
    uint32_t localVip{0};          // VIP_i (4B)
    uint32_t remoteVip{0};         // dVIP / peer VIP (4B)
    uint32_t dQpn{0};              // 24-bit dQPN (4B)
    uint16_t vnicId{0};            // 所属 Jakiro ID (2B)
    uint8_t  dir{0};               // 0=TX, 1=RX (1B)
    uint8_t  rsvd{0};              // 1B -> Total 16 Bytes
};
static_assert(sizeof(RcftKey) == 16);

struct alignas(64) RcftEntry {
    static constexpr uint32_t NIL = 0xFFFFFFFFu;
    RcftKey  key{};                // 16B
    uint64_t lastActiveNs{0};      // 8B: 硬件流超时计时基准
    uint64_t pktCount{0};          // 8B
    uint64_t byteCount{0};         // 8B
    uint32_t hashSig{0};           // 4B
    uint32_t lruPrev{NIL};         // 4B: 侵入式双向链表前驱
    uint32_t lruNext{NIL};         // 4B: 侵入式双向链表后继
    uint8_t  occupied{0};          // 1B: 0=FREE, 1=ACTIVE
    uint8_t  offloaded{0};         // 1B: 是否已卸载至硬件快路径
    uint16_t flags{0};             // 2B
    uint8_t  pad[8]{};             // 8B -> Total 64 Bytes (1 Cache Line)
};
static_assert(sizeof(RcftEntry) == 64);

// 5. M4 & M1: SG/NFT、VLT 与单一大表对照结构 (src/dcb/model/jakiro-flow-tables.h)
struct SgRule {
    uint32_t ruleId{0};
    uint32_t priority{0};
    uint16_t vnicId{0xFFFF};       // 0xFFFF = wildcard
    uint8_t  dir{2};               // 0=TX, 1=RX, 2=BOTH
    uint8_t  proto{0};             // 0=ANY, 6=TCP, 17=UDP, 254=ROCEV2
    uint32_t srcVip{0}, srcMask{0};
    uint32_t dstVip{0}, dstMask{0};
    uint16_t dstPortMin{0}, dstPortMax{65535};
    bool     allow{true};
};

struct NftKey {
    uint32_t srcVip{0};
    uint32_t dstVip{0};
    uint16_t vnicId{0};
    uint8_t  proto{0};
    uint8_t  dir{0};
};

struct VltRecord {
    uint32_t dstVip{0};
    uint32_t hostPip{0};           // 目标宿主机物理 IP (VTEP)
    uint32_t vni{0};               // 24-bit VNI
    uint8_t  dstMac[6]{};
    uint16_t valid{1};
};

struct FlatMegaflowKey {
    uint32_t vni{0};
    uint32_t srcVip{0};
    uint32_t dstVip{0};
    uint32_t portOrDqpn{0};        // TCP (sport<<16|dport) 或 RoCEv2 dQPN
    uint16_t vnicId{0};
    uint8_t  proto{0};
    uint8_t  dir{0};
};
} // namespace ns3
```

---

## 4. 并发与性能约束

1. **快路径 100% 无锁（Zero-Lock Per-Node Isolation）**：
   - 在 `ns-3` 的 `src/mtp` 多线程并行模式下，每个 Host `Node` 归属单一 `LogicalProcess`（在同一轮屏障内仅由单个线程独占执行）。所有 Jakiro 组件（`JakiroTrafficControl`、`JakiroVnic`、`DhtbMeter`、`RcftTable`、`NftTable`、`VltTable`）全部作为节点私有成员实例化，**零全局可变静态变量、零互斥锁、零快路径原子自增（`atomic::fetch_add`）**。
2. **64B Cache Line 严格对齐消除伪共享（False Sharing）**：
   - `TwoColorTokenBucket`（64B）与 `RcftEntry`（64B）均通过 `alignas(64)` + `static_assert` 强制独占整条缓存行，避免不同线程并发推进不同宿主机节点时产生跨核 L1/L2 Cache Line 伪共享。
3. **控制面 RCU 快照更新与零堆分配查表**：
   - `RCFT` 全程使用预分配连续 `std::vector<RcftEntry>` 数组 + 下标双向链表，运行期建流/老化回收 **零 `new/delete` 堆内存分配**；
   - `SG/NFT` 与 `VLT` 动态规则变更（如 Fig. 8a 在运行中途下发阻断规则、Fig. 4d 动态重设 $(C^{3-1}, C^{3-2}, C^{3-3})$）全部通过 `Simulator::ScheduleWithContext(targetHostId, time, ...)` 投递至目标节点本地事件循环或 RCU 快照指针替换完成，快路径只读无锁。

---

## 5. 论文已给参数 vs. 未明说项标注（`[PAPER UNSPECIFIED]`）

经逐页核对 `字节jakiro.pdf`，区分**论文明确给出的实验参数**与**论文未公开底层数值的 `[PAPER UNSPECIFIED]` 默认值**：

### 5.1 论文明确给出的基准参数（直接用于实验配置）
- **物理网卡与 MTU**：BF3 单口 `100 Gbps`（主测试床，§7）、CX7 单口 `200 Gbps`（辅助测试床，§7.3），RoCEv2 `MTU = 4 KB`（§7.3 p.122），消息大小 `4 KB`（Appendix B/C）。
- **Fig. 4(c) Intra-Jakiro QoS 参数**：$C^3 = 100\text{ Gbps}$，$w^3_{\text{RoCEv2}} = 0.6, w^3_{\text{TCP}} = 0.4$；阶段 1（`10 RC QPs + 10 TCP`，TX 限速 `80G / 20G`）$\rightarrow$ 阶段 2（关闭 TX 限速触发竞争）$\rightarrow$ 阶段 3（变为 `10 RC QPs + 100 TCP`）。
- **Fig. 4(d) Inter-Jakiro QoS 参数**：Host3 上 3 台 VM 配额依次切换 $(50, 30, 20)\text{G} \to (50, 40, 10)\text{G} \to (50, 50, 0)\text{G}$。
- **Fig. 5 & Fig. 14 RCFT 参数**：单机测试配额 $N \in \{10, 50, 100\}$；多租户异构测试 8 台 VM 配额 `(1000, 800, 200)`（在 ns-3 包级仿真中可按 `1:1` 或 `1:10` 等比缩放流数以兼顾运行时间）。
- **Fig. 8 安全组规则变更参数**：`VM1 (150G)` 建立 `300 RC QPs` 发往 `VM2-1 (50G, 100 QPs)`、`VM2-2 (50G, 100 QPs)`、`VM3 (50G, 100 QPs)`，中途阻断 `VM1 <-> VM2-1`。

### 5.2 论文未明说项（`[PAPER UNSPECIFIED]`）及工程默认值

| 模块 | 未明说参数 | 标注 | 默认值设定 | 设定依据 |
| :--- | :--- | :---: | :--- | :--- |
| **M1** | VXLAN 外层 UDP 源端口哈希区间 | `[PAPER UNSPECIFIED]` | `49152 .. 65535` | RFC 7348 标准动态端口范围，避开 `4791`。 |
| **M2** | DHTB `Root` 与 `Leaf` 令牌桶突发桶深 $B_{\text{root}}, B_{\text{leaf}}$ | `[PAPER UNSPECIFIED]` | `Root = 64 KiB` (`16 * 4KB MTU`)，`Leaf = max(16 KiB, w_k * 64 KiB)` | 论文 §4.2 仅给出速率 $C^i, w^i_k C^i$ 未给桶深；`64 KiB`（100G 下 `5.1 us`）兼顾吸收微突发与快速触发选择性背压。 |
| **M2** | 权重与带宽配额刷新延迟 | `[PAPER UNSPECIFIED]` | 控制面事件触发即时原子更新 | 对应 Fig. 4(d) 在指定时刻重配 $C^{3-k}$ 与 $w^i_k$。 |
| **M3** | 单 vNIC `RCFT` 最大槽位容量 | `[PAPER UNSPECIFIED]` | `4096` 槽位 (`256 KiB` / vNIC) | 足以容纳 Appendix C 的 `1000 quota` 且探测链长接近 `1.0`。 |
| **M3** | `RCFT` 硬件流超时回收时间 (`agingTimeout`) 与扫描周期 | `[PAPER UNSPECIFIED]` | 仿真时间 `10 ms`（扫描周期 `1 ms`，可配） | 论文 §5 仅说明采用硬件定时器上报软件移除；`10 ms` 适配百毫秒级 ns-3 实验总时长。 |
| **M3** | 宿主机 RNIC QPC Cache 阈值 $C_{\text{qpc}}$ 与缺失率退化系数 $\alpha_{\text{thrash}}$ | `[PAPER UNSPECIFIED]` | 校准至整机总配额之和（如 Fig. 14b 的 $\sum QP_{\text{qta}}$），$\alpha_{\text{thrash}} = 0.55$ | 论文 Fig. 14(c) 实测当全机正好满配额（$\overrightarrow{QP_2}$）时下降 `4%~5%`，当恶意租户超发至 `12x`（$\overrightarrow{QP_6}$）时无辜 VM 下降 **`33%~40%`**；该参数化公式精确拟合这一实测退化区间。 |
| **M4** | `Full Up-call` 慢路径单流重学开销与吞吐上限 | `[PAPER UNSPECIFIED]` | 单流重学耗时 `60 us`、慢路径并发处理率 `15 Gbps`（可按仿真时长缩放） | 拟合论文 Fig. 8(b) 中 `300` 条流触发 Full Up-call 时总吞吐从 `150G` 瞬间跌至 ~`15G` 后逐步爬升恢复至 `100G` 的实测形态。 |
| **全局** | 离散事件仿真时间轴缩放比 | `[PAPER UNSPECIFIED]` | `1:500`（论文 `20s` 阶段对应仿真 `40 ms`） | 100Gbps 下 `1s` 约产生 `300 万` 数据包；缩放为 `40ms/阶段`（总长 `120ms`，约 `36 万` 包）可在单机几秒内跑完高保真包级闭环且完整经历数百个 DCQCN/TCP RTT 收敛周期。 |

---

## 6. 新增与修改文件清单（Step 2 确认清单）

### 6.1 新增文件（全部位于 `src/dcb/` 及 `config/jakiro-sigcomm25/`）
1. `src/dcb/utils/vxlan-header.{h,cc}` — 8B RFC 7348 `VxlanHeader`
2. `src/dcb/model/jakiro-pkt-meta.h` & `jakiro-parser.{h,cc}` — `M1` 双层包头解析、边界检查、`④ add ECT` / `④' ECN inherit`
3. `src/dcb/model/jakiro-dhtb-meter.{h,cc}` — `M2` 3 节点 `DHTB` 与对照基线 `STB` 计量决策器
4. `src/dcb/model/jakiro-rcft-table.{h,cc}` — `M3` 64B 对齐 `RCFT` 流表（Eq. 1 3-tuple Key）+ `RnicQpcCacheModel`
5. `src/dcb/model/jakiro-flow-tables.{h,cc}` — `M4 & M1` `NftTable`（含 `SG` 规则）、`VltTable` 及对照基线 `FlatMegaflowTable`（含 `Proactive` vs `Full Up-call`）
6. `src/dcb/model/jakiro-vnic.{h,cc}` — 单块 Jakiro 实例封装与 `RoCEv2_TX/RX`、`TCP_TX/RX` 时序统计器
7. `src/dcb/model/jakiro-traffic-control.{h,cc}` — 宿主机统一 TX/RX vSwitch 数据面入口（严格实现 Figure 2b 流水线）
8. `config/jakiro-sigcomm25/*.json` & `scripts/plot_jakiro.py` — 对应论文 **Fig. 4(c)、Fig. 4(d)、Fig. 5 & Fig. 14(c)、Fig. 8(b)** 的冒烟与复现实验脚本及出图程序

### 6.2 修改现有文件（共 5 处，Feature Flag 关闭时零行为差异）
1. `src/dcb/CMakeLists.txt` — 注册新增源文件与头文件
2. `src/dcb/model/rocev2-l4-protocol.{h,cc}` & `src/dcb/model/dcb-base-application.{h,cc}` — 支持可选每条 RC 流独立 `dQPN`（对齐论文 Eq. 1）、`LocalVip` 绑定与可配置 `TcpDstPort`
3. `src/json-util/helper/json-topology-helper.{h,cc}` — 解析 `"jakiroConfig"` 装配 `JakiroTrafficControl`、多 `VIP`、动态参数重配事件（如 Fig. 4d / Fig. 8b 定时事件）
4. `src/json-util/model/json-outputs.cc` — 修复 `nFct == 0` 除零保护并导出 `jakiroStatistics`
5. `scratch/rdma-simulator.cc` — 避免在自定义 MTU/ECN 实验配置下强行覆盖队列 ECN 阈值

---

## 7. Step 3 分阶段实施与验证路线图（确认后启动编码）

1. **Step 3.1（基础底座 + `M1`）**：实现 `VxlanHeader`、`JakiroParser`、`JakiroVnic`、`JakiroTrafficControl`；验证开关全关 100% 匹配 Baseline，开关打开后单机双协议（RoCEv2 + TCP）经 VXLAN 封装通信正常、`④/④'` ECN 透传生效。
2. **Step 3.2（第一优先级核心：`M2` DHTB vs STB — 复现 Fig. 4c & Fig. 4d）**：实现 `DhtbMeter` 与动态时间轴事件调度，跑通 **Intra-Jakiro 3 阶段对比（借用 $\rightarrow$ 60G:40G 竞争 $\rightarrow$ 100 TCP 流冲击下 DHTB 稳定 vs STB 失衡）** 与 **Inter-Jakiro 3 阶段多租户配额切换**，产出对比曲线图。
3. **Step 3.3（第二优先级前半：`M3` RCFT — 复现 Fig. 5 & Appendix C Fig. 14c）**：实现 `(VIP_i, dVIP, dQPN)` 64B 对齐 `RcftTable` 与 `RnicQpcCacheModel`，产出单机配额截断图（`quota=10/50/100`）与多租户恶意 QP 冲击保护图。
4. **Step 3.4（第二优先级后半：`M4` SG + 三表流水线 — 复现 Fig. 8b）**：实现 `NftTable / VltTable` vs `FlatMegaflowTable`，产出表项冗余统计及 `VM1 -> VM2-1` 安全组规则动态阻断时 `Proactive Update` vs `Full Up-call` 对 `200` 条无辜流吞吐影响的时序对比图。
