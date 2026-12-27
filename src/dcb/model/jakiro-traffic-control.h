/*
 * ByteDance Jakiro (SIGCOMM '25) - Host Unified vSwitch Datapath (Figure 2b)
 */

#ifndef JAKIRO_TRAFFIC_CONTROL_H
#define JAKIRO_TRAFFIC_CONTROL_H

#include "jakiro-flow-tables.h"
#include "jakiro-parser.h"
#include "jakiro-pkt-meta.h"
#include "jakiro-rcft-table.h"
#include "jakiro-vnic.h"

#include "ns3/event-id.h"
#include "ns3/ipv4-address.h"
#include "ns3/nstime.h"
#include "ns3/traffic-control-layer.h"

#include <deque>
#include <memory>
#include <unordered_map>
#include <vector>

namespace ns3
{

/**
 * Host-side Jakiro vSwitch datapath sitting between Ipv4L3Protocol and DcbNetDevice.
 * Strictly implements Figure 2(b) TX and RX pipelines with per-module feature flags.
 */
class JakiroTrafficControl : public TrafficControlLayer
{
  public:
    static TypeId GetTypeId();
    TypeId GetInstanceTypeId() const override;

    JakiroTrafficControl();
    ~JakiroTrafficControl() override;

    JakiroTrafficControl(const JakiroTrafficControl&) = delete;
    JakiroTrafficControl& operator=(const JakiroTrafficControl&) = delete;

    void SetConfigFlags(const JakiroConfigFlags& flags);
    const JakiroConfigFlags& GetConfigFlags() const
    {
        return m_flags;
    }

    void SetHostPip(Ipv4Address pip)
    {
        m_hostPip = pip;
    }

    Ipv4Address GetHostPip() const
    {
        return m_hostPip;
    }

    uint16_t AddVnic(const JakiroVnicConfig& cfg);
    JakiroVnic* GetVnic(uint16_t vnicId);
    const JakiroVnic* GetVnic(uint16_t vnicId) const;
    JakiroVnic* FindVnicByVip(uint32_t vipU32);
    const std::vector<std::unique_ptr<JakiroVnic>>& GetVnics() const
    {
        return m_vnics;
    }

    VltTable& GetVltTable()
    {
        return m_vltTable;
    }

    const VltTable& GetVltTable() const
    {
        return m_vltTable;
    }

    void FlushThroughputSamples();
    void StartThroughputSampling(Time interval, Time stopTime);
    void StartRcftAgingScanner(Time scanInterval, Time stopTime);
    void ConfigureQpcCacheModel(bool enabled, uint32_t cacheThresholdQps, double alphaThrash = 0.55);
    bool IsQpcCacheModelEnabled() const
    {
        return m_qpcCacheModel.IsEnabled();
    }
    uint32_t GetTotalHostActiveRcQps() const;
    void UpdateVnicBandwidthAndWeights(uint16_t vnicId,
                                       uint64_t bwCeilingBps,
                                       double roceWeight,
                                       double tcpWeight);
    void UpdateVnicTxShaper(uint16_t vnicId, uint64_t txShaperBps);

    // M4 Security Group / NFT / Offload Synchronization Mode APIs
    void ConfigureM4Offload(JakiroOffloadMode mode,
                            uint64_t upcallSlowPathBps,
                            uint64_t upcallPerFlowDelayNs);
    JakiroOffloadMode GetOffloadMode() const
    {
        return m_offloadMode;
    }
    void UpsertSgRule(SgRule rule, bool triggerSync);
    void RemoveSgRule(uint32_t ruleId, bool triggerSync);
    uint32_t GetNftEntryCount() const
    {
        return m_nftTable.Size();
    }
    uint32_t GetFlatMegaflowEntryCount() const;
    uint32_t GetFlatMegaflowAllocatedCount() const
    {
        return m_flatTable.Size();
    }
    uint32_t GetSgRuleCount() const
    {
        return m_sgRules.Size();
    }

    void Receive(Ptr<NetDevice> device,
                 Ptr<const Packet> p,
                 uint16_t protocol,
                 const Address& from,
                 const Address& to,
                 NetDevice::PacketType packetType) override;

    void Send(Ptr<NetDevice> device, Ptr<QueueDiscItem> item) override;

  protected:
    void DoDispose() override;

  private:
    void DoSampleTick();
    void DoRcftScanTick();
    void RefreshQpcCacheScale();
    void NotifyRoceTxDrop(Ptr<NetDevice> device,
                          const JakiroPktMeta& meta,
                          const Ipv4Header& innerIp);
    bool CheckM4SecurityPipeline(const JakiroPktMeta& meta,
                                 uint8_t dir,
                                 JakiroVnic* vnic,
                                 uint64_t nowNs,
                                 M4EvalCounters* outEval = nullptr);
    void DrainVnicRxQueue(uint16_t vnicId);

    struct QueuedRxPacket
    {
        Ptr<NetDevice> device;
        Ptr<Packet> workPkt;
        Ptr<Packet> traceL4Copy;
        JakiroPktMeta meta{};
        uint32_t seqOrPsn{0};
        uint8_t rxPrio{0};
        Address from;
        Address to;
        uint64_t enqueueNs{0};
    };

    struct VnicRxShaperState
    {
        std::deque<QueuedRxPacket> fifo;
        uint64_t queuedBytes{0};
        uint64_t nextFreeNs{0};
        EventId drainEvent;
    };

    JakiroConfigFlags m_flags{};
    Ipv4Address m_hostPip{"0.0.0.0"};

    std::vector<std::unique_ptr<JakiroVnic>> m_vnics;
    std::vector<VnicRxShaperState> m_vnicRxQueues;
    std::unordered_map<uint32_t, uint16_t> m_vipToVnicIdx;

    VltTable m_vltTable;
    SgRuleList m_sgRules;
    NftTable m_nftTable;
    FlatMegaflowTable m_flatTable;
    JakiroOffloadMode m_offloadMode{JakiroOffloadMode::SEQUENTIAL_PROACTIVE};
    RnicQpcCacheModel m_qpcCacheModel;

    bool m_samplingEnabled{false};
    uint64_t m_lastSampleNs{0};
    Time m_sampleInterval{MilliSeconds(1)};
    Time m_sampleStopTime{Seconds(0)};
    EventId m_sampleEvent;

    Time m_rcftScanInterval{MilliSeconds(1)};
    Time m_rcftScanStopTime{Seconds(0)};
    EventId m_rcftScanEvent;
};

} // namespace ns3

#endif // JAKIRO_TRAFFIC_CONTROL_H
