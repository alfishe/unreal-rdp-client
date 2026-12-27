// SPDX-License-Identifier: GPL-3.0-or-later
// The presenter on SDL's renderer: available everywhere, but without the
// display's refresh times, present-at-a-time or screen times (the caller
// paces it by a timer).
#include <cstdio>

#include "app/picture_texture.h"
#include "app/presenter.h"
#include "app/texture_cache.h"

namespace urdpc {

namespace {

class SdlPresenter final : public Presenter
{
public:
    explicit SdlPresenter(SDL_Renderer* r) : renderer_(r) {}

    ~SdlPresenter() override
    {
        shown_.clear();
        textures_.reset();  // before the renderer they belong to
        SDL_DestroyRenderer(renderer_);
    }

    std::string describe() const override
    {
        int vsync = 0;
        SDL_GetRenderVSync(renderer_, &vsync);
        return std::string("sdl ") + SDL_GetRendererName(renderer_) + ", vsync " + (vsync ? "on" : "off");
    }

#ifndef __APPLE__
    // the CPU combiner's pictures (Kind::Rgb); on macOS the GPU's are
    // CVPixelBuffers this presenter does not take
    bool shows_rgb() const override { return true; }
#endif

    std::string stats_text() const override
    {
        return "textures " + std::to_string(textures_->created()) + "/" + std::to_string(textures_->size());
    }

    void set_desktop(uint32_t width, uint32_t height, Fit fit) override
    {
        // SDL scales the desktop to the window on the GPU and maps input
        // back; at 1:1 it is an identity transform
        width_ = static_cast<int>(width), height_ = static_cast<int>(height), fit_ = fit;
        apply_fit();
    }

    bool present(const std::vector<Layer>& layers, uint64_t, int64_t, const std::string& snapshot) override
    {
        SDL_SetRenderDrawColor(renderer_, 0, 0, 0, 255);
        SDL_RenderClear(renderer_);
        if (fit_ == Fit::Whole)
            apply_fit();  // the window may be smaller than the desktop now, or no longer
        std::vector<Shown> now;
        for (const auto& l : layers) {
            const TextureCache::Key key{l.picture.surface, l.picture.width, l.picture.height};
            auto* t = static_cast<SDL_Texture*>(
                textures_->get(key, [&]() -> void* { return picture_texture(renderer_, l.picture); }));
            if (t && !picture_update(t, l.picture))
                t = nullptr;
            if (!t) {
                if (!texture_error_) {
                    texture_error_ = true;
                    std::fprintf(stderr, "urdpc: texture: %s\n", SDL_GetError());
                }
                continue;
            }
            const SDL_FRect src{0, 0, static_cast<float>(l.src_width), static_cast<float>(l.src_height)};
            const SDL_FRect dst{static_cast<float>(l.x), static_cast<float>(l.y), static_cast<float>(l.width),
                                static_cast<float>(l.height)};
            // the texture may show at another scale next time. SDL filters the
            // planes of video: the nearest pixel's chroma is not interpolated
            SDL_SetTextureScaleMode(t, scale_mode(l));
            SDL_RenderTexture(renderer_, t, &src, &dst);
            now.push_back({l.picture, t});
        }
        if (!snapshot.empty())
            save_snapshot(snapshot);
        run_window_changes();  // right before the picture, the best SDL's renderer offers
        SDL_RenderPresent(renderer_);
        run_late_window_changes();
        textures_->presented();
        // the GPU may still read the previous pictures: they go back to the
        // decoder one present later
        shown_ = std::move(now);
        return true;
    }

    void window_to_desktop(float wx, float wy, float* x, float* y) const override
    {
        SDL_RenderCoordinatesFromWindow(renderer_, wx, wy, x, y);
    }

    void desktop_to_window(float x, float y, float* wx, float* wy) const override
    {
        SDL_RenderCoordinatesToWindow(renderer_, x, y, wx, wy);
    }

