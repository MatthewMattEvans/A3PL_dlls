#include "a3fr/audio_mixer.hpp"
#include "a3fr/http_client.hpp"
#include "a3fr/sandbox.hpp"

#include <windows.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfmediaengine.h>
#include <mferror.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <thread>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace a3fr::audio {

namespace {

constexpr const wchar_t* kAllowedHost   = L"fishersreborn.fr";
constexpr std::size_t    kMaxChannels   = 6;
constexpr std::uint64_t  kMaxTrackBytes = 90ULL * 1024ULL * 1024ULL;  // 90 MB max per track
constexpr std::uint64_t  kMaxCacheBytes = 512ULL * 1024ULL * 1024ULL; // 512 MB audio LRU cache
constexpr std::size_t    kMaxCacheFiles = 40;
constexpr const char*    kCacheSubdir   = "audio";

struct AudioNotify final : public IMFMediaEngineNotify {
    std::atomic<ULONG> refCount{1};
    std::atomic<bool>  ended{false};
    std::atomic<bool>  metadataReady{false};
    std::atomic<bool>  errorFlag{false};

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
        } else if (event == MF_MEDIA_ENGINE_EVENT_ERROR) {
            errorFlag.store(true, std::memory_order_release);
        }
        return S_OK;
    }
};

struct ChannelEntry {
    ComPtr<IMFMediaEngine> engine;
    AudioNotify*           notify = nullptr;
    double                 volume = 0.85;
    double                 durationSec = 0.0;
    bool                   paused = false;
    bool                   loop = false;
    std::uint64_t          seq = 0;
};

struct MixerState {
    std::mutex                      mutex;
    std::map<std::string, ChannelEntry> channels;
    std::uint64_t                   seqCounter = 0;
    std::atomic<bool>               mfStarted{false};
};

MixerState g_mixer;

bool IsValidSlotId(std::string_view slot) {
    if (slot.empty() || slot.size() > 64) return false;
    for (const char c : slot) {
        const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                        (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.';
        if (!ok) return false;
    }
    return true;
}

const char* DetectAudioExt(const std::wstring& path) {
    const std::size_t q = path.find(L'?');
    const std::wstring clean = (q == std::wstring::npos) ? path : path.substr(0, q);
    if (clean.size() >= 4) {
        std::wstring tail = clean.substr(clean.size() - 4);
        for (auto& ch : tail) ch = static_cast<wchar_t>(::towlower(ch));
        if (tail == L".m4a") return ".m4a";
        if (tail == L".mp3") return ".mp3";
        if (tail == L".ogg") return ".ogg";
    }
    return nullptr;
}

std::string HashKeyHex(const std::wstring& host, const std::wstring& path) {
    const std::wstring clean = host + L"|" + path;
    std::uint64_t h1 = 14695981039346656037ULL;
    std::uint64_t h2 = 1099511628211ULL;
    for (wchar_t c : clean) {
        h1 ^= static_cast<std::uint64_t>(c);
        h1 *= 1099511628211ULL;
        h2 = (h2 * 1315423911ULL) ^ static_cast<std::uint64_t>(c + 0x9e37);
    }
    char hex[33];
    std::snprintf(hex, sizeof(hex), "%016llx%016llx",
                  static_cast<unsigned long long>(h1),
                  static_cast<unsigned long long>(h2));
    return std::string(hex);
}

bool HasValidAudioHeader(const std::filesystem::path& filePath, const char* ext) {
    std::ifstream ifs(filePath, std::ios::binary);
    if (!ifs) return false;
    unsigned char hdr[16] = {};
    ifs.read(reinterpret_cast<char*>(hdr), sizeof(hdr));
    const std::streamsize n = ifs.gcount();
    if (n < 8) return false;

    if (std::strcmp(ext, ".m4a") == 0) {
        return n >= 8 && std::memcmp(hdr + 4, "ftyp", 4) == 0;
    }
    if (std::strcmp(ext, ".ogg") == 0) {
        return std::memcmp(hdr, "OggS", 4) == 0;
    }
    if (std::strcmp(ext, ".mp3") == 0) {
        if (std::memcmp(hdr, "ID3", 3) == 0) return true;
        return hdr[0] == 0xFF && (hdr[1] & 0xE0) == 0xE0;
    }
    return false;
}

void EnforceAudioCacheQuota(const std::filesystem::path& cacheDir) {
    struct Entry {
        std::filesystem::path p;
        std::uint64_t         sz;
        std::filesystem::file_time_type t;
    };
    std::vector<Entry> items;
    std::uint64_t total = 0;
    std::error_code ec;
    for (const auto& de : std::filesystem::directory_iterator(cacheDir, ec)) {
        if (ec || !de.is_regular_file(ec)) continue;
        const auto ext = de.path().extension().wstring();
        if (ext != L".m4a" && ext != L".mp3" && ext != L".ogg") continue;
        const auto sz = de.file_size(ec);
        const auto tm = de.last_write_time(ec);
        total += sz;
        items.push_back({de.path(), sz, tm});
    }
    std::sort(items.begin(), items.end(), [](const Entry& a, const Entry& b) {
        return a.t < b.t;
    });
    std::size_t idx = 0;
    while (idx < items.size() && (items.size() - idx > kMaxCacheFiles || total > kMaxCacheBytes)) {
        std::filesystem::remove(items[idx].p, ec);
        total = (total > items[idx].sz) ? (total - items[idx].sz) : 0;
        ++idx;
    }
}

void ReleaseChannel(ChannelEntry& ch) {
    if (ch.engine) {
        ch.engine->Pause();
        ch.engine->Shutdown();
        ch.engine.Reset();
    }
    if (ch.notify) {
        ch.notify->Release();
        ch.notify = nullptr;
    }
}

bool EnsureMfStarted() {
    if (g_mixer.mfStarted.load(std::memory_order_acquire)) {
        return true;
    }
    if (SUCCEEDED(MFStartup(MF_VERSION))) {
        g_mixer.mfStarted.store(true, std::memory_order_release);
        return true;
    }
    return false;
}

} // namespace

