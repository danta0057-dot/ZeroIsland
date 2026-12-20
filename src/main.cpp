#define NOMINMAX
#include <windows.h>
#include <dwmapi.h>
#include <shellapi.h>
#include <commdlg.h>
#include <shlobj.h>
#include <ole2.h>
#include <wrl.h>
#include <WebView2.h>
#include <filesystem>
#include <string>
#include <vector>
#include <mutex>
#include <thread>
#include <algorithm>
#include <fstream>
#include "Json.hpp"
#include "Config.hpp"
#include "AudioEngine.hpp"
#include "MediaEngine.hpp"
#include "SystemMonitor.hpp"

using Microsoft::WRL::ComPtr;
using Microsoft::WRL::Callback;

namespace zi {

static constexpr UINT WM_TRAY = WM_APP + 10;
static constexpr UINT WM_PUSH_JSON = WM_APP + 11;
static constexpr UINT ID_TRAY_SHOW = 1001;
static constexpr UINT ID_TRAY_QUIT = 1002;
static constexpr UINT_PTR TIMER_HOVER = 1;
static constexpr UINT_PTR TIMER_BATT = 2;

static constexpr int BASE_WIN_W = 440;
static constexpr int BASE_WIN_H = 540;

struct AppState {
    HWND hwnd = nullptr;
    ComPtr<ICoreWebView2Controller> controller;
    ComPtr<ICoreWebView2> webview;
    NOTIFYICONDATAW nid{};
    MediaEngine media;
    SystemMonitor sys;

    RECT islandRectCss{ 160, 8, 280, 42 };
    bool hasIslandRect = false;
    bool hoverFromUi = false;
    bool visible = true;

    std::string lang = "ru";
    bool bindsPaused = false;
    bool quickOpen = false;
    bool focusOn = false;
    bool blurActive = false;
    struct ClipItem { std::string text; double at = 0; };
    std::vector<ClipItem> clipHistory;
    std::mutex clipMu;

    std::mutex pushMu;
    std::vector<std::string> pushQueue;

