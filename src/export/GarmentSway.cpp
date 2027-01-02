#include "export/GarmentSway.h"

#include "assemble/Scene.h"
#include "export/PmxPhysics.h"   // PhysicsChainBones, PmxRotationFromYAxis, ApplyLegFollowToBone
#include "pmx/BoneAliases.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace cardbridge::exporter {

// How many links the synthesized chain has from the sway line to the hem: cloth bends along its
// height, a single hinge only swings it rigidly.
static constexpr int kSwayLinks = 3;
// How much of a hem vertex's skin share moves into the sway chain at the very bottom (ramped to
// zero at the sway line, so the seam between swaying and rigid cloth has no crease).
static constexpr float kSwayMix = 0.45f;
// The sway line: the garment sways below this fraction of its own height, so a jacket's hem moves
// and its shoulders do not.
static constexpr float kSwayLine = 0.55f;
// Per-link envelope, radians: symmetric budgets except the twist axis (tight) and the fold axis,
// which is a one-sided zero stop on the gravity side - the garment can kick outward, never droop.
static constexpr float kSwayFlex = 0.15f;
static constexpr float kSwayTwist = 0.06f;
// The hold spring: soft enough to slosh (MMD's 120 Hz solver stays clean), sized from the link's
// own inertia below.
static constexpr float kSwayOmega = 5.0f;
static constexpr float kSwayMass = 0.10f;
static constexpr float kSwayDamping = 0.85f;
// A skin-tight garment (bra, shorts, tights, bodysuit) sits on the body surface; it is not hanging cloth.
// Giving its lower half a physics pendulum tears it off the skin in motion and the body pushes through it.
// Hanging cloth (a cape, coat or skirt) keeps a clear air gap from the body; the median lower vertex's
// distance to the body surface is below this bound for a garment that hugs the skin, above it for cloth.
static constexpr float kBodyHugDistance = 0.010f;   // metres

