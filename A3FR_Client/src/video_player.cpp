#include "a3fr/video_player.hpp"
#include "a3fr/http_client.hpp"
#include "a3fr/sandbox.hpp"
#include "a3fr/texture_store.hpp"

#include <windows.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfmediaengine.h>
#include <mfreadwrite.h>
#include <mferror.h>
#include <propvarutil.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <thread>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace a3fr::video {

namespace {

constexpr std::uint64_t kMaxVideoBytes = 2200ULL * 1024ULL * 1024ULL; // 2.15 GB max per MP4 (2h 1080p)
constexpr std::uint64_t kMaxCacheBytes = 5120ULL * 1024ULL * 1024ULL; // 5 GB LRU cache
constexpr std::size_t   kMaxCacheFiles = 10;
constexpr const char*   kCacheSubdir   = "video";

struct MediaEngineNotify final : public IMFMediaEngineNotify {
    std::atomic<ULONG> refCount{1};
    std::atomic<bool>  ended{false};
    std::atomic<bool>  metadataReady{false};

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IMFMediaEngineNotify)) {
            *ppv = static_cast<IMFMediaEngineNotify*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refCount; }
    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG r = --refCount;
        if (r == 0) delete this;
        return r;
    }
    HRESULT STDMETHODCALLTYPE EventNotify(DWORD event, DWORD_PTR /*p1*/, DWORD /*p2*/) override {
        if (event == MF_MEDIA_ENGINE_EVENT_ENDED) {
            ended.store(true, std::memory_order_release);
        } else if (event == MF_MEDIA_ENGINE_EVENT_LOADEDMETADATA ||
                   event == MF_MEDIA_ENGINE_EVENT_CANPLAY ||
                   event == MF_MEDIA_ENGINE_EVENT_CANPLAYTHROUGH) {
            metadataReady.store(true, std::memory_order_release);
        }
        return S_OK;
    }
};

struct State {
    mutable std::mutex mutex;
    std::thread        decodeThread;
    std::atomic<bool>  mfStarted{false};
    std::atomic<bool>  stopFlag{false};
    std::atomic<bool>  cancelDownload{false};
    std::atomic<bool>  playing{false};
    std::atomic<bool>  paused{false};
    std::atomic<bool>  loop{false};
    std::atomic<double> pendingSeekSec{-1.0};
    std::atomic<double> durationSec{0.0};
    std::atomic<double> positionSec{0.0};
    std::atomic<double> volume{0.85};
    std::atomic<uint64_t> framesDecoded{0};
    std::string         slotId;
    std::string         lastErr;
    ComPtr<IMFMediaEngine> audioEngine;
    MediaEngineNotify*  notify = nullptr;
};

State g_state;

bool EnsureMfStarted() {
    if (g_state.mfStarted.load(std::memory_order_acquire)) {
        return true;
    }
    if (SUCCEEDED(MFStartup(MF_VERSION))) {
        g_state.mfStarted.store(true, std::memory_order_release);
        return true;
    }
    return false;
}

std::string HashKeyHex(const std::wstring& host, const std::wstring& path) {
    uint64_t h = 14695981039346656037ULL;
    auto feed = [&h](const std::wstring& s) {
        for (wchar_t ch : s) {
            h ^= static_cast<uint64_t>(ch & 0xFF);
            h *= 1099511628211ULL;
            h ^= static_cast<uint64_t>((ch >> 8) & 0xFF);
            h *= 1099511628211ULL;
        }
    };
    feed(host);
    feed(L"|");
    feed(path);
    char buf[17] = {};
    std::snprintf(buf, sizeof(buf), "%016llx", static_cast<unsigned long long>(h));
    return std::string(buf);
}

// Verifies ISO BMFF / MP4 magic bytes ("ftyp" at offset 4).
bool HasMp4Magic(const std::filesystem::path& p) {
    std::ifstream in(p, std::ios::binary);
    if (!in) return false;
    char hdr[12] = {};
    in.read(hdr, 12);
    return in.gcount() == 12 && hdr[4] == 'f' && hdr[5] == 't' && hdr[6] == 'y' && hdr[7] == 'p';
}

bool IsMp4Path(const std::wstring& path) {
    std::wstring lower = path;
    std::transform(lower.begin(), lower.end(), lower.begin(),
                   [](wchar_t c) { return static_cast<wchar_t>(towlower(c)); });
    const auto q = lower.find(L'?');
    if (q != std::wstring::npos) lower = lower.substr(0, q);
    return lower.size() >= 4 && lower.compare(lower.size() - 4, 4, L".mp4") == 0;
}

