#include "assemble/BodySuppression.h"
#include "assemble/CoverageGrid.h"

#include "core/Math.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <functional>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace cardbridge::assemble {

bool AllCoverTranslucent(const std::map<std::string, bool>& allTranslucent, const std::vector<std::string>& cover) {
    if (cover.empty()) return false;
    for (const auto& id : cover) {
        if (id.empty()) return false;   // a hidden garment hides the skin the game-way; only visible+translucent ones let it through
        auto it = allTranslucent.find(id);
        if (it == allTranslucent.end() || !it->second) return false;
    }
    return true;
}

std::map<std::string, bool> TranslucencyByPart(const Scene& scene) {
    std::map<std::string, bool> all;
    for (const auto& p : scene.parts) {
        if (p.underPiece || p.meshes.empty()) continue;
        bool allTranslucent = true;
        for (int mi : p.meshes) {
            if (mi < 0 || static_cast<size_t>(mi) >= scene.meshes.size()) continue;
            for (const auto& sub : scene.meshes[static_cast<size_t>(mi)].submeshes) {
                const SceneMaterial* mat = sub.material >= 0 && static_cast<size_t>(sub.material) < scene.materials.size() ? &scene.materials[static_cast<size_t>(sub.material)] : nullptr;
                if (!mat || !mat->translucent) { allTranslucent = false; break; }
            }
            if (!allTranslucent) break;
        }
        all[p.id] = allTranslucent;
    }
    return all;
}

void EmitUnderPieces(Scene& scene, const std::string& what, size_t pi, const UnderPieceSet& pieces, const std::string& tagOverride) {
    auto idTaken = [&](const std::string& id) {
        for (const auto& p : scene.parts) if (p.id == id) return true;
        return false;
    };
    for (const auto& [cover, byMesh] : pieces.byCover) {
        ScenePart piece;
        const ScenePart parent = scene.parts[pi];   // a copy: scene.parts grows below
        std::string tag;
        for (const auto& id : cover) {
            std::string shortName = id.rfind("outfit", 0) == 0 && id.find('.') != std::string::npos ? id.substr(id.find('.') + 1) : id;
            tag += (tag.empty() ? "" : "+") + (shortName.empty() ? std::string("always") : shortName);
        }
        if (!tagOverride.empty()) tag = tagOverride;
        std::string pieceId = parent.id + ".under." + tag;
        if (idTaken(pieceId)) {
            for (int n = 2;; ++n) {
                const std::string candidate = pieceId + "_" + std::to_string(n);
                if (!idTaken(candidate)) { pieceId = candidate; break; }
            }
        }
        piece.id = pieceId;
        piece.label = parent.label + " under " + tag;
        piece.group = parent.group;
        piece.garment = parent.garment;
        piece.fromClothing = parent.fromClothing;
        piece.status = parent.status;
        piece.bundle = parent.bundle;
        piece.detail = "the " + what + " triangles that " + tag + " covers (kept so the nude body can be shown)";
        piece.visibleInPreview = false;
        piece.startHidden = true;
        piece.includeInExport = parent.includeInExport;
        piece.underPiece = true;
        piece.underOf = parent.id;
        piece.coveredBy = cover;
        const int pieceIdx = static_cast<int>(scene.parts.size());
        for (const auto& [mi, byMat] : byMesh) {
            const SceneMesh src = scene.meshes[static_cast<size_t>(mi)];   // a copy: scene.meshes grows below
            SceneMesh nm;
            nm.name = src.name + ".under";
            nm.part = pieceIdx;
            nm.reshapable = src.reshapable;
            std::map<uint32_t, uint32_t> remap;
            for (const auto& [mat, indices] : byMat) {
                SceneSubmesh sm;
                sm.material = mat;
                for (uint32_t i : indices) {
                    auto it = remap.find(i);
                    if (it == remap.end()) { it = remap.emplace(i, static_cast<uint32_t>(nm.vertices.size())).first; nm.vertices.push_back(src.vertices[i]); }
                    sm.indices.push_back(it->second);
                }
                nm.submeshes.push_back(std::move(sm));
            }
            piece.meshes.push_back(static_cast<int>(scene.meshes.size()));
            scene.meshes.push_back(std::move(nm));
        }
        scene.parts.push_back(std::move(piece));
    }
}

