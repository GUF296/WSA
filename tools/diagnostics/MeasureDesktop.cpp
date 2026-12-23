// SPDX-License-Identifier: BSD-2-Clause-Patent
// Build in a native MSVC environment:
// cl /nologo /EHsc /O2 /std:c++17 MeasureDesktop.cpp d3d11.lib dxgi.lib user32.lib
// Only timing, counters and comparison results are saved. No image or hash is written.
#include <windows.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <wrl/client.h>

#include <cstdint>
#include <initializer_list>
#include <cstdio>
#include <cwchar>

using Microsoft::WRL::ComPtr;

static int ReportError(const char* operation, HRESULT result) {
    std::fprintf(stderr, "%s failed (0x%08lx)\n", operation, static_cast<unsigned long>(result));
    return 1;
}

static HRESULT FindMonitorOutput(HMONITOR monitor, ComPtr<IDXGIAdapter1>& adapter,
                                 ComPtr<IDXGIOutput1>& output) {
    ComPtr<IDXGIFactory1> factory;
    HRESULT result = CreateDXGIFactory1(IID_PPV_ARGS(&factory));
    if (FAILED(result)) return result;
    for (UINT index = 0; SUCCEEDED(factory->EnumAdapters1(index, adapter.ReleaseAndGetAddressOf())); ++index) {
        ComPtr<IDXGIOutput> candidate;
        for (UINT i = 0; SUCCEEDED(adapter->EnumOutputs(i, candidate.ReleaseAndGetAddressOf())); ++i) {
            DXGI_OUTPUT_DESC desc{};
            if (SUCCEEDED(candidate->GetDesc(&desc)) && desc.Monitor == monitor)
                return candidate.As(&output);
        }
    }
    return DXGI_ERROR_NOT_FOUND;
}

static bool ClientRegion(HWND window, const RECT& monitor, D3D11_BOX& region) {
    RECT client{};
    POINT origin{};
    if (!GetClientRect(window, &client) || !ClientToScreen(window, &origin)) return false;
    OffsetRect(&client, origin.x, origin.y);
    const LONG width = client.right - client.left;
    const LONG height = client.bottom - client.top;
    if (width < 96 || height < 120 || client.left < monitor.left || client.top < monitor.top ||
        client.right > monitor.right || client.bottom > monitor.bottom) return false;
    // Sample the document body, away from the title bar, caret and scroll bar.
    // The benchmark document uses short left-aligned lines. At 1294 px
    // and wider, sampling one third of the way across can hit blank paper.
    // Include the varying line numbers in the Markor document. Its body text
    // otherwise repeats at a fixed vertical interval.
    const LONG left = client.left - monitor.left + (width > 432 ? 64 : (width - 96) / 3);
    const LONG top = client.top - monitor.top + height / 4;
    region = {static_cast<UINT>(left), static_cast<UINT>(top), 0,
              static_cast<UINT>(left + 96), static_cast<UINT>(top + height / 2), 1};
    return true;
}

static uint64_t PixelHash(const D3D11_MAPPED_SUBRESOURCE& data, UINT width, UINT height, bool& detail) {
    uint64_t hash = 14695981039346656037ULL;
    const auto* bytes = static_cast<const uint8_t*>(data.pData);
    const uint32_t firstPixel = *reinterpret_cast<const uint32_t*>(bytes) & 0x00ffffff;
    uint32_t difference = 0;
    for (UINT y = 0; y < height; ++y) {
        const auto* row = reinterpret_cast<const uint32_t*>(bytes + y * data.RowPitch);
        for (UINT x = 0; x < width; ++x) {
            hash ^= row[x] & 0x00ffffff;
            difference |= (row[x] & 0x00ffffff) ^ firstPixel;
            hash *= 1099511628211ULL;
        }
    }
    detail = difference != 0;
    return hash;
}

