// The Vulkan renderer: carries out RSX draws, clears and flips on the GPU. See rsx.h.
//
// Everything runs on the RSX thread, recording into one command buffer per frame (two frames in flight).
//
// - Render targets live only on the GPU, one image per surface address (colour and depth). A flip shows the
//   image at the display buffer's address, scaled into the window; a display buffer nothing was drawn to is
//   uploaded from guest memory instead.
// - Textures are read from guest memory (deswizzled and converted where needed) and cached by address and
//   format; a hash of the bytes, checked once per frame, finds the ones the game rewrote. A texture whose
//   address is a render target samples that image.
// - Vertex attributes are converted to float4 per vertex and every primitive type to a list, so one pipeline
//   layout fits all draws. Programs are decompiled by rsx_shaders.cpp and compiled with shaderc.
// - Vulkan 1.1 and no extensions beyond the swapchain, so the same code can run on Android (Adreno).
//
// Not done yet: cube and 3D textures, linear textures with mipmaps, inline vertex arrays, instancing (attribute
// frequency), two-sided stencil, user clip planes, a blend state per MRT target.
#ifdef _WIN32
#include <windows.h>
#define VK_USE_PLATFORM_WIN32_KHR
#elif defined(__ANDROID__)
#include <android/native_window.h>
#define VK_USE_PLATFORM_ANDROID_KHR
#endif
#include <vulkan/vulkan.h>
#include <shaderc/shaderc.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <filesystem>
#include <unordered_map>
#include <vector>

#include "rsx.h"
#include "rsx_shaders.h"
#include "runtime.h"

