// XPTemporal - X-Plane 12 side of the XPTemporal TAA effect.
//
// What it does each frame:
//   1. Applies a sub-pixel Halton jitter to the 3D projection through the
//      writable frustum-shift datarefs (field_of_view_horizontal/vertical_ratio).
//   2. Reads the camera (projection + view) and aircraft pose, and computes,
//      in double precision, the "reprojection" matrices that map the current
//      frame's (ndc.x, ndc.y, depth) to the previous frame's clip space:
//        M_world : for scenery (static in the world)
//        M_acf   : for things attached to the user's aircraft (cockpit)
//   3. Publishes that payload to the ReShade effect by drawing it as a small
//      bit-packed strip of pixels in the bottom-left corner (2D window phase).
//      The shader decodes it and paints over the strip, so the data travels
//      inside the exact frame it describes (no sync problem, no ReShade add-on).

#include <windows.h>
#include <GL/gl.h>

#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <algorithm>
#include <atomic>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include "XPLMDataAccess.h"
#include "XPLMDisplay.h"
#include "XPLMGraphics.h"
#include "XPLMMenus.h"
#include "XPLMPlanes.h"
#include "XPLMScenery.h"
#include "XPLMPlugin.h"
#include "XPLMProcessing.h"
#include "XPLMUtilities.h"

#include "Mat4.h"
#include "ObjModel.h"
#include "SettingsWindow.h"
#include "WebApi.h"

// ---------------------------------------------------------------- datarefs
static XPLMDataRef dr_proj3d, dr_world, dr_acfm, dr_ratio_h, dr_ratio_v;
static XPLMDataRef dr_win_w, dr_win_h, dr_external, dr_view_type;
static XPLMDataRef dr_view_x, dr_view_y, dr_view_z, dr_view_pitch, dr_view_roll, dr_view_heading;
static XPLMDataRef dr_local_x, dr_local_y, dr_local_z, dr_psi, dr_theta, dr_phi;
static XPLMDataRef dr_rev_z, dr_rev_y, dr_paused;

// ---------------------------------------------------------------- state
enum JitterMode { JM_OFF = 0, JM_TAA = 1, JM_TEST_BIG = 2, JM_SYNC_TEST = 3 };
static const char* kModeNames[] = {"off", "taa", "test_big", "sync_test"};

static int g_mode = JM_TAA;          // jitter mode (tests); the user's on/off switch is g_set.taa
static XPTSettings g_set;            // in-sim settings (Settings window, XPTemporal.ini)
static bool g_setDirty = false;      // save to the ini soon
static double g_setChanged = 0;
static int g_publish = 1;            // data strip: 0 never, 1 only if the add-on is missing, 2 always (sync tests)

// Direct data path: the XPTemporal ReShade add-on lives in the same process and exports
// XPT_SubmitPayload. The payload of this frame goes straight to the effect, no pixels needed.
typedef void (*SubmitPayloadFn)(const float* data, int count, uint32_t frame);
static SubmitPayloadFn g_submit = nullptr;

// Our functions live in the ReShade add-on (XPTemporalRemote.addon64) or, without ReShade, in
// the XPTemporal Vulkan layer (XPTLayer.dll) when its engine is active in this process.
static FARPROC xptExport(const char* name) {
    if (HMODULE h = GetModuleHandleA("XPTemporalRemote.addon64"))
        if (FARPROC p = GetProcAddress(h, name)) return p;
    if (HMODULE h = GetModuleHandleA("XPTLayer.dll")) {
        typedef int (*ActiveFn)();
        ActiveFn active = (ActiveFn)GetProcAddress(h, "XPT_EngineActive");
        if (active && active()) return GetProcAddress(h, name);
    }
    return nullptr;
}
// Jitter only when something resolves it: the add-on / layer engine, or ReShade with the old
// pixel-strip effect. Otherwise the picture would just shake. TAA off (settings) = no jitter.
static bool resolverPresent() { return g_submit != nullptr || GetModuleHandleA("ReShade64.dll") != nullptr; }
// VR: the frustum-ratio datarefs do not reach the eye projections (measured 2026-12-05), so the
// desktop jitter would only touch the mirror window. VR jitter comes from the layer's OpenXR part.
static bool vrOn() {
    static XPLMDataRef dr = nullptr;
    static bool looked = false;
    if (!looked) { looked = true; dr = XPLMFindDataRef("sim/graphics/VR/enabled"); }
    return dr && XPLMGetDatai(dr) != 0;
}
static int effMode() { return (g_set.taa && resolverPresent() && !vrOn()) ? g_mode : JM_OFF; }
static double g_submitLookup = -1e9;
// Timing probe (ini timing_probe=1): marks in the add-on's frame-graph log where X-Plane calls
// a per-frame flight loop and a Modern3D draw callback, relative to its render passes.
typedef void (*EventFn)(const char* s);
static EventFn g_event = nullptr;
static bool g_timingProbe = false;
static int g_probe3DCalls = 0;
static float g_loopW[16], g_loopA[16];
static bool g_haveLoopW = false;
static void findEvent() {
    if (g_event) return;
    HMODULE h = GetModuleHandleA("XPTemporalRemote.addon64");
    if (h) g_event = (EventFn)GetProcAddress(h, "XPT_Event");
}
static int probe3D(XPLMDrawingPhase, int before, void*) {
    ++g_probe3DCalls;
    findEvent();
    if (g_event) g_event(before ? "PLUGIN Modern3D before" : "PLUGIN Modern3D after");
    return 1;
}
static float probeLoop(float, float, int, void*) {
    findEvent();
    if (g_event) g_event("PLUGIN flightloop");
    XPLMGetDatavf(dr_world, g_loopW, 0, 16);
    XPLMGetDatavf(dr_acfm, g_loopA, 0, 16);
    g_haveLoopW = true;
    return -1.0f;
}
static XPLMProbeRef g_probe = nullptr;
static bool g_viewFromDatarefs = false;  // fallback if world_matrix is not valid in 2D phase
static bool g_acfFromDatarefs = false;   // old: aircraft frame from local_x/y/z + angles instead of acf_matrix
static int g_phases = 8;             // Halton sequence length
static int g_phasesNow = 8;          // in use this frame (longer while DLSS upscales)
static double nowSeconds();
static float g_jitterScale = 1.0f;   // in pixels (1 = +-0.5 px)
static float g_baseRatioH = 0, g_baseRatioV = 0;  // user's own frustum shift
static float g_lastWrittenH = 0, g_lastWrittenV = 0;
static bool g_wroteRatio = false;

static int g_lastCycle = -1;
static uint32_t g_frame = 0;
static bool g_havePrev = false;
static Mat4 g_prevVP_world, g_prevVP_acf;   // P_unj * V   and   P_unj * V * T_acf
static double g_prevCam[3] = {0, 0, 0};
static int g_prevViewType = -1;
static int g_prevExternal = -1;

static double g_logTimer = 0;
static bool g_verboseLog = true;     // probe logging (every ~2 s)
static int g_logCount = 0;

// moving aircraft parts (stick, levers, switches, ...)
static const int MAX_PARTS = 12;
static objmodel::Model g_model;
static objmodel::Options g_objOpt;
static bool g_partsEnabled = true;
static int g_maxParts = 8;
static bool g_modelWanted = true;     // (re)load the user aircraft on the next frame

static XPLMMenuID g_menu = nullptr;
static int g_menuItemToggle = -1;
static int g_menuItemParts = -1;
static XPLMCommandRef cmd_toggle, cmd_toggle_jitter, cmd_settings, cmd_cycle, cmd_log, cmd_test_motion, cmd_toggle_parts, cmd_reload_parts;

// Test helper: sweeps stick and throttle smoothly every frame (repeatable moving-part tests).
static bool g_testMotion = false;
static double g_testMotionStart = 0;
static XPLMDataRef dr_ovr_joy, dr_yoke_pitch, dr_yoke_roll, dr_throttle_all, dr_parking_brake;

static std::string g_iniPath;

static FILE* g_logFile = nullptr;

static void logf(const char* fmt, ...) {
    char buf[2048];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    std::string s = std::string("XPTemporal: ") + buf + "\n";
    XPLMDebugString(s.c_str());
    if (g_logFile) { fputs(s.c_str(), g_logFile); fflush(g_logFile); }
}

static void logMat(const char* name, const Mat4& m) {
    logf("%s = [% .6g % .6g % .6g % .6g | % .6g % .6g % .6g % .6g | % .6g % .6g % .6g % .6g | % .6g % .6g % .6g % .6g] (rows)",
         name,
         m.at(0, 0), m.at(0, 1), m.at(0, 2), m.at(0, 3),
         m.at(1, 0), m.at(1, 1), m.at(1, 2), m.at(1, 3),
         m.at(2, 0), m.at(2, 1), m.at(2, 2), m.at(2, 3),
         m.at(3, 0), m.at(3, 1), m.at(3, 2), m.at(3, 3));
}

