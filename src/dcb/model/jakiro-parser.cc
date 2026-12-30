/*
 * ByteDance Jakiro (SIGCOMM '25) - M1 Packet Parser & ECN Add/Inherit
 */

#include "jakiro-parser.h"

#include "ns3/hash.h"
#include "ns3/uet-header.h"
#include "ns3/vxlan-header.h"

#include <algorithm>

namespace ns3
{

namespace
{

inline uint16_t
ReadBe16(const uint8_t* p)
{
    return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8) | static_cast<uint16_t>(p[1]));
}

inline uint32_t
ReadBe32(const uint8_t* p)
{
    return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) | static_cast<uint32_t>(p[3]);
}

bool
ParseInnerL4Bytes(const uint8_t* l4Buf,
                  uint32_t availL4Len,
                  uint32_t fullL4PktLen,
                  uint8_t innerProto,
                  JakiroPktMeta& meta)
{
    meta.innerProtocol = innerProto;
    if (innerProto == JakiroParser::IP_PROTO_TCP)
    {
        if (availL4Len < 20 || fullL4PktLen < 20)
        {
            return false;
        }
        uint8_t tcpDataOff = (l4Buf[12] >> 4) & 0x0Fu;
        uint32_t tcpHdrLen = static_cast<uint32_t>(tcpDataOff) * 4u;
        if (tcpDataOff < 5 || fullL4PktLen < tcpHdrLen)
        {
            return false;
        }
        meta.streamClass = JakiroStreamClass::TCP;
        meta.srcPort = ReadBe16(l4Buf + 0);
        meta.dstPort = ReadBe16(l4Buf + 2);
        meta.tcpFlags = l4Buf[13];
        // FIN (0x01) | SYN (0x02) | RST (0x04)
        meta.isControlPkt = ((meta.tcpFlags & 0x07u) != 0);
        return true;
    }

    if (innerProto == JakiroParser::IP_PROTO_UDP)
    {
        if (availL4Len < 8 || fullL4PktLen < 8)
        {
            return false;
        }
        meta.srcPort = ReadBe16(l4Buf + 0);
        meta.dstPort = ReadBe16(l4Buf + 2);
        if (meta.dstPort == JakiroParser::ROCEV2_UDP_DST_PORT)
        {
            // UDP (8B) + IB BTH (12B) = 20B minimum
            if (availL4Len < 20 || fullL4PktLen < 20)
            {
                return false;
            }
            const uint8_t* bth = l4Buf + 8;
            meta.streamClass = JakiroStreamClass::ROCEV2;
            meta.bthOpcode = bth[0];
            uint32_t qpnField = ReadBe32(bth + 4);
            // Matches RoCEv2Header::Serialize: (srcQP << 16) | destQP
            meta.srcQpn = (qpnField >> 16) & 0xFFFFu;
            meta.dstQpn = qpnField & 0xFFFFu;
            meta.psn = ReadBe32(bth + 8) & 0x00FFFFFFu;
            meta.isRcRoce = ((meta.bthOpcode >> 5) == 0b000u);
            meta.isControlPkt = (meta.bthOpcode == JakiroParser::BTH_OPCODE_CNP);
        }
        else if (meta.dstPort == JakiroParser::UET_UDP_DST_PORT)
        {
            // UDP (8B) + UetHeader (44B)
            meta.isUet = true;
            meta.isRcRoce = false;
            if (availL4Len >= 24 && fullL4PktLen >= 8u + UetHeader::SERIALIZED_SIZE)
            {
                const uint8_t* uet = l4Buf + 8;
                const uint8_t pktType = uet[0];
                meta.srcQpn = ReadBe32(uet + 4);  // cccId
                meta.dstQpn = ReadBe32(uet + 8);  // pdcId
                meta.psn = ReadBe32(uet + 12);
                if (pktType == static_cast<uint8_t>(UetHeader::DATA))
                {
                    // Stage 1 Naive Jakiro: UET data packets share RDMA class in untouched DHTB
                    meta.streamClass = JakiroStreamClass::ROCEV2;
                    meta.isControlPkt = false;
                }
                else
                {
                    // UET ACK / NACK / Credit CP bypass data metering
                    meta.streamClass = JakiroStreamClass::OTHER;
                    meta.isControlPkt = true;
                }
            }
            else
            {
                meta.streamClass = JakiroStreamClass::OTHER;
            }
        }
        else
        {
            meta.streamClass = JakiroStreamClass::OTHER;
        }
        return true;
    }

    meta.streamClass = JakiroStreamClass::OTHER;
    return true;
}

} // namespace