void EnforceCacheQuota(const std::filesystem::path& dir) {
    struct Entry {
        std::filesystem::path path;
        std::uint64_t size;
        std::filesystem::file_time_type mtime;
    };
    std::error_code ec;
    std::vector<Entry> entries;
    std::uint64_t total = 0;
    for (const auto& it : std::filesystem::directory_iterator(dir, ec)) {
        if (!it.is_regular_file(ec)) continue;
        const auto sz = it.file_size(ec);
        const auto mt = it.last_write_time(ec);
        if (ec) { ec.clear(); continue; }
        total += sz;
        entries.push_back({it.path(), sz, mt});
    }
    if (total <= kMaxCacheBytes && entries.size() <= kMaxCacheFiles) return;
    std::sort(entries.begin(), entries.end(),
              [](const Entry& a, const Entry& b) { return a.mtime < b.mtime; });
    std::size_t rem = entries.size();
    for (const auto& e : entries) {
        if (total <= kMaxCacheBytes && rem <= kMaxCacheFiles) break;
        std::filesystem::remove(e.path, ec);
        if (!ec) {
            total = (total > e.size) ? (total - e.size) : 0;
            --rem;
        }
    }
}

void ShutdownAudioLocked() {
    if (g_state.audioEngine) {
        g_state.audioEngine->Pause();
        g_state.audioEngine->Shutdown();
        g_state.audioEngine.Reset();
    }
    if (g_state.notify) {
        g_state.notify->Release();
        g_state.notify = nullptr;
    }
}

void StopInternal() {
    g_state.stopFlag.store(true, std::memory_order_release);
    g_state.cancelDownload.store(true, std::memory_order_release);

    if (g_state.decodeThread.joinable()) {
        g_state.decodeThread.join();
    }

    std::lock_guard<std::mutex> lock(g_state.mutex);
    ShutdownAudioLocked();
    if (!g_state.slotId.empty()) {
        tex::ClearSlot(g_state.slotId);
        g_state.slotId.clear();
    }
    g_state.playing.store(false, std::memory_order_release);
    g_state.paused.store(false, std::memory_order_release);
    g_state.positionSec.store(0.0, std::memory_order_release);
    g_state.durationSec.store(0.0, std::memory_order_release);
    g_state.framesDecoded.store(0, std::memory_order_release);
}

void SetLastErr(const char* err) {
    std::lock_guard<std::mutex> lock(g_state.mutex);
    g_state.lastErr = err ? err : "";
}