    bool dragging = false;
};

static AppState g_app;

static float getDpiScale(HWND hwnd) {
    UINT dpi = hwnd ? GetDpiForWindow(hwnd) : 96;
    if (dpi == 0) dpi = 96;
    return static_cast<float>(dpi) / 96.0f;
}

static int winW() { return static_cast<int>(std::lround(BASE_WIN_W * getDpiScale(g_app.hwnd))); }
static int winH() { return static_cast<int>(std::lround(BASE_WIN_H * getDpiScale(g_app.hwnd))); }

static void applyIslandRegion() {
    if (!g_app.hwnd) return;
    if (g_app.quickOpen) {
        // Full window active while quick panel (calc/translate) is open
        SetWindowRgn(g_app.hwnd, nullptr, TRUE);
        return;
    }
    float s = getDpiScale(g_app.hwnd);
    int pad = static_cast<int>(std::lround(6 * s));
    int l = std::max(0, static_cast<int>(std::lround(g_app.islandRectCss.left * s)) - pad);
    int t = std::max(0, static_cast<int>(std::lround(g_app.islandRectCss.top * s)) - pad);
    int r = std::min(winW(), static_cast<int>(std::lround(g_app.islandRectCss.right * s)) + pad);
    int b = std::min(winH(), static_cast<int>(std::lround(g_app.islandRectCss.bottom * s)) + pad);
    if (r <= l || b <= t) return;
    int rad = static_cast<int>(std::lround(28 * s));
    HRGN rgn = CreateRoundRectRgn(l, t, r + 1, b + 1, rad, rad);
    SetWindowRgn(g_app.hwnd, rgn, TRUE);
}

static void enqueuePush(const std::string& jsonStr) {
    {
        std::lock_guard<std::mutex> lk(g_app.pushMu);
        g_app.pushQueue.push_back(jsonStr);
    }
    if (g_app.hwnd) PostMessageW(g_app.hwnd, WM_PUSH_JSON, 0, 0);
}

static void pushEvent(const std::string& name, const Json& data) {
    Json msg = Json::makeObj();
    msg.set("type", Json::makeStr("ev"));
    msg.set("name", Json::makeStr(name));
    msg.set("data", data);
    enqueuePush(msg.dump());
}

static void pushResult(double id, const Json& value) {
    Json msg = Json::makeObj();
    msg.set("type", Json::makeStr("res"));
    msg.set("id", Json::makeNum(id));
    msg.set("value", value);
    enqueuePush(msg.dump());
}

static void flushPushQueue() {
    if (!g_app.webview) return;
    std::vector<std::string> batch;
    {
        std::lock_guard<std::mutex> lk(g_app.pushMu);
        batch.swap(g_app.pushQueue);
    }
    for (const auto& s : batch) {
        std::wstring ws = toWide(s);
        g_app.webview->PostWebMessageAsJson(ws.c_str());
    }
}

static double nowMs() {
    FILETIME ft{};
    GetSystemTimeAsFileTime(&ft);
    uint64_t t = (static_cast<uint64_t>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime;
    return static_cast<double>((t - 116444736000000000ULL) / 10000ULL);
}

static RECT getWorkAreaForDisplay(int targetIdx) {
    struct MonCtx { int idx = 0; int target = 0; bool ok = false; RECT wa{}; } ctx{ 0, targetIdx, false, {} };
    EnumDisplayMonitors(nullptr, nullptr, [](HMONITOR hm, HDC, LPRECT, LPARAM lp) -> BOOL {
        auto* c = reinterpret_cast<MonCtx*>(lp);
        if (c->idx == c->target) {
            MONITORINFO mi{};
            mi.cbSize = sizeof(mi);
            if (GetMonitorInfoW(hm, &mi)) { c->wa = mi.rcWork; c->ok = true; }
            return FALSE;
        }
        c->idx++;
        return TRUE;
    }, reinterpret_cast<LPARAM>(&ctx));
    if (!ctx.ok) SystemParametersInfoW(SPI_GETWORKAREA, 0, &ctx.wa, 0);
    return ctx.wa;
}

static void positionWindowForCustom(const Json& c) {
    int dispId = c.has("displayId") ? c.get("displayId").asInt(0) : 0;
    RECT wa = getWorkAreaForDisplay(dispId);
    int w = winW(), h = winH();
    std::string pos = c.has("position") ? c.get("position").asStr() : "center";
    int x = wa.left + ((wa.right - wa.left) - w) / 2;
    int y = wa.top + 4;
    if (pos == "left") {
        x = wa.left + 4;
        y = wa.top + ((wa.bottom - wa.top) - h) / 2;
    } else if (pos == "right") {
        x = wa.right - w - 4;
        y = wa.top + ((wa.bottom - wa.top) - h) / 2;
    } else if (pos == "bottom") {
        x = wa.left + ((wa.right - wa.left) - w) / 2;
        y = wa.bottom - h - 4;
    } else if (pos == "custom" && c.has("posX") && c.get("posX").isNum() && c.has("posY") && c.get("posY").isNum()) {
        x = c.get("posX").asInt();
        y = c.get("posY").asInt();
    }
    SetWindowPos(g_app.hwnd, HWND_TOPMOST, x, y, w, h, SWP_NOACTIVATE);
}

static void positionWindowTopCenter() {
    positionWindowForCustom(Json::makeObj());
}

static void applyWindowPosFromCustom() {
    Json c = loadJsonFile("custom.json", Json::makeObj());
    positionWindowForCustom(c);
}

static std::string pickFileDialog(const wchar_t* filter, const wchar_t* title) {
    wchar_t buf[MAX_PATH] = {};
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = g_app.hwnd;
    ofn.lpstrFilter = filter;
    ofn.lpstrFile = buf;
    ofn.nMaxFile = MAX_PATH;
    ofn.lpstrTitle = title;
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
    if (GetOpenFileNameW(&ofn)) return toUtf8(buf);
    return "";
}

static std::string getClipboardText() {
    std::string out;
    if (!OpenClipboard(g_app.hwnd)) return out;
    HANDLE h = GetClipboardData(CF_UNICODETEXT);
    if (h) {
        auto* p = static_cast<const wchar_t*>(GlobalLock(h));
        if (p) {
            out = toUtf8(p);
            GlobalUnlock(h);
        }
    }
    CloseClipboard();
    return out;
}

static void setClipboardText(const std::string& utf8) {
    std::wstring w = toWide(utf8);
    if (!OpenClipboard(g_app.hwnd)) return;
    EmptyClipboard();
    size_t bytes = (w.size() + 1) * sizeof(wchar_t);
    HGLOBAL hg = GlobalAlloc(GMEM_MOVEABLE, bytes);
    if (hg) {
        void* dst = GlobalLock(hg);
        if (dst) {
            memcpy(dst, w.c_str(), bytes);
            GlobalUnlock(hg);
            SetClipboardData(CF_UNICODETEXT, hg);
        } else {
            GlobalFree(hg);
        }
    }
    CloseClipboard();
}

static std::string readFileAsDataUrl(const std::string& pathUtf8) {
    std::filesystem::path p = toWide(pathUtf8);
    std::ifstream ifs(p, std::ios::binary);
    if (!ifs.is_open()) return "";
    std::vector<unsigned char> buf((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
    if (buf.empty() || buf.size() > 6 * 1024 * 1024) return "";
    std::string ext = p.extension().string();
    std::transform(ext.begin(), ext.end(), ext.begin(), ::tolower);
    std::string mime = "image/png";
    if (ext == ".jpg" || ext == ".jpeg") mime = "image/jpeg";
    else if (ext == ".webp") mime = "image/webp";
    else if (ext == ".gif") mime = "image/gif";
    else if (ext == ".wav") mime = "audio/wav";
    else if (ext == ".mp3") mime = "audio/mpeg";
    else if (ext == ".ogg") mime = "audio/ogg";
    return "data:" + mime + ";base64," + base64Encode(buf.data(), buf.size());
}

static std::string todayKey() {
    SYSTEMTIME st{};
    GetLocalTime(&st);
    char buf[16];
    std::snprintf(buf, sizeof(buf), "%04d-%02d-%02d", st.wYear, st.wMonth, st.wDay);
    return buf;
}

static void recordStat(const std::string& name) {
    if (name.empty()) return;
    Json all = loadJsonFile("stats.json", Json::makeObj());
    if (!all.isObj()) all = Json::makeObj();
    std::string day = todayKey();
    Json d = all.has(day) && all.get(day).isObj() ? all.get(day) : Json::makeObj();
    int cur = d.has(name) ? d.get(name).asInt(0) : 0;
    d.set(name, Json::makeNum(cur + 1));
    all.set(day, d);
    saveJsonFile("stats.json", all);
}

static std::string extractAppIconDataUrl(const std::string& pathUtf8) {
    if (pathUtf8.empty()) return "";
    SHFILEINFOW sfi{};
    if (!SHGetFileInfoW(toWide(pathUtf8).c_str(), 0, &sfi, sizeof(sfi), SHGFI_ICON | SHGFI_LARGEICON) || !sfi.hIcon)
        return "";

    constexpr int SZ = 32;
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = SZ;
    bi.bmiHeader.biHeight = SZ; // bottom-up BMP
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;

    void* bits = nullptr;
    HDC hdc = GetDC(nullptr);
    HBITMAP hbm = CreateDIBSection(hdc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    std::string out;
    if (hbm && bits) {
        HDC mem = CreateCompatibleDC(hdc);
        HGDIOBJ old = SelectObject(mem, hbm);
        memset(bits, 0, SZ * SZ * 4);
        DrawIconEx(mem, 0, 0, sfi.hIcon, SZ, SZ, 0, nullptr, DI_NORMAL);
        SelectObject(mem, old);
        DeleteDC(mem);

        const size_t pixelBytes = SZ * SZ * 4;
        std::vector<unsigned char> bmp(sizeof(BITMAPFILEHEADER) + sizeof(BITMAPINFOHEADER) + pixelBytes);
        BITMAPFILEHEADER bfh{};
        bfh.bfType = 0x4D42;
        bfh.bfOffBits = sizeof(BITMAPFILEHEADER) + sizeof(BITMAPINFOHEADER);
        bfh.bfSize = static_cast<DWORD>(bmp.size());
        memcpy(bmp.data(), &bfh, sizeof(bfh));
        memcpy(bmp.data() + sizeof(bfh), &bi.bmiHeader, sizeof(bi.bmiHeader));
        memcpy(bmp.data() + bfh.bfOffBits, bits, pixelBytes);
        out = "data:image/bmp;base64," + base64Encode(bmp.data(), bmp.size());
    }
    if (hbm) DeleteObject(hbm);
    if (hdc) ReleaseDC(nullptr, hdc);
    DestroyIcon(sfi.hIcon);
    return out;
}

static bool focusWindowMatching(const std::string& appHint, const std::string& titleHint) {
    auto lower = [](std::string s) {
        std::transform(s.begin(), s.end(), s.begin(), ::tolower);
        return s;
    };
    struct SearchCtx {
        std::string app;
        std::string title;
        HWND found = nullptr;
    } ctx{ lower(appHint), lower(titleHint), nullptr };

    if (ctx.app.empty() && ctx.title.empty()) return false;

    EnumWindows([](HWND hwnd, LPARAM lp) -> BOOL {
        auto* c = reinterpret_cast<SearchCtx*>(lp);
        if (!IsWindowVisible(hwnd) || hwnd == g_app.hwnd) return TRUE;
        wchar_t wt[256] = {};
        GetWindowTextW(hwnd, wt, 256);
        std::string title = toUtf8(wt);
        std::transform(title.begin(), title.end(), title.begin(), ::tolower);
        if (title.empty()) return TRUE;

        DWORD pid = 0;
        GetWindowThreadProcessId(hwnd, &pid);
        std::string exe;
        if (pid) {
            HANDLE hp = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
            if (hp) {
                wchar_t ep[MAX_PATH] = {};
                DWORD sz = MAX_PATH;
                if (QueryFullProcessImageNameW(hp, 0, ep, &sz)) {
                    exe = toUtf8(std::filesystem::path(ep).stem().wstring());
                    std::transform(exe.begin(), exe.end(), exe.begin(), ::tolower);
                }
                CloseHandle(hp);
            }
        }
        bool matchApp = !c->app.empty() && ((!exe.empty() && (c->app.find(exe) != std::string::npos || exe.find(c->app) != std::string::npos)));
        bool matchTitle = !c->title.empty() && title.find(c->title) != std::string::npos;
        if (matchApp || matchTitle) {
            c->found = hwnd;
            return FALSE;
        }
        return TRUE;
    }, reinterpret_cast<LPARAM>(&ctx));

    if (ctx.found) {
        if (IsIconic(ctx.found)) ShowWindow(ctx.found, SW_RESTORE);
        SetForegroundWindow(ctx.found);
        return true;
    }
    return false;
}

static bool moveToDisplay(int targetIdx) {
    struct MonCtx { int idx = 0; int target = 0; bool ok = false; RECT wa{}; } ctx{ 0, targetIdx, false, {} };
    EnumDisplayMonitors(nullptr, nullptr, [](HMONITOR hm, HDC, LPRECT, LPARAM lp) -> BOOL {
        auto* c = reinterpret_cast<MonCtx*>(lp);
        if (c->idx == c->target) {
            MONITORINFO mi{};
            mi.cbSize = sizeof(mi);
            if (GetMonitorInfoW(hm, &mi)) {
                c->wa = mi.rcWork;
                c->ok = true;
            }
            return FALSE;
        }
        c->idx++;
        return TRUE;
    }, reinterpret_cast<LPARAM>(&ctx));
    if (!ctx.ok) return false;
    int w = winW(), h = winH();
    int x = ctx.wa.left + ((ctx.wa.right - ctx.wa.left) - w) / 2;
    int y = ctx.wa.top + 4;
    SetWindowPos(g_app.hwnd, HWND_TOPMOST, x, y, w, h, SWP_NOACTIVATE);
    Json c = loadJsonFile("custom.json", Json::makeObj());
    if (!c.isObj()) c = Json::makeObj();
    c.set("posX", Json::makeNum(x));
    c.set("posY", Json::makeNum(y));
    c.set("displayId", Json::makeNum(targetIdx));
    saveJsonFile("custom.json", c);
    return true;
}

static void captureBlurBackground() {
    RECT wr{};
    GetWindowRect(g_app.hwnd, &wr);
    int w = wr.right - wr.left;
    int h = 140; // compact strip behind the island bar
    if (w <= 0 || h <= 0) return;

    // Temporarily hide so we capture what's behind the island
    ShowWindow(g_app.hwnd, SW_HIDE);
    HDC screenDc = GetDC(nullptr);
    HDC memDc = CreateCompatibleDC(screenDc);
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = w;
    bi.bmiHeader.biHeight = h;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    HBITMAP hbm = CreateDIBSection(screenDc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (hbm && bits) {
        HGDIOBJ old = SelectObject(memDc, hbm);
        BitBlt(memDc, 0, 0, w, h, screenDc, wr.left, wr.top, SRCCOPY);
        SelectObject(memDc, old);
        const size_t pixelBytes = static_cast<size_t>(w) * h * 4;
        std::vector<unsigned char> bmp(sizeof(BITMAPFILEHEADER) + sizeof(BITMAPINFOHEADER) + pixelBytes);
        BITMAPFILEHEADER bfh{};
        bfh.bfType = 0x4D42;
        bfh.bfOffBits = sizeof(BITMAPFILEHEADER) + sizeof(BITMAPINFOHEADER);
        bfh.bfSize = static_cast<DWORD>(bmp.size());
        memcpy(bmp.data(), &bfh, sizeof(bfh));
        memcpy(bmp.data() + sizeof(bfh), &bi.bmiHeader, sizeof(bi.bmiHeader));
        memcpy(bmp.data() + bfh.bfOffBits, bits, pixelBytes);
        std::string url = "data:image/bmp;base64," + base64Encode(bmp.data(), bmp.size());
        Json d = Json::makeObj();
        d.set("img", Json::makeStr(url));
        d.set("w", Json::makeNum(w));
        d.set("h", Json::makeNum(h));
        pushEvent("blur-bg", d);
    }
    if (hbm) DeleteObject(hbm);
    if (memDc) DeleteDC(memDc);
    if (screenDc) ReleaseDC(nullptr, screenDc);
    if (g_app.visible) ShowWindow(g_app.hwnd, SW_SHOWNOACTIVATE);
}

class SimpleDropSource : public IDropSource {
    LONG refs_ = 1;
public:
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (riid == IID_IUnknown || riid == IID_IDropSource) { *ppv = this; AddRef(); return S_OK; }
        *ppv = nullptr; return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return InterlockedIncrement(&refs_); }
    ULONG STDMETHODCALLTYPE Release() override {
        LONG r = InterlockedDecrement(&refs_);
        if (r == 0) delete this;
        return r;
    }
    HRESULT STDMETHODCALLTYPE QueryContinueDrag(BOOL esc, DWORD keyState) override {
        if (esc) return DRAGDROP_S_CANCEL;
        if (!(keyState & MK_LBUTTON)) return DRAGDROP_S_DROP;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GiveFeedback(DWORD) override { return DRAGDROP_S_USEDEFAULTCURSORS; }
};

static void startFileDrag(const std::string& pathUtf8) {
    if (pathUtf8.empty()) return;
    std::wstring wp = toWide(pathUtf8);
    PIDLIST_ABSOLUTE pidl = nullptr;
    if (FAILED(SHParseDisplayName(wp.c_str(), nullptr, &pidl, 0, nullptr)) || !pidl) return;
    ComPtr<IShellFolder> folder;
    PCUITEMID_CHILD child = nullptr;
    if (SUCCEEDED(SHBindToParent(pidl, IID_PPV_ARGS(&folder), &child)) && folder && child) {
        ComPtr<IDataObject> dataObj;
        if (SUCCEEDED(folder->GetUIObjectOf(g_app.hwnd, 1, &child, IID_IDataObject, nullptr, reinterpret_cast<void**>(dataObj.GetAddressOf()))) && dataObj) {
            auto* src = new SimpleDropSource();
            DWORD effect = 0;
            DoDragDrop(dataObj.Get(), src, DROPEFFECT_COPY | DROPEFFECT_LINK, &effect);
            src->Release();
        }
    }
    CoTaskMemFree(pidl);
}

static void handleSend(const std::string& cmd, const Json& args) {
    if (cmd == "open-url") {
        std::string url = args.at(0).asStr();
        if (url.rfind("https://", 0) == 0 || url.rfind("http://", 0) == 0) {
            ShellExecuteW(nullptr, L"open", toWide(url).c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        }
    } else if (cmd == "hover") {
        g_app.hoverFromUi = args.at(0).asBool();
    } else if (cmd == "island-rect") {
        const Json& r = args.at(0);
        if (r.isObj() && r.has("w") && r.has("h")) {
            g_app.islandRectCss.left = r.get("x").asInt();
            g_app.islandRectCss.top = r.get("y").asInt();
            g_app.islandRectCss.right = g_app.islandRectCss.left + r.get("w").asInt();
            g_app.islandRectCss.bottom = g_app.islandRectCss.top + r.get("h").asInt();
            g_app.hasIslandRect = true;
            applyIslandRegion();
        }
    } else if (cmd == "media-cmd") {
        g_app.media.sendCommand(args.at(0).asStr());
    } else if (cmd == "quick-copy") {
        setClipboardText(args.at(0).asStr());
    } else if (cmd == "mix-set") {
        DWORD pid = static_cast<DWORD>(args.at(0).asInt());
        int v = args.at(1).asInt();
        AudioEngine::setSessionVolume(pid, v);
    } else if (cmd == "mix-mute") {
        DWORD pid = static_cast<DWORD>(args.at(0).asInt());
        bool m = args.at(1).asBool();
        AudioEngine::setSessionVolume(pid, 0, true, m);
    } else if (cmd == "hide") {
        g_app.visible = false;
        ShowWindow(g_app.hwnd, SW_HIDE);
    } else if (cmd == "quit") {
        DestroyWindow(g_app.hwnd);
    } else if (cmd == "focus-window") {
        SetForegroundWindow(g_app.hwnd);
    } else if (cmd == "shelf-open") {
        std::string p = args.at(0).asStr();
        if (!p.empty()) ShellExecuteW(nullptr, L"open", toWide(p).c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    } else if (cmd == "shelf-show") {
        std::string p = args.at(0).asStr();
        if (!p.empty()) {
            std::wstring param = L"/select,\"" + toWide(p) + L"\"";
            ShellExecuteW(nullptr, L"open", L"explorer.exe", param.c_str(), nullptr, SW_SHOWNORMAL);
        }
    } else if (cmd == "dl-open") {
        std::string p = args.at(0).asStr();
        if (!p.empty()) ShellExecuteW(nullptr, L"open", toWide(p).c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    } else if (cmd == "screenshot") {
        ShellExecuteW(nullptr, L"open", L"ms-screenclip:", nullptr, nullptr, SW_SHOWNORMAL);
    } else if (cmd == "mic-toggle") {
        int m = AudioEngine::toggleMicMute();
        Json ev = Json::makeObj();
        ev.set("kind", Json::makeStr("mic"));
        ev.set("muted", Json::makeBool(m == 1));
        pushEvent("ev", ev);
    } else if (cmd == "binds-pause") {
        g_app.bindsPaused = args.at(0).asBool();
    } else if (cmd == "quick-state") {
        g_app.quickOpen = args.at(0).asBool();
        applyIslandRegion();
        if (g_app.quickOpen) SetForegroundWindow(g_app.hwnd);
    } else if (cmd == "blur-active") {
        g_app.blurActive = args.at(0).asBool();
        if (g_app.blurActive) captureBlurBackground();
    } else if (cmd == "stat-add") {
        recordStat(args.at(0).asStr());
    } else if (cmd == "shelf-drag") {
        startFileDrag(args.at(0).asStr());
    } else if (cmd == "custom-drag-start") {
        g_app.dragging = true;
    }
}

static void handleInvoke(double id, const std::string& cmd, const Json& args) {
    // Async network calls run on detached worker threads so UI stays responsive.
    if (cmd == "weather") {
        std::thread([id] { pushResult(id, SystemMonitor::fetchWeather()); }).detach();
        return;
    }
    if (cmd == "fx-rates") {
        std::thread([id] { pushResult(id, SystemMonitor::fetchFxRates()); }).detach();
        return;
    }
    if (cmd == "translate") {
        std::string txt = args.at(0).asStr();
        std::string to = args.at(1).asStr();
        std::thread([id, txt, to] { pushResult(id, SystemMonitor::fetchTranslate(txt, to)); }).detach();
        return;
    }
    if (cmd == "lyrics-get") {
        const Json& q = args.at(0);
        std::string artist = q.get("artist").asStr();
        std::string title = q.get("title").asStr();
        std::thread([id, artist, title] { pushResult(id, SystemMonitor::fetchLyrics(artist, title)); }).detach();
        return;
    }

    if (cmd == "sys-stats") {
        pushResult(id, g_app.sys.getSysStats());
    } else if (cmd == "dev-batt") {
        pushResult(id, SystemMonitor::getBattery());
    } else if (cmd == "displays-list") {
        Json c = loadJsonFile("custom.json", Json::makeObj());
        int curId = c.has("displayId") ? c.get("displayId").asInt(0) : 0;
        pushResult(id, SystemMonitor::getDisplays(curId));
    } else if (cmd == "vol") {
        std::string mode = args.at(0).asStr();
        int level = args.at(1).asInt(-1);
        int res = -1;
        if (mode == "get") res = AudioEngine::getMasterVolume();
        else if (mode == "set") res = AudioEngine::setMasterVolume(level);
        else if (mode == "mute") res = AudioEngine::toggleMute();
        pushResult(id, Json::makeNum(res));
    } else if (cmd == "vol-master") {
        bool muted = false;
        int v = AudioEngine::getMasterVolume(&muted);
        Json o = Json::makeObj();
        o.set("master", Json::makeNum(v));
        o.set("mute", Json::makeBool(muted));
        o.set("apps", AudioEngine::getMixerSessions());
        pushResult(id, o);
    } else if (cmd == "cursor-in-win") {
        POINT pt{};
        GetCursorPos(&pt);
        RECT wr{};
        GetWindowRect(g_app.hwnd, &wr);
        pushResult(id, Json::makeBool(PtInRect(&wr, pt) != FALSE));
    } else if (cmd == "autostart-get") {
        pushResult(id, Json::makeBool(getAutoStart()));
    } else if (cmd == "autostart-set") {
        bool on = args.at(0).asBool();
        setAutoStart(on);
        pushResult(id, Json::makeBool(on));
    } else if (cmd == "lang-set") {
        g_app.lang = args.at(0).asStr();
        Json s = loadJsonFile("state.json", Json::makeObj());
        if (!s.isObj()) s = Json::makeObj();
        s.set("lang", Json::makeStr(g_app.lang));
        saveJsonFile("state.json", s);
        pushResult(id, Json::makeStr(g_app.lang));
    } else if (cmd == "design-load") {
        pushResult(id, loadJsonFile("design.json", Json::makeObj()));
    } else if (cmd == "design-save") {
        saveJsonFile("design.json", args.at(0));
        pushResult(id, Json::makeBool(true));
    } else if (cmd == "design-image") {
        std::string p = pickFileDialog(L"Images\0*.png;*.jpg;*.jpeg;*.webp;*.gif\0All Files\0*.*\0", L"Select background image");
        if (!p.empty()) {
            std::string url = readFileAsDataUrl(p);
            if (!url.empty()) {
                Json d = loadJsonFile("design.json", Json::makeObj());
                if (!d.isObj()) d = Json::makeObj();
                d.set("bgImg", Json::makeStr(url));
                saveJsonFile("design.json", d);
                pushResult(id, Json::makeStr(url));
                return;
            }
        }
        pushResult(id, Json::makeNull());
    } else if (cmd == "design-image-clear") {
        Json d = loadJsonFile("design.json", Json::makeObj());
        if (d.isObj()) { d.obj.erase("bgImg"); saveJsonFile("design.json", d); }
        pushResult(id, Json::makeBool(true));
    } else if (cmd == "custom-load") {
        Json c = loadJsonFile("custom.json", Json::makeObj());
        if (!c.isObj()) c = Json::makeObj();
        if (!c.has("position")) c.set("position", Json::makeStr("center"));
        if (!c.has("size")) c.set("size", Json::makeStr("medium"));
        pushResult(id, c);
    } else if (cmd == "custom-save") {
        Json incoming = args.at(0);
        if (incoming.isObj()) {
            Json prev = loadJsonFile("custom.json", Json::makeObj());
            if (!incoming.has("displayId") && prev.has("displayId"))
                incoming.set("displayId", prev.get("displayId"));
            saveJsonFile("custom.json", incoming);
            positionWindowForCustom(incoming);
        }
        pushResult(id, Json::makeBool(true));
    } else if (cmd == "custom-drag-move") {
        if (!g_app.dragging) { pushResult(id, Json::makeObj()); return; }
        float s = getDpiScale(g_app.hwnd);
        int dx = static_cast<int>(std::lround(args.at(0).asNum() * s));
        int dy = static_cast<int>(std::lround(args.at(1).asNum() * s));
        RECT wr{};
        GetWindowRect(g_app.hwnd, &wr);
        int nx = wr.left + dx;
        int ny = wr.top + dy;
        SetWindowPos(g_app.hwnd, HWND_TOPMOST, nx, ny, winW(), winH(), SWP_NOACTIVATE);
        Json o = Json::makeObj();
        o.set("near", Json::makeBool(ny <= 24));
        pushResult(id, o);
    } else if (cmd == "custom-drag-end") {
        g_app.dragging = false;
        RECT wr{};
        GetWindowRect(g_app.hwnd, &wr);
        Json c = loadJsonFile("custom.json", Json::makeObj());
        if (!c.isObj()) c = Json::makeObj();
        c.set("position", Json::makeStr("custom"));
        c.set("posX", Json::makeNum(wr.left));
        c.set("posY", Json::makeNum(wr.top));
        saveJsonFile("custom.json", c);
        pushResult(id, c);
    } else if (cmd == "custom-reset") {
        Json c = Json::makeObj();
        c.set("position", Json::makeStr("center"));
        c.set("size", Json::makeStr("medium"));
        saveJsonFile("custom.json", c);
        positionWindowTopCenter();
        pushResult(id, c);
    } else if (cmd == "notes-load") {
        pushResult(id, loadJsonFile("notes.json", Json::makeArr()));
    } else if (cmd == "notes-save") {
        saveJsonFile("notes.json", args.at(0));
        pushResult(id, Json::makeBool(true));
    } else if (cmd == "apps-load") {
        pushResult(id, loadJsonFile("apps.json", Json::makeArr()));
    } else if (cmd == "apps-save") {
        saveJsonFile("apps.json", args.at(0));
        pushResult(id, Json::makeBool(true));
    } else if (cmd == "apps-pick") {
        std::string p = pickFileDialog(L"Programs\0*.exe;*.lnk;*.bat\0All Files\0*.*\0", L"Add app");
        Json arr = Json::makeArr();
        if (!p.empty()) {
            Json item = Json::makeObj();
            item.set("name", Json::makeStr(toUtf8(std::filesystem::path(toWide(p)).stem().wstring())));
            item.set("path", Json::makeStr(p));
            arr.push(std::move(item));
        }
        pushResult(id, arr);
    } else if (cmd == "app-launch") {
        std::string p = args.at(0).asStr();
        if (!p.empty()) ShellExecuteW(nullptr, L"open", toWide(p).c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        pushResult(id, Json::makeBool(!p.empty()));
    } else if (cmd == "favs-load") {
        pushResult(id, loadJsonFile("favs.json", Json::makeArr()));
    } else if (cmd == "favs-save") {
        saveJsonFile("favs.json", args.at(0));
        pushResult(id, Json::makeBool(true));
    } else if (cmd == "binds-get") {
        pushResult(id, loadJsonFile("binds.json", Json::makeObj()));
    } else if (cmd == "binds-set") {
        saveJsonFile("binds.json", args.at(0));
        pushResult(id, Json::makeBool(true));
    } else if (cmd == "fx-get") {
        pushResult(id, loadJsonFile("fx.json", Json::makeObj()));
    } else if (cmd == "fx-set") {
        saveJsonFile("fx.json", args.at(0));
        pushResult(id, Json::makeBool(true));
    } else if (cmd == "game-get") {
        pushResult(id, loadJsonFile("game.json", Json::makeObj()));
    } else if (cmd == "game-set") {
        Json g = loadJsonFile("game.json", Json::makeObj());
        if (!g.isObj()) g = Json::makeObj();
        const Json& patch = args.at(0);
        if (patch.isObj()) {
            for (const auto& kv : patch.obj) g.set(kv.first, kv.second);
        }
        saveJsonFile("game.json", g);
        pushResult(id, g);
    } else if (cmd == "shelf-get") {
        pushResult(id, loadJsonFile("shelf.json", Json::makeArr()));
    } else if (cmd == "shelf-add") {
        Json cur = loadJsonFile("shelf.json", Json::makeArr());
        if (!cur.isArr()) cur = Json::makeArr();
        const Json& paths = args.at(0);
        if (paths.isArr()) {
            for (const auto& item : paths.arr) cur.push(item);
        }
        saveJsonFile("shelf.json", cur);
        pushResult(id, cur);
    } else if (cmd == "shelf-remove") {
        std::string target = args.at(0).asStr();
        Json cur = loadJsonFile("shelf.json", Json::makeArr());
        Json next = Json::makeArr();
        if (cur.isArr()) {
            for (const auto& item : cur.arr) {
                if (item.get("path").asStr() != target && item.asStr() != target) next.push(item);
            }
        }
        saveJsonFile("shelf.json", next);
        pushResult(id, next);
    } else if (cmd == "shelf-clear") {
        saveJsonFile("shelf.json", Json::makeArr());
        pushResult(id, Json::makeArr());
    } else if (cmd == "clip-list") {
        Json arr = Json::makeArr();
        std::lock_guard<std::mutex> lk(g_app.clipMu);
        for (const auto& it : g_app.clipHistory) {
            Json o = Json::makeObj();
            o.set("kind", Json::makeStr("text"));
            o.set("text", Json::makeStr(it.text));
            o.set("at", Json::makeNum(it.at));
            arr.push(std::move(o));
        }
        pushResult(id, arr);
    } else if (cmd == "clip-use") {
        int idx = args.at(0).asInt(-1);
        std::lock_guard<std::mutex> lk(g_app.clipMu);
        if (idx >= 0 && static_cast<size_t>(idx) < g_app.clipHistory.size()) {
            setClipboardText(g_app.clipHistory[idx].text);
        }
        pushResult(id, Json::makeBool(true));
    } else if (cmd == "clip-clear") {
        std::lock_guard<std::mutex> lk(g_app.clipMu);
        g_app.clipHistory.clear();
        pushResult(id, Json::makeBool(true));
    } else if (cmd == "autohide-get") {
        Json s = loadJsonFile("state.json", Json::makeObj());
        pushResult(id, Json::makeBool(s.has("autohide") ? s.get("autohide").asBool() : false));
    } else if (cmd == "autohide-set") {
        bool on = args.at(0).asBool();
        Json s = loadJsonFile("state.json", Json::makeObj());
        if (!s.isObj()) s = Json::makeObj();
        s.set("autohide", Json::makeBool(on));
        saveJsonFile("state.json", s);
        pushResult(id, Json::makeBool(on));
    } else if (cmd == "eco-get" || cmd == "eco-set" || cmd == "notif-get" || cmd == "notif-set") {
        pushResult(id, Json::makeBool(false));
    } else if (cmd == "day-summary") {
        Json all = loadJsonFile("stats.json", Json::makeObj());
        std::string day = todayKey();
        pushResult(id, all.has(day) ? all.get(day) : Json::makeObj());
    } else if (cmd == "app-icon") {
        pushResult(id, Json::makeStr(extractAppIconDataUrl(args.at(0).asStr())));
    } else if (cmd == "media-focus") {
        pushResult(id, Json::makeBool(focusWindowMatching(args.at(0).asStr(), args.at(1).asStr())));
    } else if (cmd == "media-open-track") {
        const Json& t = args.at(0);
        std::string appHint = t.isObj() ? t.get("source").asStr() : t.asStr();
        std::string titleHint = t.isObj() ? t.get("title").asStr() : "";
        pushResult(id, Json::makeBool(focusWindowMatching(appHint, titleHint)));
    } else if (cmd == "notif-act") {
        std::string appHint = args.at(1).asStr();
        pushResult(id, Json::makeBool(focusWindowMatching(appHint, "")));
    } else if (cmd == "display-set") {
        int dispId = args.at(0).asInt(0);
        moveToDisplay(dispId);
        pushResult(id, loadJsonFile("custom.json", Json::makeObj()));
    } else if (cmd == "focus") {
        g_app.focusOn = args.at(0).asBool();
        Json d = Json::makeObj();
        d.set("on", Json::makeBool(g_app.focusOn));
        d.set("apps", Json::makeArr());
        d.set("cur", Json::makeStr(""));
        pushEvent("focus-live", d);
        pushResult(id, d);
    } else if (cmd == "sound-load") {
        Json s = loadJsonFile("state.json", Json::makeObj());
        std::string p = s.has("notifSound") ? s.get("notifSound").asStr() : "";
        if (!p.empty()) {
            std::string url = readFileAsDataUrl(p);
            if (!url.empty()) {
                Json o = Json::makeObj();
                o.set("url", Json::makeStr(url));
                o.set("name", Json::makeStr(toUtf8(std::filesystem::path(toWide(p)).filename().wstring())));
                pushResult(id, o);
                return;
            }
        }
        pushResult(id, Json::makeNull());
    } else if (cmd == "sound-pick") {
        std::string p = pickFileDialog(L"Audio\0*.wav;*.mp3;*.ogg\0All Files\0*.*\0", L"Select notification sound");
        if (!p.empty()) {
            std::string url = readFileAsDataUrl(p);
            if (!url.empty()) {
                Json s = loadJsonFile("state.json", Json::makeObj());
                if (!s.isObj()) s = Json::makeObj();
                s.set("notifSound", Json::makeStr(p));
                saveJsonFile("state.json", s);
                Json o = Json::makeObj();
                o.set("url", Json::makeStr(url));
                o.set("name", Json::makeStr(toUtf8(std::filesystem::path(toWide(p)).filename().wstring())));
                pushResult(id, o);
                return;
            }
        }
        pushResult(id, Json::makeNull());
    } else if (cmd == "sound-clear") {
        Json s = loadJsonFile("state.json", Json::makeObj());
        if (s.isObj()) { s.obj.erase("notifSound"); saveJsonFile("state.json", s); }
        pushResult(id, Json::makeBool(true));
    } else {
        pushResult(id, Json::makeNull());
    }
}

static void initTray(HWND hwnd) {
    g_app.nid.cbSize = sizeof(NOTIFYICONDATAW);
    g_app.nid.hWnd = hwnd;
    g_app.nid.uID = 1;
    g_app.nid.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
    g_app.nid.uCallbackMessage = WM_TRAY;
    g_app.nid.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
    wcscpy_s(g_app.nid.szTip, L"ZeroIsland");
    Shell_NotifyIconW(NIM_ADD, &g_app.nid);
}

static void showTrayMenu(HWND hwnd) {
    POINT pt{};
    GetCursorPos(&pt);
    HMENU menu = CreatePopupMenu();
    AppendMenuW(menu, MF_STRING, ID_TRAY_SHOW, g_app.visible ? L"Hide ZeroIsland" : L"Show ZeroIsland");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, ID_TRAY_QUIT, L"Quit");
    SetForegroundWindow(hwnd);
    TrackPopupMenu(menu, TPM_RIGHTBUTTON, pt.x, pt.y, 0, hwnd, nullptr);
    DestroyMenu(menu);
}

static void initWebView2(HWND hwnd) {
    std::wstring userData = getDataDir() + L"\\webview2";
    CreateCoreWebView2EnvironmentWithOptions(
        nullptr, userData.c_str(), nullptr,
        Callback<ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler>(
            [hwnd](HRESULT hr, ICoreWebView2Environment* env) -> HRESULT {
                if (FAILED(hr) || !env) return hr;
                return env->CreateCoreWebView2Controller(
                    hwnd,
                    Callback<ICoreWebView2CreateCoreWebView2ControllerCompletedHandler>(
                        [hwnd](HRESULT hr2, ICoreWebView2Controller* ctl) -> HRESULT {
                            if (FAILED(hr2) || !ctl) return hr2;
                            g_app.controller = ctl;
                            ctl->get_CoreWebView2(&g_app.webview);

                            // Transparent WebView2 background
                            ComPtr<ICoreWebView2Controller2> ctl2;
                            if (SUCCEEDED(ctl->QueryInterface(IID_PPV_ARGS(&ctl2))) && ctl2) {
                                COREWEBVIEW2_COLOR transparent{ 0, 0, 0, 0 };
                                ctl2->put_DefaultBackgroundColor(transparent);
                            }

                            RECT bounds{};
                            GetClientRect(hwnd, &bounds);
                            ctl->put_Bounds(bounds);

                            ComPtr<ICoreWebView2Settings> settings;
                            if (SUCCEEDED(g_app.webview->get_Settings(&settings)) && settings) {
                                settings->put_AreDefaultContextMenusEnabled(FALSE);
                                settings->put_AreDevToolsEnabled(FALSE);
                                settings->put_IsStatusBarEnabled(FALSE);
                                settings->put_IsZoomControlEnabled(FALSE);
                            }

                            // Map ui/ folder to https://zeroisland.local
                            ComPtr<ICoreWebView2_3> wv3;
                            if (SUCCEEDED(g_app.webview.As(&wv3)) && wv3) {
                                std::wstring uiDir = getExeDir() + L"\\ui";
                                wv3->SetVirtualHostNameToFolderMapping(
                                    L"zeroisland.local", uiDir.c_str(),
                                    COREWEBVIEW2_HOST_RESOURCE_ACCESS_KIND_ALLOW);
                            }

                            EventRegistrationToken tok{};
                            g_app.webview->add_WebMessageReceived(
                                Callback<ICoreWebView2WebMessageReceivedEventHandler>(
                                    [](ICoreWebView2*, ICoreWebView2WebMessageReceivedEventArgs* args) -> HRESULT {
                                        LPWSTR raw = nullptr;
                                        if (SUCCEEDED(args->get_WebMessageAsJson(&raw)) && raw) {
                                            std::string jsonStr = toUtf8(raw);
                                            CoTaskMemFree(raw);
                                            Json msg = Json::parse(jsonStr);
                                            std::string type = msg.get("type").asStr();
                                            std::string cmd = msg.get("cmd").asStr();
                                            if (type == "send") {
                                                handleSend(cmd, msg.get("args"));
                                            } else if (type == "invoke") {
                                                handleInvoke(msg.get("id").asNum(), cmd, msg.get("args"));
                                            }
                                        }
                                        return S_OK;
                                    }).Get(),
                                &tok);

                            g_app.webview->add_NavigationCompleted(
                                Callback<ICoreWebView2NavigationCompletedEventHandler>(
                                    [](ICoreWebView2*, ICoreWebView2NavigationCompletedEventArgs*) -> HRESULT {
                                        pushEvent("lang-sync", Json::makeStr(g_app.lang));
                                        g_app.media.start([](const Json& m) {
                                            pushEvent("media", m);
                                        });
                                        return S_OK;
                                    }).Get(),
                                &tok);

                            g_app.webview->Navigate(L"https://zeroisland.local/index.html");
                            return S_OK;
                        }).Get());
            }).Get());
}

static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_PUSH_JSON:
            flushPushQueue();
            return 0;
        case WM_SIZE:
            if (g_app.controller) {
                RECT rc{};
                GetClientRect(hwnd, &rc);
                g_app.controller->put_Bounds(rc);
            }
            return 0;
        case WM_MOVE:
        case WM_MOVING:
            if (g_app.controller) g_app.controller->NotifyParentWindowPositionChanged();
            return 0;
        case WM_SETFOCUS:
            if (g_app.controller) g_app.controller->MoveFocus(COREWEBVIEW2_MOVE_FOCUS_REASON_PROGRAMMATIC);
            return 0;
        case WM_ERASEBKGND:
            return 1;
        case WM_TIMER:
            if (wp == TIMER_HOVER && g_app.visible && g_app.hasIslandRect) {
                POINT pt{};
                GetCursorPos(&pt);
                RECT wr{};
                GetWindowRect(hwnd, &wr);
                float s = getDpiScale(hwnd);
                int pad = static_cast<int>(std::lround(4 * s));
                RECT r{
                    static_cast<LONG>(std::lround(g_app.islandRectCss.left * s)) - pad,
                    static_cast<LONG>(std::lround(g_app.islandRectCss.top * s)) - pad,
                    static_cast<LONG>(std::lround(g_app.islandRectCss.right * s)) + pad,
                    static_cast<LONG>(std::lround(g_app.islandRectCss.bottom * s)) + pad
                };
                POINT local{ pt.x - wr.left, pt.y - wr.top };
                bool inside = (PtInRect(&r, local) != FALSE) || g_app.quickOpen;
                static bool lastInside = false;
                if (inside != lastInside) {
                    lastInside = inside;
                    pushEvent("hover-pt", Json::makeBool(inside));
                }
            }
            return 0;
        case WM_CLIPBOARDUPDATE: {
            std::string txt = getClipboardText();
            if (!txt.empty() && txt.size() < 4000) {
                std::lock_guard<std::mutex> lk(g_app.clipMu);
                if (g_app.clipHistory.empty() || g_app.clipHistory.front().text != txt) {
                    double ts = nowMs();
                    g_app.clipHistory.insert(g_app.clipHistory.begin(), { txt, ts });
                    if (g_app.clipHistory.size() > 30) g_app.clipHistory.pop_back();
                    Json d = Json::makeObj();
                    d.set("kind", Json::makeStr("text"));
                    d.set("text", Json::makeStr(txt));
                    d.set("at", Json::makeNum(ts));
                    pushEvent("clip", d);
                }
            }
            return 0;
        }
        case WM_TRAY:
            if (lp == WM_RBUTTONUP) showTrayMenu(hwnd);
            else if (lp == WM_LBUTTONDBLCLK) {
                g_app.visible = !g_app.visible;
                ShowWindow(hwnd, g_app.visible ? SW_SHOWNOACTIVATE : SW_HIDE);
            }
            return 0;
        case WM_COMMAND:
            if (LOWORD(wp) == ID_TRAY_SHOW) {
                g_app.visible = !g_app.visible;
                ShowWindow(hwnd, g_app.visible ? SW_SHOWNOACTIVATE : SW_HIDE);
            } else if (LOWORD(wp) == ID_TRAY_QUIT) {
                DestroyWindow(hwnd);
            }
            return 0;
        case WM_DESTROY:
            KillTimer(hwnd, TIMER_HOVER);
            RemoveClipboardFormatListener(hwnd);
            Shell_NotifyIconW(NIM_DELETE, &g_app.nid);
            g_app.media.stop();
            PostQuitMessage(0);
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

} // namespace zi

int WINAPI wWinMain(HINSTANCE hInst, HINSTANCE, LPWSTR, int) {
    HANDLE mutex = CreateMutexW(nullptr, TRUE, L"Global\\ZeroIsland_SingleInstance");
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        if (mutex) CloseHandle(mutex);
        return 0;
    }

    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    OleInitialize(nullptr);

    zi::Json st = zi::loadJsonFile("state.json", zi::Json::makeObj());
    if (st.has("lang") && st.get("lang").isStr()) zi::g_app.lang = st.get("lang").asStr();

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = zi::WndProc;
    wc.hInstance = hInst;
    wc.lpszClassName = L"ZeroIslandHost";
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    RegisterClassExW(&wc);

    DWORD exStyle = WS_EX_TOPMOST | WS_EX_TOOLWINDOW;
    HWND hwnd = CreateWindowExW(exStyle, wc.lpszClassName, L"ZeroIsland", WS_POPUP,
                                0, 0, zi::BASE_WIN_W, zi::BASE_WIN_H, nullptr, nullptr, hInst, nullptr);
    if (!hwnd) return 1;
    zi::g_app.hwnd = hwnd;
    MARGINS margins{ -1, -1, -1, -1 };
    DwmExtendFrameIntoClientArea(hwnd, &margins);

    zi::applyWindowPosFromCustom();
    zi::applyIslandRegion();
    ShowWindow(hwnd, SW_SHOWNOACTIVATE);
    UpdateWindow(hwnd);

    zi::initTray(hwnd);
    AddClipboardFormatListener(hwnd);
    SetTimer(hwnd, zi::TIMER_HOVER, 40, nullptr);
    zi::initWebView2(hwnd);

    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0)) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    OleUninitialize();
    if (mutex) CloseHandle(mutex);
    return 0;
}
