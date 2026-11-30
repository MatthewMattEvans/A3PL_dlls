#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace a3fr::codec {

struct EncodeResult {
    bool                 ok = false;
    std::vector<uint8_t> jpegBytes;
    uint32_t             width  = 0;
    uint32_t             height = 0;
    std::string          errorCode;
};

// Decodes an image file via Windows Imaging Component (WIC), downscales if larger
// than maxDim, and encodes as JPEG with the requested quality (0.1f .. 1.0f).
EncodeResult CompressFileToJpeg(
    const std::filesystem::path& filePath,
    uint32_t maxDim = 1600,
    float quality = 0.85f);

} // namespace a3fr::codec