void DecodeLoop(
    std::filesystem::path filePath,
    std::string slotId,
    uint32_t width,
    uint32_t height,
    double initialStartSec) {
    const HRESULT hrCom = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool comInit = (hrCom == S_OK || hrCom == S_FALSE);

    auto cleanup = [&]() {
        if (comInit) CoUninitialize();
    };

    if (!EnsureMfStarted()) {
        SetLastErr("mf_startup_failed");
        cleanup();
        return;
    }

    ComPtr<IMFAttributes> attrs;
    if (FAILED(MFCreateAttributes(&attrs, 2))) {
        SetLastErr("mf_attrs_failed");
        cleanup();
        return;
    }
    attrs->SetUINT32(MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING, TRUE);

    ComPtr<IMFSourceReader> reader;
    if (FAILED(MFCreateSourceReaderFromURL(filePath.wstring().c_str(), attrs.Get(), &reader))) {
        SetLastErr("source_reader_failed");
        cleanup();
        return;
    }

    reader->SetStreamSelection(static_cast<DWORD>(MF_SOURCE_READER_ALL_STREAMS), FALSE);
    reader->SetStreamSelection(static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM), TRUE);

    ComPtr<IMFMediaType> outType;
    if (FAILED(MFCreateMediaType(&outType)) ||
        FAILED(outType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video)) ||
        FAILED(outType->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32)) ||
        FAILED(reader->SetCurrentMediaType(static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM), nullptr, outType.Get()))) {
        SetLastErr("set_rgb32_failed");
        cleanup();
        return;
    }

    ComPtr<IMFMediaType> actualType;
    LONG defaultStride = static_cast<LONG>(width * 4);
    if (SUCCEEDED(reader->GetCurrentMediaType(static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM), &actualType))) {
        UINT32 aw = 0, ah = 0;
        if (SUCCEEDED(MFGetAttributeSize(actualType.Get(), MF_MT_FRAME_SIZE, &aw, &ah)) && aw > 0 && ah > 0) {
            width = aw;
            height = ah;
        }
        UINT32 strideAttr = 0;
        if (SUCCEEDED(actualType->GetUINT32(MF_MT_DEFAULT_STRIDE, &strideAttr))) {
            defaultStride = static_cast<LONG>(strideAttr);
        } else {
            LONG calcStride = 0;
            if (SUCCEEDED(MFGetStrideForBitmapInfoHeader(MFVideoFormat_RGB32.Data1, width, &calcStride)) && calcStride != 0) {
                defaultStride = calcStride;
            } else {
                defaultStride = static_cast<LONG>(width * 4);
            }
        }
    }

    auto seekReader = [&](double sec) {
        reader->Flush(static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM));
        PROPVARIANT var;
        PropVariantInit(&var);
        var.vt = VT_I8;
        var.hVal.QuadPart = static_cast<LONGLONG>((std::max)(0.0, sec) * 10000000.0);
        reader->SetCurrentPosition(GUID_NULL, var);
        PropVariantClear(&var);
    };

    if (initialStartSec > 0.05) {
        seekReader(initialStartSec);
    }

    auto wallRef = std::chrono::steady_clock::now();
    double clockOffsetSec = (std::max)(0.0, initialStartSec);
    auto seekGraceUntil = wallRef + std::chrono::milliseconds(900);
    bool audioResyncedAfterSeek = (initialStartSec <= 0.05);

    auto getMasterClockSec = [&]() -> double {
        const auto now = std::chrono::steady_clock::now();
        const double wallSec = clockOffsetSec + std::chrono::duration<double>(now - wallRef).count();
        if (now < seekGraceUntil) {
            return wallSec;
        }
        std::lock_guard<std::mutex> lock(g_state.mutex);
        if (g_state.audioEngine && !g_state.audioEngine->IsSeeking()) {
            const double t = g_state.audioEngine->GetCurrentTime();
            if (std::isfinite(t) && t > 0.0) {
                if (std::abs(t - wallSec) < 2.5) {
                    return t;
                }
                if (!audioResyncedAfterSeek) {
                    audioResyncedAfterSeek = true;
                    g_state.audioEngine->SetCurrentTime(wallSec);
                    if (!g_state.paused.load(std::memory_order_acquire)) {
                        g_state.audioEngine->Play();
                    }
                    seekGraceUntil = now + std::chrono::milliseconds(700);
                    return wallSec;
                }
            }
        }
        return wallSec;
    };

    int consecutiveErrors = 0;
    int consecutiveDrops  = 0;
    double lastAudioClock = -1.0;
    auto lastAudioMoveAt  = std::chrono::steady_clock::now();
    auto lastFramePushAt  = std::chrono::steady_clock::now();

    while (!g_state.stopFlag.load(std::memory_order_acquire)) {
        const double reqSeek = g_state.pendingSeekSec.exchange(-1.0, std::memory_order_acq_rel);
        if (reqSeek >= 0.0) {
            const double dur = g_state.durationSec.load(std::memory_order_acquire);
            const double safeSec = (dur > 1.5) ? std::clamp(reqSeek, 0.0, dur - 1.5) : (std::max)(0.0, reqSeek);
            seekReader(safeSec);
            {
                std::lock_guard<std::mutex> lock(g_state.mutex);
                if (g_state.audioEngine) {
                    g_state.audioEngine->SetCurrentTime(safeSec);
                    if (!g_state.paused.load(std::memory_order_acquire)) {
                        g_state.audioEngine->Play();
                    }
                }
            }
            const auto seekNow = std::chrono::steady_clock::now();
            clockOffsetSec = safeSec;
            wallRef = seekNow;
            seekGraceUntil = seekNow + std::chrono::milliseconds(900);
            audioResyncedAfterSeek = false;
            lastAudioClock = safeSec;
            lastAudioMoveAt = seekNow;
            g_state.positionSec.store(safeSec, std::memory_order_release);
            consecutiveErrors = 0;
            consecutiveDrops  = 0;
        }

        if (g_state.paused.load(std::memory_order_acquire)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
            wallRef = std::chrono::steady_clock::now();
            lastAudioMoveAt = wallRef;
            clockOffsetSec = g_state.positionSec.load(std::memory_order_acquire);
            continue;
        }

        DWORD streamIdx = 0;
        DWORD flags = 0;
        LONGLONG ts100ns = 0;
        ComPtr<IMFSample> sample;

        const HRESULT hr = reader->ReadSample(
            static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM),
            0, &streamIdx, &flags, &ts100ns, &sample);

        if (FAILED(hr)) {
            if (++consecutiveErrors <= 5 && !g_state.stopFlag.load(std::memory_order_acquire)) {
                std::this_thread::sleep_for(std::chrono::milliseconds(15));
                continue;
            }
            break;
        }
        consecutiveErrors = 0;

        if (flags & MF_SOURCE_READERF_ENDOFSTREAM) {
            if (g_state.loop.load(std::memory_order_acquire) && !g_state.stopFlag.load(std::memory_order_acquire)) {
                seekReader(0.0);
                clockOffsetSec = 0.0;
                wallRef = std::chrono::steady_clock::now();
                {
                    std::lock_guard<std::mutex> lock(g_state.mutex);
                    if (g_state.audioEngine) {
                        g_state.audioEngine->SetCurrentTime(0.0);
                        g_state.audioEngine->Play();
                    }
                }
                continue;
            }
            break;
        }

        if (!sample || (flags & MF_SOURCE_READERF_STREAMTICK)) {
            continue;
        }

        const uint64_t frameNum = g_state.framesDecoded.load(std::memory_order_acquire);
        const double ptsSec = static_cast<double>(ts100ns) / 10000000.0;
        const double masterSec = getMasterClockSec();
        g_state.positionSec.store(masterSec, std::memory_order_release);

        // Detect stalled audio clock and nudge IMFMediaEngine back to Play().
        const auto nowTp = std::chrono::steady_clock::now();
        if (std::abs(masterSec - lastAudioClock) > 0.005) {
            lastAudioClock = masterSec;
            lastAudioMoveAt = nowTp;
        } else if (std::chrono::duration_cast<std::chrono::milliseconds>(nowTp - lastAudioMoveAt).count() > 1200) {
            {
                std::lock_guard<std::mutex> lock(g_state.mutex);
                if (g_state.audioEngine && !g_state.paused.load(std::memory_order_acquire)) {
                    g_state.audioEngine->Play();
                }
            }
            lastAudioMoveAt = nowTp;
        }

        // If decoding fell far behind (> 1.5s), jump directly to masterSec keyframe instead of dropping forever.
        if (frameNum > 0 && (masterSec - ptsSec) > 1.5) {
            seekReader(masterSec);
            consecutiveDrops = 0;
            continue;
        }

        // Never drop more than 4 consecutive frames or go > 250ms without pushing a frame (prevents freeze spiral).
        const auto sinceLastPushMs = std::chrono::duration_cast<std::chrono::milliseconds>(nowTp - lastFramePushAt).count();
        if (frameNum > 0 && ptsSec < masterSec - 0.15 && consecutiveDrops < 4 && sinceLastPushMs < 250) {
            ++consecutiveDrops;
            continue;
        }
        consecutiveDrops = 0;

        // Pace frame presentation against master clock with a strict 1.5s wall-clock cap so a stalled clock can never deadlock DecodeLoop.
        const auto waitStart = std::chrono::steady_clock::now();
        while (frameNum > 0 &&
               !g_state.stopFlag.load(std::memory_order_acquire) &&
               !g_state.paused.load(std::memory_order_acquire) &&
               g_state.pendingSeekSec.load(std::memory_order_acquire) < 0.0) {
            const double nowSec = getMasterClockSec();
            const double diff = ptsSec - nowSec;
            if (diff <= 0.004) {
                break;
            }
            if (std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - waitStart).count() >= 1500) {
                break;
            }
            const int sleepMs = (std::min)(25, (std::max)(1, static_cast<int>(diff * 1000.0)));
            std::this_thread::sleep_for(std::chrono::milliseconds(sleepMs));
        }

        if (g_state.stopFlag.load(std::memory_order_acquire)) {
            break;
        }

        ComPtr<IMFMediaBuffer> buf;
        if (FAILED(sample->ConvertToContiguousBuffer(&buf)) || !buf) {
            continue;
        }

        // Prefer IMF2DBuffer::Lock2D for exact scanline0 + signed pitch.
        ComPtr<IMF2DBuffer> buf2d;
        BYTE* rawPtr = nullptr;
        LONG  rowPitch = 0;
        bool  locked2d = false;
        DWORD curLen = 0;

        if (SUCCEEDED(buf.As(&buf2d)) && buf2d && SUCCEEDED(buf2d->Lock2D(&rawPtr, &rowPitch)) && rawPtr) {
            locked2d = true;
        } else {
            DWORD maxLen = 0;
            if (SUCCEEDED(buf->Lock(&rawPtr, &maxLen, &curLen)) && rawPtr) {
                rowPitch = defaultStride;
            }
        }

        if (rawPtr) {
            const LONG absPitch = (rowPitch < 0) ? -rowPitch : rowPitch;
            const bool canRead = locked2d || (curLen >= static_cast<DWORD>(absPitch) * height);
            if (canRead && absPitch >= static_cast<LONG>(width * 4)) {
                std::vector<uint8_t> rgba(static_cast<std::size_t>(width) * height * 4);
                for (uint32_t y = 0; y < height; ++y) {
                    const uint8_t* sRow = nullptr;
                    if (locked2d) {
                        sRow = rawPtr + static_cast<std::ptrdiff_t>(y) * rowPitch;
                    } else {
                        const uint32_t srcY = (rowPitch < 0) ? (height - 1 - y) : y;
                        sRow = rawPtr + static_cast<std::size_t>(srcY) * absPitch;
                    }
                    uint8_t* dRow = rgba.data() + static_cast<std::size_t>(y) * width * 4;
                    for (uint32_t x = 0; x < width; ++x) {
                        // MFVideoFormat_RGB32 is BGRX -> convert to RGBA8888 for Arma 3 2.22.
                        dRow[x * 4 + 0] = sRow[x * 4 + 2];
                        dRow[x * 4 + 1] = sRow[x * 4 + 1];
                        dRow[x * 4 + 2] = sRow[x * 4 + 0];
                        dRow[x * 4 + 3] = 255;
                    }
                }
                tex::SetSlotRawRgba(slotId, width, height, std::move(rgba));
                g_state.framesDecoded.fetch_add(1, std::memory_order_release);
                lastFramePushAt = std::chrono::steady_clock::now();
            }

            if (locked2d) {
                buf2d->Unlock2D();
            } else {
                buf->Unlock();
            }
        }
    }

    g_state.playing.store(false, std::memory_order_release);
    cleanup();
}

} // namespace

