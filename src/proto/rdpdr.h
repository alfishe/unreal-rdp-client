// SPDX-License-Identifier: GPL-3.0-or-later
// Device redirection ([MS-RDPEFS]), client side, over the static virtual
// channel "rdpdr": only its core, with no devices. No I/O: messages in,
// replies out.
//
// Windows servers send sound over "rdpsnd" only to a client that also has
// "rdpdr" (its audio output is set up as a redirected device of the
// session): without it a Windows session had no sound at all, while xrdp
// and unreal-rdp played (2026-12-02). FreeRDP loads rdpdr with rdpsnd for
// the same reason.
//
// The exchange: the server announces itself (version, client id); the
// client confirms the id and sends its name; the server lists its
// capabilities, the client answers with the general one; the server
// confirms the id (and, later, that the user logged on): the client lists
// its devices, none.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "proto/buffer.h"

namespace urdpc {

constexpr const char* kRdpdrChannelName = "rdpdr";

enum : uint16_t {
    kRdpdrCtypCore = 0x4472,
    kRdpdrCtypPrn = 0x5052,
    kPakidCoreServerAnnounce = 0x496E,
    kPakidCoreClientidConfirm = 0x4343,
    kPakidCoreClientName = 0x434E,
    kPakidCoreDevicelistAnnounce = 0x4441,
    kPakidCoreServerCapability = 0x5350,
    kPakidCoreClientCapability = 0x4350,
    kPakidCoreUserLoggedon = 0x554C,
    kPakidCoreDeviceIorequest = 0x4952,
};

class RdpdrClient
{
public:
    explicit RdpdrClient(std::string computer_name) : name_(std::move(computer_name)) {}

    // One whole channel message from the server; replies to send go to
    // *out. false: not a valid message (the channel is then left alone).
    bool receive(ByteView msg, std::vector<Bytes>* out);

    // the server's announce answered and the device list sent
    bool ready() const { return devices_sent_; }

private:
    std::string name_;
    uint32_t client_id_ = 0;
    uint16_t minor_ = 0;
    bool announced_ = false;
    bool devices_sent_ = false;
};

}  // namespace urdpc
