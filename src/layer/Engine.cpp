// XPTemporal engine (see Engine.h). Stage 0: census of the Vulkan calls X-Plane really uses
// when ReShade is not in the process, so the later stages hook exactly those variants.
#include "Engine.h"
#include "FxCompile.h"
#include "XrShared.h"
#include "nvsdk_ngx_vk.h"
#include "nvsdk_ngx_helpers_vk.h"
#include <algorithm>
#include <windows.h>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <set>
#include <sstream>
#include <vector>

namespace eng {
namespace {

// ---------------------------------------------------------------- hooked functions
// SIMPLE: counted and passed on (census). CUSTOM: implemented in the .inl files.
#define XPT_SIMPLE_HOOKS(X) \
    X(vkCmdBeginRenderPass, void, (VkCommandBuffer c, const VkRenderPassBeginInfo* a, VkSubpassContents b), (c, a, b)) \
    X(vkCmdBeginRenderPass2, void, (VkCommandBuffer c, const VkRenderPassBeginInfo* a, const VkSubpassBeginInfo* b), (c, a, b)) \
    X(vkCmdBeginRenderPass2KHR, void, (VkCommandBuffer c, const VkRenderPassBeginInfo* a, const VkSubpassBeginInfo* b), (c, a, b)) \
    X(vkCmdBeginRenderingKHR, void, (VkCommandBuffer c, const VkRenderingInfo* a), (c, a)) \
    X(vkUpdateDescriptorSetWithTemplateKHR, void, (VkDevice d, VkDescriptorSet s, VkDescriptorUpdateTemplate t, const void* p), (d, s, t, p)) \
    X(vkCmdPushDescriptorSetKHR, void, (VkCommandBuffer c, VkPipelineBindPoint bp, VkPipelineLayout l, uint32_t s, uint32_t n, const VkWriteDescriptorSet* w), (c, bp, l, s, n, w)) \
    X(vkCmdPushDescriptorSetWithTemplateKHR, void, (VkCommandBuffer c, VkDescriptorUpdateTemplate t, VkPipelineLayout l, uint32_t s, const void* p), (c, t, l, s, p)) \
    X(vkCmdPushDescriptorSet2KHR, void, (VkCommandBuffer c, const VkPushDescriptorSetInfoKHR* i), (c, i)) \
    X(vkCmdBindDescriptorSets2KHR, void, (VkCommandBuffer c, const VkBindDescriptorSetsInfoKHR* i), (c, i)) \
    X(vkCmdBindDescriptorBuffersEXT, void, (VkCommandBuffer c, uint32_t n, const VkDescriptorBufferBindingInfoEXT* i), (c, n, i)) \
    X(vkCmdBindShadersEXT, void, (VkCommandBuffer c, uint32_t n, const VkShaderStageFlagBits* st, const VkShaderEXT* sh), (c, n, st, sh)) \
    X(vkCmdDrawIndirectCount, void, (VkCommandBuffer c, VkBuffer b, VkDeviceSize o, VkBuffer cb, VkDeviceSize co, uint32_t n, uint32_t s), (c, b, o, cb, co, n, s)) \
    X(vkCmdDrawIndexedIndirectCount, void, (VkCommandBuffer c, VkBuffer b, VkDeviceSize o, VkBuffer cb, VkDeviceSize co, uint32_t n, uint32_t s), (c, b, o, cb, co, n, s)) \
    X(vkCmdDrawMeshTasksEXT, void, (VkCommandBuffer c, uint32_t x, uint32_t y, uint32_t z), (c, x, y, z)) \
    X(vkCmdDispatchIndirect, void, (VkCommandBuffer c, VkBuffer b, VkDeviceSize o), (c, b, o)) \
    X(vkCmdDispatchBase, void, (VkCommandBuffer c, uint32_t bx, uint32_t by, uint32_t bz, uint32_t x, uint32_t y, uint32_t z), (c, bx, by, bz, x, y, z)) \
    X(vkCmdExecuteCommands, void, (VkCommandBuffer c, uint32_t n, const VkCommandBuffer* s), (c, n, s)) \
    X(vkQueueSubmit2,VkResult, (VkQueue q, uint32_t n, const VkSubmitInfo2* s, VkFence f), (q, n, s, f)) \
    X(vkQueueSubmit2KHR, VkResult, (VkQueue q, uint32_t n, const VkSubmitInfo2* s, VkFence f), (q, n, s, f)) \
    X(vkCreateGraphicsPipelines, VkResult, (VkDevice d, VkPipelineCache pc, uint32_t n, const VkGraphicsPipelineCreateInfo* ci, const VkAllocationCallbacks* a, VkPipeline* p), (d, pc, n, ci, a, p)) \
    X(vkCreateRenderPass, VkResult, (VkDevice d, const VkRenderPassCreateInfo* ci, const VkAllocationCallbacks* a, VkRenderPass* r), (d, ci, a, r)) \
    X(vkCreateRenderPass2, VkResult, (VkDevice d, const VkRenderPassCreateInfo2* ci, const VkAllocationCallbacks* a, VkRenderPass* r), (d, ci, a, r)) \
    X(vkCreateRenderPass2KHR, VkResult, (VkDevice d, const VkRenderPassCreateInfo2* ci, const VkAllocationCallbacks* a, VkRenderPass* r), (d, ci, a, r)) \
    X(vkCreateShadersEXT, VkResult, (VkDevice d, uint32_t n, const VkShaderCreateInfoEXT* ci, const VkAllocationCallbacks* a, VkShaderEXT* s), (d, n, ci, a, s))

#define XPT_CUSTOM_HOOKS(X) \
    X(vkGetDeviceQueue, void, (VkDevice d, uint32_t f, uint32_t i, VkQueue* q), (d, f, i, q)) \
    X(vkGetDeviceQueue2, void, (VkDevice d, const VkDeviceQueueInfo2* qi, VkQueue* q), (d, qi, q)) \
    X(vkDestroySwapchainKHR, void, (VkDevice d, VkSwapchainKHR s, const VkAllocationCallbacks* a), (d, s, a)) \
    X(vkQueuePresentKHR, VkResult, (VkQueue q, const VkPresentInfoKHR* pi), (q, pi)) \
    X(vkCreateSwapchainKHR, VkResult, (VkDevice d, const VkSwapchainCreateInfoKHR* ci, const VkAllocationCallbacks* a, VkSwapchainKHR* s), (d, ci, a, s)) \
    X(vkCreateShaderModule, VkResult, (VkDevice d, const VkShaderModuleCreateInfo* ci, const VkAllocationCallbacks* a, VkShaderModule* m), (d, ci, a, m)) \
    X(vkCreateComputePipelines, VkResult, (VkDevice d, VkPipelineCache pc, uint32_t n, const VkComputePipelineCreateInfo* ci, const VkAllocationCallbacks* a, VkPipeline* p), (d, pc, n, ci, a, p)) \
    X(vkCreateImage, VkResult, (VkDevice d, const VkImageCreateInfo* ci, const VkAllocationCallbacks* a, VkImage* img), (d, ci, a, img)) \
    X(vkDestroyImage, void, (VkDevice d, VkImage img, const VkAllocationCallbacks* a), (d, img, a)) \
    X(vkCreateImageView, VkResult, (VkDevice d, const VkImageViewCreateInfo* ci, const VkAllocationCallbacks* a, VkImageView* v), (d, ci, a, v)) \
    X(vkDestroyImageView, void, (VkDevice d, VkImageView v, const VkAllocationCallbacks* a), (d, v, a)) \
    X(vkCreateDescriptorUpdateTemplate, VkResult, (VkDevice d, const VkDescriptorUpdateTemplateCreateInfo* ci, const VkAllocationCallbacks* a, VkDescriptorUpdateTemplate* t), (d, ci, a, t)) \
    X(vkCreateDescriptorUpdateTemplateKHR, VkResult, (VkDevice d, const VkDescriptorUpdateTemplateCreateInfo* ci, const VkAllocationCallbacks* a, VkDescriptorUpdateTemplate* t), (d, ci, a, t)) \
    X(vkUpdateDescriptorSets, void, (VkDevice d, uint32_t n, const VkWriteDescriptorSet* w, uint32_t m, const VkCopyDescriptorSet* cp), (d, n, w, m, cp)) \
    X(vkUpdateDescriptorSetWithTemplate, void, (VkDevice d, VkDescriptorSet s, VkDescriptorUpdateTemplate t, const void* p), (d, s, t, p)) \
    X(vkCmdBindPipeline, void, (VkCommandBuffer c, VkPipelineBindPoint bp, VkPipeline p), (c, bp, p)) \
    X(vkCmdBindDescriptorSets, void, (VkCommandBuffer c, VkPipelineBindPoint bp, VkPipelineLayout l, uint32_t f, uint32_t n, const VkDescriptorSet* s, uint32_t dn, const uint32_t* dyn), (c, bp, l, f, n, s, dn, dyn)) \
    X(vkCmdDispatch, void, (VkCommandBuffer c, uint32_t x, uint32_t y, uint32_t z), (c, x, y, z)) \
    X(vkCmdBeginRendering, void, (VkCommandBuffer c, const VkRenderingInfo* a), (c, a)) \
    X(vkCmdEndRendering, void, (VkCommandBuffer c), (c)) \
    X(vkCmdSetViewport, void, (VkCommandBuffer c, uint32_t f, uint32_t n, const VkViewport* v), (c, f, n, v)) \
    X(vkCmdDraw, void, (VkCommandBuffer c, uint32_t a, uint32_t b, uint32_t d, uint32_t e), (c, a, b, d, e)) \
    X(vkCmdDrawIndexed, void, (VkCommandBuffer c, uint32_t a, uint32_t b, uint32_t d, int32_t e, uint32_t f), (c, a, b, d, e, f)) \
    X(vkCmdDrawIndirect, void, (VkCommandBuffer c, VkBuffer b, VkDeviceSize o, uint32_t n, uint32_t s), (c, b, o, n, s)) \
    X(vkCmdDrawIndexedIndirect, void, (VkCommandBuffer c, VkBuffer b, VkDeviceSize o, uint32_t n, uint32_t s), (c, b, o, n, s)) \
    X(vkQueueSubmit, VkResult, (VkQueue q, uint32_t n, const VkSubmitInfo* s, VkFence f), (q, n, s, f)) \
    X(vkBeginCommandBuffer, VkResult, (VkCommandBuffer c, const VkCommandBufferBeginInfo* bi), (c, bi)) \
    X(vkCreatePipelineLayout, VkResult, (VkDevice d, const VkPipelineLayoutCreateInfo* ci, const VkAllocationCallbacks* a, VkPipelineLayout* l), (d, ci, a, l)) \
    X(vkCmdPushConstants, void, (VkCommandBuffer c, VkPipelineLayout l, VkShaderStageFlags st, uint32_t o, uint32_t n, const void* v), (c, l, st, o, n, v))

#define XPT_ALL_HOOKS(X) XPT_SIMPLE_HOOKS(X) XPT_CUSTOM_HOOKS(X)

// Device functions we only call (the next layer's), never hook.
#define XPT_CALLS(X) \
    X(vkCreateCommandPool) X(vkAllocateCommandBuffers) X(vkEndCommandBuffer) \
    X(vkResetCommandBuffer) X(vkCmdPipelineBarrier) X(vkCmdCopyImageToBuffer) X(vkCreateBuffer) X(vkDestroyBuffer) \
    X(vkGetBufferMemoryRequirements) X(vkAllocateMemory) X(vkFreeMemory) X(vkBindBufferMemory) X(vkMapMemory) \
    X(vkUnmapMemory) X(vkCreateFence) X(vkWaitForFences) X(vkResetFences) X(vkCreateSemaphore) \
    X(vkGetSwapchainImagesKHR) X(vkDeviceWaitIdle) X(vkGetImageMemoryRequirements) X(vkBindImageMemory) X(vkCmdCopyImage) \
    X(vkDestroyPipelineLayout) X(vkCreateDescriptorSetLayout) X(vkDestroyDescriptorSetLayout) \
    X(vkCreateDescriptorPool) X(vkDestroyDescriptorPool) X(vkAllocateDescriptorSets) X(vkCreateSampler) X(vkDestroySampler) \
    X(vkDestroyPipeline) X(vkDestroyShaderModule) X(vkCmdSetScissor) X(vkCmdClearColorImage) X(vkCmdBlitImage) \
    X(vkCmdClearDepthStencilImage) X(vkCmdCopyBufferToImage) X(vkCreateQueryPool) X(vkCmdResetQueryPool) X(vkCmdWriteTimestamp) X(vkGetQueryPoolResults)

enum HookId {
#define X(name, ret, params, args) H_ID_##name,
    XPT_ALL_HOOKS(X)
#undef X
    H_COUNT
};
const char* kHookNames[] = {
#define X(name, ret, params, args) #name,
    XPT_ALL_HOOKS(X)
#undef X
};

struct DevTable {
    void* key = nullptr;  // loader dispatch pointer shared by the device, its queues and command buffers
    VkDevice dev = VK_NULL_HANDLE;
    VkInstance inst = VK_NULL_HANDLE;
    VkPhysicalDevice pd = VK_NULL_HANDLE;
    PFN_vkGetInstanceProcAddr gipa = nullptr;  // next layer, instance level (for NGX)
    PFN_vkGetDeviceProcAddr gdpa = nullptr;
    bool ngxExts = false;  // VK_NVX_binary_import + VK_NVX_image_view_handle enabled (DLSS)
    PFN_vkSetDeviceLoaderData setLoaderData = nullptr;
#define X(name, ret, params, args) PFN_##name name = nullptr;
    XPT_ALL_HOOKS(X)
#undef X
#define X(name) PFN_##name name = nullptr;
    XPT_CALLS(X)
#undef X
    VkPhysicalDeviceMemoryProperties memProps{};
    float tsPeriod = 0;  // ns per GPU timestamp tick (0 = unknown)
};

// X-Plane creates one device; a few slots cover NGX helpers or re-creation. Written only at
// device creation/destruction, read lock-free on every hooked call.
constexpr int kMaxDev = 8;
std::atomic<DevTable*> g_tables[kMaxDev];
std::mutex g_tableMx;

template <typename T> void* dkey(T h) { return *(void**)h; }
template <typename T> DevTable* tbl(T h) {
    void* k = dkey(h);
    for (auto& s : g_tables) { DevTable* t = s.load(std::memory_order_acquire); if (t && t->key == k) return t; }
    return nullptr;
}

// ---------------------------------------------------------------- census
std::atomic<uint64_t> g_calls[H_COUNT];
std::atomic<uint64_t> g_frame{0};
std::mutex g_cmx;
struct ModInfo { uint64_t hash; size_t size; VkPipelineLayout layout = VK_NULL_HANDLE; };
std::map<VkShaderModule, ModInfo> g_modules;
std::map<VkPipeline, ModInfo> g_computePipes;
std::set<uint64_t> g_computeHashes;
uint64_t g_inlineModules = 0;
bool g_censusWritten = false;

uint64_t fnv1a(const void* p, size_t n) {
    uint64_t h = 1469598103934665603ull;
    const uint8_t* b = (const uint8_t*)p;
    for (size_t i = 0; i < n; ++i) { h ^= b[i]; h *= 1099511628211ull; }
    return h;
}

std::string hex(uint64_t v) { char b[24]; snprintf(b, sizeof b, "%016llx", (unsigned long long)v); return b; }

void writeCensus() {
    std::ostringstream o;
    o << "census at frame " << g_frame.load() << " (ReShade64.dll loaded: " << (GetModuleHandleA("ReShade64.dll") ? "YES" : "no") << ")\n";
    o << "  calls:";
    int k = 0;
    for (int i = 0; i < H_COUNT; ++i) {
        const uint64_t n = g_calls[i].load();
        o << (k++ % 4 == 0 ? "\n    " : "   ") << kHookNames[i] << "=" << n;
    }
    std::lock_guard<std::mutex> lk(g_cmx);
    o << "\n  shader modules " << g_modules.size() << ", inline modules in pipelines " << g_inlineModules << ", compute pipelines "
      << g_computePipes.size() << "; compute shader hashes:";
    k = 0;
    for (uint64_t h : g_computeHashes) o << (k++ % 6 == 0 ? "\n    " : " ") << hex(h);
    static const uint64_t kFsrNative = 0xf897657f75f2ff15ull, kFsrUpscale = 0x6e0ed52841d4a70full;
    o << "\n  X-Plane FSR native f897657f.. " << (g_computeHashes.count(kFsrNative) ? "FOUND" : "missing") << ", FSR upscale 6e0ed528.. "
      << (g_computeHashes.count(kFsrUpscale) ? "FOUND" : "missing");
    layerLog(o.str());
}

int g_wanted = -1;
std::atomic<bool> g_resolving{false};  // set by the effect runtime once it ran (stage 3)
}  // namespace

bool resolving() { return wanted() && g_resolving.load(); }

bool wanted() {
    if (g_wanted < 0) {
        char p[MAX_PATH] = {};
        GetModuleFileNameA(nullptr, p, MAX_PATH);
        const char* b = strrchr(p, '\\');
        b = b ? b + 1 : p;
        bool w = _stricmp(b, "X-Plane.exe") == 0 && !GetModuleHandleA("ReShade64.dll");
        if (w) {
            if (FILE* f = fopen((xptDataDir() + "config.txt").c_str(), "r")) {
                char word[64];
                while (fscanf(f, "%63s", word) == 1) if (!strcmp(word, "noengine")) w = false;
                fclose(f);
            }
        }
        g_wanted = w ? 1 : 0;
        layerLog(std::string("engine ") + (w ? "ACTIVE (X-Plane without ReShade)" : "inactive"));
    }
    return g_wanted == 1;
}

// ---------------------------------------------------------------- simple hooks
#define X(name, ret, params, args)                                         \
    static VKAPI_ATTR ret VKAPI_CALL H_##name params {                     \
        g_calls[H_ID_##name].fetch_add(1, std::memory_order_relaxed);      \
        return tbl(XPT_FIRST_ARG args)->name args;                         \
    }
#define XPT_FIRST_ARG(a, ...) a
XPT_SIMPLE_HOOKS(X)
#undef X

// ---------------------------------------------------------------- custom hooks
#include "EngineCapture.inl"
#include "EnginePresent.inl"

static VKAPI_ATTR VkResult VKAPI_CALL H_vkCreateSwapchainKHR(VkDevice d, const VkSwapchainCreateInfoKHR* ci, const VkAllocationCallbacks* a, VkSwapchainKHR* s) {
    g_calls[H_ID_vkCreateSwapchainKHR].fetch_add(1, std::memory_order_relaxed);
    std::ostringstream o;
    o << "vkCreateSwapchainKHR " << ci->imageExtent.width << "x" << ci->imageExtent.height << " format " << ci->imageFormat << " colorspace "
      << ci->imageColorSpace << " usage 0x" << std::hex << ci->imageUsage << " flags 0x" << ci->flags << std::dec << " images>=" << ci->minImageCount
      << " present mode " << ci->presentMode << " sharing " << ci->imageSharingMode << " pNext " << (ci->pNext ? "yes" : "no");
    for (const VkBaseInStructure* p = (const VkBaseInStructure*)ci->pNext; p; p = p->pNext) o << " [sType " << p->sType << "]";
    layerLog(o.str());
    DevTable* t = tbl(d);
    VkResult r = t->vkCreateSwapchainKHR(d, ci, a, s);
    if (r == VK_SUCCESS) onSwapchainCreated(t, *s, ci);
    return r;
}

static VKAPI_ATTR VkResult VKAPI_CALL H_vkCreateShaderModule(VkDevice d, const VkShaderModuleCreateInfo* ci, const VkAllocationCallbacks* a, VkShaderModule* m) {
    g_calls[H_ID_vkCreateShaderModule].fetch_add(1, std::memory_order_relaxed);
    VkResult r = tbl(d)->vkCreateShaderModule(d, ci, a, m);
    if (r == VK_SUCCESS && ci->pCode) {
        ModInfo mi{fnv1a(ci->pCode, ci->codeSize), ci->codeSize};
        std::lock_guard<std::mutex> lk(g_cmx);
        g_modules[*m] = mi;
    }
    return r;
}

static VKAPI_ATTR VkResult VKAPI_CALL H_vkCreateComputePipelines(VkDevice d, VkPipelineCache pc, uint32_t n, const VkComputePipelineCreateInfo* ci,
                                                                 const VkAllocationCallbacks* a, VkPipeline* p) {
    g_calls[H_ID_vkCreateComputePipelines].fetch_add(1, std::memory_order_relaxed);
    VkResult r = tbl(d)->vkCreateComputePipelines(d, pc, n, ci, a, p);
    if (r != VK_SUCCESS && r != VK_PIPELINE_COMPILE_REQUIRED) return r;
    std::lock_guard<std::mutex> lk(g_cmx);
    for (uint32_t i = 0; i < n; ++i) {
        if (!p[i]) continue;
        ModInfo mi{0, 0};
        auto it = g_modules.find(ci[i].stage.module);
        if (it != g_modules.end()) mi = it->second;
        else
            for (const VkBaseInStructure* s = (const VkBaseInStructure*)ci[i].stage.pNext; s; s = s->pNext)
                if (s->sType == VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO) {
                    const auto* smci = (const VkShaderModuleCreateInfo*)s;
                    mi = {fnv1a(smci->pCode, smci->codeSize), smci->codeSize};
                    ++g_inlineModules;
                }
        mi.layout = ci[i].layout;
        g_computePipes[p[i]] = mi;
        if (mi.hash) g_computeHashes.insert(mi.hash);
    }
    return r;
}

// ---------------------------------------------------------------- device lifetime
void onDeviceCreated(VkInstance inst, VkPhysicalDevice pd, VkDevice dev, PFN_vkGetInstanceProcAddr gipa, PFN_vkGetDeviceProcAddr gdpa,
                     PFN_vkSetDeviceLoaderData setLoaderData, const VkDeviceCreateInfo* ci) {
    if (!wanted()) return;
    auto* t = new DevTable();
    t->key = dkey(dev);
    t->dev = dev;
    t->inst = inst;
    t->pd = pd;
    t->gipa = gipa;
    t->gdpa = gdpa;
    {
        int n = 0;
        for (uint32_t i = 0; i < ci->enabledExtensionCount; ++i)
            if (!strcmp(ci->ppEnabledExtensionNames[i], "VK_NVX_binary_import") || !strcmp(ci->ppEnabledExtensionNames[i], "VK_NVX_image_view_handle")) ++n;
        t->ngxExts = n == 2;
    }
    t->setLoaderData = setLoaderData;
#define X(name, ret, params, args) t->name = (PFN_##name)gdpa(dev, #name);
    XPT_ALL_HOOKS(X)
#undef X
#define X(name) t->name = (PFN_##name)gdpa(dev, #name);
    XPT_CALLS(X)
#undef X
    if (auto gmp = (PFN_vkGetPhysicalDeviceMemoryProperties)gipa(inst, "vkGetPhysicalDeviceMemoryProperties")) gmp(pd, &t->memProps);
    if (auto gpp = (PFN_vkGetPhysicalDeviceProperties)gipa(inst, "vkGetPhysicalDeviceProperties")) {
        VkPhysicalDeviceProperties pp{};
        gpp(pd, &pp);
        t->tsPeriod = pp.limits.timestampPeriod;
    }
    std::ostringstream o;
    o << "engine: device " << dev << " enabled extensions (" << ci->enabledExtensionCount << "):";
    for (uint32_t i = 0; i < ci->enabledExtensionCount; ++i) o << (i % 4 == 0 ? "\n    " : " ") << ci->ppEnabledExtensionNames[i];
    o << "\n  queues:";
    for (uint32_t i = 0; i < ci->queueCreateInfoCount; ++i)
        o << " family " << ci->pQueueCreateInfos[i].queueFamilyIndex << " x" << ci->pQueueCreateInfos[i].queueCount;
    o << "\n  pNext features:";
    for (const VkBaseInStructure* p = (const VkBaseInStructure*)ci->pNext; p; p = p->pNext) o << " " << p->sType;
    layerLog(o.str());
    {
        // queue -> family (X-Plane's vkGetDeviceQueue calls do not all pass through this layer)
        std::lock_guard<std::mutex> lk(g_qmx);
        for (uint32_t i = 0; i < ci->queueCreateInfoCount; ++i)
            for (uint32_t k = 0; k < ci->pQueueCreateInfos[i].queueCount; ++k) {
                VkQueue q = VK_NULL_HANDLE;
                if (t->vkGetDeviceQueue) t->vkGetDeviceQueue(dev, ci->pQueueCreateInfos[i].queueFamilyIndex, k, &q);
                if (q) g_queueFamily[q] = ci->pQueueCreateInfos[i].queueFamilyIndex;
            }
    }
    if (!g_dev) g_dev = t;
    std::lock_guard<std::mutex> lk(g_tableMx);
    for (auto& s : g_tables)
        if (!s.load()) { s.store(t, std::memory_order_release); return; }
    layerLog("engine: no free device slot");
    delete t;
}

void onDeviceDestroyed(VkDevice dev) {
    std::lock_guard<std::mutex> lk(g_tableMx);
    void* k = dkey(dev);
    for (auto& s : g_tables) {
        DevTable* t = s.load();
        if (t && t->key == k && t == g_dev) { vrShutdown(t); dlaaShutdown(t); }  // NGX objects belong to this device
        if (t && t->key == k) { s.store(nullptr, std::memory_order_release); /* leaked on purpose: calls may still be in flight */ }
    }
}

PFN_vkVoidFunction hook(VkDevice dev, const char* name) {
    if (!wanted() || !dev) return nullptr;
    DevTable* t = tbl(dev);
    if (!t) return nullptr;
#define X(fn, ret, params, args) \
    if (!strcmp(name, #fn)) return t->fn ? (PFN_vkVoidFunction)H_##fn : nullptr;
    XPT_ALL_HOOKS(X)
#undef X
    return nullptr;
}

}  // namespace eng
