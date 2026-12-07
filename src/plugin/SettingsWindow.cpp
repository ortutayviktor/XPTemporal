// XPTemporal - in-sim settings window (Plugins > XPTemporal > Settings...).
//
// A modern X-Plane 12 window (rounded, dark, native title bar and close box) with flat,
// custom-drawn controls: toggle, segmented buttons, sliders.
// Drawing: in X-Plane 12 (Vulkan) glBegin / vertex arrays in window callbacks do not show,
// but scissored glClear does, so every filled shape is a scissored clear (flat rectangles)
// and all text is XPLMDrawString.
#include "SettingsWindow.h"

#include <windows.h>
#include <GL/gl.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>

#include "XPLMDataAccess.h"
#include "XPLMDisplay.h"
#include "XPLMGraphics.h"

namespace settingsui {
namespace {

XPTSettings* g_s = nullptr;
void (*g_onChange)() = nullptr;
const char* (*g_status)() = nullptr;
int (*g_resPending)() = nullptr;  // 1 = the chosen render resolution needs an X-Plane restart
int (*g_vrOn)() = nullptr;
int (*g_vrStart)() = nullptr;     // VR level X-Plane runs with this session
bool inVr() { return g_vrOn && g_vrOn(); }
int vrShownLevel() { return g_s->vrResolution >= 0 ? g_s->vrResolution : (g_vrStart ? g_vrStart() : -1); }
bool vrPending() { return g_s->vrResolution >= 0 && g_vrStart && g_s->vrResolution != g_vrStart(); }
XPLMWindowID g_win = nullptr;
std::string g_statusText;

const int WIN_W = 470, WIN_H = 540;  // boxels

// ---- colours (X-Plane 12 dark UI)
struct Col { float r, g, b; };
const Col kPanel = {0.165f, 0.180f, 0.200f};     // cards
const Col kTrack = {0.260f, 0.280f, 0.310f};     // slider tracks, unselected segments
const Col kTrackHover = {0.320f, 0.345f, 0.380f};
const Col kAccent = {0.235f, 0.520f, 0.900f};    // selection / fill
const Col kAccentOff = {0.330f, 0.380f, 0.450f}; // fill of a disabled slider
const Col kKnob = {0.930f, 0.940f, 0.960f};
const Col kWhite = {1.0f, 1.0f, 1.0f};
const Col kOk = {0.300f, 0.780f, 0.420f};
const Col kWarn = {0.950f, 0.650f, 0.200f};
const Col kBad = {0.900f, 0.330f, 0.300f};
const Col kGrey = {0.420f, 0.440f, 0.470f};
float kText[3] = {0.920f, 0.930f, 0.950f};
float kDim[3] = {0.600f, 0.630f, 0.670f};
float kDimmer[3] = {0.450f, 0.470f, 0.500f};
float kOnAccent[3] = {1.0f, 1.0f, 1.0f};
float kWarnText[3] = {0.950f, 0.650f, 0.200f};
const int kResLevels[4] = {0, 2, 3, 4};

// ---- pixel mapping (window coordinates are boxels; scissor needs framebuffer pixels)
XPLMDataRef dr_win_w = nullptr;
double g_ppb = 1.0;

void updateScale() {
    if (!dr_win_w) dr_win_w = XPLMFindDataRef("sim/graphics/view/window_width");
    int l, t, r, b;
    XPLMGetScreenBoundsGlobal(&l, &t, &r, &b);
    const int px = dr_win_w ? XPLMGetDatai(dr_win_w) : 0;
    g_ppb = (r > l && px > 0) ? (double)px / (double)(r - l) : 1.0;
}

void fill(int l, int b, int w, int h, Col c) {
    if (w <= 0 || h <= 0) return;
    const int x0 = (int)std::lround(l * g_ppb), y0 = (int)std::lround(b * g_ppb);
    const int x1 = (int)std::lround((l + w) * g_ppb), y1 = (int)std::lround((b + h) * g_ppb);
    glEnable(GL_SCISSOR_TEST);
    glScissor(x0, y0, std::max(1, x1 - x0), std::max(1, y1 - y0));
    glClearColor(c.r, c.g, c.b, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    glDisable(GL_SCISSOR_TEST);  // text drawn next must not be clipped to this rectangle
}
// Softened corners with rectangles only: inset the corner pixels.
void pill(int l, int b, int w, int h, Col c) {
    if (h < 6 || w < 6) { fill(l, b, w, h, c); return; }
    fill(l + 2, b, w - 4, h, c);
    fill(l + 1, b + 1, w - 2, h - 2, c);
    fill(l, b + 2, w, h - 4, c);
}
void outline(int l, int b, int w, int h, Col c) {
    fill(l + 1, b, w - 2, 1, c); fill(l + 1, b + h - 1, w - 2, 1, c);
    fill(l, b + 1, 1, h - 2, c); fill(l + w - 1, b + 1, 1, h - 2, c);
}

int g_fontH = 10, g_charW = 6;
// X-Plane decodes text colours as sRGB (0.6 comes out as ~0.33) while our clears are taken
// as-is, so text colours are encoded here to match the shapes.
void text(int x, int y, const char* s, float* col) {
    float c[3];
    for (int i = 0; i < 3; ++i) c[i] = std::pow(std::max(col[i], 0.0f), 1.0f / 2.2f);
    XPLMDrawString(c, x, y, (char*)s, nullptr, xplmFont_Proportional);
}
int textW(const char* s) { return (int)std::ceil(XPLMMeasureString(xplmFont_Proportional, s, (int)strlen(s))); }
void textCentered(int cx, int y, const char* s, float* col) { text(cx - textW(s) / 2, y, s, col); }

// ---- layout: rebuilt every frame from the window geometry; mouse handling uses the same rects
struct Rect { int l = 0, b = 0, w = 0, h = 0; bool in(int x, int y) const { return x >= l && x < l + w && y >= b && y < b + h; } };
struct Layout {
    Rect toggle;
    Rect method[2];
    Rect res[4];
    Rect quality[3];
    Rect slider[3];   // track hit area
    Rect reset;
} g_lay;

int* sliderValue(int i) { return i == 0 ? &g_s->sharpness : (i == 1 ? &g_s->stability : &g_s->antiGhost); }
int g_drag = -1;        // slider being dragged
int g_mx = -100000, g_my = -100000;

void changed() { if (g_onChange) g_onChange(); }

void segmented(int l, int b, int w, int h, const char* const* names, int n, int sel, Rect* out, bool enabled) {
    const int gap = 2, sw = (w - gap * (n - 1)) / n;
    for (int i = 0; i < n; ++i) {
        Rect r{l + i * (sw + gap), b, sw, h};
        out[i] = r;
        const bool hov = enabled && r.in(g_mx, g_my);
        pill(r.l, r.b, r.w, r.h, i == sel ? (enabled ? kAccent : kAccentOff) : (hov ? kTrackHover : kTrack));
        textCentered(r.l + r.w / 2, r.b + (h - g_fontH) / 2 + 1, names[i], i == sel ? kOnAccent : (enabled ? kText : kDim));
    }
}

void drawSlider(int i, int l, int y, int w, const char* name, const char* hint, bool enabled) {
    char val[16];
    snprintf(val, sizeof(val), "%d %%", *sliderValue(i));
    text(l, y, name, enabled ? kText : kDim);
    text(l + w - textW(val), y, val, enabled ? kText : kDim);
    const int ty = y - 16;
    const Rect hit{l, ty - 6, w, 16};
    g_lay.slider[i] = hit;
    const int fw = (int)std::lround((w - 12) * *sliderValue(i) / 100.0);
    fill(l, ty, w, 4, kTrack);
    fill(l, ty, fw + 6, 4, enabled ? kAccent : kAccentOff);
    pill(l + fw, ty - 5, 12, 14, enabled && (g_drag == i || hit.in(g_mx, g_my)) ? kWhite : kKnob);
    text(l, ty - 20, hint, kDimmer);
}

void draw(XPLMWindowID w, void*) {
    if (!g_s) return;
    updateScale();
    XPLMGetFontDimensions(xplmFont_Proportional, &g_charW, &g_fontH, nullptr);
    int L, T, R, B;
    XPLMGetWindowGeometry(w, &L, &T, &R, &B);
    XPLMSetGraphicsState(0, 0, 0, 0, 0, 0, 0);
    const GLboolean sc = glIsEnabled(GL_SCISSOR_TEST);
    GLint box[4];
    glGetIntegerv(GL_SCISSOR_BOX, box);
    GLfloat cc[4];
    glGetFloatv(GL_COLOR_CLEAR_VALUE, cc);

    const int pad = 16, l = L + pad, wid = (R - L) - 2 * pad;
    int y = T - 26;

    // ---- anti-aliasing on/off
    text(l, y, "Anti-aliasing", kText);
    {
        const Rect t{l + wid - 40, y - 4, 40, 18};
        g_lay.toggle = t;
        pill(t.l, t.b, t.w, t.h, g_s->taa ? kAccent : (t.in(g_mx, g_my) ? kTrackHover : kTrack));
        pill(g_s->taa ? t.l + t.w - 17 : t.l + 3, t.b + 3, 14, 12, kKnob);
        const char* st = g_s->taa ? "On" : "Off";
        text(t.l - 8 - textW(st), y, st, kDim);
    }

    // ---- method
    y -= 34;
    text(l, y, "Method", kDim);
    y -= 28;
    const char* mn[2] = {"TAA", "DLSS / DLAA  (NVIDIA RTX)"};
    segmented(l, y, wid, 22, mn, 2, g_s->method, g_lay.method, g_s->taa);

    // ---- render resolution (DLSS): X-Plane levels 0, 2, 3, 4
    // In VR the row sets X-Plane's VR level instead (applied at the next X-Plane start).
    const bool vr = inVr();
    const bool dlssUi = g_s->taa && g_s->method == 1;
    const bool resUi = vr || dlssUi;
    y -= 30;
    text(l, y, vr ? "VR render resolution (per eye)" : "Render resolution", resUi ? kText : kDim);
    if (vr) {
        const char* r = "after X-Plane restart";
        text(l + wid - textW(r), y, r, kDimmer);
    } else if (!dlssUi) text(l + wid - textW("used with Method = DLSS"), y, "used with Method = DLSS", kDimmer);
    y -= 28;
    const char* rn[4] = {"DLAA  100%", "Quality  67%", "Balanced  59%", "Perform.  50%"};
    const int shownLevel = vr ? vrShownLevel() : g_s->resolution;
    int rsel = -1;  // none highlighted for X-Plane's 77% step
    for (int i = 0; i < 4; ++i) if (kResLevels[i] == shownLevel) rsel = i;
    segmented(l, y, wid, 22, rn, 4, rsel, g_lay.res, resUi);

    // ---- status card
    y -= 12;
    const int cardH = 50;
    fill(l, y - cardH, wid, cardH, kPanel);
    {
        const std::string& s = g_statusText;
        Col dot = kWarn;
        if (s.find("running") != std::string::npos || s.find("upscaling") != std::string::npos || s.find("connected") != std::string::npos) dot = kOk;
        if (s.find("not ") != std::string::npos || s.find("unavailable") != std::string::npos) dot = kBad;
        std::string shown = s.rfind("Status: ", 0) == 0 ? s.substr(8) : s;
        if (!g_s->taa) { shown = "Anti-aliasing is off."; dot = kGrey; }
        fill(l + 12, y - 20, 7, 7, dot);
        text(l + 26, y - 21, shown.c_str(), kText);
        const bool pending = g_resPending && g_resPending();
        if (vr && vrPending())
            text(l + 12, y - 40, "Restart X-Plane to apply the new VR resolution.", kWarnText);
        else if (vr)
            text(l + 12, y - 40, "100% = full SteamVR resolution. Lower = more FPS.", kDim);
        else if (pending && dlssUi)
            text(l + 12, y - 40, "Restart X-Plane to apply the new resolution.", kWarnText);
        else if (pending)
            text(l + 12, y - 40, "Restart X-Plane to go back to X-Plane's own resolution.", kWarnText);
        else
            text(l + 12, y - 40, g_s->method == 1 ? "Applies at once. Lower = more FPS; DLSS rebuilds the detail."
                                                  : "XPTemporal's own temporal anti-aliasing. Works on any graphics card.", kDim);
    }
    y -= cardH;

    // ---- TAA settings
    y -= 28;
    const bool taaUi = g_s->taa && g_s->method == 0;
    text(l, y, "TAA settings", taaUi ? kText : kDim);
    if (!taaUi) text(l + wid - textW("used with Method = TAA"), y, "used with Method = TAA", kDimmer);
    y -= 10;
    fill(l, y, wid, 1, kTrack);

    y -= 26;
    text(l, y, "Quality", taaUi ? kText : kDim);
    const char* qn[3] = {"Low", "Medium", "High"};
    segmented(l + 110, y - 5, wid - 110, 20, qn, 3, g_s->quality, g_lay.quality, taaUi);

    const char* names[3] = {"Sharpness", "Stability", "Anti-ghosting"};
    const char* hints[3] = {"Restores detail lost to the blending.",
                            "Higher = calmer image, more smearing in motion.",
                            "Higher = fewer trails behind moving things, more flicker."};
    y -= 36;
    for (int i = 0; i < 3; ++i) {
        drawSlider(i, l, y, wid, names[i], hints[i], taaUi);
        y -= 58;
    }

    // ---- footer
    {
        const char* rs = "Reset to defaults";
        const Rect r{l, B + 14, textW(rs) + 24, 22};
        g_lay.reset = r;
        if (r.in(g_mx, g_my)) pill(r.l, r.b, r.w, r.h, kTrack);
        outline(r.l, r.b, r.w, r.h, kTrackHover);
        textCentered(r.l + r.w / 2, r.b + (r.h - g_fontH) / 2 + 1, rs, kText);
        // Credit line (NVIDIA's DLSS SDK license asks for attribution in the about box).
        const char* credit = "XPTemporal - uses NVIDIA DLSS";
        text(l + wid - textW(credit), B + 20, credit, kDimmer);
    }

    glClearColor(cc[0], cc[1], cc[2], cc[3]);
    glScissor(box[0], box[1], box[2], box[3]);
    if (sc) glEnable(GL_SCISSOR_TEST);
}

void setSliderFromX(int i, int x) {
    const Rect& r = g_lay.slider[i];
    const int v = std::clamp((int)std::lround((x - r.l - 6) * 100.0 / std::max(1, r.w - 12)), 0, 100);
    if (v != *sliderValue(i)) { *sliderValue(i) = v; changed(); }
}

int mouse(XPLMWindowID, int x, int y, XPLMMouseStatus st, void*) {
    if (!g_s) return 1;
    g_mx = x; g_my = y;
    if (st == xplm_MouseDown) {
        if (g_lay.toggle.in(x, y)) { g_s->taa = !g_s->taa; changed(); return 1; }
        if (g_lay.reset.in(x, y)) { *g_s = XPTSettings(); changed(); return 1; }
        if (inVr()) {  // VR resolution row: works whatever the method (X-Plane's VR level)
            for (int r = 0; r < 4; ++r)
                if (g_lay.res[r].in(x, y)) {
                    if (vrShownLevel() != kResLevels[r]) { g_s->vrResolution = kResLevels[r]; changed(); }
                    return 1;
                }
        }
        if (!g_s->taa) return 1;
        for (int m = 0; m < 2; ++m)
            if (g_lay.method[m].in(x, y) && g_s->method != m) { g_s->method = m; changed(); return 1; }
        if (g_s->method == 1) {
            if (inVr()) return 1;
            for (int r = 0; r < 4; ++r)
                if (g_lay.res[r].in(x, y) && g_s->resolution != kResLevels[r]) { g_s->resolution = kResLevels[r]; changed(); return 1; }
            return 1;
        }
        for (int q = 0; q < 3; ++q)
            if (g_lay.quality[q].in(x, y) && g_s->quality != q) { g_s->quality = q; changed(); return 1; }
        for (int i = 0; i < 3; ++i)
            if (g_lay.slider[i].in(x, y)) { g_drag = i; setSliderFromX(i, x); return 1; }
    } else if (st == xplm_MouseDrag) {
        if (g_drag >= 0) setSliderFromX(g_drag, x);
    } else if (st == xplm_MouseUp) {
        g_drag = -1;
    }
    return 1;  // the window takes every click inside it
}
XPLMCursorStatus cursor(XPLMWindowID, int x, int y, void*) { g_mx = x; g_my = y; return xplm_CursorDefault; }
int wheel(XPLMWindowID, int, int, int, int, void*) { return 1; }
void key(XPLMWindowID, char, XPLMKeyFlags, char, void*, int) {}

void create() {
    int sl, st, sr, sb;
    XPLMGetScreenBoundsGlobal(&sl, &st, &sr, &sb);
    const int l = sl + ((sr - sl) - WIN_W) / 2, t = st - ((st - sb) - WIN_H) / 2;
    XPLMCreateWindow_t p{};
    p.structSize = sizeof(p);
    p.left = l; p.top = t; p.right = l + WIN_W; p.bottom = t - WIN_H;
    p.visible = 0;
    p.drawWindowFunc = draw;
    p.handleMouseClickFunc = mouse;
    p.handleRightClickFunc = mouse;
    p.handleCursorFunc = cursor;
    p.handleMouseWheelFunc = wheel;
    p.handleKeyFunc = key;
    p.decorateAsFloatingWindow = xplm_WindowDecorationRoundRectangle;
    p.layer = xplm_WindowLayerFloatingWindows;
    g_win = XPLMCreateWindowEx(&p);
    XPLMSetWindowTitle(g_win, "XPTemporal  -  Anti-aliasing");
    XPLMSetWindowResizingLimits(g_win, WIN_W, WIN_H, WIN_W, WIN_H);
}

}  // namespace

void init(XPTSettings* s, void (*onChange)(), const char* (*status)(), int (*resPending)()) {
    g_s = s;
    g_resPending = resPending;
    g_onChange = onChange;
    g_status = status;
}
void setVr(int (*vrOn)(), int (*vrStartLevel)()) {
    g_vrOn = vrOn;
    g_vrStart = vrStartLevel;
}

void show() {
    if (!g_win) create();
    XPLMSetWindowIsVisible(g_win, 1);
    updateStatus();
    XPLMBringWindowToFront(g_win);
}

void hide() { if (g_win) XPLMSetWindowIsVisible(g_win, 0); }
bool visible() { return g_win && XPLMGetWindowIsVisible(g_win); }
void toggle() { if (visible()) hide(); else show(); }
void refresh() {}  // drawn straight from the settings every frame

void updateStatus() {
    if (!visible() || !g_status) return;
    const char* s = g_status();
    if (s) g_statusText = s;
}

void destroy() {
    if (g_win) XPLMDestroyWindow(g_win);
    g_win = nullptr;
}

}  // namespace settingsui
