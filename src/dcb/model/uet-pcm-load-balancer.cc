/*
 * Ultra Ethernet Transport (UE 1.1 §3.6.18) PCM Multipath Load Balancer
 * Stage 1 CoRCCC Prototype
 */

#include "uet-pcm-load-balancer.h"

#include <algorithm>

namespace ns3
{

UetPcmLoadBalancer::UetPcmLoadBalancer(uint32_t cccSeed, uint32_t entropyCount, UetLbMode mode)
{
    Configure(cccSeed, entropyCount, mode);
}

void
UetPcmLoadBalancer::Configure(uint32_t cccSeed, uint32_t entropyCount, UetLbMode mode)
{
    m_mode = mode;
    uint32_t n = std::max<uint32_t>(1u, std::min<uint32_t>(64u, entropyCount));
    m_slots.clear();
    m_slots.resize(n);
    uint16_t baseOffset = static_cast<uint16_t>((cccSeed * 131u) % 4096u);
    for (uint32_t i = 0; i < n; ++i)
    {
        uint32_t port = ENTROPY_PORT_BASE + ((baseOffset + i * ENTROPY_PORT_STRIDE) % 16380u);
        m_slots[i].port = static_cast<uint16_t>(port);
        m_slots[i].weight = 16;
        m_slots[i].cooldown = 0;
    }
    m_cursor = 0;
    m_weightRem = 1;
    m_pendingCause = m_lastCause = 0;
    m_lastPort = 0;
    m_stats = UetLbStats{};
}

int
UetPcmLoadBalancer::FindSlotByPort(uint16_t port) const
{
    for (std::size_t i = 0; i < m_slots.size(); ++i)
    {
        if (m_slots[i].port == port)
        {
            return static_cast<int>(i);
        }
    }
    return -1;
}

void
UetPcmLoadBalancer::AdvanceCursorSkippingPenalized()
{
    if (m_slots.empty())
    {
        return;
    }
    const uint32_t n = static_cast<uint32_t>(m_slots.size());
    for (uint32_t step = 1; step <= n; ++step)
    {
        uint32_t idx = (m_cursor + step) % n;
        if (m_slots[idx].cooldown == 0)
        {
            m_cursor = idx;
            m_weightRem = std::max<uint32_t>(1u, m_slots[idx].weight / 4u);
            return;
        }
        if (m_slots[idx].cooldown > 0)
        {
            --m_slots[idx].cooldown;
        }
    }
    // All slots penalized: pick highest-weight next slot
    uint32_t bestIdx = (m_cursor + 1) % n;
    for (uint32_t i = 0; i < n; ++i)
    {
        if (m_slots[i].weight > m_slots[bestIdx].weight)
        {
            bestIdx = i;
        }
    }
    m_cursor = bestIdx;
    m_weightRem = 1;
}

uint16_t
UetPcmLoadBalancer::SelectEntropyPort()
{
    if (m_slots.empty())
    {
        return ENTROPY_PORT_BASE;
    }
    ++m_stats.totalPacketsSelected;
    m_lastCause = 0;

    if (m_mode == UET_LB_ROUND_ROBIN)
    {
        uint16_t port = m_slots[m_cursor].port;
        m_cursor = (m_cursor + 1) % static_cast<uint32_t>(m_slots.size());
        m_stats.naturalChanges += m_lastPort && port != m_lastPort;
        m_lastPort = port;
        return port;
    }

    // ECN_AWARE weighted spraying: use healthy active slot, rotate across healthy slots
    if (m_slots[m_cursor].cooldown > 0 || m_weightRem == 0)
    {
        AdvanceCursorSkippingPenalized();
    }
    uint16_t port = m_slots[m_cursor].port;
    // Count a forced change only at the next DATA transmission. Normal
    // rotation, coalesced feedback and a no-op eviction are not forced moves.
    if (m_lastPort && port != m_lastPort)
    {
        m_lastCause = m_pendingCause;
        if (m_lastCause)
        {
            ++m_stats.lbEntropySwitchCount;
            m_stats.validLbSwitchCount += m_lastCause == 1;
            m_stats.invalidLbSwitchCount += m_lastCause > 1;
            m_stats.invalidLbDhtbSwitchCount += m_lastCause == 2;
            m_stats.invalidLbLastHopSwitchCount += m_lastCause == 3;
            if (!m_stats.firstEventNs) m_stats.firstEventNs = m_feedbackNs;
            m_stats.lastEventNs = m_feedbackNs;
        }
        else
        {
            ++m_stats.naturalChanges;
        }
    }
    m_pendingCause = 0;
    m_lastPort = port;
    if (m_weightRem > 0)
    {
        --m_weightRem;
    }
    if (m_weightRem == 0)
    {
        AdvanceCursorSkippingPenalized();
    }
    return port;
}

void
UetPcmLoadBalancer::ProcessEv(uint16_t entropyPort,
                              UetLbEvent ev,
                              uint64_t nowNs,
                              const UetEcnDiagTag& ecnDiag)
{
    if (m_slots.empty())
    {
        return;
    }
    int idx = FindSlotByPort(entropyPort);
    if (idx < 0)
    {
        return;
    }

    if (ev == UetLbEvent::NO_ECN)
    {
        // Clean delivery on this path -> gently recover slot weight
        if (m_slots[idx].weight < 16)
        {
            ++m_slots[idx].weight;
        }
        if (m_slots[idx].cooldown > 0)
        {
            --m_slots[idx].cooldown;
        }
        return;
    }

    // Congestion signal on this entropy path
    if (ev == UetLbEvent::ECN)
    {
        ++m_stats.ecnEventsReceived;
    }
    else if (ev == UetLbEvent::TRIM_NACK)
    {
        ++m_stats.trimNackEventsReceived;
    }
    else if (ev == UetLbEvent::TIMEOUT)
    {
        ++m_stats.timeoutEventsReceived;
    }

    if (m_mode != UET_LB_ECN_AWARE)
    {
        return;
    }

    // Algorithmic reaction (uses ONLY standard UET wire signals: ECN / TRIM_NACK / TIMEOUT,
    // NEVER inspects ecnDiag!)
    uint8_t newWeight = std::max<uint8_t>(1u, static_cast<uint8_t>(m_slots[idx].weight / 2u));
    m_slots[idx].weight = newWeight;
    m_slots[idx].cooldown = (ev == UetLbEvent::ECN) ? 4u : 8u;

    ++m_stats.penalties;
    if (static_cast<uint32_t>(idx) == m_cursor)
    {
        const bool interruptsRun = entropyPort == m_lastPort && m_weightRem > 0;
        AdvanceCursorSkippingPenalized();
        if (interruptsRun && m_slots[m_cursor].port != entropyPort && !m_pendingCause)
        {
            // Truth labels are used only after the scheduling decision.
            m_pendingCause = 1;
            if (ev == UetLbEvent::ECN && !ecnDiag.IsMarkedBySwitchEcn())
            {
                if (ecnDiag.IsMarkedByLocalDhtbEcn()) m_pendingCause = 2;
                else if (ecnDiag.IsMarkedByLastHopSwitchEcn()) m_pendingCause = 3;
            }
            m_feedbackNs = nowNs;
        }
    }
}

} // namespace ns3
