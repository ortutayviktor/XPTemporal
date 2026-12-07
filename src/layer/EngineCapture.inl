// Included by Engine.cpp (namespace eng). Stage 2: the pre-UI scene image and the depth buffer,
// captured inside X-Plane's own command buffers, without ReShade.
//
// Scene: X-Plane always runs an FSR compute pass (native f897657f.., or the "Rendering
// Resolution" upscale 6e0ed528..) on the finished 3D image, before any menu or window is drawn.
// We let it run, then copy its output (storage image, layout GENERAL) into our own image.
// Depth: per frame we count draws per depth buffer (dynamic rendering), pick the full-resolution
// one with the most draws, and copy it right before the first pass that discards it
// (storeOp != STORE), i.e. after the last pass that still keeps it.

namespace {
const std::string& remoteDir() { return xptDataDir(); }
void rlog(const std::string& s) {
    if (FILE* f = fopen((remoteDir() + "log.txt").c_str(), "a")) { fprintf(f, "[%llu] engine: %s\n", (unsigned long long)g_frame.load(), s.c_str()); fclose(f); }
}

const uint64_t kFsrNative = 0xf897657f75f2ff15ull;   // native resolution (sharpen only), 1:1
const uint64_t kFsrUpscale = 0x6e0ed52841d4a70full;  // "Rendering Resolution" below native: EASU upscale

// ---------------------------------------------------------------- X-Plane's images and views
struct ImgInfo { VkFormat fmt; VkExtent3D ext; uint32_t layers, mips; VkSampleCountFlagBits samples; VkImageUsageFlags usage; };
std::mutex g_rmx;  // guards everything in this block
std::map<VkImage, ImgInfo> g_images;
struct ViewRec { VkImage img; VkImageViewType type; uint32_t baseLayer, layerCount; };
std::map<VkImageView, ViewRec> g_views;
std::map<VkPipelineLayout, uint32_t> g_layoutSets;  // pipeline layout -> number of descriptor sets

// descriptor update templates: the image entries only
struct TplEntry { uint32_t binding, element, count; VkDescriptorType type; size_t offset, stride; };
std::map<VkDescriptorUpdateTemplate, std::vector<TplEntry>> g_templates;
struct SetImg { uint32_t key; VkImageView view; VkImageLayout layout; bool storage; };  // key = binding * 4096 + element
std::map<VkDescriptorSet, std::vector<SetImg>> g_setImgs;

bool isImageType(VkDescriptorType t) {
    return t == VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE || t == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE || t == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
}
void setImage(std::vector<SetImg>& v, uint32_t key, VkImageView view, VkImageLayout layout, bool storage) {
    for (SetImg& s : v) if (s.key == key) { s.view = view; s.layout = layout; s.storage = storage; return; }
    v.push_back({key, view, layout, storage});
}

// per command buffer: bound compute pipeline + sets, current depth attachment
struct BindRec { VkPipelineLayout layout; uint32_t first; std::vector<VkDescriptorSet> sets; std::vector<uint32_t> dyn; };
struct PushRec { VkPipelineLayout layout; VkShaderStageFlags stages; uint32_t offset; std::vector<uint8_t> data; };
struct CbState {
    VkPipeline compute = VK_NULL_HANDLE;
    std::vector<VkDescriptorSet> sets;
    // compute binding calls still in effect (replayed after we record our own compute work, e.g.
    // NGX, into X-Plane's command buffer) and compute push constants
    std::vector<BindRec> binds;
    std::vector<PushRec> pushes;
    uint32_t fsrDispatches = 0;  // FSR dispatches recorded since vkBeginCommandBuffer
    VkImage depth = VK_NULL_HANDLE;
    uint32_t depthLayers = 0;    // VR: eye layers (bit mask) the current depth pass draws into
    uint32_t vpW = 0, vpH = 0;  // extent of the last viewport set (x + width, bottom edge)
};
std::map<VkCommandBuffer, CbState> g_cbs;
// One image bound to an FSR dispatch (with the view's array-layer range)
struct BoundImg { VkImage img; ImgInfo info; VkImageLayout layout; bool storage; uint32_t baseLayer, layerCount; VkImageViewType viewType; };
// EngineVr.inl: X-Plane's FSR pass on the per-eye (layered) VR images; before = true: called before
// the dispatch is recorded, returns true to skip it
bool vrOnDispatch(DevTable* t, VkCommandBuffer cb, uint64_t hash, const CbState& st, const std::vector<BoundImg>& imgs, bool before);
void evlog(const std::string& s);  // event-order log (only while fsrlog runs)
bool vrSignal();                   // EngineVr.inl: the plugin says VR is on (or no plugin data at all)

// ---------------------------------------------------------------- our own images
struct OwnImage {
    VkImage img = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    VkDeviceMemory mem = VK_NULL_HANDLE;
    VkFormat fmt = VK_FORMAT_UNDEFINED;
    VkExtent2D ext{0, 0};
    VkImageAspectFlags aspect = 0, fullAspect = 0;
    VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;  // after our last recorded use
};
struct Retired { uint64_t frame; OwnImage o; };
std::vector<Retired> g_retired;
DevTable* g_dev = nullptr;  // X-Plane's device (first device the engine saw)

bool hasStencil(VkFormat f) { return f == VK_FORMAT_D32_SFLOAT_S8_UINT || f == VK_FORMAT_D24_UNORM_S8_UINT || f == VK_FORMAT_D16_UNORM_S8_UINT; }
bool isDepth(VkFormat f) { return f == VK_FORMAT_D32_SFLOAT || f == VK_FORMAT_D16_UNORM || f == VK_FORMAT_X8_D24_UNORM_PACK32 || hasStencil(f); }

void destroyOwn(DevTable* t, OwnImage& o) {
    if (o.view) t->vkDestroyImageView(t->dev, o.view, nullptr);
    if (o.img) t->vkDestroyImage(t->dev, o.img, nullptr);
    if (o.mem) t->vkFreeMemory(t->dev, o.mem, nullptr);
    o = OwnImage{};
}
void retireOwn(OwnImage& o) {
    if (o.img) g_retired.push_back({g_frame.load(), o});
    o = OwnImage{};
}
void reapRetired(DevTable* t) {
    for (size_t i = 0; i < g_retired.size();) {
        if (g_frame.load() >= g_retired[i].frame + 8) { destroyOwn(t, g_retired[i].o); g_retired[i] = g_retired.back(); g_retired.pop_back(); }
        else ++i;
    }
}

bool ensureOwn(DevTable* t, OwnImage& o, VkFormat fmt, uint32_t w, uint32_t h, VkImageUsageFlags usage, const char* what) {
    if (o.img && o.fmt == fmt && o.ext.width == w && o.ext.height == h) return true;
    retireOwn(o);
    VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ci.imageType = VK_IMAGE_TYPE_2D;
    ci.format = fmt;
    ci.extent = {w, h, 1};
    ci.mipLevels = 1;
    ci.arrayLayers = 1;
    ci.samples = VK_SAMPLE_COUNT_1_BIT;
    ci.tiling = VK_IMAGE_TILING_OPTIMAL;
    ci.usage = usage;
    ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (t->vkCreateImage(t->dev, &ci, nullptr, &o.img) != VK_SUCCESS) { o = OwnImage{}; return false; }
    VkMemoryRequirements mr;
    t->vkGetImageMemoryRequirements(t->dev, o.img, &mr);
    VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    mai.allocationSize = mr.size;
    int type = -1;
    for (uint32_t i = 0; i < t->memProps.memoryTypeCount; ++i)
        if ((mr.memoryTypeBits & (1u << i)) && (t->memProps.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) { type = (int)i; break; }
    mai.memoryTypeIndex = (uint32_t)type;
    if (type < 0 || t->vkAllocateMemory(t->dev, &mai, nullptr, &o.mem) != VK_SUCCESS) { destroyOwn(t, o); return false; }
    t->vkBindImageMemory(t->dev, o.img, o.mem, 0);
    o.fmt = fmt;
    o.ext = {w, h};
    o.fullAspect = isDepth(fmt) ? (VkImageAspectFlags)(VK_IMAGE_ASPECT_DEPTH_BIT | (hasStencil(fmt) ? VK_IMAGE_ASPECT_STENCIL_BIT : 0)) : VK_IMAGE_ASPECT_COLOR_BIT;
    o.aspect = isDepth(fmt) ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
    VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vi.image = o.img;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = fmt;
    vi.subresourceRange = {o.aspect, 0, 1, 0, 1};
    if (t->vkCreateImageView(t->dev, &vi, nullptr, &o.view) != VK_SUCCESS) { destroyOwn(t, o); return false; }
    o.layout = VK_IMAGE_LAYOUT_UNDEFINED;
    rlog(std::string(what) + " image " + std::to_string(w) + "x" + std::to_string(h) + " format " + std::to_string((int)fmt));
    return true;
}

void barrier(DevTable* t, VkCommandBuffer cb, VkImage img, VkImageAspectFlags aspect, VkImageLayout from, VkImageLayout to, VkAccessFlags srcA,
             VkAccessFlags dstA, VkPipelineStageFlags srcS, VkPipelineStageFlags dstS) {
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.srcAccessMask = srcA; b.dstAccessMask = dstA;
    b.oldLayout = from; b.newLayout = to;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = img;
    b.subresourceRange = {aspect, 0, 1, 0, 1};
    t->vkCmdPipelineBarrier(cb, srcS, dstS, 0, 0, nullptr, 0, nullptr, 1, &b);
}

// copy a whole single-mip image of X-Plane (in layout srcLayout) into our image (same format/size)
void copyInto(DevTable* t, VkCommandBuffer cb, VkImage src, VkImageLayout srcLayout, VkAccessFlags srcAccess, VkPipelineStageFlags srcStage,
              VkAccessFlags backAccess, VkPipelineStageFlags backStage, OwnImage& dst) {
    const VkImageLayout copyLayout = srcLayout == VK_IMAGE_LAYOUT_GENERAL ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    barrier(t, cb, src, dst.fullAspect, srcLayout, copyLayout, srcAccess, VK_ACCESS_TRANSFER_READ_BIT, srcStage, VK_PIPELINE_STAGE_TRANSFER_BIT);
    // ALL_COMMANDS: the previous frame's effect may still be reading this image (write-after-read)
    barrier(t, cb, dst.img, dst.fullAspect, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT,
            VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    VkImageCopy rg{};
    rg.srcSubresource = {dst.aspect, 0, 0, 1};
    rg.dstSubresource = {dst.aspect, 0, 0, 1};
    rg.extent = {dst.ext.width, dst.ext.height, 1};
    t->vkCmdCopyImage(cb, src, copyLayout, dst.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &rg);
    barrier(t, cb, dst.img, dst.fullAspect, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT,
            VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
    barrier(t, cb, src, dst.fullAspect, copyLayout, srcLayout, VK_ACCESS_TRANSFER_READ_BIT, backAccess, VK_PIPELINE_STAGE_TRANSFER_BIT, backStage);
    dst.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
}

// ---- array layers (VR: X-Plane keeps both eyes in one 2-layer image)
void barrierL(DevTable* t, VkCommandBuffer cb, VkImage img, VkImageAspectFlags aspect, uint32_t layer, VkImageLayout from, VkImageLayout to,
              VkAccessFlags srcA, VkAccessFlags dstA, VkPipelineStageFlags srcS, VkPipelineStageFlags dstS) {
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.srcAccessMask = srcA; b.dstAccessMask = dstA;
    b.oldLayout = from; b.newLayout = to;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = img;
    b.subresourceRange = {aspect, 0, 1, layer, 1};
    t->vkCmdPipelineBarrier(cb, srcS, dstS, 0, 0, nullptr, 0, nullptr, 1, &b);
}
const VkAccessFlags kAnyAccess = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT |
                                 VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
// one array layer of X-Plane's image (in srcLayout, left in srcLayout) -> our 2D image (same format and size), SHADER_READ_ONLY after
void copyLayerInto(DevTable* t, VkCommandBuffer cb, VkImage src, VkImageLayout srcLayout, uint32_t layer, OwnImage& dst) {
    const VkImageLayout cl = srcLayout == VK_IMAGE_LAYOUT_GENERAL ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    barrierL(t, cb, src, dst.fullAspect, layer, srcLayout, cl, kAnyAccess, VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
             VK_PIPELINE_STAGE_TRANSFER_BIT);
    barrier(t, cb, dst.img, dst.fullAspect, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT,
            VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    VkImageCopy rg{};
    rg.srcSubresource = {dst.aspect, 0, layer, 1};
    rg.dstSubresource = {dst.aspect, 0, 0, 1};
    rg.extent = {dst.ext.width, dst.ext.height, 1};
    t->vkCmdCopyImage(cb, src, cl, dst.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &rg);
    barrier(t, cb, dst.img, dst.fullAspect, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT,
            VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
    barrierL(t, cb, src, dst.fullAspect, layer, cl, srcLayout, VK_ACCESS_TRANSFER_READ_BIT, kAnyAccess, VK_PIPELINE_STAGE_TRANSFER_BIT,
             VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
    dst.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
}
// our 2D colour image (layout GENERAL, stays GENERAL) -> one array layer of X-Plane's image (in dstLayout, left in dstLayout)
void copyIntoLayer(DevTable* t, VkCommandBuffer cb, const OwnImage& src, VkImage dst, VkImageLayout dstLayout, uint32_t layer) {
    const VkImageLayout dl = dstLayout == VK_IMAGE_LAYOUT_GENERAL ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    const VkImageAspectFlags col = VK_IMAGE_ASPECT_COLOR_BIT;
    barrier(t, cb, src.img, col, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, kAnyAccess, VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
            VK_PIPELINE_STAGE_TRANSFER_BIT);
    barrierL(t, cb, dst, col, layer, dstLayout, dl, kAnyAccess, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    VkImageCopy rg{};
    rg.srcSubresource = {col, 0, 0, 1};
    rg.dstSubresource = {col, 0, layer, 1};
    rg.extent = {src.ext.width, src.ext.height, 1};
    t->vkCmdCopyImage(cb, src.img, VK_IMAGE_LAYOUT_GENERAL, dst, dl, 1, &rg);
    barrierL(t, cb, dst, col, layer, dl, dstLayout, VK_ACCESS_TRANSFER_WRITE_BIT, kAnyAccess, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
    barrier(t, cb, src.img, col, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, VK_ACCESS_TRANSFER_READ_BIT, kAnyAccess, VK_PIPELINE_STAGE_TRANSFER_BIT,
            VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
}

// ---------------------------------------------------------------- scene capture
bool g_sceneOn = true;
OwnImage g_scene, g_low;          // pre-UI image at window size; X-Plane's smaller 3D image while it upscales
uint64_t g_sceneFrame = ~0ull, g_sceneCount = 0, g_lowFrame = ~0ull;
std::atomic<uint32_t> g_renderW{0}, g_renderH{0};
uint32_t g_bbW = 0, g_bbH = 0;  // swapchain size (set at present)
// FSR-dispatch diagnostics (capstatus) and the `fsrlog N` per-dispatch log
struct FsrStats {
    uint64_t seen = 0, noStorage = 0, sizeRej = 0, captured = 0, multi = 0, pickedLater = 0, cbMissing = 0, hashless = 0;
    uint32_t lastW = 0, lastH = 0;
};
FsrStats g_fsr;
uint64_t g_fsrLogUntil = 0;
// Dynamic resolution: X-Plane's output with its corner stretched to the full image (what the UI is
// drawn over), for the UI mask. Valid when g_sceneUiFrame == g_sceneFrame.
OwnImage g_sceneUi;
uint64_t g_sceneUiFrame = ~0ull, g_sceneUiCount = 0;
bool g_uiStretchOn = true;  // remote `uistretch 0|1`
void stretchUnderUi(DevTable* t, VkCommandBuffer cb, VkImage img, VkImageLayout layout, const ImgInfo& info);  // below

// called twice per FSR dispatch: before it is recorded (before = true; returns true to skip it,
// VR only) and after it
bool sceneAfterDispatch(DevTable* t, VkCommandBuffer cb, uint64_t hash, const CbState& st, uint32_t gx, uint32_t gy, uint32_t gz,
                        VkPipelineLayout pipeLayout, bool before) {
    using B = BoundImg;
    std::vector<B> imgs;
    uint32_t setCount = 0;
    {
        std::lock_guard<std::mutex> lk(g_rmx);
        // only the sets the FSR pipeline's layout has; higher indices are left-overs of other passes
        auto li = g_layoutSets.find(pipeLayout);
        setCount = li != g_layoutSets.end() ? li->second : (uint32_t)st.sets.size();
        for (uint32_t si_ = 0; si_ < st.sets.size() && si_ < setCount; ++si_) {
            auto it = g_setImgs.find(st.sets[si_]);
            if (it == g_setImgs.end()) continue;
            for (const SetImg& si : it->second) {
                auto vi = g_views.find(si.view);
                if (vi == g_views.end()) continue;  // destroyed (stale descriptor) or unknown
                auto ii = g_images.find(vi->second.img);
                if (ii == g_images.end()) continue;
                bool dup = false;
                for (auto& b : imgs) if (b.img == vi->second.img && b.storage == si.storage) dup = true;
                if (!dup) imgs.push_back({vi->second.img, ii->second, si.layout, si.storage, vi->second.baseLayer, vi->second.layerCount, vi->second.type});
            }
        }
    }
    // VR: both eyes in one 2-layer image (X-Plane's "REN_context 2200x2216x2")
    bool vr = false;
    for (auto& b : imgs) if (b.storage && b.info.layers >= 2) vr = true;
    vr = vr && vrSignal();
    if (before && !vr) return false;
    ++g_fsr.seen;
    const bool logIt = g_frame.load() < g_fsrLogUntil;
    std::string desc;
    if (logIt) {
        desc = " [" + std::string(hash == kFsrUpscale ? "upscale" : "native") + " groups " + std::to_string(gx) + "x" + std::to_string(gy) + "x" +
               std::to_string(gz) + ", sets " + std::to_string(setCount) + "/" + std::to_string(st.sets.size()) + "]";
        for (auto& b : imgs)
            desc += std::string(b.storage ? " S" : " r") + std::to_string(b.info.ext.width) + "x" + std::to_string(b.info.ext.height) + "/" +
                    std::to_string((int)b.info.fmt) + (b.info.layers > 1 ? "x" + std::to_string(b.info.layers) + "L(view " + std::to_string(b.baseLayer) + "+" +
                                                                                std::to_string(b.layerCount) + " t" + std::to_string((int)b.viewType) + ")"
                                                                          : std::string()) +
                    "@" + std::to_string((int)b.layout);
    }
    if (vr) {
        if (logIt) rlog(std::string("vr: FSR dispatch (") + (before ? "before" : "after") + ")" + desc);
        return vrOnDispatch(t, cb, hash, st, imgs, before);
    }
    // The bound sets are tracked by index and stay bound across pipeline changes, so a dispatch can
    // see several storage images. The scene is the window-sized one; take the first only as a fallback.
    const B* first = nullptr;
    const B* out = nullptr;
    int nStorage = 0;
    for (auto& b : imgs) {
        if (!b.storage) continue;
        ++nStorage;
        if (!first) first = &b;
        if (!out && g_bbW && b.info.ext.width == g_bbW && b.info.ext.height == g_bbH) out = &b;
    }
    if (nStorage > 1) ++g_fsr.multi;
    if (out && out != first) ++g_fsr.pickedLater;
    if (!out) out = first;
    if (!out || out->info.samples != VK_SAMPLE_COUNT_1_BIT || out->info.layers > 1) {
        ++g_fsr.noStorage;
        static int warned = 0;
        if (warned++ < 3 || logIt) rlog("scene: FSR dispatch without a usable storage image (" + std::to_string(imgs.size()) + " images bound)" + desc);
        return false;
    }
    // X-Plane also runs the same FSR shader on side images (seen: 430x240 RGBA8 every 8 frames,
    // 1x32, 1024x1024). Only the pass that writes a window-sized image is the scene.
    if (!g_bbW || out->info.ext.width != g_bbW || out->info.ext.height != g_bbH) {
        ++g_fsr.sizeRej;
        g_fsr.lastW = out->info.ext.width;
        g_fsr.lastH = out->info.ext.height;
        static int skipped = 0;
        if (skipped++ < 3 || logIt)
            rlog("scene: FSR dispatch on a " + std::to_string(out->info.ext.width) + "x" + std::to_string(out->info.ext.height) + " image ignored (window " +
                 std::to_string(g_bbW) + "x" + std::to_string(g_bbH) + ")" + desc);
        return false;
    }
    if (logIt) rlog("scene: FSR dispatch captured (" + std::to_string(nStorage) + " storage images bound)" + desc);    // Low-res input: stale sets from other passes can still be bound (e.g. a 1024x1024 side image),
    // so take the largest sampled image of the output's format and aspect ratio, not the first.
    const B* in = nullptr;
    if (hash == kFsrUpscale) {
        const double outAsp = (double)out->info.ext.width / out->info.ext.height;
        for (auto& b : imgs) {
            if (b.storage || b.info.fmt != out->info.fmt || b.info.samples != VK_SAMPLE_COUNT_1_BIT || b.info.ext.width >= out->info.ext.width ||
                b.info.ext.height >= out->info.ext.height || b.info.ext.width < 64 || b.info.ext.height < 64)
                continue;
            const double asp = (double)b.info.ext.width / b.info.ext.height;
            if (std::fabs(asp / outAsp - 1.0) > 0.02) continue;
            if (!in || (uint64_t)b.info.ext.width * b.info.ext.height > (uint64_t)in->info.ext.width * in->info.ext.height) in = &b;
        }
        if (logIt) rlog(in ? "scene: upscale input " + std::to_string(in->info.ext.width) + "x" + std::to_string(in->info.ext.height)
                           : std::string("scene: upscale input not found"));
    }
    const VkAccessFlags rw = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_MEMORY_READ_BIT;
    const VkImageUsageFlags use = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    if (in && ensureOwn(t, g_low, in->info.fmt, in->info.ext.width, in->info.ext.height, use, "low-res scene")) {
        // X-Plane's input was written before this dispatch and is still being read: plain read/read sync
        copyInto(t, cb, in->img, in->layout, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, rw,
                 VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, g_low);
        g_lowFrame = g_frame.load();
        g_renderW = in->info.ext.width;
        g_renderH = in->info.ext.height;
    }
    if (!ensureOwn(t, g_scene, out->info.fmt, out->info.ext.width, out->info.ext.height, use, "scene")) return false;
    copyInto(t, cb, out->img, out->layout, VK_ACCESS_SHADER_WRITE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, rw, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, g_scene);
    g_sceneFrame = g_frame.load();
    stretchUnderUi(t, cb, out->img, out->layout, out->info);
    ++g_fsr.captured;
    if (g_sceneCount++ == 0)
        rlog("scene: first pre-UI image copied after X-Plane's FSR pass (" + std::string(hash == kFsrUpscale ? "upscale" : "native") + ", layout " +
             std::to_string((int)out->layout) + ")");
    return false;
}

// ---------------------------------------------------------------- depth capture
struct PassInfo { uint64_t draws = 0; bool stored = true; };
struct VpCount { uint32_t w, h; uint64_t draws; };
struct DepthStats { std::vector<PassInfo> passes; uint64_t draws = 0; ImgInfo info{}; std::vector<VpCount> vps; };
// Dynamic resolution: X-Plane's 3D viewport inside its (larger) render buffers, measured from the
// viewport most draws into the captured depth buffer used during the last recorded frame.
std::atomic<uint32_t> g_vpW{0}, g_vpH{0};
std::atomic<uint64_t> g_vpFrame{~0ull};
std::atomic<uint32_t> g_bufW{0}, g_bufH{0};  // size of that depth buffer (= X-Plane's render buffers)
// The 3D viewport is smaller than the render buffers (dynamic resolution), measured recently.
bool dynamicSize(uint32_t* w, uint32_t* h, uint64_t f) {
    const uint64_t vf = g_vpFrame.load();
    if (vf == ~0ull || f > vf + 3) return false;
    const uint32_t vw = g_vpW, vh = g_vpH, bw = g_bufW, bh = g_bufH;
    if (!vw || !vh || (vw >= bw && vh >= bh)) return false;
    if (w) *w = vw;
    if (h) *h = vh;
    return true;
}
std::map<VkImage, DepthStats> g_dstats;  // this frame (g_rmx)
VkImage g_capImg = VK_NULL_HANDLE;       // chosen for this frame
bool g_capDone = false, g_depthOn = true;
OwnImage g_depth;
uint64_t g_depthFrame = ~0ull, g_depthCount = 0;

// The 3D viewport of the frame being recorded (its 3D draws come before X-Plane's FSR pass):
// true when it is smaller than the render buffers.
bool liveCorner(uint32_t* w, uint32_t* h) {
    std::lock_guard<std::mutex> lk(g_rmx);
    if (!g_capImg) return false;
    auto cs = g_dstats.find(g_capImg);
    if (cs == g_dstats.end() || cs->second.vps.empty()) return false;
    const VpCount* best = &cs->second.vps[0];
    for (const VpCount& v : cs->second.vps) if (v.draws > best->draws) best = &v;
    const uint32_t bw = cs->second.info.ext.width, bh = cs->second.info.ext.height;
    const uint32_t vw = std::min(best->w, bw), vh = std::min(best->h, bh);
    if (!vw || !vh || (vw >= bw && vh >= bh)) return false;
    *w = vw;
    *h = vh;
    return true;
}

// Dynamic resolution: X-Plane draws its 3D image into the top-left corner and leaves magenta
// around it. Its UI (window shadows, frames, translucent panels) is drawn over this FSR output, so
// that corner image and the magenta showed through wherever the UI is not opaque. Stretch the
// corner over X-Plane's own output, so the UI sits on a full-size picture. g_scene keeps the raw
// corner (DLSS / TAA input); g_sceneUi gets the stretched image for the UI mask.
void stretchUnderUi(DevTable* t, VkCommandBuffer cb, VkImage img, VkImageLayout layout, const ImgInfo& info) {
    if (!g_uiStretchOn || !g_scene.img) return;
    uint32_t vw = 0, vh = 0;
    if (!liveCorner(&vw, &vh) || vw < 64 || vh < 64 || vw > info.ext.width || vh > info.ext.height) return;
    if (!(info.usage & VK_IMAGE_USAGE_TRANSFER_DST_BIT)) {
        static int warned = 0;
        if (warned++ < 3) rlog("ui stretch: X-Plane's output image does not allow transfers - skipped");
        return;
    }
    const VkImageUsageFlags use = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    if (!ensureOwn(t, g_sceneUi, info.fmt, info.ext.width, info.ext.height, use, "scene under UI")) return;
    const VkAccessFlags rw = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT;
    const VkImageLayout dstLayout = layout == VK_IMAGE_LAYOUT_GENERAL ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    const VkImageAspectFlags col = VK_IMAGE_ASPECT_COLOR_BIT;
    barrier(t, cb, g_scene.img, col, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    barrier(t, cb, img, col, layout, dstLayout, rw, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    // keep 2 texels off the corner's right / bottom edge: X-Plane's filters blend in the magenta there
    VkImageBlit b{};
    b.srcSubresource = {col, 0, 0, 1};
    b.srcOffsets[1] = {(int32_t)vw - 2, (int32_t)vh - 2, 1};
    b.dstSubresource = {col, 0, 0, 1};
    b.dstOffsets[1] = {(int32_t)info.ext.width, (int32_t)info.ext.height, 1};
    t->vkCmdBlitImage(cb, g_scene.img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, img, dstLayout, 1, &b, VK_FILTER_LINEAR);
    barrier(t, cb, img, col, dstLayout, layout, VK_ACCESS_TRANSFER_WRITE_BIT, rw, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
    barrier(t, cb, g_scene.img, col, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_TRANSFER_READ_BIT,
            VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
    copyInto(t, cb, img, layout, rw, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, rw, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, g_sceneUi);
    g_sceneUiFrame = g_frame.load();
    static uint32_t lastW = 0, lastH = 0;
    if (g_sceneUiCount++ == 0 || vw != lastW || vh != lastH)
        rlog("ui stretch: corner " + std::to_string(vw) + "x" + std::to_string(vh) + " stretched under the UI to " + std::to_string(info.ext.width) + "x" +
             std::to_string(info.ext.height));
    lastW = vw;
    lastH = vh;
}

// ---------------------------------------------------------------- VR depth (per eye)
// X-Plane keeps both eyes in 2-layer images. Per eye layer we count draws into each layered depth
// buffer of the eye render size and copy the busiest one right before the first pass that
// discards it, like the desktop capture. Chosen at present from the previous frame's counts.
struct VrDepthStat { uint64_t draws = 0; uint32_t passes = 0; ImgInfo info{}; };
std::map<std::pair<VkImage, uint32_t>, VrDepthStat> g_vrDstats;  // (image, layer) this frame (g_rmx)
VkImage g_vrCapImg[2] = {VK_NULL_HANDLE, VK_NULL_HANDLE};
bool g_vrCapDone[2] = {false, false};
OwnImage g_vrDepth[2];
uint64_t g_vrDepthFrame[2] = {~0ull, ~0ull};
uint32_t g_vrRenderW = 0, g_vrRenderH = 0;  // eye render size (EASU input), set by EngineVr.inl
VkCommandBuffer g_vrDepthCb = VK_NULL_HANDLE;  // command buffer of the current depth pass (for the copy)
DevTable* g_vrDepthDev = nullptr;
// eye layers [first, first+n) a pass on this depth view covers (multiview: the view mask)
uint32_t vrLayerMask(const ImgInfo& info, uint32_t base, uint32_t count, uint32_t viewMask) {
    if (viewMask) return viewMask & 3u;
    const uint32_t n = count == VK_REMAINING_ARRAY_LAYERS ? info.layers - base : count;
    uint32_t m = 0;
    for (uint32_t l = base; l < base + n && l < 2; ++l) m |= 1u << l;
    return m;
}
// Called with g_rmx held, before the pass begins: counts the pass; returns the eye layers whose
// chosen depth buffer must be copied now (this pass discards it).
uint32_t vrDepthPass(VkImage img, const ImgInfo& info, uint32_t base, uint32_t count, const VkRenderingInfo* ri, const VkRenderingAttachmentInfo* da) {
    if (info.layers < 2 || !g_vrRenderW || info.ext.width != g_vrRenderW || info.ext.height != g_vrRenderH || info.samples != VK_SAMPLE_COUNT_1_BIT) return 0;
    const uint32_t m = vrLayerMask(info, base, count, ri->viewMask);
    uint32_t copy = 0;
    for (uint32_t l = 0; l < 2; ++l) {
        if (!(m & (1u << l))) continue;
        VrDepthStat& s = g_vrDstats[{img, l}];
        s.info = info;
        if (g_vrCapImg[l] == img && !g_vrCapDone[l] && s.passes > 0 && da->storeOp != VK_ATTACHMENT_STORE_OP_STORE) copy |= 1u << l;
        ++s.passes;
    }
    return copy;
}
void vrDepthCopy(DevTable* t, VkCommandBuffer cb, VkImage img, const ImgInfo& info, VkImageLayout layout, uint32_t layer) {
    if (!ensureOwn(t, g_vrDepth[layer], info.fmt, info.ext.width, info.ext.height,
                   VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, layer ? "VR depth (right eye)" : "VR depth (left eye)"))
        return;
    copyLayerInto(t, cb, img, layout, layer, g_vrDepth[layer]);
    g_vrCapDone[layer] = true;
    g_vrDepthFrame[layer] = g_frame.load();
}

void depthBeforePass(DevTable* t, VkCommandBuffer cb, const VkRenderingInfo* ri, CbState& st) {
    st.depth = VK_NULL_HANDLE;
    const VkRenderingAttachmentInfo* da = ri->pDepthAttachment;
    if (!da || !da->imageView) return;
    VkImage img = VK_NULL_HANDLE;
    ImgInfo info{};
    bool copyNow = false;
    uint32_t vrCopy = 0;
    st.depthLayers = 0;
    {
        std::lock_guard<std::mutex> lk(g_rmx);
        auto vi = g_views.find(da->imageView);
        if (vi == g_views.end()) return;
        auto ii = g_images.find(vi->second.img);
        if (ii == g_images.end()) return;
        img = vi->second.img;
        info = ii->second;
        // probe (fsrlog): passes on layered depth buffers or with multiview (VR eyes)
        if (g_frame.load() < g_fsrLogUntil && (info.layers > 1 || ri->viewMask || ri->layerCount > 1)) {
            static uint64_t logged = 0, window = 0;
            if (window != g_fsrLogUntil) { window = g_fsrLogUntil; logged = 0; }
            if (logged++ < 80)
                rlog("pass: depth " + std::to_string(info.ext.width) + "x" + std::to_string(info.ext.height) + "x" + std::to_string(info.layers) + "L fmt " +
                     std::to_string((int)info.fmt) + " view " + std::to_string(vi->second.baseLayer) + "+" + std::to_string(vi->second.layerCount) + " t" +
                     std::to_string((int)vi->second.type) + ", viewMask " + std::to_string(ri->viewMask) + ", layerCount " + std::to_string(ri->layerCount) +
                     ", area " + std::to_string(ri->renderArea.extent.width) + "x" + std::to_string(ri->renderArea.extent.height) + ", load " +
                     std::to_string((int)da->loadOp) + " store " + std::to_string((int)da->storeOp) + ", colour attachments " +
                     std::to_string(ri->colorAttachmentCount) + ", draws on this image so far " + std::to_string(g_dstats[img].draws));
        }
        vrCopy = vrDepthPass(img, info, vi->second.baseLayer, vi->second.layerCount, ri, da);
        st.depthLayers = info.layers >= 2 ? vrLayerMask(info, vi->second.baseLayer, vi->second.layerCount, ri->viewMask) : 0;
        DepthStats& s = g_dstats[img];
        s.info = info;
        const bool stores = da->storeOp == VK_ATTACHMENT_STORE_OP_STORE;
        copyNow = g_depthOn && img == g_capImg && !g_capDone && !s.passes.empty() && !stores;
        s.passes.push_back({0, stores});
    }
    st.depth = img;
    for (uint32_t l = 0; l < 2; ++l)
        if (vrCopy & (1u << l)) vrDepthCopy(t, cb, img, info, da->imageLayout, l);
    if (!copyNow || info.samples != VK_SAMPLE_COUNT_1_BIT || info.layers > 1) return;
    if (!ensureOwn(t, g_depth, info.fmt, info.ext.width, info.ext.height,
                   VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, "depth"))
        return;
    const VkAccessFlags ds = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
    const VkPipelineStageFlags dsStages = VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
    copyInto(t, cb, img, da->imageLayout, ds, dsStages, ds, dsStages, g_depth);
    g_capDone = true;
    g_depthFrame = g_frame.load();
    if (g_depthCount++ == 0) rlog("depth: first copy (layout " + std::to_string((int)da->imageLayout) + ", format " + std::to_string((int)info.fmt) + ")");
}

void countDraw(VkCommandBuffer c) {
    std::lock_guard<std::mutex> lk(g_rmx);
    auto it = g_cbs.find(c);
    if (it == g_cbs.end() || !it->second.depth) return;
    DepthStats& s = g_dstats[it->second.depth];
    ++s.draws;
    if (const uint32_t m = it->second.depthLayers)
        for (uint32_t l = 0; l < 2; ++l)
            if (m & (1u << l)) {
                auto vs = g_vrDstats.find({it->second.depth, l});
                if (vs != g_vrDstats.end()) ++vs->second.draws;
            }
    if (!s.passes.empty()) ++s.passes.back().draws;
    const uint32_t w = it->second.vpW, h = it->second.vpH;
    if (w && h) {
        bool found = false;
        for (VpCount& v : s.vps) if (v.w == w && v.h == h) { ++v.draws; found = true; break; }
        if (!found && s.vps.size() < 16) s.vps.push_back({w, h, 1});
    }
}

// once per frame at present: pick the depth buffer for the next frame
void endFrameCapture(DevTable* t, uint32_t bbW, uint32_t bbH) {
    reapRetired(t);
    std::lock_guard<std::mutex> lk(g_rmx);
    g_bbW = bbW; g_bbH = bbH;
    // viewport of the frame just recorded (its captures are used by this present)
    if (g_capImg) {
        auto cs = g_dstats.find(g_capImg);
        if (cs != g_dstats.end() && !cs->second.vps.empty()) {
            const VpCount* best = &cs->second.vps[0];
            for (const VpCount& v : cs->second.vps) if (v.draws > best->draws) best = &v;
            const uint32_t bw = cs->second.info.ext.width, bh = cs->second.info.ext.height;
            const uint32_t vw = std::min(best->w, bw), vh = std::min(best->h, bh);
            if (vw != g_vpW.load() || vh != g_vpH.load() || bw != g_bufW.load() || bh != g_bufH.load())
                rlog("viewport: 3D " + std::to_string(vw) + "x" + std::to_string(vh) + " in buffers " + std::to_string(bw) + "x" + std::to_string(bh) +
                     " (" + std::to_string(cs->second.vps.size()) + " viewport sizes)");
            g_vpW = vw; g_vpH = vh; g_bufW = bw; g_bufH = bh;
            g_vpFrame = g_frame.load();
        }
    }
    uint32_t wantW = bbW, wantH = bbH;
    if (g_lowFrame != ~0ull && g_frame.load() <= g_lowFrame + 2 && g_renderW && g_renderH) { wantW = g_renderW; wantH = g_renderH; }
    VkImage pick = VK_NULL_HANDLE;
    uint64_t best = 0;
    for (auto& kv : g_dstats)
        if (kv.second.info.ext.width == wantW && kv.second.info.ext.height == wantH && kv.second.info.samples == VK_SAMPLE_COUNT_1_BIT &&
            kv.second.draws > best) { best = kv.second.draws; pick = kv.first; }
    if (pick != g_capImg) {
        std::ostringstream o;
        o << "depth: source -> " << pick << " (" << best << " draws, " << (pick ? g_dstats[pick].passes.size() : 0) << " passes)";
        rlog(o.str());
    }
    g_capImg = pick;
    g_capDone = false;
    g_dstats.clear();
    // VR: per eye layer, the busiest layered depth buffer of the eye render size
    for (uint32_t l = 0; l < 2; ++l) {
        VkImage vp = VK_NULL_HANDLE;
        uint64_t vb = 0;
        for (auto& kv : g_vrDstats)
            if (kv.first.second == l && kv.second.draws > vb) { vb = kv.second.draws; vp = kv.first.first; }
        if (vp != g_vrCapImg[l] && g_frame.load() < g_fsrLogUntil + 100) {
            std::ostringstream o;
            o << "vr depth: eye " << l << " source -> " << vp << " (" << vb << " draws)";
            rlog(o.str());
        }
        g_vrCapImg[l] = vp;
        g_vrCapDone[l] = false;
    }
    g_vrDstats.clear();
}
}  // namespace

// ---------------------------------------------------------------- hooks
static VKAPI_ATTR VkResult VKAPI_CALL H_vkCreateImage(VkDevice d, const VkImageCreateInfo* ci, const VkAllocationCallbacks* a, VkImage* img) {
    // X-Plane's storage images (among them the FSR output the UI is drawn over) may be copied
    // from and written by us (scene capture, stretchUnderUi): make sure they allow transfers.
    VkImageCreateInfo mod;
    if (ci->imageType == VK_IMAGE_TYPE_2D && (ci->usage & VK_IMAGE_USAGE_STORAGE_BIT) && !isDepth(ci->format) &&
        (ci->usage & (VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT)) != (VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT)) {
        mod = *ci;
        mod.usage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        ci = &mod;
    }
    VkResult r = tbl(d)->vkCreateImage(d, ci, a, img);
    if (r == VK_SUCCESS && ci->imageType == VK_IMAGE_TYPE_2D) {
        std::lock_guard<std::mutex> lk(g_rmx);
        g_images[*img] = {ci->format, ci->extent, ci->arrayLayers, ci->mipLevels, ci->samples, ci->usage};
    }
    return r;
}
static VKAPI_ATTR void VKAPI_CALL H_vkDestroyImage(VkDevice d, VkImage img, const VkAllocationCallbacks* a) {
    {
        std::lock_guard<std::mutex> lk(g_rmx);
        g_images.erase(img);
        g_dstats.erase(img);
        if (g_capImg == img) g_capImg = VK_NULL_HANDLE;  // never copy from it again
    }
    tbl(d)->vkDestroyImage(d, img, a);
}
static VKAPI_ATTR VkResult VKAPI_CALL H_vkCreateImageView(VkDevice d, const VkImageViewCreateInfo* ci, const VkAllocationCallbacks* a, VkImageView* v) {
    VkResult r = tbl(d)->vkCreateImageView(d, ci, a, v);
    if (r == VK_SUCCESS) {
        std::lock_guard<std::mutex> lk(g_rmx);
        g_views[*v] = {ci->image, ci->viewType, ci->subresourceRange.baseArrayLayer, ci->subresourceRange.layerCount};
    }
    return r;
}
static VKAPI_ATTR void VKAPI_CALL H_vkDestroyImageView(VkDevice d, VkImageView v, const VkAllocationCallbacks* a) {
    { std::lock_guard<std::mutex> lk(g_rmx); g_views.erase(v); }
    tbl(d)->vkDestroyImageView(d, v, a);
}

static void recordTemplate(const VkDescriptorUpdateTemplateCreateInfo* ci, VkDescriptorUpdateTemplate t) {
    if (ci->templateType != VK_DESCRIPTOR_UPDATE_TEMPLATE_TYPE_DESCRIPTOR_SET) return;
    std::vector<TplEntry> e;
    for (uint32_t i = 0; i < ci->descriptorUpdateEntryCount; ++i) {
        const VkDescriptorUpdateTemplateEntry& x = ci->pDescriptorUpdateEntries[i];
        if (isImageType(x.descriptorType)) e.push_back({x.dstBinding, x.dstArrayElement, x.descriptorCount, x.descriptorType, x.offset, x.stride});
    }
    std::lock_guard<std::mutex> lk(g_rmx);
    g_templates[t] = std::move(e);
}
static VKAPI_ATTR VkResult VKAPI_CALL H_vkCreateDescriptorUpdateTemplate(VkDevice d, const VkDescriptorUpdateTemplateCreateInfo* ci, const VkAllocationCallbacks* a,
                                                                         VkDescriptorUpdateTemplate* t) {
    VkResult r = tbl(d)->vkCreateDescriptorUpdateTemplate(d, ci, a, t);
    if (r == VK_SUCCESS) recordTemplate(ci, *t);
    return r;
}
static VKAPI_ATTR VkResult VKAPI_CALL H_vkCreateDescriptorUpdateTemplateKHR(VkDevice d, const VkDescriptorUpdateTemplateCreateInfo* ci,
                                                                            const VkAllocationCallbacks* a, VkDescriptorUpdateTemplate* t) {
    VkResult r = tbl(d)->vkCreateDescriptorUpdateTemplateKHR(d, ci, a, t);
    if (r == VK_SUCCESS) recordTemplate(ci, *t);
    return r;
}
static VKAPI_ATTR void VKAPI_CALL H_vkUpdateDescriptorSetWithTemplate(VkDevice d, VkDescriptorSet s, VkDescriptorUpdateTemplate tp, const void* p) {
    g_calls[H_ID_vkUpdateDescriptorSetWithTemplate].fetch_add(1, std::memory_order_relaxed);
    if (p) {
        std::lock_guard<std::mutex> lk(g_rmx);
        auto it = g_templates.find(tp);
        if (it != g_templates.end() && !it->second.empty()) {
            std::vector<SetImg>& v = g_setImgs[s];
            for (const TplEntry& e : it->second)
                for (uint32_t k = 0; k < e.count; ++k) {
                    const auto* ii = (const VkDescriptorImageInfo*)((const uint8_t*)p + e.offset + k * e.stride);
                    setImage(v, e.binding * 4096 + e.element + k, ii->imageView, ii->imageLayout, e.type == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE);
                }
        }
    }
    tbl(d)->vkUpdateDescriptorSetWithTemplate(d, s, tp, p);
}
static VKAPI_ATTR void VKAPI_CALL H_vkUpdateDescriptorSets(VkDevice d, uint32_t n, const VkWriteDescriptorSet* w, uint32_t m, const VkCopyDescriptorSet* cp) {
    g_calls[H_ID_vkUpdateDescriptorSets].fetch_add(1, std::memory_order_relaxed);
    {
        std::lock_guard<std::mutex> lk(g_rmx);
        for (uint32_t i = 0; i < n; ++i) {
            if (!isImageType(w[i].descriptorType) || !w[i].pImageInfo) continue;
            std::vector<SetImg>& v = g_setImgs[w[i].dstSet];
            for (uint32_t k = 0; k < w[i].descriptorCount; ++k)
                setImage(v, w[i].dstBinding * 4096 + w[i].dstArrayElement + k, w[i].pImageInfo[k].imageView, w[i].pImageInfo[k].imageLayout,
                         w[i].descriptorType == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE);
        }
    }
    tbl(d)->vkUpdateDescriptorSets(d, n, w, m, cp);
}

static VKAPI_ATTR void VKAPI_CALL H_vkCmdBindPipeline(VkCommandBuffer c, VkPipelineBindPoint bp, VkPipeline p) {
    g_calls[H_ID_vkCmdBindPipeline].fetch_add(1, std::memory_order_relaxed);
    if (bp == VK_PIPELINE_BIND_POINT_COMPUTE) { std::lock_guard<std::mutex> lk(g_rmx); g_cbs[c].compute = p; }
    tbl(c)->vkCmdBindPipeline(c, bp, p);
}
static VKAPI_ATTR void VKAPI_CALL H_vkCmdBindDescriptorSets(VkCommandBuffer c, VkPipelineBindPoint bp, VkPipelineLayout l, uint32_t f, uint32_t n,
                                                            const VkDescriptorSet* s, uint32_t dn, const uint32_t* dyn) {
    g_calls[H_ID_vkCmdBindDescriptorSets].fetch_add(1, std::memory_order_relaxed);
    if (bp == VK_PIPELINE_BIND_POINT_COMPUTE) {
        std::lock_guard<std::mutex> lk(g_rmx);
        CbState& cs = g_cbs[c];
        auto& v = cs.sets;
        if (v.size() < f + n) v.resize(f + n, VK_NULL_HANDLE);
        for (uint32_t i = 0; i < n; ++i) v[f + i] = s[i];
        // keep the calls still in effect, for replaying them after our own compute work
        for (size_t k = 0; k < cs.binds.size();) {
            const BindRec& b = cs.binds[k];
            if (b.first >= f && b.first + b.sets.size() <= f + n) cs.binds.erase(cs.binds.begin() + k);
            else ++k;
        }
        if (cs.binds.size() < 64) cs.binds.push_back({l, f, std::vector<VkDescriptorSet>(s, s + n), std::vector<uint32_t>(dyn, dyn + dn)});
    }
    tbl(c)->vkCmdBindDescriptorSets(c, bp, l, f, n, s, dn, dyn);
}
static VKAPI_ATTR VkResult VKAPI_CALL H_vkCreatePipelineLayout(VkDevice d, const VkPipelineLayoutCreateInfo* ci, const VkAllocationCallbacks* a,
                                                                VkPipelineLayout* l) {
    g_calls[H_ID_vkCreatePipelineLayout].fetch_add(1, std::memory_order_relaxed);
    VkResult r = tbl(d)->vkCreatePipelineLayout(d, ci, a, l);
    if (r == VK_SUCCESS) { std::lock_guard<std::mutex> lk(g_rmx); g_layoutSets[*l] = ci->setLayoutCount; }
    return r;
}
static VKAPI_ATTR void VKAPI_CALL H_vkCmdPushConstants(VkCommandBuffer c, VkPipelineLayout l, VkShaderStageFlags st, uint32_t o, uint32_t n, const void* v) {
    g_calls[H_ID_vkCmdPushConstants].fetch_add(1, std::memory_order_relaxed);
    if ((st & VK_SHADER_STAGE_COMPUTE_BIT) && v && n <= 256) {
        std::lock_guard<std::mutex> lk(g_rmx);
        CbState& cs = g_cbs[c];
        for (size_t k = 0; k < cs.pushes.size();) {
            const PushRec& p = cs.pushes[k];
            if (p.offset >= o && p.offset + p.data.size() <= o + n) cs.pushes.erase(cs.pushes.begin() + k);
            else ++k;
        }
        if (cs.pushes.size() < 16) cs.pushes.push_back({l, st, o, std::vector<uint8_t>((const uint8_t*)v, (const uint8_t*)v + n)});
    }
    tbl(c)->vkCmdPushConstants(c, l, st, o, n, v);
}
static VKAPI_ATTR VkResult VKAPI_CALL H_vkBeginCommandBuffer(VkCommandBuffer c, const VkCommandBufferBeginInfo* bi) {
    g_calls[H_ID_vkBeginCommandBuffer].fetch_add(1, std::memory_order_relaxed);
    {
        // a new recording starts with nothing bound
        std::lock_guard<std::mutex> lk(g_rmx);
        auto it = g_cbs.find(c);
        if (it != g_cbs.end()) {
            CbState& cs = it->second;
            cs.compute = VK_NULL_HANDLE;
            cs.sets.clear();
            cs.binds.clear();
            cs.pushes.clear();
            cs.fsrDispatches = 0;
            cs.depth = VK_NULL_HANDLE;
            cs.depthLayers = 0;
        }
    }
    return tbl(c)->vkBeginCommandBuffer(c, bi);
}
static VKAPI_ATTR VkResult VKAPI_CALL H_vkQueueSubmit(VkQueue q, uint32_t n, const VkSubmitInfo* s, VkFence f) {
    g_calls[H_ID_vkQueueSubmit].fetch_add(1, std::memory_order_relaxed);
    if (g_frame.load() < g_fsrLogUntil) {
        uint32_t cbs = 0, fsr = 0;
        {
            std::lock_guard<std::mutex> lk(g_rmx);
            for (uint32_t i = 0; i < n; ++i)
                for (uint32_t k = 0; k < s[i].commandBufferCount; ++k) {
                    ++cbs;
                    auto it = g_cbs.find(s[i].pCommandBuffers[k]);
                    if (it != g_cbs.end()) fsr += it->second.fsrDispatches;
                }
        }
        evlog("vkQueueSubmit " + std::to_string(n) + " batch(es), " + std::to_string(cbs) + " command buffer(s), FSR dispatches in them " + std::to_string(fsr));
    }
    return tbl(q)->vkQueueSubmit(q, n, s, f);
}
static VKAPI_ATTR void VKAPI_CALL H_vkCmdDispatch(VkCommandBuffer c, uint32_t x, uint32_t y, uint32_t z) {
    g_calls[H_ID_vkCmdDispatch].fetch_add(1, std::memory_order_relaxed);
    DevTable* t = tbl(c);
    if (!g_sceneOn) { t->vkCmdDispatch(c, x, y, z); return; }
    VkPipeline p;
    CbState st;
    {
        std::lock_guard<std::mutex> lk(g_rmx);
        auto it = g_cbs.find(c);
        if (it == g_cbs.end()) { ++g_fsr.cbMissing; p = VK_NULL_HANDLE; }
        else p = it->second.compute;
    }
    if (!p) { t->vkCmdDispatch(c, x, y, z); return; }
    uint64_t hash = 0;
    {
        std::lock_guard<std::mutex> lk(g_cmx);
        auto it = g_computePipes.find(p);
        if (it != g_computePipes.end()) hash = it->second.hash;
        else ++g_fsr.hashless;
    }
    if (hash != kFsrNative && hash != kFsrUpscale) { t->vkCmdDispatch(c, x, y, z); return; }
    VkPipelineLayout pl = VK_NULL_HANDLE;
    {
        std::lock_guard<std::mutex> lk(g_cmx);
        auto it = g_computePipes.find(p);
        if (it != g_computePipes.end()) pl = it->second.layout;
    }
    { std::lock_guard<std::mutex> lk(g_rmx); CbState& cs = g_cbs[c]; ++cs.fsrDispatches; st = cs; }
    if (g_frame.load() < g_fsrLogUntil) evlog(std::string("FSR dispatch recorded (") + (hash == kFsrUpscale ? "upscale" : "native") + ")");
    // VR: our DLSS may replace X-Plane's EASU dispatch (it wrote its output)
    if (sceneAfterDispatch(t, c, hash, st, x, y, z, pl, true)) return;
    t->vkCmdDispatch(c, x, y, z);
    sceneAfterDispatch(t, c, hash, st, x, y, z, pl, false);
}
static VKAPI_ATTR void VKAPI_CALL H_vkCmdBeginRendering(VkCommandBuffer c, const VkRenderingInfo* ri) {
    g_calls[H_ID_vkCmdBeginRendering].fetch_add(1, std::memory_order_relaxed);
    DevTable* t = tbl(c);
    CbState* st;
    { std::lock_guard<std::mutex> lk(g_rmx); st = &g_cbs[c]; }  // map nodes are stable
    depthBeforePass(t, c, ri, *st);
    t->vkCmdBeginRendering(c, ri);
}
static VKAPI_ATTR void VKAPI_CALL H_vkCmdSetViewport(VkCommandBuffer c, uint32_t first, uint32_t n, const VkViewport* v) {
    g_calls[H_ID_vkCmdSetViewport].fetch_add(1, std::memory_order_relaxed);
    if (first == 0 && n > 0 && v) {
        // a negative height (flipped Y) covers [y + height, y]
        const float bottom = std::max(v->y, v->y + v->height);
        std::lock_guard<std::mutex> lk(g_rmx);
        CbState& st = g_cbs[c];
        st.vpW = (uint32_t)std::lround(v->x + v->width);
        st.vpH = (uint32_t)std::lround(bottom);
    }
    tbl(c)->vkCmdSetViewport(c, first, n, v);
}
static VKAPI_ATTR void VKAPI_CALL H_vkCmdEndRendering(VkCommandBuffer c) {
    g_calls[H_ID_vkCmdEndRendering].fetch_add(1, std::memory_order_relaxed);
    { std::lock_guard<std::mutex> lk(g_rmx); auto it = g_cbs.find(c); if (it != g_cbs.end()) it->second.depth = VK_NULL_HANDLE; }
    tbl(c)->vkCmdEndRendering(c);
}
static VKAPI_ATTR void VKAPI_CALL H_vkCmdDraw(VkCommandBuffer c, uint32_t a, uint32_t b, uint32_t d, uint32_t e) {
    g_calls[H_ID_vkCmdDraw].fetch_add(1, std::memory_order_relaxed);
    countDraw(c);
    tbl(c)->vkCmdDraw(c, a, b, d, e);
}
static VKAPI_ATTR void VKAPI_CALL H_vkCmdDrawIndexed(VkCommandBuffer c, uint32_t a, uint32_t b, uint32_t d, int32_t e, uint32_t f) {
    g_calls[H_ID_vkCmdDrawIndexed].fetch_add(1, std::memory_order_relaxed);
    countDraw(c);
    tbl(c)->vkCmdDrawIndexed(c, a, b, d, e, f);
}
static VKAPI_ATTR void VKAPI_CALL H_vkCmdDrawIndirect(VkCommandBuffer c, VkBuffer b, VkDeviceSize o, uint32_t n, uint32_t s) {
    g_calls[H_ID_vkCmdDrawIndirect].fetch_add(1, std::memory_order_relaxed);
    countDraw(c);
    tbl(c)->vkCmdDrawIndirect(c, b, o, n, s);
}
static VKAPI_ATTR void VKAPI_CALL H_vkCmdDrawIndexedIndirect(VkCommandBuffer c, VkBuffer b, VkDeviceSize o, uint32_t n, uint32_t s) {
    g_calls[H_ID_vkCmdDrawIndexedIndirect].fetch_add(1, std::memory_order_relaxed);
    countDraw(c);
    tbl(c)->vkCmdDrawIndexedIndirect(c, b, o, n, s);
}
