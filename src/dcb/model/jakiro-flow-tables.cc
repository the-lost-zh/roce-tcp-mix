/*
 * ByteDance Jakiro (SIGCOMM '25) - VLT (M1) & SG/NFT/Megaflow Tables (M4)
 */

#include "jakiro-flow-tables.h"
#include "jakiro-parser.h"

#include <algorithm>

namespace ns3
{

// ============================================================================
// VltTable (③ VLT)
// ============================================================================

VltTable::VltTable() = default;

void
VltTable::UpsertRecord(const VltRecord& rec)
{
    auto next = m_snapshot ? std::make_shared<SnapshotMap>(*m_snapshot) : std::make_shared<SnapshotMap>();
    (*next)[rec.dstVip] = rec;
    m_snapshot = std::move(next);
}

void
VltTable::ReplaceSnapshot(std::shared_ptr<const SnapshotMap> newSnap)
{
    if (newSnap)
    {
        m_snapshot = std::move(newSnap);
    }
}

const VltRecord*
VltTable::Lookup(uint32_t dstVip) const
{
    if (!m_snapshot)
    {
        return nullptr;
    }
    const SnapshotMap& snap = *m_snapshot;
    auto it = snap.find(dstVip);
    if (it == snap.end() || it->second.valid == 0)
    {
        return nullptr;
    }
    return &(it->second);
}

uint32_t
VltTable::Size() const
{
    return m_snapshot ? static_cast<uint32_t>(m_snapshot->size()) : 0;
}

// ============================================================================
// SgRuleList (Slow-path VPC Security Group Rules)
// ============================================================================

uint8_t
SgRuleList::ExtractProto(const JakiroPktMeta& meta)
{
    if (meta.streamClass == JakiroStreamClass::ROCEV2)
    {
        return PROTO_ROCEV2;
    }
    if (meta.streamClass == JakiroStreamClass::TCP)
    {
        return PROTO_TCP;
    }
    return meta.innerProtocol;
}

uint32_t
SgRuleList::ExtractPortOrDqpn(const JakiroPktMeta& meta)
{
    if (meta.streamClass == JakiroStreamClass::ROCEV2)
    {
        return meta.dstQpn & 0x00FFFFFFu;
    }
    return (static_cast<uint32_t>(meta.srcPort) << 16) | static_cast<uint32_t>(meta.dstPort);
}

void
SgRuleList::UpsertRule(const SgRule& rule)
{
    for (auto& existing : m_rules)
    {
        if (existing.ruleId == rule.ruleId)
        {
            existing = rule;
            std::sort(m_rules.begin(), m_rules.end(), [](const SgRule& a, const SgRule& b) {
                if (a.priority != b.priority)
                {
                    return a.priority > b.priority;
                }
                return a.ruleId < b.ruleId;
            });
            return;
        }
    }

    m_rules.push_back(rule);
    std::sort(m_rules.begin(), m_rules.end(), [](const SgRule& a, const SgRule& b) {
        if (a.priority != b.priority)
        {
            return a.priority > b.priority;
        }
        return a.ruleId < b.ruleId;
    });
}

bool
SgRuleList::RemoveRule(uint32_t ruleId)
{
    auto it = std::remove_if(m_rules.begin(), m_rules.end(), [ruleId](const SgRule& r) {
        return r.ruleId == ruleId;
    });
    if (it == m_rules.end())
    {
        return false;
    }
    m_rules.erase(it, m_rules.end());
    return true;
}

void
SgRuleList::Clear()
{
    m_rules.clear();
}

bool
SgRuleList::HasPortRangeRuleForTuple(uint16_t vnicId,
                                     uint8_t dir,
                                     uint8_t proto,
                                     uint32_t srcVip,
                                     uint32_t dstVip) const
{
    for (const auto& r : m_rules)
    {
        if (r.vnicId != 0xFFFFu && r.vnicId != vnicId)
        {
            continue;
        }
        if (r.dir != 2 && r.dir != dir)
        {
            continue;
        }
        if (r.proto != PROTO_ANY && r.proto != proto)
        {
            continue;
        }
        if ((srcVip & r.srcMask) != (r.srcVip & r.srcMask))
        {
            continue;
        }
        if ((dstVip & r.dstMask) != (r.dstVip & r.dstMask))
        {
            continue;
        }
        if (r.dstPortMin != 0 || r.dstPortMax != 65535)
        {
            return true;
        }
    }
    return false;
}

bool
SgRuleList::Evaluate(uint16_t vnicId,
                     uint8_t dir,
                     uint8_t proto,
                     uint32_t srcVip,
                     uint32_t dstVip,
                     uint32_t dstPortOrQpn,
                     bool* outMatchedPortRangeRule) const
{
    if (outMatchedPortRangeRule)
    {
        *outMatchedPortRangeRule = false;
    }

    for (const auto& r : m_rules)
    {
        if (r.vnicId != 0xFFFFu && r.vnicId != vnicId)
        {
            continue;
        }
        if (r.dir != 2 && r.dir != dir)
        {
            continue;
        }
        if (r.proto != PROTO_ANY && r.proto != proto)
        {
            continue;
        }
        if ((srcVip & r.srcMask) != (r.srcVip & r.srcMask))
        {
            continue;
        }
        if ((dstVip & r.dstMask) != (r.dstVip & r.dstMask))
        {
            continue;
        }
        if (r.dstPortMin != 0 || r.dstPortMax != 65535)
        {
            if (outMatchedPortRangeRule)
            {
                *outMatchedPortRangeRule = true;
            }
            if (dstPortOrQpn < r.dstPortMin || dstPortOrQpn > r.dstPortMax)
            {
                continue;
            }
        }
        return r.allow;
    }
    return true;
}

// ============================================================================
// NftTable (① NFT - Sequential Pipeline + Proactive Update)
// ============================================================================

M4EvalCounters
NftTable::ProcessPacket(const JakiroPktMeta& meta, uint8_t dir, const SgRuleList& sgRules)
{
    M4EvalCounters res{};
    const uint8_t proto = SgRuleList::ExtractProto(meta);
    const uint32_t checkPort =
        (meta.streamClass == JakiroStreamClass::ROCEV2) ? (meta.dstQpn & 0x00FFFFFFu) : meta.dstPort;

    NftKey key{};
    key.srcVip = meta.srcVip;
    key.dstVip = meta.dstVip;
    key.vnicId = meta.vnicId;
    key.proto = proto;
    key.dir = dir;

    auto it = m_entries.find(key);
    if (it != m_entries.end())
    {
        res.fastPathHit = true;
        it->second.pktCount++;
        it->second.byteCount += meta.wireBytes;
        if (it->second.needsPortCheck)
        {
            res.allow =
                sgRules.Evaluate(meta.vnicId, dir, proto, meta.srcVip, meta.dstVip, checkPort);
        }
        else
        {
            res.allow = it->second.allow;
        }
        return res;
    }

    // First-packet miss: compile SG rule into host-pair NFT entry
    res.fastPathMiss = true;
    Entry e{};
    e.needsPortCheck =
        sgRules.HasPortRangeRuleForTuple(meta.vnicId, dir, proto, meta.srcVip, meta.dstVip);
    e.allow = sgRules.Evaluate(meta.vnicId, dir, proto, meta.srcVip, meta.dstVip, checkPort);
    e.pktCount = 1;
    e.byteCount = meta.wireBytes;
    m_entries.emplace(key, e);

    res.allow = e.allow;
    return res;
}

void
NftTable::ProactiveRefresh(const SgRuleList& sgRules)
{
    for (auto& kv : m_entries)
    {
        const NftKey& k = kv.first;
        Entry& e = kv.second;
        e.needsPortCheck =
            sgRules.HasPortRangeRuleForTuple(k.vnicId, k.dir, k.proto, k.srcVip, k.dstVip);
        e.allow = sgRules.Evaluate(k.vnicId, k.dir, k.proto, k.srcVip, k.dstVip, 0);
    }
}

void
NftTable::Clear()
{
    m_entries.clear();
}

// ============================================================================
// FlatMegaflowTable (Traditional Single-Table + Full Up-call Baseline)
// ============================================================================

FlatMegaflowTable::FlatMegaflowTable()
{
    ConfigureSlowPath(DEFAULT_SLOWPATH_BPS, DEFAULT_PER_FLOW_DELAY_NS);
}

void
FlatMegaflowTable::ConfigureSlowPath(uint64_t slowPathBps, uint64_t perFlowDelayNs)
{
    m_slowPathBps = slowPathBps;
    m_perFlowDelayNs = perFlowDelayNs;

    const int64_t burstScaled = static_cast<int64_t>(DEFAULT_SLOWPATH_BURST_BYTES) * 1024LL;
    m_slowPathPolicer.burstScaled = burstScaled;
    m_slowPathPolicer.tokensScaled = burstScaled;
    m_slowPathPolicer.minFloorScaled = 0;
    m_slowPathPolicer.rateBps = slowPathBps;
}

void
FlatMegaflowTable::TriggerFullUpcall(uint64_t nowNs)
{
    ++m_invalidationCount;
    for (auto& kv : m_entries)
    {
        kv.second.valid = false;
        kv.second.readyAtNs = 0;
    }
    if (m_relearnQueueTailNs < nowNs)
    {
        m_relearnQueueTailNs = nowNs;
    }
}

void
FlatMegaflowTable::Clear()
{
    m_entries.clear();
    m_relearnQueueTailNs = 0;
    m_invalidationCount = 0;
}

uint32_t
FlatMegaflowTable::ValidOffloadedSize(uint64_t nowNs) const
{
    uint32_t cnt = 0;
    for (const auto& kv : m_entries)
    {
        if (kv.second.valid && nowNs >= kv.second.readyAtNs)
        {
            ++cnt;
        }
    }
    return cnt;
}

M4EvalCounters
FlatMegaflowTable::ProcessPacket(const JakiroPktMeta& meta,
                                 uint8_t dir,
                                 const SgRuleList& sgRules,
                                 uint64_t nowNs)
{
    M4EvalCounters res{};
    const uint8_t proto = SgRuleList::ExtractProto(meta);
    const uint32_t checkPort =
        (meta.streamClass == JakiroStreamClass::ROCEV2) ? (meta.dstQpn & 0x00FFFFFFu) : meta.dstPort;

    FlatMegaflowKey key{};
    key.vni = meta.vni;
    key.srcVip = meta.srcVip;
    key.dstVip = meta.dstVip;
    key.portOrDqpn = SgRuleList::ExtractPortOrDqpn(meta);
    key.vnicId = meta.vnicId;
    key.proto = proto;
    key.dir = dir;

    auto it = m_entries.find(key);
    if (it != m_entries.end() && it->second.valid && nowNs >= it->second.readyAtNs)
    {
        // Hardware fast-path HIT
        res.fastPathHit = true;
        it->second.pktCount++;
        it->second.byteCount += meta.wireBytes;
        res.allow = it->second.allow;
        return res;
    }

    // Cold-start before any dynamic SG invalidation: install immediately into hardware table
    if (m_invalidationCount == 0 && it == m_entries.end())
    {
        res.fastPathMiss = true;
        Entry e{};
        e.allow = sgRules.Evaluate(meta.vnicId, dir, proto, meta.srcVip, meta.dstVip, checkPort);
        e.valid = true;
        e.readyAtNs = nowNs;
        e.pktCount = 1;
        e.byteCount = meta.wireBytes;
        m_entries.emplace(key, e);
        res.allow = e.allow;
        return res;
    }

    // Dynamic Full Up-call slow-path re-validation & serialized re-offloading
    if (it == m_entries.end() || !it->second.valid)
    {
        res.fastPathMiss = true;
        const bool decision =
            sgRules.Evaluate(meta.vnicId, dir, proto, meta.srcVip, meta.dstVip, checkPort);

        // Each invalidated directional entry consumes slow-path re-validation CPU time
        // (half of bidirectional flow delay per direction -> 60us per bidirectional connection)
        const uint64_t stepNs = std::max<uint64_t>(1ULL, m_perFlowDelayNs / 2ULL);
        m_relearnQueueTailNs = std::max(nowNs, m_relearnQueueTailNs) + stepNs;

        if (it == m_entries.end())
        {
            Entry e{};
            e.allow = decision;
            e.valid = true;
            e.readyAtNs = m_relearnQueueTailNs;
            e.pktCount = 1;
            e.byteCount = meta.wireBytes;
            it = m_entries.emplace(key, e).first;
        }
        else
        {
            it->second.allow = decision;
            it->second.valid = true;
            it->second.readyAtNs = m_relearnQueueTailNs;
            it->second.pktCount++;
            it->second.byteCount += meta.wireBytes;
        }
    }
    else
    {
        it->second.pktCount++;
        it->second.byteCount += meta.wireBytes;
    }

    // Packet is traversing software slow-path while flow re-offload is still pending
    res.upcalled = true;
    if (!it->second.allow)
    {
        res.allow = false;
        return res;
    }

    // Control frames / tiny RoCEv2 ACKs & CNPs bypass bulk payload drop once data is policed
    const bool isAckOrCtrl =
        meta.isControlPkt ||
        (meta.streamClass == JakiroStreamClass::ROCEV2 &&
         meta.bthOpcode == JakiroParser::BTH_OPCODE_RC_ACK);
    if (isAckOrCtrl)
    {
        res.allow = true;
        return res;
    }

    // Refill slow-path token bucket (1/1024-Byte fixed-point precision, matching M2)
    if (m_slowPathPolicer.lastNs == 0)
    {
        m_slowPathPolicer.lastNs = nowNs;
    }
    else if (nowNs > m_slowPathPolicer.lastNs)
    {
        const uint64_t dtNs = nowNs - m_slowPathPolicer.lastNs;
        m_slowPathPolicer.lastNs = nowNs;
        const __int128 deltaScaled =
            (static_cast<__int128>(m_slowPathPolicer.rateBps) * static_cast<__int128>(dtNs) *
             128) /
            1000000000LL;
        const __int128 next =
            static_cast<__int128>(m_slowPathPolicer.tokensScaled) + deltaScaled;
        m_slowPathPolicer.tokensScaled =
            (next > m_slowPathPolicer.burstScaled) ? m_slowPathPolicer.burstScaled
                                                   : static_cast<int64_t>(next);
    }

    const int64_t costScaled = static_cast<int64_t>(meta.wireBytes) * 1024LL;
    if (m_slowPathPolicer.tokensScaled >= costScaled)
    {
        m_slowPathPolicer.tokensScaled -= costScaled;
        m_slowPathPolicer.passCount++;
        res.allow = true;
    }
    else
    {
        m_slowPathPolicer.exceedCount++;
        res.allow = false;
        res.upcallDropped = true;
    }
    return res;
}

} // namespace ns3
