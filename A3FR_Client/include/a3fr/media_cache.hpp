#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace a3fr::media {

struct FetchResult {
    bool        ok        = false;
    bool        fromCache = false;
    std::string dataUri;
    std::string errorCode;
    std::string errorDetail;
};

struct CacheStats {
    std::size_t   fileCount  = 0;
    std::uint64_t totalBytes = 0;
};

// Fetches an allowed HTTPS image (from local LRU disk cache or via WinHTTP)
// and returns a ready-to-use "data:image/<type>;base64,..." URI.
FetchResult FetchImageDataUri(std::string_view url);

CacheStats GetCacheStats();
std::size_t ClearCache();

} // namespace a3fr::media