namespace {

inline Vec3 triCentroid(const SceneMesh& m, uint32_t i0, uint32_t i1, uint32_t i2) { return triCentroidG(m, i0, i1, i2); }
inline Vec3 triNormal(const Vec3& a, const Vec3& b, const Vec3& c) { return triNormalG(a, b, c); }

} // namespace

namespace {

// True when the material's faces sample any texel the game's shader discards (alpha below 64 — the same threshold the
// exporter's HasCutout uses). Such a shell is a lattice, not a cover: it must not conceal what is behind it. Computed
// once per call over every candidate part; the result is cached per material index.
std::vector<char> CutoutMaterials(const Scene& scene) {
    std::vector<char> cutout(scene.materials.size(), 0);
    for (const auto& p : scene.parts) {
        if (p.underPiece || p.meshes.empty()) continue;
        if (!(p.group == "Outfit" || p.group == "Accessories")) continue;
        for (int mi : p.meshes) {
            if (mi < 0 || static_cast<size_t>(mi) >= scene.meshes.size()) continue;
            const SceneMesh& m = scene.meshes[static_cast<size_t>(mi)];
            for (const auto& sub : m.submeshes) {
                const int miMat = sub.material;
                if (miMat < 0 || static_cast<size_t>(miMat) >= scene.materials.size()) continue;
                const size_t msi = static_cast<size_t>(miMat);
                if (cutout[msi]) continue;   // already flagged; no need to sample further
                const SceneMaterial& mat = scene.materials[msi];
                if (mat.translucent) continue;
                if (mat.texture < 0 || static_cast<size_t>(mat.texture) >= scene.textures.size()) continue;
                const SceneTexture& tex = scene.textures[static_cast<size_t>(mat.texture)];
                if (tex.width <= 0 || tex.height <= 0 || tex.rgba.size() < static_cast<size_t>(tex.width) * tex.height * 4) continue;
                const int W = tex.width, H = tex.height;
                for (size_t f = 0; f + 2 < sub.indices.size(); f += 3) {
                    const uint32_t i0 = sub.indices[f], i1 = sub.indices[f + 1], i2 = sub.indices[f + 2];
                    if (i0 >= m.vertices.size() || i1 >= m.vertices.size() || i2 >= m.vertices.size()) continue;
                    float u = (m.vertices[i0].uv.x + m.vertices[i1].uv.x + m.vertices[i2].uv.x) / 3.0f;
                    float v = (m.vertices[i0].uv.y + m.vertices[i1].uv.y + m.vertices[i2].uv.y) / 3.0f;
                    u -= std::floor(u); v -= std::floor(v);
                    const int x = std::min(W - 1, static_cast<int>(u * W)), y = std::min(H - 1, static_cast<int>((1.0f - v) * H));
                    if (tex.rgba[(static_cast<size_t>(y) * W + x) * 4 + 3] < 64) { cutout[msi] = 1; break; }
                }
            }
        }
    }
    return cutout;
}

} // namespace

namespace {

// The body shader's main_skin overlays _overtex1 on TEXCOORD1 (the body mesh's nipple placement map). This is
// the coordinate transform of its forward pixel program: a radial warp around (0.5, 0.5) that fades in by
// distance 0.12 (the _nipsize scale), then the _nip blend, then the material's _overtex1_ST.
struct AreolaOverlay {
    const SceneTexture* tex = nullptr;
    float nipSize = 1.0f;
    float nip = 1.0f;
    Vec4 st{1, 1, 0, 0};

