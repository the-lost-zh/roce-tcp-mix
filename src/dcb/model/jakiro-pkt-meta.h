/*
 * ByteDance Jakiro (SIGCOMM '25) - Stack Packet Metadata & Feature Flags
 */

#ifndef JAKIRO_PKT_META_H
#define JAKIRO_PKT_META_H

#include <cstdint>

namespace ns3
{

enum class JakiroStreamClass : uint8_t
{
    OTHER = 0,
    ROCEV2 = 1,
    TCP = 2
};

struct JakiroPktMeta
{
    bool isVxlan{false};
    bool isRcRoce{false};     // (bthOpcode >> 5) == 0b000
    bool isUet{false};        // UDP dstPort == 4793 (UE 1.1 UET)
    bool outerTrimmed{false}; // UET DATA with core or last-hop Trim DSCP
    uint8_t outerDscp{0};      // Preserve the received class and configured priority
    bool isControlPkt{false}; // CNP (0x80), UET control CP, or TCP SYN/FIN/RST
    JakiroStreamClass streamClass{JakiroStreamClass::OTHER};
    uint8_t outerEcn{0};
    uint8_t innerEcn{0};
    uint8_t innerProtocol{0};
    uint8_t bthOpcode{0};
    uint8_t tcpFlags{0};
    uint16_t vnicId{0};
    uint32_t vni{0};
    uint32_t outerSrcPip{0};
    uint32_t outerDstPip{0};
    uint32_t srcVip{0};
    uint32_t dstVip{0};
    uint16_t srcPort{0};
    uint16_t dstPort{0};
    uint32_t srcQpn{0};
    uint32_t dstQpn{0};
    uint32_t psn{0};
    uint32_t wireBytes{0}; // Full physical frame bytes for metering
};

struct JakiroConfigFlags
{
    bool enabled{false};
    bool enableM1Vxlan{false};
    bool enableM2Dhtb{false};
    bool markUetEcn{true};
    bool enableM3Rcft{false};
    bool enableM4SgNft{false};
};

} // namespace ns3

#endif // JAKIRO_PKT_META_H
