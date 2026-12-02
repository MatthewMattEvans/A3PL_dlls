#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace a3fr::tex {

struct SetResult {
    bool        ok     = false;
    uint32_t    width  = 0;
    uint32_t    height = 0;
    std::string errorCode;
};

struct StoreStats {
    std::size_t   slotCount  = 0;
    std::uint64_t totalBytes = 0;
    uint32_t      lastFormat = 0;
};

// Downloads an allowed HTTPS image from fishersreborn.fr (via LRU disk cache),
// decodes it to 32-bit RGBA via WIC, and stores it under slotId for Arma 3 2.22.
SetResult SetSlotFromUrl(std::string_view slotId, std::string_view url);

// Pushes a decoded RGBA8888 video frame directly into slotId and marks it dirty.
void SetSlotRawRgba(std::string_view slotId, uint32_t width, uint32_t height, std::vector<uint8_t>&& rgba);

// Engine callbacks invoked by Arma 3 2.22 Extension Texture Source on its texture thread.
bool HasSlotUpdate(const char* uniqueName);
void FillTextureBuffer(
    const char* uniqueName,
    uint16_t width,
    uint16_t height,
    uint16_t pitch,
    uint8_t mipLevel,
    uint32_t format,
    void* buffer);

bool ClearSlot(std::string_view slotId);
void ClearAll();
StoreStats GetStats();

} // namespace a3fr::tex
