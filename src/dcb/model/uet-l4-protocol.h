/*
 * Ultra Ethernet Transport (UE 1.1) L4 Protocol
 * Manages per-(SrcFEP, DstFEP, TC) CCC aggregation, RCCC/NSCC engines,
 * PCM multipath spraying, per-FEP RCCC Receiver, and NIC-rate TX pacing.
 * Stage 1 CoRCCC Prototype
 */

#ifndef UET_L4_PROTOCOL_H
#define UET_L4_PROTOCOL_H

#include "udp-based-l4-protocol.h"
#include "uet-nscc.h"
#include "uet-pcm-load-balancer.h"
#include "uet-rccc.h"
#include "uet-socket.h"
#include "ns3/uet-header.h"

#include "ns3/data-rate.h"
#include "ns3/event-id.h"
#include "ns3/nstime.h"

#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <unordered_map>
#include <utility>
#include <vector>

namespace ns3
{

enum UetCcMode : uint8_t
{
    UET_CC_RCCC = 0,
    UET_CC_NSCC = 1,
    UET_CC_NSCC_RCCC = 2
};

struct UetNodeStats
{
    uint64_t lbPenaltyCount{0};
    uint64_t lbNaturalChanges{0};
    uint64_t lbPathChanges{0};
    uint64_t invalidPathChanges{0};
    uint64_t unresolvedPathChanges{0};
    uint64_t pendingRetxBytes{0};
    uint64_t inflightPkts{0};
    uint64_t creditTimeoutCount{0};
    uint64_t dataTxPkts{0};
    uint64_t dataTxBytes{0};
    uint64_t retxPkts{0};
    uint64_t retxBytes{0};
    uint64_t ackTxPkts{0};
    uint64_t ackRxPkts{0};
    uint64_t ackEcnRxPkts{0};
    uint64_t nackTxPkts{0};
    uint64_t nackRxPkts{0};
    uint64_t trimNackRxPkts{0};
    uint64_t lastHopTrimNackRxPkts{0};
    uint64_t creditCpTxPkts{0};
    uint64_t creditCpRxPkts{0};
    uint64_t creditReqTxPkts{0};
    uint64_t creditReqRxPkts{0};
    uint64_t rtoLossCount{0};
    uint64_t rxDataPkts{0};
    uint64_t rxDupDataPkts{0};
    uint64_t rxDeliveredBytes{0};
    uint64_t rxTrimmedPkts{0};
    uint64_t rxCsigValidPkts{0};
    uint32_t maxObservedCsigDelayNs{0};
    uint64_t lbEntropySwitchCount{0};
    uint64_t validLbSwitchCount{0};
    uint64_t invalidLbSwitchCount{0};
    uint64_t invalidLbDhtbSwitchCount{0};
    uint64_t invalidLbLastHopSwitchCount{0};
    uint64_t activeCccCount{0};
    uint64_t totalPdcCount{0};
    uint64_t firstLbSwitchNs{0};
    uint64_t lastLbSwitchNs{0};
};

class UetL4Protocol : public UdpBasedL4Protocol
{
  public:
    static constexpr uint16_t PROT_NUMBER = UetHeader::UET_UDP_PORT;
    static constexpr uint32_t DEFAULT_SERVICE_PORT = 100u;

    static TypeId GetTypeId();

    UetL4Protocol();
    ~UetL4Protocol() override;

    using UdpBasedL4Protocol::Allocate;
    InnerEndPoint* Allocate(uint32_t dstPort) override;
    bool CheckLocalPortExist(uint32_t localPort);

    uint16_t GetProtocolNumber() const override { return PROT_NUMBER; }
    uint32_t GetInnerProtocolHeaderSize() const override { return UetHeader::SERIALIZED_SIZE; }
    uint32_t GetHeaderSize() const override;
    uint32_t GetDefaultServicePort() const override { return DEFAULT_SERVICE_PORT; }
    static uint32_t DefaultServicePort() { return DEFAULT_SERVICE_PORT; }

    Ptr<Socket> CreateSocket() override;

    uint32_t ParseInnerPort(Ptr<Packet> packet,
                            Ipv4Header header,
                            uint16_t port,
                            Ptr<Ipv4Interface> incomingIntf) override;

    // Invoked by UetSocket::DoSendTo when new flow bytes arrive
    void OnSocketNewData(Ptr<UetSocket> socket, uint64_t addedBytes, uint32_t addedPkts);

    UetCcMode GetCcMode() const { return m_ccMode; }
    UetNodeStats CollectNodeStats() const;

    // Expose receiver credit_rate setter for Stage 2 CoRCCC integration (kept constant in Stage 1)
    void SetReceiverCreditRate(Ipv4Address localIp, uint8_t tc, double creditRate);

  protected:
    void DoDispose() override;
    void FinishSetup(Ipv4EndPoint* const udpEndPoint) override;

  private:
    struct SenderCcc
    {
        UetCccKey key{};
        uint32_t cccId{0};
        Ipv4Address srcIp;
        Ipv4Address dstIp;
        uint8_t tc{0};
        uint32_t outDevIdx{1};
        uint32_t mtuBytes{4096u};
        uint64_t baseRttNs{10000ULL};
        Ptr<Ipv4Route> route;

        UetRcccSender rccc;
        UetNsccController nscc;
        UetPcmLoadBalancer lb;

        std::vector<Ptr<UetSocket>> pdcs;
        uint32_t rrCursor{0};
        bool queuedInPacer{false};
        EventId rtoCheckEvent;
    };

