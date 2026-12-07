// ObjModel - see ObjModel.h.
//
// OBJ8 animation semantics implemented here (X-Plane OBJ8 spec):
//   ANIM_begin / ANIM_end                      push / pop the transform stack
//   ANIM_trans  x1 y1 z1 x2 y2 z2 [v1 v2 dref]  linear, extrapolated outside v1..v2 (short form = static)
//   ANIM_rotate ax ay az r1 r2 [v1 v2 dref]     angle in degrees, extrapolated (short form = static)
//   ANIM_trans_begin dref / _key v x y z / _end         key table, clamped
//   ANIM_rotate_begin ax ay az dref / _key v a / _end   key table, clamped
//   ANIM_keyframe_loop v                       dataref value taken modulo v
//   ANIM_hide v1 v2 dref / ANIM_show v1 v2 dref         visibility, applied in order
// Transforms compose like glTranslate/glRotate: M = M_outer * M_inner.

#include "ObjModel.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>

namespace objmodel {

static const double kFt = 0.3048;

// ------------------------------------------------------------------ Binding
bool Binding::resolve() {
    if (constant) return true;
    if (ref) return true;
    ref = XPLMFindDataRef(name.c_str());
    if (ref) types = XPLMGetDataRefTypes(ref);
    return ref != nullptr;
}

static float readRaw(const Binding& b) {
    if (b.constant || !b.ref) return 0.0f;
    const int idx = b.index < 0 ? 0 : b.index;
    if (b.types & xplmType_FloatArray) { float v = 0; XPLMGetDatavf(b.ref, &v, idx, 1); return v; }
    if (b.types & xplmType_IntArray) { int v = 0; XPLMGetDatavi(b.ref, &v, idx, 1); return (float)v; }
    if (b.types & xplmType_Double) return (float)XPLMGetDatad(b.ref);
    if (b.types & xplmType_Float) return XPLMGetDataf(b.ref);
    if (b.types & xplmType_Int) return (float)XPLMGetDatai(b.ref);
    return 0.0f;
}

float Binding::read() {
    const float v = readRaw(*this);
    if (v != value) changed = true;  // (changed is cleared by Model::update after use)
    return value = v;
}

// ------------------------------------------------------------------ helpers
static std::string dirOf(const std::string& p) {
    const size_t s = p.find_last_of("\\/");
    return s == std::string::npos ? std::string() : p.substr(0, s + 1);
}

static std::vector<std::string> split(const std::string& line) {
    std::vector<std::string> t;
    std::istringstream in(line);
    std::string w;
    while (in >> w) {
        if (w[0] == '#') break;
        t.push_back(w);
    }
    return t;
}

static double num(const std::vector<std::string>& t, size_t i) { return i < t.size() ? std::atof(t[i].c_str()) : 0.0; }

int Model::bindingFor(const std::string& tokenIn) {
    std::string token = tokenIn;
    auto it = bindingIndex_.find(token);
    if (it != bindingIndex_.end()) return it->second;
    Binding b;
    if (token.empty() || token == "none" || token == "no_ref") {
        b.constant = true;
    } else {
        const size_t lb = token.find('[');
        if (lb != std::string::npos) {
            b.index = std::atoi(token.c_str() + lb + 1);
            b.name = token.substr(0, lb);
        } else {
            b.name = token;
        }
    }
    if (!deferResolve_) b.resolve();
    bindings_.push_back(b);
    const int idx = (int)bindings_.size() - 1;
    bindingIndex_[token] = idx;
    return idx;
}

void Model::resolveAll() {
    for (Binding& b : bindings_) { b.resolve(); b.changed = true; }
    first_ = true;
}

void Model::clear() {
    acfPath_.clear();
    attach_.clear();
    bindings_.clear();
    bindingIndex_.clear();
    ops_.clear();
    parts_.clear();
    resolveRetries_ = 0;
    first_ = true;
    for (int a = 0; a < 3; ++a) { boxMin_[a] = 1e30; boxMax_[a] = -1e30; }
    std::memset(acfGrid_, 0, sizeof(acfGrid_));
    geom_.clear();
}

int Model::unresolvedCount() const {
    int n = 0;
    for (const Binding& b : bindings_) if (!b.constant && !b.ref) ++n;
    return n;
}

std::vector<std::string> Model::unresolvedNames(size_t maxNames) const {
    std::vector<std::string> v;
    for (const Binding& b : bindings_)
        if (!b.constant && !b.ref && v.size() < maxNames) v.push_back(b.name);
    return v;
}

void Model::resetHistory() {
    for (Part& p : parts_) p.havePrev = false;
}

// ------------------------------------------------------------------ .acf
bool Model::load(const std::string& acfPath, const Options& opt, void (*log)(const char*, ...)) {
    clear();
    acfPath_ = acfPath;
    deferResolve_ = opt.deferResolve;
    std::ifstream f(acfPath);
    if (!f) { log("objmodel: cannot open %s", acfPath.c_str()); return false; }

    std::map<std::string, std::string> kv;
    std::string line;
    while (std::getline(f, line)) {
        if (line.size() < 3 || line[0] != 'P' || line[1] != ' ') continue;
        if (!line.empty() && line.back() == '\r') line.pop_back();
        const size_t s1 = line.find(' ', 2);
        if (s1 == std::string::npos) continue;
        const std::string key = line.substr(2, s1 - 2);
        if (key.compare(0, 6, "_obja/") == 0 || key.compare(0, 8, "acf/_cgY") == 0 || key.compare(0, 8, "acf/_cgZ") == 0)
            kv[key] = line.substr(s1 + 1);
    }
    const int count = kv.count("_obja/count") ? std::atoi(kv["_obja/count"].c_str()) : 0;
    const double cgY = kv.count("acf/_cgY") ? std::atof(kv["acf/_cgY"].c_str()) * kFt : 0.0;
    const double cgZ = kv.count("acf/_cgZ") ? std::atof(kv["acf/_cgZ"].c_str()) * kFt : 0.0;
    log("objmodel: %s: %d objects, default CG y=%.3f z=%.3f m (cg_mode %d)", acfPath.c_str(), count, cgY, cgZ, opt.cgMode);

    Mat4 base = translation(opt.extraOffset[0], opt.extraOffset[1], opt.extraOffset[2]);
    if (opt.cgMode == 1) base = mul(base, translation(0.0, -cgY, -cgZ));

    const std::string objDir = dirOf(acfPath) + "objects/";
    for (int i = 0; i < count; ++i) {
        const std::string pre = "_obja/" + std::to_string(i) + "/";
        auto get = [&](const char* k) -> std::string { auto it = kv.find(pre + k); return it == kv.end() ? std::string() : it->second; };
        const std::string file = get("_v10_att_file_stl");
        if (file.empty()) continue;
        if (opt.cancel && opt.cancel->load()) { clear(); return false; }
        const double x = std::atof(get("_v10_att_x_acf_prt_ref").c_str()) * kFt;
        const double y = std::atof(get("_v10_att_y_acf_prt_ref").c_str()) * kFt;
        const double z = std::atof(get("_v10_att_z_acf_prt_ref").c_str()) * kFt;
        const double psi = std::atof(get("_v10_att_psi_ref").c_str());
        const double the = std::atof(get("_v10_att_the_ref").c_str());
        const double phi = std::atof(get("_v10_att_phi_ref").c_str());
        const int body = get("_v10_att_body").empty() ? -1 : std::atoi(get("_v10_att_body").c_str());
        const int gear = get("_v10_att_gear").empty() ? -1 : std::atoi(get("_v10_att_gear").c_str());
        const int wing = get("_v10_att_wing").empty() ? -1 : std::atoi(get("_v10_att_wing").c_str());
        Mat4 a = mul(base, translation(x, y, z));
        a = mul(a, rotation(-psi, 0, 1, 0));
        a = mul(a, rotation(the, 1, 0, 0));
        a = mul(a, rotation(-phi, 0, 0, 1));
        attach_.push_back(a);
        const int objIdx = (int)attach_.size() - 1;
        if (body >= 0 || gear >= 0 || wing >= 0)
            log("objmodel:   %s is attached to body %d / gear %d / wing %d: treated as fixed to the airframe", file.c_str(), body, gear, wing);
        loadObj(objDir + file, objIdx, log);
    }

    buildAircraftGrid(log);

    int unresolved = 0;
    if (!deferResolve_)
        for (const Binding& b : bindings_) if (!b.constant && !b.ref) { ++unresolved; log("objmodel:   dataref not found (yet): %s", b.name.c_str()); }
    log("objmodel: %zu moving parts, %zu anim ops, %zu datarefs (%d unresolved)", parts_.size(), ops_.size(), bindings_.size(), unresolved);
    for (size_t i = 0; i < parts_.size(); ++i) {
        const Part& p = parts_[i];
        std::string drs;
        for (int o : p.chain)
            if (ops_[o].animated && ops_[o].binding >= 0) drs += " " + bindings_[ops_[o].binding].name;
        log("objmodel:   part %zu %s box %.2f %.2f %.2f .. %.2f %.2f %.2f tris %d:%s", i, p.label.c_str(), p.bmin[0], p.bmin[1], p.bmin[2],
            p.bmax[0], p.bmax[1], p.bmax[2], p.tris, drs.c_str());
    }
    log("objmodel: aircraft box x %.2f..%.2f y %.2f..%.2f z %.2f..%.2f m", boxMin_[0], boxMax_[0], boxMin_[1], boxMax_[1], boxMin_[2], boxMax_[2]);
    return !parts_.empty();
}

// ------------------------------------------------------------------ OBJ8
bool Model::loadObj(const std::string& file, int objectIndex, void (*log)(const char*, ...)) {
    std::ifstream f(file);
    if (!f) { log("objmodel:   cannot open %s", file.c_str()); return false; }
    const std::string shortName = file.substr(file.find_last_of("\\/") + 1);

    std::vector<float> verts;   // xyz
    std::vector<int> idx;
    struct Tris { std::vector<int> chain; int off, count; };
    std::vector<Tris> tris;
    std::vector<int> chain;
    std::vector<size_t> stack;
    int openOp = -1;            // key-table op being filled
    int lastOp = -1;

    std::string line;
    while (std::getline(f, line)) {
        const std::vector<std::string> t = split(line);
        if (t.empty()) continue;
        const std::string& c = t[0];
        if (c == "VT") {
            verts.push_back((float)num(t, 1)); verts.push_back((float)num(t, 2)); verts.push_back((float)num(t, 3));
        } else if (c == "IDX10" || c == "IDX") {
            for (size_t i = 1; i < t.size(); ++i) idx.push_back(std::atoi(t[i].c_str()));
        } else if (c == "TRIS") {
            tris.push_back({chain, (int)num(t, 1), (int)num(t, 2)});
        } else if (c == "ANIM_begin") {
            stack.push_back(chain.size());
        } else if (c == "ANIM_end") {
            if (!stack.empty()) { chain.resize(stack.back()); stack.pop_back(); }
        } else if (c == "ANIM_trans" && t.size() >= 7) {  // short static form: 6 numbers, no values/dataref
            AnimOp op;
            op.kind = AnimOp::Trans;
            op.extrapolate = true;
            op.keys.push_back({(float)num(t, 7), num(t, 1), num(t, 2), num(t, 3)});  // num() returns 0 past the end
            op.keys.push_back({(float)num(t, 8), num(t, 4), num(t, 5), num(t, 6)});
            op.binding = bindingFor(t.size() >= 10 ? t[9] : std::string());
            ops_.push_back(op);
            lastOp = (int)ops_.size() - 1;
            chain.push_back(lastOp);
        } else if (c == "ANIM_rotate" && t.size() >= 6) {  // short static form: axis + 2 angles
            AnimOp op;
            op.kind = AnimOp::Rotate;
            op.extrapolate = true;
            op.axis[0] = num(t, 1); op.axis[1] = num(t, 2); op.axis[2] = num(t, 3);
            op.keys.push_back({(float)num(t, 6), num(t, 4), 0, 0});
            op.keys.push_back({(float)num(t, 7), num(t, 5), 0, 0});
            op.binding = bindingFor(t.size() >= 9 ? t[8] : std::string());
            ops_.push_back(op);
            lastOp = (int)ops_.size() - 1;
            chain.push_back(lastOp);
        } else if (c == "ANIM_trans_begin" || c == "ANIM_rotate_begin") {
            AnimOp op;
            if (c == "ANIM_trans_begin") {
                op.kind = AnimOp::Trans;
                op.binding = bindingFor(t.size() >= 2 ? t[1] : std::string());
            } else {
                op.kind = AnimOp::Rotate;
                op.axis[0] = num(t, 1); op.axis[1] = num(t, 2); op.axis[2] = num(t, 3);
                op.binding = bindingFor(t.size() >= 5 ? t[4] : std::string());
            }
            ops_.push_back(op);
            openOp = lastOp = (int)ops_.size() - 1;
            chain.push_back(openOp);
        } else if (c == "ANIM_trans_key" && openOp >= 0) {
            ops_[openOp].keys.push_back({(float)num(t, 1), num(t, 2), num(t, 3), num(t, 4)});
        } else if (c == "ANIM_rotate_key" && openOp >= 0) {
            ops_[openOp].keys.push_back({(float)num(t, 1), num(t, 2), 0, 0});
        } else if (c == "ANIM_trans_end" || c == "ANIM_rotate_end") {
            if (openOp >= 0) {
                std::vector<Key>& k = ops_[openOp].keys;
                std::stable_sort(k.begin(), k.end(), [](const Key& a, const Key& b) { return a.v < b.v; });
            }
            openOp = -1;
        } else if (c == "ANIM_keyframe_loop") {
            const int target = openOp >= 0 ? openOp : lastOp;
            if (target >= 0) ops_[target].loop = (float)num(t, 1);
        } else if ((c == "ANIM_hide" || c == "ANIM_show") && t.size() >= 3) {
            AnimOp op;
            op.kind = c == "ANIM_hide" ? AnimOp::Hide : AnimOp::Show;
            op.keys.push_back({(float)num(t, 1), 0, 0, 0});
            op.keys.push_back({(float)num(t, 2), 0, 0, 0});
            op.binding = bindingFor(t.size() >= 4 ? t[3] : std::string());
            ops_.push_back(op);
            lastOp = (int)ops_.size() - 1;
            chain.push_back(lastOp);
        }
    }

    // Keep every triangle (object space) for the whole-aircraft box and occupancy grid.
    for (const Tris& tr : tris) {
        std::vector<float>& g = geom_[{objectIndex, tr.chain}];
        for (int i = tr.off; i + 2 < tr.off + tr.count && i + 2 < (int)idx.size(); i += 3)
            for (int k = 0; k < 3; ++k) {
                const int v = idx[i + k];
                if (v < 0 || v * 3 + 2 >= (int)verts.size()) { g.resize(g.size() - (g.size() % 9)); break; }
                g.push_back(verts[v * 3]); g.push_back(verts[v * 3 + 1]); g.push_back(verts[v * 3 + 2]);
            }
        g.resize(g.size() - (g.size() % 9));
    }

    // Which ops can actually change?
    for (AnimOp& op : ops_) {
        if (op.binding < 0 || bindings_[op.binding].constant || op.keys.empty()) { op.animated = false; continue; }
        if (op.kind == AnimOp::Hide || op.kind == AnimOp::Show) { op.animated = true; continue; }
        bool differ = false;
        for (const Key& k : op.keys)
            if (k.x != op.keys[0].x || k.y != op.keys[0].y || k.z != op.keys[0].z) differ = true;
        op.animated = differ;
    }

    // Group triangle ranges by identical animation chains -> parts.
    std::map<std::vector<int>, int> partOf;
    int partsBefore = (int)parts_.size();
    for (const Tris& tr : tris) {
        bool animated = false;
        for (int o : tr.chain) if (ops_[o].animated) animated = true;
        if (!animated) continue;
        auto it = partOf.find(tr.chain);
        int pi;
        if (it == partOf.end()) {
            Part p;
            p.object = objectIndex;
            p.chain = tr.chain;
            p.label = shortName + "#" + std::to_string(parts_.size() - partsBefore);
            parts_.push_back(p);
            pi = (int)parts_.size() - 1;
            partOf[tr.chain] = pi;
        } else {
            pi = it->second;
        }
        Part& p = parts_[pi];
        for (int i = tr.off; i < tr.off + tr.count && i < (int)idx.size(); ++i) {
            const int v = idx[i];
            if (v < 0 || v * 3 + 2 >= (int)verts.size()) continue;
            for (int a = 0; a < 3; ++a) {
                p.bmin[a] = std::min(p.bmin[a], (double)verts[v * 3 + a]);
                p.bmax[a] = std::max(p.bmax[a], (double)verts[v * 3 + a]);
            }
        }
        p.tris += tr.count / 3;
    }
    // Occupancy grids: mark the cells touched by each triangle (sampled densely enough
    // that no cell is skipped), then dilate by one cell.
    {
        const int G = Part::GRID;
        std::vector<std::vector<unsigned char>> occ(parts_.size() - partsBefore, std::vector<unsigned char>(G * G * G, 0));
        auto vtx = [&](int i, double out[3]) { out[0] = verts[i * 3]; out[1] = verts[i * 3 + 1]; out[2] = verts[i * 3 + 2]; };
        for (const Tris& tr : tris) {
            auto it = partOf.find(tr.chain);
            if (it == partOf.end()) continue;
            Part& p = parts_[it->second];
            std::vector<unsigned char>& o = occ[it->second - partsBefore];
            double size[3], cell = 1e30;
            for (int a = 0; a < 3; ++a) { size[a] = std::max(p.bmax[a] - p.bmin[a], 1e-6); cell = std::min(cell, size[a] / G); }
            for (int i = tr.off; i + 2 < tr.off + tr.count && i + 2 < (int)idx.size(); i += 3) {
                const int ia = idx[i], ib = idx[i + 1], ic = idx[i + 2];
                if (ia < 0 || ib < 0 || ic < 0 || ia * 3 + 2 >= (int)verts.size() || ib * 3 + 2 >= (int)verts.size() || ic * 3 + 2 >= (int)verts.size()) continue;
                double A[3], B[3], C[3];
                vtx(ia, A); vtx(ib, B); vtx(ic, C);
                double maxEdge = 0;
                for (int a = 0; a < 3; ++a) maxEdge = std::max(maxEdge, std::max(std::fabs(A[a] - B[a]), std::max(std::fabs(B[a] - C[a]), std::fabs(C[a] - A[a]))));
                const int n = std::min(64, std::max(1, (int)std::ceil(2.0 * maxEdge / cell)));
                for (int u = 0; u <= n; ++u)
                    for (int v = 0; v <= n - u; ++v) {
                        const double fu = (double)u / n, fv = (double)v / n, fw = 1.0 - fu - fv;
                        int c[3];
                        for (int a = 0; a < 3; ++a) {
                            const double x = A[a] * fw + B[a] * fu + C[a] * fv;
                            c[a] = std::min(G - 1, std::max(0, (int)std::floor((x - p.bmin[a]) / size[a] * G)));
                        }
                        o[c[0] + G * (c[1] + G * c[2])] = 1;
                    }
            }
        }
        for (size_t k = 0; k < occ.size(); ++k) {
            Part& p = parts_[partsBefore + k];
            std::memset(p.grid, 0, sizeof(p.grid));
            for (int z = 0; z < G; ++z)
                for (int y = 0; y < G; ++y)
                    for (int x = 0; x < G; ++x) {
                        bool on = false;
                        for (int dz = -1; dz <= 1 && !on; ++dz)
                            for (int dy = -1; dy <= 1 && !on; ++dy)
                                for (int dx = -1; dx <= 1 && !on; ++dx) {
                                    const int xx = x + dx, yy = y + dy, zz = z + dz;
                                    if (xx < 0 || yy < 0 || zz < 0 || xx >= G || yy >= G || zz >= G) continue;
                                    on = occ[k][xx + G * (yy + G * zz)] != 0;
                                }
                        if (on) {
                            const int bit = x + G * (y + G * z);
                            p.grid[bit / 24] |= 1u << (bit % 24);
                        }
                    }
        }
    }

    // drop parts without geometry
    parts_.erase(std::remove_if(parts_.begin() + partsBefore, parts_.end(), [](const Part& p) { return p.tris == 0 || p.bmin[0] > p.bmax[0]; }),
                 parts_.end());
    log("objmodel:   %s: %zu verts, %zu tris cmds, %d moving parts", shortName.c_str(), verts.size() / 3, tris.size(),
        (int)parts_.size() - partsBefore);
    return true;
}

// ------------------------------------------------------------------ whole-aircraft grid
void Model::buildAircraftGrid(void (*log)(const char*, ...)) {
    // pose everything with the current dataref values (static ANIM_trans/rotate matter here)
    for (Binding& b : bindings_) b.read();
    for (AnimOp& op : ops_) evalOp(op);
    auto chainMatrix = [&](int object, const std::vector<int>& chain) {
        Mat4 m = attach_[object];
        for (int o : chain)
            if (ops_[o].kind == AnimOp::Trans || ops_[o].kind == AnimOp::Rotate) m = mul(m, ops_[o].m);
        return m;
    };
    auto apply = [](const Mat4& m, const float* v, double out[3]) {
        for (int r = 0; r < 3; ++r) out[r] = m.at(r, 0) * v[0] + m.at(r, 1) * v[1] + m.at(r, 2) * v[2] + m.at(r, 3);
    };
    for (int a = 0; a < 3; ++a) { boxMin_[a] = 1e30; boxMax_[a] = -1e30; }
    size_t ntri = 0;
    for (auto& kv : geom_) {
        const Mat4 m = chainMatrix(kv.first.first, kv.first.second);
        for (size_t i = 0; i + 2 < kv.second.size(); i += 3) {
            double p[3];
            apply(m, &kv.second[i], p);
            for (int a = 0; a < 3; ++a) { boxMin_[a] = std::min(boxMin_[a], p[a]); boxMax_[a] = std::max(boxMax_[a], p[a]); }
        }
        ntri += kv.second.size() / 9;
    }
    if (boxMin_[0] > boxMax_[0]) return;
    const int G[3] = {AGX, AGY, AGZ};
    double size[3], cell = 1e30;
    for (int a = 0; a < 3; ++a) { size[a] = std::max(boxMax_[a] - boxMin_[a], 1e-6); cell = std::min(cell, size[a] / G[a]); }
    std::vector<unsigned char> occ(AGX * AGY * AGZ, 0);
    for (auto& kv : geom_) {
        const Mat4 m = chainMatrix(kv.first.first, kv.first.second);
        for (size_t i = 0; i + 8 < kv.second.size(); i += 9) {
            double A[3], B[3], C[3];
            apply(m, &kv.second[i], A); apply(m, &kv.second[i + 3], B); apply(m, &kv.second[i + 6], C);
            double maxEdge = 0;
            for (int a = 0; a < 3; ++a) maxEdge = std::max(maxEdge, std::max(std::fabs(A[a] - B[a]), std::max(std::fabs(B[a] - C[a]), std::fabs(C[a] - A[a]))));
            const int n = std::min(64, std::max(1, (int)std::ceil(2.0 * maxEdge / cell)));
            for (int u = 0; u <= n; ++u)
                for (int v = 0; v <= n - u; ++v) {
                    const double fu = (double)u / n, fv = (double)v / n, fw = 1.0 - fu - fv;
                    int c[3];
                    for (int a = 0; a < 3; ++a)
                        c[a] = std::min(G[a] - 1, std::max(0, (int)std::floor((A[a] * fw + B[a] * fu + C[a] * fv - boxMin_[a]) / size[a] * G[a])));
                    occ[c[0] + AGX * (c[1] + AGY * c[2])] = 1;
                }
        }
    }
    std::memset(acfGrid_, 0, sizeof(acfGrid_));
    int on = 0;
    for (int z = 0; z < AGZ; ++z)
        for (int y = 0; y < AGY; ++y)
            for (int x = 0; x < AGX; ++x) {
                bool hit = false;
                for (int dz = -1; dz <= 1 && !hit; ++dz)
                    for (int dy = -1; dy <= 1 && !hit; ++dy)
                        for (int dx = -1; dx <= 1 && !hit; ++dx) {
                            const int xx = x + dx, yy = y + dy, zz = z + dz;
                            if (xx < 0 || yy < 0 || zz < 0 || xx >= AGX || yy >= AGY || zz >= AGZ) continue;
                            hit = occ[xx + AGX * (yy + AGY * zz)] != 0;
                        }
                if (hit) { const int bit = x + AGX * (y + AGY * z); acfGrid_[bit / 24] |= 1u << (bit % 24); ++on; }
            }
    log("objmodel: aircraft grid %dx%dx%d, %zu triangles, %d of %d cells occupied (after dilation)", AGX, AGY, AGZ, ntri, on, AGX * AGY * AGZ);
    geom_.clear();
}

// ------------------------------------------------------------------ per frame
static void interp(const std::vector<Key>& k, float v, bool extrapolate, double out[3]) {
    if (k.size() == 1) { out[0] = k[0].x; out[1] = k[0].y; out[2] = k[0].z; return; }
    if (extrapolate && k.size() == 2) {  // legacy form: v1 may be > v2, and no clamping
        const double d = (double)k[1].v - (double)k[0].v;
        const double s = d == 0.0 ? 0.0 : ((double)v - k[0].v) / d;
        out[0] = k[0].x + (k[1].x - k[0].x) * s;
        out[1] = k[0].y + (k[1].y - k[0].y) * s;
        out[2] = k[0].z + (k[1].z - k[0].z) * s;
        return;
    }
    if (v <= k.front().v) { out[0] = k.front().x; out[1] = k.front().y; out[2] = k.front().z; return; }
    if (v >= k.back().v) { out[0] = k.back().x; out[1] = k.back().y; out[2] = k.back().z; return; }
    size_t i = 1;
    while (i < k.size() - 1 && v > k[i].v) ++i;
    const double d = (double)k[i].v - (double)k[i - 1].v;
    const double s = d == 0.0 ? 0.0 : ((double)v - k[i - 1].v) / d;
    out[0] = k[i - 1].x + (k[i].x - k[i - 1].x) * s;
    out[1] = k[i - 1].y + (k[i].y - k[i - 1].y) * s;
    out[2] = k[i - 1].z + (k[i].z - k[i - 1].z) * s;
}

void Model::evalOp(AnimOp& op) {
    float v = op.binding >= 0 ? bindings_[op.binding].value : 0.0f;
    if (op.loop > 0.0f) {
        v = std::fmod(v, op.loop);
        if (v < 0.0f) v += op.loop;
    }
    if (op.kind == AnimOp::Hide || op.kind == AnimOp::Show) {
        const float lo = std::min(op.keys[0].v, op.keys[1].v), hi = std::max(op.keys[0].v, op.keys[1].v);
        op.hit = v >= lo && v <= hi;
        return;
    }
    double r[3];
    interp(op.keys, v, op.extrapolate, r);
    if (op.kind == AnimOp::Trans) op.m = translation(r[0], r[1], r[2]);
    else op.m = (op.axis[0] == 0 && op.axis[1] == 0 && op.axis[2] == 0) ? Mat4::identity() : rotation(r[0], op.axis[0], op.axis[1], op.axis[2]);
}

void Model::update() {
    if (parts_.empty()) return;
    // Plugin-owned datarefs may be registered after the aircraft loaded: retry for a while.
    if (resolveRetries_ < 30) {
        static int tick = 0;
        if (++tick % 60 == 0) {
            ++resolveRetries_;
            for (Binding& b : bindings_) if (!b.constant && !b.ref && b.resolve()) b.changed = true;
        }
    }
    // Incremental: only animations whose dataref changed are re-evaluated, and only parts
    // with a changed op in their chain are re-composed. Big airliners have 2000+ parts and
    // 10000 ops, but only a handful move in any one frame.
    for (Binding& b : bindings_) b.read();
    for (AnimOp& op : ops_) {
        op.dirty = first_ || (op.binding >= 0 && bindings_[op.binding].changed);
        if (op.dirty) evalOp(op);
    }
    for (Part& p : parts_) {
        bool dirty = first_ || !p.havePrev;
        if (!dirty)
            for (int o : p.chain) if (ops_[o].dirty) { dirty = true; break; }
        if (!dirty) {
            if (p.moved) { p.prev = p.cur; p.prevVisible = p.visible; p.moved = false; }  // came to rest
            continue;
        }
        p.prev = p.cur;
        p.prevVisible = p.visible;
        Mat4 m = attach_[p.object];
        bool vis = true;
        for (int o : p.chain) {
            const AnimOp& op = ops_[o];
            if (op.kind == AnimOp::Hide) { if (op.hit) vis = false; }
            else if (op.kind == AnimOp::Show) { if (op.hit) vis = true; }
            else m = mul(m, op.m);
        }
        p.cur = m;
        p.visible = vis;
        if (!p.havePrev) { p.prev = p.cur; p.prevVisible = vis; p.havePrev = true; }
        p.moved = vis != p.prevVisible;
        for (int k = 0; k < 16 && !p.moved; ++k) p.moved = std::fabs(p.cur.m[k] - p.prev.m[k]) >= 1e-7;
    }
    for (Binding& b : bindings_) b.changed = false;
    first_ = false;
}

}  // namespace objmodel
