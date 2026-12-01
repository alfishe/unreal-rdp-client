// SPDX-License-Identifier: GPL-3.0-or-later
#include "check.h"
#include "proto/dvc.h"

using namespace urdpc;

struct Rec
{
    std::vector<std::pair<uint32_t, Bytes>> data;
    std::vector<uint32_t> closed;
};

static DvcClient make(Rec* rec)
{
    DvcClient::Handlers h;
    h.on_create = [](uint32_t, const std::string& name) { return name == "yes"; };
    h.on_data = [rec](uint32_t id, ByteView m) { rec->data.emplace_back(id, Bytes(m.begin(), m.end())); };
    h.on_close = [rec](uint32_t id) { rec->closed.push_back(id); };
    return DvcClient(h, 1 << 20);
}

static void test_caps_and_create()
{
    Rec rec;
    DvcClient d = make(&rec);
    std::vector<Bytes> rep;
    CHECK(d.on_message(test::from_hex("50000300 3333 1111 0000 2222"), &rep));
    CHECK_EQ(d.version(), 2);  // version 3 offered, 2 answered: no compression
    CHECK(rep.size() == 1 && rep[0] == test::from_hex("50000200"));
    rep.clear();
    CHECK(d.on_message(test::from_hex("10 07 79657300"), &rep));  // create "yes", id 7
    CHECK(rep.size() == 1 && rep[0] == test::from_hex("10 07 00000000"));
    CHECK(d.channel_open(7));
    rep.clear();
    CHECK(d.on_message(test::from_hex("11 0801 6e6f00"), &rep));  // create "no", 2-byte id 0x108
    CHECK(rep.size() == 1 && rep[0] == test::from_hex("11 0801 010000c0"));
    CHECK(!d.channel_open(0x108));
    // a name without a terminator
    CHECK(!d.on_message(test::from_hex("10 09 7965"), &rep));
}

static void test_data_reassembly()
{
    Rec rec;
    DvcClient d = make(&rec);
    std::vector<Bytes> rep;
    d.on_message(test::from_hex("50000200"), &rep);
    d.on_message(test::from_hex("10 07 79657300"), &rep);
    CHECK(d.on_message(test::from_hex("30 07 aabb"), &rep));  // single DATA
    CHECK(d.on_message(test::from_hex("20 07 05 0102"), &rep));  // DATA_FIRST, total 5
    CHECK(d.on_message(test::from_hex("30 07 03"), &rep));
    CHECK(d.on_message(test::from_hex("30 07 0405"), &rep));
    CHECK_EQ(rec.data.size(), 2u);
    CHECK(rec.data.size() == 2 && rec.data[1].second == (Bytes{1, 2, 3, 4, 5}));
    // overflow of the announced total
    CHECK(d.on_message(test::from_hex("20 07 03 01"), &rep));
    CHECK(!d.on_message(test::from_hex("30 07 020304"), &rep));
    // data for unknown channels is dropped
    CHECK(d.on_message(test::from_hex("30 09 00"), &rep));
    // compressed data is refused at version 2
    CHECK(!d.on_message(test::from_hex("70 07 00"), &rep));
    // close
    rep.clear();
    CHECK(d.on_message(test::from_hex("40 07"), &rep));
    CHECK(rec.closed == std::vector<uint32_t>{7});
    CHECK(rep.size() == 1 && rep[0] == test::from_hex("40 07"));
}

static void test_data_messages_split()
{
    const Bytes data = test::random_bytes(5000, 3);
    const auto msgs = DvcClient::data_messages(0x1234, data, 1600);
    // feed them back through a client to check the framing
    Rec rec;
    DvcClient d = make(&rec);
    std::vector<Bytes> rep;
    d.on_message(test::from_hex("50000200"), &rep);
    d.on_message(test::from_hex("11 3412 79657300"), &rep);
    for (const auto& m : msgs) {
        CHECK(m.size() <= 1600);
        CHECK(d.on_message(m, &rep));
    }
    CHECK(rec.data.size() == 1 && rec.data[0].second == data);
    // small data: one DATA message
    const auto one = DvcClient::data_messages(3, Bytes{9}, 1600);
    CHECK(one.size() == 1 && one[0] == test::from_hex("30 03 09"));
}


