// FrameOBlack (Steam Frame). Vulkan dispatch, in-place pass, submit
// tracking and present fallback derived from FrameFX by HresTonoseZ.
// MIT license, see ../licenses/FrameFX.txt, upstream revision 83d50458cc14d7c0.
// Only two histograms cross to the controller. No frame readback.
#include <cstdint>
#include <cstdio>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>
#include <unistd.h>
#include "dispatch.h"
#include "contrast.h"
#include "tile.h"
#include "fullscreen.h"
#include "hist.h"
#define FX_EXPORT extern "C" __attribute__((visibility("default")))

namespace fx {

constexpr uint32_t kRing = 8;
constexpr uint64_t kGuardResetFrames = 900;
constexpr int kGuardMaxStarts = 3;
constexpr uint64_t kTimeEvery = 16;  // GPU timestamps on one frame in 16 (they stall the pipeline a little)

constexpr VkShaderStageFlags kPushStages = VK_SHADER_STAGE_FRAGMENT_BIT | VK_SHADER_STAGE_COMPUTE_BIT;

struct PushConstants {
  int32_t width, height, linear;
  float scale;
  float encodedGain, kneeCode;
};
static_assert(sizeof(PushConstants) == 24);
struct InstanceData {
  VkInstance instance = VK_NULL_HANDLE;
  InstanceDispatch d;
};

enum class Inject { None, Injected, Dirty };
enum class Work { Off, Process };
struct Slot {
  VkImage real = VK_NULL_HANDLE;
  VkImage shadow = VK_NULL_HANDLE;
  VkDeviceMemory shadow_mem = VK_NULL_HANDLE;
  VkImageView shadow_view = VK_NULL_HANDLE;
  VkImageView real_view = VK_NULL_HANDLE;
  VkFramebuffer fb = VK_NULL_HANDLE;
  VkDescriptorSet ds = VK_NULL_HANDLE;
  VkSemaphore done = VK_NULL_HANDLE;
  VkCommandBuffer cmd = VK_NULL_HANDLE;

  VkDescriptorSet direct = VK_NULL_HANDLE;
  uint64_t stamp = 0;
  VkBuffer staging = VK_NULL_HANDLE;
  VkDeviceMemory staging_mem = VK_NULL_HANDLE;
  void* staging_ptr = nullptr;

  int ring_idx = -1;
  uint64_t ring_gen = 0;

  // Per-frame state between the compositor's submit and its present.
  Inject inject = Inject::None;
};

struct Swapchain {
  VkSwapchainKHR handle = VK_NULL_HANDLE;
  VkFormat format = VK_FORMAT_UNDEFINED;
  VkExtent2D extent{};
  bool linear = false, sample_real = false, tile = false;
  VkRenderPass rp = VK_NULL_HANDLE;
  VkPipeline pipe = VK_NULL_HANDLE;
  VkDescriptorPool dpool = VK_NULL_HANDLE;
  std::vector<Slot> slots;
};

struct RingEntry {
  VkFence fence = VK_NULL_HANDLE;
  uint64_t gen = 1;
  bool submitted = false;
  bool timed = false;
};

// What a command buffer did to a shadow image, as far as we can see.
struct CmdTrack {
  Slot* slot = nullptr;
  VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;  // layout it leaves the image in
};

struct DeviceData {
  VkDevice device = VK_NULL_HANDLE;
  VkPhysicalDevice phys = VK_NULL_HANDLE;
  InstanceData* inst = nullptr;
  DeviceDispatch d;
  PFN_vkSetDeviceLoaderData set_loader_data = nullptr;
  bool active = false;

  std::mutex mtx;  // swapchains, slots, ring, pool
  std::unordered_map<VkQueue, uint32_t> queue_family;
  std::vector<VkQueueFamilyProperties> families;
  VkPhysicalDeviceMemoryProperties mem{};
  VkPhysicalDeviceProperties props{};
  std::unordered_map<VkSwapchainKHR, std::unique_ptr<Swapchain>> swapchains;
  uint64_t sleep_status_ns = 0;  // last kLayerSleeping status write

  // Tracking of the compositor's use of shadow images. Lock order: mtx, then track_mtx.
  std::mutex track_mtx;
  std::unordered_map<VkImage, Slot*> shadow_images;
  std::unordered_map<VkImageView, Slot*> shadow_views;
  std::unordered_map<VkFramebuffer, std::vector<std::pair<uint32_t, Slot*>>> fb_slots;
  std::unordered_map<VkFramebuffer, bool> imageless_fbs;
  std::unordered_map<VkRenderPass, std::vector<VkImageLayout>> rp_final;
  std::unordered_map<VkCommandBuffer, CmdTrack> cmds;

  bool shared_ready = false;
  VkDescriptorSetLayout dsl = VK_NULL_HANDLE;
  VkPipelineLayout layout = VK_NULL_HANDLE;
  VkShaderModule vs = VK_NULL_HANDLE, fs = VK_NULL_HANDLE, cs = VK_NULL_HANDLE;
  VkShaderModule tile = VK_NULL_HANDLE;
  VkPipeline scan_pipe = VK_NULL_HANDLE;
  VkSampler src_sampler = VK_NULL_HANDLE;
  VkQueryPool queries = VK_NULL_HANDLE;
  VkCommandPool pool = VK_NULL_HANDLE;
  uint32_t pool_family = UINT32_MAX;
  RingEntry ring[kRing];
  uint32_t ring_next = 0;

  float scale = 1.0f;
  float gpu_ms = 0;
  uint64_t frames = 0;
  uint64_t last_stats_ns = 0;
  uint32_t pass_mode = 0;
  bool warned_queue = false;
};

// ---------------------------------------------------------------- globals --

static std::mutex g_mtx;
static std::unordered_map<void*, std::unique_ptr<InstanceData>> g_instances;
static std::unordered_map<void*, std::unique_ptr<DeviceData>> g_devices;

struct State {
  uint64_t command; // monotonic ms (40), reserved (8), backlight in 1/10000 (16)
  uint64_t stamp;   // monotonic ns, zero while updating
  uint32_t bins[64 + 256];  // linear and sRGB, respectively
  float gpu_ms;
  uint32_t pass, pid, status;
};
static_assert(sizeof(State) == 1312);
static_assert(offsetof(State, stamp) == 8 && offsetof(State, bins) == 16 &&
              offsetof(State, gpu_ms) == 1296 && offsetof(State, status) == 1308);
static State* shared = nullptr;
static constexpr uint32_t kPassInjected = 1, kPassSeparate = 2;
static constexpr uint32_t kLayerPassthrough = 1, kLayerError = 2, kLayerSleeping = 3, kLayerActive = 4;
static uint64_t monotonic_ns() {
  timespec t{};
  clock_gettime(CLOCK_MONOTONIC, &t);
  return uint64_t(t.tv_sec)*1000000000 + t.tv_nsec;
}
template<class... Args> static void log_msg(const char* fmt, Args... args) {
  std::fprintf(stderr, "[adaptive-contrast] ");
  std::fprintf(stderr, fmt, args...);
  std::fputc('\n', stderr);
}
static std::string runtime(const char* file) {
  return std::string(std::getenv("XDG_RUNTIME_DIR")) + "/frame-ac-" + file;
}
static std::string guard_path() { return runtime("incomplete"); }
static void write_status(uint32_t status) {
  if (shared) {
    shared->pid = getpid();
    shared->status = status;
  }
}
static bool g_process_checked = false;
static bool g_process_active = false;  // decided once per process

static InstanceData* get_instance(void* k) {
  std::lock_guard<std::mutex> l(g_mtx);
  auto it = g_instances.find(k);
  return it == g_instances.end() ? nullptr : it->second.get();
}

static DeviceData* get_device(void* k) {
  std::lock_guard<std::mutex> l(g_mtx);
  auto it = g_devices.find(k);
  return it == g_devices.end() ? nullptr : it->second.get();
}

// ------------------------------------------------------ process decisions --

static std::string process_name() {
  std::ifstream f("/proc/self/comm");
  std::string s;
  std::getline(f, s);
  return s;
}

static int read_guard() {
  std::ifstream f(guard_path());
  int n = 0;
  if (f) f >> n;
  return n;
}

static void write_guard(int n) {
  std::ofstream f(guard_path(), std::ios::trunc);
  f << n << "\n";
}

static bool decide_process_active() {
  std::lock_guard<std::mutex> l(g_mtx);
  if (g_process_checked) return g_process_active;
  g_process_checked = true;

  const std::string comm = process_name();
  if (comm != "vrcompositor" && comm != "ac-probe") return false;
  if (!std::getenv("XDG_RUNTIME_DIR")) return false;
  int fd = open(runtime("v3").c_str(), O_RDWR|O_CREAT|O_NOFOLLOW|O_CLOEXEC, 0600);
  if (fd < 0) return false;
  struct stat st{};
  if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_uid != getuid() ||
      (st.st_size == 0 && ftruncate(fd,sizeof(State))) || (st.st_size && st.st_size != sizeof(State))) {
    close(fd);
    return false;
  }
  void* data = mmap(nullptr,sizeof(State),PROT_READ|PROT_WRITE,MAP_SHARED,fd,0);
  close(fd);
  if (data == MAP_FAILED) return false;
  shared = static_cast<State*>(data);
  write_status(kLayerSleeping);
  const int starts = read_guard();
  if (starts >= kGuardMaxStarts) {
    log_msg("crash guard: %d unfinished starts; staying passive. Remove %s to retry.", starts, guard_path().c_str());
    write_status(kLayerPassthrough);
    return false;
  }
  write_guard(starts + 1);
  g_process_active = true;
  return true;
}

// ----------------------------------------------------------------- helpers --

static int32_t find_memory(DeviceData* dv, uint32_t bits, VkMemoryPropertyFlags want) {
  for (uint32_t i = 0; i < dv->mem.memoryTypeCount; ++i)
    if ((bits & (1u << i)) && (dv->mem.memoryTypes[i].propertyFlags & want) == want) return int32_t(i);
  return -1;
}

static bool is_srgb(VkFormat f) {
  return f == VK_FORMAT_B8G8R8A8_SRGB || f == VK_FORMAT_R8G8B8A8_SRGB || f == VK_FORMAT_A8B8G8R8_SRGB_PACK32;
}


