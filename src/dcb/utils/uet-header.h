/*
 * Ultra Ethernet Transport (UE 1.1) Header, CSIG Codec & Switch/Diagnostic Tags
 * Stage 1 CoRCCC Prototype
 */

#ifndef UET_HEADER_H
#define UET_HEADER_H

#include "ns3/header.h"
#include "ns3/tag.h"

#include <cstdint>

namespace ns3
{

/**
 * UE 1.1 CSIG max(Delay) quantization helper (5-bit logarithmic bucket table).
 * Both quantized and unquantized values are represented in nanoseconds.
 */
class UetCsigCodec
{
  public:
    static constexpr uint8_t NUM_BUCKETS = 32;

    static uint8_t QuantizeDelayNs(uint32_t delayNs);
    static uint32_t DequantizeDelayNs(uint8_t bucket);
    static uint32_t ApplyMode(uint32_t rawDelayNs, bool quantized);
};

/**
 * Compact wire header representing UE 1.1 PDS (Request / ACK / NACK / Credit CP / Credit Req CP)
 * plus carried CSIG max(Delay) and credit metadata.
 *
 * Fixed serialized size: 44 bytes.
 */
class UetHeader : public Header
{
  public:
    static constexpr uint16_t UET_UDP_PORT = 4793;
    static constexpr uint32_t SERIALIZED_SIZE = 44;

    enum PacketType : uint8_t
    {
        DATA = 0,
        ACK = 1,
        NACK = 2,
        CREDIT_CP = 3,
        CREDIT_REQ_CP = 4
    };

    enum NackReason : uint8_t
    {
        NACK_NONE = 0,
        NACK_TRIM = 1,
        NACK_LAST_HOP_TRIM = 2,
        NACK_OOO = 3
    };

    enum FlagBits : uint8_t
    {
        FLAG_AR = 1u << 0,               // Ack Request (0 for Credit CP per UE 1.1)
        FLAG_M_ECN = 1u << 1,            // pds.flags.m (ECN echo)
        FLAG_RETX = 1u << 2,             // Retransmission marker
        FLAG_TRIMMED = 1u << 3,          // Packet was trimmed in-flight
        FLAG_FIN = 1u << 4,              // Final packet of message/flow
        FLAG_CSIG_VALID = 1u << 5,       // CSIG max(Delay) populated
        FLAG_CSIG_QUANTIZED = 1u << 6,   // CSIG value is quantized
        FLAG_CREDIT_OVERCOMMIT = 1u << 7 // SIRD overcommit hint (used in Stage 3)
    };

    // UE 1.1 Table 3-86 compatible DSCP bit-coding preserving lower 3-bit priority [0..7]
    // Normal traffic:    DSCP = 0x00 | prio (0..7)
    // Trimmable UET:     DSCP = 0x20 | prio (32..39)
    // Trimmed header:    DSCP = 0x38 | tc_high (56..63)
    static constexpr uint8_t DSCP_CLASS_MASK = 0x38;
    static constexpr uint8_t DSCP_TRIMMABLE_PREFIX = 0x20;
    static constexpr uint8_t DSCP_TRIMMED_PREFIX = 0x38;
    static constexpr uint8_t DSCP_TRIMMED_LASTHOP_PREFIX = 0x30;

    static inline uint8_t MakeTrimmableDscp(uint8_t priority)
    {
        return static_cast<uint8_t>(DSCP_TRIMMABLE_PREFIX | (priority & 0x07u));
    }

    static inline uint8_t MakeTrimmedDscp(uint8_t highPriority, bool lastHop = false)
    {
        const auto prefix = lastHop ? DSCP_TRIMMED_LASTHOP_PREFIX : DSCP_TRIMMED_PREFIX;
        return static_cast<uint8_t>(prefix | (highPriority & 0x07u));
    }

    static inline bool IsDscpTrimmable(uint8_t dscp)
    {
        return (dscp & DSCP_CLASS_MASK) == DSCP_TRIMMABLE_PREFIX;
    }

    static inline bool IsDscpTrimmed(uint8_t dscp)
    {
        return (dscp & DSCP_CLASS_MASK) == DSCP_TRIMMED_PREFIX || IsLastHopDscp(dscp);
    }

    static inline bool IsLastHopDscp(uint8_t dscp)
    {
        return (dscp & DSCP_CLASS_MASK) == DSCP_TRIMMED_LASTHOP_PREFIX;
    }

