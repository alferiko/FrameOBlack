// Headless Vulkan probe. Build with g++ -std=c++17 tests/probe.cpp -lvulkan -o ac-probe
// The executable name ac-probe also identifies the test process to the layer.
// Based on the headless swapchain approach of FrameFX tests/bench/pass_bench.cpp.
//
// MIT License
// Copyright (c) 2026 HresTonoseZ
//
// Permission is hereby granted, free of charge, to any person obtaining a copy
// of this software and associated documentation files (the "Software"), to deal
// in the Software without restriction, including without limitation the rights
// to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
// copies of the Software, and to permit persons to whom the Software is
// furnished to do so, subject to the following conditions:
//
// The above copyright notice and this permission notice shall be included in all
// copies or substantial portions of the Software.
//
// THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
// IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
// FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
// AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
// LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
// OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
// SOFTWARE.

#include <vulkan/vulkan.h>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <thread>
#include <vector>

namespace {
constexpr VkExtent2D extent{4320, 2160};
const int frames = std::getenv("AC_LONG_TEST") ? 1100 : 140;
constexpr VkImageSubresourceRange color{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};

[[noreturn]] void fail(const char* message, int code = 0) {
    std::fprintf(stderr, "ac-probe: %s (%d)\n", message, code);
    std::exit(1);
}

#define CHECK(call) do { VkResult r = (call); if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR) fail(#call, r); } while (0)

VkFormat chooseFormat(VkPhysicalDevice gpu, VkSurfaceKHR surface) {
    uint32_t count = 0;
    CHECK(vkGetPhysicalDeviceSurfaceFormatsKHR(gpu, surface, &count, nullptr));
    std::vector<VkSurfaceFormatKHR> formats(count);
    CHECK(vkGetPhysicalDeviceSurfaceFormatsKHR(gpu, surface, &count, formats.data()));
    if (std::getenv("AC_FORCE_UNORM")) {
        for (const auto& pair : formats)
            if (pair.format == VK_FORMAT_B8G8R8A8_UNORM && pair.colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR)
                return pair.format;
        fail("UNORM swapchain requested but unavailable");
    }
    for (VkFormat f : {VK_FORMAT_B8G8R8A8_SRGB, VK_FORMAT_R8G8B8A8_SRGB,
                       VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_R8G8B8A8_UNORM})
        for (const auto& pair : formats)
            if (pair.colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR &&
                (pair.format == f || pair.format == VK_FORMAT_UNDEFINED))
                return f;
    fail("no suitable 8-bit swapchain format");
}

void transition(VkCommandBuffer cmd, VkImage image, VkImageLayout from, VkImageLayout to,
                VkAccessFlags src, VkAccessFlags dst) {
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.srcAccessMask = src;
    b.dstAccessMask = dst;
    b.oldLayout = from;
    b.newLayout = to;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = image;
    b.subresourceRange = color;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         dst ? VK_PIPELINE_STAGE_TRANSFER_BIT : VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                         0, 0, nullptr, 0, nullptr, 1, &b);
}

struct Samples {
    VkBuffer buffer{};
    VkDeviceMemory memory{};
    void* bytes{};

    void init(VkPhysicalDevice gpu, VkDevice dev) {
        VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        bi.size = 8;
        bi.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        CHECK(vkCreateBuffer(dev, &bi, nullptr, &buffer));
        VkMemoryRequirements req;
        vkGetBufferMemoryRequirements(dev, buffer, &req);
        VkPhysicalDeviceMemoryProperties props;
        vkGetPhysicalDeviceMemoryProperties(gpu, &props);
        VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        ai.allocationSize = req.size;
        for (uint32_t i = 0; i < props.memoryTypeCount; ++i) {
            if ((req.memoryTypeBits & (1u << i)) &&
                (props.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)) {
                ai.memoryTypeIndex = i;
                CHECK(vkAllocateMemory(dev, &ai, nullptr, &memory));
                CHECK(vkBindBufferMemory(dev, buffer, memory, 0));
                CHECK(vkMapMemory(dev, memory, 0, VK_WHOLE_SIZE, 0, &bytes));
                return;
            }
        }
        fail("no host-visible buffer memory");
    }

