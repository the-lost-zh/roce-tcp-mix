/*
 * Ultra Ethernet Transport (UE 1.1) L4 Protocol Implementation
 * Stage 1 CoRCCC Prototype
 */

#include "uet-l4-protocol.h"

#include "dcb-net-device.h"
#include "jakiro-traffic-control.h"
#include "pausable-queue-disc.h"

#include "ns3/boolean.h"
#include "ns3/double.h"
#include "ns3/enum.h"
#include "ns3/ipv4-end-point.h"
#include "ns3/ipv4-l3-protocol.h"
#include "ns3/ipv4-route.h"
#include "ns3/ipv4-routing-protocol.h"
#include "ns3/log.h"
#include "ns3/node.h"
#include "ns3/simulator.h"
#include "ns3/socket.h"
#include "ns3/uinteger.h"

#include <algorithm>
#include <cmath>

namespace ns3
{

NS_LOG_COMPONENT_DEFINE("UetL4Protocol");
NS_OBJECT_ENSURE_REGISTERED(UetL4Protocol);

TypeId
UetL4Protocol::GetTypeId()
{
    static TypeId tid =
        TypeId("ns3::UetL4Protocol")
            .SetParent<UdpBasedL4Protocol>()
            .SetGroupName("Dcb")
            .AddConstructor<UetL4Protocol>()
            .AddAttribute("Delivery",
                          "Reliable CCC binding: RUD shares per FEP/TC; ROD binds one per PDC",
                          EnumValue(RUD),
                          MakeEnumAccessor(&UetL4Protocol::m_delivery),
                          MakeEnumChecker(RUD, "RUD", ROD, "ROD"))
            .AddAttribute("CcMode",
                          "UET congestion control mode: RCCC, NSCC, or NSCC_RCCC",
                          EnumValue(UET_CC_RCCC),
                          MakeEnumAccessor(&UetL4Protocol::m_ccMode),
                          MakeEnumChecker(UET_CC_RCCC,
                                          "RCCC",
                                          UET_CC_NSCC,
                                          "NSCC",
                                          UET_CC_NSCC_RCCC,
                                          "NSCC_RCCC"))
            .AddAttribute("MtuBytes",
                          "Default UET payload MTU in bytes",
                          UintegerValue(4096u),
                          MakeUintegerAccessor(&UetL4Protocol::m_mtuBytes),
                          MakeUintegerChecker<uint32_t>())
            .AddAttribute("BaseRtt",
                          "Default base RTT for BDP/NSCC/RCCC calculations",
                          TimeValue(MicroSeconds(10)),
                          MakeTimeAccessor(&UetL4Protocol::m_baseRtt),
                          MakeTimeChecker())
            .AddAttribute("CreditBatchK",
                          "Number of MTUs granted per RCCC Credit CP (UE 1.1 default 4-8)",
                          UintegerValue(4u),
                          MakeUintegerAccessor(&UetL4Protocol::m_creditBatchK),
                          MakeUintegerChecker<uint32_t>())
            .AddAttribute("MinCreditGrantBytes",
                          "Optional minimum byte floor per Credit CP grant",
                          UintegerValue(0u),
                          MakeUintegerAccessor(&UetL4Protocol::m_minCreditGrantBytes),
                          MakeUintegerChecker<uint32_t>())
            .AddAttribute("CreditRate",
                          "RCCC destination credit_rate multiplier in (0, 1]",
                          DoubleValue(1.0),
                          MakeDoubleAccessor(&UetL4Protocol::m_creditRate),
                          MakeDoubleChecker<double>(0.001, 1.0))
            .AddAttribute("EnableTrimDscp",
                          "Mark outgoing UET data packets with DSCP_TRIMMABLE",
                          BooleanValue(true),
                          MakeBooleanAccessor(&UetL4Protocol::m_enableTrimDscp),
                          MakeBooleanChecker())
            .AddAttribute("QuantizeCredit256B",
                          "Quantize wire credit_target and cumulative_credit in 256B units",
                          BooleanValue(true),
                          MakeBooleanAccessor(&UetL4Protocol::m_quantizeCredit256B),
                          MakeBooleanChecker())
            .AddAttribute("LbMode",
                          "PCM load balancer mode: ECN_AWARE or ROUND_ROBIN",
                          EnumValue(UET_LB_ECN_AWARE),
                          MakeEnumAccessor(&UetL4Protocol::m_lbMode),
                          MakeEnumChecker(UET_LB_ROUND_ROBIN,
                                          "ROUND_ROBIN",
                                          UET_LB_ECN_AWARE,
                                          "ECN_AWARE"))
            .AddAttribute("LbEntropyCount",
                          "Number of UDP source port entropy slots per CCC",
                          UintegerValue(16u),
                          MakeUintegerAccessor(&UetL4Protocol::m_lbEntropyCount),
                          MakeUintegerChecker<uint32_t>())
            .AddAttribute("Rto",
                          "Inferred loss retransmission timeout",
                          TimeValue(MicroSeconds(200)),
                          MakeTimeAccessor(&UetL4Protocol::m_rto),
                          MakeTimeChecker())
            .AddAttribute("SourceCreditTimeout",
                          "UE 1.1 SourceCreditTimer interval to recover from Credit CP loss",
                          TimeValue(MicroSeconds(50)),
                          MakeTimeAccessor(&UetL4Protocol::m_sourceCreditTimeout),
                          MakeTimeChecker())
            .AddAttribute("ControlPriority",
                          "Priority class (TC_high) for UET ACK/NACK/Credit CP",
                          UintegerValue(7u),
                          MakeUintegerAccessor(&UetL4Protocol::m_controlPriority),
                          MakeUintegerChecker<uint8_t>())
            .AddAttribute("NsccUseCsig",
                          "Use CSIG max(Delay) in NSCC when available",
                          BooleanValue(true),
                          MakeBooleanAccessor(&UetL4Protocol::m_nsccUseCsig),
                          MakeBooleanChecker())
            .AddAttribute("EnableIdlePreCredit",
                          "Enable UE 1.1 idle sender pre-crediting up to MaxWnd",
                          BooleanValue(false),
                          MakeBooleanAccessor(&UetL4Protocol::m_enableIdlePreCredit),
                          MakeBooleanChecker())
            .AddAttribute("FixedBatchCreditCadence",
                          "UE 1.1 §3.6.14.6: advance credit_timer by full k*MTU service period per tick",
                          BooleanValue(true),
                          MakeBooleanAccessor(&UetL4Protocol::m_fixedBatchCreditCadence),
                          MakeBooleanChecker())
            .AddAttribute("RcccLinkRate",
                          "Optional override for RCCC receiver credit link rate (0bps = NIC wire rate)",
                          DataRateValue(DataRate("0bps")),
                          MakeDataRateAccessor(&UetL4Protocol::m_rcccLinkRate),
                          MakeDataRateChecker());
    return tid;
}

UetL4Protocol::UetL4Protocol()
{
    NS_LOG_FUNCTION(this);
    m_innerEndPoints = new InnerEndPointDemux(1, 65000);
}

UetL4Protocol::~UetL4Protocol() = default;

void
UetL4Protocol::DoDispose()
{
    for (auto& kv : m_senderCccs)
    {
        if (kv.second)
        {
            kv.second->rccc.CancelTimers();
            if (kv.second->rtoCheckEvent.IsRunning())
            {
                Simulator::Cancel(kv.second->rtoCheckEvent);
            }
        }
    }
    for (auto& kv : m_portPacers)
    {
        if (kv.second.nextTxEvent.IsRunning())
        {
            Simulator::Cancel(kv.second.nextTxEvent);
        }
    }
    for (auto& kv : m_receivers)
    {
        if (kv.second)
        {
            kv.second->CancelTimers();
        }
    }
    m_senderCccs.clear();
    m_cccIdToKey.clear();
    m_nextCccId.clear();
    m_pdcMap.clear();
    m_portPacers.clear();
    m_receivers.clear();
    m_rxPdcs.clear();
    UdpBasedL4Protocol::DoDispose();
}

void
UetL4Protocol::FinishSetup(Ipv4EndPoint* const udpEndPoint)
{
    NS_LOG_FUNCTION(this);
    if (udpEndPoint != nullptr)
    {
        udpEndPoint->SetRxCallback(MakeCallback(&UetL4Protocol::HandleUdpReceive, this));
        udpEndPoint->SetDestroyCallback(MakeCallback(&UetL4Protocol::Destroy, this));
    }
    else
    {
        NS_FATAL_ERROR("UetL4Protocol: No UDP endpoint allocated.");
    }
}

uint32_t
UetL4Protocol::GetHeaderSize() const
{
    return 14u + 20u + 8u + UetHeader::SERIALIZED_SIZE; // Eth + IPv4 + UDP + UetHeader
}

InnerEndPoint*
UetL4Protocol::Allocate(uint32_t dstPort)
{
    return m_innerEndPoints->Allocate(dstPort);
}

bool
UetL4Protocol::CheckLocalPortExist(uint32_t localPort)
{
    return m_innerEndPoints->LookupPortLocal(localPort);
}

Ptr<Socket>
UetL4Protocol::CreateSocket()
{
    Ptr<UetSocket> socket = CreateObject<UetSocket>();
    socket->SetNode(m_node);
    socket->SetInnerUdpProtocol(this);
    socket->SetPdcId(m_nextPdcId++);
    socket->SetMss(m_mtuBytes);
    socket->SetBaseRtt(m_baseRtt);
    m_sockets.emplace_back(socket);
    m_pdcMap[socket->GetPdcId()] = socket;
    ++m_stats.totalPdcCount;
    return socket;
}

uint32_t
UetL4Protocol::ParseInnerPort(Ptr<Packet> packet,
                              Ipv4Header header,
                              uint16_t port,
                              Ptr<Ipv4Interface> incomingIntf)
{
    (void)header;
    (void)port;
    (void)incomingIntf;
    UetHeader uetHdr;
    packet->PeekHeader(uetHdr);
    return uetHdr.GetPdcId();
}

DataRate
UetL4Protocol::ResolveDeviceRate(uint32_t devIdx) const
{
    if (m_rcccLinkRate.GetBitRate() > 0)
    {
        return m_rcccLinkRate;
    }
    if (m_node != nullptr && devIdx < m_node->GetNDevices())
    {
        Ptr<DcbNetDevice> dcbDev = DynamicCast<DcbNetDevice>(m_node->GetDevice(devIdx));
        if (dcbDev != nullptr)
        {
            return dcbDev->GetDataRate();
        }
    }
    return DataRate("800Gbps");
}

uint8_t
UetL4Protocol::ResolveSafeControlPriority(uint32_t devIdx) const
{
    uint8_t prio = m_controlPriority;
    if (m_node != nullptr && devIdx < m_node->GetNDevices())
    {
        Ptr<DcbNetDevice> dcbDev = DynamicCast<DcbNetDevice>(m_node->GetDevice(devIdx));
        if (dcbDev != nullptr && dcbDev->GetQueueDisc() != nullptr)
        {
            uint32_t nq = dcbDev->GetQueueDisc()->GetNQueueDiscClasses();
            if (nq > 0 && prio >= nq)
            {
                prio = static_cast<uint8_t>(nq - 1);
            }
        }
    }
    return prio;
}

Ptr<Ipv4Route>
UetL4Protocol::ResolveRoute(Ipv4Address saddr, Ipv4Address daddr) const
{
    if (m_node == nullptr)
    {
        return nullptr;
    }
    Ptr<Ipv4> ipv4 = m_node->GetObject<Ipv4>();
    if (ipv4 == nullptr || ipv4->GetRoutingProtocol() == nullptr)
    {
        return nullptr;
    }
    Ipv4Header hdr;
    hdr.SetDestination(daddr);
    hdr.SetSource(saddr);
    hdr.SetProtocol(UdpL4Protocol::PROT_NUMBER);
    Socket::SocketErrno errno_ = Socket::ERROR_NOTERROR;
    Ptr<Packet> dummy = Create<Packet>();
    Ptr<Ipv4Route> rt = ipv4->GetRoutingProtocol()->RouteOutput(dummy, hdr, nullptr, errno_);
    if (rt != nullptr && saddr != Ipv4Address::GetZero())
    {
        rt->SetSource(saddr);
    }
    return rt;
}

std::shared_ptr<UetL4Protocol::SenderCcc>
UetL4Protocol::GetOrCreateSenderCcc(Ptr<UetSocket> socket)
{
    Ipv4Address srcIp = socket->GetEffectiveSrcIp();
    Ipv4Address dstIp = socket->GetEffectiveDstIp();
    uint8_t tc = socket->GetTrafficClass();
    UetCccKey key{srcIp.Get(), dstIp.Get(), tc, m_delivery == ROD ? socket->GetPdcId() : 0u};

    NS_ABORT_MSG_IF(socket->GetMss() > m_mtuBytes, "UET MSS exceeds configured payload MTU");
    auto it = m_senderCccs.find(key);
    if (it != m_senderCccs.end())
    {
        auto ccc = it->second;
        socket->SetCccId(ccc->cccId);
        if (std::find(ccc->pdcs.begin(), ccc->pdcs.end(), socket) == ccc->pdcs.end())
        {
            ccc->pdcs.push_back(socket);
        }
        return ccc;
    }

    auto ccc = std::make_shared<SenderCcc>();
    ccc->key = key;
    auto& allocated = m_nextCccId[{srcIp.Get(), dstIp.Get()}];
    NS_ABORT_MSG_IF(allocated >= 256, "UE 1.1 CCC_ID space exhausted for this FEP pair");
    ccc->cccId = (++allocated) & 0xffu;
    ccc->srcIp = srcIp;
    ccc->dstIp = dstIp;
    ccc->tc = tc;
    ccc->mtuBytes = m_mtuBytes + UetHeader::NOMINAL_OVERHEAD;
    ccc->route = socket->GetCachedRoute();
    if (ccc->route == nullptr)
    {
        ccc->route = ResolveRoute(srcIp, dstIp);
    }
    ccc->outDevIdx = (ccc->route != nullptr && ccc->route->GetOutputDevice() != nullptr)
                         ? ccc->route->GetOutputDevice()->GetIfIndex()
                         : 1u;

    DataRate linkRate = ResolveDeviceRate(ccc->outDevIdx);
    uint64_t rttNs = static_cast<uint64_t>(
        std::max<int64_t>(2000LL, socket->GetBaseRtt().GetNanoSeconds()));
    if (rttNs == 0)
    {
        rttNs = static_cast<uint64_t>(m_baseRtt.GetNanoSeconds());
    }
    ccc->baseRttNs = rttNs;

    // Configure NSCC
    UetNsccConfig nsccCfg;
    nsccCfg.linkSpeedBps = linkRate.GetBitRate();
    nsccCfg.baseRttNs = rttNs;
    nsccCfg.mtuBytes = ccc->mtuBytes;
    nsccCfg.trimming = m_enableTrimDscp;
    nsccCfg.csigMaxDelayEnable = m_nsccUseCsig;
    ccc->nscc.Configure(nsccCfg);

    // Configure RCCC Sender (UE 1.1 §3.6.14: initial MaxWnd speculative credit)
    UetRcccSenderConfig rcccCfg;
    rcccCfg.cccId = ccc->cccId;
    rcccCfg.mtuBytes = ccc->mtuBytes;
    rcccCfg.bdpBytes = ccc->nscc.GetBdpBytes();
    rcccCfg.maxWndBytes = ccc->nscc.GetMaxWndBytes();
    // Table 3-100 initializes speculative credit to MaxWnd.
    rcccCfg.initialSpecCreditBytes = rcccCfg.maxWndBytes;
    rcccCfg.sourceCreditTimeoutNs = std::max<uint64_t>(
        static_cast<uint64_t>(m_sourceCreditTimeout.GetNanoSeconds()),
        std::max<uint64_t>(rttNs * 8ULL, m_rto.GetNanoSeconds()));
    rcccCfg.quantize256B = m_quantizeCredit256B;
    ccc->rccc.Configure(rcccCfg);
    ccc->rccc.SetSendCreditReqCallback([this, key](uint64_t targetBytes) {
        SendCreditRequestCp(key, targetBytes);
    });

    // Configure PCM Load Balancer
    uint32_t lbSeed = (m_node ? m_node->GetId() * 97u : 0u) + ccc->cccId;
    ccc->lb.Configure(lbSeed, m_lbEntropyCount, m_lbMode);

    ccc->pdcs.push_back(socket);
    socket->SetCccId(ccc->cccId);

    m_senderCccs.emplace(key, ccc);
    m_cccIdToKey.emplace(CccIndex{srcIp.Get(), dstIp.Get(), ccc->cccId}, key);
    m_stats.activeCccCount = m_senderCccs.size();
    return ccc;
}

std::shared_ptr<UetRcccReceiver>
UetL4Protocol::GetOrCreateReceiver(Ipv4Address localDstIp, uint8_t tc, uint32_t mtuHint)
{
    auto key = (uint64_t(localDstIp.Get()) << 8) | tc;
    auto it = m_receivers.find(key);
    if (it != m_receivers.end())
    {
        return it->second;
    }

    uint32_t devIdx = (m_node != nullptr && m_node->GetNDevices() > 1) ? 1u : 0u;
    DataRate linkRate = ResolveDeviceRate(devIdx);
    uint64_t rttNs = static_cast<uint64_t>(std::max<int64_t>(2000LL, m_baseRtt.GetNanoSeconds()));
    unsigned __int128 bdp128 =
        (static_cast<unsigned __int128>(linkRate.GetBitRate()) *
         static_cast<unsigned __int128>(rttNs)) /
        8000000000ULL;
    (void)mtuHint;
    uint32_t effMtu = m_mtuBytes + UetHeader::NOMINAL_OVERHEAD;
    uint64_t bdpBytes = std::max<uint64_t>(effMtu * 4ULL, static_cast<uint64_t>(bdp128));

    UetRcccReceiverConfig rxCfg;
    rxCfg.linkSpeedBps = linkRate.GetBitRate();
    rxCfg.mtuBytes = effMtu;
    rxCfg.kBatchMtu = m_creditBatchK;
    rxCfg.minGrantBytes = m_minCreditGrantBytes;
    rxCfg.maxWndBytes = (bdpBytes * 3ULL) / 2ULL;
    rxCfg.creditRate = m_creditRate;
    rxCfg.enableIdlePreCredit = m_enableIdlePreCredit;
    rxCfg.quantize256B = m_quantizeCredit256B;
    rxCfg.fixedBatchCadence = m_fixedBatchCreditCadence;

    auto rx = std::make_shared<UetRcccReceiver>(rxCfg);
    rx->SetSendCreditCpCallback(
        [this, localDstIp](Ipv4Address srcIp, uint32_t cccId, uint8_t tcVal, uint64_t cumCredit) {
            SendCreditCpFromReceiver(localDstIp, srcIp, cccId, tcVal, cumCredit);
        });
    m_receivers.emplace(key, rx);
    return rx;
}

void
UetL4Protocol::SetReceiverCreditRate(Ipv4Address localIp, uint8_t tc, double creditRate)
{
    auto key = (uint64_t(localIp.Get()) << 8) | tc;
    auto it = m_receivers.find(key);
    if (it != m_receivers.end() && it->second != nullptr)
    {
        it->second->SetCreditRate(creditRate);
    }
}

uint64_t
UetL4Protocol::GetEffectiveNsccCwnd(const SenderCcc& ccc) const
{
    if (m_ccMode == UET_CC_RCCC)
    {
        return ccc.nscc.GetMaxWndBytes();
    }
    return ccc.nscc.GetCwndBytes();
}

bool
UetL4Protocol::CanCccTransmit(SenderCcc& ccc, uint32_t nextPayloadBytes)
{
    if (nextPayloadBytes == 0)
    {
        return false;
    }
    nextPayloadBytes += UetHeader::NOMINAL_OVERHEAD;
    uint64_t effCwnd = GetEffectiveNsccCwnd(ccc);
    switch (m_ccMode)
    {
    case UET_CC_RCCC:
        return ccc.rccc.CanSend(effCwnd, nextPayloadBytes);
    case UET_CC_NSCC:
        return ccc.nscc.CanSend(nextPayloadBytes);
    case UET_CC_NSCC_RCCC:
        return ccc.rccc.CanSend(effCwnd, nextPayloadBytes) && ccc.nscc.CanSend(nextPayloadBytes);
    }
    return false;
}

void
UetL4Protocol::OnSocketNewData(Ptr<UetSocket> socket, uint64_t addedBytes, uint32_t addedPkts)
{
    auto ccc = GetOrCreateSenderCcc(socket);
    if (m_ccMode != UET_CC_NSCC)
    {
        const uint64_t overhead = static_cast<uint64_t>(addedPkts) * UetHeader::NOMINAL_OVERHEAD;
        ccc->rccc.OnNewData(addedBytes + overhead, GetEffectiveNsccCwnd(*ccc));
    }
    EnqueueCccForTx(ccc);
}

void
UetL4Protocol::EnqueueCccForTx(const std::shared_ptr<SenderCcc>& ccc)
{
    if (!ccc)
    {
        return;
    }
    PortTxPacer& pacer = m_portPacers[ccc->outDevIdx];
    pacer.linkRate = ResolveDeviceRate(ccc->outDevIdx);
    if (!ccc->queuedInPacer)
    {
        pacer.readyQueue.push_back(ccc->key);
        ccc->queuedInPacer = true;
    }
    if (!pacer.busy)
    {
        pacer.busy = true;
        // Schedule immediately (0 ns) so current call stack finishes cleanly
        pacer.nextTxEvent =
            Simulator::ScheduleNow(&UetL4Protocol::RunPortPacer, this, ccc->outDevIdx);
    }
}

void
UetL4Protocol::EnsureRtoTimerRunning(const std::shared_ptr<SenderCcc>& ccc)
{
    if (!ccc || ccc->rtoCheckEvent.IsRunning())
    {
        return;
    }
    bool anyInflight = false;
    for (const auto& pdc : ccc->pdcs)
    {
        if (pdc && pdc->GetInflightCount() > 0)
        {
            anyInflight = true;
            break;
        }
    }
    if (!anyInflight)
    {
        return;
    }
    uint64_t rtoNs = std::max<uint64_t>(
        static_cast<uint64_t>(m_rto.GetNanoSeconds()),
        ccc->baseRttNs * 8ULL);
    uint64_t checkIntervalNs = std::max<uint64_t>(10000ULL, rtoNs / 2ULL);
    ccc->rtoCheckEvent = Simulator::Schedule(NanoSeconds(checkIntervalNs),
                                             &UetL4Protocol::CheckCccRto,
                                             this,
                                             ccc->key);
}

void
UetL4Protocol::CheckCccRto(UetCccKey key)
{
    auto it = m_senderCccs.find(key);
    if (it == m_senderCccs.end() || !it->second)
    {
        return;
    }
    auto ccc = it->second;
    const uint64_t nowNs = static_cast<uint64_t>(Simulator::Now().GetNanoSeconds());
    const uint64_t rtoNs = std::max<uint64_t>(
        static_cast<uint64_t>(m_rto.GetNanoSeconds()),
        ccc->baseRttNs * 8ULL);

    bool anyLost = false;
    bool anyInflight = false;
    UetEcnDiagTag emptyDiag;
    for (auto& pdc : ccc->pdcs)
    {
        if (!pdc || pdc->IsCompleted())
        {
            continue;
        }
        std::vector<UetSocket::LostPktInfo> lostList;
        pdc->CheckInferredLoss(nowNs, rtoNs, lostList);
        for (const auto& lost : lostList)
        {
            anyLost = true;
            ++m_stats.rtoLossCount;
            ccc->lb.ProcessEv(lost.entropyPort, UetLbEvent::TIMEOUT, nowNs, emptyDiag);
            if (m_ccMode != UET_CC_RCCC)
            {
                ccc->nscc.OnInferredLoss(lost.payloadBytes + UetHeader::NOMINAL_OVERHEAD, nowNs);
            }
            if (m_ccMode != UET_CC_NSCC)
            {
                ccc->rccc.OnInferredLoss(true, lost.payloadBytes + UetHeader::NOMINAL_OVERHEAD, GetEffectiveNsccCwnd(*ccc));
            }
        }
        if (pdc->GetInflightCount() > 0)
        {
            anyInflight = true;
        }
    }

    if (anyLost)
    {
        EnqueueCccForTx(ccc);
    }
    if (anyInflight)
    {
        EnsureRtoTimerRunning(ccc);
    }
}

void
UetL4Protocol::RunPortPacer(uint32_t outDevIdx)
{
    auto pIt = m_portPacers.find(outDevIdx);
    if (pIt == m_portPacers.end())
    {
        return;
    }
    PortTxPacer& pacer = pIt->second;

    while (!pacer.readyQueue.empty())
    {
        UetCccKey key = pacer.readyQueue.front();
        pacer.readyQueue.pop_front();

        auto cIt = m_senderCccs.find(key);
        if (cIt == m_senderCccs.end() || !cIt->second)
        {
            continue;
        }
        auto ccc = cIt->second;
        ccc->queuedInPacer = false;

        // Round-robin pick a PDC within this CCC that has data or retx ready
        Ptr<UetSocket> chosenPdc = nullptr;
        const std::size_t nPdcs = ccc->pdcs.size();
        for (std::size_t step = 0; step < nPdcs; ++step)
        {
            std::size_t idx = (ccc->rrCursor + step) % nPdcs;
            Ptr<UetSocket> cand = ccc->pdcs[idx];
            if (cand && !cand->IsCompleted() && cand->HasPacketToSend())
            {
                chosenPdc = cand;
                ccc->rrCursor = static_cast<uint32_t>((idx + 1) % nPdcs);
                break;
            }
        }

        if (!chosenPdc)
        {
            continue;
        }

        uint32_t nextPayload = chosenPdc->PeekNextSendBytes();
        if (!CanCccTransmit(*ccc, nextPayload))
        {
            // Blocked by credit or cwnd; will be re-enqueued on Credit CP / ACK / NACK
            continue;
        }

        uint32_t psn = 0;
        uint32_t payloadBytes = 0;
        bool isRetx = false;
        bool isFin = false;
        if (!chosenPdc->PopNextPacketToSend(psn, payloadBytes, isRetx, isFin))
        {
            continue;
        }

        const uint64_t nowNs = static_cast<uint64_t>(Simulator::Now().GetNanoSeconds());
        UetSwitchMetaTag forward;
        forward.previousPort = ccc->lb.LastPort();
        const uint16_t entropyPort = ccc->lb.SelectEntropyPort();
        forward.cause = ccc->lb.LastCause();

        // Update sender CC state BEFORE building header so piggybacked credit_target is up to date
        if (m_ccMode != UET_CC_RCCC)
        {
            ccc->nscc.OnSend(payloadBytes + UetHeader::NOMINAL_OVERHEAD);
        }
        if (m_ccMode != UET_CC_NSCC)
        {
            ccc->rccc.OnSend(payloadBytes + UetHeader::NOMINAL_OVERHEAD, isRetx, GetEffectiveNsccCwnd(*ccc));
        }

        UetHeader hdr;
        hdr.SetPacketType(UetHeader::DATA);
        hdr.SetTc(ccc->tc);
        hdr.SetCccId(ccc->cccId);
        hdr.SetPdcId(chosenPdc->GetPdcId());
        hdr.SetPsn(psn);
        hdr.SetAckPsn(0);
        hdr.SetCreditBytes(ccc->rccc.GetCreditTargetBytes(), m_quantizeCredit256B);
        hdr.SetPayloadBytes(payloadBytes);
        hdr.SetEntropyPort(entropyPort);
        hdr.SetTxTimestampNs(nowNs);
        hdr.SetFlag(UetHeader::FLAG_AR, true);
        hdr.SetFlag(UetHeader::FLAG_RETX, isRetx);
        hdr.SetFlag(UetHeader::FLAG_FIN, isFin);

        Ptr<Packet> pkt = Create<Packet>(payloadBytes);
        pkt->AddPacketTag(forward);
        pkt->AddHeader(hdr);

        // Stamp IPv4 ToS: DSCP_TRIMMABLE (or normal TC) + ECN_ECT1
        uint8_t dscp =
            m_enableTrimDscp ? UetHeader::MakeTrimmableDscp(ccc->tc) : (ccc->tc & 0x07u);
        uint8_t tos = static_cast<uint8_t>((dscp << 2) | Ipv4Header::ECN_ECT1);
        SocketIpTosTag tosTag;
        tosTag.SetTos(tos);
        pkt->AddPacketTag(tosTag);

        Ptr<Ipv4Route> rt = ccc->route ? ccc->route : ResolveRoute(ccc->srcIp, ccc->dstIp);
        SendWithUdpSrcPort(pkt, ccc->srcIp, ccc->dstIp, entropyPort, PROT_NUMBER, rt);

        chosenPdc->RecordPacketTransmitted(psn, payloadBytes, entropyPort, isRetx, nowNs);
        ++m_stats.dataTxPkts;
        m_stats.dataTxBytes += payloadBytes;
        if (isRetx)
        {
            ++m_stats.retxPkts;
            m_stats.retxBytes += payloadBytes;
        }
        EnsureRtoTimerRunning(ccc);

        // If this CCC still has more packets ready, re-queue at tail for round-robin across CCCs
        bool moreInCcc = false;
        for (const auto& pdc : ccc->pdcs)
        {
            if (pdc && !pdc->IsCompleted() && pdc->HasPacketToSend())
            {
                moreInCcc = true;
                break;
            }
        }
        if (moreInCcc)
        {
            pacer.readyQueue.push_back(ccc->key);
            ccc->queuedInPacer = true;
        }

        // Pace strictly at NIC line rate (including L2/L3/L4/UET framing)
        uint32_t wireBytes = payloadBytes + GetHeaderSize();
        auto tc = m_node->GetObject<JakiroTrafficControl>();
        if (tc && tc->GetConfigFlags().enableM1Vxlan) wireBytes += 50;
        Time txDelay = pacer.linkRate.CalculateBytesTxTime(wireBytes);
        if (txDelay < NanoSeconds(1))
        {
            txDelay = NanoSeconds(1);
        }
        pacer.nextTxEvent =
            Simulator::Schedule(txDelay, &UetL4Protocol::RunPortPacer, this, outDevIdx);
        return;
    }

    pacer.busy = false;
}

void
UetL4Protocol::SendCreditRequestCp(UetCccKey key, uint64_t creditTargetBytes)
{
    auto it = m_senderCccs.find(key);
    if (it == m_senderCccs.end() || !it->second)
    {
        return;
    }
    auto ccc = it->second;

    UetHeader hdr;
    hdr.SetPacketType(UetHeader::CREDIT_REQ_CP);
    hdr.SetTc(ccc->tc);
    hdr.SetCccId(ccc->cccId);
    hdr.SetPdcId(0);
    hdr.SetPsn(0);
    hdr.SetFlag(UetHeader::FLAG_AR, false);
    hdr.SetCreditBytes(creditTargetBytes, m_quantizeCredit256B);
    hdr.SetPayloadBytes(0);
    hdr.SetEntropyPort(static_cast<uint16_t>(49152u + (ccc->cccId % 16380u)));
    hdr.SetTxTimestampNs(static_cast<uint64_t>(Simulator::Now().GetNanoSeconds()));

    SendControlPacket(ccc->srcIp, ccc->dstIp, hdr, hdr.GetEntropyPort(), nullptr);
    ++m_stats.creditReqTxPkts;
}

void
UetL4Protocol::SendCreditCpFromReceiver(Ipv4Address localSrcIp,
                                        Ipv4Address dstSenderIp,
                                        uint32_t cccId,
                                        uint8_t tc,
                                        uint64_t cumulativeCreditBytes)
{
    // UE 1.1 §3.6.14: Credit CP has pds.psn = 0, ar = 0
    UetHeader hdr;
    hdr.SetPacketType(UetHeader::CREDIT_CP);
    hdr.SetTc(tc);
    hdr.SetCccId(cccId);
    hdr.SetPdcId(0);
    hdr.SetPsn(0);
    hdr.SetFlag(UetHeader::FLAG_AR, false);
    hdr.SetCreditBytes(cumulativeCreditBytes, m_quantizeCredit256B);
    hdr.SetPayloadBytes(0);
    hdr.SetEntropyPort(static_cast<uint16_t>(49152u + (cccId % 16380u)));
    hdr.SetTxTimestampNs(static_cast<uint64_t>(Simulator::Now().GetNanoSeconds()));

    SendControlPacket(localSrcIp, dstSenderIp, hdr, hdr.GetEntropyPort(), nullptr);
    ++m_stats.creditCpTxPkts;
}

void
UetL4Protocol::SendControlPacket(Ipv4Address saddr,
                                 Ipv4Address daddr,
                                 const UetHeader& hdr,
                                 uint16_t udpSrcPort,
                                 const UetEcnDiagTag* diagTagToEcho)
{
    Ptr<Ipv4Route> rt = ResolveRoute(saddr, daddr);
    uint32_t devIdx =
        (rt != nullptr && rt->GetOutputDevice() != nullptr) ? rt->GetOutputDevice()->GetIfIndex() : 1u;
    uint8_t ctrlPrio = ResolveSafeControlPriority(devIdx);

    Ptr<Packet> pkt = Create<Packet>(0);
    pkt->AddHeader(hdr);

    // Control packets ride TC_high without DSCP_TRIMMABLE and without ECN ECT
    SocketIpTosTag tosTag;
    tosTag.SetTos(static_cast<uint8_t>(ctrlPrio << 2));
    pkt->AddPacketTag(tosTag);

    if (diagTagToEcho != nullptr)
    {
        UetEcnDiagTag tagCopy = *diagTagToEcho;
        pkt->ReplacePacketTag(tagCopy);
    }

    SendWithUdpSrcPort(pkt, saddr, daddr, udpSrcPort, PROT_NUMBER, rt);
}

bool
UetL4Protocol::RxPdcState::Accept(uint32_t psn)
{
    if (psn < cumAckPsn) return false;
    auto& word = seen[(psn >> 6) % 1025];
    if (word.epoch != (psn >> 6)) word = Block{psn >> 6, 0};
    const uint64_t bit = uint64_t(1) << (psn & 63);
    if (word.mask & bit) return false;
    word.mask |= bit;
    uint32_t first = psn, after = psn + 1;
    auto left = ends.find(first);
    if (left != ends.end())
    {
        first = left->second;
        ends.erase(left);
        starts.erase(first);
    }
    auto right = starts.find(after);
    if (right != starts.end())
    {
        after = right->second;
        starts.erase(right);
        ends.erase(after);
    }
    if (first == cumAckPsn)
    {
        cumAckPsn = after;
    }
    else
    {
        starts[first] = after;
        ends[after] = first;
    }
    return true;
}

void
UetL4Protocol::HandleUdpReceive(Ptr<Packet> packet,
                                Ipv4Header ipv4Header,
                                uint16_t udpSrcPort,
                                Ptr<Ipv4Interface> incomingIntf)
{
    (void)udpSrcPort;
    (void)incomingIntf;
    if (packet->GetSize() < UetHeader::SERIALIZED_SIZE)
    {
        NS_LOG_WARN("UetL4Protocol: dropping runt packet size=" << packet->GetSize());
        return;
    }

    const uint64_t nowNs = static_cast<uint64_t>(Simulator::Now().GetNanoSeconds());
    const uint8_t dscp = static_cast<uint8_t>(ipv4Header.GetTos() >> 2);
    const bool ecnCe = (ipv4Header.GetEcn() == Ipv4Header::ECN_CE);

    UetSwitchMetaTag swMeta;
    const bool hasSwMeta = packet->PeekPacketTag(swMeta);
    UetEcnDiagTag ecnDiag;
    packet->PeekPacketTag(ecnDiag);

    UetHeader hdr;
    packet->RemoveHeader(hdr);

    const bool isTrimmed =
        UetHeader::IsDscpTrimmed(dscp) || (hasSwMeta && swMeta.IsTrimmed()) ||
        hdr.HasFlag(UetHeader::FLAG_TRIMMED);

    bool csigValid = false;
    uint32_t csigDelayNs = 0;
    if (hasSwMeta && swMeta.IsCsigValid())
    {
        csigValid = true;
        csigDelayNs = swMeta.GetCsigMaxDelayNs();
    }
    else if (hdr.HasFlag(UetHeader::FLAG_CSIG_VALID))
    {
        csigValid = true;
        csigDelayNs = hdr.GetCsigDelayNs();
    }

    if (csigValid)
    {
        ++m_stats.rxCsigValidPkts;
        if (csigDelayNs > m_stats.maxObservedCsigDelayNs)
        {
            m_stats.maxObservedCsigDelayNs = csigDelayNs;
        }
    }

    const Ipv4Address srcIp = ipv4Header.GetSource();
    const Ipv4Address dstIp = ipv4Header.GetDestination();

    switch (hdr.GetPacketType())
    {
    case UetHeader::DATA:
    {
        if (!isTrimmed && packet->GetSize() != hdr.GetPayloadBytes()) return;
        if (hasSwMeta && swMeta.firstEgress)
        {
            auto& ports = m_observedRoutes[(uint64_t(srcIp.Get()) << 32) | hdr.GetCccId()];
            const auto previous = ports.find(swMeta.previousPort);
            if (swMeta.cause)
            {
                if (previous == ports.end()) ++m_stats.unresolvedPathChanges;
                else if (previous->second != swMeta.firstEgress)
                {
                    ++m_stats.lbPathChanges;
                    m_stats.invalidPathChanges += swMeta.cause > 1;
                }
            }
            ports[hdr.GetEntropyPort()] = swMeta.firstEgress;
        }
        // Receiver RCCC updates credit_target on BOTH full data and trimmed headers (UE 1.1 §3.6.14.6)
        if (m_ccMode != UET_CC_NSCC)
        {
            auto rx = GetOrCreateReceiver(dstIp, hdr.GetTc(), m_mtuBytes);
            rx->OnRx(srcIp,
                     hdr.GetCccId(),
                     hdr.GetTc(),
                     hdr.GetCreditBytes(m_quantizeCredit256B),
                     false);
        }

        if (isTrimmed)
        {
            // UE 1.1: Skip IP/UDP payload length check on trimmed packet; send Trim NACK immediately
            ++m_stats.rxTrimmedPkts;

            UetHeader nack;
            nack.SetPacketType(UetHeader::NACK);
            nack.SetTc(hdr.GetTc());
            nack.SetCccId(hdr.GetCccId());
            nack.SetPdcId(hdr.GetPdcId());
            nack.SetPsn(0);
            nack.SetAckPsn(hdr.GetPsn());
            nack.SetNackReason((UetHeader::IsLastHopDscp(dscp) || (hasSwMeta && swMeta.IsLastHopTrim()))
                                   ? UetHeader::NACK_LAST_HOP_TRIM
                                   : UetHeader::NACK_TRIM);
            nack.SetFlag(UetHeader::FLAG_M_ECN, ecnCe);
            nack.SetFlag(UetHeader::FLAG_TRIMMED, true);
            nack.SetEntropyPort(hdr.GetEntropyPort());
            nack.SetTxTimestampNs(hdr.GetTxTimestampNs());
            if (csigValid)
            {
                nack.SetCsigDelayNs(csigDelayNs,
                                    hasSwMeta ? swMeta.IsCsigQuantized()
                                              : hdr.HasFlag(UetHeader::FLAG_CSIG_QUANTIZED));
            }
            SendControlPacket(dstIp, srcIp, nack, hdr.GetEntropyPort(), &ecnDiag);
            ++m_stats.nackTxPkts;
            return;
        }

        // Full (untrimmed) DATA packet: record exact delivered payload bytes with duplicate filter
        ++m_stats.rxDataPkts;
        RxPdcKey pdcKey{srcIp.Get(), dstIp.Get(), hdr.GetPdcId()};
        RxPdcState& rxPdc = m_rxPdcs[pdcKey];
        const uint32_t psn = hdr.GetPsn();
        // Packets beyond the receive window remain unacknowledged for real RTO recovery.
        if (psn >= rxPdc.cumAckPsn && psn - rxPdc.cumAckPsn >= 65536u) return;
        const bool isDup = !rxPdc.Accept(psn);
        const uint32_t deliveredPayload = packet->GetSize();
        if (isDup)
        {
            ++m_stats.rxDupDataPkts;
        }
        else
        {
            rxPdc.nominalBytes += deliveredPayload + UetHeader::NOMINAL_OVERHEAD;
            rxPdc.deliveredBytes += deliveredPayload;
            ++rxPdc.deliveredPkts;
            m_stats.rxDeliveredBytes += deliveredPayload;
        }
        auto tc = m_node->GetObject<JakiroTrafficControl>();
        if (tc)
        {
            auto vm = tc->FindVnicByVip(dstIp.Get());
            if (vm) vm->RecordUetDelivery(deliveredPayload, isDup);
        }

        // Send ACK echoing ECN (M_Flag), EntropyPort, CSIG max(Delay), txTimestamp, and read-only diag tag
        UetHeader ack;
        ack.SetPacketType(UetHeader::ACK);
        ack.SetTc(hdr.GetTc());
        ack.SetCccId(hdr.GetCccId());
        ack.SetPdcId(hdr.GetPdcId());
        ack.SetPsn(rxPdc.cumAckPsn);
        ack.SetAckPsn(psn);
        // ACK carries cumulative accepted nominal bytes in 256 B units, §3.6.13.9.
        ack.SetCreditBytes(rxPdc.nominalBytes, true);
        ack.SetFlag(UetHeader::FLAG_M_ECN, ecnCe);
        ack.SetFlag(UetHeader::FLAG_RETX, hdr.HasFlag(UetHeader::FLAG_RETX));
        ack.SetEntropyPort(hdr.GetEntropyPort());
        ack.SetTxTimestampNs(hdr.GetTxTimestampNs());
        if (csigValid)
        {
            ack.SetCsigDelayNs(csigDelayNs,
                               hasSwMeta ? swMeta.IsCsigQuantized()
                                         : hdr.HasFlag(UetHeader::FLAG_CSIG_QUANTIZED));
        }
        SendControlPacket(dstIp, srcIp, ack, hdr.GetEntropyPort(), &ecnDiag);
        ++m_stats.ackTxPkts;
        break;
    }

    case UetHeader::CREDIT_REQ_CP:
    {
        ++m_stats.creditReqRxPkts;
        if (m_ccMode != UET_CC_NSCC)
        {
            auto rx = GetOrCreateReceiver(dstIp, hdr.GetTc(), m_mtuBytes);
            rx->OnRx(srcIp,
                     hdr.GetCccId(),
                     hdr.GetTc(),
                     hdr.GetCreditBytes(m_quantizeCredit256B),
                     true);
        }
        break;
    }

    case UetHeader::CREDIT_CP:
    {
        ++m_stats.creditCpRxPkts;
        auto idIt = m_cccIdToKey.find({dstIp.Get(), srcIp.Get(), hdr.GetCccId()});
        if (idIt == m_cccIdToKey.end())
        {
            return;
        }
        auto cIt = m_senderCccs.find(idIt->second);
        if (cIt == m_senderCccs.end() || !cIt->second)
        {
            return;
        }
        auto ccc = cIt->second;
        if (m_ccMode != UET_CC_NSCC)
        {
            ccc->rccc.OnCreditUpdate(hdr.GetCreditBytes(m_quantizeCredit256B),
                                     GetEffectiveNsccCwnd(*ccc));
        }
        EnqueueCccForTx(ccc);
        break;
    }

    case UetHeader::ACK:
    {
        ++m_stats.ackRxPkts;
        const bool mFlag = hdr.HasFlag(UetHeader::FLAG_M_ECN);
        if (mFlag)
        {
            ++m_stats.ackEcnRxPkts;
        }

        auto idIt = m_cccIdToKey.find({dstIp.Get(), srcIp.Get(), hdr.GetCccId()});
        if (idIt == m_cccIdToKey.end())
        {
            return;
        }
        auto cIt = m_senderCccs.find(idIt->second);
        if (cIt == m_senderCccs.end() || !cIt->second)
        {
            return;
        }
        auto ccc = cIt->second;

        // PCM LB signal processing (uses ONLY wire M_Flag; ecnDiag is ground-truth telemetry only)
        ccc->lb.ProcessEv(hdr.GetEntropyPort(),
                          mFlag ? UetLbEvent::ECN : UetLbEvent::NO_ECN,
                          nowNs,
                          ecnDiag);

        uint32_t newlyAckedBytes = 0;
        uint64_t rttNs = 0;
        bool wasRetx = false;
        auto pdcIt = m_pdcMap.find(hdr.GetPdcId());
        if (pdcIt != m_pdcMap.end() && pdcIt->second)
        {
            const bool queued = pdcIt->second->AwaitingRetx(hdr.GetAckPsn());
            const bool sameAttempt = pdcIt->second->MatchesAttempt(hdr.GetAckPsn(), hdr.GetTxTimestampNs());
            bool newlyAcked =
                pdcIt->second->HandleAck(hdr.GetAckPsn(), nowNs, newlyAckedBytes, rttNs, wasRetx);
            if (newlyAcked)
            {
                if (rttNs == 0 && nowNs >= hdr.GetTxTimestampNs())
                {
                    rttNs = nowNs - hdr.GetTxTimestampNs();
                }
                if (m_ccMode != UET_CC_RCCC)
                {
                    const auto accepted = pdcIt->second->ObserveReceived(hdr.GetCreditBytes(true));
                    // Exact PSN lifecycle controls inflight; rounded cumulative bytes
                    // drive growth only. Do not charge a timed-out attempt twice.
                    if (!queued) ccc->nscc.Retire(newlyAckedBytes + UetHeader::NOMINAL_OVERHEAD);
                    ccc->nscc.OnAck(accepted,
                                    mFlag,
                                    rttNs,
                                    hdr.HasFlag(UetHeader::FLAG_CSIG_VALID),
                                    hdr.GetCsigDelayNs(),
                                    !sameAttempt || wasRetx != hdr.HasFlag(UetHeader::FLAG_RETX),
                                    nowNs, false);
                }
                if (m_ccMode != UET_CC_NSCC)
                {
                    if (queued)
                        ccc->rccc.CancelPendingRetx(newlyAckedBytes + UetHeader::NOMINAL_OVERHEAD);
                    else
                        ccc->rccc.OnAck(true, GetEffectiveNsccCwnd(*ccc));
                }
            }
        }
        EnqueueCccForTx(ccc);
        break;
    }

    case UetHeader::NACK:
    {
        ++m_stats.nackRxPkts;
        const auto reason = hdr.GetNackReason();
        const bool mFlag = hdr.HasFlag(UetHeader::FLAG_M_ECN);
        if (reason == UetHeader::NACK_TRIM)
        {
            ++m_stats.trimNackRxPkts;
        }
        else if (reason == UetHeader::NACK_LAST_HOP_TRIM)
        {
            ++m_stats.lastHopTrimNackRxPkts;
        }

        auto idIt = m_cccIdToKey.find({dstIp.Get(), srcIp.Get(), hdr.GetCccId()});
        if (idIt == m_cccIdToKey.end())
        {
            return;
        }
        auto cIt = m_senderCccs.find(idIt->second);
        if (cIt == m_senderCccs.end() || !cIt->second)
        {
            return;
        }
        auto ccc = cIt->second;

        auto attempt = m_pdcMap.find(hdr.GetPdcId());
        if (attempt == m_pdcMap.end() ||
            !attempt->second->MatchesAttempt(hdr.GetAckPsn(), hdr.GetTxTimestampNs())) return;
        // UE 1.1 §3.6.12.3 OnNACK LB dispatch:
        if (reason == UetHeader::NACK_TRIM)
        {
            ccc->lb.ProcessEv(hdr.GetEntropyPort(), UetLbEvent::TRIM_NACK, nowNs, ecnDiag);
        }
        else if (mFlag)
        {
            ccc->lb.ProcessEv(hdr.GetEntropyPort(), UetLbEvent::ECN, nowNs, ecnDiag);
        }
        else
        {
            // Last-hop trim or other local cause -> no load balance switch
            ccc->lb.ProcessEv(hdr.GetEntropyPort(), UetLbEvent::NO_ECN, nowNs, ecnDiag);
        }

        uint32_t retxBytes = 0;
        auto pdcIt = m_pdcMap.find(hdr.GetPdcId());
        if (pdcIt != m_pdcMap.end() && pdcIt->second)
        {
            if (pdcIt->second->HandleNack(hdr.GetAckPsn(), retxBytes))
            {
                retxBytes += UetHeader::NOMINAL_OVERHEAD;
                const bool isTrim =
                    (reason == UetHeader::NACK_TRIM || reason == UetHeader::NACK_LAST_HOP_TRIM);
                if (m_ccMode != UET_CC_RCCC)
                {
                    ccc->nscc.OnNack(retxBytes, isTrim, m_ccMode == UET_CC_NSCC_RCCC,
                                      nowNs, reason == UetHeader::NACK_LAST_HOP_TRIM);
                }
                if (m_ccMode != UET_CC_NSCC)
                {
                    ccc->rccc.OnNack(true, retxBytes, GetEffectiveNsccCwnd(*ccc));
                }
            }
        }
        EnqueueCccForTx(ccc);
        break;
    }

    default:
        break;
    }
}

UetNodeStats
UetL4Protocol::CollectNodeStats() const
{
    UetNodeStats out = m_stats;
    out.activeCccCount = m_senderCccs.size();
    out.lbEntropySwitchCount = 0;
    out.validLbSwitchCount = 0;
    out.invalidLbSwitchCount = 0;
    out.invalidLbDhtbSwitchCount = 0;
    out.invalidLbLastHopSwitchCount = 0;
    out.firstLbSwitchNs = 0;
    out.lastLbSwitchNs = 0;

    for (const auto& kv : m_senderCccs)
    {
        if (!kv.second)
        {
            continue;
        }
        const UetLbStats& ls = kv.second->lb.GetStats();
        out.lbEntropySwitchCount += ls.lbEntropySwitchCount;
        out.lbNaturalChanges += ls.naturalChanges;
        out.lbPenaltyCount += ls.penalties;
        out.pendingRetxBytes += kv.second->rccc.GetRtxBacklogBytes();
        out.inflightPkts += kv.second->rccc.GetInflightPkts();
        out.creditTimeoutCount += kv.second->rccc.GetSourceCreditTimerFireCount();
        out.validLbSwitchCount += ls.validLbSwitchCount;
        out.invalidLbSwitchCount += ls.invalidLbSwitchCount;
        out.invalidLbDhtbSwitchCount += ls.invalidLbDhtbSwitchCount;
        out.invalidLbLastHopSwitchCount += ls.invalidLbLastHopSwitchCount;
        if (ls.firstEventNs > 0 &&
            (out.firstLbSwitchNs == 0 || ls.firstEventNs < out.firstLbSwitchNs))
        {
            out.firstLbSwitchNs = ls.firstEventNs;
        }
        if (ls.lastEventNs > out.lastLbSwitchNs)
        {
            out.lastLbSwitchNs = ls.lastEventNs;
        }
    }
    return out;
}

} // namespace ns3
