/*
 * ByteDance Jakiro (SIGCOMM '25) - Lightweight Non-Intrusive Per-Packet CSV Micro-Tracer
 */

#include "jakiro-micro-tracer.h"

#include "ns3/jakiro-parser.h"
#include "ns3/rocev2-socket.h"

#include <cstdio>
#include <filesystem>
#include <iostream>

namespace ns3
{

bool JakiroMicroTracer::s_enabled = false;
std::string JakiroMicroTracer::s_filePath;
std::ofstream JakiroMicroTracer::s_ofs;
std::mutex JakiroMicroTracer::s_mutex;
uint64_t JakiroMicroTracer::s_lineCount = 0;
uint64_t JakiroMicroTracer::s_maxLines = 0;

namespace
{

inline uint32_t
PeekBe32(const uint8_t* p)
{
    return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) | static_cast<uint32_t>(p[3]);
}

void
FormatIpv4Str(uint32_t ip, char* out, std::size_t cap)
{
    std::snprintf(out,
                  cap,
                  "%u.%u.%u.%u",
                  (ip >> 24) & 0xFFu,
                  (ip >> 16) & 0xFFu,
                  (ip >> 8) & 0xFFu,
                  ip & 0xFFu);
}

const char*
ColorName(TbTagColor c)
{
    switch (c)
    {
    case TbTagColor::GREEN:
        return "GREEN";
    case TbTagColor::YELLOW:
        return "YELLOW";
    case TbTagColor::RED:
        return "RED";
    }
    return "GREEN";
}

} // namespace

void
JakiroMicroTracer::Enable(const std::string& csvPath, uint64_t maxLines)
{
    std::lock_guard<std::mutex> lk(s_mutex);
    if (s_ofs.is_open())
    {
        s_ofs.close();
    }

    std::filesystem::path p(csvPath);
    if (p.has_parent_path())
    {
        std::filesystem::create_directories(p.parent_path());
    }

    s_ofs.open(csvPath, std::ios::out | std::ios::trunc);
    if (!s_ofs.is_open())
    {
        std::cerr << "[JakiroMicroTracer] ERROR: failed to open " << csvPath << "\n";
        s_enabled = false;
        return;
    }

    s_filePath = csvPath;
    s_lineCount = 0;
    s_maxLines = maxLines;
    s_ofs << "timestamp_us,node_id,hook_stage,flow_id,proto,seq_or_psn,pkt_len,outer_ecn,"
             "inner_ecn,color_or_queue,action\n";
    s_enabled = true;
    std::cout << "[JakiroMicroTracer] Enabled micro-trace CSV output: " << csvPath << std::endl;
}

void
JakiroMicroTracer::Shutdown()
{
    std::lock_guard<std::mutex> lk(s_mutex);
    if (s_ofs.is_open())
    {
        s_ofs.flush();
        s_ofs.close();
    }
    s_enabled = false;
}

uint32_t
JakiroMicroTracer::ExtractSeqOrPsn(const JakiroPktMeta& meta,
                                   Ptr<const Packet> l4OrIpPayload,
                                   uint32_t l4Offset)
{
    if (meta.streamClass == JakiroStreamClass::ROCEV2)
    {
        return meta.psn;
    }
    if (meta.streamClass == JakiroStreamClass::TCP && l4OrIpPayload &&
        l4OrIpPayload->GetSize() >= l4Offset + 12u)
    {
        uint8_t buf[160]{};
        const uint32_t need = std::min<uint32_t>(l4OrIpPayload->GetSize(), l4Offset + 20u);
        if (need <= sizeof(buf))
        {
            l4OrIpPayload->CopyData(buf, need);
            const uint8_t tcpHdrLen =
                (need >= l4Offset + 13u) ? static_cast<uint8_t>(((buf[l4Offset + 12u] >> 4) & 0x0Fu) * 4u)
                                         : 20u;
            const bool isPureAck =
                ((meta.tcpFlags & 0x10u) != 0) && ((meta.tcpFlags & 0x07u) == 0) &&
                (l4OrIpPayload->GetSize() <= l4Offset + tcpHdrLen);
            if (isPureAck)
            {
                // For pure TCP ACK / DupACK / ECE-ACK, report AckNum [8..11] so 3-DupACK is visible
                return PeekBe32(buf + l4Offset + 8u);
            }
            return PeekBe32(buf + l4Offset + 4u);
        }
    }
    return 0;
}

