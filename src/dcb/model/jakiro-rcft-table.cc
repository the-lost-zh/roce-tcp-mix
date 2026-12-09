/*
 * ByteDance Jakiro (SIGCOMM '25) - M3 RC Flow Table (RCFT) & RNIC QPC Cache Model
 */

#include "jakiro-rcft-table.h"

#include "ns3/hash.h"
#include "ns3/log.h"

#include <algorithm>
#include <stdexcept>

namespace ns3
{

NS_LOG_COMPONENT_DEFINE("JakiroRcftTable");

uint32_t
RcftTable::NextPow2(uint32_t v)
{
    if (v > (1u << 31))
    {
        throw std::length_error("RCFT capacity exceeds 32-bit slot indexing");
    }
    if (v <= 16)
    {
        return 16;
    }
    v--;
    v |= v >> 1;
    v |= v >> 2;
    v |= v >> 4;
    v |= v >> 8;
    v |= v >> 16;
    return v + 1;
}

uint32_t
RcftTable::HashKey(const RcftKey& key)
{
    uint32_t h = Hash32(reinterpret_cast<const char*>(&key), sizeof(RcftKey));
    return (h == 0) ? 1u : h;
}

bool
RcftTable::KeysEqual(const RcftKey& a, const RcftKey& b)
{
    return a.localVip == b.localVip && a.remoteVip == b.remoteVip && a.dQpn == b.dQpn &&
           a.vnicId == b.vnicId && a.dir == b.dir;
}

RcftTable::RcftTable(uint32_t capacity, uint32_t quota, uint64_t agingTimeoutNs)
{
    Configure(capacity, quota, agingTimeoutNs);
}

void
RcftTable::Configure(uint32_t capacity, uint32_t quota, uint64_t agingTimeoutNs)
{
    // Keep load factor <= 0.25 for any configured quota
    uint32_t minCap = std::max<uint32_t>(capacity, std::min<uint32_t>(16384u, quota) * 4u);
    m_capacity = NextPow2(std::max<uint32_t>(DEFAULT_CAPACITY, minCap));
    m_mask = m_capacity - 1u;
    m_quota = quota;
    m_agingTimeoutNs = agingTimeoutNs;
    m_activeCount = 0;
    m_directionCount[0] = m_directionCount[1] = 0;
    m_lruHead = RcftEntry::NIL;
    m_lruTail = RcftEntry::NIL;
    m_entries.assign(m_capacity, RcftEntry{});
    m_scratch.resize(m_capacity);
    m_aliasHeads.assign(m_capacity, RcftEntry::NIL);
    m_tombstones = 0;
}

void
RcftTable::LruAppendTail(uint32_t idx)
{
    RcftEntry& e = m_entries[idx];
    e.lruPrev = m_lruTail;
    e.lruNext = RcftEntry::NIL;
    if (m_lruTail != RcftEntry::NIL)
    {
        m_entries[m_lruTail].lruNext = idx;
    }
    else
    {
        m_lruHead = idx;
    }
    m_lruTail = idx;
}

void
RcftTable::LruUnlink(uint32_t idx)
{
    RcftEntry& e = m_entries[idx];
    if (e.lruPrev != RcftEntry::NIL)
    {
        m_entries[e.lruPrev].lruNext = e.lruNext;
    }
    else
    {
        m_lruHead = e.lruNext;
    }
    if (e.lruNext != RcftEntry::NIL)
    {
        m_entries[e.lruNext].lruPrev = e.lruPrev;
    }
    else
    {
        m_lruTail = e.lruPrev;
    }
    e.lruPrev = RcftEntry::NIL;
    e.lruNext = RcftEntry::NIL;
}

void
RcftTable::LruMoveToTail(uint32_t idx)
{
    if (m_lruTail == idx)
    {
        return;
    }
    LruUnlink(idx);
    LruAppendTail(idx);
}

RcftKey
RcftTable::AliasKey(const RcftEntry& entry)
{
    RcftKey alias = entry.key;
    alias.dir ^= 1u;
    alias.dQpn = entry.pairedQpn;
    return alias;
}

void
RcftTable::LinkAlias(uint32_t slot)
{
    if (m_entries[slot].pairedQpn == 0)
    {
        m_entries[slot].aliasNext = RcftEntry::NIL;
        return;
    }
    const uint32_t bucket = HashKey(AliasKey(m_entries[slot])) & m_mask;
    m_entries[slot].aliasNext = m_aliasHeads[bucket];
    m_aliasHeads[bucket] = slot;
}

void
RcftTable::UnlinkAlias(uint32_t slot)
{
    if (m_entries[slot].pairedQpn == 0)
    {
        m_entries[slot].aliasNext = RcftEntry::NIL;
        return;
    }
    const uint32_t bucket = HashKey(AliasKey(m_entries[slot])) & m_mask;
    uint32_t* link = &m_aliasHeads[bucket];
    while (*link != slot)
    {
        NS_ASSERT(*link != RcftEntry::NIL);
        link = &m_entries[*link].aliasNext;
    }
    *link = m_entries[slot].aliasNext;
}

void
RcftTable::Rebuild(uint32_t capacity)
{
    // Reinsert in LRU order. Existing counters and observation directions stay valid.
    m_scratch.assign(capacity, RcftEntry{});
    m_aliasHeads.assign(capacity, RcftEntry::NIL);
    m_entries.swap(m_scratch);
    const auto& old = m_scratch;
    m_tombstones = 0;
    uint32_t prevHead = m_lruHead;
    m_capacity = capacity;
    m_mask = capacity - 1;
    m_lruHead = m_lruTail = RcftEntry::NIL;
    for (uint32_t i = prevHead; i != RcftEntry::NIL; i = old[i].lruNext)
    {
        uint32_t slot = old[i].hashSig & m_mask;
        while (m_entries[slot].occupied == SLOT_ACTIVE)
        {
            slot = (slot + 1) & m_mask;
        }
        m_entries[slot] = old[i];
        LinkAlias(slot);
        LruAppendTail(slot);
    }
}

void
RcftTable::Retire(uint32_t slot)
{
    RcftEntry& entry = m_entries[slot];
    UnlinkAlias(slot);
    LruUnlink(slot);
    for (unsigned dir = 0; dir < 2; ++dir)
    {
        if (entry.flags & (1u << dir))
        {
            --m_directionCount[dir];
        }
    }
    entry.occupied = SLOT_TOMBSTONE;
    ++m_tombstones;
    entry.offloaded = 0;
    --m_activeCount;
}

uint64_t
RcftTable::EvictExpired(uint64_t nowNs, uint32_t maxScan)
{
    if (m_agingTimeoutNs == 0 || m_activeCount == 0)
    {
        return 0;
    }

    uint64_t evicted = 0;
    uint32_t scanned = 0;
    while (m_lruHead != RcftEntry::NIL && scanned < maxScan)
    {
        ++scanned;
        uint32_t headIdx = m_lruHead;
        RcftEntry& e = m_entries[headIdx];
        if (nowNs < e.lastActiveNs || (nowNs - e.lastActiveNs) < m_agingTimeoutNs)
        {
            // Intrusive list is ordered by lastActiveNs ascending -> stop O(1)
            break;
        }

        Retire(headIdx);
        ++evicted;
    }
    return evicted;
}

RcftResult
RcftTable::ProcessPacket(const RcftKey& key, uint32_t wireBytes, uint64_t nowNs,
                         uint64_t& outAgedEvictions, uint32_t pairedQpn, bool growOnFull)
{
    NS_ASSERT(key.dir < 2);
    outAgedEvictions = 0;
    if (m_tombstones >= m_capacity / 4)
    {
        Rebuild(m_capacity);
    }
    const uint32_t sig = HashKey(key);
    const uint32_t bucket = sig & m_mask;
    uint32_t insert = RcftEntry::NIL;
    uint32_t match = RcftEntry::NIL;
    // Look up the wire destination QPN in the first-observed direction or its reverse alias.
    for (uint32_t step = 0; step < m_capacity; ++step)
    {
        const uint32_t slot = (bucket + step) & m_mask;
        const auto& entry = m_entries[slot];
        if (entry.occupied != SLOT_ACTIVE && insert == RcftEntry::NIL)
        {
            insert = slot;
        }
        if (entry.occupied == SLOT_FREE)
        {
            break;
        }
        if (entry.occupied == SLOT_ACTIVE && entry.hashSig == sig && KeysEqual(entry.key, key))
        {
            match = slot;
            if (insert == RcftEntry::NIL)
            {
                insert = slot; // reusable if this match has expired
            }
            break;
        }
    }
    if (match == RcftEntry::NIL)
    {
        for (uint32_t i = m_aliasHeads[bucket]; i != RcftEntry::NIL; i = m_entries[i].aliasNext)
        {
            if (KeysEqual(AliasKey(m_entries[i]), key))
            {
                match = i;
                break;
            }
        }
    }
    const uint16_t bit = 1u << key.dir;
    if (match != RcftEntry::NIL)
    {
        auto& entry = m_entries[match];
        if (!m_agingTimeoutNs || nowNs < entry.lastActiveNs || nowNs - entry.lastActiveNs < m_agingTimeoutNs)
        {
            if (!(entry.flags & bit))
            {
                entry.flags |= bit;
                ++m_directionCount[key.dir];
            }
            entry.lastActiveNs = nowNs;
            ++entry.pktCount;
            entry.byteCount += wireBytes;
            LruMoveToTail(match);
            return RcftResult::HIT;
        }
        Retire(match);
        ++outAgedEvictions;
    }
    outAgedEvictions += EvictExpired(nowNs);
    if (m_activeCount >= m_quota)
    {
        NS_LOG_INFO("RCFT quota exceeded on vNIC " << key.vnicId << " dQPN " << key.dQpn);
        return RcftResult::QUOTA_DROP;
    }
    if (insert == RcftEntry::NIL && m_activeCount < m_capacity)
    {
        // The aging scan freed a slot after the first probe.
        insert = bucket;
        while (m_entries[insert].occupied == SLOT_ACTIVE)
        {
            insert = (insert + 1) & m_mask;
        }
    }
    if (insert == RcftEntry::NIL)
    {
        if (!growOnFull)
        {
            return RcftResult::QUOTA_DROP;
        }
        if (m_capacity >= (1u << 31))
        {
            throw std::length_error("QPC observer exceeds slot index range");
        }
        Rebuild(m_capacity * 2);
        uint64_t retryAged = 0;
        auto result = ProcessPacket(key, wireBytes, nowNs, retryAged, pairedQpn, true);
        outAgedEvictions += retryAged;
        return result;
    }
    auto& dst = m_entries[insert];
    if (dst.occupied == SLOT_TOMBSTONE)
    {
        --m_tombstones;
    }
    dst.key = key;
    // The simulator's endpoint binding supplies the partner QPN only on admission.
    dst.pairedQpn = pairedQpn;
    dst.lastActiveNs = nowNs;
    dst.pktCount = 1;
    dst.byteCount = wireBytes;
    dst.hashSig = sig;
    dst.occupied = SLOT_ACTIVE;
    dst.offloaded = 1;
    dst.flags = bit;
    LinkAlias(insert);
    LruAppendTail(insert);
    ++m_activeCount;
    ++m_directionCount[key.dir];
    return RcftResult::MISS_INSERTED;
}

void
RnicQpcCacheModel::Configure(bool enabled, uint32_t cacheThresholdQps, double alphaThrash)
{
    m_enabled = enabled;
    m_cacheThresholdQps = cacheThresholdQps;
    m_alphaThrash = alphaThrash;
}

double
RnicQpcCacheModel::ComputeThroughputFactor(uint32_t totalHostActiveRcQps) const
{
    if (!m_enabled || m_cacheThresholdQps == 0 || totalHostActiveRcQps == 0)
    {
        return 1.0;
    }

    const double ratio =
        static_cast<double>(totalHostActiveRcQps) / static_cast<double>(m_cacheThresholdQps);
    if (ratio <= 0.5)
    {
        return 1.0;
    }
    if (ratio <= 1.0)
    {
        // Mild 0% -> 4.5% cache warm-up transition from QP1 to full quota QP2 (Fig. 14c)
        const double frac = (ratio - 0.5) / 0.5;
        return 1.0 - 0.045 * frac;
    }

    // Cache thrashing above threshold: fits 33%..40% throughput degradation at 4x..5x overload
    const double excess = ratio - 1.0;
    const double penalty = m_alphaThrash * (excess / (1.0 + 1.20 * excess));
    return std::max(0.15, 0.955 * (1.0 - std::min(0.80, penalty)));
}

} // namespace ns3
