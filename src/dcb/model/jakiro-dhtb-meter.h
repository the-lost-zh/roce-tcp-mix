/*
 * ByteDance Jakiro (SIGCOMM '25) - M2 Distributed Hierarchical Token Bucket (DHTB)
 * Exact 64B cache-line aligned layout and weighted QoS math follow DESIGN.md Sections 2.2 & 3.2.
 */

#ifndef JAKIRO_DHTB_METER_H
#define JAKIRO_DHTB_METER_H

#include "jakiro-pkt-meta.h"

#include <cstdint>

namespace ns3
{

enum class TbTagColor : uint8_t
{
    GREEN = 0,
    YELLOW = 1,
    RED = 2
};

enum class DhtbDecision : uint8_t
{
    PASS = 0,
    MARK_ECN = 1,
    DROP = 2
};

enum class JakiroMeterMode : uint8_t
{
    DHTB = 0, // 3-node Distributed Hierarchical Token Bucket (Figure 3)
    STB = 1   // Single Token Bucket baseline (Figure 4c comparison)
};

struct alignas(64) TwoColorTokenBucket
{
    int64_t tokensScaled{0};   // 1/1024 Byte precision fixed-point
    int64_t burstScaled{0};    // Bucket capacity upper bound B * 1024
    int64_t minFloorScaled{0}; // 0 for Leaf buckets; -burstScaled for Root bucket
    uint64_t rateBps{0};       // R_{assured} or R_{ceiling} (bps)
    uint64_t lastNs{0};        // Last lazy-refill timestamp (ns)
    uint64_t passCount{0};
    uint64_t exceedCount{0};   // Leaf Yellow or Root Red count
    uint64_t refillRemainder{0};
};
static_assert(sizeof(TwoColorTokenBucket) == 64);

/**
 * Per-vNIC RX rate limiter implementing 3-node queue-less DHTB & Selective Feedback.
 * Zero locks, zero physical queues, zero parent-child state coupling during tagging.
 */
class alignas(64) DhtbMeter
{
  public:
    static constexpr uint64_t DEFAULT_ROOT_BURST_BYTES = 65536ULL;     // 64 KiB
    static constexpr uint64_t DEFAULT_MIN_LEAF_BURST_BYTES = 16384ULL; // 16 KiB

    explicit DhtbMeter(uint64_t ceilingBps = 100000000000ULL, double roceWeight = 0.6,
                       double tcpWeight = 0.4, uint64_t rootBurstBytes = DEFAULT_ROOT_BURST_BYTES,
                       uint64_t minLeafBurstBytes = DEFAULT_MIN_LEAF_BURST_BYTES);
    ~DhtbMeter() = default;

    void Configure(uint64_t ceilingBps,
                   double roceWeight,
                   double tcpWeight,
                   uint64_t rootBurstBytes = DEFAULT_ROOT_BURST_BYTES,
                   uint64_t minLeafBurstBytes = DEFAULT_MIN_LEAF_BURST_BYTES);
    void Configure(uint64_t ceilingBps, double roceWeight, double tcpWeight,
                   uint64_t rootBurstBytes, uint64_t minLeafBurstBytes, uint64_t nowNs);

    double GetRoceWeight() const { return m_roceWeight; }
    double GetTcpWeight() const { return m_tcpWeight; }

    void SetMode(JakiroMeterMode mode)
    {
        m_mode = mode;
    }

    JakiroMeterMode GetMode() const
    {
        return m_mode;
    }

    void SetMarkEcnForTcp(bool enable)
    {
        m_markEcnForTcp = enable;
    }

    /**
     * Meter an incoming packet at RX pipeline stage (5) DHTB.
     */
    DhtbDecision MeterPacket(const JakiroPktMeta& meta,
                             uint64_t nowNs,
                             TbTagColor* outLeafColor = nullptr,
                             TbTagColor* outRootColor = nullptr);

    const TwoColorTokenBucket& GetRoceLeafBucket() const
    {
        return m_leafRoce;
    }

    const TwoColorTokenBucket& GetTcpLeafBucket() const
    {
        return m_leafTcp;
    }

    const TwoColorTokenBucket& GetRootBucket() const
    {
        return m_root;
    }

  private:
    static void RefillBucket(TwoColorTokenBucket& tb, uint64_t nowNs);

    alignas(64) TwoColorTokenBucket m_leafRoce{}; // Leaf Bucket 1: R_{1,assured} = w_RoCEv2 * C^i
    alignas(64) TwoColorTokenBucket m_leafTcp{};  // Leaf Bucket 2: R_{2,assured} = w_TCP * C^i
    alignas(64) TwoColorTokenBucket m_root{};     // Root Bucket:   R_{ceiling}   = C^i

    bool m_initialized{false};
    uint64_t m_ceilingBps{0};
    double m_roceWeight{0.6};
    double m_tcpWeight{0.4};
    uint64_t m_rootBurstBytes{DEFAULT_ROOT_BURST_BYTES};
    uint64_t m_minLeafBurstBytes{DEFAULT_MIN_LEAF_BURST_BYTES};
    JakiroMeterMode m_mode{JakiroMeterMode::DHTB};
    bool m_markEcnForTcp{false};
};

} // namespace ns3

#endif // JAKIRO_DHTB_METER_H
