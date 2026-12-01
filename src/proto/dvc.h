// SPDX-License-Identifier: GPL-3.0-or-later
// Dynamic virtual channels over the "drdynvc" static channel, client side
// ([MS-RDPEDYC]). Version 2: no compression, priorities ignored.
#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <vector>

#include "proto/buffer.h"

namespace urdpc {

class DvcClient
{
public:
    struct Handlers
    {
        // Return true to accept the channel.
        std::function<bool(uint32_t id, const std::string& name)> on_create;
        // A complete message; the view is valid during the call only.
        std::function<void(uint32_t id, ByteView message)> on_data;
        std::function<void(uint32_t id)> on_close;
    };

    explicit DvcClient(Handlers h, size_t max_message = 64 * 1024 * 1024)
        : h_(std::move(h)), max_(max_message)
    {
    }

    // One reassembled drdynvc static channel message from the server.
    // Appends messages to send back on drdynvc to *replies. False on a
    // protocol error.
    bool on_message(ByteView msg, std::vector<Bytes>* replies);

    // Messages carrying `data` on channel id.
    static std::vector<Bytes> data_messages(uint32_t id, ByteView data, size_t max_pdu = 1600);
    static Bytes close_message(uint32_t id);

    uint16_t version() const { return version_; }
    bool channel_open(uint32_t id) const { return open_.count(id) != 0; }

private:
    struct Partial
    {
        size_t total = 0;
        Bytes buf;
    };
    Handlers h_;
    size_t max_;
    uint16_t version_ = 0;
    std::map<uint32_t, std::string> open_;
    std::map<uint32_t, Partial> partial_;
};

}  // namespace urdpc