bool
JakiroParser::ParseTx(const Ipv4Header& innerIp,
                      Ptr<const Packet> l4Payload,
                      JakiroPktMeta& meta)
{
    meta = JakiroPktMeta{};
    if (!l4Payload)
    {
        return false;
    }

    uint32_t l4Len = l4Payload->GetSize();
    meta.srcVip = innerIp.GetSource().Get();
    meta.dstVip = innerIp.GetDestination().Get();
    meta.innerEcn = static_cast<uint8_t>(innerIp.GetEcn()) & 0x03u;
    meta.outerEcn = meta.innerEcn;
    meta.wireBytes = 14u + innerIp.GetSerializedSize() + l4Len;

    uint8_t l4Buf[24]{};
    uint32_t copyLen = std::min<uint32_t>(l4Len, sizeof(l4Buf));
    if (copyLen > 0)
    {
        l4Payload->CopyData(l4Buf, copyLen);
    }

    return ParseInnerL4Bytes(l4Buf, copyLen, l4Len, innerIp.GetProtocol(), meta);
}

bool
JakiroParser::ParseRx(Ptr<const Packet> tcPkt,
                      bool allowVxlan,
                      JakiroPktMeta& meta,
                      uint32_t& innerIpOffset)
{
    meta = JakiroPktMeta{};
    innerIpOffset = 0;
    if (!tcPkt)
    {
        return false;
    }

    const uint32_t pktLen = tcPkt->GetSize();
    if (pktLen < 20)
    {
        return false;
    }

    uint8_t buf[128]{};
    const uint32_t copyLen = std::min<uint32_t>(pktLen, sizeof(buf));
    tcPkt->CopyData(buf, copyLen);

    // Outer IPv4 at TC [0..19]
    const uint8_t outerVer = (buf[0] >> 4) & 0x0Fu;
    const uint32_t outerIhl = static_cast<uint32_t>(buf[0] & 0x0Fu) * 4u;
    if (outerVer != 4 || outerIhl < 20 || pktLen < outerIhl || copyLen < outerIhl)
    {
        return false;
    }

    const uint8_t outerProto = buf[9];
    if (allowVxlan && outerProto == IP_PROTO_UDP && pktLen >= outerIhl + 8 &&
        copyLen >= outerIhl + 8)
    {
        const uint16_t outerDstPort = ReadBe16(buf + outerIhl + 2);
        const uint16_t outerUdpLen = ReadBe16(buf + outerIhl + 4);
        if (outerDstPort == VXLAN_UDP_DST_PORT)
        {
            // DESIGN.md Section 3.1 boundary check:
            // Outer UDP(8B) + VXLAN(8B) + InnerEth(14B) + InnerIPv4(>=20B) => Len >= 50
            const uint32_t vxlanOff = outerIhl + 8u;     // TC offset 28
            const uint32_t innerEthOff = vxlanOff + 8u;  // TC offset 36
            const uint32_t innerIpOff = innerEthOff + 14u; // TC offset 50
            if (outerUdpLen < 50 || pktLen < innerIpOff + 20u || copyLen < innerIpOff + 20u)
            {
                return false;
            }
            const uint8_t vxlanFlags = buf[vxlanOff];
            if ((vxlanFlags & VxlanHeader::FLAG_I_BIT) == 0)
            {
                return false;
            }
            const uint16_t innerEthType = ReadBe16(buf + innerEthOff + 12u);
            if (innerEthType != ETH_P_IPV4)
            {
                return false;
            }

            meta.isVxlan = true;
            meta.outerEcn = buf[1] & 0x03u;
            meta.outerSrcPip = ReadBe32(buf + 12);
            meta.outerDstPip = ReadBe32(buf + 16);
            meta.vni = (static_cast<uint32_t>(buf[vxlanOff + 4]) << 16) |
                       (static_cast<uint32_t>(buf[vxlanOff + 5]) << 8) |
                       static_cast<uint32_t>(buf[vxlanOff + 6]);
            innerIpOffset = innerIpOff;
        }
    }

    // Inner IPv4 (or bare IPv4 when not VXLAN) at innerIpOffset
    if (pktLen < innerIpOffset + 20u || copyLen < innerIpOffset + 20u)
    {
        return false;
    }
    const uint8_t* ipPtr = buf + innerIpOffset;
    const uint8_t innerVer = (ipPtr[0] >> 4) & 0x0Fu;
    const uint32_t innerIhl = static_cast<uint32_t>(ipPtr[0] & 0x0Fu) * 4u;
    if (innerVer != 4 || innerIhl < 20 || pktLen < innerIpOffset + innerIhl ||
        copyLen < innerIpOffset + innerIhl)
    {
        return false;
    }

    meta.innerEcn = ipPtr[1] & 0x03u;
    if (!meta.isVxlan)
    {
        meta.outerEcn = meta.innerEcn;
    }
    const uint8_t innerProto = ipPtr[9];
    meta.srcVip = ReadBe32(ipPtr + 12);
    meta.dstVip = ReadBe32(ipPtr + 16);
    meta.wireBytes = 14u + pktLen;

    const uint32_t l4Off = innerIpOffset + innerIhl;
    const uint32_t availL4 = (copyLen > l4Off) ? (copyLen - l4Off) : 0u;
    const uint32_t fullL4 = pktLen - l4Off;

    if (!ParseInnerL4Bytes(buf + l4Off, availL4, fullL4, innerProto, meta))
    {
        return false;
    }
    // buf[1] is the wire IP ToS for both VXLAN and bare IPv4. The UET DSCP
    // namespace does not apply to other traffic in the same tunnel.
    meta.outerDscp = static_cast<uint8_t>(buf[1] >> 2);
    meta.outerTrimmed = meta.isUet && meta.streamClass == JakiroStreamClass::ROCEV2 &&
                        UetHeader::IsDscpTrimmed(meta.outerDscp);
    return true;
}

