/* -*- Mode:C++; c-file-style:"gnu"; indent-tabs-mode:nil; -*- */
/*
 * Copyright (c) 2023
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
 * Author: Zhaochen Zhang (zhaochen.zhang@outlook.com)
 */

#include "ns3/applications-module.h"
#include "ns3/core-module.h"
#include "ns3/dcb-module.h"
#include "ns3/error-model.h"
#include "ns3/global-route-manager.h"
#include "ns3/global-value.h"
#include "ns3/internet-module.h"
#include "ns3/ipv4-static-routing-helper.h"
#include "ns3/jakiro-micro-tracer.h"
#include "ns3/json-topology-helper.h"
#include "ns3/json-util-module.h"
#include "ns3/log.h"
#include "ns3/network-module.h"
#include "ns3/nstime.h"
#include "ns3/packet.h"
#include "ns3/point-to-point-helper.h"
#include "ns3/point-to-point-module.h"
#include "ns3/traffic-control-module.h"
#include "ns3/mtp-interface.h"


#include <boost/json.hpp>
#include <fstream>
#include <iostream>
#include <map>
#include <time.h>

using namespace ns3;

NS_LOG_COMPONENT_DEFINE("ScratchSimulator");

/***** Debug Utilities *****/

[[maybe_unused]] static void PhyTxBegin(Ptr<const Packet> pkt,
                                        std::pair<uint32_t, uint32_t> nodeAndPortId);
[[maybe_unused]] static void QdiscEnqueueWithId(Ptr<const QueueDiscItem> item,
                                                std::pair<uint32_t, uint32_t> nodeAndPortId,
                                                uint8_t prio);
[[maybe_unused]] static void PfcSent(std::pair<uint32_t, uint32_t> nodeAndPortId,
                                     uint8_t prio,
                                     bool isPause);
[[maybe_unused]] static void PfcReceived(std::pair<uint32_t, uint32_t> nodeAndPortId,
                                         uint8_t prio,
                                         bool isPause);

uint64_t g_totalPfcPause = 0;

namespace
{

class SelectiveSingleDropErrorModel : public ErrorModel
{
  public:
    static TypeId GetTypeId()
    {
        static TypeId tid = TypeId("ns3::SelectiveSingleDropErrorModel")
                                .SetParent<ErrorModel>()
                                .SetGroupName("Network")
                                .AddConstructor<SelectiveSingleDropErrorModel>();
        return tid;
    }

    SelectiveSingleDropErrorModel() = default;

    void Configure(const std::string& targetKind, uint32_t matchNth, uint32_t rxNodeId)
    {
        m_targetKind = targetKind;
        m_matchNth = (matchNth == 0) ? 1u : matchNth;
        m_rxNodeId = rxNodeId;
        m_seenCount = 0;
        m_dropped = false;
    }

