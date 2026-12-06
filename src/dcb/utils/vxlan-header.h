/*
 * ByteDance Jakiro (SIGCOMM '25) - 8B RFC 7348 VXLAN Header
 */

#ifndef VXLAN_HEADER_H
#define VXLAN_HEADER_H

#include "ns3/buffer.h"
#include "ns3/header.h"

#include <cstdint>
#include <ostream>

namespace ns3
{

class VxlanHeader : public Header
{
  public:
    static constexpr uint16_t UDP_DST_PORT = 4789;
    static constexpr uint8_t FLAG_I_BIT = 0x08;

    VxlanHeader() = default;
    ~VxlanHeader() override = default;

    static TypeId GetTypeId();
    TypeId GetInstanceTypeId() const override;

    uint32_t GetSerializedSize() const override
    {
        return 8;
    }

    void Serialize(Buffer::Iterator start) const override;
    uint32_t Deserialize(Buffer::Iterator start) override;
    void Print(std::ostream& os) const override;

    void SetFlags(uint8_t flags)
    {
        m_flags = flags;
    }

    uint8_t GetFlags() const
    {
        return m_flags;
    }

    void SetVni(uint32_t vni)
    {
        m_vni = vni & 0x00FFFFFFu;
    }

    uint32_t GetVni() const
    {
        return m_vni;
    }

  private:
    uint8_t m_flags{FLAG_I_BIT};
    uint32_t m_vni{0};
};

} // namespace ns3

#endif // VXLAN_HEADER_H
