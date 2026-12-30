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

#include "json-topology-helper.h"

#include "ns3/dcb-traffic-control.h"
#include "ns3/jakiro-traffic-control.h"
#include "ns3/json-utils.h"
#include "ns3/rocev2-l4-protocol.h"

#include <cstdio>
#include <fstream>
#include <iostream>
#include <map>
#include <time.h>

namespace ns3
{

NS_LOG_COMPONENT_DEFINE("JsonTopologyHelper");

namespace json_util
{

std::shared_ptr<DcbFcHelper>
ConstructFcHelper(const boost::json::object& fcConfig)
{
    std::shared_ptr<DcbFcHelper> fcHelper = std::make_shared<DcbFcHelper>();

    JsonCallIfExistsInt<uint32_t>(fcConfig, "sharedPoolBytes",
        [fcHelper](uint32_t n) { fcHelper->SetSharedPoolBytes(n); });
    // Read and set the attributes of fcHelper
    JsonCallIfExistsString(fcConfig, "bufferSize", [fcHelper](std::string bufferSize) {
        fcHelper->SetBufferSize(QueueSize(bufferSize));
    });
    JsonCallIfExistsString(fcConfig, "bufferPerPort", [fcHelper](std::string bufferPerPort) {
        fcHelper->SetBufferPerPort(QueueSize(bufferPerPort));
    });
    JsonCallIfExistsInt<uint32_t>(
        fcConfig,
        "numQueuePerPort",
        [fcHelper](uint32_t numQueuePerPort) { fcHelper->SetNumQueuePerPort(numQueuePerPort); });
    JsonCallIfExistsFloat<double>(
        fcConfig,
        "bufferBandwidthRatio",
        [fcHelper](double bufferBandwidthRatio) { fcHelper->SetBufferBandwidthRatio(bufferBandwidthRatio); });
    JsonCallIfExistsInt<uint32_t>(
        fcConfig,
        "numLosslessQueue",
        [fcHelper](uint32_t numLosslessQueue) { fcHelper->SetNumLosslessQueue(numLosslessQueue); });

    // Read and set TypeId and Attributes of
    // TrafficControlLayer, flowControlPort, flowControlMmuQueue, outerQdisc, innerQdisc
    std::string tclType =
        JsonGetStringOrRaise(fcConfig, "trafficControlLayer", "trafficControlLayer is not found");
    std::unique_ptr<std::vector<ConfigEntry_t>> tclConfigVector = ConstructConfigVector(
        JsonGetObjectOrRaise(fcConfig,
                             "trafficControlLayerConfig",
                             "trafficControlLayertrafficControlLayerConfig is not found"));
    fcHelper->SetTrafficControlTypeId(tclType);
    fcHelper->SetTrafficControlAttributes(std::move(*tclConfigVector));

    std::string fcpType =
        JsonGetStringOrRaise(fcConfig, "flowControlPort", "flowControlPort is not found");
    std::unique_ptr<std::vector<ConfigEntry_t>> fcpConfigVector =
        ConstructConfigVector(JsonGetObjectOrRaise(fcConfig,
                                                   "flowControlPortConfig",
                                                   "flowControlPortConfig is not found"));
    fcHelper->SetFlowControlPortTypeId(fcpType);
    fcHelper->SetFlowControlPortAttributes(std::move(*fcpConfigVector));

    // flowControlMmuQueue is optional
    JsonCallIfExistsString(
        fcConfig,
        "flowControlMmuQueue",
        [fcConfig, fcHelper](std::string fcqType) {
            fcHelper->SetFlowControlMmuQueueTypeId(fcqType);
            std::unique_ptr<std::vector<ConfigEntry_t>> fcqConfigVector = ConstructConfigVector(
                JsonGetObjectOrRaise(fcConfig,
                                     "flowControlMmuQueueConfig",
                                     "flowControlMmuQueueConfig is not found"));
            fcHelper->SetFlowControlMmuQueueAttributes(std::move(*fcqConfigVector));
        });

    std::string oqdType =
        JsonGetStringOrRaise(fcConfig, "outerQueueDisc", "outerQueueDisc is not found");
    std::unique_ptr<std::vector<ConfigEntry_t>> oqdConfigVector =
        ConstructConfigVector(JsonGetObjectOrRaise(fcConfig,
                                                   "outerQueueDiscConfig",
                                                   "outerQueueDiscConfig is not found"));
    fcHelper->SetOuterQueueDiscTypeId(oqdType);
    fcHelper->SetOuterQueueDiscAttributes(std::move(*oqdConfigVector));

    std::string iqdType =
        JsonGetStringOrRaise(fcConfig, "innerQueueDisc", "innerQueueDisc is not found");
    std::unique_ptr<std::vector<ConfigEntry_t>> iqdConfigVector =
        ConstructConfigVector(JsonGetObjectOrRaise(fcConfig,
                                                   "innerQueueDiscConfig",
                                                   "innerQueueDiscConfig is not found"));
    fcHelper->SetInnerQueueDiscTypeId(iqdType);
    fcHelper->SetInnerQueueDiscAttributes(std::move(*iqdConfigVector));

    JsonCallIfExistsString(fcConfig, "priorityVec", [fcHelper](std::string priorityVec) {
        fcHelper->SetPriorities(ConvertRangeToVector(priorityVec.c_str(), fcHelper->GetNumQueuePerPort()));
    });
    JsonCallIfExistsString(fcConfig, "quantumVec", [fcHelper](std::string quantumVec) {
        fcHelper->SetQuantum(ConvertRangeToVector(quantumVec.c_str(), fcHelper->GetNumQueuePerPort()));
    });
    JsonCallIfExistsInt<uint32_t>(
        fcConfig,
        "maxCredit",
        [fcHelper](uint32_t maxCredit) { fcHelper->SetMaxCredit(maxCredit); });

    return fcHelper;
}

static JakiroConfigFlags
ParseJakiroFlags(const boost::json::object& configObj)
{
    JakiroConfigFlags flags;
    auto it = configObj.find("jakiroConfig");
    if (it == configObj.end() || !it->value().is_object())
    {
        return flags;
    }
    const boost::json::object& jObj = it->value().as_object();
    JsonCallIfExistsBool(jObj, "enabled", [&flags](bool v) { flags.enabled = v; });
    JsonCallIfExistsBool(jObj, "enableM1Vxlan", [&flags](bool v) { flags.enableM1Vxlan = v; });
    JsonCallIfExistsBool(jObj, "markUetEcn", [&flags](bool v) { flags.markUetEcn = v; });
    JsonCallIfExistsBool(jObj, "enableM2Dhtb", [&flags](bool v) { flags.enableM2Dhtb = v; });
    JsonCallIfExistsBool(jObj, "enableM3Rcft", [&flags](bool v) { flags.enableM3Rcft = v; });
    JsonCallIfExistsBool(jObj, "enableM4SgNft", [&flags](bool v) { flags.enableM4SgNft = v; });
    return flags;
}

static bool
HasJakiroQpcModelConfig(const boost::json::object& configObj)
{
    auto it = configObj.find("jakiroConfig");
    if (it == configObj.end() || !it->value().is_object())
    {
        return false;
    }
    const boost::json::object& jObj = it->value().as_object();
    bool en = false;
    bool qpcEn = false;
    JsonCallIfExistsBool(jObj, "enabled", [&en](bool v) { en = v; });
    JsonCallIfExistsBool(jObj, "enableQpcCacheModel", [&qpcEn](bool v) { qpcEn = v; });
    return en && qpcEn;
}

static bool
IsJakiroActive(const JakiroConfigFlags& flags, const boost::json::object& configObj)
{
    return (flags.enabled && (flags.enableM1Vxlan || flags.enableM2Dhtb || flags.enableM3Rcft ||
                              flags.enableM4SgNft)) ||
           HasJakiroQpcModelConfig(configObj);
}

bool
ShouldPreserveSwitchEcn(const boost::json::object& configObj)
{
    if (!IsJakiroActive(ParseJakiroFlags(configObj), configObj))
    {
        return false;
    }
    bool preserve = false;
    JsonCallIfExistsBool(configObj.at("jakiroConfig").as_object(), "preserveSwitchEcnConfig",
                         [&preserve](bool value) { preserve = value; });
    return preserve;
}

[[maybe_unused]] static void
InstallFlowControl(const boost::json::object& fcConfig,
                   Ptr<DcTopology> topology,
                   bool jakiroActive = false)
{
    std::shared_ptr<DcbFcHelper> fcHelper = ConstructFcHelper(fcConfig);

    // Install the flow control protocols on the specified nodes
    std::string nodes = JsonGetStringOrRaise(fcConfig, "nodes", "nodes is not found");
    if (nodes == "host")
    {
        if (jakiroActive)
        {
            fcHelper->SetTrafficControlTypeId("ns3::JakiroTrafficControl");
        }
        for (auto hostIter = topology->hosts_begin(); hostIter != topology->hosts_end(); hostIter++)
        {
            if (hostIter->type != DcTopology::TopoNode::NodeType::HOST)
            {
                NS_FATAL_ERROR("Node "
                               << topology->GetNodeIndex(hostIter->nodePtr)
                               << " is not a host and thus could not install an application.");
            }
            Ptr<Node> node = hostIter->nodePtr;
            fcHelper->Install(node);
        }
    }
    else if (nodes == "switch")
    {
        for (auto swIter = topology->switches_begin(); swIter != topology->switches_end(); swIter++)
        {
            if (swIter->type != DcTopology::TopoNode::NodeType::SWITCH)
            {
                NS_FATAL_ERROR("Node "
                               << topology->GetNodeIndex(swIter->nodePtr)
                               << " is not a switch and thus could not install an application.");
            }
            Ptr<Node> node = swIter->nodePtr;
            fcHelper->Install(node);

            // Switch node special config
            Ptr<TrafficControlLayer> tc = node->GetObject<TrafficControlLayer>();
            for (uint32_t i = 0; i < node->GetNDevices(); i++)
            {
                Ptr<SwitchNode> sw;
                if ((sw = DynamicCast<SwitchNode>(node)) == nullptr)
                {
                    NS_FATAL_ERROR("Node " << topology->GetNodeIndex(swIter->nodePtr)
                                           << " is not a switchNode.");
                }
                tc->RegisterProtocolHandler(MakeCallback(&SwitchNode::ReceivePacketAfterTc, sw),
                                            Ipv4L3Protocol::PROT_NUMBER,
                                            node->GetDevice(i));
            }
        }
    }
    else
    {
        // If the nodes are specified, convert the string to vector
        // Here we assume the nodes are specified in the format like "[1:3,5,7:]".
        std::vector<uint32_t> vNodes = ConvertRangeToVector(nodes.c_str(), topology->GetNNodes());

        for (uint32_t i = 0; i < vNodes.size(); ++i)
        {
            Ptr<Node> node = topology->GetNode(vNodes[i]).nodePtr;
            if (jakiroActive && topology->IsHost(vNodes[i]))
            {
                std::shared_ptr<DcbFcHelper> hostFcHelper = ConstructFcHelper(fcConfig);
                hostFcHelper->SetTrafficControlTypeId("ns3::JakiroTrafficControl");
                hostFcHelper->Install(node);
            }
            else
            {
                fcHelper->Install(node);
            }
        }
    }
}

/***** Utilities about topology *****/
static void AssignAddress(const Ptr<Node> node, const Ptr<NetDevice> device);

static DcTopology::TopoNode
CreateOneHost()
{
    const Ptr<Node> host = CreateObject<Node>();

    DcbStackHelper hostStack;
    hostStack.InstallHostStack(host);

    return {.type = DcTopology::TopoNode::NodeType::HOST, .nodePtr = host};
}

static DcTopology::TopoNode
CreateOneSwitch()
{
    const Ptr<SwitchNode> sw = CreateObject<SwitchNode>();

    // Add protocol to switch
    DcbStackHelper hostStack;
    hostStack.InstallSwitchStack(sw);

    // Basic configurations
    // sw->SetEcmpSeed (m_ecmpSeed);
    return {.type = DcTopology::TopoNode::NodeType::SWITCH, .nodePtr = sw};
}

static Ptr<DcbNetDevice>
AddPortToNode(const Ptr<Node> node)
{
    // Create device for this port
    const Ptr<DcbNetDevice> dev = CreateObject<DcbNetDevice>();
    dev->SetAddress(Mac48Address::Allocate());

    // Create queue on the device
    ObjectFactory queueFactory;
    queueFactory.SetTypeId(DropTailQueue<Packet>::GetTypeId());
    Ptr<Queue<Packet>> queue = queueFactory.Create<Queue<Packet>>();
    // TODO: Why so high??
    // queue->SetMaxSize({QueueSizeUnit::PACKETS, std::numeric_limits<uint32_t>::max()});
    queue->SetMaxSize(QueueSize("10p"));
    dev->SetQueue(queue);

    node->AddDevice(dev);

    if (node->GetObject<TrafficControlLayer>())
        AssignAddress(node, dev);

    return dev;
}

struct LinkConfig
{
    DataRate rate;
    Time delay;
};

static DataRate
ParseDataRate(const std::string& rateStr)
{
    auto endsWith = [&](const std::string& suffix) {
        return rateStr.size() > suffix.size() &&
               rateStr.compare(rateStr.size() - suffix.size(), suffix.size(), suffix) == 0;
    };
    if (endsWith("Tbps"))
    {
        double v = std::stod(rateStr.substr(0, rateStr.size() - 4));
        return DataRate(static_cast<uint64_t>(std::llround(v * 1e12)));
    }
    if (endsWith("Tb/s"))
    {
        double v = std::stod(rateStr.substr(0, rateStr.size() - 4));
        return DataRate(static_cast<uint64_t>(std::llround(v * 1e12)));
    }
    return DataRate(rateStr);
}

typedef std::map<std::string, LinkConfig> LinkConfigMap;

static std::unique_ptr<LinkConfigMap>
ConstructLinkConfig(const boost::json::array& linkConfigArray)
{
    std::unique_ptr<LinkConfigMap> linkConfigMap = std::make_unique<LinkConfigMap>();
    for (auto linkConfig : linkConfigArray)
    {
        std::string linkName =
            JsonGetStringOrRaise(linkConfig.as_object(), "links", "links is not found");
        std::string rate =
            JsonGetStringOrRaise(linkConfig.as_object(), "rate", "rate is not found");
        std::string delay =
            JsonGetStringOrRaise(linkConfig.as_object(), "delay", "delay is not found");
        linkConfigMap->insert({linkName, {ParseDataRate(rate), Time(delay)}});
    }
    return linkConfigMap;
}

static void InstallLink(const LinkConfig& linkConfig,
                        std::optional<boost::json::object> linkFailureConfigObj,
                        Ptr<DcbNetDevice> dev1,
                        Ptr<DcbNetDevice> dev2)
{
    dev1->SetAttribute("DataRate", DataRateValue(linkConfig.rate));
    dev2->SetAttribute("DataRate", DataRateValue(linkConfig.rate));
    Ptr<Node> node1 = dev1->GetNode(), node2 = dev2->GetNode();
    // Simulator::ScheduleNow(MakeBoundCallback(f, node1));
    if (linkFailureConfigObj.has_value()){
        uint32_t srcNode = JsonGetInt64OrRaise((*linkFailureConfigObj), "SrcNode", "SrcNode is not found");
        uint32_t dstNode = JsonGetInt64OrRaise((*linkFailureConfigObj), "DstNode", "DstNode is not found");
        if ((node1->GetId() == srcNode && node2->GetId() == dstNode) || (node1->GetId() == dstNode && node2->GetId() == srcNode)){
            std::string startTimeStr = JsonGetStringOrRaise((*linkFailureConfigObj), "StartTime", "StartTime is not found");
            std::string lastingTimeStr = JsonGetStringOrRaise((*linkFailureConfigObj), "LastingTime", "LastingTime is not found");
            std::string failBandwidthStr = JsonGetStringOrRaise((*linkFailureConfigObj), "FailBandwidth", "FailBandwidth is not found");
            Time startTime = Time(startTimeStr);
            Time lastingTime = Time(lastingTimeStr);
            DataRate failBandwidth = ParseDataRate(failBandwidthStr);
            Ptr<DcbNetDevice> srcDev = node1->GetId() == srcNode ? dev1 : dev2;
            std::cout<< "Link failure between node " << node1->GetId() << " and node " << node2->GetId() << " from " << startTime.GetNanoSeconds() << " to " << (startTime + lastingTime).GetNanoSeconds() << " with bandwidth " << failBandwidth << std::endl;
            Simulator::ScheduleWithContext(node1->GetId(), startTime, &DcbNetDevice::SetAttribute, srcDev, "DataRate", DataRateValue(failBandwidth));
            Simulator::ScheduleWithContext(node1->GetId(), startTime + lastingTime, &DcbNetDevice::SetAttribute, srcDev, "DataRate", DataRateValue(linkConfig.rate));
        }
    }
    Ptr<DcbChannel> channel = CreateObject<DcbChannel>();
    channel->SetAttribute("Delay", TimeValue(linkConfig.delay));

    dev1->Attach(channel);
    dev2->Attach(channel);
}

static void
AssignAddress(const Ptr<Node> node, const Ptr<NetDevice> device)
{
    Ptr<Ipv4> ipv4 = node->GetObject<Ipv4>();
    NS_ASSERT_MSG(ipv4,
                  "Ipv4AddressHelper::Assign(): NetDevice is associated"
                  " with a node without IPv4 stack installed -> fail "
                  "(maybe need to use DcbStackHelper?)");

    int32_t interface = ipv4->GetInterfaceForDevice(device);
    if (interface == -1)
    {
        interface = ipv4->AddInterface(device);
    }
    NS_ASSERT_MSG(interface >= 0,
                  "Ipv4AddressHelper::Assign(): "
                  "Interface index not found");

    Ipv4Address addr = Ipv4AddressGenerator::NextAddress("255.0.0.0");
    Ipv4InterfaceAddress ipv4Addr = Ipv4InterfaceAddress(addr, "255.0.0.0");
    ipv4->AddAddress(interface, ipv4Addr);
    ipv4->SetMetric(interface, 1);
    ipv4->SetUp(interface);
}

[[maybe_unused]] void
LogIpAddress(const Ptr<const DcTopology> topology)
{
    int ni = 0;
    for (const auto& node : *topology)
    {
        Ptr<Ipv4> ipv4 = node->GetObject<Ipv4>();
        const int nintf = ipv4->GetNInterfaces();
        for (int i = 0; i < nintf; i++)
        {
            const int naddr = ipv4->GetNAddresses(i);
            for (int j = 0; j < naddr; j++)
            {
                std::string name =
                    (node.type == DcTopology::TopoNode::NodeType::HOST) ? "host " : "switch ";
                NS_LOG_DEBUG(name << ni << " intf " << i << " addr " << j << " "
                                  << ipv4->GetAddress(i, j));
            }
        }
        ni++;
    }
}

[[maybe_unused]] static void
LogAllRoutes(const Ptr<const DcTopology> topology)
{
    int ni = 0;
    for (const auto& node : *topology)
    {
        Ptr<GlobalRouter> router = node->GetObject<GlobalRouter>();
        Ptr<Ipv4GlobalRouting> route = router->GetRoutingProtocol();
        std::string name =
            (node.type == DcTopology::TopoNode::NodeType::HOST) ? "host " : "switch ";
        if (!route)
        {
            NS_LOG_DEBUG(name << ni << " does not have global routing");
            ni++;
            continue;
        }
        const int n = route->GetNRoutes();
        for (int i = 0; i < n; i++)
        {
            Ipv4RoutingTableEntry entry = route->GetRoute(i);
            NS_LOG_DEBUG(name << ni << " " << entry);
        }
        ni++;
    }
}

[[maybe_unused]] static void
LogGlobalRouting(const Ptr<DcTopology> topology)
{
    for (DcTopology::SwitchIterator sw = topology->switches_begin(); sw != topology->switches_end();
         sw++)
    {
        Ptr<Ipv4ListRouting> lrouting =
            DynamicCast<Ipv4ListRouting>((*sw)->GetObject<Ipv4>()->GetRoutingProtocol());
        int16_t prio;
        Ptr<Ipv4GlobalRouting> glb =
            DynamicCast<Ipv4GlobalRouting>(lrouting->GetRoutingProtocol(0, prio));
        uint32_t n = glb->GetNRoutes();
        for (uint32_t i = 0; i < n; i++)
        {
            NS_LOG_DEBUG("global: " << *glb->GetRoute(i));
        }
        UintegerValue b;
        glb->GetAttribute("RandomEcmpRouting", b);
        NS_LOG_DEBUG("ecmp: " << b.Get());
    }
}

Ptr<DcTopology>
BuildTopology(boost::json::object& configObj)
{
    std::string topoFilename =
        configObj["inputFile"].get_object().find("topo")->value().as_string().c_str();
    std::ifstream topof;
    topof.open(topoFilename);
    Ipv4AddressGenerator::Init("10.0.0.0", "255.0.0.0", "0.0.0.1");

    // The first line
    uint32_t node_num, switch_num, link_num;
    topof >> node_num >> switch_num >> link_num;

    // Creat a topology to manage all nodes and links
    Ptr<DcTopology> topology = CreateObject<DcTopology>(node_num);

    // Read the idxes of switches and build the node type vector
    // In the node type vector, 0 means host, 1 means switch
    std::vector<uint32_t> node_type(node_num, 0);
    for (uint32_t i = 0; i < switch_num; i++)
    {
        uint32_t sid;
        topof >> sid;
        node_type[sid] = 1;
    }

    // Create nodes according to node type list
    NodeContainer n;
    // NS_LOG_INFO ("Create nodes.");
    for (uint32_t i = 0; i < node_num; i++)
    {
        if (node_type[i] == 0)
        {
            // Host
            DcTopology::TopoNode host = CreateOneHost();
            topology->InstallNode(i, std::move(host));
        }
        else
        {
            DcTopology::TopoNode host = CreateOneSwitch();
            topology->InstallNode(i, std::move(host));
        }
    }

    // Set the number of hosts in the GlobalValue
    // New a GlobalValue and set it, it will never be freeed
    new ns3::GlobalValue("NHosts",
                         "Number of hosts in the topology",
                         UintegerValue(topology->GetNHosts()),
                         MakeUintegerChecker<uint32_t>());

    Ipv4GlobalRoutingHelper globalRouting;
    // Ipv4ListRoutingHelper list;
    // list.Add (globalRouting, 1);

    // Explicitly create the channels required by the topology.
    // NS_LOG_INFO ("Create channels.");
    boost::json::object topoObj =
        JsonGetObjectOrRaise(configObj, "topologyConfig", "topologyConfig is not found");
    boost::json::array linkConfigObj =
        JsonGetArrayOrRaise(topoObj, "linkConfig", "linkConfig is not found");
    std::optional<boost::json::object> linkFailureConfigObj =
        topoObj.find("LinkFailureConfig") != topoObj.end()
            ? std::make_optional(topoObj["LinkFailureConfig"].as_object())
            : std::nullopt;
    std::unique_ptr<LinkConfigMap> linkConfigMap = ConstructLinkConfig(linkConfigObj);
    for (uint32_t i = 0; i < link_num; i++)
    {
        // type is used to build heterogeneous topology
        uint32_t src, dst;
        std::string type;
        topof >> src >> dst >> type;

        Ptr<Node> srcNode = topology->GetNode(src).nodePtr;
        Ptr<Node> dstNode = topology->GetNode(dst).nodePtr;
        topology->InstallLink(src, dst); // as metadata

        if (topology->GetNode(src).type != DcTopology::TopoNode::NodeType::SWITCH &&
            topology->GetNode(dst).type != DcTopology::TopoNode::NodeType::SWITCH)
        {
            NS_FATAL_ERROR("Do not allow link between two hosts");
        }

        // Add port to the nodes
        std::vector<Ptr<Node>> vNodes = {srcNode, dstNode};
        std::vector<Ptr<DcbNetDevice>> vDevs;
        for (auto node : vNodes)
        {
            if (topology->IsHost(node->GetId()))
            {
                Ptr<DcbNetDevice> dev = AddPortToNode(node);
                vDevs.push_back(dev);
            }
            else
            {
                Ptr<DcbNetDevice> dev = AddPortToNode(node);
                vDevs.push_back(dev);
            }
        }
        // Install link
        InstallLink(linkConfigMap->find(type)->second, linkFailureConfigObj, vDevs[0], vDevs[1]);
    }

    const JakiroConfigFlags jakiroFlags = ParseJakiroFlags(configObj);
    const bool jakiroActive = IsJakiroActive(jakiroFlags, configObj);

    // Install flow control protocols after building the topology
    boost::json::array fcArray =
        JsonGetArrayOrRaise(topoObj, "flowControlConfig", "flowControlConfig is not found");
    for (auto fcConfig : fcArray)
    {
        InstallFlowControl(fcConfig.as_object(), topology, jakiroActive);
    }

    // Calculate routing tables
    Ipv4GlobalRoutingHelper::PopulateRoutingTables();

    // p2p.EnablePcapAll ("pcap");
    LogIpAddress(topology);
    LogAllRoutes(topology);

    topof.close();

    // Calculate the propagation delay between each pair of hosts, and store it in the topology
    topology->CreateDelayMap();
    topology->LogDelayMap();

    if (jakiroActive)
    {
        const boost::json::object& jObj = configObj.find("jakiroConfig")->value().as_object();

        // 1. Optional MTU configuration (default 4096B when M1 VXLAN is enabled)
        uint16_t targetMtu = jakiroFlags.enableM1Vxlan ? 4096 : 0;
        if (jakiroFlags.enableM1Vxlan && jObj.find("mtu") != jObj.end())
        {
            targetMtu = static_cast<uint16_t>(ConvertToUint(jObj.find("mtu")->value()));
        }
        if (targetMtu > 0)
        {
            for (uint32_t nIdx = 0; nIdx < topology->GetNNodes(); ++nIdx)
            {
                Ptr<Node> nd = topology->GetNode(nIdx).nodePtr;
                for (uint32_t dIdx = 1; dIdx < nd->GetNDevices(); ++dIdx)
                {
                    Ptr<DcbNetDevice> dcbDev = DynamicCast<DcbNetDevice>(nd->GetDevice(dIdx));
                    if (dcbDev)
                    {
                        dcbDev->SetMtu(targetMtu);
                    }
                }
            }
        }

        uint32_t defaultVni = 100;
        if (jObj.find("defaultVni") != jObj.end())
        {
            defaultVni = static_cast<uint32_t>(ConvertToUint(jObj.find("defaultVni")->value()));
        }

        JakiroMeterMode defaultMeterMode = JakiroMeterMode::DHTB;
        JsonCallIfExistsString(jObj, "meterMode", [&defaultMeterMode](std::string s) {
            defaultMeterMode = (s == "STB" || s == "stb") ? JakiroMeterMode::STB
                                                          : JakiroMeterMode::DHTB;
        });
        uint64_t defaultRootBurst = DhtbMeter::DEFAULT_ROOT_BURST_BYTES;
        if (jObj.find("dhtbRootBurstBytes") != jObj.end())
        {
            defaultRootBurst = ConvertToUint(jObj.find("dhtbRootBurstBytes")->value());
        }
        uint64_t defaultMinLeafBurst = DhtbMeter::DEFAULT_MIN_LEAF_BURST_BYTES;
        if (jObj.find("dhtbMinLeafBurstBytes") != jObj.end())
        {
            defaultMinLeafBurst = ConvertToUint(jObj.find("dhtbMinLeafBurstBytes")->value());
        }
        bool defaultMarkEcnTcp = false;
        JsonCallIfExistsBool(jObj, "markEcnForTcp", [&defaultMarkEcnTcp](bool v) {
            defaultMarkEcnTcp = v;
        });
        auto parseRxQueueMode = [](const std::string& s) -> JakiroRxQueueMode {
            if (s == "SHARED_TAIL_DROP")
            {
                return JakiroRxQueueMode::SHARED_TAIL_DROP;
            }
            if (s == "SHARED_ECN_FIFO")
            {
                return JakiroRxQueueMode::SHARED_ECN_FIFO;
            }
            if (s == "SHARED_DUAL_THRESH")
            {
                return JakiroRxQueueMode::SHARED_DUAL_THRESH;
            }
            if (s == "DHTB_SHARED_SHAPER")
            {
                return JakiroRxQueueMode::DHTB_SHARED_SHAPER;
            }
            return JakiroRxQueueMode::NONE;
        };
        JakiroRxQueueMode defaultRxQueueMode = JakiroRxQueueMode::NONE;
        JsonCallIfExistsString(jObj, "rxQueueMode", [&](std::string s) {
            defaultRxQueueMode = parseRxQueueMode(s);
        });
        uint64_t defaultRxQueueMaxBytes = 524288;
        if (jObj.find("rxQueueMaxBytes") != jObj.end())
        {
            defaultRxQueueMaxBytes = ConvertToUint(jObj.find("rxQueueMaxBytes")->value());
        }
        uint64_t defaultRxQueueEcnBytes = 131072;
        if (jObj.find("rxQueueEcnBytes") != jObj.end())
        {
            defaultRxQueueEcnBytes = ConvertToUint(jObj.find("rxQueueEcnBytes")->value());
        }

        uint32_t defaultRcftCap = RcftTable::DEFAULT_CAPACITY;
        if (jObj.find("rcftCapacity") != jObj.end())
        {
            defaultRcftCap =
                static_cast<uint32_t>(ConvertToUint(jObj.find("rcftCapacity")->value()));
        }
        uint64_t defaultRcftAgingNs = RcftTable::DEFAULT_AGING_NS;
        JsonCallIfExistsString(jObj, "rcftAgingTimeout", [&defaultRcftAgingNs](std::string s) {
            defaultRcftAgingNs = Time(s).GetNanoSeconds();
        });
        Time rcftScanInterval = MilliSeconds(1);
        JsonCallIfExistsString(jObj, "rcftScanInterval", [&rcftScanInterval](std::string s) {
            rcftScanInterval = Time(s);
        });
        bool enableQpcModel = false;
        JsonCallIfExistsBool(jObj, "enableQpcCacheModel", [&enableQpcModel](bool v) {
            enableQpcModel = v;
        });
        uint32_t defaultHostQpcThresh = 0;
        if (jObj.find("hostQpcCacheThreshold") != jObj.end())
        {
            defaultHostQpcThresh =
                static_cast<uint32_t>(ConvertToUint(jObj.find("hostQpcCacheThreshold")->value()));
        }
        double qpcAlphaThrash = 0.55;
        if (jObj.find("qpcAlphaThrash") != jObj.end())
        {
            qpcAlphaThrash = ConvertToDouble(jObj.find("qpcAlphaThrash")->value());
        }

        // M4 offload synchronization mode & slow-path parameters (DESIGN.md Section 2.2 & 5.2)
        JakiroOffloadMode offloadMode = JakiroOffloadMode::SEQUENTIAL_PROACTIVE;
        JsonCallIfExistsString(jObj, "offloadMode", [&offloadMode](std::string s) {
            if (s == "FLAT_FULL_UPCALL" || s == "FULL_UPCALL" || s == "flat")
            {
                offloadMode = JakiroOffloadMode::FLAT_FULL_UPCALL;
            }
            else
            {
                offloadMode = JakiroOffloadMode::SEQUENTIAL_PROACTIVE;
            }
        });
        uint64_t upcallSlowPathBps = FlatMegaflowTable::DEFAULT_SLOWPATH_BPS;
        JsonCallIfExistsString(jObj, "upcallSlowPathBw", [&upcallSlowPathBps](std::string s) {
            upcallSlowPathBps = ParseDataRate(s).GetBitRate();
        });
        uint64_t upcallPerFlowDelayNs = FlatMegaflowTable::DEFAULT_PER_FLOW_DELAY_NS;
        JsonCallIfExistsString(jObj, "upcallPerFlowLatency", [&upcallPerFlowDelayNs](std::string s) {
            upcallPerFlowDelayNs = Time(s).GetNanoSeconds();
        });

        auto parseSgRuleObj = [](const boost::json::object& rObj) -> SgRule {
            SgRule rule{};
            if (rObj.find("ruleId") != rObj.end())
            {
                rule.ruleId = static_cast<uint32_t>(ConvertToUint(rObj.find("ruleId")->value()));
            }
            if (rObj.find("priority") != rObj.end())
            {
                rule.priority =
                    static_cast<uint32_t>(ConvertToUint(rObj.find("priority")->value()));
            }
            if (rObj.find("vnicId") != rObj.end())
            {
                rule.vnicId = static_cast<uint16_t>(ConvertToUint(rObj.find("vnicId")->value()));
            }
            if (rObj.find("dir") != rObj.end())
            {
                if (rObj.find("dir")->value().is_string())
                {
                    std::string ds = rObj.find("dir")->value().as_string().c_str();
                    if (ds == "TX" || ds == "tx")
                    {
                        rule.dir = 0;
                    }
                    else if (ds == "RX" || ds == "rx")
                    {
                        rule.dir = 1;
                    }
                    else
                    {
                        rule.dir = 2;
                    }
                }
                else
                {
                    rule.dir = static_cast<uint8_t>(ConvertToUint(rObj.find("dir")->value()));
                }
            }
            if (rObj.find("proto") != rObj.end())
            {
                if (rObj.find("proto")->value().is_string())
                {
                    std::string ps = rObj.find("proto")->value().as_string().c_str();
                    if (ps == "TCP" || ps == "tcp")
                    {
                        rule.proto = SgRuleList::PROTO_TCP;
                    }
                    else if (ps == "UDP" || ps == "udp")
                    {
                        rule.proto = SgRuleList::PROTO_UDP;
                    }
                    else if (ps == "ROCEV2" || ps == "rocev2" || ps == "RoCEv2")
                    {
                        rule.proto = SgRuleList::PROTO_ROCEV2;
                    }
                    else
                    {
                        rule.proto = SgRuleList::PROTO_ANY;
                    }
                }
                else
                {
                    rule.proto = static_cast<uint8_t>(ConvertToUint(rObj.find("proto")->value()));
                }
            }
            if (rObj.find("srcVip") != rObj.end())
            {
                rule.srcVip =
                    Ipv4Address(rObj.find("srcVip")->value().as_string().c_str()).Get();
                rule.srcMask = 0xFFFFFFFFu;
            }
            if (rObj.find("srcMask") != rObj.end())
            {
                rule.srcMask =
                    Ipv4Address(rObj.find("srcMask")->value().as_string().c_str()).Get();
            }
            if (rObj.find("dstVip") != rObj.end())
            {
                rule.dstVip =
                    Ipv4Address(rObj.find("dstVip")->value().as_string().c_str()).Get();
                rule.dstMask = 0xFFFFFFFFu;
            }
            if (rObj.find("dstMask") != rObj.end())
            {
                rule.dstMask =
                    Ipv4Address(rObj.find("dstMask")->value().as_string().c_str()).Get();
            }
            if (rObj.find("dstPortMin") != rObj.end())
            {
                rule.dstPortMin =
                    static_cast<uint16_t>(ConvertToUint(rObj.find("dstPortMin")->value()));
            }
            if (rObj.find("dstPortMax") != rObj.end())
            {
                rule.dstPortMax =
                    static_cast<uint16_t>(ConvertToUint(rObj.find("dstPortMax")->value()));
            }
            if (rObj.find("allow") != rObj.end())
            {
                rule.allow = rObj.find("allow")->value().as_bool();
            }
            return rule;
        };

        Time sampleInterval = MilliSeconds(1);
        JsonCallIfExistsString(jObj, "sampleInterval", [&sampleInterval](std::string s) {
            sampleInterval = Time(s);
        });
        Time stopTime = Seconds(0);
        if (configObj.find("runtimeConfig") != configObj.end())
        {
            const auto& rtObj = configObj.find("runtimeConfig")->value().as_object();
            JsonCallIfExistsString(rtObj, "stopTime", [&stopTime](std::string s) {
                stopTime = Time(s);
            });
        }

        struct RegisteredVnicInfo
        {
            uint32_t hostNodeIdx;
            Ipv4Address hostPip;
            Ipv4Address vip;
            uint32_t vni;
            Mac48Address innerMac;
        };
        std::vector<RegisteredVnicInfo> allVnics;

        // 2. Initialize JakiroTrafficControl on every host
        for (uint32_t nIdx = 0; nIdx < topology->GetNNodes(); ++nIdx)
        {
            if (!topology->IsHost(nIdx))
            {
                continue;
            }
            Ptr<Node> hostNode = topology->GetNode(nIdx).nodePtr;
            Ptr<JakiroTrafficControl> tc = hostNode->GetObject<JakiroTrafficControl>();
            NS_ABORT_MSG_IF(!tc, "JakiroTrafficControl not aggregated on host node " << nIdx);
            Ptr<Ipv4> ipv4 = hostNode->GetObject<Ipv4>();
            Ipv4Address hostPip = ipv4->GetAddress(1, 0).GetLocal();
            tc->SetConfigFlags(jakiroFlags);
            tc->SetHostPip(hostPip);
            if (jakiroFlags.enableM4SgNft)
            {
                tc->ConfigureM4Offload(offloadMode, upcallSlowPathBps, upcallPerFlowDelayNs);
            }
        }

        // Load static initial Security Group rules if specified
        if (jakiroFlags.enableM4SgNft && jObj.find("sgRules") != jObj.end() && jObj.find("sgRules")->value().is_array())
        {
            for (const auto& rVal : jObj.find("sgRules")->value().as_array())
            {
                const boost::json::object& rObj = rVal.as_object();
                SgRule rule = parseSgRuleObj(rObj);
                if (rObj.find("hostNode") != rObj.end())
                {
                    uint32_t hIdx =
                        static_cast<uint32_t>(ConvertToUint(rObj.find("hostNode")->value()));
                    Ptr<JakiroTrafficControl> tc =
                        topology->GetNode(hIdx).nodePtr->GetObject<JakiroTrafficControl>();
                    if (tc)
                    {
                        tc->UpsertSgRule(rule, false);
                    }
                }
                else
                {
                    for (uint32_t nIdx = 0; nIdx < topology->GetNNodes(); ++nIdx)
                    {
                        if (!topology->IsHost(nIdx))
                        {
                            continue;
                        }
                        Ptr<JakiroTrafficControl> tc =
                            topology->GetNode(nIdx).nodePtr->GetObject<JakiroTrafficControl>();
                        if (tc)
                        {
                            tc->UpsertSgRule(rule, false);
                        }
                    }
                }
            }
        }

        // 3. Configure explicit or auto-default Jakiro vNICs
        bool hasExplicitVnics =
            (jObj.find("vnics") != jObj.end() && jObj.find("vnics")->value().is_array() &&
             !jObj.find("vnics")->value().as_array().empty());
        if (hasExplicitVnics)
        {
            uint32_t macSeq = 1;
            for (const auto& vItem : jObj.find("vnics")->value().as_array())
            {
                const boost::json::object& vObj = vItem.as_object();
                uint32_t hostIdx =
                    static_cast<uint32_t>(ConvertToUint(JsonGetFieldOrRaise(vObj,
                                                                            "hostNode",
                                                                            "vnic missing hostNode")
                                                            ->value()));
                Ptr<Node> hostNode = topology->GetNode(hostIdx).nodePtr;
                Ptr<JakiroTrafficControl> tc = hostNode->GetObject<JakiroTrafficControl>();
                Ptr<Ipv4> ipv4 = hostNode->GetObject<Ipv4>();
                Ipv4Address hostPip = ipv4->GetAddress(1, 0).GetLocal();

                JakiroVnicConfig vCfg;
                vCfg.vni = defaultVni;
                vCfg.meterMode = defaultMeterMode;
                vCfg.rootBurstBytes = defaultRootBurst;
                vCfg.minLeafBurstBytes = defaultMinLeafBurst;
                vCfg.markEcnForTcp = defaultMarkEcnTcp;
                vCfg.rcftCapacity = defaultRcftCap;
                vCfg.rcftAgingTimeoutNs = defaultRcftAgingNs;
                JsonCallIfExistsString(vObj, "rcftAgingTimeout", [&vCfg](std::string s) {
                    vCfg.rcftAgingTimeoutNs = Time(s).GetNanoSeconds();
                });
                JsonCallIfExistsString(vObj, "meterMode", [&vCfg](std::string s) {
                    vCfg.meterMode = (s == "STB" || s == "stb") ? JakiroMeterMode::STB
                                                                : JakiroMeterMode::DHTB;
                });
                if (vObj.find("dhtbRootBurstBytes") != vObj.end())
                {
                    vCfg.rootBurstBytes = ConvertToUint(vObj.find("dhtbRootBurstBytes")->value());
                }
                if (vObj.find("dhtbMinLeafBurstBytes") != vObj.end())
                {
                    vCfg.minLeafBurstBytes =
                        ConvertToUint(vObj.find("dhtbMinLeafBurstBytes")->value());
                }
                JsonCallIfExistsBool(vObj, "markEcnForTcp", [&vCfg](bool v) {
                    vCfg.markEcnForTcp = v;
                });
                vCfg.rxQueueMode = defaultRxQueueMode;
                vCfg.rxQueueMaxBytes = defaultRxQueueMaxBytes;
                vCfg.rxQueueEcnBytes = defaultRxQueueEcnBytes;
                JsonCallIfExistsString(vObj, "rxQueueMode", [&](std::string s) {
                    vCfg.rxQueueMode = parseRxQueueMode(s);
                });
                if (vObj.find("rxQueueMaxBytes") != vObj.end())
                {
                    vCfg.rxQueueMaxBytes = ConvertToUint(vObj.find("rxQueueMaxBytes")->value());
                }
                if (vObj.find("rxQueueEcnBytes") != vObj.end())
                {
                    vCfg.rxQueueEcnBytes = ConvertToUint(vObj.find("rxQueueEcnBytes")->value());
                }
                if (vObj.find("vni") != vObj.end())
                {
                    vCfg.vni = static_cast<uint32_t>(ConvertToUint(vObj.find("vni")->value()));
                }
                JsonCallIfExistsString(vObj, "name", [&vCfg](std::string s) { vCfg.name = s; });
                std::string vipStr = JsonGetStringOrRaise(vObj, "vip", "vnic missing vip");
                vCfg.vip = Ipv4Address(vipStr.c_str());

                char defaultMacBuf[24];
                std::snprintf(defaultMacBuf,
                              sizeof(defaultMacBuf),
                              "00:16:3e:%02x:%02x:%02x",
                              (macSeq >> 16) & 0xFFu,
                              (macSeq >> 8) & 0xFFu,
                              macSeq & 0xFFu);
                ++macSeq;
                vCfg.innerMac = Mac48Address(defaultMacBuf);
                JsonCallIfExistsString(vObj, "innerMac", [&vCfg](std::string s) {
                    vCfg.innerMac = Mac48Address(s.c_str());
                });
                JsonCallIfExistsString(vObj, "bw", [&vCfg](std::string s) {
                    vCfg.bwCeilingBps = ParseDataRate(s).GetBitRate();
                });
                if (vObj.find("roceWeight") != vObj.end())
                {
                    vCfg.roceWeight = ConvertToDouble(vObj.find("roceWeight")->value());
                }
                if (vObj.find("tcpWeight") != vObj.end())
                {
                    vCfg.tcpWeight = ConvertToDouble(vObj.find("tcpWeight")->value());
                }
                JsonCallIfExistsString(vObj, "txShaper", [&vCfg](std::string s) {
                    vCfg.txShaperBps = ParseDataRate(s).GetBitRate();
                });
                if (vObj.find("rcQpQuota") != vObj.end())
                {
                    vCfg.rcQpQuota =
                        static_cast<uint32_t>(ConvertToUint(vObj.find("rcQpQuota")->value()));
                }

                tc->AddVnic(vCfg);
                if (vCfg.vip != hostPip)
                {
                    ipv4->AddAddress(1, Ipv4InterfaceAddress(vCfg.vip, "255.0.0.0"));
                }
                allVnics.push_back({hostIdx, hostPip, vCfg.vip, vCfg.vni, vCfg.innerMac});
            }
        }
        else
        {
            uint32_t macSeq = 1;
            for (uint32_t nIdx = 0; nIdx < topology->GetNNodes(); ++nIdx)
            {
                if (!topology->IsHost(nIdx))
                {
                    continue;
                }
                Ptr<Node> hostNode = topology->GetNode(nIdx).nodePtr;
                Ptr<JakiroTrafficControl> tc = hostNode->GetObject<JakiroTrafficControl>();
                Ptr<Ipv4> ipv4 = hostNode->GetObject<Ipv4>();
                Ipv4Address hostPip = ipv4->GetAddress(1, 0).GetLocal();

                JakiroVnicConfig vCfg;
                vCfg.name = "host" + std::to_string(nIdx) + "-vm0";
                vCfg.vni = defaultVni;
                vCfg.meterMode = defaultMeterMode;
                vCfg.rootBurstBytes = defaultRootBurst;
                vCfg.minLeafBurstBytes = defaultMinLeafBurst;
                vCfg.markEcnForTcp = defaultMarkEcnTcp;
                vCfg.rxQueueMode = defaultRxQueueMode;
                vCfg.rxQueueMaxBytes = defaultRxQueueMaxBytes;
                vCfg.rxQueueEcnBytes = defaultRxQueueEcnBytes;
                vCfg.rcftCapacity = defaultRcftCap;
                vCfg.rcftAgingTimeoutNs = defaultRcftAgingNs;
                vCfg.vip = hostPip;
                char defaultMacBuf[24];
                std::snprintf(defaultMacBuf,
                              sizeof(defaultMacBuf),
                              "00:16:3e:%02x:%02x:%02x",
                              (macSeq >> 16) & 0xFFu,
                              (macSeq >> 8) & 0xFFu,
                              macSeq & 0xFFu);
                ++macSeq;
                vCfg.innerMac = Mac48Address(defaultMacBuf);
                Ptr<DcbNetDevice> dcbDev = DynamicCast<DcbNetDevice>(hostNode->GetDevice(1));
                if (dcbDev)
                {
                    vCfg.bwCeilingBps = dcbDev->GetDataRate().GetBitRate();
                }
                tc->AddVnic(vCfg);
                allVnics.push_back({nIdx, hostPip, vCfg.vip, vCfg.vni, vCfg.innerMac});
            }
        }

        // 4. Populate VLT on all hosts, host VIP routes, and DcTopology VIP delay entries
        std::shared_ptr<VltTable::SnapshotMap> vltSnap;
        if (jakiroFlags.enableM1Vxlan)
        {
            vltSnap = std::make_shared<VltTable::SnapshotMap>();
            for (const auto& vInfo : allVnics)
            {
                VltRecord rec{};
                rec.dstVip = vInfo.vip.Get();
                rec.hostPip = vInfo.hostPip.Get();
                rec.vni = vInfo.vni;
                vInfo.innerMac.CopyTo(rec.dstMac);
                rec.valid = 1;
                (*vltSnap)[rec.dstVip] = rec;
            }
        }

        for (uint32_t srcIdx = 0; srcIdx < topology->GetNNodes(); ++srcIdx)
        {
            if (!topology->IsHost(srcIdx))
            {
                continue;
            }
            Ptr<Node> srcNode = topology->GetNode(srcIdx).nodePtr;
            Ptr<JakiroTrafficControl> srcTc = srcNode->GetObject<JakiroTrafficControl>();
            srcTc->GetVltTable().ReplaceSnapshot(vltSnap);
            srcTc->StartThroughputSampling(sampleInterval, stopTime);
            if (jakiroFlags.enableM3Rcft || enableQpcModel)
            {
                srcTc->StartRcftAgingScanner(rcftScanInterval, stopTime);
            }
            if (enableQpcModel)
            {
                uint32_t hostThresh = defaultHostQpcThresh;
                if (hostThresh == 0)
                {
                    for (const auto& vPtr : srcTc->GetVnics())
                    {
                        hostThresh += vPtr->GetRcQpQuota();
                    }
                }
                srcTc->ConfigureQpcCacheModel(true, hostThresh, qpcAlphaThrash);
            }

            Ipv4Address srcPip = srcTc->GetHostPip();
            Ptr<Ipv4GlobalRouting> srcGr = srcNode->GetObject<GlobalRouter>()->GetRoutingProtocol();

            for (const auto& dstVnic : allVnics)
            {
                if (dstVnic.hostNodeIdx == srcIdx)
                {
                    topology->AddDelay(srcPip, dstVnic.vip, 0, Time(0));
                    for (const auto& srcVnic : allVnics)
                    {
                        if (srcVnic.hostNodeIdx == srcIdx)
                        {
                            topology->AddDelay(srcVnic.vip, dstVnic.vip, 0, Time(0));
                        }
                    }
                    continue;
                }

                // Add host route on srcNode so guest TCP/RoCEv2 sockets resolve outIf to dstVip
                if (dstVnic.vip != dstVnic.hostPip)
                {
                    uint32_t nRoutes = srcGr->GetNRoutes();
                    for (uint32_t r = 0; r < nRoutes; ++r)
                    {
                        Ipv4RoutingTableEntry* entry = srcGr->GetRoute(r);
                        if (entry->IsHost() && entry->GetDest() == dstVnic.hostPip)
                        {
                            srcGr->AddHostRouteTo(dstVnic.vip, entry->GetInterface());
                        }
                    }
                }

                uint32_t hops = topology->GetHops(srcPip, dstVnic.hostPip);
                Time delay = topology->GetDelay(srcPip, dstVnic.hostPip);
                topology->AddDelay(srcPip, dstVnic.vip, hops, delay);
                for (const auto& srcVnic : allVnics)
                {
                    if (srcVnic.hostNodeIdx == srcIdx)
                    {
                        topology->AddDelay(srcVnic.vip, dstVnic.vip, hops, delay);
                        topology->AddDelay(srcVnic.vip, dstVnic.hostPip, hops, delay);
                    }
                }
            }
        }

        // When M1 VXLAN is disabled (bare IPv4 multi-VIP test mode), populate VIP routes on switches
        if (!jakiroFlags.enableM1Vxlan)
        {
            for (auto swIt = topology->switches_begin(); swIt != topology->switches_end(); ++swIt)
            {
                Ptr<Ipv4GlobalRouting> swGr =
                    (*swIt)->GetObject<GlobalRouter>()->GetRoutingProtocol();
                uint32_t baseNRoutes = swGr->GetNRoutes();
                for (const auto& dstVnic : allVnics)
                {
                    if (dstVnic.vip == dstVnic.hostPip)
                    {
                        continue;
                    }
                    for (uint32_t r = 0; r < baseNRoutes; ++r)
                    {
                        Ipv4RoutingTableEntry* entry = swGr->GetRoute(r);
                        if (entry->IsHost() && entry->GetDest() == dstVnic.hostPip)
                        {
                            swGr->AddHostRouteTo(dstVnic.vip, entry->GetInterface());
                        }
                    }
                }
            }
        }

        // 5. Schedule dynamic control-plane events via ScheduleWithContext (DESIGN.md Section 4)
        if (jObj.find("events") != jObj.end() && jObj.find("events")->value().is_array())
        {
            for (const auto& evVal : jObj.find("events")->value().as_array())
            {
                const boost::json::object& evObj = evVal.as_object();
                Time evTime = Time(JsonGetStringOrRaise(evObj, "time", "event missing time"));
                std::string evType = JsonGetStringOrRaise(evObj, "type", "event missing type");
                if ((!jakiroFlags.enableM4SgNft && (evType == "addSgRule" || evType == "upsertSgRule" ||
                                                     evType == "removeSgRule")) ||
                    (!jakiroFlags.enableM2Dhtb && evType == "updateVnicQoS"))
                {
                    continue;
                }
                if (evType == "addSgRule" || evType == "upsertSgRule")
                {
                    const boost::json::object& rSource =
                        (evObj.find("rule") != evObj.end() && evObj.find("rule")->value().is_object())
                            ? evObj.find("rule")->value().as_object()
                            : evObj;
                    SgRule rule = parseSgRuleObj(rSource);
                    if (evObj.find("hostNode") != evObj.end())
                    {
                        uint32_t hIdx =
                            static_cast<uint32_t>(ConvertToUint(evObj.find("hostNode")->value()));
                        Ptr<Node> targetNode = topology->GetNode(hIdx).nodePtr;
                        Ptr<JakiroTrafficControl> tc =
                            targetNode->GetObject<JakiroTrafficControl>();
                        Simulator::ScheduleWithContext(targetNode->GetId(),
                                                       evTime,
                                                       &JakiroTrafficControl::UpsertSgRule,
                                                       tc,
                                                       rule,
                                                       true);
                    }
                    else
                    {
                        for (uint32_t nIdx = 0; nIdx < topology->GetNNodes(); ++nIdx)
                        {
                            if (!topology->IsHost(nIdx))
                            {
                                continue;
                            }
                            Ptr<Node> targetNode = topology->GetNode(nIdx).nodePtr;
                            Ptr<JakiroTrafficControl> tc =
                                targetNode->GetObject<JakiroTrafficControl>();
                            Simulator::ScheduleWithContext(targetNode->GetId(),
                                                           evTime,
                                                           &JakiroTrafficControl::UpsertSgRule,
                                                           tc,
                                                           rule,
                                                           true);
                        }
                    }
                    continue;
                }
                if (evType == "removeSgRule")
                {
                    uint32_t ruleId = static_cast<uint32_t>(
                        ConvertToUint(JsonGetFieldOrRaise(evObj, "ruleId", "event missing ruleId")
                                          ->value()));
                    if (evObj.find("hostNode") != evObj.end())
                    {
                        uint32_t hIdx =
                            static_cast<uint32_t>(ConvertToUint(evObj.find("hostNode")->value()));
                        Ptr<Node> targetNode = topology->GetNode(hIdx).nodePtr;
                        Ptr<JakiroTrafficControl> tc =
                            targetNode->GetObject<JakiroTrafficControl>();
                        Simulator::ScheduleWithContext(targetNode->GetId(),
                                                       evTime,
                                                       &JakiroTrafficControl::RemoveSgRule,
                                                       tc,
                                                       ruleId,
                                                       true);
                    }
                    else
                    {
                        for (uint32_t nIdx = 0; nIdx < topology->GetNNodes(); ++nIdx)
                        {
                            if (!topology->IsHost(nIdx))
                            {
                                continue;
                            }
                            Ptr<Node> targetNode = topology->GetNode(nIdx).nodePtr;
                            Ptr<JakiroTrafficControl> tc =
                                targetNode->GetObject<JakiroTrafficControl>();
                            Simulator::ScheduleWithContext(targetNode->GetId(),
                                                           evTime,
                                                           &JakiroTrafficControl::RemoveSgRule,
                                                           tc,
                                                           ruleId,
                                                           true);
                        }
                    }
                    continue;
                }

                uint32_t hostIdx =
                    static_cast<uint32_t>(ConvertToUint(JsonGetFieldOrRaise(evObj,
                                                                            "hostNode",
                                                                            "event missing hostNode")
                                                            ->value()));
                Ptr<Node> targetNode = topology->GetNode(hostIdx).nodePtr;
                Ptr<JakiroTrafficControl> tc = targetNode->GetObject<JakiroTrafficControl>();
                uint16_t vnicId = 0;
                if (evObj.find("vnicId") != evObj.end())
                {
                    vnicId = static_cast<uint16_t>(ConvertToUint(evObj.find("vnicId")->value()));
                }

                if (evType == "updateVnicQoS")
                {
                    uint64_t bwBps =
                        ParseDataRate(JsonGetStringOrRaise(evObj, "bw", "event missing bw"))
                            .GetBitRate();
                    double rw = (evObj.find("roceWeight") != evObj.end())
                                    ? ConvertToDouble(evObj.find("roceWeight")->value())
                                    : 0.6;
                    double tw = (evObj.find("tcpWeight") != evObj.end())
                                    ? ConvertToDouble(evObj.find("tcpWeight")->value())
                                    : 0.4;
                    Simulator::ScheduleWithContext(
                        targetNode->GetId(),
                        evTime,
                        &JakiroTrafficControl::UpdateVnicBandwidthAndWeights,
                        tc,
                        vnicId,
                        bwBps,
                        rw,
                        tw);
                }
                else if (evType == "updateVnicTxShaper")
                {
                    uint64_t shaperBps =
                        ParseDataRate(
                            JsonGetStringOrRaise(evObj, "txShaper", "event missing txShaper"))
                            .GetBitRate();
                    Simulator::ScheduleWithContext(targetNode->GetId(),
                                                   evTime,
                                                   &JakiroTrafficControl::UpdateVnicTxShaper,
                                                   tc,
                                                   vnicId,
                                                   shaperBps);
                }
                else if (evType == "updateHostRoceRateCap")
                {
                    DataRate cap =
                        ParseDataRate(JsonGetStringOrRaise(evObj, "rateCap", "event missing rateCap"));
                    Simulator::ScheduleWithContext(targetNode->GetId(),
                                                   evTime,
                                                   MakeEvent([targetNode, cap]() {
                                                       Ptr<RoCEv2L4Protocol> rProto =
                                                           targetNode->GetObject<RoCEv2L4Protocol>();
                                                       if (rProto)
                                                       {
                                                           rProto->SetAllSocketsRateCap(cap);
                                                       }
                                                   }));
                }
            }
        }
    }

    // Apply optional UE 1.1 switch hardware capabilities (Packet Trimming & CSIG max(Delay))
    if (configObj.find("uetSwitchConfig") != configObj.end() &&
        configObj.at("uetSwitchConfig").is_object())
    {
        const boost::json::object& uSw = configObj.at("uetSwitchConfig").as_object();
        bool enableTrim = false;
        uint32_t trimThreshBytes = 0;
        uint8_t trimHighPriority = 7;
        bool enableCsig = false;
        bool csigQuantized = false;
        bool disableLastHopUetEcn = false;
        JsonCallIfExistsBool(uSw, "disableLastHopUetEcn", [&](bool v) { disableLastHopUetEcn = v; });
        JsonCallIfExistsBool(uSw, "enableTrim", [&](bool v) { enableTrim = v; });
        if (uSw.find("trimThreshBytes") != uSw.end())
        {
            trimThreshBytes = static_cast<uint32_t>(ConvertToUint(uSw.at("trimThreshBytes")));
        }
        if (uSw.find("trimHighPriority") != uSw.end())
        {
            trimHighPriority = static_cast<uint8_t>(ConvertToUint(uSw.at("trimHighPriority")));
        }
        JsonCallIfExistsBool(uSw, "enableCsig", [&](bool v) { enableCsig = v; });
        JsonCallIfExistsBool(uSw, "csigQuantized", [&](bool v) { csigQuantized = v; });

        for (auto swIt = topology->switches_begin(); swIt != topology->switches_end(); ++swIt)
        {
            Ptr<DcbTrafficControl> swTc = (*swIt)->GetObject<DcbTrafficControl>();
            if (swTc != nullptr)
            {
                swTc->SetDisableLastHopUetEcn(disableLastHopUetEcn);
                swTc->SetEnableTrim(enableTrim);
                swTc->SetTrimThreshBytes(trimThreshBytes);
                swTc->SetTrimHighPriority(trimHighPriority);
                swTc->SetEnableCsig(enableCsig);
                swTc->SetCsigQuantized(csigQuantized);
            }
        }
    }

    return topology;
}

} // namespace json_util

} // namespace ns3
