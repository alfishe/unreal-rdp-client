// SPDX-License-Identifier: GPL-3.0-or-later
// The system clipboard through SDL's (Linux and other systems without a
// bridge of their own: Wayland's data device, X11's CLIPBOARD selection).
//
// The server's clipboard is offered as MIME types with a callback
// (SDL_SetClipboardData): nothing crosses the network until something
// pastes; then SDL calls the callback on the main thread, which asks
// ClipSync, which waits for the server (bounded). Files go as text/uri-list
// and x-special/gnome-copied-files (what GNOME's file manager pastes), the
// first one asked for downloads them all.
//
// Changes: SDL tells of the clipboard taken by another application with
// SDL_EVENT_CLIPBOARD_UPDATE (owner false); an event watch counts them, our
// own offers count themselves (no echo).
//
// Reads go to the main thread (SDL_RunOnMainThread): SDL's X11 clipboard
// pumps the display's events while it waits (at most 1 s, Wayland 5 s), which
// only the main thread may do.
#include <SDL3/SDL.h>

#include <atomic>
#include <cstdio>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include "app/system_clipboard.h"
#include "proto/clip_formats.h"

namespace urdpc {
namespace {

constexpr const char* kTextMimes[] = {"text/plain;charset=utf-8", "UTF8_STRING", "text/plain", "STRING", "TEXT"};
constexpr const char* kHtmlMime = "text/html";
constexpr const char* kRtfMimes[] = {"text/rtf", "application/rtf"};
constexpr const char* kPngMime = "image/png";
// other images are read and turned into PNG
constexpr const char* kImageMimes[] = {"image/jpeg", "image/bmp", "image/gif", "image/tiff", "image/webp"};
constexpr const char* kUriListMime = "text/uri-list";
constexpr const char* kGnomeFilesMime = "x-special/gnome-copied-files";

class SdlClipboard;

// One offer of the server's clipboard: SDL owns it from SDL_SetClipboardData
// on and lets it go (cleanup) when the clipboard changes.
struct Offer
{
    SdlClipboard* owner = nullptr;  // null once the clipboard object is gone
    ClipProvider* provider = nullptr;
    std::map<std::string, std::string> served;  // what the callback handed out, by MIME type
    std::optional<std::vector<std::string>> files;
    uint64_t files_failed_ms = 0;
};

bool has(const char* mime) { return SDL_HasClipboardData(mime); }

std::optional<std::string> get(const char* mime)
{
    size_t n = 0;
    void* d = SDL_GetClipboardData(mime, &n);
    if (!d)
        return std::nullopt;
    std::string s(static_cast<const char*>(d), n);
    SDL_free(d);
    if (s.size() > kMaxClipBytes)
        return std::nullopt;
    return s;
}

// Firefox and others may hand HTML over as UTF-16 with a byte order mark
std::string html_text(const std::string& s)
{
    if (s.size() >= 2 && static_cast<uint8_t>(s[0]) == 0xff && static_cast<uint8_t>(s[1]) == 0xfe)
        return clip_unicode_text_to_utf8(reinterpret_cast<const uint8_t*>(s.data()) + 2, s.size() - 2);
    return clip_valid_utf8(s);
}

// runs fn on the main thread and waits for it (while the main thread
// handles events)
void on_main(const std::function<void()>& fn)
{
    if (SDL_IsMainThread()) {
        fn();
        return;
    }
    SDL_RunOnMainThread([](void* p) { (*static_cast<const std::function<void()>*>(p))(); },
                        const_cast<std::function<void()>*>(&fn), true);
}

class SdlClipboard final : public LocalClipboard
{
public:
    SdlClipboard() { SDL_AddEventWatch(&SdlClipboard::watch, this); }

    ~SdlClipboard() override
    {
        SDL_RemoveEventWatch(&SdlClipboard::watch, this);
        if (offer_) {
            // the system may still hold the offer: it answers nothing from now on
            offer_->owner = nullptr;
            offer_->provider = nullptr;
        }
    }

    uint64_t change_count() override { return foreign_.load() + own_; }

    std::vector<ClipKind> kinds() override
    {
        std::vector<ClipKind> k;
        on_main([&] {
            const bool files = has(kUriListMime) || has(kGnomeFilesMime);
            if (files)
                k.push_back(ClipKind::Files);
            // a file's icon is no image of what was copied
            if (!files && any_image())
                k.push_back(ClipKind::Image);
            if (has(kHtmlMime))
                k.push_back(ClipKind::Html);
            if (first_of(kRtfMimes))
                k.push_back(ClipKind::Rtf);
            if (first_of(kTextMimes))
                k.push_back(ClipKind::Text);
        });
        return k;
    }

    std::optional<ClipData> read(ClipKind kind) override
    {
        std::optional<ClipData> out;
        on_main([&] { out = read_here(kind); });
        return out;
    }

    std::vector<std::string> file_paths() override
    {
        std::vector<std::string> out;
        on_main([&] {
            if (auto s = get(kUriListMime))
                out = clip_parse_uri_list(*s);
            else if (auto g = get(kGnomeFilesMime))
                out = clip_parse_uri_list(*g);
        });
        return out;
    }