    void record(VkCommandBuffer cmd, VkImage image) const {
        // Only read a previously presented image once acquired again.
        transition(cmd, image, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                   0, VK_ACCESS_TRANSFER_READ_BIT);
        VkBufferImageCopy regions[2]{};
        for (int eye = 0; eye < 2; ++eye) {
            auto& region = regions[eye];
            region.bufferOffset = eye * 4;
            region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            region.imageOffset = {int(extent.width / 4) * (1 + 2 * eye), int(extent.height / 2), 0};
            region.imageExtent = {1, 1, 1};
        }
        vkCmdCopyImageToBuffer(cmd, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buffer, 2, regions);
        VkMemoryBarrier host{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        host.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        host.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                             0, 1, &host, 0, nullptr, 0, nullptr);
        transition(cmd, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                   VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
    }

    void report(VkDevice dev, int previousFrame) const {
        VkMappedMemoryRange range{VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE};
        range.memory = memory;
        range.size = VK_WHOLE_SIZE;
        CHECK(vkInvalidateMappedMemoryRanges(dev, 1, &range));
        const auto* p = static_cast<const unsigned char*>(bytes);
        std::printf("sample_frame=%d left=%d right=%d\n", previousFrame, p[1], p[5]); // green in RGBA and BGRA
        std::fflush(stdout);
    }
};
} // namespace