PrepareResult PrepareAudio(std::string_view rawUrl, const StatusCallback& onStatus) {
    PrepareResult out;
    if (rawUrl.empty() || rawUrl.size() > 512) {
        out.errorCode = "invalid_url";
        return out;
    }

    auto parseReady = [](const std::string& body, std::string& outPayload) -> bool {
        if (body.rfind("READY|", 0) != 0) return false;
        outPayload = body.substr(6);
        return !outPayload.empty();
    };

    const auto resp = http::PostHttpsForm(
        kAllowedHost,
        L"/api/client-dll/audio/prepare",
        {{"url", std::string(rawUrl)}},
        4096);

    const std::string body(resp.body.begin(), resp.body.end());
    if (!resp.ok) {
        if (body.rfind("ERR|", 0) == 0) {
            out.errorCode = body.substr(4);
        } else {
            out.errorCode = resp.errorCode.empty() ? "prepare_failed" : resp.errorCode;
        }
        return out;
    }

    if (parseReady(body, out.payload)) {
        out.ok = true;
        return out;
    }

    if (body.rfind("CONVERTING|", 0) != 0) {
        out.errorCode = (body.rfind("ERR|", 0) == 0) ? body.substr(4) : "bad_server_response";
        return out;
    }

    const std::string ytId = body.substr(11);
    if (ytId.size() != 11) {
        out.errorCode = "bad_video_id";
        return out;
    }
    const std::wstring statusPath = L"/api/client-dll/audio/status/" + std::wstring(ytId.begin(), ytId.end());

    if (onStatus) {
        onStatus("converting");
    }

    for (int i = 0; i < 60; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1500));
        const auto st = http::GetHttps(kAllowedHost, statusPath, 4096);
        const std::string stBody(st.body.begin(), st.body.end());
        if (st.ok && parseReady(stBody, out.payload)) {
            out.ok = true;
            return out;
        }
        if (stBody.rfind("ERR|", 0) == 0) {
            out.errorCode = stBody.substr(4);
            return out;
        }
    }

    out.errorCode = "conversion_timeout";
    return out;
}

PrepareResult FetchAudioLibraryJson() {
    PrepareResult out;
    const auto res = http::GetHttps(kAllowedHost, L"/api/client-dll/audio/list", 131072);
    if (!res.ok) {
        out.errorCode = res.errorCode.empty() ? "list_failed" : res.errorCode;
        return out;
    }
    out.ok = true;
    out.payload.assign(res.body.begin(), res.body.end());
    return out;
}

AudioMixer& AudioMixer::Instance() {
    static AudioMixer instance;
    return instance;
}

AudioMixer::~AudioMixer() {
    Shutdown();
}

