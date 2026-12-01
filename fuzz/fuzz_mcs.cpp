// SPDX-License-Identifier: GPL-3.0-or-later
#include "proto/mcs.h"

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size)
{
    const urdpc::ByteView b(data, size);
    (void)urdpc::parse_mcs_connect_response(b);
    (void)urdpc::parse_mcs_domain_pdu(b);
    return 0;
}
