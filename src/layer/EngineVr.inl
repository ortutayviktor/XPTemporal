// Included by EnginePresent.inl (namespace eng), after EngineDlaa.inl. VR: XPTemporal's DLSS per
// eye, recorded into X-Plane's own command buffer in place of its FSR upscale (EASU) dispatch.
//
// X-Plane 12.4 VR (OpenXR, here SteamVR) keeps both eyes in 2-layer images ("REN_context
// 2200x2216x2"). Per frame it runs EASU (6e0ed528: eye render size -> OpenXR recommended size),
// then its 1:1 sharpen pass (f897657f), then hands the image to the compositor. Per eye we copy
// EASU's input layer + the eye's depth (EngineCapture.inl) + motion vectors (head rotation from
// the OpenXR poses) -> DLSS (one NGX feature per eye, each with its own history) -> EASU's output
// layer, and X-Plane's EASU dispatch is skipped (vreasu 1 lets it run first instead).
// X-Plane's sharpen pass and everything after it see our image. Afterwards X-Plane's compute
// state (pipeline, descriptor sets, push constants) is restored, since NGX binds its own.
// Jitter and the eye poses come from our OpenXR layer (XrLayer.cpp, XrShared.h).
//
// Remote commands: vrdlss -1|0|1, vrjitter 0|1, vrjsign sx sy, vrpreset N, vrreset, vrstatus,
// vrmv 0|1, vrmvsign sx sy, vreasu 0|1, eyeshot NAME in|out|vel|depth|final [LAYER].

