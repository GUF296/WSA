/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#define WIN32_LEAN_AND_MEAN
#define VK_USE_PLATFORM_WIN32_KHR
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <io.h>
#include <vulkan/vulkan_android.h>

static int failures;

#define log(...) fprintf(stderr, __VA_ARGS__)
#define INSTANCE(name) PFN_##name name = (PFN_##name)vkGetInstanceProcAddr(instance, #name)
#define DEVICE(name) PFN_##name name = (PFN_##name)vkGetDeviceProcAddr(device, #name)
#define OUTCOME(label, call) do { VkResult rc = (call); if (rc != VK_SUCCESS) { log("%s: %d\n", label, rc); return 1; } } while (0)

static const VkImageUsageFlags imageAccess = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
    VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;

static uint32_t memory_type(const VkPhysicalDeviceMemoryProperties *memory, uint32_t bits,
                            VkMemoryPropertyFlags flags)
{
    for (uint32_t i = 0; i < memory->memoryTypeCount; ++i) {
        if ((bits & (1u << i)) && (memory->memoryTypes[i].propertyFlags & flags) == flags)
            return i;
    }
    return UINT32_MAX;
}

static int readback(VkDevice device, PFN_vkGetDeviceProcAddr vkGetDeviceProcAddr,
                    const VkPhysicalDeviceMemoryProperties *memory, VkImage image,
                    uint32_t family, uint32_t width, uint32_t height)
{
    DEVICE(vkGetDeviceQueue);
    DEVICE(vkCreateBuffer);
    DEVICE(vkGetBufferMemoryRequirements);
    DEVICE(vkAllocateMemory);
    DEVICE(vkBindBufferMemory);
    DEVICE(vkCreateCommandPool);
    DEVICE(vkAllocateCommandBuffers);
    DEVICE(vkBeginCommandBuffer);
    DEVICE(vkCmdPipelineBarrier);
    DEVICE(vkCmdClearColorImage);
    DEVICE(vkCmdCopyImageToBuffer);
    DEVICE(vkEndCommandBuffer);
    DEVICE(vkQueueSubmit);
    DEVICE(vkQueueWaitIdle);
    DEVICE(vkMapMemory);
    DEVICE(vkUnmapMemory);
    DEVICE(vkDestroyCommandPool);
    DEVICE(vkDestroyBuffer);
    DEVICE(vkFreeMemory);

    VkQueue queue;
    vkGetDeviceQueue(device, family, 0, &queue);
    const VkDeviceSize bytes = (VkDeviceSize)width * height * 4;
    VkBufferCreateInfo target = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = bytes,
        .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT, .sharingMode = VK_SHARING_MODE_EXCLUSIVE};
    VkBuffer buffer;
    OUTCOME("vkCreateBuffer", vkCreateBuffer(device, &target, NULL, &buffer));
    VkMemoryRequirements req;
    vkGetBufferMemoryRequirements(device, buffer, &req);
    const uint32_t index = memory_type(memory, req.memoryTypeBits,
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    if (index == UINT32_MAX)
        return 1;
    VkMemoryAllocateInfo alloc = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = req.size, .memoryTypeIndex = index};
    VkDeviceMemory staging;
    OUTCOME("allocate staging", vkAllocateMemory(device, &alloc, NULL, &staging));
    OUTCOME("bind staging", vkBindBufferMemory(device, buffer, staging, 0));

    VkCommandPoolCreateInfo pool_info = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .queueFamilyIndex = family};
    VkCommandPool pool;
    OUTCOME("vkCreateCommandPool", vkCreateCommandPool(device, &pool_info, NULL, &pool));
    VkCommandBufferAllocateInfo commands = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = pool, .commandBufferCount = 1};
    VkCommandBuffer command;
    OUTCOME("vkAllocateCommandBuffers", vkAllocateCommandBuffers(device, &commands, &command));
    VkCommandBufferBeginInfo begin = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    OUTCOME("vkBeginCommandBuffer", vkBeginCommandBuffer(command, &begin));
    VkImageMemoryBarrier barrier = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
        .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .image = image,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
        0, 0, NULL, 0, NULL, 1, &barrier);
    const VkClearColorValue color = {.float32 = {0.25f, 0.5f, 0.75f, 1.0f}};
    vkCmdClearColorImage(command, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &color, 1, &barrier.subresourceRange);
    barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    barrier.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
        0, 0, NULL, 0, NULL, 1, &barrier);
    VkBufferImageCopy copy = {.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {width, height, 1}};
    vkCmdCopyImageToBuffer(command, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buffer, 1, &copy);
    const VkMemoryBarrier visible = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_HOST_READ_BIT};
    vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
        0, 1, &visible, 0, NULL, 0, NULL);
    OUTCOME("vkEndCommandBuffer", vkEndCommandBuffer(command));
    const VkSubmitInfo submit = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &command};
    OUTCOME("vkQueueSubmit", vkQueueSubmit(queue, 1, &submit, VK_NULL_HANDLE));
    OUTCOME("vkQueueWaitIdle", vkQueueWaitIdle(queue));

    void *mapped;
    OUTCOME("vkMapMemory", vkMapMemory(device, staging, 0, bytes, 0, &mapped));
    const uint8_t *pixel = mapped;
    const int matches = pixel[0] >= 63 && pixel[0] <= 64 && pixel[1] >= 127 && pixel[1] <= 128 &&
        pixel[2] >= 191 && pixel[2] <= 192 && pixel[3] == 255;
    log("GPU clear/readback %ux%u RGBA=%u,%u,%u,%u %s\n", width, height, pixel[0], pixel[1],
        pixel[2], pixel[3], matches ? "PASS" : "FAIL");
    vkUnmapMemory(device, staging);
    vkDestroyCommandPool(device, pool, NULL);
    vkDestroyBuffer(device, buffer, NULL);
    vkFreeMemory(device, staging, NULL);
    return !matches;
}

