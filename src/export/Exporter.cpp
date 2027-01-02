#include "export/Exporter.h"
#include "export/TextureUpscaler.h"
#include "core/Timing.h"
#include "mesh/Simplify.h"
#include "mesh/Occlusion.h"

#include "core/FileIo.h"
#include "core/Version.h"
#include "assemble/JiggleSettings.h"
#include "assemble/BraPhysicsProfile.h"
#include "export/BoneLabels.h"
#include "export/FaceMorphs.h"
#include "export/MmdNames.h"
#include "export/GarmentSway.h"
#include "export/PmxIk.h"
#include "export/PmxPhysics.h"
#include "export/Preview.h"
#include "export/ColourGrade.h"
#include "pmx/PmxWriter.h"

#define STB_IMAGE_WRITE_IMPLEMENTATION
#include <stb_image_write.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <unordered_map>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <thread>

namespace cardbridge::exporter {

namespace {

Bytes encodePng(const assemble::SceneTexture& t) {
    Bytes out;
    auto cb = [](void* ctx, void* data, int size) {
        auto* b = static_cast<Bytes*>(ctx);
        auto* p = static_cast<uint8_t*>(data);
        b->insert(b->end(), p, p + size);
    };
    if (!stbi_write_png_to_func(cb, &out, t.width, t.height, 4, t.rgba.data(), t.width * 4))
        throw FormatError("PNG encode failed for texture " + t.name);
    return out;
}

// Writes a material's shade ramp as a 32-wide PNG, one row per ramp row, next to the other textures (once per distinct ramp) and
// returns its index in the model's texture list.
int ToonTexture(const std::vector<Vec3>& ramp, pmx::Model& model, std::map<std::string, int>& done, const ExportOptions& opt) {
    constexpr int kW = 32;
    assemble::SceneTexture t;
    t.width = kW;
    t.height = static_cast<int>(ramp.size());
    t.rgba.resize(static_cast<size_t>(kW) * ramp.size() * 4);
    std::string key;
    for (size_t y = 0; y < ramp.size(); ++y) {
        const float c[3] = {ramp[y].x, ramp[y].y, ramp[y].z};
        uint8_t px[4];
        for (int ch = 0; ch < 3; ++ch) px[ch] = static_cast<uint8_t>(std::min(255.0f, std::max(0.0f, c[ch] * 255.0f + 0.5f)));
        px[3] = 255;
        key.append(reinterpret_cast<const char*>(px), 3);
        for (int x = 0; x < kW; ++x) std::memcpy(&t.rgba[(y * kW + static_cast<size_t>(x)) * 4], px, 4);
    }
    auto it = done.find(key);
    if (it != done.end()) return it->second;
    t.name = "toon" + std::to_string(done.size());
    const std::string file = "textures/" + t.name + ".png";
    Bytes png = encodePng(t);
    fileio::WriteFile(fileio::Join(opt.outDir, file), png.data(), png.size());
    model.textures.push_back(file);
    return done[key] = static_cast<int>(model.textures.size()) - 1;
}

// The material's sphere map written once per kind and strength (MmdSphereImage), as a PMX texture index.
int SphereTexture(pmx::Model& model, std::map<std::string, int>& done, const ExportOptions& opt, const MmdLook& look) {
    const assemble::SceneTexture t = MmdSphereImage(look);
    auto it = done.find(t.name);
    if (it != done.end()) return it->second;
    const std::string file = "textures/" + t.name + ".png";
    Bytes png = encodePng(t);
    fileio::WriteFile(fileio::Join(opt.outDir, file), png.data(), png.size());
    model.textures.push_back(file);
    return done[t.name] = static_cast<int>(model.textures.size()) - 1;
}

constexpr uint8_t kItemCutout = 64;   // main_item discards where 2 x alpha - 0.5 < 0: alpha below 0.25
// MMD lights an opaque material with its 154/255 directional light: colour = texture * (diffuse * 154/255 +
// ambient). A baked texture must be shown as authored, so its material keeps diffuse white and uses this
// ambient to reach 1.0 (1 * 154/255 + 101/255 = 1) while remaining a normal coloured PMX material for viewers.
constexpr float kMmdLight = 154.0f / 255.0f;
constexpr float kMmdBakedAmbient = 1.0f - kMmdLight;

bool IsTooth(const assemble::SceneMaterial& mat) {
    return mat.name.find("tooth") != std::string::npos || mat.name.find("canine") != std::string::npos;
}

// Mean colour of a material's texture (sRGB, the texels that are not see-through), times its diffuse; white without a texture.
Vec3 MeanColour(const assemble::Scene& scene, const assemble::SceneMaterial& mat) {
    double sum[3] = {0, 0, 0}, n = 0;
    if (mat.texture >= 0 && static_cast<size_t>(mat.texture) < scene.textures.size()) {
        const auto& px = scene.textures[static_cast<size_t>(mat.texture)].rgba;
        for (size_t i = 0; i + 3 < px.size(); i += 4) {
            if (px[i + 3] < 128) continue;
            for (int c = 0; c < 3; ++c) sum[c] += px[i + static_cast<size_t>(c)];
            n += 255.0;
        }
    }
    if (n == 0) return {mat.diffuse.x, mat.diffuse.y, mat.diffuse.z};
    return {static_cast<float>(sum[0] / n) * mat.diffuse.x, static_cast<float>(sum[1] / n) * mat.diffuse.y, static_cast<float>(sum[2] / n) * mat.diffuse.z};
}

} // namespace

// The texture's alpha where the material's triangles sample it (their centres): empty UV space does not count.
static bool TextureHasCutTexels(const assemble::Scene& scene, const assemble::SceneMaterial& mat) {
    if (scene.materials.empty() || &mat < &scene.materials.front() || &mat > &scene.materials.back()) return false;
    const int mi = static_cast<int>(&mat - &scene.materials.front());
    const auto& t = scene.textures[static_cast<size_t>(mat.texture)];
    if (t.width <= 0 || t.height <= 0 || t.rgba.size() < static_cast<size_t>(t.width) * t.height * 4) return false;
    for (const auto& mesh : scene.meshes)
        for (const auto& sm : mesh.submeshes) {
            if (sm.material != mi) continue;
            for (size_t i = 0; i + 2 < sm.indices.size(); i += 3) {
                const auto& a = mesh.vertices[sm.indices[i]].uv, & b = mesh.vertices[sm.indices[i + 1]].uv, & c = mesh.vertices[sm.indices[i + 2]].uv;
                float u = (a.x + b.x + c.x) / 3.0f, v = (a.y + b.y + c.y) / 3.0f;
                u -= std::floor(u); v -= std::floor(v);
                const int x = std::min(t.width - 1, static_cast<int>(u * t.width)), y = std::min(t.height - 1, static_cast<int>((1.0f - v) * t.height));   // rows top first, v up
                if (t.rgba[(static_cast<size_t>(y) * t.width + x) * 4 + 3] < kItemCutout) return true;
            }
        }
    return false;
}

bool HasCutout(const assemble::Scene& scene, const assemble::SceneMaterial& mat) {
    if (mat.alpha || mat.shader.find("main_item") == std::string::npos || mat.texture < 0 || static_cast<size_t>(mat.texture) >= scene.textures.size()) return false;
    return TextureHasCutTexels(scene, mat);
}

// A material is an alpha-cutout only when a meaningful share of the texels its own triangles cover is
// actually discarded — the lace of a stocking, where the mesh spans the holes and the fragments must show
// through. One low-alpha texel is not enough: a UV-flat baked atlas has alpha-0 padding between islands
// and jagged strand tips, and a single centroid landing there used to declare an entire opaque material
// a cutout (the rear hair then lost depth writes and showed the background). Each triangle contributes
// four barycentric samples so a small UV island cannot be decided by one unlucky sample; at least 5% of
// the mesh's samples must be discarded. A mesh that only covers opaque texels stays opaque.
//
// A depth-writing alpha shader is different: the game really discards sub-_Cutoff texels there, so a
// discarded texel the mesh covers is a hole, not stray padding the game ignores. Alpha-named shaders that
// only tint (no resolved depth write) keep the conservative 5% proof; for a proven alpha test a 1% floor
// is enough. Without it, a garment whose cut edge falls just under 5% (the swimsuit pareo's hem on
// KK_237456) is declared "alpha test solid", its whole texture alpha is solidified, and the discarded
// atlas texels become a solid black band at the hem in the viewer and the PMX.
bool HasAlphaCutout(const assemble::Scene& scene, const assemble::SceneMaterial& mat) {
    if (assemble::IgnoresTextureAlpha(scene, mat)) return false;   // the game never reads this material's texture alpha
    if (mat.texture < 0 || static_cast<size_t>(mat.texture) >= scene.textures.size()) return false;
    const auto& t = scene.textures[static_cast<size_t>(mat.texture)];
    if (t.width <= 0 || t.height <= 0 || t.rgba.size() < static_cast<size_t>(t.width) * t.height * 4) return false;
    if (scene.materials.empty() || &mat < &scene.materials.front() || &mat > &scene.materials.back()) return false;
    const int mi = static_cast<int>(&mat - &scene.materials.front());
    const int W = t.width, H = t.height;
    static const float kBary[4][3] = {{1.0f / 3.0f, 1.0f / 3.0f, 1.0f / 3.0f},
                                      {0.6f, 0.2f, 0.2f}, {0.2f, 0.6f, 0.2f}, {0.2f, 0.2f, 0.6f}};
    size_t sampled = 0, discarded = 0;
    for (const auto& mesh : scene.meshes) {
        for (const auto& sm : mesh.submeshes) {
            if (sm.material != mi) continue;
            for (size_t i = 0; i + 2 < sm.indices.size(); i += 3) {
                const auto& a = mesh.vertices[sm.indices[i]].uv, & b = mesh.vertices[sm.indices[i + 1]].uv, & c = mesh.vertices[sm.indices[i + 2]].uv;
                for (const auto& w : kBary) {
                    float u = a.x * w[0] + b.x * w[1] + c.x * w[2];
                    float v = a.y * w[0] + b.y * w[1] + c.y * w[2];
                    u -= std::floor(u); v -= std::floor(v);
                    const int x = std::min(W - 1, static_cast<int>(u * W)), y = std::min(H - 1, static_cast<int>((1.0f - v) * H));
                    ++sampled;
                    if (t.rgba[(static_cast<size_t>(y) * W + x) * 4 + 3] < kItemCutout) ++discarded;
                }
            }
        }
    }
    const bool depthWritingAlphaTest = mat.alpha && assemble::ShaderWritesDepth(scene, mat);
    // At least 1% of the covered texels for a proven alpha test, 5% otherwise (see comment above).
    const int percent = depthWritingAlphaTest ? 1 : 5;
    return sampled >= 4 && discarded * 100 >= sampled * percent;
}

// The material's mesh is modelled as two co-located layers (an outer and an inner surface sharing one vertex grid, the game's
// way of drawing a see-through lining): the triangle winding of a large share of them runs opposite to their vertex normals.
// A single surface (the skirt) has no such layer. `mat` must be one of `scene.materials`.
bool HasInnerLayer(const assemble::Scene& scene, const assemble::SceneMaterial& mat) {
    if (scene.materials.empty() || &mat < &scene.materials.front() || &mat > &scene.materials.back()) return false;
    const int mi = static_cast<int>(&mat - &scene.materials.front());
    size_t reversed = 0, total = 0;
    for (const auto& mesh : scene.meshes)
        for (const auto& sm : mesh.submeshes) {
            if (sm.material != mi) continue;
            for (size_t i = 0; i + 2 < sm.indices.size(); i += 3) {
                const auto& a = mesh.vertices[sm.indices[i]];
                const auto& b = mesh.vertices[sm.indices[i + 1]];
                const auto& c = mesh.vertices[sm.indices[i + 2]];
                // The triangle's geometric normal from its winding, against the vertex normals the game authored.
                const Vec3 e1{b.pos.x - a.pos.x, b.pos.y - a.pos.y, b.pos.z - a.pos.z}, e2{c.pos.x - a.pos.x, c.pos.y - a.pos.y, c.pos.z - a.pos.z};
                const Vec3 g{e1.y * e2.z - e1.z * e2.y, e1.z * e2.x - e1.x * e2.z, e1.x * e2.y - e1.y * e2.x};
                if (g.x * g.x + g.y * g.y + g.z * g.z < 1e-24f) continue;   // degenerate: no direction either way
                const Vec3 n{(a.normal.x + b.normal.x + c.normal.x) / 3.0f, (a.normal.y + b.normal.y + c.normal.y) / 3.0f,
                             (a.normal.z + b.normal.z + c.normal.z) / 3.0f};
                if ((g.x * n.x + g.y * n.y + g.z * n.z) < 0.0f) ++reversed;
                ++total;
            }
        }
    return total > 0 && reversed * 5 > total;   // over a fifth wound against the normals: a co-located inner layer
}

bool IsAlphaTestSolid(const assemble::Scene& scene, const assemble::SceneMaterial& mat) {
    // An alpha-shader material whose mesh never samples a discarded texel is drawn SOLID by the game:
    // its sub-255 alpha is a tint that passes _Cutoff, not a translucency request. Genuine cutouts,
    // translucent shaders and materials whose alpha the game ignores keep their own handling.
    if (assemble::IgnoresTextureAlpha(scene, mat) || !mat.alpha || mat.translucent) return false;
    // A transparent-queue material (>= 3000) with ZWrite Off blends its authored alpha over what is behind it
    // (a fishnet over skin): binarising that alpha at _Cutoff makes the mesh solid black. A modded alpha-test
    // shader can also live in that queue, but it writes depth; those are solid and may be solidified.
    if (assemble::EffectiveRenderQueue(scene, mat) >= 3000 && !assemble::ShaderWritesDepth(scene, mat)) return false;
    if (HasAlphaCutout(scene, mat)) return false;
    if (mat.texture < 0 || static_cast<size_t>(mat.texture) >= scene.textures.size()) return false;
    return !assemble::TextureIsFullyOpaque(scene.textures[static_cast<size_t>(mat.texture)]);
}

void SolidifyAlphaTestSolidTextures(assemble::Scene& scene) {
    for (size_t mi = 0; mi < scene.materials.size(); ++mi) {
        assemble::SceneMaterial& mat = scene.materials[mi];
        if (!IsAlphaTestSolid(scene, mat)) continue;
        const int ti = mat.texture;
        if (ti < 0 || static_cast<size_t>(ti) >= scene.textures.size()) continue;
        // Copy before appending: push_back can reallocate scene.textures. Only alpha changes — the
        // authored RGB (the sheen and the strand/fabric detail) and the UVs are preserved byte for byte.
        assemble::SceneTexture solid = scene.textures[static_cast<size_t>(ti)];
        solid.name += "_opaque";
        for (size_t p = 3; p < solid.rgba.size(); p += 4) solid.rgba[p] = 255;
        scene.textures.push_back(std::move(solid));
        mat.texture = static_cast<int>(scene.textures.size()) - 1;
    }
}

MmdLook MmdMaterialLook(const assemble::Scene& scene, const assemble::SceneMaterial& mat, bool outfitGarment, char innerLayer_, bool accessory) {
    MmdLook look;
    look.diffuse = mat.diffuse;
    if (mat.hidden) {   // the shader leaves nothing behind in the game: MikuMikuDance draws nothing either
        look.drawFlags = 0x00;
        look.diffuse = {0.0f, 0.0f, 0.0f, 0.0f};
        look.ambient = {0.0f, 0.0f, 0.0f};
        look.edgeColor = {0.0f, 0.0f, 0.0f, 0.0f};
        look.edgeSize = 0.0f;
        return look;
    }
    if (mat.shader.find("glasses") != std::string::npos) {   // lenses: the shader's _Color alpha (see-through), not a solid
        float a = 0.35f;
        for (const auto& pr : mat.props) if (pr.first == "_Color") a = pr.second.w < 0.99f ? pr.second.w : 0.35f;
        look.diffuse.w = a;
    }
    // MMD shades as diffuse * light + ambient: the game's shadow colour goes to ambient so the dark side keeps
    // the tint the card's shader gives it.
    look.ambient = {mat.diffuse.x * mat.shadow.x, mat.diffuse.y * mat.shadow.y, mat.diffuse.z * mat.shadow.z};
    look.specularPower = mat.specularPower;
    // No specular: the bake leaves the game's highlight out, and MMD's broad sheen (power 5) whitened the face, the hair and the shoes.
    look.specular = {0.0f, 0.0f, 0.0f};
    if (mat.bakedLit) {   // the texture holds the game's lighting already: show it as it is, no second shading
        // Write a neutral white diffuse and the ambient that, together with MMD's 154/255 light, keeps the
        // baked pixels as authored in MikuMikuDance. The old diffuse 0 + ambient 1 pair was only equivalent
        // in MMD: viewers that multiply the texture by the material's diffuse (DanceXR) rendered every base
        // hair material black, while the accessory hair (which had kept its diffuse) stayed coloured - the
        // gold/black two-tone hair. A flat white toon ramp (written with the material) makes MMD's toon
        // lookup constant so the 154/255 light and ambient sum to exactly 1.
        look.diffuse = {1.0f, 1.0f, 1.0f, look.diffuse.w};
        look.ambient = {kMmdBakedAmbient, kMmdBakedAmbient, kMmdBakedAmbient};
    } else if (!mat.toon.empty()) {
        look.ambient = {1.0f, 1.0f, 1.0f};   // MMD multiplies the lit colour by the ramp; the shade tint lives in the ramp now
    }
    // MaterialEditor can replace a face ink material's _MainTex with an embedded white mask (the card's
    // eyeline override is one). The game and our shader bake paint that mask with _Color at run time, but
    // the PMX has no run-time _Color: a white diffuse over a white mask drew the lashes white in MMD and
    // in the viewer's "as exported" view. Move the ink colour into the PMX material and drop the toon
    // ambient (ink is unlit), so the strokes keep the card's colour on both paths.
    // The diffuse stays in [0,1] with the compensating ambient (colour * 101/255): MMD's 154/255 light plus
    // that ambient shows the authored ink exactly, while DanceXR multiplies the texture by diffuse alone and
    // showed the old boosted 255/154 diffuse (>1) as blown-out orange brows and clipped irises.
    if (assemble::IsFaceInkShader(mat.shader)) {
        float r = look.diffuse.x, g = look.diffuse.y, b = look.diffuse.z;
        if (mat.texture >= 0 && static_cast<size_t>(mat.texture) < scene.textures.size() &&
            assemble::TextureIsWhiteMask(scene.textures[static_cast<size_t>(mat.texture)])) {
            for (const auto& pr : mat.props)
                if (pr.first == "_Color") { r = pr.second.x; g = pr.second.y; b = pr.second.z; break; }
        }
        look.diffuse = {r, g, b, look.diffuse.w};
        look.ambient = {r * kMmdBakedAmbient, g * kMmdBakedAmbient, b * kMmdBakedAmbient};
    }
    // The face skin is a white base mask in the card's MaterialEditor face texture; the game tints it with
    // the material's _Color (the body skin colour). The bake leaves that base white, so the MMD/PMX face was
    // white while the body was pink. Move the skin colour into the material, keeping the skin's own lighting.
    const bool faceSkin = assemble::IsFaceSkinMaterial(mat);
    if (faceSkin && mat.texture >= 0 && static_cast<size_t>(mat.texture) < scene.textures.size() &&
        assemble::TextureIsNeutralSkin(scene.textures[static_cast<size_t>(mat.texture)])) {
        for (const auto& pr : mat.props)
            if (pr.first == "_Color") {
                look.diffuse.x = pr.second.x; look.diffuse.y = pr.second.y; look.diffuse.z = pr.second.z;
                break;
            }
    }
    // The face's painted layers (eyes, eye whites, brows, eyelines, nose line: the toon_eye* / toon_nose shaders) and see-through lenses
    // neither cast nor take shadow and get no edge, like the eyes of hand-made PMX models; everything else gets MikuMikuDance's ground
    // shadow, casts and receives self-shadow and has an edge, as those models do (without the flags MMD drew no shadow at all).
    const bool overlay = mat.shader.find("toon_") != std::string::npos, lens = mat.shader.find("glasses") != std::string::npos;
    const bool tooth = IsTooth(mat);
    // Transparent (alpha) materials blend over what is behind them. They still belong to the model's silhouette and its cast shadow:
    // MikuMikuDance's ground shadow and shadow map use the geometry, and a mesh shaped like the visible garment or hair gives the right
    // shape. What such a material may not do is receive the self-shadow: MMD multiplies the map over its texture, and a see-through
    // garment then reads as one solid dark shape (the underpants / swimsuit / lace looked like a shadow). So receive stays off.
    // A material whose texture's alpha actually cuts texels (the stocking's lace) is transparent too: MMD does not test alpha for an
    // opaque material, so the cut texels would draw black; in the transparent pass its binary alpha works as the cutout it is.
    // The opaque shader family is the exception on both counts: the game draws it opaque, and its garments' textures often carry
    // stray low-alpha texels (the baker skips the KKS Koikano clothes, so nothing normalises them) — the shader discards nothing.
    // Marking it transparent is what turned shirts, skirts and dresses into see-throughs in MMD mode; only real cutouts, authored
    // alpha textures and translucent-shader materials stay transparent.
    // The game ignores texture alpha for the opaque shader family and for the character's own skin (KK/KKS).
    // Its runtime-built skin texture carries a coverage mask, not transparency: the face must stay in MMD's opaque
    // pass or it loses depth writes and the back of the head shows through it.
    const bool ignoresAlpha = assemble::IgnoresTextureAlpha(scene, mat);
    const bool alphaCutout = !ignoresAlpha && HasAlphaCutout(scene, mat);
    // An alpha shader over a fully opaque source texture (e.g. a mod's main_alpha outfit) is an
    // alpha cutout: the game discards below _Cutoff but writes depth for what remains, so the
    // garment is solid. MMD has no alpha test in its opaque pass, so an alpha-blended material
    // would let the interior lining and body show through — export it opaque instead.
    const bool opaqueTexture = mat.texture >= 0 && static_cast<size_t>(mat.texture) < scene.textures.size() &&
                               assemble::TextureIsFullyOpaque(scene.textures[static_cast<size_t>(mat.texture)]);
    // An alpha-test material whose mesh never samples a discarded texel is solid: its sub-255 alpha is a tint the
    // game's test passes, not translucency. MMD blended it (0.99) and let the stage show through the tights.
    // Shared with the viewer's texture preparation so both paths agree on this material.
    const bool alphaTestSolid = IsAlphaTestSolid(scene, mat);
    // The face paints (eye white, iris, lashes, brows, nose line) are decals the game composites in its
    // transparent queue with ZWrite off, in queue order - the iris over the white. MMD keeps no such
    // order unless the materials are in its transparent pass: an OPAQUE eye white writes depth and cuts
    // the iris wherever the eyeball curves in front of it (the pupil lost its top half under the lid).
    // A face-ink material the game composites therefore stays transparent, exactly like the iris, in MMD.
    // (DanceXR still renders it opaque: an opaque-texture eye white keeps its name out of the transparent
    // keyword below, so DanceXR keeps it in its opaque Eyes category and out of the transparent depth prepass.)
    const bool faceInkOverlay = assemble::IsFaceInkShader(mat.shader) && assemble::EffectiveRenderQueue(scene, mat) >= 2450;
    const bool transparent = !ignoresAlpha && (mat.translucent || alphaCutout || (mat.alpha && !opaqueTexture && !alphaTestSolid) || faceInkOverlay);
    if (transparent) look.diffuse.w = 0.99f;  // an authored alpha texture or an alpha cutout needs the material below 1 so MikuMikuDance keeps it in its transparent pass
    look.drawFlags = mat.doubleSided || tooth ? 0x01 : 0x00;   // teeth: seen from inside a mouth, a single-sided mesh can face away from the camera
    // A mesh cut to a shape by its texture (HasCutout): MMD's shadow map and edge use the whole mesh, so they would draw the cut-away part
    // (as dark shapes round the armour of a MaterialEditor-built outfit). It keeps receiving shadow on its visible texels.
    const bool cutout = HasCutout(scene, mat);
    // A mesh modelled as two co-located layers (an outer and an inner surface sharing one vertex grid): MikuMikuDance's edge draws back
    // faces pushed outward, so it draws the inner layer pushed through the outer one. On a flat garment that covered it in the edge colour
    // (the underpants went flat grey); on hair strands it pokes the inner layer out through the outer one and through the body beside it,
    // which reads as hair clipping back-to-front. Such a mesh gets no edge; its texture still shows. Single-layer meshes (the skirt) keep theirs.
    const bool innerLayer = HasInnerLayer(scene, mat);
    const bool hair = mat.shader.find("hair") != std::string::npos;
    // The ground shadow is the model's silhouette: every visible material takes part, including cloth, hair, shoes, accessories, see-through
    // fabric and cut-out items. Without this a clothed character cast only the body's shadow - a bald, body-shaped shadow - because the
    // garment and hair materials had no ground-shadow flag at all.
    if (!overlay && !lens) look.drawFlags |= 0x02;
    // Self-shadow casters: the same geometry feeds the depth map, so the hair and the clothes shadow the body and each other. A mesh cut to
    // a shape is the exception: MMD draws its whole mesh into the map, so the cut-away part would darken the body as a slab (the black
    // shapes round a MaterialEditor-built armour).
    if (!overlay && !lens && !cutout) look.drawFlags |= 0x04;
    // Self-shadow receive: skipped for transparent cloth (see above) and for an outfit garment. A cape or jacket panel that touches the
    // body is turned inside out where it clips, and receiving the depth map there paints dark bands; the baked ambient/toon shade already
    // carries the folds. The garment still casts its own shadow and receives the ground shadow.
    if (!overlay && !lens && (cutout || (!transparent && !outfitGarment))) look.drawFlags |= 0x08;
    // Hair gets no edge: the game's outline width for hair is mostly 0, and MMD's fixed 0.6 edge, drawn in the card's dark outline colour,
    // covers these thin strands and reads as a second, black, shaggy hair over the real one (in the viewer there is no such outline, so the
    // hair there is purple and clean). Its shading still comes from the toon ramp and the sphere gloss below. Garments get no edge for the
    // same reason (back faces pushed through the cloth: the black slices).
    if (!overlay && !lens && !tooth && !cutout && !innerLayer && !hair && !outfitGarment) look.drawFlags |= 0x10;
    // The edge: MMD draws the back faces pushed outwards in one colour. A dark game outline colour (the card's hair line) is kept; the
    // game's light default (0.5 grey) darkens the surface it rings, so it is applied to the texture's mean colour (a skin edge is a
    // dark skin tone, never the white rim a light colour made round hair strands lying on the face).
    Vec3 e = mat.outlineColor;
    if (0.3f * e.x + 0.59f * e.y + 0.11f * e.z >= 0.3f) {
        const Vec3 m = MeanColour(scene, mat);
        e = {e.x * m.x, e.y * m.y, e.z * m.z};
    }
    look.edgeColor = {e.x, e.y, e.z, 1.0f};
    look.edgeSize = 0.6f;   // the hand-made reference models' 0.6; the game's own outline widths are not material data (mostly 0)
    // Sphere maps, the gloss MMD models carry instead of specular, chosen from the material itself: the teeth get roundness (multiply), any
    // hair shader the anime ring highlight, and any other surface the game gives a highlight (_SpecularColor x _SpecularPower) a soft add-gloss
    // as strong as that highlight. Skin, the face's layers, lenses and lit bakes get none.
    const bool skin = mat.shader.find("skin") != std::string::npos;
    const float gloss = 0.3f * mat.specular.x + 0.59f * mat.specular.y + 0.11f * mat.specular.z;
    if (tooth) look.sphere = 1;
    // Hair is always marked bakedLit by BakeShaderTextures (thisLit = lit || IsHairShaderFamily). The old
    // !mat.bakedLit guard therefore made this branch unreachable for every successfully baked hair material:
    // the PMX got no sphere map at all and MMD showed the flat baked colour with no ring highlight. A hair
    // bake only contains the shader's view-independent colour - the anisotropic strand highlight is a
    // normal/view-dependent term that cannot be captured in UV space - so the ring has to come from the
    // sphere map regardless of bakedLit. Keep the guard for the generic gloss sphere: that one would add
    // a second, broad sheen on top of a lit bake (skin, face, lit garments).
    else if (!overlay && !lens && hair) { look.sphere = 3; look.sphereStrength = 0.15f; }
    else if (!mat.bakedLit && !overlay && !lens && !skin && gloss * 0.25f >= 0.02f) { look.sphere = 2; look.sphereStrength = std::min(0.25f, gloss * 0.25f); }
    // A co-located lining layer faces into its garment (the outward-facing twin is reversed at export; an inward-facing one already
    // does). Both are written single-sided so they are culled from outside and never cover the outer layer. An ambiguous twin
    // (mixed winding) keeps its authored draw flags untouched - we never guess.
    if (innerLayer_ == kLiningOutward || innerLayer_ == kLiningInward) look.drawFlags &= ~0x01;
    return look;
}

std::vector<char> MmdGarmentMaterials(const assemble::Scene& scene) {
    std::vector<char> garment(scene.materials.size(), 0);
    for (const auto& part : scene.parts) {
        const bool outfit = part.garment || part.group == "Outfit";
        for (int mi : part.meshes) {
            if (mi < 0 || static_cast<size_t>(mi) >= scene.meshes.size()) continue;
            for (const auto& sm : scene.meshes[static_cast<size_t>(mi)].submeshes) {
                if (sm.material < 0 || static_cast<size_t>(sm.material) >= garment.size()) continue;
                if (outfit) { garment[static_cast<size_t>(sm.material)] = 1; continue; }
                // A garment prefab worn in an accessory slot without the AccessoryClothes component (the
                // base-game pants/skirt sets do this) still uses the game's garment shader. Treat it as a
                // garment so MMD does not draw the material's dark-red edge as a stripe down the legs.
                if (part.group == "Accessories") {
                    const auto& mat = scene.materials[static_cast<size_t>(sm.material)];
                    if (mat.shader.find("main_opaque") != std::string::npos || mat.shader.find("main_clothes") != std::string::npos)
                        garment[static_cast<size_t>(sm.material)] = 1;
                }
            }
        }
    }
    return garment;
}

// An opaque submesh and a translucent one cover the same surface (nearly all triangles shared positionally) inside one mesh: the
// game's "studio" shell pattern. The lining verdict is decided from the twin's winding relative to its opaque sibling's (per matched
// triangle), never from the twin's own normals: a twin wound the same way as the opaque sibling is the covering shell and is exported
// reversed (so it faces into the garment); a twin wound the opposite way is already the interior lining and is kept as authored.
// Both cases are written single-sided, so the opaque layer wins the outside view; from inside the garment the twin is the interior lining.
//
// The verdict is deliberately conservative: orientation is established only from the twin's winding relative to its sibling's (per matched
// triangle, uniform or mixed). Co-located geometry alone cannot say which side an author intended as the interior - a layer whose relative
// winding is mixed therefore gets no treatment at all: ambiguous, preserve original behaviour exactly (never guess).
// Diagnostic dump for the lining classifier (CARDBRIDGE_LINT_LINING=1): every candidate pair with its counts and
// verdict, so an export can be audited without a debugger.
static bool LintLining() { static const bool on = std::getenv("CARDBRIDGE_LINT_LINING") != nullptr; return on; }

std::vector<char> ColocatedLinings(const assemble::Scene& scene) {
    std::vector<char> out(scene.materials.size(), kLiningNone);
    struct Key {
        int64_t x = 0, y = 0, z = 0;
        bool operator<(const Key& o) const { return x < o.x || (x == o.x && (y < o.y || (y == o.y && z < o.z))); }
        bool operator==(const Key& o) const { return x == o.x && y == o.y && z == o.z; }
    };
    for (const auto& mesh : scene.meshes) {
        struct Sub {
            int material = -1;
            std::vector<Key> keys;          // one Key per triangle, the centroid
            std::vector<float> gx, gy, gz;  // the triangle's geometric normal (unnormalised), for the sibling-relative winding sign
            std::vector<char> facing;       // per triangle: +1 winds with its authored normal (faces outward), -1 against (faces inward), 0 degenerate
        };
        std::vector<Sub> subs;
        for (const auto& sm : mesh.submeshes) {
            Sub s;
            s.material = sm.material;
            const auto& V = mesh.vertices;
            s.keys.reserve(sm.indices.size() / 3);
            s.gx.reserve(sm.indices.size() / 3); s.gy.reserve(sm.indices.size() / 3); s.gz.reserve(sm.indices.size() / 3);
            s.facing.reserve(sm.indices.size() / 3);
            for (size_t i = 0; i + 2 < sm.indices.size(); i += 3) {
                const size_t ia = sm.indices[i], ib = sm.indices[i + 1], ic = sm.indices[i + 2];
                if (ia >= V.size() || ib >= V.size() || ic >= V.size()) continue;   // malformed mesh: never read out of bounds
                const auto& a = V[ia].pos, &b = V[ib].pos, &c = V[ic].pos;
                s.keys.push_back({std::llround((a.x + b.x + c.x) / 3.0 * 1000.0), std::llround((a.y + b.y + c.y) / 3.0 * 1000.0),
                                  std::llround((a.z + b.z + c.z) / 3.0 * 1000.0)});
                const auto& na = V[ia].normal, &nb = V[ib].normal, &nc = V[ic].normal;
                // geometric winding (b-a)x(c-a) vs the authored normals: which side of the surface is its authored front?
                const float ux = b.x - a.x, uy = b.y - a.y, uz = b.z - a.z, vx = c.x - a.x, vy = c.y - a.y, vz = c.z - a.z;
                const float gx = uy * vz - uz * vy, gy = uz * vx - ux * vz, gz = ux * vy - uy * vx;
                s.gx.push_back(gx); s.gy.push_back(gy); s.gz.push_back(gz);
                const float d = gx * (na.x + nb.x + nc.x) + gy * (na.y + nb.y + nc.y) + gz * (na.z + nb.z + nc.z);
                s.facing.push_back(d > 1e-12f ? 1 : (d < -1e-12f ? -1 : 0));
            }
            // keep keys, facing and the cross products aligned when sorted by key
            std::vector<size_t> ord(s.keys.size());
            for (size_t i = 0; i < ord.size(); ++i) ord[i] = i;
            std::sort(ord.begin(), ord.end(), [&](size_t x, size_t y) { return s.keys[x] < s.keys[y]; });
            std::vector<Key> sk; std::vector<char> sf; std::vector<float> ps, py, pz;
            sk.reserve(s.keys.size()); sf.reserve(s.facing.size());
            ps.reserve(s.gx.size()); py.reserve(s.gy.size()); pz.reserve(s.gz.size());
            for (size_t i : ord) { sk.push_back(s.keys[i]); sf.push_back(s.facing[i]); ps.push_back(s.gx[i]); py.push_back(s.gy[i]); pz.push_back(s.gz[i]); }
            s.keys.swap(sk);
            s.facing.swap(sf);
            s.gx.swap(ps); s.gy.swap(py); s.gz.swap(pz);
            subs.push_back(std::move(s));
        }
        for (size_t i = 0; i < subs.size(); ++i) {
            for (size_t j = i + 1; j < subs.size(); ++j) {
                if (subs[i].material == subs[j].material) continue;
                const size_t ni = subs[i].keys.size(), nj = subs[j].keys.size();
                if (ni < 40 || nj < 40) continue;
                size_t common = 0, ia2 = 0, jb2 = 0;
                while (ia2 < ni && jb2 < nj) {
                    if (subs[i].keys[ia2] < subs[j].keys[jb2]) ++ia2;
                    else if (subs[j].keys[jb2] < subs[i].keys[ia2]) ++jb2;
                    else { ++common; ++ia2; ++jb2; }
                }
                if (common * 100 < std::min(ni, nj) * 85) continue;   // fewer than 85% of the smaller multiset shared: not co-located
                const auto& ma = scene.materials[static_cast<size_t>(subs[i].material)];
                const auto& mb = scene.materials[static_cast<size_t>(subs[j].material)];
                // Only a genuinely blended material can be a see-through lining. An alpha-test
                // cutout (alpha-named but depth-writing, e.g. a MaterialEditor studio-alpha jacket
                // that falls back to main_alpha) is a solid garment, not a lining: treating it as
                // one reverses its winding and culls its front faces, so the layer underneath shows
                // through in rectangles.
                const bool aTr = ma.translucent, bTr = mb.translucent;
                if (aTr == bTr) continue;   // exactly one translucent sibling: it is the lining candidate
                const Sub& outer = aTr ? subs[j] : subs[i];   // the opaque sibling (unchanged at export)
                const Sub& inner = aTr ? subs[i] : subs[j];   // the translucent twin (the lining)
                const int matLin = aTr ? subs[i].material : subs[j].material;
                size_t aligned = 0, opposed = 0;
                // Orientation is read off the twin's winding relative to its sibling's, counted over the matched triangles only
                // (aligned = the two submeshes wind the same way about the shared surface; opposed = the twin winds the other way).
                size_t mi2 = 0, mj2 = 0;
                while (mi2 < inner.keys.size() && mj2 < outer.keys.size()) {
                    if (inner.keys[mi2] < outer.keys[mj2]) { ++mi2; continue; }
                    if (outer.keys[mj2] < inner.keys[mi2]) { ++mj2; continue; }
                    const float d = inner.gx[mi2] * outer.gx[mj2] + inner.gy[mi2] * outer.gy[mj2] + inner.gz[mi2] * outer.gz[mj2];
                    if (d > 1e-12f) ++aligned;
                    else if (d < -1e-12f) ++opposed;
                    ++mi2; ++mj2;
                }
                const size_t matched = aligned + opposed;
                char verdict;
                if (matched == 0) verdict = kLiningAmbiguous;             // degenerate triangles: fall back, do not guess
                else if (aligned * 20 >= matched * 19) verdict = kLiningOutward;   // >=95% wound like the sibling: the cover, reversed at export
                else if (opposed * 20 >= matched * 19) verdict = kLiningInward;     // >=95% wound opposite the sibling: the interior lining as authored, kept
                else verdict = kLiningAmbiguous;                            // mixed: never guess
                if (LintLining()) {
                    size_t degenerate = 0, ownOutward = 0, ownInward = 0, mo = 0, mt = 0;
                    while (mo < inner.keys.size() && mt < outer.keys.size()) {
                        if (inner.keys[mo] < outer.keys[mt]) { ++mo; continue; }
                        if (outer.keys[mt] < inner.keys[mo]) { ++mt; continue; }
                        if (inner.facing[mo] > 0) ++ownOutward; else if (inner.facing[mo] < 0) ++ownInward; else ++degenerate;
                        ++mo; ++mt;
                    }
                    const auto& ma = scene.materials[static_cast<size_t>(outer.material)];
                    const auto& mb = scene.materials[static_cast<size_t>(inner.material)];
                    std::fprintf(stderr,
                        "lining pair mesh='%s' opaque mat %d '%s' tri %zu | translucent mat %d '%s' tri %zu | common %zu (%.1f%% of smaller, %.1f%% of larger) | matched %zu (aligned %zu opposed %zu; own-normals outward %zu inward %zu degenerate %zu) | verdict %d\n",
                        mesh.name.c_str(), outer.material, ma.name.c_str(), outer.keys.size(), inner.material, mb.name.c_str(), inner.keys.size(), common,
                        common * 100.0 / (outer.keys.size() < inner.keys.size() ? outer.keys.size() : inner.keys.size()),
                        common * 100.0 / (outer.keys.size() < inner.keys.size() ? inner.keys.size() : outer.keys.size()),
                        matched, aligned, opposed, ownOutward, ownInward, degenerate, static_cast<int>(verdict));
                }
                const size_t mv = static_cast<size_t>(matLin);
                if (out[mv] == kLiningNone) out[mv] = verdict;
                else if (out[mv] != verdict) out[mv] = kLiningAmbiguous;    // inconsistent across meshes: never guess
            }
        }
    }
    return out;
}

assemble::SceneTexture MmdSphereImage(const MmdLook& look) {
    constexpr int kS = 64;
    assemble::SceneTexture t;
    const int pct = static_cast<int>(std::lround(look.sphereStrength * 100.0f));
    t.name = look.sphere == 1 ? "sphere_tooth" : (look.sphere == 3 ? "sphere_hair_" : "sphere_gloss_") + std::to_string(pct);
    t.width = t.height = kS;
    t.rgba.resize(static_cast<size_t>(kS) * kS * 4);
    // u right, v up, z toward the camera: the normal as MMD looks the sphere up (its view-space x and y).
    const float lx = look.sphere == 1 ? -0.35f : 0.35f, ly = look.sphere == 1 ? 0.45f : 0.55f, lz = look.sphere == 1 ? 0.82f : 0.75f;
    const float ln = std::sqrt(lx * lx + ly * ly + lz * lz);
    for (int y = 0; y < kS; ++y)
        for (int x = 0; x < kS; ++x) {
            const float u = (static_cast<float>(x) + 0.5f) / kS * 2.0f - 1.0f, v = 1.0f - (static_cast<float>(y) + 0.5f) / kS * 2.0f;
            const float r2 = std::min(1.0f, u * u + v * v), z = std::sqrt(1.0f - r2);
            const float d = std::max(0.0f, (u * lx + v * ly + z * lz) / ln);
            float g;
            if (look.sphere == 1) g = 0.62f + 0.38f * d;   // teeth: bright toward the upper left front, 0.62 at the grazing edge
            else if (look.sphere == 3) g = look.sphereStrength * std::exp(-((v - 0.45f) / 0.12f) * ((v - 0.45f) / 0.12f)) * (1.0f - std::min(1.0f, u * u));   // a band across the upper head
            else g = look.sphereStrength * std::pow(d, 12.0f);   // a soft highlight toward MMD's light (upper right, front)
            uint8_t* px = &t.rgba[(static_cast<size_t>(y) * kS + static_cast<size_t>(x)) * 4];
            px[0] = px[1] = px[2] = static_cast<uint8_t>(std::min(255.0f, 255.0f * g + 0.5f));
            px[3] = 255;
        }
    return t;
}

std::vector<std::string> ValidateScene(const assemble::Scene& scene) {
    std::vector<std::string> out;
    auto add = [&](const std::string& s) { if (out.size() < 200) out.push_back(s); };
    const int nb = static_cast<int>(scene.bones.size()), nt = static_cast<int>(scene.textures.size()), nm = static_cast<int>(scene.materials.size());
    for (size_t i = 0; i < scene.textures.size(); ++i) {
        const auto& t = scene.textures[i];
        if (t.width <= 0 || t.height <= 0 || t.rgba.size() != static_cast<size_t>(t.width) * static_cast<size_t>(t.height) * 4)
            add("texture " + std::to_string(i) + " '" + t.name + "' has pixel data that does not match its size");
    }
    for (size_t i = 0; i < scene.materials.size(); ++i) {
        const auto& m = scene.materials[i];
        if (m.texture >= nt) add("material '" + m.name + "' names texture " + std::to_string(m.texture) + " of " + std::to_string(nt));
        for (const auto& tb : m.texProps)
            if (tb.texture >= nt) add("material '" + m.name + "' binds " + tb.name + " to texture " + std::to_string(tb.texture) + " of " + std::to_string(nt));
    }
    // The body's height (head part's top) is the yardstick for "far outside".
    float headTop = 0;
    for (const auto& p : scene.parts)
        if (p.id == "head")
            for (int mi : p.meshes)
                for (const auto& v : scene.meshes[static_cast<size_t>(mi)].vertices) headTop = std::max(headTop, v.pos.y);
    for (const auto& part : scene.parts) {
        if (!part.includeInExport) continue;
        float lo = 1e30f, hi = -1e30f;
        for (int mi : part.meshes) {
            const auto& mesh = scene.meshes[static_cast<size_t>(mi)];
            for (size_t v = 0; v < mesh.vertices.size(); ++v) {
                const auto& sv = mesh.vertices[v];
                if (!std::isfinite(sv.pos.x) || !std::isfinite(sv.pos.y) || !std::isfinite(sv.pos.z)) { add("part " + part.id + " mesh '" + mesh.name + "' vertex " + std::to_string(v) + " is not finite"); break; }
                lo = std::min(lo, sv.pos.y);
                hi = std::max(hi, sv.pos.y);
                float wsum = 0;
                for (int k = 0; k < 4; ++k) {
                    wsum += sv.weight[k];
                    if (sv.weight[k] > 0 && (sv.bone[k] < 0 || sv.bone[k] >= nb)) { add("part " + part.id + " mesh '" + mesh.name + "' vertex " + std::to_string(v) + " uses bone " + std::to_string(sv.bone[k]) + " of " + std::to_string(nb)); v = mesh.vertices.size(); break; }
                }
                if (v < mesh.vertices.size() && std::fabs(wsum - 1.0f) > 1e-3f) { add("part " + part.id + " mesh '" + mesh.name + "' vertex " + std::to_string(v) + " weights sum to " + std::to_string(wsum)); break; }
            }
            for (const auto& sub : mesh.submeshes) {
                if (sub.material < 0 || sub.material >= nm) add("part " + part.id + " mesh '" + mesh.name + "' has a submesh with material " + std::to_string(sub.material) + " of " + std::to_string(nm));
                if (sub.indices.size() % 3 != 0) add("part " + part.id + " mesh '" + mesh.name + "' has an index count that is not a multiple of 3");
                for (uint32_t ix : sub.indices)
                    if (ix >= mesh.vertices.size()) { add("part " + part.id + " mesh '" + mesh.name + "' has a triangle index outside its vertices"); break; }
            }
        }
        if (headTop > 0 && lo <= hi && part.id != "body" && !part.underPiece) {
            if (hi > headTop * 1.25f) add("part " + part.id + " reaches " + std::to_string(hi) + " above the floor, the head ends at " + std::to_string(headTop) + " (transform applied twice?)");
            if (lo < -0.15f * headTop) add("part " + part.id + " reaches " + std::to_string(lo) + " below the floor");
        }
    }
    return out;
}

nlohmann::json BuildManifest(const assemble::Scene& scene, const card::Card& card, const ExportOptions& opt,
                             const std::string& pmxFile, const std::vector<std::string>& textureFiles,
                             const std::vector<std::pair<int, int>>& range, const std::vector<std::string>& morphNames) {
    using nlohmann::json;
    json j;
    j["schema_version"] = 1;
    j["tool"] = {{"name", "cardbridge"}, {"version", CARDBRIDGE_VERSION}, {"author", CARDBRIDGE_AUTHOR}};
    j["input"] = {{"filename", fileio::FileName(card.path)}, {"kind", "koikatsu_character_card"}, {"sha256", card.sha256},
                  {"family", card::FamilyName(card.family)}, {"marker", card.marker}, {"format_version", card.formatVersion}};
    j["character"] = {{"name", scene.name}, {"outfit", opt.outfit}};
    j["game_adapter"] = "koikatsu";
    if (card.hasClothing)
        j["added_outfit"] = {{"name", card.clothingName}, {"file", fileio::FileName(card.clothingPath)}, {"outfit", card.clothingOutfit}};
    // The proportion-correction layer (optional). Recorded even when empty, so a reader can always tell faithful from corrected.
    {
        const assemble::ProportionLayer& layer = opt.correctionLayer;
        json corrections = json::array();
        for (const assemble::CorrectionOp& o : layer.ops) {
            json entry;
            entry["kind"] = o.kind;
            if (o.kind == assemble::kBoneScale) {
                entry["bone"] = o.bone;
                entry["scale"] = {o.scaleMul.x, o.scaleMul.y, o.scaleMul.z};
            } else {
                entry["index"] = o.index;
                entry["value"] = o.value;
            }
            entry["label"] = o.label;
            entry["why"] = o.why;
            entry["safety"] = o.safety;
            entry["scope"] = o.scope;
            entry["origin"] = o.origin;
            if (o.hasLength) entry["length"] = o.length;
            corrections.push_back(std::move(entry));
        }
        j["proportions"] = {{"active", layer.enabled && !layer.ops.empty()}, {"enabled", layer.enabled}, {"ops", std::move(corrections)}};
    }
    if (!opt.bodyTransferJson.empty()) {
        try { j["bodyTransfer"] = json::parse(opt.bodyTransferJson); }
        catch (const std::exception&) { j["bodyTransfer"] = {{"error", "invalid transfer spec"}}; }
    }
    // The jiggle settings this export used, with the numbers they derive: what the viewer previews and what MikuMikuDance plays.
    {
        const assemble::JiggleSettings s = assemble::SanitizeJiggleSettings(opt.jiggle);
        json deriv;
        deriv["angular_frequency_rad_s"] = assemble::JiggleAngularFrequency(s);
        deriv["damping_ratio"] = assemble::JiggleDampingRatio(s);
        deriv["static_sag_m"] = assemble::JiggleStaticSagMeters(s);
        deriv["pmx_damping_root"] = assemble::JigglePmxDamping(s, s.mass);
        deriv["max_displacement_m"] = {{"x", assemble::JiggleMaxDisplacement(s, 0)}, {"y", assemble::JiggleMaxDisplacement(s, 1)}, {"z", assemble::JiggleMaxDisplacement(s, 2)}};
        deriv["joint_range_bust_rad"] = {{"x", assemble::JiggleJointRange(s, true, 0)}, {"y", assemble::JiggleJointRange(s, true, 1)}, {"z", assemble::JiggleJointRange(s, true, 2)}};
        deriv["joint_range_butt_rad"] = {{"x", assemble::JiggleJointRange(s, false, 0)}, {"y", assemble::JiggleJointRange(s, false, 1)}, {"z", assemble::JiggleJointRange(s, false, 2)}};
        j["jiggle"] = {{"preset", assemble::JigglePresetName(assemble::MatchJigglePreset(s))},
                       {"bust", opt.jiggleBust}, {"butt", opt.jiggleButt},
                       {"settings", {{"mass", s.mass}, {"stiffness", s.stiffness}, {"damping", s.damping}, {"gravity", s.gravity},
                                     {"amplitude_vertical", s.amplitudeVertical}, {"amplitude_horizontal", s.amplitudeHorizontal},
                                     {"amplitude_depth", s.amplitudeDepth}, {"rotation_strength", s.rotationStrength},
                                     {"strength", s.strength}, {"simulation_hz", s.simulationHz}}},
                       {"derived", std::move(deriv)}};
        json candidates = json::array();
        for (const auto& c : opt.braClassification.candidates) {
            json notes = json::array();
            for (const auto& n : c.notes) notes.push_back(n);
            candidates.push_back({{"garment", c.part}, {"verdict", assemble::GarmentSupportVerdictName(c.verdict)},
                                  {"confidence", c.confidence}, {"evidence", std::move(notes)}});
        }
        json diagnostics = json::array();
        for (const auto& d : opt.braClassification.diagnostics) diagnostics.push_back(d);
        j["jiggle"]["bra_aware"] = {{"enabled", opt.braAwarePhysics},
                                    {"applied", opt.braAwarePhysics && opt.physics && opt.jiggleBust && opt.braClassification.supportiveBra},
                                    {"diagnostics", std::move(diagnostics)},
                                    {"candidates", std::move(candidates)}};
        if (opt.braAwarePhysics && opt.physics && opt.jiggleBust && opt.braClassification.supportiveBra) {
            const assemble::JiggleSettings bs = assemble::SupportedBraJiggle(s);
            j["jiggle"]["bra_aware"]["supported_settings"] = {
                {"mass", bs.mass}, {"stiffness", bs.stiffness}, {"damping", bs.damping}, {"gravity", bs.gravity},
                {"amplitude_vertical", bs.amplitudeVertical}, {"amplitude_horizontal", bs.amplitudeHorizontal},
                {"amplitude_depth", bs.amplitudeDepth}, {"rotation_strength", bs.rotationStrength},
                {"strength", bs.strength}, {"simulation_hz", bs.simulationHz}};
        }
    }
    if (opt.materialWorkbench.is_object()) {
        nlohmann::json wb = opt.materialWorkbench;
        if (!wb.contains("file") && !opt.materialFile.empty()) wb["file"] = fileio::FileName(opt.materialFile);
        j["material_workbench"] = std::move(wb);
    } else if (!opt.materialFile.empty()) {
        j["material_workbench"] = {{"file", fileio::FileName(opt.materialFile)}};
    }
    j["provenance"] = {{"asset_library", opt.assetLibrary}, {"mods_folder", opt.modsFolder}};
    j["export"] = {{"format", "pmx"}, {"file", pmxFile}, {"scale", opt.scale}, {"axes", "y-up, left-handed"}, {"facing", opt.faceMinusZ ? "-z" : "+z"},
                   {"uv", "v flipped to top-left origin"}, {"texture_mode", "copy_required_textures"}, {"textures_dir", "textures"}};

    json parts = json::array();
    size_t allResolved = 0, expected = 0;
    for (size_t i = 0; i < scene.parts.size(); ++i) {
        const auto& p = scene.parts[i];
        json jp;
        jp["id"] = p.id;
        jp["label"] = p.label;
        jp["group"] = p.group;
        jp["category"] = p.category;
        jp["source_item_id"] = p.sourceItemId;
        jp["property"] = p.property;
        jp["visible_in_preview"] = p.visibleInPreview;
        jp["include_in_export"] = p.includeInExport;
        if (p.fromClothing) jp["from_clothing"] = true;
        if (p.underPiece) { jp["under_piece_of"] = p.underOf; jp["covered_by"] = p.coveredBy; }
        if (p.underPieceAreola) jp["under_piece_areola"] = true;
        if (p.startHidden) jp["start_hidden"] = true;
        if (p.nudeSwitch) jp["nude_switch"] = true;
        jp["asset_status"] = p.status;
        if (!p.detail.empty()) jp["detail"] = p.detail;
        if (!p.bundle.empty()) jp["bundle"] = p.bundle;
        if (!p.modGuid.empty())
            jp["mod"] = {{"guid", p.modGuid}, {"name", p.modName}, {"version", p.modVersion}, {"author", p.modAuthor},
                         {"file", fileio::FileName(p.modPath)}};
        if (p.id.find(".shoes") != std::string::npos) {
            // Provenance for Stiletto heel reconstruction (section 4): which config, which
            // slot and which list-name it matched, or "geometry" when no config supplied it.
            jp["heel"] = {{"list_name", p.listName}, {"has_config", p.hasHeelConfig}, {"source", p.heelConfigSource},
                          {"ankle_deg", p.heelAnkleDeg}, {"leg_deg", p.heelLegDeg}, {"toe_deg", p.heelToeDeg},
                          {"height_m", p.heelHeightMeters}, {"shoe_scale", {p.heelShoeScaleX, p.heelShoeScaleY, p.heelShoeScaleZ}},
                          {"shoe_angle_deg", p.heelShoeAngleDeg}, {"shoe_translate_y", p.heelShoeTranslateY},
                          {"shoe_translate_z", p.heelShoeTranslateZ}, {"shoe_shear_y", p.heelShoeShearY}, {"shoe_shear_z", p.heelShoeShearZ}};
        }
        size_t verts = 0, tris = 0;
        for (int mi : p.meshes) {
            verts += scene.meshes[static_cast<size_t>(mi)].vertices.size();
            for (const auto& s : scene.meshes[static_cast<size_t>(mi)].submeshes) tris += s.indices.size() / 3;
        }
        jp["meshes"] = p.meshes.size();
        jp["vertices"] = verts;
        jp["triangles"] = tris;
        if (i < range.size() && range[i].second > 0)
            jp["pmx_materials"] = {{"first", range[i].first}, {"count", range[i].second}};
        parts.push_back(std::move(jp));
        if (p.id != "body") {
            ++expected;
            if (p.status == "resolved-base" || p.status == "resolved-mod") ++allResolved;
        }
    }
    j["parts"] = std::move(parts);
    j["morphs"] = morphNames;
    // Facial features are reported from the source textures, each on its own: a card with nostrils but no nose line
    // reports exactly that, and neither feature is ever inferred from the other's presence.
    const auto& ff = scene.facialFeatures;
    j["facial_features"] = {{"nose_line", ff.noseLine}, {"nostrils", ff.nostrils},
                            {"upper_lip_line", ff.upperLipLine}, {"lower_lip_line", ff.lowerLipLine},
                            {"nose_ridge_detected", scene.noseRidge.detected},
                            {"nose_ridge_strength", scene.noseRidge.strength},
                            {"nose_ridge_opacity", scene.noseRidge.opacity}};

    json tex = json::array();
    for (size_t i = 0; i < scene.textures.size(); ++i) {
        const auto& t = scene.textures[i];
        tex.push_back({{"file", i < textureFiles.size() ? textureFiles[i] : std::string()}, {"name", t.name},
                       {"width", t.width}, {"height", t.height}, {"source_bundle", t.source},
                       {"pixel_fnv1a64", std::to_string(t.pixelHash)}});
    }
    j["textures"] = std::move(tex);
    j["counts"] = {{"bones", scene.bones.size()}, {"materials", scene.materials.size()}, {"textures", scene.textures.size()},
                   {"expressions", scene.expressions.size()}, {"physics_chains", scene.chains.size()}, {"colliders", scene.colliders.size()}};
    if (!scene.pose.empty() || scene.aposeApplied) {   // the pose is already in the vertices and bone positions; this says what it was
        j["pose"] = {{"a_pose", scene.aposeApplied}, {"bones", nlohmann::json::array()}};
        for (const auto& e : scene.pose)
            j["pose"]["bones"].push_back({{"bone", e.bone}, {"position", {e.pos.x, e.pos.y, e.pos.z}}, {"rotation_euler_degrees", {e.rot.x, e.rot.y, e.rot.z}}, {"scale", {e.scl.x, e.scl.y, e.scl.z}}});
    }

    json issues = json::array();
    bool anyError = false;
    for (const auto& is : scene.issues) {
        issues.push_back({{"severity", is.severity}, {"part", is.part}, {"message", is.message}});
        if (is.severity == "error") anyError = true;
    }
    j["issues"] = std::move(issues);
    std::vector<std::string> findings = ValidateScene(scene);
    j["scene_findings"] = findings;
    j["validation"] = {{"card_parse", "passed"},
                       {"scene_structure", findings.empty() ? "passed" : "findings"},
                       {"assets_resolved", allResolved == expected ? "passed" : "partial"},
                       {"scene_assembled", anyError ? "failed" : "passed"},
                       {"pmx_validated", "not_run"},
                       {"target_viewer_test", "not_run"}};
    return j;
}

// Everything the main export writes can be handed to the LOD exports so they ship byte-identical textures:
// the scene texture -> PMX texture indices (direct and alpha-solidified), the toon / sphere dedupe maps and
// the file list as written. LODs re-encode nothing and re-reference exactly these files.
struct ExportTextureReuse {
    std::vector<int> texMap, solidTexMap, opaqueTexMap, cutoutTexMap;
    std::map<std::string, int> toonFiles, sphereFiles;
    std::vector<std::string> textureFiles;
    std::vector<std::string> pmxTextures;   // model.textures as written by the main run
};

// `reuse` non-null turns the function into a LOD pass: it writes into the same folder as the main export,
// shares the textures, skips the overwrite check, the previews, the manifest and the stale-file sweep.
// `captureOut` (optional) receives everything a LOD pass needs; it is filled right after the main textures are encoded.
ExportResult ExportSceneImpl(const assemble::Scene& scene, const card::Card& card, const ExportOptions& opt,
                             const ExportTextureReuse* reuse, ExportTextureReuse* captureOut) {
    ExportResult res;
    const bool isLod = reuse != nullptr;
    auto log = [&](const std::string& s) { if (opt.log) opt.log(s); };
    auto report = [&](double frac, const std::string& stage) { if (opt.progress) opt.progress(frac, stage); };
    auto checkCancel = [&]() { if (opt.cancelled && opt.cancelled()) throw Cancelled{}; };
    std::string stem = fileio::SafeFileName(opt.baseName.empty() ? scene.name : opt.baseName);

    if (!isLod && fileio::Exists(opt.outDir) && !opt.overwrite) {
        std::vector<std::string> existing = fileio::ListFiles(opt.outDir, {".pmx", ".png", ".json"});
        if (!existing.empty())
            throw FormatError("output folder already has files: " + opt.outDir + " (use a new folder or --overwrite)");
    }
    fileio::CreateDirectories(fileio::Join(opt.outDir, "textures"));
    log("writing textures and materials");
    report(0.05, "writing textures");
    cbtime::Scope texTimer("export textures + meshes");
    // A re-export replaces the previous one: stale textures from an earlier run must not linger beside it.
    if (!isLod && opt.overwrite)
        for (const std::string& f : fileio::ListFiles(fileio::Join(opt.outDir, "textures"), {".png"})) fileio::RemoveFile(f);

    // --- textures: only those a written material uses ---------------------
    std::vector<int> texMap(scene.textures.size(), -1);   // scene texture -> pmx texture
    std::vector<int> solidTexMap(scene.textures.size(), -1);   // the same, alpha thresholded (for the item shader's cutout)
    std::vector<int> opaqueTexMap(scene.textures.size(), -1);  // the same, alpha solidified (for the game's opaque / skin shaders)
    std::vector<int> cutoutTexMap(scene.textures.size(), -1);  // the same, alpha thresholded to 0/255 (for the game's alpha-test shaders)
    if (reuse) { texMap = reuse->texMap; solidTexMap = reuse->solidTexMap; opaqueTexMap = reuse->opaqueTexMap; cutoutTexMap = reuse->cutoutTexMap; }
    pmx::Model model;
    model.name = scene.name;
    if (reuse) model.textures = reuse->pmxTextures;   // the LOD shares the main export's texture list and indices
    {   // the model information MikuMikuDance shows (it wants Windows line breaks): the tool, its author, where the model came from
        const std::string author = CARDBRIDGE_AUTHOR;   // fixed: not an option, not read from the environment
        model.nameEn = scene.name;
        model.comment = "Converted by CardBridge " CARDBRIDGE_VERSION "\r\nCardBridge by " + author + "\r\nCharacter: " + scene.name + "\r\nSource card: " + fileio::FileName(card.path);
        model.commentEn = model.comment;
    }

    {   // every scene bone, in scene order (a parent always comes before its children); the tail points at the first child
        std::vector<int> firstChild(scene.bones.size(), -1);
        for (size_t i = 0; i < scene.bones.size(); ++i) {
            const int p = scene.bones[i].parent;
            if (p >= 0 && static_cast<size_t>(p) < scene.bones.size() && firstChild[static_cast<size_t>(p)] < 0) firstChild[static_cast<size_t>(p)] = static_cast<int>(i);
        }
        for (size_t i = 0; i < scene.bones.size(); ++i) {
            const auto& b = scene.bones[i];
            pmx::Bone pb;
            pb.name = b.name;
            pb.nameEn = BoneLabelEn(b.name);
            pb.position = b.pos * opt.scale;
            pb.parent = b.parent;
            pb.tailBone = firstChild[i];
            if (IsHelperBone(b.name)) pb.flags = 0x0006;   // rotatable, translatable; not shown and not operable: a driven, shape or attach node
            model.bones.push_back(pb);
        }
    }
    std::vector<int> meshBase(scene.meshes.size(), -1);   // PMX index of each exported mesh's first vertex

    // Textures are encoded to PNG after the parts loop (below), not inline: the encoder is the CPU-heavy part of this
    // stage and every encode is independent, so it runs on the pool.
    struct PendingEncode {
        const assemble::SceneTexture* tex = nullptr;   // points into the scene (never moved)
        assemble::SceneTexture solidCopy;              // the rewritten pixels: alpha-thresholded (main_item cutout) or colour-graded (unbaked colour texture)
        std::string file;
    };
    std::vector<PendingEncode> pendingEncodes;

    std::vector<std::pair<int, int>> range(scene.parts.size(), {0, 0});
    std::vector<float> baseAlpha;   // per PMX material: its alpha before a startHidden part made it transparent
    std::vector<std::string> textureFiles(scene.textures.size());
    std::map<std::string, int> toonFiles;   // ramp bytes -> PMX texture index
    std::map<std::string, int> sphereFiles; // sphere map name -> PMX texture index
    if (reuse) {
        textureFiles = reuse->textureFiles;
        toonFiles = reuse->toonFiles;
        sphereFiles = reuse->sphereFiles;
    }
    int meshOrdinal = 0;
    const std::vector<char> garmentMaterials = MmdGarmentMaterials(scene);
    const std::vector<char> linings = ColocatedLinings(scene);
    // Accessory mats (hair accessories): during the shader bake they are marked bakedLit like the character's hair,
    // and the bake writes the accessory texture (the DXBC produced it). MMD multiplies the texture by the material
    // diffuse, so the accessory must carry a non-zero diffuse to show; the fix writes the mat's own diffuse for them
    // instead of the (0,0,0) written for the character's baked hair.
    std::set<int> accessoryMats;
    for (const auto& part : scene.parts)
        if (part.id.rfind("outfit0.acc", 0) == 0)
            for (int mi : part.meshes)
                for (const auto& sm : scene.meshes[static_cast<size_t>(mi)].submeshes)
                    if (sm.material >= 0) accessoryMats.insert(sm.material);
    for (size_t pi = 0; pi < scene.parts.size(); ++pi) {
        checkCancel();
        const auto& part = scene.parts[pi];
        if (!part.includeInExport) continue;
        range[pi].first = static_cast<int>(model.materials.size());
        // The teeth are drawn before the face: in MikuMikuDance teeth drawn after it never showed, however the mouth opened (the game's face has
        // a see-through window onto the mouth, and MMD's depth test evidently still takes it for a surface); drawn first they show through.
        std::vector<int> drawOrder = part.meshes;
        std::stable_partition(drawOrder.begin(), drawOrder.end(), [&](int mi) {
            for (const auto& sm : scene.meshes[static_cast<size_t>(mi)].submeshes) {
                const std::string& n = scene.materials[static_cast<size_t>(sm.material)].name;
                if (n.find("tooth") != std::string::npos || n.find("canine") != std::string::npos) return true;
            }
            return false;
        });
        for (int mi : drawOrder) {
            const auto& mesh = scene.meshes[static_cast<size_t>(mi)];
            uint32_t base = static_cast<uint32_t>(model.vertices.size());
            meshBase[static_cast<size_t>(mi)] = static_cast<int>(base);
            // Unity's per-material _MainTex_ST (the eye-look controller's iris placement, MaterialEditor tiling) is a
            // texture-space transform MMD/PMX cannot express: fold it into the UVs. All submeshes of a mesh must share
            // it (the eye quads are single-material meshes); a mixed mesh keeps the identity transform.
            const Vec4 mainSt = assemble::MeshMainTextureSt(scene, mesh);
            for (const auto& v : mesh.vertices) {
                pmx::Vertex pv;
                pv.position = v.pos * opt.scale;
                pv.normal = v.normal;
                pv.uv = {v.uv.x * mainSt.x + mainSt.z, 1.0f - (v.uv.y * mainSt.y + mainSt.w)};
                for (int k = 0; k < 4; ++k) { pv.bone[k] = v.bone[k]; pv.weight[k] = v.weight[k]; }
                model.vertices.push_back(pv);
            }
            int sub = 0;
            for (const auto& sm : mesh.submeshes) {
                const auto& mat = scene.materials[static_cast<size_t>(sm.material)];
                const bool garment = static_cast<size_t>(sm.material) < garmentMaterials.size() && garmentMaterials[static_cast<size_t>(sm.material)] != 0;
                const char liningCode = static_cast<size_t>(sm.material) < linings.size() ? linings[static_cast<size_t>(sm.material)] : kLiningNone;
                if (LintLining() && (mesh.name.find("botacc") != std::string::npos || mesh.name.find("bota") != std::string::npos || mesh.name.find("o_bra_a") != std::string::npos))
                    std::fprintf(stderr, "emit mesh='%s' sub=%d sm.material=%d liningCode=%d\n", mesh.name.c_str(), sub - 1, sm.material, static_cast<int>(liningCode));
                const MmdLook look = MmdMaterialLook(scene, mat, garment, liningCode, accessoryMats.count(sm.material) != 0);
                pmx::Material pm;
                pm.name = part.id + "/" + mesh.name + "#" + std::to_string(sub++);
                // A blended, alpha-masked face paint (eyeline, brow, nose line, iris) needs DanceXR's
                // transparent-only keyword in its material name: the "head/" part prefix and "eye" texture names
                // otherwise place it in DanceXR's opaque Skin/Eyes category, which ignores the texture alpha and
                // paints the whole decal rectangle (black eye sockets, thick brows, black nose). The opaque-texture
                // eye white stays unrenamed so it stays in DanceXR's opaque pass. MMD/MMDX ignore material names.
                const bool faceInkOpaqueTexture = mat.texture >= 0 && static_cast<size_t>(mat.texture) < scene.textures.size() &&
                                                  assemble::TextureIsFullyOpaque(scene.textures[static_cast<size_t>(mat.texture)]);
                if (FaceInkNeedsShadowName(mat, look.diffuse.w, faceInkOpaqueTexture)) pm.name += " shadow";
                pm.nameEn = pm.name;
                pm.memo = "part=" + part.id + "; material=" + mat.name + "; shader=" + mat.shader;
                pm.diffuse = look.diffuse;
                pm.ambient = look.ambient;
                pm.specular = look.specular;
                pm.specularPower = look.specularPower;
                pm.drawFlags = look.drawFlags;
                pm.edgeColor = look.edgeColor;
                pm.edgeSize = look.edgeSize;
                if (mat.bakedLit) {
                    // Baked textures are unlit: give them a flat white toon ramp so MMD's toon lookup does not
                    // shade the baked pixels a second time (the material's ambient and diffuse compensate the
                    // 154/255 light in MmdMaterialLook). ToonTexture dedupes it with the white face-ink ramp.
                    static const std::vector<Vec3> kWhiteRamp(assemble::kToonRows, Vec3{1.0f, 1.0f, 1.0f});
                    pm.toon = ToonTexture(kWhiteRamp, model, toonFiles, opt);
                } else if (!mat.toon.empty()) {
                    pm.toon = ToonTexture(mat.toon, model, toonFiles, opt);   // the game shader's shade, as the material's own toon ramp (bright at the top, like MMD's)
                }
                if (look.sphere > 0) { pm.sphere = SphereTexture(model, sphereFiles, opt, look); pm.sphereMode = look.sphere == 1 ? 1 : 2; }
                if (mat.texture >= 0) {
                    size_t ti = static_cast<size_t>(mat.texture);
                    // The game's item shader (main_item) is opaque but discards where the texture's alpha is below 0.25 (a card's
                    // MaterialEditor image cut to a shape): this material gets the image with exactly that, alpha 0 or 255, so MMD neither
                    // blends the rest see-through nor shows the cut texels (which were black).
                    const bool itemCutout = !mat.alpha && mat.shader.find("main_item") != std::string::npos;
                    const bool ignoreAlpha = assemble::IgnoresTextureAlpha(scene, mat);
                    // A genuine alpha-blend material (the card's "translucent" shaders) must keep its authored alpha; so
                    // must a material with no cutout at all. For an alpha-TEST material the game's shader discards texels
                    // below _Cutoff and draws everything above it SOLID. MMD has no alpha test: it uses the PNG's alpha as
                    // opacity, so a baked 190 (0.75) becomes a 0.74 blend and the stage shows through the pantyhose.
                    // Write those cutout textures with binary alpha (0 below the cutoff, 255 above). MMD then draws every
                    // texel the game kept at full opacity, and discards only the texels the game really cut.
                    float cutoff = 0.5f;
                    for (const auto& pr : mat.props) if (pr.first == "_Cutoff") cutoff = pr.second.x;
                    const uint8_t cutLevel = static_cast<uint8_t>(std::min(255.0f, std::max(0.0f, cutoff * 255.0f)));
                    // An alpha-TEST shader discards below _Cutoff and draws the rest SOLID. Its render queue can
                    // still be in Unity's transparent range (>= 3000) when a mod overrides it — the Roy12 knee
                    // socks on KK_237456 are main_alpha at queue 3050 with ZWrite On — so the queue alone cannot
                    // decide. ZWrite On means depth is written and sub-255 alpha is a tint that passed the test:
                    // binarise its real cutouts at _Cutoff. A transparent material (ZWrite Off) keeps its authored
                    // fractional alpha, or a fishnet's ~200/255 tint would become a flat black sheet.
                    const bool alphaTestCutout = mat.alpha && !mat.translucent && !ignoreAlpha &&
                                                 (assemble::EffectiveRenderQueue(scene, mat) < 3000 || assemble::ShaderWritesDepth(scene, mat)) &&
                                                 HasAlphaCutout(scene, mat);
                    // Anything the PMX keeps in MMD's opaque pass (diffuse alpha 1) has no texture-alpha role either, so it is
                    // solidified: the opaque shader family, the character's skin (its alpha is a coverage mask), and alpha
                    // shaders over a fully opaque atlas. Genuine blends and cutouts keep their 0.99 and their authored alpha.
                    const bool solidOpaque = look.diffuse.w > 0.999f;
                    const bool solid = itemCutout || ignoreAlpha || solidOpaque || alphaTestCutout;
                    int& pmxTex = itemCutout ? solidTexMap[ti] : alphaTestCutout ? cutoutTexMap[ti] : (ignoreAlpha || solidOpaque) ? opaqueTexMap[ti] : texMap[ti];
                    if (reuse && pmxTex < 0)
                        throw FormatError("the LOD export expected texture " + std::to_string(ti) + " (\"" + scene.textures[ti].name + "\") to have been written by the main export");
                    if (pmxTex < 0) {
                        // Encoded straight from the scene texture: copying a 2048 texture (16 MB) only to hand it to the
                        // PNG encoder was a needless transient at export time. A rewritten copy is made only when the pixels
                        // differ: the alpha-thresholded cutouts, the solidified opaque / skin alpha, and/or a colour texture
                        // the LUT has not graded yet.
                        const assemble::SceneTexture* tp = &scene.textures[ti];
                        const bool needGrade = ColourGradeEnabled() && tp->srgb && !tp->colourGraded;
                        assemble::SceneTexture rewritten;
                        bool rewrote = false;
                        if (solid || needGrade) {
                            rewritten = *tp;
                            if (itemCutout)
                                for (size_t px = 3; px < rewritten.rgba.size(); px += 4) rewritten.rgba[px] = rewritten.rgba[px] < kItemCutout ? 0 : 255;
                            else if (alphaTestCutout)
                                for (size_t px = 3; px < rewritten.rgba.size(); px += 4) rewritten.rgba[px] = rewritten.rgba[px] < cutLevel ? 0 : 255;
                            else if (ignoreAlpha || solidOpaque)
                                for (size_t px = 3; px < rewritten.rgba.size(); px += 4) rewritten.rgba[px] = 255;
                            // MMD has no post-process, so the game's frame grade has to live in the PNG. GradeTexture consults
                            // SceneTexture::colourGraded, the same flag the as-exported bake writes: a texture already graded
                            // there is never graded twice, and one the bake could not run (KKS Koikano shaders, create-job
                            // results, no shader in the bundle) is graded here. Doing it on the cutout copy too closes the old
                            // gap where a main_item cutout escaped grading entirely.
                            if (needGrade) GradeTexture(rewritten);
                            rewrote = true;
                            tp = &rewritten;
                        }
                        std::string file = "textures/" + fileio::SafeFileName(tp->name) + "_" + std::to_string(ti) + (solid ? "_opaque" : "") + ".png";
                        log("texture " + tp->name + " (" + std::to_string(tp->width) + "x" + std::to_string(tp->height) + ")");
                        PendingEncode pe;
                        if (rewritten.width > 0) pe.solidCopy = std::move(rewritten);
                        else pe.tex = tp;
                        pe.file = file;
                        pendingEncodes.push_back(std::move(pe));
                        if (textureFiles[ti].empty()) textureFiles[ti] = file;
                        pmxTex = static_cast<int>(model.textures.size());
                        model.textures.push_back(file);
                    }
                    pm.texture = pmxTex;
                }
                baseAlpha.push_back(pm.diffuse.w);
                if (part.startHidden) { pm.diffuse.w = 0.0f; pm.edgeColor.w = 0.0f; }   // the morphs bring it back
                pm.indexCount = static_cast<uint32_t>(sm.indices.size());
                if (liningCode == kLiningOutward) {   // the outward-facing interior twin faces into the garment: reversed winding, culled from outside (see ColocatedLinings)
                    for (size_t t = 0; t + 2 < sm.indices.size(); t += 3) {
                        model.indices.push_back(base + sm.indices[t]);
                        model.indices.push_back(base + sm.indices[t + 2]);
                        model.indices.push_back(base + sm.indices[t + 1]);
                    }
                } else {
                    // kLiningInward keeps its (already inward-facing) winding; kLiningAmbiguous keeps the authored geometry
                    for (uint32_t idx : sm.indices) model.indices.push_back(base + idx);
                }
                model.materials.push_back(std::move(pm));
            }
            ++meshOrdinal;
        }
        range[pi].second = static_cast<int>(model.materials.size()) - range[pi].first;
        report(0.05 + 0.45 * (static_cast<double>(pi + 1) / static_cast<double>(scene.parts.size())),
               "export part " + std::to_string(pi + 1) + " / " + std::to_string(scene.parts.size()) + ": " + part.id);
    }
    texTimer.Stop();
    if (captureOut) {   // hand the main export's texture bookkeeping to the LOD passes
        captureOut->texMap = texMap;
        captureOut->solidTexMap = solidTexMap;
        captureOut->opaqueTexMap = opaqueTexMap;
        captureOut->cutoutTexMap = cutoutTexMap;
        captureOut->toonFiles = toonFiles;
        captureOut->sphereFiles = sphereFiles;
        captureOut->textureFiles = textureFiles;
        captureOut->pmxTextures = model.textures;
    }
    // The PNG encodes: independent files, independent buffers — spread them over the cores. The scene textures are const here.
    // The LOD passes take the main export's texture files as they are: nothing is encoded, nothing is written twice.
    if (reuse) pendingEncodes.clear();
    if (!pendingEncodes.empty()) {
        cbtime::Scope encodeTimer("encode textures");
        const size_t n = pendingEncodes.size();
        std::vector<Bytes> pngs(n);
        auto encodeOne = [&](size_t i) {
            const PendingEncode& pe = pendingEncodes[i];
            pngs[i] = encodePng(pe.tex ? *pe.tex : pe.solidCopy);
        };
        const unsigned hw = std::max(1u, std::min(std::thread::hardware_concurrency(), static_cast<unsigned>(n)));
        std::atomic<size_t> next{0};
        auto worker = [&]() {
            for (;;) {
                const size_t i = next.fetch_add(1, std::memory_order_relaxed);
                if (i >= n) break;
                encodeOne(i);
            }
        };
        std::vector<std::thread> pool;
        pool.reserve(hw > 0 ? hw - 1 : 0);
        for (unsigned w = 1; w < hw; ++w) pool.emplace_back(worker);
        worker();
        for (auto& th : pool) th.join();
        for (size_t i = 0; i < n; ++i) fileio::WriteFile(fileio::Join(opt.outDir, pendingEncodes[i].file), pngs[i].data(), pngs[i].size());
    }
    // Optional open-source upscaling. PMX stores no texture dimensions, so replacing the PNGs is enough;
    // toon and sphere maps are data textures and are deliberately left at their authored size.
    if (opt.upscaleTextures && !pendingEncodes.empty()) {
        std::string exe = opt.upscalerExe, model = opt.upscalerModel, err;
        if (exe.empty() || model.empty() || !fileio::Exists(model)) {
            std::string why;
            if (!ResolveUpscaler(opt.upscalerModel, exe, model, &why)) {
                if (opt.log) opt.log("texture upscaling skipped: " + why);
                exe.clear();
            }
        }
        if (!exe.empty()) {
            size_t done = 0;
            for (const auto& pe : pendingEncodes) {
                if (!IsUpscalableTexture(pe.file)) continue;
                const std::string full = fileio::Join(opt.outDir, pe.file);
                if (UpscalePngInPlace(opt.upscalerModel, exe, model, full, opt.upscaleScale, &err)) ++done;
                else if (opt.log) opt.log("upscale failed for " + pe.file + ": " + err);
            }
            if (opt.log) opt.log("upscaled " + std::to_string(done) + " colour texture(s) " + std::to_string(opt.upscaleScale) + "x with " + opt.upscalerModel);
        }
    }
    report(0.52, "morphs and physics");
    cbtime::Scope morphsTimer("morphs + physics");

    // Morphs: switch outfit parts off and the nude body on, so one PMX serves every state (the game's own clothes-off needs no second model).
    //   "Hide <part>" / "Show <part>"  one part (transparent / opaque again, by how it starts)
    //   "Under <piece>"                 the skin a set of garments covers
    //   "Take off <part>"               hide a garment and show the skin only it covers
    //   "Nude body"                     every covered skin piece (clothes stay as they are)
    //   "All clothes off"               every outfit part hidden and the whole body shown
    std::vector<std::string> morphNames;
    {
        auto offsets = [&](size_t pi, bool hide, std::vector<pmx::MaterialOffset>& out) {
            for (int k = 0; k < range[pi].second; ++k) {
                pmx::MaterialOffset off;
                off.material = range[pi].first + k;
                if (hide) {   // multiply: alpha 0, everything else unchanged
                    off.add = false;
                    off.diffuse = {1, 1, 1, 0}; off.specular = {1, 1, 1}; off.specularPower = 1; off.ambient = {1, 1, 1};
                    off.edgeColor = {1, 1, 1, 0}; off.edgeSize = 1;
                    off.texture = {1, 1, 1, 1}; off.sphere = {1, 1, 1, 1}; off.toon = {1, 1, 1, 1};
                } else {      // add: the alpha it had before it was made transparent
                    off.add = true;
                    off.diffuse = {0, 0, 0, baseAlpha[static_cast<size_t>(off.material)]};
                    off.edgeColor = {0, 0, 0, 1};
                }
                out.push_back(off);
            }
        };
        std::map<size_t, int> showMorph, hideMorph;   // part -> morph index
        auto addMorph = [&](pmx::Morph m) { model.morphs.push_back(std::move(m)); return static_cast<int>(model.morphs.size()) - 1; };
        std::vector<size_t> outfit, others, under;   // outfit: the garments; others: every part but the body and head (they get Hide / Show)
        for (size_t pi = 0; pi < scene.parts.size(); ++pi) {
            const auto& p = scene.parts[pi];
            if (!p.includeInExport || range[pi].second == 0) continue;
            if (p.underPiece) under.push_back(pi);
            else if (p.id != "body" && p.id != "head") { others.push_back(pi); if (p.group == "Outfit") outfit.push_back(pi); }
        }
        std::unordered_map<std::string, size_t> partIndexById;
        for (size_t pi = 0; pi < scene.parts.size(); ++pi) partIndexById[scene.parts[pi].id] = pi;
        // A skin piece shows itself in "Take off X" when, after X is gone, no cover remains visible: every cover is X, is not in the
        // scene, or hides by default (startHidden). A piece covered by two garments (an apron layered over a shirt) hides in both.
        auto everyCoverHiddenBy = [&](const std::vector<std::string>& covers, size_t removing) {
            for (const std::string& c : covers) {
                if (c == scene.parts[removing].id) continue;   // the one being taken off
                const auto it = partIndexById.find(c);
                if (it == partIndexById.end()) continue;        // a cover we cannot see anyway
                if (!scene.parts[it->second].startHidden) return false;   // something still covering
            }
            return true;
        };
        for (size_t pi : under) {
            if (!scene.parts[pi].startHidden) continue;
            pmx::Morph m;
            m.name = "Under " + scene.parts[pi].id;
            offsets(pi, false, m.materials);
            showMorph[pi] = addMorph(std::move(m));
        }
        for (size_t pi : others) {
            pmx::Morph m;
            m.name = std::string(scene.parts[pi].startHidden ? "Show " : "Hide ") + scene.parts[pi].id;
            offsets(pi, !scene.parts[pi].startHidden, m.materials);
            (scene.parts[pi].startHidden ? showMorph : hideMorph)[pi] = addMorph(std::move(m));
        }
        if (!under.empty()) {
            pmx::Morph nude;
            nude.name = "Nude body";
            // The areola pieces stay behind their top in the standalone Nude body morph too (no areola/nipple poke-through);
            // "Take off <top>" and "All clothes off" still bring them back with the garment gone.
            for (auto& [pi, mi] : showMorph) if (scene.parts[pi].underPiece && !scene.parts[pi].underPieceAreola) nude.group.emplace_back(mi, 1.0f);
            if (!nude.group.empty()) addMorph(std::move(nude));
        }
        const int nudeIndex = [&] { for (size_t i = 0; i < model.morphs.size(); ++i) if (model.morphs[i].name == "Nude body") return static_cast<int>(i); return -1; }();
        for (size_t pi : outfit) {
            auto h = hideMorph.find(pi);
            if (h == hideMorph.end()) continue;
            pmx::Morph m;
            m.name = "Take off " + scene.parts[pi].id;
            m.group.emplace_back(h->second, 1.0f);
            for (auto& [ui, mi] : showMorph)
                if (scene.parts[ui].underPiece && everyCoverHiddenBy(scene.parts[ui].coveredBy, pi)) m.group.emplace_back(mi, 1.0f);
            if (m.group.size() > 1) addMorph(std::move(m));   // without skin under it, "Hide" says the same
        }
        if (!outfit.empty()) {
            pmx::Morph all;
            all.name = "All clothes off";
            for (size_t pi : outfit) { auto h = hideMorph.find(pi); if (h != hideMorph.end()) all.group.emplace_back(h->second, 1.0f); }
            // The under pieces themselves, not the "Nude body" group morph: MikuMikuDance crashes on a group morph inside a group morph.
            if (nudeIndex >= 0) for (auto& [ui, mi] : showMorph) if (scene.parts[ui].underPiece) all.group.emplace_back(mi, 1.0f);
            if (!all.group.empty()) addMorph(std::move(all));
        }
    }
    std::map<std::string, std::string> expressionShapes;
    const size_t expressionMorphs = AddExpressionMorphs(scene, model, meshBase, opt.scale, &expressionShapes);
    if (std::getenv("CARDBRIDGE_DEBUG_MORPHS")) for (const auto& [n, sh] : expressionShapes) std::fprintf(stderr, "expression %s = %s\n", n.c_str(), sh.c_str());
    const std::vector<int> mmdMorphs = opt.mmdNames ? AddMmdMorphs(model, expressionShapes) : std::vector<int>();
    const size_t faceAliases = opt.mmdNames ? AddFaceAliases(model) : 0;
    // Semantic names for the game's face morphs (the numbers a user was expected to dial in become names), then the extended effects.
    std::vector<std::string> renameLog;
    const size_t renamed = ApplySemanticNames(model, expressionShapes, &renameLog);
    if (std::getenv("CARDBRIDGE_DEBUG_MORPHS")) for (const auto& l : renameLog) std::fprintf(stderr, "rename %s\n", l.c_str());
    const FaceEffectsResult faceFx = AddFaceEffects(scene, model, meshBase, opt.outDir, opt.scale, log);
    for (const auto& m : model.morphs) morphNames.push_back(m.name);
    {
        // Only a confident bra verdict changes the breast chain; an absent/unknown verdict passes the original
        // settings straight through. The derived profile is a copy, so opt.jiggle (and the live preview) stay intact.
        const bool supported = opt.braAwarePhysics && opt.physics && opt.jiggleBust && opt.braClassification.supportiveBra;
        const assemble::JiggleSettings braSettings = assemble::SupportedBraJiggle(opt.jiggle);
        if (opt.physics)
            AddPhysics(scene, model, opt.scale, opt.jiggleBust, opt.jiggleButt, opt.jiggle,
                       supported ? &braSettings : nullptr);
        if (opt.physics) AddGarmentSway(scene, model, opt.scale, meshBase);
        if (supported) log("bra-aware physics: supportive bra detected; supported breast profile applied");
    }
    std::vector<int> ikBones = AddIk(scene, model, opt.scale, !opt.mmdNames);   // MMD names: no arm IK, it would pin the arm to the rest pose against a motion's FK keys
    std::vector<int> mmdExtraBones;
    if (opt.mmdNames) {
        const MmdBones mb = ApplyMmdBoneNames(scene, model, opt.scale);
        ikBones.insert(ikBones.end(), mb.ik.begin(), mb.ik.end());
        mmdExtraBones = mb.extra;
    }
    {   // display frames: Root, Exp (outfit toggles, standard morphs, effects), the facial tabs share MMD's byte-sized listed-morph budget
        pmx::DisplayFrame root;
        root.name = "Root"; root.special = true;
        pmx::DisplayFrame exp;
        exp.name = "\xE8\xA1\xA8\xE6\x83\x85"; exp.nameEn = "Exp"; exp.special = true;   // 表情
        // MikuMikuDance keeps the number of morphs ALL display frames list in one byte and fills a table of 46-byte records sized by it: 256 or more
        // corrupt its heap (a crash a few seconds after the file opens). Exp lists the priority morphs (outfit toggles, the standard MMD names, the
        // facial effects); the Eye/Brow/Mouth/Other facial tabs list the remaining budget split across their panels — nothing is listed twice and
        // whatever does not fit stays in the file unlisted (the engine and PMX Editor use it).
        constexpr size_t kMmdMaxListedMorphs = 255;
        exp.morphs = mmdMorphs;   // the standard ones first
        for (int i : {faceFx.eyeRoll, faceFx.heartEyes, faceFx.sweat, faceFx.sweatHeavy})
            if (i >= 0 && std::find(exp.morphs.begin(), exp.morphs.end(), i) == exp.morphs.end()) exp.morphs.push_back(i);   // the effects go in too
        // outfit toggles: the material/group morphs (Hide/Show clothes, All clothes off) — the first thing an MMD user reaches for
        for (size_t i = 0; i < model.morphs.size() && exp.morphs.size() < kMmdMaxListedMorphs; ++i) {
            const pmx::Morph& mo = model.morphs[i];
            if (mo.materials.empty() && mo.group.empty()) continue;
            const int mi = static_cast<int>(i);
            if (std::find(exp.morphs.begin(), exp.morphs.end(), mi) == exp.morphs.end()) exp.morphs.push_back(mi);
        }
        if (exp.morphs.size() > kMmdMaxListedMorphs) exp.morphs.resize(kMmdMaxListedMorphs);
        const size_t facialBudget = kMmdMaxListedMorphs - exp.morphs.size();
        std::vector<pmx::DisplayFrame> frames;
        for (auto& [group, list] : BoneFrames(scene)) {
            if (group == "Root") { root.bones = list; continue; }
            pmx::DisplayFrame f;
            f.name = group;
            f.bones = std::move(list);
            frames.push_back(std::move(f));
        }
        const std::vector<int> expListed = exp.morphs;   // moved into the frames below; kept for the facial budget split
        model.frames.push_back(std::move(root));
        model.frames.push_back(std::move(exp));
        for (auto& f : FacialDisplayFrames(model, expListed, facialBudget)) model.frames.push_back(std::move(f));   // Eye / Brow / Mouth / Other: the facial panel, by name
        for (auto& f : frames) model.frames.push_back(std::move(f));
        if (!ikBones.empty()) {
            pmx::DisplayFrame f;
            f.name = "IK";
            f.bones = ikBones;
            model.frames.push_back(std::move(f));
        }
        if (!mmdExtraBones.empty()) {
            pmx::DisplayFrame f;
            f.name = "MMD";
            f.bones = mmdExtraBones;
            model.frames.push_back(std::move(f));
        }
    }
    if (opt.mmdNames) AddMmdStandardBones(model);
    log("expression morphs: " + std::to_string(expressionMorphs) + " renamed: " + std::to_string(renamed) + ", aliases: " + std::to_string(faceAliases) +
        ", face fx: roll=" + std::to_string(faceFx.eyeRoll) + " heart=" + std::to_string(faceFx.heartEyes) + " sweat=" + std::to_string(faceFx.sweat) +
        " heavy=" + std::to_string(faceFx.sweatHeavy) + " overlay verts=" + std::to_string(faceFx.overlayVertices) +
        ", rigid bodies: " + std::to_string(model.rigidBodies.size()) + ", joints: " + std::to_string(model.joints.size()));

    morphsTimer.Stop();
    if (opt.faceMinusZ) pmx::TurnAboutY(model);
    log("writing PMX (" + std::to_string(model.vertices.size()) + " vertices, " + std::to_string(model.indices.size() / 3) + " triangles)");
    report(0.62, "writing PMX");
    checkCancel();
    Bytes pmxBytes;
    {
        cbtime::Scope pmxTimer("pmx write");
        pmxBytes = pmx::WritePmx(model);
    }
    std::string pmxFile = stem + ".pmx";
    res.pmxPath = fileio::Join(opt.outDir, pmxFile);
    fileio::WriteFile(res.pmxPath, pmxBytes.data(), pmxBytes.size());

    // A picture of what was written (front, side, back): a conversion can be judged without a PMX viewer.
    // Every preview image uses the same final hidden state as the viewer at
    // export time (1:1), so a hidden list item is in none of them - and in
    // neither the PMX nor its bones. The LOD passes share the main export's
    // previews and skip their own.
    const std::vector<char> effHidden = isLod ? std::vector<char>() : ExportHiddenParts(scene);
    if (!isLod) {
    log("rendering preview images");
    report(0.68, "rendering preview images");
    cbtime::Scope previewsTimer("previews");
    res.previewPath = fileio::Join(opt.outDir, stem + "_preview.png");
    // The five previews are independent: each builds its own mips and writes its own file. Render them concurrently — the shaded one
    // (game shaders over every lit pixel) is the slowest by far, and the other four ride along on the spare cores. Cancellation is
    // re-checked after the join (a throw inside a worker is rethrown on this thread, preserving the exception type).
    std::exception_ptr previewErr;
    std::mutex previewErrMu;
    auto runPreview = [&previewErrMu, &previewErr](const std::function<void()>& fn) {
        try {
            fn();
        } catch (...) {
            std::lock_guard<std::mutex> lk(previewErrMu);
            if (!previewErr) previewErr = std::current_exception();
        }
    };
    const bool serialPreviews = std::getenv("CARDBRIDGE_SERIAL_PREVIEWS") != nullptr;
    std::function<void()> frontTask = [&] {
        PreviewOptions po;
        po.hiddenParts = &effHidden;
        Bytes prev = RenderPreviewPng(scene, po);
        fileio::WriteFile(res.previewPath, prev.data(), prev.size());
    };
    std::function<void()> headTask = [&] {
        PreviewOptions head;
        head.views = 1;
        // CARDBRIDGE_HEAD_PREVIEW_SIZE scales the head close-up (default 640): an HD face close-up for inspection.
        int headSize = 640;
        if (const char* hs = std::getenv("CARDBRIDGE_HEAD_PREVIEW_SIZE")) {
            const int want = std::atoi(hs);
            if (want >= 128 && want <= 4096) headSize = want;
        }
        head.viewWidth = headSize;
        head.viewHeight = headSize;
        head.yTop = 1.0f;
        head.yBottom = 0.84f;
        head.hiddenParts = &effHidden;
        Bytes hp = RenderPreviewPng(scene, head);
        fileio::WriteFile(fileio::Join(opt.outDir, stem + "_head.png"), hp.data(), hp.size());
    };
    std::function<void()> viewTask = [&] {
        ViewCamera cam;
        cam.yawDeg = 30;
        cam.pitchDeg = 8;
        ViewOptions vo;
        vo.hiddenParts = &effHidden;
        auto vs = NewViewState();
        std::vector<uint32_t> px;
        RenderView(scene, cam, 640, 800, vo, *vs, px);
        std::vector<uint8_t> rgba(px.size() * 4);
        for (size_t i = 0; i < px.size(); ++i) { rgba[i * 4] = (px[i] >> 16) & 255; rgba[i * 4 + 1] = (px[i] >> 8) & 255; rgba[i * 4 + 2] = px[i] & 255; rgba[i * 4 + 3] = 255; }
        Bytes png;
        stbi_write_png_to_func([](void* c, void* d, int n) { auto* b = static_cast<Bytes*>(c); b->insert(b->end(), static_cast<uint8_t*>(d), static_cast<uint8_t*>(d) + n); }, &png, 640, 800, 4, rgba.data(), 640 * 4);
        fileio::WriteFile(fileio::Join(opt.outDir, stem + "_view.png"), png.data(), png.size());
    };
    std::function<void()> shadedTask = [&] {
        // the same view through the game's own shaders (materials whose shader is in the bundle), for comparing with the card picture
        ViewCamera cam;
        cam.yawDeg = 0;
        cam.pitchDeg = 4;
        ViewOptions vo;
        vo.shaded = true;
        vo.hiddenParts = &effHidden;
        auto vs = NewViewState();
        std::vector<uint32_t> px;
        RenderView(scene, cam, 640, 800, vo, *vs, px);
        std::vector<uint8_t> rgba(px.size() * 4);
        for (size_t i = 0; i < px.size(); ++i) { rgba[i * 4] = (px[i] >> 16) & 255; rgba[i * 4 + 1] = (px[i] >> 8) & 255; rgba[i * 4 + 2] = px[i] & 255; rgba[i * 4 + 3] = 255; }
        Bytes png;
        stbi_write_png_to_func([](void* c, void* d, int n) { auto* b = static_cast<Bytes*>(c); b->insert(b->end(), static_cast<uint8_t*>(d), static_cast<uint8_t*>(d) + n); }, &png, 640, 800, 4, rgba.data(), 640 * 4);
        fileio::WriteFile(fileio::Join(opt.outDir, stem + "_shaded.png"), png.data(), png.size());
    };
    std::function<void()> feetTask = [&] {   // the feet from the front, side and back
        PreviewOptions feet;
        feet.viewWidth = 560;
        feet.viewHeight = 560;
        feet.yTop = 0.16f;
        feet.yBottom = 0.0f;
        feet.hiddenParts = &effHidden;
        Bytes fp = RenderPreviewPng(scene, feet);
        fileio::WriteFile(fileio::Join(opt.outDir, stem + "_feet.png"), fp.data(), fp.size());
    };
    if (serialPreviews) {
        for (const auto& task : {frontTask, headTask, viewTask, shadedTask, feetTask}) runPreview(task);
    } else {
        std::thread thFront(runPreview, frontTask);
        std::thread thHead(runPreview, headTask);
        std::thread thView(runPreview, viewTask);
        std::thread thShaded(runPreview, shadedTask);
        std::thread thFeet(runPreview, feetTask);
        thFront.join();
        thHead.join();
        thView.join();
        thShaded.join();
        thFeet.join();
    }
    if (previewErr) std::rethrow_exception(previewErr);

    nlohmann::json manifest = BuildManifest(scene, card, opt, pmxFile, textureFiles, range, morphNames);
    manifest["counts"]["rigid_bodies"] = model.rigidBodies.size();
    manifest["counts"]["ik_bones"] = ikBones.size();   // added after the scene's bones, so the PMX has "bones" + "ik_bones"
    manifest["counts"]["joints"] = model.joints.size();
    previewsTimer.Stop();
    log("writing manifest");
    report(0.95, "writing manifest");
    checkCancel();
    res.manifestPath = fileio::Join(opt.outDir, stem + ".cardbridge.json");
    fileio::WriteTextFile(res.manifestPath, manifest.dump(2) + "\n");
    }   // !isLod

    res.folder = opt.outDir;
    res.vertices = model.vertices.size();
    res.triangles = model.indices.size() / 3;
    res.materials = model.materials.size();
    res.bones = model.bones.size();
    res.textures = model.textures.size();
    res.parts = scene.parts.size();
    (void)meshOrdinal;
    report(1.0, "done");
    return res;
}

// The public entry. Any triangle reduction runs on a copy (the caller's scene is never simplified), and any LOD
// is generated from the caller's original scene alone - never from the reduced main model, never from another
// LOD - so quality cannot degrade cumulatively between levels. LOD PMX files are written next to the main one
// and share its textures; the manifest lists them as "lods" together with the simplification that was applied.
ExportResult ExportScene(const assemble::Scene& scene, const card::Card& card, const ExportOptions& opt) {
    auto log = [&](const std::string& s) { if (opt.log) opt.log(s); };
    const std::string stem0 = fileio::SafeFileName(opt.baseName.empty() ? scene.name : opt.baseName);
    const float requested = std::clamp(opt.simplifyPercent, 0.0f, 95.0f) / 100.0f;
    // The occlusion map is the same for the main reduction and every LOD pass of this export: compute it once.
    const bool anyReduce = (requested > 0.0f) || std::any_of(opt.lodTargets.begin(), opt.lodTargets.end(),
        [](const ExportOptions::LodTarget& t) { return t.remaining < 1.0f; });
    const mesh::CoverageResult exportCoverage = anyReduce ? mesh::ComputeSceneCoverage(scene) : mesh::CoverageResult{};
    const mesh::CoverageResult* coverageArg = anyReduce ? &exportCoverage : nullptr;
    std::shared_ptr<assemble::Scene> eff;   // the model this export writes; null when it is the original
    if (requested > 0.0f) {
        mesh::SimplifyOptions so;
        so.maxReduction = requested;
        so.cancelled = opt.cancelled;
        mesh::SceneSimplifyStats st;
        eff = mesh::SimplifyScene(scene, requested, so, st,
            opt.progress ? std::function<void(float, const std::string&)>([&opt](float f, const std::string& s) { opt.progress(f * 0.45, "simplifying: " + s); })
                         : std::function<void(float, const std::string&)>{},
             coverageArg);
        for (const auto& w : st.warnings) log("warning: " + w);
        if (!eff) { if (opt.cancelled && opt.cancelled()) throw Cancelled{}; throw FormatError("simplification failed"); }
        log("simplified for export: " + std::to_string(st.originalTriangles) + " -> " + std::to_string(st.resultTriangles) + " triangles");
        if (opt.progress) opt.progress(0.45, "writing PMX");
    }
    const assemble::Scene& mainScene = eff ? *eff : scene;
    // Garment-aware classification runs ONCE, on the original (un-simplified) scene, and its result is reused by the
    // main PMX and every LOD. With the setting off we do not even look at the garments.
    ExportOptions exportOpt = opt;
    if (opt.braAwarePhysics && opt.physics && opt.jiggleBust) {
        exportOpt.braClassification = assemble::ClassifyGarmentSupport(scene);
        for (const auto& line : exportOpt.braClassification.diagnostics) log(line);
    } else {
        exportOpt.braClassification.diagnostics.push_back("bra-aware physics: disabled by the user; garment classification skipped");
    }
    ExportTextureReuse reuse;
    ExportResult res = ExportSceneImpl(mainScene, card, exportOpt, nullptr, &reuse);
    if (!opt.lodTargets.empty()) {
        nlohmann::json lods = nlohmann::json::array();
        auto slug = [](const std::string& s) {
            std::string out;
            for (const unsigned char c : s) { const char a = static_cast<char>(c | 0x20); if ((a >= 'a' && a <= 'z') || (c >= '0' && c <= '9')) out.push_back(a); }
            return out;
        };
        size_t prevTris = 0, prevVerts = 0;
        std::string prevFile, prevLabel;   // the level the previous write produced; a level that lands on the same counts is byte-identical (the simplifier is deterministic)
        for (const auto& target : opt.lodTargets) {
            const float remainingIn = target.remaining;
            const float remaining = std::clamp(remainingIn, 0.01f, 0.99f);
            if (!(remaining > 0.0f && remaining < 1.0f)) continue;   // 1.0 would be LOD 0 itself (the main file); ignore
            const std::string fileStem = stem0 + "_" + slug(target.label);
            log("generating " + target.label);
            mesh::SimplifyOptions so;
            so.maxReduction = 1.0f - remaining;
            so.cancelled = opt.cancelled;
            mesh::SceneSimplifyStats st;
            auto lod = mesh::SimplifyScene(scene, so.maxReduction, so, st, nullptr, coverageArg);
            for (const auto& w : st.warnings) log("warning (" + target.label + "): " + w);
            if (st.occludedFacesDropped > 0)
                log(target.label + ": " + std::to_string(st.occludedFacesDropped) + " triangles concealed by another opaque layer were dropped");
            if (!lod) { if (opt.cancelled && opt.cancelled()) throw Cancelled{}; throw FormatError(target.label + " simplification failed"); }
            log(target.label + ": " + std::to_string(st.originalTriangles) + " -> " + std::to_string(st.resultTriangles) + " triangles ("
                + std::to_string(static_cast<int>(remaining * 100.0f + 0.5f)) + "% remaining)");
            if (!prevFile.empty() && st.resultTriangles == prevTris && st.resultVertices == prevVerts) {
                // The preservation constraints bind below this point: this level can produce nothing a simpler file does not already hold.
                // Skip the write and record an alias to the previous level (deterministic simplification, same input -> same bytes).
                log(target.label + ": identical to " + prevLabel + " (nothing left to collapse under the preservation constraints); the manifest aliases it");
                lods.push_back({{"file", prevFile}, {"label", target.label}, {"remaining", remaining},
                                {"triangles", st.resultTriangles}, {"vertices", st.resultVertices}, {"identical_to", prevLabel}, {"covered_faces_dropped", st.occludedFacesDropped}});
                res.lods.push_back({prevFile, target.label, remaining, st.resultTriangles, st.resultVertices});
                continue;
            }
            ExportOptions lodOpt = exportOpt;   // the same classification result: geometry is not scanned again
            lodOpt.baseName = fileStem;
            lodOpt.simplifyPercent = 0.0f;        // already simplified; the LOD pass must not reduce again
            lodOpt.lodTargets.clear();
            lodOpt.progress = nullptr;
            const std::string lodLabel = target.label;
            if (opt.log) lodOpt.log = [&opt, lodLabel](const std::string& s) { opt.log(lodLabel + ": " + s); };
            ExportResult r = ExportSceneImpl(*lod, card, lodOpt, &reuse, nullptr);
            ExportResult::Lod e;
            e.file = fileio::FileName(r.pmxPath);
            e.label = target.label;
            e.remaining = remaining;
            e.triangles = r.triangles;
            e.vertices = r.vertices;
            prevFile = e.file;
            prevLabel = e.label;
            prevTris = e.triangles;
            prevVerts = e.vertices;
            lods.push_back({{"file", e.file}, {"label", e.label}, {"remaining", remaining},
                            {"triangles", e.triangles}, {"vertices", e.vertices}, {"covered_faces_dropped", st.occludedFacesDropped}});
            res.lods.push_back(std::move(e));
        }
        if (!res.lods.empty()) {
            // Patch the manifest (already written by the main pass) with the LOD list and the simplification summary.
            Bytes raw = fileio::ReadFile(res.manifestPath);
            auto j = nlohmann::json::parse(raw.begin(), raw.end(), nullptr, false);
            if (!j.is_discarded()) {
                j["lods"] = std::move(lods);
                j["simplification"] = {{"applied", requested > 0.0f},
                                       {"reduction", requested},
                                       {"lods_from", "the original geometry, never from another level"},
                                       {"result_triangles", res.triangles}};
                j["counts"]["lods"] = res.lods.size();
                fileio::WriteTextFile(res.manifestPath, j.dump(2) + "\n");
            }
        }
    }
    if (opt.lodTargets.empty() && requested > 0.0f) {   // simplified without LODs: record the applied reduction too
        Bytes raw = fileio::ReadFile(res.manifestPath);
        auto j = nlohmann::json::parse(raw.begin(), raw.end(), nullptr, false);
        if (!j.is_discarded()) {
            j["simplification"] = {{"applied", true},
                                   {"reduction", requested},
                                   {"lods_from", ""},
                                   {"result_triangles", res.triangles}};
            fileio::WriteTextFile(res.manifestPath, j.dump(2) + "\n");
        }
    }
    return res;
}

} // namespace cardbridge::exporter