    struct PortTxPacer
    {
        std::deque<UetCccKey> readyQueue;
        bool busy{false};
        EventId nextTxEvent;
        DataRate linkRate{DataRate("800Gbps")};
    };

    struct RxPdcKey
    {
        uint32_t srcIp{0};
        uint32_t dstIp{0};
        uint32_t pdcId{0};
        bool operator==(const RxPdcKey& o) const
        {
            return srcIp == o.srcIp && dstIp == o.dstIp && pdcId == o.pdcId;
        }
        size_t operator()(const RxPdcKey& k) const
        {
            return std::hash<uint64_t>{}((uint64_t(k.srcIp) << 32) ^ k.dstIp ^
                                         (uint64_t(k.pdcId) * 0x9e3779b97f4a7c15ULL));
        }
        bool operator<(const RxPdcKey& o) const
        {
            return std::tie(srcIp, dstIp, pdcId) < std::tie(o.srcIp, o.dstIp, o.pdcId);
        }
    };

    struct RxPdcState
    {
        uint32_t cumAckPsn{0};
        uint64_t nominalBytes{0};
        // Sparse, bounded receive window. Each interval is indexed at both
        // ends, so closing a hole never walks a list of individual packets.
        std::unordered_map<uint32_t, uint32_t> starts, ends;
        struct Block { uint32_t epoch{}; uint64_t mask{}; };
        std::unordered_map<uint32_t, Block> seen;
        bool Accept(uint32_t psn);
        uint64_t deliveredBytes{0};
        uint64_t deliveredPkts{0};
    };

    void HandleUdpReceive(Ptr<Packet> packet,
                          Ipv4Header header,
                          uint16_t udpSrcPort,
                          Ptr<Ipv4Interface> incomingIntf);

    std::shared_ptr<SenderCcc> GetOrCreateSenderCcc(Ptr<UetSocket> socket);
    std::shared_ptr<UetRcccReceiver> GetOrCreateReceiver(Ipv4Address localDstIp,
                                                         uint8_t tc,
                                                         uint32_t mtuHint);
    uint64_t GetEffectiveNsccCwnd(const SenderCcc& ccc) const;
    bool CanCccTransmit(SenderCcc& ccc, uint32_t nextPayloadBytes);
    void EnqueueCccForTx(const std::shared_ptr<SenderCcc>& ccc);
    void RunPortPacer(uint32_t outDevIdx);
    void CheckCccRto(UetCccKey key);
    void EnsureRtoTimerRunning(const std::shared_ptr<SenderCcc>& ccc);

    void SendCreditRequestCp(UetCccKey key, uint64_t creditTargetBytes);
    void SendCreditCpFromReceiver(Ipv4Address localSrcIp,
                                  Ipv4Address dstSenderIp,
                                  uint32_t cccId,
                                  uint8_t tc,
                                  uint64_t cumulativeCreditBytes);
    void SendControlPacket(Ipv4Address saddr,
                           Ipv4Address daddr,
                           const UetHeader& hdr,
                           uint16_t udpSrcPort,
                           const UetEcnDiagTag* diagTagToEcho);

    Ptr<Ipv4Route> ResolveRoute(Ipv4Address saddr, Ipv4Address daddr) const;
    DataRate ResolveDeviceRate(uint32_t devIdx) const;
    uint8_t ResolveSafeControlPriority(uint32_t devIdx) const;

    // Configurable Attributes
    enum Delivery { RUD, ROD };
    Delivery m_delivery{RUD};
    UetCcMode m_ccMode{UET_CC_RCCC};
    uint32_t m_mtuBytes{4096u};
    Time m_baseRtt{MicroSeconds(10)};
    uint32_t m_creditBatchK{4u};
    uint32_t m_minCreditGrantBytes{0u};
    double m_creditRate{1.0};
    bool m_enableTrimDscp{true};
    bool m_quantizeCredit256B{true};
    UetLbMode m_lbMode{UET_LB_ECN_AWARE};
    uint32_t m_lbEntropyCount{16u};
    Time m_rto{MicroSeconds(200)};
    Time m_sourceCreditTimeout{MicroSeconds(50)};
    uint8_t m_controlPriority{7u};
    bool m_nsccUseCsig{true};
    bool m_enableIdlePreCredit{false};
    bool m_fixedBatchCreditCadence{true};
    DataRate m_rcccLinkRate{DataRate("0bps")};

    // CCC_ID is 8 bits, local to a pair of FEPs (UE 1.1 §3.6.14.1).
    using CccIndex = std::tuple<uint32_t, uint32_t, uint32_t>;
    std::map<std::pair<uint32_t, uint32_t>, uint32_t> m_nextCccId;
    uint32_t m_nextPdcId{1u};

    std::map<UetCccKey, std::shared_ptr<SenderCcc>> m_senderCccs;
    std::map<CccIndex, UetCccKey> m_cccIdToKey;
    std::map<uint32_t, Ptr<UetSocket>> m_pdcMap;
    std::map<uint32_t, PortTxPacer> m_portPacers;

    // Receiver state per (localDstIp, tc) and per (srcIp, dstIp, pdcId)
    struct RxHash
    {
        size_t operator()(const RxPdcKey& key) const { return key(key); }
    };
    std::unordered_map<uint64_t, std::shared_ptr<UetRcccReceiver>> m_receivers;
    std::unordered_map<uint64_t, std::unordered_map<uint16_t,uint32_t>> m_observedRoutes;
    std::unordered_map<RxPdcKey, RxPdcState, RxHash> m_rxPdcs;

    UetNodeStats m_stats{};
};

} // namespace ns3

#endif // UET_L4_PROTOCOL_H
