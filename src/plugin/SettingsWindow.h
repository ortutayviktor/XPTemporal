// XPTemporal - in-sim settings (Plugins > XPTemporal > Settings...).
#pragma once

struct XPTSettings {
    bool taa = true;       // anti-aliasing on/off (off = no jitter, effect passes the image through)
    int method = 1;        // 0 TAA (ours), 1 DLSS (falls back to TAA where DLSS is unavailable)
    int quality = 1;       // 0 low, 1 medium, 2 high
    int sharpness = 25;    // 0..100 %
    int stability = 75;    // 0..100 %  (history weight; higher = calmer, more smear in motion)
    int antiGhost = 75;    // 0..100 %  (history clip; higher = fewer trails, more flicker)
    // DLSS render resolution = X-Plane's "Rendering Resolution" level (renopt_FSR_04):
    // 0 native (DLAA), 2 = 67% (Quality), 3 = 59% (Balanced), 4 = 50% (Performance).
    // Applied when X-Plane starts (changing it live crashes X-Plane); used only with method 1.
    int resolution = 0;
    // VR render resolution = X-Plane's VR level (vr_renopt_FSR_04), same steps; -1 = not chosen here
    // (X-Plane's own value stays). Written into X-Plane.prf when the plugin starts: needs a restart.
    int vrResolution = -1;

    // Values the ReShade effect uses (same defaults as the effect's own sliders).
    float blendMin() const { return 0.20f - 0.16f * stability / 100.0f; }          // 75 % -> 0.08
    float blendMotion() const { float b = blendMin() + 0.17f; return b > 1.0f ? 1.0f : b; }  // -> 0.25
    float clipGamma() const { return 1.75f - antiGhost / 100.0f; }                  // 75 % -> 1.0
    float sharpen() const { return sharpness / 100.0f; }                            // 25 % -> 0.25
    // DLAA: NVIDIA's recommended Halton length at native resolution is 8.
    int jitterPhases() const { return method == 1 ? 8 : (quality <= 0 ? 4 : (quality == 1 ? 8 : 16)); }
};

namespace settingsui {
// onChange is called after every edit made in the window (settings already updated).
// status() returns a one-line text for the window's status row.
// resPending() = 1 when the chosen render resolution differs from the running one (needs a restart).
void init(XPTSettings* s, void (*onChange)(), const char* (*status)(), int (*resPending)());
// VR: vrOn() = 1 while X-Plane is in VR; vrStartLevel() = the VR level X-Plane runs with this session.
void setVr(int (*vrOn)(), int (*vrStartLevel)());
void toggle();
void show();
void hide();
bool visible();
void refresh();        // settings changed elsewhere: update the widgets
void updateStatus();   // call now and then (cheap if unchanged)
void destroy();
}  // namespace settingsui
