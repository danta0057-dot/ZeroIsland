#pragma once
#include <windows.h>
#include <winrt/Windows.Foundation.h>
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
                // Drain pending commands first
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
                        } else if (c.rfind("seek:", 0) == 0) {
                            double sec = std::strtod(c.c_str() + 5, nullptr);
                            session.TryChangePlaybackPositionAsync(static_cast<int64_t>(sec * 10000000.0)).get();
                        }
                    }
                }

                Json out = Json::makeObj();
                if (!session) {
                    out.set("ok", Json::makeBool(false));
                    out.set("playing", Json::makeBool(false));
                    out.set("title", Json::makeStr(""));
                    out.set("artist", Json::makeStr(""));
                    out.set("cover", Json::makeStr(""));
                } else {
                    auto info = session.TryGetMediaPropertiesAsync().get();
                    auto pb = session.GetPlaybackInfo();
                    auto tl = session.GetTimelineProperties();
                    std::string title = toUtf8(std::wstring(info.Title()));
                    std::string artist = toUtf8(std::wstring(info.Artist()));
                    std::string album = toUtf8(std::wstring(info.AlbumTitle()));
                    std::string appId = toUtf8(std::wstring(session.SourceAppUserModelId()));
                    std::string trackKey = appId + "|" + title + "|" + artist;
                    if (trackKey != lastTrackKey_) {
                        lastTrackKey_ = trackKey;
                        cachedCover_ = readThumbnailDataUrl(info.Thumbnail());
                    }
                    bool playing = pb.PlaybackStatus() ==
                        winrt::Windows::Media::Control::GlobalSystemMediaTransportControlsSessionPlaybackStatus::Playing;
                    double pos = std::chrono::duration<double>(tl.Position()).count();
                    double dur = std::chrono::duration<double>(tl.EndTime() - tl.StartTime()).count();
                    if (dur < 0) dur = 0;

                    out.set("ok", Json::makeBool(true));
                    out.set("active", Json::makeBool(true));
                    out.set("playing", Json::makeBool(playing));
                    out.set("title", Json::makeStr(title));
                    out.set("artist", Json::makeStr(artist));
                    out.set("album", Json::makeStr(album));
                    out.set("app", Json::makeStr(appId));
                    out.set("source", Json::makeStr(appId));
                    out.set("cover", Json::makeStr(cachedCover_));
                    out.set("pos", Json::makeNum(pos));
                    out.set("dur", Json::makeNum(dur));
                    out.set("shuffle", Json::makeBool(pb.IsShuffleActive() ? pb.IsShuffleActive().Value() : false));
                }
                std::string dumped = out.dump();
                if (dumped != lastJson && cb_) {
                    lastJson = std::move(dumped);
                    cb_(out);
                }
            } catch (...) {}

            for (int i = 0; i < 6 && running_; ++i) Sleep(100);
        }
        winrt::uninit_apartment();
    }
};

} // namespace zi