    bool valid() const {
        return tex && tex->width > 0 && tex->height > 0 &&
               tex->rgba.size() >= static_cast<size_t>(tex->width) * static_cast<size_t>(tex->height) * 4;
    }
};

void AreolaUv(const AreolaOverlay& ov, const Vec2& uv1, float& u, float& v) {
    const float dx = uv1.x - 0.5f, dy = uv1.y - 0.5f;
    const float d = std::sqrt(dx * dx + dy * dy);
    const float f = std::clamp(d * (1.0f / 0.06f) - 1.0f, 0.0f, 1.0f);
    const float a1 = 1.0f - 1.4f * ov.nipSize;   // (2 - 1.4 * _nipsize) - 1
    const float b = 0.7f * ov.nipSize - 0.5f;
    float x = uv1.x + f * (uv1.x * a1 + b);
    float y = uv1.y + f * (uv1.y * a1 + b);
    x = uv1.x + ov.nip * (x - uv1.x);
    y = uv1.y + ov.nip * (y - uv1.y);
    u = x * ov.st.x + ov.st.z;
    v = y * ov.st.y + ov.st.w;
}

int AreolaAlphaAt(const AreolaOverlay& ov, float u, float v) {
    const SceneTexture& t = *ov.tex;
    const int W = t.width, H = t.height;
    if (t.clamp) { u = std::clamp(u, 0.0f, 1.0f); v = std::clamp(v, 0.0f, 1.0f); }
    else { u -= std::floor(u); v -= std::floor(v); }
    const int x = std::min(W - 1, std::max(0, static_cast<int>(u * static_cast<float>(W))));
    const int y = std::min(H - 1, std::max(0, static_cast<int>((1.0f - v) * static_cast<float>(H))));
    return static_cast<int>(t.rgba[(static_cast<size_t>(y) * static_cast<size_t>(W) + static_cast<size_t>(x)) * 4 + 3]);
}

int TriangleAreolaAlpha(const AreolaOverlay& ov, const SceneVertex& a, const SceneVertex& b, const SceneVertex& c) {
    constexpr int kSteps = 4;
    int best = 0;
    for (int i = 0; i <= kSteps; ++i) {
        for (int j = 0; i + j <= kSteps; ++j) {
            const int k = kSteps - i - j;
            const float w0 = static_cast<float>(i) / kSteps;
            const float w1 = static_cast<float>(j) / kSteps;
            const float w2 = static_cast<float>(k) / kSteps;
            const Vec2 uv1{a.uv1.x * w0 + b.uv1.x * w1 + c.uv1.x * w2,
                           a.uv1.y * w0 + b.uv1.y * w1 + c.uv1.y * w2};
            float u = 0, v = 0;
            AreolaUv(ov, uv1, u, v);
            best = std::max(best, AreolaAlphaAt(ov, u, v));
            if (best == 255) return best;
        }
    }
    return best;
}

} // namespace

