#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <string_view>

namespace a3fr::video {

struct PlayResult {
    bool        ok          = false;
    uint32_t    width       = 0;
    uint32_t    height      = 0;
    double      durationSec = 0.0;
    std::string errorCode;
};

struct VideoStatus {
    bool        playing       = false;
    bool        paused        = false;
    double      positionSec   = 0.0;
    double      durationSec   = 0.0;
    int         volumePct     = 100;
    uint64_t    framesDecoded = 0;
    std::string slotId;
    std::string lastErr;
};

using ProgressCallback = std::function<void(int percent, std::uint64_t downloaded, std::uint64_t total)>;

// Native Windows Media Foundation MP4/H.264 player feeding Arma 3 2.22 texture slots.
// Audio + master clock run via IMFMediaEngine; video frames decode via IMFSourceReader.
class VideoPlayer {
public:
    static VideoPlayer& Instance();

    PlayResult PlayUrl(
        std::string_view slotId,
        std::string_view url,
        double startSec,
        double volume,
        bool loop,
        const ProgressCallback& onProgress = {});

    bool Pause();
    bool Resume();
    bool Seek(double seconds);
    bool SetVolume(double volume);
    void Stop();
    void Shutdown();
    VideoStatus GetStatus() const;

private:
    VideoPlayer() = default;
    ~VideoPlayer();
    VideoPlayer(const VideoPlayer&) = delete;
    VideoPlayer& operator=(const VideoPlayer&) = delete;
};

} // namespace a3fr::video
