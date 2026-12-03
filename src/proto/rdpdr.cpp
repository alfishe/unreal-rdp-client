// SPDX-License-Identifier: GPL-3.0-or-later
#include "proto/rdpdr.h"

#include <algorithm>

namespace urdpc {

namespace {

constexpr uint16_t kVersionMajor = 1;
constexpr uint16_t kVersionMinor = 0x000C;  // the newest in [MS-RDPEFS]
constexpr uint16_t kCapGeneralType = 1;
constexpr uint32_t kGeneralCapabilityVersion2 = 2;
constexpr uint32_t kRdpdrDeviceRemovePdus = 0x1;
constexpr uint32_t kRdpdrClientDisplayNamePdu = 0x2;
constexpr uint32_t kRdpdrUserLoggedonPdu = 0x4;

Writer header(uint16_t packet)
{
    Writer w;
    w.u16le(kRdpdrCtypCore);
    w.u16le(packet);
    return w;
}

// 2.2.2.3 / 2.2.2.6: the id the server gave, at the version both speak
Bytes clientid_confirm(uint16_t minor, uint32_t id)
{
    Writer w = header(kPakidCoreClientidConfirm);
    w.u16le(kVersionMajor);
    w.u16le(minor);
    w.u32le(id);
    return w.take();
}

// 2.2.2.4 Client Name Request: UTF-16, terminated
Bytes client_name(const std::string& name)
{
    Writer n;
    n.utf16(name, true);
    Writer w = header(kPakidCoreClientName);
    w.u32le(1);  // UnicodeFlag
    w.u32le(0);  // CodePage
    w.u32le(static_cast<uint32_t>(n.size()));
    const Bytes b = n.take();
    w.bytes(b);
    return w.take();
}

// 2.2.2.8 Client Core Capability Response: the general set only (no
// device types: none are redirected)
Bytes client_capability(uint16_t minor)
{
    Writer w = header(kPakidCoreClientCapability);
    w.u16le(1);  // numCapabilities
    w.u16le(0);  // Padding
    w.u16le(kCapGeneralType);
    w.u16le(44);  // CapabilityLength, with this header
    w.u32le(kGeneralCapabilityVersion2);
    w.u32le(0);  // osType (ignored)
    w.u32le(0);  // osVersion (ignored)
    w.u16le(kVersionMajor);
    w.u16le(minor);
    w.u32le(0x0000FFFF);  // ioCode1: every I/O request
    w.u32le(0);           // ioCode2
    w.u32le(kRdpdrDeviceRemovePdus | kRdpdrClientDisplayNamePdu | kRdpdrUserLoggedonPdu);
    w.u32le(0);  // extraFlags1
    w.u32le(0);  // extraFlags2
    w.u32le(0);  // SpecialTypeDeviceCap
    return w.take();
}

// 2.2.2.9 Client Device List Announce: no devices
Bytes devicelist_announce()
{
    Writer w = header(kPakidCoreDevicelistAnnounce);
    w.u32le(0);
    return w.take();
}

}  // namespace

bool RdpdrClient::receive(ByteView msg, std::vector<Bytes>* out)
{
    Reader r(msg);
    const uint16_t component = r.u16le();
    const uint16_t packet = r.u16le();
    if (!r.ok())
        return false;
    if (component != kRdpdrCtypCore)
        return true;  // printers: none here
    switch (packet) {
    case kPakidCoreServerAnnounce: {
        const uint16_t major = r.u16le();
        const uint16_t minor = r.u16le();
        const uint32_t id = r.u32le();
        if (!r.ok() || major != kVersionMajor)
            return false;
        minor_ = std::min(minor, kVersionMinor);
        client_id_ = id;
        announced_ = true;
        out->push_back(clientid_confirm(minor_, client_id_));
        out->push_back(client_name(name_));
        return true;
    }
    case kPakidCoreServerCapability:
        if (!announced_)
            return false;
        out->push_back(client_capability(minor_));
        return true;
    case kPakidCoreClientidConfirm:  // the server's: the devices now
    case kPakidCoreUserLoggedon:     // and again once the user logged on
        if (!announced_)
            return false;
        out->push_back(devicelist_announce());
        devices_sent_ = true;
        return true;
    default:
        return true;  // device I/O and the rest: no devices, nothing asked
    }
}

}  // namespace urdpc
