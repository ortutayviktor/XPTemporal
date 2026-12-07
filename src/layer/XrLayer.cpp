// XPTemporal OpenXR API layer (same DLL as the Vulkan layer: XPTLayer.dll).
//
// What it is for: X-Plane renders each VR eye with the field of view and pose it gets from
// xrLocateViews. Our VR DLSS (EngineVr.inl) needs
//   - the eye poses / fields of view of each frame (motion vectors), and
//   - a sub-pixel jitter of the eye projections: X-Plane's frustum-ratio datarefs (our desktop
//     jitter) do not reach the VR eyes (measured 2026-12-05).
// So: xrLocateViews hands X-Plane a field of view shifted by the jitter (only while our DLSS runs),
// and xrEndFrame gives the compositor the unjittered field of view back for frames whose
// jitter our DLSS removed (the image it gets is then unjittered). Frames DLSS did not process
// keep the jittered field of view, which matches their (jittered) image.
//
// Registered as an implicit API layer for this Windows user (build.ps1:
// HKCU\SOFTWARE\Khronos\OpenXR\1\ApiLayers\Implicit). In every program other than X-Plane, and in
// X-Plane when the engine is off, it passes everything through unchanged.
// Disable: environment variable DISABLE_XR_APILAYER_XPTEMPORAL=1, or delete the registry value.

#define XR_NO_PROTOTYPES
#include <windows.h>
#include <openxr/openxr.h>
#include <openxr/openxr_loader_negotiation.h>
#include <cmath>
#include <cstring>
#include <mutex>
#include <set>
#include <sstream>
#include <vector>
#include "Engine.h"
#include "XrShared.h"

#define XPT_EXPORT extern "C" __declspec(dllexport)

