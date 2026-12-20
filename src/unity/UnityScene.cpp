#include "unity/UnityScene.h"

#include "unity/TextureDecode.h"
#include "core/Lz4.h"

#include <algorithm>
#include <cstring>

namespace cardbridge::unity {

namespace {

PPtr toPPtr(const Value& v) {
    PPtr p;
    p.fileId = static_cast<int32_t>(v.at("m_FileID").asInt());
    p.pathId = v.at("m_PathID").asInt();
    return p;
}

Vec3 toVec3(const Value& v) {
    return {static_cast<float>(v.at("x").asFloat()), static_cast<float>(v.at("y").asFloat()), static_cast<float>(v.at("z").asFloat())};
}

// Field names for fixed arrays differ between Unity versions: "weight[0]" in the
// type tree, "weight_0_" in some dumps.
const Value& indexed(const Value& v, const char* base, int i) {
    std::string a = std::string(base) + "[" + std::to_string(i) + "]";
    if (v.has(a)) return v.at(a);
    return v.at(std::string(base) + "_" + std::to_string(i) + "_");
}

size_t channelFormatSize(int format) {
    switch (format) {
    case 0: return 4;   // float32
    case 1: return 2;   // float16
    case 2: return 1;   // colour, 4 x uint8
    case 3: return 1;   // byte
    case 4: return 4;   // uint32
    case 10: return 4;  // UInt32 (Unity 2019 blend indices on KKS meshes)
    default: throw FormatError("unknown vertex channel format " + std::to_string(format));
    }
}

float halfToFloat(uint16_t h) {
    uint32_t s = (h >> 15) & 1, e = (h >> 10) & 31, m = h & 1023;
    float f;
    if (e == 0) f = std::ldexp(static_cast<float>(m), -24);
    else if (e == 31) f = m ? NAN : INFINITY;
    else f = std::ldexp(static_cast<float>(m | 1024), static_cast<int>(e) - 25);
    return s ? -f : f;
}

} // namespace

bool DecodeBlendChannels(const std::vector<VertexChannel>& channels, const Bytes& data,
                         size_t vertexCount, std::vector<BoneInfluence>& out, std::string* why) {
    auto fail = [&](const std::string& s) { if (why) *why = s; out.clear(); return false; };
    if (vertexCount == 0 || channels.size() <= 13) return fail("no KKS blend channels");
    const VertexChannel& wc = channels[12];
    const VertexChannel& ic = channels[13];
    // Single-bone KKS meshes (eyes, tongue) omit ch12 entirely: Unity stores
    // only the bone index in ch13 and the weight is implicitly 1. ch13 without
    // ch12 is therefore still valid skin data, not an unskinned mesh.
    const bool haveWeights = wc.dimension > 0;
    if (!haveWeights && ic.dimension <= 0) return fail("KKS blend channels have no data");

    int streamCount = 0;
    for (const auto& c : channels)
        if (c.dimension > 0 && c.stream >= 0) streamCount = std::max(streamCount, c.stream + 1);
    if (wc.stream < 0 || ic.stream < 0 || wc.stream >= streamCount || ic.stream >= streamCount)
        return fail("KKS blend channels use an invalid stream");

    std::vector<size_t> sOff(static_cast<size_t>(streamCount)), sStride(static_cast<size_t>(streamCount));
    try {
        size_t off = 0;
        for (int s = 0; s < streamCount; ++s) {
            size_t stride = 0;
            for (const auto& c : channels)
                if (c.stream == s && c.dimension > 0) stride += static_cast<size_t>(c.dimension) * channelFormatSize(c.format);
            sOff[static_cast<size_t>(s)] = off;
            sStride[static_cast<size_t>(s)] = stride;
            off += vertexCount * stride;
            off = (off + 15) & ~static_cast<size_t>(15);
        }
    } catch (const FormatError& e) {
        return fail(e.what());
    }

    auto read = [&](const VertexChannel& k, std::vector<float>& dst) -> bool {
        const size_t csz = channelFormatSize(k.format);
        const size_t base = sOff[static_cast<size_t>(k.stream)] + static_cast<size_t>(k.offset);
        const size_t stride = sStride[static_cast<size_t>(k.stream)];
        if (base + (vertexCount - 1) * stride + static_cast<size_t>(k.dimension) * csz > data.size())
            throw FormatError("vertex data shorter than its channels imply");
        dst.assign(vertexCount * 4, 0.0f);
        for (size_t i = 0; i < vertexCount; ++i)
            for (int d = 0; d < std::min(k.dimension, 4); ++d) {
                const uint8_t* src = data.data() + base + i * stride + static_cast<size_t>(d) * csz;
                float f = 0.0f;
                switch (k.format) {
                case 0: std::memcpy(&f, src, 4); break;
                case 1: { uint16_t h; std::memcpy(&h, src, 2); f = halfToFloat(h); break; }
                case 2: case 3: f = *src / 255.0f; break;
                default: { uint32_t u; std::memcpy(&u, src, 4); f = static_cast<float>(u); break; }
                }
                dst[i * 4 + static_cast<size_t>(d)] = f;
            }
        return true;
    };

    std::vector<float> weights, indices;
    try {
        if (haveWeights && !read(wc, weights)) return fail("KKS blend weight channel is empty");
        if (!read(ic, indices)) return fail("KKS blend index channel is empty");
    } catch (const FormatError& e) {
        return fail(e.what());
    }

    const int influences = haveWeights ? std::max(1, std::min(4, std::min(wc.dimension, ic.dimension))) : 1;
    out.resize(vertexCount);
    for (size_t vi = 0; vi < vertexCount; ++vi) {
        BoneInfluence b;
        float sum = 0.0f;
        for (int k = 0; k < influences; ++k) {
            const float f = indices[vi * 4 + static_cast<size_t>(k)];
            b.idx[k] = f > 2147483647.0f ? -1 : static_cast<int>(f);
            b.w[k] = haveWeights ? std::max(0.0f, weights[vi * 4 + static_cast<size_t>(k)])
                                 : (k == 0 ? 1.0f : 0.0f);
            sum += b.w[k];
        }
        if (sum > 1e-6f)
            for (int k = 0; k < influences; ++k) b.w[k] /= sum;
        else
            for (int k = 0; k < influences; ++k) { b.idx[k] = 0; b.w[k] = 0.0f; }
        out[vi] = b;
    }
    return true;
}

UnityFile::UnityFile(std::shared_ptr<UnityBundle> bundle) : bundle_(std::move(bundle)) {
    const auto* node = bundle_->serializedNode();
    if (!node) throw FormatError(bundle_->name() + ": bundle has no serialized file");
    sf_ = std::make_unique<SerializedFile>(bundle_, *node);

    for (const auto* o : sf_->ofClass(cls::GameObject)) {
        Value v = sf_->read(*o);
        goNames_[o->pathId] = v.at("m_Name").asStr();
        goActive_[o->pathId] = v.at("m_IsActive").asBool(true);
        auto& comps = goComponents_[o->pathId];
        for (const auto& c : v.at("m_Component").asArray()) {
            const Value& pp = c.has("component") ? c.at("component") : c.at("second");
            PPtr p = toPPtr(pp);
            if (!p.isLocal() || p.isNull()) continue;
            const ObjectInfo* co = sf_->find(p.pathId);
            if (co) comps.emplace_back(co->classId, p.pathId);
        }
    }
    for (const auto* o : sf_->ofClass(cls::Transform)) {
        Value v = sf_->read(*o);
        Xform x;
        x.id = o->pathId;
        x.goId = toPPtr(v.at("m_GameObject")).pathId;
        auto it = goNames_.find(x.goId);
        x.name = it == goNames_.end() ? std::string() : it->second;
        x.pos = toVec3(v.at("m_LocalPosition"));
        const Value& q = v.at("m_LocalRotation");
        x.rot = {static_cast<float>(q.at("x").asFloat()), static_cast<float>(q.at("y").asFloat()),
                 static_cast<float>(q.at("z").asFloat()), static_cast<float>(q.at("w").asFloat())};
        x.scl = toVec3(v.at("m_LocalScale"));
        x.parent = toPPtr(v.at("m_Father")).pathId;
        for (const auto& c : v.at("m_Children").asArray()) x.children.push_back(toPPtr(c).pathId);
        goToXform_[x.goId] = x.id;
        xforms_[x.id] = std::move(x);
    }
}

const Xform* UnityFile::xform(int64_t id) const {
    auto it = xforms_.find(id);
    return it == xforms_.end() ? nullptr : &it->second;
}

std::vector<int64_t> UnityFile::findXformsByName(const std::string& goName) const {
    std::vector<int64_t> out;
    for (const auto& kv : xforms_)
        if (kv.second.name == goName) out.push_back(kv.first);
    return out;
}

int64_t UnityFile::findPrefabRoot(const std::string& goName) const {
    int64_t first = 0;
    for (const auto& kv : xforms_) {
        if (kv.second.name != goName) continue;
        if (kv.second.parent == 0) return kv.first;   // the instantiated prefab's own root
        if (!first) first = kv.first;
    }
    if (first) return first;
    // A list row's asset name and the prefab GameObject's name need not agree in
    // case (a mod's CSV says p_acs_Futabahairxd2 while the bundle holds
    // p_acs_futabahairxd2). Unity's AssetBundle container paths are matched
    // case-insensitively, so resolve through the container table before the
    // asset is declared missing.
    const PPtr asset = findAsset(goName);
    if (!asset.isNull()) {
        auto it = goToXform_.find(asset.pathId);
        if (it != goToXform_.end()) return it->second;
    }
    return 0;
}

Mat4 UnityFile::worldMatrix(int64_t xformId, const std::map<int64_t, Mat4>* localOverride) const {
    std::vector<const Xform*> chain;
    for (const Xform* x = xform(xformId); x && chain.size() < 4096; x = xform(x->parent)) chain.push_back(x);
    Mat4 m;
    for (size_t i = chain.size(); i-- > 0;) {
        if (localOverride) {
            auto it = localOverride->find(chain[i]->id);
            if (it != localOverride->end()) { m = m * it->second; continue; }
        }
        m = m * Mat4::TRS(chain[i]->pos, chain[i]->rot, chain[i]->scl);
    }
    return m;
}

std::vector<int64_t> UnityFile::subtree(int64_t rootId) const {
    std::vector<int64_t> out;
    std::vector<int64_t> stack{rootId};
    while (!stack.empty() && out.size() < 1000000) {
        int64_t id = stack.back();
        stack.pop_back();
        const Xform* x = xform(id);
        if (!x) continue;
        out.push_back(id);
        for (auto it = x->children.rbegin(); it != x->children.rend(); ++it) stack.push_back(*it);
    }
    return out;
}

std::string UnityFile::pathOf(int64_t xformId) const {
    std::string s;
    for (const Xform* x = xform(xformId); x; x = xform(x->parent)) s = x->name + (s.empty() ? "" : "/" + s);
    return s;
}

std::vector<RendererInfo> UnityFile::renderersUnder(int64_t rootId) const {
    std::vector<RendererInfo> out;
    for (int64_t xid : subtree(rootId)) {
        const Xform* x = xform(xid);
        auto cit = goComponents_.find(x->goId);
        if (cit == goComponents_.end()) continue;
        PPtr filterMesh;
        for (auto& [cid, pid] : cit->second) {
            if (cid == cls::MeshFilter) filterMesh = toPPtr(sf_->read(*sf_->find(pid)).at("m_Mesh"));
        }
        for (auto& [cid, pid] : cit->second) {
            if (cid != cls::SkinnedMeshRenderer && cid != cls::MeshRenderer) continue;
            Value v = sf_->read(*sf_->find(pid));
            RendererInfo r;
            r.skinned = cid == cls::SkinnedMeshRenderer;
            r.enabled = v.at("m_Enabled").asBool(true);
            for (const Xform* a = x; a && r.active; a = xform(a->parent)) {
                auto ga = goActive_.find(a->goId);
                if (ga != goActive_.end() && !ga->second) r.active = false;
            }
            r.goId = x->goId;
            r.xformId = xid;
            r.componentId = pid;
            r.name = x->name;
            r.mesh = r.skinned ? toPPtr(v.at("m_Mesh")) : filterMesh;
            for (const auto& m : v.at("m_Materials").asArray()) r.materials.push_back(toPPtr(m));
            if (r.skinned)
                for (const auto& b : v.at("m_Bones").asArray()) {
                    PPtr p = toPPtr(b);
                    r.boneXforms.push_back(p.isLocal() ? p.pathId : 0);
                }
            out.push_back(std::move(r));
        }
    }
    return out;
}

std::vector<MonoInfo> UnityFile::monoBehavioursUnder(int64_t rootId) const {
    std::vector<MonoInfo> out;
    std::map<int64_t, std::string> scriptNames;
    for (int64_t xid : subtree(rootId)) {
        const Xform* x = xform(xid);
        auto cit = goComponents_.find(x->goId);
        if (cit == goComponents_.end()) continue;
        for (auto& [cid, pid] : cit->second) {
            if (cid != cls::MonoBehaviour) continue;
            Value v = sf_->read(*sf_->find(pid));
            PPtr sp = toPPtr(v.at("m_Script"));
            std::string cname;
            if (sp.isLocal() && !sp.isNull()) {
                auto it = scriptNames.find(sp.pathId);
                if (it == scriptNames.end()) {
                    std::string n;
                    if (const ObjectInfo* so = sf_->find(sp.pathId)) n = sf_->read(*so).at("m_ClassName").asStr();
                    it = scriptNames.emplace(sp.pathId, n).first;
                }
                cname = it->second;
            }
            out.push_back({cname, x->goId, std::move(v)});
        }
    }
    return out;
}

PPtr UnityFile::findAsset(const std::string& name) const {
    auto lower = [](std::string s) { std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return std::tolower(c); }); return s; };
    std::string want = lower(name);
    for (const auto* o : sf_->ofClass(142)) {   // AssetBundle
        Value v = sf_->read(*o);
        for (const auto& e : v.at("m_Container").asArray()) {
            std::string path = lower(e.at("first").asStr());
            std::string stem = path;
            auto sl = stem.find_last_of('/');
            if (sl != std::string::npos) stem = stem.substr(sl + 1);
            auto dot = stem.find_last_of('.');
            if (dot != std::string::npos) stem = stem.substr(0, dot);
            if (stem == want || path == want) return toPPtr(e.at("second").at("asset"));
        }
    }
    return {};
}