VideoPlayer& VideoPlayer::Instance() {
    static VideoPlayer instance;
    return instance;
}

VideoPlayer::~VideoPlayer() {
    Shutdown();
}

PlayResult VideoPlayer::PlayUrl(
    std::string_view slotId,
    std::string_view url,
    double startSec,
    double volume,
    bool loop,
    const ProgressCallback& onProgress) {
    PlayResult res;

    StopInternal();
    g_state.stopFlag.store(false, std::memory_order_release);
    g_state.cancelDownload.store(false, std::memory_order_release);
    SetLastErr("");

    if (slotId.empty() || slotId.size() > 64) {
        res.errorCode = "invalid_slot_id";
        return res;
    }

    const auto validated = sandbox::ValidateHttpsUrl(url);
    if (!validated) {
        res.errorCode = "blocked_url";
        return res;
    }
    if (!IsMp4Path(validated->path)) {
        res.errorCode = "unsupported_format";
        return res;
    }

    const auto cacheDir = sandbox::GetCacheDir(kCacheSubdir);
    if (!cacheDir) {
        res.errorCode = "cache_dir_failed";
        return res;
    }

    const std::string key = HashKeyHex(validated->host, validated->path);
    const auto destPath = sandbox::ResolveCacheFile(kCacheSubdir, key + ".mp4");
    if (!destPath) {
        res.errorCode = "cache_path_failed";
        return res;
    }

    bool haveFile = false;
    {
        std::error_code ec;
        if (std::filesystem::is_regular_file(*destPath, ec) && !ec && HasMp4Magic(*destPath)) {
            std::filesystem::last_write_time(*destPath, std::filesystem::file_time_type::clock::now(), ec);
            haveFile = true;
            if (onProgress) onProgress(100, 1, 1);
        }
    }

    if (!haveFile) {
        const std::filesystem::path dlTmp = destPath->wstring() + L".part";
        int lastPct = -1;
        auto lastEmit = std::chrono::steady_clock::now();

        const auto dl = http::DownloadHttpsToFile(
            validated->host,
            validated->path,
            dlTmp,
            kMaxVideoBytes,
            g_state.cancelDownload,
            [&](std::uint64_t done, std::uint64_t total) {
                if (!onProgress) return;
                const int pct = (total > 0) ? static_cast<int>((std::min<std::uint64_t>(100, (done * 100) / total))) : 0;
                const auto now = std::chrono::steady_clock::now();
                const bool due = std::chrono::duration_cast<std::chrono::milliseconds>(now - lastEmit).count() >= 400;
                if (pct >= lastPct + 5 || due) {
                    lastPct = pct;
                    lastEmit = now;
                    onProgress(pct, done, total);
                }
            });

        if (!dl.ok) {
            res.errorCode = dl.errorCode.empty() ? "download_failed" : dl.errorCode;
            return res;
        }
        if (!HasMp4Magic(dlTmp)) {
            std::error_code ec;
            std::filesystem::remove(dlTmp, ec);
            res.errorCode = "invalid_mp4_media";
            return res;
        }
        std::error_code ec;
        std::filesystem::rename(dlTmp, *destPath, ec);
        if (ec) {
            std::filesystem::remove(dlTmp, ec);
            res.errorCode = "cache_commit_failed";
            return res;
        }
        EnforceCacheQuota(*cacheDir);
        if (onProgress) onProgress(100, dl.bytesDownloaded, dl.totalBytes > 0 ? dl.totalBytes : dl.bytesDownloaded);
    }

    const HRESULT hrCom = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool comInit = (hrCom == S_OK || hrCom == S_FALSE);

    uint32_t vidW = 1280, vidH = 720;
    double durSec = 0.0;

    if (EnsureMfStarted()) {
        ComPtr<IMFSourceReader> probe;
        if (SUCCEEDED(MFCreateSourceReaderFromURL(destPath->wstring().c_str(), nullptr, &probe))) {
            ComPtr<IMFMediaType> natType;
            if (SUCCEEDED(probe->GetNativeMediaType(static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM), 0, &natType))) {
                UINT32 w = 0, h = 0;
                if (SUCCEEDED(MFGetAttributeSize(natType.Get(), MF_MT_FRAME_SIZE, &w, &h)) && w > 0 && h > 0) {
                    vidW = w;
                    vidH = h;
                }
            }
            PROPVARIANT var;
            PropVariantInit(&var);
            if (SUCCEEDED(probe->GetPresentationAttribute(
                    static_cast<DWORD>(MF_SOURCE_READER_MEDIASOURCE), MF_PD_DURATION, &var))) {
                if (var.vt == VT_UI8) {
                    durSec = static_cast<double>(var.uhVal.QuadPart) / 10000000.0;
                } else if (var.vt == VT_I8) {
                    durSec = static_cast<double>(var.hVal.QuadPart) / 10000000.0;
                }
            }
            PropVariantClear(&var);
        }

        // Start synchronized audio playback via IMFMediaEngine (audio-only mode).
        ComPtr<IMFMediaEngineClassFactory> factory;
        ComPtr<IMFAttributes> attrs;
        if (SUCCEEDED(CoCreateInstance(CLSID_MFMediaEngineClassFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory))) &&
            SUCCEEDED(MFCreateAttributes(&attrs, 2))) {
            auto* notify = new MediaEngineNotify();
            attrs->SetUnknown(MF_MEDIA_ENGINE_CALLBACK, notify);

            ComPtr<IMFMediaEngine> engine;
            if (SUCCEEDED(factory->CreateInstance(MF_MEDIA_ENGINE_AUDIOONLY, attrs.Get(), &engine))) {
                const double safeStart = (durSec > 1.5) ? std::clamp(startSec, 0.0, durSec - 1.5) : (std::max)(0.0, startSec);
                const double clampedVol = std::clamp(volume, 0.0, 1.0);
                engine->SetVolume(clampedVol);
                engine->SetLoop(loop ? TRUE : FALSE);
                engine->SetAutoPlay(FALSE);

                BSTR bstrSrc = SysAllocString(destPath->wstring().c_str());
                if (bstrSrc) {
                    engine->SetSource(bstrSrc);
                    SysFreeString(bstrSrc);
                }

                // Wait for IMFMediaEngine metadata before SetCurrentTime() so latecomer seeks are never ignored.
                if (safeStart > 0.05) {
                    for (int w = 0; w < 200; ++w) {
                        if (notify->metadataReady.load(std::memory_order_acquire) ||
                            g_state.stopFlag.load(std::memory_order_acquire)) {
                            break;
                        }
                        std::this_thread::sleep_for(std::chrono::milliseconds(10));
                    }
                    engine->SetCurrentTime(safeStart);
                }
                engine->Play();

                std::lock_guard<std::mutex> lock(g_state.mutex);
                ShutdownAudioLocked();
                g_state.audioEngine = engine;
                g_state.notify = notify;
            } else {
                notify->Release();
            }
        }
    }

    if (comInit) CoUninitialize();

    const double clampedStart = (durSec > 1.5) ? std::clamp(startSec, 0.0, durSec - 1.5) : (std::max)(0.0, startSec);
    {
        std::lock_guard<std::mutex> lock(g_state.mutex);
        g_state.slotId = std::string(slotId);
    }
    g_state.volume.store(std::clamp(volume, 0.0, 1.0), std::memory_order_release);
    g_state.loop.store(loop, std::memory_order_release);
    g_state.durationSec.store(durSec, std::memory_order_release);
    g_state.positionSec.store(clampedStart, std::memory_order_release);
    g_state.paused.store(false, std::memory_order_release);
    g_state.playing.store(true, std::memory_order_release);
    g_state.pendingSeekSec.store(-1.0, std::memory_order_release);
    g_state.framesDecoded.store(0, std::memory_order_release);

    g_state.decodeThread = std::thread(DecodeLoop, *destPath, std::string(slotId), vidW, vidH, clampedStart);

    res.ok = true;
    res.width = vidW;
    res.height = vidH;
    res.durationSec = durSec;
    return res;
}

