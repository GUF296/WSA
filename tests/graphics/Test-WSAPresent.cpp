// SPDX-License-Identifier: BSD-2-Clause-Patent
// Diagnostic only. Select the target Vulkan ICD in the calling process.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#define VK_NO_PROTOTYPES
#define VK_USE_PLATFORM_WIN32_KHR
#include <windows.h>
#include <d3d11_4.h>
#include <dxgi1_6.h>
#include <dcomp.h>
#include <dwmapi.h>
#include <Presentation.h>
#include <vulkan/vulkan.h>
#include <cstdio>
#include <cstring>
#include <vector>
#include <algorithm>
#include <set>
#include "Test-WSARenderer.h"
template<class T> class ComPtr {
    T* p = nullptr;
public:
    ComPtr() = default;
    ComPtr(const ComPtr&) = delete;
    ~ComPtr() { if (p) p->Release(); }
    T** operator&() { return &p; }
    T* operator->() const { return p; }
    T* Get() const { return p; }
    template<class U> HRESULT As(U** out) { return p->QueryInterface(IID_PPV_ARGS(out)); }
};

#define HR(call) do { HRESULT h_ = (call); if (FAILED(h_)) { \
    printf("FAIL %s hr=%08lx\n", #call, h_); return 2; } } while (0)
#define VK(call) do { VkResult v_ = (call); if (v_ != VK_SUCCESS) { \
    printf("FAIL %s vk=%d\n", #call, v_); return 3; } } while (0)
#define IP(f) auto f = reinterpret_cast<PFN_##f>(get(instance, #f)); if (!f) { puts("missing " #f); return 4; }
#define DP(f) auto f = reinterpret_cast<PFN_##f>(vkGetDeviceProcAddr(device, #f)); if (!f) { puts("missing " #f); return 4; }

struct Handle {
    HANDLE value = nullptr;
    ~Handle() { if (value) CloseHandle(value); }
};
struct Slot {
    ComPtr<ID3D11Texture2D> texture;
    ComPtr<IPresentationBuffer> presentation;
    Handle available, shared;
    VkImage ownerImage = VK_NULL_HANDLE;
    VkDeviceMemory ownerMemory = VK_NULL_HANDLE;
    VkImage image = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
};
int main(int argc, char** argv) {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    setvbuf(stdout, nullptr, _IONBF, 0);
    ComPtr<ID3D11Device> d3d;
    HR(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                         nullptr, 0, D3D11_SDK_VERSION, &d3d, nullptr, nullptr));
    ComPtr<IDXGIDevice> dx;
    ComPtr<IDXGIAdapter> adapter;
    HR(d3d.As(&dx));
    HR(dx->GetAdapter(&adapter));
    DXGI_ADAPTER_DESC adapterDesc{};
    HR(adapter->GetDesc(&adapterDesc));
    printf("DXGI %ls\n", adapterDesc.Description);
    ComPtr<IPresentationFactory> factory;
    HR(CreatePresentationFactory(d3d.Get(), IID_PPV_ARGS(&factory)));
    printf("Presentation supported=%d independentFlip=%d\n", factory->IsPresentationSupported(),
           factory->IsPresentationSupportedWithIndependentFlip());
    if (!factory->IsPresentationSupported()) return 5;
    ComPtr<IPresentationManager> manager;
    HR(factory->CreatePresentationManager(&manager));
    const unsigned w = argc > 1 ? atoi(argv[1]) : 480, h = argc > 2 ? atoi(argv[2]) : 320;
    if (w < 64 || h < 64 || w > 4096 || h > 4096) return 1;
    const unsigned count = argc > 3 ? atoi(argv[3]) : 2;
    if (count != 2 && count != 3) return 1;
    wchar_t dll[MAX_PATH]{};
    DWORD chars = GetEnvironmentVariableW(L"WSA_TEST_RENDERER",dll,ARRAYSIZE(dll));
    if (chars >= ARRAYSIZE(dll)) return 1;
    RendererImages renderer;
    std::vector<Slot> slots(count);
    ComPtr<ID3D11Device1> d3d1;
    HR(d3d.As(&d3d1));
    auto loader = LoadLibraryExW(L"vulkan-1.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!loader) return 4;
    auto get = reinterpret_cast<PFN_vkGetInstanceProcAddr>(GetProcAddress(loader, "vkGetInstanceProcAddr"));
    if (!get) return 4;
    VkInstance instance{};
    IP(vkCreateInstance);
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.pApplicationName = "WSA shared display test"; app.apiVersion = VK_API_VERSION_1_1;
    VkInstanceCreateInfo instanceInfo{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    instanceInfo.pApplicationInfo = &app;
    VK(vkCreateInstance(&instanceInfo, nullptr, &instance));
    IP(vkGetDeviceProcAddr); IP(vkEnumeratePhysicalDevices); IP(vkGetPhysicalDeviceProperties2);
    IP(vkGetPhysicalDeviceQueueFamilyProperties); IP(vkGetPhysicalDeviceImageFormatProperties2);
    IP(vkCreateDevice); IP(vkDestroyInstance);
    uint32_t n = 0;
    VK(vkEnumeratePhysicalDevices(instance, &n, nullptr));
    std::vector<VkPhysicalDevice> devices(n);
    VK(vkEnumeratePhysicalDevices(instance, &n, devices.data()));
    VkPhysicalDevice gpu{};
    for (auto candidate : devices) {
        VkPhysicalDeviceIDProperties id{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES};
        VkPhysicalDeviceProperties2 props{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &id};
        vkGetPhysicalDeviceProperties2(candidate, &props);
        printf("Vulkan %s LUID valid=%u\n", props.properties.deviceName, id.deviceLUIDValid);
        if (id.deviceLUIDValid && !memcmp(id.deviceLUID, &adapterDesc.AdapterLuid, VK_LUID_SIZE)) {
            gpu = candidate;
            break;
        }
    }
    if (!gpu) { puts("No matching adapter"); return 5; }
    constexpr auto kind = VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D12_RESOURCE_BIT;
    const bool rgba = argc > 4 && !strcmp(argv[4], "rgba");
    const auto format = rgba ? VK_FORMAT_R8G8B8A8_UNORM : VK_FORMAT_B8G8R8A8_UNORM;
    constexpr VkImageUsageFlags usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
        VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    VkPhysicalDeviceExternalImageFormatInfo externalQuery{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO};
    externalQuery.handleType = kind;
    VkPhysicalDeviceImageFormatInfo2 q{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2, &externalQuery};
    q.format = format; q.type = VK_IMAGE_TYPE_2D; q.tiling = VK_IMAGE_TILING_OPTIMAL; q.usage = usage;
    VkExternalImageFormatProperties externalProps{VK_STRUCTURE_TYPE_EXTERNAL_IMAGE_FORMAT_PROPERTIES};
    VkImageFormatProperties2 props{VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2, &externalProps};
    VK(vkGetPhysicalDeviceImageFormatProperties2(gpu, &q, &props));
    const auto features = externalProps.externalMemoryProperties.externalMemoryFeatures;
    printf("%s external flags=0x%x compatible=0x%x\n", rgba ? "RGBA" : "BGRA", features,
           externalProps.externalMemoryProperties.compatibleHandleTypes);
    if (!(externalProps.externalMemoryProperties.compatibleHandleTypes & VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT))
        return 5;
    externalQuery.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT;
    VK(vkGetPhysicalDeviceImageFormatProperties2(gpu, &q, &props));
    const auto opaque = externalProps.externalMemoryProperties;
    const auto need = VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT | VK_EXTERNAL_MEMORY_FEATURE_EXPORTABLE_BIT;
    if ((opaque.externalMemoryFeatures & need) != need || !(opaque.compatibleHandleTypes & kind)) return 5;
    if (!(features & VK_EXTERNAL_MEMORY_FEATURE_EXPORTABLE_BIT)) { puts("not exportable"); return 5; }
    vkGetPhysicalDeviceQueueFamilyProperties(gpu, &n, nullptr);
    std::vector<VkQueueFamilyProperties> families(n);
    vkGetPhysicalDeviceQueueFamilyProperties(gpu, &n, families.data());
    uint32_t family = 0;
    while (family < n && !(families[family].queueFlags & VK_QUEUE_GRAPHICS_BIT)) ++family;
    if (family == n) return 5;
    float priority = 1;
    VkDeviceQueueCreateInfo queueInfo{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    queueInfo.queueFamilyIndex = family; queueInfo.queueCount = 1; queueInfo.pQueuePriorities = &priority;
    const char* ext = VK_KHR_EXTERNAL_MEMORY_WIN32_EXTENSION_NAME;
    VkDeviceCreateInfo config{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    config.queueCreateInfoCount = 1; config.pQueueCreateInfos = &queueInfo;
    config.enabledExtensionCount = 1; config.ppEnabledExtensionNames = &ext;
    VkDevice owner{};
    VK(vkCreateDevice(gpu, &config, nullptr, &owner));
    VkDevice device{};
    VK(vkCreateDevice(gpu, &config, nullptr, &device));
    IP(vkCreateImage); IP(vkGetMemoryWin32HandleKHR); IP(vkGetImageMemoryRequirements);
    IP(vkAllocateMemory); IP(vkBindImageMemory); DP(vkGetDeviceQueue);
    IP(vkDestroyImage); IP(vkFreeMemory); IP(vkDestroyDevice);
    VkQueue queue{};
    vkGetDeviceQueue(device, family, 0, &queue);
    if (chars && (!rgba || !renderer.start(dll))) { puts("renderer init failed or format not RGBA"); return 11; }
    for (auto& s : slots) {
        VkExternalMemoryImageCreateInfo extInfo{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO};
        extInfo.handleTypes = kind | VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT;
        VkImageCreateInfo img{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, &extInfo};
        img.imageType = q.type; img.format = format; img.extent = {w,h,1};
        img.mipLevels = img.arrayLayers = 1; img.samples = VK_SAMPLE_COUNT_1_BIT;
        img.tiling = q.tiling; img.usage = usage; img.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        Handle opaqueHandle;
        VkMemoryAllocateInfo alloc{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        VkMemoryDedicatedAllocateInfo dedicated{VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO};
        if (renderer.running) {
            GfxstreamDisplayResource shared{};
            if (!renderer.allocate(w,h,shared)) return 11;
            opaqueHandle.value = shared.opaque;
            s.shared.value = shared.display;
            if (!shared.display || !shared.opaque || shared.width != w || shared.height != h ||
                shared.format != format || shared.memoryType >= 32 ||
                !(shared.usage & VK_IMAGE_USAGE_TRANSFER_DST_BIT)) return 11;
            img.flags = shared.imageFlags;
            img.usage = shared.usage;
            alloc.allocationSize = shared.allocationSize;
            alloc.memoryTypeIndex = shared.memoryType;
        } else {
            VK(vkCreateImage(owner, &img, nullptr, &s.ownerImage));
            VkMemoryRequirements req{};
            vkGetImageMemoryRequirements(owner, s.ownerImage, &req);
            uint32_t bits = req.memoryTypeBits;
            if (!bits) return 5;
            dedicated.image = s.ownerImage;
            VkExportMemoryAllocateInfo exporter{VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO,&dedicated};
            exporter.handleTypes = kind | VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT;
            alloc.pNext = &exporter;
            alloc.allocationSize = req.size;
            while (!(bits & (1u << alloc.memoryTypeIndex))) ++alloc.memoryTypeIndex;
            printf("export size=%llu types=0x%x index=%u\n", req.size, bits, alloc.memoryTypeIndex);
            VK(vkAllocateMemory(owner, &alloc, nullptr, &s.ownerMemory));
            VK(vkBindImageMemory(owner, s.ownerImage, s.ownerMemory, 0));
            VkMemoryGetWin32HandleInfoKHR getHandle{VK_STRUCTURE_TYPE_MEMORY_GET_WIN32_HANDLE_INFO_KHR};
            getHandle.handleType = kind; getHandle.memory = s.ownerMemory;
            VK(vkGetMemoryWin32HandleKHR(owner, &getHandle, &s.shared.value));
            getHandle.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT;
            VK(vkGetMemoryWin32HandleKHR(owner, &getHandle, &opaqueHandle.value));
        }
        extInfo.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT;
        VK(vkCreateImage(device, &img, nullptr, &s.image));
        VkMemoryRequirements consumerReq{};
        vkGetImageMemoryRequirements(device, s.image, &consumerReq);
        if (!(consumerReq.memoryTypeBits & (1u << alloc.memoryTypeIndex)) ||
            consumerReq.size != alloc.allocationSize) return 5;
        dedicated.image = s.image;
        VkImportMemoryWin32HandleInfoKHR importer{VK_STRUCTURE_TYPE_IMPORT_MEMORY_WIN32_HANDLE_INFO_KHR,&dedicated};
        importer.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT;
        importer.handle = opaqueHandle.value;
        alloc.pNext = &importer;
        VK(vkAllocateMemory(device, &alloc, nullptr, &s.memory));
        VK(vkBindImageMemory(device, s.image, s.memory, 0));
        HR(d3d1->OpenSharedResource1(s.shared.value, IID_PPV_ARGS(&s.texture)));
        HR(manager->AddBufferFromResource(s.texture.Get(), &s.presentation));
        HR(s.presentation->GetAvailableEvent(&s.available.value));
    }
    if (!renderer.running) printf("dual-exported %u Vulkan images and bound on second VkDevice\n",count);

    ComPtr<IDCompositionDevice> composition;
    HR(DCompositionCreateDevice(dx.Get(), IID_PPV_ARGS(&composition)));
    Handle handle;
    HR(DCompositionCreateSurfaceHandle(COMPOSITIONOBJECT_ALL_ACCESS, nullptr, &handle.value));
    ComPtr<IPresentationSurface> surface;
    HR(manager->CreatePresentationSurface(handle.value, &surface));
    HR(surface->SetAlphaMode(DXGI_ALPHA_MODE_IGNORE));
    HR(surface->SetColorSpace(DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709));
    ComPtr<IUnknown> content;
    HR(composition->CreateSurfaceFromHandle(handle.value, &content));
    ComPtr<IDCompositionVisual> visual;
    HR(composition->CreateVisual(&visual));
    HR(visual->SetContent(content.Get()));
    const int cw = argc > 5 ? atoi(argv[5]) : (w > 480 ? 480 : int(w));
    const int ch = argc > 6 ? atoi(argv[6]) : (h > 320 ? 320 : int(h));
    if (cw < 64 || ch < 64 || cw > GetSystemMetrics(SM_CXSCREEN) || ch > GetSystemMetrics(SM_CYSCREEN))
        return 1;
    WNDCLASSW wc{};
    wc.hInstance = GetModuleHandleW(nullptr); wc.lpfnWndProc = DefWindowProcW;
    wc.lpszClassName = L"WsaTestWindow";
    if (!RegisterClassW(&wc)) return 6;
    HWND window = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_NOREDIRECTIONBITMAP,
        wc.lpszClassName, L"WSA shared image test", WS_POPUP, (GetSystemMetrics(SM_CXSCREEN)-cw)/2, (GetSystemMetrics(SM_CYSCREEN)-ch)/2, cw, ch, nullptr, nullptr, wc.hInstance, nullptr);
    if (!window) return 6;
    ComPtr<IDCompositionTarget> target;
    HR(composition->CreateTargetForHwnd(window, TRUE, &target));
    HR(target->SetRoot(visual.Get()));
    HR(composition->Commit());
    HR(composition->WaitForCommitCompletion());
    RECT rect{0,0,LONG(w),LONG(h)};
    HR(surface->SetSourceRect(&rect));
    const float scale = (std::min)(float(cw)/w, float(ch)/h);
    PresentationTransform transform{scale,0.f,0.f,scale,(cw-w*scale)*.5f,(ch-h*scale)*.5f};
    HR(surface->SetTransform(&transform));
    ShowWindow(window, SW_SHOWNOACTIVATE);
    UpdateWindow(window);


    DP(vkCreateCommandPool); DP(vkAllocateCommandBuffers); DP(vkBeginCommandBuffer);
    DP(vkCmdPipelineBarrier); DP(vkCmdClearColorImage); DP(vkEndCommandBuffer);
    DP(vkCreateFence); DP(vkQueueSubmit); DP(vkWaitForFences); DP(vkResetFences);
    DP(vkResetCommandBuffer); DP(vkDestroyCommandPool); DP(vkDestroyFence);
    VkCommandPoolCreateInfo poolInfo{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    poolInfo.queueFamilyIndex = family; poolInfo.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    VkCommandPool pool{};
    VK(vkCreateCommandPool(device, &poolInfo, nullptr, &pool));
    VkCommandBufferAllocateInfo allocate{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    allocate.commandPool = pool; allocate.commandBufferCount = 1;
    VkCommandBuffer cmd{};
    VK(vkAllocateCommandBuffers(device, &allocate, &cmd));
    VkFenceCreateInfo fenceInfo{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VkFence fence{};
    VK(vkCreateFence(device, &fenceInfo, nullptr, &fence));
    VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT,0,1,0,1};
    LARGE_INTEGER frequency{},start{},end{};
    QueryPerformanceFrequency(&frequency);
    unsigned verified = 0, compositionFrames = 0, displayInstances = 0, crossAdapterCopies = 0;
    Handle statistics;
    HR(manager->GetPresentStatisticsAvailableEvent(&statistics.value));
    HR(manager->EnablePresentStatisticsKind(PresentStatisticsKind_CompositionFrame, TRUE));
    HR(manager->EnablePresentStatisticsKind(PresentStatisticsKind_PresentStatus, TRUE));
    HR(manager->EnablePresentStatisticsKind(PresentStatisticsKind_IndependentFlipFrame, TRUE));
    surface->SetTag(1);
    unsigned queued = 0, skipped = 0, independent = 0;
    ComPtr<ID3D11DeviceContext> d3dContext;
    d3d->GetImmediateContext(&d3dContext);
    D3D11_TEXTURE2D_DESC probeDesc{};
    slots[0].texture->GetDesc(&probeDesc);
    printf("shared format=%u misc=0x%x\n", probeDesc.Format, probeDesc.MiscFlags);
    probeDesc.Width = probeDesc.Height = 1; probeDesc.MiscFlags = 0;
    probeDesc.Usage = D3D11_USAGE_STAGING; probeDesc.BindFlags = 0;
    probeDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ComPtr<ID3D11Texture2D> pixel;
    HR(d3d->CreateTexture2D(&probeDesc, nullptr, &pixel));
    // Verify only our own two warmup colors, outside the timed loop.
    const unsigned seeded = renderer.running ? count : 0;
    const unsigned warmup = seeded + count, measured = 240;
    UINT64 firstMeasured = 0;
    for (unsigned frame = 0; frame < warmup + measured; ++frame) {
        MSG msg{};
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) DispatchMessageW(&msg);
        if (frame == warmup) {
            firstMeasured = manager->GetNextPresentId();
            QueryPerformanceCounter(&start);
        }
        auto& s = slots[frame % count];
        if (WaitForSingleObject(s.available.value, 2500) != WAIT_OBJECT_0) {
            printf("buffer unavailable at %u\n",frame); return 7;
        }
        const bool blue = frame != seeded + 1;
        if (frame >= seeded) {
            VK(vkResetCommandBuffer(cmd, 0));
            VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
            begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
            VK(vkBeginCommandBuffer(cmd, &begin));
            VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
            b.image = s.image; b.subresourceRange = range;
            b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_EXTERNAL; b.dstQueueFamilyIndex = family;
            if (frame < count) b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            b.oldLayout = frame < count ? VK_IMAGE_LAYOUT_UNDEFINED : VK_IMAGE_LAYOUT_GENERAL;
            b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            b.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                0, 0,nullptr, 0,nullptr, 1,&b);

            VkClearColorValue color = {{blue ? .125f : .75f, .375f, blue ? .75f : .125f, 1.f}};
            if (frame >= warmup) color.float32[1] += (frame-warmup) / 640.f;
            vkCmdClearColorImage(cmd, s.image, b.newLayout, &color, 1, &range);
            b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            b.oldLayout = b.newLayout; b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
            b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT; b.dstAccessMask = 0;
            vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                                0, 0,nullptr, 0,nullptr, 1,&b);
            b.oldLayout = b.newLayout;
            b.srcQueueFamilyIndex = family; b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_EXTERNAL;
            vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                                0, 0,nullptr, 0,nullptr, 1,&b);
            VK(vkEndCommandBuffer(cmd));
            VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
            submit.commandBufferCount = 1; submit.pCommandBuffers = &cmd;
            VK(vkQueueSubmit(queue, 1, &submit, fence));
            VK(vkWaitForFences(device, 1, &fence, VK_TRUE, 2500000000ull));
            VK(vkResetFences(device, 1, &fence));
        }
        if (frame < 2 || (frame >= seeded && frame < seeded + 2)) {
            // Validate a single texel through the other API before handing it to DWM.
            // No staging resources, copies or readbacks are used by measured frames.
            D3D11_BOX region{w/2,h/2,0,w/2+1,h/2+1,1};
            d3dContext->CopySubresourceRegion(pixel.Get(),0,0,0,0,s.texture.Get(),0,&region);
            D3D11_MAPPED_SUBRESOURCE sample{};
            HR(d3dContext->Map(pixel.Get(),0,D3D11_MAP_READ,0,&sample));
            auto p = static_cast<const BYTE*>(sample.pData);
            printf("D3D11 %s %u,%u,%u,%u\n", rgba ? "RGBA" : "BGRA", p[0], p[1], p[2], p[3]);
            if (frame < seeded) {
                uint32_t pixelValue = 0;
                memcpy(&pixelValue, p, sizeof(pixelValue));
                if (pixelValue == RendererImages::color(frame)) ++verified;
            } else if (abs(p[rgba ? 0 : 2] - (blue ? 32 : 191)) <= 1 &&
                abs(p[1] - 96) <= 1 && abs(p[rgba ? 2 : 0] - (blue ? 191 : 32)) <= 1 && p[3] == 255) ++verified;
            d3dContext->Unmap(pixel.Get(),0);
        }
        HR(surface->SetBuffer(s.presentation.Get()));
        HR(manager->Present());
        if (frame < warmup) { HR(DwmFlush()); HR(DwmFlush()); }
    }
    QueryPerformanceCounter(&end);
    HR(DwmFlush()); HR(DwmFlush());
    std::set<UINT64> displayed;
    for (unsigned i = 0; i < 4096; i++) {
        if (WaitForSingleObject(statistics.value, i ? 0 : 300) != WAIT_OBJECT_0) break;
        ComPtr<IPresentStatistics> stats;
        HR(manager->GetNextPresentStatistics(&stats));
        if (!stats.Get()) break;
        if (stats->GetPresentId() < firstMeasured || stats->GetPresentId() >= firstMeasured + measured) continue;
        if (stats->GetKind() == PresentStatisticsKind_PresentStatus) {
            ComPtr<IPresentStatusPresentStatistics> status;
            HR(stats.As(&status));
            queued += status->GetPresentStatus() == PresentStatus_Queued;
            skipped += status->GetPresentStatus() == PresentStatus_Skipped;
            continue;
        }
        if (stats->GetKind() == PresentStatisticsKind_IndependentFlipFrame) {
            ++independent;
            displayed.insert(stats->GetPresentId());
            continue;
        }
        if (stats->GetKind() != PresentStatisticsKind_CompositionFrame) continue;
        ComPtr<ICompositionFramePresentStatistics> frameStats;
        HR(stats.As(&frameStats));
        ++compositionFrames;
        UINT num = 0;
        const CompositionFrameDisplayInstance* instances = nullptr;
        frameStats->GetDisplayInstanceArray(&num, &instances);
        if (num) displayed.insert(stats->GetPresentId());
        displayInstances += num;
        for (unsigned j=0;j<num;j++) crossAdapterCopies += !!instances[j].requiredCrossAdapterCopy;
    }
    printf("queued=%u skipped=%u independent=%u\n",queued,skipped,independent);
    printf("unique display ids=%zu window=%dx%d rate=%.2f/s\n", displayed.size(),cw,ch,
           double(displayed.size())*frequency.QuadPart/(end.QuadPart-start.QuadPart));
    printf("composition stats=%u displayInstances=%u crossAdapterCopies=%u\n",
           compositionFrames,displayInstances,crossAdapterCopies);
    unsigned expected = renderer.running ? 4 : 2;
    printf("submitted=%u size=%ux%u presents/s=%.2f verified=%u/%u\n", measured, w, h,
           double(measured)*frequency.QuadPart/(end.QuadPart-start.QuadPart),verified,expected);
    HR(visual->SetContent(nullptr));
    HR(composition->Commit());
    HR(composition->WaitForCommitCompletion());
    DestroyWindow(window);
    vkDestroyFence(device, fence, nullptr);
    vkDestroyCommandPool(device, pool, nullptr);
    for (auto& s : slots) {
        vkDestroyImage(device, s.image, nullptr);
        vkFreeMemory(device, s.memory, nullptr);
        vkDestroyImage(owner, s.ownerImage, nullptr);
        vkFreeMemory(owner, s.ownerMemory, nullptr);
    }
    vkDestroyDevice(device, nullptr);
    vkDestroyDevice(owner, nullptr);
    vkDestroyInstance(instance, nullptr);
    if (verified != expected || !queued) return 8;
    if (!displayInstances && !independent) {
        puts("PARTIAL: cross-API pixels and queued presents verified, scanout unconfirmed");
        return 9;
    }
    return crossAdapterCopies ? 10 : 0;
}
