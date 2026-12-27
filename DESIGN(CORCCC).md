# CoRCCC：多租户云 VPC 下基于 UET RCCC 与 TCP 混跑的端侧协同传输控制设计文档

## 1. 设计目标与系统边界

**CoRCCC（Coordinated RCCC for Unified VPC）** 面向 800Gbps / 1.6Tbps 多租户云 VPC 网络，解决**超以太网传输协议（UET, 基于 RCCC）与黑盒内核 TCP（Cubic / BBR）同网混跑**时的流数无关比例隔离、空闲带宽借用与 FCT 性能优化问题。

### 1.1 硬性约束与边界划分

![以灯箱形式呈现的所选图片。](blob:https://gemini.google.com/ef85c949-9373-40d1-8097-ff5785742a48)

| 维度                               | 约束与边界说明                                                                                                                                                                                                                                                                                                                                                            |
| :--------------------------------- | :------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------ |
| **可改动模块（仅网卡端侧）** | 网卡 RX/TX 数据面流水线（PPU / NP vSwitch）、UET RCCC 收发端信用控制与调度、UET 多路径负载均衡（PCM LB）、片上租户计量与共享控制寄存器、网卡侧（RDMA CC算法、调度算法）可改动                                                                                                                                                                                             |
| **主机侧零改动**             | 宿主机 / VM 内核中的 Linux TCP（Cubic、BBR 等）完全不可控，视为黑盒。严禁修改发送端 TCP CC，不假设发端存在可控 TCP Pacer，主方案严禁跨 TX 路径改写反向 ACK 的 `rwnd`。                                                                                                                                                                                                  |
| **交换机拥塞算法零改动**     | 交换机侧不可控制，不修改交换机调度/CC 算法，不额外引入交换机租户状态表。默认交换机具备 UE 1.1 标准硬件能力：ECN 标记、**Packet Trimming**（按 `ip.dscp` 识别裁剪包并切高优先级队列转发）及只读带内遥测 **CSIG `max(Delay)`**（记录路径瓶颈单跳最大排队时延，无需时钟同步）。                                                                              |
| **核心研究协议**             | 本方案聚焦 **UET RCCC**（之后可考虑联动 NSCC 窗口环路）；原生 UET NSCC、原生 RCCC、NSCC+RCCC 及 Jakiro 仅作为对比基线。                                                                                                                                                                                                                                             |
| **网卡与规模参数**           | 出口带宽 **800 Gbps / 1.6 Tbps**；单网卡服务多租户 VM，每租户配置上限 $C_i$ 与协议权重 $w_{\text{UET}} : w_{\text{TCP}} = A : B$（$w_{\text{UET}} + w_{\text{TCP}} = 1$）；最大连接数 **1M**，并发活跃 QP 最多 **8K**；MTU 覆盖 **256B / 512B / 1KB / 2KB / 4KB**。                                                                         |
| **流量特征**                 | 长短流混合且分布未知，UET 与 TCP 流量比例动态可变，承载传统数据中心业务、多租户 VPC 及大模型训练/推理。                                                                                                                                                                                                                                                                   |
| **双队列运行模式**           | **Mode 1（默认分离队列）**：UET/RDMA 与 TCP 分属交换机不同优先级队列，RDMA 开启 PFC，TCP 有损。**Mode 2（极端共享有损队列）**：UET/RDMA 与 TCP 共享同一优先级队列，RDMA 关闭 PFC 运行在有损模式（依赖 Packet Trimming 与选择性重传恢复）。                                                                                                                    |
| **核心验收与顶会指标**       | 1. **FCT 性能目标**：混跑/微突发场景 FCT 优于原生 UEC 算法（NSCC、RCCC）**50% 以上**（目标在短流 P99/P999 尾延迟上实现数倍至数量级优势）。2. **流数无关隔离**：竞争时严格按 $A:B$ 比例公平分配，一方未满配额时另一方无损抢占剩余带宽，且隔离精度**不随流数变化**（覆盖 1:1 至 10:1000 / 1000:1）。3. **工程可实现性**：无复杂优化求解器。 |
| 可获取信号                         | ECN，RTT（专用or 基于ACK）、ACK/NACK（部分模式，如UD不支持），TX发包量，CSIG（max delay）、vswitch 内部信息等                                                                                                                                                                                                                                                             |

### 1.2 协议兼容边界（RoCEv2 RC / UD）

主方案围绕 UET RUD / ROD 的 RCCC 闭环设计。针对传统 RoCEv2 兼容场景，在 RX 分类入口划定清晰边界：

* **RoCEv2 RC:**（保留原版 RoCEv2 不动，并列多写一个可配置切换的 UEC 模块,加一个全局模式参数（如 `rdma_mode = ROCEV2 | UET_RCCC | UET_NSCC`）），在未升级为 RCCC 前沿用 Jakiro 原生 ECN 标记降速路径。
* **RoCEv2 UD（及 UET RUDI / UUD）**：因不支持 ACK/NACK 反馈闭环，无法进入 RCCC 信用调度，须通过发送端硬件整形（TX Shaper）或接收端超配额时的独立令牌桶兜底丢包控制，不应与闭环流量混用同一信用池，入口分类器识别到 UD/UUD/RUDI 直接走旁路，不进 RCCC 信用池。（有“防抬杠”的必要价值，但成本极低）精力留给RUD/ROD+ TCP主线。

---

## 2. 核心设计思想：为何不能简单拼接 Jakiro 与 UET？

在经典 **Jakiro**（SIGCOMM ’25）框架中，接收端采用三节点分布式分层令牌桶（DHTB）对超额 RoCEv2 打 ECN、对超额 TCP 丢包。若直接将 UET RCCC 塞入 Jakiro，会产生三个结构性冲突：

1. **假 ECN 污染 UET 多路径负载均衡**：UE 1.1 §3.6.14 明确建议开启 RCCC 时关闭最后一跳交换机 ECN，防止无法通过多路径分流的末端拥塞干扰发送端基于 ECN 的 UDP 源端口 entropy 选路。若沿用 Jakiro 在 RX 侧给超额 UET 打 ECN，发送端会误判核心网路径拥塞并频繁无效切路径，制造乱序与抖动。
2. **ECN 慢收敛与“后置物理缓冲队列”陷阱**：1-bit ECN 仅通知发端试探降速，多 RTT 锯齿收敛在 800G/1.6T 下会导致接收端 VM 出现数百 KB 至数 MB 瞬时超限；若在 DHTB 后挂载物理限速缓冲队列，会消耗昂贵片上 SRAM、拉长 RTT 反馈并破坏无队列低延迟优势。
3. **800G/1.6T 下的首 RTT 投机 Incast 与跨协议盲区**：在 10 µs 级 RTT 下，800G/1.6T 单跳 BDP 高达 **1–2 MB**。原生 RCCC 允许每个新源免 Credit 狂发 1 BDP 投机包，且 RCCC 本身看不见同 VM 内 Cubic/BBR 的突发抢占，在 Mode 2 共享有损队列中极易打穿交换机缓存。

### 2.1 CoRCCC 总体原则：计量大脑统一，执行手脚解耦

CoRCCC **既不把 RCCC 魔改成复杂的跨协议多层级硬件调度器，也不引入接收端物理缓冲队列**，而是拆分为三层极简闭环：

* **统一计量大脑（Enhanced 3-Node DHTB）** ：保留 Per-VM 3 节点令牌桶（根桶记总带宽 **$C_i$**，两子桶分记 UET 与 TCP），直接复用根桶已消耗令牌深度作为零新增状态的虚拟队列（Phantom Queue）提前预警，同时保留适度桶深吸收微突发，彻底取消 RX 侧对 UET 的 ECN 标记。
* **UET 执行手脚（Per-VM 虚拟化单旋钮 `credit_rate`）** ：RCCC 内部维持原有极简轮询，将 UE 1.1 §3.6.14.7 的原生全局标量轻量化虚拟化为 Per-VM 隔离因子 `credit_rate_iso`，与物理口级核心网 CSIG/Trim 感知因子 `credit_rate_core` 取小值统一驱动发证速率（配合发端自适应首 RTT 投机额度），实现  **1–2 RTT 快速精准收敛、抑制锯齿震荡、不污染网内 ECN 与多路径喷洒** 。
* **TCP 执行手脚（黑盒零改动、纯 RX 入口）** ：仅当总带宽进入准饱和且 TCP 处于越界借用态时触发选择性丢包（通过压制交付率与拥塞窗兼容 BBR 及非 ECN Cubic；对确认支持 RFC 3168 ECN 的 Cubic 提供可选 IP CE 无损辅助开关，压不住时自动回退丢包兜底,但是我还是觉得就直接丢包吧，因为支持ECN的还需要几个RTT看看sender是否降速，如果没有降速，还是得fallback到丢包来兜底，之后有时间再对比）

## 3. 架构交互与详细模块设计

### 3.1 软硬件交互与数据面流水线

```text
                        [ 控制面 (软件) ]
   VM 契约配置 (C_i, w_UET, w_TCP) / PDC Group -> CCC 聚合映射 (8K QP -> 紧凑 CCC 表)
                                │
                                ▼
┌─────────────────────────────────────────────────────────────────────────┐
│                         接收端网卡硬件数据面 (O(1))                      │
│                                                                         │
│  Incoming Pkts (UET / TCP)                                              │
│       │                                                                 │
│       ▼                                                                 │
│  [1. PPU 解析] ──提取 VM_ID、协议、Trim(DSCP)、ECN、CSIG max(Delay)     │
│       │                                                                 │
│       ▼                                                                 │
│  [2. NP: Enhanced 3-Node DHTB]                                          │
│       ├─ 惰性更新 Root / UET / TCP 三桶，读取 Q_virt = B_root - Tokens  │
│       ├─► (TCP 越界且饱和) ──► 可选标 IP CE / 丢包 ──► 主机内核 TCP│
│       └─► (UET 路径: 禁打假 ECN) ──► 写 8-bit 共享寄存器 credit_rate_iso│
│                                              │                          │
│                                              ▼                          │
│  [3. UET RCCC Engine]                                                   │
│       ├─ 读取 CSIG max(Delay) / Trim -> 计算 credit_rate_core           │
│       ├─ 双路仲裁: credit_rate_eff = min(credit_rate_iso, core)         │
│       └─ OnCreditTimer() (跳过 SIRD 受阻源) -> 发 Credit CP 回发端      │
└─────────────────────────────────────────────────────────────────────────┘
```

### 3.2 模块一：RX 端 Enhanced 3-Node DHTB 与零缓存虚拟队列

对第 $i$ 个租户 VM，维护三个按字节计费的惰性令牌桶（随包到达按时间戳差值补充，无周期扫描）：

* **Root 桶**：补充速率 $R_{\text{root}} = \eta \cdot C_i$（微余量因子 $\eta \in [0.97, 1.0]$，默认 $0.98$ 以吸收 1-RTT 过渡尖峰），桶深 $B_{\text{root}} = \kappa \cdot C_i \cdot \text{base\_rtt}$（建议 $\kappa \in [0.5, 1.0]$）。
* **UET 子桶**：补充速率 $R_{\text{uet}} = w_{\text{UET}} \cdot C_i$，桶深 $B_{\text{uet}}$。
* **TCP 子桶**：补充速率 $R_{\text{tcp}} = w_{\text{TCP}} \cdot C_i$，桶深 $B_{\text{tcp}}$。

**零缓存虚拟队列映射**：
直接将 Root 桶已消耗令牌量映射为瞬时虚拟队列深度：

$$
Q_{\text{virt}}(t) = B_{\text{root}} - \text{Tokens}_{\text{root}}(t)
$$

设定提前预警水线 $Q_{\text{warn}} = \theta \cdot B_{\text{root}}$（默认 $\theta = 0.5$）。当 $Q_{\text{virt}}(t) \ge Q_{\text{warn}}$ 时判定 `saturated = true`，在物理速率尚未突破 $C_i$ 前提前半个至一个 RTT 触发反压。

**两档 `credit_rate_iso` 更新算法（仿真中并行实现并对比）**：

* **Variant A（前馈精确计算，1 RTT 到位）**：每 VM 增设 1 个轻量整数/EWMA TCP 速率寄存器 $\hat{R}_{\text{TCP}}$。当饱和且 UET 超额借用时，一步计算精确让渡目标：
  $$
  \text{credit\_rate}_{\text{iso}} = \max\!\left(w_{\text{UET}},\; 1 - \frac{\hat{R}_{\text{TCP}}}{C_i}\right)
  $$
* **Variant B（纯 3 桶闭环反馈，零额外测速）**：不增设 TCP 测速器，依据归一化虚拟队列超标度 $e = \frac{Q_{\text{virt}} - Q_{\text{warn}}}{B_{\text{root}} - Q_{\text{warn}}} \in [0, 1]$ 对 `credit_rate_iso` 执行比例回退（下限锁死 $w_{\text{UET}}$），非饱和时加性爬坡恢复至 `1.0`。

**多 VM 物理网卡端口约束（Inter-VM 隔离与工作守恒）** ：参照 Min-Max 虚拟网卡隔离模型，为单张 800G/1.6T 网卡上的每个租户 VM 配置保底带宽 **$G_i$**（**$\sum_i G_i \le C_{\text{NIC}}$**）与可超卖的 SLA 上限 **$C_i$**（允许 **$\sum_i C_i > C_{\text{NIC}}$**）。在物理端口入口增设 1 个  **Port Root 桶** （速率 **$C_{\text{NIC}}$**）监测整卡负载，以周期性  **Max-Min Water-filling** （或 Port 虚拟队列闭环）动态更新各 VM 的有效上限 **$C_i^{\text{eff}} \in [G_i, C_i]$**——优先满足各 VM 的保底配额 **$G_i$**，再将空闲与低负载 VM 剩余的物理带宽按权借给高需求 VM（上限 **$C_i$**）——并同步按比例缩放 VM 内部 3-Node DHTB 的根/叶桶速率，从而在整卡超卖场景下同时保证  **Inter-VM 严格隔离、Work-Conserving 满载利用，以及 Intra-VM 跨协议 6:4 比例恒定** 。(这个最初先不实现，留待之后扩展)

```cpp
// ==================== RX Fast Path: Per-VM Enhanced DHTB (O(1)) ====================
enum ClassState { NORMAL, BORROWING };

void OnRxPacket_DHTB(VMContext& vm, Packet& pkt, uint64_t now_ns) {
    uint64_t len = pkt.wire_bytes;

    // 1. Lazy token refill (64-bit integer arithmetic to prevent 1.6Tbps overflow)
    RefillBucket(vm.root_tb, now_ns); // rate = eta * C_i, cap = B_root
    RefillBucket(vm.uet_tb,  now_ns); // rate = w_uet * C_i
    RefillBucket(vm.tcp_tb,  now_ns); // rate = w_tcp * C_i

    // 2. Consume Root bucket & read zero-buffer virtual queue depth
    vm.root_tb.tokens = (vm.root_tb.tokens > len) ? (vm.root_tb.tokens - len) : 0;
    uint64_t q_virt = vm.root_tb.cap - vm.root_tb.tokens;
    bool saturated = (q_virt >= vm.q_warn);

    if (pkt.is_uet) {
        bool uet_over = (vm.uet_tb.tokens < len);
        vm.uet_tb.tokens = uet_over ? 0 : (vm.uet_tb.tokens - len);
        vm.uet_state = uet_over ? BORROWING : NORMAL;

        // Core telemetry update (Module 2: CSIG max(Delay) / Trim / ECN)
        UpdateCoreDelayFromPkt(vm, pkt, now_ns);

        if (now_ns - vm.last_iso_update_ns >= ISO_UPDATE_DELTA_NS) {
            UpdateCreditRateIso(vm, saturated, q_virt);
            vm.last_iso_update_ns = now_ns;
        }
        // CRITICAL: Never mark ECN on UET packets at RX (preserves LB purity)
        ForwardToUetRxEngine(pkt);
    } else if (pkt.is_tcp) {
        // Variant A only: lightweight EWMA TCP arrival rate meter
        UpdateTcpRateEwma(vm, len, now_ns);

        bool tcp_over = (vm.tcp_tb.tokens < len);
        vm.tcp_tb.tokens = tcp_over ? 0 : (vm.tcp_tb.tokens - len);
        vm.tcp_state = tcp_over ? BORROWING : NORMAL;

        if (saturated && vm.tcp_state == BORROWING) {
            // Host TCP is black-box (Cubic / BBR):
            if (vm.enable_tcp_ecn_assist && pkt.ip_is_ect() && q_virt < vm.q_drop_thresh) {
                pkt.mark_ip_ce(); // RFC 3168 lossless assist for ECN-capable Cubic
                ForwardToTcpStack(pkt);
            } else {
                DropPacket(pkt);  // Universal enforcement (BBR & non-ECN Cubic)
                return;
            }
        } else {
            // TCP is legitimate (within quota or unsaturated) -> pass through
            // If UET is borrowing and link saturates, nudge UET to yield immediately
            if (saturated && vm.uet_state == BORROWING &&
                now_ns - vm.last_iso_update_ns >= ISO_UPDATE_DELTA_NS) {
                UpdateCreditRateIso(vm, saturated, q_virt);
                vm.last_iso_update_ns = now_ns;
            }
            ForwardToTcpStack(pkt);
        }
    }
}

void UpdateCreditRateIso(VMContext& vm, bool saturated, uint64_t q_virt) {
    if (!saturated) {
        // Work-conserving borrowing: ramp back to full line rate
        vm.credit_rate_iso = min(1.0, vm.credit_rate_iso + R_AI_ISO);
    } else if (vm.uet_state == BORROWING) {
        // Saturated & UET exceeds guaranteed quota -> yield cleanly to TCP
        if (vm.iso_mode == VARIANT_A_FEEDFORWARD) {
            double target = max(vm.w_uet, 1.0 - (vm.tcp_rate_ewma_bps / vm.C_i_bps));
            vm.credit_rate_iso = (target < vm.credit_rate_iso)
                                 ? target
                                 : (0.75 * vm.credit_rate_iso + 0.25 * target);
        } else {
            // Variant B: Pure 3-bucket closed-loop proportional backoff
            double err = double(q_virt - vm.q_warn) / double(vm.root_tb.cap - vm.q_warn);
            vm.credit_rate_iso = max(vm.w_uet, vm.credit_rate_iso * (1.0 - BETA_ISO * err));
        }
    } else {
        // Saturated & UET within quota (TCP over-borrowing) -> protect UET guarantee
        vm.credit_rate_iso = max(vm.credit_rate_iso, vm.w_uet);
    }
}
```

**流数无关性保证**：

* 无论 UET 并发 $N_{\text{UET}} \in [1, 1000]$ 条流，该 VM 每秒签发的 Credit 总字节数被硬锁在 $C_i \cdot \text{credit\_rate}_{\text{eff}}$，所有 CCC 仅在总额度内分享。
* 无论 TCP 并发 $N_{\text{TCP}} \in [1, 1000]$ 条流，TCP 子桶统计的是**类聚合总到达率**；一旦总和越过 $w_{\text{TCP}} C_i$ 且根桶饱和，越界报文被持续丢弃/标 CE，迫使聚合总吞吐收敛至 $w_{\text{TCP}} C_i$。流数 $N$ 仅改变类内单流均分，不影响跨协议比例公平。

---

### 3.3 模块二：Per-VM 双路 `credit_rate` 仲裁（对齐 UE 1.1 §3.6.14.7.2.2）

为同时管控**本地租户隔离**与**超订阅核心网拥塞**，每个 VM 的 RCCC 引擎维护两个独立控制量并取小值：

$$
\text{credit\_rate}_{\text{eff}}^{(i)} = \min\!\left(\text{credit\_rate}_{\text{iso}}^{(i)},\; \text{credit\_rate}_{\text{core}}^{(i)}\right)
$$

其中 $\text{credit\_rate}_{\text{core}}^{(i)}$ 严格遵循 **UE 1.1 §3.6.14.7.2.2（RCCC Aggregate Rate Control）**：

1. **逐包瓶颈时延追踪**：
   * 若包携带 `CSIG max(Delay)`，反量化得到最大单跳排队时延 $d_{\text{csig}}$，更新 $\bar{d} \leftarrow g \cdot d_{\text{csig}} + (1 - g)\bar{d}$（800G/1.6T 取 $g = 1/16$）。
   * 若缺失 CSIG，自动回退：Trimmed 包取 `trim_delay = 2 * base_rtt`，ECN 包取 `max_thresh_delay = 0.8 * base_rtt`，正常包取 `min_thresh_delay = 0.2 * base_rtt`，按 $f = 1/16$ 更新 EWMA。
2. **周期更新（`CC_INVOCATION_DELTA = 1 us`）**：计算归一化拥塞度 $u = \bar{d} / \text{base\_rtt} + 1$，当 $u \ge u_{\text{target}}$（默认 1.5）时按 HPCC 比例回退 $\text{credit\_rate}_{\text{core}} \leftarrow \text{reference\_rate} / (u / u_{\text{target}}) + \text{rai}$，否则加性恢复 `rai = 0.025`，范围钳位于 `[min_rate=0.05, 1.0]`（注意修正规范伪代码笔误：`reference_rate` 更新为当前 `credit_rate_core`）。
3. **驱动 Per-VM Credit 定时器**：每次签发批次 $k \cdot \text{MTU}$（小 MTU 256B/512B 时建议按最小字节粒度 $\ge 4\text{–}8\text{ KB}$ 换算 $k$，防止 1.6Tbps 下 Credit CP 反向包率打爆），定时器周期为：
   $$
   \Delta T_{\text{credit}}^{(i)} = \frac{B_{\text{grant}} \times 8}{C_i \cdot \text{credit\_rate}_{\text{eff}}^{(i)}}
   $$

---

### 3.4 模块三：面向 FCT 跃升的三项端侧协同增强

1. **自适应首 RTT 投机配额（Adaptive Speculative Credit）**
   * **短流直通**：消息长 $L \le S_{\text{short}}$（默认 32–64 KB，随 BDP 调参）允许全额使用首 RTT 免 Credit 投机额度，1 个 RTT 完成传输。
   * **长流防 Incast 爆缓存**：$L > S_{\text{short}}$ 时，将免 Credit 初始投机额度由 1 BDP（1–2 MB）收紧至 $B_{\text{spec}} = m \cdot \text{MTU}$（默认 $m = 4\text{–}8$），首包 `credit_target` 仍上报完整 backlog；若 CCC 近期收到 Trim NACK 或高 `CSIG max(Delay)`，动态减半 $m$（下限 2 MTU）。
2. **SIRD 式信用回收与再平衡**
   * 发送端某 CCC 本地未消耗的积压 Credit 超过阈值 $S_{\text{thr}}$（如 $1.5 \cdot B_{\text{grant}}$）时（表明受阻于发端上行 Outcast 或核心网瓶颈），在发出的数据包头置 1-bit `credit_overcommit` 标志（或由收端检测连续 2 轮已授未兑现信用）。
   * 接收端 `OnCreditTimer()` 轮询 `active_senders` 时临时跳过受阻源端或降低其授信权重，将宝贵 Credit 即时转授给链路畅通的活跃源端，并按 AIMD 恢复。
3. **信号纯净的 PCM 负载感知多路径喷洒**
   * 发送端维护轻量级熵值健康表（16–32 个 UDP 源端口 entropy 槽位）。
   * 因为 CoRCCC 端侧隔离绝不注入假 ECN（且按 UE 1.1 §3.6.14 可在开启 RCCC 时关闭最后一跳交换机 ECN），发端收到的 `CSIG max(Delay)` 升高、网内 ECN 或 Trim NACK 全部反映真实核心路径拥塞，PCM LB 据此精准降低拥塞路径权重，使 UET 在 Mode 2 共享队列下自动绕开单路径 Cubic/BBR 制造的排队热点。

```cpp
// ==================== Receiver RCCC Credit Timer & Sender Speculative Gate ====================
void OnCreditTimer_VM(VMContext& vm, uint64_t now_ns) {
    double r_eff = min(vm.credit_rate_iso, vm.credit_rate_core);
    if (vm.active_senders.empty()) {
        vm.credit_timer_armed = false;
        return;
    }

    // Batch size scaled to avoid Credit CP PPS bottleneck at 256B/512B MTU on 1.6Tbps
    uint64_t batch_bytes = max((uint64_t)K_BATCH * vm.mtu, (uint64_t)MIN_CREDIT_GRANT_BYTES);

    // SIRD-style selection: skip credit-hoarding/stalled senders
    CCCState* src = SelectNextNonStalledSender(vm.active_senders);
    if (src != nullptr && src->credit_target > src->cumulative_credit) {
        uint64_t grant = min(batch_bytes, src->credit_target - src->cumulative_credit);
        src->cumulative_credit += grant;
        SendCreditCP(src, src->cumulative_credit); // pds.psn=0, ar=0, 256B quantized on wire
        src->unredeemed_credits += grant;
    }

    uint64_t interval_ns = (uint64_t)((double(batch_bytes) * 8.0 * 1e9) / (vm.C_i_bps * r_eff));
    ScheduleTimer(vm.credit_timer, max((uint64_t)1, interval_ns));
}

uint64_t ComputeInitialSpeculativeCredit(CCCState& ccc, uint64_t msg_bytes) {
    if (!ccc.enable_adaptive_spec) {
        return ccc.bdp_bytes; // Native UE 1.1 RCCC baseline
    }
    if (msg_bytes <= SHORT_FLOW_THRESH_BYTES) {
        return min(msg_bytes, ccc.bdp_bytes); // Short flow: 1-RTT completion
    }
    uint64_t base_spec = M_SPEC_MTUS * ccc.mtu;
    if (ccc.recent_trim_or_high_delay) {
        base_spec = max(2 * ccc.mtu, base_spec >> 1);
    }
    return base_spec;
}
```

---

## 4. 关键默认参数参考表（800Gbps / 1.6Tbps）

| 参数名                 | 符号                        | 推荐默认值               | 说明                                                     |
| :--------------------- | :-------------------------- | :----------------------- | :------------------------------------------------------- |
| 根桶微余量因子         | $\eta$                    | `0.98`                 | 留出 2% 虚拟余量提前吸收 1-RTT 过渡尖峰                  |
| 根桶容量               | $B_{\text{root}}$         | `0.5 * C_i * base_rtt` | 800G/10µs 下约 500 KB；1.6T/10µs 下约 1 MB             |
| 虚拟队列预警水线       | $\theta$                  | `0.5`                  | $Q_{\text{virt}} \ge 0.5 B_{\text{root}}$ 触发隔离反压 |
| 隔离控制更新周期       | `ISO_UPDATE_DELTA`        | `1 us`                 | 与 UE 1.1 `CC_INVOCATION_DELTA` 对齐                   |
| 闭环加性恢复步长       | `R_AI_ISO`                | `0.02`                 | 非饱和态 `credit_rate_iso` 每周期加性增量              |
| Variant B 比例回退系数 | `BETA_ISO`                | `0.25`                 | 仅 Variant B 纯 3 桶模式使用                             |
| 核心网 EWMA 增益       | `g`, `f`                | `1/16`                 | 对齐 UE 1.1 Table 3-104（BDP $\ge$ 400Gbps 推荐值）    |
| 核心网目标利用率       | `target_u`                | `1.5`                  | 对应约 `0.5 * base_rtt` 目标排队延迟                   |
| 最小信用批次字节       | `MIN_CREDIT_GRANT_BYTES`  | `8 KB` – `16 KB`    | 保护 256B/512B 小 MTU 在 1.6T 下控制面不超载             |
| 短流直通阈值           | `SHORT_FLOW_THRESH_BYTES` | `32 KB` – `64 KB`   | $\le$ 阈值全额首 RTT 投机；$>$ 阈值收紧至 4–8 MTU   |

---

## 5. NS-3 模块映射与 5 阶段递进验证路线

### 5.1 NS-3 核心类与改造映射

| NS-3 模块 / 类                          | 所在节点    | 改动说明                                                                                                                                                                                                                          |
| :-------------------------------------- | :---------- | :-------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| `SwitchNode`（扩展）                  | 交换机      | 保持队列调度与 CC 不变；新增 Mode 1（分离队列+PFC）/ Mode 2（共享有损队列）开关；新增 UE 1.1 Packet Trimming（`DSCP_TRIMMED` + 高优队列）与 CSIG `max(Delay)` 跳内最大排队时延写入开关。                                      |
| `ns3::TcpCubic` / `ns3::TcpBbr`     | 主机侧      | **零改动**，直接复用 NS-3 原生 TCP 协议栈。                                                                                                                                                                                 |
| `UetRcccSender` / `UetRcccReceiver` | 网卡侧      | 实现 UE 1.1 §3.6.14 核心 RCCC 状态机（PDC Group → CCC 聚合、`credit_target`、`cumulative_credit`、Credit CP、Trim NACK 快速重传、SourceCreditTimer）与 §3.6.14.7.2.2 聚合速率控制；内置自适应首 RTT 投机与 SIRD 回收开关。 |
| `UetPcmLoadBalancer`                  | 网卡发端    | UDP 源端口 entropy 多路径喷洒 + 纯净信号熵值健康表；统计 `invalid_lb_switch_count`。                                                                                                                                            |
| `CoRcccDhtbArbiter`                   | 网卡收端 NP | 演进自复现的 Jakiro DHTB；实现 Per-VM 3 桶 + 根桶连续水位 $Q_{\text{virt}}$、Variant A/B 切换、Port Root 桶（之后扩展）以及物理缓冲队列消融对照组开关。                                                                         |

### 5.2 分阶段仿真与消融实验计划（Stage 0 → Stage 4）

* **Stage 0（Jakiro 基线迁移）**：保持现有 Jakiro（RoCEv2/DCQCN + TCP）算法不变，迁移至 800G/1.6T、Cubic/BBR 与 Mode 1/Mode 2，量化 DCQCN 慢收敛引起的 VM 瞬时超限及 Mode 2 有损共享队列下的尾丢包退化。
* **Stage 1（UET RCCC 底座接入与矛盾暴露）**：接入 `UetRcccSender/Receiver`、`UetPcmLoadBalancer`、Switch Trim/CSIG 及对照用原生 NSCC。对比 ① **UET RCCC + TCP 裸跑** 与 ② **朴素拼接 Jakiro + UET（RX 侧给 UET 打 ECN）**，量化朴素打假 ECN 引起的 `invalid_lb_switch_count` 激增与多 RTT 震荡。
* **Stage 2（CoRCCC 核心解耦上线）**：启用 `CoRcccDhtbArbiter` 驱动 Per-VM `credit_rate_iso` 并禁止 RX 给 UET 打 ECN。测试 6:4 / 8:2 / 2:8 动态借用收敛、流数比 `{1:1, 10:100, 1:1000, 1000:1}` 隔离精度、对抗性 BBR 压制，以及 **Naive Jakiro vs Variant A vs Variant B vs 物理缓冲队列** 四向消融。
* **Stage 3（FCT 深度优化消融）**：在超订阅 Leaf-Spine + Mode 2 共享有损队列 + 长短流混合 + 多源 Incast 下，逐项累加开启 `enable_core_csig_rc`、`enable_adaptive_spec`、`enable_sird_reclaim`、`enable_pure_signal_lb`，对比原生 NSCC / 原生 RCCC / NSCC+RCCC，验证分档 FCT（`<10KB`, `10–100KB`, `100KB–1MB`, `>1MB`）全面突破 **>5%** 验收线。
* **Stage 4（合同全维度压测与顶会扩展）**：完成 800G/1.6T 速率、256B–4KB MTU、8K 并发活跃 QP、10:90–90:10 动态流量比、无 Trim/无 CSIG 降级鲁棒性及多 VM 超卖端口隔离矩阵。

---

## 6. 已知边界与顶会深化方向（Beyond-Contract）

1. **跨接收端核心网黑盒碰撞边界**：本方案严格保证共享同一接收端/物理网卡的流数无关比例隔离，并借由 `CSIG max(Delay)` 与纯净信号多路径喷洒缓解超订阅核心网拥塞。当 UET 与黑盒外部 TCP 发往**不同接收端**并在核心交换机窄瓶颈强碰撞时，纯端侧零改交换机方案无法对黑盒 TCP 施加核内租户级硬隔离——论文评估中须单设该边界实验，如实量化多路径避让的缓解幅度与物理极限。
2. **黑盒丢包 vs. 无损主机协同拓展对照**：受合同“主机侧 TCP 不可控”约束，主方案对 BBR 与非 ECN Cubic 采用 RX 丢包；在顶会论文拓展章节中，可增设“黑盒丢包 vs. ECN-Cubic（IP CE 辅助）vs.”三组对照，量化主机协同可进一步释放的 TCP 尾延迟收益。（但是我还是觉得就直接丢包吧，因为支持ECN的还需要几个RTT看看sender是否降速，如果没有降速，还是得fallback到丢包来兜底，之后有时间再对比）

---

## 7. 参考标准与核心文献

* **[UE 1.1]** Ultra Ethernet Consortium, *Ultra Ethernet Specification v1.1* (§3.2.3 CMS/CCC, §3.5.15.1 Packet Trimming, §3.6.14 RCCC & §3.6.14.7.2.2 Aggregate Rate Control, §3.6.18 PCM, §4.2.9.3 CSIG `max(Delay)`).
* **[Jakiro ’25]** ByteDance, *Jakiro: Enabling RDMA and TCP over Virtual Private Cloud*, SIGCOMM 2025.
* **[SIRD ’25]** Prasopoulos et al., *SIRD: Receiver-Driven Scheduling for Shared-Link Congestion*, NSDI 2025.
* **[TOCC ’25]** Liu et al., *An Anatomy of Token-Based Congestion Control*, IEEE/ACM ToN 2025.
* **[PicNIC ’19]** Kumar et al., *PicNIC: Predictable Virtualized NIC*, SIGCOMM 2019.
* **[HULL ’12]** Alizadeh et al., *Less Is More: Trading a Little Bandwidth for Ultra-Low Latency in the Data Center*, NSDI 2012.
* **[DCQCN+ ’18]** Gao et al., *When Cloud Storage Meets RDMA (DCQCN+)*, ICNP 2018.
