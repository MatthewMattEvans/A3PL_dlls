#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>

namespace a3fr::cinema {

struct DownloadResult {
    bool        ok        = false;
    bool        fromCache = false;
    std::string localPath;
    std::string errorCode;
};

struct CacheStats {
    std::size_t   fileCount  = 0;
    std::uint64_t totalBytes = 0;
};

using ProgressCallback = std::function<void(int percent, std::uint64_t downloaded, std::uint64_t total)>;

// Downloads an allowed HTTPS .ogv / .ogg cinema file from fishersreborn.fr into the
// local LRU cache, emitting throttled progress percentages.
DownloadResult DownloadMediaFile(std::string_view url, const ProgressCallback& onProgress);

// Signals any active cinema download to abort cleanly.
void CancelActiveDownload();

CacheStats GetCacheStats();
std::size_t ClearCache();

} // namespace a3fr::cinema
