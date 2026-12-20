#pragma once
#include <windows.h>
#include <winhttp.h>
#include <string>
#include <vector>
#include <cmath>
#include <cstdio>
#include "Config.hpp"
#include "Json.hpp"

namespace zi {

class SystemMonitor {
public:
    Json getSysStats() {
        Json out = Json::makeObj();
        // CPU
        FILETIME idle, kern, user;
        double cpu = 0.0;
        if (GetSystemTimes(&idle, &kern, &user)) {
            uint64_t i = ftToU64(idle), k = ftToU64(kern), u = ftToU64(user);
            if (hasPrev_) {
                uint64_t di = i - prevIdle_, dk = k - prevKern_, du = u - prevUser_;
                uint64_t tot = dk + du;
                if (tot > 0) cpu = 100.0 * (tot - di) / tot;
            }
            prevIdle_ = i; prevKern_ = k; prevUser_ = u;
            hasPrev_ = true;
        }
        // RAM (in bytes, as expected by index.html's gb(b) helper)
        MEMORYSTATUSEX ms{};
        ms.dwLength = sizeof(ms);
        GlobalMemoryStatusEx(&ms);
        uint64_t totalBytes = ms.ullTotalPhys;
        uint64_t usedBytes = ms.ullTotalPhys - ms.ullAvailPhys;

        out.set("cpu", Json::makeNum(std::round(cpu)));
        out.set("memUsed", Json::makeNum(static_cast<double>(usedBytes)));
        out.set("memTotal", Json::makeNum(static_cast<double>(totalBytes)));
        out.set("ram", Json::makeNum(static_cast<double>(ms.dwMemoryLoad)));
        return out;
    }

    static Json getBattery() {
        Json out = Json::makeArr();
        SYSTEM_POWER_STATUS sps{};
        if (GetSystemPowerStatus(&sps) && sps.BatteryFlag != 128 && sps.BatteryLifePercent <= 100) {
            Json d = Json::makeObj();
            d.set("kind", Json::makeStr("laptop"));
            d.set("name", Json::makeStr("Battery"));
            d.set("pct", Json::makeNum(sps.BatteryLifePercent));
            d.set("charging", Json::makeBool(sps.ACLineStatus == 1));
            out.push(std::move(d));
        }
        return out;
    }

    static Json getDisplays(int currentId = 0) {
        struct Ctx { Json arr = Json::makeArr(); int idx = 0; int cur = 0; } ctx{ Json::makeArr(), 0, currentId };
        EnumDisplayMonitors(nullptr, nullptr, [](HMONITOR hm, HDC, LPRECT, LPARAM lp) -> BOOL {
            auto* c = reinterpret_cast<Ctx*>(lp);
            MONITORINFOEXW mi{};
            mi.cbSize = sizeof(mi);
            if (GetMonitorInfoW(hm, &mi)) {
                int id = c->idx++;
                Json d = Json::makeObj();
                d.set("id", Json::makeNum(id));
                d.set("n", Json::makeNum(id + 1));
                d.set("x", Json::makeNum(mi.rcMonitor.left));
                d.set("y", Json::makeNum(mi.rcMonitor.top));
                d.set("w", Json::makeNum(mi.rcMonitor.right - mi.rcMonitor.left));
                d.set("h", Json::makeNum(mi.rcMonitor.bottom - mi.rcMonitor.top));
                d.set("primary", Json::makeBool((mi.dwFlags & MONITORINFOF_PRIMARY) != 0));
                d.set("current", Json::makeBool(id == c->cur));
                c->arr.push(std::move(d));
            }
            return TRUE;
        }, reinterpret_cast<LPARAM>(&ctx));
        return ctx.arr;
    }

    static std::string httpGet(const std::wstring& host, const std::wstring& path) {
        std::string body;
        HINTERNET hSession = WinHttpOpen(L"ZeroIsland/1.0", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, nullptr, nullptr, 0);
        if (!hSession) return body;
        WinHttpSetTimeouts(hSession, 5000, 5000, 5000, 6000);
        HINTERNET hConnect = WinHttpConnect(hSession, host.c_str(), INTERNET_DEFAULT_HTTPS_PORT, 0);
        if (hConnect) {
            HINTERNET hReq = WinHttpOpenRequest(hConnect, L"GET", path.c_str(), nullptr,
                                                WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE);
            if (hReq) {
                if (WinHttpSendRequest(hReq, WINHTTP_NO_ADDITIONAL_HEADERS, 0, nullptr, 0, 0, 0) &&
                    WinHttpReceiveResponse(hReq, nullptr)) {
                    DWORD avail = 0;
                    while (WinHttpQueryDataAvailable(hReq, &avail) && avail > 0) {
                        std::string chunk(avail, '\0');
                        DWORD read = 0;
                        if (WinHttpReadData(hReq, chunk.data(), avail, &read)) {
                            chunk.resize(read);
                            body += chunk;
                        }
                        if (body.size() > 512 * 1024) break;
                    }
                }
                WinHttpCloseHandle(hReq);
            }
            WinHttpCloseHandle(hConnect);
        }
        WinHttpCloseHandle(hSession);
        return body;
    }