static void test_message_kinds()
{
    Rec rec;
    DvcClient d = make(&rec);
    std::vector<Bytes> rep;
    CHECK(!d.on_message({}, &rep));
    CHECK(!d.on_message(test::from_hex("50000000"), &rep));  // version 0
    CHECK(!d.on_message(test::from_hex("5000"), &rep));
    // create before the capability exchange: refused
    CHECK(d.on_message(test::from_hex("10 07 79657300"), &rep));
    CHECK(rep.size() == 1 && rep[0] == test::from_hex("10 07 010000c0") && !d.channel_open(7));
    rep.clear();
    CHECK(d.on_message(test::from_hex("50000100"), &rep));
    CHECK(d.version() == 1 && rep.size() == 1 && rep[0] == test::from_hex("50000100"));
    rep.clear();
    // 4-byte id; size code 3 is invalid
    CHECK(d.on_message(test::from_hex("12 04030201 79657300"), &rep));
    CHECK(rep.size() == 1 && rep[0] == test::from_hex("12 04030201 00000000") && d.channel_open(0x01020304));
    CHECK(!d.on_message(test::from_hex("13 04030201 79657300"), &rep));
    CHECK(!d.on_message(test::from_hex("12 0403"), &rep));
    // soft sync request is accepted, compressed data and unknown commands are not
    CHECK(d.on_message(test::from_hex("80 00 0000"), &rep));
    for (const char* m : {"90 00", "60 07 0100 aa", "70 07 aa", "00 07", "a0 07", "f0 07"})
        CHECK(!d.on_message(test::from_hex(m), &rep));
    // close: unknown id ignored, malformed refused
    rep.clear();
    CHECK(d.on_message(test::from_hex("40 63"), &rep));
    CHECK(rep.empty() && rec.closed.empty());
    CHECK(!d.on_message(test::from_hex("41 63"), &rep));
    CHECK(!d.on_message(test::from_hex("30"), &rep));
    CHECK(d.on_message(test::from_hex("42 04030201"), &rep));
    CHECK(rep.size() == 1 && rec.closed == std::vector<uint32_t>{0x01020304});
}

static void test_reassembly_edges()
{
    Rec rec;
    DvcClient::Handlers h;
    h.on_create = [](uint32_t, const std::string&) { return true; };
    h.on_data = [&rec](uint32_t id, ByteView m) { rec.data.emplace_back(id, Bytes(m.begin(), m.end())); };
    DvcClient d(h, 8);
    std::vector<Bytes> rep;
    CHECK(d.on_message(test::from_hex("50000200"), &rep));
    CHECK(d.on_message(test::from_hex("10 07 7800"), &rep));
    // total at the limit is fine, above it is not
    CHECK(d.on_message(test::from_hex("20 07 08 0102"), &rep));
    CHECK(!d.on_message(test::from_hex("20 07 09 0102"), &rep));
    // first message carrying more than the total
    CHECK(!d.on_message(test::from_hex("20 07 01 0102"), &rep));
    // data first for an unknown channel: ignored
    CHECK(d.on_message(test::from_hex("20 05 02 0102"), &rep));
    CHECK(d.on_message(test::from_hex("30 05 0102"), &rep));
    CHECK(rec.data.empty());
    // a complete data first replaces a pending reassembly
    CHECK(d.on_message(test::from_hex("20 07 04 0102"), &rep));
    CHECK(d.on_message(test::from_hex("20 07 02 0a0b"), &rep));
    CHECK(d.on_message(test::from_hex("30 07 0c0d"), &rep));
    CHECK(rec.data.size() == 2 && rec.data[0].second == test::from_hex("0a0b") &&
          rec.data[1].second == test::from_hex("0c0d"));
    rec.data.clear();
    // overflow drops the reassembly
    CHECK(d.on_message(test::from_hex("20 07 03 01"), &rep));
    CHECK(!d.on_message(test::from_hex("30 07 020304"), &rep));
    CHECK(d.on_message(test::from_hex("30 07 05"), &rep));
    CHECK(rec.data.size() == 1 && rec.data[0].second == test::from_hex("05"));
    rec.data.clear();
    // close drops it too
    CHECK(d.on_message(test::from_hex("20 07 03 01"), &rep));
    CHECK(d.on_message(test::from_hex("40 07"), &rep));
    CHECK(d.on_message(test::from_hex("30 07 0203"), &rep));  // closed: ignored
    CHECK(d.on_message(test::from_hex("10 07 7800"), &rep));
    CHECK(d.on_message(test::from_hex("30 07 0203"), &rep));
    CHECK(rec.data.size() == 1 && rec.data[0].second == test::from_hex("0203"));
    // 2-byte total length
    rec.data.clear();
    DvcClient e(h, 1000);
    CHECK(e.on_message(test::from_hex("50000200"), &rep));
    CHECK(e.on_message(test::from_hex("10 07 7800"), &rep));
    CHECK(e.on_message(test::from_hex("24 07 0300 01"), &rep));
    CHECK(e.on_message(test::from_hex("30 07 0203"), &rep));
    CHECK(rec.data.size() == 1 && rec.data[0].second == test::from_hex("010203"));
}