  private:
    bool DoCorrupt(Ptr<Packet> pkt) override
    {
        if (m_dropped || !pkt || pkt->GetSize() <= 34)
        {
            return false;
        }
        Ptr<Packet> tcCopy = pkt->Copy();
        EthernetHeader outerEth;
        tcCopy->RemoveHeader(outerEth);
        if (outerEth.GetLengthType() != JakiroParser::ETH_P_IPV4)
        {
            return false;
        }

        JakiroPktMeta meta{};
        uint32_t innerIpOff = 0;
        if (!JakiroParser::ParseRx(tcCopy, true, meta, innerIpOff))
        {
            return false;
        }

        uint32_t innerIhl = 20u;
        if (tcCopy->GetSize() >= innerIpOff + 1u)
        {
            uint8_t b[64]{};
            if (innerIpOff + 1u <= sizeof(b))
            {
                tcCopy->CopyData(b, innerIpOff + 1u);
                innerIhl = static_cast<uint32_t>(b[innerIpOff] & 0x0Fu) * 4u;
            }
        }
        const uint32_t l4Off = innerIpOff + innerIhl;
        const char* protoLbl = JakiroMicroTracer::ClassifyProtoLabel(meta, tcCopy, l4Off);
        const std::string pStr(protoLbl);

        bool matched = false;
        if (m_targetKind == "roce_data" && pStr == "ROCEV2_RC_DATA")
        {
            matched = true;
        }
        else if (m_targetKind == "tcp_data" && pStr == "TCP_DATA")
        {
            matched = true;
        }
        else if (m_targetKind == "cnp" && pStr == "ROCEV2_CNP")
        {
            matched = true;
        }

        if (!matched)
        {
            return false;
        }

        ++m_seenCount;
        if (m_seenCount != m_matchNth)
        {
            return false;
        }

        m_dropped = true;
        const uint32_t seqOrPsn = JakiroMicroTracer::ExtractSeqOrPsn(meta, tcCopy, l4Off);
        JakiroMicroTracer::RecordCustomEvent(Simulator::Now().GetNanoSeconds(),
                                             m_rxNodeId,
                                             "LINK_DROP_INJECT",
                                             JakiroMicroTracer::FormatFlowId(meta),
                                             protoLbl,
                                             seqOrPsn,
                                             pkt->GetSize(),
                                             meta.outerEcn,
                                             meta.innerEcn,
                                             "INJECTOR_MATCH_" + std::to_string(m_matchNth),
                                             "DROP_SINGLE_PKT");
        std::cout << "[SelectiveSingleDrop] Dropped " << protoLbl << " #" << m_matchNth
                  << " on rxNode=" << m_rxNodeId << " flow="
                  << JakiroMicroTracer::FormatFlowId(meta) << " seq_or_psn=" << seqOrPsn
                  << " at " << Simulator::Now().GetMicroSeconds() << "us" << std::endl;
        return true;
    }

    void DoReset() override
    {
        m_seenCount = 0;
        m_dropped = false;
    }

    std::string m_targetKind;
    uint32_t m_matchNth{1};
    uint32_t m_rxNodeId{0};
    uint32_t m_seenCount{0};
    bool m_dropped{false};
};

static void
TraceTcpCwndChange(uint32_t nodeId, uint32_t oldCwnd, uint32_t newCwnd)
{
    if (oldCwnd == newCwnd)
    {
        return;
    }
    char cwndStr[48]{};
    std::snprintf(cwndStr, sizeof(cwndStr), "CWND_%u->%uB", oldCwnd, newCwnd);
    JakiroMicroTracer::RecordCustomEvent(Simulator::Now().GetNanoSeconds(),
                                         nodeId,
                                         "TCP_CWND_UPDATE",
                                         "host" + std::to_string(nodeId) + "_tcp_sock",
                                         "TCP_STATE",
                                         newCwnd,
                                         0,
                                         0,
                                         0,
                                         cwndStr,
                                         (newCwnd < oldCwnd) ? "CWND_REDUCE" : "CWND_GROW");
}

static void
AttachTransportStateTracers(Ptr<DcTopology> topology)
{
    for (uint32_t nIdx = 0; nIdx < topology->GetNNodes(); ++nIdx)
    {
        if (!topology->IsHost(nIdx))
        {
            continue;
        }
        std::string path =
            "/NodeList/" + std::to_string(nIdx) + "/$ns3::TcpL4Protocol/SocketList/*/CongestionWindow";
        Config::ConnectWithoutContextFailSafe(path, MakeBoundCallback(&TraceTcpCwndChange, nIdx));
    }
}

} // namespace