    // Explicit 256B credit quantization helpers (UE 1.1 §3.6.14: wire unit = 256B, internal = uint64_t bytes)
    // UE 1.1 §§3.6.9.1–3: cumulative fields wrap, they never saturate.
    // The unquantized 32-bit mode is reserved for simulator comparisons.
    static constexpr uint32_t NOMINAL_OVERHEAD = 8 + SERIALIZED_SIZE + 40;
    static uint32_t EncodeCreditBytes(uint64_t bytes, bool quantized)
    {
        return quantized ? ((bytes >> 8) + ((bytes & 255) != 0)) & 0xffffffu
                         : static_cast<uint32_t>(bytes);
    }

    static uint64_t DecodeCreditWire(uint32_t wire, bool quantized)
    {
        return quantized ? (static_cast<uint64_t>(wire & 0xffffffu) << 8) : wire;
    }

    // With outstanding credit below half the modulus, old or duplicate CPs cannot
    // move the high-water mark forward. Both modes have a 2^32 byte period.
    static uint64_t ExpandCounter(uint64_t previous, uint64_t wireBytes)
    {
        uint32_t step = static_cast<uint32_t>(wireBytes - previous);
        return step < 0x80000000u ? previous + step : previous;
    }

    static TypeId GetTypeId();
    TypeId GetInstanceTypeId() const override;

    UetHeader();
    ~UetHeader() override = default;

    void SetPacketType(PacketType t) { m_pktType = static_cast<uint8_t>(t); }
    PacketType GetPacketType() const { return static_cast<PacketType>(m_pktType); }

    void SetFlags(uint8_t f) { m_flags = f; }
    uint8_t GetFlags() const { return m_flags; }
    void SetFlag(FlagBits bit, bool on)
    {
        if (on)
            m_flags |= static_cast<uint8_t>(bit);
        else
            m_flags &= static_cast<uint8_t>(~bit);
    }
    bool HasFlag(FlagBits bit) const { return (m_flags & static_cast<uint8_t>(bit)) != 0; }

    void SetNackReason(NackReason r) { m_nackReason = static_cast<uint8_t>(r); }
    NackReason GetNackReason() const { return static_cast<NackReason>(m_nackReason); }

    void SetTc(uint8_t tc) { m_tc = tc; }
    uint8_t GetTc() const { return m_tc; }

    void SetCccId(uint32_t id) { m_cccId = id; }
    uint32_t GetCccId() const { return m_cccId; }

    void SetPdcId(uint32_t id) { m_pdcId = id; }
    uint32_t GetPdcId() const { return m_pdcId; }

    void SetPsn(uint32_t psn) { m_psn = psn; }
    uint32_t GetPsn() const { return m_psn; }

    void SetAckPsn(uint32_t psn) { m_ackPsn = psn; }
    uint32_t GetAckPsn() const { return m_ackPsn; }

    void SetCreditFieldWire(uint32_t v) { m_creditField = v; }
    uint32_t GetCreditFieldWire() const { return m_creditField; }

    void SetCreditBytes(uint64_t bytes, bool quantize256B)
    {
        m_creditField = EncodeCreditBytes(bytes, quantize256B);
    }
    uint64_t GetCreditBytes(bool quantize256B) const
    {
        return DecodeCreditWire(m_creditField, quantize256B);
    }

    void SetPayloadBytes(uint32_t bytes) { m_payloadBytes = bytes; }
    uint32_t GetPayloadBytes() const { return m_payloadBytes; }

    void SetEntropyPort(uint16_t port) { m_entropyPort = port; }
    uint16_t GetEntropyPort() const { return m_entropyPort; }

    void SetCsigDelayNs(uint32_t delayNs, bool quantized)
    {
        m_csigDelayNs = delayNs;
        SetFlag(FLAG_CSIG_VALID, true);
        SetFlag(FLAG_CSIG_QUANTIZED, quantized);
    }
    uint32_t GetCsigDelayNs() const { return m_csigDelayNs; }

    void SetTxTimestampNs(uint64_t tsNs) { m_txTimestampNs = tsNs; }
    uint64_t GetTxTimestampNs() const { return m_txTimestampNs; }

    void Print(std::ostream& os) const override;
    uint32_t GetSerializedSize() const override;
    void Serialize(Buffer::Iterator start) const override;
    uint32_t Deserialize(Buffer::Iterator start) override;

  private:
    uint8_t m_pktType{0};
    uint8_t m_flags{0};
    uint8_t m_nackReason{0};
    uint8_t m_tc{0};
    uint32_t m_cccId{0};
    uint32_t m_pdcId{0};
    uint32_t m_psn{0};
    uint32_t m_ackPsn{0};
    uint32_t m_creditField{0};
    uint32_t m_payloadBytes{0};
    uint16_t m_entropyPort{0};
    uint16_t m_reserved{0};
    uint32_t m_csigDelayNs{0};
    uint64_t m_txTimestampNs{0};
};

/**
 * Switch-local SOP ingress timestamp tag for CSIG max(Delay) = t_egress_sop - t_ingress_sop.
 * Attached on switch Receive(), removed on switch EgressProcess(). No clock sync required.
 */
class CsigIngressTimeTag : public Tag
{
  public:
    static TypeId GetTypeId();
    TypeId GetInstanceTypeId() const override;
    uint32_t GetSerializedSize() const override;
    void Serialize(TagBuffer i) const override;
    void Deserialize(TagBuffer i) override;
    void Print(std::ostream& os) const override;

