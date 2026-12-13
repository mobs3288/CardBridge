// viewer fragment: dialogs, settings, paths, library helpers (included in order by main.cpp)

std::string WideToUtf8(const std::wstring& w) {
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    std::string s(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), s.data(), n, nullptr, nullptr);
    return s;
}
std::wstring Utf8ToWide(const std::string& s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
    return w;
}
std::string Slashes(std::string s) {
    for (char& c : s) if (c == '\\') c = '/';
    return s;
}
double NowMs() {
    static const double perMs = [] { LARGE_INTEGER f; QueryPerformanceFrequency(&f); return static_cast<double>(f.QuadPart) / 1000.0; }();
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    return static_cast<double>(c.QuadPart) / perMs;
}
std::string SafeStem(std::string s) {
    for (char& c : s)
        if (c == '<' || c == '>' || c == ':' || c == '"' || c == '/' || c == '\\' || c == '|' || c == '?' || c == '*' ||
            static_cast<unsigned char>(c) < 32)
            c = '_';
    while (!s.empty() && (s.back() == ' ' || s.back() == '.')) s.pop_back();
    return s.empty() ? std::string("character") : s;
}

std::string SettingsPath() {
    const char* base = std::getenv("LOCALAPPDATA");
    return std::string(base ? Slashes(base) : ".") + "/CardBridge/viewer.json";
}
std::string ModCachePath() {
    const char* base = std::getenv("LOCALAPPDATA");
    return std::string(base ? Slashes(base) : ".") + "/CardBridge/modindex.json";
}

// The folder the mod index was last built for (the cache stores it), so the viewer finds the mods without asking.
std::string CachedModsRoot() {
    try {
        Bytes b = fileio::ReadFile(ModCachePath());
        auto j = nlohmann::json::parse(std::string(b.begin(), b.end()));
        return Slashes(j.value("root", ""));
    } catch (...) { return {}; }
}

// Independent folder pairs per source game. The legacy top-level library/mods
// fields remain as the *effective* paths for this run, so older viewer.json
// files and --library/--mods overrides keep working unchanged.
struct ProfilePaths {
    std::string library, mods;
    bool noMods = false;
};

constexpr const char* kProfileKK = "koikatsu";
constexpr const char* kProfileKKS = "koikatsu-sunshine";

const char* ProfileKey(library::SourceGame g) {
    return g == library::SourceGame::KoikatsuSunshine ? kProfileKKS : kProfileKK;
}
const char* ProfileKey(card::CardFamily f) {
    return f == card::CardFamily::KoikatsuSunshine ? kProfileKKS : kProfileKK;
}
const char* ProfileLabel(const std::string& key) {
    return key == kProfileKKS ? "Koikatsu Sunshine (KKS)" : "Koikatsu (KK)";
}