static int host_readback(VkDevice device, PFN_vkGetDeviceProcAddr vkGetDeviceProcAddr,
                         VkImage image, VkImageLayout layout, uint32_t width, uint32_t height)
{
    PFN_vkCopyImageToMemoryEXT copy_image =
        (PFN_vkCopyImageToMemoryEXT)vkGetDeviceProcAddr(device, "vkCopyImageToMemoryEXT");
    PFN_vkTransitionImageLayoutEXT transition =
        (PFN_vkTransitionImageLayoutEXT)vkGetDeviceProcAddr(device, "vkTransitionImageLayoutEXT");
    if (!copy_image || (layout != VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL && !transition)) {
        log("Host image copy readback skipped: entry point unavailable\n");
        return 1;
    }
    // A raw MEMCPY transfer has implementation-specific swizzling and size.
    // Only test a packed RGBA transfer and one with explicit row padding.
    const size_t bytes = ((size_t)width + 13) * height * 4 + 64;
    uint8_t *pixels = malloc(bytes);
    if (!pixels) return 1;
    if (layout != VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL && transition) {
        const VkHostImageLayoutTransitionInfo transition_info = {
            .sType = VK_STRUCTURE_TYPE_HOST_IMAGE_LAYOUT_TRANSITION_INFO,
            .image = image,
            .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            .newLayout = layout,
            .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
        };
        VkResult rc = transition(device, 1, &transition_info);
        log("Host transition transfer-src->%d rc=%d\n", layout, rc);
        if (rc != VK_SUCCESS) {
            free(pixels);
            return 1;
        }
    }
    int passed = 1;
    const uint32_t row_lengths[] = {0, width + 13};
    for (unsigned mode = 0; mode < ARRAYSIZE(row_lengths); ++mode) {
        memset(pixels, 0xa5, bytes);
        const VkImageToMemoryCopy region = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_TO_MEMORY_COPY,
            .pHostPointer = pixels,
            .memoryRowLength = row_lengths[mode],
            .memoryImageHeight = row_lengths[mode] ? height : 0,
            .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
            .imageOffset = {0, 0, 0},
            .imageExtent = {width, height, 1},
        };
        const VkCopyImageToMemoryInfo info = {
            .sType = VK_STRUCTURE_TYPE_COPY_IMAGE_TO_MEMORY_INFO,
            .flags = 0,
            .srcImage = image,
            .srcImageLayout = layout,
            .regionCount = 1,
            .pRegions = &region,
        };
        VkResult rc = copy_image(device, &info);
        const size_t stride = (row_lengths[mode] ? row_lengths[mode] : width) * 4ull;
        size_t mismatch = 0, overwritten = 0;
        if (rc == VK_SUCCESS) {
            for (uint32_t y = 0; y < height; ++y) {
                const uint8_t *row = pixels + stride * y;
                for (uint32_t x = 0; x < width; ++x) {
                    const uint8_t *p = row + x * 4;
                    mismatch += p[0] < 63 || p[0] > 64 || p[1] < 127 || p[1] > 128 ||
                                p[2] < 191 || p[2] > 192 || p[3] != 255;
                }
                for (size_t i = width * 4; i < stride; ++i) overwritten += row[i] != 0xa5;
            }
            for (size_t i = height * stride; i < bytes; ++i) overwritten += pixels[i] != 0xa5;
        }
        const int matches = rc == VK_SUCCESS && !mismatch && !overwritten;
        log("Host image copy readback %ux%u layout=%d mode=%u row=%u rc=%d RGBA=%u,%u,%u,%u badPixels=%zu paddingWrites=%zu %s\n",
            width, height, layout, mode, row_lengths[mode], rc,
            pixels[0], pixels[1], pixels[2], pixels[3], mismatch, overwritten, matches ? "PASS" : "FAIL");
        passed &= matches;
    }
    free(pixels);
    return passed ? 0 : 1;
}

