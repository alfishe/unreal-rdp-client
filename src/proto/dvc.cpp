// SPDX-License-Identifier: GPL-3.0-or-later
#include "proto/dvc.h"

#include <algorithm>

namespace urdpc {
namespace {

enum : uint8_t {
    kCmdCreate = 0x01,
    kCmdDataFirst = 0x02,
    kCmdData = 0x03,
    kCmdClose = 0x04,
    kCmdCapability = 0x05,
    kCmdDataFirstCompressed = 0x06,
    kCmdDataCompressed = 0x07,
    kCmdSoftSyncRequest = 0x08,
    kCmdSoftSyncResponse = 0x09,
};

uint32_t read_var(Reader& r, uint8_t size_code)
{
    switch (size_code) {
    case 0:
        return r.u8();
    case 1:
        return r.u16le();
    case 2:
        return r.u32le();
    default:
        r.fail();
        return 0;
    }
}

uint8_t size_code(uint32_t v) { return v <= 0xFF ? 0 : v <= 0xFFFF ? 1 : 2; }

void write_var(Writer& w, uint32_t v, uint8_t code)
{
    if (code == 0)
        w.u8(static_cast<uint8_t>(v));
    else if (code == 1)
        w.u16le(static_cast<uint16_t>(v));
    else
        w.u32le(v);
}

size_t var_size(uint8_t code) { return code == 0 ? 1 : code == 1 ? 2 : 4; }

}  // namespace

bool DvcClient::on_message(ByteView msg, std::vector<Bytes>* replies)
{
    Reader r(msg);
    const uint8_t hdr = r.u8();
    if (!r.ok())
        return false;
    const uint8_t cb_id = hdr & 0x03;
    const uint8_t sp = (hdr >> 2) & 0x03;
    const uint8_t cmd = hdr >> 4;
    switch (cmd) {
    case kCmdCapability: {
        r.u8();  // pad
        const uint16_t v = r.u16le();
        if (!r.ok() || v == 0)
            return false;
        version_ = std::min<uint16_t>(v, 2);
        Writer w;
        w.u8(kCmdCapability << 4);
        w.u8(0);
        w.u16le(version_);
        replies->push_back(w.take());
        return true;
    }
    case kCmdCreate: {
        const uint32_t id = read_var(r, cb_id);
        const ByteView rest = r.rest();
        if (!r.ok())
            return false;
        const auto nul = std::find(rest.begin(), rest.end(), uint8_t{0});
        if (nul == rest.end())
            return false;
        const std::string name(rest.begin(), nul);
        bool accept = version_ != 0 && h_.on_create && h_.on_create(id, name);
        if (accept)
            open_[id] = name;
        Writer w;
        w.u8(static_cast<uint8_t>(kCmdCreate << 4 | cb_id));
        write_var(w, id, cb_id);
        w.u32le(accept ? 0 : 0xC0000001);  // creationStatus: S_OK or a failure HRESULT
        replies->push_back(w.take());
        return true;
    }
    case kCmdDataFirst: {
        const uint32_t id = read_var(r, cb_id);
        const uint32_t total = read_var(r, sp);
        const ByteView data = r.rest();
        if (!r.ok() || total > max_ || data.size() > total)
            return false;
        if (!open_.count(id))
            return true;  // data for a channel we do not have: ignored
        if (data.size() == total) {
            partial_.erase(id);
            if (h_.on_data)
                h_.on_data(id, data);
            return true;
        }
        Partial& p = partial_[id];
        p.total = total;
        p.buf.assign(data.begin(), data.end());
        return true;
    }
    case kCmdData: {
        const uint32_t id = read_var(r, cb_id);
        const ByteView data = r.rest();
        if (!r.ok())
            return false;
        if (!open_.count(id))
            return true;
        auto it = partial_.find(id);
        if (it == partial_.end()) {
            if (h_.on_data)
                h_.on_data(id, data);
            return true;
        }
        Partial& p = it->second;
        if (p.buf.size() + data.size() > p.total) {
            partial_.erase(it);
            return false;
        }
        p.buf.insert(p.buf.end(), data.begin(), data.end());
        if (p.buf.size() == p.total) {
            Bytes done = std::move(p.buf);
            partial_.erase(it);
            if (h_.on_data)
                h_.on_data(id, done);
        }
        return true;
    }
    case kCmdClose: {
        const uint32_t id = read_var(r, cb_id);
        if (!r.ok())
            return false;
        if (open_.erase(id)) {
            partial_.erase(id);
            replies->push_back(close_message(id));
            if (h_.on_close)
                h_.on_close(id);
        }
        return true;
    }
    case kCmdDataFirstCompressed:
    case kCmdDataCompressed:
        return false;  // only with version 3, which we do not offer
    case kCmdSoftSyncRequest:
        return true;   // multitransport only; nothing to switch
    default:
        return false;
    }
}

std::vector<Bytes> DvcClient::data_messages(uint32_t id, ByteView data, size_t max_pdu)
{
    std::vector<Bytes> out;
    const uint8_t idc = size_code(id);
    const size_t head = 1 + var_size(idc);
    if (head + 4 >= max_pdu)
        return out;
    if (head + data.size() <= max_pdu) {
        Writer w;
        w.u8(static_cast<uint8_t>(kCmdData << 4 | idc));
        write_var(w, id, idc);
        w.bytes(data);
        out.push_back(w.take());
        return out;
    }
    const uint8_t lc = size_code(static_cast<uint32_t>(data.size()));
    size_t off = 0;
    {
        const size_t n = max_pdu - head - var_size(lc);
        Writer w;
        w.u8(static_cast<uint8_t>(kCmdDataFirst << 4 | lc << 2 | idc));
        write_var(w, id, idc);
        write_var(w, static_cast<uint32_t>(data.size()), lc);
        w.bytes(data.subspan(0, n));
        out.push_back(w.take());
        off = n;
    }
    while (off < data.size()) {
        const size_t n = std::min(max_pdu - head, data.size() - off);
        Writer w;
        w.u8(static_cast<uint8_t>(kCmdData << 4 | idc));
        write_var(w, id, idc);
        w.bytes(data.subspan(off, n));
        out.push_back(w.take());
        off += n;
    }
    return out;
}

Bytes DvcClient::close_message(uint32_t id)
{
    const uint8_t idc = size_code(id);
    Writer w;
    w.u8(static_cast<uint8_t>(kCmdClose << 4 | idc));
    write_var(w, id, idc);
    return w.take();
}

}  // namespace urdpc
