/*
 * Ultra Ethernet Transport (UE 1.1 §3.6.13) NSCC source algorithm
 * Stage 1 CoRCCC Prototype
 */

#include "uet-nscc.h"

#include <algorithm>
#include <cmath>

namespace ns3
{

UetNsccController::UetNsccController(const UetNsccConfig& cfg)
{
    Configure(cfg);
}

void
UetNsccController::Configure(const UetNsccConfig& cfg)
{
    m_cfg = cfg;
    uint64_t rttNs = std::max<uint64_t>(1000ULL, m_cfg.baseRttNs);
    uint64_t bps = std::max<uint64_t>(1000000000ULL, m_cfg.linkSpeedBps);
    uint64_t mtu = std::max<uint64_t>(256ULL, m_cfg.mtuBytes);

    // BDP = linkSpeed * baseRtt / 8 (use __int128 to prevent 1.6Tbps overflow)
    unsigned __int128 bdp128 =
        (static_cast<unsigned __int128>(bps) * static_cast<unsigned __int128>(rttNs)) /
        8000000000ULL;
    m_bdpBytes = std::max<uint64_t>(mtu * 4ULL, static_cast<uint64_t>(bdp128));
    m_maxWndBytes = std::max<uint64_t>(m_bdpBytes + mtu, (m_bdpBytes * 3ULL) / 2ULL);
    m_minCwndBytes = mtu;
    m_cwndBytes = m_maxWndBytes;
    m_baseNs = rttNs;
    m_inflightBytes = 0;

    m_targetQdelayNs = std::max<uint64_t>(
        500ULL,
        static_cast<uint64_t>(std::llround(static_cast<double>(rttNs) * (cfg.trimming ? m_cfg.targetQdelayRatio : 1.0))));

    // UE 1.1 Table 3-97 scaling relative to base_BDP = 150,000 B (100Gbps * 12us)
    m_scalingA = static_cast<double>(m_bdpBytes) / 150000.0;
    m_fiBytes = 5.0 * static_cast<double>(mtu) * m_scalingA;
    m_etaBytes = 0.15 * static_cast<double>(mtu) * m_scalingA;
    m_alpha = 4.0 * m_scalingA * mtu / 12000.0; // scaling_b / target_qdelay in ns
    m_lastAdjustNs = m_lastSampleNs = m_qaEndNs = m_ignoreBytes = m_ignoredBytes = 0;
    m_avgNs = m_achievedBytes = m_receivedBytes = m_fiCount = m_missing = 0;
    m_triggerQa = m_fast = m_haveDelay = false;
    m_inc = 0;
    m_lastMdNs = 0;
    m_lastQaNs = 0;
    m_lastEcnNs = 0;
    m_qaBytesAcked = 0;
    m_ackCount = 0;
    m_ecnAckCount = 0;
    m_mdCount = 0;
}

bool
UetNsccController::CanSend(uint32_t nominalPktBytes) const
{
    int64_t projected = m_inflightBytes + static_cast<int64_t>(nominalPktBytes);
    return projected <= static_cast<int64_t>(m_cwndBytes);
}

void
UetNsccController::OnSend(uint32_t nominalPktBytes)
{
    m_inflightBytes += static_cast<int64_t>(nominalPktBytes);
}

void
UetNsccController::ObserveDelay(uint64_t delayNs)
{
    // §3.6.13.6 permits a running average. Approximate one BDP of samples.
    const uint64_t packets = std::max<uint64_t>(1, m_bdpBytes / m_cfg.mtuBytes);
    m_avgNs = m_haveDelay ? (m_avgNs * (packets - 1) + delayNs + packets / 2) / packets : delayNs;
    m_haveDelay = true;
}

bool
UetNsccController::QuickAdapt(bool loss, bool mark, uint64_t delayNs, uint64_t nowNs)
{
    bool suppress = mark && m_ignoredBytes < m_ignoreBytes;
    if (!suppress && nowNs >= m_qaEndNs)
    {
        const bool delayed = !m_cfg.trimming && delayNs > 4 * m_targetQdelayNs;
        if (m_qaEndNs && (m_triggerQa || loss || delayed) &&
            m_achievedBytes < (m_maxWndBytes >> 3))
        {
            m_cwndBytes = std::max(m_minCwndBytes, m_achievedBytes);
            m_ignoreBytes = std::max<int64_t>(m_inflightBytes, 0);
            m_ignoredBytes = 0;
            m_triggerQa = false;
            suppress = true;
            ++m_mdCount;
        }
        m_achievedBytes = 0;
        m_qaEndNs = nowNs + m_baseNs + m_targetQdelayNs;
    }
    if (suppress)
    {
        m_receivedBytes = 0;
        m_inc = 0;
    }
    return suppress;
}

void
UetNsccController::OnAck(uint32_t bytes, bool marked, uint64_t rttNs, bool csigValid,
                         uint32_t csigNs, bool ambiguousRtt, uint64_t nowNs, bool removeInflight)
{
    ++m_ackCount;
    m_ecnAckCount += marked;
    if (removeInflight)
    {
        m_inflightBytes -= bytes;
    }
    m_ignoredBytes += bytes;
    m_receivedBytes += bytes;
    m_achievedBytes += bytes;
    uint64_t delayNs = 0;
    if (m_cfg.csigMaxDelayEnable && m_missing <= m_cfg.csigMissingThreshold)
    {
        if (!csigValid)
        {
            ++m_missing;
            return;
        }
        delayNs = csigNs;
    }
    else
    {
        if (ambiguousRtt || !rttNs)
        {
            return;
        }
        if (rttNs < m_baseNs)
        {
            m_baseNs = rttNs;
            m_maxWndBytes = std::max<uint64_t>(m_minCwndBytes,
                (static_cast<unsigned __int128>(m_cfg.linkSpeedBps) * rttNs * 3) / 16000000000ULL);
            ClampCwnd();
        }
        delayNs = rttNs - m_baseNs;
    }
    ObserveDelay(delayNs);
    if (QuickAdapt(false, marked, delayNs, nowNs))
    {
        return;
    }
    // UE 1.1 §3.6.13.5: three actionable quadrants. Low-delay CE
    // contributes no direct decrease; periodic eta is independent of CE.
    if (marked || delayNs > 128)
    {
        m_fast = false;
        m_fiCount = 0;
    }
    if (!marked && delayNs >= m_targetQdelayNs)
    {
        m_inc += m_fiBytes * bytes;
    }
    else if (!marked)
    {
        if (delayNs <= 128)
        {
            m_fiCount += bytes;
            if (m_fast || m_fiCount > m_cwndBytes)
            {
                m_fast = true;
                m_cwndBytes += std::llround(bytes * 0.25 * m_scalingA);
                ClampCwnd();
            }
        }
        if (!m_fast)
        {
            m_inc += m_alpha * bytes * (m_targetQdelayNs - delayNs);
        }
    }
    else if (delayNs >= m_targetQdelayNs && m_avgNs > m_targetQdelayNs &&
             nowNs > m_lastMdNs + m_baseNs)
    {
        const double scale = 1.0 - m_cfg.gamma * (m_avgNs - m_targetQdelayNs) / m_avgNs;
        m_cwndBytes = std::llround(m_cwndBytes * std::max(m_cfg.maxMdJump, scale));
        ClampCwnd();
        m_lastMdNs = nowNs;
        ++m_mdCount;
    }
    const bool elapsed = nowNs >= m_lastAdjustNs + m_cfg.baseRttNs;
    if (elapsed || m_receivedBytes > 8ULL * m_cfg.mtuBytes)
    {
        m_cwndBytes += std::llround(m_inc / m_cwndBytes);
        if (elapsed)
        {
            m_lastAdjustNs = nowNs;
            m_cwndBytes += std::llround(m_etaBytes);
        }
        m_inc = 0;
        m_receivedBytes = 0;
        ClampCwnd();
    }
}

void
UetNsccController::OnNack(uint32_t bytes, bool trim, bool rccc, uint64_t nowNs, bool lastHop)
{
    m_inflightBytes -= bytes;
    if (trim)
    {
        ObserveDelay(m_cfg.baseRttNs);
        // UE 1.1 §3.6.13.5: both Trim reasons count before the QA gate,
        // including last-hop Trim when RCCC suppresses window adjustment.
        m_ignoredBytes += bytes;
    }
    if (trim && !(lastHop && rccc))
    {
        m_triggerQa = true;
        if (!QuickAdapt(true, true, 0, nowNs))
        {
            m_cwndBytes = std::max<uint64_t>(m_minCwndBytes, m_cwndBytes - std::min<uint64_t>(bytes, m_cwndBytes));
            ++m_mdCount;
        }
    }
}

void
UetNsccController::OnInferredLoss(uint32_t bytes, uint64_t)
{
    m_inflightBytes -= bytes;
    m_ignoredBytes += bytes;
    m_cwndBytes = std::max<uint64_t>(m_minCwndBytes, m_cwndBytes - std::min<uint64_t>(bytes, m_cwndBytes));
    ++m_mdCount;
}

void
UetNsccController::ClampCwnd()
{
    if (m_cwndBytes < m_minCwndBytes)
    {
        m_cwndBytes = m_minCwndBytes;
    }
    if (m_cwndBytes > m_maxWndBytes)
    {
        m_cwndBytes = m_maxWndBytes;
    }
}

} // namespace ns3