static void inspect_image(VkDevice device, PFN_vkGetDeviceProcAddr vkGetDeviceProcAddr,
                          const VkPhysicalDeviceMemoryProperties *memory, const char *label,
                          VkExternalMemoryHandleTypeFlagBits handle, VkExternalMemoryFeatureFlags features,
                          VkImageTiling tiling, VkImageUsageFlags usage, uint32_t family, uint32_t width, uint32_t height,
                          VkBool32 host_copy_enabled, VkImageLayout host_src_layout)
{
    DEVICE(vkCreateImage);
    DEVICE(vkGetImageMemoryRequirements2);
    DEVICE(vkAllocateMemory);
    DEVICE(vkBindImageMemory);
    DEVICE(vkGetMemoryWin32HandleKHR);
    DEVICE(vkDestroyImage);
    DEVICE(vkFreeMemory);

    const VkExternalMemoryImageCreateInfo external = {
        .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO, .handleTypes = handle,
    };
    const VkImageCreateInfo image_info = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .pNext = handle ? &external : NULL,
        .imageType = VK_IMAGE_TYPE_2D, .format = VK_FORMAT_R8G8B8A8_UNORM, .extent = {width, height, 1},
        .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = tiling,
        .usage = usage, .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
    };
    VkImage image = VK_NULL_HANDLE;
    VkDeviceMemory allocation = VK_NULL_HANDLE;
    VkResult result = vkCreateImage(device, &image_info, NULL, &image);
    log("%s %ux%u create=%d", label, width, height, result);
    if (result != VK_SUCCESS) {
        log("\n");
        if (!handle) ++failures;
        return;
    }
    VkMemoryDedicatedRequirements dedicated_reqs = {.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_REQUIREMENTS};
    VkMemoryRequirements2 requirements = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2, .pNext = &dedicated_reqs,
    };
    const VkImageMemoryRequirementsInfo2 query = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_REQUIREMENTS_INFO_2, .image = image};
    vkGetImageMemoryRequirements2(device, &query, &requirements);
    const VkMemoryRequirements req = requirements.memoryRequirements;
    uint32_t index = memory_type(memory, req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    log(" mask=0x%x bytes=%llu alignment=%llu device_local=%u dedicated=%u/%u",
        req.memoryTypeBits, (unsigned long long)req.size, (unsigned long long)req.alignment,
        index, dedicated_reqs.requiresDedicatedAllocation, dedicated_reqs.prefersDedicatedAllocation);
    if (index != UINT32_MAX && (!handle || (features & VK_EXTERNAL_MEMORY_FEATURE_EXPORTABLE_BIT))) {
        const VkMemoryDedicatedAllocateInfo dedicated = {
            .sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO, .image = image,
        };
        const VkExportMemoryAllocateInfo export = {
            .sType = VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO, .pNext = &dedicated, .handleTypes = handle,
        };
        const VkMemoryAllocateInfo alloc_info = {
            .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = handle ? (const void *)&export : &dedicated,
            .allocationSize = req.size, .memoryTypeIndex = index,
        };
        result = vkAllocateMemory(device, &alloc_info, NULL, &allocation);
        log(" allocate=%d", result);
        if (result == VK_SUCCESS) {
            result = vkBindImageMemory(device, image, allocation, 0);
            log(" bind=%d", result);
            if (result == VK_SUCCESS && handle && vkGetMemoryWin32HandleKHR) {
                const VkMemoryGetWin32HandleInfoKHR export_info = {
                    .sType = VK_STRUCTURE_TYPE_MEMORY_GET_WIN32_HANDLE_INFO_KHR, .memory = allocation, .handleType = handle,
                };
                HANDLE shared = NULL;
                result = vkGetMemoryWin32HandleKHR(device, &export_info, &shared);
                log(" export=%d handle=%s", result, shared ? "yes" : "no");
                if (shared && handle != VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_KMT_BIT &&
                    handle != VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D11_TEXTURE_KMT_BIT)
                    CloseHandle(shared);
            }
        }
    }
    log("\n");
    if (!handle && allocation && result == VK_SUCCESS) {
        int gpu_failed = readback(device, vkGetDeviceProcAddr, memory, image, family, width, height);
        failures += gpu_failed;
        if (!gpu_failed && host_copy_enabled)
            failures += host_readback(device, vkGetDeviceProcAddr, image, host_src_layout, width, height);
    } else if (!handle) ++failures;
    vkDestroyImage(device, image, NULL);
    if (allocation)
        vkFreeMemory(device, allocation, NULL);
}