int
main(int argc, char* argv[])
{
    NS_LOG_UNCOND("ScratchSimulator");

    // Statistics about simulation running time using chrono
    std::chrono::system_clock::time_point tBegin, tEnd;
    tBegin = std::chrono::system_clock::now();

    std::string config_file;
    bool enableMicroTrace = false;
    std::string microTraceFile = "output/jakiro-micro-trace.csv";
    uint64_t microTraceMaxLines = 0;
    bool traceTransportState = false;
    std::string injectDropSpec;

    for (int i = 1; i < argc; ++i)
    {
        std::string arg(argv[i]);
        if (arg == "--enable-micro-trace")
        {
            enableMicroTrace = true;
        }
        else if (arg.rfind("--enable-micro-trace=", 0) == 0)
        {
            enableMicroTrace = true;
            std::string val = arg.substr(std::string("--enable-micro-trace=").size());
            if (val == "0" || val == "false" || val == "off")
            {
                enableMicroTrace = false;
            }
            else if (!val.empty() && val != "1" && val != "true" && val != "on")
            {
                microTraceFile = val;
            }
        }
        else if (arg.rfind("--micro-trace-file=", 0) == 0)
        {
            enableMicroTrace = true;
            microTraceFile = arg.substr(std::string("--micro-trace-file=").size());
        }
        else if (arg == "--micro-trace-file" && i + 1 < argc)
        {
            enableMicroTrace = true;
            microTraceFile = std::string(argv[++i]);
        }
        else if (arg.rfind("--micro-trace-max-lines=", 0) == 0)
        {
            microTraceMaxLines =
                std::stoull(arg.substr(std::string("--micro-trace-max-lines=").size()));
        }
        else if (arg == "--trace-transport")
        {
            traceTransportState = true;
        }
        else if (arg.rfind("--inject-single-drop=", 0) == 0)
        {
            injectDropSpec = arg.substr(std::string("--inject-single-drop=").size());
        }
        else if (!arg.empty() && arg[0] != '-' && config_file.empty())
        {
            config_file = arg;
        }
    }

    if (config_file.empty())
    {
        std::cout << "Error: require a configuration file\n"
                  << "Usage: rdma-simulator <config.json> [--enable-micro-trace[=<csv_path>]] "
                     "[--micro-trace-file=<csv_path>] [--micro-trace-max-lines=<N>]\n";
        fflush(stdout);
        return 1;
    }

    if (enableMicroTrace)
    {
        JakiroMicroTracer::Enable(microTraceFile, microTraceMaxLines);
    }

    LogComponentEnableAll(LOG_LEVEL_WARN);
    // LogComponentEnable ("PausableQueueDisc", LOG_LEVEL_INFO);
    // LogComponentEnable ("FifoQueueDiscEcn", LOG_LEVEL_INFO);
    LogComponentEnable("ScratchSimulator", LOG_LEVEL_DEBUG);
    // LogComponentEnable("JsonTopologyHelper", LOG_LEVEL_DEBUG);
    LogComponentEnable("RoCEv2DcqcnInt", LOG_DEBUG);
    // LogComponentEnable("RoCEv2Socket", LOG_DEBUG);

    Time::SetResolution(Time::PS);

    // Read config in json from config file
    boost::json::object configObj = json_util::ReadConfig(config_file);

    /***** Automatical settings *****/
    // Set runtime configuration
    json_util::SetRuntime(configObj);
    // Automatically set default values using ns3 Config system
    json_util::SetDefault(configObj["defaultConfig"].get_object());
    // Automatically set global values using ns3 GlobalValue system
    json_util::SetGlobal(configObj["globalConfig"].get_object());

    // Set the stop time of simulation
    json_util::SetStopTime(configObj);

    /***** Topology and application *****/
    // Build topology from topology file
    Ptr<DcTopology> topology = json_util::BuildTopology(configObj);

    // Install applications
    ApplicationContainer apps = json_util::InstallApplications(configObj, topology);

    // Disable the detailed switch stats for some switches if is set
    json_util::DisableDetailedSwitchStats(configObj, topology);

    // Debug trace
    // Config::ConnectWithoutContext("/NodeList/*/DeviceList/*/PhyTxBeginWithId",
    //                               MakeCallback(&PhyTxBegin));
    // // Bind the callback to the pausable queue disc, no config system can be used
    Config::MatchContainer devs = Config::LookupMatches("/NodeList/*/DeviceList/*");
    for (auto& dev : devs)
    {
        Ptr<DcbNetDevice> device = DynamicCast<DcbNetDevice>(dev);
        if (device == nullptr)
        {
            continue;
        }
        // Ptr<PausableQueueDisc> qdisc = device->GetQueueDisc();
        // if (qdisc != nullptr)
        // {
        //     qdisc->TraceConnectWithoutContext("EnqueueWithId",
        //     MakeCallback(&QdiscEnqueueWithId));
        // }
        // Set ECN threshold for 200Gbps and 400Gbps links manually unless Jakiro preserves custom ECN
        bool preserveEcn = false;
        if (configObj.find("jakiroConfig") != configObj.end() &&
            configObj.find("jakiroConfig")->value().is_object())
        {
            const auto& jObj = configObj.find("jakiroConfig")->value().as_object();
            if (jObj.find("enabled") != jObj.end() && jObj.find("enabled")->value().is_bool() &&
                jObj.find("enabled")->value().as_bool() &&
                jObj.find("preserveSwitchEcnConfig") != jObj.end() &&
                jObj.find("preserveSwitchEcnConfig")->value().is_bool() &&
                jObj.find("preserveSwitchEcnConfig")->value().as_bool())
            {
                preserveEcn = true;
            }
        }
        DataRate rate = device->GetDataRate();
        Ptr<PausableQueueDisc> qdisc = device->GetQueueDisc();
        // std::cout << "A device with rate " << rate.GetBitRate() << "bps" << std::endl;
        if (!preserveEcn && qdisc != nullptr)
        {
            if (rate.GetBitRate() == 200e9)
            {
                qdisc->SetEcnThres("800KB", "3200KB");
            }
            else if (rate.GetBitRate() == 400e9)
            {
                qdisc->SetEcnThres("1600KB", "6400KB");
            }
        }
        
    }
    // // Bind the PFC traces
    // Config::MatchContainer tcs = Config::LookupMatches("/NodeList/*/$ns3::DcbTrafficControl");
    // for (auto& tc : tcs)
    // {
    //     Ptr<DcbTrafficControl> trafficControl = DynamicCast<DcbTrafficControl>(tc);
    //     if (trafficControl == nullptr)
    //     {
    //         continue;
    //     }
    //     std::vector<DcbTrafficControl::PortInfo> ports = trafficControl->GetPorts();
    //     for (auto& port : ports)
    //     {
    //         Ptr<ns3::DcbPfcPort> fc = DynamicCast<ns3::DcbPfcPort>(port.GetFC());
    //         if (fc == nullptr)
    //             continue;
    //         port.GetFC()->TraceConnectWithoutContext("PfcSent", MakeCallback(&PfcSent));
    //         port.GetFC()->TraceConnectWithoutContext("PfcReceived", MakeCallback(&PfcReceived));
    //     }
    // }

    // Bind the PFC traces for audit observability
    Config::MatchContainer tcs = Config::LookupMatches("/NodeList/*/$ns3::DcbTrafficControl");
    for (auto& tc : tcs)
    {
        Ptr<DcbTrafficControl> trafficControl = DynamicCast<DcbTrafficControl>(tc);
        if (trafficControl == nullptr)
        {
            continue;
        }
        std::vector<DcbTrafficControl::PortInfo> ports = trafficControl->GetPorts();
        for (auto& port : ports)
        {
            Ptr<ns3::DcbPfcPort> fc = DynamicCast<ns3::DcbPfcPort>(port.GetFC());
            if (fc == nullptr)
            {
                continue;
            }
            port.GetFC()->TraceConnectWithoutContext("PfcSent", MakeCallback(&PfcSent));
        }
    }

    if (traceTransportState)
    {
        Simulator::Schedule(Seconds(0.10002), &AttachTransportStateTracers, topology);
    }

    if (!injectDropSpec.empty())
    {
        // Format: <roce_data|tcp_data|cnp>:<nth>:<rxNodeId>[:<devIdx>]
        std::vector<std::string> parts;
        std::size_t pos = 0;
        while (pos <= injectDropSpec.size())
        {
            std::size_t next = injectDropSpec.find(':', pos);
            if (next == std::string::npos)
            {
                parts.push_back(injectDropSpec.substr(pos));
                break;
            }
            parts.push_back(injectDropSpec.substr(pos, next - pos));
            pos = next + 1;
        }
        if (parts.size() >= 3)
        {
            std::string kind = parts[0];
            uint32_t nth = static_cast<uint32_t>(std::stoul(parts[1]));
            uint32_t rxNode = static_cast<uint32_t>(std::stoul(parts[2]));
            uint32_t devIdx = (parts.size() >= 4) ? static_cast<uint32_t>(std::stoul(parts[3])) : 1u;
            Ptr<SelectiveSingleDropErrorModel> em = CreateObject<SelectiveSingleDropErrorModel>();
            em->Configure(kind, nth, rxNode);
            topology->GetNode(rxNode).nodePtr->GetDevice(devIdx)->SetAttribute("ReceiveErrorModel",
                                                                               PointerValue(em));
        }
    }

    Simulator::Run();
    JakiroMicroTracer::Shutdown();

    json_util::OutputStats(configObj, apps, topology, config_file);

    std::cout << "Total PFC pause sent: " << g_totalPfcPause << std::endl;

    // std::cout << "Total PFC pause sent: " << g_totalPfcPause << std::endl;

    tEnd = std::chrono::system_clock::now();
    std::chrono::duration<double> elapsed_seconds = tEnd - tBegin;
    std::cout << "Total used time: " << elapsed_seconds.count() << "s"
              << std::endl;
    Simulator::Destroy();
}