static void test_data_messages_sizes()
{
    // the id size code follows the id value
    const struct { uint32_t id; const char* head; } ids[] = {
        {0xFF, "30 ff"}, {0x100, "31 0001"}, {0xFFFF, "31 ffff"}, {0x10000, "32 00000100"}};
    for (const auto& c : ids) {
        const auto m = DvcClient::data_messages(c.id, test::from_hex("aa"));
        Bytes want = test::from_hex(c.head);
        want.push_back(0xAA);
        CHECK(m.size() == 1 && m[0] == want);
    }
    // header + 4 must fit below the PDU size
    CHECK(DvcClient::data_messages(1, test::from_hex("aa"), 6).empty());
    CHECK_EQ(DvcClient::data_messages(1, test::from_hex("aa"), 7).size(), 1u);
    // exactly filling one PDU: a single DATA message
    const Bytes five(5, 0x11);
    auto m = DvcClient::data_messages(1, five, 7);
    CHECK(m.size() == 1 && m[0].size() == 7);
    // one byte more: DATA_FIRST with the total, then DATA
    const Bytes six(6, 0x22);
    m = DvcClient::data_messages(1, six, 7);
    CHECK(m.size() == 2);
    if (m.size() == 2) {
        CHECK(m[0] == test::from_hex("20 01 06 22222222"));
        CHECK(m[1] == test::from_hex("30 01 2222"));
    }
    // DATA messages after the first use the full PDU
    const Bytes eleven(11, 0x44);
    m = DvcClient::data_messages(1, eleven, 7);
    CHECK(m.size() == 3 && m[1] == test::from_hex("30 01 4444444444") && m[2] == test::from_hex("30 01 44 44"));
    // a 2-byte total
    const Bytes big(300, 0x33);
    m = DvcClient::data_messages(0x100, big, 100);
    CHECK(!m.empty() && m[0][0] == 0x25 && m[0][1] == 0x00 && m[0][2] == 0x01 && m[0][3] == 0x2C && m[0][4] == 0x01);
    size_t sum = 0;
    for (size_t i = 0; i < m.size(); i++) {
        CHECK(m[i].size() <= 100);
        sum += m[i].size() - (i == 0 ? 5 : 3);
    }
    CHECK_EQ(sum, 300u);
    CHECK_BYTES(DvcClient::close_message(0x100), test::from_hex("41 0001"));
}


static void test_split_exact_sizes()
{
    // 2-byte id and length: header 1 + 2 (+ 2 for the total)
    const Bytes big(300, 0x33);
    auto m = DvcClient::data_messages(0x100, big, 100);
    CHECK(m.size() == 4 && m[0].size() == 100 && m[1].size() == 100 && m[2].size() == 100 && m[3].size() == 3 + 300 - 95 - 97 - 97);
    // 4-byte id: header 1 + 4, first message also a 2-byte total
    m = DvcClient::data_messages(0x10000, big, 100);
    CHECK(m.size() == 4 && m[0].size() == 100 && m[0][0] == 0x26 && m[1].size() == 100 && m[1][0] == 0x32);
    CHECK(m.size() == 4 && m[3].size() == 5 + 300 - 93 - 95 - 95);
    // 4-byte total
    const Bytes huge(70000, 0x44);
    m = DvcClient::data_messages(1, huge, 1600);
    CHECK(!m.empty() && m[0][0] == 0x28 && m[0].size() == 1600);
}

static void test_reassembly_then_plain_data()
{
    Rec rec;
    DvcClient d = make(&rec);
    std::vector<Bytes> rep;
    CHECK(d.on_message(test::from_hex("50000200"), &rep));
    CHECK(d.on_message(test::from_hex("10 07 79657300"), &rep));
    CHECK(d.on_message(test::from_hex("20 07 04 0102"), &rep));
    CHECK(d.on_message(test::from_hex("30 07 0304"), &rep));
    // the reassembly is over: plain data is delivered as it comes
    CHECK(d.on_message(test::from_hex("30 07 0506"), &rep));
    CHECK(rec.data.size() == 2 && rec.data[1].second == test::from_hex("0506"));
}

int main()
{
    test_caps_and_create();
    test_data_reassembly();
    test_data_messages_split();
    test_message_kinds();
    test_reassembly_edges();
    test_data_messages_sizes();
    test_split_exact_sizes();
    test_reassembly_then_plain_data();
    return test::result();
}