#ifdef WSA_LINEAR_BENCH
#include "Test-WSALinearAttachment.h"
#endif

static int Run(void)
{
    HMODULE loader = LoadLibraryExW(L"vulkan-1.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!loader)
        return 2;
    const PFN_vkGetInstanceProcAddr vkGetInstanceProcAddr =
        (PFN_vkGetInstanceProcAddr)GetProcAddress(loader, "vkGetInstanceProcAddr");
    VkInstance instance = VK_NULL_HANDLE;
    INSTANCE(vkCreateInstance);
    VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_3};
    VkInstanceCreateInfo create = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app};
    OUTCOME("vkCreateInstance", vkCreateInstance(&create, NULL, &instance));
    INSTANCE(vkDestroyInstance);
    INSTANCE(vkEnumeratePhysicalDevices);
    INSTANCE(vkGetPhysicalDeviceProperties2);
    INSTANCE(vkGetPhysicalDeviceFeatures2);
    INSTANCE(vkGetPhysicalDeviceMemoryProperties);
    INSTANCE(vkEnumerateDeviceExtensionProperties);
    INSTANCE(vkGetPhysicalDeviceQueueFamilyProperties);
    INSTANCE(vkGetPhysicalDeviceImageFormatProperties2);
    INSTANCE(vkGetPhysicalDeviceFormatProperties);
    INSTANCE(vkGetPhysicalDeviceExternalBufferProperties);
    INSTANCE(vkCreateDevice);
    INSTANCE(vkGetDeviceProcAddr);

    VkPhysicalDevice devices[8];
    uint32_t count = ARRAYSIZE(devices);
    OUTCOME("vkEnumeratePhysicalDevices", vkEnumeratePhysicalDevices(instance, &count, devices));
    if (!count) {
        log("No Vulkan physical devices were enumerated.\n");
        return 2;
    }
    VkPhysicalDevice physical = VK_NULL_HANDLE;
    VkPhysicalDeviceProperties2 props = {0};
    VkPhysicalDeviceDriverProperties driver = {0};
    for (uint32_t i = 0; i < count; ++i) {
        driver = (VkPhysicalDeviceDriverProperties){.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES};
        props = (VkPhysicalDeviceProperties2){.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2,
                                              .pNext = &driver};
        vkGetPhysicalDeviceProperties2(devices[i], &props);
        log("Adapter[%u]: %s vendor=0x%x driver=%s id=%u\n", i,
            props.properties.deviceName, props.properties.vendorID,
            driver.driverName, driver.driverID);
        if (!physical && props.properties.vendorID == 0x5143 &&
            driver.driverID == VK_DRIVER_ID_QUALCOMM_PROPRIETARY)
            physical = devices[i];
    }
    if (!physical) {
        log("No Qualcomm/Adreno Vulkan device was enumerated.\n");
        return 2;
    }
    driver = (VkPhysicalDeviceDriverProperties){.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES};
    props = (VkPhysicalDeviceProperties2){.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2,
                                         .pNext = &driver};
    vkGetPhysicalDeviceProperties2(physical, &props);
    log("Selected Adreno: %s vendor=0x%x driver=%s id=%u\n", props.properties.deviceName,
        props.properties.vendorID, driver.driverName, driver.driverID);

    if (props.properties.apiVersion < VK_API_VERSION_1_3) {
        log("This probe requires Vulkan 1.3 for the host-copy dependencies.\n");
        return 2;
    }
    VkPhysicalDeviceMemoryProperties memory;
    vkGetPhysicalDeviceMemoryProperties(physical, &memory);
    for (uint32_t i = 0; i < memory.memoryTypeCount; ++i)
        log("Memory type %u flags=0x%x heap=%u\n", i, memory.memoryTypes[i].propertyFlags, memory.memoryTypes[i].heapIndex);

    count = 0;
    OUTCOME("enumerate extension count", vkEnumerateDeviceExtensionProperties(physical, NULL, &count, NULL));
    VkExtensionProperties *extensions = calloc(count ? count : 1, sizeof(*extensions));
    if (!extensions) return 1;
    OUTCOME("vkEnumerateDeviceExtensionProperties", vkEnumerateDeviceExtensionProperties(physical, NULL, &count, extensions));
    const char *names[] = {
        VK_KHR_EXTERNAL_MEMORY_WIN32_EXTENSION_NAME, VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME,
        VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME, VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME,
        VK_ANDROID_EXTERNAL_MEMORY_ANDROID_HARDWARE_BUFFER_EXTENSION_NAME,
        VK_EXT_EXTERNAL_MEMORY_ACQUIRE_UNMODIFIED_EXTENSION_NAME, VK_EXT_QUEUE_FAMILY_FOREIGN_EXTENSION_NAME,
        VK_EXT_HOST_IMAGE_COPY_EXTENSION_NAME
    };
    log("Device extensions: %u driverVersion=%u\n", count, props.properties.driverVersion);
    const char *enabled[ARRAYSIZE(names)];
    int found[ARRAYSIZE(names)] = {0};
    uint32_t enabledCount = 0;
    for (uint32_t i=0; i<count; ++i) {
        log("device ext: %s v%u\n", extensions[i].extensionName, extensions[i].specVersion);
        for (unsigned j=0; j<ARRAYSIZE(names); ++j)
            if (!lstrcmpA(names[j], extensions[i].extensionName)) found[j] = 1;
    }
    for (unsigned j=0; j<ARRAYSIZE(names); ++j) {
        log("advertised %s=%d\n", names[j],found[j]);
        if (found[j] && j!=5 && !(j==3 && !found[2]) && !(j==4 && !found[6]))
            enabled[enabledCount++]=names[j];
    }
    free(extensions);
    const int win32 = found[0], host = found[1];
    log("Extensions: VK_KHR_external_memory_win32=%d VK_EXT_external_memory_host=%d VK_EXT_host_image_copy=%d\n",
        win32, host, found[7]);

    VkQueueFamilyProperties families[16];
    count = ARRAYSIZE(families);
    vkGetPhysicalDeviceQueueFamilyProperties(physical, &count, families);
    uint32_t family = 0;
    while (family < count && !(families[family].queueFlags & VK_QUEUE_GRAPHICS_BIT))
        ++family;
    if (family == count)
        return 3;
    const float priority = 1.0f;
    VkDeviceQueueCreateInfo queue = {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueFamilyIndex = family, .queueCount = 1, .pQueuePriorities = &priority};

    VkPhysicalDeviceHostImageCopyFeatures host_copy = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_HOST_IMAGE_COPY_FEATURES};
    VkPhysicalDeviceFeatures2 features = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2,
        .pNext = found[7] ? &host_copy : NULL};
    vkGetPhysicalDeviceFeatures2(physical, &features);
    log("Host image copy feature=%u\n", host_copy.hostImageCopy);
    VkPhysicalDeviceHostImageCopyProperties host_properties = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_HOST_IMAGE_COPY_PROPERTIES};
    VkPhysicalDeviceProperties2 host_properties_query = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2,
        .pNext = &host_properties};
    VkImageLayout *host_src_layouts = NULL;
    VkImageLayout *host_dst_layouts = NULL;
    VkImageLayout host_src_layout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (found[7] && host_copy.hostImageCopy) {
        vkGetPhysicalDeviceProperties2(physical, &host_properties_query);
        if (host_properties.copySrcLayoutCount)
            host_src_layouts = calloc(host_properties.copySrcLayoutCount, sizeof(*host_src_layouts));
        if (host_properties.copyDstLayoutCount)
            host_dst_layouts = calloc(host_properties.copyDstLayoutCount, sizeof(*host_dst_layouts));
        if ((host_properties.copySrcLayoutCount && !host_src_layouts) ||
            (host_properties.copyDstLayoutCount && !host_dst_layouts)) return 1;
        host_properties.pCopySrcLayouts = host_src_layouts;
        host_properties.pCopyDstLayouts = host_dst_layouts;
        vkGetPhysicalDeviceProperties2(physical, &host_properties_query);
        log("Host image copy layouts src=%u dst=%u identical-memory=%u\n",
            host_properties.copySrcLayoutCount, host_properties.copyDstLayoutCount,
            host_properties.identicalMemoryTypeRequirements);
        for (uint32_t i = 0; i < host_properties.copySrcLayoutCount; ++i)
            log("Host copy source layout[%u]=%d\n", i, host_src_layouts[i]);
        for (uint32_t i = 0; i < host_properties.copyDstLayoutCount; ++i)
            log("Host copy destination layout[%u]=%d\n", i, host_dst_layouts[i]);
        VkBool32 transfer_src_supported = VK_FALSE;
        VkBool32 general_supported = VK_FALSE;
        for (uint32_t i = 0; i < host_properties.copySrcLayoutCount; ++i) {
            transfer_src_supported |= host_src_layouts[i] == VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            general_supported |= host_src_layouts[i] == VK_IMAGE_LAYOUT_GENERAL;
        }
        // Keep the image in the layout left by the GPU copy if possible.
        // Host visibility comes from the device barrier and queue completion.
        if (transfer_src_supported)
            host_src_layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        else if (general_supported)
            host_src_layout = VK_IMAGE_LAYOUT_GENERAL;
    }
    VkDeviceCreateInfo config = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .pNext = found[7] && host_copy.hostImageCopy ? &features : NULL,
        .queueCreateInfoCount = 1, .pQueueCreateInfos = &queue,
        .enabledExtensionCount = enabledCount, .ppEnabledExtensionNames = enabled};
    VkDevice device;
    OUTCOME("vkCreateDevice", vkCreateDevice(physical, &config, NULL, &device));
    DEVICE(vkDestroyDevice);
    // Qualcomm ICD exports fd entry points even though it does not advertise
    // VK_KHR_external_memory_fd. Probe the raw export on a normal allocation
    // without enabling an unadvertised extension.
    HMODULE qcdx = LoadLibraryExW(
        L"C:\\Windows\\System32\\DriverStore\\FileRepository\\qcdx8750.inf_arm64_84adeb6792aaffc8\\qcvkarm64xum.dll",
        NULL, LOAD_LIBRARY_SEARCH_DEFAULT_DIRS | LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR);
    PFN_vkGetMemoryFdKHR rawGetMemoryFd = qcdx ?
        (PFN_vkGetMemoryFdKHR)GetProcAddress(qcdx, "vkGetMemoryFdKHR") : NULL;
    log("raw ICD vkGetMemoryFdKHR export=%d\n", rawGetMemoryFd != NULL);
    if (rawGetMemoryFd) {
        PFN_vkCreateBuffer rawCreateBuffer = (PFN_vkCreateBuffer)vkGetDeviceProcAddr(device, "vkCreateBuffer");
        PFN_vkGetBufferMemoryRequirements rawGetBufferMemoryRequirements =
            (PFN_vkGetBufferMemoryRequirements)vkGetDeviceProcAddr(device, "vkGetBufferMemoryRequirements");
        PFN_vkAllocateMemory rawAllocateMemory = (PFN_vkAllocateMemory)vkGetDeviceProcAddr(device, "vkAllocateMemory");
        PFN_vkBindBufferMemory rawBindBufferMemory = (PFN_vkBindBufferMemory)vkGetDeviceProcAddr(device, "vkBindBufferMemory");
        PFN_vkDestroyBuffer rawDestroyBuffer = (PFN_vkDestroyBuffer)vkGetDeviceProcAddr(device, "vkDestroyBuffer");
        PFN_vkFreeMemory rawFreeMemory = (PFN_vkFreeMemory)vkGetDeviceProcAddr(device, "vkFreeMemory");
        VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = 4096,
            .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT, .sharingMode = VK_SHARING_MODE_EXCLUSIVE};
        VkBuffer testBuffer = VK_NULL_HANDLE; VkDeviceMemory testMemory = VK_NULL_HANDLE;
        VkResult br = rawCreateBuffer ? rawCreateBuffer(device, &bi, NULL, &testBuffer) : VK_ERROR_INITIALIZATION_FAILED;
        VkMemoryRequirements mr = {0}; if (br == VK_SUCCESS) rawGetBufferMemoryRequirements(device, testBuffer, &mr);
        uint32_t mt = br == VK_SUCCESS ? memory_type(&memory, mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) : UINT32_MAX;
        VkMemoryAllocateInfo mai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
            .allocationSize = mr.size, .memoryTypeIndex = mt};
        if (br == VK_SUCCESS && mt != UINT32_MAX) br = rawAllocateMemory(device, &mai, NULL, &testMemory);
        if (br == VK_SUCCESS) br = rawBindBufferMemory(device, testBuffer, testMemory, 0);
        int rawFd = -1;
        if (br == VK_SUCCESS) {
            VkMemoryGetFdInfoKHR fi = {.sType = VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR,
                .memory = testMemory, .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT};
            br = rawGetMemoryFd(device, &fi, &rawFd);
        }
        log("raw vkGetMemoryFdKHR result=%d fd=%d\n", br, rawFd);
        if (rawFd >= 0) _close(rawFd);
        if (testMemory && rawFreeMemory) rawFreeMemory(device, testMemory, NULL);
        if (testBuffer && rawDestroyBuffer) rawDestroyBuffer(device, testBuffer, NULL);
        FreeLibrary(qcdx);
    }
    const char *entry[] = {"vkGetMemoryFdKHR","vkGetMemoryFdPropertiesKHR",
        "vkGetAndroidHardwareBufferPropertiesANDROID","vkGetMemoryAndroidHardwareBufferANDROID",
        "vkGetMemoryWin32HandleKHR","vkGetMemoryHostPointerPropertiesEXT",
        "vkCopyMemoryToImageEXT","vkCopyImageToMemoryEXT","vkCopyImageToImageEXT",
        "vkTransitionImageLayoutEXT"};
    for (unsigned i=0; i<ARRAYSIZE(entry); ++i)
        log("device entry %s=%d\n",entry[i],vkGetDeviceProcAddr(device,entry[i]) != NULL);

    const VkFormat formats[] = {VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_B8G8R8A8_UNORM,
        VK_FORMAT_R8G8B8A8_SRGB, VK_FORMAT_B8G8R8A8_SRGB};
    for (unsigned i = 0; i < ARRAYSIZE(formats); ++i) {
        VkFormatProperties f;
        vkGetPhysicalDeviceFormatProperties(physical, formats[i], &f);
        VkPhysicalDeviceImageFormatInfo2 q = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2,
            .format = formats[i], .type = VK_IMAGE_TYPE_2D, .tiling = VK_IMAGE_TILING_LINEAR, .usage = imageAccess};
        VkImageFormatProperties2 properties = {.sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2};
        VkResult result = vkGetPhysicalDeviceImageFormatProperties2(physical, &q, &properties);
        log("direct-linear format=%d features=0x%x color=%d sampled=%d blit=%d usage=0x%x query=%d max=%ux%u\n",
            formats[i], f.linearTilingFeatures, !!(f.linearTilingFeatures & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT),
            !!(f.linearTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT),
            !!(f.linearTilingFeatures & VK_FORMAT_FEATURE_BLIT_SRC_BIT), q.usage, result,
            properties.imageFormatProperties.maxExtent.width, properties.imageFormatProperties.maxExtent.height);
    }