static Vec3 normalizeSafe(Vec3 v, Vec3 fallback) {
    const float l = std::sqrt(v.x * v.x + v.y * v.y + v.z * v.z);
    if (l > 1e-6f) { v.x /= l; v.y /= l; v.z /= l; return v; }
    return fallback;
}
static float lengthOf(Vec3 v) { return std::sqrt(v.x * v.x + v.y * v.y + v.z * v.z); }
static Vec3 cross3(Vec3 a, Vec3 b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
static float dot3(Vec3 a, Vec3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
static float clampF(float v, float lo, float hi) { return std::min(hi, std::max(lo, v)); }

// A limb bone (arm, leg, neck, head...): cloth skinned to it belongs to that limb, not to the torso
// the sway chain hangs from. The semantic identity comes from the shared alias registry, and a
// bone inherits limb-ness from its ancestors (cf_s_arm01 sits under cf_j_arm00).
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
    int anchorBone = -1;             // the body bone holding the garment's upper half
    float pivotY = 0;               // the sway line height, scene units
    float minY = 0;                 // the garment's lowest point, scene units
    Vec3 pivot;                    // scene units
    size_t lowerVerts = 0;
    std::vector<Vec3> linkPos;      // per link: its head, scene units (descending)
    std::vector<float> linkLen;     // per link: head to the next head (the last one to the hem)
};

// The body surface (the body part and the hidden under pieces that hold masked skin), bucketed into cells
// of the hug distance. One query checks whether a point lies within that distance of any body vertex.
struct BodyProximity {
    float cell = kBodyHugDistance;
    Vec3 origin{0, 0, 0};
    std::map<std::array<int, 3>, std::vector<Vec3>> cells;

    void build(const assemble::Scene& scene) {
        std::vector<Vec3> pts;
        for (const auto& p : scene.parts) {
            const bool body = p.id == "body" || (p.underPiece && p.underOf == "body");
            if (!body) continue;
            for (int mi : p.meshes) {
                if (mi < 0 || static_cast<size_t>(mi) >= scene.meshes.size()) continue;
                for (const auto& v : scene.meshes[static_cast<size_t>(mi)].vertices) {
                    if (!std::isfinite(v.pos.x) || !std::isfinite(v.pos.y) || !std::isfinite(v.pos.z)) continue;
                    pts.push_back(v.pos);
                }
            }
        }
        if (pts.empty()) return;
        origin = pts.front();
        for (const Vec3& p : pts) {
            origin.x = std::min(origin.x, p.x);
            origin.y = std::min(origin.y, p.y);
            origin.z = std::min(origin.z, p.z);
        }
        for (const Vec3& p : pts) {
            const std::array<int, 3> k{static_cast<int>(std::floor((p.x - origin.x) / cell)),
                                       static_cast<int>(std::floor((p.y - origin.y) / cell)),
                                       static_cast<int>(std::floor((p.z - origin.z) / cell))};
            cells[k].push_back(p);
        }
    }
    bool empty() const { return cells.empty(); }
    bool within(Vec3 p, float dist) const {
        if (cells.empty()) return false;
        const int cx = static_cast<int>(std::floor((p.x - origin.x) / cell));
        const int cy = static_cast<int>(std::floor((p.y - origin.y) / cell));
        const int cz = static_cast<int>(std::floor((p.z - origin.z) / cell));
        const int reach = std::max(1, static_cast<int>(std::ceil(dist / cell)));
        const float d2 = dist * dist;
        for (int dz = -reach; dz <= reach; ++dz)
            for (int dy = -reach; dy <= reach; ++dy)
                for (int dx = -reach; dx <= reach; ++dx) {
                    auto it = cells.find({cx + dx, cy + dy, cz + dz});
                    if (it == cells.end()) continue;
                    for (const Vec3& q : it->second) {
                        const float dx = q.x - p.x, dy = q.y - p.y, dz = q.z - p.z;
                        if (dx * dx + dy * dy + dz * dz <= d2) return true;
                    }
                }
        return false;
    }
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
    for (size_t i = 0; i < scene.bones.size(); ++i)
        // A bone is limb when it or any ancestor is one: the alias registry knows cf_j_arm00, and
        // cf_s_arm01 sits three levels under it - matching exact names alone would miss it.
        for (int b = static_cast<int>(i); b >= 0 && static_cast<size_t>(b) < scene.bones.size(); b = scene.bones[static_cast<size_t>(b)].parent)
            if (IsLimbBone(scene.bones[static_cast<size_t>(b)].name)) { limb[i] = 1; break; }

    BodyProximity body;
    body.build(scene);
    const bool swayDbg = std::getenv("CARDBRIDGE_DEBUG_SWAY") != nullptr;

    std::vector<PartSway> wanted;
    for (const auto& part : scene.parts) {
        if (!part.includeInExport || !part.garment) continue;
        // Nothing is decided by the slot's name: a mod can wear a long coat in the socks slot (it happened),
        // so what hangs is judged from the cloth itself - its geometry and the bones that move it.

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
        Vec3 lowerSum{}, bandSum{};
        size_t lowerCount = 0, bandCount = 0;
        std::vector<Vec3> lowerPos;
        for (int mi : part.meshes) {
            for (const auto& v : scene.meshes[static_cast<size_t>(mi)].vertices) {
                float wsum = 0.0f;
                int dom = 0;
                for (int k = 0; k < 4; ++k) {
                    if (v.weight[k] <= 0.0f) continue;
                    wsum += v.weight[k];
                    if (v.weight[k] > v.weight[dom]) dom = k;
                }
                if (wsum <= 0.0f) continue;
                if (v.pos.y >= pivotY) {
                    for (int k = 0; k < 4; ++k)
                        if (v.weight[k] > 0.0f && static_cast<size_t>(v.bone[k]) < limb.size() && !limb[v.bone[k]])
                            upperWeight[v.bone[k]] += v.weight[k];
                } else {
                    // Only cloth that hangs from the torso counts: a real sock is dominated by its leg
                    // (a limb, skipped), a jacket worn in the socks slot is dominated by the torso.
                    if (static_cast<size_t>(v.bone[dom]) < limb.size() && limb[v.bone[dom]]) continue;
                    lowerSum = lowerSum + v.pos;
                    lowerPos.push_back(v.pos);
                    ++lowerCount;
                    if (v.pos.y >= pivotY - 0.1f * extent) { bandSum = bandSum + v.pos; ++bandCount; }
                }
            }
        }
        if (lowerCount < 80) continue;   // too little cloth below the line to be worth a chain
        // Skin-tight garments (a bra, shorts, tights, bodysuit) are a second skin, not hanging cloth: their
        // lower half hugs the body surface, so a swaying hem leaves the skin it covers and exposes it in motion.
        // Measured from geometry alone - at least half the lower vertices within the hug distance of the body.
        if (!body.empty()) {
            size_t hugging = 0;
            for (const Vec3& p : lowerPos) if (body.within(p, kBodyHugDistance)) ++hugging;
            if (hugging * 2 >= lowerCount) {
                if (swayDbg)
                    std::fprintf(stderr, "sway: %s skipped (skin-tight: %zu/%zu lower verts within %.1f mm of the body)\n",
                                 part.id.c_str(), hugging, lowerCount, kBodyHugDistance * 1000.0f);
                continue;
            }
        }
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
        // The chain runs straight down from the sway line; the length is the cloth's own drop.
        const float drop = pivotY - minY;
        for (int k = 0; k < kSwayLinks; ++k) {
            const float top = pivotY - drop * static_cast<float>(k) / kSwayLinks;
            const float bottom = pivotY - drop * static_cast<float>(k + 1) / kSwayLinks;
            ps.linkPos.push_back({ps.pivot.x, top, ps.pivot.z});
            ps.linkLen.push_back(std::max(top - bottom, 0.01f));
        }
        wanted.push_back(std::move(ps));
    }
    if (wanted.empty()) return;

    for (const auto& ps : wanted) {
        const Vec3 pivot = ps.pivot * scale;
        const float drop = (ps.pivotY - ps.minY) * scale;
        const float radius = clampF(drop * 0.15f, 0.02f * scale, 0.3f * scale);

        // The kinematic anchor on the torso bone at the sway line, welded to link 0 (translation rigid).
        pmx::RigidBody anchor;
        anchor.name = ps.part->id + " sway anchor";
        anchor.nameEn = anchor.name;
        anchor.bone = ps.anchorBone;
        anchor.group = 1;
        anchor.mask = 0;
        anchor.mode = 0;
        anchor.shape = 0;
        anchor.size = {radius * 1.5f, 0, 0};
        anchor.position = pivot;
        anchor.mass = 1.0f;
        anchor.moveDamping = anchor.rotDamping = 0.0f;
        const int anchorBody = static_cast<int>(model.rigidBodies.size());
        model.rigidBodies.push_back(std::move(anchor));

        std::vector<int> swayBone(kSwayLinks, -1);
        std::vector<int> swayBody(kSwayLinks, -1);
        int prevBone = ps.anchorBone;
        for (int k = 0; k < kSwayLinks; ++k) {
            pmx::Bone nb;
            nb.name = ps.part->id + " sway " + std::to_string(k);
            nb.nameEn = nb.name;
            nb.position = ps.linkPos[static_cast<size_t>(k)] * scale;
            nb.parent = prevBone;   // link 0 childed at the torso bone holding the upper half
            nb.flags = 0x0006;      // rotatable, translatable: solved with the skeleton, never shown
            nb.tailBone = -1;
            nb.tailOffset = {0, 0, 0};
            const std::string linkName = nb.name;
            swayBone[k] = static_cast<int>(model.bones.size());
            prevBone = swayBone[k];
            const Vec3 head = nb.position;
            model.bones.push_back(std::move(nb));

            // One capsule per link along the chain, in group 1 with an empty mask: the chain answers
            // only to its own joint springs, it never shoves anything.
            pmx::RigidBody rb;
            rb.name = linkName;
            rb.nameEn = rb.name;
            rb.bone = swayBone[k];
            rb.group = 1;
            rb.mask = 0;
            rb.mode = 1;
            const float len = ps.linkLen[static_cast<size_t>(k)] * scale;
            const float cyl = std::max(0.0f, len - 2.0f * radius);
            rb.shape = cyl > 1e-5f ? 2 : 0;
            rb.size = {radius, rb.shape == 2 ? cyl : 0.0f, 0};
            rb.position = head + Vec3{0, -len * 0.5f, 0};
            if (rb.shape == 2) rb.rotation = PmxRotationFromYAxis({0, -1, 0});
            rb.mass = kSwayMass;
            rb.moveDamping = rb.rotDamping = kSwayDamping;
            rb.friction = 0.0f;
            swayBody[k] = static_cast<int>(model.rigidBodies.size());
            model.rigidBodies.push_back(std::move(rb));
        }

        // One joint per link: link 0 to the anchor, then link k to link k-1.
        for (int k = 0; k < kSwayLinks; ++k) {
            pmx::Joint j;
            j.name = ps.part->id + " sway " + std::to_string(k);
            j.nameEn = j.name;
            j.bodyA = k == 0 ? anchorBody : swayBody[static_cast<size_t>(k - 1)];
            j.bodyB = swayBody[static_cast<size_t>(k)];
            j.position = ps.linkPos[static_cast<size_t>(k)] * scale;
            j.rotation = model.rigidBodies[static_cast<size_t>(j.bodyB)].rotation;
            j.moveLower = j.moveUpper = {0, 0, 0};
            const Vec3 seg = {0, -1, 0};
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
            // The spring carries the links below this joint: their mass gives the swing rate.
            const float arm = ps.linkLen[static_cast<size_t>(k)] * scale * static_cast<float>(kSwayLinks - k) * 0.5f;
            const float inertia = kSwayMass * arm * arm + kSwayMass * radius * radius;
            const float bend = clampF(kSwayOmega * kSwayOmega * inertia, 1.0f, 2500.0f);
            j.springRot = {bend, bend, bend};
            model.joints.push_back(std::move(j));
        }

        // The hem follows the thigh it hangs over (MMD's 付与), exactly like a skirt's chain root: posed
        // legs carry the coat with them instead of passing through it. Link 0 is the chain's root.
        const bool legFollow = ApplyLegFollowToBone(scene, model, swayBone[0], ps.pivot, ps.minY);

        // Re-weight: a hem vertex gives up a ramped share of every influence to the link whose band it
        // falls in. The share merges into an existing sway slot when the vertex already has one; a full
        // four-influence vertex hands it back to its largest influence instead (the old garment rule).
        const float band = std::max(ps.pivotY - ps.minY, 1e-5f) / kSwayLinks;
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
                const int link = std::min(kSwayLinks - 1, static_cast<int>(t * kSwayLinks));
                const int target = swayBone[static_cast<size_t>(link)];
                pmx::Vertex& v = model.vertices[static_cast<size_t>(base + static_cast<int>(vi))];
                float share = 0.0f;
                for (int k = 0; k < 4; ++k) {
                    if (v.weight[k] <= 0.0f) continue;
                    // Limb influences stay with their limb: a sleeve hem must not be pulled by a torso chain.
                    if (static_cast<size_t>(v.bone[k]) < limb.size() && limb[v.bone[k]]) continue;
                    const float s = v.weight[k] * mix;
                    v.weight[k] -= s;
                    share += s;
                }
                if (share <= 0.0f) continue;
                bool merged = false;
                for (int k = 0; k < 4; ++k) {
                    if (v.bone[k] == target && v.weight[k] > 0.0f) { v.weight[k] += share; merged = true; break; }
                }
                if (!merged) {
                    int free = -1;
                    for (int k = 0; k < 4; ++k) if (v.weight[k] <= 0.0f) { free = k; break; }
                    if (free >= 0) {
                        v.bone[free] = target;
                        v.weight[free] = share;
                    } else {
                        int best = 0;
                        for (int k = 1; k < 4; ++k) if (v.weight[k] > v.weight[best]) best = k;
                        v.weight[best] += share;
                    }
                }
            }
        }

        if (swayDbg)
            std::fprintf(stderr, "sway: %s anchor=%s pivot=(%.3f %.3f %.3f) links=%d drop=%.3f verts=%zu legFollow=%d\n", ps.part->id.c_str(),
                         scene.bones[static_cast<size_t>(ps.anchorBone)].name.c_str(),
                         ps.pivot.x, ps.pivot.y, ps.pivot.z, kSwayLinks, ps.pivotY - ps.minY, ps.lowerVerts, legFollow ? 1 : 0);
    }
}

} // namespace cardbridge::exporter
