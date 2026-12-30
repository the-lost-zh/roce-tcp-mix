/*
 * ByteDance Jakiro (SIGCOMM '25) - Host Unified vSwitch Datapath (Figure 2b)
 */

#include "jakiro-traffic-control.h"
#include "rocev2-l4-protocol.h"
#include "rocev2-socket.h"

#include "ns3/ethernet-header.h"
#include "ns3/ipv4-header.h"
#include "ns3/ipv4-l3-protocol.h"
#include "ns3/ipv4-queue-disc-item.h"
#include "ns3/jakiro-micro-tracer.h"
#include "ns3/log.h"

#include <cstdio>
#include "ns3/node.h"
#include "ns3/simulator.h"
#include "ns3/socket.h"
#include "ns3/udp-header.h"
#include "ns3/uet-header.h"
#include "ns3/vxlan-header.h"

namespace ns3
{

NS_LOG_COMPONENT_DEFINE("JakiroTrafficControl");
NS_OBJECT_ENSURE_REGISTERED(JakiroTrafficControl);

TypeId
JakiroTrafficControl::GetTypeId()
{
    static TypeId tid = TypeId("ns3::JakiroTrafficControl")
                            .SetParent<TrafficControlLayer>()
                            .SetGroupName("Dcb")
                            .AddConstructor<JakiroTrafficControl>();
    return tid;
}

TypeId
JakiroTrafficControl::GetInstanceTypeId() const
{
    return GetTypeId();
}

JakiroTrafficControl::JakiroTrafficControl()
    : TrafficControlLayer()
{
}

JakiroTrafficControl::~JakiroTrafficControl() = default;

void
JakiroTrafficControl::DoDispose()
{
    if (m_sampleEvent.IsRunning())
    {
        m_sampleEvent.Cancel();
    }
    if (m_rcftScanEvent.IsRunning())
    {
        m_rcftScanEvent.Cancel();
    }
    for (auto& qSt : m_vnicRxQueues)
    {
        if (qSt.drainEvent.IsRunning())
        {
            qSt.drainEvent.Cancel();
        }
        qSt.fifo.clear();
    }
    m_vnicRxQueues.clear();
    m_vnics.clear();
    m_vipToVnicIdx.clear();
    TrafficControlLayer::DoDispose();
}

uint32_t
JakiroTrafficControl::GetFlatMegaflowEntryCount() const
{
    return m_flatTable.ValidOffloadedSize(Simulator::Now().GetNanoSeconds());
}

void
JakiroTrafficControl::SetConfigFlags(const JakiroConfigFlags& flags)
{
    m_flags = flags;
    for (auto& vnic : m_vnics)
    {
        vnic->SetRcTracking(flags.enabled && (flags.enableM3Rcft || m_qpcCacheModel.IsEnabled()));
    }
}

uint16_t
JakiroTrafficControl::AddVnic(const JakiroVnicConfig& cfg)
{
    uint16_t idx = static_cast<uint16_t>(m_vnics.size());
    JakiroVnicConfig copyCfg = cfg;
    copyCfg.vnicId = idx;
    m_vnics.push_back(std::make_unique<JakiroVnic>(copyCfg, m_flags.enabled && (m_flags.enableM3Rcft || m_qpcCacheModel.IsEnabled())));
    m_vnicRxQueues.emplace_back();
    m_vipToVnicIdx[copyCfg.vip.Get()] = idx;
    return idx;
}

JakiroVnic*
JakiroTrafficControl::GetVnic(uint16_t vnicId)
{
    if (vnicId >= m_vnics.size())
    {
        return nullptr;
    }
    return m_vnics[vnicId].get();
}

const JakiroVnic*
JakiroTrafficControl::GetVnic(uint16_t vnicId) const
{
    if (vnicId >= m_vnics.size())
    {
        return nullptr;
    }
    return m_vnics[vnicId].get();
}

JakiroVnic*
JakiroTrafficControl::FindVnicByVip(uint32_t vipU32)
{
    auto it = m_vipToVnicIdx.find(vipU32);
    if (it != m_vipToVnicIdx.end())
    {
        return m_vnics[it->second].get();
    }
    return m_vnics.empty() ? nullptr : m_vnics[0].get();
}

void
JakiroTrafficControl::StartThroughputSampling(Time interval, Time stopTime)
{
    if (interval <= Time(0))
    {
        return;
    }
    m_samplingEnabled = true;
    m_lastSampleNs = Simulator::Now().GetNanoSeconds();
    m_sampleInterval = interval;
    m_sampleStopTime = stopTime;
    if (m_sampleEvent.IsRunning())
    {
        m_sampleEvent.Cancel();
    }
    m_sampleEvent = Simulator::Schedule(m_sampleInterval, &JakiroTrafficControl::DoSampleTick, this);
}

void
JakiroTrafficControl::FlushThroughputSamples()
{
    const uint64_t nowNs = Simulator::Now().GetNanoSeconds();
    if (!m_samplingEnabled || nowNs <= m_lastSampleNs)
    {
        return;
    }
    const uint64_t winNs = nowNs - m_lastSampleNs;
    m_lastSampleNs = nowNs;
    for (auto& vnic : m_vnics)
    {
        vnic->SampleThroughputWindow(nowNs, winNs);
    }
}

void
JakiroTrafficControl::DoSampleTick()
{
    FlushThroughputSamples();
    if (m_sampleStopTime == Time(0) || Simulator::Now() + m_sampleInterval <= m_sampleStopTime)
    {
        m_sampleEvent =
            Simulator::Schedule(m_sampleInterval, &JakiroTrafficControl::DoSampleTick, this);
    }
}

void
JakiroTrafficControl::StartRcftAgingScanner(Time scanInterval, Time stopTime)
{
    if (scanInterval <= Time(0))
    {
        return;
    }
    m_rcftScanInterval = scanInterval;
    m_rcftScanStopTime = stopTime;
    if (m_rcftScanEvent.IsRunning())
    {
        m_rcftScanEvent.Cancel();
    }
    m_rcftScanEvent =
        Simulator::Schedule(m_rcftScanInterval, &JakiroTrafficControl::DoRcftScanTick, this);
}

void
JakiroTrafficControl::DoRcftScanTick()
{
    const uint64_t nowNs = Simulator::Now().GetNanoSeconds();
    uint64_t totalEvicted = 0;
    for (auto& vnic : m_vnics)
    {
        totalEvicted += vnic->EvictExpiredRcft(nowNs, m_flags.enableM3Rcft);
    }
    if (totalEvicted > 0 && m_qpcCacheModel.IsEnabled())
    {
        RefreshQpcCacheScale();
    }
    if (m_rcftScanStopTime == Time(0) ||
        Simulator::Now() + m_rcftScanInterval <= m_rcftScanStopTime)
    {
        m_rcftScanEvent =
            Simulator::Schedule(m_rcftScanInterval, &JakiroTrafficControl::DoRcftScanTick, this);
    }
}

void
JakiroTrafficControl::ConfigureQpcCacheModel(bool enabled,
                                             uint32_t cacheThresholdQps,
                                             double alphaThrash)
{
    m_qpcCacheModel.Configure(enabled, cacheThresholdQps, alphaThrash);
    for (auto& vnic : m_vnics)
    {
        vnic->SetRcTracking(m_flags.enabled && (m_flags.enableM3Rcft || m_qpcCacheModel.IsEnabled()));
    }
}

uint32_t
JakiroTrafficControl::GetTotalHostActiveRcQps() const
{
    uint32_t sum = 0;
    for (const auto& vnic : m_vnics)
    {
        sum += vnic->GetActiveRcQpCount();
    }
    return sum;
}

void
JakiroTrafficControl::RefreshQpcCacheScale()
{
    if (!m_qpcCacheModel.IsEnabled())
    {
        return;
    }
    Ptr<Node> nd = GetNode();
    if (!nd)
    {
        return;
    }
    Ptr<RoCEv2L4Protocol> rProto = nd->GetObject<RoCEv2L4Protocol>();
    if (rProto)
    {
        double factor = m_qpcCacheModel.ComputeThroughputFactor(GetTotalHostActiveRcQps());
        rProto->SetQpcThroughputScale(factor);
    }
}

void
JakiroTrafficControl::NotifyRoceTxDrop(Ptr<NetDevice> device,
                                       const JakiroPktMeta& meta,
                                       const Ipv4Header& innerIp)
{
    if (meta.isUet || meta.streamClass != JakiroStreamClass::ROCEV2 || !device)
    {
        return;
    }
    Ptr<Node> nd = GetNode();
    if (!nd)
    {
        return;
    }
    Ptr<RoCEv2L4Protocol> rProto = nd->GetObject<RoCEv2L4Protocol>();
    if (!rProto)
    {
        return;
    }
    uint32_t devIdx = device->GetIfIndex();
    uint32_t prio = RoCEv2Socket::IpTos2Priority(innerIp.GetTos());
    if (rProto->CheckCouldSend(devIdx, prio))
    {
        Simulator::ScheduleNow(&RoCEv2L4Protocol::NotifyCouldSend, rProto, devIdx, prio);
    }
}

void
JakiroTrafficControl::UpdateVnicBandwidthAndWeights(uint16_t vnicId,
                                                    uint64_t bwCeilingBps,
                                                    double roceWeight,
                                                    double tcpWeight)
{
    JakiroVnic* vnic = GetVnic(vnicId);
    if (vnic)
    {
        vnic->UpdateBandwidthAndWeights(bwCeilingBps, roceWeight, tcpWeight);
    }
}

void
JakiroTrafficControl::UpdateVnicTxShaper(uint16_t vnicId, uint64_t txShaperBps)
{
    JakiroVnic* vnic = GetVnic(vnicId);
    if (vnic)
    {
        vnic->SetTxShaperBps(txShaperBps);
    }
}

void
JakiroTrafficControl::ConfigureM4Offload(JakiroOffloadMode mode,
                                         uint64_t upcallSlowPathBps,
                                         uint64_t upcallPerFlowDelayNs)
{
    m_offloadMode = mode;
    m_flatTable.ConfigureSlowPath(upcallSlowPathBps, upcallPerFlowDelayNs);
}

void
JakiroTrafficControl::UpsertSgRule(SgRule rule, bool triggerSync)
{
    m_sgRules.UpsertRule(rule);
    if (!triggerSync)
    {
        return;
    }
    const uint64_t nowNs = Simulator::Now().GetNanoSeconds();
    if (m_offloadMode == JakiroOffloadMode::SEQUENTIAL_PROACTIVE)
    {
        m_nftTable.ProactiveRefresh(m_sgRules);
    }
    else
    {
        m_flatTable.TriggerFullUpcall(nowNs);
    }
}

void
JakiroTrafficControl::RemoveSgRule(uint32_t ruleId, bool triggerSync)
{
    bool changed = m_sgRules.RemoveRule(ruleId);
    if (!changed || !triggerSync)
    {
        return;
    }
    const uint64_t nowNs = Simulator::Now().GetNanoSeconds();
    if (m_offloadMode == JakiroOffloadMode::SEQUENTIAL_PROACTIVE)
    {
        m_nftTable.ProactiveRefresh(m_sgRules);
    }
    else
    {
        m_flatTable.TriggerFullUpcall(nowNs);
    }
}

bool
JakiroTrafficControl::CheckM4SecurityPipeline(const JakiroPktMeta& meta,
                                              uint8_t dir,
                                              JakiroVnic* vnic,
                                              uint64_t nowNs,
                                              M4EvalCounters* outEval)
{
    M4EvalCounters c{};
    if (m_offloadMode == JakiroOffloadMode::SEQUENTIAL_PROACTIVE)
    {
        c = m_nftTable.ProcessPacket(meta, dir, m_sgRules);
    }
    else
    {
        c = m_flatTable.ProcessPacket(meta, dir, m_sgRules, nowNs);
    }
    if (outEval)
    {
        *outEval = c;
    }

    if (vnic)
    {
        JakiroVnicStats& st = vnic->Stats();
        if (c.fastPathHit)
        {
            st.nftHits++;
        }
        if (c.fastPathMiss)
        {
            st.nftMisses++;
        }
        if (c.upcalled)
        {
            st.upcallPkts++;
        }
        if (c.upcallDropped)
        {
            st.upcallDrops++;
            return false;
        }
        if (!c.allow)
        {
            st.sgDropPkts++;
            return false;
        }
        st.sgAllowPkts++;
    }
    return c.allow;
}

void
JakiroTrafficControl::Send(Ptr<NetDevice> device, Ptr<QueueDiscItem> item)
{
    if (!m_flags.enabled ||
        (!m_flags.enableM1Vxlan && !m_flags.enableM2Dhtb && !m_flags.enableM3Rcft &&
         !m_flags.enableM4SgNft && !m_qpcCacheModel.IsEnabled()))
    {
        TrafficControlLayer::Send(device, item);
        return;
    }

    Ptr<Ipv4QueueDiscItem> ipv4Item = DynamicCast<Ipv4QueueDiscItem>(item);
    if (!ipv4Item)
    {
        TrafficControlLayer::Send(device, item);
        return;
    }

    Ipv4Header innerIp = ipv4Item->GetHeader();
    Ptr<Packet> l4Pkt = ipv4Item->GetPacket();

    JakiroPktMeta meta;
    if (!JakiroParser::ParseTx(innerIp, l4Pkt, meta))
    {
        TrafficControlLayer::Send(device, item);
        return;
    }

    JakiroVnic* srcVnic = FindVnicByVip(meta.srcVip);
    if (srcVnic)
    {
        meta.vnicId = srcVnic->GetVnicId();
        meta.vni = srcVnic->GetVni();
    }

    const uint64_t nowNs = Simulator::Now().GetNanoSeconds();
    const bool traceOn = JakiroMicroTracer::IsEnabled();
    const uint32_t nodeId = (traceOn && GetNode()) ? GetNode()->GetId() : 0u;
    const uint32_t seqOrPsn = traceOn ? JakiroMicroTracer::ExtractSeqOrPsn(meta, l4Pkt, 0) : 0u;
    const uint8_t txPrio = traceOn ? (RoCEv2Socket::IpTos2Priority(innerIp.GetTos()) & (meta.isUet ? 7u : 63u)) : 0u;

    // M4 TX Pipeline Stage (1): Security Group / ① NFT (or FlatMegaflow) lookup
    if (m_flags.enableM4SgNft)
    {
        M4EvalCounters eval{};
        bool m4Pass = CheckM4SecurityPipeline(meta, 0, srcVnic, nowNs, traceOn ? &eval : nullptr);
        if (traceOn)
        {
            const char* tblState =
                (m_offloadMode == JakiroOffloadMode::SEQUENTIAL_PROACTIVE)
                    ? (eval.fastPathHit ? "NFT_HIT" : "NFT_MISS")
                    : (eval.upcalled ? "FLAT_UPCALL" : (eval.fastPathHit ? "FLAT_HIT" : "FLAT_MISS"));
            const char* act =
                m4Pass ? "ALLOW" : (eval.upcallDropped ? "DROP_UPCALL" : "DROP_SG");
            JakiroMicroTracer::RecordHostStage(nowNs,
                                               nodeId,
                                               "TX_M4_SG_NFT",
                                               meta,
                                               seqOrPsn,
                                               meta.wireBytes,
                                               meta.outerEcn,
                                               meta.innerEcn,
                                               tblState,
                                               act,
                                               l4Pkt);
        }
        if (!m4Pass)
        {
            NotifyRoceTxDrop(device, meta, innerIp);
            return;
        }
    }

    // Optional RNIC TX Hardware Shaper check (§2.3, §4.2)
    uint32_t estWireBytes = meta.wireBytes + (m_flags.enableM1Vxlan ? 50u : 0u);
    if (srcVnic && !srcVnic->CheckTxShaper(estWireBytes, nowNs))
    {
        if (traceOn)
        {
            JakiroMicroTracer::RecordHostStage(nowNs,
                                               nodeId,
                                               "TX_SHAPER",
                                               meta,
                                               seqOrPsn,
                                               estWireBytes,
                                               meta.outerEcn,
                                               meta.innerEcn,
                                               "TX_SHAPER_TB",
                                               "DROP_SHAPER");
        }
        NotifyRoceTxDrop(device, meta, innerIp);
        return;
    }

    // M3 TX Pipeline Stage (2): RCFT lookup & RC QP quota check (prior to add ECT & VLT)
    if ((m_flags.enableM3Rcft || m_qpcCacheModel.IsEnabled()) &&
        meta.streamClass == JakiroStreamClass::ROCEV2 && meta.isRcRoce && srcVnic)
    {
        RcftResult rRes = srcVnic->CheckRcft(meta, 0, m_flags.enableM3Rcft, nowNs);
        if (traceOn)
        {
            char rcftSlotBuf[40]{};
            if (m_flags.enableM3Rcft)
            {
                std::snprintf(rcftSlotBuf,
                              sizeof(rcftSlotBuf),
                              "RCFT_%u/%u",
                              srcVnic->GetActiveRcQpCount(),
                              srcVnic->GetRcQpQuota());
            }
            else
            {
                std::snprintf(rcftSlotBuf,
                              sizeof(rcftSlotBuf),
                              "QPC_OBS_%u",
                              srcVnic->GetActiveRcQpCount());
            }
            const char* rAct = (rRes == RcftResult::HIT)
                                   ? "HIT"
                                   : ((rRes == RcftResult::MISS_INSERTED) ? "MISS_INSERT"
                                                                          : "DROP_QUOTA");
            JakiroMicroTracer::RecordHostStage(nowNs,
                                               nodeId,
                                               "TX_M3_RCFT",
                                               meta,
                                               seqOrPsn,
                                               meta.wireBytes,
                                               meta.outerEcn,
                                               meta.innerEcn,
                                               rcftSlotBuf,
                                               rAct,
                                               l4Pkt);
        }
        if (rRes == RcftResult::QUOTA_DROP)
        {
            NotifyRoceTxDrop(device, meta, innerIp);
            return;
        }
        if (rRes == RcftResult::MISS_INSERTED && m_qpcCacheModel.IsEnabled())
        {
            RefreshQpcCacheScale();
        }
    }

    // M1 TX Pipeline: Step (4) add ECT + Step (3) VLT lookup & VXLAN Encapsulation
    if (m_flags.enableM1Vxlan)
    {
        bool ectMarked = JakiroParser::AddOuterEct(innerIp, meta);
        if (ectMarked && srcVnic)
        {
            srcVnic->Stats().outerEctMarkedPkts++;
        }
        if (traceOn)
        {
            char qBuf[24]{};
            std::snprintf(qBuf, sizeof(qBuf), "Q_PRIO%u", static_cast<uint32_t>(txPrio));
            JakiroMicroTracer::RecordHostStage(nowNs,
                                               nodeId,
                                               "TX_M1_ECT_ADD",
                                               meta,
                                               seqOrPsn,
                                               meta.wireBytes,
                                               meta.outerEcn,
                                               meta.innerEcn,
                                               qBuf,
                                               ectMarked ? "MARK_ECT" : "KEEP_ECN",
                                               l4Pkt);
        }

        const VltRecord* vlt = m_vltTable.Lookup(meta.dstVip);
        if (!vlt)
        {
            if (srcVnic)
            {
                srcVnic->Stats().vltMisses++;
            }
            if (traceOn)
            {
                JakiroMicroTracer::RecordHostStage(nowNs,
                                                   nodeId,
                                                   "TX_M1_VXLAN_ENCAP",
                                                   meta,
                                                   seqOrPsn,
                                                   meta.wireBytes,
                                                   meta.outerEcn,
                                                   meta.innerEcn,
                                                   "VLT_MISS",
                                                   "DROP_VLT_MISS");
            }
            NotifyRoceTxDrop(device, meta, innerIp);
            return;
        }
        if (srcVnic)
        {
            srcVnic->Stats().vltHits++;
        }

        Ptr<Packet> encapPkt = l4Pkt->Copy();
        if (Node::ChecksumEnabled())
        {
            innerIp.EnableChecksum();
        }
        encapPkt->AddHeader(innerIp);

        EthernetHeader innerEth(false);
        Mac48Address dstMac;
        dstMac.CopyFrom(vlt->dstMac);
        innerEth.SetDestination(dstMac);
        innerEth.SetSource(srcVnic ? srcVnic->GetInnerMac()
                                   : Mac48Address("00:00:00:00:00:01"));
        innerEth.SetLengthType(JakiroParser::ETH_P_IPV4);
        encapPkt->AddHeader(innerEth);

        VxlanHeader vxlanHdr;
        vxlanHdr.SetFlags(VxlanHeader::FLAG_I_BIT);
        vxlanHdr.SetVni(vlt->vni);
        encapPkt->AddHeader(vxlanHdr);

        UdpHeader outerUdp;
        outerUdp.SetSourcePort(JakiroParser::ComputeVxlanUdpSrcPort(meta));
        outerUdp.SetDestinationPort(VxlanHeader::UDP_DST_PORT);
        if (Node::ChecksumEnabled())
        {
            outerUdp.EnableChecksums();
            outerUdp.InitializeChecksum(m_hostPip,
                                        Ipv4Address(vlt->hostPip),
                                        JakiroParser::IP_PROTO_UDP);
        }
        encapPkt->AddHeader(outerUdp);

        Ipv4Header outerIp;
        outerIp.SetSource(m_hostPip);
        outerIp.SetDestination(Ipv4Address(vlt->hostPip));
        outerIp.SetProtocol(JakiroParser::IP_PROTO_UDP);
        outerIp.SetTtl(innerIp.GetTtl() > 0 ? innerIp.GetTtl() : 64);
        outerIp.SetPayloadSize(encapPkt->GetSize());
        outerIp.SetDontFragment();
        uint8_t outerTos = static_cast<uint8_t>((innerIp.GetTos() & 0xFCu) | (meta.outerEcn & 0x03u));
        outerIp.SetTos(outerTos);
        if (Node::ChecksumEnabled())
        {
            outerIp.EnableChecksum();
        }

        meta.isVxlan = true;
        meta.vni = vlt->vni;
        meta.outerSrcPip = m_hostPip.Get();
        meta.outerDstPip = vlt->hostPip;
        meta.wireBytes = 14u + outerIp.GetSerializedSize() + encapPkt->GetSize();

        if (srcVnic)
        {
            srcVnic->Stats().vxlanEncapPkts++;
            srcVnic->RecordTxPacket(meta);
        }
        if (traceOn)
        {
            char vniQBuf[40]{};
            std::snprintf(vniQBuf,
                          sizeof(vniQBuf),
                          "VNI%u_PRIO%u",
                          meta.vni,
                          static_cast<uint32_t>(txPrio));
            JakiroMicroTracer::RecordHostStage(nowNs,
                                               nodeId,
                                               "TX_M1_VXLAN_ENCAP",
                                               meta,
                                               seqOrPsn,
                                               meta.wireBytes,
                                               meta.outerEcn,
                                               meta.innerEcn,
                                               vniQBuf,
                                               "ENCAP_SEND",
                                               l4Pkt);
        }

        Ptr<Ipv4QueueDiscItem> outerItem = Create<Ipv4QueueDiscItem>(encapPkt,
                                                                     ipv4Item->GetAddress(),
                                                                     JakiroParser::ETH_P_IPV4,
                                                                     outerIp);
        TrafficControlLayer::Send(device, outerItem);
        return;
    }

    // Bare IPv4 path (M1 disabled, other Jakiro modules enabled)
    if (srcVnic)
    {
        srcVnic->RecordTxPacket(meta);
    }
    if (traceOn)
    {
        char qBuf[24]{};
        std::snprintf(qBuf, sizeof(qBuf), "Q_PRIO%u", static_cast<uint32_t>(txPrio));
        JakiroMicroTracer::RecordHostStage(nowNs,
                                           nodeId,
                                           "TX_BARE_SEND",
                                           meta,
                                           seqOrPsn,
                                           meta.wireBytes,
                                           meta.outerEcn,
                                           meta.innerEcn,
                                           qBuf,
                                           "BARE_SEND");
    }
    TrafficControlLayer::Send(device, item);
}

void
JakiroTrafficControl::Receive(Ptr<NetDevice> device,
                              Ptr<const Packet> p,
                              uint16_t protocol,
                              const Address& from,
                              const Address& to,
                              NetDevice::PacketType packetType)
{
    if (!m_flags.enabled ||
        (!m_flags.enableM1Vxlan && !m_flags.enableM2Dhtb && !m_flags.enableM3Rcft &&
         !m_flags.enableM4SgNft && !m_qpcCacheModel.IsEnabled()))
    {
        TrafficControlLayer::Receive(device, p, protocol, from, to, packetType);
        return;
    }

    if (protocol != JakiroParser::ETH_P_IPV4)
    {
        TrafficControlLayer::Receive(device, p, protocol, from, to, packetType);
        return;
    }

    JakiroPktMeta meta;
    uint32_t innerIpOffset = 0;
    if (!JakiroParser::ParseRx(p, m_flags.enableM1Vxlan, meta, innerIpOffset))
    {
        TrafficControlLayer::Receive(device, p, protocol, from, to, packetType);
        return;
    }

    JakiroVnic* dstVnic = FindVnicByVip(meta.dstVip);
    if (dstVnic)
    {
        meta.vnicId = dstVnic->GetVnicId();
        if (meta.isVxlan && meta.vni != dstVnic->GetVni())
        {
            // Strict VNI tenant isolation check when explicit VNI is configured
            bool vniMatched = false;
            for (const auto& cand : m_vnics)
            {
                if (cand->GetVipU32() == meta.dstVip && cand->GetVni() == meta.vni)
                {
                    dstVnic = cand.get();
                    meta.vnicId = dstVnic->GetVnicId();
                    vniMatched = true;
                    break;
                }
            }
            if (!vniMatched && m_vipToVnicIdx.find(meta.dstVip) != m_vipToVnicIdx.end())
            {
                // Mismatched VNI for a known tenant VIP -> drop
                if (JakiroMicroTracer::IsEnabled())
                {
                    const uint32_t nodeId = GetNode() ? GetNode()->GetId() : 0u;
                    JakiroMicroTracer::RecordHostStage(Simulator::Now().GetNanoSeconds(),
                                                       nodeId,
                                                       "RX_M1_VXLAN_DECAP",
                                                       meta,
                                                       meta.psn,
                                                       meta.wireBytes,
                                                       meta.outerEcn,
                                                       meta.innerEcn,
                                                       "VNI_MISMATCH",
                                                       "DROP_VNI_MISMATCH");
                }
                return;
            }
        }
    }

    Ptr<Packet> workPkt = p->Copy();
    if (meta.isVxlan && innerIpOffset > 0)
    {
        workPkt->RemoveAtStart(innerIpOffset);
        if (dstVnic)
        {
            dstVnic->Stats().vxlanDecapPkts++;
        }
    }

    Ipv4Header innerIp;
    if (Node::ChecksumEnabled())
    {
        innerIp.EnableChecksum();
    }
    workPkt->RemoveHeader(innerIp);
    bool innerIpModified = false;

    const uint64_t nowNs = Simulator::Now().GetNanoSeconds();
    const bool traceOn = JakiroMicroTracer::IsEnabled();
    const uint32_t nodeId = (traceOn && GetNode()) ? GetNode()->GetId() : 0u;
    const uint32_t seqOrPsn = traceOn ? JakiroMicroTracer::ExtractSeqOrPsn(meta, workPkt, 0) : 0u;
    const uint8_t rxPrio = traceOn ? (RoCEv2Socket::IpTos2Priority(innerIp.GetTos()) & (meta.isUet ? 7u : 63u)) : 0u;

    if (traceOn && meta.isVxlan)
    {
        char vniBuf[32]{};
        std::snprintf(vniBuf, sizeof(vniBuf), "VNI%u", meta.vni);
        JakiroMicroTracer::RecordHostStage(nowNs,
                                           nodeId,
                                           "RX_M1_VXLAN_DECAP",
                                           meta,
                                           seqOrPsn,
                                           meta.wireBytes,
                                           meta.outerEcn,
                                           meta.innerEcn,
                                           vniBuf,
                                           "DECAP_OK",
                                           workPkt);
    }

    // M4 RX Pipeline Stage (1): Security Group / ① NFT (or FlatMegaflow) lookup after VXLAN Decap
    if (m_flags.enableM4SgNft)
    {
        M4EvalCounters eval{};
        bool m4Pass = CheckM4SecurityPipeline(meta, 1, dstVnic, nowNs, traceOn ? &eval : nullptr);
        if (traceOn)
        {
            const char* tblState =
                (m_offloadMode == JakiroOffloadMode::SEQUENTIAL_PROACTIVE)
                    ? (eval.fastPathHit ? "NFT_HIT" : "NFT_MISS")
                    : (eval.upcalled ? "FLAT_UPCALL" : (eval.fastPathHit ? "FLAT_HIT" : "FLAT_MISS"));
            const char* act =
                m4Pass ? "ALLOW" : (eval.upcallDropped ? "DROP_UPCALL" : "DROP_SG");
            JakiroMicroTracer::RecordHostStage(nowNs,
                                               nodeId,
                                               "RX_M4_SG_NFT",
                                               meta,
                                               seqOrPsn,
                                               meta.wireBytes,
                                               meta.outerEcn,
                                               meta.innerEcn,
                                               tblState,
                                               act,
                                               workPkt);
        }
        if (!m4Pass)
        {
            return;
        }
    }

    // M3 RX Pipeline Stage (2): RCFT lookup & RC QP quota check (prior to ECN inherit & DHTB)
    if ((m_flags.enableM3Rcft || m_qpcCacheModel.IsEnabled()) &&
        meta.streamClass == JakiroStreamClass::ROCEV2 && meta.isRcRoce && dstVnic)
    {
        RcftResult rRes = dstVnic->CheckRcft(meta, 1, m_flags.enableM3Rcft, nowNs);
        if (traceOn)
        {
            char rcftSlotBuf[40]{};
            if (m_flags.enableM3Rcft)
            {
                std::snprintf(rcftSlotBuf,
                              sizeof(rcftSlotBuf),
                              "RCFT_%u/%u",
                              dstVnic->GetActiveRcQpCount(),
                              dstVnic->GetRcQpQuota());
            }
            else
            {
                std::snprintf(rcftSlotBuf,
                              sizeof(rcftSlotBuf),
                              "QPC_OBS_%u",
                              dstVnic->GetActiveRcQpCount());
            }
            const char* rAct = (rRes == RcftResult::HIT)
                                   ? "HIT"
                                   : ((rRes == RcftResult::MISS_INSERTED) ? "MISS_INSERT"
                                                                          : "DROP_QUOTA");
            JakiroMicroTracer::RecordHostStage(nowNs,
                                               nodeId,
                                               "RX_M3_RCFT",
                                               meta,
                                               seqOrPsn,
                                               meta.wireBytes,
                                               meta.outerEcn,
                                               meta.innerEcn,
                                               rcftSlotBuf,
                                               rAct,
                                               workPkt);
        }
        if (rRes == RcftResult::QUOTA_DROP)
        {
            return;
        }
        if (rRes == RcftResult::MISS_INSERTED && m_qpcCacheModel.IsEnabled())
        {
            RefreshQpcCacheScale();
        }
    }

    // Step (4') ECN inherit on RX prior to reaching DHTB
    if (meta.isVxlan)
    {
        // Copy all six Trim DSCP bits. Handle ECN separately under RFC 6040.
        if (meta.outerTrimmed)
        {
            const uint8_t innerEcnBits = innerIp.GetTos() & 0x03u;
            innerIp.SetTos(static_cast<uint8_t>((meta.outerDscp << 2) | innerEcnBits));
            innerIpModified = true;
        }
        bool rfc6040Drop = false;
        const bool ecnChanged = JakiroParser::InheritEcnToInner(meta.outerEcn, innerIp, rfc6040Drop);
        if (rfc6040Drop)
        {
            if (dstVnic)
            {
                dstVnic->Stats().rfc6040Drops++;
            }
            if (traceOn)
            {
                JakiroMicroTracer::RecordHostStage(nowNs,
                                                   nodeId,
                                                   "RX_M1_ECN_INHERIT",
                                                   meta,
                                                   seqOrPsn,
                                                   meta.wireBytes,
                                                   meta.outerEcn,
                                                   meta.innerEcn,
                                                   "RFC6040",
                                                   "DROP_RFC6040");
            }
            return;
        }
        if (ecnChanged)
        {
            innerIpModified = true;
            meta.innerEcn = static_cast<uint8_t>(innerIp.GetEcn());
            if (dstVnic)
            {
                dstVnic->Stats().innerEcnInheritedPkts++;
            }
        }
        if (traceOn)
        {
            char vniBuf[32]{};
            std::snprintf(vniBuf, sizeof(vniBuf), "VNI%u", meta.vni);
            JakiroMicroTracer::RecordHostStage(nowNs,
                                               nodeId,
                                               "RX_M1_ECN_INHERIT",
                                               meta,
                                               seqOrPsn,
                                               meta.wireBytes,
                                               meta.outerEcn,
                                               meta.innerEcn,
                                               vniBuf,
                                               !ecnChanged ? "KEEP_INNER_ECN" : (innerIp.GetEcn() == Ipv4Header::ECN_CE ? "INHERIT_CE" : "INHERIT_ECT1"),
                                               workPkt);
        }
    }

    const JakiroRxQueueMode qMode =
        dstVnic ? dstVnic->GetConfig().rxQueueMode : JakiroRxQueueMode::NONE;
    const bool runDhtb =
        m_flags.enableM2Dhtb && dstVnic &&
        (qMode == JakiroRxQueueMode::NONE || qMode == JakiroRxQueueMode::DHTB_SHARED_SHAPER);

    // M2 RX Pipeline Stage (5): 3-node DHTB / STB weighted QoS metering
    if (runDhtb)
    {
        TbTagColor leafColor = TbTagColor::GREEN;
        TbTagColor rootColor = TbTagColor::GREEN;
        DhtbDecision qosDec = dstVnic->MeterRxPacket(meta,
                                                     nowNs,
                                                     traceOn ? &leafColor : nullptr,
                                                     traceOn ? &rootColor : nullptr, m_flags.markUetEcn);
        if (qosDec == DhtbDecision::DROP)
        {
            if (traceOn)
            {
                std::string colorTag =
                    JakiroMicroTracer::FormatDhtbColors(dstVnic->GetDhtbMeter().GetMode(),
                                                        meta,
                                                        leafColor,
                                                        rootColor);
                JakiroMicroTracer::RecordHostStage(nowNs,
                                                   nodeId,
                                                   "RX_M2_DHTB",
                                                   meta,
                                                   seqOrPsn,
                                                   meta.wireBytes,
                                                   meta.outerEcn,
                                                   meta.innerEcn,
                                                   colorTag,
                                                   "DROP_QOS",
                                                   workPkt);
            }
            return;
        }
        if (qosDec == DhtbDecision::MARK_ECN && (!meta.isUet || m_flags.markUetEcn))
        {
            innerIp.SetEcn(Ipv4Header::ECN_CE);
            innerIpModified = true;
            meta.innerEcn = static_cast<uint8_t>(Ipv4Header::ECN_CE);
            if (meta.isUet)
            {
                // Read-only ground-truth diagnostic tag (never read by UET CC/LB decisions)
                UetEcnDiagTag ecnDiag;
                workPkt->PeekPacketTag(ecnDiag);
                ecnDiag.SetMarkedByLocalDhtbEcn(true);
                workPkt->ReplacePacketTag(ecnDiag);
            }
        }
        if (traceOn)
        {
            std::string colorTag =
                JakiroMicroTracer::FormatDhtbColors(dstVnic->GetDhtbMeter().GetMode(),
                                                    meta,
                                                    leafColor,
                                                    rootColor);
            JakiroMicroTracer::RecordHostStage(nowNs,
                                               nodeId,
                                               "RX_M2_DHTB",
                                               meta,
                                               seqOrPsn,
                                               meta.wireBytes,
                                               meta.outerEcn,
                                               meta.innerEcn,
                                               colorTag,
                                               (qosDec == DhtbDecision::MARK_ECN) ? "MARK_INNER_CE"
                                                                                  : "PASS",
                                               workPkt);
        }
    }

    // Optional per-vNIC shared RX buffer queue (TCP + RDMA sharing 1 FIFO queue)
    const bool isPureCnp =
        (meta.streamClass == JakiroStreamClass::ROCEV2 && meta.bthOpcode == 0x80);
    if (dstVnic && qMode != JakiroRxQueueMode::NONE && !isPureCnp &&
        (meta.streamClass == JakiroStreamClass::ROCEV2 ||
         meta.streamClass == JakiroStreamClass::TCP))
    {
        const uint64_t ceilBps = dstVnic->GetBwCeilingBps();
        if (ceilBps == 0)
        {
            dstVnic->Stats().qosDropPkts++;
            if (meta.streamClass == JakiroStreamClass::ROCEV2)
            {
                dstVnic->Stats().rxQueueDropRocePkts++;
            }
            else
            {
                dstVnic->Stats().rxQueueDropTcpPkts++;
            }
            return;
        }

        VnicRxShaperState& qSt = m_vnicRxQueues[dstVnic->GetVnicId()];
        const uint64_t inflightBytes =
            (nowNs < qSt.nextFreeNs)
                ? static_cast<uint64_t>(
                      (static_cast<unsigned __int128>(qSt.nextFreeNs - nowNs) * ceilBps) /
                      8000000000ULL)
                : 0ULL;
        const uint64_t totalBacklogBytes = qSt.queuedBytes + inflightBytes;
        const uint64_t maxBytes = dstVnic->GetConfig().rxQueueMaxBytes;
        const uint64_t ecnBytes = dstVnic->GetConfig().rxQueueEcnBytes;

        // Dual-threshold shared FIFO: drop TCP early at ecnBytes, reserve upper buffer for RoCEv2
        if (qMode == JakiroRxQueueMode::SHARED_DUAL_THRESH &&
            meta.streamClass == JakiroStreamClass::TCP &&
            totalBacklogBytes + meta.wireBytes > ecnBytes)
        {
            dstVnic->Stats().qosDropPkts++;
            dstVnic->Stats().rxQueueDropTcpPkts++;
            return;
        }

        // Physical shared buffer capacity tail-drop
        if (qSt.queuedBytes + meta.wireBytes > maxBytes)
        {
            dstVnic->Stats().qosDropPkts++;
            if (meta.streamClass == JakiroStreamClass::ROCEV2)
            {
                dstVnic->Stats().rxQueueDropRocePkts++;
            }
            else
            {
                dstVnic->Stats().rxQueueDropTcpPkts++;
            }
            return;
        }

        // ECN marking on shared buffer occupancy threshold
        if ((qMode == JakiroRxQueueMode::SHARED_ECN_FIFO ||
             qMode == JakiroRxQueueMode::SHARED_DUAL_THRESH) &&
            totalBacklogBytes >= ecnBytes)
        {
            if (meta.streamClass == JakiroStreamClass::ROCEV2 ||
                innerIp.GetEcn() != Ipv4Header::ECN_NotECT)
            {
                innerIp.SetEcn(Ipv4Header::ECN_CE);
                innerIpModified = true;
                meta.innerEcn = static_cast<uint8_t>(Ipv4Header::ECN_CE);
                dstVnic->Stats().qosEcnMarkPkts++;
                dstVnic->Stats().rxQueueEcnMarkPkts++;
            }
        }

        Ptr<Packet> qTraceL4Copy = traceOn ? workPkt->Copy() : nullptr;
        if (innerIpModified && Node::ChecksumEnabled())
        {
            innerIp.EnableChecksum();
        }
        workPkt->AddHeader(innerIp);

        const uint64_t serviceNs = std::max<uint64_t>(
            1ULL,
            static_cast<uint64_t>(
                (static_cast<unsigned __int128>(meta.wireBytes) * 8000000000ULL + ceilBps - 1) /
                ceilBps));

        dstVnic->Stats().rxQueueEnqPkts++;
        if (qSt.fifo.empty() && nowNs >= qSt.nextFreeNs)
        {
            // Cut-through immediate delivery when shaper channel is idle
            qSt.nextFreeNs = nowNs + serviceNs;
            if (meta.streamClass == JakiroStreamClass::ROCEV2)
            {
                dstVnic->Stats().rxQueueRoceDeliveredPkts++;
            }
            else
            {
                dstVnic->Stats().rxQueueTcpDeliveredPkts++;
            }
            dstVnic->RecordRxPacket(meta);
            if (traceOn)
            {
                char qBuf[24]{};
                std::snprintf(qBuf, sizeof(qBuf), "Q_PRIO%u", static_cast<uint32_t>(rxPrio));
                JakiroMicroTracer::RecordHostStage(nowNs,
                                                   nodeId,
                                                   "RX_DELIVER",
                                                   meta,
                                                   seqOrPsn,
                                                   14u + workPkt->GetSize(),
                                                   meta.outerEcn,
                                                   meta.innerEcn,
                                                   qBuf,
                                                   "DELIVER_L3",
                                                   qTraceL4Copy);
            }
            TrafficControlLayer::Receive(device,
                                         workPkt,
                                         JakiroParser::ETH_P_IPV4,
                                         from,
                                         to,
                                         NetDevice::PACKET_HOST);
            return;
        }

        QueuedRxPacket qItem;
        qItem.device = device;
        qItem.workPkt = workPkt;
        qItem.traceL4Copy = qTraceL4Copy;
        qItem.meta = meta;
        qItem.seqOrPsn = seqOrPsn;
        qItem.rxPrio = rxPrio;
        qItem.from = from;
        qItem.to = to;
        qItem.enqueueNs = nowNs;
        qSt.fifo.push_back(std::move(qItem));
        qSt.queuedBytes += meta.wireBytes;
        dstVnic->Stats().rxQueuePeakBytes =
            std::max(dstVnic->Stats().rxQueuePeakBytes, qSt.queuedBytes + inflightBytes);

        if (!qSt.drainEvent.IsRunning())
        {
            const uint64_t waitNs = (qSt.nextFreeNs > nowNs) ? (qSt.nextFreeNs - nowNs) : 0ULL;
            qSt.drainEvent = Simulator::Schedule(NanoSeconds(waitNs),
                                                 &JakiroTrafficControl::DrainVnicRxQueue,
                                                 this,
                                                 dstVnic->GetVnicId());
        }
        return;
    }

    Ptr<Packet> traceL4Copy = traceOn ? workPkt->Copy() : nullptr;
    if (innerIpModified && Node::ChecksumEnabled())
    {
        innerIp.EnableChecksum();
    }
    workPkt->AddHeader(innerIp);

    if (dstVnic)
    {
        dstVnic->RecordRxPacket(meta);
    }
    if (traceOn)
    {
        char qBuf[24]{};
        std::snprintf(qBuf, sizeof(qBuf), "Q_PRIO%u", static_cast<uint32_t>(rxPrio));
        JakiroMicroTracer::RecordHostStage(nowNs,
                                           nodeId,
                                           "RX_DELIVER",
                                           meta,
                                           seqOrPsn,
                                           14u + workPkt->GetSize(),
                                           meta.outerEcn,
                                           meta.innerEcn,
                                           qBuf,
                                           "DELIVER_L3",
                                           traceL4Copy);
    }

    TrafficControlLayer::Receive(device,
                                 workPkt,
                                 JakiroParser::ETH_P_IPV4,
                                 from,
                                 to,
                                 NetDevice::PACKET_HOST);
}

void
JakiroTrafficControl::DrainVnicRxQueue(uint16_t vnicId)
{
    if (vnicId >= m_vnics.size() || vnicId >= m_vnicRxQueues.size())
    {
        return;
    }
    JakiroVnic* dstVnic = m_vnics[vnicId].get();
    VnicRxShaperState& qSt = m_vnicRxQueues[vnicId];
    if (qSt.fifo.empty())
    {
        return;
    }

    const uint64_t ceilBps = dstVnic->GetBwCeilingBps();
    if (ceilBps == 0)
    {
        while (!qSt.fifo.empty())
        {
            const QueuedRxPacket& dropItem = qSt.fifo.front();
            dstVnic->Stats().qosDropPkts++;
            if (dropItem.meta.streamClass == JakiroStreamClass::ROCEV2)
            {
                dstVnic->Stats().rxQueueDropRocePkts++;
            }
            else
            {
                dstVnic->Stats().rxQueueDropTcpPkts++;
            }
            qSt.fifo.pop_front();
        }
        qSt.queuedBytes = 0;
        return;
    }

    QueuedRxPacket item = std::move(qSt.fifo.front());
    qSt.fifo.pop_front();
    qSt.queuedBytes = (qSt.queuedBytes >= item.meta.wireBytes)
                          ? (qSt.queuedBytes - item.meta.wireBytes)
                          : 0ULL;

    const uint64_t nowNs = Simulator::Now().GetNanoSeconds();
    const uint64_t qDelayNs = (nowNs >= item.enqueueNs) ? (nowNs - item.enqueueNs) : 0ULL;
    if (item.meta.streamClass == JakiroStreamClass::ROCEV2)
    {
        dstVnic->Stats().rxQueueRoceDeliveredPkts++;
        dstVnic->Stats().rxQueueRoceDelaySumNs += qDelayNs;
        dstVnic->Stats().rxQueueRoceMaxDelayNs =
            std::max(dstVnic->Stats().rxQueueRoceMaxDelayNs, qDelayNs);
    }
    else if (item.meta.streamClass == JakiroStreamClass::TCP)
    {
        dstVnic->Stats().rxQueueTcpDeliveredPkts++;
        dstVnic->Stats().rxQueueTcpDelaySumNs += qDelayNs;
    }

    dstVnic->RecordRxPacket(item.meta);
    if (JakiroMicroTracer::IsEnabled())
    {
        const uint32_t nodeId = GetNode() ? GetNode()->GetId() : 0;
        char qBuf[24]{};
        std::snprintf(qBuf, sizeof(qBuf), "Q_PRIO%u", static_cast<uint32_t>(item.rxPrio));
        JakiroMicroTracer::RecordHostStage(nowNs,
                                           nodeId,
                                           "RX_DELIVER",
                                           item.meta,
                                           item.seqOrPsn,
                                           14u + item.workPkt->GetSize(),
                                           item.meta.outerEcn,
                                           item.meta.innerEcn,
                                           qBuf,
                                           "DELIVER_L3",
                                           item.traceL4Copy);
    }

    const uint64_t serviceNs = std::max<uint64_t>(
        1ULL,
        static_cast<uint64_t>(
            (static_cast<unsigned __int128>(item.meta.wireBytes) * 8000000000ULL + ceilBps - 1) /
            ceilBps));
    qSt.nextFreeNs = nowNs + serviceNs;
    if (!qSt.fifo.empty())
    {
        qSt.drainEvent = Simulator::Schedule(NanoSeconds(serviceNs),
                                             &JakiroTrafficControl::DrainVnicRxQueue,
                                             this,
                                             vnicId);
    }

    TrafficControlLayer::Receive(item.device,
                                 item.workPkt,
                                 JakiroParser::ETH_P_IPV4,
                                 item.from,
                                 item.to,
                                 NetDevice::PACKET_HOST);
}

} // namespace ns3
