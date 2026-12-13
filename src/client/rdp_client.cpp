// SPDX-License-Identifier: GPL-3.0-or-later
#include "client/rdp_client.h"

#include <algorithm>
#include <chrono>
#include <cstdio>

#include "proto/refresh_channel.h"
#include "proto/vsync_channel.h"
#include "proto/x224.h"

namespace urdpc {

const char* to_string(RdpClient::State s)
{
    switch (s) {
    case RdpClient::State::Idle: return "idle";
    case RdpClient::State::WaitConnectionConfirm: return "wait-connection-confirm";
    case RdpClient::State::WaitTls: return "wait-tls";
    case RdpClient::State::WaitCredssp: return "nla";
    case RdpClient::State::WaitEarlyAuth: return "wait-early-user-authorization";
    case RdpClient::State::WaitConnectResponse: return "wait-connect-response";
    case RdpClient::State::WaitAttachUser: return "wait-attach-user";
    case RdpClient::State::WaitChannelJoin: return "wait-channel-join";
    case RdpClient::State::WaitLicense: return "wait-license";
    case RdpClient::State::WaitDemandActive: return "wait-demand-active";
    case RdpClient::State::Finalizing: return "finalizing";
    case RdpClient::State::Active: return "active";
    case RdpClient::State::Closed: return "closed";
    case RdpClient::State::Failed: return "failed";
    }
    return "?";
}

RdpClient::RdpClient(ClientConfig cfg, ClientEvents* events) : cfg_(std::move(cfg)), ev_(events)
{
    static ClientEvents none;
    if (!ev_)
        ev_ = &none;
    if (const std::string r = refresh_channel_name(cfg_.refresh_hz); !r.empty()) {
        channel_names_.push_back(r);  // only named: never used
        channel_names_.push_back(kVsyncChannelName);
    }
    if (cfg_.audio) {
        // Windows: sound only with device redirection's channel (proto/rdpdr.h)
        channel_names_.push_back(kRdpdrChannelName);
        rdpdr_ = std::make_unique<RdpdrClient>(cfg_.client_name);
        channel_names_.push_back(kRdpsndChannelName);
        RdpsndClient::Handlers h;
        h.on_sound = [this](const SoundBlock& b) { return ev_->on_sound(b); };
        h.on_close = [this] { ev_->on_sound_closed(); };
        h.on_log = [this](const std::string& m) { log(m); };
        snd_ = std::make_unique<RdpsndClient>(std::move(h), cfg_.audio_codecs);
    }
    if (cfg_.clipboard) {
        channel_names_.push_back(kCliprdrChannelName);
        CliprdrClient::Handlers h;
        h.on_remote_formats = [this](const std::vector<ClipKind>& k) { ev_->on_clip_remote_formats(k); };
        h.on_data_request = [this](uint64_t s, ClipKind k) { ev_->on_clip_data_request(s, k); };
        h.on_data = [this](uint64_t id, std::optional<ClipData> d) { ev_->on_clip_data(id, std::move(d)); };
        h.on_file_contents_request = [this](const FileContentsRequest& q) { ev_->on_clip_file_contents_request(q); };
        h.on_file_contents = [this](uint32_t s, std::optional<Bytes> b) { ev_->on_clip_file_contents(s, std::move(b)); };
        h.on_log = [this](const std::string& m) { log(m); };
        clip_ = std::make_unique<CliprdrClient>(std::move(h));
    }
}

void RdpClient::clip_send(std::vector<Bytes>& out)
{
    for (const Bytes& m : out)
        send_channel(cliprdr_channel_, m);
}

void RdpClient::clip_local_changed(const std::vector<ClipKind>& kinds)
{
    if (!clip_ || !cliprdr_channel_)
        return;
    std::vector<Bytes> out;
    clip_->local_changed(kinds, &out);
    clip_send(out);
}

void RdpClient::clip_provide(uint64_t serial, const std::optional<ClipData>& data)
{
    if (!clip_ || !cliprdr_channel_)
        return;
    std::vector<Bytes> out;
    clip_->provide(serial, data, &out);
    clip_send(out);
}

std::optional<uint64_t> RdpClient::clip_request(ClipKind kind)
{
    if (!clip_ || !cliprdr_channel_)
        return std::nullopt;
    std::vector<Bytes> out;
    const auto id = clip_->request_data(kind, &out);
    clip_send(out);
    return id;
}

void RdpClient::clip_request_file_contents(const FileContentsRequest& r)
{
    if (!clip_ || !cliprdr_channel_)
        return;
    std::vector<Bytes> out;
    clip_->request_file_contents(r, &out);
    clip_send(out);
}

void RdpClient::clip_provide_file_contents(uint32_t stream_id, const std::optional<Bytes>& data)
{
    if (!clip_ || !cliprdr_channel_)
        return;
    std::vector<Bytes> out;
    clip_->provide_file_contents(stream_id, data, &out);
    clip_send(out);
}

bool RdpClient::fail(const std::string& why)
{
    if (state_ != State::Failed) {
        error_ = why + " (in " + to_string(state_) + ")";
        state_ = State::Failed;
        log("error: " + error_);
    }
    return false;
}

void RdpClient::log(const std::string& msg) { ev_->on_log(msg); }

namespace {
std::string trace_line(const char* dir, ByteView b)
{
    static const char* digits = "0123456789abcdef";
    std::string s = dir;
    s += std::to_string(b.size());
    s += ':';
    for (size_t i = 0; i < b.size() && i < 256; i++) {
        s += ' ';
        s += digits[b[i] >> 4];
        s += digits[b[i] & 15];
    }
    if (b.size() > 256)
        s += " ...";
    return s;
}
}  // namespace

void RdpClient::start()
{
    ConnectionRequest req;
    req.cookie = cfg_.user;
    req.protocols = kProtocolSsl;
    if (cfg_.nla && !cfg_.password.empty())
        req.protocols |= kProtocolHybrid | kProtocolHybridEx;
    const Bytes cr = x224_connection_request(req);
    out_.insert(out_.end(), cr.begin(), cr.end());
    state_ = State::WaitConnectionConfirm;
}

Bytes RdpClient::take_output()
{
    Bytes o;
    o.swap(out_);
    if (cfg_.trace && !o.empty())
        log(trace_line(">> ", o));
    return o;
}

void RdpClient::send_x224(ByteView payload)
{
    const Bytes f = x224_data(payload);
    out_.insert(out_.end(), f.begin(), f.end());
}

void RdpClient::send_mcs(uint16_t channel, ByteView data)
{
    send_x224(mcs_send_data_request(user_id_, channel, data));
}

void RdpClient::send_channel(uint16_t channel, ByteView message)
{
    // no CHANNEL_FLAG_SHOW_PROTOCOL: the channels are not declared with
    // CHANNEL_OPTION_SHOW_PROTOCOL, and Windows then hands the channel PDU
    // header to the channel's handler as data (drdynvc ignored every message)
    for (const Bytes& chunk : channel_chunks(message, vc_chunk_size_))
        send_mcs(channel, chunk);
}

void RdpClient::send_dvc(uint32_t id, ByteView data)
{
    for (const Bytes& m : DvcClient::data_messages(id, data))
        send_channel(drdynvc_channel_, m);
}

void RdpClient::tls_established(ByteView server_public_key, ByteView cert_sha256)
{
    if (state_ != State::WaitTls)
        return;
    if (selected_protocol_ == kProtocolHybrid || selected_protocol_ == kProtocolHybridEx) {
        RandomFn rnd = cfg_.random ? cfg_.random : RandomFn(system_random);
        credssp_ = std::make_unique<CredSspClient>(
            NtlmClient::Identity{cfg_.user, cfg_.domain, cfg_.password},
            Bytes(server_public_key.begin(), server_public_key.end()), Bytes(cert_sha256.begin(), cert_sha256.end()),
            cfg_.host, std::move(rnd));
        const Bytes first = credssp_->start();
        out_.insert(out_.end(), first.begin(), first.end());
        state_ = State::WaitCredssp;
        log("NLA: CredSSP with NTLM");
        return;
    }
    send_connect_initial();
}

// CredSSP's TSRequests, then (HYBRID_EX) the Early User Authorization
// Result: not TPKT frames
bool RdpClient::receive_nla()
{
    while (state_ == State::WaitCredssp || state_ == State::WaitEarlyAuth) {
        const ByteView avail(in_.data() + in_off_, in_.size() - in_off_);
        if (state_ == State::WaitEarlyAuth) {
            if (avail.size() < 4)
                return true;
            Reader r(avail);
            const uint32_t result = r.u32le();
            in_off_ += 4;
            if (result != 0)
                return fail(result == 5 ? "the server refused the user after NLA (access denied)"
                                        : "the server refused the user after NLA, code " + std::to_string(result));
            send_connect_initial();
            return true;
        }
        const auto len = CredSspClient::message_length(avail);
        if (!len)
            return fail("NLA: malformed CredSSP message");
        if (*len == 0 || *len > avail.size())
            return true;
        if (cfg_.trace)
            log(trace_line("<< ", avail.subspan(0, *len)));
        Bytes reply;
        std::string err;
        const auto step = credssp_->receive(avail.subspan(0, *len), &reply, &err);
        in_off_ += *len;
        if (step == CredSspClient::Step::Failed) {
            credentials_refused_ = credssp_wrong_credentials(credssp_->server_error());
            return fail(err);
        }
        out_.insert(out_.end(), reply.begin(), reply.end());
        if (step == CredSspClient::Step::Done) {
            credssp_.reset();
            log("NLA: done");
            if (selected_protocol_ == kProtocolHybridEx)
                state_ = State::WaitEarlyAuth;
            else
                send_connect_initial();
        }
    }
    return true;
}

void RdpClient::send_connect_initial()
{
    ClientCoreSettings cs;
    cs.width = cfg_.width;
    cs.height = cfg_.height;
    cs.keyboard_layout = cfg_.keyboard_layout;
    cs.client_name = cfg_.client_name;
    cs.selected_protocol = selected_protocol_;
    cs.desktop_scale = cfg_.desktop_scale;
    cs.device_scale = cfg_.device_scale;
    cs.channels = channel_names_;
    const Bytes gcc = gcc_conference_create_request(gcc_client_data(cs));
    send_x224(mcs_connect_initial(gcc));
    state_ = State::WaitConnectResponse;
}

bool RdpClient::receive(ByteView data)
{
    if (state_ == State::Failed || state_ == State::Closed)
        return false;
    in_.insert(in_.end(), data.begin(), data.end());
    if ((state_ == State::WaitCredssp || state_ == State::WaitEarlyAuth) && !receive_nla())
        return false;
    while (state_ != State::Failed && state_ != State::Closed && state_ != State::WaitCredssp &&
           state_ != State::WaitEarlyAuth) {
        const ByteView avail(in_.data() + in_off_, in_.size() - in_off_);
        const auto len = frame_length(avail);
        if (!len)
            return fail("bad frame header");
        if (*len == 0 || *len > avail.size())
            break;
        const size_t n = *len;
        if (!on_frame(avail.subspan(0, n)))
            return false;
        in_off_ += n;
        // A TLS handshake must run on the raw connection: stop here and let
        // the driver handle it. Nothing should follow the Connection Confirm.
        if (state_ == State::WaitTls)
            break;
    }
    if (in_off_ == in_.size()) {
        in_.clear();
        in_off_ = 0;
    } else if (in_off_ > 65536) {
        in_.erase(in_.begin(), in_.begin() + static_cast<ptrdiff_t>(in_off_));
        in_off_ = 0;
    }
    return state_ != State::Failed;
}

bool RdpClient::on_frame(ByteView frame)
{
    if (cfg_.trace)
        log(trace_line("<< ", frame));
    if (frame[0] == 0x03)
        return on_x224(frame);
    if (state_ != State::Active && state_ != State::Finalizing && state_ != State::WaitDemandActive)
        return fail("fast-path data before activation");
    return on_fastpath(frame);
}

bool RdpClient::on_x224(ByteView frame)
{
    if (state_ == State::WaitConnectionConfirm) {
        const auto cc = parse_connection_confirm(frame);
        if (!cc)
            return fail("malformed connection confirm");
        if (cc->failure)
            return fail("server refused the security protocol, code " + std::to_string(*cc->failure));
        const bool nla = cc->selected == kProtocolHybrid || cc->selected == kProtocolHybridEx;
        if (!cc->negotiated || (cc->selected != kProtocolSsl && !nla))
            return fail("server did not select TLS");
        if (nla && cfg_.password.empty())
            return fail("server wants network level authentication: a password is needed");
        selected_protocol_ = cc->selected;
        state_ = State::WaitTls;
        return true;
    }
    const auto payload = x224_data_payload(frame);
    if (!payload) {
        // X.224 Disconnect Request (0x80) ends the connection
        if (frame.size() >= 6 && (frame[5] & 0xF0) == 0x80) {
            state_ = State::Closed;
            log("server sent X.224 disconnect");
            return false;
        }
        return fail("unexpected X.224 TPDU");
    }
    if (state_ == State::WaitConnectResponse) {
        const auto s = parse_mcs_connect_response(*payload);
        if (!s)
            return fail("malformed MCS connect response");
        server_ = *s;
        if (server_.encryption_method != 0 || server_.encryption_level != 0)
            return fail("server wants RDP standard security encryption");
        for (size_t i = 0; i < channel_names_.size() && i < server_.channel_ids.size(); i++)
            if (channel_names_[i] == "drdynvc")
                drdynvc_channel_ = server_.channel_ids[i];
            else if (channel_names_[i] == kRdpsndChannelName)
                rdpsnd_channel_ = server_.channel_ids[i];
            else if (channel_names_[i] == kRdpdrChannelName)
                rdpdr_channel_ = server_.channel_ids[i];
            else if (channel_names_[i] == kCliprdrChannelName)
                cliprdr_channel_ = server_.channel_ids[i];
            else if (channel_names_[i] == kVsyncChannelName)
                vsync_channel_ = server_.channel_ids[i];
        send_x224(mcs_erect_domain_request());
        send_x224(mcs_attach_user_request());
        state_ = State::WaitAttachUser;
        return true;
    }
    return on_mcs(*payload);
}

void RdpClient::join_next_channel()
{
    if (join_queue_.empty()) {
        send_client_info();
        return;
    }
    send_x224(mcs_channel_join_request(user_id_, join_queue_.front()));
}

void RdpClient::send_client_info()
{
    ClientInfo info;
    info.user = cfg_.user;
    info.password = cfg_.password;
    info.domain = cfg_.domain;
    info.audio = cfg_.audio;
    send_mcs(server_.io_channel, client_info_pdu(info));
    state_ = State::WaitLicense;
}

bool RdpClient::on_mcs(ByteView payload)
{
    const auto pdu = parse_mcs_domain_pdu(payload);
    if (!pdu)
        return fail("malformed MCS domain PDU");
    switch (pdu->type) {
    case McsPduType::AttachUserConfirm:
        if (state_ != State::WaitAttachUser)
            return fail("unexpected attach user confirm");
        if (pdu->result != 0)
            return fail("attach user refused");
        user_id_ = pdu->initiator;
        join_queue_ = {user_id_, server_.io_channel};
        for (uint16_t id : server_.channel_ids)
            join_queue_.push_back(id);
        state_ = State::WaitChannelJoin;
        join_next_channel();
        return true;
    case McsPduType::ChannelJoinConfirm:
        if (state_ != State::WaitChannelJoin || join_queue_.empty())
            return fail("unexpected channel join confirm");
        if (pdu->result != 0 || pdu->requested != join_queue_.front())
            return fail("channel join refused for " + std::to_string(join_queue_.front()));
        join_queue_.erase(join_queue_.begin());
        join_next_channel();
        return true;
    case McsPduType::DisconnectProviderUltimatum:
        state_ = State::Closed;
        log("server disconnected (MCS reason " + std::to_string(pdu->reason) + ", error info 0x" +
            [this] {
                char b[16];
                std::snprintf(b, sizeof(b), "%08x", error_info_);
                const std::string t = error_info_text(error_info_);
                return std::string(b) + (t.empty() ? "" : ": " + t);
            }() + ")");
        return false;
    case McsPduType::SendDataIndication:
        if (pdu->channel == server_.io_channel)
            return on_io_channel(pdu->data);
        return on_static_channel(pdu->channel, pdu->data);
    }
    return true;
}

bool RdpClient::on_io_channel(ByteView data)
{
    if (state_ == State::WaitLicense) {
        uint8_t type = 0;
        switch (parse_license_pdu(data, &type)) {
        case LicenseResult::Valid:
            state_ = State::WaitDemandActive;
            return true;
        case LicenseResult::Unsupported:
            return fail("server requires a license exchange (message type " + std::to_string(type) +
                        "), not implemented");
        case LicenseResult::Invalid:
            return fail("malformed licensing PDU");
        }
    }
    Reader r(data);
    while (r.ok() && !r.empty()) {
        ShareControl sc;
        if (!parse_share_control(r, &sc))
            return fail("malformed share control header");
        switch (sc.type) {
        case 0:
            break;  // flow PDU
        case kPduDemandActive: {
            const auto d = parse_demand_active(sc.body);
            if (!d)
                return fail("malformed demand active");
            demand_ = *d;
            share_id_ = d->share_id;
            vc_chunk_size_ = d->vc_chunk_size ? d->vc_chunk_size : 1600;
            if (d->desktop_width && d->desktop_height) {
                cfg_.width = d->desktop_width;
                cfg_.height = d->desktop_height;
            }
            ClientCapabilities caps;
            caps.width = cfg_.width;
            caps.height = cfg_.height;
            caps.keyboard_layout = cfg_.keyboard_layout;
            send_share(confirm_active_pdu(demand_, user_id_, caps));
            send_share(synchronize_pdu(share_id_, user_id_, sc.source));
            send_share(control_pdu(share_id_, user_id_, kCtrlCooperate));
            send_share(control_pdu(share_id_, user_id_, kCtrlRequestControl));
            send_share(font_list_pdu(share_id_, user_id_));
            state_ = State::Finalizing;
            break;
        }
        case kPduDeactivateAll:
            state_ = State::WaitDemandActive;
            log("deactivate all: waiting for reactivation");
            break;
        case kPduData: {
            ShareData sd;
            if (!parse_share_data(sc.body, &sd))
                return fail("malformed share data header");
            if (!on_share_data(sd))
                return false;
            break;
        }
        case kPduServerRedirect:
            return fail("server redirection is not implemented");
        default:
            log("ignored share control PDU type " + std::to_string(sc.type));
            break;
        }
    }
    return r.ok() || fail("truncated share control PDU");
}

bool RdpClient::on_share_data(const ShareData& sd)
{
    if (sd.compression & 0x20)  // PACKET_COMPRESSED: bulk compression not negotiated
        return fail("compressed share data");
    Reader r(sd.body);
    switch (sd.type2) {
    case kData2FontMap:
        if (state_ == State::Finalizing) {
            state_ = State::Active;
            log("session active " + std::to_string(cfg_.width) + "x" + std::to_string(cfg_.height));
            ev_->on_active(cfg_.width, cfg_.height);
        }
        return true;
    case kData2SetErrorInfo:
        error_info_ = r.u32le();
        if (error_info_)
            log("server error info 0x" + [this] {
                char b[16];
                std::snprintf(b, sizeof(b), "%08x", error_info_);
                const std::string t = error_info_text(error_info_);
                return std::string(b) + (t.empty() ? "" : " (" + t + ")");
            }());
        return true;
    case kData2Pointer:
        return on_slow_pointer(sd.body);
    case kData2Synchronize:
    case kData2Control:
    case kData2SaveSessionInfo:
    case kData2SetKeyboardIndicators:
    case kData2StatusInfo:
    case kData2MonitorLayout:
        return true;
    case kData2ShutdownDenied:
        return true;
    default:
        log("ignored share data PDU type " + std::to_string(sd.type2));
        return true;
    }
}

bool RdpClient::on_slow_pointer(ByteView body)
{
    Reader r(body);
    const uint16_t type = r.u16le();
    r.u16le();
    const ByteView rest = r.rest();
    if (!r.ok())
        return fail("malformed pointer PDU");
    switch (type) {
    case 1: {  // TS_PTRMSGTYPE_SYSTEM
        Reader s(rest);
        const uint32_t sys = s.u32le();
        if (!s.ok())
            return fail("malformed system pointer");
        pointer_update(sys == 0 ? kFpUpdatePtrNull : kFpUpdatePtrDefault, {});
        return true;
    }
    case 3: pointer_update(kFpUpdatePtrPosition, rest); return true;
    case 6: pointer_update(kFpUpdateColor, rest); return true;
    case 7: pointer_update(kFpUpdateCached, rest); return true;
    case 8: pointer_update(kFpUpdatePointer, rest); return true;
    case 9: pointer_update(kFpUpdateLargePointer, rest); return true;
    default: return true;
    }
}

void RdpClient::pointer_update(uint8_t code, ByteView data)
{
    PointerEvent ev;
    std::optional<PointerShape> shape;
    switch (code) {
    case kFpUpdatePtrNull:
        ev.kind = PointerEvent::Kind::Hidden;
        ev_->on_pointer(ev);
        return;
    case kFpUpdatePtrDefault:
        ev.kind = PointerEvent::Kind::Default;
        ev_->on_pointer(ev);
        return;
    case kFpUpdatePtrPosition: {
        Reader r(data);
        ev.kind = PointerEvent::Kind::Position;
        ev.x = r.u16le();
        ev.y = r.u16le();
        if (r.ok())
            ev_->on_pointer(ev);
        return;
    }
    case kFpUpdateCached: {
        Reader r(data);
        const uint16_t idx = r.u16le();
        auto it = pointer_cache_.find(idx);
        if (r.ok() && it != pointer_cache_.end())
            ev_->on_pointer(it->second);
        else
            log("cached pointer " + std::to_string(idx) + " unknown");
        return;
    }
    case kFpUpdateColor: shape = parse_color_pointer(data, 24); break;
    case kFpUpdatePointer: shape = parse_new_pointer(data); break;
    case kFpUpdateLargePointer: shape = parse_large_pointer(data); break;
    default: return;
    }
    if (!shape || !decode_pointer(*shape, &ev.bgra)) {
        log("malformed pointer shape ignored");
        return;
    }
    ev.kind = PointerEvent::Kind::Shape;
    ev.width = shape->width;
    ev.height = shape->height;
    ev.hot_x = std::min<uint16_t>(shape->hot_x, shape->width ? shape->width - 1 : 0);
    ev.hot_y = std::min<uint16_t>(shape->hot_y, shape->height ? shape->height - 1 : 0);
    if (pointer_cache_.size() < 64 || pointer_cache_.count(shape->cache_index))
        pointer_cache_[shape->cache_index] = ev;
    ev_->on_pointer(ev);
}

bool RdpClient::on_fastpath(ByteView frame)
{
    std::vector<FastPathUpdate> updates;
    if (!fastpath_.parse(frame, &updates))
        return fail("malformed fast-path PDU");
    for (const auto& u : updates) {
        switch (u.code) {
        case kFpUpdatePtrNull:
        case kFpUpdatePtrDefault:
        case kFpUpdatePtrPosition:
        case kFpUpdateColor:
        case kFpUpdateCached:
        case kFpUpdatePointer:
        case kFpUpdateLargePointer:
            pointer_update(u.code, u.data);
            break;
        case kFpUpdateSynchronize:
            break;
        default:
            log("ignored fast-path update " + std::to_string(u.code));
            break;
        }
    }
    return true;
}

bool RdpClient::on_static_channel(uint16_t channel, ByteView data)
{
    if (clip_ && cliprdr_channel_ && channel == cliprdr_channel_) {
        // room for the biggest clipboard data and its header
        auto [it, inserted] = assemblers_.try_emplace(channel, kMaxClipBytes + 64);
        ByteView msg;
        switch (it->second.push(data, &msg)) {
        case ChannelAssembler::Result::Incomplete:
            return true;
        case ChannelAssembler::Result::Error:
            log("clipboard: bad channel chunk, clipboard off");
            clip_.reset();
            return true;
        case ChannelAssembler::Result::Complete:
            break;
        }
        const bool was_ready = clip_->ready();
        std::vector<Bytes> out;
        if (!clip_->receive(msg, &out)) {
            log("clipboard: protocol error, clipboard off");
            clip_send(out);
            clip_.reset();
            return true;
        }
        clip_send(out);
        if (!was_ready && clip_->ready())
            ev_->on_clip_ready();
        return true;
    }
    if (vsync_channel_ && channel == vsync_channel_) {
        // the server's hello: it serves the channel
        auto [it, inserted] = assemblers_.try_emplace(channel, 64);
        ByteView msg;
        if (it->second.push(data, &msg) == ChannelAssembler::Result::Complete &&
            parse_vsync_shift(msg.data(), msg.size()) && !vsync_ready_) {
            vsync_ready_ = true;
            log("the server follows the display's refreshes");
            ev_->on_vsync_follow();
        }
        return true;
    }
    if (rdpdr_ && rdpdr_channel_ && channel == rdpdr_channel_) {
        auto [it, inserted] = assemblers_.try_emplace(channel);
        ByteView msg;
        switch (it->second.push(data, &msg)) {
        case ChannelAssembler::Result::Incomplete:
            return true;
        case ChannelAssembler::Result::Error:
            log("device redirection: bad channel chunk, channel off");
            rdpdr_.reset();
            return true;
        case ChannelAssembler::Result::Complete:
            break;
        }
        const bool was_ready = rdpdr_->ready();
        std::vector<Bytes> replies;
        if (!rdpdr_->receive(msg, &replies)) {
            log("device redirection: protocol error, channel off");
            rdpdr_.reset();
            return true;
        }
        for (const Bytes& r : replies)
            send_channel(rdpdr_channel_, r);
        if (!was_ready && rdpdr_->ready())
            log("device redirection: announced, no devices");
        return true;
    }
    if (snd_ && rdpsnd_channel_ && channel == rdpsnd_channel_) {
        auto [it, inserted] = assemblers_.try_emplace(channel);
        ByteView msg;
        switch (it->second.push(data, &msg)) {
        case ChannelAssembler::Result::Incomplete:
            return true;
        case ChannelAssembler::Result::Error:
            return fail("bad static channel chunk");
        case ChannelAssembler::Result::Complete:
            break;
        }
        std::vector<Bytes> replies;
        if (!snd_->receive(msg, &replies)) {
            // the sound is not worth the connection: no more of it
            log("sound: protocol error, sound off");
            snd_.reset();
            return true;
        }
        for (const Bytes& r : replies)
            send_channel(rdpsnd_channel_, r);
        return true;
    }
    if (channel != drdynvc_channel_ || drdynvc_channel_ == 0)
        return true;  // channels we did not ask for
    auto [it, inserted] = assemblers_.try_emplace(channel);
    ByteView msg;
    switch (it->second.push(data, &msg)) {
    case ChannelAssembler::Result::Incomplete:
        return true;
    case ChannelAssembler::Result::Error:
        return fail("bad static channel chunk");
    case ChannelAssembler::Result::Complete:
        break;
    }
    if (!dvc_) {
        DvcClient::Handlers h;
        h.on_create = [this](uint32_t id, const std::string& name) {
            if (name == kGfxChannelName && !gfx_open_) {
                gfx_channel_ = id;
                gfx_open_ = true;
                gfx_version_ = 0;
                qoe_frames_.clear();
                zgfx_ = std::make_unique<ZgfxDecoder>();
                return true;
            }
            if (name == kDispChannelName && !disp_open_) {
                disp_channel_ = id;
                disp_open_ = true;
                return true;
            }
            log("refused dynamic channel " + name);
            return false;
        };
        h.on_data = [this](uint32_t id, ByteView m) {
            if (gfx_open_ && id == gfx_channel_ && !on_gfx_message(m))
                fail("graphics pipeline error");
            else if (disp_open_ && id == disp_channel_)
                on_disp_message(m);
        };
        h.on_close = [this](uint32_t id) {
            if (gfx_open_ && id == gfx_channel_) {
                gfx_open_ = false;
                zgfx_.reset();
            }
            if (disp_open_ && id == disp_channel_) {
                disp_open_ = false;
                disp_caps_.reset();
            }
        };
        dvc_ = std::make_unique<DvcClient>(std::move(h));
    }
    const bool was_open = gfx_open_;
    std::vector<Bytes> replies;
    if (!dvc_->on_message(msg, &replies))
        return fail("bad drdynvc message");
    for (const Bytes& rep : replies)
        send_channel(drdynvc_channel_, rep);
    if (!was_open && gfx_open_)  // the client opens the pipeline conversation
        send_dvc(gfx_channel_, gfx_caps_advertise(default_gfx_caps(cfg_.avc, cfg_.avc444)));
    return state_ != State::Failed;
}

void RdpClient::on_disp_message(ByteView msg)
{
    // the client side only has to understand the capabilities; anything else
    // is logged and ignored, the channel stays usable
    const auto caps = parse_disp_caps(msg);
    if (!caps) {
        log("ignored display control message of " + std::to_string(msg.size()) + " bytes");
        return;
    }
    disp_caps_ = *caps;
    log("display control: up to " + std::to_string(caps->max_monitors) + " monitor(s), " +
        std::to_string(caps->max_area_factor_a) + "x" + std::to_string(caps->max_area_factor_b));
    ev_->on_display_control(*caps);
}

bool RdpClient::request_layout(std::vector<DispMonitor> monitors)
{
    if (state_ != State::Active || !disp_open_ || !disp_caps_)
        return false;
    for (auto& m : monitors)
        m = disp_normalize(m);
    if (!disp_layout_fits(*disp_caps_, monitors))
        return false;
    send_dvc(disp_channel_, disp_monitor_layout_pdu(monitors));
    return true;
}

bool RdpClient::request_size(uint32_t width, uint32_t height)
{
    DispMonitor m;
    m.flags = kDispMonitorPrimary;
    m.width = width;
    m.height = height;
    m.desktop_scale = cfg_.desktop_scale;
    m.device_scale = cfg_.device_scale;
    return request_layout({m});
}

bool RdpClient::on_gfx_message(ByteView msg)
{
    if (!zgfx_->decompress(msg, &gfx_buf_)) {
        log("graphics: bad ZGFX data");
        return false;
    }
    std::vector<GfxPdu> pdus;
    if (!split_gfx_pdus(gfx_buf_, &pdus)) {
        log("graphics: bad PDU framing");
        return false;
    }
    for (const auto& p : pdus)
        if (!on_gfx_pdu(p)) {
            char b[64];
            std::snprintf(b, sizeof b, "graphics: bad PDU 0x%04x (%zu bytes)", p.cmd, p.body.size());
            log(b);
            return false;
        }
    return true;
}

bool RdpClient::on_gfx_pdu(const GfxPdu& p)
{
    switch (p.cmd) {
    case kGfxCapsConfirm: {
        const auto c = parse_caps_confirm(p.body);
        if (!c)
            return false;
        gfx_version_ = c->version;
        qoe_frames_.clear();
        ev_->on_gfx_caps(*c);
        return true;
    }
    case kGfxResetGraphics: {
        const auto v = parse_reset_graphics(p.body);
        if (!v)
            return false;
        if (v->width && v->height && v->width <= 0xFFFF && v->height <= 0xFFFF) {
            // the new desktop size, for refresh and suppress output
            cfg_.width = static_cast<uint16_t>(v->width);
            cfg_.height = static_cast<uint16_t>(v->height);
        }
        ev_->on_reset_graphics(*v);
        return true;
    }
    case kGfxCreateSurface: {
        const auto v = parse_create_surface(p.body);
        if (!v)
            return false;
        ev_->on_create_surface(*v);
        return true;
    }
    case kGfxDeleteSurface: {
        const auto v = parse_u16_body(p.body);
        if (!v)
            return false;
        ev_->on_delete_surface(*v);
        return true;
    }
    case kGfxMapSurfaceToOutput: {
        const auto v = parse_map_surface_to_output(p.body);
        if (!v)
            return false;
        ev_->on_map_surface(*v);
        return true;
    }
    case kGfxMapSurfaceToScaledOutput: {
        const auto v = parse_map_surface_to_scaled_output(p.body);
        if (!v)
            return false;
        ev_->on_map_surface_scaled(*v);
        return true;
    }
    case kGfxStartFrame: {
        const auto v = parse_start_frame(p.body);
        if (!v)
            return false;
        if (qoe_active()) {
            constexpr size_t kMaxQoeFrames = 64;  // waiting to be shown
            if (qoe_frames_.size() >= kMaxQoeFrames)
                qoe_frames_.pop_front();
            qoe_frames_.push_back({v->frame_id, now_ms(), std::nullopt});
        }
        ev_->on_start_frame(*v);
        return true;
    }
    case kGfxEndFrame: {
        const auto v = parse_end_frame(p.body);
        if (!v)
            return false;
        frames_ended_++;
        for (auto it = qoe_frames_.rbegin(); it != qoe_frames_.rend(); ++it)
            if (it->id == v->frame_id) {
                if (!it->end_ms)
                    it->end_ms = now_ms();
                break;
            }
        // while suspended the server does not wait for acknowledgements;
        // only an explicit ack_frame() resumes them
        if (!ev_->on_end_frame(v->frame_id)) {
            constexpr size_t kMaxDecoding = 1024;  // never acknowledged (dropped): not waited for forever
            if (decoding_.size() >= kMaxDecoding)
                decoding_.pop_front();
            decoding_.push_back(v->frame_id);
        } else if (!acks_suspended_) {
            ack_frame(v->frame_id);
        }
        return true;
    }
    case kGfxWireToSurface1: {
        const auto v = parse_wire_to_surface1(p.body);
        if (!v)
            return false;
        ev_->on_wire_to_surface1(*v);
        return true;
    }
    case kGfxWireToSurface2: {
        const auto v = parse_wire_to_surface2(p.body);
        if (!v)
            return false;
        ev_->on_wire_to_surface2(*v);
        return true;
    }
    case kGfxDeleteEncodingContext: {
        Reader r(p.body);
        const uint16_t s = r.u16le();
        const uint32_t c = r.u32le();
        if (!r.ok())
            return false;
        ev_->on_delete_encoding_context(s, c);
        return true;
    }
    case kGfxSolidFill: {
        const auto v = parse_solid_fill(p.body);
        if (!v)
            return false;
        ev_->on_solid_fill(*v);
        return true;
    }
    case kGfxSurfaceToSurface: {
        const auto v = parse_surface_to_surface(p.body);
        if (!v)
            return false;
        ev_->on_surface_to_surface(*v);
        return true;
    }
    case kGfxSurfaceToCache: {
        const auto v = parse_surface_to_cache(p.body);
        if (!v)
            return false;
        ev_->on_surface_to_cache(*v);
        return true;
    }
    case kGfxCacheToSurface: {
        const auto v = parse_cache_to_surface(p.body);
        if (!v)
            return false;
        ev_->on_cache_to_surface(*v);
        return true;
    }
    case kGfxEvictCacheEntry: {
        const auto v = parse_u16_body(p.body);
        if (!v)
            return false;
        ev_->on_evict_cache_entry(*v);
        return true;
    }
    case kGfxCacheImportReply:
    case kGfxMapSurfaceToWindow:
    case kGfxMapSurfaceToScaledWindow:
        return true;  // RAIL and persistent cache: not used
    default:
        log("ignored graphics PDU " + std::to_string(p.cmd));
        return true;
    }
}

void RdpClient::send_input(const std::vector<InputEvent>& events)
{
    if (state_ != State::Active || events.empty())
        return;
    for (size_t off = 0; off < events.size(); off += 255) {
        const std::vector<InputEvent> part(events.begin() + static_cast<ptrdiff_t>(off),
                                           events.begin() + static_cast<ptrdiff_t>(std::min(off + 255, events.size())));
        const Bytes pdu = fastpath_input_pdu(part);
        out_.insert(out_.end(), pdu.begin(), pdu.end());
    }
}

void RdpClient::ack_frame(uint32_t frame_id, uint32_t queue_depth)
{
    if (!gfx_open_)
        return;
    acks_suspended_ = false;  // a regular acknowledgement resumes them
    decoded(frame_id);
    send_dvc(gfx_channel_, gfx_frame_acknowledge(queue_depth, frame_id,
                                                 static_cast<uint32_t>(frames_decoded())));
}

void RdpClient::decoded(uint32_t frame_id)
{
    const auto it = std::find(decoding_.begin(), decoding_.end(), frame_id);
    if (it != decoding_.end())
        decoding_.erase(it);
}

void RdpClient::ack_decoded(uint32_t frame_id)
{
    if (!acks_suspended_)
        ack_frame(frame_id);
    else
        decoded(frame_id);
}

uint64_t RdpClient::now_ms() const
{
    if (cfg_.now_ms)
        return cfg_.now_ms();
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                     std::chrono::steady_clock::now().time_since_epoch())
                                     .count());
}

