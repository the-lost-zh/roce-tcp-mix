// UE 1.1 event-level tests. Test translation unit only: -fno-access-control.
#include "ns3/uet-l4-protocol.h"
#include "ns3/jakiro-traffic-control.h"
#include "ns3/rocev2-socket.h"
#include "ns3/dcb-traffic-control.h"
#include "ns3/udp-header.h"
#include "ns3/ethernet-header.h"
#include "ns3/vxlan-header.h"
#include "ns3/simulator.h"
#include <iostream>
#include <stdexcept>
using namespace ns3;
static void Check(bool condition, const char* label)
{
    if (!condition) throw std::runtime_error(label);
    std::cout << "PASS " << label << std::endl;
}

static void TestPacing()
{
    for (uint64_t speed : {800000000000ULL, 1600000000000ULL})
    {
        for (bool split : {true,false})
        {
            UetRcccReceiverConfig cfg;
            cfg.creditRate = 0.10;
            cfg.linkSpeedBps = speed;
            UetRcccReceiver rx(cfg);
            uint64_t prev = 0;
            rx.SetSendCreditCpCallback([&](Ipv4Address, uint32_t, uint8_t, uint64_t bytes) {
                uint64_t nowPs = Simulator::Now().GetPicoSeconds();
                if (static_cast<unsigned __int128>(nowPs+1)*(speed/10) <
                    static_cast<unsigned __int128>(prev)*8000000000000ULL)
                    throw std::runtime_error("grant before service deadline");
                prev = bytes;
            });
            for (uint32_t i=1; i<=20; ++i)
                if (split || i==20)
                    Simulator::Schedule(NanoSeconds(split ? (i-1)*50 : 0), [&rx,i] {
                        rx.OnRx(Ipv4Address("10.0.0.1"),1,0,4096*i,false);
                    });
            Simulator::Stop(MicroSeconds(1));
            Simulator::Run();
            std::cout << "speed=" << speed << " split=" << split << " grant=" << prev << " ";
            Check(prev && prev <= speed/80000000ULL+16384,"credit pacing");
            rx.CancelTimers();
            Simulator::Destroy();
        }
    }
}

static void TestRateChange()
{
    for (bool idle : {true, false})
    {
        UetRcccReceiverConfig cfg;
        cfg.kBatchMtu = 1;
        UetRcccReceiver rx(cfg);
        std::vector<std::pair<uint32_t, int64_t>> events;
        rx.SetSendCreditCpCallback([&](Ipv4Address ip, uint32_t, uint8_t, uint64_t bytes) {
            if (bytes != 4096) throw std::runtime_error("incorrect multi-source grant");
            events.emplace_back(ip.Get(), Simulator::Now().GetPicoSeconds());
        });
        rx.OnRx(Ipv4Address(1), 1, 0, 4096, false);
        Simulator::Schedule(NanoSeconds(idle ? 25 : 5), [&] {
            rx.OnRx(Ipv4Address(2), 1, 0, 4096, false);
        });
        Simulator::Schedule(NanoSeconds(20), [&] { rx.SetCreditRate(0.1); });
        Simulator::Run();
        // First 19,999 ps at full rate, remaining 20,961 ps at 1/10 rate.
        Check(events.size() == 2 && events[0].first == 1 && events[1].first == 2 &&
              events[1].second == 229610, idle ? "rate drop while idle" : "rate drop with armed timer");
        Simulator::Destroy();
    }
}

static void TestFeedback()
{
    using C = UetNsccController;
    C n(UetNsccConfig{});
    auto initial = n.GetCwndBytes();
    n.OnSend(4096);
    n.OnAck(4096,true,10000,true,100,false,1);
    Check(n.GetCwndBytes()==initial && !n.GetInflightBytes(),"low CE holds window");
    n.OnSend(4096);
    n.OnInferredLoss(4096,2);
    Check(n.GetCwndBytes()==initial-4096,"inferred loss subtracts one nominal packet");
    auto before = n.GetCwndBytes();
    n.OnSend(4096);
    n.OnNack(4096,true,true,3,true);
    Check(n.GetCwndBytes()==before,"last-hop trim with RCCC");
    for (int i=0;i<9;++i) {
        n.OnSend(4096);
        n.OnAck(4096,false,20000,true,10000,false,4+i);
    }
    Check(n.GetCwndBytes()>before,"fair increase after unmarked high-delay ACKs");
    C high(UetNsccConfig{});
    high.OnSend(4096);
    high.OnAck(4096,true,20000,true,15000,false,12001);
    auto reduced=high.GetCwndBytes();
    high.OnSend(4096);
    high.OnAck(4096,true,20000,true,15000,false,12002);
    Check(reduced<initial && high.GetCwndBytes()==reduced,"one MD per RTT");
    C loss(UetNsccConfig{});
    for (int t : {1,20000}) {
        loss.OnSend(4096);
        loss.OnNack(4096,true,false,t,true);
    }
    Check(loss.GetCwndBytes()==4096,"quick adapt gate and MTU floor");
    C miss(UetNsccConfig{});
    miss.OnSend(4096);
    miss.OnAck(4096,true,20000,false,0,false,12000);
    Check(miss.GetCwndBytes()==initial && miss.m_missing==1,"first missing CSIG ignored");
    miss.OnSend(4096);
    miss.OnAck(4096,true,20000,true,0,false,26000);
    Check(miss.GetCwndBytes()<initial,"latched RTT fallback");
}

