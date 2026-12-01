// SPDX-License-Identifier: GPL-3.0-or-later
// T.125 MCS (BER connect PDUs, PER domain PDUs) and the T.124 GCC
// conference create request/response with the RDP basic settings blocks
// ([MS-RDPBCGR] 2.2.1.3, 2.2.1.4, 2.2.1.5 - 2.2.1.9).
#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "proto/buffer.h"

namespace urdpc {

constexpr uint16_t kMcsUserIdBase = 1001;
constexpr uint16_t kMcsGlobalChannel = 1003;

struct ClientCoreSettings
{
    uint16_t width = 1920;
    uint16_t height = 1080;
    uint32_t keyboard_layout = 0x409;
    uint32_t keyboard_type = 4;  // IBM enhanced (101/102)
    uint32_t keyboard_subtype = 0;
    uint32_t keyboard_function_keys = 12;
    uint32_t client_build = 1;
    std::string client_name = "urdpc";
    uint32_t selected_protocol = 0;
    uint8_t connection_type = 6;  // CONNECTION_TYPE_LAN
    uint32_t physical_width_mm = 0;
    uint32_t physical_height_mm = 0;
    uint32_t desktop_scale = 100;
    uint32_t device_scale = 100;
    std::vector<std::string> channels = {"drdynvc"};
};

// Client data blocks (CS_CORE, CS_SECURITY, CS_NET, CS_CLUSTER).
Bytes gcc_client_data(const ClientCoreSettings& s);
// GCC Conference Create Request carrying `client_data`.
Bytes gcc_conference_create_request(ByteView client_data);
// MCS Connect Initial with the GCC request as user data (BER).
Bytes mcs_connect_initial(ByteView gcc_request);

struct ServerSettings
{
    uint32_t version = 0;
    uint32_t requested_protocols = 0;
    uint32_t early_flags = 0;
    uint32_t encryption_method = 0;
    uint32_t encryption_level = 0;
    uint16_t io_channel = kMcsGlobalChannel;
    std::vector<uint16_t> channel_ids;  // in CS_NET order
    std::optional<uint16_t> message_channel;
    std::optional<uint32_t> multitransport_flags;
};

// MCS Connect Response -> GCC Conference Create Response -> server blocks.
// `payload` is the X.224 data payload.
std::optional<ServerSettings> parse_mcs_connect_response(ByteView payload);

// Domain PDUs (the X.224 data payload).
Bytes mcs_erect_domain_request();
Bytes mcs_attach_user_request();
Bytes mcs_channel_join_request(uint16_t user_id, uint16_t channel_id);
Bytes mcs_send_data_request(uint16_t user_id, uint16_t channel_id, ByteView data);

enum class McsPduType : uint8_t {
    AttachUserConfirm = 11,
    ChannelJoinConfirm = 15,
    SendDataIndication = 26,
    DisconnectProviderUltimatum = 8,
};

struct McsPdu
{
    McsPduType type{};
    uint8_t result = 0;
    uint16_t initiator = 0;  // user id (base added)
    uint16_t requested = 0;  // channel join: requested channel
    uint16_t channel = 0;    // join confirm / send data indication
    uint8_t reason = 0;      // disconnect provider ultimatum
    ByteView data;           // send data indication user data
};
std::optional<McsPdu> parse_mcs_domain_pdu(ByteView payload);

// Encoding helpers, exposed for the tests.
namespace detail {
void ber_length(Writer& w, size_t n);
void ber_integer(Writer& w, uint32_t v);
size_t read_ber_length(Reader& r);  // fails the reader on forms we do not accept
void per_length(Writer& w, size_t n);
size_t read_per_length(Reader& r);
}  // namespace detail

}  // namespace urdpc
