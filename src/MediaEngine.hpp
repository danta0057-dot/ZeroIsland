#pragma once
#include <windows.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Media.h>
#include <winrt/Windows.Media.Control.h>
#include <winrt/Windows.Storage.Streams.h>
#include <string>
#include <vector>
#include <mutex>
#include <thread>
#include <atomic>
#include <functional>
#include <chrono>
#include "Config.hpp"
#include "Json.hpp"

namespace zi {

class MediaEngine {
public:
    using Callback = std::function<void(const Json&)>;

    ~MediaEngine() { stop(); }

    void start(Callback cb) {
        if (running_.exchange(true)) return;
        cb_ = std::move(cb);
        thread_ = std::thread([this] { loop(); });
    }

    void stop() {
        if (!running_.exchange(false)) return;
        if (thread_.joinable()) thread_.join();
    }

    void sendCommand(const std::string& cmd) {
        std::lock_guard<std::mutex> lk(cmdMu_);
        cmds_.push_back(cmd);
    }

private:
    std::atomic<bool> running_{ false };
    std::thread thread_;
    Callback cb_;
    std::mutex cmdMu_;
    std::vector<std::string> cmds_;
    std::string lastTrackKey_;
    std::string cachedCover_;

    static std::string readThumbnailDataUrl(const winrt::Windows::Storage::Streams::IRandomAccessStreamReference& ref) {
        if (!ref) return "";
        try {
            auto stream = ref.OpenReadAsync().get();
            if (!stream) return "";
            uint64_t size = stream.Size();
            if (size == 0 || size > 4 * 1024 * 1024) return "";
            winrt::Windows::Storage::Streams::DataReader reader(stream.GetInputStreamAt(0));
            reader.LoadAsync(static_cast<uint32_t>(size)).get();
            std::vector<unsigned char> buf(static_cast<size_t>(size));
            reader.ReadBytes(winrt::array_view<uint8_t>(buf.data(), buf.data() + buf.size()));
            std::string mime = "image/jpeg";
            if (buf.size() >= 8 && buf[0] == 0x89 && buf[1] == 0x50 && buf[2] == 0x4E && buf[3] == 0x47)
                mime = "image/png";
            return "data:" + mime + ";base64," + base64Encode(buf.data(), buf.size());
        } catch (...) {
            return "";
        }
    }

    static std::string repeatToStr(const winrt::Windows::Foundation::IReference<winrt::Windows::Media::MediaPlaybackAutoRepeatMode>& ref) {
        if (!ref) return "";
        using Mode = winrt::Windows::Media::MediaPlaybackAutoRepeatMode;
        switch (ref.Value()) {
            case Mode::None: return "None";
            case Mode::List: return "List";
            case Mode::Track: return "Track";
        }
        return "";
    }