// For debug
enum debugType
{
    TRACK_PACKET,
    TRACK_PORT
};

const debugType debugT = TRACK_PACKET;
// Variables used for track a packet
const uint32_t srcAddr = 167772162;
const uint32_t dstAddr = 167772163;
const uint32_t dstQp = 100;
const uint32_t srcQp = 257;
const uint32_t psn = 3;
// Variables used for track a port's behavior
const Time debugFrom = NanoSeconds(115486788) + MicroSeconds(2);
const uint32_t nodeId = 10;
const uint32_t portId = 1;

void
PhyTxBegin(Ptr<const Packet> pkt, std::pair<uint32_t, uint32_t> nodeAndPortId)
{
    Ptr<Packet> copy = pkt->Copy();
    EthernetHeader ethH;
    copy->RemoveHeader(ethH);
    if (ethH.GetLengthType() == PfcFrame::PROT_NUMBER)
    {
        return;
    }

    if (debugT == TRACK_PORT)
    {
        if (nodeAndPortId.first == nodeId && nodeAndPortId.second == portId &&
            Simulator::Now() >= debugFrom)
        {
            NS_LOG_DEBUG("Packet send out from node " << nodeAndPortId.first << " port "
                                                      << nodeAndPortId.second << " at "
                                                      << Simulator::Now().GetNanoSeconds() << "ns");
        }
        return;
    }

    Ipv4Header ipv4Header;
    copy->RemoveHeader(ipv4Header);

    // Need to determine the protocol
    const uint8_t TCP_PROT_NUMBER = 6;  //!< TCP Protocol number
    const uint8_t UDP_PROT_NUMBER = 17; //!< UDP Protocol number
    if (ipv4Header.GetProtocol() == TCP_PROT_NUMBER)
    {
    }
    if (ipv4Header.GetProtocol() == UDP_PROT_NUMBER)
    {
        UdpHeader udpHeader;
        copy->RemoveHeader(udpHeader);
        if (udpHeader.GetDestinationPort() == RoCEv2L4Protocol::PROT_NUMBER)
        {
            RoCEv2Header rocev2Header;
            copy->RemoveHeader(rocev2Header);
            if (
                // (ipv4Header.GetSource().Get() == srcAddr &&
                //  // ipv4Header.GetDestination().Get() == dstAddr &&
                //  rocev2Header.GetDestQP() == dstQp && rocev2Header.GetSrcQP() == srcQp &&
                //  rocev2Header.GetPSN() == psn) ||
                (
                    // ipv4Header.GetSource().Get() == dstAddr &&
                    ipv4Header.GetDestination().Get() == srcAddr &&
                    rocev2Header.GetDestQP() == srcQp && rocev2Header.GetSrcQP() == dstQp &&
                    rocev2Header.GetPSN() == psn + 1))
            {
                if (nodeAndPortId.first == 7)
                    NS_LOG_DEBUG("Packet send out from node "
                                 << nodeAndPortId.first << " port " << nodeAndPortId.second
                                 << " at " << Simulator::Now().GetNanoSeconds() << "ns");
            }
        }
    }
}

