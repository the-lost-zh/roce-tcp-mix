/*
 * ByteDance Jakiro (SIGCOMM '25) - Per-VM Jakiro vNIC Instance & Statistics
 */

#ifndef JAKIRO_VNIC_H
#define JAKIRO_VNIC_H

#include "jakiro-dhtb-meter.h"
#include "jakiro-pkt-meta.h"
#include "jakiro-rcft-table.h"

#include "ns3/ipv4-address.h"
#include "ns3/mac48-address.h"
#include "ns3/nstime.h"

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace ns3
{

struct JakiroVnicStats
{
    uint64_t tcpTxPkts{0};
    uint64_t tcpTxBytes{0};
    uint64_t tcpRxPkts{0};
    uint64_t tcpRxBytes{0};

    uint64_t roceTxPkts{0};
    uint64_t roceTxBytes{0};
    uint64_t roceRxPkts{0};
    uint64_t roceRxBytes{0};

    uint64_t otherTxPkts{0};
    uint64_t otherRxPkts{0};

    // M1 counters
    uint64_t vxlanEncapPkts{0};
    uint64_t vxlanDecapPkts{0};
    uint64_t outerEctMarkedPkts{0};
    uint64_t innerEcnInheritedPkts{0};
    uint64_t rfc6040Drops{0};
    uint64_t vltHits{0};
    uint64_t vltMisses{0};

    // M2 QoS counters
    uint64_t qosPassPkts{0};
    uint64_t qosEcnMarkPkts{0};
    uint64_t qosDropPkts{0};
    uint64_t txShaperDropPkts{0};

    // Optional per-vNIC shared RX buffer queue counters
    uint64_t rxQueueEnqPkts{0};
    uint64_t rxQueueDropTcpPkts{0};
    uint64_t rxQueueDropRocePkts{0};
    uint64_t rxQueueEcnMarkPkts{0};
    uint64_t rxQueuePeakBytes{0};
    uint64_t rxQueueRoceDeliveredPkts{0};
    uint64_t rxQueueRoceDelaySumNs{0};
    uint64_t rxQueueRoceMaxDelayNs{0};
    uint64_t rxQueueTcpDeliveredPkts{0};
    uint64_t rxQueueTcpDelaySumNs{0};

    // M3 RCFT counters
    uint64_t rcftHits{0};
    uint64_t rcftMisses{0};
    uint64_t rcftQuotaDrops{0};
    uint64_t rcftAgedEvictions{0};
    uint64_t qpcCachePenaltyDrops{0};

    // M4 SG / NFT / Up-call counters
    uint64_t sgAllowPkts{0};
    uint64_t sgDropPkts{0};
    uint64_t nftHits{0};
    uint64_t nftMisses{0};
    uint64_t upcallPkts{0};
    uint64_t upcallDrops{0};
};

struct JakiroThroughputSample
{
    uint64_t timeNs{0};
    uint64_t windowNs{0};
    double roceTxBps{0.0};
    double roceRxBps{0.0};
    uint64_t uetDeliveredBytes{}, uetTrimWireBytes{}, uetDupBytes{};
    double tcpTxBps{0.0};
    double tcpRxBps{0.0};
};

enum class JakiroRxQueueMode : uint8_t
{
    NONE = 0,
    SHARED_TAIL_DROP = 1,
    SHARED_ECN_FIFO = 2,
    SHARED_DUAL_THRESH = 3,
    DHTB_SHARED_SHAPER = 4
};

struct JakiroVnicConfig
{
    uint16_t vnicId{0};
    std::string name{"vm0"};
    uint32_t vni{100};
    Ipv4Address vip{"0.0.0.0"};
    Mac48Address innerMac{"00:00:00:00:00:01"};
    uint64_t bwCeilingBps{100000000000ULL}; // C^i (default 100 Gbps)
    double roceWeight{0.6};                 // w^i_RoCEv2
    double tcpWeight{0.4};                  // w^i_TCP
    uint64_t txShaperBps{0};                // Optional RNIC overall TX shaper (0 = unlimited)
    uint32_t rcQpQuota{1000};               // M3 RC QP quota
    uint32_t rcftCapacity{RcftTable::DEFAULT_CAPACITY};
    uint64_t rcftAgingTimeoutNs{RcftTable::DEFAULT_AGING_NS};
    JakiroMeterMode meterMode{JakiroMeterMode::DHTB};
    uint64_t rootBurstBytes{DhtbMeter::DEFAULT_ROOT_BURST_BYTES};
    uint64_t minLeafBurstBytes{DhtbMeter::DEFAULT_MIN_LEAF_BURST_BYTES};
    bool markEcnForTcp{false};
    JakiroRxQueueMode rxQueueMode{JakiroRxQueueMode::NONE};
    uint64_t rxQueueMaxBytes{524288};       // Default 512 KiB shared buffer
    uint64_t rxQueueEcnBytes{131072};       // Default 128 KiB ECN/low threshold
};

/**
 * Single Jakiro PCIe VF / vNIC software representation.
 * Node-private instance: 100% lock-free, no shared static state.
 */
class alignas(64) JakiroVnic
{
  public:
    explicit JakiroVnic(const JakiroVnicConfig& cfg, bool trackRc = true);
    void SetRcTracking(bool enabled);
    uint32_t GetRcftCapacity() const { return m_rcft ? m_rcft->GetCapacity() : 0; }
    ~JakiroVnic() = default;

    uint16_t GetVnicId() const
    {
        return m_cfg.vnicId;
    }

    const std::string& GetName() const
    {
        return m_cfg.name;
    }

    uint32_t GetVni() const
    {
        return m_cfg.vni;
    }

    Ipv4Address GetVip() const
    {
        return m_cfg.vip;
    }

    uint32_t GetVipU32() const
    {
        return m_cfg.vip.Get();
    }

    Mac48Address GetInnerMac() const
    {
        return m_cfg.innerMac;
    }

    uint64_t GetBwCeilingBps() const
    {
        return m_cfg.bwCeilingBps;
    }

    double GetRoceWeight() const
    {
        return m_cfg.roceWeight;
    }

    double GetTcpWeight() const
    {
        return m_cfg.tcpWeight;
    }

    uint32_t GetRcQpQuota() const
    {
        return m_cfg.rcQpQuota;
    }

    const JakiroVnicConfig& GetConfig() const
    {
        return m_cfg;
    }

    void UpdateBandwidthAndWeights(uint64_t bwCeilingBps, double roceWeight, double tcpWeight);
    void SetTxShaperBps(uint64_t txShaperBps);
    void SetRcQpQuota(uint32_t quota);

    /**
     * Optional RNIC overall TX Hardware Shaper check (§2.3, §4.2).
     * Returns true if allowed to transmit, false if shaped/dropped.
     */
    bool CheckTxShaper(uint32_t wireBytes, uint64_t nowNs);

    /**
     * M2 RX Pipeline Stage (5): 3-node DHTB / STB metering and selective feedback.
     */
    DhtbDecision MeterRxPacket(const JakiroPktMeta& meta,
                               uint64_t nowNs,
                               TbTagColor* outLeafColor = nullptr,
                               TbTagColor* outRootColor = nullptr, bool markUetEcn = true);

    /**
     * M3 Pipeline Stage (2): RCFT lookup & RC QP quota check (dir: 0=TX, 1=RX).
     */
    RcftResult CheckRcft(const JakiroPktMeta& meta,
                         uint8_t dir,
                         bool enforceQuota,
                         uint64_t nowNs);

    uint64_t EvictExpiredRcft(uint64_t nowNs, bool countStats = true);
    uint32_t GetActiveRcQpCount() const;
    uint32_t GetTotalRcftEntryCount() const
    {
        return m_rcft ? m_rcft->GetActiveCount() : 0;
    }
    uint32_t GetDirRcftActiveCount(uint8_t dir) const
    {
        return m_rcft ? m_rcft->GetDirectionCount(dir) : 0;
    }

    DhtbMeter& GetDhtbMeter()
    {
        return m_dhtbMeter;
    }

    const DhtbMeter& GetDhtbMeter() const
    {
        return m_dhtbMeter;
    }

    void RecordTxPacket(const JakiroPktMeta& meta);
    void RecordUetDelivery(uint32_t bytes, bool duplicate)
    {
        (duplicate ? m_duplicate : m_delivered) += bytes;
    }
    void RecordRxPacket(const JakiroPktMeta& meta);

    /**
     * Flush current time window into throughput sample vector.
     */
    void SampleThroughputWindow(uint64_t nowNs, uint64_t windowNs);

    JakiroVnicStats& Stats()
    {
        return m_stats;
    }

    const JakiroVnicStats& Stats() const
    {
        return m_stats;
    }

    const std::vector<JakiroThroughputSample>& GetThroughputSamples() const
    {
        return m_samples;
    }

  private:
    alignas(64) DhtbMeter m_dhtbMeter{};
    std::unique_ptr<RcftTable> m_rcft;
    JakiroVnicConfig m_cfg;
    JakiroVnicStats m_stats{};

    // Optional TX Hardware Shaper state (1/1024 Byte fixed-point)
    int64_t m_txShaperTokensScaled{0};
    int64_t m_txShaperBurstScaled{0};
    uint64_t m_txShaperLastNs{0};

    // Windowed byte accumulators for time-series throughput curves
    uint64_t m_winRoceTxBytes{0};
    uint64_t m_winRoceRxBytes{0};
    uint64_t m_delivered{}, m_trimWire{}, m_duplicate{};
    uint64_t m_winTcpTxBytes{0};
    uint64_t m_winTcpRxBytes{0};
    std::vector<JakiroThroughputSample> m_samples;
};

} // namespace ns3

#endif // JAKIRO_VNIC_H
