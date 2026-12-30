/*
 * Ultra Ethernet Transport (UE 1.1) Per-Flow PDC Socket
 * Stage 1 CoRCCC Prototype
 */

#ifndef UET_SOCKET_H
#define UET_SOCKET_H

#include "rocev2-socket.h"
#include "udp-based-socket.h"
#include "ns3/uet-header.h"

#include "ns3/event-id.h"
#include "ns3/ipv4-address.h"
#include "ns3/ipv4-route.h"
#include "ns3/nstime.h"

#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <unordered_map>
#include <vector>

namespace ns3
{

class UetL4Protocol;

/**
 * Per-flow UET Packet Delivery Context (PDC) socket.
 * Multiple UetSockets sharing (SrcFEP, DstFEP, TC) are aggregated onto a single
 * Congestion Control Context (CCC) inside UetL4Protocol (UE 1.1 §3.2.3).
 */
class UetSocket : public UdpBasedSocket
{
  public:
    static TypeId GetTypeId();

    UetSocket();
    ~UetSocket() override;

    void SetPdcId(uint32_t id) { m_pdcId = id; }
    uint32_t GetPdcId() const { return m_pdcId; }

    void SetMss(uint32_t mss) { m_mss = (mss > 0) ? mss : 4096u; }
    uint32_t GetMss() const { return m_mss; }

    void SetBaseRtt(Time baseRtt) { m_baseRtt = baseRtt; }
    Time GetBaseRtt() const { return m_baseRtt; }

    void SetTrafficClass(uint8_t tc) { m_tc = tc & 0x07u; }
    uint8_t GetTrafficClass() const { return m_tc; }

    void SetCccId(uint32_t cccId) { m_cccId = cccId; }
    uint32_t GetCccId() const { return m_cccId; }

    // Query/pull next packet to transmit (selective retx first, then new data)
    bool HasPacketToSend() const;
    bool AwaitingRetx(uint32_t psn) const;
    bool MatchesAttempt(uint32_t psn, uint64_t timestampNs) const;
    uint32_t ObserveReceived(uint64_t wireBytes);
    uint64_t m_receivedNominalBytes{0};
    uint32_t PeekNextSendBytes() const;
    bool PopNextPacketToSend(uint32_t& outPsn,
                             uint32_t& outPayloadBytes,
                             bool& outIsRetx,
                             bool& outIsFin);

    void RecordPacketTransmitted(uint32_t psn,
                                 uint32_t payloadBytes,
                                 uint16_t entropyPort,
                                 bool isRetx,
                                 uint64_t nowNs);

    // Feedback handlers invoked by UetL4Protocol
    // Returns true if ackPsn was newly acknowledged (not duplicate)
    bool HandleAck(uint32_t ackPsn,
                   uint64_t nowNs,
                   uint32_t& outAckedBytes,
                   uint64_t& outRttNs,
                   bool& outWasRetx);

    // Returns true if nackPsn was queued for retransmission (not already acked/queued)
    bool HandleNack(uint32_t nackPsn, uint32_t& outRetxBytes);

    // Check RTO inferred loss; appends timed-out packets into outLostPackets
    struct LostPktInfo
    {
        uint32_t psn{0};
        uint32_t payloadBytes{0};
        uint16_t entropyPort{0};
    };
    void CheckInferredLoss(uint64_t nowNs,
                           uint64_t rtoNs,
                           std::vector<LostPktInfo>& outLostPackets);

    bool IsCompleted() const { return m_completed; }
    uint32_t GetInflightCount() const { return static_cast<uint32_t>(m_inflight.size()); }
    uint64_t GetDeliveredBytes() const { return m_ackedBytes; }
    uint64_t GetTotalBytes() const { return m_totalBytes; }
    uint64_t GetRetxPkts() const { return m_retxPkts; }
    uint64_t GetRetxBytes() const { return m_retxBytes; }
    uint64_t GetRtoLossCount() const { return m_rtoLossCount; }

    Ipv4Address GetEffectiveSrcIp() const;
    Ipv4Address GetEffectiveDstIp() const { return m_dstAddr; }
    Ptr<Ipv4Route> GetCachedRoute() const { return m_cachedRoute; }

    std::shared_ptr<RoCEv2Socket::Stats> GetRoceCompatStats();

  protected:
    void DoSendTo(Ptr<Packet> payload, Ipv4Address daddr, Ptr<Ipv4Route> route) override;
    void ForwardUp(Ptr<Packet> packet,
                   Ipv4Header header,
                   uint32_t port,
                   Ptr<Ipv4Interface> incomingInterface) override;
    void DoDispose() override;

  private:
    struct InflightEntry
    {
        uint64_t sendTimeNs{0};
        uint32_t payloadBytes{0};
        uint16_t entropyPort{0};
        bool isRetx{false};
    };

    uint32_t GetPayloadBytesForPsn(uint32_t psn) const;
    void CompleteFlowIfDone();

    uint32_t m_pdcId{0};
    uint32_t m_cccId{0};
    uint32_t m_mss{4096u};
    uint8_t m_tc{0};
    Time m_baseRtt{MicroSeconds(10)};

    Ipv4Address m_dstAddr;
    Ptr<Ipv4Route> m_cachedRoute;

    uint64_t m_totalBytes{0};
    uint32_t m_totalPkts{0};
    uint32_t m_nextUnsentPsn{0};
    // Zero denotes a full-sized tail. Only a short PSN followed by another
    // Send after transmission needs an exception to the normal MSS rule.
    uint32_t m_tailBytes{0};
    std::unordered_map<uint32_t, uint32_t> m_shortPsnBytes;

    std::vector<uint8_t> m_psnState; // 0=unsent, 1=inflight, 2=queued_retx, 3=acked
    std::deque<uint32_t> m_retxQueue;
    std::map<uint32_t, InflightEntry> m_inflight;

    uint64_t m_sentPkts{0};
    uint64_t m_sentBytes{0};
    uint64_t m_retxPkts{0};
    uint64_t m_retxBytes{0};
    uint64_t m_ackedPkts{0};
    uint64_t m_ackedBytes{0};
    uint64_t m_rtoLossCount{0};

    Time m_startTime{Time(0)};
    Time m_finishTime{Time(0)};
    bool m_completed{false};
    std::shared_ptr<RoCEv2Socket::Stats> m_compatStats;
};

} // namespace ns3

#endif // UET_SOCKET_H
