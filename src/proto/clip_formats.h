// SPDX-License-Identifier: GPL-3.0-or-later
// Clipboard data of [MS-RDPECLIP] and its conversions to and from what
// desktops use (UTF-8 text, HTML, PNG, file lists).
//
// Everything here reads data from the network: every parser takes any
// bytes, checks every length and offset, and refuses rather than guesses.
// Sizes are bounded (kMaxClipBytes, kMaxImagePixels, kMaxClipFiles); file
// names from the other side are reduced to safe relative paths
// (clip_safe_relative_path) before anything touches the file system.
//
// The same file is in unreal-rdp (src/clip) and unreal-rdp-client
// (src/proto); keep them equal but for the namespace.
#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace urdpc {

// Standard clipboard formats (Windows CF_*), as on the wire
enum : uint32_t {
    kCfText = 1,
    kCfBitmap = 2,
    kCfOemText = 7,
    kCfDib = 8,
    kCfUnicodeText = 13,
    kCfLocale = 16,
    kCfDibV5 = 17,
};

// Registered formats, by name (their ids are the sender's choice)
inline constexpr std::string_view kClipHtmlName = "HTML Format";
inline constexpr std::string_view kClipPngName = "PNG";
inline constexpr std::string_view kClipRtfName = "Rich Text Format";
inline constexpr std::string_view kClipFileGroupName = "FileGroupDescriptorW";
inline constexpr std::string_view kClipFileContentsName = "FileContents";

// Bounds for data from the other side
inline constexpr size_t kMaxClipBytes = 256u << 20;       // one format's data
inline constexpr uint64_t kMaxImagePixels = 64ull << 20;  // 8192 x 8192 and the like
inline constexpr uint32_t kMaxImageSide = 32768;
inline constexpr size_t kMaxClipFiles = 100000;

// What a clipboard holds, as desktops see it
enum class ClipKind { Text, Html, Rtf, Image, Files };
const char* clip_kind_name(ClipKind k);

// --- text ---
// UTF-8 to CF_UNICODETEXT: UTF-16LE with CRLF line ends and a final NUL.
// Invalid UTF-8 becomes U+FFFD.
std::vector<uint8_t> clip_utf8_to_unicode_text(std::string_view utf8);
// CF_UNICODETEXT to UTF-8, up to the first NUL, CRLF to LF. Unpaired
// surrogates become U+FFFD; an odd last byte is dropped.
std::string clip_unicode_text_to_utf8(const uint8_t* data, size_t size);
// CF_TEXT / CF_OEMTEXT (single byte): ASCII kept, other bytes as Latin-1
// (the sender's code page is not known), up to the first NUL, CRLF to LF.
std::string clip_ansi_text_to_utf8(const uint8_t* data, size_t size);
// Any UTF-8 made valid (invalid sequences to U+FFFD), NULs removed.
std::string clip_valid_utf8(std::string_view s);

// --- HTML ("HTML Format", CF_HTML) ---
// A fragment (or document) to CF_HTML: the header with byte offsets, then
// the HTML with the fragment marked.
std::string clip_html_to_cf_html(std::string_view html);
// CF_HTML to HTML: the marked fragment (whole document if there is no
// fragment), checked against the data; nullopt if the header is bad.
std::optional<std::string> clip_cf_html_to_html(const uint8_t* data, size_t size);

// --- images ---
struct ClipImage
{
    uint32_t width = 0;
    uint32_t height = 0;
    std::vector<uint8_t> rgba;  // top-down rows, not premultiplied
};
// CF_DIB / CF_DIBV5 (BITMAPINFOHEADER, V4 or V5 and the pixels): 1, 4, 8,
// 16, 24, 32 bits; BI_RGB, BI_BITFIELDS, BI_ALPHABITFIELDS. Alpha only
// where the header has an alpha mask.
std::optional<ClipImage> clip_dib_decode(const uint8_t* data, size_t size);
// CF_DIB: BITMAPINFOHEADER, 24 bits, bottom-up, alpha composed onto white
std::vector<uint8_t> clip_dib_encode(const ClipImage& img);
// CF_DIBV5: BITMAPV5HEADER, 32 bits with an alpha mask, sRGB, bottom-up
std::vector<uint8_t> clip_dibv5_encode(const ClipImage& img);
// PNG, JPEG, GIF (first frame), BMP files
std::optional<ClipImage> clip_image_file_decode(const uint8_t* data, size_t size);
std::vector<uint8_t> clip_png_encode(const ClipImage& img);

// --- files (FileGroupDescriptorW and the contents asked for by index) ---
struct ClipFile
{
    std::string path;  // relative, '/' between components (clip_safe_relative_path)
    bool directory = false;
    uint64_t size = 0;
    bool has_size = false;
    uint64_t write_time = 0;  // FILETIME (100 ns since 1601), 0: unknown
};
std::optional<std::vector<uint8_t>> clip_file_group_encode(const std::vector<ClipFile>& files);
// Entries with unsafe names are refused (nullopt for the whole list).
std::optional<std::vector<ClipFile>> clip_file_group_decode(const uint8_t* data, size_t size);
// A name from the other side ('\' or '/' between components) as a safe
// relative path: no empty, "." or ".." components, no drive or root, no
// control characters, ':' or NUL; at most 255 bytes per component and
// 4096 in all. nullopt if unsafe.
std::optional<std::string> clip_safe_relative_path(std::string_view name);

// FILETIME and Unix seconds
uint64_t clip_unix_to_filetime(int64_t unix_seconds);
int64_t clip_filetime_to_unix(uint64_t filetime);

// --- URI lists (text/uri-list, x-special/gnome-copied-files) ---
// Local paths of the file:// URIs (other hosts and schemes skipped);
// comments and an action line ("copy", "cut") skipped.
std::vector<std::string> clip_parse_uri_list(std::string_view list);
std::string clip_file_uri(std::string_view absolute_path);
std::string clip_uri_list(const std::vector<std::string>& absolute_paths);
std::string clip_gnome_copied_files(const std::vector<std::string>& absolute_paths);

}  // namespace urdpc
