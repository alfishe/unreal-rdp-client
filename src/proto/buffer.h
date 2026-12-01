// SPDX-License-Identifier: GPL-3.0-or-later
// Byte buffers for wire formats.
//
// Reader never throws and never reads out of bounds: a read past the end
// returns zero and puts the reader into the failed state, which sticks.
// Parsers read everything they need and check ok() once at the end, so
// malformed input costs no more code paths than well-formed input.
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <string>
#include <vector>

namespace urdpc {

using Bytes = std::vector<uint8_t>;
using ByteView = std::span<const uint8_t>;

class Reader
{
public:
    Reader() = default;
    explicit Reader(ByteView data) : p_(data.data()), n_(data.size()) {}
    Reader(const uint8_t* p, size_t n) : p_(p), n_(n) {}

    bool ok() const { return ok_; }
    void fail() { ok_ = false; }
    size_t remaining() const { return ok_ ? n_ - pos_ : 0; }
    size_t pos() const { return pos_; }
    bool empty() const { return remaining() == 0; }
    // True if n more bytes are available; fails the reader otherwise.
    bool need(size_t n)
    {
        if (!ok_ || n > n_ - pos_) {
            ok_ = false;
            return false;
        }
        return true;
    }

    uint8_t u8()
    {
        if (!need(1))
            return 0;
        return p_[pos_++];
    }
    uint16_t u16le()
    {
        if (!need(2))
            return 0;
        const uint16_t v = static_cast<uint16_t>(p_[pos_] | p_[pos_ + 1] << 8);
        pos_ += 2;
        return v;
    }
    uint16_t u16be()
    {
        if (!need(2))
            return 0;
        const uint16_t v = static_cast<uint16_t>(p_[pos_] << 8 | p_[pos_ + 1]);
        pos_ += 2;
        return v;
    }
    uint32_t u32le()
    {
        if (!need(4))
            return 0;
        const uint32_t v = static_cast<uint32_t>(p_[pos_]) | static_cast<uint32_t>(p_[pos_ + 1]) << 8 |
                           static_cast<uint32_t>(p_[pos_ + 2]) << 16 |
                           static_cast<uint32_t>(p_[pos_ + 3]) << 24;
        pos_ += 4;
        return v;
    }
    uint32_t u32be()
    {
        if (!need(4))
            return 0;
        const uint32_t v = static_cast<uint32_t>(p_[pos_]) << 24 |
                           static_cast<uint32_t>(p_[pos_ + 1]) << 16 |
                           static_cast<uint32_t>(p_[pos_ + 2]) << 8 | static_cast<uint32_t>(p_[pos_ + 3]);
        pos_ += 4;
        return v;
    }
    int32_t i32le() { return static_cast<int32_t>(u32le()); }
    void skip(size_t n)
    {
        if (need(n))
            pos_ += n;
    }
    // A view of the next n bytes, consumed. Empty on failure.
    ByteView bytes(size_t n)
    {
        if (!need(n))
            return {};
        ByteView v(p_ + pos_, n);
        pos_ += n;
        return v;
    }
    ByteView rest() { return bytes(remaining()); }
    // A reader over the next n bytes, consumed from this one.
    Reader sub(size_t n)
    {
        if (!need(n)) {
            Reader r;
            r.ok_ = false;
            return r;
        }
        Reader r(p_ + pos_, n);
        pos_ += n;
        return r;
    }

private:
    const uint8_t* p_ = nullptr;
    size_t n_ = 0;
    size_t pos_ = 0;
    bool ok_ = true;
};

class Writer
{
public:
    Writer() = default;
    explicit Writer(size_t reserve) { b_.reserve(reserve); }

    void u8(uint8_t v) { b_.push_back(v); }
    void u16le(uint16_t v)
    {
        b_.push_back(static_cast<uint8_t>(v));
        b_.push_back(static_cast<uint8_t>(v >> 8));
    }
    void u16be(uint16_t v)
    {
        b_.push_back(static_cast<uint8_t>(v >> 8));
        b_.push_back(static_cast<uint8_t>(v));
    }
    void u32le(uint32_t v)
    {
        for (int i = 0; i < 4; i++)
            b_.push_back(static_cast<uint8_t>(v >> (8 * i)));
    }
    void u32be(uint32_t v)
    {
        for (int i = 3; i >= 0; i--)
            b_.push_back(static_cast<uint8_t>(v >> (8 * i)));
    }
    void bytes(ByteView v) { b_.insert(b_.end(), v.begin(), v.end()); }
    void bytes(const void* p, size_t n)
    {
        const auto* c = static_cast<const uint8_t*>(p);
        b_.insert(b_.end(), c, c + n);
    }
    void zeros(size_t n) { b_.insert(b_.end(), n, 0); }
    // UTF-16LE of an ASCII/UTF-8 string, code points above U+FFFF replaced.
    void utf16(const std::string& s, bool terminate);
    // Exactly `chars` UTF-16 code units: truncated (keeping a terminator)
    // or zero padded.
    void utf16_fixed(const std::string& s, size_t chars);

    size_t size() const { return b_.size(); }
    void put_u16le(size_t at, uint16_t v)
    {
        b_[at] = static_cast<uint8_t>(v);
        b_[at + 1] = static_cast<uint8_t>(v >> 8);
    }
    void put_u16be(size_t at, uint16_t v)
    {
        b_[at] = static_cast<uint8_t>(v >> 8);
        b_[at + 1] = static_cast<uint8_t>(v);
    }
    void put_u32le(size_t at, uint32_t v)
    {
        for (int i = 0; i < 4; i++)
            b_[at + i] = static_cast<uint8_t>(v >> (8 * i));
    }
    const Bytes& data() const { return b_; }
    Bytes take() { return std::move(b_); }

private:
    Bytes b_;
};

// UTF-8 to UTF-16 code units; invalid sequences become U+FFFD.
std::u16string utf8_to_utf16(const std::string& s);

}  // namespace urdpc
