/*
 * Ultra Ethernet Transport (UE 1.1 §3.6.13) NSCC source algorithm
 * Stage 1 CoRCCC Prototype
 */

#ifndef UET_NSCC_H
#define UET_NSCC_H

#include <cstdint>

namespace ns3
{

struct UetNsccConfig
{
    uint64_t linkSpeedBps{800000000000ULL};
    uint64_t baseRttNs{10000ULL};
    uint32_t mtuBytes{4096u};
    bool csigMaxDelayEnable{true};
    double targetQdelayRatio{0.75}; // UE 1.1 default ~0.75 * base_rtt
    bool trimming{true};
    uint32_t csigMissingThreshold{0};
    double gamma{0.8};
    double maxMdJump{0.5};
};

/**
 * Native UE 1.1 NSCC window-based congestion controller (ECN + RTT / CSIG max(Delay)).
 * Can run standalone (UET_NSCC) or coupled with RCCC (UET_NSCC_RCCC).
 */
class UetNsccController
{
  public:
    UetNsccController() = default;
    explicit UetNsccController(const UetNsccConfig& cfg);

    void Configure(const UetNsccConfig& cfg);

    bool CanSend(uint32_t nominalPktBytes) const;
    void OnSend(uint32_t nominalPktBytes);
    void Retire(uint32_t bytes) { m_inflightBytes -= bytes; }
    void OnAck(uint32_t newlyAckedBytes,
               bool ecnMarked,
               uint64_t rttNs,
               bool csigValid,
               uint32_t csigDelayNs,
               bool isRetx,
               uint64_t nowNs, bool removeInflight = true);
    void OnNack(uint32_t pktBytes, bool isTrim, bool rcccActive, uint64_t nowNs, bool lastHop = false);
    void OnInferredLoss(uint32_t pktBytes, uint64_t nowNs);

    uint64_t GetCwndBytes() const { return m_cwndBytes; }
    uint64_t GetMaxWndBytes() const { return m_maxWndBytes; }
    uint64_t GetBdpBytes() const { return m_bdpBytes; }
    int64_t GetInflightBytes() const { return m_inflightBytes; }

    uint64_t GetAckCount() const { return m_ackCount; }
    uint64_t GetEcnAckCount() const { return m_ecnAckCount; }
    uint64_t GetMdCount() const { return m_mdCount; }

  private:
    void ClampCwnd();
    bool QuickAdapt(bool loss, bool mark, uint64_t delayNs, uint64_t nowNs);
    void ObserveDelay(uint64_t delayNs);
    uint64_t m_baseNs{}, m_avgNs{}, m_qaEndNs{}, m_ignoreBytes{}, m_ignoredBytes{};
    uint64_t m_achievedBytes{}, m_receivedBytes{}, m_fiCount{}, m_lastAdjustNs{};
    uint64_t m_missing{}, m_lastSampleNs{};
    bool m_triggerQa{}, m_fast{}, m_haveDelay{};
    double m_inc{}, m_alpha{};

    UetNsccConfig m_cfg{};
    uint64_t m_bdpBytes{1000000ULL};
    uint64_t m_maxWndBytes{1500000ULL};
    uint64_t m_minCwndBytes{4096ULL};
    uint64_t m_targetQdelayNs{7500ULL};
    uint64_t m_cwndBytes{1000000ULL};
    int64_t m_inflightBytes{0}; // Signed per UE 1.1 §3.6.13 footnote

    double m_scalingA{1.0};
    double m_fiBytes{20480.0};
    double m_etaBytes{614.4};
    uint64_t m_lastMdNs{0};
    uint64_t m_lastQaNs{0};
    uint64_t m_lastEcnNs{0};
    uint64_t m_qaBytesAcked{0};

    uint64_t m_ackCount{0};
    uint64_t m_ecnAckCount{0};
    uint64_t m_mdCount{0};
};

} // namespace ns3

#endif // UET_NSCC_H