    static std::string urlEncode(const std::string& s) {
        std::string out;
        for (unsigned char c : s) {
            if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                c == '-' || c == '_' || c == '.' || c == '~') {
                out.push_back(static_cast<char>(c));
            } else {
                char buf[4];
                std::snprintf(buf, sizeof(buf), "%%%02X", c);
                out += buf;
            }
        }
        return out;
    }

    static Json fetchWeather() {
        Json out = Json::makeObj();
        std::string geoRaw = httpGet(L"ipwho.is", L"/");
        Json geo = Json::parse(geoRaw);
        if (!geo.has("latitude") || !geo.has("longitude")) {
            out.set("ok", Json::makeBool(false));
            return out;
        }
        double lat = geo.get("latitude").asNum();
        double lon = geo.get("longitude").asNum();
        std::string city = geo.get("city").asStr();
        char pathBuf[256];
        std::snprintf(pathBuf, sizeof(pathBuf),
                      "/v1/forecast?latitude=%.4f&longitude=%.4f&current=temperature_2m,weather_code,wind_speed_10m,is_day",
                      lat, lon);
        std::string wRaw = httpGet(L"api.open-meteo.com", toWide(pathBuf));
        Json w = Json::parse(wRaw);
        const Json& cur = w.get("current");
        if (!cur.isObj()) {
            out.set("ok", Json::makeBool(false));
            return out;
        }
        out.set("ok", Json::makeBool(true));
        out.set("city", Json::makeStr(city));
        out.set("temp", cur.get("temperature_2m"));
        out.set("code", cur.get("weather_code"));
        out.set("wind", cur.get("wind_speed_10m"));
        out.set("isDay", Json::makeBool(cur.get("is_day").asInt(1) != 0));
        return out;
    }

    static Json fetchFxRates() {
        std::string raw = httpGet(L"open.er-api.com", L"/v6/latest/USD");
        Json j = Json::parse(raw);
        if (j.has("rates")) {
            Json out = Json::makeObj();
            out.set("at", Json::makeNum(static_cast<double>(GetTickCount64())));
            out.set("r", j.get("rates"));
            return out;
        }
        return Json::makeNull();
    }

    static Json fetchTranslate(const std::string& txt, std::string to) {
        if (to.empty()) {
            bool hasCyr = false;
            for (unsigned char c : txt) { if (c >= 0xC0) { hasCyr = true; break; } }
            to = hasCyr ? "en" : "ru";
        }
        std::string path = "/translate_a/single?client=gtx&sl=auto&tl=" + to + "&dt=t&q=" + urlEncode(txt);
        std::string raw = httpGet(L"translate.googleapis.com", toWide(path));
        Json j = Json::parse(raw);
        Json out = Json::makeObj();
        std::string res;
        const Json& segs = j.at(0);
        if (segs.isArr()) {
            for (const auto& s : segs.arr) res += s.at(0).asStr();
        }
        if (res.empty()) {
            out.set("err", Json::makeStr("net"));
            out.set("to", Json::makeStr(to));
            return out;
        }
        out.set("text", Json::makeStr(res));
        out.set("from", j.at(2));
        out.set("to", Json::makeStr(to));
        return out;
    }

    static Json fetchLyrics(const std::string& artist, const std::string& title) {
        Json out = Json::makeObj();
        if (title.empty()) { out.set("ok", Json::makeBool(false)); return out; }
        std::string path = "/api/get?track_name=" + urlEncode(title) + "&artist_name=" + urlEncode(artist);
        std::string raw = httpGet(L"lrclib.net", toWide(path));
        Json j = Json::parse(raw);
        if (!j.isObj() || (!j.has("syncedLyrics") && !j.has("plainLyrics"))) {
            out.set("ok", Json::makeBool(false));
            return out;
        }
        out.set("ok", Json::makeBool(true));
        out.set("synced", j.get("syncedLyrics"));
        out.set("plain", j.get("plainLyrics"));
        out.set("inst", Json::makeBool(j.get("instrumental").asBool()));
        return out;
    }

private:
    bool hasPrev_ = false;
    uint64_t prevIdle_ = 0, prevKern_ = 0, prevUser_ = 0;
    static uint64_t ftToU64(const FILETIME& ft) {
        return (static_cast<uint64_t>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime;
    }
};

} // namespace zi