static void TestCsig(bool vxlan, bool data, bool withSample)
{
    auto sw = CreateObject<DcbTrafficControl>();
    auto p = Create<Packet>();
    UetHeader h;
    h.SetPacketType(data ? UetHeader::DATA : UetHeader::ACK);
    if (withSample) h.SetCsigDelayNs(100,false);
    p->AddHeader(h);
    UdpHeader u;
    u.SetDestinationPort(UetHeader::UET_UDP_PORT);
    p->AddHeader(u);
    Ipv4Header ip;
    EthernetHeader eth(false);
    VxlanHeader vx;
    if (vxlan)
    {
        ip.SetProtocol(17);
        ip.SetPayloadSize(p->GetSize());
        p->AddHeader(ip);
        p->AddHeader(eth);
        p->AddHeader(vx);
        u.SetDestinationPort(VxlanHeader::UDP_DST_PORT);
        p->AddHeader(u);
    }
    if (data) p->AddPacketTag(UetSwitchMetaTag{});
    sw->UpdateInbandCsig(p,9000);
    sw->UpdateInbandCsig(p,3000);
    if (vxlan) {
        p->RemoveHeader(u); p->RemoveHeader(vx); p->RemoveHeader(eth); p->RemoveHeader(ip);
    }
    p->RemoveHeader(u); p->RemoveHeader(h);
    Check(h.GetCsigDelayNs() == (data ? 9000 : (withSample ? 100 : 0)) &&
          h.HasFlag(UetHeader::FLAG_CSIG_VALID) == (withSample || data),
          vxlan ? "VXLAN forward/reflected CSIG" : "UDP forward/reflected CSIG");
}

static void TestLateAck()
{
    auto l4=CreateObject<UetL4Protocol>();
    l4->m_ccMode=UET_CC_NSCC_RCCC;
    auto s=CreateObject<UetSocket>();
    s->SetMss(4096);
    s->m_totalBytes=8192; s->m_totalPkts=2; s->m_psnState.resize(2,0);
    auto c=std::make_shared<UetL4Protocol::SenderCcc>();
    c->nscc.Configure(UetNsccConfig{});
    c->rccc.Configure(UetRcccSenderConfig{});
    c->pdcs.push_back(s);
    c->queuedInPacer=true;
    l4->m_senderCccs[c->key]=c;
    l4->m_cccIdToKey[{Ipv4Header().GetDestination().Get(), Ipv4Header().GetSource().Get(), 1}]=c->key;
    l4->m_pdcMap[1]=s;
    uint32_t psn,len;
    bool retx,fin;
    s->PopNextPacketToSend(psn,len,retx,fin);
    s->RecordPacketTransmitted(psn,len,50000,false,1);
    auto n=len+UetHeader::NOMINAL_OVERHEAD;
    c->nscc.OnSend(n); c->rccc.OnNewData(2*n,1000000); c->rccc.OnSend(n,false,1000000);
    Simulator::Schedule(MicroSeconds(300),[&] {
        l4->CheckCccRto(c->key);
        Check(c->rccc.GetRtxBacklogBytes()==n,"RTO queues retransmission");
        auto stale = Create<Packet>();
        UetHeader nack;
        nack.SetPacketType(UetHeader::NACK);
        nack.SetPdcId(1);
        nack.SetCccId(1);
        nack.SetAckPsn(psn);
        nack.SetTxTimestampNs(1);
        nack.SetNackReason(UetHeader::NACK_TRIM);
        stale->AddHeader(nack);
        l4->HandleUdpReceive(stale, Ipv4Header(), 50000, nullptr);
        Check(s->m_retxQueue.size()==1 && c->rccc.GetRtxBacklogBytes()==n &&
              !c->nscc.GetInflightBytes(), "late NACK after RTO does not requeue");
        for(int i=0;i<2;++i) {
            auto pkt=Create<Packet>();
            UetHeader ack;
            ack.SetPacketType(UetHeader::ACK); ack.SetPdcId(1); ack.SetCccId(1);
            ack.SetAckPsn(psn); ack.SetCreditBytes(n,true);
            pkt->AddHeader(ack);
            l4->HandleUdpReceive(pkt,Ipv4Header(),50000,nullptr);
        }
        Check(!c->rccc.GetRtxBacklogBytes() && !c->nscc.GetInflightBytes() &&
              !c->rccc.GetInflightPkts() && s->GetDeliveredBytes()==4096 &&
              s->m_retxQueue.empty(),"late and duplicate ACK retire only once");
    });
    Simulator::Stop(MicroSeconds(301));
    Simulator::Run();
    c->rccc.CancelTimers();
    Simulator::Destroy();
}

