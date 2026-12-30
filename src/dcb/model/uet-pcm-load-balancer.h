/*
 * Ultra Ethernet Transport (UE 1.1 §3.6.18) PCM Multipath Load Balancer
 * Stage 1 CoRCCC Prototype
 */

#ifndef UET_PCM_LOAD_BALANCER_H
#define UET_PCM_LOAD_BALANCER_H

#include "ns3/uet-header.h"

#include <cstdint>
#include <vector>

namespace ns3
{

enum UetLbMode : uint8_t
{
    UET_LB_ROUND_ROBIN = 0, // Oblivious spraying
    UET_LB_ECN_AWARE = 1    // ECN / Trim-NACK / Timeout aware entropy avoidance
};

enum class UetLbEvent : uint8_t
{
    NO_ECN = 0,
    ECN = 1,
    TRIM_NACK = 2,
    TIMEOUT = 3
};

struct UetLbStats
{
    uint64_t penalties{0};
    uint64_t naturalChanges{0};
    uint64_t totalPacketsSelected{0};
    uint64_t lbEntropySwitchCount{0};
    uint64_t validLbSwitchCount{0};
    uint64_t invalidLbSwitchCount{0};
    uint64_t invalidLbDhtbSwitchCount{0};
    uint64_t invalidLbLastHopSwitchCount{0};
    uint64_t ecnEventsReceived{0};
    uint64_t trimNackEventsReceived{0};
    uint64_t timeoutEventsReceived{0};
    uint64_t firstEventNs{0};
    uint64_t lastEventNs{0};
};

/**
 * Per-CCC UDP source port entropy spraying load balancer with ECN-aware path avoidance.
 * Varies UDP srcPort across an entropy table so Leaf-Spine ECMP hashes across paths.
 */
class UetPcmLoadBalancer
{
  public:
    static constexpr uint16_t ENTROPY_PORT_BASE = 49152u;
    static constexpr uint16_t ENTROPY_PORT_STRIDE = 17u; // prime stride spreads ECMP hash evenly

    UetPcmLoadBalancer(uint32_t cccSeed = 0,
                       uint32_t entropyCount = 16,
                       UetLbMode mode = UET_LB_ECN_AWARE);

    void Configure(uint32_t cccSeed, uint32_t entropyCount, UetLbMode mode);

    // Pick UDP source port entropy for the next outgoing UET data packet
    uint16_t SelectEntropyPort();
    uint16_t LastPort() const { return m_lastPort; }
    uint8_t LastCause() const { return m_lastCause; }

    // Process ACK/NACK/Timeout path signal (note: ecnDiag is ONLY used for telemetry accounting,
    // NEVER for path selection decisions!)
    void ProcessEv(uint16_t entropyPort,
                   UetLbEvent ev,
                   uint64_t nowNs,
                   const UetEcnDiagTag& ecnDiag);

    const UetLbStats& GetStats() const { return m_stats; }
    UetLbMode GetMode() const { return m_mode; }
    uint32_t GetEntropyCount() const { return static_cast<uint32_t>(m_slots.size()); }

  private:
    struct EntropySlot
    {
        uint16_t port{ENTROPY_PORT_BASE};
        uint8_t weight{16};    // [1..16], reduced on congestion signal
        uint8_t cooldown{0};   // packets to skip after congestion mark
    };

    int FindSlotByPort(uint16_t port) const;
    void AdvanceCursorSkippingPenalized();

    UetLbMode m_mode{UET_LB_ECN_AWARE};
    std::vector<EntropySlot> m_slots;
    uint32_t m_cursor{0};
    uint32_t m_weightRem{1};
    uint16_t m_lastPort{0};
    uint8_t m_pendingCause{0};
    uint8_t m_lastCause{0};
    uint64_t m_feedbackNs{0};
    UetLbStats m_stats{};
};

} // namespace ns3

#endif // UET_PCM_LOAD_BALANCER_H
