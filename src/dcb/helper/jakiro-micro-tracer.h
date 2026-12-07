/*
 * ByteDance Jakiro (SIGCOMM '25) - Lightweight Non-Intrusive Per-Packet CSV Micro-Tracer
 * Pure observability hook controlled by --enable-micro-trace; zero mutation of datapath state.
 */

#ifndef JAKIRO_MICRO_TRACER_H
#define JAKIRO_MICRO_TRACER_H

#include "ns3/ipv4-header.h"
#include "ns3/jakiro-dhtb-meter.h"
#include "ns3/jakiro-pkt-meta.h"
#include "ns3/packet.h"
#include "ns3/ptr.h"

#include <cstdint>
#include <fstream>
#include <mutex>
#include <string>

namespace ns3
{

class JakiroMicroTracer
{
  public:
    static void Enable(const std::string& csvPath, uint64_t maxLines = 0);
    static void Shutdown();

    static inline bool IsEnabled()
    {
        return s_enabled;
    }

    static const std::string& GetFilePath()
    {
        return s_filePath;
    }

    static uint32_t ExtractSeqOrPsn(const JakiroPktMeta& meta,
                                    Ptr<const Packet> l4OrIpPayload,
                                    uint32_t l4Offset = 0);

    static const char* ClassifyProtoLabel(const JakiroPktMeta& meta,
                                          Ptr<const Packet> l4OrIpPayload = nullptr,
                                          uint32_t l4Offset = 0);

    static std::string FormatFlowId(const JakiroPktMeta& meta);

    static std::string FormatDhtbColors(JakiroMeterMode mode,
                                        const JakiroPktMeta& meta,
                                        TbTagColor leafColor,
                                        TbTagColor rootColor);

    static void RecordHostStage(uint64_t nowNs,
                                uint32_t nodeId,
                                const char* hookStage,
                                const JakiroPktMeta& meta,
                                uint32_t seqOrPsn,
                                uint32_t pktLen,
                                uint8_t outerEcn,
                                uint8_t innerEcn,
                                const std::string& colorOrQueue,
                                const char* action,
                                Ptr<const Packet> l4Payload = nullptr);

    static void RecordSwitchQueueStage(uint64_t nowNs,
                                       uint32_t nodeId,
                                       const Ipv4Header& outerOrBareIp,
                                       Ptr<const Packet> ipPayload,
                                       uint32_t queueBytes,
                                       bool ecnMarked,
                                       bool aboveThreshold);

    static void RecordCustomEvent(uint64_t nowNs,
                                  uint32_t nodeId,
                                  const char* hookStage,
                                  const std::string& flowId,
                                  const char* proto,
                                  uint32_t seqOrPsn,
                                  uint32_t pktLen,
                                  uint8_t outerEcn,
                                  uint8_t innerEcn,
                                  const std::string& colorOrQueue,
                                  const char* action);

  private:
    static void WriteRowRaw(uint64_t nowNs,
                            uint32_t nodeId,
                            const char* hookStage,
                            const std::string& flowId,
                            const char* proto,
                            uint32_t seqOrPsn,
                            uint32_t pktLen,
                            uint8_t outerEcn,
                            uint8_t innerEcn,
                            const std::string& colorOrQueue,
                            const char* action);

    static bool s_enabled;
    static std::string s_filePath;
    static std::ofstream s_ofs;
    static std::mutex s_mutex;
    static uint64_t s_lineCount;
    static uint64_t s_maxLines;
};

} // namespace ns3

#endif // JAKIRO_MICRO_TRACER_H