PPtr UnityFile::findTexture(const std::string& name) const {
    for (const auto* o : sf_->ofClass(cls::Texture2D))
        if (sf_->peekName(*o) == name) {
            PPtr p;
            p.pathId = o->pathId;
            return p;
        }
    return {};
}

bool UnityFile::isUnderGameObject(int64_t xformId, const std::vector<int64_t>& goIds) const {
    for (const Xform* x = xform(xformId); x; x = xform(x->parent))
        if (std::find(goIds.begin(), goIds.end(), x->goId) != goIds.end()) return true;
    return false;
}

std::string UnityFile::externalName(const PPtr& p) const {
    const auto& ex = sf_->externals();
    if (p.fileId > 0 && static_cast<size_t>(p.fileId) <= ex.size()) return ex[static_cast<size_t>(p.fileId) - 1];
    return "external#" + std::to_string(p.fileId);
}

void MeshData::applyBlendShape(size_t shape, float weight) {
    if (shape >= blendShapes.size() || weight == 0.0f) return;
    const BlendShape& s = blendShapes[shape];
    float k = weight * 0.01f;
    for (size_t i = s.first; i < static_cast<size_t>(s.first) + s.count && i < blendVertices.size(); ++i) {
        const BlendVertex& b = blendVertices[i];
        if (b.index >= positions.size()) continue;
        positions[b.index] = positions[b.index] + b.dPos * k;
        if (b.index < normals.size()) normals[b.index] = normals[b.index] + b.dNormal * k;
    }
}