bool RdpClient::qoe_active() const
{
    // [MS-RDPEGFX] 2.2.2.21: only with the 10, 10.2 to 10.7 capability sets
    // (not 10.1)
    return cfg_.qoe && gfx_open_ &&
           (gfx_version_ == kGfxCapVersion10 || (gfx_version_ >= kGfxCapVersion102 && gfx_version_ <= kGfxCapVersion107));
}

void RdpClient::frame_rendered(uint32_t frame_id, uint64_t when_ms)
{
    if (!qoe_active())
        return;
    auto it = std::find_if(qoe_frames_.begin(), qoe_frames_.end(),
                           [frame_id](const FrameTimes& f) { return f.id == frame_id; });
    if (it == qoe_frames_.end() || !it->end_ms)
        return;
    const FrameTimes f = *it;
    // the older ones were replaced before they were shown
    qoe_frames_.erase(qoe_frames_.begin(), it + 1);
    // over 65 s: 0 ([MS-RDPEGFX] 2.2.2.21)
    auto diff = [](uint64_t from, uint64_t to) -> uint16_t {
        if (to < from || to - from > 65535)
            return 0;
        return static_cast<uint16_t>(to - from);
    };
    send_dvc(gfx_channel_, gfx_qoe_frame_acknowledge(frame_id, static_cast<uint32_t>(f.start_ms),
                                                     diff(f.start_ms, *f.end_ms), diff(*f.end_ms, when_ms)));
}

void RdpClient::send_vsync_shift(int32_t shift_us)
{
    if (state_ != State::Active || !vsync_channel_ || !vsync_ready_)
        return;  // a standard server: it has the channel's id, but no use for it
    send_channel(vsync_channel_, vsync_shift_message(shift_us));
    vsync_shifts_sent_++;
}

void RdpClient::suspend_frame_acks()
{
    if (!gfx_open_ || acks_suspended_)
        return;
    acks_suspended_ = true;
    send_dvc(gfx_channel_, gfx_frame_acknowledge(kSuspendFrameAcknowledgement, 0,
                                                 static_cast<uint32_t>(frames_decoded())));
}

void RdpClient::refresh(uint16_t width, uint16_t height)
{
    if (state_ != State::Active || width == 0 || height == 0)
        return;
    send_share(refresh_rect_pdu(share_id_, user_id_, 0, 0, static_cast<uint16_t>(width - 1),
                                static_cast<uint16_t>(height - 1)));
}

void RdpClient::set_output(bool enabled)
{
    if (state_ != State::Active)
        return;
    send_share(suppress_output_pdu(share_id_, user_id_, enabled, cfg_.width, cfg_.height));
}

}  // namespace urdpc
