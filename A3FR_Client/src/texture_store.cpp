#include "a3fr/texture_store.hpp"
#include "a3fr/image_codec.hpp"
#include "a3fr/media_cache.hpp"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace a3fr::tex {

namespace {

constexpr std::size_t   kMaxSlots      = 32;
constexpr std::uint64_t kMaxTotalBytes = 128ULL * 1024ULL * 1024ULL; // 128 MB RAM cap
constexpr uint32_t      kDxgiBgraUnorm = 87;
constexpr uint32_t      kDxgiBgrxUnorm = 88;
constexpr uint32_t      kDxgiBgraSrgb  = 91;

struct SlotEntry {
    uint32_t             width  = 0;
    uint32_t             height = 0;
    std::vector<uint8_t> bgra;
    bool                 dirty  = false;
    uint64_t             seq    = 0;
};

std::mutex g_texMutex;
std::unordered_map<std::string, SlotEntry> g_slots;
std::atomic<uint32_t> g_lastFormat{0};
uint64_t g_seqCounter = 0;

bool IsValidSlotId(std::string_view id) {
    if (id.empty() || id.size() > 64) {
        return false;
    }
    for (char c : id) {
        const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                        (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.';
        if (!ok) {
            return false;
        }
    }
    return true;
}

void EnforceMemoryCapLocked() {
    auto totalBytes = [&]() -> std::uint64_t {
        std::uint64_t sum = 0;
        for (const auto& kv : g_slots) {
            sum += kv.second.bgra.size();
        }
        return sum;
    };

    while (g_slots.size() > kMaxSlots || totalBytes() > kMaxTotalBytes) {
        auto oldest = g_slots.end();
        for (auto it = g_slots.begin(); it != g_slots.end(); ++it) {
            if (oldest == g_slots.end() || it->second.seq < oldest->second.seq) {
                oldest = it;
            }
        }
        if (oldest == g_slots.end()) {
            break;
        }
        g_slots.erase(oldest);
    }
}

void FillSolidDark(uint16_t width, uint16_t height, uint16_t pitch, void* buffer) {
    auto* dst = static_cast<uint8_t*>(buffer);
    const std::size_t rowBytes = static_cast<std::size_t>(width) * 4;
    if (pitch < rowBytes) {
        return;
    }
    for (uint16_t y = 0; y < height; ++y) {
        uint8_t* row = dst + static_cast<std::size_t>(y) * pitch;
        for (uint16_t x = 0; x < width; ++x) {
            row[x * 4 + 0] = 20;
            row[x * 4 + 1] = 14;
            row[x * 4 + 2] = 11;
            row[x * 4 + 3] = 255;
        }
    }
}

} // namespace

SetResult SetSlotFromUrl(std::string_view slotId, std::string_view url) {
    SetResult out;
    if (!IsValidSlotId(slotId)) {
        out.errorCode = "invalid_slot_id";
        return out;
    }

    const auto raw = media::FetchImageBytes(url);
    if (!raw.ok) {
        out.errorCode = raw.errorCode.empty() ? "fetch_failed" : raw.errorCode;
        return out;
    }

    auto dec = codec::DecodeMemoryToBgra(raw.bytes, 2048);
    if (!dec.ok || dec.bgraPixels.empty()) {
        out.errorCode = dec.errorCode.empty() ? "decode_failed" : dec.errorCode;
        return out;
    }

    {
        std::lock_guard<std::mutex> lock(g_texMutex);
        SlotEntry entry;
        entry.width  = dec.width;
        entry.height = dec.height;
        entry.bgra   = std::move(dec.bgraPixels);
        entry.dirty  = true;
        entry.seq    = ++g_seqCounter;
        g_slots[std::string(slotId)] = std::move(entry);
        EnforceMemoryCapLocked();
    }

    out.ok     = true;
    out.width  = dec.width;
    out.height = dec.height;
    return out;
}

void SetSlotRawRgba(std::string_view slotId, uint32_t width, uint32_t height, std::vector<uint8_t>&& rgba) {
    if (!IsValidSlotId(slotId) || width == 0 || height == 0 ||
        rgba.size() < static_cast<std::size_t>(width) * height * 4) {
        return;
    }
    std::lock_guard<std::mutex> lock(g_texMutex);
    auto& entry = g_slots[std::string(slotId)];
    entry.width  = width;
    entry.height = height;
    entry.bgra   = std::move(rgba);
    entry.dirty  = true;
    entry.seq    = ++g_seqCounter;
    EnforceMemoryCapLocked();
}

bool HasSlotUpdate(const char* uniqueName) {
    if (!uniqueName || !*uniqueName) {
        return false;
    }
    std::lock_guard<std::mutex> lock(g_texMutex);
    const auto it = g_slots.find(uniqueName);
    return it != g_slots.end() && it->second.dirty;
}

void FillTextureBuffer(
    const char* uniqueName,
    uint16_t width,
    uint16_t height,
    uint16_t pitch,
    uint8_t mipLevel,
    uint32_t format,
    void* buffer) {
    if (!buffer || width == 0 || height == 0 || pitch < static_cast<uint16_t>(width * 4)) {
        return;
    }

    g_lastFormat.store(format, std::memory_order_relaxed);
    // Pixels are stored as RGBA8888 (native for Arma 3 2.22); only swap R<->B for explicit DXGI BGRA formats.
    const bool swapRB = (format == kDxgiBgraUnorm || format == kDxgiBgrxUnorm || format == kDxgiBgraSrgb);

    std::lock_guard<std::mutex> lock(g_texMutex);
    if (!uniqueName || !*uniqueName) {
        FillSolidDark(width, height, pitch, buffer);
        return;
    }

    const auto it = g_slots.find(uniqueName);
    if (it == g_slots.end() || it->second.bgra.empty() || it->second.width == 0 || it->second.height == 0) {
        FillSolidDark(width, height, pitch, buffer);
        return;
    }

    SlotEntry& slot = it->second;
    const uint32_t srcW = slot.width;
    const uint32_t srcH = slot.height;
    const uint8_t* src  = slot.bgra.data();
    auto* dst           = static_cast<uint8_t*>(buffer);

    if (srcW == width && srcH == height && !swapRB) {
        const std::size_t rowBytes = static_cast<std::size_t>(width) * 4;
        for (uint16_t y = 0; y < height; ++y) {
            std::memcpy(dst + static_cast<std::size_t>(y) * pitch,
                        src + static_cast<std::size_t>(y) * rowBytes,
                        rowBytes);
        }
    } else {
        // Fast fixed-point bilinear resampling (8-bit fractional weights) with precomputed X LUT.
        thread_local std::vector<uint32_t> x0Lut;
        thread_local std::vector<uint32_t> x1Lut;
        thread_local std::vector<uint16_t> wxLut;
        if (x0Lut.size() < width) {
            x0Lut.resize(width);
            x1Lut.resize(width);
            wxLut.resize(width);
        }
        const uint32_t maxSrcX = (srcW > 1) ? (srcW - 1) : 0;
        const uint32_t maxSrcY = (srcH > 1) ? (srcH - 1) : 0;
        for (uint16_t x = 0; x < width; ++x) {
            const uint32_t fx = (width > 1 && srcW > 1)
                ? static_cast<uint32_t>((static_cast<uint64_t>(x) * (srcW - 1) * 256ULL) / (width - 1))
                : 0;
            const uint32_t x0 = fx >> 8;
            x0Lut[x] = x0 * 4;
            x1Lut[x] = (std::min)(x0 + 1, maxSrcX) * 4;
            wxLut[x] = static_cast<uint16_t>(fx & 0xFF);
        }

        const std::size_t srcStride = static_cast<std::size_t>(srcW) * 4;
        for (uint16_t y = 0; y < height; ++y) {
            const uint32_t fy = (height > 1 && srcH > 1)
                ? static_cast<uint32_t>((static_cast<uint64_t>(y) * (srcH - 1) * 256ULL) / (height - 1))
                : 0;
            const uint32_t y0 = fy >> 8;
            const uint32_t y1 = (std::min)(y0 + 1, maxSrcY);
            const uint32_t wy = fy & 0xFF;
            const uint32_t iwy = 256 - wy;

            const uint8_t* row0 = src + static_cast<std::size_t>(y0) * srcStride;
            const uint8_t* row1 = src + static_cast<std::size_t>(y1) * srcStride;
            uint8_t* dstRow = dst + static_cast<std::size_t>(y) * pitch;

            for (uint16_t x = 0; x < width; ++x) {
                const uint32_t o0 = x0Lut[x];
                const uint32_t o1 = x1Lut[x];
                const uint32_t wx = wxLut[x];
                const uint32_t iwx = 256 - wx;

                const uint32_t w00 = iwx * iwy;
                const uint32_t w10 = wx  * iwy;
                const uint32_t w01 = iwx * wy;
                const uint32_t w11 = wx  * wy;

                const uint8_t* p00 = row0 + o0;
                const uint8_t* p10 = row0 + o1;
                const uint8_t* p01 = row1 + o0;
                const uint8_t* p11 = row1 + o1;

                const uint8_t c0 = static_cast<uint8_t>((p00[0] * w00 + p10[0] * w10 + p01[0] * w01 + p11[0] * w11 + 32768U) >> 16);
                const uint8_t c1 = static_cast<uint8_t>((p00[1] * w00 + p10[1] * w10 + p01[1] * w01 + p11[1] * w11 + 32768U) >> 16);
                const uint8_t c2 = static_cast<uint8_t>((p00[2] * w00 + p10[2] * w10 + p01[2] * w01 + p11[2] * w11 + 32768U) >> 16);
                const uint8_t c3 = static_cast<uint8_t>((p00[3] * w00 + p10[3] * w10 + p01[3] * w01 + p11[3] * w11 + 32768U) >> 16);

                uint8_t* outPx = dstRow + static_cast<std::size_t>(x) * 4;
                if (swapRB) {
                    outPx[0] = c2;
                    outPx[1] = c1;
                    outPx[2] = c0;
                    outPx[3] = c3;
                } else {
                    outPx[0] = c0;
                    outPx[1] = c1;
                    outPx[2] = c2;
                    outPx[3] = c3;
                }
            }
        }
    }

    if (mipLevel == 0) {
        slot.dirty = false;
    }
}

bool ClearSlot(std::string_view slotId) {
    std::lock_guard<std::mutex> lock(g_texMutex);
    return g_slots.erase(std::string(slotId)) > 0;
}

void ClearAll() {
    std::lock_guard<std::mutex> lock(g_texMutex);
    g_slots.clear();
}

StoreStats GetStats() {
    StoreStats st;
    std::lock_guard<std::mutex> lock(g_texMutex);
    st.slotCount = g_slots.size();
    for (const auto& kv : g_slots) {
        st.totalBytes += kv.second.bgra.size();
    }
    st.lastFormat = g_lastFormat.load(std::memory_order_relaxed);
    return st;
}

} // namespace a3fr::tex
