#include "a3fr/router.hpp"
#include "a3fr/callback.hpp"
#include "a3fr/cinema_cache.hpp"
#include "a3fr/media_cache.hpp"
#include "a3fr/photo_upload.hpp"
#include "a3fr/radio_player.hpp"
#include "a3fr/sandbox.hpp"
#include "a3fr/texture_store.hpp"
#include "a3fr/version.hpp"
#include "a3fr/audio_mixer.hpp"
#include "a3fr/video_player.hpp"
#include "a3fr/worker.hpp"

#include <string>

namespace a3fr {

std::string UnquoteArmaArg(const char* raw) {
    if (!raw) {
        return {};
    }
    std::string s(raw);
    if (s.size() >= 2 && s.front() == '"' && s.back() == '"') {
        s = s.substr(1, s.size() - 2);
        std::string unescaped;
        unescaped.reserve(s.size());
        for (std::size_t i = 0; i < s.size(); ++i) {
            if (s[i] == '"' && i + 1 < s.size() && s[i + 1] == '"') {
                unescaped.push_back('"');
                ++i;
            } else {
                unescaped.push_back(s[i]);
            }
        }
        return unescaped;
    }
    return s;
}

CommandResult DispatchCommand(const std::string& cmd, const std::vector<std::string>& args) {
    if (cmd == "version") {
        return {0, kExtensionVersion};
    }

    if (cmd == "ping") {
        return {0, "pong"};
    }

    if (cmd == "status") {
        const bool cbReady = CallbackDispatcher::Instance().IsRegistered();
        const bool workerUp = WorkerQueue::Instance().IsRunning();
        const std::string body =
            std::string("OK|v=") + kExtensionVersion +
            "|proto=" + std::to_string(kProtocolVersion) +
            "|cb=" + (cbReady ? "1" : "0") +
            "|worker=" + (workerUp ? "1" : "0");
        return {0, body};
    }

    // Async echo test validating worker thread + chunked ExtensionCallback pipeline.
    if (cmd == "ping_async") {
        const std::string reqId = args.empty() ? "ping_0" : args[0];
        const std::string payload = args.size() >= 2 ? args[1] : "pong_async";
        const bool queued = WorkerQueue::Instance().Enqueue([reqId, payload]() {
            CallbackDispatcher::Instance().Emit(reqId, "pong", payload);
        });
        if (!queued) {
            return {2, "ERR|queue_full"};
        }
        return {0, "QUEUED|" + reqId};
    }

    // Diagnostic check for URL sandbox validation (used in smoke tests / dev).
    if (cmd == "check_url") {
        if (args.empty()) {
            return {1, "ERR|missing_url"};
        }
        const auto validated = sandbox::ValidateHttpsUrl(args[0]);
        return validated ? CommandResult{0, "OK|allowed"} : CommandResult{1, "ERR|blocked"};
    }

    // Phase 1: Async HTTPS image fetch with local LRU disk cache.
    if (cmd == "fetch_image") {
        if (args.size() < 2 || args[0].empty() || args[1].empty()) {
            return {1, "ERR|missing_args"};
        }
        const std::string reqId = args[0];
        const std::string url = args[1];
        const bool queued = WorkerQueue::Instance().Enqueue([reqId, url]() {
            const auto res = media::FetchImageDataUri(url);
            if (res.ok) {
                CallbackDispatcher::Instance().Emit(reqId, "image", res.dataUri);
            } else {
                CallbackDispatcher::Instance().EmitError(reqId, res.errorCode, res.errorDetail);
            }
        });
        if (!queued) {
            return {2, "ERR|queue_full"};
        }
        return {0, "QUEUED|" + reqId};
    }

    if (cmd == "cache_stats") {
        const auto stats = media::GetCacheStats();
        return {0, "OK|files=" + std::to_string(stats.fileCount) +
                   "|bytes=" + std::to_string(stats.totalBytes)};
    }

    if (cmd == "cache_clear") {
        const std::size_t removed = media::ClearCache();
        return {0, "OK|removed=" + std::to_string(removed)};
    }

    // Phase 2: Async screenshot JPEG compression (WIC) + tokenized HTTPS upload.
    if (cmd == "upload_photo") {
        if (args.size() < 3 || args[0].empty() || args[1].empty() || args[2].empty()) {
            return {1, "ERR|missing_args"};
        }
        const std::string reqId    = args[0];
        const std::string filename = args[1];
        const std::string token    = args[2];
        const std::string album    = args.size() >= 4 ? args[3] : "Camera";
        const std::string cropSpec = args.size() >= 5 ? args[4] : "";
        const bool queued = WorkerQueue::Instance().Enqueue([reqId, filename, token, album, cropSpec]() {
            const auto res = photo::UploadPhoneScreenshot(filename, token, album, cropSpec);
            if (res.ok) {
                CallbackDispatcher::Instance().Emit(reqId, "photo_uploaded", res.payload);
            } else {
                CallbackDispatcher::Instance().EmitError(reqId, res.errorCode, res.errorDetail);
            }
        });
        if (!queued) {
            return {2, "ERR|queue_full"};
        }
        return {0, "QUEUED|" + reqId};
    }

    // Phase 3: HTTPS Webradio streaming (Windows Media Foundation audio-only).
    if (cmd == "radio_play") {
        if (args.empty() || args[0].empty()) {
            return {1, "ERR|missing_url"};
        }
        const std::string url = args[0];
        if (!radio::ValidateStreamUrl(url)) {
            return {1, "ERR|blocked_stream_url"};
        }
        float vol = 0.65f;
        if (args.size() >= 2 && !args[1].empty()) {
            try { vol = std::stof(args[1]); } catch (...) {}
        }
        const bool queued = WorkerQueue::Instance().Enqueue([url, vol]() {
            radio::RadioPlayer::Instance().Play(url, vol);
        });
        return queued ? CommandResult{0, "OK|playing"} : CommandResult{2, "ERR|queue_full"};
    }

    if (cmd == "radio_stop") {
        const bool queued = WorkerQueue::Instance().Enqueue([]() {
            radio::RadioPlayer::Instance().Stop();
        });
        return queued ? CommandResult{0, "OK|stopped"} : CommandResult{2, "ERR|queue_full"};
    }

    if (cmd == "radio_volume") {
        if (args.empty()) {
            return {1, "ERR|missing_volume"};
        }
        float vol = 0.65f;
        try { vol = std::stof(args[0]); } catch (...) { return {1, "ERR|bad_volume"}; }
        radio::RadioPlayer::Instance().SetVolume(vol);
        return {0, "OK"};
    }

    if (cmd == "radio_mute") {
        const bool muted = (!args.empty() && (args[0] == "1" || args[0] == "true"));
        radio::RadioPlayer::Instance().SetMuted(muted);
        return {0, muted ? "OK|muted=1" : "OK|muted=0"};
    }

    if (cmd == "radio_status") {
        const auto st = radio::RadioPlayer::Instance().GetStatus();
        return {0, std::string("OK|playing=") + (st.playing ? "1" : "0") +
                   "|muted=" + (st.muted ? "1" : "0") +
                   "|vol=" + std::to_string(static_cast<int>(st.volume * 100.0f + 0.5f))};
    }

    // Phase 4: Async server-side YouTube/.ogv preparation on fishersreborn.fr.
    if (cmd == "cinema_prepare") {
        if (args.size() < 2 || args[0].empty() || args[1].empty()) {
            return {1, "ERR|missing_args"};
        }
        const std::string reqId = args[0];
        const std::string url   = args[1];
        const bool queued = WorkerQueue::Instance().Enqueue([reqId, url]() {
            const auto res = cinema::PrepareVideo(url, [&reqId](std::string_view status) {
                CallbackDispatcher::Instance().Emit(reqId, "progress", status);
            });
            if (res.ok) {
                CallbackDispatcher::Instance().Emit(reqId, "cinema_prepared", res.payload);
            } else {
                CallbackDispatcher::Instance().EmitError(reqId, res.errorCode, "");
            }
        });
        if (!queued) {
            return {2, "ERR|queue_full"};
        }
        return {0, "QUEUED|" + reqId};
    }

    // Phase 4: Async HTTPS Cinema .ogv/.ogg download with progress callbacks & LRU cache.
    if (cmd == "cinema_download") {
        if (args.size() < 2 || args[0].empty() || args[1].empty()) {
            return {1, "ERR|missing_args"};
        }
        const std::string reqId = args[0];
        const std::string url   = args[1];
        const bool queued = WorkerQueue::Instance().Enqueue([reqId, url]() {
            const auto res = cinema::DownloadMediaFile(
                url,
                [&reqId](int pct, std::uint64_t dl, std::uint64_t total) {
                    const std::string p =
                        std::to_string(pct) + "|" + std::to_string(dl) + "|" + std::to_string(total);
                    CallbackDispatcher::Instance().Emit(reqId, "progress", p);
                });
            if (res.ok) {
                CallbackDispatcher::Instance().Emit(reqId, "cinema_ready", res.localPath);
            } else {
                CallbackDispatcher::Instance().EmitError(reqId, res.errorCode, "");
            }
        });
        if (!queued) {
            return {2, "ERR|queue_full"};
        }
        return {0, "QUEUED|" + reqId};
    }

    if (cmd == "cinema_cancel") {
        cinema::CancelActiveDownload();
        return {0, "OK|cancelled"};
    }

    if (cmd == "cinema_stats") {
        const auto st = cinema::GetCacheStats();
        return {0, "OK|files=" + std::to_string(st.fileCount) +
                   "|bytes=" + std::to_string(st.totalBytes)};
    }

    if (cmd == "cinema_clear") {
        const std::size_t removed = cinema::ClearCache();
        return {0, "OK|removed=" + std::to_string(removed)};
    }

    if (cmd == "cinema_list") {
        if (args.size() < 1 || args[0].empty()) {
            return {1, "ERR|missing_args"};
        }
        const std::string reqId = args[0];
        const bool queued = WorkerQueue::Instance().Enqueue([reqId]() {
            const auto res = cinema::FetchLibraryJson();
            if (res.ok) {
                CallbackDispatcher::Instance().Emit(reqId, "cinema_list", res.payload);
            } else {
                CallbackDispatcher::Instance().EmitError(reqId, res.errorCode, "");
            }
        });
        if (!queued) {
            return {2, "ERR|queue_full"};
        }
        return {0, "QUEUED|" + reqId};
    }

    // V2.1: Arma 3 2.22 dynamic 3D textures (WIC HTTPS -> RVExtensionFillTextureSource).
    if (cmd == "tex_set_url") {
        if (args.size() < 3 || args[0].empty() || args[1].empty() || args[2].empty()) {
            return {1, "ERR|missing_args"};
        }
        const std::string reqId  = args[0];
        const std::string slotId = args[1];
        const std::string url    = args[2];
        const bool queued = WorkerQueue::Instance().Enqueue([reqId, slotId, url]() {
            const auto res = tex::SetSlotFromUrl(slotId, url);
            if (res.ok) {
                const std::string payload =
                    slotId + "|" + std::to_string(res.width) + "|" + std::to_string(res.height);
                CallbackDispatcher::Instance().Emit(reqId, "tex_ready", payload);
            } else {
                CallbackDispatcher::Instance().EmitError(reqId, res.errorCode, "");
            }
        });
        if (!queued) {
            return {2, "ERR|queue_full"};
        }
        return {0, "QUEUED|" + reqId};
    }

    if (cmd == "tex_clear") {
        if (args.size() < 1 || args[0].empty()) {
            tex::ClearAll();
            return {0, "OK|cleared_all"};
        }
        const bool removed = tex::ClearSlot(args[0]);
        return {0, std::string("OK|removed=") + (removed ? "1" : "0")};
    }

    if (cmd == "tex_stats") {
        const auto st = tex::GetStats();
        return {0, "OK|slots=" + std::to_string(st.slotCount) +
                   "|bytes=" + std::to_string(st.totalBytes) +
                   "|last_fmt=" + std::to_string(st.lastFormat)};
    }

    // V2.2: Native Media Foundation MP4/H.264 3D video player (instant Pause/Resume/Seek).
    if (cmd == "video_play") {
        if (args.size() < 3 || args[0].empty() || args[1].empty() || args[2].empty()) {
            return {1, "ERR|missing_args"};
        }
        const std::string reqId  = args[0];
        const std::string slotId = args[1];
        const std::string url    = args[2];
        double startSec = 0.0;
        double vol      = 0.85;
        bool   loop     = false;
        if (args.size() >= 4 && !args[3].empty()) {
            try { startSec = std::stod(args[3]); } catch (...) { startSec = 0.0; }
        }
        if (args.size() >= 5 && !args[4].empty()) {
            try { vol = std::stod(args[4]); } catch (...) { vol = 0.85; }
        }
        if (args.size() >= 6 && !args[5].empty()) {
            loop = (args[5] == "1" || args[5] == "true");
        }
        const bool queued = WorkerQueue::Instance().Enqueue([reqId, slotId, url, startSec, vol, loop]() {
            const auto res = video::VideoPlayer::Instance().PlayUrl(
                slotId, url, startSec, vol, loop,
                [&reqId](int pct, std::uint64_t dl, std::uint64_t total) {
                    const std::string p =
                        std::to_string(pct) + "|" + std::to_string(dl) + "|" + std::to_string(total);
                    CallbackDispatcher::Instance().Emit(reqId, "progress", p);
                });
            if (res.ok) {
                const std::string p = slotId + "|" +
                    std::to_string(static_cast<int>(res.durationSec)) + "|" +
                    std::to_string(res.width) + "|" + std::to_string(res.height);
                CallbackDispatcher::Instance().Emit(reqId, "video_ready", p);
            } else {
                CallbackDispatcher::Instance().EmitError(reqId, res.errorCode, "");
            }
        });
        if (!queued) {
            return {2, "ERR|queue_full"};
        }
        return {0, "QUEUED|" + reqId};
    }

    if (cmd == "video_pause") {
        return {0, video::VideoPlayer::Instance().Pause() ? "OK|paused" : "OK|idle"};
    }

    if (cmd == "video_resume") {
        return {0, video::VideoPlayer::Instance().Resume() ? "OK|resumed" : "OK|idle"};
    }

    if (cmd == "video_seek") {
        if (args.size() < 1 || args[0].empty()) {
            return {1, "ERR|missing_args"};
        }
        double sec = 0.0;
        try { sec = std::stod(args[0]); } catch (...) { return {1, "ERR|invalid_seconds"}; }
        return {0, video::VideoPlayer::Instance().Seek(sec) ? "OK|seeked" : "OK|idle"};
    }

    if (cmd == "video_volume") {
        if (args.size() < 1 || args[0].empty()) {
            return {1, "ERR|missing_args"};
        }
        double vol = 0.85;
        try { vol = std::stod(args[0]); } catch (...) { return {1, "ERR|invalid_volume"}; }
        video::VideoPlayer::Instance().SetVolume(vol);
        return {0, "OK|volume"};
    }

    if (cmd == "video_stop") {
        video::VideoPlayer::Instance().Stop();
        return {0, "OK|stopped"};
    }

    if (cmd == "video_status") {
        const auto st = video::VideoPlayer::Instance().GetStatus();
        return {0, "OK|playing=" + std::string(st.playing ? "1" : "0") +
                   "|paused=" + std::string(st.paused ? "1" : "0") +
                   "|pos=" + std::to_string(static_cast<int>(st.positionSec)) +
                   "|dur=" + std::to_string(static_cast<int>(st.durationSec)) +
                   "|vol=" + std::to_string(st.volumePct) +
                   "|frames=" + std::to_string(st.framesDecoded) +
                   "|slot=" + st.slotId +
                   (st.lastErr.empty() ? "" : ("|err=" + st.lastErr))};
    }

    // V2.3: PMMS Multi-channel 3D Audio Mixer (Boombox / DJ / Autoradio).
    if (cmd == "audio_prepare") {
        if (args.size() < 2 || args[0].empty() || args[1].empty()) {
            return {1, "ERR|missing_args"};
        }
        const std::string reqId = args[0];
        const std::string rawUrl = args[1];
        const bool queued = WorkerQueue::Instance().Enqueue([reqId, rawUrl]() {
            const auto res = audio::PrepareAudio(rawUrl, [&reqId](std::string_view st) {
                CallbackDispatcher::Instance().Emit(reqId, "progress", st);
            });
            if (res.ok) {
                CallbackDispatcher::Instance().Emit(reqId, "audio_prepared", res.payload);
            } else {
                CallbackDispatcher::Instance().EmitError(reqId, res.errorCode, "");
            }
        });
        if (!queued) {
            return {2, "ERR|queue_full"};
        }
        return {0, "QUEUED|" + reqId};
    }

    if (cmd == "audio_list") {
        if (args.size() < 1 || args[0].empty()) {
            return {1, "ERR|missing_args"};
        }
        const std::string reqId = args[0];
        const bool queued = WorkerQueue::Instance().Enqueue([reqId]() {
            const auto res = audio::FetchAudioLibraryJson();
            if (res.ok) {
                CallbackDispatcher::Instance().Emit(reqId, "audio_list", res.payload);
            } else {
                CallbackDispatcher::Instance().EmitError(reqId, res.errorCode, "");
            }
        });
        if (!queued) {
            return {2, "ERR|queue_full"};
        }
        return {0, "QUEUED|" + reqId};
    }

    if (cmd == "audio_play") {
        if (args.size() < 3 || args[0].empty() || args[1].empty() || args[2].empty()) {
            return {1, "ERR|missing_args"};
        }
        const std::string reqId  = args[0];
        const std::string slotId = args[1];
        const std::string url    = args[2];
        double startSec = 0.0;
        double vol      = 0.85;
        bool   loop     = false;
        if (args.size() >= 4 && !args[3].empty()) {
            try { startSec = std::stod(args[3]); } catch (...) { startSec = 0.0; }
        }
        if (args.size() >= 5 && !args[4].empty()) {
            try { vol = std::stod(args[4]); } catch (...) { vol = 0.85; }
        }
        if (args.size() >= 6 && !args[5].empty()) {
            loop = (args[5] == "1" || args[5] == "true");
        }
        const bool queued = WorkerQueue::Instance().Enqueue([reqId, slotId, url, startSec, vol, loop]() {
            const auto res = audio::AudioMixer::Instance().Play(slotId, url, startSec, vol, loop);
            if (res.ok) {
                const std::string p = slotId + "|" + std::to_string(static_cast<int>(res.durationSec));
                CallbackDispatcher::Instance().Emit(reqId, "audio_ready", p);
            } else {
                CallbackDispatcher::Instance().EmitError(reqId, res.errorCode, "");
            }
        });
        if (!queued) {
            return {2, "ERR|queue_full"};
        }
        return {0, "QUEUED|" + reqId};
    }

    if (cmd == "audio_volume") {
        if (args.size() < 2 || args[0].empty() || args[1].empty()) {
            return {1, "ERR|missing_args"};
        }
        double vol = 0.85;
        try { vol = std::stod(args[1]); } catch (...) { return {1, "ERR|invalid_volume"}; }
        return {0, audio::AudioMixer::Instance().SetVolume(args[0], vol) ? "OK|volume" : "OK|idle"};
    }

    if (cmd == "audio_seek") {
        if (args.size() < 2 || args[0].empty() || args[1].empty()) {
            return {1, "ERR|missing_args"};
        }
        double sec = 0.0;
        try { sec = std::stod(args[1]); } catch (...) { return {1, "ERR|invalid_seconds"}; }
        return {0, audio::AudioMixer::Instance().Seek(args[0], sec) ? "OK|seeked" : "OK|idle"};
    }

    if (cmd == "audio_pause") {
        if (args.size() < 1 || args[0].empty()) {
            return {1, "ERR|missing_args"};
        }
        return {0, audio::AudioMixer::Instance().Pause(args[0]) ? "OK|paused" : "OK|idle"};
    }

    if (cmd == "audio_resume") {
        if (args.size() < 1 || args[0].empty()) {
            return {1, "ERR|missing_args"};
        }
        return {0, audio::AudioMixer::Instance().Resume(args[0]) ? "OK|resumed" : "OK|idle"};
    }

    if (cmd == "audio_stop") {
        const std::string slot = (args.size() >= 1) ? args[0] : "";
        const bool stopped = audio::AudioMixer::Instance().Stop(slot);
        return {0, stopped ? "OK|stopped" : "OK|idle"};
    }

    if (cmd == "audio_status") {
        const std::string slot = (args.size() >= 1) ? args[0] : "";
        const auto st = audio::AudioMixer::Instance().GetStatus(slot);
        if (slot.empty()) {
            return {0, "OK|count=" + std::to_string(st.activeCount)};
        }
        return {0, "OK|playing=" + std::string(st.playing ? "1" : "0") +
                   "|paused=" + std::string(st.paused ? "1" : "0") +
                   "|pos=" + std::to_string(static_cast<int>(st.positionSec)) +
                   "|dur=" + std::to_string(static_cast<int>(st.durationSec)) +
                   "|vol=" + std::to_string(st.volumePct) +
                   "|count=" + std::to_string(st.activeCount)};
    }

    if (cmd == "shutdown") {
        cinema::CancelActiveDownload();
        audio::AudioMixer::Instance().Shutdown();
        video::VideoPlayer::Instance().Shutdown();
        radio::RadioPlayer::Instance().Shutdown();
        tex::ClearAll();
        WorkerQueue::Instance().Shutdown();
        return {0, "OK|stopped"};
    }

    return {1, "ERR|unknown_command"};
}

} // namespace a3fr
