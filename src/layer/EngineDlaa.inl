// Included by EnginePresent.inl (namespace eng), after EngineEffect.inl. Stage 4: DLAA and DLSS
// upscaling (NVIDIA NGX) without ReShade: the add-on's Dlaa.inl on raw Vulkan.
//
// Per frame, inside the present hook's own command buffer:
//   dlaaPrepare  (before fxUpdate): wanted? inputs of this frame there? init NGX once, create the
//                DLSS feature (recorded into our command buffer); fills FxFrame.dlaa & co, so the
//                effect gets XPTDlaaActive=1 and its Output pass leaves the image alone
//   dlaaEvaluate (fxRecord, after technique XPTemporal, whose Motion pass wrote texXPTMotion):
//                DLSS into our RGBA16F image (XPT_DLSS); then fxRecord runs XPTemporalDLAA, the
//                composite under the UI.
// NGX gets the layer-level handles and the next layer's gipa/gdpa (the loader's top-level
// functions with these handles abort). The layer adds VK_NVX_binary_import and
// VK_NVX_image_view_handle to X-Plane's device (XPTLayer.cpp).
// Remote commands: dlaa -1|0|1, dlaa_jsign sx sy, dlaa_mvscale sx sy, dlaa_hdr 0|1, dlaa_preset N, dlaastatus.

