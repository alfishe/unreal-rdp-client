// SPDX-License-Identifier: GPL-3.0-or-later
#include "proto/x224.h"

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size)
{
    const urdpc::ByteView b(data, size);
    (void)urdpc::frame_length(b);
    (void)urdpc::parse_connection_confirm(b);
    (void)urdpc::x224_data_payload(b);
    return 0;
}