// ---------------------------------------------------------------- ini
static void loadIni() {
    char path[1024];
    XPLMGetPluginInfo(XPLMGetMyID(), nullptr, path, nullptr, nullptr);
    // path = ...\Resources\plugins\XPTemporal\win_x64\XPTemporal.xpl
    std::string p(path);
    for (int i = 0; i < 2; ++i) {
        size_t s = p.find_last_of("\\/");
        if (s != std::string::npos) p = p.substr(0, s);
    }
    g_iniPath = p + "\\XPTemporal.ini";
    if (!g_logFile) g_logFile = fopen((p + "\\XPTemporal.log").c_str(), "w");
    const char* f = g_iniPath.c_str();
    g_mode = GetPrivateProfileIntA("xptemporal", "mode", JM_TAA, f);
    if (g_mode < 0 || g_mode > 3) g_mode = JM_TAA;
    g_publish = GetPrivateProfileIntA("xptemporal", "publish", 1, f);
    // in-sim settings (written by the Settings window)
    g_set.taa = GetPrivateProfileIntA("settings", "taa", 1, f) != 0;
    g_set.method = std::clamp((int)GetPrivateProfileIntA("settings", "method", 1, f), 0, 1);
    g_set.quality = std::clamp((int)GetPrivateProfileIntA("settings", "quality", 1, f), 0, 2);
    g_set.sharpness = std::clamp((int)GetPrivateProfileIntA("settings", "sharpness", 25, f), 0, 100);
    g_set.stability = std::clamp((int)GetPrivateProfileIntA("settings", "stability", 75, f), 0, 100);
    g_set.antiGhost = std::clamp((int)GetPrivateProfileIntA("settings", "anti_ghosting", 75, f), 0, 100);
    g_set.resolution = std::clamp((int)GetPrivateProfileIntA("settings", "resolution", 0, f), 0, 4);
    if (g_set.resolution == 1) g_set.resolution = 2;  // 77% is not offered
    g_set.vrResolution = std::clamp((int)GetPrivateProfileIntA("settings", "vr_resolution", -1, f), -1, 4);
    // jitter sequence length follows the quality preset; [xptemporal] phases=N overrides it (tests)
    g_phases = GetPrivateProfileIntA("xptemporal", "phases_override", 0, f);
    if (g_phases <= 0) g_phases = g_set.jitterPhases();
    if (g_phases > 64) g_phases = 64;
    char buf[64];
    GetPrivateProfileStringA("xptemporal", "jitter_scale", "1.0", buf, sizeof(buf), f);
    g_jitterScale = (float)atof(buf);
    g_viewFromDatarefs = GetPrivateProfileIntA("xptemporal", "view_from_datarefs", 0, f) != 0;
    g_acfFromDatarefs = GetPrivateProfileIntA("xptemporal", "acf_from_datarefs", 0, f) != 0;
    g_verboseLog = GetPrivateProfileIntA("xptemporal", "probe_log", 0, f) != 0;
    g_timingProbe = GetPrivateProfileIntA("xptemporal", "timing_probe", 0, f) != 0;
    g_partsEnabled = GetPrivateProfileIntA("xptemporal", "moving_parts", 1, f) != 0;
    g_maxParts = GetPrivateProfileIntA("xptemporal", "max_parts", 8, f);
    if (g_maxParts < 0) g_maxParts = 0;
    if (g_maxParts > MAX_PARTS) g_maxParts = MAX_PARTS;
    g_objOpt.cgMode = GetPrivateProfileIntA("xptemporal", "obj_cg_mode", 1, f);
    const char* offKeys[3] = {"obj_offset_x", "obj_offset_y", "obj_offset_z"};
    for (int a = 0; a < 3; ++a) {
        GetPrivateProfileStringA("xptemporal", offKeys[a], "0", buf, sizeof(buf), f);
        g_objOpt.extraOffset[a] = atof(buf);
    }
    logf("ini %s: mode=%s publish=%d phases=%d jitter_scale=%.3f view_from_datarefs=%d probe_log=%d",
         f, kModeNames[g_mode], g_publish, g_phases, g_jitterScale, g_viewFromDatarefs, g_verboseLog);
    logf("settings: taa=%d quality=%d sharpness=%d stability=%d anti_ghosting=%d",
         g_set.taa, g_set.quality, g_set.sharpness, g_set.stability, g_set.antiGhost);
}

static void saveSettings() {
    const char* f = g_iniPath.c_str();
    auto put = [&](const char* key, int v) {
        char buf[16];
        snprintf(buf, sizeof(buf), "%d", v);
        WritePrivateProfileStringA("settings", key, buf, f);
    };
    put("taa", g_set.taa ? 1 : 0);
    put("method", g_set.method);
    put("quality", g_set.quality);
    put("sharpness", g_set.sharpness);
    put("stability", g_set.stability);
    put("anti_ghosting", g_set.antiGhost);
    put("resolution", g_set.resolution);
    put("vr_resolution", g_set.vrResolution);
    g_setDirty = false;
}

static void saveMode() {
    char buf[16];
    snprintf(buf, sizeof(buf), "%d", g_mode);
    WritePrivateProfileStringA("xptemporal", "mode", buf, g_iniPath.c_str());
}

// ---------------------------------------------------------------- jitter
static double halton(int index, int base) {
    double f = 1.0, r = 0.0;
    while (index > 0) {
        f /= base;
        r += f * (index % base);
        index /= base;
    }
    return r;
}

static void restoreRatio() {
    if (!g_wroteRatio) return;
    XPLMSetDataf(dr_ratio_h, g_baseRatioH);
    XPLMSetDataf(dr_ratio_v, g_baseRatioV);
    g_wroteRatio = false;
}

static void captureBaseRatio();

// Pixel offset we want for frame f.
static void jitterFor(uint32_t f, double& jx, double& jy) {
    jx = jy = 0;
    switch (effMode()) {
        case JM_TAA: {
            int i = (int)(f % (uint32_t)g_phasesNow) + 1;
            jx = (halton(i, 2) - 0.5) * g_jitterScale;
            jy = (halton(i, 3) - 0.5) * g_jitterScale;
            break;
        }
        case JM_TEST_BIG: {  // 40 px offset, flips every ~2 s at 60 fps
            jx = ((f / 120) & 1) ? 40.0 : -40.0;
            jy = 0;
            break;
        }
        case JM_SYNC_TEST: {  // alternate +-2 px every frame: shader must cancel it
            jx = (f & 1) ? 2.0 : -2.0;
            jy = (f & 1) ? -2.0 : 2.0;
            break;
        }
        default: break;
    }
}

// ---------------------------------------------------------------- data strip
// Version 3 layout (v2 + settings, header 200 -> 208 floats). The payload is a list of floats, drawn as one or more rows of
// CELL x CELL pixel cells, starting at the bottom-left corner and stacking upwards:
//   each row: cell 0,1 magic (15,0,15)(0,15,0) | cells 2..17 grey ramp n = 0..15 |
//             then 3 cells per float: 8 data nibbles + 1 xor checksum nibble
// Each nibble n is written as the 8-bit value n*17. Floats per row depend on the width.
// Payload:
//   [0] version 2   [1] frame   [2] flags   [3,4] jitter ndc   [5..20] M_world   [21..36] M_acf
//   [37,38] width, height   [39] camera move (m)   [40] number of moving parts   [41] rows drawn
//   [42..47] aircraft box min/max (aircraft space, m; min > max = unknown)
//   [48..63] inverse of the current (unjittered) aircraft view-projection: ndc -> aircraft space
//   [64..191] whole-aircraft occupancy grid inside that box (16x12x16 cells, 24 bits per float)
//   [192..195] ground plane under the aircraft, aircraft space: n.xyz, d (n.p + d = height above ground)
//   [196] settings marker (SETTINGS_MARKER = the in-sim settings below are valid)
//   [197] anti-aliasing method: 0 off (effect passes the image through), 1 TAA (2 FSR, 3 DLAA: later)
//   [198] quality 0 low / 1 medium / 2 high   [199] history blend still   [200] history blend motion
//   [201] clip size   [202] sharpening   [203] method 0 TAA / 1 DLAA   [204] number of spinning props
//   [205..207] reserved
//   [208 + 64*k ...] moving part k:
//      +0  M_part (16): current ndc -> previous clip for points on the part
//      +16 B_part (16): current ndc -> part object space (homogeneous)
//      +32 box min (3) +35 box max (3) +38 flags (1 = no history) +39 motion px estimate
//      +40 occupancy grid, 22 floats x 24 bits (8x8x8 cells inside the box)   +63 part id
//   after the parts, prop k (8 floats): hub x,y,z (aircraft space, m), radius (m), disc normal x,y,z, rpm
static const int CELL = 3;
static const int HEADER_FLOATS = 208;
static const float SETTINGS_MARKER = 12345.0f;
static const int PART_FLOATS = 64;
static const int N_FLOATS_MAX = HEADER_FLOATS + PART_FLOATS * MAX_PARTS;
static const int FIRST_PAYLOAD_CELL = 18;

static const int PROP_FLOATS = 8, MAX_PROPS = 4;
static float g_payload[N_FLOATS_MAX + PROP_FLOATS * MAX_PROPS];
static int g_payloadCount = HEADER_FLOATS;

static XPLMWindowID g_win = nullptr;
static float g_pixPerBoxel = 1.0f;

static int floatsPerRow(int widthPx) { return std::max(1, (widthPx / CELL - FIRST_PAYLOAD_CELL) / 3); }

// Fill cells with scissored clears: independent of shaders / matrices (glBegin and
// vertex arrays do not show up in XP12 Vulkan window callbacks).
// Coordinates here are framebuffer pixels.
static void drawRow(int first, int count, int leftPx, int bottomPx) {
    auto cell = [&](int c, int r, int g, int b) {
        glScissor(leftPx + c * CELL, bottomPx, CELL, CELL);
        glClearColor(r * 17 / 255.0f, g * 17 / 255.0f, b * 17 / 255.0f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT);
    };
    cell(0, 15, 0, 15);
    cell(1, 0, 15, 0);
    for (int n = 0; n < 16; ++n) cell(2 + n, n, n, n);
    for (int i = 0; i < count; ++i) {
        uint32_t bits;
        std::memcpy(&bits, &g_payload[first + i], 4);
        unsigned char d[9];
        unsigned char x = 0;
        for (int k = 0; k < 8; ++k) { d[k] = (bits >> (4 * k)) & 0xF; x ^= d[k]; }
        d[8] = x;
        for (int c = 0; c < 3; ++c) cell(FIRST_PAYLOAD_CELL + 3 * i + c, d[c * 3], d[c * 3 + 1], d[c * 3 + 2]);
    }
}

static void drawStrip(int left, int bottom) {
    XPLMSetGraphicsState(0 /*fog*/, 0 /*tex units*/, 0 /*lighting*/, 0 /*alpha test*/,
                         0 /*alpha blend*/, 0 /*depth test*/, 0 /*depth write*/);
    const int lpx = (int)std::lround(left * g_pixPerBoxel), bpx = (int)std::lround(bottom * g_pixPerBoxel);
    const int fpr = floatsPerRow(XPLMGetDatai(dr_win_w));
    const int rows = (g_payloadCount + fpr - 1) / fpr;
    GLboolean sc = glIsEnabled(GL_SCISSOR_TEST);
    GLint box[4];
    glGetIntegerv(GL_SCISSOR_BOX, box);
    GLfloat cc[4];
    glGetFloatv(GL_COLOR_CLEAR_VALUE, cc);
    glEnable(GL_SCISSOR_TEST);
    for (int r = 0; r < rows; ++r) {
        const int first = r * fpr;
        drawRow(first, std::min(fpr, g_payloadCount - first), lpx, bpx + r * CELL);
    }
    glClearColor(cc[0], cc[1], cc[2], cc[3]);
    glScissor(box[0], box[1], box[2], box[3]);
    if (!sc) glDisable(GL_SCISSOR_TEST);
    glColor4f(1, 1, 1, 1);
}

// ---------------------------------------------------------------- per frame
static Mat4 viewFromDatarefs() {
    // Classic X-Plane camera transform.
    Mat4 v = rotation(XPLMGetDataf(dr_view_roll), 0, 0, -1);
    v = mul(v, rotation(XPLMGetDataf(dr_view_pitch), -1, 0, 0));
    v = mul(v, rotation(XPLMGetDataf(dr_view_heading), 0, -1, 0));
    v = mul(v, translation(-XPLMGetDataf(dr_view_x), -XPLMGetDataf(dr_view_y), -XPLMGetDataf(dr_view_z)));
    return v;
}

static Mat4 acfTransform() {
    // Aircraft -> local OpenGL world (same transform X-Plane uses to draw objects
    // attached to the aircraft).
    Mat4 t = translation(XPLMGetDatad(dr_local_x), XPLMGetDatad(dr_local_y), XPLMGetDatad(dr_local_z));
    t = mul(t, rotation(-XPLMGetDataf(dr_psi), 0, 1, 0));
    t = mul(t, rotation(XPLMGetDataf(dr_theta), 1, 0, 0));
    t = mul(t, rotation(-XPLMGetDataf(dr_phi), 0, 0, 1));
    return t;
}

