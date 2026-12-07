// ObjModel - reads the user aircraft's .acf + OBJ8 files and evaluates their
// animations every frame, so that parts that move relative to the aircraft
// (stick, throttle, switches, doors, control surfaces, ...) get their own
// per-frame transform. Only geometry bounds are kept, no meshes: the shader
// decides per pixel (via depth) whether a pixel belongs to a moving part.
#pragma once

#include <atomic>
#include <cstdint>
#include <map>
#include <string>
#include <vector>

#include "Mat4.h"
#include "XPLMDataAccess.h"

namespace objmodel {

// One readable dataref value, e.g. "sim/cockpit2/controls/yoke_pitch_ratio" or "foo/bar[3]".
struct Binding {
    std::string name;     // path without the [index]
    int index = -1;       // array index, -1 for scalars
    XPLMDataRef ref = nullptr;
    XPLMDataTypeID types = 0;
    bool constant = false;  // "none" / empty: always 0
    float value = 0.0f;     // value read this frame
    bool changed = true;    // value differs from the previous frame (or first read)
    bool resolve();
    float read();
};

struct Key { float v; double x, y, z; };  // dataref value -> (translation xyz) or (angle in x)

struct AnimOp {
    enum Kind { Trans, Rotate, Hide, Show } kind = Trans;
    int binding = -1;           // index into Model::bindings
    double axis[3] = {0, 0, 1}; // rotation axis
    std::vector<Key> keys;      // >= 1 key; hide/show: keys[0].v .. keys[1].v range
    bool extrapolate = false;   // legacy 2-value ANIM_trans / ANIM_rotate
    float loop = 0.0f;          // ANIM_keyframe_loop
    bool animated = false;      // output can change (real dataref and keys differ)
    // evaluated each frame
    Mat4 m = Mat4::identity();
    bool hit = false;           // hide/show range hit
    bool dirty = true;          // output changed this frame
};

struct Part {
    std::string label;          // "file.obj#n"
    int object = -1;            // index into Model::attach
    std::vector<int> chain;     // op indices, outermost first
    double bmin[3] = {1e30, 1e30, 1e30}, bmax[3] = {-1e30, -1e30, -1e30};  // object space, metres
    int tris = 0;
    // Coarse occupancy of the part's geometry inside its box: GRID^3 cells, dilated by one
    // cell, packed 24 bits per uint (24 bits fit exactly into a float for the data strip).
    static const int GRID = 8;
    static const int GRID_WORDS = (GRID * GRID * GRID + 23) / 24;
    uint32_t grid[GRID_WORDS] = {};
    // per frame (object space -> aircraft space, metres, OpenGL axes)
    Mat4 cur = Mat4::identity(), prev = Mat4::identity();
    bool visible = true, prevVisible = true;
    bool havePrev = false;
    bool moved = false;         // cur != prev this frame (or visibility changed)
};

struct Options {
    int cgMode = 1;                     // 1 = shift objects by -(default CG) from the .acf, 0 = none
    double extraOffset[3] = {0, 0, 0};  // manual calibration, metres, aircraft space
    // Background loading: datarefs may only be looked up on X-Plane's main thread, so load()
    // then leaves them unresolved and the caller runs resolveAll() on the main thread.
    bool deferResolve = false;
    const std::atomic<bool>* cancel = nullptr;  // set -> load() gives up early
};

class Model {
public:
    // Loads the aircraft; returns false if nothing usable was found.
    bool load(const std::string& acfPath, const Options& opt, void (*log)(const char*, ...));
    void clear();
    // Looks up every dataref (main thread only). Needed after a load with deferResolve.
    void resolveAll();
    // Reads datarefs and evaluates every part's transform for this frame.
    void update();
    // Forget the previous frame (camera cut, reload).
    void resetHistory();

    bool loaded() const { return !parts_.empty(); }
    std::vector<Part>& parts() { return parts_; }
    const std::string& path() const { return acfPath_; }
    // Bounding box of all geometry (static and moving), aircraft space, metres.
    bool hasBox() const { return boxMin_[0] <= boxMax_[0]; }
    const double* boxMin() const { return boxMin_; }
    const double* boxMax() const { return boxMax_; }
    // Coarse occupancy of the whole aircraft (all geometry, posed as at load) inside the box:
    // AGX x AGY x AGZ cells, dilated by one cell, 24 bits per word (bit = x + AGX*(y + AGY*z)).
    static const int AGX = 16, AGY = 12, AGZ = 16;
    static const int AG_WORDS = (AGX * AGY * AGZ + 23) / 24;
    const uint32_t* aircraftGrid() const { return acfGrid_; }
    int unresolvedCount() const;
    std::vector<std::string> unresolvedNames(size_t maxNames) const;

private:
    int bindingFor(const std::string& token);
    bool loadObj(const std::string& file, int objectIndex, void (*log)(const char*, ...));
    void evalOp(AnimOp& op);

    std::string acfPath_;
    std::vector<Mat4> attach_;          // per object: object -> aircraft space
    std::vector<Binding> bindings_;
    std::map<std::string, int> bindingIndex_;
    std::vector<AnimOp> ops_;
    std::vector<Part> parts_;
    int resolveRetries_ = 0;
    bool deferResolve_ = false;
    bool first_ = true;
    double boxMin_[3] = {1e30, 1e30, 1e30}, boxMax_[3] = {-1e30, -1e30, -1e30};
    uint32_t acfGrid_[AG_WORDS] = {};
    // all triangles (object space), grouped by object + animation chain, for the aircraft grid
    std::map<std::pair<int, std::vector<int>>, std::vector<float>> geom_;
    void buildAircraftGrid(void (*log)(const char*, ...));
};

}  // namespace objmodel