namespace {
int g_dlaaForce = -1;  // -1 = follow the in-sim setting (payload [203]), 0/1 = forced by remote command
int g_dlaaStateV = 0;  // for the plugin's status line: -1 unavailable, 0 off, 1 running
bool g_ngxInit = false, g_ngxTried = false;
NVSDK_NGX_Parameter* g_ngxParams = nullptr;
NVSDK_NGX_Handle* g_dlssHandle = nullptr;
VkDevice g_ngxDev = VK_NULL_HANDLE;
uint32_t g_dlssW = 0, g_dlssH = 0;      // output (window) size of the feature
uint32_t g_dlssInW = 0, g_dlssInH = 0;  // input (render) size of the feature
float g_jsx = -1.0f, g_jsy = -1.0f, g_mvsx = 1.0f, g_mvsy = 1.0f;  // signs, verified on the ReShade path
int g_dlssHdr = 1, g_dlssPreset = NVSDK_NGX_DLSS_Hint_Render_Preset_K, g_createdHdr = -1, g_createdPreset = -1;
OwnImage g_dlssOut;
bool g_dlssReset = true;
uint64_t g_dlssEvals = 0, g_dlssUpEvals = 0, g_dlaaPrevFrame = ~0ull;
double g_dlaaLastT = 0;

void NVSDK_CONV ngxLog(const char* msg, NVSDK_NGX_Logging_Level, NVSDK_NGX_Feature) {
    if (FILE* f = fopen((remoteDir() + "ngx_log.txt").c_str(), "a")) { fputs(msg, f); fclose(f); }
}
std::wstring widen(const std::string& s) { return std::wstring(s.begin(), s.end()); }
std::string hex32(unsigned v) { char b[16]; snprintf(b, sizeof b, "0x%08x", v); return b; }
double nowMs() {
    LARGE_INTEGER c, f;
    QueryPerformanceCounter(&c);
    QueryPerformanceFrequency(&f);
    return (double)c.QuadPart * 1000.0 / (double)f.QuadPart;
}

void dlaaShutdown(DevTable* t) {
    if (g_dlssHandle) { NVSDK_NGX_VULKAN_ReleaseFeature(g_dlssHandle); g_dlssHandle = nullptr; }
    if (g_ngxParams) { NVSDK_NGX_VULKAN_DestroyParameters(g_ngxParams); g_ngxParams = nullptr; }
    if (g_ngxInit) { NVSDK_NGX_VULKAN_Shutdown1(g_ngxDev); g_ngxInit = false; }
    if (t) destroyOwn(t, g_dlssOut);
}

bool ngxInit(DevTable* t) {
    if (g_ngxInit) return true;
    if (g_ngxTried) return false;
    g_ngxTried = true;
    if (!t->ngxExts) { rlog("DLAA: X-Plane's device has no VK_NVX_binary_import / VK_NVX_image_view_handle - DLAA unavailable"); return false; }
    if (!t->gipa || !t->inst || !t->pd) { rlog("DLAA: instance handles unknown - DLAA unavailable"); return false; }
    const std::wstring dllDir = widen(xpRootDir() + "Resources\\plugins\\XPTemporal\\dlss");
    const std::string rd = remoteDir();
    const std::wstring dataDir = widen(rd.substr(0, rd.size() - 1));
    const wchar_t* paths[] = {dllDir.c_str()};
    NVSDK_NGX_FeatureCommonInfo info{};
    info.PathListInfo.Path = paths;
    info.PathListInfo.Length = 1;
    info.LoggingInfo.LoggingCallback = ngxLog;
    info.LoggingInfo.MinimumLoggingLevel = NVSDK_NGX_LOGGING_LEVEL_ON;
    info.LoggingInfo.DisableOtherLoggingSinks = true;
    NVSDK_NGX_Result r = NVSDK_NGX_VULKAN_Init_with_ProjectID("6f0a1d2e-7b4c-4e1a-9a55-3c2d8e7f0b11", NVSDK_NGX_ENGINE_TYPE_CUSTOM, "1.0", dataDir.c_str(),
                                                              t->inst, t->pd, t->dev, t->gipa, t->gdpa, &info);
    if (NVSDK_NGX_FAILED(r)) { rlog("DLAA: NGX init failed " + hex32(r) + " (see remote\\ngx_log.txt)"); return false; }
    g_ngxDev = t->dev;
    g_ngxInit = true;
    r = NVSDK_NGX_VULKAN_GetCapabilityParameters(&g_ngxParams);
    int avail = 0, needDrv = 0;
    unsigned drvMaj = 0, drvMin = 0;
    if (!NVSDK_NGX_FAILED(r)) {
        NVSDK_NGX_Parameter_GetI(g_ngxParams, NVSDK_NGX_Parameter_SuperSampling_Available, &avail);
        NVSDK_NGX_Parameter_GetI(g_ngxParams, NVSDK_NGX_Parameter_SuperSampling_NeedsUpdatedDriver, &needDrv);
        NVSDK_NGX_Parameter_GetUI(g_ngxParams, NVSDK_NGX_Parameter_SuperSampling_MinDriverVersionMajor, &drvMaj);
        NVSDK_NGX_Parameter_GetUI(g_ngxParams, NVSDK_NGX_Parameter_SuperSampling_MinDriverVersionMinor, &drvMin);
    }
    rlog("DLAA: NGX initialised; DLSS available " + std::to_string(avail) + ", needs newer driver " + std::to_string(needDrv) + " (min " +
         std::to_string(drvMaj) + "." + std::to_string(drvMin) + ")");
    if (!avail) { dlaaShutdown(nullptr); return false; }
    return true;
}

// Before fxUpdate, with our command buffer begun: decide whether DLSS runs this frame.
// f = this present's frame number (captures made while X-Plane recorded it carry f - 1).
void dlaaPrepare(DevTable* t, VkCommandBuffer cb, FxFrame& in, uint64_t f) {
    in.dlaa = false;
    const std::vector<float>& pay = *in.payload;
    bool want = false;
    if (pay.size() > 203 && std::fabs(pay[196] - 12345.0f) < 0.5f) want = pay[197] > 0.5f && pay[203] > 0.5f;
    if (g_dlaaForce >= 0) want = g_dlaaForce != 0;
    const bool payOk = pay.size() > 8 && std::fabs(pay[0] - 3.0f) < 1e-3f;
    const bool sceneOk = in.scene && in.sceneValid && in.scene->layout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    const bool depthOk = in.depth && g_depthFrame + 1 == f && in.depth->layout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    // upscaling: X-Plane renders below native and we have its low-res image of this frame
    const bool lowOk = g_low.img && g_lowFrame + 1 == f && g_low.layout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    const OwnImage* src = lowOk ? &g_low : in.scene;
    uint32_t inW = src ? src->ext.width : 0, inH = src ? src->ext.height : 0;
    bool sizesOk = in.depth && in.depth->ext.width == inW && in.depth->ext.height == inH;  // depth from the same (render-size) passes
    // Dynamic resolution: X-Plane's buffers are full size but it draws the 3D image into a smaller
    // top-left viewport (Rendering Resolution changed live by the plugin). DLSS reads that corner.
    uint32_t dynW = 0, dynH = 0;
    const bool dyn = !lowOk && sizesOk && dynamicSize(&dynW, &dynH, f) && dynW <= inW && dynH <= inH;
    if (dyn) { inW = dynW; inH = dynH; }
    bool active = false;
    if (want && sceneOk && depthOk && payOk && sizesOk && ngxInit(t)) {
        const uint32_t w = in.scene->ext.width, h = in.scene->ext.height;
        const VkImageUsageFlags use = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        if (ensureOwn(t, g_dlssOut, VK_FORMAT_R16G16B16A16_SFLOAT, w, h, use, "DLSS output")) {
            if (g_dlssOut.layout == VK_IMAGE_LAYOUT_UNDEFINED) {  // new: GENERAL for good, cleared
                barrier(t, cb, g_dlssOut.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT,
                        VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
                const VkClearColorValue zero{};
                const VkImageSubresourceRange r{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
                t->vkCmdClearColorImage(cb, g_dlssOut.img, VK_IMAGE_LAYOUT_GENERAL, &zero, 1, &r);
                memBarrier(t, cb);
                g_dlssOut.layout = VK_IMAGE_LAYOUT_GENERAL;
            }
            if (g_dlssHandle && (g_createdHdr != g_dlssHdr || g_createdPreset != g_dlssPreset || g_dlssW != w || g_dlssH != h || g_dlssInW != inW ||
                                 g_dlssInH != inH)) {
                // the other frame slots may still use the old feature on the GPU (this slot's fence was waited for)
                for (int i = 0; i < 3; ++i)
                    if (i != in.slot && g_pc.slots[i].fence) t->vkWaitForFences(t->dev, 1, &g_pc.slots[i].fence, VK_TRUE, UINT64_MAX);
                NVSDK_NGX_VULKAN_ReleaseFeature(g_dlssHandle);
                g_dlssHandle = nullptr;
            }
            if (!g_dlssHandle) {
                // the quality mode only picks DLSS's tuning; the real sizes are the ones we pass
                const double ratio = (double)w / (double)inW;
                NVSDK_NGX_PerfQuality_Value pq = NVSDK_NGX_PerfQuality_Value_DLAA;
                const char* pqName = "DLAA";
                if (ratio > 2.5) { pq = NVSDK_NGX_PerfQuality_Value_UltraPerformance; pqName = "Ultra Performance"; }
                else if (ratio > 1.85) { pq = NVSDK_NGX_PerfQuality_Value_MaxPerf; pqName = "Performance"; }
                else if (ratio > 1.6) { pq = NVSDK_NGX_PerfQuality_Value_Balanced; pqName = "Balanced"; }
                else if (ratio > 1.4) { pq = NVSDK_NGX_PerfQuality_Value_MaxQuality; pqName = "Quality"; }
                else if (ratio > 1.01) { pq = NVSDK_NGX_PerfQuality_Value_UltraQuality; pqName = "Ultra Quality"; }
                NVSDK_NGX_DLSS_Create_Params cp{};
                cp.Feature.InWidth = inW; cp.Feature.InHeight = inH;
                cp.Feature.InTargetWidth = w; cp.Feature.InTargetHeight = h;
                cp.Feature.InPerfQualityValue = pq;
                cp.InFeatureCreateFlags = NVSDK_NGX_DLSS_Feature_Flags_DepthInverted | NVSDK_NGX_DLSS_Feature_Flags_MVLowRes |
                                          (g_dlssHdr ? (NVSDK_NGX_DLSS_Feature_Flags_IsHDR | NVSDK_NGX_DLSS_Feature_Flags_AutoExposure) : 0);
                // same model (preset) for every quality mode
                const char* hints[] = {NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_DLAA, NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Quality,
                                       NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Balanced, NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Performance,
                                       NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_UltraPerformance, NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_UltraQuality};
                for (const char* k : hints) NVSDK_NGX_Parameter_SetUI(g_ngxParams, k, (unsigned)g_dlssPreset);
                const NVSDK_NGX_Result r = NGX_VULKAN_CREATE_DLSS_EXT1(t->dev, cb, 1, 1, &g_dlssHandle, g_ngxParams, &cp);
                rlog("DLSS: create feature " + std::to_string(inW) + "x" + std::to_string(inH) + " -> " + std::to_string(w) + "x" + std::to_string(h) + " (" +
                     pqName + ") hdr " + std::to_string(g_dlssHdr) + " preset " + std::to_string(g_dlssPreset) + " -> " + hex32(r));
                memBarrier(t, cb);
                g_dlssW = w; g_dlssH = h; g_dlssInW = inW; g_dlssInH = inH;
                g_createdHdr = g_dlssHdr; g_createdPreset = g_dlssPreset;
                if (NVSDK_NGX_FAILED(r)) { g_dlssHandle = nullptr; g_dlaaForce = 0; g_dlaaStateV = -1; }
                g_dlssReset = true;
            }
            active = g_dlssHandle != nullptr;
        }
    }
    if (active) {
        if (g_dlaaPrevFrame + 1 != f) g_dlssReset = true;  // gap (menu, loading, DLAA was off): start over
        in.dlaa = true;
        in.dlssUpscale = lowOk || dyn;
        in.dlssDyn = dyn;
        in.inW = inW; in.inH = inH;
        in.jitter[0] = -pay[3] * 0.5f * inW;  // the plugin's NDC shift -> sample offset in render pixels, y down
        in.jitter[1] = pay[4] * 0.5f * inH;
        in.dlssIn = src;
        in.dlss = &g_dlssOut;
        g_dlaaStateV = 1;
    } else if (g_dlaaStateV == 1) g_dlaaStateV = 0;
    if (want && g_ngxTried && !g_ngxInit) g_dlaaStateV = -1;
    // Dynamic resolution but no DLSS this frame (not ready, failed, switched off): never show the
    // corner with X-Plane's magenta around it; stretch the corner to the window instead.
    if (!active && sceneOk && in.scene) {
        uint32_t vw = 0, vh = 0;
        if (dynamicSize(&vw, &vh, f) && vw < in.scene->ext.width && vh <= in.scene->ext.height && vw > 0 && vh > 0 &&
            ensureOwn(t, g_dlssOut, VK_FORMAT_R16G16B16A16_SFLOAT, in.scene->ext.width, in.scene->ext.height,
                      VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, "DLSS output")) {
            if (g_dlssOut.layout == VK_IMAGE_LAYOUT_UNDEFINED) {
                barrier(t, cb, g_dlssOut.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT,
                        VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
                g_dlssOut.layout = VK_IMAGE_LAYOUT_GENERAL;
            }
            in.dlaa = true;  // the effect's Output pass leaves the image alone; the composite runs
            in.stretch = true;
            in.inW = vw; in.inH = vh;
            in.dlss = &g_dlssOut;
            static int told = 0;
            if (told++ < 5) rlog("DLSS: no result this frame at a reduced viewport - corner stretched instead");
        }
    }
}

// Dynamic resolution without a DLSS result: scale the valid corner of the scene to the full image.
bool stretchCorner(DevTable* t, VkCommandBuffer cb, const FxFrame& in) {
    if (!in.scene || !in.dlss) return false;
    const VkImageSubresourceLayers sl{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    barrier(t, cb, in.scene->img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    memBarrier(t, cb);
    VkImageBlit b{};
    b.srcSubresource = sl;
    b.srcOffsets[1] = {(int32_t)in.inW, (int32_t)in.inH, 1};
    b.dstSubresource = sl;
    b.dstOffsets[1] = {(int32_t)in.dlss->ext.width, (int32_t)in.dlss->ext.height, 1};
    t->vkCmdBlitImage(cb, in.scene->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, in.dlss->img, VK_IMAGE_LAYOUT_GENERAL, 1, &b, VK_FILTER_LINEAR);
    barrier(t, cb, in.scene->img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
    memBarrier(t, cb);
    return true;
}

// In fxRecord, right after technique XPTemporal. False = no DLSS result this frame (no composite).
bool dlaaEvaluate(DevTable* t, VkCommandBuffer cb, const FxFrame& in) {
    if (in.stretch) return stretchCorner(t, cb, in);
    const int mi = fxTexIndex("texXPTMotion");
    if (mi < 0 || !g_fx.tex[mi].img || !g_dlssHandle || !in.dlssIn || !in.depth || !in.dlss) {
        static int warned = 0;
        if (warned++ < 3) rlog("DLAA: inputs missing (motion texture " + std::to_string(mi) + ")");
        return false;
    }
    OwnImage& mv = g_fx.tex[mi];
    const uint32_t w = g_dlssW, h = g_dlssH, iw = in.inW, ih = in.inH;
    // same layouts as under ReShade: inputs SHADER_READ_ONLY, output GENERAL
    barrier(t, cb, mv.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_MEMORY_WRITE_BIT,
            VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
    memBarrier(t, cb);
    const VkImageSubresourceRange color{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    const VkImageSubresourceRange depthR{VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1};
    NVSDK_NGX_Resource_VK inColor = NVSDK_NGX_Create_ImageView_Resource_VK(in.dlssIn->view, in.dlssIn->img, color, in.dlssIn->fmt, iw, ih, false);
    NVSDK_NGX_Resource_VK inDepth = NVSDK_NGX_Create_ImageView_Resource_VK(in.depth->view, in.depth->img, depthR, in.depth->fmt, iw, ih, false);
    // motion vectors: render-size region at the top-left of the effect's (window-size) texture
    NVSDK_NGX_Resource_VK inMv = NVSDK_NGX_Create_ImageView_Resource_VK(mv.view, mv.img, color, mv.fmt, iw, ih, false);
    NVSDK_NGX_Resource_VK out = NVSDK_NGX_Create_ImageView_Resource_VK(in.dlss->view, in.dlss->img, color, in.dlss->fmt, w, h, true);
    NVSDK_NGX_VK_DLSS_Eval_Params ep{};
    ep.Feature.pInColor = &inColor;
    ep.Feature.pInOutput = &out;
    ep.pInDepth = &inDepth;
    ep.pInMotionVectors = &inMv;
    ep.InJitterOffsetX = g_jsx * in.jitter[0];
    ep.InJitterOffsetY = g_jsy * in.jitter[1];
    ep.InRenderSubrectDimensions.Width = iw;
    ep.InRenderSubrectDimensions.Height = ih;
    ep.InReset = g_dlssReset ? 1 : 0;
    ep.InMVScaleX = g_mvsx * (float)iw;  // uv offsets -> render pixels
    ep.InMVScaleY = g_mvsy * (float)ih;
    const double tm = nowMs();
    ep.InFrameTimeDeltaInMsec = g_dlaaLastT > 0 ? (float)std::min(tm - g_dlaaLastT, 200.0) : 16.0f;
    g_dlaaLastT = tm;
    const NVSDK_NGX_Result r = NGX_VULKAN_EVALUATE_DLSS_EXT(cb, g_dlssHandle, g_ngxParams, &ep);
    memBarrier(t, cb);
    barrier(t, cb, mv.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL, VK_ACCESS_SHADER_READ_BIT,
            VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
    if (NVSDK_NGX_FAILED(r)) {
        rlog("DLAA: evaluate failed " + hex32(r) + " - DLAA off");
        g_dlaaForce = 0;
        g_dlaaStateV = -1;
        return false;
    }
    g_dlssReset = false;
    g_dlaaPrevFrame = g_frame.load();
    const bool firstAny = g_dlssEvals++ == 0, firstUp = in.dlssUpscale && g_dlssUpEvals++ == 0;
    if (firstAny || firstUp)
        rlog(std::string(in.dlssUpscale ? "DLSS upscaling" : "DLAA") + ": first frame evaluated (jitter " + std::to_string(ep.InJitterOffsetX) + ", " +
             std::to_string(ep.InJitterOffsetY) + " px)");
    return true;
}

void dlaaCommand(const std::string& cmd, std::istringstream& in) {
    if (cmd == "dlaa") {
        in >> g_dlaaForce;
        if (g_dlaaForce > 0 && !g_ngxInit) g_ngxTried = false;  // a failed init may be retried
        rlog("DLAA " + std::to_string(g_dlaaForce) + (g_dlaaForce < 0 ? " (follow in-sim setting)" : ""));
    } else if (cmd == "dlaa_jsign") { in >> g_jsx >> g_jsy; g_dlssReset = true; rlog("DLAA jitter sign " + std::to_string(g_jsx) + " " + std::to_string(g_jsy)); }
    else if (cmd == "dlaa_mvscale") { in >> g_mvsx >> g_mvsy; g_dlssReset = true; rlog("DLAA mv scale " + std::to_string(g_mvsx) + " " + std::to_string(g_mvsy)); }
    else if (cmd == "dlaa_hdr") { in >> g_dlssHdr; rlog("DLAA hdr " + std::to_string(g_dlssHdr)); }
    else if (cmd == "dlaa_preset") { in >> g_dlssPreset; rlog("DLAA preset " + std::to_string(g_dlssPreset)); }
    else if (cmd == "dlaastatus")
        rlog("DLAA: state " + std::to_string(g_dlaaStateV) + " force " + std::to_string(g_dlaaForce) + " ngx " + std::to_string(g_ngxInit) + " feature " +
             std::to_string(g_dlssInW) + "x" + std::to_string(g_dlssInH) + " -> " + std::to_string(g_dlssW) + "x" + std::to_string(g_dlssH) + " evals " +
             std::to_string(g_dlssEvals) + " (upscaling " + std::to_string(g_dlssUpEvals) + ")");
}
bool isDlaaCommand(const std::string& c) { return c == "dlaa" || c == "dlaa_jsign" || c == "dlaa_mvscale" || c == "dlaa_hdr" || c == "dlaa_preset" || c == "dlaastatus"; }
}  // namespace

int dlaaState() { return g_dlaaStateV; }
int dlssInfo(int* inW, int* inH, int* outW, int* outH) {
    if (g_dlaaStateV != 1 || !g_dlssHandle) return 0;
    if (inW) *inW = (int)g_dlssInW;
    if (inH) *inH = (int)g_dlssInH;
    if (outW) *outW = (int)g_dlssW;
    if (outH) *outH = (int)g_dlssH;
    return 1;
}
