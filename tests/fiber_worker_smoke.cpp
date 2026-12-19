// fiber_worker_smoke.cpp — Blocking Native Worker 池基础冒烟
#include "../src/core/fiber_worker.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <thread>

using namespace pyl;

struct Job {
    uint64_t id;
    int x;
};

static void run_job(void *arg, void **result, int *errp) {
    Job *j = (Job *)arg;
    *errp = 0;
    if (j->x < 0) {
        *errp = 7;
        *result = nullptr;
        return;
    }
    *result = (void *)(intptr_t)(j->x * 2);
}

static std::atomic<int> g_done{0};
static std::atomic<int> g_fail{0};
static std::atomic<int> g_last_err{0};

static void on_done(uint64_t, bool ok, void *, int err, void *) {
    if (ok)
        g_done++;
    else {
        g_fail++;
        g_last_err = err;
    }
}

int main() {
    FiberWorkerPool pool(2, 16);
    if (!pool.start() || !pool.running())
        return std::printf("FAIL start\n"), 1;
    Job jobs[6] = {{1, 10}, {2, 20}, {3, 30}, {4, 40}, {5, -1}, {6, 60}};
    int accepted = 0;
    for (int i = 0; i < 6; ++i) {
        if (pool.submit(jobs[i].id, run_job, &jobs[i], on_done, nullptr))
            accepted++;
    }
    for (int i = 0; i < 2000 && (pool.pending() || pool.active()); ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    if (pool.completed() != 6 || g_done.load() != 5 || g_fail.load() != 1 || g_last_err.load() != 7)
        return std::printf("FAIL completion c=%zu ok=%d fail=%d err=%d acc=%d\n", pool.completed(),
                           g_done.load(), g_fail.load(), g_last_err.load(), accepted),
               1;
    if (pool.peak_queue() == 0 || accepted != 6)
        return std::printf("FAIL peak queue / accept\n"), 1;
    pool.shutdown();
    if (pool.running())
        return std::printf("FAIL shutdown\n"), 1;
    std::printf("fiber_worker_smoke PASS\n");
    return 0;
}
