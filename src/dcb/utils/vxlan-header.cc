/*
 * ByteDance Jakiro (SIGCOMM '25) - 8B RFC 7348 VXLAN Header
 */

#include "vxlan-header.h"

#include "ns3/log.h"

namespace ns3
{

NS_LOG_COMPONENT_DEFINE("VxlanHeader");
NS_OBJECT_ENSURE_REGISTERED(VxlanHeader);

TypeId
VxlanHeader::GetTypeId()
{
    static TypeId tid = TypeId("ns3::VxlanHeader")
                            .SetParent<Header>()
                            .SetGroupName("Dcb")
                            .AddConstructor<VxlanHeader>();
    return tid;
}

TypeId
VxlanHeader::GetInstanceTypeId() const
{
    return GetTypeId();
}

void
VxlanHeader::Serialize(Buffer::Iterator start) const
{
    // Wire layout (8B): Flags(1B) + Rsvd(3B) + VNI(24b) + Rsvd(1B)
    Buffer::Iterator i = start;
    i.WriteU8(m_flags);
    i.WriteU8(0);
    i.WriteU8(0);
    i.WriteU8(0);
    i.WriteU8(static_cast<uint8_t>((m_vni >> 16) & 0xFFu));
    i.WriteU8(static_cast<uint8_t>((m_vni >> 8) & 0xFFu));
    i.WriteU8(static_cast<uint8_t>(m_vni & 0xFFu));
    i.WriteU8(0);
}

uint32_t
VxlanHeader::Deserialize(Buffer::Iterator start)
{
    Buffer::Iterator i = start;
    m_flags = i.ReadU8();
    i.ReadU8(); // Rsvd[0]
    i.ReadU8(); // Rsvd[1]
    i.ReadU8(); // Rsvd[2]
    uint32_t b0 = i.ReadU8();
    uint32_t b1 = i.ReadU8();
    uint32_t b2 = i.ReadU8();
    m_vni = (b0 << 16) | (b1 << 8) | b2;
    i.ReadU8(); // Rsvd[3]
    return GetSerializedSize();
}

void
VxlanHeader::Print(std::ostream& os) const
{
    os << "[VXLAN flags=0x" << std::hex << static_cast<uint32_t>(m_flags) << std::dec
       << " vni=" << m_vni << "]";
}

} // namespace ns3
