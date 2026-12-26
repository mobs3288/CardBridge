#include "assemble/AutoCloth.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace cardbridge::assemble {

namespace {

Vec3 sub(Vec3 a, Vec3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
float dot(Vec3 a, Vec3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
float len(Vec3 v) { return std::sqrt(dot(v, v)); }
float dist2(Vec3 a, Vec3 b) { const Vec3 d = sub(a, b); return dot(d, d); }
float clamp01(float v) { return std::min(1.0f, std::max(0.0f, v)); }
float smooth01(float t) { t = clamp01(t); return t * t * (3.0f - 2.0f * t); }

// A limb bone (arm, leg, neck, head...): cloth tied to one belongs to that limb, not to the body.
// Matched on the Koikatsu rig's standard name stems, so no slot or category name is involved.
bool LimbBoneName(const std::string& name) {
    std::string s;
    s.reserve(name.size());
    for (char c : name) s.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    static const char* const kKeys[] = {"arm", "hand", "shoulder", "elbow", "wrist", "clav", "thigh", "leg", "knee", "ankle", "foot", "toe", "neck", "head"};
    for (const char* k : kKeys) if (s.find(k) != std::string::npos) return true;
    return false;
}

// The leg family alone. A garment cluster rooted on a leg bone is body-fit legwear (tights, stockings,
// trousers): it is skinned down the leg and spans the knee, so its own bones pose it - never a swaying
// cloth panel. Sleeves really do hang from arm bones, so arms stay eligible.
bool LegBoneName(const std::string& name) {
    std::string s;
    s.reserve(name.size());
    for (char c : name) s.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    static const char* const kKeys[] = {"thigh", "leg", "knee", "ankle", "foot", "toe"};
    for (const char* k : kKeys) if (s.find(k) != std::string::npos) return true;
    return false;
}

int nearestRigBone(const Scene& scene, Vec3 p) {
    int best = -1;
    float bestD = 1e30f;
    for (size_t i = 0; i < scene.bones.size(); ++i) {
        if (scene.bones[i].source != "rig") continue;
        // Hit spheres are collision proxies, not the joint cloth is tied to: anchoring on one
        // measures every vertex at arm's length from the chest and calls a glove hanging cloth.
        if (scene.bones[i].name.find("cf_hit") != std::string::npos) continue;
        const float d = dist2(p, scene.bones[i].pos);
        if (d < bestD) { bestD = d; best = static_cast<int>(i); }
    }
    return best;
}

// Synthetic bone rest orientation inherits its parent's rotation so Reshape
// (which preserves parent-relative offsets) and pose keep the garment's
// silhouette. An identity rotation here shears the chain when the body is
// reshaped or posed.
Mat4 worldFor(Vec3 pos, const Scene& scene, int parent) {
    Mat4 w;
    if (parent >= 0 && static_cast<size_t>(parent) < scene.bones.size()) {
        const Mat4& p = scene.bones[static_cast<size_t>(parent)].world;
        for (int idx : {0, 1, 2, 4, 5, 6, 8, 9, 10}) w.m[idx] = p.m[idx];
    }
    w.m[3] = pos.x; w.m[7] = pos.y; w.m[11] = pos.z;
    w.m[12] = w.m[13] = w.m[14] = 0.0f; w.m[15] = 1.0f;
    return w;
}

} // namespace

int SynthesizeAutoCloth(Scene& scene, const std::function<void(const std::string&)>& log) {
    if (std::getenv("CARDBRIDGE_NO_AUTO_CLOTH")) return 0;
    if (const char* ac = std::getenv("CARDBRIDGE_AUTO_CLOTH"); ac && std::string(ac) == "0") return 0;
    if (scene.bones.empty() || scene.meshes.empty()) return 0;

    std::set<std::string> hasAuthored;
    for (const auto& ch : scene.chains) hasAuthored.insert(ch.part);
    const bool dbg = std::getenv("CARDBRIDGE_DEBUG_CLOTH") != nullptr;
    if (dbg) {
        for (size_t ci = 0; ci < scene.chains.size(); ++ci) {
            const SceneChain& ch = scene.chains[ci];
            std::fprintf(stderr, "clothdbg CHAIN[%zu] part=%s name=%s own=%d auto=%d damp=%.3f elas=%.3f stiff=%.3f inert=%.3f rad=%.3f grav(%.2f %.2f %.2f) bones=", ci, ch.part.c_str(), ch.name.c_str(), ch.characterOwn ? 1 : 0, ch.autoCloth ? 1 : 0,
                         ch.damping, ch.elasticity, ch.stiffness, ch.inert, ch.radius, ch.gravity.x, ch.gravity.y, ch.gravity.z);
            for (int b : ch.bones)
                std::fprintf(stderr, " %s", b >= 0 && static_cast<size_t>(b) < scene.bones.size() ? scene.bones[static_cast<size_t>(b)].name.c_str() : "?");
            std::fprintf(stderr, "\n");
        }
    }
    // Limb-ness inherited down the hierarchy (cf_s_arm01 sits under cf_j_arm00): cloth anchored on a
    // limb belongs to that limb, whatever slot it wears.
    std::vector<char> limb(scene.bones.size(), 0);
    for (size_t i = 0; i < scene.bones.size(); ++i)
        for (int b = static_cast<int>(i); b >= 0 && static_cast<size_t>(b) < scene.bones.size(); b = scene.bones[static_cast<size_t>(b)].parent)
            if (LimbBoneName(scene.bones[static_cast<size_t>(b)].name)) { limb[i] = 1; break; }
    // Leg-family bones, inherited down the hierarchy too (cf_s_thigh01 hangs under the thigh joint).
    std::vector<char> leg(scene.bones.size(), 0);
    for (size_t i = 0; i < scene.bones.size(); ++i)
        for (int b = static_cast<int>(i); b >= 0 && static_cast<size_t>(b) < scene.bones.size(); b = scene.bones[static_cast<size_t>(b)].parent)
            if (LegBoneName(scene.bones[static_cast<size_t>(b)].name)) { leg[i] = 1; break; }
    // The limb group of every bone: its topmost limb ancestor, or -1 for the body. A chain rooted on a bone
    // inherits that bone's rigid transform, so only vertices whose own dominant bone is in the same limb
    // group can follow the chain 1:1 - anything else (a coat's torso panel next to a sleeve) keeps its
    // authored skinning and stays exactly as it looks with auto cloth off.
    std::vector<int> limbRoot(scene.bones.size(), -1);
    for (size_t i = 0; i < scene.bones.size(); ++i)
        for (int b = static_cast<int>(i); b >= 0 && static_cast<size_t>(b) < scene.bones.size(); b = scene.bones[static_cast<size_t>(b)].parent)
            if (limb[static_cast<size_t>(b)]) limbRoot[i] = b;

    int chainsMade = 0, bonesMade = 0, partsPatched = 0;

    for (size_t pi = 0; pi < scene.parts.size(); ++pi) {
        ScenePart& part = scene.parts[pi];
        if (part.underPiece || part.nudeSwitch) continue;
        if (part.group != "Accessories" && part.group != "Outfit") continue;
        if (dbg) {
            // Full inventory: every garment/accessory part, its authored chains and skinning bones, so a
            // missing or unexpected chain can be traced to the data that caused it.
            size_t nv = 0, bc[8] = {};
            std::map<int, float> domW;
            Vec3 lo{1e30f, 1e30f, 1e30f}, hi{-1e30f, -1e30f, -1e30f};
            for (int mi : part.meshes) {
                if (mi < 0 || static_cast<size_t>(mi) >= scene.meshes.size()) continue;
                const auto& m = scene.meshes[static_cast<size_t>(mi)];
                for (const auto& v : m.vertices) {
                    ++nv;
                    lo.x = std::min(lo.x, v.pos.x); lo.y = std::min(lo.y, v.pos.y); lo.z = std::min(lo.z, v.pos.z);
                    hi.x = std::max(hi.x, v.pos.x); hi.y = std::max(hi.y, v.pos.y); hi.z = std::max(hi.z, v.pos.z);
                    int dom = 0;
                    for (int k = 1; k < 4; ++k) if (v.weight[k] > v.weight[dom]) dom = k;
                    if (v.weight[dom] > 0.0f && v.bone[dom] >= 0 && static_cast<size_t>(v.bone[dom]) < scene.bones.size())
                        domW[v.bone[dom]] += v.weight[dom];
                }
            }
            (void)bc;
            std::vector<std::pair<float, int>> top;
            for (const auto& [b, w] : domW) top.push_back({w, b});
            std::sort(top.begin(), top.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
            std::string dom;
            for (size_t k = 0; k < top.size() && k < 8; ++k)
                dom += " " + scene.bones[static_cast<size_t>(top[k].second)].name + "(" + std::to_string(static_cast<int>(top[k].first)) + ")";
            int authN = 0;
            std::string auth;
            for (const auto& ch : scene.chains) {
                if (ch.part != part.id) continue;
                ++authN;
                auth += " [" + ch.name + ":";
                for (int b : ch.bones) auth += (b >= 0 && static_cast<size_t>(b) < scene.bones.size() ? " " + scene.bones[static_cast<size_t>(b)].name : " ?");
                auth += "]";
            }
            std::fprintf(stderr, "clothdbg PART %s %s cat=%d verts=%zu bbox(%.2f %.2f %.2f)-(%.2f %.2f %.2f) authoredChains=%d%s dom:%s\n",
                         part.id.c_str(), part.group.c_str(), part.category, nv, lo.x, lo.y, lo.z, hi.x, hi.y, hi.z, authN, auth.c_str(), dom.c_str());
            for (size_t bi = 0; bi < scene.bones.size(); ++bi) {
                const SceneBone& b = scene.bones[bi];
                if (b.source != part.id) continue;
                std::fprintf(stderr, "clothdbg   bone %s parent=%s pos(%.3f %.3f %.3f)\n", b.name.c_str(),
                             b.parent >= 0 && static_cast<size_t>(b.parent) < scene.bones.size() ? scene.bones[static_cast<size_t>(b.parent)].name.c_str() : "-",
                             b.pos.x, b.pos.y, b.pos.z);
            }
            for (const auto& ch : scene.chains) {
                if (ch.part != part.id) continue;
                std::fprintf(stderr, "clothdbg   chain %s bones:", ch.name.c_str());
                for (int bb : ch.bones)
                    if (bb >= 0 && static_cast<size_t>(bb) < scene.bones.size()) {
                        const SceneBone& b = scene.bones[static_cast<size_t>(bb)];
                        std::fprintf(stderr, " %s(%.3f %.3f %.3f)", b.name.c_str(), b.pos.x, b.pos.y, b.pos.z);
                    }
                std::fprintf(stderr, "\n");
            }
        }
        // Accessories: chest/back/waist/arm (shoulder coats, wings, capes) hang free
        // from their node. Garments: only loose tops/gloves/subparts - body-fit
        // brass/plants keep their authored skinning (no chains).
        if (part.group == "Accessories") {
            if (part.category != 124 && part.category != 125 && part.category != 126 && part.category != 128) continue;
        }
        // Outfit garments carry no category gate: a mod can wear a long coat in the socks slot (it happened),
        // and the slot's category says nothing about the cloth. The geometric hang test below - stricter for
        // Outfit garments - is what separates hanging cloth from body-fit wear.
        if (part.meshes.empty()) continue;
        if (hasAuthored.count(part.id)) { if (dbg) std::fprintf(stderr, "clothdbg skip %s: authored DynamicBone chain on this part\n", part.id.c_str()); continue; } // authored DynamicBone wins
        bool hasShapes = false;
        for (int mi : part.meshes) {
            if (mi < 0 || static_cast<size_t>(mi) >= scene.meshes.size()) continue;
            if (!scene.meshes[static_cast<size_t>(mi)].shapes.empty()) { hasShapes = true; break; }
        }
        if (hasShapes) { if (dbg) std::fprintf(stderr, "clothdbg skip %s: mesh has blend shapes\n", part.id.c_str()); continue; } // re-skinning would break morph offsets; cloth with blend shapes is rare

        struct VRef { int mesh; size_t vert; };
        std::vector<VRef> all;
        for (int mi : part.meshes) {
            if (mi < 0 || static_cast<size_t>(mi) >= scene.meshes.size()) continue;
            const auto& m = scene.meshes[static_cast<size_t>(mi)];
            for (size_t vi = 0; vi < m.vertices.size(); ++vi) all.push_back({mi, vi});
        }
        if (all.size() < 80) { if (dbg) std::fprintf(stderr, "clothdbg skip %s: %zu verts < 80\n", part.id.c_str(), all.size()); continue; } // small trinket (hat, glasses, ring): not hanging cloth

        // Anchor for hang measurement.
        int partAnchorBone = -1;
        Vec3 anchorPos{0, 0, 0};
        if (!part.attachNode.empty()) {
            const int bi = scene.boneIndex(part.attachNode);
            if (bi >= 0) { partAnchorBone = bi; anchorPos = scene.bones[static_cast<size_t>(bi)].pos; }
        }
        if (partAnchorBone < 0) {
            // Garment: top of the mesh is where it is tied.
            float maxY = -1e30f;
            for (const auto& r : all) maxY = std::max(maxY, scene.meshes[static_cast<size_t>(r.mesh)].vertices[r.vert].pos.y);
            Vec3 c{0, 0, 0};
            int n = 0;
            for (const auto& r : all) {
                const Vec3 p = scene.meshes[static_cast<size_t>(r.mesh)].vertices[r.vert].pos;
                if (p.y > maxY - 0.05f) { c = c + p; ++n; }
            }
            if (n == 0) continue;
            c = c * (1.0f / n);
            partAnchorBone = nearestRigBone(scene, c);
            if (partAnchorBone < 0) continue;
            anchorPos = scene.bones[static_cast<size_t>(partAnchorBone)].pos;
        }
        // Hanging cloth is tied to the body, not to a limb: a shoe anchored at the shin is body-fit
        // wear (its own bones pose it), never a swaying panel.
        if (part.group == "Outfit" && limb[static_cast<size_t>(partAnchorBone)]) {
            if (dbg) std::fprintf(stderr, "clothdbg skip %s: part anchor %s is a limb bone\n", part.id.c_str(), scene.bones[static_cast<size_t>(partAnchorBone)].name.c_str());
            continue;
        }

        float minY = 1e30f, sideMax = 0;
        for (const auto& r : all) {
            const Vec3 p = scene.meshes[static_cast<size_t>(r.mesh)].vertices[r.vert].pos;
            minY = std::min(minY, p.y);
            const float dx = p.x - anchorPos.x, dz = p.z - anchorPos.z;
            sideMax = std::max(sideMax, std::sqrt(dx * dx + dz * dz));
        }
        const float hangDepth = anchorPos.y - minY;
        if (dbg) std::fprintf(stderr, "clothdbg %s cat=%d verts=%zu anchor=%s (%.2f %.2f %.2f) minY=%.2f hang=%.2f side=%.2f hanging=%zu\n",
            part.id.c_str(), part.category, all.size(),
            partAnchorBone >= 0 && static_cast<size_t>(partAnchorBone) < scene.bones.size() ? scene.bones[static_cast<size_t>(partAnchorBone)].name.c_str() : "?",
            anchorPos.x, anchorPos.y, anchorPos.z, minY, hangDepth, sideMax,
            [&] { size_t n = 0; for (const auto& r : all) { const Vec3 p = scene.meshes[static_cast<size_t>(r.mesh)].vertices[r.vert].pos; const float dy = anchorPos.y - p.y; const float dx = p.x - anchorPos.x, dz = p.z - anchorPos.z; const float h = std::sqrt(dx * dx + dz * dz); const bool hg = part.group == "Outfit" ? ((h > 0.20f) || (dy > 0.25f && h > 0.14f) || (dy > 0.30f && h > 0.12f)) : (dy > 0.04f || h > 0.09f); n += hg ? 1 : 0; } return n; }());
        if (hangDepth < 0.07f && sideMax < 0.10f) { if (dbg) std::fprintf(stderr, "clothdbg skip %s: nothing hangs (hang=%.2f side=%.2f)\n", part.id.c_str(), hangDepth, sideMax); continue; } // nothing hangs

        struct HV { int mesh; size_t vert; Vec3 pos; };
        std::vector<HV> hanging;
        for (const auto& r : all) {
            const Vec3 p = scene.meshes[static_cast<size_t>(r.mesh)].vertices[r.vert].pos;
            const float dy = anchorPos.y - p.y;
            const float dx = p.x - anchorPos.x, dz = p.z - anchorPos.z;
            const float horiz = std::sqrt(dx * dx + dz * dz);
            bool hang = false;
            if (part.group == "Outfit") {
                // Garments are body-fit shells: require clearly loose geometry so the
                // torso (horiz~0.10, dy~0.4) is never taken as cloth. Kimono wide
                // sleeves stick out sideways, overhang tails drop far behind/in front.
                hang = (horiz > 0.20f) || (dy > 0.25f && horiz > 0.14f) || (dy > 0.30f && horiz > 0.12f);
            } else {
                hang = (dy > 0.04f || horiz > 0.09f); // accessories hang from their node
            }
            if (hang) hanging.push_back({r.mesh, r.vert, p});
        }
        if (hanging.size() < 50 || hanging.size() < static_cast<size_t>(static_cast<float>(all.size()) * 0.04f)) {
            if (dbg) std::fprintf(stderr, "clothdbg skip %s: hanging %zu/%zu below threshold\n", part.id.c_str(), hanging.size(), all.size());
            continue;
        }

        // Split hanging verts into clusters (left / right / mid). Deterministic
        // and universal: kimono sleeves split left/right, shoulder-coat back
        // panels fall into mid, wings split left/right, coat tails -> mid.
        std::vector<HV> left, right, mid;
        for (const auto& hv : hanging) {
            const float dx = hv.pos.x - anchorPos.x;
            if (dx < -0.02f) left.push_back(hv);
            else if (dx > 0.02f) right.push_back(hv);
            else mid.push_back(hv);
        }
        struct Cluster { std::string suffix; std::vector<HV> verts; };
        std::vector<Cluster> clusters;
        const float hN = static_cast<float>(hanging.size());
        const bool splitLR = static_cast<float>(left.size()) >= 0.15f * hN && static_cast<float>(right.size()) >= 0.15f * hN;
        const bool needMid = static_cast<float>(mid.size()) >= 0.25f * hN;
        if (splitLR) {
            if (needMid) {
                clusters.push_back({"left", left});
                clusters.push_back({"right", right});
                clusters.push_back({"mid", mid});
            } else {
                for (const auto& hv : mid) {
                    if (hv.pos.x - anchorPos.x >= 0) right.push_back(hv);
                    else left.push_back(hv);
                }
                clusters.push_back({"left", left});
                clusters.push_back({"right", right});
            }
        } else {
            clusters.push_back({"fall", hanging});
        }
        // Depth split: a coat wraps the body, and its front and back panels project onto the same band
        // heights - one chain would drag them together and shear the cloth. Each side gets its own
        // chain when both halves are substantial (a front opening plus a back panel).
        {
            std::vector<Cluster> layered;
            for (auto& cl : clusters) {
                std::vector<HV> front, back;
                for (const auto& hv : cl.verts) (hv.pos.z >= anchorPos.z ? front : back).push_back(hv);
                const size_t minSide = std::max<size_t>(20, static_cast<size_t>(0.3f * static_cast<float>(cl.verts.size())));
                if (front.size() >= minSide && back.size() >= minSide) {
                    layered.push_back({cl.suffix + "_f", std::move(front)});
                    layered.push_back({cl.suffix + "_b", std::move(back)});
                } else {
                    layered.push_back(std::move(cl));
                }
            }
            clusters = std::move(layered);
        }

        bool partPatched = false;
        for (const auto& cl : clusters) {
            // A top garment's center hanging verts ARE its torso (body-fit, not
            // a tail). Synthesizing there collapses the chest; kimono/overhang
            // sleeves and tails live in the left/right clusters.
            if (part.group == "Outfit" && part.category == 105) {
                const std::string& suf = cl.suffix;
                if (suf.rfind("mid", 0) == 0 || suf.rfind("fall", 0) == 0) { if (dbg) std::fprintf(stderr, "clothdbg skip %s cluster %s: top-garment centre (%zu verts)\n", part.id.c_str(), suf.c_str(), cl.verts.size()); continue; } // left/right only; back tails live on bottom/accessory
            }
            if (cl.verts.size() < 30 || static_cast<float>(cl.verts.size()) < 0.08f * hN) {
                if (dbg) std::fprintf(stderr, "clothdbg skip %s cluster %s: %zu verts too small (hN=%.0f)\n", part.id.c_str(), cl.suffix.c_str(), cl.verts.size(), hN);
                continue;
            }
            // Top (nearest anchor) and tip (farthest) centroids.
            std::vector<size_t> order(cl.verts.size());
            for (size_t i = 0; i < order.size(); ++i) order[i] = i;
            std::sort(order.begin(), order.end(), [&](size_t a, size_t b) {
                return dist2(cl.verts[a].pos, anchorPos) < dist2(cl.verts[b].pos, anchorPos);
            });
            const size_t topN = std::max<size_t>(1, cl.verts.size() / 7);
            Vec3 top{0, 0, 0}, tip{0, 0, 0};
            for (size_t k = 0; k < topN; ++k) top = top + cl.verts[order[k]].pos;
            for (size_t k = 0; k < topN; ++k) tip = tip + cl.verts[order[order.size() - 1 - k]].pos;
            top = top * (1.0f / topN);
            tip = tip * (1.0f / topN);
            Vec3 dir = sub(tip, top);
            const float clen = len(dir);
            if (clen < 0.09f) { if (dbg) std::fprintf(stderr, "clothdbg skip %s cluster %s: chain length %.3f < 0.09\n", part.id.c_str(), cl.suffix.c_str(), clen); continue; } // not a hang, a smudge
            Vec3 unit = dir * (1.0f / clen);

            int clusterAnchor = partAnchorBone;
            if (part.attachNode.empty()) { // garment: root the chain where the cloth
                // leaves the body - the rig bone that dominates the skinning of the
                // cluster's top vertices (the bone the cloth is attached to). The
                // geometrically nearest rig bone is the wrong joint too often: an arm
                // or elbow bone for a coat whose top is only near the arm, which then
                // drags the waist panels whenever the pose turns that arm.
                std::map<int, float> topW;
                for (size_t k = 0; k < topN; ++k) {
                    const HV& hv = cl.verts[order[k]];
                    const SceneVertex& sv = scene.meshes[static_cast<size_t>(hv.mesh)].vertices[hv.vert];
                    for (int b = 0; b < 4; ++b)
                        if (sv.weight[b] > 0.0f && sv.bone[b] >= 0 && static_cast<size_t>(sv.bone[b]) < scene.bones.size() &&
                            scene.bones[static_cast<size_t>(sv.bone[b])].source == "rig")
                            topW[sv.bone[b]] += sv.weight[b];
                }
                int nb = -1;
                float bestW = 0.0f;
                for (const auto& [b, w] : topW) if (w > bestW) { bestW = w; nb = b; }
                if (nb < 0) nb = nearestRigBone(scene, top);
                if (nb >= 0) clusterAnchor = nb;
            }
            if (clusterAnchor < 0) continue;
            if (part.group == "Outfit" && leg[static_cast<size_t>(clusterAnchor)]) {
                if (dbg) std::fprintf(stderr, "clothdbg skip %s cluster %s: anchor %s is a leg bone (body-fit legwear)\n", part.id.c_str(), cl.suffix.c_str(), scene.bones[static_cast<size_t>(clusterAnchor)].name.c_str());
                continue;
            }
            if (dbg) std::fprintf(stderr, "clothdbg %s cluster %s: %zu verts anchor %s (%.2f %.2f %.2f) top(%.2f %.2f %.2f) tip(%.2f %.2f %.2f)\n",
                part.id.c_str(), cl.suffix.c_str(), cl.verts.size(), scene.bones[static_cast<size_t>(clusterAnchor)].name.c_str(),
                scene.bones[static_cast<size_t>(clusterAnchor)].pos.x, scene.bones[static_cast<size_t>(clusterAnchor)].pos.y, scene.bones[static_cast<size_t>(clusterAnchor)].pos.z,
                top.x, top.y, top.z, tip.x, tip.y, tip.z);

            // ~10cm per link, 3..6 bones: long overhang coats (0.6-0.9m) go to
            // 6 short capsules so the PMX bodies and the Y-preview particles
            // track the shin/hand bends instead of cutting corners.
            const int N = static_cast<int>(std::clamp(std::round(clen / 0.10f), 3.0f, 6.0f));
            // Band centroids along the chain (keeps bones inside the cloth).
            std::vector<Vec3> bandPos(static_cast<size_t>(N));
            std::vector<int> bandCount(static_cast<size_t>(N), 0);
            for (const auto& hv : cl.verts) {
                const float t = clamp01(dot(sub(hv.pos, top), unit) / clen);
                const int b = std::min(N - 1, static_cast<int>(t * N));
                bandPos[static_cast<size_t>(b)] = bandPos[static_cast<size_t>(b)] + hv.pos;
                bandCount[static_cast<size_t>(b)]++;
            }
            for (int b = 0; b < N; ++b) {
                if (bandCount[static_cast<size_t>(b)] > 0) bandPos[static_cast<size_t>(b)] = bandPos[static_cast<size_t>(b)] * (1.0f / bandCount[static_cast<size_t>(b)]);
                else {
                    const float t = (static_cast<float>(b) + 0.5f) / static_cast<float>(N);
                    bandPos[static_cast<size_t>(b)] = top + dir * t;
                }
            }

            std::vector<int> chainBones;
            int parent = clusterAnchor;
            for (int j = 0; j < N; ++j) {
                std::string name = part.id + "/auto_" + cl.suffix + "_" + std::to_string(j);
                for (int n = 2; scene.boneIndex(name) >= 0; ++n) name = part.id + "/auto_" + cl.suffix + "_" + std::to_string(j) + "#" + std::to_string(n);
                SceneBone nb;
                nb.name = name;
                nb.parent = parent;
                nb.pos = bandPos[static_cast<size_t>(j)];
                nb.world = worldFor(nb.pos, scene, parent);
                nb.source = part.id;
                scene.bones.push_back(nb);
                const int idx = static_cast<int>(scene.bones.size()) - 1;
                chainBones.push_back(idx);
                parent = idx;
            }
            if (chainBones.size() < 2) continue;

            // Loose-cloth preset, stiffer for sideways flaps (wings / wide sleeves).
            const float horizLen = std::sqrt(dir.x * dir.x + dir.z * dir.z);
            const bool flap = horizLen > std::fabs(dir.y) * 1.25f;
            SceneChain ch;
            ch.name = part.id + "/auto cloth " + cl.suffix;
            ch.part = part.id;
            ch.autoCloth = true;
            ch.bones = chainBones;
            if (flap) { ch.damping = 0.30f; ch.elasticity = 0.25f; ch.stiffness = 0.35f; ch.inert = 0.04f; ch.radius = 0.025f; }
            else { ch.damping = 0.50f; ch.elasticity = 0.60f; ch.stiffness = 0.60f; ch.inert = 0.08f; ch.radius = 0.015f; }
            // Per-step units (PhysicsSim adds this directly each 1/60s update);
            // none: a garment chain's rest must BE the authored drape, so that
            // auto cloth at rest is pixel-identical to auto cloth off - the
            // motion comes from body inertia, never from a sag of its own.
            ch.gravity = {0, 0, 0};
            ch.force = {0, 0, 0};
            scene.chains.push_back(ch);
            ++chainsMade;
            bonesMade += static_cast<int>(chainBones.size());
            partPatched = true;

            // Hybrid blend: keep the authored multi-bone blend scaled by
            // (1-wAuto) so the garment's base deformation (elbow/hip flex) is
            // preserved, and add secondary cloth motion via the auto bone
            // (wAuto). Capped so the root never detaches; at rest the rest pose
            // is unchanged (skin == identity for both). The band a vertex
            // follows is the one physically nearest to it, never the one its
            // height projects onto: a coat wraps the body, so a front panel
            // must not be driven by a back bone.
            float maxOff = 0.0f, sumOff = 0.0f;
            int skinned = 0, skipFar = 0, skipLimb = 0, skipBad = 0;
            for (const auto& hv : cl.verts) {
                int targetLocal = 0;
                float bestD = 1e30f;
                for (int b = 0; b < N; ++b) {
                    const float d = dist2(hv.pos, bandPos[static_cast<size_t>(b)]);
                    if (d < bestD) { bestD = d; targetLocal = b; }
                }
                const float t = static_cast<float>(targetLocal + 1) / static_cast<float>(N);
                const float wAuto = smooth01(t) * 0.25f;
                // Cloth weights only where the chain actually runs through the cloth: a vertex
                // 20 cm+ from every band keeps its authored skinning instead of being dragged.
                if (bestD > 0.15f * 0.15f) { ++skipFar; continue; }
                const int autoIdx = chainBones[static_cast<size_t>(targetLocal)];
                SceneVertex& v = scene.meshes[static_cast<size_t>(hv.mesh)].vertices[hv.vert];
                int oldBones[4]; float oldW[4]; Vec3 oldL[4], oldNL[4];
                for (int k = 0; k < 4; ++k) { oldBones[k] = v.bone[k]; oldW[k] = v.weight[k]; oldL[k] = v.local[k]; oldNL[k] = v.nlocal[k]; }
                bool bad = false;
                for (int k = 0; k < 4; ++k) if (oldW[k] > 0 && (oldBones[k] < 0 || static_cast<size_t>(oldBones[k]) >= scene.bones.size())) bad = true;
                if (bad) { ++skipBad; continue; }
                // Same limb group as the chain root, or untouched: see limbRoot above.
                int dom = 0;
                for (int k = 1; k < 4; ++k) if (oldW[k] > oldW[dom]) dom = k;
                const int domBone = oldBones[dom];
                if (domBone < 0 || static_cast<size_t>(domBone) >= scene.bones.size()) { ++skipBad; continue; }
                if (limbRoot[static_cast<size_t>(domBone)] != limbRoot[static_cast<size_t>(clusterAnchor)]) { ++skipLimb; continue; }
                const Mat4 invAuto = inverse(scene.bones[static_cast<size_t>(autoIdx)].world);
                float sum = 0.0f;
                for (int k = 0; k < 4; ++k) sum += oldW[k];
                if (!(sum > 1e-6f)) continue;
                const float scale = (1.0f - wAuto) / sum;
                v.bone[0] = autoIdx; v.weight[0] = wAuto;
                v.local[0] = invAuto.point(v.pos); v.nlocal[0] = invAuto.dir(v.normal);
                for (int k = 0; k < 3; ++k) {
                    v.bone[k + 1] = oldBones[k]; v.weight[k + 1] = oldW[k] * scale;
                    v.local[k + 1] = oldL[k]; v.nlocal[k + 1] = oldNL[k];
                }
                const float off = std::sqrt(bestD);
                maxOff = std::max(maxOff, off);
                sumOff += off;
                ++skinned;
            }
            if (dbg && skinned + skipFar + skipLimb + skipBad > 0)
                std::fprintf(stderr, "clothdbg %s cluster %s: reweighted %d/%zu verts (skip far %d, limb-group %d, invalid %d), band distance mean %.3f max %.3f\n",
                             part.id.c_str(), cl.suffix.c_str(), skinned, cl.verts.size(), skipFar, skipLimb, skipBad,
                             skinned > 0 ? sumOff / static_cast<float>(skinned) : 0.0f, maxOff);
        }
        if (partPatched) {
            ++partsPatched;
            if (log) log("auto cloth: " + part.id + " -> chains with bones (authored DynamicBone missing, hanging " + std::to_string(static_cast<int>(hanging.size())) + "/" + std::to_string(static_cast<int>(all.size())) + " verts)");
        }
    }
    if (log && chainsMade > 0) log("auto cloth: " + std::to_string(chainsMade) + " chain(s), " + std::to_string(bonesMade) + " bone(s) across " + std::to_string(partsPatched) + " part(s)");
    if (std::getenv("CARDBRIDGE_DEBUG_CLOTH") && chainsMade == 0) std::fprintf(stderr, "auto cloth: none (all hanging parts have authored chains or nothing hangs)\n");
    return chainsMade;
}

} // namespace cardbridge::assemble