static double nowSeconds();

// The aircraft's objects are parsed on a background thread: big aircraft (F-14, A330) take
// 5-16 s, which would freeze the sim. Datarefs are looked up afterwards on the main thread.
namespace loader {
std::thread thread;
std::atomic<bool> done{false}, cancel{false};
std::unique_ptr<objmodel::Model> result;
std::mutex logMutex;
std::vector<std::string> logLines;
double started = 0;
double readyAt = 0;  // when the model went live; unresolved datarefs are reported 40 s later

void bgLog(const char* fmt, ...) {
    char buf[2048];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    std::lock_guard<std::mutex> lk(logMutex);
    logLines.push_back(buf);
}

void flushLog() {
    std::vector<std::string> lines;
    {
        std::lock_guard<std::mutex> lk(logMutex);
        lines.swap(logLines);
    }
    for (const std::string& l : lines) logf("%s", l.c_str());
}

void stop() {
    if (thread.joinable()) {
        cancel = true;
        thread.join();
    }
    cancel = false;
    done = false;
    result.reset();
    flushLog();
}

// If X-Plane exits without XPluginDisable, a still-joinable std::thread would call
// std::terminate in its destructor (crash 0xc0000409 at exit). Destroyed before `thread`.
struct ExitGuard {
    ~ExitGuard() {
        if (thread.joinable()) { cancel = true; thread.detach(); }
    }
} exitGuard;
}  // namespace loader

static double nowSeconds();

static void loadUserAircraft() {
    char file[512] = {0}, path[1024] = {0};
    XPLMGetNthAircraftModel(0, file, path);
    loader::stop();
    g_model.clear();  // no moving parts / aircraft grid until the new aircraft is ready
    if (!path[0]) { logf("objmodel: no user aircraft path"); return; }
    objmodel::Options opt = g_objOpt;
    opt.deferResolve = true;
    opt.cancel = &loader::cancel;
    loader::result = std::make_unique<objmodel::Model>();
    loader::started = nowSeconds();
    objmodel::Model* m = loader::result.get();
    const std::string acf = path;
    loader::thread = std::thread([m, acf, opt]() {
        m->load(acf, opt, loader::bgLog);
        loader::done = true;
    });
}

// Main thread, every frame: take over a finished background load.
static void pollAircraftLoad() {
    if (loader::readyAt > 0 && nowSeconds() - loader::readyAt > 40.0) {
        loader::readyAt = 0;
        std::string names;
        for (const std::string& n : g_model.unresolvedNames(25)) names += " " + n;
        logf("objmodel: after retries %d datarefs still unresolved (their parts stay static):%s", g_model.unresolvedCount(), names.c_str());
    }
    if (!loader::thread.joinable() || !loader::done) return;
    loader::thread.join();
    loader::flushLog();
    if (loader::result && !loader::cancel) {
        g_model = std::move(*loader::result);
        g_model.resolveAll();
        g_model.resetHistory();
        logf("objmodel: ready after %.1f s in the background, %d datarefs unresolved", nowSeconds() - loader::started,
             g_model.unresolvedCount());
        loader::readyAt = nowSeconds();
    }
    loader::result.reset();
    loader::done = false;
}

static void xform(const Mat4& m, double x, double y, double z, double out[4]) {
    for (int r = 0; r < 4; ++r) out[r] = m.at(r, 0) * x + m.at(r, 1) * y + m.at(r, 2) * z + m.at(r, 3);
}

// Spinning propellers (drawn by X-Plane itself from the .acf, not as OBJ animations): their disc
// changes every frame, so the effect accumulates history there instead of rejecting it.
// Writes up to MAX_PROPS blocks at payload index 'at'; returns the count.
static const double kPi = 3.14159265358979323846;
static int publishProps(int at) {
    static XPLMDataRef dXyz = nullptr, dArea = nullptr, dVert = nullptr, dSide = nullptr, dSpeed = nullptr, dNum = nullptr;
    static XPLMDataRef dCgY = nullptr, dCgZ = nullptr;
    static bool looked = false;
    if (!looked) {
        looked = true;
        dXyz = XPLMFindDataRef("sim/flightmodel/engine/POINT_XYZ");
        dArea = XPLMFindDataRef("sim/aircraft/prop/acf_discarea");
        dVert = XPLMFindDataRef("sim/aircraft/prop/acf_vertcant");
        dSide = XPLMFindDataRef("sim/aircraft/prop/acf_sidecant");
        dSpeed = XPLMFindDataRef("sim/flightmodel2/engines/prop_rotation_speed_rad_sec");
        dNum = XPLMFindDataRef("sim/aircraft/engine/acf_num_engines");
        dCgY = XPLMFindDataRef("sim/aircraft/weight/acf_cgY_original");  // feet
        dCgZ = XPLMFindDataRef("sim/aircraft/weight/acf_cgZ_original");
    }
    if (!dXyz || !dArea || !dSpeed || !dNum) return 0;
    const int num = std::min(XPLMGetDatai(dNum), 16);
    if (num <= 0) return 0;
    float xyz[48] = {}, area[16] = {}, vert[16] = {}, side[16] = {}, speed[16] = {};
    XPLMGetDatavf(dXyz, xyz, 0, 3 * num);
    XPLMGetDatavf(dArea, area, 0, num);
    XPLMGetDatavf(dSpeed, speed, 0, num);
    if (dVert) XPLMGetDatavf(dVert, vert, 0, num);
    if (dSide) XPLMGetDatavf(dSide, side, 0, num);
    // POINT_XYZ is measured from the .acf reference point, like the objects; the aircraft frame is
    // centred on the default CG (same shift as obj_cg_mode 1). Measured on the PA-18: without this
    // the disc sat 0.2 m too close to the eye.
    double cgY = 0.0, cgZ = 0.0;
    if (g_objOpt.cgMode == 1) {
        if (dCgY) cgY = XPLMGetDataf(dCgY) * 0.3048;
        if (dCgZ) cgZ = XPLMGetDataf(dCgZ) * 0.3048;
    }
    int n = 0;
    for (int e = 0; e < num && n < MAX_PROPS; ++e) {
        if (area[e] < 0.01f || std::fabs(speed[e]) < 1.0f) continue;  // no prop, or not turning
        const double v = vert[e] * kPi / 180.0, sd = side[e] * kPi / 180.0;
        float* b = g_payload + at + PROP_FLOATS * n;
        b[0] = xyz[3 * e]; b[1] = (float)(xyz[3 * e + 1] - cgY); b[2] = (float)(xyz[3 * e + 2] - cgZ);
        b[3] = (float)std::sqrt(area[e] / kPi);
        b[4] = (float)(std::sin(sd) * std::cos(v)); b[5] = (float)std::sin(v); b[6] = (float)(-std::cos(sd) * std::cos(v));
        b[7] = std::fabs(speed[e]) * 60.0f / (float)(2.0 * kPi);
        ++n;
    }
    return n;
}

// Picks the moving parts of this frame and writes their blocks into the payload.
// Returns the number of parts written.
static int publishParts(const Mat4& VP_acf, const Mat4& invVPa, int width, int height) {
    if (!g_partsEnabled || g_maxParts <= 0 || !g_model.loaded()) return 0;
    struct Cand { int i; double px; };
    std::vector<Cand> cands;
    std::vector<objmodel::Part>& parts = g_model.parts();
    for (int i = 0; i < (int)parts.size(); ++i) {
        const objmodel::Part& p = parts[i];
        if (!p.visible || !p.moved) continue;
        // screen motion of the box corners caused by the part's own animation
        const Mat4 Ac = mul(VP_acf, p.cur), Ap = mul(VP_acf, p.prev);
        double px = 0;
        bool behind = true, anyBehind = false;
        double sx0 = 1e9, sx1 = -1e9, sy0 = 1e9, sy1 = -1e9;  // screen bounds (ndc) of the box
        for (int c = 0; c < 8; ++c) {
            const double x = (c & 1) ? p.bmax[0] : p.bmin[0], y = (c & 2) ? p.bmax[1] : p.bmin[1], z = (c & 4) ? p.bmax[2] : p.bmin[2];
            double a[4], b[4];
            xform(Ac, x, y, z, a);
            xform(Ap, x, y, z, b);
            if (a[3] <= 0.05 || b[3] <= 0.05) { anyBehind = true; continue; }  // corner at / behind the eye
            behind = false;
            sx0 = std::min(sx0, a[0] / a[3]); sx1 = std::max(sx1, a[0] / a[3]);
            sy0 = std::min(sy0, a[1] / a[3]); sy1 = std::max(sy1, a[1] / a[3]);
            const double dx = (a[0] / a[3] - b[0] / b[3]) * 0.5 * width, dy = (a[1] / a[3] - b[1] / b[3]) * 0.5 * height;
            px = std::max(px, std::sqrt(dx * dx + dy * dy));
        }
        if (behind) continue;
        if (!anyBehind && (sx1 < -1.0 || sx0 > 1.0 || sy1 < -1.0 || sy0 > 1.0)) continue;  // off screen
        cands.push_back({i, px});
    }
    std::sort(cands.begin(), cands.end(), [](const Cand& a, const Cand& b) { return a.px > b.px; });
    const int n = std::min((int)cands.size(), g_maxParts);
    for (int k = 0; k < n; ++k) {
        const objmodel::Part& p = parts[cands[k].i];
        float* blk = &g_payload[HEADER_FLOATS + PART_FLOATS * k];
        Mat4 Ainv;
        if (!invert(p.cur, Ainv)) Ainv = Mat4::identity();
        const Mat4 B = mul(Ainv, invVPa);
        const Mat4 M = mul(mul(g_prevVP_acf, p.prev), B);
        for (int i = 0; i < 16; ++i) { blk[i] = (float)M.m[i]; blk[16 + i] = (float)B.m[i]; }
        const double pad = 0.005;
        for (int a = 0; a < 3; ++a) { blk[32 + a] = (float)(p.bmin[a] - pad); blk[35 + a] = (float)(p.bmax[a] + pad); }
        uint32_t flags = 0;
        if (cands[k].px > 64.0 || !p.prevVisible) flags |= 1;  // too fast / just appeared: no history
        blk[38] = (float)flags;
        blk[39] = (float)cands[k].px;
        for (int w = 0; w < objmodel::Part::GRID_WORDS; ++w) blk[40 + w] = (float)p.grid[w];
        blk[63] = (float)cands[k].i;  // part id (see "objmodel: part N" lines in the log)
    }
    if (g_verboseLog && n > 0 && (g_frame % 60) == 0)
        logf("parts: %d moving (%zu candidates), fastest %s %.2f px", n, cands.size(), parts[cands[0].i].label.c_str(), cands[0].px);
    return n;
}