void SplitAreolaUnderPieces(Scene& scene) {
    // Only the areola/nipple region of a body-skin under piece pokes through a worn top: the triangles painted by
    // the body material's _overtex1 overlay (TEXCOORD1, the body mesh's nipple placement map). Split just those
    // off into their own under-piece part (underPieceAreola) so EffectiveHiddenParts keeps that tiny region behind
    // its garment while every other under-piece triangle - bust, torso, armpit, shoulder, inner garment, limb -
    // keeps the normal Nude body behaviour.
    bool any = false;
    for (const auto& p : scene.parts) if (p.underPiece) { any = true; break; }
    if (!any) return;
    constexpr int kAreolaAlpha = 8;   // any non-trivial alpha of the overlay texture counts as painted
    std::vector<AreolaOverlay> overlays(scene.materials.size());
    std::vector<char> overlayBuilt(scene.materials.size(), 0);
    auto overlayFor = [&](int matIndex) -> const AreolaOverlay* {
        if (matIndex < 0 || static_cast<size_t>(matIndex) >= scene.materials.size()) return nullptr;
        const size_t mi = static_cast<size_t>(matIndex);
        if (!overlayBuilt[mi]) {
            overlayBuilt[mi] = 1;
            const SceneMaterial& mat = scene.materials[mi];
            if (IsBodySkinMaterial(mat)) {
                for (const auto& tb : mat.texProps) {
                    if (tb.name != "_overtex1") continue;
                    if (tb.texture >= 0 && static_cast<size_t>(tb.texture) < scene.textures.size()) {
                        AreolaOverlay ov;
                        ov.tex = &scene.textures[static_cast<size_t>(tb.texture)];
                        ov.st = tb.st;
                        for (const auto& pr : mat.props) {
                            if (pr.first == "_nipsize") ov.nipSize = pr.second.x;
                            else if (pr.first == "_nip") ov.nip = pr.second.x;
                        }
                        if (ov.valid()) overlays[mi] = ov;
                    }
                    break;
                }
            }
        }
        return overlays[mi].valid() ? &overlays[mi] : nullptr;
    };
    std::map<std::string, size_t> byId;
    for (size_t i = 0; i < scene.parts.size(); ++i) byId[scene.parts[i].id] = i;
    const size_t partCount = scene.parts.size();
    for (size_t pi = 0; pi < partCount; ++pi) {
        if (!scene.parts[pi].underPiece) continue;
        // Only masked/clothing-mask pieces over named garments; sentinel pieces ("always", "kokan", "") keep
        // their existing behaviour.
        bool named = true;
        for (const auto& c : scene.parts[pi].coveredBy) if (c.empty() || byId.find(c) == byId.end()) { named = false; break; }
        if (!named) continue;
        std::vector<char> areolaTri;
        for (int mi : scene.parts[pi].meshes) {
            if (mi < 0 || static_cast<size_t>(mi) >= scene.meshes.size()) continue;
            const SceneMesh& m = scene.meshes[static_cast<size_t>(mi)];
            for (const auto& sub : m.submeshes) {
                const AreolaOverlay* ov = overlayFor(sub.material);
                for (size_t t = 0; t + 2 < sub.indices.size(); t += 3) {
                    bool areola = false;
                    if (ov) {
                        const uint32_t i0 = sub.indices[t], i1 = sub.indices[t + 1], i2 = sub.indices[t + 2];
                        if (i0 < m.vertices.size() && i1 < m.vertices.size() && i2 < m.vertices.size())
                            areola = TriangleAreolaAlpha(*ov, m.vertices[i0], m.vertices[i1], m.vertices[i2]) >= kAreolaAlpha;
                    }
                    areolaTri.push_back(areola ? 1 : 0);
                }
            }
        }
        size_t nAreola = 0;
        for (char c : areolaTri) nAreola += c ? 1 : 0;
        const size_t nTotal = areolaTri.size();
        if (nTotal == 0 || nAreola == 0) continue;
        if (nAreola == nTotal) { scene.parts[pi].underPieceAreola = true; continue; }
        ScenePart areolaPart = scene.parts[pi];   // copy metadata before parts grows
        areolaPart.id = scene.parts[pi].id + ".areola";
        areolaPart.label = scene.parts[pi].label + " areola";
        areolaPart.detail = scene.parts[pi].detail + "; areola/nipple region kept behind worn tops";
        areolaPart.underPieceAreola = true;
        areolaPart.startHidden = true;
        areolaPart.visibleInPreview = false;
        areolaPart.meshes.clear();
        const int areolaPartIndex = static_cast<int>(scene.parts.size());
        const std::vector<int> meshList = scene.parts[pi].meshes;
        std::vector<int> keptMeshes;
        size_t triAt = 0;
        for (int mi : meshList) {
            if (mi < 0 || static_cast<size_t>(mi) >= scene.meshes.size()) continue;
            SceneMesh& m = scene.meshes[static_cast<size_t>(mi)];
            SceneMesh nm;
            nm.name = m.name + ".areola";
            nm.part = areolaPartIndex;
            nm.reshapable = m.reshapable;
            std::map<uint32_t, uint32_t> remap;
            std::vector<SceneSubmesh> keptSubs;
            for (const auto& sub : m.submeshes) {
                SceneSubmesh keepSub = sub;
                keepSub.indices.clear();
                SceneSubmesh moveSub = sub;
                moveSub.indices.clear();
                for (size_t t = 0; t + 2 < sub.indices.size(); t += 3) {
                    const bool isAreola = triAt < areolaTri.size() && areolaTri[triAt] == 1;
                    ++triAt;
                    for (int k = 0; k < 3; ++k) {
                        const uint32_t oldV = sub.indices[t + static_cast<size_t>(k)];
                        if (!isAreola) { keepSub.indices.push_back(oldV); continue; }
                        if (oldV >= m.vertices.size()) continue;
                        auto it = remap.find(oldV);
                        if (it == remap.end()) {
                            it = remap.emplace(oldV, static_cast<uint32_t>(nm.vertices.size())).first;
                            nm.vertices.push_back(m.vertices[oldV]);
                        }
                        moveSub.indices.push_back(it->second);
                    }
                }
                if (!keepSub.indices.empty()) keptSubs.push_back(std::move(keepSub));
                if (!moveSub.indices.empty()) nm.submeshes.push_back(std::move(moveSub));
            }
            m.submeshes = std::move(keptSubs);
            if (!m.submeshes.empty()) keptMeshes.push_back(mi);
            if (!nm.submeshes.empty() && !nm.vertices.empty()) {
                const int newMi = static_cast<int>(scene.meshes.size());
                scene.meshes.push_back(std::move(nm));
                areolaPart.meshes.push_back(newMi);
            }
        }
        scene.parts[pi].meshes = std::move(keptMeshes);
        scene.parts.push_back(std::move(areolaPart));
    }
}

