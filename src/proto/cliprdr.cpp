// SPDX-License-Identifier: GPL-3.0-or-later
#include "proto/cliprdr.h"

#include <algorithm>

namespace urdpc {
namespace {

constexpr uint32_t kOurFileContentsId = 0xC0A4;
constexpr uint32_t kOurDropEffectId = 0xC0A5;
constexpr std::string_view kDropEffectName = "Preferred DropEffect";
constexpr size_t kMaxFormats = 1024;     // in one list
constexpr size_t kMaxPendingRequests = 64;

std::string utf16_name(ByteView v) { return clip_unicode_text_to_utf8(v.data(), v.size()); }

}  // namespace

// --- messages ---

std::optional<CliprdrPdu> parse_cliprdr(ByteView msg)
{
    Reader r(msg);
    CliprdrPdu p;
    p.type = r.u16le();
    p.flags = r.u16le();
    const uint32_t len = r.u32le();
    p.body = r.bytes(len);  // padding after it is allowed (some senders add 4 bytes)
    if (!r.ok())
        return std::nullopt;
    return p;
}

std::optional<uint32_t> parse_cliprdr_caps(ByteView body)
{
    Reader r(body);
    const uint16_t sets = r.u16le();
    r.skip(2);
    std::optional<uint32_t> flags;
    for (uint16_t i = 0; i < sets && r.ok(); i++) {
        const uint16_t type = r.u16le();
        const uint16_t len = r.u16le();
        if (len < 4) {
            r.fail();
            break;
        }
        Reader s = r.sub(len - 4u);
        if (type == 1) {  // CB_CAPSTYPE_GENERAL: version, flags
            s.u32le();
            const uint32_t f = s.u32le();
            if (s.ok())
                flags = f;
        }
    }
    if (!r.ok() || !flags)
        return std::nullopt;
    return flags;
}

std::optional<std::vector<ClipFormat>> parse_format_list(ByteView body, bool long_names, uint16_t flags)
{
    std::vector<ClipFormat> out;
    Reader r(body);
    if (long_names) {
        while (r.remaining() > 0) {
            ClipFormat f;
            f.id = r.u32le();
            // the name: UTF-16 code units up to a NUL
            const size_t start = r.pos();
            size_t units = 0;
            bool terminated = false;
            while (r.remaining() >= 2) {
                const uint16_t u = r.u16le();
                if (u == 0) {
                    terminated = true;
                    break;
                }
                units++;
            }
            if (!r.ok() || !terminated)
                return std::nullopt;
            f.name = utf16_name(body.subspan(start, units * 2));
            out.push_back(std::move(f));
            if (out.size() > kMaxFormats)
                return std::nullopt;
        }
    } else {
        if (body.size() % 36 != 0)
            return std::nullopt;
        while (r.remaining() > 0) {
            ClipFormat f;
            f.id = r.u32le();
            const ByteView name = r.bytes(32);
            if (flags & kCbAsciiNames)
                f.name = clip_ansi_text_to_utf8(name.data(), name.size());
            else
                f.name = utf16_name(name);
            out.push_back(std::move(f));
            if (out.size() > kMaxFormats)
                return std::nullopt;
        }
    }
    if (!r.ok())
        return std::nullopt;
    return out;
}

std::optional<uint32_t> parse_format_data_request(ByteView body)
{
    Reader r(body);
    const uint32_t id = r.u32le();
    if (!r.ok())
        return std::nullopt;
    return id;
}

std::optional<FileContentsRequest> parse_file_contents_request(ByteView body)
{
    Reader r(body);
    FileContentsRequest q;
    q.stream_id = r.u32le();
    q.index = r.u32le();
    q.flags = r.u32le();
    const uint32_t lo = r.u32le(), hi = r.u32le();
    q.position = (static_cast<uint64_t>(hi) << 32) | lo;
    q.requested = r.u32le();
    if (!r.ok())
        return std::nullopt;
    if (r.remaining() >= 4)
        q.clip_data_id = r.u32le();
    // exactly one of size / range
    if ((q.flags & (kFileContentsSize | kFileContentsRange)) == 0 ||
        (q.flags & (kFileContentsSize | kFileContentsRange)) == (kFileContentsSize | kFileContentsRange))
        return std::nullopt;
    return q;
}

std::optional<std::pair<uint32_t, ByteView>> parse_file_contents_response(ByteView body)
{
    Reader r(body);
    const uint32_t id = r.u32le();
    const ByteView data = r.rest();
    if (!r.ok())
        return std::nullopt;
    return std::make_pair(id, data);
}

Bytes cliprdr_pdu(uint16_t type, uint16_t flags, ByteView body)
{
    Writer w(8 + body.size());
    w.u16le(type);
    w.u16le(flags);
    w.u32le(static_cast<uint32_t>(body.size()));
    w.bytes(body);
    return w.take();
}

Bytes cliprdr_caps(uint32_t general_flags)
{
    Writer w;
    w.u16le(1);  // one set
    w.u16le(0);
    w.u16le(1);   // CB_CAPSTYPE_GENERAL
    w.u16le(12);  // its length
    w.u32le(2);   // CB_CAPS_VERSION_2
    w.u32le(general_flags);
    return cliprdr_pdu(kCbClipCaps, 0, w.data());
}

Bytes cliprdr_monitor_ready() { return cliprdr_pdu(kCbMonitorReady, 0, {}); }

Bytes cliprdr_format_list(const std::vector<ClipFormat>& formats, bool long_names)
{
    Writer w;
    for (const auto& f : formats) {
        w.u32le(f.id);
        Bytes name = clip_utf8_to_unicode_text(f.name);  // with its NUL
        if (long_names) {
            w.bytes(name);
        } else {
            name.resize(32, 0);
            name[30] = name[31] = 0;
            w.bytes(name);
        }
    }
    return cliprdr_pdu(kCbFormatList, 0, w.data());
}

Bytes cliprdr_format_list_response(bool ok)
{
    return cliprdr_pdu(kCbFormatListResponse, ok ? kCbResponseOk : kCbResponseFail, {});
}

Bytes cliprdr_format_data_request(uint32_t format_id)
{
    Writer w;
    w.u32le(format_id);
    return cliprdr_pdu(kCbFormatDataRequest, 0, w.data());
}

Bytes cliprdr_format_data_response(const std::optional<Bytes>& data)
{
    if (!data)
        return cliprdr_pdu(kCbFormatDataResponse, kCbResponseFail, {});
    return cliprdr_pdu(kCbFormatDataResponse, kCbResponseOk, *data);
}

Bytes cliprdr_file_contents_request(const FileContentsRequest& q)
{
    Writer w;
    w.u32le(q.stream_id);
    w.u32le(q.index);
    w.u32le(q.flags);
    w.u32le(static_cast<uint32_t>(q.position));
    w.u32le(static_cast<uint32_t>(q.position >> 32));
    w.u32le(q.requested);
    if (q.clip_data_id)
        w.u32le(*q.clip_data_id);
    return cliprdr_pdu(kCbFileContentsRequest, 0, w.data());
}

Bytes cliprdr_file_contents_response(uint32_t stream_id, const std::optional<Bytes>& data)
{
    Writer w;
    w.u32le(stream_id);
    if (data)
        w.bytes(*data);
    return cliprdr_pdu(kCbFileContentsResponse, data ? kCbResponseOk : kCbResponseFail, w.data());
}

// --- formats and kinds ---

std::vector<ClipFormat> clip_formats_for(const std::vector<ClipKind>& kinds)
{
    std::vector<ClipFormat> f;
    for (const ClipKind k : kinds) {
        switch (k) {
        case ClipKind::Text:
            f.push_back({kCfUnicodeText, ""});
            break;
        case ClipKind::Html:
            f.push_back({kOurHtmlId, std::string(kClipHtmlName)});
            break;
        case ClipKind::Rtf:
            f.push_back({kOurRtfId, std::string(kClipRtfName)});
            break;
        case ClipKind::Image:
            f.push_back({kOurPngId, std::string(kClipPngName)});
            f.push_back({kCfDibV5, ""});
            f.push_back({kCfDib, ""});
            break;
        case ClipKind::Files:
            f.push_back({kOurFileGroupId, std::string(kClipFileGroupName)});
            f.push_back({kOurFileContentsId, std::string(kClipFileContentsName)});
            f.push_back({kOurDropEffectId, std::string(kDropEffectName)});
            break;
        }
    }
    return f;
}

std::optional<ClipKind> clip_kind_of_our_format(uint32_t id)
{
    switch (id) {
    case kCfUnicodeText:
        return ClipKind::Text;
    case kOurHtmlId:
        return ClipKind::Html;
    case kOurRtfId:
        return ClipKind::Rtf;
    case kOurPngId:
    case kCfDibV5:
    case kCfDib:
        return ClipKind::Image;
    case kOurFileGroupId:
        return ClipKind::Files;
    default:
        return std::nullopt;
    }
}

std::vector<RemoteOffer> clip_remote_offers(const std::vector<ClipFormat>& formats)
{
    struct Best
    {
        int rank = 0;
        RemoteOffer offer{ClipKind::Text, 0, {}};
    };
    Best best[5];
    const auto consider = [&](ClipKind k, int rank, const ClipFormat& f) {
        Best& b = best[static_cast<int>(k)];
        if (rank > b.rank) {
            b.rank = rank;
            b.offer = {k, f.id, f.name};
        }
    };
    for (const auto& f : formats) {
        if (f.name.empty()) {
            if (f.id == kCfUnicodeText)
                consider(ClipKind::Text, 3, f);
            else if (f.id == kCfText)
                consider(ClipKind::Text, 2, f);
            else if (f.id == kCfOemText)
                consider(ClipKind::Text, 1, f);
            else if (f.id == kCfDibV5)
                consider(ClipKind::Image, 2, f);
            else if (f.id == kCfDib)
                consider(ClipKind::Image, 1, f);
        } else if (f.name == kClipHtmlName) {
            consider(ClipKind::Html, 2, f);
        } else if (f.name == "text/html") {
            consider(ClipKind::Html, 1, f);
        } else if (f.name == kClipRtfName) {
            consider(ClipKind::Rtf, 1, f);
        } else if (f.name == kClipPngName || f.name == "image/png") {
            consider(ClipKind::Image, 3, f);
        } else if (f.name == kClipFileGroupName) {
            consider(ClipKind::Files, 1, f);
        }
    }
    std::vector<RemoteOffer> out;
    for (const Best& b : best)
        if (b.rank)
            out.push_back(b.offer);
    return out;
}

std::optional<ClipData> clip_from_wire(const RemoteOffer& offer, ByteView data)
{
    if (data.size() > kMaxClipBytes)
        return std::nullopt;
    ClipData d;
    d.kind = offer.kind;
    switch (offer.kind) {
    case ClipKind::Text:
        if (offer.format_id == kCfUnicodeText)
            d.text = clip_unicode_text_to_utf8(data.data(), data.size());
        else
            d.text = clip_ansi_text_to_utf8(data.data(), data.size());
        return d;
    case ClipKind::Html: {
        if (offer.format_name == kClipHtmlName) {
            auto h = clip_cf_html_to_html(data.data(), data.size());
            if (!h)
                return std::nullopt;
            d.text = std::move(*h);
        } else {
            d.text = clip_valid_utf8(std::string_view(reinterpret_cast<const char*>(data.data()), data.size()));
        }
        return d;
    }
    case ClipKind::Rtf: {
        ByteView v = data;
        while (!v.empty() && v.back() == 0)
            v = v.first(v.size() - 1);
        static constexpr std::string_view kRtf = "{\\rtf";
        if (v.size() < kRtf.size() || std::string_view(reinterpret_cast<const char*>(v.data()), kRtf.size()) != kRtf)
            return std::nullopt;
        d.bytes.assign(v.begin(), v.end());
        return d;
    }
    case ClipKind::Image: {
        // decoded and encoded again: what leaves here is a PNG made by us
        const auto img = offer.format_name.empty() ? clip_dib_decode(data.data(), data.size())
                                                   : clip_image_file_decode(data.data(), data.size());
        if (!img)
            return std::nullopt;
        d.bytes = clip_png_encode(*img);
        if (d.bytes.empty())
            return std::nullopt;
        return d;
    }
    case ClipKind::Files: {
        auto files = clip_file_group_decode(data.data(), data.size());
        if (!files)
            return std::nullopt;
        d.files = std::move(*files);
        return d;
    }
    }
    return std::nullopt;
}

std::optional<Bytes> clip_to_wire(uint32_t format_id, const ClipData& data)
{
    const auto kind = clip_kind_of_our_format(format_id);
    if (!kind || *kind != data.kind)
        return std::nullopt;
    switch (format_id) {
    case kCfUnicodeText:
        return clip_utf8_to_unicode_text(data.text);
    case kOurHtmlId: {
        const std::string cf = clip_html_to_cf_html(data.text);
        return Bytes(cf.begin(), cf.end());
    }
    case kOurRtfId:
        return data.bytes;
    case kOurPngId:
        return data.bytes;
    case kCfDibV5:
    case kCfDib: {
        const auto img = clip_image_file_decode(data.bytes.data(), data.bytes.size());
        if (!img)
            return std::nullopt;
        Bytes b = format_id == kCfDibV5 ? clip_dibv5_encode(*img) : clip_dib_encode(*img);
        if (b.empty())
            return std::nullopt;
        return b;
    }
    case kOurFileGroupId:
        return clip_file_group_encode(data.files);
    }
    return std::nullopt;
}

// --- the client ---

void CliprdrClient::log(const std::string& m)
{
    if (h_.on_log)
        h_.on_log("clipboard: " + m);
}

void CliprdrClient::send_format_list(std::vector<Bytes>* out)
{
    out->push_back(cliprdr_format_list(clip_formats_for(local_kinds_), long_names_));
    lists_unacked_++;
    last_list_empty_ = local_kinds_.empty();
}

bool CliprdrClient::receive(ByteView msg, std::vector<Bytes>* out)
{
    const auto pdu = parse_cliprdr(msg);
    if (!pdu)
        return false;
    switch (pdu->type) {
    case kCbClipCaps: {
        const auto f = parse_cliprdr_caps(pdu->body);
        if (!f)
            return false;
        server_flags_ = *f;
        return true;
    }
    case kCbMonitorReady: {
        long_names_ = (server_flags_ & kCbUseLongFormatNames) != 0;
        out->push_back(cliprdr_caps(kCbUseLongFormatNames | kCbStreamFileclipEnabled | kCbFileclipNoFilePaths |
                                    kCbHugeFileSupportEnabled));
        ready_ = true;
        send_format_list(out);
        return true;
    }
    case kCbFormatList: {
        const auto formats = parse_format_list(pdu->body, long_names_, pdu->flags);
        if (!formats) {
            out->push_back(cliprdr_format_list_response(false));
            return false;
        }
        out->push_back(cliprdr_format_list_response(true));
        if (lists_unacked_ > 0 && !last_list_empty_) {
            // sent before the server had ours: ours replaces it there, so
            // taking it here would swap the two clipboards
            log("a format list crossed ours, ignored");
            return true;
        }
        remote_formats_ = *formats;
        remote_offers_ = clip_remote_offers(remote_formats_);
        // requests not yet sent were for the old clipboard
        while (outgoing_.size() > (request_on_wire_ ? 1u : 0u)) {
            const uint64_t id = outgoing_.back().id;
            outgoing_.pop_back();
            if (h_.on_data)
                h_.on_data(id, std::nullopt);
        }
        std::vector<ClipKind> kinds;
        for (const auto& o : remote_offers_)
            kinds.push_back(o.kind);
        if (h_.on_remote_formats)
            h_.on_remote_formats(kinds);
        return true;
    }
    case kCbFormatListResponse:
        if (lists_unacked_ > 0)
            lists_unacked_--;
        if (pdu->flags & kCbResponseFail)
            log("the server refused our format list");
        return true;
    case kCbFormatDataRequest: {
        const auto id = parse_format_data_request(pdu->body);
        if (!id)
            return false;
        Incoming in{next_serial_++, *id, false, std::nullopt};
        const auto kind = clip_kind_of_our_format(*id);
        const bool offered = std::find(local_kinds_.begin(), local_kinds_.end(), kind.value_or(ClipKind::Text)) !=
                             local_kinds_.end();
        if (*id == kOurDropEffectId &&
            std::find(local_kinds_.begin(), local_kinds_.end(), ClipKind::Files) != local_kinds_.end()) {
            in.answered = true;
            in.data = Bytes{1, 0, 0, 0};  // DROPEFFECT_COPY
        } else if (!kind || !offered || incoming_.size() >= kMaxPendingRequests) {
            in.answered = true;  // nothing of that: refused in order
        }
        const bool ask = !in.answered;
        incoming_.push_back(std::move(in));
        if (ask && h_.on_data_request)
            h_.on_data_request(incoming_.back().serial, *kind);
        flush_responses(out);
        return true;
    }
    case kCbFormatDataResponse: {
        if (!request_on_wire_ || outgoing_.empty()) {
            log("a data response nobody asked for");
            return true;
        }
        const Outgoing o = outgoing_.front();
        outgoing_.pop_front();
        request_on_wire_ = false;
        std::optional<ClipData> d;
        if (pdu->flags & kCbResponseOk)
            d = clip_from_wire(o.offer, pdu->body);
        if (!d)
            log(std::string("no ") + clip_kind_name(o.offer.kind) + " from the server");
        if (h_.on_data)
            h_.on_data(o.id, std::move(d));
        send_next_request(out);
        return true;
    }
    case kCbFileContentsRequest: {
        const auto q = parse_file_contents_request(pdu->body);
        if (!q) {
            // the stream id is the first field, if it is there
            Reader r(pdu->body);
            const uint32_t sid = r.u32le();
            out->push_back(cliprdr_file_contents_response(sid, std::nullopt));
            return true;
        }
        if (std::find(local_kinds_.begin(), local_kinds_.end(), ClipKind::Files) == local_kinds_.end() ||
            !h_.on_file_contents_request) {
            out->push_back(cliprdr_file_contents_response(q->stream_id, std::nullopt));
            return true;
        }
        h_.on_file_contents_request(*q);
        return true;
    }
    case kCbFileContentsResponse: {
        const auto r = parse_file_contents_response(pdu->body);
        if (!r)
            return false;
        if (file_requests_on_wire_ > 0)
            file_requests_on_wire_--;
        if (h_.on_file_contents) {
            if (pdu->flags & kCbResponseOk)
                h_.on_file_contents(r->first, Bytes(r->second.begin(), r->second.end()));
            else
                h_.on_file_contents(r->first, std::nullopt);
        }
        return true;
    }
    default:
        return true;  // lock/unlock, temporary directory, unknown: nothing to do
    }
}

void CliprdrClient::local_changed(const std::vector<ClipKind>& kinds, std::vector<Bytes>* out)
{
    local_kinds_ = kinds;
    if (ready_)
        send_format_list(out);
}

void CliprdrClient::flush_responses(std::vector<Bytes>* out)
{
    while (!incoming_.empty() && incoming_.front().answered) {
        out->push_back(cliprdr_format_data_response(incoming_.front().data));
        incoming_.pop_front();
    }
}

void CliprdrClient::provide(uint64_t serial, const std::optional<ClipData>& data, std::vector<Bytes>* out)
{
    for (auto& in : incoming_) {
        if (in.serial != serial || in.answered)
            continue;
        in.answered = true;
        if (data) {
            in.data = clip_to_wire(in.format_id, *data);
            if (in.data && in.data->size() > kMaxClipBytes)
                in.data.reset();
        }
        break;
    }
    flush_responses(out);
}

std::optional<uint64_t> CliprdrClient::request_data(ClipKind kind, std::vector<Bytes>* out)
{
    for (const auto& o : remote_offers_) {
        if (o.kind != kind)
            continue;
        const uint64_t id = next_request_++;
        outgoing_.push_back({id, o});
        send_next_request(out);
        return id;
    }
    return std::nullopt;
}

void CliprdrClient::send_next_request(std::vector<Bytes>* out)
{
    if (request_on_wire_ || outgoing_.empty())
        return;
    out->push_back(cliprdr_format_data_request(outgoing_.front().offer.format_id));
    request_on_wire_ = true;
}

void CliprdrClient::request_file_contents(const FileContentsRequest& r, std::vector<Bytes>* out)
{
    out->push_back(cliprdr_file_contents_request(r));
    file_requests_on_wire_++;
}

void CliprdrClient::provide_file_contents(uint32_t stream_id, const std::optional<Bytes>& data,
                                          std::vector<Bytes>* out)
{
    out->push_back(cliprdr_file_contents_response(stream_id, data));
}

}  // namespace urdpc
