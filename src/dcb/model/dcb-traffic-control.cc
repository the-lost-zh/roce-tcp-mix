/*
 * Copyright (c) 2008 INRIA
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License version 2 as
 * published by the Free Software Foundation;
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, write to the Free Software
 * Foundation, Inc., 59 Temple Place, Suite 330, Boston, MA  02111-1307  USA
 *
 * Author: Pavinberg <pavin0702@gmail.com>
 */

#include "dcb-traffic-control.h"

#include "dcb-flow-control-port.h"
#include "dcb-pfc-port.h"
#include "pausable-queue-disc.h"
#include "rocev2-socket.h"
#include "switch-node.h"
#include "ns3/uet-header.h"
#include "ns3/vxlan-header.h"

#include "ns3/address.h"
#include "ns3/boolean.h"
#include "ns3/callback.h"
#include "ns3/channel.h"
#include "ns3/ethernet-header.h"
#include "ns3/fatal-error.h"
#include "ns3/ipv4-header.h"
#include "ns3/ipv4-queue-disc-item.h"
#include "ns3/log-macros-enabled.h"
#include "ns3/nstime.h"
#include "ns3/pfc-frame.h"
#include "ns3/simulator.h"
#include "ns3/socket.h"
#include "ns3/trace-source-accessor.h"
#include "ns3/type-id.h"
#include "ns3/udp-header.h"

#include <algorithm>
#include <cmath>