size_t SubmeshMaterialSlot(const MeshData& mesh, size_t s, const RendererInfo& r) {
    if (s < mesh.subMeshMaterials.size() && mesh.subMeshMaterials[s] >= 0 &&
        static_cast<size_t>(mesh.subMeshMaterials[s]) < r.materials.size())
        return static_cast<size_t>(mesh.subMeshMaterials[s]);
    return s < r.materials.size() ? s : (r.materials.empty() ? 0 : r.materials.size() - 1);
}

std::optional<MeshData> UnityFile::readMesh(const PPtr& p, std::string* why) const {
    auto fail = [&](const std::string& m) -> std::optional<MeshData> { if (why) *why = m; return std::nullopt; };
    if (p.isNull()) return fail("no mesh assigned");
    if (!p.isLocal()) return fail("mesh is in another bundle (" + externalName(p) + ")");
    const ObjectInfo* o = sf_->find(p.pathId);
    if (!o || o->classId != cls::Mesh) return fail("mesh object not found");
    Value v = sf_->read(*o);

    if (v.at("m_MeshCompression").asInt() != 0) return fail("compressed meshes are not supported");
    MeshData m;
    m.name = v.at("m_Name").asStr();

    const Value& vd = v.at("m_VertexData");
    size_t count = static_cast<size_t>(vd.at("m_VertexCount").asInt());
    const Bytes& data = vd.at("m_DataSize").asBin();
    const auto& chans = vd.at("m_Channels").asArray();
    struct Ch { int stream = 0, offset = 0, format = 0, dim = 0; };
    std::vector<Ch> ch;
    int streamCount = 0;
    for (const auto& c : chans) {
        Ch k{static_cast<int>(c.at("stream").asInt()), static_cast<int>(c.at("offset").asInt()),
             static_cast<int>(c.at("format").asInt()), static_cast<int>(c.at("dimension").asInt()) & 0xf};
        ch.push_back(k);
        if (k.dim > 0) streamCount = std::max(streamCount, k.stream + 1);
    }
    std::vector<size_t> sOff(static_cast<size_t>(streamCount)), sStride(static_cast<size_t>(streamCount));
    try {
        size_t off = 0;
        for (int s = 0; s < streamCount; ++s) {
            size_t stride = 0;
            for (const auto& k : ch)
                if (k.stream == s && k.dim > 0) stride += static_cast<size_t>(k.dim) * channelFormatSize(k.format);
            sOff[static_cast<size_t>(s)] = off;
            sStride[static_cast<size_t>(s)] = stride;
            off += count * stride;
            off = (off + 15) & ~static_cast<size_t>(15);
        }
    } catch (const FormatError& e) {
        return fail(e.what());
    }

    auto readChannel = [&](size_t idx, int wantDim, std::vector<float>& out) -> bool {
        if (idx >= ch.size() || ch[idx].dim == 0) return false;
        const Ch& k = ch[idx];
        size_t csz = channelFormatSize(k.format);
        size_t base = sOff[static_cast<size_t>(k.stream)] + static_cast<size_t>(k.offset);
        size_t stride = sStride[static_cast<size_t>(k.stream)];
        if (count && base + (count - 1) * stride + static_cast<size_t>(k.dim) * csz > data.size())
            throw FormatError("vertex data shorter than its channels imply");
        out.assign(count * static_cast<size_t>(wantDim), 0.0f);
        for (size_t i = 0; i < count; ++i)
            for (int d = 0; d < std::min(k.dim, wantDim); ++d) {
                const uint8_t* src = data.data() + base + i * stride + static_cast<size_t>(d) * csz;
                float f = 0;
                switch (k.format) {
                case 0: std::memcpy(&f, src, 4); break;
                case 1: { uint16_t h; std::memcpy(&h, src, 2); f = halfToFloat(h); break; }
                case 2: case 3: f = *src / 255.0f; break;
                default: { uint32_t u; std::memcpy(&u, src, 4); f = static_cast<float>(u); }
                }
                out[i * static_cast<size_t>(wantDim) + static_cast<size_t>(d)] = f;
            }
        return true;
    };
    if (std::getenv("CARDBRIDGE_DEBUG_CHANNELS")) {
        std::fprintf(stderr, "mesh %s channels: %zu count %zu data %zu\n", m.name.c_str(), ch.size(), count, data.size());
        for (size_t i = 0; i < ch.size(); ++i) std::fprintf(stderr, "  ch%zu stream %d off %d fmt %d dim %d\n", i, ch[i].stream, ch[i].offset, ch[i].format, ch[i].dim);
        for (size_t ci = 3; ci < 7; ++ci) {
            std::vector<float> tt;
            if (readChannel(ci, 2, tt)) {
                float mn[2] = {1e30f, 1e30f}, mx[2] = {-1e30f, -1e30f}; double sum[2] = {0, 0}; long long nz = 0;
                for (size_t i = 0; i < count; ++i) { for (int d = 0; d < 2; ++d) { float f = tt[i * 2 + d]; mn[d] = std::min(mn[d], f); mx[d] = std::max(mx[d], f); sum[d] += f; } if (tt[i * 2] != 0.0f || tt[i * 2 + 1] != 0.0f) ++nz; }
                std::fprintf(stderr, "  ch%zu: min=(%.3f %.3f) max=(%.3f %.3f) mean=(%.3f %.3f) nonzero=%lld\n", ci, mn[0], mn[1], mx[0], mx[1], sum[0] / count, sum[1] / count, nz);
                } else std::fprintf(stderr, "  ch%zu: NO DATA\n", ci);
        }
    }
    try {
        std::vector<float> tmp;
        if (readChannel(0, 3, tmp)) {
            m.positions.resize(count);
            for (size_t i = 0; i < count; ++i) m.positions[i] = {tmp[i * 3], tmp[i * 3 + 1], tmp[i * 3 + 2]};
        }
        if (readChannel(1, 3, tmp)) {
            m.normals.resize(count);
            for (size_t i = 0; i < count; ++i) m.normals[i] = {tmp[i * 3], tmp[i * 3 + 1], tmp[i * 3 + 2]};
        }
        if (readChannel(3, 2, tmp)) {
            m.uv0.resize(count);
            for (size_t i = 0; i < count; ++i) m.uv0[i] = {tmp[i * 2], tmp[i * 2 + 1]};
        }
        if (readChannel(4, 2, tmp)) {
            m.uv1.resize(count);
            for (size_t i = 0; i < count; ++i) m.uv1[i] = {tmp[i * 2], tmp[i * 2 + 1]};
        }
        if (readChannel(5, 2, tmp)) {
            m.uv2.resize(count);
            for (size_t i = 0; i < count; ++i) m.uv2[i] = {tmp[i * 2], tmp[i * 2 + 1]};
        }
        if (readChannel(6, 2, tmp)) {
            m.uv3.resize(count);
            for (size_t i = 0; i < count; ++i) m.uv3[i] = {tmp[i * 2], tmp[i * 2 + 1]};
        }
        if (std::getenv("CARDBRIDGE_DEBUG_CHANNELS") && m.name == "o_body_a") {
            // the reported nipple-tip-ish vertices: highest y near the chest (the breast/nipple forward extreme, z most negative)
            size_t tip = 0; float best = 1e30f;
            for (size_t i = 0; i < count; ++i) {
                float d = std::fabs(m.positions[i].y - 1.22f) + std::fabs(m.positions[i].x) * 8.0f;
                if (d < best) { best = d; tip = i; }
            }
            std::fprintf(stderr, "  o_body tip v%zu pos=(%.2f %.2f %.2f) uv0=(%.3f %.3f) uv1=(%.3f %.3f) uv2=(%.3f %.3f) uv3=(%.3f %.3f)\n", tip, m.positions[tip].x, m.positions[tip].y, m.positions[tip].z, m.uv0[tip].x, m.uv0[tip].y, m.uv1[tip].x, m.uv1[tip].y, m.uv2[tip].x, m.uv2[tip].y, m.uv3[tip].x, m.uv3[tip].y);
            // and the strongest uv1 vertex location summary
            float py = 1e30f, py2 = -1e30f; long long nn = 0;
            for (size_t i = 0; i < count; ++i)
                if (std::fabs(m.uv1[i].x) > 0.01f || std::fabs(m.uv1[i].y) > 0.01f) { ++nn; py = std::min(py, m.positions[i].y); py2 = std::max(py2, m.positions[i].y); }
            for (int which = 0; which < 3; ++which) {
                const auto& uv = which == 0 ? m.uv1 : which == 1 ? m.uv2 : m.uv3;
                float py3 = 1e30f, py4 = -1e30f; long long nn2 = 0;
                for (size_t i = 0; i < count; ++i)
                    if (std::fabs(uv[i].x) > 0.01f || std::fabs(uv[i].y) > 0.01f) { ++nn2; py3 = std::min(py3, m.positions[i].y); py4 = std::max(py4, m.positions[i].y); }
                std::fprintf(stderr, "  o_body ch%d strong!=0: n=%lld y[%.2f %.2f]\n", which + 4, nn2, py3, py4);
            }
        }
    } catch (const FormatError& e) {
        return fail(e.what());
    }

    for (const auto& s : v.at("m_Skin").asArray()) {
        BoneInfluence b;
        for (int i = 0; i < 4; ++i) {
            b.idx[i] = static_cast<int>(indexed(s, "boneIndex", i).asInt());
            b.w[i] = static_cast<float>(indexed(s, "weight", i).asFloat());
        }
        m.skin.push_back(b);
    }
    if (!m.skin.empty() && m.skin.size() != count) m.skin.clear();

    // Unity 2019 (Koikatsu Sunshine) no longer serialises m_Skin: blend weights
    // and bone indices live in vertex channels 12 and 13 instead. KK meshes keep
    // the m_Skin path above, so this is strictly a fallback for empty m_Skin.
    if (m.skin.empty()) {
        std::vector<VertexChannel> vc;
        vc.reserve(ch.size());
        for (const auto& k : ch) vc.push_back({k.stream, k.offset, k.format, k.dim});
        std::string skinWhy;
        if (!DecodeBlendChannels(vc, data, count, m.skin, &skinWhy) && std::getenv("CARDBRIDGE_DEBUG_CHANNELS"))
            std::fprintf(stderr, "mesh %s: no KKS blend channels (%s)\n", m.name.c_str(), skinWhy.c_str());
    }

    for (const auto& bp : v.at("m_BindPose").asArray()) {
        Mat4 mt;
        for (int r = 0; r < 4; ++r)
            for (int c = 0; c < 4; ++c)
                mt.m[r * 4 + c] = static_cast<float>(bp.at("e" + std::to_string(r) + std::to_string(c)).asFloat());
        m.bindPoses.push_back(mt);
    }

    if (v.has("m_Shapes")) {
        const Value& bs = v.at("m_Shapes");
        for (const auto& bv : bs.at("vertices").asArray()) {
            MeshData::BlendVertex b;
            b.index = static_cast<uint32_t>(bv.at("index").asInt());
            b.dPos = toVec3(bv.at("vertex"));
            b.dNormal = toVec3(bv.at("normal"));
            m.blendVertices.push_back(b);
        }
        for (const auto& sh : bs.at("shapes").asArray())
            m.blendShapes.push_back({static_cast<uint32_t>(sh.at("firstVertex").asInt()), static_cast<uint32_t>(sh.at("vertexCount").asInt()), {}});
        for (const auto& ch : bs.at("channels").asArray()) {   // a channel names its frames (one frame per shape in these meshes)
            const int64_t first = ch.at("frameIndex").asInt(), frames = std::max<int64_t>(1, ch.at("frameCount").asInt(1));
            for (int64_t f = first; f < first + frames; ++f)
                if (f >= 0 && static_cast<size_t>(f) < m.blendShapes.size()) m.blendShapes[static_cast<size_t>(f)].name = ch.at("name").asStr();
        }
    }

    const Bytes& ib = v.at("m_IndexBuffer").asBin();
    bool use16 = !v.has("m_Use16BitIndices") || v.at("m_Use16BitIndices").asInt() != 0;
    size_t isz = use16 ? 2 : 4;
    auto indexAt = [&](size_t i) -> uint32_t {
        size_t o = i * isz;
        if (o + isz > ib.size()) throw FormatError("index buffer shorter than a submesh needs");
        return use16 ? static_cast<uint32_t>(ib[o] | (ib[o + 1] << 8))
                     : static_cast<uint32_t>(ib[o] | (ib[o + 1] << 8) | (ib[o + 2] << 16) | (static_cast<uint32_t>(ib[o + 3]) << 24));
    };
    try {
        for (const auto& sm : v.at("m_SubMeshes").asArray()) {
            size_t first = static_cast<size_t>(sm.at("firstByte").asInt()) / isz;
            size_t n = static_cast<size_t>(sm.at("indexCount").asInt());
            int topo = static_cast<int>(sm.at("topology").asInt());
            m.subMeshMaterials.push_back(sm.has("m_Material") ? static_cast<int>(sm.at("m_Material").asInt()) : -1);
            std::vector<uint32_t> tris;
            if (topo == 0) {
                for (size_t i = 0; i + 3 <= n; i += 3) {
                    tris.push_back(indexAt(first + i));
                    tris.push_back(indexAt(first + i + 1));
                    tris.push_back(indexAt(first + i + 2));
                }
            } else if (topo == 1) {
                for (size_t i = 0; i + 2 < n; ++i) {
                    uint32_t a = indexAt(first + i), b = indexAt(first + i + 1), c = indexAt(first + i + 2);
                    if (a == b || b == c || a == c) continue;
                    if (i & 1) std::swap(a, b);
                    tris.push_back(a); tris.push_back(b); tris.push_back(c);
                }
            } else {
                return fail("submesh topology " + std::to_string(topo) + " is not triangles");
            }
            for (uint32_t t : tris)
                if (t >= count) return fail("triangle index outside the vertex buffer");
            m.subMeshTriangles.push_back(std::move(tris));
        }
    } catch (const FormatError& e) {
        return fail(e.what());
    }
    return m;
}

