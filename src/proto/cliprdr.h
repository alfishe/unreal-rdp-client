// SPDX-License-Identifier: GPL-3.0-or-later
// The clipboard ([MS-RDPECLIP]), client side, over the static virtual
// channel "cliprdr". No I/O: messages in, replies out, and the data in
// desktop terms (clip_formats.h: UTF-8 text, HTML, RTF, PNG, file lists).
//
// The exchange: the server sends its capabilities and Monitor Ready; the
// client answers with its capabilities and the list of formats it holds.
// From then on either side announces a new clipboard by a Format List
// (answered by a Format List Response) and fetches the other's data by
// Format Data Request / Response, one at a time, answered in order; file
// contents by File Contents Request / Response (by stream id).
//
// Everything from the server is checked (lengths, counts, the formats
// asked for); data is converted and validated before it leaves here.
#pragma once

#include <cstdint>
#include <deque>
#include <functional>
#include <optional>
#include <string>
#include <vector>

#include "proto/buffer.h"
#include "proto/clip_formats.h"

namespace urdpc {

constexpr const char* kCliprdrChannelName = "cliprdr";

enum : uint16_t {
    kCbMonitorReady = 0x0001,
    kCbFormatList = 0x0002,
    kCbFormatListResponse = 0x0003,
    kCbFormatDataRequest = 0x0004,
    kCbFormatDataResponse = 0x0005,
    kCbTempDirectory = 0x0006,
    kCbClipCaps = 0x0007,
    kCbFileContentsRequest = 0x0008,
    kCbFileContentsResponse = 0x0009,
    kCbLockClipdata = 0x000A,
    kCbUnlockClipdata = 0x000B,
};
enum : uint16_t { kCbResponseOk = 0x0001, kCbResponseFail = 0x0002, kCbAsciiNames = 0x0004 };
enum : uint32_t {
    kCbUseLongFormatNames = 0x02,
    kCbStreamFileclipEnabled = 0x04,
    kCbFileclipNoFilePaths = 0x08,
    kCbCanLockClipdata = 0x10,
    kCbHugeFileSupportEnabled = 0x20,
};
enum : uint32_t { kFileContentsSize = 0x1, kFileContentsRange = 0x2 };

// Our formats' ids in the lists we send (registered ones are ours to pick)
enum : uint32_t {
    kOurHtmlId = 0xC0A0,
    kOurPngId = 0xC0A1,
    kOurRtfId = 0xC0A2,
    kOurFileGroupId = 0xC0A3,
};

struct ClipFormat
{
    uint32_t id = 0;
    std::string name;  // UTF-8; empty for the standard formats
    bool operator==(const ClipFormat&) const = default;
};

struct CliprdrPdu
{
    uint16_t type = 0;
    uint16_t flags = 0;
    ByteView body;
};

struct FileContentsRequest
{
    uint32_t stream_id = 0;
    uint32_t index = 0;  // in the file list
    uint32_t flags = 0;  // kFileContentsSize or kFileContentsRange
    uint64_t position = 0;
    uint32_t requested = 0;
    std::optional<uint32_t> clip_data_id;
    bool operator==(const FileContentsRequest&) const = default;
};

// --- messages (also for tests and fuzzing) ---
std::optional<CliprdrPdu> parse_cliprdr(ByteView msg);
// the general flags of a Clipboard Capabilities PDU
std::optional<uint32_t> parse_cliprdr_caps(ByteView body);
// long names: id + NUL-terminated UTF-16 name; short: id + 32 bytes (UTF-16,
// or ASCII with kCbAsciiNames)
std::optional<std::vector<ClipFormat>> parse_format_list(ByteView body, bool long_names, uint16_t flags);
std::optional<uint32_t> parse_format_data_request(ByteView body);
std::optional<FileContentsRequest> parse_file_contents_request(ByteView body);
// stream id and the data after it
std::optional<std::pair<uint32_t, ByteView>> parse_file_contents_response(ByteView body);

Bytes cliprdr_pdu(uint16_t type, uint16_t flags, ByteView body);
Bytes cliprdr_caps(uint32_t general_flags);
Bytes cliprdr_monitor_ready();
Bytes cliprdr_format_list(const std::vector<ClipFormat>& formats, bool long_names);
Bytes cliprdr_format_list_response(bool ok);
Bytes cliprdr_format_data_request(uint32_t format_id);
Bytes cliprdr_format_data_response(const std::optional<Bytes>& data);
Bytes cliprdr_file_contents_request(const FileContentsRequest& r);
Bytes cliprdr_file_contents_response(uint32_t stream_id, const std::optional<Bytes>& data);

// Clipboard content in desktop terms
struct ClipData
{
    ClipKind kind = ClipKind::Text;
    std::string text;            // Text, Html: UTF-8
    Bytes bytes;                 // Rtf: as is; Image: PNG
    std::vector<ClipFile> files;  // Files: the list (contents on request)
};

// The formats offered for local content of these kinds
std::vector<ClipFormat> clip_formats_for(const std::vector<ClipKind>& kinds);
// The kinds a list of the server's formats can give, and which format to
// ask for each (the best of what is there)
struct RemoteOffer
{
    ClipKind kind;
    uint32_t format_id;
    std::string format_name;
};
std::vector<RemoteOffer> clip_remote_offers(const std::vector<ClipFormat>& formats);
// Wire data (format by id/name) to desktop terms; nullopt if bad
std::optional<ClipData> clip_from_wire(const RemoteOffer& offer, ByteView data);
// Desktop terms to the wire format the server asked for (one of
// clip_formats_for()); nullopt if the data does not fit it
std::optional<Bytes> clip_to_wire(uint32_t format_id, const ClipData& data);
// Which kind a format id of ours stands for
std::optional<ClipKind> clip_kind_of_our_format(uint32_t format_id);

class CliprdrClient
{
public:
    struct Handlers
    {
        // the server's clipboard changed; what it has, by kind (empty: none)
        std::function<void(const std::vector<ClipKind>&)> on_remote_formats;
        // the server wants our clipboard as kind; answer with provide()
        std::function<void(uint64_t serial, ClipKind)> on_data_request;
        // our request_data() answered (nullopt: refused or bad data)
        std::function<void(uint64_t request, std::optional<ClipData>)> on_data;
        // the server wants (part of) one of our files; answer with
        // provide_file_contents()
        std::function<void(const FileContentsRequest&)> on_file_contents_request;
        // our request_file_contents() answered
        std::function<void(uint32_t stream_id, std::optional<Bytes>)> on_file_contents;
        std::function<void(const std::string&)> on_log;
    };