    uint64_t offer(const std::vector<ClipKind>& kinds, size_t, ClipProvider* provider) override
    {
        std::vector<const char*> mimes;
        for (ClipKind k : kinds) {
            switch (k) {
            case ClipKind::Text:
                mimes.insert(mimes.end(), std::begin(kTextMimes), std::end(kTextMimes));
                break;
            case ClipKind::Html: mimes.push_back(kHtmlMime); break;
            case ClipKind::Rtf: mimes.insert(mimes.end(), std::begin(kRtfMimes), std::end(kRtfMimes)); break;
            case ClipKind::Image: mimes.push_back(kPngMime); break;
            case ClipKind::Files:
                mimes.push_back(kUriListMime);
                mimes.push_back(kGnomeFilesMime);
                break;
            }
        }
        on_main([&] {
            detach();
            own_++;
            if (mimes.empty()) {
                SDL_ClearClipboardData();
                return;
            }
            auto* o = new Offer;
            o->owner = this;
            o->provider = provider;
            offer_ = o;
            if (!SDL_SetClipboardData(&SdlClipboard::provide, &SdlClipboard::cleanup, o, mimes.data(), mimes.size()))
                std::fprintf(stderr, "urdpc: clipboard: cannot offer the server's: %s\n", SDL_GetError());
        });
        return change_count();
    }

    uint64_t clear() override
    {
        on_main([&] {
            detach();
            own_++;
            SDL_ClearClipboardData();
        });
        return change_count();
    }

private:
    static bool SDLCALL watch(void* self, SDL_Event* e)
    {
        if (e->type == SDL_EVENT_CLIPBOARD_UPDATE && !e->clipboard.owner)
            static_cast<SdlClipboard*>(self)->foreign_++;
        return true;
    }

    // the callback: on the main thread, when something pastes
    static const void* SDLCALL provide(void* user, const char* mime, size_t* size)
    {
        auto* o = static_cast<Offer*>(user);
        *size = 0;
        if (!o->provider || !mime)
            return nullptr;
        std::string data;
        const std::string m = mime;
        if (m == kUriListMime || m == kGnomeFilesMime) {
            if (!o->files) {
                // one paste asks for both: a failure is not tried again at once
                if (o->files_failed_ms && SDL_GetTicks() - o->files_failed_ms < 5000)
                    return nullptr;
                o->files = o->provider->fetch_files();
                if (!o->files) {
                    o->files_failed_ms = SDL_GetTicks();
                    return nullptr;
                }
            }
            data = m == kUriListMime ? clip_uri_list(*o->files) : clip_gnome_copied_files(*o->files);
        } else {
            ClipKind kind = ClipKind::Text;
            if (m == kHtmlMime)
                kind = ClipKind::Html;
            else if (m == kRtfMimes[0] || m == kRtfMimes[1])
                kind = ClipKind::Rtf;
            else if (m == kPngMime)
                kind = ClipKind::Image;
            const std::optional<ClipData> d = o->provider->fetch(kind);
            if (!d)
                return nullptr;
            if (kind == ClipKind::Text || kind == ClipKind::Html)
                data = d->text;
            else
                data.assign(d->bytes.begin(), d->bytes.end());
        }
        // kept until the next call for this type, or the offer's end
        std::string& kept = o->served[m];
        kept = std::move(data);
        *size = kept.size();
        return kept.data();
    }

    static void SDLCALL cleanup(void* user)
    {
        auto* o = static_cast<Offer*>(user);
        if (o->owner && o->owner->offer_ == o)
            o->owner->offer_ = nullptr;
        delete o;
    }

    void detach()
    {
        if (offer_)
            offer_->provider = nullptr;
    }

    static const char* first_of(const auto& mimes)
    {
        for (const char* m : mimes)
            if (has(m))
                return m;
        return nullptr;
    }

    static bool any_image() { return has(kPngMime) || first_of(kImageMimes); }

    static std::optional<ClipData> read_here(ClipKind kind)
    {
        ClipData d;
        d.kind = kind;
        switch (kind) {
        case ClipKind::Text: {
            const char* m = first_of(kTextMimes);
            auto s = m ? get(m) : std::nullopt;
            if (!s)
                return std::nullopt;
            d.text = clip_valid_utf8(*s);
            return d;
        }
        case ClipKind::Html: {
            auto s = get(kHtmlMime);
            if (!s)
                return std::nullopt;
            d.text = html_text(*s);
            return d;
        }
        case ClipKind::Rtf: {
            const char* m = first_of(kRtfMimes);
            auto s = m ? get(m) : std::nullopt;
            if (!s)
                return std::nullopt;
            d.bytes.assign(s->begin(), s->end());
            return d;
        }
        case ClipKind::Image: {
            if (auto png = has(kPngMime) ? get(kPngMime) : std::nullopt; png && !png->empty()) {
                d.bytes.assign(png->begin(), png->end());
                return d;
            }
            const char* m = first_of(kImageMimes);
            auto s = m ? get(m) : std::nullopt;
            if (!s)
                return std::nullopt;
            const auto img = clip_image_file_decode(reinterpret_cast<const uint8_t*>(s->data()), s->size());
            if (!img)
                return std::nullopt;
            d.bytes = clip_png_encode(*img);
            if (d.bytes.empty() || d.bytes.size() > kMaxClipBytes)
                return std::nullopt;
            return d;
        }
        case ClipKind::Files: return std::nullopt;
        }
        return std::nullopt;
    }

    std::atomic<uint64_t> foreign_{0};
    uint64_t own_ = 0;
    Offer* offer_ = nullptr;  // the current one, while SDL holds it
};

}  // namespace

std::unique_ptr<LocalClipboard> make_sdl_clipboard()
{
    if (!SDL_WasInit(SDL_INIT_VIDEO))
        return nullptr;
    return std::make_unique<SdlClipboard>();
}

#if !defined(_WIN32)
std::unique_ptr<LocalClipboard> make_system_clipboard(const std::string&)
{
    return make_sdl_clipboard();
}
#endif

}  // namespace urdpc