std::optional<MaterialData> UnityFile::readMaterial(const PPtr& p, std::string* why) const {
    auto fail = [&](const std::string& m) -> std::optional<MaterialData> { if (why) *why = m; return std::nullopt; };
    if (p.isNull()) return fail("no material assigned");
    if (!p.isLocal()) return fail("material is in another bundle (" + externalName(p) + ")");
    const ObjectInfo* o = sf_->find(p.pathId);
    if (!o || o->classId != cls::Material) return fail("material object not found");
    Value v = sf_->read(*o);
    MaterialData m;
    m.name = v.at("m_Name").asStr();
    m.renderQueue = static_cast<int>(v.at("m_CustomRenderQueue").asInt(-1));
    PPtr sp = toPPtr(v.at("m_Shader"));
    if (sp.isLocal() && !sp.isNull()) {
        m.shaderPathId = sp.pathId;
        if (const ObjectInfo* so = sf_->find(sp.pathId)) {
            Value sv = sf_->read(*so);
            m.shaderName = sv.at("m_ParsedForm").at("m_Name").asStr();
            if (m.shaderName.empty()) m.shaderName = sv.at("m_Name").asStr();
        }
    } else if (!sp.isNull()) {
        m.shaderName = "(external shader " + externalName(sp) + ")";
    }
    const Value& props = v.at("m_SavedProperties");
    for (const auto& e : props.at("m_TexEnvs").asArray())
    {
        m.textures.emplace_back(e.at("first").asStr(), toPPtr(e.at("second").at("m_Texture")));
        const Value& sc = e.at("second").at("m_Scale");
        const Value& of = e.at("second").at("m_Offset");
        m.texST.emplace_back(e.at("first").asStr(), Vec4{static_cast<float>(sc.at("x").asFloat(1.0)), static_cast<float>(sc.at("y").asFloat(1.0)),
                                                        static_cast<float>(of.at("x").asFloat(0.0)), static_cast<float>(of.at("y").asFloat(0.0))});
    }
    for (const auto& e : props.at("m_Colors").asArray()) {
        const Value& c = e.at("second");
        m.colors.emplace_back(e.at("first").asStr(),
                              Vec4{static_cast<float>(c.at("r").asFloat()), static_cast<float>(c.at("g").asFloat()),
                                   static_cast<float>(c.at("b").asFloat()), static_cast<float>(c.at("a").asFloat())});
    }
    for (const auto& e : props.at("m_Floats").asArray())
        m.floats.emplace_back(e.at("first").asStr(), static_cast<float>(e.at("second").asFloat()));
    return m;
}