#define FX_CHECK(expr)                                                \
  do {                                                                \
    VkResult r_ = (expr);                                             \
    if (r_ != VK_SUCCESS) {                                           \
      log_msg("%s failed: %d (%s:%d)", #expr, r_, __FILE__, __LINE__); \
      return false;                                                   \
    }                                                                 \
  } while (0)

static void destroy_shared(DeviceData* dv);

static bool create_shared_impl(DeviceData* dv) {
  auto& d = dv->d;

  VkShaderModuleCreateInfo smi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
  smi.codeSize = sizeof(fullscreen_spv);
  smi.pCode = fullscreen_spv;
  FX_CHECK(d.CreateShaderModule(dv->device, &smi, nullptr, &dv->vs));
  smi.codeSize = sizeof(contrast_spv);
  smi.pCode = contrast_spv;
  FX_CHECK(d.CreateShaderModule(dv->device, &smi, nullptr, &dv->fs));
  smi.codeSize = sizeof(tile_spv);
  smi.pCode = tile_spv;
  FX_CHECK(d.CreateShaderModule(dv->device, &smi, nullptr, &dv->tile));
  smi.codeSize = sizeof(hist_spv);
  smi.pCode = hist_spv;
  FX_CHECK(d.CreateShaderModule(dv->device, &smi, nullptr, &dv->cs));

  VkSamplerCreateInfo si{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
  si.magFilter = si.minFilter = VK_FILTER_NEAREST;
  si.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
  si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
  si.maxLod = 0.0f;
  FX_CHECK(d.CreateSampler(dv->device, &si, nullptr, &dv->src_sampler));

  VkDescriptorSetLayoutBinding b[3]{};
  b[0] = {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, kPushStages, nullptr};
  b[1] = {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
  b[2] = {2, VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
  VkDescriptorSetLayoutCreateInfo dli{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
  dli.bindingCount = 3;
  dli.pBindings = b;
  FX_CHECK(d.CreateDescriptorSetLayout(dv->device, &dli, nullptr, &dv->dsl));

  VkPushConstantRange pcr{kPushStages, 0, sizeof(PushConstants)};
  VkPipelineLayoutCreateInfo pli{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
  pli.setLayoutCount = 1;
  pli.pSetLayouts = &dv->dsl;
  pli.pushConstantRangeCount = 1;
  pli.pPushConstantRanges = &pcr;
  FX_CHECK(d.CreatePipelineLayout(dv->device, &pli, nullptr, &dv->layout));

  VkComputePipelineCreateInfo cpi{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
  cpi.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
  cpi.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
  cpi.stage.module = dv->cs;
  cpi.stage.pName = "main";
  cpi.layout = dv->layout;
  FX_CHECK(d.CreateComputePipelines(dv->device, VK_NULL_HANDLE, 1, &cpi, nullptr, &dv->scan_pipe));

  VkFenceCreateInfo fi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
  for (auto& e : dv->ring) FX_CHECK(d.CreateFence(dv->device, &fi, nullptr, &e.fence));

  if (dv->props.limits.timestampPeriod > 0.0f) {
    VkQueryPoolCreateInfo qi{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
    qi.queryType = VK_QUERY_TYPE_TIMESTAMP;
    qi.queryCount = kRing * 2;
    if (d.CreateQueryPool(dv->device, &qi, nullptr, &dv->queries) != VK_SUCCESS) dv->queries = VK_NULL_HANDLE;
  }
  return true;
}

static bool create_shared(DeviceData* dv) {
  if (dv->shared_ready) return true;
  if (!create_shared_impl(dv)) {
    destroy_shared(dv);
    return false;
  }
  dv->shared_ready = true;
  return true;
}

static void destroy_shared(DeviceData* dv) {
  auto& d = dv->d;
  VkDevice dev = dv->device;
  if (dv->pool) d.DestroyCommandPool(dev, dv->pool, nullptr);
  if (dv->queries) d.DestroyQueryPool(dev, dv->queries, nullptr);
  for (auto& e : dv->ring) {
    if (e.fence) d.DestroyFence(dev, e.fence, nullptr);
    e = RingEntry{};
  }
  if (dv->scan_pipe) d.DestroyPipeline(dev, dv->scan_pipe, nullptr);
  if (dv->layout) d.DestroyPipelineLayout(dev, dv->layout, nullptr);
  if (dv->dsl) d.DestroyDescriptorSetLayout(dev, dv->dsl, nullptr);
  if (dv->src_sampler) d.DestroySampler(dev, dv->src_sampler, nullptr);
  if (dv->vs) d.DestroyShaderModule(dev, dv->vs, nullptr);
  if (dv->fs) d.DestroyShaderModule(dev, dv->fs, nullptr);
  if (dv->tile) d.DestroyShaderModule(dev, dv->tile, nullptr);
  if (dv->cs) d.DestroyShaderModule(dev, dv->cs, nullptr);
  dv->pool = VK_NULL_HANDLE;
  dv->pool_family = UINT32_MAX;
  dv->queries = VK_NULL_HANDLE;
  dv->layout = VK_NULL_HANDLE;
  dv->dsl = VK_NULL_HANDLE;
  dv->src_sampler = VK_NULL_HANDLE;
  dv->vs = dv->fs = dv->cs = dv->tile = VK_NULL_HANDLE;
  dv->scan_pipe = VK_NULL_HANDLE;
  dv->ring_next = 0;
  dv->shared_ready = false;
}

// Forget every tracking entry that points into `sc` (call with mtx held).
static void untrack_swapchain(DeviceData* dv, Swapchain& sc) {
  std::lock_guard<std::mutex> t(dv->track_mtx);
  auto ours = [&](Slot* s) { return s >= sc.slots.data() && s < sc.slots.data() + sc.slots.size(); };
  for (auto it = dv->shadow_images.begin(); it != dv->shadow_images.end();)
    it = ours(it->second) ? dv->shadow_images.erase(it) : std::next(it);
  for (auto it = dv->shadow_views.begin(); it != dv->shadow_views.end();)
    it = ours(it->second) ? dv->shadow_views.erase(it) : std::next(it);
  for (auto it = dv->fb_slots.begin(); it != dv->fb_slots.end();) {
    auto& v = it->second;
    v.erase(std::remove_if(v.begin(), v.end(), [&](const std::pair<uint32_t, Slot*>& e) { return ours(e.second); }),
            v.end());
    it = v.empty() ? dv->fb_slots.erase(it) : std::next(it);
  }
  for (auto& kv : dv->cmds)
    if (ours(kv.second.slot)) kv.second = CmdTrack{};
}

static void destroy_swapchain_data(DeviceData* dv, Swapchain& sc) {
  untrack_swapchain(dv, sc);
  auto& d = dv->d;
  VkDevice dev = dv->device;
  for (Slot& s : sc.slots) {
    if (s.cmd && dv->pool) d.FreeCommandBuffers(dev, dv->pool, 1, &s.cmd);
    if (s.done) d.DestroySemaphore(dev, s.done, nullptr);
    if (s.fb) d.DestroyFramebuffer(dev, s.fb, nullptr);
    if (s.real_view) d.DestroyImageView(dev, s.real_view, nullptr);
    if (s.shadow_view) d.DestroyImageView(dev, s.shadow_view, nullptr);
    if (s.shadow) d.DestroyImage(dev, s.shadow, nullptr);
    if (s.shadow_mem) d.FreeMemory(dev, s.shadow_mem, nullptr);
    if (s.staging_ptr) d.UnmapMemory(dev, s.staging_mem);
    if (s.staging) d.DestroyBuffer(dev, s.staging, nullptr);
    if (s.staging_mem) d.FreeMemory(dev, s.staging_mem, nullptr);
  }
  if (sc.dpool) d.DestroyDescriptorPool(dev, sc.dpool, nullptr);
  if (sc.pipe) d.DestroyPipeline(dev, sc.pipe, nullptr);
  if (sc.rp) d.DestroyRenderPass(dev, sc.rp, nullptr);
  sc.dpool = VK_NULL_HANDLE;
  sc.pipe = VK_NULL_HANDLE;
  sc.rp = VK_NULL_HANDLE;
}

static bool create_render_pass(DeviceData* dv, Swapchain& sc) {
  VkAttachmentDescription att{};
  att.format = sc.format;
  att.samples = VK_SAMPLE_COUNT_1_BIT;
  att.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;  // every pixel is written
  att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
  att.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
  att.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
  att.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
  att.finalLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
  VkAttachmentReference ref{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
  VkSubpassDescription sub{};
  sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
  sub.colorAttachmentCount = 1;
  sub.pColorAttachments = &ref;
  VkSubpassDependency dep{};
  dep.srcSubpass = VK_SUBPASS_EXTERNAL;
  dep.dstSubpass = 0;
  dep.srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
  dep.dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
  dep.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
  if (sc.tile) {
    // Exactly one fragment per pixel. The input reads only its own pixel
    // before replacing it. No overlap, cross-pixel reads or previous draws.
    att.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
    att.initialLayout = ref.layout = VK_IMAGE_LAYOUT_GENERAL;
    sub.inputAttachmentCount = 1;
    sub.pInputAttachments = &ref;
    dep.srcStageMask |= VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
    dep.dstStageMask |= VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
    dep.dstAccessMask |= VK_ACCESS_INPUT_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT;
  }
  VkRenderPassCreateInfo rpi{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
  rpi.attachmentCount = 1;
  rpi.pAttachments = &att;
  rpi.subpassCount = 1;
  rpi.pSubpasses = &sub;
  rpi.dependencyCount = 1;
  rpi.pDependencies = &dep;
  FX_CHECK(dv->d.CreateRenderPass(dv->device, &rpi, nullptr, &sc.rp));
  return true;
}

static bool create_pipeline(DeviceData* dv, Swapchain& sc) {
  VkPipelineShaderStageCreateInfo st[2]{};
  st[0].sType = st[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
  st[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
  st[0].module = dv->vs;
  st[0].pName = "main";
  st[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
  st[1].module = sc.tile ? dv->tile : dv->fs;
  st[1].pName = "main";

  VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
  VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
  ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
  VkViewport vp{0, 0, float(sc.extent.width), float(sc.extent.height), 0, 1};
  VkRect2D scissor{{0, 0}, sc.extent};
  VkPipelineViewportStateCreateInfo vps{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
  vps.viewportCount = 1;
  vps.pViewports = &vp;
  vps.scissorCount = 1;
  vps.pScissors = &scissor;
  VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
  rs.polygonMode = VK_POLYGON_MODE_FILL;
  rs.cullMode = VK_CULL_MODE_NONE;
  rs.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
  rs.lineWidth = 1.0f;
  VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
  ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
  VkPipelineColorBlendAttachmentState cba{};
  cba.colorWriteMask =
      VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
  VkPipelineColorBlendStateCreateInfo cb{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
  cb.attachmentCount = 1;
  cb.pAttachments = &cba;

  VkGraphicsPipelineCreateInfo gpi{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
  gpi.stageCount = 2;
  gpi.pStages = st;
  gpi.pVertexInputState = &vi;
  gpi.pInputAssemblyState = &ia;
  gpi.pViewportState = &vps;
  gpi.pRasterizationState = &rs;
  gpi.pMultisampleState = &ms;
  gpi.pColorBlendState = &cb;
  gpi.layout = dv->layout;
  gpi.renderPass = sc.rp;
  FX_CHECK(dv->d.CreateGraphicsPipelines(dv->device, VK_NULL_HANDLE, 1, &gpi, nullptr, &sc.pipe));
  return true;
}

static bool create_image_memory(DeviceData* dv, VkImage img, VkDeviceMemory* mem) {
  VkMemoryRequirements req;
  dv->d.GetImageMemoryRequirements(dv->device, img, &req);
  int32_t type = find_memory(dv, req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
  if (type < 0) type = find_memory(dv, req.memoryTypeBits, 0);
  if (type < 0) {
    log_msg("no memory type for image");
    return false;
  }
  VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
  ai.allocationSize = req.size;
  ai.memoryTypeIndex = uint32_t(type);
  FX_CHECK(dv->d.AllocateMemory(dv->device, &ai, nullptr, mem));
  FX_CHECK(dv->d.BindImageMemory(dv->device, img, *mem, 0));
  return true;
}

static bool create_host_buffer(DeviceData* dv, VkDeviceSize size, VkBufferUsageFlags usage, VkBuffer* buf,
                               VkDeviceMemory* mem, void** ptr) {
  auto& d = dv->d;
  VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
  bi.size = size;
  bi.usage = usage;
  bi.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
  FX_CHECK(d.CreateBuffer(dv->device, &bi, nullptr, buf));
  VkMemoryRequirements req;
  d.GetBufferMemoryRequirements(dv->device, *buf, &req);
  const int32_t type = find_memory(dv, req.memoryTypeBits,
                                   VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
  if (type < 0) {
    log_msg("no host-visible coherent memory type");
    return false;
  }
  VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
  ai.allocationSize = req.size;
  ai.memoryTypeIndex = uint32_t(type);
  FX_CHECK(d.AllocateMemory(dv->device, &ai, nullptr, mem));
  FX_CHECK(d.BindBufferMemory(dv->device, *buf, *mem, 0));
  FX_CHECK(d.MapMemory(dv->device, *mem, 0, VK_WHOLE_SIZE, 0, ptr));
  return true;
}

static bool create_slot(DeviceData* dv, Swapchain& sc, const VkSwapchainCreateInfoKHR& ci, Slot& s,
                        VkFormat src_view_format) {
  auto& d = dv->d;
  VkDevice dev = dv->device;
  VkImageCreateInfo ii{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
  ii.imageType = VK_IMAGE_TYPE_2D;
  ii.format = sc.format;
  ii.extent = {sc.extent.width, sc.extent.height, 1};
  ii.mipLevels = 1;
  ii.arrayLayers = 1;
  ii.samples = VK_SAMPLE_COUNT_1_BIT;
  ii.tiling = VK_IMAGE_TILING_OPTIMAL;
    ii.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    ii.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
  ii.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
  if (!sc.tile) {
    FX_CHECK(d.CreateImage(dev, &ii, nullptr, &s.shadow));
    if (!create_image_memory(dv, s.shadow, &s.shadow_mem)) return false;
  }

  VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
  vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
  vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
  vi.image = s.shadow;
  vi.format = src_view_format;
  if (!sc.tile) FX_CHECK(d.CreateImageView(dev, &vi, nullptr, &s.shadow_view));
  vi.image = s.real;
  vi.format = sc.format;
  FX_CHECK(d.CreateImageView(dev, &vi, nullptr, &s.real_view));

  VkFramebufferCreateInfo fi{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
  fi.renderPass = sc.rp;
  fi.attachmentCount = 1;
  fi.pAttachments = &s.real_view;
  fi.width = sc.extent.width;
  fi.height = sc.extent.height;
  fi.layers = 1;
  FX_CHECK(d.CreateFramebuffer(dev, &fi, nullptr, &s.fb));

  if (!create_host_buffer(dv, sizeof(State::bins),
      VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
      &s.staging, &s.staging_mem, &s.staging_ptr)) return false;
  for (int i = sc.tile ? 1 : 0; i < (sc.sample_real ? 2 : 1); ++i) {
    VkDescriptorSet& set = i ? s.direct : s.ds;
    VkDescriptorSetAllocateInfo dai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    dai.descriptorPool = sc.dpool;
    dai.descriptorSetCount = 1;
    dai.pSetLayouts = &dv->dsl;
    FX_CHECK(d.AllocateDescriptorSets(dev, &dai, &set));
    VkDescriptorImageInfo img{dv->src_sampler, i ? s.real_view : s.shadow_view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkDescriptorBufferInfo hist{s.staging, 0, VK_WHOLE_SIZE};
    VkWriteDescriptorSet w[3]{};
    w[0] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 0, 0, 1,
            VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &img, nullptr, nullptr};
    w[1] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 1, 0, 1,
            VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &hist, nullptr};
    VkDescriptorImageInfo input{VK_NULL_HANDLE, s.real_view, VK_IMAGE_LAYOUT_GENERAL};
    w[2] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 2, 0, 1,
            VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT, &input, nullptr, nullptr};
    d.UpdateDescriptorSets(dev, sc.tile ? 3 : 2, w, 0, nullptr);
  }
  VkSemaphoreCreateInfo smi{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
  FX_CHECK(d.CreateSemaphore(dev, &smi, nullptr, &s.done));
  return true;
}

static bool build_swapchain(DeviceData* dv, Swapchain& sc, const VkSwapchainCreateInfoKHR& ci,
                            const std::vector<VkImage>& real) {
  if (!create_shared(dv)) return false;

  const VkFormat src_view = sc.format;
  VkFormatProperties fp{};
  dv->inst->d.GetPhysicalDeviceFormatProperties(dv->phys, src_view, &fp);
  if (!(fp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT)) {
    log_msg("format %d cannot be sampled; leaving swapchain untouched", int(src_view));
    return false;
  }
  sc.linear = is_srgb(sc.format);
  if (!create_render_pass(dv, sc) || !create_pipeline(dv, sc)) return false;

  const uint32_t n = uint32_t(real.size());
  VkDescriptorPoolSize ps[3] = {{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 2 * n},
                                {VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT, 2 * n},
                                {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 2 * n}};
  VkDescriptorPoolCreateInfo dpi{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
  dpi.maxSets = 2 * n;
  dpi.poolSizeCount = 3;
  dpi.pPoolSizes = ps;
  FX_CHECK(dv->d.CreateDescriptorPool(dv->device, &dpi, nullptr, &sc.dpool));

  sc.slots.resize(n);
  for (uint32_t i = 0; i < n; ++i) {
    sc.slots[i].real = real[i];
    if (!create_slot(dv, sc, ci, sc.slots[i], src_view)) return false;
  }
  std::lock_guard<std::mutex> t(dv->track_mtx);
  for (Slot& s : sc.slots) dv->shadow_images[s.real] = &s;
  log_msg("stereo %ux%u format %d (%u images, direct metering %d, input attachment %d)", sc.extent.width,
          sc.extent.height, int(sc.format), n, int(sc.sample_real), int(sc.tile));
  return true;
}

// Waits for every command buffer this layer submitted.
static void wait_our_work(DeviceData* dv) {
  for (RingEntry& e : dv->ring)
    if (e.submitted) dv->d.WaitForFences(dv->device, 1, &e.fence, VK_TRUE, UINT64_MAX);
}

static bool ensure_pool(DeviceData* dv, uint32_t family) {
  if (dv->pool && dv->pool_family == family) return true;
  if (dv->pool) {
    wait_our_work(dv);
    for (auto& kv : dv->swapchains)
      for (Slot& s : kv.second->slots)
        if (s.cmd) {
          dv->d.FreeCommandBuffers(dv->device, dv->pool, 1, &s.cmd);
          s.cmd = VK_NULL_HANDLE;
        }
    dv->d.DestroyCommandPool(dv->device, dv->pool, nullptr);
    dv->pool = VK_NULL_HANDLE;
  }
  VkCommandPoolCreateInfo pi{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
  pi.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
  pi.queueFamilyIndex = family;
  FX_CHECK(dv->d.CreateCommandPool(dv->device, &pi, nullptr, &dv->pool));
  dv->pool_family = family;
  return true;
}

static bool ensure_cmd(DeviceData* dv, Slot& s) {
  if (s.cmd) return true;
  VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
  ai.commandPool = dv->pool;
  ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
  ai.commandBufferCount = 1;
  FX_CHECK(dv->d.AllocateCommandBuffers(dv->device, &ai, &s.cmd));
  if (dv->set_loader_data) dv->set_loader_data(dv->device, s.cmd);
  return true;
}

static void image_barrier(DeviceData* dv, VkCommandBuffer cmd, VkImage img, VkImageLayout from, VkImageLayout to,
                          VkPipelineStageFlags src_stage, VkAccessFlags src_access, VkPipelineStageFlags dst_stage,
                          VkAccessFlags dst_access) {
  VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
  b.srcAccessMask = src_access;
  b.dstAccessMask = dst_access;
  b.oldLayout = from;
  b.newLayout = to;
  b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  b.image = img;
  b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
  dv->d.CmdPipelineBarrier(cmd, src_stage, dst_stage, 0, 0, nullptr, 0, nullptr, 1, &b);
}

static constexpr VkPipelineStageFlags kReadStages =
    VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;  // the pass and the lens scan

static void buffer_barrier(DeviceData* dv, VkCommandBuffer cmd, VkBuffer buf, VkPipelineStageFlags src_stage,
                           VkAccessFlags src_access, VkPipelineStageFlags dst_stage, VkAccessFlags dst_access) {
  VkBufferMemoryBarrier b{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER};
  b.srcAccessMask = src_access;
  b.dstAccessMask = dst_access;
  b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  b.buffer = buf;
  b.size = VK_WHOLE_SIZE;
  dv->d.CmdPipelineBarrier(cmd, src_stage, dst_stage, 0, 0, nullptr, 1, &b, 0, nullptr);
}

// Records the post-process pass for one slot. Every image it touches ends in PRESENT_SRC.
static bool record(DeviceData* dv, Swapchain& sc, Slot& s, bool first, bool last, uint32_t ring_idx, bool timed) {
  auto& d = dv->d;
  VkCommandBuffer cmd = s.cmd;
  FX_CHECK(d.ResetCommandBuffer(cmd, 0));
  VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
  bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
  FX_CHECK(d.BeginCommandBuffer(cmd, &bi));

  if (first && timed) {
    d.CmdResetQueryPool(cmd, dv->queries, ring_idx * 2, 2);
    d.CmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, dv->queries, ring_idx * 2);
  }


  const bool draw = dv->scale < 1.f;
  const bool direct = sc.tile || (!draw && sc.sample_real);
  const VkDescriptorSet ds = direct ? s.direct : s.ds;
  if (direct) {
    image_barrier(dv, cmd, s.real, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                  VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_MEMORY_WRITE_BIT,
                  VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);
  } else {
    // The compositor rendered into the swapchain image and left it in PRESENT_SRC.
    // Copy it to the scratch image, then draw the processed frame back into it.
    image_barrier(dv, cmd, s.real, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                  VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_MEMORY_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                  VK_ACCESS_TRANSFER_READ_BIT);
    image_barrier(dv, cmd, s.shadow, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                  kReadStages, 0, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
    VkImageCopy copy{};
    copy.srcSubresource = copy.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    copy.extent = {sc.extent.width, sc.extent.height, 1};
    d.CmdCopyImage(cmd, s.real, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, s.shadow, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1,
                   &copy);
    image_barrier(dv, cmd, s.shadow, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                  VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, kReadStages,
                  VK_ACCESS_SHADER_READ_BIT);
    if (draw) {
    image_barrier(dv, cmd, s.real, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                  VK_PIPELINE_STAGE_TRANSFER_BIT, 0, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                  VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT);

    } else {
      image_barrier(dv, cmd, s.real, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
                    VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0);
    }
  }

  PushConstants pc{int32_t(sc.extent.width), int32_t(sc.extent.height), sc.linear, dv->scale,
                   std::pow(1.f/dv->scale, 1.f/2.4f), 1.055f*std::pow(.75f*dv->scale, 1.f/2.4f)-.055f};
  d.CmdFillBuffer(cmd, s.staging, 0, VK_WHOLE_SIZE, 0u);
  buffer_barrier(dv, cmd, s.staging, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
                 VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
  d.CmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, dv->scan_pipe);
  d.CmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, dv->layout, 0, 1, &ds, 0, nullptr);
  d.CmdPushConstants(cmd, dv->layout, kPushStages, 0, sizeof(pc), &pc);
  d.CmdDispatch(cmd, 8, 8, 2);
  buffer_barrier(dv, cmd, s.staging, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT,
                 VK_PIPELINE_STAGE_HOST_BIT, VK_ACCESS_HOST_READ_BIT);
  if (direct && draw) {
    image_barrier(dv, cmd, s.real, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL,
                  VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT,
                  VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                  VK_ACCESS_INPUT_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT);
  } else if (direct) {
    image_barrier(dv, cmd, s.real, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
                  VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0);
  }
  if (draw) {
  VkRenderPassBeginInfo rbi{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
  rbi.renderPass = sc.rp;
  rbi.framebuffer = s.fb;
  rbi.renderArea = {{0, 0}, sc.extent};
  d.CmdBeginRenderPass(cmd, &rbi, VK_SUBPASS_CONTENTS_INLINE);
  d.CmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, sc.pipe);
  d.CmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, dv->layout, 0, 1, &ds, 0, nullptr);
  d.CmdPushConstants(cmd, dv->layout, kPushStages, 0, sizeof(pc), &pc);
  d.CmdDraw(cmd, 3, 1, 0, 0);
  d.CmdEndRenderPass(cmd);
  }
  if (last && timed) d.CmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, dv->queries, ring_idx * 2 + 1);
  FX_CHECK(d.EndCommandBuffer(cmd));
  s.stamp = monotonic_ns();
  return true;
}
// Waits for the oldest ring entry, harvests its timing, and makes it reusable.
static uint32_t next_ring_entry(DeviceData* dv) {
  const uint32_t idx = dv->ring_next;
  dv->ring_next = (dv->ring_next + 1) % kRing;
  RingEntry& e = dv->ring[idx];
  if (e.submitted) {
    dv->d.WaitForFences(dv->device, 1, &e.fence, VK_TRUE, UINT64_MAX);
    if (e.timed) {
      uint64_t ts[2] = {0, 0};
      if (dv->d.GetQueryPoolResults(dv->device, dv->queries, idx * 2, 2, sizeof(ts), ts, sizeof(uint64_t),
                                    VK_QUERY_RESULT_64_BIT) == VK_SUCCESS &&
          ts[1] > ts[0]) {
        const float ms = float(double(ts[1] - ts[0]) * dv->props.limits.timestampPeriod / 1.0e6);
        dv->gpu_ms = dv->gpu_ms == 0.0f ? ms : dv->gpu_ms * 0.8f + ms * 0.2f;  // one sample in kTimeEvery frames
      }
    }
    dv->d.ResetFences(dv->device, 1, &e.fence);
    e.submitted = false;
    e.gen += 1;
  }
  return idx;
}

// Makes sure slot `s` is free to re-record (its previous use finished).
static void wait_slot(DeviceData* dv, Slot& s) {
  if (s.ring_idx < 0) return;
  RingEntry& prev = dv->ring[s.ring_idx];
  if (prev.submitted && prev.gen == s.ring_gen) dv->d.WaitForFences(dv->device, 1, &prev.fence, VK_TRUE, UINT64_MAX);

  // Each image has its own coherent storage buffer. Reuse its existing fence
  // instead of synchronously waiting for the current frame to finish.
  if (s.stamp && s.stamp > __atomic_load_n(&shared->stamp, __ATOMIC_RELAXED)) {
    __atomic_store_n(&shared->stamp, uint64_t(0), __ATOMIC_SEQ_CST);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    std::memcpy(shared->bins, s.staging_ptr, sizeof(shared->bins));
    __atomic_store_n(&shared->stamp, s.stamp, __ATOMIC_RELEASE);
  }
  s.stamp = 0;
}

static void publish_stats(DeviceData* dv, const Swapchain& sc, uint32_t mode) {
  if (mode != dv->pass_mode) {
    log_msg("pass mode: %s", mode == kPassInjected ? "injected into the compositor's submit"
                                                            : "separate submit before present (fallback)");
    dv->pass_mode = mode;
  }
  const uint64_t now = monotonic_ns();
  if (now - dv->last_stats_ns < 250000000ull) return;
  dv->last_stats_ns = now;
  shared->pass = mode;
  shared->gpu_ms = dv->gpu_ms;
  write_status(kLayerActive);
}
// Common checks before we record for a queue's family. Call with mtx held.
static bool queue_usable(DeviceData* dv, VkQueue queue, uint32_t* family_out) {
  auto it = dv->queue_family.find(queue);
  const uint32_t family = it == dv->queue_family.end() ? 0 : it->second;
  constexpr uint32_t required = VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT;
  if (family >= dv->families.size() || (dv->families[family].queueFlags & required) != required) {
    if (!dv->warned_queue) {
      log_msg("queue family %u has no graphics support; cannot post-process there", family);
      dv->warned_queue = true;
    }
    return false;
  }
  if (!ensure_pool(dv, family)) return false;
  *family_out = family;
  return true;
}

// ------------------------------------------------------------- intercepts --

static VKAPI_ATTR VkResult VKAPI_CALL CreateInstance(const VkInstanceCreateInfo* ci, const VkAllocationCallbacks* alloc,
                                                     VkInstance* out) {
  auto* chain = const_cast<VkLayerInstanceCreateInfo*>(static_cast<const VkLayerInstanceCreateInfo*>(ci->pNext));
  while (chain && !(chain->sType == VK_STRUCTURE_TYPE_LOADER_INSTANCE_CREATE_INFO && chain->function == VK_LAYER_LINK_INFO))
    chain = const_cast<VkLayerInstanceCreateInfo*>(static_cast<const VkLayerInstanceCreateInfo*>(chain->pNext));
  if (!chain) return VK_ERROR_INITIALIZATION_FAILED;

  PFN_vkGetInstanceProcAddr gipa = chain->u.pLayerInfo->pfnNextGetInstanceProcAddr;
  chain->u.pLayerInfo = chain->u.pLayerInfo->pNext;
  auto create = reinterpret_cast<PFN_vkCreateInstance>(gipa(VK_NULL_HANDLE, "vkCreateInstance"));
  VkResult r = create(ci, alloc, out);
  if (r != VK_SUCCESS) return r;

  auto data = std::make_unique<InstanceData>();
  data->instance = *out;
  load(data->d, *out, gipa);
  std::lock_guard<std::mutex> l(g_mtx);
  g_instances[key(*out)] = std::move(data);
  return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL DestroyInstance(VkInstance inst, const VkAllocationCallbacks* alloc) {
  InstanceData* data = get_instance(key(inst));
  if (!data) return;
  PFN_vkDestroyInstance destroy = data->d.DestroyInstance;
  {
    std::lock_guard<std::mutex> l(g_mtx);
    g_instances.erase(key(inst));
  }
  destroy(inst, alloc);
}

static VKAPI_ATTR VkResult VKAPI_CALL CreateDevice(VkPhysicalDevice phys, const VkDeviceCreateInfo* ci,
                                                   const VkAllocationCallbacks* alloc, VkDevice* out) {
  InstanceData* inst = get_instance(key(phys));
  if (!inst) return VK_ERROR_INITIALIZATION_FAILED;

  PFN_vkSetDeviceLoaderData set_loader_data = nullptr;
  VkLayerDeviceCreateInfo* link = nullptr;
  for (auto* p = const_cast<VkLayerDeviceCreateInfo*>(static_cast<const VkLayerDeviceCreateInfo*>(ci->pNext)); p;
       p = const_cast<VkLayerDeviceCreateInfo*>(static_cast<const VkLayerDeviceCreateInfo*>(p->pNext))) {
    if (p->sType != VK_STRUCTURE_TYPE_LOADER_DEVICE_CREATE_INFO) continue;
    if (p->function == VK_LAYER_LINK_INFO && !link) link = p;
    if (p->function == VK_LOADER_DATA_CALLBACK) set_loader_data = p->u.pfnSetDeviceLoaderData;
  }
  if (!link) return VK_ERROR_INITIALIZATION_FAILED;

  PFN_vkGetInstanceProcAddr gipa = link->u.pLayerInfo->pfnNextGetInstanceProcAddr;
  PFN_vkGetDeviceProcAddr gdpa = link->u.pLayerInfo->pfnNextGetDeviceProcAddr;
  link->u.pLayerInfo = link->u.pLayerInfo->pNext;
  auto create = reinterpret_cast<PFN_vkCreateDevice>(gipa(inst->instance, "vkCreateDevice"));
  VkResult r = create(phys, ci, alloc, out);
  if (r != VK_SUCCESS) return r;

  auto dv = std::make_unique<DeviceData>();
  dv->device = *out;
  dv->phys = phys;
  dv->inst = inst;
  dv->set_loader_data = set_loader_data;
  load(dv->d, *out, gdpa);
  inst->d.GetPhysicalDeviceProperties(phys, &dv->props);
  inst->d.GetPhysicalDeviceMemoryProperties(phys, &dv->mem);
  uint32_t nfam = 0;
  inst->d.GetPhysicalDeviceQueueFamilyProperties(phys, &nfam, nullptr);
  dv->families.resize(nfam);
  inst->d.GetPhysicalDeviceQueueFamilyProperties(phys, &nfam, dv->families.data());

  dv->active = decide_process_active() && dv->d.CreateSwapchainKHR && dv->d.QueuePresentKHR && set_loader_data;
  if (dv->active) log_msg("device '%s' ready for post-processing", dv->props.deviceName);

  std::lock_guard<std::mutex> l(g_mtx);
  g_devices[key(*out)] = std::move(dv);
  return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL DestroyDevice(VkDevice device, const VkAllocationCallbacks* alloc) {
  DeviceData* dv = get_device(key(device));
  if (!dv) return;
  PFN_vkDestroyDevice destroy = dv->d.DestroyDevice;
  {
    std::lock_guard<std::mutex> l(dv->mtx);
    if (dv->active) {
      dv->d.DeviceWaitIdle(device);
      for (auto& kv : dv->swapchains) destroy_swapchain_data(dv, *kv.second);
      dv->swapchains.clear();
      destroy_shared(dv);
    }
  }
  {
    std::lock_guard<std::mutex> l(g_mtx);
    g_devices.erase(key(device));
  }
  destroy(device, alloc);
}

static VKAPI_ATTR void VKAPI_CALL GetDeviceQueue(VkDevice device, uint32_t family, uint32_t index, VkQueue* q) {
  DeviceData* dv = get_device(key(device));
  dv->d.GetDeviceQueue(device, family, index, q);
  if (*q) {
    std::lock_guard<std::mutex> l(dv->mtx);
    dv->queue_family[*q] = family;
  }
}

static VKAPI_ATTR void VKAPI_CALL GetDeviceQueue2(VkDevice device, const VkDeviceQueueInfo2* info, VkQueue* q) {
  DeviceData* dv = get_device(key(device));
  dv->d.GetDeviceQueue2(device, info, q);
  if (*q) {
    std::lock_guard<std::mutex> l(dv->mtx);
    dv->queue_family[*q] = info->queueFamilyIndex;
  }
}

// ---- tracking of the compositor's rendering into shadow images ----

static VKAPI_ATTR VkResult VKAPI_CALL CreateImageView(VkDevice device, const VkImageViewCreateInfo* ci,
                                                      const VkAllocationCallbacks* alloc, VkImageView* out) {
  DeviceData* dv = get_device(key(device));
  if (!dv->active) return dv->d.CreateImageView(device, ci, alloc, out);  // not the compositor: nothing to track
  VkResult r = dv->d.CreateImageView(device, ci, alloc, out);
  if (r == VK_SUCCESS) {
    std::lock_guard<std::mutex> t(dv->track_mtx);
    auto it = dv->shadow_images.find(ci->image);
    if (it != dv->shadow_images.end()) dv->shadow_views[*out] = it->second;
  }
  return r;
}

static VKAPI_ATTR void VKAPI_CALL DestroyImageView(VkDevice device, VkImageView view, const VkAllocationCallbacks* alloc) {
  DeviceData* dv = get_device(key(device));
  if (!dv->active) return dv->d.DestroyImageView(device, view, alloc);  // not the compositor: nothing to track
  {
    std::lock_guard<std::mutex> t(dv->track_mtx);
    dv->shadow_views.erase(view);
  }
  dv->d.DestroyImageView(device, view, alloc);
}

static VKAPI_ATTR VkResult VKAPI_CALL CreateFramebuffer(VkDevice device, const VkFramebufferCreateInfo* ci,
                                                        const VkAllocationCallbacks* alloc, VkFramebuffer* out) {
  DeviceData* dv = get_device(key(device));
  if (!dv->active) return dv->d.CreateFramebuffer(device, ci, alloc, out);  // not the compositor: nothing to track
  VkResult r = dv->d.CreateFramebuffer(device, ci, alloc, out);
  if (r != VK_SUCCESS) return r;
  std::lock_guard<std::mutex> t(dv->track_mtx);
  if (ci->flags & VK_FRAMEBUFFER_CREATE_IMAGELESS_BIT) {
    dv->imageless_fbs[*out] = true;
  } else {
    for (uint32_t i = 0; i < ci->attachmentCount; ++i) {
      auto it = dv->shadow_views.find(ci->pAttachments[i]);
      if (it != dv->shadow_views.end()) dv->fb_slots[*out].emplace_back(i, it->second);
    }
  }
  return r;
}

static VKAPI_ATTR void VKAPI_CALL DestroyFramebuffer(VkDevice device, VkFramebuffer fb, const VkAllocationCallbacks* alloc) {
  DeviceData* dv = get_device(key(device));
  if (!dv->active) return dv->d.DestroyFramebuffer(device, fb, alloc);  // not the compositor: nothing to track
  {
    std::lock_guard<std::mutex> t(dv->track_mtx);
    dv->fb_slots.erase(fb);
    dv->imageless_fbs.erase(fb);
  }
  dv->d.DestroyFramebuffer(device, fb, alloc);
}

static VKAPI_ATTR VkResult VKAPI_CALL CreateRenderPass(VkDevice device, const VkRenderPassCreateInfo* ci,
                                                       const VkAllocationCallbacks* alloc, VkRenderPass* out) {
  DeviceData* dv = get_device(key(device));
  if (!dv->active) return dv->d.CreateRenderPass(device, ci, alloc, out);  // not the compositor: nothing to track
  VkResult r = dv->d.CreateRenderPass(device, ci, alloc, out);
  if (r == VK_SUCCESS) {
    std::vector<VkImageLayout> finals(ci->attachmentCount);
    for (uint32_t i = 0; i < ci->attachmentCount; ++i) finals[i] = ci->pAttachments[i].finalLayout;
    std::lock_guard<std::mutex> t(dv->track_mtx);
    dv->rp_final[*out] = std::move(finals);
  }
  return r;
}

static VKAPI_ATTR VkResult VKAPI_CALL CreateRenderPass2(VkDevice device, const VkRenderPassCreateInfo2* ci,
                                                        const VkAllocationCallbacks* alloc, VkRenderPass* out) {
  DeviceData* dv = get_device(key(device));
  if (!dv->active) return dv->d.CreateRenderPass2(device, ci, alloc, out);  // not the compositor: nothing to track
  VkResult r = dv->d.CreateRenderPass2(device, ci, alloc, out);
  if (r == VK_SUCCESS) {
    std::vector<VkImageLayout> finals(ci->attachmentCount);
    for (uint32_t i = 0; i < ci->attachmentCount; ++i) finals[i] = ci->pAttachments[i].finalLayout;
    std::lock_guard<std::mutex> t(dv->track_mtx);
    dv->rp_final[*out] = std::move(finals);
  }
  return r;
}

static VKAPI_ATTR void VKAPI_CALL DestroyRenderPass(VkDevice device, VkRenderPass rp, const VkAllocationCallbacks* alloc) {
  DeviceData* dv = get_device(key(device));
  if (!dv->active) return dv->d.DestroyRenderPass(device, rp, alloc);  // not the compositor: nothing to track
  {
    std::lock_guard<std::mutex> t(dv->track_mtx);
    dv->rp_final.erase(rp);
  }
  dv->d.DestroyRenderPass(device, rp, alloc);
}

static VKAPI_ATTR VkResult VKAPI_CALL BeginCommandBuffer(VkCommandBuffer cmd, const VkCommandBufferBeginInfo* bi) {
  DeviceData* dv = get_device(key(cmd));
  if (!dv->active) return dv->d.BeginCommandBuffer(cmd, bi);  // not the compositor: nothing to track
  {
    std::lock_guard<std::mutex> t(dv->track_mtx);
    auto it = dv->cmds.find(cmd);
    if (it != dv->cmds.end()) it->second = CmdTrack{};
  }
  return dv->d.BeginCommandBuffer(cmd, bi);
}

// Notes that `cmd` renders into a shadow image via a render pass.
static void track_render_pass(DeviceData* dv, VkCommandBuffer cmd, const VkRenderPassBeginInfo* info) {
  std::lock_guard<std::mutex> t(dv->track_mtx);
  Slot* slot = nullptr;
  uint32_t index = 0;
  auto fb = dv->fb_slots.find(info->framebuffer);
  if (fb != dv->fb_slots.end() && !fb->second.empty()) {
    index = fb->second.front().first;
    slot = fb->second.front().second;
  } else if (dv->imageless_fbs.count(info->framebuffer)) {
    for (const VkBaseInStructure* p = static_cast<const VkBaseInStructure*>(info->pNext); p && !slot; p = p->pNext)
      if (p->sType == VK_STRUCTURE_TYPE_RENDER_PASS_ATTACHMENT_BEGIN_INFO) {
        auto* ab = reinterpret_cast<const VkRenderPassAttachmentBeginInfo*>(p);
        for (uint32_t i = 0; i < ab->attachmentCount && !slot; ++i) {
          auto v = dv->shadow_views.find(ab->pAttachments[i]);
          if (v != dv->shadow_views.end()) {
            slot = v->second;
            index = i;
          }
        }
      }
  }
  if (!slot) return;
  VkImageLayout final_layout = VK_IMAGE_LAYOUT_UNDEFINED;
  auto rp = dv->rp_final.find(info->renderPass);
  if (rp != dv->rp_final.end() && index < rp->second.size()) final_layout = rp->second[index];
  dv->cmds[cmd] = CmdTrack{slot, final_layout};
}

static VKAPI_ATTR void VKAPI_CALL CmdBeginRenderPass(VkCommandBuffer cmd, const VkRenderPassBeginInfo* info,
                                                     VkSubpassContents contents) {
  DeviceData* dv = get_device(key(cmd));
  if (!dv->active) return dv->d.CmdBeginRenderPass(cmd, info, contents);  // not the compositor: nothing to track
  track_render_pass(dv, cmd, info);
  dv->d.CmdBeginRenderPass(cmd, info, contents);
}

static VKAPI_ATTR void VKAPI_CALL CmdBeginRenderPass2(VkCommandBuffer cmd, const VkRenderPassBeginInfo* info,
                                                      const VkSubpassBeginInfo* sub) {
  DeviceData* dv = get_device(key(cmd));
  if (!dv->active) return dv->d.CmdBeginRenderPass2(cmd, info, sub);  // not the compositor: nothing to track
  track_render_pass(dv, cmd, info);
  dv->d.CmdBeginRenderPass2(cmd, info, sub);
}

static VKAPI_ATTR void VKAPI_CALL CmdBeginRendering(VkCommandBuffer cmd, const VkRenderingInfo* info) {
  DeviceData* dv = get_device(key(cmd));
  if (!dv->active) return dv->d.CmdBeginRendering(cmd, info);  // not the compositor: nothing to track
  {
    std::lock_guard<std::mutex> t(dv->track_mtx);
    for (uint32_t i = 0; i < info->colorAttachmentCount; ++i) {
      auto v = dv->shadow_views.find(info->pColorAttachments[i].imageView);
      if (v != dv->shadow_views.end()) {
        dv->cmds[cmd] = CmdTrack{v->second, info->pColorAttachments[i].imageLayout};
        break;
      }
    }
  }
  dv->d.CmdBeginRendering(cmd, info);
}

static VKAPI_ATTR void VKAPI_CALL CmdPipelineBarrier(VkCommandBuffer cmd, VkPipelineStageFlags src,
                                                     VkPipelineStageFlags dst, VkDependencyFlags flags, uint32_t nmem,
                                                     const VkMemoryBarrier* mem, uint32_t nbuf,
                                                     const VkBufferMemoryBarrier* buf, uint32_t nimg,
                                                     const VkImageMemoryBarrier* img) {
  DeviceData* dv = get_device(key(cmd));
  if (!dv->active) return dv->d.CmdPipelineBarrier(cmd, src, dst, flags, nmem, mem, nbuf, buf, nimg, img);  // not the compositor: nothing to track
  if (nimg) {
    std::lock_guard<std::mutex> t(dv->track_mtx);
    for (uint32_t i = 0; i < nimg; ++i) {
      auto s = dv->shadow_images.find(img[i].image);
      if (s != dv->shadow_images.end()) dv->cmds[cmd] = CmdTrack{s->second, img[i].newLayout};
    }
  }
  dv->d.CmdPipelineBarrier(cmd, src, dst, flags, nmem, mem, nbuf, buf, nimg, img);
}

static VKAPI_ATTR void VKAPI_CALL CmdPipelineBarrier2(VkCommandBuffer cmd, const VkDependencyInfo* dep) {
  DeviceData* dv = get_device(key(cmd));
  if (!dv->active) return dv->d.CmdPipelineBarrier2(cmd, dep);  // not the compositor: nothing to track
  if (dep->imageMemoryBarrierCount) {
    std::lock_guard<std::mutex> t(dv->track_mtx);
    for (uint32_t i = 0; i < dep->imageMemoryBarrierCount; ++i) {
      const VkImageMemoryBarrier2& b = dep->pImageMemoryBarriers[i];
      auto s = dv->shadow_images.find(b.image);
      if (s != dv->shadow_images.end()) dv->cmds[cmd] = CmdTrack{s->second, b.newLayout};
    }
  }
  dv->d.CmdPipelineBarrier2(cmd, dep);
}

// ---- submit: append our pass to the compositor's own batch ----

// Last tracked touch of a shadow image by the command buffers of one batch.
static void scan_batch(DeviceData* dv, const VkCommandBuffer* cmds, uint32_t n,
                       std::vector<std::pair<Slot*, VkImageLayout>>& touched) {
  std::lock_guard<std::mutex> t(dv->track_mtx);
  for (uint32_t i = 0; i < n; ++i) {
    auto it = dv->cmds.find(cmds[i]);
    if (it == dv->cmds.end() || !it->second.slot) continue;
    auto found = std::find_if(touched.begin(), touched.end(),
                              [&](const std::pair<Slot*, VkImageLayout>& e) { return e.first == it->second.slot; });
    if (found != touched.end())
      found->second = it->second.layout;
    else
      touched.emplace_back(it->second.slot, it->second.layout);
  }
}

static Swapchain* swapchain_of(DeviceData* dv, Slot* s) {
  for (auto& kv : dv->swapchains) {
    auto& v = kv.second->slots;
    if (s >= v.data() && s < v.data() + v.size()) return kv.second.get();
  }
  return nullptr;
}

// Decides which touched slots get our pass appended to this batch and records
// it. Returns the command buffers to append. Call with mtx held.
static std::vector<VkCommandBuffer> plan_injection(DeviceData* dv,
                                                   const std::vector<std::pair<Slot*, VkImageLayout>>& touched,
                                                   Work work, uint32_t ring_idx, bool timed, bool* first_flag,
                                                   std::vector<Slot*>& injected) {
  std::vector<VkCommandBuffer> extra;
  for (const auto& t : touched) {
    Slot* s = t.first;
    Swapchain* sc = swapchain_of(dv, s);
    if (!sc) continue;
    if (work != Work::Process) continue;  // in place and off: nothing to do
    if (t.second != VK_IMAGE_LAYOUT_PRESENT_SRC_KHR || s->inject != Inject::None) {
      s->inject = Inject::Dirty;  // drawn again or not finished here: present handles it
      continue;
    }
    wait_slot(dv, *s);
    if (!ensure_cmd(dv, *s)) {
      s->inject = Inject::Dirty;
      continue;
    }
    bool ok;
      // Only the first pass of a submit is timed: one query pair per ring entry.
      const bool time_this = timed && *first_flag;
      ok = record(dv, *sc, *s, time_this, time_this, ring_idx, time_this);
      if (ok && time_this) *first_flag = false;
    if (!ok) {
      s->inject = Inject::Dirty;
      continue;
    }
    extra.push_back(s->cmd);
    injected.push_back(s);
  }
  return extra;
}

static void mark_dirty(std::vector<std::vector<std::pair<Slot*, VkImageLayout>>>& touched) {
  for (auto& tb : touched)
    for (auto& t : tb) t.first->inject = Inject::Dirty;
}

static void finish_injection(DeviceData* dv, VkQueue queue, RingEntry& ring, uint32_t ring_idx, bool timed,
                             bool fence_in_batch, const std::vector<Slot*>& injected) {
  // `timed` means the first injected pass carried the timestamp pair.
  // Our fence rode on the compositor's submit when it had none of its own;
  // otherwise an empty submit with it signals once all work queued so far is done.
  if (fence_in_batch || dv->d.QueueSubmit(queue, 0, nullptr, ring.fence) == VK_SUCCESS) {
    ring.submitted = true;
    ring.timed = timed;
  }
  for (Slot* s : injected) {
    s->inject = Inject::Injected;
    s->ring_idx = int(ring_idx);
    s->ring_gen = ring.gen;
  }
}


// An expired worker heartbeat means no compensation, even if killed abruptly.
static Work refresh_params(DeviceData* dv) {
  const uint64_t word = __atomic_load_n(&shared->command, __ATOMIC_ACQUIRE);
  const uint32_t units = word & 65535;
  dv->scale = 1.f;
  // Allow for rounding the target fraction to a whole backlight code.
  if (units < 2350 || units > 10000 || monotonic_ns()/1000000 - (word >> 24) > 400)
    return Work::Off;
  dv->scale = units / 10000.f;
  // At unity only meter. Spread the samples across successive swapchain images.
  if (units == 10000 && (dv->frames % 5 == 1 || dv->frames % 5 == 3 || dv->frames % 5 == 4))
    return Work::Off;
  return Work::Process;
}
static VKAPI_ATTR VkResult VKAPI_CALL QueueSubmit(VkQueue queue, uint32_t count, const VkSubmitInfo* submits,
                                                  VkFence fence) {
  DeviceData* dv = get_device(key(queue));
  if (!dv->active) return dv->d.QueueSubmit(queue, count, submits, fence);

  std::unique_lock<std::mutex> l(dv->mtx);
  const Work work = dv->swapchains.empty() ? Work::Off : refresh_params(dv);
  if (dv->swapchains.empty() || (work != Work::Process)) {
    l.unlock();
    return dv->d.QueueSubmit(queue, count, submits, fence);
  }

  std::vector<std::vector<std::pair<Slot*, VkImageLayout>>> touched(count);
  bool any = false;
  for (uint32_t b = 0; b < count; ++b) {
    scan_batch(dv, submits[b].pCommandBuffers, submits[b].commandBufferCount, touched[b]);
    any |= !touched[b].empty();
  }
  if (!any) {
    l.unlock();
    return dv->d.QueueSubmit(queue, count, submits, fence);
  }
  uint32_t family = 0;
  if (!queue_usable(dv, queue, &family)) {
    mark_dirty(touched);
    l.unlock();
    return dv->d.QueueSubmit(queue, count, submits, fence);
  }

  const uint32_t ring_idx = next_ring_entry(dv);
  RingEntry& ring = dv->ring[ring_idx];
  const bool timed = work == Work::Process && dv->frames % kTimeEvery == 0 && dv->queries &&
                     dv->families[family].timestampValidBits > 0;

  std::vector<VkSubmitInfo> mod(submits, submits + count);
  std::vector<std::vector<VkCommandBuffer>> cmd_lists(count);
  std::vector<std::vector<VkPipelineStageFlags>> stage_lists(count);
  std::vector<Slot*> injected;
  bool first = true;
  for (uint32_t b = 0; b < count; ++b) {
    if (touched[b].empty()) continue;
    std::vector<VkCommandBuffer> extra = plan_injection(dv, touched[b], work, ring_idx, timed, &first, injected);
    if (extra.empty()) continue;
    cmd_lists[b].assign(submits[b].pCommandBuffers, submits[b].pCommandBuffers + submits[b].commandBufferCount);
    cmd_lists[b].insert(cmd_lists[b].end(), extra.begin(), extra.end());
    mod[b].commandBufferCount = uint32_t(cmd_lists[b].size());
    mod[b].pCommandBuffers = cmd_lists[b].data();
    // Our pass writes the real swapchain image as a colour attachment: make
    // sure the batch's waits (the acquire among them) also cover that stage.
    stage_lists[b].assign(submits[b].pWaitDstStageMask, submits[b].pWaitDstStageMask + submits[b].waitSemaphoreCount);
    for (VkPipelineStageFlags& f : stage_lists[b]) f |= VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    mod[b].pWaitDstStageMask = stage_lists[b].empty() ? nullptr : stage_lists[b].data();
  }

  const bool own_fence = fence == VK_NULL_HANDLE && !injected.empty();
  VkResult r = dv->d.QueueSubmit(queue, count, mod.data(), own_fence ? ring.fence : fence);
  if (r == VK_SUCCESS && !injected.empty()) finish_injection(dv, queue, ring, ring_idx, timed && !first, own_fence, injected);
  return r;
}

static VKAPI_ATTR VkResult VKAPI_CALL QueueSubmit2(VkQueue queue, uint32_t count, const VkSubmitInfo2* submits,
                                                   VkFence fence) {
  DeviceData* dv = get_device(key(queue));
  if (!dv->active) return dv->d.QueueSubmit2(queue, count, submits, fence);

  std::unique_lock<std::mutex> l(dv->mtx);
  const Work work = dv->swapchains.empty() ? Work::Off : refresh_params(dv);
  if (dv->swapchains.empty() || (work != Work::Process)) {
    l.unlock();
    return dv->d.QueueSubmit2(queue, count, submits, fence);
  }

  std::vector<std::vector<std::pair<Slot*, VkImageLayout>>> touched(count);
  bool any = false;
  for (uint32_t b = 0; b < count; ++b) {
    std::vector<VkCommandBuffer> cbs(submits[b].commandBufferInfoCount);
    for (uint32_t i = 0; i < submits[b].commandBufferInfoCount; ++i)
      cbs[i] = submits[b].pCommandBufferInfos[i].commandBuffer;
    scan_batch(dv, cbs.data(), uint32_t(cbs.size()), touched[b]);
    any |= !touched[b].empty();
  }
  if (!any) {
    l.unlock();
    return dv->d.QueueSubmit2(queue, count, submits, fence);
  }
  uint32_t family = 0;
  if (!queue_usable(dv, queue, &family)) {
    mark_dirty(touched);
    l.unlock();
    return dv->d.QueueSubmit2(queue, count, submits, fence);
  }

  const uint32_t ring_idx = next_ring_entry(dv);
  RingEntry& ring = dv->ring[ring_idx];
  const bool timed = work == Work::Process && dv->frames % kTimeEvery == 0 && dv->queries &&
                     dv->families[family].timestampValidBits > 0;

  std::vector<VkSubmitInfo2> mod(submits, submits + count);
  std::vector<std::vector<VkCommandBufferSubmitInfo>> cmd_lists(count);
  std::vector<std::vector<VkSemaphoreSubmitInfo>> wait_lists(count);
  std::vector<Slot*> injected;
  bool first = true;
  for (uint32_t b = 0; b < count; ++b) {
    if (touched[b].empty()) continue;
    std::vector<VkCommandBuffer> extra = plan_injection(dv, touched[b], work, ring_idx, timed, &first, injected);
    if (extra.empty()) continue;
    cmd_lists[b].assign(submits[b].pCommandBufferInfos,
                        submits[b].pCommandBufferInfos + submits[b].commandBufferInfoCount);
    for (VkCommandBuffer cb : extra) {
      VkCommandBufferSubmitInfo ci{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO};
      ci.commandBuffer = cb;
      cmd_lists[b].push_back(ci);
    }
    mod[b].commandBufferInfoCount = uint32_t(cmd_lists[b].size());
    mod[b].pCommandBufferInfos = cmd_lists[b].data();
    wait_lists[b].assign(submits[b].pWaitSemaphoreInfos,
                         submits[b].pWaitSemaphoreInfos + submits[b].waitSemaphoreInfoCount);
    for (VkSemaphoreSubmitInfo& w : wait_lists[b]) w.stageMask |= VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
    mod[b].pWaitSemaphoreInfos = wait_lists[b].empty() ? nullptr : wait_lists[b].data();
  }

  const bool own_fence = fence == VK_NULL_HANDLE && !injected.empty();
  VkResult r = dv->d.QueueSubmit2(queue, count, mod.data(), own_fence ? ring.fence : fence);
  if (r == VK_SUCCESS && !injected.empty()) finish_injection(dv, queue, ring, ring_idx, timed && !first, own_fence, injected);
  return r;
}

// ---- swapchain ----

static VKAPI_ATTR VkResult VKAPI_CALL CreateSwapchainKHR(VkDevice device, const VkSwapchainCreateInfoKHR* ci,
                                                         const VkAllocationCallbacks* alloc, VkSwapchainKHR* out) {
  const auto fmt = ci->imageFormat;
  const bool sdr = is_srgb(fmt) || fmt == VK_FORMAT_B8G8R8A8_UNORM || fmt == VK_FORMAT_R8G8B8A8_UNORM ||
    fmt == VK_FORMAT_A8B8G8R8_UNORM_PACK32 || fmt == VK_FORMAT_A2B10G10R10_UNORM_PACK32 ||
    fmt == VK_FORMAT_A2R10G10B10_UNORM_PACK32;
  DeviceData* dv = get_device(key(device));
  auto passthrough = [&]() {return dv->d.CreateSwapchainKHR(device, ci, alloc, out);};
  if (!dv->active || ci->imageArrayLayers != 1 || (ci->flags & VK_SWAPCHAIN_CREATE_PROTECTED_BIT_KHR)
      || ci->imageExtent.width != 4320 || ci->imageExtent.height != 2160 || !sdr ||
      ci->imageColorSpace != VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) {
    if (dv->active) log_msg("ignored %ux%u format %d colorspace %d", ci->imageExtent.width, ci->imageExtent.height,
                            int(fmt), int(ci->imageColorSpace));
    return passthrough();
  }
  VkSurfaceCapabilitiesKHR caps{};
  auto getcaps = dv->inst->d.GetPhysicalDeviceSurfaceCapabilitiesKHR;
  if (!getcaps || getcaps(dv->phys, ci->surface, &caps) != VK_SUCCESS) return passthrough();
  VkSwapchainCreateInfoKHR mod = *ci;
  constexpr auto tile_usage = VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
  const bool tile = (caps.supportedUsageFlags & tile_usage) == tile_usage;
  mod.imageUsage |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | (tile ? tile_usage : VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
  if (mod.imageUsage & ~caps.supportedUsageFlags) return passthrough();
  mod.imageUsage |= caps.supportedUsageFlags & VK_IMAGE_USAGE_SAMPLED_BIT;
  VkResult r = dv->d.CreateSwapchainKHR(device, &mod, alloc, out);
  if (r != VK_SUCCESS) return ci->oldSwapchain ? r : passthrough();
  uint32_t n = 0;
  if (dv->d.GetSwapchainImagesKHR(device, *out, &n, nullptr) != VK_SUCCESS || !n) return VK_SUCCESS;
  std::vector<VkImage> real(n);
  if (dv->d.GetSwapchainImagesKHR(device, *out, &n, real.data()) != VK_SUCCESS) return VK_SUCCESS;
  auto sc = std::make_unique<Swapchain>();
  sc->handle = *out;
  sc->format = ci->imageFormat;
  sc->extent = ci->imageExtent;
  sc->sample_real = mod.imageUsage & VK_IMAGE_USAGE_SAMPLED_BIT;
  sc->tile = tile;

  std::lock_guard<std::mutex> l(dv->mtx);
  if (!build_swapchain(dv, *sc, *ci, real)) {
    destroy_swapchain_data(dv, *sc);
    log_msg("swapchain setup failed; presenting unprocessed");
    write_status(kLayerError);
    return VK_SUCCESS;  // unmanaged: the app gets the real images
  }
  dv->swapchains[*out] = std::move(sc);
  return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL DestroySwapchainKHR(VkDevice device, VkSwapchainKHR swapchain,
                                                      const VkAllocationCallbacks* alloc) {
  DeviceData* dv = get_device(key(device));
  {
    std::lock_guard<std::mutex> l(dv->mtx);
    auto it = dv->swapchains.find(swapchain);
    if (it != dv->swapchains.end()) {
      wait_our_work(dv);
      destroy_swapchain_data(dv, *it->second);
      dv->swapchains.erase(it);
    }
  }
  dv->d.DestroySwapchainKHR(device, swapchain, alloc);
}
static VkResult present_processed(DeviceData* dv, VkQueue queue, const VkPresentInfoKHR* pi) {
  std::unique_lock<std::mutex> l(dv->mtx);
  std::vector<std::pair<Swapchain*, Slot*>> work;
  for (uint32_t i = 0; i < pi->swapchainCount; ++i) {
    auto it = dv->swapchains.find(pi->pSwapchains[i]);
    if (it != dv->swapchains.end() && pi->pImageIndices[i] < it->second->slots.size())
      work.emplace_back(it->second.get(), &it->second->slots[pi->pImageIndices[i]]);
  }
  if (work.empty()) {
    l.unlock();
    return dv->d.QueuePresentKHR(queue, pi);
  }

  const Work what = refresh_params(dv);

  // Fast path: every image was already handled inside the compositor's submit.
  // In place with nothing to process, the frame goes out as the compositor drew it.
  std::vector<std::pair<Swapchain*, Slot*>> todo;
  for (auto& w : work)
    if (w.second->inject != Inject::Injected && (what == Work::Process )) todo.push_back(w);
  for (auto& w : work) w.second->inject = Inject::None;

  dv->frames += 1;
  if (dv->frames == kGuardResetFrames) write_guard(0);

  if (__atomic_load_n(&shared->command, __ATOMIC_RELAXED) == 0) write_status(kLayerSleeping);
  if (todo.empty()) {
    if (what == Work::Process) publish_stats(dv, *work[0].first, kPassInjected);
    l.unlock();
    return dv->d.QueuePresentKHR(queue, pi);
  }

  // Fallback: separate submit right before present.
  uint32_t family = 0;
  if (!queue_usable(dv, queue, &family)) {
    l.unlock();
    return dv->d.QueuePresentKHR(queue, pi);  // frames stay stale; the crash guard handles repeats
  }
  const uint32_t ring_idx = next_ring_entry(dv);
  RingEntry& ring = dv->ring[ring_idx];
  const bool timed = what == Work::Process && dv->frames % kTimeEvery == 0 && dv->queries &&
                     dv->families[family].timestampValidBits > 0;

  std::vector<VkCommandBuffer> cmds;
  std::vector<VkSemaphore> signals;
  for (size_t i = 0; i < todo.size(); ++i) {
    Swapchain& sc = *todo[i].first;
    Slot& s = *todo[i].second;
    wait_slot(dv, s);
    if (!ensure_cmd(dv, s)) {
      l.unlock();
      return dv->d.QueuePresentKHR(queue, pi);
    }
    bool ok;
      ok = record(dv, sc, s, i == 0, i + 1 == todo.size(), ring_idx, timed);
    if (!ok) {
      l.unlock();
      return dv->d.QueuePresentKHR(queue, pi);
    }
    s.ring_idx = int(ring_idx);
    s.ring_gen = ring.gen;
    cmds.push_back(s.cmd);
    signals.push_back(s.done);
  }

  std::vector<VkPipelineStageFlags> stages(pi->waitSemaphoreCount, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
  VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
  si.waitSemaphoreCount = pi->waitSemaphoreCount;
  si.pWaitSemaphores = pi->pWaitSemaphores;
  si.pWaitDstStageMask = stages.data();
  si.commandBufferCount = uint32_t(cmds.size());
  si.pCommandBuffers = cmds.data();
  si.signalSemaphoreCount = uint32_t(signals.size());
  si.pSignalSemaphores = signals.data();
  VkResult r = dv->d.QueueSubmit(queue, 1, &si, ring.fence);
  if (r != VK_SUCCESS) {
    log_msg("vkQueueSubmit failed: %d", r);
    write_status(kLayerError);
    return r;
  }
  ring.submitted = true;
  ring.timed = timed;

  VkPresentInfoKHR out = *pi;
  out.waitSemaphoreCount = uint32_t(signals.size());
  out.pWaitSemaphores = signals.data();
  if (what == Work::Process) publish_stats(dv, *work[0].first, kPassSeparate);
  l.unlock();
  return dv->d.QueuePresentKHR(queue, &out);
}

static VKAPI_ATTR VkResult VKAPI_CALL QueuePresentKHR(VkQueue queue, const VkPresentInfoKHR* pi) {
  DeviceData* dv = get_device(key(queue));
  if (!dv->active) return dv->d.QueuePresentKHR(queue, pi);
  const VkResult r = present_processed(dv, queue, pi);
  return r;
}

// -------------------------------------------------------------- lookup --

struct Hook {
  const char* name;
  PFN_vkVoidFunction fn;
  bool lifecycle;  // hooked even on passive devices (bookkeeping only)
};

#define FX_FN(f) reinterpret_cast<PFN_vkVoidFunction>(&f)
static const Hook kDeviceHooks[] = {
    {"vkDestroyDevice", FX_FN(DestroyDevice), true},
    {"vkGetDeviceQueue", FX_FN(GetDeviceQueue), true},
    {"vkGetDeviceQueue2", FX_FN(GetDeviceQueue2), true},
    {"vkCreateSwapchainKHR", FX_FN(CreateSwapchainKHR), false},
    {"vkDestroySwapchainKHR", FX_FN(DestroySwapchainKHR), false},
    {"vkQueuePresentKHR", FX_FN(QueuePresentKHR), false},
    {"vkQueueSubmit", FX_FN(QueueSubmit), false},
    {"vkQueueSubmit2", FX_FN(QueueSubmit2), false},
    {"vkQueueSubmit2KHR", FX_FN(QueueSubmit2), false},
    {"vkCreateImageView", FX_FN(CreateImageView), false},
    {"vkDestroyImageView", FX_FN(DestroyImageView), false},
    {"vkCreateFramebuffer", FX_FN(CreateFramebuffer), false},
    {"vkDestroyFramebuffer", FX_FN(DestroyFramebuffer), false},
    {"vkCreateRenderPass", FX_FN(CreateRenderPass), false},
    {"vkCreateRenderPass2", FX_FN(CreateRenderPass2), false},
    {"vkCreateRenderPass2KHR", FX_FN(CreateRenderPass2), false},
    {"vkDestroyRenderPass", FX_FN(DestroyRenderPass), false},
    {"vkBeginCommandBuffer", FX_FN(BeginCommandBuffer), false},
    {"vkCmdBeginRenderPass", FX_FN(CmdBeginRenderPass), false},
    {"vkCmdBeginRenderPass2", FX_FN(CmdBeginRenderPass2), false},
    {"vkCmdBeginRenderPass2KHR", FX_FN(CmdBeginRenderPass2), false},
    {"vkCmdBeginRendering", FX_FN(CmdBeginRendering), false},
    {"vkCmdBeginRenderingKHR", FX_FN(CmdBeginRendering), false},
    {"vkCmdPipelineBarrier", FX_FN(CmdPipelineBarrier), false},
    {"vkCmdPipelineBarrier2", FX_FN(CmdPipelineBarrier2), false},
    {"vkCmdPipelineBarrier2KHR", FX_FN(CmdPipelineBarrier2), false},
};
#undef FX_FN

static const Hook* find_hook(const char* name) {
  for (const Hook& h : kDeviceHooks)
    if (std::strcmp(name, h.name) == 0) return &h;
  return nullptr;
}

static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL GetDeviceProcAddr(VkDevice device, const char* name);

static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL GetInstanceProcAddr(VkInstance instance, const char* name) {
  if (std::strcmp(name, "vkGetInstanceProcAddr") == 0) return reinterpret_cast<PFN_vkVoidFunction>(&GetInstanceProcAddr);
  if (std::strcmp(name, "vkCreateInstance") == 0) return reinterpret_cast<PFN_vkVoidFunction>(&CreateInstance);
  if (std::strcmp(name, "vkDestroyInstance") == 0) return reinterpret_cast<PFN_vkVoidFunction>(&DestroyInstance);
  if (std::strcmp(name, "vkCreateDevice") == 0) return reinterpret_cast<PFN_vkVoidFunction>(&CreateDevice);
  if (std::strcmp(name, "vkGetDeviceProcAddr") == 0) return reinterpret_cast<PFN_vkVoidFunction>(&GetDeviceProcAddr);
  if (!instance) return nullptr;
  InstanceData* data = get_instance(key(instance));
  if (!data) return nullptr;
  PFN_vkVoidFunction next = data->d.GetInstanceProcAddr(instance, name);
  // Device-level functions resolved through the instance must still go through
  // us on active devices: every hook checks dv->active first and passes straight
  // through on any other device, tracking nothing.
  if (next)
    if (const Hook* h = find_hook(name)) return h->fn;
  return next;
}

static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL GetDeviceProcAddr(VkDevice device, const char* name) {
  DeviceData* dv = get_device(key(device));
  if (!dv) return nullptr;
  if (std::strcmp(name, "vkGetDeviceProcAddr") == 0) return reinterpret_cast<PFN_vkVoidFunction>(&GetDeviceProcAddr);
  PFN_vkVoidFunction next = dv->d.GetDeviceProcAddr(device, name);
  if (!next) return nullptr;  // not enabled on this device: never claim it
  if (const Hook* h = find_hook(name); h && (h->lifecycle || dv->active)) return h->fn;
  return next;
}

}  // namespace fx

FX_EXPORT VKAPI_ATTR VkResult VKAPI_CALL vkNegotiateLoaderLayerInterfaceVersion(VkNegotiateLayerInterface* v) {
  if (!v || v->sType != LAYER_NEGOTIATE_INTERFACE_STRUCT) return VK_ERROR_INITIALIZATION_FAILED;
  if (v->loaderLayerInterfaceVersion >= 2) {
    v->pfnGetInstanceProcAddr = &fx::GetInstanceProcAddr;
    v->pfnGetDeviceProcAddr = &fx::GetDeviceProcAddr;
    v->pfnGetPhysicalDeviceProcAddr = nullptr;
    v->loaderLayerInterfaceVersion = 2;
  }
  return VK_SUCCESS;
}
