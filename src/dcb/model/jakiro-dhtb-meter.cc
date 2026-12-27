/*
 * ByteDance Jakiro (SIGCOMM '25) - M2 Distributed Hierarchical Token Bucket (DHTB)
 */

#include "jakiro-dhtb-meter.h"

#include "ns3/simulator.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <stdexcept>

namespace ns3
{

namespace
{
constexpr int64_t TB_SCALE_SHIFT = 10; // 1/1024 Byte fixed-point
} // namespace

DhtbMeter::DhtbMeter(uint64_t ceilingBps, double roceWeight, double tcpWeight,
                     uint64_t rootBurstBytes, uint64_t minLeafBurstBytes)
{
    Configure(ceilingBps, roceWeight, tcpWeight, rootBurstBytes, minLeafBurstBytes);
}

void
DhtbMeter::SetMode(JakiroMeterMode mode)
{
    m_mode = mode;
    // Only the STB comparison retains its original one-burst debt allowance.
    m_root.minFloorScaled = mode == JakiroMeterMode::STB ? -m_root.burstScaled : 0;
    m_root.tokensScaled = std::max(m_root.tokensScaled, m_root.minFloorScaled);
}

void
DhtbMeter::Configure(uint64_t ceilingBps, double roceWeight, double tcpWeight,
                     uint64_t rootBurstBytes, uint64_t minLeafBurstBytes)
{
    Configure(ceilingBps, roceWeight, tcpWeight, rootBurstBytes, minLeafBurstBytes,
              Simulator::Now().GetNanoSeconds());
}

void
DhtbMeter::Configure(uint64_t ceilingBps, double roceWeight, double tcpWeight,
                     uint64_t rootBurstBytes, uint64_t minLeafBurstBytes, uint64_t nowNs)
{
    constexpr uint64_t maxBurst = std::numeric_limits<int64_t>::max() >> TB_SCALE_SHIFT;
    if (rootBurstBytes > maxBurst || minLeafBurstBytes > maxBurst ||
        !std::isfinite(roceWeight) || !std::isfinite(tcpWeight) || roceWeight < 0 || tcpWeight < 0)
    {
        throw std::invalid_argument("Invalid DHTB burst depth or class weight");
    }
    const long double sum = static_cast<long double>(roceWeight) + tcpWeight;
    m_ceilingBps = ceilingBps;
    m_roceWeight = sum > 0 ? roceWeight / sum : 0.5;
    m_tcpWeight = sum > 0 ? tcpWeight / sum : 0.5;
    m_rootBurstBytes = std::max<uint64_t>(4096, rootBurstBytes);
    m_minLeafBurstBytes = std::max<uint64_t>(4096, minLeafBurstBytes);
    auto configureBucket = [this, nowNs](TwoColorTokenBucket& bucket, uint64_t rate,
                                         uint64_t burst, bool allowDebt) {
        if (m_initialized)
        {
            RefillBucket(bucket, nowNs);
        }
        bucket.rateBps = rate;
        bucket.burstScaled = m_ceilingBps ? static_cast<int64_t>(burst) << TB_SCALE_SHIFT : 0;
        bucket.minFloorScaled = allowDebt ? -bucket.burstScaled : 0;
        bucket.tokensScaled = m_initialized ? std::clamp(bucket.tokensScaled, bucket.minFloorScaled,
                                                         bucket.burstScaled) : bucket.burstScaled;
        if (bucket.tokensScaled == bucket.burstScaled)
        {
            bucket.refillRemainder = 0;
        }
        bucket.lastNs = std::max(bucket.lastNs, nowNs);
    };
    auto weighted = [](uint64_t value, double weight) {
        return weight >= 1 ? value : static_cast<uint64_t>(std::round(static_cast<long double>(value) * weight));
    };
    configureBucket(m_root, ceilingBps, m_rootBurstBytes, m_mode == JakiroMeterMode::STB);
    configureBucket(m_leafRoce, weighted(ceilingBps, m_roceWeight),
                    std::max(m_minLeafBurstBytes, weighted(m_rootBurstBytes, m_roceWeight)), false);
    configureBucket(m_leafTcp, weighted(ceilingBps, m_tcpWeight),
                    std::max(m_minLeafBurstBytes, weighted(m_rootBurstBytes, m_tcpWeight)), false);
    m_initialized = true;
}

void
DhtbMeter::RefillBucket(TwoColorTokenBucket& tb, uint64_t nowNs)
{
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

    // One fixed-point unit is 1/1024 B, so the exact divisor is 8e9 / 1024.
    constexpr uint64_t divisor = 7812500;
    using Wide = unsigned __int128;
    const Wide product = static_cast<Wide>(tb.rateBps) * deltaNs;
    const uint64_t fraction = static_cast<uint64_t>(product % divisor) + tb.refillRemainder;
    const Wide credit = product / divisor + fraction / divisor;
    const Wide room = static_cast<Wide>(static_cast<__int128>(tb.burstScaled) - tb.tokensScaled);
    if (credit >= room)
    {
        tb.tokensScaled = tb.burstScaled;
        tb.refillRemainder = 0;
    }
    else
    {
        tb.tokensScaled = static_cast<int64_t>(static_cast<__int128>(tb.tokensScaled) +
                                              static_cast<__int128>(credit));
        tb.refillRemainder = fraction % divisor;
    }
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
                std::max(m_root.minFloorScaled + pktCostScaled, m_root.tokensScaled) - pktCostScaled;
            return DhtbDecision::MARK_ECN;
        }
        if (m_markEcnForTcp && meta.innerEcn != 0)
        {
            m_root.tokensScaled =
                std::max(m_root.minFloorScaled + pktCostScaled, m_root.tokensScaled) - pktCostScaled;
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
            std::max(m_root.minFloorScaled + pktCostScaled, m_root.tokensScaled) - pktCostScaled;
        return DhtbDecision::PASS;
    }

    if (meta.streamClass == JakiroStreamClass::ROCEV2)
    {
        // Mark inner IP ECN_CE and forward packet (consumes ceiling bandwidth)
        m_root.tokensScaled =
            std::max(m_root.minFloorScaled + pktCostScaled, m_root.tokensScaled) - pktCostScaled;
        return DhtbDecision::MARK_ECN;
    }

    // Greedy TCP: drop (or mark ECN if DCTCP mode explicitly configured)
    if (m_markEcnForTcp && meta.innerEcn != 0)
    {
        m_root.tokensScaled =
            std::max(m_root.minFloorScaled + pktCostScaled, m_root.tokensScaled) - pktCostScaled;
        return DhtbDecision::MARK_ECN;
    }
    return DhtbDecision::DROP;
}

} // namespace ns3