std::optional<Bytes> UnityFile::readShaderBlob(int64_t shaderPathId, std::string* why) const {
    auto fail = [&](const std::string& m) -> std::optional<Bytes> { if (why) *why = m; return std::nullopt; };
    const ObjectInfo* o = sf_->find(shaderPathId);
    if (!o) return fail("shader object not found");
    Value v = sf_->read(*o);
    const Value& platforms = v.at("platforms");
    const Value& offsets = v.at("offsets");
    const Value& clens = v.at("compressedLengths");
    const Value& dlens = v.at("decompressedLengths");
    const Bytes& blob = v.at("compressedBlob").asBin();
    size_t pick = platforms.size();
    for (size_t i = 0; i < platforms.size(); ++i) if (platforms.at(i).asInt() == 4) pick = i;   // 4 = Direct3D 11
    if (pick == platforms.size()) return fail("the shader has no Direct3D 11 program");

    if (offsets.size() && offsets.at(0).isArray()) {
        // Unity 2019 (KKS): offsets/lengths are [subshader][platform]. Each
        // slice is a whole program blob (count + 3-word descriptors + data).
        // Normalise to the KK layout (count + 2-word descriptors + concatenated
        // data) so ParseUnityShaderBlob can treat both games identically.
        struct Entry { uint64_t off, len; };
        std::vector<Entry> entries;
        Bytes all;
        auto partU32 = [](const Bytes& b, size_t at) -> uint32_t {
            uint32_t v = 0;
            if (at + 4 <= b.size()) std::memcpy(&v, b.data() + at, 4);
            return v;
        };
        for (size_t s = 0; s < offsets.size(); ++s) {
            const Value& so = offsets.at(s);
            const Value& sc = clens.at(s), & sd = dlens.at(s);
            if (!so.isArray() || pick >= so.size() || pick >= sc.size() || pick >= sd.size()) continue;
            const uint64_t off = static_cast<uint64_t>(so.at(pick).asInt());
            const uint64_t cl = static_cast<uint64_t>(sc.at(pick).asInt());
            const uint64_t dl = static_cast<uint64_t>(sd.at(pick).asInt());
            if (off + cl > blob.size() || cl == 0) continue;
            try {
                Bytes part = Lz4DecompressBlock(blob.data() + off, static_cast<size_t>(cl), static_cast<size_t>(dl));
                const uint32_t nProg = partU32(part, 0);
                if (nProg == 0 || nProg > 4096 || 4 + size_t(nProg) * 12 > part.size()) continue;
                for (uint32_t i = 0; i < nProg; ++i) {
                    const uint32_t po = partU32(part, 4 + size_t(i) * 12);
                    const uint32_t pl = partU32(part, 8 + size_t(i) * 12);
                    if (po + pl > part.size() || pl == 0) continue;
                    entries.push_back({all.size(), pl});
                    all.insert(all.end(), part.begin() + po, part.begin() + po + pl);
                }
            } catch (const std::exception& e) {
                return fail(std::string("shader subshader ") + std::to_string(s) + " does not decompress: " + e.what());
            }
        }
        if (entries.empty()) return fail("no Direct3D 11 shader subshader could be decoded");
        Bytes normalized;
        auto u32 = [&](uint32_t x) { for (int i = 0; i < 4; ++i) normalized.push_back(static_cast<uint8_t>(x >> (8 * i))); };
        const uint64_t headerSize = 4 + static_cast<uint64_t>(entries.size()) * 8;
        u32(static_cast<uint32_t>(entries.size()));
        for (const auto& e : entries) { u32(static_cast<uint32_t>(headerSize + e.off)); u32(static_cast<uint32_t>(e.len)); }
        normalized.insert(normalized.end(), all.begin(), all.end());
        return normalized;
    }

    // KK: one flat descriptor per platform; programs of that platform are
    // stored back to back starting at offsets[pick].
    uint64_t off = static_cast<uint64_t>(offsets.at(pick).asInt());
    uint64_t clen = static_cast<uint64_t>(clens.at(pick).asInt());
    uint64_t dlen = static_cast<uint64_t>(dlens.at(pick).asInt());
    if (off + clen > blob.size()) return fail("shader blob is truncated");
    try {
        return Lz4DecompressBlock(blob.data() + off, static_cast<size_t>(clen), static_cast<size_t>(dlen));
    } catch (const std::exception& e) {
        return fail(std::string("shader blob does not decompress: ") + e.what());
    }
}