struct Settings {
    std::string library, mods;
    std::string exportDir;   // where exports go without asking; empty = ask every time
    std::string exportFormat = "pmx";   // pmx | glb | gltf | obj (the toolbar's format chip)
    std::string layers;      // an extra folder of shader layers (.hlsl)
    std::string gpu = "auto";   // "auto" (discrete GPU first), "hardware", "warp" (CPU), "software" (software renderer); next start
    std::string skin = "gpu";   // "gpu" (compute shader) or "cpu" (CPU skinning loop)
    bool noMods = false;     // the user chose "no mods folder": do not fall back to the one the index cache remembers
    // Per-game folder pairs. Keys are kProfileKK / kProfileKKS. Missing entries
    // are migrated from the legacy effective paths by LoadSettings.
    std::map<std::string, ProfilePaths> profiles;
    std::string activeProfile = kProfileKK;
    std::string viewMode = "lit";   // the viewport diagnostic mode (spec S13): see exporter::ViewModeName/FromName
    // Automatic skin shading (garment of the body): independent settings, persisted here for new cards and the CLI:
    // how strong the cleavage is, how strong the fold under the breasts is, how far up the chest the cleavage shading
    // reaches, and how wide the cleavage line runs.
    float skinShade = 1.5f;          // cleavage shading strength (0 = off, up to 2)
    float skinShadeUnder = 1.0f;     // under-breast fold shading strength (0 = off, up to 2)
    float skinShadeTop = 1.2f;       // cleavage extent: 0 = none, 1 = the full breast line, 2 = toward the base of the neck
    float skinShadeWidth = 0.6f;     // cleavage width: 0.1 = hairline, 1 = the default, 2 = a broad gradient
    float skinAo = 0.85f;              // Koikatsu's own look baked into the skin (base body normal lighting + the detailId line mask); 0 = off
    float faceMakeup = 1.0f;           // the card's 3D face makeup / gloss highlights (1 = the card, 0 = clean); persisted for new cards
    float noseRidge = 1.0f;            // head-mod centre nose ridge presentation (1 = authored, 0 = off, 2 = stronger)
    float noseRidgeOpacity = 1.0f;     // independent opacity layer (0 = invisible, 1 = fully visible)
    // The physical breast / hip jiggle settings, persisted here for new cards and the export (the Look tab edits the live set).
    assemble::JiggleSettings jiggle;   // defaults: the Natural preset
    bool braAwarePhysics = true;    // Bra-Aware Breast Physics: ON, including configs written before this setting existed
    // Display names for morphs in the Morphs tab (display only: the PMX still carries the original names, MMD motions key morphs by name).
    std::map<std::string, std::string> morphAliases;   // original morph name -> the display name the user typed
};
Settings LoadSettings() {
    Settings s;
    try {
        auto j = nlohmann::json::parse([] { Bytes b = fileio::ReadFile(SettingsPath()); return std::string(b.begin(), b.end()); }());
        s.library = j.value("library", "");
        s.mods = j.value("mods", "");
        s.exportDir = j.value("exportDir", "");
        s.exportFormat = j.value("exportFormat", "pmx");
        s.layers = j.value("layers", "");
        s.gpu = j.value("gpu", "auto");
        s.skin = j.value("skin", "gpu");
        s.noMods = j.value("noMods", false);
        // Migration: an older config has only the effective library/mods paths.
        // Seed both profiles with them so no setting is lost, then let the
        // stored profiles (if any) override. The effective paths stay as-is.
        ProfilePaths legacy{s.library, s.mods, s.noMods};
        s.profiles[kProfileKK] = legacy;
        s.profiles[kProfileKKS] = legacy;
        if (const auto it = j.find("profiles"); it != j.end() && it->is_object())
            for (const auto& [key, val] : it->items()) {
                if (!val.is_object() || (key != kProfileKK && key != kProfileKKS)) continue;
                ProfilePaths p;
                p.library = val.value("library", "");
                p.mods = val.value("mods", "");
                p.noMods = val.value("noMods", false);
                s.profiles[key] = p;
            }
        std::string wanted = j.value("activeProfile", "");
        if (wanted.empty()) {
            // A library imported by this build records its game; use it to
            // choose the initial profile instead of guessing from path names.
            const auto info = library::ReadGameInfo(s.library);
            wanted = ProfileKey(info.game);
            if (info.game == library::SourceGame::Unknown) wanted = kProfileKK;
        }
        s.activeProfile = (wanted == kProfileKKS) ? kProfileKKS : kProfileKK;
        s.viewMode = j.value("viewMode", "lit");
        s.skinShade = static_cast<float>(j.value("skinShade", 1.5));
        s.skinShadeUnder = static_cast<float>(j.value("skinShadeUnder", 1.0));
        s.skinShadeTop = static_cast<float>(j.value("skinShadeTop", 1.2));
        s.skinShadeWidth = static_cast<float>(j.value("skinShadeWidth", 0.6));
        s.skinAo = static_cast<float>(j.value("skinAo", 0.85));
        s.faceMakeup = static_cast<float>(j.value("faceMakeup", 1.0));
        s.noseRidge = static_cast<float>(j.value("noseRidge", 1.0));
        s.noseRidgeOpacity = static_cast<float>(j.value("noseRidgeOpacity", 1.0));
        s.braAwarePhysics = j.value("braAwarePhysics", true);   // missing key in an older config => ON
        if (j.value("jiggle", nlohmann::json::object()).is_object()) {
            const auto& jj = j["jiggle"];
            auto num = [&jj](const char* key, float def) {
                const auto it = jj.find(key);
                return (it != jj.end() && it->is_number()) ? static_cast<float>(it->get<double>()) : def;
            };
            assemble::JiggleSettings js;
            js.mass = num("mass", js.mass);
            js.stiffness = num("stiffness", js.stiffness);
            js.damping = num("damping", js.damping);
            js.gravity = num("gravity", js.gravity);
            js.amplitudeVertical = num("amplitude_vertical", js.amplitudeVertical);
            js.amplitudeHorizontal = num("amplitude_horizontal", js.amplitudeHorizontal);
            js.amplitudeDepth = num("amplitude_depth", js.amplitudeDepth);
            js.rotationStrength = num("rotation_strength", js.rotationStrength);
            js.strength = num("strength", js.strength);
            js.simulationHz = num("simulation_hz", js.simulationHz);
            js = assemble::SanitizeJiggleSettings(js);
            s.jiggle = js;
        }
        if (const auto it = j.find("morphAliases"); it != j.end() && it->is_object())
            for (const auto& [k, v] : it->items())
                if (v.is_string() && !v.get_ref<const std::string&>().empty()) s.morphAliases[k] = v.get<std::string>();
    } catch (...) {}
    return s;
}
void SaveSettings(const Settings& s) {
    try {
        fileio::CreateDirectories(SettingsPath().substr(0, SettingsPath().find_last_of('/')));
        nlohmann::json j;
        j["library"] = s.library;
        j["mods"] = s.mods;
        j["exportDir"] = s.exportDir;
        j["exportFormat"] = s.exportFormat;
        j["layers"] = s.layers;
        j["gpu"] = s.gpu;
        j["skin"] = s.skin;
        j["noMods"] = s.noMods;
        j["activeProfile"] = s.activeProfile;
        nlohmann::json profiles = nlohmann::json::object();
        for (const char* key : {kProfileKK, kProfileKKS}) {
            auto it = s.profiles.find(key);
            ProfilePaths p = it != s.profiles.end() ? it->second : ProfilePaths{};
            profiles[key] = {{"library", p.library}, {"mods", p.mods}, {"noMods", p.noMods}};
        }
        j["profiles"] = std::move(profiles);
        j["viewMode"] = s.viewMode;
        j["skinShade"] = s.skinShade;
        j["skinShadeUnder"] = s.skinShadeUnder;
        j["skinShadeTop"] = s.skinShadeTop;
        j["skinShadeWidth"] = s.skinShadeWidth;
        j["skinAo"] = s.skinAo;
        j["faceMakeup"] = s.faceMakeup;
        j["noseRidge"] = s.noseRidge;
        j["noseRidgeOpacity"] = s.noseRidgeOpacity;
        j["braAwarePhysics"] = s.braAwarePhysics;
        j["jiggle"] = {{"mass", s.jiggle.mass}, {"stiffness", s.jiggle.stiffness}, {"damping", s.jiggle.damping}, {"gravity", s.jiggle.gravity},
                       {"amplitude_vertical", s.jiggle.amplitudeVertical}, {"amplitude_horizontal", s.jiggle.amplitudeHorizontal},
                       {"amplitude_depth", s.jiggle.amplitudeDepth}, {"rotation_strength", s.jiggle.rotationStrength},
                       {"strength", s.jiggle.strength}, {"simulation_hz", s.jiggle.simulationHz}};
        if (!s.morphAliases.empty()) j["morphAliases"] = s.morphAliases;
        fileio::WriteTextFile(SettingsPath(), j.dump(2));
    } catch (...) {}
}