bool VideoPlayer::Pause() {
    if (!g_state.playing.load(std::memory_order_acquire)) return false;
    g_state.paused.store(true, std::memory_order_release);
    std::lock_guard<std::mutex> lock(g_state.mutex);
    if (g_state.audioEngine) {
        g_state.audioEngine->Pause();
    }
    return true;
}

bool VideoPlayer::Resume() {
    if (!g_state.playing.load(std::memory_order_acquire)) return false;
    g_state.paused.store(false, std::memory_order_release);
    std::lock_guard<std::mutex> lock(g_state.mutex);
    if (g_state.audioEngine) {
        g_state.audioEngine->Play();
    }
    return true;
}

bool VideoPlayer::Seek(double seconds) {
    if (!g_state.playing.load(std::memory_order_acquire)) return false;
    const double dur = g_state.durationSec.load(std::memory_order_acquire);
    const double clamped = (dur > 1.5) ? std::clamp(seconds, 0.0, dur - 1.5) : (std::max)(0.0, seconds);
    // Coalesce rapid seeks inside DecodeLoop so audioEngine & sourceReader stay locked together.
    g_state.pendingSeekSec.store(clamped, std::memory_order_release);
    return true;
}

bool VideoPlayer::SetVolume(double volume) {
    const double clamped = std::clamp(volume, 0.0, 1.0);
    g_state.volume.store(clamped, std::memory_order_release);
    std::lock_guard<std::mutex> lock(g_state.mutex);
    if (g_state.audioEngine) {
        g_state.audioEngine->SetVolume(clamped);
    }
    return true;
}

void VideoPlayer::Stop() {
    StopInternal();
}

void VideoPlayer::Shutdown() {
    StopInternal();
    if (g_state.mfStarted.exchange(false, std::memory_order_acq_rel)) {
        MFShutdown();
    }
}

VideoStatus VideoPlayer::GetStatus() const {
    VideoStatus st;
    st.playing       = g_state.playing.load(std::memory_order_acquire);
    st.paused        = g_state.paused.load(std::memory_order_acquire);
    st.positionSec   = g_state.positionSec.load(std::memory_order_acquire);
    st.durationSec   = g_state.durationSec.load(std::memory_order_acquire);
    st.volumePct     = static_cast<int>(std::round(g_state.volume.load(std::memory_order_acquire) * 100.0));
    st.framesDecoded = g_state.framesDecoded.load(std::memory_order_acquire);
    std::lock_guard<std::mutex> lock(g_state.mutex);
    st.slotId  = g_state.slotId;
    st.lastErr = g_state.lastErr;
    return st;
}

} // namespace a3fr::video
