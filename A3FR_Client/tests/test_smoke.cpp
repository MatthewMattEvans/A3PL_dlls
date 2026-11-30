#include <windows.h>

#include <atomic>
#include <chrono>
#include <cstring>
#include <iostream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace {

using FnVersion  = void (*)(char*, int);
using FnExt      = void (*)(char*, int, const char*);
using FnArgs     = int (*)(char*, int, const char*, const char**, int);
using FnRegCb    = void (*)(int (*)(const char*, const char*, const char*));

std::mutex g_cbMutex;
std::vector<std::string> g_cbEvents;
std::atomic<int> g_cbCount{0};

int TestCallback(const char* name, const char* function, const char* data) {
    std::lock_guard<std::mutex> lock(g_cbMutex);
    g_cbEvents.push_back(std::string(name) + "::" + function + "::len=" + std::to_string(std::strlen(data)));
    g_cbCount.fetch_add(1, std::memory_order_release);
    return 0;
}

} // namespace

int main() {
    HMODULE dll = LoadLibraryA("A3FR_Client_x64.dll");
    if (!dll) {
        std::cerr << "[FAIL] Unable to load A3FR_Client_x64.dll (err=" << GetLastError() << ")\n";
        return 1;
    }

    auto fnVersion = reinterpret_cast<FnVersion>(GetProcAddress(dll, "RVExtensionVersion"));
    auto fnExt     = reinterpret_cast<FnExt>(GetProcAddress(dll, "RVExtension"));
    auto fnArgs    = reinterpret_cast<FnArgs>(GetProcAddress(dll, "RVExtensionArgs"));
    auto fnRegCb   = reinterpret_cast<FnRegCb>(GetProcAddress(dll, "RVExtensionRegisterCallback"));

    if (!fnVersion || !fnExt || !fnArgs || !fnRegCb) {
        std::cerr << "[FAIL] Missing required Arma 3 RVExtension* export\n";
        FreeLibrary(dll);
        return 1;
    }

    fnRegCb(&TestCallback);

    char buf[1024] = {};
    fnVersion(buf, sizeof(buf));
    std::cout << "[OK] RVExtensionVersion: " << buf << "\n";

    fnExt(buf, sizeof(buf), "ping");
    std::cout << "[OK] ping: " << buf << "\n";

    fnExt(buf, sizeof(buf), "status");
    std::cout << "[OK] status: " << buf << "\n";

    // Sandbox URL checks
    const char* okUrl[] = {"\"https://fishersreborn.fr/uploads/fphone/test.jpg\""};
    const int rcOk = fnArgs(buf, sizeof(buf), "check_url", okUrl, 1);
    std::cout << "[OK] check_url(allowed): rc=" << rcOk << " body=" << buf << "\n";

    const char* badUrl[] = {"\"https://evil.example.com/uploads/x.jpg\""};
    const int rcBad = fnArgs(buf, sizeof(buf), "check_url", badUrl, 1);
    std::cout << "[OK] check_url(blocked): rc=" << rcBad << " body=" << buf << "\n";

    // Async chunking test (> 8192 bytes -> 3 chunks)
    std::string bigPayload(20000, 'A');
    std::string quotedPayload = "\"" + bigPayload + "\"";
    const char* asyncArgs[] = {"\"req_chunk_1\"", quotedPayload.c_str()};
    const int rcAsync = fnArgs(buf, sizeof(buf), "ping_async", asyncArgs, 2);
    std::cout << "[OK] ping_async: rc=" << rcAsync << " body=" << buf << "\n";

    for (int i = 0; i < 100 && g_cbCount.load(std::memory_order_acquire) < 3; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }

    {
        std::lock_guard<std::mutex> lock(g_cbMutex);
        for (const auto& ev : g_cbEvents) {
            std::cout << "  cb -> " << ev << "\n";
        }
    }

    fnExt(buf, sizeof(buf), "shutdown");
    std::cout << "[OK] shutdown: " << buf << "\n";

    const bool passed = (rcOk == 0 && rcBad != 0 && rcAsync == 0 && g_cbCount.load() == 3);
    FreeLibrary(dll);
    return passed ? 0 : 1;
}