bool
JakiroParser::AddOuterEct(Ipv4Header& innerIp, JakiroPktMeta& meta)
{
    bool newlyMarked = false;
    if (meta.streamClass == JakiroStreamClass::ROCEV2)
    {
        if (innerIp.GetEcn() == Ipv4Header::ECN_NotECT)
        {
            innerIp.SetEcn(Ipv4Header::ECN_ECT1);
            newlyMarked = true;
        }
        meta.innerEcn = static_cast<uint8_t>(innerIp.GetEcn()) & 0x03u;
        meta.outerEcn = meta.innerEcn;
        return newlyMarked || (meta.outerEcn != 0);
    }

    // For TCP (e.g., DCTCP or ECN-capable TCP), copy inner ECN to outer metadata
    meta.innerEcn = static_cast<uint8_t>(innerIp.GetEcn()) & 0x03u;
    meta.outerEcn = meta.innerEcn;
    return (meta.outerEcn != 0);
}

bool
JakiroParser::InheritEcnToInner(uint8_t outerEcn, Ipv4Header& innerIp, bool& rfc6040Drop)
{
    rfc6040Drop = false;
    if ((outerEcn & 0x03u) == static_cast<uint8_t>(Ipv4Header::ECN_CE))
    {
        if (innerIp.GetEcn() == Ipv4Header::ECN_NotECT)
        {
            rfc6040Drop = true;
            return false;
        }
        bool changed = (innerIp.GetEcn() != Ipv4Header::ECN_CE);
        innerIp.SetEcn(Ipv4Header::ECN_CE);
        return changed;
    }
    if ((outerEcn & 3u) == Ipv4Header::ECN_ECT1 && innerIp.GetEcn() == Ipv4Header::ECN_ECT0)
    {
        innerIp.SetEcn(Ipv4Header::ECN_ECT1);
        return true;
    }
    return false;
}

uint16_t
JakiroParser::ComputeVxlanUdpSrcPort(const JakiroPktMeta& meta)
{
    // For UET, hash meta.srcPort (PCM LB entropy port) so multipath spraying works over VXLAN
    const bool roce = (meta.streamClass == JakiroStreamClass::ROCEV2 && !meta.isUet);
    const uint32_t fields[] = {meta.srcVip, meta.dstVip, roce ? meta.srcQpn : meta.srcPort,
                               roce ? meta.dstQpn : meta.dstPort};
    uint8_t key[17];
    unsigned pos = 0;
    for (uint32_t field : fields)
    {
        key[pos++] = static_cast<uint8_t>(field >> 24);
        key[pos++] = static_cast<uint8_t>(field >> 16);
        key[pos++] = static_cast<uint8_t>(field >> 8);
        key[pos++] = static_cast<uint8_t>(field);
    }
    key[pos] = meta.innerProtocol;
    const uint32_t h = Hash32(reinterpret_cast<const char*>(key), sizeof(key));
    return static_cast<uint16_t>(VXLAN_SRC_PORT_MIN + (h % VXLAN_SRC_PORT_SPAN));
}

} // namespace ns3