const char*
JakiroMicroTracer::ClassifyProtoLabel(const JakiroPktMeta& meta,
                                      Ptr<const Packet> l4OrIpPayload,
                                      uint32_t l4Offset)
{
    if (meta.streamClass == JakiroStreamClass::ROCEV2)
    {
        if (meta.bthOpcode == 0x80)
        {
            return "ROCEV2_CNP";
        }
        if (meta.bthOpcode == 0x11)
        {
            // Peek AETHeader syndrome byte: AETHeader::Serialize uses WriteU32(m_u.u) (little-endian),
            // placing syndrome at offset 0 of AETHeader = UDP(8) + BTH(12) + 0 = l4Offset + 20
            if (l4OrIpPayload && l4OrIpPayload->GetSize() >= l4Offset + 24u)
            {
                uint8_t buf[160]{};
                const uint32_t need = l4Offset + 24u;
                if (need <= sizeof(buf))
                {
                    l4OrIpPayload->CopyData(buf, need);
                    const uint8_t syndrome = buf[l4Offset + 20u];
                    if ((syndrome >> 5) == 0b011u)
                    {
                        return "ROCEV2_RC_NACK";
                    }
                }
            }
            return "ROCEV2_RC_ACK";
        }
        if (meta.isRcRoce)
        {
            return "ROCEV2_RC_DATA";
        }
        return "ROCEV2_OTHER";
    }
    if (meta.streamClass == JakiroStreamClass::TCP)
    {
        if ((meta.tcpFlags & 0x02u) != 0)
        {
            return ((meta.tcpFlags & 0x40u) != 0) ? "TCP_SYN_ECN" : "TCP_SYN";
        }
        if ((meta.tcpFlags & 0x04u) != 0)
        {
            return "TCP_RST";
        }
        if ((meta.tcpFlags & 0x01u) != 0)
        {
            return "TCP_FIN";
        }
        if ((meta.tcpFlags & 0x80u) != 0)
        {
            return "TCP_CWR";
        }
        if ((meta.tcpFlags & 0x40u) != 0)
        {
            return "TCP_ECE";
        }
        if (l4OrIpPayload && l4OrIpPayload->GetSize() >= l4Offset + 20u)
        {
            uint8_t buf[160]{};
            const uint32_t need = l4Offset + 13u;
            if (need <= sizeof(buf))
            {
                l4OrIpPayload->CopyData(buf, need);
                const uint32_t hdrLen =
                    static_cast<uint32_t>((buf[l4Offset + 12u] >> 4) & 0x0Fu) * 4u;
                if (l4OrIpPayload->GetSize() <= l4Offset + hdrLen)
                {
                    return "TCP_ACK";
                }
            }
        }
        return "TCP_DATA";
    }
    return "OTHER";
}

std::string
JakiroMicroTracer::FormatDhtbColors(JakiroMeterMode mode,
                                    const JakiroPktMeta& meta,
                                    TbTagColor leafColor,
                                    TbTagColor rootColor)
{
    if (meta.streamClass == JakiroStreamClass::ROCEV2 && meta.bthOpcode == 0x80)
    {
        return "BYPASS_CNP";
    }
    if (meta.streamClass != JakiroStreamClass::ROCEV2 &&
        meta.streamClass != JakiroStreamClass::TCP)
    {
        return "BYPASS_OTHER";
    }
    if (mode == JakiroMeterMode::STB)
    {
        return std::string("STB_") + ColorName(rootColor);
    }
    return std::string(ColorName(leafColor)) + "_" + ColorName(rootColor);
}

std::string
JakiroMicroTracer::FormatFlowId(const JakiroPktMeta& meta)
{
    char srcBuf[20]{};
    char dstBuf[20]{};
    FormatIpv4Str(meta.srcVip, srcBuf, sizeof(srcBuf));
    FormatIpv4Str(meta.dstVip, dstBuf, sizeof(dstBuf));

    const uint32_t sp =
        (meta.streamClass == JakiroStreamClass::ROCEV2) ? meta.srcQpn : meta.srcPort;
    const uint32_t dp =
        (meta.streamClass == JakiroStreamClass::ROCEV2) ? meta.dstQpn : meta.dstPort;

    char flowBuf[96]{};
    std::snprintf(flowBuf,
                  sizeof(flowBuf),
                  "%s:%u->%s:%u@vni%u",
                  srcBuf,
                  sp,
                  dstBuf,
                  dp,
                  meta.vni);
    return std::string(flowBuf);
}

void
JakiroMicroTracer::RecordHostStage(uint64_t nowNs,
                                   uint32_t nodeId,
                                   const char* hookStage,
                                   const JakiroPktMeta& meta,
                                   uint32_t seqOrPsn,
                                   uint32_t pktLen,
                                   uint8_t outerEcn,
                                   uint8_t innerEcn,
                                   const std::string& colorOrQueue,
                                   const char* action,
                                   Ptr<const Packet> l4Payload)
{
    if (!s_enabled)
    {
        return;
    }
    WriteRowRaw(nowNs,
                nodeId,
                hookStage,
                FormatFlowId(meta),
                ClassifyProtoLabel(meta, l4Payload, 0),
                seqOrPsn,
                pktLen,
                outerEcn & 0x03u,
                innerEcn & 0x03u,
                colorOrQueue,
                action);
}

