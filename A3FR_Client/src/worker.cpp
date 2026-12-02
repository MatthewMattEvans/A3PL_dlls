#include "a3fr/worker.hpp"

#include <atomic>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>
#include <vector>

namespace a3fr {

namespace {

constexpr std::size_t kMaxPendingTasks = 128;
constexpr std::size_t kWorkerCount     = 4;

std::mutex g_queueMutex;
std::condition_variable g_queueCv;
std::deque<std::function<void()>> g_tasks;
std::vector<std::thread> g_workers;
bool g_stop = false;
std::atomic<int> g_activeWorkers{0};

void WorkerLoop() {
    while (true) {
        std::function<void()> task;
        {
            std::unique_lock<std::mutex> lock(g_queueMutex);
            g_queueCv.wait(lock, [] { return g_stop || !g_tasks.empty(); });
            if (g_stop && g_tasks.empty()) {
                break;
            }
            task = std::move(g_tasks.front());
            g_tasks.pop_front();
        }
        try {
            if (task) {
                task();
            }
        } catch (...) {
            // Never allow an uncaught exception to terminate the Arma 3 process.
        }
    }
    g_activeWorkers.fetch_sub(1, std::memory_order_release);
}

} // namespace

WorkerQueue& WorkerQueue::Instance() {
    static WorkerQueue instance;
    return instance;
}

bool WorkerQueue::Enqueue(std::function<void()> task) {
    std::lock_guard<std::mutex> lock(g_queueMutex);
    if (g_tasks.size() >= kMaxPendingTasks) {
        return false;
    }
    if (g_workers.empty()) {
        g_stop = false;
        g_activeWorkers.store(static_cast<int>(kWorkerCount), std::memory_order_release);
        g_workers.reserve(kWorkerCount);
        for (std::size_t i = 0; i < kWorkerCount; ++i) {
            g_workers.emplace_back(WorkerLoop);
        }
    }
    g_tasks.push_back(std::move(task));
    g_queueCv.notify_one();
    return true;
}

void WorkerQueue::Shutdown() {
    std::vector<std::thread> toJoin;
    {
        std::lock_guard<std::mutex> lock(g_queueMutex);
        if (g_workers.empty()) {
            return;
        }
        g_stop = true;
        g_tasks.clear();
        toJoin = std::move(g_workers);
        g_workers.clear();
    }
    g_queueCv.notify_all();
    for (auto& t : toJoin) {
        if (t.joinable()) {
            t.join();
        }
    }
}

bool WorkerQueue::IsRunning() const {
    return g_activeWorkers.load(std::memory_order_acquire) > 0;
}

} // namespace a3fr
