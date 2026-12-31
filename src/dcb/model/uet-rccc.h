/*
 * Ultra Ethernet Transport (UE 1.1 §3.6.14) RCCC Sender & Receiver Core Engines
 * Stage 1 CoRCCC Prototype (Native UE 1.1 RCCC; no CoRCCC DHTB modifications yet)
 */

#ifndef UET_RCCC_H
#define UET_RCCC_H

#include "ns3/callback.h"
#include "ns3/event-id.h"
#include "ns3/ipv4-address.h"
#include "ns3/nstime.h"

#include <cstdint>
#include <deque>
#include <functional>
#include <unordered_map>
#include <list>
#include <tuple>

namespace ns3
{

/**
 * UE 1.1 §3.2.3 CCC Aggregation Key:
 * Multiple concurrent flows/PDCs sharing (SrcFEP, DstFEP, TC) share a single CCC.
 */
struct UetCccKey
{
    uint32_t srcIp{0};
    uint32_t dstIp{0};
    uint8_t tc{0};
    uint32_t rodPdc{0};

    bool operator<(const UetCccKey& o) const
    {
        return std::tie(srcIp, dstIp, tc, rodPdc) < std::tie(o.srcIp, o.dstIp, o.tc, o.rodPdc);
    }
    bool operator==(const UetCccKey& o) const
    {
        return srcIp == o.srcIp && dstIp == o.dstIp && tc == o.tc && rodPdc == o.rodPdc;
    }
};

struct UetRcccSenderConfig
{
    uint32_t cccId{0};
    uint32_t mtuBytes{4096u};
    uint64_t bdpBytes{1000000ULL};
    uint64_t maxWndBytes{1500000ULL};
    uint64_t initialSpecCreditBytes{0}; // 0 => defaults to MaxWnd (native UE 1.1 §3.6.14)
    uint64_t sourceCreditTimeoutNs{50000ULL};
    bool quantize256B{true};
};

/**
 * Per-CCC RCCC Source State Machine (UE 1.1 §3.6.14.3–§3.6.14.4).
 * All internal credit counters use 64-bit byte quantities to eliminate premature 24-bit wrap;
 * 256B quantization is performed explicitly in wire header codec helpers.
 */
class UetRcccSender
{
  public:
    using SendCreditReqCallback = std::function<void(uint64_t)>; // arg: credit_target_bytes

    UetRcccSender() = default;
    explicit UetRcccSender(const UetRcccSenderConfig& cfg);
    ~UetRcccSender();

    void Configure(const UetRcccSenderConfig& cfg);
    void SetSendCreditReqCallback(SendCreditReqCallback cb) { m_sendCreditReqCb = cb; }

    // UE 1.1 §3.6.14.4 CCC API Events
    void OnNewData(uint64_t addedBytes, uint64_t nsccCwndBytes);
    bool CanSend(uint64_t nsccCwndBytes, uint32_t nextBytes = 1);
    void CancelPendingRetx(uint32_t bytes);
    void OnSend(uint32_t nominalPktBytes, bool isRetx, uint64_t nsccCwndBytes);
    void OnAck(bool pdcPresent, uint64_t nsccCwndBytes);
    void OnNack(bool pdcPresent, uint32_t retxBytes, uint64_t nsccCwndBytes);
    void OnInferredLoss(bool pdcPresent, uint32_t retxBytes, uint64_t nsccCwndBytes);
    void OnCreditUpdate(uint64_t cumulativeCreditBytes, uint64_t nsccCwndBytes);
    void OnSourceCreditTimer();

    // Recompute pull target (monotonically non-decreasing, bytes)
    uint64_t ComputeCreditTarget(uint64_t nsccCwndBytes) const;
    void StopSpeculating(bool pdcPresent);

    uint64_t GetCreditTargetBytes() const { return m_creditTargetBytes; }
    uint64_t GetCumulativeCreditBytes() const { return m_cumulativeCreditBytes; }
    int64_t GetAvailableCreditBytes() const { return m_creditBytes; }
    bool IsSpeculating() const { return m_speculating; }
    uint64_t GetBacklogBytes() const { return m_backlogBytes; }
    uint64_t GetRtxBacklogBytes() const { return m_rtxBacklogBytes; }
    uint32_t GetInflightPkts() const { return m_inflightPkts; }
    uint64_t GetCreditReqSentCount() const { return m_creditReqSentCount; }
    uint64_t GetCreditCpRecvCount() const { return m_creditCpRecvCount; }
    uint64_t GetSourceCreditTimerFireCount() const { return m_sourceCreditTimerFires; }

    void CancelTimers();

  private:
    bool IsReadyState() const;
    void UpdateSourceCreditTimer();
    uint64_t RoundToWireQuant(uint64_t bytes) const;