    float desktop_scale() const override
    {
        float sx = 1, sy = 1;
        SDL_GetRenderScale(renderer_, &sx, &sy);
        return sx;
    }

private:
    void apply_fit()
    {
        SDL_RendererLogicalPresentation m = SDL_LOGICAL_PRESENTATION_LETTERBOX;
        int w = 0, h = 0;
        if (fit_ == Fit::Stretch)
            m = SDL_LOGICAL_PRESENTATION_STRETCH;
        else if (fit_ == Fit::Whole && SDL_GetRenderOutputSize(renderer_, &w, &h) && w >= width_ && h >= height_)
            m = SDL_LOGICAL_PRESENTATION_INTEGER_SCALE;  // SDL's cuts a desktop larger than the window
        if (m == shown_as_ && width_ == shown_w_ && height_ == shown_h_)
            return;
        shown_as_ = m, shown_w_ = width_, shown_h_ = height_;
        SDL_SetRenderLogicalPresentation(renderer_, width_, height_, m);
    }

    SDL_ScaleMode scale_mode(const Layer& l) const
    {
        float sx = 1, sy = 1;
        SDL_FRect r{};
        if (SDL_GetRenderLogicalPresentationRect(renderer_, &r) && width_ > 0 && height_ > 0)
            sx = r.w / static_cast<float>(width_), sy = r.h / static_cast<float>(height_);
        sx *= static_cast<float>(l.width) / static_cast<float>(std::max(1u, l.src_width));
        sy *= static_cast<float>(l.height) / static_cast<float>(std::max(1u, l.src_height));
        // one filter for both axes here: not where one is made smaller
        const float least = std::min(sx, sy), most = std::max(sx, sy);
        if (least < 1 - 1e-4f || filter_steepness(l.filter, most) <= 1)
            return SDL_SCALEMODE_LINEAR;
        return l.filter == ScaleFilter::Sharp ? SDL_SCALEMODE_PIXELART : SDL_SCALEMODE_NEAREST;
    }

    int width_ = 0, height_ = 0;
    Fit fit_ = Fit::Letterbox;
    SDL_RendererLogicalPresentation shown_as_ = SDL_LOGICAL_PRESENTATION_DISABLED;
    int shown_w_ = 0, shown_h_ = 0;

    struct Shown
    {
        DecodedPicture picture;
        SDL_Texture* texture;
    };

    void save_snapshot(const std::string& file)
    {
        // what the renderer drew, in window pixels, before presenting
        SDL_Surface* s = SDL_RenderReadPixels(renderer_, nullptr);
        if (s && SDL_SaveBMP(s, file.c_str()))
            std::fprintf(stderr, "urdpc: snapshot %s %dx%d\n", file.c_str(), s->w, s->h);
        else
            std::fprintf(stderr, "urdpc: snapshot failed: %s\n", SDL_GetError());
        SDL_DestroySurface(s);
    }

    SDL_Renderer* renderer_;
    std::vector<Shown> shown_;
    // decoder pools are a few surfaces per band; idle ones go after 32
    // presents (a texture keeps its surface alive: one a pool freed after a
    // burst goes with it, soon)
    std::unique_ptr<TextureCache> textures_ =
        std::make_unique<TextureCache>(32, 32, [](void* t) { SDL_DestroyTexture(static_cast<SDL_Texture*>(t)); });
    bool texture_error_ = false;
};

}  // namespace

std::unique_ptr<Presenter> make_sdl_presenter(SDL_Window* window, bool vsync, std::string* err)
{
    SDL_Renderer* r = SDL_CreateRenderer(window, nullptr);
    if (!r) {
        *err = std::string("SDL_CreateRenderer: ") + SDL_GetError();
        return nullptr;
    }
    if (!SDL_SetRenderVSync(r, vsync ? 1 : 0))
        std::fprintf(stderr, "urdpc: vsync: %s\n", SDL_GetError());
    return std::make_unique<SdlPresenter>(r);
}

}  // namespace urdpc
