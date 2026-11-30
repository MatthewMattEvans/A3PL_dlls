#include "a3fr/router.hpp"
#include "a3fr/callback.hpp"
#include "a3fr/media_cache.hpp"
#include "a3fr/photo_upload.hpp"
#include "a3fr/sandbox.hpp"
#include "a3fr/version.hpp"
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

    if (cmd == "shutdown") {
        WorkerQueue::Instance().Shutdown();
        return {0, "OK|stopped"};
    }

    return {1, "ERR|unknown_command"};
}

} // namespace a3fr
