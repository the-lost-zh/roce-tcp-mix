/*
 * Ultra Ethernet Transport (UE 1.1) Per-Flow PDC Socket
 * Stage 1 CoRCCC Prototype
 */

#include "uet-socket.h"
#include "ns3/uet-header.h"

#include "uet-l4-protocol.h"

#include "ns3/log.h"
#include "ns3/simulator.h"

#include <algorithm>

namespace ns3
{

NS_LOG_COMPONENT_DEFINE("UetSocket");
NS_OBJECT_ENSURE_REGISTERED(UetSocket);

namespace
{
constexpr uint8_t PSN_UNSENT = 0;
constexpr uint8_t PSN_INFLIGHT = 1;
constexpr uint8_t PSN_QUEUED_RETX = 2;
constexpr uint8_t PSN_ACKED = 3;
} // namespace

TypeId
UetSocket::GetTypeId()
{
    static TypeId tid = TypeId("ns3::UetSocket")
                            .SetParent<UdpBasedSocket>()
                            .SetGroupName("Dcb")
                            .AddConstructor<UetSocket>();
    return tid;
}

UetSocket::UetSocket()
    : UdpBasedSocket()
{
    m_compatStats = std::make_shared<RoCEv2Socket::Stats>();
}

UetSocket::~UetSocket() = default;

void
UetSocket::DoDispose()
{
    m_inflight.clear();
    m_retxQueue.clear();
    m_psnState.clear();
    m_shortPsnBytes.clear();
    UdpBasedSocket::DoDispose();
}

Ipv4Address
UetSocket::GetEffectiveSrcIp() const
{
    return m_localAddress;
}

uint32_t
UetSocket::GetPayloadBytesForPsn(uint32_t psn) const
{
    if (psn >= m_totalPkts)
    {
        return 0;
    }
    if (psn + 1 == m_totalPkts && m_tailBytes)
    {
        return m_tailBytes;
    }
    if (!m_shortPsnBytes.empty())
    {
        const auto it = m_shortPsnBytes.find(psn);
        if (it != m_shortPsnBytes.end())
        {
            return it->second;
        }
    }
    return m_mss;
}

void
UetSocket::DoSendTo(Ptr<Packet> payload, Ipv4Address daddr, Ptr<Ipv4Route> route)
{
    NS_LOG_FUNCTION(this << payload << daddr);
    uint64_t addBytes = payload->GetSize();
    if (addBytes == 0)
    {
        return;
    }
    if (m_totalBytes == 0)
    {
        m_startTime = Simulator::Now();
    }
    m_dstAddr = daddr;
    m_cachedRoute = route;
    m_tc = static_cast<uint8_t>((GetIpTos() >> 2) & 0x07u);

    // Only the unsent tail can absorb a later write. Once a PSN has been
    // emitted, a retransmission and a late ACK must keep its original size.
    const uint32_t oldTotalPkts = m_totalPkts;
    uint64_t prefixPkts = oldTotalPkts;
    uint64_t appendBytes = addBytes;
    if (m_tailBytes)
    {
        if (m_nextUnsentPsn < oldTotalPkts)
        {
            --prefixPkts;
            appendBytes += m_tailBytes;
        }
        else if (m_psnState[oldTotalPkts - 1] != PSN_ACKED)
        {
            m_shortPsnBytes.emplace(oldTotalPkts - 1, m_tailBytes);
        }
    }
    const uint64_t totalPkts = prefixPkts + (appendBytes + m_mss - 1) / m_mss;
    NS_ABORT_MSG_IF(totalPkts > UINT32_MAX, "UET PDC exceeded the PSN space");
    m_totalBytes += addBytes;
    m_totalPkts = static_cast<uint32_t>(totalPkts);
    m_tailBytes = static_cast<uint32_t>(appendBytes % m_mss);
    m_psnState.resize(m_totalPkts, PSN_UNSENT);
    m_completed = false;
    m_finishTime = Time(0);

    Ptr<UetL4Protocol> uetL4 = DynamicCast<UetL4Protocol>(m_innerProto);
    NS_ABORT_MSG_IF(uetL4 == nullptr, "UetSocket requires UetL4Protocol");
    uetL4->OnSocketNewData(this, addBytes, m_totalPkts - oldTotalPkts);
}

void
UetSocket::ForwardUp(Ptr<Packet> packet,
                     Ipv4Header header,
                     uint32_t port,
                     Ptr<Ipv4Interface> incomingInterface)
{
    // UET packets are dispatched directly in UetL4Protocol::HandleUdpReceive
    UdpBasedSocket::ForwardUp(packet, header, port, incomingInterface);
}

bool
UetSocket::AwaitingRetx(uint32_t psn) const
{
    return psn < m_psnState.size() && m_psnState[psn] == PSN_QUEUED_RETX;
}

bool
UetSocket::MatchesAttempt(uint32_t psn, uint64_t timestampNs) const
{
    auto i = m_inflight.find(psn);
    return i != m_inflight.end() && i->second.sendTimeNs == timestampNs;
}

uint32_t
UetSocket::ObserveReceived(uint64_t wireBytes)
{
    uint64_t prev = m_receivedNominalBytes;
    m_receivedNominalBytes = UetHeader::ExpandCounter(prev, wireBytes);
    return static_cast<uint32_t>(m_receivedNominalBytes - prev);
}

bool
UetSocket::HasPacketToSend() const
{
    return !m_retxQueue.empty() || m_nextUnsentPsn < m_totalPkts;
}

uint32_t
UetSocket::PeekNextSendBytes() const
{
    if (!m_retxQueue.empty())
    {
        return GetPayloadBytesForPsn(m_retxQueue.front());
    }
    if (m_nextUnsentPsn < m_totalPkts)
    {
        return GetPayloadBytesForPsn(m_nextUnsentPsn);
    }
    return 0;
}

bool
UetSocket::PopNextPacketToSend(uint32_t& outPsn,
                               uint32_t& outPayloadBytes,
                               bool& outIsRetx,
                               bool& outIsFin)
{
    // Prioritize selective retransmissions ahead of new data
    while (!m_retxQueue.empty())
    {
        uint32_t psn = m_retxQueue.front();
        m_retxQueue.pop_front();
        if (psn < m_psnState.size() && m_psnState[psn] == PSN_QUEUED_RETX)
        {
            outPsn = psn;
            outPayloadBytes = GetPayloadBytesForPsn(psn);
            outIsRetx = true;
            outIsFin = (psn + 1 == m_totalPkts);
            return true;
        }
    }

    if (m_nextUnsentPsn < m_totalPkts)
    {
        uint32_t psn = m_nextUnsentPsn++;
        outPsn = psn;
        outPayloadBytes = GetPayloadBytesForPsn(psn);
        outIsRetx = false;
        outIsFin = (psn + 1 == m_totalPkts);
        return true;
    }

    return false;
}

void
UetSocket::RecordPacketTransmitted(uint32_t psn,
                                   uint32_t payloadBytes,
                                   uint16_t entropyPort,
                                   bool isRetx,
                                   uint64_t nowNs)
{
    if (psn >= m_psnState.size())
    {
        return;
    }
    m_psnState[psn] = PSN_INFLIGHT;
    m_inflight[psn] = InflightEntry{nowNs, payloadBytes, entropyPort, isRetx};
    ++m_sentPkts;
    m_sentBytes += payloadBytes;
    if (isRetx)
    {
        ++m_retxPkts;
        m_retxBytes += payloadBytes;
    }
}

bool
UetSocket::HandleAck(uint32_t ackPsn,
                     uint64_t nowNs,
                     uint32_t& outAckedBytes,
                     uint64_t& outRttNs,
                     bool& outWasRetx)
{
    outAckedBytes = 0;
    outRttNs = 0;
    outWasRetx = false;

    if (ackPsn >= m_psnState.size() || m_psnState[ackPsn] == PSN_ACKED || m_psnState[ackPsn] == PSN_UNSENT)
    {
        return false;
    }

    auto it = m_inflight.find(ackPsn);
    if (it != m_inflight.end())
    {
        outAckedBytes = it->second.payloadBytes;
        outRttNs = (nowNs >= it->second.sendTimeNs) ? (nowNs - it->second.sendTimeNs) : 0ULL;
        outWasRetx = it->second.isRetx;
        m_inflight.erase(it);
    }
    else
    {
        outAckedBytes = GetPayloadBytesForPsn(ackPsn);
    }

    m_psnState[ackPsn] = PSN_ACKED;
    if (!m_shortPsnBytes.empty())
    {
        m_shortPsnBytes.erase(ackPsn);
    }
    while (!m_retxQueue.empty() && !AwaitingRetx(m_retxQueue.front()))
    {
        m_retxQueue.pop_front();
    }
    ++m_ackedPkts;
    m_ackedBytes += outAckedBytes;
    CompleteFlowIfDone();
    return true;
}

bool
UetSocket::HandleNack(uint32_t nackPsn, uint32_t& outRetxBytes)
{
    outRetxBytes = 0;
    if (nackPsn >= m_psnState.size())
    {
        return false;
    }
    if (m_psnState[nackPsn] != PSN_INFLIGHT)
    {
        return false;
    }

    auto it = m_inflight.find(nackPsn);
    if (it != m_inflight.end())
    {
        outRetxBytes = it->second.payloadBytes;
        m_inflight.erase(it);
    }
    else
    {
        outRetxBytes = GetPayloadBytesForPsn(nackPsn);
    }

    m_psnState[nackPsn] = PSN_QUEUED_RETX;
    m_retxQueue.push_back(nackPsn);
    return true;
}

void
UetSocket::CheckInferredLoss(uint64_t nowNs,
                             uint64_t rtoNs,
                             std::vector<LostPktInfo>& outLostPackets)
{
    for (auto it = m_inflight.begin(); it != m_inflight.end();)
    {
        if (nowNs >= it->second.sendTimeNs + rtoNs)
        {
            uint32_t psn = it->first;
            outLostPackets.push_back(
                LostPktInfo{psn, it->second.payloadBytes, it->second.entropyPort});
            m_psnState[psn] = PSN_QUEUED_RETX;
            m_retxQueue.push_back(psn);
            ++m_rtoLossCount;
            it = m_inflight.erase(it);
        }
        else
        {
            ++it;
        }
    }
}

void
UetSocket::CompleteFlowIfDone()
{
    if (!m_completed && m_totalBytes > 0 && m_ackedBytes >= m_totalBytes)
    {
        m_completed = true;
        m_finishTime = Simulator::Now();
        NotifyFlowCompletes();
    }
}

std::shared_ptr<RoCEv2Socket::Stats>
UetSocket::GetRoceCompatStats()
{
    m_compatStats->nTotalSizePkts = m_totalPkts;
    m_compatStats->nTotalSizeBytes = m_totalBytes;
    m_compatStats->nTotalSentPkts = static_cast<uint32_t>(m_sentPkts);
    m_compatStats->nTotalSentBytes = m_sentBytes;
    m_compatStats->nTotalDeliverPkts = static_cast<uint32_t>(m_ackedPkts);
    m_compatStats->nTotalDeliverBytes = m_ackedBytes;
    m_compatStats->nRetxCount = static_cast<uint32_t>(m_retxPkts);
    m_compatStats->retransmittedPackets = static_cast<uint32_t>(m_retxPkts);
    m_compatStats->retransmittedBytes = m_retxBytes;
    m_compatStats->tStart = m_startTime;
    m_compatStats->tFinish = m_finishTime;
    m_compatStats->tFct =
        (m_completed && m_finishTime > m_startTime) ? (m_finishTime - m_startTime) : Time(0);
    Time observedUntil = (m_completed && m_finishTime > m_startTime) ? m_finishTime : Simulator::Now();
    m_compatStats->overallFlowRate =
        (observedUntil > m_startTime)
            ? DataRate(static_cast<double>(m_ackedBytes) * 8.0 /
                       (observedUntil - m_startTime).GetSeconds())
            : DataRate(0);
    return m_compatStats;
}

} // namespace ns3