    void loop() {
        winrt::init_apartment(winrt::apartment_type::multi_threaded);
        winrt::Windows::Media::Control::GlobalSystemMediaTransportControlsSessionManager mgr{ nullptr };
        try {
            mgr = winrt::Windows::Media::Control::GlobalSystemMediaTransportControlsSessionManager::RequestAsync().get();
        } catch (...) {
            winrt::uninit_apartment();
            return;
        }

        std::string lastJson;
        while (running_) {
            try {
                auto session = mgr.GetCurrentSession();
                std::vector<std::string> pending;
                {
                    std::lock_guard<std::mutex> lk(cmdMu_);
                    pending.swap(cmds_);
                }
                if (session) {
                    for (const auto& c : pending) {
                        if (c == "toggle" || c == "playpause") session.TryTogglePlayPauseAsync().get();
                        else if (c == "play") session.TryPlayAsync().get();
                        else if (c == "pause") session.TryPauseAsync().get();
                        else if (c == "next") session.TrySkipNextAsync().get();
                        else if (c == "prev") session.TrySkipPreviousAsync().get();
                        else if (c == "shuffle") {
                            auto pi = session.GetPlaybackInfo();
                            bool cur = pi.IsShuffleActive() ? pi.IsShuffleActive().Value() : false;
                            session.TryChangeShuffleActiveAsync(!cur).get();
                        } else if (c == "repeat") {
                            using Mode = winrt::Windows::Media::MediaPlaybackAutoRepeatMode;
                            auto pi = session.GetPlaybackInfo();
                            Mode cur = pi.AutoRepeatMode() ? pi.AutoRepeatMode().Value() : Mode::None;
                            Mode next = (cur == Mode::None) ? Mode::List : (cur == Mode::List ? Mode::Track : Mode::None);
                            session.TryChangeAutoRepeatModeAsync(next).get();
                        } else if (c.rfind("seek:", 0) == 0) {
                            double ms = std::strtod(c.c_str() + 5, nullptr);
                            session.TryChangePlaybackPositionAsync(static_cast<int64_t>(ms * 10000.0)).get();
                        }
                    }
                }

                Json out = Json::makeObj();
                bool thumbChanged = false;
                std::string trackKey;
                if (!session) {
                    out.set("ok", Json::makeBool(false));
                    out.set("key", Json::makeStr(""));
                    out.set("status", Json::makeStr(""));
                    out.set("title", Json::makeStr(""));
                    out.set("artist", Json::makeStr(""));
                    lastTrackKey_.clear();
                    cachedCover_.clear();
                } else {
                    auto info = session.TryGetMediaPropertiesAsync().get();
                    auto pb = session.GetPlaybackInfo();
                    auto tl = session.GetTimelineProperties();
                    std::string title = toUtf8(std::wstring(info.Title()));
                    std::string artist = toUtf8(std::wstring(info.Artist()));
                    std::string appId = toUtf8(std::wstring(session.SourceAppUserModelId()));
                    trackKey = appId + "|" + title + "|" + artist;
                    if (trackKey != lastTrackKey_) {
                        lastTrackKey_ = trackKey;
                        cachedCover_ = readThumbnailDataUrl(info.Thumbnail());
                        thumbChanged = true;
                    }
                    bool playing = pb.PlaybackStatus() ==
                        winrt::Windows::Media::Control::GlobalSystemMediaTransportControlsSessionPlaybackStatus::Playing;
                    double posMs = std::chrono::duration<double, std::milli>(tl.Position()).count();
                    double durMs = std::chrono::duration<double, std::milli>(tl.EndTime() - tl.StartTime()).count();
                    if (durMs < 0) durMs = 0;
                    if (posMs < 0) posMs = 0;

                    out.set("ok", Json::makeBool(true));
                    out.set("key", Json::makeStr(trackKey));
                    out.set("status", Json::makeStr(playing ? "Playing" : "Paused"));
                    out.set("title", Json::makeStr(title));
                    out.set("artist", Json::makeStr(artist));
                    out.set("app", Json::makeStr(appId));
                    out.set("pos", Json::makeNum(std::round(posMs)));
                    out.set("dur", Json::makeNum(std::round(durMs)));
                    if (pb.IsShuffleActive()) out.set("shuffle", Json::makeBool(pb.IsShuffleActive().Value()));
                    std::string rep = repeatToStr(pb.AutoRepeatMode());
                    if (!rep.empty()) out.set("repeat", Json::makeStr(rep));
                }
                std::string dumped = out.dump();
                if (dumped != lastJson && cb_) {
                    lastJson = std::move(dumped);
                    cb_(out);
                }
                if (thumbChanged && !cachedCover_.empty() && cb_) {
                    Json th = Json::makeObj();
                    th.set("kind", Json::makeStr("thumb"));
                    th.set("key", Json::makeStr(trackKey));
                    th.set("data", Json::makeStr(cachedCover_));
                    cb_(th);
                }
            } catch (...) {}

            for (int i = 0; i < 6 && running_; ++i) Sleep(100);
        }
        winrt::uninit_apartment();
    }
};

} // namespace zi