    UetRcccSenderConfig m_cfg{};
    int64_t m_creditBytes{0};
    bool m_speculating{true};
    uint64_t m_cumulativeCreditBytes{0};
    uint64_t m_creditTargetBytes{0};
    bool m_creditTargetSent{false};
    uint64_t m_backlogBytes{0};
    uint64_t m_rtxBacklogBytes{0};
    uint32_t m_inflightPkts{0};
    uint32_t m_nextBytes{1};
    uint64_t m_lastNsccCwndBytes{UINT64_MAX};

    EventId m_sourceCreditTimer;
    SendCreditReqCallback m_sendCreditReqCb;

    uint64_t m_creditReqSentCount{0};
    uint64_t m_creditCpRecvCount{0};
    uint64_t m_sourceCreditTimerFires{0};
};

struct UetRcccReceiverConfig
{
    uint64_t linkSpeedBps{800000000000ULL};
    uint32_t mtuBytes{4096u};
    uint32_t kBatchMtu{4u};              // UE 1.1 §3.6.14.6: default 4-8 MTUs per Credit CP
    uint32_t minGrantBytes{0u};          // Optional floor for small MTUs
    uint64_t maxWndBytes{1500000ULL};    // Cap for idle speculative pre-credit
    double creditRate{1.0};              // UE 1.1 §3.6.14.7 global variable in (0, 1]
    bool enableIdlePreCredit{false};     // Optional UE 1.1 idle sender pre-crediting
    bool quantize256B{true};
    bool fixedBatchCadence{true};        // UE 1.1 §3.6.14.6: tick every k*MTU/(linkspeed*credit_rate)
};

/**
 * Per-FEP/VM RCCC Destination State Machine (UE 1.1 §3.6.14.5–§3.6.14.6).
 * Maintains active_senders / idle_senders round-robin lists and a single credit_timer
 * per FEP/VM traffic class.
 */
class UetRcccReceiver
{
  public:
    struct SourceKey
    {
        uint32_t srcIp{0};
        uint32_t cccId{0};
        bool operator<(const SourceKey& o) const
        {
            return std::tie(srcIp, cccId) < std::tie(o.srcIp, o.cccId);
        }
        bool operator==(const SourceKey& o) const
        {
            return srcIp == o.srcIp && cccId == o.cccId;
        }
    };

    struct PerSourceState
    {
        Ipv4Address srcIp;
        uint32_t cccId{0};
        uint8_t tc{0};
        uint64_t cumulativeCreditBytes{0};
        uint64_t creditTargetBytes{0};
        bool inActive{false};
        bool inIdle{false};
        std::list<SourceKey>::iterator idlePosition;
    };

    // args: srcIp, cccId, tc, cumulativeCreditBytes
    using SendCreditCpCallback = std::function<void(Ipv4Address, uint32_t, uint8_t, uint64_t)>;

    UetRcccReceiver() = default;
    explicit UetRcccReceiver(const UetRcccReceiverConfig& cfg);
    ~UetRcccReceiver();

    void Configure(const UetRcccReceiverConfig& cfg);
    void SetSendCreditCpCallback(SendCreditCpCallback cb) { m_sendCreditCpCb = cb; }

    void SetCreditRate(double rate);
    double GetCreditRate() const { return m_creditRate; }

    // UE 1.1 §3.6.14.6: Invoked on receipt of DATA, trimmed DATA, or CREDIT_REQ_CP
    void OnRx(Ipv4Address srcIp,
              uint32_t cccId,
              uint8_t tc,
              uint64_t pktCreditTargetBytes,
              bool isCreditRequest);

    void OnCreditTimer();
    void CancelTimers();

    uint64_t GetCreditCpSentCount() const { return m_creditCpSentCount; }
    uint64_t GetTotalCreditGrantedBytes() const { return m_totalCreditGrantedBytes; }
    uint32_t GetActiveSenderCount() const { return static_cast<uint32_t>(m_activeSenders.size()); }

  private:
    void ArmTimerIfNeeded();
    struct SourceHash
    {
        size_t operator()(SourceKey k) const
        {
            return std::hash<uint64_t>{}((uint64_t(k.srcIp) << 32) | k.cccId);
        }
    };

    UetRcccReceiverConfig m_cfg{};
    double m_creditRate{1.0};
    std::unordered_map<SourceKey, PerSourceState, SourceHash> m_sources;
    std::deque<SourceKey> m_activeSenders;
    std::list<SourceKey> m_idleSenders;
    uint64_t m_nextGrantPs{0};
    uint64_t m_rateBps{1};
    uint64_t m_serviceRemainder{0};
    EventId m_creditTimer;
    SendCreditCpCallback m_sendCreditCpCb;

    uint64_t m_creditCpSentCount{0};
    uint64_t m_totalCreditGrantedBytes{0};
};

} // namespace ns3

#endif // UET_RCCC_H