PlayResult AudioMixer::Play(
    std::string_view slotId,
    std::string_view url,
    double startSec,
    double volume,
    bool loop) {
    PlayResult res;
    if (!IsValidSlotId(slotId)) {
        res.errorCode = "invalid_slot_id";
        return res;
    }

    const auto validated = sandbox::ValidateHttpsUrl(url);
    if (!validated) {
        res.errorCode = "blocked_url";
        return res;
    }
    const char* ext = DetectAudioExt(validated->path);
    if (!ext) {
        res.errorCode = "unsupported_format";
        return res;
    }

    const auto cacheDir = sandbox::GetCacheDir(kCacheSubdir);
    if (!cacheDir) {
        res.errorCode = "cache_dir_failed";
        return res;
    }

    const std::string key = HashKeyHex(validated->host, validated->path);
    const auto destPath = sandbox::ResolveCacheFile(kCacheSubdir, key + ext);
    if (!destPath) {
        res.errorCode = "cache_path_failed";
        return res;
    }

    bool haveFile = false;
    {
        std::error_code ec;
        if (std::filesystem::is_regular_file(*destPath, ec) && !ec && HasValidAudioHeader(*destPath, ext)) {
            std::filesystem::last_write_time(*destPath, std::filesystem::file_time_type::clock::now(), ec);
            haveFile = true;
        }
    }

    if (!haveFile) {
        const std::filesystem::path dlTmp = destPath->wstring() + L".part";
        std::atomic<bool> neverCancel{false};
        const auto dl = http::DownloadHttpsToFile(
            validated->host,
            validated->path,
            dlTmp,
            kMaxTrackBytes,
            neverCancel,
            nullptr);
        if (!dl.ok) {
            res.errorCode = dl.errorCode.empty() ? "download_failed" : dl.errorCode;
            return res;
        }
        if (!HasValidAudioHeader(dlTmp, ext)) {
            std::error_code ec;
            std::filesystem::remove(dlTmp, ec);
            res.errorCode = "invalid_audio_media";
            return res;
        }
        std::error_code ec;
        std::filesystem::rename(dlTmp, *destPath, ec);
        if (ec) {
            std::filesystem::remove(dlTmp, ec);
            res.errorCode = "cache_commit_failed";
            return res;
        }
        EnforceAudioCacheQuota(*cacheDir);
    }

    const HRESULT hrCom = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool comInit = (hrCom == S_OK || hrCom == S_FALSE);

    if (!EnsureMfStarted()) {
        if (comInit) CoUninitialize();
        res.errorCode = "mf_init_failed";
        return res;
    }

    ComPtr<IMFMediaEngineClassFactory> factory;
    ComPtr<IMFAttributes> attrs;
    if (FAILED(CoCreateInstance(CLSID_MFMediaEngineClassFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory))) ||
        FAILED(MFCreateAttributes(&attrs, 2))) {
        if (comInit) CoUninitialize();
        res.errorCode = "mf_factory_failed";
        return res;
    }

    auto* notify = new AudioNotify();
    attrs->SetUnknown(MF_MEDIA_ENGINE_CALLBACK, notify);

    ComPtr<IMFMediaEngine> engine;
    if (FAILED(factory->CreateInstance(MF_MEDIA_ENGINE_AUDIOONLY, attrs.Get(), &engine))) {
        notify->Release();
        if (comInit) CoUninitialize();
        res.errorCode = "mf_engine_failed";
        return res;
    }

    const double clampedVol = std::clamp(volume, 0.0, 1.0);
    engine->SetVolume(clampedVol);
    engine->SetLoop(loop ? TRUE : FALSE);
    engine->SetAutoPlay(FALSE);

    BSTR bstrSrc = SysAllocString(destPath->wstring().c_str());
    if (bstrSrc) {
        engine->SetSource(bstrSrc);
        SysFreeString(bstrSrc);
    }

    for (int w = 0; w < 200; ++w) {
        if (notify->metadataReady.load(std::memory_order_acquire) ||
            notify->errorFlag.load(std::memory_order_acquire)) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }

    if (notify->errorFlag.load(std::memory_order_acquire)) {
        engine->Shutdown();
        engine.Reset();
        notify->Release();
        if (comInit) CoUninitialize();
        res.errorCode = "audio_decode_failed";
        return res;
    }

    double dur = engine->GetDuration();
    if (!std::isfinite(dur) || dur < 0.0) dur = 0.0;
    const double safeStart = (dur > 1.0) ? std::clamp(startSec, 0.0, dur - 1.0) : (std::max)(0.0, startSec);
    if (safeStart > 0.05) {
        engine->SetCurrentTime(safeStart);
    }
    engine->Play();

    if (comInit) CoUninitialize();

    // Commit channel and evict LRU if above kMaxChannels.
    std::vector<ChannelEntry> toRelease;
    {
        std::lock_guard<std::mutex> lock(g_mixer.mutex);
        const std::string keySlot(slotId);
        auto it = g_mixer.channels.find(keySlot);
        if (it != g_mixer.channels.end()) {
            toRelease.push_back(std::move(it->second));
            g_mixer.channels.erase(it);
        }
        while (g_mixer.channels.size() >= kMaxChannels) {
            auto oldestIt = g_mixer.channels.begin();
            for (auto cIt = g_mixer.channels.begin(); cIt != g_mixer.channels.end(); ++cIt) {
                if (cIt->second.seq < oldestIt->second.seq) {
                    oldestIt = cIt;
                }
            }
            toRelease.push_back(std::move(oldestIt->second));
            g_mixer.channels.erase(oldestIt);
        }
        ChannelEntry ch;
        ch.engine = std::move(engine);
        ch.notify = notify;
        ch.volume = clampedVol;
        ch.durationSec = dur;
        ch.paused = false;
        ch.loop = loop;
        ch.seq = ++g_mixer.seqCounter;
        g_mixer.channels.emplace(keySlot, std::move(ch));
    }
    for (auto& old : toRelease) {
        ReleaseChannel(old);
    }

    res.ok = true;
    res.durationSec = dur;
    return res;
}