int wmain(int argc, wchar_t** argv) {
    if (argc != 3) {
        std::fputs("Usage: MeasureDesktop <client-window-hex-handle> <seconds>\n", stderr);
        return 2;
    }
    SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    HWND window = reinterpret_cast<HWND>(std::wcstoull(argv[1], nullptr, 16));
    unsigned long seconds = std::wcstoul(argv[2], nullptr, 10);
    HWND root = GetAncestor(window, GA_ROOT);
    if (!IsWindowVisible(window) || IsIconic(root) || seconds < 1 || seconds > 120)
        return ReportError("Validate visible window and measurement duration", E_INVALIDARG);

    ComPtr<IDXGIAdapter1> adapter;
    ComPtr<IDXGIOutput1> output;
    HRESULT result = FindMonitorOutput(MonitorFromWindow(window, MONITOR_DEFAULTTONULL), adapter, output);
    if (FAILED(result)) return ReportError("Find desktop adapter and output", result);
    DXGI_OUTPUT_DESC out{};
    result = output->GetDesc(&out);
    if (FAILED(result)) return ReportError("Query desktop output", result);
    if (out.Rotation != DXGI_MODE_ROTATION_IDENTITY)
        return ReportError("Use an unrotated output for this measurement", E_NOTIMPL);

    D3D11_BOX region{};
    if (!ClientRegion(window, out.DesktopCoordinates, region))
        return ReportError("Locate document area on the desktop", E_INVALIDARG);

    auto sampleVisible = [&] {
        if (!IsWindowVisible(window) || IsIconic(root)) return false;
        for (const auto row : {region.top, (region.top + region.bottom) / 2, region.bottom - 1}) {
            POINT sample{out.DesktopCoordinates.left + static_cast<LONG>((region.left + region.right) / 2),
                         out.DesktopCoordinates.top + static_cast<LONG>(row)};
            if (GetAncestor(WindowFromPoint(sample), GA_ROOT) != root) return false;
        }
        return true;
    };

    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    result = D3D11CreateDevice(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, nullptr, 0,
                               D3D11_SDK_VERSION, &device, nullptr, &context);
    if (FAILED(result)) return ReportError("Create D3D11 device", result);
    ComPtr<IDXGIOutputDuplication> duplication;
    result = output->DuplicateOutput(device.Get(), &duplication);
    if (FAILED(result)) return ReportError("Duplicate the desktop output", result);

    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = region.right - region.left;
    desc.Height = region.bottom - region.top;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_STAGING;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ComPtr<ID3D11Texture2D> scratch;
    result = device->CreateTexture2D(&desc, nullptr, &scratch);
    if (FAILED(result)) return ReportError("Allocate the sample texture", result);

    LARGE_INTEGER frequency{}, start{}, now{};
    QueryPerformanceFrequency(&frequency);
    QueryPerformanceCounter(&start);
    std::puts("seconds,changed,accumulated,foreground,visible,detail,fresh8");
    uint64_t previous = 0;
    uint64_t history[8] = {};
    unsigned filled = 0, cursor = 0;
    bool first = true;
    do {
        DXGI_OUTDUPL_FRAME_INFO frame{};
        ComPtr<IDXGIResource> desktop;
        result = duplication->AcquireNextFrame(70, &frame, &desktop);
        if (SUCCEEDED(result)) {
            if (frame.LastPresentTime.QuadPart >= start.QuadPart) {
                ComPtr<ID3D11Texture2D> texture;
                result = desktop.As(&texture);
                if (SUCCEEDED(result)) {
                    context->CopySubresourceRegion(scratch.Get(), 0, 0, 0, 0, texture.Get(), 0, &region);
                    D3D11_MAPPED_SUBRESOURCE pixels{};
                    result = context->Map(scratch.Get(), 0, D3D11_MAP_READ, 0, &pixels);
                    if (SUCCEEDED(result)) {
                        bool detail = false;
                        uint64_t hash = PixelHash(pixels, desc.Width, desc.Height, detail);
                        context->Unmap(scratch.Get(), 0);
                        bool changed = !first && hash != previous;
                        // Merely alternating two stale BufferQueue images also
                        // counts as change. Keep a separate conservative measure
                        // for scroll tests. A reversal may revisit a real frame.
                        bool fresh = changed && detail;
                        for (unsigned i = 0; i < filled && fresh; ++i)
                            if (history[i] == hash) fresh = false;
                        history[cursor] = hash;
                        cursor = (cursor + 1) % 8;
                        if (filled < 8) ++filled;
                        previous = hash;
                        first = false;
                        double elapsed = static_cast<double>(frame.LastPresentTime.QuadPart - start.QuadPart) /
                                         frequency.QuadPart;
                        std::printf("%.6f,%d,%u,%d,%d,%d,%d\n", elapsed, changed, frame.AccumulatedFrames,
                                    GetForegroundWindow() == root, sampleVisible(), detail, fresh);
                    }
                }
            }
            HRESULT release = duplication->ReleaseFrame();
            if (FAILED(result)) return ReportError("Read desktop pixels", result);
            if (FAILED(release)) return ReportError("Release the desktop frame", release);
        } else if (result != DXGI_ERROR_WAIT_TIMEOUT) {
            return ReportError("Acquire a desktop frame", result);
        }
        D3D11_BOX current{};
        if (!ClientRegion(window, out.DesktopCoordinates, current) || current.left != region.left ||
            current.top != region.top || current.right != region.right || current.bottom != region.bottom)
            return ReportError("Keep the window stationary during capture", E_ABORT);
        QueryPerformanceCounter(&now);
    } while (now.QuadPart - start.QuadPart < seconds * frequency.QuadPart);
    return 0;
}