std::vector<std::pair<std::string, std::string>> UnityFile::readShaderTextureDefaults(int64_t shaderPathId) const {
    std::vector<std::pair<std::string, std::string>> out;
    const ObjectInfo* o = sf_->find(shaderPathId);
    if (!o) return out;
    try {
        Value v = sf_->read(*o);
        for (const auto& p : v.at("m_ParsedForm").at("m_PropInfo").at("m_Props").asArray())
            if (p.at("m_Type").asInt() == 4) out.emplace_back(p.at("m_Name").asStr(), p.at("m_DefTexture").at("m_DefaultName").asStr());
    } catch (const std::exception&) {}
    return out;
}

std::vector<std::pair<std::string, Vec4>> UnityFile::readShaderPropDefaults(int64_t shaderPathId) const {
    std::vector<std::pair<std::string, Vec4>> out;
    const ObjectInfo* o = sf_->find(shaderPathId);
    if (!o) return out;
    try {
        Value v = sf_->read(*o);
        for (const auto& p : v.at("m_ParsedForm").at("m_PropInfo").at("m_Props").asArray()) {
            int64_t type = p.at("m_Type").asInt();
            if (type == 4) continue;   // textures
            const Value& d = p.has("m_DefValue") ? p.at("m_DefValue") : p.at("m_DefValues");
            Vec4 val{static_cast<float>(d.at(size_t(0)).asFloat()), static_cast<float>(d.at(size_t(1)).asFloat()),
                     static_cast<float>(d.at(size_t(2)).asFloat()), static_cast<float>(d.at(size_t(3)).asFloat())};
            out.emplace_back(p.at("m_Name").asStr(), val);
        }
    } catch (const std::exception&) {}
    return out;
}