    CsigIngressTimeTag() = default;
    explicit CsigIngressTimeTag(uint64_t ingressNs) : m_ingressNs(ingressNs) {}

    void SetIngressTimeNs(uint64_t ns) { m_ingressNs = ns; }
    uint64_t GetIngressTimeNs() const { return m_ingressNs; }

  private:
    uint64_t m_ingressNs{0};
};

/**
 * In-flight switch hardware telemetry metadata carried alongside packet headers:
 *   - maxDelayNs: CSIG max(Delay) across all hops
 *   - trimmed / lastHopTrim: set by switch hardware Packet Trimming
 */
class UetSwitchMetaTag : public Tag
{
  public:
    static TypeId GetTypeId();
    TypeId GetInstanceTypeId() const override;
    uint32_t GetSerializedSize() const override;
    void Serialize(TagBuffer i) const override;
    void Deserialize(TagBuffer i) override;
    void Print(std::ostream& os) const override;

    UetSwitchMetaTag() = default;
    // Egress-port ECN capability. This does not clear an incoming CE mark.
    bool suppressEcn{false};
    // Simulation-only observer metadata. Never read by CC or route selection.
    uint32_t firstEgress{0};
    uint16_t previousPort{0};
    uint8_t cause{0};

    void UpdateMaxDelayNs(uint32_t delayNs, bool quantized)
    {
        m_csigValid = 1;
        m_csigQuantized = quantized ? 1 : 0;
        if (delayNs > m_csigMaxDelayNs)
        {
            m_csigMaxDelayNs = delayNs;
        }
    }

    uint32_t GetCsigMaxDelayNs() const { return m_csigMaxDelayNs; }
    bool IsCsigValid() const { return m_csigValid != 0; }
    bool IsCsigQuantized() const { return m_csigQuantized != 0; }

    void SetTrimmed(bool lastHop)
    {
        m_trimmed = 1;
        m_lastHopTrim = lastHop ? 1 : 0;
    }
    bool IsTrimmed() const { return m_trimmed != 0; }
    bool IsLastHopTrim() const { return m_lastHopTrim != 0; }

  private:
    uint32_t m_csigMaxDelayNs{0};
    uint8_t m_csigValid{0};
    uint8_t m_csigQuantized{0};
    uint8_t m_trimmed{0};
    uint8_t m_lastHopTrim{0};
};

/**
 * Read-only ground-truth diagnostic tag for measuring invalid_lb_switch_count.
 * NEVER read by CC or PCM LB decision logic! Only distinguishes whether ECN CE
 * originated from a core/leaf switch queue vs local receiver-side Jakiro DHTB.
 */
class UetEcnDiagTag : public Tag
{
  public:
    static TypeId GetTypeId();
    TypeId GetInstanceTypeId() const override;
    uint32_t GetSerializedSize() const override;
    void Serialize(TagBuffer i) const override;
    void Deserialize(TagBuffer i) override;
    void Print(std::ostream& os) const override;

    UetEcnDiagTag() = default;

    void SetMarkedBySwitchEcn(bool v) { m_markedBySwitchEcn = v ? 1 : 0; }
    bool IsMarkedBySwitchEcn() const { return m_markedBySwitchEcn != 0; }

    void SetMarkedByLastHopSwitchEcn(bool v) { m_markedByLastHopSwitchEcn = v ? 1 : 0; }
    bool IsMarkedByLastHopSwitchEcn() const { return m_markedByLastHopSwitchEcn != 0; }

    void SetMarkedByLocalDhtbEcn(bool v) { m_markedByLocalDhtbEcn = v ? 1 : 0; }
    bool IsMarkedByLocalDhtbEcn() const { return m_markedByLocalDhtbEcn != 0; }

    void SetMarkedThisHop(bool v) { m_markedThisHop = v ? 1 : 0; }
    bool IsMarkedThisHop() const { return m_markedThisHop != 0; }

  private:
    uint8_t m_markedBySwitchEcn{0};
    uint8_t m_markedByLastHopSwitchEcn{0};
    uint8_t m_markedByLocalDhtbEcn{0};
    uint8_t m_markedThisHop{0};
};

} // namespace ns3

#endif // UET_HEADER_H
