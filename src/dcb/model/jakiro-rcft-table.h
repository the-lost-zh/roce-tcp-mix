/*
 * ByteDance Jakiro (SIGCOMM '25) - M3 RC Flow Table (RCFT) & RNIC QPC Cache Model
 * Exact 16B RcftKey and 64B Cache-Line aligned RcftEntry follow DESIGN.md Section 3.2.
 */

#ifndef JAKIRO_RCFT_TABLE_H
#define JAKIRO_RCFT_TABLE_H

#include <cstdint>
#include <vector>

namespace ns3
{

struct RcftKey
{
    uint32_t localVip{0};  // VIP_i (4B)
    uint32_t remoteVip{0}; // dVIP / peer VIP (4B)
    uint32_t dQpn{0};      // Destination QPN from the packet
    uint16_t vnicId{0};
    uint8_t dir{0};        // 0 = TX, 1 = RX
    uint8_t rsvd{0};
};
static_assert(sizeof(RcftKey) == 16);

struct alignas(64) RcftEntry
{
    static constexpr uint32_t NIL = 0xFFFFFFFFu;
    RcftKey key{};           // 16B
    uint64_t lastActiveNs{0}; // 8B: hardware flow aging timestamp
    uint64_t pktCount{0};    // 8B
    uint64_t byteCount{0};   // 8B
    uint32_t hashSig{0};     // 4B
    uint32_t lruPrev{NIL};   // 4B: intrusive doubly-linked list prev index
    uint32_t lruNext{NIL};   // 4B: intrusive doubly-linked list next index
    uint8_t occupied{0};     // 1B: 0=FREE, 1=ACTIVE, 2=TOMBSTONE
    uint8_t offloaded{0};    // 1B: whether offloaded to HW fast path
    uint16_t flags{0};       // 2B
    uint32_t pairedQpn{0};     // Reverse-direction destination QPN
    uint32_t aliasNext{NIL};   // Next entry in the reverse lookup bucket        // 8B -> Total 64 Bytes (1 Cache Line)
};
static_assert(sizeof(RcftEntry) == 64);

enum class RcftResult : uint8_t
{
    HIT = 0,
    MISS_INSERTED = 1,
    QUOTA_DROP = 2
};

/**
 * Open-addressing hash table + O(1) array-indexed intrusive LRU/aging doubly-linked list.
 * Pre-allocated contiguous storage: zero new/delete heap allocations on fast/slow path.
 */
class RcftTable
{
  public:
    static constexpr uint8_t SLOT_FREE = 0;
    static constexpr uint8_t SLOT_ACTIVE = 1;
    static constexpr uint8_t SLOT_TOMBSTONE = 2;
    static constexpr uint32_t DEFAULT_CAPACITY = 4096;        // 256 KiB per table
    static constexpr uint64_t DEFAULT_AGING_NS = 10000000ULL; // 10 ms simulation default

    explicit RcftTable(uint32_t capacity = DEFAULT_CAPACITY,
                       uint32_t quota = 1000,
                       uint64_t agingTimeoutNs = DEFAULT_AGING_NS);
    ~RcftTable() = default;

    void Configure(uint32_t capacity, uint32_t quota, uint64_t agingTimeoutNs);
    void SetQuota(uint32_t quota)
    {
        m_quota = quota;
    }

    uint32_t GetQuota() const
    {
        return m_quota;
    }

    void SetAgingTimeoutNs(uint64_t agingTimeoutNs)
    {
        m_agingTimeoutNs = agingTimeoutNs;
    }

    uint32_t GetActiveCount() const
    {
        return m_activeCount;
    }

    uint32_t GetDirectionCount(uint8_t dir) const { return m_directionCount[dir]; }

    uint32_t GetTombstoneCount() const { return m_tombstones; }

    uint32_t GetCapacity() const
    {
        return m_capacity;
    }

    /**
     * Fast-path lookup + slow-path quota check & insertion.
     * Any expired entries cleaned on miss are added to outAgedEvictions.
     */
    RcftResult ProcessPacket(const RcftKey& key,
                             uint32_t wireBytes,
                             uint64_t nowNs,
                             uint64_t& outAgedEvictions, uint32_t pairedQpn = 0, bool growOnFull = false);

    /**
     * Incremental O(k) head scan for expired idle RC flows.
     */
    uint64_t EvictExpired(uint64_t nowNs, uint32_t maxScan = 0xFFFFFFFFu);

  private:
    static uint32_t NextPow2(uint32_t v);
    static uint32_t HashKey(const RcftKey& key);
    static bool KeysEqual(const RcftKey& a, const RcftKey& b);

    static RcftKey AliasKey(const RcftEntry& entry);
    void LinkAlias(uint32_t slot);
    void UnlinkAlias(uint32_t slot);
    void Rebuild(uint32_t capacity);
    void Retire(uint32_t slot);
    void LruAppendTail(uint32_t idx);
    void LruUnlink(uint32_t idx);
    void LruMoveToTail(uint32_t idx);

    std::vector<RcftEntry> m_entries;
    std::vector<RcftEntry> m_scratch;
    std::vector<uint32_t> m_aliasHeads;
    uint32_t m_tombstones{0};
    uint32_t m_capacity{DEFAULT_CAPACITY};
    uint32_t m_mask{DEFAULT_CAPACITY - 1};
    uint32_t m_quota{1000};
    uint32_t m_activeCount{0};
    uint32_t m_directionCount[2]{};
    uint64_t m_agingTimeoutNs{DEFAULT_AGING_NS};

    uint32_t m_lruHead{RcftEntry::NIL}; // Oldest active entry
    uint32_t m_lruTail{RcftEntry::NIL}; // Most recently active entry
};

/**
 * Host-level shared physical RNIC on-chip QPC/Flow Cache contention model
 * (§5 & Appendix C Figure 14c).
 */
class RnicQpcCacheModel
{
  public:
    RnicQpcCacheModel() = default;
    ~RnicQpcCacheModel() = default;

    void Configure(bool enabled, uint32_t cacheThresholdQps, double alphaThrash = 0.55);

    bool IsEnabled() const
    {
        return m_enabled && m_cacheThresholdQps > 0;
    }

    uint32_t GetCacheThresholdQps() const
    {
        return m_cacheThresholdQps;
    }

    /**
     * Compute effective RNIC throughput scale factor in (0.0, 1.0] given total active
     * RC QPs admitted across all vNICs sharing this host's physical RNIC.
     */
    double ComputeThroughputFactor(uint32_t totalHostActiveRcQps) const;

  private:
    bool m_enabled{false};
    uint32_t m_cacheThresholdQps{0};
    double m_alphaThrash{0.55};
};

} // namespace ns3

#endif // JAKIRO_RCFT_TABLE_H