std::vector<CoverageProvider> GatherOpaqueProviders(const Scene& scene, bool excludeCutout) {
    std::vector<CoverageProvider> providers;
    providers.reserve(40960);
    // A cutout shell (lace, mesh socks that really have holes) is not a solid cover: with excludeCutout set, materials
    // whose faces sample a discard texel are not providers, so what is behind them is always kept. The default keeps the
    // historical (assemble-time) behaviour unchanged.
    const std::vector<char> cutout = excludeCutout ? CutoutMaterials(scene) : std::vector<char>{};
    for (const auto& p : scene.parts) {
        if (p.underPiece || p.meshes.empty()) continue;
        if (!(p.group == "Outfit" || p.group == "Accessories")) continue;
        for (int mi : p.meshes) {
            if (mi < 0 || static_cast<size_t>(mi) >= scene.meshes.size()) continue;
            const SceneMesh& m = scene.meshes[static_cast<size_t>(mi)];
            for (const auto& sub : m.submeshes) {
                const SceneMaterial* mat = sub.material >= 0 && static_cast<size_t>(sub.material) < scene.materials.size() ? &scene.materials[static_cast<size_t>(sub.material)] : nullptr;
                if (mat && mat->translucent) continue;   // translucent garments do not shield
                if (!cutout.empty() && sub.material >= 0 && static_cast<size_t>(sub.material) < cutout.size() && cutout[static_cast<size_t>(sub.material)]) continue;   // perforated shell: does not shield
                for (size_t t = 0; t + 2 < sub.indices.size(); t += 3) {
                    const uint32_t i0 = sub.indices[t], i1 = sub.indices[t + 1], i2 = sub.indices[t + 2];
                    if (i0 >= m.vertices.size() || i1 >= m.vertices.size() || i2 >= m.vertices.size()) continue;
                    const Vec3& a = m.vertices[i0].pos;
                    const Vec3& b = m.vertices[i1].pos;
                    const Vec3& c = m.vertices[i2].pos;
                    providers.push_back({MakeTri(a, b, c, triNormal(a, b, c)), p.id});
                }
            }
        }
    }
    return providers;
}