void
QdiscEnqueueWithId(Ptr<const QueueDiscItem> item,
                   std::pair<uint32_t, uint32_t> nodeAndPortId,
                   uint8_t prio)
{
    Ptr<const Ipv4QueueDiscItem> ipv4Item = DynamicCast<const Ipv4QueueDiscItem>(item);
    if (ipv4Item == nullptr)
    {
        return;
    }

    if (debugT == TRACK_PORT)
    {
        if (nodeAndPortId.first == nodeId && nodeAndPortId.second == portId &&
            Simulator::Now() >= debugFrom)
        {
            NS_LOG_DEBUG("Packet enqueue at node " << nodeAndPortId.first << " port "
                                                   << nodeAndPortId.second << " at "
                                                   << Simulator::Now().GetNanoSeconds() << "ns");
        }
        return;
    }

    Ptr<Packet> copy = ipv4Item->GetPacket()->Copy();
    Ipv4Header ipv4Header = ipv4Item->GetHeader();

    // Need to determine the protocol
    const uint8_t TCP_PROT_NUMBER = 6;  //!< TCP Protocol number
    const uint8_t UDP_PROT_NUMBER = 17; //!< UDP Protocol number
    if (ipv4Header.GetProtocol() == TCP_PROT_NUMBER)
    {
    }
    if (ipv4Header.GetProtocol() == UDP_PROT_NUMBER)
    {
        UdpHeader udpHeader;
        copy->RemoveHeader(udpHeader);
        if (udpHeader.GetDestinationPort() == RoCEv2L4Protocol::PROT_NUMBER)
        {
            RoCEv2Header rocev2Header;
            copy->RemoveHeader(rocev2Header);
            if (
                // ipv4Header.GetSource().Get() == srcAddr &&
                ipv4Header.GetDestination().Get() == dstAddr && rocev2Header.GetDestQP() == dstQp &&
                rocev2Header.GetSrcQP() == srcQp && rocev2Header.GetPSN() == psn)
            {
                NS_LOG_DEBUG("Packet enqueue at node "
                             << nodeAndPortId.first << " port " << nodeAndPortId.second << "'s "
                             << (uint8_t)prio << " priority "
                             << " at " << Simulator::Now().GetNanoSeconds() << "ns");
            }
        }
    }
}

void
PfcSent(std::pair<uint32_t, uint32_t> nodeAndPortId, uint8_t prio, bool isPause)
{
    std::string pfcType = isPause ? "PAUSE" : "RESUME";
    g_totalPfcPause += isPause;
    NS_LOG_DEBUG("PFC " << pfcType << " sent at node " << nodeAndPortId.first << " port "
                        << nodeAndPortId.second << "'s " << (uint8_t)prio << " priority "
                        << " at " << Simulator::Now().GetNanoSeconds() << "ns");
}

void
PfcReceived(std::pair<uint32_t, uint32_t> nodeAndPortId, uint8_t prio, bool isPause)
{
    std::string pfcType = isPause ? "PAUSE" : "RESUME";
    NS_LOG_DEBUG("PFC " << pfcType << " received at node " << nodeAndPortId.first << " port "
                        << nodeAndPortId.second << "'s " << (uint8_t)prio << " priority "
                        << " at " << Simulator::Now().GetNanoSeconds() << "ns");
}