bool UnityFile::readShaderRenderState(int64_t shaderPathId, ShaderRenderState& out) const {
    const ObjectInfo* o = sf_->find(shaderPathId);
    if (!o) return false;
    try {
        Value v = sf_->read(*o);
        const auto& subs = v.at("m_ParsedForm").at("m_SubShaders").asArray();
        if (subs.empty()) return false;
        const auto& passes = subs[0].at("m_Passes").asArray();
        if (passes.empty()) return false;
        const Value* pick = &passes.front();
        for (const auto& pass : passes) {
            if (std::getenv("CARDBRIDGE_DEBUG_MAT")) {
                std::fprintf(stderr, "shader %s pass %s cull=%g tags:", v.at("m_ParsedForm").at("m_Name").asStr().c_str(), pass.at("m_State").at("m_Name").asStr().c_str(),
                             pass.at("m_State").at("culling").at("val").asFloat());
                const Value& tg = pass.at("m_State").at("m_Tags").at("tags");
                for (const auto& t : tg.asArray()) std::fprintf(stderr, " %s=%s", t.at("first").asStr().c_str(), t.at("second").asStr().c_str());
                for (const auto& t : tg.asMap()) std::fprintf(stderr, " %s=%s", t.first.asStr().c_str(), t.second.asStr().c_str());
                std::fprintf(stderr, " (array %d map %d)\n", tg.isArray() ? 1 : 0, tg.isMap() ? 1 : 0);
            }
            auto lower = [](std::string s) { std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return std::tolower(c); }); return s; };
            bool forward = false;   // Unity stores the tags upper-cased (LIGHTMODE=FORWARDBASE)
            const Value& tags = pass.at("m_State").at("m_Tags").at("tags");   // a map, or an array of first / second pairs
            for (const auto& t : tags.asArray()) forward = forward || (lower(t.at("first").asStr()) == "lightmode" && lower(t.at("second").asStr()) == "forwardbase");
            for (const auto& t : tags.asMap()) forward = forward || (lower(t.first.asStr()) == "lightmode" && lower(t.second.asStr()) == "forwardbase");
            if (forward) { pick = &pass; break; }
        }
        const Value& state = pick->at("m_State");
        const Value& c = state.at("culling");
        out.cull = static_cast<int>(c.at("val").asFloat());
        {
            const std::string name = c.at("name").asStr();
            out.cullProperty = name == "<noninit>" ? std::string() : name;
        }
        {   // ZWrite Off means the pass composites like the game's transparent queue: tested, not written.
            // (A property-driven ZWrite - name set - keeps the safe default, depth written.)
            const Value& zw = state.at("zWrite");
            if (!zw.has("name") || zw.at("name").asStr() == "<noninit>") out.zWrite = zw.at("val").asFloat() != 0.0f;
        }
        {   // The QUEUE tag: a built-in name with an optional "+offset" (e.g. "Transparent+40")
            auto lower2 = [](std::string s) { std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return std::tolower(c); }); return s; };
            const Value& tags = state.at("m_Tags").at("tags");
            std::string q;
            for (const auto& t : tags.asArray()) if (lower2(t.at("first").asStr()) == "queue") q = t.at("second").asStr();
            for (const auto& t : tags.asMap()) if (lower2(t.first.asStr()) == "queue") q = t.second.asStr();
            if (!q.empty()) {
                std::string l = lower2(q);
                int base = 2000;
                if (l.rfind("background", 0) == 0) base = 1000;
                else if (l.rfind("geometrylast", 0) == 0) base = 2500;
                else if (l.rfind("geometry", 0) == 0) base = 2000;
                else if (l.rfind("alphatest", 0) == 0) base = 2450;
                else if (l.rfind("transparent", 0) == 0) base = 3000;
                else if (l.rfind("overlay", 0) == 0) base = 4000;
                const size_t plus = l.find('+');
                if (plus != std::string::npos) base += std::stoi(l.substr(plus + 1));
                out.queue = base;
            }
        }
        return true;
    } catch (const std::exception&) {}
    return false;
}

