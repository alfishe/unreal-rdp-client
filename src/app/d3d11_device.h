// SPDX-License-Identifier: GPL-3.0-or-later
// The Direct3D 11 device the hardware decoder and the presenter share on
// Windows (d3d11_device.cpp), and the pictures on it (Kind::D3D11): drawn
// by the presenter from the GPU, never copied through the CPU on the way.
//
// The device is made on the default adapter, with video support, and
// multithread protected: decoders on their threads and the presenter on the
// UI thread use its immediate context, D3D11 orders their work (a texture
// written by a copy and read by a draw later is read after the copy).
//
// A device can be lost: removed or reset by Windows (TDR: the GPU did not
// finish work in ~2 s and was reset; a driver update; the adapter gone).
// Every call on it fails from then on, nothing waits. Each user finds out
// for itself (lost()) and goes on with a new one: shared_device() makes a
// new device once the current one is lost. A lost device is never freed
// (its users hold it by pointer): a few objects per reset.
#pragma once

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
// windows.h first
#include <d3d11.h>
#include <wrl/client.h>

#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "present/picture.h"

namespace urdpc::d3d11 {

using Microsoft::WRL::ComPtr;

struct Device
{
    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    std::string adapter;
    mutable std::atomic<bool> test_lost{false};  // test_lose()
};

// The shared device (a new one once the current one is lost); null with
// *err where there is no hardware D3D11 device.
const Device* shared_device(std::string* err);

// Removed or reset by Windows (GetDeviceRemovedReason), or test_lose().
bool lost(const Device& d);
// Tests (URDPC_TEST_D3D11_LOST): `d` taken for lost, as after a reset.
void test_lose(const Device& d);
// Whether `texture` was made on `dev`: a picture of a lost device is not
// drawn or read with the new one.
bool made_on(ID3D11Texture2D* texture, ID3D11Device* dev);

// Whether decoders made from now on hand out pictures on the shared device
// (Kind::D3D11) rather than copies in memory: the D3D11 presenter wants them
// while it lives (it draws both kinds).
void set_gpu_pictures(bool on);
bool gpu_pictures();

// A picture's texture: NV12 (DXGI_FORMAT_NV12, the picture's size) or
// B8G8R8A8; back in its pool when the last holder lets go.
struct Picture
{
    ComPtr<ID3D11Texture2D> texture;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
};

// Textures of one size and format for pictures, reused as they come back.
class TexturePool : public std::enable_shared_from_this<TexturePool>
{
public:
    TexturePool(ComPtr<ID3D11Device> dev, DXGI_FORMAT format) : dev_(std::move(dev)), format_(format) {}
    // a texture of w x h (bindable as shader resource and render target
    // where the format allows), null on failure
    std::shared_ptr<Picture> take(uint32_t w, uint32_t h);

    // pictures kept for the next takes (tests)
    size_t free_count()
    {
        std::lock_guard lk(mx_);
        return free_.size();
    }

private:
    void give_back(Picture* p, uint32_t w, uint32_t h);
    ComPtr<ID3D11Device> dev_;
    DXGI_FORMAT format_;
    std::mutex mx_;
    uint32_t w_ = 0, h_ = 0;
    std::vector<std::unique_ptr<Picture>> free_;
    static constexpr size_t kKeepFree = 4;
};

// A D3D11 picture's pixels in memory: I420 (NV12 pictures; Kind::I420) or
// B G R A (Kind::Rgb), read back through a staging texture. Kind::None on
// failure. Every other picture as it is. For the CPU's AVC444 combine, the
// canvas and measurements; drawing takes the texture.
DecodedPicture in_memory(const DecodedPicture& p);

// Holds the shared device's immediate context while it lives: for a run of
// calls that set the pipeline's state and draw with it (the presenter's
// draw, the AVC444 pass), which another thread's calls must not come
// between. Single calls (copies, the decoders' video calls, readbacks) are
// safe without (the device is multithread protected). Recursive.
class ContextLock
{
public:
    explicit ContextLock(const Device& d);
    ~ContextLock();
    ContextLock(const ContextLock&) = delete;
    ContextLock& operator=(const ContextLock&) = delete;

private:
    ComPtr<IUnknown> mt_;  // the context's ID3D10Multithread
};

// HLSL compiled with d3dcompiler_47.dll (loaded at run time; part of
// Windows since 8.1); null with *err.
ComPtr<ID3DBlob> compile_shader(const char* source, size_t size, const char* entry, const char* target,
                                std::string* err);

}  // namespace urdpc::d3d11
