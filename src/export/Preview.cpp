#include "export/Preview.h"
#include "export/Exporter.h"
#include "export/BakeQuality.h"
#include "material/MaterialWorkbench.h"
#include "export/Translucency.h"
#include "core/ImageResample.h"

#include "assemble/Pose.h"
#include "assemble/Assembler.h"

#include <stb_image_write.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <cstring>
#include <list>
#include <thread>
#include <mutex>
#include <atomic>
#include <map>
#include <memory>
#include <numeric>
#include <set>

#include "export/ColourGrade.h"
#include "shader/Sm4.h"
#include "shader/UnityShader.h"
#include <vector>

namespace cardbridge::exporter {

struct Pt { float x, y, z; };   // used by the framing helpers (detail) and the software raster below

namespace detail {   // shared with GpuView.cpp
bool IdentityPartXf(const Mat4& m) { const Mat4 id{}; for (int i = 0; i < 16; ++i) if (m.m[i] != id.m[i]) return false; return true; }

// The game runs in linear light: sRGB textures are decoded when sampled, colour properties reach the shader as linear values and
// the frame is encoded when it is written. CARDBRIDGE_GAMMA=1 combines everything as stored instead (the old look, for comparing).
bool LinearLight() { static const bool on = !std::getenv("CARDBRIDGE_GAMMA"); return on; }

float ToLinear(float c) { return c <= 0.04045f ? c / 12.92f : std::pow((c + 0.055f) / 1.055f, 2.4f); }
float ToSrgb(float c) { return c <= 0.0031308f ? c * 12.92f : 1.055f * std::pow(c, 1.0f / 2.4f) - 0.055f; }

// Colour-typed material properties (Unity converts these, and only these, to linear): _Color.., _ShadowColor, _LineColor, _overcolorN, ...
static bool IsColourProp(const std::string& n) {
    if (n.size() > 3 && n.compare(n.size() - 3, 3, "_ST") == 0) return false;
    return n.rfind("_Color", 0) == 0 || n.rfind("_overcolor", 0) == 0 || n == "_ShadowColor" || n == "_LineColor" || n == "_SpecularColor" ||
           n == "_EmissionColor" || n == "_ambientshadow";
}

// The material as the shader sees it in linear light.
assemble::SceneMaterial LinearColours(const assemble::SceneMaterial& mat) {
    assemble::SceneMaterial m = mat;
    for (auto& pr : m.props)
        if (IsColourProp(pr.first)) { pr.second.x = ToLinear(pr.second.x); pr.second.y = ToLinear(pr.second.y); pr.second.z = ToLinear(pr.second.z); }
    return m;
}

// A material's effective render queue: its own m_CustomRenderQueue, else its shader's (Unity's rule).
int RenderQueueOf(const assemble::Scene& scene, const assemble::SceneMaterial& mat) {
    if (mat.renderQueue >= 0) return mat.renderQueue;
    if (mat.shaderIndex >= 0 && static_cast<size_t>(mat.shaderIndex) < scene.shaders.size()) return scene.shaders[static_cast<size_t>(mat.shaderIndex)].queue;
    return 2000;
}

// The alpha cutout the game applies for this material (its _Cutoff), clamped to (0,1). Materials without one return 0.
float CutoffOf(const assemble::SceneMaterial& mat) {
    for (const auto& pr : mat.props) if (pr.first == "_Cutoff") return std::min(0.999f, std::max(0.001f, pr.second.x));
    return 0.0f;
}

// Discard threshold a fragment must pass: the cutout materials discard at their _Cutoff, the true overlays blend at any alpha.
float DiscardBelow(const assemble::Scene& scene, const assemble::SceneMaterial& mat, bool blend) {
    // The opaque shader family normally draws stray low-alpha atlas texels, but a shader whose bake proved it clips
    // (shaderClipsAlpha) really cuts those texels — drawing their black RGB paints a band over the body underneath.
    if (!blend && assemble::IgnoresTextureAlpha(scene, mat)) return 0.0f;
    float cut = CutoffOf(mat);
    return cut > 0.0f ? cut : (blend ? 0.004f : 0.5f);
}

// The forward pass writes depth when the material's shader says ZWrite On (Shader Forge/main_alpha declares it in its
// FORWARDBASE pass). The transparent compositing then resolves layered garments by depth - the way the game draws a
// corset over pantyhose regardless of draw order. Unknown shaders (not in any bundle) keep the game's convention:
// Shader Forge's mod shader fallbacks write depth, so an unindexed material layers correctly too.
bool ShaderWritesDepth(const assemble::Scene& scene, const assemble::SceneMaterial& mat) {
    if (mat.shaderIndex >= 0 && static_cast<size_t>(mat.shaderIndex) < scene.shaders.size()) return scene.shaders[static_cast<size_t>(mat.shaderIndex)].zWrite;
    return true;
}

// A material the game composites in its transparent queue (queue >= 2500): the face's paint layers (eye white, iris, brow, eyelines,
// nose line â€” their closeness is meaningless, the queue order is what keeps the iris over the white), an authored translucency shader
// or an alpha-blend shader like Shader Forge/main_alpha (Transparent+40): the material blends over what is behind it, in queue order.
// The software renderers and the GPU view draw these after the depth-writing materials, alpha-blended.
bool IsOverlayMaterial(const assemble::Scene& scene, const assemble::SceneMaterial& mat) {
    if (mat.translucent) return true;
    const int q = RenderQueueOf(scene, mat);
    if (mat.alpha && q >= 2500) return true;
    if (mat.shaderIndex < 0 || static_cast<size_t>(mat.shaderIndex) >= scene.shaders.size()) return false;
    return !scene.shaders[static_cast<size_t>(mat.shaderIndex)].zWrite && q >= 2500;
}

// The nose texture is a paint decal, not a solid part of the face. Head mods build the nose into the face mesh, so the
// separate cf_O_noseline mesh can end up a fraction of a millimetre BEHIND that surface: a normal depth test then loses
// the nostrils even though the source texture still has them. The game draws these face paints in its transparent queue
// over the skin, so do the same here - skip the depth test and sample level 0 (thin strokes must not be mip-averaged
// below the material's cutoff). This is a property of the toon_nose shader family, not of any particular card.
bool IsNoseDecal(const assemble::SceneMaterial& mat) {
    return mat.shader.find("toon_nose") != std::string::npos;
}

// The lash, brow and nose paints are decals. A mod head can place the eyeline mesh a fraction of a
// millimetre behind the eye white (the lash then vanishes under a normal depth test), and a closed lid
// moves the face skin over it. The game draws these in its transparent queue over the face; mark them
// for the same pass. The eye white stays in the opaque pass so the thin lash can draw over it.
bool IsFaceInkDecal(const assemble::SceneMaterial& mat) {
    return IsNoseDecal(mat) || mat.name.find("eyeline") != std::string::npos ||
           mat.name.find("mayuge") != std::string::npos || mat.name.find("lash") != std::string::npos;
}

// The orthographic framing, shared by the renderers and the translucency brush (see Preview.h).
bool ComputeViewFraming(const assemble::Scene& scene, const std::vector<char>* hiddenParts, float W, float H, const ViewCamera& cam, ViewFraming& out) {
    Pt mn{1e30f, 1e30f, 1e30f}, mx{-1e30f, -1e30f, -1e30f};
    bool any = false;
    for (size_t pi = 0; pi < scene.parts.size(); ++pi) {
        const auto& part = scene.parts[pi];
        const char flag = hiddenParts && pi < hiddenParts->size() ? (*hiddenParts)[pi] : 0;
        if (!part.includeInExport) continue;
        if (flag != 2 && (flag || !part.visibleInPreview)) continue;
        for (int mi : part.meshes)
            for (const auto& v : scene.meshes[static_cast<size_t>(mi)].vertices) {
                any = true;
                mn = {std::min(mn.x, v.pos.x), std::min(mn.y, v.pos.y), std::min(mn.z, v.pos.z)};
                mx = {std::max(mx.x, v.pos.x), std::max(mx.y, v.pos.y), std::max(mx.z, v.pos.z)};
            }
    }
    if (!any) return false;
    out.cx = (mn.x + mx.x) * 0.5f; out.cy = (mn.y + mx.y) * 0.5f; out.cz = (mn.z + mx.z) * 0.5f;
    out.extent = std::max({mx.x - mn.x, mx.y - mn.y, mx.z - mn.z});
    out.scale = H * 0.9f / out.extent * cam.zoom;
    const float yaw = cam.yawDeg * 3.14159265f / 180.0f, pit = cam.pitchDeg * 3.14159265f / 180.0f;
    const float cs = std::cos(yaw), sn = std::sin(yaw), cp = std::cos(pit), sp = std::sin(pit);
    out.toCam[0] = -sn * cp; out.toCam[1] = sp; out.toCam[2] = cs * cp;
    return true;
}

bool ViewRayAt(const ViewFraming& f, float W, float H, const ViewCamera& cam, float px, float py, Vec3& origin, Vec3& dir) {
    const float yaw = cam.yawDeg * 3.14159265f / 180.0f, pit = cam.pitchDeg * 3.14159265f / 180.0f;
    const float cs = std::cos(yaw), sn = std::sin(yaw), cp = std::cos(pit), sp = std::sin(pit);
    // The camera-space axes in world space (the transpose of the rotation project() uses).
    const float right[3] = {cs, 0.0f, sn};
    const float up[3] = {sp * sn, cp, -sp * cs};
    const float rx = (W * 0.5f + cam.panX * H - px) / f.scale;
    const float ry = (H * 0.5f + cam.panY * H - py) / f.scale;
    origin = {f.cx + right[0] * rx + up[0] * ry + f.toCam[0] * 5.0f,
              f.cy + right[1] * rx + up[1] * ry + f.toCam[1] * 5.0f,
              f.cz + right[2] * rx + up[2] * ry + f.toCam[2] * 5.0f};
    dir = {-f.toCam[0], -f.toCam[1], -f.toCam[2]};
    return true;
}
} // namespace detail

namespace {

// Box-filtered mip levels, so a 4096 atlas drawn a few hundred pixels tall does not alias into speckle.
// Level 0 is NOT copied: `base` points into the SceneTexture's own pixels (the
// scene owns them, and a ViewState is always reset before that scene is
// destroyed - the viewer resets it on load, the bake/preview ViewStates are
// locals of a call that holds the scene). Copying level 0 doubled every texture
// a preview or bake touched: 316 MB of scene textures became another 316 MB
// of mips. Levels 1.. are owned and are ~1/3 of level 0 between them.
struct Mips {
    std::vector<std::vector<uint8_t>> rgba;   // levels 1.. (rgba[0] empty)
    std::vector<int> w, h;
    const uint8_t* base = nullptr;            // level 0 pixels, owned by the SceneTexture
};

Mips BuildMips(const assemble::SceneTexture& t) {
    Mips m;
    m.rgba.emplace_back(); m.w.push_back(t.width); m.h.push_back(t.height);
    m.base = t.rgba.data();
    while (m.w.back() > 1 && m.h.back() > 1) {
        const uint8_t* src = m.rgba.size() > 1 ? m.rgba.back().data() : m.base;
        int sw = m.w.back(), sh = m.h.back(), dw = sw / 2, dh = sh / 2;
        std::vector<uint8_t> dst(static_cast<size_t>(dw) * dh * 4);
        for (int y = 0; y < dh; ++y)
            for (int x = 0; x < dw; ++x)
                for (int c = 0; c < 4; ++c) {
                    int sum = 0;
                    for (int dy = 0; dy < 2; ++dy)
                        for (int dx = 0; dx < 2; ++dx) sum += src[(static_cast<size_t>(2 * y + dy) * sw + 2 * x + dx) * 4 + c];
                    dst[(static_cast<size_t>(y) * dw + x) * 4 + c] = static_cast<uint8_t>((sum + 2) / 4);
                }
        m.rgba.push_back(std::move(dst)); m.w.push_back(dw); m.h.push_back(dh);
    }
    return m;
}

// Bilinear, wrapping.
void SampleBilinear(const Mips& m, int lvl, float u, float v, float out[4], bool clamp = false) {
    if (m.w.empty()) { out[0] = out[1] = out[2] = out[3] = 1.0f; return; }   // never built (or built from a zero-sized texture): fail soft
    lvl = std::max(0, std::min(lvl, static_cast<int>(m.w.size()) - 1));
    int w = m.w[lvl], h = m.h[lvl];
    const uint8_t* px = lvl == 0 ? m.base : m.rgba[static_cast<size_t>(lvl)].data();
    if (!px) { out[0] = out[1] = out[2] = out[3] = 1.0f; return; }
    float fx = u * w - 0.5f, fy = (1.0f - v) * h - 0.5f;
    int x0 = static_cast<int>(std::floor(fx)), y0 = static_cast<int>(std::floor(fy));
    float tx = fx - x0, ty = fy - y0;
    auto at = [&](int x, int y, int c) { if (clamp) { x = std::min(w - 1, std::max(0, x)); y = std::min(h - 1, std::max(0, y)); } else { x = ((x % w) + w) % w; y = ((y % h) + h) % h; } return px[(static_cast<size_t>(y) * w + x) * 4 + c] / 255.0f; };
    for (int c = 0; c < 4; ++c)
        out[c] = (at(x0, y0, c) * (1 - tx) + at(x0 + 1, y0, c) * tx) * (1 - ty) + (at(x0, y0 + 1, c) * (1 - tx) + at(x0 + 1, y0 + 1, c) * tx) * ty;
}

} // namespace

Bytes RenderPreviewPng(const assemble::Scene& scene, const PreviewOptions& opt) {
    // Exactly what the viewer shows and what the PMX starts with (1:1): exported
    // parts that are not hidden - not just includeInExport. hiddenParts, when
    // given, is the viewer's EffectiveHiddenParts flags; otherwise the scene's
    // own final state (startHidden / visibleInPreview) is the flags.
    auto visible = [&](size_t pi) {
        const auto& part = scene.parts[pi];
        if (!part.includeInExport) return false;
        const char flag = opt.hiddenParts && pi < opt.hiddenParts->size() ? (*opt.hiddenParts)[pi] : 0;
        if (flag == 2) return true;
        if (flag == 1) return false;
        if (part.startHidden) return false;
        if (part.underPiece) return !part.startHidden;   // visibleInPreview is false for skin kept under cloth
        return part.visibleInPreview;
    };
    // Bounds over everything that will be drawn.
    Pt mn{1e30f, 1e30f, 1e30f}, mx{-1e30f, -1e30f, -1e30f};
    for (size_t pi = 0; pi < scene.parts.size(); ++pi) {
        if (!visible(pi)) continue;
        for (int mi : scene.parts[pi].meshes)
            for (const auto& v : scene.meshes[static_cast<size_t>(mi)].vertices) {
                mn = {std::min(mn.x, v.pos.x), std::min(mn.y, v.pos.y), std::min(mn.z, v.pos.z)};
                mx = {std::max(mx.x, v.pos.x), std::max(mx.y, v.pos.y), std::max(mx.z, v.pos.z)};
            }
    }
    int W = opt.viewWidth * opt.views, H = opt.viewHeight;
    std::vector<uint8_t> img(static_cast<size_t>(W) * H * 4, 0);
    for (size_t i = 0; i < img.size(); i += 4) { img[i] = 226; img[i + 1] = 228; img[i + 2] = 232; img[i + 3] = 255; }
    if (mn.x > mx.x) {
        Bytes out;
        stbi_write_png_to_func([](void* c, void* d, int n) { auto* b = static_cast<Bytes*>(c); b->insert(b->end(), static_cast<uint8_t*>(d), static_cast<uint8_t*>(d) + n); },
                               &out, W, H, 4, img.data(), W * 4);
        return out;
    }
    // One scale for all views: the largest extent of the model, so front and side match.
    float cx = (mn.x + mx.x) * 0.5f, cz = (mn.z + mx.z) * 0.5f;
    float radius = std::max({mx.x - mn.x, mx.z - mn.z}) * 0.5f;
    float spanY = mx.y - mn.y;
    float y0 = mn.y + opt.yBottom * spanY, y1 = mn.y + opt.yTop * spanY;
    bool closeUp = (opt.yTop - opt.yBottom) < 0.9f;
    if (closeUp) {   // centre a close-up on the geometry inside its window, not on the whole model
        Pt wn{1e30f, 1e30f, 1e30f}, wx{-1e30f, -1e30f, -1e30f};
        for (size_t pi = 0; pi < scene.parts.size(); ++pi) {
            if (!visible(pi)) continue;
            for (int mi : scene.parts[pi].meshes)
                for (const auto& v : scene.meshes[static_cast<size_t>(mi)].vertices) {
                    if (v.pos.y < y0 || v.pos.y > y1) continue;
                    wn = {std::min(wn.x, v.pos.x), 0, std::min(wn.z, v.pos.z)};
                    wx = {std::max(wx.x, v.pos.x), 0, std::max(wx.z, v.pos.z)};
                }
        }
        if (wn.x <= wx.x) { cx = (wn.x + wx.x) * 0.5f; cz = (wn.z + wx.z) * 0.5f; }
    }
    float scale = closeUp ? static_cast<float>(opt.viewHeight) / (y1 - y0)
                          : std::min(static_cast<float>(opt.viewHeight) * 0.96f / spanY, static_cast<float>(opt.viewWidth) * 0.96f / (2.0f * radius));

    std::vector<Mips> mips(scene.textures.size());
    std::vector<bool> mipsBuilt(scene.textures.size(), false);
    for (int view = 0; view < opt.views; ++view) {
        float yaw = opt.yawDegrees[view] * 3.14159265f / 180.0f;
        float cs = std::cos(yaw), sn = std::sin(yaw);
        int ox = view * opt.viewWidth;
        std::vector<float> zbuf(static_cast<size_t>(opt.viewWidth) * opt.viewHeight, -1e30f);

        auto project = [&](const assemble::SceneVertex& v, float& sx, float& sy, float& sz, float& nz) {
            float x = v.pos.x - cx, z = v.pos.z - cz;
            // Camera on the +Z side looking back at the model (the model faces +Z): screen x is -x.
            float rx = x * cs + z * sn, rz = -x * sn + z * cs;
            sx = opt.viewWidth * 0.5f - rx * scale;
            sy = closeUp ? opt.viewHeight - (v.pos.y - y0) * scale : opt.viewHeight - 0.02f * opt.viewHeight - (v.pos.y - mn.y) * scale;
            sz = rz;
            float nx = v.normal.x * cs + v.normal.z * sn, nzz = -v.normal.x * sn + v.normal.z * cs;
            (void)nx;
            nz = nzz;
        };

        // The game's transparent compositing: materials that run depth-test-only (the face's paint layers) are drawn after
        // the depth-writing ones, alpha-blended and without writing depth, in render-queue order (the iris over the white).
        struct Proj { std::vector<Pt> P; std::vector<float> NZ; };
        std::vector<Proj> proj(scene.meshes.size());
        std::vector<char> projDone(scene.meshes.size(), 0);
        struct Item { int mi, sub, queue; bool overlay; };
        // Co-located translucent twins of an opaque layer: interior linings, never visible from outside (the PMX writes them inside-out).
        const std::vector<char> linings = ColocatedLinings(scene);
        std::vector<Item> items;
        for (size_t pi = 0; pi < scene.parts.size(); ++pi) {
            if (!visible(pi)) continue;
            for (int mi : scene.parts[pi].meshes) {
                const auto& mesh = scene.meshes[static_cast<size_t>(mi)];
                for (size_t si = 0; si < mesh.submeshes.size(); ++si) {
                    const auto& mat = scene.materials[static_cast<size_t>(mesh.submeshes[si].material)];
                    if (mat.hidden) continue;
                    if (static_cast<size_t>(mesh.submeshes[si].material) < linings.size() &&
                    IsInteriorLining(linings[static_cast<size_t>(mesh.submeshes[si].material)])) continue;
                    items.push_back({mi, static_cast<int>(si), detail::RenderQueueOf(scene, mat), detail::IsOverlayMaterial(scene, mat)});
                }
            }
        }
        auto drawSub = [&](int mi, int subIdx, bool blend) {
            const auto& mesh = scene.meshes[static_cast<size_t>(mi)];
            if (!projDone[static_cast<size_t>(mi)]) {
                projDone[static_cast<size_t>(mi)] = 1;
                auto& pj = proj[static_cast<size_t>(mi)];
                pj.P.resize(mesh.vertices.size());
                pj.NZ.resize(mesh.vertices.size());
                for (size_t i = 0; i < mesh.vertices.size(); ++i) {
                    float sx, sy, sz, nz;
                    project(mesh.vertices[i], sx, sy, sz, nz);
                    pj.P[i] = {sx, sy, sz};
                    pj.NZ[i] = nz;
                }
            }
            const Proj& pj = proj[static_cast<size_t>(mi)];
            const Pt* P = pj.P.data();
            const float* NZ = pj.NZ.data();
            const auto& sub = mesh.submeshes[static_cast<size_t>(subIdx)];
            const auto& mat = scene.materials[static_cast<size_t>(sub.material)];
            const assemble::SceneTexture* tex = mat.texture >= 0 ? &scene.textures[static_cast<size_t>(mat.texture)] : nullptr;
            for (size_t t = 0; t + 2 < sub.indices.size(); t += 3) {
                uint32_t i0 = sub.indices[t], i1 = sub.indices[t + 1], i2 = sub.indices[t + 2];
                const Pt &a = P[i0], &b = P[i1], &c = P[i2];
                float minx = std::floor(std::min({a.x, b.x, c.x})), maxx = std::ceil(std::max({a.x, b.x, c.x}));
                float miny = std::floor(std::min({a.y, b.y, c.y})), maxy = std::ceil(std::max({a.y, b.y, c.y}));
                int x0 = std::max(0, static_cast<int>(minx)), x1 = std::min(opt.viewWidth - 1, static_cast<int>(maxx));
                int y0 = std::max(0, static_cast<int>(miny)), y1 = std::min(opt.viewHeight - 1, static_cast<int>(maxy));
                float den = (b.y - c.y) * (a.x - c.x) + (c.x - b.x) * (a.y - c.y);
                if (std::fabs(den) < 1e-8f) continue;
                int lod = 0;
                const Mips* mp = nullptr;
                if (tex) {
                    size_t ti = static_cast<size_t>(mat.texture);
                    if (!mipsBuilt[ti]) { mips[ti] = BuildMips(*tex); mipsBuilt[ti] = true; }
                    mp = &mips[ti];
                    const auto &t0 = mesh.vertices[i0].uv, &t1 = mesh.vertices[i1].uv, &t2 = mesh.vertices[i2].uv;
                    float uvArea = std::fabs((t1.x - t0.x) * (t2.y - t0.y) - (t2.x - t0.x) * (t1.y - t0.y)) * 0.5f * tex->width * tex->height;
                    float scrArea = std::fabs(den) * 0.5f;
                    if (scrArea > 1e-6f && uvArea > scrArea)
                        lod = std::min(static_cast<int>(mp->w.size()) - 1, static_cast<int>(std::floor(0.5f * std::log2(uvArea / scrArea) + 0.5f)));
                    if (blend && detail::IsFaceInkDecal(mat)) lod = 0;
                    if (mat.cardSkin || mat.mainUvFromUv1) lod = 0;   // thin body-paint strokes must not be mip-averaged away   // keep thin authored strokes above the cutoff
                }
                for (int y = y0; y <= y1; ++y)
                    for (int x = x0; x <= x1; ++x) {
                        float px = x + 0.5f, py = y + 0.5f;
                        float l0 = ((b.y - c.y) * (px - c.x) + (c.x - b.x) * (py - c.y)) / den;
                        float l1 = ((c.y - a.y) * (px - c.x) + (a.x - c.x) * (py - c.y)) / den;
                        float l2 = 1.0f - l0 - l1;
                        if (l0 < -1e-4f || l1 < -1e-4f || l2 < -1e-4f) continue;
                        float z = l0 * a.z + l1 * b.z + l2 * c.z;
                        size_t zi = static_cast<size_t>(y) * opt.viewWidth + x;
                        const bool writeZ = !blend || detail::ShaderWritesDepth(scene, mat);
                        const bool decal = blend && detail::IsFaceInkDecal(mat);
                        if (!decal && (blend ? (z < zbuf[zi]) : (z <= zbuf[zi]))) continue;
                        float r = mat.diffuse.x, g = mat.diffuse.y, bl = mat.diffuse.z, al = 1.0f;
                        if (tex) {
                            const auto& u0 = mesh.vertices[i0].uv; const auto& u1 = mesh.vertices[i1].uv; const auto& u2 = mesh.vertices[i2].uv;
                            float u = l0 * u0.x + l1 * u1.x + l2 * u2.x, v = l0 * u0.y + l1 * u1.y + l2 * u2.y;
                            // Unity's _MainTex_ST (the eye-look controller's iris placement, MaterialEditor tiling), the same
                            // transform the GPU fallback shader applies: without it the eye quad samples the whole iris atlas.
                            const Vec4 st = assemble::MainTextureSt(mat);
                            u = u * st.x + st.z; v = v * st.y + st.w;
                            u -= std::floor(u); v -= std::floor(v);
                            float tc[4];
                            SampleBilinear(*mp, lod, u, v, tc);
                            r *= tc[0]; g *= tc[1]; bl *= tc[2]; al = tc[3];
                        }
                        if (al < detail::DiscardBelow(scene, mat, blend)) continue;
                        float nz = std::fabs(l0 * NZ[i0] + l1 * NZ[i1] + l2 * NZ[i2]);
                        // Two-tone toon: lit side full colour, shade side tinted by the material's shadow colour.
                        float lit = std::min(1.0f, std::max(0.0f, (nz - 0.35f) / 0.2f));
                        float shade = 1.0f;
                        r *= (mat.shadow.x + (1.0f - mat.shadow.x) * lit);
                        g *= (mat.shadow.y + (1.0f - mat.shadow.y) * lit);
                        bl *= (mat.shadow.z + (1.0f - mat.shadow.z) * lit);
                        if (writeZ) zbuf[zi] = z;
                        uint8_t* o = &img[(static_cast<size_t>(y) * W + ox + x) * 4];
                        if (blend) {
                            const float a = std::min(1.0f, std::max(0.0f, al));
                            o[0] = static_cast<uint8_t>(std::min(255.0f, std::max(0.0f, r * a + (o[0] / 255.0f) * (1.0f - a)) * 255.0f));
                            o[1] = static_cast<uint8_t>(std::min(255.0f, std::max(0.0f, g * a + (o[1] / 255.0f) * (1.0f - a)) * 255.0f));
                            o[2] = static_cast<uint8_t>(std::min(255.0f, std::max(0.0f, bl * a + (o[2] / 255.0f) * (1.0f - a)) * 255.0f));
                        } else {
                            o[0] = static_cast<uint8_t>(std::min(255.0f, r * shade * 255.0f));
                            o[1] = static_cast<uint8_t>(std::min(255.0f, g * shade * 255.0f));
                            o[2] = static_cast<uint8_t>(std::min(255.0f, bl * shade * 255.0f));
                        }
                    }
            }
        };
        for (const auto& it : items) if (!it.overlay) drawSub(it.mi, it.sub, false);
        std::stable_sort(items.begin(), items.end(), [](const Item& a, const Item& b) { return a.queue < b.queue; });
        for (const auto& it : items) if (it.overlay) drawSub(it.mi, it.sub, true);
    }
    Bytes out;
    stbi_write_png_to_func([](void* c, void* d, int n) { auto* b = static_cast<Bytes*>(c); b->insert(b->end(), static_cast<uint8_t*>(d), static_cast<uint8_t*>(d) + n); },
                           &out, W, H, 4, img.data(), W * 4);
    return out;
}


// A scene shader ready to run: its forward-pass programs decoded.
struct ShaderRuntime {
    bool ok = false;
    std::vector<shader::UnityProgram> programs;
    size_t pi = 0, vi = 0;
    shader::Sm4Program ps, vs;
    // vertex output register -> pixel input register, per pixel input element
    struct Link { uint32_t vsReg, psReg, mask; };
    std::vector<Link> links;
};

struct ViewState {
    std::vector<Mips> mips;
    std::vector<bool> built;
    std::mutex mipMutex;   // mip chains are built lazily inside threaded shaders: build+sample must not race
    std::vector<std::unique_ptr<ShaderRuntime>> shaders;   // per Scene::shaders
    // Per scene: materials that are a co-located translucent twin of an opaque one (a garment's lining); culled from every
    // outside view, matching the PMX (drawn inside-out). Cached here so the interactive view's per-frame cost stays flat.
    const assemble::Scene* liningsScene = nullptr;
    std::vector<char> linings;
};

namespace {

// Builds one scene texture's mip chain on first use (also used by the export bake and create jobs).
void BuildTexMips(const assemble::Scene& scene, ViewState& st, int ti);

const ShaderRuntime* GetShader(const assemble::Scene& scene, ViewState& st, int index) {
    if (index < 0 || static_cast<size_t>(index) >= scene.shaders.size()) return nullptr;
    if (st.shaders.size() != scene.shaders.size()) st.shaders.resize(scene.shaders.size());
    auto& slot = st.shaders[static_cast<size_t>(index)];
    if (!slot) {
        slot = std::make_unique<ShaderRuntime>();
        auto& sr = *slot;
        Bytes blob(scene.shaders[static_cast<size_t>(index)].blob.begin(), scene.shaders[static_cast<size_t>(index)].blob.end());
        sr.programs = shader::ParseUnityShaderBlob(blob, nullptr);
        if (shader::PickForwardPass(sr.programs, sr.pi, sr.vi) && shader::DecodeSm4(sr.programs[sr.pi].code.tokens, sr.ps, nullptr) &&
            shader::DecodeSm4(sr.programs[sr.vi].code.tokens, sr.vs, nullptr)) {
            for (const auto& in : sr.programs[sr.pi].code.inputs)
                for (const auto& o : sr.programs[sr.vi].code.outputs)
                    if (in.semantic == o.semantic && in.index == o.index && in.semantic != "SV_IsFrontFace")
                        sr.links.push_back({o.reg, in.reg, in.mask & o.mask});
            sr.ok = true;
            if (const char* dis = std::getenv("CARDBRIDGE_DEBUG_SHADER"))
                if (std::string(dis) == scene.shaders[static_cast<size_t>(index)].name) {
                    std::fprintf(stderr, "shader %s PS disassembly (%zu instr):\n%s\n", scene.shaders[static_cast<size_t>(index)].name.c_str(), sr.ps.code.size(), shader::DisassembleSm4(sr.ps).c_str());
                    for (const auto& l : sr.links) std::fprintf(stderr, "  link vs r%u -> ps r%u mask %u\n", l.vsReg, l.psReg, l.mask);
                }
            if (const char* dis = std::getenv("CARDBRIDGE_DEBUG_SHADER"))
                if (std::string(dis) == scene.shaders[static_cast<size_t>(index)].name) {
                    std::fprintf(stderr, "shader %s PS resources/cbuffers:\n", scene.shaders[static_cast<size_t>(index)].name.c_str());
                    for (const auto& cb : sr.programs[sr.pi].cbuffers)
                        for (const auto& v : cb.params) std::fprintf(stderr, "  cb slot %d off %u : %s\n", cb.slot, v.offset, v.name.c_str());
                    for (const auto& t : sr.programs[sr.pi].textures) std::fprintf(stderr, "  texture reg %u sampler %u : %s\n", t.reg, t.sampler, t.name.c_str());
                    std::fprintf(stderr, "  ps inputs:\n");
                    for (const auto& in : sr.programs[sr.pi].code.inputs) std::fprintf(stderr, "   %s%u r%u mask %u\n", in.semantic.c_str(), in.index, in.reg, in.mask);
                }
            if (const char* dis = std::getenv("CARDBRIDGE_DEBUG_SHADER"))
                if (std::string(dis) == scene.shaders[static_cast<size_t>(index)].name)
                    std::fprintf(stderr, "shader %s VS disassembly (%zu instr):\n%s\n", scene.shaders[static_cast<size_t>(index)].name.c_str(), sr.vs.code.size(), shader::DisassembleSm4(sr.vs).c_str());
            if (const char* dis = std::getenv("CARDBRIDGE_DEBUG_SHADER"))
                if (std::string(dis) == scene.shaders[static_cast<size_t>(index)].name) {
                    std::fprintf(stderr, "  vs inputs:\n");
                    for (const auto& in : sr.programs[sr.vi].code.inputs) std::fprintf(stderr, "   %s%u r%u mask %u\n", in.semantic.c_str(), in.index, in.reg, in.mask);
                }
        }
    }
    return slot->ok ? slot.get() : nullptr;
}

// Fills a constant buffer from the material (colours, floats, texture scale/offset) and the fixed scene lighting.
struct CbSet {
    std::vector<std::vector<float>> data;   // by slot
    std::vector<const float*> ptr;
};
void FillConstants(const shader::UnityProgram& prog, const assemble::SceneMaterial& mat, const float lightDir[3], const float camPos[3], CbSet& out,
                   const std::vector<std::pair<std::string, Vec4>>* globals = nullptr) {
    out.data.assign(8, {});
    // A Unity shader can declare several constant buffers that all land in the same hardware slot (the
    // KKS Koikano/* family does). Each such cb carries its own slice of the slot. Clearing the slot for
    // every cb wiped the values the earlier ones had just written, so every colour, float and texture
    // transform reached the emulator as zero: the game's shaders drew body, hands and clothes flat black
    // or blue while the plain (as-exported) path, which does not fill constants, looked right. Clear a
    // slot once, then grow it when a later cb needs more room; the params of all cbs share the buffer.
    std::array<bool, 8> slotCleared{};
    for (const auto& cb : prog.cbuffers) {
        if (cb.slot < 0 || cb.slot >= 8) continue;
        auto& d = out.data[static_cast<size_t>(cb.slot)];
        const size_t need = cb.size / 4 + 16;
        if (!slotCleared[static_cast<size_t>(cb.slot)]) { d.assign(need, 0.0f); slotCleared[static_cast<size_t>(cb.slot)] = true; }
        else if (d.size() < need) d.resize(need, 0.0f);
        for (const auto& pm : cb.params) {
            float* f = &d[pm.offset / 4];
            if (pm.isMatrix) {   // unity_ObjectToWorld / WorldToObject / MatrixVP: identity (the scene is already in world space)
                for (uint32_t i = 0; i < 4; ++i) f[i * 4 + i] = 1.0f;
                continue;
            }
            if (pm.name == "_LightColor0") {
                static const float lightColour = std::getenv("CARDBRIDGE_LIGHT") ? static_cast<float>(std::atof(std::getenv("CARDBRIDGE_LIGHT"))) : 1.0f;
                f[0] = f[1] = f[2] = f[3] = lightColour;
                continue;
            }
            if (pm.name == "_WorldSpaceLightPos0") { f[0] = lightDir[0]; f[1] = lightDir[1]; f[2] = lightDir[2]; f[3] = 0.0f; continue; }
            if (pm.name == "_WorldSpaceCameraPos") { f[0] = camPos[0]; f[1] = camPos[1]; f[2] = camPos[2]; continue; }
            // The IBL (image-based-lighting) family samples unity_SHAr..unity_OcclusionMaskSelector for its ambient
            // and its occlusion. Unity fills them from the scene's lighting; here there is one headlight, so a strong,
            // neutral hemisphere is synthesised - without it the IBL shaders see a black environment and render black.
            // unity_SHBr/g/b stay 0 (no directional asymmetry); unity_SHC stays 0 (no opposite-lobe).
            if (pm.name == "unity_SHAr" || pm.name == "unity_SHAg" || pm.name == "unity_SHAb") { f[0] = f[1] = f[2] = f[3] = 0.45f; continue; }
            // unity_AmbientSky / Equator / Ground are the built-in ambient lights of the "skybox" family (the
            // UnityChan toon shaders read AmbientSky for their base). Left at zero those shaders multiply their
            // whole surface by nothing and bake / draw it black; a neutral sky matches the hemisphere above.
            if (pm.name == "unity_AmbientSky" || pm.name == "unity_AmbientEquator" || pm.name == "unity_AmbientGround") { f[0] = f[1] = f[2] = f[3] = 0.45f; continue; }
            if (pm.name == "unity_SHC" || pm.name == "unity_SHBr" || pm.name == "unity_SHBg" || pm.name == "unity_SHBb") { f[0] = f[1] = f[2] = f[3] = 0.0f; continue; }
            if (pm.name == "unity_OcclusionMaskSelector") { f[0] = 1.0f; f[1] = 1.0f; f[2] = 0.0f; f[3] = 1.0f; continue; }   // Unity's built-in: RGB occlusion, full pass
            // Unity's unity_SpecCube*_HDR carries the decode scale/bias of the reflection probes; zero kills the IBL
            // reflection term entirely (the env light is then 0 and the garment renders black). A partial scale keeps
            // the maker's sheen without washing the garment out (the fallback sample is plain white).
            if (pm.name == "unity_SpecCube0_HDR" || pm.name == "unity_SpecCube1_HDR") { f[0] = 0.55f; f[1] = 0.55f; f[2] = 0.55f; f[3] = 0.55f; continue; }
            if (pm.name == "unity_SpecCube0_ProbePosition" || pm.name == "unity_SpecCube1_ProbePosition") { f[0] = 0.0f; f[1] = 0.0f; f[2] = 0.0f; f[3] = 1.0f; continue; }
            bool found = false;
            for (const auto& pr : mat.props) if (pr.first == pm.name) { f[0] = pr.second.x; f[1] = pr.second.y; f[2] = pr.second.z; f[3] = pr.second.w; found = true; }
            if (!found && globals)
                for (const auto& pr : *globals) if (pr.first == pm.name) { f[0] = pr.second.x; f[1] = pr.second.y; f[2] = pr.second.z; f[3] = pr.second.w; found = true; }
            if (found) continue;
            if (std::getenv("CARDBRIDGE_DEBUG_CB") && !(pm.name.size() > 3 && pm.name.compare(pm.name.size() - 3, 3, "_ST") == 0))
                std::fprintf(stderr, "cb-missing %s: %s\n", mat.name.c_str(), pm.name.c_str());
            if (pm.name.size() > 3 && pm.name.compare(pm.name.size() - 3, 3, "_ST") == 0) {
                std::string tex = pm.name.substr(0, pm.name.size() - 3);
                f[0] = 1; f[1] = 1;
                for (const auto& tb : mat.texProps) if (tb.name == tex) { f[0] = tb.st.x; f[1] = tb.st.y; f[2] = tb.st.z; f[3] = tb.st.w; }
            }
        }
    }
    if (std::getenv("CARDBRIDGE_DEBUG_CBV") && mat.name == std::getenv("CARDBRIDGE_DEBUG_CBV") && prog.isPixel())
        for (const auto& cb : prog.cbuffers) {
            if (cb.slot < 0 || cb.slot >= 8) continue;
            for (const auto& pm : cb.params) { const float* f = &out.data[static_cast<size_t>(cb.slot)][pm.offset / 4]; std::fprintf(stderr, "cbv cb%d[%u] %s = %.3f %.3f %.3f %.3f\n", cb.slot, pm.offset / 16, pm.name.c_str(), f[0], f[1], f[2], f[3]); }
        }
    out.ptr.assign(8, nullptr);
    for (size_t i = 0; i < 8; ++i) if (!out.data[i].empty()) out.ptr[i] = out.data[i].data();
}

// One resolved texture binding per texture register: computed on the first sample of that register and reused for the rest of this
// MatTextures' life (one material's bake pass). Without it every sample re-ran a linear scan of the program's texture table and of the
// material's and scene's texture bindings, with a string compare each â€” millions of compares per 1024x1024 bake.
struct Binding {
    const std::string* name = nullptr;   // points into the (stable) program table
    int sceneTex = -1;                   // index into Scene::textures; -1 = no binding (shader default)
    bool clamp = false;                  // resolved wrap clamp of Scene::textures[sceneTex]
    bool globalTex = false;              // bound via the scene's global textures (sampled at level 0, like before)
};
struct MatTextures : shader::ISm4Textures {
    const assemble::Scene* scene = nullptr;
    ViewState* st = nullptr;
    const shader::UnityProgram* prog = nullptr;
    const assemble::SceneMaterial* mat = nullptr;
    float lod = 0;
    bool trace = false;
    bool decodeSrgb = false;   // sRGB-flagged textures give linear values (a create job run in linear light)
    mutable Binding bind_[128];
    mutable bool bindValid_[128] = {};
    mutable Binding scratch_;   // resolve result for out-of-range registers
    void Sample(int t, int, const float coord[4], float lodIn, float out[4]) override {
        SampleImpl(t, coord, lodIn, out);
        if (trace) {
            const std::string* nm = nullptr;
            for (const auto& b : prog->textures) if (static_cast<int>(b.reg) == t) nm = &b.name;
            std::fprintf(stderr, "  sample t%d %s uv(%.3f %.3f) -> %.3f %.3f %.3f %.3f\n", t, nm ? nm->c_str() : "?", coord[0], coord[1], out[0], out[1], out[2], out[3]);
        }
    }
    const Binding& Resolve(int t) const {
        if (t < 0 || t >= 128) {
            // Out-of-range register (SM4 t0..t127 is the spec's range, but be safe): resolve on the fly, never cached.
            const std::string* name = nullptr;
            for (const auto& tb : prog->textures)
                if (static_cast<int>(tb.reg) == t) { name = &tb.name; break; }
            scratch_.name = name;
            scratch_.sceneTex = -1;
            scratch_.clamp = false;
            scratch_.globalTex = false;
            if (name) {
                for (const auto& tb : mat->texProps)
                    if (tb.name == *name && tb.texture >= 0) { scratch_.sceneTex = tb.texture; break; }
                if (scratch_.sceneTex < 0)
                    for (const auto& tb : scene->globalTextures)
                        if (tb.name == *name && tb.texture >= 0) { scratch_.sceneTex = tb.texture; scratch_.globalTex = true; break; }
                if (scratch_.sceneTex >= 0) scratch_.clamp = scene->textures[static_cast<size_t>(scratch_.sceneTex)].clamp;
            }
            return scratch_;
        }
        const int reg = t;
        Binding& b = bind_[reg];
        if (bindValid_[reg]) return b;
        const std::string* name = nullptr;
        for (const auto& tb : prog->textures)
            if (static_cast<int>(tb.reg) == t) { name = &tb.name; break; }
        b.name = name;
        if (name) {
            for (const auto& tb : mat->texProps)
                if (tb.name == *name && tb.texture >= 0) { b.sceneTex = tb.texture; break; }
            if (b.sceneTex < 0)
                for (const auto& tb : scene->globalTextures)
                    if (tb.name == *name && tb.texture >= 0) { b.sceneTex = tb.texture; b.globalTex = true; break; }
            if (b.sceneTex >= 0) b.clamp = scene->textures[static_cast<size_t>(b.sceneTex)].clamp;
        }
        bindValid_[reg] = true;
        return b;
    }
    void SampleImpl(int t, const float coord[4], float lodIn, float out[4]) {
        out[0] = out[1] = out[2] = out[3] = 1.0f;
        const Binding& b = Resolve(t);
        if (!b.name) return;
        static const char* const drop = std::getenv("CARDBRIDGE_DROP_TEX");
        if (drop && *b.name == drop) return;   // debug: treat this texture as missing (white)
        const int sceneIdx = b.sceneTex;
        if (sceneIdx >= 0) {
                size_t ti = static_cast<size_t>(sceneIdx);
                // A texture that was not pre-built (the bake builds all chains up front, and the translucency brush can
                // reset a built bit mid-bake): never destroy existing mips here, other workers may hold pointers into them.
                // Grow the vectors safely; anything still missing samples white, like an empty mip in SampleBilinear. The
                // pre-pass rebuilds everything on the next bake anyway.
                if (st->mips.size() < scene->textures.size()) {
                    st->mips.resize(scene->textures.size());
                    st->built.resize(scene->textures.size(), false);
                }
                if (ti < st->built.size() && !st->built[ti]) { out[0] = out[1] = out[2] = out[3] = 1.0f; return; }
                const Mips& m = st->mips[ti];
                if (b.globalTex) {   // the scene's global textures: always level 0, stored pixels, no sRGB decode
                    const bool cl = b.clamp;
                    const float u = cl ? coord[0] : coord[0] - std::floor(coord[0]), v = cl ? coord[1] : coord[1] - std::floor(coord[1]);
                    SampleBilinear(m, 0, u, v, out, cl);
                    return;
                }
                int l = std::min(static_cast<int>(m.w.size()) - 1, std::max(0, static_cast<int>(lodIn >= 0 ? lodIn : lod)));
                static const bool clampAll = std::getenv("CARDBRIDGE_CLAMP_ALL") != nullptr;   // cached: this runs per sampled texel
                const bool cl = b.clamp || clampAll;
                const float u = cl ? coord[0] : coord[0] - std::floor(coord[0]), v = cl ? coord[1] : coord[1] - std::floor(coord[1]);
                SampleBilinear(m, l, u, v, out, cl);
                if (decodeSrgb && scene->textures[ti].srgb)
                    for (int c = 0; c < 3; ++c) out[c] = out[c] <= 0.04045f ? out[c] / 12.92f : std::pow((out[c] + 0.055f) / 1.055f, 2.4f);
                return;
        }
        // A texture the material leaves empty: the shader's declared default (Unity's built-in white / black / gray / bump).
        std::string def = "white";
        if (mat->shaderIndex >= 0 && static_cast<size_t>(mat->shaderIndex) < scene->shaders.size())
            for (const auto& d : scene->shaders[static_cast<size_t>(mat->shaderIndex)].texDefaults) if (d.first == *b.name) def = d.second;
        if (def == "black") { out[0] = out[1] = out[2] = out[3] = 0.0f; }
        else if (def == "gray" || def == "grey") { out[0] = out[1] = out[2] = out[3] = 0.5f; }
        else if (def == "bump") { out[0] = 0.5f; out[1] = 0.5f; out[2] = 1.0f; out[3] = 0.5f; }   // flat normal in Unity's packed form (x in alpha)
    }
};

} // namespace

void ViewStateDeleter::operator()(ViewState* v) const { delete v; }
ViewStatePtr NewViewState() { return ViewStatePtr(new ViewState()); }

void InvalidateViewTexture(ViewState& st, int textureIndex) {
    if (textureIndex < 0 || static_cast<size_t>(textureIndex) >= st.built.size()) return;
    st.built[static_cast<size_t>(textureIndex)] = false;
}

namespace {

struct PsIn { float r[8][4]; };

// Index into Scene::textures of the material's normal map binding â€” any texProp whose name contains "normal"
// (the game uses _NormalMap and friends) â€” or -1. Used by the fallback lighting to shade from the map.
// Per-vertex tangents from the UV layout (the shaders build their normal-map frame from them).
std::vector<Vec3> ComputeTangents(const assemble::SceneMesh& m) {
    std::vector<Vec3> tan(m.vertices.size(), Vec3{0, 0, 0});
    for (const auto& sub : m.submeshes)
        for (size_t t = 0; t + 2 < sub.indices.size(); t += 3) {
            const auto &v0 = m.vertices[sub.indices[t]], &v1 = m.vertices[sub.indices[t + 1]], &v2 = m.vertices[sub.indices[t + 2]];
            float e1x = v1.pos.x - v0.pos.x, e1y = v1.pos.y - v0.pos.y, e1z = v1.pos.z - v0.pos.z;
            float e2x = v2.pos.x - v0.pos.x, e2y = v2.pos.y - v0.pos.y, e2z = v2.pos.z - v0.pos.z;
            float du1 = v1.uv.x - v0.uv.x, dv1 = v1.uv.y - v0.uv.y, du2 = v2.uv.x - v0.uv.x, dv2 = v2.uv.y - v0.uv.y;
            float det = du1 * dv2 - du2 * dv1;
            if (std::fabs(det) < 1e-12f) continue;
            float k = 1.0f / det;
            Vec3 tg{(e1x * dv2 - e2x * dv1) * k, (e1y * dv2 - e2y * dv1) * k, (e1z * dv2 - e2z * dv1) * k};
            for (int c = 0; c < 3; ++c) { auto& d = tan[sub.indices[t + static_cast<size_t>(c)]]; d = {d.x + tg.x, d.y + tg.y, d.z + tg.z}; }
        }
    for (size_t i = 0; i < tan.size(); ++i) {
        const Vec3& n = m.vertices[i].normal;
        Vec3 t = tan[i];
        float d = t.x * n.x + t.y * n.y + t.z * n.z;
        t = {t.x - n.x * d, t.y - n.y * d, t.z - n.z * d};
        float len = std::sqrt(t.x * t.x + t.y * t.y + t.z * t.z);
        tan[i] = len > 1e-8f ? Vec3{t.x / len, t.y / len, t.z / len} : Vec3{1, 0, 0};
    }
    return tan;
}

// Runs the vertex program for every vertex of a mesh and keeps what the pixel program receives.
bool RunVertexStage(const ShaderRuntime& sr, const assemble::SceneMaterial& mat, const assemble::SceneMesh& mesh, const std::vector<Vec3>& tangents,
                    const std::vector<std::pair<std::string, Vec4>>& globalProps,
                    const float lightDir[3], const float camPos[3], std::vector<PsIn>& out) {
    const auto& vp = sr.programs[sr.vi];
    CbSet cbs;
    FillConstants(vp, mat, lightDir, camPos, cbs, &globalProps);
    out.assign(mesh.vertices.size(), PsIn{});
    shader::Sm4Io io;
    io.constantBuffers = cbs.ptr;
    for (size_t i = 0; i < mesh.vertices.size(); ++i) {
        const auto& v = mesh.vertices[i];
        // Sm4Io is reused across vertices: clear both register banks first. A vertex program that does
        // not write every output register would otherwise pass the previous vertex's values - including
        // NaNs left in untouched inputs - to the pixel shader through sr.links (black hands and feet).
        std::memset(io.input, 0, sizeof(io.input));
        std::memset(io.output, 0, sizeof(io.output));
        for (const auto& in : vp.code.inputs) {
            if (in.reg >= 32) continue;
            float* r = io.input[in.reg];
            if (in.semantic == "POSITION") { r[0] = v.pos.x; r[1] = v.pos.y; r[2] = v.pos.z; r[3] = 1; }
            else if (in.semantic == "NORMAL") { r[0] = v.normal.x; r[1] = v.normal.y; r[2] = v.normal.z; r[3] = 0; }
            else if (in.semantic == "TANGENT") { r[0] = tangents[i].x; r[1] = tangents[i].y; r[2] = tangents[i].z; r[3] = 1; }
            else if (in.semantic == "TEXCOORD") { const Vec2& t = in.index == 1 ? v.uv1 : in.index == 2 ? v.uv2 : in.index == 3 ? v.uv3 : v.uv; r[0] = t.x; r[1] = t.y; r[2] = 0; r[3] = 0; }
            else if (in.semantic == "COLOR") { r[0] = r[1] = r[2] = r[3] = 1; }
        }
        io.discarded = false;
        std::string why;
        if (!shader::RunSm4(sr.vs, io, &why)) return false;
        for (const auto& l : sr.links)
            if (l.vsReg < 32 && l.psReg < 8) for (int c = 0; c < 4; ++c) if (l.mask & (1u << c)) out[i].r[l.psReg][c] = io.output[l.vsReg][c];   // registers are packed: TEXCOORD0 is xy, TEXCOORD1 zw
    }
    return true;
}

} // namespace

void RenderView(const assemble::Scene& scene, const ViewCamera& cam, int W, int H, const ViewOptions& opt, ViewState& st,
                std::vector<uint32_t>& bgra) {
    bgra.assign(static_cast<size_t>(W) * H, 0xFFE2E4E8u);
    if (st.mips.size() != scene.textures.size()) { st.mips.assign(scene.textures.size(), Mips{}); st.built.assign(scene.textures.size(), false); }
    ViewFraming vf;
    // Bounds of everything drawable, once per frame (cheap next to the raster).
    if (!detail::ComputeViewFraming(scene, opt.hiddenParts, static_cast<float>(W), static_cast<float>(H), cam, vf)) return;
    const float cx = vf.cx, cy = vf.cy, cz = vf.cz, scale = vf.scale;
    const float yaw = cam.yawDeg * 3.14159265f / 180.0f, pit = cam.pitchDeg * 3.14159265f / 180.0f;
    const float cs = std::cos(yaw), sn = std::sin(yaw), cp = std::cos(pit), sp = std::sin(pit);
    auto visible = [&](size_t pi) {
        const auto& part = scene.parts[pi];
        const char flag = opt.hiddenParts && pi < opt.hiddenParts->size() ? (*opt.hiddenParts)[pi] : 0;
        if (!part.includeInExport) return false;
        if (flag == 2) return true;   // forced on, even for a part that is hidden by default (a nude under piece)
        return part.visibleInPreview && !flag;
    };
    std::vector<float> zbuf(static_cast<size_t>(W) * H, -1e30f);
    // Scene lighting for the game's shaders: a directional light just above the camera axis (the camera looks at the model
    // from toCamera; the scene is in metres, the orthographic camera is placed a few metres away).
    const float toCam[3] = {-sn * cp, sp, cs * cp};
    float L[3] = {toCam[0], toCam[1], toCam[2]};   // the character maker's light shines straight along the view (its Directional Light faces -Z)
    { float n = std::sqrt(L[0] * L[0] + L[1] * L[1] + L[2] * L[2]); for (float& c : L) c /= n; }
    const float camPos[3] = {cx + toCam[0] * 5.0f, cy + toCam[1] * 5.0f, cz + toCam[2] * 5.0f};

    auto project = [&](const assemble::SceneVertex& v, Pt& p, float& nz) {
        float x = v.pos.x - cx, y = v.pos.y - cy, z = v.pos.z - cz;
        float rx = x * cs + z * sn, rz = -x * sn + z * cs;
        float ry = y * cp - rz * sp, rz2 = y * sp + rz * cp;
        p = {W * 0.5f - rx * scale + cam.panX * H, H * 0.5f - ry * scale + cam.panY * H, rz2};
        float nzz = -v.normal.x * sn + v.normal.z * cs;
        nz = v.normal.y * sp + nzz * cp;
    };

    const int step = std::max(1, opt.step);
    auto highlightTint = [](float& r, float& g, float& b) {   // the same warm mix GpuView uses for its hover tint
        r = r * 0.62f + 0.98f * 0.38f;
        g = g * 0.62f + 0.52f * 0.38f;
        b = b * 0.62f + 0.10f * 0.38f;
    };
    // Projected meshes, kept between the two passes (posed when a pose is on), and the draw jobs in scene order.
    struct VM { assemble::SceneMesh posed; std::vector<Pt> P; std::vector<float> NZ; std::vector<Vec3> tangents; bool done = false; };
    std::vector<VM> vms(scene.meshes.size());
    struct Job { int mi, sub, queue; bool overlay, highlight; };
    std::vector<Job> jobs;
    if (st.liningsScene != &scene) {
        // Co-located translucent twins of an opaque layer: interior linings, never visible from outside (the PMX writes them inside-out).
        st.liningsScene = &scene;
        st.linings = ColocatedLinings(scene);
    }
    const std::vector<char>& linings = st.linings;
    for (size_t pi = 0; pi < scene.parts.size(); ++pi) {
        if (!visible(pi)) continue;
        const bool highlight = static_cast<int>(pi) == opt.highlightPart;
        for (int mi : scene.parts[pi].meshes) {
            const auto& mesh = scene.meshes[static_cast<size_t>(mi)];
            for (size_t si = 0; si < mesh.submeshes.size(); ++si) {
                const auto& mat = scene.materials[static_cast<size_t>(mesh.submeshes[si].material)];
                if (mat.hidden || mat.fullyCutByAlpha) continue;   // the game's alpha test removes this entire surface
                // A co-located lining faces into its garment: culled from every view this renderer can produce.
                const int mi2 = static_cast<int>(mesh.submeshes[si].material);
                if (mi2 >= 0 && static_cast<size_t>(mi2) < linings.size() &&
                    IsInteriorLining(linings[static_cast<size_t>(mi2)])) continue;
                jobs.push_back({mi, static_cast<int>(si), detail::RenderQueueOf(scene, mat), detail::IsOverlayMaterial(scene, mat), highlight});
            }
        }
    }
    // Has a live-morph delta for this mesh (and vm.posed therefore holds the morphed copy)?
    auto morphedMesh = [&](int mi) {
        if (!opt.morphDelta || static_cast<size_t>(mi) >= opt.morphDelta->size()) return false;
        const auto& d = (*opt.morphDelta)[static_cast<size_t>(mi)];
        return !d.empty() && d.size() == scene.meshes[static_cast<size_t>(mi)].vertices.size();
    };
    auto meshOf = [&](int mi) -> const assemble::SceneMesh& {
        VM& vm = vms[static_cast<size_t>(mi)];
        if (!vm.done) {
            vm.done = true;
            const auto& restMesh = scene.meshes[static_cast<size_t>(mi)];
            const bool posed = opt.skin && opt.skin->size() >= scene.bones.size() && !opt.skin->empty();
            const int part = restMesh.part;
            const bool partMoved = opt.partTransform && part >= 0 && static_cast<size_t>(part) < opt.partTransform->size();
            const Mat4 xf = partMoved ? (*opt.partTransform)[static_cast<size_t>(part)] : Mat4{};
            const bool moved = partMoved && !detail::IdentityPartXf(xf);
            Mat4 normalXf;
            if (moved) {   // a non-uniform resize needs the inverse transpose for normals
                const Mat4 inv = inverse(xf);
                for (int i = 0; i < 4; ++i) for (int j = 0; j < 4; ++j) normalXf.m[i * 4 + j] = inv.m[j * 4 + i];
            }
            // The live morphs' offsets ride on the copied mesh, before the pose (bind-space, like the game).
            // The part edit is applied next, also in bind space, so it stays glued to the character through the skin.
            const std::vector<Vec3>* md = morphedMesh(mi) ? &(*opt.morphDelta)[static_cast<size_t>(mi)] : nullptr;
            if (posed || md || moved) {
                vm.posed = restMesh;
                if (md)
                    for (size_t i = 0; i < vm.posed.vertices.size(); ++i) {
                        Vec3& p = vm.posed.vertices[i].pos;
                        p.x += (*md)[i].x; p.y += (*md)[i].y; p.z += (*md)[i].z;
                    }
                if (moved)
                    for (auto& v : vm.posed.vertices) {
                        v.pos = xf.point(v.pos);
                        v.normal = normalize(normalXf.dir(v.normal));
                    }
                if (posed)
                    for (auto& v : vm.posed.vertices) {
                        v.pos = assemble::SkinPoint(v, *opt.skin);
                        v.normal = normalize(assemble::SkinDirection(v, *opt.skin));
                    }
            }
            const auto& mesh = (posed || md || moved) ? vm.posed : restMesh;
            vm.P.resize(mesh.vertices.size());
            vm.NZ.resize(mesh.vertices.size());
            for (size_t i = 0; i < mesh.vertices.size(); ++i) project(mesh.vertices[i], vm.P[i], vm.NZ[i]);
        }
        const bool posed = opt.skin && opt.skin->size() >= scene.bones.size() && !opt.skin->empty();
        const int part = scene.meshes[static_cast<size_t>(mi)].part;
        const bool moved = opt.partTransform && part >= 0 && static_cast<size_t>(part) < opt.partTransform->size() &&
                           !detail::IdentityPartXf((*opt.partTransform)[static_cast<size_t>(part)]);
        return (posed || moved || morphedMesh(mi)) ? vm.posed : scene.meshes[static_cast<size_t>(mi)];
    };
    auto drawSub = [&](int mi, int subIdx, bool blend, bool highlight) {
            const auto& mesh = meshOf(mi);
            VM& vm = vms[static_cast<size_t>(mi)];
            const auto& P = vm.P;
            const auto& NZ = vm.NZ;
            const auto& sub = mesh.submeshes[static_cast<size_t>(subIdx)];
            const auto& mat = scene.materials[static_cast<size_t>(sub.material)];
            const assemble::SceneTexture* tex = (opt.textured && mat.texture >= 0) ? &scene.textures[static_cast<size_t>(mat.texture)] : nullptr;
            const ShaderRuntime* sr = opt.shaded ? GetShader(scene, st, mat.shaderIndex) : nullptr;
            std::vector<PsIn> vsOut;
            CbSet psCb;
            MatTextures mt;
            const bool linear = detail::LinearLight();
            const assemble::SceneMaterial linearMat = (sr && linear) ? detail::LinearColours(mat) : assemble::SceneMaterial{};
            shader::Sm4Io io;   // reused per pixel (zeroed there); a fresh Sm4Io per pixel cost a heap allocation and 1 KB of member init each
            io.constantBuffers.reserve(16);
            io.textures = &mt;
            // A baked material already carries the game shader's colour in its texture (the CLI bakes with
            // lit=false, so bakedLit is false even though the texture is a finished UV sheet). Running the
            // shader a second time multiplies that colour by the shader's lighting again, which crushed the
            // body, hands and clothes to a flat blue plate in the export's shaded preview. Show those
            // materials through the plain textured path instead: the picture then matches the baked PMX.
            const bool alreadyBakedTex = mat.texture >= 0 && static_cast<size_t>(mat.texture) < scene.textures.size() &&
                                         scene.textures[static_cast<size_t>(mat.texture)].bakedInShaderBake;
            // mnpb evaluates to black in the SM4 interpreter whatever texture the material carries (the body's
            // anatomy pieces get the body skin texture bound); always draw it through the plain textured path.
            const bool constantColour = assemble::UsesPlainConstantPath(mat);
            if (sr && opt.mode == ViewMode::Lit && !mat.bakedLit && !alreadyBakedTex && !mat.shaderClipsAlpha && !constantColour) {   // game shaders only in Lit; diagonals replace shading entirely
                if (vm.tangents.empty()) vm.tangents = ComputeTangents(mesh);
                if (!RunVertexStage(*sr, mat, mesh, vm.tangents, scene.globalProps, L, camPos, vsOut)) sr = nullptr;
                else {
                    FillConstants(sr->programs[sr->pi], linear ? linearMat : mat, L, camPos, psCb, &scene.globalProps);
                    mt.scene = &scene; mt.st = &st; mt.prog = &sr->programs[sr->pi]; mt.mat = &mat;
                    mt.decodeSrgb = linear;
                    // The shader samples every texture its material binds, not just _MainTex (the eye-look
                    // shader's _overtex1/_overtex2 highlight masks, detail masks, colour masks, ramps...).
                    // MatTextures returns white for a texture whose mip chain is not built yet; build the
                    // shader's whole binding set before sampling or secondary maps read as opaque white and
                    // wash the surface out (the toon_eye highlight masks painted the whole iris white).
                    for (const auto& tb : mat.texProps) BuildTexMips(scene, st, tb.texture);
                    for (const auto& tb : scene.globalTextures) BuildTexMips(scene, st, tb.texture);
                }
            }
            // The normal map for the simple path (the game's shader is not in the bundle or did not run): resolved once
            // per submesh, mips built like the main texture's. Unity DXT5nm (X in alpha, Y in green).
            int nIdx = -1;
            if (opt.mode == ViewMode::Lit && !sr) {
                int best = -1, bestScore = 99;
                for (const auto& tb : mat.texProps) {
                    std::string n = tb.name;
                    for (auto& ch : n) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
                    if (n.find("mask") != std::string::npos) continue;   // _NormalMask is a mask, not a tangent-space normal map
                    const bool isN = n.find("normal") != std::string::npos || n.find("nmap") != std::string::npos || n.find("bump") != std::string::npos;
                    if (!isN) continue;
                    int score = 1;
                    if (n == "_normalmap") score = 0;                     // the base normal map (the strongest shading cue)
                    else if (n.find("detail") != std::string::npos) score = 3;
                    else if (n.find("bump") != std::string::npos) score = 2;
                    if (score >= bestScore) continue;
                    if (tb.texture >= 0) { bestScore = score; best = tb.texture; }
                }
                nIdx = best;
            }
            const Mips* nmp = nullptr;
            if (nIdx >= 0 && static_cast<size_t>(nIdx) < scene.textures.size()) {
                const size_t ni = static_cast<size_t>(nIdx);
                if (st.mips.size() != scene.textures.size()) { st.mips.assign(scene.textures.size(), Mips{}); st.built.assign(scene.textures.size(), false); }
                if (!st.built[ni]) { st.mips[ni] = BuildMips(scene.textures[ni]); st.built[ni] = true; }
                nmp = &st.mips[ni];
                if (vm.tangents.empty()) vm.tangents = ComputeTangents(mesh);
            }
            for (size_t t = 0; t + 2 < sub.indices.size(); t += 3) {
                uint32_t i0 = sub.indices[t], i1 = sub.indices[t + 1], i2 = sub.indices[t + 2];
                const Pt &a = P[i0], &b = P[i1], &c = P[i2];
                float minx = std::min({a.x, b.x, c.x}), maxx = std::max({a.x, b.x, c.x});
                float miny = std::min({a.y, b.y, c.y}), maxy = std::max({a.y, b.y, c.y});
                if (maxx < 0 || maxy < 0 || minx >= W || miny >= H) continue;
                int x0 = std::max(0, static_cast<int>(std::floor(minx))), x1 = std::min(W - 1, static_cast<int>(std::ceil(maxx)));
                int y0 = std::max(0, static_cast<int>(std::floor(miny))), y1 = std::min(H - 1, static_cast<int>(std::ceil(maxy)));
                float den = (b.y - c.y) * (a.x - c.x) + (c.x - b.x) * (a.y - c.y);
                if (std::fabs(den) < 1e-8f) continue;
                int lod = 0;
                const Mips* mp = nullptr;
                if (tex) {
                    size_t ti = static_cast<size_t>(mat.texture);
                    if (!st.built[ti]) { st.mips[ti] = BuildMips(*tex); st.built[ti] = true; }
                    mp = &st.mips[ti];
                    const auto &t0 = mesh.vertices[i0].uv, &t1 = mesh.vertices[i1].uv, &t2 = mesh.vertices[i2].uv;
                    float uvArea = std::fabs((t1.x - t0.x) * (t2.y - t0.y) - (t2.x - t0.x) * (t1.y - t0.y)) * 0.5f * tex->width * tex->height;
                    float scrArea = std::fabs(den) * 0.5f;
                    if (scrArea > 1e-6f && uvArea > scrArea)
                        lod = std::min(static_cast<int>(mp->w.size()) - 1, static_cast<int>(std::floor(0.5f * std::log2(uvArea / scrArea) + 0.5f)));
                    if (blend && detail::IsFaceInkDecal(mat)) lod = 0;
                    if (mat.cardSkin || mat.mainUvFromUv1) lod = 0;   // thin body-paint strokes must not be mip-averaged away
                }
                for (int y = y0 - (y0 % step); y <= y1; y += step)
                    for (int x = x0 - (x0 % step); x <= x1; x += step) {
                        if (x < 0 || y < 0) continue;
                        float px = x + 0.5f, py = y + 0.5f;
                        float l0 = ((b.y - c.y) * (px - c.x) + (c.x - b.x) * (py - c.y)) / den;
                        float l1 = ((c.y - a.y) * (px - c.x) + (a.x - c.x) * (py - c.y)) / den;
                        float l2 = 1.0f - l0 - l1;
                        if (l0 < -1e-4f || l1 < -1e-4f || l2 < -1e-4f) continue;
                        float z = l0 * a.z + l1 * b.z + l2 * c.z;
                        size_t zi = static_cast<size_t>(y) * W + x;
                        const bool writeZ = !blend || detail::ShaderWritesDepth(scene, mat);
                        const bool decal = blend && detail::IsFaceInkDecal(mat);
                        if (!decal && (blend ? (z < zbuf[zi]) : (z <= zbuf[zi]))) continue;
                        float r = mat.diffuse.x, g = mat.diffuse.y, bl = mat.diffuse.z, al = 1.0f;
                        // Diagnostic view modes (spec S13): per-pixel substitution of the shading, never touching
                        // the game's shader path. They fall through to the same write-out below. Lit is unchanged.
                        const bool diag = opt.mode != ViewMode::Lit && opt.mode != ViewMode::Unlit;
                        const bool wire = opt.mode == ViewMode::Wireframe;
                        const int matIdx = static_cast<int>(&mat - scene.materials.data());
                        const DiagnosticMaterial* dm = (opt.diagnostics && matIdx >= 0 && static_cast<size_t>(matIdx) < opt.diagnostics->size())
                                                          ? &(*opt.diagnostics)[static_cast<size_t>(matIdx)] : nullptr;
                        if (wire) {
                            // Triangle edges only: barycentric distance to the nearest edge, 1.4 px thick.
                            const double la = std::hypot(b.x - c.x, b.y - c.y), lb = std::hypot(c.x - a.x, c.y - a.y), lc = std::hypot(a.x - b.x, a.y - b.y);
                            const float ha = static_cast<float>(std::fabs(den) / std::max(1e-5, la));
                            const float hb = static_cast<float>(std::fabs(den) / std::max(1e-5, lb));
                            const float hc = static_cast<float>(std::fabs(den) / std::max(1e-5, lc));
                            if (l0 * ha < 1.4f || l1 * hb < 1.4f || l2 * hc < 1.4f) {
                                r = g = bl = 0.07f;   // dark charcoal edges over the light background
                                al = 1.0f;
                            } else {
                                continue;   // no fill â€” only the edges
                            }
                        } else if (diag && opt.mode != ViewMode::BaseColor) {
                            const Vec3& na = mesh.vertices[i0].normal, &nb = mesh.vertices[i1].normal, &nc = mesh.vertices[i2].normal;
                            const Vec3 n = normalize(Vec3{l0 * na.x + l1 * nb.x + l2 * nc.x, l0 * na.y + l1 * nb.y + l2 * nc.y, l0 * na.z + l1 * nb.z + l2 * nc.z});
                            switch (opt.mode) {
                            case ViewMode::Normal:
                                r = n.x * 0.5f + 0.5f; g = n.y * 0.5f + 0.5f; bl = n.z * 0.5f + 0.5f; break;
                            case ViewMode::Roughness:
                                r = g = bl = dm ? dm->roughness : 0.7f; break;
                            case ViewMode::Metallic:
                                r = g = bl = dm ? dm->metallic : 0.0f; break;
                            case ViewMode::Opacity: {
                                float aa = mat.diffuse.w;
                                if (mp) {   // the sampled alpha, shown as gray
                                    const auto& u0 = mesh.vertices[i0].uv; const auto& u1 = mesh.vertices[i1].uv; const auto& u2 = mesh.vertices[i2].uv;
                                    float u = l0 * u0.x + l1 * u1.x + l2 * u2.x, v = l0 * u0.y + l1 * u1.y + l2 * u2.y;
                                    u -= std::floor(u); v -= std::floor(v);
                                    float tc[4];
                                    SampleBilinear(*mp, lod, u, v, tc);
                                    aa = tc[3];
                                }
                                r = g = bl = std::clamp(aa, 0.0f, 1.0f); break;
                            }
                            case ViewMode::UVChecker: {
                                const auto& u0 = mesh.vertices[i0].uv; const auto& u1 = mesh.vertices[i1].uv; const auto& u2 = mesh.vertices[i2].uv;
                                float u = l0 * u0.x + l1 * u1.x + l2 * u2.x, v = l0 * u0.y + l1 * u1.y + l2 * u2.y;
                                const bool dark = (static_cast<int>(std::floor(u * 8.0f)) + static_cast<int>(std::floor(v * 8.0f))) & 1;
                                r = g = bl = dark ? 0.38f : 0.82f; break;
                            }
                            case ViewMode::Transmission: {
                                const float strength = dm ? dm->transmissionStrength : 0.0f;
                                const float t = 0.5f * (1.0f - strength);
                                const float lb3[3] = {sn * cp, -sp, -cs * cp};   // light from behind the model
                                float d = n.x * lb3[0] + n.y * lb3[1] + n.z * lb3[2];
                                if (dm && dm->doubleSided && (l0 * NZ[i0] + l1 * NZ[i1] + l2 * NZ[i2]) < 0.0f) d = -d;   // flip the wrap for back faces
                                const float wrap = std::clamp((d + t) / (1.0f + t), 0.0f, 1.0f);
                                const float att = std::exp(-(dm ? dm->transmissionThickness : 1.0f));
                                const float cr = dm ? dm->transmissionColor[0] : 1.0f;
                                const float cg = dm ? dm->transmissionColor[1] : 1.0f;
                                const float cb = dm ? dm->transmissionColor[2] : 1.0f;
                                r = cr * strength * wrap * att; g = cg * strength * wrap * att; bl = cb * strength * wrap * att; break;
                            }
                            case ViewMode::MaterialID: {
                                const Vec3 c = material::MaterialIdColor(matIdx);
                                r = c.x; g = c.y; bl = c.z; break;
                            }
                            default: break;
                            }
                        }
                        if (sr && opt.mode == ViewMode::Lit && !mat.bakedLit && !alreadyBakedTex && !mat.shaderClipsAlpha && !constantColour) {
                            io.discarded = false; io.trace = false; io.frontFace = true;
                            std::memset(io.input, 0, sizeof(io.input));
                            std::memset(io.output, 0, sizeof(io.output));
                            io.constantBuffers = psCb.ptr;
                            io.textures = &mt;
                            mt.lod = static_cast<float>(lod);
                            for (const auto& l : sr->links)
                                for (int ch = 0; ch < 4; ++ch)
                                    io.input[l.psReg][ch] = l0 * vsOut[i0].r[l.psReg][ch] + l1 * vsOut[i1].r[l.psReg][ch] + l2 * vsOut[i2].r[l.psReg][ch];
                            for (const auto& in : sr->programs[sr->pi].code.inputs) {
                                if (in.reg >= 32) continue;
                                if (in.semantic == "SV_POSITION") { io.input[in.reg][0] = px; io.input[in.reg][1] = py; io.input[in.reg][2] = z; io.input[in.reg][3] = 1; }
                                else if (in.semantic == "SV_IsFrontFace") {
                                    float nzf = l0 * NZ[i0] + l1 * NZ[i1] + l2 * NZ[i2];
                                    uint32_t bits = nzf >= 0 ? 0xFFFFFFFFu : 0u;
                                    std::memcpy(&io.input[in.reg][0], &bits, 4);
                                }
                            }
                            std::string why;
                            static const char* traceMat = std::getenv("CARDBRIDGE_TRACE_MAT");
                            static bool traced = false;
                            {
                                static const char* tpx = std::getenv("CARDBRIDGE_TRACE_PX");
                                int wx = -1, wy = -1;
                                if (tpx) std::sscanf(tpx, "%d,%d", &wx, &wy);
                                mt.trace = traceMat && !traced && mat.name == traceMat && (!tpx || (x == wx && y == wy));
                            }
                            if (mt.trace) std::fprintf(stderr, "trace %s (shader %s) at %d,%d\n", mat.name.c_str(), mat.shader.c_str(), x, y);
                            if (mt.trace) for (uint32_t vi2 : {i0, i1, i2}) std::fprintf(stderr, "  vertex pos %.3f %.3f %.3f normal %.3f %.3f %.3f uv %.3f %.3f uv1 %.3f %.3f uv2 %.3f %.3f uv3 %.3f %.3f\n", mesh.vertices[vi2].pos.x, mesh.vertices[vi2].pos.y, mesh.vertices[vi2].pos.z, mesh.vertices[vi2].normal.x, mesh.vertices[vi2].normal.y, mesh.vertices[vi2].normal.z, mesh.vertices[vi2].uv.x, mesh.vertices[vi2].uv.y, mesh.vertices[vi2].uv1.x, mesh.vertices[vi2].uv1.y, mesh.vertices[vi2].uv2.x, mesh.vertices[vi2].uv2.y, mesh.vertices[vi2].uv3.x, mesh.vertices[vi2].uv3.y);
                            if (mt.trace) for (const auto& in : sr->programs[sr->pi].code.inputs) if (in.reg < 32) std::fprintf(stderr, "  in %s%u r%u = %.3f %.3f %.3f %.3f\n", in.semantic.c_str(), in.index, in.reg, io.input[in.reg][0], io.input[in.reg][1], io.input[in.reg][2], io.input[in.reg][3]);
                            if (mt.trace) {
                                for (const auto& cb : sr->programs[sr->pi].cbuffers)
                                    if (cb.slot < static_cast<int>(psCb.data.size()))
                                        for (const auto& pm : cb.params)
                                            std::fprintf(stderr, "  cb slot %d off %u %-22s x %.4f w %.4f\n", cb.slot, pm.offset, pm.name.c_str(), psCb.data[static_cast<size_t>(cb.slot)][pm.offset / 4], psCb.data[static_cast<size_t>(cb.slot)][pm.offset / 4 + 3]);
                                for (const auto& tb : mat.texProps) std::fprintf(stderr, "  texprop %s = %d\n", tb.name.c_str(), tb.texture);
                            }
                            io.trace = mt.trace && [] { static const bool t = std::getenv("CARDBRIDGE_TRACE_INSTR") != nullptr; return t; }();
                            bool okRun = shader::RunSm4(sr->ps, io, &why);
                            if (mt.trace) { std::fprintf(stderr, "  result %s %.3f %.3f %.3f %.3f %s\n", okRun ? "ok" : why.c_str(), io.output[0][0], io.output[0][1], io.output[0][2], io.output[0][3], io.discarded ? "DISCARDED" : ""); traced = true; mt.trace = false; }
                            if (!okRun || io.discarded) continue;
                            r = io.output[0][0]; g = io.output[0][1]; bl = io.output[0][2]; al = io.output[0][3];
                            if (al < detail::DiscardBelow(scene, mat, blend)) continue;
                            if (highlight) highlightTint(r, g, bl);
                            if (writeZ) zbuf[zi] = z;
                            auto q2f = [linear](float f) { f = std::min(1.0f, std::max(0.0f, f)); if (linear) f = detail::ToSrgb(f); return f; };
                            const float a = std::min(1.0f, std::max(0.0f, al));
                            const float sr2 = q2f(r), sg2 = q2f(g), sb2 = q2f(bl);
                            auto q2 = [q2f](float f) { return static_cast<uint32_t>(q2f(f) * 255.0f + 0.5f); };
                            uint32_t shadedPx = 0xFF000000u | (q2(r) << 16) | (q2(g) << 8) | q2(bl);
                            for (int dy = 0; dy < step && y + dy < H; ++dy)
                                for (int dx = 0; dx < step && x + dx < W; ++dx) {
                                    size_t zj = static_cast<size_t>(y + dy) * W + (x + dx);
                                    if (blend) {
                                        uint32_t d = bgra[zj];
                                        float cr = sr2 * a + (((d >> 16) & 255u) / 255.0f) * (1.0f - a);
                                        float cg = sg2 * a + (((d >> 8) & 255u) / 255.0f) * (1.0f - a);
                                        float cb = sb2 * a + ((d & 255u) / 255.0f) * (1.0f - a);
                                        bgra[zj] = 0xFF000000u | (static_cast<uint32_t>(cr * 255.0f + 0.5f) << 16) | (static_cast<uint32_t>(cg * 255.0f + 0.5f) << 8) | static_cast<uint32_t>(cb * 255.0f + 0.5f);
                                    } else {
                                        bgra[zj] = shadedPx;
                                        if (writeZ) zbuf[zj] = z;
                                    }
                                }
                            continue;
                        }
                        if (mp && !diag && !wire) {
                            const auto& u0 = mesh.vertices[i0].uv; const auto& u1 = mesh.vertices[i1].uv; const auto& u2 = mesh.vertices[i2].uv;
                            float u = l0 * u0.x + l1 * u1.x + l2 * u2.x, v = l0 * u0.y + l1 * u1.y + l2 * u2.y;
                            // Unity's _MainTex_ST (the eye-look controller's iris placement, MaterialEditor tiling), the same
                            // transform the GPU fallback shader applies: without it the eye quad samples the whole iris atlas.
                            const Vec4 st = assemble::MainTextureSt(mat);
                            u = u * st.x + st.z; v = v * st.y + st.w;
                            u -= std::floor(u); v -= std::floor(v);
                            float tc[4];
                            SampleBilinear(*mp, lod, u, v, tc);
                            r *= tc[0]; g *= tc[1]; bl *= tc[2]; al = tc[3];
                        }
                        if (al < detail::DiscardBelow(scene, mat, blend)) continue;
                        // The lighting normal: the vertex one, perturbed by the material's tangent-space normal map when the
                        // game's shader did not run (the simple path) - the same DXT5nm decode the game shaders and the bake read.
                        float nlm = std::fabs(l0 * NZ[i0] + l1 * NZ[i1] + l2 * NZ[i2]);
                        if (opt.mode == ViewMode::Lit && nmp) {
                            const Vec3 na = mesh.vertices[i0].normal, nb = mesh.vertices[i1].normal, nc = mesh.vertices[i2].normal;
                            const Vec3 N = normalize(Vec3{l0 * na.x + l1 * nb.x + l2 * nc.x, l0 * na.y + l1 * nb.y + l2 * nc.y, l0 * na.z + l1 * nb.z + l2 * nc.z});
                            const Vec3 ta = vm.tangents[i0], tb = vm.tangents[i1], tc3 = vm.tangents[i2];
                            Vec3 T = normalize(Vec3{l0 * ta.x + l1 * tb.x + l2 * tc3.x, l0 * ta.y + l1 * tb.y + l2 * tc3.y, l0 * ta.z + l1 * tb.z + l2 * tc3.z});
                            const Vec3 B = {N.y * T.z - N.z * T.y, N.z * T.x - N.x * T.z, N.x * T.y - N.y * T.x};
                            const auto& u0 = mesh.vertices[i0].uv; const auto& u1 = mesh.vertices[i1].uv; const auto& u2 = mesh.vertices[i2].uv;
                            float un = l0 * u0.x + l1 * u1.x + l2 * u2.x, vn = l0 * u0.y + l1 * u1.y + l2 * u2.y;
                            const bool nClamp = nIdx >= 0 && static_cast<size_t>(nIdx) < scene.textures.size() && scene.textures[static_cast<size_t>(nIdx)].clamp;
                            if (!nClamp) { un -= std::floor(un); vn -= std::floor(vn); }
                            float tc[4];
                            SampleBilinear(*nmp, lod, un, vn, tc, nClamp);
                            const float nx = tc[3] * 2.0f - 1.0f, ny = tc[1] * 2.0f - 1.0f;
                            const float nz2 = std::sqrt(std::max(0.0f, 1.0f - nx * nx - ny * ny));
                            const Vec3 wn = normalize(Vec3{T.x * nx + B.x * ny + N.x * nz2, T.y * nx + B.y * ny + N.y * nz2, T.z * nx + B.z * ny + N.z * nz2});
                            nlm = std::max(0.0f, wn.x * L[0] + wn.y * L[1] + wn.z * L[2]);
                        }
                        // Toon / shadow shading happens only in Lit; diagnostic modes pass their own colour through.
                        if (opt.mode == ViewMode::Lit) {
                            if (mat.toon.size() == static_cast<size_t>(assemble::kToonRows) && !mat.bakedLit) {   // N.L taken as the facing of the surface
                                const Vec3& rr = mat.toon[static_cast<size_t>(std::clamp(static_cast<int>((1.0f - nlm) * 0.5f * assemble::kToonRows), 0, assemble::kToonRows - 1))];   // nlm can exceed 1: clamp the row, or this reads out of bounds
                                r *= rr.x; g *= rr.y; bl *= rr.z;
                            } else {
                                float lit = mat.bakedLit ? 1.0f : std::min(1.0f, std::max(0.0f, (nlm - 0.35f) / 0.2f));
                                r *= mat.shadow.x + (1.0f - mat.shadow.x) * lit;
                                g *= mat.shadow.y + (1.0f - mat.shadow.y) * lit;
                                bl *= mat.shadow.z + (1.0f - mat.shadow.z) * lit;
                            }
                        }
                        if (highlight) highlightTint(r, g, bl);
                        if (writeZ) zbuf[zi] = z;
                        auto q = [](float f) { return static_cast<uint32_t>(std::min(255.0f, std::max(0.0f, f * 255.0f))); };
                        uint32_t px32 = 0xFF000000u | (q(r) << 16) | (q(g) << 8) | q(bl);
                        const float a2 = std::min(1.0f, std::max(0.0f, al));
                        for (int dy = 0; dy < step && y + dy < H; ++dy)
                            for (int dx = 0; dx < step && x + dx < W; ++dx) {
                                size_t zj = static_cast<size_t>(y + dy) * W + (x + dx);
                                if (blend) {
                                    uint32_t d = bgra[zj];
                                    float cr = std::min(1.0f, std::max(0.0f, r)) * a2 + (((d >> 16) & 255u) / 255.0f) * (1.0f - a2);
                                    float cg = std::min(1.0f, std::max(0.0f, g)) * a2 + (((d >> 8) & 255u) / 255.0f) * (1.0f - a2);
                                    float cb = std::min(1.0f, std::max(0.0f, bl)) * a2 + ((d & 255u) / 255.0f) * (1.0f - a2);
                                    bgra[zj] = 0xFF000000u | (static_cast<uint32_t>(cr * 255.0f) << 16) | (static_cast<uint32_t>(cg * 255.0f) << 8) | static_cast<uint32_t>(cb * 255.0f);
                                } else {
                                    bgra[zj] = px32;
                                    if (writeZ) zbuf[zj] = z;
                                }
                            }
                    }
            }
    };
    for (const auto& job : jobs) if (!job.overlay) drawSub(job.mi, job.sub, false, job.highlight);
    std::stable_sort(jobs.begin(), jobs.end(), [](const Job& a, const Job& b) { return a.queue < b.queue; });
    for (const auto& job : jobs) if (job.overlay) drawSub(job.mi, job.sub, true, job.highlight);
    if (opt.shaded) ApplyColourGrade(bgra, 0xFFE2E4E8u);   // the game's own colour grading, like the Direct3D view
}

namespace {

// A mesh laid flat: every vertex goes to its own UV position on a 1 m plane facing +Z, so the shader sees the material as a flat
// sheet in front of the light and the camera, with the tangent frame of the texture itself.
assemble::SceneMesh FlattenToUv(const assemble::SceneMesh& m) {
    assemble::SceneMesh f = m;
    for (auto& v : f.vertices) { v.pos = {v.uv.x - 0.5f, v.uv.y - 0.5f, 0.0f}; v.normal = {0, 0, 1}; }
    return f;
}

void BuildTexMips(const assemble::Scene& scene, ViewState& st, int ti) {
    if (ti < 0 || static_cast<size_t>(ti) >= scene.textures.size() || static_cast<size_t>(ti) >= st.built.size() || st.built[static_cast<size_t>(ti)]) return;
    st.mips[static_cast<size_t>(ti)] = BuildMips(scene.textures[static_cast<size_t>(ti)]);
    st.built[static_cast<size_t>(ti)] = true;
}

} // namespace

std::vector<char> EffectiveHiddenParts(const assemble::Scene& scene, const std::vector<char>& hiddenIn) {
    std::vector<char> hidden = hiddenIn;
    hidden.resize(scene.parts.size(), 0);
    std::vector<char> eff = hidden;
    auto shown = [&](size_t i) { return scene.parts[i].visibleInPreview && !hidden[i]; };
    std::map<std::string, size_t> byId;
    bool nude = false;
    for (size_t i = 0; i < scene.parts.size(); ++i) {
        byId[scene.parts[i].id] = i;
        if (scene.parts[i].nudeSwitch && !hidden[i]) nude = true;
    }
    for (size_t i = 0; i < scene.parts.size(); ++i) {
        const auto& p = scene.parts[i];
        if (!p.underPiece) continue;
        auto parent = byId.find(p.underOf);
        bool show = parent != byId.end() && shown(parent->second);
        // The Nude body box switches every under piece on, except the bust/torso region (breast/nipple and
        // under-bust body skin, bra/inner garments at the bust): that stays behind a still-visible garment so it
        // cannot poke through the top. All other under pieces (arms, shoulders, inner sleeves...) show as before.
        const bool nudeShows = nude && !p.underPieceBust;
        if (show && !nudeShows)
            for (const auto& id : p.coveredBy) {
                // The assembly's own body pieces use the sentinels "always" / "kokan" (and "" in tests) instead of a part id.
                // They hold the body triangles removed from the body mesh at assembly time, so they stay drawn while covered:
                // hiding them opens holes wherever the covering garment clips alpha (the body mesh no longer has those
                // triangles). Only a piece covered by a named part (the bra under a shirt) is safe to hide.
                auto g = byId.find(id);
                if (id.empty() || (g != byId.end() && shown(g->second))) {
                    // A garment whose translucency is brushed in shows what is under it: the piece must be drawn,
                    // or the see-through area would cut a hole to the background (and in the export, to nothing).
                    if (g != byId.end() && TranslucencyActive(scene, static_cast<int>(g->second))) continue;
                    show = false;
                    break;
                }
            }
        eff[i] = show ? 2 : 1;
    }
    return eff;
}

std::vector<char> ExportHiddenParts(const assemble::Scene& scene) {
    std::vector<char> eff(scene.parts.size(), 0);
    for (size_t i = 0; i < scene.parts.size(); ++i) {
        const auto& p = scene.parts[i];
        if (!p.includeInExport) { eff[i] = 1; continue; }
        if (p.underPiece) eff[i] = p.startHidden ? 1 : 2;
        else if (p.startHidden || !p.visibleInPreview) eff[i] = 1;
    }
    return eff;
}

// Which chains / colliders a chain's owner keeps alive for the export.
static bool ChainIsExported(const assemble::Scene& scene, const assemble::SceneChain& ch) {
    if (ch.part == "rig") {   // the body's own jiggle: exported when the body is
        for (const auto& p : scene.parts)
            if (p.includeInExport && p.id == "body") return true;
        return false;
    }
    for (const auto& p : scene.parts)
        if (p.includeInExport && p.id == ch.part) return true;
    // A chain whose owner id has no part row (e.g. a test scene) is kept only
    // when nothing marks its part as excluded.
    for (const auto& p : scene.parts)
        if (!p.includeInExport && p.id == ch.part) return false;
    return true;
}

size_t PruneExportBones(assemble::Scene& scene) {
    if (scene.bones.empty()) return 0;
    // Parts that will not be in the PMX (hidden after Apply, or never included).
    std::set<std::string> excluded;
    for (const auto& p : scene.parts)
        if (!p.includeInExport) excluded.insert(p.id);
    if (excluded.empty()) {
        // Still drop chains / colliders of parts that never made it in (their
        // owners are the only excluded ids) - nothing to do when there are none.
        return 0;
    }
    const size_t n = scene.bones.size();
    // Owner of each bone: the part that added it ("rig" for the shared skeleton).
    auto isCandidate = [&](size_t i) {
        return excluded.count(scene.bones[i].source) != 0;
    };
    std::vector<char> used(n, 0);
    // Bones the exported meshes are skinned to.
    for (const auto& p : scene.parts) {
        if (!p.includeInExport) continue;
        for (int mi : p.meshes) {
            if (mi < 0 || static_cast<size_t>(mi) >= scene.meshes.size()) continue;
            for (const auto& v : scene.meshes[static_cast<size_t>(mi)].vertices)
                for (int k = 0; k < 4; ++k)
                    if (v.weight[k] > 0 && v.bone[k] >= 0 && static_cast<size_t>(v.bone[k]) < n) used[static_cast<size_t>(v.bone[k])] = 1;
        }
    }
    // Bones the exported physics chains hang from.
    std::vector<char> chainKept(scene.chains.size(), 0);
    bool anyChain = false;
    for (size_t i = 0; i < scene.chains.size(); ++i)
        if (ChainIsExported(scene, scene.chains[i])) {
            chainKept[i] = 1;
            anyChain = true;
            for (int b : scene.chains[i].bones)
                if (b >= 0 && static_cast<size_t>(b) < n) used[static_cast<size_t>(b)] = 1;
        }
    // Body colliders only matter when a chain will collide with them; their
    // bones are rig bones and stay anyway, but mark them so a hidden item's
    // collider bone is not pruned from under an exported chain's collider.
    if (anyChain)
        for (const auto& c : scene.colliders)
            if (!c.inside && c.bone >= 0 && static_cast<size_t>(c.bone) < n) used[static_cast<size_t>(c.bone)] = 1;

    // Tentatively drop only hidden-owned bones that nothing exported uses.
    std::vector<char> keep(n, 1);
    for (size_t i = 0; i < n; ++i)
        if (isCandidate(i) && !used[i]) keep[i] = 0;
    // ... but a used bone keeps its whole ancestor chain, even if an ancestor
    // is itself a hidden-owned joint with no weight of its own.
    for (size_t i = 0; i < n; ++i) {
        if (!used[i]) continue;
        for (int p = scene.bones[i].parent; p >= 0 && static_cast<size_t>(p) < n && p != static_cast<int>(i); p = scene.bones[static_cast<size_t>(p)].parent) {
            keep[static_cast<size_t>(p)] = 1;
            if (scene.bones[static_cast<size_t>(p)].parent == p) break;
        }
    }
    // Map old -> new; -1 for pruned.
    std::vector<int> remap(n, -1);
    std::vector<assemble::SceneBone> bones;
    for (size_t i = 0; i < n; ++i)
        if (keep[i]) {
            remap[i] = static_cast<int>(bones.size());
            bones.push_back(scene.bones[i]);
        }
    const size_t pruned = n - bones.size();
    if (!pruned) {
        // Still drop the hidden items' physics so nothing of them is exported.
        std::vector<assemble::SceneChain> chains;
        for (size_t i = 0; i < scene.chains.size(); ++i) if (chainKept[i]) chains.push_back(scene.chains[i]);
        scene.chains = std::move(chains);
        return 0;
    }
    // Parent indices into the compact table.
    for (size_t i = 0; i < bones.size(); ++i) {
        const int p = bones[i].parent;
        bones[i].parent = (p >= 0 && static_cast<size_t>(p) < n) ? remap[static_cast<size_t>(p)] : -1;
    }
    auto remapBone = [&](int b) {
        return (b >= 0 && static_cast<size_t>(b) < n) ? remap[static_cast<size_t>(b)] : -1;
    };
    // Vertices: a pruned bone can only carry zero weight (weighted use keeps
    // it), so park it on the root; a zero-weight slot must still name a real
    // bone for the PMX writer.
    const int root = bones.empty() ? -1 : 0;
    for (auto& mesh : scene.meshes)
        for (auto& v : mesh.vertices)
            for (int k = 0; k < 4; ++k) {
                const int nb = remapBone(v.bone[k]);
                v.bone[k] = nb >= 0 ? nb : root;
            }
    // Chains of hidden items are gone; exported chains keep (remapped) bones.
    std::vector<assemble::SceneChain> chains;
    for (size_t i = 0; i < scene.chains.size(); ++i) {
        if (!chainKept[i]) continue;
        auto ch = scene.chains[i];
        std::vector<size_t> idx;
        std::vector<int> nb;
        for (size_t k = 0; k < ch.bones.size(); ++k) {
            const int r = remapBone(ch.bones[k]);
            if (r < 0) continue;
            idx.push_back(k);
            nb.push_back(r);
        }
        if (nb.size() < 2) continue;
        auto trim = [&](std::vector<float>& per) {
            if (per.empty()) return;
            std::vector<float> t;
            for (size_t k : idx) if (k < per.size()) t.push_back(per[k]);
            per = std::move(t);
        };
        trim(ch.boneDamping);
        trim(ch.boneElasticity);
        trim(ch.boneStiffness);
        ch.bones = std::move(nb);
        chains.push_back(std::move(ch));
    }
    scene.chains = std::move(chains);
    // Colliders whose bone was pruned leave with their hidden item.
    std::vector<assemble::SceneCollider> colliders;
    for (const auto& c : scene.colliders) {
        const int r = remapBone(c.bone);
        if (r < 0) continue;
        auto cc = c;
        cc.bone = r;
        colliders.push_back(std::move(cc));
    }
    scene.colliders = std::move(colliders);
    // Pose entries for bones that no longer exist would name nothing.
    if (!scene.pose.empty()) {
        std::set<std::string> names;
        for (const auto& b : bones) names.insert(b.name);
        std::vector<assemble::ScenePoseEntry> pose;
        for (const auto& e : scene.pose) if (names.count(e.bone)) pose.push_back(e);
        scene.pose = std::move(pose);
    }
    scene.bones = std::move(bones);
    scene.warn("", "export: " + std::to_string(pruned) + " bone(s) of hidden items not exported");
    return pruned;
}

void ApplyPartStateForExport(assemble::Scene& scene, const std::vector<char>& hiddenIn) {
    std::vector<char> hidden = hiddenIn;
    hidden.resize(scene.parts.size(), 0);
    const std::vector<char> eff = EffectiveHiddenParts(scene, hidden);
    for (size_t i = 0; i < scene.parts.size(); ++i) {
        auto& p = scene.parts[i];
        if (p.underPiece) {
            // Kept in the PMX for the Nude morph, transparent while covered.
            p.startHidden = eff[i] == 1;
        } else if (p.nudeSwitch) {
            p.includeInExport = false;
        } else if (hidden[i]) {
            // An unticked list item is gone from the final PMX, exactly as it
            // is gone from the viewer (1:1): no materials to toggle, and its
            // bones are pruned below.
            p.includeInExport = false;
            p.startHidden = false;
        } else {
            // Visible: stays, and gets a "Hide <part>" morph below.
            p.startHidden = false;
        }
    }
    PruneExportBones(scene);
}

namespace {
void PadIslandsByOwner(std::vector<float>& img, std::vector<uint8_t>& cov,
                       std::vector<int>& islands, int W, int H, int passes);

// Dilation after the bake: the historical 6-pass nearest-neighbour copy unless island
// ownership is supplied, in which case only same-island neighbours may contribute.
void PadCoverage(std::vector<float>& img, std::vector<uint8_t>& cov, std::vector<int>* islands,
                 int W, int H, int passes) {
    if (islands && islands->size() == cov.size()) { PadIslandsByOwner(img, cov, *islands, W, H, passes); return; }
    // Historical dilation, kept byte-for-byte for the standard path.
    for (int pass = 0; pass < passes; ++pass) {
        std::vector<uint8_t> cov2 = cov;
        for (int y = 0; y < H; ++y)
            for (int x = 0; x < W; ++x) {
                const size_t ti = static_cast<size_t>(y) * W + x;
                if (cov[ti]) continue;
                for (int d = 0; d < 4; ++d) {
                    const int nx = x + (d == 0) - (d == 1), ny = y + (d == 2) - (d == 3);
                    if (nx < 0 || ny < 0 || nx >= W || ny >= H) continue;
                    const size_t ni = static_cast<size_t>(ny) * W + nx;
                    if (!cov[ni]) continue;
                    for (int c = 0; c < 4; ++c) img[ti * 4 + static_cast<size_t>(c)] = img[ni * 4 + static_cast<size_t>(c)];
                    cov2[ti] = 1;
                    break;
                }
            }
        cov.swap(cov2);
    }
}

// `islands` holds a connected-component id per texel (-1 outside coverage); a texel only
// inherits from a neighbour in its own island, so touching islands cannot bleed. Deterministic:
// ties are broken by lowest island id, then by neighbour order.
void PadIslandsByOwner(std::vector<float>& img, std::vector<uint8_t>& cov,
                       std::vector<int>& islands, int W, int H, int passes) {
    if (islands.size() != cov.size()) return;
    for (int pass = 0; pass < passes; ++pass) {
        std::vector<uint8_t> cov2 = cov;
        std::vector<int> isl2 = islands;
        for (int y = 0; y < H; ++y)
            for (int x = 0; x < W; ++x) {
                const size_t ti = static_cast<size_t>(y) * W + x;
                if (cov[ti]) continue;
                int owner = -1;
                size_t from = static_cast<size_t>(-1);
                for (int d = 0; d < 4; ++d) {
                    const int nx = x + (d == 0) - (d == 1), ny = y + (d == 2) - (d == 3);
                    if (nx < 0 || ny < 0 || nx >= W || ny >= H) continue;
                    const size_t ni = static_cast<size_t>(ny) * W + nx;
                    if (!cov[ni]) continue;
                    const int isl = islands[ni];
                    if (isl < 0) continue;
                    if (owner < 0 || isl < owner) { owner = isl; from = ni; }
                }
                if (from == static_cast<size_t>(-1)) continue;
                for (int c = 0; c < 4; ++c) img[ti * 4 + static_cast<size_t>(c)] = img[from * 4 + static_cast<size_t>(c)];
                cov2[ti] = 1;
                isl2[ti] = owner;
            }
        cov.swap(cov2);
        islands.swap(isl2);
    }
}
} // namespace

bool EmptyBakeKeepsAuthoredTexture(const assemble::Scene& scene, const assemble::SceneMaterial& mat) {
    // Keeping "the authored texture" only makes sense when the material has one: the plain path samples
    // SceneMaterial::texture. Hair materials usually carry no MainTex (their strand colour lives in the
    // shader's _ColorMask/_DetailMask), so an empty bake on an untextured hair material must not funnel
    // it into the plain path: that draws a flat diffuse-coloured plate over the head (the grey fringe).
    if (mat.texture < 0 || static_cast<size_t>(mat.texture) >= scene.textures.size()) return false;
    const assemble::SceneTexture& tex = scene.textures[static_cast<size_t>(mat.texture)];
    if (tex.width <= 0 || tex.height <= 0 || tex.rgba.empty()) return false;
    auto lower = [](std::string s) {
        for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        return s;
    };
    return lower(mat.name).find("hair") != std::string::npos ||
           lower(mat.shader).find("hair") != std::string::npos ||
           lower(tex.name).find("hair") != std::string::npos;
}

void BakeShaderTextures(assemble::Scene& scene, int maxSize, bool lit, std::string* report,
                        const std::function<void(const std::string&)>& progress, bool grade, bool toon,
                        const std::function<bool()>& cancelled, int supersample, bool islandPadding) {
    grade = grade && ColourGradeEnabled();
    toon = toon && !lit;
    const bool dbg = std::getenv("CARDBRIDGE_BAKE_TIME") != nullptr;
    ViewState st;
    st.mips.assign(scene.textures.size(), Mips{});
    st.built.assign(scene.textures.size(), false);
    {
        const auto t0 = std::chrono::steady_clock::now();
        // Build every mip chain before any worker runs: a texture a shader samples that was not in its material's
        // texProps would otherwise be built lazily inside workers, where two workers can build/read the same chain
        // at once and a texel can sample white/partial mips instead of the real texture.
        for (size_t ti = 0; ti < scene.textures.size(); ++ti) BuildTexMips(scene, st, static_cast<int>(ti));
        for (const auto& tb : scene.globalTextures) BuildTexMips(scene, st, tb.texture);
        if (dbg) std::fprintf(stderr, "bake: mips built for %zu textures in %.3fs\n", scene.textures.size(), std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count());
    }
    float flatL[3] = {0.0f, 0.4f, 0.9165f}, flatCamPos[3] = {0.0f, 0.0f, 5.0f};
    float litL[3] = {0.0f, 0.4f, 0.9165f}, litCamPos[3] = {0.0f, 0.0f, 5.0f};
    {
        Pt mn{1e30f, 1e30f, 1e30f}, mx{-1e30f, -1e30f, -1e30f};
        bool any = false;
        for (const auto& part : scene.parts) {
            if (!part.includeInExport || part.startHidden) continue;
            if (!part.underPiece && !part.visibleInPreview) continue;
            for (int me : part.meshes)
                for (const auto& v : scene.meshes[static_cast<size_t>(me)].vertices) {
                    mn = {std::min(mn.x, v.pos.x), std::min(mn.y, v.pos.y), std::min(mn.z, v.pos.z)};
                    mx = {std::max(mx.x, v.pos.x), std::max(mx.y, v.pos.y), std::max(mx.z, v.pos.z)};
                    any = true;
                }
        }
        if (any) {
            const float pit = 4.0f * 3.14159265f / 180.0f, toCam[3] = {0.0f, std::sin(pit), std::cos(pit)};
            float n = 0;
            for (int c = 0; c < 3; ++c) litL[c] = toCam[c] + (c == 1 ? 0.45f : 0.0f);
            for (float c : litL) n += c * c;
            for (float& c : litL) c /= std::sqrt(n);
            const float ctr[3] = {(mn.x + mx.x) * 0.5f, (mn.y + mx.y) * 0.5f, (mn.z + mx.z) * 0.5f};
            for (int c = 0; c < 3; ++c) litCamPos[c] = ctr[c] + toCam[c] * 5.0f;
        }
    }
    float L[3] = {flatL[0], flatL[1], flatL[2]}, camPos[3] = {flatCamPos[0], flatCamPos[1], flatCamPos[2]};
    const unsigned hw = std::getenv("CARDBRIDGE_BAKE_THREADS") ? static_cast<unsigned>(std::atoi(std::getenv("CARDBRIDGE_BAKE_THREADS"))) : std::max(1u, std::thread::hardware_concurrency());
    int baked = 0, skipTranslucent = 0, skipEmptyBake = 0, skipNoShader = 0, skipKksShader = 0, skipBlackBake = 0, skipFaceInk = 0;
    const size_t originalTextures = scene.textures.size();
    for (size_t mi = 0; mi < scene.materials.size(); ++mi) {
        if (cancelled && cancelled()) throw Cancelled{};
        auto& mat = scene.materials[mi];
        if (mat.fullyCutByAlpha) continue;   // the game draws nothing for this surface; leave its authored texture alone
        // Face paint (toon_eye*: iris, eye white, lashes, brows) is already the final ink. The eye-look
        // controller samples its atlas with _MainTex_ST, which the UV-flat bake cannot reproduce: it
        // painted the iris quad with the atlas's lid/shadow area, a black band across the eye. Keep the
        // authored / composed texture, so the viewer and the PMX sample it the way the game does.
        if (mat.shader.find("toon_eye") != std::string::npos) {
            ++skipFaceInk;
            continue;
        }
        // KKS character shaders (Koikano/*) parse and run for CREATE jobs, but
        // this UV-flattened material bake cannot reproduce their screen-space
        // lighting: it produces transparent sheets that would hide the parts.
        // Keep the verified baked create-job textures and record the skip.
        // KK (Shader Forge) shaders still go through the original bake.
        // Hair is the exception: the plain (as-exported) renderer has no game shader and
        // samples only SceneMaterial::texture. KK/KKS hair draws its strand pattern from
        // _ColorMask (its _MainTex is unset), so a skipped KKS hair material reaches the
        // plain view with no texture at all and comes out as a flat white cap over the
        // head — an extra, differently-shaded bang that is not in the card. Baking the
        // hair shader is safe (no see-through sheets) and gives both the view and the
        // PMX the authored strand colour and detail.
        if (mat.shader.rfind("Koikano/", 0) == 0 && !assemble::IsHairShaderFamily(mat.shader)) {
            ++skipKksShader;
            continue;
        }
        // An alpha shader over a fully opaque source texture is an alpha CUTOUT, not a blend: the
        // game discards fragments below _Cutoff and draws the rest with depth writes, so the garment
        // is solid. The UV-flat bake cannot reproduce that screen-space alpha and writes holes where
        // it discards; MMD then blends those over the interior lining — see-through outfits. Keep the
        // authored opaque texture (the exporter still grades it) — the pre-bake behaviour that looked
        // right, and the exact case a mod like 时崎狂三 (Shader Forge/main_alpha, opaque atlases) hits.
        if (mat.alpha && mat.texture >= 0 && static_cast<size_t>(mat.texture) < originalTextures &&
            assemble::TextureIsFullyOpaque(scene.textures[static_cast<size_t>(mat.texture)])) {
            ++skipTranslucent;
            continue;
        }
        const bool thisLit = lit || assemble::IsHairShaderFamily(mat.shader);
        const bool thisToon = toon && !thisLit;
        for (int _c = 0; _c < 3; ++_c) { L[_c] = thisLit ? litL[_c] : flatL[_c]; camPos[_c] = thisLit ? litCamPos[_c] : flatCamPos[_c]; }
        const auto tMat0 = std::chrono::steady_clock::now();
        // Translucent materials are baked like any other: the bake preserves the shader's alpha (the game's authored opacity is its
        // output alpha), so the PMX shows what the game shows for them â€” shaded, colour-graded, with the material's own toon ramp.
        // Keeping the raw texture here instead dropped the shader's whole look (the card's studio-alpha shell drew a flat charcoal
        // sheet over the graded bake beneath it, and the main_alpha stockings/gloves showed without the game's shading or grading).
        const ShaderRuntime* sr = GetShader(scene, st, mat.shaderIndex);
        if (!sr) { ++skipNoShader; continue; }
        // A clamped main texture is edge-clamped in the game, not repeated: its triangles must stay at their UVs (the
        // shader's sampler clamps the border) instead of being shifted into their integer UV tile.
        const bool clampMain = mat.texture >= 0 && static_cast<size_t>(mat.texture) < originalTextures &&
                               scene.textures[static_cast<size_t>(mat.texture)].clamp;
        // The submeshes of exported parts that use this material, each on a flattened copy of its mesh.
        struct Use { size_t flat; const std::vector<uint32_t>* indices; };
        std::vector<Use> uses;
        std::vector<assemble::SceneMesh> flats;
        for (const auto& part : scene.parts) {
            if (!part.includeInExport) continue;
            for (int me : part.meshes) {
                const auto& mesh = scene.meshes[static_cast<size_t>(me)];
                size_t flatIdx = static_cast<size_t>(-1);
                for (const auto& sub : mesh.submeshes) {
                    if (sub.material != static_cast<int>(mi)) continue;
                    if (flatIdx == static_cast<size_t>(-1)) { flats.push_back(lit ? mesh : FlattenToUv(mesh)); flatIdx = flats.size() - 1; }
                    uses.push_back({flatIdx, &sub.indices});
                }
            }
        }
        if (uses.empty()) continue;
        int W = 512, H = 512;
        if (mat.texture >= 0 && static_cast<size_t>(mat.texture) < originalTextures) { W = scene.textures[static_cast<size_t>(mat.texture)].width; H = scene.textures[static_cast<size_t>(mat.texture)].height; }
        BakedTextureSize(W, H, maxSize, W, H);
        // Tangents depend only on the flat's positions and UVs: compute once, reuse across the front-light render, the toon-ramp renders and the reference render.
        std::vector<std::vector<Vec3>> flatTangents;
        flatTangents.reserve(flats.size());
        for (const auto& fm : flats) flatTangents.push_back(ComputeTangents(fm));

        // The textures the shader reads are built before the worker threads start (they only read from here on).
        for (const auto& tb : mat.texProps) BuildTexMips(scene, st, tb.texture);
        for (const auto& tb : scene.globalTextures) BuildTexMips(scene, st, tb.texture);

        // The shader over the uses' UV layouts at W x H with the light Lv: img gets rgba, cov the texels a triangle reached.
        // The bake runs in gamma space like every other material: colours and textures are fed as stored, and the result
        // is written as sRGB bytes, which is what MikuMikuDance displays. A hair-tinted material's _Color is sRGB too
        // (SceneMaterial::hairTinted): linearising only _Color here, while the textures stay raw and the output is not
        // encoded, crushed saturated hair colours (a bright purple tint's R/G fell to near black in the PMX texture
        // while the linear-light viewer, which encodes its frame, stayed bright). Feeding _Color raw makes the baked
        // product match the viewer's encoded colour, for hair on the hair slots and for hair worn as accessories alike.
        auto render = [&](int W, int H, const float* Lv, std::vector<float>& img, std::vector<uint8_t>& cov,
                          std::vector<int>* islands = nullptr) -> bool {
        CbSet psCb;
        FillConstants(sr->programs[sr->pi], mat, Lv, camPos, psCb, &scene.globalProps);
        std::vector<std::vector<PsIn>> vsOut(flats.size());
        bool ok = true;
        for (size_t f = 0; f < flats.size() && ok; ++f) ok = RunVertexStage(*sr, mat, flats[f], flatTangents[f], scene.globalProps, Lv, camPos, vsOut[f]);
        if (!ok) return false;

        img.assign(static_cast<size_t>(W) * H * 4, 0.0f);
        cov.assign(static_cast<size_t>(W) * H, 0);
        // Deterministic two passes: pass 1 finds, per texel, the lowest-index triangle covering it (overlapping UV
        // islands: the first one wins, exactly as a single-thread bake does); pass 2 runs the shader once per texel
        // for that triangle only. Running the shader in the same threaded loop that claims texels made the winner
        // depend on thread scheduling (a later, white-lined triangle could claim a texel before the dark main-body
        // triangle that covers it, flipping e.g. falbala gloves white instead of dark between runs).
        struct Tri { size_t flat; uint32_t i0, i1, i2; float ax, ay, bx, by, cx, cy, den; bool point; };
        std::vector<Tri> tris;
        for (const auto& use : uses) {
            const auto& fm = flats[use.flat];
            for (size_t t = 0; t + 2 < use.indices->size(); t += 3) {
                uint32_t i0 = (*use.indices)[t], i1 = (*use.indices)[t + 1], i2 = (*use.indices)[t + 2];
                float ax = fm.vertices[i0].uv.x * W, ay = (1.0f - fm.vertices[i0].uv.y) * H;
                float bx = fm.vertices[i1].uv.x * W, by = (1.0f - fm.vertices[i1].uv.y) * H;
                float cx = fm.vertices[i2].uv.x * W, cy = (1.0f - fm.vertices[i2].uv.y) * H;
                if (!clampMain) {
                    float tu = std::floor((fm.vertices[i0].uv.x + fm.vertices[i1].uv.x + fm.vertices[i2].uv.x) / 3.0f);
                    float tv = std::floor((fm.vertices[i0].uv.y + fm.vertices[i1].uv.y + fm.vertices[i2].uv.y) / 3.0f);
                    ax -= tu * W; bx -= tu * W; cx -= tu * W;
                    ay += tv * H; by += tv * H; cy += tv * H;
                }
                float den = (by - cy) * (ax - cx) + (cx - bx) * (ay - cy);
                tris.push_back({use.flat, i0, i1, i2, ax, ay, bx, by, cx, cy, den, std::fabs(den) < 1e-8f});
            }
        }
        // Connected components by shared vertex inside one flattened mesh: an island id lets the
        // dilation copy only within the same island, so neighbours that merely touch in UV space
        // cannot contaminate each other. Built only when the caller asked for island-aware padding.
        std::vector<int> islandOfTri;
        if (islands) {
            islandOfTri.resize(tris.size());
            std::iota(islandOfTri.begin(), islandOfTri.end(), 0);
            auto root = [&](int a) {
                while (islandOfTri[static_cast<size_t>(a)] != a) {
                    islandOfTri[static_cast<size_t>(a)] = islandOfTri[static_cast<size_t>(islandOfTri[static_cast<size_t>(a)])];
                    a = islandOfTri[static_cast<size_t>(a)];
                }
                return a;
            };
            std::map<std::pair<size_t, uint32_t>, int> seenVertex;
            for (size_t t = 0; t < tris.size(); ++t) {
                const Tri& tr = tris[t];
                const uint32_t v[3] = {tr.i0, tr.i1, tr.i2};
                for (uint32_t vi : v) {
                    const auto key = std::make_pair(tr.flat, vi);
                    auto it = seenVertex.find(key);
                    if (it == seenVertex.end()) seenVertex.emplace(key, static_cast<int>(t));
                    else {
                        const int a = root(it->second), b = root(static_cast<int>(t));
                        if (a != b) islandOfTri[static_cast<size_t>(b)] = a;
                    }
                }
            }
            for (int& id : islandOfTri) id = root(id);
        }
        std::vector<std::atomic<int>> best(static_cast<size_t>(W) * H);
        for (auto& b : best) b.store(-1);
        auto coverWorker = [&](unsigned wi) {
            for (size_t tri = 0; tri < tris.size(); ++tri) {
                const Tri& tr = tris[tri];
                int x0 = std::max(0, static_cast<int>(std::floor(std::min({tr.ax, tr.bx, tr.cx})))), x1 = std::min(W - 1, static_cast<int>(std::ceil(std::max({tr.ax, tr.bx, tr.cx}))));
                int y0 = std::max(0, static_cast<int>(std::floor(std::min({tr.ay, tr.by, tr.cy})))), y1 = std::min(H - 1, static_cast<int>(std::ceil(std::max({tr.ay, tr.by, tr.cy}))));
                if (tr.point) {
                    x0 = x1 = static_cast<int>(std::floor((tr.ax + tr.bx + tr.cx) / 3.0f));
                    y0 = y1 = static_cast<int>(std::floor((tr.ay + tr.by + tr.cy) / 3.0f));
                    if (x0 < 0 || y0 < 0 || x0 >= W || y0 >= H) continue;
                }
                for (int y = y0; y <= y1; ++y) {
                    if (static_cast<unsigned>(y) % hw != wi) continue;
                    for (int x = x0; x <= x1; ++x) {
                        if (!tr.point) {
                            float px = x + 0.5f, py = y + 0.5f;
                            float l0 = ((tr.by - tr.cy) * (px - tr.cx) + (tr.cx - tr.bx) * (py - tr.cy)) / tr.den;
                            float l1 = ((tr.cy - tr.ay) * (px - tr.cx) + (tr.ax - tr.cx) * (py - tr.cy)) / tr.den;
                            if (l0 < -1e-4f || l1 < -1e-4f || 1.0f - l0 - l1 < -1e-4f) continue;
                        }
                        size_t ti = static_cast<size_t>(y) * W + x;
                        int cur = best[ti].load(std::memory_order_relaxed);
                        while (cur < 0 || static_cast<int>(tri) < cur) {
                            if (best[ti].compare_exchange_weak(cur, static_cast<int>(tri), std::memory_order_relaxed)) break;
                        }
                    }
                }
            }
        };
        {
            std::vector<std::thread> pool;
            for (unsigned w = 1; w < hw; ++w) pool.emplace_back(coverWorker, w);
            coverWorker(0);
            for (auto& th : pool) th.join();
        }
        if (islands) {
            islands->assign(static_cast<size_t>(W) * H, -1);
            for (size_t ti = 0; ti < best.size(); ++ti) {
                const int t = best[ti].load(std::memory_order_relaxed);
                if (t >= 0) (*islands)[ti] = islandOfTri[static_cast<size_t>(t)];
            }
        }
        auto worker = [&](unsigned wi) {
            MatTextures mt;
            mt.scene = &scene; mt.st = &st; mt.prog = &sr->programs[sr->pi]; mt.mat = &mat; mt.lod = 0;
            shader::Sm4Io io;   // reused per pixel (zeroed there); a fresh Sm4Io per pixel cost a heap allocation and 1 KB of member init each
            io.constantBuffers.reserve(16);
            io.textures = &mt;
            for (int y = static_cast<int>(wi); y < H; y += static_cast<int>(hw))
                for (int x = 0; x < W; ++x) {
                    size_t ti = static_cast<size_t>(y) * W + x;
                    int tri = best[ti].load(std::memory_order_relaxed);
                    if (tri < 0) continue;
                    cov[ti] = 1;
                    const Tri& tr = tris[static_cast<size_t>(tri)];
                    const auto& vo = vsOut[tr.flat];
                    float px = x + 0.5f, py = y + 0.5f;
                    float l0 = 1.0f / 3.0f, l1 = 1.0f / 3.0f, l2 = 1.0f / 3.0f;
                    if (!tr.point) {
                        l0 = ((tr.by - tr.cy) * (px - tr.cx) + (tr.cx - tr.bx) * (py - tr.cy)) / tr.den;
                        l1 = ((tr.cy - tr.ay) * (px - tr.cx) + (tr.ax - tr.cx) * (py - tr.cy)) / tr.den;
                        l2 = 1.0f - l0 - l1;
                    }
                    io.discarded = false; io.trace = false; io.frontFace = true;
                    std::memset(io.input, 0, sizeof(io.input));
                    std::memset(io.output, 0, sizeof(io.output));
                    io.constantBuffers = psCb.ptr;
                    for (const auto& l : sr->links)
                        for (int ch = 0; ch < 4; ++ch)
                            io.input[l.psReg][ch] = l0 * vo[tr.i0].r[l.psReg][ch] + l1 * vo[tr.i1].r[l.psReg][ch] + l2 * vo[tr.i2].r[l.psReg][ch];
                    for (const auto& in : sr->programs[sr->pi].code.inputs) {
                        if (in.reg >= 32) continue;
                        if (in.semantic == "SV_POSITION") { io.input[in.reg][0] = px; io.input[in.reg][1] = py; io.input[in.reg][2] = 0.5f; io.input[in.reg][3] = 1; }
                        else if (in.semantic == "SV_IsFrontFace") { uint32_t bits = 0xFFFFFFFFu; std::memcpy(&io.input[in.reg][0], &bits, 4); }
                    }
                    std::string why;
                    if (!shader::RunSm4(sr->ps, io, &why)) continue;
                    float a = io.discarded ? 0.0f : io.output[0][3];
                    if (!mat.alpha && a >= 0.5f) a = 1.0f;
                    for (int c = 0; c < 3; ++c) img[ti * 4 + static_cast<size_t>(c)] = io.output[0][c];
                    img[ti * 4 + 3] = a;
                }
        };
        std::vector<std::thread> pool;
        for (unsigned w = 1; w < hw; ++w) pool.emplace_back(worker, w);
        worker(0);
        for (auto& th : pool) th.join();
        return true;
        };
        std::vector<float> img;
        std::vector<uint8_t> cov;
        std::vector<int> islands;
        // Supersampling renders at up to kMaxSupersampleSide internally, then reduces once with
        // the area filter. Every sample is shaded with the same shader and light, so this only
        // improves coverage of thin UV islands and edge colour - it cannot invent source detail.
        const float ssScale = SupersampleScale(W, H, supersample);
        if (ssScale <= 1.0f) {
            if (!render(W, H, L, img, cov, islandPadding ? &islands : nullptr)) continue;
            PadCoverage(img, cov, islandPadding ? &islands : nullptr, W, H, 6);
        } else {
            const int RW = SupersampleSide(W, ssScale), RH = SupersampleSide(H, ssScale);
            std::vector<float> hi;
            std::vector<uint8_t> hic;
            std::vector<int> hisl;
            if (!render(RW, RH, L, hi, hic, islandPadding ? &hisl : nullptr)) continue;
            // Pad at the internal resolution: the fringe stays ~6 output texels wide, and the
            // reduction only ever sees colour owned by the island it came from.
            PadCoverage(hi, hic, islandPadding ? &hisl : nullptr, RW, RH,
                        std::max(6, static_cast<int>(6.0f * ssScale + 0.5f)));
            img.assign(static_cast<size_t>(W) * H * 4, 0.0f);
            cov.assign(static_cast<size_t>(W) * H, 0);
            image::areaResample<float>(hi.data(), RW, RH, 4, img.data(), W, H, hic.data(), cov.data());
        }
        // A shader that discarded every covered fragment would bake a transparent sheet -
        // in MikuMikuDance the garment simply vanishes. Never bake that: keep the card's
        // own texture and record the skip, loudly.
        {
            size_t solid = 0;
            for (size_t ti = 0; ti < cov.size(); ++ti)
                if (cov[ti] && img[ti * 4 + 3] >= 0.5f) {
                    if (++solid >= 16) break;
                }
            // A face-paint decal is deliberately a few sparse, translucent strokes - that low solid count is its authored
            // appearance, not a failed bake. Hiding it here erased nostrils and softened nose lines whose alpha sits near
            // the material's cutout. The "draws nothing" rule exists for solid parts that would become white sheets in MMD;
            // a transparent overlay is correct for a decal, so exempt this shader family.
            const bool faceDecal = detail::IsFaceInkDecal(mat);
            if (!faceDecal && solid < 16) {
                // A modded hair shader (xukmi/HairFrontPlus and friends) can discard every fragment in the
                // UV-flat bake while the game draws the authored hair texture. Hiding the material here made
                // whole twin-tails and fringes disappear from both the viewer and the PMX. Keep the authored
                // texture and draw the material through the plain path - but only when it actually has one:
                // a hair-like material with no texture (e.g. the card's MaterialEditor alpha mask cuts every
                // texel of one fringe mesh) would otherwise be drawn as a flat diffuse-coloured plate in the
                // viewer and the PMX. Such a material paints nothing in the game and is hidden below.
                if (EmptyBakeKeepsAuthoredTexture(scene, mat)) {
                    scene.warn("", "material '" + mat.name + "' baked empty through its modded hair shader; keeping its authored texture");
                    mat.shaderIndex = -1;   // the modded shader draws nothing here; the plain texture path draws the hair
                    mat.bakedLit = false;
                    ++skipEmptyBake;
                    continue;
                }
                // The game's shader discards every fragment here (a crest drawn with a black fallback texture and no binding of its own):
                // the game shows nothing for it, so we skip it in the views and in the export too - drawing a flat white plate is wrong.
                scene.materials[mi].hidden = true;
                scene.warn("", "material '" + mat.name + "' draws nothing (every fragment discarded) and is skipped everywhere");
                ++skipEmptyBake;
                continue;
            }
        }
        // A shader whose lighting model the SM4 emulator cannot reproduce can finish with every covered fragment black
        // while its alpha is intact - the empty-bake check above only looks at alpha, so it passes. The usual cause is a
        // colour constant the material does not declare by the name the shader reads (a third-party toon shader reading
        // unity_AmbientSky or a base colour the material leaves unset), so the shader multiplies its source by zero.
        // Baking that would replace the card's authored texture with a solid black plate - a hair accessory that the
        // game paints red turns into a black plate. BakeLostColour detects that degenerate result; keep the authored
        // texture (and the material's own diffuse) in that case, like an empty or KKS-skip bake.
        const bool lostWithTexture = mat.texture >= 0 && static_cast<size_t>(mat.texture) < originalTextures &&
                                     assemble::BakeLostColour(img, cov, scene.textures[static_cast<size_t>(mat.texture)]);
        // A material with no authored texture (the body's mnpb pieces, whose procedural shader supplies
        // the look) can also bake to a solid black plate. There is no texture to fall back to, so keep
        // the material's own diffuse colour instead of writing black pixels the viewers draw as nothing.
        const bool lostWithoutTexture = mat.texture < 0 && assemble::BakeIsBlack(img, cov);
        if (lostWithTexture || lostWithoutTexture) {
            scene.warn("", "material '" + mat.name + "' baked black; keeping " +
                           (lostWithTexture ? "the original texture" : "its own diffuse colour"));
            ++skipBlackBake;
            continue;
        }
        // A shader named "opaque" can still be an alpha test (_Cutoff, queue 2450): the game cuts the fabric into
        // panels and shows the body or the layer underneath. The bake is direct evidence — the shader left a
        // substantial part of the covered UVs below alpha 0.5. Trust that over the name-based rule: otherwise the
        // viewers draw the clipped texels with their black RGB and the PMX writer solidifies their alpha, turning
        // every opening into a solid black band. This applies to a game texture as much as a card one.
        const bool bakeClipsAlpha = assemble::IgnoresTextureAlpha(scene, mat) && assemble::BakeHasAlphaCutout(img, cov);
        if (bakeClipsAlpha) {
            mat.shaderClipsAlpha = true;
            mat.alpha = true;
            mat.translucent = false;
            scene.warn("", "material '" + mat.name + "' clips alpha in the game; keeping the cutout instead of drawing its texels black");
        }
        if (thisToon) {   // the shade ramp: the mean colour at each light angle over the sheet, relative to the baked front light
            auto meanColour = [&](const float* Lv, float out[3]) {
                std::vector<float> ti;
                std::vector<uint8_t> tc;
                out[0] = out[1] = out[2] = 0.0f;
                if (!render(64, 64, Lv, ti, tc)) return false;
                double sum[3] = {0, 0, 0};
                size_t n = 0;
                for (size_t i = 0; i < tc.size(); ++i)
                    if (tc[i] && ti[i * 4 + 3] >= 0.5f) { for (int c = 0; c < 3; ++c) sum[c] += ti[i * 4 + static_cast<size_t>(c)]; ++n; }
                if (!n) return false;
                for (int c = 0; c < 3; ++c) out[c] = static_cast<float>(sum[c] / static_cast<double>(n));
                return true;
            };
            float ref[3];
            std::vector<Vec3> ramp;
            if (meanColour(L, ref)) {
                for (int k = 0; k < assemble::kToonRows; ++k) {
                    const float c = 1.0f - 2.0f * (static_cast<float>(k) + 0.5f) / static_cast<float>(assemble::kToonRows);   // N.L of this row
                    const float s = std::sqrt(std::max(0.0f, 1.0f - c * c));
                    const float Lv[3] = {0.0f, s, c};
                    float m[3];
                    Vec3 row{1, 1, 1};
                    if (meanColour(Lv, m)) {
                        float* rc[3] = {&row.x, &row.y, &row.z};
                        for (int ch = 0; ch < 3; ++ch) *rc[ch] = ref[ch] > 1e-3f ? std::min(1.0f, std::max(0.0f, m[ch] / ref[ch])) : 1.0f;
                    }
                    ramp.push_back(row);
                }
                mat.toon = std::move(ramp);
                assemble::FlattenSkinToon(mat);   // face and body skin stay flat-lit like the card; no N.L terminator patch or skin-subcolour band
            }
        }

        if (std::getenv("CARDBRIDGE_DEBUG_MAT")) {
            size_t covered = 0, solid = 0;
            for (size_t i = 0; i < cov.size(); ++i) if (cov[i]) { ++covered; if (img[i * 4 + 3] >= 0.5f) ++solid; }
            std::fprintf(stderr, "bake %s (%s): %dx%d, %zu texels covered, %zu with alpha >= 0.5, alpha flag %d\n", mat.name.c_str(), mat.shader.c_str(), W, H, covered, solid, mat.alpha ? 1 : 0);
        }
        // Padding already happened above (at output resolution, or at the internal resolution
        // before the area reduction), so bilinear filtering and mips never read empty texels.
        assemble::SceneTexture bt;
        // Cutout textures get a distinct filename: an identically named PNG from an earlier (solid-alpha) export can
        // otherwise be reused from MMD's texture cache, which would bring the black band straight back.
        bt.name = "baked_" + mat.name + (bakeClipsAlpha ? "_cutout" : "");
        bt.source = "shader bake (" + mat.shader + ")";
        bt.width = W; bt.height = H;
        bt.clamp = clampMain;   // the viewer sampler must clamp the baked texture exactly as the game clamps its source
        bt.rgba.resize(static_cast<size_t>(W) * H * 4);
        // The bake is a gamma-space pipeline: colour props are fed raw (see the note above) and sRGB textures are
        // sampled as stored, so the shader output is already sRGB bytes. Do NOT encode it again - a ToSrgb here
        // double-converts any material whose main texture is not sRGB-flagged (the HAC hair-gradient mask, the
        // create-job body overlay), washing saturated back hair out to pale lavender in MMD.
        for (size_t i = 0; i < bt.rgba.size(); ++i)
            bt.rgba[i] = static_cast<uint8_t>(std::min(255.0f, std::max(0.0f, img[i] * 255.0f + 0.5f)));
        // Grading happens once, below, through the same GradeTexture the PMX writer uses — never inline here. That keeps a
        // single "already graded" fact (SceneTexture::colourGraded) for baked and unbaked textures alike.
        bt.bakedInShaderBake = true;   // provenance: this texture was written by the shader bake
        scene.textures.push_back(std::move(bt));
        st.mips.push_back(Mips{});
        st.built.push_back(false);
        // The shader's colour is now in the texture: the PMX material multiplies by white and keeps its alpha.
        mat.texture = static_cast<int>(scene.textures.size()) - 1;
        mat.diffuse = {1.0f, 1.0f, 1.0f, mat.diffuse.w};
        mat.bakedLit = thisLit;
        ++baked;
        if (dbg) std::fprintf(stderr, "bake: material %zu '%s' (%dx%d) in %.3fs\n", mi, mat.name.c_str(), W, H, std::chrono::duration<double>(std::chrono::steady_clock::now() - tMat0).count());
        if (progress) progress("baked texture " + std::to_string(mi + 1) + "/" + std::to_string(scene.materials.size()) + ": " +
                               mat.name + " (" + std::to_string(W) + "x" + std::to_string(H) + ")");
    }
    // The game grades its whole frame. A PMX has no post-process, so the grade has to live in the colour textures themselves.
    // Grading every still-ungraded sRGB texture here (not just the ones this bake ran) is what makes the as-exported view and
    // the written PMX agree for KKS Koikano materials, create-job results and materials with no shader alike. The per-texture
    // flag makes the call idempotent: a texture the bake already graded is never graded a second time.
    if (grade) ApplyOutstandingColourGrade(scene);
    // Make the scene agree with the PMX writer: an alpha-test material with no real cutout is drawn solid
    // in the game, and the exporter solidifies its texture alpha. Without this the interactive viewer
    // sampled the baked 217-245 alpha as translucency and showed the body through the tights as a dither.
    // Runs on the final, graded pixels, keeps all RGB (the sheen) and is idempotent.
    SolidifyAlphaTestSolidTextures(scene);
    if (skipKksShader)
        scene.warn("materials", std::to_string(skipKksShader) +
                                " Koikano (KKS) materials kept their baked create-job textures; the UV-flat material bake is not used for them");
    if (report) *report = std::string(lit ? "baked (shaded, front light" : "baked (colour only") + (grade ? ", colour graded" : "") + (toon ? ", toon ramps) " : ") ") + std::to_string(baked) + " material texture(s) through the game's shaders" +
                          ((skipTranslucent || skipEmptyBake || skipNoShader || skipKksShader || skipBlackBake || skipFaceInk)
                               ? " (skipped: " + std::to_string(skipTranslucent) + " translucent, " + std::to_string(skipEmptyBake) + " empty bake, " + std::to_string(skipNoShader) + " no shader, " + std::to_string(skipKksShader) + " KKS shader, " + std::to_string(skipBlackBake) + " black bake, " + std::to_string(skipFaceInk) + " face ink)"
                               : "");
}

// The create-job cache: (shader + inputs) -> the placeholder's pixels. The jobs are deterministic (same card, same result),
// so an outfit switch or a reload in the viewer re-uses the previous run instead of running the game's shaders again.
// The key carries the shader blob hash, the job's size and linear flag, every property, every bound texture by its content
// hash, the globals, and the overlay's hash ï¿½ everything the SM4 can read. Bounded at 512 MB (LRU).
namespace {
using CreateCacheEntry = std::pair<std::string, std::shared_ptr<const std::vector<uint8_t>>>;
std::mutex createCacheMu;
std::list<CreateCacheEntry> createCache_;
std::map<std::string, std::list<CreateCacheEntry>::iterator> createCacheByKey_;
size_t createCacheBytes_ = 0;
constexpr size_t kCreateCacheCap = 512ull * 1024 * 1024;

void createJobCachePut(std::string key, std::vector<uint8_t> rgba) {
    std::lock_guard<std::mutex> lk(createCacheMu);
    auto old = createCacheByKey_.find(key);
    if (old != createCacheByKey_.end()) {
        createCacheBytes_ -= old->second->second->size();
        createCache_.erase(old->second);
        createCacheByKey_.erase(old);
    }
    auto p = std::make_shared<const std::vector<uint8_t>>(std::move(rgba));
    createCacheBytes_ += p->size();
    createCache_.emplace_front(std::move(key), std::move(p));
    createCacheByKey_[createCache_.front().first] = createCache_.begin();
    while (createCacheBytes_ > kCreateCacheCap && createCache_.size() > 1) {
        auto& back = createCache_.back();
        createCacheBytes_ -= back.second->size();
        createCacheByKey_.erase(back.first);
        createCache_.pop_back();
    }
}
std::shared_ptr<const std::vector<uint8_t>> createJobCacheGet(const std::string& key) {
    std::lock_guard<std::mutex> lk(createCacheMu);
    auto it = createCacheByKey_.find(key);
    if (it == createCacheByKey_.end()) return nullptr;
    createCache_.splice(createCache_.begin(), createCache_, it->second);
    return it->second->second;
}

std::string createJobKey(const assemble::Scene& scene, const assemble::SceneCreateJob& job) {
    std::string key;
    key.reserve(512);
    char buf[192];
    auto app = [&](const char* s) { key += s; key += '|'; };
    const int si = job.material.shaderIndex;
    if (si >= 0 && static_cast<size_t>(si) < scene.shaders.size()) {
        const auto& sh = scene.shaders[static_cast<size_t>(si)];
        std::snprintf(buf, sizeof buf, "%s@%llu", sh.name.c_str(), static_cast<unsigned long long>(Fnv1a64(sh.blob.data(), sh.blob.size())));
        app(buf);
    } else {
        app("no-shader");
    }
    std::snprintf(buf, sizeof buf, "%dx%d|%s", job.width, job.height, job.linear ? "lin" : "stored");
    app(buf);
    for (const auto& pr : job.material.props) {
        std::snprintf(buf, sizeof buf, "%s=%.9g,%.9g,%.9g,%.9g", pr.first.c_str(), pr.second.x, pr.second.y, pr.second.z, pr.second.w);
        app(buf);
    }
    for (const auto& tb : job.material.texProps) {
        const uint64_t h = tb.texture >= 0 && static_cast<size_t>(tb.texture) < scene.textures.size()
                               ? scene.textures[static_cast<size_t>(tb.texture)].pixelHash
                               : 0;
        std::snprintf(buf, sizeof buf, "%s@%llu", tb.name.c_str(), static_cast<unsigned long long>(h));
        app(buf);
    }
    for (const auto& g : scene.globalProps) {
        std::snprintf(buf, sizeof buf, "%s=%.9g,%.9g,%.9g,%.9g", g.first.c_str(), g.second.x, g.second.y, g.second.z, g.second.w);
        app(buf);
    }
    for (const auto& tb : scene.globalTextures) {
        const uint64_t h = tb.texture >= 0 && static_cast<size_t>(tb.texture) < scene.textures.size()
                               ? scene.textures[static_cast<size_t>(tb.texture)].pixelHash
                               : 0;
        std::snprintf(buf, sizeof buf, "%s@%llu", tb.name.c_str(), static_cast<unsigned long long>(h));
        app(buf);
    }
    if (!job.overlay.empty() && job.overlayWidth > 0 && job.overlayHeight > 0)
        std::snprintf(buf, sizeof buf, "overlay%dx%d|%s|%llu", job.overlayWidth, job.overlayHeight, job.overlayReplaces ? "repl" : "over",
                      static_cast<unsigned long long>(Fnv1a64(job.overlay.data(), job.overlay.size())));
    else
        std::snprintf(buf, sizeof buf, "nooverlay");
    app(buf);
    return key;
}
} // namespace

void RunCreateJobs(assemble::Scene& scene) {
    if (scene.createJobs.empty()) return;
    ViewState st;
    st.mips.assign(scene.textures.size(), Mips{});
    st.built.assign(scene.textures.size(), false);
    for (size_t ti = 0; ti < scene.textures.size(); ++ti) BuildTexMips(scene, st, static_cast<int>(ti));   // see BakeShaderTextures: no lazy mip building inside workers
    for (const auto& tb : scene.globalTextures) BuildTexMips(scene, st, tb.texture);
    const float L[3] = {0.0f, 0.0f, 1.0f}, camPos[3] = {0.0f, 0.0f, 5.0f};
    const unsigned hw = std::max(1u, std::thread::hardware_concurrency());
    for (auto& job : scene.createJobs) {
        auto& mat = job.material;
        const std::string cacheKey = createJobKey(scene, job);
        if (auto cached = createJobCacheGet(cacheKey)) {
            auto& tex = scene.textures[static_cast<size_t>(job.texture)];
            tex.width = job.width;
            tex.height = job.height;
            tex.rgba = *cached;
            tex.pixelHash = Fnv1a64(tex.rgba.data(), tex.rgba.size());
            st.mips[static_cast<size_t>(job.texture)] = Mips{};
            st.built[static_cast<size_t>(job.texture)] = false;
            continue;
        }
        const ShaderRuntime* sr = GetShader(scene, st, mat.shaderIndex);
        if (!sr) { scene.warn("", "create material '" + mat.name + "': its shader could not be run; the texture keeps its plain input"); continue; }
        // Graphics.Blit: one quad over the whole target, UV 0..1.
        assemble::SceneMesh quad;
        const Vec2 uvs[4] = {{0, 0}, {1, 0}, {1, 1}, {0, 1}};
        for (const Vec2& uv : uvs) {
            assemble::SceneVertex v;
            v.pos = {uv.x - 0.5f, uv.y - 0.5f, 0.0f};
            v.normal = {0, 0, 1};
            v.uv = uv;
            v.uv1 = uv;
            v.uv2 = uv;
            v.uv3 = uv;
            quad.vertices.push_back(v);
        }
        for (const auto& tb : mat.texProps) BuildTexMips(scene, st, tb.texture);
        for (const auto& tb : scene.globalTextures) BuildTexMips(scene, st, tb.texture);
        if (job.linear)   // colour properties arrive as linear values
            for (auto& pr : mat.props)
                if (pr.first.rfind("_Color", 0) == 0)
                    for (float* c : {&pr.second.x, &pr.second.y, &pr.second.z}) *c = *c <= 0.04045f ? *c / 12.92f : std::pow((*c + 0.055f) / 1.055f, 2.4f);
        CbSet psCb;
        FillConstants(sr->programs[sr->pi], mat, L, camPos, psCb, &scene.globalProps);
        std::vector<PsIn> vo;
        if (!RunVertexStage(*sr, mat, quad, ComputeTangents(quad), scene.globalProps, L, camPos, vo)) continue;
        const int W = job.width, H = job.height;
        std::vector<uint8_t> rgba(static_cast<size_t>(W) * H * 4, 0);
        auto worker = [&](unsigned wi) {
            MatTextures mt;
            mt.scene = &scene; mt.st = &st; mt.prog = &sr->programs[sr->pi]; mt.mat = &mat; mt.lod = 0; mt.decodeSrgb = job.linear;
            shader::Sm4Io io;   // reused per pixel (zeroed there)
            io.constantBuffers.reserve(16);
            io.textures = &mt;
            for (int y = static_cast<int>(wi); y < H; y += static_cast<int>(hw))
                for (int x = 0; x < W; ++x) {
                    const float u = (x + 0.5f) / W, v = 1.0f - (y + 0.5f) / H;
                    // The quad is two triangles split on the diagonal u == v; both interpolate the varyings the same way.
                    const bool lower = v <= u;
                    const size_t i0 = 0, i1 = lower ? 1 : 2, i2 = lower ? 2 : 3;
                    const float l0 = lower ? 1.0f - u : 1.0f - v, l1 = lower ? u - v : u, l2 = lower ? v : v - u;
                    io.discarded = false; io.trace = false; io.frontFace = true;
                    std::memset(io.input, 0, sizeof(io.input));
                    std::memset(io.output, 0, sizeof(io.output));
                    io.constantBuffers = psCb.ptr;
                    for (const auto& l : sr->links)
                        for (int ch = 0; ch < 4; ++ch)
                            io.input[l.psReg][ch] = l0 * vo[i0].r[l.psReg][ch] + l1 * vo[i1].r[l.psReg][ch] + l2 * vo[i2].r[l.psReg][ch];
                    for (const auto& in : sr->programs[sr->pi].code.inputs) {
                        if (in.reg >= 32) continue;
                        if (in.semantic == "SV_POSITION") { io.input[in.reg][0] = x + 0.5f; io.input[in.reg][1] = y + 0.5f; io.input[in.reg][2] = 0.5f; io.input[in.reg][3] = 1; }
                        else if (in.semantic == "SV_IsFrontFace") { uint32_t bits = 0xFFFFFFFFu; std::memcpy(&io.input[in.reg][0], &bits, 4); }
                    }
                    std::string why;
                    if (!shader::RunSm4(sr->ps, io, &why) || io.discarded) continue;
                    uint8_t* o = &rgba[(static_cast<size_t>(y) * W + x) * 4];
                    for (int c = 0; c < 4; ++c) {
                        float v = std::min(1.0f, std::max(0.0f, io.output[0][c]));
                        if (job.linear && c < 3) v = v <= 0.0031308f ? v * 12.92f : 1.055f * std::pow(v, 1.0f / 2.4f) - 0.055f;
                        o[c] = static_cast<uint8_t>(v * 255.0f + 0.5f);
                    }
                }
        };
        std::vector<std::thread> pool;
        for (unsigned w = 1; w < hw; ++w) pool.emplace_back(worker, w);
        worker(0);
        for (auto& th : pool) th.join();
        if (!job.overlay.empty() && job.overlayWidth > 0 && job.overlayHeight > 0) {
            if (job.overlayReplaces) std::fill(rgba.begin(), rgba.end(), uint8_t{0});
            for (int y = 0; y < H; ++y)
                for (int x = 0; x < W; ++x) {
                    const int ox = std::min(job.overlayWidth - 1, x * job.overlayWidth / W), oy = std::min(job.overlayHeight - 1, y * job.overlayHeight / H);
                    const uint8_t* o = &job.overlay[(static_cast<size_t>(oy) * job.overlayWidth + ox) * 4];
                    const float a = o[3] / 255.0f;
                    if (a <= 0.0f) continue;
                    uint8_t* d = &rgba[(static_cast<size_t>(y) * W + x) * 4];
                    const float da = d[3] / 255.0f, oa = a + da * (1.0f - a);
                    for (int c = 0; c < 3; ++c) d[c] = static_cast<uint8_t>((o[c] * a + d[c] * da * (1.0f - a)) / std::max(oa, 1e-6f));
                    d[3] = static_cast<uint8_t>(oa * 255.0f);
                }
        }
        auto& tex = scene.textures[static_cast<size_t>(job.texture)];
        tex.width = W;
        tex.height = H;
        tex.pixelHash = Fnv1a64(rgba.data(), rgba.size());
        createJobCachePut(std::move(cacheKey), rgba);
        tex.rgba = std::move(rgba);
        tex.pixelHash = Fnv1a64(tex.rgba.data(), tex.rgba.size());
        st.mips[static_cast<size_t>(job.texture)] = Mips{};
        st.built[static_cast<size_t>(job.texture)] = false;
    }
    scene.createJobs.clear();
}

namespace detail {   // used by GpuView.cpp
void FillShaderConstants(const shader::UnityProgram& prog, const assemble::SceneMaterial& mat, const float lightDir[3], const float camPos[3],
                         std::vector<std::vector<float>>& data, const std::vector<std::pair<std::string, Vec4>>* globals) {
    CbSet c;
    FillConstants(prog, mat, lightDir, camPos, c, globals);
    data = std::move(c.data);
}
std::vector<Vec3> ComputeMeshTangents(const assemble::SceneMesh& m) { return ComputeTangents(m); }
} // namespace detail

} // namespace cardbridge::exporter

