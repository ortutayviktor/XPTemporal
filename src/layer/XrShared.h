// Shared between the Vulkan engine (Engine.cpp) and the OpenXR API layer (XrLayer.cpp), which
// live in the same DLL (XPTLayer.dll) and so in the same process.
#pragma once
#include <cstdint>
#include <string>

namespace xrs {
// One stereo xrLocateViews result of X-Plane (the views it renders the frame with).
struct EyeFrame {
    uint64_t seq = 0;          // counts distinct display times
    int64_t displayTime = 0;
    float pose[2][7] = {};     // per eye: orientation x y z w, position x y z (X-Plane's reference space)
    bool poseValid = false;    // pose is from a non-VIEW reference space (X-Plane also locates in VIEW space: identity)
    float fov[2][4] = {};      // per eye, as the runtime gave it (unjittered): left right up down, radians
    float jitter[2] = {0, 0};  // sample offset in render pixels (x right, y down), both eyes; 0 = none
    bool jittered = false;
};
bool active();                     // the OpenXR layer is loaded in X-Plane and saw a session
bool latest(EyeFrame* out);        // the last stereo xrLocateViews (false = none yet)
bool previous(EyeFrame* out);      // the one before (different display time)
void markProcessed(uint64_t seq);  // our DLSS removed this frame's jitter: submit the unjittered fov
// Jitter for the frames X-Plane locates from now on (on = our VR DLSS runs and wants it).
void setJitter(bool on, uint32_t renderW, uint32_t renderH, int phases);
std::string stats();
}  // namespace xrs

namespace eng {
void remoteLog(const std::string& s);  // remote\log.txt ("engine:" prefix)
void eventLog(const std::string& s);   // event-order log, only while `fsrlog` runs
}  // namespace eng
