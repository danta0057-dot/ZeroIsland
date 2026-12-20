#pragma once
#include <windows.h>
#include <mmdeviceapi.h>
#include <endpointvolume.h>
#include <audiopolicy.h>
#include <wrl/client.h>
#include <algorithm>
#include <cmath>
#include <filesystem>
#include <string>
#include "Config.hpp"
#include "Json.hpp"

namespace zi {

using Microsoft::WRL::ComPtr;

class AudioEngine {
public:
    static int getMasterVolume(bool* outMuted = nullptr) {
        ComPtr<IMMDeviceEnumerator> en;
        if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&en))))
            return -1;
        ComPtr<IMMDevice> dev;
        if (FAILED(en->GetDefaultAudioEndpoint(eRender, eMultimedia, &dev)))
            return -1;
        ComPtr<IAudioEndpointVolume> ep;
        if (FAILED(dev->Activate(__uuidof(IAudioEndpointVolume), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(ep.GetAddressOf()))))
            return -1;
        float lvl = 0.0f;
        BOOL muted = FALSE;
        ep->GetMasterVolumeLevelScalar(&lvl);
        ep->GetMute(&muted);
        if (outMuted) *outMuted = (muted == TRUE);
        return static_cast<int>(std::lround(lvl * 100.0f));
    }

    static int setMasterVolume(int pct) {
        pct = std::clamp(pct, 0, 100);
        ComPtr<IMMDeviceEnumerator> en;
        if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&en))))
            return -1;
        ComPtr<IMMDevice> dev;
        if (FAILED(en->GetDefaultAudioEndpoint(eRender, eMultimedia, &dev)))
            return -1;
        ComPtr<IAudioEndpointVolume> ep;
        if (FAILED(dev->Activate(__uuidof(IAudioEndpointVolume), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(ep.GetAddressOf()))))
            return -1;
        ep->SetMasterVolumeLevelScalar(pct / 100.0f, nullptr);
        return pct;
    }

    static int toggleMute() {
        ComPtr<IMMDeviceEnumerator> en;
        if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&en))))
            return -1;
        ComPtr<IMMDevice> dev;
        if (FAILED(en->GetDefaultAudioEndpoint(eRender, eMultimedia, &dev)))
            return -1;
        ComPtr<IAudioEndpointVolume> ep;
        if (FAILED(dev->Activate(__uuidof(IAudioEndpointVolume), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(ep.GetAddressOf()))))
            return -1;
        BOOL muted = FALSE;
        ep->GetMute(&muted);
        ep->SetMute(!muted, nullptr);
        float lvl = 0.0f;
        ep->GetMasterVolumeLevelScalar(&lvl);
        return static_cast<int>(std::lround(lvl * 100.0f));
    }

    // Returns 1 if muted after toggle, 0 if unmuted, -1 on failure.
    static int toggleMicMute() {
        ComPtr<IMMDeviceEnumerator> en;
        if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&en))))
            return -1;
        ComPtr<IMMDevice> dev;
        if (FAILED(en->GetDefaultAudioEndpoint(eCapture, eCommunications, &dev)) &&
            FAILED(en->GetDefaultAudioEndpoint(eCapture, eConsole, &dev)))
            return -1;
        ComPtr<IAudioEndpointVolume> ep;
        if (FAILED(dev->Activate(__uuidof(IAudioEndpointVolume), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(ep.GetAddressOf()))))
            return -1;
        BOOL muted = FALSE;
        ep->GetMute(&muted);
        BOOL next = !muted;
        if (FAILED(ep->SetMute(next, nullptr))) return -1;
        return next ? 1 : 0;
    }

    static Json getMixerSessions() {
        Json arr = Json::makeArr();
        ComPtr<IMMDeviceEnumerator> en;
        if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&en))))
            return arr;
        ComPtr<IMMDevice> dev;
        if (FAILED(en->GetDefaultAudioEndpoint(eRender, eMultimedia, &dev)))
            return arr;
        ComPtr<IAudioSessionManager2> mgr;
        if (FAILED(dev->Activate(__uuidof(IAudioSessionManager2), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(mgr.GetAddressOf()))))
            return arr;
        ComPtr<IAudioSessionEnumerator> se;
        if (FAILED(mgr->GetSessionEnumerator(&se)))
            return arr;
        int count = 0;
        se->GetCount(&count);
        for (int i = 0; i < count; ++i) {
            ComPtr<IAudioSessionControl> ctl;
            if (FAILED(se->GetSession(i, &ctl))) continue;
            ComPtr<IAudioSessionControl2> ctl2;
            if (FAILED(ctl.As(&ctl2))) continue;
            DWORD pid = 0;
            ctl2->GetProcessId(&pid);
            if (pid == 0) continue;
            ComPtr<ISimpleAudioVolume> vol;
            if (FAILED(ctl.As(&vol))) continue;
            float v = 1.0f;
            BOOL m = FALSE;
            vol->GetMasterVolume(&v);
            vol->GetMute(&m);
            std::string name = processName(pid);
            if (name.empty()) continue;
            Json item = Json::makeObj();
            item.set("id", Json::makeNum(static_cast<double>(pid)));
            item.set("name", Json::makeStr(name));
            item.set("v", Json::makeNum(static_cast<int>(std::lround(v * 100.0f))));
            item.set("m", Json::makeBool(m == TRUE));
            arr.push(std::move(item));
        }
        return arr;
    }

    static void setSessionVolume(DWORD targetPid, int pct, bool hasMute = false, bool muted = false) {
        ComPtr<IMMDeviceEnumerator> en;
        if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&en))))
            return;
        ComPtr<IMMDevice> dev;
        if (FAILED(en->GetDefaultAudioEndpoint(eRender, eMultimedia, &dev)))
            return;
        ComPtr<IAudioSessionManager2> mgr;
        if (FAILED(dev->Activate(__uuidof(IAudioSessionManager2), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(mgr.GetAddressOf()))))
            return;
        ComPtr<IAudioSessionEnumerator> se;
        if (FAILED(mgr->GetSessionEnumerator(&se)))
            return;
        int count = 0;
        se->GetCount(&count);
        for (int i = 0; i < count; ++i) {
            ComPtr<IAudioSessionControl> ctl;
            if (FAILED(se->GetSession(i, &ctl))) continue;
            ComPtr<IAudioSessionControl2> ctl2;
            if (FAILED(ctl.As(&ctl2))) continue;
            DWORD pid = 0;
            ctl2->GetProcessId(&pid);
            if (pid != targetPid) continue;
            ComPtr<ISimpleAudioVolume> vol;
            if (SUCCEEDED(ctl.As(&vol))) {
                if (hasMute) vol->SetMute(muted ? TRUE : FALSE, nullptr);
                else vol->SetMasterVolume(std::clamp(pct, 0, 100) / 100.0f, nullptr);
            }
        }
    }

private:
    static std::string processName(DWORD pid) {
        HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
        if (!h) return "";
        wchar_t path[MAX_PATH] = {};
        DWORD sz = MAX_PATH;
        std::string out;
        if (QueryFullProcessImageNameW(h, 0, path, &sz)) {
            out = toUtf8(std::filesystem::path(path).stem().wstring());
        }
        CloseHandle(h);
        return out;
    }
};

} // namespace zi