// ---- dialogs and first-run defaults ------------------------------------------------------------------------------------
// The modern folder picker (Explorer-style: address bar, search, navigation pane) instead of the legacy
// SHBrowseForFolderW tree. `title` becomes the picker's heading, e.g. "Choose your Koikatsu mods folder".
// Returns forward-slashed UTF-8, empty on cancel.
std::string PickFolder(HWND owner, const wchar_t* title) {
    IFileOpenDialog* dlg = nullptr;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dlg))) || !dlg) return {};
    DWORD opts = 0;
    if (SUCCEEDED(dlg->GetOptions(&opts))) dlg->SetOptions(opts | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_NOCHANGEDIR);
    dlg->SetTitle(title);   // the heading inside the dialog
    dlg->SetOkButtonLabel(L"Select Folder");
    std::string out;
    if (SUCCEEDED(dlg->Show(owner))) {
        IShellItem* item = nullptr;
        if (SUCCEEDED(dlg->GetResult(&item)) && item) {
            PWSTR path = nullptr;
            if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path)) && path) {
                out = Slashes(WideToUtf8(path));
                CoTaskMemFree(path);
            }
            item->Release();
        }
    }
    dlg->Release();
    return out;
}

std::string PickCard(HWND owner) {
    wchar_t file[1024] = L"";
    OPENFILENAMEW of{};
    of.lStructSize = sizeof of;
    of.hwndOwner = owner;
    of.lpstrFilter = L"Koikatsu cards and PMX models (*.png;*.pmx)\0*.png;*.pmx\0Koikatsu cards (*.png)\0*.png\0PMX models (*.pmx)\0*.pmx\0All files\0*.*\0";
    of.lpstrFile = file;
    of.nMaxFile = 1024;
    of.lpstrTitle = L"Open a Koikatsu card or a PMX model";
    of.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
    return GetOpenFileNameW(&of) ? Slashes(WideToUtf8(file)) : std::string();
}