    explicit CliprdrClient(Handlers h) : h_(std::move(h)) {}

    // A whole channel message; replies appended to *out. False on a
    // protocol error (the channel is not worth the connection: stop using it).
    bool receive(ByteView msg, std::vector<Bytes>* out);
    bool ready() const { return ready_; }

    // The local clipboard now holds these kinds (empty: nothing of ours)
    void local_changed(const std::vector<ClipKind>& kinds, std::vector<Bytes>* out);
    // Our answer to on_data_request(serial); nullopt: cannot
    void provide(uint64_t serial, const std::optional<ClipData>& data, std::vector<Bytes>* out);
    // Asks the server for its clipboard as kind; on_data(request) answers.
    // nullopt if the server does not offer the kind.
    std::optional<uint64_t> request_data(ClipKind kind, std::vector<Bytes>* out);
    // The file list the server offers must be fetched first (request_data
    // of ClipKind::Files); then contents by index.
    void request_file_contents(const FileContentsRequest& r, std::vector<Bytes>* out);
    void provide_file_contents(uint32_t stream_id, const std::optional<Bytes>& data, std::vector<Bytes>* out);

    const std::vector<ClipFormat>& remote_formats() const { return remote_formats_; }

private:
    void log(const std::string& m);
    void send_format_list(std::vector<Bytes>* out);
    void flush_responses(std::vector<Bytes>* out);
    void send_next_request(std::vector<Bytes>* out);

    Handlers h_;
    bool ready_ = false;
    bool long_names_ = false;  // both sides
    uint32_t server_flags_ = 0;
    std::vector<ClipKind> local_kinds_;
    // our format lists not yet answered; while one with something is out,
    // a list from the server was sent before it had ours (both changed at
    // once, as at the start): ours wins on both sides
    size_t lists_unacked_ = 0;
    bool last_list_empty_ = true;
    std::vector<ClipFormat> remote_formats_;
    std::vector<RemoteOffer> remote_offers_;

    // the server's data requests, answered in order
    struct Incoming
    {
        uint64_t serial;
        uint32_t format_id;
        bool answered = false;
        std::optional<Bytes> data;
    };
    std::deque<Incoming> incoming_;
    uint64_t next_serial_ = 1;

    // our data requests: one on the wire, the rest wait
    struct Outgoing
    {
        uint64_t id;
        RemoteOffer offer;
    };
    std::deque<Outgoing> outgoing_;
    bool request_on_wire_ = false;
    uint64_t next_request_ = 1;
    size_t file_requests_on_wire_ = 0;
};

}  // namespace urdpc
