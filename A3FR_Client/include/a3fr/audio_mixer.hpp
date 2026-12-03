#pragma once

#include <cstddef>
#include <functional>
#include <string>
#include <string_view>

namespace a3fr::audio {

struct PrepareResult {
    bool        ok = false;
    std::string payload; // "<dur>|<title>|<url>"
    std::string errorCode;
};

struct PlayResult {
    bool        ok          = false;
    double      durationSec = 0.0;
    std::string errorCode;
};

struct ChannelStatus {
    bool        playing     = false;
    bool        paused      = false;
    double      positionSec = 0.0;
    double      durationSec = 0.0;
    int         volumePct   = 100;
    std::size_t activeCount = 0;
};

using StatusCallback = std::function<void(std::string_view status)>;

// Prepare or resolve a YouTube/hosted track on fishersreborn.fr (fast audio-only .m4a).
PrepareResult PrepareAudio(std::string_view rawUrl, const StatusCallback& onStatus = {});

// Fetch cached audio library JSON from fishersreborn.fr.
PrepareResult FetchAudioLibraryJson();

// Multi-channel Windows Media Foundation 3D audio mixer (up to 6 simultaneous channels).
class AudioMixer {
public:
    static AudioMixer& Instance();

    PlayResult Play(
        std::string_view slotId,
        std::string_view url,
        double startSec = 0.0,
        double volume = 0.85,
        bool loop = false);

    bool SetVolume(std::string_view slotId, double volume);
    bool Seek(std::string_view slotId, double seconds);
    bool Pause(std::string_view slotId);
    bool Resume(std::string_view slotId);
    bool Stop(std::string_view slotId = {}); // empty = stop all channels
    void Shutdown();
    ChannelStatus GetStatus(std::string_view slotId = {}) const;

private:
    AudioMixer() = default;
    ~AudioMixer();
    AudioMixer(const AudioMixer&) = delete;
    AudioMixer& operator=(const AudioMixer&) = delete;
};

} // namespace a3fr::audio
