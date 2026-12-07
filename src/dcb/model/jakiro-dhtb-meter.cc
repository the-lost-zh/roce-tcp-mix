/*
 * ByteDance Jakiro (SIGCOMM '25) - M2 Distributed Hierarchical Token Bucket (DHTB)
 */

#include "jakiro-dhtb-meter.h"

#include <algorithm>
#include <cmath>

namespace ns3
{

namespace
{
constexpr int64_t TB_SCALE_SHIFT = 10; // 1/1024 Byte fixed-point
} // namespace

DhtbMeter::DhtbMeter()
{
    Configure(100000000000ULL, 0.6, 0.4);
}

void
DhtbMeter::Configure(uint64_t ceilingBps,
                     double roceWeight,
                     double tcpWeight,
                     uint64_t rootBurstBytes,
                     uint64_t minLeafBurstBytes)
{
    m_ceilingBps = ceilingBps;
    double sum = roceWeight + tcpWeight;
    if (sum > 0.0)
    {
        m_roceWeight = roceWeight / sum;
        m_tcpWeight = tcpWeight / sum;
    }
    else
    {
        m_roceWeight = 0.5;
        m_tcpWeight = 0.5;
    }

    m_rootBurstBytes = std::max<uint64_t>(4096ULL, rootBurstBytes);
    m_minLeafBurstBytes = std::max<uint64_t>(4096ULL, minLeafBurstBytes);

    if (ceilingBps == 0)
    {
        m_root.rateBps = 0;
        m_root.burstScaled = 0;
        m_root.minFloorScaled = 0;
        m_root.tokensScaled = 0;

        m_leafRoce.rateBps = 0;
        m_leafRoce.burstScaled = 0;
        m_leafRoce.minFloorScaled = 0;
        m_leafRoce.tokensScaled = 0;

        m_leafTcp.rateBps = 0;
        m_leafTcp.burstScaled = 0;
        m_leafTcp.minFloorScaled = 0;
        m_leafTcp.tokensScaled = 0;
        return;
    }

    const int64_t rootBurstSc = static_cast<int64_t>(m_rootBurstBytes) << TB_SCALE_SHIFT;
    const uint64_t roceLeafBurstB = std::max<uint64_t>(
        m_minLeafBurstBytes,
        static_cast<uint64_t>(std::llround(m_roceWeight * static_cast<double>(m_rootBurstBytes))));
    const uint64_t tcpLeafBurstB = std::max<uint64_t>(
        m_minLeafBurstBytes,
        static_cast<uint64_t>(std::llround(m_tcpWeight * static_cast<double>(m_rootBurstBytes))));

    const int64_t roceBurstSc = static_cast<int64_t>(roceLeafBurstB) << TB_SCALE_SHIFT;
    const int64_t tcpBurstSc = static_cast<int64_t>(tcpLeafBurstB) << TB_SCALE_SHIFT;

    m_root.rateBps = ceilingBps;
    m_root.burstScaled = rootBurstSc;
    m_root.minFloorScaled = -rootBurstSc;
    m_root.tokensScaled = std::clamp<int64_t>(m_root.tokensScaled == 0 ? rootBurstSc
                                                                       : m_root.tokensScaled,
                                              m_root.minFloorScaled,
                                              rootBurstSc);

    m_leafRoce.rateBps =
        static_cast<uint64_t>(std::llround(m_roceWeight * static_cast<double>(ceilingBps)));
    m_leafRoce.burstScaled = roceBurstSc;
    m_leafRoce.minFloorScaled = 0;
    m_leafRoce.tokensScaled =
        std::clamp<int64_t>(m_leafRoce.tokensScaled == 0 ? roceBurstSc : m_leafRoce.tokensScaled,
                            0,
                            roceBurstSc);

    m_leafTcp.rateBps =
        static_cast<uint64_t>(std::llround(m_tcpWeight * static_cast<double>(ceilingBps)));
    m_leafTcp.burstScaled = tcpBurstSc;
    m_leafTcp.minFloorScaled = 0;
    m_leafTcp.tokensScaled =
        std::clamp<int64_t>(m_leafTcp.tokensScaled == 0 ? tcpBurstSc : m_leafTcp.tokensScaled,
                            0,
                            tcpBurstSc);
}

void
DhtbMeter::RefillBucket(TwoColorTokenBucket& tb, uint64_t nowNs)
{
    if (tb.lastNs == 0)
    {
        tb.lastNs = nowNs;
        return;
    }
    if (nowNs <= tb.lastNs)
    {
        return;
    }
    const uint64_t deltaNs = nowNs - tb.lastNs;
    tb.lastNs = nowNs;
    if (tb.rateBps == 0 || tb.burstScaled <= 0)
    {
        return;
    }

    // T <- min(B, T + R * delta_t / 8), in 1/1024 Byte units:
    // (R * deltaNs / 8e9) * 1024 = R * deltaNs * 128 / 1e9
    const __int128 addScaled =
        (static_cast<__int128>(tb.rateBps) * static_cast<__int128>(deltaNs) * 128) / 1000000000LL;
    const __int128 maxCap = static_cast<__int128>(tb.burstScaled) * 4;
    const int64_t clampedAdd = static_cast<int64_t>(std::min<__int128>(addScaled, maxCap));
    tb.tokensScaled = std::min<int64_t>(tb.burstScaled, tb.tokensScaled + clampedAdd);
}

DhtbDecision
DhtbMeter::MeterPacket(const JakiroPktMeta& meta,
                       uint64_t nowNs,
                       TbTagColor* outLeafColor,
                       TbTagColor* outRootColor)
{
    if (outLeafColor)
    {
        *outLeafColor = TbTagColor::GREEN;
    }
    if (outRootColor)
    {
        *outRootColor = TbTagColor::GREEN;
    }

    if (meta.streamClass != JakiroStreamClass::ROCEV2 &&
        meta.streamClass != JakiroStreamClass::TCP)
    {
        return DhtbDecision::PASS;
    }

    // Pure RoCEv2 CNP (0x80) carries congestion feedback and is never ECN-marked/dropped at RX
    if (meta.streamClass == JakiroStreamClass::ROCEV2 && meta.bthOpcode == 0x80)
    {
        return DhtbDecision::PASS;
    }

    const int64_t pktCostScaled = static_cast<int64_t>(meta.wireBytes) << TB_SCALE_SHIFT;

    if (m_ceilingBps == 0)
    {
        if (outLeafColor)
        {
            *outLeafColor = TbTagColor::YELLOW;
        }
        if (outRootColor)
        {
            *outRootColor = TbTagColor::RED;
        }
        m_root.exceedCount++;
        if (meta.streamClass == JakiroStreamClass::ROCEV2)
        {
            m_leafRoce.exceedCount++;
            return DhtbDecision::MARK_ECN;
        }
        m_leafTcp.exceedCount++;
        return DhtbDecision::DROP;
    }

    // Baseline comparison mode: Single Token Bucket (STB) using only Root TB
    if (m_mode == JakiroMeterMode::STB)
    {
        RefillBucket(m_root, nowNs);
        if (m_root.tokensScaled >= pktCostScaled)
        {
            m_root.tokensScaled -= pktCostScaled;
            m_root.passCount++;
            return DhtbDecision::PASS;
        }

        m_root.exceedCount++;
        if (outRootColor)
        {
            *outRootColor = TbTagColor::RED;
        }
        if (meta.streamClass == JakiroStreamClass::ROCEV2)
        {
            m_root.tokensScaled =
                std::max<int64_t>(m_root.minFloorScaled, m_root.tokensScaled - pktCostScaled);
            return DhtbDecision::MARK_ECN;
        }
        if (m_markEcnForTcp && meta.innerEcn != 0)
        {
            m_root.tokensScaled =
                std::max<int64_t>(m_root.minFloorScaled, m_root.tokensScaled - pktCostScaled);
            return DhtbDecision::MARK_ECN;
        }
        return DhtbDecision::DROP;
    }

    // 3-node Distributed Hierarchical Token Bucket (DHTB, Figure 3)
    // Step 1: Independent Leaf TB color tagging (Green = borrowed, Yellow = borrowing)
    TwoColorTokenBucket& leafTb =
        (meta.streamClass == JakiroStreamClass::ROCEV2) ? m_leafRoce : m_leafTcp;
    RefillBucket(leafTb, nowNs);

    TbTagColor tag1 = TbTagColor::YELLOW;
    if (leafTb.rateBps > 0 && leafTb.tokensScaled >= pktCostScaled)
    {
        leafTb.tokensScaled -= pktCostScaled;
        leafTb.passCount++;
        tag1 = TbTagColor::GREEN;
    }
    else
    {
        // DESIGN.md Section 2.2 M2: do NOT deduct leaf tokens when tagging Yellow
        leafTb.exceedCount++;
        tag1 = TbTagColor::YELLOW;
    }

    // Step 2: Independent Root TB color tagging (Green = unsaturated, Red = saturated)
    RefillBucket(m_root, nowNs);
    TbTagColor tag2 = TbTagColor::RED;
    if (m_root.tokensScaled >= pktCostScaled)
    {
        m_root.passCount++;
        tag2 = TbTagColor::GREEN;
    }
    else
    {
        m_root.exceedCount++;
        tag2 = TbTagColor::RED;
    }

    // Step 3: Selective Feedback Decision
    if (outLeafColor)
    {
        *outLeafColor = tag1;
    }
    if (outRootColor)
    {
        *outRootColor = tag2;
    }
    const bool isGreedy = (tag1 == TbTagColor::YELLOW) && (tag2 == TbTagColor::RED);
    if (!isGreedy)
    {
        m_root.tokensScaled =
            std::max<int64_t>(m_root.minFloorScaled, m_root.tokensScaled - pktCostScaled);
        return DhtbDecision::PASS;
    }

    if (meta.streamClass == JakiroStreamClass::ROCEV2)
    {
        // Mark inner IP ECN_CE and forward packet (consumes ceiling bandwidth)
        m_root.tokensScaled =
            std::max<int64_t>(m_root.minFloorScaled, m_root.tokensScaled - pktCostScaled);
        return DhtbDecision::MARK_ECN;
    }

    // Greedy TCP: drop (or mark ECN if DCTCP mode explicitly configured)
    if (m_markEcnForTcp && meta.innerEcn != 0)
    {
        m_root.tokensScaled =
            std::max<int64_t>(m_root.minFloorScaled, m_root.tokensScaled - pktCostScaled);
        return DhtbDecision::MARK_ECN;
    }
    return DhtbDecision::DROP;
}

} // namespace ns3