static void perFrame() {
    const int width = XPLMGetDatai(dr_win_w), height = XPLMGetDatai(dr_win_h);
    if (width <= 0 || height <= 0) return;

    float pf[16], wf[16], af[16];
    XPLMGetDatavf(dr_proj3d, pf, 0, 16);
    XPLMGetDatavf(dr_world, wf, 0, 16);
    XPLMGetDatavf(dr_acfm, af, 0, 16);
    if (g_timingProbe) {
        // Does a flight loop (which runs before X-Plane renders) already see this frame's camera?
        static float prevW[16], prevA[16];
        static bool havePrev = false;
        static int n = 0;
        double dLoopW = 0, dPrevW = 0, dLoopA = 0, dPrevA = 0;
        for (int k = 0; k < 16; ++k) {
            dLoopW = std::max(dLoopW, (double)std::fabs(wf[k] - g_loopW[k]));
            dPrevW = std::max(dPrevW, (double)std::fabs(wf[k] - prevW[k]));
            dLoopA = std::max(dLoopA, (double)std::fabs(af[k] - g_loopA[k]));
            dPrevA = std::max(dPrevA, (double)std::fabs(af[k] - prevA[k]));
        }
        if (havePrev && g_haveLoopW && dPrevW > 1e-4 && (++n % 10) == 0 && n < 400)
            logf("timing probe: world_matrix 2D vs flightloop %.6f, vs previous 2D %.6f | acf_matrix vs loop %.6f vs prev %.6f | Modern3D calls %d",
                 dLoopW, dPrevW, dLoopA, dPrevA, g_probe3DCalls);
        std::memcpy(prevW, wf, sizeof(prevW));
        std::memcpy(prevA, af, sizeof(prevA));
        havePrev = true;
    }

    Mat4 P = fromFloats(pf);
    if (std::fabs(P.at(3, 2)) < 0.5 || std::fabs(P.at(0, 0)) < 1e-6) {  // no 3D frame yet (menus, loading)
        std::memset(g_payload, 0, sizeof(g_payload));
        g_payloadCount = HEADER_FLOATS;
        g_havePrev = false;
        return;
    }
    // Remove the frustum shift that is currently in the projection: that is our
    // jitter (plus the user's own base shift, which we keep).
    // The shift lives in column 2, rows 0/1 of an off-axis perspective matrix.
    // We only remove what differs from the base frame (measured on frames with
    // zero jitter); until then we assume the base shift is 0.
    static double baseShiftX = 0.0, baseShiftY = 0.0;
    static bool haveBase = false;
    const double shiftX = P.at(0, 2), shiftY = P.at(1, 2);
    // (not in VR: there projection_matrix_3d is an asymmetric eye projection, not the window's)
    if (effMode() == JM_OFF && !vrOn()) { baseShiftX = shiftX; baseShiftY = shiftY; haveBase = true; }
    Mat4 Punj = P;
    Punj.at(0, 2) = haveBase ? baseShiftX : 0.0;
    Punj.at(1, 2) = haveBase ? baseShiftY : 0.0;
    // Jitter expressed in NDC: ndc = clip/w with w = -z_eye; column-2 term
    // contributes  shift * z / (-z) = -shift.
    const double jitterNdcX = -(shiftX - Punj.at(0, 2));
    const double jitterNdcY = -(shiftY - Punj.at(1, 2));

    Mat4 V = g_viewFromDatarefs ? viewFromDatarefs() : fromFloats(wf);
    // Aircraft frame: X-Plane's own acf_matrix (= view * aircraft, as rendered).
    // Rebuilding it from local_x/y/z + psi/theta/phi is NOT good enough: those datarefs
    // can already hold the next flight-model step when we read them, which shows up as
    // 0.2-0.5 mm of fake cockpit motion per frame when the aircraft vibrates (engine on).
    Mat4 VP_world = mul(Punj, V);
    Mat4 VP_acf = g_acfFromDatarefs ? mul(VP_world, acfTransform()) : mul(Punj, fromFloats(af));

    Mat4 invV;
    double cam[3] = {0, 0, 0};
    if (invert(V, invV)) { cam[0] = invV.at(0, 3); cam[1] = invV.at(1, 3); cam[2] = invV.at(2, 3); }

    const int viewType = XPLMGetDatai(dr_view_type);
    const int external = XPLMGetDatai(dr_external);
    bool historyValid = g_havePrev;
    double camMove = 0;
    if (g_havePrev) {
        const double dx = cam[0] - g_prevCam[0], dy = cam[1] - g_prevCam[1], dz = cam[2] - g_prevCam[2];
        camMove = std::sqrt(dx * dx + dy * dy + dz * dz);
        if (camMove > 500.0) historyValid = false;            // origin shift / teleport
        if (viewType != g_prevViewType || external != g_prevExternal) historyValid = false;  // camera cut
    }

    Mat4 Mw = Mat4::identity(), Ma = Mat4::identity();
    Mat4 invVPw, invVPa;
    if (historyValid && invert(VP_world, invVPw) && invert(VP_acf, invVPa)) {
        Mw = mul(g_prevVP_world, invVPw);
        Ma = mul(g_prevVP_acf, invVPa);
    } else {
        historyValid = false;
    }

    // ---- payload
    if (g_modelWanted) { g_modelWanted = false; loadUserAircraft(); }
    pollAircraftLoad();
    const double tUpd0 = nowSeconds();
    g_model.update();
    static double updAcc = 0;
    static int updN = 0;
    updAcc += nowSeconds() - tUpd0;
    if (++updN == 600) {
        logf("timing: aircraft model update %.3f ms per frame (%zu parts)", updAcc / updN * 1000.0, g_model.parts().size());
        updAcc = 0;
        updN = 0;
    }

    std::memset(g_payload, 0, sizeof(g_payload));
    g_payload[0] = 3.0f;                                  // version
    g_payload[1] = (float)(g_frame & 0xFFFFFF);
    uint32_t flags = 0;
    if (effMode() != JM_OFF) flags |= 1;
    if (external) flags |= 2;
    if (XPLMGetDatai(dr_rev_y)) flags |= 4;
    if (XPLMGetDatai(dr_rev_z)) flags |= 8;
    if (historyValid) flags |= 16;
    if (effMode() == JM_SYNC_TEST) flags |= 32;
    if (XPLMGetDatai(dr_paused)) flags |= 64;
    g_payload[2] = (float)flags;
    g_payload[3] = (float)jitterNdcX;
    g_payload[4] = (float)jitterNdcY;
    for (int i = 0; i < 16; ++i) g_payload[5 + i] = (float)Mw.m[i];
    for (int i = 0; i < 16; ++i) g_payload[21 + i] = (float)Ma.m[i];
    g_payload[37] = (float)width;
    g_payload[38] = (float)height;
    g_payload[39] = (float)camMove;
    const int nParts = historyValid ? publishParts(VP_acf, invVPa, width, height) : 0;
    if (historyValid && g_model.hasBox()) {
        for (int a = 0; a < 3; ++a) {
            g_payload[42 + a] = (float)g_model.boxMin()[a];
            g_payload[45 + a] = (float)g_model.boxMax()[a];
        }
        for (int i = 0; i < 16; ++i) g_payload[48 + i] = (float)invVPa.m[i];
        static_assert(objmodel::Model::AG_WORDS <= 128, "aircraft grid does not fit the header");
        for (int w = 0; w < objmodel::Model::AG_WORDS; ++w) g_payload[64 + w] = (float)g_model.aircraftGrid()[w];
    } else {
        g_payload[42] = 1.0f; g_payload[45] = -1.0f;  // no box
    }
    g_payload[40] = (float)nParts;
    // Ground plane under the aircraft (terrain probe), in aircraft space. Lets the shader tell
    // runway from airframe right at the wheels. Default: "no ground" (d huge).
    g_payload[192] = g_payload[193] = g_payload[194] = 0.0f;
    g_payload[195] = 1e6f;
    if (historyValid) {
        if (!g_probe) g_probe = XPLMCreateProbe(xplm_ProbeY);
        XPLMProbeInfo_t pi{};
        pi.structSize = sizeof(pi);
        const double ax = XPLMGetDatad(dr_local_x), ay = XPLMGetDatad(dr_local_y), az = XPLMGetDatad(dr_local_z);
        Mat4 invV, invA, T, invT;
        if (XPLMProbeTerrainXYZ(g_probe, (float)ax, (float)ay, (float)az, &pi) == xplm_ProbeHitTerrain &&
            invert(V, invV) && invert(fromFloats(af), invA)) {
            invT = mul(invA, V);  // world -> aircraft  (acf_matrix = V * T)
            double p[3], n[3];
            for (int r = 0; r < 3; ++r) {
                p[r] = invT.at(r, 0) * pi.locationX + invT.at(r, 1) * pi.locationY + invT.at(r, 2) * pi.locationZ + invT.at(r, 3);
                n[r] = invT.at(r, 0) * pi.normalX + invT.at(r, 1) * pi.normalY + invT.at(r, 2) * pi.normalZ;
            }
            const double len = std::sqrt(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
            if (len > 1e-6) {
                for (int r = 0; r < 3; ++r) n[r] /= len;
                for (int r = 0; r < 3; ++r) g_payload[192 + r] = (float)n[r];
                g_payload[195] = (float)-(n[0] * p[0] + n[1] * p[1] + n[2] * p[2]);
            }
        }
    }
    // in-sim settings for the effect
    g_payload[196] = SETTINGS_MARKER;
    g_payload[197] = g_set.taa ? 1.0f : 0.0f;
    g_payload[198] = (float)g_set.quality;
    g_payload[199] = g_set.blendMin();
    g_payload[200] = g_set.blendMotion();
    g_payload[201] = g_set.clipGamma();
    g_payload[202] = g_set.sharpen();
    g_payload[203] = (float)g_set.method;  // 0 TAA, 1 DLAA (read by the add-on)
    g_payload[205] = vrOn() ? 1.0f : 0.0f;  // VR on (the window shows a mirror of one eye)
    g_payloadCount = HEADER_FLOATS + PART_FLOATS * nParts;
    const int nProps = publishProps(g_payloadCount);
    g_payload[204] = (float)nProps;
    g_payloadCount += PROP_FLOATS * nProps;
    g_payload[41] = (float)((g_payloadCount + floatsPerRow(width) - 1) / floatsPerRow(width));

    // ---- probe logging
    if (g_verboseLog && (g_frame <= 3 || (g_frame % 120) == 0) && g_logCount < 40) {
        ++g_logCount;
        logf("frame %u cycle %d win %dx%d mode %s ratioH %.6f ratioV %.6f revZ %d revY %d ext %d viewType %d",
             g_frame, XPLMGetCycleNumber(), width, height, kModeNames[g_mode],
             XPLMGetDataf(dr_ratio_h), XPLMGetDataf(dr_ratio_v),
             XPLMGetDatai(dr_rev_z), XPLMGetDatai(dr_rev_y), external, viewType);
        logMat("P(proj3d)", P);
        logMat("V(world_matrix)", fromFloats(wf));
        logMat("V(datarefs)", viewFromDatarefs());
        logMat("A(acf_matrix)", fromFloats(af));
        logMat("V*T(computed acf)", mul(fromFloats(wf), acfTransform()));
        logf("jitterNdc %.7f %.7f (px %.3f %.3f)  camMove %.4f m  historyValid %d",
             jitterNdcX, jitterNdcY, jitterNdcX * width * 0.5, jitterNdcY * height * 0.5, camMove, historyValid);
        logMat("M_world", Mw);
    }

    // ---- hand the payload to the add-on (direct path)
    if (!g_submit && nowSeconds() - g_submitLookup > 2.0) {
        g_submitLookup = nowSeconds();
        g_submit = (SubmitPayloadFn)xptExport("XPT_SubmitPayload");
        if (g_submit) logf("direct data path: found (%s)", GetModuleHandleA("XPTemporalRemote.addon64") ? "ReShade add-on" : "XPTLayer engine");
    }
    if (g_submit) g_submit(g_payload, g_payloadCount, g_frame);

    // ---- remember for next frame
    g_prevVP_world = VP_world;
    g_prevVP_acf = VP_acf;
    std::memcpy(g_prevCam, cam, sizeof(cam));
    g_prevViewType = viewType;
    g_prevExternal = external;
    g_havePrev = true;

    // ---- jitter for the NEXT frame (dataref is consumed when it is rendered)
    if (effMode() == JM_OFF) {
        restoreRatio();
    } else {
        // DLSS upscaling (X-Plane's "Rendering Resolution" below native): the 3D image is
        // smaller than the window, so the jitter must be one *render* pixel wide, and the
        // sequence longer (NVIDIA: 8 * (display / render)^2 phases).
        int jw = width, jh = height;
        g_phasesNow = g_phases;
        {
            typedef int (*RenderSizeFn)(int*, int*);
            static RenderSizeFn renderSize = nullptr;
            static double lookup = -1e9;
            if (!renderSize && nowSeconds() - lookup > 2.0) {
                lookup = nowSeconds();
                renderSize = (RenderSizeFn)xptExport("XPT_RenderSize");
            }
            int rw = 0, rh = 0;
            if (renderSize && renderSize(&rw, &rh) && rw > 0 && rh > 0 && rw < width) {
                jw = rw; jh = rh;
                const double ratio = (double)width / rw;
                g_phasesNow = std::min(64, std::max(g_phases, (int)std::ceil(8.0 * ratio * ratio)));
            }
        }
        double jx, jy;
        jitterFor(g_frame + 1, jx, jy);
        // Measured: the projection's shift term equals the ratio and moves the
        // image by -ratio in NDC, i.e. 1 unit = half the screen.
        g_lastWrittenH = g_baseRatioH - (float)(2.0 * jx / jw);
        g_lastWrittenV = g_baseRatioV - (float)(2.0 * jy / jh);
        XPLMSetDataf(dr_ratio_h, g_lastWrittenH);
        XPLMSetDataf(dr_ratio_v, g_lastWrittenV);
        g_wroteRatio = true;
    }
}

static double nowSeconds() {
    static LARGE_INTEGER freq = {};
    if (!freq.QuadPart) QueryPerformanceFrequency(&freq);
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return (double)t.QuadPart / (double)freq.QuadPart;
}

static void placeWindow() {
    int l, t, r, b;
    XPLMGetScreenBoundsGlobal(&l, &t, &r, &b);
    const int widthPx = XPLMGetDatai(dr_win_w);
    if (r > l && widthPx > 0) g_pixPerBoxel = (float)widthPx / (float)(r - l);
    const int rowsMax = (N_FLOATS_MAX + floatsPerRow(widthPx) - 1) / floatsPerRow(widthPx);
    const int w = r - l;
    const int h = (int)std::ceil(rowsMax * CELL / g_pixPerBoxel) + 1;
    int wl, wt, wr, wb;
    XPLMGetWindowGeometry(g_win, &wl, &wt, &wr, &wb);
    if (wl != l || wb != b || wr != l + w || wt != b + h) XPLMSetWindowGeometry(g_win, l, b + h, l + w, b);
}

static void windowDraw(XPLMWindowID id, void*) {
    // Called once per frame for our window. Do the per-frame work here so the
    // strip always carries the data of the frame it is drawn into.
    static double lastFrameTime = 0;
    const double t = nowSeconds();
    if (t - lastFrameTime > 0.0005) {
        lastFrameTime = t;
        ++g_frame;
        perFrame();
        if (g_frame == 5) {
            int l, tt, r, b;
            XPLMGetScreenBoundsGlobal(&l, &tt, &r, &b);
            logf("screen bounds (boxels) l=%d t=%d r=%d b=%d  window %dx%d px  px/boxel %.3f",
                 l, tt, r, b, XPLMGetDatai(dr_win_w), XPLMGetDatai(dr_win_h), g_pixPerBoxel);
        }
    }
    if (g_publish == 2 || (g_publish == 1 && !g_submit && GetModuleHandleA("ReShade64.dll"))) {
        int l, t2, r, b;
        XPLMGetWindowGeometry(id, &l, &t2, &r, &b);
        while (glGetError() != GL_NO_ERROR) {}
        drawStrip(l, b);
    }
}

static float testMotionLoop(float, float, int, void*) {
    if (!g_testMotion) return -1.0f;
    const double t = XPLMGetElapsedTime() - g_testMotionStart;
    const double k = 2.0 * 3.14159265358979323846;
    XPLMSetDatai(dr_ovr_joy, 1);
    XPLMSetDataf(dr_yoke_pitch, (float)(0.8 * std::sin(k * t / 3.0)));
    XPLMSetDataf(dr_yoke_roll, (float)(0.56 * std::cos(k * t / 3.9)));
    // throttle stays low and the parking brake is set, so the aircraft does not start rolling
    XPLMSetDataf(dr_throttle_all, (float)(0.15 + 0.15 * std::sin(k * t / 5.1)));
    XPLMSetDataf(dr_parking_brake, 1.0f);
    return -1.0f;
}

static void setTestMotion(bool on) {
    g_testMotion = on;
    g_testMotionStart = XPLMGetElapsedTime();
    if (!on) {
        XPLMSetDataf(dr_yoke_pitch, 0);
        XPLMSetDataf(dr_yoke_roll, 0);
        XPLMSetDataf(dr_throttle_all, 0);
        XPLMSetDatai(dr_ovr_joy, 0);
    }
    logf("test motion -> %d", on);
}

// DLSS: let X-Plane's "Rendering Resolution" go below 720p (it clamps there by default, so on a
// 1080p screen its 59% and 50% steps would both give 1280x720). Only ever lowers the render
// size, which X-Plane tolerates until its next buffer rebuild; raising it live would crash it.
// X-Plane's art-control datarefs appear only after the plugins are enabled, so retry per frame.
static bool g_unclampDone = false;
static bool dlssWanted();
static void unclampFsr() {
    if (g_unclampDone) return;
    if (!dlssWanted() || !GetPrivateProfileIntA("xptemporal", "fsr_unclamp", 1, g_iniPath.c_str())) { g_unclampDone = true; return; }
    XPLMDataRef cl = XPLMFindDataRef("sim/private/controls/fsr/clamp_size");
    if (!cl) return;
    g_unclampDone = true;
    if (XPLMGetDataf(cl) != 0.0f) {
        XPLMSetDataf(cl, 0.0f);
        logf("DLSS: X-Plane's 720p minimum render size switched off (fsr/clamp_size 0)");
    }
}

// DLSS render resolution, switched LIVE ("dynamic resolution").
// X-Plane's "Rendering Resolution" = art controls fsr/enable, fsr/quality, fsr/lod_bias
// (Resources/settings.txt, preference renopt_FSR_04). What crashes: X-Plane sizes its render
// buffers only when it rebuilds them (start, window resize). A live fsr change moves its 3D
// viewport at once; a viewport BIGGER than the buffers asserts "Viewport outside of render area!".
// So: X-Plane starts at full resolution (preference 0, full-size buffers), and the plugin then
// lowers / raises the level live. X-Plane draws the 3D image into the top-left corner of its
// buffers and our layer / add-on lets DLSS upscale from that corner. The viewport never exceeds
// the buffers, so every switch is safe. Guard: if X-Plane rebuilt its buffers small (window resized
// while reduced, its own Graphics screen, VR switch), no live change is made: restart instead.
// Plugins may not write fsr/enable ("not supported"); that one goes through X-Plane's Web API on a
// worker thread (WebApi.cpp). If the Web API fails, the old way is used: preference at next start.
static XPLMDataRef dr_fsrEnable = nullptr, dr_fsrQuality = nullptr, dr_fsrLod = nullptr, dr_vrOn = nullptr;
static int g_appliedLevel = -1;   // level X-Plane renders with now (art controls)
static bool g_liveTouched = false; // we changed the level live this session
static bool g_resBlocked = false;  // wanted level cannot be applied live (restart needed)
static bool g_webFailed = false;   // the Web API write failed this session
static int g_webLevel = -1;        // level whose enable value was sent to the Web API
static double g_webSentAt = 0;
static const float kFsrFactor[5] = {1.0f, 1.3f, 1.5f, 1.7f, 2.0f};  // window / render size (verified 1920x1080)
static const float kFsrQuality[5] = {3, 3, 2, 1, 0};
static const float kFsrLod[5] = {0, -0.38f, -0.58f, -0.79f, -1.0f};
static std::string prefsPath() {
    char sys[1024];
    XPLMGetSystemPath(sys);
    return std::string(sys) + "Output/preferences/X-Plane.prf";
}
// level from the art controls: enable 0 = native (0); quality 3..0 = levels 1..4
static int fsrLevelNow() {
    if (!dr_fsrEnable) {
        dr_fsrEnable = XPLMFindDataRef("sim/private/controls/fsr/enable");
        dr_fsrQuality = XPLMFindDataRef("sim/private/controls/fsr/quality");
        dr_fsrLod = XPLMFindDataRef("sim/private/controls/fsr/lod_bias");
        dr_vrOn = XPLMFindDataRef("sim/graphics/VR/enabled");
        if (!dr_fsrEnable || !dr_fsrQuality || !dr_fsrLod) { dr_fsrEnable = nullptr; return -1; }
    }
    if (XPLMGetDataf(dr_fsrEnable) < 0.5f) return 0;
    return std::clamp(4 - (int)std::lround(XPLMGetDataf(dr_fsrQuality)), 1, 4);
}
// DLSS can't run on this machine (no RTX / no NGX extensions on X-Plane's device, or DLSS failed
// in an earlier session: ini [render_res] dlss_unavailable=1). Then X-Plane's own Rendering
// Resolution and its 720p clamp are left completely alone, even with Method = DLSS.
static bool g_dlssUnavailable = false;
static void checkDlssAtStart() {
    int cap = -2;
    if (HMODULE h = GetModuleHandleA("XPTLayer.dll")) {
        typedef int (*CapFn)();
        if (CapFn f = (CapFn)GetProcAddress(h, "XPT_NgxCapable")) cap = f();
    }
    const bool before = GetPrivateProfileIntA("render_res", "dlss_unavailable", 0, g_iniPath.c_str()) != 0;
    g_dlssUnavailable = before || cap == 0 || cap == -2;  // -2: our layer is not loaded at all
    logf("DLSS at start: layer %s, earlier failure %d -> %s", cap == -2 ? "not loaded" : cap == -1 ? "no device yet" : cap ? "NGX extensions on" : "no NGX extensions",
         before, g_dlssUnavailable ? "X-Plane's resolution settings left alone" : "may manage the render resolution");
}
static void noteDlssState(int state) {  // -1 failed, 1 running
    const bool flagged = GetPrivateProfileIntA("render_res", "dlss_unavailable", 0, g_iniPath.c_str()) != 0;
    if (state == -1 && !flagged) {
        WritePrivateProfileStringA("render_res", "dlss_unavailable", "1", g_iniPath.c_str());
        logf("DLSS failed to start - from the next start X-Plane's own render resolution is left alone");
    } else if (state == 1 && flagged) {
        WritePrivateProfileStringA("render_res", "dlss_unavailable", "0", g_iniPath.c_str());
        logf("DLSS runs again - render resolution managed from the next start");
    }
}
static bool dlssWanted() { return g_set.taa && g_set.method == 1 && !g_dlssUnavailable; }
static bool restartMode() { return GetPrivateProfileIntA("render_res", "restart_mode", 0, g_iniPath.c_str()) != 0; }
// [render_res] owned = we changed X-Plane's preference; original = the level it had before (cached)
static int g_resOwned = -1, g_resOriginal = 0;
static void loadResOwnership() {
    if (g_resOwned >= 0) return;
    g_resOwned = GetPrivateProfileIntA("render_res", "owned", 0, g_iniPath.c_str()) != 0;
    g_resOriginal = std::clamp((int)GetPrivateProfileIntA("render_res", "original", 0, g_iniPath.c_str()), 0, 4);
}
static void setResOwnership(bool owned, int original) {
    char b[8];
    g_resOwned = owned;
    WritePrivateProfileStringA("render_res", "owned", owned ? "1" : "0", g_iniPath.c_str());
    if (original >= 0) {
        g_resOriginal = original;
        snprintf(b, sizeof(b), "%d", original);
        WritePrivateProfileStringA("render_res", "original", b, g_iniPath.c_str());
    }
}
// preference level the next start should use: full-size buffers for DLSS (levels switched live),
// the chosen level in restart mode, else the user's own level back
static int g_startRestartMode = 0;
static int wantedPrefLevel(int current) {
    if (dlssWanted()) return g_startRestartMode ? g_set.resolution : 0;
    loadResOwnership();
    return g_resOwned ? g_resOriginal : current;
}
// Read / replace the "renopt_FSR_04 N" line of X-Plane.prf (not vr_renopt_FSR_04).
static int prefFsrLevel(const std::string& text, size_t* pos, size_t* len) {
    const std::string key = "renopt_FSR_04 ";
    for (size_t at = text.find(key); at != std::string::npos; at = text.find(key, at + 1)) {
        if (at > 0 && text[at - 1] != '\n') continue;
        size_t e = text.find_first_of("\r\n", at);
        if (e == std::string::npos) e = text.size();
        if (pos) *pos = at;
        if (len) *len = e - at;
        return std::clamp(atoi(text.c_str() + at + key.size()), 0, 4);
    }
    return -1;
}
static void applyResolutionAtStart() {
    if (!GetPrivateProfileIntA("xptemporal", "set_render_res", 1, g_iniPath.c_str())) return;
    const std::string path = prefsPath();
    std::string text;
    if (FILE* f = fopen(path.c_str(), "rb")) {
        char buf[65536];
        size_t n;
        while ((n = fread(buf, 1, sizeof(buf), f)) > 0) text.append(buf, n);
        fclose(f);
    }
    size_t pos = 0, len = 0;
    const int cur = prefFsrLevel(text, &pos, &len);
    if (cur < 0) { logf("render res: renopt_FSR_04 not found in %s - left alone", path.c_str()); return; }
    g_startRestartMode = restartMode();
    // restart_mode stays set until a later session sees the Web API answer (renderResTick probe)
    const int want = wantedPrefLevel(cur);
    loadResOwnership();
    logf("render res: X-Plane preference level %d, start with %d (DLSS %d, chosen %d, restart mode %d, owned %d, original %d)", cur, want,
         dlssWanted(), g_set.resolution, g_startRestartMode, g_resOwned, g_resOriginal);
    if (want == cur) {
        if (!dlssWanted() && g_resOwned) setResOwnership(false, -1);
        return;
    }
    if (dlssWanted() && !g_resOwned) setResOwnership(true, cur);
    if (!dlssWanted()) setResOwnership(false, -1);
    text.replace(pos, len, "renopt_FSR_04 " + std::to_string(want));
    const std::string tmp = path + ".xpt_tmp";
    FILE* o = fopen(tmp.c_str(), "wb");
    if (!o) { logf("render res: cannot write %s", tmp.c_str()); return; }
    const bool ok = fwrite(text.data(), 1, text.size(), o) == text.size();
    fclose(o);
    if (ok && MoveFileExA(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING))
        logf("render res: X-Plane preference renopt_FSR_04 %d -> %d", cur, want);
    else {
        DeleteFileA(tmp.c_str());
        logf("render res: could not replace %s", path.c_str());
    }
}
// VR render resolution: X-Plane's "vr_renopt_FSR_04 N" line, same levels as the desktop one.
// The window's VR row stores the choice in [settings] vr_resolution; it is written into X-Plane.prf
// here, before X-Plane reads its preferences, so it applies from this start on (no live switch in VR:
// the desktop live path's buffer guarantees are not verified there).
static int g_vrStartLevel = -1;  // the VR level X-Plane runs with this session (-1 unknown)
static void applyVrResolutionAtStart() {
    const std::string path = prefsPath();
    std::string text;
    if (FILE* f = fopen(path.c_str(), "rb")) {
        char buf[65536];
        size_t n;
        while ((n = fread(buf, 1, sizeof(buf), f)) > 0) text.append(buf, n);
        fclose(f);
    }
    const std::string key = "vr_renopt_FSR_04 ";
    size_t at = text.find(key);
    while (at != std::string::npos && at > 0 && text[at - 1] != '\n') at = text.find(key, at + 1);
    if (at == std::string::npos) { logf("vr res: vr_renopt_FSR_04 not found in %s - left alone", path.c_str()); return; }
    size_t e = text.find_first_of("\r\n", at);
    if (e == std::string::npos) e = text.size();
    const int cur = std::clamp(atoi(text.c_str() + at + key.size()), 0, 4);
    g_vrStartLevel = cur;
    const int want = g_set.vrResolution;
    logf("vr res: X-Plane VR preference level %d, chosen %d", cur, want);
    if (want < 0) return;
    // a choice is applied once; afterwards X-Plane's own value counts again (no fight with its
    // Graphics screen), and the window shows the level X-Plane runs with
    g_set.vrResolution = -1;
    WritePrivateProfileStringA("settings", "vr_resolution", "-1", g_iniPath.c_str());
    if (want == cur) return;
    if (!GetPrivateProfileIntA("xptemporal", "set_render_res", 1, g_iniPath.c_str())) return;
    text.replace(at, e - at, key + std::to_string(want));
    const std::string tmp = path + ".xpt_tmp";
    FILE* o = fopen(tmp.c_str(), "wb");
    if (!o) { logf("vr res: cannot write %s", tmp.c_str()); return; }
    const bool ok = fwrite(text.data(), 1, text.size(), o) == text.size();
    fclose(o);
    if (ok && MoveFileExA(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        g_vrStartLevel = want;
        logf("vr res: X-Plane preference vr_renopt_FSR_04 %d -> %d", cur, want);
    } else {
        DeleteFileA(tmp.c_str());
        logf("vr res: could not replace %s", path.c_str());
    }
}
static int vrOnInt() { return vrOn() ? 1 : 0; }
static int vrStartLevel() { return g_vrStartLevel; }

typedef int (*BufferInfoFn)(int*, int*, int*, int*, int*);
static BufferInfoFn g_bufferInfo = nullptr;
typedef int (*DlaaStateFn2)();
static DlaaStateFn2 g_dlaaStateFn = nullptr;
// Twice a second (and after every settings change): bring X-Plane's level to the wanted one, live.
static void renderResTick() {
    const int now = fsrLevelNow();
    if (now < 0) return;
    if (g_appliedLevel != now) {
        if (g_appliedLevel >= 0) logf("render res: X-Plane now renders at level %d", now);
        g_appliedLevel = now;
    }
    g_resBlocked = false;
    if (!GetPrivateProfileIntA("xptemporal", "set_render_res", 1, g_iniPath.c_str())) return;
    if (dr_vrOn && XPLMGetDatai(dr_vrOn)) return;  // VR has its own level (vr_renopt_FSR_04): not touched yet
    // Restart mode (the Web API failed in an earlier session): check once whether it answers now by
    // writing fsr/enable's current value (no change). If it does, the next start switches live again.
    static int probe = 0;  // 0 not yet, 1 sent, 2 done
    if (g_startRestartMode && probe == 0 && webapi::state() == 0) {
        webapi::setDataref("sim/private/controls/fsr/enable", XPLMGetDataf(dr_fsrEnable) > 0.5f ? 1.0 : 0.0);
        probe = 1;
    } else if (probe == 1 && webapi::state() != 1) {
        probe = 2;
        if (webapi::state() == 2) {
            WritePrivateProfileStringA("render_res", "restart_mode", "0", g_iniPath.c_str());
            logf("render res: X-Plane's Web API answers again - live switching from the next start");
        } else
            logf("render res: X-Plane's Web API still not reachable (%s) - resolution changes keep applying on the next start", webapi::lastError().c_str());
    }
    if (!g_dlaaStateFn) g_dlaaStateFn = (DlaaStateFn2)xptExport("XPT_DlaaState");
    const int dlssState = g_dlaaStateFn ? g_dlaaStateFn() : 0;
    const bool dlssBroken = dlssState == -1;
    if (g_set.taa && g_set.method == 1 && (dlssState == -1 || dlssState == 1)) noteDlssState(dlssState);
    int want;
    if (dlssWanted() && !dlssBroken) want = g_set.resolution;
    else if (g_liveTouched) want = 0;  // DLSS off / unavailable: back to full resolution (safe)
    else return;                       // X-Plane's own setting: not ours
    if (want == now) return;
    if (g_startRestartMode || g_webFailed) { g_resBlocked = true; return; }
    if (!g_bufferInfo) g_bufferInfo = (BufferInfoFn)xptExport("XPT_BufferInfo");
    int bw = 0, bh = 0, ww = 0, wh = 0, small = 0;
    if (!g_bufferInfo || !g_bufferInfo(&bw, &bh, &ww, &wh, &small) || bw <= 0 || ww <= 0) { g_resBlocked = true; return; }
    // the new 3D viewport must fit X-Plane's current buffers (else: the crash described above)
    const int tw = want == 0 ? ww : (int)std::floor(ww / kFsrFactor[want]);
    const int th = want == 0 ? wh : (int)std::floor(wh / kFsrFactor[want]);
    if (small || tw > bw || th > bh) {
        static int told = 0;
        if (told++ < 5) logf("render res: level %d (%dx%d) does not fit X-Plane's buffers %dx%d%s - needs a restart", want, tw, th, bw, bh,
                             small ? " (X-Plane rebuilt them small)" : "");
        g_resBlocked = true;
        return;
    }
    const int web = webapi::state();
    if (web == 1) return;  // a Web API write is still on its way
    // sent and accepted, but X-Plane still has the old value after 3 s (or reset it): send again
    if (web == 2 && g_webLevel >= 0 && nowSeconds() - g_webSentAt > 3.0) g_webLevel = -1;
    if (web == -1 && g_webLevel >= 0) {
        g_webFailed = true;
        WritePrivateProfileStringA("render_res", "restart_mode", "1", g_iniPath.c_str());
        if (XPLMGetDataf(dr_fsrEnable) < 0.5f) {  // still at full size: undo the quality / LOD bias set for the new level
            XPLMSetDataf(dr_fsrQuality, kFsrQuality[0]);
            XPLMSetDataf(dr_fsrLod, kFsrLod[0]);
        }
        logf("render res: X-Plane's Web API write failed (%s) - resolution changes now apply on the next start", webapi::lastError().c_str());
        g_resBlocked = true;
        return;
    }
    if (want > 0) {
        XPLMSetDataf(dr_fsrQuality, kFsrQuality[want]);
        XPLMSetDataf(dr_fsrLod, kFsrLod[want]);
    }
    const bool enable = want > 0;
    if ((XPLMGetDataf(dr_fsrEnable) > 0.5f) != enable && g_webLevel != want) {
        webapi::setDataref("sim/private/controls/fsr/enable", enable ? 1.0 : 0.0);  // plugins may not write this one
        g_webLevel = want;
        g_webSentAt = nowSeconds();
    }
    if (!g_liveTouched || fsrLevelNow() != now) logf("render res: live switch %d -> %d (%dx%d in buffers %dx%d)", now, want, tw, th, bw, bh);
    g_liveTouched = true;
}

static int resolutionPending() { return g_resBlocked ? 1 : 0; }

static float flightLoop(float, float, int, void*) {
    renderResTick();
    unclampFsr();
    if (g_win) placeWindow();
    if (g_setDirty && nowSeconds() - g_setChanged > 1.0) saveSettings();
    settingsui::updateStatus();
    return 0.5f;  // re-check twice a second (screen size / UI scale changes)
}

static int winMouse(XPLMWindowID, int, int, XPLMMouseStatus, void*) { return 0; }
static void winKey(XPLMWindowID, char, XPLMKeyFlags, char, void*, int) {}
static XPLMCursorStatus winCursor(XPLMWindowID, int, int, void*) { return xplm_CursorDefault; }
static int winWheel(XPLMWindowID, int, int, int, int, void*) { return 0; }

// ---------------------------------------------------------------- UI
static void updateMenu() {
    if (g_menu && g_menuItemToggle >= 0)
        XPLMCheckMenuItem(g_menu, g_menuItemToggle, g_set.taa ? xplm_Menu_Checked : xplm_Menu_Unchecked);
}

// Switch the jitter (test mode and/or the user's TAA switch) and keep the frustum ratio clean.
static void changeModes(int mode, bool taa) {
    const int before = effMode();
    g_mode = mode;
    g_set.taa = taa;
    const int after = effMode();
    if (after == JM_OFF && before != JM_OFF) restoreRatio();
    if (after != JM_OFF && before == JM_OFF) captureBaseRatio();
    if (after != before) g_havePrev = false;
}

// Test jitter mode (menu test items, xptemporal/toggle_jitter).
static void setMode(int m) {
    changeModes(m, g_set.taa);
    saveMode();
    updateMenu();
    logf("mode -> %s", kModeNames[g_mode]);
}

// The user's settings changed (window, command, menu): apply them now, save soon.
static void settingsChanged() {
    g_unclampDone = false;  // method may have changed to DLSS
    changeModes(g_mode, g_set.taa);
    const int ph = GetPrivateProfileIntA("xptemporal", "phases_override", 0, g_iniPath.c_str());
    g_phases = ph > 0 ? std::min(ph, 64) : g_set.jitterPhases();
    g_setDirty = true;
    g_setChanged = nowSeconds();
    renderResTick();  // resolution / method: switch live now
    updateMenu();
    settingsui::refresh();
    logf("settings -> taa=%d quality=%d (phases %d) sharpness=%d stability=%d anti_ghosting=%d",
         g_set.taa, g_set.quality, g_phases, g_set.sharpness, g_set.stability, g_set.antiGhost);
}

static void setTaa(bool on) {
    g_set.taa = on;
    settingsChanged();
}

static const char* settingsStatus() {
    static char buf[160];
    typedef int (*DlaaStateFn)();
    static DlaaStateFn dlaaState = nullptr;
    if (!dlaaState) {
        dlaaState = (DlaaStateFn)xptExport("XPT_DlaaState");
    }
    const int ds = dlaaState ? dlaaState() : -2;
    typedef int (*DlssInfoFn)(int*, int*, int*, int*);
    static DlssInfoFn dlssInfo = nullptr;
    if (!dlssInfo) {
        dlssInfo = (DlssInfoFn)xptExport("XPT_DlssInfo");
    }
    int iw = 0, ih = 0, ow = 0, oh = 0;
    if (vrOn()) {
        typedef int (*VrStateFn)(int*, int*, int*, int*);
        static VrStateFn vrState = nullptr;
        if (!vrState) vrState = (VrStateFn)xptExport("XPT_VrState");
        if (!vrState) {
            // the layer's XPT_* functions are found only once its engine resolved a desktop frame
            if (HMODULE h = GetModuleHandleA("XPTLayer.dll")) vrState = (VrStateFn)GetProcAddress(h, "XPT_VrState");
        }
        const int vs = vrState ? vrState(&iw, &ih, &ow, &oh) : 0;
        if (vs == 2)
            snprintf(buf, sizeof(buf), "VR: DLSS running in the headset, %dx%d -> %dx%d per eye.", iw, ih, ow, oh);
        else if (vs == -1)
            snprintf(buf, sizeof(buf), "VR: DLSS not available in the headset (see XPTemporal\\logs\\log.txt).");
        else
            snprintf(buf, sizeof(buf), "VR: headset shows X-Plane's own image (XPTemporal VR DLSS off).");
        return buf;
    }
    const bool info = dlssInfo && dlssInfo(&iw, &ih, &ow, &oh) && iw > 0 && ow > 0;
    if (g_submit && g_set.method == 1 && g_set.taa && ds == 1 && info && iw < ow)
        snprintf(buf, sizeof(buf), "Status: DLSS upscaling %dx%d -> %dx%d (%d%%).", iw, ih, ow, oh, (int)(100.0 * iw / ow + 0.5));
    else if (g_submit && g_set.method == 1 && g_set.taa)
        snprintf(buf, sizeof(buf), "Status: %s", ds == 1 ? "DLAA running (NVIDIA DLSS at native resolution)."
                                               : ds == -1 ? "DLSS not available here - using TAA (see XPTemporal\\logs\\log.txt)."
                                                          : "DLSS starting...");
    else if (g_submit)
        snprintf(buf, sizeof(buf), "Status: TAA running.");
    else
        snprintf(buf, sizeof(buf), "Status: XPTemporal layer not active - run Install.cmd, then restart X-Plane.");
    return buf;
}

static void menuHandler(void*, void* item);

static int commandHandler(XPLMCommandRef cmd, XPLMCommandPhase phase, void*) {
    if (phase != xplm_CommandBegin) return 0;
    if (cmd == cmd_toggle) setTaa(!g_set.taa);
    else if (cmd == cmd_toggle_jitter) setMode(g_mode == JM_OFF ? JM_TAA : JM_OFF);
    else if (cmd == cmd_settings) settingsui::toggle();
    else if (cmd == cmd_cycle) setMode((g_mode + 1) % 4);
    else if (cmd == cmd_log) { g_logCount = 0; g_verboseLog = true; }
    else if (cmd == cmd_test_motion) setTestMotion(!g_testMotion);
    else if (cmd == cmd_toggle_parts) menuHandler(nullptr, (void*)6);
    else if (cmd == cmd_reload_parts) {
        // re-read the ini; switch the jitter from the old to the new state cleanly
        const int oldMode = g_mode;
        const bool oldTaa = g_set.taa;
        loadIni();
        const int newMode = g_mode;
        const bool newTaa = g_set.taa;
        g_mode = oldMode;
        g_set.taa = oldTaa;
        changeModes(newMode, newTaa);
        updateMenu();
        settingsui::refresh();
        g_modelWanted = true;
    }
    return 0;
}

static void menuHandler(void*, void* item) {
    const intptr_t i = (intptr_t)item;
    if (i == 1) setTaa(!g_set.taa);
    else if (i == 8) settingsui::toggle();
    else if (i == 9) setMode(JM_TAA);
    else if (i == 2) setMode(JM_TEST_BIG);
    else if (i == 3) setMode(JM_SYNC_TEST);
    else if (i == 4) { g_logCount = 0; g_verboseLog = true; }
    else if (i == 5) setMode(JM_OFF);
    else if (i == 6) {
        g_partsEnabled = !g_partsEnabled;
        XPLMCheckMenuItem(g_menu, g_menuItemParts, g_partsEnabled ? xplm_Menu_Checked : xplm_Menu_Unchecked);
        logf("moving parts -> %d", g_partsEnabled);
    } else if (i == 7) g_modelWanted = true;
}

// ---------------------------------------------------------------- XPLM entry points
PLUGIN_API int XPluginStart(char* name, char* sig, char* desc) {
    std::strcpy(name, "XPTemporal");
    std::strcpy(sig, "xptemporal.taa");
    std::strcpy(desc, "Jitter + camera reprojection data for the XPTemporal ReShade TAA effect.");

    dr_proj3d = XPLMFindDataRef("sim/graphics/view/projection_matrix_3d");
    dr_world = XPLMFindDataRef("sim/graphics/view/world_matrix");
    dr_acfm = XPLMFindDataRef("sim/graphics/view/acf_matrix");
    dr_ratio_h = XPLMFindDataRef("sim/graphics/view/field_of_view_horizontal_ratio");
    dr_ratio_v = XPLMFindDataRef("sim/graphics/view/field_of_view_vertical_ratio");
    dr_win_w = XPLMFindDataRef("sim/graphics/view/window_width");
    dr_win_h = XPLMFindDataRef("sim/graphics/view/window_height");
    dr_external = XPLMFindDataRef("sim/graphics/view/view_is_external");
    dr_view_type = XPLMFindDataRef("sim/graphics/view/view_type");
    dr_view_x = XPLMFindDataRef("sim/graphics/view/view_x");
    dr_view_y = XPLMFindDataRef("sim/graphics/view/view_y");
    dr_view_z = XPLMFindDataRef("sim/graphics/view/view_z");
    dr_view_pitch = XPLMFindDataRef("sim/graphics/view/view_pitch");
    dr_view_roll = XPLMFindDataRef("sim/graphics/view/view_roll");
    dr_view_heading = XPLMFindDataRef("sim/graphics/view/view_heading");
    dr_local_x = XPLMFindDataRef("sim/flightmodel/position/local_x");
    dr_local_y = XPLMFindDataRef("sim/flightmodel/position/local_y");
    dr_local_z = XPLMFindDataRef("sim/flightmodel/position/local_z");
    dr_psi = XPLMFindDataRef("sim/flightmodel/position/psi");
    dr_theta = XPLMFindDataRef("sim/flightmodel/position/theta");
    dr_phi = XPLMFindDataRef("sim/flightmodel/position/phi");
    dr_rev_z = XPLMFindDataRef("sim/graphics/view/is_reverse_float_z");
    dr_rev_y = XPLMFindDataRef("sim/graphics/view/is_reverse_y");
    dr_paused = XPLMFindDataRef("sim/time/paused");
    dr_ovr_joy = XPLMFindDataRef("sim/operation/override/override_joystick");
    dr_yoke_pitch = XPLMFindDataRef("sim/cockpit2/controls/yoke_pitch_ratio");
    dr_yoke_roll = XPLMFindDataRef("sim/cockpit2/controls/yoke_roll_ratio");
    dr_throttle_all = XPLMFindDataRef("sim/cockpit2/engine/actuators/throttle_ratio_all");
    dr_parking_brake = XPLMFindDataRef("sim/cockpit2/controls/parking_brake_ratio");

    loadIni();
    checkDlssAtStart();
    applyResolutionAtStart();  // before X-Plane reads its graphics preferences
    applyVrResolutionAtStart();

    cmd_toggle = XPLMCreateCommand("xptemporal/toggle", "XPTemporal: anti-aliasing on/off");
    cmd_toggle_jitter = XPLMCreateCommand("xptemporal/toggle_jitter", "XPTemporal: test - jitter on/off (TAA stays on)");
    cmd_settings = XPLMCreateCommand("xptemporal/settings", "XPTemporal: show/hide the settings window");
    XPLMRegisterCommandHandler(cmd_toggle_jitter, commandHandler, 1, nullptr);
    XPLMRegisterCommandHandler(cmd_settings, commandHandler, 1, nullptr);
    cmd_cycle = XPLMCreateCommand("xptemporal/cycle_mode", "XPTemporal: cycle jitter mode (off/taa/test_big/sync_test)");
    cmd_log = XPLMCreateCommand("xptemporal/probe_log", "XPTemporal: write camera matrices to Log.txt");
    XPLMRegisterCommandHandler(cmd_toggle, commandHandler, 1, nullptr);
    XPLMRegisterCommandHandler(cmd_cycle, commandHandler, 1, nullptr);
    XPLMRegisterCommandHandler(cmd_log, commandHandler, 1, nullptr);
    cmd_test_motion = XPLMCreateCommand("xptemporal/test_motion", "XPTemporal: test - sweep stick and throttle on/off");
    XPLMRegisterCommandHandler(cmd_test_motion, commandHandler, 1, nullptr);
    cmd_toggle_parts = XPLMCreateCommand("xptemporal/toggle_parts", "XPTemporal: motion vectors for moving cockpit parts on/off");
    XPLMRegisterCommandHandler(cmd_toggle_parts, commandHandler, 1, nullptr);
    cmd_reload_parts = XPLMCreateCommand("xptemporal/reload_parts", "XPTemporal: re-read XPTemporal.ini and reload the aircraft's moving parts");
    XPLMRegisterCommandHandler(cmd_reload_parts, commandHandler, 1, nullptr);

    int pluginsIdx = XPLMAppendMenuItem(XPLMFindPluginsMenu(), "XPTemporal", nullptr, 0);
    g_menu = XPLMCreateMenu("XPTemporal", XPLMFindPluginsMenu(), pluginsIdx, menuHandler, nullptr);
    XPLMAppendMenuItem(g_menu, "Settings...", (void*)8, 0);
    g_menuItemToggle = XPLMAppendMenuItem(g_menu, "Anti-aliasing on", (void*)1, 0);
    XPLMAppendMenuSeparator(g_menu);
    // Test items only with [xptemporal] dev_menu=1 in XPTemporal.ini (they deliberately shake the image).
    if (GetPrivateProfileIntA("xptemporal", "dev_menu", 0, g_iniPath.c_str()) != 0) {
        XPLMAppendMenuItem(g_menu, "Test: big 40px frustum shift", (void*)2, 0);
        XPLMAppendMenuItem(g_menu, "Test: sync (alternating 2px jitter)", (void*)3, 0);
        XPLMAppendMenuItem(g_menu, "Test: jitter off (TAA stays on)", (void*)5, 0);
        XPLMAppendMenuItem(g_menu, "Test: normal jitter", (void*)9, 0);
        XPLMAppendMenuItem(g_menu, "Write probe log", (void*)4, 0);
        XPLMAppendMenuSeparator(g_menu);
    }
    g_menuItemParts = XPLMAppendMenuItem(g_menu, "Motion vectors for moving cockpit parts", (void*)6, 0);
    XPLMCheckMenuItem(g_menu, g_menuItemParts, g_partsEnabled ? xplm_Menu_Checked : xplm_Menu_Unchecked);
    XPLMAppendMenuItem(g_menu, "Reload aircraft parts", (void*)7, 0);
    updateMenu();
    settingsui::init(&g_set, settingsChanged, settingsStatus, resolutionPending);
    settingsui::setVr(vrOnInt, vrStartLevel);
    return 1;
}

static void captureBaseRatio() {
    g_baseRatioH = XPLMGetDataf(dr_ratio_h);
    g_baseRatioV = XPLMGetDataf(dr_ratio_v);
    // Values this small can only be left-over jitter (X-Plane saves the ratio in
    // its prefs); a real multi-monitor frustum shift is far larger.
    if (std::fabs(g_baseRatioH) < 0.005f) g_baseRatioH = 0;
    if (std::fabs(g_baseRatioV) < 0.005f) g_baseRatioV = 0;
    g_wroteRatio = true;  // make restoreRatio() write the clean base back
}

PLUGIN_API int XPluginEnable(void) {
    captureBaseRatio();
    g_unclampDone = false;
    logf("enabled; base frustum ratio h=%.6f v=%.6f", g_baseRatioH, g_baseRatioV);
    webapi::start(GetPrivateProfileIntA("xptemporal", "web_api_port", 8086, g_iniPath.c_str()));
    g_havePrev = false;
    XPLMCreateWindow_t p{};
    p.structSize = sizeof(p);
    {
        int l, t, r, b;
        XPLMGetScreenBoundsGlobal(&l, &t, &r, &b);
        p.left = l; p.bottom = b; p.right = r; p.top = b + 20;
    }
    p.visible = 1;
    p.drawWindowFunc = windowDraw;
    p.handleMouseClickFunc = winMouse;
    p.handleRightClickFunc = winMouse;
    p.handleKeyFunc = winKey;
    p.handleCursorFunc = winCursor;
    p.handleMouseWheelFunc = winWheel;
    p.decorateAsFloatingWindow = xplm_WindowDecorationNone;
    // Top-most layer: other plugins' docked panels (e.g. X-Camera's mini control panel)
    // draw semi-transparent backgrounds over the bottom of the screen and would wash out
    // the data strip. Clicks still pass through (winMouse returns 0).
    p.layer = xplm_WindowLayerGrowlNotifications;
    g_win = XPLMCreateWindowEx(&p);
    XPLMRegisterFlightLoopCallback(flightLoop, -1.0f, nullptr);
    XPLMRegisterFlightLoopCallback(testMotionLoop, -1.0f, nullptr);
    if (g_timingProbe) {
        const int r1 = XPLMRegisterDrawCallback(probe3D, xplm_Phase_Modern3D, 1, nullptr);
        const int r2 = XPLMRegisterDrawCallback(probe3D, xplm_Phase_Modern3D, 0, nullptr);
        XPLMRegisterFlightLoopCallback(probeLoop, -1.0f, nullptr);
        logf("timing probe ON (Modern3D register returned %d %d; flight loop marks)", r1, r2);
    }
    return 1;
}

PLUGIN_API void XPluginDisable(void) {
    XPLMUnregisterFlightLoopCallback(flightLoop, nullptr);
    XPLMUnregisterFlightLoopCallback(testMotionLoop, nullptr);
    if (g_timingProbe) {
        XPLMUnregisterDrawCallback(probe3D, xplm_Phase_Modern3D, 1, nullptr);
        XPLMUnregisterDrawCallback(probe3D, xplm_Phase_Modern3D, 0, nullptr);
        XPLMUnregisterFlightLoopCallback(probeLoop, nullptr);
    }
    if (g_testMotion) setTestMotion(false);
    if (g_win) { XPLMDestroyWindow(g_win); g_win = nullptr; }
    settingsui::destroy();
    loader::stop();
    webapi::stop();
    if (g_setDirty) saveSettings();
    restoreRatio();
}

PLUGIN_API void XPluginStop(void) {
    XPLMUnregisterCommandHandler(cmd_toggle, commandHandler, 1, nullptr);
    XPLMUnregisterCommandHandler(cmd_toggle_jitter, commandHandler, 1, nullptr);
    XPLMUnregisterCommandHandler(cmd_settings, commandHandler, 1, nullptr);
    XPLMUnregisterCommandHandler(cmd_cycle, commandHandler, 1, nullptr);
    XPLMUnregisterCommandHandler(cmd_log, commandHandler, 1, nullptr);
    XPLMUnregisterCommandHandler(cmd_test_motion, commandHandler, 1, nullptr);
    XPLMUnregisterCommandHandler(cmd_toggle_parts, commandHandler, 1, nullptr);
    XPLMUnregisterCommandHandler(cmd_reload_parts, commandHandler, 1, nullptr);
    if (g_menu) XPLMDestroyMenu(g_menu);
    if (g_logFile) { fclose(g_logFile); g_logFile = nullptr; }
}

PLUGIN_API void XPluginReceiveMessage(XPLMPluginID, int msg, void* param) {
    if (msg == XPLM_MSG_PLANE_LOADED && (intptr_t)param == 0) g_modelWanted = true;  // user aircraft
}