namespace {
struct VrEye {
    OwnImage in, mv, mvGrid, zeroDepth, out;
    NVSDK_NGX_Handle* dlss = nullptr;
    bool reset = true;
    bool mvZero = true;  // mv holds zeros
    uint32_t inW = 0, inH = 0, outW = 0, outH = 0;
    int preset = -1;
};
VrEye g_vrEye[2];
int g_vrForce = -1;             // -1 follow the in-sim setting (DLSS method; default since 2026-12-05), 0 off, 1 on
int g_vrJitter = 1;             // jitter through the OpenXR layer (only while our VR DLSS runs)
float g_vrJs[2] = {-1.0f, -1.0f}; // jitter sign for DLSS (user A/B in the headset 2026-12-05: -1,-1 calm, +1,+1 trembles; same as desktop)
int g_vrPreset = NVSDK_NGX_DLSS_Hint_Render_Preset_E;  // CNN: 3.3 ms both eyes on an RTX 3060 (K: 7.2 ms), 2026-12-05
int g_vrMv = 1;                   // motion vectors: 0 zero, 1 head rotation (OpenXR eye poses)
float g_vrMvS[2] = {1.0f, 1.0f};  // motion-vector sign (A/B: vrmvsign)
int g_vrSkipEasu = 1;             // 1: our DLSS replaces X-Plane's EASU dispatch (saves its GPU time), 0: runs after it
uint64_t g_vrFrame = ~0ull, g_vrDispatches = 0, g_vrEvals = 0, g_vrPrevEval = ~0ull, g_vrZeroDepthEvals = 0;
int g_vrStateV = 0;  // 0 no VR seen, 1 VR (our DLSS off), 2 our DLSS runs in the headset, -1 failed
uint32_t g_vrOutW = 0, g_vrOutH = 0;
double g_vrLastT = 0;
std::vector<std::pair<uint64_t, NVSDK_NGX_Handle*>> g_vrRetired;  // released a few frames later (GPU may still use them)
struct EyeReq { bool pending = false; std::string name; int what = 0; uint32_t layer = 0; };  // what: 0 in 1 out 2 vel 3 depth 4 final
EyeReq g_eyeReq;
OwnImage g_eyeShot;
// GPU time of our block (timestamps)
VkQueryPool g_vrQp = VK_NULL_HANDLE;
bool g_vrQpUsed[8] = {};
uint32_t g_vrQpNext = 0;
double g_vrGpuSum = 0, g_vrGpuMax = 0;
uint64_t g_vrGpuN = 0;

std::vector<uint8_t> toBgra8(const void* src, uint32_t w, uint32_t h, int kind);  // EnginePresent.inl
void vrMvShutdown(DevTable* t);  // below

bool vrSignal() {
    std::lock_guard<std::mutex> lk(g_pmx);
    const std::vector<float>& pay = g_payload;
    if (pay.size() <= 205 || std::fabs(pay[196] - 12345.0f) > 0.5f) return true;  // no (current) plugin data: trust the 2-layer images
    return pay[205] > 0.5f;
}

bool vrRecently() { const uint64_t f = g_vrFrame; return f != ~0ull && g_frame.load() <= f + 30; }

uint32_t fmtBytes(VkFormat f) {
    switch (f) {
        case VK_FORMAT_R16G16B16A16_SFLOAT: case VK_FORMAT_R32G32_SFLOAT: return 8;
        case VK_FORMAT_R32G32B32A32_SFLOAT: return 16;
        case VK_FORMAT_R16G16_SFLOAT: default: return 4;
    }
}

// eyeshot readback (present hook): colour as sRGB BMP; other formats as raw floats + statistics
bool writeEyeShot(const std::string& name, const void* data, uint32_t w, uint32_t h, VkFormat fmt) {
    if (fmt == VK_FORMAT_R16G16B16A16_SFLOAT) return writeBmpBGRA(remoteDir() + name + ".bmp", toBgra8(data, w, h, 1).data(), w, h, true);
    const bool depth = isDepth(fmt);
    const int ch = fmt == VK_FORMAT_R32G32_SFLOAT ? 2 : 1;
    const float* p = (const float*)data;
    double mn[2] = {1e30, 1e30}, mx[2] = {-1e30, -1e30}, sum[2] = {0, 0}, sabs[2] = {0, 0};
    uint64_t nz[2] = {0, 0};
    const size_t n = (size_t)w * h;
    for (size_t i = 0; i < n; ++i)
        for (int c = 0; c < ch; ++c) {
            const double v = p[i * ch + c];
            mn[c] = std::min(mn[c], v); mx[c] = std::max(mx[c], v); sum[c] += v; sabs[c] += std::fabs(v);
            if (v != 0.0) ++nz[c];
        }
    std::ostringstream o;
    o << "eyeshot " << name << " format " << (int)fmt << ":";
    for (int c = 0; c < ch; ++c)
        o << " ch" << c << " min " << mn[c] << " max " << mx[c] << " mean " << sum[c] / n << " mean|.| " << sabs[c] / n << " nonzero " << (100.0 * nz[c] / n) << "%";
    rlog(o.str());
    if (FILE* f = fopen((remoteDir() + name + ".raw").c_str(), "wb")) {
        const uint32_t hdr[4] = {w, h, (uint32_t)ch, (uint32_t)fmt};
        fwrite(hdr, 4, 4, f);
        fwrite(data, 4, n * ch, f);
        fclose(f);
    }
    if (depth) return writeBmpBGRA(remoteDir() + name + ".bmp", toBgra8(data, w, h, 2).data(), w, h, true);
    return true;
}

void vrReleaseOld(bool all) {
    for (size_t i = 0; i < g_vrRetired.size();) {
        if (all || g_frame.load() >= g_vrRetired[i].first + 8) {
            NVSDK_NGX_VULKAN_ReleaseFeature(g_vrRetired[i].second);
            g_vrRetired[i] = g_vrRetired.back();
            g_vrRetired.pop_back();
        } else ++i;
    }
}
void vrRetireFeatures() {
    for (VrEye& e : g_vrEye)
        if (e.dlss) { g_vrRetired.push_back({g_frame.load(), e.dlss}); e.dlss = nullptr; }
}
void vrShutdown(DevTable* t) {
    vrRetireFeatures();
    if (g_ngxInit) vrReleaseOld(true);
    for (VrEye& e : g_vrEye) { destroyOwn(t, e.in); destroyOwn(t, e.mv); destroyOwn(t, e.mvGrid); destroyOwn(t, e.zeroDepth); destroyOwn(t, e.out); }
    vrMvShutdown(t);
}

// once per present
void vrEndFrame(DevTable*) {
    if (g_ngxInit) vrReleaseOld(false);
    if (!vrRecently() && g_vrStateV != 0) g_vrStateV = 0;
    // jitter only while our DLSS ran recently (else X-Plane's own image would shake)
    const bool dlssRecent = g_vrPrevEval != ~0ull && g_frame.load() <= g_vrPrevEval + 2;
    const double ratio = g_vrRenderW ? (double)g_vrOutW / g_vrRenderW : 1.0;
    xrs::setJitter(g_vrJitter && dlssRecent, g_vrRenderW, g_vrRenderH, std::min(64, std::max(8, (int)std::ceil(8.0 * ratio * ratio))));
}

// X-Plane's compute state as it was before our work in its command buffer
void restoreCompute(DevTable* t, VkCommandBuffer cb, const CbState& st) {
    if (st.compute) t->vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, st.compute);
    for (const BindRec& b : st.binds)
        t->vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, b.layout, b.first, (uint32_t)b.sets.size(), b.sets.data(), (uint32_t)b.dyn.size(),
                                   b.dyn.empty() ? nullptr : b.dyn.data());
    for (const PushRec& p : st.pushes) t->vkCmdPushConstants(cb, p.layout, p.stages, p.offset, (uint32_t)p.data.size(), p.data.data());
}

