/*
 * ByteDance Jakiro (SIGCOMM '25) - M1 Packet Parser & ECN Add/Inherit
 */

#ifndef JAKIRO_PARSER_H
#define JAKIRO_PARSER_H

#include "jakiro-pkt-meta.h"

#include "ns3/ipv4-header.h"
#include "ns3/packet.h"
#include "ns3/ptr.h"

#include <cstdint>

namespace ns3
{

class JakiroParser
{
  public:
    static constexpr uint16_t ROCEV2_UDP_DST_PORT = 4791;
    static constexpr uint16_t UET_UDP_DST_PORT = 4793;
    static constexpr uint16_t VXLAN_UDP_DST_PORT = 4789;
    static constexpr uint16_t VXLAN_SRC_PORT_MIN = 49152;
    static constexpr uint16_t VXLAN_SRC_PORT_SPAN = 16384; // 49152..65535
    static constexpr uint16_t ETH_P_IPV4 = 0x0800;

    static constexpr uint8_t IP_PROTO_TCP = 6;
    static constexpr uint8_t IP_PROTO_UDP = 17;
    static constexpr uint8_t BTH_OPCODE_RC_ACK = 0x11;
    static constexpr uint8_t BTH_OPCODE_CNP = 0x80;

    /**
     * Parse outgoing inner IPv4 header + L4 payload at TX pipeline entry.
     */
    static bool ParseTx(const Ipv4Header& innerIp,
                        Ptr<const Packet> l4Payload,
                        JakiroPktMeta& meta);

    /**
     * Parse incoming TC-layer packet (outer Eth already stripped by DcbNetDevice).
     * Exact byte offsets follow DESIGN.md Section 3.1.
     */
    static bool ParseRx(Ptr<const Packet> tcPkt,
                        bool allowVxlan,
                        JakiroPktMeta& meta,
                        uint32_t& innerIpOffset);

    /**
     * Step (4) in Figure 2(b): add ECT ('10' or '01') to metadata & inner IP on TX.
     * Returns true if outer ECT was newly marked/enabled.
     */
    static bool AddOuterEct(Ipv4Header& innerIp, JakiroPktMeta& meta);

    /**
     * Step (4') in Figure 2(b): inherit ECN from outer IP header to inner IP header on RX
     * prior to reaching DHTB. Sets rfc6040Drop = true if outer is CE and inner is Not-ECT.
     * Returns true when decapsulation changes the inner ECN codepoint.
     */
    static bool InheritEcnToInner(uint8_t outerEcn, Ipv4Header& innerIp, bool& rfc6040Drop);

    /**
     * Compute outer UDP entropy source port in [49152..65535] (never 4791).
     */
    static uint16_t ComputeVxlanUdpSrcPort(const JakiroPktMeta& meta);
};

} // namespace ns3

#endif // JAKIRO_PARSER_H
