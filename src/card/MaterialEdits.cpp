#include "card/MaterialEdits.h"

#include "core/MsgPack.h"
#include <cstdlib>
#include <cstring>

#define STB_IMAGE_STATIC
#define STB_IMAGE_IMPLEMENTATION
#include <stb_image.h>

namespace cardbridge::card {

namespace {

// Each list is stored as a MessagePack blob inside the plugin's payload map.
Value inner(const Value& payload, const char* key) {
    const Value& v = payload.at(key);
    return v.isBin() ? MsgPackParse(v.asBin()) : Value{};
}

} // namespace

std::vector<const MaterialEdits::Edit*> MaterialEdits::editsFor(const std::vector<Edit>& list, int coordinate, int objectType, int slot, const std::string& material) const {
    std::vector<const Edit*> out;
    for (const auto& e : list)
        if (e.coordinate == coordinate && e.objectType == objectType && e.slot == slot && e.material == material) out.push_back(&e);
    return out;
}

int MaterialEdits::mainTexFor(int coordinate, int objectType, int slot, const std::string& material) const {
    for (const auto& m : mainTex)
        if (m.property == "MainTex" && m.coordinate == coordinate && m.objectType == objectType && m.slot == slot && m.material == material) return m.texId;
    return -1;
}

std::vector<const MaterialEdits::MainTex*> MaterialEdits::texEditsFor(int coordinate, int objectType, int slot, const std::string& material) const {
    std::vector<const MainTex*> out;
    for (const auto& m : mainTex)
        if (m.coordinate == coordinate && m.objectType == objectType && m.slot == slot && m.material == material) out.push_back(&m);
    return out;
}

namespace {

// A PNG/JPEG the character maker wrote is an authoring image: its pixels are sRGB meant for display.
// Unity's Texture2D.LoadImage marks them sRGB too. Sniff the colour-space hints the file carries so
// MaterialEditor's embedded images are not treated as raw linear data (that lifts every dark tone).
bool imageCarriesSrgb(const unsigned char* d, size_t n) {
    if (n >= 3 && d[0] == 0xff && d[1] == 0xd8 && d[2] == 0xff) return true;   // JPEG: sRGB by default
    if (n < 8 || std::memcmp(d, "\x89PNG\r\n\x1a\n", 8) != 0) return false;
    size_t p = 8;
    while (p + 8 <= n) {
        const uint32_t len = (uint32_t(d[p]) << 24) | (uint32_t(d[p + 1]) << 16) | (uint32_t(d[p + 2]) << 8) | uint32_t(d[p + 3]);
        if (p + 12 + len > n) return false;
        const uint32_t typ = (uint32_t(d[p + 4]) << 24) | (uint32_t(d[p + 5]) << 16) | (uint32_t(d[p + 6]) << 8) | uint32_t(d[p + 7]);
        if (typ == 0x73524742 || typ == 0x69434350 || typ == 0x67414d41) return true;   // sRGB, iCCP, gAMA
        if (typ == 0x49444154) return false;   // IDAT: no colour-space hint in the file
        p += 12 + len;
    }
    return false;
}

bool decodeImage(const Bytes& bytes, MaterialEdits::Image& out) {
    int w = 0, h = 0, n = 0;
    stbi_uc* px = stbi_load_from_memory(bytes.data(), static_cast<int>(bytes.size()), &w, &h, &n, 4);
    if (!px) return false;
    out.width = w;
    out.height = h;
    out.rgba.assign(px, px + static_cast<size_t>(w) * h * 4);
    out.srgb = imageCarriesSrgb(bytes.data(), bytes.size());
    stbi_image_free(px);
    return true;
}

} // namespace

bool DecodeImageBytes(const Bytes& bytes, int& width, int& height, std::vector<uint8_t>& rgba) {
    MaterialEdits::Image img;
    if (!decodeImage(bytes, img)) return false;
    width = img.width;
    height = img.height;
    rgba = std::move(img.rgba);
    return true;
}

bool MaterialEdits::decode(int texId, Image& out) const {
    auto it = encoded.find(texId);
    return it != encoded.end() && decodeImage(it->second, out);
}

bool MaterialEdits::decodeSkinOverlay(int type, Image& out) const {
    auto it = skinOverlays.find(type);
    return it != skinOverlays.end() && decodeImage(it->second, out);
}

bool MaterialEdits::decodeClothesOverlay(const std::string& garment, Image& out, bool& replace) const {
    auto it = clothesOverlays.find(garment);
    if (it == clothesOverlays.end() || !decodeImage(it->second.png, out)) return false;
    replace = it->second.replace;
    return true;
}

MaterialEdits LoadMaterialEdits(const Value& extended, int coordinate) {
    MaterialEdits me;

    // KCOX: "Overlays" is a MessagePack blob of coordinate -> {garment object name -> [png bytes, replace]}.
    // Clothing files (a single outfit) also appear as {garment -> [png bytes, replace]} with no coordinate level;
    // those apply to the asked coordinate after the merge in ApplyClothing, and are read the same way here.
    const Value& kcox = extended.at("KCOX").at(size_t(1));
    if (kcox.isMap() && kcox.at("Overlays").isBin()) {
        Value overlays = MsgPackParse(kcox.at("Overlays").asBin());
        for (const auto& kv : overlays.asMap()) {
            if (kv.first.isInt()) {
                if (kv.first.asInt() != coordinate) continue;
                for (const auto& g : kv.second.asMap())
                    if (g.first.isStr() && g.second.at(size_t(0)).isBin() && g.second.at(size_t(0)).size() > 0)
                        me.clothesOverlays[g.first.asStr()] = {g.second.at(size_t(0)).asBin(), g.second.at(size_t(1)).asBool()};
            } else if (kv.first.isStr() && kv.second.isArray() && kv.second.size() >= 2 && kv.second.at(size_t(0)).isBin() && kv.second.at(size_t(0)).size() > 0) {
                me.clothesOverlays[kv.first.asStr()] = {kv.second.at(size_t(0)).asBin(), kv.second.at(size_t(1)).asBool()};
            }
        }
    }

    // KSOX: Lookup maps coordinate -> {overlay type -> texture id}; the images sit beside it as "_TextureID_<id>".
    const Value& ksox = extended.at("KSOX").at(size_t(1));
    if (ksox.isMap() && ksox.at("Lookup").isBin()) {
        Value lookup = MsgPackParse(ksox.at("Lookup").asBin());
        const Value* row = nullptr;
        for (const auto& kv : lookup.asMap())
            if (kv.first.isInt() && kv.first.asInt() == coordinate) row = &kv.second;
        if (!row && !lookup.asMap().empty()) row = &lookup.asMap().front().second;
        if (row)
            for (const auto& kv : row->asMap()) {
                if (!kv.first.isInt()) continue;
                const Value& img = ksox.at("_TextureID_" + std::to_string(kv.second.asInt()));
                if (img.isBin() && img.size() > 0) me.skinOverlays[static_cast<int>(kv.first.asInt())] = img.asBin();
            }
    }
    // The older layout (BodyOver/BodyUnder/FaceUnder instead of a Lookup): "under" images are full-coverage skin repaints drawn
    // under the skin's own detail (the create shader's base input); "over" images sit on top of the finished skin, like the
    // Lookup's body/face slots (3/4). A Lookup wins the slots it fills; the under slots have no Lookup equivalent.
    if (ksox.isMap()) {
        if (ksox.at("BodyUnder").isBin() && ksox.at("BodyUnder").asBin().size() > 0 && !me.skinOverlays.count(MaterialEdits::OverlayBodyUnder))
            me.skinOverlays[MaterialEdits::OverlayBodyUnder] = ksox.at("BodyUnder").asBin();
        if (ksox.at("FaceUnder").isBin() && ksox.at("FaceUnder").asBin().size() > 0 && !me.skinOverlays.count(MaterialEdits::OverlayFaceUnder))
            me.skinOverlays[MaterialEdits::OverlayFaceUnder] = ksox.at("FaceUnder").asBin();
        if (ksox.at("BodyOver").isBin() && ksox.at("BodyOver").asBin().size() > 0 && !me.skinOverlays.count(MaterialEdits::OverlayBody))
            me.skinOverlays[MaterialEdits::OverlayBody] = ksox.at("BodyOver").asBin();
        if (ksox.at("FaceOver").isBin() && ksox.at("FaceOver").asBin().size() > 0 && !me.skinOverlays.count(MaterialEdits::OverlayFace))
            me.skinOverlays[MaterialEdits::OverlayFace] = ksox.at("FaceOver").asBin();
    }
    // The older layout (three images instead of a Lookup): BodyOver, FaceUnder and EyeOver. EyeOver is the iris paint,
    // one image laid over both eyes' iris textures. Without it the card's empty "no iris" pupil texture leaves blank eyes.
    if (ksox.isMap() && ksox.at("EyeOver").isBin() && ksox.at("EyeOver").asBin().size() > 0) {
        const Bytes& eye = ksox.at("EyeOver").asBin();
        if (!me.skinOverlays.count(MaterialEdits::OverlayEyeL)) me.skinOverlays[MaterialEdits::OverlayEyeL] = eye;
        if (!me.skinOverlays.count(MaterialEdits::OverlayEyeR)) me.skinOverlays[MaterialEdits::OverlayEyeR] = eye;
    }

    const Value& entry = extended.at("com.deathweasel.bepinex.materialeditor");
    const Value& payload = entry.at(size_t(1));
    if (!payload.isMap()) return me;

    Value textures = inner(payload, "TextureDictionary");
    for (const auto& kv : textures.asMap())
        if (kv.first.isInt() && kv.second.isBin()) me.encoded[static_cast<int>(kv.first.asInt())] = kv.second.asBin();
    // "Local" storage: the dictionary holds only a hash; the image lives in the plugin's UserData folder.
    // Keep the hash so a missing texture can be reported for what it is instead of as a decode failure.
    Value localTextures = inner(payload, "LOCAL_TextureDictionary");
    for (const auto& kv : localTextures.asMap())
        if (kv.first.isInt() && kv.second.isStr()) me.localTex[static_cast<int>(kv.first.asInt())] = kv.second.asStr();

    Value list = inner(payload, "MaterialTexturePropertyList");
    // Every texture property the card changes (main texture, normal map, line mask, ramp ...), with its tiling.
    auto vec2 = [](const Value& v, float out[2]) {
        if (!v.isArray() || v.size() < 2) return false;
        out[0] = static_cast<float>(v.at(size_t(0)).asFloat());
        out[1] = static_cast<float>(v.at(size_t(1)).asFloat());
        return true;
    };
    for (const auto& row : list.asArray()) {
        MaterialEdits::MainTex m;
        m.property = row.at("Property").asStr();
        if (m.property.empty()) continue;
        m.texId = row.at("TexID").isNil() ? -1 : static_cast<int>(row.at("TexID").asInt());
        m.hasScale = vec2(row.at("Scale"), m.scale);
        m.hasOffset = vec2(row.at("Offset"), m.offset);
        if (m.texId < 0 && !m.hasScale && !m.hasOffset) continue;
        m.coordinate = static_cast<int>(row.at("CoordinateIndex").asInt());
        m.objectType = static_cast<int>(row.at("ObjectType").asInt());
        m.slot = static_cast<int>(row.at("Slot").asInt());
        m.material = row.at("MaterialName").asStr();
        me.mainTex.push_back(std::move(m));
    }

    auto readList = [&](const char* key, std::vector<MaterialEdits::Edit>& into, const char* nameKey, auto&& fill) {
        const Value rows = inner(payload, key);   // kept alive for the loop
        for (const auto& row : rows.asArray()) {
            MaterialEdits::Edit e;
            e.coordinate = static_cast<int>(row.at("CoordinateIndex").asInt());
            e.objectType = static_cast<int>(row.at("ObjectType").asInt());
            e.slot = static_cast<int>(row.at("Slot").asInt());
            e.material = row.at(nameKey).asStr();
            fill(row, e);
            into.push_back(std::move(e));
        }
    };
    readList("MaterialFloatPropertyList", me.floats, "MaterialName", [](const Value& row, MaterialEdits::Edit& e) {
        e.property = row.at("Property").asStr();
        const Value& v = row.at("Value");
        e.value[0] = v.isStr() ? static_cast<float>(std::atof(v.asStr().c_str())) : static_cast<float>(v.asFloat());
    });
    readList("MaterialColorPropertyList", me.colors, "MaterialName", [](const Value& row, MaterialEdits::Edit& e) {
        e.property = row.at("Property").asStr();
        const Value& v = row.at("Value");
        for (size_t k = 0; k < 4; ++k) e.value[k] = static_cast<float>(v.at(k).asFloat(1.0));
    });
    readList("MaterialShaderList", me.shaders, "MaterialName", [](const Value& row, MaterialEdits::Edit& e) { e.property = row.at("ShaderName").asStr(); });
    readList("RendererPropertyList", me.rendererEnabled, "RendererName", [](const Value& row, MaterialEdits::Edit& e) {
        e.property = std::to_string(row.at("Property").asInt());   // 0 = Enabled
        const Value& v = row.at("Value");
        e.value[0] = v.isStr() ? static_cast<float>(std::atof(v.asStr().c_str())) : static_cast<float>(v.asFloat());
    });
    return me;
}

} // namespace cardbridge::card