// a new own image -> GENERAL (DLSS output) or SHADER_READ_ONLY (constant inputs), cleared
void vrInitImage(DevTable* t, VkCommandBuffer cb, OwnImage& o, VkImageLayout finalLayout) {
    if (o.layout != VK_IMAGE_LAYOUT_UNDEFINED) return;
    barrier(t, cb, o.img, o.fullAspect, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT,
            VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    if (isDepth(o.fmt)) {
        const VkClearDepthStencilValue z{0.0f, 0};  // reversed Z: 0 = far
        const VkImageSubresourceRange r{o.fullAspect, 0, 1, 0, 1};
        t->vkCmdClearDepthStencilImage(cb, o.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &z, 1, &r);
    } else {
        const VkClearColorValue zero{};
        const VkImageSubresourceRange r{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        t->vkCmdClearColorImage(cb, o.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &zero, 1, &r);
    }
    barrier(t, cb, o.img, o.fullAspect, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, finalLayout, VK_ACCESS_TRANSFER_WRITE_BIT, kAnyAccess,
            VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
    o.layout = finalLayout;
}

// The in-sim setting from XPTemporal.ini, for when the plugin's payload is missing (re-read every 2 s).
bool vrIniWanted() {
    static double last = -1e9;
    static bool want = true;
    const double now = GetTickCount64() / 1000.0;
    if (now - last > 2.0) {
        last = now;
        const std::string ini = xpRootDir() + "Resources\\plugins\\XPTemporal\\XPTemporal.ini";
        want = GetPrivateProfileIntA("settings", "taa", 1, ini.c_str()) != 0 && GetPrivateProfileIntA("settings", "method", 1, ini.c_str()) == 1;
    }
    return want;
}

bool vrWanted() {
    if (g_vrForce >= 0) return g_vrForce > 0;
    // following the setting: only with our OpenXR layer (jitter + eye poses). Without it DLSS has no
    // jitter and no motion vectors and looks worse than X-Plane's own image (headset test 2026-12-05).
    if (!xrs::active()) {
        static bool told = false;
        if (!told) { told = true; rlog("VR DLSS: OpenXR layer not loaded in X-Plane (registered in HKLM?) - headset keeps X-Plane's own image"); }
        return false;
    }
    {
        std::lock_guard<std::mutex> lk(g_pmx);
        const std::vector<float>& pay = g_payload;
        if (pay.size() > 203 && std::fabs(pay[196] - 12345.0f) < 0.5f) return pay[197] > 0.5f && pay[203] > 0.5f;
    }
    return vrIniWanted();
}

bool vrCreateFeature(DevTable* t, VkCommandBuffer cb, VrEye& e, int eye, uint32_t iw, uint32_t ih, uint32_t ow, uint32_t oh) {
    if (e.dlss && e.inW == iw && e.inH == ih && e.outW == ow && e.outH == oh && e.preset == g_vrPreset) return true;
    if (e.dlss) { g_vrRetired.push_back({g_frame.load(), e.dlss}); e.dlss = nullptr; }
    const double ratio = (double)ow / iw;
    NVSDK_NGX_PerfQuality_Value pq = NVSDK_NGX_PerfQuality_Value_DLAA;
    if (ratio > 2.5) pq = NVSDK_NGX_PerfQuality_Value_UltraPerformance;
    else if (ratio > 1.85) pq = NVSDK_NGX_PerfQuality_Value_MaxPerf;
    else if (ratio > 1.6) pq = NVSDK_NGX_PerfQuality_Value_Balanced;
    else if (ratio > 1.4) pq = NVSDK_NGX_PerfQuality_Value_MaxQuality;
    else if (ratio > 1.01) pq = NVSDK_NGX_PerfQuality_Value_UltraQuality;
    NVSDK_NGX_DLSS_Create_Params cp{};
    cp.Feature.InWidth = iw; cp.Feature.InHeight = ih;
    cp.Feature.InTargetWidth = ow; cp.Feature.InTargetHeight = oh;
    cp.Feature.InPerfQualityValue = pq;
    cp.InFeatureCreateFlags = NVSDK_NGX_DLSS_Feature_Flags_DepthInverted | NVSDK_NGX_DLSS_Feature_Flags_MVLowRes | NVSDK_NGX_DLSS_Feature_Flags_IsHDR |
                              NVSDK_NGX_DLSS_Feature_Flags_AutoExposure;
    const char* hints[] = {NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_DLAA, NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Quality,
                           NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Balanced, NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Performance,
                           NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_UltraPerformance, NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_UltraQuality};
    for (const char* k : hints) NVSDK_NGX_Parameter_SetUI(g_ngxParams, k, (unsigned)g_vrPreset);
    const NVSDK_NGX_Result r = NGX_VULKAN_CREATE_DLSS_EXT1(t->dev, cb, 1, 1, &e.dlss, g_ngxParams, &cp);
    rlog("VR DLSS: eye " + std::to_string(eye) + " feature " + std::to_string(iw) + "x" + std::to_string(ih) + " -> " + std::to_string(ow) + "x" +
         std::to_string(oh) + " preset " + std::to_string(g_vrPreset) + " -> " + hex32(r));
    memBarrier(t, cb);
    if (NVSDK_NGX_FAILED(r)) { e.dlss = nullptr; return false; }
    e.inW = iw; e.inH = ih; e.outW = ow; e.outH = oh; e.preset = g_vrPreset;
    e.reset = true;
    return true;
}

void vrTimestampsRead(DevTable* t, uint32_t k) {
    if (!g_vrQp || !g_vrQpUsed[k]) return;
    uint64_t r[4] = {};
    if (t->vkGetQueryPoolResults(t->dev, g_vrQp, k * 2, 2, sizeof r, r, 2 * sizeof(uint64_t),
                                 VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT) == VK_SUCCESS && r[1] && r[3] && r[2] >= r[0]) {
        const double ms = (double)(r[2] - r[0]) * t->tsPeriod * 1e-6;
        g_vrGpuSum += ms; ++g_vrGpuN; g_vrGpuMax = std::max(g_vrGpuMax, ms);
    }
    g_vrQpUsed[k] = false;
}

void vrEyeShotCapture(DevTable* t, VkCommandBuffer cb, VkImage img, const ImgInfo& info, VkImageLayout layout, uint32_t layer) {
    const VkImageUsageFlags use = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    if (!ensureOwn(t, g_eyeShot, info.fmt, info.ext.width, info.ext.height, use, "eye shot")) { rlog("eyeshot: no image"); g_eyeReq.pending = false; return; }
    if (layer >= info.layers) layer = 0;
    copyLayerInto(t, cb, img, layout, layer, g_eyeShot);
    g_jobs.push_back({g_eyeReq.name, 3});
    g_eyeReq.pending = false;
}

// ---------------------------------------------------------------- motion vectors from the head rotation
// DLSS needs, per render pixel, where that pixel was in the previous frame. For the head rotation
// this does not depend on depth: the pixel's view direction, rotated from this frame's eye
// orientation into the previous one, projected with the previous (unjittered) field of view.
// The field is smooth, so we compute it on the CPU on a kMvGrid x kMvGrid grid per eye, upload it
// and stretch it to render size with a linear blit (grid cell centres land on the matching pixel
// positions). Head translation (parallax, needs depth) and the aircraft's own motion are not in
// it yet. MVs in render pixels / render size (InMVScale = render size): previous = current + MV.
const uint32_t kMvGrid = 96;
const uint32_t kMvSlots = 8;
VkBuffer g_vrMvBuf = VK_NULL_HANDLE;
VkDeviceMemory g_vrMvMem = VK_NULL_HANDLE;
void* g_vrMvMap = nullptr;
xrs::EyeFrame g_vrPrevXf;
bool g_vrPrevXfOk = false;
uint64_t g_vrMvEvals = 0, g_vrSkipped = 0;
double g_vrMvMaxPx = 0, g_vrMvSumPx = 0;
uint64_t g_vrMvN = 0;

uint16_t halfOf(float f) {
    uint32_t x;
    memcpy(&x, &f, 4);
    const uint32_t sign = (x >> 16) & 0x8000u;
    const int e = (int)((x >> 23) & 0xff) - 127 + 15;
    const uint32_t m = x & 0x7fffffu;
    if (e <= 0) return (uint16_t)sign;
    if (e >= 31) return (uint16_t)(sign | 0x7c00u);
    return (uint16_t)(sign + ((uint32_t)e << 10) + ((m + 0x1000u) >> 13));
}
// rotate v by the unit quaternion q (x y z w); inverse = conjugate
void qrot(const float* q, bool inverse, const double* v, double* o) {
    const double qx = inverse ? -q[0] : q[0], qy = inverse ? -q[1] : q[1], qz = inverse ? -q[2] : q[2], qw = q[3];
    const double tx = 2 * (qy * v[2] - qz * v[1]), ty = 2 * (qz * v[0] - qx * v[2]), tz = 2 * (qx * v[1] - qy * v[0]);
    o[0] = v[0] + qw * tx + (qy * tz - qz * ty);
    o[1] = v[1] + qw * ty + (qz * tx - qx * tz);
    o[2] = v[2] + qw * tz + (qx * ty - qy * tx);
}
bool vrMvBuffer(DevTable* t) {
    if (g_vrMvBuf) return g_vrMvMap != nullptr;
    VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bci.size = (VkDeviceSize)kMvSlots * 2 * kMvGrid * kMvGrid * 4;
    bci.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    if (t->vkCreateBuffer(t->dev, &bci, nullptr, &g_vrMvBuf) != VK_SUCCESS) { g_vrMvBuf = VK_NULL_HANDLE; return false; }
    VkMemoryRequirements mr;
    t->vkGetBufferMemoryRequirements(t->dev, g_vrMvBuf, &mr);
    const int type = findMemType(t, mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    mai.allocationSize = mr.size;
    mai.memoryTypeIndex = (uint32_t)type;
    if (type < 0 || t->vkAllocateMemory(t->dev, &mai, nullptr, &g_vrMvMem) != VK_SUCCESS) { g_vrMvMem = VK_NULL_HANDLE; return false; }
    t->vkBindBufferMemory(t->dev, g_vrMvBuf, g_vrMvMem, 0);
    if (t->vkMapMemory(t->dev, g_vrMvMem, 0, VK_WHOLE_SIZE, 0, &g_vrMvMap) != VK_SUCCESS) g_vrMvMap = nullptr;
    rlog(std::string("VR motion-vector upload buffer ") + (g_vrMvMap ? "ready" : "NOT mapped"));
    return g_vrMvMap != nullptr;
}
void vrMvShutdown(DevTable* t) {
    if (g_vrMvMem && g_vrMvMap) t->vkUnmapMemory(t->dev, g_vrMvMem);
    if (g_vrMvBuf) t->vkDestroyBuffer(t->dev, g_vrMvBuf, nullptr);
    if (g_vrMvMem) t->vkFreeMemory(t->dev, g_vrMvMem, nullptr);
    g_vrMvBuf = VK_NULL_HANDLE; g_vrMvMem = VK_NULL_HANDLE; g_vrMvMap = nullptr;
}
// one eye's grid (RG16F, normalised by render size); returns the largest |MV| in render pixels
double vrComputeMv(const xrs::EyeFrame& cur, const xrs::EyeFrame& prev, int e, uint32_t iw, uint32_t ih, uint16_t* dst) {
    const double tl = std::tan(cur.fov[e][0]), tr = std::tan(cur.fov[e][1]), tu = std::tan(cur.fov[e][2]), td = std::tan(cur.fov[e][3]);
    const double pl = std::tan(prev.fov[e][0]), pr = std::tan(prev.fov[e][1]), pu = std::tan(prev.fov[e][2]), pd = std::tan(prev.fov[e][3]);
    double mx = 0;
    for (uint32_t j = 0; j < kMvGrid; ++j) {
        const double Y = (j + 0.5) * ih / kMvGrid;  // pixel position (pixel k's centre = k + 0.5)
        const double ty = tu - Y / ih * (tu - td);
        for (uint32_t i = 0; i < kMvGrid; ++i) {
            const double X = (i + 0.5) * iw / kMvGrid;
            const double d[3] = {tl + X / iw * (tr - tl), ty, -1.0};
            double w[3], p[3];
            qrot(cur.pose[e], false, d, w);   // eye -> reference space
            qrot(prev.pose[e], true, w, p);   // reference space -> previous eye
            float mvx = 0, mvy = 0;
            if (p[2] < -1e-4) {
                const double px = (p[0] / -p[2] - pl) / (pr - pl) * iw;
                const double py = (pu - p[1] / -p[2]) / (pu - pd) * ih;
                const double dx = px - X, dy = py - Y;
                mx = std::max(mx, std::sqrt(dx * dx + dy * dy));
                mvx = (float)(g_vrMvS[0] * dx / iw);
                mvy = (float)(g_vrMvS[1] * dy / ih);
            }
            uint16_t* o = dst + 2 * (j * kMvGrid + i);
            o[0] = halfOf(mvx);
            o[1] = halfOf(mvy);
        }
    }
    return mx;
}
// E.mv (SHADER_READ_ONLY before and after) <- the grid for this eye, or zeros
void vrUploadMv(DevTable* t, VkCommandBuffer cb, VrEye& E, uint32_t slotOffset, bool zero) {
    barrier(t, cb, E.mv.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, kAnyAccess,
            VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    if (zero) {
        const VkClearColorValue z{};
        const VkImageSubresourceRange r{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        t->vkCmdClearColorImage(cb, E.mv.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &z, 1, &r);
    } else {
        barrier(t, cb, E.mvGrid.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT,
                VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
        VkBufferImageCopy bc{};
        bc.bufferOffset = slotOffset;
        bc.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        bc.imageExtent = {kMvGrid, kMvGrid, 1};
        t->vkCmdCopyBufferToImage(cb, g_vrMvBuf, E.mvGrid.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bc);
        barrier(t, cb, E.mvGrid.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
        VkImageBlit bl{};
        bl.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        bl.srcOffsets[1] = {(int32_t)kMvGrid, (int32_t)kMvGrid, 1};
        bl.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        bl.dstOffsets[1] = {(int32_t)E.mv.ext.width, (int32_t)E.mv.ext.height, 1};
        t->vkCmdBlitImage(cb, E.mvGrid.img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, E.mv.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bl, VK_FILTER_LINEAR);
        E.mvGrid.layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    }
    barrier(t, cb, E.mv.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
            VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
    E.mvZero = zero;
}

// ---------------------------------------------------------------- the hook (EngineCapture.inl)
void evlog(const std::string& s) { if (g_frame.load() < g_fsrLogUntil) rlog("ev: " + s); }

struct VrBound { const BoundImg* in = nullptr; const BoundImg* out = nullptr; const BoundImg* vel = nullptr; };
VrBound vrFind(const std::vector<BoundImg>& imgs, bool upscale) {
    VrBound r;
    for (auto& b : imgs)
        if (b.storage && b.info.layers >= 2 && b.info.samples == VK_SAMPLE_COUNT_1_BIT &&
            (!r.out || (uint64_t)b.info.ext.width * b.info.ext.height > (uint64_t)r.out->info.ext.width * r.out->info.ext.height))
            r.out = &b;
    if (!r.out || !upscale) return r;
    const double outAsp = (double)r.out->info.ext.width / r.out->info.ext.height;
    for (auto& b : imgs) {
        if (b.storage || b.info.samples != VK_SAMPLE_COUNT_1_BIT || b.info.ext.width >= r.out->info.ext.width || b.info.ext.height >= r.out->info.ext.height ||
            b.info.ext.width < 64 || b.info.ext.height < 64)
            continue;
        const double asp = (double)b.info.ext.width / b.info.ext.height;
        if (std::fabs(asp / outAsp - 1.0) > 0.02) continue;
        if (b.info.fmt == VK_FORMAT_R32G32_SFLOAT) { r.vel = &b; continue; }
        if (b.info.fmt != r.out->info.fmt) continue;
        if (!r.in || (uint64_t)b.info.ext.width * b.info.ext.height > (uint64_t)r.in->info.ext.width * r.in->info.ext.height) r.in = &b;
    }
    return r;
}

// our DLSS for both eyes into EASU's output image; returns the number of eyes done (2 = all)
int vrRunDlss(DevTable* t, VkCommandBuffer cb, const CbState& st, const VrBound& B) {
    const BoundImg* in = B.in;
    const BoundImg* out = B.out;
    if (in->info.layers < 2) {
        static int warned = 0;
        if (warned++ < 3) rlog("VR DLSS: the eye input is not a 2-layer image - not supported yet");
        return 0;
    }
    if (!ngxInit(t)) { g_vrStateV = -1; return 0; }
    const uint32_t iw = in->info.ext.width, ih = in->info.ext.height, ow = out->info.ext.width, oh = out->info.ext.height;
    xrs::EyeFrame xf;
    const bool haveXr = xrs::latest(&xf);
    // timestamps
    if (!g_vrQp && t->tsPeriod > 0) {
        VkQueryPoolCreateInfo qi{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
        qi.queryType = VK_QUERY_TYPE_TIMESTAMP;
        qi.queryCount = 16;
        if (t->vkCreateQueryPool(t->dev, &qi, nullptr, &g_vrQp) != VK_SUCCESS) g_vrQp = VK_NULL_HANDLE;
    }
    const uint32_t qk = g_vrQpNext;
    g_vrQpNext = (g_vrQpNext + 1) % 8;
    if (g_vrQp) {
        vrTimestampsRead(t, qk);
        t->vkCmdResetQueryPool(cb, g_vrQp, qk * 2, 2);
        t->vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, g_vrQp, qk * 2);
    }
    const double tm = nowMs();
    const float dtMs = g_vrLastT > 0 ? (float)std::min(tm - g_vrLastT, 200.0) : 14.0f;
    g_vrLastT = tm;
    const bool gap = g_vrPrevEval == ~0ull || g_frame.load() > g_vrPrevEval + 2;
    // motion vectors: needs this and the previous evaluated frame's poses, consecutive frames
    const bool mvOk = g_vrMv > 0 && haveXr && xf.poseValid && g_vrPrevXfOk && g_vrPrevXf.poseValid && !gap && xf.seq != g_vrPrevXf.seq &&
                      xf.seq <= g_vrPrevXf.seq + 2 && vrMvBuffer(t);
    const uint32_t slot = (uint32_t)(g_frame.load() % kMvSlots);
    const VkImageUsageFlags useIn = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    const VkImageUsageFlags useOut = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    int done = 0;
    for (uint32_t e = 0; e < 2; ++e) {
        VrEye& E = g_vrEye[e];
        if (!ensureOwn(t, E.in, in->info.fmt, iw, ih, useIn, e ? "VR colour in (right)" : "VR colour in (left)") ||
            !ensureOwn(t, E.out, VK_FORMAT_R16G16B16A16_SFLOAT, ow, oh, useOut, e ? "VR DLSS out (right)" : "VR DLSS out (left)") ||
            !ensureOwn(t, E.mv, VK_FORMAT_R16G16_SFLOAT, iw, ih, useIn | VK_IMAGE_USAGE_STORAGE_BIT, e ? "VR motion (right)" : "VR motion (left)") ||
            !ensureOwn(t, E.mvGrid, VK_FORMAT_R16G16_SFLOAT, kMvGrid, kMvGrid, VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                       e ? "VR motion grid (right)" : "VR motion grid (left)") ||
            !ensureOwn(t, E.zeroDepth, VK_FORMAT_D32_SFLOAT, iw, ih, useIn, e ? "VR flat depth (right)" : "VR flat depth (left)"))
            break;
        if (E.mv.layout == VK_IMAGE_LAYOUT_UNDEFINED) E.mvZero = true;
        vrInitImage(t, cb, E.out, VK_IMAGE_LAYOUT_GENERAL);
        vrInitImage(t, cb, E.mv, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        vrInitImage(t, cb, E.zeroDepth, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        if (!vrCreateFeature(t, cb, E, (int)e, iw, ih, ow, oh)) { g_vrForce = 0; g_vrStateV = -1; break; }
        if (mvOk) {
            const uint32_t off = (slot * 2 + e) * kMvGrid * kMvGrid * 4;
            const double mx = vrComputeMv(xf, g_vrPrevXf, (int)e, iw, ih, (uint16_t*)((uint8_t*)g_vrMvMap + off));
            g_vrMvMaxPx = std::max(g_vrMvMaxPx, mx); g_vrMvSumPx += mx; ++g_vrMvN;
            vrUploadMv(t, cb, E, off, false);
        } else if (!E.mvZero) vrUploadMv(t, cb, E, 0, true);
        copyLayerInto(t, cb, in->img, in->layout, e, E.in);
        const bool eyeDepth = g_vrDepthFrame[e] == g_frame.load() && g_vrDepth[e].img && g_vrDepth[e].ext.width == iw && g_vrDepth[e].ext.height == ih &&
                              g_vrDepth[e].layout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        const OwnImage& D = eyeDepth ? g_vrDepth[e] : E.zeroDepth;
        if (!eyeDepth) ++g_vrZeroDepthEvals;
        memBarrier(t, cb);
        const VkImageSubresourceRange color{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        const VkImageSubresourceRange depthR{VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1};
        NVSDK_NGX_Resource_VK rColor = NVSDK_NGX_Create_ImageView_Resource_VK(E.in.view, E.in.img, color, E.in.fmt, iw, ih, false);
        NVSDK_NGX_Resource_VK rDepth = NVSDK_NGX_Create_ImageView_Resource_VK(D.view, D.img, depthR, D.fmt, iw, ih, false);
        NVSDK_NGX_Resource_VK rMv = NVSDK_NGX_Create_ImageView_Resource_VK(E.mv.view, E.mv.img, color, E.mv.fmt, iw, ih, false);
        NVSDK_NGX_Resource_VK rOut = NVSDK_NGX_Create_ImageView_Resource_VK(E.out.view, E.out.img, color, E.out.fmt, ow, oh, true);
        NVSDK_NGX_VK_DLSS_Eval_Params ep{};
        ep.Feature.pInColor = &rColor;
        ep.Feature.pInOutput = &rOut;
        ep.pInDepth = &rDepth;
        ep.pInMotionVectors = &rMv;
        const bool jit = haveXr && xf.jittered;
        ep.InJitterOffsetX = jit ? g_vrJs[0] * xf.jitter[0] : 0.0f;
        ep.InJitterOffsetY = jit ? g_vrJs[1] * xf.jitter[1] : 0.0f;
        ep.InRenderSubrectDimensions.Width = iw;
        ep.InRenderSubrectDimensions.Height = ih;
        ep.InReset = (E.reset || gap) ? 1 : 0;
        ep.InMVScaleX = (float)iw;
        ep.InMVScaleY = (float)ih;
        ep.InFrameTimeDeltaInMsec = dtMs;
        const NVSDK_NGX_Result r = NGX_VULKAN_EVALUATE_DLSS_EXT(cb, E.dlss, g_ngxParams, &ep);
        memBarrier(t, cb);
        if (NVSDK_NGX_FAILED(r)) {
            rlog("VR DLSS: evaluate failed " + hex32(r) + " - VR DLSS off");
            g_vrForce = 0;
            g_vrStateV = -1;
            break;
        }
        E.reset = false;
        copyIntoLayer(t, cb, E.out, out->img, out->layout, e);
        ++done;
    }
    if (g_vrQp) {
        t->vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, g_vrQp, qk * 2 + 1);
        g_vrQpUsed[qk] = true;
    }
    restoreCompute(t, cb, st);
    if (done == 2) {
        if (haveXr && xf.jittered) xrs::markProcessed(xf.seq);
        g_vrPrevEval = g_frame.load();
        g_vrPrevXf = xf;
        g_vrPrevXfOk = haveXr;
        if (mvOk) ++g_vrMvEvals;
        g_vrStateV = 2;
        if (g_vrEvals++ == 0)
            rlog("VR DLSS: first frame evaluated in X-Plane's command buffer (" + std::to_string(iw) + "x" + std::to_string(ih) + " -> " + std::to_string(ow) +
                 "x" + std::to_string(oh) + " per eye, eye depth " + (g_vrDepthFrame[0] == g_frame.load() ? "captured" : "flat") + ", OpenXR " +
                 (haveXr ? "yes" : "no") + ", X-Plane's EASU " + (g_vrSkipEasu ? "skipped" : "runs first") + ")");
        // eye shot of the result (what X-Plane's sharpen pass gets)
        if (g_eyeReq.pending && g_eyeReq.what == 1) vrEyeShotCapture(t, cb, out->img, out->info, out->layout, g_eyeReq.layer);
    } else g_vrPrevXfOk = false;
    return done;
}

// X-Plane's FSR dispatch on the 2-layer eye images. Called before the dispatch is recorded
// (before = true; returning true skips X-Plane's EASU: our DLSS wrote its output) and, unless
// skipped, after it (before = false).
bool vrOnDispatch(DevTable* t, VkCommandBuffer cb, uint64_t hash, const CbState& st, const std::vector<BoundImg>& imgs, bool before) {
    const bool upscale = hash == kFsrUpscale;
    const VrBound B = vrFind(imgs, upscale);
    if (!B.out) return false;
    if (!upscale) {  // X-Plane's sharpen pass: its output is the final eye image
        if (before) return false;
        g_vrFrame = g_frame.load();
        ++g_vrDispatches;
        if (g_eyeReq.pending && g_eyeReq.what == 4) vrEyeShotCapture(t, cb, B.out->img, B.out->info, B.out->layout, g_eyeReq.layer);
        return false;
    }
    if (!before) {  // X-Plane's EASU has run
        if (B.in && !g_vrSkipEasu && vrWanted()) vrRunDlss(t, cb, st, B);
        if (g_eyeReq.pending && g_eyeReq.what == 1) vrEyeShotCapture(t, cb, B.out->img, B.out->info, B.out->layout, g_eyeReq.layer);
        return false;
    }
    g_vrFrame = g_frame.load();
    ++g_vrDispatches;
    if (g_vrStateV == 0) g_vrStateV = 1;
    if (!B.in) {
        static int warned = 0;
        if (warned++ < 3) rlog("VR: EASU dispatch without a recognisable input image");
        return false;
    }
    const BoundImg* in = B.in;
    const BoundImg* out = B.out;
    const uint32_t iw = in->info.ext.width, ih = in->info.ext.height, ow = out->info.ext.width, oh = out->info.ext.height;
    if (iw != g_vrRenderW || ih != g_vrRenderH || ow != g_vrOutW || oh != g_vrOutH)
        rlog("VR: eye images " + std::to_string(iw) + "x" + std::to_string(ih) + "x" + std::to_string(in->info.layers) + " -> " + std::to_string(ow) + "x" +
             std::to_string(oh) + "x" + std::to_string(out->info.layers) + " (input layout " + std::to_string((int)in->layout) + ", output layout " +
             std::to_string((int)out->layout) + (B.vel ? ", RG32F image of render size bound" : "") + ")");
    g_vrRenderW = iw; g_vrRenderH = ih; g_vrOutW = ow; g_vrOutH = oh;
    // eye shots of X-Plane's input images
    if (g_eyeReq.pending) {
        if (g_eyeReq.what == 0) vrEyeShotCapture(t, cb, in->img, in->info, in->layout, g_eyeReq.layer);
        else if (g_eyeReq.what == 2 && B.vel) vrEyeShotCapture(t, cb, B.vel->img, B.vel->info, B.vel->layout, g_eyeReq.layer);
        else if (g_eyeReq.what == 2) { rlog("eyeshot: no RG32F image bound"); g_eyeReq.pending = false; }
        else if (g_eyeReq.what == 3) {
            const uint32_t l = g_eyeReq.layer & 1;
            if (g_vrDepthFrame[l] == g_frame.load() && g_vrDepth[l].img) {
                const VkImageUsageFlags use = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
                if (ensureOwn(t, g_eyeShot, g_vrDepth[l].fmt, g_vrDepth[l].ext.width, g_vrDepth[l].ext.height, use, "eye shot")) {
                    copyInto(t, cb, g_vrDepth[l].img, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                             VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, g_eyeShot);
                    g_jobs.push_back({g_eyeReq.name, 3});
                }
                g_eyeReq.pending = false;
            } else {
                static int told = 0;
                if (told++ < 3) rlog("eyeshot: no eye depth captured this frame yet (waiting)");
            }
        }
    }
    if (!vrWanted()) { if (g_vrStateV == 2) g_vrStateV = 1; g_vrPrevXfOk = false; return false; }
    if (!g_vrSkipEasu) return false;  // DLSS after X-Plane's EASU (before = false)
    const bool ok = vrRunDlss(t, cb, st, B) == 2;
    if (ok) ++g_vrSkipped;
    return ok;
}

bool isVrCommand(const std::string& c) {
    return c == "vrdlss" || c == "vrjitter" || c == "vrjsign" || c == "vrpreset" || c == "vrreset" || c == "vrstatus" || c == "eyeshot" || c == "vrmv" ||
           c == "vrmvsign" || c == "vreasu";
}
void vrCommand(const std::string& cmd, std::istringstream& in) {
    if (cmd == "vrdlss") {
        in >> g_vrForce;
        if (g_vrForce > 0 && !g_ngxInit) g_ngxTried = false;
        rlog("VR DLSS " + std::to_string(g_vrForce) + (g_vrForce < 0 ? " (follow in-sim setting)" : ""));
    } else if (cmd == "vrjitter") { in >> g_vrJitter; rlog("VR jitter " + std::to_string(g_vrJitter)); }
    else if (cmd == "vrjsign") { in >> g_vrJs[0] >> g_vrJs[1]; for (VrEye& e : g_vrEye) e.reset = true; rlog("VR jitter sign " + std::to_string(g_vrJs[0]) + " " + std::to_string(g_vrJs[1])); }
    else if (cmd == "vrpreset") { in >> g_vrPreset; rlog("VR preset " + std::to_string(g_vrPreset)); }
    else if (cmd == "vrmv") { in >> g_vrMv; rlog("VR motion vectors " + std::to_string(g_vrMv) + (g_vrMv ? " (head rotation)" : " (zero)")); }
    else if (cmd == "vrmvsign") { in >> g_vrMvS[0] >> g_vrMvS[1]; for (VrEye& e : g_vrEye) e.reset = true; rlog("VR motion-vector sign " + std::to_string(g_vrMvS[0]) + " " + std::to_string(g_vrMvS[1])); }
    else if (cmd == "vreasu") { int v = 1; in >> v; g_vrSkipEasu = v ? 0 : 1; rlog(std::string("VR: X-Plane's EASU ") + (g_vrSkipEasu ? "skipped while our DLSS runs" : "runs, our DLSS after it")); }
    else if (cmd == "vrreset") { for (VrEye& e : g_vrEye) e.reset = true; rlog("VR DLSS history reset"); }
    else if (cmd == "eyeshot") {
        std::string what = "out";
        g_eyeReq.layer = 0;
        in >> g_eyeReq.name >> what >> g_eyeReq.layer;
        g_eyeReq.what = what == "in" ? 0 : what == "out" ? 1 : what == "vel" ? 2 : what == "depth" ? 3 : 4;
        g_eyeReq.pending = true;
    } else if (cmd == "vrstatus") {
        std::ostringstream o;
        o << "VR: state " << g_vrStateV << " force " << g_vrForce << " jitter " << g_vrJitter << " dispatches " << g_vrDispatches << " evals " << g_vrEvals
          << " (flat depth " << g_vrZeroDepthEvals << ") eye " << g_vrRenderW << "x" << g_vrRenderH << " -> " << g_vrOutW << "x" << g_vrOutH
          << ", depth frames " << (long long)g_vrDepthFrame[0] << "/" << (long long)g_vrDepthFrame[1] << " (now " << g_frame.load() << ")";
        if (g_vrGpuN) o << ", our GPU block avg " << g_vrGpuSum / g_vrGpuN << " ms max " << g_vrGpuMax << " ms over " << g_vrGpuN << " frames";
        o << ", preset " << g_vrPreset << ", jitter sign " << g_vrJs[0] << "," << g_vrJs[1] << ", motion vectors " << g_vrMv << " (sign " << g_vrMvS[0] << ","
          << g_vrMvS[1] << ", frames with MVs " << g_vrMvEvals;
        if (g_vrMvN) o << ", head-rotation MV mean of per-eye max " << g_vrMvSumPx / g_vrMvN << " px, max " << g_vrMvMaxPx << " px";
        o << "), EASU " << (g_vrSkipEasu ? "skipped" : "runs") << " (skipped " << g_vrSkipped << ")";
        g_vrMvSumPx = 0; g_vrMvN = 0; g_vrMvMaxPx = 0;
        o << "; " << xrs::stats();
        rlog(o.str());
        g_vrGpuSum = 0; g_vrGpuN = 0; g_vrGpuMax = 0;
    }
}
}  // namespace

int vrState(int* inW, int* inH, int* outW, int* outH) {
    if (inW) *inW = (int)g_vrRenderW;
    if (inH) *inH = (int)g_vrRenderH;
    if (outW) *outW = (int)g_vrOutW;
    if (outH) *outH = (int)g_vrOutH;
    return vrRecently() ? g_vrStateV : 0;
}
void remoteLog(const std::string& s) { rlog(s); }
void eventLog(const std::string& s) { evlog(s); }
