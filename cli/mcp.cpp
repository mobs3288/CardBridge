// cardbridge mcp - the Model Context Protocol server built into the CLI.
//
//   cardbridge mcp
//
// Speaks MCP over stdio: one JSON-RPC 2.0 message per line on stdin, one reply per line on
// stdout (nothing else is ever printed there; child processes write into a pipe).
//
// Tools:
//   convert         card, library, mods, out, extra - run a conversion, return the exit code and the tail of its log
//   inspect         card, library, mods - parse a card, return the JSON report
//   library_check   library - check an imported library
//   viewer_capture  card, library, mods, wait_seconds, out - open the viewer, wait past the bake and
//                   save a PNG of its window (PrintWindow: works while another app owns the screen)

#include "mcp.h"

#include "core/Version.h"

#include <nlohmann/json.hpp>

#include <cstdio>
#include <cstring>
#include <iostream>
#include <string>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#include <stb_image_write.h>
#endif

namespace cardbridge {

namespace {

using json = nlohmann::json;

#ifdef _WIN32

std::string SelfPath() {
    char buf[MAX_PATH * 4];
    const DWORD n = GetModuleFileNameA(nullptr, buf, sizeof buf);
    return std::string(buf, n);
}

std::string Quote(const std::string& s) { return "\"" + s + "\""; }

// Runs this exe with `args` (a ready command line), capturing its stdout+stderr.
int RunSelf(const std::string& args, std::string& out) {
    out.clear();
    const std::string cmd = Quote(SelfPath()) + " " + args;
    SECURITY_ATTRIBUTES sa{sizeof sa, nullptr, TRUE};
    HANDLE rd = nullptr, wr = nullptr;
    if (!CreatePipe(&rd, &wr, &sa, 0)) return -1;
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
    STARTUPINFOA si{};
    si.cb = sizeof si;
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = wr;
    si.hStdError = wr;
    si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    PROCESS_INFORMATION pi{};
    std::string mutableCmd = cmd;
    if (!CreateProcessA(nullptr, mutableCmd.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
        CloseHandle(rd);
        CloseHandle(wr);
        return -1;
    }
    CloseHandle(wr);
    char buf[4096];
    DWORD got = 0;
    while (ReadFile(rd, buf, sizeof buf, &got, nullptr) && got > 0) out.append(buf, got);
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    CloseHandle(rd);
    return static_cast<int>(code);
}

std::string Tail(const std::string& s, size_t lines) {
    size_t pos = s.size();
    for (size_t i = 0; i < lines && pos > 0; ++i) {
        pos = s.rfind('\n', pos == 0 ? 0 : pos - 1);
        if (pos == std::string::npos) return s;
    }
    return pos == std::string::npos ? s : s.substr(pos + 1);
}

struct FindWindow {
    DWORD pid = 0;
    HWND hwnd = nullptr;
};

BOOL CALLBACK FindWindowProc(HWND hwnd, LPARAM param) {
    FindWindow& f = *reinterpret_cast<FindWindow*>(param);
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid == f.pid && IsWindowVisible(hwnd) && GetWindow(hwnd, GW_OWNER) == nullptr) {
        f.hwnd = hwnd;
        return FALSE;
    }
    return TRUE;
}

json ViewerCapture(const json& args) {
    const std::string card = args.value("card", "");
    if (card.empty()) return {{"ok", false}, {"error", "card is required"}};
    const int waitSec = args.value("wait_seconds", 45);
    const std::string out = args.value("out", "viewer_capture.png");
    std::string cmd = Quote(SelfPath().substr(0, SelfPath().find_last_of("\\/") + 1) + "cardbridge_viewer.exe") + " " + Quote(card);
    if (args.contains("library")) cmd += " --library " + Quote(args["library"].get<std::string>());
    if (args.contains("mods")) cmd += " --mods " + Quote(args["mods"].get<std::string>());
    STARTUPINFOA si{};
    si.cb = sizeof si;
    PROCESS_INFORMATION pi{};
    std::string mutableCmd = cmd;
    if (!CreateProcessA(nullptr, mutableCmd.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi))
        return {{"ok", false}, {"error", "could not start the viewer"}};
    const DWORD deadline = GetTickCount() + static_cast<DWORD>(waitSec) * 1000;
    FindWindow fw;
    fw.pid = pi.dwProcessId;
    HWND hwnd = nullptr;
    while (GetTickCount() < deadline) {   // the window appears in seconds; the bake finishes after it
        Sleep(500);
        fw.hwnd = nullptr;
        EnumWindows(FindWindowProc, reinterpret_cast<LPARAM>(&fw));
        if (fw.hwnd) hwnd = fw.hwnd;
        if (WaitForSingleObject(pi.hProcess, 0) == WAIT_OBJECT_0) break;
    }
    json res;
    if (!hwnd) {
        res = {{"ok", false}, {"error", "the viewer showed no window (another app may hold the GPU, or it exited)"}};
    } else {
        Sleep(2000);
        RECT rc{};
        GetWindowRect(hwnd, &rc);
        const int w = rc.right - rc.left, h = rc.bottom - rc.top;
        HDC screen = GetDC(nullptr);
        HDC mem = CreateCompatibleDC(screen);
        HBITMAP bmp = CreateCompatibleBitmap(screen, w, h);
        HGDIOBJ old = SelectObject(mem, bmp);
        PrintWindow(hwnd, mem, 0);
        BITMAPINFO bi{};
        bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bi.bmiHeader.biWidth = w;
        bi.bmiHeader.biHeight = -h;
        bi.bmiHeader.biPlanes = 1;
        bi.bmiHeader.biBitCount = 32;
        bi.bmiHeader.biCompression = BI_RGB;
        std::vector<uint8_t> px(static_cast<size_t>(w) * h * 4);
        GetDIBits(mem, bmp, 0, static_cast<UINT>(h), px.data(), &bi, DIB_RGB_COLORS);
        for (size_t i = 0; i + 3 < px.size(); i += 4) std::swap(px[i], px[i + 2]);   // BGRA -> RGBA
        const bool saved = stbi_write_png(out.c_str(), w, h, 4, px.data(), w * 4) != 0;
        SelectObject(mem, old);
        DeleteObject(bmp);
        DeleteDC(mem);
        ReleaseDC(nullptr, screen);
        res = saved ? json{{"ok", true}, {"path", out}, {"width", w}, {"height", h}}
                    : json{{"ok", false}, {"error", "could not write " + out}};
    }
    PostMessage(hwnd ? hwnd : nullptr, WM_CLOSE, 0, 0);
    if (WaitForSingleObject(pi.hProcess, 5000) != WAIT_OBJECT_0) TerminateProcess(pi.hProcess, 0);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return res;
}

json CallTool(const std::string& name, const json& args) {
    if (name == "viewer_capture") return ViewerCapture(args);
    std::string line;
    if (name == "convert") {
        const std::string card = args.value("card", "");
        if (card.empty()) return {{"ok", false}, {"error", "card is required"}};
        line = "convert " + Quote(card);
        if (args.contains("library")) line += " --library " + Quote(args["library"].get<std::string>());
        if (args.contains("mods")) line += " --mods " + Quote(args["mods"].get<std::string>());
        if (args.contains("out")) line += " --out " + Quote(args["out"].get<std::string>());
        if (args.contains("extra")) line += " " + args["extra"].get<std::string>();
    } else if (name == "inspect") {
        const std::string card = args.value("card", "");
        if (card.empty()) return {{"ok", false}, {"error", "card is required"}};
        line = "inspect " + Quote(card) + " --json";
        if (args.contains("library")) line += " --library " + Quote(args["library"].get<std::string>());
        if (args.contains("mods")) line += " --mods " + Quote(args["mods"].get<std::string>());
    } else if (name == "library_check") {
        const std::string lib = args.value("library", "");
        if (lib.empty()) return {{"ok", false}, {"error", "library is required"}};
        line = "library check --library " + Quote(lib);
    } else {
        return {{"ok", false}, {"error", "unknown tool " + name}};
    }
    std::string out;
    const int code = RunSelf(line, out);
    json res = {{"ok", code == 0}, {"exit", code}, {"output", Tail(out, 60)}};
    return res;
}

#endif

json ToolDefs() {
    return json::array({
        {{"name", "convert"},
         {"description", "Convert a Koikatsu card to PMX (or another format). Returns the exit code and the tail of the log."},
         {"inputSchema", {{"type", "object"},
                          {"properties", {{"card", {{"type", "string"}, {"description", "the card .png"}}},
                                          {"library", {{"type", "string"}}},
                                          {"mods", {{"type", "string"}}},
                                          {"out", {{"type", "string"}, {"description", "output folder"}}},
                                          {"extra", {{"type", "string"}, {"description", "extra CLI flags, e.g. --auto-cloth"}}}}},
                          {"required", json::array({"card"})}}}},
        {{"name", "inspect"},
         {"description", "Parse a card and return its JSON report (parts, mods, outfits...)."},
         {"inputSchema", {{"type", "object"},
                          {"properties", {{"card", {{"type", "string"}}}, {"library", {{"type", "string"}}}, {"mods", {{"type", "string"}}}}},
                          {"required", json::array({"card"})}}}},
        {{"name", "library_check"},
         {"description", "Check an imported CardBridge asset library."},
         {"inputSchema", {{"type", "object"}, {"properties", {{"library", {{"type", "string"}}}}}, {"required", json::array({"library"})}}}},
        {{"name", "viewer_capture"},
         {"description", "Open the viewer on a card, wait past the bake and save a PNG of its window (PrintWindow - works while another app owns the screen)."},
         {"inputSchema", {{"type", "object"},
                          {"properties", {{"card", {{"type", "string"}}},
                                          {"library", {{"type", "string"}}},
                                          {"mods", {{"type", "string"}}},
                                          {"wait_seconds", {{"type", "integer"}, {"description", "default 45"}}},
                                          {"out", {{"type", "string"}, {"description", "PNG path"}}}}},
                          {"required", json::array({"card"})}}}},
    });
}

void Send(const json& j) {
    const std::string s = j.dump();
    std::fwrite(s.data(), 1, s.size(), stdout);
    std::fputc('\n', stdout);
    std::fflush(stdout);
}

} // namespace

int RunMcpServer() {
    std::string line;
    while (std::getline(std::cin, line)) {
        if (line.empty()) continue;
        json req;
        try { req = json::parse(line); } catch (...) { continue; }
        const std::string method = req.value("method", "");
        const bool hasId = req.contains("id");
        const json id = hasId ? req["id"] : json();
        if (method == "initialize") {
            Send({{"jsonrpc", "2.0"}, {"id", id},
                  {"result", {{"protocolVersion", "2024-11-05"},
                              {"capabilities", {{"tools", json::object()}}},
                              {"serverInfo", {{"name", "cardbridge"}, {"version", CARDBRIDGE_VERSION}}}}}});
        } else if (method == "notifications/initialized") {
            // no reply
        } else if (method == "tools/list") {
            Send({{"jsonrpc", "2.0"}, {"id", id}, {"result", {{"tools", ToolDefs()}}}});
        } else if (method == "tools/call") {
            const json params = req.value("params", json::object());
            const std::string name = params.value("name", "");
            const json args = params.value("arguments", json::object());
#ifdef _WIN32
            const json r = CallTool(name, args);
#else
            const json r = {{"ok", false}, {"error", "the mcp tools are Windows-only"}};
#endif
            Send({{"jsonrpc", "2.0"}, {"id", id},
                  {"result", {{"content", json::array({json{{"type", "text"}, {"text", r.dump(1)}}})},
                              {"isError", !r.value("ok", true)}}}});
        } else if (hasId) {
            Send({{"jsonrpc", "2.0"}, {"id", id}, {"error", {{"code", -32601}, {"message", "method not found: " + method}}}});
        }
    }
    return 0;
}

} // namespace cardbridge