bool AudioMixer::SetVolume(std::string_view slotId, double volume) {
    const double clamped = std::clamp(volume, 0.0, 1.0);
    std::lock_guard<std::mutex> lock(g_mixer.mutex);
    auto it = g_mixer.channels.find(std::string(slotId));
    if (it == g_mixer.channels.end() || !it->second.engine) return false;
    it->second.volume = clamped;
    it->second.engine->SetVolume(clamped);
    return true;
}

bool AudioMixer::Seek(std::string_view slotId, double seconds) {
    std::lock_guard<std::mutex> lock(g_mixer.mutex);
    auto it = g_mixer.channels.find(std::string(slotId));
    if (it == g_mixer.channels.end() || !it->second.engine) return false;
    const double dur = it->second.durationSec;
    const double clamped = (dur > 1.0) ? std::clamp(seconds, 0.0, dur - 1.0) : (std::max)(0.0, seconds);
    it->second.engine->SetCurrentTime(clamped);
    return true;
}

bool AudioMixer::Pause(std::string_view slotId) {
    std::lock_guard<std::mutex> lock(g_mixer.mutex);
    auto it = g_mixer.channels.find(std::string(slotId));
    if (it == g_mixer.channels.end() || !it->second.engine) return false;
    it->second.paused = true;
    it->second.engine->Pause();
    return true;
}

bool AudioMixer::Resume(std::string_view slotId) {
    std::lock_guard<std::mutex> lock(g_mixer.mutex);
    auto it = g_mixer.channels.find(std::string(slotId));
    if (it == g_mixer.channels.end() || !it->second.engine) return false;
    it->second.paused = false;
    it->second.engine->Play();
    return true;
}

bool AudioMixer::Stop(std::string_view slotId) {
    std::vector<ChannelEntry> toRelease;
    {
        std::lock_guard<std::mutex> lock(g_mixer.mutex);
        if (slotId.empty()) {
            for (auto& kv : g_mixer.channels) {
                toRelease.push_back(std::move(kv.second));
            }
            g_mixer.channels.clear();
        } else {
            auto it = g_mixer.channels.find(std::string(slotId));
            if (it != g_mixer.channels.end()) {
                toRelease.push_back(std::move(it->second));
                g_mixer.channels.erase(it);
            }
        }
    }
    for (auto& old : toRelease) {
        ReleaseChannel(old);
    }
    return !toRelease.empty();
}

void AudioMixer::Shutdown() {
    Stop({});
    if (g_mixer.mfStarted.exchange(false, std::memory_order_acq_rel)) {
        MFShutdown();
    }
}

ChannelStatus AudioMixer::GetStatus(std::string_view slotId) const {
    ChannelStatus st;
    std::lock_guard<std::mutex> lock(g_mixer.mutex);
    st.activeCount = g_mixer.channels.size();
    if (slotId.empty()) {
        return st;
    }
    auto it = g_mixer.channels.find(std::string(slotId));
    if (it == g_mixer.channels.end() || !it->second.engine) {
        return st;
    }
    const auto& ch = it->second;
    const bool ended = ch.notify ? ch.notify->ended.load(std::memory_order_acquire) : false;
    st.playing = !ended;
    st.paused = ch.paused;
    double cur = ch.engine->GetCurrentTime();
    st.positionSec = (std::isfinite(cur) && cur >= 0.0) ? cur : 0.0;
    st.durationSec = ch.durationSec;
    st.volumePct = static_cast<int>(std::round(ch.volume * 100.0));
    return st;
}

} // namespace a3fr::audio