void
JakiroMicroTracer::RecordSwitchQueueStage(uint64_t nowNs,
                                          uint32_t nodeId,
                                          const Ipv4Header& outerOrBareIp,
                                          Ptr<const Packet> ipPayload,
                                          uint32_t queueBytes,
                                          bool ecnMarked,
                                          bool aboveThreshold)
{
    if (!s_enabled || !ipPayload)
    {
        return;
    }

    Ptr<Packet> tmp = ipPayload->Copy();
    Ipv4Header ipCopy = outerOrBareIp;
    tmp->AddHeader(ipCopy);

    JakiroPktMeta meta{};
    uint32_t innerIpOff = 0;
    if (!JakiroParser::ParseRx(tmp, true, meta, innerIpOff))
    {
        return;
    }

    uint32_t innerIhl = 20u;
    if (tmp->GetSize() >= innerIpOff + 1u)
    {
        uint8_t tmpBuf[64]{};
        if (innerIpOff + 1u <= sizeof(tmpBuf))
        {
            tmp->CopyData(tmpBuf, innerIpOff + 1u);
            innerIhl = static_cast<uint32_t>(tmpBuf[innerIpOff] & 0x0Fu) * 4u;
        }
    }
    const uint32_t l4Off = innerIpOff + innerIhl;
    const uint32_t seqOrPsn = ExtractSeqOrPsn(meta, tmp, l4Off);
    const uint8_t prio = RoCEv2Socket::IpTos2Priority(outerOrBareIp.GetTos());

    char qBuf[48]{};
    std::snprintf(qBuf, sizeof(qBuf), "Q_PRIO%u_%uB", static_cast<uint32_t>(prio), queueBytes);

    WriteRowRaw(nowNs,
                nodeId,
                "SW_QUEUE_ECN",
                FormatFlowId(meta),
                ClassifyProtoLabel(meta, tmp, l4Off),
                seqOrPsn,
                meta.wireBytes,
                static_cast<uint8_t>(outerOrBareIp.GetEcn()) & 0x03u,
                meta.innerEcn & 0x03u,
                std::string(qBuf),
                ecnMarked ? "MARK_OUTER_CE" : (aboveThreshold ? "ECN_THRESHOLD_NO_CHANGE" : "DEQUEUE_PASS"));
}

void
JakiroMicroTracer::RecordCustomEvent(uint64_t nowNs,
                                     uint32_t nodeId,
                                     const char* hookStage,
                                     const std::string& flowId,
                                     const char* proto,
                                     uint32_t seqOrPsn,
                                     uint32_t pktLen,
                                     uint8_t outerEcn,
                                     uint8_t innerEcn,
                                     const std::string& colorOrQueue,
                                     const char* action)
{
    if (!s_enabled)
    {
        return;
    }
    WriteRowRaw(nowNs,
                nodeId,
                hookStage,
                flowId,
                proto,
                seqOrPsn,
                pktLen,
                outerEcn & 0x03u,
                innerEcn & 0x03u,
                colorOrQueue,
                action);
}

void
JakiroMicroTracer::WriteRowRaw(uint64_t nowNs,
                               uint32_t nodeId,
                               const char* hookStage,
                               const std::string& flowId,
                               const char* proto,
                               uint32_t seqOrPsn,
                               uint32_t pktLen,
                               uint8_t outerEcn,
                               uint8_t innerEcn,
                               const std::string& colorOrQueue,
                               const char* action)
{
    std::lock_guard<std::mutex> lk(s_mutex);
    if (!s_enabled || !s_ofs.is_open())
    {
        return;
    }
    if (s_maxLines > 0 && s_lineCount >= s_maxLines)
    {
        return;
    }

    char lineBuf[256]{};
    const double tsUs = static_cast<double>(nowNs) / 1000.0;
    std::snprintf(lineBuf,
                  sizeof(lineBuf),
                  "%.3f,%u,%s,%s,%s,%u,%u,%u,%u,%s,%s\n",
                  tsUs,
                  nodeId,
                  hookStage,
                  flowId.c_str(),
                  proto,
                  seqOrPsn,
                  pktLen,
                  static_cast<uint32_t>(outerEcn),
                  static_cast<uint32_t>(innerEcn),
                  colorOrQueue.c_str(),
                  action);
    s_ofs << lineBuf;
    ++s_lineCount;
}

} // namespace ns3
