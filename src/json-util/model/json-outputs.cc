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
#include "json-outputs.h"

#include "ns3/dcb-traffic-control.h"
#include "ns3/dcb-traffic-gen-application.h"
#include "ns3/fifo-queue-disc-ecn.h"
#include "ns3/jakiro-traffic-control.h"
#include "ns3/json-utils.h"
#include "ns3/ppfc-pausable-queue-disc.h"
#include "ns3/rocev2-dcqcn.h"
#include "ns3/rocev2-oscar.h"
#include "ns3/rocev2-powertcp.h"
#include "ns3/rocev2-prioplus-swift.h"
#include "ns3/rocev2-hpcc.h"
#include "ns3/rocev2-swift.h"
#include "ns3/rocev2-timely.h"
#include "ns3/uet-l4-protocol.h"

#include <fstream>
#include <iostream>
#include <map>
#include <numeric>
#include <time.h>

namespace ns3
{

NS_LOG_COMPONENT_DEFINE("JsonUtil");

namespace json_util
{

std::ofstream
CreateOutputFile(boost::json::object& conf, std::string confFileName)
{
    /**
     * If the output file name has *, we will replace it with the config file name.
     * For example, if the output file is output/\*-test and the config file name is
     * config/subfolder/config.json, the output file will be output/subfolder/config-test.json
     * Note that use this feature need to ensure the config file is in config/ folder.
     */
    std::string outputFile =
        conf["outputFile"].get_object().find("resultFile")->value().as_string().c_str();
    // Check if the output file name has *
    if (outputFile.find("*") != std::string::npos)
    {
        // Replace the * with the config file name with the content between "config/" and ".json"
        /**
         * If the confFileName start with a slash, it is a absolute path, we use the path behind
         * "config/". To resolve this case, we assume the config is in the "config/" folder.
         */
        std::string confFileNameWithoutPathAndSuffix;
        if (confFileName.find("config/") != std::string::npos)
        {
            confFileNameWithoutPathAndSuffix =
                confFileName.substr(confFileName.find("config/") + 7);
            confFileNameWithoutPathAndSuffix = confFileNameWithoutPathAndSuffix.substr(
                0,
                confFileNameWithoutPathAndSuffix.find(".json"));
        }
        else
        {
            NS_FATAL_ERROR(
                "The config file name does not contain 'config/' when the output wildcard is used");
        }
        outputFile.replace(outputFile.find("*"), 1, confFileNameWithoutPathAndSuffix);
    }

    // If the folder of the output file does not exist, create it
    std::string outputFolder = outputFile.substr(0, outputFile.find_last_of('/'));
    if (!outputFolder.empty())
    {
        std::string command = "mkdir -p " + outputFolder;
        // Use the return value to avoid the warning of unused return value
        int ret = system(command.c_str());
        // Check if the folder is created successfully
        if (ret != 0)
        {
            NS_FATAL_ERROR("Cannot create folder " << outputFolder);
        }
    }

    std::ofstream ofs(outputFile);
    if (!ofs.is_open())
    {
        NS_FATAL_ERROR("Cannot open file " << outputFile);
    }

    return ofs;
}

void
OutputStats(boost::json::object& conf,
            ApplicationContainer& apps,
            Ptr<DcTopology> topology,
            std::string confFileName)
{
    std::ofstream ofs = CreateOutputFile(conf, confFileName);

    boost::json::object outputObj;
    outputObj["config"] = conf;
    std::shared_ptr<boost::json::object> appStatsObj = ConstructAppStatsObj(apps);
    outputObj["overallStatistics"] = appStatsObj->find("overallStatistics")->value();

    // Construct flow statistics
    FlowStatsObjMap mFlowStatsObjs;
    ConstructSenderFlowStats(apps, mFlowStatsObjs);
    ConstructRealTimeFlowStats(apps, mFlowStatsObjs);
    boost::json::array flowStatsArray;
    uint32_t flowId = 0;
    for (auto kvPair : mFlowStatsObjs)
    {
        // Replace the flow id at the beginning of the object
        kvPair.second->find("flowId")->value() = flowId++;
        flowStatsArray.emplace_back(*kvPair.second);
        // std::cout << "Flow " << flowId << " statistics" << std::endl;
    }
    outputObj["flowStatistics"] = flowStatsArray;

    // Construct switch statistics
    boost::json::object switchStatsObj;
    Time startTime =
        NanoSeconds(outputObj["overallStatistics"].as_object().find("startTimeNs")->value().as_int64());
    Time finishTime =
        NanoSeconds(outputObj["overallStatistics"].as_object().find("finishTimeNs")->value().as_int64());
    BooleanValue enablePPfc = BooleanValue(false);
    GlobalValue::GetValueByNameFailSafe("PPfcEnabled", enablePPfc);
    if (enablePPfc.Get() == true)
    {
        ConstructPPFCSwitchStats(topology, switchStatsObj, startTime, finishTime);
    }
    else
    {
        ConstructSwitchStats(topology, switchStatsObj, startTime, finishTime);
    }
    outputObj["switchStatistics"] = switchStatsObj.find("switchStats")->value();

    // Aggregate lightweight PFC pause count/duration & switch queue/drop metrics across all nodes
    {
        uint64_t hostPfcPauses = 0;
        uint64_t hostPfcDurationNs = 0;
        uint64_t switchPfcPauses = 0;
        uint64_t switchPfcDurationNs = 0;
        boost::json::array sharedPools;
        uint64_t switchMmuDropPkts = 0;
        uint64_t switchMmuDropBytes = 0;
        uint64_t switchQdiscDropPkts = 0;
        uint64_t switchQdiscDropBytes = 0;
        uint64_t switchTrimPkts = 0;
        uint64_t switchTrimSavedBytes = 0;
        uint64_t switchCsigMarkedPkts = 0;
        uint32_t switchCsigMaxDelayNs = 0;
        uint32_t maxSwitchQueueBytes = 0;

        for (uint32_t nIdx = 0; nIdx < topology->GetNNodes(); ++nIdx)
        {
            Ptr<Node> node = topology->GetNode(nIdx).nodePtr;
            const bool isHost = topology->IsHost(nIdx);
            if (!isHost)
            {
                Ptr<DcbTrafficControl> swTc = node->GetObject<DcbTrafficControl>();
                if (swTc)
                {
                    sharedPools.emplace_back(swTc->GetSharedPoolBytes());
                    switchMmuDropPkts += swTc->GetTotalMmuDropPkts();
                    switchMmuDropBytes += swTc->GetTotalMmuDropBytes();
                    switchTrimPkts += swTc->GetTrimPkts();
                    switchTrimSavedBytes += swTc->GetTrimSavedBytes();
                    switchCsigMarkedPkts += swTc->GetCsigMarkedPkts();
                    switchCsigMaxDelayNs =
                        std::max(switchCsigMaxDelayNs, swTc->GetCsigMaxDelayNs());
                }
            }
            for (uint32_t devi = 0; devi < node->GetNDevices(); ++devi)
            {
                Ptr<DcbNetDevice> dev = DynamicCast<DcbNetDevice>(node->GetDevice(devi));
                if (!dev)
                {
                    continue;
                }
                Ptr<PausableQueueDisc> pqd = dev->GetQueueDisc();
                if (!pqd)
                {
                    continue;
                }
                auto pStats = pqd->GetStats();
                for (std::size_t p = 0; p < pStats->nPfcPauseCount.size(); ++p)
                {
                    if (isHost)
                    {
                        hostPfcPauses += pStats->nPfcPauseCount[p];
                        hostPfcDurationNs += pStats->nPfcPauseDurationNs[p];
                    }
                    else
                    {
                        switchPfcPauses += pStats->nPfcPauseCount[p];
                        switchPfcDurationNs += pStats->nPfcPauseDurationNs[p];
                    }
                }
                if (!isHost)
                {
                    for (uint32_t q = 0; q < pqd->GetNQueueDiscClasses(); ++q)
                    {
                        Ptr<QueueDisc> innerQd = pqd->GetQueueDiscClass(q)->GetQueueDisc();
                        if (innerQd)
                        {
                            const auto qdSt = innerQd->QueueDisc::GetStats();
                            switchQdiscDropPkts += qdSt.nTotalDroppedPackets;
                            switchQdiscDropBytes += qdSt.nTotalDroppedBytes;
                        }
                    }
                    for (const auto& qs : pStats->vQueueStats)
                    {
                        maxSwitchQueueBytes = std::max(maxSwitchQueueBytes, qs->nMaxQLengthBytes);
                    }
                }
            }
        }
        auto& ov = outputObj["overallStatistics"].as_object();
        ov["switchSharedPoolsBytes"] = sharedPools;
        ov["hostPfcPauseCount"] = hostPfcPauses;
        ov["hostPfcPauseDurationNs"] = hostPfcDurationNs;
        ov["switchPfcPauseCount"] = switchPfcPauses;
        ov["switchPfcPauseDurationNs"] = switchPfcDurationNs;
        ov["totalPfcPauseCount"] = hostPfcPauses + switchPfcPauses;
        ov["totalPfcPauseDurationNs"] = hostPfcDurationNs + switchPfcDurationNs;
        ov["switchMmuDropPkts"] = switchMmuDropPkts;
        ov["switchMmuDropBytes"] = switchMmuDropBytes;
        ov["switchQdiscDropPkts"] = switchQdiscDropPkts;
        ov["switchQdiscDropBytes"] = switchQdiscDropBytes;
        ov["totalSwitchDropPkts"] = switchMmuDropPkts + switchQdiscDropPkts;
        ov["totalSwitchDropBytes"] = switchMmuDropBytes + switchQdiscDropBytes;
        ov["switchTrimPkts"] = switchTrimPkts;
        ov["switchTrimSavedBytes"] = switchTrimSavedBytes;
        ov["switchCsigMarkedPkts"] = switchCsigMarkedPkts;
        ov["switchCsigMaxDelayNs"] = switchCsigMaxDelayNs;
        ov["maxSwitchQueueBytes"] = maxSwitchQueueBytes;

        // Export UET statistics if UetL4Protocol is installed on any host
        bool hasUet = false;
        UetNodeStats uetAgg{};
        boost::json::array uetHostsArray;
        for (uint32_t nIdx = 0; nIdx < topology->GetNNodes(); ++nIdx)
        {
            if (!topology->IsHost(nIdx))
            {
                continue;
            }
            Ptr<UetL4Protocol> uetL4 = topology->GetNode(nIdx).nodePtr->GetObject<UetL4Protocol>();
            if (!uetL4)
            {
                continue;
            }
            hasUet = true;
            UetNodeStats st = uetL4->CollectNodeStats();
            uetAgg.lbPenaltyCount += st.lbPenaltyCount;
            uetAgg.lbNaturalChanges += st.lbNaturalChanges;
            uetAgg.lbPathChanges += st.lbPathChanges;
            uetAgg.invalidPathChanges += st.invalidPathChanges;
            uetAgg.unresolvedPathChanges += st.unresolvedPathChanges;
            uetAgg.pendingRetxBytes += st.pendingRetxBytes;
            uetAgg.inflightPkts += st.inflightPkts;
            uetAgg.creditTimeoutCount += st.creditTimeoutCount;
            uetAgg.dataTxPkts += st.dataTxPkts;
            uetAgg.dataTxBytes += st.dataTxBytes;
            uetAgg.retxPkts += st.retxPkts;
            uetAgg.retxBytes += st.retxBytes;
            uetAgg.ackTxPkts += st.ackTxPkts;
            uetAgg.ackRxPkts += st.ackRxPkts;
            uetAgg.ackEcnRxPkts += st.ackEcnRxPkts;
            uetAgg.nackTxPkts += st.nackTxPkts;
            uetAgg.nackRxPkts += st.nackRxPkts;
            uetAgg.trimNackRxPkts += st.trimNackRxPkts;
            uetAgg.lastHopTrimNackRxPkts += st.lastHopTrimNackRxPkts;
            uetAgg.creditCpTxPkts += st.creditCpTxPkts;
            uetAgg.creditCpRxPkts += st.creditCpRxPkts;
            uetAgg.creditReqTxPkts += st.creditReqTxPkts;
            uetAgg.creditReqRxPkts += st.creditReqRxPkts;
            uetAgg.rtoLossCount += st.rtoLossCount;
            uetAgg.rxDataPkts += st.rxDataPkts;
            uetAgg.rxDupDataPkts += st.rxDupDataPkts;
            uetAgg.rxDeliveredBytes += st.rxDeliveredBytes;
            uetAgg.rxTrimmedPkts += st.rxTrimmedPkts;
            uetAgg.rxCsigValidPkts += st.rxCsigValidPkts;
            uetAgg.maxObservedCsigDelayNs =
                std::max(uetAgg.maxObservedCsigDelayNs, st.maxObservedCsigDelayNs);
            uetAgg.lbEntropySwitchCount += st.lbEntropySwitchCount;
            uetAgg.validLbSwitchCount += st.validLbSwitchCount;
            uetAgg.invalidLbSwitchCount += st.invalidLbSwitchCount;
            uetAgg.invalidLbDhtbSwitchCount += st.invalidLbDhtbSwitchCount;
            uetAgg.invalidLbLastHopSwitchCount += st.invalidLbLastHopSwitchCount;
            uetAgg.activeCccCount += st.activeCccCount;
            uetAgg.totalPdcCount += st.totalPdcCount;
            if (st.firstLbSwitchNs > 0 &&
                (uetAgg.firstLbSwitchNs == 0 || st.firstLbSwitchNs < uetAgg.firstLbSwitchNs))
            {
                uetAgg.firstLbSwitchNs = st.firstLbSwitchNs;
            }
            if (st.lastLbSwitchNs > uetAgg.lastLbSwitchNs)
            {
                uetAgg.lastLbSwitchNs = st.lastLbSwitchNs;
            }
            uetHostsArray.emplace_back(boost::json::object{
                {"hostNode", nIdx},
                {"dataTxPkts", st.dataTxPkts},
                {"dataTxBytes", st.dataTxBytes},
                {"retxPkts", st.retxPkts},
                {"rxDeliveredBytes", st.rxDeliveredBytes},
                {"rxTrimmedPkts", st.rxTrimmedPkts},
                {"creditCpTxPkts", st.creditCpTxPkts},
                {"creditCpRxPkts", st.creditCpRxPkts},
                {"lbEntropySwitchCount", st.lbEntropySwitchCount},
                {"invalidLbSwitchCount", st.invalidLbSwitchCount},
                {"activeCccCount", st.activeCccCount},
                {"totalPdcCount", st.totalPdcCount}});
        }
        if (hasUet)
        {
            double activeMs =
                (finishTime > startTime) ? (finishTime - startTime).GetSeconds() * 1000.0 : 0.0;
            double switchPerMs = (activeMs > 1e-6)
                                     ? (static_cast<double>(uetAgg.lbEntropySwitchCount) / activeMs)
                                     : 0.0;
            double invalidSwitchPerMs =
                (activeMs > 1e-6)
                    ? (static_cast<double>(uetAgg.invalidLbSwitchCount) / activeMs)
                    : 0.0;
            outputObj["uetStatistics"] = boost::json::object{
                {"summary",
                 boost::json::object{
                     {"switchTrimPkts", switchTrimPkts},
                     {"switchTrimSavedBytes", switchTrimSavedBytes},
                     {"switchCsigMarkedPkts", switchCsigMarkedPkts},
                     {"switchCsigMaxDelayNs", switchCsigMaxDelayNs},
                     {"dataTxPkts", uetAgg.dataTxPkts},
                     {"dataTxBytes", uetAgg.dataTxBytes},
                     {"retxPkts", uetAgg.retxPkts},
                     {"retxBytes", uetAgg.retxBytes},
                     {"ackTxPkts", uetAgg.ackTxPkts},
                     {"ackRxPkts", uetAgg.ackRxPkts},
                     {"ackEcnRxPkts", uetAgg.ackEcnRxPkts},
                     {"nackTxPkts", uetAgg.nackTxPkts},
                     {"nackRxPkts", uetAgg.nackRxPkts},
                     {"trimNackRxPkts", uetAgg.trimNackRxPkts},
                     {"lastHopTrimNackRxPkts", uetAgg.lastHopTrimNackRxPkts},
                     {"creditCpTxPkts", uetAgg.creditCpTxPkts},
                     {"creditCpRxPkts", uetAgg.creditCpRxPkts},
                     {"creditReqTxPkts", uetAgg.creditReqTxPkts},
                     {"creditReqRxPkts", uetAgg.creditReqRxPkts},
                     {"rtoLossCount", uetAgg.rtoLossCount},
                     {"rxDataPkts", uetAgg.rxDataPkts},
                     {"rxDupDataPkts", uetAgg.rxDupDataPkts},
                     {"rxDeliveredBytes", uetAgg.rxDeliveredBytes},
                     {"rxTrimmedPkts", uetAgg.rxTrimmedPkts},
                     {"rxCsigValidPkts", uetAgg.rxCsigValidPkts},
                     {"maxObservedCsigDelayNs", uetAgg.maxObservedCsigDelayNs},
                     {"lbPenaltyCount", uetAgg.lbPenaltyCount},
                     {"lbNaturalChanges", uetAgg.lbNaturalChanges},
                     {"lbPathChanges", uetAgg.lbPathChanges},
                     {"invalidPathChanges", uetAgg.invalidPathChanges},
                     {"unresolvedPathChanges", uetAgg.unresolvedPathChanges},
                     {"pendingRetxBytes", uetAgg.pendingRetxBytes},
                     {"inflightPkts", uetAgg.inflightPkts},
                     {"creditTimeoutCount", uetAgg.creditTimeoutCount},
                     {"lbEntropySwitchCount", uetAgg.lbEntropySwitchCount},
                     {"validLbSwitchCount", uetAgg.validLbSwitchCount},
                     {"invalidLbSwitchCount", uetAgg.invalidLbSwitchCount},
                     {"invalidLbDhtbSwitchCount", uetAgg.invalidLbDhtbSwitchCount},
                     {"invalidLbLastHopSwitchCount", uetAgg.invalidLbLastHopSwitchCount},
                     {"lbEntropySwitchPerMs", switchPerMs},
                     {"invalidLbSwitchPerMs", invalidSwitchPerMs},
                     {"activeCccCount", uetAgg.activeCccCount},
                     {"totalPdcCount", uetAgg.totalPdcCount}}},
                {"hosts", uetHostsArray}};
        }
    }

    // Export Jakiro statistics if JakiroTrafficControl is active on any host
    boost::json::array jakiroVnicsArray;
    boost::json::array jakiroHostsArray;
    JakiroVnicStats agg{};
    uint64_t totalNftEntries = 0;
    uint64_t totalRcftEntries = 0;
    uint64_t totalVltEntries = 0;
    uint64_t totalFlatEntries = 0;
    uint64_t allocatedFlatEntries = 0;
    bool hasJakiro = false;
    for (uint32_t nIdx = 0; nIdx < topology->GetNNodes(); ++nIdx)
    {
        if (!topology->IsHost(nIdx))
        {
            continue;
        }
        Ptr<Node> hostNode = topology->GetNode(nIdx).nodePtr;
        Ptr<JakiroTrafficControl> tc = hostNode->GetObject<JakiroTrafficControl>();
        if (!tc || !tc->GetConfigFlags().enabled)
        {
            continue;
        }
        hasJakiro = true;
        tc->FlushThroughputSamples();
        uint32_t hostRcftEntries = 0;
        for (const auto& vnicPtr : tc->GetVnics())
        {
            hostRcftEntries += vnicPtr->GetTotalRcftEntryCount();
        }
        totalNftEntries += tc->GetNftEntryCount();
        totalRcftEntries += hostRcftEntries;
        totalVltEntries += tc->GetVltTable().Size();
        const auto validFlat = tc->GetFlatMegaflowEntryCount();
        const auto allocatedFlat = tc->GetFlatMegaflowAllocatedCount();
        totalFlatEntries += validFlat;
        allocatedFlatEntries += allocatedFlat;
        jakiroHostsArray.emplace_back(boost::json::object{
            {"hostNode", nIdx},
            {"offloadMode",
             (tc->GetOffloadMode() == JakiroOffloadMode::FLAT_FULL_UPCALL)
                 ? "FLAT_FULL_UPCALL"
                 : "SEQUENTIAL_PROACTIVE"},
            {"sgRuleCount", tc->GetSgRuleCount()},
            {"nftActiveEntries", tc->GetNftEntryCount()},
            {"rcftActiveEntries", hostRcftEntries},
            {"vltActiveEntries", tc->GetVltTable().Size()},
            {"flatMegaflowActiveEntries", validFlat},
            {"flatMegaflowAllocatedEntries", allocatedFlat},
            {"flatMegaflowPendingEntries", allocatedFlat - validFlat}});
        for (const auto& vnicPtr : tc->GetVnics())
        {
            const JakiroVnicStats& st = vnicPtr->Stats();
            agg.tcpTxPkts += st.tcpTxPkts;
            agg.tcpTxBytes += st.tcpTxBytes;
            agg.tcpRxPkts += st.tcpRxPkts;
            agg.tcpRxBytes += st.tcpRxBytes;
            agg.roceTxPkts += st.roceTxPkts;
            agg.roceTxBytes += st.roceTxBytes;
            agg.roceRxPkts += st.roceRxPkts;
            agg.roceRxBytes += st.roceRxBytes;
            agg.vxlanEncapPkts += st.vxlanEncapPkts;
            agg.vxlanDecapPkts += st.vxlanDecapPkts;
            agg.outerEctMarkedPkts += st.outerEctMarkedPkts;
            agg.innerEcnInheritedPkts += st.innerEcnInheritedPkts;
            agg.rfc6040Drops += st.rfc6040Drops;
            agg.vltHits += st.vltHits;
            agg.vltMisses += st.vltMisses;
            agg.qosPassPkts += st.qosPassPkts;
            agg.qosEcnMarkPkts += st.qosEcnMarkPkts;
            agg.qosDropPkts += st.qosDropPkts;
            agg.txShaperDropPkts += st.txShaperDropPkts;
            agg.rxQueueEnqPkts += st.rxQueueEnqPkts;
            agg.rxQueueDropTcpPkts += st.rxQueueDropTcpPkts;
            agg.rxQueueDropRocePkts += st.rxQueueDropRocePkts;
            agg.rxQueueEcnMarkPkts += st.rxQueueEcnMarkPkts;
            agg.rxQueuePeakBytes = std::max(agg.rxQueuePeakBytes, st.rxQueuePeakBytes);
            agg.rxQueueRoceDeliveredPkts += st.rxQueueRoceDeliveredPkts;
            agg.rxQueueRoceDelaySumNs += st.rxQueueRoceDelaySumNs;
            agg.rxQueueRoceMaxDelayNs =
                std::max(agg.rxQueueRoceMaxDelayNs, st.rxQueueRoceMaxDelayNs);
            agg.rxQueueTcpDeliveredPkts += st.rxQueueTcpDeliveredPkts;
            agg.rxQueueTcpDelaySumNs += st.rxQueueTcpDelaySumNs;
            agg.rcftHits += st.rcftHits;
            agg.rcftMisses += st.rcftMisses;
            agg.rcftQuotaDrops += st.rcftQuotaDrops;
            agg.rcftAgedEvictions += st.rcftAgedEvictions;
            agg.qpcCachePenaltyDrops += st.qpcCachePenaltyDrops;
            agg.sgAllowPkts += st.sgAllowPkts;
            agg.sgDropPkts += st.sgDropPkts;
            agg.nftHits += st.nftHits;
            agg.nftMisses += st.nftMisses;
            agg.upcallPkts += st.upcallPkts;
            agg.upcallDrops += st.upcallDrops;

            std::ostringstream vipOss;
            vipOss << vnicPtr->GetVip();
            std::ostringstream pipOss;
            pipOss << tc->GetHostPip();

            boost::json::array tsArray;
            for (const auto& smp : vnicPtr->GetThroughputSamples())
            {
                tsArray.emplace_back(boost::json::object{{"timeNs", smp.timeNs},
                                                         {"windowNs", smp.windowNs},
                                                         {"roceTxBps", smp.roceTxBps},
                                                         {"roceRxBps", smp.roceRxBps},
                                                         {"uetDeliveredBytes", smp.uetDeliveredBytes},
                                                         {"uetTrimWireBytes", smp.uetTrimWireBytes},
                                                         {"uetDupBytes", smp.uetDupBytes},
                                                         {"tcpTxBps", smp.tcpTxBps},
                                                         {"tcpRxBps", smp.tcpRxBps}});
            }

            jakiroVnicsArray.emplace_back(boost::json::object{
                {"hostNode", nIdx},
                {"vnicId", vnicPtr->GetVnicId()},
                {"name", vnicPtr->GetName()},
                {"vni", vnicPtr->GetVni()},
                {"hostPip", pipOss.str()},
                {"vip", vipOss.str()},
                {"tcpTxPkts", st.tcpTxPkts},
                {"tcpTxBytes", st.tcpTxBytes},
                {"tcpRxPkts", st.tcpRxPkts},
                {"tcpRxBytes", st.tcpRxBytes},
                {"roceTxPkts", st.roceTxPkts},
                {"roceTxBytes", st.roceTxBytes},
                {"roceRxPkts", st.roceRxPkts},
                {"roceRxBytes", st.roceRxBytes},
                {"vxlanEncapPkts", st.vxlanEncapPkts},
                {"vxlanDecapPkts", st.vxlanDecapPkts},
                {"outerEctMarkedPkts", st.outerEctMarkedPkts},
                {"innerEcnInheritedPkts", st.innerEcnInheritedPkts},
                {"rfc6040Drops", st.rfc6040Drops},
                {"vltHits", st.vltHits},
                {"vltMisses", st.vltMisses},
                {"qosPassPkts", st.qosPassPkts},
                {"qosEcnMarkPkts", st.qosEcnMarkPkts},
                {"qosDropPkts", st.qosDropPkts},
                {"txShaperDropPkts", st.txShaperDropPkts},
                {"rxQueueEnqPkts", st.rxQueueEnqPkts},
                {"rxQueueDropTcpPkts", st.rxQueueDropTcpPkts},
                {"rxQueueDropRocePkts", st.rxQueueDropRocePkts},
                {"rxQueueEcnMarkPkts", st.rxQueueEcnMarkPkts},
                {"rxQueuePeakBytes", st.rxQueuePeakBytes},
                {"rxQueueRoceAvgDelayUs",
                 st.rxQueueRoceDeliveredPkts > 0
                     ? (static_cast<double>(st.rxQueueRoceDelaySumNs) /
                        static_cast<double>(st.rxQueueRoceDeliveredPkts) / 1000.0)
                     : 0.0},
                {"rxQueueRoceMaxDelayUs", static_cast<double>(st.rxQueueRoceMaxDelayNs) / 1000.0},
                {"rxQueueTcpAvgDelayUs",
                 st.rxQueueTcpDeliveredPkts > 0
                     ? (static_cast<double>(st.rxQueueTcpDelaySumNs) /
                        static_cast<double>(st.rxQueueTcpDeliveredPkts) / 1000.0)
                     : 0.0},
                {"rcftCapacity", vnicPtr->GetRcftCapacity()},
                {"rcftHits", st.rcftHits},
                {"rcftMisses", st.rcftMisses},
                {"rcftQuotaDrops", st.rcftQuotaDrops},
                {"rcftAgedEvictions", st.rcftAgedEvictions},
                {"qpcCachePenaltyDrops", st.qpcCachePenaltyDrops},
                {"sgAllowPkts", st.sgAllowPkts},
                {"sgDropPkts", st.sgDropPkts},
                {"nftHits", st.nftHits},
                {"nftMisses", st.nftMisses},
                {"upcallPkts", st.upcallPkts},
                {"upcallDrops", st.upcallDrops},
                {"throughputSeries", tsArray}});
        }
    }
    if (hasJakiro)
    {
        outputObj["jakiroStatistics"] = boost::json::object{
            {"summary",
             boost::json::object{{"tcpTxPkts", agg.tcpTxPkts},
                                 {"tcpTxBytes", agg.tcpTxBytes},
                                 {"tcpRxPkts", agg.tcpRxPkts},
                                 {"tcpRxBytes", agg.tcpRxBytes},
                                 {"roceTxPkts", agg.roceTxPkts},
                                 {"roceTxBytes", agg.roceTxBytes},
                                 {"roceRxPkts", agg.roceRxPkts},
                                 {"roceRxBytes", agg.roceRxBytes},
                                 {"vxlanEncapPkts", agg.vxlanEncapPkts},
                                 {"vxlanDecapPkts", agg.vxlanDecapPkts},
                                 {"outerEctMarkedPkts", agg.outerEctMarkedPkts},
                                 {"innerEcnInheritedPkts", agg.innerEcnInheritedPkts},
                                 {"rfc6040Drops", agg.rfc6040Drops},
                                 {"vltHits", agg.vltHits},
                                 {"vltMisses", agg.vltMisses},
                                 {"qosPassPkts", agg.qosPassPkts},
                                 {"qosEcnMarkPkts", agg.qosEcnMarkPkts},
                                 {"qosDropPkts", agg.qosDropPkts},
                                 {"txShaperDropPkts", agg.txShaperDropPkts},
                                 {"rxQueueEnqPkts", agg.rxQueueEnqPkts},
                                 {"rxQueueDropTcpPkts", agg.rxQueueDropTcpPkts},
                                 {"rxQueueDropRocePkts", agg.rxQueueDropRocePkts},
                                 {"rxQueueEcnMarkPkts", agg.rxQueueEcnMarkPkts},
                                 {"rxQueuePeakBytes", agg.rxQueuePeakBytes},
                                 {"rxQueueRoceMaxDelayUs",
                                  static_cast<double>(agg.rxQueueRoceMaxDelayNs) / 1000.0},
                                 {"rcftHits", agg.rcftHits},
                                 {"rcftMisses", agg.rcftMisses},
                                 {"rcftQuotaDrops", agg.rcftQuotaDrops},
                                 {"rcftAgedEvictions", agg.rcftAgedEvictions},
                                 {"qpcCachePenaltyDrops", agg.qpcCachePenaltyDrops},
                                 {"sgAllowPkts", agg.sgAllowPkts},
                                 {"sgDropPkts", agg.sgDropPkts},
                                 {"nftHits", agg.nftHits},
                                 {"nftMisses", agg.nftMisses},
                                 {"upcallPkts", agg.upcallPkts},
                                 {"upcallDrops", agg.upcallDrops},
                                 {"nftActiveEntries", totalNftEntries},
                                 {"rcftActiveEntries", totalRcftEntries},
                                 {"vltActiveEntries", totalVltEntries},
                                 {"flatMegaflowActiveEntries", totalFlatEntries},
                                 {"flatMegaflowAllocatedEntries", allocatedFlatEntries},
                                 {"flatMegaflowPendingEntries", allocatedFlatEntries - totalFlatEntries}}},
            {"hosts", jakiroHostsArray},
            {"vnics", jakiroVnicsArray}};
    }

    // Write the output object to file
    PrettyPrint(ofs, outputObj);
}

std::shared_ptr<boost::json::object>
ConstructAppStatsObj(ApplicationContainer& apps)
{
    std::shared_ptr<boost::json::object> appStatsObj = std::make_shared<boost::json::object>();
    boost::json::object overallStatsObj;

    // Variables used to calculate overall statistics
    // The start time of the first flow and the end time of the last flow
    Time startTime = Simulator::Now();
    Time finishTime = Time(0);
    uint64_t offeredBytes = 0;
    uint64_t ackedBytes = 0;
    uint64_t firstBytes = 0;
    uint64_t firstPackets = 0;
    uint64_t retxBytes = 0;
    uint64_t retxPackets = 0;
    // FCT of all flows, used to calculate the average and percentile FCT
    std::vector<Time> vFct;
    uint64_t flowCount = 0;

    for (uint32_t i = 0; i < apps.GetN(); ++i)
    {
        Ptr<DcbBaseApplication> app = DynamicCast<DcbBaseApplication>(apps.Get(i));
        if (app == nullptr)
            continue;
        auto appStats = app->GetStats();

        for (const auto& pFlowStats : appStats->mFlowStats)
        {
            const auto& flow = *pFlowStats.second;
            ++flowCount;
            startTime = std::min(startTime, flow.tStart);
            finishTime = std::max(finishTime, flow.tFct > Time(0) ? flow.tFinish : Simulator::Now());
            offeredBytes += flow.nTotalSizeBytes;
            ackedBytes += flow.nTotalDeliverBytes;
            firstBytes += flow.nTotalSentBytes - flow.retransmittedBytes;
            firstPackets += flow.nTotalSentPkts - flow.retransmittedPackets;
            retxBytes += flow.retransmittedBytes;
            retxPackets += flow.retransmittedPackets;
            if (pFlowStats.second->tFinish > pFlowStats.second->tStart &&
                pFlowStats.second->tFct > Time(0))
            {
                vFct.push_back(pFlowStats.second->tFct);
            }
        }
    }

    // Calculate overall statistics
    if (flowCount == 0)
    {
        startTime = finishTime = Time(0);
    }
    overallStatsObj["offeredPayloadBytes"] = offeredBytes;
    overallStatsObj["acknowledgedPayloadBytes"] = ackedBytes;
    overallStatsObj["firstSentPayloadBytes"] = firstBytes;
    overallStatsObj["firstSentPayloadPackets"] = firstPackets;
    overallStatsObj["retransmittedPayloadBytes"] = retxBytes;
    overallStatsObj["retransmittedPayloadPackets"] = retxPackets;
    overallStatsObj["totalThroughputBitps"] =
        finishTime > startTime ? ackedBytes * 8.0 / (finishTime - startTime).GetSeconds() : 0.0;
    overallStatsObj["totalRetxRatePkt"] = firstPackets ? double(retxPackets) / firstPackets : 0.0;
    overallStatsObj["totalRetxRateByte"] = firstBytes ? double(retxBytes) / firstBytes : 0.0;
    overallStatsObj["startTimeNs"] = startTime.GetNanoSeconds();
    overallStatsObj["finishTimeNs"] = finishTime.GetNanoSeconds();
    // Calculate average and percentile FCT
    std::sort(vFct.begin(), vFct.end());
    uint32_t nFct = vFct.size();
    overallStatsObj["flowCount"] = flowCount;
    overallStatsObj["completedFlowCount"] = nFct;
    overallStatsObj["censoredFlowCount"] = flowCount - nFct;
    if (nFct > 0)
    {
        // Average FCT is calculated by the total FCT / number of flows
        Time avgFct = std::accumulate(vFct.begin(), vFct.end(), Time(0)) / nFct;
        Time p95Fct = vFct[0.95 * nFct];
        Time p99Fct = vFct[0.99 * nFct];
        Time p999Fct = vFct[0.999 * nFct];
        overallStatsObj["avgFctNs"] = avgFct.GetNanoSeconds();
        overallStatsObj["p95FctNs"] = p95Fct.GetNanoSeconds();
        overallStatsObj["p99FctNs"] = p99Fct.GetNanoSeconds();
        overallStatsObj["p999FctNs"] = p999Fct.GetNanoSeconds();
    }
    else
    {
        overallStatsObj["avgFctNs"] = 0;
        overallStatsObj["p95FctNs"] = 0;
        overallStatsObj["p99FctNs"] = 0;
        overallStatsObj["p999FctNs"] = 0;
    }

    appStatsObj->emplace("overallStatistics", overallStatsObj);
    return appStatsObj;
}

void
ConstructSenderFlowStats(ApplicationContainer& apps, FlowStatsObjMap& mFlowStatsObjs)
{
    for (uint32_t i = 0; i < apps.GetN(); ++i)
    {
        Ptr<DcbBaseApplication> app = DynamicCast<DcbBaseApplication>(apps.Get(i));
        if (app == nullptr)
            continue;
        auto appStats = app->GetStats();

        Ptr<DcbTrafficGenApplication> tgApp = DynamicCast<DcbTrafficGenApplication>(apps.Get(i));
        std::shared_ptr<DcbTrafficGenApplication::Stats> tgAppStats;
        if (tgApp != nullptr)
        {
            // convert to DcbTrafficGenApplication::Stats
            tgAppStats =
                std::dynamic_pointer_cast<DcbTrafficGenApplication::Stats>(tgApp->GetStats());
        }

        // Per flow statistics
        auto mFlowStats = appStats->mFlowStats;
        for (auto pFlowStats : mFlowStats)
        {
            FlowIdentifier flowIdentifier = pFlowStats.first;
            auto flowStats = pFlowStats.second;
            // In this function, we will create a new json object for each flow
            // and store it in the map
            auto flowStatsObj = std::make_shared<boost::json::object>();
            // mFlowStatsObjs.insert(std::make_pair(flowIdentifier, flowStatsObj));
            mFlowStatsObjs[flowIdentifier] = flowStatsObj;

            (*flowStatsObj)["flowId"] = 0; // This will be filled later
            (*flowStatsObj)["flowIdentifier"] =
                boost::json::object{{"srcAddr", flowIdentifier.GetSrcAddrString()},
                                    {"srcPort", flowIdentifier.srcPort},
                                    {"dstAddr", flowIdentifier.GetDstAddrString()},
                                    {"dstPort", flowIdentifier.dstPort}};
            (*flowStatsObj)["flowType"] = appStats->appFlowType;
            const char* protoName =
                (app->GetProtoGroup() == DcbBaseApplication::ProtocolGroup::TCP)
                    ? "TCP"
                    : ((app->GetProtoGroup() == DcbBaseApplication::ProtocolGroup::RoCEv2)
                           ? "RoCEv2"
                           : ((app->GetProtoGroup() == DcbBaseApplication::ProtocolGroup::UET)
                                  ? "UET"
                                  : "RAW_UDP"));
            (*flowStatsObj)["protocolGroup"] = protoName;
            if (tgAppStats != nullptr)
            {
                (*flowStatsObj)["flowTag"] = tgAppStats->mFlowStats[flowIdentifier]->flowTag;
            }
            (*flowStatsObj)["totalSizePkts"] = flowStats->nTotalSizePkts;
            (*flowStatsObj)["totalSizeBytes"] = flowStats->nTotalSizeBytes;
            (*flowStatsObj)["acknowledgedPayloadBytes"] = flowStats->nTotalDeliverBytes;
            (*flowStatsObj)["sentPayloadBytes"] = flowStats->nTotalSentBytes;
            (*flowStatsObj)["retransmittedPayloadBytes"] = flowStats->retransmittedBytes;
            (*flowStatsObj)["retxCount"] = flowStats->retransmittedPackets;
            const bool completed =
                (flowStats->tFinish > flowStats->tStart && flowStats->tFct > Time(0));
            (*flowStatsObj)["completed"] = completed;
            (*flowStatsObj)["fctNs"] = completed ? flowStats->tFct.GetNanoSeconds() : 0;
            (*flowStatsObj)["startNs"] = flowStats->tStart.GetNanoSeconds();
            (*flowStatsObj)["finishNs"] = flowStats->tFinish.GetNanoSeconds();
            (*flowStatsObj)["overallFlowRate"] = flowStats->overallFlowRate.GetBitRate();
            (*flowStatsObj)["flowTag"] = flowStats->flowTag;

            // Detailed statistics
            if (flowStats->bDetailedSenderStats)
            {
                boost::json::array ccRateArray;
                boost::json::array ccCwndArray;
                boost::json::array recvEcnArray;
                boost::json::array sentPktArray;

                for (auto ccRate : flowStats->vCcRate)
                {
                    ccRateArray.emplace_back(
                        boost::json::object{{"timeNs", ccRate.first.GetNanoSeconds()},
                                            {"rateBitps", ccRate.second.GetBitRate()}});
                }
                for (auto ccCwnd : flowStats->vCcCwnd)
                {
                    ccCwndArray.emplace_back(
                        boost::json::object{{"timeNs", ccCwnd.first.GetNanoSeconds()},
                                            {"cwndByte", ccCwnd.second}});
                }
                for (auto recvEcn : flowStats->vRecvEcn)
                {
                    recvEcnArray.emplace_back(
                        boost::json::object{{"timeNs", recvEcn.GetNanoSeconds()}});
                }
                for (auto sentPkt : flowStats->vSentPkt)
                {
                    sentPktArray.emplace_back(
                        boost::json::object{{"timeNs", sentPkt.first.GetNanoSeconds()},
                                            {"sizeByte", sentPkt.second}});
                }

                (*flowStatsObj)["ccRate"] = ccRateArray;
                (*flowStatsObj)["ccCwnd"] = ccCwndArray;
                (*flowStatsObj)["recvEcn"] = recvEcnArray;
                (*flowStatsObj)["sentPkt"] = sentPktArray;

                // If the ccOps has ccStats, we will add the ccStats to the flowStatsObj
                if (flowStats->ccStats != nullptr)
                {
                    boost::json::object ccStatsObj;

                    boost::json::array rateArray;

                    for (auto& [time, rate] : flowStats->ccStats->vCcRate)
                    {
                        rateArray.emplace_back(
                            boost::json::object{{"timeNs", time.GetNanoSeconds()},
                                                {"rateBitps", rate.GetBitRate()}});
                    }

                    ccStatsObj["rate"] = rateArray;

                    std::shared_ptr<RoCEv2Oscar::Stats> oscarCcStats =
                        std::dynamic_pointer_cast<RoCEv2Oscar::Stats>(flowStats->ccStats);
                    std::shared_ptr<RoCEv2Hpcc::Stats> hpccCcStats =
                        std::dynamic_pointer_cast<RoCEv2Hpcc::Stats>(flowStats->ccStats);
                    std::shared_ptr<RoCEv2Powertcp::Stats> powertcpCcStats =
                        std::dynamic_pointer_cast<RoCEv2Powertcp::Stats>(flowStats->ccStats);
                    std::shared_ptr<RoCEv2Swift::Stats> swiftCcStats =
                        std::dynamic_pointer_cast<RoCEv2Swift::Stats>(flowStats->ccStats);
                    std::shared_ptr<RoCEv2Timely::Stats> timelyCcStats =
                        std::dynamic_pointer_cast<RoCEv2Timely::Stats>(flowStats->ccStats);
                    std::shared_ptr<RoCEv2PrioplusSwift::Stats> prioplusSwiftCcStats =
                        std::dynamic_pointer_cast<RoCEv2PrioplusSwift::Stats>(flowStats->ccStats);
                    if (oscarCcStats != nullptr)
                    {
                        boost::json::array delayArray;
                        boost::json::array delayGradientBlsArray;
                        boost::json::array delayGradientBls3Array;
                        boost::json::array blsCompleteStatsArray;

                        for (auto& [sendTime, recvTime, delay] : oscarCcStats->vPacketDelay)
                        {
                            delayArray.emplace_back(
                                boost::json::object{{"sendTimeNs", sendTime.GetNanoSeconds()},
                                                    {"recvTimeNs", recvTime.GetNanoSeconds()},
                                                    {"delayNs", delay.GetNanoSeconds()}});
                        }

                        for (auto& [sendTime, recvTime, delayGradientBls] :
                             oscarCcStats->vPacketDelayGradientBls)
                        {
                            delayGradientBlsArray.emplace_back(
                                boost::json::object{{"sendTimeNs", sendTime.GetNanoSeconds()},
                                                    {"recvTimeNs", recvTime.GetNanoSeconds()},
                                                    {"delayGradient", delayGradientBls}});
                        }

                        for (auto& [sendTime, recvTime, delayGradientBls3] :
                             oscarCcStats->vPacketDelayGradientBls3)
                        {
                            delayGradientBls3Array.emplace_back(
                                boost::json::object{{"sendTimeNs", sendTime.GetNanoSeconds()},
                                                    {"recvTimeNs", recvTime.GetNanoSeconds()},
                                                    {"delayGradient", delayGradientBls3}});
                        }

                        ccStatsObj["delay"] = delayArray;
                        ccStatsObj["delayGradientBls"] = delayGradientBlsArray;
                        ccStatsObj["delayGradientBls3"] = delayGradientBls3Array;
                        ccStatsObj["blsCompleteStats"] = blsCompleteStatsArray;
                    }
                    else if (hpccCcStats != nullptr)
                    {
                        boost::json::array delayArray;
                        boost::json::array uArray;

                        for (auto& [sendTime, recvTime, delay] : hpccCcStats->vPacketDelay)
                        {
                            delayArray.emplace_back(
                                boost::json::object{{"sendTimeNs", sendTime.GetNanoSeconds()},
                                                    {"recvTimeNs", recvTime.GetNanoSeconds()},
                                                    {"delayNs", delay.GetNanoSeconds()}});
                        }

                        for (auto& [time, u] : hpccCcStats->vU)
                        {
                            uArray.emplace_back(
                                boost::json::object{{"timeNs", time.GetNanoSeconds()}, {"u", u}});
                        }

                        ccStatsObj["delay"] = delayArray;
                        ccStatsObj["u"] = uArray;
                    }
                    else if (prioplusSwiftCcStats != nullptr)
                    {
                        boost::json::array completeStatsArray;

                        for (RoCEv2PrioplusSwift::Stats::PrioplusSwiftCompleteStats& completeStats :
                             prioplusSwiftCcStats->vPrioplusCompleteStats)
                        {
                            completeStatsArray.emplace_back(boost::json::object{
                                {"timeNs", completeStats.tNow.GetNanoSeconds()},
                                {"delayNs", completeStats.tDelay.GetNanoSeconds()},
                                {"cwnd", completeStats.cwnd},
                                {"incastAvoidanceRate", completeStats.dIncastAvoidance},
                                {"aiPart", completeStats.aiPart},
                                {"miPart", completeStats.miPart},
                                {"mdPart", completeStats.mdPart}});
                        }

                        ccStatsObj["completeStats"] = completeStatsArray;
                    }
                    else if (hpccCcStats != nullptr)
                    {
                        boost::json::array delayArray;
                        boost::json::array uArray;

                        for (auto& [sendTime, recvTime, delay] : hpccCcStats->vPacketDelay)
                        {
                            delayArray.emplace_back(
                                boost::json::object{{"sendTimeNs", sendTime.GetNanoSeconds()},
                                                    {"recvTimeNs", recvTime.GetNanoSeconds()},
                                                    {"delayNs", delay.GetNanoSeconds()}});
                        }

                        for (auto& [time, u] : hpccCcStats->vU)
                        {
                            uArray.emplace_back(
                                boost::json::object{{"timeNs", time.GetNanoSeconds()}, {"u", u}});
                        }

                        ccStatsObj["delay"] = delayArray;
                        ccStatsObj["u"] = uArray;
                    }
                    else if (powertcpCcStats != nullptr)
                    {
                        boost::json::array delayArray;
                        boost::json::array powerArray;

                        for (auto& [sendTime, recvTime, delay] : powertcpCcStats->vPacketDelay)
                        {
                            delayArray.emplace_back(
                                boost::json::object{{"sendTimeNs", sendTime.GetNanoSeconds()},
                                                    {"recvTimeNs", recvTime.GetNanoSeconds()},
                                                    {"delayNs", delay.GetNanoSeconds()}});
                        }

                        for (auto& [time, power] : powertcpCcStats->vPower)
                        {
                            powerArray.emplace_back(
                                boost::json::object{{"timeNs", time.GetNanoSeconds()}, 
                                                    {"power", power}});
                        }

                        ccStatsObj["delay"] = delayArray;
                        ccStatsObj["power"] = powerArray;
                    }
                    else if (prioplusSwiftCcStats != nullptr)
                    {
                        boost::json::array completeStatsArray;

                        for (RoCEv2PrioplusSwift::Stats::PrioplusSwiftCompleteStats& completeStats :
                             prioplusSwiftCcStats->vPrioplusCompleteStats)
                        {
                            completeStatsArray.emplace_back(boost::json::object{
                                {"timeNs", completeStats.tNow.GetNanoSeconds()},
                                {"delayNs", completeStats.tDelay.GetNanoSeconds()},
                                {"cwnd", completeStats.cwnd},
                                {"incastAvoidanceRate", completeStats.dIncastAvoidance},
                                {"aiPart", completeStats.aiPart},
                                {"miPart", completeStats.miPart},
                                {"mdPart", completeStats.mdPart}});
                        }

                        ccStatsObj["completeStats"] = completeStatsArray;
                    }
                    else if (swiftCcStats != nullptr)
                    {
                        boost::json::array ccRateChangeArray;
                        boost::json::array targetDelayArray;

                        for (auto& [time, ccRateChange] : swiftCcStats->vCcRateChange)
                        {
                            ccRateChangeArray.emplace_back(boost::json::object{
                                {"timeNs", time.GetNanoSeconds()},
                                {"ccRateChange", ccRateChange ? "increase" : "decrease"}});
                        }
                        for (auto& [time, targetDelay] : swiftCcStats->vTargetDelay)
                        {
                            targetDelayArray.emplace_back(boost::json::object{
                                {"timeNs", time.GetNanoSeconds()},
                                {"targetDelayNs", targetDelay.GetNanoSeconds()}});
                        }

                        ccStatsObj["ccRateChange"] = ccRateChangeArray;
                        ccStatsObj["targetDelay"] = targetDelayArray;
                    }
                    else if (timelyCcStats != nullptr)
                    {
                        boost::json::array delayArray;
                        boost::json::array delayGradientArray;

                        for (auto& [sendTime, recvTime, delay] : timelyCcStats->vPacketDelay)
                        {
                            delayArray.emplace_back(
                                boost::json::object{{"sendTimeNs", sendTime.GetNanoSeconds()},
                                                    {"recvTimeNs", recvTime.GetNanoSeconds()},
                                                    {"delayNs", delay.GetNanoSeconds()}});
                        }

                        for (auto& [sendTime, recvTime, delayGradient] :
                             timelyCcStats->vPacketDelayGradient)
                        {
                            delayGradientArray.emplace_back(
                                boost::json::object{{"sendTimeNs", sendTime.GetNanoSeconds()},
                                                    {"recvTimeNs", recvTime.GetNanoSeconds()},
                                                    {"delayGradient", delayGradient}});
                        }

                        ccStatsObj["delay"] = delayArray;
                        ccStatsObj["delayGradient"] = delayGradientArray;
                    }

                    (*flowStatsObj)["ccStats"] = ccStatsObj;
                }
            }

            if (flowStats->bDetailedRetxStats)
            {
                // Add the sent psn into the sentPktArray if bDetailedSenderStats is true
                // Otherwise, we will create a new array
                if (flowStats->bDetailedSenderStats)
                {
                    boost::json::array& sentPktArray = (*flowStatsObj)["sentPkt"].as_array();
                    for (uint32_t i = 0; i < flowStats->vSentPsn.size(); ++i)
                    {
                        // The sentPktArray is already created, so we just need to add the
                        // psn
                        sentPktArray[i].as_object().emplace("psn", flowStats->vSentPsn[i].second);
                    }
                }
                else
                {
                    boost::json::array sentPktArray;
                    for (auto sentPsn : flowStats->vSentPsn)
                    {
                        sentPktArray.emplace_back(
                            boost::json::object{{"timeNs", sentPsn.first.GetNanoSeconds()},
                                                {"psn", sentPsn.second}});
                    }
                    (*flowStatsObj)["sentPkt"] = sentPktArray;
                }

                boost::json::array recvAckArray;
                // vExpectedPsn must has stats, but vAckedPsn may not
                bool bHasAckedPsn = flowStats->vAckedPsn.size() > 0;
                // vAckedPsn's number of elements must be leq than vExpectedPsn's as a ack
                // may carry acked psn, but must carry expected psn. Thus we use a index to
                // iterate vAckedPsn.
                uint32_t ackedPsnIndex = 0;
                for (auto expectedPsn : flowStats->vExpectedPsn)
                {
                    boost::json::object recvAckObj;
                    recvAckObj.emplace("timeNs", expectedPsn.first.GetNanoSeconds());
                    recvAckObj.emplace("expectedPsn", expectedPsn.second);
                    if (bHasAckedPsn &&
                        flowStats->vAckedPsn[ackedPsnIndex].first == expectedPsn.first)
                    {
                        recvAckObj.emplace("ackedPsn",
                                           flowStats->vAckedPsn[ackedPsnIndex++].second);
                    }
                    recvAckArray.emplace_back(recvAckObj);
                }
                (*flowStatsObj)["recvAck"] = recvAckArray;
            }
        }
    }
}

void
ConstructRealTimeFlowStats(ApplicationContainer& apps, FlowStatsObjMap& mFlowStatsObjs)
{
    for (uint32_t i = 0; i < apps.GetN(); ++i)
    {
        Ptr<RealTimeApplication> app = DynamicCast<RealTimeApplication>(apps.Get(i));
        if (app == nullptr)
            continue;
        auto appStats = app->GetStats();
        std::shared_ptr<RealTimeApplication::Stats> rtaStats =
            std::dynamic_pointer_cast<RealTimeApplication::Stats>(appStats);
        if (rtaStats == nullptr)
        {
            NS_FATAL_ERROR("Cannot cast to RealTimeApplication::Stats");
        }

        for (auto pFlowStats : rtaStats->mflowStats)
        {
            FlowIdentifier flowIdentifier = pFlowStats.first;
            auto flowStats = pFlowStats.second;
            // In this function, every flow should already have a json object
            // We just need to add the real time stats to the object
            auto flowStatsObj = mFlowStatsObjs[flowIdentifier];

            (*flowStatsObj)["throughputFromArriveBitps"] =
                flowStats->rAvgRateFromArrive.GetBitRate();
            (*flowStatsObj)["throughputFromRecvBitps"] = flowStats->rAvgRateFromRecv.GetBitRate();

            // Calculate average and percentile delay
            std::vector<Time> vArriveDelay = flowStats->vArriveDelay;
            std::vector<Time> vTxDelay = flowStats->vTxDelay;
            std::sort(vArriveDelay.begin(), vArriveDelay.end());
            std::sort(vTxDelay.begin(), vTxDelay.end());
            uint32_t nArriveDelay = vArriveDelay.size();
            uint32_t nTxDelay = vTxDelay.size();
            Time avgArriveDelay =
                std::accumulate(vArriveDelay.begin(), vArriveDelay.end(), Time(0)) / nArriveDelay;
            Time avgTxDelay = std::accumulate(vTxDelay.begin(), vTxDelay.end(), Time(0)) / nTxDelay;
            Time p95ArriveDelay = vArriveDelay[0.95 * nArriveDelay];
            Time p99ArriveDelay = vArriveDelay[0.99 * nArriveDelay];
            Time p95TxDelay = vTxDelay[0.95 * nTxDelay];
            Time p99TxDelay = vTxDelay[0.99 * nTxDelay];
            (*flowStatsObj)["avgArriveDelayNs"] = avgArriveDelay.GetNanoSeconds();
            (*flowStatsObj)["p95ArriveDelayNs"] = p95ArriveDelay.GetNanoSeconds();
            (*flowStatsObj)["p99ArriveDelayNs"] = p99ArriveDelay.GetNanoSeconds();
            (*flowStatsObj)["avgTxDelayNs"] = avgTxDelay.GetNanoSeconds();
            (*flowStatsObj)["p95TxDelayNs"] = p95TxDelay.GetNanoSeconds();
            (*flowStatsObj)["p99TxDelayNs"] = p99TxDelay.GetNanoSeconds();

            // Add detailed stats
            if (rtaStats->bDetailedSenderStats)
            {
                boost::json::array recvPktArray;
                for (auto recvPkt : flowStats->vRecvPkt)
                {
                    recvPktArray.emplace_back(
                        boost::json::object{{"timeNs", recvPkt.first.GetNanoSeconds()},
                                            {"sizeByte", recvPkt.second}});
                }
                (*flowStatsObj)["recvPkt"] = recvPktArray;
            }
        }
    }
}

void
ConstructSwitchStats(Ptr<DcTopology> topology,
                     boost::json::object& switchStatsObj,
                     Time startTime,
                     Time finishTime)
{
    boost::json::array switchStatsArray;
    for (auto switchIter = topology->switches_begin(); switchIter != topology->switches_end();
         switchIter++)
    {
        boost::json::object localSwitchStatsObj;
        boost::json::array localSwitchStatsArray;
        localSwitchStatsObj.emplace("switchId", topology->GetNodeIndex(switchIter->nodePtr));
        Ptr<DcbTrafficControl> swDcbTc = switchIter->nodePtr->GetObject<DcbTrafficControl>();
        if (swDcbTc)
        {
            localSwitchStatsObj.emplace("mmuDropPkts", swDcbTc->GetTotalMmuDropPkts());
            localSwitchStatsObj.emplace("mmuDropBytes", swDcbTc->GetTotalMmuDropBytes());
        }
        const uint32_t ndev = switchIter->nodePtr->GetNDevices();
        // Iterate all the devices of the switch
        for (uint32_t devi = 0; devi < ndev; devi++)
        {
            Ptr<DcbNetDevice> dev = DynamicCast<DcbNetDevice>(switchIter->nodePtr->GetDevice(devi));
            if (dev == nullptr)
            {
                continue;
            }

            // Get the PausableQueueDisc of the device
            Ptr<PausableQueueDisc> pqd = dev->GetQueueDisc();
            if (pqd == nullptr)
            {
                // Note that we assume that the device has a PausableQueueDisc
                NS_FATAL_ERROR("Cannot get PausableQueueDisc from DcbNetDevice");
            }
            std::shared_ptr<PausableQueueDisc::Stats> pStats = pqd->GetStats();
            boost::json::object portStatsObj;
            boost::json::array portStatsArray;
            portStatsObj.emplace("portId", devi);
            // Iterate all the queues of the device
            uint8_t qIdx = 0;
            for (std::shared_ptr<FifoQueueDiscEcn::Stats> qStats : pStats->vQueueStats)
            {
                boost::json::object queueStatsObj;
                const uint8_t curQ = qIdx++;
                queueStatsObj.emplace("queueId", curQ);
                queueStatsObj.emplace("maxQLengthPackets", qStats->nMaxQLengthPackets);
                queueStatsObj.emplace("maxQLengthBytes", qStats->nMaxQLengthBytes);
                if (curQ < pStats->nPfcPauseCount.size())
                {
                    queueStatsObj.emplace("pfcPauseCount", pStats->nPfcPauseCount[curQ]);
                    queueStatsObj.emplace("pfcResumeCount", pStats->nPfcResumeCount[curQ]);
                    queueStatsObj.emplace("pfcPauseDurationNs", pStats->nPfcPauseDurationNs[curQ]);
                }
                if (curQ < pqd->GetNQueueDiscClasses())
                {
                    Ptr<QueueDisc> innerQd = pqd->GetQueueDiscClass(curQ)->GetQueueDisc();
                    if (innerQd)
                    {
                        const auto qdSt = innerQd->QueueDisc::GetStats();
                        queueStatsObj.emplace("qdiscDropPkts", qdSt.nTotalDroppedPackets);
                        queueStatsObj.emplace("qdiscDropBytes", qdSt.nTotalDroppedBytes);
                    }
                }
                if (swDcbTc)
                {
                    const auto mmuDrops = swDcbTc->GetPortQueueMmuDrops(devi, curQ);
                    queueStatsObj.emplace("mmuDropPkts", mmuDrops.first);
                    queueStatsObj.emplace("mmuDropBytes", mmuDrops.second);
                }

                // Calculate average and percentile queue length
                // The calculate is only precise when detailedQlengthStats is false
                std::vector<uint32_t> vQLengthBytes;
                for (auto qLength : qStats->vQLengthBytes)
                {
                    vQLengthBytes.push_back(qLength.second);
                }
                if (!qStats->bDetailedQlengthStats)
                {
                    // Complement 0 queue length points according to (finishTime -
                    // startTime) / qlengthRecordInterval
                    StringValue sv;
                    Time recordInterval = Time(0); // Must be set, otherwise fatal error before
                    if (GlobalValue::GetValueByNameFailSafe("qlengthRecordInterval", sv))
                        recordInterval = Time(sv.Get());
                    uint32_t nPoints =
                        (finishTime > startTime && recordInterval.GetNanoSeconds() > 0)
                            ? static_cast<uint32_t>(
                                  ((double)finishTime.GetNanoSeconds() -
                                   (double)startTime.GetNanoSeconds()) /
                                  (double)recordInterval.GetNanoSeconds())
                            : 0;
                    while (vQLengthBytes.size() < nPoints)
                    {
                        vQLengthBytes.push_back(0);
                    }
                }
                queueStatsObj.emplace("queueLengthSampleCount", vQLengthBytes.size());
                if (vQLengthBytes.size() != 0)
                {
                    std::sort(vQLengthBytes.begin(), vQLengthBytes.end());
                    uint32_t nQLengthBytes = vQLengthBytes.size();
                    uint32_t avgQLengthBytes =
                        std::accumulate(vQLengthBytes.begin(), vQLengthBytes.end(), uint64_t{0}) /
                        nQLengthBytes;
                    uint32_t p25QLengthBytes = vQLengthBytes[0.25 * nQLengthBytes];
                    uint32_t p50QLengthBytes = vQLengthBytes[0.50 * nQLengthBytes];
                    uint32_t p75QLengthBytes = vQLengthBytes[0.75 * nQLengthBytes];
                    uint32_t p95QLengthBytes = vQLengthBytes[0.95 * nQLengthBytes];
                    uint32_t p99QLengthBytes = vQLengthBytes[0.99 * nQLengthBytes];
                    queueStatsObj.emplace("avgQLengthBytes", avgQLengthBytes);
                    queueStatsObj.emplace("p25QLengthBytes", p25QLengthBytes);
                    queueStatsObj.emplace("p50QLengthBytes", p50QLengthBytes);
                    queueStatsObj.emplace("p75QLengthBytes", p75QLengthBytes);
                    queueStatsObj.emplace("p95QLengthBytes", p95QLengthBytes);
                    queueStatsObj.emplace("p99QLengthBytes", p99QLengthBytes);
                }

                if (qStats->bDetailedQlengthStats)
                {
                    // Detailed stats
                    boost::json::array qLengthArray;
                    for (auto qLength : qStats->vQLengthBytes)
                    {
                        qLengthArray.emplace_back(
                            boost::json::object{{"timeNs", qLength.first.GetNanoSeconds()},
                                                {"lengthBytes", qLength.second}});
                    }
                    queueStatsObj.emplace("qLength", qLengthArray);

                    // If background congestion control type is set, add the
                    // backgroundCongestion
                    if (qStats->backgroundCongestionTypeId != TypeId())
                    {
                        boost::json::array bgQlengthArray;
                        for (auto bgQlength : qStats->vBackgroundQLengthBytes)
                        {
                            bgQlengthArray.emplace_back(
                                boost::json::object{{"timeNs", bgQlength.first.GetNanoSeconds()},
                                                    {"lengthBytes", bgQlength.second}});
                        }
                        queueStatsObj.emplace("backgroundQlength", bgQlengthArray);
                    }

                    boost::json::array ecnTimeArray;
                    for (auto& [ecnTime, flowIdentifier, psn, size] : qStats->vEcn)
                    {
                        ecnTimeArray.emplace_back(
                            boost::json::object{{"timeNs", ecnTime.GetNanoSeconds()},
                                                {"srcAddr", flowIdentifier.GetSrcAddrString()},
                                                {"srcPort", flowIdentifier.srcPort},
                                                {"dstAddr", flowIdentifier.GetDstAddrString()},
                                                {"dstPort", flowIdentifier.dstPort},
                                                {"psn", psn},
                                                {"sizeByte", size}});
                    }
                    queueStatsObj.emplace("ecnInfo", ecnTimeArray);

                    // Add a pfcTimeArray to the queueStatsObj, which will be filled later
                    boost::json::array pfcTimeArray;
                    queueStatsObj.emplace("pfcTime", pfcTimeArray);
                }

                if (qStats->bDetailedDeviceThroughputStats)
                {
                    boost::json::array deviceThroughputArray;
                    for (auto& [time, throughput] : qStats->vDeviceThroughput)
                    {
                        deviceThroughputArray.emplace_back(
                            boost::json::object{{"timeNs", time.GetNanoSeconds()},
                                                {"throughputBitps", throughput.GetBitRate()}});
                    }
                    queueStatsObj.emplace("deviceThroughput", deviceThroughputArray);
                }

                // Add the queueStatsObj to the portStatsArray
                portStatsArray.emplace_back(queueStatsObj);
            }
            // After iterating all the queues, add the pause/resume status to each queue
            for (const auto& [time, prio, pr] : pStats->vPauseResumeTime)
            {
                if (prio >= portStatsArray.size())
                {
                    continue;
                }
                boost::json::object& queueStatsObj = portStatsArray[prio].as_object();
                if (queueStatsObj.find("pfcTime") == queueStatsObj.end())
                {
                    continue;
                }
                boost::json::array& pfcTimeArray = queueStatsObj["pfcTime"].as_array();
                pfcTimeArray.emplace_back(
                    boost::json::object{{"timeNs", time.GetNanoSeconds()},
                                        {"pfcType", pr ? "pause" : "resume"}});
            }

            portStatsObj.emplace("queueStats", portStatsArray);
            // Add the portStatsObj to the localSwitchStatsObj
            localSwitchStatsArray.emplace_back(portStatsObj);
        }

        localSwitchStatsObj.emplace("portStats", localSwitchStatsArray);
        // Add the switch stats to the switchStatsArray, use the node id as the key
        switchStatsArray.emplace_back(localSwitchStatsObj);
    }
    switchStatsObj.emplace("switchStats", switchStatsArray);
}

void
ConstructPPFCSwitchStats(Ptr<DcTopology> topology,
                         boost::json::object& switchStatsObj,
                         Time startTime,
                         Time finishTime)
{
    boost::json::array switchStatsArray;
    for (auto switchIter = topology->switches_begin(); switchIter != topology->switches_end();
         switchIter++)
    {
        boost::json::object localSwitchStatsObj;
        boost::json::array localSwitchStatsArray;
        localSwitchStatsObj.emplace("switchId", topology->GetNodeIndex(switchIter->nodePtr));
        Ptr<DcbTrafficControl> swDcbTc = switchIter->nodePtr->GetObject<DcbTrafficControl>();
        if (swDcbTc)
        {
            localSwitchStatsObj.emplace("mmuDropPkts", swDcbTc->GetTotalMmuDropPkts());
            localSwitchStatsObj.emplace("mmuDropBytes", swDcbTc->GetTotalMmuDropBytes());
        }
        const uint32_t ndev = switchIter->nodePtr->GetNDevices();
        // Iterate all the devices of the switch
        for (uint32_t devi = 0; devi < ndev; devi++)
        {
            Ptr<DcbNetDevice> dev = DynamicCast<DcbNetDevice>(switchIter->nodePtr->GetDevice(devi));
            if (dev == nullptr)
            {
                continue;
            }

            // Get the PausableQueueDisc of the device
            Ptr<PPfcPausableQueueDisc> pqd =
                DynamicCast<PPfcPausableQueueDisc>(dev->GetQueueDisc());
            if (pqd == nullptr)
            {
                // Note that we assume that the device has a PausableQueueDisc
                NS_FATAL_ERROR("Cannot get PPFCPausableQueueDisc from DcbNetDevice");
            }
            std::shared_ptr<PPfcPausableQueueDisc::Stats> pStats = pqd->GetStats();
            boost::json::object portStatsObj;
            boost::json::array portStatsArray;
            portStatsObj.emplace("portId", devi);
            // Iterate all the queues of the device
            uint8_t qIdx = 0;
            for (std::shared_ptr<FifoQueueDiscEcn::Stats> qStats : pStats->vQueueStats)
            {
                boost::json::object queueStatsObj;
                const uint8_t curQ = qIdx++;
                queueStatsObj.emplace("queueId", curQ);
                queueStatsObj.emplace("maxQLengthPackets", qStats->nMaxQLengthPackets);
                queueStatsObj.emplace("maxQLengthBytes", qStats->nMaxQLengthBytes);
                if (curQ < pqd->GetNQueueDiscClasses())
                {
                    Ptr<QueueDisc> innerQd = pqd->GetQueueDiscClass(curQ)->GetQueueDisc();
                    if (innerQd)
                    {
                        const auto qdSt = innerQd->QueueDisc::GetStats();
                        queueStatsObj.emplace("qdiscDropPkts", qdSt.nTotalDroppedPackets);
                        queueStatsObj.emplace("qdiscDropBytes", qdSt.nTotalDroppedBytes);
                    }
                }
                if (swDcbTc)
                {
                    const auto mmuDrops = swDcbTc->GetPortQueueMmuDrops(devi, curQ);
                    queueStatsObj.emplace("mmuDropPkts", mmuDrops.first);
                    queueStatsObj.emplace("mmuDropBytes", mmuDrops.second);
                }

                // Calculate average and percentile queue length
                // The calculate is only precise when detailedSwitchStats is false
                std::vector<uint32_t> vQLengthBytes;
                for (auto qLength : qStats->vQLengthBytes)
                {
                    vQLengthBytes.push_back(qLength.second);
                }
                if (!qStats->bDetailedQlengthStats)
                {
                    // Complement 0 queue length points according to (finishTime -
                    // startTime) / qlengthRecordInterval
                    StringValue sv;
                    Time recordInterval = Time(0); // Must be set, otherwise fatal error before
                    if (GlobalValue::GetValueByNameFailSafe("qlengthRecordInterval", sv))
                        recordInterval = Time(sv.Get());
                    uint32_t nPoints =
                        (finishTime > startTime && recordInterval.GetNanoSeconds() > 0)
                            ? static_cast<uint32_t>(
                                  ((double)finishTime.GetNanoSeconds() -
                                   (double)startTime.GetNanoSeconds()) /
                                  (double)recordInterval.GetNanoSeconds())
                            : 0;
                    while (vQLengthBytes.size() < nPoints)
                    {
                        vQLengthBytes.push_back(0);
                    }
                }
                queueStatsObj.emplace("queueLengthSampleCount", vQLengthBytes.size());
                if (vQLengthBytes.size() != 0)
                {
                    std::sort(vQLengthBytes.begin(), vQLengthBytes.end());
                    uint32_t nQLengthBytes = vQLengthBytes.size();
                    uint32_t avgQLengthBytes =
                        std::accumulate(vQLengthBytes.begin(), vQLengthBytes.end(), uint64_t{0}) /
                        nQLengthBytes;
                    uint32_t p95QLengthBytes = vQLengthBytes[0.95 * nQLengthBytes];
                    uint32_t p99QLengthBytes = vQLengthBytes[0.99 * nQLengthBytes];
                    queueStatsObj.emplace("avgQLengthBytes", avgQLengthBytes);
                    queueStatsObj.emplace("p95QLengthBytes", p95QLengthBytes);
                    queueStatsObj.emplace("p99QLengthBytes", p99QLengthBytes);
                }

                if (qStats->bDetailedQlengthStats)
                {
                    // Detailed stats
                    boost::json::array qLengthArray;
                    for (auto qLength : qStats->vQLengthBytes)
                    {
                        qLengthArray.emplace_back(
                            boost::json::object{{"timeNs", qLength.first.GetNanoSeconds()},
                                                {"lengthBytes", qLength.second}});
                    }
                    queueStatsObj.emplace("qLength", qLengthArray);

                    // If background congestion control type is set, add the
                    // backgroundCongestion
                    if (qStats->backgroundCongestionTypeId != TypeId())
                    {
                        boost::json::array bgQlengthArray;
                        for (auto bgQlength : qStats->vBackgroundQLengthBytes)
                        {
                            bgQlengthArray.emplace_back(
                                boost::json::object{{"timeNs", bgQlength.first.GetNanoSeconds()},
                                                    {"lengthBytes", bgQlength.second}});
                        }
                        queueStatsObj.emplace("backgroundQlength", bgQlengthArray);
                    }

                    boost::json::array ecnTimeArray;
                    for (auto& [ecnTime, flowIdentifier, psn, size] : qStats->vEcn)
                    {
                        ecnTimeArray.emplace_back(
                            boost::json::object{{"timeNs", ecnTime.GetNanoSeconds()},
                                                {"srcAddr", flowIdentifier.GetSrcAddrString()},
                                                {"srcPort", flowIdentifier.srcPort},
                                                {"dstAddr", flowIdentifier.GetDstAddrString()},
                                                {"dstPort", flowIdentifier.dstPort},
                                                {"psn", psn},
                                                {"sizeByte", size}});
                    }
                    queueStatsObj.emplace("ecnInfo", ecnTimeArray);

                    // Add a pfcTimeArray to the queueStatsObj, which will be filled later
                    boost::json::array pfcTimeArray;
                    queueStatsObj.emplace("pfcTime", pfcTimeArray);
                }

                // Add the queueStatsObj to the portStatsArray
                portStatsArray.emplace_back(queueStatsObj);
            }
            // After iterating all the queues, add the pause/resume status to each queue
            for (const auto& [time, prio, pr] : pStats->vPauseResumeTime)
            {
                if (prio >= portStatsArray.size())
                {
                    continue;
                }
                boost::json::object& queueStatsObj = portStatsArray[prio].as_object();
                if (queueStatsObj.find("pfcTime") == queueStatsObj.end())
                {
                    continue;
                }
                boost::json::array& pfcTimeArray = queueStatsObj["pfcTime"].as_array();
                pfcTimeArray.emplace_back(
                    boost::json::object{{"timeNs", time.GetNanoSeconds()},
                                        {"pfcType", pr ? "pause" : "resume"}});
            }

            portStatsObj.emplace("queueStats", portStatsArray);
            // Add the portStatsObj to the localSwitchStatsObj
            localSwitchStatsArray.emplace_back(portStatsObj);
        }

        localSwitchStatsObj.emplace("portStats", localSwitchStatsArray);
        // Add the switch stats to the switchStatsArray, use the node id as the key
        switchStatsArray.emplace_back(localSwitchStatsObj);
    }
    switchStatsObj.emplace("switchStats", switchStatsArray);
}

void
DisableDetailedSwitchStats(boost::json::object& configObj, Ptr<DcTopology> topology)
{
    // Disable the detailed switch stats for some switches if is set in
    // configObj["runtimeConfig"]["disabledDetailedSwitchStats"]
    if (configObj["runtimeConfig"].get_object().find("disabledDetailedSwitchStats") !=
        configObj["runtimeConfig"].get_object().end())
    {
        std::string disabledSwitches = configObj["runtimeConfig"]
                                           .get_object()
                                           .find("disabledDetailedSwitchStats")
                                           ->value()
                                           .as_string()
                                           .c_str();
        std::vector<uint32_t> vDisabledSwitch =
            json_util::ConvertRangeToVector(disabledSwitches, topology->GetNNodes());
        // Iterate over all switches
        for (auto swIt = topology->switches_begin(); swIt != topology->switches_end(); swIt++)
        {
            DcTopology::TopoNode& sw = *swIt;
            // If the switch is in the disabled list, disable the detailed stats
            if (std::find(vDisabledSwitch.begin(), vDisabledSwitch.end(), sw->GetId()) !=
                vDisabledSwitch.end())
            {
                // Iterate over all ports of the switch
                for (uint32_t devI = 0; devI < sw->GetNDevices(); devI++)
                {
                    Ptr<DcbNetDevice> dev = DynamicCast<DcbNetDevice>(sw->GetDevice(devI));
                    if (dev == nullptr)
                    {
                        continue;
                    }
                    Ptr<PausableQueueDisc> qdisc =
                        DynamicCast<PausableQueueDisc>(dev->GetQueueDisc());
                    if (qdisc == nullptr)
                    {
                        NS_FATAL_ERROR("QueueDisc is not PausableQueueDisc");
                    }
                    qdisc->SetDetailedSwitchStats(false);
                }
            }
        }
    }
}

} // namespace json_util

} // namespace ns3
