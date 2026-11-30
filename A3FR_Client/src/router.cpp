#include "a3fr/router.hpp"
#include "a3fr/callback.hpp"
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

    if (cmd == "shutdown") {
        WorkerQueue::Instance().Shutdown();
        return {0, "OK|stopped"};
    }

    return {1, "ERR|unknown_command"};
}

} // namespace a3fr
