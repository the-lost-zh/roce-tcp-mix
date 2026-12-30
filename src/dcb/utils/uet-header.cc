/*
 * Ultra Ethernet Transport (UE 1.1) Header, CSIG Codec & Switch/Diagnostic Tags
 * Stage 1 CoRCCC Prototype
 */

#include "uet-header.h"

#include "ns3/log.h"

#include <algorithm>
#include <array>

namespace ns3
{

NS_LOG_COMPONENT_DEFINE("UetHeader");

namespace
{
// 5-bit (32-bucket) piecewise-exponential quantization table in nanoseconds
// Monotonic under max(), covering 0 ns .. 16 ms for 100G/800G/1.6T fabrics
constexpr std::array<uint32_t, UetCsigCodec::NUM_BUCKETS> kCsigDelayBucketsNs = {
    0u,       64u,      128u,     256u,     512u,     1000u,    1500u,    2000u,
    3000u,    4000u,    6000u,    8000u,    12000u,   16000u,   24000u,   32000u,
    48000u,   64000u,   96000u,   128000u,  192000u,  256000u,  384000u,  512000u,
    768000u,  1024000u, 1536000u, 2048000u, 3072000u, 4096000u, 8192000u, 16384000u};
} // namespace

uint8_t
UetCsigCodec::QuantizeDelayNs(uint32_t delayNs)
{
    auto it = std::upper_bound(kCsigDelayBucketsNs.begin(), kCsigDelayBucketsNs.end(), delayNs);
    if (it == kCsigDelayBucketsNs.begin())
    {
        return 0;
    }
    return static_cast<uint8_t>((it - kCsigDelayBucketsNs.begin()) - 1);
}

uint32_t
UetCsigCodec::DequantizeDelayNs(uint8_t bucket)
{
    if (bucket >= NUM_BUCKETS)
    {
        bucket = NUM_BUCKETS - 1;
    }
    return kCsigDelayBucketsNs[bucket];
}

uint32_t
UetCsigCodec::ApplyMode(uint32_t rawDelayNs, bool quantized)
{
    if (!quantized)
    {
        return rawDelayNs;
    }
    return DequantizeDelayNs(QuantizeDelayNs(rawDelayNs));
}

NS_OBJECT_ENSURE_REGISTERED(UetHeader);

TypeId
UetHeader::GetTypeId()
{
    static TypeId tid = TypeId("ns3::UetHeader")
                            .SetParent<Header>()
                            .SetGroupName("Dcb")
                            .AddConstructor<UetHeader>();
    return tid;
}

TypeId
UetHeader::GetInstanceTypeId() const
{
    return GetTypeId();
}

UetHeader::UetHeader() = default;

void
UetHeader::Print(std::ostream& os) const
{
    os << "UetHeader(type=" << static_cast<uint32_t>(m_pktType)
       << " flags=0x" << std::hex << static_cast<uint32_t>(m_flags) << std::dec
       << " nackReason=" << static_cast<uint32_t>(m_nackReason)
       << " tc=" << static_cast<uint32_t>(m_tc)
       << " ccc=" << m_cccId << " pdc=" << m_pdcId
       << " psn=" << m_psn << " ackPsn=" << m_ackPsn
       << " credit=" << m_creditField << " payload=" << m_payloadBytes
       << " entropy=" << m_entropyPort << " csigNs=" << m_csigDelayNs
       << " txTsNs=" << m_txTimestampNs << ")";
}

uint32_t
UetHeader::GetSerializedSize() const
{
    return SERIALIZED_SIZE;
}

void
UetHeader::Serialize(Buffer::Iterator start) const
{
    Buffer::Iterator i = start;
    i.WriteU8(m_pktType);
    i.WriteU8(m_flags);
    i.WriteU8(m_nackReason);
    i.WriteU8(m_tc);
    i.WriteHtonU32(m_cccId);
    i.WriteHtonU32(m_pdcId);
    i.WriteHtonU32(m_psn);
    i.WriteHtonU32(m_ackPsn);
    i.WriteHtonU32(m_creditField);
    i.WriteHtonU32(m_payloadBytes);
    i.WriteHtonU16(m_entropyPort);
    i.WriteHtonU16(m_reserved);
    i.WriteHtonU32(m_csigDelayNs);
    i.WriteHtonU64(m_txTimestampNs);
}

uint32_t
UetHeader::Deserialize(Buffer::Iterator start)
{
    Buffer::Iterator i = start;
    m_pktType = i.ReadU8();
    m_flags = i.ReadU8();
    m_nackReason = i.ReadU8();
    m_tc = i.ReadU8();
    m_cccId = i.ReadNtohU32();
    m_pdcId = i.ReadNtohU32();
    m_psn = i.ReadNtohU32();
    m_ackPsn = i.ReadNtohU32();
    m_creditField = i.ReadNtohU32();
    m_payloadBytes = i.ReadNtohU32();
    m_entropyPort = i.ReadNtohU16();
    m_reserved = i.ReadNtohU16();
    m_csigDelayNs = i.ReadNtohU32();
    m_txTimestampNs = i.ReadNtohU64();
    return SERIALIZED_SIZE;
}

// ---------------- CsigIngressTimeTag ----------------

NS_OBJECT_ENSURE_REGISTERED(CsigIngressTimeTag);

TypeId
CsigIngressTimeTag::GetTypeId()
{
    static TypeId tid = TypeId("ns3::CsigIngressTimeTag")
                            .SetParent<Tag>()
                            .SetGroupName("Dcb")
                            .AddConstructor<CsigIngressTimeTag>();
    return tid;
}

TypeId
CsigIngressTimeTag::GetInstanceTypeId() const
{
    return GetTypeId();
}

uint32_t
CsigIngressTimeTag::GetSerializedSize() const
{
    return 8;
}

void
CsigIngressTimeTag::Serialize(TagBuffer i) const
{
    i.WriteU64(m_ingressNs);
}

void
CsigIngressTimeTag::Deserialize(TagBuffer i)
{
    m_ingressNs = i.ReadU64();
}

void
CsigIngressTimeTag::Print(std::ostream& os) const
{
    os << "CsigIngressTime=" << m_ingressNs << "ns";
}

// ---------------- UetSwitchMetaTag ----------------

NS_OBJECT_ENSURE_REGISTERED(UetSwitchMetaTag);

TypeId
UetSwitchMetaTag::GetTypeId()
{
    static TypeId tid = TypeId("ns3::UetSwitchMetaTag")
                            .SetParent<Tag>()
                            .SetGroupName("Dcb")
                            .AddConstructor<UetSwitchMetaTag>();
    return tid;
}

TypeId
UetSwitchMetaTag::GetInstanceTypeId() const
{
    return GetTypeId();
}

uint32_t
UetSwitchMetaTag::GetSerializedSize() const
{
    return 16;
}

void
UetSwitchMetaTag::Serialize(TagBuffer i) const
{
    i.WriteU8(suppressEcn);
    i.WriteU32(firstEgress);
    i.WriteU16(previousPort);
    i.WriteU8(cause);
    i.WriteU32(m_csigMaxDelayNs);
    i.WriteU8(m_csigValid);
    i.WriteU8(m_csigQuantized);
    i.WriteU8(m_trimmed);
    i.WriteU8(m_lastHopTrim);
}

void
UetSwitchMetaTag::Deserialize(TagBuffer i)
{
    suppressEcn = i.ReadU8() != 0;
    firstEgress = i.ReadU32();
    previousPort = i.ReadU16();
    cause = i.ReadU8();
    m_csigMaxDelayNs = i.ReadU32();
    m_csigValid = i.ReadU8();
    m_csigQuantized = i.ReadU8();
    m_trimmed = i.ReadU8();
    m_lastHopTrim = i.ReadU8();
}

void
UetSwitchMetaTag::Print(std::ostream& os) const
{
    os << "UetSwitchMeta(csigNs=" << m_csigMaxDelayNs
       << " valid=" << static_cast<uint32_t>(m_csigValid)
       << " quant=" << static_cast<uint32_t>(m_csigQuantized)
       << " trimmed=" << static_cast<uint32_t>(m_trimmed)
       << " lastHopTrim=" << static_cast<uint32_t>(m_lastHopTrim) << ")";
}

// ---------------- UetEcnDiagTag ----------------

NS_OBJECT_ENSURE_REGISTERED(UetEcnDiagTag);

TypeId
UetEcnDiagTag::GetTypeId()
{
    static TypeId tid = TypeId("ns3::UetEcnDiagTag")
                            .SetParent<Tag>()
                            .SetGroupName("Dcb")
                            .AddConstructor<UetEcnDiagTag>();
    return tid;
}

TypeId
UetEcnDiagTag::GetInstanceTypeId() const
{
    return GetTypeId();
}

uint32_t
UetEcnDiagTag::GetSerializedSize() const
{
    return 4;
}

void
UetEcnDiagTag::Serialize(TagBuffer i) const
{
    i.WriteU8(m_markedBySwitchEcn);
    i.WriteU8(m_markedByLastHopSwitchEcn);
    i.WriteU8(m_markedByLocalDhtbEcn);
    i.WriteU8(m_markedThisHop);
}

void
UetEcnDiagTag::Deserialize(TagBuffer i)
{
    m_markedBySwitchEcn = i.ReadU8();
    m_markedByLastHopSwitchEcn = i.ReadU8();
    m_markedByLocalDhtbEcn = i.ReadU8();
    m_markedThisHop = i.ReadU8();
}

void
UetEcnDiagTag::Print(std::ostream& os) const
{
    os << "UetEcnDiag(sw=" << static_cast<uint32_t>(m_markedBySwitchEcn)
       << " lastHopSw=" << static_cast<uint32_t>(m_markedByLastHopSwitchEcn)
       << " dhtb=" << static_cast<uint32_t>(m_markedByLocalDhtbEcn) << ")";
}

} // namespace ns3