namespace
{
struct RxCapture
{
    uint8_t tos{0};
    uint32_t count{0};
    void Receive(Ptr<NetDevice>, Ptr<const Packet> packet, uint16_t, const Address&,
                 const Address&, NetDevice::PacketType)
    {
        Ipv4Header inner;
        packet->PeekHeader(inner);
        tos = inner.GetTos();
        ++count;
    }
};

void TestVxlanDscp()
{
    auto tc = CreateObject<JakiroTrafficControl>();
    JakiroConfigFlags flags{};
    flags.enabled = flags.enableM1Vxlan = true;
    tc->SetConfigFlags(flags);
    RxCapture capture;
    tc->RegisterProtocolHandler(MakeCallback(&RxCapture::Receive, &capture), 0x0800, nullptr);
    auto deliver = [&](uint8_t dscp, uint8_t outerEcn, bool uet) {
        auto p = Create<Packet>();
        UetHeader data;
        data.SetPacketType(UetHeader::DATA);
        data.SetPayloadBytes(4096);
        p->AddHeader(data);
        UdpHeader udp;
        udp.SetDestinationPort(uet ? UetHeader::UET_UDP_PORT : 1111);
        p->AddHeader(udp);
        Ipv4Header ip;
        ip.SetProtocol(17);
        ip.SetTos((3u << 2) | 2u);
        ip.SetPayloadSize(p->GetSize());
        p->AddHeader(ip);
        EthernetHeader eth(false);
        eth.SetLengthType(0x0800);
        p->AddHeader(eth);
        VxlanHeader vx;
        vx.SetFlags(VxlanHeader::FLAG_I_BIT);
        vx.SetVni(1001);
        p->AddHeader(vx);
        udp.SetDestinationPort(VxlanHeader::UDP_DST_PORT);
        p->AddHeader(udp);
        ip.SetTos((dscp << 2) | outerEcn);
        ip.SetPayloadSize(p->GetSize());
        p->AddHeader(ip);
        // Deliberately no UetSwitchMetaTag. Exercise actual RX decapsulation.
        auto before = capture.count;
        tc->Receive(nullptr, p, 0x0800, Address(), Address(), NetDevice::PACKET_HOST);
        if (capture.count != before + 1) throw std::runtime_error("missing VXLAN delivery");
        return capture.tos;
    };
    Check(deliver(0x37, 2, true) == ((0x37 << 2) | 2), "VXLAN last-hop DSCP without tag");
    Check(deliver(0x3f, 3, true) == ((0x3f << 2) | 3), "VXLAN core DSCP and RFC6040 CE");
    Check(deliver(0x32, 3, true) == ((0x32 << 2) | 3), "VXLAN nondefault trim priority");
    Check(deliver(0x37, 2, false) == ((3 << 2) | 2), "non-UET DSCP unchanged by trim handling");
    Check(deliver(0x23, 2, true) == ((3 << 2) | 2), "untrimmed data keeps inner DSCP");
}

void TestTrimIgnore()
{
    UetNsccController n(UetNsccConfig{});
    const uint32_t nominal = 4096 + UetHeader::NOMINAL_OVERHEAD;
    const auto initial = n.GetCwndBytes();
    n.m_ignoreBytes = 2 * nominal;
    n.m_qaEndNs = 50000;
    for (int i = 0; i < 3; ++i) n.OnSend(nominal);
    n.OnNack(nominal, true, false, 1, false);
    Check(n.m_ignoredBytes == nominal && n.GetCwndBytes() == initial, "core Trim advances QA ignore");
    n.OnNack(nominal, true, false, 2, true);
    Check(n.m_ignoredBytes == 2 * nominal && n.GetCwndBytes() == initial - nominal,
          "all-Trim feedback exits QA ignore without ACKs");
    auto previous = n.GetCwndBytes();
    n.OnNack(nominal, true, true, 3, true);
    Check(n.m_ignoredBytes == 3 * nominal && n.GetCwndBytes() == previous,
          "joint last-hop Trim advances ignore without cutting cwnd");
    const auto ignored = n.m_ignoredBytes;
    n.OnSend(nominal);
    n.OnNack(nominal, false, false, 4, false);
    Check(n.m_ignoredBytes == ignored && !n.GetInflightBytes(), "ordinary NACK is not Trim");
}

void TestExpiredRemainder()
{
    UetRcccReceiverConfig cfg;
    cfg.creditRate = 0.7; // 4096 B / 560 Gb/s leaves a nonzero fractional picosecond.
    UetRcccReceiver rx(cfg);
    rx.OnRx(Ipv4Address(1), 1, 0, 4096, false);
    Simulator::Schedule(NanoSeconds(100), [&] {
        auto now = static_cast<uint64_t>(Simulator::Now().GetPicoSeconds());
        Check(rx.m_serviceRemainder && rx.m_nextGrantPs < now, "fractional grant has expired");
        rx.SetCreditRate(0.001);
        Check(!rx.m_serviceRemainder && rx.m_nextGrantPs == now,
              "expired fractional service does not delay rate change");
    });
    Simulator::Run();
    rx.CancelTimers();
    Simulator::Destroy();
}

void TestAppend()
{
    auto l4 = CreateObject<UetL4Protocol>();
    auto socket = CreateObject<UetSocket>();
    socket->SetInnerUdpProtocol(l4);
    socket->SetMss(4096);
    auto add = [&](uint32_t bytes) { socket->DoSendTo(Create<Packet>(bytes), Ipv4Address(2), nullptr); };
    add(100);
    add(200);
    auto c = l4->m_senderCccs.begin()->second;
    constexpr auto h = UetHeader::NOMINAL_OVERHEAD;
    Check(socket->m_totalPkts == 1 && socket->PeekNextSendBytes() == 300 &&
          c->rccc.GetBacklogBytes() == 300 + h, "unsent tail coalesces with one nominal header");
    add(4000);
    Check(socket->m_totalPkts == 2 && c->rccc.GetBacklogBytes() == 4300 + 2 * h,
          "cross-MSS append charges only new PSNs");
    auto send = [&](uint32_t expectedPsn, uint32_t expectedLen, bool expectedRetx) {
        uint32_t psn = 0, len = 0;
        bool retx = false, fin = false;
        bool ok = socket->PopNextPacketToSend(psn, len, retx, fin);
        if (!ok || psn != expectedPsn || len != expectedLen || retx != expectedRetx)
            throw std::runtime_error("wrong emitted PSN or payload size");
        socket->RecordPacketTransmitted(psn, len, 50000, retx, 1);
        c->rccc.OnSend(len + h, retx, 1000000);
    };
    send(0, 4096, false);
    send(1, 204, false);
    add(123);
    Check(socket->m_totalPkts == 3 && socket->PeekNextSendBytes() == 123 &&
          c->rccc.GetBacklogBytes() == 123 + h, "issued short PSN is immutable on append");
    uint32_t lost = 0;
    if (!socket->HandleNack(1, lost)) throw std::runtime_error("expected NACK");
    c->rccc.OnNack(true, lost + h, 1000000);
    Check(lost == 204 && socket->PeekNextSendBytes() == 204, "partial PSN keeps original retransmit length");
    send(1, 204, true);
    send(2, 123, false);
    for (uint32_t psn : {2u, 0u, 1u})
    {
        uint32_t bytes;
        uint64_t rtt;
        bool retx;
        if (!socket->HandleAck(psn, 100, bytes, rtt, retx)) throw std::runtime_error("expected ACK");
        c->rccc.OnAck(true, 1000000);
    }
    Check(socket->IsCompleted() && socket->GetDeliveredBytes() == 4423 &&
          !c->rccc.GetBacklogBytes() && !c->rccc.GetRtxBacklogBytes() &&
          !c->rccc.GetInflightPkts(), "appended flow exactly drains after reordered ACKs");
    Check(socket->m_shortPsnBytes.empty(), "confirmed short PSN releases its exception");
    add(10);
    add(4086);
    Check(!socket->IsCompleted() && socket->m_totalPkts == 4 &&
          socket->PeekNextSendBytes() == 4096 && c->rccc.GetBacklogBytes() == 4096 + h,
          "write after completion opens a fresh PSN and fills exactly one MSS");
    send(3, 4096, false);
    uint32_t bytes;
    uint64_t rtt;
    bool retx;
    if (!socket->HandleAck(3, 200, bytes, rtt, retx)) throw std::runtime_error("expected final ACK");
    c->rccc.OnAck(true, 1000000);
    Check(socket->IsCompleted() && socket->GetDeliveredBytes() == 8519 && !socket->HasPacketToSend()
          && !c->rccc.GetBacklogBytes() && !c->rccc.GetInflightPkts(),
          "reopened flow finishes with exact aggregate payload");
    l4->Dispose();
    Simulator::Destroy();
}
} // namespace