namespace rsx {

namespace {

using rt::log;

// Methods (byte offsets) the renderer reads.
enum : uint32_t {
    ALPHA_TEST_ENABLE = 0x0304, ALPHA_FUNC = 0x0308, ALPHA_REF = 0x030C,
    BLEND_ENABLE = 0x0310, BLEND_SFACTOR = 0x0314, BLEND_DFACTOR = 0x0318, BLEND_COLOR = 0x031C,
    BLEND_EQUATION = 0x0320, COLOR_MASK = 0x0324,
    STENCIL_TEST_ENABLE = 0x0328, STENCIL_MASK = 0x032C, STENCIL_FUNC = 0x0330, STENCIL_FUNC_REF = 0x0334,
    STENCIL_FUNC_MASK = 0x0338, STENCIL_OP_FAIL = 0x033C, STENCIL_OP_ZFAIL = 0x0340, STENCIL_OP_ZPASS = 0x0344,
    CONTEXT_DMA_COLOR_B = 0x018C, CONTEXT_DMA_COLOR_A = 0x0194, CONTEXT_DMA_ZETA = 0x0198,
    CONTEXT_DMA_COLOR_C = 0x01B4, CONTEXT_DMA_COLOR_D = 0x01B8,
    SURFACE_CLIP_HORIZONTAL = 0x0200, SURFACE_CLIP_VERTICAL = 0x0204, SURFACE_FORMAT = 0x0208,
    SURFACE_COLOR_AOFFSET = 0x0210, SURFACE_ZETA_OFFSET = 0x0214, SURFACE_COLOR_BOFFSET = 0x0218,
    SURFACE_COLOR_TARGET = 0x0220, SURFACE_COLOR_COFFSET = 0x0288, SURFACE_COLOR_DOFFSET = 0x028C,
    SHADER_PROGRAM = 0x08E4, SCISSOR_HORIZONTAL = 0x08C0, SCISSOR_VERTICAL = 0x08C4,
    VIEWPORT_OFFSET = 0x0A20, VIEWPORT_SCALE = 0x0A30,
    POINT_SIZE = 0x1EE0, POINT_SPRITE_CONTROL = 0x1EE8,
    DEPTH_FUNC = 0x0A6C, DEPTH_MASK = 0x0A70, DEPTH_TEST_ENABLE = 0x0A74,
    VERTEX_DATA_ARRAY_OFFSET = 0x1680, VERTEX_DATA_BASE_OFFSET = 0x1738, VERTEX_DATA_ARRAY_FORMAT = 0x1740,
    POLY_OFFSET_FILL_ENABLE = 0x0A68, POLY_OFFSET_SCALE_FACTOR = 0x0A78, POLY_OFFSET_BIAS = 0x0A7C,
    CULL_FACE = 0x1830, FRONT_FACE = 0x1834, CULL_FACE_ENABLE = 0x183C,
    INDEX_ARRAY_ADDRESS = 0x181C, INDEX_ARRAY_DMA = 0x1820,
    TEXTURE_OFFSET = 0x1A00, TEXTURE_FORMAT = 0x1A04, TEXTURE_ADDRESS = 0x1A08, TEXTURE_CONTROL0 = 0x1A0C,
    TEXTURE_CONTROL1 = 0x1A10, TEXTURE_FILTER = 0x1A14, TEXTURE_IMAGE_RECT = 0x1A18, TEXTURE_CONTROL3 = 0x1840,
    VERTEX_DATA4F_M = 0x1C00, SHADER_CONTROL = 0x1D60,
    ZSTENCIL_CLEAR_VALUE = 0x1D8C, COLOR_CLEAR_VALUE = 0x1D90,
    RESTART_INDEX_ENABLE = 0x1DAC, RESTART_INDEX = 0x1DB0,
    TRANSFORM_PROGRAM_START = 0x1EA0,
};

constexpr int kFrames = 2;
constexpr VkDeviceSize kRingSize = 96u << 20;
constexpr uint32_t kMaxSetsPerFrame = 8192;
// The ring's last bytes: a counter the vertex shaders bump for NaN or infinite positions (SIMPSONS_VK_DEBUG=nanmark).
constexpr VkDeviceSize kNanCounterAt = kRingSize - 256;

uint32_t reg(const GpuState& s, uint32_t method) { return s.regs[method >> 2]; }
float reg_f(const GpuState& s, uint32_t method) {
    float f;
    uint32_t v = reg(s, method);
    std::memcpy(&f, &v, 4);
    return f;
}

uint64_t hash_bytes(const void* data, size_t n, uint64_t h = 0x9E3779B97F4A7C15ull) {
    const uint8_t* p = static_cast<const uint8_t*>(data);
    size_t i = 0;
    for (; i + 8 <= n; i += 8) {
        uint64_t v;
        std::memcpy(&v, p + i, 8);
        h = (h ^ v) * 0x100000001B3ull;
        h ^= h >> 29;
    }
    for (; i < n; i++) h = (h ^ p[i]) * 0x100000001B3ull;
    return h;
}

uint64_t mix(uint64_t h, uint64_t v) { return (h ^ v) * 0x100000001B3ull ^ ((h ^ v) >> 31); }

#define VK_CHECK(x)                                                                    \
    do {                                                                               \
        VkResult r_ = (x);                                                             \
        if (r_ != VK_SUCCESS) log("Vulkan: %s failed (%d) at line %d", #x, r_, __LINE__); \
    } while (0)

struct Image {
    VkImage image = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;  // all levels; attachments use level 0 (only one level)
    VkFormat format = VK_FORMAT_UNDEFINED;
    VkImageAspectFlags aspect = VK_IMAGE_ASPECT_COLOR_BIT;
    uint32_t width = 0, height = 0, levels = 1;
    VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
};

struct RenderTarget {
    Image image;
    uint32_t address = 0;
    uint32_t rsx_format = 0;  // surface colour or depth format
    bool depth = false;
    uint64_t last_used = 0;
};

struct Texture {
    Image image;
    std::unordered_map<uint32_t, VkImageView> views;  // by component mapping
    uint64_t hash = 0;
    uint64_t checked_frame = 0;
    uint64_t last_used = 0;
};

struct Frame {
    VkCommandPool pool = VK_NULL_HANDLE;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    VkSemaphore acquired = VK_NULL_HANDLE;
    VkDescriptorPool descriptors = VK_NULL_HANDLE;
    VkBuffer ring = VK_NULL_HANDLE;
    VkDeviceMemory ring_memory = VK_NULL_HANDLE;
    uint8_t* ring_ptr = nullptr;
    VkDeviceSize ring_used = 0;
    uint32_t sets_used = 0;
    bool recording = false, submitted = false;
    std::vector<Image> garbage;  // freed once this frame's fence has passed
};

struct Renderer {
    bool active = false;
    WindowOptions options;
    VkInstance instance = VK_NULL_HANDLE;
    VkDebugUtilsMessengerEXT messenger = VK_NULL_HANDLE;
    VkPhysicalDevice gpu = VK_NULL_HANDLE;
    VkPhysicalDeviceProperties props{};
    VkPhysicalDeviceMemoryProperties memory_props{};
    VkDevice device = VK_NULL_HANDLE;
    uint32_t queue_family = 0;
    VkQueue queue = VK_NULL_HANDLE;
    bool bc_textures = false;
    VkFormat depth24_format = VK_FORMAT_D24_UNORM_S8_UINT;

    // Window
    VkSurfaceKHR surface = VK_NULL_HANDLE;
    VkSwapchainKHR swapchain = VK_NULL_HANDLE;
    VkFormat swapchain_format = VK_FORMAT_B8G8R8A8_UNORM;
    VkExtent2D swapchain_extent{};
    std::vector<VkImage> swapchain_images;
    std::vector<VkImageLayout> swapchain_layouts;
    std::vector<VkSemaphore> swapchain_rendered;  // per image: the presentation engine may still hold it

    Frame frames[kFrames];
    int frame_index = 0;
    uint64_t frame_number = 1;

    VkDescriptorSetLayout set_layout = VK_NULL_HANDLE;
    VkPipelineLayout pipeline_layout = VK_NULL_HANDLE;
    uint64_t nan_vertices[3] = {};  // non-finite, of those NaN, of those with a non-finite input position
    VkPipelineCache pipeline_cache = VK_NULL_HANDLE;
    shaderc_compiler_t compiler = nullptr;

    std::unordered_map<uint64_t, VkShaderModule> vertex_modules, fragment_modules;
    std::unordered_map<uint64_t, VertexShader> vertex_shaders;
    std::unordered_map<uint64_t, FragmentShader> fragment_shaders;
    std::unordered_map<uint64_t, VkPipeline> pipelines;
    std::unordered_map<uint64_t, VkRenderPass> render_passes;
    std::unordered_map<uint64_t, VkFramebuffer> framebuffers;
    std::unordered_map<uint64_t, VkSampler> samplers;
    std::unordered_map<uint64_t, std::unique_ptr<RenderTarget>> color_targets, depth_targets;  // by address
    std::unordered_map<uint64_t, std::unique_ptr<Texture>> textures;
    Image dummy;
    VkImageView dummy_view = VK_NULL_HANDLE;
    VkSampler dummy_sampler = VK_NULL_HANDLE;
    Image display_upload;  // a display buffer nothing was drawn to

    // The render pass being recorded.
    bool in_pass = false;
    uint64_t pass_key = 0;
    VkRenderPass pass = VK_NULL_HANDLE;
    uint32_t pass_width = 0, pass_height = 0;
    RenderTarget* pass_color = nullptr;
    RenderTarget* pass_mrt[3] = {};
    RenderTarget* pass_depth = nullptr;

    // Vertex constants uploaded this frame.
    uint64_t constants_version = ~0ull, constants_frame = 0;
    VkDeviceSize constants_offset = 0;

    // Counters
    uint64_t draws = 0, skipped_draws = 0, texture_uploads = 0, pipelines_built = 0, shader_failures = 0;
    bool trace = false;  // SIMPSONS_RSX_TRACE=<flip>: log every clear and draw of the frame after that flip
    std::vector<std::string> reported;
};

Renderer g;

void report_once(const std::string& what) {
    if (std::find(g.reported.begin(), g.reported.end(), what) != g.reported.end()) return;
    g.reported.push_back(what);
    log("Vulkan renderer: %s", what.c_str());
}

// --- Memory, images, buffers ----------------------------------------------------------------------------------

uint32_t memory_type(uint32_t bits, VkMemoryPropertyFlags flags) {
    for (uint32_t i = 0; i < g.memory_props.memoryTypeCount; i++)
        if ((bits & (1u << i)) && (g.memory_props.memoryTypes[i].propertyFlags & flags) == flags) return i;
    return UINT32_MAX;
}

VkDeviceMemory allocate(VkMemoryRequirements req, VkMemoryPropertyFlags flags) {
    VkMemoryAllocateInfo info{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    info.allocationSize = req.size;
    info.memoryTypeIndex = memory_type(req.memoryTypeBits, flags);
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VK_CHECK(vkAllocateMemory(g.device, &info, nullptr, &memory));
    return memory;
}

bool is_depth_format(VkFormat f) {
    return f == VK_FORMAT_D16_UNORM || f == VK_FORMAT_D24_UNORM_S8_UINT || f == VK_FORMAT_D32_SFLOAT_S8_UINT ||
           f == VK_FORMAT_D32_SFLOAT;
}

Image create_image(VkFormat format, uint32_t width, uint32_t height, uint32_t levels, VkImageUsageFlags usage) {
    Image img;
    img.format = format;
    img.width = width;
    img.height = height;
    img.levels = levels;
    bool depth = is_depth_format(format);
    img.aspect = depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
    if (depth && format != VK_FORMAT_D16_UNORM && format != VK_FORMAT_D32_SFLOAT) img.aspect |= VK_IMAGE_ASPECT_STENCIL_BIT;
    VkImageCreateInfo info{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    info.imageType = VK_IMAGE_TYPE_2D;
    info.format = format;
    info.extent = {width, height, 1};
    info.mipLevels = levels;
    info.arrayLayers = 1;
    info.samples = VK_SAMPLE_COUNT_1_BIT;
    info.tiling = VK_IMAGE_TILING_OPTIMAL;
    info.usage = usage;
    info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    VK_CHECK(vkCreateImage(g.device, &info, nullptr, &img.image));
    VkMemoryRequirements req;
    vkGetImageMemoryRequirements(g.device, img.image, &req);
    img.memory = allocate(req, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    VK_CHECK(vkBindImageMemory(g.device, img.image, img.memory, 0));
    VkImageViewCreateInfo view{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    view.image = img.image;
    view.viewType = VK_IMAGE_VIEW_TYPE_2D;
    view.format = format;
    view.subresourceRange = {static_cast<VkImageAspectFlags>(depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT), 0, levels, 0, 1};
    VK_CHECK(vkCreateImageView(g.device, &view, nullptr, &img.view));
    return img;
}

void destroy_image(Image& img) {
    if (img.view) vkDestroyImageView(g.device, img.view, nullptr);
    if (img.image) vkDestroyImage(g.device, img.image, nullptr);
    if (img.memory) vkFreeMemory(g.device, img.memory, nullptr);
    img = Image{};
}

Frame& frame() { return g.frames[g.frame_index]; }

// Every transition waits for all earlier work: simple and correct, and the RSX draws are few.
// SIMPSONS_VK_DEBUG: words that turn renderer parts off, to find which one a GPU-specific glitch comes from
// (options.txt on Android). barrier: a full memory barrier before every pass. nortt: render targets are not
// sampled. nodepthtex: depth buffers are not sampled. nopoints, nolines: those draws are skipped. noclear: clears
// inside a pass are skipped. nochannels: clears of some colour channels only (alpha) are skipped. clearimage:
// clears are done outside the pass on the whole image (ignores the scissor). nobias:
// no polygon offset.
bool debug_flag(const char* word) {
    static const std::string flags = std::getenv("SIMPSONS_VK_DEBUG") ? std::getenv("SIMPSONS_VK_DEBUG") : "";
    return !flags.empty() && flags.find(word) != std::string::npos;
}

void end_pass();

void transition(VkCommandBuffer cmd, Image& img, VkImageLayout layout) {
    // Same layout still needs a barrier when it is written (a clear then a copy into the same image raced: the
    // synchronisation validation layer found it). Read-only layouts need none.
    if (img.layout == layout && layout != VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL) return;
    end_pass();  // no barriers inside the render pass
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    b.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    b.oldLayout = img.layout;
    b.newLayout = layout;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = img.image;
    b.subresourceRange = {img.aspect, 0, img.levels, 0, 1};
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0,
                         nullptr, 1, &b);
    img.layout = layout;
}

// --- Frames ---------------------------------------------------------------------------------------------------

void begin_frame() {
    Frame& f = frame();
    if (f.recording) return;
    if (f.submitted) {
        vkWaitForFences(g.device, 1, &f.fence, VK_TRUE, UINT64_MAX);
        f.submitted = false;
    }
    vkResetFences(g.device, 1, &f.fence);
    for (auto& img : f.garbage) destroy_image(img);
    f.garbage.clear();
    vkResetCommandPool(g.device, f.pool, 0);
    vkResetDescriptorPool(g.device, f.descriptors, 0);
    f.ring_used = 0;
    f.sets_used = 0;
    uint32_t* nan_counter = reinterpret_cast<uint32_t*>(f.ring_ptr + kNanCounterAt);
    for (int i = 0; i < 3; i++) g.nan_vertices[i] += nan_counter[i], nan_counter[i] = 0;
    VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    VK_CHECK(vkBeginCommandBuffer(f.cmd, &begin));
    f.recording = true;
}

void end_pass() {
    if (!g.in_pass) return;
    vkCmdEndRenderPass(frame().cmd);
    g.in_pass = false;
}

// Submits the frame's work; `wait_acquire` and `signal` connect it to the swapchain.
void submit_frame(bool wait_acquire, VkSemaphore signal = VK_NULL_HANDLE) {
    Frame& f = frame();
    if (!f.recording) begin_frame();
    end_pass();
    VK_CHECK(vkEndCommandBuffer(f.cmd));
    VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    VkPipelineStageFlags stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
    submit.commandBufferCount = 1;
    submit.pCommandBuffers = &f.cmd;
    if (wait_acquire) {
        submit.waitSemaphoreCount = 1;
        submit.pWaitSemaphores = &f.acquired;
        submit.pWaitDstStageMask = &stage;
    }
    if (signal) {
        submit.signalSemaphoreCount = 1;
        submit.pSignalSemaphores = &signal;
    }
    VK_CHECK(vkQueueSubmit(g.queue, 1, &submit, f.fence));
    f.recording = false;
    f.submitted = true;
}

void next_frame() {
    g.frame_index = (g.frame_index + 1) % kFrames;
    g.frame_number++;
}

// Submits what was recorded and waits for it, then carries on in a fresh frame (ring buffer or descriptors full).
void flush_and_wait() {
    submit_frame(false);
    Frame& f = frame();
    vkWaitForFences(g.device, 1, &f.fence, VK_TRUE, UINT64_MAX);
    next_frame();
    begin_frame();
}

// Space in this frame's upload buffer; nullptr if the frame is out of room (the caller then flushes).
uint8_t* ring_alloc(VkDeviceSize size, VkDeviceSize align, VkDeviceSize* offset) {
    Frame& f = frame();
    VkDeviceSize at = (f.ring_used + align - 1) & ~(align - 1);
    if (at + size > kNanCounterAt) return nullptr;
    f.ring_used = at + size;
    *offset = at;
    return f.ring_ptr + at;
}

uint8_t* ring_alloc_or_flush(VkDeviceSize size, VkDeviceSize align, VkDeviceSize* offset) {
    if (uint8_t* p = ring_alloc(size, align, offset)) return p;
    report_once("upload buffer full: flushing mid-frame");
    end_pass();
    flush_and_wait();
    return ring_alloc(size, align, offset);
}

// --- Swapchain ----------------------------------------------------------------------------------------------

void create_swapchain() {
    VkSurfaceCapabilitiesKHR caps;
    vkGetPhysicalDeviceSurfaceCapabilitiesKHR(g.gpu, g.surface, &caps);
    VkExtent2D extent = caps.currentExtent;
    if (extent.width == UINT32_MAX) extent = {1280, 720};
    if (extent.width == 0 || extent.height == 0) return;  // minimised
    uint32_t count = 0;
    vkGetPhysicalDeviceSurfaceFormatsKHR(g.gpu, g.surface, &count, nullptr);
    std::vector<VkSurfaceFormatKHR> formats(count);
    vkGetPhysicalDeviceSurfaceFormatsKHR(g.gpu, g.surface, &count, formats.data());
    VkSurfaceFormatKHR format = formats[0];
    for (auto& f : formats)
        if (f.format == VK_FORMAT_B8G8R8A8_UNORM || f.format == VK_FORMAT_R8G8B8A8_UNORM) { format = f; break; }
    vkGetPhysicalDeviceSurfacePresentModesKHR(g.gpu, g.surface, &count, nullptr);
    std::vector<VkPresentModeKHR> modes(count);
    vkGetPhysicalDeviceSurfacePresentModesKHR(g.gpu, g.surface, &count, modes.data());
    VkPresentModeKHR mode = VK_PRESENT_MODE_FIFO_KHR;
    for (auto m : modes)
        if (m == VK_PRESENT_MODE_MAILBOX_KHR) mode = m;  // the RSX already paces flips at 60 Hz

    VkSwapchainCreateInfoKHR info{VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
    info.surface = g.surface;
    info.minImageCount = std::max(caps.minImageCount, 3u);
    if (caps.maxImageCount) info.minImageCount = std::min(info.minImageCount, caps.maxImageCount);
    info.imageFormat = format.format;
    info.imageColorSpace = format.colorSpace;
    info.imageExtent = extent;
    info.imageArrayLayers = 1;
    info.imageUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    info.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    // Identity where it can be: the system compositor turns the picture for a rotated screen.
    info.preTransform = (caps.supportedTransforms & VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR) ? VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR
                                                                                           : caps.currentTransform;
    info.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    if (!(caps.supportedCompositeAlpha & info.compositeAlpha))  // Android often offers only INHERIT
        info.compositeAlpha = static_cast<VkCompositeAlphaFlagBitsKHR>(caps.supportedCompositeAlpha & -caps.supportedCompositeAlpha);
    info.presentMode = mode;
    info.clipped = VK_TRUE;
    info.oldSwapchain = g.swapchain;
    VkSwapchainKHR swapchain = VK_NULL_HANDLE;
    VK_CHECK(vkCreateSwapchainKHR(g.device, &info, nullptr, &swapchain));
    if (g.swapchain) vkDestroySwapchainKHR(g.device, g.swapchain, nullptr);
    g.swapchain = swapchain;
    g.swapchain_format = format.format;
    g.swapchain_extent = extent;
    vkGetSwapchainImagesKHR(g.device, g.swapchain, &count, nullptr);
    g.swapchain_images.resize(count);
    vkGetSwapchainImagesKHR(g.device, g.swapchain, &count, g.swapchain_images.data());
    g.swapchain_layouts.assign(count, VK_IMAGE_LAYOUT_UNDEFINED);
    for (VkSemaphore sem : g.swapchain_rendered) vkDestroySemaphore(g.device, sem, nullptr);
    g.swapchain_rendered.assign(count, VK_NULL_HANDLE);
    VkSemaphoreCreateInfo si{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    for (auto& sem : g.swapchain_rendered) VK_CHECK(vkCreateSemaphore(g.device, &si, nullptr, &sem));
}

void recreate_swapchain() {
    vkDeviceWaitIdle(g.device);
    create_swapchain();
}

// --- Shaders and pipelines ----------------------------------------------------------------------------------

FILE* open_file(const std::filesystem::path& path, const char* mode) {
#ifdef _WIN32
    return _wfopen(path.c_str(), mode[0] == 'r' ? L"rb" : L"wb");
#else
    return std::fopen(path.c_str(), mode);
#endif
}

VkShaderModule compile(const std::string& glsl, bool vertex, uint64_t key) {
    // SPIR-V already compiled in an earlier run (data/shader_cache, named by a hash of the GLSL): compiling the
    // shaders of an effect seen for the first time took up to 60 ms, a visible hitch.
    std::filesystem::path cached;
    if (!rt::g_data_dir.empty()) {
        char file[48];
        std::snprintf(file, sizeof(file), "%s_%016llx.spv", vertex ? "vp" : "fp",
                      static_cast<unsigned long long>(hash_bytes(glsl.data(), glsl.size())));
        cached = rt::g_data_dir / "shader_cache" / file;
        if (FILE* f = open_file(cached, "rb")) {
            std::vector<uint32_t> code(4096);
            size_t n = 0, got;
            while ((got = std::fread(code.data() + n, 4, code.size() - n, f)) > 0)
                if ((n += got) == code.size()) code.resize(2 * n);
            std::fclose(f);
            VkShaderModuleCreateInfo info{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
            info.codeSize = 4 * n;
            info.pCode = code.data();
            VkShaderModule module = VK_NULL_HANDLE;
            if (n > 5 && code[0] == 0x07230203 && vkCreateShaderModule(g.device, &info, nullptr, &module) == VK_SUCCESS)
                return module;
        }
    }
    shaderc_compile_options_t options = shaderc_compile_options_initialize();
    shaderc_compile_options_set_target_env(options, shaderc_target_env_vulkan, shaderc_env_version_vulkan_1_1);
    shaderc_compile_options_set_optimization_level(options, shaderc_optimization_level_performance);
    char name[64];
    std::snprintf(name, sizeof(name), "%s_%016llx", vertex ? "vp" : "fp", static_cast<unsigned long long>(key));
    shaderc_compilation_result_t result =
        shaderc_compile_into_spv(g.compiler, glsl.c_str(), glsl.size(),
                                 vertex ? shaderc_vertex_shader : shaderc_fragment_shader, name, "main", options);
    VkShaderModule module = VK_NULL_HANDLE;
    if (shaderc_result_get_compilation_status(result) == shaderc_compilation_status_success) {
        VkShaderModuleCreateInfo info{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        info.codeSize = shaderc_result_get_length(result);
        info.pCode = reinterpret_cast<const uint32_t*>(shaderc_result_get_bytes(result));
        VK_CHECK(vkCreateShaderModule(g.device, &info, nullptr, &module));
        if (!cached.empty()) {
            std::error_code ec;
            std::filesystem::create_directories(cached.parent_path(), ec);
            std::filesystem::path tmp = cached;
            tmp += ".tmp";
            if (FILE* f = open_file(tmp, "wb")) {
                bool ok = std::fwrite(info.pCode, 1, info.codeSize, f) == info.codeSize;
                ok = std::fclose(f) == 0 && ok;
                if (ok) std::filesystem::rename(tmp, cached, ec);  // whole files only, even if the game is closed now
                else std::filesystem::remove(tmp, ec);
            }
        }
    } else {
        g.shader_failures++;
        log("Vulkan renderer: %s does not compile:\n%s\n%s", name, shaderc_result_get_error_message(result), glsl.c_str());
    }
    shaderc_result_release(result);
    shaderc_compile_options_release(options);
    return module;
}

VkRenderPass render_pass(VkFormat color, uint32_t colors, VkFormat depth) {
    uint64_t key = (static_cast<uint64_t>(color) << 32) ^ (static_cast<uint64_t>(colors) << 60) ^ static_cast<uint32_t>(depth);
    auto it = g.render_passes.find(key);
    if (it != g.render_passes.end()) return it->second;
    VkAttachmentDescription att[5]{};
    VkAttachmentReference color_ref[4];
    VkAttachmentReference depth_ref{0, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};
    VkSubpassDescription sub{};
    sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    uint32_t n = 0;
    for (uint32_t i = 0; color != VK_FORMAT_UNDEFINED && i < colors; i++) {  // MRT targets share the surface format
        att[n].format = color;
        att[n].samples = VK_SAMPLE_COUNT_1_BIT;
        att[n].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
        att[n].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        att[n].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        att[n].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        att[n].initialLayout = att[n].finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        color_ref[i] = {n++, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
        sub.colorAttachmentCount = i + 1;
        sub.pColorAttachments = color_ref;
    }
    if (depth != VK_FORMAT_UNDEFINED) {
        att[n].format = depth;
        att[n].samples = VK_SAMPLE_COUNT_1_BIT;
        att[n].loadOp = att[n].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
        att[n].storeOp = att[n].stencilStoreOp = VK_ATTACHMENT_STORE_OP_STORE;
        att[n].initialLayout = att[n].finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
        depth_ref.attachment = n++;
        sub.pDepthStencilAttachment = &depth_ref;
    }
    VkRenderPassCreateInfo info{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
    info.attachmentCount = n;
    info.pAttachments = att;
    info.subpassCount = 1;
    info.pSubpasses = &sub;
    // Passes on the same targets follow each other with no barrier (the layout does not change), so the pass
    // must order itself after earlier writes and before later reads. Without this a tiling GPU (the Thor's
    // Adreno) loads some screen tiles before the previous pass has stored them: bands of stale pixels and
    // z-fighting stripes. NVIDIA happened to run them in order.
    const VkPipelineStageFlags stages = VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT;
    const VkAccessFlags access = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                                 VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT |
                                 VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
    VkSubpassDependency deps[2] = {  // not by region: the next pass may read any pixel
        {VK_SUBPASS_EXTERNAL, 0, stages, VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT, access, access, 0},
        {0, VK_SUBPASS_EXTERNAL, VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT, stages, access, access, 0},
    };
    info.dependencyCount = 2;
    info.pDependencies = deps;
    VkRenderPass rp = VK_NULL_HANDLE;
    VK_CHECK(vkCreateRenderPass(g.device, &info, nullptr, &rp));
    g.render_passes[key] = rp;
    return rp;
}

VkBlendFactor blend_factor(uint32_t f) {
    switch (f) {
    case 0: return VK_BLEND_FACTOR_ZERO;
    case 1: return VK_BLEND_FACTOR_ONE;
    case 0x300: return VK_BLEND_FACTOR_SRC_COLOR;
    case 0x301: return VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
    case 0x302: return VK_BLEND_FACTOR_SRC_ALPHA;
    case 0x303: return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    case 0x304: return VK_BLEND_FACTOR_DST_ALPHA;
    case 0x305: return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
    case 0x306: return VK_BLEND_FACTOR_DST_COLOR;
    case 0x307: return VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
    case 0x308: return VK_BLEND_FACTOR_SRC_ALPHA_SATURATE;
    case 0x8001: return VK_BLEND_FACTOR_CONSTANT_COLOR;
    case 0x8002: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR;
    case 0x8003: return VK_BLEND_FACTOR_CONSTANT_ALPHA;
    case 0x8004: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA;
    default: return VK_BLEND_FACTOR_ONE;
    }
}

VkBlendOp blend_op(uint32_t e) {
    switch (e) {
    case 0x8007: return VK_BLEND_OP_MIN;
    case 0x8008: return VK_BLEND_OP_MAX;
    case 0x800A: case 0xF005: return VK_BLEND_OP_SUBTRACT;
    case 0x800B: case 0xF006: return VK_BLEND_OP_REVERSE_SUBTRACT;
    default: return VK_BLEND_OP_ADD;
    }
}

VkCompareOp compare_op(uint32_t f) { return static_cast<VkCompareOp>(f >= 0x200 && f <= 0x207 ? f - 0x200 : 7); }

VkStencilOp stencil_op(uint32_t op) {
    switch (op) {
    case 0: return VK_STENCIL_OP_ZERO;
    case 0x1E00: return VK_STENCIL_OP_KEEP;
    case 0x1E01: return VK_STENCIL_OP_REPLACE;
    case 0x1E02: return VK_STENCIL_OP_INCREMENT_AND_CLAMP;
    case 0x1E03: return VK_STENCIL_OP_DECREMENT_AND_CLAMP;
    case 0x150A: return VK_STENCIL_OP_INVERT;
    case 0x8507: return VK_STENCIL_OP_INCREMENT_AND_WRAP;
    case 0x8508: return VK_STENCIL_OP_DECREMENT_AND_WRAP;
    default: return VK_STENCIL_OP_KEEP;
    }
}

struct PipelineDesc {
    VkShaderModule vs, fs;
    uint32_t inputs;        // attribute locations the vertex program reads
    uint32_t array_inputs;  // of those, the ones fed per vertex (the rest are constants, stride 0)
    VkPrimitiveTopology topology;
    VkRenderPass pass;
    bool has_color, has_depth, has_stencil;
    uint32_t colors;  // colour attachments (MRT)
    uint32_t blend_enable, sfactor, dfactor, equation, color_mask;
    uint32_t depth_test, depth_func, depth_mask;
    uint32_t stencil_test, stencil_func, stencil_ref, stencil_func_mask, stencil_mask, sfail, szfail, szpass;
    uint32_t cull_enable, cull_face, front_face;
    uint32_t blend_color;
    uint32_t depth_bias, depth_bias_scale;  // float bits; both 0 without polygon offset
};

VkPipeline pipeline(const PipelineDesc& d) {
    uint64_t key = hash_bytes(&d, sizeof(d));
    auto it = g.pipelines.find(key);
    if (it != g.pipelines.end()) return it->second;

    VkPipelineShaderStageCreateInfo stages[2]{};
    stages[0].sType = stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    stages[0].module = d.vs;
    stages[0].pName = "main";
    stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    stages[1].module = d.fs;
    stages[1].pName = "main";

    VkVertexInputBindingDescription bindings[16];
    VkVertexInputAttributeDescription attributes[16];
    uint32_t n = 0;
    for (uint32_t i = 0; i < 16; i++) {
        if (!(d.inputs & (1u << i))) continue;
        bindings[n] = {i, (d.array_inputs & (1u << i)) ? 16u : 0u, VK_VERTEX_INPUT_RATE_VERTEX};
        attributes[n] = {i, i, VK_FORMAT_R32G32B32A32_SFLOAT, 0};
        n++;
    }
    VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    vi.vertexBindingDescriptionCount = n;
    vi.pVertexBindingDescriptions = bindings;
    vi.vertexAttributeDescriptionCount = n;
    vi.pVertexAttributeDescriptions = attributes;

    VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    ia.topology = d.topology;

    VkPipelineViewportStateCreateInfo vp{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    vp.viewportCount = vp.scissorCount = 1;

    VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    rs.polygonMode = VK_POLYGON_MODE_FILL;
    rs.lineWidth = 1.0f;
    rs.cullMode = VK_CULL_MODE_NONE;
    if (d.cull_enable) {
        rs.cullMode = d.cull_face == 0x404 ? VK_CULL_MODE_FRONT_BIT
                    : d.cull_face == 0x408 ? VK_CULL_MODE_FRONT_AND_BACK
                                           : VK_CULL_MODE_BACK_BIT;
    }
    rs.frontFace = d.front_face == 0x900 ? VK_FRONT_FACE_CLOCKWISE : VK_FRONT_FACE_COUNTER_CLOCKWISE;
    if (d.depth_bias || d.depth_bias_scale) {  // polygon offset: the same units as OpenGL's (and the RSX's)
        rs.depthBiasEnable = !debug_flag("nobias");
        std::memcpy(&rs.depthBiasConstantFactor, &d.depth_bias, 4);
        std::memcpy(&rs.depthBiasSlopeFactor, &d.depth_bias_scale, 4);
    }

    VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;

    VkPipelineDepthStencilStateCreateInfo ds{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    if (d.has_depth) {
        ds.depthTestEnable = d.depth_test ? VK_TRUE : VK_FALSE;
        ds.depthWriteEnable = d.depth_test && d.depth_mask ? VK_TRUE : VK_FALSE;
        ds.depthCompareOp = compare_op(d.depth_func);
        if (d.has_stencil && d.stencil_test) {
            ds.stencilTestEnable = VK_TRUE;
            VkStencilOpState s{};
            s.failOp = stencil_op(d.sfail);
            s.depthFailOp = stencil_op(d.szfail);
            s.passOp = stencil_op(d.szpass);
            s.compareOp = compare_op(d.stencil_func);
            s.compareMask = d.stencil_func_mask & 0xFF;
            s.writeMask = d.stencil_mask & 0xFF;
            s.reference = d.stencil_ref & 0xFF;
            ds.front = ds.back = s;
        }
    }

    VkPipelineColorBlendAttachmentState blend{};
    if (d.blend_enable & 1) {
        blend.blendEnable = VK_TRUE;
        blend.srcColorBlendFactor = blend_factor(d.sfactor & 0xFFFF);
        blend.srcAlphaBlendFactor = blend_factor(d.sfactor >> 16);
        blend.dstColorBlendFactor = blend_factor(d.dfactor & 0xFFFF);
        blend.dstAlphaBlendFactor = blend_factor(d.dfactor >> 16);
        blend.colorBlendOp = blend_op(d.equation & 0xFFFF);
        blend.alphaBlendOp = blend_op(d.equation >> 16);
    }
    if (d.color_mask & 0x00FF0000) blend.colorWriteMask |= VK_COLOR_COMPONENT_R_BIT;
    if (d.color_mask & 0x0000FF00) blend.colorWriteMask |= VK_COLOR_COMPONENT_G_BIT;
    if (d.color_mask & 0x000000FF) blend.colorWriteMask |= VK_COLOR_COMPONENT_B_BIT;
    if (d.color_mask & 0xFF000000) blend.colorWriteMask |= VK_COLOR_COMPONENT_A_BIT;
    VkPipelineColorBlendStateCreateInfo cb{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    VkPipelineColorBlendAttachmentState blends[4] = {blend, blend, blend, blend};  // shortcut: one blend state for all MRT targets
    cb.attachmentCount = d.has_color ? d.colors : 0;
    cb.pAttachments = blends;
    uint32_t c = d.blend_color;
    cb.blendConstants[0] = ((c >> 16) & 0xFF) / 255.0f;
    cb.blendConstants[1] = ((c >> 8) & 0xFF) / 255.0f;
    cb.blendConstants[2] = (c & 0xFF) / 255.0f;
    cb.blendConstants[3] = (c >> 24) / 255.0f;

    VkDynamicState dynamic[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dyn{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    dyn.dynamicStateCount = 2;
    dyn.pDynamicStates = dynamic;

    VkGraphicsPipelineCreateInfo info{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    info.stageCount = 2;
    info.pStages = stages;
    info.pVertexInputState = &vi;
    info.pInputAssemblyState = &ia;
    info.pViewportState = &vp;
    info.pRasterizationState = &rs;
    info.pMultisampleState = &ms;
    info.pDepthStencilState = &ds;
    info.pColorBlendState = &cb;
    info.pDynamicState = &dyn;
    info.layout = g.pipeline_layout;
    info.renderPass = d.pass;
    VkPipeline p = VK_NULL_HANDLE;
    VK_CHECK(vkCreateGraphicsPipelines(g.device, g.pipeline_cache, 1, &info, nullptr, &p));
    g.pipelines[key] = p;
    g.pipelines_built++;
    return p;
}

// --- Render targets -----------------------------------------------------------------------------------------

VkFormat color_format(uint32_t f) {
    switch (f) {
    case 9: return VK_FORMAT_R8_UNORM;
    case 0xA: return VK_FORMAT_R8G8_UNORM;
    case 0xB: return VK_FORMAT_R16G16B16A16_SFLOAT;
    case 0xC: return VK_FORMAT_R32G32B32A32_SFLOAT;
    case 0xD: return VK_FORMAT_R32_SFLOAT;
    default: return VK_FORMAT_R8G8B8A8_UNORM;
    }
}

std::unordered_map<uint64_t, std::unordered_map<uint32_t, VkImageView>> g_target_views;  // by image handle

RenderTarget* target(bool depth, uint32_t address, uint32_t rsx_format, VkFormat format, uint32_t width, uint32_t height) {
    auto& map = depth ? g.depth_targets : g.color_targets;
    auto& slot = map[address];
    if (slot && (slot->image.format != format || slot->image.width < width || slot->image.height < height)) {
        flush_and_wait();  // recorded work may still use the framebuffers destroyed below
        frame().garbage.push_back(slot->image);
        // Its sampling views go too: a new image can get the same handle (the Thor's driver reuses them), and
        // the old views would then read freed memory.
        auto views = g_target_views.find(reinterpret_cast<uint64_t>(slot->image.image));
        if (views != g_target_views.end()) {
            for (auto& v : views->second) vkDestroyImageView(g.device, v.second, nullptr);
            g_target_views.erase(views);
        }
        for (auto it = g.framebuffers.begin(); it != g.framebuffers.end();) {  // they may use the old view
            vkDestroyFramebuffer(g.device, it->second, nullptr);
            it = g.framebuffers.erase(it);
        }
        slot.reset();
    }
    if (!slot) {
        end_pass();
        slot = std::make_unique<RenderTarget>();
        VkImageUsageFlags usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        usage |= depth ? VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT : VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
        slot->image = create_image(format, std::max(width, 1u), std::max(height, 1u), 1, usage);
        slot->address = address;
        slot->rsx_format = rsx_format;
        slot->depth = depth;
        // Fresh targets start cleared (guest memory is not read back into them).
        VkCommandBuffer cmd = frame().cmd;
        transition(cmd, slot->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        VkImageSubresourceRange range{slot->image.aspect, 0, 1, 0, 1};
        if (depth) {
            VkClearDepthStencilValue v{1.0f, 0};
            vkCmdClearDepthStencilImage(cmd, slot->image.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &v, 1, &range);
        } else {
            VkClearColorValue v{};
            vkCmdClearColorImage(cmd, slot->image.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &v, 1, &range);
        }
    }
    slot->rsx_format = rsx_format;
    slot->last_used = g.frame_number;
    return slot.get();
}

struct Surface {
    RenderTarget* color = nullptr;           // attachment 0
    RenderTarget* mrt[3] = {};               // colour targets B, C, D after A (MRT), attachments 1..
    uint32_t colors = 0;                     // colour attachments
    RenderTarget* depth = nullptr;
    uint32_t width = 0, height = 0;          // clip size from the origin
    uint32_t clip_x = 0, clip_y = 0, clip_w = 0, clip_h = 0;
};

// The surface the registers describe (colour target A and the depth buffer), its targets created if needed.
// Must be called outside a render pass when a target may be created.
Surface surface(const GpuState& s, bool need_targets) {
    Surface out;
    uint32_t ch = reg(s, SURFACE_CLIP_HORIZONTAL), cv = reg(s, SURFACE_CLIP_VERTICAL);
    out.clip_x = ch & 0xFFFF;
    out.clip_w = ch >> 16;
    out.clip_y = cv & 0xFFFF;
    out.clip_h = cv >> 16;
    out.width = out.clip_x + out.clip_w;
    out.height = out.clip_y + out.clip_h;
    if (!need_targets || !out.width || !out.height) return out;
    uint32_t format = reg(s, SURFACE_FORMAT);
    uint32_t cf = format & 0x1F, df = (format >> 5) & 7;
    uint32_t targets = reg(s, SURFACE_COLOR_TARGET);
    // MRT: 0x13 = A and B, 0x17 = A to C, 0x1F = A to D.
    uint32_t mrt = targets == 0x13 ? 1 : targets == 0x17 ? 2 : targets == 0x1F ? 3 : 0;
    if (targets > 2 && !mrt) report_once("colour target setting 0x" + std::to_string(targets) + " is not done yet");
    if (targets == 2) {
        out.color = target(false, surface_address(reg(s, CONTEXT_DMA_COLOR_B), reg(s, SURFACE_COLOR_BOFFSET)), cf,
                           color_format(cf), out.width, out.height);
    } else if (targets != 0) {
        out.color = target(false, surface_address(reg(s, CONTEXT_DMA_COLOR_A), reg(s, SURFACE_COLOR_AOFFSET)), cf,
                           color_format(cf), out.width, out.height);
    }
    static const uint32_t mrt_dma[3] = {CONTEXT_DMA_COLOR_B, CONTEXT_DMA_COLOR_C, CONTEXT_DMA_COLOR_D};
    static const uint32_t mrt_offset[3] = {SURFACE_COLOR_BOFFSET, SURFACE_COLOR_COFFSET, SURFACE_COLOR_DOFFSET};
    for (uint32_t i = 0; i < mrt; i++)
        out.mrt[i] = target(false, surface_address(reg(s, mrt_dma[i]), reg(s, mrt_offset[i])), cf, color_format(cf),
                            out.width, out.height);
    out.colors = out.color ? 1 + mrt : 0;
    if (df) {
        VkFormat vf = df == 1 ? VK_FORMAT_D16_UNORM : g.depth24_format;
        out.depth = target(true, surface_address(reg(s, CONTEXT_DMA_ZETA), reg(s, SURFACE_ZETA_OFFSET)), df, vf,
                           out.width, out.height);
    }
    return out;
}

void begin_pass(const Surface& sf) {
    uint64_t key = mix(mix(reinterpret_cast<uint64_t>(sf.color), reinterpret_cast<uint64_t>(sf.depth)),
                       (static_cast<uint64_t>(sf.width) << 32) | sf.height);
    for (uint32_t i = 0; i + 1 < sf.colors; i++) key = mix(key, reinterpret_cast<uint64_t>(sf.mrt[i]));
    if (g.in_pass && g.pass_key == key) return;
    end_pass();
    VkCommandBuffer cmd = frame().cmd;
    if (debug_flag("barrier")) {
        VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        mb.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
        mb.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &mb, 0, nullptr, 0, nullptr);
    }
    VkFormat cf = sf.color ? sf.color->image.format : VK_FORMAT_UNDEFINED;
    VkFormat df = sf.depth ? sf.depth->image.format : VK_FORMAT_UNDEFINED;
    if (sf.color) transition(cmd, sf.color->image, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    for (uint32_t i = 0; i + 1 < sf.colors; i++) transition(cmd, sf.mrt[i]->image, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    if (sf.depth) transition(cmd, sf.depth->image, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
    VkRenderPass rp = render_pass(cf, sf.colors, df);
    uint32_t w = sf.width, h = sf.height;
    if (sf.color) { w = std::min(w, sf.color->image.width); h = std::min(h, sf.color->image.height); }
    if (sf.depth) { w = std::min(w, sf.depth->image.width); h = std::min(h, sf.depth->image.height); }
    for (uint32_t i = 0; i + 1 < sf.colors; i++) { w = std::min(w, sf.mrt[i]->image.width); h = std::min(h, sf.mrt[i]->image.height); }
    VkFramebuffer& fb = g.framebuffers[mix(key, reinterpret_cast<uint64_t>(rp))];
    if (!fb) {
        VkImageView views[5];
        uint32_t n = 0;
        if (sf.color) views[n++] = sf.color->image.view;
        for (uint32_t i = 0; i + 1 < sf.colors; i++) views[n++] = sf.mrt[i]->image.view;
        if (sf.depth) views[n++] = sf.depth->image.view;
        VkFramebufferCreateInfo info{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
        info.renderPass = rp;
        info.attachmentCount = n;
        info.pAttachments = views;
        info.width = w;
        info.height = h;
        info.layers = 1;
        VK_CHECK(vkCreateFramebuffer(g.device, &info, nullptr, &fb));
    }
    VkRenderPassBeginInfo begin{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
    begin.renderPass = rp;
    begin.framebuffer = fb;
    begin.renderArea = {{0, 0}, {w, h}};
    vkCmdBeginRenderPass(cmd, &begin, VK_SUBPASS_CONTENTS_INLINE);
    g.in_pass = true;
    g.pass_key = key;
    g.pass = rp;
    g.pass_width = w;
    g.pass_height = h;
    g.pass_color = sf.color;
    for (uint32_t i = 0; i < 3; i++) g.pass_mrt[i] = i + 1 < sf.colors ? sf.mrt[i] : nullptr;
    g.pass_depth = sf.depth;
}

VkRect2D scissor_rect(const GpuState& s, const Surface& sf) {
    uint32_t sh = reg(s, SCISSOR_HORIZONTAL), sv = reg(s, SCISSOR_VERTICAL);
    int32_t x0 = std::max<int32_t>(sf.clip_x, sh & 0xFFFF), y0 = std::max<int32_t>(sf.clip_y, sv & 0xFFFF);
    int32_t x1 = std::min<int32_t>(sf.clip_x + sf.clip_w, (sh & 0xFFFF) + (sh >> 16));
    int32_t y1 = std::min<int32_t>(sf.clip_y + sf.clip_h, (sv & 0xFFFF) + (sv >> 16));
    x1 = std::min<int32_t>(x1, static_cast<int32_t>(g.pass_width));
    y1 = std::min<int32_t>(y1, static_cast<int32_t>(g.pass_height));
    if (x1 < x0) x1 = x0;
    if (y1 < y0) y1 = y0;
    return {{x0, y0}, {static_cast<uint32_t>(x1 - x0), static_cast<uint32_t>(y1 - y0)}};
}

// --- Textures -----------------------------------------------------------------------------------------------

// Morton order of the RSX's swizzled textures: x and y bits interleaved, x first, until one runs out.
uint32_t swizzle_offset(uint32_t x, uint32_t y, uint32_t log2w, uint32_t log2h) {
    uint32_t offset = 0, shift = 0;
    for (uint32_t i = 0; i < std::max(log2w, log2h); i++) {
        if (i < log2w) offset |= ((x >> i) & 1) << shift++;
        if (i < log2h) offset |= ((y >> i) & 1) << shift++;
    }
    return offset;
}

uint32_t log2u(uint32_t v) {
    uint32_t r = 0;
    while ((1u << r) < v) r++;
    return r;
}

// DXT decoders for GPUs without BC formats (most Android drivers).
void rgb565(uint16_t c, uint8_t out[4]) {
    out[0] = static_cast<uint8_t>(((c >> 11) & 31) * 255 / 31);
    out[1] = static_cast<uint8_t>(((c >> 5) & 63) * 255 / 63);
    out[2] = static_cast<uint8_t>((c & 31) * 255 / 31);
    out[3] = 255;
}

void decode_color_block(const uint8_t* b, uint8_t out[16][4], bool dxt1) {
    uint16_t c0 = static_cast<uint16_t>(b[0] | (b[1] << 8)), c1 = static_cast<uint16_t>(b[2] | (b[3] << 8));
    uint8_t pal[4][4];
    rgb565(c0, pal[0]);
    rgb565(c1, pal[1]);
    for (int k = 0; k < 3; k++) {
        if (c0 > c1 || !dxt1) {
            pal[2][k] = static_cast<uint8_t>((2 * pal[0][k] + pal[1][k]) / 3);
            pal[3][k] = static_cast<uint8_t>((pal[0][k] + 2 * pal[1][k]) / 3);
        } else {
            pal[2][k] = static_cast<uint8_t>((pal[0][k] + pal[1][k]) / 2);
            pal[3][k] = 0;
        }
    }
    pal[2][3] = 255;
    pal[3][3] = (dxt1 && c0 <= c1) ? 0 : 255;
    uint32_t idx = b[4] | (b[5] << 8) | (b[6] << 16) | (static_cast<uint32_t>(b[7]) << 24);
    for (int i = 0; i < 16; i++) std::memcpy(out[i], pal[(idx >> (2 * i)) & 3], 4);
}

void decode_dxt(const uint8_t* src, uint32_t width, uint32_t height, int kind, uint8_t* rgba) {
    uint32_t bw = (width + 3) / 4, bh = (height + 3) / 4, block = kind == 1 ? 8 : 16;
    for (uint32_t by = 0; by < bh; by++) {
        for (uint32_t bx = 0; bx < bw; bx++) {
            const uint8_t* b = src + (by * bw + bx) * block;
            uint8_t px[16][4];
            decode_color_block(kind == 1 ? b : b + 8, px, kind == 1);
            if (kind == 3) {
                for (int i = 0; i < 16; i++) px[i][3] = static_cast<uint8_t>(((b[i / 2] >> (4 * (i & 1))) & 15) * 17);
            } else if (kind == 5) {
                uint8_t a[8] = {b[0], b[1]};
                if (a[0] > a[1]) for (int i = 1; i < 7; i++) a[i + 1] = static_cast<uint8_t>(((7 - i) * a[0] + i * a[1]) / 7);
                else {
                    for (int i = 1; i < 5; i++) a[i + 1] = static_cast<uint8_t>(((5 - i) * a[0] + i * a[1]) / 5);
                    a[6] = 0;
                    a[7] = 255;
                }
                uint64_t bitsv = 0;
                for (int i = 0; i < 6; i++) bitsv |= static_cast<uint64_t>(b[2 + i]) << (8 * i);
                for (int i = 0; i < 16; i++) px[i][3] = a[(bitsv >> (3 * i)) & 7];
            }
            for (int i = 0; i < 16; i++) {
                uint32_t x = bx * 4 + i % 4, y = by * 4 + i / 4;
                if (x < width && y < height) std::memcpy(rgba + (size_t{y} * width + x) * 4, px[i], 4);
            }
        }
    }
}

// How a texture format is stored and uploaded. `native` gives, for the RSX's native A, R, G, B channels (the
// order the remap register uses), which component of the Vulkan image holds it.
struct TexFormat {
    VkFormat format = VK_FORMAT_UNDEFINED;
    uint32_t bpp = 0;      // bytes per texel; 0 for block formats
    int dxt = 0;           // 1, 3, 5
    int convert = 0;       // 0 copy, 1 bswap16 words, 2 bswap32 words, 3..5 packed 16-bit to RGBA8, 6 DXT to RGBA8
    VkComponentSwizzle native[4] = {VK_COMPONENT_SWIZZLE_A, VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_G, VK_COMPONENT_SWIZZLE_B};
};

bool tex_format(uint32_t base, TexFormat& t) {
    using S = VkComponentSwizzle;
    auto native = [&](S a, S r, S gg, S b) { t.native[0] = a; t.native[1] = r; t.native[2] = gg; t.native[3] = b; };
    const S R = VK_COMPONENT_SWIZZLE_R, G = VK_COMPONENT_SWIZZLE_G, B = VK_COMPONENT_SWIZZLE_B, A = VK_COMPONENT_SWIZZLE_A,
            ONE = VK_COMPONENT_SWIZZLE_ONE;
    switch (base) {
    case 0x81: t.format = VK_FORMAT_R8_UNORM; t.bpp = 1; native(R, R, R, R); return true;            // B8
    case 0x82: t.format = VK_FORMAT_R8G8B8A8_UNORM; t.bpp = 2; t.convert = 3; return true;           // A1R5G5B5
    case 0x83: t.format = VK_FORMAT_R8G8B8A8_UNORM; t.bpp = 2; t.convert = 4; return true;           // A4R4G4B4
    case 0x84: t.format = VK_FORMAT_R8G8B8A8_UNORM; t.bpp = 2; t.convert = 5; return true;           // R5G6B5
    case 0x85: t.format = VK_FORMAT_R8G8B8A8_UNORM; t.bpp = 4; native(R, G, B, A); return true;      // A8R8G8B8: bytes A R G B
    case 0x9E: t.format = VK_FORMAT_R8G8B8A8_UNORM; t.bpp = 4; native(ONE, G, B, A); return true;    // D8R8G8B8
    case 0x86: t.dxt = 1; break;
    case 0x87: t.dxt = 3; break;
    case 0x88: t.dxt = 5; break;
    case 0x8B: t.format = VK_FORMAT_R8G8_UNORM; t.bpp = 2; native(G, R, G, R); return true;           // G8B8 (bytes G, B)
    case 0x94: t.format = VK_FORMAT_R16_UNORM; t.bpp = 2; t.convert = 1; native(R, R, R, R); return true;   // X16
    case 0x95: t.format = VK_FORMAT_R16G16_UNORM; t.bpp = 4; t.convert = 1; native(G, R, G, R); return true; // Y16_X16
    case 0x9A: t.format = VK_FORMAT_R16G16B16A16_SFLOAT; t.bpp = 8; t.convert = 1; native(A, R, G, B); return true;
    case 0x9B: t.format = VK_FORMAT_R32G32B32A32_SFLOAT; t.bpp = 16; t.convert = 2; native(A, R, G, B); return true;
    case 0x9C: t.format = VK_FORMAT_R32_SFLOAT; t.bpp = 4; t.convert = 2; native(R, R, R, R); return true;  // X32_FLOAT
    case 0x9F: t.format = VK_FORMAT_R16G16_SFLOAT; t.bpp = 4; t.convert = 1; native(G, R, G, R); return true;
    default: return false;
    }
    // DXT
    if (g.bc_textures) {
        t.format = t.dxt == 1 ? VK_FORMAT_BC1_RGBA_UNORM_BLOCK : t.dxt == 3 ? VK_FORMAT_BC2_UNORM_BLOCK : VK_FORMAT_BC3_UNORM_BLOCK;
    } else {
        t.format = VK_FORMAT_R8G8B8A8_UNORM;
        t.convert = 6;
    }
    return true;
}

// Size in bytes of one level as stored in guest memory.
uint32_t level_size(const TexFormat& t, uint32_t w, uint32_t h, uint32_t pitch) {
    if (t.dxt) return ((w + 3) / 4) * ((h + 3) / 4) * (t.dxt == 1 ? 8 : 16);
    return pitch ? pitch * h : w * h * t.bpp;
}

// Copies one level from guest memory into `dst` in the layout Vulkan expects (rows of texels, or blocks).
void read_level(const TexFormat& t, const uint8_t* src, uint32_t w, uint32_t h, bool swizzled, uint32_t pitch, uint8_t* dst) {
    if (t.dxt) {
        if (t.convert == 6) decode_dxt(src, w, h, t.dxt, dst);
        else std::memcpy(dst, src, level_size(t, w, h, 0));
        return;
    }
    uint32_t bpp = t.bpp, lw = log2u(w), lh = log2u(h);
    uint32_t out_bpp = t.convert >= 3 ? 4 : bpp;
    for (uint32_t y = 0; y < h; y++) {
        for (uint32_t x = 0; x < w; x++) {
            const uint8_t* s = swizzled ? src + size_t{swizzle_offset(x, y, lw, lh)} * bpp : src + size_t{y} * pitch + size_t{x} * bpp;
            uint8_t* d = dst + (size_t{y} * w + x) * out_bpp;
            switch (t.convert) {
            case 0: std::memcpy(d, s, bpp); break;
            case 1: for (uint32_t i = 0; i < bpp; i += 2) { d[i] = s[i + 1]; d[i + 1] = s[i]; } break;
            case 2: for (uint32_t i = 0; i < bpp; i += 4) { d[i] = s[i + 3]; d[i + 1] = s[i + 2]; d[i + 2] = s[i + 1]; d[i + 3] = s[i]; } break;
            default: {
                uint32_t v = (s[0] << 8) | s[1];
                uint8_t r, gg, b, a;
                if (t.convert == 3) {
                    a = (v >> 15) ? 255 : 0; r = static_cast<uint8_t>(((v >> 10) & 31) * 255 / 31);
                    gg = static_cast<uint8_t>(((v >> 5) & 31) * 255 / 31); b = static_cast<uint8_t>((v & 31) * 255 / 31);
                } else if (t.convert == 4) {
                    a = static_cast<uint8_t>((v >> 12) * 17); r = static_cast<uint8_t>(((v >> 8) & 15) * 17);
                    gg = static_cast<uint8_t>(((v >> 4) & 15) * 17); b = static_cast<uint8_t>((v & 15) * 17);
                } else {
                    a = 255; r = static_cast<uint8_t>((v >> 11) * 255 / 31);
                    gg = static_cast<uint8_t>(((v >> 5) & 63) * 255 / 63); b = static_cast<uint8_t>((v & 31) * 255 / 31);
                }
                d[0] = r; d[1] = gg; d[2] = b; d[3] = a;
            }
            }
        }
    }
}

// Component mapping of a sampled view: the remap register picks, for each output channel A, R, G, B, a native
// channel or 0 or 1.
VkComponentMapping remap_view(const VkComponentSwizzle native[4], uint32_t remap) {
    VkComponentSwizzle out[4];
    for (int i = 0; i < 4; i++) {
        uint32_t from = (remap >> (2 * i)) & 3, op = (remap >> (8 + 2 * i)) & 3;
        out[i] = op == 0 ? VK_COMPONENT_SWIZZLE_ZERO : op == 1 ? VK_COMPONENT_SWIZZLE_ONE : native[from];
    }
    return {out[1], out[2], out[3], out[0]};
}

VkImageView view_for(Image& img, std::unordered_map<uint32_t, VkImageView>& views, VkComponentMapping m) {
    uint32_t key = m.r | (m.g << 8) | (m.b << 16) | (m.a << 24);
    auto it = views.find(key);
    if (it != views.end()) return it->second;
    VkImageViewCreateInfo info{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    info.image = img.image;
    info.viewType = VK_IMAGE_VIEW_TYPE_2D;
    info.format = img.format;
    info.components = m;
    info.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, img.levels, 0, 1};
    VkImageView view = VK_NULL_HANDLE;
    VK_CHECK(vkCreateImageView(g.device, &info, nullptr, &view));
    views[key] = view;
    return view;
}

VkSampler sampler(uint32_t address, uint32_t filter, uint32_t control0, uint32_t levels, bool shadow = false) {
    uint64_t key = mix(mix(mix(address, filter), (static_cast<uint64_t>(control0 & 0x7FFFFFF0) << 8) | levels), shadow);
    auto it = g.samplers.find(key);
    if (it != g.samplers.end()) return it->second;
    auto wrap = [](uint32_t w) {
        switch (w) {
        case 1: return VK_SAMPLER_ADDRESS_MODE_REPEAT;
        case 2: return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
        case 4: case 7: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
        case 6: case 8: return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
        default: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        }
    };
    VkSamplerCreateInfo info{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    uint32_t min = (filter >> 16) & 7, mag = (filter >> 24) & 7;
    info.magFilter = mag == 1 ? VK_FILTER_NEAREST : VK_FILTER_LINEAR;
    info.minFilter = (min == 1 || min == 3 || min == 5) ? VK_FILTER_NEAREST : VK_FILTER_LINEAR;
    info.mipmapMode = (min == 5 || min == 6) ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
    info.addressModeU = wrap(address & 0xF);
    info.addressModeV = wrap((address >> 8) & 0xF);
    info.addressModeW = wrap((address >> 16) & 0xF);
    info.minLod = 0.0f;
    info.maxLod = (min == 1 || min == 2) ? 0.25f : static_cast<float>(levels);
    info.borderColor = VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
    if (shadow) {  // the texture's zfunc (TEXTURE_ADDRESS bits 28-30) is in the same order as VkCompareOp
        info.compareEnable = VK_TRUE;
        info.compareOp = static_cast<VkCompareOp>((address >> 28) & 7);
        info.borderColor = VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE;
    }
    VkSampler s = VK_NULL_HANDLE;
    VK_CHECK(vkCreateSampler(g.device, &info, nullptr, &s));
    g.samplers[key] = s;
    return s;
}

bool is_depth_texture(uint32_t base_format) { return base_format >= 0x90 && base_format <= 0x93; }  // DEPTH24_D8 .. DEPTH16_FLOAT

struct BoundTexture {
    VkImageView view;
    VkSampler sampler;
};

// The texture bound to unit `i`, uploaded if needed. Called outside a render pass when it uploads (the caller
// ends the pass first if `needs_upload` says so).
BoundTexture texture(const GpuState& s, uint32_t i, uint32_t& dims) {
    BoundTexture none{g.dummy_view, g.dummy_sampler};
    uint32_t base = 0x20 * i;
    uint32_t offset = reg(s, TEXTURE_OFFSET + base), format = reg(s, TEXTURE_FORMAT + base);
    uint32_t control0 = reg(s, TEXTURE_CONTROL0 + base), rect = reg(s, TEXTURE_IMAGE_RECT + base);
    uint32_t remap = reg(s, TEXTURE_CONTROL1 + base), filter = reg(s, TEXTURE_FILTER + base);
    uint32_t address_mode = reg(s, TEXTURE_ADDRESS + base), control3 = reg(s, TEXTURE_CONTROL3 + 4 * i);
    if (!(control0 >> 31)) return none;
    uint32_t location = (format & 3) - 1;
    bool cube = (format >> 2) & 1;
    uint32_t dimension = (format >> 4) & 0xF;
    uint32_t fmt = (format >> 8) & 0xFF, levels = std::max(1u, format >> 16);
    uint32_t width = rect >> 16, height = rect & 0xFFFF;
    uint32_t addr = location_address(location, offset);
    if (!addr || !width || !height) return none;
    if (cube || dimension != 2) {
        report_once("cube, 1D and 3D textures are not done yet");
        return none;
    }
    dims &= ~(3u << (2 * i));
    if (fmt & 0x40) report_once("unnormalised texture coordinates are not done yet");
    bool linear = fmt & 0x20;
    uint32_t base_format = fmt & ~0x60u;

    // Render to texture.
    auto rt = g.color_targets.find(addr);
    if (rt != g.color_targets.end() && rt->second->last_used + 2 >= g.frame_number) {
        if (debug_flag("nortt")) return none;
        RenderTarget* t = rt->second.get();
        if (t == g.pass_color || t == g.pass_mrt[0] || t == g.pass_mrt[1] || t == g.pass_mrt[2]) {
            report_once("a draw samples its own render target");
            return none;
        }
        transition(frame().cmd, t->image, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        static const VkComponentSwizzle native_rgba[4] = {VK_COMPONENT_SWIZZLE_A, VK_COMPONENT_SWIZZLE_R,
                                                          VK_COMPONENT_SWIZZLE_G, VK_COMPONENT_SWIZZLE_B};
        VkImageView view = view_for(t->image, g_target_views[reinterpret_cast<uint64_t>(t->image.image)],
                                    remap_view(native_rgba, remap));
        return {view, sampler(address_mode, filter, control0, 1)};
    }
    // A depth buffer: its depth, compared with the coordinate's z when the texture has a zfunc (shadow maps).
    auto dt = g.depth_targets.find(addr);
    if (dt != g.depth_targets.end() && dt->second->last_used + 2 >= g.frame_number) {
        if (debug_flag("nodepthtex")) return none;
        RenderTarget* t = dt->second.get();
        transition(frame().cmd, t->image, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        return {t->image.view, sampler(address_mode, filter, control0, 1, is_depth_texture(base_format) && (address_mode >> 28 & 7))};
    }

    TexFormat tf;
    if (!tex_format(base_format, tf)) {
        char buf[64];
        std::snprintf(buf, sizeof(buf), "texture format 0x%02x is not done yet", base_format);
        report_once(buf);
        return none;
    }
    bool swizzled = !linear && !tf.dxt;
    if (linear) levels = 1;
    if (swizzled && ((width & (width - 1)) || (height & (height - 1)))) report_once("swizzled texture that is not a power of two");
    uint32_t pitch = linear ? (control3 & 0xFFFFF) : 0;
    if (linear && !pitch) pitch = width * tf.bpp;

    // Guest bytes of all levels.
    uint32_t total = 0;
    for (uint32_t l = 0, w = width, h = height; l < levels; l++, w = std::max(1u, w / 2), h = std::max(1u, h / 2))
        total += level_size(tf, w, h, l == 0 ? pitch : 0);
    uint64_t key = mix(mix(addr, format & 0xFFFFFFF0), mix(rect, pitch));
    auto& slot = g.textures[key];
    const uint8_t* src = ppu::host(addr);
    bool upload = false;
    if (!slot) {
        slot = std::make_unique<Texture>();
        VkFormat vf = tf.format;
        slot->image = create_image(vf, width, height, levels, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT);
        upload = true;
    }
    if (slot->checked_frame != g.frame_number) {
        slot->checked_frame = g.frame_number;
        uint64_t h = hash_bytes(src, total);
        if (h != slot->hash) {
            slot->hash = h;
            upload = true;
        }
    }
    slot->last_used = g.frame_number;
    if (upload) {
        end_pass();
        g.texture_uploads++;
        VkCommandBuffer cmd = frame().cmd;
        std::vector<VkBufferImageCopy> copies;
        const uint8_t* level_src = src;
        uint32_t texel = tf.convert >= 3 ? 4 : tf.bpp;
        for (uint32_t l = 0, w = width, h = height; l < levels; l++, w = std::max(1u, w / 2), h = std::max(1u, h / 2)) {
            uint32_t out_size = tf.dxt && tf.convert != 6 ? level_size(tf, w, h, 0) : w * h * texel;
            VkDeviceSize at = 0;
            uint8_t* dst = ring_alloc_or_flush(out_size, 16, &at);
            cmd = frame().cmd;
            if (!dst) return none;
            read_level(tf, level_src, w, h, swizzled, l == 0 ? pitch : w * tf.bpp, dst);
            VkBufferImageCopy c{};
            c.bufferOffset = at;
            c.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, l, 0, 1};
            c.imageExtent = {w, h, 1};
            copies.push_back(c);
            level_src += level_size(tf, w, h, l == 0 ? pitch : 0);
        }
        transition(cmd, slot->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        vkCmdCopyBufferToImage(cmd, frame().ring, slot->image.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                               static_cast<uint32_t>(copies.size()), copies.data());
    }
    transition(frame().cmd, slot->image, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    return {view_for(slot->image, slot->views, remap_view(tf.native, remap)), sampler(address_mode, filter, control0, levels)};
}

// --- Vertices -----------------------------------------------------------------------------------------------

// One attribute of one vertex as float4 (missing components 0, 0, 0, 1).
void fetch_attribute(uint32_t type, uint32_t size, const uint8_t* p, float out[4]) {
    out[0] = out[1] = out[2] = 0.0f;
    out[3] = 1.0f;
    switch (type) {
    case 1:  // S1: signed 16-bit normalised
        for (uint32_t i = 0; i < size; i++) {
            int16_t v = static_cast<int16_t>((p[2 * i] << 8) | p[2 * i + 1]);
            out[i] = (2.0f * v + 1.0f) / 65535.0f;
        }
        break;
    case 2:  // F
        for (uint32_t i = 0; i < size; i++) {
            uint32_t v = (static_cast<uint32_t>(p[4 * i]) << 24) | (p[4 * i + 1] << 16) | (p[4 * i + 2] << 8) | p[4 * i + 3];
            std::memcpy(&out[i], &v, 4);
        }
        break;
    case 3:  // SF: half float
        for (uint32_t i = 0; i < size; i++) {
            uint16_t h = static_cast<uint16_t>((p[2 * i] << 8) | p[2 * i + 1]);
            uint32_t sign = (h >> 15) & 1, exp = (h >> 10) & 31, man = h & 1023;
            float f = exp == 0 ? std::ldexp(static_cast<float>(man), -24)
                    : exp == 31 ? (man ? NAN : INFINITY)
                                : std::ldexp(static_cast<float>(man | 1024), static_cast<int>(exp) - 25);
            out[i] = sign ? -f : f;
        }
        break;
    case 4:  // UB: unsigned byte normalised
        for (uint32_t i = 0; i < size; i++) out[i] = p[i] / 255.0f;
        break;
    case 5:  // S32K: signed 16-bit
        for (uint32_t i = 0; i < size; i++) out[i] = static_cast<int16_t>((p[2 * i] << 8) | p[2 * i + 1]);
        break;
    case 6: {  // CMP: 11:11:10 signed normalised
        uint32_t v = (static_cast<uint32_t>(p[0]) << 24) | (p[1] << 16) | (p[2] << 8) | p[3];
        int32_t x = static_cast<int32_t>(v << 21) >> 21, y = static_cast<int32_t>((v >> 11) << 21) >> 21;
        int32_t z = static_cast<int32_t>(v) >> 22;
        out[0] = x / 1023.0f;
        out[1] = y / 1023.0f;
        out[2] = z / 511.0f;
        break;
    }
    case 7:  // UB256
        for (uint32_t i = 0; i < size; i++) out[i] = p[i];
        break;
    default: break;
    }
}

// The vertex numbers a draw uses, in order, per range; restarts split strips into separate ranges.
// Runs of vertex numbers, flat: run i is verts[ends[i-1] .. ends[i]). Reused across draws, so a draw allocates
// nothing (per-draw vectors were a third of the rsx thread in a fight).
struct VertexList {
    std::vector<uint32_t> verts, ends;
    uint32_t min = UINT32_MAX, max = 0;
    void clear() { verts.clear(); ends.clear(); min = UINT32_MAX; max = 0; }
    void end_run() { if (ends.empty() || ends.back() != verts.size()) ends.push_back(static_cast<uint32_t>(verts.size())); }
};

bool gather_vertices(const GpuState& s, const DrawCall& d, VertexList& out) {
    // A range holds at most 256 vertices or indices: longer primitives continue in the next range (a triangle
    // list of 300 vertices comes as ranges of 256 and 44), so contiguous ranges make one run.
    if (!d.indexed) {
        uint32_t next = UINT32_MAX;
        for (size_t r = 0; r < d.range_count; r++) {
            const DrawRange& range = d.ranges[r];
            if (range.first != next) out.end_run();
            for (uint32_t i = 0; i < range.count; i++) out.verts.push_back(range.first + i);
            next = range.first + range.count;
            if (range.count) {
                out.min = std::min(out.min, range.first);
                out.max = std::max(out.max, next - 1);
            }
        }
        out.end_run();
        return true;
    }
    uint32_t dma = reg(s, INDEX_ARRAY_DMA);
    uint32_t base = location_address(dma & 0xF, reg(s, INDEX_ARRAY_ADDRESS));
    bool u16 = ((dma >> 4) & 0xF) == 1;
    bool restart = reg(s, RESTART_INDEX_ENABLE) & 1;
    uint32_t restart_index = reg(s, RESTART_INDEX);
    if (!base) return false;
    uint32_t next = UINT32_MAX;
    for (size_t r = 0; r < d.range_count; r++) {
        if (d.ranges[r].first != next) out.end_run();
        next = d.ranges[r].first + d.ranges[r].count;
        for (uint32_t i = 0; i < d.ranges[r].count; i++) {
            uint32_t at = d.ranges[r].first + i;
            uint32_t v = u16 ? ppu::read16(base + 2 * at) : ppu::read32(base + 4 * at);
            if (restart && v == restart_index) {
                out.end_run();
                continue;
            }
            out.min = std::min(out.min, v);
            out.max = std::max(out.max, v);
            out.verts.push_back(v);
        }
    }
    out.end_run();
    return true;
}

// Every primitive type as a list (points, lines or triangles) of vertex numbers relative to `base`.
VkPrimitiveTopology build_indices(uint32_t prim, const VertexList& vl, std::vector<uint32_t>& idx) {
    uint32_t b = vl.min;
    for (size_t k = 0, start = 0; k < vl.ends.size(); start = vl.ends[k++]) {
        const uint32_t* run = vl.verts.data() + start;
        size_t n = vl.ends[k] - start;
        auto v = [&](size_t i) { return run[i] - b; };
        switch (prim) {
        case 1: for (size_t i = 0; i < n; i++) idx.push_back(v(i)); break;
        case 2: for (size_t i = 0; i + 1 < n; i += 2) { idx.push_back(v(i)); idx.push_back(v(i + 1)); } break;
        case 3: case 4:
            for (size_t i = 0; i + 1 < n; i++) { idx.push_back(v(i)); idx.push_back(v(i + 1)); }
            if (prim == 3 && n > 2) { idx.push_back(v(n - 1)); idx.push_back(v(0)); }
            break;
        case 5: for (size_t i = 0; i + 2 < n; i += 3) { idx.push_back(v(i)); idx.push_back(v(i + 1)); idx.push_back(v(i + 2)); } break;
        case 6:
            for (size_t i = 0; i + 2 < n; i++) {
                if (i & 1) { idx.push_back(v(i + 1)); idx.push_back(v(i)); }
                else { idx.push_back(v(i)); idx.push_back(v(i + 1)); }
                idx.push_back(v(i + 2));
            }
            break;
        case 7: case 10:
            for (size_t i = 1; i + 1 < n; i++) { idx.push_back(v(0)); idx.push_back(v(i)); idx.push_back(v(i + 1)); }
            break;
        case 8:
            for (size_t i = 0; i + 3 < n; i += 4) {
                uint32_t q[6] = {v(i), v(i + 1), v(i + 2), v(i + 2), v(i + 3), v(i)};
                idx.insert(idx.end(), q, q + 6);
            }
            break;
        case 9:
            for (size_t i = 0; i + 3 < n; i += 2) {
                uint32_t q[6] = {v(i), v(i + 1), v(i + 3), v(i + 3), v(i + 2), v(i)};
                idx.insert(idx.end(), q, q + 6);
            }
            break;
        default: break;
        }
    }
    if (prim == 1) return VK_PRIMITIVE_TOPOLOGY_POINT_LIST;
    if (prim >= 2 && prim <= 4) return VK_PRIMITIVE_TOPOLOGY_LINE_LIST;
    return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
}

// --- Programs -----------------------------------------------------------------------------------------------

struct Programs {
    VkShaderModule vs = VK_NULL_HANDLE, fs = VK_NULL_HANDLE;
    const VertexShader* vertex = nullptr;
    const FragmentShader* fragment = nullptr;
    uint32_t fp_address = 0;
};

bool programs(const GpuState& s, uint32_t texture_dims, uint32_t shadow, uint32_t depth_rgba, Programs& p) {
    uint32_t start = reg(s, TRANSFORM_PROGRAM_START) & 511;
    uint64_t vk = 0x51ED270B27D7A2B1ull;
    for (uint32_t i = start; i < 512; i++) {
        vk = hash_bytes(&s.vp[i * 4], 16, vk);
        if (s.vp[i * 4 + 3] & 1) break;
    }
    auto vit = g.vertex_shaders.find(vk);
    if (vit == g.vertex_shaders.end()) {
        VertexShader vs = decompile_vertex_program(s.vp, start);
        for (const auto& problem : vs.problems) report_once("vertex program: " + problem);
        vit = g.vertex_shaders.emplace(vk, std::move(vs)).first;
        g.vertex_modules[vk] = compile(vit->second.glsl, true, vk);
    }
    uint32_t fp = reg(s, SHADER_PROGRAM);
    p.fp_address = location_address((fp & 3) - 1, fp & ~3u);
    if (!p.fp_address) return false;
    const uint8_t* ucode = ppu::host(p.fp_address);
    uint32_t control = reg(s, SHADER_CONTROL);
    uint64_t fk = mix(mix(mix(fragment_program_hash(ucode), control & 0xFFFF), texture_dims), (uint64_t{shadow} << 16) | depth_rgba);
    auto fit = g.fragment_shaders.find(fk);
    if (fit == g.fragment_shaders.end()) {
        FragmentShader fs = decompile_fragment_program(ucode, control, texture_dims, shadow, depth_rgba);
        for (const auto& problem : fs.problems) report_once("fragment program: " + problem);
        fit = g.fragment_shaders.emplace(fk, std::move(fs)).first;
        g.fragment_modules[fk] = compile(fit->second.glsl, false, fk);
    }
    p.vs = g.vertex_modules[vk];
    p.fs = g.fragment_modules[fk];
    p.vertex = &vit->second;
    p.fragment = &fit->second;
    return p.vs && p.fs;
}

}  // namespace

// --- Entry points -------------------------------------------------------------------------------------------

namespace {

VkBool32 VKAPI_PTR debug_callback(VkDebugUtilsMessageSeverityFlagBitsEXT severity, VkDebugUtilsMessageTypeFlagsEXT,
                                  const VkDebugUtilsMessengerCallbackDataEXT* data, void*) {
    if (severity >= VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT) report_once(std::string("validation: ") + data->pMessage);
    return VK_FALSE;
}

bool init_vulkan(void* hwnd) {
    bool validation = std::getenv("SIMPSONS_VK_VALIDATION") != nullptr;
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.pApplicationName = "simpsons-recomp";
    app.apiVersion = VK_API_VERSION_1_1;
    std::vector<const char*> extensions, layers;
    if (hwnd) {
        extensions.push_back(VK_KHR_SURFACE_EXTENSION_NAME);
#ifdef _WIN32
        extensions.push_back(VK_KHR_WIN32_SURFACE_EXTENSION_NAME);
#else
        extensions.push_back(VK_KHR_ANDROID_SURFACE_EXTENSION_NAME);
#endif
    }
    if (validation) {
        extensions.push_back(VK_EXT_DEBUG_UTILS_EXTENSION_NAME);
        layers.push_back("VK_LAYER_KHRONOS_validation");
    }
    VkInstanceCreateInfo info{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    info.pApplicationInfo = &app;
    info.enabledExtensionCount = static_cast<uint32_t>(extensions.size());
    info.ppEnabledExtensionNames = extensions.data();
    info.enabledLayerCount = static_cast<uint32_t>(layers.size());
    info.ppEnabledLayerNames = layers.data();
    if (vkCreateInstance(&info, nullptr, &g.instance) != VK_SUCCESS) {
        log("Vulkan: no instance");
        return false;
    }
    if (validation) {
        auto create = reinterpret_cast<PFN_vkCreateDebugUtilsMessengerEXT>(vkGetInstanceProcAddr(g.instance, "vkCreateDebugUtilsMessengerEXT"));
        VkDebugUtilsMessengerCreateInfoEXT m{VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT};
        m.messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT;
        m.messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT;
        m.pfnUserCallback = debug_callback;
        if (create) create(g.instance, &m, nullptr, &g.messenger);
    }
    if (hwnd) {
#ifdef _WIN32
        VkWin32SurfaceCreateInfoKHR s{VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR};
        s.hinstance = GetModuleHandleW(nullptr);
        s.hwnd = static_cast<HWND>(hwnd);
        VK_CHECK(vkCreateWin32SurfaceKHR(g.instance, &s, nullptr, &g.surface));
#else
        VkAndroidSurfaceCreateInfoKHR s{VK_STRUCTURE_TYPE_ANDROID_SURFACE_CREATE_INFO_KHR};
        s.window = static_cast<ANativeWindow*>(hwnd);
        VK_CHECK(vkCreateAndroidSurfaceKHR(g.instance, &s, nullptr, &g.surface));
#endif
    }

    uint32_t count = 0;
    vkEnumeratePhysicalDevices(g.instance, &count, nullptr);
    std::vector<VkPhysicalDevice> gpus(count);
    vkEnumeratePhysicalDevices(g.instance, &count, gpus.data());
    int best = -1;
    for (VkPhysicalDevice gpu : gpus) {
        VkPhysicalDeviceProperties props;
        vkGetPhysicalDeviceProperties(gpu, &props);
        uint32_t qcount = 0;
        vkGetPhysicalDeviceQueueFamilyProperties(gpu, &qcount, nullptr);
        std::vector<VkQueueFamilyProperties> families(qcount);
        vkGetPhysicalDeviceQueueFamilyProperties(gpu, &qcount, families.data());
        for (uint32_t q = 0; q < qcount; q++) {
            if (!(families[q].queueFlags & VK_QUEUE_GRAPHICS_BIT)) continue;
            VkBool32 present = VK_TRUE;
            if (g.surface) vkGetPhysicalDeviceSurfaceSupportKHR(gpu, q, g.surface, &present);
            if (!present) continue;
            int score = props.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU ? 2 : 1;
            if (score > best) {
                best = score;
                g.gpu = gpu;
                g.queue_family = q;
                g.props = props;
            }
            break;
        }
    }
    if (!g.gpu) {
        log("Vulkan: no GPU that can draw%s", g.surface ? " to the window" : "");
        return false;
    }
    vkGetPhysicalDeviceMemoryProperties(g.gpu, &g.memory_props);
    VkPhysicalDeviceFeatures features;
    vkGetPhysicalDeviceFeatures(g.gpu, &features);
    g.bc_textures = features.textureCompressionBC;
    if (std::getenv("SIMPSONS_VK_NO_BC")) g.bc_textures = false;
    VkFormatProperties fp;
    vkGetPhysicalDeviceFormatProperties(g.gpu, VK_FORMAT_D24_UNORM_S8_UINT, &fp);
    if (!(fp.optimalTilingFeatures & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT)) g.depth24_format = VK_FORMAT_D32_SFLOAT_S8_UINT;

    float priority = 1.0f;
    VkDeviceQueueCreateInfo q{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    q.queueFamilyIndex = g.queue_family;
    q.queueCount = 1;
    q.pQueuePriorities = &priority;
    VkPhysicalDeviceFeatures enable{};
    enable.textureCompressionBC = g.bc_textures;
    enable.vertexPipelineStoresAndAtomics = features.vertexPipelineStoresAndAtomics;
    const char* device_ext[] = {VK_KHR_SWAPCHAIN_EXTENSION_NAME};
    VkDeviceCreateInfo d{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    d.queueCreateInfoCount = 1;
    d.pQueueCreateInfos = &q;
    d.pEnabledFeatures = &enable;
    d.enabledExtensionCount = g.surface ? 1 : 0;
    d.ppEnabledExtensionNames = device_ext;
    if (vkCreateDevice(g.gpu, &d, nullptr, &g.device) != VK_SUCCESS) {
        log("Vulkan: no device");
        return false;
    }
    vkGetDeviceQueue(g.device, g.queue_family, 0, &g.queue);
    log("Vulkan: %s, BC textures %s, depth %s", g.props.deviceName, g.bc_textures ? "yes" : "no (decoded on the CPU)",
        g.depth24_format == VK_FORMAT_D24_UNORM_S8_UINT ? "D24S8" : "D32S8");

    // Descriptors: 0 vertex constants, 1 draw state, 2 fragment constants, 3..18 textures, 19 the NaN counter.
    VkDescriptorSetLayoutBinding b[20]{};
    b[19] = {19, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_VERTEX_BIT, nullptr};
    for (uint32_t i = 0; i < 19; i++) {
        b[i].binding = i;
        b[i].descriptorCount = 1;
        b[i].descriptorType = i < 3 ? VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER : VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        b[i].stageFlags = i == 0 ? VK_SHADER_STAGE_VERTEX_BIT
                        : i == 1 ? VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT
                                 : VK_SHADER_STAGE_FRAGMENT_BIT;
    }
    VkDescriptorSetLayoutCreateInfo sl{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    sl.bindingCount = 20;
    sl.pBindings = b;
    VK_CHECK(vkCreateDescriptorSetLayout(g.device, &sl, nullptr, &g.set_layout));
    VkPipelineLayoutCreateInfo pl{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pl.setLayoutCount = 1;
    pl.pSetLayouts = &g.set_layout;
    VK_CHECK(vkCreatePipelineLayout(g.device, &pl, nullptr, &g.pipeline_layout));
    VkPipelineCacheCreateInfo pc{VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
    VK_CHECK(vkCreatePipelineCache(g.device, &pc, nullptr, &g.pipeline_cache));

    for (Frame& f : g.frames) {
        VkCommandPoolCreateInfo cp{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        cp.queueFamilyIndex = g.queue_family;
        VK_CHECK(vkCreateCommandPool(g.device, &cp, nullptr, &f.pool));
        VkCommandBufferAllocateInfo cb{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        cb.commandPool = f.pool;
        cb.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        cb.commandBufferCount = 1;
        VK_CHECK(vkAllocateCommandBuffers(g.device, &cb, &f.cmd));
        VkFenceCreateInfo fi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        VK_CHECK(vkCreateFence(g.device, &fi, nullptr, &f.fence));
        VkSemaphoreCreateInfo si{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        VK_CHECK(vkCreateSemaphore(g.device, &si, nullptr, &f.acquired));
        VkDescriptorPoolSize sizes[3] = {{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 3 * kMaxSetsPerFrame},
                                         {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 16 * kMaxSetsPerFrame},
                                         {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, kMaxSetsPerFrame}};
        VkDescriptorPoolCreateInfo dp{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        dp.maxSets = kMaxSetsPerFrame;
        dp.poolSizeCount = 3;
        dp.pPoolSizes = sizes;
        VK_CHECK(vkCreateDescriptorPool(g.device, &dp, nullptr, &f.descriptors));
        VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        bi.size = kRingSize;
        bi.usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT |
                   VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
        VK_CHECK(vkCreateBuffer(g.device, &bi, nullptr, &f.ring));
        VkMemoryRequirements req;
        vkGetBufferMemoryRequirements(g.device, f.ring, &req);
        f.ring_memory = allocate(req, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        VK_CHECK(vkBindBufferMemory(g.device, f.ring, f.ring_memory, 0));
        VK_CHECK(vkMapMemory(g.device, f.ring_memory, 0, kRingSize, 0, reinterpret_cast<void**>(&f.ring_ptr)));
        std::memset(f.ring_ptr + kNanCounterAt, 0, 16);
    }

    g.compiler = shaderc_compiler_initialize();
    if (g.surface) create_swapchain();

    // A 1x1 texture for units the program samples but the game left disabled.
    begin_frame();
    g.dummy = create_image(VK_FORMAT_R8G8B8A8_UNORM, 1, 1, 1, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT);
    transition(frame().cmd, g.dummy, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkClearColorValue black{};
    VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdClearColorImage(frame().cmd, g.dummy.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1, &range);
    transition(frame().cmd, g.dummy, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    g.dummy_view = g.dummy.view;
    g.dummy_sampler = sampler(0x30303, 0x02020000, 0, 1);
    return true;
}

// Copies `img` (RGBA8) to the CPU and saves it as a screenshot. Waits for the GPU.
void screenshot(Image& img, uint32_t width, uint32_t height, uint64_t flip) {
    if (img.format != VK_FORMAT_R8G8B8A8_UNORM) return;
    VkDeviceSize size = VkDeviceSize{width} * height * 4, at = 0;
    if (!ring_alloc_or_flush(size, 16, &at)) return;
    VkCommandBuffer cmd = frame().cmd;
    transition(cmd, img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    VkBufferImageCopy c{};
    c.bufferOffset = at;
    c.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    c.imageExtent = {width, height, 1};
    vkCmdCopyImageToBuffer(cmd, img.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, frame().ring, 1, &c);
    uint8_t* mapped = frame().ring_ptr;
    submit_frame(false);
    Frame& f = frame();
    vkWaitForFences(g.device, 1, &f.fence, VK_TRUE, UINT64_MAX);
    std::vector<uint8_t> rgba(mapped + at, mapped + at + size);
    for (size_t i = 3; i < rgba.size(); i += 4) rgba[i] = 0xFF;  // X8R8G8B8 surfaces leave alpha undefined
    save_rgba_screenshot(rgba.data(), width, height, flip);
    begin_frame();  // same frame slot: its fence has passed
}

}  // namespace

bool renderer_init(const WindowOptions& options) {
    g.options = options;
    void* hwnd = window_handle();
    if (!init_vulkan(hwnd)) return false;
    if (hwnd) window_use_vulkan();
    g.active = true;
    return true;
}

bool renderer_active() { return g.active; }

namespace {
// A colour clear of some channels only (the game clears alpha alone when it hits or breaks something):
// vkCmdClearAttachments writes all four, so draw a full-screen triangle with a colour write mask instead.
void clear_channels(const Surface& sf, uint32_t mask, uint32_t value, const VkRect2D& rect) {
    static VkShaderModule vs = VK_NULL_HANDLE;
    static std::unordered_map<uint32_t, VkShaderModule> fs_for_value;
    if (!vs)
        vs = compile("#version 450\nvoid main() { gl_Position = vec4(vec2((gl_VertexIndex << 1) & 2, gl_VertexIndex & 2) * 2.0 - 1.0, 0.0, 1.0); }\n",
                     true, 0xC1EA4);
    VkShaderModule& fs = fs_for_value[value];
    if (!fs) {
        char glsl[512];
        std::snprintf(glsl, sizeof(glsl),
                      "#version 450\nlayout(location = 0) out vec4 c0; layout(location = 1) out vec4 c1;\n"
                      "layout(location = 2) out vec4 c2; layout(location = 3) out vec4 c3;\n"
                      "void main() { c0 = c1 = c2 = c3 = vec4(%u, %u, %u, %u) / 255.0; }\n",
                      (value >> 16) & 0xFF, (value >> 8) & 0xFF, value & 0xFF, value >> 24);
        fs = compile(glsl, false, 0xC1EA40000ull + value);
    }
    if (!vs || !fs) return;
    PipelineDesc pd{};
    pd.vs = vs;
    pd.fs = fs;
    pd.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    pd.pass = g.pass;
    pd.has_color = true;
    pd.colors = sf.colors;
    pd.has_depth = sf.depth != nullptr;
    pd.has_stencil = sf.depth && sf.depth->rsx_format == 2;
    pd.color_mask = (mask & 0x10 ? 0x00FF0000u : 0) | (mask & 0x20 ? 0x0000FF00u : 0) | (mask & 0x40 ? 0x000000FFu : 0) |
                    (mask & 0x80 ? 0xFF000000u : 0);
    VkPipeline pipe = pipeline(pd);
    if (!pipe) return;
    VkCommandBuffer cmd = frame().cmd;
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
    VkViewport viewport{0, 0, static_cast<float>(g.pass_width), static_cast<float>(g.pass_height), 0.0f, 1.0f};
    vkCmdSetViewport(cmd, 0, 1, &viewport);
    vkCmdSetScissor(cmd, 0, 1, &rect);
    vkCmdDraw(cmd, 3, 1, 0, 0);
}
}  // namespace

void renderer_clear(const GpuState& s, uint32_t mask) {
    begin_frame();
    Surface sf = surface(s, true);
    if (g.trace)
        log("trace: clear 0x%x color 0x%x fmt %u depth 0x%x clip %ux%u zclear 0x%x", mask, sf.color ? sf.color->address : 0,
            reg(s, SURFACE_FORMAT), sf.depth ? sf.depth->address : 0, sf.width, sf.height, reg(s, ZSTENCIL_CLEAR_VALUE));
    if (!sf.color && !sf.depth) return;
    begin_pass(sf);
    VkClearAttachment att[5];
    uint32_t n = 0;
    VkRect2D rect = scissor_rect(s, sf);
    if (!rect.extent.width || !rect.extent.height) return;
    if ((mask & 0xF0) && (mask & 0xF0) != 0xF0 && sf.color) {
        if (!debug_flag("nochannels")) clear_channels(sf, mask, reg(s, COLOR_CLEAR_VALUE), rect);
    } else if ((mask & 0xF0) && sf.color) {
        uint32_t v = reg(s, COLOR_CLEAR_VALUE);
        att[n] = {};
        att[n].aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        att[n].colorAttachment = 0;
        att[n].clearValue.color.float32[0] = ((v >> 16) & 0xFF) / 255.0f;
        att[n].clearValue.color.float32[1] = ((v >> 8) & 0xFF) / 255.0f;
        att[n].clearValue.color.float32[2] = (v & 0xFF) / 255.0f;
        att[n].clearValue.color.float32[3] = (v >> 24) / 255.0f;
        n++;
        for (uint32_t i = 1; i < sf.colors; i++) {  // every MRT target
            att[n] = att[n - 1];
            att[n++].colorAttachment = i;
        }
    }
    if ((mask & 3) && sf.depth) {
        uint32_t v = reg(s, ZSTENCIL_CLEAR_VALUE);
        att[n] = {};
        if (mask & 1) att[n].aspectMask |= VK_IMAGE_ASPECT_DEPTH_BIT;
        if ((mask & 2) && sf.depth->rsx_format == 2) att[n].aspectMask |= VK_IMAGE_ASPECT_STENCIL_BIT;
        if (sf.depth->rsx_format == 2) {
            att[n].clearValue.depthStencil.depth = (v >> 8) / 16777215.0f;
            att[n].clearValue.depthStencil.stencil = v & 0xFF;
        } else {
            att[n].clearValue.depthStencil.depth = (v & 0xFFFF) / 65535.0f;
        }
        if (att[n].aspectMask) n++;
    }
    if (!n) return;
    if (debug_flag("noclear")) return;
    if (debug_flag("clearimage")) {  // clears outside the pass, with transfer commands
        end_pass();
        VkCommandBuffer cmd = frame().cmd;
        for (uint32_t i = 0; i < n; i++) {
            bool is_depth = att[i].aspectMask & (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT);
            RenderTarget* t = is_depth ? sf.depth : (att[i].colorAttachment == 0 ? sf.color : sf.mrt[att[i].colorAttachment - 1]);
            transition(cmd, t->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
            VkImageSubresourceRange range{att[i].aspectMask, 0, 1, 0, 1};
            if (is_depth) vkCmdClearDepthStencilImage(cmd, t->image.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &att[i].clearValue.depthStencil, 1, &range);
            else vkCmdClearColorImage(cmd, t->image.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &att[i].clearValue.color, 1, &range);
        }
        return;
    }
    VkClearRect clear_rect{rect, 0, 1};
    vkCmdClearAttachments(frame().cmd, n, att, 1, &clear_rect);
}

namespace {
// The colour target whose rows hold `address` (pitch taken as 4 bytes a pixel), and the pixel's x, y in it.
RenderTarget* target_at(uint32_t address, uint32_t pitch, uint32_t& x, uint32_t& y) {
    for (auto& [base, t] : g.color_targets) {
        if (!t || t->image.format != VK_FORMAT_R8G8B8A8_UNORM || address < base) continue;
        uint32_t off = address - static_cast<uint32_t>(base), w = t->image.width;
        if (pitch != w * 4 || off >= pitch * t->image.height) continue;
        x = off % pitch / 4;
        y = off / pitch;
        return t.get();
    }
    return nullptr;
}
}  // namespace

bool renderer_copy(uint32_t src, uint32_t src_pitch, uint32_t dst, uint32_t dst_pitch, uint32_t width, uint32_t height) {
    begin_frame();
    uint32_t sx, sy, dx, dy;
    RenderTarget* from = target_at(src, src_pitch, sx, sy);
    if (!from) return false;
    // shortcut: a destination outside every target becomes a new target starting at `dst`; copies in strips must
    // come left to right (the game's do), or the later strips make targets of their own.
    RenderTarget* to = target_at(dst, dst_pitch, dx, dy);
    if (!to) {
        to = target(false, dst, 8, VK_FORMAT_R8G8B8A8_UNORM, dst_pitch / 4, height);
        dx = dy = 0;
    }
    if (to == from) return false;
    width = std::min({width, from->image.width - sx, to->image.width - dx});
    height = std::min({height, from->image.height - sy, to->image.height - dy});
    to->last_used = from->last_used = g.frame_number;
    VkCommandBuffer cmd = frame().cmd;
    transition(cmd, from->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    transition(cmd, to->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkImageCopy c{};
    c.srcSubresource = c.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    c.srcOffset = {static_cast<int32_t>(sx), static_cast<int32_t>(sy), 0};
    c.dstOffset = {static_cast<int32_t>(dx), static_cast<int32_t>(dy), 0};
    c.extent = {width, height, 1};
    vkCmdCopyImage(cmd, from->image.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, to->image.image,
                   VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c);
    if (g.trace)
        log("trace: copy 0x%x (%u,%u) -> 0x%x (%u,%u) %ux%u", from->address, sx, sy, to->address, dx, dy, width, height);
    return true;
}

void renderer_draw(const GpuState& s, const DrawCall& d) {
    begin_frame();
    g.draws++;
    if ((d.primitive == 1 && debug_flag("nopoints")) || (d.primitive >= 2 && d.primitive <= 4 && debug_flag("nolines"))) return;
    // Textures first: uploads and layout changes happen outside the render pass.
    uint32_t dims = 0;
    BoundTexture tex[16];
    Surface sf = surface(s, true);
    if (!sf.color && !sf.depth) { g.skipped_draws++; return; }
    g.pass_color = g.in_pass ? g.pass_color : nullptr;
    Programs p;
    // The fragment program decides which units are sampled.
    {
        uint32_t fp = reg(s, SHADER_PROGRAM);
        uint32_t addr = location_address((fp & 3) - 1, fp & ~3u);
        if (!addr) { g.skipped_draws++; return; }
    }
    if (!programs(s, dims, 0, 0, p)) { g.skipped_draws++; return; }
    // Sampled units that read a depth buffer: the shader needs to know (a shadow sampler, or the depth as RGBA bytes).
    uint32_t shadow = 0, depth_rgba = 0;
    for (uint32_t i = 0; i < 16; i++) {
        uint32_t b = 0x20 * i, f = reg(s, TEXTURE_FORMAT + b);
        if (!(p.fragment->textures >> i & 1) || !(reg(s, TEXTURE_CONTROL0 + b) >> 31)) continue;
        auto dt = g.depth_targets.find(location_address((f & 3) - 1, reg(s, TEXTURE_OFFSET + b)));
        if (dt == g.depth_targets.end()) continue;
        // shortcut: a draw that samples its own depth buffer runs without it (no depth test); fine for full-screen
        // post passes, the only users so far.
        if (dt->second.get() == sf.depth) sf.depth = nullptr;
        uint32_t base_format = (f >> 8) & 0x9F;
        if (is_depth_texture(base_format) && (reg(s, TEXTURE_ADDRESS + b) >> 28 & 7)) shadow |= 1u << i;
        // shortcut: the colour remap is ignored here (the default order); stencil reads as 0.
        else if (!is_depth_texture(base_format) && dt->second->rsx_format == 2) depth_rgba |= 1u << i;
    }
    if ((shadow | depth_rgba) && !programs(s, dims, shadow, depth_rgba, p)) { g.skipped_draws++; return; }
    for (uint32_t i = 0; i < 16; i++) {
        tex[i] = {g.dummy_view, g.dummy_sampler};
        if (p.fragment->textures & (1u << i)) {
            RenderTarget* current = sf.color;
            g.pass_color = current;
            tex[i] = texture(s, i, dims);
        }
    }
    if (g.trace) {
        std::string t;
        for (uint32_t i = 0; i < 16; i++) {
            if (!(p.fragment->textures & (1u << i))) continue;
            uint32_t b = 0x20 * i, f = reg(s, TEXTURE_FORMAT + b);
            uint32_t a = location_address((f & 3) - 1, reg(s, TEXTURE_OFFSET + b));
            char buf[96];
            std::snprintf(buf, sizeof(buf), " t%u:0x%x/%02x%s%s%s", i, a, (f >> 8) & 0xFF,
                          g.color_targets.count(a) ? "/rt" : "", g.depth_targets.count(a) ? "/depth" : "",
                          tex[i].view == g.dummy_view ? "/NONE" : "");
            t += buf;
        }
        log("trace: draw prim %u color 0x%x/0x%x fmt 0x%x targets 0x%x depth 0x%x clip %ux%u fp 0x%x%s", d.primitive,
            sf.color ? sf.color->address : 0, sf.mrt[0] ? sf.mrt[0]->address : 0, reg(s, SURFACE_FORMAT), reg(s, SURFACE_COLOR_TARGET),
            sf.depth ? sf.depth->address : 0, sf.width, sf.height, p.fp_address, t.c_str());
        log("trace:   depth test %u func 0x%x mask %u, colour mask 0x%x, blend %u, cull %u, alpha test %u, stencil %u, offset %u %08x %08x, vp start %u, vs %p, viewport z %f %f",
            reg(s, DEPTH_TEST_ENABLE), reg(s, DEPTH_FUNC), reg(s, DEPTH_MASK), reg(s, COLOR_MASK), reg(s, BLEND_ENABLE),
            reg(s, CULL_FACE_ENABLE), reg(s, ALPHA_TEST_ENABLE), reg(s, STENCIL_TEST_ENABLE), reg(s, POLY_OFFSET_FILL_ENABLE),
            reg(s, POLY_OFFSET_SCALE_FACTOR), reg(s, POLY_OFFSET_BIAS), reg(s, TRANSFORM_PROGRAM_START), (void*)p.vs, reg_f(s, 0x0A38), reg_f(s, 0x0A28));
    }

    // Vertices
    static thread_local VertexList vl;
    static thread_local std::vector<uint32_t> indices;
    vl.clear();
    indices.clear();
    if (!gather_vertices(s, d, vl) || vl.min > vl.max) { g.skipped_draws++; return; }
    uint32_t vertex_count = vl.max - vl.min + 1;
    if (vertex_count > (1u << 22)) {
        report_once("draw with more than 4M vertices skipped");
        g.skipped_draws++;
        return;
    }
    VkPrimitiveTopology topology = build_indices(d.primitive, vl, indices);
    if (indices.empty()) { g.skipped_draws++; return; }

    static thread_local std::vector<uint8_t> bad;  // per vertex: an attribute holds NaN or infinity
    bad.clear();
    uint32_t inputs = p.vertex->inputs, array_inputs = 0;
    VkDeviceSize vb_offsets[16] = {};
    uint32_t base_offset = reg(s, VERTEX_DATA_BASE_OFFSET);
    for (uint32_t i = 0; i < 16; i++) {
        if (!(inputs & (1u << i))) continue;
        uint32_t fmt = reg(s, VERTEX_DATA_ARRAY_FORMAT + 4 * i);
        uint32_t type = fmt & 0xF, size = (fmt >> 4) & 0xF, stride = (fmt >> 8) & 0xFF;
        if (size == 0) {  // constant attribute
            float* out = reinterpret_cast<float*>(ring_alloc_or_flush(16, 16, &vb_offsets[i]));
            if (!out) return;
            std::memcpy(out, &s.regs[(VERTEX_DATA4F_M + 16 * i) >> 2], 16);
            continue;
        }
        if (fmt >> 16 > 1) report_once("vertex attribute frequency (instancing) is not done yet");
        array_inputs |= 1u << i;
        uint32_t off = reg(s, VERTEX_DATA_ARRAY_OFFSET + 4 * i);
        uint32_t base = location_address(off >> 31, (off & 0x7FFFFFFF) + base_offset);
        float* out = reinterpret_cast<float*>(ring_alloc_or_flush(VkDeviceSize{vertex_count} * 16, 16, &vb_offsets[i]));
        if (!out || !base) return;
        for (uint32_t v = 0; v < vertex_count; v++)
            fetch_attribute(type, type == 6 ? 1 : size, ppu::host(base + stride * (vl.min + v)), out + 4 * v);
        // The game marks dead particles with NaN (0xFFFFFFFF) in their vertex data and relies on the GPU dropping
        // primitives with a NaN vertex. NVIDIA does; the Thor's Adreno draws them as streaks in some screen tiles.
        // Drop them here for every GPU.
        if (type == 2 || type == 3) {
            for (uint32_t v = 0; v < vertex_count; v++) {
                const float* o = out + 4 * v;
                if (!std::isfinite(o[0] + o[1] + o[2] + o[3])) {
                    if (bad.size() < vertex_count) bad.assign(vertex_count, 0);
                    bad[v] = 1;
                }
            }
        }
    }
    if (!bad.empty()) {
        uint32_t per = topology == VK_PRIMITIVE_TOPOLOGY_POINT_LIST ? 1 : topology == VK_PRIMITIVE_TOPOLOGY_LINE_LIST ? 2 : 3;
        size_t kept = 0;
        for (size_t k = 0; k + per <= indices.size(); k += per) {
            bool drop = false;
            for (uint32_t m = 0; m < per; m++) drop |= bad[indices[k + m]] != 0;
            if (drop) continue;
            for (uint32_t m = 0; m < per; m++) indices[kept++] = indices[k + m];
        }
        indices.resize(kept);
        if (indices.empty()) return;
    }
    VkDeviceSize ib_offset = 0;
    uint8_t* ib = ring_alloc_or_flush(indices.size() * 4, 4, &ib_offset);
    if (!ib) return;
    std::memcpy(ib, indices.data(), indices.size() * 4);

    // Uniforms
    VkDeviceSize align = std::max<VkDeviceSize>(g.props.limits.minUniformBufferOffsetAlignment, 16);
    if (g.constants_version != s.constants_version || g.constants_frame != g.frame_number) {
        uint8_t* c = ring_alloc_or_flush(468 * 16, align, &g.constants_offset);
        if (!c) return;
        std::memcpy(c, s.constants, 468 * 16);
        g.constants_version = s.constants_version;
        g.constants_frame = g.frame_number;
    }
    VkDeviceSize state_offset = 0;
    float* st = reinterpret_cast<float*>(ring_alloc_or_flush(80, align, &state_offset));
    if (!st) return;
    st[0] = reg_f(s, VIEWPORT_SCALE);
    st[1] = reg_f(s, VIEWPORT_SCALE + 4);
    st[2] = reg_f(s, VIEWPORT_SCALE + 8);
    st[3] = 0;
    st[4] = reg_f(s, VIEWPORT_OFFSET);
    st[5] = reg_f(s, VIEWPORT_OFFSET + 4);
    st[6] = reg_f(s, VIEWPORT_OFFSET + 8);
    st[7] = 0;
    st[8] = sf.width / 2.0f;
    st[9] = sf.height / 2.0f;
    st[10] = st[11] = 0;
    st[12] = (reg(s, ALPHA_TEST_ENABLE) & 1) ? 1.0f : 0.0f;
    st[13] = static_cast<float>(static_cast<int>(reg(s, ALPHA_FUNC)) - 0x200);
    st[14] = (reg(s, ALPHA_REF) & 0xFF) / 255.0f;
    st[15] = 0;
    st[16] = reg_f(s, POINT_SIZE);
    st[17] = d.primitive == 1 ? 1.0f : 0.0f;
    // SET_POINT_SPRITE_CONTROL: bit 0 enables, bits 8-15 pick the texture coordinates replaced.
    st[18] = (reg(s, POINT_SPRITE_CONTROL) & 1) ? static_cast<float>((reg(s, POINT_SPRITE_CONTROL) >> 8) & 0xFF) : 0.0f;
    st[19] = 0;
    size_t nconst = std::max<size_t>(p.fragment->constants.size(), 1);
    VkDeviceSize fc_offset = 0;
    uint32_t* fc = reinterpret_cast<uint32_t*>(ring_alloc_or_flush(nconst * 16, align, &fc_offset));
    if (!fc) return;
    std::memset(fc, 0, nconst * 16);
    for (size_t k = 0; k < p.fragment->constants.size(); k++) {
        for (int w = 0; w < 4; w++) {
            uint32_t v = ppu::read32(p.fp_address + p.fragment->constants[k] + 4 * w);
            fc[4 * k + w] = (v << 16) | (v >> 16);
        }
    }

    // Descriptor set
    Frame& f = frame();
    if (f.sets_used >= kMaxSetsPerFrame) {
        report_once("descriptor pool full: flushing mid-frame");
        end_pass();
        flush_and_wait();
        renderer_draw(s, d);
        return;
    }
    VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    ai.descriptorPool = f.descriptors;
    ai.descriptorSetCount = 1;
    ai.pSetLayouts = &g.set_layout;
    VkDescriptorSet set = VK_NULL_HANDLE;
    VK_CHECK(vkAllocateDescriptorSets(g.device, &ai, &set));
    f.sets_used++;
    VkDescriptorBufferInfo bufs[3] = {{f.ring, g.constants_offset, 468 * 16}, {f.ring, state_offset, 80}, {f.ring, fc_offset, nconst * 16}};
    VkDescriptorImageInfo imgs[16];
    VkWriteDescriptorSet writes[20];
    VkDescriptorBufferInfo nan_counter{f.ring, kNanCounterAt, 16};
    writes[19] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    writes[19].dstSet = set;
    writes[19].dstBinding = 19;
    writes[19].descriptorCount = 1;
    writes[19].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    writes[19].pBufferInfo = &nan_counter;
    for (uint32_t i = 0; i < 19; i++) {
        writes[i] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        writes[i].dstSet = set;
        writes[i].dstBinding = i;
        writes[i].descriptorCount = 1;
        if (i < 3) {
            writes[i].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
            writes[i].pBufferInfo = &bufs[i];
        } else {
            imgs[i - 3] = {tex[i - 3].sampler, tex[i - 3].view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
            writes[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            writes[i].pImageInfo = &imgs[i - 3];
        }
    }
    vkUpdateDescriptorSets(g.device, 20, writes, 0, nullptr);

    // Pipeline
    begin_pass(sf);
    PipelineDesc pd{};
    pd.vs = p.vs;
    pd.fs = p.fs;
    pd.inputs = inputs;
    pd.array_inputs = array_inputs;
    pd.topology = topology;
    pd.pass = g.pass;
    pd.has_color = sf.color != nullptr;
    pd.colors = sf.colors;
    pd.has_depth = sf.depth != nullptr;
    pd.has_stencil = sf.depth && sf.depth->rsx_format == 2;
    pd.blend_enable = reg(s, BLEND_ENABLE);
    if (pd.blend_enable & 1) {
        pd.sfactor = reg(s, BLEND_SFACTOR);
        pd.dfactor = reg(s, BLEND_DFACTOR);
        pd.equation = reg(s, BLEND_EQUATION);
        pd.blend_color = reg(s, BLEND_COLOR);
    }
    pd.color_mask = reg(s, COLOR_MASK);
    pd.depth_test = reg(s, DEPTH_TEST_ENABLE) & 1;
    pd.depth_func = reg(s, DEPTH_FUNC);
    if (reg(s, POLY_OFFSET_FILL_ENABLE) & 1) {
        pd.depth_bias = reg(s, POLY_OFFSET_BIAS);
        pd.depth_bias_scale = reg(s, POLY_OFFSET_SCALE_FACTOR);
    }
    pd.depth_mask = reg(s, DEPTH_MASK) & 1;
    pd.stencil_test = reg(s, STENCIL_TEST_ENABLE) & 1;
    if (pd.stencil_test) {
        pd.stencil_func = reg(s, STENCIL_FUNC);
        pd.stencil_ref = reg(s, STENCIL_FUNC_REF);
        pd.stencil_func_mask = reg(s, STENCIL_FUNC_MASK);
        pd.stencil_mask = reg(s, STENCIL_MASK);
        pd.sfail = reg(s, STENCIL_OP_FAIL);
        pd.szfail = reg(s, STENCIL_OP_ZFAIL);
        pd.szpass = reg(s, STENCIL_OP_ZPASS);
    }
    pd.cull_enable = reg(s, CULL_FACE_ENABLE) & 1;
    pd.cull_face = reg(s, CULL_FACE);
    pd.front_face = reg(s, FRONT_FACE);
    VkPipeline pipe = pipeline(pd);
    if (!pipe) { g.skipped_draws++; return; }

    VkCommandBuffer cmd = f.cmd;
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, g.pipeline_layout, 0, 1, &set, 0, nullptr);
    for (uint32_t i = 0; i < 16; i++)
        if (inputs & (1u << i)) vkCmdBindVertexBuffers(cmd, i, 1, &f.ring, &vb_offsets[i]);
    vkCmdBindIndexBuffer(cmd, f.ring, ib_offset, VK_INDEX_TYPE_UINT32);
    VkViewport viewport{0, 0, static_cast<float>(sf.width), static_cast<float>(sf.height), 0.0f, 1.0f};
    vkCmdSetViewport(cmd, 0, 1, &viewport);
    VkRect2D sc = scissor_rect(s, sf);
    vkCmdSetScissor(cmd, 0, 1, &sc);
    if (sc.extent.width && sc.extent.height) vkCmdDrawIndexed(cmd, static_cast<uint32_t>(indices.size()), 1, 0, 0, 0);
}

void renderer_flip(uint32_t address, uint32_t width, uint32_t height, uint32_t pitch, uint64_t flip) {
    begin_frame();
    end_pass();
    VkCommandBuffer cmd = frame().cmd;
    Image* src = nullptr;
    auto it = g.color_targets.find(address);
    if (it != g.color_targets.end()) {
        src = &it->second->image;
    } else if (width && height && pitch) {
        // Nothing drawn here: show guest memory (A8R8G8B8 rows).
        if (g.display_upload.width != width || g.display_upload.height != height) {
            if (g.display_upload.image) frame().garbage.push_back(g.display_upload);
            g.display_upload = create_image(VK_FORMAT_R8G8B8A8_UNORM, width, height, 1,
                                            VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
        }
        VkDeviceSize at = 0;
        uint8_t* dst = ring_alloc_or_flush(VkDeviceSize{width} * height * 4, 16, &at);
        cmd = frame().cmd;
        if (dst) {
            for (uint32_t y = 0; y < height; y++) {
                const uint8_t* row = ppu::host(address + y * pitch);
                for (uint32_t x = 0; x < width; x++) {
                    uint8_t* d = dst + (size_t{y} * width + x) * 4;
                    d[0] = row[4 * x + 1];
                    d[1] = row[4 * x + 2];
                    d[2] = row[4 * x + 3];
                    d[3] = 0xFF;
                }
            }
            transition(cmd, g.display_upload, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
            VkBufferImageCopy c{};
            c.bufferOffset = at;
            c.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            c.imageExtent = {width, height, 1};
            vkCmdCopyBufferToImage(cmd, frame().ring, g.display_upload.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c);
            src = &g.display_upload;
        }
    }
    uint32_t w = std::min(width, src ? src->width : 0), h = std::min(height, src ? src->height : 0);
    if (src && screenshot_due(flip)) {
        screenshot(*src, w, h, flip);
        cmd = frame().cmd;
    }

    bool presented = false;
    if (g.swapchain && src) {
        uint32_t index = 0;
        VkResult r = vkAcquireNextImageKHR(g.device, g.swapchain, UINT64_MAX, frame().acquired, VK_NULL_HANDLE, &index);
        if (r == VK_SUCCESS || r == VK_SUBOPTIMAL_KHR) {
            Image sw;
            sw.image = g.swapchain_images[index];
            sw.layout = g.swapchain_layouts[index];
            sw.format = g.swapchain_format;
            transition(cmd, sw, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
            VkClearColorValue black{};
            VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            vkCmdClearColorImage(cmd, sw.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1, &range);
            transition(cmd, *src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
            // Keep the aspect ratio: fit the picture inside the window.
            float sx = static_cast<float>(g.swapchain_extent.width) / w, sy = static_cast<float>(g.swapchain_extent.height) / h;
            float scale = std::min(sx, sy);
            int32_t dw = static_cast<int32_t>(w * scale), dh = static_cast<int32_t>(h * scale);
            int32_t dx = (static_cast<int32_t>(g.swapchain_extent.width) - dw) / 2, dy = (static_cast<int32_t>(g.swapchain_extent.height) - dh) / 2;
            VkImageBlit blit{};
            blit.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            blit.srcOffsets[1] = {static_cast<int32_t>(w), static_cast<int32_t>(h), 1};
            blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            blit.dstOffsets[0] = {dx, dy, 0};
            blit.dstOffsets[1] = {dx + dw, dy + dh, 1};
            vkCmdBlitImage(cmd, src->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, sw.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                           1, &blit, VK_FILTER_LINEAR);
            transition(cmd, sw, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
            g.swapchain_layouts[index] = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
            submit_frame(true, g.swapchain_rendered[index]);
            VkPresentInfoKHR pi{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
            pi.waitSemaphoreCount = 1;
            pi.pWaitSemaphores = &g.swapchain_rendered[index];
            pi.swapchainCount = 1;
            pi.pSwapchains = &g.swapchain;
            pi.pImageIndices = &index;
            VkResult pr = vkQueuePresentKHR(g.queue, &pi);
            presented = true;
            if (pr == VK_ERROR_OUT_OF_DATE_KHR || pr == VK_SUBOPTIMAL_KHR) recreate_swapchain();
        } else if (r == VK_ERROR_OUT_OF_DATE_KHR) {
            recreate_swapchain();
        }
    }
    if (g.trace) log("trace: flip %llu shows 0x%x (%s)", static_cast<unsigned long long>(flip), address,
                     it != g.color_targets.end() ? "render target" : "guest memory");
    static const uint64_t trace_flip = std::getenv("SIMPSONS_RSX_TRACE") ? std::strtoull(std::getenv("SIMPSONS_RSX_TRACE"), nullptr, 10) : 0;
    // SIMPSONS_RSX_TRACE_EVERY=<n>: also the frame before every nth flip, to match --screenshot-every <n>.
    static const uint64_t trace_every = std::getenv("SIMPSONS_RSX_TRACE_EVERY") ? std::strtoull(std::getenv("SIMPSONS_RSX_TRACE_EVERY"), nullptr, 10) : 0;
    g.trace = (trace_flip && flip == trace_flip) || (trace_every && (flip + 1) % trace_every == 0);
    if (!presented) submit_frame(false);
    next_frame();

    // Forget textures and targets unused for a while.
    if (flip % 600 == 0) {
        if (debug_flag("nanmark")) log("nanmark: %llu vertices with a NaN or infinite position so far (%llu NaN, %llu from the input position)",
                static_cast<unsigned long long>(g.nan_vertices[0]), static_cast<unsigned long long>(g.nan_vertices[1]),
                static_cast<unsigned long long>(g.nan_vertices[2]));
        for (auto it2 = g.textures.begin(); it2 != g.textures.end();) {
            if (it2->second->last_used + 600 < g.frame_number) {
                for (auto& v : it2->second->views) vkDestroyImageView(g.device, v.second, nullptr);
                frame().garbage.push_back(it2->second->image);
                it2 = g.textures.erase(it2);
            } else {
                ++it2;
            }
        }
    }
}

void renderer_stats() {
    if (!g.active) return;
    std::fprintf(stderr, "--- Vulkan: %llu draws (%llu skipped), %llu texture uploads, %zu textures, %zu colour targets, "
                         "%zu depth targets, %llu pipelines, %zu vertex / %zu fragment programs, %llu shader failures ---\n",
                 static_cast<unsigned long long>(g.draws), static_cast<unsigned long long>(g.skipped_draws),
                 static_cast<unsigned long long>(g.texture_uploads), g.textures.size(), g.color_targets.size(),
                 g.depth_targets.size(), static_cast<unsigned long long>(g.pipelines_built), g.vertex_shaders.size(),
                 g.fragment_shaders.size(), static_cast<unsigned long long>(g.shader_failures));
    for (const auto& r : g.reported) std::fprintf(stderr, "  %s\n", r.c_str());
}

}  // namespace rsx