int main(int argc, char** argv) {
    char* end = nullptr;
    const long code = argc == 2 ? std::strtol(argv[1], &end, 10) : -1;
    if (code < 0 || code > 255 || end == argv[1] || *end) {
        std::fprintf(stderr, "usage: ac-probe SRGB_GREY_0_TO_255\n");
        return 2;
    }
    const char* extensions[] = {VK_KHR_SURFACE_EXTENSION_NAME, VK_EXT_HEADLESS_SURFACE_EXTENSION_NAME};
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.pApplicationName = "ac-probe";
    app.apiVersion = VK_API_VERSION_1_1;
    VkInstanceCreateInfo ii{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ii.pApplicationInfo = &app;
    ii.enabledExtensionCount = 2;
    ii.ppEnabledExtensionNames = extensions;
    VkInstance instance;
    CHECK(vkCreateInstance(&ii, nullptr, &instance));
    auto headless = reinterpret_cast<PFN_vkCreateHeadlessSurfaceEXT>(
        vkGetInstanceProcAddr(instance, "vkCreateHeadlessSurfaceEXT"));
    if (!headless) fail("VK_EXT_headless_surface unavailable");
    VkSurfaceKHR surface;
    VkHeadlessSurfaceCreateInfoEXT hi{VK_STRUCTURE_TYPE_HEADLESS_SURFACE_CREATE_INFO_EXT};
    CHECK(headless(instance, &hi, nullptr, &surface));

    uint32_t count = 0;
    CHECK(vkEnumeratePhysicalDevices(instance, &count, nullptr));
    std::vector<VkPhysicalDevice> devices(count);
    CHECK(vkEnumeratePhysicalDevices(instance, &count, devices.data()));
    VkPhysicalDevice gpu{};
    uint32_t family = 0;
    for (auto candidate : devices) {
        vkGetPhysicalDeviceQueueFamilyProperties(candidate, &count, nullptr);
        std::vector<VkQueueFamilyProperties> families(count);
        vkGetPhysicalDeviceQueueFamilyProperties(candidate, &count, families.data());
        for (family = 0; family < count; ++family) {
            const auto need = VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT;
            if ((families[family].queueFlags & need) != need) continue;
            VkBool32 supported;
            CHECK(vkGetPhysicalDeviceSurfaceSupportKHR(candidate, family, surface, &supported));
            if (supported) { gpu = candidate; break; }
        }
        if (gpu) break;
    }
    if (!gpu) fail("no graphics + compute queue with headless presentation");
    const float priority = 1.0f;
    VkDeviceQueueCreateInfo qi{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    qi.queueFamilyIndex = family;
    qi.queueCount = 1;
    qi.pQueuePriorities = &priority;
    const char* swapchainExt = VK_KHR_SWAPCHAIN_EXTENSION_NAME;
    VkDeviceCreateInfo di{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    di.queueCreateInfoCount = 1;
    di.pQueueCreateInfos = &qi;
    di.enabledExtensionCount = 1;
    di.ppEnabledExtensionNames = &swapchainExt;
    VkDevice dev;
    CHECK(vkCreateDevice(gpu, &di, nullptr, &dev));
    VkQueue queue;
    vkGetDeviceQueue(dev, family, 0, &queue);

    VkSurfaceCapabilitiesKHR caps;
    CHECK(vkGetPhysicalDeviceSurfaceCapabilitiesKHR(gpu, surface, &caps));
    VkSwapchainCreateInfoKHR si{VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
    si.surface = surface;
    si.minImageCount = std::max(2u, caps.minImageCount);
    if (caps.maxImageCount) si.minImageCount = std::min(si.minImageCount, caps.maxImageCount);
    si.imageExtent = extent;
    si.imageFormat = chooseFormat(gpu, surface);
    si.imageColorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
    si.imageArrayLayers = 1;
    si.imageUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    if ((si.imageUsage & caps.supportedUsageFlags) != si.imageUsage) fail("swapchain lacks transfer dst");
    si.imageUsage |= caps.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    si.preTransform = caps.currentTransform;
    si.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    si.presentMode = VK_PRESENT_MODE_FIFO_KHR;
    si.clipped = VK_FALSE;
    VkSwapchainKHR swapchain;
    CHECK(vkCreateSwapchainKHR(dev, &si, nullptr, &swapchain));
    CHECK(vkGetSwapchainImagesKHR(dev, swapchain, &count, nullptr));
    std::vector<VkImage> images(count);
    CHECK(vkGetSwapchainImagesKHR(dev, swapchain, &count, images.data()));

    VkCommandPoolCreateInfo poolInfo{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    poolInfo.queueFamilyIndex = family;
    poolInfo.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    VkCommandPool pool;
    CHECK(vkCreateCommandPool(dev, &poolInfo, nullptr, &pool));
    VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    ai.commandPool = pool;
    ai.commandBufferCount = 1;
    VkCommandBuffer cmd;
    CHECK(vkAllocateCommandBuffers(dev, &ai, &cmd));
    VkSemaphoreCreateInfo sm{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    VkSemaphore acquired;
    CHECK(vkCreateSemaphore(dev, &sm, nullptr, &acquired));
    std::vector<VkSemaphore> rendered(count);
    std::vector<int> previous(count, 0);
    for (auto& s : rendered) CHECK(vkCreateSemaphore(dev, &sm, nullptr, &s));
    Samples samples;
    if (si.imageUsage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) samples.init(gpu, dev);

    float c = float(code) / 255.0f;
    const bool srgb = si.imageFormat == VK_FORMAT_B8G8R8A8_SRGB || si.imageFormat == VK_FORMAT_R8G8B8A8_SRGB;
    if (srgb) c = c <= 0.04045f ? c / 12.92f : std::pow((c + 0.055f) / 1.055f, 2.4f);
    const VkClearColorValue grey{{c, c, c, 1.0f}};
    std::printf("input=%ld format=%d (%s) images=%u readback=%d\n", code, si.imageFormat,
                srgb ? "SRGB" : "UNORM", count, samples.bytes != nullptr);
    std::fflush(stdout);
    using Clock = std::chrono::steady_clock;
    const auto start = Clock::now();
    for (int frame = 1; frame <= frames; ++frame) {
        const auto next = Clock::now() + std::chrono::microseconds(8333);
        uint32_t idx;
        CHECK(vkAcquireNextImageKHR(dev, swapchain, 2000000000ull, acquired, VK_NULL_HANDLE, &idx));
        const VkImage image = images[idx];
        CHECK(vkResetCommandBuffer(cmd, 0));
        VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        CHECK(vkBeginCommandBuffer(cmd, &begin));
        const bool read = samples.bytes && previous[idx] && frame % 12 == 0;
        if (read) samples.record(cmd, image);
        else transition(cmd, image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                        0, VK_ACCESS_TRANSFER_WRITE_BIT);
        vkCmdClearColorImage(cmd, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &grey, 1, &color);
        transition(cmd, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
                   VK_ACCESS_TRANSFER_WRITE_BIT, 0);
        CHECK(vkEndCommandBuffer(cmd));

        VkPipelineStageFlags stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
        VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        submit.waitSemaphoreCount = 1;
        submit.pWaitSemaphores = &acquired;
        submit.pWaitDstStageMask = &stage;
        submit.commandBufferCount = 1;
        submit.pCommandBuffers = &cmd;
        submit.signalSemaphoreCount = 1;
        submit.pSignalSemaphores = &rendered[idx];
        CHECK(vkQueueSubmit(queue, 1, &submit, VK_NULL_HANDLE));
        VkPresentInfoKHR present{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
        present.waitSemaphoreCount = 1;
        present.pWaitSemaphores = &rendered[idx];
        present.swapchainCount = 1;
        present.pSwapchains = &swapchain;
        present.pImageIndices = &idx;
        CHECK(vkQueuePresentKHR(queue, &present));
        CHECK(vkQueueWaitIdle(queue));
        if (read) samples.report(dev, previous[idx]);
        previous[idx] = frame;
        std::this_thread::sleep_until(next);
    }
    CHECK(vkDeviceWaitIdle(dev));
    std::printf("frames=%d elapsed_s=%.3f\n", frames, std::chrono::duration<double>(Clock::now() - start).count());
    if (samples.bytes) {
        vkUnmapMemory(dev, samples.memory);
        vkDestroyBuffer(dev, samples.buffer, nullptr);
        vkFreeMemory(dev, samples.memory, nullptr);
    }
    for (auto s : rendered) vkDestroySemaphore(dev, s, nullptr);
    vkDestroySemaphore(dev, acquired, nullptr);
    vkDestroyCommandPool(dev, pool, nullptr);
    vkDestroySwapchainKHR(dev, swapchain, nullptr);
    vkDestroyDevice(dev, nullptr);
    vkDestroySurfaceKHR(instance, surface, nullptr);
    vkDestroyInstance(instance, nullptr);
}