std::vector<char> ClassifyBodyOcclusion(const Scene& scene, const std::vector<int>& meshIndices, const std::vector<CoverageProvider>& providers, float maxDist, const std::string* excludeOwner) {
    std::vector<char> covered;
    // compute total body vertex count only for the referenced meshes
    size_t totalVerts = 0;
    for (int mi : meshIndices)
        if (mi >= 0 && static_cast<size_t>(mi) < scene.meshes.size()) totalVerts += scene.meshes[static_cast<size_t>(mi)].vertices.size();
    covered.assign(totalVerts, 0);
    if (providers.empty() || totalVerts == 0) return covered;

    // gather the provider bounds to size the grid
    float lo[3] = {1e9f, 1e9f, 1e9f}, hi[3] = {-1e9f, -1e9f, -1e9f};
    for (const auto& p : providers) {
        lo[0] = std::min(lo[0], p.tri.minX); hi[0] = std::max(hi[0], p.tri.maxX);
        lo[1] = std::min(lo[1], p.tri.minY); hi[1] = std::max(hi[1], p.tri.maxY);
        lo[2] = std::min(lo[2], p.tri.minZ); hi[2] = std::max(hi[2], p.tri.maxZ);
    }
    const CoverageGrid grid = CoverageGrid::Build(providers, lo, hi);
    return ClassifyWithGrid(grid, providers, scene, meshIndices, maxDist, excludeOwner);
}

