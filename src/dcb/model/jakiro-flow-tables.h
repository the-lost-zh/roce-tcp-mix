/*
 * ByteDance Jakiro (SIGCOMM '25) - VLT (M1) & SG/NFT/Megaflow Tables (M4)
 * Exact struct definitions match DESIGN.md Section 3.2 verbatim.
 */

#ifndef JAKIRO_FLOW_TABLES_H
#define JAKIRO_FLOW_TABLES_H

#include "jakiro-dhtb-meter.h"
#include "jakiro-pkt-meta.h"

#include <cstdint>
#include <memory>
#include <unordered_map>
#include <vector>

namespace ns3
{

struct SgRule
{
    uint32_t ruleId{0};
    uint32_t priority{0};
    uint16_t vnicId{0xFFFF}; // 0xFFFF = wildcard
    uint8_t dir{2};          // 0=TX, 1=RX, 2=BOTH
    uint8_t proto{0};        // 0=ANY, 6=TCP, 17=UDP, 254=ROCEV2
    uint32_t srcVip{0}, srcMask{0};
    uint32_t dstVip{0}, dstMask{0};
    uint16_t dstPortMin{0}, dstPortMax{65535};
    bool allow{true};
};

struct NftKey
{
    uint32_t srcVip{0};
    uint32_t dstVip{0};
    uint16_t vnicId{0};
    uint8_t proto{0};
    uint8_t dir{0};

    bool operator==(const NftKey& o) const
    {
        return srcVip == o.srcVip && dstVip == o.dstVip && vnicId == o.vnicId &&
               proto == o.proto && dir == o.dir;
    }
};

struct VltRecord
{
    uint32_t dstVip{0};
    uint32_t hostPip{0}; // Target physical host VTEP IP
    uint32_t vni{0};     // 24-bit VNI
    uint8_t dstMac[6]{};
    uint16_t valid{1};
};

struct FlatMegaflowKey
{
    uint32_t vni{0};
    uint32_t srcVip{0};
    uint32_t dstVip{0};
    uint32_t portOrDqpn{0}; // TCP (sport<<16|dport) or RoCEv2 dQPN
    uint16_t vnicId{0};
    uint8_t proto{0};
    uint8_t dir{0};

    bool operator==(const FlatMegaflowKey& o) const
    {
        return vni == o.vni && srcVip == o.srcVip && dstVip == o.dstVip &&
               portOrDqpn == o.portOrDqpn && vnicId == o.vnicId && proto == o.proto &&
               dir == o.dir;
    }
};

struct NftKeyHasher
{
    std::size_t operator()(const NftKey& k) const noexcept
    {
        uint64_t h = (static_cast<uint64_t>(k.srcVip) << 32) ^ k.dstVip;
        uint64_t m = (static_cast<uint64_t>(k.vnicId) << 16) |
                     (static_cast<uint64_t>(k.proto) << 8) | k.dir;
        h ^= (m * 0x9E3779B97F4A7C15ULL);
        h ^= (h >> 33);
        h *= 0xFF51AFD7ED558CCDULL;
        h ^= (h >> 33);
        return static_cast<std::size_t>(h);
    }
};

struct FlatMegaflowKeyHasher
{
    std::size_t operator()(const FlatMegaflowKey& k) const noexcept
    {
        uint64_t h1 = (static_cast<uint64_t>(k.srcVip) << 32) ^ k.dstVip;
        uint64_t h2 = (static_cast<uint64_t>(k.vni) << 32) ^ k.portOrDqpn;
        uint64_t h3 = (static_cast<uint64_t>(k.vnicId) << 16) |
                      (static_cast<uint64_t>(k.proto) << 8) | k.dir;
        uint64_t h = h1 ^ (h2 * 0x9E3779B97F4A7C15ULL) ^ (h3 * 0xBF58476D1CE4E5B9ULL);
        h ^= (h >> 30);
        h *= 0xBF58476D1CE4E5B9ULL;
        h ^= (h >> 27);
        return static_cast<std::size_t>(h);
    }
};

enum class JakiroOffloadMode : uint8_t
{
    SEQUENTIAL_PROACTIVE = 0, // Jakiro 3-table sequential pipeline + Proactive Update
    FLAT_FULL_UPCALL = 1      // Traditional single-megaflow table + Full Up-call
};

struct M4EvalCounters
{
    bool allow{true};
    bool fastPathHit{false};
    bool fastPathMiss{false};
    bool upcalled{false};
    bool upcallDropped{false};
};

/**
 * VM Location Table (③ VLT in Figure 2b).
 * Per-node lock-free RCU snapshot table mapping dstVip -> VltRecord.
 */
class VltTable
{
  public:
    using SnapshotMap = std::unordered_map<uint32_t, VltRecord>;

