// SPDX-License-Identifier: BSD-2-Clause-Patent
// Optional, user-session display helper. It owns only D3D/DComp objects and
// never opens the Android disk or a privileged device.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <d3d11_4.h>
#include <dxgi1_6.h>
#include <dcomp.h>
#include <Presentation.h>
#include <unordered_map>
#include <memory>
#include "gfxstream/display-resource-win32.h"

template<class T> class ComPtr {
    T* p = nullptr;
public:
    ~ComPtr() { if (p) p->Release(); }
    T* Get() const { return p; }
    T* operator->() const { return p; }
    T** operator&() { return &p; }
    void Reset() { if (p) p->Release(); p=nullptr; }
    template<class U> HRESULT As(ComPtr<U>* out) { return p->QueryInterface(IID_PPV_ARGS(out)); }
    template<class U> HRESULT As(U** out) { return p->QueryInterface(IID_PPV_ARGS(out)); }
    ComPtr() = default;
    ComPtr(const ComPtr&) = delete;
    ComPtr& operator=(const ComPtr&) = delete;
};

struct Slot {
    ComPtr<ID3D11Texture2D> texture;
    ComPtr<IPresentationBuffer> buffer;
    HANDLE available = nullptr;
    ~Slot() { if (available) CloseHandle(available); }
};

struct Display {
    bool com = false;
    ComPtr<ID3D11Device> device;
    ComPtr<IDXGIDevice> dxgi;
    ComPtr<IDCompositionDevice> composition;
    ComPtr<IDCompositionTarget> target;
    ComPtr<IDCompositionVisual> visual;
    ComPtr<IPresentationFactory> factory;
    ComPtr<IPresentationManager> manager;
    ComPtr<IPresentationSurface> surface;
    HANDLE compositionHandle = nullptr;
    std::unordered_map<uint32_t, std::unique_ptr<Slot>> slots;
    Display() : com(SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED))) {}
    ~Display() {
        slots.clear();
        if (compositionHandle) CloseHandle(compositionHandle);
        if (com) CoUninitialize();
    }
};

template<class T> static void Release(T*& p) { if (p) { p->Release(); p=nullptr; } }

extern "C" __declspec(dllexport) void* wsa_display_create(HWND hwnd) {
    if (!IsWindow(hwnd)) return nullptr;
    auto d = std::make_unique<Display>();
    D3D_FEATURE_LEVEL level{};
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
        D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0, D3D11_SDK_VERSION,
        &d->device, &level, nullptr))) return nullptr;
    if (FAILED(d->device.As(&d->dxgi)) ||
        FAILED(CreatePresentationFactory(d->device.Get(), IID_PPV_ARGS(&d->factory))) ||
        !d->factory->IsPresentationSupported() ||
        FAILED(d->factory->CreatePresentationManager(&d->manager)) ||
        FAILED(DCompositionCreateDevice(d->dxgi.Get(), IID_PPV_ARGS(&d->composition))) ||
        FAILED(DCompositionCreateSurfaceHandle(COMPOSITIONOBJECT_ALL_ACCESS, nullptr,
                                               &d->compositionHandle)) ||
        FAILED(d->manager->CreatePresentationSurface(d->compositionHandle, &d->surface)) ||
        FAILED(d->surface->SetAlphaMode(DXGI_ALPHA_MODE_IGNORE)) ||
        FAILED(d->surface->SetColorSpace(DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709)) ||
        FAILED(d->composition->CreateVisual(&d->visual))) return nullptr;
    ComPtr<IUnknown> content;
    if (FAILED(d->composition->CreateSurfaceFromHandle(d->compositionHandle, &content)) ||
        FAILED(d->visual->SetContent(content.Get())) ||
        FAILED(d->composition->CreateTargetForHwnd(hwnd, TRUE, &d->target)) ||
        FAILED(d->target->SetRoot(d->visual.Get())) ||
        FAILED(d->composition->Commit()) ||
        FAILED(d->composition->WaitForCommitCompletion())) return nullptr;
    return d.release();
}

extern "C" __declspec(dllexport) int wsa_display_import(void* handle, uint32_t id,
                                                        const GfxstreamDisplayResource* resource) {
    auto* d = static_cast<Display*>(handle);
    if (!d || !resource || resource->size != sizeof(*resource) || !resource->display ||
        resource->width == 0 || resource->height == 0) return -1;
    auto slot = std::make_unique<Slot>();
    ComPtr<ID3D11Device1> device1;
    if (FAILED(d->device.As(&device1)) ||
        FAILED(device1->OpenSharedResource1(resource->display, IID_PPV_ARGS(&slot->texture)))) {
        if (resource->display) CloseHandle(static_cast<HANDLE>(resource->display));
        if (resource->opaque) CloseHandle(static_cast<HANDLE>(resource->opaque));
        return -2;
    }
    if (resource->display) CloseHandle(static_cast<HANDLE>(resource->display));
    if (resource->opaque) CloseHandle(static_cast<HANDLE>(resource->opaque));
    if (FAILED(d->manager->AddBufferFromResource(slot->texture.Get(), &slot->buffer)) ||
        FAILED(slot->buffer->GetAvailableEvent(&slot->available))) return -3;
    d->slots[id] = std::move(slot);
    return 0;
}

extern "C" __declspec(dllexport) int wsa_display_present(void* handle, uint32_t id,
                                                         uint32_t width, uint32_t height) {
    auto* d = static_cast<Display*>(handle);
    if (!d) return -1;
    auto it = d->slots.find(id);
    if (it == d->slots.end()) return -2;
    Slot* slot = it->second.get();
    if (WaitForSingleObject(slot->available, 1000) != WAIT_OBJECT_0) return -3;
    RECT source{0,0,static_cast<LONG>(width),static_cast<LONG>(height)};
    if (FAILED(d->surface->SetSourceRect(&source)) ||
        FAILED(d->surface->SetBuffer(slot->buffer.Get())) ||
        FAILED(d->manager->Present())) return -4;
    return 0;
}

extern "C" __declspec(dllexport) void wsa_display_remove(void* handle, uint32_t id) {
    auto* d = static_cast<Display*>(handle);
    if (d) d->slots.erase(id);
}

extern "C" __declspec(dllexport) void wsa_display_destroy(void* handle) {
    auto* d = static_cast<Display*>(handle);
    delete d;
}
