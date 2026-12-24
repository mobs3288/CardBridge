#include "export/GarmentSway.h"

#include "assemble/Scene.h"
#include "export/PmxPhysics.h"   // PhysicsChainBones, PmxRotationFromYAxis
#include "pmx/BoneAliases.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace cardbridge::exporter {

// How much of a hem vertex's skin share moves into the sway bone at the very bottom of the garment
// (ramped to zero at the sway line, so the seam between swaying and rigid cloth has no crease).
static constexpr float kSwayMix = 0.45f;
// The sway line: the garment sways below this fraction of its own height, so a jacket's hem moves
// and its shoulders do not.
static constexpr float kSwayLine = 0.55f;
// The joint's envelope, radians: symmetric budgets except the twist axis (tight) and the fold axis,
// which is a one-sided zero stop on the gravity side - the garment can kick outward, never droop.
static constexpr float kSwayFlex = 0.18f;
static constexpr float kSwayTwist = 0.08f;
// The hold spring: soft enough to slosh (MMD's 120 Hz solver stays clean), sized from the link's
// own inertia below.
static constexpr float kSwayOmega = 5.0f;
static constexpr float kSwayMass = 0.10f;
static constexpr float kSwayDamping = 0.85f;

static Vec3 normalizeSafe(Vec3 v, Vec3 fallback) {
    const float l = std::sqrt(v.x * v.x + v.y * v.y + v.z * v.z);
    if (l > 1e-6f) { v.x /= l; v.y /= l; v.z /= l; return v; }
    return fallback;
}
static float lengthOf(Vec3 v) { return std::sqrt(v.x * v.x + v.y * v.y + v.z * v.z); }
static Vec3 cross3(Vec3 a, Vec3 b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
static float dot3(Vec3 a, Vec3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
static float clampF(float v, float lo, float hi) { return std::min(hi, std::max(lo, v)); }

// A limb bone (arm, leg, neck, head...): cloth skinned to it belongs to that limb, not to the torso the
// sway bone hangs from. The semantic identity comes from the shared alias registry, so this covers every
// rig the rest of the pipeline understands, not just the Koikatsu names.
static bool IsLimbBone(const std::string& name) {
    const pmx::BoneIdentity id = pmx::IdentifyBone(name);
    if (!id.valid) return false;
    static const char* const kLimb[] = {"neck", "head", "shoulder", "arm", "arm_twist", "elbow", "wrist", "hand",
                                       "leg", "knee", "ankle", "toe"};
    for (const char* c : kLimb) if (id.canonical == c) return true;
    return false;
}

// World directions of a joint frame's local axes from its Euler angles (the convention of the
// physics exporter: R = Ry(y)*Rx(x)*Rz(z); the columns are the world framings of local X, Y, Z).
static void EulerAxes(float x, float y, float z, Vec3& X, Vec3& Y, Vec3& Z) {
    const float cx = std::cos(x), sx = std::sin(x), cy = std::cos(y), sy = std::sin(y), cz = std::cos(z), sz = std::sin(z);
    X = {cy * cz + sy * sx * sz, cx * sz, -sy * cz + cy * sx * sz};
    Y = {-cy * sz + sy * sx * cz, cx * cz, sy * sz + cy * sx * cz};
    Z = {sy * cx, -sx, cy * cx};
}

namespace {

struct PartSway {
    const assemble::ScenePart* part = nullptr;
    int anchorBone = -1;   // the body bone holding the garment's upper half
    Vec3 pivot;            // scene units
    Vec3 bendDir = {0, -1, 0};   // unit, pivot -> lower centroid
    float reach = 0.1f;    // pivot -> lower centroid, scene units
    float pivotY = 0;      // the sway line height, scene units
    float minY = 0;        // the garment's lowest point, scene units
    size_t lowerVerts = 0;
};

} // namespace

void AddGarmentSway(const assemble::Scene& scene, pmx::Model& model, float scale, const std::vector<int>& meshBase) {
    // Every bone a game chain already drives: a garment whose cloth is already simulated is left alone.
    std::set<int> chained;
    for (const auto& ch : scene.chains) {
        if (ch.bones.size() < 2) continue;
        for (int b : PhysicsChainBones(scene, ch)) chained.insert(b);
    }
    std::vector<char> limb(scene.bones.size(), 0);
    for (size_t i = 0; i < scene.bones.size(); ++i) limb[i] = IsLimbBone(scene.bones[i].name) ? 1 : 0;

    std::vector<PartSway> wanted;
    for (const auto& part : scene.parts) {
        if (!part.includeInExport || !part.garment) continue;
        if (part.id.rfind("outfit", 0) != 0) continue;
        // Tight garments do not hang: gloves, socks and both shoe layers wrap the limb.
        const std::string& id = part.id;
        if (id.find("glove") != std::string::npos || id.find("sock") != std::string::npos || id.find("shoe") != std::string::npos) continue;

        float minY = 1e30f, maxY = -1e30f;
        bool chainedPart = false;
        for (int mi : part.meshes) {
            const auto& mesh = scene.meshes[static_cast<size_t>(mi)];
            for (const auto& v : mesh.vertices) {
                float wsum = 0.0f;
                for (int k = 0; k < 4; ++k) {
                    if (v.weight[k] <= 0.0f) continue;
                    wsum += v.weight[k];
                    if (chained.count(v.bone[k])) chainedPart = true;
                }
                if (wsum <= 0.0f) continue;
                minY = std::min(minY, v.pos.y);
                maxY = std::max(maxY, v.pos.y);
            }
        }
        if (chainedPart) continue;
        const float extent = maxY - minY;
        if (extent < 0.12f) continue;   // nothing long enough to hang (scene units are metres)
        const float pivotY = minY + kSwayLine * extent;

        std::map<int, float> upperWeight;
        Vec3 lowerSum{};
        Vec3 bandSum{};
        size_t lowerCount = 0, bandCount = 0;
        for (int mi : part.meshes) {
            for (const auto& v : scene.meshes[static_cast<size_t>(mi)].vertices) {
                float wsum = 0.0f;
                for (int k = 0; k < 4; ++k) if (v.weight[k] > 0.0f) wsum += v.weight[k];
                if (wsum <= 0.0f) continue;
                if (v.pos.y >= pivotY) {
                    for (int k = 0; k < 4; ++k)
                        if (v.weight[k] > 0.0f && static_cast<size_t>(v.bone[k]) < limb.size() && !limb[v.bone[k]])
                            upperWeight[v.bone[k]] += v.weight[k];
                } else {
                    lowerSum = lowerSum + v.pos;
                    ++lowerCount;
                    if (v.pos.y >= pivotY - 0.1f * extent) { bandSum = bandSum + v.pos; ++bandCount; }
                }
            }
        }
        if (lowerCount < 80) continue;   // too little cloth below the line to be worth a bone
        int anchor = -1;
        float bestW = 0.0f;
        for (const auto& [b, w] : upperWeight) if (w > bestW) { bestW = w; anchor = b; }
        if (anchor < 0 || static_cast<size_t>(anchor) >= model.bones.size()) continue;

        PartSway ps;
        ps.part = &part;
        ps.anchorBone = anchor;
        ps.pivotY = pivotY;
        ps.minY = minY;
        ps.lowerVerts = lowerCount;
        const Vec3 lowerC = lowerSum * (1.0f / static_cast<float>(lowerCount));
        const Vec3 bandC = bandCount > 0 ? bandSum * (1.0f / static_cast<float>(bandCount)) : lowerC;
        ps.pivot = {bandC.x, pivotY, bandC.z};
        const Vec3 d = {lowerC.x - ps.pivot.x, lowerC.y - ps.pivot.y, lowerC.z - ps.pivot.z};
        ps.bendDir = normalizeSafe(d, {0, -1, 0});
        ps.reach = std::max(lengthOf(d), 0.05f);
        wanted.push_back(ps);
    }
    if (wanted.empty()) return;

    for (const auto& ps : wanted) {
        const Vec3 pivot = ps.pivot * scale;
        const float reach = ps.reach * scale;
        const float radius = clampF(reach * 0.3f, 0.02f * scale, 0.3f * scale);

        pmx::Bone nb;
        nb.name = ps.part->id + " sway";
        nb.nameEn = nb.name;
        nb.position = pivot;
        nb.parent = ps.anchorBone;   // childed at the body bone holding the upper half, at the sway line
        nb.flags = 0x0006;           // rotatable, translatable: solved with the skeleton, never shown or operable
        nb.tailBone = -1;
        nb.tailOffset = {0, 0, 0};
        const int swayBone = static_cast<int>(model.bones.size());
        model.bones.push_back(std::move(nb));

        // A kinematic anchor welded to the body bone at the pivot (like a hair chain's root body), plus one
        // dynamic body on the sway bone. Both in group 1 with an empty mask: the sway never shoves anything,
        // it answers only to its own joint spring.
        pmx::RigidBody anchor;
        anchor.name = ps.part->id + " sway anchor";
        anchor.nameEn = anchor.name;
        anchor.bone = ps.anchorBone;
        anchor.group = 1;
        anchor.mask = 0;
        anchor.mode = 0;
        anchor.shape = 0;   // sphere
        anchor.size = {radius * 1.5f, 0, 0};
        anchor.position = pivot;
        anchor.mass = 1.0f;
        anchor.moveDamping = anchor.rotDamping = 0.0f;
        const int anchorBody = static_cast<int>(model.rigidBodies.size());
        model.rigidBodies.push_back(std::move(anchor));

        pmx::RigidBody rb;
        rb.name = ps.part->id + " sway";
        rb.nameEn = rb.name;
        rb.bone = swayBone;
        rb.group = 1;
        rb.mask = 0;
        rb.mode = 1;
        const float cyl = std::max(0.0f, reach - 2.0f * radius);
        rb.shape = cyl > 1e-5f ? 2 : 0;
        rb.size = {radius, rb.shape == 2 ? cyl : 0.0f, 0};
        rb.position = pivot + ps.bendDir * (reach * 0.5f);
        if (rb.shape == 2) rb.rotation = PmxRotationFromYAxis(ps.bendDir);
        rb.mass = kSwayMass;
        rb.moveDamping = rb.rotDamping = kSwayDamping;
        rb.friction = 0.0f;
        const int swayBody = static_cast<int>(model.rigidBodies.size());
        const Vec3 bodyRotation = rb.rotation;
        model.rigidBodies.push_back(std::move(rb));

        pmx::Joint j;
        j.name = ps.part->id + " sway";
        j.nameEn = j.name;
        j.bodyA = anchorBody;
        j.bodyB = swayBody;
        j.position = pivot;
        j.rotation = bodyRotation;
        j.moveLower = {0, 0, 0};
        j.moveUpper = {0, 0, 0};
        {
            const Vec3 seg = ps.bendDir;
            const Vec3 g = {0, -1, 0};
            const Vec3 fold = normalizeSafe(cross3(seg, g), {1, 0, 0});
            Vec3 bfX, bfY, bfZ;
            EulerAxes(j.rotation.x, j.rotation.y, j.rotation.z, bfX, bfY, bfZ);
            const Vec3* bf[3] = {&bfX, &bfY, &bfZ};
            int twistAxis = 0;
            float bestTwist = -1.0f;
            for (int a = 0; a < 3; ++a) {
                const float s = std::fabs(dot3(*bf[a], seg));
                if (s > bestTwist) { bestTwist = s; twistAxis = a; }
            }
            float score[3];
            for (int a = 0; a < 3; ++a) score[a] = std::fabs(dot3(*bf[a], fold));
            const float scoreMax = std::max(score[0], std::max(score[1], score[2]));
            float lo[3] = {0, 0, 0}, hi[3] = {0, 0, 0};
            for (int a = 0; a < 3; ++a) {
                if (a == twistAxis) { lo[a] = -kSwayTwist; hi[a] = kSwayTwist; continue; }
                if (scoreMax < 1e-4f || score[a] < 0.3f * scoreMax) { lo[a] = -kSwayFlex; hi[a] = kSwayFlex; continue; }
                // The fold axis: +rotation either increases the hang (gravity side: pinned at zero) or fights it.
                if (dot3(*bf[a], fold) > 0.0f) { lo[a] = -kSwayFlex; hi[a] = 0.0f; } else { lo[a] = 0.0f; hi[a] = kSwayFlex; }
            }
            j.rotLower = {lo[0], lo[1], lo[2]};
            j.rotUpper = {hi[0], hi[1], hi[2]};
            const float inertia = kSwayMass * reach * reach + kSwayMass * radius * radius;
            // A floor keeps a short link from becoming a free pendulum (its inertia alone is tiny); the cap keeps
            // MMD's 120 Hz solver clean.
            const float bend = clampF(kSwayOmega * kSwayOmega * inertia, 1.0f, 2500.0f);
            j.springRot = {bend, bend, bend};
        }
        model.joints.push_back(std::move(j));

        // Re-weight: a hem vertex gives up a ramped share of every influence to the sway bone. The share is
        // merged into an existing sway slot when the vertex already has one; a full four-influence vertex
        // hands it back to its largest influence instead (the old garment-sway rule).
        for (int mi : ps.part->meshes) {
            const int base = (mi >= 0 && static_cast<size_t>(mi) < meshBase.size()) ? meshBase[static_cast<size_t>(mi)] : -1;
            if (base < 0) continue;
            const auto& mesh = scene.meshes[static_cast<size_t>(mi)];
            for (size_t vi = 0; vi < mesh.vertices.size(); ++vi) {
                const float y = mesh.vertices[vi].pos.y;
                if (y >= ps.pivotY) continue;
                const float t = clampF((ps.pivotY - y) / std::max(ps.pivotY - ps.minY, 1e-5f), 0.0f, 1.0f);
                const float mix = kSwayMix * t;
                if (mix <= 0.0f) continue;
                pmx::Vertex& v = model.vertices[static_cast<size_t>(base + static_cast<int>(vi))];
                float share = 0.0f;
                for (int k = 0; k < 4; ++k) {
                    if (v.weight[k] <= 0.0f) continue;
                    // Limb influences stay with their limb: a sleeve hem must not be pulled by a chest-anchored sway.
                    if (static_cast<size_t>(v.bone[k]) < limb.size() && limb[v.bone[k]]) continue;
                    const float s = v.weight[k] * mix;
                    v.weight[k] -= s;
                    share += s;
                }
                if (share <= 0.0f) continue;
                bool merged = false;
                for (int k = 0; k < 4; ++k) {
                    if (v.bone[k] == swayBone && v.weight[k] > 0.0f) { v.weight[k] += share; merged = true; break; }
                }
                if (!merged) {
                    int free = -1;
                    for (int k = 0; k < 4; ++k) if (v.weight[k] <= 0.0f) { free = k; break; }
                    if (free >= 0) {
                        v.bone[free] = swayBone;
                        v.weight[free] = share;
                    } else {
                        int best = 0;
                        for (int k = 1; k < 4; ++k) if (v.weight[k] > v.weight[best]) best = k;
                        v.weight[best] += share;
                    }
                }
            }
        }

        if (std::getenv("CARDBRIDGE_DEBUG_SWAY"))
            std::fprintf(stderr, "sway: %s anchor=%s pivot=(%.3f %.3f %.3f) reach=%.3f verts=%zu\n", ps.part->id.c_str(),
                         scene.bones[static_cast<size_t>(ps.anchorBone)].name.c_str(),
                         ps.pivot.x, ps.pivot.y, ps.pivot.z, ps.reach, ps.lowerVerts);
    }
}

} // namespace cardbridge::exporter
