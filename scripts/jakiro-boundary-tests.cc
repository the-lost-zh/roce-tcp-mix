// Boundary regressions linked to the same ns-3 libraries as rdma-simulator.
#include "ns3/boolean.h"
#include "ns3/fifo-queue-disc-ecn.h"
#include "ns3/global-value.h"
#include "ns3/jakiro-flow-tables.h"
#include "ns3/jakiro-parser.h"
#include "ns3/jakiro-vnic.h"
#include "ns3/simulator.h"

#include <algorithm>
#include <cstdint>
#include <iostream>
#include <stdexcept>
#include <string>

using namespace ns3;

namespace
{
void
Check(bool condition, const char* message)
{
    if (!condition)
    {
        throw std::runtime_error(message);
    }
}

void
EcnMatrix()
{
    // Rows are inner codepoints, columns are outer. -1 denotes discard.
    const int expected[4][4] = {{0, 0, 0, -1}, {1, 1, 1, 3}, {2, 1, 2, 3}, {3, 3, 3, 3}};
    for (int inner = 0; inner < 4; ++inner)
    {
        for (int outer = 0; outer < 4; ++outer)
        {
            Ipv4Header ip;
            ip.SetEcn(static_cast<Ipv4Header::EcnType>(inner));
            bool drop = false;
            const bool changed = JakiroParser::InheritEcnToInner(outer, ip, drop);
            const int result = expected[inner][outer];
            Check(drop == (result < 0), "RFC 6040 discard decision");
            Check(ip.GetEcn() == (drop ? inner : result), "RFC 6040 output codepoint");
            Check(changed == (!drop && result != inner), "RFC 6040 changed flag");
        }
    }
}

void
VxlanEntropy()
{
    JakiroPktMeta packet{};
    packet.dstVip = 3;
    packet.srcPort = 54321;
    packet.dstPort = 4567;
    unsigned different = 0;
    for (packet.srcVip = 1; packet.srcVip <= 128; ++packet.srcVip)
    {
        packet.innerProtocol = 6;
        const auto tcp = JakiroParser::ComputeVxlanUdpSrcPort(packet);
        Check(tcp == JakiroParser::ComputeVxlanUdpSrcPort(packet), "unstable UDP entropy");
        packet.innerProtocol = 17;
        const auto udp = JakiroParser::ComputeVxlanUdpSrcPort(packet);
        Check(tcp >= 49152 && udp >= 49152, "entropy port outside dynamic range");
        different += tcp != udp;
    }
    Check(different > 120, "protocol omitted from flow hash");
}

void
SgProtocol()
{
    SgRuleList rules;
    SgRule denyUdp{};
    denyUdp.proto = 17;
    denyUdp.allow = false;
    rules.UpsertRule(denyUdp);
    for (int protocol : {1, 17})
    {
        Ipv4Header ip;
        ip.SetProtocol(protocol);
        JakiroPktMeta meta;
        Check(JakiroParser::ParseTx(ip, Create<Packet>(8), meta), "L4 parse");
        auto key = SgRuleList::ExtractProto(meta);
        Check(key == protocol, "original IP protocol lost");
        Check(rules.Evaluate(1, 0, key, 1, 2, 0) == (protocol == 1), "UDP-only SG policy");
    }
}

void
HotQos()
{
    DhtbMeter meter(8000000000ULL, 1, 0, 4096, 4096);
    JakiroPktMeta p{};
    p.streamClass = JakiroStreamClass::ROCEV2;
    p.wireBytes = 4096;
    meter.MeterPacket(p, 0);
    meter.Configure(8000000000ULL, 0, 1, 4096, 4096, 0);
    Check(meter.GetRootBucket().tokensScaled == 0, "empty bucket gained credit on update");
    meter.Configure(16000000000ULL, 1, 0, 4096, 4096, 100);
    Check(meter.GetRootBucket().tokensScaled == 100 * 1024, "old-rate settlement");
    p.wireBytes = 300;
    meter.MeterPacket(p, 200);
    Check(meter.GetRootBucket().tokensScaled == 0, "new-rate settlement");
    p.wireBytes = 500;
    meter.MeterPacket(p, 200);
    const auto debt = meter.GetRootBucket().tokensScaled;
    meter.Configure(8000000000ULL, 1, 0, 4096, 4096, 200);
    Check(debt < 0 && debt == meter.GetRootBucket().tokensScaled, "debt after update");

    DhtbMeter callbackMeter(8000000000ULL, 1, 0, 4096, 4096);
    p.wireBytes = 4096;
    callbackMeter.MeterPacket(p, 0);
    Simulator::Schedule(NanoSeconds(100), [&callbackMeter]() {
        callbackMeter.Configure(16000000000ULL, 1, 0, 4096, 4096);
        Check(callbackMeter.GetRootBucket().tokensScaled == 100 * 1024, "implicit event time");
    });
    Simulator::Run();
    Simulator::Destroy();
}

void
RootFloor()
{
    DhtbMeter meter(8000000000ULL, 0.5, 0.5, 4096, 4096);
    JakiroPktMeta p{};
    p.streamClass = JakiroStreamClass::ROCEV2;
    p.wireBytes = 4000;
    meter.MeterPacket(p, 0);
    p.wireBytes = 500;
    Check(meter.MeterPacket(p, 0) == DhtbDecision::MARK_ECN, "expected RoCE CE");
    Check(meter.GetRootBucket().tokensScaled == -404 * 1024, "marked packet must record root debt");
    Check(meter.GetRoceLeafBucket().tokensScaled == 96 * 1024, "yellow leaf charged");
    p.streamClass = JakiroStreamClass::TCP;
    Check(meter.MeterPacket(p, 100) == DhtbDecision::PASS, "green leaf protection");
    Check(meter.GetRootBucket().tokensScaled == -804 * 1024, "green packet must record root debt");
    p.wireBytes = 4096;
    Check(meter.MeterPacket(p, 200) == DhtbDecision::DROP, "expected greedy TCP drop");
    Check(meter.GetRootBucket().tokensScaled == -704 * 1024, "dropped packet charged");
    meter.SetMarkEcnForTcp(true);
    p.innerEcn = 1;
    Check(meter.MeterPacket(p, 200) == DhtbDecision::MARK_ECN, "expected TCP CE");
    Check(meter.GetRootBucket().tokensScaled == -4096 * 1024, "root debt must clamp at -burst");
    Check(meter.MeterPacket(p, 200) == DhtbDecision::MARK_ECN, "expected clamped TCP CE");
    Check(meter.GetRootBucket().tokensScaled == -4096 * 1024, "root debt exceeded -burst");
    meter.SetMode(JakiroMeterMode::STB);
    meter.Configure(8000000000ULL, 0.5, 0.5, 4096, 4096, 200);
    Check(meter.GetRootBucket().tokensScaled == -4096 * 1024, "STB debt after update");
    meter.SetMode(JakiroMeterMode::DHTB);
    Check(meter.GetRootBucket().tokensScaled == -4096 * 1024, "DHTB debt preserved");
    Check(meter.MeterPacket(p, 8392) == DhtbDecision::PASS, "full root after debt repayment");
    Check(meter.GetRootBucket().tokensScaled == 0, "expected empty root after full pass");
}

void
TokenBounds()
{
    constexpr uint64_t limit = uint64_t{1} << 53;
    bool rejected = false;
    try
    {
        DhtbMeter invalid(100, 1, 0, limit, 4096);
    }
    catch (const std::invalid_argument&)
    {
        rejected = true;
    }
    Check(rejected, "unrepresentable burst accepted");
    DhtbMeter large(UINT64_MAX, 1, 0, limit - 1, 4096);
    JakiroPktMeta p{};
    p.streamClass = JakiroStreamClass::ROCEV2;
    p.wireBytes = 4096;
    large.MeterPacket(p, 0);
    large.MeterPacket(p, UINT64_MAX);
    Check(large.GetRootBucket().tokensScaled == int64_t((limit - 1 - 4096) * 1024), "wide refill");
    DhtbMeter slow(1000000, 1, 0, 4096, 4096);
    slow.MeterPacket(p, 0);
    p.wireBytes = 0;
    for (unsigned ns = 1; ns <= 1000; ++ns)
    {
        slow.MeterPacket(p, ns);
    }
    Check(slow.GetRootBucket().tokensScaled == 128, "lost fractional credit");
}

void
SharedQuota()
{
    JakiroVnicConfig cfg;
    cfg.rcQpQuota = 1;
    JakiroVnic vnic(cfg);
    JakiroPktMeta p{};
    p.srcVip = 1;
    p.dstVip = 2;
    p.srcQpn = 7;
    p.dstQpn = 9;
    p.wireBytes = 64;
    Check(vnic.CheckRcft(p, 0, true, 1) == RcftResult::MISS_INSERTED, "initial insert");
    const auto sourceQpn = p.srcQpn;
    p.srcQpn = 0;
    Check(vnic.CheckRcft(p, 0, true, 1) == RcftResult::HIT, "TX lookup required source QPN");
    p.srcQpn = sourceQpn;
    std::swap(p.srcVip, p.dstVip);
    std::swap(p.srcQpn, p.dstQpn);
    p.srcQpn = 0; // reverse fast path uses only the wire destination
    Check(vnic.CheckRcft(p, 1, true, 2) == RcftResult::HIT, "reverse ACK charged twice");
    p.srcVip = 3;
    Check(vnic.CheckRcft(p, 1, true, 3) == RcftResult::QUOTA_DROP, "other peer exceeded quota");
    p.srcVip = 2;
    ++p.dstQpn;
    Check(vnic.CheckRcft(p, 1, true, 4) == RcftResult::QUOTA_DROP, "distinct QP pair aliased");
    Check(vnic.GetActiveRcQpCount() == 1 && vnic.GetDirRcftActiveCount(1) == 1, "QP ledger");
    Check(vnic.EvictExpiredRcft(1000000000) == 1, "shared QP did not age exactly once");
    Check(!vnic.GetDirRcftActiveCount(0) && !vnic.GetDirRcftActiveCount(1), "direction leak");

    JakiroVnic disabledVnic(cfg, false);
    Check(disabledVnic.CheckRcft(p, 0, false, 1) == RcftResult::HIT, "disabled RCFT null check");
}

void
QpcOnly()
{
    JakiroVnicConfig cfg;
    cfg.rcQpQuota = 1;
    JakiroVnic vnic(cfg);
    JakiroPktMeta p{};
    for (unsigned qp = 1; qp <= 8193; ++qp)
    {
        p.srcQpn = p.dstQpn = qp;
        Check(vnic.CheckRcft(p, 0, false, qp) == RcftResult::MISS_INSERTED, "observer dropped QP");
    }
    p.srcQpn = p.dstQpn = 1;
    Check(vnic.CheckRcft(p, 0, false, 9000) == RcftResult::HIT, "observer lost existing QP");
    Check(vnic.GetActiveRcQpCount() == 8193 && vnic.Stats().rcftQuotaDrops == 0, "observer size");
    Check(vnic.EvictExpiredRcft(1000000000ULL, false) == 8193 &&
              vnic.Stats().rcftAgedEvictions == 0,
          "QPC-only observer polluted M3 rcftAgedEvictions");
}

void
TombstoneChurn()
{
    RcftTable table(4096, 4096, 100);
    uint64_t aged = 0;
    RcftKey key{};
    for (unsigned i = 0; i < 4096; ++i)
    {
        key.dQpn = i;
        Check(table.ProcessPacket(key, 100, 1, aged) == RcftResult::MISS_INSERTED, "warmup");
    }
    key.dQpn = 0;
    Check(table.ProcessPacket(key, 100, 95, aged) == RcftResult::HIT, "LRU refresh");
    Check(table.EvictExpired(101) == 4095, "evicted a live QP");
    key.dQpn = 7;
    Check(table.ProcessPacket(key, 100, 102, aged) == RcftResult::MISS_INSERTED, "reuse slot");
    Check(table.EvictExpired(195) == 1 && table.GetActiveCount() == 1, "LRU after reuse");
    for (unsigned i = 0; i < 20000; ++i)
    {
        key.dQpn = i + 10000;
        table.ProcessPacket(key, 100, 500 + i * 200, aged);
    }
    Check(table.GetTombstoneCount() <= table.GetCapacity() / 4, "unbounded tombstones");
    Check(table.GetActiveCount() == 1, "active count drift after churn");
    RcftKey reverseZero = key;
    reverseZero.dir = 1;
    reverseZero.dQpn = 0;
    table.SetQuota(1);
    Check(table.ProcessPacket(reverseZero, 100, 500 + 19999 * 200, aged) == RcftResult::QUOTA_DROP,
          "unpaired entry falsely aliased reverse dQpn=0");
}

void
FlatOccupancy()
{
    FlatMegaflowTable table;
    SgRuleList rules;
    JakiroPktMeta p{};
    p.wireBytes = 100;
    table.ProcessPacket(p, 0, rules, 100);
    Check(table.ValidOffloadedSize(100) == 1, "warm offload missing");
    table.TriggerFullUpcall(100);
    Check(table.Size() == 1 && table.ValidOffloadedSize(100) == 0, "pending item counted active");
}

void
QueueLifetime()
{
    GlobalValue enabled("detailedQlengthStats", "test sample mode", BooleanValue(true), MakeBooleanChecker());
    for (int i = 0; i < 1000; ++i)
    {
        auto queue = CreateObject<FifoQueueDiscEcn>();
        std::weak_ptr<FifoQueueDiscEcn::Stats> stats = queue->GetStatsWithoutCollect();
        Check(queue->GetReferenceCount() == 1, "FIFO reference cycle");
        queue = nullptr;
        Check(stats.expired(), "FIFO stats survived queue destruction");
    }
    Simulator::Destroy();
}
} // namespace

int
main()
{
    const std::pair<const char*, void (*)()> cases[] = {
        {"ECN matrix", EcnMatrix}, {"VXLAN entropy", VxlanEntropy}, {"SG protocol", SgProtocol},
        {"hot QoS", HotQos}, {"root floor", RootFloor},
        {"token bounds", TokenBounds}, {"shared QP quota", SharedQuota},
        {"QPC-only growth", QpcOnly}, {"tombstone churn", TombstoneChurn},
        {"flat occupancy", FlatOccupancy}, {"queue lifetime", QueueLifetime}};
    for (const auto& test : cases)
    {
        test.second();
        std::cout << "PASS " << test.first << std::endl;
    }
}