BodySuppressionStats SuppressBodyUnderGarments(Scene& scene, const std::vector<std::string>& kokanHiders, bool applyCoverage) {
    BodySuppressionStats stats;
    if (scene.parts.empty()) return stats;
    const std::map<std::string, bool> allTranslucent = TranslucencyByPart(scene);
    (void)allTranslucent;   // fallback doesn't use it anymore: opacity handled at the provider level

    // --- layer 2: occlusion-based suppression ---
    const std::vector<CoverageProvider> providers = applyCoverage ? GatherOpaqueProviders(scene) : std::vector<CoverageProvider>{};
    stats.providers = providers.size();
    const size_t partCount = scene.parts.size();
    for (size_t pi = 0; pi < partCount; ++pi) {
        if (scene.parts[pi].id != "body") continue;
        if (providers.empty()) break;
        const std::vector<int> meshIndices = scene.parts[pi].meshes;
        const std::vector<char> covered = ClassifyBodyOcclusion(scene, meshIndices, providers, 0.4f);
        if (const char* dbg = std::getenv("CARDBRIDGE_DEBUG_BODY_OCCLUSION")) {
            size_t cov = 0; for (char c : covered) cov += c ? 1 : 0;
            std::fprintf(stderr, "body occlusion: %zu/%zu vertices concealed\n", cov, covered.size());
        }
        size_t vertexOffset = 0;
        std::map<int, std::map<int, std::vector<uint32_t>>> byMesh;   // mesh -> material -> indices
        size_t total = 0, dropped = 0;
        for (int mi : meshIndices) {
            if (mi < 0 || static_cast<size_t>(mi) >= scene.meshes.size()) continue;
            SceneMesh& m = scene.meshes[static_cast<size_t>(mi)];
            const size_t mOff = vertexOffset;
            vertexOffset += m.vertices.size();
            for (auto& sub : m.submeshes) {
                std::vector<uint32_t> keep;
                for (size_t t = 0; t + 2 < sub.indices.size(); t += 3) {
                    ++total;
                    const uint32_t i0 = sub.indices[t], i1 = sub.indices[t + 1], i2 = sub.indices[t + 2];
                    const bool inRange = i0 < m.vertices.size() && i1 < m.vertices.size() && i2 < m.vertices.size();
                    const bool allCovered = inRange && covered[mOff + i0] && covered[mOff + i1] && covered[mOff + i2];
                    if (allCovered) {
                        ++dropped;
                        auto& dst = byMesh[mi][sub.material];
                        dst.insert(dst.end(), sub.indices.begin() + static_cast<long>(t), sub.indices.begin() + static_cast<long>(t) + 3);
                        continue;
                    }
                    keep.insert(keep.end(), sub.indices.begin() + static_cast<long>(t), sub.indices.begin() + static_cast<long>(t) + 3);
                }
                sub.indices = std::move(keep);
            }
        }
        UnderPieceSet pieces;
        pieces.byCover[std::vector<std::string>{"always"}] = std::move(byMesh);
        EmitUnderPieces(scene, "coverage", pi, pieces, "always");
        stats.coverageTraits += dropped;
        stats.coverageTotal += total;
        if (dropped > 0)
            scene.warn("body", "coverage: " + std::to_string(dropped) + " of " + std::to_string(total) + " body triangles are concealed by opaque clothing (kept as under pieces)");
    }

    // --- layer 3: KokanHide ---
    if (!kokanHiders.empty()) {
        int kokan = scene.boneIndex("cf_d_kokan");
        if (kokan < 0) kokan = scene.boneIndex("cf_j_kokan");
        if (kokan < 0) {
            scene.warn("kokan", "KokanHide was requested by a worn bottom item, but this rig has no cf_d_kokan/cf_j_kokan bone; the crotch skin is left visible");
        } else {
            constexpr float kRx = 0.105f, kRy = 0.095f, kRz = 0.125f;   // metres
            const Vec3 c = scene.bones[static_cast<size_t>(kokan)].pos;
            auto kokanTest = [&](Vec3 centroid) {
                const float dx = (centroid.x - c.x) / kRx, dy = (centroid.y - c.y) / kRy, dz = (centroid.z - c.z) / kRz;
                return dx * dx + dy * dy + dz * dz <= 1.0f;
            };
            for (size_t pi = 0; pi < partCount; ++pi) {
                if (scene.parts[pi].id != "body") continue;
                const std::vector<int> meshIndices = scene.parts[pi].meshes;
                UnderPieceSet pieces;
                size_t total = 0, dropped = 0;
                for (int mi : meshIndices) {
                    if (mi < 0 || static_cast<size_t>(mi) >= scene.meshes.size()) continue;
                    SceneMesh& m = scene.meshes[static_cast<size_t>(mi)];
                    for (auto& sub : m.submeshes) {
                        std::vector<uint32_t> keep;
                        for (size_t t = 0; t + 2 < sub.indices.size(); t += 3) {
                            ++total;
                            const uint32_t i0 = sub.indices[t], i1 = sub.indices[t + 1], i2 = sub.indices[t + 2];
                            if (i0 >= m.vertices.size() || i1 >= m.vertices.size() || i2 >= m.vertices.size()) {
                                keep.insert(keep.end(), sub.indices.begin() + static_cast<long>(t), sub.indices.begin() + static_cast<long>(t) + 3);
                                continue;
                            }
                            if (kokanTest(triCentroid(m, i0, i1, i2))) {
                                ++dropped;
                                auto& dst = pieces.byCover[std::vector<std::string>{"kokan"}][mi][sub.material];
                                dst.insert(dst.end(), sub.indices.begin() + static_cast<long>(t), sub.indices.begin() + static_cast<long>(t) + 3);
                                continue;
                            }
                            keep.insert(keep.end(), sub.indices.begin() + static_cast<long>(t), sub.indices.begin() + static_cast<long>(t) + 3);
                        }
                        sub.indices = std::move(keep);
                    }
                }
                EmitUnderPieces(scene, "KokanHide", pi, pieces, "kokan");
                stats.kokanTraits += dropped;
                if (dropped > 0)
                    scene.warn("kokan", "KokanHide: " + std::to_string(dropped) + " crotch triangles are hidden (a bottom with KokanHide=1 is worn)");
            }
        }
    }
    stats.fallbackUsed = stats.coverageTraits > 0;
    return stats;
}

} // namespace cardbridge::assemble