bool Exists(const std::string& p) { return GetFileAttributesW(Utf8ToWide(p).c_str()) != INVALID_FILE_ATTRIBUTES; }

// Where a library the viewer builds itself goes (beside its settings), so the single exe needs no folder of its own.
std::string DefaultLibraryDir() {
    const char* base = std::getenv("LOCALAPPDATA");
    return std::string(base ? Slashes(base) : ".") + "/CardBridge/library";
}

// The asset library normally sits in the CardBridge folder (library_full, else library): look from the exe upwards, then in the
// viewer's own folder under %LOCALAPPDATA%.
std::string FindLibrary() {
    wchar_t exe[MAX_PATH];
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    std::string dir = Slashes(WideToUtf8(exe));
    for (int up = 0; up < 5; ++up) {
        dir = dir.substr(0, dir.find_last_of('/'));
        for (const char* sub : {"/cardbridge/library_full", "/library_full", "/cardbridge/library", "/library"})
            if (Exists(dir + sub + "/abdata") || Exists(dir + sub + "/library.json")) return dir + sub;
        if (dir.find('/') == std::string::npos) break;
    }
    const std::string own = DefaultLibraryDir();
    if (Exists(own + "/abdata")) return own;
    return {};
}

// Where the extra shader layers live: CARDBRIDGE_LAYERS, a layers folder in the library, then the repository's cardbridge/layers
// found from the exe upwards.
std::vector<std::string> LayerFolders(const std::string& library, const std::string& extra = std::string()) {
    std::vector<std::string> out;
    if (!extra.empty()) out.push_back(extra);
    if (const char* env = std::getenv("CARDBRIDGE_LAYERS")) out.push_back(Slashes(env));
    if (!library.empty()) out.push_back(library + "/layers");
    wchar_t exe[MAX_PATH];
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    std::string dir = Slashes(WideToUtf8(exe));
    for (int up = 0; up < 5; ++up) {
        dir = dir.substr(0, dir.find_last_of('/'));
        for (const char* sub : {"/cardbridge/layers", "/layers"})
            if (Exists(dir + sub)) out.push_back(dir + sub);
        if (dir.find('/') == std::string::npos) break;
    }
    return out;
}

