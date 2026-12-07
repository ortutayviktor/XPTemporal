// Included by Engine.cpp (namespace eng). Stage 1: work at present on X-Plane's swapchain image,
// the remote command file (same protocol as the ReShade add-on: remote\cmd.txt, remote\log.txt)
// and screenshots of the presented image.
//
// Present flow when there is work this frame: our command buffer waits on X-Plane's present
// semaphores, does its work on the swapchain image (PRESENT_SRC -> ... -> PRESENT_SRC), signals
// our semaphore, and X-Plane's present then waits on ours instead.

namespace {
// ---------------------------------------------------------------- queues and swapchains
std::mutex g_qmx;
std::map<VkQueue, uint32_t> g_queueFamily;
struct SwapInfo { VkFormat format; VkExtent2D extent; std::vector<VkImage> images; };
std::map<VkSwapchainKHR, SwapInfo> g_swaps;

void onSwapchainCreated(DevTable* t, VkSwapchainKHR s, const VkSwapchainCreateInfoKHR* ci) {
    SwapInfo si{ci->imageFormat, ci->imageExtent, {}};
    uint32_t n = 0;
    t->vkGetSwapchainImagesKHR(t->dev, s, &n, nullptr);
    si.images.resize(n);
    t->vkGetSwapchainImagesKHR(t->dev, s, &n, si.images.data());
    std::lock_guard<std::mutex> lk(g_qmx);
    g_swaps[s] = si;
}

// ---------------------------------------------------------------- per-frame command buffers
struct Slot { VkCommandBuffer cb = VK_NULL_HANDLE; VkFence fence = VK_NULL_HANDLE; VkSemaphore sem = VK_NULL_HANDLE; bool used = false; };
struct PresentCtx {
    bool ready = false, failed = false;
    uint32_t family = 0;
    VkCommandPool pool = VK_NULL_HANDLE;
    Slot slots[3];
    int next = 0;
    // screenshot readback buffer
    VkBuffer buf = VK_NULL_HANDLE;
    VkDeviceMemory mem = VK_NULL_HANDLE;
    VkDeviceSize bufSize = 0;
    void* mapped = nullptr;
};
PresentCtx g_pc;

int findMemType(DevTable* t, uint32_t bits, VkMemoryPropertyFlags want) {
    for (uint32_t i = 0; i < t->memProps.memoryTypeCount; ++i)
        if ((bits & (1u << i)) && (t->memProps.memoryTypes[i].propertyFlags & want) == want) return (int)i;
    return -1;
}

bool initPresent(DevTable* t, uint32_t family) {
    if (g_pc.ready) return true;
    if (g_pc.failed) return false;
    g_pc.failed = true;
    g_pc.family = family;
    VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    pci.queueFamilyIndex = family;
    if (t->vkCreateCommandPool(t->dev, &pci, nullptr, &g_pc.pool) != VK_SUCCESS) { rlog("cannot create command pool"); return false; }
    for (Slot& s : g_pc.slots) {
        VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        ai.commandPool = g_pc.pool;
        ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        ai.commandBufferCount = 1;
        if (t->vkAllocateCommandBuffers(t->dev, &ai, &s.cb) != VK_SUCCESS) { rlog("cannot allocate command buffer"); return false; }
        // dispatchable object made by a layer: the loader's dispatch pointer must be set
        if (t->setLoaderData) t->setLoaderData(t->dev, s.cb);
        else *(void**)s.cb = t->key;
        VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        fci.flags = VK_FENCE_CREATE_SIGNALED_BIT;
        VkSemaphoreCreateInfo sci{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        if (t->vkCreateFence(t->dev, &fci, nullptr, &s.fence) != VK_SUCCESS || t->vkCreateSemaphore(t->dev, &sci, nullptr, &s.sem) != VK_SUCCESS) {
            rlog("cannot create fence/semaphore");
            return false;
        }
    }
    g_pc.failed = false;
    g_pc.ready = true;
    rlog("present hook ready (queue family " + std::to_string(family) + ")");
    return true;
}

bool ensureReadback(DevTable* t, VkDeviceSize size) {
    if (g_pc.buf && g_pc.bufSize >= size) return true;
    if (g_pc.buf) {
        t->vkUnmapMemory(t->dev, g_pc.mem);
        t->vkDestroyBuffer(t->dev, g_pc.buf, nullptr);
        t->vkFreeMemory(t->dev, g_pc.mem, nullptr);
        g_pc.buf = VK_NULL_HANDLE; g_pc.mem = VK_NULL_HANDLE; g_pc.mapped = nullptr; g_pc.bufSize = 0;
    }
    VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bci.size = size;
    bci.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    if (t->vkCreateBuffer(t->dev, &bci, nullptr, &g_pc.buf) != VK_SUCCESS) return false;
    VkMemoryRequirements mr;
    t->vkGetBufferMemoryRequirements(t->dev, g_pc.buf, &mr);
    int type = findMemType(t, mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
    if (type < 0) type = findMemType(t, mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    mai.allocationSize = mr.size;
    mai.memoryTypeIndex = (uint32_t)type;
    if (type < 0 || t->vkAllocateMemory(t->dev, &mai, nullptr, &g_pc.mem) != VK_SUCCESS) {
        t->vkDestroyBuffer(t->dev, g_pc.buf, nullptr); g_pc.buf = VK_NULL_HANDLE; return false;
    }
    t->vkBindBufferMemory(t->dev, g_pc.buf, g_pc.mem, 0);
    t->vkMapMemory(t->dev, g_pc.mem, 0, VK_WHOLE_SIZE, 0, &g_pc.mapped);
    g_pc.bufSize = size;
    return true;
}

void imageBarrier(DevTable* t, VkCommandBuffer cb, VkImage img, VkImageLayout from, VkImageLayout to, VkAccessFlags srcA, VkAccessFlags dstA,
                  VkPipelineStageFlags srcS, VkPipelineStageFlags dstS) {
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.srcAccessMask = srcA; b.dstAccessMask = dstA;
    b.oldLayout = from; b.newLayout = to;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = img;
    b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    t->vkCmdPipelineBarrier(cb, srcS, dstS, 0, 0, nullptr, 0, nullptr, 1, &b);
}

bool writeBmpBGRA(const std::string& path, const uint8_t* px, uint32_t w, uint32_t h, bool bgra) {
    FILE* f = fopen(path.c_str(), "wb");
    if (!f) return false;
    const uint32_t rowBytes = w * 3, pad = (4 - rowBytes % 4) % 4, size = 54 + (rowBytes + pad) * h;
    uint8_t hdr[54] = {'B', 'M'};
    auto put32 = [&](int off, uint32_t v) { memcpy(hdr + off, &v, 4); };
    put32(2, size); put32(10, 54); put32(14, 40); put32(18, w); put32(22, h);
    hdr[26] = 1; hdr[28] = 24;
    fwrite(hdr, 1, 54, f);
    std::vector<uint8_t> row(rowBytes + pad, 0);
    for (int y = (int)h - 1; y >= 0; --y) {
        const uint8_t* p = px + (size_t)y * w * 4;
        for (uint32_t x = 0; x < w; ++x, p += 4) {
            row[x * 3 + 0] = bgra ? p[0] : p[2];
            row[x * 3 + 1] = p[1];
            row[x * 3 + 2] = bgra ? p[2] : p[0];
        }
        fwrite(row.data(), 1, row.size(), f);
    }
    fclose(f);
    return true;
}

struct Job { std::string name; int kind; };  // kind 0 = presented image, 1 = scene copy, 2 = depth copy, 3 = VR eye image (eyeshot)
std::vector<Job> g_jobs;           // readbacks requested for this frame
}  // namespace
#include "EngineEffect.inl"
#include "EngineDlaa.inl"
#include "EngineVr.inl"
namespace {
// ---------------------------------------------------------------- remote commands
std::vector<std::string> g_queue;  // pending lines, front = next
size_t g_qpos = 0;
int g_wait = 0;

void runLine(const std::string& line) {
    std::istringstream in(line);
    std::string cmd;
    in >> cmd;
    if (cmd.empty() || cmd[0] == '#') return;
    if (cmd == "wait") { in >> g_wait; return; }
    if (cmd == "shot" || cmd == "sceneshot" || cmd == "depthshot") {
        std::string n = "shot"; in >> n;
        g_jobs.push_back({n, cmd == "shot" ? 0 : cmd == "sceneshot" ? 1 : 2});
        return;
    }
    if (cmd == "scene") { int on = 1; in >> on; g_sceneOn = on != 0; rlog("scene capture " + std::to_string(on)); return; }
    if (cmd == "uistretch") { int on = 1; in >> on; g_uiStretchOn = on != 0; rlog("ui stretch " + std::to_string(on)); return; }
    if (cmd == "depth") { int on = 1; in >> on; g_depthOn = on != 0; rlog("depth capture " + std::to_string(on)); return; }
    if (cmd == "capstatus") {
        rlog("capture: scene frame " + std::to_string((long long)g_sceneFrame) + " (" + std::to_string(g_scene.ext.width) + "x" +
             std::to_string(g_scene.ext.height) + " fmt " + std::to_string((int)g_scene.fmt) + "), depth frame " + std::to_string((long long)g_depthFrame) +
             " (" + std::to_string(g_depth.ext.width) + "x" + std::to_string(g_depth.ext.height) + " fmt " + std::to_string((int)g_depth.fmt) +
             "), low-res frame " + std::to_string((long long)g_lowFrame));
        return;
    }
    if (cmd == "fsrstatus") {
        rlog("fsr: dispatches " + std::to_string(g_fsr.seen) + ", captured " + std::to_string(g_fsr.captured) + ", size-rejected " +
             std::to_string(g_fsr.sizeRej) + " (last " + std::to_string(g_fsr.lastW) + "x" + std::to_string(g_fsr.lastH) + "), no storage image " +
             std::to_string(g_fsr.noStorage) + ", several storage images " + std::to_string(g_fsr.multi) + " (window-sized one not first " +
             std::to_string(g_fsr.pickedLater) + "); dispatches with unknown cb " + std::to_string(g_fsr.cbMissing) + ", unknown pipeline " +
             std::to_string(g_fsr.hashless));
        return;
    }
    if (cmd == "fsrlog") {  // cmd is the first word only
        unsigned long long n = 20;
        in >> n;
        g_fsrLogUntil = g_frame.load() + n;
        rlog("fsrlog until frame " + std::to_string(g_fsrLogUntil));
        return;
    }
    if (cmd == "census") { writeCensus(); rlog("census written to layer_log.txt"); return; }
    // effect commands, same as the ReShade add-on
    if (cmd == "debug" || cmd == "seti" || cmd == "setf") {
        std::string name = "DebugView";
        if (cmd != "debug") in >> name;
        double v = 0;
        in >> v;
        if (g_fx.ready && !fxUniform(name)) { rlog("uniform not found: " + name); return; }
        g_fxOverrides[name] = {cmd == "setf", cmd == "setf" ? v : (double)(int)v};
        if (g_fx.ready) fxSet(name, {g_fxOverrides[name].v});
        rlog("set " + name + " = " + std::to_string(v));
        return;
    }
    if (cmd == "reload") { g_fxReload = true; rlog("reload requested"); return; }
    if (cmd == "taa") { int on = 1; in >> on; g_fxOn = on != 0; rlog(std::string("technique XPTemporal -> ") + (on ? "1" : "0")); return; }
    if (cmd == "fxstatus") {
        std::lock_guard<std::mutex> lk(g_pmx);
        rlog("effect: ready " + std::to_string(g_fx.ready) + " on " + std::to_string(g_fxOn) + " runs " + std::to_string(g_fxRuns) + " (with scene " + std::to_string(g_fxSceneRuns) + ") resolving " +
             std::to_string(g_resolving.load()) + " payload submits " + std::to_string(g_payloadSubmits) + " (" + std::to_string(g_payload.size()) + " floats)");
        return;
    }
    if (isDlaaCommand(cmd)) { dlaaCommand(cmd, in); return; }
    if (isVrCommand(cmd)) { vrCommand(cmd, in); return; }
    rlog("unknown (or not ported yet): " + line);
}

void pollRemote() {
    if (g_wait > 0) { --g_wait; return; }
    if (g_qpos < g_queue.size()) { runLine(g_queue[g_qpos++]); return; }
    g_queue.clear(); g_qpos = 0;
    if (g_frame % 15 != 0) return;
    const std::string path = remoteDir() + "cmd.txt";
    FILE* f = fopen(path.c_str(), "r");
    if (!f) return;
    char buf[1024];
    while (fgets(buf, sizeof buf, f)) {
        std::string l(buf);
        while (!l.empty() && (l.back() == '\n' || l.back() == '\r')) l.pop_back();
        g_queue.push_back(l);
    }
    fclose(f);
    DeleteFileA(path.c_str());
    rlog("loaded " + std::to_string(g_queue.size()) + " command(s)");
}
}  // namespace

static VKAPI_ATTR void VKAPI_CALL H_vkGetDeviceQueue(VkDevice d, uint32_t f, uint32_t i, VkQueue* q) {
    tbl(d)->vkGetDeviceQueue(d, f, i, q);
    if (q && *q) { std::lock_guard<std::mutex> lk(g_qmx); g_queueFamily[*q] = f; }
}
static VKAPI_ATTR void VKAPI_CALL H_vkGetDeviceQueue2(VkDevice d, const VkDeviceQueueInfo2* qi, VkQueue* q) {
    tbl(d)->vkGetDeviceQueue2(d, qi, q);
    if (q && *q) { std::lock_guard<std::mutex> lk(g_qmx); g_queueFamily[*q] = qi->queueFamilyIndex; }
}
static VKAPI_ATTR void VKAPI_CALL H_vkDestroySwapchainKHR(VkDevice d, VkSwapchainKHR s, const VkAllocationCallbacks* a) {
    { std::lock_guard<std::mutex> lk(g_qmx); g_swaps.erase(s); }
    tbl(d)->vkDestroySwapchainKHR(d, s, a);
}

namespace {
float halfToFloat(uint16_t h) {
    const uint32_t s = (h >> 15) & 1, e = (h >> 10) & 31, m = h & 1023;
    float v;
    if (e == 0) v = m / 1024.0f / 16384.0f;
    else if (e == 31) v = m ? 0.0f : 65504.0f;
    else v = (1.0f + m / 1024.0f) * ldexpf(1.0f, (int)e - 15);
    return s ? -v : v;
}
uint8_t toSrgb8(float x) {
    x = x < 0 ? 0 : x > 1 ? 1 : x;
    const float s = x <= 0.0031308f ? x * 12.92f : 1.055f * powf(x, 1.0f / 2.4f) - 0.055f;
    return (uint8_t)(s * 255.0f + 0.5f);
}
// converts our readback (scene RGBA16F linear, or depth float) into 8-bit BGRA in place-free buffer
std::vector<uint8_t> toBgra8(const void* src, uint32_t w, uint32_t h, int kind) {
    std::vector<uint8_t> out((size_t)w * h * 4);
    for (size_t i = 0; i < (size_t)w * h; ++i) {
        uint8_t* o = &out[i * 4];
        if (kind == 1) {
            const uint16_t* p = (const uint16_t*)src + i * 4;
            o[0] = toSrgb8(halfToFloat(p[2])); o[1] = toSrgb8(halfToFloat(p[1])); o[2] = toSrgb8(halfToFloat(p[0]));
        } else {
            const float d = ((const float*)src)[i] * 10.0f * 255.0f;  // like the effect's raw-depth debug view (x10)
            o[0] = o[1] = o[2] = (uint8_t)(d < 0 ? 0 : d > 255 ? 255 : d);
        }
        o[3] = 255;
    }
    return out;
}
}  // namespace

static VKAPI_ATTR VkResult VKAPI_CALL H_vkQueuePresentKHR(VkQueue q, const VkPresentInfoKHR* pi) {
    g_calls[H_ID_vkQueuePresentKHR].fetch_add(1, std::memory_order_relaxed);
    DevTable* t = tbl(q);
    const uint64_t f = ++g_frame;
    if (f == 600 && !g_censusWritten) { g_censusWritten = true; writeCensus(); }
    SwapInfo si{};
    bool haveSwap = false;
    uint32_t family = 0;
    if (pi->swapchainCount == 1) {
        std::lock_guard<std::mutex> lk(g_qmx);
        auto qi = g_queueFamily.find(q);
        if (qi != g_queueFamily.end()) family = qi->second;
        auto it = g_swaps.find(pi->pSwapchains[0]);
        if (it != g_swaps.end() && pi->pImageIndices[0] < it->second.images.size()) { si = it->second; haveSwap = true; }
    }
    endFrameCapture(t, haveSwap ? si.extent.width : 0, haveSwap ? si.extent.height : 0);
    vrEndFrame(t);
    if (f < g_fsrLogUntil) evlog("present (desktop window)");
    pollRemote();
    if (!haveSwap) { g_jobs.clear(); return t->vkQueuePresentKHR(q, pi); }
    // The effect runs once X-Plane draws a 3D scene (the FSR pass exists only in a flight).
    // In VR the window only mirrors one eye and X-Plane's desktop scene is not drawn: no desktop
    // effect then (VR has its own path, EngineVr.inl).
    const bool vr = vrRecently();
    static bool vrTold = false;
    if (vr != vrTold) { vrTold = vr; rlog(vr ? "VR detected: desktop effect paused" : "VR off: desktop effect resumes"); }
    const bool wantFx = g_fxOn && g_scene.img != VK_NULL_HANDLE && !vr;
    if (!wantFx && g_jobs.empty()) return t->vkQueuePresentKHR(q, pi);
    if (!initPresent(t, family)) { g_jobs.clear(); return t->vkQueuePresentKHR(q, pi); }
    const bool fx = wantFx && fxPrepare(t, si.extent.width, si.extent.height, si.format);

    // ---- one readback per frame (consecutive shots = consecutive frames)
    Job job{"", 0};
    bool haveJob = false;
    if (!g_jobs.empty()) { job = g_jobs.front(); g_jobs.erase(g_jobs.begin()); haveJob = true; }
    const VkImage swapImg = si.images[pi->pImageIndices[0]];
    OwnImage* own = haveJob && job.kind == 1 ? &g_scene : haveJob && job.kind == 2 ? &g_depth : haveJob && job.kind == 3 ? &g_eyeShot : nullptr;
    if (own && (!own->img || own->layout != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL)) { rlog(job.name + ": nothing captured yet"); haveJob = false; own = nullptr; }
    const uint32_t w = own ? own->ext.width : si.extent.width, h = own ? own->ext.height : si.extent.height;
    const uint32_t bpp = job.kind == 1 ? 8 : job.kind == 3 ? fmtBytes(g_eyeShot.fmt) : 4;
    if (haveJob && !ensureReadback(t, (VkDeviceSize)w * h * bpp)) { rlog("readback buffer failed"); haveJob = false; }
    if (!fx && !haveJob) return t->vkQueuePresentKHR(q, pi);

    // ---- our command buffer: effect (on the swapchain image), then the readback
    const int slotIdx = g_pc.next;
    Slot& s = g_pc.slots[slotIdx];
    g_pc.next = (g_pc.next + 1) % 3;
    t->vkWaitForFences(t->dev, 1, &s.fence, VK_TRUE, UINT64_MAX);
    t->vkResetFences(t->dev, 1, &s.fence);
    t->vkResetCommandBuffer(s.cb, 0);
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    t->vkBeginCommandBuffer(s.cb, &bi);
    FxFrame fin;
    std::vector<float> pay;  // the plugin's data, taken once for this frame
    if (fx) {
        {
            std::lock_guard<std::mutex> lk(g_pmx);
            pay = g_payload;
            fin.payloadFresh = g_payloadFresh;
            g_payloadFresh = false;
        }
        fin.payload = &pay;
        fin.color = swapImg;
        fin.colorLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
        fin.ext = si.extent;
        fin.scene = &g_scene;
        fin.sceneUi = (g_sceneUiFrame == g_sceneFrame && g_sceneUi.img) ? &g_sceneUi : &g_scene;
        fin.sceneValid = g_sceneFrame + 1 == f;  // copied while X-Plane recorded this very frame
        fin.depth = g_depth.img ? &g_depth : nullptr;
        fin.slot = slotIdx;
        dlaaPrepare(t, s.cb, fin, f);  // may record the DLSS feature creation
        fxUpdate(t, fin);
        fxRecord(t, s.cb, fin);
    } else if (g_dlaaStateV == 1) g_dlaaStateV = 0;
    if (haveJob) {
        VkBufferImageCopy rg{};
        rg.imageExtent = {w, h, 1};
        if (!own) {
            rg.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            imageBarrier(t, s.cb, swapImg, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_MEMORY_WRITE_BIT,
                         VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
            t->vkCmdCopyImageToBuffer(s.cb, swapImg, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, g_pc.buf, 1, &rg);
            imageBarrier(t, s.cb, swapImg, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_ACCESS_TRANSFER_READ_BIT, 0,
                         VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT);
        } else {
            rg.imageSubresource = {own->aspect, 0, 0, 1};
            barrier(t, s.cb, own->img, own->fullAspect, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_MEMORY_WRITE_BIT,
                    VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
            t->vkCmdCopyImageToBuffer(s.cb, own->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, g_pc.buf, 1, &rg);
            barrier(t, s.cb, own->img, own->fullAspect, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_TRANSFER_READ_BIT,
                    VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
        }
        VkMemoryBarrier hb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        hb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        hb.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
        t->vkCmdPipelineBarrier(s.cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &hb, 0, nullptr, 0, nullptr);
    }
    t->vkEndCommandBuffer(s.cb);

    std::vector<VkPipelineStageFlags> stages(pi->waitSemaphoreCount, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
    VkSubmitInfo sub{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    sub.waitSemaphoreCount = pi->waitSemaphoreCount;
    sub.pWaitSemaphores = pi->pWaitSemaphores;
    sub.pWaitDstStageMask = stages.data();
    sub.commandBufferCount = 1;
    sub.pCommandBuffers = &s.cb;
    sub.signalSemaphoreCount = 1;
    sub.pSignalSemaphores = &s.sem;
    VkResult sr = t->vkQueueSubmit(q, 1, &sub, s.fence);
    if (sr != VK_SUCCESS) {
        rlog("engine submit failed " + std::to_string((int)sr));
        if (fx) g_resolving = false;
        return t->vkQueuePresentKHR(q, pi);
    }
    if (fx && !g_resolving.load()) {
        g_resolving = true;  // the plugin may now find XPT_SubmitPayload and start its jitter
        rlog("effect: first frame resolved (" + std::to_string(si.extent.width) + "x" + std::to_string(si.extent.height) + ", present queue family " +
             std::to_string(family) + ")");
    }
    VkPresentInfoKHR mod = *pi;
    mod.waitSemaphoreCount = 1;
    mod.pWaitSemaphores = &s.sem;
    const VkResult pr = t->vkQueuePresentKHR(q, &mod);
    if (!haveJob) return pr;

    // test helper: wait for this frame's copy and write the file now
    t->vkWaitForFences(t->dev, 1, &s.fence, VK_TRUE, UINT64_MAX);
    bool ok;
    if (!own) ok = writeBmpBGRA(remoteDir() + job.name + ".bmp", (const uint8_t*)g_pc.mapped, w, h,
                                si.format == VK_FORMAT_B8G8R8A8_SRGB || si.format == VK_FORMAT_B8G8R8A8_UNORM);
    else if (job.kind == 3) ok = writeEyeShot(job.name, g_pc.mapped, w, h, g_eyeShot.fmt);
    else ok = writeBmpBGRA(remoteDir() + job.name + ".bmp", toBgra8(g_pc.mapped, w, h, job.kind).data(), w, h, true);
    rlog((job.kind == 0 ? "shot " : job.kind == 1 ? "sceneshot " : job.kind == 2 ? "depthshot " : "eyeshot ") + job.name + (ok ? " saved " : " write failed ") +
         std::to_string(w) + "x" + std::to_string(h));
    return pr;
}

// ---------------------------------------------------------------- data from the plugin
void submitPayload(const float* data, int count, uint32_t) {
    if (!data || count <= 0) return;
    if (g_frame.load() < g_fsrLogUntil) evlog("plugin payload submitted");
    std::lock_guard<std::mutex> lk(g_pmx);
    g_payload.assign(data, data + std::min(count, 1024));
    g_payloadFresh = true;
    ++g_payloadSubmits;
}
int renderSize(int* w, int* h) {
    uint32_t vw = 0, vh = 0;
    if (dynamicSize(&vw, &vh, g_frame.load())) {  // dynamic resolution: the 3D viewport
        if (w) *w = (int)vw;
        if (h) *h = (int)vh;
        return 1;
    }
    const uint64_t seen = g_lowFrame;
    if (seen == ~0ull || g_frame.load() > seen + 3) return 0;
    if (w) *w = (int)g_renderW.load();
    if (h) *h = (int)g_renderH.load();
    return 1;
}

// For the plugin's live resolution switch: X-Plane's render-buffer size (= its main depth buffer),
// the window size, and whether X-Plane runs its own upscale pass (its buffers were built small).
// 0 = nothing measured recently (menu, loading): do not touch the resolution then.
int bufferInfo(int* bufW, int* bufH, int* winW, int* winH, int* smallBuffers) {
    const uint64_t vf = g_vpFrame.load();
    if (vf == ~0ull || g_frame.load() > vf + 10) return 0;
    if (bufW) *bufW = (int)g_bufW.load();
    if (bufH) *bufH = (int)g_bufH.load();
    if (winW) *winW = (int)g_bbW;
    if (winH) *winH = (int)g_bbH;
    const uint64_t lf = g_lowFrame;
    if (smallBuffers) *smallBuffers = (lf != ~0ull && g_frame.load() <= lf + 10) ? 1 : 0;
    return 1;
}
