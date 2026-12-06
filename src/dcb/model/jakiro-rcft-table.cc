/*
 * ByteDance Jakiro (SIGCOMM '25) - M3 RC Flow Table (RCFT) & RNIC QPC Cache Model
 */

#include "jakiro-rcft-table.h"

#include "ns3/hash.h"
#include "ns3/log.h"

#include <algorithm>

namespace ns3
{

NS_LOG_COMPONENT_DEFINE("JakiroRcftTable");

uint32_t
RcftTable::NextPow2(uint32_t v)
{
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
    uint32_t minCap = std::max<uint32_t>(capacity, std::min<uint32_t>(65536u, quota * 4u));
    m_capacity = NextPow2(std::max<uint32_t>(DEFAULT_CAPACITY, minCap));
    m_mask = m_capacity - 1u;
    m_quota = quota;
    m_agingTimeoutNs = agingTimeoutNs;
    m_activeCount = 0;
    m_lruHead = RcftEntry::NIL;
    m_lruTail = RcftEntry::NIL;
    m_entries.assign(m_capacity, RcftEntry{});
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

        LruUnlink(headIdx);
        e.occupied = SLOT_TOMBSTONE;
        e.offloaded = 0;
        if (m_activeCount > 0)
        {
            --m_activeCount;
        }
        ++evicted;
    }
    return evicted;
}

RcftResult
RcftTable::ProcessPacket(const RcftKey& key,
                         uint32_t wireBytes,
                         uint64_t nowNs,
                         uint64_t& outAgedEvictions)
{
    outAgedEvictions = 0;
    const uint32_t sig = HashKey(key);
    uint32_t slot = sig & m_mask;
    uint32_t firstAvail = RcftEntry::NIL;

    // 1. Hardware fast-path probe
    for (uint32_t step = 0; step < m_capacity; ++step)
    {
        RcftEntry& e = m_entries[slot];
        if (e.occupied == SLOT_FREE)
        {
            if (firstAvail == RcftEntry::NIL)
            {
                firstAvail = slot;
            }
            break;
        }
        if (e.occupied == SLOT_TOMBSTONE)
        {
            if (firstAvail == RcftEntry::NIL)
            {
                firstAvail = slot;
            }
        }
        else if (e.hashSig == sig && KeysEqual(e.key, key))
        {
            // Fast-path HIT (check if entry had already aged out before this packet)
            if (m_agingTimeoutNs > 0 && nowNs > e.lastActiveNs &&
                (nowNs - e.lastActiveNs) >= m_agingTimeoutNs)
            {
                // Entry expired prior to arrival: evict and re-evaluate through SW quota path
                LruUnlink(slot);
                e.occupied = SLOT_TOMBSTONE;
                e.offloaded = 0;
                if (m_activeCount > 0)
                {
                    --m_activeCount;
                }
                ++outAgedEvictions;
                if (firstAvail == RcftEntry::NIL)
                {
                    firstAvail = slot;
                }
                break;
            }

            e.lastActiveNs = nowNs;
            e.pktCount++;
            e.byteCount += wireBytes;
            LruMoveToTail(slot);
            return RcftResult::HIT;
        }
        slot = (slot + 1u) & m_mask;
    }

    // 2. Software slow-path on first-packet MISS: lazy-evict expired flows first
    outAgedEvictions += EvictExpired(nowNs);

    // 3. Enforce per-Jakiro RC QP quota
    if (m_activeCount >= m_quota)
    {
        NS_LOG_INFO("Jakiro RCFT quota exceeded on vnic=" << key.vnicId << " dir="
                                                          << static_cast<uint32_t>(key.dir)
                                                          << " active=" << m_activeCount
                                                          << " quota=" << m_quota << " dQpn="
                                                          << key.dQpn);
        return RcftResult::QUOTA_DROP;
    }

    // If table had tombstones freed during EvictExpired and firstAvail was not set, re-probe once
    if (firstAvail == RcftEntry::NIL)
    {
        uint32_t s = sig & m_mask;
        for (uint32_t step = 0; step < m_capacity; ++step)
        {
            if (m_entries[s].occupied != SLOT_ACTIVE)
            {
                firstAvail = s;
                break;
            }
            s = (s + 1u) & m_mask;
        }
    }
    if (firstAvail == RcftEntry::NIL)
    {
        return RcftResult::QUOTA_DROP;
    }

    RcftEntry& dst = m_entries[firstAvail];
    dst.key = key;
    dst.lastActiveNs = nowNs;
    dst.pktCount = 1;
    dst.byteCount = wireBytes;
    dst.hashSig = sig;
    dst.occupied = SLOT_ACTIVE;
    dst.offloaded = 1;
    dst.flags = 0;
    LruAppendTail(firstAvail);
    ++m_activeCount;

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