#ifdef WSA_LINEAR_BENCH
    if (!host_copy.hostImageCopy) return 1;
    int hasGeneral = 0;
    for (uint32_t i = 0; i < host_properties.copySrcLayoutCount; ++i)
        hasGeneral |= host_src_layouts[i] == VK_IMAGE_LAYOUT_GENERAL;
    free(host_src_layouts);
    free(host_dst_layouts);
    if (!hasGeneral) return 1;
    int rc = run_linear_bench(device, vkGetDeviceProcAddr, &memory, family,
                              families[family].timestampValidBits,
                              props.properties.limits.timestampPeriod);
    if (!rc) {
        vkDestroyDevice(device, NULL);
        vkDestroyInstance(instance, NULL);
    }
    return rc;
#endif
    const struct {
        const char *name;
        VkExternalMemoryHandleTypeFlagBits type;
    } options[] = {
        {"plain", 0},
        {"opaque-fd", VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT},
        {"dma-buf", VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT},
        {"android-hardware-buffer", VK_EXTERNAL_MEMORY_HANDLE_TYPE_ANDROID_HARDWARE_BUFFER_BIT_ANDROID},
        {"mapped-foreign", VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_MAPPED_FOREIGN_MEMORY_BIT_EXT},
        {"opaque-win32", VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT},
        {"opaque-win32-kmt", VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_KMT_BIT},
        {"d3d11-texture", VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D11_TEXTURE_BIT},
        {"d3d12-heap", VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D12_HEAP_BIT},
        {"d3d12-resource", VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D12_RESOURCE_BIT},
        {"host-allocation", VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT},
    };
    for (uint32_t i = 0; i < ARRAYSIZE(options); ++i) {
        VkPhysicalDeviceExternalImageFormatInfo ext = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO,
            .handleType = options[i].type};
        int advertised = !ext.handleType || (i==1 ? found[2] : i==2 ? found[3] :
            i==3 ? found[4] : (i==4 || ext.handleType==VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT)
            ? found[1] : found[0]);
        if (ext.handleType) {
            // Unsupported platform handle bits are not valid API inputs.
            if (!advertised) { log("%s: not advertised; query skipped\n", options[i].name); continue; }
            VkPhysicalDeviceExternalBufferInfo q = {.sType=VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_BUFFER_INFO,
                .usage=VK_BUFFER_USAGE_TRANSFER_SRC_BIT|VK_BUFFER_USAGE_TRANSFER_DST_BIT,.handleType=ext.handleType};
            VkExternalBufferProperties p = {.sType=VK_STRUCTURE_TYPE_EXTERNAL_BUFFER_PROPERTIES};
            vkGetPhysicalDeviceExternalBufferProperties(physical,&q,&p);
            log("%s bufferFlags=0x%x compatible=0x%x\n",options[i].name,
                p.externalMemoryProperties.externalMemoryFeatures,p.externalMemoryProperties.compatibleHandleTypes);
        }
        for (unsigned t=0; t<2; ++t) {
        VkPhysicalDeviceImageFormatInfo2 image_query = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2,
            .pNext = ext.handleType ? &ext : NULL, .format = VK_FORMAT_R8G8B8A8_UNORM,
            .type = VK_IMAGE_TYPE_2D, .tiling = t ? VK_IMAGE_TILING_LINEAR : VK_IMAGE_TILING_OPTIMAL, .usage = t ? imageAccess & ~VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT : imageAccess};
        VkExternalImageFormatProperties external = {.sType = VK_STRUCTURE_TYPE_EXTERNAL_IMAGE_FORMAT_PROPERTIES};
        VkImageFormatProperties2 properties = {.sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2, .pNext = ext.handleType ? &external : NULL};
        VkResult result = vkGetPhysicalDeviceImageFormatProperties2(physical, &image_query, &properties);
        VkExternalMemoryProperties handles = external.externalMemoryProperties;
        log("tiling=%s ", t ? "linear" : "optimal");
        log("%s query=%d externalFlags=0x%x compatible=0x%x exportFromImported=0x%x\n", options[i].name,
            result, handles.externalMemoryFeatures, handles.compatibleHandleTypes, handles.exportFromImportedHandleTypes);
        const int inspectExternal = !t && ext.handleType && result == VK_SUCCESS && i >= 5 && win32 &&
            ext.handleType != VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT &&
            (handles.compatibleHandleTypes & ext.handleType) &&
            (handles.externalMemoryFeatures & VK_EXTERNAL_MEMORY_FEATURE_EXPORTABLE_BIT);
        VkBool32 test_host = VK_FALSE;
        if (!ext.handleType && result == VK_SUCCESS && found[7] && host_copy.hostImageCopy &&
            host_src_layout != VK_IMAGE_LAYOUT_UNDEFINED) {
            VkPhysicalDeviceImageFormatInfo2 probe = image_query;
            probe.usage |= VK_IMAGE_USAGE_HOST_TRANSFER_BIT_EXT;
            VkImageFormatProperties2 supported = {.sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2};
            VkResult host_rc = vkGetPhysicalDeviceImageFormatProperties2(physical, &probe, &supported);
            log("host-transfer usage=0x%x query=%d\n", probe.usage, host_rc);
            if (host_rc == VK_SUCCESS) {
                test_host = VK_TRUE;
                image_query = probe;
            }
        }
        if (result == VK_SUCCESS && (!ext.handleType || inspectExternal)) {
            const uint32_t sizes[][2] = {{64,64}, {800,480}, {875,617}, {1295,989}, {1920,1080}};
            for (unsigned n = 0; n < (ext.handleType ? 2u : ARRAYSIZE(sizes)); ++n)
                inspect_image(device, vkGetDeviceProcAddr, &memory, options[i].name, ext.handleType,
                    handles.externalMemoryFeatures, image_query.tiling, image_query.usage, family,
                    sizes[n][0], sizes[n][1], test_host, host_src_layout);
        }
        }
    }
    free(host_src_layouts);
    free(host_dst_layouts);
    vkDestroyDevice(device, NULL);
    vkDestroyInstance(instance, NULL);
    return 0;
}
int main(void) { int rc=Run(); return rc ? rc : failures; }