std::optional<TextureData> UnityFile::readTexture(const PPtr& p, std::string* why) const {
    auto fail = [&](const std::string& m) -> std::optional<TextureData> { if (why) *why = m; return std::nullopt; };
    if (p.isNull()) return fail("no texture assigned");
    if (!p.isLocal()) return fail("texture is in another bundle (" + externalName(p) + ")");
    const ObjectInfo* o = sf_->find(p.pathId);
    if (!o || o->classId != cls::Texture2D) return fail("texture object not found");
    Value v = sf_->read(*o);
    TextureData t;
    t.name = v.at("m_Name").asStr();
    t.width = static_cast<int>(v.at("m_Width").asInt());
    t.height = static_cast<int>(v.at("m_Height").asInt());
    t.unityFormat = static_cast<int>(v.at("m_TextureFormat").asInt());
    t.colorSpace = static_cast<int>(v.at("m_ColorSpace").asInt(1));
    t.wrapMode = static_cast<int>(v.at("m_TextureSettings").at("m_WrapMode").asInt());
    if (std::getenv("CARDBRIDGE_DEBUG_WRAP")) std::fprintf(stderr, "tex %s wrapMode=%d filter=%d fmt=%d cs=%d\n", v.at("m_Name").asStr().c_str(), t.wrapMode, static_cast<int>(v.at("m_TextureSettings").at("m_FilterMode").asInt()), t.unityFormat, t.colorSpace);
    const uint8_t* src = nullptr;
    size_t size = 0;
    const Bytes& inl = v.at("image data").asBin();
    if (!inl.empty()) {
        src = inl.data();
        size = inl.size();
    } else {
        const Value& sd = v.at("m_StreamData");
        const auto* node = bundle_->findNode(sd.at("path").asStr());
        uint64_t off = static_cast<uint64_t>(sd.at("offset").asInt()), sz = static_cast<uint64_t>(sd.at("size").asInt());
        if (!node || off + sz > node->size) return fail("streamed texture data not found");
        src = bundle_->nodeData(*node) + off;
        size = static_cast<size_t>(sz);
    }
    try {
        t.rgba = DecodeTexture(t.unityFormat, t.width, t.height, src, size);
        // Unity stores rows bottom-first; PNG and PMX viewers want top-first.
        // Flipped in place (one row of scratch): a second full-size copy of a
        // 4096 texture is 64 MB held only to reverse its rows.
        const size_t row = static_cast<size_t>(t.width) * 4;
        std::vector<uint8_t> scratch(row);
        for (int y = 0; y < t.height / 2; ++y) {
            uint8_t* a = &t.rgba[static_cast<size_t>(y) * row];
            uint8_t* b = &t.rgba[static_cast<size_t>(t.height - 1 - y) * row];
            std::memcpy(scratch.data(), a, row);
            std::memcpy(a, b, row);
            std::memcpy(b, scratch.data(), row);
        }
    } catch (const FormatError& e) {
        return fail(e.what());
    }
    return t;
}

std::vector<std::pair<std::string, Bytes>> UnityFile::readTextAssets() const {
    std::vector<std::pair<std::string, Bytes>> out;
    for (const auto* o : sf_->ofClass(cls::TextAsset)) {
        Value v = sf_->read(*o);
        const std::string& s = v.at("m_Script").asStr();
        out.emplace_back(v.at("m_Name").asStr(), Bytes(s.begin(), s.end()));
    }
    return out;
}

} // namespace cardbridge::unity