    VltTable();
    ~VltTable() = default;

    void UpsertRecord(const VltRecord& rec);
    void ReplaceSnapshot(std::shared_ptr<const SnapshotMap> newSnap);
    const VltRecord* Lookup(uint32_t dstVip) const;
    uint32_t Size() const;

  private:
    std::shared_ptr<const SnapshotMap> m_snapshot;
};

/**
 * Unified VPC Security Group Rule List (DESIGN.md Section 2.2 M4).
 * Higher priority value wins; default fallback action is ALLOW.
 */
class SgRuleList
{
  public:
    static constexpr uint8_t PROTO_ANY = 0;
    static constexpr uint8_t PROTO_TCP = 6;
    static constexpr uint8_t PROTO_UDP = 17;
    static constexpr uint8_t PROTO_ROCEV2 = 254;

    static uint8_t ExtractProto(const JakiroPktMeta& meta);
    static uint32_t ExtractPortOrDqpn(const JakiroPktMeta& meta);

    void UpsertRule(const SgRule& rule);
    bool RemoveRule(uint32_t ruleId);
    void Clear();

    bool Evaluate(uint16_t vnicId,
                  uint8_t dir,
                  uint8_t proto,
                  uint32_t srcVip,
                  uint32_t dstVip,
                  uint32_t dstPortOrQpn,
                  bool* outMatchedPortRangeRule = nullptr) const;

    bool HasPortRangeRuleForTuple(uint16_t vnicId,
                                  uint8_t dir,
                                  uint8_t proto,
                                  uint32_t srcVip,
                                  uint32_t dstVip) const;

    uint32_t Size() const
    {
        return static_cast<uint32_t>(m_rules.size());
    }

  private:
    std::vector<SgRule> m_rules;
};

/**
 * Normal Flow Table (① NFT in Figure 2b, DESIGN.md Section 2.2 M4).
 * Caches host-pair SG/VRT decisions keyed by NftKey{srcVip, dstVip, vnicId, proto, dir}
 * and supports O(|NFT|) control-plane ProactiveUpdate without invalidating unaffected flows.
 */
class NftTable
{
  public:
    struct Entry
    {
        bool allow{true};
        bool needsPortCheck{false};
        uint64_t pktCount{0};
        uint64_t byteCount{0};
    };

    M4EvalCounters ProcessPacket(const JakiroPktMeta& meta,
                                 uint8_t dir,
                                 const SgRuleList& sgRules);

    void ProactiveRefresh(const SgRuleList& sgRules);
    void Clear();

    uint32_t Size() const
    {
        return static_cast<uint32_t>(m_entries.size());
    }

  private:
    std::unordered_map<NftKey, Entry, NftKeyHasher> m_entries;
};

/**
 * Traditional Single-Megaflow Hardware Table Baseline (DESIGN.md Section 2.2 M4 & Section 5.2).
 * Merges VNI + VIPs + L4 Port/dQPN + SG into a single wide table; any SG rule update
 * invalidates all offloaded entries and triggers Full Up-call through the slow-path policer.
 */
class FlatMegaflowTable
{
  public:
    static constexpr uint64_t DEFAULT_SLOWPATH_BPS = 15000000000ULL; // 15 Gbps
    static constexpr uint64_t DEFAULT_PER_FLOW_DELAY_NS = 60000ULL;  // 60 us / flow
    static constexpr uint64_t DEFAULT_SLOWPATH_BURST_BYTES = 32768ULL;

    struct Entry
    {
        bool allow{true};
        bool valid{false};
        uint64_t readyAtNs{0};
        uint64_t pktCount{0};
        uint64_t byteCount{0};
    };

    FlatMegaflowTable();

    void ConfigureSlowPath(uint64_t slowPathBps, uint64_t perFlowDelayNs);
    void TriggerFullUpcall(uint64_t nowNs);
    void Clear();

    M4EvalCounters ProcessPacket(const JakiroPktMeta& meta,
                                 uint8_t dir,
                                 const SgRuleList& sgRules,
                                 uint64_t nowNs);

    uint32_t Size() const
    {
        return static_cast<uint32_t>(m_entries.size());
    }

    uint32_t ValidOffloadedSize(uint64_t nowNs) const;

  private:
    std::unordered_map<FlatMegaflowKey, Entry, FlatMegaflowKeyHasher> m_entries;
    TwoColorTokenBucket m_slowPathPolicer{};
    uint64_t m_slowPathBps{DEFAULT_SLOWPATH_BPS};
    uint64_t m_perFlowDelayNs{DEFAULT_PER_FLOW_DELAY_NS};
    uint64_t m_relearnQueueTailNs{0};
    uint64_t m_invalidationCount{0};
};

} // namespace ns3

#endif // JAKIRO_FLOW_TABLES_H
