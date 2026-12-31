/*
 * Ultra Ethernet Transport (UE 1.1 §3.6.14) RCCC Sender & Receiver Core Engines
 * Stage 1 CoRCCC Prototype
 */

#include "uet-rccc.h"
#include "ns3/uet-header.h"

#include "ns3/simulator.h"

#include <algorithm>
#include <cmath>

namespace ns3
{

// ============================ UetRcccSender ============================

UetRcccSender::UetRcccSender(const UetRcccSenderConfig& cfg)
{
    Configure(cfg);
}

UetRcccSender::~UetRcccSender()
{
    CancelTimers();
}

void
UetRcccSender::Configure(const UetRcccSenderConfig& cfg)
{
    CancelTimers();
    m_cfg = cfg;
    if (m_cfg.mtuBytes == 0)
    {
        m_cfg.mtuBytes = 4096u;
    }
    if (m_cfg.bdpBytes < m_cfg.mtuBytes)
    {
        m_cfg.bdpBytes = m_cfg.mtuBytes * 4ULL;
    }
    if (m_cfg.maxWndBytes < m_cfg.bdpBytes)
    {
        m_cfg.maxWndBytes = (m_cfg.bdpBytes * 3ULL) / 2ULL;
    }
    uint64_t initSpec =
        (m_cfg.initialSpecCreditBytes > 0) ? m_cfg.initialSpecCreditBytes : m_cfg.maxWndBytes;
    m_creditBytes = static_cast<int64_t>(initSpec);
    m_speculating = true;
    m_cumulativeCreditBytes = 0;
    m_creditTargetBytes = 0;
    m_creditTargetSent = false;
    m_backlogBytes = 0;
    m_rtxBacklogBytes = 0;
    m_inflightPkts = 0;
    m_lastNsccCwndBytes = m_cfg.maxWndBytes;
    m_creditReqSentCount = 0;
    m_creditCpRecvCount = 0;
    m_sourceCreditTimerFires = 0;
}

void
UetRcccSender::CancelTimers()
{
    if (m_sourceCreditTimer.IsRunning())
    {
        Simulator::Cancel(m_sourceCreditTimer);
    }
}

uint64_t
UetRcccSender::RoundToWireQuant(uint64_t bytes) const
{
    if (!m_cfg.quantize256B)
    {
        return bytes;
    }
    return ((bytes + 255ULL) >> 8) << 8;
}

uint64_t
UetRcccSender::ComputeCreditTarget(uint64_t nsccCwndBytes) const
{
    uint64_t totalDemand = m_backlogBytes + m_rtxBacklogBytes;
    if (totalDemand == 0)
    {
        return m_creditTargetBytes;
    }

    // UE 1.1 §3.6.14.4:
    // delta = min(backlog + rtx_backlog, max_wnd, cwnd + mtu) - credit
    uint64_t cwndPlusMtu =
        (nsccCwndBytes > UINT64_MAX - m_cfg.mtuBytes) ? UINT64_MAX : (nsccCwndBytes + m_cfg.mtuBytes);
    uint64_t wndLimit = std::min(m_cfg.maxWndBytes, cwndPlusMtu);
    uint64_t desired = std::min(totalDemand, wndLimit);

    int64_t effectiveCredit = m_creditBytes;
    int64_t delta = static_cast<int64_t>(desired) - effectiveCredit;
    if ((m_speculating || delta > 0) && delta < static_cast<int64_t>(m_cfg.mtuBytes))
    {
        delta = static_cast<int64_t>(m_cfg.mtuBytes);
    }
    if (delta <= 0)
    {
        return m_creditTargetBytes;
    }

    uint64_t candidate = m_cumulativeCreditBytes + RoundToWireQuant(static_cast<uint64_t>(delta));
    // Monotonically non-decreasing per UE 1.1
    return std::max(m_creditTargetBytes, candidate);
}

void
UetRcccSender::StopSpeculating(bool pdcPresent)
{
    if (m_speculating)
    {
        m_speculating = false;
        if (m_creditBytes > 0)
        {
            m_creditBytes = 0;
        }
        if (!pdcPresent)
        {
            m_creditBytes = static_cast<int64_t>(m_cfg.mtuBytes);
        }
    }
}

void
UetRcccSender::OnNewData(uint64_t addedBytes, uint64_t nsccCwndBytes)
{
    m_backlogBytes += addedBytes;
    m_lastNsccCwndBytes = nsccCwndBytes;
    uint64_t newTarget = ComputeCreditTarget(nsccCwndBytes);
    if (newTarget > m_creditTargetBytes)
    {
        m_creditTargetBytes = newTarget;
        m_creditTargetSent = false;
    }
    UpdateSourceCreditTimer();
}

bool
UetRcccSender::CanSend(uint64_t nsccCwndBytes, uint32_t nextBytes)
{
    m_nextBytes = nextBytes;
    m_lastNsccCwndBytes = nsccCwndBytes;
    if (m_backlogBytes + m_rtxBacklogBytes == 0)
    {
        return false;
    }

    // Recompute target so outgoing packet always carries latest demand
    uint64_t latestTarget = ComputeCreditTarget(nsccCwndBytes);
    if (latestTarget > m_creditTargetBytes)
    {
        m_creditTargetBytes = latestTarget;
        m_creditTargetSent = false;
    }

    if (m_creditBytes >= m_nextBytes)
    {
        return true;
    }

    // Insufficient credit and receiver does not yet know our latest credit_target
    if (!m_creditTargetSent)
    {
        if (m_sendCreditReqCb)
        {
            m_sendCreditReqCb(m_creditTargetBytes);
            ++m_creditReqSentCount;
        }
        m_creditTargetSent = true;
    }
    UpdateSourceCreditTimer();
    return false;
}

void
UetRcccSender::OnSend(uint32_t nominalPktBytes, bool isRetx, uint64_t nsccCwndBytes)
{
    m_lastNsccCwndBytes = nsccCwndBytes;
    if (isRetx)
    {
        m_rtxBacklogBytes = (m_rtxBacklogBytes > nominalPktBytes)
                                ? (m_rtxBacklogBytes - nominalPktBytes)
                                : 0ULL;
    }
    else
    {
        m_backlogBytes =
            (m_backlogBytes > nominalPktBytes) ? (m_backlogBytes - nominalPktBytes) : 0ULL;
    }

    m_creditBytes -= static_cast<int64_t>(nominalPktBytes);

    // Recompute target AFTER updating backlog and credit so piggybacked credit_target
    // smoothly replenishes the pipeline for long flows without over-requesting on 1-pkt flows
    uint64_t newTarget = ComputeCreditTarget(nsccCwndBytes);
    if (newTarget > m_creditTargetBytes)
    {
        m_creditTargetBytes = newTarget;
    }

    m_creditTargetSent = true;
    ++m_inflightPkts;
    UpdateSourceCreditTimer();
}

void
UetRcccSender::OnAck(bool pdcPresent, uint64_t nsccCwndBytes)
{
    m_lastNsccCwndBytes = nsccCwndBytes;
    StopSpeculating(pdcPresent);
    if (m_inflightPkts > 0)
    {
        --m_inflightPkts;
    }
    uint64_t newTarget = ComputeCreditTarget(nsccCwndBytes);
    if (newTarget > m_creditTargetBytes)
    {
        m_creditTargetBytes = newTarget;
        m_creditTargetSent = false;
    }
    UpdateSourceCreditTimer();
}

void
UetRcccSender::OnNack(bool pdcPresent, uint32_t retxBytes, uint64_t nsccCwndBytes)
{
    m_lastNsccCwndBytes = nsccCwndBytes;
    StopSpeculating(pdcPresent);
    if (m_inflightPkts > 0)
    {
        --m_inflightPkts;
    }
    m_rtxBacklogBytes += retxBytes;
    uint64_t newTarget = ComputeCreditTarget(nsccCwndBytes);
    if (newTarget > m_creditTargetBytes)
    {
        m_creditTargetBytes = newTarget;
    }
    m_creditTargetSent = false;
    UpdateSourceCreditTimer();
}

void
UetRcccSender::OnInferredLoss(bool pdcPresent, uint32_t retxBytes, uint64_t nsccCwndBytes)
{
    m_lastNsccCwndBytes = nsccCwndBytes;
    StopSpeculating(pdcPresent);
    if (m_inflightPkts > 0)
    {
        --m_inflightPkts;
    }
    m_rtxBacklogBytes += retxBytes;
    uint64_t newTarget = ComputeCreditTarget(nsccCwndBytes);
    if (newTarget > m_creditTargetBytes)
    {
        m_creditTargetBytes = newTarget;
    }
    m_creditTargetSent = false;
    UpdateSourceCreditTimer();
}

void
UetRcccSender::CancelPendingRetx(uint32_t bytes)
{
    NS_ABORT_MSG_IF(bytes > m_rtxBacklogBytes, "RCCC retransmission accounting underflow");
    m_rtxBacklogBytes -= bytes;
    UpdateSourceCreditTimer();
}

void
UetRcccSender::OnCreditUpdate(uint64_t cumulativeCreditBytes, uint64_t nsccCwndBytes)
{
    m_lastNsccCwndBytes = nsccCwndBytes;
    ++m_creditCpRecvCount;
    cumulativeCreditBytes = UetHeader::ExpandCounter(m_cumulativeCreditBytes, cumulativeCreditBytes);
    StopSpeculating(true);
    if (cumulativeCreditBytes > m_cumulativeCreditBytes)
    {
        uint64_t newlyGranted = cumulativeCreditBytes - m_cumulativeCreditBytes;
        m_creditBytes += static_cast<int64_t>(newlyGranted);
        m_cumulativeCreditBytes = cumulativeCreditBytes;
    }
    uint64_t newTarget = ComputeCreditTarget(nsccCwndBytes);
    if (newTarget > m_creditTargetBytes)
    {
        m_creditTargetBytes = newTarget;
        m_creditTargetSent = false;
    }
    UpdateSourceCreditTimer();
}

bool
UetRcccSender::IsReadyState() const
{
    // READY: we have unsent/retransmit work, insufficient credit, and are waiting for Credit CP
    return (m_backlogBytes + m_rtxBacklogBytes > 0) && (m_creditBytes < m_nextBytes);
}

void
UetRcccSender::UpdateSourceCreditTimer()
{
    if (IsReadyState())
    {
        if (!m_sourceCreditTimer.IsRunning())
        {
            uint64_t timeoutNs = std::max<uint64_t>(10000ULL, m_cfg.sourceCreditTimeoutNs);
            m_sourceCreditTimer = Simulator::Schedule(NanoSeconds(timeoutNs),
                                                      &UetRcccSender::OnSourceCreditTimer,
                                                      this);
        }
    }
    else
    {
        if (m_sourceCreditTimer.IsRunning())
        {
            Simulator::Cancel(m_sourceCreditTimer);
        }
    }
}

void
UetRcccSender::OnSourceCreditTimer()
{
    if (!IsReadyState())
    {
        return;
    }
    ++m_sourceCreditTimerFires;
    StopSpeculating(true);
    uint64_t newTarget = ComputeCreditTarget(m_lastNsccCwndBytes);
    if (newTarget > m_creditTargetBytes)
    {
        m_creditTargetBytes = newTarget;
    }
    if (m_sendCreditReqCb)
    {
        m_sendCreditReqCb(m_creditTargetBytes);
        ++m_creditReqSentCount;
    }
    m_creditTargetSent = true;
    // Re-arm until credit arrives or demand empties
    uint64_t timeoutNs = std::max<uint64_t>(10000ULL, m_cfg.sourceCreditTimeoutNs);
    m_sourceCreditTimer =
        Simulator::Schedule(NanoSeconds(timeoutNs), &UetRcccSender::OnSourceCreditTimer, this);
}

// ============================ UetRcccReceiver ============================

UetRcccReceiver::UetRcccReceiver(const UetRcccReceiverConfig& cfg)
{
    Configure(cfg);
}

UetRcccReceiver::~UetRcccReceiver()
{
    CancelTimers();
}

void
UetRcccReceiver::Configure(const UetRcccReceiverConfig& cfg)
{
    CancelTimers();
    m_cfg = cfg;
    if (m_cfg.mtuBytes == 0)
    {
        m_cfg.mtuBytes = 4096u;
    }
    if (m_cfg.kBatchMtu == 0)
    {
        m_cfg.kBatchMtu = 4u;
    }
    CancelTimers();
    m_nextGrantPs = 0;
    m_serviceRemainder = 0;
    SetCreditRate(m_cfg.creditRate);
    m_sources.clear();
    m_activeSenders.clear();
    m_idleSenders.clear();
    m_creditCpSentCount = 0;
    m_totalCreditGrantedBytes = 0;
}

void
UetRcccReceiver::SetCreditRate(double rate)
{
    // UE 1.1 §3.6.14.7: strictly in (0, 1]
    if (rate < 0.001)
    {
        rate = 0.001;
    }
    if (rate > 1.0)
    {
        rate = 1.0;
    }
    m_creditRate = rate;
    const uint64_t newRate = std::max<uint64_t>(1, std::llround(m_cfg.linkSpeedBps * rate));
    const uint64_t nowPs = Simulator::Now().GetPicoSeconds();
    // A fractional picosecond only belongs to an outstanding grant. Once
    // the whole interval is over it must not be amplified by a lower rate.
    if (m_nextGrantPs <= nowPs)
    {
        m_serviceRemainder = 0;
    }
    if (newRate == m_rateBps)
    {
        return;
    }
    const bool armed = m_creditTimer.IsRunning();
    const uint64_t remainingPs = m_nextGrantPs > nowPs ? m_nextGrantPs - nowPs : 0;
    const unsigned __int128 debt =
        static_cast<unsigned __int128>(remainingPs) * m_rateBps + m_serviceRemainder;
    m_rateBps = newRate;
    m_nextGrantPs = nowPs + static_cast<uint64_t>(debt / newRate);
    m_serviceRemainder = debt % newRate;
    if (armed)
    {
        CancelTimers();
        ArmTimerIfNeeded();
    }
}

void
UetRcccReceiver::CancelTimers()
{
    if (m_creditTimer.IsRunning())
    {
        Simulator::Cancel(m_creditTimer);
    }
}

void
UetRcccReceiver::OnRx(Ipv4Address srcIp,
                      uint32_t cccId,
                      uint8_t tc,
                      uint64_t pktCreditTargetBytes,
                      bool isCreditRequest)
{
    SourceKey key{srcIp.Get(), cccId};
    auto it = m_sources.find(key);
    if (it == m_sources.end())
    {
        PerSourceState st;
        st.srcIp = srcIp;
        st.cccId = cccId;
        st.tc = tc;
        it = m_sources.emplace(key, st).first;
    }
    PerSourceState& sender = it->second;

    pktCreditTargetBytes = UetHeader::ExpandCounter(sender.creditTargetBytes, pktCreditTargetBytes);
    if (pktCreditTargetBytes > sender.creditTargetBytes)
    {
        sender.creditTargetBytes = pktCreditTargetBytes;
        if (!sender.inActive && sender.cumulativeCreditBytes < sender.creditTargetBytes)
        {
            if (sender.inIdle)
            {
                m_idleSenders.erase(sender.idlePosition);
                sender.inIdle = false;
            }
            m_activeSenders.push_back(key);
            sender.inActive = true;
            ArmTimerIfNeeded();
        }
    }
    else if (isCreditRequest)
    {
        if (sender.cumulativeCreditBytes < sender.creditTargetBytes)
        {
            if (!sender.inActive)
            {
                if (sender.inIdle)
                {
                    m_idleSenders.erase(sender.idlePosition);
                    sender.inIdle = false;
                }
                m_activeSenders.push_back(key);
                sender.inActive = true;
                ArmTimerIfNeeded();
            }
        }
        else
        {
            // UE 1.1 §3.6.14.6: Lost Credit CP recovery — resend current cumulative_credit immediately
            if (m_sendCreditCpCb)
            {
                m_sendCreditCpCb(sender.srcIp,
                                 sender.cccId,
                                 sender.tc,
                                 sender.cumulativeCreditBytes);
                ++m_creditCpSentCount;
            }
        }
    }
}

void
UetRcccReceiver::ArmTimerIfNeeded()
{
    if (m_creditTimer.IsRunning())
    {
        return;
    }
    if (m_activeSenders.empty() && (!m_cfg.enableIdlePreCredit || m_idleSenders.empty()))
    {
        return;
    }
    const uint64_t nowPs = Simulator::Now().GetPicoSeconds();
    if (m_nextGrantPs < nowPs)
    {
        m_serviceRemainder = 0;
    }
    const uint64_t delayPs = m_nextGrantPs > nowPs ? m_nextGrantPs - nowPs : 1;
    m_creditTimer = Simulator::Schedule(PicoSeconds(delayPs), &UetRcccReceiver::OnCreditTimer, this);
}

void
UetRcccReceiver::OnCreditTimer()
{
    const uint64_t batchBytes = std::max<uint64_t>(
        static_cast<uint64_t>(m_cfg.kBatchMtu) * static_cast<uint64_t>(m_cfg.mtuBytes),
        static_cast<uint64_t>(m_cfg.minGrantBytes));
    uint64_t grantedBytes = 0;

    if (!m_activeSenders.empty())
    {
        SourceKey key = m_activeSenders.front();
        m_activeSenders.pop_front();
        PerSourceState& sender = m_sources[key];
        sender.inActive = false;

        if (sender.creditTargetBytes > sender.cumulativeCreditBytes)
        {
            uint64_t remain = sender.creditTargetBytes - sender.cumulativeCreditBytes;
            uint64_t grant = std::min(batchBytes, remain);
            if (m_cfg.quantize256B)
            {
                grant = ((grant + 255ULL) >> 8) << 8;
            }
            sender.cumulativeCreditBytes += grant;
            grantedBytes = grant;
            m_totalCreditGrantedBytes += grant;

            if (m_sendCreditCpCb)
            {
                m_sendCreditCpCb(sender.srcIp,
                                 sender.cccId,
                                 sender.tc,
                                 sender.cumulativeCreditBytes);
                ++m_creditCpSentCount;
            }
        }

        if (sender.cumulativeCreditBytes < sender.creditTargetBytes)
        {
            m_activeSenders.push_back(key);
            sender.inActive = true;
        }
        else if (m_cfg.enableIdlePreCredit)
        {
            sender.idlePosition = m_idleSenders.insert(m_idleSenders.end(), key);
            sender.inIdle = true;
        }
    }
    else if (m_cfg.enableIdlePreCredit && !m_idleSenders.empty())
    {
        SourceKey key = m_idleSenders.front();
        m_idleSenders.pop_front();
        PerSourceState& sender = m_sources[key];
        sender.inIdle = false;

        if (sender.cumulativeCreditBytes < sender.creditTargetBytes + m_cfg.maxWndBytes)
        {
            uint64_t grant = std::min(batchBytes, sender.creditTargetBytes + m_cfg.maxWndBytes -
                                                      sender.cumulativeCreditBytes);
            if (m_cfg.quantize256B)
            {
                grant &= ~uint64_t(255);
                if (!grant)
                {
                    ArmTimerIfNeeded();
                    return;
                }
            }
            sender.cumulativeCreditBytes += grant;
            grantedBytes = grant;
            m_totalCreditGrantedBytes += grant;
            if (m_sendCreditCpCb)
            {
                m_sendCreditCpCb(sender.srcIp,
                                 sender.cccId,
                                 sender.tc,
                                 sender.cumulativeCreditBytes);
                ++m_creditCpSentCount;
            }
            if (sender.cumulativeCreditBytes < sender.creditTargetBytes + m_cfg.maxWndBytes)
            {
                sender.idlePosition = m_idleSenders.insert(m_idleSenders.end(), key);
                sender.inIdle = true;
            }
        }
    }

    // Charge the service interval even when the last sender goes idle.
    // Carry fractional ps instead of rounding each small-MTU grant to whole ns.
    // UE 1.1 §3.6.14.6: credit_timer ticks once every k * MTU / (linkspeed * credit_rate).
    if (grantedBytes)
    {
        uint64_t chargeBytes = m_cfg.fixedBatchCadence ? batchBytes : grantedBytes;
        if (m_cfg.fixedBatchCadence && m_cfg.quantize256B)
        {
            chargeBytes = ((chargeBytes + 255ULL) >> 8) << 8;
        }
        unsigned __int128 cost = static_cast<unsigned __int128>(chargeBytes) *
                                 8000000000000ULL + m_serviceRemainder;
        uint64_t servicePs = cost / m_rateBps;
        m_serviceRemainder = cost % m_rateBps;
        m_nextGrantPs = Simulator::Now().GetPicoSeconds() + std::max<uint64_t>(1, servicePs);
    }
    ArmTimerIfNeeded();
}

} // namespace ns3