namespace ns3
{

NS_LOG_COMPONENT_DEFINE("DcbTrafficControl");

NS_OBJECT_ENSURE_REGISTERED(DcbTrafficControl);

TypeId
DcbTrafficControl::GetTypeId(void)
{
    static TypeId tid =
        TypeId("ns3::DcbTrafficControl")
            .SetParent<TrafficControlLayer>()
            .SetGroupName("Dcb")
            .AddConstructor<DcbTrafficControl>()
            // .AddAttribute("FcEnabled",
            //               "Whether flow control is enabled",
            //               BooleanValue(false),
            //               MakeBooleanAccessor(&DcbTrafficControl::m_fcEnabled),
            //               MakeBooleanChecker())
            .AddAttribute("BufferSize",
                          "The size of the buffer",
                          UintegerValue(32 * 1024 * 1024),
                          MakeUintegerAccessor(&DcbTrafficControl::SetBufferSize),
                          MakeUintegerChecker<uint32_t>())
            .AddAttribute("EnableTrim",
                          "Enable UE 1.1 switch hardware Packet Trimming",
                          BooleanValue(false),
                          MakeBooleanAccessor(&DcbTrafficControl::m_enableTrim),
                          MakeBooleanChecker())
            .AddAttribute("TrimThreshBytes",
                          "Egress queue byte threshold to trigger Packet Trimming (0 = MMU overflow only)",
                          UintegerValue(0),
                          MakeUintegerAccessor(&DcbTrafficControl::m_trimThreshBytes),
                          MakeUintegerChecker<uint32_t>())
            .AddAttribute("TrimHighPriority",
                          "High priority traffic class (TC_high) for trimmed headers",
                          UintegerValue(7),
                          MakeUintegerAccessor(&DcbTrafficControl::m_trimHighPriority),
                          MakeUintegerChecker<uint8_t>())
            .AddAttribute("EnableCsig",
                          "Enable UE 1.1 CSIG max(Delay) in-band hop queueing delay telemetry",
                          BooleanValue(false),
                          MakeBooleanAccessor(&DcbTrafficControl::m_enableCsig),
                          MakeBooleanChecker())
            .AddAttribute("CsigQuantized",
                          "Quantize CSIG max(Delay) using 5-bit logarithmic buckets",
                          BooleanValue(false),
                          MakeBooleanAccessor(&DcbTrafficControl::m_csigQuantized),
                          MakeBooleanChecker())
            .AddTraceSource("BufferOverflow",
                            "Trace source indicating buffer overflow",
                            MakeTraceSourceAccessor(&DcbTrafficControl::m_bufferOverflowTrace),
                            "ns3::Packet::TracedCallback");
    ;
    return tid;
}

TypeId
DcbTrafficControl::GetInstanceTypeId(void) const
{
    return GetTypeId();
}

DcbTrafficControl::DcbTrafficControl()
    : TrafficControlLayer()
{
    NS_LOG_FUNCTION(this);
}

DcbTrafficControl::~DcbTrafficControl()
{
    NS_LOG_FUNCTION(this);
}

void
DcbTrafficControl::SetRootQueueDiscOnDevice(Ptr<NetDevice> device, Ptr<QueueDisc> qDisc)
{
    NS_LOG_FUNCTION(this << device << qDisc);

    Ptr<DcbNetDevice> dcbNetDevice = DynamicCast<DcbNetDevice>(device);
    NS_ABORT_MSG_IF(dcbNetDevice == nullptr, "DcbTrafficControl requires DcbNetDevice");
    Ptr<PausableQueueDisc> pausableQueueDisc = DynamicCast<PausableQueueDisc>(qDisc);
    NS_ABORT_MSG_IF(pausableQueueDisc == nullptr, "DcbTrafficControl requires PausableQueueDisc");
    dcbNetDevice->SetQueueDisc(pausableQueueDisc);
    
    TrafficControlLayer::SetRootQueueDiscOnDevice(device, qDisc);
}

void
DcbTrafficControl::RegisterDeviceNumber(const uint32_t num)
{
    NS_LOG_FUNCTION(this << num);
    m_buffer.RegisterPortNumber(num);
}

void
DcbTrafficControl::SetBufferSize(uint32_t bytes)
{
    NS_LOG_FUNCTION(this << bytes);

    m_buffer.SetBufferSpace(bytes);
}

void
DcbTrafficControl::Receive(Ptr<NetDevice> device,
                           Ptr<const Packet> packet,
                           uint16_t protocol,
                           const Address& from,
                           const Address& to,
                           NetDevice::PacketType packetType)
{
    NS_LOG_FUNCTION(this << device << packet << protocol << from << to << packetType);
    Ipv4Header ipv4Header;
    packet->PeekHeader(ipv4Header);
    // Add priority to packet tag
    uint8_t priority = PeekPriorityOfPacket(packet);
    CoSTag cosTag;
    cosTag.SetCoS(priority);
    packet->AddPacketTag(cosTag); // CoSTag is removed in EgressProcess

    // Add from-index to packet tag
    uint32_t index = device->GetIfIndex();
    DeviceIndexTag tag(index);
    packet->AddPacketTag(tag); // egress will read the index from tag to decrement counter

    // UE 1.1 §4.2.9.3: SOP ingress timestamping for switch-local CSIG max(Delay)
    UetSwitchMetaTag forward;
    if (m_enableCsig && packet->PeekPacketTag(forward))
    {
        CsigIngressTimeTag tsTag(static_cast<uint64_t>(Simulator::Now().GetNanoSeconds()));
        packet->AddPacketTag(tsTag);
    }

    bool found = false;

    for (auto i = m_handlers.rbegin(); i != m_handlers.rend(); i++)
    {
        if (!i->device || (i->device == device))
        {
            if (i->protocol == 0 || i->protocol == protocol)
            {
                NS_LOG_DEBUG("Found handler for packet " << packet << ", protocol " << protocol
                                                         << " and NetDevice " << device
                                                         << ". Send packet up");
                i->handler(device, packet, protocol, from, to, packetType);
                found = true;
                break; // XXX only using routing-accelerate handler. This may cause problem like not
                       // forwarding ARP packets.
            }
        }
    }

    NS_ABORT_MSG_IF(!found,
                    "Handler for protocol " << packet << " and device " << device
                                            << " not found. It isn't forwarded up; it dies here.");
}

void
DcbTrafficControl::Send(Ptr<NetDevice> device, Ptr<QueueDiscItem> item)
{
    Ptr<Packet> pkt = item->GetPacket();
    // Get inDev's priority and index from tag
    DeviceIndexTag devTag;
    pkt->PeekPacketTag(devTag);
    CoSTag cosTag;
    pkt->PeekPacketTag(cosTag);

    uint32_t inPortIndex = devTag.GetIndex();
    uint8_t inQueuePriority = cosTag.GetCoS();

    // Get outDev's priority and index from tag
    uint32_t outPortIndex = device->GetIfIndex();
    uint8_t outQueuePriority = inQueuePriority;

    Ptr<Ipv4QueueDiscItem> ipv4Item = DynamicCast<Ipv4QueueDiscItem>(item);
    UetSwitchMetaTag forwardData;
    const bool isUetData = pkt->PeekPacketTag(forwardData);
    if (m_disableLastHopUetEcn && isUetData && IsLastHopToHost(device))
    {
        forwardData.suppressEcn = true;
        pkt->ReplacePacketTag(forwardData);
    }
    const bool canTrim = m_enableTrim && isUetData;
    bool shouldTrimEarly = false;
    uint8_t trimPrio = m_trimHighPriority;
    if (canTrim && ipv4Item != nullptr)
    {
        const uint8_t dscp = static_cast<uint8_t>(ipv4Item->GetHeader().GetTos() >> 2);
        if (UetHeader::IsDscpTrimmable(dscp))
        {
            Ptr<DcbNetDevice> dcbDev = DynamicCast<DcbNetDevice>(device);
            uint32_t maxQueues = m_buffer.GetPort(outPortIndex).GetFCMmuQueueSize();
            if (dcbDev != nullptr && dcbDev->GetQueueDisc() != nullptr)
            {
                maxQueues = std::min<uint32_t>(maxQueues,
                                               dcbDev->GetQueueDisc()->GetNQueueDiscClasses());
                if (m_trimThreshBytes > 0)
                {
                    uint32_t curQBytes =
                        dcbDev->GetQueueDisc()->GetInnerQueueSize(outQueuePriority).GetValue();
                    if (curQBytes >= m_trimThreshBytes)
                    {
                        shouldTrimEarly = true;
                    }
                }
            }
            if (maxQueues > 0 && trimPrio >= maxQueues)
            {
                trimPrio = static_cast<uint8_t>(maxQueues - 1);
            }
        }
    }

    auto performTrim = [&](Ptr<Ipv4QueueDiscItem> origItem) -> Ptr<Ipv4QueueDiscItem> {
        const uint32_t origSize = origItem->GetPacket()->GetSize();
        const bool lastHop = IsLastHopToHost(device);
        Ptr<Ipv4QueueDiscItem> trimmedItem = TryTrimPacket(origItem, trimPrio, lastHop);
        if (trimmedItem == nullptr)
        {
            return nullptr;
        }
        const uint32_t trimmedSize = trimmedItem->GetPacket()->GetSize();
        CoSTag newCos;
        newCos.SetCoS(trimPrio);
        trimmedItem->GetPacket()->ReplacePacketTag(newCos);
        inQueuePriority = trimPrio;
        outQueuePriority = trimPrio;
        ++m_trimPkts;
        if (origSize > trimmedSize)
        {
            m_trimSavedBytes += (origSize - trimmedSize);
        }
        return trimmedItem;
    };

    if (shouldTrimEarly)
    {
        Ptr<Ipv4QueueDiscItem> trimmedItem = performTrim(ipv4Item);
        if (trimmedItem != nullptr)
        {
            item = trimmedItem;
            pkt = item->GetPacket();
        }
    }

    // Check enqueue admission
    bool success = m_buffer.InPacketProcess(inPortIndex,
                                            inQueuePriority,
                                            outPortIndex,
                                            outQueuePriority,
                                            pkt->GetSize());
    if (!success && canTrim && !shouldTrimEarly && ipv4Item != nullptr &&
        UetHeader::IsDscpTrimmable(static_cast<uint8_t>(ipv4Item->GetHeader().GetTos() >> 2)))
    {
        Ptr<Ipv4QueueDiscItem> trimmedItem = performTrim(ipv4Item);
        if (trimmedItem != nullptr)
        {
            item = trimmedItem;
            pkt = item->GetPacket();
            success = m_buffer.InPacketProcess(inPortIndex,
                                               inQueuePriority,
                                               outPortIndex,
                                               outQueuePriority,
                                               pkt->GetSize());
        }
    }
    if (!success)
    {
        ++m_mmuDropPkts;
        m_mmuDropBytes += pkt->GetSize();
        auto& entry = m_mmuDropByPortPrio[{outPortIndex, outQueuePriority}];
        ++entry.first;
        entry.second += pkt->GetSize();
        m_bufferOverflowTrace(pkt->Copy());
        return;
    }
    const PortInfo& port = m_buffer.GetPort(inPortIndex);
    if (port.FcEnabled())
    {
        // run flow control ingress process
        port.GetFC()->IngressProcess(device, item);
    }

    TrafficControlLayer::Send(device, item);
}

void
DcbTrafficControl::EgressProcess(uint32_t outPort, uint32_t priority, Ptr<Packet> packet)
{
    NS_LOG_FUNCTION(this << outPort << priority << packet);
    DeviceIndexTag devTag;
    packet->RemovePacketTag(devTag); // egress will remove the tag
    uint32_t inPortIndex = devTag.GetIndex();

    CoSTag cosTag;
    packet->RemovePacketTag(cosTag);
    uint32_t inQueuePriority = cosTag.GetCoS();

    m_buffer.OutPacketProcess(inPortIndex, inQueuePriority, outPort, priority, packet->GetSize());

    // Read-only observation of the first forwarding decision, no per-flow switch state.
    UetSwitchMetaTag data;
    if (packet->PeekPacketTag(data) && !data.firstEgress)
    {
        data.firstEgress = outPort + 1;
        packet->ReplacePacketTag(data);
    }
    // UE 1.1 §4.2.9.3: SOP egress timestamping -> max(Delay) CSIG update
    // UE 1.1 §4.2.4.1.8: Freeze CSIG once a packet has been trimmed.
    if (m_enableCsig)
    {
        CsigIngressTimeTag tsTag;
        if (packet->RemovePacketTag(tsTag))
        {
            UetSwitchMetaTag csigMeta;
            if (packet->PeekPacketTag(csigMeta) && !csigMeta.IsTrimmed())
            {
                uint64_t nowNs = static_cast<uint64_t>(Simulator::Now().GetNanoSeconds());
                uint64_t rawDelay = (nowNs >= tsTag.GetIngressTimeNs())
                                        ? (nowNs - tsTag.GetIngressTimeNs())
                                        : 0ULL;
                uint32_t hopDelayNs =
                    (rawDelay > UINT32_MAX) ? UINT32_MAX : static_cast<uint32_t>(rawDelay);
                uint32_t csigValNs = UetCsigCodec::ApplyMode(hopDelayNs, m_csigQuantized);
                UpdateInbandCsig(packet, csigValNs);
                ++m_csigMarkedPkts;
                if (csigValNs > m_csigMaxDelayNs)
                {
                    m_csigMaxDelayNs = csigValNs;
                }
            }
        }
    }

    // Refine read-only diagnostic tag to distinguish core vs last-hop switch ECN
    Ptr<Node> node = GetObject<Node>();
    if (node != nullptr && outPort < node->GetNDevices())
    {
        UetEcnDiagTag ecnDiag;
        if (packet->PeekPacketTag(ecnDiag) && ecnDiag.IsMarkedThisHop())
        {
            ecnDiag.SetMarkedThisHop(false);
            if (IsLastHopToHost(node->GetDevice(outPort)))
            {
                ecnDiag.SetMarkedByLastHopSwitchEcn(true);
            }
            else
            {
                ecnDiag.SetMarkedBySwitchEcn(true);
            }
            packet->ReplacePacketTag(ecnDiag);
        }
    }

    // Call the packet out pipeline of the ingress port
    PortInfo& port = m_buffer.GetPort(outPort);
    port.CallFCPacketOutPipeline(inPortIndex, priority, packet);
    if (port.FcEnabled())
    {
        port.GetFC()->EgressProcess(packet);
    }
}

bool
DcbTrafficControl::IsLastHopToHost(Ptr<NetDevice> outDevice) const
{
    if (outDevice == nullptr)
    {
        return false;
    }
    Ptr<Channel> ch = outDevice->GetChannel();
    if (ch == nullptr)
    {
        return false;
    }
    for (std::size_t i = 0; i < ch->GetNDevices(); ++i)
    {
        Ptr<NetDevice> peerDev = ch->GetDevice(i);
        if (peerDev != nullptr && peerDev != outDevice)
        {
            Ptr<Node> peerNode = peerDev->GetNode();
            if (peerNode != nullptr && DynamicCast<SwitchNode>(peerNode) == nullptr)
            {
                return true;
            }
        }
    }
    return false;
}

Ptr<Ipv4QueueDiscItem>
DcbTrafficControl::TryTrimPacket(Ptr<Ipv4QueueDiscItem> ipv4Item,
                                 uint8_t trimPrio,
                                 bool isLastHop) const
{
    Ptr<Packet> origPkt = ipv4Item->GetPacket();
    const uint32_t pktSize = origPkt->GetSize();
    if (pktSize <= 8u + UetHeader::SERIALIZED_SIZE)
    {
        return nullptr;
    }

    // Determine exact minimum header length to keep so all protocol headers + UetHeader survive
    UdpHeader outerUdp;
    origPkt->PeekHeader(outerUdp);
    uint32_t keepBytes = 8u + UetHeader::SERIALIZED_SIZE;
    if (outerUdp.GetDestinationPort() == VxlanHeader::UDP_DST_PORT)
    {
        // Outer UDP(8) + VXLAN(8) + Inner Eth(14) + Inner IPv4(20) + Inner UDP(8) + UetHeader(44)
        keepBytes = 8u + 8u + 14u + 20u + 8u + UetHeader::SERIALIZED_SIZE;
    }
    if (pktSize <= keepBytes)
    {
        return nullptr;
    }

    Ptr<Packet> trimmedPkt = origPkt->Copy();
    trimmedPkt->RemoveAtEnd(pktSize - keepBytes);

    UetSwitchMetaTag metaTag;
    trimmedPkt->PeekPacketTag(metaTag);
    metaTag.SetTrimmed(isLastHop);
    trimmedPkt->ReplacePacketTag(metaTag);

    Ipv4Header newIpHdr = ipv4Item->GetHeader();
    // UE 1.1 §4.1: Outer IPv4 total length must reflect the trimmed packet length.
    // UdpHeader is intentionally untouched so original UDP length is preserved (§4.1.3).
    newIpHdr.SetPayloadSize(keepBytes);
    uint8_t ecnBits = static_cast<uint8_t>(newIpHdr.GetTos() & 0x03u);
    uint8_t trimmedDscp = UetHeader::MakeTrimmedDscp(trimPrio, isLastHop);
    newIpHdr.SetTos(static_cast<uint8_t>((trimmedDscp << 2) | ecnBits));

    return Create<Ipv4QueueDiscItem>(trimmedPkt,
                                     ipv4Item->GetAddress(),
                                     ipv4Item->GetProtocol(),
                                     newIpHdr);
}

void
DcbTrafficControl::UpdateInbandCsig(Ptr<Packet> l4Packet, uint32_t hopDelayNs) const
{
    UetSwitchMetaTag metaTag;
    // Only untrimmed DATA carries mutable forward CSIG context.
    // Never touch reflected ACK/NACK or freeze-violate already-trimmed packets (UE 1.1 §4.2.4.1.8).
    if (!l4Packet->PeekPacketTag(metaTag) || metaTag.IsTrimmed())
    {
        return;
    }
    metaTag.UpdateMaxDelayNs(hopDelayNs, m_csigQuantized);
    l4Packet->ReplacePacketTag(metaTag);

    // Also update serialized in-band UetHeader::csigDelayNs when UET header is present
    if (l4Packet->GetSize() < 8u + UetHeader::SERIALIZED_SIZE)
    {
        return;
    }
    UdpHeader outerUdp;
    l4Packet->PeekHeader(outerUdp);
    if (outerUdp.GetDestinationPort() == UetHeader::UET_UDP_PORT)
    {
        l4Packet->RemoveHeader(outerUdp);
        UetHeader uetHdr;
        l4Packet->RemoveHeader(uetHdr);
        if (uetHdr.GetPacketType() == UetHeader::DATA &&
            (!uetHdr.HasFlag(UetHeader::FLAG_CSIG_VALID) || hopDelayNs > uetHdr.GetCsigDelayNs()))
        {
            uetHdr.SetCsigDelayNs(hopDelayNs, m_csigQuantized);
        }
        l4Packet->AddHeader(uetHdr);
        l4Packet->AddHeader(outerUdp);
    }
    else if (outerUdp.GetDestinationPort() == VxlanHeader::UDP_DST_PORT &&
             l4Packet->GetSize() >= 58u + UetHeader::SERIALIZED_SIZE)
    {
        l4Packet->RemoveHeader(outerUdp);
        VxlanHeader vxlanHdr;
        l4Packet->RemoveHeader(vxlanHdr);
        EthernetHeader innerEth(false);
        l4Packet->RemoveHeader(innerEth);
        Ipv4Header innerIp;
        l4Packet->RemoveHeader(innerIp);
        if (innerIp.GetProtocol() == 17u)
        {
            UdpHeader innerUdp;
            l4Packet->RemoveHeader(innerUdp);
            if (innerUdp.GetDestinationPort() == UetHeader::UET_UDP_PORT)
            {
                UetHeader uetHdr;
                l4Packet->RemoveHeader(uetHdr);
                if (uetHdr.GetPacketType() == UetHeader::DATA &&
            (!uetHdr.HasFlag(UetHeader::FLAG_CSIG_VALID) ||
                    hopDelayNs > uetHdr.GetCsigDelayNs()))
                {
                    uetHdr.SetCsigDelayNs(hopDelayNs, m_csigQuantized);
                }
                l4Packet->AddHeader(uetHdr);
            }
            l4Packet->AddHeader(innerUdp);
        }
        l4Packet->AddHeader(innerIp);
        l4Packet->AddHeader(innerEth);
        l4Packet->AddHeader(vxlanHdr);
        l4Packet->AddHeader(outerUdp);
    }
}

void
DcbTrafficControl::InstallFCToPort(uint32_t portIdx,
                                   Ptr<DcbFlowControlPort> fc,
                                   std::vector<ns3::Ptr<ns3::DcbFlowControlMmuQueue>> fcMmuQueues)
{
    NS_LOG_FUNCTION(this << portIdx);
    m_buffer.GetPort(portIdx).SetFC(fc, fcMmuQueues);
    m_buffer.SetPortFcMmuBufferCallback(portIdx);

    // Set egress callback to other ports.
    // When we enable FC on one port, it means that other ports may do something when
    // sending out the packet.
    // For example, if we config PFC on port 0, than ports other than 0 should check
    // whether port 0 has to send RESUME frame when sending out a packet.
    PortInfo::FCPacketOutCb cb = MakeCallback(&DcbFlowControlPort::PacketOutCallbackProcess, fc);
    for (auto& port : m_buffer.GetPorts())
    {
        port.AddPacketOutCallback(portIdx, cb);
    }
}

// static
uint8_t
DcbTrafficControl::PeekPriorityOfPacket(const Ptr<const Packet> packet)
{
    Ipv4Header ipv4Header;
    packet->PeekHeader(ipv4Header);
    UetSwitchMetaTag data;
    auto priority = RoCEv2Socket::IpTos2Priority(ipv4Header.GetTos());
    return packet->PeekPacketTag(data) ? (priority & 7u) : priority;
}

DcbTrafficControl::PortInfo::PortInfo()
    : m_fcEnabled(false),
      m_fc(nullptr)
{
}

void
DcbTrafficControl::PortInfo::AddPacketOutCallback(uint32_t fromIdx, FCPacketOutCb cb)
{
    NS_LOG_FUNCTION(this);
    m_fcPacketOutPipeline.emplace_back(fromIdx, cb);
}

void
DcbTrafficControl::PortInfo::CallFCPacketOutPipeline(uint32_t fromIdx,
                                                     uint8_t priority,
                                                     Ptr<Packet> packet)
{
    NS_LOG_FUNCTION(this << packet);

    // Check all handler and call the one with the same ingress port
    for (const auto& handler : m_fcPacketOutPipeline)
    {
        if (handler.first == fromIdx)
        {
            const FCPacketOutCb& cb = handler.second;
            cb(priority, packet);
        }
    }
}

DcbTrafficControl::Buffer::Buffer()
    : m_totalSize(32 * 1024 * 1024),
      m_totalSharedSize(0),
      m_hasCalSharedSize(false)
{
}

void
DcbTrafficControl::Buffer::SetBufferSpace(uint32_t bytes)
{
    NS_LOG_FUNCTION(this << bytes);

    m_totalSize = bytes;
}

void
DcbTrafficControl::Buffer::RegisterPortNumber(const uint32_t num)
{
    NS_LOG_FUNCTION(this << num);

    m_ports.resize(num);
}

bool
DcbTrafficControl::Buffer::InPacketProcess(uint32_t inPortIndex,
                                           uint32_t inQueuePriority,
                                           uint32_t outPortIndex,
                                           uint32_t outQueuePriority,
                                           uint32_t packetSize)
{
    Ptr<DcbFlowControlMmuQueue> inQueue = m_ports[inPortIndex].GetFCMmuQueue(inQueuePriority);
    Ptr<DcbFlowControlMmuQueue> outQueue = m_ports[outPortIndex].GetFCMmuQueue(outQueuePriority);
    bool success =
        inQueue->CheckIngressAdmission(packetSize) && outQueue->CheckEgressAdmission(packetSize);
    if (success)
    {
        inQueue->IngressIncrement(packetSize);
        outQueue->EgressIncrement(packetSize);
        return true;
    }
    // std::cout << Simulator::Now().GetPicoSeconds() << " Buffer overflow, packet drop." << std::endl;
    NS_LOG_DEBUG (Simulator::Now().GetPicoSeconds() << " Buffer overflow, packet drop.");
    return false; // buffer overflow
}

void
DcbTrafficControl::Buffer::OutPacketProcess(uint32_t inPortIndex,
                                            uint32_t inQueuePriority,
                                            uint32_t outPortIndex,
                                            uint32_t outQueuePriority,
                                            uint32_t packetSize)
{
    Ptr<DcbFlowControlMmuQueue> inQueue = m_ports[inPortIndex].GetFCMmuQueue(inQueuePriority);
    Ptr<DcbFlowControlMmuQueue> outQueue = m_ports[outPortIndex].GetFCMmuQueue(outQueuePriority);
    inQueue->IngressDecrement(packetSize);
    outQueue->EgressDecrement(packetSize);
}

// inline DcbTrafficControl::PortInfo&
// DcbTrafficControl::Buffer::GetPort(uint32_t portIndex)
// {
//     return m_ports[portIndex];
// }

// std::vector<DcbTrafficControl::PortInfo>&
// DcbTrafficControl::Buffer::GetPorts()
// {
//     return m_ports;
// }

uint32_t
DcbTrafficControl::Buffer::GetSharedSize()
{
    if (!m_hasCalSharedSize)
    {
        uint32_t size = m_totalSize;
        for (uint32_t i = 1; i < m_ports.size(); i++) // 0 is LoopbackNetDev
        {
            for (uint32_t j = 0; j < m_ports[i].GetFCMmuQueueSize(); j++)
            {
                uint32_t exclusiveSize = m_ports[i].GetFCMmuQueue(j)->GetExclusiveBufferSize();
                NS_ASSERT_MSG(exclusiveSize <= size,
                              "Exclusive buffer size is larger than total size");
                size -= exclusiveSize;
            }
        }
        m_totalSharedSize = size;
        m_hasCalSharedSize = true;
    }
    return m_totalSharedSize;
}

uint32_t
DcbTrafficControl::Buffer::GetSharedUsed()
{
    uint32_t sum = 0;
    for (uint32_t i = 1; i < m_ports.size(); i++) // 0 is LoopbackNetDev
    {
        for (uint32_t j = 0; j < m_ports[i].GetFCMmuQueueSize(); j++)
        {
            sum += m_ports[i].GetFCMmuQueue(j)->GetExclusiveSharedBufferUsed();
        }
    }
    return sum;
}

void
DcbTrafficControl::Buffer::SetPortFcMmuBufferCallback(uint32_t portIndex)
{
    const auto& port = m_ports[portIndex];
    for (uint32_t i = 0; i < port.GetFCMmuQueueSize(); i++)
    {
        Ptr<DcbFlowControlMmuQueue> queue = port.GetFCMmuQueue(i);
        queue->SetBufferCallback(MakeCallback(&DcbTrafficControl::Buffer::GetSharedSize, this),
                                 MakeCallback(&DcbTrafficControl::Buffer::GetSharedUsed, this));
    }
}

/** Tags implementation **/

DeviceIndexTag::DeviceIndexTag(uint32_t index)
    : m_index(index)
{
}

void
DeviceIndexTag::SetIndex(uint32_t index)
{
    m_index = index;
}

uint32_t
DeviceIndexTag::GetIndex() const
{
    return m_index;
}

TypeId
DeviceIndexTag::GetTypeId()
{
    static TypeId tid = TypeId("ns3::DevIndexTag")
                            .SetParent<Tag>()
                            .SetGroupName("Dcb")
                            .AddConstructor<DeviceIndexTag>();
    return tid;
}

TypeId
DeviceIndexTag::GetInstanceTypeId() const
{
    return GetTypeId();
}

uint32_t
DeviceIndexTag::GetSerializedSize() const
{
    return sizeof(uint32_t);
}

void
DeviceIndexTag::Serialize(TagBuffer i) const
{
    i.WriteU32(m_index);
}

void
DeviceIndexTag::Deserialize(TagBuffer i)
{
    m_index = i.ReadU32();
}

void
DeviceIndexTag::Print(std::ostream& os) const
{
    os << "Device = " << m_index;
}

CoSTag::CoSTag(uint8_t cos)
    : m_cos(cos)
{
}

void
CoSTag::SetCoS(uint8_t cos)
{
    m_cos = cos;
}

uint8_t
CoSTag::GetCoS() const
{
    return m_cos;
}

TypeId
CoSTag::GetTypeId()
{
    static TypeId tid =
        TypeId("ns3::CoSTag").SetParent<Tag>().SetGroupName("Dcb").AddConstructor<CoSTag>();
    return tid;
}

TypeId
CoSTag::GetInstanceTypeId() const
{
    return GetTypeId();
}

uint32_t
CoSTag::GetSerializedSize() const
{
    return sizeof(uint8_t);
}

void
CoSTag::Serialize(TagBuffer i) const
{
    i.WriteU8(m_cos);
}

void
CoSTag::Deserialize(TagBuffer i)
{
    m_cos = i.ReadU8();
}

void
CoSTag::Print(std::ostream& os) const
{
    os << "Device = " << m_cos;
}

} // namespace ns3
