/*
 * ByteDance Jakiro (SIGCOMM '25) - Per-VM Jakiro vNIC Instance & Statistics
 */

#include "jakiro-vnic.h"

#include "ns3/simulator.h"

#include <algorithm>

namespace ns3
{

namespace
{
constexpr int64_t SCALE_SHIFT = 10; // * 1024
constexpr int64_t DEFAULT_TX_SHAPER_BURST_BYTES = 65536; // 64 KiB
} // namespace

JakiroVnic::JakiroVnic(const JakiroVnicConfig& cfg, bool trackRc)
    : m_dhtbMeter(cfg.bwCeilingBps, cfg.roceWeight, cfg.tcpWeight, cfg.rootBurstBytes,
                  cfg.minLeafBurstBytes),
      m_cfg(cfg)
{
    SetRcTracking(trackRc);
    m_dhtbMeter.SetMode(cfg.meterMode);
    m_dhtbMeter.SetMarkEcnForTcp(cfg.markEcnForTcp);
    m_cfg.roceWeight = m_dhtbMeter.GetRoceWeight();
    m_cfg.tcpWeight = m_dhtbMeter.GetTcpWeight();
    SetTxShaperBps(cfg.txShaperBps);
}

void
JakiroVnic::UpdateBandwidthAndWeights(uint64_t bwCeilingBps, double roceWeight, double tcpWeight)
{
    m_dhtbMeter.Configure(bwCeilingBps, roceWeight, tcpWeight, m_cfg.rootBurstBytes,
                          m_cfg.minLeafBurstBytes, Simulator::Now().GetNanoSeconds());
    m_cfg.bwCeilingBps = bwCeilingBps;
    m_cfg.roceWeight = m_dhtbMeter.GetRoceWeight();
    m_cfg.tcpWeight = m_dhtbMeter.GetTcpWeight();
}

void
JakiroVnic::SetTxShaperBps(uint64_t txShaperBps)
{
    m_cfg.txShaperBps = txShaperBps;
    m_txShaperBurstScaled = DEFAULT_TX_SHAPER_BURST_BYTES << SCALE_SHIFT;
    m_txShaperTokensScaled = m_txShaperBurstScaled;
}

void
JakiroVnic::SetRcTracking(bool enabled)
{
    if (enabled && !m_rcft)
    {
        m_rcft = std::make_unique<RcftTable>(m_cfg.rcftCapacity, m_cfg.rcQpQuota,
                                             m_cfg.rcftAgingTimeoutNs);
    }
    else if (!enabled)
    {
        m_rcft.reset();
    }
}

void
JakiroVnic::SetRcQpQuota(uint32_t quota)
{
    m_cfg.rcQpQuota = quota;
    if (m_rcft)
    {
        m_rcft->SetQuota(quota);
    }
}

bool
JakiroVnic::CheckTxShaper(uint32_t wireBytes, uint64_t nowNs)
{
    if (m_cfg.txShaperBps == 0)
    {
        return true;
    }
    if (m_txShaperLastNs == 0)
    {
        m_txShaperLastNs = nowNs;
    }
    else if (nowNs > m_txShaperLastNs)
    {
        uint64_t deltaNs = nowNs - m_txShaperLastNs;
        m_txShaperLastNs = nowNs;
        // tokens += (rateBps * deltaNs / 8e9) * 1024 = rateBps * deltaNs * 128 / 1e9
        __int128 addScaled =
            (static_cast<__int128>(m_cfg.txShaperBps) * static_cast<__int128>(deltaNs) * 128) /
            1000000000LL;
        int64_t nextTok = m_txShaperTokensScaled +
                          static_cast<int64_t>(
                              std::min<__int128>(addScaled, m_txShaperBurstScaled * 2));
        m_txShaperTokensScaled = std::min<int64_t>(m_txShaperBurstScaled, nextTok);
    }

    int64_t costScaled = static_cast<int64_t>(wireBytes) << SCALE_SHIFT;
    if (m_txShaperTokensScaled < costScaled)
    {
        m_stats.txShaperDropPkts++;
        return false;
    }
    m_txShaperTokensScaled -= costScaled;
    return true;
}

DhtbDecision
JakiroVnic::MeterRxPacket(const JakiroPktMeta& meta,
                          uint64_t nowNs,
                          TbTagColor* outLeafColor,
                          TbTagColor* outRootColor, bool markUetEcn)
{
    DhtbDecision dec = m_dhtbMeter.MeterPacket(meta, nowNs, outLeafColor, outRootColor);
    if (dec == DhtbDecision::DROP)
    {
        m_stats.qosDropPkts++;
    }
    else if (dec == DhtbDecision::MARK_ECN && (!meta.isUet || markUetEcn))
    {
        m_stats.qosEcnMarkPkts++;
    }
    else
    {
        m_stats.qosPassPkts++;
    }
    return dec;
}

RcftResult
JakiroVnic::CheckRcft(const JakiroPktMeta& meta, uint8_t dir, bool enforceQuota, uint64_t nowNs)
{
    if (!m_rcft)
    {
        return RcftResult::HIT;
    }
    RcftKey key{};
    if (dir == 0)
    {
        key.localVip = meta.srcVip;
        key.remoteVip = meta.dstVip;
    }
    else
    {
        key.localVip = meta.dstVip;
        key.remoteVip = meta.srcVip;
    }
    key.dQpn = meta.dstQpn & 0x00ffffffu;
    key.vnicId = m_cfg.vnicId;
    key.dir = dir;
    m_rcft->SetQuota(enforceQuota ? m_cfg.rcQpQuota : UINT32_MAX);

    uint64_t aged = 0;
    RcftResult res = m_rcft->ProcessPacket(key, meta.wireBytes, nowNs, aged,
                                          meta.srcQpn & 0x00ffffffu, !enforceQuota);
    if (enforceQuota)
    {
        m_stats.rcftAgedEvictions += aged;
        if (res == RcftResult::HIT)
        {
            m_stats.rcftHits++;
        }
        else if (res == RcftResult::MISS_INSERTED)
        {
            m_stats.rcftMisses++;
        }
        else
        {
            m_stats.rcftQuotaDrops++;
        }
    }
    return res;
}

uint64_t
JakiroVnic::EvictExpiredRcft(uint64_t nowNs, bool countStats)
{
    uint64_t ev = m_rcft ? m_rcft->EvictExpired(nowNs) : 0;
    if (countStats)
    {
        m_stats.rcftAgedEvictions += ev;
    }
    return ev;
}

uint32_t
JakiroVnic::GetActiveRcQpCount() const
{
    return GetTotalRcftEntryCount();
}

void
JakiroVnic::RecordTxPacket(const JakiroPktMeta& meta)
{
    if (meta.streamClass == JakiroStreamClass::ROCEV2)
    {
        m_stats.roceTxPkts++;
        m_stats.roceTxBytes += meta.wireBytes;
        m_winRoceTxBytes += meta.wireBytes;
    }
    else if (meta.streamClass == JakiroStreamClass::TCP)
    {
        m_stats.tcpTxPkts++;
        m_stats.tcpTxBytes += meta.wireBytes;
        m_winTcpTxBytes += meta.wireBytes;
    }
    else
    {
        m_stats.otherTxPkts++;
    }
}

void
JakiroVnic::RecordRxPacket(const JakiroPktMeta& meta)
{
    if (meta.streamClass == JakiroStreamClass::ROCEV2)
    {
        m_stats.roceRxPkts++;
        m_stats.roceRxBytes += meta.wireBytes;
        m_winRoceRxBytes += meta.wireBytes;
        if (meta.isUet && meta.outerTrimmed) m_trimWire += meta.wireBytes;
    }
    else if (meta.streamClass == JakiroStreamClass::TCP)
    {
        m_stats.tcpRxPkts++;
        m_stats.tcpRxBytes += meta.wireBytes;
        m_winTcpRxBytes += meta.wireBytes;
    }
    else
    {
        m_stats.otherRxPkts++;
    }
}

void
JakiroVnic::SampleThroughputWindow(uint64_t nowNs, uint64_t windowNs)
{
    if (windowNs == 0)
    {
        return;
    }
    const double scale = 8.0e9 / static_cast<double>(windowNs);
    JakiroThroughputSample s;
    s.timeNs = nowNs;
    s.windowNs = windowNs;
    s.roceTxBps = static_cast<double>(m_winRoceTxBytes) * scale;
    s.roceRxBps = static_cast<double>(m_winRoceRxBytes) * scale;
    s.tcpTxBps = static_cast<double>(m_winTcpTxBytes) * scale;
    s.tcpRxBps = static_cast<double>(m_winTcpRxBytes) * scale;
    s.uetDeliveredBytes = m_delivered;
    s.uetTrimWireBytes = m_trimWire;
    s.uetDupBytes = m_duplicate;
    m_delivered = m_trimWire = m_duplicate = 0;
    m_samples.push_back(s);

    m_winRoceTxBytes = 0;
    m_winRoceRxBytes = 0;
    m_winTcpTxBytes = 0;
    m_winTcpRxBytes = 0;
}

} // namespace ns3