namespace {
const char* kLayerName = "XR_APILAYER_XPTEMPORAL_dlss";
bool g_on = false;  // this process is X-Plane with the engine active
PFN_xrGetInstanceProcAddr g_nextGipa = nullptr;
PFN_xrLocateViews g_nextLocate = nullptr;
PFN_xrEndFrame g_nextEnd = nullptr;
PFN_xrWaitFrame g_nextWait = nullptr;
PFN_xrBeginFrame g_nextBegin = nullptr;
PFN_xrCreateSwapchain g_nextCreateSwapchain = nullptr;
PFN_xrAcquireSwapchainImage g_nextAcquire = nullptr;
PFN_xrReleaseSwapchainImage g_nextRelease = nullptr;
PFN_xrCreateReferenceSpace g_nextCreateRefSpace = nullptr;
std::set<XrSpace> g_viewSpaces;  // reference spaces of type VIEW (X-Plane locates the eyes twice: stage/local, then VIEW)

std::mutex g_mx;
struct FrameRec {
    XrTime t = 0;
    uint64_t seq = 0;
    XrFovf orig[2]{}, used[2]{};
    float jx = 0, jy = 0;
    bool jittered = false, processed = false, posed = false;
};
FrameRec g_ring[16];
uint64_t g_seq = 0;
xrs::EyeFrame g_latest, g_prev;
bool g_haveLatest = false, g_havePrev = false;
// jitter control (engine)
bool g_jitOn = false;
uint32_t g_jitW = 0, g_jitH = 0;
int g_phases = 8;
// statistics
uint64_t g_locates = 0, g_stereoLocates = 0, g_ends = 0, g_endsRestored = 0, g_endsJittered = 0, g_endsUnknown = 0;
int g_logLocate = 0, g_logEnd = 0;
// frame pacing: display-time step between consecutive frames (72 Hz: 13.9 ms per refresh)
XrTime g_lastDisplayTime = 0;
uint64_t g_pace[5] = {};  // <20 ms (full rate), 20-34 (2 refreshes: 36 fps), 34-48 (3: a missed frame), 48-100, >=100
int64_t g_predPeriod = 0;

double halton(int index, int base) {
    double f = 1.0, r = 0.0;
    while (index > 0) { f /= base; r += f * (index % base); index /= base; }
    return r;
}

FrameRec* findFrame(XrTime t) {
    for (FrameRec& f : g_ring) if (f.seq && f.t == t) return &f;
    return nullptr;
}

// shift the view window so each pixel samples (jx, jy) render pixels away from its centre (x right, y down)
XrFovf shiftFov(const XrFovf& f, float jx, float jy, uint32_t w, uint32_t h) {
    double tl = std::tan(f.angleLeft), tr = std::tan(f.angleRight), tu = std::tan(f.angleUp), td = std::tan(f.angleDown);
    const double dx = jx * (tr - tl) / w, dy = jy * (tu - td) / h;
    tl += dx; tr += dx; tu -= dy; td -= dy;
    return XrFovf{(float)std::atan(tl), (float)std::atan(tr), (float)std::atan(tu), (float)std::atan(td)};
}
bool sameFov(const XrFovf& a, const XrFovf& b) {
    return a.angleLeft == b.angleLeft && a.angleRight == b.angleRight && a.angleUp == b.angleUp && a.angleDown == b.angleDown;
}
std::string fovStr(const XrFovf& f) {
    char b[96];
    snprintf(b, sizeof b, "fov L%.5f R%.5f U%.5f D%.5f", f.angleLeft, f.angleRight, f.angleUp, f.angleDown);
    return b;
}
std::string poseStr(const XrPosef& p) {
    char b[128];
    snprintf(b, sizeof b, "q(%.4f %.4f %.4f %.4f) p(%.4f %.4f %.4f)", p.orientation.x, p.orientation.y, p.orientation.z, p.orientation.w, p.position.x,
             p.position.y, p.position.z);
    return b;
}

XRAPI_ATTR XrResult XRAPI_CALL L_xrLocateViews(XrSession s, const XrViewLocateInfo* li, XrViewState* vs, uint32_t cap, uint32_t* count, XrView* views) {
    const XrResult r = g_nextLocate(s, li, vs, cap, count, views);
    if (!g_on || r != XR_SUCCESS || !views || !count || *count != 2 || cap < 2 || li->viewConfigurationType != XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO)
        return r;
    std::lock_guard<std::mutex> lk(g_mx);
    ++g_locates;
    ++g_stereoLocates;
    FrameRec* f = findFrame(li->displayTime);
    if (!f) {
        ++g_seq;
        f = &g_ring[g_seq % 16];
        *f = FrameRec{};
        f->t = li->displayTime;
        f->seq = g_seq;
        for (int e = 0; e < 2; ++e) f->orig[e] = views[e].fov;
        if (g_lastDisplayTime && li->displayTime > g_lastDisplayTime) {
            const double ms = (li->displayTime - g_lastDisplayTime) * 1e-6;
            ++g_pace[ms < 20 ? 0 : ms < 34 ? 1 : ms < 48 ? 2 : ms < 100 ? 3 : 4];
        }
        if (li->displayTime > g_lastDisplayTime) g_lastDisplayTime = li->displayTime;
        if (g_jitOn && g_jitW && g_jitH) {
            const int i = (int)(g_seq % (uint64_t)g_phases) + 1;
            f->jx = (float)(halton(i, 2) - 0.5);
            f->jy = (float)(halton(i, 3) - 0.5);
            f->jittered = true;
        }
        if (g_haveLatest) { g_prev = g_latest; g_havePrev = true; }
        g_latest = xrs::EyeFrame{};
        g_latest.seq = f->seq;
        g_latest.displayTime = li->displayTime;
        g_latest.jitter[0] = f->jx;
        g_latest.jitter[1] = f->jy;
        g_latest.jittered = f->jittered;
        g_haveLatest = true;
    }
    // the eye poses: from a non-VIEW space (X-Plane locates twice per frame: stage/local space =
    // the head pose, then VIEW space = identity +-IPD/2, which must not overwrite it)
    const bool viewSpace = g_viewSpaces.count(li->space) != 0;
    // first non-VIEW call wins (if the VIEW space is unknown, the first call: stage/local comes first)
    const bool takePose = f->seq == g_latest.seq && !f->posed;
    if (takePose) { f->posed = !viewSpace; g_latest.poseValid = !viewSpace; }
    for (int e = 0; e < 2; ++e) {
        const XrPosef& p = views[e].pose;
        float* d = g_latest.pose[e];
        if (takePose) {
            d[0] = p.orientation.x; d[1] = p.orientation.y; d[2] = p.orientation.z; d[3] = p.orientation.w;
            d[4] = p.position.x; d[5] = p.position.y; d[6] = p.position.z;
        }
        const XrFovf& o = f->orig[e];
        g_latest.fov[e][0] = o.angleLeft; g_latest.fov[e][1] = o.angleRight; g_latest.fov[e][2] = o.angleUp; g_latest.fov[e][3] = o.angleDown;
        if (f->jittered) views[e].fov = shiftFov(f->orig[e], f->jx, f->jy, g_jitW, g_jitH);
        f->used[e] = views[e].fov;
    }
    if (g_logLocate < 6) {
        ++g_logLocate;
        std::ostringstream o;
        o << "xr: xrLocateViews #" << g_stereoLocates << " time " << li->displayTime << " space " << (void*)li->space << (viewSpace ? " (VIEW)" : "") << " flags 0x" << std::hex
          << vs->viewStateFlags << std::dec << " | L " << poseStr(views[0].pose) << " " << fovStr(f->orig[0]) << " | R " << poseStr(views[1].pose) << " "
          << fovStr(f->orig[1]) << (f->jittered ? " (jittered)" : "");
        eng::remoteLog(o.str());
    }
    eng::eventLog("xrLocateViews (seq " + std::to_string(f->seq) + ")");
    return r;
}

XRAPI_ATTR XrResult XRAPI_CALL L_xrEndFrame(XrSession s, const XrFrameEndInfo* info) {
    if (!g_on || !info) return g_nextEnd(s, info);
    eng::eventLog("xrEndFrame");
    std::vector<const XrCompositionLayerBaseHeader*> layers;
    std::vector<XrCompositionLayerProjection> projs;
    std::vector<XrCompositionLayerProjectionView> pviews;
    XrFrameEndInfo mod = *info;
    {
        std::lock_guard<std::mutex> lk(g_mx);
        ++g_ends;
        FrameRec* f = findFrame(info->displayTime);
        if (!f) ++g_endsUnknown;
        if (g_logEnd < 4) {
            ++g_logEnd;
            std::ostringstream o;
            o << "xr: xrEndFrame time " << info->displayTime << " blend " << info->environmentBlendMode << " layers " << info->layerCount << (f ? "" : " (unknown time)");
            for (uint32_t i = 0; i < info->layerCount; ++i) {
                const XrCompositionLayerBaseHeader* L = info->layers[i];
                if (!L) continue;
                o << " [type " << L->type;
                if (L->type == XR_TYPE_COMPOSITION_LAYER_PROJECTION) {
                    const auto* P = (const XrCompositionLayerProjection*)L;
                    o << " space " << (void*)P->space << " views " << P->viewCount;
                    for (uint32_t v = 0; v < P->viewCount; ++v) {
                        const XrCompositionLayerProjectionView& pv = P->views[v];
                        o << " {swapchain " << (void*)pv.subImage.swapchain << " rect " << pv.subImage.imageRect.offset.x << "," << pv.subImage.imageRect.offset.y
                          << " " << pv.subImage.imageRect.extent.width << "x" << pv.subImage.imageRect.extent.height << " array " << pv.subImage.imageArrayIndex
                          << " " << fovStr(pv.fov) << (pv.next ? " +next" : "") << "}";
                    }
                }
                o << "]";
            }
            eng::remoteLog(o.str());
        }
        if (f && f->jittered) {
            if (!f->processed) ++g_endsJittered;
            else {
                // our DLSS removed the jitter: give the compositor the unjittered field of view
                size_t nViews = 0;
                for (uint32_t i = 0; i < info->layerCount; ++i)
                    if (info->layers[i] && info->layers[i]->type == XR_TYPE_COMPOSITION_LAYER_PROJECTION)
                        nViews += ((const XrCompositionLayerProjection*)info->layers[i])->viewCount;
                projs.reserve(info->layerCount);
                pviews.reserve(nViews);
                bool changed = false;
                for (uint32_t i = 0; i < info->layerCount; ++i) {
                    const XrCompositionLayerBaseHeader* L = info->layers[i];
                    if (L && L->type == XR_TYPE_COMPOSITION_LAYER_PROJECTION) {
                        projs.push_back(*(const XrCompositionLayerProjection*)L);
                        XrCompositionLayerProjection& P = projs.back();
                        const size_t first = pviews.size();
                        for (uint32_t v = 0; v < P.viewCount; ++v) {
                            pviews.push_back(P.views[v]);
                            if (v < 2 && sameFov(pviews.back().fov, f->used[v])) { pviews.back().fov = f->orig[v]; changed = true; }
                        }
                        P.views = pviews.data() + first;
                        layers.push_back((const XrCompositionLayerBaseHeader*)&P);
                    } else layers.push_back(L);
                }
                if (changed) {
                    mod.layers = layers.data();
                    ++g_endsRestored;
                }
            }
        }
    }
    return g_nextEnd(s, mod.layers == info->layers ? info : &mod);
}

XRAPI_ATTR XrResult XRAPI_CALL L_xrWaitFrame(XrSession s, const XrFrameWaitInfo* wi, XrFrameState* fs) {
    const XrResult r = g_nextWait(s, wi, fs);
    if (g_on && r == XR_SUCCESS && fs) { std::lock_guard<std::mutex> lk(g_mx); g_predPeriod = fs->predictedDisplayPeriod; }
    if (g_on) eng::eventLog("xrWaitFrame -> predicted time " + std::to_string(fs ? fs->predictedDisplayTime : 0));
    return r;
}
XRAPI_ATTR XrResult XRAPI_CALL L_xrBeginFrame(XrSession s, const XrFrameBeginInfo* bi) {
    if (g_on) eng::eventLog("xrBeginFrame");
    return g_nextBegin(s, bi);
}
XRAPI_ATTR XrResult XRAPI_CALL L_xrAcquireSwapchainImage(XrSwapchain sc, const XrSwapchainImageAcquireInfo* ai, uint32_t* idx) {
    const XrResult r = g_nextAcquire(sc, ai, idx);
    if (g_on) eng::eventLog("xrAcquireSwapchainImage " + std::to_string((uintptr_t)sc) + " -> " + std::to_string(idx ? *idx : 0));
    return r;
}
XRAPI_ATTR XrResult XRAPI_CALL L_xrReleaseSwapchainImage(XrSwapchain sc, const XrSwapchainImageReleaseInfo* ri) {
    if (g_on) eng::eventLog("xrReleaseSwapchainImage " + std::to_string((uintptr_t)sc));
    return g_nextRelease(sc, ri);
}
XRAPI_ATTR XrResult XRAPI_CALL L_xrCreateSwapchain(XrSession s, const XrSwapchainCreateInfo* ci, XrSwapchain* sc) {
    const XrResult r = g_nextCreateSwapchain(s, ci, sc);
    if (g_on && ci) {
        std::ostringstream o;
        o << "xr: xrCreateSwapchain " << ci->width << "x" << ci->height << " array " << ci->arraySize << " faces " << ci->faceCount << " mips " << ci->mipCount
          << " samples " << ci->sampleCount << " format " << ci->format << " usage 0x" << std::hex << ci->usageFlags << std::dec << " -> " << r << " "
          << (void*)(sc ? *sc : XR_NULL_HANDLE);
        eng::remoteLog(o.str());
    }
    return r;
}

XRAPI_ATTR XrResult XRAPI_CALL L_xrCreateReferenceSpace(XrSession s, const XrReferenceSpaceCreateInfo* ci, XrSpace* sp) {
    const XrResult r = g_nextCreateRefSpace(s, ci, sp);
    if (g_on && r == XR_SUCCESS && ci && sp) {
        std::lock_guard<std::mutex> lk(g_mx);
        if (ci->referenceSpaceType == XR_REFERENCE_SPACE_TYPE_VIEW) g_viewSpaces.insert(*sp);
        eng::remoteLog("xr: xrCreateReferenceSpace type " + std::to_string((int)ci->referenceSpaceType) + " -> " + std::to_string((uintptr_t)*sp));
    }
    return r;
}

XRAPI_ATTR XrResult XRAPI_CALL L_xrGetInstanceProcAddr(XrInstance inst, const char* name, PFN_xrVoidFunction* fn) {
    if (!g_nextGipa) return XR_ERROR_HANDLE_INVALID;
    const XrResult r = g_nextGipa(inst, name, fn);
    if (r != XR_SUCCESS || !g_on || !fn || !*fn) return r;
#define XPT_XR(api, ours, next)                                         \
    if (!strcmp(name, #api)) {                                          \
        next = (PFN_##api)*fn;                                          \
        *fn = (PFN_xrVoidFunction)ours;                                 \
        return r;                                                       \
    }
    XPT_XR(xrLocateViews, L_xrLocateViews, g_nextLocate)
    XPT_XR(xrEndFrame, L_xrEndFrame, g_nextEnd)
    XPT_XR(xrWaitFrame, L_xrWaitFrame, g_nextWait)
    XPT_XR(xrBeginFrame, L_xrBeginFrame, g_nextBegin)
    XPT_XR(xrCreateSwapchain, L_xrCreateSwapchain, g_nextCreateSwapchain)
    XPT_XR(xrAcquireSwapchainImage, L_xrAcquireSwapchainImage, g_nextAcquire)
    XPT_XR(xrReleaseSwapchainImage, L_xrReleaseSwapchainImage, g_nextRelease)
    XPT_XR(xrCreateReferenceSpace, L_xrCreateReferenceSpace, g_nextCreateRefSpace)
#undef XPT_XR
    return r;
}

XRAPI_ATTR XrResult XRAPI_CALL L_xrCreateApiLayerInstance(const XrInstanceCreateInfo* info, const XrApiLayerCreateInfo* li, XrInstance* inst) {
    if (!li || !li->nextInfo) return XR_ERROR_INITIALIZATION_FAILED;
    XrApiLayerCreateInfo next = *li;
    next.nextInfo = li->nextInfo->next;
    g_nextGipa = li->nextInfo->nextGetInstanceProcAddr;
    const XrResult r = li->nextInfo->nextCreateApiLayerInstance(info, &next, inst);
    if (r == XR_SUCCESS) {
        std::lock_guard<std::mutex> lk(g_mx);
        for (FrameRec& f : g_ring) f = FrameRec{};
        g_haveLatest = g_havePrev = false;
        g_logLocate = g_logEnd = 0;
    }
    if (g_on) eng::remoteLog(std::string("xr: OpenXR layer active in X-Plane (instance created, result ") + std::to_string(r) + ")");
    return r;
}
}  // namespace

namespace xrs {
bool active() { return g_on && g_nextGipa != nullptr; }
bool latest(EyeFrame* out) { std::lock_guard<std::mutex> lk(g_mx); if (!g_haveLatest) return false; *out = g_latest; return true; }
bool previous(EyeFrame* out) { std::lock_guard<std::mutex> lk(g_mx); if (!g_havePrev) return false; *out = g_prev; return true; }
void markProcessed(uint64_t seq) {
    std::lock_guard<std::mutex> lk(g_mx);
    for (FrameRec& f : g_ring) if (f.seq == seq) f.processed = true;
}
void setJitter(bool on, uint32_t w, uint32_t h, int phases) {
    std::lock_guard<std::mutex> lk(g_mx);
    g_jitOn = on;
    g_jitW = w;
    g_jitH = h;
    g_phases = phases > 0 ? phases : 8;
}
std::string stats() {
    std::lock_guard<std::mutex> lk(g_mx);
    std::ostringstream o;
    o << "OpenXR layer " << (active() ? "active" : "not active") << ": stereo xrLocateViews " << g_stereoLocates << ", frames " << g_seq << ", xrEndFrame "
      << g_ends << " (unjittered fov restored " << g_endsRestored << ", jittered not processed " << g_endsJittered << ", unknown time " << g_endsUnknown
      << "), jitter " << (g_jitOn ? "on" : "off") << " " << g_jitW << "x" << g_jitH << " phases " << g_phases << "; frame pacing (display-time steps, "
      << "runtime period " << g_predPeriod * 1e-6 << " ms): <20ms " << g_pace[0] << ", ~27.8ms " << g_pace[1] << ", ~41.7ms (missed) " << g_pace[2]
      << ", 48-100ms " << g_pace[3] << ", >=100ms " << g_pace[4] << "; VIEW spaces " << g_viewSpaces.size();
    for (uint64_t& c : g_pace) c = 0;
    return o.str();
}
}  // namespace xrs

XPT_EXPORT XrResult XRAPI_CALL xrNegotiateLoaderApiLayerInterface(const XrNegotiateLoaderInfo* li, const char* layerName, XrNegotiateApiLayerRequest* req) {
    if (!li || !req || li->structType != XR_LOADER_INTERFACE_STRUCT_LOADER_INFO || li->structVersion != XR_LOADER_INFO_STRUCT_VERSION ||
        li->structSize != sizeof(XrNegotiateLoaderInfo) || req->structType != XR_LOADER_INTERFACE_STRUCT_API_LAYER_REQUEST ||
        req->structVersion != XR_API_LAYER_INFO_STRUCT_VERSION || req->structSize != sizeof(XrNegotiateApiLayerRequest))
        return XR_ERROR_INITIALIZATION_FAILED;
    if (li->minInterfaceVersion > XR_CURRENT_LOADER_API_LAYER_VERSION || li->maxInterfaceVersion < XR_CURRENT_LOADER_API_LAYER_VERSION)
        return XR_ERROR_INITIALIZATION_FAILED;
    (void)layerName;
    XrVersion v = XR_CURRENT_API_VERSION;
    if (v > li->maxApiVersion) v = li->maxApiVersion;
    if (v < li->minApiVersion) v = li->minApiVersion;
    req->layerInterfaceVersion = XR_CURRENT_LOADER_API_LAYER_VERSION;
    req->layerApiVersion = v;
    req->getInstanceProcAddr = L_xrGetInstanceProcAddr;
    req->createApiLayerInstance = L_xrCreateApiLayerInstance;
    {
        char p[MAX_PATH] = {};
        GetModuleFileNameA(nullptr, p, MAX_PATH);
        const char* b = strrchr(p, '\\');
        b = b ? b + 1 : p;
        g_on = _stricmp(b, "X-Plane.exe") == 0 && eng::wanted();
    }
    if (g_on) eng::remoteLog(std::string("xr: ") + kLayerName + " negotiated (loader API " + std::to_string(XR_VERSION_MAJOR(li->maxApiVersion)) + "." +
                             std::to_string(XR_VERSION_MINOR(li->maxApiVersion)) + ")");
    return XR_SUCCESS;
}
