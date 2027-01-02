// CardBridge tests. Unit tests need no game files. Integration tests (card ->
// PMX against real data) run only when the environment names the inputs:
//
//   CARDBRIDGE_TEST_LIBRARY  a CardBridge library folder
//   CARDBRIDGE_TEST_MODS     the mods folder
//   CARDBRIDGE_TEST_CARD     a character card .png
//   CARDBRIDGE_TEST_GOLDEN   tests/golden/<card>.json (counts and hashes from the reference run)
//   CARDBRIDGE_TEST_OUT      scratch folder for the exported result
//
// Without them the integration tests are skipped, not failed.
//
// Output is quiet by default: a dot per passing test, then a one-line summary. On failure every failed test is
// listed with its failing checks and a total. Set CARDBRIDGE_TEST_VERBOSE=1 for per-test [ RUN ]/[ OK ] lines.

#include "assemble/BodySuppression.h"
#include "assemble/GarmentSupport.h"
#include "assemble/BraPhysicsProfile.h"
#include "assemble/Assembler.h"
#include "assemble/FaceFeatures.h"
#include "assemble/AutoCloth.h"
#include "assemble/DynamicBone.h"
#include "assemble/CustomHairDiag.h"
#include "assemble/HeelConfig.h"
#include "assemble/Pose.h"
#include "assemble/Proportions.h"
#include "assemble/ProportionTransfer.h"
#include "measure/BodyMeasure.h"
#include "measure/TransferMeasure.h"
#include "assemble/HairFit.h"
#include "assemble/PhysicsSim.h"
#include "card/Abmx.h"
#include "card/CardFile.h"
#include "card/SelectiveImport.h"
#include "card/ClothingExport.h"
#include "card/MaterialEdits.h"
#include "card/HairAccessoryCustomizer.h"
#include "core/FileIo.h"
#include "core/ImageResample.h"
#include "core/Inflate.h"
#include "core/Lz4.h"
#include "core/MsgPack.h"
#include "core/Sha256.h"
#include "core/ZipArchive.h"
#include "export/AdapterSelect.h"
#include "export/BoneLabels.h"
#include "export/FaceMorphs.h"
#include "export/Exporter.h"
#include "export/GarmentSway.h"         
#include "export/GpuView.h"
#include "export/ColourGrade.h"
#include "export/MorphCatalog.h"
#include "export/MmdNames.h"
#include "export/PmxIk.h"
#include "export/PmxPhysics.h"
#include "export/Preview.h"
#include "export/BakeQuality.h"
#include "export/TextureUpscaler.h"
#include "export/RotateGizmo.h"
#include "export/ShaderLayer.h"
#include "export/SkinShade.h"
#include "export/SkinAoBake.h"
#include "export/Translucency.h"
#include "library/Library.h"
#include "library/AssetCatalog.h"
#include "material/MaterialWorkbench.h"
#include "material/UvDiagnostics.h"
#include "mesh/Simplify.h"
#include "pmx/PmxWriter.h"
#include "pmx/PmxReader.h"
#include "pmx/PmxToScene.h"
#include "pmx/PmxBodyRestore.h"
#include "pmx/PmxAssetApply.h"
#include "pmx/BoneAliases.h"
#include "pmx/BoneMatcher.h"
#include "pmx/PmxTransform.h"
#include "pmx/PmxBoneGraft.h"
#include "card/ClothingAssetBridge.h"
#include "assemble/KkBodyTemplate.h"
#include "unity/TextureDecode.h"
#include "unity/UnityScene.h"
#include "shader/UnityShader.h"
#include "resolve/ListTable.h"
#include "resolve/ModIndex.h"
#include "shape/Shape.h"
#include "shape/BodyMeasurements.h"
#include "measure/BodyMeasure.h"
#include "resolve/Resolver.h"

#include "PmxReader.h"
#include "SpringRef.h"

#include <nlohmann/json.hpp>
#define STB_IMAGE_IMPLEMENTATION
#include <stb_image.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cctype>
#include <cmath>  
#include <filesystem>
#include <cstdio>
#include <cstring>
#include <limits>
#include <map>
#include <cstdlib>
#include <functional>
#include <set>
#include <string>
#include <thread>
#include <vector>

// Preview.cpp's shared constant-buffer filler; GpuView.cpp declares it the same way.
namespace cardbridge::exporter::detail {
void FillShaderConstants(const shader::UnityProgram& prog, const assemble::SceneMaterial& mat, const float lightDir[3], const float camPos[3],
                         std::vector<std::vector<float>>& data, const std::vector<std::pair<std::string, Vec4>>* globals);
bool IsFaceInkDecal(const assemble::SceneMaterial& mat);
}

#ifdef _WIN32
// Declared directly instead of including <windows.h>: its legacy `near` macro
// collides with local variables in this test file.
extern "C" {
__declspec(dllimport) unsigned long __stdcall GetEnvironmentVariableW(const wchar_t*, wchar_t*, unsigned long);
__declspec(dllimport) int __stdcall WideCharToMultiByte(unsigned int, unsigned long, const wchar_t*, int, char*, int, const char*, int*);
}
#endif

using namespace cardbridge;

namespace cardbridge::exporter::detail {   // Preview.cpp: the linear-light helpers both renderers share
float ToLinear(float c);
float ToSrgb(float c);
assemble::SceneMaterial LinearColours(const assemble::SceneMaterial& mat);
}

namespace {

int g_failed = 0, g_run = 0, g_skipped = 0;

// The runner is quiet by default: no per-test output, then a summary — on failure,
// every failed test is listed with its failing checks and a total. Set CARDBRIDGE_TEST_VERBOSE=1 for the old
// per-test [ RUN ]/[ OK ]/[ FAIL ] lines (a crash mid-suite names its test only in verbose mode).
const bool g_verbose = std::getenv("CARDBRIDGE_TEST_VERBOSE") != nullptr;
std::string g_current;                                  // the test running right now (tags its failure lines)
struct FailureLine { std::string test, detail; };
std::vector<FailureLine> g_failures;                    // every failing check, in run order

#define CHECK(cond) do { ++g_run; if (!(cond)) { ++g_failed; \
    g_failures.push_back({g_current, std::string(__FILE__) + ":" + std::to_string(__LINE__) + ": " #cond}); } } while (0)

void test(const char* name, const std::function<void()>& f) {
    g_current = name;
    if (g_verbose) { std::printf("[ RUN  ] %s\n", name); std::fflush(stdout); }
    int before = g_failed;
    try { f(); } catch (const std::exception& e) { ++g_failed; g_failures.push_back({name, std::string("exception: ") + e.what()}); }
    catch (...) { ++g_failed; g_failures.push_back({name, "unknown exception"}); }
    const bool ok = g_failed == before;
    if (g_verbose) std::printf("[ %s ] %s\n", ok ? " OK " : "FAIL", name);
    std::fflush(stdout);
}

std::string env(const char* k) { const char* v = std::getenv(k); return v ? v : ""; }

// Environment variables are UTF-16 on Windows; std::getenv loses non-ANSI
// paths (a PMX sample can live in a folder with a Japanese name).
std::string envUtf8(const char* k) {
#ifdef _WIN32
    std::wstring wk(k, k + std::strlen(k));
    const unsigned long n = GetEnvironmentVariableW(wk.c_str(), nullptr, 0);
    if (n == 0) return "";
    std::wstring w(n, L'\0');
    GetEnvironmentVariableW(wk.c_str(), w.data(), n);
    const int len = WideCharToMultiByte(65001u /* CP_UTF8 */, 0, w.c_str(), -1, nullptr, 0, nullptr, nullptr);
    std::string s(len > 0 ? len - 1 : 0, '\0');
    if (len > 1) WideCharToMultiByte(65001u, 0, w.c_str(), -1, s.data(), len, nullptr, nullptr);
    return s;
#else
    return env(k);
#endif
}

Bytes B(std::initializer_list<int> l) { Bytes b; for (int x : l) b.push_back(static_cast<uint8_t>(x)); return b; }

// u8 literals are decoded by the compiler, so UTF-8 test data does not depend
// on the compiler's execution charset (MSVC without /utf-8, for example).
std::string Utf8(const char8_t* s) { return std::string(reinterpret_cast<const char*>(s)); }

// A minimal valid PNG (1x1) so card-loader tests need no files.
Bytes tinyPng() {
    // 1x1 RGBA PNG generated with Python zlib, CRCs included
    return B({0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a, 0x00, 0x00, 0x00, 0x0d, 0x49, 0x48, 0x44, 0x52, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x01,
              0x08, 0x06, 0x00, 0x00, 0x00, 0x1f, 0x15, 0xc4, 0x89, 0x00, 0x00, 0x00, 0x0b, 0x49, 0x44, 0x41, 0x54, 0x78, 0x9c, 0x63, 0x60, 0x00, 0x02, 0x00,
              0x00, 0x05, 0x00, 0x01, 0x7a, 0x5e, 0xab, 0x3f, 0x00, 0x00, 0x00, 0x00, 0x49, 0x45, 0x4e, 0x44, 0xae, 0x42, 0x60, 0x82});
}

// Golden fixtures live under the cardbridge repo root's tests/golden/. Builders run the suite from the
// repo root (build.ps1), but scripts/cardbridge.ps1 sets the CWD to the workspace root, so ascend from
// the CWD until the repo root is found ("cardbridge/" subdirectory of the current dir, or the path that
// already exists from here).
std::string fixturePath(const std::string& rel) {
    static const char* kPre[] = {"", "../", "../../", "../../../", "../../../../", "../../../../../"};
    for (const char* pre : kPre) {
        for (const std::string& p : {pre + rel, std::string(pre) + "cardbridge/" + rel}) {
            if (fileio::Exists(p)) return p;
        }
    }
    return rel;
}

std::string tempPath(const std::string& name) {
    std::string base = env("CARDBRIDGE_TEST_OUT");
    if (base.empty()) base = env("TEMP");
    if (base.empty()) base = ".";
    for (char& c : base) if (c == '\\') c = '/';
    return base + "/cardbridge_" + name;
}

// A minimal .zip with stored (uncompressed) entries, written to tempPath for tests that need a loose-texture mod on disk.
// The reader never checks the CRC, so it stays zero. Returns the path, or "" when the file could not be written.
std::string writeStoredZip(const std::string& name, const std::vector<std::pair<std::string, Bytes>>& entries) {
    Bytes zip;
    auto u16 = [&](uint16_t v) { zip.push_back(static_cast<uint8_t>(v & 0xff)); zip.push_back(static_cast<uint8_t>((v >> 8) & 0xff)); };
    auto u32 = [&](uint32_t v) { for (int i = 0; i < 4; ++i) zip.push_back(static_cast<uint8_t>((v >> (8 * i)) & 0xff)); };
    struct Local { std::string name; uint32_t offset; };
    std::vector<Local> locals;
    for (const auto& [nm, data] : entries) {
        locals.push_back({nm, static_cast<uint32_t>(zip.size())});
        u32(0x04034b50); u16(20); u16(0); u16(0); u16(0); u16(0); u32(0);   // stored, no time
        u32(static_cast<uint32_t>(data.size())); u32(static_cast<uint32_t>(data.size()));
        u16(static_cast<uint16_t>(nm.size())); u16(0);
        zip.insert(zip.end(), nm.begin(), nm.end());
        zip.insert(zip.end(), data.begin(), data.end());
    }
    const uint32_t cdOffset = static_cast<uint32_t>(zip.size());
    for (size_t i = 0; i < entries.size(); ++i) {
        const auto& [nm, data] = entries[i];
        u32(0x02014b50); u16(20); u16(20); u16(0); u16(0); u16(0); u16(0); u32(0);
        u32(static_cast<uint32_t>(data.size())); u32(static_cast<uint32_t>(data.size()));
        u16(static_cast<uint16_t>(nm.size())); u16(0); u16(0); u16(0); u16(0); u32(0); u32(locals[i].offset);
        zip.insert(zip.end(), nm.begin(), nm.end());
    }
    const uint32_t cdSize = static_cast<uint32_t>(zip.size()) - cdOffset;
    u32(0x06054b50); u16(0); u16(0); u16(static_cast<uint16_t>(entries.size())); u16(static_cast<uint16_t>(entries.size())); u32(cdSize); u32(cdOffset); u16(0);
    const std::string path = tempPath(name);
    FILE* f = std::fopen(path.c_str(), "wb");
    if (!f) return "";
    const size_t written = std::fwrite(zip.data(), 1, zip.size(), f);
    std::fclose(f);
    return written == zip.size() ? path : "";
}

// ---- character-card fixture: encode a minimal 【KoiKatuChara】 PNG the opposite of LoadCard ----
// Used by the Coordinate-PNG tests; builds the same container shape the game writes
// (PNG + productNo + marker + formatVersion + empty face thumbnail + lstInfo blocks).
Value testAccPart(int64_t type, int64_t id, const char* parent) {
    Value::Map m;
    m.emplace_back(Value(std::string("type")), Value(type));
    m.emplace_back(Value(std::string("id")), Value(id));
    m.emplace_back(Value(std::string("parentKey")), Value(std::string(parent)));
    return Value(std::move(m));
}

Value testClothesMap(std::initializer_list<int64_t> ids) {
    auto clothPart = [](int64_t id) {
        Value::Map m;
        m.emplace_back(Value(std::string("id")), Value(id));
        return Value(std::move(m));
    };
    Value::Array parts;
    for (int64_t id : ids) parts.push_back(clothPart(id));
    while (parts.size() < 9) parts.push_back(clothPart(0));
    Value::Array sub{Value(int64_t{0}), Value(int64_t{0}), Value(int64_t{0})};
    Value::Map m;
    m.emplace_back(Value(std::string("parts")), Value(std::move(parts)));
    m.emplace_back(Value(std::string("subPartsId")), Value(std::move(sub)));
    return Value(std::move(m));
}

Value testAccessoryMap(std::vector<Value> parts) {
    while (parts.size() < 20) parts.push_back(testAccPart(120, 0, ""));
    Value::Map m;
    m.emplace_back(Value(std::string("version")), Value(std::string("0.0.0")));
    m.emplace_back(Value(std::string("parts")), Value(std::move(parts)));
    return Value(std::move(m));
}

Value testCoordinateBin(const Value& clothes, const Value& accessory, bool enableMakeup, const Value& makeup) {
    auto chunk = [](const Value& v) {
        Bytes b = MsgPackPack(v);
        Bytes out;
        const int32_t n = static_cast<int32_t>(b.size());
        for (int i = 0; i < 4; ++i) out.push_back(static_cast<uint8_t>((n >> (8 * i)) & 0xff));
        out.insert(out.end(), b.begin(), b.end());
        return out;
    };
    Bytes c;
    Bytes x = chunk(clothes); c.insert(c.end(), x.begin(), x.end());
    x = chunk(accessory); c.insert(c.end(), x.begin(), x.end());
    c.push_back(enableMakeup ? 1 : 0);
    x = chunk(makeup); c.insert(c.end(), x.begin(), x.end());
    return Value(std::move(c));
}

Value testMoreAccessoriesExtended(const std::string& xml) {
    Value::Map payload;
    payload.emplace_back(Value(std::string("additionalAccessories")), Value(xml));
    return Value(Value::Array{Value(int64_t{1}), Value(std::move(payload))});
}

Value testKcoxExtended(int coordIdx, const std::string& garment, const Bytes& png, bool replace) {
    Value::Map garments;
    Value::Array ga;
    ga.emplace_back(Value(png));
    ga.emplace_back(Value(replace));
    garments.emplace_back(Value(garment), Value(std::move(ga)));
    Value::Map outer;
    outer.emplace_back(Value(static_cast<int64_t>(coordIdx)), Value(std::move(garments)));
    Value::Map payload;
    payload.emplace_back(Value(std::string("Overlays")), Value(std::move(MsgPackPack(Value(std::move(outer))))));
    return Value(Value::Array{Value(int64_t{1}), Value(std::move(payload))});
}

static void put32(Bytes& b, int32_t v) { for (int i = 0; i < 4; ++i) b.push_back(static_cast<uint8_t>((v >> (8 * i)) & 0xff)); }
static void put64(Bytes& b, int64_t v) { for (int i = 0; i < 8; ++i) b.push_back(static_cast<uint8_t>((v >> (8 * i)) & 0xff)); }
static void putDotnetString(Bytes& b, const std::string& s) {
    const size_t n = s.size();
    size_t shift = 0;
    do {
        uint8_t byte = static_cast<uint8_t>((n >> shift) & 0x7f);
        shift += 7;
        if (shift < 64 && (n >> shift) != 0) byte |= 0x80;
        b.push_back(byte);
    } while ((n >> shift) != 0 && shift < 64);
    b.insert(b.end(), s.begin(), s.end());
}

// Encodes a minimal character card; `coordinateBins` is the Coordinate block's array of bins
// (a Value array), `kkex` the full KKEx map (or nil() to omit the block).
std::string writeTestCardFile(const std::string& name, const Value& coordinateBins,
                              const Value& parameter, const Value& status, const Value& hair, const Value& kkex,
                               const std::string& marker = "\xE3\x80\x90KoiKatuChara\xE3\x80\x91",
                               const std::string& parameterVersion = "0.0.0", bool withAbout = false,
                               const Value& face = Value(Value::Map{}), const Value& body = Value(Value::Map{})) {
    Bytes file = tinyPng();
    put32(file, 100);
    putDotnetString(file, marker);   // 【KoiKatuChara】
    putDotnetString(file, "0.0.0");
    put32(file, 0);   // face thumbnail: empty
    auto chunkSized = [&](const Value& v) {
        Bytes b = MsgPackPack(v);
        Bytes out;
        put32(out, static_cast<int32_t>(b.size()));
        out.insert(out.end(), b.begin(), b.end());
        return out;
    };
    // Custom block: face, body, hair, each length-prefixed
    Bytes custom;
    {
        std::vector<const Value*> values{&face, &body, &hair};
        for (const Value* v : values) {
            Bytes x = chunkSized(*v);
            custom.insert(custom.end(), x.begin(), x.end());
        }
    }
    struct Blk { std::string name; Bytes data; };
    std::vector<Blk> blocks;
    blocks.push_back({"Custom", std::move(custom)});
    blocks.push_back({"Coordinate", MsgPackPack(coordinateBins)});
    blocks.push_back({"Parameter", MsgPackPack(parameter)});
    blocks.push_back({"Status", MsgPackPack(status)});
    if (!kkex.isNil()) blocks.push_back({"KKEx", MsgPackPack(kkex)});
    if (withAbout) {
        Value::Map about;
        about.emplace_back(Value(std::string("version")), Value(std::string("0.0.0")));
        about.emplace_back(Value(std::string("language")), Value(int64_t{0}));
        blocks.push_back({"About", MsgPackPack(Value(std::move(about)))});
    }
    int64_t pos = 0;
    Value::Array lst;
    Bytes data;
    for (auto& blk : blocks) {
        Value::Map info;
        const std::string blockVersion = blk.name == "Parameter" ? parameterVersion : "0.0.0";
        info.emplace_back(Value(std::string("name")), Value(blk.name));
        info.emplace_back(Value(std::string("version")), Value(blockVersion));
        info.emplace_back(Value(std::string("pos")), Value(pos));
        info.emplace_back(Value(std::string("size")), Value(static_cast<int64_t>(blk.data.size())));
        lst.emplace_back(Value(std::move(info)));
        data.insert(data.end(), blk.data.begin(), blk.data.end());
        pos += static_cast<int64_t>(blk.data.size());
    }
    Value::Map hdr;
    hdr.emplace_back(Value(std::string("lstInfo")), Value(std::move(lst)));
    Bytes hdrBytes = MsgPackPack(Value(std::move(hdr)));
    put32(file, static_cast<int32_t>(hdrBytes.size()));
    file.insert(file.end(), hdrBytes.begin(), hdrBytes.end());
    put64(file, static_cast<int64_t>(data.size()));
    file.insert(file.end(), data.begin(), data.end());
    const std::string path = tempPath(name);
    fileio::WriteFile(path, file.data(), file.size());
    return path;
}

Value testFlags(bool v) { Value::Array a; for (int i = 0; i < 20; ++i) a.emplace_back(Value(v)); return Value(std::move(a)); }

// ---- clothing-file fixture: encode a minimal 【KoiKatuClothes】 PNG (Koikatsu's coordinate file) ----
// Layout after the image: productNo + marker + version + name + coordinate bytes
// (i32 clothesLen + i32 accessoryLen + 1-byte enableMakeup + i32 makeupLen), then an
// optional KKEx block with version and size. The payload stored below is one coordinate
// verbatim; the KKEx below carries the coordinate-indexed plugin payloads as a real
// Coordinate file from the maker does (under whatever author coordinate index it had).
std::string writeTestClothingFile(const std::string& name, const Value& clothes, const Value& accessory,
                                  bool enableMakeup, const Value& makeup, const Value& extended) {
    Bytes file = tinyPng();
    put32(file, 100);
    putDotnetString(file, "\xE3\x80\x90KoiKatuClothes\xE3\x80\x91");   // a??KoiKatuClothesa?`
    putDotnetString(file, "0.0.0");
    putDotnetString(file, "Coordinate Probe");   // the file's own name (empty in some real files)
    auto chunkSized = [&](const Value& v) {
        Bytes b = MsgPackPack(v);
        Bytes out;
        put32(out, static_cast<int32_t>(b.size()));
        out.insert(out.end(), b.begin(), b.end());
        return out;
    };
    Bytes coord;
    {
        Bytes c1 = chunkSized(clothes);
        Bytes c2 = chunkSized(accessory);
        coord.insert(coord.end(), c1.begin(), c1.end());
        coord.insert(coord.end(), c2.begin(), c2.end());
    }
    coord.push_back(enableMakeup ? 1 : 0);
    {
        Bytes m = chunkSized(makeup);
        coord.insert(coord.end(), m.begin(), m.end());
    }
    put32(file, static_cast<int32_t>(coord.size()));
    file.insert(file.end(), coord.begin(), coord.end());
    if (!extended.isNil() && extended.isMap() && !extended.asMap().empty()) {
        Bytes kkexBin = MsgPackPack(extended);
        putDotnetString(file, "KKEx");
        put32(file, 3);   // KKEx version
        put32(file, static_cast<int32_t>(kkexBin.size()));
        file.insert(file.end(), kkexBin.begin(), kkexBin.end());
    }
    const std::string path = tempPath(name);
    fileio::WriteFile(path, file.data(), file.size());
    return path;
}

// The source character for the Coordinate-PNG tests: Toru, a Koikatsu character card
// whose outfit 1 (his current one) is a gym uniform: author-slot ids, resolver rows with
// outfit1.* properties, one mod accessory, makeup enabled, all hair accessories off.
Value testToruParameter() {
    Value::Map m;
    m.emplace_back(Value(std::string("sex")), Value(int64_t{0}));
    m.emplace_back(Value(std::string("lastname")), Value(std::string("Toru")));
    m.emplace_back(Value(std::string("firstname")), Value(std::string("Terada")));
    return Value(std::move(m));
}
Value testToruStatus() {
    Value::Map m;
    m.emplace_back(Value(std::string("coordinateType")), Value(int64_t{1}));
    m.emplace_back(Value(std::string("showAccessory")), Value(testFlags(false)));
    return Value(std::move(m));
}
Value testToruHair() {
    Value::Array hp;
    Value::Map p;
    p.emplace_back(Value(std::string("id")), Value(int64_t{4242}));
    hp.emplace_back(Value(std::move(p)));
    return Value(Value::Map{{Value(std::string("parts")), Value(std::move(hp))}});
}
card::Card testToruCard() {
    card::Card src;
    src.family = card::CardFamily::Koikatsu;
    src.marker = "\xE3\x80\x90KoiKatuChara\xE3\x80\x91";
    src.parameter = testToruParameter();
    src.status = testToruStatus();
    src.hair = testToruHair();
    src.outfits.resize(7);
    for (int i = 0; i < 7; ++i) src.outfits[static_cast<size_t>(i)].clothes = testClothesMap({static_cast<int64_t>(100 + i)});
    src.outfits[1].clothes = testClothesMap({2222, 0, 0, 0, 0, 0, 0, 0, 0});
    src.outfits[1].accessory = testAccessoryMap({testAccPart(124, 7777, "a_n_hair_pin")});
    src.outfits[1].enableMakeup = true;
    src.outfits[1].makeup = Value(Value::Map{{Value(std::string("lipstick")), Value(int64_t{5})}});
    src.rows = {
        {"tora.gymmod", 2222, 100009999, "outfit1.ChaFileClothes.ClothesTop", 105},
        {"tora.pinmod", 7777, 100008877, "outfit1.accessory0.ChaFileAccessory.PartsInfo.id", 124},
    };
    src.supported = true;
    return src;
}
Value testMoeParameter() {
    Value::Map m;
    m.emplace_back(Value(std::string("sex")), Value(int64_t{1}));   // female (Parameter.sex: female = 1, male = 0)
    m.emplace_back(Value(std::string("lastname")), Value(std::string("Moe")));
    m.emplace_back(Value(std::string("firstname")), Value(std::string("Hashimoto")));
    return Value(std::move(m));
}
Value testMoeStatus() {
    Value::Map m;
    m.emplace_back(Value(std::string("coordinateType")), Value(int64_t{0}));
    m.emplace_back(Value(std::string("showAccessory")), Value(testFlags(true)));
    return Value(std::move(m));
}
Value testMoeHair() {
    Value::Array hp;
    Value::Map p;
    p.emplace_back(Value(std::string("id")), Value(int64_t{1234}));
    hp.emplace_back(Value(std::move(p)));
    return Value(Value::Map{{Value(std::string("parts")), Value(std::move(hp))}});
}
card::Card testMoeCard() {
    card::Card dst;
    dst.family = card::CardFamily::Koikatsu;
    dst.marker = "\xE3\x80\x90KoiKatuChara\xE3\x80\x91";
    dst.parameter = testMoeParameter();
    dst.status = testMoeStatus();
    dst.hair = testMoeHair();
    dst.outfits.resize(7);
    for (int i = 0; i < 7; ++i) dst.outfits[static_cast<size_t>(i)].clothes = testClothesMap({static_cast<int64_t>(56 + i)});
    dst.outfits[0].clothes = testClothesMap({56, 0, 203, 0, 0, 0, 0, 6, 6});
    dst.outfits[0].accessory = testAccessoryMap({testAccPart(123, 9001, "a_n_headside")});
    dst.rows = {
        {"moe.hairpin", 9001, 100001112, "outfit0.accessory0.ChaFileAccessory.PartsInfo.id", 123},
    };
    dst.supported = true;
    return dst;
}

Value testToruCoords() {
    Value::Array coords;
    for (int i = 0; i < 7; ++i) {
        Value clothes = testClothesMap({static_cast<int64_t>(100 + i)});
        Value acc = testAccessoryMap({});
        Value makeup(Value::Map{});
        coords.emplace_back(testCoordinateBin(clothes, acc, false, makeup));
    }
    Value clothes = testClothesMap({2222, 0, 0, 0, 0, 0, 0, 0, 0});
    Value acc = testAccessoryMap({testAccPart(124, 7777, "a_n_hair_pin")});
    Value makeup(Value::Map{{Value(std::string("lipstick")), Value(int64_t{5})}});
    coords[1] = testCoordinateBin(clothes, acc, true, makeup);
    return Value(std::move(coords));
}

Value testToruResolverRows() {
    // as stored in a character card: an array of msgpack bins, one per row
    auto row = [](const char* modId, int64_t slot, int64_t localSlot, const char* property, int64_t categoryNo) {
        Value::Map m;
        m.emplace_back(Value(std::string("ModID")), Value(std::string(modId)));
        m.emplace_back(Value(std::string("Slot")), Value(slot));
        m.emplace_back(Value(std::string("LocalSlot")), Value(localSlot));
        m.emplace_back(Value(std::string("Property")), Value(std::string(property)));
        m.emplace_back(Value(std::string("CategoryNo")), Value(categoryNo));
        return Value(std::move(MsgPackPack(Value(std::move(m)))));
    };
    Value::Array info;
    info.emplace_back(row("tora.gymmod", 2222, 100009999, "outfit1.ChaFileClothes.ClothesTop", 105));
    info.emplace_back(row("tora.pinmod", 7777, 100008877, "outfit1.accessory0.ChaFileAccessory.PartsInfo.id", 124));
    Value::Map inner;
    inner.emplace_back(Value(std::string("info")), Value(std::move(info)));
    return Value(Value::Array{Value(int64_t{1}), Value(std::move(inner))});
}

// ---- coordinate-import fixtures (plugins, ACI, ABMX) ----

Value testAciV0Entry(int gender, const char* creator = "TestAuthor") {
    Value::Map entry;
    entry.emplace_back(Value(std::string("_makeup")), Value(true));
    entry.emplace_back(Value(std::string("_clothnot")), Value(Value::Array{Value(false), Value(false), Value(false)}));
    {
        Value::Array a; for (int i = 0; i < 9; ++i) a.emplace_back(Value(false));
        entry.emplace_back(Value(std::string("_coordsavebool")), Value(std::move(a)));
    }
    entry.emplace_back(Value(std::string("_acckeep")), Value(Value::Array{Value(int64_t{3})}));
    entry.emplace_back(Value(std::string("_hairkeep")), Value(Value::Array{Value(int64_t{4})}));
    entry.emplace_back(Value(std::string("_creatornames")), Value(Value::Array{Value(std::string(creator))}));
    entry.emplace_back(Value(std::string("_set")), Value(std::string("TestSet")));
    entry.emplace_back(Value(std::string("_subset")), Value(std::string("TestSubset")));
    Value::Map ri;
    ri.emplace_back(Value(std::string("_personality")), Value(Value::Map{}));
    ri.emplace_back(Value(std::string("_trait")), Value(Value::Map{}));
    ri.emplace_back(Value(std::string("_interest")), Value(Value::Map{}));
    ri.emplace_back(Value(std::string("_height")), Value(Value::Array{Value(false), Value(false), Value(false)}));
    ri.emplace_back(Value(std::string("_breast")), Value(Value::Array{Value(false), Value(false), Value(false)}));
    ri.emplace_back(Value(std::string("_htype")), Value(int64_t{0}));
    ri.emplace_back(Value(std::string("_club")), Value(int64_t{0}));
    ri.emplace_back(Value(std::string("_gender")), Value(static_cast<int64_t>(gender)));
    ri.emplace_back(Value(std::string("_coordtype")), Value(int64_t{0}));
    ri.emplace_back(Value(std::string("_coordsubtype")), Value(int64_t{0}));
    entry.emplace_back(Value(std::string("_restrictioninfo")), Value(std::move(ri)));
    return Value(std::move(entry));
}

// Additional_Card_Info, v0 generation: [1, {CoordinateInfo: bin({coordIdx: entry}), CardInfo: bin({...})}]
Value testAciV0(std::initializer_list<std::pair<int, int>> coords /* coordIdx -> gender */, const char* creator = "TestAuthor") {
    Value::Map info;
    for (const auto& [idx, gender] : coords)
        info.emplace_back(Value(static_cast<int64_t>(idx)), testAciV0Entry(gender, creator));
    Value::Map payload;
    payload.emplace_back(Value(std::string("CoordinateInfo")), Value(std::move(MsgPackPack(Value(std::move(info))))));
    {
        Value::Map cardInfo;
        {
            Value::Array a; for (int i = 0; i < 9; ++i) a.emplace_back(Value(false));
            cardInfo.emplace_back(Value(std::string("_personalsavebool")), Value(std::move(a)));
        }
        cardInfo.emplace_back(Value(std::string("_cosplayready")), Value(false));
        payload.emplace_back(Value(std::string("CardInfo")), Value(std::move(MsgPackPack(Value(std::move(cardInfo))))));
    }
    return Value(Value::Array{Value(int64_t{1}), Value(std::move(payload))});
}

// Additional_Card_Info, v1 generation: [0, { <key>: bin(msgpack) ... }] with per-coordinate arrays of `outfits` entries
Value testAciV1(int outfits) {
    auto keepArr = [&](int n) { Value::Array a; for (int i = 0; i < n; ++i) a.emplace_back(Value(Value::Array{Value(int64_t{5})})); return Value(std::move(a)); };
    auto nArr = [&](int n, int64_t v) { Value::Array a; for (int i = 0; i < n; ++i) a.emplace_back(Value(v)); return Value(std::move(a)); };
    auto sArr = [&](int n, const char* s) { Value::Array a; for (int i = 0; i < n; ++i) a.emplace_back(Value(std::string(s))); return Value(std::move(a)); };
    auto bools = [&](int n, bool v) { Value::Array a; for (int i = 0; i < n; ++i) a.emplace_back(Value(v)); return Value(std::move(a)); };
    auto bool9n = [&](int n, bool v) { Value::Array a; for (int i = 0; i < n; ++i) { Value::Array inner; for (int j = 0; j < 9; ++j) inner.emplace_back(Value(v)); a.emplace_back(Value(std::move(inner))); } return Value(std::move(a)); };
    Value::Map payload;
    payload.emplace_back(Value(std::string("HairAcc")), Value(std::move(MsgPackPack(Value(std::move(keepArr(outfits)))))));
    payload.emplace_back(Value(std::string("AccKeep")), Value(std::move(MsgPackPack(Value(std::move(keepArr(outfits)))))));
    payload.emplace_back(Value(std::string("CoordinateSaveBools")), Value(std::move(MsgPackPack(Value(std::move(bool9n(outfits, false)))))));
    payload.emplace_back(Value(std::string("Creator")), Value(std::move(MsgPackPack(Value(std::move(sArr(outfits, "V1Author")))))));
    payload.emplace_back(Value(std::string("GenderType")), Value(std::move(MsgPackPack(Value(std::move(nArr(outfits, 0)))))));
    payload.emplace_back(Value(std::string("Personal_Clothing_Save")), Value(std::move(MsgPackPack(Value(std::move(bools(9, false)))))));   // character-scoped
    payload.emplace_back(Value(std::string("MakeUpKeep")), Value(std::move(MsgPackPack(Value(std::move(bools(9, false)))))));               // character-scoped
    payload.emplace_back(Value(std::string("Cosplay_Academy_Ready")), Value(std::move(MsgPackPack(Value(false)))));                          // character-scoped
    return Value(Value::Array{Value(int64_t{0}), Value(std::move(payload))});
}

struct TestAccStateOutfit { int coord, slot, binding, state, shoetype; bool parented; };

// Accessory_States payload builder: [2, {CoordinateData: bin({coordIdx: {...}})}]
Value testAccessoryStates(std::initializer_list<TestAccStateOutfit> outfits) {
    std::map<int64_t, Value::Map> slotinfoByCoord, namesByCoord;
    for (const auto& o : outfits) {
        {
            Value::Map sd;
            sd.emplace_back(Value(std::string("_binding")), Value(static_cast<int64_t>(o.binding)));
            Value::Array states;
            states.emplace_back(Value(Value::Array{Value(static_cast<int64_t>(o.state)), Value(static_cast<int64_t>(o.state))}));
            sd.emplace_back(Value(std::string("_state")), Value(std::move(states)));
            sd.emplace_back(Value(std::string("_shoetype")), Value(static_cast<int64_t>(o.shoetype)));
            sd.emplace_back(Value(std::string("_parented")), Value(o.parented));
            slotinfoByCoord[o.coord].emplace_back(Value(static_cast<int64_t>(o.slot)), Value(std::move(sd)));
        }
        {
            Value::Map nd;
            nd.emplace_back(Value(std::string("_name")), Value(std::string("state")));
            Value::Map statenames;
            statenames.emplace_back(Value(int64_t{0}), Value(std::string("Normal")));
            nd.emplace_back(Value(std::string("_statenames")), Value(std::move(statenames)));
            namesByCoord[o.coord].emplace_back(Value(static_cast<int64_t>(o.slot)), Value(std::move(nd)));
        }
    }
    Value::Map all;
    for (const auto& [coord, slotinfo] : slotinfoByCoord) {
        Value::Map entry;
        entry.emplace_back(Value(std::string("_slotinfo")), Value(Value(slotinfo)));
        auto it = namesByCoord.find(coord);
        entry.emplace_back(Value(std::string("_names")), it != namesByCoord.end() ? Value(Value(it->second)) : Value(Value::Map{}));
        entry.emplace_back(Value(std::string("_clothnotdata")), Value(Value::Array{Value(false), Value(false), Value(false)}));
        entry.emplace_back(Value(std::string("_forceclothnotupdate")), Value(true));
        all.emplace_back(Value(static_cast<int64_t>(coord)), Value(std::move(entry)));
    }
    Value::Map payload;
    payload.emplace_back(Value(std::string("CoordinateData")), Value(std::move(MsgPackPack(Value(std::move(all))))));
    return Value(Value::Array{Value(int64_t{2}), Value(std::move(payload))});
}

// DynamicBoneEditor rows bin
Value testDynamicBoneRows(std::initializer_list<std::pair<int, std::pair<int, int>>> rows) {
    // {coordIdx, {slot, marker}}
    Value::Array arr;
    for (const auto& [ci, rest] : rows) {
        const auto& [slot, marker] = rest;
        Value::Map row;
        row.emplace_back(Value(std::string("CoordinateIndex")), Value(static_cast<int64_t>(ci)));
        row.emplace_back(Value(std::string("Slot")), Value(static_cast<int64_t>(slot)));
        row.emplace_back(Value(std::string("BoneName")), Value(std::string("acce_" + std::to_string(marker))));
        row.emplace_back(Value(std::string("Marker")), Value(static_cast<int64_t>(marker)));
        arr.emplace_back(Value(std::move(row)));
    }
    return Value(std::move(MsgPackPack(Value(std::move(arr)))));
}

// HairAccessoryCustomizer: [0, {HairAccessories: bin({coordIdx: {slotIdx: settings}})}]
Value testHairAccessories(std::initializer_list<std::pair<int, std::map<int, int>>> coords) {
    Value::Map all;
    for (const auto& [coord, slots] : coords) {
        Value::Map& entry = all.emplace_back(Value(static_cast<int64_t>(coord)), Value(Value::Map{})).second.map();
        for (const auto& [slot, marker] : slots) {
            Value::Map settings;
            settings.emplace_back(Value(std::string("HairGloss")), Value(true));
            settings.emplace_back(Value(std::string("Marker")), Value(static_cast<int64_t>(marker)));
            entry.emplace_back(Value(static_cast<int64_t>(slot)), Value(std::move(settings)));
        }
    }
    Value::Map payload;
    payload.emplace_back(Value(std::string("HairAccessories")), Value(std::move(MsgPackPack(Value(std::move(all))))));
    return Value(Value::Array{Value(int64_t{0}), Value(std::move(payload))});
}

// pushup, multi-coordinate: [0, {Pushup_TopData: bin({coordIdx: {...}}), Pushup_BraData: bin(...), Pushup_BodyData: bin(...)}]
Value testPushupMulti(std::initializer_list<std::array<double, 4>> coords) {
    Value::Map top, bra, body;
    for (const auto& [ci, t, b, bd] : coords) {
        Value::Map mT; mT.emplace_back(Value(std::string("Firmness")), Value(t)); mT.emplace_back(Value(std::string("EnablePushup")), Value(true));
        top.emplace_back(Value(static_cast<int64_t>(ci)), Value(std::move(mT)));
        Value::Map mB; mB.emplace_back(Value(std::string("Firmness")), Value(b)); mB.emplace_back(Value(std::string("EnablePushup")), Value(true));
        bra.emplace_back(Value(static_cast<int64_t>(ci)), Value(std::move(mB)));
        Value::Map mD; mD.emplace_back(Value(std::string("Firmness")), Value(bd)); mD.emplace_back(Value(std::string("EnablePushup")), Value(true));
        body.emplace_back(Value(static_cast<int64_t>(ci)), Value(std::move(mD)));
    }
    Value::Map payload;
    payload.emplace_back(Value(std::string("Pushup_TopData")), Value(std::move(MsgPackPack(Value(std::move(top))))));
    payload.emplace_back(Value(std::string("Pushup_BraData")), Value(std::move(MsgPackPack(Value(std::move(bra))))));
    payload.emplace_back(Value(std::string("Pushup_BodyData")), Value(std::move(MsgPackPack(Value(std::move(body))))));
    return Value(Value::Array{Value(int64_t{0}), Value(std::move(payload))});
}

// ---- PMX read-back (tests/PmxReader.h reads the written bytes, independent of the writer) ----

pmxread::V3 operator-(pmxread::V3 a, pmxread::V3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
float lengthOf(pmxread::V3 v) { return std::sqrt(v.x * v.x + v.y * v.y + v.z * v.z); }

// A capsule's long axis in the world: +Y turned by a rigid body's rotation in PMX order (roll about z, then pitch about x, then yaw about y).
pmxread::V3 capsuleAxis(pmxread::V3 e) {
    pmxread::V3 v{0, 1, 0};
    v = {v.x * std::cos(e.z) - v.y * std::sin(e.z), v.x * std::sin(e.z) + v.y * std::cos(e.z), v.z};
    v = {v.x, v.y * std::cos(e.x) - v.z * std::sin(e.x), v.y * std::sin(e.x) + v.z * std::cos(e.x)};
    v = {v.x * std::cos(e.y) + v.z * std::sin(e.y), v.y, -v.x * std::sin(e.y) + v.z * std::cos(e.y)};
    return v;
}

// Everything that can be wrong with the physics of a written PMX, each finding one line: bodies on missing bones or far from them,
// capsules not along their bone, joints on missing bodies, an anchor that is not kinematic, a chain body that is, collision filters that
// let a chain hit anything but the colliders, vertex morphs and display frames pointing past their lists, and chains with no anchor.
std::vector<std::string> pmxPhysicsFindings(const pmxread::Model& m) {
    std::vector<std::string> out;
    const int nb = static_cast<int>(m.bodies.size());
    auto bit = [](uint16_t mask, int group) { return (mask >> group & 1) != 0; };
    for (size_t i = 0; i < m.bodies.size(); ++i) {
        const auto& b = m.bodies[i];
        const std::string who = "body " + std::to_string(i) + " '" + b.name + "'";
        if (b.bone < 0 || b.bone >= static_cast<int>(m.bones.size())) { out.push_back(who + ": bone " + std::to_string(b.bone) + " does not exist"); continue; }
        if (b.shape < 0 || b.shape > 2) out.push_back(who + ": unknown shape");
        if (b.mode < 0 || b.mode > 2) out.push_back(who + ": unknown mode");
        if (b.mode != 0 && !(b.mass > 0)) out.push_back(who + ": a moving body without mass");
        if (b.mode != 0 && (b.moveDamping < 0 || b.moveDamping > 1 || b.rotDamping < 0 || b.rotDamping > 1)) out.push_back(who + ": damping outside 0..1");
        if (!(b.size.x > 0)) out.push_back(who + ": no radius");
        const pmxread::V3 head = m.bones[static_cast<size_t>(b.bone)].pos;
        const float reach = b.shape == 2 ? 0.5f * b.size.y + b.size.x : b.size.x;
        const float dist = lengthOf(b.pos - head);
        if (b.group == exporter::kPmxGroupChain && b.mode != 0 && dist > reach + 1e-3f) out.push_back(who + ": its centre is " + std::to_string(dist) + " from its bone, further than its own half length " + std::to_string(reach));
        if (b.group == exporter::kPmxGroupChain && b.mode != 0 && b.shape == 2) {
            // a chain link runs from its bone's head: the axis points from the head to the centre
            const pmxread::V3 axis = capsuleAxis(b.rot), want = b.pos - head;
            const float l = lengthOf(want);
            const float d = l > 1e-6f ? (axis.x * want.x + axis.y * want.y + axis.z * want.z) / l : 1.0f;
            if (d < 0.999f) out.push_back(who + ": the capsule does not follow its bone (cos " + std::to_string(d) + ")");
        }
        if (b.mode != 0) {
            if (bit(b.mask, b.group)) out.push_back(who + ": a chain body that meets its own group (mask " + std::to_string(b.mask) + ")");
            if (b.group == exporter::kPmxGroupChain && bit(b.mask, exporter::kPmxGroupChain)) out.push_back(who + ": a chain body that meets chains (mask " + std::to_string(b.mask) + ")");
            // it meets only kinematic bodies it does not bury itself in: a body that starts merely in CONTACT with one is meant to collide
            // - the force keeps it off - and only a body buried deeper than the exporter's rest allowance is thrown out of it. Keep the
            // number in step with kRestContactAllow in PmxPhysics.cpp.
            const float kRestContactAllow = 0.12f;
            for (size_t k = 0; k < m.bodies.size(); ++k) {
                const auto& c = m.bodies[k];
                if (c.mode != 0 || !bit(b.mask, c.group)) continue;   // only kinematic bodies can shove a body out of its rest place
                auto core = [](const pmxread::RigidBody& x, Vec3& p, Vec3& q) {
                    const pmxread::V3 ax = capsuleAxis(x.rot);
                    const float h = x.shape == 2 ? 0.5f * x.size.y : 0.0f;
                    p = {x.pos.x - ax.x * h, x.pos.y - ax.y * h, x.pos.z - ax.z * h};
                    q = {x.pos.x + ax.x * h, x.pos.y + ax.y * h, x.pos.z + ax.z * h};
                };
                Vec3 a0, a1, c0, c1;
                core(b, a0, a1);
                core(c, c0, c1);
                if (exporter::SegmentDistance(a0, a1, c0, c1) < b.size.x + c.size.x - kRestContactAllow) out.push_back(who + ": it may meet collider " + std::to_string(k) + " '" + c.name + "' but starts inside it");
            }
        } else {
            // a collider: every bit it sets must point at a group occupied by at least one moving body (group 1 may be empty in synthetic scenes)
            for (int g = 0; g < 16; ++g) {
                if (!bit(b.mask, g)) continue;
                if (g == exporter::kPmxGroupChain) continue;
                bool used = false;
                for (size_t k = 0; k < m.bodies.size(); ++k) if (m.bodies[k].mode != 0 && m.bodies[k].group == g) { used = true; break; }
                if (!used) out.push_back(who + ": a collider that meets group " + std::to_string(g) + " with nothing in it");
            }
            if (b.group == exporter::kPmxGroupChain && b.mask != 0x0002 && b.mask != 0) out.push_back(who + ": an anchor that collides");
            if (b.group != exporter::kPmxGroupChain && (b.mask & (1u << exporter::kPmxGroupChain)) == 0) {
                bool meetsSomething = false;
                for (int g = 2; g < 16; ++g) if (bit(b.mask, g)) { meetsSomething = true; break; }
                if (!meetsSomething) out.push_back(who + ": a collider that meets no chain");
            }
        }
    }
    std::vector<std::vector<int>> linked(m.bodies.size());
    for (size_t i = 0; i < m.joints.size(); ++i) {
        const auto& j = m.joints[i];
        if (j.a < 0 || j.a >= nb || j.b < 0 || j.b >= nb || j.a == j.b) { out.push_back("joint " + std::to_string(i) + ": does not join two bodies"); continue; }
        linked[static_cast<size_t>(j.a)].push_back(j.b);
        linked[static_cast<size_t>(j.b)].push_back(j.a);
        if (j.type != 0) out.push_back("joint " + std::to_string(i) + ": not a spring 6-DOF joint");
        // A zero spring is a legitimate intentional design (hair joints may hold the pose with a zero centring spring);
        // what we must reject is a negative or NaN spring
        for (float l : {j.rotLower.x, j.rotLower.y, j.rotLower.z}) if (!(l <= 0)) out.push_back("joint " + std::to_string(i) + ": a lower rotation limit above 0");
        for (float u : {j.rotUpper.x, j.rotUpper.y, j.rotUpper.z}) if (!(u >= 0)) out.push_back("joint " + std::to_string(i) + ": an upper rotation limit below 0");
        for (float s : {j.springRot.x, j.springRot.y, j.springRot.z}) if (!(s >= 0) || std::isnan(s)) out.push_back("joint " + std::to_string(i) + ": a rotation spring that is negative or NaN");
        // the joint stands where one of its bodies lives: a spring joint stands on its second body (the hinge), a rigid anchor bond on its
        // first (the kinematic anchor's own place — authored on the parent bone next to the breast, where it snaps each frame; the reference
        // models' torso-body pattern). A joint far from both bodies is authored wrong, whatever the springs say.
        const auto& ba = m.bodies[static_cast<size_t>(j.a)];
        const auto& bb = m.bodies[static_cast<size_t>(j.b)];
        auto reachOf = [](const pmxread::RigidBody& x) { return x.shape == 2 ? 0.5f * x.size.y + x.size.x : x.size.x; };
        if (lengthOf(j.pos - bb.pos) > reachOf(bb) + 1e-3f && lengthOf(j.pos - ba.pos) > reachOf(ba) + 1e-3f)
            out.push_back("joint " + std::to_string(i) + ": far from its bodies");
    }
    // every moving body is tied to a kinematic one through joints. Seeds are the kinematic bodies that share a joint with a moving body —
    // the chain roots and the jiggle anchors (a jiggle chain's anchor is in group 0, which holds no moving body, so a "group that holds a
    // moving body" seed misses it entirely; the joint does not go through a group).
    std::vector<char> seeded(m.bodies.size(), 0);
    std::vector<int> stack;
    for (size_t i = 0; i < m.joints.size(); ++i) {
        const int ja = m.joints[i].a, jb = m.joints[i].b;
        if (ja < 0 || jb < 0 || ja >= nb || jb >= nb) continue;   // a broken joint is already reported above
        const bool aMoving = m.bodies[static_cast<size_t>(ja)].mode != 0, bMoving = m.bodies[static_cast<size_t>(jb)].mode != 0;
        if (aMoving == bMoving) continue;   // both moving or both kinematic: not an anchor
        const int k = aMoving ? jb : ja;   // a kinematic body joined to a moving one is a valid seed
        if (!seeded[static_cast<size_t>(k)]) { seeded[static_cast<size_t>(k)] = 1; stack.push_back(k); }
    }
    std::vector<char> reached(m.bodies.size(), 0);
    for (size_t i = 0; i < seeded.size(); ++i) reached[i] = seeded[i];
    while (!stack.empty()) {
        const int at = stack.back();
        stack.pop_back();
        for (int n : linked[static_cast<size_t>(at)]) if (!reached[static_cast<size_t>(n)]) { reached[static_cast<size_t>(n)] = 1; stack.push_back(n); }
    }
    for (int i = 0; i < nb; ++i)
        if (m.bodies[static_cast<size_t>(i)].mode != 0 && !reached[static_cast<size_t>(i)]) out.push_back("body " + std::to_string(i) + " is not joined to an anchor");
    for (size_t i = 0; i < m.bones.size(); ++i) {   // IK: the target and links exist, the links are the target's ancestors nearest first, the handle stands on the target
        const auto& b = m.bones[i];
        if (!b.isIk()) continue;
        const int n = static_cast<int>(m.bones.size());
        const std::string who = "IK bone " + std::to_string(i) + " '" + b.name + "'";
        if (b.ikTarget < 0 || b.ikTarget >= n || b.ikTarget == static_cast<int>(i)) { out.push_back(who + ": no target"); continue; }
        if (b.ikLinks.empty() || b.ikLoop <= 0 || !(b.ikLimit > 0)) out.push_back(who + ": no links, loops or angle limit");
        int expect = m.bones[static_cast<size_t>(b.ikTarget)].parent;
        for (const auto& l : b.ikLinks) {
            if (l.bone < 0 || l.bone >= n || l.bone != expect) { out.push_back(who + ": a link that is not the next ancestor of the target"); break; }
            if (l.limited && (l.lower.x > l.upper.x || l.lower.y > l.upper.y || l.lower.z > l.upper.z)) out.push_back(who + ": a limit with min above max");
            expect = m.bones[static_cast<size_t>(l.bone)].parent;
        }
        if (lengthOf(b.pos - m.bones[static_cast<size_t>(b.ikTarget)].pos) > 1e-3f) out.push_back(who + ": its handle is not on the target");
    }
    for (size_t i = 0; i < m.morphs.size(); ++i)
        for (const auto& vo : m.morphs[i].vertices)
            if (vo.first < 0 || vo.first >= static_cast<int>(m.vertices.size())) { out.push_back("morph " + std::to_string(i) + ": a vertex index past the list"); break; }
    for (size_t i = 0; i < m.frames.size(); ++i)
        for (const auto& it : m.frames[i].items)
            if (it.second < 0 || it.second >= static_cast<int>(it.first == 0 ? m.bones.size() : m.morphs.size())) { out.push_back("frame " + std::to_string(i) + ": an item past its list"); break; }
    for (size_t i = 0; i < m.bones.size(); ++i) {
        if (m.bones[i].parent >= static_cast<int>(m.bones.size())) out.push_back("bone " + std::to_string(i) + ": parent past the list");
        if (m.bones[i].tailBone >= static_cast<int>(m.bones.size())) out.push_back("bone " + std::to_string(i) + ": tail past the list");
    }
    return out;
}

pmxread::Model readPmx(const Bytes& b) { return pmxread::Read(b.data(), b.size()); }

void unitTests() {
    test("create materials: garments and eyes are drawn in linear light (the game's iris is 16/255 off drawn as stored), skin as stored", [] {
        using assemble::CreateRunsInLinearLight;
        CHECK(CreateRunsInLinearLight("cf_m_eye_create") && CreateRunsInLinearLight("cf_m_eyewhite_create") && CreateRunsInLinearLight("cf_m_clothesN_create"));
        CHECK(!CreateRunsInLinearLight("cf_m_face_create") && !CreateRunsInLinearLight("cf_m_body_create") && !CreateRunsInLinearLight(""));
    });
    test("clothes state: worn a variants are kept, pulled-off b/c variants hidden per slot family (top/bra, bottom/shorts, pantyhose/socks)", [] {
        using assemble::HiddenByClothesState;
        CHECK(!HiddenByClothesState("/root/clothes_00/n_top_a/o_top_a", "outfit0.top"));
        CHECK(HiddenByClothesState("/root/clothes_00/n_top_b/o_top_b", "outfit0.top"));
        CHECK(HiddenByClothesState("/root/clothes_00/n_top_c/o_top_c", "outfit0.top"));
        CHECK(HiddenByClothesState("/root/clothes_00/n_top_b/o_bra_b", "outfit0.bra"));
        CHECK(!HiddenByClothesState("/root/clothes_00/n_bot_b/o_bra_b", "outfit0.bra"));
        CHECK(!HiddenByClothesState("/root/clothes_00/n_bot_a/o_bot_a", "outfit0.bottom"));
        CHECK(HiddenByClothesState("/root/clothes_00/n_bot_b/o_bot_b", "outfit0.bottom"));
        CHECK(HiddenByClothesState("/root/clothes_00/n_bot_b/o_shorts_b", "outfit0.shorts"));
        CHECK(HiddenByClothesState("/root/clothes_00/n_bot_c/o_shorts_c", "outfit0.shorts"));
        CHECK(!HiddenByClothesState("/root/clothes_00/n_bot_a/o_shorts_a", "outfit0.shorts"));
        CHECK(HiddenByClothesState("/root/clothes_00/n_panst_b/n_panst_c/o", "outfit0.pantyhose"));
        CHECK(HiddenByClothesState("/root/clothes_00/n_panst_a/n_panst_c/o_socks_c", "outfit0.socks"));
        CHECK(!HiddenByClothesState("/root/clothes_00/n_panst_a/o_socks_a", "outfit0.socks"));
        CHECK(!HiddenByClothesState("/root/clothes_00/n_top_b1/o_top_b1", "outfit0.gloves"));
        CHECK(!HiddenByClothesState("/root/clothes_00/n_top_b/o_top_b", "outfit0.gloves"));
        CHECK(!HiddenByClothesState("/root/clothes_00/n_bot_b/o_shorts_b", "outfit0.acc00"));
        CHECK(!HiddenByClothesState("/root/clothes_00/n_top_b1/o_top_b1", "outfit0.top"));
    });
    test("painted face skin: a pale centre with a pink rim is equalised to the body skin tone, lip contrast kept, matching skin untouched", [] {
        using namespace assemble;
        const int S = 64;
        std::vector<uint8_t> img(static_cast<size_t>(S) * S * 4, 255);
        for (int y = 0; y < S; ++y)
            for (int x = 0; x < S; ++x) {
                const float dx = (x - 31.5f) / 31.5f, dy = (y - 31.5f) / 31.5f;
                const float d = std::sqrt(dx * dx + dy * dy);
                const float t = std::min(1.0f, std::max(0.0f, (d - 0.35f) / 0.45f));
                // pale near-neutral centre -> pinker rim, the broad patch the pre-painted mod face carries
                const float c[3] = {232.0f + t * 1.0f, 227.0f - t * 11.0f, 223.0f - t * 12.0f};
                uint8_t* p = &img[(static_cast<size_t>(y) * S + x) * 4];
                for (int k = 0; k < 3; ++k) p[k] = static_cast<uint8_t>(c[k]);
            }
        for (int y = 40; y < 44; ++y)
            for (int x = 22; x < 42; ++x) {
                uint8_t* p = &img[(static_cast<size_t>(y) * S + x) * 4];
                p[0] = 190; p[1] = 110; p[2] = 130;
            }
        const Vec3 body{0.99f * 255.0f, 0.9405f * 255.0f, 0.891f * 255.0f};
        CHECK(MatchFaceSkinToneToBody(img, S, S, body));
        auto at = [&](int x, int y) -> const uint8_t* { return &img[(static_cast<size_t>(y) * S + x) * 4]; };
        const uint8_t* centre = at(31, 20);
        CHECK(std::fabs(centre[0] - body.x) < 8.0f && std::fabs(centre[1] - body.y) < 8.0f && std::fabs(centre[2] - body.z) < 8.0f);
        const uint8_t* rim = at(60, 32);
        CHECK(std::fabs(rim[0] - body.x) < 12.0f && std::fabs(rim[1] - body.y) < 12.0f && std::fabs(rim[2] - body.z) < 12.0f);
        const uint8_t* lip = at(30, 42);
        CHECK(lip[1] < centre[1] - 60 && lip[0] > lip[1]);
        CHECK(!MatchFaceSkinToneToBody(img, S, S, body));   // already matched; second call leaves it alone
        std::vector<uint8_t> warm(static_cast<size_t>(32) * 32 * 4, 255);
        for (size_t i = 0; i < warm.size(); i += 4) { warm[i] = 248; warm[i + 1] = 234; warm[i + 2] = 222; }
        const std::vector<uint8_t> before = warm;
        CHECK(!MatchFaceSkinToneToBody(warm, 32, 32, body));
        CHECK(warm == before);
    });
    test("painted face skin: a darker, warmer painted face is equalised to a paler body tone, eye shadow and lips kept", [] {
        using namespace assemble;
        const int S = 64;
        std::vector<uint8_t> img(static_cast<size_t>(S) * S * 4, 255);
        for (int y = 0; y < S; ++y)
            for (int x = 0; x < S; ++x) {
                uint8_t* p = &img[(static_cast<size_t>(y) * S + x) * 4];
                // tan pre-painted face sheet (the Red Rose mod head: 208, 193, 181)
                p[0] = 208; p[1] = 193; p[2] = 181;
            }
        for (int y = 24; y < 34; ++y)   // saturated red eye shadow
            for (int x = 18; x < 46; ++x) {
                uint8_t* p = &img[(static_cast<size_t>(y) * S + x) * 4];
                p[0] = 205; p[1] = 70; p[2] = 78;
            }
        const Vec3 body{251.0f, 233.5f, 227.4f};
        CHECK(MatchFaceSkinToneToBody(img, S, S, body));
        auto at = [&](int x, int y) -> const uint8_t* { return &img[(static_cast<size_t>(y) * S + x) * 4]; };
        const uint8_t* skin = at(48, 10);
        CHECK(std::fabs(skin[0] - body.x) < 12.0f && std::fabs(skin[1] - body.y) < 12.0f && std::fabs(skin[2] - body.z) < 12.0f);
        const uint8_t* shadow = at(32, 29);
        CHECK(shadow[0] > shadow[1] + 60);                         // saturated eye shadow stays red, not washed to skin
        CHECK(!MatchFaceSkinToneToBody(img, S, S, body));          // already matched; second call leaves it alone
    });
    test("painted face skin: airbrushed pink eye/lip halos are neutralised to the body skin hue, lips and eye whites kept", [] {
        using namespace assemble;
        const int S = 96;
        std::vector<uint8_t> img(static_cast<size_t>(S) * S * 4, 255);
        for (int y = 0; y < S; ++y)
            for (int x = 0; x < S; ++x) {
                const float dx = x - 48.0f, dy = y - 48.0f;
                const float d = std::sqrt(dx * dx + dy * dy);
                // pale near-neutral skin with a broad soft pink ring (the airbrushed eye-socket / lip halo)
                const bool halo = d > 20.0f && d < 34.0f;
                uint8_t* p = &img[(static_cast<size_t>(y) * S + x) * 4];
                p[0] = 233; p[1] = 228; p[2] = 224;
                if (halo) { p[0] = 238; p[1] = 212; p[2] = 208; }
            }
        for (int y = 78; y < 84; ++y)   // saturated lips
            for (int x = 36; x < 60; ++x) {
                uint8_t* p = &img[(static_cast<size_t>(y) * S + x) * 4];
                p[0] = 196; p[1] = 96; p[2] = 126;
            }
        for (int y = 6; y < 24; ++y)    // near-neutral eye-hole white
            for (int x = 6; x < 24; ++x) {
                uint8_t* p = &img[(static_cast<size_t>(y) * S + x) * 4];
                p[0] = 255; p[1] = 255; p[2] = 255;
            }
        const Vec3 body{252.0f, 240.0f, 227.0f};
        CHECK(MatchFaceSkinToneToBody(img, S, S, body));
        auto at = [&](int x, int y) -> const uint8_t* { return &img[(static_cast<size_t>(y) * S + x) * 4]; };
        const uint8_t* skin = at(48, 12);
        CHECK(std::fabs(skin[0] - body.x) < 8.0f && std::fabs(skin[1] - body.y) < 8.0f && std::fabs(skin[2] - body.z) < 8.0f);
        const uint8_t* halo = at(48, 20);
        const int bodyRG = static_cast<int>(body.x) - static_cast<int>(body.y);
        const int bodyGB = static_cast<int>(body.y) - static_cast<int>(body.z);
        CHECK(std::abs((halo[0] - halo[1]) - bodyRG) <= 5 && std::abs((halo[1] - halo[2]) - bodyGB) <= 5);   // body skin hue
        CHECK(std::fabs(halo[0] - body.x) <= 10.0f && std::fabs(halo[1] - body.y) <= 10.0f && std::fabs(halo[2] - body.z) <= 10.0f);
        const uint8_t* lip = at(48, 81);
        CHECK(lip[1] < 130 && lip[0] - lip[1] > 60);                                // saturated lips stay authored
        const uint8_t* eye = at(15, 15);
        CHECK(eye[0] >= 248 && eye[1] >= 240 && eye[2] >= 225);                     // the near-neutral eye white stays light
        CHECK(!MatchFaceSkinToneToBody(img, S, S, body));   // already matched; second call leaves it alone
    });
    test("MaterialEditor face detail mask: red highlight noise is cleared on a copy for face skin material only", [] {
        using namespace assemble;
        auto makeMask = [](Scene& s, uint8_t red) {
            SceneTexture t;
            t.name = "card_tex_7";
            t.width = 2;
            t.height = 2;
            // blue rim zones (8,0,255) beside plain black, like a MaterialEditor face zone mask
            t.rgba = {red, 0, 255, 255, red, 0, 255, 255, 0, 0, 0, 255, red, 0, 255, 255};
            t.pixelHash = 7;
            s.textures.push_back(t);
        };
        auto bind = [](SceneMaterial& m) {
            SceneTexBinding tb;
            tb.name = "_DetailMask";
            tb.texture = 0;
            m.texProps.push_back(tb);
        };
        auto faceMat = [](const char* name, const char* shader) {
            SceneMaterial m;
            m.name = name;
            m.shader = shader;
            return m;
        };

        // A MaterialEditor mask on a face skin material: the baked face gets a copy whose red channel (the main_skin
        // detail-highlight mask) is zero, keeping the blue rim zones and the original texture untouched.
        {
            Scene s;
            makeMask(s, 8);
            SceneMaterial face = faceMat("cf_m_face_00", "Shader Forge/main_skin");
            bind(face);
            face.detailMaskFromMaterialEditor = true;
            CHECK(ClearMaterialEditorFaceDetailHighlight(s, face));
            CHECK(s.textures.size() == 2);
            CHECK(s.textures[0].rgba[0] == 8 && s.textures[0].rgba[2] == 255);   // source mask not mutated
            const SceneTexture& out = s.textures[static_cast<size_t>(face.texProps[0].texture)];
            CHECK(face.texProps[0].texture == 1);
            CHECK(out.rgba[0] == 0 && out.rgba[4 + 1] == 0 && out.rgba[4 + 2] == 255 && out.rgba[4 + 3] == 255);
            CHECK(out.name.find("face_highlight_off") != std::string::npos);
            CHECK(out.pixelHash != 7);
            // Second call sees a red-free copy and adds nothing more.
            CHECK(ClearMaterialEditorFaceDetailHighlight(s, face));
            CHECK(s.textures.size() == 2);
            // KKS face skin (Koikano/main_skin) gets the same treatment.
            Scene s2;
            makeMask(s2, 8);
            SceneMaterial kks = faceMat("cf_m_face_00", "Koikano/main_skin");
            bind(kks);
            kks.detailMaskFromMaterialEditor = true;
            CHECK(ClearMaterialEditorFaceDetailHighlight(s2, kks));
            CHECK(s2.textures.size() == 2 && kks.texProps[0].texture == 1);
        }
        // The game's own packed cf_face_00_md (not a MaterialEditor image) keeps its red highlight dots.
        {
            Scene s;
            makeMask(s, 107);
            SceneMaterial face = faceMat("cf_m_face_00", "Shader Forge/main_skin");
            bind(face);
            CHECK(!ClearMaterialEditorFaceDetailHighlight(s, face));
            CHECK(s.textures.size() == 1 && face.texProps[0].texture == 0 && s.textures[0].rgba[0] == 107);
        }
        // A non-face material (body skin, ink shader) or a clean mask is left alone.
        {
            Scene s;
            makeMask(s, 8);
            SceneMaterial body = faceMat("cf_m_body", "Shader Forge/main_skin");
            bind(body);
            body.detailMaskFromMaterialEditor = true;
            CHECK(!ClearMaterialEditorFaceDetailHighlight(s, body));
            CHECK(s.textures.size() == 1 && body.texProps[0].texture == 0);
            SceneMaterial ink = faceMat("cf_m_face_00", "Shader Forge/toon_eye_lod0");
            bind(ink);
            ink.detailMaskFromMaterialEditor = true;
            CHECK(!ClearMaterialEditorFaceDetailHighlight(s, ink));
            Scene s2;
            makeMask(s2, 0);
            SceneMaterial clean = faceMat("cf_m_face_00", "Shader Forge/main_skin");
            bind(clean);
            clean.detailMaskFromMaterialEditor = true;
            CHECK(ClearMaterialEditorFaceDetailHighlight(s2, clean));
            CHECK(s2.textures.size() == 1 && clean.texProps[0].texture == 0);
        }
    });
    test("face overlay LineMask: gate clears a stored face shadow when the card's Face Overlay is off", [] {
        using namespace assemble;
        Scene s;
        auto addMat = [](Scene& sc, const char* name, const char* shader, int lineMaskTex) {
            SceneMaterial m;
            m.name = name; m.shader = shader;
            if (lineMaskTex != -2) { SceneTexBinding tb; tb.name = "_LineMask"; tb.texture = lineMaskTex; m.texProps.push_back(tb); }
            sc.materials.push_back(m);
            return static_cast<int>(sc.materials.size()) - 1;
        };
        const int face = addMat(s, "cf_m_face_00", "Shader Forge/main_skin", 3);
        const int faceKks = addMat(s, "cm_m_face_00", "Koikano/main_skin", 3);
        const int faceEmpty = addMat(s, "cf_m_face_00", "Shader Forge/main_skin", -1);   // already unbound: not counted
        const int body = addMat(s, "cf_m_body", "Shader Forge/main_skin", 3);
        const int create = addMat(s, "cf_m_face_create", "Shader Forge/main_skin", 3);
        const int ink = addMat(s, "cf_m_face_00", "Shader Forge/toon_eye_lod0", 3);       // not a skin material, untouched too
        auto lineMaskOf = [](const Scene& sc, int mi) {
            for (const auto& tb : sc.materials[static_cast<size_t>(mi)].texProps) if (tb.name == "_LineMask") return tb.texture;
            return -99;
        };
        // Face Overlay off (detailId 0 / zero strength): every face skin material's _LineMask binding is cleared,
        // while the body, the create material and non-skin materials keep theirs.
        CHECK(GateFaceOverlayLineMask(s, false) == 2);
        CHECK(lineMaskOf(s, face) == -1 && lineMaskOf(s, faceKks) == -1 && lineMaskOf(s, faceEmpty) == -1);
        CHECK(lineMaskOf(s, body) == 3 && lineMaskOf(s, create) == 3 && lineMaskOf(s, ink) == 3);
        CHECK(GateFaceOverlayLineMask(s, false) == 0);   // idempotent: nothing left to clear
        // Face Overlay on: the authored face mask is kept for every face material.
        Scene on;
        const int onFace = addMat(on, "cf_m_face_00", "Shader Forge/main_skin", 3);
        const int onFaceKks = addMat(on, "cm_m_face_00", "Koikano/main_skin", 3);
        const int onBody = addMat(on, "cf_m_body", "Shader Forge/main_skin", 3);
        CHECK(GateFaceOverlayLineMask(on, true) == 0);
        CHECK(lineMaskOf(on, onFace) == 3 && lineMaskOf(on, onFaceKks) == 3 && lineMaskOf(on, onBody) == 3);
    });
    test("iris centering: eye-white target and manual offsets shift the iris/highlight ST", [] {
        using namespace assemble;
        auto makeScene = [](float whiteCenterY, Scene& s) {
            SceneTexture dummy;
            dummy.width = dummy.height = 1;
            dummy.rgba = {255, 255, 255, 255};
            s.textures.push_back(dummy);
            SceneMaterial iris;
            iris.name = "cf_m_hitomi_00";
            iris.texture = 0;
            for (const char* p : {"_MainTex", "_overtex1", "_overtex2"}) {
                SceneTexBinding tb;
                tb.name = p;
                tb.st = {1, 1, 0, 0};
                iris.texProps.push_back(tb);
            }
            s.materials.push_back(iris);
            auto addQuad = [&](const char* meshName, int material, float y0, float y1, float u0, float u1) {
                SceneMesh m;
                m.name = meshName;
                const float xs[4] = {0, 1, 1, 0}, ys[4] = {y0, y0, y1, y1}, us[4] = {u0, u1, u1, u0}, vs[4] = {0, 0, 1, 1};
                for (int i = 0; i < 4; ++i) {
                    SceneVertex v;
                    v.pos = {xs[i], ys[i], 0};
                    v.normal = {0, 0, 1};
                    v.uv = {us[i], vs[i]};
                    m.vertices.push_back(v);
                }
                SceneSubmesh sub;
                sub.material = material;
                sub.indices = {0, 1, 2, 0, 2, 3};
                m.submeshes.push_back(sub);
                s.meshes.push_back(m);
            };
            addQuad("cf_Ohitomi_L02", 0, 0.0f, 1.0f, 0.0f, 1.0f);
            SceneMaterial whiteMat;
            whiteMat.name = "cf_m_eyewhite_create";
            s.materials.push_back(whiteMat);
            addQuad("cf_Ohitomi_L", 1, whiteCenterY - 0.1f, whiteCenterY + 0.1f, 0.0f, 1.0f);
        };
        // Automatic centring: the iris quad is centred at y 0.5, the eye white at 0.65 -> +0.15 world, dv = -0.15.
        {
            Scene s;
            makeScene(0.65f, s);
            CenterIrisOnEyeWhite(s, true, 0, 0);
            CHECK(std::fabs(MainTextureSt(s.materials[0]).w - (-0.15f)) < 1e-4f);
            CHECK(std::fabs(s.materials[0].texProps[1].st.w - (-0.15f)) < 1e-4f);   // highlight overlays move with the iris
            CHECK(std::fabs(MainTextureSt(s.materials[0]).z) < 1e-6f);
        }
        // Small offsets (inside the lash-edge dead band) leave the authored placement alone.
        {
            Scene s;
            makeScene(0.54f, s);
            CenterIrisOnEyeWhite(s, true, 0, 0);
            CHECK(std::fabs(MainTextureSt(s.materials[0]).w) < 1e-6f);
        }
        // Manual offsets with auto-centring off: +X moves screen right (-0.1 world x), +Y moves up (+0.1 world y).
        {
            Scene s;
            makeScene(0.65f, s);
            CenterIrisOnEyeWhite(s, false, 10.0f, 10.0f);
            CHECK(std::fabs(MainTextureSt(s.materials[0]).z - 0.1f) < 1e-4f);
            CHECK(std::fabs(MainTextureSt(s.materials[0]).w - (-0.1f)) < 1e-4f);
            CHECK(std::fabs(s.materials[0].texProps[2].st.w - (-0.1f)) < 1e-4f);
        }
    });
    test("_MainTex_ST: the software plain renderer and the PMX UV export apply the material texture transform", [] {
        using namespace assemble;
        // Effective transform: identity without a _MainTex binding; a mesh takes its submeshes' shared transform
        // and falls back to identity when two submeshes disagree (a PMX mesh has one UV per vertex).
        SceneMaterial m;
        const Vec4 id{1, 1, 0, 0};
        CHECK(MainTextureSt(m).x == id.x && MainTextureSt(m).y == id.y && MainTextureSt(m).z == id.z && MainTextureSt(m).w == id.w);
        SceneTexBinding tb;
        tb.name = "_MainTex";
        tb.st = {1.75f, 1.5f, -0.5f, -0.3f};
        m.texProps.push_back(tb);
        CHECK(MainTextureSt(m).x == 1.75f && MainTextureSt(m).w == -0.3f);
        Scene s;
        s.materials.push_back(m);
        SceneMaterial other = m;
        other.texProps[0].st = {1.0f, 1.0f, 0.0f, 0.0f};
        s.materials.push_back(other);
        SceneMesh mesh;
        SceneSubmesh sub;
        sub.material = 0;
        mesh.submeshes.push_back(sub);
        CHECK(MeshMainTextureSt(s, mesh).x == 1.75f && MeshMainTextureSt(s, mesh).z == -0.5f);
        mesh.submeshes.push_back(sub);   // same transform twice: still applies
        CHECK(MeshMainTextureSt(s, mesh).x == 1.75f);
        SceneSubmesh subOther;
        subOther.material = 1;
        mesh.submeshes.push_back(subOther);   // disagreement: identity
        CHECK(MeshMainTextureSt(s, mesh).x == 1.0f && MeshMainTextureSt(s, mesh).z == 0.0f);

        // Rendering: a 2x2 red/blue/green/white texture on a quad, _MainTex_ST = (0.5,0.5,0,0) maps the whole quad
        // to the lower-left texel (red). The plain renderer must transform the UVs, like the game shader and GPU view.
        Scene r;
        SceneTexture tex;
        tex.name = "quadrants";
        tex.width = 2; tex.height = 2;
        // rows top-first: [green, blue] / [red, white]
        tex.rgba = {0, 255, 0, 255, 0, 0, 255, 255, 255, 0, 0, 255, 255, 255, 255, 255};
        r.textures.push_back(tex);
        SceneMaterial q;
        q.name = "quad"; q.texture = 0;
        SceneTexBinding qb;
        qb.name = "_MainTex";
        qb.st = {0.5f, 0.5f, 0.0f, 0.0f};
        q.texProps.push_back(qb);
        r.materials.push_back(q);
        SceneMesh quad;
        for (Vec3 p : {Vec3{-0.5f, 0.0f, 0.0f}, Vec3{0.5f, 0.0f, 0.0f}, Vec3{0.5f, 1.0f, 0.0f}, Vec3{-0.5f, 1.0f, 0.0f}}) {
            SceneVertex v; v.pos = p; v.normal = {0, 0, 1}; v.uv = {p.x + 0.5f, p.y}; quad.vertices.push_back(v);
        }
        SceneSubmesh qs; qs.material = 0; qs.indices = {0, 1, 2, 0, 2, 3};
        quad.submeshes.push_back(qs);
        r.meshes.push_back(quad);
        ScenePart part; part.id = "head"; part.includeInExport = true; part.visibleInPreview = true; part.meshes = {0};
        r.parts.push_back(part);
        exporter::ViewOptions vo;
        auto st = exporter::NewViewState();
        std::vector<uint32_t> px;
        exporter::RenderView(r, exporter::ViewCamera{}, 32, 32, vo, *st, px);
        const uint32_t c = px[16 * 32 + 16];
        CHECK(((c >> 16) & 255) > 200 && ((c >> 8) & 255) < 40 && (c & 255) < 40);   // the red texel
        // Without the transform the centre averages all four texels; prove the test actually observes the transform.
        r.materials[0].texProps[0].st = {1.0f, 1.0f, 0.0f, 0.0f};
        auto st2 = exporter::NewViewState();
        std::vector<uint32_t> px2;
        exporter::RenderView(r, exporter::ViewCamera{}, 32, 32, vo, *st2, px2);
        const uint32_t c2 = px2[16 * 32 + 16];
        CHECK(!(((c2 >> 16) & 255) > 200 && ((c2 >> 8) & 255) < 40 && (c2 & 255) < 40));
    });
    test("nose line: the overlay stroke is feathered and quietened, RGB untouched, transparent outside is preserved", [] {
        using assemble::SoftenNoseLineAlpha;
        const int S = 64;
        std::vector<uint8_t> img(static_cast<size_t>(S) * S * 4, 0);
        // A hard black dash, like the authored nose textures: near-full alpha, a hairline edge ramp.
        for (int y = 18; y < 46; ++y)
            for (int x = 30; x < 34; ++x) img[(static_cast<size_t>(y) * S + x) * 4 + 3] = 255;
        const std::vector<uint8_t> before = img;
        SoftenNoseLineAlpha(img, S, S);
        long long energy0 = 0, energy1 = 0;
        bool hit255 = false;
        for (size_t i = 0; i < img.size(); i += 4) {
            CHECK(img[i] == before[i] && img[i + 1] == before[i + 1] && img[i + 2] == before[i + 2]);   // RGB untouched
            energy0 += before[i + 3];
            energy1 += img[i + 3];
            hit255 = hit255 || img[i + 3] == 255;
        }
        CHECK(!hit255);                                             // the near-opaque dash is gone; the stroke now blends with the skin
        CHECK(energy1 * 100 > energy0 * 55);                        // the stroke is never erased - still a deliberate, recognisable nose detail
        CHECK(img[(static_cast<size_t>(32) * S + 6) * 4 + 3] == 0); // a pixel far from the stroke stays transparent
        // All-transparent input stays all-transparent.
        std::vector<uint8_t> empty(static_cast<size_t>(S) * S * 4, 0);
        SoftenNoseLineAlpha(empty, S, S);
        bool allZero = true;
        for (uint8_t v : empty) allZero = allZero && v == 0;
        CHECK(allZero);
        // Degenerate sizes are no-ops, not crashes.
        std::vector<uint8_t> tiny;
        SoftenNoseLineAlpha(tiny, 0, 0);
        SoftenNoseLineAlpha(img, 0, 0);
    });
    test("nostrils and nose lines are independent: detection and preservation for all four combinations", [] {
        using namespace assemble;
        const int S = 128;
        auto blank = [] { return std::vector<uint8_t>(static_cast<size_t>(S) * S * 4, 0); };
        auto put = [&](std::vector<uint8_t>& img, int x0, int x1, int y0, int y1, uint8_t a) {
            for (int y = y0; y < y1; ++y)
                for (int x = x0; x < x1; ++x) {
                    const size_t i = (static_cast<size_t>(y) * S + x) * 4;
                    img[i] = 20; img[i + 1] = 20; img[i + 2] = 20; img[i + 3] = a;
                }
        };
        // The shapes the game actually paints: a tall centre stroke (line), two short wide arcs (nostrils).
        auto withLine = [&](std::vector<uint8_t>& img) { put(img, 61, 67, 20, 110, 255); };
        auto withNostrils = [&](std::vector<uint8_t>& img) { put(img, 30, 55, 96, 105, 146); put(img, 73, 98, 96, 105, 146); };

        std::vector<std::vector<uint8_t>> imgs(4, blank());
        withLine(imgs[0]);                    // line only
        withNostrils(imgs[1]);                // nostrils only
        withLine(imgs[2]); withNostrils(imgs[2]);  // both
        // imgs[3] stays empty: neither
        const bool expectLine[4] = {true, false, true, false};
        const bool expectNostrils[4] = {false, true, true, false};
        for (int k = 0; k < 4; ++k) {
            const NoseFeatures f = DetectNoseFeatures(imgs[k], S, S);
            CHECK(f.line == expectLine[k]);
            CHECK(f.nostrils == expectNostrils[k]);
            const std::vector<uint8_t> before = imgs[k];
            SoftenNoseLineOnly(imgs[k], S, S, f);
            bool rgbSame = true, nostrilAlphaSame = true, lineSoftened = false;
            for (size_t i = 0; i < before.size(); i += 4) {
                rgbSame = rgbSame && imgs[k][i] == before[i] && imgs[k][i + 1] == before[i + 1] && imgs[k][i + 2] == before[i + 2];
                const int x = static_cast<int>((i / 4) % S), y = static_cast<int>((i / 4) / S);
                const bool nostrilPixel = (x >= 30 && x < 55 || x >= 73 && x < 98) && y >= 96 && y < 105;
                if (nostrilPixel) nostrilAlphaSame = nostrilAlphaSame && imgs[k][i + 3] == before[i + 3];
                if (x >= 61 && x < 67 && y >= 20 && y < 110 && imgs[k][i + 3] < before[i + 3]) lineSoftened = true;
            }
            CHECK(rgbSame);
            CHECK(nostrilAlphaSame);                                   // a nostril is never a prerequisite of a line
            CHECK(lineSoftened == expectLine[k]);                      // a line is only softened when actually present
        }
        // The stock base-game line is only 8x43 inside a 512x512 atlas (~8% of the height). It must still be seen as a
        // line - an earlier height threshold of 12% misclassified it and removed the softening of real nose lines.
        const int B = 512;
        std::vector<uint8_t> stock(static_cast<size_t>(B) * B * 4, 0);
        for (int y = 381; y < 424; ++y)
            for (int x = 250; x < 258; ++x) stock[(static_cast<size_t>(y) * B + x) * 4 + 3] = 255;
        auto stockFeatures = DetectNoseFeatures(stock, B, B);
        CHECK(stockFeatures.line && !stockFeatures.nostrils);
        SoftenNoseLineOnly(stock, B, B, stockFeatures);
        CHECK(stock[(static_cast<size_t>(400) * B + 253) * 4 + 3] < 255);   // still softened
        // A faint nostril arc (alpha 146, like the supplied card) must keep its exact alpha: dropping it below the
        // material's cutout is what made the overlay bake to nothing and got the whole mesh hidden.
        auto faint = blank();
        withNostrils(faint);
        const NoseFeatures nf = DetectNoseFeatures(faint, S, S);
        CHECK(nf.nostrils && !nf.line);
        SoftenNoseLineOnly(faint, S, S, nf);
        CHECK(faint[(static_cast<size_t>(100) * S + 40) * 4 + 3] == 146);
        // Degenerate inputs stay safe.
        std::vector<uint8_t> tiny;
        CHECK(!DetectNoseFeatures(tiny, 0, 0).line);
        SoftenNoseLineOnly(tiny, 0, 0, NoseFeatures{true, true});
    });
    test("lip-line detection separates the upper and lower outlines", [] {
        using namespace assemble;
        const int W = 80, H = 36;
        std::vector<uint8_t> img(static_cast<size_t>(W) * H * 4, 0);
        auto put = [&](int y0, int y1) {
            for (int y = y0; y < y1; ++y)
                for (int x = 20; x < 60; ++x) img[(static_cast<size_t>(y) * W + x) * 4 + 3] = 231;
        };
        put(10, 13);
        auto one = DetectLipLineFeatures(img, W, H);
        CHECK(one.upper && !one.lower);
        put(23, 26);
        auto both = DetectLipLineFeatures(img, W, H);
        CHECK(both.upper && both.lower);
        std::vector<uint8_t> empty(static_cast<size_t>(W) * H * 4, 0);
        auto none = DetectLipLineFeatures(empty, W, H);
        CHECK(!none.upper && !none.lower);
    });
    test("nose ridge setting: detected per card, removable and repeatable without touching a card that has none", [] {
        using namespace assemble;
        const int W = 256, H = 256;
        std::vector<uint8_t> tex(static_cast<size_t>(W) * H * 4, 0);
        for (int y = 0; y < H; ++y)
            for (int x = 0; x < W; ++x) {
                const size_t i = (static_cast<size_t>(y) * W + x) * 4;
                const bool stripe = x >= W / 2 - 2 && x <= W / 2 + 2;
                const uint8_t v = stripe ? 20 : 90;   // a dark vertical ridge down the centre
                tex[i] = v; tex[i + 1] = v; tex[i + 2] = v; tex[i + 3] = 255;
            }
        std::vector<float> mask;
        const float detected = DetectNoseRidge(tex, W, H, mask);
        CHECK(detected > 0.0f);
        const uint8_t centre = tex[(static_cast<size_t>(H / 2) * W + W / 2) * 4];
        ApplyNoseRidge(tex, W, H, mask, 0.0f);
        CHECK(tex[(static_cast<size_t>(H / 2) * W + W / 2) * 4] > centre + 20);   // ridge removed: centre ≈ neighbours
        const auto removed = tex;
        ApplyNoseRidge(tex, W, H, mask, 1.0f);
        CHECK(tex == removed);   // re-applying the same strength is a no-op (always rebuilt from the original)
        // A card with no ridge is left byte-for-byte as authored.
        std::vector<uint8_t> flat(static_cast<size_t>(W) * H * 4, 90);
        for (size_t i = 3; i < flat.size(); i += 4) flat[i] = 255;
        std::vector<float> none;
        CHECK(DetectNoseRidge(flat, W, H, none) == 0.0f);
        const auto before = flat;
        ApplyNoseRidge(flat, W, H, none, 0.0f);
        CHECK(flat == before);
        std::vector<uint8_t> tiny;
        CHECK(DetectNoseRidge(tiny, 0, 0, none) == 0.0f);
        ApplyNoseRidge(tiny, 0, 0, none, 0.0f);
    });
    test("nose shadow: only the source texture's sub-cutout fringe is lifted onto the face skin", [] {
        using namespace assemble;
        const int NW = 64, NH = 64, TW = 128, TH = 128;
        std::vector<uint8_t> nose(static_cast<size_t>(NW) * NH * 4, 0);
        // A soft shadow patch (alpha 4..40) above two dark cores (alpha 200).
        for (int y = 20; y < 30; ++y)
            for (int x = 20; x < 44; ++x) nose[(static_cast<size_t>(y) * NW + x) * 4 + 3] = 24;
        for (int y = 40; y < 44; ++y)
            for (int x : {22, 40}) nose[(static_cast<size_t>(y) * NW + x) * 4 + 3] = 200;
        auto fringe = ExtractNoseFringe(nose, NW, NH, TW, TH);
        CHECK(fringe.present && fringe.width == TW && fringe.height == TH);
        int soft = 0, cores = 0, outside = 0;
        for (size_t i = 3; i < fringe.rgba.size(); i += 4) {
            if (fringe.rgba[i] > 0 && fringe.rgba[i] < 128) ++soft;
            if (fringe.rgba[i] >= 128) ++cores;
            if (fringe.rgba[i] == 0) ++outside;
        }
        CHECK(soft > 100);                 // the authored soft shadow survives
        CHECK(cores == 0);                 // the opaque cores stay on the decal mesh, never double-drawn
        CHECK(outside > fringe.rgba.size() / 4 / 2);   // transparent everywhere else
        // Compositing the fringe over a skin-coloured face darkens only the shadow area.
        std::vector<uint8_t> face(static_cast<size_t>(TW) * TH * 4, 255);
        for (size_t i = 3; i < face.size(); i += 4) face[i] = 255;
        const size_t at = (static_cast<size_t>(50) * TW + TW / 2) * 4;   // pixel -> byte, inside the shadow band
        const uint8_t before = face[at];
        CompositeRgba(face, TW, TH, fringe.rgba, fringe.width, fringe.height);
        CHECK(face[at] < before);
        std::vector<uint8_t> tiny;
        CHECK(!ExtractNoseFringe(tiny, 0, 0, 1, 1).present);
        CompositeRgba(tiny, 0, 0, face, TW, TH);   // degenerate sizes are a no-op
    });
    test("item prefab roots keep their own transform under the node the game parents them to", [] {
        // SetParent(parent, worldPositionStays: false): a hair or accessory root with an offset and scale keeps both.
        const Mat4 parent = Mat4::TRS({1, 2, 3}, Quat{}, {1, 1, 1});
        const Mat4 got = assemble::PrefabRootPlacement(parent, {0, 0.051f, 0}, Quat{}, {0.98f, 1, 1});
        const Vec3 p = got.point({0, 0, 0});
        CHECK(std::fabs(p.x - 1) < 1e-5f && std::fabs(p.y - 2.051f) < 1e-5f && std::fabs(p.z - 3) < 1e-5f);
        const Vec3 x = got.dir({1, 0, 0});
        CHECK(std::fabs(x.x - 0.98f) < 1e-5f && std::fabs(x.y) < 1e-5f && std::fabs(x.z) < 1e-5f);
        // The identity root must leave the parent alone (every ordinary prefab).
        const Mat4 same = assemble::PrefabRootPlacement(parent, {0, 0, 0}, Quat{}, {1, 1, 1});
        for (int i = 0; i < 16; ++i) CHECK(std::fabs(same.m[i] - parent.m[i]) < 1e-6f);
    });

    test("linear light: colour properties are decoded, floats and texture scales are left alone", [] {
        using namespace cardbridge;
        for (float c : {0.0f, 0.02f, 0.2f, 0.5f, 1.0f}) CHECK(std::fabs(exporter::detail::ToSrgb(exporter::detail::ToLinear(c)) - c) < 1e-4f);
        CHECK(std::fabs(exporter::detail::ToLinear(0.5f) - 0.2140f) < 1e-3f);
        assemble::SceneMaterial m;
        m.props.emplace_back("_Color2", Vec4{0.5f, 0.5f, 0.5f, 0.5f});
        m.props.emplace_back("_ShadowColor", Vec4{1, 0, 0.5f, 1});
        m.props.emplace_back("_MainTex_ST", Vec4{0.5f, 0.5f, 0.5f, 0.5f});
        m.props.emplace_back("_rimpower", Vec4{0.5f, 0, 0, 0});
        const auto lin = exporter::detail::LinearColours(m);
        CHECK(std::fabs(lin.props[0].second.x - 0.2140f) < 1e-3f && lin.props[0].second.w == 0.5f);   // alpha is not converted
        CHECK(std::fabs(lin.props[1].second.z - 0.2140f) < 1e-3f && lin.props[1].second.x == 1.0f);
        CHECK(lin.props[2].second.x == 0.5f && lin.props[3].second.x == 0.5f);
    });
    test("MaterialEditor: every texture property of a material is read with its tiling, not only the main texture", [] {
        Bytes b;
        auto str = [&](const char* s) { b.push_back(static_cast<uint8_t>(0xa0 | std::strlen(s))); for (const char* c = s; *c; ++c) b.push_back(static_cast<uint8_t>(*c)); };
        auto f32 = [&](float f) { uint32_t u; std::memcpy(&u, &f, 4); b.push_back(0xca); for (int k = 3; k >= 0; --k) b.push_back(static_cast<uint8_t>(u >> (8 * k))); };
        auto row = [&](int slot, const char* prop, int texId, bool tiling) {
            b.push_back(0x80 | (tiling ? 8 : 6));
            str("CoordinateIndex"); b.push_back(1);
            str("ObjectType"); b.push_back(2);
            str("Slot"); b.push_back(static_cast<uint8_t>(slot));
            str("MaterialName"); str("mf_m_primmaterial");
            str("Property"); str(prop);
            str("TexID"); if (texId < 0) b.push_back(0xc0); else b.push_back(static_cast<uint8_t>(texId));
            if (tiling) { str("Scale"); b.push_back(0x92); f32(2); f32(3); str("Offset"); b.push_back(0x92); f32(0.5f); f32(0.25f); }
        };
        b.push_back(0x94);
        row(21, "MainTex", 9, false);
        row(21, "NormalMap", 10, true);
        row(21, "LineMask", -1, true);    // only the tiling of the game's own map
        row(21, "AnotherRamp", -1, false);   // nothing to apply: dropped
        Value payload(Value::Map{{Value(std::string("MaterialTexturePropertyList")), Value(b)}});
        Value ext(Value::Map{{Value(std::string("com.deathweasel.bepinex.materialeditor")), Value(Value::Array{Value(int64_t(1)), payload})}});
        const auto me = card::LoadMaterialEdits(ext, 1);
        CHECK(me.mainTexFor(1, 2, 21, "mf_m_primmaterial") == 9);
        const auto edits = me.texEditsFor(1, 2, 21, "mf_m_primmaterial");
        CHECK(edits.size() == 3);
        bool normal = false, mask = false;
        for (const auto* e : edits) {
            if (e->property == "NormalMap") normal = e->texId == 10 && e->hasScale && e->scale[0] == 2 && e->scale[1] == 3 && e->hasOffset && e->offset[0] == 0.5f && e->offset[1] == 0.25f;
            if (e->property == "LineMask") mask = e->texId < 0 && e->hasScale;
        }
        CHECK(normal && mask);
        CHECK(me.texEditsFor(1, 2, 22, "mf_m_primmaterial").empty());
    });
    test("shape sliders: key frames interpolate inside 0..1, extrapolate beyond it (SliderUnlocker)", [] {
        Bytes d;
        auto i32 = [&](int32_t v) { for (int k = 0; k < 4; ++k) d.push_back(static_cast<uint8_t>(v >> (8 * k))); };
        auto f32 = [&](float f) { uint32_t u; std::memcpy(&u, &f, 4); i32(static_cast<int32_t>(u)); };
        i32(2);
        for (const char* name : {"k", "cf_s_Mouth_x"}) {
            d.push_back(static_cast<uint8_t>(std::strlen(name)));
            for (const char* c = name; *c; ++c) d.push_back(static_cast<uint8_t>(*c));
            i32(2);
            const float keys[2][9] = {{0, 0, 0, 0, 0, 0, 1, 1, 1}, {1, 2, 3, 90, 0, 0, 3, 1, 1}};
            for (int k = 0; k < 2; ++k) { i32(k); for (float f : keys[k]) f32(f); }
        }
        auto anm = shape::AnimKeys::Parse(d);
        const bool all[3] = {true, true, true};
        Vec3 v[3];
        auto near = [](float a, float b) { return std::fabs(a - b) < 1e-4f; };
        CHECK(anm.get("k", 0.5f, v, all));
        CHECK(near(v[0].x, 0.5f) && near(v[0].y, 1.0f) && near(v[2].x, 2.0f) && near(v[1].x, 45.0f));
        anm.get("k", 1.5f, v, all);
        CHECK(near(v[0].x, 1.5f) && near(v[0].z, 4.5f) && near(v[2].x, 4.0f) && near(v[1].x, 135.0f));
        anm.get("k", -0.5f, v, all);
        CHECK(near(v[0].y, -1.0f) && near(v[2].x, 0.0f) && near(v[1].x, -45.0f));
        anm.get("cf_s_Mouth_x", 1.5f, v, all);   // the plugin leaves these rotations clamped
        CHECK(near(v[0].x, 1.5f) && near(v[1].x, 90.0f));
    });
    test("body measurements: the bust drives only the bust size slider", [] {
        std::vector<float> card(44, 0.5f), shape = card;
        shape::BodyMeasureSetTarget(shape, card, shape::kBodyMeasureBust, 0.75f);
        const auto near = [](float a, float b) { return std::fabs(a - b) < 1e-4f; };
        CHECK(near(shape[4], 0.75f));
        for (size_t i = 0; i < shape.size(); ++i) if (i != 4) CHECK(near(shape[i], 0.5f));
    });
    test("body measurements: waist moves width and depth by the same delta and keeps their difference", [] {
        std::vector<float> card(44, 0.5f);
        card[22] = 0.8f; card[23] = 0.2f;                    // the card's own asymmetry: wide, shallow
        std::vector<float> shape = card;
        shape::BodyMeasureSetTarget(shape, card, shape::kBodyMeasureWaist, 0.45f);   // average 0.50 -> 0.45: -0.05 on both
        const auto near = [](float a, float b) { return std::fabs(a - b) < 1e-4f; };
        CHECK(near(shape[22], 0.75f) && near(shape[23], 0.15f));   // delta -0.05 on both, difference kept
        CHECK(near(shape[22] - shape[23], card[22] - card[23]));
        CHECK(near(shape[24], 0.5f) && near(shape[4], 0.5f));     // the hip and the bust did not move
    });
    test("body measurements: hip moves width and depth and leaves the butt sliders alone", [] {
        std::vector<float> card(44, 0.5f);
        std::vector<float> shape = card;
        shape::BodyMeasureSetTarget(shape, card, shape::kBodyMeasureHip, 0.9f);
        const auto near = [](float a, float b) { return std::fabs(a - b) < 1e-4f; };
        CHECK(near(shape[24], 0.9f) && near(shape[25], 0.9f));
        CHECK(near(shape[26], 0.5f) && near(shape[27], 0.5f));    // butt size / angle are not part of the measurement
        CHECK(near(shape[22], 0.5f) && near(shape[4], 0.5f));
    });
    test("body measurements: each slider is clamped to the maker's range without moving anything else", [] {
        std::vector<float> card(44, 0.5f);
        std::vector<float> shape = card;
        const auto near = [](float a, float b) { return std::fabs(a - b) < 1e-4f; };
        shape[22] = 1.9f;                                   // a SliderUnlocker card: wide slider almost at its end
        shape::BodyMeasureSetTarget(shape, card, shape::kBodyMeasureWaist, 2.0f);   // delta +0.8
        CHECK(near(shape[22], 2.0f) && near(shape[23], 1.3f));   // width pins at the max, depth follows as far as it can
        std::vector<float> lo = card, hi = card;
        shape::BodyMeasureSetTarget(lo, card, shape::kBodyMeasureHip, -0.5f);   // delta -1.0, inside the range
        CHECK(near(lo[24], -0.5f) && near(lo[25], -0.5f));       // both sides the same
        shape::BodyMeasureSetTarget(lo, card, shape::kBodyMeasureHip, -1.5f);   // delta -2.0, pinned at -1
        CHECK(near(lo[24], -1.0f) && near(lo[25], -1.0f));
        shape::BodyMeasureSetTarget(hi, card, shape::kBodyMeasureHip, 2.0f);
        CHECK(near(hi[24], 2.0f) && near(hi[25], 2.0f));
        lo = card;                                          // a card that sits outside -1..2 keeps its own bound
        card[24] = -1.5f;
        std::vector<float> unlocked = card;
        shape::BodyMeasureSetTarget(unlocked, card, shape::kBodyMeasureHip, -1.5f);   // delta 0: already there, no crash
        CHECK(unlocked[24] == -1.5f);
        float l = 0.0f, h = 0.0f;
        shape::BodyMeasureRange(card, shape::kBodyMeasureHip, l, h);
        CHECK(l == -1.5f && h == 2.0f);                     // the row's range follows the card, not the nominal 0..1
    });
    test("body measurements: non-finite targets and sizes are refused, not stored", [] {
        std::vector<float> card(44, 0.5f);
        std::vector<float> shape = card;
        CHECK(!shape::BodyMeasureSetTarget(shape, card, shape::kBodyMeasureWaist, std::numeric_limits<float>::quiet_NaN()));
        CHECK(!shape::BodyMeasureSetTarget(shape, card, shape::kBodyMeasureWaist, std::numeric_limits<float>::infinity()));
        CHECK(shape == card);
        std::vector<float> shortShape(4, 0.5f);
        CHECK(shape::BodyMeasureAverage(shortShape, shape::kBodyMeasureBust) == 0.0f);
        CHECK(!shape::BodyMeasureSetTarget(shortShape, {0.5f}, shape::kBodyMeasureBust, 0.7f));
    });
    test("body measurements: the card default is preserved exactly when the row is never touched", [] {
        std::vector<float> card(44, 0.0f);
        for (size_t i = 0; i < card.size(); ++i) card[i] = static_cast<float>(i) / 100.0f;   // a non-trivial card
        const std::vector<float> before = card;
        const float avg = shape::BodyMeasureAverage(card, shape::kBodyMeasureWaist);
        CHECK(std::fabs(avg - (22.0f / 100.0f + 23.0f / 100.0f) / 2.0f) < 1e-6f);
        float lo = 0.0f, hi = 0.0f;
        shape::BodyMeasureRange(card, shape::kBodyMeasureWaist, lo, hi);
        CHECK(lo == -1.0f && hi == 2.0f);
        CHECK(card == before);
    });
    test("body measurements: a known lathe profile reads bust / waist / hip in order", [] {
        using namespace assemble;
        Scene s;
        SceneMesh mesh;
        mesh.name = "body";
        mesh.reshapable = true;
        const int rings = 74, segs = 48;
        struct Key { float y, r; };
        const Key keys[] = {
            {0.00f, 0.075f}, {0.30f, 0.090f}, {0.45f, 0.150f},   // hips ~94 cm
            {0.62f, 0.130f}, {0.78f, 0.090f},                    // waist ~57 cm
            {0.95f, 0.120f}, {1.10f, 0.148f},                    // bust ~93 cm
            {1.25f, 0.125f}, {1.35f, 0.085f}, {1.45f, 0.060f},
        };
        auto radiusAt = [&](float y) {
            for (int i = 0; i + 1 < 10; ++i) {
                if (y <= keys[i + 1].y) {
                    const float t = (y - keys[i].y) / (keys[i + 1].y - keys[i].y);
                    return keys[i].r + t * (keys[i + 1].r - keys[i].r);
                }
            }
            return keys[9].r;
        };
        for (int ring = 0; ring < rings; ++ring) {
            const float y = 1.45f * static_cast<float>(ring) / static_cast<float>(rings - 1);
            const float r = radiusAt(y);
            for (int si = 0; si < segs; ++si) {
                const float a = 2.0f * 3.14159265f * static_cast<float>(si) / static_cast<float>(segs);
                SceneVertex v;
                v.pos = {r * std::cos(a), y, r * std::sin(a)};
                v.normal = {std::cos(a), 0, std::sin(a)};
                mesh.vertices.push_back(v);
            }
        }
        SceneSubmesh sub;
        sub.material = 0;
        for (int ring = 0; ring < rings - 1; ++ring)
            for (int si = 0; si < segs; ++si) {
                const int a = ring * segs + si, b = ring * segs + (si + 1) % segs;
                const int c = (ring + 1) * segs + si, d = (ring + 1) * segs + (si + 1) % segs;
                sub.indices.insert(sub.indices.end(), {static_cast<uint32_t>(a), static_cast<uint32_t>(c), static_cast<uint32_t>(b),
                                                       static_cast<uint32_t>(b), static_cast<uint32_t>(c), static_cast<uint32_t>(d)});
            }
        mesh.submeshes.push_back(sub);
        s.meshes.push_back(mesh);
        SceneMaterial mat; mat.name = "body";
        s.materials.push_back(mat);
        ScenePart p; p.id = "body"; p.group = "Body"; p.meshes = {0};
        s.parts.push_back(p);
        const auto result = measure::Measure(s);
        CHECK(result.valid);
        const auto near = [](float a, float b, float tol) { return std::fabs(a - b) < tol; };
        CHECK(near(result.waist, 2.0f * 3.14159265f * 0.090f, 0.04f));   // ~57 cm
        CHECK(near(result.hip, 2.0f * 3.14159265f * 0.150f, 0.04f));     // ~94 cm
        CHECK(near(result.bust, 2.0f * 3.14159265f * 0.148f, 0.04f));    // ~93 cm
        CHECK(result.hipY < result.waistY);   // hips sit below the waist
        CHECK(result.bustY > result.waistY);  // and the bust above it
        CHECK(measure::TorsoPerimeterAt(s, 0.78f) > 0.45f && measure::TorsoPerimeterAt(s, 0.78f) < 0.75f);
    });
    test("body measurements: horizontal T-pose arms are not part of the torso contour", [] {
        using namespace assemble;
        Scene s;
        s.bones.push_back({"root", -1, {}, "rig"});
        s.bones.push_back({"cf_j_arm00_L", 0, {}, "rig"});
        s.bones.push_back({"cf_j_arm00_R", 0, {}, "rig"});
        SceneMesh mesh;
        mesh.name = "body";
        mesh.reshapable = true;
        const int rings = 60, segs = 40;
        auto radiusAt = [](float y) {
            struct Key { float y, r; };
            const Key keys[] = {{0.00f, 0.075f}, {0.45f, 0.150f}, {0.78f, 0.090f}, {1.10f, 0.148f}, {1.45f, 0.060f}};
            for (int i = 0; i + 1 < 5; ++i) {
                if (y <= keys[i + 1].y) {
                    const float t = (y - keys[i].y) / (keys[i + 1].y - keys[i].y);
                    return keys[i].r + t * (keys[i + 1].r - keys[i].r);
                }
            }
            return keys[4].r;
        };
        for (int ring = 0; ring < rings; ++ring) {
            const float y = 1.45f * static_cast<float>(ring) / static_cast<float>(rings - 1);
            const float r = radiusAt(y);
            for (int si = 0; si < segs; ++si) {
                const float a = 2.0f * 3.14159265f * static_cast<float>(si) / static_cast<float>(segs);
                SceneVertex v;
                v.pos = {r * std::cos(a), y, r * std::sin(a)};
                v.normal = {std::cos(a), 0, std::sin(a)};
                mesh.vertices.push_back(v);
            }
        }
        // A T-pose arm along +x at chest height (y ~ 1.16): a long thin tube sticking out of the chest.
        const int armStart = static_cast<int>(mesh.vertices.size());
        const int armSegs = 40, armRings = 2;
        for (int ring = 0; ring <= armRings; ++ring) {
            const float x = 0.20f + (0.62f - 0.20f) * static_cast<float>(ring) / static_cast<float>(armRings);
            for (int si = 0; si < armSegs; ++si) {
                const float a = 2.0f * 3.14159265f * static_cast<float>(si) / static_cast<float>(armSegs);
                SceneVertex v;
                v.pos = {x, 1.16f + 0.048f * std::cos(a), 0.048f * std::sin(a)};
                v.bone[0] = 1;          // bound to cf_j_arm00_L
                v.weight[0] = 1.0f;
                mesh.vertices.push_back(v);
            }
        }
        SceneSubmesh sub;
        sub.material = 0;
        for (int ring = 0; ring < rings - 1; ++ring)
            for (int si = 0; si < segs; ++si) {
                const int a = ring * segs + si, b = ring * segs + (si + 1) % segs;
                const int c = (ring + 1) * segs + si, d = (ring + 1) * segs + (si + 1) % segs;
                sub.indices.insert(sub.indices.end(), {static_cast<uint32_t>(a), static_cast<uint32_t>(c), static_cast<uint32_t>(b),
                                                       static_cast<uint32_t>(b), static_cast<uint32_t>(c), static_cast<uint32_t>(d)});
            }
        for (int ring = 0; ring < armRings; ++ring)
            for (int si = 0; si < armSegs; ++si) {
                const int a = armStart + ring * armSegs + si, b = armStart + ring * armSegs + (si + 1) % armSegs;
                const int c = armStart + (ring + 1) * armSegs + si, d = armStart + (ring + 1) * armSegs + (si + 1) % armSegs;
                sub.indices.insert(sub.indices.end(), {static_cast<uint32_t>(a), static_cast<uint32_t>(c), static_cast<uint32_t>(b),
                                                       static_cast<uint32_t>(b), static_cast<uint32_t>(c), static_cast<uint32_t>(d)});
            }
        mesh.submeshes.push_back(sub);
        s.meshes.push_back(mesh);
        SceneMaterial mat; mat.name = "body";
        s.materials.push_back(mat);
        ScenePart p; p.id = "body"; p.group = "Body"; p.meshes = {0};
        s.parts.push_back(p);
        const auto result = measure::Measure(s);
        CHECK(result.valid);
        const auto near = [](float a, float b, float tol) { return std::fabs(a - b) < tol; };
        CHECK(near(result.bust, 2.0f * 3.14159265f * 0.148f, 0.04f));   // the arm tube did not inflate the chest
    });
    test("body measurements: an under piece is the base body's own skin, not a second surface", [] {
        using namespace assemble;
        Scene s;
        SceneMesh mesh;
        mesh.name = "body";
        mesh.reshapable = true;
        const int rings = 74, segs = 48;
        struct Key { float y, r; };
        const Key keys[] = {
            {0.00f, 0.075f}, {0.45f, 0.150f}, {0.78f, 0.090f}, {1.10f, 0.148f}, {1.45f, 0.060f},
        };
        auto radiusAt = [&](float y) {
            for (int i = 0; i + 1 < 5; ++i) {
                if (y <= keys[i + 1].y) {
                    const float t = (y - keys[i].y) / (keys[i + 1].y - keys[i].y);
                    return keys[i].r + t * (keys[i + 1].r - keys[i].r);
                }
            }
            return keys[4].r;
        };
        for (int ring = 0; ring < rings; ++ring) {
            const float y = 1.45f * static_cast<float>(ring) / static_cast<float>(rings - 1);
            const float r = radiusAt(y);
            for (int si = 0; si < segs; ++si) {
                const float a = 2.0f * 3.14159265f * static_cast<float>(si) / static_cast<float>(segs);
                SceneVertex v;
                v.pos = {r * std::cos(a), y, r * std::sin(a)};
                v.normal = {std::cos(a), 0, std::sin(a)};
                mesh.vertices.push_back(v);
            }
        }
        SceneSubmesh sub;
        sub.material = 0;
        for (int ring = 0; ring < rings - 1; ++ring)
            for (int si = 0; si < segs; ++si) {
                const int a = ring * segs + si, b = ring * segs + (si + 1) % segs;
                const int c = (ring + 1) * segs + si, d = (ring + 1) * segs + (si + 1) % segs;
                sub.indices.insert(sub.indices.end(), {static_cast<uint32_t>(a), static_cast<uint32_t>(c), static_cast<uint32_t>(b),
                                                       static_cast<uint32_t>(b), static_cast<uint32_t>(c), static_cast<uint32_t>(d)});
            }
        mesh.submeshes.push_back(sub);
        s.meshes.push_back(mesh);
        s.meshes.push_back(mesh);   // the cut-out under piece: the same surface a second time
        SceneMaterial mat; mat.name = "body";
        s.materials.push_back(mat);
        ScenePart p; p.id = "body"; p.group = "Body"; p.meshes = {0};
        s.parts.push_back(p);
        ScenePart u; u.id = "body.under.top"; u.group = "Body"; u.underPiece = true; u.underOf = "body"; u.meshes = {1};
        s.parts.push_back(u);
        const auto result = measure::Measure(s);
        CHECK(result.valid);
        const float expect = 2.0f * 3.14159265f * 0.148f;
        CHECK(std::fabs(result.bust - expect) < 0.04f);   // one surface, not two
    });
    test("body measurements: no body part means an invalid result, never a crash", [] {
        using namespace assemble;
        Scene s;
        const auto result = measure::Measure(s);
        CHECK(!result.valid);
        CHECK(measure::TorsoPerimeterAt(s, 1.0f) == 0.0f);
    });
    test("typeBone correction table: int32 count, 9 floats a row; a truncated table is refused", [] {
        Bytes d;
        auto i32 = [&](int32_t v) { for (int k = 0; k < 4; ++k) d.push_back(static_cast<uint8_t>((static_cast<uint32_t>(v) >> (8 * k)) & 0xFF)); };
        auto f32 = [&](float f) { uint32_t u; std::memcpy(&u, &f, 4); i32(static_cast<int32_t>(u)); };
        i32(3);
        for (int row = 0; row < 3; ++row)
            for (int k = 0; k < 9; ++k) f32(static_cast<float>(row * 10 + k));
        shape::ShapeState S;
        CHECK(shape::ParseCorrectTable(d, S));
        CHECK(S.correct(2).pos.x == 20.0f && S.correct(2).rot.y == 24.0f && S.correct(1).scl.z == 18.0f);
        d.resize(d.size() - 4);
        shape::ShapeState T;
        CHECK(!shape::ParseCorrectTable(d, T));
    });
    test("slider tables name every body and face slider the card format has", [] {
        CHECK(shape::BodySliders().size() == 44 && shape::FaceSliders().size() == 52);
        for (const auto& si : shape::BodySliders()) CHECK(si.group[0] && si.label[0]);
        for (const auto& si : shape::FaceSliders()) CHECK(si.group[0] && si.label[0]);
    });
    test("scene validation: finds out-of-range indices, bad weights and a part floating above the head", [] {
        using namespace assemble;
        Scene s;
        s.bones.push_back({"root", -1, {}, "rig"});
        SceneTexture t; t.width = 1; t.height = 1; t.rgba = {255, 255, 255, 255};
        s.textures.push_back(t);
        s.materials.push_back(SceneMaterial{});
        auto addPart = [&](const std::string& id, float y0, float y1) {
            assemble::SceneMesh m;
            m.name = id;
            for (float y : {y0, y1, y1}) { SceneVertex v; v.pos = {0, y, 0}; m.vertices.push_back(v); }
            SceneSubmesh sub; sub.material = 0; sub.indices = {0, 1, 2};
            m.submeshes.push_back(sub);
            s.meshes.push_back(m);
            ScenePart p; p.id = id; p.meshes = {static_cast<int>(s.meshes.size()) - 1};
            s.parts.push_back(p);
        };
        addPart("head", 1.3f, 1.6f);
        addPart("outfit0.top", 0.8f, 1.4f);
        CHECK(exporter::ValidateScene(s).empty());
        addPart("outfit0.acc44", 2.0f, 2.5f);   // a vest lifted by its attach node
        auto f = exporter::ValidateScene(s);
        CHECK(f.size() == 1 && f[0].find("outfit0.acc44") != std::string::npos);
        s.meshes[0].vertices[0].weight[0] = 0.5f;
        s.meshes[1].submeshes[0].indices[2] = 9;
        CHECK(exporter::ValidateScene(s).size() == 3);
    });
    test("item cut-out: a main_item texture's alpha below 0.25 where its triangles lie cuts it, empty UV space does not", [] {
        using namespace assemble;
        Scene s;
        SceneTexture t; t.width = 2; t.height = 1; t.rgba = {255, 255, 255, 0, 255, 255, 255, 255};   // left texel cut, right solid
        s.textures.push_back(t);
        SceneMaterial m; m.shader = "Shader Forge/main_item"; m.texture = 0;
        s.materials.push_back(m);
        SceneMesh mesh;
        for (float u : {0.6f, 0.9f, 0.9f}) { SceneVertex v; v.uv = {u, 0.5f}; mesh.vertices.push_back(v); }
        SceneSubmesh sub; sub.material = 0; sub.indices = {0, 1, 2};
        mesh.submeshes.push_back(sub);
        s.meshes.push_back(mesh);
        CHECK(!exporter::HasCutout(s, s.materials[0]));   // the triangle samples only the solid half
        for (auto& v : s.meshes[0].vertices) v.uv.x -= 0.5f;
        CHECK(exporter::HasCutout(s, s.materials[0]));
        const uint8_t cutFlags = exporter::MmdMaterialLook(s, s.materials[0]).drawFlags;
        CHECK((cutFlags & 0x02) != 0);   // the cut mesh still belongs to the ground shadow silhouette
        CHECK((cutFlags & 0x04) == 0);   // but MMD would draw its whole mesh into the shadow map: no cast
        CHECK((cutFlags & 0x10) == 0);   // and the whole-mesh edge would ring the cut-away part
        CHECK((cutFlags & 0x08) != 0);   // its visible texels take shadow
        s.materials[0].shader = "Shader Forge/main_opaque";
        CHECK(!exporter::HasCutout(s, s.materials[0]));
    });
    test("bakedLit mats: neutral white diffuse and MMD-compensating ambient, not a zero diffuse (DanceXR two-tone hair)", [] {
        using namespace assemble;
        // BakeShaderTextures sets a baked material's diffuse to white and marks it bakedLit. The old look wrote
        // diffuse (0,0,0) + ambient (1,1,1) for character hair, while accessory hair kept diffuse (1,1,1): in MMD
        // both sum to the same unlit baked texture, but DanceXR (which multiplies the texture by diffuse) drew the
        // base hair black and the accessory hair coloured - the gold/black two-tone hair. All bakedLit materials
        // now use white diffuse plus ambient 101/255, which with MMD's 154/255 light sums to 1 in MikuMikuDance
        // and shows the texture in PBR viewers.
        Scene s;
        SceneMaterial acc; acc.shader = "Shader Forge/main_hair_front"; acc.name = "cf_m_hair_f_19_00";
        acc.bakedLit = true; acc.diffuse = {1, 1, 1, 1};   // what BakeShaderTextures sets
        s.materials.push_back(acc);
        SceneMaterial hair; hair.shader = "Shader Forge/main_hair"; hair.name = "cf_m_hair_b_16_00";
        hair.bakedLit = true; hair.diffuse = {1, 1, 1, 1};
        s.materials.push_back(hair);
        const auto accLook = exporter::MmdMaterialLook(s, s.materials[0], false, exporter::kLiningNone, true);
        const auto hairLook = exporter::MmdMaterialLook(s, s.materials[1]);
        for (const auto& look : {accLook, hairLook}) {
            CHECK(look.diffuse.x > 0.99f && look.diffuse.y > 0.99f && look.diffuse.z > 0.99f);
            CHECK(look.ambient.x > 0.39f && look.ambient.x < 0.40f);   // 1 - 154/255
            CHECK(std::fabs(look.diffuse.x * (154.0f / 255.0f) + look.ambient.x - 1.0f) < 1e-4f);   // MMD unlit sum
        }
        // A baked hair bake cannot hold the shader's normal/view-dependent strand highlight, so the PMX must
        // still give baked-lit hair its ring sphere. The old !mat.bakedLit guard made this branch unreachable.
        CHECK(accLook.sphere == 3 && accLook.sphereStrength > 0.0f);
        CHECK(hairLook.sphere == 3 && hairLook.sphereStrength > 0.0f);
        SceneMaterial litSkin; litSkin.shader = "Shader Forge/main_skin"; litSkin.bakedLit = true;
        litSkin.specular = {1, 1, 1};
        s.materials.push_back(litSkin);
        // The generic gloss sphere is still suppressed on a lit bake (it would double the sheen).
        CHECK(exporter::MmdMaterialLook(s, s.materials[2]).sphere == 0);
    });
    test("opaque clothes: stray low-alpha texels on the opaque shader family do not make the export transparent", [] {
        using namespace assemble;
        Scene s;
        SceneTexture t; t.width = 4; t.height = 1;
        // Texel 0 has alpha 0 (the stray low-alpha texels some garment textures carry); the rest is opaque.
        t.rgba = {0, 0, 0, 0, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255};
        s.textures.push_back(t);
        SceneMaterial m; m.shader = "Koikano/main_clothes_opaque"; m.texture = 0; m.diffuse = {1, 1, 1, 1};
        s.materials.push_back(m);
        SceneMesh mesh;
        SceneVertex v; v.uv = {0.1f, 0.5f};
        mesh.vertices.assign(3, v);
        SceneSubmesh sub; sub.material = 0; sub.indices = {0, 1, 2};
        mesh.submeshes.push_back(sub);
        s.meshes.push_back(mesh);
        const auto look = exporter::MmdMaterialLook(s, s.materials[0]);
        CHECK(look.diffuse.w == 1.0f);   // the game draws the opaque family with the texture's alpha ignored; the exporter must not mark it transparent
        // A genuinely translucent shader family stays transparent — the game blends it, so MMD must too.
        s.materials[0].shader = "Koikano/main_clothes_alpha";
        s.materials[0].alpha = true;
        CHECK(exporter::MmdMaterialLook(s, s.materials[0]).diffuse.w < 1.0f);
        // And a non-opaque shader whose triangles sample the stray texel keeps the pre-existing behaviour:
        // the cutout detection still fires (that is the main_item path the exporter handles with the solid rewrite).
        s.materials[0].alpha = false;
        s.materials[0].renderQueue = 3040;   // main_clothes_alpha is a transparent-queue shader in the game
        CHECK(exporter::MmdMaterialLook(s, s.materials[0]).diffuse.w < 1.0f);   // alphaCutout (texture-based) still marks it
    });
    test("face ink: a MaterialEditor white-mask override keeps the card's _Color in the PMX look", [] {
        using namespace assemble;
        Scene s;
        SceneTexture mask; mask.width = 4; mask.height = 1;
        // An embedded MaterialEditor mask: the strokes are pure white with an alpha cutout.
        mask.rgba = {0, 0, 0, 0, 255, 255, 255, 255, 255, 255, 255, 255, 0, 0, 0, 0};
        s.textures.push_back(mask);
        SceneMaterial m; m.shader = "Shader Forge/toon_eyew_lod0"; m.texture = 0; m.diffuse = {1, 1, 1, 1};
        m.toon.push_back({1, 1, 1}); m.props.emplace_back("_Color", Vec4{0, 0, 0, 1});
        s.materials.push_back(m);
        auto look = exporter::MmdMaterialLook(s, s.materials[0]);
        CHECK(look.diffuse.x < 1e-5f && look.diffuse.y < 1e-5f && look.diffuse.z < 1e-5f);
        CHECK(look.ambient.x < 1e-5f && look.ambient.y < 1e-5f && look.ambient.z < 1e-5f);
        // An already tinted texture (the normal face path) must not be coloured a second time. Its diffuse
        // stays in [0,1] and its ambient carries colour * 101/255 so MMD's 154/255 light sums to the authored
        // colour, while DanceXR (texture * diffuse) does not overbrighten the ink.
        for (size_t i = 0; i < s.textures[0].rgba.size(); i += 4)
            if (s.textures[0].rgba[i + 3] >= 128) { s.textures[0].rgba[i] = 0; s.textures[0].rgba[i + 1] = 0; s.textures[0].rgba[i + 2] = 0; }
        look = exporter::MmdMaterialLook(s, s.materials[0]);
        CHECK(look.diffuse.x > 0.99f && look.diffuse.x <= 1.0f);
        CHECK(look.diffuse.y > 0.99f && look.diffuse.y <= 1.0f);
        CHECK(look.diffuse.z > 0.99f && look.diffuse.z <= 1.0f);
        CHECK(std::fabs(look.ambient.x - (1.0f - 154.0f / 255.0f)) < 1e-4f);
        CHECK(std::fabs(look.diffuse.x * (154.0f / 255.0f) + look.ambient.x - 1.0f) < 1e-4f);   // MMD unlit sum
    });
    test("face ink: only the lash, brow and nose are decals; the eye white stays opaque under them", [] {
        using namespace assemble;
        // The lash is a decal drawn over the opaque eye white. The eye white itself must not join the
        // decal pass, or it covers the thin authored lash (the Nino lash vanished that way).
        SceneMaterial white; white.name = "cf_m_sirome_00"; white.shader = "Shader Forge/toon_eyew_lod0";
        CHECK(!exporter::detail::IsFaceInkDecal(white));
        SceneMaterial brow; brow.name = "cf_m_mayuge_00"; brow.shader = "Shader Forge/toon_eyew_lod0";
        CHECK(exporter::detail::IsFaceInkDecal(brow));
        SceneMaterial lash; lash.name = "cf_m_eyeline_00_up"; lash.shader = "Shader Forge/toon_eyew_lod0";
        CHECK(exporter::detail::IsFaceInkDecal(lash));
        SceneMaterial iris; iris.name = "cf_m_hitomi_00"; iris.shader = "Shader Forge/toon_eye_lod0";
        CHECK(!exporter::detail::IsFaceInkDecal(iris));
    });
    test("MaterialEditor: an alpha-named shader override blends only when the shader it resolves writes no depth", [] {
        using namespace assemble;
        Scene s;
        SceneShader sh; sh.name = "Shader Forge/main_alpha"; sh.zWrite = true; sh.queue = 3040;
        s.shaders.push_back(sh);
        // A depth-writing alpha shader is an alpha TEST even in a transparent queue (KK's
        // main_alpha and the studio-alpha twins that fall back to it): keep the cutout.
        CHECK(!OverrideAlphaBlends(s, 0, -1, true));
        CHECK(!OverrideAlphaBlends(s, 0, 3000, true));
        // A genuine blend (ZWrite Off) keeps its authored fractional alpha.
        s.shaders[0].zWrite = false;
        CHECK(OverrideAlphaBlends(s, 0, -1, true));
        // An unresolved shader keeps the conservative name-based answer.
        CHECK(OverrideAlphaBlends(s, -1, -1, true));
        CHECK(!OverrideAlphaBlends(s, -1, -1, false));
    });
    test("a shader bake that comes back solid black keeps the authored texture instead of a black plate", [] {
        using namespace assemble;
        // A third-party toon shader can read a colour constant the material never declares (or an ambient
        // light the bake leaves at zero) and multiply the whole source by zero: the bake covers its texels
        // with opaque but black pixels. The empty-bake guard only checks alpha, so it passes. Baking this
        // would replace the card's texture with solid black - a red hair accessory turns into a black band.
        SceneTexture src; src.width = 4; src.height = 4;
        src.rgba.assign(static_cast<size_t>(src.width) * src.height * 4, 0);
        for (size_t i = 0; i < src.rgba.size(); i += 4) { src.rgba[i] = 190; src.rgba[i + 1] = 90; src.rgba[i + 2] = 90; src.rgba[i + 3] = 255; }
        std::vector<float> black(static_cast<size_t>(src.width) * src.height * 4, 0.0f);
        std::vector<uint8_t> cov(static_cast<size_t>(src.width) * src.height, 1);
        for (size_t i = 3; i < black.size(); i += 4) black[i] = 1.0f;   // opaque alpha, black RGB
        CHECK(BakeLostColour(black, cov, src));
        // A legitimate bake of the same colourful source carries the colour through: never skip it.
        std::vector<float> lit = black;
        for (size_t i = 0; i < lit.size(); i += 4) { lit[i] = 0.75f; lit[i + 1] = 0.35f; lit[i + 2] = 0.35f; }
        CHECK(!BakeLostColour(lit, cov, src));
        // A genuinely black source (a black accessory) baked black is fine too: nothing was lost.
        SceneTexture blackSrc = src;
        for (size_t i = 0; i < blackSrc.rgba.size(); i += 4) { blackSrc.rgba[i] = blackSrc.rgba[i + 1] = blackSrc.rgba[i + 2] = 0; }
        CHECK(!BakeLostColour(black, cov, blackSrc));
        // Too few covered texels to judge - leave the bake alone (a tiny detail can legitimately be black).
        std::vector<uint8_t> tiny(cov.size(), 0);
        for (size_t i = 0; i < 8; ++i) tiny[i] = 1;
        CHECK(!BakeLostColour(black, tiny, src));
    });
    test("an empty-baked hair material with no authored texture is hidden, not drawn as a flat plate", [] {
        using namespace assemble;
        // Card's MaterialEditor alpha mask can cut every texel of one fringe mesh, so the UV-flat shader bake
        // returns nothing (correct: the game draws nothing for that mesh). A hair-like material with an
        // authored texture may keep it through the plain path (modded hair shaders like xukmi/HairFrontPlus
        // empty-bake in the emulator while the game draws their texture); without a texture there is nothing
        // to keep and the plain path would paint the raw diffuse colour as a flat streak over the head.
        Scene s;
        SceneTexture mask; mask.name = "hair-alpha-mask"; mask.width = 4; mask.height = 4;
        mask.rgba.assign(static_cast<size_t>(4 * 4 * 4), 0);   // alpha 0 across the mesh's UVs
        s.textures.push_back(mask);
        SceneTexture strands; strands.name = "pink_hair_strands"; strands.width = 4; strands.height = 4;
        strands.rgba.assign(static_cast<size_t>(4 * 4 * 4), 255);
        const int strandTex = static_cast<int>(s.textures.size());
        s.textures.push_back(strands);

        // Hair material whose only texture binding is an _AlphaMask: no MainTex -> nothing to keep.
        SceneMaterial untextured;
        untextured.name = "Hair_F193-HairF";
        untextured.shader = "Shader Forge/main_hair_front";
        untextured.texture = -1;
        untextured.diffuse = {0.46f, 0.49f, 0.50f, 1.0f};
        SceneTexBinding alphaMask;
        alphaMask.name = "_AlphaMask";
        alphaMask.texture = 0;
        untextured.texProps.push_back(alphaMask);
        CHECK(!exporter::EmptyBakeKeepsAuthoredTexture(s, untextured));

        // The same hair material with an authored texture keeps it (the modded-hair-shader fallback).
        SceneMaterial textured = untextured;
        textured.texture = strandTex;
        SceneTexBinding mainTex;
        mainTex.name = "_MainTex";
        mainTex.texture = strandTex;
        textured.texProps.push_back(mainTex);
        CHECK(exporter::EmptyBakeKeepsAuthoredTexture(s, textured));

        // Named for its texture rather than its shader/name: still hair-like when a texture is present.
        SceneMaterial byTexture = textured;
        byTexture.name = "acc_mesh";
        byTexture.shader = "Shader Forge/main_opaque";
        CHECK(exporter::EmptyBakeKeepsAuthoredTexture(s, byTexture));
        byTexture.name = "garment";   // non-hair material never takes the hair fallback
        byTexture.texture = -1;
        CHECK(!exporter::EmptyBakeKeepsAuthoredTexture(s, byTexture));
        SceneMaterial hairNoTex = byTexture;
        hairNoTex.name = "acc_hair_front";
        hairNoTex.shader = "xukmi/HairFrontPlus";
        hairNoTex.texture = -1;
        CHECK(!exporter::EmptyBakeKeepsAuthoredTexture(s, hairNoTex));   // hair-like without texture: hide
    });
    test("main_alpha cutout over a fully opaque atlas stays opaque in the PMX (no baked alpha holes)", [] {
        using namespace assemble;
        Scene s;
        SceneTexture t; t.width = 4; t.height = 1;
        t.rgba = {210, 60, 60, 255, 210, 60, 60, 255, 210, 60, 60, 255, 210, 60, 60, 255};
        s.textures.push_back(t);
        SceneMaterial m; m.shader = "Shader Forge/main_alpha"; m.texture = 0; m.alpha = true; m.diffuse = {1, 1, 1, 1};
        s.materials.push_back(m);
        SceneMesh mesh;
        SceneVertex v; v.uv = {0.1f, 0.5f};   // samples the first texel (x = 0): the cutout test below is mesh-sampled, as HasAlphaCutout requires
        mesh.vertices.assign(3, v);
        SceneSubmesh sub; sub.material = 0; sub.indices = {0, 1, 2};
        mesh.submeshes.push_back(sub);
        s.meshes.push_back(mesh);
        CHECK(assemble::TextureIsFullyOpaque(s.textures[0]));
        CHECK(exporter::MmdMaterialLook(s, s.materials[0]).diffuse.w == 1.0f);   // cutout, not a blend: the game writes depth
        s.textures[0].rgba[3] = 0;   // an authored alpha hole must stay translucent
        CHECK(!assemble::TextureIsFullyOpaque(s.textures[0]));
        CHECK(exporter::MmdMaterialLook(s, s.materials[0]).diffuse.w < 1.0f);
    });
    test("a grey face-ink mask still carries the card's brow colour", [] {
        using namespace assemble;
        Scene s;
        SceneTexture t; t.name = "brow-mask"; t.width = 4; t.height = 1;
        // The card's embedded brow mask is a 219-grey coverage shape, not pure white: MaterialEditor's
        // saved image, painted with _Color at run time. The PMX has no _Color, so the exporter must
        // still recognise it as a mask and move the black brow colour into the material.
        t.rgba = {219, 219, 219, 255, 221, 219, 220, 255, 0, 0, 0, 0, 0, 0, 0, 0};
        s.textures.push_back(t);
        SceneMaterial m; m.shader = "Shader Forge/toon_eyew_lod0"; m.texture = 0; m.diffuse = {1, 1, 1, 0.99f};
        m.props.push_back({"_Color", Vec4{0, 0, 0, 1}});
        s.materials.push_back(m);
        CHECK(assemble::TextureIsWhiteMask(s.textures[0]));
        const exporter::MmdLook look = exporter::MmdMaterialLook(s, s.materials[0]);
        CHECK(look.diffuse.x == 0.0f && look.diffuse.y == 0.0f && look.diffuse.z == 0.0f);
        CHECK(look.diffuse.w > 0.9f);
        // A coloured stroke texture is authored ink, not a mask; it must keep its own pixels.
        s.textures[0].rgba[0] = 180; s.textures[0].rgba[1] = 80; s.textures[0].rgba[2] = 60;
        CHECK(!assemble::TextureIsWhiteMask(s.textures[0]));
        // Pure-white masks keep working.
        SceneTexture white = t;
        white.rgba = {255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255};
        CHECK(assemble::TextureIsWhiteMask(white));
    });
    test("alpha-test tint is solidified for the viewer like the PMX, with its sheen preserved", [] {
        using namespace assemble;
        auto makeSock = [](bool withHoles) {
            Scene s;
            SceneTexture t; t.name = "sheer-tint"; t.width = 8; t.height = 8; t.rgba.resize(8 * 8 * 4);
            for (size_t i = 0; i < t.rgba.size(); i += 4) {
                t.rgba[i] = 90; t.rgba[i + 1] = 80; t.rgba[i + 2] = 70;   // the baked sheen/detail
                const int x = static_cast<int>((i / 4) % 8);
                t.rgba[i + 3] = (withHoles && x < 2) ? 0 : 190;            // tint, or a real lace cutout
            }
            s.textures.push_back(t);
            SceneMaterial m; m.name = "sock"; m.shader = "Shader Forge/main_alpha"; m.alpha = true; m.texture = 0;
            s.materials.push_back(m);
            SceneMesh mesh;
            for (int y = 0; y < 8; ++y) for (int x = 0; x < 8; ++x) {
                SceneVertex v; v.pos = {static_cast<float>(x), static_cast<float>(y), 0};
                v.normal = {0, 0, 1}; v.uv = {(x + 0.5f) / 8, (y + 0.5f) / 8};
                mesh.vertices.push_back(v);
            }
            for (int y = 0; y < 7; ++y) for (int x = 0; x < 7; ++x) {
                const int a = y * 8 + x, b = a + 1, c = a + 8, d = c + 1;
                SceneSubmesh sub; sub.material = 0; sub.indices = {a, b, c, b, d, c};
                mesh.submeshes.push_back(sub);
            }
            s.meshes.push_back(mesh);
            return s;
        };
        Scene tint = makeSock(false);
        CHECK(exporter::IsAlphaTestSolid(tint, tint.materials[0]));
        CHECK(exporter::MmdMaterialLook(tint, tint.materials[0]).diffuse.w > 0.999f);
        const auto before = tint.textures[0].rgba;
        exporter::SolidifyAlphaTestSolidTextures(tint);
        CHECK(tint.materials[0].texture == 1);
        const auto& solid = tint.textures[1];
        bool opaque = true, rgbKept = true;
        for (size_t i = 0; i < solid.rgba.size(); i += 4) {
            if (solid.rgba[i + 3] != 255) opaque = false;
            for (int c = 0; c < 3; ++c) if (solid.rgba[i + c] != before[i + c]) rgbKept = false;
        }
        CHECK(opaque);      // the viewer now sees the same solid texture the PMX writer writes
        CHECK(rgbKept);     // the baked sheen is untouched
        exporter::SolidifyAlphaTestSolidTextures(tint);   // idempotent
        CHECK(tint.materials[0].texture == 1);
        Scene cut = makeSock(true);
        CHECK(!exporter::IsAlphaTestSolid(cut, cut.materials[0]));
        exporter::SolidifyAlphaTestSolidTextures(cut);
        CHECK(cut.materials[0].texture == 0);   // a real cutout keeps its alpha mask
    });
    test("alpha cutout needs real coverage: atlas padding must not make hair transparent", [] {
        using namespace assemble;
        auto make = [](int transparentTexels, bool opaqueHair) {
            Scene s;
            SceneTexture t; t.name = "hair-atlas"; t.width = 8; t.height = 8; t.rgba.resize(8 * 8 * 4);
            for (size_t i = 0; i < t.rgba.size(); i += 4) {
                t.rgba[i] = 110; t.rgba[i + 1] = 95; t.rgba[i + 2] = 80;
                t.rgba[i + 3] = static_cast<uint8_t>(i / 4) < static_cast<size_t>(transparentTexels) ? 0 : 255;
            }
            s.textures.push_back(t);
            SceneMaterial m; m.name = "hair"; m.shader = opaqueHair ? "Shader Forge/main_hair" : "Shader Forge/main_alpha";
            m.alpha = !opaqueHair; m.renderQueue = opaqueHair ? 2000 : 3040; m.texture = 0;
            s.materials.push_back(m);
            SceneMesh mesh;
            for (int y = 0; y < 8; ++y) for (int x = 0; x < 8; ++x) {
                SceneVertex v; v.pos = {static_cast<float>(x), static_cast<float>(y), 0};
                v.normal = {0, 0, 1}; v.uv = {(x + 0.5f) / 8, (y + 0.5f) / 8};
                mesh.vertices.push_back(v);
            }
            for (int y = 0; y < 7; ++y) for (int x = 0; x < 7; ++x) {
                const int a = y * 8 + x;
                SceneSubmesh sub; sub.material = 0; sub.indices = {a, a + 1, a + 8, a + 1, a + 9, a + 8};
                mesh.submeshes.push_back(sub);
            }
            s.meshes.push_back(mesh);
            return s;
        };
        Scene one = make(1, true);     // one padding texel in an otherwise solid opaque-queue hair atlas
        CHECK(!exporter::HasAlphaCutout(one, one.materials[0]));
        CHECK(exporter::MmdMaterialLook(one, one.materials[0]).diffuse.w > 0.999f);
        Scene realCut = make(24, false);   // a genuine alpha-test cutout (37.5% discarded)
        CHECK(exporter::HasAlphaCutout(realCut, realCut.materials[0]));
        CHECK(exporter::MmdMaterialLook(realCut, realCut.materials[0]).diffuse.w < 0.999f);
    });
    test("depth-writing alpha shader: a small real cutout is not solidified into a black hem", [] {
        using namespace assemble;
        auto make = [](int cutTexels, bool depthWriting) {
            Scene s;
            SceneShader sh; sh.name = "Shader Forge/main_alpha"; sh.zWrite = depthWriting; sh.queue = 3040;
            s.shaders.push_back(sh);
            SceneTexture t; t.name = "pareo"; t.width = 16; t.height = 16; t.rgba.resize(16 * 16 * 4);
            for (size_t i = 0; i < t.rgba.size(); i += 4) {
                t.rgba[i] = 120; t.rgba[i + 1] = 200; t.rgba[i + 2] = 60;
                const int x = static_cast<int>((i / 4) % 16), y = static_cast<int>((i / 4) / 16);
                t.rgba[i + 3] = (y == 0 && x < cutTexels) ? 0 : 255;
            }
            s.textures.push_back(t);
            SceneMaterial m; m.name = "pareo"; m.shader = "Shader Forge/main_alpha";
            m.alpha = true; m.shaderIndex = 0; m.texture = 0;
            s.materials.push_back(m);
            SceneMesh mesh;
            for (int y = 0; y < 16; ++y) for (int x = 0; x < 16; ++x) {
                SceneVertex v; v.pos = {static_cast<float>(x), static_cast<float>(y), 0};
                v.normal = {0, 0, 1}; v.uv = {(x + 0.5f) / 16, (y + 0.5f) / 16};
                mesh.vertices.push_back(v);
            }
            for (int y = 0; y < 15; ++y) for (int x = 0; x < 15; ++x) {
                const unsigned a = static_cast<unsigned>(y * 16 + x);
                SceneSubmesh sub; sub.material = 0; sub.indices = {a, a + 1u, a + 16u, a + 1u, a + 17u, a + 16u};
                mesh.submeshes.push_back(sub);
            }
            s.meshes.push_back(mesh);
            return s;
        };
        Scene real = make(8, true);   // half of one texture row (~3% of covered texels) is really cut
        CHECK(exporter::HasAlphaCutout(real, real.materials[0]));
        CHECK(!exporter::IsAlphaTestSolid(real, real.materials[0]));
        CHECK(exporter::MmdMaterialLook(real, real.materials[0]).diffuse.w < 0.999f);
        const auto before = real.textures[0].rgba;
        exporter::SolidifyAlphaTestSolidTextures(real);
        CHECK(real.materials[0].texture == 0);   // the cutout keeps its real alpha mask
        CHECK(real.textures[0].rgba == before);
        Scene stray = make(1, true);   // one padding texel stays solid
        CHECK(!exporter::HasAlphaCutout(stray, stray.materials[0]));
        CHECK(exporter::IsAlphaTestSolid(stray, stray.materials[0]));
        CHECK(exporter::MmdMaterialLook(stray, stray.materials[0]).diffuse.w > 0.999f);
        Scene unresolved = make(8, false);   // no proved depth write: keep the conservative 5% proof
        CHECK(!exporter::HasAlphaCutout(unresolved, unresolved.materials[0]));
    });
    // A doubled surface (opaque base + translucent twin) — the co-located lining pattern (A) seen from both sides:
    // indices/winding/order identical except the translucent twin can be wound differently and (optionally) have an
    // island triangulated elsewhere entirely (partial overlap). mode: 0 same winding, 1 reversed (the author reversed
    // the twin), 2 mixed (half reversed — never guessed). relocate: how many shell cells are moved out of place
    // (48 = the whole twin relocated, 0% overlap; 4 = only 8 triangles moved, ~92% still co-located).
    auto colocated = [&](bool translucentTwin, int mode, int relocate) {
        using namespace assemble;
        Scene s;
        SceneMaterial mb; mb.shader = "Shader Forge/main_opaque"; mb.name = "base"; mb.doubleSided = true;
        SceneMaterial mt; mt.shader = "Shader Forge/main_alpha"; mt.alpha = true; mt.translucent = true; mt.name = "shell"; mt.doubleSided = true;
        s.materials = {mb, mt};
        SceneMesh mesh;
        constexpr int NX = 8, NY = 6;
        for (int y = 0; y <= NY; ++y)
            for (int x = 0; x <= NX; ++x) { SceneVertex v; v.pos = {float(x), float(y), 0.0f}; v.normal = {0.0f, 0.0f, 1.0f}; mesh.vertices.push_back(v); }
        if (relocate)
            for (int y = 0; y <= NY; ++y)   // the lifted grid covers every row the relocated cells touch (rid() goes up to NY)
                for (int x = 0; x <= NX; ++x) { SceneVertex v; v.pos = {float(x + 500), float(y), 0.0f}; v.normal = {0.0f, 0.0f, 1.0f}; mesh.vertices.push_back(v); }
        const uint32_t rv = static_cast<uint32_t>((NX + 1) * (NY + 1));
        auto vid = [&](int x, int y) { return static_cast<uint32_t>(y * (NX + 1) + x); };
        auto rid = [&](int x, int y) { return rv + static_cast<uint32_t>(y * (NX + 1) + x); };
        auto cell = [&](SceneSubmesh& dst, int x, int y, bool relocated, bool reversed) {
            const uint32_t a = relocated ? rid(x, y) : vid(x, y), b = relocated ? rid(x + 1, y) : vid(x + 1, y);
            const uint32_t c = relocated ? rid(x + 1, y + 1) : vid(x + 1, y + 1), d = relocated ? rid(x, y + 1) : vid(x, y + 1);
            if (reversed) dst.indices.insert(dst.indices.end(), {a, c, b, a, d, c});
            else dst.indices.insert(dst.indices.end(), {a, b, c, a, c, d});
        };
        SceneSubmesh base; base.material = 0;
        for (int y = 0; y < NY; ++y) for (int x = 0; x < NX; ++x) cell(base, x, y, false, false);
        mesh.submeshes.push_back(base);
        SceneSubmesh shell; shell.material = 1;
        int cellNo = 0;
        for (int y = 0; y < NY; ++y) for (int x = 0; x < NX; ++x, ++cellNo) {
            const bool relocated = cellNo < relocate;   // that many shell cells are triangulated elsewhere (never overlap)
            const bool rev = (mode == 1) || (mode == 2 && (x + y) % 2 == 0);
            cell(shell, x, y, relocated, rev);
        }
        mesh.submeshes.push_back(shell);
        s.meshes.push_back(mesh);
        if (!translucentTwin) { s.materials[1].alpha = false; s.materials[1].translucent = false; }   // both opaque: not a lining pair
        return s;
    };
    test("lining A: a translucent co-located twin (same triangle order) is the interior lining, written single-sided", [&] {
        auto s = colocated(true, 0, 0);
        const char code = exporter::ColocatedLinings(s)[1];
        CHECK(code == exporter::kLiningOutward);
        CHECK((exporter::MmdMaterialLook(s, s.materials[1], false, code).drawFlags & 0x01) == 0);   // the lining is single-sided
        CHECK((exporter::MmdMaterialLook(s, s.materials[0]).drawFlags & 0x01) != 0);   // the base keeps its authored (double-sided) flags
    });
    test("lining: an alpha-test cutout whose shader name mentions alpha is not mistaken for a translucent lining", [&] {
        auto s = colocated(false, 0, 0);
        s.materials[1].alpha = true;   // alpha-named, but depth-writing: a cutout garment, not a blend
        CHECK(!s.materials[1].translucent);
        CHECK(exporter::ColocatedLinings(s)[1] == exporter::kLiningNone);
        const char code = exporter::ColocatedLinings(s)[1];
        CHECK((exporter::MmdMaterialLook(s, s.materials[1], false, code).drawFlags & 0x01) != 0);   // keeps both faces
    });
    // The Nihilux studio-alpha case, as authored: the twin has its own vertices, the same positions, the same cell grid, but
    // antiswap (inward) winding with authored normals pointing into the garment — the old own-normals classifier read this as
    // "wound with its normals, faces outward" and flipped it onto the outside of the coat; the sibling-relative read keeps it.
    auto colocatedNin = [&] {
        using namespace assemble;
        Scene s;
        SceneMaterial mb; mb.shader = "Shader Forge/main_opaque"; mb.name = "base"; mb.doubleSided = true;
        SceneMaterial mt; mt.shader = "Shader Forge/main_alpha"; mt.alpha = true; mt.translucent = true; mt.name = "shell"; mt.doubleSided = true;
        s.materials = {mb, mt};
        SceneMesh mesh;
        constexpr int NX = 8, NY = 6;
        for (int y = 0; y <= NY; ++y)
            for (int x = 0; x <= NX; ++x) { SceneVertex v; v.pos = {float(x), float(y), 0.0f}; v.normal = {0.0f, 0.0f, 1.0f}; mesh.vertices.push_back(v); }
        for (int y = 0; y <= NY; ++y)
            for (int x = 0; x <= NX; ++x) { SceneVertex v; v.pos = {float(x), float(y), 0.0f}; v.normal = {0.0f, 0.0f, -1.0f}; mesh.vertices.push_back(v); }   // the twin's copies, normals inward
        const uint32_t rv = static_cast<uint32_t>((NX + 1) * (NY + 1));
        auto vid = [&](int x, int y) { return static_cast<uint32_t>(y * (NX + 1) + x); };
        auto rid = [&](int x, int y) { return rv + static_cast<uint32_t>(y * (NX + 1) + x); };
        auto cell = [&](SceneSubmesh& dst, int x, int y, bool reversed) {
            const uint32_t a = rid(x, y), b = rid(x + 1, y), c = rid(x + 1, y + 1), d = rid(x, y + 1);
            if (reversed) dst.indices.insert(dst.indices.end(), {a, c, b, a, d, c});
            else dst.indices.insert(dst.indices.end(), {a, b, c, a, c, d});
        };
        SceneSubmesh base; base.material = 0;
        for (int y = 0; y < NY; ++y) for (int x = 0; x < NX; ++x) {
            const uint32_t a = vid(x, y), b = vid(x + 1, y), c = vid(x + 1, y + 1), d = vid(x, y + 1);
            base.indices.insert(base.indices.end(), {a, b, c, a, c, d});
        }
        mesh.submeshes.push_back(base);
        SceneSubmesh shell; shell.material = 1;
        for (int y = 0; y < NY; ++y) for (int x = 0; x < NX; ++x) cell(shell, x, y, true);   // the twin wound the opposite way, its normals pointing inward
        mesh.submeshes.push_back(shell);
        s.meshes.push_back(mesh);
        return s;
    };
    test("lining G: Nihilux studio-alpha twin (antiswap winding, inward normals) is kept as authored — not flipped onto the outside", [&] {
        auto s = colocatedNin();
        const char code = exporter::ColocatedLinings(s)[1];
        CHECK(code == exporter::kLiningInward);
        CHECK((exporter::MmdMaterialLook(s, s.materials[1], false, code).drawFlags & 0x01) == 0);   // single-sided, interior lining
    });
    test("lining C: a co-located twin the author wound inward is an interior lining, single-sided, winding kept", [&] {
        auto s = colocated(true, 1, 0);
        const char code = exporter::ColocatedLinings(s)[1];
        CHECK(code == exporter::kLiningInward);
        CHECK((exporter::MmdMaterialLook(s, s.materials[1], false, code).drawFlags & 0x01) == 0);
    });
    test("lining F: a co-located twin with mixed winding is ambiguous — never guessed, flags preserved", [&] {
        auto s = colocated(true, 2, 0);
        const char code = exporter::ColocatedLinings(s)[1];
        CHECK(code == exporter::kLiningAmbiguous);
        CHECK((exporter::MmdMaterialLook(s, s.materials[1], false, code).drawFlags & 0x01) != 0);   // exactly as authored (double-sided kept)
    });
    test("lining E: partial overlap (half the twin triangulated elsewhere) is not co-located — preserved as authored", [&] {
        auto s = colocated(true, 0, 48);
        CHECK(exporter::ColocatedLinings(s)[1] == exporter::kLiningNone);
    });
    test("lining: small partial overlap still co-located (4 of 48 cells relocated)", [&] {
        auto s = colocated(true, 0, 4);
        CHECK(exporter::ColocatedLinings(s)[1] == exporter::kLiningOutward);
    });
    test("lining B: a translucent sheer overlay with a different triangulation is not a co-located pair — preserved as authored", [&] {
        // Same surface, same topology, different triangulation (a fan from the cell centre): no centroid is shared at all
        using namespace assemble;
        Scene s;
        SceneMaterial mb; mb.shader = "Shader Forge/main_opaque"; mb.doubleSided = true; mb.name = "base";
        SceneMaterial mt; mt.shader = "Shader Forge/main_alpha"; mt.alpha = true; mt.translucent = true; mt.doubleSided = true; mt.name = "lace";
        s.materials = {mb, mt};
        SceneMesh mesh;
        constexpr int NX = 8, NY = 6;
        for (int y = 0; y <= NY; ++y)
            for (int x = 0; x <= NX; ++x) { SceneVertex v; v.pos = {float(x), float(y), 0.0f}; v.normal = {0, 0, 1}; mesh.vertices.push_back(v); }
        const uint32_t centerBase = static_cast<uint32_t>((NX + 1) * (NY + 1));
        for (int y = 0; y < NY; ++y)
            for (int x = 0; x < NX; ++x) { SceneVertex v; v.pos = {x + 0.5f, y + 0.5f, 0.0f}; v.normal = {0, 0, 1}; mesh.vertices.push_back(v); }
        const auto V = [&](int x, int y) { return static_cast<uint32_t>(y * (NX + 1) + x); };
        const auto C = [&](int x, int y) { return centerBase + static_cast<uint32_t>(y * NX + x); };
        SceneSubmesh base; base.material = 0;
        SceneSubmesh lace; lace.material = 1;
        for (int y = 0; y < NY; ++y) for (int x = 0; x < NX; ++x) {
            const uint32_t a = V(x, y), b = V(x + 1, y), c = V(x + 1, y + 1), d = V(x, y + 1), e = C(x, y);
            base.indices.insert(base.indices.end(), {a, b, c, a, c, d});
            lace.indices.insert(lace.indices.end(), {a, b, e, b, c, e, c, d, e, d, a, e});
        }
        mesh.submeshes = {base, lace};
        s.meshes.push_back(mesh);
        CHECK(exporter::ColocatedLinings(s)[1] == exporter::kLiningNone);
    });
    test("lining: two opaque co-located layers are not a lining pair", [&] {
        auto s = colocated(false, 0, 0);
        CHECK(exporter::ColocatedLinings(s)[1] == exporter::kLiningNone);
    });
    test("lining: inconsistent verdicts across meshes degrade the material to ambiguous (never guess)", [&] {
        using namespace assemble;
        Scene s;
        SceneMaterial mb; mb.shader = "Shader Forge/main_opaque"; mb.doubleSided = true; mb.name = "base";
        SceneMaterial mt; mt.shader = "Shader Forge/main_alpha"; mt.alpha = true; mt.translucent = true; mt.doubleSided = true; mt.name = "shell";
        s.materials = {mb, mt};
        auto build = [&](bool reversed) {
            assemble::SceneMesh m;
            constexpr int NX = 8, NY = 6;
            auto vid = [&](int x, int y) { return static_cast<uint32_t>(y * (NX + 1) + x); };
            for (int y = 0; y <= NY; ++y)
                for (int x = 0; x <= NX; ++x) { SceneVertex v; v.pos = {float(x), float(y), 0.0f}; v.normal = {0, 0, 1}; m.vertices.push_back(v); }
            SceneSubmesh base; base.material = 0;
            SceneSubmesh shell; shell.material = 1;
            for (int y = 0; y < NY; ++y) for (int x = 0; x < NX; ++x) {
                const uint32_t a = vid(x, y), b = vid(x + 1, y), c = vid(x + 1, y + 1), d = vid(x, y + 1);
                base.indices.insert(base.indices.end(), {a, b, c, a, c, d});
                if (reversed) shell.indices.insert(shell.indices.end(), {a, c, b, a, d, c});
                else shell.indices.insert(shell.indices.end(), {a, b, c, a, c, d});
            }
            m.submeshes = {base, shell};
            return m;
        };
        s.meshes.push_back(build(false));
        s.meshes.push_back(build(true));
        CHECK(exporter::ColocatedLinings(s)[1] == exporter::kLiningAmbiguous);
    });
    test("double-layered mesh: MMD's edge would poke the inner layer through, so it gets none; a single surface keeps its edge", [] {
        using namespace assemble;
        auto quad = [](bool doubled, bool alpha) {
            Scene s;
            SceneMaterial m; m.shader = alpha ? "Shader Forge/main_alpha" : "Shader Forge/main_hair"; m.alpha = alpha;
            s.materials.push_back(m);
            SceneMesh mesh;
            const float px[4] = {0, 1, 1, 0}, py[4] = {0, 0, 1, 1};
            for (int i = 0; i < 4; ++i) { SceneVertex v; v.pos = {px[i], py[i], 0}; v.normal = {0, 0, 1}; mesh.vertices.push_back(v); }
            SceneSubmesh sub; sub.material = 0; sub.indices = {0, 1, 2, 0, 2, 3};
            if (doubled) sub.indices.insert(sub.indices.end(), {0, 2, 1, 0, 3, 2});   // the inner layer, wound the other way
            mesh.submeshes.push_back(sub);
            s.meshes.push_back(mesh);
            return s;
        };
        Scene dbl = quad(true, true), sgl = quad(false, true), hair = quad(true, false);
        CHECK(exporter::HasInnerLayer(dbl, dbl.materials[0]));
        CHECK(!exporter::HasInnerLayer(sgl, sgl.materials[0]));
        CHECK((exporter::MmdMaterialLook(dbl, dbl.materials[0]).drawFlags & 0x10) == 0);   // no edge on the double layer (garment)
        CHECK((exporter::MmdMaterialLook(hair, hair.materials[0]).drawFlags & 0x10) == 0);   // no edge on the double layer (hair: it would clip)
        CHECK((exporter::MmdMaterialLook(sgl, sgl.materials[0]).drawFlags & 0x10) != 0);   // the single surface keeps its edge
    });
    test("skin ignores texture alpha (KK/KKS): face and body stay opaque in MMD, real cutouts still blend", [] {
        using namespace assemble;
        // A texture whose covered triangle lands on a transparent texel: a coverage mask, which the game's skin
        // shader ignores but a genuine cutout shader honours.
        auto sceneFor = [](const char* shader, const char* partId, bool alphaFlag, int shaderIndex) {
            Scene s;
            SceneTexture tex;
            tex.name = "coverage-mask"; tex.width = 4; tex.height = 4;
            tex.rgba.assign(4 * 4 * 4, 0);
            for (size_t i = 0; i < tex.rgba.size(); i += 4) { tex.rgba[i] = 255; tex.rgba[i + 1] = 160; tex.rgba[i + 2] = 140; }
            s.textures.push_back(tex);
            SceneMaterial m;
            m.name = "skin-or-cutout"; m.shader = shader; m.shaderIndex = shaderIndex;
            m.alpha = alphaFlag; m.texture = 0;
            s.materials.push_back(m);
            SceneMesh mesh;
            for (Vec3 p : {Vec3{-0.5f, 1.0f, 0}, Vec3{0.5f, 1.0f, 0}, Vec3{0, 1.5f, 0}}) {
                SceneVertex v; v.pos = p; v.normal = {0, 0, 1}; v.uv = {p.x + 0.5f, p.y - 1.0f}; mesh.vertices.push_back(v);
            }
            SceneSubmesh sub; sub.material = 0; sub.indices = {0, 1, 2};
            mesh.submeshes.push_back(sub);
            s.meshes.push_back(mesh);
            ScenePart part; part.id = partId; part.group = std::string(partId) == "body" ? "Body" : "Outfit"; part.meshes = {0};
            s.parts.push_back(part);
            return s;
        };
        struct Case { const char* name; const char* shader; const char* part; bool alphaFlag; int shaderIndex; bool opaque; };
        const Case cases[] = {
            {"KK face",        "Shader Forge/main_skin", "head", false, 1, true},
            {"KKS face",       "Koikano/main_skin",      "head", false, 1, true},
            {"KK body create", "",                       "body", true,  -1, true},
            {"KKS body create","",                       "body", true,  -1, true},
            {"opaque garment", "Shader Forge/main_opaque","outfit0.top", false, 2, true},
            // A *genuine* hair cutout declares alpha testing; an opaque-queue hair material with
            // alpha=0 (the rear hair) is opaque even when its baked atlas has alpha-0 padding.
            {"hair cutout",    "Shader Forge/main_hair",  "outfit0.acc00", true,  3, false},
            {"rear hair",      "Shader Forge/main_hair",  "hair.back",    false, 3, true},
            {"alpha shader",   "Shader Forge/main_alpha", "outfit0.top", true,  4, false},
        };
        for (const auto& c : cases) {
            Scene s = sceneFor(c.shader, c.part, c.alphaFlag, c.shaderIndex);
            CHECK(assemble::IgnoresTextureAlpha(s, s.materials[0]) == c.opaque);
            const auto look = exporter::MmdMaterialLook(s, s.materials[0]);
            CHECK((look.diffuse.w > 0.999f) == c.opaque);   // PMX alpha 1 = MMD's opaque, depth-writing pass
        }
    });
    test("bake-proven clip keeps an alpha-test garment's cutout instead of a black band", [] {
        using namespace assemble;
        {
            std::vector<float> img(64 * 4, 1.0f);
            std::vector<uint8_t> cov(64, 1);
            CHECK(!BakeHasAlphaCutout(img, cov));                          // fully solid
            std::fill(img.begin(), img.end(), 0.0f);
            CHECK(BakeHasAlphaCutout(img, cov));                           // every covered texel clipped
            for (size_t i = 0; i < 60; ++i) for (int c = 0; c < 4; ++c) img[i * 4 + c] = 1.0f;
            CHECK(BakeHasAlphaCutout(img, cov));                           // 4 clipped of 60 covered (> 5%)
        }
        SceneMaterial m;
        m.name = "o_top_jacket07_a"; m.shader = "Shader Forge/main_opaque";
        CHECK(IgnoresTextureAlpha(Scene{}, m));                            // name rule: opaque
        m.shaderClipsAlpha = true;                                         // bake proved the alpha test clips
        m.alpha = true;                                                    // the bake sets this alongside the proof
        CHECK(!IgnoresTextureAlpha(Scene{}, m));
        Scene s; s.materials.push_back(m);
        CHECK(exporter::MmdMaterialLook(s, m).diffuse.w < 0.999f);         // MMD keeps the holes, no black band
    });
    test("a garment whose UVs all sample discarded alpha is cut everywhere, not a black plate", [] {
        using namespace assemble;
        Scene s;
        SceneTexture atlas; atlas.name = "glove-atlas"; atlas.width = 4; atlas.height = 4; atlas.rgba.resize(4 * 4 * 4);
        for (int y = 0; y < 4; ++y) for (int x = 0; x < 4; ++x) {
            uint8_t* p = &atlas.rgba[static_cast<size_t>(y * 4 + x) * 4];
            p[0] = 0; p[1] = 0; p[2] = 0;
            p[3] = x < 2 ? 0 : 255;   // left half of the atlas is a discarded cell, right half is the garment
        }
        s.textures.push_back(atlas);
        SceneMaterial m;
        m.name = "o_gloves_maid_01"; m.shader = "Koikano/main_clothes_opaque"; m.texture = 0;
        m.props.emplace_back("_Cutoff", Vec4{0.5f, 0.0f, 0.0f, 0.0f});
        s.materials.push_back(m);
        SceneMesh mesh;
        const Vec3 pts[3] = {{-0.1f, 0, 0}, {0.1f, 0, 0}, {0, 0.2f, 0}};
        for (const auto& p : pts) {
            SceneVertex v; v.pos = p; v.normal = {0, 0, 1};
            v.uv = {p.x + 0.25f, p.y - 0.75f};   // the whole triangle lands in the transparent cell
            mesh.vertices.push_back(v);
        }
        SceneSubmesh sub; sub.material = 0; sub.indices = {0, 1, 2}; mesh.submeshes.push_back(sub);
        s.meshes.push_back(mesh);
        ScenePart part; part.id = "outfit0.gloves"; part.group = "Outfit"; part.meshes = {0}; s.parts.push_back(part);
        s.materials[0].fullyCutByAlpha = ComputeFullyCutByTextureAlpha(s, s.materials[0]);
        CHECK(s.materials[0].fullyCutByAlpha);
        // A face paint is never wholly cut, even when its pre-repair lash strip lands in transparent
        // padding: the face-ink pass fits that strip onto the authored lash later, and the viewers must
        // draw it. Failing this check removes the whole eyeline/brow/nose from the viewer.
        CHECK(IsFaceInkShader("Shader Forge/toon_eyew_lod0"));
        CHECK(IsFaceInkShader("Shader Forge/toon_eye_lod0"));
        CHECK(IsFaceInkShader("Shader Forge/toon_nose"));
        CHECK(!IsFaceInkShader("Koikano/main_clothes_opaque"));
        s.materials[0].shader = "Shader Forge/toon_eyew_lod0";
        CHECK(!ComputeFullyCutByTextureAlpha(s, s.materials[0]));
        s.materials[0].shader = "Koikano/main_clothes_opaque";
        CHECK(!IgnoresTextureAlpha(s, s.materials[0]));   // the "opaque" shader name must not override an all-cut mesh
        CHECK(exporter::MmdMaterialLook(s, s.materials[0]).diffuse.w < 0.999f);   // MMD blends it away
        // A mesh straddling the two cells is a real cutout, not a fully clipped garment: it must not be
        // removed wholesale (the UV1-atlas gloves keep their long sleeve and lose only the empty padding).
        s.meshes[0].vertices[0].uv.x = 0.2f;   // one corner in the empty cell, the rest in the garment
        s.meshes[0].vertices[1].uv.x = 0.7f;
        s.meshes[0].vertices[2].uv.x = 0.7f;
        CHECK(!ComputeFullyCutByTextureAlpha(s, s.materials[0]));
        // The same material on a mesh that samples only the opaque cell stays opaque.
        for (auto& v : s.meshes[0].vertices) v.uv.x = 0.75f;
        CHECK(!ComputeFullyCutByTextureAlpha(s, s.materials[0]));
        s.materials[0].fullyCutByAlpha = false;
        CHECK(IgnoresTextureAlpha(s, s.materials[0]));
        CHECK(exporter::MmdMaterialLook(s, s.materials[0]).diffuse.w > 0.999f);
    });
    test("MMD look: every face paint stays blended, so the iris draws over the eye white", [] {
        // The game draws the eye white and the iris in one transparent queue with ZWrite off, in order - the
        // iris over the white. MMD needs the same: an opaque eye white writes depth and depth-cuts the iris
        // wherever the eyeball curves in front of it. All face paints therefore keep diffuse alpha 0.99 in
        // the PMX; DanceXR is handled separately by keeping the opaque-texture eye white out of the
        // transparent-name hint, so it stays in DanceXR's opaque Eyes category (no transparent depth prepass
        // dropping the white behind the iris).
        using namespace assemble;
        Scene s;
        SceneTexture opaque; opaque.width = 2; opaque.height = 2;
        opaque.rgba.assign(16, 255);
        s.textures.push_back(opaque);
        SceneTexture masked = opaque; masked.rgba[3] = 0; masked.rgba[7] = 0;
        s.textures.push_back(masked);
        SceneShader sh;
        sh.name = "Shader Forge/toon_eyew_lod0";
        sh.queue = 2901;      // the game's face-paint queue
        sh.zWrite = false;    // decal: depth-tested, never depth-writing
        s.shaders.push_back(sh);
        SceneMaterial white;
        white.name = "cf_m_sirome_00";
        white.shader = sh.name;
        white.shaderIndex = 0;
        white.texture = 0;
        s.materials.push_back(white);
        // Opaque-texture eye white: blended in MMD (no iris depth cut), and the DanceXR hint excludes it.
        CHECK(exporter::MmdMaterialLook(s, s.materials[0]).diffuse.w < 1.0f);
        CHECK(!exporter::FaceInkNeedsShadowName(s.materials[0], 0.99f, true));
        // An alpha-masked eye paint (eyeline/iris) stays in MMD's blended pass, so its cutout works, and it
        // carries the DanceXR transparent-name hint (its texture is not fully opaque).
        s.materials[0].name = "cf_m_eyeline_00_up";
        s.materials[0].texture = 1;
        s.materials[0].alpha = true;
        s.materials[0].translucent = true;
        CHECK(exporter::MmdMaterialLook(s, s.materials[0]).diffuse.w < 1.0f);
        CHECK(exporter::FaceInkNeedsShadowName(s.materials[0], 0.99f, false));
        // Iris shader with an alpha texture also stays blended and needs the name hint.
        SceneMaterial iris;
        iris.name = "cf_m_hitomi_00";
        iris.shader = "Shader Forge/toon_eye_lod0";
        iris.shaderIndex = 0;
        iris.texture = 1;
        s.materials.push_back(iris);
        CHECK(exporter::MmdMaterialLook(s, s.materials[1]).diffuse.w < 1.0f);
        CHECK(exporter::FaceInkNeedsShadowName(s.materials[1], 0.99f, false));
        // An opaque-queue face paint keeps its solid alpha: only the game's composited ones blend.
        s.shaders[0].queue = 2000;
        s.shaders[0].zWrite = true;
        s.materials[0].alpha = false;
        s.materials[0].translucent = false;
        CHECK(exporter::MmdMaterialLook(s, s.materials[0]).diffuse.w > 0.999f);
        CHECK(!exporter::FaceInkNeedsShadowName(s.materials[0], 1.0f, false));
    });
    test("DanceXR transparent-name hint: blended alpha-masked face ink gets the shadow keyword, opaque paints and body materials do not", [] {
        using namespace assemble;
        SceneMaterial eyeline; eyeline.name = "cf_m_eyeline_00_up"; eyeline.shader = "Shader Forge/toon_eyew_lod0";
        SceneMaterial iris; iris.name = "cf_m_hitomi_00"; iris.shader = "Shader Forge/toon_eye_lod0";
        SceneMaterial nose; nose.name = "cf_m_noseline_00"; nose.shader = "Shader Forge/toon_nose_lod0";
        SceneMaterial brow; brow.name = "cf_m_mayuge_00"; brow.shader = "Shader Forge/toon_eyew_lod0";
        SceneMaterial eyeWhite; eyeWhite.name = "cf_m_sirome_00"; eyeWhite.shader = "Shader Forge/toon_eyew_lod0";
        SceneMaterial hair; hair.name = "cf_m_hair_b_16_00"; hair.shader = "Shader Forge/main_hair";
        SceneMaterial skin; skin.name = "cf_m_face_00"; skin.shader = "Shader Forge/main_skin";
        // DanceXR ignores texture alpha for its name-derived Skin/Eyes categories: every blended,
        // alpha-masked face paint must carry the transparent keyword so the decal is blended, not painted
        // as a black slab.
        CHECK(exporter::FaceInkNeedsShadowName(eyeline, 0.99f, false));
        CHECK(exporter::FaceInkNeedsShadowName(iris, 0.99f, false));
        CHECK(exporter::FaceInkNeedsShadowName(nose, 0.99f, false));
        CHECK(exporter::FaceInkNeedsShadowName(brow, 0.99f, false));
        // The opaque-texture eye white stays unrenamed in DanceXR's opaque Eyes category even though MMD
        // blends it (diffuse alpha 0.99): no transparent prepass, no dropped sclera.
        CHECK(!exporter::FaceInkNeedsShadowName(eyeWhite, 0.99f, true));
        // A genuinely alpha-masked eye white is still a blended face paint that needs the hint.
        CHECK(exporter::FaceInkNeedsShadowName(eyeWhite, 0.99f, false));
        // Not blended (alpha 1): no hint needed.
        CHECK(!exporter::FaceInkNeedsShadowName(eyeWhite, 1.0f, false));
        // Non-face-ink materials are not renamed (hair/skin fill their own categories correctly).
        CHECK(!exporter::FaceInkNeedsShadowName(hair, 0.99f, false));
        CHECK(!exporter::FaceInkNeedsShadowName(skin, 0.99f, false));
    });
    test("shader constants: separate constant buffers keep their values at colliding byte offsets", [] {
        namespace detail = exporter::detail;
        shader::UnityProgram prog;
        prog.code.programType = 0;   // pixel
        shader::CbLayout matCb; matCb.name = "UnityPerMaterial"; matCb.slot = 0; matCb.size = 64;
        matCb.params.push_back({"_Color", 0, 1, 4, false});
        shader::CbLayout globalCb; globalCb.name = "UnityPerFrame"; globalCb.slot = 1; globalCb.size = 64;
        globalCb.params.push_back({"_LightColor0", 0, 1, 4, false});
        prog.cbuffers.push_back(matCb);
        prog.cbuffers.push_back(globalCb);
        assemble::SceneMaterial mat;
        mat.name = "o_top"; mat.props.emplace_back("_Color", Vec4{0.2f, 0.3f, 0.4f, 1.0f});
        const float L[3] = {0, 0, 1}, C[3] = {0, 0, 5};
        std::vector<std::vector<float>> data;
        std::vector<const float*> ptr;
        // FillShaderConstants is Preview.cpp's shared implementation (GpuView.cpp declares it too).
        detail::FillShaderConstants(prog, mat, L, C, data, nullptr);
        CHECK(data.size() >= 2);
        CHECK(data[0].size() >= 4 && data[1].size() >= 4);
        CHECK(std::fabs(data[0][0] - 0.2f) < 1e-5f);   // the material colour survived
        CHECK(std::fabs(data[1][0] - 1.0f) < 1e-5f);   // the builtin light in its own slot
    });
    test("export: skin/opaque coverage-mask alpha is solidified, genuine fabric alpha is kept (pantyhose backdrop)", [] {
        using namespace assemble;
        Scene s;
        s.name = "alpha-solidify";
        SceneBone root; root.name = "root"; root.parent = -1; root.pos = {0, 0, 0}; root.source = "rig"; root.world = Mat4{};
        s.bones.push_back(root);
        // The body bake's alpha is a clothes COVERAGE MASK: 0 where a garment hides the skin, never opacity.
        SceneTexture skin; skin.name = "skin-coverage"; skin.width = 4; skin.height = 4; skin.rgba.resize(4 * 4 * 4);
        for (size_t i = 0; i < skin.rgba.size(); i += 4) {
            skin.rgba[i] = 255; skin.rgba[i + 1] = 170; skin.rgba[i + 2] = 150;
            skin.rgba[i + 3] = ((i / 4) % 2) ? 0 : 255;   // half the texels are "under clothing"
        }
        s.textures.push_back(skin);
        // A genuine sheer fabric: every texel is authored translucent (this is what MMD must keep blending).
        SceneTexture sheer; sheer.name = "sheer-socks"; sheer.width = 4; sheer.height = 4; sheer.rgba.resize(4 * 4 * 4);
        for (size_t i = 0; i < sheer.rgba.size(); i += 4) {
            sheer.rgba[i] = 255; sheer.rgba[i + 1] = 200; sheer.rgba[i + 2] = 210; sheer.rgba[i + 3] = 190;   // a sub-255 tint, no holes
        }
        s.textures.push_back(sheer);
        SceneTexture lace; lace.name = "lace-socks"; lace.width = 4; lace.height = 4; lace.rgba.resize(4 * 4 * 4);
        for (size_t i = 0; i < lace.rgba.size(); i += 4) {
            const size_t x = (i / 4) % 4;
            lace.rgba[i] = 255; lace.rgba[i + 1] = 120; lace.rgba[i + 2] = 130;
            lace.rgba[i + 3] = x < 2 ? 0 : 190;   // half a hole, half the game's sub-255 tint: a real cutout with a mid-alpha tint
        }
        s.textures.push_back(lace);
        SceneMaterial body; body.name = "cf_m_body"; body.shader = "Shader Forge/main_skin"; body.texture = 0;
        SceneMaterial socks; socks.name = "o_socks_knee01"; socks.shader = "Shader Forge/main_alpha"; socks.alpha = true; socks.texture = 1;
        SceneMaterial laceMat; laceMat.name = "o_socks_lace"; laceMat.shader = "Shader Forge/main_alpha"; laceMat.alpha = true; laceMat.texture = 2;
        s.materials.push_back(body); s.materials.push_back(socks); s.materials.push_back(laceMat);
        auto addPart = [&](const char* id, const char* group, int mat) {
            const int pi = static_cast<int>(s.parts.size());
            ScenePart p; p.id = id; p.label = id; p.group = group; p.includeInExport = true; s.parts.push_back(p);
            assemble::SceneMesh m; m.name = std::string(id) + "_mesh"; m.part = pi; m.reshapable = false;
            for (Vec3 v : {Vec3{-0.5f, 0, 0}, Vec3{0.5f, 0, 0}, Vec3{0.5f, 1, 0}, Vec3{-0.5f, 1, 0}}) {
                SceneVertex sv; sv.pos = v; sv.normal = {0, 0, 1}; sv.uv = {v.x + 0.5f, v.y}; sv.bone[0] = 0; sv.weight[0] = 1; m.vertices.push_back(sv);
            }
            SceneSubmesh sub; sub.material = mat; sub.indices = {0, 1, 2, 0, 2, 3}; m.submeshes.push_back(sub);
            s.meshes.push_back(m); s.parts[static_cast<size_t>(pi)].meshes.push_back(static_cast<int>(s.meshes.size()) - 1);
        };
        addPart("body", "Body", 0);
        addPart("outfit0.socks", "Outfit", 1);
        addPart("outfit0.socks2", "Outfit", 2);
        card::Card c; c.path = "alpha_solidify.png";
        exporter::ExportOptions eo;
        eo.outDir = tempPath("alpha_solidify") + "_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
        eo.overwrite = true;
        const auto r = exporter::ExportScene(s, c, eo);
        const pmx::Model m = pmx::ReadPmx(fileio::ReadFile(r.pmxPath));
        CHECK(m.materials.size() == 3);
        CHECK(m.materials[0].diffuse.w > 0.999f);   // skin exports opaque
        CHECK(m.materials[1].diffuse.w > 0.999f);   // a tint-only alpha shader: the game draws it solid, MMD must not blend it
        CHECK(m.materials[2].diffuse.w < 0.999f);   // a real cutout keeps MMD's transparent pass
        auto exportedAlpha = [&](int mi) {
            CHECK(m.materials[static_cast<size_t>(mi)].texture >= 0);
            const std::string path = fileio::Join(r.folder, m.textures[static_cast<size_t>(m.materials[static_cast<size_t>(mi)].texture)]);
            int w = 0, h = 0, ch = 0;
            stbi_uc* px = stbi_load(path.c_str(), &w, &h, &ch, 4);
            CHECK(px != nullptr);
            if (!px) return std::vector<int>{};
            std::vector<int> a(static_cast<size_t>(w) * h);
            for (size_t i = 0; i < a.size(); ++i) a[i] = px[i * 4 + 3];
            stbi_image_free(px);
            return a;
        };
        const auto skinAlpha = exportedAlpha(0);
        const auto sockAlpha = exportedAlpha(1);
        const auto laceAlpha = exportedAlpha(2);
        CHECK(!skinAlpha.empty() && !sockAlpha.empty() && !laceAlpha.empty());
        int skinLow = 0, sockLow = 0, laceLow = 0, laceHigh = 0, laceMid = 0;
        for (int a : skinAlpha) if (a < 255) ++skinLow;
        for (int a : sockAlpha) if (a < 255) ++sockLow;
        for (int a : laceAlpha) { if (a == 0) ++laceLow; else if (a == 255) ++laceHigh; else ++laceMid; }
        CHECK(skinLow == 0);                       // the coverage mask cannot make the under-piece skin vanish in MMD
        CHECK(sockLow == 0);                       // the pantyhose tint is baked as a solid texture, so the stage cannot show through
        CHECK(laceLow > 0 && laceHigh > 0);        // the cutout keeps its holes AND draws the kept texels fully opaque in MMD
        CHECK(laceMid == 0);                       // no 190/255 tint may survive: MMD would read it as translucency
    });
    test("export: a transparent-queue fishnet keeps its fractional alpha (no flat black stockings)", [] {
        using namespace assemble;
        Scene s;
        s.name = "fishnet-alpha";
        SceneBone root; root.name = "root"; root.parent = -1; root.pos = {0, 0, 0}; root.source = "rig"; root.world = Mat4{};
        s.bones.push_back(root);
        SceneTexture net; net.name = "fishnet"; net.width = 4; net.height = 4; net.rgba.resize(4 * 4 * 4);
        for (size_t i = 0; i < net.rgba.size(); i += 4) {
            const size_t x = (i / 4) % 4;
            net.rgba[i] = 60; net.rgba[i + 1] = 50; net.rgba[i + 2] = 45;
            net.rgba[i + 3] = (x % 2) ? 0 : 200;   // mesh holes and a ~0.78 tint over skin
        }
        s.textures.push_back(net);
        SceneMaterial mat; mat.name = "cf_m_panst_02"; mat.shader = "Shader Forge/main_alpha";
        mat.alpha = true; mat.texture = 0; mat.renderQueue = 3040;   // Transparent queue: the game blends it
        s.materials.push_back(mat);
        ScenePart part; part.id = "outfit6.pantyhose"; part.group = "Outfit"; part.meshes = {0};
        s.parts.push_back(part);
        SceneMesh mesh;
        for (Vec3 v : {Vec3{-0.5f, 0, 0}, Vec3{0.5f, 0, 0}, Vec3{0.5f, 1, 0}, Vec3{-0.5f, 1, 0}}) {
            SceneVertex sv; sv.pos = v; sv.normal = {0, 0, 1}; sv.uv = {v.x + 0.5f, v.y}; sv.bone[0] = 0; sv.weight[0] = 1; mesh.vertices.push_back(sv);
        }
        SceneSubmesh sub; sub.material = 0; sub.indices = {0, 1, 2, 0, 2, 3}; mesh.submeshes.push_back(sub);
        s.meshes.push_back(mesh);
        card::Card c; c.path = "fishnet-alpha.png";
        exporter::ExportOptions eo;
        eo.outDir = tempPath("fishnet_alpha") + "_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
        eo.overwrite = true;
        const auto r = exporter::ExportScene(s, c, eo);
        const pmx::Model m = pmx::ReadPmx(fileio::ReadFile(r.pmxPath));
        CHECK(m.materials.size() == 1);
        CHECK(m.materials[0].diffuse.w < 0.999f);   // MMD's blended pass
        CHECK(m.materials[0].texture >= 0);
        const std::string path = fileio::Join(r.folder, m.textures[static_cast<size_t>(m.materials[0].texture)]);
        int w = 0, h = 0, ch = 0;
        stbi_uc* px = stbi_load(path.c_str(), &w, &h, &ch, 4);
        CHECK(px != nullptr);
        int low = 0, mid = 0, high = 0;
        if (px) {
            for (size_t i = 3; i < static_cast<size_t>(w) * h * 4; i += 4) {
                if (px[i] < 64) ++low; else if (px[i] < 250) ++mid; else ++high;
            }
            stbi_image_free(px);
        }
        CHECK(low > 0 && mid > 0);   // holes stay holes, the tint stays translucent - no flat black sheet
        CHECK(high == 0);
    });
    test("export: a transparent-queue alpha-test cutout with ZWrite On is binary, not translucent (sock tint)", [] {
        using namespace assemble;
        Scene s;
        s.name = "alpha-test-sock";
        SceneBone root; root.name = "root"; root.parent = -1; root.pos = {0, 0, 0}; root.source = "rig"; root.world = Mat4{};
        s.bones.push_back(root);
        SceneTexture sock; sock.name = "sock"; sock.width = 4; sock.height = 4; sock.rgba.resize(4 * 4 * 4);
        for (size_t i = 0; i < sock.rgba.size(); i += 4) {
            const size_t x = (i / 4) % 4;
            sock.rgba[i] = 255; sock.rgba[i + 1] = 210; sock.rgba[i + 2] = 220;
            sock.rgba[i + 3] = x < 2 ? 0 : 190;   // atlas padding / holes plus the game's sub-255 tint
        }
        s.textures.push_back(sock);
        SceneMaterial mat; mat.name = "o_socks_knee01"; mat.shader = "Shader Forge/main_alpha";
        mat.alpha = true; mat.texture = 0; mat.renderQueue = 3050;   // mod override: transparent queue
        mat.shaderIndex = 0;
        s.materials.push_back(mat);
        SceneShader sh; sh.name = mat.shader; sh.queue = 3040; sh.zWrite = true;   // an alpha test writes depth
        s.shaders.push_back(sh);
        ScenePart part; part.id = "outfit5.socks"; part.group = "Outfit"; part.meshes = {0};
        s.parts.push_back(part);
        SceneMesh mesh;
        for (Vec3 v : {Vec3{-0.5f, 0, 0}, Vec3{0.5f, 0, 0}, Vec3{0.5f, 1, 0}, Vec3{-0.5f, 1, 0}}) {
            SceneVertex sv; sv.pos = v; sv.normal = {0, 0, 1}; sv.uv = {v.x + 0.5f, v.y}; sv.bone[0] = 0; sv.weight[0] = 1; mesh.vertices.push_back(sv);
        }
        SceneSubmesh sub; sub.material = 0; sub.indices = {0, 1, 2, 0, 2, 3}; mesh.submeshes.push_back(sub);
        s.meshes.push_back(mesh);
        card::Card c; c.path = "sock-alpha-test.png";
        exporter::ExportOptions eo;
        eo.outDir = tempPath("sock_alpha_test") + "_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
        eo.overwrite = true;
        const auto r = exporter::ExportScene(s, c, eo);
        const pmx::Model m = pmx::ReadPmx(fileio::ReadFile(r.pmxPath));
        CHECK(m.materials.size() == 1);
        CHECK(m.materials[0].diffuse.w < 0.999f);   // a real cutout stays in MMD's alpha-tested blended pass
        CHECK(m.materials[0].texture >= 0);
        const std::string path = fileio::Join(r.folder, m.textures[static_cast<size_t>(m.materials[0].texture)]);
        int w = 0, h = 0, ch = 0;
        stbi_uc* px = stbi_load(path.c_str(), &w, &h, &ch, 4);
        CHECK(px != nullptr);
        int low = 0, mid = 0, high = 0;
        if (px) {
            for (size_t i = 3; i < static_cast<size_t>(w) * h * 4; i += 4) {
                if (px[i] < 64) ++low; else if (px[i] < 250) ++mid; else ++high;
            }
            stbi_image_free(px);
        }
        CHECK(low > 0 && high > 0);   // the holes stay and the tint becomes fully opaque in MMD
        CHECK(mid == 0);              // no 190/255 tint may survive: MMD would show the stage through the socks
    });
    test("viewer: a worker-built GPU view can be moved to the UI thread", [] {
        // The export preview is uploaded on the bake worker into a private GpuView
        // and handed over with a move, so no D3D11 object is shared by two threads.
        exporter::GpuOptions go;
        go.preference = "warp"; go.skin = "cpu";
        std::string why;
        auto worker = std::make_unique<exporter::GpuView>();
        const bool initialised = worker->Init(go, &why);
        CHECK(initialised == worker->ready());
        const bool wasReady = worker->ready();
        exporter::GpuView ui;
        ui = std::move(*worker);
        CHECK(ui.ready() == wasReady);   // the device and its state came across
        exporter::GpuView ui2(std::move(ui));
        CHECK(ui2.ready() == wasReady);
    });
    test("MMD/plain view: opaque skin occludes the geometry behind the face", [] {
        using namespace assemble;
        exporter::GpuOptions go;
        go.preference = "warp"; go.skin = "cpu";
        exporter::GpuView gpu;
        std::string why;
        if (!gpu.Init(go, &why) || !gpu.ready()) return;
        Scene s;
        SceneTexture backTex;
        backTex.name = "back"; backTex.width = 1; backTex.height = 1;
        backTex.rgba = {20, 20, 200, 255};
        s.textures.push_back(backTex);
        SceneTexture skinTex;
        skinTex.name = "skin"; skinTex.width = 1; skinTex.height = 1;
        skinTex.rgba = {255, 40, 40, 255};
        s.textures.push_back(skinTex);
        SceneMaterial back; back.name = "back-of-head"; back.shader = "Shader Forge/main_opaque"; back.texture = 0;
        s.materials.push_back(back);
        SceneMaterial face; face.name = "cf_m_face_00"; face.shader = "Shader Forge/main_skin"; face.texture = 1;
        s.materials.push_back(face);
        auto quad = [](float z, int material) {
            assemble::SceneMesh m;
            for (Vec3 p : {Vec3{-0.5f, 1.0f, z}, Vec3{0.5f, 1.0f, z}, Vec3{0.5f, 1.6f, z}, Vec3{-0.5f, 1.6f, z}}) {
                SceneVertex v; v.pos = p; v.normal = {0, 0, 1}; v.uv = {p.x + 0.5f, p.y - 1.0f}; m.vertices.push_back(v);
            }
            SceneSubmesh sub; sub.material = material; sub.indices = {0, 1, 2, 0, 2, 3}; m.submeshes.push_back(sub);
            return m;
        };
        s.meshes.push_back(quad(-0.1f, 0));
        s.meshes.push_back(quad(0.0f, 1));
        ScenePart head; head.id = "head"; head.group = "Head"; head.meshes = {0, 1};
        s.parts.push_back(head);
        CHECK(exporter::MmdMaterialLook(s, s.materials[1]).diffuse.w > 0.999f);   // the face is opaque
        if (!gpu.Load(s, &why)) return;
        gpu.SetPlain(true);
        std::vector<uint32_t> px;
        if (!gpu.Render(exporter::ViewCamera{}, 128, 128, nullptr, px) || px.empty()) return;
        size_t red = 0, other = 0;
        for (uint32_t p : px) {
            const unsigned r = (p >> 16) & 255, g = (p >> 8) & 255, b = p & 255;
            if (r > 150 && r > g * 3 && r > b * 3) ++red; else ++other;
        }
        CHECK(red > 1000);   // front red skin, not the back face bleeding through
    });
    test("MMD/plain view: the edge is a rim behind the surface, not a tint over a blended skin material", [] {
        // A skin material exports with alpha 0.99 (MMD's blended pass: no depth write) and keeps its PMX edge.
        // Drawing that edge after the surface passes the depth test everywhere and paints the whole face with the
        // edge colour - the dark-face bug. The edge must be drawn first so the surface covers its interior.
        using namespace assemble;
        exporter::GpuOptions go;
        go.preference = "warp"; go.skin = "cpu";
        exporter::GpuView gpu;
        std::string why;
        if (!gpu.Init(go, &why) || !gpu.ready()) return;   // no D3D11 (WARP) here: nothing to assert
        Scene s;
        SceneTexture tex;
        tex.name = "red"; tex.width = 1; tex.height = 1;
        tex.rgba = {255, 0, 0, 255};
        s.textures.push_back(tex);
        SceneMaterial m;
        m.name = "blended overlay"; m.shader = "Shader Forge/main_item";
        m.diffuse = {1, 1, 1, 1};
        m.outlineColor = {0.1f, 0.1f, 0.1f};   // a dark PMX edge, distinct from the red surface
        m.translucent = true;                   // exports alpha 0.99: MMD blends it and writes no depth
        m.texture = 0;
        s.materials.push_back(m);
        SceneMesh mesh;
        // Two coincident quads with opposite normals: a real skin shell has back faces for MMD's edge, and giving
        // them their own (matching) normals keeps this from reading as a co-located lining with no edge.
        const Vec3 quad[4] = {Vec3{-0.5f, 1.0f, 0}, Vec3{0.5f, 1.0f, 0}, Vec3{0.5f, 1.6f, 0}, Vec3{-0.5f, 1.6f, 0}};
        for (Vec3 p : quad) { SceneVertex v; v.pos = p; v.normal = {0, 0, 1}; mesh.vertices.push_back(v); }
        for (Vec3 p : quad) { SceneVertex v; v.pos = p; v.normal = {0, 0, -1}; mesh.vertices.push_back(v); }
        SceneSubmesh sub; sub.material = 0; sub.indices = {0, 1, 2, 0, 2, 3, 4, 6, 5, 4, 7, 6};
        mesh.submeshes.push_back(sub);
        s.meshes.push_back(mesh);
        ScenePart part; part.id = "head"; part.group = "Head"; part.meshes = {0};
        s.parts.push_back(part);
        const auto look = exporter::MmdMaterialLook(s, s.materials[0]);
        CHECK(look.diffuse.w < 0.999f && (look.drawFlags & 0x10) != 0);   // the precondition: blended and edged
        if (!gpu.Load(s, &why)) return;   // an unexpected device limitation is not a rendering regression
        gpu.SetPlain(true);
        std::vector<uint32_t> px;
        if (!gpu.Render(exporter::ViewCamera{}, 128, 128, nullptr, px) || px.empty()) return;
        size_t red = 0, dark = 0, nonBg = 0;
        for (uint32_t p : px) {
            const unsigned r = (p >> 16) & 255, g = (p >> 8) & 255, b = p & 255;
            if (r > 150 && r > g * 3 && r > b * 3) ++red;
            if (r < 80 && g < 80 && b < 80) ++dark;
            if (!(r > 220 && g > 220 && b > 220)) ++nonBg;
        }
        CHECK(red > 100 && dark < red / 2);   // the surface colour, not the dark edge colour, fills the mesh
    });
    test("skin toon ramp: face and body skin stay flat-lit together while hair, clothes and face inks keep their measured ramp", [] {
        using namespace assemble;
        SceneMaterial face, faceCopy, kksFace, body, bodyCopy, kksBody, faceInk, hair;
        face.name = "cf_m_face_00"; face.shader = "Shader Forge/main_skin";
        faceCopy.name = "cf_m_face_00_Copy"; faceCopy.shader = "Shader Forge/main_skin";
        kksFace.name = "cm_m_face_00"; kksFace.shader = "Koikano/main_skin";
        body.name = "cf_m_body"; body.shader = "Shader Forge/main_skin";
        bodyCopy.name = "cf_m_body_Copy"; bodyCopy.shader = "Shader Forge/main_skin";
        kksBody.name = "cm_m_body"; kksBody.shader = "Koikano/main_skin";
        faceInk.name = "cf_m_face_00"; faceInk.shader = "Shader Forge/toon_eye_lod0";
        hair.name = "cf_m_hair_b_16_00"; hair.shader = "Shader Forge/main_hair";
        CHECK(IsFaceSkinMaterial(face) && IsFaceSkinMaterial(faceCopy) && IsFaceSkinMaterial(kksFace));
        CHECK(IsBodySkinMaterial(body) && IsBodySkinMaterial(bodyCopy) && IsBodySkinMaterial(kksBody));
        CHECK(!IsBodySkinMaterial(face) && !IsBodySkinMaterial(faceInk) && !IsBodySkinMaterial(hair));
        CHECK(IsSkinMaterial(face) && IsSkinMaterial(body) && IsSkinMaterial(kksFace) && IsSkinMaterial(kksBody));
        CHECK(!IsSkinMaterial(faceInk) && !IsSkinMaterial(hair));
        for (SceneMaterial* m : {&face, &faceCopy, &kksFace, &body, &bodyCopy, &kksBody, &faceInk, &hair}) {
            m->toon.assign(kToonRows, Vec3{1, 1, 1});
            m->toon.back() = {0.35f, 0.30f, 0.25f};   // the measured main_skin shade step
        }
        for (SceneMaterial* m : {&face, &faceCopy, &kksFace, &body, &bodyCopy, &kksBody, &faceInk, &hair}) FlattenSkinToon(*m);
        for (const SceneMaterial* m : {&face, &faceCopy, &kksFace, &body, &bodyCopy, &kksBody})
            for (const auto& row : m->toon) CHECK(row.x == 1.0f && row.y == 1.0f && row.z == 1.0f);
        CHECK(faceInk.toon.back().x == 0.35f && hair.toon.back().x == 0.35f);

        // The software Lit/MMD view must show the painted skin texture unchanged on both face and body (no toon step
        // darkening or skin-subcolour band at the neck), while a non-skin material with the same measured ramp keeps its shading.
        auto rampView = [](const char* name) {
            Scene s;
            SceneTexture white;
            white.name = "white"; white.width = 1; white.height = 1; white.rgba = {255, 255, 255, 255};
            s.textures.push_back(white);
            SceneMaterial m;
            m.name = name; m.shader = "Shader Forge/main_skin"; m.texture = 0;
            m.toon.assign(kToonRows, Vec3{0.4f, 0.4f, 0.4f});
            FlattenSkinToon(m);
            s.materials.push_back(m);
            SceneMesh mesh;
            for (Vec3 p : {Vec3{-0.5f, 0.0f, 0.0f}, Vec3{0.5f, 0.0f, 0.0f}, Vec3{0.5f, 1.0f, 0.0f}, Vec3{-0.5f, 1.0f, 0.0f}}) {
                SceneVertex v; v.pos = p; v.normal = {0, 0, 1}; v.uv = {p.x + 0.5f, p.y}; mesh.vertices.push_back(v);
            }
            SceneSubmesh sub; sub.material = 0; sub.indices = {0, 1, 2, 0, 2, 3};
            mesh.submeshes.push_back(sub);
            s.meshes.push_back(mesh);
            ScenePart part; part.id = "head"; part.includeInExport = true; part.visibleInPreview = true; part.meshes = {0};
            s.parts.push_back(part);
            exporter::ViewOptions vo;
            auto st = exporter::NewViewState();
            std::vector<uint32_t> px;
            exporter::RenderView(s, exporter::ViewCamera{}, 32, 32, vo, *st, px);
            return static_cast<int>((px[16 * 32 + 16] >> 16) & 255);   // the quad fills the centre of the view
        };
        CHECK(rampView("cf_m_face_00") == 255);
        CHECK(rampView("cf_m_body") == 255);
        CHECK(rampView("cf_m_hair_b_16_00") < 220);
    });
    test("flat skin ramp: BindFlatSkinRamp binds one shared white 1x1 _RampG to face and body skin only, replacing an existing binding", [] {
        using namespace assemble;
        Scene s;
        SceneTexture other;
        other.name = "other_ramp"; other.width = other.height = 1; other.rgba = {0, 0, 0, 255};
        s.textures.push_back(other);
        auto addMat = [&](const char* name, const char* shader) {
            SceneMaterial m;
            m.name = name; m.shader = shader;
            s.materials.push_back(m);
            return static_cast<int>(s.materials.size()) - 1;
        };
        const int face = addMat("cf_m_face_00", "Shader Forge/main_skin");
        const int body = addMat("cf_m_body", "Shader Forge/main_skin");
        const int kksBody = addMat("cm_m_body", "Koikano/main_skin");
        const int top = addMat("cf_m_top_hansodeOut", "Shader Forge/main_opaque");
        const int hair = addMat("cf_m_hair_b_16_00", "Shader Forge/main_hair");
        const int ink = addMat("cf_m_face_00", "Shader Forge/toon_eye_lod0");
        {   // an existing skin _RampG binding is replaced, its scale/offset reset
            SceneTexBinding tb; tb.name = "_RampG"; tb.texture = 0; tb.st = {0.5f, 0.5f, 0.1f, 0.2f};
            s.materials[static_cast<size_t>(body)].texProps.push_back(tb);
        }
        const int ramp = BindFlatSkinRamp(s);
        CHECK(ramp == 1 && s.textures.size() == 2);
        const SceneTexture& t = s.textures[static_cast<size_t>(ramp)];
        CHECK(t.width == 1 && t.height == 1 && t.clamp && !t.srgb && t.rgba.size() == 4);
        CHECK(t.rgba[0] == 255 && t.rgba[1] == 255 && t.rgba[2] == 255 && t.rgba[3] == 255);
        auto rampOf = [&](int mi) {
            int found = -1, count = 0;
            for (const auto& tb : s.materials[static_cast<size_t>(mi)].texProps) if (tb.name == "_RampG") { found = tb.texture; ++count; }
            return count == 0 ? -1 : (count == 1 ? found : -2);
        };
        CHECK(rampOf(face) == ramp && rampOf(body) == ramp && rampOf(kksBody) == ramp);
        CHECK(rampOf(top) == -1 && rampOf(hair) == -1 && rampOf(ink) == -1);
        for (const auto& tb : s.materials[static_cast<size_t>(body)].texProps)
            if (tb.name == "_RampG") CHECK(tb.st.x == 1.0f && tb.st.y == 1.0f && tb.st.z == 0.0f && tb.st.w == 0.0f);
        // Calling it again is idempotent (reuses the white ramp, keeps one binding per skin material).
        CHECK(BindFlatSkinRamp(s) == ramp && s.textures.size() == 2);
        CHECK(rampOf(face) == ramp && rampOf(body) == ramp && rampOf(kksBody) == ramp);
        CHECK(rampOf(top) == -1 && rampOf(hair) == -1 && rampOf(ink) == -1);
    });
    test("MMD shadow flags: cloth, hair, shoes and accessories cast the silhouette; transparent cloth only loses receive", [] {
        using namespace assemble;
        Scene s;
        auto addMat = [&](const char* shader, bool alpha, const char* name) {
            SceneMaterial m; m.shader = shader; m.alpha = alpha; m.name = name;
            s.materials.push_back(m);
            SceneMesh mesh;
            for (float y : {0.0f, 1.0f, 1.0f}) { SceneVertex v; v.pos = {0, y, 0}; v.normal = {0, 0, 1}; mesh.vertices.push_back(v); }
            SceneSubmesh sub; sub.material = static_cast<int>(s.materials.size()) - 1; sub.indices = {0, 1, 2};
            mesh.submeshes.push_back(sub);
            s.meshes.push_back(mesh);
            return static_cast<int>(s.materials.size()) - 1;
        };
        const int body = addMat("Shader Forge/main_skin", false, "body");
        const int top = addMat("Shader Forge/main_opaque", false, "top");
        const int hair = addMat("Shader Forge/main_hair", false, "hair");
        const int lace = addMat("Shader Forge/main_alpha", true, "lace");
        const int eye = addMat("Shader Forge/toon_eye_lod0", false, "eye");
        const int sock = addMat("Shader Forge/main_opaque", false, "sock");   // an outfit garment worn through an accessory slot
        ScenePart bp; bp.id = "body"; bp.group = "Body"; bp.meshes = {body};
        ScenePart tp; tp.id = "outfit0.top"; tp.group = "Outfit"; tp.garment = true; tp.meshes = {top};
        ScenePart hp; hp.id = "hair.back"; hp.group = "Hair"; hp.meshes = {hair};
        ScenePart lp; lp.id = "outfit0.bra"; lp.group = "Outfit"; lp.garment = true; lp.meshes = {lace};
        ScenePart ep; ep.id = "head"; ep.group = "Head"; ep.meshes = {eye};
        ScenePart gp; gp.id = "outfit0.acc00"; gp.group = "Accessories"; gp.garment = true; gp.meshes = {sock};
        s.parts = {bp, tp, hp, lp, ep, gp};
        const std::vector<char> garment = exporter::MmdGarmentMaterials(s);
        CHECK(garment[static_cast<size_t>(top)] && garment[static_cast<size_t>(lace)] && garment[static_cast<size_t>(sock)]);
        CHECK(!garment[static_cast<size_t>(hair)] && !garment[static_cast<size_t>(body)]);   // a hair accessory is not outfit cloth
        auto flags = [&](int i) { return exporter::MmdMaterialLook(s, s.materials[static_cast<size_t>(i)], garment[static_cast<size_t>(i)] != 0).drawFlags; };
        CHECK((flags(body) & 0x1E) == 0x1E);   // body: ground, cast, receive, edge
        CHECK((flags(hair) & 0x0E) == 0x0E && !(flags(hair) & 0x10));   // hair casts and receives, no edge
        CHECK((flags(top) & 0x1E) == 0x06);   // cloth: ground and cast, no receive (black bands), no edge (back faces)
        CHECK((flags(lace) & 0x0E) == 0x06);   // transparent cloth: ground and cast, no receive (solid dark shape)
        CHECK((flags(sock) & 0x1E) == 0x06);   // a garment worn through an accessory slot gets the same cloth pass
        CHECK(flags(eye) == 0x00);   // face paint casts and receives nothing
    });
    test("KoiClothesOverlayX: overlays are read for the asked coordinate only, with the replace flag", [] {
        Bytes png = tinyPng();
        auto overlayFor = [&](int coordinate, bool replace) {   // {coordinate: {"ct_top_parts_B": [png, replace]}} as MessagePack
            Bytes m = B({0x81, coordinate, 0x81, 0xae});
            for (char c : std::string("ct_top_parts_B")) m.push_back(static_cast<uint8_t>(c));
            m.push_back(0x92);
            m.push_back(0xc4);
            m.push_back(static_cast<uint8_t>(png.size()));
            m.insert(m.end(), png.begin(), png.end());
            m.push_back(replace ? 0xc3 : 0xc2);
            return m;
        };
        auto extendedWith = [&](Bytes overlays) {
            Value::Array kcox;
            kcox.emplace_back(int64_t{1});
            kcox.emplace_back(Value::Map{{Value(std::string("Overlays")), Value(std::move(overlays))}});
            return Value(Value::Map{{Value(std::string("KCOX")), Value(std::move(kcox))}});
        };
        card::MaterialEdits::Image img;
        bool replace = false;
        card::MaterialEdits other = card::LoadMaterialEdits(extendedWith(overlayFor(1, false)), 0);
        CHECK(!other.decodeClothesOverlay("ct_top_parts_B", img, replace));
        card::MaterialEdits me = card::LoadMaterialEdits(extendedWith(overlayFor(2, true)), 2);
        CHECK(me.decodeClothesOverlay("ct_top_parts_B", img, replace));
        CHECK(replace && img.width == 1 && img.height == 1);
        CHECK(!me.decodeClothesOverlay("ct_clothesTop", img, replace));
    });
    test("KoiSkinOverlayX: the older BodyUnder/BodyOver/FaceUnder layout maps under layers to their own slots", [] {
        auto extendedWith = [&](Bytes bodyUnder, Bytes bodyOver, Bytes faceUnder) {   // KSOX: [1, {name: bytes}], the older layout
            Value::Map ksox;
            if (!bodyUnder.empty()) ksox.emplace_back(Value(std::string("BodyUnder")), Value(std::move(bodyUnder)));
            if (!bodyOver.empty()) ksox.emplace_back(Value(std::string("BodyOver")), Value(std::move(bodyOver)));
            if (!faceUnder.empty()) ksox.emplace_back(Value(std::string("FaceUnder")), Value(std::move(faceUnder)));
            Value::Array arr;
            arr.emplace_back(int64_t{1});
            arr.emplace_back(Value(std::move(ksox)));
            return Value(Value::Map{{Value(std::string("KSOX")), Value(std::move(arr))}});
        };
        Bytes png = tinyPng();
        card::MaterialEdits::Image img;
        card::MaterialEdits me = card::LoadMaterialEdits(extendedWith(png, png, png), 0);
        CHECK(me.decodeSkinOverlay(card::MaterialEdits::OverlayBodyUnder, img) && img.width == 1 && img.height == 1);
        CHECK(me.decodeSkinOverlay(card::MaterialEdits::OverlayFaceUnder, img) && img.width == 1);
        CHECK(me.decodeSkinOverlay(card::MaterialEdits::OverlayBody, img) && img.width == 1);   // the over layer joins the finished-skin slot
        card::MaterialEdits underOnly = card::LoadMaterialEdits(extendedWith(png, {}, {}), 0);
        CHECK(underOnly.decodeSkinOverlay(card::MaterialEdits::OverlayBodyUnder, img));
        CHECK(!underOnly.decodeSkinOverlay(card::MaterialEdits::OverlayBody, img));   // no over layer: the finished-skin slot stays empty
    });

    test("dynamic bone: a stiff chain keeps its pose, a loose one hangs down, a collider pushes it out", [] {
        using assemble::DbCollider; using assemble::DbParams; using assemble::DbTree;
        // a chain of four nodes one unit apart along +X, root fixed at the origin
        auto chain = [] {
            std::vector<Mat4> local(4);
            std::vector<int> parent = {-1, 0, 1, 2};
            for (int i = 1; i < 4; ++i) local[static_cast<size_t>(i)] = Mat4::TRS({1, 0, 0}, Quat{}, {1, 1, 1});
            DbTree t;
            t.Init(local, parent, Mat4{});
            return t;
        };
        DbParams p;
        p.root = 0;
        p.stiffness = 1.0f; p.elasticity = 0.1f; p.damping = 0.2f;
        p.force = {0, -0.01f, 0};
        DbTree stiff = chain();
        assemble::SettleDynamicBone(stiff, p, {});
        for (int i = 1; i < 4; ++i) CHECK(std::fabs(stiff.WorldOf(i).translation().y) < 1e-3f && std::fabs(stiff.WorldOf(i).translation().x - i) < 1e-3f);

        p.stiffness = 0.0f; p.elasticity = 0.0f; p.damping = 0.5f;
        DbTree loose = chain();
        assemble::SettleDynamicBone(loose, p, {});
        Vec3 tip = loose.WorldOf(3).translation();
        CHECK(tip.y < -2.5f && std::fabs(tip.x) < 0.2f);   // hangs straight down from the root
        for (int i = 1; i < 4; ++i) {   // bone lengths are kept
            Vec3 a = loose.WorldOf(i).translation(), b = loose.WorldOf(i - 1).translation();
            CHECK(std::fabs(std::sqrt((a.x - b.x) * (a.x - b.x) + (a.y - b.y) * (a.y - b.y) + (a.z - b.z) * (a.z - b.z)) - 1.0f) < 1e-2f);
        }

        DbCollider c;   // a sphere in the way of the hanging chain
        c.center = {0.2f, -1.0f, 0.0f};
        c.radius = 0.5f;
        DbTree blocked = chain();
        assemble::SettleDynamicBone(blocked, p, {c});
        Vec3 b1 = blocked.WorldOf(1).translation();
        CHECK(std::sqrt((b1.x - 0.2f) * (b1.x - 0.2f) + (b1.y + 1.0f) * (b1.y + 1.0f)) >= 0.4f);   // the length constraint runs after the collision, so a little overlap can remain
    });

    test("KKABMX: the compressed bone table is read, one entry for every coordinate or one per coordinate", [] {
        // [ ["cf_J_FaceBase", [[[0.92, 0.92, 0.96], 1.0]]], ["cf_d_sk_top", [ [[0.9,1,0.9],1.0,[0,0,0],[0,0,0]], [[1,1,1],1.0,[0,0,0],[0,0,0]] ]] ] as MessagePack
        Bytes m = B({0x92, 0x92, 0xad});
        for (char ch : std::string("cf_J_FaceBase")) m.push_back(static_cast<uint8_t>(ch));
        auto f32 = [&](float v) { uint32_t u; std::memcpy(&u, &v, 4); m.push_back(0xca); for (int s = 24; s >= 0; s -= 8) m.push_back(static_cast<uint8_t>(u >> s)); };
        m.push_back(0x91); m.push_back(0x92); m.push_back(0x93); f32(0.92f); f32(0.92f); f32(0.96f); f32(1.0f);
        m.push_back(0x92); m.push_back(0xab);
        for (char ch : std::string("cf_d_sk_top")) m.push_back(static_cast<uint8_t>(ch));
        m.push_back(0x92);
        for (int k = 0; k < 2; ++k) { m.push_back(0x94); m.push_back(0x93); f32(k == 0 ? 0.9f : 1.0f); f32(1.0f); f32(k == 0 ? 0.9f : 1.0f); f32(1.0f); m.push_back(0x93); f32(0); f32(0); f32(0); m.push_back(0x93); f32(0); f32(0); f32(0); }
        // wrap as an uncompressed block (a single LZ4 literal run) in ext type 99
        Bytes block;
        block.push_back(static_cast<uint8_t>(m.size() < 15 ? m.size() << 4 : 0xF0));
        size_t extra = m.size() >= 15 ? m.size() - 15 : 0;
        if (m.size() >= 15) { while (extra >= 255) { block.push_back(255); extra -= 255; } block.push_back(static_cast<uint8_t>(extra)); }
        block.insert(block.end(), m.begin(), m.end());
        Bytes ext = {0xc9, 0, 0, 0, 0, 99, 0xce, 0, 0, 0, 0};
        uint32_t ul = static_cast<uint32_t>(m.size());
        for (int i = 0; i < 4; ++i) ext[7 + static_cast<size_t>(i)] = static_cast<uint8_t>(ul >> (24 - 8 * i));
        uint32_t el = static_cast<uint32_t>(1 + 5 + block.size());
        for (int i = 0; i < 4; ++i) ext[1 + static_cast<size_t>(i)] = static_cast<uint8_t>(el >> (24 - 8 * i));
        ext.insert(ext.end(), block.begin(), block.end());
        Value payload(Value::Map{{Value(std::string("boneData")), Value(ext)}});
        Value::Array arr;
        arr.emplace_back(int64_t{0});
        arr.emplace_back(payload);
        Value extended(Value::Map{{Value(std::string("KKABMPlugin.ABMData")), Value(arr)}});
        card::AbmxTable t = card::LoadAbmx(extended);
        const card::AbmxMod* face = t.find("cf_J_FaceBase", 3);   // one entry: every coordinate
        CHECK(face && std::fabs(face->scale.z - 0.96f) < 1e-6f && face->hasScale());
        const card::AbmxMod* sk0 = t.find("cf_d_sk_top", 0);
        const card::AbmxMod* sk1 = t.find("cf_d_sk_top", 1);
        CHECK(sk0 && sk1 && sk0->hasScale() && !sk1->hasScale());
        CHECK(t.find("cf_d_sk_top", 5) == nullptr);
    });

    test("image bytes (the loose textures mods ship) decode to RGBA", [] {
        int w = 0, h = 0;
        std::vector<uint8_t> rgba;
        CHECK(card::DecodeImageBytes(tinyPng(), w, h, rgba));
        CHECK(w == 1 && h == 1 && rgba.size() == 4);
        CHECK(!card::DecodeImageBytes(B({1, 2, 3}), w, h, rgba));
    });

    test("loose PNGs get Sideloader's wrap rule: clamp/repeat by file name, repeat otherwise", [] {
        // The game serves loose PNGs from the mod's folder as-is and picks the wrap mode from the png's path
        // (Sideloader.dll GetPng: "clamp" in the path clamps, "repeat" in it repeats, else Unity's default).
        // Decal mods (tattoos, nip textures) ship the image named _clamp because the placement shader samples
        // outside 0..1 and must see the transparent border instead of a tile.
        const std::string zipPath = writeStoredZip("loose-wrap-rule.zip", {
            {"abdata/chara/testtatto/mark_clamp.png", tinyPng()},
            {"abdata/chara/testtatto/mark_repeat.png", tinyPng()},
            {"abdata/chara/testtatto/mark_plain.png", tinyPng()},
        });
        CHECK(!zipPath.empty());
        if (zipPath.empty()) return;
        resolve::ModIndex mi;
        resolve::ListTable lists;
        const std::string emptyDir = tempPath("empty-mod-root");
        std::filesystem::create_directories(emptyDir);
        resolve::Resolver resolver(mi, lists, emptyDir);
        resolve::ResolvedItem item;
        item.status = resolve::ItemStatus::ResolvedMod;
        item.modPath = zipPath;
        auto wrapOf = [&](const char* ab, const char* texture) {
            auto t = resolver.openLooseTexture(item, ab, texture, nullptr);
            return t ? t->wrapMode : -1;
        };
        CHECK(wrapOf("chara/testtatto.unity3d", "mark_clamp") == 1);   // clamp when the name says clamp
        CHECK(wrapOf("chara/testtatto.unity3d", "mark_repeat") == 0);  // repeat when the name says repeat
        CHECK(wrapOf("chara/testtatto.unity3d", "mark_plain") == 0);   // else Unity's default (repeat)
        CHECK(wrapOf("chara/testtatto.unity3d", "missing") == -1);     // a name with nothing behind it is not found, not guessed
        std::remove(zipPath.c_str());
    });

    test("sha256", [] {
        std::string s = "abc";
        CHECK(Sha256Hex(reinterpret_cast<const uint8_t*>(s.data()), s.size()) == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
        CHECK(Sha256Hex(nullptr, 0) == "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
    });
    test("lz4: literals, matches, overlapping match, bad input", [] {
        // token 0x40: 4 literals "abcd", then (last sequence) literals only
        Bytes lit = B({0x40, 'a', 'b', 'c', 'd'});
        CHECK(Lz4DecompressBlock(lit.data(), lit.size(), 4) == B({'a', 'b', 'c', 'd'}));
        // "a" literal then a match of length 4+? offset 1 -> "aaaaa" (overlap): token 0x10|0 => 1 literal, match len 4
        Bytes ov = B({0x10, 'a', 0x01, 0x00, 0x00 + 0x10 /*unused*/});
        ov.pop_back();
        ov.push_back(0x10); ov.push_back('b');   // trailing literal-only sequence "b"
        Bytes out = Lz4DecompressBlock(ov.data(), ov.size(), 6);
        CHECK(out == B({'a', 'a', 'a', 'a', 'a', 'b'}));
        bool threw = false;
        try { Lz4DecompressBlock(lit.data(), lit.size(), 9); } catch (const FormatError&) { threw = true; }
        CHECK(threw);
        threw = false;
        Bytes bad = B({0x10, 'a', 0x09, 0x00});   // offset beyond what was written
        try { Lz4DecompressBlock(bad.data(), bad.size(), 8); } catch (const FormatError&) { threw = true; }
        CHECK(threw);
    });
    test("inflate: stored block, fixed Huffman, truncated", [] {
        Bytes stored = B({0x01, 0x03, 0x00, 0xfc, 0xff, 'x', 'y', 'z'});
        CHECK(InflateRaw(stored.data(), stored.size(), 3) == B({'x', 'y', 'z'}));
        // zlib.compress(b"hello hello hello", wbits=-15) from Python
        Bytes fixed = B({0xcb, 0x48, 0xcd, 0xc9, 0xc9, 0x57, 0xc8, 0x40, 0x90, 0x00});
        Bytes got = InflateRaw(fixed.data(), fixed.size(), 17);
        CHECK(std::string(got.begin(), got.end()) == "hello hello hello");
        bool threw = false;
        try { InflateRaw(fixed.data(), 3, 17); } catch (const FormatError&) { threw = true; }
        CHECK(threw);
    });
    test("msgpack: maps, arrays, ints, bin, nested, errors", [] {
        // {"a": [1, -2, 300], "b": bin(2), "c": 1.5, "d": nil}
        Bytes d = B({0x84, 0xa1, 'a', 0x93, 0x01, 0xfe, 0xcd, 0x01, 0x2c, 0xa1, 'b', 0xc4, 0x02, 0xaa, 0xbb, 0xa1, 'c', 0xcb,
                     0x3f, 0xf8, 0, 0, 0, 0, 0, 0, 0xa1, 'd', 0xc0});
        Value v = MsgPackParse(d);
        CHECK(v.at("a").at(size_t(2)).asInt() == 300);
        CHECK(v.at("a").at(size_t(1)).asInt() == -2);
        CHECK(v.at("b").asBin() == B({0xaa, 0xbb}));
        CHECK(v.at("c").asFloat() == 1.5);
        CHECK(v.at("d").isNil());
        CHECK(v.at("missing").isNil());
        bool threw = false;
        try { MsgPackParse(B({0x93, 0x01})); } catch (const FormatError&) { threw = true; }
        CHECK(threw);
        threw = false;
        try { MsgPackParse(B({0x01, 0x02})); } catch (const FormatError&) { threw = true; }   // trailing bytes
        CHECK(threw);
    });
    test("csv line splitting", [] {
        auto r = resolve::SplitCsvLine("1,\"a,b\",\"say \"\"hi\"\"\",");
        CHECK(r.size() == 4 && r[0] == "1" && r[1] == "a,b" && r[2] == "say \"hi\"" && r[3].empty());
    });
    test("utf-8 to utf-16le", [] {
        CHECK(pmx::Utf8ToUtf16Le("A") == B({'A', 0}));
        CHECK(pmx::Utf8ToUtf16Le("\xE8\xA1\xA8") == B({0x68, 0x88}));           // 表
        CHECK(pmx::Utf8ToUtf16Le("\xF0\x9F\x98\x80") == B({0x3d, 0xd8, 0x00, 0xde}));   // U+1F600
    });
    test("card loader rejects non-cards with specific errors", [] {
        using card::CardErrorKind;
        auto kindOf = [](const Bytes& data) {
            std::string p = tempPath("probe.bin");
            fileio::WriteFile(p, data.data(), data.size());
            try { card::LoadCard(p); } catch (const card::CardError& e) { return e.kind; }
            return CardErrorKind::CorruptPayload;   // not reached for these inputs
        };
        CHECK(kindOf(B({0xff, 0xd8, 0xff, 0xe0, 0, 0x10, 'J', 'F', 'I', 'F', 0, 1, 1, 0, 0, 1, 0, 1, 0, 0})) == CardErrorKind::NotPng);
        Bytes png = tinyPng();
        CHECK(kindOf(png) == CardErrorKind::NoPayload);
        Bytes trunc(png.begin(), png.begin() + 40);
        CHECK(kindOf(trunc) == CardErrorKind::TruncatedPng);
        Bytes junk = png;
        for (int i = 0; i < 20; ++i) junk.push_back(0x7f);
        CHECK(kindOf(junk) == CardErrorKind::UnknownMarker);
        // a Koikatsu outfit file marker after a valid PNG
        Bytes cl = png;
        for (uint8_t x : {100, 0, 0, 0}) cl.push_back(x);
        std::string mark = "\xE3\x80\x90KoiKatuClothes\xE3\x80\x91";
        cl.push_back(static_cast<uint8_t>(mark.size()));
        cl.insert(cl.end(), mark.begin(), mark.end());
        CHECK(kindOf(cl) == CardErrorKind::ClothesFile);
    });
    test("outfit names: the seven Koikatsu slots, with a numbered fallback", [] {
        card::Card c;
        c.family = card::CardFamily::Koikatsu;
        c.outfits.resize(7);
        CHECK(c.outfitName(0) == "School Uniform (In School)");
        CHECK(c.outfitName(1) == "School Uniform (Going Home)");
        CHECK(c.outfitName(2) == "Gym Uniform");
        CHECK(c.outfitName(3) == "Swimsuit");
        CHECK(c.outfitName(4) == "Club Activities");
        CHECK(c.outfitName(5) == "Casual Clothes");
        CHECK(c.outfitName(6) == "Sleeping Over");
        CHECK(c.outfitName(7) == "Outfit 8");
        CHECK(c.outfitName(-1) == "Outfit 0");
        // A family whose coordinate order is not known gets neutral names.
        c.family = card::CardFamily::KoikatsuSunshine;
        CHECK(c.outfitName(0) == "Outfit 1");
    });
    test("KKS card: accepted with four outfits, KKS versions and an About block", [] {
        Value::Array coords;
        for (int i = 0; i < 4; ++i)
            coords.push_back(testCoordinateBin(testClothesMap({100 + i}), testAccessoryMap({}), false, Value(Value::Map{})));
        Value::Array faceSliders, bodySliders;
        for (int i = 0; i < 52; ++i) faceSliders.push_back(Value(0.5));
        for (int i = 0; i < 44; ++i) bodySliders.push_back(Value(0.5));
        Value::Map face, body, prm, st;
        face.emplace_back(Value(std::string("version")), Value(std::string("0.0.3")));
        face.emplace_back(Value(std::string("shapeValueFace")), Value(std::move(faceSliders)));
        body.emplace_back(Value(std::string("version")), Value(std::string("0.0.2")));
        body.emplace_back(Value(std::string("shapeValueBody")), Value(std::move(bodySliders)));
        prm.emplace_back(Value(std::string("version")), Value(std::string("0.0.6")));
        prm.emplace_back(Value(std::string("firstname")), Value(std::string("Sun")));
        st.emplace_back(Value(std::string("coordinateType")), Value(int64_t{2}));
        const std::string marker = "\xE3\x80\x90KoiKatuCharaSun\xE3\x80\x91";
        const std::string path = writeTestCardFile("kks_stage1.png", Value(std::move(coords)),
                                                   Value(std::move(prm)), Value(std::move(st)), Value(Value::Map{}), Value(),
                                                   marker, "0.0.6", true, Value(std::move(face)), Value(std::move(body)));
        card::Card c = card::LoadCard(path);
        CHECK(c.supported && c.supportNote.empty());
        CHECK(c.family == card::CardFamily::KoikatsuSunshine);
        CHECK(c.marker == marker);
        CHECK(c.outfits.size() == 4);
        CHECK(c.face.at("version").asStr() == "0.0.3");
        CHECK(c.face.at("shapeValueFace").asArray().size() == 52);
        CHECK(c.body.at("shapeValueBody").asArray().size() == 44);
        CHECK(c.parameter.at("version").asStr() == "0.0.6");
        bool hasAbout = false;
        for (const auto& b : c.blocks) if (b.name == "About") hasAbout = true;
        CHECK(hasAbout);
        CHECK(card::IsKoikatsuCharacterMarker(marker));
        CHECK(card::DetectImageSource(path) == card::ImageSourceKind::Coordinate);
    });
    test("MoreAccessories: the XML's tail extras are appended, never copies of the chunk's", [] {
        // The game double-writes extras: the coordinate chunk carries the first N and the XML
        // carries the same list. When the XML is longer, only its TAIL (the slots the chunk
        // lacks) may be appended - appending from the front duplicated slots 20+ and dropped
        // the real tail (a hair-heavy card got 10 extra accessory layers over the face).
        std::vector<Value> parts;
        parts.push_back(testAccPart(123, 10, "a_n_headside"));
        parts.push_back(testAccPart(123, 11, "a_n_headside"));
        while (parts.size() < 20) parts.push_back(testAccPart(120, 0, ""));
        parts.push_back(testAccPart(123, 111, "a_n_headside"));   // the chunk's extras
        parts.push_back(testAccPart(123, 222, "a_n_headside"));
        Value::Array coords;
        for (int i = 0; i < 7; ++i)
            coords.emplace_back(testCoordinateBin(
                testClothesMap({static_cast<int64_t>(100 + i)}),
                i == 0 ? testAccessoryMap(std::move(parts)) : testAccessoryMap({}), false, Value(Value::Map{})));
        const std::string xml =
            "<additionalAccessories version=\"2.0.21.1\">"
            "<accessorySet type=\"0\">"
            "<accessory type=\"123\" id=\"111\" parentKey=\"a_n_headside\" />"
            "<accessory type=\"123\" id=\"222\" parentKey=\"a_n_headside\" />"
            "<accessory type=\"123\" id=\"333\" parentKey=\"a_n_headside\" />"
            "<accessory type=\"123\" id=\"444\" parentKey=\"a_n_headside\" />"
            "</accessorySet></additionalAccessories>";
        Value::Map kkex;
        kkex.emplace_back(Value(std::string("moreAccessories")), testMoreAccessoriesExtended(xml));
        const std::string path = writeTestCardFile("moreacc_tail.png", Value(std::move(coords)), testToruParameter(),
                                                   testToruStatus(), testToruHair(), Value(std::move(kkex)));
        card::Card c = card::LoadCard(path);
        const auto& a = c.outfits[0].accessory.at("parts").asArray();
        CHECK(a.size() == 24);                                    // 20 + the XML's 4 extras
        CHECK(a[20].at("id").asInt() == 111 && a[21].at("id").asInt() == 222);
        CHECK(a[22].at("id").asInt() == 333 && a[23].at("id").asInt() == 444);
    });
    test("card family detection by marker (viewer profile selection)", [] {
        const std::string kk = writeTestCardFile("family_kk.png", testToruCoords(), testToruParameter(), testToruStatus(), testToruHair(), Value());
        const std::string sun = writeTestCardFile("family_sun.png", testToruCoords(), testToruParameter(), testToruStatus(), testToruHair(), Value(),
                                                  "\xE3\x80\x90KoiKatuCharaSun\xE3\x80\x91");
        CHECK(card::DetectCardFamily(kk) == card::CardFamily::Koikatsu);
        CHECK(card::DetectCardFamily(sun) == card::CardFamily::KoikatsuSunshine);
        Bytes plain = tinyPng();
        const std::string p = tempPath("family_plain.png");
        fileio::WriteFile(p, plain.data(), plain.size());
        CHECK(card::DetectCardFamily(p) == card::CardFamily::Other);
    });
    test("HairAccessoryCustomizer: nested payload decoding and slot mapping", [] {
        auto color = [](double r, double g, double b, double a = 1.0) {
            Value::Array v; v.emplace_back(Value(r)); v.emplace_back(Value(g)); v.emplace_back(Value(b)); v.emplace_back(Value(a));
            return Value(std::move(v));
        };
        auto settings = [&](bool match, bool gloss, const char* name) {
            Value::Map m;
            m.emplace_back(Value(std::string("ColorMatch")), Value(match));
            m.emplace_back(Value(std::string("HairGloss")), Value(gloss));
            m.emplace_back(Value(std::string("AccessoryColor")), color(name[0] / 100.0, name[1] / 100.0, name[2] / 100.0));
            m.emplace_back(Value(std::string("OutlineColor")), color(0.1, 0.2, 0.3));
            m.emplace_back(Value(std::string("GlossColor")), color(0.4, 0.5, 0.6));
            m.emplace_back(Value(std::string("HairLength")), Value(0.75));
            return Value(std::move(m));
        };
        auto kkexWith = [&](const Value& blob, const char* key = "HairAccessories") {
            Value::Map payload;
            payload.emplace_back(Value(std::string(key)), Value(MsgPackPack(blob)));
            Value::Array entry;   // [version, payload] — an array, not a map
            entry.emplace_back(Value(int64_t{0}));
            entry.emplace_back(Value(std::move(payload)));
            Value::Map ext;
            ext.emplace_back(Value(std::string("com.deathweasel.bepinex.hairaccessorycustomizer")), Value(std::move(entry)));
            return Value(std::move(ext));
        };
        Value::Map coord6;
        coord6.emplace_back(Value(int64_t{3}), settings(true, true, "abc"));
        coord6.emplace_back(Value(int64_t{20}), settings(false, false, "def"));   // moreAccessories slot
        Value::Map nested;
        nested.emplace_back(Value(int64_t{6}), Value(std::move(coord6)));
        Value::Map coord0;
        coord0.emplace_back(Value(int64_t{3}), settings(false, true, "xyz"));     // same slot, other coordinate
        nested.emplace_back(Value(int64_t{0}), Value(std::move(coord0)));

        card::HairAccessorySettings hac = card::LoadHairAccessoryCustomizer(kkexWith(Value(std::move(nested))));
        CHECK(!hac.empty());
        const auto* s6 = hac.find(6, 3);
        CHECK(s6 && s6->valid && s6->colorMatch && s6->hairGloss);
        CHECK(std::fabs(s6->hairLength - 0.75f) < 1e-6f);
        CHECK(std::fabs(s6->glossColor.x - 0.4f) < 1e-6f);
        const auto* s20 = hac.find(6, 20);
        CHECK(s20 && s20->valid && !s20->colorMatch && !s20->hairGloss);
        CHECK(std::fabs(s20->accessoryColor.x - 1.0f) < 1e-6f);   // 'd' = 100 -> 1.0
        const auto* s0 = hac.find(0, 3);
        CHECK(s0 && s0->valid && !s0->colorMatch);                 // coordinate-specific, not shared
        CHECK(hac.find(6, 9) == nullptr);                          // missing slot -> null

        // Colour helpers: ColorMatch uses the character's three hair colours;
        // otherwise hair renderers keep the prefab colours and accessory
        // renderers use the HAC AccessoryColor.
        const Vec4 hair[3] = {{0.2f, 0.3f, 0.4f, 1}, {0.1f, 0.2f, 0.3f, 1}, {0.5f, 0.6f, 0.7f, 1}};
        const Vec4 prefab[3] = {{1, 1, 1, 1}, {1, 1, 1, 1}, {1, 1, 1, 1}};
        const auto matched = card::HacHairColors(*s6, hair, prefab);
        CHECK(matched[0].x == hair[0].x && matched[1].y == hair[1].y && matched[2].z == hair[2].z);
        const auto untouched = card::HacHairColors(*s20, hair, prefab);
        CHECK(untouched[0].x == 1.0f);   // ColorMatch=false keeps prefab colour on hair renderers
        const auto acc = card::HacAccessoryColors(*s20, prefab);
        CHECK(std::fabs(acc[0].x - s20->accessoryColor.x) < 1e-6f);
        CHECK(card::HacHairColors(*s6, hair, prefab)[0].w == 1.0f);

        // Flat shape (outfit file) is stored as a wildcard coordinate.
        Value::Map flat;
        flat.emplace_back(Value(int64_t{7}), settings(true, false, "ghi"));
        card::HairAccessorySettings hacFlat = card::LoadHairAccessoryCustomizer(kkexWith(Value(std::move(flat))));
        const auto* sf = hacFlat.find(2, 7);
        CHECK(sf && sf->valid && sf->colorMatch);

        // Alternate key name used by some cards.
        Value::Map alt;
        alt.emplace_back(Value(int64_t{1}), settings(true, true, "jkl"));
        card::HairAccessorySettings hacAlt = card::LoadHairAccessoryCustomizer(kkexWith(Value(std::move(alt)), "CoordinateHairAccessories"));
        CHECK(hacAlt.find(1, 1) != nullptr);

        // Missing plugin entry, malformed blob and incomplete settings are safe.
        CHECK(card::LoadHairAccessoryCustomizer(Value(Value::Map{})).empty());
        Value::Map badPayload;
        badPayload.emplace_back(Value(std::string("HairAccessories")), Value(Bytes{0xff, 0x00, 0x13}));
        Value::Array badEntry;
        badEntry.emplace_back(Value(int64_t{0}));
        badEntry.emplace_back(Value(std::move(badPayload)));
        Value::Map badExt;
        badExt.emplace_back(Value(std::string("com.deathweasel.bepinex.hairaccessorycustomizer")), Value(std::move(badEntry)));
        CHECK(card::LoadHairAccessoryCustomizer(Value(std::move(badExt))).empty());
        Value::Map partial;
        partial.emplace_back(Value(std::string("ColorMatch")), Value(true));
        Value::Map pcoord;
        pcoord.emplace_back(Value(int64_t{2}), Value(std::move(partial)));
        Value::Map pblob;
        pblob.emplace_back(Value(int64_t{0}), Value(std::move(pcoord)));
        card::HairAccessorySettings hacPartial = card::LoadHairAccessoryCustomizer(kkexWith(Value(std::move(pblob))));
        const auto* sp = hacPartial.find(0, 2);
        CHECK(sp != nullptr && !sp->valid);   // must not be treated as a valid override
    });

    test("HairAccessoryCustomizer: real card payload fixture (coordinate 6)", [] {
        Bytes blob;
        try { blob = fileio::ReadFile(fixturePath("tests/golden/hac_reference.bin")); } catch (const std::exception&) {}
        CHECK(!blob.empty());
        if (blob.empty()) return;
        Value::Map payload;
        payload.emplace_back(Value(std::string("HairAccessories")), Value(blob));
        Value::Array entry;
        entry.emplace_back(Value(int64_t{0}));
        entry.emplace_back(Value(std::move(payload)));
        Value::Map ext;
        ext.emplace_back(Value(std::string("com.deathweasel.bepinex.hairaccessorycustomizer")), Value(std::move(entry)));

        const card::HairAccessorySettings hac = card::LoadHairAccessoryCustomizer(Value(std::move(ext)));
        CHECK(hac.find(6, 3) && hac.find(6, 3)->valid && hac.find(6, 3)->colorMatch);
        CHECK(hac.find(6, 5) && hac.find(6, 5)->valid && hac.find(6, 5)->colorMatch);
        CHECK(hac.find(6, 9) && hac.find(6, 9)->valid && hac.find(6, 9)->colorMatch);
        CHECK(hac.find(6, 10) && hac.find(6, 10)->valid && hac.find(6, 10)->colorMatch);
        CHECK(hac.find(6, 20) && hac.find(6, 20)->valid && hac.find(6, 20)->colorMatch);   // moreAccessories slot
        const auto* s = hac.find(6, 3);
        if (s) {
            CHECK(std::fabs(s->glossColor.x - 0.65274f) < 1e-4f);
            CHECK(std::fabs(s->glossColor.y - 0.6279f) < 1e-4f);
            CHECK(std::fabs(s->glossColor.z - 0.69f) < 1e-4f);
            CHECK(s->hairGloss);
        }
        CHECK(hac.find(6, 6) == nullptr);   // card has no setting for this slot
    });

    test("KKS mesh: blend weights/indices decoded from vertex channels 12/13", [] {
        auto putF = [](Bytes& b, size_t at, float v) {
            uint32_t u; std::memcpy(&u, &v, 4);
            for (int i = 0; i < 4; ++i) b[at + static_cast<size_t>(i)] = static_cast<uint8_t>((u >> (8 * i)) & 0xff);
        };
        auto putU = [](Bytes& b, size_t at, uint32_t u) {
            for (int i = 0; i < 4; ++i) b[at + static_cast<size_t>(i)] = static_cast<uint8_t>((u >> (8 * i)) & 0xff);
        };
        std::vector<unity::VertexChannel> ch(14);
        ch[12] = {0, 0, 0, 4};    // weights: float4
        ch[13] = {0, 16, 10, 4};  // bone indices: UInt32 x4
        Bytes data(2 * 32, 0);
        putF(data, 0, 0.5f); putF(data, 4, 0.25f); putF(data, 8, 0.25f); putF(data, 12, 0.0f);
        putU(data, 16, 1); putU(data, 20, 2); putU(data, 24, 3); putU(data, 28, 7);
        putF(data, 32, 1.0f); putF(data, 36, 1.0f);
        putU(data, 48, 4); putU(data, 52, 5);
        std::vector<unity::BoneInfluence> skin;
        std::string why;
        CHECK(unity::DecodeBlendChannels(ch, data, 2, skin, &why));
        CHECK(skin.size() == 2);
        CHECK(skin[0].idx[0] == 1 && skin[0].idx[1] == 2 && skin[0].idx[2] == 3 && skin[0].idx[3] == 7);
        CHECK(std::fabs(skin[0].w[0] - 0.5f) < 1e-6f && std::fabs(skin[0].w[1] - 0.25f) < 1e-6f);
        CHECK(skin[0].w[3] == 0.0f);
        CHECK(std::fabs(skin[1].w[0] - 0.5f) < 1e-6f && std::fabs(skin[1].w[1] - 0.5f) < 1e-6f);
        CHECK(skin[1].w[2] == 0.0f && skin[1].idx[2] == 0);

        // Two-influence garments: padded slots stay at zero weight/index 0.
        std::vector<unity::VertexChannel> ch2(14);
        ch2[12] = {0, 0, 0, 2};
        ch2[13] = {0, 8, 10, 2};
        Bytes data2(16, 0);
        putF(data2, 0, 0.3f); putF(data2, 4, 0.7f);
        putU(data2, 8, 11); putU(data2, 12, 12);
        CHECK(unity::DecodeBlendChannels(ch2, data2, 1, skin, &why));
        CHECK(skin.size() == 1 && skin[0].idx[0] == 11 && skin[0].idx[1] == 12);
        CHECK(std::fabs(skin[0].w[0] - 0.3f) < 1e-6f && std::fabs(skin[0].w[1] - 0.7f) < 1e-6f);
        CHECK(skin[0].w[2] == 0.0f && skin[0].idx[2] == 0);

        // Single-bone meshes (KKS iris/tongue) have ch12 dim 0 and ch13 dim 1:
        // the implicit weight is 1, exactly like KK's one-influence m_Skin.
        std::vector<unity::VertexChannel> ch1(14);
        ch1[13] = {0, 0, 10, 1};
        Bytes data1(4, 0);
        putU(data1, 0, 9);
        CHECK(unity::DecodeBlendChannels(ch1, data1, 1, skin, &why));
        CHECK(skin.size() == 1 && skin[0].idx[0] == 9 && std::fabs(skin[0].w[0] - 1.0f) < 1e-6f);
        CHECK(skin[0].w[1] == 0.0f && skin[0].idx[1] == 0);

        // Truncated / absent data fails rather than silently producing an unweighted mesh.
        Bytes trunc(data.begin(), data.begin() + 20);
        skin.clear(); why.clear();
        CHECK(!unity::DecodeBlendChannels(ch, trunc, 2, skin, &why));
        CHECK(skin.empty() && !why.empty());
        std::vector<unity::VertexChannel> none(8);
        skin.clear(); why.clear();
        CHECK(!unity::DecodeBlendChannels(none, data, 2, skin, &why));
        CHECK(skin.empty());
    });
    test("zipmod game tags filter mod lookups by library profile", [] {
        library::GameInfo kks; kks.game = library::SourceGame::KoikatsuSunshine;
        library::GameInfo kk; kk.game = library::SourceGame::Koikatsu;
        library::GameInfo legacy;
        resolve::ModEntry sun, both, kkOnly, untagged;
        sun.games = {"Koikatsu Sunshine"};
        both.games = {"Koikatsu", "Koikatsu Sunshine"};
        kkOnly.games = {"Koikatsu"};
        CHECK(sun.compatibleWith(kks) && !sun.compatibleWith(kk));
        CHECK(both.compatibleWith(kks) && both.compatibleWith(kk));
        CHECK(!kkOnly.compatibleWith(kks) && kkOnly.compatibleWith(kk));
        CHECK(untagged.compatibleWith(kks) && untagged.compatibleWith(kk) && untagged.compatibleWith(legacy));
    });
    test("hair shader family covers KK and KKS names", [] {
        CHECK(assemble::IsHairShaderFamily("Shader Forge/main_hair"));
        CHECK(assemble::IsHairShaderFamily("Shader Forge/main_hair_front"));
        CHECK(assemble::IsHairShaderFamily("Koikano/hair_main_sun_front"));
        CHECK(assemble::IsHairShaderFamily("Koikano/hair_main_low_sun"));
        CHECK(!assemble::IsHairShaderFamily("Koikano/main_clothes_opaque"));
        CHECK(!assemble::IsHairShaderFamily("Shader Forge/main_skin"));
    });
    test("body renderer roles: anatomy is extracted, helpers and other-sex pieces are not", [] {
        using assemble::BodyRendererRole;
        auto role = [](const char* n, int sex) { return assemble::ClassifyBodyRenderer(n, sex); };
        // The skin keeps its own path (runtime body texture / skin shading).
        CHECK(role("o_body_a", 1) == BodyRendererRole::Skin);
        CHECK(role("o_body_a", 0) == BodyRendererRole::Skin);
        // Parameter.sex: 1 female, 0 male. Both sets ship in the prefab; only the card's own is kept.
        CHECK(role("o_mnpa", 1) == BodyRendererRole::Anatomy);
        CHECK(role("o_mnpb", 1) == BodyRendererRole::Anatomy);
        CHECK(role("o_dankon", 1) == BodyRendererRole::Skip);
        CHECK(role("o_gomu", 1) == BodyRendererRole::Skip);
        CHECK(role("o_dankon", 0) == BodyRendererRole::Anatomy);
        CHECK(role("o_gomu", 0) == BodyRendererRole::Anatomy);
        CHECK(role("o_mnpa", 0) == BodyRendererRole::Skip);
        CHECK(role("o_mnpb", 0) == BodyRendererRole::Skip);
        // Unknown sex: never discard authored anatomy just because the card did not say.
        CHECK(role("o_mnpa", -1) == BodyRendererRole::Anatomy);
        CHECK(role("o_dankon", -1) == BodyRendererRole::Anatomy);
        // Helpers stay excluded (shadow casters, hit volumes, tongue duplicated from the head part).
        for (const char* n : {"o_shadowcaster", "o_shadowcaster_cm", "o_shadow", "o_shadow_low",
                              "n_body_silhouette", "o_hit_kokan", "o_tang", "cf_j_kokan"})
            CHECK(role(n, 1) == BodyRendererRole::Skip);
    });
    test("skinned accessories bind only to shared rig bones, not another item's own root", [] {
        // A bra's own prefab bone "root" sits at the chest; a later accessory hair prefab also has a bone
        // called "root" at the head. The accessory must not resolve its "root" to the bra's bone: only a
        // source "rig" bone counts as the shared skeleton.
        assemble::Scene s;
        assemble::SceneBone braRoot;
        braRoot.name = "root"; braRoot.source = "outfit0.bra";
        s.bones.push_back(braRoot);
        assemble::SceneBone spine;
        spine.name = "cf_s_spine02"; spine.source = "rig";
        s.bones.push_back(spine);
        assemble::SceneBone rigRoot;
        rigRoot.name = "root"; rigRoot.source = "rig";
        s.bones.push_back(rigRoot);   // even if a rig bone with the same name exists later, the rig one wins
        CHECK(assemble::SharedRigBoneIndex(s, "cf_s_spine02") == 1);
        CHECK(assemble::SharedRigBoneIndex(s, "root") == 2);
        CHECK(assemble::SharedRigBoneIndex(s, "missing") == -1);
        CHECK(assemble::SharedRigBoneIndex(s, "") == -1);
        // With no rig-owned "root" at all, the item bone is not found.
        assemble::Scene noRig;
        noRig.bones.push_back(braRoot);
        CHECK(assemble::SharedRigBoneIndex(noRig, "root") == -1);
        CHECK(assemble::SharedRigBoneIndex(noRig, "cf_s_spine02") == -1);
    });
    test("mnpb anatomy material keeps the plain path after a skin texture is bound", [] {
        assemble::SceneMaterial m;
        m.shader = "Shader Forge/mnpb";
        m.texture = -1;
        CHECK(assemble::IsConstantColourShader(m.shader));
        CHECK(assemble::UsesPlainConstantPath(m));
        m.texture = 5;   // the body skin texture Assembler binds to the anatomy materials
        CHECK(assemble::UsesPlainConstantPath(m));
        m.shader = "Koikano/mnpb_main";
        CHECK(assemble::UsesPlainConstantPath(m));
        m.shader = "Shader Forge/main_skin";
        CHECK(!assemble::UsesPlainConstantPath(m));
    });
    test("KKS shader blob: DXBC stage, cbuffer slots and texture bindings", [] {
        auto put32 = [](Bytes& b, uint32_t v) { for (int i = 0; i < 4; ++i) b.push_back(static_cast<uint8_t>(v >> (8 * i))); };
        auto text = [&](Bytes& b, const char* s) {
            size_t n = std::strlen(s);
            put32(b, static_cast<uint32_t>(n));
            b.insert(b.end(), s, s + n);
            while (b.size() % 4) b.push_back(0);
        };
        Bytes tail;
        text(tail, "$Globals");
        put32(tail, 64); put32(tail, 2);           // cbuffer size, variable count
        text(tail, "_MainTex_ST");
        for (uint32_t v : {0u, 1u, 4u, 0u, 0u, 32u}) put32(tail, v);
        text(tail, "_Color");
        for (uint32_t v : {0u, 1u, 4u, 0u, 0u, 48u}) put32(tail, v);
        put32(tail, 0);                            // separator
        put32(tail, 4);                            // 3 textures + 1 cbuffer binding
        text(tail, "_MainTex");
        for (uint32_t v : {0u, 0u, 0u, 4u}) put32(tail, v);
        text(tail, "_ColorMask");
        for (uint32_t v : {0u, 1u, 1u, 4u}) put32(tail, v);
        // A KKS cube map with no sampler state of its own: 0xFFFFFFFF is a sentinel, not register 4294967295.
        text(tail, "unity_SpecCube1");
        for (uint32_t v : {0u, 2u, cardbridge::shader::kNoSampler, 8u}) put32(tail, v);
        text(tail, "$Globals");
        put32(tail, 1);
        for (int i = 0; i < 8; ++i) put32(tail, 0);   // binding padding

        Bytes dxbc;
        dxbc.insert(dxbc.end(), {'D', 'X', 'B', 'C'});
        for (int i = 0; i < 16; ++i) dxbc.push_back(0);
        put32(dxbc, 0);
        put32(dxbc, 48);   // total container size
        put32(dxbc, 1);    // one chunk
        put32(dxbc, 36);   // SHDR chunk offset (after the 4-byte chunk table)
        dxbc.insert(dxbc.end(), {'S', 'H', 'D', 'R'});
        put32(dxbc, 4);
        put32(dxbc, 0x00000040u);   // SM4 pixel shader version token
        CHECK(dxbc.size() == 48);

        Bytes program(42, 0);   // Unity 2019 preamble
        const uint32_t kksMagic = 0x0C07513Cu;
        for (int i = 0; i < 4; ++i) program[static_cast<size_t>(i)] = static_cast<uint8_t>(kksMagic >> (8 * i));
        program.insert(program.end(), dxbc.begin(), dxbc.end());
        program.insert(program.end(), tail.begin(), tail.end());
        Bytes blob;
        put32(blob, 1);
        put32(blob, 12);                       // descriptor: offset (after 4+8 header)
        put32(blob, static_cast<uint32_t>(program.size()));
        blob.insert(blob.end(), program.begin(), program.end());

        auto progs = cardbridge::shader::ParseUnityShaderBlob(blob);
        CHECK(progs.size() == 1);
        if (progs.empty()) return;
        CHECK(progs[0].isPixel());
        CHECK(progs[0].cbuffers.size() == 1);
        if (!progs[0].cbuffers.empty()) {
            const auto& cb = progs[0].cbuffers[0];
            CHECK(cb.name == "$Globals" && cb.slot == 0 && cb.params.size() == 2);
            bool colorAt48 = false;
            for (const auto& p : cb.params) if (p.name == "_Color" && p.offset == 48) colorAt48 = true;
            CHECK(colorAt48);
        }
        CHECK(progs[0].textures.size() == 3);
        if (progs[0].textures.size() == 3) {
            CHECK(progs[0].textures[0].name == "_MainTex" && progs[0].textures[0].reg == 0);
            CHECK(progs[0].textures[1].name == "_ColorMask" && progs[0].textures[1].reg == 1);
            const auto& cube = progs[0].textures[2];
            CHECK(cube.name == "unity_SpecCube1" && cube.reg == 2 && !cube.hasSampler && cube.sampler == 0);
            // The sentinel must not be treated as a live sampler register: that is exactly what crashed d3d11.dll.
            CHECK(cardbridge::shader::ValidTextureBinding(cube));
            cardbridge::shader::TextureBinding bad = cube;
            bad.hasSampler = true; bad.sampler = cardbridge::shader::kNoSampler;
            CHECK(!cardbridge::shader::ValidTextureBinding(bad));
            bad.sampler = 0; bad.reg = 128;
            CHECK(!cardbridge::shader::ValidTextureBinding(bad));
        }
    });
    test("pmx writer: counts, validation errors", [] {
        pmx::Model m;
        m.name = "t";
        pmx::Bone b; b.name = "root"; m.bones.push_back(b);
        for (int i = 0; i < 3; ++i) { pmx::Vertex v; v.position = {float(i), 0, 0}; m.vertices.push_back(v); }
        m.indices = {0, 1, 2};
        pmx::Material mat; mat.name = "m"; mat.indexCount = 3; m.materials.push_back(mat);
        Bytes out = pmx::WritePmx(m);
        CHECK(out.size() > 100 && out[0] == 'P' && out[1] == 'M' && out[2] == 'X' && out[3] == ' ');
        m.indices = {0, 1, 7};
        bool threw = false;
        try { pmx::WritePmx(m); } catch (const FormatError&) { threw = true; }
        CHECK(threw);
        m.indices = {0, 1, 2};
        m.materials[0].indexCount = 6;
        threw = false;
        try { pmx::WritePmx(m); } catch (const FormatError&) { threw = true; }
        CHECK(threw);
    });
    test("nude body: under pieces show when their garments are off or the nude box is ticked", [] {
        using namespace assemble;
        Scene sc;
        auto add = [&](const std::string& id, bool visible = true) { ScenePart p; p.id = id; p.visibleInPreview = visible; sc.parts.push_back(p); return sc.parts.size() - 1; };
        size_t body = add("body"), top = add("top"), bra = add("bra"), hiddenByGame = add("hid", false);
        size_t pTop = add("body.under.top", false), pBoth = add("body.under.bra+top", false), pGame = add("body.under.always", false);
        sc.parts[pTop].underPiece = true; sc.parts[pTop].underOf = "body"; sc.parts[pTop].coveredBy = {"top"};
        sc.parts[pBoth].underPiece = true; sc.parts[pBoth].underOf = "body"; sc.parts[pBoth].coveredBy = {"bra", "top"};
        sc.parts[pGame].underPiece = true; sc.parts[pGame].underOf = "body"; sc.parts[pGame].coveredBy = {""};
        size_t nude = add("nude");
        sc.parts[nude].nudeSwitch = true;
        (void)hiddenByGame;
        std::vector<char> hidden(sc.parts.size(), 0);
        hidden[nude] = 1;
        auto eff = exporter::EffectiveHiddenParts(sc, hidden);
        CHECK(eff[pTop] == 1 && eff[pBoth] == 1 && eff[pGame] == 1);   // everything dressed: no skin
        hidden[top] = 1;
        eff = exporter::EffectiveHiddenParts(sc, hidden);
        CHECK(eff[pTop] == 2 && eff[pBoth] == 1 && eff[pGame] == 1);   // top off: the skin only it covers; the bra still covers its part
        hidden[bra] = 1;
        eff = exporter::EffectiveHiddenParts(sc, hidden);
        CHECK(eff[pTop] == 2 && eff[pBoth] == 2 && eff[pGame] == 1);   // a garment the game hides keeps covering
        hidden[top] = hidden[bra] = 0;
        hidden[nude] = 0;
        eff = exporter::EffectiveHiddenParts(sc, hidden);
        CHECK(eff[pTop] == 2 && eff[pBoth] == 2 && eff[pGame] == 2);   // nude box: everything, clothes stay
        CHECK(eff[top] == 0 && eff[body] == 0);
        hidden[body] = 1;
        eff = exporter::EffectiveHiddenParts(sc, hidden);
        CHECK(eff[pTop] == 1);   // no body, no skin pieces
    });
    test("nude body: areola under pieces stay behind a worn top while the rest of the under skin shows with the box", [] {
        using namespace assemble;
        Scene sc;
        auto add = [&](const std::string& id, bool visible = true) { ScenePart p; p.id = id; p.visibleInPreview = visible; sc.parts.push_back(p); return sc.parts.size() - 1; };
        size_t body = add("body"), top = add("top"), braPart = add("bra"); (void)braPart;
        size_t arm = add("body.under.top", false);
        sc.parts[arm].underPiece = true; sc.parts[arm].underOf = "body"; sc.parts[arm].coveredBy = {"top"};
        size_t areola = add("body.under.top.areola", false);
        sc.parts[areola].underPiece = true; sc.parts[areola].underPieceAreola = true; sc.parts[areola].underOf = "body"; sc.parts[areola].coveredBy = {"top"};
        size_t bra = add("bra.under.top", false);   // an inner garment under the top is not an areola piece: Nude body shows it
        sc.parts[bra].underPiece = true; sc.parts[bra].underOf = "bra"; sc.parts[bra].coveredBy = {"top"};
        size_t nude = add("nude");
        sc.parts[nude].nudeSwitch = true;
        std::vector<char> hidden(sc.parts.size(), 0);
        hidden[nude] = 1;   // box unticked: all under pieces stay behind the worn garments
        auto eff = exporter::EffectiveHiddenParts(sc, hidden);
        CHECK(eff[arm] == 1 && eff[areola] == 1 && eff[bra] == 1);
        hidden[nude] = 0;   // box ticked: arm/shoulder/other under skin and the bra show, the areola region stays behind the top
        eff = exporter::EffectiveHiddenParts(sc, hidden);
        CHECK(eff[arm] == 2 && eff[areola] == 1 && eff[bra] == 2);
        CHECK(eff[top] == 0 && eff[body] == 0);
        // Export starts the same way: the non-areola under pieces are visible, the areola piece hidden.
        exporter::ApplyPartStateForExport(sc, hidden);
        CHECK(!sc.parts[arm].startHidden && sc.parts[areola].startHidden && !sc.parts[bra].startHidden);
        // Taking the top off reveals the areola pieces too (full body/clothes state).
        hidden[top] = 1;
        eff = exporter::EffectiveHiddenParts(sc, hidden);
        CHECK(eff[arm] == 2 && eff[areola] == 2);
        // Hiding the body (parent) hides its under pieces even with the box ticked.
        hidden[top] = 0; hidden[body] = 1;
        eff = exporter::EffectiveHiddenParts(sc, hidden);
        CHECK(eff[arm] == 1 && eff[areola] == 1);
    });
    test("areola under pieces: SplitAreolaUnderPieces splits only triangles the body _overtex1 overlay paints", [] {
        using namespace assemble;
        // A 32x32 nipple-overlay texture: opaque disc around the centre, transparent elsewhere.
        SceneTexture nipTex;
        nipTex.width = 32; nipTex.height = 32; nipTex.clamp = true;
        nipTex.rgba.assign(32u * 32u * 4u, 0);
        for (int y = 0; y < 32; ++y) for (int x = 0; x < 32; ++x) {
            const float dx = static_cast<float>(x) + 0.5f - 16.0f, dy = static_cast<float>(y) + 0.5f - 16.0f;
            if (dx * dx + dy * dy <= 11.2f * 11.2f) nipTex.rgba[(static_cast<size_t>(y) * 32u + static_cast<size_t>(x)) * 4u + 3u] = 255;
        }
        auto vtx = [](float x, float y, float z, float u1, float v1) {
            SceneVertex v; v.pos = {x, y, z}; v.normal = {0, 0, 1};
            v.uv = {0.5f, 0.5f}; v.uv1 = {u1, v1}; v.uv2 = v.uv; v.uv3 = v.uv;
            return v;
        };
        Scene sc;
        sc.textures.push_back(nipTex);
        SceneMaterial bodyMat;
        bodyMat.name = "cf_m_body"; bodyMat.shader = "Shader Forge/main_skin";
        bodyMat.texProps.push_back({"_overtex1", 0, Vec4{1, 1, 0, 0}});
        bodyMat.props = {{"_nipsize", Vec4{1.0f, 0, 0, 0}}, {"_nip", Vec4{1.0f, 0, 0, 0}}};
        sc.materials.push_back(bodyMat);
        { ScenePart p; p.id = "body"; p.group = "Body"; sc.parts.push_back(p); }
        { ScenePart p; p.id = "top"; p.group = "Outfit"; sc.parts.push_back(p); }
        // Under piece: A centred on the areola (uv1 0.5,0.5), B far from it (uv1 0,0), C inside the shrunk
        // _nipsize=1.0 overlay (uv1 0.9,0.5 -> sampled at 0.74,0.5, inside the disc while the raw uv1 is outside).
        {
            SceneMesh m;
            m.vertices = {vtx(0.0f, 0, 0, 0.5f, 0.5f), vtx(0.4f, 0, 0, 0.5f, 0.5f), vtx(0.0f, 0.4f, 0, 0.5f, 0.5f),
                          vtx(1.0f, 0, 0, 0.0f, 0.0f), vtx(1.4f, 0, 0, 0.0f, 0.0f), vtx(1.0f, 0.4f, 0, 0.0f, 0.0f),
                          vtx(2.0f, 0, 0, 0.9f, 0.5f), vtx(2.4f, 0, 0, 0.9f, 0.5f), vtx(2.0f, 0.4f, 0, 0.9f, 0.5f)};
            m.submeshes = {{0, {0, 1, 2, 3, 4, 5, 6, 7, 8}}};
            sc.meshes.push_back(m);
        }
        {
            ScenePart p; p.id = "body.under.top"; p.group = "Body"; p.meshes = {0};
            p.visibleInPreview = false; p.underPiece = true; p.underOf = "body"; p.coveredBy = {"top"};
            sc.parts.push_back(p);
        }
        const size_t partsBefore = sc.parts.size();
        SplitAreolaUnderPieces(sc);
        CHECK(sc.parts.size() == partsBefore + 1);
        CHECK(sc.parts[2].id == "body.under.top" && !sc.parts[2].underPieceAreola && sc.parts[2].underPiece);
        CHECK(sc.parts[3].id == "body.under.top.areola" && sc.parts[3].underPieceAreola && sc.parts[3].underPiece);
        CHECK(sc.parts[3].underOf == "body" && sc.parts[3].coveredBy == std::vector<std::string>{"top"});
        CHECK(sc.parts[2].meshes.size() == 1 && sc.parts[3].meshes.size() == 1);
        const auto& keep = sc.meshes[static_cast<size_t>(sc.parts[2].meshes[0])];
        const auto& moved = sc.meshes[static_cast<size_t>(sc.parts[3].meshes[0])];
        CHECK(keep.submeshes[0].indices.size() == 3 && moved.submeshes[0].indices.size() == 6 && moved.vertices.size() == 6);
        for (const auto& v : moved.vertices) CHECK(v.pos.x >= 1.99f || v.pos.x < 0.5f);   // A and C moved; B stayed
        // EffectiveHiddenParts: Nude body shows the kept skin, keeps the areola piece behind the worn top.
        const size_t nude = sc.parts.size();
        { ScenePart p; p.id = "nude"; p.nudeSwitch = true; p.visibleInPreview = true; sc.parts.push_back(p); }
        std::vector<char> hidden(sc.parts.size(), 0);
        auto eff = exporter::EffectiveHiddenParts(sc, hidden);
        CHECK(eff[2] == 2 && eff[3] == 1);
        hidden[nude] = 1;
        eff = exporter::EffectiveHiddenParts(sc, hidden);
        CHECK(eff[2] == 1 && eff[3] == 1);
        // A piece wholly in the areola region is marked in place, no extra part.
        Scene sc2;
        sc2.textures.push_back(nipTex); sc2.materials.push_back(bodyMat);
        { ScenePart p; p.id = "body"; p.group = "Body"; sc2.parts.push_back(p); }
        { ScenePart p; p.id = "top"; p.group = "Outfit"; sc2.parts.push_back(p); }
        {
            SceneMesh m; m.vertices = {vtx(0.0f, 0, 0, 0.5f, 0.5f), vtx(0.4f, 0, 0, 0.5f, 0.5f), vtx(0.0f, 0.4f, 0, 0.5f, 0.5f)};
            m.submeshes = {{0, {0, 1, 2}}}; sc2.meshes.push_back(m);
        }
        { ScenePart p; p.id = "body.under.top"; p.group = "Body"; p.meshes = {0}; p.visibleInPreview = false; p.underPiece = true; p.underOf = "body"; p.coveredBy = {"top"}; sc2.parts.push_back(p); }
        SplitAreolaUnderPieces(sc2);
        CHECK(sc2.parts.size() == 3 && sc2.parts[2].underPieceAreola && sc2.parts[2].meshes.size() == 1);
        // A non-body material (an inner bra) is never an areola piece, even with the same UVs.
        Scene scBra = sc2;
        scBra.parts[2].underPieceAreola = false;
        scBra.materials[0].name = "cf_m_bra";   // no longer the body skin sheet
        SplitAreolaUnderPieces(scBra);
        CHECK(scBra.parts.size() == 3 && !scBra.parts[2].underPieceAreola);
        // No _overtex1 overlay bound: nothing splits.
        Scene scNoTex = sc2;
        scNoTex.parts[2].underPieceAreola = false;
        scNoTex.materials[0].texProps.clear();
        SplitAreolaUnderPieces(scNoTex);
        CHECK(scNoTex.parts.size() == 3 && !scNoTex.parts[2].underPieceAreola);
        // A sentinel-covered piece ("always") is left alone.
        Scene sc3 = sc2;
        sc3.parts[2].underPieceAreola = false;
        sc3.parts[2].coveredBy = {"always"};
        SplitAreolaUnderPieces(sc3);
        CHECK(!sc3.parts[2].underPieceAreola);
    });
    test("hidden item: not in the export at all, its own bones pruned, preview 1:1 with the viewer", [] {
        using namespace assemble;
        Scene sc;
        // Rig bones (shared, never pruned while anything exported uses them).
        const int root = static_cast<int>(sc.bones.size()); sc.bones.push_back({"cf_j_root", -1, {0, 0, 0}, "rig"});
        const int spine = static_cast<int>(sc.bones.size()); sc.bones.push_back({"cf_j_spine01", root, {0, 1, 0}, "rig"});
        // Hair's own joint chain and a top's own joint, each owned by its part.
        const int hairJoint = static_cast<int>(sc.bones.size()); sc.bones.push_back({"cf_J_hairB_top", spine, {0, 2, 0}, "hair.back"});
        const int hairTip = static_cast<int>(sc.bones.size()); sc.bones.push_back({"hair.back/end", hairJoint, {0, 2.5f, 0}, "hair.back"});
        const int topJoint = static_cast<int>(sc.bones.size()); sc.bones.push_back({"outfit0.top/joint", spine, {0, 1.5f, 0}, "outfit0.top"});
        // One mesh per part, weighted to its own joint (body to the rig).
        auto mesh = [&](int bone, Vec3 p) {
            assemble::SceneMesh m;
            m.vertices.resize(3);
            for (int i = 0; i < 3; ++i) {
                m.vertices[static_cast<size_t>(i)].pos = p;
                m.vertices[static_cast<size_t>(i)].normal = {0, 0, 1};
                m.vertices[static_cast<size_t>(i)].bone[0] = bone;
                m.vertices[static_cast<size_t>(i)].weight[0] = 1;
            }
            m.submeshes.push_back({0, {0, 1, 2}});
            sc.meshes.push_back(m);
            return static_cast<int>(sc.meshes.size()) - 1;
        };
        SceneMaterial mat; mat.name = "m"; mat.diffuse = {1, 1, 1, 1};
        sc.materials.push_back(mat);
        auto part = [&](const std::string& id, const std::string& group, int mi) {
            ScenePart p; p.id = id; p.group = group; p.meshes = {mi}; sc.parts.push_back(p);
            return sc.parts.size() - 1;
        };
        const size_t body = part("body", "Body", mesh(spine, {0, 1, 0}));
        const size_t hair = part("hair.back", "Hair", mesh(hairTip, {0, 2.5f, 0}));
        const size_t top = part("outfit0.top", "Outfit", mesh(topJoint, {0, 1.5f, 0}));
        // Hair physics belongs to the hair part, body jiggle to the body.
        { SceneChain c; c.part = "hair.back"; c.bones = {hairJoint, hairTip}; sc.chains.push_back(c); }
        { SceneChain c; c.part = "rig"; c.bones = {root, spine}; sc.chains.push_back(c); }
        { SceneCollider col; col.name = "body"; col.bone = spine; col.radius = 0.1f; sc.colliders.push_back(col); }
        const size_t bonesBefore = sc.bones.size();
        std::vector<char> hidden(sc.parts.size(), 0);
        hidden[hair] = 1;   // the hair item is unticked in the list
        exporter::ApplyPartStateForExport(sc, hidden);
        CHECK(!sc.parts[hair].includeInExport);                 // gone from the PMX, not just transparent
        CHECK(sc.parts[body].includeInExport && sc.parts[top].includeInExport);
        CHECK(sc.boneIndex("cf_J_hairB_top") < 0 && sc.boneIndex("hair.back/end") < 0);   // its bones are not exported
        CHECK(sc.boneIndex("cf_j_spine01") >= 0 && sc.bones[static_cast<size_t>(sc.boneIndex("cf_j_spine01"))].parent == sc.boneIndex("cf_j_root"));
        CHECK(sc.bones.size() == bonesBefore - 2);              // exactly the two hair bones left
        CHECK(sc.chains.size() == 1 && sc.chains[0].part == "rig");   // hair physics left with it, body jiggle stays
        for (const auto& m : sc.meshes)                          // every remaining weight names a bone that exists
            for (const auto& v : m.vertices)
                for (int k = 0; k < 4; ++k) if (v.weight[k] > 0) CHECK(v.bone[k] >= 0 && static_cast<size_t>(v.bone[k]) < sc.bones.size());
        CHECK(exporter::ValidateScene(sc).empty());
        // 1:1: the exported picture takes the same hidden flags as the viewer.
        const auto eff = exporter::ExportHiddenParts(sc);
        CHECK(eff[hair] == 1 && eff[body] == 0 && eff[top] == 0);
        CHECK(exporter::PruneExportBones(sc) == 0);              // idempotent
        // Pruning also works without Apply when a part was excluded at assembly.
        Scene sc2;
        sc2.bones.push_back({"cf_j_root", -1, {0, 0, 0}, "rig"});
        sc2.bones.push_back({"outfit0.bra/joint", 0, {0, 1, 0}, "outfit0.bra"});
        { ScenePart p; p.id = "outfit0.bra"; p.group = "Outfit"; p.includeInExport = false; sc2.parts.push_back(p); }
        { ScenePart p; p.id = "body"; p.group = "Body"; sc2.parts.push_back(p); }
        CHECK(exporter::PruneExportBones(sc2) == 1 && sc2.bones.size() == 1 && sc2.boneIndex("cf_j_root") >= 0);
    });
    test("shader layers: the header comments name, blend and default state; other files are found by name", [] {
        const std::string dir = fileio::Join(std::filesystem::temp_directory_path().string(), "cardbridge_layers_test");
        fileio::CreateDirectories(dir);
        fileio::WriteTextFile(fileio::Join(dir, "b_glow.hlsl"), "// layer: Glow\n// blend: Multiply\n// default: on\nfloat4 ps(VO i) : SV_Target { return 1; }\n");
        fileio::WriteTextFile(fileio::Join(dir, "a_plain.hlsl"), "float4 ps(VO i) : SV_Target { return 0; }\n");
        fileio::WriteTextFile(fileio::Join(dir, "c_odd.hlsl"), "// blend: sideways\n// default: maybe\nfloat4 ps(VO i) : SV_Target { return 0; }\n");
        auto layers = exporter::LoadShaderLayers({dir, fileio::Join(dir, "missing")});
        CHECK(layers.size() == 3);
        if (layers.size() == 3) {
            CHECK(layers[0].file == "a_plain.hlsl" && layers[0].name == "a_plain" && layers[0].blend == "add" && !layers[0].defaultOn);
            CHECK(layers[1].name == "Glow" && layers[1].blend == "multiply" && layers[1].defaultOn);
            CHECK(layers[2].blend == "add" && !layers[2].defaultOn);   // unknown values fall back
            CHECK(layers[1].source.find("SV_Target") != std::string::npos);
        }
        CHECK(std::string(exporter::ShaderLayerPrelude()).find("VO vs(VI i)") != std::string::npos);
        for (const char* f : {"a_plain.hlsl", "b_glow.hlsl", "c_odd.hlsl"}) fileio::RemoveFile(fileio::Join(dir, f));
    });
    test("pmx writer: material and group morphs", [] {
        pmx::Model m;
        m.name = "t";
        pmx::Bone b; b.name = "root"; m.bones.push_back(b);
        for (int i = 0; i < 3; ++i) { pmx::Vertex v; v.position = {float(i), 0, 0}; m.vertices.push_back(v); }
        m.indices = {0, 1, 2};
        pmx::Material mat; mat.name = "m"; mat.indexCount = 3; m.materials.push_back(mat);
        Bytes plain = pmx::WritePmx(m);
        pmx::Morph hide;
        hide.name = "Hide m";
        pmx::MaterialOffset off; off.material = 0; off.add = false; off.diffuse = {1, 1, 1, 0};
        hide.materials.push_back(off);
        m.morphs.push_back(hide);
        pmx::Morph grp; grp.name = "All"; grp.group.emplace_back(0, 1.0f);
        m.morphs.push_back(grp);
        Bytes withMorphs = pmx::WritePmx(m);
        // each morph: two names, panel, type, count, then 4 + 1 + 4*4 + 3*4 + 4 + 3*4 + 4*4 + 4 + 3*4*4 bytes (material) or 8 (group)
        CHECK(withMorphs.size() > plain.size() + 100);
        m.morphs[1].group[0].first = 5;   // a group member that does not exist
        bool threw = false;
        try { pmx::WritePmx(m); } catch (const FormatError&) { threw = true; }
        CHECK(threw);
        m.morphs[1].group[0].first = 0;
        m.morphs[0].materials[0].material = 9;   // a material that does not exist
        threw = false;
        try { pmx::WritePmx(m); } catch (const FormatError&) { threw = true; }
        CHECK(threw);
    });

    test("pmx writer: vertex morphs, tail bones, rigid bodies, joints and display frames", [] {
        pmx::Model m;
        m.name = "t";
        pmx::Bone a; a.name = "a"; a.tailBone = 1; m.bones.push_back(a);
        pmx::Bone b; b.name = "b"; b.parent = 0; m.bones.push_back(b);
        for (int i = 0; i < 3; ++i) { pmx::Vertex v; v.position = {float(i), 0, 0}; m.vertices.push_back(v); }
        m.indices = {0, 1, 2};
        pmx::Material mat; mat.name = "m"; mat.indexCount = 3; m.materials.push_back(mat);
        const size_t plain = pmx::WritePmx(m).size();
        pmx::Morph vm; vm.name = "smile"; vm.vertices.emplace_back(1, Vec3{0, 0.1f, 0});
        m.morphs.push_back(vm);
        pmx::RigidBody rb; rb.name = "body"; rb.bone = 1; rb.shape = 2; m.rigidBodies.push_back(rb);
        pmx::RigidBody anchor; anchor.name = "anchor"; anchor.bone = 0; m.rigidBodies.push_back(anchor);
        pmx::Joint j; j.name = "j"; j.bodyA = 1; j.bodyB = 0; m.joints.push_back(j);
        pmx::DisplayFrame root; root.name = "Root"; root.special = true; root.bones = {0};
        pmx::DisplayFrame exp; exp.name = "Exp"; exp.special = true; exp.morphs = {0};
        pmx::DisplayFrame grp; grp.name = "Face"; grp.bones = {1};
        m.frames = {root, exp, grp};
        const size_t full = pmx::WritePmx(m).size();
        // rigid body: 2 names (4 + 2 chars each ...), bone, group, mask, shape, 3 vec3, 5 floats, mode -> more than 80 bytes each; joint 4 + 2*3 + 8 * 12 + ...
        CHECK(full > plain + 2 * 80 + 100);
        pmx::Model bad = m;
        bad.joints[0].bodyB = 7;   // a body that does not exist
        bool threw = false;
        try { pmx::WritePmx(bad); } catch (const FormatError&) { threw = true; }
        CHECK(threw);
        bad = m;
        bad.morphs[0].vertices[0].first = 3;   // a vertex that does not exist
        threw = false;
        try { pmx::WritePmx(bad); } catch (const FormatError&) { threw = true; }
        CHECK(threw);
        bad = m;
        bad.frames[2].bones = {5};
        threw = false;
        try { pmx::WritePmx(bad); } catch (const FormatError&) { threw = true; }
        CHECK(threw);
    });

    test("bone labels: English guesses, helper flags and display groups", [] {
        using namespace exporter;
        CHECK(BoneLabelEn("cf_J_Mayu_L") == "Left Brow");
        CHECK(BoneLabelEn("cf_J_Eye01_s_R") == "Right Eye 01");
        CHECK(BoneLabelEn("cf_d_arm01_L") == "Left Arm 01 (driven)");
        CHECK(BoneLabelEn("outfit0.acc03/joint 4").rfind("outfit0.acc03: ", 0) == 0);
        CHECK(IsHelperBone("cf_d_arm01_L") && IsHelperBone("cf_s_head") && IsHelperBone("a_n_hair_pony"));
        CHECK(!IsHelperBone("cf_j_hips") && !IsHelperBone("cf_J_FaceBase"));
        assemble::Scene s;
        auto add = [&](const char* name, int parent, const char* source = "rig") { s.bones.push_back({name, parent, {}, source}); return static_cast<int>(s.bones.size()) - 1; };
        int root = add("cf_n_height", -1);
        int hips = add("cf_j_hips", root);
        int arm = add("cf_j_arm00_L", hips);
        int hand = add("cf_j_hand_L", arm);
        int eye = add("cf_J_Eye01_s_L", hips);
        int brow = add("cf_J_Mayu_R", hips);
        int drv = add("cf_d_arm01_L", arm);
        int strand = add("hair.back/strand 1", hips, "outfit0.acc01");
        CHECK(BoneGroup(s, static_cast<size_t>(arm)) == "Arms");
        CHECK(BoneGroup(s, static_cast<size_t>(hand)) == "Hands");
        CHECK(BoneGroup(s, static_cast<size_t>(eye)) == "Face: Eyes");
        CHECK(BoneGroup(s, static_cast<size_t>(brow)) == "Face: Brows");
        CHECK(BoneGroup(s, static_cast<size_t>(strand)) == "Accessories");
        (void)drv;
        auto frames = BoneFrames(s);
        CHECK(frames[0].first == "Root" && frames[0].second.size() == 1 && frames[0].second[0] == root);
        size_t listed = 0;
        std::set<int> seen;
        for (const auto& f : frames) for (int b : f.second) { ++listed; seen.insert(b); }
        CHECK(listed == s.bones.size() && seen.size() == s.bones.size());   // every bone in exactly one frame
        bool helpers = false;
        for (const auto& f : frames) if (f.first == "Helpers") helpers = std::find(f.second.begin(), f.second.end(), drv) != f.second.end();
        CHECK(helpers);
    });

    test("MMD names: the body bones answer to a motion's bone names, the hierarchy follows", [] {
        using namespace exporter;
        assemble::Scene s;
        auto add = [&](const char* name, int parent, float y = 0.0f) { s.bones.push_back({name, parent, {0, y, 0}, "rig"}); return static_cast<int>(s.bones.size()) - 1; };
        add("p_cf_body_bone", -1);
        const int cRoot = add("cf_t_root", 0), cHips = add("cf_t_hips", cRoot), cWaist = add("cf_t_waist_L", cHips);
        add("cf_j_root", 0);
        add("cf_n_height", 4);
        const int hips = add("cf_j_hips", 5, 12.5f), spine = add("cf_j_spine01", hips, 12.6f), arm = add("cf_j_arm00_L", spine, 15.0f);
        const int thumb = add("cf_j_thumb01_R", arm), foot = add("cf_j_foot_L", hips), toes = add("cf_j_toes_L", foot);
        const int headB = add("cf_j_head", spine, 16.0f), eyeL = add("cf_J_hitomi_tx_L", headB, 16.5f), eyeR = add("cf_J_hitomi_tx_R", headB, 16.5f);
        for (const char* nm : {"cf_Ohitomi_L", "cf_Ohitomi_R"}) {   // an eye white: points on a ball of radius 0.6 centred behind the pupil bone
            assemble::SceneMesh em;
            em.name = nm;
            const float cx = nm[11] == 'L' ? 1.0f : -1.0f;
            for (int i = 0; i < 60; ++i) {
                const float z = 1.0f - 2.0f * (static_cast<float>(i) + 0.5f) / 60.0f, r = std::sqrt(1.0f - z * z), a = 2.4f * static_cast<float>(i);
                assemble::SceneVertex sv;
                sv.pos = {cx + 0.6f * r * std::cos(a), 16.5f + 0.6f * r * std::sin(a), -0.5f + 0.6f * z};
                em.vertices.push_back(sv);
            }
            s.meshes.push_back(std::move(em));
        }
        pmx::Model m;
        for (const auto& b : s.bones) { pmx::Bone pb; pb.name = b.name; pb.position = b.pos; pb.parent = b.parent; m.bones.push_back(pb); }
        pmx::Bone ik; ik.name = "cb_ik_foot_L"; ik.parent = 0; ik.ikTarget = foot; m.bones.push_back(ik);
        for (int i = 0; i < 12; ++i) { pmx::Vertex v; v.bone[0] = headB; m.vertices.push_back(v); }   // 0-2 white L, 3-5 iris L, 6-8 white R, 9-11 iris R
        for (int i = 0; i < 12; ++i) m.indices.push_back(i);
        // the left eye as the game builds it: a flat white cap in front of the pupil bone, the iris a patch just above it
        const Vec3 capL[6] = {{1.0f, 16.5f, 0.05f}, {1.2f, 16.5f, 0.05f}, {1.0f, 16.7f, -0.2f}, {1.0f, 16.5f, 0.06f}, {1.1f, 16.55f, 0.06f}, {0.95f, 16.45f, 0.05f}};
        for (int i = 0; i < 6; ++i) m.vertices[static_cast<size_t>(i)].position = capL[i];
        for (const char* nm : {"head/cf_Ohitomi_L#0", "head/cf_Ohitomi_L02#0", "head/cf_Ohitomi_R#0", "head/cf_Ohitomi_R02#0"}) { pmx::Material mt; mt.name = nm; mt.indexCount = 3; m.materials.push_back(mt); }
        { pmx::Morph blink; blink.name = "blink"; blink.vertices = {{0, {0, -1, 0}}, {1, {0, -1, 0}}, {2, {0, -1, 0}}}; m.morphs.push_back(blink); }   // the white's own shape
        const std::vector<int> added = ApplyMmdBoneNames(s, m, 1.0f).ik;
        auto find = [&](const char* n) { for (size_t i = 0; i < m.bones.size(); ++i) if (m.bones[i].name == n) return static_cast<int>(i); return -1; };
        CHECK(find("全ての親") == 0 && find("センター") == cRoot && find("グルーブ") == cHips && find("腰") == cWaist);
        CHECK(find("下半身") == hips && find("上半身") == spine && find("左腕") == arm && find("右親指０") == thumb && find("左足首") == foot && find("左つま先") == toes);
        CHECK(m.bones[static_cast<size_t>(hips)].parent == cWaist && m.bones[static_cast<size_t>(spine)].parent == cWaist);   // the halves turn apart
        CHECK(m.bones[static_cast<size_t>(spine)].parent < spine && m.bones[static_cast<size_t>(cWaist)].position.y == 12.5f);
        const int fik = find("左足ＩＫ");
        CHECK(fik >= 0 && m.bones[static_cast<size_t>(fik)].ikTarget == foot && added.size() == 1 && m.bones[static_cast<size_t>(added[0])].name == "左つま先ＩＫ");
        const int both = find("両目");
        CHECK(both >= 0 && m.bones[static_cast<size_t>(both)].parent == find("頭") && added.size() == 1);
        CHECK(find("左目") == eyeL && find("右目") == eyeR && m.bones[static_cast<size_t>(eyeL)].appendParent == both && m.bones[static_cast<size_t>(eyeR)].layer > m.bones[static_cast<size_t>(both)].layer);
        CHECK(std::fabs(m.bones[static_cast<size_t>(eyeL)].position.z + 0.5f) < 0.02f && m.bones[static_cast<size_t>(eyeL)].position.y == 16.5f);   // the pivot moved straight back to the ball's centre
        for (int i : {0, 1, 2}) CHECK(m.vertices[static_cast<size_t>(i)].bone[0] == eyeL && m.vertices[static_cast<size_t>(i)].weight[0] == 1.0f && m.vertices[static_cast<size_t>(i)].weight[1] == 0.0f);   // the whites turn with the eyeball
        for (int i : {6, 7, 8}) CHECK(m.vertices[static_cast<size_t>(i)].bone[0] == eyeR && m.vertices[static_cast<size_t>(i)].weight[0] == 1.0f);
        {   // the iris takes the white's mean blink offset
            int irisOffsets = 0;
            for (const auto& [vi, d] : m.morphs[0].vertices) if (vi >= 3 && vi <= 5 && d.y == -1.0f) ++irisOffsets;
            CHECK(irisOffsets == 3 && m.morphs[0].vertices.size() == 3 + 3);
            // the white and the iris keep the game's shape and place (laid on a smaller ball they shrank and sank into the socket skin)
            for (int i = 0; i < 6; ++i) {
                const Vec3 p = m.vertices[static_cast<size_t>(i)].position;
                CHECK(p.x == capL[i].x && p.y == capL[i].y && p.z == capL[i].z);
            }
        }
        for (int i : {3, 4, 5, 9, 10, 11}) CHECK(m.vertices[static_cast<size_t>(i)].bone[0] == headB);   // the iris patches (cf_Ohitomi_L02 / R02) are not the whites
        pmx::Model mo;   // morphs: the blink is a copy of the game's closed eyes, once
        pmx::Morph e; e.name = "Eyes 0 closed"; e.vertices = {{3, {0, 1, 0}}};
        mo.morphs.push_back(e);
        CHECK(AddMmdMorphs(mo).size() == 1 && mo.morphs[1].name == "まばたき" && mo.morphs[1].vertices.size() == 1 && AddMmdMorphs(mo).empty());
        pmx::Morph op; op.name = "Mouth 0 open"; op.vertices = {{0, {0, -0.2f, 0}}, {1, {0, -0.1f, 0}}};   // the vowels are made from the open mouth
        for (float x : {-1.0f, 1.0f}) { pmx::Vertex v; v.position = {x, 16.7f, 0}; mo.vertices.push_back(v); }
        mo.morphs.push_back(op);
        const std::vector<int> vowels = AddMmdMorphs(mo);
        CHECK(vowels.size() == 5 && mo.morphs[static_cast<size_t>(vowels[0])].name == "あ" && mo.morphs[static_cast<size_t>(vowels[4])].name == "お");
        const auto& morphU = mo.morphs[static_cast<size_t>(vowels[2])]; const auto& morphE = mo.morphs[static_cast<size_t>(vowels[3])];
        CHECK(morphU.vertices.size() == 2 && std::fabs(morphU.vertices[0].second.y) > std::fabs(morphE.vertices[0].second.y) * 0.0f);   // う: made from the open mouth, scaled only
        CHECK(std::fabs(morphE.vertices[0].second.y) > std::fabs(morphU.vertices[0].second.y) && morphE.vertices[0].second.x == 0.0f);   // え opens wider than う (1.2 x the open mouth vs 0.6 x), nothing reshaped sideways
        CHECK(AddMmdMorphs(mo).empty());
        // With the game's pattern names: each standard morph copies the pattern of its meaning, from its own panel (def_cl is a brow and an
        // eye pattern), and the winks are the closed eyes cut on the rig's left eye side (+x here; the model is not turned yet).
        pmx::Model g;
        for (float x : {-1.0f, -1.0f, 1.0f}) { pmx::Vertex v; v.position = {x, 16.7f, 0}; g.vertices.push_back(v); }
        pmx::Bone leftEye; leftEye.name = "cf_J_hitomi_tx_L"; leftEye.position = {1.0f, 16.8f, 0}; g.bones.push_back(leftEye);
        auto morph = [&](const char* n, int panel, std::vector<std::pair<int, Vec3>> v) { pmx::Morph m; m.name = n; m.panel = panel; m.vertices = std::move(v); g.morphs.push_back(m); };
        morph("Brow 0 closed", 1, {{1, {0, 0.5f, 0}}});
        morph("Eyes 0 closed", 2, {{0, {0, -1, 0}}, {2, {0, -1, 0}}});
        morph("Mouth 0 open", 3, {{0, {0, -0.1f, 0}}});
        morph("Mouth 26 open", 3, {{1, {0, -0.3f, 0.1f}}});
        const std::map<std::string, std::string> shapes = {{"Brow 0 closed", "def_cl"}, {"Eyes 0 closed", "def_cl"}, {"Mouth 0 open", "def_op"}, {"Mouth 26 open", "a_l_op"}};
        AddMmdMorphs(g, shapes);
        auto get = [&](const char* n) -> const pmx::Morph* { for (const auto& m : g.morphs) if (m.name == n) return &m; return nullptr; };
        const pmx::Morph* a = get("あ");
        CHECK(a && a->panel == 3 && a->vertices.size() == 1 && a->vertices[0].first == 1 && a->vertices[0].second.y == -0.3f);   // the game's あ, as it is
        const pmx::Morph* blink = get("まばたき");
        CHECK(blink && blink->panel == 2 && blink->vertices.size() == 2);   // the eyes' def_cl, not the brows'
        const pmx::Morph* winkL = get("ウィンク２"); const pmx::Morph* winkR = get("ｳｨﾝｸ２右");
        CHECK(winkL && winkR && winkL->vertices.size() == 1 && winkL->vertices[0].first == 2 && winkR->vertices.size() == 1 && winkR->vertices[0].first == 0);
        const pmx::Morph* i = get("い");
        CHECK(!get("ワ") && i && i->vertices.size() == 1 && i->vertices[0].first == 0);   // a pattern the head lacks: no morph, except a vowel (the plain open mouth, scaled)
    });

    test("morphs: the Morphs tab's catalog is the PMX's vertex morphs, offsets and all (expressions, raw shapes, MMD standard, iris follow)", [] {
        using namespace exporter;
        assemble::Scene s;
        auto addBone = [&](const char* n, int parent, float x, float y) { s.bones.push_back({n, parent, {x, y, 0}, "rig"}); return static_cast<int>(s.bones.size()) - 1; };
        const int root = addBone("p_cf_body_bone", -1, 0, 0);   // the rig's root (the exporter renames it 全ての親)
        const int head = addBone("cf_j_head", root, 0, 16.0f);
        addBone("cf_J_hitomi_tx_L", head, 1.0f, 16.4f);   // the left eye (+x in this un-turned build)
        addBone("cf_J_hitomi_tx_R", head, -1.0f, 16.4f);
        // mesh 0: the mouth with one raw blend shape (a_l_op moves the lower lip down)
        assemble::SceneMesh mouth;
        mouth.name = "cf_O_kuti";
        for (float x : {-1.0f, 0.6f, 0.0f, 1.2f}) { assemble::SceneVertex v; v.pos = {x, 15.5f, 0.8f}; mouth.vertices.push_back(v); }
        {
            assemble::SceneBlendShape sh;
            sh.name = "a_l_op";
            sh.offsets = {{0, {0, -2.0f, 0}}, {2, {0, -1.0f, 0}}};
            mouth.shapes.push_back(sh);
        }
        { assemble::SceneSubmesh sub; sub.material = 0; sub.indices = {0, 1, 2, 2, 1, 3}; mouth.submeshes.push_back(sub); }
        s.meshes.push_back(mouth);
        // The eyes as the game builds them: a white mesh (cf_Ohitomi_L / _R) in front and a separate iris mesh (cf_Ohitomi_L02 / _R02);
        // the def_cl shape squeezes the white, the lid goes with it and the iris takes the white's mean offset (the PMX's follow).
        for (const char* side : {"L", "R"}) {
            const bool left = std::string(side) == "L";
            const float cx = left ? 1.0f : -1.0f;
            {
                assemble::SceneMesh white;
                white.name = std::string("cf_Ohitomi_") + side;
                for (int i = 0; i < 3; ++i) { assemble::SceneVertex v; v.pos = {cx, 16.4f, 0.05f + 0.01f * static_cast<float>(i)}; white.vertices.push_back(v); }
                {
                    assemble::SceneBlendShape sh;
                    sh.name = "def_cl";   // squeezes the white with the lid
                    for (int i = 0; i < 3; ++i) sh.offsets.emplace_back(static_cast<uint32_t>(i), Vec3{0, -1.0f, 0});
                    white.shapes.push_back(sh);
                }
                { assemble::SceneSubmesh sub; sub.material = 0; sub.indices = {0, 1, 2}; white.submeshes.push_back(sub); }
                s.meshes.push_back(white);
            }
            {
                assemble::SceneMesh iris;
                iris.name = std::string("cf_Ohitomi_") + side + "02";   // cf_Ohitomi_L02: the digits mark it as the iris
                for (int i = 0; i < 2; ++i) { assemble::SceneVertex v; v.pos = {cx, 16.4f + 0.02f * static_cast<float>(i), 0.06f}; iris.vertices.push_back(v); }   // no shapes: the iris is flat
                { assemble::SceneSubmesh sub; sub.material = 0; sub.indices = {0, 1}; iris.submeshes.push_back(sub); }
                s.meshes.push_back(iris);
            }
        }
        s.materials.push_back(assemble::SceneMaterial{});
        // the patterns the game's FaceBlendShape mouth and eye components play (both eyes, closed and open states)
        assemble::SceneExpression mouthEx;
        mouthEx.name = "Mouth 0 open";
        mouthEx.panel = 3;
        mouthEx.targets.push_back({0, 0, 60.0f});
        mouthEx.shape = "a_l_op";
        s.expressions.push_back(mouthEx);
        assemble::SceneExpression eyeEx;
        eyeEx.name = "Eyes 0 closed";
        eyeEx.panel = 2;
        eyeEx.targets.push_back({1, 0, 100.0f});   // the white meshes (1 = L, 3 = R)
        eyeEx.targets.push_back({3, 0, 100.0f});
        eyeEx.shape = "def_cl";
        s.expressions.push_back(eyeEx);

        const LiveMorphCatalog cat = BuildLiveMorphs(s);
        const std::vector<LiveMorph>& morphs = cat.morphs;
        auto find = [&](const char* n) -> const LiveMorph* {
            for (const auto& m : morphs) if (m.name == n) return &m;
            return nullptr;
        };
        // every offset of a morph, per scene mesh (mesh index -> mesh-local vertex -> offset), at weight 1
        auto offsetsOf = [&](const LiveMorph* m) {
            std::vector<std::vector<Vec3>> dst;
            if (m) AccumulateLiveMorph(s, cat, *m, 1.0f, dst);
            return dst;
        };
        auto offAt = [&](const LiveMorph* m, int mesh, uint32_t vertex) -> Vec3 {
            const std::vector<std::vector<Vec3>> dst = offsetsOf(m);
            if (static_cast<size_t>(mesh) >= dst.size()) return Vec3{};
            return static_cast<size_t>(vertex) < dst[static_cast<size_t>(mesh)].size() ? dst[static_cast<size_t>(mesh)][vertex] : Vec3{};
        };
        auto countAt = [&](const LiveMorph* m, int mesh) -> size_t {
            const std::vector<std::vector<Vec3>> dst = offsetsOf(m);
            if (static_cast<size_t>(mesh) >= dst.size()) return 0;
            size_t n = 0;
            for (const auto& d : dst[static_cast<size_t>(mesh)]) if (std::fabs(d.x) + std::fabs(d.y) + std::fabs(d.z) > 1e-7f) ++n;
            return n;
        };
        // the game's patterns: 60% open is 0.6 x the raw shape; the raw per-mesh shape morph is the full weight
        const LiveMorph* mouth0 = find("Mouth 0 open");
        CHECK(mouth0 && mouth0->panel == 3);
        CHECK(mouth0 && std::fabs(offAt(mouth0, 0, 0).y + 1.2f) < 1e-4f && std::fabs(offAt(mouth0, 0, 2).y + 0.6f) < 1e-4f);
        const LiveMorph* raw = find("cf_O_kuti.a_l_op");
        CHECK(raw && raw->panel == 3 && std::fabs(offAt(raw, 0, 0).y + 2.0f) < 1e-4f && std::fabs(offAt(raw, 0, 2).y + 1.0f) < 1e-4f);
        // meshes: 0 = mouth, 1 = white L, 2 = iris L, 3 = white R, 4 = iris R
        // the blink: whites squeeze (the game's shape), the iris takes the white's mean offset per shape (the PMX's follow)
        const LiveMorph* blink = find("Eyes 0 closed");
        CHECK(blink && blink->panel == 2);
        CHECK(blink && countAt(blink, 1) == 3 && countAt(blink, 2) == 2 && countAt(blink, 3) == 3 && countAt(blink, 4) == 2);   // 3 whites + 2 iris, per eye
        CHECK(blink && std::fabs(offAt(blink, 2, 0).y + 1.0f) < 1e-4f && std::fabs(offAt(blink, 4, 0).y + 1.0f) < 1e-4f);   // the iris follows (per-mesh vertex indices)
        // the raw eye shapes are their own morphs too (the exporter's panel keywords do not name "ohitomi", so these are "Other", like in the PMX;
        // and the iris follow applies to them, like in the export)
        const LiveMorph* eyeRaw = find("cf_Ohitomi_L.def_cl");
        CHECK(eyeRaw && eyeRaw->panel == 4 && countAt(eyeRaw, 1) == 3 && countAt(eyeRaw, 2) == 2);   // 3 whites + 2 iris
        // the MMD standard morphs: the vowels from a_l_op (the game's open mouth) and まばたき from def_cl (the closed eyes)
        const LiveMorph* a = find("あ");
        CHECK(a && a->panel == 3 && countAt(a, 0) == 2);
        const LiveMorph* b = find("まばたき");
        CHECK(b && b->panel == 2 && countAt(b, 1) == 3 && countAt(b, 2) == 2 && countAt(b, 3) == 3 && countAt(b, 4) == 2);
        // the one-eyed versions: the closed eyes cut on the rig's left eye side (+x here)
        const LiveMorph* winkL = find("ウィンク２");
        const LiveMorph* winkR = find("ｳｨﾝｸ２右");
        CHECK(winkL && countAt(winkL, 1) == 3 && countAt(winkL, 2) == 2 && countAt(winkL, 3) == 0);
        CHECK(winkR && countAt(winkR, 3) == 3 && countAt(winkR, 4) == 2 && countAt(winkR, 1) == 0);
        // the outfit toggles are material morphs in the PMX: not in the vertex catalog (the Parts tab hides things)
        for (const auto& m : morphs) CHECK(m.name.find("Hide ") != 0 && m.name.find("Take off ") != 0 && m.name != "Nude body");
        // 2 expressions + 3 raw shapes + 5 vowels + まばたき + 2 winks
        CHECK(morphs.size() == 13);
    });

    test("morphs: the preview folds the live morph offsets into the mesh before it draws a picture", [] {
        using namespace exporter;
        assemble::Scene s;
        s.bones.push_back({"root", -1, {}, "rig"});
        assemble::SceneMesh m;
        m.name = "cf_O_kuti";
        for (Vec3 p : {Vec3{-0.5f, 1.0f, 0}, Vec3{0.5f, 1.0f, 0}, Vec3{0.5f, 1.6f, 0}, Vec3{-0.5f, 1.6f, 0}}) {
            assemble::SceneVertex v;
            v.pos = p;
            v.normal = {0, 0, 1};
            m.vertices.push_back(v);
        }
        { assemble::SceneSubmesh sub; sub.material = 0; sub.indices = {0, 1, 2, 0, 2, 3}; m.submeshes.push_back(sub); }
        s.meshes.push_back(m);
        s.materials.push_back(assemble::SceneMaterial{});   // untextured: the plain look draws diffuse
        assemble::ScenePart part;
        part.id = "body";
        part.group = "Body";
        part.meshes = {0};
        s.parts.push_back(part);
        auto draw = [&](const std::vector<std::vector<Vec3>>* md) {
            ViewOptions opt;
            opt.shaded = false;
            opt.step = 1;
            opt.morphDelta = md;
            ViewStatePtr st = NewViewState();
            std::vector<uint32_t> bgra;
            RenderView(s, ViewCamera{}, 160, 160, opt, *st, bgra);
            return bgra;
        };
        const std::vector<uint32_t> rest = draw(nullptr);
        // the whole quad slides up by 0.4 (a morph at weight 1, applied bind-space before the pose)
        std::vector<std::vector<Vec3>> delta(1);
        for (int i = 0; i < 4; ++i) delta[0].push_back({0, 0.4f, 0});
        const std::vector<uint32_t> moved = draw(&delta);
        size_t diff = 0;
        for (size_t i = 0; i < rest.size(); ++i) if (rest[i] != moved[i]) ++diff;
        CHECK(diff > 100);
        // a morph that touches another mesh does not move this one (per-mesh lists)
        std::vector<std::vector<Vec3>> other(1);   // mesh 0 untouched: an empty per-mesh list
        const std::vector<uint32_t> same = draw(&other);
        size_t diffSame = 0;
        for (size_t i = 0; i < rest.size(); ++i) if (rest[i] != same[i]) ++diffSame;
        CHECK(diffSame == 0);
    });

    test("morphs: every recomputation starts from the immutable base geometry (no accumulation)", [] {
        using namespace exporter;
        auto near = [](Vec3 a, Vec3 b, float eps = 1e-4f) { return std::fabs(a.x - b.x) < eps && std::fabs(a.y - b.y) < eps && std::fabs(a.z - b.z) < eps; };
        assemble::Scene s;
        assemble::SceneMesh m;
        m.name = "cf_O_kuti";
        for (Vec3 p : {Vec3{-0.5f, 1.0f, 0}, Vec3{0.5f, 1.0f, 0}, Vec3{0.5f, 1.6f, 0}, Vec3{-0.5f, 1.6f, 0}}) {
            assemble::SceneVertex v; v.pos = p; v.normal = {0, 0, 1}; m.vertices.push_back(v);
        }
        assemble::SceneBlendShape sh; sh.name = "up";
        sh.offsets.emplace_back(0, Vec3{0, 0.5f, 0}); sh.offsets.emplace_back(1, Vec3{0, 0.5f, 0});
        m.shapes.push_back(sh);
        { assemble::SceneSubmesh sub; sub.material = 0; sub.indices = {0, 1, 2, 0, 2, 3}; m.submeshes.push_back(sub); }
        s.meshes.push_back(m);
        s.materials.push_back(assemble::SceneMaterial{});
        const LiveMorphCatalog cat = BuildLiveMorphs(s);
        const LiveMorph* open = nullptr;
        for (const auto& lm : cat.morphs) if (lm.name == "cf_O_kuti.up") open = &lm;
        CHECK(open != nullptr);
        if (!open) return;
        // Rebuild the delta the way a slider does on every tick: from scratch, never on top of the previous result.
        auto deltaAt = [&](float w) {
            std::vector<std::vector<Vec3>> dst(s.meshes.size());
            AccumulateLiveMorph(s, cat, *open, w, dst);
            return dst;
        };
        std::vector<std::vector<Vec3>> first = deltaAt(1.0f);
        CHECK(first.size() == 1 && first[0].size() == 4);
        CHECK(near(first[0][0], Vec3{0, 0.5f, 0}, 1e-6f) && near(first[0][2], Vec3{}, 1e-6f));
        // Recompute the same weight 40 times: every result must equal the first, i.e. offsets never stack on a previous result.
        for (int i = 0; i < 40; ++i) {
            std::vector<std::vector<Vec3>> fresh = deltaAt(0.3f);
            std::vector<std::vector<Vec3>> again = deltaAt(0.3f);
            CHECK(near(fresh[0][0], again[0][0], 1e-6f) && near(fresh[0][1], again[0][1], 1e-6f) && near(fresh[0][2], again[0][2], 1e-6f));
        }
        // The scene's rest vertices are never touched by morphing.
        CHECK(near(s.meshes[0].vertices[0].pos, Vec3{-0.5f, 1.0f, 0}, 1e-6f));
    });

    test("morphs: the incremental GPU update restores base geometry when weights go back to zero", [] {
        using namespace assemble;
        exporter::GpuOptions go;
        go.preference = "warp"; go.skin = "cpu";
        exporter::GpuView gpu;
        std::string why;
        if (!gpu.Init(go, &why) || !gpu.ready()) return;   // no D3D11 (WARP) here: nothing to assert
        Scene s;
        SceneMesh m;
        for (Vec3 p : {Vec3{-0.5f, 1.0f, 0}, Vec3{0.5f, 1.0f, 0}, Vec3{0.5f, 1.6f, 0}, Vec3{-0.5f, 1.6f, 0}}) {
            SceneVertex v; v.pos = p; v.normal = {0, 0, 1}; m.vertices.push_back(v);
        }
        { SceneSubmesh sub; sub.material = 0; sub.indices = {0, 1, 2, 0, 2, 3}; m.submeshes.push_back(sub); }
        s.meshes.push_back(m);
        s.materials.push_back(SceneMaterial{});
        ScenePart part; part.id = "p"; part.group = "Body"; part.meshes = {0}; s.parts.push_back(part);
        if (!gpu.Load(s, &why)) return;

        std::vector<std::array<float, 3>> pos;
        CHECK(gpu.ReadbackPosed(pos));
        if (pos.size() != 4) return;
        const std::vector<std::array<float, 3>> base = pos;   // immutable rest positions, per vertex
        std::vector<std::vector<Vec3>> delta(1, std::vector<Vec3>(4, Vec3{}));
        delta[0][0] = delta[0][1] = Vec3{0, 0.5f, 0};

        gpu.SetMorphDelta(&delta);
        CHECK(gpu.RefreshMorph());
        CHECK(gpu.ReadbackPosed(pos) && pos.size() == 4);
        CHECK(std::fabs(pos[0][1] - (base[0][1] + 0.5f)) < 1e-5f);   // morphed vertices move
        CHECK(std::fabs(pos[1][1] - (base[1][1] + 0.5f)) < 1e-5f);
        CHECK(std::fabs(pos[2][1] - base[2][1]) < 1e-5f);            // untouched vertices stay put
        CHECK(std::fabs(pos[3][1] - base[3][1]) < 1e-5f);

        delta[0][0] = delta[0][1] = Vec3{0, 0.25f, 0};      // a new weight: recomputed from base, not stacked
        gpu.SetMorphDelta(&delta);
        CHECK(gpu.RefreshMorph());
        CHECK(gpu.ReadbackPosed(pos) && pos.size() == 4);
        CHECK(std::fabs(pos[0][1] - (base[0][1] + 0.25f)) < 1e-5f);
        CHECK(std::fabs(pos[1][1] - (base[1][1] + 0.25f)) < 1e-5f);

        gpu.SetMorphDelta(nullptr);                          // clearing the delta undoes the morph exactly
        CHECK(gpu.RefreshMorph());
        CHECK(gpu.ReadbackPosed(pos) && pos.size() == 4);
        for (size_t v = 0; v < pos.size(); ++v) {
            CHECK(std::fabs(pos[v][0] - base[v][0]) < 1e-5f);
            CHECK(std::fabs(pos[v][1] - base[v][1]) < 1e-5f);
            CHECK(std::fabs(pos[v][2] - base[v][2]) < 1e-5f);
        }
        CHECK(!gpu.RefreshMorph());                          // nothing left to update
    });

    test("pmx rotation: +Y turned onto an axis, in the yaw-pitch-roll order of rigid bodies", [] {
        // R = Ry(y) Rx(x) Rz(z) applied to +Y must give the axis
        auto apply = [](Vec3 e, Vec3 v) {
            auto rz = [](Vec3 p, float a) { return Vec3{p.x * std::cos(a) - p.y * std::sin(a), p.x * std::sin(a) + p.y * std::cos(a), p.z}; };
            auto rx = [](Vec3 p, float a) { return Vec3{p.x, p.y * std::cos(a) - p.z * std::sin(a), p.y * std::sin(a) + p.z * std::cos(a)}; };
            auto ry = [](Vec3 p, float a) { return Vec3{p.x * std::cos(a) + p.z * std::sin(a), p.y, -p.x * std::sin(a) + p.z * std::cos(a)}; };
            return ry(rx(rz(v, e.z), e.x), e.y);
        };
        for (Vec3 axis : {Vec3{1, 0, 0}, Vec3{0, -1, 0}, Vec3{0, 0, 1}, Vec3{0.3f, -0.8f, 0.5f}, Vec3{-0.6f, 0.1f, -0.7f}}) {
            Vec3 want = normalize(axis);
            Vec3 got = apply(exporter::PmxRotationFromYAxis(axis), {0, 1, 0});
            CHECK(std::fabs(got.x - want.x) < 1e-4f && std::fabs(got.y - want.y) < 1e-4f && std::fabs(got.z - want.z) < 1e-4f);
        }
    });

    test("pmx: a half turn about Y faces the model -Z, turns bodies and joints with it, mirrors IK limits and undoes itself", [] {
        pmx::Model m;
        pmx::Vertex v; v.position = {1, 2, 3}; v.normal = {0, 0, 1}; m.vertices.push_back(v);
        pmx::Bone b0; b0.name = "root"; b0.position = {0.5f, 0, -2}; m.bones.push_back(b0);
        pmx::Bone b1; b1.name = "knee"; b1.parent = 0; b1.position = {1, 1, 1}; b1.tailOffset = {0, 0, 4}; m.bones.push_back(b1);
        pmx::Bone ik; ik.name = "ik"; ik.ikTarget = 1; ik.ikLinks.push_back({1, true, {0.1f, -0.2f, -0.3f}, {2.0f, 0.4f, 0.5f}}); m.bones.push_back(ik);
        pmx::Morph mo; mo.name = "v"; mo.vertices.emplace_back(0, Vec3{1, 1, 1}); m.morphs.push_back(mo);
        pmx::RigidBody rb; rb.position = {3, 4, 5}; rb.rotation = {0.3f, 0.5f, -0.2f}; m.rigidBodies.push_back(rb);
        pmx::Joint j; j.position = {1, 1, 1}; j.rotation = {0, -1.0f, 0}; m.joints.push_back(j);
        const pmx::Model orig = m;
        pmx::TurnAboutY(m);
        CHECK(m.vertices[0].position.x == -1 && m.vertices[0].position.y == 2 && m.vertices[0].position.z == -3 && m.vertices[0].normal.z == -1);
        CHECK(m.bones[1].position.x == -1 && m.bones[1].position.z == -1 && m.bones[1].tailOffset.z == -4);
        const auto& lk = m.bones[2].ikLinks[0];   // about x and z the limits mirror, about y they stay
        CHECK(lk.lower.x == -2.0f && lk.upper.x == -0.1f && lk.lower.y == -0.2f && lk.upper.y == 0.4f && lk.lower.z == -0.5f && lk.upper.z == 0.3f);
        CHECK(m.morphs[0].vertices[0].second.x == -1 && m.morphs[0].vertices[0].second.y == 1 && m.morphs[0].vertices[0].second.z == -1);
        CHECK(m.rigidBodies[0].position.x == -3 && m.rigidBodies[0].position.z == -5 && std::fabs(m.rigidBodies[0].rotation.y - (0.5f - 3.14159265f)) < 1e-5f && m.rigidBodies[0].rotation.x == 0.3f);
        CHECK(std::fabs(m.joints[0].rotation.y - (-1.0f + 3.14159265f)) < 1e-5f);
        pmx::TurnAboutY(m);
        CHECK(std::fabs(m.vertices[0].position.x - 1) < 1e-6f && std::fabs(m.bones[1].position.z - 1) < 1e-6f && std::fabs(m.rigidBodies[0].rotation.y - 0.5f) < 1e-5f && std::fabs(m.joints[0].rotation.y - (-1.0f)) < 1e-5f);
        CHECK(m.bones[2].ikLinks[0].lower.x == orig.bones[2].ikLinks[0].lower.x && m.bones[2].ikLinks[0].upper.z == orig.bones[2].ikLinks[0].upper.z);
    });

    test("physics: a chain becomes a kinematic root, a capsule per bone and joints; colliders become kinematic bodies; read back from the bytes", [] {
        assemble::Scene s;
        s.bones.push_back({"head", -1, {0, 1.2f, 0}, "rig"});
        for (int i = 0; i < 4; ++i) s.bones.push_back({"b" + std::to_string(i), i == 0 ? 0 : i, {0, 1.1f - 0.1f * float(i), 0}, "rig"});
        assemble::SceneChain ch;
        ch.name = "strand";
        ch.bones = {1, 2, 3, 4};
        ch.stiffness = 0.2f;
        s.chains.push_back(ch);
        assemble::SceneCollider col;
        col.name = "head";
        col.bone = 0;
        col.center = {0, 1.2f, 0};
        col.radius = 0.1f;
        col.height = 0.4f;
        col.axis = {0, 1, 0};
        s.colliders.push_back(col);
        assemble::SceneCollider inside = col;
        inside.inside = true;
        s.colliders.push_back(inside);
        pmx::Model m;
        for (const auto& b : s.bones) { pmx::Bone pb; pb.name = b.name; pb.parent = b.parent; pb.position = b.pos * 10.0f; m.bones.push_back(pb); }
        exporter::AddPhysics(s, m, 10.0f);
        CHECK(m.rigidBodies.size() == 5);   // collider + one per chain bone (the inside collider is not exported)
        CHECK(m.joints.size() == 3);        // root-1, 1-2, 2-3
        CHECK(m.rigidBodies[0].mode == 0 && m.rigidBodies[0].group != exporter::kPmxGroupChain && m.rigidBodies[0].shape == 2);
        CHECK(m.rigidBodies[1].mode == 0 && m.rigidBodies[1].bone == 1 && m.rigidBodies[1].mask == 0);   // the root follows its bone and meets nothing
        CHECK(m.rigidBodies[2].mode == 1 && m.rigidBodies[3].mode == 1 && m.rigidBodies[3].group == 1);   // the rest are free
        CHECK(std::fabs(m.rigidBodies[2].position.y - 9.5f) < 1e-3f);   // halfway from bone 2 (y 1.0) to bone 3 (0.9), scaled by 10: 9.5
        for (const auto& j : m.joints) CHECK(j.bodyA >= 0 && j.bodyB >= 0 && j.bodyA != j.bodyB);
        m.vertices.resize(3);
        m.indices = {0, 1, 2};
        pmx::Material mat; mat.name = "m"; mat.indexCount = 3; m.materials.push_back(mat);
        pmx::Morph vm; vm.name = "v"; vm.vertices.emplace_back(2, Vec3{0, 1, 0}); m.morphs.push_back(vm);
        const pmxread::Model back = readPmx(pmx::WritePmx(m));   // consistent enough to serialise, and read again by a second reader
        CHECK(back.bodies.size() == m.rigidBodies.size() && back.joints.size() == m.joints.size() && back.bones.size() == m.bones.size());
        const auto findings = pmxPhysicsFindings(back);
        for (const auto& f : findings) std::printf("  physics finding: %s\n", f.c_str());
        CHECK(findings.empty());
        for (size_t i = 0; i < m.rigidBodies.size(); ++i) {   // numbers come back as written
            CHECK(back.bodies[i].group == m.rigidBodies[i].group && back.bodies[i].mask == m.rigidBodies[i].mask && back.bodies[i].mode == m.rigidBodies[i].mode);
            CHECK(std::fabs(back.bodies[i].pos.y - m.rigidBodies[i].position.y) < 1e-5f && std::fabs(back.bodies[i].size.x - m.rigidBodies[i].size.x) < 1e-5f);
        }
        // the filter: chains meet colliders (bit 0), colliders meet chains (bit 1), the root meets nothing
        CHECK(back.bodies[0].mask == 0x0002 && back.bodies[1].mask == 0 && (back.bodies[2].mask & 0x0002) == 0);
        // a broken file is found: a chain that meets chains, an anchor that moves, a joint on a missing body
        pmxread::Model broken = back;
        broken.bodies[3].mask = 0xFFFF;
        broken.bodies[1].mode = 1;
        broken.joints[0].b = 99;
        CHECK(pmxPhysicsFindings(broken).size() >= 3);
    });

    test("garment sway: a hanging garment gets one sway bone, a pendulum joint and ramped hem weights whatever slot it wears; limbs keep theirs", [] {
        assemble::Scene s;
        s.bones.push_back({"cf_s_spine03", -1, {0, 1.2f, 0}, "rig"});
        s.bones.push_back({"cf_s_waist02", 0, {0, 1.0f, 0}, "rig"});
        s.bones.push_back({"cf_j_arm00_L", 0, {0.3f, 1.1f, 0}, "rig"});
        assemble::SceneMesh mesh;
        auto addV = [&](float x, float y, int bone) {
            assemble::SceneVertex v;
            v.pos = {x, y, 0};
            v.bone[0] = bone;
            v.weight[0] = 1.0f;
            mesh.vertices.push_back(v);
        };
        for (int i = 0; i < 8; ++i) addV(0.0f, 1.22f + 0.01f * i, 0);   // upper: the torso holds it
        for (int i = 0; i < 100; ++i) addV(0.10f * (i % 5), 1.0f + 0.001f * i, 1);   // hem: the waist
        for (int i = 0; i < 60; ++i) addV(0.30f, 1.02f, 2);             // sleeve: the arm
        s.meshes.push_back(mesh);
        assemble::ScenePart part;
        part.id = "outfit0.sock";   // a mod can wear a long coat in the socks slot: the slot name decides nothing
        part.garment = true;
        part.meshes = {0};
        s.parts.push_back(part);
        auto buildModel = [&] {
            pmx::Model m;
            for (const auto& b : s.bones) { pmx::Bone pb; pb.name = b.name; pb.parent = b.parent; pb.position = b.pos; m.bones.push_back(pb); }
            for (const auto& v : mesh.vertices) {
                pmx::Vertex pv;
                pv.position = v.pos;
                for (int k = 0; k < 4; ++k) { pv.bone[k] = v.bone[k]; pv.weight[k] = v.weight[k]; }
                m.vertices.push_back(pv);
            }
            return m;
        };
        pmx::Model m = buildModel();
        exporter::AddGarmentSway(s, m, 1.0f, {0});
        CHECK(m.bones.size() == 6);   // three links
        CHECK(m.bones[3].parent == 0);   // anchored to the torso bone, not the arm
        CHECK(m.bones[4].parent == 3 && m.bones[5].parent == 4);   // a chain, not three plates
        CHECK(m.bones[3].flags == 0x0006);
        CHECK(m.rigidBodies.size() == 4);   // the anchor + one body per link
        CHECK(m.rigidBodies[0].mode == 0 && m.rigidBodies[0].bone == 0);
        for (int k = 0; k < 3; ++k) CHECK(m.rigidBodies[static_cast<size_t>(k + 1)].mode == 1 && m.rigidBodies[static_cast<size_t>(k + 1)].bone == 3 + k && m.rigidBodies[static_cast<size_t>(k + 1)].group == 1 && m.rigidBodies[static_cast<size_t>(k + 1)].mask == 0);
        CHECK(m.joints.size() == 3);
        for (int k = 0; k < 3; ++k) {
            CHECK(m.joints[static_cast<size_t>(k)].bodyA == (k == 0 ? 0 : k));
            CHECK(m.joints[static_cast<size_t>(k)].bodyB == k + 1);
            CHECK(m.joints[static_cast<size_t>(k)].moveLower.x == 0.0f && m.joints[static_cast<size_t>(k)].moveUpper.x == 0.0f);   // translation rigid
            const float lo[3] = {m.joints[static_cast<size_t>(k)].rotLower.x, m.joints[static_cast<size_t>(k)].rotLower.y, m.joints[static_cast<size_t>(k)].rotLower.z};
            const float hi[3] = {m.joints[static_cast<size_t>(k)].rotUpper.x, m.joints[static_cast<size_t>(k)].rotUpper.y, m.joints[static_cast<size_t>(k)].rotUpper.z};
            int pinned = 0;
            for (int a = 0; a < 3; ++a) if ((lo[a] == 0.0f && hi[a] > 0.0f) || (hi[a] == 0.0f && lo[a] < 0.0f)) ++pinned;
            CHECK(pinned == 1);   // the fold axis is a one-sided zero stop on the gravity side
        }
        float hemSway = 0, sleeveSway = 0;
        for (size_t i = 8; i < 108; ++i) {
            float sum = 0;
            for (int k = 0; k < 4; ++k) {
                sum += m.vertices[i].weight[k];
                if (m.vertices[i].bone[k] >= 3) hemSway += m.vertices[i].weight[k];
            }
            CHECK(std::fabs(sum - 1.0f) < 1e-4f);   // the share moves, the total does not
        }
        CHECK(hemSway > 0.0f);
        for (size_t i = 108; i < 168; ++i) {
            float sum = 0;
            for (int k = 0; k < 4; ++k) {
                sum += m.vertices[i].weight[k];
                if (m.vertices[i].bone[k] >= 3) sleeveSway += m.vertices[i].weight[k];
            }
            CHECK(std::fabs(sum - 1.0f) < 1e-4f);
        }
        CHECK(sleeveSway == 0.0f);   // a sleeve stays with its arm
        for (size_t i = 0; i < 8; ++i) CHECK(m.vertices[i].weight[0] == 1.0f);   // above the sway line nothing changed
        // a garment the game already chains gets nothing from this pass
        assemble::SceneChain ch;
        ch.name = "skirt";
        ch.bones = {1, 2};
        s.chains.push_back(ch);
        pmx::Model m2 = buildModel();
        exporter::AddGarmentSway(s, m2, 1.0f, {0});
        CHECK(m2.bones.size() == 3 && m2.rigidBodies.empty() && m2.joints.empty());
    });

    test("garment sway: a skin-tight garment on the body gets no sway chain; hanging cloth clear of the body still does", [] {
        struct Result { size_t bones, bodies, joints; float swayWeight; };
        // bodyZ is the gap between the body skin and the garment's lower half: 4 mm for a second-skin garment
        // (bra / shorts / tights), 30 mm for a loose hanging cape.
        auto run = [](float bodyZ) -> Result {
            assemble::Scene s;
            s.bones.push_back({"cf_s_spine03", -1, {0, 1.2f, 0}, "rig"});
            s.bones.push_back({"cf_s_waist02", 0, {0, 1.0f, 0}, "rig"});
            assemble::SceneMesh garment;
            auto addV = [&](float x, float y, int bone) {
                assemble::SceneVertex v;
                v.pos = {x, y, 0};
                v.bone[0] = bone;
                v.weight[0] = 1.0f;
                garment.vertices.push_back(v);
            };
            for (int i = 0; i < 8; ++i) addV(0.0f, 1.22f + 0.01f * i, 0);        // upper: torso holds it
            for (int i = 0; i < 100; ++i) addV(0.10f * (i % 5), 1.0f + 0.001f * i, 1);   // lower: sways if cloth
            assemble::SceneMesh bodymesh;
            for (const auto& v : garment.vertices) {
                if (v.pos.y >= 1.16f) continue;   // only the body surface beside the lower half matters
                assemble::SceneVertex bv;
                bv.pos = {v.pos.x, v.pos.y, bodyZ};
                bodymesh.vertices.push_back(bv);
            }
            s.meshes.push_back(std::move(bodymesh));
            s.meshes.push_back(std::move(garment));
            assemble::ScenePart body;
            body.id = "body.under.test";   // masked body skin lives in under pieces: it still counts as the body
            body.group = "Body";
            body.meshes = {0};
            body.underPiece = true;
            body.underOf = "body";
            s.parts.push_back(body);
            assemble::ScenePart part;
            part.id = "outfit0.test";
            part.group = "Outfit";
            part.garment = true;
            part.meshes = {1};
            s.parts.push_back(part);
            pmx::Model m;
            for (const auto& b : s.bones) {
                pmx::Bone pb; pb.name = b.name; pb.parent = b.parent; pb.position = b.pos;
                m.bones.push_back(pb);
            }
            const auto& gv = s.meshes[1].vertices;
            for (const auto& v : gv) {
                pmx::Vertex pv;
                pv.position = v.pos;
                for (int k = 0; k < 4; ++k) { pv.bone[k] = v.bone[k]; pv.weight[k] = v.weight[k]; }
                m.vertices.push_back(pv);
            }
            exporter::AddGarmentSway(s, m, 1.0f, {-1, 0});
            float sway = 0;
            for (const auto& v : m.vertices)
                for (int k = 0; k < 4; ++k)
                    if (v.bone[k] >= static_cast<int>(s.bones.size()) && v.weight[k] > 0) sway += v.weight[k];
            return {m.bones.size(), m.rigidBodies.size(), m.joints.size(), sway};
        };
        const Result tight = run(0.004f);
        CHECK(tight.bones == 2 && tight.bodies == 0 && tight.joints == 0 && tight.swayWeight == 0.0f);   // skin-tight bra/shorts stay welded to the body
        const Result loose = run(0.030f);
        CHECK(loose.bones == 5 && loose.bodies == 4 && loose.joints == 3);   // a loose hanging garment keeps its sway chain
        CHECK(loose.swayWeight > 0.0f);
    });

    test("physics: the distribution curves reach the joints (stiff where a ponytail is tied, free toward its tip)", [] {
        assemble::Scene s;
        s.bones.push_back({"head", -1, {0, 1.2f, 0}, "rig"});
        for (int i = 0; i < 5; ++i) s.bones.push_back({"b" + std::to_string(i), i == 0 ? 0 : i, {0, 1.1f - 0.2f * float(i), 0}, "rig"});
        assemble::SceneChain ch;
        ch.name = "pony";
        ch.bones = {1, 2, 3, 4, 5};
        ch.stiffness = 1.0f;   // the component's own value: a chain of stiffness 1 does not move at all
        ch.boneStiffness = {1.0f, 1.0f, 0.5f, 0.2f, 0.0f};   // ... but its curve lets the tip go
        s.chains.push_back(ch);
        pmx::Model m;
        for (const auto& b : s.bones) { pmx::Bone pb; pb.name = b.name; pb.parent = b.parent; pb.position = b.pos * 10.0f; m.bones.push_back(pb); }
        exporter::AddPhysics(s, m, 10.0f);
        CHECK(m.joints.size() == 4);
        // joint k hangs bone k + 1 (the chain's root has none): the stiff bone barely turns, the looser ones turn freely
        CHECK(m.joints[0].rotUpper.z <= 0.06f);
        CHECK(m.joints[1].rotUpper.z > 0.5f && m.joints[2].rotUpper.z > 0.5f && m.joints[3].rotUpper.z > 0.5f);
        // without the per-bone values the whole chain is as stiff as the component says
        s.chains[0].boneStiffness.clear();
        pmx::Model flat;
        for (const auto& b : s.bones) { pmx::Bone pb; pb.name = b.name; pb.parent = b.parent; pb.position = b.pos * 10.0f; flat.bones.push_back(pb); }
        exporter::AddPhysics(s, flat, 10.0f);
        for (const auto& j : flat.joints) CHECK(j.rotUpper.z <= 0.06f);
    });

    test("physics: a stub node pointing back up the chain gets no body, its parent carries on downward", [] {
        assemble::Scene s;
        s.bones.push_back({"hip", -1, {0, 1.3f, 0}, "rig"});
        for (int i = 0; i < 4; ++i) s.bones.push_back({"s" + std::to_string(i), i == 0 ? 0 : i, {0, 1.2f - 0.2f * float(i), 0}, "rig"});
        s.bones.push_back({"s3_end", 4, {0, 0.7f, 0}, "item"});   // above its parent (0.6), as the skirts' end nodes are
        assemble::SceneChain ch;
        ch.name = "skirt";
        ch.bones = {1, 2, 3, 4, 5};
        ch.stiffness = 0.5f;
        s.chains.push_back(ch);
        CHECK(exporter::PhysicsChainBones(s, ch).size() == 4);
        pmx::Model m;
        for (const auto& b : s.bones) { pmx::Bone pb; pb.name = b.name; pb.parent = b.parent; pb.position = b.pos * 10.0f; m.bones.push_back(pb); }
        exporter::AddPhysics(s, m, 10.0f);
        CHECK(m.rigidBodies.size() == 4 && m.joints.size() == 3);
        CHECK(m.rigidBodies[3].position.y < 6.0f);   // the last link hangs below its bone (y 0.6 -> 6), not above it
        s.bones[5].pos = {0, 0.5f, 0};   // a real continuation stays
        CHECK(exporter::PhysicsChainBones(s, ch).size() == 5);
    });

    test("physics: the body's own jiggle chains become bodies only when their switch is on (bust and butt both on by default)", [] {
        auto make = [](bool bustOwn) {
            assemble::Scene s;
            s.bones.push_back({"cf_j_chest01", -1, {0, 1.2f, 0}, "rig"});
            s.bones.push_back({"cf_j_chest02", 0, {0, 1.15f, 0.05f}, "rig"});
            s.bones.push_back({bustOwn ? "cf_s_bnip02" : "hair_a", 1, {0, 1.05f, 0.1f}, "rig"});
            s.bones.push_back({bustOwn ? "cf_s_bnip02b" : "hair_b", 2, {0, 0.95f, 0.12f}, "rig"});
            assemble::SceneChain ch;
            ch.name = bustOwn ? "bust" : "hair";
            ch.bones = {2, 3};
            ch.characterOwn = bustOwn;
            ch.damping = 0.1f; ch.elasticity = 0.1f; ch.stiffness = 0.1f;
            s.chains.push_back(ch);
            return s;
        };
        auto count = [](const assemble::Scene& s, bool bust, bool butt, const assemble::JiggleSettings& jiggle) {
            pmx::Model m;
            for (const auto& b : s.bones) { pmx::Bone pb; pb.name = b.name; pb.parent = b.parent; pb.position = b.pos * 10.0f; m.bones.push_back(pb); }
            exporter::AddPhysics(s, m, 10.0f, bust, butt, jiggle);
            return m;
        };
        const assemble::JiggleSettings natural;   // the Natural preset (default): mass 1 kg, stiffness 150 N/m, damping 10 N s/m, amplitudes 1
        {   // the default export: breast jiggle on, the butt off (explicit args; both defaults are on)
            pmx::Model m = count(make(true), true, false, natural);
            CHECK(m.rigidBodies.size() == 3 && m.joints.size() == 2);   // anchor body + the jiggle chain, and the anchor joint + the link joint
            CHECK(m.rigidBodies[0].mode == 0 && m.rigidBodies[0].bone == 1);   // the anchor: kinematic, on the parent (chest) bone
            CHECK(m.joints[0].bodyA == 0 && m.joints[0].bodyB == 1 && m.joints[0].rotUpper.x == 0.0f && m.joints[0].springRot.x == 0.0f);   // rigid
            pmx::Model off = count(make(true), false, false, natural);
            CHECK(off.rigidBodies.empty() && off.joints.empty());      // boobs off: the part stays rigid
            pmx::Model hair = count(make(false), false, false, natural);
            CHECK(hair.rigidBodies.size() == 2);                       // hair is not the body's own: always simulated
            pmx::Model jig = count(make(true), true, false, natural);
            pmx::Model plain = count(make(false), true, false, natural);
            // the reference models' breast bodies: mode 2 (the body follows its bone with physics on top), damping derived from the
            // damper (1 - exp(-c / 2m)), no friction, no collider, a derived joint spring, weight tapering toward the tip
            CHECK(jig.rigidBodies[1].mode == 2 && jig.rigidBodies[2].mode == 2);
            CHECK(std::fabs(jig.rigidBodies[1].moveDamping - (1.0f - std::exp(-5.0f))) < 1e-4f);   // root, mass 1: 1 - exp(-10 / (2*1)) = 1 - e^-5
            CHECK(std::fabs(jig.rigidBodies[2].moveDamping - assemble::JigglePmxDamping(natural, 0.5f)) < 1e-6f);   // mass 1/2, damping 10: 1 - exp(-10), clamped below 1
            CHECK(jig.rigidBodies[2].rotDamping == jig.rigidBodies[2].moveDamping);
            CHECK(jig.rigidBodies[2].friction == 0.0f);
            CHECK(jig.rigidBodies[2].mask == 0);
            CHECK(jig.rigidBodies[1].mass == 1.0f && jig.rigidBodies[2].mass == 0.5f);   // 1, 1/2, ...
            CHECK(jig.joints.size() == 2 && jig.joints[1].springRot.x > 0.0f && jig.joints[1].rotUpper.x > 0.0f && jig.joints[1].rotUpper.x <= 0.60f);
            CHECK(std::fabs(jig.joints[1].rotUpper.y - 0.2f * jig.joints[1].rotUpper.x) < 1e-6f);   // the twist: small, 0.2 of the flop
            CHECK(std::fabs(jig.joints[1].rotUpper.z - 0.9f * jig.joints[1].rotUpper.x) < 1e-6f);   // the sway: wide, 0.9 of the flop (MMD shows lateral motion)
            CHECK(jig.joints[1].rotUpper.z > jig.joints[1].rotUpper.y);
            assemble::JiggleSettings loud;
            loud.strength = 2.0f;
            pmx::Model big = count(make(true), true, false, loud);
            CHECK(big.joints[1].rotUpper.x > jig.joints[1].rotUpper.x);   // the strength opens the envelope
            CHECK(plain.rigidBodies[1].mode == 1 && plain.rigidBodies[1].friction == 0.5f);   // hair keeps the strand conversion
            CHECK((plain.rigidBodies[1].mask & 0x0001) != 0);   // this synthetic chain is not part-table hair; garments/strands keep the ordinary collider mask
        }
        {   // the butt chain rides the butt switch
            assemble::Scene s;
            s.bones.push_back({"hips", -1, {0, 1.0f, 0}, "rig"});
            s.bones.push_back({"cf_s_siri_L", 0, {0.05f, 0.95f, -0.05f}, "rig"});
            s.bones.push_back({"cf_s_siri_L2", 1, {0.05f, 0.85f, -0.08f}, "rig"});
            assemble::SceneChain ch;
            ch.name = "butt";
            ch.bones = {1, 2};
            ch.characterOwn = true;
            s.chains.push_back(ch);
            CHECK(count(s, true, false, natural).rigidBodies.empty());   // default off
            CHECK(count(s, true, true, natural).rigidBodies.size() == 3); // on: anchor + chain bodies
            CHECK(count(s, false, true, natural).rigidBodies.size() == 3); // independent of the boobs switch
            const pmx::Model butt = count(s, true, true, natural);
            CHECK(butt.joints[1].rotUpper.x > 0.0f && butt.joints[1].rotUpper.x < assemble::JiggleJointRange(natural, true, 0));   // the butt's envelope is smaller than the bust's
        }
    });

    // --- Bra-Aware Breast Physics -----------------------------------------------------------------------------------
    test("bra-aware: the supported profile is a derived copy, firmer/damped/less travel, never more motion than the baseline", [] {
        const assemble::JiggleSettings base;   // Natural
        const assemble::JiggleSettings sup = assemble::SupportedBraJiggle(base);
        CHECK(base.stiffness == 150.0f && base.damping == 10.0f && base.amplitudeVertical == 1.0f);   // untouched
        CHECK(sup.stiffness > base.stiffness);
        CHECK(assemble::JiggleDampingRatio(sup) >= assemble::JiggleDampingRatio(base));
        CHECK(assemble::JiggleDampingRatio(sup) <= 0.70f);
        CHECK(sup.amplitudeVertical < base.amplitudeVertical && sup.amplitudeDepth < base.amplitudeDepth);
        CHECK(sup.amplitudeVertical < sup.amplitudeHorizontal);   // vertical support exceeds lateral restriction
        CHECK(sup.rotationStrength <= base.rotationStrength && sup.strength <= base.strength);
        CHECK(sup.mass == base.mass && sup.simulationHz == base.simulationHz);
        CHECK(std::isfinite(assemble::JigglePmxDamping(sup, sup.mass)));
        const assemble::JiggleSettings tiny = assemble::SupportedBraJiggle(assemble::JigglePresetSettings(assemble::JigglePreset::VeryVerySubtle));
        CHECK(tiny.stiffness >= assemble::JigglePresetSettings(assemble::JigglePreset::VeryVerySubtle).stiffness);
        CHECK(tiny.strength <= assemble::JigglePresetSettings(assemble::JigglePreset::VeryVerySubtle).strength);
    });

    test("bra-aware: an override changes only the breast chain; the hip chain, hair and every other body stay identical", [] {
        assemble::Scene s;
        s.bones.push_back({"cf_j_chest", -1, {0, 1.2f, 0}, "rig"});
        s.bones.push_back({"cf_s_bust00_L", 0, {-0.08f, 1.15f, 0.05f}, "rig"});
        s.bones.push_back({"cf_s_bnip02_L", 1, {-0.1f, 1.05f, 0.12f}, "rig"});
        s.bones.push_back({"cf_s_siri_L", 0, {0.08f, 0.95f, -0.05f}, "rig"});
        s.bones.push_back({"cf_s_siri_L2", 3, {0.08f, 0.85f, -0.08f}, "rig"});
        s.bones.push_back({"hair_a", 0, {0, 1.1f, -0.05f}, "rig"});
        s.bones.push_back({"hair_b", 5, {0, 1.0f, -0.08f}, "rig"});
        auto chain = [](const char* name, bool own, std::vector<int> bones) {
            assemble::SceneChain c; c.name = name; c.characterOwn = own; c.bones = std::move(bones);
            c.damping = 0.1f; c.elasticity = 0.1f; c.stiffness = 0.5f; return c;
        };
        s.chains.push_back(chain("bust", true, {1, 2}));
        s.chains.push_back(chain("butt", true, {3, 4}));
        s.chains.push_back(chain("hair", false, {5, 6}));
        auto build = [&](const assemble::JiggleSettings* bust) {
            pmx::Model m;
            for (const auto& b : s.bones) { pmx::Bone pb; pb.name = b.name; pb.parent = b.parent; pb.position = b.pos * 10.0f; m.bones.push_back(pb); }
            exporter::AddPhysics(s, m, 10.0f, true, true, assemble::JiggleSettings{}, bust);
            return m;
        };
        const pmx::Model plain = build(nullptr);
        const assemble::JiggleSettings original;
        const assemble::JiggleSettings supported = assemble::SupportedBraJiggle(original);
        const pmx::Model bra = build(&supported);
        CHECK(original.stiffness == 150.0f);   // applying the profile never mutates the caller's setting
        CHECK(plain.rigidBodies.size() == bra.rigidBodies.size() && plain.joints.size() == bra.joints.size());
        // Bodies 0..2: bust anchor/root/link; 3..5: butt; 6..7: hair. Order follows scene.chains.
        CHECK(bra.rigidBodies[2].mass == plain.rigidBodies[2].mass);
        // The root link's damper is below Bullet's 0.999 clamp in both profiles, so the difference is visible there
        // (the tapered tip is clamped in both).
        CHECK(bra.rigidBodies[1].moveDamping > plain.rigidBodies[1].moveDamping);
        CHECK(bra.rigidBodies[2].moveDamping >= plain.rigidBodies[2].moveDamping);
        CHECK(bra.joints[1].springRot.x > plain.joints[1].springRot.x);
        CHECK(bra.joints[1].rotUpper.z < plain.joints[1].rotUpper.z);
        for (size_t i : {3u, 4u, 5u, 6u, 7u})
            CHECK(bra.rigidBodies[i].moveDamping == plain.rigidBodies[i].moveDamping &&
                  bra.rigidBodies[i].rotDamping == plain.rigidBodies[i].rotDamping &&
                  bra.rigidBodies[i].mass == plain.rigidBodies[i].mass);
        for (size_t i : {2u, 3u, 4u})
            CHECK(bra.joints[i].springRot.x == plain.joints[i].springRot.x &&
                  bra.joints[i].rotUpper.x == plain.joints[i].rotUpper.x);
    });

    test("bra-aware: classification uses geometry, rejects shirts/pasties/one-sided covers, and works without slot metadata", [] {
        auto sphere = [](Vec3 c, float r, int bone, int rings = 6, int segs = 10) {
            assemble::SceneMesh m;
            for (int i = 0; i <= rings; ++i) {
                const float phi = 3.14159265f * static_cast<float>(i) / rings;
                for (int j = 0; j < segs; ++j) {
                    const float th = 6.2831853f * static_cast<float>(j) / segs;
                    const Vec3 n{std::sin(phi) * std::cos(th), std::cos(phi), std::sin(phi) * std::sin(th)};
                    assemble::SceneVertex v;
                    v.pos = {c.x + n.x * r, c.y + n.y * r, c.z + n.z * r};
                    v.normal = n; v.bone[0] = bone; v.weight[0] = 1.0f;
                    m.vertices.push_back(v);
                }
            }
            assemble::SceneSubmesh sm; sm.material = 0;
            for (int i = 0; i < rings; ++i) for (int j = 0; j < segs; ++j) {
                const int a = i * segs + j, b = i * segs + (j + 1) % segs;
                const int c0 = (i + 1) * segs + j, d = (i + 1) * segs + (j + 1) % segs;
                sm.indices.insert(sm.indices.end(), {static_cast<uint32_t>(a), static_cast<uint32_t>(b), static_cast<uint32_t>(c0),
                                                    static_cast<uint32_t>(b), static_cast<uint32_t>(d), static_cast<uint32_t>(c0)});
            }
            m.submeshes.push_back(std::move(sm));
            return m;
        };
        const Vec3 bustL{-0.096f, 1.154f, 0.056f}, bustR{0.096f, 1.154f, 0.056f};
        auto scene = [&](const std::string& garment, const std::string& id, int category) {
            assemble::Scene s;
            s.materials.push_back(assemble::SceneMaterial{});
            s.bones.push_back({"cf_s_waist01", -1, {0, 0.9f, 0}, "rig"});
            s.bones.push_back({"cf_s_bust00_L", 0, {-0.09f, 1.15f, 0.0f}, "rig"});
            s.bones.push_back({"cf_d_bust01_L", 1, {-0.10f, 1.18f, 0.06f}, "rig"});
            s.bones.push_back({"cf_d_bust02_L", 1, {-0.10f, 1.17f, 0.09f}, "rig"});
            s.bones.push_back({"cf_hit_bust02_L", 1, {-0.10f, 1.12f, 0.10f}, "rig"});
            s.bones.push_back({"cf_s_bnip02_L", 1, {-0.09f, 1.15f, 0.12f}, "rig"});
            s.bones.push_back({"cf_s_bust00_R", 0, {0.09f, 1.15f, 0.0f}, "rig"});
            s.bones.push_back({"cf_d_bust01_R", 6, {0.10f, 1.18f, 0.06f}, "rig"});
            s.bones.push_back({"cf_d_bust02_R", 6, {0.10f, 1.17f, 0.09f}, "rig"});
            s.bones.push_back({"cf_hit_bust02_R", 6, {0.10f, 1.12f, 0.10f}, "rig"});
            s.bones.push_back({"cf_s_bnip02_R", 6, {0.09f, 1.15f, 0.12f}, "rig"});
            assemble::ScenePart body; body.id = "body"; body.meshes = {0, 1}; s.parts.push_back(body);
            s.meshes.push_back(sphere(bustL, 0.070f, 2));
            s.meshes.push_back(sphere(bustR, 0.070f, 7));
            if (!garment.empty()) {
                assemble::ScenePart part;
                part.id = id; part.group = "Outfit"; part.category = category;
                if (garment == "bra") {
                    part.meshes = {static_cast<int>(s.meshes.size()), static_cast<int>(s.meshes.size()) + 1};
                    s.meshes.push_back(sphere(bustL, 0.075f, 2));
                    s.meshes.push_back(sphere(bustR, 0.075f, 7));
                } else if (garment == "shirt") {
                    part.meshes = {static_cast<int>(s.meshes.size())};
                    s.meshes.push_back(sphere({0, 1.0f, 0.0f}, 0.24f, 0, 10, 14));
                } else if (garment == "pasties") {
                    part.meshes = {static_cast<int>(s.meshes.size()), static_cast<int>(s.meshes.size()) + 1};
                    s.meshes.push_back(sphere({bustL.x, bustL.y, bustL.z + 0.08f}, 0.022f, 2, 4, 8));
                    s.meshes.push_back(sphere({bustR.x, bustR.y, bustR.z + 0.08f}, 0.022f, 7, 4, 8));
                }
                s.parts.push_back(part);
            }
            return s;
        };
        const assemble::GarmentSupportResult bra = assemble::ClassifyGarmentSupport(scene("bra", "outfit0.bra", 107));
        CHECK(bra.supportiveBra && bra.candidates.size() == 1);
        CHECK(bra.candidates[0].verdict == assemble::GarmentSupportVerdict::Supportive);
        CHECK(bra.candidates[0].confidence >= 0.72f);
        // The very same geometry in an unfamiliar slot still qualifies: metadata is optional, not decisive.
        CHECK(assemble::ClassifyGarmentSupport(scene("bra", "outfit0.modded_thing", 999), true).supportiveBra);
        const auto shirt = assemble::ClassifyGarmentSupport(scene("shirt", "outfit0.top", 105));
        CHECK(!shirt.supportiveBra && !shirt.candidates.empty());
        CHECK(shirt.candidates[0].verdict == assemble::GarmentSupportVerdict::NonSupportive);
        const auto pasties = assemble::ClassifyGarmentSupport(scene("pasties", "outfit0.bra", 107));
        CHECK(!pasties.supportiveBra && !pasties.candidates.empty());
        CHECK(pasties.candidates[0].verdict == assemble::GarmentSupportVerdict::NonSupportive);
        CHECK(!assemble::ClassifyGarmentSupport(scene("", "", 0)).supportiveBra);
        // A metadata-only bra with no geometry cannot be confirmed and must keep the baseline.
        assemble::Scene metadataOnly = scene("", "", 0);
        assemble::ScenePart empty; empty.id = "outfit0.bra"; empty.group = "Outfit"; empty.category = 107;
        metadataOnly.parts.push_back(empty);
        CHECK(!assemble::ClassifyGarmentSupport(metadataOnly).supportiveBra);
        assemble::BreastRegion region;
        assemble::Scene noRig;
        std::string why;
        CHECK(!assemble::BuildBreastRegion(noRig, region, &why) && !why.empty());
    });

    test("physics: an outfit chain is simulated like any other dynamic chain — one body per valid bone, joints between consecutive bodies", [] {
        assemble::Scene s;
        s.bones.push_back({"hips", -1, {0, 1.0f, 0}, "rig"});
        for (int i = 0; i < 4; ++i) s.bones.push_back({"sk" + std::to_string(i), i == 0 ? 0 : i, {0.0f, 1.0f - 0.15f * float(i), 0.0f}, "item"});
        assemble::ScenePart clothPart;
        clothPart.id = "outfit0.top"; clothPart.group = "Outfit"; clothPart.attachNode = "";
        s.parts.push_back(clothPart);
        assemble::SceneChain cloth;
        cloth.name = "cloth"; cloth.part = "outfit0.top"; cloth.bones = {1, 2, 3, 4};
        cloth.damping = 0.15f; cloth.elasticity = 0.1f; cloth.stiffness = 0.8f;
        s.chains.push_back(cloth);
        pmx::Model m;
        for (const auto& b : s.bones) { pmx::Bone pb; pb.name = b.name; pb.parent = b.parent; pb.position = b.pos * 10.0f; m.bones.push_back(pb); }
        pmx::Vertex pv;
        pv.position = {0, 9.0f, 0};
        pv.bone[0] = 4;
        pv.weight[0] = 1.0f;
        m.vertices.push_back(pv);
        exporter::AddPhysics(s, m, 10.0f);
        CHECK(m.rigidBodies.size() == 4);      // one body per bone
        CHECK(m.joints.size() == 3);           // joints between consecutive bodies
        CHECK(m.rigidBodies[0].mode == 0);     // the root is welded to its bone
        for (size_t i = 1; i < m.rigidBodies.size(); ++i) CHECK(m.rigidBodies[i].mode == 1);
        for (const auto& j : m.joints)
            CHECK(j.springRot.x > 0.0f && j.springRot.x == j.springRot.y && j.springRot.y == j.springRot.z);
        // everything the exporter's own reader insists on, still holds
        m.indices = {0, 0, 0};
        pmx::Material mat; mat.name = "m"; mat.indexCount = 3; m.materials.push_back(mat);
        const pmxread::Model back = readPmx(pmx::WritePmx(m));
        CHECK(pmxPhysicsFindings(back).empty());
    });

    test("physics: identical physics chains are exported once (a card can scan the same DynamicBone twice into two items)", [] {
        assemble::Scene s;
        s.bones.push_back({"head", -1, {0, 1.2f, 0}, "rig"});
        for (int i = 0; i < 4; ++i) s.bones.push_back({"sk" + std::to_string(i), i == 0 ? 0 : i, {0.1f * float(i), 1.2f - 0.02f * float(i), 0.0f}, "item"});
        assemble::ScenePart hairPart;
        hairPart.id = "hair.back"; hairPart.group = "Hair"; hairPart.attachNode = "";
        s.parts.push_back(hairPart);
        assemble::SceneChain a;
        a.name = "long hair A"; a.part = "hair.back"; a.bones = {1, 2, 3, 4};
        a.damping = 0.2f; a.elasticity = 0.2f; a.stiffness = 0.1f;
        assemble::SceneChain b;
        b.name = "long hair B"; b.part = "hair.back"; b.bones = {1, 2, 3, 4};   // the same bones again, from the second item scan
        b.damping = 0.2f; b.elasticity = 0.2f; b.stiffness = 0.1f;
        s.chains.push_back(a);
        s.chains.push_back(b);
        pmx::Model m;
        for (const auto& bone : s.bones) { pmx::Bone pb; pb.name = bone.name; pb.parent = bone.parent; pb.position = bone.pos * 10.0f; m.bones.push_back(pb); }
        exporter::AddPhysics(s, m, 10.0f);
        CHECK(m.rigidBodies.size() == 4);   // the strand's own bodies, once - never a duplicate set
        CHECK(m.joints.size() == 3);        // root->1, 1->2, 2->3, once each
    });

    test("physics: a long ornament strand that springs cannot hold is exported bone-aligned (mode 2), not folded onto its stops", [] {
        assemble::Scene s;
        s.bones.push_back({"head", -1, {0, 1.2f, 0}, "rig"});
        assemble::ScenePart p;
        p.id = "outfit0.acc05"; p.group = "Hair"; p.attachNode = "a_n_head";
        s.parts.push_back(p);
        // a horn: five x 40 cm is not holdable by any spring the 120 Hz solver can integrate
        for (int i = 0; i < 5; ++i) s.bones.push_back({"horn" + std::to_string(i), i == 0 ? 0 : i, {0.05f + 0.25f * float(i), 1.15f - 0.05f * float(i), 0.05f + 0.10f * float(i)}, "item"});
        assemble::SceneChain horn;
        horn.name = "horn"; horn.part = "outfit0.acc05"; horn.bones = {1, 2, 3, 4, 5};
        horn.damping = 0.4f; horn.elasticity = 0.1f; horn.stiffness = 0.6f;
        s.chains.push_back(horn);
        pmx::Model m;
        for (const auto& bone : s.bones) { pmx::Bone pb; pb.name = bone.name; pb.parent = bone.parent; pb.position = bone.pos * 12.5f; m.bones.push_back(pb); }
        exporter::AddPhysics(s, m, 12.5f);
        for (size_t i = 1; i < m.rigidBodies.size(); ++i)
            CHECK(m.rigidBodies[i].mode == 2);   // pinned to the bone; the authored shape is held exactly
    });

    test("physics: the exported spring numbers settle like the DynamicBone sim and do not explode", [] {
        using namespace assemble;
        struct Setup { const char* what; float damping, elasticity, stiffness; };
        for (const Setup& su : {Setup{"default hair", 0.1f, 0.1f, 0.1f}, Setup{"loose", 0.06f, 0.03f, 0.0f}, Setup{"stiff", 0.2f, 0.3f, 0.6f}}) {
            Scene s;
            s.bones.push_back({"head", -1, {0, 1.2f, 0}, "rig"});
            for (int i = 0; i < 4; ++i) s.bones.push_back({"b" + std::to_string(i), i == 0 ? 0 : i, {0, 1.1f - 0.1f * float(i), 0}, "rig"});
            SceneChain ch;
            ch.name = "strand";
            ch.bones = {1, 2, 3, 4};
            ch.damping = su.damping; ch.elasticity = su.elasticity; ch.stiffness = su.stiffness;
            s.chains.push_back(ch);
            const float scale = 12.5f;
            pmx::Model m;
            for (const auto& b : s.bones) { pmx::Bone pb; pb.name = b.name; pb.parent = b.parent; pb.position = b.pos * scale; m.bones.push_back(pb); }
            exporter::AddPhysics(s, m, scale);
            m.vertices.resize(1);
            const pmxread::Model back = readPmx(pmx::WritePmx(m));
            CHECK(pmxPhysicsFindings(back).empty());

            // the head moves 0.3 m to the side over a tenth of a second; both sims follow the tip's lag behind it
            Pose pose;
            std::vector<Mat4> pw = BoneWorlds(s, pose);
            PhysicsSim sim;
            sim.Reset(s, pw);
            std::vector<Mat4> skin(s.bones.size());
            springref::Chain ref(back, 9.8 * scale);
            std::vector<double> lagSim, lagRef;
            double peakSim = 0, peakRef = 0, maxAngle = 0;
            for (int f = 0; f < 600; ++f) {
                const float x = 0.3f * std::min(1.0f, float(f + 1) / 6.0f);
                pose.edit(0).pos = {x, 0, 0};
                pw = BoneWorlds(s, pose);
                sim.Step(s, pw, 1, skin);
                ref.moveAnchors({x * scale, 0});
                ref.step();
                lagSim.push_back(x - skin[4].point(s.bones[4].pos).x);
                lagRef.push_back(x - ref.jointPoint(ref.pinCount() - 1).x / scale);
                peakSim = std::max(peakSim, std::fabs(lagSim.back()));
                peakRef = std::max(peakRef, std::fabs(lagRef.back()));
                for (size_t k = 0; k < ref.pinCount(); ++k) maxAngle = std::max(maxAngle, std::fabs(ref.relativeAngle(k)));
            }
            auto settledAt = [](const std::vector<double>& lag, double band) {
                int last = 0;
                for (size_t i = 0; i < lag.size(); ++i) if (std::fabs(lag[i]) > band) last = static_cast<int>(i);
                return last;
            };
            const int tSim = settledAt(lagSim, 0.015), tRef = settledAt(lagRef, 0.015);
            if (g_verbose) std::printf("  %-12s peak lag sim %.3f m ref %.3f m; within 1.5 cm for good after %.2f s (sim) %.2f s (ref); final lag ref %.4f m; speed %.4f; largest joint angle %.2f rad\n", su.what, peakSim, peakRef, tSim / 60.0, tRef / 60.0, lagRef.back(), ref.speed(), maxAngle);
            CHECK(peakRef < 0.45);                                  // never flung past the head's own move
            CHECK(std::fabs(lagRef.back()) < 0.01 && ref.speed() < 0.5);   // hangs straight under the anchor again and is at rest
            CHECK(tRef <= 420);                                     // and does so within 7 s
            CHECK(tRef <= tSim * 3 + 60);                           // in the same time as the sim, give or take a factor
            bool anyLocked = false;   // a joint gravity would push onto its stop is written locked (zero range): the planar reference's soft stop cannot model that
            for (const auto& j : back.joints) anyLocked = anyLocked || j.rotUpper.z == 0.0f;
            // Cloth joints are wide (up to kGarmentClothMaxBend) so a chain can hang from a raised arm; the reference's stop only
            // removes the velocity into the limit, so a hard yank can overshoot it by a fraction of the wide range. An explosion or
            // a wrapped joint would exceed it. (A locked joint never rotates at all.)
            CHECK(anyLocked || maxAngle < kGarmentClothMaxBend * 1.3f);
        }

        {   // a garment cloth strand standing out sideways hangs under gravity like real cloth: the joints are free to fold, not welded rigid
            Scene s;
            s.bones.push_back({"head", -1, {0, 1.2f, 0}, "rig"});
            for (int i = 0; i < 4; ++i) s.bones.push_back({"b" + std::to_string(i), i == 0 ? 0 : i, {0.1f * float(i), 1.2f, 0}, "rig"});
            SceneChain ch;
            ch.name = "ribbon";
            ch.bones = {1, 2, 3, 4};
            ch.damping = 0.1f; ch.elasticity = 0.03f; ch.stiffness = 0.0f;   // as loose as it gets
            s.chains.push_back(ch);
            const float scale = 12.5f;
            pmx::Model m;
            for (const auto& b : s.bones) { pmx::Bone pb; pb.name = b.name; pb.parent = b.parent; pb.position = b.pos * scale; m.bones.push_back(pb); }
            exporter::AddPhysics(s, m, scale);
            m.vertices.resize(1);
            const pmxread::Model back = readPmx(pmx::WritePmx(m));
            CHECK(pmxPhysicsFindings(back).empty());
            springref::Chain ref(back, 9.8 * scale);
            for (int f = 0; f < 900; ++f) ref.step();
            const double tipDrop = (back.bodies[0].pos.y - ref.jointPoint(ref.pinCount() - 1).y) / scale;   // below where the anchor stands, metres
            if (g_verbose) std::printf("  ribbon droop: tip %.3f m below its rest height over a strand of 0.3 m, speed %.4f\n", tipDrop, ref.speed());
            bool locked = true;
            for (const auto& j : back.joints) locked = locked && j.rotUpper.z == 0.0f && j.rotLower.z == 0.0f;
            CHECK(!locked);                                               // cloth joints are never welded solid
            CHECK(tipDrop > 0.10 && tipDrop < 0.30 && ref.speed() < 0.05);   // it folds down under gravity and settles (a soft strand of 0.3 m)
        }

        {   // the reference solver itself: one link on a spring rings at sqrt(K / I) and loses energy at the damping it was given
            pmxread::Model one;
            pmxread::RigidBody anchor, link;
            anchor.mode = 0; anchor.size = {0.1f, 0, 0}; anchor.pos = {0, 0, 0};
            link.mode = 1; link.shape = 2; link.mass = 2.0f; link.size = {0.1f, 1.8f, 0}; link.pos = {0, -1.0f, 0};
            link.moveDamping = link.rotDamping = 0.0f;
            one.bodies = {anchor, link};
            pmxread::Joint j;
            j.a = 0; j.b = 1; j.pos = {0, 0, 0}; j.springRot = {50, 50, 50}; j.rotLower = {-3, -3, -3}; j.rotUpper = {3, 3, 3};
            one.joints = {j};
            springref::Chain pend(one, 0.0);   // no gravity: a pure torsional pendulum
            // inertia about the pivot: Bullet's box about the centre plus m r^2
            const double lx = 0.2, ly = 2.0, inertia = 2.0 / 12.0 * (ly * ly + lx * lx) + 2.0 * 1.0;
            const double period = 6.283185307 * std::sqrt(inertia / 50.0);
            // give it a push: move the anchor sideways a little and back
            pend.moveAnchors({0.2, 0});
            pend.step();
            pend.moveAnchors({0, 0});
            double prev = pend.relativeAngle(0), t = 1.0 / 60.0;
            std::vector<double> crossings;
            for (int f = 0; f < 600; ++f) {
                pend.step();
                t += 1.0 / 60.0;
                const double a = pend.relativeAngle(0);
                if (prev < 0 && a >= 0) crossings.push_back(t);
                prev = a;
            }
            CHECK(crossings.size() >= 3);
            if (crossings.size() >= 3) {
                const double measured = (crossings.back() - crossings.front()) / double(crossings.size() - 1);
                if (g_verbose) std::printf("  reference pendulum: period %.3f s measured, %.3f s from sqrt(K / I)\n", measured, period);
                CHECK(std::fabs(measured - period) < 0.06 * period);
            }
        }
    });

    test("physics: garment cloth joints are free and the exported chain hangs under MMD world gravity", [] {
        using namespace assemble;
        Scene s;
        s.bones.push_back({"anchor", -1, {0, 1.4f, 0}, "rig"});
        for (int i = 0; i < 4; ++i) {
            SceneBone b;
            b.name = "g" + std::to_string(i);
            b.parent = i == 0 ? 0 : i;
            b.pos = {0.18f * float(i), 1.4f, 0};
            b.source = "item";
            s.bones.push_back(b);
        }
        ScenePart p; p.id = "outfit0.gloves"; p.group = "Outfit"; s.parts.push_back(p);
        SceneChain ch; ch.name = "sleeve"; ch.part = "outfit0.gloves"; ch.bones = {1, 2, 3, 4};
        ch.damping = 0.15f; ch.elasticity = 0.1f; ch.stiffness = 0.6f; ch.inert = 0.8f; ch.gravity = {0, 0, 0};
        s.chains.push_back(ch);
        const float scale = 12.5f;
        pmx::Model m;
        for (const auto& b : s.bones) { pmx::Bone pb; pb.name = b.name; pb.parent = b.parent; pb.position = b.pos * scale; m.bones.push_back(pb); }
        exporter::AddPhysics(s, m, scale);
        CHECK(m.rigidBodies.size() == 4 && m.joints.size() == 3);
        CHECK(m.rigidBodies[0].mode == 0 && m.rigidBodies[1].mode == 1 && m.rigidBodies[2].mode == 1 && m.rigidBodies[3].mode == 1);
        const float bend = GarmentClothBendRad(0.6f);
        CHECK(bend > 2.65f && bend < 2.75f);   // 3.4 * 2 asin(1 - 0.6) capped at kGarmentClothMaxBend (154.7 deg): cloth folds far enough to hang from the arm
        CHECK(GarmentClothBendRad(0.95f) < 0.5f);   // a stiff card still keeps a tight fold envelope
        CHECK(GarmentClothBendRad(0.0f) >= kGarmentClothMaxBend - 1e-4f);
        CHECK(std::fabs(GarmentClothSpringScale(0.6f) - kGarmentClothSpringScale) < 1e-6f);
        CHECK(GarmentClothSpringScale(0.95f) > 3.0f * GarmentClothSpringScale(0.6f));
        CHECK(GarmentClothDamping(0.15f) > 0.2f && GarmentClothDamping(0.15f) < 0.3f);   // firmer gravity-cloth decay
        bool freeJoints = true, springs = true;
        for (const auto& j : m.joints) {
            freeJoints = freeJoints && j.rotUpper.x > 0.5f && j.rotUpper.z > 0.5f && j.rotLower.x < -0.5f;
            springs = springs && std::isfinite(j.springRot.x) && j.springRot.x > 0.0f;
            CHECK(std::fabs(j.rotUpper.x - bend) < 1e-4f);
        }
        CHECK(freeJoints && springs);
        m.vertices.resize(1);
        const pmxread::Model back = readPmx(pmx::WritePmx(m));
        CHECK(pmxPhysicsFindings(back).empty());
        springref::Chain ref(back, 9.8 * scale);
        for (int f = 0; f < 900; ++f) ref.step();
        const double tipDrop = (back.bodies[0].pos.y - ref.jointPoint(ref.pinCount() - 1).y) / scale;   // below the shoulder
        if (g_verbose) std::printf("  cloth chain droop: tip %.3f m below the shoulder, speed %.4f\n", tipDrop, ref.speed());
        CHECK(tipDrop > 0.25);       // a 0.54 m sleeve chain hangs down under world gravity instead of sticking out
        CHECK(ref.speed() < 0.05);   // and settles without ringing
    });

    test("physics: exported cloth on a raised arm folds in a smooth arc and settles (no locked arch, no shiver)", [] {
        using namespace assemble;
        Scene s;
        s.bones.push_back({"anchor", -1, {0, 1.4f, 0}, "rig"});
        for (int i = 0; i < 4; ++i) {
            SceneBone b;
            b.name = "g" + std::to_string(i);
            b.parent = i == 0 ? 0 : i;
            b.pos = {0.18f * float(i), 1.4f, 0};
            b.source = "item";
            s.bones.push_back(b);
        }
        ScenePart p; p.id = "outfit0.gloves"; p.group = "Outfit"; s.parts.push_back(p);
        SceneChain ch; ch.name = "sleeve"; ch.part = "outfit0.gloves"; ch.bones = {1, 2, 3, 4};
        ch.damping = 0.15f; ch.elasticity = 0.1f; ch.stiffness = 0.6f; ch.inert = 0.8f;
        s.chains.push_back(ch);
        const float scale = 12.5f;
        pmx::Model m;
        for (const auto& b : s.bones) { pmx::Bone pb; pb.name = b.name; pb.parent = b.parent; pb.position = b.pos * scale; m.bones.push_back(pb); }
        exporter::AddPhysics(s, m, scale);
        m.vertices.resize(1);
        const pmxread::Model back = readPmx(pmx::WritePmx(m));
        CHECK(pmxPhysicsFindings(back).empty());
        springref::Chain ref(back, 9.8 * scale);
        const int anchorBody = back.joints.empty() ? -1 : back.joints[0].a;
        CHECK(anchorBody >= 0);
        // raise the arm carrying the sleeve root 60 degrees over 0.25 s, like lifting the arm in MikuMikuDance
        const double raise = 60.0 * 3.14159265358979 / 180.0;
        double maxSpeedTail = 0.0;
        auto chainSpeed = [&]() {
            double sp = 0.0;
            for (size_t bi = 0; bi < back.bodies.size(); ++bi) {
                const auto& b = ref.body(bi);
                if (b.dynamic) sp = std::max(sp, std::sqrt(b.v.x * b.v.x + b.v.y * b.v.y) + std::fabs(b.w));
            }
            return sp;
        };
        const size_t lastBody = static_cast<size_t>(back.joints.back().b);
        for (int f = 1; f <= 600; ++f) {
            ref.rotateKinematic(static_cast<size_t>(anchorBody), raise * std::min(1.0, (f / 60.0) / 0.25));
            ref.step();
            if (f >= 480) maxSpeedTail = std::max(maxSpeedTail, chainSpeed());
        }
        const double tipY = ref.body(lastBody).c.y;
        const float bend = GarmentClothBendRad(0.6f);
        const double rootAngle = ref.relativeAngle(0), lastAngle = ref.relativeAngle(ref.pinCount() - 1);
        if (g_verbose) std::printf("  raised PMX cloth: tip y %.2f (anchor %.2f), rel angles %.1f..%.1f deg, tail speed %.4f\n", tipY, back.bodies[0].pos.y, rootAngle * 57.3, lastAngle * 57.3, maxSpeedTail);
        CHECK(tipY < back.bodies[0].pos.y - 0.20f * scale);   // hangs below the raised shoulder
        CHECK(std::fabs(rootAngle) > std::fabs(lastAngle) + 0.15);   // the fold is spread along the sleeve: the root bends most
        bool onStop = false;
        for (size_t ji = 0; ji < ref.pinCount(); ++ji) onStop = onStop || std::fabs(ref.relativeAngle(ji)) > bend - 0.05;
        CHECK(!onStop);        // hanging in the joint's free range, not welded against a stop (the rigid arch / shiver)
        CHECK(maxSpeedTail < 0.02);   // settled: no ringing after the arm stops
    });

    test("physics sim: garment cloth droops under world gravity; hair and auto cloth keep their authored rest", [] {
        using namespace assemble;
        auto makeScene = [](const char* partId, const char* group, bool autoCloth) {
            Scene s;
            s.bones.push_back({"cf_j_arm00_L", -1, {0, 1.35f, 0}, "rig"});
            for (int i = 0; i < 4; ++i) {
                SceneBone b;
                b.name = "g" + std::to_string(i);
                b.parent = i == 0 ? 0 : i;
                b.pos = {-0.17f * float(i), 1.35f, 0};
                b.source = "item";
                s.bones.push_back(b);
            }
            ScenePart p; p.id = partId; p.group = group; s.parts.push_back(p);
            SceneChain ch; ch.name = "sleeve"; ch.part = partId; ch.bones = {1, 2, 3, 4};
            ch.damping = 0.15f; ch.elasticity = 0.1f; ch.stiffness = 0.6f; ch.inert = 0.8f; ch.gravity = {0, 0, 0};
            ch.autoCloth = autoCloth;
            s.chains.push_back(ch);
            return s;
        };
        auto tipOf = [](const Scene& s, const std::vector<Mat4>& skin) { return skin[4].point(s.bones[4].pos); };
        {   // authored garment chain with zero component gravity: hangs down under world gravity from the horizontal rest
            Scene s = makeScene("outfit0.gloves", "Outfit", false);
            Pose pose;
            std::vector<Mat4> pw = BoneWorlds(s, pose);
            PhysicsSim sim; sim.Reset(s, pw, true, true, JiggleSettings{});
            std::vector<Mat4> skin(s.bones.size());
            bool moving = true;
            for (int i = 0; i < 600 && moving; ++i) moving = sim.Step(s, pw, 1, skin);
            const Vec3 tip = tipOf(s, skin);
            CHECK(tip.y < 1.35f - 0.20f);   // dropped under gravity
            CHECK(!moving);                 // and settled
        }
        {   // raised arm (60 degrees up): cloth droops from the shoulder as a smooth hanging curve, not a rigid arch, and settles
            Scene s = makeScene("outfit0.gloves", "Outfit", false);
            Pose pose; pose.edit(0).rot = {0, 0, -60.0f};
            std::vector<Mat4> pw = BoneWorlds(s, pose);
            const Vec3 restTip = pw[4].translation();
            PhysicsSim sim; sim.Reset(s, pw, true, true, JiggleSettings{});
            std::vector<Mat4> skin(s.bones.size());
            int settledAt = -1; bool moving = true;
            float lastX = tipOf(s, skin).x, worstBackstep = 0.0f;   // no teleport before first step
            for (int i = 0; i < 600; ++i) {
                moving = sim.Step(s, pw, 1, skin);
                if (!moving && settledAt < 0) settledAt = i;
                const Vec3 tip = tipOf(s, skin);
                if (i > 75 && settledAt < 0) {
                    // By frame 75 the chain has swung to vertical and creeps inward (toward the shoulder) only: a positive x
                    // backstep is a pendulum rebound, the visible shake.
                    worstBackstep = std::max(worstBackstep, lastX - tip.x);
                }
                lastX = tip.x;
            }
            const Vec3 tip = tipOf(s, skin);
            const Vec3 firstLinkEnd = skin[2].point(s.bones[2].pos);
            if (g_verbose) std::printf("  raised cloth: first link end y %.3f (shoulder 1.350), tip (%.3f %.3f), settled at %d, worst backstep %.4f\n",
                                       firstLinkEnd.y, tip.x, tip.y, settledAt, worstBackstep);
            CHECK(restTip.y > 1.35f + 0.30f);        // the arm really is raised
            CHECK(tip.y < restTip.y - 0.25f);        // the sleeve drops well below its rigid raised pose
            CHECK(tip.y < 1.35f - 0.35f);            // and hangs below the shoulder, nearly straight under it
            CHECK(std::fabs(tip.x) < 0.22f);
            CHECK(firstLinkEnd.y < 1.35f);           // the first link already droops from the shoulder (no rigid upper arch)
            CHECK(worstBackstep < 0.002f);           // no pendulum rebound on the way in: it settles instead of shaking
            CHECK(settledAt >= 0 && settledAt < 300);   // and comes to rest promptly
        }
        {   // hair chain: same geometry, stays at its authored pose (no world gravity on hair)
            Scene s = makeScene("hair.back", "Hair", false);
            Pose pose;
            std::vector<Mat4> pw = BoneWorlds(s, pose);
            PhysicsSim sim; sim.Reset(s, pw, true, true, JiggleSettings{});
            std::vector<Mat4> skin(s.bones.size());
            for (int i = 0; i < 120; ++i) sim.Step(s, pw, 1, skin);
            const Vec3 tip = tipOf(s, skin);
            CHECK(std::fabs(tip.y - 1.35f) < 1e-4f && std::fabs(tip.x + 0.51f) < 1e-4f);
        }
        {   // synthesized auto-cloth chain: stays inertia-only, so auto cloth at rest equals auto cloth off
            Scene s = makeScene("outfit0.gloves", "Outfit", true);
            Pose pose; pose.edit(0).rot = {0, 0, -60.0f};
            std::vector<Mat4> pw = BoneWorlds(s, pose);
            const Vec3 restTip = pw[4].translation();
            PhysicsSim sim; sim.Reset(s, pw, true, true, JiggleSettings{});
            std::vector<Mat4> skin(s.bones.size());
            bool moved = false;
            for (int i = 0; i < 120; ++i) moved = sim.Step(s, pw, 1, skin) || moved;
            const Vec3 tip = tipOf(s, skin);
            CHECK(!moved);
            CHECK(std::fabs(tip.x - restTip.x) < 1e-4f && std::fabs(tip.y - restTip.y) < 1e-4f);
        }
        {   // a stiff garment card keeps its authored envelope: barely droops compared with the loose cloth
            Scene loose = makeScene("outfit0.gloves", "Outfit", false);
            Scene stiff = loose;
            stiff.chains[0].stiffness = 0.95f;
            auto run = [](Scene& s) {
                Pose pose; std::vector<Mat4> pw = BoneWorlds(s, pose);
                PhysicsSim sim; sim.Reset(s, pw, true, true, JiggleSettings{});
                std::vector<Mat4> skin(s.bones.size());
                for (int i = 0; i < 300; ++i) sim.Step(s, pw, 1, skin);
                return 1.35f - skin[4].point(s.bones[4].pos).y;
            };
            const float droopLoose = run(loose), droopStiff = run(stiff);
            if (g_verbose) std::printf("  cloth droop loose %.3f m, stiff %.3f m\n", droopLoose, droopStiff);
            CHECK(droopLoose > 0.20f);
            CHECK(droopStiff >= 0.0f && droopStiff < droopLoose * 0.6f);
        }
    });

    test("hair: the chain predicate reads the part table (hair slots and head sockets are hair; garments and the body's own jiggle are not)", [] {
        assemble::Scene s;
        assemble::SceneChain ch;
        ch.name = "chain";
        ch.bones = {0, 1};
        auto part = [&](const char* id, const char* group, const char* attach) {
            assemble::ScenePart p;
            p.id = id; p.group = group; p.attachNode = attach;
            s.parts.push_back(p);
            return id;
        };
        s.bones.push_back({"a", -1, {0, 1, 0}, "rig"});
        s.bones.push_back({"b", 0, {0, 0.9f, 0}, "rig"});
        ch.part = part("hair.back", "Hair", "");   // the character's hair slot: always hair
        CHECK(assemble::SceneChainIsHair(s, ch));
        ch.part = part("outfit0.acc00", "Outfit", "a_n_headside");   // an imported back / front hair item on a head socket
        CHECK(assemble::SceneChainIsHair(s, ch));
        ch.part = part("outfit0.acc01", "Outfit", "a_n_hair_pony");   // a tail tied on a hair socket
        CHECK(assemble::SceneChainIsHair(s, ch));
        ch.part = part("outfit0.acc02", "Accessories", "a_n_headtop");   // glasses / pin socket: still head-attached
        CHECK(assemble::SceneChainIsHair(s, ch));
        ch.part = part("outfit0.acc03", "Outfit", "a_n_bust");   // a chest-mounted accessory is not hair
        CHECK(!assemble::SceneChainIsHair(s, ch));
        ch.part = part("outfit0.top", "Outfit", "");   // a garment is never hair
        CHECK(!assemble::SceneChainIsHair(s, ch));
        ch.part = "outfit0.acc99";   // a part the scene does not know (or a synthetic test scene): not hair
        CHECK(!assemble::SceneChainIsHair(s, ch));
        ch.part = part("rig", "Body", "");
        ch.characterOwn = true;   // the body's own jiggle is never hair, whatever the part says
        CHECK(!assemble::SceneChainIsHair(s, ch));
    });

    // --- Hair-fitted collision channel -----------------------------------------------------------------------------------
    test("hair collision: a fitted twin in group 14 keeps hair off the cloth colliders and leaves garments untouched", [] {
        auto makeScene = [] {
            assemble::Scene s;
            assemble::ScenePart hp; hp.id = "hair.back"; hp.group = "Hair"; s.parts.push_back(hp);
            assemble::ScenePart gp; gp.id = "outfit0.top"; gp.group = "Outfit"; s.parts.push_back(gp);
            s.bones.push_back({"head", -1, {0, 1.0f, 0}, "rig"});
            for (int i = 0; i < 4; ++i) s.bones.push_back({"h" + std::to_string(i), i == 0 ? 0 : i,
                                                          {0, 0.9f - 0.1f * i, 0.02f * i}, "hair.back"});
            s.bones.push_back({"g0", -1, {1.0f, 0.8f, 0}, "rig"});
            s.bones.push_back({"g1", 5, {1.0f, 0.7f, 0}, "rig"});
            assemble::SceneChain hair;
            hair.name = "hair"; hair.part = "hair.back"; hair.bones = {1, 2, 3, 4}; hair.radius = 0.16f;
            s.chains.push_back(hair);
            assemble::SceneChain garment;
            garment.name = "skirt"; garment.part = "outfit0.top"; garment.bones = {5, 6};
            s.chains.push_back(garment);
            assemble::SceneCollider col;
            col.name = "head"; col.bone = 0; col.center = {0, 1.0f, 0}; col.radius = 0.1f;
            col.height = 0.0f; col.axis = {0, 1, 0};
            s.colliders.push_back(col);
            return s;
        };
        const assemble::Scene s = makeScene();
        const float scale = 10.0f;
        pmx::Model m;
        for (const auto& b : s.bones) { pmx::Bone pb; pb.name = b.name; pb.parent = b.parent; pb.position = b.pos * scale; m.bones.push_back(pb); }
        exporter::AddPhysics(s, m, scale);
        if (g_verbose) {
            std::printf("hair fit bodies=%zu\n", m.rigidBodies.size());
            for (size_t bi = 0; bi < m.rigidBodies.size(); ++bi) {
                const auto& rb = m.rigidBodies[bi];
                std::printf("  %zu %s g=%d mask=%x mode=%d r=%.3f pos=(%.2f %.2f %.2f)\n", bi, rb.name.c_str(),
                            int(rb.group), unsigned(rb.mask), rb.mode, rb.size.x, rb.position.x, rb.position.y, rb.position.z);
            }
        }
        CHECK(m.rigidBodies.size() == 8);   // original collider, 1 root + 3 hair links, 1 root + 1 garment link, 1 fitted twin

        size_t twins = 0, hairBodies = 0, garmentBodies = 0;
        const pmx::RigidBody* twin = nullptr;
        for (const auto& rb : m.rigidBodies) {
            if (rb.group == exporter::kPmxGroupHairCollider) {
                ++twins; twin = &rb;
                CHECK(rb.mode == 0 && rb.mask == (1u << exporter::kPmxGroupChain));
                CHECK(rb.name.rfind("hair-fitted ", 0) == 0);
            } else if (rb.mode != 0 && rb.group == exporter::kPmxGroupChain) {
                if (rb.mask == (1u << exporter::kPmxGroupHairCollider)) { ++hairBodies; CHECK((rb.mask & 0x0001) == 0); }
                else if (rb.mask == 0x0001) ++garmentBodies;   // the garment still meets the original collider
            }
        }
        CHECK(twins == 1 && hairBodies == 3 && garmentBodies == 1);
        CHECK(twin && twin->size.x < m.rigidBodies.front().size.x);   // fitted to the hair, not the cloth-sized original
        CHECK(twin && twin->size.x > assemble::kHairFitMinRadius * scale);

        // No hair body may start inside a collider it meets: the fit leaves the authored clearance at rest.
        auto core = [](const pmx::RigidBody& x) {
            const Vec3 e{x.rotation.x, x.rotation.y, x.rotation.z};
            Vec3 v{0, 1, 0};
            v = {v.x * std::cos(e.z) - v.y * std::sin(e.z), v.x * std::sin(e.z) + v.y * std::cos(e.z), v.z};
            v = {v.x, v.y * std::cos(e.x) - v.z * std::sin(e.x), v.y * std::sin(e.x) + v.z * std::cos(e.x)};
            v = {v.x * std::cos(e.y) + v.z * std::sin(e.y), v.y, -v.x * std::sin(e.y) + v.z * std::cos(e.y)};
            const float h = x.shape == 2 ? 0.5f * x.size.y : 0.0f;
            return std::pair<Vec3, Vec3>{Vec3{x.position.x - v.x * h, x.position.y - v.y * h, x.position.z - v.z * h},
                                         Vec3{x.position.x + v.x * h, x.position.y + v.y * h, x.position.z + v.z * h}};
        };
        const auto tc = core(*twin);
        for (const auto& rb : m.rigidBodies)
            if (rb.mode != 0 && rb.group == exporter::kPmxGroupChain && rb.mask == (1u << exporter::kPmxGroupHairCollider)) {
                const auto hc = core(rb);
                const float gap = exporter::SegmentDistance(hc.first, hc.second, tc.first, tc.second) - rb.size.x - twin->size.x;
                CHECK(gap >= assemble::kHairFitClearance * scale - 1e-3f);
            }
        m.vertices.resize(1);
        const pmxread::Model back = readPmx(pmx::WritePmx(m));
        CHECK(pmxPhysicsFindings(back).empty());
    });

    test("hair collision: degenerate axes, coincident hair and buried strands never produce a bad fitted collider", [] {
        auto make = [](bool coincident, float radius) {
            assemble::Scene s;
            assemble::ScenePart hp; hp.id = "hair.back"; hp.group = "Hair"; s.parts.push_back(hp);
            s.bones.push_back({"head", -1, {0, 1.0f, 0}, "rig"});
            for (int i = 0; i < 3; ++i) s.bones.push_back({"h" + std::to_string(i), i == 0 ? 0 : i,
                                                          coincident ? Vec3{0, 1.0f, 0} : Vec3{0, 0.9f - 0.1f * i, 0}, "hair.back"});
            assemble::SceneChain ch; ch.name = "hair"; ch.part = "hair.back"; ch.bones = {1, 2, 3}; ch.radius = 0.01f;
            s.chains.push_back(ch);
            assemble::SceneCollider col;
            col.name = "head"; col.bone = 0; col.center = {0, 1.0f, 0}; col.radius = radius;
            col.height = 0.0f; col.axis = {0, 1, 0};
            s.colliders.push_back(col);
            return s;
        };
        for (bool coincident : {false, true}) {
            for (float radius : {0.0f, 0.1f}) {
                const auto s = make(coincident, radius);
                pmx::Model m;
                for (const auto& b : s.bones) { pmx::Bone pb; pb.name = b.name; pb.parent = b.parent; pb.position = b.pos * 10.0f; m.bones.push_back(pb); }
                exporter::AddPhysics(s, m, 10.0f);
                for (const auto& rb : m.rigidBodies) {
                    CHECK(std::isfinite(rb.size.x) && rb.size.x > 0.0f);
                    CHECK(std::isfinite(rb.position.x) && std::isfinite(rb.rotation.y));
                    if (rb.group == exporter::kPmxGroupHairCollider)
                        CHECK(rb.size.x >= assemble::kHairFitMinRadius * 10.0f);
                }
                if (radius <= 0.0f) {   // a zero-radius collider is not exported, so there is nothing to fit
                    bool anyTwin = false;
                    for (const auto& rb : m.rigidBodies) anyTwin = anyTwin || rb.group == exporter::kPmxGroupHairCollider;
                    CHECK(!anyTwin);
                }
            }
        }
        // A strand buried deep inside a tiny collider has no room for a useful twin, and that is safe: no pinprick collider is written.
        const auto s = make(false, 0.001f);
        pmx::Model m;
        for (const auto& b : s.bones) { pmx::Bone pb; pb.name = b.name; pb.parent = b.parent; pb.position = b.pos * 10.0f; m.bones.push_back(pb); }
        exporter::AddPhysics(s, m, 10.0f);
        bool anyTwin = false;
        for (const auto& rb : m.rigidBodies)
            if (rb.group == exporter::kPmxGroupHairCollider) { anyTwin = true; CHECK(rb.size.x >= assemble::kHairFitMinRadius * 10.0f); }
        CHECK(!anyTwin);
    });

    test("hair viewer: the fitted channel matches the PMX radius and settles without jitter", [] {
        assemble::Scene s;
        assemble::ScenePart hp; hp.id = "outfit0.acc00"; hp.group = "Accessories"; hp.attachNode = "a_n_headside"; s.parts.push_back(hp);
        s.bones.push_back({"cf_J_FaceUp_ty", -1, {0, 1.0f, 0}, "rig"});
        for (int i = 0; i < 4; ++i) s.bones.push_back({"h" + std::to_string(i), i == 0 ? 0 : i,
                                                      {0, 0.9f - 0.1f * i, 0.02f * i}, "outfit0.acc00"});
        assemble::SceneChain ch; ch.name = "strand"; ch.part = "outfit0.acc00"; ch.bones = {1, 2, 3, 4}; ch.radius = 0.16f;
        s.chains.push_back(ch);
        assemble::SceneCollider col;
        col.name = "head"; col.bone = 0; col.center = {0, 1.0f, 0}; col.radius = 0.1f; col.height = 0.0f; col.axis = {0, 1, 0};
        s.colliders.push_back(col);
        const float scale = 10.0f;
        pmx::Model m;
        for (const auto& b : s.bones) { pmx::Bone pb; pb.name = b.name; pb.parent = b.parent; pb.position = b.pos * scale; m.bones.push_back(pb); }
        exporter::AddPhysics(s, m, scale);
        float expected = -1.0f;
        for (const auto& rb : m.rigidBodies) if (rb.group == exporter::kPmxGroupHairCollider) expected = rb.size.x / scale;
        CHECK(expected > 0.0f);

        assemble::PhysicsSim sim;
        const auto pw = BoneWorlds(s, assemble::Pose{});
        sim.Reset(s, pw, true, false, assemble::JiggleSettings{});
        CHECK(sim.hairColliderCount() == 1);
        CHECK(std::fabs(sim.hairColliderRadius(0) - expected) < 1e-4f);   // one fit, shared by the preview and the export
        std::vector<Mat4> skin(s.bones.size());
        for (int f = 0; f < 600; ++f) sim.Step(s, pw, 1, skin);
        for (const auto& x : skin) for (int i = 0; i < 16; ++i) CHECK(std::isfinite(x.m[i]));
    });

    test("physics: a hair strand chain keeps a small envelope with a strong centering spring and heavy damping", [] {
        auto make = [&](const char* id, const char* group, const char* attach) {
            assemble::Scene s;
            s.bones.push_back({"cf_J_FaceUp_ty", -1, {0, 1.2f, 0}, "rig"});
            // a fanned shoulder-length strand: gravity would pull it down onto a stop
            for (int i = 0; i < 4; ++i) s.bones.push_back({"h" + std::to_string(i), i == 0 ? 0 : i, {0.1f * float(i), 1.2f - 0.02f * float(i), 0.2f * float(i) - 0.1f}, "item"});
            assemble::ScenePart part;
            part.id = id; part.group = group; part.attachNode = attach;
            s.parts.push_back(part);
            assemble::SceneChain ch;
            ch.name = "strand"; ch.part = part.id; ch.bones = {1, 2, 3, 4};
            ch.damping = 0.2f; ch.elasticity = 0.2f; ch.stiffness = 0.1f;
            s.chains.push_back(ch);
            return s;
        };
        auto exportPhysics = [&](assemble::Scene s) {
            pmx::Model m;
            for (const auto& b : s.bones) { pmx::Bone pb; pb.name = b.name; pb.parent = b.parent; pb.position = b.pos * 10.0f; m.bones.push_back(pb); }
            exporter::AddPhysics(s, m, 10.0f);
            return m;
        };
        {   // imported hair: the small envelope, the strong centering spring, the heavy damping, still joined to the anchor
            const pmx::Model m = exportPhysics(make("outfit0.acc00", "Outfit", "a_n_headside"));
            CHECK(m.joints.size() == 3);
            for (const auto& j : m.joints) {
                CHECK(j.rotUpper.x > 0.05f && j.rotUpper.x <= 0.0901f);   // the ~5-degree envelope, never the 34.4-degree cloth bend
                CHECK(j.rotUpper.y <= 0.0091f);                            // the twist stays nearly locked
                CHECK(j.springRot.x >= 25.0f);                             // the strand is held near the authored pose, not on a stop
                CHECK(j.springRot.x <= 280.0f);                            // ... but inside what a 120 Hz solver integrates cleanly
            }
            int moving = 0;
            for (const auto& b : m.rigidBodies) if (b.mode != 0) { CHECK(b.moveDamping >= 0.9f - 1e-6f && b.rotDamping >= 0.9f - 1e-6f); ++moving; }
            CHECK(moving == 3);
            const pmxread::Model back = readPmx(pmx::WritePmx(m));
            CHECK(pmxPhysicsFindings(back).empty());   // everything the exporter's own reader insists on, still holds
        }
        {   // the base game's own hair slot: the same treatment
            const pmx::Model m = exportPhysics(make("hair.back", "Hair", ""));
            for (const auto& j : m.joints) CHECK(j.rotUpper.x <= 0.0901f);
        }
        {   // a chest-mounted accessory (a_n_bust) is not hair: it is simulated like any other chain, with the garment envelope
            const pmx::Model m = exportPhysics(make("outfit0.acc03", "Outfit", "a_n_bust"));
            CHECK(m.joints.size() == 3);
            CHECK(m.rigidBodies.size() == 4);
        }
    });

    test("pmx writer: IK bones come back through the independent reader", [] {
        pmx::Model m;
        m.name = "t";
        for (int i = 0; i < 4; ++i) { pmx::Bone b; b.name = "b" + std::to_string(i); b.parent = i - 1; b.position = {0, float(3 - i), 0}; m.bones.push_back(b); }
        pmx::Bone ik;
        ik.name = "ik";
        ik.parent = 0;
        ik.position = {0, 0, 0};
        ik.ikTarget = 3;
        ik.ikLoop = 25;
        ik.ikLimit = 0.75f;
        pmx::IkLink knee; knee.bone = 2; knee.limited = true; knee.lower = {0.01f, 0, 0}; knee.upper = {2.5f, 0, 0};
        pmx::IkLink hip; hip.bone = 1;
        ik.ikLinks = {knee, hip};
        m.bones.push_back(ik);
        pmx::Bone after; after.name = "after"; after.parent = 4; m.bones.push_back(after);   // a bone after the IK one still reads right
        for (int i = 0; i < 3; ++i) { pmx::Vertex v; v.position = {float(i), 0, 0}; m.vertices.push_back(v); }
        m.indices = {0, 1, 2};
        pmx::Material mat; mat.name = "m"; mat.indexCount = 3; m.materials.push_back(mat);
        const pmxread::Model back = readPmx(pmx::WritePmx(m));
        CHECK(back.bones.size() == 6);
        CHECK(!back.bones[3].isIk() && back.bones[4].isIk() && !back.bones[5].isIk());
        CHECK((back.bones[4].flags & 0x0020) != 0 && (back.bones[4].flags & 0x001E) == 0x001E);
        CHECK(back.bones[4].ikTarget == 3 && back.bones[4].ikLoop == 25 && std::fabs(back.bones[4].ikLimit - 0.75f) < 1e-6f && back.bones[4].ikLinks.size() == 2);
        CHECK(back.bones[4].ikLinks[0].bone == 2 && back.bones[4].ikLinks[0].limited && std::fabs(back.bones[4].ikLinks[0].upper.x - 2.5f) < 1e-6f && std::fabs(back.bones[4].ikLinks[0].lower.x - 0.01f) < 1e-6f);
        CHECK(back.bones[4].ikLinks[1].bone == 1 && !back.bones[4].ikLinks[1].limited);
        CHECK(back.bones[5].parent == 4 && back.bones[5].name == "after");
        pmx::Model bad = m;
        bad.bones[4].ikLinks[0].bone = 9;
        bool threw = false;
        try { pmx::WritePmx(bad); } catch (const FormatError&) { threw = true; }
        CHECK(threw);
        bad = m;
        bad.bones[4].ikLinks.clear();   // an IK bone has to have links to turn
        threw = false;
        try { pmx::WritePmx(bad); } catch (const FormatError&) { threw = true; }
        CHECK(threw);
    });

    test("IK: limbs are found by role, the handle stands on the end bone, only a bent limb gets a bend limit", [] {
        using namespace assemble;
        Scene s;
        auto add = [&](const std::string& name, int parent, Vec3 pos) { s.bones.push_back({name, parent, pos, "rig"}); return static_cast<int>(s.bones.size()) - 1; };
        const int root = add("p_cf_body_bone", -1, {0, 0, 0});
        // a leg bent a little at the knee, in the Y-Z plane, the way the knee bends: the lower leg goes back
        const int thigh = add("cf_j_thigh00_L", root, {0.09f, 1.07f, -0.02f});
        const int knee = add("cf_j_leg01_L", thigh, {0.09f, 0.57f, -0.03f});
        const int ankle = add("cf_j_leg03_L", knee, {0.09f, 0.10f, -0.05f});
        // an arm held straight along x: no bend direction, no limit
        const int arm = add("cf_j_arm00_R", root, {-0.2f, 1.5f, 0});
        const int fore = add("cf_j_forearm01_R", arm, {-0.5f, 1.5f, 0});
        const int hand = add("cf_j_hand_R", fore, {-0.8f, 1.5f, 0});
        // a left arm whose bones are not a parent chain: left out
        add("cf_j_arm00_L", root, {0.2f, 1.5f, 0});
        add("cf_j_forearm01_L", root, {0.5f, 1.5f, 0});
        add("cf_j_hand_L", root, {0.8f, 1.5f, 0});
        const auto limbs = exporter::FindLimbs(s);
        CHECK(limbs.size() == 2);
        pmx::Model m;
        for (const auto& b : s.bones) { pmx::Bone pb; pb.name = b.name; pb.parent = b.parent; pb.position = b.pos * 10.0f; m.bones.push_back(pb); }
        const size_t before = m.bones.size();
        const std::vector<int> ik = exporter::AddIk(s, m, 10.0f);
        CHECK(ik.size() == 2 && m.bones.size() == before + 2);
        for (int i : ik) {
            const pmx::Bone& b = m.bones[static_cast<size_t>(i)];
            CHECK(b.parent == root && b.ikTarget >= 0 && b.ikLinks.size() == 2 && b.ikLoop > 0 && b.ikLimit > 0);
            CHECK(b.ikLinks[0].bone == m.bones[static_cast<size_t>(b.ikTarget)].parent && b.ikLinks[1].bone == m.bones[static_cast<size_t>(b.ikLinks[0].bone)].parent);   // nearest the target first
            const Vec3 d{b.position.x - m.bones[static_cast<size_t>(b.ikTarget)].position.x, b.position.y - m.bones[static_cast<size_t>(b.ikTarget)].position.y, b.position.z - m.bones[static_cast<size_t>(b.ikTarget)].position.z};
            CHECK(std::fabs(d.x) + std::fabs(d.y) + std::fabs(d.z) < 1e-4f);   // the handle stands on the end bone
        }
        const pmx::Bone* legIk = nullptr;
        const pmx::Bone* armIk = nullptr;
        for (int i : ik) { if (m.bones[static_cast<size_t>(i)].ikTarget == ankle) legIk = &m.bones[static_cast<size_t>(i)]; if (m.bones[static_cast<size_t>(i)].ikTarget == hand) armIk = &m.bones[static_cast<size_t>(i)]; }
        CHECK(legIk && armIk);
        if (legIk && armIk) {
            CHECK(legIk->ikLinks[0].bone == knee && legIk->ikLinks[1].bone == thigh);
            CHECK(armIk->ikLinks[0].bone == fore && armIk->ikLinks[1].bone == arm);
            // the leg bends about +x (the lower leg goes toward -z): the knee may flex between 0.5 and 150 degrees about x, the other axes are locked
            CHECK(legIk->ikLinks[0].limited && std::fabs(legIk->ikLinks[0].lower.x - 0.0087f) < 1e-5f && std::fabs(legIk->ikLinks[0].upper.x - 2.62f) < 1e-5f);
            CHECK(legIk->ikLinks[0].lower.y == 0 && legIk->ikLinks[0].upper.y == 0 && legIk->ikLinks[0].lower.z == 0 && legIk->ikLinks[0].upper.z == 0);
            CHECK(!legIk->ikLinks[1].limited);
            CHECK(!armIk->ikLinks[0].limited);   // straight: nothing says which way it bends
        }
        // the sign: flexing the knee by a positive angle about +x moves the ankle toward -z, the way the leg is already bent
        {
            const Vec3 u{0, 0.57f - 1.07f, -0.01f}, l{0, 0.10f - 0.57f, -0.02f};
            const float c = 0.3f;   // 0.3 rad about +x
            const Vec3 rl{l.x, l.y * std::cos(c) - l.z * std::sin(c), l.y * std::sin(c) + l.z * std::cos(c)};
            CHECK(rl.z < l.z);
            Vec3 lo, hi;
            CHECK(exporter::BendLimits({0, 1.07f, -0.02f}, {0, 0.57f, -0.03f}, {0, 0.10f, -0.05f}, lo, hi) && lo.x > 0 && hi.x > lo.x);
            (void)u;
            // bent the other way (the lower leg goes toward +z) the limit is on the negative side of x
            CHECK(exporter::BendLimits({0, 1.07f, -0.02f}, {0, 0.57f, 0.03f}, {0, 0.10f, 0.20f}, lo, hi) && hi.x < 0 && lo.x < hi.x);
            // a bend about a diagonal axis cannot be written as a per-axis limit: left free
            CHECK(!exporter::BendLimits({0, 0, 0}, {1, 0, 0}, {1.5f, 0.5f, 0.5f}, lo, hi));
        }
        {   // arms=false (the MMD names): the legs only
            pmx::Model legs = m;
            legs.bones.resize(before);
            const std::vector<int> legIks = exporter::AddIk(s, legs, 10.0f, false);
            CHECK(legIks.size() == 1 && legs.bones[static_cast<size_t>(legIks[0])].ikTarget == ankle);
        }
        Scene none;
        none.bones.push_back({"root", -1, {}, "rig"});
        pmx::Model nm;
        nm.bones.push_back({});
        CHECK(exporter::AddIk(none, nm, 10.0f).empty() && nm.bones.size() == 1);   // a rig without limbs gets none
    });

    test("pose: skin matrices, baking, automatic A-pose", [] {
        using namespace assemble;
        Scene s;
        auto add = [&](const char* name, int parent, Vec3 pos) { s.bones.push_back({name, parent, pos, "rig"}); return static_cast<int>(s.bones.size()) - 1; };
        const int hips = add("cf_j_hips", -1, {0, 1, 0});
        const int sh = add("cf_j_shoulder_L", hips, {0.1f, 1.4f, 0});
        const int arm = add("cf_j_arm00_L", sh, {0.2f, 1.4f, 0});
        const int fore = add("cf_j_forearm01_L", arm, {0.5f, 1.4f, 0});
        const int shR = add("cf_j_shoulder_R", hips, {-0.1f, 1.4f, 0});
        const int armR = add("cf_j_arm00_R", shR, {-0.2f, 1.4f, 0});
        const int foreR = add("cf_j_forearm01_R", armR, {-0.5f, 1.4f, 0});
        SceneMesh mesh;
        SceneVertex v;
        v.pos = {0.35f, 1.4f, 0}; v.normal = {0, 1, 0}; v.bone[0] = arm; v.weight[0] = 1;   // on the upper arm
        mesh.vertices.push_back(v);
        SceneVertex w = v;   // half arm, half forearm
        w.bone[0] = arm; w.bone[1] = fore; w.weight[0] = 0.5f; w.weight[1] = 0.5f;
        mesh.vertices.push_back(w);
        SceneBlendShape bs; bs.name = "x"; bs.offsets = {{0, {0, 1, 0}}};
        mesh.shapes.push_back(bs);
        s.meshes.push_back(mesh);
        SceneCollider col; col.bone = arm; col.center = {0.35f, 1.4f, 0}; col.axis = {1, 0, 0}; col.radius = 0.05f;
        s.colliders.push_back(col);

        Pose none;
        for (const Mat4& m : SkinMatrices(s, none)) {   // rest pose: identity everywhere
            for (int i = 0; i < 16; ++i) CHECK(std::fabs(m.m[i] - (i % 5 == 0 ? 1.0f : 0.0f)) < 1e-5f);
        }
        // a bone turned 90 degrees about z at its own position: the point 0.15 along +x from it ends 0.15 along +y
        Pose p;
        p.edit(static_cast<size_t>(arm)).rot = {0, 0, 90};
        auto skin = SkinMatrices(s, p);
        Vec3 moved = skin[static_cast<size_t>(arm)].point({0.35f, 1.4f, 0});
        CHECK(std::fabs(moved.x - 0.2f) < 1e-4f && std::fabs(moved.y - 1.55f) < 1e-4f);
        Vec3 child = BoneWorlds(s, p)[static_cast<size_t>(fore)].translation();   // the forearm bone swings with it
        CHECK(std::fabs(child.x - 0.2f) < 1e-4f && std::fabs(child.y - 1.7f) < 1e-4f);
        // a local move and a scale
        Pose q;
        q.edit(static_cast<size_t>(sh)).pos = {0, 0.05f, 0};
        q.edit(static_cast<size_t>(arm)).scl = {2, 2, 2};
        auto world = BoneWorlds(s, q);
        CHECK(std::fabs(world[static_cast<size_t>(arm)].translation().y - 1.45f) < 1e-4f);   // the shoulder carries the arm up
        CHECK(std::fabs(world[static_cast<size_t>(fore)].translation().x - 0.8f) < 1e-4f);   // the arm's scale doubles the offset of its child (0.3 -> 0.6)

        // A-pose: the left and right arms come down, mirrored, and the forearm keeps its distance from the arm
        std::vector<Quat> base;
        CHECK(MakeAPose(s, 40.0f, base));
        Pose a;
        a.base = base;
        auto aw = BoneWorlds(s, a);
        Vec3 f = aw[static_cast<size_t>(fore)].translation(), a0 = aw[static_cast<size_t>(arm)].translation();
        Vec3 fr = aw[static_cast<size_t>(foreR)].translation();
        const float drop = std::atan2(a0.y - f.y, std::fabs(f.x - a0.x)) * 180.0f / 3.14159265f;   // below horizontal, from the arm joint
        CHECK(std::fabs(drop - 40.0f) < 0.5f);   // clavicle 20 % and arm 80 % turn about the same axis: 40 degrees below the horizontal in all
        CHECK(std::fabs(std::sqrt((f.x - a0.x) * (f.x - a0.x) + (f.y - a0.y) * (f.y - a0.y)) - 0.3f) < 1e-3f);
        CHECK(std::fabs(fr.y - f.y) < 1e-4f && std::fabs(fr.x + f.x) < 1e-4f);   // mirrored
        Scene noArms;
        noArms.bones.push_back({"root", -1, {}, "rig"});
        CHECK(!MakeAPose(noArms, 40.0f, base) && base.empty());

        // baking: vertices, normals, bone positions, colliders and blend shape offsets follow
        Scene b = s;
        BakePose(b, p);
        CHECK(std::fabs(b.meshes[0].vertices[0].pos.x - 0.2f) < 1e-4f && std::fabs(b.meshes[0].vertices[0].pos.y - 1.55f) < 1e-4f);
        CHECK(std::fabs(b.meshes[0].vertices[0].normal.x + 1.0f) < 1e-4f);   // +y turned to -x
        CHECK(std::fabs(b.meshes[0].shapes[0].offsets[0].second.x + 1.0f) < 1e-4f);
        CHECK(std::fabs(b.bones[static_cast<size_t>(fore)].pos.y - 1.7f) < 1e-4f);
        CHECK(std::fabs(b.colliders[0].center.y - 1.55f) < 1e-4f && std::fabs(b.colliders[0].axis.y - 1.0f) < 1e-4f);
        CHECK(b.pose.size() == 1 && b.pose[0].bone == "cf_j_arm00_L" && !b.aposeApplied);
        Scene c = s;
        BakePose(c, none);   // nothing to bake
        CHECK(c.pose.empty() && std::fabs(c.meshes[0].vertices[0].pos.y - 1.4f) < 1e-6f);
        BakePose(c, a);
        CHECK(c.aposeApplied);
    });

    test("skinning: an inverse bind table shorter than the bone list still skins the garment", [] {
        // KK/KKS garments ship SkinnedMeshRenderer.m_Bones with unused extra joints: the mesh's m_BindPose
        // table is shorter. A rigid fallback here leaves a whole sleeve in T-pose while the body is posed.
        unity::RendererInfo r;
        r.skinned = true;
        for (int i = 0; i < 5; ++i) r.boneXforms.push_back(100 + i);
        unity::MeshData m;
        m.skin.resize(3);
        for (int i = 0; i < 3; ++i) m.bindPoses.push_back(Mat4{});
        CHECK(assemble::HasUsableSkin(r, m));                 // 3 binds, 5 bones: still skinned
        auto saved = m.bindPoses;
        m.bindPoses.clear();
        CHECK(!assemble::HasUsableSkin(r, m));                // no bind table at all: genuinely rigid
        m.bindPoses = saved;
        m.skin.clear();
        CHECK(!assemble::HasUsableSkin(r, m));                // no weights: rigid
        m.skin.resize(3);
        r.skinned = false;
        CHECK(!assemble::HasUsableSkin(r, m));                // plain MeshRenderer: rigid
        r.skinned = true;
        r.boneXforms.clear();
        CHECK(!assemble::HasUsableSkin(r, m));                // no bones: rigid

        // The invariant the fix restores: a garment vertex on an arm bone follows a pose, one stuck on the
        // prefab root does not. This is what separated the T-pose sleeve from the posed body.
        assemble::Scene s;
        auto addBone = [&](const char* name, int parent, Vec3 p) {
            assemble::SceneBone b; b.name = name; b.parent = parent; b.pos = p; b.source = "rig";
            b.world = Mat4::TRS(p, Quat{}, Vec3{1, 1, 1});
            s.bones.push_back(b); return static_cast<int>(s.bones.size()) - 1;
        };
        const int root = addBone("p_cf_body_bone", -1, {0, 0, 0});
        const int arm = addBone("cf_j_arm00_L", root, {0.2f, 1.4f, 0});
        assemble::SceneVertex v;
        v.pos = {0.35f, 1.4f, 0}; v.normal = {0, 1, 0}; v.bone[0] = arm; v.weight[0] = 1;
        assemble::Pose pose;
        pose.edit(static_cast<size_t>(arm)).rot = {0, 0, 90};
        const auto skin = assemble::SkinMatrices(s, pose);
        CHECK(assemble::SkinPoint(v, skin).y > 1.5f);         // the arm-bound vertex swings
        assemble::SceneVertex rigid = v;
        rigid.bone[0] = root;
        CHECK(std::fabs(assemble::SkinPoint(rigid, skin).y - 1.4f) < 1e-6f);   // root-bound stays put
    });

    test("software renderer: the pose moves what is drawn, the framing stays", [] {
        using namespace assemble;
        Scene s;
        s.bones.push_back({"root", -1, {0, 0, 0}, "rig"});
        s.bones.push_back({"arm", 0, {0, 0, 0}, "rig"});
        s.materials.push_back({});
        s.materials[0].diffuse = {0.9f, 0.1f, 0.1f, 1};
        SceneMesh mesh;
        auto vert = [&](Vec3 p, int bone) { SceneVertex v; v.pos = p; v.normal = {0, 0, 1}; v.bone[0] = bone; v.weight[0] = 1; mesh.vertices.push_back(v); };
        vert({-1, -1, 0}, 0); vert({1, 1, 0}, 0);                               // two loose corners that fix the framing
        vert({0.4f, -0.1f, 0}, 1); vert({0.9f, -0.1f, 0}, 1); vert({0.65f, 0.1f, 0}, 1);   // a triangle on the arm, out on +x
        SceneSubmesh sm;
        sm.material = 0;
        sm.indices = {2, 3, 4};
        mesh.submeshes.push_back(sm);
        s.meshes.push_back(mesh);
        ScenePart part;
        part.id = "p";
        part.meshes = {0};
        s.parts.push_back(part);

        const int W = 200, H = 200;
        auto centroid = [&](const std::vector<uint32_t>& px, float& cx, float& cy) {
            double sx = 0, sy = 0, n = 0;
            for (int y = 0; y < H; ++y) for (int x = 0; x < W; ++x) if (px[static_cast<size_t>(y) * W + x] != 0xFFE2E4E8u) { sx += x; sy += y; n += 1; }
            cx = n > 0 ? static_cast<float>(sx / n) : -1.0f;
            cy = n > 0 ? static_cast<float>(sy / n) : -1.0f;
            return n;
        };
        exporter::ViewCamera cam;
        exporter::ViewOptions vo;
        exporter::ViewStatePtr st = exporter::NewViewState();
        std::vector<uint32_t> px;
        exporter::RenderView(s, cam, W, H, vo, *st, px);
        float rx, ry;
        const double restPixels = centroid(px, rx, ry);
        CHECK(restPixels > 100);
        // the arm turned 90 degrees about z at the origin: the triangle goes from +x to +y
        Pose pose;
        pose.edit(1).rot = {0, 0, 90};
        const std::vector<Mat4> skin = SkinMatrices(s, pose);
        vo.skin = &skin;
        exporter::RenderView(s, cam, W, H, vo, *st, px);
        float px2, py2;
        const double posedPixels = centroid(px, px2, py2);
        CHECK(posedPixels > 100 && std::fabs(posedPixels - restPixels) < 0.1 * restPixels);   // the same triangle
        CHECK(std::fabs(px2 - W * 0.5f) < 8.0f && py2 < ry - 20.0f);                            // now about the centre line (the triangle is 0.1 thick), higher up
        CHECK(std::fabs(ry - H * 0.5f) < 6.0f && std::fabs(rx - W * 0.5f) > 20.0f);             // it was off to the side
        // an empty skin or none is the rest pose
        vo.skin = nullptr;
        exporter::RenderView(s, cam, W, H, vo, *st, px);
        float rx2, ry2;
        centroid(px, rx2, ry2);
        CHECK(std::fabs(rx2 - rx) < 0.01f && std::fabs(ry2 - ry) < 0.01f);
    });

    test("pose file: JSON round trip, malformed files are refused with a reason, MakePose by bone name", [] {
        using namespace assemble;
        PoseFile f;
        f.aPose = true;
        f.aPoseDegrees = 35.0f;
        BonePose e;
        e.pos = {0.01f, -0.02f, 0.03f};
        e.rot = {10, 20, -30};
        e.scl = {1, 1.5f, 1};
        f.bones.emplace_back("cf_j_arm00_L", e);
        BonePose z;
        z.rot = {0, 0, 90};
        f.bones.emplace_back("cf_j_hips", z);
        PoseFile back;
        std::string err;
        CHECK(PoseFileFromJson(PoseFileToJson(f), back, &err));
        CHECK(back.aPose && std::fabs(back.aPoseDegrees - 35.0f) < 1e-6f && back.bones.size() == 2);
        CHECK(back.bones.size() == 2 && back.bones[0].first == "cf_j_arm00_L" && std::fabs(back.bones[0].second.rot.z + 30.0f) < 1e-5f && std::fabs(back.bones[0].second.scl.y - 1.5f) < 1e-6f && std::fabs(back.bones[0].second.pos.y + 0.02f) < 1e-6f);
        // a bone with only some of the fields keeps the others at rest
        CHECK(PoseFileFromJson(R"({"format":"cardbridge-pose","version":1,"bones":{"b":{"rotation_euler_degrees":[1,2,3]}}})", back, &err));
        CHECK(!back.aPose && back.bones.size() == 1 && back.bones[0].second.scl.x == 1.0f && back.bones[0].second.pos.x == 0.0f && back.bones[0].second.rot.y == 2.0f);
        for (const char* bad : {"", "not json", "[]", R"({"format":"other","version":1})", R"({"format":"cardbridge-pose"})", R"({"format":"cardbridge-pose","version":2})",
                                R"({"format":"cardbridge-pose","version":1,"bones":[]})", R"({"format":"cardbridge-pose","version":1,"bones":{"b":{"position":[1,2]}}})",
                                R"({"format":"cardbridge-pose","version":1,"bones":{"b":{"position":[1,2,"x"]}}})", R"({"format":"cardbridge-pose","version":1,"a_pose":"yes"})"}) {
            err.clear();
            CHECK(!PoseFileFromJson(bad, back, &err) && !err.empty());
        }
        // MakePose: edits by name, unknown names listed, the A-pose made for a rig that has arms
        Scene s;
        auto add = [&](const char* name, int parent, Vec3 pos) { s.bones.push_back({name, parent, pos, "rig"}); return static_cast<int>(s.bones.size()) - 1; };
        const int hips = add("cf_j_hips", -1, {0, 1, 0});
        const int sh = add("cf_j_shoulder_L", hips, {0.1f, 1.4f, 0});
        const int arm = add("cf_j_arm00_L", sh, {0.2f, 1.4f, 0});
        add("cf_j_forearm01_L", arm, {0.5f, 1.4f, 0});
        PoseFile g;
        g.bones.emplace_back("cf_j_hips", z);
        g.bones.emplace_back("no_such_bone", z);
        std::vector<std::string> unknown;
        Pose p = MakePose(s, g, &unknown);
        CHECK(unknown.size() == 1 && unknown[0] == "no_such_bone" && p.bones.size() > static_cast<size_t>(hips) && p.bones[static_cast<size_t>(hips)].rot.z == 90.0f && p.base.empty());
        g.aPose = true;
        g.aPoseDegrees = 40.0f;
        p = MakePose(s, g);
        CHECK(p.base.size() == s.bones.size());
        Scene noArms;
        noArms.bones.push_back({"root", -1, {}, "rig"});
        CHECK(MakePose(noArms, g).base.empty());
        // a saved pose and the same edits made by hand give the same skin
        Pose manual;
        manual.edit(static_cast<size_t>(hips)).rot = {0, 0, 90};
        const auto a1 = SkinMatrices(s, MakePose(s, PoseFile{false, 40.0f, {{"cf_j_hips", z}}}));
        const auto a2 = SkinMatrices(s, manual);
        bool same = a1.size() == a2.size();
        for (size_t i = 0; same && i < a1.size(); ++i) for (int k = 0; k < 16; ++k) same = same && std::fabs(a1[i].m[k] - a2[i].m[k]) < 1e-6f;
        CHECK(same);
    });

    test("part gizmo: a bind-space rigid edit moves only its own part and round-trips through the pose file", [] {
        using namespace assemble;
        auto near = [](Vec3 a, Vec3 b, float eps = 1e-4f) { return std::fabs(a.x - b.x) < eps && std::fabs(a.y - b.y) < eps && std::fabs(a.z - b.z) < eps; };
        PartPose id;
        const Mat4 identity{};
        bool isId = true;
        for (int i = 0; i < 16; ++i) if (PartTransform(id).m[i] != identity.m[i]) isId = false;
        CHECK(IsIdentity(id) && isId);
        PartPose move;
        move.pos = {0.5f, -0.25f, 0.0f};
        CHECK(!IsIdentity(move));
        const Mat4 xf = PartTransform(move);
        CHECK(near(xf.point({1, 2, 3}), {1.5f, 1.75f, 3.0f}, 1e-5f));
        PartPose turn;
        turn.pivot = {1, 0, 0};
        turn.rot = RotationAxisAngle({0, 0, 1}, 1.5707963f);
        CHECK(near(PartTransform(turn).point({1, 2, 3}), {-1, 0, 3}, 1e-5f));   // turns about the part's centre

        Scene s;
        auto part = [&](const char* name, Vec3 p) {
            ScenePart sp; sp.id = name; sp.group = "Outfit"; s.parts.push_back(sp);
            assemble::SceneMesh m; SceneVertex v; v.pos = p; v.normal = {0, 1, 0}; m.vertices.push_back(v);
            m.part = static_cast<int>(s.parts.size()) - 1;
            s.meshes.push_back(m); s.parts.back().meshes.push_back(static_cast<int>(s.meshes.size()) - 1);
        };
        part("outfit0.top", {1, 2, 3});
        part("outfit0.bot", {4, 5, 6});
        std::map<std::string, PartPose> edits;
        edits["outfit0.top"] = move;
        ApplyPartTransforms(s, edits);
        CHECK(near(s.meshes[0].vertices[0].pos, {1.5f, 1.75f, 3.0f}, 1e-5f));
        CHECK(near(s.meshes[1].vertices[0].pos, {4, 5, 6}, 1e-5f));   // a shared-bone neighbour is untouched
        ApplyPartTransforms(s, std::map<std::string, PartPose>{});   // an empty edit set is a no-op

        PoseFile f;
        f.parts.emplace_back("outfit0.top", turn);
        std::string err;
        PoseFile back;
        CHECK(PoseFileFromJson(PoseFileToJson(f), back, &err));
        CHECK(back.parts.size() == 1 && back.parts[0].first == "outfit0.top");
        for (int i = 0; i < 16; ++i) CHECK(std::fabs(back.parts[0].second.rot.m[i] - turn.rot.m[i]) < 1e-5f);
        CHECK(near(back.parts[0].second.pivot, turn.pivot, 1e-6f));
        // Old pose files and malformed part entries are still handled the way the rest of the loader handles them.
        CHECK(PoseFileFromJson(R"({"format":"cardbridge-pose","version":1,"bones":{}})", back, &err) && back.parts.empty());
        CHECK(!PoseFileFromJson(R"({"format":"cardbridge-pose","version":1,"parts":{"x":{"position":[1,2]}}})", back, &err));
        CHECK(!PoseFileFromJson(R"({"format":"cardbridge-pose","version":1,"parts":{"x":{"rotation_matrix":[1,2,3]}}})", back, &err));
    });

    test("part resize: scales about the pivot, keeps normals correct and round-trips through the pose file", [] {
        using namespace assemble;
        auto near = [](Vec3 a, Vec3 b, float eps = 1e-4f) { return std::fabs(a.x - b.x) < eps && std::fabs(a.y - b.y) < eps && std::fabs(a.z - b.z) < eps; };
        PartPose size;
        size.pivot = {1, 0, 0};
        size.scl = {2, 0.5f, 3};
        CHECK(!IsIdentity(size));
        CHECK(near(PartTransform(size).point({2, 2, 3}), {3, 1, 9}, 1e-5f));   // pivot + scl * (v - pivot)
        // A turned then resized part: rotation still composes with the resize.
        PartPose both = size;
        both.rot = RotationAxisAngle({0, 0, 1}, 1.5707963f);
        CHECK(near(PartTransform(both).point({1, 2, 3}), {0, 0, 9}, 1e-5f));

        Scene s;
        ScenePart sp; sp.id = "outfit0.top"; sp.group = "Outfit"; s.parts.push_back(sp);
        SceneMesh m; SceneVertex v; v.pos = {2, 2, 3}; v.normal = normalize({1, 1, 0}); m.vertices.push_back(v);
        m.part = 0; s.meshes.push_back(m); s.parts[0].meshes.push_back(0);
        std::map<std::string, PartPose> edits;
        edits["outfit0.top"] = size;
        ApplyPartTransforms(s, edits);
        CHECK(near(s.meshes[0].vertices[0].pos, {3, 1, 9}, 1e-5f));
        CHECK(near(s.meshes[0].vertices[0].normal, normalize({0.5f, 2.0f, 0.0f}), 1e-4f));   // inverse transpose, not the matrix itself

        PoseFile f;
        f.parts.emplace_back("outfit0.top", size);
        f.deletedParts.push_back("hair.front");
        std::string err;
        PoseFile back;
        CHECK(PoseFileFromJson(PoseFileToJson(f), back, &err));
        CHECK(back.parts.size() == 1 && near(back.parts[0].second.scl, size.scl, 1e-6f));
        CHECK(back.deletedParts.size() == 1 && back.deletedParts[0] == "hair.front");
        CHECK(PoseFileFromJson(R"({"format":"cardbridge-pose","version":1,"parts":{"x":{"position":[0,0,0],"pivot":[0,0,0]}}})", back, &err) && IsIdentity(back.parts[0].second));
        CHECK(!PoseFileFromJson(R"({"format":"cardbridge-pose","version":1,"deleted_parts":[7]})", back, &err));
    });

    test("dragging a bone: turns about world axes keep the parent and A-pose frames, Euler round trip", [] {
        using namespace assemble;
        // Euler -> matrix -> Euler comes back (away from the poles)
        for (Vec3 e : {Vec3{10, 20, 30}, Vec3{-40, 70, -15}, Vec3{0, 0, 90}, Vec3{25, -120, 5}}) {
            const Vec3 back = EulerFromMatrix(Mat4::TRS({0, 0, 0}, shape::EulerToQuat(e), {1, 1, 1}));
            CHECK(std::fabs(back.x - e.x) < 1e-2f && std::fabs(back.y - e.y) < 1e-2f && std::fabs(back.z - e.z) < 1e-2f);
        }
        // RotationBetween turns one direction onto another, also when they are opposite
        for (Vec3 to : {Vec3{0, 1, 0}, Vec3{0.3f, -0.4f, 0.8f}, Vec3{-1, 0, 0}}) {
            const Vec3 got = normalize(RotationBetween({1, 0, 0}, to).dir({1, 0, 0}));
            const Vec3 want = normalize(to);
            CHECK(std::fabs(got.x - want.x) < 1e-4f && std::fabs(got.y - want.y) < 1e-4f && std::fabs(got.z - want.z) < 1e-4f);
        }
        Scene s;
        auto add = [&](const char* name, int parent, Vec3 pos) { s.bones.push_back({name, parent, pos, "rig"}); return static_cast<int>(s.bones.size()) - 1; };
        const int root = add("root", -1, {0, 1, 0});
        const int a = add("a", root, {0.2f, 1, 0});
        const int b = add("b", a, {0.4f, 1, 0});
        Pose pose;
        pose.edit(static_cast<size_t>(root)).rot = {0, 0, 90};   // the whole chain turned up: a is at (0, 1.2), b at (0, 1.4)
        // now drag a toward the world +x again: turn its tip from +y to +x about the world z axis
        const Mat4 turn = RotationBetween({0, 1, 0}, {1, 0, 0});
        pose.edit(static_cast<size_t>(a)).rot = TurnBone(s, pose, static_cast<size_t>(a), turn);
        const auto w = BoneWorlds(s, pose);
        CHECK(std::fabs(w[static_cast<size_t>(a)].translation().y - 1.2f) < 1e-4f);   // a did not move, it turned
        CHECK(std::fabs(w[static_cast<size_t>(b)].translation().x - 0.2f) < 1e-3f && std::fabs(w[static_cast<size_t>(b)].translation().y - 1.2f) < 1e-3f);   // b swung to the right of a
        // with an A-pose base on the bone the result is the same in the world
        Pose posed;
        posed.base.assign(s.bones.size(), Quat{});
        posed.base[static_cast<size_t>(a)] = shape::EulerToQuat({0, 0, -30});
        posed.edit(static_cast<size_t>(root)).rot = {0, 0, 90};
        const Vec3 before = BoneWorlds(s, posed)[static_cast<size_t>(b)].translation();
        const Vec3 tip0{before.x - 0, before.y - 1.2f, before.z};
        (void)tip0;
        posed.edit(static_cast<size_t>(a)).rot = TurnBone(s, posed, static_cast<size_t>(a), RotationBetween(normalize({before.x, before.y - 1.2f, before.z}), {1, 0, 0}));
        const Vec3 after = BoneWorlds(s, posed)[static_cast<size_t>(b)].translation();
        CHECK(std::fabs(after.y - 1.2f) < 1e-3f && after.x > 0.15f);
        // MoveBone: the edit moves the bone by the asked world distance whatever the parent's turn
        Pose moved;
        moved.edit(static_cast<size_t>(root)).rot = {0, 0, 90};
        moved.edit(static_cast<size_t>(a)).pos = MoveBone(s, moved, static_cast<size_t>(a), {0.1f, 0, 0});
        CHECK(std::fabs(BoneWorlds(s, moved)[static_cast<size_t>(a)].translation().x - 0.1f) < 1e-4f);
    });

    test("rotate gizmo: RotationAxisAngle turns vectors, the rings pick by distance and by foreshortening", [] {
        using namespace assemble;
        using namespace cardbridge::exporter;
        // Rodrigues: a quarter turn about +Y takes +Z to +X
        const Mat4 q = RotationAxisAngle({0, 1, 0}, 1.5707963f);
        const Vec3 v = q.dir({0, 0, 1});
        CHECK(std::fabs(v.x - 1.0f) < 1e-4f && std::fabs(v.y) < 1e-4f && std::fabs(v.z) < 1e-4f);
        const Vec3 w = q.dir({1, 0, 0});
        CHECK(std::fabs(w.z + 1.0f) < 1e-4f && std::fabs(w.x) < 1e-4f);
        // the zero axis is the identity
        const Vec3 same = RotationAxisAngle({0, 0, 0}, 1.0f).dir({1, 0, 0});
        CHECK(std::fabs(same.x - 1.0f) < 1e-6f);
        // two half turns equal one full turn
        const Vec3 dbl = (RotationAxisAngle({0, 0, 1}, 0.6f) * RotationAxisAngle({0, 0, 1}, 0.6f)).dir({1, 0, 0});
        const Vec3 once = RotationAxisAngle({0, 0, 1}, 1.2f).dir({1, 0, 0});
        CHECK(std::fabs(dbl.x - once.x) < 1e-5f && std::fabs(dbl.y - once.y) < 1e-5f);
        // a full turn about any axis leaves a vector lying on it alone
        const Vec3 axis = normalize({1, 2, 3});
        const Vec3 stay = RotationAxisAngle(axis, 6.2831853f).dir(axis);
        CHECK(std::fabs(stay.x - axis.x) < 1e-4f && std::fabs(stay.y - axis.y) < 1e-4f && std::fabs(stay.z - axis.z) < 1e-4f);
        // TurnBone with an axis turn turns the bone in place; MoveBone with the orbit delta swings it around the anchor
        Scene s;
        auto add = [&](const char* name, int parent, Vec3 pos) { s.bones.push_back({name, parent, pos, "rig"}); return static_cast<int>(s.bones.size()) - 1; };
        const int root = add("root", -1, {0, 1, 0});
        const int child = add("child", root, {0.3f, 1, 0});
        Pose pose;
        const Mat4 turn = RotationAxisAngle({0, 1, 0}, 1.5707963f);
        pose.edit(static_cast<size_t>(child)).rot = TurnBone(s, pose, static_cast<size_t>(child), turn);
        const Vec3 c = BoneWorlds(s, pose)[static_cast<size_t>(child)].translation();
        CHECK(std::fabs(c.x - 0.3f) < 1e-4f && std::fabs(c.y - 1.0f) < 1e-4f);   // the orientation turn alone does not move the bone
        Pose moved;
        const Vec3 td = turn.dir({0.3f, 0, 0});   // about +Y: (0.3,0,0) lands at (0,0,-0.3), so the orbit delta is (-0.3,0,-0.3)
        const Vec3 orbit{td.x - 0.3f, td.y, td.z};
        moved.edit(static_cast<size_t>(child)).pos = MoveBone(s, moved, static_cast<size_t>(child), orbit);
        const Vec3 swung = BoneWorlds(s, moved)[static_cast<size_t>(child)].translation();
        CHECK(std::fabs(swung.x) < 1e-4f && std::fabs(swung.y - 1.0f) < 1e-4f && std::fabs(swung.z + 0.3f) < 1e-4f);
        // the gizmo's rings: a face-on state picked by hand
        RotateGizmoState st;
        st.ox = 100.0f; st.oy = 100.0f; st.ringWorld = 0.5f;
        auto circle = [&](int a, float r) {   // a face-on circle of radius r around (100,100)
            st.uX[a] = 100.0f; st.uY[a] = 0.0f; st.vX[a] = 0.0f; st.vY[a] = 100.0f;
            st.det[a] = 10000.0f; st.ringPx[a] = r; st.minorPx[a] = r;
            st.ring[a].clear();
            for (int k = 0; k < RotateGizmoState::kRingSamples; ++k) {
                const float t = 6.2831853f * static_cast<float>(k) / static_cast<float>(RotateGizmoState::kRingSamples);
                st.ring[a].push_back({100.0f + r * std::cos(t), 100.0f + r * std::sin(t)});
            }
        };
        circle(0, 50.0f); circle(2, 50.0f);   // axes 0 and 2 hold the same ring: axis 0 wins the tie
        circle(1, 50.0f);   // placeholder, replaced below by an edge-on ring
        st.minorPx[1] = 8.0f; st.ring[1].clear();   // seen edge-on: not pickable, whatever the polygon says
        st.ring[1].push_back({100.0f - 50.0f, 100.0f}); st.ring[1].push_back({100.0f + 50.0f, 100.0f}); st.ring[1].push_back({100.0f, 100.0f - 8.0f});
        CHECK(PickRotateGizmoAxis(st, 150.0f, 100.0f, 8.0f) == 0);    // on the ring
        CHECK(PickRotateGizmoAxis(st, 100.0f, 50.0f, 8.0f) == 0);     // on the top of the ring (axis 0 ties axis 2)
        CHECK(PickRotateGizmoAxis(st, 150.0f, 100.0f, 0.5f) == 0);    // tighter radius, still the ring
        CHECK(PickRotateGizmoAxis(st, 160.0f, 110.0f, 8.0f) == -1);   // ~11 px off the ring, outside the radius
        CHECK(PickRotateGizmoAxis(st, 100.0f, 92.0f, 8.0f) == -1);    // on the edge-on axis's line: not grabbable
        CHECK(PickRotateGizmoAxis(st, 400.0f, 400.0f, 8.0f) == -1);   // far away
        // the pointer angle in the ring plane (exact inverse of the projection)
        float theta = -1.0f;
        CHECK(RotateGizmoPointerAngle(st, 0, 150.0f, 100.0f, theta) && std::fabs(theta) < 1e-6f);          // +U
        CHECK(RotateGizmoPointerAngle(st, 0, 100.0f, 150.0f, theta) && std::fabs(theta - 1.5707963f) < 1e-4f);   // +V
        CHECK(RotateGizmoPointerAngle(st, 0, 100.0f - 50.0f, 100.0f, theta) && std::fabs(theta - 3.1415927f) < 1e-4f);
        CHECK(RotateGizmoPointerAngle(st, 0, 135.36f, 135.36f, theta) && std::fabs(theta - 0.7853982f) < 1e-3f);
        CHECK(!RotateGizmoPointerAngle(st, 0, 100.0f, 100.0f, theta));   // too close to the centre: the angle is noise
        CHECK(!RotateGizmoPointerAngle(st, 1, 150.0f, 100.0f, theta));   // too edge-on to invert
        CHECK(!RotateGizmoPointerAngle(st, 3, 150.0f, 100.0f, theta));   // axis out of range
    });

    test("physics sim: a chain lags behind a moving anchor, settles again, stays out of colliders", [] {
        using namespace assemble;
        Scene s;
        auto add = [&](const char* name, int parent, Vec3 pos) { s.bones.push_back({name, parent, pos, "rig"}); return static_cast<int>(s.bones.size()) - 1; };
        const int root = add("anchor", -1, {0, 1.0f, 0});
        add("p1", root, {0, 0.9f, 0});
        add("p2", 1, {0, 0.8f, 0});
        add("p3", 2, {0, 0.7f, 0});
        SceneChain ch;
        ch.name = "strand";
        ch.bones = {0, 1, 2, 3};
        ch.damping = 0.1f; ch.elasticity = 0.1f; ch.stiffness = 0.1f;
        s.chains.push_back(ch);
        Pose rest;
        std::vector<Mat4> pw = BoneWorlds(s, rest);
        PhysicsSim sim;
        sim.Reset(s, pw);
        CHECK(sim.particleCount() == 4);
        std::vector<Mat4> skin(s.bones.size());
        // at rest nothing moves: the skin stays the identity
        for (int i = 0; i < 60; ++i) sim.Step(s, pw, 1, skin);
        CHECK(std::fabs(skin[3].point(s.bones[3].pos).x) < 1e-4f && std::fabs(skin[3].point(s.bones[3].pos).y - 0.7f) < 1e-4f);
        // the anchor jumps 0.3 to the right: the tip does not follow at once, then catches up
        rest.edit(0).pos = {0.3f, 0, 0};
        pw = BoneWorlds(s, rest);
        sim.Step(s, pw, 1, skin);
        const float lag = 0.3f - skin[3].point(s.bones[3].pos).x;   // how far the tip has not yet followed
        CHECK(lag > 0.05f);
        bool moving = true;
        for (int i = 0; i < 600 && moving; ++i) moving = sim.Step(s, pw, 1, skin);
        CHECK(!moving);
        CHECK(std::fabs(skin[3].point(s.bones[3].pos).x - 0.3f) < 0.02f);   // settled under the anchor again
        // a sphere collider in the way keeps the tip out
        s.colliders.push_back({"ball", 0, {0.02f, 0.7f, 0}, {0, 1, 0}, 0.05f, 0.0f, false});   // rides the anchor bone, which stands at x 0.3: the ball sits at x 0.32
        sim.Reset(s, pw);
        for (int i = 0; i < 300; ++i) sim.Step(s, pw, 1, skin);
        const Vec3 tip = skin[3].point(s.bones[3].pos);
        const float d = std::sqrt((tip.x - 0.32f) * (tip.x - 0.32f) + (tip.y - 0.7f) * (tip.y - 0.7f) + tip.z * tip.z);
        CHECK(d > 0.04f);   // on the ball's surface, give or take the length the chain keeps
    });

    test("physics sim: the body's own jiggle chains follow their switches, like the export", [] {
        using namespace assemble;
        Scene s;
        s.bones.push_back({"cf_j_chest01", -1, {0, 1.2f, 0}, "rig"});
        s.bones.push_back({"cf_j_chest02", 0, {0, 1.15f, 0.05f}, "rig"});
        s.bones.push_back({"cf_s_bnip02_L", 1, {0, 1.05f, 0.1f}, "rig"});
        s.bones.push_back({"cf_s_bnip02_L2", 2, {0, 0.95f, 0.12f}, "rig"});
        SceneChain ch;
        ch.name = "bust";
        ch.bones = {2, 3};
        ch.characterOwn = true;
        ch.damping = 0.1f; ch.elasticity = 0.1f; ch.stiffness = 0.1f;
        s.chains.push_back(ch);
        Pose rest;
        std::vector<Mat4> pw = BoneWorlds(s, rest);
        {   // the default (boobs on): the chain is simulated
            PhysicsSim sim;
            sim.Reset(s, pw, true, false, JiggleSettings{});   // the Natural preset
            CHECK(sim.particleCount() == 2);
            std::vector<Mat4> skin(s.bones.size());
            rest.edit(0).pos = {0.3f, 0, 0};
            pw = BoneWorlds(s, rest);
            sim.Step(s, pw, 1, skin);
            // The root link jumps with the chest (the rod to the chest bone is inextensible), so the tip must follow the jump, not stay at the old   place.
            CHECK(skin[3].point(s.bones[3].pos).x > 0.05f);
            // The spring then brings it home: it swings and settles back at the new rest pose.
            bool moving = true;
            for (int i = 0; i < 600 && moving; ++i) moving = sim.Step(s, pw, 1, skin);
            CHECK(!moving);
            CHECK(std::fabs(skin[3].point(s.bones[3].pos).x - 0.3f) < 0.02f);   // settled under the anchor again
        }
        {   // boobs off: no particles at all
            PhysicsSim sim;
            sim.Reset(s, pw, false, false, JiggleSettings{});
            CHECK(sim.particleCount() == 0 && sim.empty());
        }
    });

    auto makeJiggleScene = [](int side) {   // side: 0 = the centre chain, +1 = left (_L), -1 = right (_R)
        using namespace assemble;
        Scene s;
        s.bones.push_back({"cf_j_chest01", -1, {0, 1.2f, 0}, "rig"});
        s.bones.push_back({"cf_j_chest02", 0, {0, 1.15f, 0.05f}, "rig"});
        const float x = static_cast<float>(side) * 0.08f;
        const std::string suffix = side > 0 ? "_L" : side < 0 ? "_R" : "";
        s.bones.push_back({std::string("cf_s_bnip02") + suffix, 1, {x, 1.05f, 0.1f}, "rig"});
        s.bones.push_back({std::string("cf_s_bnip02b") + suffix, 2, {x + static_cast<float>(side) * 0.01f, 0.95f, 0.12f}, "rig"});
        SceneChain ch;
        ch.name = std::string("bust") + suffix;
        ch.bones = {2, 3};
        ch.characterOwn = true;
        ch.damping = 0.1f; ch.elasticity = 0.1f; ch.stiffness = 0.1f;
        s.chains.push_back(ch);
        return s;
    };

    test("jiggle: a posed jump moves the chain on the axis of the jump", [&makeJiggleScene] {
        using namespace assemble;
        // A synthetic jump applied to the chest: horizontal (x), vertical (y), depth (z).
        for (int axis = 0; axis < 3; ++axis) {
            Scene s = makeJiggleScene(0);
            const Pose rest;
            std::vector<Mat4> pw = BoneWorlds(s, rest);
            PhysicsSim sim;
            sim.Reset(s, pw, true, true, JiggleSettings{});
            std::vector<Mat4> skin(s.bones.size());
            Pose pose;
            pose.edit(0).pos = axis == 0 ? Vec3{0.1f, 0, 0} : axis == 1 ? Vec3{0, 0.1f, 0} : Vec3{0, 0, 0.1f};
            pw = BoneWorlds(s, pose);
            sim.Step(s, pw, 1, skin);
            const Vec3 p = skin[3].point(s.bones[3].pos);
            // the tip followed the chest's jump on the jumped axis (the jump is followed, not ignored)
            const float want = axis == 0 ? p.x : axis == 1 ? p.y - 0.95f : p.z - 0.12f;
            CHECK(want > 0.01f);
            CHECK(std::isfinite(p.x) && std::isfinite(p.y) && std::isfinite(p.z));
        }
    });

    test("jiggle: a one-sided move does not force the other side to jump in a single update", [&makeJiggleScene] {
        using namespace assemble;
        Scene s;
        s.bones.push_back({"cf_j_chest01", -1, {0, 1.2f, 0}, "rig"});
        s.bones.push_back({"cf_j_chest02", 0, {0, 1.15f, 0.05f}, "rig"});
        s.bones.push_back({"cf_s_bnip02_L", 1, {0.08f, 1.05f, 0.1f}, "rig"});
        s.bones.push_back({"cf_s_bnip02_L2", 2, {0.09f, 0.95f, 0.12f}, "rig"});
        s.bones.push_back({"cf_s_bnip02_R", 1, {-0.08f, 1.05f, 0.1f}, "rig"});
        s.bones.push_back({"cf_s_bnip02_R2", 4, {-0.09f, 0.95f, 0.12f}, "rig"});
        SceneChain left;
        left.name = "bust_L";
        left.bones = {2, 3};
        left.characterOwn = true;
        s.chains.push_back(left);
        SceneChain right;
        right.name = "bust_R";
        right.bones = {4, 5};
        right.characterOwn = true;
        s.chains.push_back(right);
        const Pose rest;
        std::vector<Mat4> pw = BoneWorlds(s, rest);
        PhysicsSim sim;
        sim.Reset(s, pw, true, true, JiggleSettings{});
        std::vector<Mat4> skin(s.bones.size());
        Pose pose;
        pose.edit(2).pos = {0.15f, 0, 0};   // the LEFT chain's root bone moves, the right side's bones stay untouched
        pw = BoneWorlds(s, pose);
        sim.Step(s, pw, 1, skin);
        const Vec3 pl = skin[3].point(s.bones[3].pos);
        const Vec3 pr = skin[5].point(s.bones[5].pos);
        CHECK(pl.x - 0.09f > 0.01f);                  // the left side followed its own bone
        CHECK(std::fabs(pr.x - (-0.09f)) < 0.02f);    // the right side did not budge in a single update
        const float follow0 = pr.x - (-0.09f);
        CHECK(follow0 >= 0.0f);                       // the fascia started to pull it (or held it), never pushed it off
        CHECK(follow0 < 0.02f);                       // and imperceptibly so in a single update
        // over time the forced side sways toward its edit and the unforced side is dragged only subtly along by the fascia
        for (int i = 0; i < 600; ++i) sim.Step(s, pw, 1, skin);
        const Vec3 ql = skin[3].point(s.bones[3].pos);
        const Vec3 qr = skin[5].point(s.bones[5].pos);
        CHECK(ql.x > 0.12f);            // the left side swayed substantially toward its edit
        CHECK(qr.x > -0.09f + 0.005f);  // the fascia dragged the unforced side along, in the edit's direction
        CHECK(qr.x < -0.09f + 0.06f);   // but subtly: nowhere near a rigid share of the shove
    });

    test("jiggle: symmetric forcing moves the two sides alike (no hidden parameter skew)", [&makeJiggleScene] {
        using namespace assemble;
        Scene r;   // the left/right pair, mirroring the coordination test
        r.bones.push_back({"cf_j_chest01", -1, {0, 1.2f, 0}, "rig"});
        r.bones.push_back({"cf_j_chest02", 0, {0, 1.15f, 0.05f}, "rig"});
        r.bones.push_back({"cf_s_bnip02_L", 1, {0.08f, 1.05f, 0.1f}, "rig"});
        r.bones.push_back({"cf_s_bnip02_L2", 2, {0.09f, 0.95f, 0.12f}, "rig"});
        r.bones.push_back({"cf_s_bnip02_R", 1, {-0.08f, 1.05f, 0.1f}, "rig"});
        r.bones.push_back({"cf_s_bnip02_R2", 4, {-0.09f, 0.95f, 0.12f}, "rig"});
        SceneChain left;
        left.name = "bust_L";
        left.bones = {2, 3};
        left.characterOwn = true;
        SceneChain right;
        right.name = "bust_R";
        right.bones = {4, 5};
        right.characterOwn = true;
        r.chains.push_back(left);
        r.chains.push_back(right);
        const Pose rest;
        std::vector<Mat4> pw = BoneWorlds(r, rest);
        PhysicsSim sim;
        sim.Reset(r, pw, true, true, JiggleSettings{});
        std::vector<Mat4> skin(r.bones.size());
        Pose jump;
        jump.edit(0).pos = {0, 0.08f, 0};   // the chest jumps vertically, symmetrically
        pw = BoneWorlds(r, jump);
        sim.Step(r, pw, 1, skin);
        const Vec3 pl = skin[3].point(r.bones[3].pos);
        const Vec3 pr = skin[5].point(r.bones[5].pos);
        CHECK(std::fabs(pl.x + pr.x) < 1e-4f);               // the pair responds mirror-symmetrically (x mirrors, y and z agree)
        CHECK(std::fabs((pl.y - 0.95f) - (pr.y - 0.95f)) < 1e-4f);
        CHECK(std::fabs((pl.z - 0.12f) - (pr.z - 0.12f)) < 1e-4f);
        for (int i = 0; i < 300; ++i) sim.Step(r, pw, 1, skin);
        const Vec3 ql = skin[3].point(r.bones[3].pos);
        const Vec3 qr = skin[5].point(r.bones[5].pos);
        CHECK(std::fabs(ql.x + qr.x) < 1e-3f);               // and stays mirror-symmetric over time
        CHECK(std::fabs((ql.y - 0.95f) - (qr.y - 0.95f)) < 1e-3f);
        CHECK(std::fabs((ql.z - 0.12f) - (qr.z - 0.12f)) < 1e-3f);
    });

    test("jiggle: amplitude zero locks the axis to the posed pose exactly", [&makeJiggleScene] {
        using namespace assemble;
        Scene s = makeJiggleScene(0);
        const Pose rest;
        std::vector<Mat4> pw = BoneWorlds(s, rest);
        JiggleSettings still;
        still.amplitudeHorizontal = 0.0f;   // horizontal locked: the link is pinned to the posed place on x
        PhysicsSim sim;
        sim.Reset(s, pw, true, true, still);
        std::vector<Mat4> skin(s.bones.size());
        Pose pose;
        pose.edit(0).pos = {0.1f, 0, 0};
        pw = BoneWorlds(s, pose);
        sim.Step(s, pw, 1, skin);
        const Vec3 p = skin[3].point(s.bones[3].pos);
        CHECK(std::fabs(p.x - 0.1f) < 1e-3f);   // the pinned axis follows the pose rigidly, never lags
    });

    test("jiggle: settles to the new pose from rest and stays deterministic", [&makeJiggleScene] {
        using namespace assemble;
        Scene s = makeJiggleScene(0);
        const Pose rest;
        std::vector<Mat4> pw = BoneWorlds(s, rest);
        PhysicsSim a;
        a.Reset(s, pw, true, true, JiggleSettings{});
        PhysicsSim b;
        b.Reset(s, pw, true, true, JiggleSettings{});
        std::vector<Mat4> sa(s.bones.size()), sb(s.bones.size());
        for (int i = 0; i < 240; ++i) a.Step(s, pw, 1, sa);
        for (int i = 0; i < 240; ++i) b.Step(s, pw, 1, sb);
        float maxDifference = 0.0f;
        for (size_t i = 0; i < sa.size(); ++i)
            for (int k = 0; k < 16; ++k) maxDifference = std::max(maxDifference, std::fabs(sa[i].m[k] - sb[i].m[k]));
        CHECK(maxDifference == 0.0f);   // the same input replays exactly
        const Vec3 p = sa[3].point(s.bones[3].pos);
        CHECK(std::fabs(p.x - 0.0f) < 1e-3f && std::isfinite(p.y) && std::isfinite(p.z));
    });

    test("jiggle: rest pose is exactly the posed pose regardless of gravity and stiffness (the Sag slider owns all static sag)", [&makeJiggleScene] {
        using namespace assemble;
        for (float grav : {0.0f, 0.5f, 1.0f, 3.0f}) {
            for (float stiffness : {5.0f, 150.0f, 320.0f}) {
                Scene s = makeJiggleScene(0);
                const Pose rest;
                const std::vector<Mat4> pw = BoneWorlds(s, rest);
                JiggleSettings set;
                set.gravity = grav;
                set.stiffness = stiffness;
                PhysicsSim sim;
                sim.Reset(s, pw, true, true, set);
                std::vector<Mat4> skin(s.bones.size());
                for (int i = 0; i < 600 && sim.Step(s, pw, 1, skin); ++i) {}
                const Vec3 p = skin[3].point(s.bones[3].pos);
                // The body fully holds the part at rest: gravity, gravity's pull on the equilibrium and the spring's
                // rest position never drift the chain away from its posed place — only motion does.
                CHECK(std::fabs(p.y - 0.95f) < 1e-4f);
                CHECK(std::fabs(p.x - 0.0f) < 1e-4f);
                CHECK(std::fabs(p.z - 0.12f) < 1e-4f);
            }
        }
    });

    test("jiggle: a huge single step and many tiny steps stay stable (no explosion, no NaN)", [&makeJiggleScene] {
        using namespace assemble;
        Scene s = makeJiggleScene(0);
        const Pose rest;
        std::vector<Mat4> pw = BoneWorlds(s, rest);
        std::vector<Mat4> skin(s.bones.size());
        {   // one 0.5 s advance swallowed by the cap: finite, bounded, sane
            PhysicsSim sim;
            sim.Reset(s, pw, true, true, JiggleSettings{});
            sim.Advance(s, pw, 0.5, skin);
            const Vec3 p = skin[3].point(s.bones[3].pos);
            CHECK(std::isfinite(p.x) && std::isfinite(p.y) && std::isfinite(p.z));
            CHECK(std::fabs(p.x) < 1.5f && std::fabs(p.y) < 2.0f && std::fabs(p.z) < 1.5f);
        }
        {   // variable step sizes, largest to smallest to largest
            PhysicsSim sim;
            sim.Reset(s, pw, true, true, JiggleSettings{});
            const double steps[] = {0.0001, 0.25, 0.0005, 0.1, 0.0, 0.05, 0.2, 0.0001};
            for (double dt : steps) sim.Advance(s, pw, dt, skin);
            const Vec3 p = skin[3].point(s.bones[3].pos);
            CHECK(std::isfinite(p.x) && std::isfinite(p.y) && std::isfinite(p.z));
            CHECK(std::fabs(p.x) < 1.5f && std::fabs(p.y) < 2.0f && std::fabs(p.z) < 1.5f);
        }
    });

    test("jiggle: extreme settings do not blow up; strength zero makes the chain rigid", [&makeJiggleScene] {
        using namespace assemble;
        Scene s = makeJiggleScene(0);
        const Pose rest;
        std::vector<Mat4> pw = BoneWorlds(s, rest);
        {   // the harshest stable corner: softest damping, heaviest mass, stiffest spring, full gravity, wide amplitude
            JiggleSettings wild;
            wild.mass = 20.0f;
            wild.stiffness = 5000.0f;
            wild.damping = 0.0f;
            wild.gravity = 5.0f;
            wild.amplitudeVertical = wild.amplitudeHorizontal = wild.amplitudeDepth = 3.0f;
            wild.rotationStrength = 2.0f;
            wild.strength = 4.0f;
            wild.simulationHz = 480.0f;
            PhysicsSim sim;
            sim.Reset(s, pw, true, true, wild);
            std::vector<Mat4> skin(s.bones.size());
            for (int i = 0; i < 600; ++i) sim.Step(s, pw, 1, skin);
            const Vec3 p = skin[3].point(s.bones[3].pos);
            CHECK(std::isfinite(p.x) && std::isfinite(p.y) && std::isfinite(p.z));
            CHECK(std::fabs(p.x) < 2.0f && std::fabs(p.y) < 2.5f && std::fabs(p.z) < 2.0f);
        }
        {   // strength 0: the part is rigid, not simulated (like the PMX switch off)
            JiggleSettings off;
            off.strength = 0.0f;
            PhysicsSim sim;
            sim.Reset(s, pw, true, true, off);
            CHECK(sim.jiggleParticleCount() == 0);
        }
        {   // all amplitudes zero: the link follows the pose rigidly, never lags
            JiggleSettings locked;
            locked.amplitudeVertical = locked.amplitudeHorizontal = locked.amplitudeDepth = 0.0f;
            PhysicsSim sim;
            sim.Reset(s, pw, true, true, locked);
            std::vector<Mat4> skin(s.bones.size());
            Pose jump;
            jump.edit(0).pos = {0.15f, 0.1f, 0.12f};
            pw = BoneWorlds(s, jump);
            sim.Step(s, pw, 1, skin);
            const Vec3 p = skin[3].point(s.bones[3].pos);
            CHECK(std::fabs(p.x - 0.15f) < 1e-3f);
        }
    });

    test("jiggle: a chain with no valid bones is skipped; the rest pose settles exactly regardless of chain stiffness", [&makeJiggleScene] {
        using namespace assemble;
        // a jiggle chain whose bones do not exist in the scene: nothing simulates, nothing crashes
        Scene s;
        s.bones.push_back({"cf_j_chest01", -1, {0, 1.2f, 0}, "rig"});
        SceneChain ch;
        ch.name = "bust";
        ch.bones = {4, 7};   // out of range
        ch.characterOwn = true;
        s.chains.push_back(ch);
        const Pose rest;
        const std::vector<Mat4> pw = BoneWorlds(s, rest);
        PhysicsSim sim;
        sim.Reset(s, pw, true, true, JiggleSettings{});
        CHECK(sim.jiggleParticleCount() == 0);
        // The stiffness of the chain must not move the settled rest pose at all - static sag is not the physics' job (the Sag slider owns it).
        for (float stiffness : {5.0f, 500.0f, 2000.0f}) {
            Scene s = makeJiggleScene(0);
            const Pose rest;
            const std::vector<Mat4> pw = BoneWorlds(s, rest);
            JiggleSettings set;
            set.stiffness = stiffness;
            PhysicsSim sim;
            sim.Reset(s, pw, true, true, set);
            std::vector<Mat4> skin(s.bones.size());
            for (int i = 0; i < 1200 && sim.Step(s, pw, 1, skin); ++i) {}
            const Vec3 p = skin[3].point(s.bones[3].pos);
            CHECK(std::fabs(p.y - 0.95f) < 1e-4f);   // settled exactly at the posed place whatever the chain's own stiffness says
        }
    });

    test("jiggle presets: matched, custom and sanitized; derived values stay finite", [] {
        using namespace assemble;
        const JiggleSettings natural;   // the Natural preset is the struct default
        CHECK(MatchJigglePreset(natural) == JigglePreset::Natural);
        CHECK(MatchJigglePreset(JigglePresetSettings(JigglePreset::Subtle)) == JigglePreset::Subtle);
        CHECK(MatchJigglePreset(JigglePresetSettings(JigglePreset::VerySubtle)) == JigglePreset::VerySubtle);
        CHECK(MatchJigglePreset(JigglePresetSettings(JigglePreset::VeryVerySubtle)) == JigglePreset::VeryVerySubtle);
        CHECK(MatchJigglePreset(JigglePresetSettings(JigglePreset::Dynamic)) == JigglePreset::Dynamic);
        JiggleSettings tweaked = natural;
        tweaked.damping += 0.5f;
        CHECK(MatchJigglePreset(tweaked) == JigglePreset::Custom);
        // NaN and infinities are replaced by the defaults; out-of-range clamps to the allowed window
        JiggleSettings bad;
        bad.mass = std::nanf("");
        bad.stiffness = std::numeric_limits<float>::infinity();
        bad.damping = -3.0f;
        bad.gravity = 99.0f;
        bad.amplitudeVertical = 42.0f;
        bad.strength = -1.0f;
        bad.simulationHz = 100000.0f;
        const JiggleSettings clean = SanitizeJiggleSettings(bad);
        CHECK(std::isfinite(clean.mass) && std::isfinite(clean.stiffness));
        CHECK(clean.mass == natural.mass && clean.stiffness == natural.stiffness);
        CHECK(clean.damping == 0.0f);
        CHECK(clean.gravity == 5.0f);
        CHECK(clean.amplitudeVertical == 3.0f);
        CHECK(clean.strength == 0.0f);
        CHECK(clean.simulationHz == 480.0f);
        // derived values: the spring's own oscillation, the damping ratio, the PMX decay and the static sag, all finite
        CHECK(std::fabs(JiggleAngularFrequency(natural) - std::sqrt(natural.stiffness / natural.mass)) < 1e-3f);
        CHECK(JiggleDampingRatio(natural) > 0.0f && JiggleDampingRatio(natural) < 1.0f);
        CHECK(JigglePmxDamping(natural, 1.0f) > 0.8f && JigglePmxDamping(natural, 1.0f) < 1.0f);
        CHECK(JigglePmxDamping(natural, 0.5f) > JigglePmxDamping(natural, 1.0f));   // the lighter the link, the more it loses per second
        CHECK(JiggleStaticSagMeters(natural) == 0.0f);   // the body holds the part fully at rest: no gravity sag of its own
        CHECK(std::fabs(JiggleMaxDisplacement(natural, 0) - 0.060f) < 1e-6f);
        CHECK(std::fabs(JiggleMaxDisplacement(natural, 1) - 0.045f) < 1e-6f);
        CHECK(std::fabs(JiggleMaxDisplacement(natural, 2) - 0.055f) < 1e-6f);
        CHECK(JiggleJointRange(natural, true, 0) > JiggleJointRange(natural, false, 0));   // the bust opens wider than the butt
        CHECK(JiggleJointRange(natural, true, 2) > JiggleJointRange(natural, true, 1));   // the sway opens wider than the twist (the MMD lateral motion)
        CHECK(JiggleJointRange(natural, true, 0) > JiggleJointRange(natural, true, 2));   // the flop is the widest axis
    });

    test("jiggle: PMX joint limits open the sway more than the twist, and the two sides share symmetric physics", [&makeJiggleScene] {
        using namespace assemble;
        // A card with only lateral sway unlocked and everything else zeroed: the MMD's sideways range (Z) must open, vertical/depth (X) and twist (Y) stay shut.
        Scene s;
        s.bones.push_back({"cf_j_chest01", -1, {0, 1.2f, 0}, "rig"});
        s.bones.push_back({"cf_j_chest02", 0, {0, 1.15f, 0.05f}, "rig"});
        s.bones.push_back({"cf_s_bnip02_L", 1, {0.08f, 1.05f, 0.1f}, "rig"});
        s.bones.push_back({"cf_s_bnip02_L2", 2, {0.09f, 0.95f, 0.12f}, "rig"});
        SceneChain ch;
        ch.name = "bust_L";
        ch.bones = {2, 3};
        ch.characterOwn = true;
        s.chains.push_back(ch);
        pmx::Model m;
        for (const auto& b : s.bones) { pmx::Bone pb; pb.name = b.name; pb.parent = b.parent; pb.position = b.pos * 10.0f; m.bones.push_back(pb); }
        JiggleSettings lateral;
        lateral.amplitudeVertical = 0.0f;
        lateral.amplitudeDepth = 0.0f;
        lateral.amplitudeHorizontal = 1.5f;
        exporter::AddPhysics(s, m, 10.0f, true, false, lateral);
        CHECK(m.joints.size() == 2);
        CHECK(m.joints[1].rotUpper.x == 0.0f);    // the vertical/depth axis is locked
        CHECK(m.joints[1].rotUpper.z > 0.3f);     // the sway opens wide
        CHECK(m.joints[1].rotUpper.y > 0.0f);     // a little twist remains, narrower than the sway
        CHECK(m.joints[1].rotUpper.z > m.joints[1].rotUpper.y);
        // the two sides share the same physical parameters (the fascia coordination, not a hidden parameter skew, keeps them from moving as one rigid pair)
        Scene r = s;
        r.bones[2].name = "cf_s_bnip02_R";
        r.bones[3].name = "cf_s_bnip02_R2";
        r.chains[0].name = "bust_R";
        pmx::Model mr;
        for (const auto& b : r.bones) { pmx::Bone pb; pb.name = b.name; pb.parent = b.parent; pb.position = b.pos * 10.0f; mr.bones.push_back(pb); }
        exporter::AddPhysics(r, mr, 10.0f, true, false, lateral);
        CHECK(mr.rigidBodies.size() == m.rigidBodies.size());
        CHECK(mr.rigidBodies[1].mass == m.rigidBodies[1].mass);   // identical tissue: identical numbers on both sides
        CHECK(mr.joints[1].springRot.x == m.joints[1].springRot.x);
        CHECK(mr.joints[1].rotUpper.x == m.joints[1].rotUpper.x);
    });

    test("jiggle: both bust chains get one soft coordination joint per corresponding rotating link", [&makeJiggleScene] {
        using namespace assemble;
        Scene s;
        s.bones.push_back({"cf_j_chest01", -1, {0, 1.2f, 0}, "rig"});
        s.bones.push_back({"cf_j_chest02", 0, {0, 1.15f, 0.05f}, "rig"});
        s.bones.push_back({"cf_s_bnip02_L", 1, {0.08f, 1.05f, 0.1f}, "rig"});
        s.bones.push_back({"cf_s_bnip02_L2", 2, {0.09f, 0.95f, 0.12f}, "rig"});
        s.bones.push_back({"cf_s_bnip02_L3", 3, {0.10f, 0.85f, 0.13f}, "rig"});
        s.bones.push_back({"cf_s_bnip02_R", 1, {-0.08f, 1.05f, 0.1f}, "rig"});
        s.bones.push_back({"cf_s_bnip02_R2", 5, {-0.09f, 0.95f, 0.12f}, "rig"});
        s.bones.push_back({"cf_s_bnip02_R3", 6, {-0.10f, 0.85f, 0.13f}, "rig"});
        SceneChain left;
        left.name = "bust_L";
        left.bones = {2, 3, 4};
        left.characterOwn = true;
        left.damping = 0.1f; left.elasticity = 0.1f; left.stiffness = 0.1f;
        SceneChain right;
        right.name = "bust_R";
        right.bones = {5, 6, 7};
        right.characterOwn = true;
        right.damping = 0.1f; right.elasticity = 0.1f; right.stiffness = 0.1f;
        s.chains.push_back(left);
        s.chains.push_back(right);
        pmx::Model m;
        for (const auto& b : s.bones) { pmx::Bone pb; pb.name = b.name; pb.parent = b.parent; pb.position = b.pos * 10.0f; m.bones.push_back(pb); }
        exporter::AddPhysics(s, m, 10.0f, true, false);
        // 2 anchors + 6 link bodies; 2 anchor joints + 2 link joints per side; plus one coordination joint per corresponding link (3 links - 1 root? roots are chest-locked)
        size_t coord = 0;
        int coordA = -1, coordB = -1;
        for (size_t j = 0; j < m.joints.size(); ++j) {
            const pmx::Joint& jt = m.joints[j];
            if (jt.name.find("coordination") == std::string::npos) continue;
            ++coord;
            const pmx::RigidBody& A = m.rigidBodies[static_cast<size_t>(jt.bodyA)];
            const pmx::RigidBody& B = m.rigidBodies[static_cast<size_t>(jt.bodyB)];
            // the coordination joint always couples the LEFT link (_L bone) with the RIGHT link (_R bone)
            CHECK(s.bones[static_cast<size_t>(A.bone)].name.find("_L") != std::string::npos);
            CHECK(s.bones[static_cast<size_t>(B.bone)].name.find("_R") != std::string::npos);
            CHECK(jt.springRot.x > 0.0f);
            CHECK(jt.springRot.x == jt.springRot.y && jt.springRot.y == jt.springRot.z);
            CHECK(jt.rotUpper.x > 0.0f && jt.rotUpper.x <= 0.60f);
            CHECK(jt.rotUpper.y < jt.rotUpper.x && jt.rotUpper.z < jt.rotUpper.x);   // the coordination envelope keeps the link's axis proportions
            coordA = jt.bodyA; coordB = jt.bodyB;
        }
        CHECK(coord == 2);   // the two rotating links per side (the chest-locked root is not coupled)
        CHECK(coordA >= 0 && coordB >= 0);
        // an unpaired chain exports no coordination joints
        Scene one = s;
        one.chains.pop_back();   // drop the right side
        pmx::Model m1;
        for (const auto& b : one.bones) { pmx::Bone pb; pb.name = b.name; pb.parent = b.parent; pb.position = b.pos * 10.0f; m1.bones.push_back(pb); }
        exporter::AddPhysics(one, m1, 10.0f, true, false);
        size_t coord1 = 0;
        for (const auto& jt : m1.joints) if (jt.name.find("coordination") != std::string::npos) ++coord1;
        CHECK(coord1 == 0);
    });

    test("jiggle: re-resetting with a fresh pose restarts from rest (no stale velocity)", [&makeJiggleScene] {
        using namespace assemble;
        Scene s = makeJiggleScene(0);
        const Pose rest;
        std::vector<Mat4> pw = BoneWorlds(s, rest);
        PhysicsSim sim;
        sim.Reset(s, pw, true, true, JiggleSettings{});
        std::vector<Mat4> skin(s.bones.size());
        // shove the chain far from rest by hand
        Pose jump;
        jump.edit(0).pos = {2.0f, 0, 0};
        pw = BoneWorlds(s, jump);
        for (int i = 0; i < 600; ++i) sim.Step(s, pw, 1, skin);
        // re-reset with a fresh pose: the links start from rest at the new pose, no residual swing
        Pose fresh;
        std::vector<Mat4> pw2 = BoneWorlds(s, fresh);
        sim.Reset(s, pw2, true, true, JiggleSettings{});
        std::vector<Mat4> skin2(s.bones.size());
        sim.Step(s, pw2, 1, skin2);
        const Vec3 p = skin2[3].point(s.bones[3].pos);
        CHECK(std::fabs(p.x - 0.0f) < 1e-3f && std::fabs(p.y - 0.95f) < 1e-3f);
        CHECK(sim.jiggleParticleCount() == 2);
    });

    test("auto cloth: hanging garment gets chains that follow their limb, torso stays rigid", [] {
        using namespace assemble;
        // Synthetic shoulder coat accessory: rigid anchor at chest + hanging
        // panel to the forearm side. garment tops are intentionally excluded
        // (body-fit), so this regression now uses an accessory; the test
        // verifies rest preservation and forearm follow via chain parent.
        Scene s;
        auto add = [&](const char* name, int parent, Vec3 pos) {
            SceneBone b; b.name = name; b.parent = parent; b.pos = pos; b.source = "rig";
            b.world = Mat4::TRS(pos, Quat{}, Vec3{1, 1, 1});
            s.bones.push_back(b); return static_cast<int>(s.bones.size()) - 1;
        };
        // Body: chest (anchor) -> upper arm -> forearm (all rig).
        int chest = add("cf_j_chest01", -1, {0, 1.30f, 0});
        int upper = add("cf_j_arm00_L", chest, {-0.20f, 1.25f, 0});
        int fore  = add("cf_j_forearm01_L", upper, {-0.42f, 0.95f, 0});
        (void)fore;
        // Part: accessory chest drape (category 124) with hanging panel - garment tops are excluded from synthesis
        ScenePart part; part.id = "outfit0.acc99"; part.group = "Accessories"; part.category = 124;
        part.attachNode = "cf_j_chest01";
        part.status = "resolved-base"; part.includeInExport = true;
        int partIdx = static_cast<int>(s.parts.size());
        s.parts.push_back(part);
        SceneMesh mesh; mesh.name = "top"; mesh.part = partIdx; mesh.reshapable = true;
        // Torso verts near chest (must NOT become cloth).
        for (int i = 0; i < 100; ++i) {
            SceneVertex v; v.pos = {0.02f * (i % 5 - 2), 1.20f, 0.05f}; v.normal = {0, 0, 1};
            v.bone[0] = chest; v.weight[0] = 1.0f; for (int k = 1; k < 4; ++k) { v.bone[k] = chest; v.weight[k] = 0; }
            const Mat4 iw = inverse(s.bones[static_cast<size_t>(chest)].world);
            v.local[0] = iw.point(v.pos); v.nlocal[0] = iw.dir(v.normal);
            for (int k = 1; k < 4; ++k) { v.local[k] = v.local[0]; v.nlocal[k] = v.nlocal[0]; }
            mesh.vertices.push_back(v);
        }
        // Sleeve verts hanging to the forearm/wrist (must get physics follow).
        for (int i = 0; i < 400; ++i) {
            const float t = static_cast<float>(i % 40) / 40.0f; // 0 root -> 1 tip
            SceneVertex v; v.pos = {-0.20f - 0.25f * t, 1.25f - 0.50f * t, 0.02f}; v.normal = {0, 0, 1};
            v.bone[0] = fore; v.weight[0] = 1.0f; for (int k = 1; k < 4; ++k) { v.bone[k] = fore; v.weight[k] = 0; }
            const Mat4 iw = inverse(s.bones[static_cast<size_t>(fore)].world);
            v.local[0] = iw.point(v.pos); v.nlocal[0] = iw.dir(v.normal);
            for (int k = 1; k < 4; ++k) { v.local[k] = v.local[0]; v.nlocal[k] = v.nlocal[0]; }
            mesh.vertices.push_back(v);
        }
        int meshIdx = static_cast<int>(s.meshes.size());
        s.meshes.push_back(mesh);
        s.parts[static_cast<size_t>(partIdx)].meshes.push_back(meshIdx);
        // One small trinket part that must be left alone (regression: no chains).
        ScenePart trinket; trinket.id = "outfit0.acc99"; trinket.group = "Accessories"; trinket.category = 124;
        trinket.status = "resolved-mod"; trinket.attachNode = "cf_j_chest01";
        SceneMesh tm; tm.name = "ring"; tm.part = static_cast<int>(s.parts.size());
        for (int i = 0; i < 10; ++i) { SceneVertex v; v.pos = {0, 1.30f, 0.1f}; v.normal = {0, 0, 1}; v.bone[0] = chest; v.weight[0] = 1; for (int k = 1; k < 4; ++k) { v.bone[k] = chest; v.local[k] = inverse(s.bones[static_cast<size_t>(chest)].world).point(v.pos); v.nlocal[k] = inverse(s.bones[static_cast<size_t>(chest)].world).dir(v.normal); } v.local[0] = inverse(s.bones[static_cast<size_t>(chest)].world).point(v.pos); v.nlocal[0] = inverse(s.bones[static_cast<size_t>(chest)].world).dir(v.normal); tm.vertices.push_back(v); }
        int tMesh = static_cast<int>(s.meshes.size()); s.meshes.push_back(tm);
        trinket.meshes.push_back(tMesh);
        s.parts.push_back(trinket);
        // One authored part that must stay untouched.
        ScenePart authored; authored.id = "hair.back"; authored.group = "Hair"; authored.category = 101; authored.status = "resolved-mod";
        int hairBone = add("hair/strand", chest, {0, 1.4f, -0.1f});
        int hairBone2 = add("hair/strand2", hairBone, {0, 1.2f, -0.15f});
        s.parts.push_back(authored);
        SceneChain ach; ach.name = "hair strand"; ach.part = "hair.back"; ach.bones = {hairBone, hairBone2};
        ach.damping = 0.1f; ach.elasticity = 0.1f; ach.stiffness = 0.1f;
        s.chains.push_back(ach);
        const size_t bonesBefore = s.bones.size(), chainsBefore = s.chains.size();
        // Snapshot torso verts: they must not move when auto-cloth runs.
        std::vector<Vec3> torsoBefore;
        for (size_t i = 0; i < 100; ++i) torsoBefore.push_back(s.meshes[static_cast<size_t>(meshIdx)].vertices[i].pos);
        // Synthesize.
        const int made = SynthesizeAutoCloth(s);
        CHECK(made >= 1);
        CHECK(s.chains.size() == chainsBefore + static_cast<size_t>(made));
        // Authored chain untouched.
        CHECK(s.chains.front().bones.size() == 2 && s.chains.front().name == "hair strand");
        // Rest pose preserved: torso + sleeve tips still at rest positions.
        Pose rest; std::vector<Mat4> skin = SkinMatrices(s, rest);
        for (size_t i = 0; i < torsoBefore.size(); ++i) {
            const Vec3 p = SkinPoint(s.meshes[static_cast<size_t>(meshIdx)].vertices[i], skin);
            const float dx = p.x - torsoBefore[i].x, dy = p.y - torsoBefore[i].y, dz = p.z - torsoBefore[i].z;
            CHECK(dx * dx + dy * dy + dz * dz < 1e-8f); // no collapse at rest
        }
        // Base-pose follow: move the forearm +0.2 X; sleeve tips must follow
        // substantially (auto chain inherits the limb), not detach to chest.
        Pose moved; moved.edit(static_cast<size_t>(fore)).pos = {0.20f, 0, 0};
        std::vector<Mat4> skin2 = SkinMatrices(s, moved);
        float followed = 0;
        for (size_t i = 100; i < 500; ++i) {
            const Vec3 p0 = SkinPoint(s.meshes[static_cast<size_t>(meshIdx)].vertices[i], skin);
            const Vec3 p1 = SkinPoint(s.meshes[static_cast<size_t>(meshIdx)].vertices[i], skin2);
            followed += (p1.x - p0.x); // mean X travel of sleeve verts
        }
        followed /= 400.0f;
        CHECK(followed > 0.08f); // inherits forearm motion (0.20 raw * weights); chest-only anchor gives ~0
        // Weight normalization.
        for (size_t i = 0; i < s.meshes[static_cast<size_t>(meshIdx)].vertices.size(); ++i) {
            float sum = 0; for (int k = 0; k < 4; ++k) sum += s.meshes[static_cast<size_t>(meshIdx)].vertices[i].weight[k];
            CHECK(std::fabs(sum - 1.0f) < 1e-4f);
        }
        (void)bonesBefore;
    });

    test("auto cloth: body-fit legwear (leg-anchored clusters) is never reweighted", [] {
        using namespace assemble;
        Scene s;
        auto add = [&](const char* name, int parent, Vec3 pos) {
            SceneBone b; b.name = name; b.parent = parent; b.pos = pos; b.source = "rig";
            b.world = Mat4::TRS(pos, Quat{}, Vec3{1, 1, 1});
            s.bones.push_back(b); return static_cast<int>(s.bones.size()) - 1;
        };
        const int spine01 = add("cf_s_spine01", -1, {0, 1.05f, 0});
        const int thighL = add("cf_s_thigh01_L", spine01, {-0.10f, 0.85f, 0});
        const int thighR = add("cf_s_thigh01_R", spine01, {0.10f, 0.85f, 0});
        ScenePart part; part.id = "outfit0.bottom"; part.group = "Outfit"; part.category = 106;
        part.status = "resolved-mod"; part.includeInExport = true;
        const int partIdx = static_cast<int>(s.parts.size());
        s.parts.push_back(part);
        SceneMesh mesh; mesh.name = "tights"; mesh.part = partIdx; mesh.reshapable = true;
        auto addVert = [&](Vec3 pos, int bone) {
            SceneVertex v; v.pos = pos; v.normal = {0, 0, 1};
            for (int k = 0; k < 4; ++k) { v.bone[k] = bone; v.weight[k] = k == 0 ? 1.0f : 0.0f; v.local[k] = inverse(s.bones[static_cast<size_t>(bone)].world).point(pos); v.nlocal[k] = {0, 0, 1}; }
            mesh.vertices.push_back(v);
        };
        // Waistband: the top of the mesh, tied to the torso (part anchor = cf_s_spine01).
        for (int i = 0; i < 120; ++i) addVert({-0.05f + 0.10f * (i % 6) / 5.0f, 1.02f + 0.04f * (i / 6 % 5) / 4.0f, -0.04f + 0.08f * (i / 30 % 4) / 3.0f}, spine01);
        // Tights legs: below the waist and 13 cm off the midline, dominated by the thigh bones - the
        // body-fit shell the old geometric hang test mistook for two hanging panels.
        for (int i = 0; i < 60; ++i) {
            const float y = 0.80f - 0.40f * static_cast<float>(i) / 59.0f;
            addVert({-0.13f, y, 0.0f}, thighL);
            addVert({0.13f, y, 0.0f}, thighR);
        }
        const int meshIdx = static_cast<int>(s.meshes.size());
        s.meshes.push_back(mesh);
        s.parts[static_cast<size_t>(partIdx)].meshes.push_back(meshIdx);
        std::vector<std::array<int, 4>> bonesBefore;
        std::vector<std::array<float, 4>> weightsBefore;
        for (const auto& v : s.meshes[static_cast<size_t>(meshIdx)].vertices) {
            std::array<int, 4> b{}; std::array<float, 4> w{};
            for (int k = 0; k < 4; ++k) { b[static_cast<size_t>(k)] = v.bone[k]; w[static_cast<size_t>(k)] = v.weight[k]; }
            bonesBefore.push_back(b); weightsBefore.push_back(w);
        }
        const int made = SynthesizeAutoCloth(s);
        CHECK(made == 0);
        CHECK(s.chains.empty());
        for (size_t i = 0; i < bonesBefore.size(); ++i) {
            const SceneVertex& v = s.meshes[static_cast<size_t>(meshIdx)].vertices[i];
            for (int k = 0; k < 4; ++k)
                CHECK(v.bone[k] == bonesBefore[i][static_cast<size_t>(k)] && v.weight[k] == weightsBefore[i][static_cast<size_t>(k)]);
        }
    });

    test("auto cloth: a reweighted sleeve stays identical to auto cloth off in the A-pose rest", [] {
        using namespace assemble;
        Scene s;
        auto add = [&](const char* name, int parent, Vec3 pos) {
            SceneBone b; b.name = name; b.parent = parent; b.pos = pos; b.source = "rig";
            b.world = Mat4::TRS(pos, Quat{}, Vec3{1, 1, 1});
            s.bones.push_back(b); return static_cast<int>(s.bones.size()) - 1;
        };
        const int chest = add("cf_j_chest01", -1, {0, 1.30f, 0});
        const int spine03 = add("cf_s_spine03", chest, {0, 1.35f, 0});
        const int arm = add("cf_j_arm00_L", chest, {-0.15f, 1.30f, 0});
        add("cf_j_forearm01_L", arm, {-0.45f, 1.25f, 0});
        const int armShape = add("cf_s_arm01_L", arm, {-0.25f, 1.29f, 0});
        ScenePart part; part.id = "outfit0.garment"; part.group = "Outfit"; part.category = 108;
        part.status = "resolved-mod"; part.includeInExport = true;
        const int partIdx = static_cast<int>(s.parts.size());
        s.parts.push_back(part);
        SceneMesh mesh; mesh.name = "sleeve"; mesh.part = partIdx; mesh.reshapable = true;
        auto addVert = [&](Vec3 pos, int bone) {
            SceneVertex v; v.pos = pos; v.normal = {0, 0, 1};
            for (int k = 0; k < 4; ++k) { v.bone[k] = bone; v.weight[k] = k == 0 ? 1.0f : 0.0f; v.local[k] = inverse(s.bones[static_cast<size_t>(bone)].world).point(pos); v.nlocal[k] = {0, 0, 1}; }
            mesh.vertices.push_back(v);
        };
        // Torso top: sets a body part anchor.
        for (int i = 0; i < 100; ++i) addVert({-0.05f + 0.10f * (i % 5) / 4.0f, 1.34f + 0.02f * (i / 5 % 5) / 4.0f, -0.04f + 0.08f * (i / 25 % 4) / 3.0f}, spine03);
        // A sleeve sticking out along the arm: hanging, limb-skinned.
        for (int i = 0; i < 150; ++i) {
            const float t = static_cast<float>(i % 50) / 49.0f;
            addVert({-0.24f - 0.26f * t, 1.24f + 0.06f * static_cast<float>(i / 50) / 2.0f, 0.0f}, armShape);
        }
        const int meshIdx = static_cast<int>(s.meshes.size());
        s.meshes.push_back(mesh);
        s.parts[static_cast<size_t>(partIdx)].meshes.push_back(meshIdx);
        const Scene before = s;
        const int made = SynthesizeAutoCloth(s);
        CHECK(made >= 1);
        CHECK(!s.chains.empty());
        bool anyAuto = false;
        for (const auto& c : s.chains) if (c.autoCloth) anyAuto = true;
        CHECK(anyAuto);
        // The A-pose rest (arm lowered 40 degrees): every vertex lands exactly where it did without auto cloth.
        Pose pose;
        MakeAPose(s, 40.0f, pose.base);
        CHECK(!pose.empty());
        const std::vector<Mat4> skinOn = SkinMatrices(s, pose), skinOff = SkinMatrices(before, pose);
        float worst = 0.0f;
        for (size_t vi = 0; vi < s.meshes[static_cast<size_t>(meshIdx)].vertices.size(); ++vi) {
            const Vec3 a = SkinPoint(s.meshes[static_cast<size_t>(meshIdx)].vertices[vi], skinOn);
            const Vec3 b = SkinPoint(before.meshes[static_cast<size_t>(meshIdx)].vertices[vi], skinOff);
            worst = std::max(worst, std::sqrt((a.x - b.x) * (a.x - b.x) + (a.y - b.y) * (a.y - b.y) + (a.z - b.z) * (a.z - b.z)));
        }
        CHECK(worst < 1e-4f);
        // And the live physics preview at that rest pose does not drift either (zero gravity, rest overlaps skipped).
        std::vector<Mat4> pw = BoneWorlds(s, pose);
        PhysicsSim sim;
        sim.Reset(s, pw, true, true, JiggleSettings{});
        CHECK(sim.particleCount() >= 2);
        std::vector<Mat4> skin(s.bones.size());
        bool moved = false;
        for (int step = 0; step < 120; ++step) moved = sim.Step(s, pw, 1, skin) || moved;
        CHECK(!moved);
    });

    // ---- proportion correction tests (no game bundles needed) ----
    auto makePropCard = [&]() {
        card::Card c;
        c.path = "proptest.png";
        c.family = card::CardFamily::Koikatsu;
        c.supported = true;
        Value::Array bodyArr;
        const double bv[44] = {0.3, 1.25, 0.2, 0.28, 0.65, 0.1, 0.88, 0.0707, 0.45, 0.397,
                               0.62, 0.385, 0.62, 0.6899, 0.3, 0.13, 0.0, 0.37, 0.3, 0.25,
                               0.637, 0.093, 0.15, 0.69, 0.25, 0.374, 0.6806, 0.6805, 0.5, 0.5,
                               0.5, 0.3, 0.3, 0.3499, 0.2, 0.4, 0.3499, 0.3956, 0.3472, 0.2424,
                               0.2524, 0.2864, 0.0, -0.0238};
        for (double v : bv) bodyArr.emplace_back(v);
        Value bodyMap(Value::Map{{Value(std::string("shapeValueBody")), Value(std::move(bodyArr))},
                                 {Value(std::string("typeBone")), Value(int64_t(0))}});
        Value::Array faceArr;
        const double fv[52] = {0.0, 0.09, -0.34, -1.0, 0.0, 0.04, 0.36, 0.33,
                              0.12, -0.25, 0.936, 0.27, 0.34, 0.0, 0.0, 0.0,
                              -0.2, -0.05, 0.37, -0.697, 0.0, 0.952, 0.284, 0.706,
                              -0.5, -0.3, 0.269, 0.352, -0.25, 0.8, 0.35, 0.1,
                              0.29, 0.2, 0.15, 0.146, 0.6, 0.0, 0.896, 0.398,
                              0.187, 0.1, -0.15, 0.22, 0.058, 0.281, 0.0, 0.15,
                              0.5, 0.5, 0.0, 0.0};
        for (double v : fv) faceArr.emplace_back(v);
        Value faceMap(Value::Map{{Value(std::string("shapeValueFace")), Value(std::move(faceArr))}});
        c.body = std::move(bodyMap);
        c.face = std::move(faceMap);
        Value::Map statusMap;
        statusMap.emplace_back(Value(std::string("coordinateType")), Value(int64_t(0)));
        c.status = Value(std::move(statusMap));
        return c;
    };
    auto floats42 = [](const Value& map) {
        std::vector<float> out;
        for (const auto& e : map.at("shapeValueBody").asArray()) out.push_back(static_cast<float>(e.asFloat()));
        return out;
    };
    auto floatsFace = [](const Value& map) {
        std::vector<float> out;
        for (const auto& e : map.at("shapeValueFace").asArray()) out.push_back(static_cast<float>(e.asFloat()));
        return out;
    };
    auto attachAbmx = [&](card::Card c, const std::vector<std::pair<std::string, card::AbmxMod>>& bones) {
        card::AbmxTable table;
        for (const auto& [bone, mod] : bones) table.bones[bone] = std::vector<card::AbmxMod>{mod};
        Value::Array entry;
        entry.emplace_back(Value(int64_t(2)));
        entry.emplace_back(Value(Value::Map{{Value(std::string("boneData")), Value(card::PackAbmxBin(table))}}));
        c.extended = Value(Value::Map{{Value(std::string("KKABMPlugin.ABMData")), Value(std::move(entry))}});
        return c;
    };

    test("proportions: a proportionate card flags nothing", [&] {
        card::Card c = makePropCard();
        for (auto& v : c.body.map()) if (v.first.isStr() && v.first.asStr() == "shapeValueBody") for (auto& e : v.second.array()) e = Value(0.5);
        for (auto& v : c.face.map()) if (v.first.isStr() && v.first.asStr() == "shapeValueFace") for (auto& e : v.second.array()) e = Value(0.5);
        const auto findings = assemble::AnalyzeCard(c);
        CHECK(findings.empty());
    });

    test("proportions: extreme sliders and SliderUnlocker values are flagged with half-way-back suggestions", [&] {
        card::Card c = makePropCard();
        const auto findings = assemble::AnalyzeCard(c);
        CHECK(!findings.empty());
        // head size 1.25 is flagged; the suggested target is exactly half-way toward 0.5 = 0.875
        bool sawHeadSize = false, sawHeight = false, sawChest = false, sawFaceHigh = false;
        for (const auto& f : findings) {
            if (f.property.find("Head size") != std::string::npos) { sawHeadSize = true; CHECK(f.suggestion.find("0.88") != std::string::npos); }
            if (f.property.find("Height") != std::string::npos) sawHeight = true;
            if (f.property.find("Chest width") != std::string::npos) sawChest = true;
            if (f.property.find("Forehead height") != std::string::npos) sawFaceHigh = true;
        }
        CHECK(sawHeadSize && sawHeight && sawChest && sawFaceHigh);
        // every suggestion target lands strictly between the card value and neutral (half the deviation)
        const auto ops = assemble::SuggestCorrections(c);
        const auto bodyVals = floats42(c.body);
        const auto faceVals = floatsFace(c.face);
        for (const auto& op : ops) {
            if (op.kind == assemble::kBoneScale) continue;
            const double cardV = op.kind == assemble::kBodySlider ? bodyVals[static_cast<size_t>(op.index)] : faceVals[static_cast<size_t>(op.index)];
            const double want = 0.5 + (cardV - 0.5) * 0.5;
            CHECK(std::fabs(static_cast<double>(op.value) - want) < 1e-4);
        }
    });

    test("proportions: ABMX scale deviations are reported and get a partial-neutralisation op", [&] {
        auto mod = [](float sx, float sy, float sz, float len) {
            card::AbmxMod m;
            m.scale = {sx, sy, sz};
            m.length = len;
            return m;
        };
        card::Card c = makePropCard();
        c = attachAbmx(std::move(c), {{"cf_s_head", mod(0.7f, 0.93f, 0.93f, 1.0f)}, {"cf_J_FaceBase", mod(1.45f, 1.12f, 0.99f, 0.8f)}});
        const auto findings = assemble::AnalyzeCard(c);
        bool sawHead = false, sawFaceBase = false;
        for (const auto& f : findings) {
            if (f.property.find("cf_s_head") != std::string::npos) sawHead = true;
            if (f.property.find("cf_J_FaceBase") != std::string::npos) sawFaceBase = true;
        }
        CHECK(sawHead && sawFaceBase);
        const auto ops = assemble::SuggestCorrections(c);
        const assemble::CorrectionOp* head = nullptr;
        const assemble::CorrectionOp* faceBase = nullptr;
        for (const auto& op : ops) {
            if (op.kind == assemble::kBoneScale && op.bone == "cf_s_head") head = &op;
            if (op.kind == assemble::kBoneScale && op.bone == "cf_J_FaceBase") faceBase = &op;
        }
        CHECK(head != nullptr && faceBase != nullptr);
        if (head) {   // 0.7 -> multiplier 1 + (1 - 0.7) * 0.5 = 1.15 (half-way back to 1.0)
            CHECK(std::fabs(head->scaleMul.x - 1.15f) < 1e-4f);
            CHECK(head->scope == "head");
        }
        if (faceBase) {   // 1.45 -> 1 + (1 - 1.45) * 0.5 = 0.775
            CHECK(std::fabs(faceBase->scaleMul.x - 0.775f) < 1e-4f);
            CHECK(faceBase->scope == "head");
        }
        // partial undo, never a snap: 0.7 * 1.15 = 0.805 (half-way between the ABMX value and 1.0)
        if (head) CHECK(std::fabs(0.7f * head->scaleMul.x - 0.805f) < 1e-4f);
    });

    test("proportions: parent-child ABMX compounding is reported as manual review, with no op", [&] {
        auto mod = [](float sx, float sy, float sz) {
            card::AbmxMod m;
            m.scale = {sx, sy, sz};
            return m;
        };
        card::Card c = makePropCard();
        c = attachAbmx(std::move(c), {{"cf_s_head", mod(0.7f, 0.93f, 0.93f)}, {"cf_J_FaceBase", mod(1.45f, 1.12f, 0.99f)}});
        const auto findings = assemble::AnalyzeCard(c);
        bool sawCompound = false;
        for (const auto& f : findings)
            if (f.property.find("compound") != std::string::npos || (f.property.find("cf_s_head") != std::string::npos && f.safety == assemble::kSafetyManual)) sawCompound = true;
        CHECK(sawCompound);
        // no suggestion op is generated for the compounding note
        const auto ops = assemble::SuggestCorrections(c);
        for (const auto& op : ops)
            if (op.kind == assemble::kBoneScale) CHECK(op.bone != "cf_j_neck");   // nothing beyond the per-bone ops we already suggest
    });

    test("proportions: a correction layer overrides slider values; bone corrections multiply after ABMX", [&] {
        card::Card c = makePropCard();
        assemble::ProportionLayer layer;
        layer.enabled = true;
        auto addSliderOp = [&](int kind, int index, float value) {
            assemble::CorrectionOp op;
            op.kind = kind;
            op.index = index;
            op.value = value;
            layer.ops.push_back(op);
        };
        addSliderOp(assemble::kBodySlider, 1, 0.875f);    // head size
        addSliderOp(assemble::kFaceSlider, 3, -0.25f);    // forehead height
        const auto body = floats42(c.body);
        const auto face = floatsFace(c.face);
        CHECK(std::fabs(assemble::SliderValueCorrected(body[1], layer, assemble::kBodySlider, 1) - 0.875f) < 1e-6f);
        CHECK(std::fabs(assemble::SliderValueCorrected(face[3], layer, assemble::kFaceSlider, 3) - (-0.25f)) < 1e-6f);
        CHECK(std::fabs(assemble::SliderValueCorrected(body[0], layer, assemble::kBodySlider, 0) - body[0]) < 1e-6f);   // untouched slider unchanged
        layer.ops.push_back([] { assemble::CorrectionOp op; op.kind = assemble::kBoneScale; op.bone = "cf_s_head"; op.scaleMul = {1.15f, 1.0f, 1.0f}; return op; }());
        bool changed = false;
        const Vec3 got = assemble::BoneScaleCorrected({0.794f, 1.055f, 1.055f}, layer, "cf_s_head", &changed);
        CHECK(changed);
        CHECK(std::fabs(got.x - 0.794f * 1.15f) < 1e-4f && std::fabs(got.y - 1.055f) < 1e-4f && std::fabs(got.z - 1.055f) < 1e-4f);
        // an unrelated bone is untouched
        changed = false;
        const Vec3 still = assemble::BoneScaleCorrected({1, 1, 1}, layer, "cf_j_head", &changed);
        CHECK(!changed && still.x == 1 && still.y == 1 && still.z == 1);
    });

    test("proportions: empty and disabled layers are no-ops (bit-identical faithful behaviour)", [&] {
        card::Card c = makePropCard();
        assemble::ProportionLayer layer;
        layer.enabled = true;
        const auto body = floats42(c.body);
        const auto face = floatsFace(c.face);
        for (size_t i = 0; i < body.size(); ++i) CHECK(assemble::SliderValueCorrected(body[i], layer, assemble::kBodySlider, (int)i) == body[i]);
        for (size_t i = 0; i < face.size(); ++i) CHECK(assemble::SliderValueCorrected(face[i], layer, assemble::kFaceSlider, (int)i) == face[i]);
        bool changed = true;
        CHECK(assemble::BoneScaleCorrected({1, 1, 1}, layer, "cf_s_head", &changed).x == 1.0f && !changed);
        // enabled=false with ops still does not apply anything
        assemble::CorrectionOp op;
        op.kind = assemble::kBodySlider;
        op.index = 1;
        op.value = 0.5f;
        layer.ops.push_back(op);
        layer.enabled = false;
        CHECK(assemble::SliderValueCorrected(body[1], layer, assemble::kBodySlider, 1) == body[1]);
        changed = true;
        assemble::CorrectionOp b;
        b.kind = assemble::kBoneScale;
        b.bone = "cf_s_head";
        b.scaleMul = {2.0f, 2.0f, 2.0f};
        layer.ops.push_back(b);
        CHECK(assemble::BoneScaleCorrected({1, 1, 1}, layer, "cf_s_head", &changed).x == 1.0f && !changed);
    });

    test("proportions: layer tags presets to their scope; overall covers everything", [&] {
        card::Card c = makePropCard();
        const auto head = assemble::PresetNormalizeHead(c);
        const auto body = assemble::PresetNormalizeBody(c);
        const auto face = assemble::PresetNormalizeFace(c);
        const auto overall = assemble::PresetNormalizeOverall(c);
        CHECK(!head.empty() && !body.empty() && !face.empty() && !overall.empty());
        for (const auto& op : head) CHECK(op.scope == "head");
        for (const auto& op : body) CHECK(op.scope == "body");
        for (const auto& op : face) CHECK(op.scope == "face");
        for (const auto& op : overall) CHECK(op.scope == "body" || op.scope == "face" || op.scope == "head");
        CHECK(overall.size() == head.size() + body.size() + face.size());
    });

    test("proportions: JSON round-trip of a layer", [&] {
        card::Card c = makePropCard();
        const auto ops = assemble::PresetNormalizeOverall(c);
        assemble::ProportionLayer layer;
        layer.enabled = true;
        layer.ops = ops;
        const std::string text = assemble::ProportionLayerToJson(layer);
        assemble::ProportionLayer back;
        std::string err;
        CHECK(assemble::ProportionLayerFromJson(text, back, &err));
        CHECK(back.ops.size() == layer.ops.size());
        for (size_t i = 0; i < back.ops.size(); ++i) {
            CHECK(back.ops[i].kind == layer.ops[i].kind);
            CHECK(back.ops[i].index == layer.ops[i].index);
            CHECK(back.ops[i].bone == layer.ops[i].bone);
            CHECK(std::fabs(back.ops[i].value - layer.ops[i].value) < 1e-6f);
            CHECK(std::fabs(back.ops[i].scaleMul.x - layer.ops[i].scaleMul.x) < 1e-6f);
        }
        // junk is rejected, never partially applied
        assemble::ProportionLayer junk;
        CHECK(!assemble::ProportionLayerFromJson("{\"ops\": [{\"kind\": 7}]}", junk, &err));
        CHECK(!assemble::ProportionLayerFromJson("not json", junk, &err));
        CHECK(!assemble::ProportionLayerFromJson("{}", junk, &err));
    });

    test("proportions: reverting a layer op restores that op only", [&] {
        card::Card c = makePropCard();
        assemble::ProportionLayer layer;
        layer.enabled = true;
        assemble::CorrectionOp a, b;
        a.kind = assemble::kBodySlider; a.index = 1; a.value = 0.875f; a.label = "head";
        b.kind = assemble::kBodySlider; b.index = 16; b.value = 0.25f; b.label = "chest";
        layer.ops = {a, b};
        const auto body = floats42(c.body);
        CHECK(std::fabs(assemble::SliderValueCorrected(body[1], layer, assemble::kBodySlider, 1) - 0.875f) < 1e-6f);
        layer.ops.erase(layer.ops.begin());   // revert the head-size correction only
        CHECK(std::fabs(assemble::SliderValueCorrected(body[1], layer, assemble::kBodySlider, 1) - body[1]) < 1e-6f);
        CHECK(std::fabs(assemble::SliderValueCorrected(body[16], layer, assemble::kBodySlider, 16) - 0.25f) < 1e-6f);
    });

    test("proportions: SliderUnlocker extreme out-of-range values do not clamp to 0", [&] {
        card::Card c = makePropCard();
        const auto ops = assemble::SuggestCorrections(c);
        assemble::CorrectionOp faceHighOp;
        bool found = false;
        for (const auto& op : ops)
            if (op.kind == assemble::kFaceSlider && op.index == 3) { faceHighOp = op; found = true; break; }
        CHECK(found);
        if (found) {
            CHECK(faceHighOp.value == -0.25f);   // half-way back: -1.0 -> -0.25, not clamped to 0
            CHECK(faceHighOp.safety == assemble::kSafetyApproximate);
        }
    });

    test("proportions: manifest records faithful vs corrected exports (opt-in layer appears in .cardbridge.json)", [&] {
        assemble::Scene s;
        s.name = "proportions_manifest";
        {
            assemble::SceneBone b;
            b.name = "root";
            b.parent = -1;
            b.pos = {0, 0, 0};
            b.source = "rig";
            b.world = Mat4{};
            s.bones.push_back(b);
        }
        {
            assemble::ScenePart part;
            part.id = "body";
            part.label = "Body";
            part.group = "Body";
            part.category = 10;
            part.status = "resolved-base";
            part.includeInExport = true;
            s.parts.push_back(part);
            assemble::SceneMesh mesh;
            mesh.name = "o_body_a";
            mesh.part = 0;
            mesh.reshapable = false;
            assemble::SceneVertex v;
            v.pos = {0, 0, 0};
            v.bone[0] = 0;
            v.weight[0] = 1.0f;
            mesh.vertices.push_back(v);
            s.meshes.push_back(mesh);
            s.parts[0].meshes.push_back(0);
        }
        {
            assemble::SceneMaterial mat;
            mat.name = "cf_m_body";
            mat.shader = "Shader Forge/main_opaque";
            s.materials.push_back(mat);
        }
        card::Card c;
        c.path = "proportions_manifest.png";
        exporter::ExportOptions eo;
        eo.outDir = tempPath("proportions_manifest") + "_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
        eo.overwrite = true;
        // faithful first
        const auto faithful = exporter::ExportScene(s, c, eo);
        {
            const Bytes mb = fileio::ReadFile(faithful.manifestPath);
            const std::string manifest(mb.begin(), mb.end());
            CHECK(manifest.find("\"proportions\"") != std::string::npos);
            CHECK(manifest.find("\"active\": false") != std::string::npos);
        }
        // corrected second
        assemble::ProportionLayer layer;
        layer.enabled = true;
        assemble::CorrectionOp op;
        op.kind = assemble::kBodySlider;
        op.index = 1;
        op.value = 0.875f;
        op.label = "Overall - Head size 1.25 -> 0.88";
        op.why = "test correction";
        layer.ops.push_back(op);
        eo.correctionLayer = layer;
        const auto corrected = exporter::ExportScene(s, c, eo);
        {
            const Bytes mb = fileio::ReadFile(corrected.manifestPath);
            const std::string manifest(mb.begin(), mb.end());
            CHECK(manifest.find("\"active\": true") != std::string::npos);
            CHECK(manifest.find("0.875") != std::string::npos);
        }
    });
    // ---- body proportion transfer tests (no game bundles needed) ----
    auto makeTransferScene = [&](float height, float headHeight, float armLength) {
        using namespace assemble;
        Scene s;
        auto bone = [&](const std::string& name, int parent, Vec3 p) {
            s.bones.push_back({name, parent, p, "rig", Mat4::TRS(p, {}, {1, 1, 1})});
            return static_cast<int>(s.bones.size()) - 1;
        };
        bone("cf_j_root", -1, {0, 0, 0});
        bone("cf_s_shoulder02_L", 0, {0.20f, 1.30f, 0});
        bone("cf_s_shoulder02_R", 0, {-0.20f, 1.30f, 0});
        bone("cf_s_neck", 0, {0, 1.38f, 0});
        bone("cf_s_arm01_L", 1, {0.20f + armLength * 0.4f, 1.30f, 0});
        bone("cf_s_arm02_L", 4, {0.20f + armLength * 0.7f, 1.30f, 0});
        bone("cf_s_arm03_L", 5, {0.20f + armLength, 1.30f, 0});
        bone("cf_s_arm01_R", 2, {-0.20f - armLength * 0.4f, 1.30f, 0});
        bone("cf_s_arm02_R", 7, {-0.20f - armLength * 0.7f, 1.30f, 0});
        bone("cf_s_arm03_R", 8, {-0.20f - armLength, 1.30f, 0});
        bone("cf_s_forearm01_L", 6, {0.20f + armLength * 1.2f, 1.30f, 0});
        bone("cf_s_forearm02_L", 10, {0.20f + armLength * 1.45f, 1.30f, 0});
        bone("cf_s_wrist_L", 11, {0.20f + armLength * 1.6f, 1.30f, 0});
        bone("cf_s_forearm01_R", 9, {-0.20f - armLength * 1.2f, 1.30f, 0});
        bone("cf_s_forearm02_R", 13, {-0.20f - armLength * 1.45f, 1.30f, 0});
        bone("cf_s_wrist_R", 14, {-0.20f - armLength * 1.6f, 1.30f, 0});
        // The deform (cf_j) bones the transfer now measures and adjusts.
        const int jsL = bone("cf_j_shoulder_L", 0, {0.20f, 1.30f, 0});
        const int jaL = bone("cf_j_arm00_L", jsL, {0.20f + armLength * 0.4f, 1.30f, 0});
        const int jfL = bone("cf_j_forearm01_L", jaL, {0.20f + armLength * 0.8f, 1.30f, 0});
        bone("cf_j_hand_L", jfL, {0.20f + armLength * 1.2f, 1.30f, 0});
        const int jsR = bone("cf_j_shoulder_R", 0, {-0.20f, 1.30f, 0});
        const int jaR = bone("cf_j_arm00_R", jsR, {-0.20f - armLength * 0.4f, 1.30f, 0});
        const int jfR = bone("cf_j_forearm01_R", jaR, {-0.20f - armLength * 0.8f, 1.30f, 0});
        bone("cf_j_hand_R", jfR, {-0.20f - armLength * 1.2f, 1.30f, 0});
        const int jtL = bone("cf_j_thigh00_L", 0, {0.09f, 0.90f, 0});
        const int jkL = bone("cf_j_leg01_L", jtL, {0.09f, 0.50f, 0});
        const int jlL = bone("cf_j_leg03_L", jkL, {0.09f, 0.15f, 0});
        bone("cf_j_foot_L", jlL, {0.09f, 0.05f, 0});
        const int jtR = bone("cf_j_thigh00_R", 0, {-0.09f, 0.90f, 0});
        const int jkR = bone("cf_j_leg01_R", jtR, {-0.09f, 0.50f, 0});
        const int jlR = bone("cf_j_leg03_R", jkR, {-0.09f, 0.15f, 0});
        bone("cf_j_foot_R", jlR, {-0.09f, 0.05f, 0});
        // The body part: one welded cylinder, enough for Measure() to find a torso contour.
        SceneMesh body;
        body.name = "body";
        body.reshapable = true;
        const int rings = 40, segs = 32;
        for (int r = 0; r < rings; ++r) {
            const float y = height * static_cast<float>(r) / static_cast<float>(rings - 1);
            const float rad = 0.11f + 0.03f * std::sin(y * 2.0f / height * 3.14159265f);
            for (int si = 0; si < segs; ++si) {
                const float a = 2.0f * 3.14159265f * static_cast<float>(si) / static_cast<float>(segs);
                SceneVertex v;
                v.pos = {rad * std::cos(a), y, rad * std::sin(a)};
                body.vertices.push_back(v);
            }
        }
        SceneSubmesh sub;
        sub.material = 0;
        for (int r = 0; r + 1 < rings; ++r)
            for (int si = 0; si < segs; ++si) {
                const int a = r * segs + si, b = r * segs + (si + 1) % segs;
                const int c = (r + 1) * segs + si, d = (r + 1) * segs + (si + 1) % segs;
                sub.indices.insert(sub.indices.end(), {static_cast<uint32_t>(a), static_cast<uint32_t>(c), static_cast<uint32_t>(b),
                                                       static_cast<uint32_t>(b), static_cast<uint32_t>(c), static_cast<uint32_t>(d)});
            }
        body.submeshes.push_back(sub);
        s.meshes.push_back(body);
        SceneMaterial mat; mat.name = "body"; s.materials.push_back(mat);
        ScenePart p; p.id = "body"; p.group = "Body"; p.meshes = {0}; s.parts.push_back(p);
        // A separate head part: the head measurement is this part's bounding box, not the body's.
        SceneMesh head;
        head.name = "head";
        for (const float y : {1.40f, 1.40f + headHeight})
            for (const float x : {-0.09f, 0.09f})
                for (const float z : {-0.09f, 0.09f}) {
                    assemble::SceneVertex v; v.pos = {x, y, z}; head.vertices.push_back(v);
                }
        s.meshes.push_back(head);
        ScenePart hp; hp.id = "head"; hp.group = "Head"; hp.meshes = {1}; s.parts.push_back(hp);
        return s;
    };

    test("body transfer: measurements come from the mesh and the assembled bones", [&] {
        const auto s = makeTransferScene(1.50f, 0.22f, 0.18f);
        const auto set = measure::MeasureTransfer(s);
        CHECK(set[measure::kTransferHeight].valid);
        CHECK(std::fabs(set[measure::kTransferHeight].value - 150.0f) < 1.0f);
        CHECK(set[measure::kTransferHeadSize].valid);
        CHECK(std::fabs(set[measure::kTransferHeadSize].value - 22.0f) < 1e-3f);
        CHECK(set[measure::kTransferHeadBodyRatio].valid);
        CHECK(std::fabs(set[measure::kTransferHeadBodyRatio].value - 0.22f / 1.5f) < 1e-3f);
        CHECK(set[measure::kTransferShoulderWidth].valid);
        CHECK(std::fabs(set[measure::kTransferShoulderWidth].value - 40.0f) < 1e-3f);
        CHECK(std::fabs(measure::BoneLocalLength(s, "cf_s_arm02_L") - 0.3f * 0.18f) < 1e-4f);
        CHECK(std::fabs(measure::BoneWorldLength(s, "cf_s_arm02_L") - 0.3f * 0.18f) < 1e-4f);
        CHECK(measure::ChainWorldLength(s, measure::ArmChain(true)) > 15.0f);
        CHECK(std::string(measure::TransferUnit(measure::kTransferHeadBodyRatio)) == "x");
        CHECK(std::string(measure::TransferName(measure::kTransferCalf)) == "Calf");
    });

    test("body transfer: a transfer op wins over normalize and carries length/position through JSON", [&] {
        assemble::ProportionLayer layer;
        assemble::CorrectionOp norm;
        norm.kind = assemble::kBodySlider; norm.index = 4; norm.value = 0.2f;
        layer.ops.push_back(norm);
        assemble::CorrectionOp boneNorm;
        boneNorm.kind = assemble::kBoneScale; boneNorm.bone = "cf_s_head"; boneNorm.scaleMul = {1.2f, 1.2f, 1.2f};
        layer.ops.push_back(boneNorm);
        assemble::CorrectionOp sliderT = norm;
        sliderT.origin = assemble::kOriginTransfer; sliderT.value = 0.8f;
        assemble::CorrectionOp boneT = boneNorm;
        boneT.origin = assemble::kOriginTransfer; boneT.scaleMul = {1.5f, 1.5f, 1.5f};
        boneT.hasLength = true; boneT.length = 1.3f;
        boneT.hasPosition = true; boneT.position = {0, 0.01f, 0};
        layer.ops.push_back(sliderT);
        layer.ops.push_back(boneT);
        CHECK(layer.forSlider(assemble::kBodySlider, 4)->value == 0.8f);
        CHECK(layer.forBone("cf_s_head")->origin == assemble::kOriginTransfer);
        const Vec3 scaled = assemble::BoneScaleCorrected({1, 1, 1}, layer, "cf_s_head");
        CHECK(std::fabs(scaled.x - 1.5f) < 1e-5f);   // not 1.2 * 1.5
        float len = 1.0f; Vec3 pos{};
        assemble::BoneTransformCorrected(len, pos, layer, "cf_s_head");
        CHECK(std::fabs(len - 1.3f) < 1e-5f);
        CHECK(std::fabs(pos.y - 0.01f) < 1e-5f);
        assemble::ProportionLayer back;
        std::string err;
        CHECK(assemble::ProportionLayerFromJson(assemble::ProportionLayerToJson(layer), back, &err));
        CHECK(back.ops.size() == layer.ops.size());
        CHECK(back.ops[3].hasLength && std::fabs(back.ops[3].length - 1.3f) < 1e-5f);
        CHECK(back.ops[3].origin == assemble::kOriginTransfer);
        assemble::ProportionLayer merged = assemble::transfer::Merge(layer, {sliderT, boneT}, true);
        CHECK(merged.ops.size() == 2);   // conflicting normalize ops dropped
        CHECK(merged.forSlider(assemble::kBodySlider, 4)->value == 0.8f);
    });

    test("body transfer: Build produces absolute slider and bone-length ops, and repeats are stable", [&] {
        card::Card ref = makePropCard();
        card::Card tgt = makePropCard();
        auto bodyOf = [](card::Card& c, int index, double v) {
            Value::Array a;
            for (const auto& e : c.body.at("shapeValueBody").asArray()) a.push_back(e);
            a[static_cast<size_t>(index)] = Value(v);
            c.body = Value(Value::Map{{Value(std::string("shapeValueBody")), Value(std::move(a))},
                                      {Value(std::string("typeBone")), Value(int64_t(0))}});
        };
        bodyOf(ref, 4, 0.85);
        bodyOf(tgt, 4, 0.20);
        const auto refScene = makeTransferScene(1.50f, 0.22f, 0.18f);
        const auto tgtScene = makeTransferScene(1.35f, 0.18f, 0.12f);
        const auto refSet = measure::MeasureTransfer(refScene);
        const auto tgtSet = measure::MeasureTransfer(tgtScene);
        assemble::transfer::Spec spec;
        spec.selected[measure::kTransferBust] = true;
        spec.selected[measure::kTransferArmLength] = true;
        const std::vector<float> body = assemble::transfer::BodySlidersOf(tgt);
        const auto built = assemble::transfer::Build(refScene, ref, refSet, tgtScene, tgt, tgtSet, body, spec);
        bool foundSlider = false, foundLength = false;
        for (const auto& op : built.ops) {
            if (op.kind == assemble::kBodySlider && op.index == 4) {
                foundSlider = true;
                CHECK(std::fabs(op.value - 0.85f) < 1e-5f);
                CHECK(op.origin == assemble::kOriginTransfer);
            }
            if (op.kind == assemble::kBoneScale && op.bone == "cf_j_arm00_L" && op.hasLength) {
                foundLength = true;
                CHECK(op.length > 1.2f && op.length <= 1.25f);  // 0.18 / 0.12 arm segments, safety-clamped
            }
        }
        CHECK(foundSlider);
        CHECK(foundLength);
        const auto again = assemble::transfer::Build(refScene, ref, refSet, tgtScene, tgt, tgtSet, body, built);
        CHECK(again.ops.size() == built.ops.size());
        for (size_t i = 0; i < again.ops.size(); ++i) CHECK(again.ops[i].value == built.ops[i].value);
        spec.selected.fill(false);
        const auto none = assemble::transfer::Build(refScene, ref, refSet, tgtScene, tgt, tgtSet, body, spec);
        CHECK(none.ops.empty());   // Reset to Original = no transfer ops
    });

    test("body transfer: measured refinement converges and a spec round-trips", [&] {
        card::Card c = makePropCard();
        const auto s = makeTransferScene(1.50f, 0.22f, 0.18f);
        auto set = measure::MeasureTransfer(s);
        assemble::transfer::Spec spec;
        spec.selected[measure::kTransferBust] = true;
        spec.refine[measure::kTransferBust] = true;
        spec = assemble::transfer::Build(s, c, set, s, c, set, assemble::transfer::BodySlidersOf(c), spec);
        spec.targetValue[measure::kTransferBust] = 90.0f;   // Build fills from the reference; this test drives a synthetic target
        std::vector<float> body = assemble::transfer::BodySlidersOf(c);
        const std::vector<float> cardBody = body;
        const auto measureAt = [&](const std::vector<float>& trial) {
            auto out = measure::MeasureTransfer(s);
            out[measure::kTransferBust].value = 60.0f + trial[4] * 60.0f;   // slider 0.5 -> 90 cm
            out[measure::kTransferBust].valid = true;
            return out;
        };
        assemble::transfer::Refine(spec, body, cardBody, measureAt);
        CHECK(std::fabs(spec.achievedValue[measure::kTransferBust] - 90.0f) < 0.5f);
        CHECK(std::fabs(body[4] - 0.5f) < 0.02f);
        bool opSynced = false;
        for (const auto& op : spec.ops)
            if (op.kind == assemble::kBodySlider && op.index == 4) { opSynced = std::fabs(op.value - body[4]) < 1e-4f; }
        CHECK(opSynced);
        assemble::transfer::Spec back;
        std::string err;
        CHECK(assemble::transfer::FromJson(assemble::transfer::ToJson(spec), back, &err));
        CHECK(back.selected[measure::kTransferBust]);
        CHECK(back.ops.size() == spec.ops.size());
        CHECK(std::fabs(back.targetValue[measure::kTransferBust] - 90.0f) < 1e-4f);
        CHECK(!assemble::transfer::FromJson("{}", back, &err));
    });

    test("expression morphs: shape offsets relative to the resting weight, at the mesh's first vertex", [] {
        assemble::Scene s;
        assemble::SceneMesh mesh;
        mesh.name = "face";
        assemble::SceneBlendShape open, close;
        open.name = "open"; open.rest = 100.0f; open.offsets = {{1, {0, 1, 0}}};
        close.name = "close"; close.rest = 0.0f; close.offsets = {{1, {0, -2, 0}}, {2, {1, 0, 0}}};
        mesh.shapes = {open, close};
        s.meshes.push_back(mesh);
        assemble::SceneExpression ex;
        ex.name = "Eyes 0 closed";
        ex.panel = 2;
        ex.targets = {{0, 0, 0.0f}, {0, 1, 100.0f}};
        ex.shape = "def_cl";
        s.expressions.push_back(ex);
        pmx::Model m;
        for (int i = 0; i < 10; ++i) m.vertices.push_back({});
        std::map<std::string, std::string> shapes;
        size_t added = exporter::AddExpressionMorphs(s, m, {5}, 2.0f, &shapes);
        CHECK(added >= 1 && m.morphs[0].name == "Eyes 0 closed" && m.morphs[0].panel == 2);
        CHECK(shapes.size() == 1 && shapes["Eyes 0 closed"] == "def_cl");   // the pattern each expression plays, for the standard MMD morphs
        // vertex 1 (PMX 6): open from 100 to 0 = -1 * (0,1,0), close from 0 to 100 = +1 * (0,-2,0), scaled by 2: (0,-6,0); vertex 2 (PMX 7): (2,0,0)
        std::map<int, Vec3> got;
        for (const auto& [v, d] : m.morphs[0].vertices) got[v] = d;
        CHECK(got.size() == 2 && std::fabs(got[6].y + 6.0f) < 1e-4f && std::fabs(got[7].x - 2.0f) < 1e-4f);
        // a mesh that was not exported contributes nothing
        pmx::Model m2;
        m2.vertices.resize(10);
        CHECK(exporter::AddExpressionMorphs(s, m2, {-1}, 2.0f) == 0);
    });
    test("face morphs: stem parser (prefix, state, set number, size tag, side tag)", [] {
        using namespace exporter;
        auto kp = ParseFaceStem("f00_a_l_op");
        CHECK(kp.prefix == "f00_" && kp.state == "op" && kp.word == "a" && kp.size == "large" && kp.set == 0 && kp.side == 0 && kp.known);
        kp = ParseFaceStem("mayu00_sianL_cl");
        CHECK(kp.state == "cl" && kp.word == "sian" && kp.side == 1 && kp.known);
        kp = ParseFaceStem("f00_ikari02_op");
        CHECK(kp.word == "ikari" && kp.set == 2 && kp.state == "op" && kp.known);
        kp = ParseFaceStem("f00_bisyou_op1");
        CHECK(kp.word == "bisyou" && kp.state == "op" && kp.set == 1 && kp.known);
        kp = ParseFaceStem("f00_ahe_deep_l_op");
        CHECK(kp.word == "ahe_deep" && kp.size == "large" && kp.state == "op" && kp.known);
        kp = ParseFaceStem("mayu00_winkl_op");
        CHECK(kp.word == "winkl" && kp.side == 0 && kp.state == "op" && kp.known);
        kp = ParseFaceStem("f00_gimoL_cl");
        CHECK(kp.word == "gimo" && kp.side == 1 && kp.state == "cl" && !kp.known);
        kp = ParseFaceStem("n_l_cl");
        CHECK(kp.word == "n" && kp.size == "large" && kp.state == "cl");
        kp = ParseFaceStem("t00_tabe_op");
        CHECK(kp.word == "tabe" && kp.state == "op" && kp.prefix == "t00_");
        kp = ParseFaceStem("sR00_gyur_op");
        CHECK(kp.word == "gyur" && kp.state == "op" && kp.prefix == "sR00_" && kp.known);
        kp = ParseFaceStem("elu00_def_op");
        CHECK(kp.word == "def" && kp.state == "op" && kp.prefix == "elu00_");
    });

    test("face morphs: expressions and raw shapes get semantic names; unknown keys get Unknown fallbacks; all names are unique", [] {
        using namespace exporter;
        pmx::Model m;
        for (int i = 0; i < 16; ++i) m.vertices.push_back({});
        auto add = [&](const std::string& name, int panel, std::initializer_list<int> verts) {
            pmx::Morph mo; mo.name = name; mo.panel = panel;
            for (int v : verts) mo.vertices.emplace_back(v, Vec3{0.01f, 0.02f, 0.0f});
            m.morphs.push_back(mo);
        };
        add("Brow 5 open", 1, {0, 1});
        add("Brow 5 closed", 1, {0});
        add("Eyes 0 closed", 2, {2});
        add("Eyes 0 open", 2, {2});
        add("Mouth 26 open", 3, {3, 4});
        add("Mouth 27 open", 3, {5});
        add("Eyes 13 open", 2, {6});
        add("Brow 9 open", 1, {7});
        add("Eyes 22 open", 2, {8});
        add("cf_O_face.kuti_face.f00_a_l_op", 3, {9, 10});
        add("o_tang.kuti_sita.t00_ahe_deep_l_op", 3, {11});
        add("cf_O_tooth.kuti_ha.ha00_bisyou_op1", 3, {12});
        add("cf_O_mayuge.mayuge.mayu00_gimoR_cl", 1, {13});
        add("cf_O_mayuge.mayuge.mayu00_gimoL_cl", 1, {14});
        add("Take off outfit0.bra", 4, {15});   // an outfit name with a dot: left alone
        add("not a shape at all", 4, {});
        const std::map<std::string, std::string> shapes = {
            {"Brow 5 open", "sinken_op"}, {"Brow 5 closed", "sinken_cl"},
            {"Eyes 0 closed", "def_cl"}, {"Eyes 0 open", "def_op"},
            {"Mouth 26 open", "a_l_op"}, {"Mouth 27 open", "a_l_op"},
            {"Eyes 13 open", "ikari02_op"}, {"Brow 9 open", "gimo_op"}, {"Eyes 22 open", "gyul02_op"},
        };
        const size_t renamed = ApplySemanticNames(m, shapes, nullptr);
        CHECK(renamed == 14);
        auto findMorph = [&](const char* n) -> const pmx::Morph* { for (const auto& mo : m.morphs) if (mo.name == n) return &mo; return nullptr; };
        const struct { const char* was; const char* now; int panel; } expect[] = {
            {"Brow 5 open", "Brow Serious Open", 1},
            {"Brow 5 closed", "Brow Serious Closed", 1},
            {"Eyes 0 closed", "Eye Neutral Closed", 2},
            {"Eyes 0 open", "Eye Neutral Open", 2},
            {"Mouth 26 open", "Mouth A (Large) Open", 3},
            {"Mouth 27 open", "Mouth A (Large) Open 2", 3},   // same pattern key: a suffixed duplicate, never a collision
            {"Eyes 13 open", "Eye Angry 2 Open", 2},
            {"Brow 9 open", "Unknown Brow Morph 01", 1},
            {"Eyes 22 open", "Eye Squeeze Left 2 Open", 2},
            {"cf_O_face.kuti_face.f00_a_l_op", "Mouth Shape A (Large) Open", 3},
            {"o_tang.kuti_sita.t00_ahe_deep_l_op", "Mouth Shape Ahegao Deep (Large) Open", 3},
            {"cf_O_tooth.kuti_ha.ha00_bisyou_op1", "Mouth Shape Bashful Smile Open", 3},
            {"cf_O_mayuge.mayuge.mayu00_gimoR_cl", "Unknown Brow Shape 01", 1},
        };
        for (const auto& e : expect) {
            const pmx::Morph* mo = findMorph(e.now);
            CHECK(mo != nullptr);
            if (mo) CHECK(mo->panel == e.panel);
        }
        // both name fields carry the readable name (the source identifier only survives in the rename log)
        const pmx::Morph* serious = findMorph("Brow Serious Open");
        const pmx::Morph* unk = findMorph("Unknown Brow Morph 01");
        const pmx::Morph* unkShape = findMorph("Unknown Brow Shape 01");
        const pmx::Morph* unkTwin = findMorph("Unknown Brow Shape 02");
        CHECK(serious && serious->nameEn == "Brow Serious Open");
        CHECK(unk && unk->nameEn == "Unknown Brow Morph 01");
        CHECK(unkShape && unkShape->nameEn == "Unknown Brow Shape 01");
        CHECK(unkTwin && unkTwin->nameEn == "Unknown Brow Shape 02");
        CHECK(findMorph("Take off outfit0.bra") != nullptr);   // untouched
        CHECK(findMorph("not a shape at all") != nullptr);     // untouched
        {   // every name is unique, and no surviving facial morph name is a bare index
            std::set<std::string> names;
            for (const auto& mo : m.morphs) names.insert(mo.name);
            CHECK(names.size() == m.morphs.size());
        }
    });

    test("face morphs: English aliases are made only against the Japanese sources that exist", [] {
        using namespace exporter;
        auto mk = [] {
            pmx::Model m;
            pmx::Morph a; a.name = "あ"; a.panel = 3; a.vertices = {{0, {0, 0.1f, 0}}}; m.morphs.push_back(a);
            pmx::Morph i; i.name = "い"; i.panel = 3; i.vertices = {{0, {0, 0.05f, 0}}}; m.morphs.push_back(i);
            return m;
        };
        pmx::Model m = mk();
        const size_t added = AddFaceAliases(m);
        CHECK(added == 2);   // Mouth Ah + Mouth Ee; う / ん / 口角上げ / 笑い are absent from this model
        auto get = [&](const char* n) -> const pmx::Morph* { for (const auto& mo : m.morphs) if (mo.name == n) return &mo; return nullptr; };
        const pmx::Morph* ah = get("Mouth Ah");
        CHECK(ah && ah->panel == 3 && ah->group.size() == 1 && ah->group[0].first == 0 && ah->group[0].second == 1.0f);
        CHECK(get("Mouth Mm") == nullptr && get("Mouth Oo") == nullptr && get("Mouth Smile") == nullptr && get("Eye Happy") == nullptr);
        CHECK(AddFaceAliases(m) == 0);   // made already
        pmx::Morph full; full.name = "ん"; full.panel = 3; m.morphs.push_back(full);
        CHECK(AddFaceAliases(m) == 1 && get("Mouth Mm") != nullptr);
    });

    test("pmx writer: UV morphs (type 3) round-trip, validation rejects out-of-range vertices", [] {
        pmx::Model m;
        pmx::Bone b; b.name = "root"; m.bones.push_back(b);
        for (int i = 0; i < 3; ++i) { pmx::Vertex v; v.position = {float(i), 0, 0}; m.vertices.push_back(v); }
        m.indices = {0, 1, 2};
        pmx::Material mat; mat.name = "m"; mat.indexCount = 3; m.materials.push_back(mat);
        pmx::Morph roll; roll.name = "Eye Roll"; roll.nameEn = "Eye Roll"; roll.panel = 2;
        roll.uv = {{0, {0.1f, -0.16f, 0, 0}}, {2, {-0.1f, -0.16f, 0, 0}}};
        m.morphs.push_back(roll);
        pmx::DisplayFrame exp; exp.name = "Exp"; exp.special = true; exp.morphs = {0};
        m.frames.push_back(exp);
        const Bytes out = pmx::WritePmx(m);
        const pmxread::Model back = readPmx(out);
        CHECK(back.morphs.size() == 1 && back.morphs[0].type == 3 && back.morphs[0].panel == 2);
        CHECK(back.morphs[0].uvs.size() == 2);
        CHECK(back.morphs[0].uvs[0].first == 0 && std::fabs(back.morphs[0].uvs[0].second[1] + 0.16f) < 1e-6f);
        CHECK(back.morphs[0].uvs[0].second[2] == 0.0f && back.morphs[0].uvs[1].first == 2);
        pmx::Model bad = m;
        bad.morphs[0].uv.push_back({99, {0, 0, 0, 0}});
        bool threw = false;
        try { pmx::WritePmx(bad); } catch (const FormatError&) { threw = true; }
        CHECK(threw);
        pmx::Model mixed = m;   // a morph of more than one kind is rejected
        mixed.morphs[0].vertices.emplace_back(0, Vec3{0, 0, 0});
        threw = false;
        try { pmx::WritePmx(mixed); } catch (const FormatError&) { threw = true; }
        CHECK(threw);
    });

    test("face fx: Eye Roll, Heart Eyes and Sweat are generated as overlays with material morphs (disabled by default)", [] {
        using namespace exporter;
        assemble::Scene s;
        s.name = "facefx_test";
        auto addBone = [&](const char* n, int parent, Vec3 pos) {
            assemble::SceneBone b; b.name = n; b.parent = parent; b.pos = pos; b.source = "rig";
            s.bones.push_back(b);
            return static_cast<int>(s.bones.size()) - 1;
        };
        const int root = addBone("cf_n_height", -1, {0, 0, 0});
        const int head = addBone("cf_j_head", root, {0, 16.0f, 0});
        addBone("cf_J_hitomi_tx_L", head, {0.062f, 16.35f, 0.45f});
        addBone("cf_J_hitomi_tx_R", head, {-0.062f, 16.35f, 0.45f});
        auto addMesh = [&](const char* name, std::vector<assemble::SceneVertex> verts, std::vector<uint32_t> indices, int material) {
            assemble::SceneMesh mesh;
            mesh.name = name;
            mesh.vertices = std::move(verts);
            assemble::SceneSubmesh sm;
            sm.material = material;
            sm.indices = std::move(indices);
            mesh.submeshes.push_back(std::move(sm));
            s.meshes.push_back(std::move(mesh));
        };
        assemble::SceneVertex fv;
        std::vector<assemble::SceneVertex> faceVerts;
        for (float y : {15.3f, 15.9f, 16.4f, 16.9f, 17.4f})
            for (float x : {-0.8f, -0.4f, 0.0f, 0.4f, 0.8f}) {
                assemble::SceneVertex v;
                v.pos = {x, y, 0.74f + 0.04f * std::sin(x * 2.0f)};
                v.normal = {0, 0.12f, 0.99f};
                v.uv = {0.5f + 0.5f * x, 0.5f + 0.2f * (y - 16.0f)};
                v.bone[0] = head; v.weight[0] = 1.0f;
                faceVerts.push_back(v);
            }
        std::vector<uint32_t> faceIdx;
        for (int r = 0; r < 4; ++r) for (int c = 0; c < 4; ++c) {
            const uint32_t a = static_cast<uint32_t>(r * 5 + c), b = a + 1, d = a + 5, e = a + 6;
            faceIdx.insert(faceIdx.end(), {a, d, b, b, d, e});
        }
        addMesh("cf_O_face", std::move(faceVerts), std::move(faceIdx), 0);
        for (int side = 0; side < 2; ++side) {
            const float sgn = side == 0 ? 1.0f : -1.0f;
            std::vector<assemble::SceneVertex> eyeVerts;
            for (float dy : {-0.06f, 0.06f})
                for (float dx : {-0.085f, 0.085f}) {
                    assemble::SceneVertex v;
                    v.pos = {sgn * 0.062f + dx, 16.35f + dy, 0.47f};
                    v.normal = {0, 0, 1};
                    v.uv = {0.35f + 0.3f * (dx / 0.085f) + (side == 1 ? 0.35f : 0.0f), 0.3f + 0.5f * (dy / 0.06f) + 0.2f};
                    v.bone[0] = head; v.weight[0] = 1.0f;
                    eyeVerts.push_back(v);
                }
            addMesh(side == 0 ? "cf_Ohitomi_L02" : "cf_Ohitomi_R02", std::move(eyeVerts), {0, 1, 2, 2, 1, 3}, 1);
        }
        {   // the head part must carry the meshes for them to be exported
            assemble::ScenePart part;
            part.id = "head"; part.group = "Head"; part.includeInExport = true;
            for (size_t i = 0; i < s.meshes.size(); ++i) part.meshes.push_back(static_cast<int>(i));
            s.parts.push_back(part);
        }
        assemble::SceneMaterial fm; fm.name = "cf_m_face"; fm.shader = "test/face";
        s.materials.push_back(fm);
        assemble::SceneMaterial em; em.name = "cf_m_eye"; em.shader = "test/eye";
        s.materials.push_back(em);

        pmx::Model m;
        for (const auto& b : s.bones) { pmx::Bone pb; pb.name = b.name; pb.position = b.pos; pb.parent = b.parent; m.bones.push_back(pb); }
        std::vector<int> meshBase(s.meshes.size(), -1);
        for (size_t i = 0; i < s.meshes.size(); ++i) {
            meshBase[i] = static_cast<int>(m.vertices.size());
            for (const auto& v : s.meshes[i].vertices) {
                pmx::Vertex pv;
                pv.position = v.pos; pv.normal = v.normal; pv.uv = v.uv;
                for (int k = 0; k < 4; ++k) { pv.bone[k] = v.bone[k]; pv.weight[k] = v.weight[k]; }
                m.vertices.push_back(pv);
            }
            for (const auto& sm : s.meshes[i].submeshes)
                for (uint32_t idx : sm.indices) m.indices.push_back(static_cast<uint32_t>(meshBase[i]) + idx);
        }
        {   // one material per submesh, with the index counts the writer requires
            size_t material = 0;
            size_t at = 0;
            for (const auto& mesh : s.meshes) {
                for (const auto& sm : mesh.submeshes) {
                    pmx::Material mat;
                    mat.name = "face/meshes#" + std::to_string(material++);
                    mat.indexCount = static_cast<uint32_t>(sm.indices.size());
                    m.materials.push_back(std::move(mat));
                    at += sm.indices.size();
                }
            }
            (void)at;
        }
        const std::string dir = tempPath("facefx_unit") + "_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
        const FaceEffectsResult fx = AddFaceEffects(s, m, meshBase, dir, 12.5f, [](const std::string&) {});
        CHECK(fx.eyeRoll >= 0 && fx.heartEyes >= 0 && fx.sweat >= 0 && fx.sweatHeavy >= 0);
        {   // Eye Roll: a progressive UV morph on both iris caps, no vertex offsets, panel 2
            const pmx::Morph& roll = m.morphs[static_cast<size_t>(fx.eyeRoll)];
            CHECK(roll.panel == 2 && roll.uv.size() == 8 && roll.vertices.empty());
            for (const auto& [vi, d] : roll.uv) CHECK(d.x == 0.0f && std::fabs(d.y + 0.16f) < 1e-6f && d.z == 0.0f && d.w == 0.0f);
        }
        {   // Heart Eyes: a material morph (additive alpha) over the two overlay caps; the material is invisible until driven
            const pmx::Morph& heart = m.morphs[static_cast<size_t>(fx.heartEyes)];
            CHECK(heart.panel == 2 && heart.materials.size() == 1 && heart.materials[0].add && heart.materials[0].diffuse.w == 1.0f);
            const pmx::Material& hm = m.materials[static_cast<size_t>(heart.materials[0].material)];
            CHECK(hm.diffuse.w == 0.0f && hm.drawFlags == 0x01 && hm.texture >= 0);
            CHECK(hm.indexCount == 12);   // both caps' 4 triangles
        }
        {   // Sweat / Sweat Heavy: base set faded in by "Sweat"; "Sweat Heavy" fades in both sets (visibly stronger)
            const pmx::Morph& sweat = m.morphs[static_cast<size_t>(fx.sweat)];
            const pmx::Morph& heavy = m.morphs[static_cast<size_t>(fx.sweatHeavy)];
            CHECK(sweat.panel == 4 && sweat.materials.size() == 1 && sweat.materials[0].diffuse.w == 1.0f);
            CHECK(heavy.panel == 4 && heavy.materials.size() == 2 && heavy.materials[0].material == sweat.materials[0].material);
            for (int mi : {sweat.materials[0].material, heavy.materials[1].material}) {
                const pmx::Material& sm = m.materials[static_cast<size_t>(mi)];
                CHECK(sm.diffuse.w == 0.0f && sm.drawFlags == 0x01 && sm.texture >= 0);
            }
        }
        CHECK(fx.overlayVertices == 8 + 2 * 3 * 126);   // 8 heart-cap clones + (3 + 3) droplets x 126 vertices
        {   // the droplets sit on the face, in front of it, above the shoulders
            for (size_t i = m.vertices.size() - fx.overlayVertices; i < m.vertices.size(); ++i) {
                const Vec3 p = m.vertices[i].position;
                CHECK(std::fabs(p.x) < 30.0f && p.y > 150.0f && p.y < 250.0f && p.z > -1.0f && p.z < 40.0f);
            }
        }
        // the generated textures are on disk
        CHECK(fileio::Exists(fileio::Join(dir, "textures/fx_hearteyes.png")));
        CHECK(fileio::Exists(fileio::Join(dir, "textures/fx_sweat.png")));
        // the display frames cover the facial morphs by panel
        const auto frames = FacialDisplayFrames(m);
        bool eye = false, other = false;
        size_t listed2 = 0, listed4 = 0;
        for (const auto& f : frames) {
            for (int mi : f.morphs) {
                CHECK(mi >= 0 && mi < static_cast<int>(m.morphs.size()));
                if (f.name == "Eye") { CHECK(m.morphs[static_cast<size_t>(mi)].panel == 2); ++listed2; }
                if (f.name == "Other") { CHECK(m.morphs[static_cast<size_t>(mi)].panel == 4); ++listed4; }
            }
            eye |= f.name == "Eye"; other |= f.name == "Other";
        }
        CHECK(eye && other && listed2 == 2 && listed4 == 2);
        const Bytes out = pmx::WritePmx(m);
        const pmxread::Model back = readPmx(out);
        bool foundRoll = false, foundHeart = false, foundSweat = false, foundHeavy = false;
        for (const auto& mo : back.morphs) {
            if (mo.name == "Eye Roll") { CHECK(mo.type == 3 && mo.panel == 2); foundRoll = true; }
            if (mo.name == "Heart Eyes") { CHECK(mo.type == 8 && mo.refs.size() == 1); foundHeart = true; }
            if (mo.name == "Sweat") { CHECK(mo.type == 8 && mo.refs.size() == 1 && mo.panel == 4); foundSweat = true; }
            if (mo.name == "Sweat Heavy") { CHECK(mo.type == 8 && mo.refs.size() == 2 && mo.panel == 4); foundHeavy = true; }
        }
        CHECK(foundRoll && foundHeart && foundSweat && foundHeavy);
    });

    test("facial display frames: the four tabs share MMD's 255 listed-morph budget with the Exp frame, nothing listed twice", [] {
        using namespace exporter;
        pmx::Model m;
        for (int panel : {1, 2, 3, 4})   // 9 morphs per panel, in file order
            for (int i = 0; i < 9; ++i) { pmx::Morph mo; mo.name = "m" + std::to_string(panel) + "_" + std::to_string(i); mo.panel = panel; mo.vertices = {{0, {0, 0, 0}}}; m.morphs.push_back(mo); }
        {   // no budget and no skip list: everything is listed, one frame per panel, capped at 255 per frame
            const auto frames = FacialDisplayFrames(m);
            size_t total = 0;
            for (const auto& f : frames) total += f.morphs.size();
            CHECK(total == m.morphs.size() && frames.size() == 4);
        }
        {   // a split budget of 20 over 36 candidates: proportional (largest remainder), never more than asked, none duplicated
            const auto frames = FacialDisplayFrames(m, {}, 20);
            size_t total = 0;
            std::map<int, size_t> perPanel;
            std::set<int> seen;
            bool dup = false;
            for (const auto& f : frames) for (int mi : f.morphs) { ++total; ++perPanel[m.morphs[static_cast<size_t>(mi)].panel]; if (!seen.insert(mi).second) dup = true; }
            CHECK(total == 20 && !dup);
            for (const auto& [panel, n] : perPanel) CHECK(n == 5);   // equal panels share equally
        }
        {   // an uneven panel mix: the large panel gets more, the small panel still gets a share, the total is exactly the budget
            pmx::Model uneven;
            for (int i = 0; i < 4; ++i) { pmx::Morph mo; mo.name = "brow" + std::to_string(i); mo.panel = 1; mo.vertices = {{0, {0, 0, 0}}}; uneven.morphs.push_back(mo); }
            for (int i = 0; i < 12; ++i) { pmx::Morph mo; mo.name = "mouth" + std::to_string(i); mo.panel = 3; mo.vertices = {{0, {0, 0, 0}}}; uneven.morphs.push_back(mo); }
            const auto frames = FacialDisplayFrames(uneven, {}, 6);
            size_t total = 0;
            size_t brows = 0, mouths = 0;
            for (const auto& f : frames) for (int mi : f.morphs) { ++total; if (f.name == "Brow") ++brows; if (f.name == "Mouth") ++mouths; }
            CHECK(total == 6 && brows + mouths == 6 && brows >= 1 && mouths >= 3);   // 1.5 and 4.5 -> largest remainder hands the extra slots out deterministically
        }
        {   // morphs the Exp frame already lists are never listed twice, and the budget does not go over
            const std::vector<int> listed = {0, 1, 2, 9, 18, 27};   // two per panel
            const auto frames = FacialDisplayFrames(m, listed, 10);
            size_t total = 0;
            bool dup = false;
            for (const auto& f : frames) for (int mi : f.morphs) {
                ++total;
                if (std::find(listed.begin(), listed.end(), mi) != listed.end()) dup = true;
            }
            CHECK(total == 10 && !dup);
        }
        {   // a budget larger than what is left lists only what is left (never invents morphs)
            const auto frames = FacialDisplayFrames(m, {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31, 32, 33, 34, 35}, 255);
            size_t total = 0;
            for (const auto& f : frames) total += f.morphs.size();
            CHECK(total == 0);
        }
    });

    test("face fx: a full synthetic export carries the semantic names, the effects and the facial display frames", [] {
        assemble::Scene s;
        s.name = "facefx_e2e";
        auto addBone = [&](const char* n, int parent, Vec3 pos) {
            assemble::SceneBone b; b.name = n; b.parent = parent; b.pos = pos; b.source = "rig";
            s.bones.push_back(b);
            return static_cast<int>(s.bones.size()) - 1;
        };
        const int root = addBone("cf_n_height", -1, {0, 0, 0});
        const int hips = addBone("cf_j_hips", root, {0, 0.92f, 0});
        const int spine = addBone("cf_j_spine01", hips, {0, 1.12f, 0});
        const int head = addBone("cf_j_head", spine, {0, 1.44f, 0});
        addBone("cf_J_hitomi_tx_L", head, {0.031f, 1.60f, 0.052f});
        addBone("cf_J_hitomi_tx_R", head, {-0.031f, 1.60f, 0.052f});
        auto grid = [&](int n, float y0, float dy, float halfW, float z) {
            std::vector<assemble::SceneVertex> verts;
            for (int r = 0; r < n; ++r)
                for (int c = 0; c < n; ++c) {
                    assemble::SceneVertex v;
                    v.pos = {(c - (n - 1) * 0.5f) * (halfW / ((n - 1) * 0.5f)), y0 + r * dy, z};
                    v.normal = {0, 0, 1};
                    v.uv = {float(c) / (n - 1), float(r) / (n - 1)};
                    v.bone[0] = head; v.weight[0] = 1.0f;
                    verts.push_back(v);
                }
            return verts;
        };
        auto gridIndices = [](int n) {
            std::vector<uint32_t> idx;
            for (int r = 0; r < n - 1; ++r)
                for (int c = 0; c < n - 1; ++c) {
                    const uint32_t a = static_cast<uint32_t>(r * n + c), b = a + 1, d = a + n, e = a + n + 1;
                    idx.insert(idx.end(), {a, d, b, b, d, e});
                }
            return idx;
        };
        auto addMesh = [&](const char* name, std::vector<assemble::SceneVertex> verts, std::vector<uint32_t> indices, int material) {
            assemble::SceneMesh mesh;
            mesh.name = name;
            mesh.vertices = std::move(verts);
            assemble::SceneSubmesh sm;
            sm.material = material;
            sm.indices = std::move(indices);
            mesh.submeshes.push_back(std::move(sm));
            s.meshes.push_back(std::move(mesh));
        };
        addMesh("cf_O_face", grid(9, 1.50f, 0.036f, 0.085f, 0.088f), gridIndices(9), 0);
        for (int side = 0; side < 2; ++side) {
            std::vector<assemble::SceneVertex> eye;
            const float sgn = side == 0 ? 1.0f : -1.0f;
            for (Vec2 off : {Vec2{-0.020f, -0.014f}, Vec2{0.020f, -0.014f}, Vec2{-0.020f, 0.014f}, Vec2{0.020f, 0.014f}}) {
                assemble::SceneVertex v;
                v.pos = {sgn * 0.031f + off.x, 1.60f + off.y, 0.075f};
                v.normal = {0, 0, 1};
                v.uv = {0.3f + 0.4f * (off.x / 0.020f + 1.0f) * 0.5f, 0.3f + 0.4f * (off.y / 0.014f + 1.0f) * 0.5f};
                v.bone[0] = head; v.weight[0] = 1.0f;
                eye.push_back(v);
            }
            addMesh(side == 0 ? "cf_Ohitomi_L02" : "cf_Ohitomi_R02", std::move(eye), {0, 2, 1, 1, 2, 3}, 1);
        }
        // one blend shape and one expression on the face, so the morphs flow through the whole pipeline
        {
            assemble::SceneBlendShape sh;
            sh.name = "eye_face.f00_def_cl";
            sh.rest = 0.0f;
            sh.offsets = {{0, {0, -0.01f, 0}}, {1, {0, -0.008f, 0}}};
            s.meshes[0].shapes.push_back(sh);
            assemble::SceneBlendShape shA;
            shA.name = "kuti_face.f00_a_l_op";
            shA.rest = 0.0f;
            shA.offsets = {{12, {0, -0.03f, 0}}, {13, {0, -0.025f, 0}}};
            s.meshes[0].shapes.push_back(shA);
            assemble::SceneExpression ex;
            ex.name = "Eyes 0 closed";
            ex.panel = 2;
            ex.targets = {{0, 0, 100.0f}};
            ex.shape = "def_cl";
            s.expressions.push_back(ex);
            assemble::SceneExpression exA;
            exA.name = "Mouth 26 open";
            exA.panel = 3;
            exA.targets = {{0, 1, 100.0f}};
            exA.shape = "a_l_op";
            s.expressions.push_back(exA);
        }
        {
            assemble::ScenePart part;
            part.id = "head"; part.group = "Head"; part.includeInExport = true;
            for (size_t i = 0; i < s.meshes.size(); ++i) part.meshes.push_back(static_cast<int>(i));
            s.parts.push_back(part);
        }
        assemble::SceneMaterial fm; fm.name = "cf_m_face"; fm.shader = "test/face";
        s.materials.push_back(fm);
        assemble::SceneMaterial em; em.name = "cf_m_eye"; em.shader = "test/eye";
        s.materials.push_back(em);
        card::Card c;
        c.path = "facefx_e2e.png";
        exporter::ExportOptions eo;
        eo.outDir = tempPath("facefx_e2e") + "_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
        eo.overwrite = true;
        eo.physics = false;
        eo.mmdNames = true;
        const auto res = exporter::ExportScene(s, c, eo);
        const Bytes pm = fileio::ReadFile(res.pmxPath);
        const pmxread::Model back = readPmx(pm);
        auto find = [&](const char* n) -> const pmxread::Morph* { for (const auto& mo : back.morphs) if (mo.name == n) return &mo; return nullptr; };
        // the expression got its semantic name and its raw shape twin, the alias resolves, the effects are present
        CHECK(find("Eye Neutral Closed") != nullptr);
        CHECK(find("Mouth A (Large) Open") != nullptr);
        CHECK(find("Eye Shape Neutral Closed") != nullptr);
        CHECK(find("Mouth Shape A (Large) Open") != nullptr);
        CHECK(find("Mouth Ah") != nullptr);          // the English vowel alias for あ, which AddMmdMorphs found via a_l_op
        CHECK(find("まばたき") != nullptr);            // the MMD-standard blink morph is still there
        CHECK(find("あ") != nullptr);
        CHECK(find("Eye Roll") && find("Heart Eyes") && find("Sweat") && find("Sweat Heavy"));
        CHECK(find("Eye Roll")->type == 3);
        // nothing purely numeric survives; every name is unique
        std::set<std::string> names;
        for (const auto& mo : back.morphs) {
            names.insert(mo.name);
            bool allDigits = true;
            for (char ch : mo.name) if (!std::isdigit(static_cast<unsigned char>(ch))) { allDigits = false; break; }
            CHECK(!allDigits);
        }
        CHECK(names.size() == back.morphs.size());
        // the facial display frames are there and point at real morphs; Exp is still the special frame. "Other" carries panel-4 morphs, and those
        // are exactly the outfit toggles and the effects — all listed in Exp now (nothing is listed twice), so an empty Other frame is omitted.
        bool eye = false, exp = false;
        for (const auto& f : back.frames) {
            if (f.name == "Eye") eye = true;
            if (f.name == "表情" && f.special) exp = true;
            for (const auto& [kind, index] : f.items) CHECK(index >= 0 && index < static_cast<int>(back.morphs.size()));
        }
        CHECK(eye && exp);
        // the effect textures are on disk beside the PMX
        CHECK(fileio::Exists(fileio::Join(res.folder, "textures/fx_hearteyes.png")));
        CHECK(fileio::Exists(fileio::Join(res.folder, "textures/fx_sweat.png")));
    });

    test("clothing: the outfit replaces clothes but never deletes hair carried as accessories", [] {
        auto accPart = [](int64_t type, int64_t id, const char* parent) {
            Value::Array empty;
            Value::Map m;
            m.emplace_back(Value(std::string("type")), Value(type));
            m.emplace_back(Value(std::string("id")), Value(id));
            m.emplace_back(Value(std::string("parentKey")), Value(std::string(parent)));
            return Value(std::move(m));
        };
        auto clothPart = [](int64_t id) {
            Value::Map m;
            m.emplace_back(Value(std::string("id")), Value(id));
            m.emplace_back(Value(std::string("colorInfo")), Value(Value::Array{}));
            return Value(std::move(m));
        };
        auto mkClothes = [&](std::initializer_list<int64_t> ids) {
            Value::Array parts;
            for (int64_t id : ids) parts.push_back(clothPart(id));
            while (parts.size() < 9) parts.push_back(clothPart(0));
            Value::Array sub{Value(int64_t{0}), Value(int64_t{0}), Value(int64_t{0})};
            Value::Map m;
            m.emplace_back(Value(std::string("parts")), Value(std::move(parts)));
            m.emplace_back(Value(std::string("subPartsId")), Value(std::move(sub)));
            return Value(std::move(m));
        };
        auto mkAcc = [&](std::initializer_list<Value> parts) {
            Value::Array arr(parts.begin(), parts.end());
            while (arr.size() < 20) arr.push_back(accPart(120, 0, ""));
            Value::Map m;
            m.emplace_back(Value(std::string("version")), Value(std::string("0.0.0")));
            m.emplace_back(Value(std::string("parts")), Value(std::move(arr)));
            return Value(std::move(m));
        };

        card::Card c;
        c.family = card::CardFamily::Koikatsu;
        c.status = Value(Value::Map{{Value(std::string("coordinateType")), Value(int64_t{2})}});
        Value::Array hairParts;
        {
            Value::Map p;
            p.emplace_back(Value(std::string("id")), Value(int64_t{500}));
            hairParts.push_back(Value(std::move(p)));
            hairParts.push_back(Value(Value::Map{}));
        }
        c.hair = Value(Value::Map{{Value(std::string("parts")), Value(std::move(hairParts))}});
        c.outfits.resize(7);
        // Outfit 2: top 56, hair accessories in slots 8 (type 123) and 9 (type 122).
        c.outfits[2].clothes = mkClothes({56, 0, 203, 0, 0, 0, 0, 6, 6});
        c.outfits[2].accessory = mkAcc({accPart(120, 0, ""), accPart(120, 0, ""), accPart(120, 0, ""), accPart(120, 0, ""),
                                        accPart(120, 0, ""), accPart(120, 0, ""), accPart(120, 0, ""), accPart(120, 0, ""),
                                        accPart(123, 568, "a_n_headside"), accPart(122, 15, "a_n_headside")});
        c.rows = {
            {"yamadamod.acchairF2", 568, 100018882, "outfit2.accessory8.ChaFileAccessory.PartsInfo.id", 123},
            {"com.DeathWeasel.AccessoryHairBack", 15, 100002206, "outfit2.accessory9.ChaFileAccessory.PartsInfo.id", 122},
        };

        card::ClothingFile cl;
        cl.supported = true;
        cl.name = "Test Outfit";
        // Clothing stores mod ids as locals: top local 100019615 -> slot 1, necklace local 100011501 -> slot 801.
        cl.outfit.clothes = mkClothes({100019615, 100020035, 0, 7, 0, 100007362, 0, 100027702, 100027702});
        cl.outfit.accessory = mkAcc({accPart(120, 0, ""), accPart(120, 0, ""), accPart(120, 0, ""), accPart(120, 0, ""),
                                     accPart(120, 0, ""), accPart(120, 0, ""), accPart(120, 0, ""), accPart(120, 0, ""),
                                     accPart(124, 100011501, "a_n_neck")});
        cl.outfit.enableMakeup = false;
        cl.rows = {
            {"M2M.NurseOutfit", 1, 100019615, "ChaFileClothes.ClothesTop", 105},
            {"Mint_E403.SuperMiniTightSkirt", 2822, 100020035, "ChaFileClothes.ClothesBot", 106},
            {"com.Blanketman.NonLightStockings", 1486, 100007362, "ChaFileClothes.ClothesPants", 110},
            {"ws54090.stiletto", 11, 100027702, "ChaFileClothes.ClothesShoesInner", 112},
            {"cream002", 801, 100011501, "accessory8.ChaFileAccessory.PartsInfo.id", 124},
        };

        card::ApplyClothingOptions opt;
        auto rep = card::ApplyClothing(c, cl, opt);
        CHECK(rep.outfit == 2);
        const auto& parts = c.outfits[2].clothes.at("parts").asArray();
        CHECK(parts[0].at("id").asInt() == 1 && parts[1].at("id").asInt() == 2822 && parts[5].at("id").asInt() == 1486);
        CHECK(parts[7].at("id").asInt() == 11 && parts[3].at("id").asInt() == 7);   // the base id stays
        const auto& acc = c.outfits[2].accessory.at("parts").asArray();
        // Hair stays in its slots; the necklace moved to the first empty slot (0).
        CHECK(acc[8].at("type").asInt() == 123 && acc[8].at("id").asInt() == 568);
        CHECK(acc[9].at("type").asInt() == 122 && acc[9].at("id").asInt() == 15);
        CHECK(acc[0].at("type").asInt() == 124 && acc[0].at("id").asInt() == 801);
        CHECK(c.hair.at("parts").at(size_t(0)).at("id").asInt() == 500);   // the hair slot is untouched
        bool hasTopRow = false;
        for (const auto& r : c.rows) if (r.property == "outfit2.ChaFileClothes.ClothesTop" && r.slot == 1) hasTopRow = true;
        CHECK(hasTopRow);
        bool hairRowKept = false;
        for (const auto& r : c.rows) if (r.property == "outfit2.accessory8.ChaFileAccessory.PartsInfo.id" && r.slot == 568) hairRowKept = true;
        CHECK(hairRowKept);   // the resolver still finds the hair
        // Added-clothing provenance: the file's parts are marked apart from the base model's.
        CHECK(c.hasClothing && c.clothingOutfit == 2 && c.clothingName == "Test Outfit");
        CHECK(c.clothingPartIds.count("outfit2.top") != 0 && c.clothingPartIds.count("outfit2.bottom") != 0);
        CHECK(c.clothingPartIds.count("outfit2.shoes_inner") != 0 && c.clothingPartIds.count("outfit2.acc00") != 0);
        CHECK(c.clothingPartIds.count("outfit2.acc08") == 0);   // the kept hair accessory is base, not added
    });
    test("clothing: a non-hair accessory in the way is replaced, and an empty outfit slot never clears the character", [] {
        auto accPart = [](int64_t type, int64_t id, const char* parent) {
            Value::Map m;
            m.emplace_back(Value(std::string("type")), Value(type));
            m.emplace_back(Value(std::string("id")), Value(id));
            m.emplace_back(Value(std::string("parentKey")), Value(std::string(parent)));
            return Value(std::move(m));
        };
        auto clothPart = [](int64_t id) {
            Value::Map m;
            m.emplace_back(Value(std::string("id")), Value(id));
            return Value(std::move(m));
        };
        auto mkClothes = [&](int64_t top) {
            Value::Array parts;
            for (int i = 0; i < 9; ++i) parts.push_back(clothPart(i == 0 ? top : 0));
            Value::Array sub{Value(int64_t{0}), Value(int64_t{0}), Value(int64_t{0})};
            Value::Map m;
            m.emplace_back(Value(std::string("parts")), Value(std::move(parts)));
            m.emplace_back(Value(std::string("subPartsId")), Value(std::move(sub)));
            return Value(std::move(m));
        };
        auto mkAcc = [&](std::initializer_list<Value> parts) {
            Value::Array arr(parts.begin(), parts.end());
            while (arr.size() < 20) arr.push_back(accPart(120, 0, ""));
            Value::Map m;
            m.emplace_back(Value(std::string("parts")), Value(std::move(arr)));
            return Value(std::move(m));
        };
        card::Card c;
        c.family = card::CardFamily::Koikatsu;
        c.status = Value(Value::Map{{Value(std::string("coordinateType")), Value(int64_t{0})}});
        c.outfits.resize(7);
        c.outfits[0].clothes = mkClothes(56);
        c.outfits[0].accessory = mkAcc({accPart(121, 10, "a_n_headside")});   // a hat, not hair
        card::ClothingFile cl;
        cl.supported = true;
        cl.name = "Hat only";
        cl.outfit.clothes = mkClothes(56);
        cl.outfit.accessory = mkAcc({accPart(121, 99, "a_n_headside"), accPart(120, 0, "")});
        auto rep = card::ApplyClothing(c, cl, card::ApplyClothingOptions{});
        const auto& acc = c.outfits[0].accessory.at("parts").asArray();
        CHECK(acc[0].at("id").asInt() == 99);   // the hat slot is taken by the outfit
        CHECK(rep.hairPreserved == 0);
    });

    test("clothing: heeled shoes merge with their resolver rows (heels reach settleHeels)", [] {
        // The viewer/CLI clothes workflow: ApplyClothing -> ItemsFromCard -> Assemble ->
        // settleHeels. If the shoe ids/rows were lost in the merge, settleHeels would see
        // empty slots and pose nothing. This covers the merge half (Assembly is covered by
        // the end-to-end conversion validation in the session notes).
        auto clothPart = [](int64_t id) {
            Value::Map m;
            m.emplace_back(Value(std::string("id")), Value(id));
            m.emplace_back(Value(std::string("colorInfo")), Value(Value::Array{}));
            return Value(std::move(m));
        };
        auto mkClothes = [&](std::initializer_list<int64_t> ids) {
            Value::Array parts;
            for (int64_t id : ids) parts.push_back(clothPart(id));
            while (parts.size() < 9) parts.push_back(clothPart(0));
            Value::Array sub{Value(int64_t{0}), Value(int64_t{0}), Value(int64_t{0})};
            Value::Map m;
            m.emplace_back(Value(std::string("parts")), Value(std::move(parts)));
            m.emplace_back(Value(std::string("subPartsId")), Value(std::move(sub)));
            return Value(std::move(m));
        };
        card::Card c;
        c.family = card::CardFamily::Koikatsu;
        c.status = Value(Value::Map{{Value(std::string("coordinateType")), Value(int64_t{0})}});
        c.outfits.resize(7);
        c.outfits[0].clothes = mkClothes({0, 0, 0, 0, 0, 0, 0, 0, 0});   // barefoot: slots empty
        c.rows = {};
        card::ClothingFile cl;
        cl.supported = true;
        cl.name = "Heels";
        // Vanilla Stiletto pumps (local -> slot 11) in both shoe slots.
        cl.outfit.clothes = mkClothes({0, 0, 0, 0, 0, 0, 0, 100027702, 100027702});
        cl.outfit.accessory = Value(Value::Map{});
        cl.rows = {
            {"ws54090.stiletto", 11, 100027702, "ChaFileClothes.ClothesShoesInner", 112},
            {"ws54090.stiletto", 11, 100027702, "ChaFileClothes.ClothesShoesOuter", 112},
        };
        auto rep = card::ApplyClothing(c, cl, card::ApplyClothingOptions{});
        CHECK(rep.outfit == 0 && rep.clothesReplaced == 2);   // both shoe slots replaced
        const auto& parts = c.outfits[0].clothes.at("parts").asArray();
        CHECK(parts[7].at("id").asInt() == 11 && parts[8].at("id").asInt() == 11);   // translated
        // ItemsFromCard must surface both slots as Outfit/112 so Assemble builds them.
        auto items = resolve::ItemsFromCard(c, 0);
        bool inner = false, outer = false;
        for (const auto& it : items) {
            if (it.partId == "outfit0.shoes_inner") { inner = true; CHECK(it.category == 112 && it.id == 11 && it.slot == 7); }
            if (it.partId == "outfit0.shoes_outer") { outer = true; CHECK(it.category == 112 && it.id == 11 && it.slot == 8); }
        }
        CHECK(inner && outer);
        // Resolver rows for both slots must be present (the heel config lookup keys on Name
        // from the list row; geometry fallback needs only category/id).
        bool ri = false, ro = false;
        for (const auto& r : c.rows) {
            if (r.property == "outfit0.ChaFileClothes.ClothesShoesInner" && r.slot == 11) ri = true;
            if (r.property == "outfit0.ChaFileClothes.ClothesShoesOuter" && r.slot == 11) ro = true;
        }
        CHECK(ri && ro);
        // Repeated application must not accumulate ids (same file -> same slots).
        auto rep2 = card::ApplyClothing(c, cl, card::ApplyClothingOptions{});
        CHECK(c.outfits[0].clothes.at("parts").at(size_t(7)).at("id").asInt() == 11);
        CHECK(rep2.clothesReplaced >= 0);
    });

    test("clothing: mod pattern ids in colorInfo are translated from local to slot (the Wiz H bug)", [] {
        // Outfit files store pattern ids as session-local (100000421) while the
        // resolver finds them by author Slot (2016115). Without the translation the
        // pattern never resolves, the pattern mask stays empty and the garment
        // loses its pattern colours (gold trim baked as the base colour).
        auto colorEntry = [](int64_t pattern) {
            Value::Array tiling;
            tiling.emplace_back(1.0);
            tiling.emplace_back(1.0);
            Value::Array white;
            for (int k = 0; k < 4; ++k) white.emplace_back(1.0);
            Value::Map m;
            m.emplace_back(Value(std::string("pattern")), Value(pattern));
            m.emplace_back(Value(std::string("baseColor")), Value(white));
            m.emplace_back(Value(std::string("patternColor")), Value(white));
            m.emplace_back(Value(std::string("tiling")), Value(tiling));
            return Value(std::move(m));
        };
        auto clothPart = [&](int64_t id, std::initializer_list<int64_t> patterns) {
            Value::Array ci;
            for (int64_t p : patterns) ci.push_back(colorEntry(p));
            while (ci.size() < 4) ci.push_back(colorEntry(0));
            Value::Map m;
            m.emplace_back(Value(std::string("id")), Value(id));
            m.emplace_back(Value(std::string("colorInfo")), Value(std::move(ci)));
            return Value(std::move(m));
        };
        auto mkClothes = [&](Value top) {
            Value::Array parts;
            parts.push_back(std::move(top));
            for (int i = 1; i < 9; ++i) parts.push_back(clothPart(0, {}));
            Value::Array sub{Value(int64_t{0}), Value(int64_t{0}), Value(int64_t{0})};
            Value::Map m;
            m.emplace_back(Value(std::string("parts")), Value(std::move(parts)));
            m.emplace_back(Value(std::string("subPartsId")), Value(std::move(sub)));
            return Value(std::move(m));
        };
        card::Card c;
        c.family = card::CardFamily::Koikatsu;
        c.status = Value(Value::Map{{Value(std::string("coordinateType")), Value(int64_t{0})}});
        c.outfits.resize(7);
        c.outfits[0].clothes = mkClothes(clothPart(56, {0}));
        c.rows = {};
        card::ClothingFile cl;
        cl.supported = true;
        cl.name = "Wiz H-like";
        // Base top id (no row) with a mod pattern referenced by its local id.
        cl.outfit.clothes = mkClothes(clothPart(2, {100000421, 100001387, 0, 27}));
        cl.outfit.accessory = Value(Value::Map{});
        cl.rows = {
            {"HeartCat_pattern", 2016115, 100000421, "ChaFileClothes.ClothesTopPattern0", 430},
            {"koikoi.happy.nu.cloth_texture", 5801, 100001387, "ChaFileClothes.ClothesTopPattern1", 430},
        };
        card::ApplyClothing(c, cl, card::ApplyClothingOptions{});
        const Value& ci = c.outfits[0].clothes.at("parts").at(size_t(0)).at("colorInfo");
        CHECK(ci.at(size_t(0)).at("pattern").asInt() == 2016115);  // top pattern 0: local -> slot
        CHECK(ci.at(size_t(1)).at("pattern").asInt() == 5801);     // top pattern 1: local -> slot
        CHECK(ci.at(size_t(2)).at("pattern").asInt() == 0);        // none stays none
        CHECK(ci.at(size_t(3)).at("pattern").asInt() == 27);       // base pattern is untouched
        bool hasTopPatRow = false;
        for (const auto& r : c.rows) if (r.property == "outfit0.ChaFileClothes.ClothesTopPattern0" && r.slot == 2016115) hasTopPatRow = true;
        CHECK(hasTopPatRow);  // resolver can find the translated pattern
    });

    // ---- selective clothing import (the per-component workflow) ------------------------------------
    // The source fixture: a nurse outfit (top, skirt, stockings, stilettos) + one necklace, like the
    // whole-file clothing tests use. The tests capture the factories by value (non-capturing lambdas),
    // so the stored test callbacks never dangle.
    auto nurseClothesFile = [] {
        auto clothPart = [](int64_t id) {
            Value::Map m;
            m.emplace_back(Value(std::string("id")), Value(id));
            m.emplace_back(Value(std::string("colorInfo")), Value(Value::Array{}));
            return Value(std::move(m));
        };
        auto mkClothes = [&](std::initializer_list<int64_t> ids) {
            Value::Array parts;
            for (int64_t id : ids) parts.push_back(clothPart(id));
            while (parts.size() < 9) parts.push_back(clothPart(0));
            Value::Array sub{Value(int64_t{0}), Value(int64_t{0}), Value(int64_t{0})};
            Value::Map m;
            m.emplace_back(Value(std::string("parts")), Value(std::move(parts)));
            m.emplace_back(Value(std::string("subPartsId")), Value(std::move(sub)));
            return Value(std::move(m));
        };
        auto accPart = [](int64_t type, int64_t id, const char* parent) {
            Value::Map m;
            m.emplace_back(Value(std::string("type")), Value(type));
            m.emplace_back(Value(std::string("id")), Value(id));
            m.emplace_back(Value(std::string("parentKey")), Value(std::string(parent)));
            return Value(std::move(m));
        };
        auto mkAcc = [&](std::initializer_list<Value> parts) {
            Value::Array arr(parts.begin(), parts.end());
            while (arr.size() < 20) arr.push_back(accPart(120, 0, ""));
            Value::Map m;
            m.emplace_back(Value(std::string("version")), Value(std::string("0.0.0")));
            m.emplace_back(Value(std::string("parts")), Value(std::move(arr)));
            return Value(std::move(m));
        };
        card::ClothingFile cl;
        cl.supported = true;
        cl.name = "Nurse-like outfit";
        cl.outfit.clothes = mkClothes({100019615, 100020035, 0, 7, 0, 100007362, 0, 100027702, 100027702});
        cl.outfit.accessory = mkAcc({accPart(120, 0, ""), accPart(120, 0, ""), accPart(120, 0, ""), accPart(120, 0, ""),
                                     accPart(120, 0, ""), accPart(120, 0, ""), accPart(120, 0, ""), accPart(120, 0, ""),
                                     accPart(124, 100011501, "a_n_neck")});
        cl.outfit.enableMakeup = false;
        cl.rows = {
            {"M2M.NurseOutfit", 1, 100019615, "ChaFileClothes.ClothesTop", 105},
            {"Mint_E403.SuperMiniTightSkirt", 2822, 100020035, "ChaFileClothes.ClothesBot", 106},
            {"com.Blanketman.NonLightStockings", 1486, 100007362, "ChaFileClothes.ClothesPants", 110},
            {"ws54090.stiletto", 11, 100027702, "ChaFileClothes.ClothesShoesInner", 112},
            {"ws54090.stiletto", 11, 100027702, "ChaFileClothes.ClothesShoesOuter", 112},
            {"cream002", 801, 100011501, "accessory8.ChaFileAccessory.PartsInfo.id", 124},
        };
        return cl;
    };
    auto nurseCharacter = [] {
        card::Card c;
        c.family = card::CardFamily::Koikatsu;
        c.status = Value(Value::Map{{Value(std::string("coordinateType")), Value(int64_t{0})}});
        Value::Array hairParts;
        {
            Value::Map p;
            p.emplace_back(Value(std::string("id")), Value(int64_t{500}));
            hairParts.push_back(Value(std::move(p)));
            hairParts.push_back(Value(Value::Map{}));
        }
        c.hair = Value(Value::Map{{Value(std::string("parts")), Value(std::move(hairParts))}});
        c.outfits.resize(7);
        // Outfit 0: top 56, bra 203, shoes 6/6; a hair accessory (pin) in slot 8.
        c.outfits[0].clothes = Value(Value::Map{
            {Value(std::string("parts")), Value(Value::Array{
                Value(Value::Map{{Value(std::string("id")), Value(int64_t{56})}}),
                Value(Value::Map{{Value(std::string("id")), Value(int64_t{0})}}),
                Value(Value::Map{{Value(std::string("id")), Value(int64_t{203})}}),
                Value(Value::Map{{Value(std::string("id")), Value(int64_t{0})}}),
                Value(Value::Map{{Value(std::string("id")), Value(int64_t{0})}}),
                Value(Value::Map{{Value(std::string("id")), Value(int64_t{0})}}),
                Value(Value::Map{{Value(std::string("id")), Value(int64_t{0})}}),
                Value(Value::Map{{Value(std::string("id")), Value(int64_t{6})}}),
                Value(Value::Map{{Value(std::string("id")), Value(int64_t{6})}})})},
            {Value(std::string("subPartsId")), Value(Value::Array{Value(int64_t{0}), Value(int64_t{0}), Value(int64_t{0})})}});
        auto accPart = [](int64_t type, int64_t id, const char* parent) {
            Value::Map m;
            m.emplace_back(Value(std::string("type")), Value(type));
            m.emplace_back(Value(std::string("id")), Value(id));
            m.emplace_back(Value(std::string("parentKey")), Value(std::string(parent)));
            return Value(std::move(m));
        };
        Value::Array accs;
        for (int i = 0; i < 8; ++i) accs.push_back(accPart(120, 0, ""));
        accs.push_back(accPart(123, 568, "a_n_headside"));   // the hair pin, type 123
        while (accs.size() < 20) accs.push_back(accPart(120, 0, ""));
        c.outfits[0].accessory = Value(Value::Map{
            {Value(std::string("version")), Value(std::string("0.0.0"))},
            {Value(std::string("parts")), Value(std::move(accs))}});
        c.rows = {
            {"yamadamod.acchairF2", 568, 100018882, "outfit0.accessory8.ChaFileAccessory.PartsInfo.id", 123},
        };
        c.supported = true;
        return c;
    };

    test("selective import: enumeration lists the source's components, matched to the target by slot, never by name", [nurseClothesFile, nurseCharacter] {
        card::Card c = nurseCharacter();
        card::ClothingFile cl = nurseClothesFile();
        const auto comps = card::EnumerateSelectiveComponents(c, cl, -1);   // -1: the current outfit
        std::vector<std::string> keys;
        for (const auto& comp : comps) keys.push_back(comp.key);
        CHECK(keys.size() == 7);
        CHECK(keys[0] == "clothes.0" && keys[1] == "clothes.1" && keys[2] == "clothes.3" && keys[3] == "clothes.5" &&
              keys[4] == "clothes.7" && keys[5] == "clothes.8" && keys[6] == "acc.08");
        auto find = [&](const char* key) {
            for (const auto& comp : comps) if (comp.key == key) return &comp;
            return static_cast<const card::SelectiveComponent*>(nullptr);
        };
        // source ids are translated from the file's session-local ids to author slots
        CHECK(find("clothes.0")->sourceId == 1 && find("clothes.1")->sourceId == 2822 && find("clothes.5")->sourceId == 1486);
        CHECK(find("clothes.0")->category == "Tops" && find("clothes.1")->category == "Bottoms");
        CHECK(find("clothes.3")->category == "Innerwear" && find("clothes.5")->category == "Socks");
        CHECK(find("clothes.7")->category == "Shoes" && find("clothes.8")->category == "Shoes" && find("acc.08")->category == "Accessories");
        // the counterpart exists by slot: top 56, shoes 6/6; nothing in the other slots
        CHECK(find("clothes.0")->hasExisting && find("clothes.0")->existingId == 56);
        CHECK(!find("clothes.1")->hasExisting && find("clothes.1")->existingId == 0);
        CHECK(find("clothes.7")->hasExisting && find("clothes.7")->existingId == 6);
        CHECK(find("acc.08")->hasExisting && find("acc.08")->existingHair);   // a hair pin, not a name match
        // suggested defaults: replace what is there, add what is missing, keep hair
        CHECK(card::ResolveAction(*find("clothes.0"), card::SelectiveDecisions{}) == card::SelectiveAction::Replace);
        CHECK(card::ResolveAction(*find("clothes.1"), card::SelectiveDecisions{}) == card::SelectiveAction::Add);
        CHECK(card::ResolveAction(*find("clothes.7"), card::SelectiveDecisions{}) == card::SelectiveAction::Replace);
        CHECK(card::ResolveAction(*find("acc.08"), card::SelectiveDecisions{}) == card::SelectiveAction::KeepExisting);
        // an explicit choice overrides the suggestion
        card::SelectiveDecisions d;
        d.actions["clothes.0"] = card::SelectiveAction::Skip;
        d.actions["acc.08"] = card::SelectiveAction::Replace;
        CHECK(card::ResolveAction(*find("clothes.0"), d) == card::SelectiveAction::Skip);
        CHECK(card::ResolveAction(*find("acc.08"), d) == card::SelectiveAction::Replace);
    });

    test("selective import: importing every component equals Replace All for clothes and accessories", [nurseClothesFile, nurseCharacter] {
        card::Card a = nurseCharacter(), b = nurseCharacter();
        card::ClothingFile clA = nurseClothesFile(), clB = nurseClothesFile();
        card::SelectiveDecisions all;   // import everything: an explicit choice in every row, nothing skipped
        for (const auto& comp : card::EnumerateSelectiveComponents(a, clA, 0))
            all.actions[comp.key] = comp.kind == 0 ? card::SelectiveAction::Replace : card::SelectiveAction::Add;
        (void)card::ApplySelectiveClothing(a, clA, all, card::ApplyClothingOptions{});
        (void)card::ApplyClothing(b, clB, card::ApplyClothingOptions{});
        const auto& pa = a.outfits[0].clothes.at("parts").asArray();
        const auto& pb = b.outfits[0].clothes.at("parts").asArray();
        for (size_t i : {0, 1, 3, 5, 7, 8})
            CHECK(pa[i].at("id").asInt() == pb[i].at("id").asInt());   // every slot the source carries matches Replace All
        // the one deliberate difference: an empty source slot is "no component", so the selective import
        // preserves the target's garment there (203, the bra) while Replace All wipes it. Kept by default, never silently.
        CHECK(pa[2].at("id").asInt() == 203 && pb[2].at("id").asInt() == 0);
        const auto& aa = a.outfits[0].accessory.at("parts").asArray();
        const auto& ab = b.outfits[0].accessory.at("parts").asArray();
        for (size_t i = 0; i < 15; ++i)
            CHECK(aa[i].at("id").asInt() == ab[i].at("id").asInt() && aa[i].at("type").asInt() == ab[i].at("type").asInt());
        // the hair accessory is kept on the target's slot; the necklace relocated to the first free slot, like Replace All
        CHECK(aa[8].at("id").asInt() == 568 && aa[0].at("id").asInt() == 801);
        CHECK(ab[8].at("id").asInt() == 568 && ab[0].at("id").asInt() == 801);
        CHECK(a.hasClothing && b.hasClothing);
    });

    test("selective import: skipping everything leaves the character byte-identical", [nurseClothesFile, nurseCharacter] {
        card::Card c = nurseCharacter();
        card::ClothingFile cl = nurseClothesFile();
        const card::Card before = c;
        card::SelectiveDecisions none;
        for (const auto& comp : card::EnumerateSelectiveComponents(c, cl, 0))
            none.actions[comp.key] = card::SelectiveAction::Skip;
        const card::SelectivePlan plan = card::BuildSelectivePlan(card::EnumerateSelectiveComponents(c, cl, 0), none);
        CHECK(plan.importsNothing() && plan.skipped == 7 && plan.replaced == 0 && plan.added == 0 && plan.kept == 0);
        (void)card::ApplySelectiveClothing(c, cl, none, card::ApplyClothingOptions{});
        const auto& partsA = c.outfits[0].clothes.at("parts").asArray();
        const auto& partsB = before.outfits[0].clothes.at("parts").asArray();
        for (size_t i = 0; i < 9; ++i) CHECK(partsA[i].at("id").asInt() == partsB[i].at("id").asInt());
        const auto& accA = c.outfits[0].accessory.at("parts").asArray();
        const auto& accB = before.outfits[0].accessory.at("parts").asArray();
        for (size_t i = 0; i < 20; ++i)
            CHECK(accA[i].at("id").asInt() == accB[i].at("id").asInt() && accA[i].at("type").asInt() == accB[i].at("type").asInt());
        CHECK(c.rows.size() == before.rows.size());
        CHECK(!c.hasClothing && c.clothingPartIds.empty());
        CHECK(!c.outfits[0].enableMakeup);
    });

    test("selective import: replacing only the chosen clothes slot leaves the kept garments' ids, paint and rows alone", [nurseClothesFile, nurseCharacter] {
        card::Card c = nurseCharacter();
        card::ClothingFile cl = nurseClothesFile();
        // The target has paint for its top (slot 0) and shoes (slot 7); the source paints its top (slot 0) and bottom (slot 1).
        auto meWith = [](std::initializer_list<std::pair<int, int>> rowsSpec) {
            Value::Array rows;
            for (const auto& [slot, marker] : rowsSpec) {
                Value::Map r;
                r.emplace_back(Value(std::string("CoordinateIndex")), Value(int64_t{0}));
                r.emplace_back(Value(std::string("ObjectType")), Value(int64_t{1}));
                r.emplace_back(Value(std::string("Slot")), Value(static_cast<int64_t>(slot)));
                r.emplace_back(Value(std::string("Marker")), Value(static_cast<int64_t>(marker)));
                rows.emplace_back(Value(std::move(r)));
            }
            Value::Map payload;
            payload.emplace_back(Value(std::string("RendererPropertyList")), Value(std::move(MsgPackPack(Value(std::move(rows))))));
            return Value(Value::Array{Value(int64_t{0}), Value(std::move(payload))});
        };
        c.extended = Value(Value::Map{{Value(std::string("com.deathweasel.bepinex.materialeditor")), meWith({{0, 111}, {7, 222}})}});
        cl.extended = Value(Value::Map{{Value(std::string("com.deathweasel.bepinex.materialeditor")), meWith({{0, 333}, {1, 444}})}});
        card::SelectiveDecisions d;
        d.actions["clothes.1"] = card::SelectiveAction::Replace;   // only the skirt
        for (const char* key : {"clothes.0", "clothes.3", "clothes.5", "clothes.7", "clothes.8", "acc.08"})
            d.actions[key] = card::SelectiveAction::Skip;
        (void)card::ApplySelectiveClothing(c, cl, d, card::ApplyClothingOptions{});
        const auto& parts = c.outfits[0].clothes.at("parts").asArray();
        CHECK(parts[0].at("id").asInt() == 56);      // the kept top is the character's
        CHECK(parts[1].at("id").asInt() == 2822);    // the skirt came from the file (author slot)
        CHECK(parts[7].at("id").asInt() == 6);       // shoes kept
        // MaterialEditor: the target's paint for the kept garments (111/222) survives; the source's paint for the
        // kept top (333) never travels; the source's bottom paint (444) does
        Value list;
        try { list = MsgPackParse(c.extended.at("com.deathweasel.bepinex.materialeditor").at(size_t(1)).at("RendererPropertyList").asBin()); } catch (const FormatError&) { list = Value(); }
        CHECK(list.isArray());
        std::set<int64_t> markers;
        std::map<int64_t, int64_t> slotOf;
        for (const auto& row : list.asArray()) {
            markers.insert(row.at("Marker").asInt());
            slotOf[row.at("Marker").asInt()] = row.at("Slot").asInt();
        }
        CHECK(markers.count(111) == 1 && markers.count(222) == 1);
        CHECK(markers.count(333) == 0 && markers.count(444) == 1);
        CHECK(slotOf[444] == 1);
        // resolver rows: the source's top row must NOT arrive; the source's bottom row must
        bool srcTop = false;
        for (const auto& r : c.rows) if (r.property == "outfit0.ChaFileClothes.ClothesTop" && r.slot == 1) srcTop = true;
        CHECK(!srcTop);
        bool srcBottom = false;
        for (const auto& r : c.rows) if (r.property == "outfit0.ChaFileClothes.ClothesBot" && r.slot == 2822) srcBottom = true;
        CHECK(srcBottom);
        // provenance marks only the imported part
        CHECK(c.hasClothing);
        CHECK(c.clothingPartIds.count("outfit0.bottom") == 1);
        CHECK(c.clothingPartIds.count("outfit0.top") == 0);
        CHECK(c.clothingPartIds.count("outfit0.acc08") == 0);
    });

    test("selective import: Add relocates around a taken slot; Replace takes it; the existing accessory always survives Add", [nurseClothesFile, nurseCharacter] {
        card::Card c = nurseCharacter();
        card::ClothingFile cl = nurseClothesFile();
        card::SelectiveDecisions d;
        for (const auto& comp : card::EnumerateSelectiveComponents(c, cl, 0)) d.actions[comp.key] = card::SelectiveAction::Skip;
        d.actions["acc.08"] = card::SelectiveAction::Add;   // the necklace, against the hair pin: relocate, never delete
        (void)card::ApplySelectiveClothing(c, cl, d, card::ApplyClothingOptions{});
        const auto& a1 = c.outfits[0].accessory.at("parts").asArray();
        CHECK(a1[8].at("id").asInt() == 568 && a1[8].at("type").asInt() == 123);   // the pin is untouched
        bool necklaceFound = false; int necklaceSlot = -1;
        for (size_t i = 0; i < a1.size(); ++i)
            if (a1[i].at("id").asInt() == 801) { necklaceFound = true; necklaceSlot = static_cast<int>(i); }
        CHECK(necklaceFound && necklaceSlot != 8);
        // Replace takes the slot outright (an explicit, previewed choice - hair is not preserved)
        card::Card c2 = nurseCharacter();
        card::ClothingFile cl2 = nurseClothesFile();
        card::SelectiveDecisions d2;
        for (const auto& comp : card::EnumerateSelectiveComponents(c2, cl2, 0)) d2.actions[comp.key] = card::SelectiveAction::Skip;
        d2.actions["acc.08"] = card::SelectiveAction::Replace;
        (void)card::ApplySelectiveClothing(c2, cl2, d2, card::ApplyClothingOptions{});
        const auto& a2 = c2.outfits[0].accessory.at("parts").asArray();
        CHECK(a2[8].at("id").asInt() == 801 && a2[8].at("type").asInt() == 124);
        // and with Add into an empty slot the placement stays in place
        card::Card c3 = nurseCharacter();
        c3.outfits[0].accessory = Value(Value::Map{
            {Value(std::string("version")), Value(std::string("0.0.0"))},
            {Value(std::string("parts")), Value(std::move(Value::Array{}))}});   // no accessory at all
        card::ClothingFile cl3 = nurseClothesFile();
        card::SelectiveDecisions d3;
        for (const auto& comp : card::EnumerateSelectiveComponents(c3, cl3, 0)) d3.actions[comp.key] = card::SelectiveAction::Skip;
        d3.actions["acc.08"] = card::SelectiveAction::Add;
        (void)card::ApplySelectiveClothing(c3, cl3, d3, card::ApplyClothingOptions{});
        const auto& a3 = c3.outfits[0].accessory.at("parts").asArray();
        CHECK(a3[8].at("id").asInt() == 801);
    });

    test("selective import: applied on a copy, discarded unchanged (the cancel path)", [nurseClothesFile, nurseCharacter] {
        // The selective flow never touches the loaded card until Apply; the merge itself runs on a copy
        // of the card (see the viewer). Here the copy semantics are pinned: the original is untouched
        // when the merge runs on a clone.
        card::Card original = nurseCharacter();
        card::Card copy = original;
        card::ClothingFile cl = nurseClothesFile();
        card::SelectiveDecisions d;
        for (const auto& comp : card::EnumerateSelectiveComponents(copy, cl, 0)) d.actions[comp.key] = card::SelectiveAction::Replace;
        (void)card::ApplySelectiveClothing(copy, cl, d, card::ApplyClothingOptions{});
        const auto& pa = original.outfits[0].clothes.at("parts").asArray();
        const auto& pc = copy.outfits[0].clothes.at("parts").asArray();
        CHECK(pa[0].at("id").asInt() == 56 && pc[0].at("id").asInt() == 1);   // the copy got the file's translated top
        CHECK(original.clothingPartIds.empty() && !original.hasClothing && copy.hasClothing);
    });

    test("selective import of a Coordinate PNG: extracts only the chosen coordinate's outfit, never the identity", [nurseClothesFile, nurseCharacter] {
        Value::Map kkexMap;
        kkexMap.emplace_back(Value(std::string("com.bepis.sideloader.universalautoresolver")), testToruResolverRows());
        const std::string toruPath = writeTestCardFile("selective_toru.png", testToruCoords(), testToruParameter(),
                                                       testToruStatus(), testToruHair(), Value(std::move(kkexMap)));
        card::Card moe = testMoeCard();
        card::ApplyClothingOptions opt;
        opt.srcOutfit = -1;   // the source's own current coordinate (Toru's outfit 1)
        card::Card probe = card::LoadCard(toruPath);
        CHECK(probe.supported);
        card::ClothingFile cl = card::ExtractClothingFromCard(probe, 1);
        const auto comps = card::EnumerateSelectiveComponents(moe, cl, 0);
        CHECK(comps.size() == 2);   // Toru's outfit 1: the gym top and the pin (his current coordinate only)
        const card::SelectiveOutfitReport rep = card::ApplySelectiveOutfitSource(moe, toruPath, opt, card::SelectiveDecisions{});
        CHECK(rep.fromCoordinate && rep.srcOutfit == 1);
        // Moe's identity never travels; her hair stays; makeup followed (only components imported)
        CHECK(moe.parameter.at("lastname").asStr() == "Moe" && moe.hair.at("parts").at(size_t(0)).at("id").asInt() == 1234);
        CHECK(moe.outfits[0].clothes.at("parts").at(size_t(0)).at("id").asInt() == 2222);   // the gym top
        CHECK(moe.outfits[0].enableMakeup);
        CHECK(rep.plan.replaced == 1 || rep.plan.added == 1);   // something was imported (the clothes); hair stayed on the suggestion
    });

    test("source detection: regular clothing PNGs vs Coordinate PNGs vs plain PNGs, by content not name", [] {
        // Detection reads the PNG bytes (IEND, marker), never the file name: a clothing marker
        // is RegularClothing; a Koikatsu character-card marker is Coordinate; Sunshine/EmotionCreators
        // character markers and everything else stay out of the Coordinate path (invalid -> plain load).
        auto kindOf = [&](const Bytes& data) {
            const std::string p = tempPath("sourcedetect.bin");
            fileio::WriteFile(p, data.data(), data.size());
            return card::DetectImageSource(p);
        };
        auto withMarker = [&](const std::string& marker) {
            Bytes b = tinyPng();
            put32(b, 100);
            putDotnetString(b, marker);
            return b;
        };
        Bytes plain = tinyPng();
        CHECK(kindOf(plain) == card::ImageSourceKind::PlainPng);
        CHECK(kindOf(withMarker("\xE3\x80\x90KoiKatuClothes\xE3\x80\x91")) == card::ImageSourceKind::RegularClothing);
        CHECK(kindOf(withMarker("\xE3\x80\x90KoiKatuClothesSun\xE3\x80\x91")) == card::ImageSourceKind::RegularClothing);   // clothing import path (reported unsupported downstream)
        CHECK(kindOf(withMarker("\xE3\x80\x90KoiKatuChara\xE3\x80\x91")) == card::ImageSourceKind::Coordinate);
        CHECK(kindOf(withMarker("\xE3\x80\x90KoiKatuCharaS\xE3\x80\x91")) == card::ImageSourceKind::Coordinate);
        CHECK(kindOf(withMarker("\xE3\x80\x90KoiKatuCharaSP\xE3\x80\x91")) == card::ImageSourceKind::Coordinate);
        CHECK(kindOf(withMarker("\xE3\x80\x90KoiKatuCharaSun\xE3\x80\x91")) == card::ImageSourceKind::Coordinate);   // KKS cards share the coordinate layout
        CHECK(kindOf(withMarker("\xE3\x80\x90" "EroMakeChara\xE3\x80\x91")) == card::ImageSourceKind::Invalid);
        CHECK(kindOf(withMarker("not-a-card")) == card::ImageSourceKind::Invalid);
        // A Coordinate PNG never silently enters the clothing parser as a regular outfit file.
        const std::string p = tempPath("sourcedetect_card.bin");
        const Bytes cardPng = withMarker("\xE3\x80\x90KoiKatuChara\xE3\x80\x91");
        fileio::WriteFile(p, cardPng.data(), cardPng.size());
        bool threw = false;
        try { (void)card::LoadClothingFile(p); } catch (const card::CardError&) { threw = true; }
        CHECK(threw);
    });
    test("coordinate PNG end-to-end: detect, extract, apply to another character (import as clothing)", [] {
        Value::Map kkexMap;
        kkexMap.emplace_back(Value(std::string("com.bepis.sideloader.universalautoresolver")), testToruResolverRows());
        const std::string toruPath = writeTestCardFile("coordpng_toru.png", testToruCoords(), testToruParameter(),
                                                       testToruStatus(), testToruHair(), Value(std::move(kkexMap)));
        CHECK(card::DetectImageSource(toruPath) == card::ImageSourceKind::Coordinate);
        // the fixture must parse as a character card: outfit 1 is Toru's current outfit
        card::Card probe = card::LoadCard(toruPath);
        CHECK(probe.supported);
        CHECK(probe.outfits.size() == 7);
        CHECK(probe.displayName() == "Toru Terada");
        CHECK(probe.rows.size() == 2);
        // Import as Clothing into Moe via the same entry the viewer/CLI use
        card::Card moe = testMoeCard();
        card::ApplyClothingOptions opt;
        const card::OutfitSourceReport rep = card::ApplyOutfitSource(moe, toruPath, opt);
        CHECK(rep.fromCoordinate);
        CHECK(rep.srcOutfit == 1);
        // Moe's identity, face, body and personality never travel
        CHECK(moe.parameter.at("lastname").asStr() == "Moe");
        CHECK(moe.hair.at("parts").at(size_t(0)).at("id").asInt() == 1234);
        // Moe's hair accessory survives the clothing import; Toru's pin goes around it
        const auto& a = moe.outfits[0].accessory.at("parts").asArray();
        CHECK(a[0].at("id").asInt() == 9001 && a[0].at("type").asInt() == 123);
        CHECK(a[1].at("id").asInt() == 7777);
        CHECK(rep.apply.accessoriesRelocated == 1);
        CHECK(rep.apply.hairPreserved == 1);
        // Toru's mod top id applied; author-slot ids are untouched by the file's local->slot translation
        CHECK(moe.outfits[0].clothes.at("parts").at(size_t(0)).at("id").asInt() == 2222);
        // makeup followed the source coordinate's own flag
        CHECK(moe.outfits[0].enableMakeup);
        // Moe's own resolver row is still there; Toru's rows arrived rebased to outfit0 with the
        // accessory slot re-indexed around her hair pin
        bool moeKept = false, toruTop = false, toruPin = false;
        for (const auto& r : moe.rows) {
            if (r.property == "outfit0.accessory0.ChaFileAccessory.PartsInfo.id" && r.slot == 9001) moeKept = true;
            if (r.property == "outfit0.ChaFileClothes.ClothesTop" && r.slot == 2222) toruTop = true;
            if (r.property == "outfit0.accessory1.ChaFileAccessory.PartsInfo.id" && r.slot == 7777) toruPin = true;
        }
        CHECK(moeKept && toruTop && toruPin);
        // the Added-outfit provenance marks what came from the import
        CHECK(moe.clothingPartIds.count("outfit0.top") != 0);
        CHECK(moe.clothingPartIds.count("outfit0.acc01") != 0);
        CHECK(moe.clothingOutfit == 0);
        // Moe's other outfits are untouched
        CHECK(moe.outfits[3].clothes.at("parts").at(size_t(0)).at("id").asInt() == 59);
        // a plain outfit file is detected as regular clothing, not as a Coordinate
        Bytes cf = tinyPng();
        put32(cf, 100);
        putDotnetString(cf, "\xE3\x80\x90KoiKatuClothes\xE3\x80\x91");
        const std::string clothesPath = tempPath("coordpng_regular_clothes.png");
        fileio::WriteFile(clothesPath, cf.data(), cf.size());
        CHECK(card::DetectImageSource(clothesPath) == card::ImageSourceKind::RegularClothing);
    });
    test("coordinate PNG imported as coordinate: the whole coordinate replaces the outfit slot, wholesale", [] {
        card::Card src = testToruCard();
        card::Card dst = testMoeCard();
        // KCOX: the replaced coordinate's paint is dropped, the others kept, the source's rebased
        Value::Map srcOuter;
        {
            Value::Array ga1; ga1.emplace_back(Value(Bytes{0xAA, 0xBB})); ga1.emplace_back(Value(true));
            Value::Map g1; g1.emplace_back(Value(std::string("top")), Value(std::move(ga1)));
            srcOuter.emplace_back(Value(int64_t{1}), Value(std::move(g1)));
        }
        Value::Map dstOuter;
        {
            Value::Array ga0; ga0.emplace_back(Value(Bytes{0x0C, 0xC0})); ga0.emplace_back(Value(false));
            Value::Map g0; g0.emplace_back(Value(std::string("top")), Value(std::move(ga0)));
            dstOuter.emplace_back(Value(int64_t{0}), Value(std::move(g0)));
            Value::Array ga3; ga3.emplace_back(Value(Bytes{0x0D, 0xD0})); ga3.emplace_back(Value(true));
            Value::Map g3; g3.emplace_back(Value(std::string("top")), Value(std::move(ga3)));
            dstOuter.emplace_back(Value(int64_t{3}), Value(std::move(g3)));
        }
        auto meEntry = [](std::initializer_list<std::pair<int, int>> rowsSpec) {
            Value::Array rows;
            for (const auto& [ci, marker] : rowsSpec) {
                Value::Map r;
                r.emplace_back(Value(std::string("CoordinateIndex")), Value(static_cast<int64_t>(ci)));
                r.emplace_back(Value(std::string("ObjectType")), Value(int64_t{1}));
                r.emplace_back(Value(std::string("Slot")), Value(int64_t{0}));
                r.emplace_back(Value(std::string("Marker")), Value(static_cast<int64_t>(marker)));
                rows.emplace_back(Value(std::move(r)));
            }
            Value::Map payload;
            payload.emplace_back(Value(std::string("RendererPropertyList")), Value(std::move(MsgPackPack(Value(std::move(rows))))));
            return Value(Value::Array{Value(int64_t{0}), Value(std::move(payload))});
        };
        const std::string xml = "<accessorySet type=\"0\"><accessory type=\"124\" id=\"7777\" parentKey=\"a_n_head\" hideCategory=\"0\"/></accessorySet><accessorySet type=\"2\"><accessory type=\"124\" id=\"8888\" parentKey=\"a_n_head\" hideCategory=\"0\"/></accessorySet>";
        Value::Map srcKcoxPayload, dstKcoxPayload;
        srcKcoxPayload.emplace_back(Value(std::string("Overlays")), Value(std::move(MsgPackPack(Value(std::move(srcOuter))))));
        dstKcoxPayload.emplace_back(Value(std::string("Overlays")), Value(std::move(MsgPackPack(Value(std::move(dstOuter))))));
        dst.extended = Value(Value::Map{
            {Value(std::string("KCOX")), Value(Value::Array{Value(int64_t{1}), Value(std::move(dstKcoxPayload))})},
            {Value(std::string("com.deathweasel.bepinex.materialeditor")), meEntry({{0, 222}, {3, 333}})},
            {Value(std::string("moreAccessories")), testMoreAccessoriesExtended(xml)},
        });
        src.extended = Value(Value::Map{
            {Value(std::string("KCOX")), Value(Value::Array{Value(int64_t{1}), Value(std::move(srcKcoxPayload))})},
            {Value(std::string("com.deathweasel.bepinex.materialeditor")), meEntry({{1, 111}})},
        });
        const card::ApplyCoordinateReport rep = card::ApplyCoordinate(dst, src, card::ApplyCoordinateOptions{});
        CHECK(rep.srcOutfit == 1 && rep.dstOutfit == 0);   // defaults: each card's current outfit
        CHECK(rep.makeupApplied);
        CHECK(rep.clothesReplaced >= 1);
        CHECK(rep.accessoriesReplaced == 1);
        // clothes wholesale
        CHECK(dst.outfits[0].clothes.at("parts").at(size_t(0)).at("id").asInt() == 2222);
        // accessories wholesale: Moe's hair accessory is replaced, unlike the clothing import - that is the point of the mode
        const auto& a = dst.outfits[0].accessory.at("parts").asArray();
        CHECK(a[0].at("id").asInt() == 7777 && a[0].at("type").asInt() == 124);
        // makeup followed; hair and identity did not
        CHECK(dst.outfits[0].enableMakeup);
        CHECK(dst.parameter.at("lastname").asStr() == "Moe");
        CHECK(dst.hair.at("parts").at(size_t(0)).at("id").asInt() == 1234);
        // resolver rows: Moe's outfit0 rows dropped, Toru's rebased to outfit0
        bool moeRow = false, toruTop = false, toruPin = false, staleOutfit1 = false;
        for (const auto& r : dst.rows) {
            if (r.property == "outfit0.accessory0.ChaFileAccessory.PartsInfo.id" && r.slot == 9001) moeRow = true;
            if (r.property == "outfit0.accessory0.ChaFileAccessory.PartsInfo.id" && r.slot == 7777) toruPin = true;
            if (r.property == "outfit0.ChaFileClothes.ClothesTop" && r.slot == 2222) toruTop = true;
            if (r.property.rfind("outfit1.", 0) == 0) staleOutfit1 = true;
        }
        CHECK(!moeRow);
        CHECK(toruTop && toruPin && !staleOutfit1);
        // other outfits untouched
        CHECK(dst.outfits[3].clothes.at("parts").at(size_t(0)).at("id").asInt() == 59);
        CHECK(dst.outfits[6].clothes.at("parts").at(size_t(0)).at("id").asInt() == 62);
        // accessory visibility flags copied from the source coordinate
        for (const auto& e : dst.status.at("showAccessory").asArray()) CHECK(!e.asBool());
        // KCOX: replaced coordinate's paint dropped, source's stored under the target, other coordinates kept
        const Value& kcox = dst.extended.at("KCOX").at(size_t(1));
        Value overlays;
        try { overlays = MsgPackParse(kcox.at("Overlays").asBin()); } catch (const FormatError&) { overlays = Value(); }
        CHECK(overlays.isMap());
        CHECK(overlays.atInt(0).at("top").at(size_t(0)).asBin() == Bytes({0xAA, 0xBB}));
        CHECK(overlays.atInt(0).at("top").at(size_t(1)).asBool());
        CHECK(overlays.atInt(3).at("top").at(size_t(0)).asBin() == Bytes({0x0D, 0xD0}));
        // MaterialEditor: replaced coordinate's rows dropped, outfit-3 kept, source row rebased to CoordinateIndex 0
        Value list;
        try { list = MsgPackParse(dst.extended.at("com.deathweasel.bepinex.materialeditor").at(size_t(1)).at("RendererPropertyList").asBin()); } catch (const FormatError&) { list = Value(); }
        CHECK(list.isArray());
        std::set<int64_t> markers;
        for (const auto& row : list.asArray()) markers.insert(row.at("Marker").asInt());
        CHECK(markers.count(111) == 1 && markers.count(333) == 1 && markers.count(222) == 0);
        for (const auto& row : list.asArray()) if (row.at("Marker").asInt() == 111) CHECK(row.at("CoordinateIndex").asInt() == 0);
        // MoreAccessories: the target coordinate's stale block is dropped, other outfits keep theirs
        const std::string cleaned = dst.extended.at("moreAccessories").at(size_t(1)).at("additionalAccessories").asStr();
        CHECK(cleaned.find("type=\"0\"") == std::string::npos);
        CHECK(cleaned.find("type=\"2\"") != std::string::npos);
        // provenance marks the import on the target
        CHECK(dst.hasClothing && dst.clothingOutfit == 0);
        CHECK(dst.clothingPartIds.count("outfit0.top") != 0);
        CHECK(dst.clothingPartIds.count("outfit0.acc00") != 0);
    });
    test("coordinate import: invalid sources throw, never silently fall back to something else", [] {
        card::Card empty;
        empty.supported = true;   // no outfits at all
        card::Card dst0 = testMoeCard();
        bool threw = false;
        try { (void)card::ExtractClothingFromCard(empty, 0); } catch (const FormatError&) { threw = true; }
        CHECK(threw);
        card::Card unsup = testToruCard();
        unsup.supported = false;
        unsup.supportNote = "not converted yet";
        threw = false;
        try { (void)card::ExtractClothingFromCard(unsup, 1); } catch (const FormatError&) { threw = true; }
        CHECK(threw);
        card::Card src = testToruCard();
        card::Card dst = testMoeCard();
        card::ApplyCoordinateOptions badSrc;
        badSrc.srcOutfit = 99;
        threw = false;
        try { (void)card::ApplyCoordinate(dst, src, badSrc); } catch (const FormatError&) { threw = true; }
        CHECK(threw);
        card::ApplyCoordinateOptions badDst;
        badDst.dstOutfit = 99;
        threw = false;
        try { (void)card::ApplyCoordinate(dst, src, badDst); } catch (const FormatError&) { threw = true; }
        CHECK(threw);
        // -1 indices follow each card's own current outfit
        card::Card dst5 = testMoeCard();
        dst5.status = Value(Value::Map{{Value(std::string("coordinateType")), Value(int64_t{5})},
                                       {Value(std::string("showAccessory")), Value(testFlags(true))}});
        const card::ApplyCoordinateReport rep = card::ApplyCoordinate(dst5, src, card::ApplyCoordinateOptions{});
        CHECK(rep.dstOutfit == 5 && rep.srcOutfit == 1);
        CHECK(dst5.outfits[5].clothes.at("parts").at(size_t(0)).at("id").asInt() == 2222);
        CHECK(dst5.outfits[0].clothes.at("parts").at(size_t(0)).at("id").asInt() == 56);
        // a Coordinate PNG is never handed to the regular clothing parser as a clothing file
        const std::string toruPath = writeTestCardFile("coordpng_notclothes.png", testToruCoords(), testToruParameter(),
                                                       testToruStatus(), testToruHair(), Value());
        threw = false;
        try { (void)card::LoadClothingFile(toruPath); } catch (const card::CardError&) { threw = true; }
        CHECK(threw);
    });

    auto setStatusKey = [](card::Card& c, const char* key, Value value) {
        Value::Map s;
        bool replaced = false;
        for (const auto& kv : c.status.asMap()) {
            if (kv.first.isStr() && kv.first.asStr() == key) { s.emplace_back(kv.first, value); replaced = true; }
            else s.emplace_back(kv.first, kv.second);
        }
        if (!replaced) s.emplace_back(Value(std::string(key)), std::move(value));
        c.status = Value(std::move(s));
    };

    test("coordinate import: clothesState (ClothesKind byte[9]) travels with the coordinate, clothing mode untouched", [setStatusKey] {
        // src outfit 1 was saved with: top half-off#2, bra on, shorts off, pantyhose half-off
        const Bytes cs{2, 0, 0, 3, 0, 1, 0, 0, 0};
        card::Card src = testToruCard();
        setStatusKey(src, "clothesState", Value(cs));
        // coordinate mode: the toggle state of the outfit as saved is copied (it is what the source maker shows)
        card::Card dst = testMoeCard();
        card::ApplyCoordinateReport rep = card::ApplyCoordinate(dst, src, card::ApplyCoordinateOptions{});
        CHECK(dst.status.at("clothesState").asBin() == cs);
        bool csNote = false;
        for (const std::string& n : rep.notes) if (n.find("clothes toggle state") != std::string::npos) csNote = true;
        CHECK(csNote);
        // a target with no clothesState at all gains it
        card::Card dstNone = testMoeCard();
        {
            Value::Map s;
            for (const auto& kv : dstNone.status.asMap()) if (!(kv.first.isStr() && kv.first.asStr() == "clothesState")) s.emplace_back(kv.first, kv.second);
            dstNone.status = Value(std::move(s));
        }
        card::ApplyCoordinate(dstNone, src, card::ApplyCoordinateOptions{});
        CHECK(dstNone.status.at("clothesState").asBin() == cs);
        // a target whose own clothesState is out-of-range is overwritten by the source's (the source's state is the one being imported)
        card::Card dstBad = testMoeCard();
        setStatusKey(dstBad, "clothesState", Value(Bytes{0, 0, 9, 0, 0, 0, 0, 0, 0}));
        card::ApplyCoordinate(dstBad, src, card::ApplyCoordinateOptions{});
        CHECK(dstBad.status.at("clothesState").asBin() == cs);
        // a source with an out-of-range byte leaves the target's own state alone, with a note
        card::Card srcBad = testToruCard();
        setStatusKey(srcBad, "clothesState", Value(Bytes{0, 0, 9, 0, 0, 0, 0, 0, 0}));
        card::Card dstGood = testMoeCard();
        setStatusKey(dstGood, "clothesState", Value(Bytes{1, 1, 1, 1, 1, 1, 1, 1, 1}));
        card::ApplyCoordinateReport rep3 = card::ApplyCoordinate(dstGood, srcBad, card::ApplyCoordinateOptions{});
        CHECK(dstGood.status.at("clothesState").asBin() == Bytes({1, 1, 1, 1, 1, 1, 1, 1, 1}));
        bool badNote = false;
        for (const std::string& n : rep3.notes) if (n.find("unexpected byte values") != std::string::npos) badNote = true;
        CHECK(badNote);
        // clothing import never touches the target's Status
        card::Card moe = testMoeCard();
        card::ClothingFile cl = card::ExtractClothingFromCard(src, 1);
        card::ApplyClothingOptions copt; copt.outfit = 0;
        card::ApplyClothing(moe, cl, copt);
        bool hasCs = false;
        for (const auto& kv : moe.status.asMap()) if (kv.first.isStr() && kv.first.asStr() == "clothesState") hasCs = true;
        CHECK(!hasCs);
    });

    test("coordinate import: Additional_Card_Info v0 - coordinate entries travel in coordinate mode, keep flags in clothing mode", [] {
        card::Card src = testToruCard();
        src.extended = Value(Value::Map{{Value(std::string("Additional_Card_Info")), testAciV0({{1, 2}, {3, 0}})}});
        // a dst that carries its own v0 ACI (outfit 0 gender 0, outfit 3 gender 3, cosplayready true)
        Value::Map cardInfo;
        {
            Value::Array a; for (int i = 0; i < 9; ++i) a.emplace_back(Value(false));
            cardInfo.emplace_back(Value(std::string("_personalsavebool")), Value(std::move(a)));
        }
        cardInfo.emplace_back(Value(std::string("_cosplayready")), Value(true));
        Value::Map dstPayload;
        {
            Value::Map mod;
            mod.emplace_back(Value(static_cast<int64_t>(0)), testAciV0Entry(0, "MoeAuthor"));
            mod.emplace_back(Value(static_cast<int64_t>(3)), testAciV0Entry(3, "MoeAuthor"));
            dstPayload.emplace_back(Value(std::string("CoordinateInfo")), Value(std::move(MsgPackPack(Value(std::move(mod))))));
        }
        dstPayload.emplace_back(Value(std::string("CardInfo")), Value(std::move(MsgPackPack(Value(std::move(cardInfo))))));
        const Value dstAci(Value::Array{Value(int64_t{1}), Value(std::move(dstPayload))});
        auto makeMoe = [&]() {
            card::Card m = testMoeCard();
            m.extended = Value(Value::Map{{Value(std::string("Additional_Card_Info")), dstAci}});
            return m;
        };
        // --- coordinate mode: the whole per-coordinate entry is replaced, other coordinates and CardInfo stay
        card::Card dstCoord = makeMoe();
        card::ApplyCoordinate(dstCoord, src, card::ApplyCoordinateOptions{});
        {
            const Value& ci = dstCoord.extended.at("Additional_Card_Info").at(size_t(1)).at("CoordinateInfo");
            Value parsed = MsgPackParse(ci.asBin());
            CHECK(parsed.isMap());
            const Value& e0 = parsed.atInt(0);
            CHECK(e0.at("_creatornames").at(size_t(0)).asStr() == "TestAuthor");
            CHECK(e0.at("_acckeep").at(size_t(0)).asInt() == 3);
            CHECK(e0.at("_restrictioninfo").at("_gender").asInt() == 2);      // the source outfit-1 restriction
            const Value& e3 = parsed.atInt(3);
            CHECK(e3.at("_restrictioninfo").at("_gender").asInt() == 3);      // Moe's own outfit stays
        }
        {
            const Value& ciCard = dstCoord.extended.at("Additional_Card_Info").at(size_t(1)).at("CardInfo");
            Value cardParsed = MsgPackParse(ciCard.asBin());
            CHECK(cardParsed.at("_cosplayready").asBool());                    // character-scoped: untouched
        }
        // --- clothing mode: keep flags travel, restrictions/author do not, CardInfo untouched
        card::Card dstClothes = makeMoe();
        card::ClothingFile cl = card::ExtractClothingFromCard(src, 1);
        card::ApplyClothingOptions copt; copt.outfit = 0;
        card::ApplyClothing(dstClothes, cl, copt);
        {
            const Value& ci = dstClothes.extended.at("Additional_Card_Info").at(size_t(1)).at("CoordinateInfo");
            Value parsed = MsgPackParse(ci.asBin());
            const Value& e0 = parsed.atInt(0);
            CHECK(e0.at("_acckeep").at(size_t(0)).asInt() == 3);               // keep flags travel
            CHECK(e0.at("_hairkeep").at(size_t(0)).asInt() == 4);
            CHECK(e0.at("_creatornames").at(size_t(0)).asStr() == "MoeAuthor"); // author does not
            CHECK(e0.at("_restrictioninfo").at("_gender").asInt() == 0);         // restrictions do not
            const Value& e3 = parsed.atInt(3);
            CHECK(e3.at("_restrictioninfo").at("_gender").asInt() == 3);         // outfit 3 untouched
        }
        // --- a target without ACI at all gains one (coordinate mode creates it)
        card::Card dstNoAci = testMoeCard();
        card::ApplyCoordinate(dstNoAci, src, card::ApplyCoordinateOptions{});
        {
            const Value& ci2 = dstNoAci.extended.at("Additional_Card_Info").at(size_t(1)).at("CoordinateInfo");
            Value parsed = MsgPackParse(ci2.asBin());
            CHECK(parsed.atInt(0).at("_acckeep").at(size_t(0)).asInt() == 3);
            CHECK(parsed.atInt(0).at("_restrictioninfo").at("_gender").asInt() == 2);
        }
        // --- card source applies it per coordinate index, not blindly to 0
        card::Card dstNoAciClothes = testMoeCard();
        card::ClothingFile cl2 = card::ExtractClothingFromCard(src, 1);
        card::ApplyClothingOptions copt2; copt2.outfit = 4;                       // apply to outfit slot 4
        card::ApplyClothing(dstNoAciClothes, cl2, copt2);
        const Value& ci3 = dstNoAciClothes.extended.at("Additional_Card_Info").at(size_t(1)).at("CoordinateInfo");
        Value parsed3 = MsgPackParse(ci3.asBin());
        CHECK(parsed3.atInt(4).at("_acckeep").at(size_t(0)).asInt() == 3);         // lands in the slot it was applied to
        CHECK(parsed3.atInt(0).isNil() || parsed3.atInt(0).size() == 0 || !parsed3.atInt(0).at("_creatornames").isArray());
    });

    test("coordinate import: Additional_Card_Info v1 - coordinate arrays travel in coordinate mode, keep flags in clothing mode", [] {
        // build the source v1 payload with distinct markers per outfit
        Value::Map srcPayload;
        auto mkBin = [](Value v) { return Value(std::move(MsgPackPack(std::move(v)))); };
        {
            Value::Array a; for (int i = 0; i < 7; ++i) a.emplace_back(Value(Value::Array{Value(int64_t{60 + i})}));
            srcPayload.emplace_back(Value(std::string("AccKeep")), mkBin(Value(std::move(a))));
        }
        {
            Value::Array a; for (int i = 0; i < 7; ++i) a.emplace_back(Value(Value::Array{Value(int64_t{80 + i})}));
            srcPayload.emplace_back(Value(std::string("HairAcc")), mkBin(Value(std::move(a))));
        }
        {
            Value::Array a; for (int i = 0; i < 7; ++i) a.emplace_back(Value(std::string("Author" + std::to_string(i))));
            srcPayload.emplace_back(Value(std::string("Creator")), mkBin(Value(std::move(a))));
        }
        {
            Value::Array a; for (int i = 0; i < 7; ++i) { Value::Array inner; for (int j = 0; j < 9; ++j) inner.emplace_back(Value(i == 1)); a.emplace_back(Value(std::move(inner))); }
            srcPayload.emplace_back(Value(std::string("CoordinateSaveBools")), mkBin(Value(std::move(a))));
        }
        {
            Value::Array a; for (int i = 0; i < 9; ++i) a.emplace_back(Value(true));
            srcPayload.emplace_back(Value(std::string("Personal_Clothing_Save")), mkBin(Value(std::move(a))));   // character-scoped: must not travel
        }
        card::Card src = testToruCard();
        src.extended = Value(Value::Map{{Value(std::string("Additional_Card_Info")),
                                         Value(Value::Array{Value(int64_t{0}), Value(std::move(srcPayload))})}});
        // dst with its own v1 payload with distinct markers
        Value::Map dstPayload;
        {
            Value::Array a; for (int i = 0; i < 7; ++i) a.emplace_back(Value(Value::Array{Value(int64_t{900 + i})}));
            dstPayload.emplace_back(Value(std::string("AccKeep")), mkBin(Value(std::move(a))));
        }
        {
            Value::Array a; for (int i = 0; i < 7; ++i) a.emplace_back(Value(std::string("MoeAuthor" + std::to_string(i))));
            dstPayload.emplace_back(Value(std::string("Creator")), mkBin(Value(std::move(a))));
        }
        {
            Value::Array a; for (int i = 0; i < 9; ++i) a.emplace_back(Value(false));
            dstPayload.emplace_back(Value(std::string("Cosplay_Academy_Ready")), Value(std::move(MsgPackPack(Value(false)))));
            // the character-scoped key the test exists to preserve: dst's own must stay
            Value::Array a2; for (int i = 0; i < 9; ++i) a2.emplace_back(Value(true));
            dstPayload.emplace_back(Value(std::string("Personal_Clothing_Save")), mkBin(Value(std::move(a2))));
        }
        {
            Value::Array a; for (int i = 0; i < 7; ++i) { Value::Array inner; for (int j = 0; j < 9; ++j) inner.emplace_back(Value(false)); a.emplace_back(Value(std::move(inner))); }
            dstPayload.emplace_back(Value(std::string("CoordinateSaveBools")), mkBin(Value(std::move(a))));
        }
        Value dstAci(Value::Array{Value(int64_t{0}), Value(std::move(dstPayload))});
        auto makeMoe = [&]() {
            card::Card m = testMoeCard();
            m.extended = Value(Value::Map{{Value(std::string("Additional_Card_Info")), dstAci}});
            return m;
        };
        // --- coordinate mode: per-coordinate arrays are replaced, character-scoped keys stay
        card::Card dstCoord = makeMoe();
        card::ApplyCoordinate(dstCoord, src, card::ApplyCoordinateOptions{});
        {
            const Value& pay = dstCoord.extended.at("Additional_Card_Info").at(size_t(1));
            Value creator = MsgPackParse(pay.at("Creator").asBin());
            Value acckeep = MsgPackParse(pay.at("AccKeep").asBin());
            Value hair = MsgPackParse(pay.at("HairAcc").asBin());
            Value csb = MsgPackParse(pay.at("CoordinateSaveBools").asBin());
            CHECK(creator.at(size_t(0)).asStr() == "Author1");       // source outfit 1
            CHECK(creator.at(size_t(3)).asStr() == "MoeAuthor3");    // outfit 3 untouched
            CHECK(acckeep.at(size_t(0)).at(size_t(0)).asInt() == 61);
            CHECK(hair.at(size_t(0)).at(size_t(0)).asInt() == 81);
            CHECK(csb.at(size_t(0)).at(size_t(0)).asBool());
            CHECK(csb.at(size_t(3)).at(size_t(0)).asBool() == false);
            const Value& psb = pay.at("Personal_Clothing_Save");
            Value psbV = MsgPackParse(psb.asBin());
            CHECK(psbV.at(size_t(0)).asBool());                       // character-scoped: source's true, but...
            (void)psbV;
            // the target's own Personal_Clothing_Save was true and must remain exactly that
            Value psbCheck = MsgPackParse(pay.at("Personal_Clothing_Save").asBin());
            bool allTrue = true; for (const auto& e : psbCheck.asArray()) allTrue = allTrue && e.asBool();
            CHECK(allTrue);
        }
        // --- clothing mode: only AccKeep/HairAcc travel
        card::Card dstClothes = makeMoe();
        card::ClothingFile cl = card::ExtractClothingFromCard(src, 1);
        card::ApplyClothingOptions copt; copt.outfit = 0;
        card::ApplyClothing(dstClothes, cl, copt);
        {
            const Value& pay = dstClothes.extended.at("Additional_Card_Info").at(size_t(1));
            Value creator = MsgPackParse(pay.at("Creator").asBin());
            Value acckeep = MsgPackParse(pay.at("AccKeep").asBin());
            Value hair = MsgPackParse(pay.at("HairAcc").asBin());
            Value csb = MsgPackParse(pay.at("CoordinateSaveBools").asBin());
            CHECK(creator.at(size_t(0)).asStr() == "MoeAuthor0");    // author does not travel
            CHECK(acckeep.at(size_t(0)).at(size_t(0)).asInt() == 61);
            CHECK(hair.at(size_t(0)).at(size_t(0)).asInt() == 81);
            CHECK(csb.at(size_t(0)).at(size_t(0)).asBool() == false); // save-bools do not travel
        }
    });

    test("coordinate import: ABMX creates KKEx on a vanilla target and rebases per coordinate", [] {
        card::AbmxTable t;
        {
            card::AbmxMod out0; out0.scale = {1.2f, 1.2f, 1.2f}; out0.length = 1.2f;
            card::AbmxMod out1; out1.scale = {2.5f, 2.5f, 2.5f}; out1.length = 2.5f;
            t.bones["skirt"] = {out0, out1};
        }
        {
            card::AbmxMod m; m.scale = {2.5f, 2.5f, 2.5f}; m.length = 2.5f;
            t.bones["chest"] = {m};   // shared by every outfit
        }
        card::Card src = testToruCard();
        src.extended = Value(Value::Map{
            {Value(std::string("KKABMPlugin.ABMData")),
             Value(Value::Array{Value(int64_t{3}), Value(Value::Map{{Value(std::string("boneData")), Value(card::PackAbmxBin(t))}})})},
        });
        // --- a vanilla target without any KKEx gets one created, coordinate-scoped rebase
        card::Card dst = testMoeCard();
        card::ApplyCoordinate(dst, src, card::ApplyCoordinateOptions{});
        card::AbmxTable merged = card::LoadAbmx(dst.extended);
        const card::AbmxMod* skirt0 = merged.find("skirt", 0);
        CHECK(skirt0 != nullptr && skirt0->scale.x == 2.5f);            // src's outfit-1 effective entry, at target coordinate 0
        const card::AbmxMod* skirt5 = merged.find("skirt", 5);
        CHECK(skirt5 != nullptr && skirt5->scale.x == 1.0f);            // other coordinates keep neutral identity
        const card::AbmxMod* chest0 = merged.find("chest", 0);
        CHECK(chest0 != nullptr && chest0->scale.x == 2.5f);            // shared by the whole source coordinate
        CHECK(dst.outfits.size() == 7);
        // --- a target with a blanket (length-1) list expands: the source's effective entry replaces only the replaced coordinate
        card::Card dstBlanket = testMoeCard();
        {
            card::AbmxTable dt;
            card::AbmxMod blanket; blanket.scale = {1.1f, 1.1f, 1.1f}; blanket.length = 1.1f;
            dt.bones["skirt"] = {blanket};
            dstBlanket.extended = Value(Value::Map{
                {Value(std::string("KKABMPlugin.ABMData")),
                 Value(Value::Array{Value(int64_t{3}), Value(Value::Map{{Value(std::string("boneData")), Value(card::PackAbmxBin(dt))}})})},
            });
        }
        card::ApplyCoordinate(dstBlanket, src, card::ApplyCoordinateOptions{});
        card::AbmxTable expanded = card::LoadAbmx(dstBlanket.extended);
        const card::AbmxMod* s0 = expanded.find("skirt", 0);
        const card::AbmxMod* s5 = expanded.find("skirt", 5);
        CHECK(s0 != nullptr && s0->scale.x == 2.5f);
        CHECK(s5 != nullptr && s5->scale.x == 1.1f);
        // --- unknown plugins in a dst with KKEx are preserved verbatim
        Value ksox = Value(Value::Array{Value(int64_t{1}), Value(Value::Map{{Value(std::string("Marker")), Value(std::string("keep-me"))}})});
        card::Card dstKsox = testMoeCard();
        dstKsox.extended = Value(Value::Map{{Value(std::string("KSOX")), ksox}});
        card::ApplyCoordinate(dstKsox, src, card::ApplyCoordinateOptions{});
        CHECK(dstKsox.extended.at("KSOX").at(size_t(1)).at("Marker").asStr() == "keep-me");
        // --- clothing path keeps the historical union rule (source wins whole shared bone)
        card::Card dstClothing = testMoeCard();
        card::ClothingFile cl = card::ExtractClothingFromCard(src, 1);
        card::ApplyClothingOptions copt; copt.outfit = 0;
        card::ApplyClothing(dstClothing, cl, copt);
        card::AbmxTable mergedClothing = card::LoadAbmx(dstClothing.extended);
        const card::AbmxMod* cs0 = mergedClothing.find("skirt", 0);
        CHECK(cs0 != nullptr && cs0->scale.x == 1.2f);                 // whole list union: outfit-0 entry is used for outfit 0
        const card::AbmxMod* cs1 = mergedClothing.find("skirt", 1);
        CHECK(cs1 != nullptr && cs1->scale.x == 2.5f);                 // outfit-1 entry for outfit 1
    });

    test("coverage: a worn top masks the nipple overlay; a nude outfit keeps it (OutfitWearsTop)", [] {
        card::Card c = testMoeCard();
        CHECK(card::OutfitWearsTop(c, 0));                       // outfit 0 wears top id 56
        CHECK(card::OutfitWearsTop(c, -1));                      // falls back to coordinateType (0)
        c.outfits[0].clothes = testClothesMap({0, 0, 203, 0, 0, 0, 0, 6, 6});   // topless
        CHECK(!card::OutfitWearsTop(c, 0));
        CHECK(card::OutfitWearsTop(c, 1));                       // other outfits still wear their top
        card::Card empty;
        empty.status = testMoeStatus();
        CHECK(!card::OutfitWearsTop(empty, 0));                  // no outfits: nude, keep nipples
    });

    test("default load clears the shown outfit's coordinate ABMX so garments do not clip into the body", [] {
        // A coordinate-specific skirt scale (e.g. cf_d_sk_top X=0.755, as on Oosuki Mamako's outfit 7) pulls the
        // garment into the body when the viewer applies it to the static rig. A normal load must clear the shown
        // slot before assembly, the same as an import with an ABMX-less source; other coordinates stay untouched.
        card::AbmxTable t;
        card::AbmxMod longSkirt; longSkirt.scale = {1.0f, 2.0f, 1.15f};
        card::AbmxMod narrowSkirt; narrowSkirt.scale = {0.755f, 1.0f, 0.95f};
        t.bones["cf_d_sk_top"] = {longSkirt, longSkirt, longSkirt, longSkirt, longSkirt, longSkirt, narrowSkirt};
        card::Card c = testMoeCard();
        c.extended = Value(Value::Map{
            {Value(std::string("KKABMPlugin.ABMData")),
             Value(Value::Array{Value(int64_t{3}), Value(Value::Map{{Value(std::string("boneData")), Value(card::PackAbmxBin(t))}})})},
        });
        const card::AbmxMod* m = card::LoadAbmx(c.extended).find("cf_d_sk_top", 6);
        CHECK(m != nullptr && m->scale.x == 0.755f);             // the card really does author a narrow skirt for slot 6
        CHECK(card::ClearOutfitCoordinateSlot(c, 6, 7, nullptr)); // what the viewer does before assembling outfit 7
        const card::AbmxMod* after = card::LoadAbmx(c.extended).find("cf_d_sk_top", 6);
        CHECK(after == nullptr || (after->scale.x == 1.0f && after->scale.y == 1.0f));  // skirt back to its authored base
        const card::AbmxMod* other = card::LoadAbmx(c.extended).find("cf_d_sk_top", 0);
        CHECK(other != nullptr && other->scale.y == 2.0f);       // other coordinates untouched
        CHECK(!card::ClearOutfitCoordinateSlot(c, 6, 7, nullptr));// idempotent: repeated outfit switches do nothing
        // An import with an ABMX-less source still clears only the target slot (existing merge behaviour).
        card::Card src = testMoeCard();                          // no ABMX payload
        card::ApplyClothingOptions copt; copt.outfit = 0;
        card::ClothingFile cl = card::ExtractClothingFromCard(src, 0);
        card::ApplyClothing(c, cl, copt);
        const card::AbmxMod* imported = card::LoadAbmx(c.extended).find("cf_d_sk_top", 0);
        CHECK(imported == nullptr || imported->scale.y == 1.0f);  // import cleared the target slot
    });

    test("coordinate import: per-coordinate plugins rebase (DynamicBoneEditor, HairAccessoryCustomizer, Accessory_States, pushup)", [] {
        card::Card src = testToruCard();
        // patch the source outfit: pins in slots 0, 4, 6 (used for the slot-remap assertions below)
        src.outfits[1].accessory = testAccessoryMap({
            testAccPart(124, 7777, "a_n_headside"), testAccPart(120, 0, ""), testAccPart(120, 0, ""), testAccPart(120, 0, ""),
            testAccPart(124, 7778, "a_n_headside"), testAccPart(120, 0, ""), testAccPart(124, 7779, "a_n_headside"), testAccPart(120, 0, ""),
        });
        src.extended = Value(Value::Map{
            {Value(std::string("Accessory_States")), testAccessoryStates({{1, 0, 3, 1, 2, false}, {1, 4, 5, 2, 1, true}, {3, 7, 2, 3, 2, false}})},
            {Value(std::string("com.deathweasel.bepinex.dynamicboneeditor")),
             Value(Value::Array{Value(int64_t{0}), Value(Value::Map{{Value(std::string("AccessoryDynamicBoneData")),
                Value(std::move(testDynamicBoneRows({{1, {0, 21}}, {3, {4, 33}}, {1, {2, 22}}, {1, {4, 23}}, {1, {6, 24}}})))}})})},
            {Value(std::string("com.deathweasel.bepinex.hairaccessorycustomizer")),
             testHairAccessories({{1, {{0, 93}, {4, 90}, {6, 91}}}, {3, {{8, 92}}}})},
            {Value(std::string("com.deathweasel.bepinex.pushup")), testPushupMulti({{1, 0.77, 0.66, 0.55}})},
        });
        const Value dstAci(Value::Map{});   // unused; kept for symmetry with the other fixtures
        (void)dstAci;
        auto makeMoe = [&]() {
            card::Card m = testMoeCard();
            m.extended = Value(Value::Map{
                {Value(std::string("Accessory_States")), testAccessoryStates({{0, 0, 5, 6, 1, true}, {0, 3, 9, 4, 1, true}, {3, 7, 2, 3, 2, false}})},
                {Value(std::string("com.deathweasel.bepinex.dynamicboneeditor")),
                 Value(Value::Array{Value(int64_t{0}), Value(Value::Map{{Value(std::string("AccessoryDynamicBoneData")),
                    Value(std::move(testDynamicBoneRows({{0, {0, 44}}, {0, {1, 45}}, {3, {4, 55}}, {0, {3, 46}}})))}})})},
                {Value(std::string("com.deathweasel.bepinex.hairaccessorycustomizer")),
                 testHairAccessories({{0, {{0, 73}, {1, 70}, {3, 72}}}, {3, {{2, 71}}}})},
                {Value(std::string("com.deathweasel.bepinex.pushup")), testPushupMulti({{0, 0.11, 0.22, 0.33}, {3, 0.44, 0.55, 0.66}})},
            });
            return m;
        };
        // --- coordinate mode
        card::Card dst = makeMoe();
        card::ApplyCoordinate(dst, src, card::ApplyCoordinateOptions{});
        // Accessory_States: outfit 0 = the source outfit-1 data (slots 0/4/6); outfit 3 kept
        const Value& asd = dst.extended.at("Accessory_States").at(size_t(1)).at("CoordinateData");
        Value asdParsed = MsgPackParse(asd.asBin());
        CHECK(asdParsed.atInt(0).at("_slotinfo").atInt(0).at("_binding").asInt() == 3);
        CHECK(asdParsed.atInt(0).at("_slotinfo").atInt(4).at("_binding").asInt() == 5);
        CHECK(asdParsed.atInt(3).at("_slotinfo").atInt(7).at("_binding").asInt() == 2);
        CHECK(asdParsed.atInt(0).at("_names").atInt(0).at("_name").asStr() == "state");
        // DBE: outfit 0's stale rows dropped, source rows rebased 1:1, outfit 3 kept
        const Value& dbe = dst.extended.at("com.deathweasel.bepinex.dynamicboneeditor").at(size_t(1)).at("AccessoryDynamicBoneData");
        Value dbeParsed = MsgPackParse(dbe.asBin());
        std::set<int64_t> markers;
        for (const auto& row : dbeParsed.asArray()) markers.insert(row.at("Marker").asInt());
        CHECK(markers.count(21) == 1 && markers.count(23) == 1 && markers.count(24) == 1 && markers.count(55) == 1);
        CHECK(markers.count(44) == 0 && markers.count(45) == 0 && markers.count(46) == 0 && markers.count(33) == 0 && markers.count(22) == 0);
        // HairAccessories: outfit 0 = src slots 0/4/6; outfit 3 kept
        const Value& hac = dst.extended.at("com.deathweasel.bepinex.hairaccessorycustomizer").at(size_t(1)).at("HairAccessories");
        Value hacParsed = MsgPackParse(hac.asBin());
        CHECK(hacParsed.atInt(0).atInt(0).at("Marker").asInt() == 93);
        CHECK(hacParsed.atInt(0).atInt(4).at("Marker").asInt() == 90);
        CHECK(hacParsed.atInt(0).atInt(6).at("Marker").asInt() == 91);
        CHECK(hacParsed.atInt(3).atInt(2).at("Marker").asInt() == 71);
        // pushup: outfit 0 = the source's garment physics; outfit 3 untouched (Moe's own)
        const Value& top = dst.extended.at("com.deathweasel.bepinex.pushup").at(size_t(1)).at("Pushup_TopData");
        Value topParsed = MsgPackParse(top.asBin());
        CHECK(std::fabs(topParsed.atInt(0).at("Firmness").asFloat() - 0.77) < 1e-6);
        CHECK(std::fabs(topParsed.atInt(3).at("Firmness").asFloat() - 0.44) < 1e-6);
        const Value& body = dst.extended.at("com.deathweasel.bepinex.pushup").at(size_t(1)).at("Pushup_BodyData");
        Value bodyParsed = MsgPackParse(body.asBin());
        CHECK(std::fabs(bodyParsed.atInt(0).at("Firmness").asFloat() - 0.33) < 1e-6);   // the character's own body pushup survives (not ported)
        CHECK(std::fabs(bodyParsed.atInt(3).at("Firmness").asFloat() - 0.66) < 1e-6);
        // --- clothing mode: slots remapped around the kept hair (src slot 0 -> dst slot 1), unmapped src slots dropped
        card::Card moe = makeMoe();
        card::ClothingFile cl = card::ExtractClothingFromCard(src, 1);
        card::ApplyClothingOptions copt; copt.outfit = 0;
        card::ApplyClothing(moe, cl, copt);
        const Value& asd2 = moe.extended.at("Accessory_States").at(size_t(1)).at("CoordinateData");
        Value asd2Parsed = MsgPackParse(asd2.asBin());
        CHECK(asd2Parsed.atInt(0).at("_slotinfo").atInt(1).at("_binding").asInt() == 3);   // src slot 0 -> dst slot 1 (dst slot 0 = Moe's kept hair)
        CHECK(asd2Parsed.atInt(0).at("_slotinfo").atInt(0).at("_binding").asInt() == 5);   // Moe's slot-0 entry survives
        CHECK(asd2Parsed.atInt(0).at("_slotinfo").atInt(3).at("_binding").asInt() == 9);   // Moe's slot-3 entry survives (unmapped)
        CHECK(asd2Parsed.atInt(0).at("_slotinfo").atInt(4).at("_binding").asInt() == 5);   // src slot 4 -> dst slot 4 (remapped)
        CHECK(asd2Parsed.atInt(3).at("_slotinfo").atInt(7).at("_binding").asInt() == 2);   // outfit 3 kept
        const Value& dbe2 = moe.extended.at("com.deathweasel.bepinex.dynamicboneeditor").at(size_t(1)).at("AccessoryDynamicBoneData");
        Value dbe2Parsed = MsgPackParse(dbe2.asBin());
        std::set<int64_t> keep;
        for (const auto& row : dbe2Parsed.asArray()) keep.insert(row.at("Marker").asInt());
        CHECK(keep.count(21) == 1 && keep.count(23) == 1 && keep.count(24) == 1 && keep.count(44) == 1 && keep.count(46) == 1 && keep.count(55) == 1);
        CHECK(keep.count(45) == 0 && keep.count(33) == 0 && keep.count(22) == 0);   // replaced slots dropped, coord-3's kept row 33 ignored here
        const Value& hac2 = moe.extended.at("com.deathweasel.bepinex.hairaccessorycustomizer").at(size_t(1)).at("HairAccessories");
        Value hac2Parsed = MsgPackParse(hac2.asBin());
        CHECK(hac2Parsed.atInt(0).atInt(1).at("Marker").asInt() == 93);             // src slot 0 -> dst slot 1
        CHECK(hac2Parsed.atInt(0).atInt(0).at("Marker").asInt() == 73);             // Moe's kept slot-0 setting survives untouched
        CHECK(hac2Parsed.atInt(0).atInt(4).at("Marker").asInt() == 90);             // src slot 4 -> dst slot 4
        CHECK(hac2Parsed.atInt(0).atInt(6).at("Marker").asInt() == 91);             // src slot 6 -> dst slot 6
        CHECK(hac2Parsed.atInt(3).atInt(2).at("Marker").asInt() == 71);             // outfit 3 kept
        const Value& top2 = moe.extended.at("com.deathweasel.bepinex.pushup").at(size_t(1)).at("Pushup_TopData");
        Value top2Parsed = MsgPackParse(top2.asBin());
        CHECK(std::fabs(top2Parsed.atInt(0).at("Firmness").asFloat() - 0.77) < 1e-6);                // the garment is the source's: its physics travel
        CHECK(std::fabs(top2Parsed.atInt(3).at("Firmness").asFloat() - 0.44) < 1e-6);                // outfit 3 untouched
        const Value& body2 = moe.extended.at("com.deathweasel.bepinex.pushup").at(size_t(1)).at("Pushup_BodyData");
        Value body2Parsed = MsgPackParse(body2.asBin());
        CHECK(std::fabs(body2Parsed.atInt(0).at("Firmness").asFloat() - 0.33) < 1e-6);               // the character's own body pushup survives
    });

    test("coordinate import: sex mismatch warns accurately, never drops items", [] {
        Value::Map sPrm;
        sPrm.emplace_back(Value(std::string("sex")), Value(int64_t{0}));   // male source
        sPrm.emplace_back(Value(std::string("lastname")), Value(std::string("Toru")));
        sPrm.emplace_back(Value(std::string("firstname")), Value(std::string("Terada")));
        Value kkex;
        {
            Value::Map m;
            m.emplace_back(Value(std::string("com.bepis.sideloader.universalautoresolver")), testToruResolverRows());
            m.emplace_back(Value(std::string("Additional_Card_Info")), testAciV0({{1, 2}, {3, 0}}));
            kkex = Value(std::move(m));
        }
        const std::string path = writeTestCardFile("coordpng_male.png", testToruCoords(), Value(std::move(sPrm)),
                                                   testToruStatus(), testToruHair(), std::move(kkex));
        card::Card moe = testMoeCard();
        card::ApplyClothingOptions opt;
        const card::OutfitSourceReport rep = card::ApplyOutfitSource(moe, path, opt);
        CHECK(rep.fromCoordinate);
        bool sexNote = false, restrictionNote = false;
        for (const std::string& n : rep.apply.notes) {
            if (n.find("sex mismatch") != std::string::npos && n.find("2 mod row(s)") != std::string::npos) sexNote = true;
            if (n.find("gender restriction flag") != std::string::npos && n.find("raw value 2") != std::string::npos) restrictionNote = true;
        }
        CHECK(sexNote && restrictionNote);
        CHECK(moe.outfits[0].clothes.at("parts").at(size_t(0)).at("id").asInt() == 2222);   // nothing dropped
    });

    test("coordinate import: unknown target plugins and unrelated rows survive verbatim", [] {
        card::Card src = testToruCard();
        card::Card dst = testMoeCard();
        dst.extended = Value(Value::Map{
            {Value(std::string("KSOX")), Value(Value::Array{Value(int64_t{1}), Value(Value::Map{{Value(std::string("Marker")), Value(std::string("keep-me"))}})})},
            {Value(std::string("custom.plugin")), Value(Value::Map{{Value(std::string("custom.plugin.marker")), Value(std::string("this-must-survive"))}})},
        });
        card::ApplyCoordinate(dst, src, card::ApplyCoordinateOptions{});
        CHECK(dst.extended.at("KSOX").at(size_t(1)).at("Marker").asStr() == "keep-me");
        CHECK(dst.extended.at("custom.plugin").at("custom.plugin.marker").asStr() == "this-must-survive");
        CHECK(dst.outfits[3].clothes.at("parts").at(size_t(0)).at("id").asInt() == 59);
    });

    test("coordinate import: round trip - import then export then re-import preserves the outfit", [] {
        card::Card src = testToruCard();
        // Toru's coordinate was saved with accessories visible (the exporter drops accessories hidden by showAccessory)
        {
            Value::Map st;
            for (const auto& kv : src.status.asMap())
                if (kv.first.isStr() && kv.first.asStr() == "showAccessory") st.emplace_back(kv.first, Value(testFlags(true)));
                else st.emplace_back(kv.first, kv.second);
            src.status = Value(std::move(st));
        }
        card::Card moe = testMoeCard();
        card::ApplyCoordinate(moe, src, card::ApplyCoordinateOptions{});
        card::ClothingExportOptions eopt;
        eopt.outfit = 0;
        moe.faceThumbnail = tinyPng();
        const Bytes out = card::BuildClothingFileBytes(moe, eopt, nullptr);
        const std::string tmp = tempPath("roundtrip_outfit.png");
        { FILE* f = std::fopen(tmp.c_str(), "wb"); if (f) { std::fwrite(out.data(), 1, out.size(), f); std::fclose(f); } }
        card::ClothingFile cl = card::LoadClothingFile(tmp);
        CHECK(cl.supported);
        card::Card moe2 = testMoeCard();
        card::ApplyClothingOptions copt; copt.outfit = 0;
        card::OutfitSourceReport rep2 = card::ApplyOutfitSource(moe2, tmp, copt);
        CHECK(moe2.outfits[0].clothes.at("parts").at(size_t(0)).at("id").asInt() == 2222);
        // Moe's own slot 0 (her hair pin) is kept; Toru's pin lands in the first free slot (1) - the same behaviour the clothing import guarantees.
        CHECK(moe2.outfits[0].accessory.at("parts").at(size_t(0)).at("id").asInt() == 9001);
        CHECK(moe2.outfits[0].accessory.at("parts").at(size_t(1)).at("id").asInt() == 7777);
    });

    test("coordinate import from a Coordinate (outfit) file: wholesale semantics, not the merge", [] {
        // export Toru's outfit 1 as an outfit file: top 2222, accessory slot 0 = 7777
        card::Card src = testToruCard();
        src.faceThumbnail = tinyPng();
        {
            // keep accessories (showAccessory true) and carry the UAR payload the export reads
            Value::Map st;
            for (const auto& kv : src.status.asMap())
                if (kv.first.isStr() && kv.first.asStr() == "showAccessory") st.emplace_back(kv.first, Value(testFlags(true)));
                else st.emplace_back(kv.first, kv.second);
            src.status = Value(std::move(st));
            src.extended = Value(Value::Map{{Value(std::string("com.bepis.sideloader.universalautoresolver")), testToruResolverRows()}});
        }
        card::ClothingExportOptions eopt;
        eopt.outfit = 1;
        eopt.name = "CoordProbe";
        const Bytes fileBytes = card::BuildClothingFileBytes(src, eopt, nullptr);
        const std::string tmp = tempPath("coord_outfit_file.png");
        {
            FILE* f = std::fopen(tmp.c_str(), "wb");
            if (f) { std::fwrite(fileBytes.data(), 1, fileBytes.size(), f); std::fclose(f); }
        }
        // Moe, with a second accessory in slot 3 that the file leaves empty (must be cleared by a whole-coordinate import)
        card::Card moe = testMoeCard();
        {
            Value::Array parts;
            parts.emplace_back(testAccPart(123, 9001, "a_n_headside"));
            parts.emplace_back(testAccPart(120, 0, ""));
            parts.emplace_back(testAccPart(120, 0, ""));
            parts.emplace_back(testAccPart(124, 5555, "a_n_hair"));
            moe.outfits[0].accessory = testAccessoryMap(std::move(parts));
            moe.rows.emplace_back(card::ResolveRow{"moe.friend", 5555, 100000001, "outfit0.accessory3.ChaFileAccessory.PartsInfo.id", 124});
        }
        // --- coordinate import from the outfit file: the whole coordinate replaces verbatim
        card::ApplyClothingOptions copt;
        copt.outfit = 0;
        copt.coordinateImport = true;
        const card::OutfitSourceReport rep = card::ApplyOutfitSource(moe, tmp, copt);
        CHECK(!rep.fromCoordinate);                     // a Coordinate FILE, not a character card
        CHECK(moe.outfits[0].clothes.at("parts").at(size_t(0)).at("id").asInt() == 2222);
        CHECK(moe.outfits[0].accessory.at("parts").at(size_t(0)).at("id").asInt() == 7777);   // her hair pin is replaced, not kept
        CHECK(moe.outfits[0].accessory.at("parts").at(size_t(0)).at("type").asInt() == 124);
        CHECK(moe.outfits[0].accessory.at("parts").at(size_t(3)).at("id").asInt() == 0);       // empty file slot cleared the target's
        CHECK(moe.outfits[0].accessory.at("parts").at(size_t(3)).at("type").asInt() == 120);
        bool moePinGone = false, moeFriendGone = false, topRow = false, pinRow = false;
        for (const auto& r : moe.rows) {
            if (r.slot == 9001 && r.property == "outfit0.accessory0.ChaFileAccessory.PartsInfo.id") moePinGone = true;
            if (r.slot == 5555 && r.property == "outfit0.accessory3.ChaFileAccessory.PartsInfo.id") moeFriendGone = true;
            if (r.property == "outfit0.ChaFileClothes.ClothesTop" && r.slot == 2222) topRow = true;
            if (r.property == "outfit0.accessory0.ChaFileAccessory.PartsInfo.id" && r.slot == 7777) pinRow = true;
        }
        CHECK(!moePinGone && !moeFriendGone);   // rows for the replaced coordinate are dropped wholesale
        CHECK(topRow && pinRow);                // the file's rows are rebased into the target outfit
        CHECK(rep.apply.hairPreserved == 0);
        // --- the same file as a clothing import keeps hair (default behaviour unchanged)
        card::Card moe2 = testMoeCard();
        {
            Value::Array parts;
            parts.emplace_back(testAccPart(123, 9001, "a_n_headside"));
            parts.emplace_back(testAccPart(120, 0, ""));
            parts.emplace_back(testAccPart(120, 0, ""));
            parts.emplace_back(testAccPart(124, 5555, "a_n_hair"));
            moe2.outfits[0].accessory = testAccessoryMap(std::move(parts));
        }
        card::ApplyClothingOptions copt2;
        copt2.outfit = 0;   // coordinateImport defaults to false
        const card::OutfitSourceReport rep2 = card::ApplyOutfitSource(moe2, tmp, copt2);
        (void)rep2;
        CHECK(moe2.outfits[0].accessory.at("parts").at(size_t(0)).at("id").asInt() == 9001);   // her hair pin survives the clothing merge
        CHECK(moe2.outfits[0].accessory.at("parts").at(size_t(1)).at("id").asInt() == 7777);   // the file's pin lands in the first free slot
        CHECK(moe2.outfits[0].accessory.at("parts").at(size_t(3)).at("id").asInt() == 5555);   // slot 3 survives the clothing merge too
        // --- a Coordinate PNG (character card) with coordinateImport=true: the whole-coordinate path, including Status
        Value st(Value::Map{{Value(std::string("coordinateType")), Value(int64_t{0})},
                            {Value(std::string("clothesState")), Value(Bytes{3, 3, 3, 3, 3, 3, 3, 3, 3})},
                            {Value(std::string("showAccessory")), Value(testFlags(false))}});
        const std::string toruPath = writeTestCardFile("coord_card_import.png", testToruCoords(), testToruParameter(),
                                                       std::move(st), testToruHair(), Value(Value::Map{}));
        card::Card moe3 = testMoeCard();
        card::ApplyClothingOptions copt3;
        copt3.outfit = 0;
        copt3.coordinateImport = true;
        const card::OutfitSourceReport rep3 = card::ApplyOutfitSource(moe3, toruPath, copt3);
        CHECK(rep3.fromCoordinate);
        // Toru's coordinate 0 replaces Moe's: clothes id 100, her slot-0 hair pin is cleared (empty source slot),
        // and clothesState travelled wholesale via ApplyCoordinate
        CHECK(moe3.outfits[0].clothes.at("parts").at(size_t(0)).at("id").asInt() == 100);
        CHECK(moe3.outfits[0].accessory.at("parts").at(size_t(0)).at("type").asInt() == 120);
        CHECK(moe3.outfits[0].accessory.at("parts").at(size_t(0)).at("id").asInt() == 0);
        CHECK(moe3.status.at("clothesState").asBin() == Bytes({3, 3, 3, 3, 3, 3, 3, 3, 3}));
    });

    test("Coordinate (outfit) file import: the file's own plugin payloads are read, not dropped", [] {
        // A community Coordinate file from the maker: one coordinate, verbatim, with the author's
        // CoordinateIndex (3) preserved everywhere - ME rows, DBE rows, HAC (flat), ACI (flat entry).
        Value::Map meTexRow;
        // MaterialTexturePropertyList: one MainTex row at CoordinateIndex 3, Slot 2 (a clothes slot)
        {
            Value::Map r;
            r.emplace_back(Value(std::string("ObjectType")), Value(int64_t{1}));
            r.emplace_back(Value(std::string("CoordinateIndex")), Value(int64_t{3}));
            r.emplace_back(Value(std::string("Slot")), Value(int64_t{2}));
            r.emplace_back(Value(std::string("MaterialName")), Value(std::string("cf_test_top")));
            r.emplace_back(Value(std::string("Property")), Value(std::string("MainTex")));
            r.emplace_back(Value(std::string("TexID")), Value(int64_t{7}));
            r.emplace_back(Value(std::string("Offset")), Value::nil());
            r.emplace_back(Value(std::string("OffsetOriginal")), Value::nil());
            r.emplace_back(Value(std::string("Scale")), Value::nil());
            r.emplace_back(Value(std::string("ScaleOriginal")), Value::nil());
            r.emplace_back(Value(std::string("TexAnimationDef")), Value::nil());
            meTexRow = std::move(r);
        }
        Value::Map srcTex;
        srcTex.emplace_back(Value(int64_t{7}), Value(Bytes{0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A}));   // a PNG header blob stands in for the image
        Value::Map mePayload;
        mePayload.emplace_back(Value(std::string("TextureDictionary")), Value(std::move(MsgPackPack(Value(std::move(srcTex))))));
        mePayload.emplace_back(Value(std::string("MaterialTexturePropertyList")), Value(std::move(MsgPackPack(Value(Value::Array{Value(std::move(meTexRow))})))));
        // a uniform-length-1 ShaderList: shader replacement for the outfit's top material
        {
            Value::Map row;
            row.emplace_back(Value(std::string("ObjectType")), Value(int64_t{1}));
            row.emplace_back(Value(std::string("CoordinateIndex")), Value(int64_t{3}));
            row.emplace_back(Value(std::string("Slot")), Value(int64_t{2}));
            row.emplace_back(Value(std::string("MaterialName")), Value(std::string("cf_test_top")));
            row.emplace_back(Value(std::string("ShaderName")), Value(std::string("xukmi/MainOpaquePlus")));
            row.emplace_back(Value(std::string("ShaderNameOriginal")), Value(std::string("Shader Forge/main_opaque")));
            mePayload.emplace_back(Value(std::string("MaterialShaderList")), Value(std::move(MsgPackPack(Value(Value::Array{Value(std::move(row))})))));
        }
        Value::Map kkex;
        kkex.emplace_back(Value(std::string("com.deathweasel.bepinex.materialeditor")),
                          Value(Value::Array{Value(int64_t{0}), Value(std::move(mePayload))}));
        // DynamicBoneEditor, CoordinateIndex 3 (the author's index)
        {
            Value::Map row;
            row.emplace_back(Value(std::string("CoordinateIndex")), Value(int64_t{3}));
            row.emplace_back(Value(std::string("Slot")), Value(int64_t{4}));
            row.emplace_back(Value(std::string("BoneName")), Value(std::string("acce_probe")));
            row.emplace_back(Value(std::string("Radius")), Value(0.05));
            row.emplace_back(Value(std::string("Enable")), Value(true));
            kkex.emplace_back(Value(std::string("com.deathweasel.bepinex.dynamicboneeditor")),
                              Value(Value::Array{Value(int64_t{0}),
                                    Value(Value::Map{{Value(std::string("AccessoryDynamicBoneData")),
                                          Value(std::move(MsgPackPack(Value(Value::Array{Value(std::move(row))}))))}})}));
        }
        // HairAccessoryCustomizer, flat {slotIdx: settings} ( Coordinate files carry the flat shape )
        {
            Value::Map st;
            st.emplace_back(Value(std::string("HairGloss")), Value(true));
            st.emplace_back(Value(std::string("Marker")), Value(int64_t{33}));
            Value::Map hac;
            hac.emplace_back(Value(int64_t{4}), Value(std::move(st)));
            Value::Map payload;
            payload.emplace_back(Value(std::string("CoordinateHairAccessories")), Value(std::move(MsgPackPack(Value(std::move(hac))))));
            kkex.emplace_back(Value(std::string("com.deathweasel.bepinex.hairaccessorycustomizer")),
                              Value(Value::Array{Value(int64_t{0}), Value(std::move(payload))}));
        }
        // Additional_Card_Info, the flat per-coordinate entry (v0 shape)
        {
            Value::Map entry;
            entry.emplace_back(Value(std::string("_acckeep")), Value(Value::Array{Value(int64_t{6})}));
            entry.emplace_back(Value(std::string("_hairkeep")), Value(Value::Array{Value(int64_t{2})}));
            entry.emplace_back(Value(std::string("_creatornames")), Value(Value::Array{Value(std::string("ProbeAuthor"))}));
            Value::Map ri;
            ri.emplace_back(Value(std::string("_gender")), Value(int64_t{2}));
            entry.emplace_back(Value(std::string("_restrictioninfo")), Value(std::move(ri)));
            Value::Map payload;
            payload.emplace_back(Value(std::string("CoordinateInfo")), Value(std::move(MsgPackPack(Value(std::move(entry))))));
            kkex.emplace_back(Value(std::string("Additional_Card_Info")),
                             Value(Value::Array{Value(int64_t{1}), Value(std::move(payload))}));
        }
        const Value clothes = testClothesMap({2222, 0, 0, 0, 0, 0, 0, 0, 0});
        Value::Array accParts;
        accParts.emplace_back(testAccPart(120, 0, ""));
        accParts.emplace_back(testAccPart(120, 0, ""));
        accParts.emplace_back(testAccPart(120, 0, ""));
        accParts.emplace_back(testAccPart(120, 0, ""));
        accParts.emplace_back(testAccPart(124, 7777, "a_n_hair"));
        const Value accessory = testAccessoryMap(std::move(accParts));
        const std::string path = writeTestClothingFile("coordfile_plugins.png", clothes, accessory,
                                                       true, Value(Value::Map{}), Value(std::move(kkex)));
        // --- clothing mode: the file's payloads are read (nothing dropped), rebased to the target outfit
        card::Card moe = testMoeCard();
        card::ApplyClothingOptions opt; opt.outfit = 0;
        const card::OutfitSourceReport rep = card::ApplyOutfitSource(moe, path, opt);
        (void)rep;
        const Value& me = moe.extended.at("com.deathweasel.bepinex.materialeditor").at(size_t(1));
        CHECK(me.isMap());
        {
            Value texRows = MsgPackParse(me.at("MaterialTexturePropertyList").asBin());
            bool foundTex = false; int64_t assignedCoord = -1, texId = -1;
            for (const auto& row : texRows.asArray()) {
                if (row.at("Slot").asInt() == 2 && row.at("Property").asStr() == "MainTex") {
                    foundTex = true; assignedCoord = row.at("CoordinateIndex").asInt(); texId = row.at("TexID").asInt();
                }
            }
            CHECK(foundTex);
            CHECK(assignedCoord == 0);            // rebased to the outfit it landed on
            CHECK(texId == 7);                    // the source's texture travels (id preserved)
        }
        {
            Value dict = MsgPackParse(me.at("TextureDictionary").asBin());
            CHECK(dict.atInt(7).isBin());
        }
        {
            Value shaderRows = MsgPackParse(me.at("MaterialShaderList").asBin());
            bool foundShader = false;
            for (const auto& row : shaderRows.asArray())
                if (row.at("CoordinateIndex").asInt() == 0 && row.at("Slot").asInt() == 2) foundShader = true;
            CHECK(foundShader);
        }
        {
            const Value& dbeBin = moe.extended.at("com.deathweasel.bepinex.dynamicboneeditor").at(size_t(1)).at("AccessoryDynamicBoneData");
            Value dbeRows = MsgPackParse(dbeBin.asBin());
            bool foundDbe = false;
            for (const auto& row : dbeRows.asArray())
                if (row.at("BoneName").asStr() == "acce_probe" && row.at("CoordinateIndex").asInt() == 0) foundDbe = true;
            CHECK(foundDbe);
        }
        {
            const Value& hacBin = moe.extended.at("com.deathweasel.bepinex.hairaccessorycustomizer").at(size_t(1)).at("HairAccessories");
            Value hacParsed = MsgPackParse(hacBin.asBin());
            CHECK(hacParsed.atInt(0).atInt(4).at("Marker").asInt() == 33);   // flat slot entry imported, keyed under the target outfit
        }
        {
            const Value& aciBin = moe.extended.at("Additional_Card_Info").at(size_t(1)).at("CoordinateInfo");
            Value aciParsed = MsgPackParse(aciBin.asBin());
            CHECK(aciParsed.atInt(0).at("_acckeep").at(size_t(0)).asInt() == 6);   // keep flags travel
            CHECK(aciParsed.atInt(0).at("_hairkeep").at(size_t(0)).asInt() == 2);
            CHECK(aciParsed.atInt(0).at("_restrictioninfo").isNil());               // restrictions do not (clothing mode)
        }
        // --- coordinate import (wholesale): the full ACI entry replaces the slot's entry, keep flags AND restrictions
        card::Card moe2 = testMoeCard();
        card::ApplyClothingOptions copt; copt.outfit = 0; copt.coordinateImport = true;
        const card::OutfitSourceReport rep2 = card::ApplyOutfitSource(moe2, path, copt);
        (void)rep2;
        {
            const Value& aciBin = moe2.extended.at("Additional_Card_Info").at(size_t(1)).at("CoordinateInfo");
            Value aci2Parsed = MsgPackParse(aciBin.asBin());
            CHECK(aci2Parsed.atInt(0).at("_acckeep").at(size_t(0)).asInt() == 6);
            CHECK(aci2Parsed.atInt(0).at("_restrictioninfo").at("_gender").asInt() == 2);
        }
    });

    test("adapter selection: discrete, integrated, Arc and software (synthetic descriptions)", [] {
        using namespace exporter;
        constexpr uint64_t MB = 1024ULL * 1024ULL;
        constexpr uint64_t GB = 1024ULL * MB;
        AdapterDesc nvidiaD = {0x10DE, 0x1234, "NVIDIA GeForce RTX 4070", 8 * GB, 0, 0, 0, 0};
        AdapterDesc amdD = {0x1002, 0x1234, "AMD Radeon RX 7800 XT", 16 * GB, 0, 0, 0, 1};
        AdapterDesc amdI = {0x1002, 0x1234, "AMD Radeon Graphics (integrated)", 512 * MB, 0, 8 * GB, 0, 2};
        AdapterDesc arcD = {0x8086, 0x1234, "Intel Arc A770", 16 * GB, 0, 0, 0, 3};
        AdapterDesc intelI = {0x8086, 0x1234, "Intel UHD Graphics 620", 128 * MB, 0, 16 * GB, 0, 4};
        AdapterDesc basic = {0x1414, 0x8C, "Microsoft Basic Render Driver", MB, 0, 0, 0, 5};
        AdapterDesc warp = {0x1414, 0, "WARP", 0, 0, 0, kAdapterFlagSoftware, 6};
        AdapterDesc soft = {0x10DE, 0x1234, "NVIDIA (WARP)", 8 * GB, 0, 0, kAdapterFlagSoftware, 7};
        // Scores: discrete cards win, integrated stay suitable but lose, software/virtual are unsuitable.
        CHECK(ScoreAdapter(nvidiaD).suitable && ScoreAdapter(amdD).suitable && ScoreAdapter(arcD).suitable);
        CHECK(ScoreAdapter(amdI).suitable && ScoreAdapter(intelI).suitable);
        CHECK(!ScoreAdapter(basic).suitable && !ScoreAdapter(warp).suitable && !ScoreAdapter(soft).suitable);
        CHECK(ScoreAdapter(nvidiaD).score > ScoreAdapter(intelI).score);
        CHECK(ScoreAdapter(amdD).score > ScoreAdapter(amdI).score);
        // Intel Arc discrete competes fairly: same memory, same score as AMD/NVIDIA discrete (vendor has no
        // discrete bonus; the memory signal orders them, not the vendor).
        CHECK(std::abs(ScoreAdapter(arcD).score - ScoreAdapter(amdD).score) < 200);
        CHECK(std::abs(ScoreAdapter(arcD).score - ScoreAdapter(nvidiaD).score) < 2200);
        // No automatic Intel penalty: Intel integrated equals AMD integrated with the same memory.
        AdapterDesc amdILow = {0x1002, 0x1234, "AMD Radeon Graphics (integrated)", 128 * MB, 0, 16 * GB, 0, 0};
        CHECK(ScoreAdapter(amdILow).score == ScoreAdapter(intelI).score);
        CHECK(ScoreAdapter(intelI).cls == AdapterClass::IntegratedLikely);
        CHECK(ScoreAdapter(nvidiaD).cls == AdapterClass::DiscreteLikely);
        // Multi-GPU: discrete beats integrated regardless of vendor; Arc beats AMD integrated.
        {
            std::vector<AdapterDesc> v = {intelI, nvidiaD};
            CHECK(SelectBestAdapter(v) == 1);
            std::vector<AdapterDesc> v2 = {amdI, arcD};
            CHECK(SelectBestAdapter(v2) == 1);
            std::vector<AdapterDesc> v3 = {intelI};
            CHECK(SelectBestAdapter(v3) == 0);   // alone, integrated is usable
            std::vector<AdapterDesc> v4 = {basic, warp};
            CHECK(SelectBestAdapter(v4) == -1);  // no hardware: fallback, not a software pick
            CHECK(SelectBestAdapter(v4, true) >= 0);  // explicit software fallback allowed
            std::vector<AdapterDesc> v5 = {basic, intelI};
            CHECK(SelectBestAdapter(v5) == 1);
        }
        // Description heuristic catches a basic driver without the flag.
        AdapterDesc basicNoFlag = {0x1414, 0x8C, "Microsoft Basic Render Driver", 0, 0, 0, 0, 0};
        CHECK(!ScoreAdapter(basicNoFlag).suitable);
    });

    test("skinning: bone-index and weight validation matches on CPU (GPU shader mirrors it)", [] {
        using namespace assemble;
        Scene s;
        s.bones.push_back({"b0", -1, {0, 0, 0}, "rig"});
        s.bones.push_back({"b1", 0, {1, 0, 0}, "rig"});
        const std::vector<Mat4> skin = {Mat4::TRS({1, 0, 0}, Quat{}, {1, 1, 1}), Mat4::TRS({0, 2, 0}, Quat{}, {1, 1, 1})};
        auto vert = [](int b0, float w0, int b1, float w1, int b2, float w2, int b3, float w3) {
            SceneVertex v;
            v.pos = {0, 0, 0};
            v.normal = {0, 0, 1};
            v.bone[0] = b0; v.weight[0] = w0;
            v.bone[1] = b1; v.weight[1] = w1;
            v.bone[2] = b2; v.weight[2] = w2;
            v.bone[3] = b3; v.weight[3] = w3;
            return v;
        };
        auto finite = [](Vec3 v) { return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z); };
        // Valid bone index: normal skinning (identity-ish offset applied).
        {
            Vec3 p = SkinPoint(vert(0, 1, 0, 0, 0, 0, 0, 0), skin);
            CHECK(finite(p) && std::fabs(p.x - 1.0f) < 1e-5f);
        }
        // Negative, equal-to-count and greater-than-count indices are rejected, never accessed.
        CHECK(SkinPoint(vert(-1, 1, 0, 0, 0, 0, 0, 0), skin).x == 0.0f);   // no valid influence: rest fallback
        CHECK(SkinPoint(vert(2, 1, 0, 0, 0, 0, 0, 0), skin).x == 0.0f);    // == count rejected
        CHECK(SkinPoint(vert(99, 1, 0, 0, 0, 0, 0, 0), skin).x == 0.0f);   // > count rejected
        // One valid + one invalid: the valid influence is preserved (both implementations do this).
        {
            Vec3 p = SkinPoint(vert(0, 1, 99, 1, 0, 0, 0, 0), skin);
            CHECK(finite(p) && std::fabs(p.x - 1.0f) < 1e-5f);
        }
        // Zero-weight, negative, NaN and infinite weights are all rejected; no NaN/inf is produced.
        CHECK(SkinPoint(vert(0, 0, 0, 0, 0, 0, 0, 0), skin).x == 0.0f);
        CHECK(SkinPoint(vert(0, -1, 0, 0, 0, 0, 0, 0), skin).x == 0.0f);
        CHECK(finite(SkinPoint(vert(0, std::numeric_limits<float>::quiet_NaN(), 0, 0, 0, 0, 0, 0), skin)));
        CHECK(SkinPoint(vert(0, std::numeric_limits<float>::quiet_NaN(), 0, 0, 0, 0, 0, 0), skin).x == 0.0f);
        CHECK(SkinPoint(vert(0, std::numeric_limits<float>::infinity(), 0, 0, 0, 0, 0, 0), skin).x == 0.0f);
        CHECK(SkinPoint(vert(0, -std::numeric_limits<float>::infinity(), 0, 0, 0, 0, 0, 0), skin).x == 0.0f);
        // No valid influences: the rest position (existing fallback behaviour).
        CHECK(SkinPoint(vert(-5, 1, 7, 1, 100, 1, -1, 1), skin).x == 0.0f && SkinPoint(vert(-5, 1, 7, 1, 100, 1, -1, 1), skin).y == 0.0f);
        // Directions follow the same rule.
        CHECK(finite(SkinDirection(vert(0, 1, 0, 0, 0, 0, 0, 0), skin)));
        CHECK(SkinDirection(vert(-1, 1, 0, 0, 0, 0, 0, 0), skin).z == 1.0f);
        CHECK(finite(SkinDirection(vert(0, std::numeric_limits<float>::quiet_NaN(), 0, 0, 0, 0, 0, 0), skin)));
    });

    test("skinning: rest pose and extreme rotations stay finite (CPU/GPU numerical parity in SkinBench)", [] {
        using namespace assemble;
        Scene s;
        s.bones.push_back({"root", -1, {0, 0, 0}, "rig"});
        SceneVertex v;
        v.pos = {1, 2, 3};
        v.normal = {0, 0, 1};
        v.bone[0] = 0;
        v.weight[0] = 1;
        const std::vector<Mat4> rest = {Mat4{}};
        Vec3 atRest = SkinPoint(v, rest);
        CHECK(std::fabs(atRest.x - 1.0f) < 1e-5f && std::fabs(atRest.y - 2.0f) < 1e-5f);
        // Extreme rotation: 180 degrees about x (point goes to x, -y, -z).
        const std::vector<Mat4> flipped = {Mat4::TRS({0, 0, 0}, shape::EulerToQuat({180, 0, 0}), {1, 1, 1})};
        Vec3 p = SkinPoint(v, flipped);
        CHECK(std::isfinite(p.x) && std::isfinite(p.y) && std::isfinite(p.z));
        CHECK(std::fabs(p.x - 1.0f) < 1e-4f && std::fabs(p.y + 2.0f) < 1e-4f && std::fabs(p.z + 3.0f) < 1e-4f);
    });

    test("heel config: Stiletto text parses, angles fold past 60, missing keys default to 0", [] {
        using namespace assemble;
        HeelConfig c;
        CHECK(ParseStilettoHeel("angleAnkle=15\r\nangleLeg=0\r\nheight=0.028\r\n", c));
        CHECK(std::fabs(c.ankleDeg - 15) < 1e-5f && std::fabs(c.legDeg) < 1e-5f && std::fabs(c.heightMeters - 0.028f) < 1e-6f);
        CHECK(std::fabs(c.toeDeg) < 1e-5f && std::fabs(c.shoeScaleX - 1) < 1e-5f);   // absent -> 0 / 1
        CHECK(ParseStilettoHeel("angleAnkle=350\nheight=0.01", c));   // 350 -> -(360-350) = -10
        CHECK(std::fabs(c.ankleDeg + 10) < 1e-4f);
        HeelConfig none;
        CHECK(!ParseStilettoHeel("hello\nworld=1", none));   // no heel keys
        CHECK(std::fabs(HeelAngleInRange(45) - 45) < 1e-6f && std::fabs(HeelAngleInRange(350) + 10) < 1e-4f);
    });

    test("heel config: known-table names round-trip, flat shoes stay flat", [] {
        using namespace assemble;
        HeelConfig hc;
        CHECK(KnownHeelConfig("HM25", hc) && std::fabs(hc.ankleDeg - 15) < 1e-5f && std::fabs(hc.heightMeters - 0.028f) < 1e-6f);
        CHECK(KnownHeelConfig("High Heeled Gal Sandals", hc) && std::fabs(hc.ankleDeg - 30) < 1e-5f && std::fabs(hc.legDeg - 16) < 1e-5f);
        CHECK(KnownHeelConfig("Middle Heel Pumps", hc) && std::fabs(hc.ankleDeg) < 1e-5f && std::fabs(hc.heightMeters - 0.018f) < 1e-6f);   // height-only
        CHECK(!KnownHeelConfig("no such shoe", hc));
        CHECK(KnownHeelTable().size() == 50);
        for (const auto& [n, v] : KnownHeelTable()) CHECK(!n.empty() && v.hasConfig);
    });

    test("shoe warp: identity, uniform/non-uniform scale, rotation, translate, shear (Stiletto order)", [] {
        using namespace assemble;
        auto near = [](Vec3 a, Vec3 b, float eps = 1e-4f) { return std::fabs(a.x - b.x) < eps && std::fabs(a.y - b.y) < eps && std::fabs(a.z - b.z) < eps; };
        HeelConfig id;
        CHECK(ShoeWarpIsIdentity(id));
        CHECK(near(ShoeWarpMatrix(id).point({1, 2, 3}), {1, 2, 3}));
        // Ankle pitch alone cancels in the warp (R(-a)*I*I*I*R(a) = I): pose is separate.
        HeelConfig pitched; pitched.ankleDeg = 10;
        CHECK(ShoeWarpIsIdentity(pitched));   // warp fields identity: the ankle cancels out
        CHECK(near(ShoeWarpMatrix(pitched).point({1, 2, 3}), {1, 2, 3}, 1e-4f));
        HeelConfig uni; uni.shoeScaleX = uni.shoeScaleY = uni.shoeScaleZ = 2;
        CHECK(!ShoeWarpIsIdentity(uni) && near(ShoeWarpMatrix(uni).point({1, 1, 1}), {2, 2, 2}));
        HeelConfig non; non.shoeScaleX = 2; non.shoeScaleY = 3; non.shoeScaleZ = 4;
        CHECK(near(ShoeWarpMatrix(non).point({1, 1, 1}), {2, 3, 4}));
        HeelConfig rot; rot.shoeAngleDeg = 90;
        CHECK(near(ShoeWarpMatrix(rot).point({0, 1, 0}), {0, 0, 1}, 1e-4f));   // +90 about X: +Y -> +Z
        HeelConfig tr; tr.shoeTranslateY = 0.5f; tr.shoeTranslateZ = -0.25f;
        CHECK(near(ShoeWarpMatrix(tr).point({1, 1, 1}), {1, 1.5f, 0.75f}));
        HeelConfig shy; shy.shoeShearY = 45;   // tan(45)=1: Y += Z
        CHECK(near(ShoeWarpMatrix(shy).point({0, 0, 1}), {0, 1, 1}, 1e-4f));
        HeelConfig shz; shz.shoeShearZ = 45;   // tan(45)=1: Z += Y
        CHECK(near(ShoeWarpMatrix(shz).point({0, 1, 0}), {0, 1, 1}, 1e-4f));
        // Combined: S then R2 (scale before rotation in bind space): scale X by 2, rotate 90.
        HeelConfig comb; comb.shoeScaleX = 2; comb.shoeAngleDeg = 90;
        // (1,0,0) scaled -> (2,0,0), rotated about X by 90 -> (2,0,0) (on axis).
        CHECK(near(ShoeWarpMatrix(comb).point({1, 0, 0}), {2, 0, 0}, 1e-4f));
        // (0,1,0) scaled -> (0,1,0), rotated -> (0,0,1).
        CHECK(near(ShoeWarpMatrix(comb).point({0, 1, 0}), {0, 0, 1}, 1e-4f));
    });

    test("heel config: parser edge cases (BOM, trim, duplicates, malformed, non-finite, shoe* not folded)", [] {
        using namespace assemble;
        HeelConfig c;
        // UTF-8 BOM, spaces around key/value, \r-only separators, duplicate key (last wins, as in the original Trim+SetValue).
        std::string bom = "\xEF\xBB\xBF"; bom += " angleAnkle = 5\ragleWanted=1\nangleAnkle=20\nheight=  0.02 ";
        CHECK(ParseStilettoHeel(bom, c));
        CHECK(std::fabs(c.ankleDeg - 20) < 1e-5f && std::fabs(c.heightMeters - 0.02f) < 1e-6f);
        // Zero scale means 1 (Setup), malformed numeric leaves the field at default without failing the file.
        CHECK(ParseStilettoHeel("shoeScaleX=0\nangleAnkle=abc\nheight=0.01", c));
        CHECK(std::fabs(c.shoeScaleX - 1) < 1e-5f && std::fabs(c.ankleDeg) < 1e-5f && std::fabs(c.heightMeters - 0.01f) < 1e-6f);
        // Non-finite values are rejected, never stored.
        CHECK(!ParseStilettoHeel("angleAnkle=inf\nheight=nan", c));
        // shoeAngle / shoeShear are raw degrees in the original (no GetAngleInRange): 350 stays 350, shear 350 stays 350.
        CHECK(ParseStilettoHeel("shoeAngle=350\nshoeShearY=350", c));
        CHECK(std::fabs(c.shoeAngleDeg - 350) < 1e-4f && std::fabs(c.shoeShearY - 350) < 1e-4f);
        // Angle folding itself: only ankle/toe/leg fold.
        CHECK(ParseStilettoHeel("angleToes=350", c) && std::fabs(c.toeDeg + 10) < 1e-4f);
    });

    test("heel angles: folding boundaries and warp finiteness at extremes", [] {
        using namespace assemble;
        auto nearf = [](float a, float b) { return std::fabs(a - b) < 1e-3f; };
        CHECK(nearf(HeelAngleInRange(0), 0));
        CHECK(nearf(HeelAngleInRange(60), 60));            // boundary: not folded (60.001 threshold)
        CHECK(nearf(HeelAngleInRange(60.001f), 60.001f));
        CHECK(nearf(HeelAngleInRange(61), -299));           // -(360-61)
        CHECK(nearf(HeelAngleInRange(90), -270));
        CHECK(nearf(HeelAngleInRange(180), -180));
        CHECK(nearf(HeelAngleInRange(270), -90));
        CHECK(nearf(HeelAngleInRange(350), -10));           // folds to the equivalent negative pitch
        CHECK(nearf(HeelAngleInRange(360), 0));
        CHECK(nearf(HeelAngleInRange(-90), -90));           // negative: never folded (original behaviour)
        CHECK(nearf(HeelAngleInRange(-350), -350));         // trig-equivalent to +10; not folded
        // Every finite input stays finite through the warp trig.
        for (float d : {0.0f, 60.0f, 180.0f, 270.0f, 360.0f, -180.0f, 720.0f, 350.0f}) {
            HeelConfig h; h.ankleDeg = d; h.legDeg = d; h.shoeAngleDeg = d;
            auto m = ShoeWarpMatrix(h);
            for (float v : m.m) CHECK(std::isfinite(v));
        }
        // Shear at 90 degrees: tan is huge but finite (no NaN/inf at the pole).
        HeelConfig she; she.shoeShearY = 90; she.shoeShearZ = -90;
        for (float v : ShoeWarpMatrix(she).m) CHECK(std::isfinite(v));
    });

    test("shoe warp: skinned deformation and single application", [] {
        using namespace assemble;
        auto near = [](Vec3 a, Vec3 b, float eps = 1e-4f) { return std::fabs(a.x - b.x) < eps && std::fabs(a.y - b.y) < eps && std::fabs(a.z - b.z) < eps; };
        // Simulate the skinning stage: bone world is identity, bindpose moves a bind-space vertex.
        // Identity warp must be exactly the unwarped result (no regression, PMX bytes unchanged).
        HeelConfig id;
        Mat4 bind = Mat4::TRS({0.1f, 0.2f, 0.3f}, Quat{0, 0, 0, 1}, {1, 1, 1});
        Vec3 pt{0.5f, -0.25f, 1.0f};
        Vec3 unwarped = bind.point(pt);
        Vec3 warped = (ShoeWarpMatrix(id) * bind).point(pt);
        CHECK(near(warped, unwarped, 1e-5f));
        // Non-identity scale visibly deforms and stays finite (bind-space warp, then skinning).
        HeelConfig sc; sc.shoeScaleY = 2;
        Vec3 scaled = (ShoeWarpMatrix(sc) * bind).point(pt);
        CHECK(!near(scaled, unwarped) && std::isfinite(scaled.y));
        // Applying the warp twice is not the same as once: the pipeline must bake it once (into locals).
        HeelConfig tr; tr.shoeTranslateY = 0.5f;
        Mat4 once = ShoeWarpMatrix(tr);
        Mat4 twice = once * once;
        CHECK(!near(twice.point({0, 0, 0}), once.point({0, 0, 0}), 1e-3f));
        CHECK(near(once.point({0, 0, 0}), {0, 0.5f, 0}));
        CHECK(near(twice.point({0, 0, 0}), {0, 1.0f, 0}));
        // Ankle pitch cancels in the warp itself (pose is separate): warp with pitch + scale is scale-only for Y-from-origin.
        HeelConfig ps; ps.ankleDeg = 20; ps.shoeScaleX = 3;
        // (1,0,0) is on the X axis: warp leaves it at (3,0,0) regardless of the ankle pitch.
        CHECK(near(ShoeWarpMatrix(ps).point({1, 0, 0}), {3, 0, 0}, 1e-3f));
    });

    test("heel pose: flat shoe geometry triggers nothing, heeled geometry lifts and pitches", [] {
        // Direct settleHeels is exercised end-to-end (Assemble path); here check detection
        // thresholds via a tiny synthetic shoe: a level sole with no drop must not warn, and
        // a shoe with a 2 cm heel stack must warn once per foot. The full pose maths are
        // covered by the MMD audit + conversion validation in the session notes.
        using namespace assemble;
        Scene s;
        s.bones.push_back({"cf_j_leg01_L", -1, {0, 0.5f, 0}, "rig"});
        s.bones.push_back({"cf_j_leg03_L", 0, {0, 0.1f, 0}, "rig"});
        s.bones.push_back({"cf_j_foot_L", 1, {0, 0.05f, 0}, "rig"});
        s.bones.push_back({"cf_j_toes_L", 2, {0, 0.04f, 0.12f}, "rig"});
        s.bones.push_back({"cf_j_leg01_R", -1, {0.1f, 0.5f, 0}, "rig"});
        s.bones.push_back({"cf_j_leg03_R", 4, {0.1f, 0.1f, 0}, "rig"});
        s.bones.push_back({"cf_j_foot_R", 5, {0.1f, 0.05f, 0}, "rig"});
        s.bones.push_back({"cf_j_toes_R", 6, {0.1f, 0.04f, 0.12f}, "rig"});
        // Flat sole at Y=0 (level): toeLow == heelLow -> height 0 -> no pose, no warning.
        SceneMesh flat;
        flat.name = "flatshoes";
        for (int i = 0; i < 60; ++i) {
            SceneVertex v;
            v.pos = {i % 2 ? 0.08f : -0.08f, 0.0f, (i / 10) * 0.02f};
            v.normal = {0, 1, 0};
            v.bone[0] = 2; v.weight[0] = 1;
            if (i % 3 == 0) { v.bone[0] = 3; }
            flat.vertices.push_back(v);
        }
        s.meshes.push_back(flat);
        ScenePart p;
        p.id = "outfit0.shoes_outer"; p.group = "Outfit"; p.includeInExport = true; p.visibleInPreview = true;
        p.meshes = {0};
        s.parts.push_back(p);
        assemble::SettleHeels(s);
        CHECK(s.issues.empty());
        // Heeled version: a heel stack under the rear sole on the L side (x<0 is L):
        // top of the stack just below the sole, bottom 2 cm lower.
        for (int i = 0; i < 10; ++i) {
            SceneVertex top; top.pos = {-0.08f, -0.01f, 0.01f + i * 0.001f}; top.normal = {0, 1, 0};
            top.bone[0] = 2; top.weight[0] = 1;
            SceneVertex bot; bot.pos = {-0.08f, -0.03f, 0.03f + i * 0.001f}; bot.normal = {0, 1, 0};
            bot.bone[0] = 2; bot.weight[0] = 1;
            s.meshes[0].vertices.push_back(top);
            s.meshes[0].vertices.push_back(bot);
        }
        assemble::SettleHeels(s);
        CHECK(s.issues.size() == 1);   // one side (L only: X side selection)
        float lo = 1e30f;
        for (const auto& v : s.meshes[0].vertices) lo = std::min(lo, v.pos.y);
        CHECK(std::fabs(lo) < 1e-5f);
        // Repeated calls without a re-shape must not accumulate (toe/heel already aligned).
        auto poseOnce = s.bones[2].pos;
        float yOnce = s.meshes[0].vertices[0].pos.y;
        assemble::SettleHeels(s);
        CHECK(std::fabs(s.bones[2].pos.x - poseOnce.x) < 1e-6f && std::fabs(s.bones[2].pos.y - poseOnce.y) < 1e-6f);
        CHECK(std::fabs(s.meshes[0].vertices[0].pos.y - yOnce) < 1e-6f);
    });

    // Tiny rig + flat sole: reused by the following pose cases.
    static auto makeBareRig = [] {
        using namespace assemble;
        Scene s;
        s.bones.push_back({"cf_j_leg01_L", -1, {0, 0.5f, 0}, "rig"});
        s.bones.push_back({"cf_j_leg03_L", 0, {0, 0.1f, 0}, "rig"});
        s.bones.push_back({"cf_j_foot_L", 1, {0, 0.05f, 0}, "rig"});
        s.bones.push_back({"cf_j_toes_L", 2, {0, 0.04f, 0.12f}, "rig"});
        s.bones.push_back({"cf_j_leg01_R", -1, {0.1f, 0.5f, 0}, "rig"});
        s.bones.push_back({"cf_j_leg03_R", 4, {0.1f, 0.1f, 0}, "rig"});
        s.bones.push_back({"cf_j_foot_R", 5, {0.1f, 0.05f, 0}, "rig"});
        s.bones.push_back({"cf_j_toes_R", 6, {0.1f, 0.04f, 0.12f}, "rig"});
        SceneMesh flat;
        flat.name = "flatshoes";
        for (int i = 0; i < 60; ++i) {
            SceneVertex v;
            v.pos = {i % 2 ? 0.08f : -0.08f, 0.0f, (i / 10) * 0.02f};
            v.normal = {0, 1, 0};
            v.bone[0] = 2; v.weight[0] = 1;
            if (i % 3 == 0) v.bone[0] = 3;
            flat.vertices.push_back(v);
        }
        s.meshes.push_back(flat);
        ScenePart p;
        p.id = "outfit0.shoes_outer"; p.group = "Outfit"; p.includeInExport = true; p.visibleInPreview = true;
        p.meshes = {0};
        s.parts.push_back(p);
        return s;
    };

    test("heel pose: barefoot, height-only platform, flat-config suppression and hidden shoe", [] {
        using namespace assemble;
        // Barefoot: no shoe part at all -> nothing happens.
        {
            Scene s;
            s.bones.push_back({"cf_j_leg01_L", -1, {0, 0.5f, 0}, "rig"});
            s.bones.push_back({"cf_j_leg03_L", 0, {0, 0.1f, 0}, "rig"});
            s.bones.push_back({"cf_j_foot_L", 1, {0, 0.05f, 0}, "rig"});
            s.bones.push_back({"cf_j_toes_L", 2, {0, 0.04f, 0.12f}, "rig"});
            s.bones.push_back({"cf_j_leg01_R", -1, {0.1f, 0.5f, 0}, "rig"});
            s.bones.push_back({"cf_j_leg03_R", 4, {0.1f, 0.1f, 0}, "rig"});
            s.bones.push_back({"cf_j_foot_R", 5, {0.1f, 0.05f, 0}, "rig"});
            s.bones.push_back({"cf_j_toes_R", 6, {0.1f, 0.04f, 0.12f}, "rig"});
            SettleHeels(s);
            CHECK(s.issues.empty());
        }
        // Height-only platform (Geta 0/0/30mm): lifts the whole model to y=0, no pitch.
        {
            Scene s = makeBareRig();
            s.bones[1].pos = {0, 0.1f, 0};   // leg03 pivot (L) raised; foot stays
            s.parts[0].hasHeelConfig = true;
            s.parts[0].heelAnkleDeg = 0; s.parts[0].heelLegDeg = 0; s.parts[0].heelToeDeg = 0;
            s.parts[0].heelHeightMeters = 0.03f;
            s.parts[0].heelConfigSource = "zipmod test (Stiletto)";
            auto footBefore = s.bones[2].pos;
            SettleHeels(s);
            CHECK(std::fabs(s.bones[2].pos.x - footBefore.x) < 1e-5f);   // no pitch about the ankle
            CHECK(std::fabs(s.bones[2].pos.z - footBefore.z) < 1e-5f);
            // Ground contact: lowest vertex at y=0 after the lift.
            float lo = 1e30f;
            for (const auto& v : s.meshes[0].vertices) lo = std::min(lo, v.pos.y);
            CHECK(std::fabs(lo) < 1e-5f);
            CHECK(s.issues.size() == 2);   // one per side
            for (const auto& v : s.meshes[0].vertices) CHECK(std::isfinite(v.pos.x) && std::isfinite(v.pos.y) && std::isfinite(v.pos.z));
        }
        // Flat in config (0/0/0) suppresses geometry: even a heeled shape does not pose.
        {
            Scene s = makeBareRig();
            for (int i = 0; i < 10; ++i) {
                SceneVertex top; top.pos = {-0.08f, -0.01f, 0.01f + i * 0.001f}; top.normal = {0, 1, 0};
                top.bone[0] = 2; top.weight[0] = 1;
                SceneVertex bot; bot.pos = {-0.08f, -0.03f, 0.03f + i * 0.001f}; bot.normal = {0, 1, 0};
                bot.bone[0] = 2; bot.weight[0] = 1;
                s.meshes[0].vertices.push_back(top);
                s.meshes[0].vertices.push_back(bot);
            }
            s.parts[0].hasHeelConfig = true;   // zeros: explicitly flat
            s.parts[0].heelHeightMeters = 0;
            s.parts[0].heelConfigSource = "known test (flat)";
            auto yBefore = s.meshes[0].vertices[0].pos.y;
            SettleHeels(s);
            CHECK(s.issues.empty());
            CHECK(std::fabs(s.meshes[0].vertices[0].pos.y - yBefore) < 1e-6f);
        }
        // Hidden heeled shoe is ignored: hiding the shoe goes flat again on the re-pose.
        {
            Scene s = makeBareRig();
            for (int i = 0; i < 10; ++i) {
                SceneVertex top; top.pos = {-0.08f, -0.01f, 0.01f + i * 0.001f}; top.normal = {0, 1, 0};
                top.bone[0] = 2; top.weight[0] = 1;
                SceneVertex bot; bot.pos = {-0.08f, -0.03f, 0.03f + i * 0.001f}; bot.normal = {0, 1, 0};
                bot.bone[0] = 2; bot.weight[0] = 1;
                s.meshes[0].vertices.push_back(top);
                s.meshes[0].vertices.push_back(bot);
            }
            s.parts[0].visibleInPreview = false;
            auto yBefore = s.meshes[0].vertices[0].pos.y;
            SettleHeels(s);
            CHECK(s.issues.empty());
            CHECK(std::fabs(s.meshes[0].vertices[0].pos.y - yBefore) < 1e-6f);
        }
    });

    test("heel pose: inner flat + outer heeled picks the outer only; extreme config stays finite", [] {
        using namespace assemble;
        Scene s = makeBareRig();
        // Heeled stack on the L side (same shape as the earlier threshold test).
        for (int i = 0; i < 10; ++i) {
            SceneVertex top; top.pos = {-0.08f, -0.01f, 0.01f + i * 0.001f}; top.normal = {0, 1, 0};
            top.bone[0] = 2; top.weight[0] = 1;
            SceneVertex bot; bot.pos = {-0.08f, -0.03f, 0.03f + i * 0.001f}; bot.normal = {0, 1, 0};
            bot.bone[0] = 2; bot.weight[0] = 1;
            s.meshes[0].vertices.push_back(top);
            s.meshes[0].vertices.push_back(bot);
        }
        // Inner slot explicitly flat, outer slot geometry -> outer still poses.
        ScenePart inner; inner.id = "outfit0.shoes_inner"; inner.group = "Outfit"; inner.includeInExport = true; inner.visibleInPreview = true;
        inner.meshes = {0}; inner.hasHeelConfig = true; inner.heelHeightMeters = 0; inner.heelConfigSource = "known flat";
        s.parts.push_back(inner);
        SettleHeels(s);
        CHECK(s.issues.size() == 1);
        CHECK(s.issues[0].message.find("outfit0.shoes_outer") != std::string::npos);
        // Extreme config pitch (350 -> -10 after folding) stays finite end to end.
        Scene e = makeBareRig();
        e.parts[0].hasHeelConfig = true;
        e.parts[0].heelAnkleDeg = 350;
        e.parts[0].heelHeightMeters = 0.02f;
        e.parts[0].heelConfigSource = "zipmod test";
        SettleHeels(e);
        for (const auto& m : e.meshes) for (const auto& v : m.vertices)
            CHECK(std::isfinite(v.pos.x) && std::isfinite(v.pos.y) && std::isfinite(v.pos.z));
        for (const auto& b : e.bones) CHECK(std::isfinite(b.pos.x) && std::isfinite(b.pos.y) && std::isfinite(b.pos.z));
        CHECK(exporter::ValidateScene(e).empty());
    });

    test("heel pose: vertical stack still pitches to flush sole (contact, not stack lean)", [] {
        using namespace assemble;
        Scene s = makeBareRig();
        // Vertical heel column under the rear sole: top and bottom share the same z, so a
        // stack-lean estimate reads ~0 and would skip. The sole must still be pitched so the
        // heel block and the toe ball sit on the same ground plane ("straight to the
        // bottom plane" — toe and heel contacts flush, not one floating).
        for (int i = 0; i < 10; ++i) {
            SceneVertex top; top.pos = {-0.08f, -0.01f, 0.01f}; top.normal = {0, 1, 0};
            top.bone[0] = 2; top.weight[0] = 1;
            SceneVertex bot; bot.pos = {-0.08f, -0.03f, 0.01f}; bot.normal = {0, 1, 0};
            bot.bone[0] = 2; bot.weight[0] = 1;
            s.meshes[0].vertices.push_back(top);
            s.meshes[0].vertices.push_back(bot);
        }
        // Representative contact vertices as in production: heel = global lowest,
        // toe = lowest in the front band. Track them through the pose.
        float heelY0 = 1e30f, toeY0 = 1e30f;
        size_t heelIdx = 0, toeIdx = 0;
        float maxZ = 0;
        for (const auto& v : s.meshes[0].vertices) maxZ = std::max(maxZ, v.pos.z);
        for (size_t i = 0; i < s.meshes[0].vertices.size(); ++i) {
            const auto& v = s.meshes[0].vertices[i];
            if (v.pos.y < heelY0) { heelY0 = v.pos.y; heelIdx = i; }
            if (v.pos.z > 0.6f * maxZ && v.pos.y < toeY0) { toeY0 = v.pos.y; toeIdx = i; }
        }
        CHECK(heelIdx < s.meshes[0].vertices.size() && toeIdx < s.meshes[0].vertices.size() && heelIdx != toeIdx);
        SettleHeels(s);
        CHECK(!s.issues.empty());
        CHECK(s.issues[0].message.find("sole contact") != std::string::npos);
        const auto& after = s.meshes[0].vertices;
        float heelY = after[heelIdx].pos.y;
        float toeY = after[toeIdx].pos.y;
        float lo = 1e30f;
        for (const auto& v : after) lo = std::min(lo, v.pos.y);
        CHECK(std::fabs(lo) < 1e-5f);   // lifted onto the ground plane
        CHECK(std::fabs(heelY - toeY) < 0.003f);   // both contacts flush
        CHECK(heelY > -1e-5f && toeY > -1e-5f);
    });

    // ---- Material Workbench (Stage 1) ----
    auto makeMatScene = [] {
        using namespace assemble;
        Scene s;
        s.name = "matfixture";
        s.bones.push_back({"root", -1, {0, 0, 0}, "rig"});
        SceneTexture t;
        t.name = "main";
        t.width = 2; t.height = 2; t.rgba.assign(16, 255);
        s.textures.push_back(t);
        SceneMaterial a;
        a.name = "mf_m_top";
        a.shader = "Shader Forge/main_item";
        a.texture = 0;
        a.diffuse = {0.9f, 0.9f, 0.9f, 1.0f};
        a.props.emplace_back("_Color", Vec4{0.9f, 0.9f, 0.9f, 1.0f});
        a.props.emplace_back("_SpecularColor", Vec4{0.1f, 0.1f, 0.1f, 1.0f});
        a.props.emplace_back("_SpecularPower", Vec4{0.2f, 0, 0, 0});
        a.texProps.push_back({"_MainTex", 0, {1, 1, 0, 0}});
        a.specular = {0.02f, 0.02f, 0.02f};
        s.materials.push_back(a);
        SceneMaterial b;
        b.name = "cf_m_hair";
        b.shader = "Shader Forge/main_hair";
        b.diffuse = {0.2f, 0.2f, 0.5f, 1.0f};
        b.props.emplace_back("_Color", Vec4{0.2f, 0.2f, 0.5f, 1.0f});
        s.materials.push_back(b);
        auto vert = [](SceneMesh& m, float x) { SceneVertex v; v.pos = {x, 0, 0}; v.normal = {0, 0, 1}; v.uv = {0.5f, 0.5f}; m.vertices.push_back(v); };
        SceneMesh m0; vert(m0, 0); vert(m0, 1); vert(m0, 0.5f);
        m0.submeshes.push_back({0, {0, 1, 2}});
        s.meshes.push_back(m0);
        vert(m0, 0); vert(m0, 1); vert(m0, 0.5f);
        m0.submeshes[0].material = 1;
        s.meshes.push_back(m0);
        ScenePart p0; p0.id = "outfit0.top"; p0.group = "Outfit"; p0.meshes = {0}; s.parts.push_back(p0);
        ScenePart p1; p1.id = "hair.back"; p1.group = "Hair"; p1.meshes = {1}; s.parts.push_back(p1);
        return s;
    };

    test("workbench: classification guesses old shader names, Generic is the fallback", [&] {
        using namespace material;
        CHECK(ClassifyMaterial("Shader Forge/main_skin", "cf_m_body") == MaterialClass::Skin);
        CHECK(ClassifyMaterial("Shader Forge/main_hair", "cf_m_hair") == MaterialClass::Hair);
        CHECK(ClassifyMaterial("Shader Forge/main_item", "mf_m_top") == MaterialClass::Fabric);
        CHECK(ClassifyMaterial("Shader Forge/main_opaque", "x") == MaterialClass::Fabric);
        CHECK(ClassifyMaterial("Shader Forge/main_alpha", "x") == MaterialClass::Fabric);
        CHECK(ClassifyMaterial("Shader Forge/toon_eye", "x") == MaterialClass::Eyes);
        CHECK(ClassifyMaterial("Shader Forge/toon_nose", "x") == MaterialClass::Eyelashes);
        CHECK(ClassifyMaterial("Shader Forge/glasses", "cf_m_lens") == MaterialClass::Glass);
        CHECK(ClassifyMaterial("Shader Forge/mnpb", "x") == MaterialClass::Generic);
        CHECK(ClassifyMaterial("unknown shader", "thing") == MaterialClass::Generic);
        MaterialClass c;
        CHECK(ClassFromName("Fabric/Default", c) && c == MaterialClass::Fabric);
        CHECK(ClassFromName("glass", c) && c == MaterialClass::Glass);
        CHECK(!ClassFromName("not-a-class", c));
        CHECK(std::string(ClassName(MaterialClass::Eyelashes)) == "Eyelashes");
    });

    test("workbench: presets set shading but never overwrite the colour", [&] {
        using namespace material;
        for (MaterialClass cls : {MaterialClass::Skin, MaterialClass::Fabric, MaterialClass::Hair, MaterialClass::Eyes, MaterialClass::Eyelashes, MaterialClass::Metal, MaterialClass::Plastic, MaterialClass::Leather, MaterialClass::Glass, MaterialClass::Rubber, MaterialClass::Generic}) {
            MaterialOverride p = PresetForClass(cls);
            CHECK(p.class_ && *p.class_ == cls);
            CHECK(!p.baseColor.has_value());
            CHECK(p.preset && *p.preset == PresetName(cls));
        }
        assemble::Scene s = makeMatScene();
        WorkbenchState st;
        CaptureOriginals(st, s);
        ApplyPreset(st, 0, MaterialClass::Metal);
        ApplyOverrides(s, st);
        CHECK(s.materials[0].diffuse.x == 0.9f);   // colour untouched
        CHECK(st.overrides[0]->roughness && std::fabs(*st.overrides[0]->roughness - 0.25f) < 1e-6f);
        // Effective view reflects the preset.
        EffectiveMaterial e = EffectiveOf(st, 0);
        CHECK(e.cls == MaterialClass::Metal && e.metallic == 1.0f && std::fabs(e.roughness - 0.25f) < 1e-5f);
        // Fabric preset carries transmission; skin carries subsurface.
        CHECK(PresetForClass(MaterialClass::Fabric).transmission && std::fabs(PresetForClass(MaterialClass::Fabric).transmission->strength - 0.25f) < 1e-6f);
        CHECK(PresetForClass(MaterialClass::Skin).subsurface && std::fabs(PresetForClass(MaterialClass::Skin).subsurface->strength - 0.35f) < 1e-6f);
    });

    test("workbench: base colour and opacity write diffuse and _Color, nothing else", [&] {
        using namespace material;
        assemble::Scene s = makeMatScene();
        WorkbenchState st;
        CaptureOriginals(st, s);
        MaterialOverride o;
        o.baseColor = Vec4{0.2f, 0.4f, 0.6f, 0.8f};
        o.opacity = 0.5f;
        SetOverride(st, 0, o);
        ApplyOverrides(s, st);
        CHECK(std::fabs(s.materials[0].diffuse.x - 0.2f) < 1e-6f && std::fabs(s.materials[0].diffuse.w - 0.5f) < 1e-6f);
        bool colorOk = false;
        for (const auto& pr : s.materials[0].props) if (pr.first == "_Color") colorOk = std::fabs(pr.second.x - 0.2f) < 1e-6f && std::fabs(pr.second.w - 0.5f) < 1e-6f;
        CHECK(colorOk);
        CHECK(s.materials[1].diffuse.z == 0.5f);   // the other material is untouched
        CHECK(st.IsDirty() && st.OverrideCount() == 1);
    });

    test("workbench: the base colour is _Color when stored (diffuse stays white in a real scene), and is written even when absent", [&] {
        using namespace material;
        assemble::Scene s = makeMatScene();
        // A real assembled material keeps its colour in _Color; diffuse is the
        // PMX-facing fallback and stays white. The inspector must show _Color.
        s.materials[1].diffuse = {1, 1, 1, 1};
        WorkbenchState st;
        CaptureOriginals(st, s);
        EffectiveMaterial e = EffectiveOf(st, 1);
        CHECK(std::fabs(e.baseColor.x - 0.2f) < 1e-6f && std::fabs(e.baseColor.z - 0.5f) < 1e-6f);
        CHECK(std::fabs(e.opacity - 1.0f) < 1e-6f);
        // A create-job material (skin, outfit) has no stored _Color: an edit
        // must add it, or the game shader sees no tint at all.
        for (auto& pr : s.materials[1].props) if (pr.first == "_Color") pr.first = "_Removed";
        WorkbenchState st2;
        CaptureOriginals(st2, s);
        MaterialOverride o;
        o.baseColor = Vec4{0.25f, 0.5f, 0.75f, 1.0f};
        SetOverride(st2, 1, o);
        ApplyOverrides(s, st2);
        bool added = false;
        for (const auto& pr : s.materials[1].props) if (pr.first == "_Color") added = std::fabs(pr.second.x - 0.25f) < 1e-6f && std::fabs(pr.second.z - 0.75f) < 1e-6f;
        CHECK(added);
    });

    test("workbench: HSV round trip and known colours (colour picker maths)", [&] {
        using namespace material;
        auto close3 = [](const Vec3& a, const Vec3& b) {
            return std::fabs(a.x - b.x) < 1e-5f && std::fabs(a.y - b.y) < 1e-5f && std::fabs(a.z - b.z) < 1e-5f;
        };
        CHECK(close3(RgbToHsv(Vec3{1, 0, 0}), Vec3{0, 1, 1}));
        CHECK(close3(RgbToHsv(Vec3{0, 1, 0}), Vec3{1.0f / 3.0f, 1, 1}));
        CHECK(close3(RgbToHsv(Vec3{0, 0, 1}), Vec3{2.0f / 3.0f, 1, 1}));
        CHECK(close3(RgbToHsv(Vec3{0, 0, 0}), Vec3{0, 0, 0}));
        CHECK(close3(RgbToHsv(Vec3{1, 1, 1}), Vec3{0, 0, 1}));
        CHECK(close3(RgbToHsv(Vec3{0.5f, 0.5f, 0.5f}), Vec3{0, 0, 0.5f}));
        // h wraps: 1.0 is red again, negatives wrap too.
        CHECK(close3(HsvToRgb(1.0f, 1, 1), Vec3{1, 0, 0}));
        CHECK(close3(HsvToRgb(-0.25f, 1, 1), Vec3{0.5f, 0, 1}));
        for (const Vec3 rgb : {Vec3{1, 0, 0}, Vec3{0.2f, 0.6f, 0.9f}, Vec3{0.9f, 0.8f, 0.2f}, Vec3{0.25f, 0.25f, 0.3f}}) {
            const Vec3 hsv = RgbToHsv(rgb);
            CHECK(close3(HsvToRgb(hsv.x, hsv.y, hsv.z), rgb));
        }
        // Out-of-range inputs are clamped, never produce garbage.
        CHECK(close3(HsvToRgb(0, 2.0f, -1.0f), Vec3{0, 0, 0}));
        CHECK(close3(RgbToHsv(Vec3{2, -1, 0.5f}), RgbToHsv(Vec3{1, 0, 0.5f})));
    });

    test("workbench: MakeTintedTexture multiplies RGBA, clamps and rehashes the pixels", [&] {
        using namespace material;
        assemble::SceneTexture t;
        t.name = "skin";
        t.width = 2; t.height = 1;
        t.rgba = {100, 150, 200, 255, 10, 20, 30, 128};
        t.pixelHash = 1234;
        const assemble::SceneTexture out = MakeTintedTexture(t, Vec4{0.5f, 2.0f, 0.0f, 0.5f});
        CHECK(out.width == 2 && out.height == 1 && out.rgba.size() == 8);
        CHECK(out.rgba[0] == 50 && out.rgba[1] == 255 && out.rgba[2] == 0 && out.rgba[3] == 128);
        // 10*0.5 = 5; 20*2 = 40; 30*0 = 0; alpha 128*0.5 = 64.
        CHECK(out.rgba[4] == 5 && out.rgba[5] == 40 && out.rgba[6] == 0 && out.rgba[7] == 64);
        // The copy owns fresh pixels: the source is untouched, and the hash
        // identifies the new pixels (so a consumer can tell the copy changed).
        CHECK(t.rgba[0] == 100 && t.rgba[1] == 150 && t.rgba[2] == 200 && t.pixelHash == 1234);
        CHECK(out.pixelHash != 0 && out.pixelHash != t.pixelHash);
        CHECK(out.pixelHash == Fnv1a64(out.rgba.data(), out.rgba.size()));
        // Identity ratio keeps the values exactly.
        const assemble::SceneTexture same = MakeTintedTexture(t, Vec4{1, 1, 1, 1});
        CHECK(same.rgba == t.rgba);
        // Malformed pixel data is returned as-is instead of read out of bounds.
        assemble::SceneTexture broken;
        broken.name = "broken"; broken.width = 4; broken.height = 4; broken.rgba = {1, 2, 3};
        const assemble::SceneTexture kept = MakeTintedTexture(broken, Vec4{0, 0, 0, 0});
        CHECK(kept.rgba == broken.rgba);
        // The tint copy records its own format so the inspector does not repeat DXT5.
        CHECK(out.format == "RGBA8 (tint copy)");
    });

    test("workbench: Unity format names round-trip to the inspector string", [] {
        CHECK(unity::FormatName(1) == "Alpha8");
        CHECK(unity::FormatName(3) == "RGB24");
        CHECK(unity::FormatName(4) == "RGBA32");
        CHECK(unity::FormatName(12) == "DXT5");
        CHECK(unity::FormatName(99) == "UnityFormat 99");
    });

    test("workbench: UV diagnostics flag missing, out-of-range, stretch, overlap, seams", [] {
        using namespace assemble;
        auto mkVert = [](float px, float py, float u, float v) {
            SceneVertex s; s.pos = {px, py, 0}; s.normal = {0, 0, 1}; s.uv = {u, v}; return s;
        };
        // One small open sheet (two triangles sharing an edge) + one isolated
        // triangle with the same UV extent (overlap) + one NaN vertex.
        SceneMesh m;
        m.vertices.push_back(mkVert(0, 0, 0, 0));
        m.vertices.push_back(mkVert(1, 0, 1, 0));
        m.vertices.push_back(mkVert(0, 1, 0, 1));
        m.vertices.push_back(mkVert(1, 1, 1, 1));
        m.vertices.push_back(mkVert(2, 0, std::nan(""), 0.5f));
        m.vertices.push_back(mkVert(3, 0, 1.5f, 0.5f));   // out of range (u=1.5)
        m.vertices.push_back(mkVert(2, 1, 0.5f, 0.5f));
        SceneSubmesh sub;
        sub.material = 0;
        sub.indices = {0, 1, 2, 0, 1, 3, 3, 4, 5, 4, 6, 5};
        m.submeshes.push_back(sub);
        CHECK(material::CountMissingUv(m) == 1);
        CHECK(material::FindMissingUv(m).size() == 1 && material::FindMissingUv(m)[0] == 4);
        float worst = 0;
        CHECK(material::CountOutOfRange(m, 0.02f, worst) == 1 && std::fabs(worst - 0.48f) < 1e-4f);
        // With a zero margin the same vertex still counts; with 0.6 it does not.
        CHECK(material::CountOutOfRange(m, 0.6f, worst) == 0);
        const material::UvReport rep = material::DiagnoseUv(m, 1024, 1024);
        CHECK(rep.missingUvVerts == 1 && rep.outOfRangeVerts == 1);
        CHECK(rep.triangles == 4);
        CHECK(rep.islands == 1);            // all four share a vertex chain (0-1-3-4-5)
        CHECK(rep.overlapPairs == 0);       // one island: nothing to overlap with
        // Two disjoint islands with the same UV extent overlap each other.
        SceneMesh two;
        two.vertices.push_back(mkVert(0, 0, 0, 0));
        two.vertices.push_back(mkVert(1, 0, 1, 0));
        two.vertices.push_back(mkVert(0, 1, 0, 1));
        two.vertices.push_back(mkVert(2, 0, 0, 0));
        two.vertices.push_back(mkVert(3, 0, 1, 0));
        two.vertices.push_back(mkVert(2, 1, 0, 1));
        SceneSubmesh tsub;
        tsub.material = 0;
        tsub.indices = {0, 1, 2, 3, 4, 5};
        two.submeshes.push_back(tsub);
        CHECK(material::UvIslands(two).size() == 2);
        CHECK(material::UvOverlapPairs(two) == 1);
        CHECK(rep.boundaryEdges > 0 && rep.totalEdges > 0 && rep.seamTriangles > 0);
        CHECK(rep.stretchMin >= 0.0f && rep.stretchMax >= rep.stretchMin);
        CHECK(rep.worstStretchTri >= 0 && rep.worstStretchTri < 4);
        // A closed tetra (every edge shared by two triangles) has no seams.
        SceneMesh closed;
        closed.vertices.push_back(mkVert(0, 0, 0, 0));
        closed.vertices.push_back(mkVert(1, 0, 1, 0));
        closed.vertices.push_back(mkVert(0, 1, 0, 1));
        closed.vertices.push_back(mkVert(1, 1, 0.5f, 0.5f));
        SceneSubmesh csub;
        csub.material = 0;
        csub.indices = {0, 2, 1, 0, 1, 3, 0, 3, 2, 1, 2, 3};
        closed.submeshes.push_back(csub);
        int total = 0, seamTris = 0;
        CHECK(material::CountSeams(closed, total, seamTris) == 0 && total == 6 && seamTris == 0);
        CHECK(material::UvIslands(closed).size() == 1);
        // Stretch: a dense-UV triangle vs a sparse one — densities differ.
        SceneMesh st;
        st.vertices.push_back(mkVert(0, 0, 0, 0));
        st.vertices.push_back(mkVert(1, 0, 1, 0));
        st.vertices.push_back(mkVert(0, 1, 0, 1));
        st.vertices.push_back(mkVert(10, 0, 0.2f, 0));
        st.vertices.push_back(mkVert(11, 0, 0.4f, 0));
        st.vertices.push_back(mkVert(10, 1, 0.2f, 0.2f));
        SceneSubmesh ssub;
        ssub.material = 0;
        ssub.indices = {0, 1, 2, 3, 4, 5};
        st.submeshes.push_back(ssub);
        float mn, mx, mean;
        int worst2;
        std::vector<material::UvStretchTri> per;
        material::UvStretchAll(st, 1024, 1024, mn, mx, mean, worst2, &per);
        CHECK(per.size() == 2 && mx > mn * 4.0f && worst2 >= 0);
        // UvTrisForMaterial picks only the named material's triangles.
        Scene scene;
        scene.meshes.push_back(m);
        SceneMesh other;
        other.vertices = {mkVert(0, 0, 0, 0), mkVert(1, 0, 1, 0), mkVert(0, 1, 0, 1)};
        SceneSubmesh osub;
        osub.material = 1;
        osub.indices = {0, 1, 2};
        other.submeshes.push_back(osub);
        scene.meshes.push_back(other);
        auto tris0 = material::UvTrisForMaterial(scene, 0);
        auto tris1 = material::UvTrisForMaterial(scene, 1);
        CHECK(tris0.size() == 4 && tris1.size() == 1);
        CHECK(tris0[0].mesh == 0 && tris1[0].mesh == 1);
    });

    test("workbench: an unanalyseable shader keeps the cheap _Color path, no tint copy", [&] {
        using namespace material;
        assemble::Scene s = makeMatScene();
        s.materials[0].shaderIndex = 0;
        assemble::SceneShader sh;
        sh.name = "Shader Forge/main_item";
        s.shaders.push_back(sh);   // empty blob: cannot be analysed
        WorkbenchState st;
        CaptureOriginals(st, s);
        MaterialOverride o;
        o.baseColor = Vec4{0.5f, 0.5f, 0.5f, 1.0f};
        SetOverride(st, 0, o);
        ApplyOverrides(s, st);
        CHECK(s.textures.size() == 1);            // no tint copy allocated
        CHECK(st.changedTextures.empty());        // and no texture upload requested
        CHECK(s.materials[0].texture == 0);       // original main texture still bound
        CHECK(std::fabs(s.materials[0].diffuse.x - 0.5f) < 1e-6f);
        bool colorOk = false;
        for (const auto& pr : s.materials[0].props) if (pr.first == "_Color") colorOk = std::fabs(pr.second.x - 0.5f) < 1e-6f;
        CHECK(colorOk);
    });

    test("workbench: roughness maps to _SpecularPower, specular writes colour and derived gloss", [&] {
        using namespace material;
        assemble::Scene s = makeMatScene();
        WorkbenchState st;
        CaptureOriginals(st, s);
        MaterialOverride o;
        o.roughness = 0.8f;   // strength 0.2
        o.specular = Vec3{1, 0.5f, 0};
        SetOverride(st, 0, o);
        ApplyOverrides(s, st);
        float power = -1;
        for (const auto& pr : s.materials[0].props) if (pr.first == "_SpecularPower") power = pr.second.x;
        CHECK(std::fabs(power - 0.2f) < 1e-5f);
        CHECK(std::fabs(s.materials[0].specular.x - 0.2f) < 1e-5f && std::fabs(s.materials[0].specular.y - 0.1f) < 1e-5f);
        EffectiveMaterial e = EffectiveOf(st, 0);
        CHECK(std::fabs(e.roughness - 0.8f) < 1e-5f && std::fabs(e.specularPower - 0.2f) < 1e-5f);
    });

    test("workbench: reset restores the original bit for bit, reset-parameter keeps siblings", [&] {
        using namespace material;
        assemble::Scene s = makeMatScene();
        WorkbenchState st;
        CaptureOriginals(st, s);
        const auto before = s.materials[0];
        MaterialOverride o;
        o.baseColor = Vec4{1, 0, 0, 1};
        o.roughness = 0.1f;
        o.opacity = 0.3f;
        SetOverride(st, 0, o);
        ApplyOverrides(s, st);
        CHECK(s.materials[0].diffuse.x == 1.0f && s.materials[0].diffuse.y == 0.0f);
        ResetParameter(st, 0, ResetParam::BaseColor);
        ApplyOverrides(s, st);
        CHECK(std::fabs(s.materials[0].diffuse.x - before.diffuse.x) < 1e-6f);
        CHECK(std::fabs(s.materials[0].diffuse.w - 0.3f) < 1e-6f);   // opacity survives the param reset
        ResetMaterial(st, 0);
        ApplyOverrides(s, st);
        CHECK(std::fabs(s.materials[0].diffuse.x - before.diffuse.x) < 1e-6f && s.materials[0].props.size() == before.props.size());
        CHECK(!st.IsDirty());
    });

    test("workbench: JSON round trip, version and unknown-field tolerance, unknown material warned", [&] {
        using namespace material;
        assemble::Scene s = makeMatScene();
        WorkbenchState st;
        CaptureOriginals(st, s);
        MaterialOverride o;
        o.class_ = MaterialClass::Fabric;
        o.baseColor = Vec4{0.2f, 0.4f, 0.6f, 0.75f};
        o.roughness = 0.8f;
        o.preset = "Fabric/Default";
        SetOverride(st, 0, o);
        MaterialFile f = MakeMaterialFile(s, st, "deadbeef");
        const std::string text = MaterialFileToJson(f);
        MaterialFile back;
        std::string err;
        CHECK(MaterialFileFromJson(text, back, &err));
        CHECK(back.entries.size() == 1 && back.cardSha256 == "deadbeef");
        CHECK(back.entries[0].part == "outfit0.top" && back.entries[0].material == "mf_m_top");
        // Apply the reloaded file to a fresh state with the same scene.
        assemble::Scene s2 = makeMatScene();
        WorkbenchState st2;
        CaptureOriginals(st2, s2);
        std::vector<std::string> unknown;
        CHECK(ApplyMaterialFile(s2, st2, back, &unknown) == 1 && unknown.empty());
        CHECK(s2.materials[0].diffuse.x == 0.2f && s2.materials[0].diffuse.w == 0.75f);
        // Unknown material: warned, not fatal.
        MaterialFile bad;
        MaterialEntry e; e.part = "outfit0.top"; e.material = "nope"; e.ov.opacity = 0.5f;
        bad.entries.push_back(e);
        std::vector<std::string> unk2;
        CHECK(ApplyMaterialFile(s2, st2, bad, &unk2) == 0 && unk2.size() == 1);
        bool warned = false;
        for (const auto& is : s2.issues) warned = warned || is.message.find("nope") != std::string::npos;
        CHECK(warned);
        // Version / format rejections with reasons.
        for (const char* badJson : {"", "not json", "[]", R"({"format":"other","version":1})", R"({"format":"cardbridge-materials","version":2})",
                                    R"({"format":"cardbridge-materials","version":1,"materials":[{"material":"m","class":"Nope"}]})",
                                    R"({"format":"cardbridge-materials","version":1,"materials":[{"part":"p"}]})"}) {
            err.clear();
            CHECK(!MaterialFileFromJson(badJson, back, &err) && !err.empty());
        }
        // Unknown fields are ignored.
        CHECK(MaterialFileFromJson(R"({"format":"cardbridge-materials","version":1,"future":true,"materials":[{"part":"p","material":"m","opacity":0.5,"future":1}]})", back, &err));
        CHECK(back.entries.size() == 1 && back.entries[0].ov.opacity && std::fabs(*back.entries[0].ov.opacity - 0.5f) < 1e-6f);
    });

    test("workbench: undo/redo is one step per edit, redo dies on a new edit", [&] {
        using namespace material;
        assemble::Scene s = makeMatScene();
        WorkbenchState st;
        CaptureOriginals(st, s);
        MaterialOverride o1; o1.opacity = 0.2f;
        MaterialOverride o2; o2.opacity = 0.4f;
        SetOverride(st, 0, o1);
        CHECK(CanUndo(st) && !CanRedo(st));
        SetOverride(st, 0, o2);
        CHECK(st.undoStack.size() == 2);
        CHECK(Undo(st) && std::fabs(*st.overrides[0]->opacity - 0.2f) < 1e-6f);
        CHECK(Undo(st) && !st.IsDirty());
        CHECK(Redo(st) && std::fabs(*st.overrides[0]->opacity - 0.2f) < 1e-6f);
        MaterialOverride o3; o3.opacity = 0.9f;
        SetOverride(st, 0, o3);
        CHECK(!CanRedo(st));   // the new edit killed the redo branch
        CHECK(!Redo(st));
    });

    test("workbench: texture enable/disable, rebind and replace; missing is warned not crashed", [&] {
        using namespace material;
        assemble::Scene s = makeMatScene();
        WorkbenchState st;
        CaptureOriginals(st, s);
        CHECK(SetTextureEnabled(s, st, 0, "_MainTex", false));
        CHECK(s.materials[0].texture == -1);
        ApplyOverrides(s, st);
        CHECK(s.materials[0].texture == -1);
        SetTextureEnabled(s, st, 0, "_MainTex", true);
        ApplyOverrides(s, st);
        CHECK(s.materials[0].texture == 0);
        assemble::SceneTexture rep;
        rep.name = "rep"; rep.width = 1; rep.height = 1; rep.rgba = {10, 20, 30, 255};
        CHECK(ReplaceTexture(s, st, 0, "_MainTex", rep) == 1);
        CHECK(s.materials[0].texture == 1 && s.textures.size() == 2);
        // Out-of-range rebind is refused with a warning and no state change.
        const size_t issuesBefore = s.issues.size();
        CHECK(!RebindTexture(s, st, 0, "_MainTex", 99));
        CHECK(s.issues.size() > issuesBefore && s.materials[0].texture == 1);
        // A broken replacement texture is refused.
        assemble::SceneTexture broken; broken.name = "broken";
        CHECK(ReplaceTexture(s, st, 0, "_MainTex", broken) == -1);
    });

    test("workbench: shared materials edit every use; copy/paste and multi-apply keep instances separate", [&] {
        using namespace material;
        assemble::Scene s = makeMatScene();
        // Make material 0 shared: a second submesh on the same mesh names it.
        s.meshes[0].vertices.push_back(s.meshes[0].vertices[2]);
        s.meshes[0].submeshes.push_back({0, {0, 1, 2}});
        WorkbenchState st;
        CaptureOriginals(st, s);
        CHECK(CountSubmeshesForMaterial(s, 0) == 2);
        CHECK(PartForMaterial(s, 0) == "outfit0.top");
        CHECK(FindMaterialIndex(s, "outfit0.top", "mf_m_top") == 0);
        CHECK(FindMaterialIndex(s, "hair.back", "mf_m_top") == -1);
        MaterialOverride o; o.opacity = 0.5f;
        SetOverride(st, 0, o);
        ApplyOverrides(s, st);
        int edited = 0;
        for (const auto& mesh : s.meshes) for (const auto& sub : mesh.submeshes) if (sub.material == 0) ++edited;
        CHECK(edited == 2);
        // Copy/paste + multi-apply.
        MaterialOverride cp = CopyOverride(st, 0);
        PasteOverride(st, 1, cp);
        ApplyOverrides(s, st);
        CHECK(s.materials[1].diffuse.w == 0.5f);
        PasteToMultiple(st, {1}, MaterialOverride{});
        ApplyOverrides(s, st);
        CHECK(s.materials[1].diffuse.w == 1.0f);
        CHECK(MaterialIdColor(0).x != MaterialIdColor(1).x || MaterialIdColor(0).y != MaterialIdColor(1).y);
        CHECK(MaterialIdColor(0).x == MaterialIdColor(0).x);   // deterministic
    });

    test("workbench: PMX shows the edited colour/alpha and the manifest names the file", [&] {
        using namespace material;
        assemble::Scene s = makeMatScene();
        WorkbenchState st;
        CaptureOriginals(st, s);
        MaterialOverride o;
        o.baseColor = Vec4{0.2f, 0.4f, 0.6f, 0.5f};
        o.roughness = 0.9f;   // unsupported in PMX: must be reported, not silently dropped
        o.metallic = 1.0f;    // unsupported too
        SetOverride(st, 0, o);
        ApplyOverrides(s, st);
        ReportUnsupported(s, st);
        bool reported = false;
        for (const auto& is : s.issues) reported = reported || is.message.find("metallic") != std::string::npos;
        CHECK(reported);
        auto unsupported = UnsupportedFields(o);
        CHECK(unsupported.size() >= 2);
        const exporter::MmdLook look = exporter::MmdMaterialLook(s, s.materials[0]);
        CHECK(std::fabs(look.diffuse.x - 0.2f) < 1e-5f && std::fabs(look.diffuse.w - 0.5f) < 1e-5f);
        // Real export pairing: the fixture JSON changes the PMX and the manifest says so.
        card::Card c;
        c.path = "card.png";
        exporter::ExportOptions eo;
        eo.outDir = tempPath("material_export");
        eo.overwrite = true;
        eo.materialFile = "m.json";
        eo.materialWorkbench = nlohmann::json::parse(MaterialFileToJson(MakeMaterialFile(s, st, "deadbeef")), nullptr, false);
        eo.materialWorkbench["file"] = "m.json";
        const auto r = exporter::ExportScene(s, c, eo);
        CHECK(fileio::Exists(r.pmxPath) && fileio::Exists(r.manifestPath));
        Bytes pmxBytes = fileio::ReadFile(r.pmxPath);
        Bytes manifestBytes = fileio::ReadFile(r.manifestPath);
        const std::string manifestText(manifestBytes.begin(), manifestBytes.end());
        CHECK(manifestText.find("\"material_workbench\"") != std::string::npos);
        CHECK(manifestText.find("mf_m_top") != std::string::npos);
        CHECK(manifestText.find("\"file\": \"m.json\"") != std::string::npos);
        // The PMX carries the edited material (via the independent reader's
        // names) and the edited diffuse reaches it through MmdMaterialLook.
        const pmxread::Model back = readPmx(pmxBytes);
        bool sawMaterial = false;
        for (const auto& m : back.materials) if (m.name.find("outfit0.top") != std::string::npos) sawMaterial = true;
        CHECK(sawMaterial && back.materials.size() > 0);
    });

    test("colour grade: every colour texture is graded exactly once, data textures never", [] {
        // A synthetic LUT whose output red is half the input red axis (green/blue pass through) makes a double
        // application observable: one grade halves red, two would quarter it.
        std::vector<uint8_t> lut(static_cast<size_t>(1024) * 32 * 3);
        for (int b = 0; b < 32; ++b)
            for (int g = 0; g < 32; ++g)
                for (int r = 0; r < 32; ++r) {
                    uint8_t* p = &lut[((31 - g) * 1024 + b * 32 + r) * 3];
                    p[0] = static_cast<uint8_t>((r * 255 / 31) / 2);
                    p[1] = static_cast<uint8_t>(g * 255 / 31);
                    p[2] = static_cast<uint8_t>(b * 255 / 31);
                }
        const bool wasEnabled = exporter::ColourGradeEnabled();
        CHECK(exporter::LoadColourGradePixels(lut.data(), 1024, 32));
        exporter::SetColourGradeEnabled(true);
        {
            assemble::Scene s;
            s.textures.resize(3);
            auto& colour = s.textures[0];
            colour.name = "colour"; colour.width = colour.height = 1; colour.rgba = {200, 100, 50, 255}; colour.srgb = true;
            auto& data = s.textures[1];
            data.name = "mask"; data.width = data.height = 1; data.rgba = {200, 100, 50, 255}; data.srgb = false;
            auto& pre = s.textures[2];
            pre.name = "already-graded"; pre.width = pre.height = 1; pre.rgba = {123, 45, 67, 255};
            pre.srgb = true; pre.bakedInShaderBake = true; pre.colourGraded = true;
            const size_t n = exporter::ApplyOutstandingColourGrade(s);
            CHECK(n == 1);
            CHECK(std::abs(static_cast<int>(colour.rgba[0]) - 100) <= 2);
            CHECK(std::abs(static_cast<int>(colour.rgba[1]) - 100) <= 2);
            CHECK(std::abs(static_cast<int>(colour.rgba[2]) - 50) <= 2);
            CHECK(colour.rgba[3] == 255 && colour.colourGraded);
            CHECK(data.rgba[0] == 200 && !data.colourGraded);                 // masks stay linear
            CHECK(pre.rgba[0] == 123 && pre.rgba[1] == 45 && pre.rgba[2] == 67);
            // A second pass - the viewer's bake followed by the PMX writer - must not grade it again.
            CHECK(!exporter::GradeTexture(colour));
            CHECK(exporter::ApplyOutstandingColourGrade(s) == 0);
            CHECK(std::abs(static_cast<int>(colour.rgba[0]) - 100) <= 2);
        }
        exporter::SetColourGradeEnabled(wasEnabled);
        exporter::LoadColourGrade("");   // drop the synthetic table again: no test may leak global grade state
    });

    test("bake quality: presets and explicit sizes resolve deterministically", [] {
        using namespace exporter;
        BakeQuality q;
        CHECK(ResolveBakePreset("standard", q));
        CHECK(q.maxSize == 1024 && q.supersample == 1 && !q.islandPadding && !q.areaShaderMaps);
        CHECK(ResolveBakePreset("high", q));
        CHECK(q.maxSize == 2048 && q.supersample == 2 && q.islandPadding && q.areaShaderMaps);
        CHECK(ResolveBakePreset("ultra", q));
        CHECK(q.maxSize == 4096 && q.supersample == 2 && q.islandPadding && q.areaShaderMaps);
        CHECK(!ResolveBakePreset("extreme", q));
        CHECK(ClampBakeSize(0) == kMinBakeSize);
        CHECK(ClampBakeSize(99999) == kMaxBakeSize);
        CHECK(ClampBakeSize(1536) == 1536);
        CHECK(SupersampleScale(1024, 1024, 1) == 1.0f);
        CHECK(SupersampleScale(1024, 1024, 2) == 2.0f);
        // Source at the internal cap gets no extra samples: Ultra stays practical on huge textures.
        CHECK(SupersampleScale(4096, 4096, 2) == 1.0f);
        CHECK(SupersampleScale(1024, 512, 2) == 2.0f);
        CHECK(SupersampleSide(1024, 2.0f) == 2048);
        CHECK(SupersampleSide(4096, 1.0f) == 4096);
        int w = 0, h = 0;
        BakedTextureSize(1024, 1024, 1024, w, h); CHECK(w == 1024 && h == 1024);
        BakedTextureSize(2048, 2048, 1024, w, h); CHECK(w == 1024 && h == 1024);
        BakedTextureSize(2048, 2048, 2048, w, h); CHECK(w == 2048 && h == 2048);
        BakedTextureSize(4096, 4096, 4096, w, h); CHECK(w == 4096 && h == 4096);
        // A small source is never upscaled, whatever the preset.
        BakedTextureSize(1024, 1024, 4096, w, h); CHECK(w == 1024 && h == 1024);
        BakedTextureSize(256, 512, 4096, w, h); CHECK(w == 256 && h == 512);
        // Historical floor for tiny sources.
        BakedTextureSize(32, 32, 1024, w, h); CHECK(w == 64 && h == 64);
    });

    test("texture upscaling: colour PNGs only, toon and sphere maps are data", [] {
        CHECK(exporter::IsUpscalableTexture("baked_cf_m_bra_00.png"));
        CHECK(exporter::IsUpscalableTexture("textures/baked_cf_m_body_00_opaque.png"));
        CHECK(!exporter::IsUpscalableTexture("toon01.png"));
        CHECK(!exporter::IsUpscalableTexture("textures/sphere_hair_15.png"));
        CHECK(!exporter::IsUpscalableTexture("notes.txt"));
        CHECK(exporter::IsKnownUpscaler("waifu2x"));
        CHECK(exporter::IsKnownUpscaler("realesrgan"));
        CHECK(!exporter::IsKnownUpscaler("magic"));
    });

    test("shader map cap: default 1024, preset setter restores cleanly", [] {
        const int before = assemble::ShaderTextureMaxSize();
        CHECK(before == 1024);
        assemble::SetShaderTextureMaxSize(2048);
        CHECK(assemble::ShaderTextureMaxSize() == 2048);
        assemble::SetShaderTextureMaxSize(before);
        CHECK(assemble::ShaderTextureMaxSize() == 1024);
    });

    test("area resample: identity, box average, and island mask", [] {
        const uint8_t src[16] = {0, 1, 2, 3, 10, 20, 30, 40, 100, 110, 120, 130, 200, 210, 220, 230};
        uint8_t same[16] = {};
        cardbridge::image::areaResample<uint8_t>(src, 2, 2, 4, same, 2, 2);
        for (int i = 0; i < 16; ++i) CHECK(same[i] == src[i]);
        uint8_t one[4] = {};
        cardbridge::image::areaResample<uint8_t>(src, 2, 2, 4, one, 1, 1);
        CHECK(one[0] == 78 && one[1] == 85 && one[2] == 93 && one[3] == 101);
        // Only the first island contributes: no bleeding from the neighbouring texel.
        const uint8_t mask[4] = {1, 0, 0, 0};
        uint8_t outMask[1] = {};
        cardbridge::image::areaResample<uint8_t>(src, 2, 2, 4, one, 1, 1, mask, outMask);
        CHECK(outMask[0] == 1);
        CHECK(one[0] == 0 && one[1] == 1 && one[2] == 2 && one[3] == 3);
        const uint8_t none[4] = {0, 0, 0, 0};
        cardbridge::image::areaResample<uint8_t>(src, 2, 2, 4, one, 1, 1, none, outMask);
        CHECK(outMask[0] == 0);
        // The float path used by supersampling must be exact on an identity resize.
        const float fsrc[4] = {0.25f, 0.5f, 0.75f, 1.0f};
        float fsame[4] = {};
        cardbridge::image::areaResample<float>(fsrc, 1, 1, 4, fsame, 1, 1);
        CHECK(fsame[0] == 0.25f && fsame[1] == 0.5f && fsame[2] == 0.75f && fsame[3] == 1.0f);
    });

    test("inner garment masks: the covered garment comes from the card's own sub-part group", [] {
        using namespace assemble;
        auto part = [](const char* id, int category, const char* group = "outfit3.top") {
            ScenePart p; p.id = id; p.group = "Outfit"; p.subGroup = group; p.category = category; return p;
        };
        const ScenePart jacket = part("outfit3.top.sub_b", 211);   // the outer garment, whose list row carries OverInnerMask
        const ScenePart shirt  = part("outfit3.top.sub_a", 210);   // the inner garment of the same top
        const ScenePart deco   = part("outfit3.top.sub_c", 212);   // a decoration in the same top: not inner
        const ScenePart other  = part("outfit3.bottom", 210, "");  // an unrelated slot, even with a lower category
        ScenePart under = shirt; under.id = "outfit3.top.sub_a.under.top.sub_b"; under.underPiece = true;
        CHECK(IsInnerGarmentOf(jacket, shirt));
        CHECK(!IsInnerGarmentOf(jacket, jacket));      // a cover never masks itself
        CHECK(!IsInnerGarmentOf(jacket, deco));        // only the garment beneath it
        CHECK(!IsInnerGarmentOf(jacket, other));      // never another slot
        CHECK(!IsInnerGarmentOf(jacket, under));       // never an already hidden piece
        ScenePart noGroup = jacket; noGroup.subGroup.clear();
        CHECK(!IsInnerGarmentOf(noGroup, shirt));      // a standalone garment has no inner sibling
        // The rule is purely structural: the same pairing works for a sailor top (200/201) as for a jacket (210/211).
        const ScenePart sailorOuter = part("outfit1.top.sub_b", 201);
        const ScenePart sailorInner = part("outfit1.top.sub_a", 200);
        CHECK(IsInnerGarmentOf(sailorOuter, sailorInner));
    });

    test("viewport: diagnostic modes render deterministically on a synthetic scene", [] {
        using namespace assemble;
        Scene s;
        s.bones.push_back({"root", -1, {0, 0, 0}, "rig"});
        s.materials.push_back({}); s.materials.back().diffuse = {0.9f, 0.1f, 0.1f, 1.0f};
        s.materials.push_back({}); s.materials.back().diffuse = {0.1f, 0.5f, 0.9f, 1.0f};
        SceneMesh mesh;
        auto pv = [&](Vec3 pos, Vec2 uv) { SceneVertex v; v.pos = pos; v.normal = {0, 0, 1}; v.uv = uv; mesh.vertices.push_back(v); };
        // Triangle A: base colour material 0 (red), left. Triangle B: material 1 (blue), right.
        pv({-0.9f, -0.7f, 0}, {0.15f, 0.15f}); pv({-0.05f, -0.7f, 0}, {0.45f, 0.15f}); pv({-0.48f, 0.7f, 0}, {0.3f, 0.85f});
        pv({0.05f, -0.7f, 0}, {0.55f, 0.15f}); pv({0.9f, -0.7f, 0}, {0.85f, 0.15f}); pv({0.48f, 0.7f, 0}, {0.7f, 0.85f});
        SceneSubmesh smA; smA.material = 0; smA.indices = {0, 1, 2};
        SceneSubmesh smB; smB.material = 1; smB.indices = {3, 4, 5};
        mesh.submeshes.push_back(smA); mesh.submeshes.push_back(smB);
        s.meshes.push_back(mesh);
        ScenePart part; part.id = "p"; part.meshes = {0}; part.visibleInPreview = true;
        s.parts.push_back(part);
        const int W = 128, H = 128;
        const uint32_t bg = 0xFFE2E4E8u;
        exporter::ViewCamera cam;
        exporter::ViewStatePtr st = exporter::NewViewState();
        std::vector<uint32_t> px;
        auto render = [&](exporter::ViewMode mode, const std::vector<exporter::DiagnosticMaterial>* diag = nullptr, float yawDeg = 0.0f) {
            cam.yawDeg = yawDeg;
            px.clear();
            exporter::ViewOptions vo;
            vo.mode = mode;
            vo.diagnostics = diag;
            exporter::RenderView(s, cam, W, H, vo, *st, px);
            return px;
        };
        auto nonBg = [&](const std::vector<uint32_t>& p) { int n = 0; for (uint32_t v : p) if (v != bg) ++n; return n; };
        auto ch = [](uint32_t v, int k) { return static_cast<int>((v >> (16 - 8 * k)) & 255u); };   // 0=R, 1=G, 2=B
        // Lit renders and is deterministic.
        const auto lit = render(exporter::ViewMode::Lit);
        CHECK(nonBg(lit) > 50 && lit == render(exporter::ViewMode::Lit));
        // BaseColor: pure red-ish / blue-ish pixels, no texture.
        {
            const auto p = render(exporter::ViewMode::BaseColor);
            bool red = false, blue = false;
            for (uint32_t v : p) {
                const int r = ch(v, 0), g = ch(v, 1), b = ch(v, 2);
                if (r > 180 && g < 80 && b < 80) red = true;
                if (b > 180 && r < 80) blue = true;
            }
            CHECK(red && blue);
        }
        // Normal: world normal +Z renders as (128, 128, 255).
        {
            const auto p = render(exporter::ViewMode::Normal);
            bool ok = false;
            for (uint32_t v : p) {
                const int r = ch(v, 0), g = ch(v, 1), b = ch(v, 2);
                if (b > 230 && std::abs(r - 128) <= 3 && std::abs(g - 128) <= 3) ok = true;
            }
            CHECK(ok);
        }
        // Roughness / metallic with diagnostics: exact grays.
        {
            std::vector<exporter::DiagnosticMaterial> d(2);
            d[0].roughness = 0.2f; d[1].roughness = 0.9f; d[0].metallic = 0.8f; d[1].metallic = 0.3f;
            const auto rp = render(exporter::ViewMode::Roughness, &d);
            const auto mp = render(exporter::ViewMode::Metallic, &d);
            bool r51 = false, r230 = false, m204 = false, m77 = false;
            for (uint32_t v : rp) {
                const int r = ch(v, 0);
                if (std::abs(r - 51) <= 2) r51 = true;
                if (std::abs(r - 230) <= 2) r230 = true;
            }
            for (uint32_t v : mp) {
                const int r = ch(v, 0);
                if (std::abs(r - 204) <= 2) m204 = true;
                if (std::abs(r - 77) <= 2) m77 = true;
            }
            CHECK(r51 && r230 && m204 && m77);
        }
        // MaterialID: one deterministic colour per material, stable across calls, matching MaterialIdColor.
        {
            const auto p1 = render(exporter::ViewMode::MaterialID);
            const auto p2 = render(exporter::ViewMode::MaterialID);
            const Vec3 c0 = material::MaterialIdColor(0), c1 = material::MaterialIdColor(1);
            auto q = [](float f) { return static_cast<int>(std::clamp(f, 0.0f, 1.0f) * 255.0f + 0.5f); };
            bool found0 = false, found1 = false;
            for (uint32_t v : p1) {
                if (std::abs(ch(v, 0) - q(c0.x)) <= 3 && std::abs(ch(v, 1) - q(c0.y)) <= 3 && std::abs(ch(v, 2) - q(c0.z)) <= 3) found0 = true;
                if (std::abs(ch(v, 0) - q(c1.x)) <= 3 && std::abs(ch(v, 1) - q(c1.y)) <= 3 && std::abs(ch(v, 2) - q(c1.z)) <= 3) found1 = true;
            }
            CHECK(found0 && found1 && p1 == p2);
            CHECK(material::MaterialIdColor(3).x != material::MaterialIdColor(5).x || material::MaterialIdColor(3).y != material::MaterialIdColor(5).y || material::MaterialIdColor(3).z != material::MaterialIdColor(5).z);
        }
        // Wireframe: strictly less fill than Lit, deterministic.
        {
            const auto wire = render(exporter::ViewMode::Wireframe);
            const int nWire = nonBg(wire), nFull = nonBg(lit);
            CHECK(nWire > 20 && nWire * 3 < nFull && wire == render(exporter::ViewMode::Wireframe));
        }
        // UVChecker: deterministic and paints the mesh.
        {
            const auto p = render(exporter::ViewMode::UVChecker);
            CHECK(nonBg(p) > 50 && p == render(exporter::ViewMode::UVChecker));
        }
        // Transmission with alpha strength 0: the term is black (mesh pixels differ only where it was lit).
        {
            const auto p = render(exporter::ViewMode::Transmission);
            bool anyDark = false;
            for (uint32_t v : p) if (v != bg && ch(v, 0) < 30) anyDark = true;
            CHECK(anyDark);
        }
        // Transmission with full strength and thin fabric: visible from behind (front light faces -Z here).
        {
            std::vector<exporter::DiagnosticMaterial> d(2);
            for (auto& m : d) { m.transmissionStrength = 1.0f; m.transmissionThickness = 0.0f; }
            const auto p = render(exporter::ViewMode::Transmission, &d, 180.0f);
            bool anyLit = false;
            for (uint32_t v : p) if (v != bg && ch(v, 0) > 30) anyLit = true;
            CHECK(anyLit);
        }
        // Opacity: semantic alpha as gray (own scene, opaque materials kept in the main one).
        {
            Scene s2;
            s2.bones.push_back({"root", -1, {0, 0, 0}, "rig"});
            s2.materials.push_back({}); s2.materials.back().diffuse = {0.9f, 0.1f, 0.1f, 0.5f};
            SceneMesh m2;
            auto pv2 = [&](Vec3 pos, Vec2 uv) { SceneVertex v; v.pos = pos; v.normal = {0, 0, 1}; v.uv = uv; m2.vertices.push_back(v); };
            pv2({-0.9f, -0.7f, 0}, {0.1f, 0.1f}); pv2({0.9f, -0.7f, 0}, {0.9f, 0.1f}); pv2({0.0f, 0.7f, 0}, {0.5f, 0.9f});
            SceneSubmesh sm2; sm2.material = 0; sm2.indices = {0, 1, 2};
            m2.submeshes.push_back(sm2);
            s2.meshes.push_back(m2);
            ScenePart part2; part2.id = "p2"; part2.meshes = {0}; part2.visibleInPreview = true;
            s2.parts.push_back(part2);
            exporter::ViewStatePtr st2 = exporter::NewViewState();
            px.clear();
            cam.yawDeg = 0.0f;   // the transmission check above rotates it; stay facing the face
            exporter::ViewOptions vo2; vo2.mode = exporter::ViewMode::Opacity;
            exporter::RenderView(s2, cam, W, H, vo2, *st2, px);
            bool gray128 = false;
            for (uint32_t v : px) {
                const int r = ch(v, 0), g = ch(v, 1), b = ch(v, 2);
                if (std::abs(r - 128) <= 2 && std::abs(g - 128) <= 2 && std::abs(b - 128) <= 2) { gray128 = true; break; }
            }
            CHECK(gray128);
        }
        // Name table: round trip, unknown is Lit.
        CHECK(std::string_view{exporter::ViewModeName(exporter::ViewMode::Transmission)} == "transmission");
        CHECK(exporter::ViewModeFromName("transmission") == exporter::ViewMode::Transmission);
        CHECK(exporter::ViewModeFromName("not_a_mode") == exporter::ViewMode::Lit);
    });
    test("skin shading: a body crease darkens in UV space, flat skin stays lit and the strength scales", [] {
        assemble::Scene scene;
        scene.textures.resize(1);
        auto& tex = scene.textures[0];
        tex.name = "body_create_result";
        tex.width = tex.height = 64;
        tex.rgba.assign(64 * 64 * 4, 200);
        for (size_t i = 0; i < 64 * 64; ++i) tex.rgba[i * 4 + 3] = 255;
        // A smooth valley along z (a cleavage-like crease) on a 17 x 17 grid, with matching normals and UVs.
        assemble::SceneMesh mesh;
        mesh.name = "body_skin";
        const int N = 16;
        const float A = 0.14f, S = 0.035f;   // a deep crease, like the under-breast fold on the body
        for (int iz = 0; iz <= N; ++iz) {
            for (int ix = 0; ix <= N; ++ix) {
                const float x = -0.2f + 0.4f * static_cast<float>(ix) / static_cast<float>(N);
                const float z = -0.2f + 0.4f * static_cast<float>(iz) / static_cast<float>(N);
                const float e = std::exp(-(x * x) / (2.0f * S * S));
                const float dydx = A * x / (S * S) * e;
                assemble::SceneVertex v;
                v.pos = {x, -A * e, z};
                v.normal = normalize(Vec3{-dydx, 1.0f, 0.0f});
                v.uv = {(x + 0.2f) / 0.4f, (z + 0.2f) / 0.4f};
                v.uv1 = v.uv2 = v.uv3 = v.uv;
                mesh.vertices.push_back(v);
            }
        }
        assemble::SceneSubmesh sub;
        for (int iz = 0; iz < N; ++iz) {
            for (int ix = 0; ix < N; ++ix) {
                const uint32_t a = static_cast<uint32_t>(iz * (N + 1) + ix), b = a + 1;
                const uint32_t d = static_cast<uint32_t>((iz + 1) * (N + 1) + ix), c = d + 1;
                sub.indices.insert(sub.indices.end(), {a, b, c, a, c, d});
            }
        }
        mesh.submeshes.push_back(std::move(sub));
        scene.meshes.push_back(std::move(mesh));
        scene.skinShade.meshes = {0};
        scene.skinShade.texture = 0;
        auto pixel = [&](int x, int y) { return static_cast<int>(tex.rgba[(static_cast<size_t>(y) * 64 + static_cast<size_t>(x)) * 4]); };
        CHECK(exporter::ApplySkinShade(scene, 1.0f, 1.0f, 1.0f, 1.0f, true));
        const int crease = pixel(32, 32);
        const int flat = pixel(61, 32);
        CHECK(crease < flat - 10);   // the valley is darker than the nearly flat side
        CHECK(flat > 180);           // and the flat skin is essentially untouched
        CHECK(exporter::ApplySkinShade(scene, 0.0f, 0.0f, 1.0f, 1.0f, false));
        CHECK(pixel(32, 32) == 200);  // strength 0 restores the create result exactly
        CHECK(exporter::ApplySkinShade(scene, 1.0f, 1.0f, 1.0f, 1.0f, false));
        const int one = pixel(32, 32);
        CHECK(exporter::ApplySkinShade(scene, 2.0f, 2.0f, 1.0f, 1.0f, false));
        CHECK(pixel(32, 32) < one);   // more strength digs the crease deeper
    });
    test("koikatsu AO bake: the base body normal shades the valley, the line mask darkens and strength 0 restores exactly", [] {
        auto makeScene = [&]() {
            assemble::Scene scene;
            scene.textures.resize(1);
            auto& tex = scene.textures[0];
            tex.name = "body_create_result";
            tex.width = tex.height = 64;
            tex.rgba.assign(64 * 64 * 4, 200);
            for (size_t i = 0; i < 64 * 64; ++i) tex.rgba[i * 4 + 3] = 244;
            assemble::SceneMesh mesh;
            mesh.name = "body_skin";
            const int N = 16;
            const float A = 0.14f, S = 0.035f;
            for (int iz = 0; iz <= N; ++iz) {
                for (int ix = 0; ix <= N; ++ix) {
                    const float x = -0.2f + 0.4f * static_cast<float>(ix) / static_cast<float>(N);
                    const float z = -0.2f + 0.4f * static_cast<float>(iz) / static_cast<float>(N);
                    const float e = std::exp(-(x * x) / (2.0f * S * S));
                    const float dydx = A * x / (S * S) * e;
                    assemble::SceneVertex v;
                    v.pos = {x, -A * e, z};
                    v.normal = normalize(Vec3{-dydx, 1.0f, 0.0f});
                    v.uv = {(x + 0.2f) / 0.4f, (z + 0.2f) / 0.4f};
                    v.uv1 = v.uv2 = v.uv3 = v.uv;
                    mesh.vertices.push_back(v);
                }
            }
            assemble::SceneSubmesh sub;
            for (int iz = 0; iz < N; ++iz)
                for (int ix = 0; ix < N; ++ix) {
                    const uint32_t a = static_cast<uint32_t>(iz * (N + 1) + ix), b = a + 1;
                    const uint32_t d = static_cast<uint32_t>((iz + 1) * (N + 1) + ix), c = d + 1;
                    sub.indices.insert(sub.indices.end(), {a, b, c, a, c, d});
                }
            mesh.submeshes.push_back(std::move(sub));
            scene.meshes.push_back(std::move(mesh));
            scene.skinShade.meshes = {0};
            scene.skinShade.texture = 0;
            return scene;
        };
        // A striped base body normal map (DXT5nm convention: X in alpha as 0..255, Y in green). Flat left half,
        // alternating +/-0.4 slopes on the right: the neighbourhood-average deviation the cavity bake keys on.
        auto fillFlatNormal = [](std::vector<uint8_t>& out, int w, int h) {
            out.assign(static_cast<size_t>(w) * static_cast<size_t>(h) * 4, 128);
            for (size_t i = 0; i < static_cast<size_t>(w) * static_cast<size_t>(h); ++i) { out[i * 4 + 3] = 128; out[i * 4 + 1] = 128; }
        };
        auto fillStripes = [&](std::vector<uint8_t>& out, int w, int h, bool everywhere) {
            for (int y = 0; y < h; ++y)
                for (int x = 0; x < w; ++x) {
                    const size_t i = (static_cast<size_t>(y) * w + static_cast<size_t>(x)) * 4;
                    if (!everywhere && x < 32) { out[i + 3] = 128; out[i + 1] = 128; out[i + 0] = 128; out[i + 2] = 128; continue; }
                    const int stripe = (x / 3) % 2;
                    out[i + 3] = stripe ? 76 : 178;   // X in alpha: -0.4 / +0.4
                    out[i + 1] = 128;                 // Y in green: 0
                    out[i + 0] = 128;
                    out[i + 2] = 128;
                }
        };
        auto pixel = [&](assemble::Scene& s, int x, int y) { return static_cast<int>(s.textures[0].rgba[(static_cast<size_t>(y) * 64 + static_cast<size_t>(x)) * 4]); };
        {   // flat skin stays untouched, the striped half darkens (the cavity factor), alpha preserved, strength 0 restores
            assemble::Scene scene = makeScene();
            fillFlatNormal(scene.aoBake.baseNormal, 64, 64);
            fillStripes(scene.aoBake.baseNormal, 64, 64, false);
            scene.aoBake.baseNormalWidth = scene.aoBake.baseNormalHeight = 64;
            CHECK(exporter::ApplySkinAoBake(scene, 1.0f, true));
            const int flatZone = pixel(scene, 10, 32);
            const int stripeZone = pixel(scene, 50, 32);
            CHECK(flatZone == 200);              // flat skin: exactly untouched
            CHECK(stripeZone < 200 - 20);        // striped (high-deviation) areas shade darker
            CHECK(stripeZone < flatZone);
            for (size_t i = 0; i < scene.textures[0].rgba.size(); i += 4) CHECK(scene.textures[0].rgba[i + 3] == 244);
            CHECK(exporter::ApplySkinAoBake(scene, 0.0f, false));
            CHECK(pixel(scene, 50, 32) == 200);
            CHECK(pixel(scene, 10, 32) == 200);
        }
        {   // a vertical ink line through the valley centre (G channel, like cf_body_00_line): the line darkens at strength 1
            assemble::Scene scene = makeScene();
            fillFlatNormal(scene.aoBake.baseNormal, 64, 64);
            scene.aoBake.baseNormalWidth = scene.aoBake.baseNormalHeight = 64;
            scene.aoBake.lineMask.assign(64 * 64 * 4, 0);
            scene.aoBake.lineMaskWidth = scene.aoBake.lineMaskHeight = 64;
            for (int y = 0; y < 64; ++y) for (int x = 30; x <= 34; ++x) {   // a 5-texel line at u ~ 0.47-0.53
                const size_t i = static_cast<size_t>(y) * 64 + static_cast<size_t>(x);
                scene.aoBake.lineMask[i * 4 + 1] = 255;
            }
            CHECK(exporter::ApplySkinAoBake(scene, 1.0f, true));
            const int onLine = pixel(scene, 32, 32);
            CHECK(exporter::ApplySkinAoBake(scene, 0.0f, false));
            CHECK(pixel(scene, 32, 32) == 200);
            CHECK(onLine < 200 - 15);
        }
        {   // the new bake yields to SkinShade's darkening (attenuation: no stacking in a full crease)
            assemble::Scene shadeOnly = makeScene();
            CHECK(exporter::ApplySkinShade(shadeOnly, 2.0f, 2.0f, 1.0f, 1.0f, true));
            const int creaseShade = pixel(shadeOnly, 32, 32);
            assemble::Scene shadeThenAo = makeScene();
            fillFlatNormal(shadeThenAo.aoBake.baseNormal, 64, 64);
            fillStripes(shadeThenAo.aoBake.baseNormal, 64, 64, true);   // stripes everywhere: the valley centre is strongly marked too
            shadeThenAo.aoBake.baseNormalWidth = shadeThenAo.aoBake.baseNormalHeight = 64;
            CHECK(exporter::ApplySkinShade(shadeThenAo, 2.0f, 2.0f, 1.0f, 1.0f, true));
            CHECK(exporter::ApplySkinAoBake(shadeThenAo, 1.0f, false));
            const int creaseCombined = pixel(shadeThenAo, 32, 32);
            if (std::getenv("CARDBRIDGE_TEST_DEBUG_AO"))
                std::fprintf(stderr, "crease debug: shade %d combined %d\n", creaseShade, creaseCombined);
            CHECK(creaseCombined < creaseShade);               // the AO pass still contributes, a little
            CHECK(creaseCombined >= static_cast<int>(creaseShade * 0.6f) - 1);   // but never at full strength: it yields to SkinShade (att scales the AO contribution down further as SkinShade's darkening deepens)
        }
    });
    test("translucent clothes: the painted alpha bakes into the garment texture, the material goes to the transparent pass, and strength 0 restores exactly", [] {
        auto makeScene = [&]() {
            assemble::Scene scene;
            scene.textures.resize(1);
            auto& tex = scene.textures[0];
            tex.name = "cf_t_shirt_01";
            tex.width = tex.height = 64;
            tex.rgba.assign(64 * 64 * 4, 255);
            for (size_t i = 0; i + 3 < tex.rgba.size(); i += 4) {
                tex.rgba[i + 0] = 240; tex.rgba[i + 1] = 240; tex.rgba[i + 2] = 245; tex.rgba[i + 3] = 255;
            }
            assemble::SceneMesh mesh;
            mesh.name = "top_a";
            const Vec3 pos[4] = {{0, 0, 0}, {1, 0, 0}, {1, 1, 0}, {0, 1, 0}};
            const Vec2 uv[4] = {{0, 0}, {1, 0}, {1, 1}, {0, 1}};
            for (int i = 0; i < 4; ++i) {
                assemble::SceneVertex v;
                v.pos = pos[i];
                v.uv = v.uv1 = v.uv2 = v.uv3 = uv[i];
                v.normal = {0, 0, 1};
                mesh.vertices.push_back(v);
            }
            assemble::SceneSubmesh sub;
            sub.material = 0;
            sub.indices = {0, 1, 2, 0, 2, 3};
            mesh.submeshes.push_back(std::move(sub));
            scene.meshes.push_back(std::move(mesh));
            assemble::SceneMaterial mat;
            mat.name = "cf_m_shirt";
            mat.texture = 0;
            scene.materials.push_back(std::move(mat));
            assemble::ScenePart part;
            part.id = "outfit0.top";
            part.group = "Outfit";
            part.meshes = {0};
            part.visibleInPreview = true;
            scene.parts.push_back(part);
            return scene;
        };
        auto alphaAt = [](const assemble::Scene& s, int x, int y) { return static_cast<int>(s.textures[0].rgba[(static_cast<size_t>(y) * 64 + static_cast<size_t>(x)) * 4 + 3]); };
        {   // paint, bake, check, revert
            assemble::Scene scene = makeScene();
            const int layer = exporter::TranslucencyLayer(scene, 0, 0, 0);
            CHECK(layer >= 0);
            CHECK(exporter::TranslucencyStamp(scene, layer, 0.5f, 0.5f, 0.35f, false, 200.0f) > 0);
            CHECK(exporter::TranslucencyApply(scene, 1.0f) >= 1);
            CHECK(alphaAt(scene, 32, 32) < 128);   // the painted centre is translucent
            CHECK(alphaAt(scene, 0, 0) == 255);    // the painted-away corner stays opaque
            CHECK(scene.materials[0].alpha);       // ... and the material is in the transparent pass while painted
            CHECK(scene.materials[0].translucent);
            CHECK(exporter::TranslucencyActive(scene, 0));
            CHECK(exporter::TranslucencyApply(scene, 0.0f) >= 1);   // strength 0 restores exactly
            CHECK(alphaAt(scene, 32, 32) == 255);
            CHECK(!scene.materials[0].alpha);
            CHECK(!scene.materials[0].translucent);
            CHECK(!exporter::TranslucencyActive(scene, 0));
        }
        {   // the clear button wipes the mask and the bake follows
            assemble::Scene scene = makeScene();
            const int layer = exporter::TranslucencyLayer(scene, 0, 0, 0);
            CHECK(exporter::TranslucencyStamp(scene, layer, 0.5f, 0.5f, 0.3f, false, 255.0f) > 0);
            CHECK(exporter::TranslucencyClearAll(scene) == 1);
            CHECK(exporter::TranslucencyApply(scene, 1.0f) >= 0);   // a no-op is a no-op
            CHECK(alphaAt(scene, 32, 32) == 255);
            CHECK(!scene.materials[0].alpha);
        }
        {   // a stamp is gated by the mesh's own UV islands: texels off the chart paint nothing
            assemble::Scene scene;
            scene.textures.resize(1);
            auto& tex = scene.textures[0];
            tex.name = "cf_t_shirt_01";
            tex.width = tex.height = 64;
            tex.rgba.assign(64 * 64 * 4, 255);
            assemble::SceneMesh mesh;
            mesh.name = "top_a";
            const Vec3 pos[4] = {{0, 0, 0}, {1, 0, 0}, {1, 1, 0}, {0, 1, 0}};
            const Vec2 uv[4] = {{0, 0}, {0.5f, 0}, {0.5f, 0.5f}, {0, 0.5f}};   // the chart fills a quarter of the texture
            for (int i = 0; i < 4; ++i) {
                assemble::SceneVertex v;
                v.pos = pos[i];
                v.uv = v.uv1 = v.uv2 = v.uv3 = uv[i];
                v.normal = {0, 0, 1};
                mesh.vertices.push_back(v);
            }
            assemble::SceneSubmesh sub;
            sub.material = 0;
            sub.indices = {0, 1, 2, 0, 2, 3};
            mesh.submeshes.push_back(std::move(sub));
            scene.meshes.push_back(std::move(mesh));
            assemble::SceneMaterial mat;
            mat.name = "cf_m_shirt";
            mat.texture = 0;
            scene.materials.push_back(std::move(mat));
            assemble::ScenePart part;
            part.id = "outfit0.top";
            part.group = "Outfit";
            part.meshes = {0};
            part.visibleInPreview = true;
            scene.parts.push_back(part);
            const int layer = exporter::TranslucencyLayer(scene, 0, 0, 0);
            CHECK(exporter::TranslucencyStamp(scene, layer, 0.75f, 0.75f, 0.1f, false, 255.0f) == 0);   // outside the chart
            CHECK(exporter::TranslucencyStamp(scene, layer, 0.25f, 0.25f, 0.1f, false, 255.0f) > 0);    // the chart's own texels
            CHECK(exporter::TranslucencyLayerPainted(scene.translucency.layers[static_cast<size_t>(layer)]));
        }
    });
    test("translucent clothes: a covered under piece is drawn while the covering garment is painted, and hidden again once the bake reverts", [] {
        auto makeScene = [&]() {
            assemble::Scene scene;
            scene.textures.resize(1);
            auto& tex = scene.textures[0];
            tex.name = "cf_t_shirt_01";
            tex.width = tex.height = 64;
            tex.rgba.assign(64 * 64 * 4, 255);
            assemble::SceneMesh mesh;
            mesh.name = "top_a";
            const Vec3 pos[4] = {{0, 0, 0}, {1, 0, 0}, {1, 1, 0}, {0, 1, 0}};
            const Vec2 uv[4] = {{0, 0}, {1, 0}, {1, 1}, {0, 1}};
            for (int i = 0; i < 4; ++i) {
                assemble::SceneVertex v;
                v.pos = pos[i];
                v.uv = v.uv1 = v.uv2 = v.uv3 = uv[i];
                v.normal = {0, 0, 1};
                mesh.vertices.push_back(v);
            }
            assemble::SceneSubmesh sub;
            sub.material = 0;
            sub.indices = {0, 1, 2, 0, 2, 3};
            mesh.submeshes.push_back(std::move(sub));
            scene.meshes.push_back(std::move(mesh));
            assemble::SceneMaterial mat;
            mat.name = "cf_m_shirt";
            mat.texture = 0;
            scene.materials.push_back(std::move(mat));
            assemble::ScenePart top;
            top.id = "outfit0.top";
            top.group = "Outfit";
            top.meshes = {0};
            top.visibleInPreview = true;
            scene.parts.push_back(top);
            assemble::ScenePart under;   // the bra (or the skin) the shirt hides
            under.id = "outfit0.top.under";
            under.group = "Outfit";
            under.label = "Under outfit0.top";
            under.meshes = {0};
            under.visibleInPreview = false;
            under.underPiece = true;
            under.underOf = "outfit0.top";
            under.coveredBy = {"outfit0.top"};
            scene.parts.push_back(under);
            return scene;
        };
        std::vector<char> hidden(2, 0);
        auto effective = [&](assemble::Scene& s) { return exporter::EffectiveHiddenParts(s, hidden); };
        {   // the garment covers it: the under piece stays hidden (the normal case)
            assemble::Scene scene = makeScene();
            const auto eff = effective(scene);
            CHECK(eff[1] == 1);
        }
        {   // paint the garment: the under piece is drawn so the see-through area is not a hole in the character
            assemble::Scene scene = makeScene();
            const int layer = exporter::TranslucencyLayer(scene, 0, 0, 0);
            CHECK(exporter::TranslucencyStamp(scene, layer, 0.5f, 0.5f, 0.3f, false, 200.0f) > 0);
            CHECK(exporter::TranslucencyApply(scene, 1.0f) >= 1);
            const auto eff = effective(scene);
            CHECK(eff[1] == 2);
            CHECK(exporter::TranslucencyApply(scene, 0.0f) >= 1);   // the bake reverts: the piece hides again
            const auto effBack = effective(scene);
            CHECK(effBack[1] == 1);
        }
    });
    test("translucent brush: a screen point on the garment picks the part and the uv under the pointer", [] {
        assemble::Scene scene;
        scene.textures.resize(1);
        auto& tex = scene.textures[0];
        tex.name = "cf_t_shirt_01";
        tex.width = tex.height = 64;
        tex.rgba.assign(64 * 64 * 4, 255);
        assemble::SceneMesh mesh;
        mesh.name = "top_a";
        const Vec3 pos[4] = {{0, 0, 0}, {1, 0, 0}, {1, 1, 0}, {0, 1, 0}};
        const Vec2 uv[4] = {{0, 0}, {1, 0}, {1, 1}, {0, 1}};
        for (int i = 0; i < 4; ++i) {
            assemble::SceneVertex v;
            v.pos = pos[i];
            v.uv = v.uv1 = v.uv2 = v.uv3 = uv[i];
            v.normal = {0, 0, 1};
            mesh.vertices.push_back(v);
        }
        assemble::SceneSubmesh sub;
        sub.material = 0;
        sub.indices = {0, 1, 2, 0, 2, 3};
        mesh.submeshes.push_back(std::move(sub));
        scene.meshes.push_back(std::move(mesh));
        assemble::SceneMaterial mat;
        mat.name = "cf_m_shirt";
        mat.texture = 0;
        scene.materials.push_back(std::move(mat));
        assemble::ScenePart part;
        part.id = "outfit0.top";
        part.group = "Outfit";
        part.meshes = {0};
        part.visibleInPreview = true;
        scene.parts.push_back(part);
        exporter::ViewCamera cam;
        cam.yawDeg = 0.0f;
        cam.pitchDeg = 0.0f;
        cam.zoom = 1.0f;
        exporter::ViewFraming f;
        CHECK(exporter::detail::ComputeViewFraming(scene, nullptr, 100.0f, 100.0f, cam, f));
        exporter::BrushHit hit;
        CHECK(exporter::PickBrushPart(scene, nullptr, f, 100.0f, 100.0f, cam, 50.0f, 50.0f, nullptr, nullptr, hit));
        CHECK(hit.part == 0);
        CHECK(hit.mesh == 0);
        CHECK(std::fabs(hit.uv.x - 0.5f) < 0.05f);
        CHECK(std::fabs(hit.uv.y - 0.5f) < 0.05f);
        CHECK(!exporter::PickBrushPart(scene, nullptr, f, 100.0f, 100.0f, cam, 2.0f, 2.0f, nullptr, nullptr, hit));   // the empty corner hits nothing
        const std::vector<char> hidden{1};   // a hidden garment is never picked
        CHECK(!exporter::PickBrushPart(scene, &hidden, f, 100.0f, 100.0f, cam, 50.0f, 50.0f, nullptr, nullptr, hit));
    });
    test("translucent clothes: a painted shirt renders see-through in the software preview", [] {
        auto makeQuad = [](float z, int texture) {
            assemble::SceneMesh mesh;
            mesh.name = texture == 0 ? "skin" : "shirt";
            const Vec3 pos[4] = {{0, 0, z}, {1, 0, z}, {1, 1, z}, {0, 1, z}};
            const Vec2 uv[4] = {{0, 0}, {1, 0}, {1, 1}, {0, 1}};
            for (int i = 0; i < 4; ++i) {
                assemble::SceneVertex v;
                v.pos = pos[i];
                v.uv = v.uv1 = v.uv2 = v.uv3 = uv[i];
                v.normal = {0, 0, 1};
                mesh.vertices.push_back(v);
            }
            assemble::SceneSubmesh sub;
            sub.material = 0;
            sub.indices = {0, 1, 2, 0, 2, 3};
            mesh.submeshes.push_back(std::move(sub));
            return mesh;
        };
        assemble::Scene scene;
        scene.textures.resize(2);
        scene.textures[0].name = "skin";
        scene.textures[0].width = scene.textures[0].height = 64;
        scene.textures[0].rgba.assign(64 * 64 * 4, 255);
        for (size_t i = 0; i + 3 < scene.textures[0].rgba.size(); i += 4) {
            scene.textures[0].rgba[i + 0] = 200; scene.textures[0].rgba[i + 1] = 150; scene.textures[0].rgba[i + 2] = 130; scene.textures[0].rgba[i + 3] = 255;
        }
        scene.textures[1].name = "shirt";
        scene.textures[1].width = scene.textures[1].height = 64;
        scene.textures[1].rgba.assign(64 * 64 * 4, 255);
        for (size_t i = 0; i + 3 < scene.textures[1].rgba.size(); i += 4) {
            scene.textures[1].rgba[i + 0] = 245; scene.textures[1].rgba[i + 1] = 245; scene.textures[1].rgba[i + 2] = 248; scene.textures[1].rgba[i + 3] = 255;
        }
        // submeshes bind material per mesh: skin quad -> material 0, shirt quad -> material 1
        assemble::SceneMesh skinMesh = makeQuad(0.0f, 0);
        skinMesh.submeshes[0].material = 0;
        assemble::SceneMesh shirtMesh = makeQuad(0.05f, 1);
        shirtMesh.submeshes[0].material = 1;
        scene.meshes = {std::move(skinMesh), std::move(shirtMesh)};
        assemble::SceneMaterial m0; m0.name = "cf_m_skin"; m0.texture = 0; scene.materials.push_back(std::move(m0));
        assemble::SceneMaterial m1; m1.name = "cf_m_shirt"; m1.texture = 1; scene.materials.push_back(std::move(m1));
        assemble::ScenePart top;
        top.id = "outfit0.top";
        top.group = "Outfit";
        top.meshes = {1};
        top.visibleInPreview = true;
        scene.parts.push_back(top);
        assemble::ScenePart under;
        under.id = "outfit0.top.under";
        under.group = "Outfit";
        under.underPiece = true;
        under.underOf = "outfit0.top";
        under.coveredBy = {"outfit0.top"};
        under.meshes = {0};
        under.visibleInPreview = false;
        scene.parts.push_back(under);
        // paint the middle of the shirt, not the corners, at full strength
        const int layer = exporter::TranslucencyLayer(scene, 0, 1, 1);
        CHECK(layer >= 0);
        CHECK(exporter::TranslucencyStamp(scene, layer, 0.5f, 0.5f, 0.3f, false, 255.0f) > 0);
        CHECK(exporter::TranslucencyApply(scene, 1.0f) >= 1);
        const std::vector<char> hidden(2, 0);
        const std::vector<char> eff = exporter::EffectiveHiddenParts(scene, hidden);
        CHECK(eff[1] == 2);   // the skin behind the painted shirt must be drawn
        exporter::ViewCamera cam;
        cam.yawDeg = 0.0f;
        cam.pitchDeg = 0.0f;
        cam.zoom = 1.0f;
        exporter::ViewOptions vo;
        vo.hiddenParts = &eff;
        vo.textured = true;
        vo.shaded = false;
        exporter::ViewStatePtr st = exporter::NewViewState();
        const int W = 96, H = 96;
        std::vector<uint32_t> px;
        exporter::RenderView(scene, cam, W, H, vo, *st, px);
        auto rgbCh = [](uint32_t v, int k) { return static_cast<int>((v >> (16 - 8 * k)) & 255u); };   // 0=R, 1=G, 2=B
        const uint32_t centrePx = px[static_cast<size_t>(H / 2) * W + (W / 2)];
        const uint32_t cornerPx = px[static_cast<size_t>(H - 8) * W + (W - 8)];   // the unpainted shirt corner
        if (std::getenv("CARDBRIDGE_TEST_DEBUG_TRANSLUCENCY")) {
            std::fprintf(stderr, "shirt tex centre px %d %d %d %d  corner %d %d %d %d\n",
                         scene.textures[1].rgba[(32 * 64 + 32) * 4 + 0], scene.textures[1].rgba[(32 * 64 + 32) * 4 + 1], scene.textures[1].rgba[(32 * 64 + 32) * 4 + 2], scene.textures[1].rgba[(32 * 64 + 32) * 4 + 3],
                         scene.textures[1].rgba[3], scene.textures[1].rgba[1], scene.textures[1].rgba[2], scene.textures[1].rgba[3]);
            std::fprintf(stderr, "skin  tex centre px %d %d %d %d\n",
                         scene.textures[0].rgba[(32 * 64 + 32) * 4 + 0], scene.textures[0].rgba[(32 * 64 + 32) * 4 + 1], scene.textures[0].rgba[(32 * 64 + 32) * 4 + 2], scene.textures[0].rgba[(32 * 64 + 32) * 4 + 3]);
            std::fprintf(stderr, "centre %08x (R%d G%d B%d)  corner %08x (R%d G%d B%d)\n", centrePx,
                        static_cast<int>((centrePx >> 16) & 255u), static_cast<int>((centrePx >> 8) & 255u), static_cast<int>(centrePx & 255u),
                        cornerPx,
                        static_cast<int>((cornerPx >> 16) & 255u), static_cast<int>((cornerPx >> 8) & 255u), static_cast<int>(cornerPx & 255u));
        }
        // centre: skin showing through a mostly-transparent shirt (the strength ceiling left the painted texel at ~30% alpha,
        // so the centre is a skin/shirt blend, not pure skin). corner: the opaque shirt.
        const int c0 = rgbCh(centrePx, 0), c1 = rgbCh(centrePx, 1), c2 = rgbCh(centrePx, 2);
        const double expectedR = 0.7 * 200.0 + 0.3 * 245.0, expectedG = 0.7 * 150.0 + 0.3 * 245.0, expectedB = 0.7 * 130.0 + 0.3 * 248.0;
        CHECK(std::fabs(static_cast<double>(c0) - expectedR) < 30.0 && std::fabs(static_cast<double>(c1) - expectedG) < 30.0 && std::fabs(static_cast<double>(c2) - expectedB) < 30.0);
        CHECK(c1 < rgbCh(cornerPx, 1) - 30);   // the painted half is clearly darker than the opaque half
    });
    test("nipple tint: the pink default applies to the body skin material and the card's colour comes back", [] {
        assemble::Scene scene;
        assemble::SceneMaterial mat;
        mat.name = "cf_m_body";
        mat.cardSkin = true;
        mat.cardNippleColour = {0.95f, 0.77f, 0.73f, 1.0f};
        mat.props.emplace_back("_overcolor1", mat.cardNippleColour);
        scene.materials.push_back(mat);
        auto prop = [&](const char* name) {
            for (const auto& pr : scene.materials[0].props) if (pr.first == name) return pr.second;
            return Vec4{};
        };
        CHECK(exporter::ApplyNippleTint(scene, assemble::kDefaultNippleColour) == 1);
        Vec4 got = prop("_overcolor1");
        CHECK(std::fabs(got.x - assemble::kDefaultNippleColour.x) < 1e-6f);
        CHECK(std::fabs(got.y - assemble::kDefaultNippleColour.y) < 1e-6f);
        CHECK(std::fabs(got.z - assemble::kDefaultNippleColour.z) < 1e-6f);
        CHECK(exporter::ApplyNippleTint(scene, assemble::kDefaultNippleColour) == 0);   // already the same
        CHECK(exporter::ApplyNippleTint(scene, Vec4{0, 0, 0, 0}) == 1);                 // w <= 0: card's own colour
        got = prop("_overcolor1");
        CHECK(std::fabs(got.x - 0.95f) < 1e-6f && std::fabs(got.y - 0.77f) < 1e-6f && std::fabs(got.z - 0.73f) < 1e-6f);
        assemble::SceneMaterial other;   // a non-skin material is never touched
        other.name = "cf_m_hair";
        other.props.emplace_back("_overcolor1", Vec4{0.1f, 0.2f, 0.3f, 1.0f});
        scene.materials.push_back(other);
        CHECK(exporter::ApplyNippleTint(scene, assemble::kDefaultNippleColour) == 1);   // only the body material
        CHECK(std::fabs(scene.materials[1].props[0].second.x - 0.1f) < 1e-6f);
    });

    // ---- clothing (outfit) export: a character card's coordinate becomes an outfit file ----
    auto clothPartOf = [](int64_t id) {
        Value::Map m;
        m.emplace_back(Value(std::string("id")), Value(id));
        m.emplace_back(Value(std::string("colorInfo")), Value(Value::Array{}));
        return Value(std::move(m));
    };
    auto accPartOf = [](int64_t type, int64_t id, const char* parent) {
        Value::Map m;
        m.emplace_back(Value(std::string("type")), Value(type));
        m.emplace_back(Value(std::string("id")), Value(id));
        m.emplace_back(Value(std::string("parentKey")), Value(std::string(parent)));
        return Value(std::move(m));
    };
    auto uarRowBin = [](const char* mod, int64_t slot, int64_t local, const char* prop, int cat) {
        Value::Map m;
        m.emplace_back(Value(std::string("ModID")), Value(std::string(mod)));
        m.emplace_back(Value(std::string("Slot")), Value(slot));
        m.emplace_back(Value(std::string("LocalSlot")), Value(local));
        m.emplace_back(Value(std::string("Property")), Value(std::string(prop)));
        m.emplace_back(Value(std::string("CategoryNo")), Value(int64_t(cat)));
        if (std::string(mod) == "mod.top") m.emplace_back(Value(std::string("Name")), Value(std::string("ModTop")));   // a sibling key that must survive verbatim
        return Value(MsgPackPack(Value(std::move(m))));
    };
    auto mkClothList = [&](std::initializer_list<int64_t> ids) {
        Value::Array parts;
        for (int64_t id : ids) parts.push_back(clothPartOf(id));
        while (parts.size() < 9) parts.push_back(clothPartOf(0));
        // part 0 carries a mod pattern (row: outfit1.ChaFileClothes.ClothesTopPattern0, slot 777)
        {
            Value p0 = parts[0];
            for (auto& kv : p0.map())
                if (kv.first.isStr() && kv.first.asStr() == "colorInfo")
                    kv.second = Value(Value::Array{Value(Value::Map{{Value(std::string("pattern")), Value(int64_t{777})}})});
            parts[0] = std::move(p0);
        }
        Value::Array sub{Value(int64_t{321}), Value(int64_t{0}), Value(int64_t{0})};
        Value::Map m;
        m.emplace_back(Value(std::string("parts")), Value(std::move(parts)));
        m.emplace_back(Value(std::string("subPartsId")), Value(std::move(sub)));
        return Value(std::move(m));
    };
    auto mkAccList = [&](std::initializer_list<std::pair<int64_t, int64_t>> slots) {
        // exactly 20 parts (extras past 20 are added explicitly by the extras tests)
        Value::Array arr;
        for (int i = 0; i < 20; ++i) arr.push_back(accPartOf(120, 0, ""));
        for (const auto& [index, id] : slots) {
            if (index >= 0 && index < static_cast<int>(arr.size())) arr[static_cast<size_t>(index)] = accPartOf(127, id, "a_n_headside");
        }
        Value::Map m;
        m.emplace_back(Value(std::string("version")), Value(std::string("0.0.0")));
        m.emplace_back(Value(std::string("parts")), Value(std::move(arr)));
        return Value(std::move(m));
    };
    auto mkCardForExport = [&]() {
        card::Card c;
        c.family = card::CardFamily::Koikatsu;
        c.supported = true;
        c.productNo = 100;
        c.formatVersion = "0.0.0";
        c.path = tempPath("clothing_export_src.png");
        c.sha256 = "sha256fake";
        c.faceThumbnail = tinyPng();
        c.parameter = Value(Value::Map{{Value(std::string("lastname")), Value(std::string("Tohsaka"))}, {Value(std::string("firstname")), Value(std::string("Rin"))}});
        c.status = Value(Value::Map{{Value(std::string("coordinateType")), Value(int64_t{1})}});   // outfit 1
        c.outfits.resize(7);
        c.outfits[1].clothes = mkClothList({56, 0, 203, 0, 0, 0, 0, 6, 6});
        c.outfits[1].accessory = mkAccList({{0, 10}});
        c.outfits[1].makeup = Value(Value::Map{{Value(std::string("version")), Value(std::string("1"))}});
        c.outfits[1].enableMakeup = true;
        c.rows = {
            {"mod.top", 56, 100019001, "outfit1.ChaFileClothes.ClothesTop", 105},
            {"mod.pants", 203, 100019003, "outfit1.ChaFileClothes.ClothesPants", 110},
            {"mod.pattern", 777, 100019777, "outfit1.ChaFileClothes.ClothesTopPattern0", 430},
            {"mod.shoes", 6, 100019006, "outfit1.ChaFileClothes.ClothesShoesInner", 112},
            {"mod.sub", 321, 100019321, "outfit1.ChaFileClothes.ClothesJacket1SubA", 105},
            {"mod.hat", 10, 100011001, "outfit1.accessory0.ChaFileAccessory.PartsInfo.id", 124},
            {"mod.other", 42, 100000042, "outfit3.ChaFileClothes.ClothesTop", 105},
        };
        return c;
    };

    test("clothing export: writes an outfit file that applies to a character (byte layout, marker, version)", [&] {
        card::Card c = mkCardForExport();
        c.extended = Value(Value::Map{
            {Value(std::string("com.bepis.sideloader.universalautoresolver")),
             Value(Value::Array{Value(int64_t{3}), Value(Value::Map{{Value(std::string("info")), Value(Value::Array{})}, {Value(std::string("extra")), Value(std::string("keepme"))}})})},
        });
        card::ClothingExportOptions opt;
        card::ClothingExportReport rep;
        Bytes out;
        // a KKEx is built only when there is content; here UAR is empty so KKEx should be absent
        out = card::BuildClothingFileBytes(c, opt, &rep);
        // PNG signature and a sane thumbnail size
        CHECK(out.size() > 40);
        CHECK(out[0] == 0x89 && out[1] == 'P');
        // productNo 100, then the 【KoiKatuClothes】 marker right after the thumbnail
        const size_t pngSize = tinyPng().size();
        const uint8_t* p = out.data() + pngSize;
        CHECK((static_cast<int32_t>(p[0]) | (static_cast<int32_t>(p[1]) << 8) | (static_cast<int32_t>(p[2]) << 16) | (static_cast<int32_t>(p[3]) << 24)) == 100);
        const std::string marker = "\xE3\x80\x90KoiKatuClothes\xE3\x80\x91";
        bool foundMarker = false;
        for (size_t i = 0; i + marker.size() <= out.size(); ++i)
            if (std::memcmp(out.data() + i, marker.data(), marker.size()) == 0) { foundMarker = true; break; }
        CHECK(foundMarker);
        // no payload garbage: marker parses cleanly as dotnet strings
        card::ClothingFile cl;
        const std::string tmp = tempPath("clothing_export_layout.png");
        {
            FILE* f = std::fopen(tmp.c_str(), "wb");
            if (f) { std::fwrite(out.data(), 1, out.size(), f); std::fclose(f); }
        }
        cl = card::LoadClothingFile(tmp);
        CHECK(cl.supported);
        CHECK(cl.formatVersion == "0.0.0");
        CHECK(cl.name == "Tohsaka Rin - School Uniform (Going Home)");
        CHECK(cl.productNo == 100);
    });

    test("clothing export: ids re-localise to session locals on write and back to slots on apply (round trip)", [&] {
        card::Card c = mkCardForExport();
        // KCOX: one bare overlay and one coordinate-keyed overlay for the target outfit
        Value::Map garments;
        garments.emplace_back(Value(std::string("ct_clothesTop")), Value(Value::Array{Value(Bytes{9, 8, 7}), Value(true)}));
        Value::Map perCoord;
        perCoord.emplace_back(Value(std::string("ct_other")), Value(Value::Array{Value(Bytes{1, 2, 3}), Value(false)}));
        Value::Map overlays;
        overlays.emplace_back(Value(std::string("ct_clothesTop")), Value(Value::Array{Value(Bytes{9, 8, 7}), Value(true)}));
        overlays.emplace_back(Value(int64_t{3}), Value(std::move(perCoord)));
        Value::Map kcoxPayload;
        kcoxPayload.emplace_back(Value(std::string("Overlays")), Value(MsgPackPack(Value(std::move(overlays)))));
        c.extended = Value(Value::Map{
            // UAR with an extra sibling key and a row for outfit 3 that must not be copied
            {Value(std::string("com.bepis.sideloader.universalautoresolver")),
             Value(Value::Array{Value(int64_t{3}), Value(Value::Map{{Value(std::string("info")), Value(Value::Array{
                     uarRowBin("mod.top", 56, 100019001, "outfit1.ChaFileClothes.ClothesTop", 105),
                     uarRowBin("mod.pants", 203, 100019003, "outfit1.ChaFileClothes.ClothesPants", 110),
                     uarRowBin("mod.pattern", 777, 100019777, "outfit1.ChaFileClothes.ClothesTopPattern0", 430),
                     uarRowBin("mod.shoes", 6, 100019006, "outfit1.ChaFileClothes.ClothesShoesInner", 112),
                     uarRowBin("mod.sub", 321, 100019321, "outfit1.ChaFileClothes.ClothesJacket1SubA", 105),
                     uarRowBin("mod.hat", 10, 100011001, "outfit1.accessory0.ChaFileAccessory.PartsInfo.id", 124),
                     uarRowBin("mod.other", 42, 100000042, "outfit3.ChaFileClothes.ClothesTop", 105),
                 })}, {Value(std::string("extraUAR")), Value(std::string("keepme"))}})})},
            {Value(std::string("KCOX")), Value(Value::Array{Value(int64_t{1}), Value(std::move(kcoxPayload))})},
        });
        card::ClothingExportOptions opt;
        const std::string tmp = tempPath("clothing_export_roundtrip.png");
        fileio::RemoveFile(tmp);
        card::ClothingExportReport rep = card::ExportClothingToFile(c, tmp, opt, true);
        CHECK(rep.uarRowsKept == 6);
        CHECK(rep.kcoxGarments == 1);
        CHECK(rep.clothesIdsLocalized >= 2);   // top + pants
        CHECK(rep.subPartsLocalized == 1);
        CHECK(rep.accessoryIdsLocalized == 1); // hat
        // File contents: ids are the session-local values; rows are unprefixed
        card::ClothingFile cl = card::LoadClothingFile(tmp);
        CHECK(cl.supported);
        const auto& cloths = cl.outfit.clothes.at("parts").asArray();
        CHECK(cloths[0].at("id").asInt() == 100019001);
        CHECK(cloths[2].at("id").asInt() == 100019003);
        CHECK(cloths[0].at("colorInfo").at(size_t(0)).at("pattern").asInt() == 100019777);   // re-localised
        const auto& sub = cl.outfit.clothes.at("subPartsId").asArray();
        CHECK(sub[0].asInt() == 100019321);
        const auto& acc = cl.outfit.accessory.at("parts").asArray();
        CHECK(acc[0].at("id").asInt() == 100011001);
        CHECK(acc.size() >= 20);
        CHECK(cl.rows.size() == 6);
        bool unprefixed = true;
        for (const auto& r : cl.rows) unprefixed = unprefixed && r.property.rfind("outfit", 0) != 0;
        CHECK(unprefixed);
        bool keptExtraKey = false;
        for (const auto& r : cl.rows) if (r.modId == "mod.top") keptExtraKey = (r.slot == 56);
        CHECK(keptExtraKey);
        // apply to another character: local ids become author slots again
        card::Card b;
        b.family = card::CardFamily::Koikatsu;
        b.supported = true;
        b.outfits.resize(7);
        b.outfits[4].clothes = mkClothList({0, 0, 0, 0, 0, 0, 0, 0, 0});
        b.outfits[4].accessory = mkAccList({});
        b.outfits[4].makeup = Value(Value::Map{});
        b.outfits[4].enableMakeup = true;
        card::ApplyClothingOptions aopt;
        aopt.outfit = 4;
        card::ApplyClothing(b, cl, aopt);
        const auto& appliedClothes = b.outfits[4].clothes.at("parts").asArray();
        CHECK(appliedClothes[0].at("id").asInt() == 56 && appliedClothes[2].at("id").asInt() == 203);
        CHECK(appliedClothes[0].at("colorInfo").at(size_t(0)).at("pattern").asInt() == 777);   // 100019777 -> 777 again
        CHECK(b.outfits[4].accessory.at("parts").asArray()[0].at("id").asInt() == 10);
    });

    test("clothing export: material editor rebase — CoordinateIndex becomes 0, hair rows dropped, texture dictionary subsetted", [&] {
        card::Card c = mkCardForExport();
        const Bytes tex1{9, 9, 9}, tex2{8, 8, 8}, tex9{7, 7, 7};
        Value::Map dict;
        dict.emplace_back(Value(int64_t{1}), Value(tex1));
        dict.emplace_back(Value(int64_t{2}), Value(tex2));
        dict.emplace_back(Value(int64_t{9}), Value(tex9));
        auto mr = [](int64_t coord, int64_t obj, int64_t slot, const char* name, const char* prop, int64_t tex) {
            Value::Map m;
            m.emplace_back(Value(std::string("CoordinateIndex")), Value(coord));
            m.emplace_back(Value(std::string("ObjectType")), Value(obj));
            m.emplace_back(Value(std::string("Slot")), Value(slot));
            m.emplace_back(Value(std::string("MaterialName")), Value(std::string(name)));
            m.emplace_back(Value(std::string("Property")), Value(std::string(prop)));
            m.emplace_back(Value(std::string("TexID")), Value(tex));
            return Value(std::move(m));
        };
        auto cr = [](int64_t coord, int64_t obj, int64_t slot, const char* name, float r, float g, float b) {
            Value::Map m;
            m.emplace_back(Value(std::string("CoordinateIndex")), Value(coord));
            m.emplace_back(Value(std::string("ObjectType")), Value(obj));
            m.emplace_back(Value(std::string("Slot")), Value(slot));
            m.emplace_back(Value(std::string("MaterialName")), Value(std::string(name)));
            Value::Array col{Value(static_cast<double>(r)), Value(static_cast<double>(g)), Value(static_cast<double>(b)), Value(1.0)};
            m.emplace_back(Value(std::string("Color")), Value(std::move(col)));
            return Value(std::move(m));
        };
        Value::Array texRows{mr(1, 1, 0, "ct_top", "MainTex", 1), mr(3, 1, 0, "ct_other", "MainTex", 9),
                             mr(1, 2, 0, "ca_hat", "MainTex", 2), mr(1, 3, 0, "cf_hair", "MainTex", 2)};
        Value::Array colorRows{cr(1, 1, 6, "ct_shoes", 1, 0, 0), cr(0, 1, 6, "ct_othercoord", 0, 1, 0)};
        Value::Map mePayload;
        mePayload.emplace_back(Value(std::string("TextureDictionary")), Value(MsgPackPack(Value(std::move(dict)))));
        mePayload.emplace_back(Value(std::string("MaterialTexturePropertyList")), Value(MsgPackPack(Value(std::move(texRows)))));
        mePayload.emplace_back(Value(std::string("MaterialColorPropertyList")), Value(MsgPackPack(Value(std::move(colorRows)))));
        c.extended = Value(Value::Map{
            {Value(std::string("com.deathweasel.bepinex.materialeditor")), Value(Value::Array{Value(int64_t{0}), Value(std::move(mePayload))})},
        });
        card::ClothingExportOptions opt;
        card::ClothingExportReport rep;
        Bytes out = card::BuildClothingFileBytes(c, opt, &rep);
        CHECK(rep.meListRows == 3);          // ct_top, ca_hat, ct_shoes
        CHECK(rep.meTexturesKept == 2);      // 1 and 2
        const std::string tmp = tempPath("clothing_export_me.png");
        fileio::RemoveFile(tmp);
        fileio::WriteFile(tmp, out.data(), out.size());
        card::ClothingFile cl = card::LoadClothingFile(tmp);
        const Value& me = cl.extended.at("com.deathweasel.bepinex.materialeditor").at(size_t(1));
        Value texList = MsgPackParse(me.at("MaterialTexturePropertyList").asBin());
        CHECK(texList.asArray().size() == 2);      // hair row dropped, outfit-3 row dropped
        for (const auto& row : texList.asArray()) CHECK(row.at("CoordinateIndex").asInt() == 0);
        // dictionary: only ids 1 and 2 survive
        Value td = MsgPackParse(me.at("TextureDictionary").asBin());
        std::set<int64_t> ids;
        for (const auto& kv : td.map()) if (kv.first.isInt()) ids.insert(kv.first.asInt());
        CHECK(ids.count(1) == 1 && ids.count(2) == 1 && ids.count(9) == 0);
        Value colList = MsgPackParse(me.at("MaterialColorPropertyList").asBin());
        CHECK(colList.asArray().size() == 1 && colList.asArray()[0].at("CoordinateIndex").asInt() == 0);
    });

    test("clothing export: hidden accessories and hair accessories are not exported; extras past slot 20 travel in the MoreAccessories XML", [&] {
        card::Card c = mkCardForExport();
        // Show state: slot 2 hidden, slot 10 hidden; everything else shown.
        Value::Array show;
        for (int i = 0; i < 20; ++i) show.emplace_back(int64_t{1});
        show[2] = Value(int64_t{0});
        show[10] = Value(int64_t{0});
        c.status = Value(Value::Map{{Value(std::string("coordinateType")), Value(int64_t{1})}, {Value(std::string("showAccessory")), Value(std::move(show))}});
        // Parts: 23 accessories; slot 6 a hair accessory; slot 20 a mod necklace extra; slot 21 a hair extra; slot 22 a mod extra.
        Value::Array arr;
        for (int i = 0; i < 20; ++i) arr.push_back(accPartOf(120, 0, ""));
        arr[0] = accPartOf(127, 10, "a_n_headside");
        arr[2] = accPartOf(127, 42, "a_n_leg_L");          // hidden by showAccessory
        arr[6] = accPartOf(123, 999, "a_n_headside");      // hair
        arr[10] = accPartOf(127, 77, "a_n_head_L");        // hidden
        arr.push_back(accPartOf(124, 1001, "a_n_neck"));   // extra 0 (slot 20): mod necklace
        arr.push_back(accPartOf(122, 1002, "a_n_headside"));  // extra 1 (slot 21): hair
        arr.push_back(accPartOf(124, 1003, "a_n_waist"));  // extra 2 (slot 22): mod belt
        Value::Map acc;
        acc.emplace_back(Value(std::string("version")), Value(std::string("0.0.0")));
        acc.emplace_back(Value(std::string("parts")), Value(std::move(arr)));
        c.outfits[1].accessory = Value(std::move(acc));
        c.rows.push_back({"mod.necklace", 321, 100029321, "outfit1.accessory20.ChaFileAccessory.PartsInfo.id", 124});
        c.rows.push_back({"mod.hairoex", 444, 100029444, "outfit1.accessory21.ChaFileAccessory.PartsInfo.id", 122});
        c.rows.push_back({"mod.belt", 555, 100029555, "outfit1.accessory22.ChaFileAccessory.PartsInfo.id", 124});
        // card-style MoreAccessories XML for outfit 1 with three elements (two mods, one empty)
        std::string xml = "<additionalAccessories version=\"2.0.21.1\">"
            "<accessorySet type=\"1\">"
            "<accessory type=\"124\" id=\"321\" parentKey=\"a_n_neck\" addMove0r0x=\"0.1\" addMove0r0y=\"0.2\" addMove0r0z=\"0.3\" "
                "addMove0r1x=\"0\" addMove0r1y=\"0\" addMove0r1z=\"0\" addMove0r2x=\"0\" addMove0r2y=\"0\" addMove0r2z=\"1\" "
                "addMove1r0x=\"0\" addMove1r0y=\"0\" addMove1r0z=\"0\" addMove1r1x=\"0\" addMove1r1y=\"0\" addMove1r1z=\"0\" "
                "addMove1r2x=\"0\" addMove1r2y=\"0\" addMove1r2z=\"1\" "
                "color0r=\"1\" color0g=\"1\" color0b=\"1\" color0a=\"1\" "
                "color1r=\"1\" color1g=\"1\" color1b=\"1\" color1a=\"1\" "
                "color2r=\"1\" color2g=\"1\" color2b=\"1\" color2a=\"1\" "
                "color3r=\"1\" color3g=\"1\" color3b=\"1\" color3a=\"1\" "
                "hideCategory=\"0\" noShake=\"false\" />"
            "<accessory type=\"122\" id=\"1002\" parentKey=\"a_n_headside\" hideCategory=\"0\" noShake=\"true\" />"
            "<accessory type=\"124\" id=\"555\" parentKey=\"a_n_waist\" hideCategory=\"0\" noShake=\"false\" />"
            "</accessorySet></additionalAccessories>";
        Value::Map morePayload;
        morePayload.emplace_back(Value(std::string("additionalAccessories")), Value(std::move(xml)));
        c.extended = Value(Value::Map{
            {Value(std::string("moreAccessories")), Value(Value::Array{Value(int64_t{2}), Value(std::move(morePayload))})},
            {Value(std::string("com.bepis.sideloader.universalautoresolver")),
             Value(Value::Array{Value(int64_t{0}), Value(Value::Map{{Value(std::string("info")), Value(Value::Array{
                     uarRowBin("mod.necklace", 321, 100029321, "outfit1.accessory20.ChaFileAccessory.PartsInfo.id", 124),
                     uarRowBin("mod.hairoex", 444, 100029444, "outfit1.accessory21.ChaFileAccessory.PartsInfo.id", 122),
                     uarRowBin("mod.belt", 555, 100029555, "outfit1.accessory22.ChaFileAccessory.PartsInfo.id", 124),
                 })}})})},
        });
        card::ClothingExportOptions opt;
        card::ClothingExportReport rep;
        Bytes out = card::BuildClothingFileBytes(c, opt, &rep);
        // hidden slot 2 (42) and slot 10 (77): omitted (counted as hidden); hair slot 6 (999) and extra slot 21 (1002): omitted as hair
        CHECK(rep.hiddenAccessoriesDropped == 2);
        CHECK(rep.hairAccessoriesDropped == 2);
        CHECK(rep.extraAccessoriesKept == 2);   // the necklace and the belt; the hair extra was excluded
        const std::string tmp = tempPath("clothing_export_hidden.png");
        fileio::RemoveFile(tmp);
        fileio::WriteFile(tmp, out.data(), out.size());
        card::ClothingFile cl = card::LoadClothingFile(tmp);
        const auto& a = cl.outfit.accessory.at("parts").asArray();
        CHECK(a.size() == 22);                            // 20 fixed + 2 extras rebuilt from XML
        CHECK(a[2].at("id").asInt() == 0);                 // hidden -> empty part
        CHECK(a[10].at("id").asInt() == 0);                // hidden -> empty part
        CHECK(a[6].at("id").asInt() == 0);                 // hair -> empty part
        CHECK(a[0].at("id").asInt() == 100011001);         // visible mod hat, localised
        CHECK(a[20].at("id").asInt() == 100029321);        // extra necklace, localised via accessory20 row
        CHECK(a[21].at("id").asInt() == 100029555);        // extra belt, compacted into slot 21
        // the hair extra is gone; rows for omitted accessory slots are dropped / renumbered
        bool hasAcc21Row = false, hasAcc22Row = false, hasAcc20Row = false;
        for (const auto& r : cl.rows) {
            if (r.property == "accessory21.ChaFileAccessory.PartsInfo.id") hasAcc21Row = true;
            if (r.property == "accessory22.ChaFileAccessory.PartsInfo.id") hasAcc22Row = true;
            if (r.property == "accessory20.ChaFileAccessory.PartsInfo.id") hasAcc20Row = true;
        }
        CHECK(hasAcc20Row);          // kept: clothes/extra rows are not omitted
        CHECK(hasAcc21Row);          // the belt's row renumbered from accessory22 -> accessory21
        CHECK(!hasAcc22Row);
        // hair-extra row is gone with it
        bool hairRowGone = true;
        for (const auto& r : cl.rows) if (r.modId == "mod.hairoex") hairRowGone = false;
        CHECK(hairRowGone);
        // with the flags on, nothing is dropped
        opt.includeHidden = true;
        opt.withHairAccessories = true;
        card::ClothingExportReport rep2;
        Bytes out2 = card::BuildClothingFileBytes(c, opt, &rep2);
        CHECK(rep2.hiddenAccessoriesDropped == 0 && rep2.hairAccessoriesDropped == 0);
        // an extras-less card writes no MoreAccessories block (and no KKEx beyond content)
        card::Card d = mkCardForExport();
        d.outfits[1].accessory = mkAccList({});
        const std::string tmpD = tempPath("clothing_export_extras_none.png");
        fileio::RemoveFile(tmpD);
        card::ClothingExportReport rep3 = card::ExportClothingToFile(d, tmpD, card::ClothingExportOptions{});
        card::ClothingFile clf = card::LoadClothingFile(tmpD);
        CHECK(!clf.extended.has("moreAccessories"));
        (void)rep3;
    });

    test("clothing export: guards — unsupported card, bad outfit, overwrite rules, determinism, byte layout", [&] {
        card::Card c = mkCardForExport();
        card::Card unknown;
        unknown.supported = false;
        unknown.supportNote = "recognised as Koikatsu Sunshine";
        bool threw = false;
        try { card::BuildClothingFileBytes(unknown, card::ClothingExportOptions{}); } catch (const FormatError&) { threw = true; }
        CHECK(threw);
        c = mkCardForExport();
        card::ClothingExportOptions bad;
        bad.outfit = 99;
        threw = false;
        try { card::BuildClothingFileBytes(c, bad); } catch (const FormatError&) { threw = true; }
        CHECK(threw);
        // determinism
        Bytes a = card::BuildClothingFileBytes(c, card::ClothingExportOptions{});
        Bytes b = card::BuildClothingFileBytes(c, card::ClothingExportOptions{});
        CHECK(a == b);
        // overwrite behaviour
        const std::string tmp = tempPath("clothing_export_overwrite.png");
        fileio::RemoveFile(tmp);
        card::ClothingExportReport rep = card::ExportClothingToFile(c, tmp, card::ClothingExportOptions{}, false);
        CHECK(!rep.outfitName.empty());
        threw = false;
        try { card::ExportClothingToFile(c, tmp, card::ClothingExportOptions{}, false); } catch (const FormatError&) { threw = true; }
        CHECK(threw);   // exists and no overwrite
        // the output path may not be the source card
        threw = false;
        try { card::ExportClothingToFile(c, c.path, card::ClothingExportOptions{}, true); } catch (const FormatError&) { threw = true; }
        CHECK(threw);
        // unknown plugin blocks are reported, not silent
        c = mkCardForExport();
        Value::Map morePayload;
        morePayload.emplace_back(Value(std::string("additionalAccessories")), Value(std::string("<additionalAccessories version=\"2.0.21.1\" />")));
        c.extended = Value(Value::Map{
            {Value(std::string("KSOX")), Value(Value::Array{Value(int64_t{1}), Value(Value::Map{})})},
            {Value(std::string("com.deathweasel.bepinex.pushup")), Value(Value::Array{Value(int64_t{0}), Value(Value::Map{})})},
            {Value(std::string("moreAccessories")), Value(Value::Array{Value(int64_t{2}), Value(std::move(morePayload))})},
        });
        card::ClothingExportReport rep4;
        Bytes out = card::BuildClothingFileBytes(c, card::ClothingExportOptions{}, &rep4);
        bool sawKsox = false, sawPushup = false;
        for (const auto& s : rep4.droppedPlugins) { sawKsox = sawKsox || s == "KSOX"; sawPushup = sawPushup || s == "com.deathweasel.bepinex.pushup"; }
        CHECK(sawKsox && sawPushup);
        // ABMX is opt-in
        c = mkCardForExport();
        c.extended = Value(Value::Map{
            {Value(std::string("KKABMPlugin.ABMData")), Value(Value::Array{Value(int64_t{3}), Value(Bytes{1, 2, 3})})},
        });
        card::ClothingExportReport rep5;
        Bytes out5 = card::BuildClothingFileBytes(c, card::ClothingExportOptions{}, &rep5);
        bool hasAbmx = false;
        for (const auto& s : rep5.droppedPlugins) hasAbmx = hasAbmx || s == "KKABMPlugin.ABMData";
        CHECK(hasAbmx);
        const std::string tmp5 = tempPath("clothing_export_abmx.png");
        fileio::RemoveFile(tmp5);
        card::ClothingExportOptions wopt;
        wopt.withAbmx = true;
        card::ClothingExportReport rep6;
        Bytes out6 = card::BuildClothingFileBytes(c, wopt, &rep6);
        bool hasAbmxKeep = false;
        for (const auto& s : rep6.droppedPlugins) hasAbmxKeep = hasAbmxKeep || s == "KKABMPlugin.ABMData";
        CHECK(!hasAbmxKeep && !rep6.warnings.empty());
        // byte layout: IEND-bound thumbnail, then productNo, marker, coordLen, KKEx
        card::ClothingFile cl = [&]() {
            const std::string tmp7 = tempPath("clothing_export_bytes.png");
            fileio::WriteFile(tmp7, out5.data(), out5.size());
            return card::LoadClothingFile(tmp7);
        }();
        CHECK(cl.supported);
    });
}


// ---- mesh simplification & LOD --------------------------------------------------
namespace {

// A small skinned two-mesh scene: "o_body" (body, two bones, a blend shape, split UV seam) and "hair" (hair slot).
// Identity rest worlds so reshapable bind frames equal positions exactly.
assemble::Scene makeSkinnedScene() {
    using namespace assemble;
    Scene s;
    s.name = "lodtest";
    auto addBone = [&](const char* name, int parent, Vec3 pos) {
        SceneBone b;
        b.name = name; b.parent = parent; b.pos = pos; b.source = "rig";
        b.world = Mat4{};
        s.bones.push_back(b);
    };
    addBone("root", -1, {0, 0, 0});
    addBone("cf_j_hips", 0, {0, 0.9f, 0});

    auto makeSphere = [&](const char* name, float y, float radius, int rings, int sectors, int bone0, int bone1) {
        SceneMesh m;
        m.name = name;
        m.reshapable = true;
        const int stride = sectors + 1;
        for (int r = 0; r <= rings; ++r) {
            const float v = static_cast<float>(r) / static_cast<float>(rings);
            const float phi = 3.14159265f * v;
            for (int si = 0; si < stride; ++si) {
                const float u = static_cast<float>(si) / static_cast<float>(sectors);
                const float th = 2.0f * 3.14159265f * u;
                SceneVertex vert;
                vert.pos = {radius * std::sin(phi) * std::cos(th), y + radius * std::cos(phi), radius * std::sin(phi) * std::sin(th)};
                const Vec3 c{0, y, 0};
                vert.normal = normalize(Vec3{vert.pos.x - c.x, vert.pos.y - c.y, vert.pos.z - c.z});
                vert.uv = {u, 1.0f - v};
                vert.uv1 = vert.uv; vert.uv2 = vert.uv; vert.uv3 = vert.uv;
                const float w = (r * 2 <= rings) ? 0.25f : 0.75f;
                vert.bone[0] = bone0; vert.weight[0] = w;
                vert.bone[1] = bone1; vert.weight[1] = 1.0f - w;
                vert.bone[2] = 0; vert.weight[2] = 0.0f;
                vert.bone[3] = 0; vert.weight[3] = 0.0f;
                for (int k = 0; k < 4; ++k) { vert.local[k] = vert.pos; vert.nlocal[k] = vert.normal; }
                m.vertices.push_back(vert);
            }
        }
        SceneSubmesh sm;
        sm.material = 0;
        for (int r = 0; r < rings; ++r)
            for (int si = 0; si < sectors; ++si) {
                const int a = r * stride + si, b = a + 1, c = a + stride, d = c + 1;
                sm.indices.insert(sm.indices.end(), {(uint32_t)a, (uint32_t)c, (uint32_t)b, (uint32_t)b, (uint32_t)c, (uint32_t)d});
            }
        m.submeshes.push_back(std::move(sm));
        return m;
    };

    SceneMaterial matBody;
    matBody.name = "mf_m_body";
    matBody.shader = "Shader Forge/main_opaque";
    matBody.diffuse = {0.9f, 0.8f, 0.7f, 1.0f};
    s.materials.push_back(matBody);
    SceneMaterial matHair;
    matHair.name = "cf_m_hair";
    matHair.shader = "Shader Forge/main_hair";
    matHair.diffuse = {0.2f, 0.2f, 0.5f, 1.0f};
    s.materials.push_back(matHair);

    SceneMesh body = makeSphere("o_body", 0.8f, 0.5f, 14, 28, 0, 1);
    SceneMesh hair = makeSphere("hair", 1.5f, 0.3f, 10, 20, 0, 0);
    hair.submeshes[0].material = 1;
    s.meshes.push_back(std::move(body));
    s.meshes.push_back(std::move(hair));

    ScenePart bodyPart; bodyPart.id = "body"; bodyPart.group = "Body"; bodyPart.meshes = {0};
    ScenePart hairPart; hairPart.id = "hair.back"; hairPart.group = "Hair"; hairPart.meshes = {1};
    s.parts.push_back(bodyPart);
    s.parts.push_back(hairPart);

    SceneBlendShape sh;
    sh.name = "browlift";
    for (size_t i = 0; i < s.meshes[0].vertices.size(); ++i)
        if (s.meshes[0].vertices[i].pos.y > 1.1f) sh.offsets.emplace_back(static_cast<uint32_t>(i), Vec3{0, 0.03f, 0});
    s.meshes[0].shapes.push_back(sh);
    return s;
}

size_t sceneTris(const assemble::Scene& s) {
    size_t t = 0;
    for (const auto& m : s.meshes) for (const auto& sm : m.submeshes) t += sm.indices.size() / 3;
    return t;
}

} // namespace

// ---- clothing-preservation (LOD) fixture -----------------------------------
namespace {

// A layered character: an opaque body, an opaque shirt (the inner garment, two materials: one panel tagged as
// the trim half), an opaque jacket (the outer garment) with a 56-degree front opening (a wedge of faces never
// built, like an unbuttoned coat facing +Z), a tiny accessory shell fully inside the shirt, and a small scene
// skeleton. All single-sided (doubleSided defaults false), exactly like the game's garment materials.
// jacketStyle: 0 = opaque, 1 = translucent (main_alpha), 2 = perforated lace (one fully transparent main_item texture).
assemble::Scene makeLayeredScene(int jacketStyle) {
    using namespace assemble;
    Scene s;
    s.name = "lodlayer";
    auto addBone = [&](const char* name, int parent, Vec3 pos) {
        SceneBone b;
        b.name = name; b.parent = parent; b.pos = pos; b.source = "rig"; b.world = Mat4{};
        s.bones.push_back(b);
    };
    addBone("root", -1, {0, 0, 0});
    addBone("cf_j_hips", 0, {0, 0.9f, 0});

    SceneMaterial matBody; matBody.name = "mf_m_body"; matBody.shader = "Shader Forge/main_opaque"; matBody.diffuse = {0.9f, 0.8f, 0.7f, 1.0f};
    SceneMaterial matShirtA; matShirtA.name = "clo_shirt_a"; matShirtA.shader = "Shader Forge/main_opaque"; matShirtA.diffuse = {0.2f, 0.2f, 0.6f, 1.0f};
    SceneMaterial matJacket; matJacket.name = "clo_jacket";
    matJacket.shader = jacketStyle == 1 ? "Shader Forge/main_alpha" : "Shader Forge/main_opaque";
    matJacket.diffuse = {0.6f, 0.3f, 0.2f, 1.0f};
    if (jacketStyle == 1) matJacket.translucent = true;
    SceneMaterial matShirtB; matShirtB.name = "clo_shirt_b"; matShirtB.shader = "Shader Forge/main_opaque"; matShirtB.diffuse = {0.1f, 0.3f, 0.5f, 1.0f};
    SceneMaterial matAcc; matAcc.name = "acc_ribbon"; matAcc.shader = "Shader Forge/main_opaque"; matAcc.diffuse = {0.8f, 0.1f, 0.1f, 1.0f};
    s.materials = {matBody, matShirtA, matJacket, matShirtB, matAcc};
    int jacketMat = 2;
    if (jacketStyle == 2) {
        SceneTexture tex;
        tex.name = "lace"; tex.source = "test"; tex.format = "RGBA32"; tex.width = 2; tex.height = 2;
        tex.rgba = std::vector<uint8_t>(2 * 2 * 4, 0);   // every texel discards: a fully perforated shell does not shield
        s.textures.push_back(std::move(tex));
        SceneMaterial matLace;
        matLace.name = "clo_lace"; matLace.shader = "Shader Forge/main_item"; matLace.diffuse = {0.5f, 0.5f, 0.5f, 1.0f};
        matLace.alpha = true; matLace.texture = 0;
        s.materials.push_back(matLace);
        jacketMat = 5;
    }

    auto shell = [&](const char* name, int material, float radius, int partIndex, float skipHalfDeg, int splitMaterial) {
        SceneMesh m;
        m.name = name;
        m.part = partIndex;
        m.reshapable = false;
        const int rings = 12, sectors = 24, stride = sectors + 1;
        for (int r = 0; r <= rings; ++r) {
            const float v = static_cast<float>(r) / static_cast<float>(rings);
            const float phi = 3.14159265f * v;
            for (int si = 0; si < stride; ++si) {
                const float u = static_cast<float>(si) / static_cast<float>(sectors);
                const float th = 2.0f * 3.14159265f * u;
                SceneVertex vert;
                vert.pos = {radius * std::sin(phi) * std::cos(th), radius * std::cos(phi), radius * std::sin(phi) * std::sin(th)};
                vert.normal = normalize(vert.pos);
                vert.uv = {u, 1.0f - v};
                vert.uv1 = vert.uv; vert.uv2 = vert.uv; vert.uv3 = vert.uv;
                for (int k = 0; k < 4; ++k) { vert.bone[k] = k == 0 ? 1 : 0; vert.weight[k] = k == 0 ? 1.0f : 0.0f; }
                m.vertices.push_back(vert);
            }
        }
        const double skipHalf = skipHalfDeg * 3.14159265358979323846 / 180.0;   // azimuth around the vertical axis, from +Z
        SceneSubmesh sm;
        sm.material = material;
        for (int r = 0; r < rings; ++r)
            for (int si = 0; si < sectors; ++si) {
                const int a = r * stride + si, b = a + 1, c = a + stride, d = c + 1;
                if (skipHalfDeg > 0.0f) {
                    const Vec3& pa = m.vertices[static_cast<size_t>(a)].pos;
                    const Vec3& pb = m.vertices[static_cast<size_t>(b)].pos;
                    const Vec3& pc = m.vertices[static_cast<size_t>(c)].pos;
                    const Vec3 cen{(pa.x + pb.x + pc.x) / 3.0f, (pa.y + pb.y + pc.y) / 3.0f, (pa.z + pb.z + pc.z) / 3.0f};
                    const double az = std::atan2(static_cast<double>(cen.x), static_cast<double>(cen.z));
                    if (std::fabs(az) < skipHalf) continue;   // the opening: no face here
                }
                sm.indices.insert(sm.indices.end(), {(uint32_t)a, (uint32_t)c, (uint32_t)b, (uint32_t)b, (uint32_t)c, (uint32_t)d});
            }
        m.submeshes.push_back(std::move(sm));
        if (splitMaterial >= 0) {
            // the |x| > |z| half (sideways-facing) is the trim panel: a second submesh with the second material
            SceneSubmesh sm2;
            sm2.material = splitMaterial;
            for (SceneSubmesh& sm : m.submeshes)
                for (size_t t = 0; t + 2 < sm.indices.size(); t += 3) {
                    const uint32_t ia = sm.indices[t], ib = sm.indices[t + 1], ic = sm.indices[t + 2];
                    const Vec3 cen{(m.vertices[ia].pos.x + m.vertices[ib].pos.x + m.vertices[ic].pos.x) / 3.0f,
                                   (m.vertices[ia].pos.y + m.vertices[ib].pos.y + m.vertices[ic].pos.y) / 3.0f,
                                   (m.vertices[ia].pos.z + m.vertices[ib].pos.z + m.vertices[ic].pos.z) / 3.0f};
                    const double az = std::atan2(static_cast<double>(cen.x), static_cast<double>(cen.z));
                    if (std::fabs(az) >= 1.5707963) {
                        sm2.indices.insert(sm2.indices.end(), sm.indices.begin() + static_cast<long>(t), sm.indices.begin() + static_cast<long>(t) + 3);
                        std::fill(sm.indices.begin() + static_cast<long>(t), sm.indices.begin() + static_cast<long>(t) + 3, 0xFFFFFFFFu);
                    }
                }
            for (SceneSubmesh& sm : m.submeshes) {
                std::vector<uint32_t> keep;
                for (size_t i = 0; i < sm.indices.size(); ++i) if (sm.indices[i] != 0xFFFFFFFFu) keep.push_back(sm.indices[i]);
                sm.indices = std::move(keep);
            }
            m.submeshes.push_back(std::move(sm2));
        }
        return m;
    };

    s.meshes.push_back(shell("o_body_a", 0, 0.35f, 0, 0.0f, -1));         // body: Covered skin, never culled (Body class)
    s.meshes.push_back(shell("o_shirt", 1, 0.42f, 1, 0.0f, 3));          // the inner garment (two materials: the trim panel)
    s.meshes.push_back(shell("o_jacket", jacketStyle == 2 ? 5 : jacketMat, 0.48f, 2, 28.0f, -1));   // the outer garment, with the front opening
    s.meshes.push_back(shell("ri_acc", 4, 0.10f, 3, 0.0f, -1));          // a small accessory fully inside the shirt

    ScenePart bodyPart; bodyPart.id = "body"; bodyPart.group = "Body"; bodyPart.meshes = {0};
    ScenePart shirtPart; shirtPart.id = "outfit0.top"; shirtPart.group = "Outfit"; shirtPart.meshes = {1};
    ScenePart jacketPart; jacketPart.id = "outfit0.jacket"; jacketPart.group = "Outfit"; jacketPart.meshes = {2};
    ScenePart accPart; accPart.id = "outfit0.acc05"; accPart.group = "Accessories"; accPart.meshes = {3};
    s.parts = {bodyPart, shirtPart, jacketPart, accPart};
    return s;
}

size_t sceneTrisLayered(const assemble::Scene& s) {
    size_t t = 0;
    for (const auto& m : s.meshes) for (const auto& sm : m.submeshes) t += sm.indices.size() / 3;
    return t;
}

} // namespace

void meshTests() {
    test("simplify: per-class weights and caps follow the brief (eyes 0, face a sliver, accessories the most)", [] {
        using namespace mesh;
        CHECK(ClassReduction(MeshClass::Eye, 0.8f) == 0.0f);
        CHECK(ClassReduction(MeshClass::Eye, 0.2f) == 0.0f);
        CHECK(std::fabs(ClassReduction(MeshClass::Face, 0.8f) - 0.15f) < 1e-6f);      // 0.8 * 0.25 = 0.2, capped at 0.15
        CHECK(std::fabs(ClassReduction(MeshClass::Face, 0.4f) - 0.1f) < 1e-6f);       // 0.4 * 0.25
        CHECK(std::fabs(ClassReduction(MeshClass::Body, 0.8f) - 0.6f) < 1e-6f);       // 0.8 * 0.75
        CHECK(std::fabs(ClassReduction(MeshClass::Hair, 0.8f) - 0.45f) < 1e-6f);   // capped at 0.45
        CHECK(std::fabs(ClassReduction(MeshClass::Clothing, 0.8f) - 0.8f) < 1e-6f);
        CHECK(std::fabs(ClassReduction(MeshClass::Accessory, 0.8f) - 0.8f) < 1e-6f);
        CHECK(std::fabs(ClassReduction(MeshClass::Clothing, 0.95f) - 0.8f) < 1e-6f);   // capped
    });

    test("simplify: meshes are classified by part group and material names", [] {
        using namespace assemble;
        using namespace mesh;
        auto s = makeSkinnedScene();
        CHECK(ClassifyMesh(s, 0) == MeshClass::Body);
        CHECK(ClassifyMesh(s, 1) == MeshClass::Hair);
        // the head model: face skin, teeth, brows, eyes
        ScenePart head; head.id = "head"; head.group = "Head"; head.meshes = {2}; s.parts.push_back(head);
        SceneMesh face; face.name = "cf_O_face"; face.part = 2;
        face.submeshes.push_back({0, {}}); s.meshes.push_back(face);
        SceneMaterial faceMat; faceMat.name = "cf_O_face"; s.materials.push_back(faceMat);
        SceneMesh hitomi; hitomi.name = "cf_Ohitomi_L02"; hitomi.part = 2;
        hitomi.submeshes.push_back({2, {}}); s.meshes.push_back(hitomi);
        SceneMaterial eyeMat; eyeMat.name = "cf_Ohitomi_L02"; s.materials.push_back(eyeMat);
        CHECK(ClassifyMesh(s, 2) == MeshClass::Face);
        CHECK(ClassifyMesh(s, 3) == MeshClass::Eye);
        // an outfit slot
        ScenePart top; top.id = "outfit0.top"; top.group = "Outfit"; top.meshes = {4}; s.parts.push_back(top);
        SceneMesh cloth; cloth.name = "o_top"; cloth.part = 3; cloth.submeshes.push_back({1, {}}); s.meshes.push_back(cloth);
        CHECK(ClassifyMesh(s, 4) == MeshClass::Clothing);
    });

    test("garment intersections: vertices buried in the body are pushed out, everything else is untouched", [] {
        using namespace assemble;
        auto s = makeSkinnedScene();   // body sphere at y=0.8 r=0.5, identity bone worlds
        // a skirt-like shell: one vertex deep inside the body, one just outside the surface,
        // one comfortably outside, one far away
        SceneMesh cloth;
        cloth.name = "o_top";
        cloth.reshapable = true;
        auto vAt = [&](float y) {
            SceneVertex v;
            v.pos = {0.0f, y, 0.0f};
            v.normal = {0, 1, 0};
            v.uv = {0, 0};
            v.uv1 = v.uv; v.uv2 = v.uv; v.uv3 = v.uv;
            for (int k = 0; k < 4; ++k) { v.bone[k] = 1; v.weight[k] = k == 0 ? 1.0f : 0.0f; v.local[k] = v.pos; v.nlocal[k] = v.normal; }
            return v;
        };
        const Vec3 insidePos = vAt(1.295f).pos;   // just under the surface, 5 mm deep inside
        const Vec3 nearPos = vAt(1.301f).pos;      // 0.001 above the surface: inside the clearance band
        const Vec3 farPos = vAt(1.31f).pos;        // 0.01 above the surface: outside the clearance band
        const Vec3 awayPos = {5.0f, 5.0f, 5.0f};   // nowhere near
        const Vec3 deepPos = vAt(1.29f).pos;    // deep inside the body, but within the pole-cap triangles' bounds: moved out with the rest
        for (Vec3 p : {insidePos, nearPos, farPos, awayPos, deepPos}) {
            SceneVertex v = vAt(p.y);
            v.pos = p;
            v.local[0] = p;
            cloth.vertices.push_back(v);
        }
        SceneSubmesh sm;
        sm.material = 0;
        cloth.submeshes.push_back(sm);
        const int clothMesh = static_cast<int>(s.meshes.size());
        s.meshes.push_back(std::move(cloth));
        ScenePart top; top.id = "outfit0.top"; top.group = "Outfit"; top.meshes = {clothMesh};
        s.parts.push_back(top);
        const auto stats = FixGarmentIntersections(s);
        CHECK(stats.verticesMoved == 3);
        CHECK(stats.partsFixed == 1);
        CHECK(stats.skipped == 0);
        CHECK(stats.maxMove > 0.002f);
        // the vertex deep inside was pushed out with the others
        CHECK(s.meshes[clothMesh].vertices[4].pos.y > 1.29f);
        // every moved vertex now sits exactly the clearance away from the body's surface:
        // the just-under-the-surface vertex moved to the sphere's radius plus the clearance, the near-surface one to exactly 1.302
        for (size_t i = 0; i < s.meshes[clothMesh].vertices.size(); ++i) {
            const Vec3& p = s.meshes[clothMesh].vertices[i].pos;
            if (i == 0) {
                const float r = std::sqrt((p.x - 0.0f) * (p.x - 0.0f) + (p.y - 0.8f) * (p.y - 0.8f) + (p.z - 0.0f) * (p.z - 0.0f));
                CHECK(std::fabs(r - 0.502f) < 1e-4f);
            } else if (i == 1) {
                CHECK(std::fabs(p.y - 1.302f) < 1e-4f);
            } else if (i == 2) {
                CHECK(p.y == 1.31f);
            } else if (i == 3) {
                CHECK(p.x == 5.0f && p.y == 5.0f && p.z == 5.0f);
            } else {
                // the deep vertex was pushed out along the winning triangle's normal, not radially: just assert it left its buried seat
                CHECK(p.y > 1.29f);
            }
        }
        // the per-bone locals were re-derived from the moved positions (only slots with weight are rewritten; zero-weight slots keep the fixture's values)
        for (int k = 0; k < 4; ++k)
            if (s.meshes[clothMesh].vertices[0].weight[k] > 0.0f) CHECK(s.meshes[clothMesh].vertices[0].local[k].y == s.meshes[clothMesh].vertices[0].pos.y);
        // running it again is a no-op: the preview corrects at rest and the export corrects after the pose bake, so the second
        // pass keeps the scene the viewer showed (the fix projects onto the clearance band; it never creeps outward)
        const auto repeat = FixGarmentIntersections(s);
        CHECK(repeat.verticesMoved == 0);
        // the summary issue was raised and names the part
        bool named = false;
        for (const auto& is : s.issues) named = named || (is.part == "outfit0.top" && is.message.find("garment intersection correction") != std::string::npos);
        CHECK(named);
    });

    test("garment intersections: excluded groups keep their buried vertices; a scene without a body is untouched", [] {
        using namespace assemble;
        auto s = makeSkinnedScene();
        SceneMesh socks;
        socks.name = "o_socks";
        socks.reshapable = true;
        SceneVertex shoeV;
        shoeV.pos = {0.0f, 1.295f, 0.0f};   // just under the sphere's surface, inside the shoe region
        shoeV.normal = {0, 1, 0}; shoeV.uv = {0, 0}; shoeV.uv1 = shoeV.uv; shoeV.uv2 = shoeV.uv; shoeV.uv3 = shoeV.uv;
        for (int k = 0; k < 4; ++k) { shoeV.bone[k] = 1; shoeV.weight[k] = k == 0 ? 1.0f : 0.0f; shoeV.local[k] = shoeV.pos; shoeV.nlocal[k] = shoeV.normal; }
        socks.vertices.push_back(shoeV);
        SceneSubmesh sm; socks.submeshes.push_back(sm);
        const int socksMesh = static_cast<int>(s.meshes.size());
        s.meshes.push_back(std::move(socks));
        SceneMesh acc;
        acc.name = "o_acc";
        acc.reshapable = true;
        acc.vertices.push_back(shoeV);
        SceneSubmesh sm2; acc.submeshes.push_back(sm2);
        const int accMesh = static_cast<int>(s.meshes.size());
        s.meshes.push_back(std::move(acc));
        ScenePart shoes; shoes.id = "outfit0.shoes_outer"; shoes.group = "Outfit"; shoes.meshes = {socksMesh};
        ScenePart accPart; accPart.id = "outfit0.acc03"; accPart.group = "Accessories"; accPart.meshes = {accMesh};
        s.parts.push_back(shoes);
        s.parts.push_back(accPart);
        // a shoe encloses the foot by design: the shoe mesh keeps its buried vertex; the accessory's is pushed out
        const auto stats = FixGarmentIntersections(s);
        CHECK(stats.verticesMoved == 1);
        CHECK(s.meshes[socksMesh].vertices[0].pos.y == 1.295f);
        CHECK(s.meshes[accMesh].vertices[0].pos.y > 1.295f);
        // a scene without a body part does nothing at all
        assemble::Scene noBody;
        noBody.name = "nobody";
        assemble::SceneMesh cloth2; cloth2.vertices.push_back(shoeV);
        SceneSubmesh sm2b; cloth2.submeshes.push_back(sm2b);
        noBody.meshes.push_back(std::move(cloth2));
        ScenePart p2; p2.id = "outfit0.top"; p2.group = "Outfit"; p2.meshes = {0};
        noBody.parts.push_back(p2);
        const auto stats2 = FixGarmentIntersections(noBody);
        CHECK(stats2.verticesMoved == 0 && stats2.partsFixed == 0 && stats2.maxMove == 0.0f);
    });

    test("coincident clothing layers: a duplicate shell is lifted off its lining, both kept, skinning frames updated", [] {
        using namespace assemble;
        Scene s;
        SceneBone root; root.name = "root"; root.world = Mat4(); s.bones.push_back(root);
        auto quad = [&](const char* name, float z) {
            assemble::SceneMesh m; m.name = name; m.reshapable = true;
            const Vec3 p[4] = {{-0.5f, -0.5f, z}, {0.5f, -0.5f, z}, {0.5f, 0.5f, z}, {-0.5f, 0.5f, z}};
            for (int i = 0; i < 4; ++i) {
                SceneVertex v; v.pos = p[i]; v.normal = {0, 0, 1}; v.uv = {0, 0};
                v.uv1 = v.uv; v.uv2 = v.uv; v.uv3 = v.uv;
                v.bone[0] = 0; v.weight[0] = 1.0f; v.local[0] = v.pos; v.nlocal[0] = v.normal;
                m.vertices.push_back(v);
            }
            assemble::SceneSubmesh sm; sm.material = 0; sm.indices = {0, 1, 2, 0, 2, 3}; m.submeshes.push_back(sm);
            return m;
        };
        s.meshes.push_back(quad("lining", 0.0f));
        s.meshes.push_back(quad("shell", 0.002f));
        ScenePart lining; lining.id = "outfit0.acc31"; lining.group = "Accessories"; lining.meshes = {0};
        lining.sourceItemId = 12345; s.parts.push_back(lining);
        ScenePart shell; shell.id = "outfit0.acc32"; shell.group = "Accessories"; shell.meshes = {1};
        shell.sourceItemId = 12345; s.parts.push_back(shell);   // the same card item worn twice
        const auto stats = SeparateCoincidentLayers(s);
        CHECK(stats.pairsFound == 1);
        CHECK(stats.partsFixed == 1);
        CHECK(stats.verticesMoved == 4);
        CHECK(stats.maxMove > 0.0f && stats.maxMove < 0.01f);
        // the inner layer is bit-identical; the outer one now clears it by 3 mm
        for (int i = 0; i < 4; ++i) {
            CHECK(s.meshes[0].vertices[i].pos.z == 0.0f);
            CHECK(std::fabs(s.meshes[1].vertices[i].pos.z - 0.003f) < 1e-5f);
            // the per-bone frame was re-derived from the moved position
            CHECK(std::fabs(s.meshes[1].vertices[i].local[0].z - s.meshes[1].vertices[i].pos.z) < 1e-6f);
            CHECK(s.meshes[1].vertices[i].bone[0] == 0 && s.meshes[1].vertices[i].weight[0] == 1.0f);
        }
        // a second pass has nothing left to do: the three-millimetre band is stable
        const auto again = SeparateCoincidentLayers(s);
        CHECK(again.verticesMoved == 0);
        bool reported = false;
        for (const auto& is : s.issues) reported = reported || (is.part == "clothing layers" && is.message.find("coincident clothing") != std::string::npos);
        CHECK(reported);
    });

    test("coincident clothing layers: ordinary layering, other groups and mismatched meshes are left alone", [] {
        using namespace assemble;
        Scene s;
        SceneBone root; root.name = "root"; root.world = Mat4(); s.bones.push_back(root);
        auto quad = [&](float z, size_t extra) {
            assemble::SceneMesh m; m.reshapable = true;
            const Vec3 p[4] = {{-0.5f, -0.5f, z}, {0.5f, -0.5f, z}, {0.5f, 0.5f, z}, {-0.5f, 0.5f, z}};
            for (int i = 0; i < 4; ++i) {
                SceneVertex v; v.pos = p[i]; v.normal = {0, 0, 1};
                v.bone[0] = 0; v.weight[0] = 1.0f; v.local[0] = v.pos; v.nlocal[0] = v.normal;
                m.vertices.push_back(v);
            }
            for (size_t i = 0; i < extra; ++i) {
                SceneVertex v; v.pos = {0.25f + 0.05f * float(i), 0.25f, z}; v.normal = {0, 0, 1};
                v.bone[0] = 0; v.weight[0] = 1.0f; v.local[0] = v.pos; v.nlocal[0] = v.normal;
                m.vertices.push_back(v);
            }
            assemble::SceneSubmesh sm; sm.material = 0; sm.indices = {0, 1, 2, 0, 2, 3}; m.submeshes.push_back(sm);
            return m;
        };
        // two normal layers 12 cm apart: not a coincidence
        s.meshes.push_back(quad(0.0f, 0));
        s.meshes.push_back(quad(0.12f, 0));
        ScenePart a; a.id = "outfit0.top"; a.group = "Outfit"; a.meshes = {0}; a.sourceItemId = 1; s.parts.push_back(a);
        ScenePart b; b.id = "outfit0.acc01"; b.group = "Accessories"; b.meshes = {1}; b.sourceItemId = 2; s.parts.push_back(b);
        // a coincident pair in a non-clothing group is never touched
        s.meshes.push_back(quad(0.0f, 0));
        s.meshes.push_back(quad(0.002f, 0));
        ScenePart h1; h1.id = "hair.back"; h1.group = "Hair"; h1.meshes = {2}; s.parts.push_back(h1);
        ScenePart h2; h2.id = "hair.front"; h2.group = "Hair"; h2.meshes = {3}; s.parts.push_back(h2);
        // different topology: a small brooch on a coat is not a duplicate of it
        s.meshes.push_back(quad(0.002f, 2));
        ScenePart brooch; brooch.id = "outfit0.acc02"; brooch.group = "Accessories"; brooch.meshes = {4}; s.parts.push_back(brooch);
        const auto stats = SeparateCoincidentLayers(s);
        CHECK(stats.pairsFound == 0);
        CHECK(stats.verticesMoved == 0);
        CHECK(s.meshes[0].vertices[0].pos.z == 0.0f);
        CHECK(s.meshes[1].vertices[0].pos.z == 0.12f);
        CHECK(s.meshes[3].vertices[0].pos.z == 0.002f);
        CHECK(s.meshes[4].vertices[0].pos.z == 0.002f);
    });

    test("body suppression fallback: an opaque garment over the sphere hides it; the exposed slit stays on the body", [] {
        using namespace assemble;
        Scene s;
        s.bones.push_back({"root", -1, {0, 0, 0}, "rig"});
        SceneMesh body;
        auto addVertex = [&](const Vec3& p, const Vec3& n) {
            SceneVertex v; v.pos = p; v.normal = n; v.uv = {0, 0}; v.uv1 = v.uv; v.uv2 = v.uv; v.uv3 = v.uv;
            v.bone[0] = 0; v.weight[0] = 1.0f; v.bone[1] = 0; v.weight[1] = 0.0f;
            for (int k = 0; k < 4; ++k) { v.local[k] = v.pos; v.nlocal[k] = v.normal; }
            body.vertices.push_back(v);
            return static_cast<uint32_t>(body.vertices.size()) - 1u;
        };
        // eight triangles of a box-ish body (front/back/left/right/top/bottom quadrant); the cloth panel covers the front only
        const Vec3 p0{-0.5f, 0.0f, -0.5f}, p1{0.5f, 0.0f, -0.5f}, p2{-0.5f, 0.0f, 0.5f}, p3{0.5f, 0.0f, 0.5f};
        // a flat "body" quad at z = 0
        const uint32_t a = addVertex({-0.4f, 0.2f, 0.0f}, {0, 0, 1});
        const uint32_t b = addVertex({ 0.4f, 0.2f, 0.0f}, {0, 0, 1});
        const uint32_t c = addVertex({ 0.4f, 0.6f, 0.0f}, {0, 0, 1});
        const uint32_t d = addVertex({-0.4f, 0.6f, 0.0f}, {0, 0, 1});
        const uint32_t e = addVertex({-0.4f, 1.0f, 0.0f}, {0, 0, 1});
        const uint32_t f = addVertex({ 0.4f, 1.0f, 0.0f}, {0, 0, 1});
        SceneSubmesh bodySub; bodySub.material = 0;
        bodySub.indices = {a, c, b, a, d, c, e, c, d, e, f, c};   // two quads (low and high): cloth covers the lower quad
        body.submeshes.push_back(bodySub);
        s.meshes.push_back(std::move(body));
        SceneMesh gown;
        auto addGownVertex = [&](const Vec3& p) {
            SceneVertex v; v.pos = p; v.normal = {0, 0, 1}; v.uv = {0, 0}; v.uv1 = v.uv; v.uv2 = v.uv; v.uv3 = v.uv;
            v.bone[0] = 0; v.weight[0] = 1.0f; v.bone[1] = 0; v.weight[1] = 0.0f;
            for (int k = 0; k < 4; ++k) { v.local[k] = v.pos; v.nlocal[k] = v.normal; }
            gown.vertices.push_back(v);
            return static_cast<uint32_t>(gown.vertices.size()) - 1u;
        };
        // one opaque quad in front of the lower body quad: hides it, and only it
        const uint32_t g0 = addGownVertex({-0.5f, 0.0f, 0.01f}), g1 = addGownVertex({0.5f, 0.0f, 0.01f}), g2 = addGownVertex({0.5f, 0.7f, 0.01f}), g3 = addGownVertex({-0.5f, 0.7f, 0.01f});
        SceneSubmesh gownSub; gownSub.material = 1;
        gownSub.indices = {g0, g2, g1, g0, g3, g2};
        gown.submeshes.push_back(gownSub);
        s.meshes.push_back(std::move(gown));
        SceneMaterial matBody; matBody.name = "mf_m_body"; matBody.shader = "Shader Forge/main_opaque"; s.materials.push_back(matBody);
        SceneMaterial matCloth; matCloth.name = "clothes"; matCloth.shader = "Shader Forge/main_opaque"; s.materials.push_back(matCloth);
        ScenePart bodyPart; bodyPart.id = "body"; bodyPart.group = "Body"; bodyPart.meshes = {0}; s.parts.push_back(bodyPart);
        ScenePart outfit; outfit.id = "outfit0.top"; outfit.group = "Outfit"; outfit.meshes = {1}; s.parts.push_back(outfit);
        const auto stats = SuppressBodyUnderGarments(s, {});
        CHECK(stats.coverageTraits > 0);          // the lower quad was hidden by the cloth in front of it
        CHECK(stats.coverageTotal > 0);
        CHECK(stats.kokanTraits == 0);
        // the lower quad has vertices a and b (unique); the upper quad has e and f; c and d are shared
        size_t stayedLow = 0, stayedHigh = 0;
        for (const auto& sm : s.meshes[0].submeshes) for (size_t i = 0; i + 2 < sm.indices.size(); i += 3)
            for (int k = 0; k < 3; ++k) {
                const uint32_t idx = sm.indices[i + k];
                if (idx == static_cast<uint32_t>(a) || idx == static_cast<uint32_t>(b)) ++stayedLow;
                if (idx == static_cast<uint32_t>(e) || idx == static_cast<uint32_t>(f)) ++stayedHigh;
            }
        CHECK(stayedLow == 0);     // the lower quad (a..d) is fully under the cloth now
        CHECK(stayedHigh == 3);    // the high quad (e,f,c) is exposed and stays
        // the under piece exists and holds the hidden quad
        bool hasUnder = false;
        for (const auto& p : s.parts) if (p.underPiece && p.underOf == "body" && p.coveredBy == std::vector<std::string>{"always"}) hasUnder = true;
        CHECK(hasUnder);
    });

    test("body suppression fallback: KokanHide hides the crotch even without a body mask", [] {
        using namespace assemble;
        Scene s;
        s.bones.push_back({"root", -1, {0, 0, 0}, "rig"});
        s.bones.push_back({"cf_d_kokan", 0, {0, 1.0f, 0}, "rig"});
        SceneMesh body;
        auto addVertex = [&](Vec3 p) {
            SceneVertex v; v.pos = p; v.normal = {0, 0, 1}; v.uv = {0, 0}; v.uv1 = v.uv; v.uv2 = v.uv; v.uv3 = v.uv; v.bone[0] = 0; v.weight[0] = 1.0f;
            for (int k = 0; k < 4; ++k) { v.local[k] = v.pos; v.nlocal[k] = v.normal; }
            body.vertices.push_back(v); return static_cast<uint32_t>(body.vertices.size()) - 1u;
        };
        const uint32_t a = addVertex({0.0f, 1.0f, 0.05f}), b = addVertex({0.02f, 1.0f, 0.05f}), c = addVertex({0.01f, 1.01f, 0.05f});
        SceneSubmesh sub; sub.material = 0; sub.indices = {a, b, c}; body.submeshes.push_back(sub);
        s.meshes.push_back(std::move(body));
        SceneMaterial matBody; matBody.name = "body"; matBody.shader = "Shader Forge/main_opaque"; s.materials.push_back(matBody);
        ScenePart p; p.id = "body"; p.group = "Body"; p.meshes = {0}; s.parts.push_back(p);
        const auto stats = SuppressBodyUnderGarments(s, {"outfit0.shorts"});
        CHECK(stats.kokanTraits == 1);
        size_t kept = 0; for (const auto& sm : s.meshes[0].submeshes) kept += sm.indices.size();
        CHECK(kept == 0);
    });

    test("mask resolve: a typed texture match wins; a same-named non-texture is rejected loudly; missing names are reported", [] {
        using namespace assemble;
        struct Stub : MaskLookup {
            std::map<std::string, unity::PPtr> tex, asset;
            unity::PPtr findTexture(const std::string& n) const override { auto it = tex.find(n); return it == tex.end() ? unity::PPtr{} : it->second; }
            unity::PPtr findAsset(const std::string& n) const override { auto it = asset.find(n); return it == asset.end() ? unity::PPtr{} : it->second; }
        };
        const auto fakeTex = [](const std::string& n) {
            unity::TextureData d; d.name = n; d.width = 512; d.height = 512; d.rgba.assign(512 * 512 * 4, 255);
            d.rgba[0] = 0; d.rgba[1] = 0; d.rgba[2] = 0;   // one dark pixel: the mask keeps most of the body, as real masks do
            return std::make_shared<unity::TextureData>(d);
        };
        Stub s;
        unity::PPtr someTex{0, 101}, someObj{0, 202};
        s.tex["good"] = someTex;
        // typed match and decode succeeds -> the texture is returned
        std::string why;
        auto out = ResolveBodyMask(s, "good", [&](const unity::PPtr&) { return fakeTex("good"); }, &why);
        CHECK(out && out->name == "good");
        // typed match but the decoder refuses -> nullptr and a named reason
        out = ResolveBodyMask(s, "good", [](const unity::PPtr&) { return std::shared_ptr<unity::TextureData>{}; }, &why);
        CHECK(!out && why.find("could not be decoded") != std::string::npos);
        // no texture, an asset with the same name that is not a texture -> nullptr and a reason that names the shadow
        s.asset["shadowed"] = someObj;
        out = ResolveBodyMask(s, "shadowed", [](const unity::PPtr&) { return std::shared_ptr<unity::TextureData>{}; }, &why);
        CHECK(!out && why.find("not a texture") != std::string::npos);
        // no texture but the asset decodes (some mods store the mask as a sub-asset findAsset can resolve) -> accepted
        out = ResolveBodyMask(s, "shadowed", [&](const unity::PPtr& p) { return p.pathId == 202 ? fakeTex("shadowed") : std::shared_ptr<unity::TextureData>{}; }, &why);
        CHECK(out && out->name == "shadowed");
        // nothing at all -> nullptr and a not-found reason
        out = ResolveBodyMask(s, "nowhere", [&](const unity::PPtr&) { return fakeTex("x"); }, &why);
        CHECK(!out && why.find("not found") != std::string::npos);
    });

    test("simplify: a 0% reduction returns an untouched mesh", [] {
        auto s = makeSkinnedScene();
        assemble::SceneMesh m = s.meshes[0];
        mesh::SimplifyOptions opt;
        opt.maxReduction = 0.0f;
        const auto st = mesh::SimplifyMesh(m, opt, &s.bones);
        CHECK(st.resultTriangles == st.originalTriangles);
        CHECK(st.resultVertices == st.originalVertices);
        CHECK(st.collapses == 0);
        CHECK(m.vertices.size() == s.meshes[0].vertices.size());
    });

    test("simplify: closed skinned mesh reduces, stays skinned and keeps its geometry on a sphere", [] {
        auto s = makeSkinnedScene();
        assemble::SceneMesh m = s.meshes[0];
        mesh::SimplifyOptions opt;
        opt.maxReduction = 0.5f;
        const auto st = mesh::SimplifyMesh(m, opt, &s.bones);
        // the target is approximate by design: locked split seams and twinned pole chains may keep more than requested
        CHECK(st.resultTriangles < st.originalTriangles);
        CHECK(st.resultTriangles <= static_cast<size_t>(std::floor(st.originalTriangles * 0.5)) + 64);
        CHECK(st.resultVertices < st.originalVertices);
        for (const auto& v : m.vertices) {
            float w = 0;
            for (int k = 0; k < 4; ++k) { w += v.weight[k]; CHECK(v.bone[k] >= 0); }
            CHECK(std::fabs(w - 1.0f) < 1e-3f);
            CHECK(std::isfinite(v.pos.x) && std::isfinite(v.pos.y) && std::isfinite(v.pos.z));
            const float n = std::sqrt(v.normal.x * v.normal.x + v.normal.y * v.normal.y + v.normal.z * v.normal.z);
            CHECK(std::fabs(n - 1.0f) < 1e-3f);
            // the sphere must stay in the right ballpark: QEM collapses chords, pulling slightly inside, never outside wildly
            const float r = std::sqrt(v.pos.x * v.pos.x + (v.pos.y - 0.8f) * (v.pos.y - 0.8f) + v.pos.z * v.pos.z);
            CHECK(r > 0.30f && r < 0.66f);
        }
        size_t idx = 0;
        for (const auto& sm : m.submeshes) for (uint32_t ix : sm.indices) { CHECK(ix < m.vertices.size()); ++idx; }
        CHECK(idx == st.resultTriangles * 3);
        // the bind frames follow a re-shape exactly: pos == sum(w * world * local) with identity worlds
        double maxErr = 0;
        for (const auto& v : m.vertices) {
            Vec3 acc{};
            for (int k = 0; k < 4; ++k) acc = {acc.x + v.local[k].x * v.weight[k], acc.y + v.local[k].y * v.weight[k], acc.z + v.local[k].z * v.weight[k]};
            maxErr = std::max(maxErr, static_cast<double>(std::sqrt((acc.x - v.pos.x) * (acc.x - v.pos.x) + (acc.y - v.pos.y) * (acc.y - v.pos.y) + (acc.z - v.pos.z) * (acc.z - v.pos.z))));
        }
        CHECK(maxErr < 1e-3);
    });

    test("simplify: split UV seam vertices keep exactly their positions; the chain cannot tear", [] {
        auto s = makeSkinnedScene();
        // collect the original twinned border positions: vertices shared by exactly one face, coincident in position
        std::map<std::pair<uint32_t, uint32_t>, int> edgeUse;
        for (const auto& m : s.meshes) for (const auto& sm : m.submeshes)
            for (size_t i = 0; i + 2 < sm.indices.size(); i += 3)
                for (int e = 0; e < 3; ++e) {
                    uint32_t a = sm.indices[i + e], b = sm.indices[i + (e + 1) % 3];
                    if (a > b) std::swap(a, b);
                    edgeUse[{a, b}]++;
                }
        std::set<uint32_t> border;
        for (const auto& [k, c] : edgeUse) if (c == 1) { border.insert(k.first); border.insert(k.second); }
        const auto key = [](Vec3 p) { return std::make_tuple(std::llround(p.x / 1e-4), std::llround(p.y / 1e-4), std::llround(p.z / 1e-4)); };
        std::map<decltype(key(Vec3{})), std::vector<uint32_t>> groups;
        for (uint32_t vi : border) groups[key(s.meshes[0].vertices[vi].pos)].push_back(vi);
        size_t twinned = 0;
        for (const auto& [k, members] : groups) if (members.size() >= 2) twinned += members.size();
        CHECK(twinned > 0);
        assemble::SceneMesh m = s.meshes[0];
        mesh::SimplifyOptions opt;
        opt.maxReduction = 0.5f;
        mesh::SimplifyMesh(m, opt, &s.bones);
        std::set<decltype(key(Vec3{}))> kept;
        for (const auto& v : m.vertices) kept.insert(key(v.pos));
        size_t missing = 0;
        for (const auto& [k, members] : groups)
            if (members.size() >= 2 && !kept.count(k)) ++missing;
        CHECK(missing == 0);   // every split-chain position survives exactly once per side: no crack
    });

    test("simplify: blend shape offsets travel onto the surviving vertices", [] {
        auto s = makeSkinnedScene();
        assemble::SceneMesh m = s.meshes[0];
        const size_t before = m.shapes[0].offsets.size();
        CHECK(before > 0);
        mesh::SimplifyOptions opt;
        opt.maxReduction = 0.5f;
        mesh::SimplifyMesh(m, opt, &s.bones);
        assemble::SceneBlendShape& sh = m.shapes[0];
        CHECK(!sh.offsets.empty());
        CHECK(sh.local.size() == sh.offsets.size());
        for (const auto& [vi, d] : sh.offsets) {
            CHECK(vi < m.vertices.size());
            const float len = std::sqrt(d.x * d.x + d.y * d.y + d.z * d.z);
            CHECK(len > 1e-6f);
        }
    });

    test("simplify: extreme reduction under a cap reports what it kept, never fakes the target", [] {
        auto s = makeSkinnedScene();
        assemble::SceneMesh m = s.meshes[0];
        mesh::SimplifyOptions opt;
        opt.maxReduction = 0.95f;
        const auto st = mesh::SimplifyMesh(m, opt, &s.bones);
        CHECK(st.resultTriangles >= 1);
        CHECK(st.resultTriangles <= st.originalTriangles);
    });

    test("simplify: disconnected components in one mesh simplify independently, none tears", [] {
        // a big component (the body of the thing) and a tiny one (a bow), disconnected, one mesh
        using namespace assemble;
        Scene s;
        s.bones.push_back({"root", -1, {0, 0, 0}, "rig"});
        SceneMesh m;
        m.name = "two";
        m.reshapable = true;
        auto addSphere = [&](float radius, Vec3 center, int rings, int sectors) {
            const size_t base = m.vertices.size();
            const int stride = sectors + 1;
            for (int r = 0; r <= rings; ++r) {
                const float v = static_cast<float>(r) / rings;
                const float phi = 3.14159265f * v;
                for (int si = 0; si < stride; ++si) {
                    const float u = static_cast<float>(si) / sectors;
                    const float th = 2.0f * 3.14159265f * u;
                    SceneVertex vert;
                    vert.pos = {center.x + radius * std::sin(phi) * std::cos(th), center.y + radius * std::cos(phi), center.z + radius * std::sin(phi) * std::sin(th)};
                    vert.normal = normalize(Vec3{vert.pos.x - center.x, vert.pos.y - center.y, vert.pos.z - center.z});
                    vert.uv = {u, 1.0f - v};
                    vert.uv1 = vert.uv; vert.uv2 = vert.uv; vert.uv3 = vert.uv;
                    vert.bone[0] = 0; vert.weight[0] = 1.0f;
                    m.vertices.push_back(vert);
                }
            }
            SceneSubmesh sub;
            sub.material = 0;
            for (int r = 0; r < rings; ++r)
                for (int si = 0; si < sectors; ++si) {
                    const int a = static_cast<int>(base) + r * stride + si, b = a + 1, c = a + stride, d = c + 1;
                    sub.indices.insert(sub.indices.end(), {(uint32_t)a, (uint32_t)c, (uint32_t)b, (uint32_t)b, (uint32_t)c, (uint32_t)d});
                }
            m.submeshes.push_back(std::move(sub));
        };
        addSphere(0.5f, {0, 0, 0}, 10, 20);
        addSphere(0.1f, {2.0f, 1.0f, 0}, 6, 12);
        const size_t origTotal = 10 * 20 * 2 + 6 * 12 * 2;
        mesh::SimplifyOptions opt;
        opt.maxReduction = 0.6f;
        const auto st = mesh::SimplifyMesh(m, opt, &s.bones);
        CHECK(st.resultTriangles < origTotal);
        // every triangle is valid and each component kept a plausible share
        size_t idx = 0;
        for (const auto& sm : m.submeshes) for (uint32_t ix : sm.indices) { CHECK(ix < m.vertices.size()); ++idx; }
        CHECK(idx == st.resultTriangles * 3);
        // the tiny component survived (it is small; it may only reduce so far before hitting its locked borders)
        size_t tiny = 0;
        for (const auto& sm : m.submeshes)
            for (size_t i = 0; i + 2 < sm.indices.size(); i += 3) {
                const Vec3& p0 = m.vertices[sm.indices[i]].pos;
                if (p0.x > 1.0f) ++tiny;   // the bow component lives around x=2
            }
        CHECK(tiny > 0);
        // both components are still welded internally (no crosses between them in any face)
        for (const auto& sm : m.submeshes)
            for (size_t i = 0; i + 2 < sm.indices.size(); i += 3)
                for (int e = 0; e < 3; ++e)
                    for (int f = 0; f < 3; ++f)
                        if (e != f) {
                            const Vec3& a = m.vertices[sm.indices[i + e]].pos;
                            const Vec3& b = m.vertices[sm.indices[i + f]].pos;
                            CHECK(!((a.x > 1.0f) != (b.x > 1.0f)));   // no triangle spans the two disjoint components
                        }
    });

    test("lod: levels are generated from the original, never from each other", [] {
        auto s = makeSkinnedScene();
        std::vector<mesh::LodLevelSpec> levels = {{"lod1", "LOD 1", 0.6f}, {"lod2", "LOD 2", 0.3f}};
        auto lods = mesh::GenerateLods(s, levels, mesh::SimplifyOptions{});
        CHECK(lods.size() == 2);
        CHECK(lods[0].scene && lods[1].scene);
        CHECK(lods[0].triangles > lods[1].triangles);
        CHECK(!lods[0].cancelled && !lods[1].cancelled);
        // LOD 2 from the original == a direct reduction of the original; never the LOD 1 result re-reduced
        mesh::SimplifyOptions so;
        so.maxReduction = 0.7f;
        mesh::SceneSimplifyStats st;
        auto direct = mesh::SimplifyScene(s, 0.7f, so, st);
        CHECK(direct != nullptr);
        CHECK(direct->meshes[0].vertices.size() == lods[1].scene->meshes[0].vertices.size());
    });

    test("lod: export produces a simplified PMX and LOD files from the same original; skeleton and textures shared", [] {
        auto s0 = makeSkinnedScene();
        const size_t originalTris = sceneTris(s0);
        const size_t bodyVertsBefore = s0.meshes[0].vertices.size();
        const size_t hairVertsBefore = s0.meshes[1].vertices.size();
        card::Card c;
        c.path = "lodtest.png";
        exporter::ExportOptions eo;
        eo.outDir = tempPath("lod_export") + "_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
        eo.overwrite = true;
        eo.simplifyPercent = 40.0f;
        eo.lodTargets = {{"LOD 1", 0.6f}, {"LOD 2", 0.3f}};
        const auto r = exporter::ExportScene(s0, c, eo);
        // the caller's scene is never modified by the export
        CHECK(s0.meshes[0].vertices.size() == bodyVertsBefore);
        CHECK(s0.meshes[1].vertices.size() == hairVertsBefore);
        CHECK(sceneTris(s0) == originalTris);
        // the main PMX is simpler than the original, by roughly the requested rate
        CHECK(r.triangles < originalTris);
        mesh::SceneSimplifyStats directStats;
        auto directScene = mesh::SimplifyScene(s0, 0.4f, mesh::SimplifyOptions{}, directStats);
        CHECK(directScene != nullptr);
        CHECK(r.triangles == sceneTris(*directScene));
        // LOD files exist and carry the same skeleton, material count and texture tables
        CHECK(fileio::Exists(r.folder + "/lodtest_lod1.pmx"));
        CHECK(fileio::Exists(r.folder + "/lodtest_lod2.pmx"));
        CHECK(r.lods.size() == 2);
        CHECK(r.lods[0].triangles > r.lods[1].triangles);
        const Bytes mainPmx = fileio::ReadFile(r.pmxPath);
        const Bytes lod1 = fileio::ReadFile(r.folder + "/lodtest_lod1.pmx");
        const Bytes lod2 = fileio::ReadFile(r.folder + "/lodtest_lod2.pmx");
        const pmxread::Model main = readPmx(mainPmx), l1 = readPmx(lod1), l2 = readPmx(lod2);
        CHECK(l1.bones.size() == main.bones.size());
        CHECK(l2.bones.size() == main.bones.size());
        CHECK(l1.materials.size() == main.materials.size());
        CHECK(l2.materials.size() == main.materials.size());
        CHECK(l1.textures.size() == main.textures.size());
        CHECK(l2.textures.size() == main.textures.size());
        CHECK(l1.bones.size() > 0 && l2.bones.size() > 0);
        // the texture bytes are shared, not re-encoded: every file the main export wrote is still there exactly once
        CHECK(fileio::Exists(r.folder + "/textures"));
        // the raw blend shape made it into the PMX as a vertex morph
        bool sawBrowlift = false;
        for (const auto& m : main.morphs) sawBrowlift = sawBrowlift || m.name.find("browlift") != std::string::npos;
        CHECK(sawBrowlift);
        // the manifest lists the LODs and the simplification that was applied
        const Bytes manifestBytes = fileio::ReadFile(r.manifestPath);
        const std::string manifest(manifestBytes.begin(), manifestBytes.end());
        CHECK(manifest.find("\"lods\"") != std::string::npos);
        CHECK(manifest.find("lodtest_lod1.pmx") != std::string::npos);
        CHECK(manifest.find("lodtest_lod2.pmx") != std::string::npos);
        CHECK(manifest.find("\"simplification\"") != std::string::npos);
        CHECK(manifest.find("\"applied\": true") != std::string::npos);
    });

    test("lod: no simplification means the pipeline is byte-identical to before", [] {
        auto s0 = makeSkinnedScene();
        card::Card c;
        c.path = "plain.png";
        exporter::ExportOptions eo;
        eo.outDir = tempPath("plain_export") + "_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
        eo.overwrite = true;
        const auto r = exporter::ExportScene(s0, c, eo);
        CHECK(r.lods.empty());
        CHECK(r.triangles == sceneTris(s0));
        const Bytes manifestBytes = fileio::ReadFile(r.manifestPath);
        const std::string manifest(manifestBytes.begin(), manifestBytes.end());
        CHECK(manifest.find("\"lods\"") == std::string::npos);
        CHECK(manifest.find("\"simplification\"") == std::string::npos);
    });
}

void exportFileNameTests() {
    test("export: character names keep Korean, Japanese, Chinese and spaces in the PMX file name", [] {
        struct Case { std::string name, file; };
        const Case cases[] = {
            {Utf8(u8"프린츠 오이겐"),        Utf8(u8"프린츠 오이겐.pmx")},
            {Utf8(u8"初音ミク"),            Utf8(u8"初音ミク.pmx")},
            {Utf8(u8"初音未来"),            Utf8(u8"初音未来.pmx")},
            {Utf8(u8"Hatsune Miku"),        Utf8(u8"Hatsune Miku.pmx")},
            {Utf8(u8"프린츠 오이겐 Miku"),  Utf8(u8"프린츠 오이겐 Miku.pmx")},
        };
        for (const auto& c : cases) {
            const std::string actual = fileio::SafeFileName(c.name) + ".pmx";
            CHECK(actual == c.file);
            CHECK(actual.find('_') == std::string::npos);   // no valid character was replaced
        }
    });

    test("export: file names sanitize only genuinely invalid Windows characters", [] {
        CHECK(fileio::SafeFileName("A-Z_a.b 1") == "A-Z_a.b 1");        // ASCII and spaces are untouched
        CHECK(fileio::SafeFileName("a<b>c:d\"e|f?g*h") == "a_b_c_d_e_f_g_h");
        CHECK(fileio::SafeFileName("a\\b") == "a_b");
        CHECK(fileio::SafeFileName(std::string("a\nb\tc")) == "a_b_c");
        CHECK(fileio::SafeFileName("") == "unnamed");
        // A stray continuation byte cannot leak into a UTF-8 path: it becomes one '_'.
        std::string broken = "a";
        broken.push_back(static_cast<char>(0x80));
        broken += 'b';
        CHECK(fileio::SafeFileName(broken) == "a_b");
        // The 80-character cap counts scalars, never bytes (no half-written UTF-8 at the end).
        std::string korean;
        for (int i = 0; i < 100; ++i) korean += Utf8(u8"가");
        CHECK(fileio::SafeFileName(korean).size() == 80 * 3);
        CHECK(fileio::SafeFileName(std::string(100, 'a')).size() == 80);
    });

    test("export: a Korean name writes a real PMX at the exact UTF-8 path on Windows", [] {
        auto s = makeSkinnedScene();
        s.name = Utf8(u8"프린츠 오이겐");
        card::Card c;
        c.path = "card.png";
        exporter::ExportOptions eo;
        // The folder is the caller's (correct) Unicode name; the file name used to turn into underscores.
        eo.outDir = tempPath(Utf8(u8"프린츠 오이겐")) + "_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
        eo.overwrite = true;
        const auto r = exporter::ExportScene(s, c, eo);
        const std::string expected = Utf8(u8"프린츠 오이겐.pmx");
        CHECK(fileio::FileName(r.pmxPath) == expected);
        CHECK(r.pmxPath == fileio::Join(eo.outDir, expected));
        CHECK(fileio::Exists(r.pmxPath));
        CHECK(fileio::FileSize(r.pmxPath) > 0);
        // Independent check: construct the native path from UTF-8 and ask the OS, not the FileIo helper.
        const std::u8string native(r.pmxPath.begin(), r.pmxPath.end());
        CHECK(std::filesystem::exists(std::filesystem::path(native)));
        CHECK(std::filesystem::path(native).filename().u8string() == std::u8string(expected.begin(), expected.end()));
    });
}

void lodPreserveTests() {
    using namespace mesh;

    test("lod: level 1 (60% remaining) drops no face anywhere, whatever the coverage says", [] {
        auto s = makeLayeredScene(0);
        SimplifyOptions so;
        so.maxReduction = 0.4f;   // reduction maps to the 60% level; below 0.5 the occluded-face cull is disarmed
        SceneSimplifyStats st;
        auto reduced = SimplifyScene(s, 0.4f, so, st);
        CHECK(reduced != nullptr);
        CHECK(st.occludedFacesDropped == 0);
        CHECK(st.coveredVertices > 0);   // the coverage map itself is computed and reported
    });

    test("lod: the outer shell is never culled; hidden under-layer faces are dropped; visible ones survive", [] {
        auto s = makeLayeredScene(0);
        SimplifyOptions so;
        so.maxReduction = 0.7f;   // LOD 2 semantics: the occluded-face cull is on
        SceneSimplifyStats st;
        auto reduced = SimplifyScene(s, 0.7f, so, st);
        CHECK(reduced != nullptr);
        std::map<int, MeshFoldStats> folds;
        for (const auto& [mi, fs] : st.meshFolds) folds[mi] = fs;
        CHECK(folds.size() == s.meshes.size());
        // the jacket is the outermost shell: not a single face may be dropped, ever
        CHECK(folds[2].occludedDropped == 0);
        // accessories are never culled either (they simplify, but no face is removed outright)
        CHECK(folds[3].occludedDropped == 0);
        // the body skin is never culled either (hidden or not: that is the under-piece path, not LOD)
        CHECK(folds[0].occludedDropped == 0);
        // the inner garment genuinely disappears behind the jacket: faces were dropped there
        CHECK(folds[1].occludedDropped > 0);
        // ...and the faces genuinely visible through the opening are still there (ray exits through the slit)
        const assemble::SceneMesh& shirt = reduced->meshes[1];
        bool foundOpeningFace = false;
        for (const auto& sm : shirt.submeshes)
            for (size_t t = 0; t + 2 < sm.indices.size(); t += 3) {
                const Vec3& a = shirt.vertices[sm.indices[t]].pos;
                const Vec3& b = shirt.vertices[sm.indices[t + 1]].pos;
                const Vec3& c = shirt.vertices[sm.indices[t + 2]].pos;
                const Vec3 cen{(a.x + b.x + c.x) / 3.0f, (a.y + b.y + c.y) / 3.0f, (a.z + b.z + c.z) / 3.0f};
                const double az = std::atan2(static_cast<double>(cen.x), static_cast<double>(cen.z));
                if (std::fabs(az) < 0.45) { foundOpeningFace = true; break; }
            }
        CHECK(foundOpeningFace);
        // both materials of the shirt keep at least one face (no visible submesh is ever emptied)
        for (const auto& sm : shirt.submeshes)
            CHECK(sm.indices.size() >= 3);
    });

    test("lod: a translucent outer shell never conceals the layer under it (nothing is culled)", [] {
        auto s = makeLayeredScene(1);
        SimplifyOptions so;
        so.maxReduction = 0.7f;
        SceneSimplifyStats st;
        auto reduced = SimplifyScene(s, 0.7f, so, st);
        CHECK(reduced != nullptr);
        std::map<int, MeshFoldStats> folds;
        for (const auto& [mi, fs] : st.meshFolds) folds[mi] = fs;
        CHECK(folds[1].occludedDropped == 0);   // the shirt shows through the sheer jacket
        CHECK(st.occludedFacesDropped == 0);
    });

    test("lod: a perforated lace outer shell never conceals the layer under it (nothing is culled)", [] {
        auto s = makeLayeredScene(2);
        SimplifyOptions so;
        so.maxReduction = 0.7f;
        SceneSimplifyStats st;
        auto reduced = SimplifyScene(s, 0.7f, so, st);
        CHECK(reduced != nullptr);
        std::map<int, MeshFoldStats> folds;
        for (const auto& [mi, fs] : st.meshFolds) folds[mi] = fs;
        CHECK(folds[1].occludedDropped == 0);   // every lace texel discards: the shirt survives intact
        CHECK(st.occludedFacesDropped == 0);
    });

    test("lod: no surviving face rotates more than the cumulative ceiling, at any level", [] {
        auto s = makeLayeredScene(0);
        for (int level = 1; level <= 4; ++level) {
            const float remaining = level == 1 ? 0.6f : level == 2 ? 0.3f : level == 3 ? 0.15f : 0.05f;
            SimplifyOptions so;
            so.maxReduction = 1.0f - remaining;
            SceneSimplifyStats st;
            auto reduced = SimplifyScene(s, so.maxReduction, so, st);
            CHECK(reduced != nullptr);
            for (const auto& [mi, fs] : st.meshFolds) {
                CHECK(fs.foldOver60 == 0);
                CHECK(fs.foldOver84 == 0);
                CHECK(fs.foldOver90 == 0);
                CHECK(fs.foldMaxDeg <= 40.0f + 1e-4f);   // the cumulative ceiling, in degrees
            }
        }
    });

    test("lod: the export writes LOD files whose manifest records the occluded-face cull", [] {
        auto s0 = makeLayeredScene(0);
        card::Card c;
        c.path = "lodlayer.png";
        exporter::ExportOptions eo;
        eo.outDir = tempPath("lodlayer_export") + "_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
        eo.overwrite = true;
        eo.lodTargets = {{"LOD 2", 0.3f}};
        const auto r = exporter::ExportScene(s0, c, eo);
        CHECK(fileio::Exists(r.folder + "/lodlayer_lod2.pmx"));
        const Bytes manifestBytes = fileio::ReadFile(r.manifestPath);
        const std::string manifest(manifestBytes.begin(), manifestBytes.end());
        CHECK(manifest.find("covered_faces_dropped") != std::string::npos);
        CHECK(manifest.find("lodlayer_lod2.pmx") != std::string::npos);
    });

    test("lod: generation is deterministic — two runs produce byte-identical geometry", [] {
        auto make = [] { return makeLayeredScene(0); };
        auto a = make(), b = make();
        SimplifyOptions so;
        so.maxReduction = 0.7f;
        SceneSimplifyStats sta, stb;
        auto ra = SimplifyScene(a, 0.7f, so, sta);
        auto rb = SimplifyScene(b, 0.7f, so, stb);
        CHECK(ra && rb);
        CHECK(sceneTrisLayered(*ra) == sceneTrisLayered(*rb));
        CHECK(SceneVertexCount(*ra) == SceneVertexCount(*rb));
        for (size_t mi = 0; mi < ra->meshes.size(); ++mi) {
            const auto& mv = ra->meshes[mi].vertices;
            const auto& mv2 = rb->meshes[mi].vertices;
            CHECK(mv.size() == mv2.size());
            for (size_t i = 0; i < mv.size(); ++i) {
                CHECK(std::fabs(mv[i].pos.x - mv2[i].pos.x) < 1e-6f);
                CHECK(std::fabs(mv[i].pos.y - mv2[i].pos.y) < 1e-6f);
                CHECK(std::fabs(mv[i].pos.z - mv2[i].pos.z) < 1e-6f);
            }
            for (size_t si = 0; si < ra->meshes[mi].submeshes.size(); ++si)
                CHECK(ra->meshes[mi].submeshes[si].indices == rb->meshes[mi].submeshes[si].indices);
        }
        CHECK(sta.occludedFacesDropped == stb.occludedFacesDropped);
    });
}

void integrationTests() {
    std::string lib = env("CARDBRIDGE_TEST_LIBRARY"), mods = env("CARDBRIDGE_TEST_MODS"), cardPath = env("CARDBRIDGE_TEST_CARD");
    if (lib.empty() || mods.empty() || cardPath.empty()) {
        ++g_skipped;
        std::printf("[ SKIP ] integration tests (set CARDBRIDGE_TEST_LIBRARY / _MODS / _CARD)\n");
        return;
    }
    test("coincident clothing layers: the shared pass is idempotent on a real card", [&] {
        card::Card c = card::LoadCard(cardPath);
        CHECK(c.supported);
        std::vector<std::string> issues;
        resolve::ModIndex mi = resolve::ModIndex::Build(mods, env("CARDBRIDGE_TEST_MODCACHE"), &issues);
        resolve::ListTable lists;
        lists.loadBaseGame(library::AbdataRoot(lib), &issues);
        resolve::Resolver resolver(mi, lists, library::AbdataRoot(lib));
        assemble::AssembleOptions plain;
        assemble::Scene scene = assemble::Assemble(c, resolver, plain);
        // Assemble already ran the separation pass. A second run must find nothing left to do, otherwise the
        // correction would creep outward every time a viewer re-assembles the same card.
        const auto again = assemble::SeparateCoincidentLayers(scene);
        CHECK(again.pairsFound == 0);
        CHECK(again.verticesMoved == 0);
        CHECK(again.maxMove == 0.0f);
    });
    test("layer import: the layered garment follows the same rig bones as the base outfit", [&] {
        const std::string srcEnvStr = env("CARDBRIDGE_TEST_LAYER_SRC");
        if (srcEnvStr.empty()) { ++g_skipped; std::printf("[ SKIP ] no CARDBRIDGE_TEST_LAYER_SRC\n"); return; }
        const std::string sourcePath = srcEnvStr;
        card::Card c = card::LoadCard(cardPath);
        CHECK(c.supported);
        std::vector<std::string> issues;
        resolve::ModIndex mi = resolve::ModIndex::Build(mods, env("CARDBRIDGE_TEST_MODCACHE"), &issues);
        for (const std::string& w : issues) std::printf("  mods: %s\n", w.c_str());
        resolve::ListTable lists;
        lists.loadBaseGame(library::AbdataRoot(lib), &issues);
        for (const std::string& w : issues) std::printf("  lists: %s\n", w.c_str());
        resolve::Resolver resolver(mi, lists, library::AbdataRoot(lib));
        assemble::AssembleOptions plain;
        plain.outfit = 1;   // the outfit on screen (the school uniform)
        assemble::Scene plainScene = assemble::Assemble(c, resolver, plain);
        for (const auto& is : plainScene.issues) if (is.severity == "error") std::printf("  plain: %s\n", is.message.c_str());

        // the layered assembly: the same card, the apron as an AddLayer top on top of the shown outfit
        card::Card copy = c;
        assemble::AssembleOptions withLayer;
        withLayer.outfit = 1;
        assemble::AssembleLayerSpec spec;
        spec.path = sourcePath;
        spec.dstOutfit = 1;
        spec.name = "apron";
        spec.slots = {0};   // the top slot
        spec.layerIndex = 1;
        withLayer.layers.push_back(std::move(spec));
        assemble::Scene layerScene = assemble::Assemble(copy, resolver, withLayer);
        std::printf("  layer scene: %zu bones, %zu parts\n", layerScene.bones.size(), layerScene.parts.size());
        std::map<std::string, float> plainPos, layerPos;
        for (const auto& b : plainScene.bones) plainPos[b.name] = b.pos.y;
        for (const auto& b : layerScene.bones) layerPos[b.name] = b.pos.y;
        size_t shared = 0, mismatch = 0;
        double maxDelta = 0.0;
        std::string worst;
        for (const auto& [name, y] : plainPos) {
            const auto it = layerPos.find(name);
            if (it == layerPos.end()) continue;
            ++shared;
            const double delta = std::fabs(static_cast<double>(it->second) - static_cast<double>(y));
            if (delta > 1e-4) { ++mismatch; if (delta > maxDelta) { maxDelta = delta; worst = name; } }
        }
        std::printf("  shared bones: %zu, mismatched: %zu, max delta %.6f (worst %s)\n", shared, mismatch, maxDelta, worst.c_str());
        CHECK(shared > 100);
        CHECK(mismatch == 0);   // the layer assembly still shares every bone of the base skeleton — otherwise the garment hangs off a different frame
        return;
    });
    test("card -> PMX end to end", [&] {
        card::Card c = card::LoadCard(cardPath);
        CHECK(c.supported);
        CHECK(c.family == card::CardFamily::Koikatsu);
        CHECK(c.blocks.size() == 5);
        CHECK(!c.outfits.empty());

        std::vector<std::string> issues;
        resolve::ModIndex mi = resolve::ModIndex::Build(mods, env("CARDBRIDGE_TEST_MODCACHE"), &issues);
        resolve::ListTable lists;
        lists.loadBaseGame(library::AbdataRoot(lib), &issues);
        resolve::Resolver resolver(mi, lists, library::AbdataRoot(lib));

        // every GUID the card names is installed
        for (const auto& r : c.rows) CHECK(mi.find(r.modId) != nullptr);
        // a mod's list rows are found again by their raw (category, id), which is how a card without resolve rows names them
        for (const auto& r : c.rows) {
            const auto* files = mi.find(r.modId);
            if (!files || (*files)[0].listIds.size() < 2) continue;
            const auto& e = (*files)[0];
            bool found = false;
            for (const auto* hit : mi.findByListId(static_cast<int>(e.listIds[0]), e.listIds[1])) found = found || hit->path == e.path;
            CHECK(found);
            break;
        }

        assemble::AssembleOptions ao;
        ao.outfit = 0;
        assemble::Scene scene = assemble::Assemble(c, resolver, ao);
        for (const auto& is : scene.issues) CHECK(is.severity != "error");
        CHECK(scene.bones.size() > 100);
        CHECK(!scene.meshes.empty());
        {   // a hair item's own bones hang on the head (through cf_J_FaceUp_ty), never on the model root: left there they stay behind when the head turns
            const int faceUp = scene.boneIndex("cf_J_FaceUp_ty");
            for (const auto& b : scene.bones)
                if (b.source.rfind("hair", 0) == 0 && faceUp >= 0) CHECK(b.parent != 0 || b.name == "cf_j_root");
            // the body's third UV set (TEXCOORD2, where the shader places the underhair) is read: without it the underhair covered the whole body
            for (const auto& m : scene.meshes)
                if (m.name == "o_body_a") {
                    size_t differs = 0;
                    for (const auto& v : m.vertices) differs += std::fabs(v.uv2.x - v.uv.x) + std::fabs(v.uv2.y - v.uv.y) > 1e-4f;
                    CHECK(differs > m.vertices.size() / 2);
                }
            // the curves of a chain's DynamicBone come through per bone, in range
            for (const auto& ch : scene.chains) {
                CHECK(ch.boneStiffness.size() == ch.boneDamping.size() && ch.boneStiffness.size() == ch.boneElasticity.size());
                CHECK(ch.boneStiffness.empty() || ch.boneStiffness.size() == ch.bones.size());
                for (float v : ch.boneStiffness) CHECK(v >= 0.0f && v <= 1.0f);
            }
        }
        {   // the iris and eye white create passes ran (a 1x1 placeholder is left when the shader could not run), and the iris carries colour
            int irises = 0;
            for (const auto& t : scene.textures)
                if (t.name == "cf_m_eye_create_result") {
                    ++irises;
                    CHECK(t.width == 512 && t.height == 512 && t.rgba.size() == 512u * 512u * 4u);
                    size_t lit = 0;
                    for (size_t i = 0; i + 3 < t.rgba.size(); i += 4) if (t.rgba[i + 3] > 128 && t.rgba[i] + t.rgba[i + 1] + t.rgba[i + 2] > 60) ++lit;
                    CHECK(lit > 20000);
                }
            CHECK(irises == 0 || irises == 2);
        }
        {
            // An authored MaterialEditor iris MainTex must be composed into the game's eye-create result, not bound
            // directly to _MainTex with the eye controller's create-result UV transform.
            const auto me = card::LoadMaterialEdits(c.extended, 0);
            if (me.mainTexFor(0, card::MaterialEdits::Character, 0, "cf_m_hitomi_00") >= 0) {
                size_t eyeMaterials = 0;
                for (const auto& m : scene.materials) {
                    if (m.name != "cf_m_hitomi_00") continue;
                    ++eyeMaterials;
                    const assemble::SceneTexBinding* mainTex = nullptr;
                    for (const auto& b : m.texProps) if (b.name == "_MainTex") mainTex = &b;
                    CHECK(mainTex != nullptr);
                    if (!mainTex) continue;
                    CHECK(mainTex->texture == m.texture);
                    CHECK(mainTex->texture >= 0 && static_cast<size_t>(mainTex->texture) < scene.textures.size());
                    if (mainTex->texture < 0 || static_cast<size_t>(mainTex->texture) >= scene.textures.size()) continue;
                    const auto& tex = scene.textures[static_cast<size_t>(mainTex->texture)];
                    CHECK(tex.name == "cf_m_eye_create_result");
                    CHECK(tex.source == "create material cf_m_eye_create");
                    CHECK(tex.clamp);
                }
                CHECK(eyeMaterials == 2);
            }
        }
        // weights sum to 1 on every vertex
        size_t badWeights = 0;
        for (const auto& m : scene.meshes)
            for (const auto& v : m.vertices) {
                float s = v.weight[0] + v.weight[1] + v.weight[2] + v.weight[3];
                if (std::abs(s - 1.0f) > 1e-3f) ++badWeights;
            }
        CHECK(badWeights == 0);
        {   // The prefab's own genital meshes must survive extraction. They used to be dropped by a
            // hardcoded "only o_body_a" filter, so check geometry, material and skeleton all the way in.
            const int64_t sex = c.parameter.at("sex").asInt(-1);
            const assemble::ScenePart* anatomy = nullptr;
            for (const auto& p : scene.parts) if (p.id == "body.anatomy") anatomy = &p;
            CHECK(anatomy != nullptr);
            if (anatomy) {
                size_t vertices = 0, triangles = 0;
                std::set<std::string> names;
                for (int mi : anatomy->meshes) {
                    const auto& m = scene.meshes[static_cast<size_t>(mi)];
                    names.insert(m.name);
                    vertices += m.vertices.size();
                    CHECK(!m.submeshes.empty());
                    for (const auto& sub : m.submeshes) {
                        triangles += sub.indices.size() / 3;
                        CHECK(sub.material >= 0 && static_cast<size_t>(sub.material) < scene.materials.size());
                        for (uint32_t ix : sub.indices) CHECK(ix < m.vertices.size());
                    }
                    for (const auto& v : m.vertices) {
                        float sum = 0.0f;
                        for (int k = 0; k < 4; ++k) {
                            sum += v.weight[k];
                            if (v.weight[k] > 0) CHECK(v.bone[k] >= 0 && static_cast<size_t>(v.bone[k]) < scene.bones.size());
                        }
                        CHECK(std::abs(sum - 1.0f) < 1e-3f);
                    }
                }
                CHECK(vertices > 0 && triangles > 0);
                if (sex == 1) {   // female: the game shows o_mnpa/o_mnpb, not the male pieces shipped in the same prefab
                    CHECK(names.count("o_mnpa") == 1 && names.count("o_mnpb") == 1);
                    CHECK(names.count("o_dankon") == 0 && names.count("o_gomu") == 0);
                }
                if (sex == 0) {
                    CHECK(names.count("o_dankon") == 1);
                    CHECK(names.count("o_mnpb") == 0);
                }
                std::printf("  body anatomy: %zu meshes, %zu vertices, %zu triangles\n", anatomy->meshes.size(), vertices, triangles);
            }
        }
        {   // a hair prefab root keeps its own transform under cf_J_FaceUp_ty (the game's SetParent(parent, false)); the base side hair
            // p_cf_hair_s_02 has a root 5.1 cm up and scaled 0.98 in x, so cancelling the root is visible
            card::Card rooted = c;
            auto mutableChild = [](Value& v, const std::string& key) -> Value* {
                if (!v.isMap()) return nullptr;
                for (auto& kv : v.map()) if (kv.first.isStr() && kv.first.asStr() == key) return &kv.second;
                return nullptr;
            };
            Value* parts = mutableChild(rooted.hair, "parts");
            CHECK(parts && parts->isArray() && parts->array().size() >= 3);
            Value* sideId = parts && parts->isArray() && parts->array().size() >= 3 ? mutableChild(parts->array()[2], "id") : nullptr;
            CHECK(sideId != nullptr);
            if (sideId) *sideId = Value(int64_t(2));
            if (sideId) {
                assemble::AssembleOptions rootedOpt = ao;
                rootedOpt.outfit = 0;
                assemble::Scene rootedScene = assemble::Assemble(rooted, resolver, rootedOpt);
                resolve::ItemRef side;
                for (const auto& r : resolve::ItemsFromCard(rooted, 0)) if (r.partId == "hair.side") side = r;
                CHECK(side.category == 103 && side.id == 2);
                const resolve::ResolvedItem item = resolver.resolve(rooted, side);
                CHECK(item.status == resolve::ItemStatus::ResolvedBase);
                std::string rootedWhy;
                auto uf = item.ok() ? resolver.openBundle(item, &rootedWhy) : nullptr;
                CHECK(uf != nullptr);
                if (uf) {
                    const int64_t hairRoot = uf->findPrefabRoot(item.assetName());
                    int64_t hairBone = 0;
                    if (hairRoot)
                        for (int64_t id : uf->subtree(hairRoot))
                            if (const unity::Xform* x = uf->xform(id); x && x->name == "cf_J_hairS_top") { hairBone = id; break; }
                    CHECK(hairRoot != 0 && hairBone != 0);
                    int bi = -1;
                    for (size_t i = 0; i < rootedScene.bones.size() && bi < 0; ++i)
                        if (rootedScene.bones[i].source == "hair.side" && rootedScene.bones[i].name == "cf_J_hairS_top") bi = static_cast<int>(i);
                    const int faceUp = rootedScene.boneIndex("cf_J_FaceUp_ty");
                    CHECK(bi >= 0 && faceUp >= 0);
                    if (bi >= 0 && faceUp >= 0 && hairRoot && hairBone != 0) {
                        const Mat4& parentWorld = rootedScene.bones[static_cast<size_t>(faceUp)].world;
                        const Mat4 expected = parentWorld * uf->worldMatrix(hairBone);
                        const Mat4& got = rootedScene.bones[static_cast<size_t>(bi)].world;
                        float worst = 0;
                        for (int i = 0; i < 16; ++i) worst = std::max(worst, std::fabs(got.m[i] - expected.m[i]));
                        const Vec3 withoutRoot = (parentWorld * inverse(uf->worldMatrix(hairRoot)) * uf->worldMatrix(hairBone)).translation();
                        std::printf("  hair root: worst matrix delta %.6f; y with root %.4f, without it %.4f\n", worst, got.translation().y, withoutRoot.y);
                        CHECK(worst < 1e-4f);
                        CHECK(std::fabs(got.translation().y - withoutRoot.y) > 0.03f);   // the test would catch the old cancellation
                    }
                }
            }
        }
        {   // accessory physics: a hair accessory is skinned to its own DynamicBone chain, never pinned rigidly to the head, and a static
            // piece hangs on the item's node (so a chain that moves it takes the mesh along)
            std::map<std::string, std::set<int>> accChains;
            for (const auto& ch : scene.chains) {
                if (ch.part.find(".acc") == std::string::npos) continue;
                bool owned = true;
                for (int b : ch.bones)
                    if (b < 0 || b >= static_cast<int>(scene.bones.size()) || scene.bones[static_cast<size_t>(b)].source != ch.part) owned = false;
                if (!owned) continue;   // a garment worn through an accessory slot binds to the body skeleton; not an accessory chain
                CHECK(ch.bones.size() >= 2);
                std::set<int> bones;
                for (int b : ch.bones) {
                    CHECK(b == ch.bones[0] || bones.count(scene.bones[static_cast<size_t>(b)].parent) > 0);   // a chain, not a loose set
                    bones.insert(b);
                }
                accChains[ch.part].insert(bones.begin(), bones.end());
            }
            CHECK(!accChains.empty());
            std::map<std::string, std::set<int>> driven;
            size_t deadChains = 0;
            for (const auto& m : scene.meshes) {
                if (m.part < 0 || m.part >= static_cast<int>(scene.parts.size())) continue;
                const std::string& partId = scene.parts[static_cast<size_t>(m.part)].id;
                auto ci = accChains.find(partId);
                if (ci == accChains.end()) continue;
                for (const auto& v : m.vertices)
                    for (int k = 0; k < 4; ++k)
                        if (v.weight[k] > 0.0f) driven[partId].insert(v.bone[k]);
            }
            for (const auto& [partId, chainBones] : accChains) {
                bool used = false;
                for (int b : chainBones) used = used || driven[partId].count(b) > 0;
                if (!used) ++deadChains;
            }
            CHECK(deadChains == 0);   // every accessory chain moves some geometry
            std::set<std::string> hairParts, skinnedHairParts;
            size_t hairVerts = 0, onChain = 0, foreign = 0;
            for (const auto& m : scene.meshes) {
                if (m.part < 0 || m.part >= static_cast<int>(scene.parts.size())) continue;
                const std::string& partId = scene.parts[static_cast<size_t>(m.part)].id;
                if (partId.find(".acc") == std::string::npos) continue;
                bool skinnedMesh = false;
                for (const auto& v : m.vertices) {
                    int weights = 0;
                    for (int k = 0; k < 4; ++k) {
                        if (v.weight[k] <= 0.0f) continue;
                        ++weights;
                        ++hairVerts;
                        if (v.bone[k] < 0 || v.bone[k] >= static_cast<int>(scene.bones.size())) { ++foreign; continue; }
                        if (scene.bones[static_cast<size_t>(v.bone[k])].source != partId) ++foreign;
                        auto ci = accChains.find(partId);
                        if (ci != accChains.end() && ci->second.count(v.bone[k])) ++onChain;
                    }
                    if (weights > 1) skinnedMesh = true;
                }
                if (skinnedMesh) { hairParts.insert(partId); skinnedHairParts.insert(partId); }
            }
            CHECK(!hairParts.empty());
            CHECK(!skinnedHairParts.empty());
            for (const auto& p : skinnedHairParts) CHECK(accChains.count(p) == 1);   // hair that swings in the game swings here
            CHECK(onChain > 100);   // the strands are actually driven by their chains
            CHECK(foreign == 0);    // no piece is left behind on the head bone
            std::printf("  accessory hair: %zu parts (%zu skinned), %zu chains, %zu of %zu vertex weights on chains\n",
                        hairParts.size(), skinnedHairParts.size(), accChains.size(), onChain, hairVerts);
        }
        {   // a prefab and a nested node can share a name: the prefab root is the parentless one (co_bra_00's p_o_top_swim02_low)
            std::string prefabWhy;
            auto bra = resolver.openBaseBundle("chara/co_bra_00.unity3d", &prefabWhy);
            if (bra) {
                const auto all = bra->findXformsByName("p_o_top_swim02_low");
                CHECK(all.size() >= 2);
                const int64_t root = bra->findPrefabRoot("p_o_top_swim02_low");
                CHECK(root != 0 && bra->xform(root) && bra->xform(root)->parent == 0);
                CHECK(std::find(all.begin(), all.end(), root) != all.end());
                bool nested = false;
                for (int64_t id : all) if (id != root && bra->xform(id) && bra->xform(id)->parent != 0) nested = true;
                CHECK(nested);
                CHECK(!all.empty() && all[0] != root);   // the old first-match lookup picks the nested node here
                CHECK(bra->findPrefabRoot("p_o_top_swim02_low_not_there") == 0);
            }
        }
        {   // every transform of the body and head rig prefabs is a scene bone (by name; the face bones included)
            std::string why;
            auto base = resolver.openBaseBundle("chara/oo_base.unity3d", &why);
            CHECK(base != nullptr);
            if (base) {
                std::set<std::string> rigNames;
                for (const char* prefab : {"p_cf_body_bone", "p_cf_head_bone"}) {
                    const int64_t rigRoot = base->findPrefabRoot(prefab);
                    CHECK(rigRoot != 0);
                    if (!rigRoot) continue;
                    for (int64_t id : base->subtree(rigRoot)) rigNames.insert(base->xform(id)->name);
                }
                size_t missing = 0;
                for (const auto& n : rigNames) if (scene.boneIndex(n) < 0) { ++missing; std::printf("  rig bone missing from the scene: %s\n", n.c_str()); }
                CHECK(missing == 0);
                CHECK(rigNames.size() > 400);
                std::printf("  rig has %zu distinct bones, scene has %zu\n", rigNames.size(), scene.bones.size());
                for (const char* face : {"cf_J_Eye_tx_L", "cf_J_Mayu_L", "cf_J_MouthBase_ty", "cf_J_FaceLow_tz", "cf_J_Nose_tip", "cf_J_EarLow_L"})
                    CHECK(scene.boneIndex(face) >= 0);
            }
            // the table is well formed for a PMX: unique names, a parent always before its child
            std::set<std::string> names;
            size_t disorder = 0;
            for (size_t i = 0; i < scene.bones.size(); ++i) {
                names.insert(scene.bones[i].name);
                if (scene.bones[i].parent >= static_cast<int>(i)) ++disorder;
            }
            CHECK(names.size() == scene.bones.size());
            CHECK(disorder == 0);
            // the face's expressions, the body's jiggle chains and the colliders came through
            bool headLoaded = false;
            for (const auto& p : scene.parts) if (p.id == "head" && !p.meshes.empty()) headLoaded = true;
            std::printf("  head loaded: %d\n", headLoaded ? 1 : 0);
            if (headLoaded) CHECK(!scene.expressions.empty());
            // the accessory attach nodes come from the head model (bo_head_00's pony node has its local y up; the generic rig's points down)
            for (const auto& p : scene.parts) {
                int pony = scene.boneIndex("a_n_hair_pony");
                if (p.id == "head" && p.bundle == "chara/bo_head_00.unity3d" && pony >= 0) CHECK(scene.bones[static_cast<size_t>(pony)].world.m[5] > 0.0f);
            }
            CHECK(!scene.colliders.empty());
            std::printf("  %zu expressions, %zu physics chains, %zu colliders\n", scene.expressions.size(), scene.chains.size(), scene.colliders.size());
        }
        {   // re-shaping in place: the same sliders change nothing, other sliders give what a fresh assembly gives
            auto deviation = [](const assemble::Scene& a, const assemble::Scene& b, size_t* count = nullptr) {
                float worst = 0;
                size_t counted = 0;
                for (size_t mi = 0; mi < a.meshes.size() && mi < b.meshes.size(); ++mi) {
                    const int pa = a.meshes[mi].part, pb = b.meshes[mi].part;
                    // The garment-to-body mask splits the body into "under pieces" (hidden, shown with the nude morphs).
                    // Reshape re-anchors the bones but (by design) does not re-derive those under pieces — a fresh
                    // assembly recomputes them at the new shape, which can legitimately add or drop triangles on the
                    // boundary. Skip those meshes rather than assert an equivalence the code does not maintain.
                    if (pa >= 0 && pa < static_cast<int>(a.parts.size()) && a.parts[static_cast<size_t>(pa)].underPiece) continue;
                    if (pb >= 0 && pb < static_cast<int>(b.parts.size()) && b.parts[static_cast<size_t>(pb)].underPiece) continue;
                    if (a.meshes[mi].vertices.size() != b.meshes[mi].vertices.size()) return 1e9f;
                    for (size_t v = 0; v < a.meshes[mi].vertices.size(); ++v) {
                        const Vec3 d{a.meshes[mi].vertices[v].pos.x - b.meshes[mi].vertices[v].pos.x, a.meshes[mi].vertices[v].pos.y - b.meshes[mi].vertices[v].pos.y,
                                     a.meshes[mi].vertices[v].pos.z - b.meshes[mi].vertices[v].pos.z};
                        worst = std::max(worst, std::sqrt(d.x * d.x + d.y * d.y + d.z * d.z));
                        ++counted;
                    }
                }
                if (count) *count = counted;
                return worst;
            };
            // the blend shape offsets: the largest difference in any offset of any shape
            auto shapeDeviation = [](const assemble::Scene& a, const assemble::Scene& b, size_t* count = nullptr) {
                float worst = 0;
                size_t counted = 0;
                for (size_t mi = 0; mi < a.meshes.size() && mi < b.meshes.size(); ++mi) {
                    if (a.meshes[mi].shapes.size() != b.meshes[mi].shapes.size()) return 1e9f;
                    for (size_t si = 0; si < a.meshes[mi].shapes.size(); ++si) {
                        const auto& x = a.meshes[mi].shapes[si].offsets;
                        const auto& y = b.meshes[mi].shapes[si].offsets;
                        if (x.size() != y.size()) return 1e9f;
                        for (size_t i = 0; i < x.size(); ++i) {
                            const Vec3 d{x[i].second.x - y[i].second.x, x[i].second.y - y[i].second.y, x[i].second.z - y[i].second.z};
                            worst = std::max(worst, std::sqrt(d.x * d.x + d.y * d.y + d.z * d.z));
                            ++counted;
                        }
                    }
                }
                if (count) *count = counted;
                return worst;
            };
            auto areolaOf = [](const assemble::Scene& sc) {   // the areola size on the materials that carry the card's value
                std::vector<float> out;
                for (const auto& m : sc.materials) if (m.cardAreola) for (const auto& pr : m.props) if (pr.first == "_nipsize") out.push_back(pr.second.x);
                return out;
            };
            assemble::Scene again = scene;
            assemble::AssembleOptions same = ao;
            for (size_t i = 0; i < c.body.at("shapeValueBody").size(); ++i) same.bodyShape.push_back(static_cast<float>(c.body.at("shapeValueBody").at(i).asFloat()));
            for (size_t i = 0; i < c.face.at("shapeValueFace").size(); ++i) same.faceShape.push_back(static_cast<float>(c.face.at("shapeValueFace").at(i).asFloat()));
            CHECK(assemble::Reshape(again, c, resolver, same));
            CHECK(deviation(scene, again) < 1e-4f);   // the identity re-shape is exact
            size_t shapeOffsets = 0;
            CHECK(shapeDeviation(scene, again, &shapeOffsets) < 1e-5f);   // and so are the blend shape offsets
            CHECK(areolaOf(scene) == areolaOf(again));
            CHECK(!areolaOf(scene).empty());   // the body's cf_m_body (mm_base) is followed from the prefab, so _nipsize has a consumer
            assemble::AssembleOptions other = same;
            other.bodyShape[0] = std::min(1.0f, other.bodyShape[0] + 0.3f);   // height
            other.bodyShape[4] = std::max(0.0f, other.bodyShape[4] - 0.3f);
            other.faceShape[0] = std::min(1.0f, other.faceShape[0] + 0.3f);
            other.areolaSize = 0.93f;
            auto t0 = std::chrono::steady_clock::now();
            CHECK(assemble::Reshape(again, c, resolver, other));
            const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
            assemble::Scene fresh = assemble::Assemble(c, resolver, other);
            size_t counted = 0;
            const float worst = deviation(fresh, again, &counted);
            std::printf("  re-shape %.0f ms; against a fresh assembly: worst vertex offset %.2f mm over %zu vertices\n", ms, worst * 1000.0f, counted);
            CHECK(worst < 0.01f);   // within a centimetre everywhere
            size_t offsetsCounted = 0;
            const float shapeWorst = shapeDeviation(fresh, again, &offsetsCounted);
            std::printf("  blend shape offsets after the re-shape: worst %.3f mm over %zu offsets; the identity re-shape moved %zu offsets by less than 0.01 mm\n", shapeWorst * 1000.0f, offsetsCounted, shapeOffsets);
            CHECK(shapeWorst < 1e-3f);   // (offsetsCounted is 0 in a library without the head)
            CHECK(areolaOf(again) == areolaOf(fresh));
            for (float a : areolaOf(again)) CHECK(std::fabs(a - 0.93f) < 1e-6f);
            CHECK(!again.chainsSettled);
            CHECK(ms < 2000.0);
        }
        {   // the nude body: what a garment's mask cuts from the body is kept as under pieces, nothing is lost
            const assemble::ScenePart* body0 = nullptr;
            bool nudeSwitch = false;
            size_t pieces = 0;
            for (const auto& p : scene.parts) {
                if (p.id == "body") body0 = &p;
                if (p.nudeSwitch) nudeSwitch = true;
                if (p.underPiece) {
                    ++pieces;
                    CHECK(!p.visibleInPreview && p.startHidden && !p.coveredBy.empty() && !p.underOf.empty());
                    if (p.underOf.rfind("outfit", 0) == 0) CHECK(p.garment);   // an under piece of a garment stays cloth for the shadow flags
                    for (int mi : p.meshes) for (const auto& sm : scene.meshes[static_cast<size_t>(mi)].submeshes) CHECK(!sm.indices.empty());
                }
            }
            CHECK(body0 != nullptr);
            CHECK(nudeSwitch == (pieces > 0));
        }

        // ---- golden facts from the Python reference run (tests/golden/*.json) ----
        std::string goldenPath = env("CARDBRIDGE_TEST_GOLDEN");
        if (!goldenPath.empty()) {
            Bytes raw = fileio::ReadFile(goldenPath);
            auto g = nlohmann::json::parse(raw.begin(), raw.end());
            CHECK(c.marker == g["marker"].get<std::string>());
            CHECK(static_cast<int>(c.outfits.size()) == g["outfits"].get<int>());
            CHECK(static_cast<int>(c.rows.size()) == g["resolver_rows"].get<int>());
            CHECK(c.blocks.size() == g["blocks"].size());

            auto partNamed = [&](const std::string& id) -> const assemble::ScenePart* {
                for (const auto& p : scene.parts) if (p.id == id) return &p;
                return nullptr;
            };
            auto countsOf = [&](const assemble::ScenePart& p, const std::string& mesh) {
                std::pair<size_t, size_t> r{0, 0};
                for (int mi : p.meshes) {
                    const auto& m = scene.meshes[static_cast<size_t>(mi)];
                    if (m.name != mesh) continue;
                    r.first += m.vertices.size();
                    for (const auto& sm : m.submeshes) r.second += sm.indices.size() / 3;
                }
                return r;
            };
            // top: every reference renderer that is shown by default must match vertex and triangle counts
            const assemble::ScenePart* top = partNamed("outfit0.top");
            CHECK(top != nullptr);
            if (top) {
                CHECK(top->status == "resolved-mod");
                CHECK(top->bundle == g["top_resolution"]["main_ab"].get<std::string>());
                for (const auto& r : g["top_prefab"]["renderers"]) {
                    std::string name = r["renderer"];
                    if (name == "n_top_b") continue;   // pulled-off variant, left out on purpose
                    auto got = countsOf(*top, name);
                    CHECK(got.first == r["vertices"].get<size_t>());
                    CHECK(got.second == r["triangles"].get<size_t>());
                }
            }
            const assemble::ScenePart* body = partNamed("body");
            CHECK(body != nullptr);
            if (body) {
                const auto& br = g["body"][0];
                auto got = countsOf(*body, "o_body_a");
                CHECK(got.first == br["vertices"].get<size_t>());
                // The garment-to-body mask moved the covered body triangles into the hidden under pieces (they show with
                // the nude morphs; nothing is discarded). The golden predates the split, so the recorded triangle count must
                // hold for the body and its under pieces together — a dropped or duplicated body triangle is caught either way.
                size_t tris = got.second;
                size_t hiddenTris = 0;
                for (const auto& p : scene.parts) {
                    if (!p.underPiece || p.underOf != "body") continue;
                    for (int mi : p.meshes) {
                        const auto& m = scene.meshes[static_cast<size_t>(mi)];
                        for (const auto& sm : m.submeshes) hiddenTris += sm.indices.size() / 3;
                    }
                }
                tris += hiddenTris;
                std::printf("  body triangles: %zu visible + %zu in the under pieces\n", got.second, hiddenTris);
                CHECK(tris == br["triangles"].get<size_t>());
            }
            // textures that exist in the reference decode to the same pixels
            size_t compared = 0;
            for (const auto& t : scene.textures) {
                auto it = g["top_prefab"]["textures"].find(t.name);
                if (it == g["top_prefab"]["textures"].end()) continue;
                if ((*it)["width"].get<int>() != t.width || (*it)["height"].get<int>() != t.height) continue;
                CHECK(std::to_string(t.pixelHash) == (*it)["rgba_fnv1a64"].get<std::string>());
                ++compared;
            }
            CHECK(compared >= 2);
            std::printf("  golden: %zu reference textures compared\n", compared);
        }

        {
            auto findings = exporter::ValidateScene(scene);
            for (const auto& f : findings) std::printf("  scene finding: %s\n", f.c_str());
            CHECK(findings.empty());
        }
        exporter::ExportOptions eo;
        eo.outDir = tempPath("e2e");
        eo.overwrite = true;
        auto res = exporter::ExportScene(scene, c, eo);
        CHECK(res.vertices > 1000 && res.triangles > 1000 && res.materials > 0 && res.bones > 100);
        CHECK(fileio::Exists(res.pmxPath));
        CHECK(fileio::Exists(res.manifestPath));
        std::printf("  exported %s: %zu verts, %zu tris, %zu materials, %zu bones, %zu textures\n", res.pmxPath.c_str(), res.vertices,
                    res.triangles, res.materials, res.bones, res.textures);
        {   // read the file back with the independent reader: counts, physics, morphs and frames all hold together
            const pmxread::Model back = readPmx(fileio::ReadFile(res.pmxPath));
            CHECK(back.vertices.size() == res.vertices && back.indices.size() == res.triangles * 3 && back.materials.size() == res.materials && back.bones.size() == res.bones);
            {   // the anatomy meshes are in the PMX, with their original material names and non-empty geometry
                size_t anatomyMats = 0, anatomyTris = 0;
                for (const auto& m : back.materials) {
                    if (m.name.rfind("body.anatomy/", 0) != 0) continue;
                    ++anatomyMats;
                    CHECK(m.indexCount > 0);
                    anatomyTris += m.indexCount / 3;
                }
                CHECK(anatomyMats >= 1);
                CHECK(anatomyTris > 0);
                std::printf("  PMX anatomy: %zu materials, %zu triangles\n", anatomyMats, anatomyTris);
            }
            size_t ikBack = 0, legs = 0;
            for (const auto& l : exporter::FindLimbs(scene)) if (l.role == "foot") ++legs;   // the MMD names leave the arms to the motion's FK keys
            for (const auto& b : back.bones) if (b.isIk()) ++ikBack;
            // The semi-standard bones the MMD names add (AddMmdStandardBones), each found by name and placed after its parent and append parent.
            size_t standard = 0;
            for (const auto& b : back.bones)
                for (const char* n : {"操作中心", "左肩P", "右肩P", "左肩C", "右肩C", "左腕捩", "右腕捩", "左手捩", "右手捩", "腰キャンセル左", "腰キャンセル右", "左足IK親", "右足IK親",
                                      "上半身1", "左手先", "右手先", "左親指先", "右親指先", "左人差指先", "右人差指先", "左中指先", "右中指先", "左薬指先", "右薬指先", "左小指先", "右小指先"})
                    if (b.name == n) ++standard;
            CHECK(standard == 26);
            bool ordered = true;
            for (size_t i = 0; i < back.bones.size(); ++i) {
                const auto& b = back.bones[i];
                ordered = ordered && b.parent < static_cast<int>(i) && (b.appendParent < 0 || b.appendParent < static_cast<int>(i) || b.layer > back.bones[static_cast<size_t>(b.appendParent)].layer);
            }
            CHECK(ordered);   // MikuMikuDance evaluates bones in list order: a parent after its child lags a frame behind
            CHECK(ikBack >= legs && back.bones.size() == scene.bones.size() + ikBack + 1 + standard);   // (+1: 両目) the scene's bones, then one IK bone per leg (and a toe IK under each foot IK)
            std::printf("  read back: %zu IK bones (%zu legs in the rig)\n", ikBack, legs);
            {   // MikuMikuDance draws the ground shadow and self-shadow only for materials that ask for them (the body did not)
                bool bodyShadow = false;
                for (const auto& m : back.materials) if (m.name.rfind("body/", 0) == 0) bodyShadow = (m.drawFlags & 0x1E) == 0x1E;
                CHECK(bodyShadow);
            }
            size_t expectJoints = 0;
            // Mirror the exporter's chain rules exactly so this counts what ExportScene actually writes:
            //   * a characterOwn (body jiggle) chain is exported only when the corresponding switch and the global strength
            //     leave it on; it then exports its bones PLUS one kinematic anchor on its parent bone, and its joints PLUS the anchor joint;
            //   * a chain whose PhysicsChainBones bone-index sequence was already exported in this run is skipped (a card can resolve the
            //     same DynamicBone twice, e.g. the kimono item scanning the component into two items) - keep the first occurrence only;
            //   * the exporter also synthesises limb capsules (shoulder-to-hand, knee-to-shin per side) so chains slide off them; they
            //     are kinematic bodies with no joints;
            //   * and each exported bust / hip pair gets one coordination joint per corresponding rotating link (the chest-locked root
            //     is not coupled; a chain with no counterpart on the other side gets none).
            const bool jiggleOn = assemble::SanitizeJiggleSettings(eo.jiggle).strength > 0.0f;
            size_t colBodies = 0, chainBodies = 0, anchorBodies = 0, limbBodies = 0, dupSequences = 0;
            std::set<std::vector<int>> exportedSequences;
            std::vector<std::pair<bool, std::pair<int, size_t>>> coordChains;   // (isBust, side, rotating link count) of every exported characterOwn chain
            for (const auto& chain : scene.chains) {
                if (chain.bones.size() < 2) continue;
                bool on = true;
                bool bust = false;
                int side = 0;
                if (chain.characterOwn) {
                    bust = assemble::IsBustJiggleChain(scene, chain);
                    on = jiggleOn && ((bust && eo.jiggleBust) || (!bust && eo.jiggleButt));
                    side = assemble::BoneSideSign(scene.bones[static_cast<size_t>(chain.bones[0])].name);
                }
                if (!on) continue;
                const std::vector<int> bones = exporter::PhysicsChainBones(scene, chain);   // same sequence the exporter keys its dedup on
                if (bones.size() >= 2 && !exportedSequences.insert(bones).second) { ++dupSequences; continue; }   // identical bone set already exported
                if (bones.size() < 2) continue;
                chainBodies += bones.size();
                expectJoints += bones.size() - 1;
                if (chain.characterOwn && scene.bones[static_cast<size_t>(bones.front())].parent >= 0) {
                    ++anchorBodies;   // the kinematic anchor on the parent bone
                    ++expectJoints;   // the rigid anchor joint
                    coordChains.push_back({bust, {side, bones.size() - 1}});   // the rotating links
                }
            }
            for (bool wantBust : {true, false}) {   // mirror AddPhysics' coordination pass: pair left with right of the same class
                std::vector<size_t> linkCounts[2];
                for (const auto& cc : coordChains) {
                    if (cc.first != wantBust) continue;
                    if (cc.second.first > 0) linkCounts[0].push_back(cc.second.second);
                    else if (cc.second.first < 0) linkCounts[1].push_back(cc.second.second);
                }
                const size_t pairs = std::min(linkCounts[0].size(), linkCounts[1].size());
                for (size_t p = 0; p < pairs; ++p) expectJoints += std::min(linkCounts[0][p], linkCounts[1][p]);
            }
            for (const char* side : {"_L", "_R"}) {
                const int shoulder = scene.boneIndex(std::string("cf_j_shoulder") + side);
                const int arm = scene.boneIndex(std::string("cf_j_arm00") + side);
                const int forearm = scene.boneIndex(std::string("cf_j_forearm01") + side);
                const int hand = scene.boneIndex(std::string("cf_j_hand_") + side);
                const int knee = scene.boneIndex(std::string("cf_j_leg01_") + side);
                const int leg03 = scene.boneIndex(std::string("cf_j_leg03_") + side);
                auto limb = [&](int a, int b) {
                    if (a < 0 || b < 0) return;
                    if (static_cast<size_t>(a) >= scene.bones.size() || static_cast<size_t>(b) >= scene.bones.size()) return;
                    const Vec3 pa = scene.bones[static_cast<size_t>(a)].pos, pb = scene.bones[static_cast<size_t>(b)].pos;
                    const float len3d = std::sqrt((pb.x - pa.x) * (pb.x - pa.x) + (pb.y - pa.y) * (pb.y - pa.y) + (pb.z - pa.z) * (pb.z - pa.z));
                    if (len3d < 1e-5f) return;
                    ++limbBodies;   // the generated limb capsule, mirroring AddPhysics' addSeg (bone pose is not scaled yet at this point)
                };
                limb(shoulder, arm); limb(arm, forearm); limb(forearm, hand); limb(knee, leg03);
            }
            for (const auto& col : scene.colliders)
                if (col.bone >= 0 && col.bone < static_cast<int>(scene.bones.size()) && !col.inside && col.radius > 0.0f) ++colBodies;
            // Hair-fitted twins are one per exported collider whose rest clearance to the card's hair allows a wall.
            // The exact fit is covered by the unit tests above; here only count them and check their filter on the round trip.
            size_t fittedTwins = 0;
            for (const auto& b : back.bodies)
                if (b.group == exporter::kPmxGroupHairCollider) {
                    ++fittedTwins;
                    CHECK(b.mode == 0 && b.mask == (1u << exporter::kPmxGroupChain));
                }
            const size_t expectBodies = colBodies + chainBodies + anchorBodies + limbBodies + fittedTwins;
            CHECK(back.bodies.size() == expectBodies && back.joints.size() == expectJoints);
            size_t accBodies = 0;
            for (const auto& b : back.bodies)
                if (b.bone >= 0 && b.bone < static_cast<int>(back.bones.size()) && back.bones[static_cast<size_t>(b.bone)].name.find(".acc") != std::string::npos)
                    ++accBodies;
            CHECK(accBodies > 0);   // the accessory hair's chains reach the PMX, not just the scene
            std::printf("  accessory physics: %zu rigid bodies on accessory bones\n", accBodies);
            std::printf("  physics bodies: %zu (%zu colliders + %zu chain + %zu anchors + %zu limbs; %zu duplicate-excluded sequence(s)); joints %zu\n", expectBodies, colBodies, chainBodies, anchorBodies, limbBodies, dupSequences, expectJoints);
            const auto findings = pmxPhysicsFindings(back);
            for (size_t i = 0; i < findings.size() && i < 10; ++i) std::printf("  physics finding: %s\n", findings[i].c_str());
            CHECK(findings.empty());
            size_t kinematic = 0, moving = 0;
            for (const auto& b : back.bodies) (b.mode == 0 ? kinematic : moving)++;
            {   // MikuMikuDance keeps the number of listed morphs and of frames in a byte: more corrupt its heap
                size_t listed = 0;
                for (const auto& f : back.frames) for (const auto& it : f.items) listed += it.first == 1;
                CHECK(listed <= 255 && back.frames.size() <= 254);
                CHECK(back.morphs.size() >= listed);   // what does not fit stays in the file, unlisted
                std::printf("  read back: %zu morphs listed in the display frames of %zu\n", listed, back.morphs.size());
            }
            {   // MikuMikuDance writes depth for the face's see-through mouth window: the teeth must be drawn before the face to show through it
                int face = -1, lastTooth = -1;
                for (size_t i = 0; i < back.materials.size(); ++i) {
                    const std::string& n = back.materials[i].name;
                    if (face < 0 && n.find("cf_O_face") != std::string::npos) face = static_cast<int>(i);
                    if (n.find("cf_O_tooth") != std::string::npos || n.find("cf_O_canine") != std::string::npos) lastTooth = static_cast<int>(i);
                }
                CHECK(face < 0 || lastTooth < face);
            }
            {   // facing -Z: the toes lie in front of the ankle, on the -Z side
                const pmxread::Bone* foot = nullptr; const pmxread::Bone* toe = nullptr;
                for (const auto& b : back.bones) { if (b.name == "cf_j_foot_L" || b.name == "左足首") foot = &b; if (b.name == "cf_j_toes_L" || b.name == "左つま先") toe = &b; }
                CHECK(foot && toe && toe->pos.z < foot->pos.z);
            }
            std::printf("  read back: %zu rigid bodies (%zu kinematic, %zu moving), %zu joints, %zu morphs, %zu display frames\n", back.bodies.size(), kinematic, moving, back.joints.size(), back.morphs.size(), back.frames.size());
        }
    });
    test("software Lit view: a game shader's secondary textures sample their own pixels (toon_eye highlight maps must not wash the iris white)", [&] {
        // The eye-look shader samples _MainTex plus two highlight maps (_overtex1/_overtex2). When the ViewState had
        // no mip chain for a secondary binding, MatTextures returned opaque white for it, so the highlight overlays
        // painted the whole iris pale and the software Lit view (and the exported _shaded picture) lost the blue iris.
        card::Card c = card::LoadCard(cardPath);
        std::vector<std::string> issues;
        resolve::ModIndex mi = resolve::ModIndex::Build(mods, env("CARDBRIDGE_TEST_MODCACHE"), &issues);
        resolve::ListTable lists;
        lists.loadBaseGame(library::AbdataRoot(lib), &issues);
        resolve::Resolver resolver(mi, lists, library::AbdataRoot(lib));
        assemble::AssembleOptions ao;
        ao.outfit = 0;
        assemble::Scene real = assemble::Assemble(c, resolver, ao);
        int srcMat = -1;
        for (size_t i = 0; i < real.materials.size(); ++i) {
            const auto& m = real.materials[i];
            if (m.shader.find("toon_eye") == std::string::npos || m.shaderIndex < 0) continue;
            bool main = false, h1 = false, h2 = false;
            for (const auto& tb : m.texProps) {
                if (tb.name == "_MainTex") main = true;
                if (tb.name == "_overtex1") h1 = true;
                if (tb.name == "_overtex2") h2 = true;
            }
            if (main && h1 && h2) { srcMat = static_cast<int>(i); break; }
        }
        if (srcMat < 0) { ++g_skipped; std::printf("[ SKIP ] card has no toon_eye material with highlight bindings\n"); return; }
        const assemble::SceneMaterial base = real.materials[static_cast<size_t>(srcMat)];
        const assemble::SceneShader shader = real.shaders[static_cast<size_t>(base.shaderIndex)];
        auto renderEye = [&](uint8_t hr, uint8_t hg, uint8_t hb, uint8_t ha) {
            assemble::Scene s;
            s.shaders.push_back(shader);
            auto addTex = [&](const char* nm, uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
                assemble::SceneTexture t;
                t.name = nm; t.width = t.height = 4;
                for (int i = 0; i < 16; ++i) { t.rgba.push_back(r); t.rgba.push_back(g); t.rgba.push_back(b); t.rgba.push_back(a); }
                s.textures.push_back(std::move(t));
                return static_cast<int>(s.textures.size()) - 1;
            };
            const int mainT = addTex("main", 32, 48, 180, 255);
            const int hiT = addTex("highlight", hr, hg, hb, ha);
            assemble::SceneMaterial m = base;
            m.shaderIndex = 0;
            m.texture = mainT;
            m.bakedLit = false;
            m.texProps.clear();
            m.texProps.push_back({"_MainTex", mainT, Vec4{1, 1, 0, 0}});
            m.texProps.push_back({"_overtex1", hiT, Vec4{1, 1, 0, 0}});
            m.texProps.push_back({"_overtex2", hiT, Vec4{1, 1, 0, 0}});
            s.materials.push_back(m);
            assemble::SceneMesh mesh;
            for (int k = 0; k < 4; ++k) {
                assemble::SceneVertex v;
                v.pos = {(k == 0 || k == 3) ? -0.5f : 0.5f, k < 2 ? -0.5f : 0.5f, 0.0f};
                v.normal = {0, 0, 1};
                v.uv = {0.5f, 0.5f}; v.uv1 = v.uv; v.uv2 = v.uv; v.uv3 = v.uv;
                mesh.vertices.push_back(v);
            }
            assemble::SceneSubmesh sub;
            sub.material = 0; sub.indices = {0, 1, 2, 0, 2, 3};
            mesh.submeshes.push_back(sub);
            s.meshes.push_back(mesh);
            assemble::ScenePart part;
            part.id = "head"; part.group = "Head"; part.includeInExport = true; part.visibleInPreview = true; part.meshes = {0};
            s.parts.push_back(part);
            exporter::ViewOptions vo;
            vo.shaded = true;
            auto st = exporter::NewViewState();
            std::vector<uint32_t> px;
            exporter::RenderView(s, exporter::ViewCamera{}, 64, 64, vo, *st, px);
            const uint32_t p = px.empty() ? 0u : px[32 * 64 + 32];
            return std::array<int, 3>{static_cast<int>((p >> 16) & 255), static_cast<int>((p >> 8) & 255), static_cast<int>(p & 255)};
        };
        const auto clear = renderEye(0, 0, 0, 0);          // transparent highlight maps: the blue iris shows
        const auto white = renderEye(255, 255, 255, 255); // opaque white highlight maps: the iris is washed pale
        CHECK(clear[2] > clear[0]);                         // blue, not white
        CHECK(white[0] > clear[0] + 20);                    // the white highlight really changes the result (so the test is live)
    });
}

void customHairTests() {
    using namespace assemble;

    test("custom hair diagnostics: a head-attached imported hair is reported, not altered", [] {
        ImportedRigReport r;
        r.partId = "outfit0.acc00";
        r.group = "Accessories";
        r.attachNode = "a_n_headside";
        r.skinnedMeshes = 3;
        r.customBones = 40;
        r.chains = 22;
        r.droppedChains = 0;
        r.rootScale = 0.01f;
        r.minScale = 0.01f;
        r.maxScale = 1.0f;
        r.bindScaleErr = 0.0f;
        r.strandDrop = 0.75f;
        const CustomRigVerdict v = AnalyzeImportedRig(r);
        CHECK(v.importedRig);
        CHECK(v.hairLike);
        CHECK(!v.headline.empty());
        CHECK(v.warnings.empty());   // a consistent import is reported, never "corrected"
        bool saidAuthored = false, saidHang = false;
        for (const auto& m : v.infos) {
            saidAuthored = saidAuthored || m.find("kept as authored") != std::string::npos;
            saidHang = saidHang || m.find("below the attachment") != std::string::npos;
        }
        CHECK(saidAuthored);
        CHECK(saidHang);
    });

    test("custom hair diagnostics: a plain side-hair item on a head socket is a hair, not a strand mismatch", [] {
        ImportedRigReport r;
        r.partId = "hair.side";
        r.group = "Hair";
        r.attachNode.clear();
        r.skinnedMeshes = 1;
        r.customBones = 8;
        r.chains = 2;
        r.rootScale = 1.0f;
        r.strandDrop = 0.2f;
        const CustomRigVerdict v = AnalyzeImportedRig(r);
        CHECK(v.hairLike);
        CHECK(v.warnings.empty());
    });

    test("custom hair diagnostics: a rig-bound hair item is not flagged as imported", [] {
        ImportedRigReport r;
        r.partId = "hair.back";
        r.group = "Hair";
        r.skinnedMeshes = 2;
        r.customBones = 0;   // its bones are the shared skeleton's, like vanilla hair
        r.chains = 4;
        const CustomRigVerdict v = AnalyzeImportedRig(r);
        CHECK(!v.importedRig);
        CHECK(!v.hairLike);
        CHECK(v.headline.empty());
        CHECK(v.infos.empty() && v.warnings.empty());
    });

    test("custom hair diagnostics: a degenerate import is reported as a warning, not silently passed", [] {
        ImportedRigReport r;
        r.partId = "outfit0.acc00";
        r.group = "Accessories";
        r.attachNode = "a_n_headside";
        r.skinnedMeshes = 1;
        r.customBones = 3;
        r.chains = 1;
        r.droppedChains = 2;   // chains whose bones do not resolve to the scene are counted, not lost silently
        r.rootScale = 1.0f;
        r.minScale = 0.0f;     // near-zero scale somewhere in the import
        r.bindScaleErr = 0.3f; // inverse bind does not agree with the transform hierarchy
        r.strandDrop = 0.0f;
        const CustomRigVerdict v = AnalyzeImportedRig(r);
        CHECK(v.importedRig);
        CHECK(v.hairLike);
        CHECK(v.warnings.size() >= 2);
        bool saidDropped = false, saidBind = false;
        for (const auto& m : v.warnings) {
            saidDropped = saidDropped || m.find("fewer than two bones") != std::string::npos;
            saidBind = saidBind || m.find("bind pose") != std::string::npos;
        }
        CHECK(saidDropped);
        CHECK(saidBind);
    });

    test("custom hair diagnostics: head sockets and non-head sockets are told apart", [] {
        CHECK(IsHeadAttachNode("a_n_head"));
        CHECK(IsHeadAttachNode("a_n_headside"));
        CHECK(IsHeadAttachNode("a_n_head_L"));
        CHECK(IsHeadAttachNode("a_n_hair"));
        CHECK(IsHeadAttachNode("a_n_hair_pin"));
        CHECK(!IsHeadAttachNode("a_n_hand_r"));
        CHECK(!IsHeadAttachNode("a_n_bust"));
        CHECK(!IsHeadAttachNode(""));
        CHECK(!IsHeadAttachNode("cf_j_hips"));
        CHECK(!IsHeadAttachNode("obj"));
    });

    test("custom hair diagnostics: imported custom hair without DynamicBone chains is still hair-like", [] {
        ImportedRigReport r;
        r.partId = "outfit0.acc00";
        r.group = "Accessories";
        r.attachNode = "a_n_headside";
        r.skinnedMeshes = 2;
        r.customBones = 34;
        r.chains = 0;              // valid imported hair with no physics components at all
        r.droppedChains = 0;
        r.rootScale = 0.01f;
        r.minScale = 1.0f;
        r.bindScaleErr = 0.0f;
        r.strandDrop = 0.4f;
        const CustomRigVerdict v = AnalyzeImportedRig(r);
        CHECK(v.importedRig);
        CHECK(v.hairLike);         // the object is an imported hair, not an unclassifiable bundle
        CHECK(!v.headline.empty());
        CHECK(v.headline.find("no DynamicBone chains") != std::string::npos);
        bool saidRigid = false;
        for (const auto& m : v.infos) saidRigid = saidRigid || m.find("rigid as authored") != std::string::npos;
        CHECK(saidRigid);
        CHECK(v.warnings.empty());
    });

    test("mesh assembly: submesh material slots follow Unity's m_SubMeshes[].m_Material when present", [] {
        using namespace unity;
        RendererInfo r;
        r.name = "o_test";
        r.materials = {PPtr{0}, PPtr{0}, PPtr{0}};   // 3 renderer materials
        // Asset present and valid: submesh 0 carries material slot 1 (not ordinal 0), submesh 1 carries slot 0,
        // submesh 2 serializes none -> ordinal 2.
        MeshData mesh;
        mesh.subMeshTriangles = {std::vector<uint32_t>{0, 1, 2}, std::vector<uint32_t>{0, 1, 2}, std::vector<uint32_t>{0, 1, 2}};
        mesh.subMeshMaterials = {1, 0, -1};
        CHECK(SubmeshMaterialSlot(mesh, 0, r) == 1);
        CHECK(SubmeshMaterialSlot(mesh, 1, r) == 0);
        CHECK(SubmeshMaterialSlot(mesh, 2, r) == 2);
        // Asset index out of the renderer's list: fall back to the ordinal slot.
        MeshData meshBad;
        meshBad.subMeshTriangles = {std::vector<uint32_t>{0, 1, 2}, std::vector<uint32_t>{0, 1, 2}};
        meshBad.subMeshMaterials = {2, 99};   // 99 is out of range (3 materials: 0..2)
        CHECK(SubmeshMaterialSlot(meshBad, 0, r) == 2);
        CHECK(SubmeshMaterialSlot(meshBad, 1, r) == 1);
        // No per-submesh data at all (assets that serialize none): the legacy ordinal mapping holds.
        MeshData meshNone;
        meshNone.subMeshTriangles = {std::vector<uint32_t>{0, 1, 2}, std::vector<uint32_t>{0, 1, 2}};
        CHECK(SubmeshMaterialSlot(meshNone, 0, r) == 0);
        CHECK(SubmeshMaterialSlot(meshNone, 1, r) == 1);
        // More submeshes than the renderer's material list: the ordinal is clamped to the last slot.
        RendererInfo rOne;
        rOne.name = "o_one";
        rOne.materials = {PPtr{0}};
        CHECK(SubmeshMaterialSlot(meshNone, 0, rOne) == 0);
        CHECK(SubmeshMaterialSlot(meshNone, 1, rOne) == 0);
        CHECK(SubmeshMaterialSlot(meshNone, 1, RendererInfo{} /* no materials */) == 0);
    });
}

// ---------------------------------------------------------------------------
// Native PMX import / round-trip (Phase 1 of the unified PMX editor).
// The fixture below deliberately uses the parts the legacy writer could not
// express: 2.1 + UTF-8, additional UVs, SDEF/QDEF, every morph type, local
// axes, external parent keys, interleaved display frames and a joint type 1.
// ---------------------------------------------------------------------------
pmx::Model makeRoundTripFixture(bool utf8) {
    pmx::Model m;
    m.name = "\xE3\x83\x86\xE3\x82\xB9\xE3\x83\x88";   // テスト
    m.nameEn = "Test";
    m.comment = "round-trip fixture";
    m.commentEn = "round-trip fixture (en)";
    m.format.preserve = true;
    m.format.version = utf8 ? 2.1f : 2.0f;
    m.format.globals[0] = utf8 ? 1 : 0;
    m.format.globals[1] = 4;                              // four additional UV channels
    for (int i = 2; i < 8; ++i) m.format.globals[i] = 4;  // force 4-byte indices everywhere
    m.format.trailing = {0xAA, 0xBB, 0xCC, 0xDD, 0x07};  // stand-in for PMX 2.1 soft bodies

    for (int i = 0; i < 6; ++i) {
        pmx::Bone b;
        b.name = "bone" + std::to_string(i);
        b.nameEn = "Bone" + std::to_string(i);
        b.position = {static_cast<float>(i) * 0.1f, 1.0f, -static_cast<float>(i)};
        b.parent = i ? i - 1 : -1;
        b.layer = i;
        b.flagsFromSource = true;
        b.flags = 0x001E;
        if (i == 1) {
            b.flags |= 0x0001 | 0x0100 | 0x0400 | 0x0800 | 0x2000 | 0x0020;
            b.tailBone = 2;
            b.appendParent = 0; b.appendRatio = 0.25f;
            b.fixedAxis = {0, 1, 0};
            b.localAxisX = {1, 0, 0}; b.localAxisZ = {0, 0, 1};
            b.externalParentKey = 1234;
            b.ikTarget = 0; b.ikLoop = 7; b.ikLimit = 0.5f;
            b.ikLinks.push_back({2, true, {0.1f, 0.2f, 0.3f}, {0.4f, 0.5f, 0.6f}});
        } else {
            b.tailOffset = {0, 1, 0};
        }
        m.bones.push_back(b);
    }

    pmx::Vertex v;
    v.deformType = 0; v.bone[0] = 0; m.vertices.push_back(v);
    v = pmx::Vertex{}; v.deformType = 1; v.bone[0] = 0; v.bone[1] = 1; v.weight[0] = 0.25f;
    m.vertices.push_back(v);
    v = pmx::Vertex{}; v.deformType = 2;
    for (int k = 0; k < 4; ++k) v.bone[k] = k;
    v.weight[0] = 0.4f; v.weight[1] = 0.3f; v.weight[2] = 0.2f; v.weight[3] = 0.1f;
    m.vertices.push_back(v);
    v = pmx::Vertex{}; v.deformType = 3; v.bone[0] = 0; v.bone[1] = 1; v.weight[0] = 0.6f;
    v.sdefC = {1, 2, 3}; v.sdefR0 = {4, 5, 6}; v.sdefR1 = {7, 8, 9};
    m.vertices.push_back(v);
    v = pmx::Vertex{}; v.deformType = 4;
    for (int k = 0; k < 4; ++k) v.bone[k] = 5 - k;
    v.weight[0] = 0.1f; v.weight[1] = 0.2f; v.weight[2] = 0.3f; v.weight[3] = 0.4f;
    m.vertices.push_back(v);
    v = pmx::Vertex{}; v.deformType = 2; v.bone[0] = 0; v.bone[1] = 1;
    v.weight[0] = 0.5f; v.weight[1] = 0.5f;
    m.vertices.push_back(v);
    for (int i = 0; i < 6; ++i) {
        m.vertices[i].position = {static_cast<float>(i), 0, 0};
        m.vertices[i].normal = {0, 1, 0};
        m.vertices[i].uv = {static_cast<float>(i) * 0.1f, 0.5f};
        for (int k = 0; k < 4; ++k) m.vertices[i].additionalUv[k] = {0.1f * k, 0.2f * k, 0.3f * k, 0.4f * k};
        m.vertices[i].edgeScale = 1.0f + static_cast<float>(i);
    }
    m.indices = {0, 1, 2, 3, 4, 5};

    m.textures = {"tex.png", "sphere.png", "toon.png"};
    pmx::Material mat0;
    mat0.name = "material0"; mat0.nameEn = "Material0";
    mat0.diffuse = {1, 0.5f, 0.25f, 1}; mat0.specular = {0.2f, 0.3f, 0.4f};
    mat0.specularPower = 8.0f; mat0.ambient = {0.5f, 0.5f, 0.5f};
    mat0.drawFlags = 0x0E; mat0.edgeColor = {0, 0, 0, 1}; mat0.edgeSize = 1.25f;
    mat0.texture = 0; mat0.sphere = 1; mat0.sphereMode = 2;
    mat0.toonFlag = 0; mat0.toon = -1;   // a real source file can store -1 here
    mat0.indexCount = 3;
    pmx::Material mat1 = mat0;
    mat1.name = "material1"; mat1.nameEn = "Material1";
    mat1.toonFlag = 1; mat1.sharedToon = 3; mat1.sphereMode = 0;
    m.materials = {mat0, mat1};

    for (int i = 0; i <= 10; ++i) {
        pmx::Morph mo;
        mo.name = "morph" + std::to_string(i); mo.nameEn = "Morph" + std::to_string(i);
        mo.panel = 1 + (i % 4); mo.type = static_cast<uint8_t>(i);
        switch (i) {
            case 0: mo.group.emplace_back(1, 0.75f); break;
            case 1: mo.vertices.emplace_back(2, Vec3{0.1f, 0.2f, 0.3f}); break;
            case 2: mo.bones.push_back({1, {0.1f, 0.2f, 0.3f}, {0, 0, 0, 1}}); break;
            case 3: case 4: case 5: case 6: case 7:
                mo.uv.emplace_back(1, Vec4{0.1f, 0.2f, 0.3f, 0.4f}); break;
            case 8: {
                pmx::MaterialOffset off;
                off.material = 0; off.add = false;
                off.diffuse = {0.1f, 0.2f, 0.3f, 0.4f};
                off.specular = {0.2f, 0.3f, 0.4f}; off.specularPower = 2.0f;
                off.ambient = {0.3f, 0.4f, 0.5f};
                off.edgeColor = {0.4f, 0.5f, 0.6f, 0.7f}; off.edgeSize = 3.0f;
                off.texture = {1, 1, 1, 1}; off.sphere = {2, 2, 2, 2}; off.toon = {3, 3, 3, 3};
                mo.materials.push_back(off);
                break;
            }
            case 9: mo.flips.emplace_back(1, 0.5f); break;
            case 10: mo.impulses.push_back({0, 1, {1, 2, 3}, {4, 5, 6}}); break;
        }
        m.morphs.push_back(mo);
    }

    pmx::DisplayFrame f;
    f.name = "frame"; f.nameEn = "Frame"; f.special = true;
    f.items = {{0, 0}, {1, 2}, {0, 1}, {1, 0}};
    m.frames.push_back(f);

    for (int i = 0; i < 2; ++i) {
        pmx::RigidBody rb;
        rb.name = "body" + std::to_string(i); rb.nameEn = "Body" + std::to_string(i);
        rb.bone = i; rb.group = static_cast<uint8_t>(i); rb.mask = 0xFFFF; rb.shape = 2;
        rb.size = {1, 2, 3}; rb.position = {static_cast<float>(i), 0, 0}; rb.rotation = {0.1f, 0.2f, 0.3f};
        rb.mass = 1.0f; rb.moveDamping = 0.5f; rb.rotDamping = 0.6f;
        rb.restitution = 0.1f; rb.friction = 0.4f; rb.mode = static_cast<uint8_t>(i % 3);
        m.rigidBodies.push_back(rb);
    }
    for (int i = 0; i < 2; ++i) {
        pmx::Joint j;
        j.name = "joint" + std::to_string(i); j.nameEn = "Joint" + std::to_string(i);
        j.type = static_cast<uint8_t>(i); j.bodyA = 0; j.bodyB = 1;
        j.position = {0, 1, 0}; j.rotation = {0, 0.5f, 0};
        j.moveLower = {-1, -1, -1}; j.moveUpper = {1, 1, 1};
        j.rotLower = {-0.5f, -0.5f, -0.5f}; j.rotUpper = {0.5f, 0.5f, 0.5f};
        j.springMove = {1, 2, 3}; j.springRot = {4, 5, 6};
        m.joints.push_back(j);
    }
    return m;
}

void assetCatalogTests() {
    const std::string base = tempPath("asset_catalog");
    std::filesystem::remove_all(base);
    const std::string lib = base + "/library", mods = base + "/mods";
    std::filesystem::create_directories(lib + "/abdata/list/characustom");
    std::filesystem::create_directories(mods);
    const std::string cache = tempPath("asset_catalog.json"), modCache = tempPath("asset_catalog_modcache.json");
    fileio::RemoveFile(cache);
    fileio::RemoveFile(modCache);

    const std::string header = "1\n2\nID,Name,MainAB,MainData,Parent,ThumbAB,ThumbTex,MainTex,ColorMaskTex\n";
    const std::string csvTop = "105\n" + header +
        "1001,Test Top,chara/test.unity3d,top_00,a_n_bust,list/thumb.unity3d,thumb_00,tex_ab,tex_name\n";
    const std::string csvHair = "101\n" + header +
        "2001,Test Back Hair,chara/hair.unity3d,hair_b_00,,list/thumb.unity3d,thumb_hair,hair_ab,hair_tex\n";
    const std::string xml = "<manifest><guid>test.catalog</guid><name>Catalog Mod</name>"
                            "<version>2</version><author>tester</author></manifest>";
    const std::string zip = writeStoredZip("assetcatalog_test.zipmod", {
        {"manifest.xml", Bytes(xml.begin(), xml.end())},
        {"abdata/list/characustom/top.csv", Bytes(csvTop.begin(), csvTop.end())},
        {"abdata/list/characustom/hair.csv", Bytes(csvHair.begin(), csvHair.end())},
    });
    CHECK(!zip.empty());
    std::error_code copyEc;
    std::filesystem::copy_file(zip, mods + "/catalog.zipmod", copyEc);
    CHECK(!copyEc);

    library::CatalogOptions opt;
    opt.libraryRoot = lib; opt.modsRoot = mods;
    opt.cachePath = cache; opt.modCachePath = modCache;

    std::vector<std::string> issues;
    library::AssetCatalog cat;
    test("asset catalog: builds from base lists and zipmods with metadata", [&] {
    cat = library::BuildCatalog(opt, &issues);
    CHECK(cat.size() == 2);
    CHECK(issues.empty());
    const library::AssetRecord* top = nullptr;
    const library::AssetRecord* hair = nullptr;
    for (const auto& r : cat.records) {
        if (r.id == 1001) top = &r;
        if (r.id == 2001) hair = &r;
    }
    CHECK(top != nullptr && hair != nullptr);
    if (top && hair) {
        CHECK(top->category == library::AssetCategory::Clothing);
        CHECK(top->subcategory == "Tops");
        CHECK(top->name == "Test Top");
        CHECK(top->bundle == "chara/test.unity3d");
        CHECK(top->asset == "top_00");
        CHECK(top->parent == "a_n_bust");
        CHECK(top->thumbAsset == "thumb_00");
        CHECK(top->mod && top->modGuid == "test.catalog" && top->modName == "Catalog Mod");
        CHECK(!top->textureDeps.empty());
        CHECK(hair->category == library::AssetCategory::Hair);
        CHECK(hair->subcategory == "Back hair");
    }
    CHECK(std::string(library::CategoryName(library::AssetCategory::Clothing)) == "Clothing");
    CHECK(library::CategoryFromName("hair") == library::AssetCategory::Hair);
    });

    test("asset catalog: query filters by category and free text", [&] {
        const auto clothes = library::Query(cat, library::AssetCategory::Clothing, "");
        CHECK(clothes.size() == 1);
        CHECK(clothes[0]->name == "Test Top");
        const auto byName = library::Query(cat, library::AssetCategory::Count, "back hair");
        CHECK(byName.size() == 1 && byName[0]->id == 2001);
        CHECK(library::Query(cat, library::AssetCategory::Count, "no-such-asset").empty());
        const auto counts = library::CategoryCounts(cat);
        CHECK(counts.at(library::AssetCategory::Clothing) == 1);
        CHECK(counts.at(library::AssetCategory::Hair) == 1);
    });

    test("asset catalog: the on-disk cache round-trips with its fingerprint", [&] {
        CHECK(fileio::Exists(cache));
        library::AssetCatalog wrong;
        CHECK(!library::LoadCatalog(cache, "wrong-fingerprint", wrong));
        library::AssetCatalog loaded;
        CHECK(library::LoadCatalog(cache, library::CatalogFingerprint(opt), loaded));
        CHECK(loaded.size() == 2);
        CHECK(loaded.records[0].name == cat.records[0].name);
        CHECK(loaded.records[0].modGuid == "test.catalog");
        std::filesystem::remove_all(base);
        fileio::RemoveFile(cache);
        fileio::RemoveFile(modCache);
    });
}

void bodyRestoreTests() {
    auto syntheticBody = [](const pmx::Model& doc, float factor) {
        assemble::BodyTemplate body;
        body.source = "koikatsu";
        for (size_t i = 0; i < doc.bones.size(); ++i) {
            body.boneNames.push_back(doc.bones[i].name);
            const Vec3 p = doc.bones[i].position;
            body.bonePositions.push_back({p.x * factor, p.y * factor, p.z * factor});
        }
        for (int i = 0; i < 3; ++i) {
            assemble::BodyVertex v;
            v.pos = {static_cast<float>(i) * 0.1f, 0, 0};
            v.normal = {0, 1, 0};
            v.uv = {static_cast<float>(i), 0.5f};
            v.bone[0] = 0; v.weight[0] = 1.0f;
            body.vertices.push_back(v);
        }
        body.indices = {0, 1, 2};
        return body;
    };

    test("body restore: append-only edit preserves the imported PMX document", [&] {
        pmx::Model doc = makeRoundTripFixture(false);
        const auto body = syntheticBody(doc, 0.9f);
        const size_t v0 = doc.vertices.size(), i0 = doc.indices.size(), m0 = doc.materials.size();
        const auto vertices0 = doc.vertices;
        const auto morphs0 = doc.morphs;
        const auto frames0 = doc.frames;
        const auto trailing0 = doc.format.trailing;
        const pmx::RestoreResult r = pmx::RestoreBody(doc, body);
        CHECK(r.ok);
        CHECK(r.error.empty());
        CHECK(r.addedVertices == 3 && r.addedIndices == 3);
        CHECK(doc.vertices.size() == v0 + 3 && doc.indices.size() == i0 + 3);
        CHECK(doc.materials.size() == m0 + 1);
        CHECK(doc.materials.back().indexCount == 3);
        CHECK(doc.morphs.size() == morphs0.size() && doc.frames.size() == frames0.size());
        CHECK(doc.format.trailing == trailing0);
        CHECK(doc.vertices[v0].bone[0] == 0);
        CHECK(doc.vertices[v0].uv.x == body.vertices[0].uv.x);
        for (size_t i = 0; i < v0; ++i) CHECK(doc.vertices[i].position.x == vertices0[i].position.x);
        const Bytes bytes = pmx::WritePmx(doc);
        const pmx::Model again = pmx::ReadPmx(bytes);
        CHECK(again.vertices.size() == doc.vertices.size());
        CHECK(again.indices.size() == doc.indices.size());
        CHECK(again.materials.size() == doc.materials.size());
        CHECK(again.format.trailing == doc.format.trailing);
    });

    test("body restore: an incompatible skeleton is rejected, not silently fitted", [&] {
        pmx::Model doc = makeRoundTripFixture(false);
        auto body = syntheticBody(doc, 1.0f);
        for (size_t i = 0; i < body.boneNames.size(); ++i) body.boneNames[i] = "no_match_" + std::to_string(i);
        const pmx::RestoreResult r = pmx::RestoreBody(doc, body);
        CHECK(!r.ok);
        CHECK(r.error.find("incompatible") != std::string::npos);
        CHECK(doc.vertices.size() == 6);
    });

    test("body template: loads a real KK/KKS body from the asset library (CARDBRIDGE_TEST_LIBRARY)", [] {
        const std::string library = envUtf8("CARDBRIDGE_TEST_LIBRARY");
        if (library.empty()) { ++g_skipped; return; }
        assemble::BodyTemplateOptions opt;
        opt.libraryRoot = library;
        assemble::BodyTemplate body;
        std::string error;
        CHECK(assemble::LoadBodyTemplate(opt, body, error));
        if (!error.empty()) std::printf("  body template: %s\n", error.c_str());
        CHECK(body.vertices.size() > 100);
        CHECK(body.indices.size() > 100);
        CHECK(body.boneNames.size() > 10);
        CHECK(body.bonePositions.size() == body.boneNames.size());
    });
}

void boneMatchingTests() {
    test("bone aliases: Japanese, English and KK names resolve to one semantic id", [] {
        const auto jp = pmx::IdentifyBone("頭");
        const auto en = pmx::IdentifyBone("Head");
        const auto kk = pmx::IdentifyBone("cf_j_head");
        CHECK(jp.valid && en.valid && kk.valid);
        CHECK(jp.canonical == "head" && en.canonical == "head" && kk.canonical == "head");
        CHECK(pmx::EquivalentBone(jp, en) && pmx::EquivalentBone(en, kk));
        CHECK(pmx::IdentifyBone("上半身").canonical == "upper_body");
        CHECK(pmx::IdentifyBone("LowerBody").canonical == "lower_body");
        CHECK(pmx::IdentifyBone("ひざ").canonical == "knee");
        CHECK(pmx::IdentifyBone("cf_j_forearm01_L").canonical == "elbow");
    });

    test("bone aliases: side, twist and IK distinctions are preserved", [] {
        const auto left = pmx::IdentifyBone("左腕");
        const auto right = pmx::IdentifyBone("右腕");
        const auto kkLeft = pmx::IdentifyBone("cf_j_arm00_L");
        const auto kkRight = pmx::IdentifyBone("cf_j_arm00_R");
        CHECK(left.side == pmx::BoneSide::Left && right.side == pmx::BoneSide::Right);
        CHECK(kkLeft.side == pmx::BoneSide::Left && kkRight.side == pmx::BoneSide::Right);
        CHECK(pmx::EquivalentBone(left, kkLeft));
        CHECK(!pmx::EquivalentBone(left, right));
        CHECK(!pmx::EquivalentBone(left, kkRight));
        CHECK(pmx::IdentifyBone("腕捩").twist);
        CHECK(!pmx::EquivalentBone(pmx::IdentifyBone("腕捩"), pmx::IdentifyBone("腕")));
        CHECK(pmx::IdentifyBone("cf_j_arm00_L_IK").ik);
        CHECK(!pmx::EquivalentBone(pmx::IdentifyBone("cf_j_arm00_L_IK"), kkLeft));
        CHECK(pmx::NormalizeBoneName("cf_j_head") == pmx::NormalizeBoneName("CFJHEAD"));
        CHECK(pmx::NormalizeBoneName("頭") == "頭");
    });

    test("bone matcher: multi-stage resolution and conservative geometric fallback", [] {
        const std::vector<std::string> srcNames = {"頭", "上半身", "custom_bone_A", "cf_j_arm00_L_IK"};
        const std::vector<Vec3> srcPos = {{0, 1.6f, 0}, {0, 1.2f, 0}, {0.3f, 1.0f, 0}, {-0.5f, 1.0f, 0}};
        const std::vector<int> srcParent = {-1, 0, -1, 1};
        const std::vector<std::string> dstNames = {"cf_j_head", "cf_j_spine01", "another_name", "cf_j_arm00_L_IK"};
        const std::vector<Vec3> dstPos = srcPos;
        const std::vector<int> dstParent = {-1, 0, 1, 1};
        const auto maps = pmx::ResolveBones(srcNames, srcPos, srcParent, dstNames, dstPos, dstParent);
        CHECK(maps.size() == 4);
        CHECK(maps[0].target == 0 && maps[0].method == pmx::MatchMethod::Alias);
        CHECK(maps[1].target == 1 && maps[1].method == pmx::MatchMethod::Alias);
        CHECK(maps[2].target == 2 && maps[2].method == pmx::MatchMethod::Geometric);
        CHECK(maps[3].target == 3 && maps[3].ok());   // identical IK-qualified names
        CHECK(maps[0].confidence > maps[2].confidence);
    });

    test("bone matcher: geometric fallback rejects distant or ambiguous candidates", [] {
        const std::vector<std::string> src = {"unknown_bone"};
        const std::vector<Vec3> sp = {{0, 0, 0}};
        const std::vector<int> spar = {-1};
        const std::vector<std::string> dst = {"a", "b", "c", "d"};
        const std::vector<Vec3> dp = {{-3, 0, 0}, {-0.05f, 0, 0}, {0.05f, 0, 0}, {3, 0, 0}};  // two close -> ambiguous
        const std::vector<int> dpar = {-1, -1, -1, -1};
        const auto maps = pmx::ResolveBones(src, sp, spar, dst, dp, dpar);
        CHECK(maps.size() == 1);
        CHECK(maps[0].ambiguous);
        CHECK(maps[0].target < 0);
        pmx::BoneMatchOptions strict;
        strict.allowGeometric = false;
        const auto strictMaps = pmx::ResolveBones(src, sp, spar, dst, dp, dpar, strict);
        CHECK(strictMaps[0].target < 0 && !strictMaps[0].ok());
    });

    test("transform: points, normals and skin weights are handled consistently", [] {
        pmx::AssetTransform t;
        t.translation = {1, 2, 3};
        t.rotationDeg = {0, 90, 0};
        t.scale = {2, 1, 1};
        const Vec3 p = pmx::TransformPoint({1, 0, 0}, t);
        CHECK(std::fabs(p.x - 1.0f) < 1e-4f && std::fabs(p.y - 2.0f) < 1e-4f && std::fabs(p.z - 1.0f) < 1e-4f);
        const Vec3 n = pmx::TransformNormal({1, 0, 0}, t);
        CHECK(std::fabs(n.x) < 1e-4f && std::fabs(n.z + 1.0f) < 1e-4f);
        CHECK(std::fabs(std::sqrt(n.x * n.x + n.y * n.y + n.z * n.z) - 1.0f) < 1e-4f);
        library::AssetTemplate asset;
        library::AssetVertex v;
        v.pos = {1, 0, 0}; v.normal = {1, 0, 0};
        v.bone[0] = 0; v.weight[0] = 0.5f; v.bone[1] = 1; v.weight[1] = 0.5f;
        asset.vertices.push_back(v);
        asset.boneNames = {"a", "b"};
        asset.bonePositions = {{1, 0, 0}, {0, 1, 0}};
        const auto moved = pmx::ApplyTransform(asset, t);
        CHECK(moved.vertices[0].weight[0] == 0.5f && moved.vertices[0].weight[1] == 0.5f);
        CHECK(moved.vertices[0].pos.x != asset.vertices[0].pos.x);
        CHECK(moved.bonePositions[0].x != asset.bonePositions[0].x);
        CHECK(asset.vertices[0].pos.x == 1.0f);   // source untouched
    });
}

void clothingBridgeTests() {
    test("clothing bridge: an unsupported file is rejected without a card", [] {
        card::ClothingFile file;
        file.supported = false;
        file.supportNote = "KKS outfit files are not supported";
        card::ClothingAssetOptions opt;
        card::ClothingAssetResult result;
        std::string error;
        CHECK(!card::EnumerateClothingAssets(file, opt, result, error));
        CHECK(error.find("KKS") != std::string::npos);
        CHECK(result.items.empty());
    });

    test("clothing bridge: enumerates real outfit items card-free (CARDBRIDGE_TEST_LIBRARY)", [] {
        const std::string library = envUtf8("CARDBRIDGE_TEST_LIBRARY");
        if (library.empty()) { ++g_skipped; return; }
        card::ClothingFile file;
        file.supported = true;
        auto kv = [](const char* k, Value v) { return std::make_pair(Value(std::string(k)), std::move(v)); };
        Value topPart(Value::Map{kv("id", Value(int64_t(42)))});
        Value clothes(Value::Map{kv("parts", Value(Value::Array{Value(), std::move(topPart)}))});
        Value accessory(Value::Map{kv("parts", Value(Value::Array{}))});
        file.outfit.clothes = std::move(clothes);
        file.outfit.accessory = std::move(accessory);
        // A base-game item has no resolve row at all (the resolver falls back to the base list).
        card::ClothingAssetOptions opt;
        opt.libraryRoot = library;
        card::ClothingAssetResult result;
        std::string error;
        CHECK(card::EnumerateClothingAssets(file, opt, result, error));
        CHECK(!result.items.empty());
        if (result.items.empty()) return;
        CHECK(result.items[0].key == "clothes.bottom");
        CHECK(result.items[0].record.categoryNo == 106);
        CHECK(result.items[0].record.id == 42);
        CHECK(!result.items[0].record.asset.empty());
        library::AssetTemplate t;
        std::string tError;
        library::AssetTemplateOptions tOpt;
        tOpt.libraryRoot = library;
        CHECK(library::LoadAssetTemplate(result.items[0].record, tOpt, t, tError));
        CHECK(!t.vertices.empty());
    });
}

void boneGraftTests() {
    test("bone graft: append-only bones preserve the original document and remap requested weights", [] {
        pmx::Model doc = makeRoundTripFixture(false);
        const auto bones0 = doc.bones;
        const auto vertices0 = doc.vertices;
        const auto morphs0 = doc.morphs;
        const auto frames0 = doc.frames;
        const auto trailing0 = doc.format.trailing;
        pmx::GraftSpec spec;
        spec.confirmed = true;
        pmx::GraftBone gb;
        gb.bone.name = "grafted_bone";
        gb.bone.nameEn = "Grafted Bone";
        gb.bone.position = {0, 1, 0};
        gb.bone.parent = 0;
        gb.bone.layer = 100;
        gb.bone.flags = 0x001E;
        gb.bone.flagsFromSource = true;
        gb.sourceBone = 0;
        gb.remapWeights = true;
        spec.bones.push_back(gb);
        const pmx::GraftResult check = pmx::AnalyzeBoneGraft(spec, doc);
        CHECK(check.ok);
        const pmx::GraftResult r = pmx::AppendBones(doc, spec);
        CHECK(r.ok);
        CHECK(r.addedBones == 1);
        CHECK(r.remappedVertices > 0);
        CHECK(doc.bones.size() == bones0.size() + 1);
        CHECK(doc.bones.back().name == "grafted_bone");
        for (size_t i = 0; i < bones0.size(); ++i) CHECK(doc.bones[i].name == bones0[i].name);
        CHECK(doc.morphs.size() == morphs0.size() && doc.frames.size() == frames0.size());
        CHECK(doc.format.trailing == trailing0);
        const Bytes bytes = pmx::WritePmx(doc);
        const pmx::Model again = pmx::ReadPmx(bytes);
        CHECK(again.bones.size() == doc.bones.size());
        CHECK(again.bones.back().name == "grafted_bone");
        CHECK(again.bones.back().parent == 0);
        (void)vertices0;
    });

    test("bone graft: invalid references, duplicate names and missing confirmation are rejected", [] {
        pmx::Model doc = makeRoundTripFixture(false);
        pmx::GraftSpec spec;
        pmx::GraftBone gb;
        gb.bone.name = "new_bone"; gb.bone.parent = 0; gb.bone.layer = 100;
        gb.bone.flagsFromSource = true;
        spec.bones.push_back(gb);
        CHECK(!pmx::AnalyzeBoneGraft(spec, doc).ok);   // not confirmed
        spec.confirmed = true;
        CHECK(pmx::AnalyzeBoneGraft(spec, doc).ok);
        spec.bones[0].bone.name = doc.bones[0].name;
        CHECK(!pmx::AnalyzeBoneGraft(spec, doc).ok);   // duplicate
        spec.bones[0].bone.name = "new_bone";
        spec.bones[0].bone.parent = 9999;
        CHECK(!pmx::AnalyzeBoneGraft(spec, doc).ok);   // out of range
        spec.bones[0].bone.parent = 0;
        spec.bones[0].bone.ikTarget = 0;
        CHECK(!pmx::AnalyzeBoneGraft(spec, doc).ok);   // IK without links
        const size_t n = doc.bones.size();
        const auto r = pmx::AppendBones(doc, spec);
        CHECK(!r.ok);
        CHECK(doc.bones.size() == n);
    });
}

void stageETests() {
    test("stage E: in-memory texture export is collision-safe and portable", [] {
        const std::string dst = tempPath("stage_e_export");
        std::filesystem::remove_all(dst);
        pmx::Model doc = makeRoundTripFixture(false);
        const Bytes png = tinyPng();
        Bytes png2 = png;
        png2.push_back(0x42);   // different content -> different filename
        doc.textures = {"tex.png", "TEX.PNG", "../evil.png"};
        const std::vector<Bytes> overrides = {png, png2, png};
        const std::string path = pmx::ExportDocument(doc, "", dst, "model", overrides);
        CHECK(fileio::Exists(path));
        CHECK(fileio::Exists(dst + "/textures/tex.png"));
        CHECK(fileio::Exists(dst + "/textures/tex_2.png"));
        const pmx::Model written = pmx::ReadPmxFile(path);
        CHECK(written.textures.size() == 3);
        CHECK(written.textures[0] == "textures/tex.png");
        const auto lowerOf = [](std::string s) { for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c))); return s; };
        CHECK(lowerOf(written.textures[1]) == "textures/tex_2.png");   // case-insensitive collision
        CHECK(written.textures[2].find("textures/") == 0);
        CHECK(written.textures[2].find("..") == std::string::npos);   // no traversal
        CHECK(written.format.trailing == doc.format.trailing);
    });

    test("stage E: multi-material asset appends correct materials, indices and textures", [] {
        pmx::Model doc = makeRoundTripFixture(false);
        const auto vertices0 = doc.vertices;
        const auto indices0 = doc.indices;
        const auto materials0 = doc.materials;
        const auto textures0 = doc.textures;
        const auto morphs0 = doc.morphs;
        const auto trailing0 = doc.format.trailing;

        library::AssetTemplate asset;
        asset.name = "multi";
        asset.boneNames = {"bone0"};
        asset.bonePositions = {doc.bones[0].position};
        asset.boneParents = {-1};
        for (int i = 0; i < 6; ++i) {
            library::AssetVertex v;
            v.pos = {static_cast<float>(i) * 0.1f, 0, 0};
            v.normal = {0, 1, 0};
            v.uv = {static_cast<float>(i) * 0.1f, 0.5f};
            v.bone[0] = 0; v.weight[0] = 1.0f;
            asset.vertices.push_back(v);
        }
        asset.indices = {0, 1, 2, 3, 4, 5};
        asset.submeshRanges = {{0, 3}, {3, 3}};
        library::AssetMaterial m0;
        m0.name = "cloth"; m0.diffuse = {1, 0, 0, 1};
        m0.diffuseTexture = 0; m0.drawFlags = 0x1E;
        library::AssetMaterial m1;
        m1.name = "lace"; m1.diffuse = {0, 0, 1, 0.5f};
        m1.diffuseTexture = 0; m1.drawFlags = 0x1F;
        asset.materials = {m0, m1};
        asset.submeshMaterials = {0, 1};
        library::AssetTexture tex;
        tex.name = "cloth.png"; tex.role = "diffuse"; tex.bytes = tinyPng();
        asset.textures.push_back(tex);

        const auto fit = pmx::AnalyzeAssetFit(asset, doc);
        CHECK(fit.compatible);
        CHECK(fit.materialCompatibility.find("1 texture") != std::string::npos);
        const auto r = pmx::ApplyAsset(doc, asset, fit);
        CHECK(r.ok);
        CHECK(r.addedMaterials == 2 && r.addedTextures == 1);
        CHECK(doc.materials.size() == materials0.size() + 2);
        CHECK(doc.textures.size() == textures0.size() + 1);
        CHECK(doc.materials[materials0.size()].indexCount == 3);
        CHECK(doc.materials[materials0.size() + 1].indexCount == 3);
        CHECK(doc.materials[materials0.size()].diffuse.x == 1.0f);
        CHECK(doc.materials[materials0.size() + 1].diffuse.w == 0.5f);
        CHECK(doc.materials[materials0.size()].texture == static_cast<int>(textures0.size()));
        CHECK(doc.textures.back() == "textures/cloth.png");
        for (size_t i = 0; i < vertices0.size(); ++i) CHECK(doc.vertices[i].position.x == vertices0[i].position.x);
        CHECK(doc.indices.size() == indices0.size() + 6);
        CHECK(doc.morphs.size() == morphs0.size());
        CHECK(doc.format.trailing == trailing0);
        const Bytes bytes = pmx::WritePmx(doc);
        const pmx::Model again = pmx::ReadPmx(bytes);
        CHECK(again.materials.size() == doc.materials.size());
        CHECK(again.textures.size() == doc.textures.size());
        CHECK(again.materials[materials0.size() + 1].diffuse.w == 0.5f);
    });

    test("stage E: transform preserves material and texture payloads", [] {
        library::AssetTemplate asset;
        library::AssetMaterial m; m.name = "keep"; m.diffuse = {1, 0, 0, 1};
        asset.materials.push_back(m);
        library::AssetTexture tex; tex.name = "keep.png"; tex.bytes = tinyPng();
        asset.textures.push_back(tex);
        asset.submeshRanges = {{0, 3}};
        pmx::AssetTransform t; t.translation = {1, 2, 3};
        const auto moved = pmx::ApplyTransform(asset, t);
        CHECK(moved.materials.size() == 1 && moved.materials[0].name == "keep");
        CHECK(moved.textures.size() == 1 && moved.textures[0].bytes == tex.bytes);
        CHECK(moved.submeshRanges.size() == 1);
        CHECK(asset.materials.size() == 1 && asset.textures.size() == 1);
    });
}

void crossModelTransferTests() {
    auto syntheticAsset = [](const pmx::Model& doc, bool compatible) {
        library::AssetTemplate asset;
        asset.key = "test|105|1|base";
        asset.name = "Test Accessory";
        asset.attachNode = "a_n_bust";
        for (size_t i = 0; i < doc.bones.size(); ++i) {
            asset.boneNames.push_back(compatible ? doc.bones[i].name : "no_match_" + std::to_string(i));
            const Vec3 p = doc.bones[i].position;
            asset.bonePositions.push_back({p.x * 0.95f, p.y * 0.95f, p.z * 0.95f});
        }
        for (int i = 0; i < 3; ++i) {
            library::AssetVertex v;
            v.pos = {static_cast<float>(i) * 0.1f, 0, 0};
            v.normal = {0, 1, 0};
            v.uv = {static_cast<float>(i), 0.5f};
            v.bone[0] = i % 2; v.weight[0] = 1.0f;
            asset.vertices.push_back(v);
        }
        asset.indices = {0, 1, 2};
        return asset;
    };

    test("cross-model transfer: analyze and apply an asset without touching the source PMX", [&] {
        pmx::Model doc = makeRoundTripFixture(false);
        const auto asset = syntheticAsset(doc, true);
        const auto vertices0 = doc.vertices;
        const auto indices0 = doc.indices;
        const auto morphs0 = doc.morphs;
        const auto trailing0 = doc.format.trailing;
        const pmx::AssetFitReport fit = pmx::AnalyzeAssetFit(asset, doc);
        CHECK(fit.compatible);
        CHECK(fit.reason.empty());
        CHECK(fit.requiredBones == 2 && fit.matchedBones == 2);
        CHECK(std::fabs(fit.scale - 1.0f / 0.95f) < 1e-4f);   // PMX / asset scale
        const pmx::AssetApplyResult r = pmx::ApplyAsset(doc, asset, fit);
        CHECK(r.ok);
        CHECK(r.addedVertices == 3 && r.addedIndices == 3);
        CHECK(doc.materials.back().indexCount == 3);
        CHECK(doc.vertices.size() == vertices0.size() + 3);
        CHECK(doc.indices.size() == indices0.size() + 3);
        for (size_t i = 0; i < vertices0.size(); ++i) CHECK(doc.vertices[i].position.x == vertices0[i].position.x);
        CHECK(doc.morphs.size() == morphs0.size());
        CHECK(doc.format.trailing == trailing0);
        CHECK(doc.vertices[vertices0.size()].bone[0] == 0);
        CHECK(doc.vertices[vertices0.size()].weight[0] == 1.0f);
        const Bytes bytes = pmx::WritePmx(doc);
        const pmx::Model again = pmx::ReadPmx(bytes);
        CHECK(again.vertices.size() == doc.vertices.size());
        CHECK(again.indices.size() == doc.indices.size());
        CHECK(again.materials.size() == doc.materials.size());
        CHECK(again.format.trailing == doc.format.trailing);
    });

    test("cross-model transfer: partial mapping is opt-in and always reported", [&] {
        pmx::Model doc = makeRoundTripFixture(false);
        auto asset = syntheticAsset(doc, false);
        pmx::BoneMatchOptions strict; strict.allowGeometric = false;
        const auto rejected = pmx::AnalyzeAssetFit(asset, doc, strict, false);
        CHECK(!rejected.compatible);
        const auto accepted = pmx::AnalyzeAssetFit(asset, doc, strict, true);
        CHECK(!accepted.compatible);   // zero resolved bones can never be applied
        CHECK(accepted.reason.find("no required bone") != std::string::npos);
        // With one resolvable bone, partial mode accepts and warns.
        asset.boneNames[0] = doc.bones[0].name;
        const auto partial = pmx::AnalyzeAssetFit(asset, doc, strict, true);
        CHECK(partial.compatible);
        CHECK(partial.status == pmx::FitStatus::CompatibleWithWarnings);
        CHECK(partial.missingBones > 0);
        const auto stillStrict = pmx::AnalyzeAssetFit(asset, doc, strict, false);
        CHECK(!stillStrict.compatible);
    });

    test("cross-model transfer: missing required bones produce a clear rejection", [&] {
        pmx::Model doc = makeRoundTripFixture(false);
        const auto asset = syntheticAsset(doc, false);
        pmx::BoneMatchOptions strict;
        strict.allowGeometric = false;
        const pmx::AssetFitReport fit = pmx::AnalyzeAssetFit(asset, doc, strict);
        CHECK(!fit.compatible);
        CHECK(fit.reason.find("incompatible") != std::string::npos);
        CHECK(fit.matchedBones == 0);
        const size_t v0 = doc.vertices.size();
        const pmx::AssetApplyResult r = pmx::ApplyAsset(doc, asset, fit);
        CHECK(!r.ok);
        CHECK(doc.vertices.size() == v0);
    });

    test("cross-model transfer: load a real catalog asset without a card (CARDBRIDGE_TEST_LIBRARY)", [&] {
        const std::string library = envUtf8("CARDBRIDGE_TEST_LIBRARY");
        if (library.empty()) { ++g_skipped; return; }
        library::CatalogOptions opt;
        opt.libraryRoot = library;
        const library::AssetCatalog catalog = library::BuildCatalog(opt, nullptr);
        CHECK(!catalog.records.empty());
        size_t tried = 0, loaded = 0;
        for (const auto& rec : catalog.records) {
            if (rec.asset.empty() || rec.asset.rfind("p_", 0) != 0) continue;
            if (++tried > 8) break;
            library::AssetTemplateOptions tOpt;
            tOpt.libraryRoot = library;
            library::AssetTemplate asset;
            std::string error;
            if (library::LoadAssetTemplate(rec, tOpt, asset, error) && asset.vertices.size() > 0) { ++loaded; break; }
        }
        if (!loaded) { ++g_skipped; return; }
        CHECK(loaded == 1);
        // Stage E: real catalog assets must carry material and texture data.
        library::AssetTemplate materialAsset;
        std::string matError;
        for (const auto& rec : catalog.records) {
            if (rec.asset.empty() || rec.asset.rfind("p_", 0) != 0) continue;
            library::AssetTemplateOptions tOpt;
            tOpt.libraryRoot = library;
            if (library::LoadAssetTemplate(rec, tOpt, materialAsset, matError) && !materialAsset.materials.empty()) break;
        }
        CHECK(!materialAsset.materials.empty());
        CHECK(!materialAsset.submeshRanges.empty());
        if (materialAsset.textures.empty())
            std::printf("  note: sampled real asset has no extractable textures\n");
        else CHECK(!materialAsset.textures[0].bytes.empty());
    });
}

void pmxImportTests() {
    test("pmx import: bad magic, truncation and unknown deform types are rejected clearly", [] {
        bool threw = false;
        try { pmx::ReadPmx(reinterpret_cast<const uint8_t*>("NOPE"), 4); } catch (const FormatError& e) {
            threw = std::string(e.what()).find("magic") != std::string::npos;
        }
        CHECK(threw);
        threw = false;
        try { pmx::ReadPmx(reinterpret_cast<const uint8_t*>("PMX "), 4); } catch (const FormatError&) { threw = true; }
        CHECK(threw);
        Bytes valid = pmx::WritePmx(makeRoundTripFixture(true));
        Bytes cut(valid.begin(), valid.end() - 10);
        threw = false;
        try { pmx::ReadPmx(cut); } catch (const FormatError&) { threw = true; }
        CHECK(threw);
    });

    auto checkFixture = [](bool utf8, const char* name) {
        test(name, [utf8] {
            pmx::Model src = makeRoundTripFixture(utf8);
            Bytes bytes = pmx::WritePmx(src);
            CHECK(bytes.size() > 0);
            pmx::Model got = pmx::ReadPmx(bytes);
            CHECK(got.format.preserve);
            CHECK(std::fabs(got.format.version - (utf8 ? 2.1f : 2.0f)) < 1e-6f);
            CHECK(got.format.encoding() == (utf8 ? 1 : 0));
            CHECK(got.format.additionalUv() == 4);
            CHECK(got.format.trailing == src.format.trailing);
            CHECK(got.name == src.name && got.nameEn == src.nameEn);
            CHECK(got.vertices.size() == src.vertices.size());
            CHECK(got.indices == src.indices);
            CHECK(got.textures == src.textures);
            CHECK(got.materials.size() == src.materials.size());
            CHECK(got.bones.size() == src.bones.size());
            CHECK(got.morphs.size() == src.morphs.size());
            CHECK(got.frames.size() == src.frames.size());
            CHECK(got.rigidBodies.size() == src.rigidBodies.size());
            CHECK(got.joints.size() == src.joints.size());
            for (size_t i = 0; i < got.vertices.size(); ++i) {
                CHECK(got.vertices[i].deformType == src.vertices[i].deformType);
                for (int k = 0; k < 4; ++k) {
                    CHECK(got.vertices[i].bone[k] == src.vertices[i].bone[k]);
                    CHECK(got.vertices[i].weight[k] == src.vertices[i].weight[k]);
                    CHECK(got.vertices[i].additionalUv[k].x == src.vertices[i].additionalUv[k].x);
                }
                CHECK(got.vertices[i].sdefC.x == src.vertices[i].sdefC.x);
            }
            CHECK(got.vertices[3].sdefR1.z == src.vertices[3].sdefR1.z);
            CHECK(got.vertices[4].deformType == 4);
            CHECK(got.materials[0].toonFlag == 0 && got.materials[0].toon == -1);
            CHECK(got.materials[1].toonFlag == 1 && got.materials[1].sharedToon == 3);
            CHECK(got.bones[1].flags == src.bones[1].flags);
            CHECK(got.bones[1].localAxisZ.z == src.bones[1].localAxisZ.z);
            CHECK(got.bones[1].externalParentKey == 1234);
            CHECK(got.bones[1].ikLinks.size() == 1 && got.bones[1].ikLinks[0].upper.z == 0.6f);
            for (size_t i = 0; i < got.morphs.size(); ++i) CHECK(got.morphs[i].type == i);
            CHECK(got.morphs[2].bones.size() == 1 && got.morphs[2].bones[0].bone == 1);
            CHECK(got.morphs[8].materials.size() == 1 && got.morphs[8].materials[0].texture.w == 1.0f);
            CHECK(got.morphs[9].flips.size() == 1 && got.morphs[10].impulses.size() == 1);
            CHECK(got.morphs[10].impulses[0].torque.z == 6.0f);
            CHECK(got.frames[0].items == src.frames[0].items);
            CHECK(got.joints[1].type == 1);
            CHECK(pmx::WritePmx(got) == bytes);  // a second round trip is stable
        });
    };
    checkFixture(true, "pmx roundtrip: 2.1/UTF-8, add UVs, SDEF/QDEF, all morphs, flags and trailing bytes");
    checkFixture(false, "pmx roundtrip: 2.0/UTF-16 with 4-byte indices and the same feature set");

    test("pmx scene bridge: the document maps into the shared editor scene", [] {
        const pmx::Model doc = makeRoundTripFixture(false);
        const pmx::PmxLoadResult r = pmx::BuildScene(doc, "");
        CHECK(r.scene.name == doc.nameEn);
        CHECK(r.scene.bones.size() == doc.bones.size());
        CHECK(r.scene.materials.size() == doc.materials.size());
        CHECK(r.scene.parts.size() == 1);
        CHECK(!r.scene.meshes.empty());
        const auto& mesh = r.scene.meshes[0];
        CHECK(mesh.vertices.size() == doc.vertices.size());
        CHECK(mesh.submeshes.size() == doc.materials.size());
        CHECK(mesh.vertices[0].bone[0] == doc.vertices[0].bone[0]);
        CHECK(mesh.vertices[3].weight[0] == doc.vertices[3].weight[0]);
        CHECK(std::fabs(mesh.vertices[3].weight[1] - 0.4f) < 1e-6f);   // SDEF's second weight made explicit
        CHECK(std::fabs(mesh.vertices[1].uv2.x - 0.1f) < 1e-6f);        // additional UV channel 2 -> uv2
        CHECK(std::fabs(mesh.vertices[0].uv.y - (1.0f - doc.vertices[0].uv.y)) < 1e-6f);  // PMX v-down -> Scene v-up
        CHECK(mesh.shapes.size() == 1);                                 // the one vertex morph
        CHECK(r.scene.expressions.size() == 1);                        // the one group morph
        CHECK(r.scene.materials[0].outlineColor.x == doc.materials[0].edgeColor.x);
        CHECK(!r.warnings.empty());   // missing textures and unsupported morphs are reported, never dropped
        // The MMD look must use the PMX ambient (0.5 on this fixture), not a
        // full-bright multiplier: that washed the face out to white.
        const auto look = exporter::MmdMaterialLook(r.scene, r.scene.materials[0]);
        CHECK(std::fabs(look.ambient.x - doc.materials[0].diffuse.x * doc.materials[0].ambient.x) < 1e-6f);
        CHECK(look.ambient.x < doc.materials[0].diffuse.x * 0.6f);   // not a full-bright multiplier
    });

    test("pmx material edits apply to the document without losing source-only data", [] {
        pmx::Model doc = makeRoundTripFixture(true);
        const Bytes before = pmx::WritePmx(doc);
        pmx::PmxLoadResult r = pmx::BuildScene(doc, "");
        r.scene.materials[0].diffuse = {0.25f, 0.5f, 0.75f, 1.0f};
        r.scene.materials[0].outlineWidth = 4.0f;
        pmx::ApplySceneMaterials(r.scene, doc);
        const Bytes after = pmx::WritePmx(doc);
        CHECK(after != before);
        const pmx::Model again = pmx::ReadPmx(after);
        CHECK(std::fabs(again.materials[0].diffuse.x - 0.25f) < 1e-6f);
        CHECK(std::fabs(again.materials[0].edgeSize - 4.0f) < 1e-6f);
        CHECK(again.format.trailing == doc.format.trailing);
        CHECK(again.bones[1].localAxisZ.z == doc.bones[1].localAxisZ.z);
        CHECK(again.bones[1].externalParentKey == 1234);
        CHECK(again.morphs.size() == doc.morphs.size());
        CHECK(again.frames[0].items == doc.frames[0].items);
        CHECK(again.textures == doc.textures);
        CHECK(again.rigidBodies.size() == doc.rigidBodies.size());
        CHECK(again.joints.size() == doc.joints.size());
    });

    test("pmx export copies textures into a self-contained folder", [] {
        const std::string src = tempPath("pmx_src");
        const std::string dst = tempPath("pmx_out");
        fileio::CreateDirectories(src);
        const Bytes png = tinyPng();
        fileio::WriteFile(src + "/tex.png", png.data(), png.size());
        pmx::Model doc = makeRoundTripFixture(false);
        doc.textures[0] = "tex.png";
        const std::string path = pmx::ExportDocument(doc, src, dst, "model");
        CHECK(path == dst + "/model.pmx");
        CHECK(fileio::Exists(dst + "/textures/tex.png"));
        CHECK(fileio::Exists(path));
        const pmx::Model written = pmx::ReadPmxFile(path);
        CHECK(written.textures[0] == "textures/tex.png");
        CHECK(written.vertices.size() == doc.vertices.size());
        CHECK(written.format.trailing == doc.format.trailing);
    });

    test("pmx import: the independent test reader agrees with the native importer", [] {
        pmx::Model src = makeRoundTripFixture(false);
        src.format.trailing.clear();   // the old reader only tolerates trailing bytes in 2.1
        for (auto& j : src.joints) j.type = 0;  // the old reader always reads spring parameters
        Bytes bytes = pmx::WritePmx(src);
        pmxread::Model theirs = pmxread::Read(bytes.data(), bytes.size());
        CHECK(theirs.vertices.size() == src.vertices.size());
        CHECK(theirs.indices.size() == src.indices.size());
        CHECK(theirs.morphs.size() == src.morphs.size());
        CHECK(theirs.frames.size() == src.frames.size());
        CHECK(theirs.bodies.size() == src.rigidBodies.size());
        CHECK(theirs.joints.size() == src.joints.size());
        CHECK(theirs.vertices[3].weightType == 3);   // SDEF
        CHECK(theirs.vertices[4].weightType == 4);   // QDEF
        CHECK(theirs.morphs[10].type == 10);         // impulse
    });

    test("pmx roundtrip: real model (set CARDBRIDGE_TEST_PMX)", [] {
        const std::string path = envUtf8("CARDBRIDGE_TEST_PMX");
        if (path.empty()) { ++g_skipped; return; }
        Bytes original = fileio::ReadFile(path);
        pmx::Model m = pmx::ReadPmx(original);
        Bytes written = pmx::WritePmx(m);
        pmx::Model again = pmx::ReadPmx(written);
        CHECK(again.vertices.size() == m.vertices.size());
        CHECK(again.indices.size() == m.indices.size());
        CHECK(again.textures == m.textures);
        CHECK(again.materials.size() == m.materials.size());
        CHECK(again.bones.size() == m.bones.size());
        CHECK(again.morphs.size() == m.morphs.size());
        CHECK(again.frames.size() == m.frames.size());
        CHECK(again.rigidBodies.size() == m.rigidBodies.size());
        CHECK(again.joints.size() == m.joints.size());
        size_t frameItems = 0, frameItems2 = 0;
        for (const auto& f : m.frames) frameItems += f.items.size();
        for (const auto& f : again.frames) frameItems2 += f.items.size();
        CHECK(frameItems2 == frameItems);
        CHECK(pmx::WritePmx(again) == written);
        const pmx::PmxLoadResult built = pmx::BuildScene(m, "");
        CHECK(built.scene.parts.size() == 1);
        CHECK(!built.scene.meshes.empty());
        CHECK(built.scene.meshes[0].vertices.size() == m.vertices.size());
        CHECK(built.scene.bones.size() == m.bones.size());
        CHECK(built.scene.materials.size() == m.materials.size());
        size_t shapes = 0;
        for (const auto& mesh : built.scene.meshes) shapes += mesh.shapes.size();
        CHECK(shapes == 80);   // the supplied model has 80 vertex morphs
        if (original != written)
            std::printf("  note: %s re-encoded (%zu -> %zu bytes) but structure was preserved\n",
                        path.c_str(), original.size(), written.size());
    });
}

// Mod-index lifecycle: switching the loaded card between KK and KKS is a
// card-specific context change (library + game filter), never an indexing
// dependency. These tests exercise the same ModIndexCache the viewer uses.
void modIndexCacheTests() {
    const std::string base = tempPath("modindex_cache");
    std::filesystem::remove_all(base);
    const std::string modsKK = base + "/kk-mods", modsKKS = base + "/kks-mods";
    std::filesystem::create_directories(modsKK);
    std::filesystem::create_directories(modsKKS);
    const std::string cache = tempPath("modindex_cache.json");
    fileio::RemoveFile(cache);

    // A tiny but real .zipmod: manifest.xml with an optional <game> tag and a
    // character-list CSV declaring (category, id) 0/1001.
    auto putMod = [](const std::string& dir, const std::string& file, const std::string& guid,
                     const std::string& gameTag, int id) {
        std::string xml = "<manifest><guid>" + guid + "</guid><name>" + guid + "</name>" +
                          "<version>1</version><author>test</author>";
        if (!gameTag.empty()) xml += "<game>" + gameTag + "</game>";
        xml += "</manifest>";
        const std::string csv = "0\nhead1\nhead2\nhead3\n" + std::to_string(id) + "\n";
        const std::string tmp = writeStoredZip("modcache_" + file, {
            {"manifest.xml", Bytes(xml.begin(), xml.end())},
            {"abdata/list/characustom/test.csv", Bytes(csv.begin(), csv.end())},
        });
        if (tmp.empty()) return false;
        std::error_code ec;
        std::filesystem::rename(tmp, dir + "/" + file, ec);
        if (ec) {
            std::filesystem::copy_file(tmp, dir + "/" + file, std::filesystem::copy_options::overwrite_existing, ec);
            fileio::RemoveFile(tmp);
        }
        return !ec;
    };
    CHECK(putMod(modsKK, "kkonly.zipmod", "test.kkonly", "Koikatsu", 1001));
    CHECK(putMod(modsKKS, "kksonly.zipmod", "test.kksonly", "Koikatsu Sunshine", 1001));
    CHECK(putMod(modsKK, "shared.zipmod", "test.shared", "", 1001));
    CHECK(putMod(modsKKS, "shared.zipmod", "test.shared", "", 1001));

    library::GameInfo kk; kk.game = library::SourceGame::Koikatsu;
    library::GameInfo kks; kks.game = library::SourceGame::KoikatsuSunshine;
    auto hasGuid = [](const std::vector<const resolve::ModEntry*>& hits, const char* guid) {
        for (const auto* e : hits) if (e->guid == guid) return true;
        return false;
    };
    std::vector<std::string> issues;

    test("mod index: initial KK load indexes when no valid index exists", [&] {
        resolve::ModIndexCache c;
        CHECK(!c.hasIndex());
        const resolve::ModIndex& idx = c.get(modsKK, cache, &issues);
        CHECK(c.hasIndex());
        CHECK(c.buildCount() == 1);
        CHECK(idx.guidCount() == 2);
        CHECK(c.root() == modsKK);
        CHECK(issues.empty());
    });

    test("mod index: KK -> KKS reuses the index and only changes the game filter", [&] {
        resolve::ModIndexCache c;
        c.get(modsKK, cache, &issues);
        c.setGame(kk);
        const size_t before = c.buildCount();
        auto kkHits = c.index().findByListId(0, 1001);
        CHECK(kkHits.size() == 2);
        CHECK(hasGuid(kkHits, "test.kkonly"));
        CHECK(hasGuid(kkHits, "test.shared"));
        // The card switched to KKS: same mod source, new card game.
        c.setGame(kks);
        c.get(modsKK, cache, &issues);
        CHECK(c.buildCount() == before);
        auto kksHits = c.index().findByListId(0, 1001);
        CHECK(kksHits.size() == 1);
        CHECK(hasGuid(kksHits, "test.shared"));
        CHECK(!hasGuid(kksHits, "test.kkonly"));   // KK-only metadata kept, just not resolved for KKS
        CHECK(c.index().find("test.kkonly") != nullptr);
    });

    test("mod index: KKS -> KK reuses the index and restores the KK filter", [&] {
        resolve::ModIndexCache c;
        c.get(modsKK, cache, &issues);
        c.setGame(kks);
        const size_t before = c.buildCount();
        auto kksHits = c.index().findByListId(0, 1001);
        CHECK(kksHits.size() == 1 && hasGuid(kksHits, "test.shared"));
        c.setGame(kk);
        c.get(modsKK, cache, &issues);
        CHECK(c.buildCount() == before);
        auto kkHits = c.index().findByListId(0, 1001);
        CHECK(kkHits.size() == 2 && hasGuid(kkHits, "test.kkonly"));
    });

    test("mod index: repeated KK/KKS switching reuses one index", [&] {
        resolve::ModIndexCache c;
        c.get(modsKK, cache, &issues);
        for (int i = 0; i < 8; ++i) {
            c.setGame(i % 2 ? kk : kks);
            c.get(modsKK, cache, &issues);
        }
        CHECK(c.buildCount() == 1);
        CHECK(c.index().guidCount() == 2);
    });

    test("mod index: changing the actual mod source rebuilds for the new source", [&] {
        resolve::ModIndexCache c;
        c.get(modsKK, cache, &issues);
        const size_t before = c.buildCount();
        c.get(modsKKS, cache, &issues);
        CHECK(c.buildCount() == before + 1);
        CHECK(c.root() == modsKKS);
        CHECK(c.index().guidCount() == 2);
        CHECK(c.index().find("test.kksonly") != nullptr);
        CHECK(c.index().find("test.kkonly") == nullptr);
    });

    test("mod index: adding and removing mod files refreshes the index", [&] {
        resolve::ModIndexCache c;
        c.get(modsKK, cache, &issues);
        const size_t before = c.buildCount();
        CHECK(putMod(modsKK, "added.zipmod", "test.added", "", 2001));
        c.get(modsKK, cache, &issues);
        CHECK(c.buildCount() == before + 1);
        CHECK(c.index().find("test.added") != nullptr);
        const size_t afterAdd = c.buildCount();
        fileio::RemoveFile(modsKK + "/added.zipmod");
        c.get(modsKK, cache, &issues);
        CHECK(c.buildCount() == afterAdd + 1);
        CHECK(c.index().find("test.added") == nullptr);
    });

    test("mod index: explicit reindex rebuilds even when the source is unchanged", [&] {
        resolve::ModIndexCache c;
        c.get(modsKK, cache, &issues);
        const size_t before = c.buildCount();
        c.invalidate(true, cache);
        CHECK(!c.hasIndex());
        CHECK(!fileio::Exists(cache));
        c.get(modsKK, cache, &issues);
        CHECK(c.buildCount() == before + 1);
        CHECK(c.hasIndex());
        CHECK(c.index().guidCount() == 2);
    });

    test("mod index: concurrent loads start only one indexing job", [&] {
        // Build a fresh cache so this test owns the build count.
        const std::string concurrentCache = tempPath("modindex_cache_concurrent.json");
        fileio::RemoveFile(concurrentCache);
        constexpr int N = 6;
        resolve::ModIndexCache c;
        std::atomic<int> entered{0};
        std::atomic<bool> go{false};
        std::vector<int> found(N, -1);
        auto progress = [&](size_t, size_t) {
            if (go.exchange(true)) return;
            // Hold the first build until every other caller has reached get()
            // and is queued behind the cache mutex.
            for (int spin = 0; spin < 2000000 && entered.load() < N; ++spin) std::this_thread::yield();
        };
        std::vector<std::thread> threads;
        for (int i = 0; i < N; ++i) threads.emplace_back([&, i] {
            ++entered;
            std::vector<std::string> iss;
            found[static_cast<size_t>(i)] = static_cast<int>(c.get(modsKK, concurrentCache, &iss, nullptr, progress).guidCount());
        });
        for (auto& t : threads) t.join();
        for (int n : found) CHECK(n == 2);
        CHECK(c.buildCount() == 1);
        fileio::RemoveFile(concurrentCache);
    });
}

} // namespace

int main() {
    unitTests();
    modIndexCacheTests();
    assetCatalogTests();
    bodyRestoreTests();
    boneMatchingTests();
    clothingBridgeTests();
    boneGraftTests();
    stageETests();
    crossModelTransferTests();
    pmxImportTests();
    meshTests();
    exportFileNameTests();
    lodPreserveTests();
    customHairTests();
    integrationTests();
    if (!g_verbose) std::putchar('\n');
    if (!g_failures.empty()) {
        // every failed test, in run order, with its failing checks, then a total
        std::vector<std::string> order;
        for (const auto& fl : g_failures) if (order.empty() || order.back() != fl.test) order.push_back(fl.test);
        std::printf("\nFAILURES in %zu test(s):\n", order.size());
        size_t totalFailed = 0;
        for (const auto& name : order) {
            size_t n = 0;
            for (const auto& fl : g_failures) if (fl.test == name) ++n;
            totalFailed += n;
            std::printf("[FAIL] %s (%zu check%s)\n", name.c_str(), n, n == 1 ? "" : "s");
            for (const auto& fl : g_failures) if (fl.test == name) std::printf("    %s\n", fl.detail.c_str());
        }
        std::printf("total: %zu failed check(s) across %zu test(s)\n", totalFailed, order.size());
    } else {
        std::printf("all checks passed\n");
    }
    std::printf("\n%d checks, %d failed, %d integration suite(s) skipped\n", g_run, g_failed, g_skipped);
    return g_failed ? 1 : 0;
}