int main()
{
    Time::SetResolution(Time::PS);
    TestVxlanDscp();
    TestTrimIgnore();
    TestExpiredRemainder();
    TestAppend();
    TestPacing();
    TestRateChange();
    TestFeedback();
    for (bool vx : {true,false})
    {
        TestCsig(vx, true, true);
        TestCsig(vx, false, true);
        TestCsig(vx, false, false);
    }
    const auto last = UetHeader::MakeTrimmedDscp(7,true);
    const auto core = UetHeader::MakeTrimmedDscp(7,false);
    Check(last != core && UetHeader::IsDscpTrimmed(last) && UetHeader::IsDscpTrimmed(core) &&
          UetHeader::IsLastHopDscp(last) && !UetHeader::IsLastHopDscp(core), "last-hop DSCP");
    Check(RoCEv2Socket::IpTos2Priority((46 << 2) | 3) == 46, "non-UET high DSCP unchanged");
    TestLateAck();
    using H=UetHeader;
    for(bool quantized : {true,false})
    {
        const uint64_t modulus=1ULL<<32;
        auto raw=H::EncodeCreditBytes(modulus+4096,quantized);
        auto val=H::DecodeCreditWire(raw,quantized);
        auto ext=H::ExpandCounter(modulus-256,val);
        Check(val==4096 && ext==modulus+4096 &&
              H::ExpandCounter(ext,modulus-256)==ext &&
              H::ExpandCounter(ext,val)==ext,"credit wrap and stale/duplicate rejection");
    }
    auto l4 = CreateObject<UetL4Protocol>();
    const auto shortFirst = l4->GetOrCreateReceiver(Ipv4Address(1), 0, 512);
    Check(shortFirst == l4->GetOrCreateReceiver(Ipv4Address(1), 0, 4096) &&
          shortFirst->m_cfg.mtuBytes == 4096 + H::NOMINAL_OVERHEAD, "short first packet cannot shrink MTU");
    UetL4Protocol::RxPdcState rx;
    for(uint32_t i=65535;i>0;--i)
        if (!rx.Accept(i) || rx.Accept(i)) throw std::runtime_error("duplicate PSN");
    Check(rx.Accept(0) && rx.cumAckPsn==65536 && rx.starts.empty() && rx.ends.empty(),
          "65536 packet receive window closes one hole");
    UetRcccSender sender(UetRcccSenderConfig{});
    sender.OnNewData(100000,1000000);
    sender.OnCreditUpdate(256,1000000);
    Check(!sender.CanSend(1000000,4188),"no credit overdraft");
    sender.OnCreditUpdate(4352,1000000);
    Check(sender.CanSend(1000000,4188),"credit replenishment");
    sender.CancelTimers();
    UetRcccReceiver receiver(UetRcccReceiverConfig{});
    uint64_t lastGrant=0, calls=0;
    receiver.SetSendCreditCpCallback([&](Ipv4Address,uint32_t,uint8_t,uint64_t value){
        lastGrant=value; ++calls;
    });
    receiver.OnRx(Ipv4Address(1),1,0,4096,false);
    Simulator::Run();
    receiver.OnRx(Ipv4Address(1),1,0,4096,true);
    Check(calls==2 && lastGrant==4096 && receiver.GetTotalCreditGrantedBytes()==4096,
          "lost Credit CP recovery does not double grant");
    Simulator::Destroy();
}
