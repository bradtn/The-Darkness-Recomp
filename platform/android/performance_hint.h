#pragma once
// Android Dynamic Performance Framework hints. Each finished frame reports how
// much CPU time the busiest thread needed against the frame period, so the
// system can pick clocks for the work instead of ramping on load.
// Off by default: the Thor accepts the session but its clocks and power do not
// change. DARK_ANDROID_PERF_HINT=1 enables. DARK_ANDROID_UCLAMP_MAX=<1..1023>
// caps the threads' scheduler utilization, which the Thor's kernel refuses.
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <dirent.h>
#include <dlfcn.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <utility>
#include <vector>

class DarkAndroidPerformanceHint {
public:
    DarkAndroidPerformanceHint() {
        const char *value = std::getenv("DARK_ANDROID_PERF_HINT");
        const char *clamp = std::getenv("DARK_ANDROID_UCLAMP_MAX");
        clamp_ = clamp ? std::clamp(std::atoi(clamp), 0, 1023) : 0;
        if (!value || value[0] != '1')
            return;
        if (void *library = dlopen("libandroid.so", RTLD_NOW)) { // API 33
            getManager_ = reinterpret_cast<GetManager>(dlsym(library, "APerformanceHint_getManager"));
            create_ = reinterpret_cast<Create>(dlsym(library, "APerformanceHint_createSession"));
            report_ = reinterpret_cast<Report>(dlsym(library, "APerformanceHint_reportActualWorkDuration"));
            close_ = reinterpret_cast<Close>(dlsym(library, "APerformanceHint_closeSession"));
        }
        if (getManager_ && create_ && report_ && close_)
            manager_ = getManager_();
    }
    ~DarkAndroidPerformanceHint() { stop(); }
    DarkAndroidPerformanceHint(const DarkAndroidPerformanceHint &) = delete;
    DarkAndroidPerformanceHint &operator=(const DarkAndroidPerformanceHint &) = delete;

    void stop() {
        if (session_)
            close_(std::exchange(session_, nullptr));
        clampThreads(1024);
        threads_.clear();
        frames_ = 0;
    }
    // Once per finished frame, from the render loop. fps 0 (unlimited) stops it.
    void frame(unsigned fps, bool enabled) {
        if (!fps || !enabled || (!manager_ && !clamp_)) {
            if (session_ || !threads_.empty())
                stop();
            return;
        }
        const int64_t target = 1000000000ll / fps;
        if (threads_.empty() || target != target_ || ++frames_ >= 600) {
            frames_ = 0;
            choose(target);
        }
        int64_t busiest = 0;
        for (auto &thread : threads_) {
            const int64_t time = cpuTime(thread.tid);
            if (time > 0 && thread.last > 0)
                busiest = std::max(busiest, time - thread.last);
            thread.last = time;
        }
        // CPU time leaves out waiting between threads, so a frame that finished
        // late reports its whole duration: the clocks may not drop on a miss.
        const auto now = std::chrono::steady_clock::now();
        const int64_t elapsed = std::chrono::nanoseconds(now - lastFrame_).count();
        lastFrame_ = now;
        const bool late = elapsed > target + target / 2;
        lateFrames_ += late;
        const int64_t actual = late ? std::max(busiest, elapsed) : busiest;
        if (session_ && actual > 0 && actual < 10 * target)
            report_(session_, actual);
        busyTotal_ += busiest;
        if (++reported_ % 300 == 0) {
            std::printf("[PerfHint] session=%u threads=%zu targetUs=%lld busiestUs=%lld late=%u clamp=%d clampErrors=%u\n",
                        unsigned(session_ != nullptr), threads_.size(), (long long)(target / 1000),
                        (long long)(busyTotal_ / 300000), lateFrames_, clamp_, clampErrors_);
            busyTotal_ = 0;
            lateFrames_ = 0;
        }
    }

private:
    struct Manager;
    struct Session;
    using GetManager = Manager *(*)();
    using Create = Session *(*)(Manager *, const int32_t *, size_t, int64_t);
    using Report = int (*)(Session *, int64_t);
    using Close = void (*)(Session *);
    struct Thread {
        pid_t tid;
        int64_t last;
    };
    static int64_t cpuTime(pid_t tid) {
        // The kernel's per-thread CPU clock id, as pthread_getcpuclockid makes it.
        const clockid_t clock = clockid_t((~unsigned(tid) << 3) | 6u);
        timespec t{};
        return clock_gettime(clock, &t) ? 0 : int64_t(t.tv_sec) * 1000000000ll + t.tv_nsec;
    }
    // The threads that did the most work since the last look: renderers, game, helpers.
    void choose(int64_t target) {
        std::vector<Thread> all;
        if (DIR *tasks = opendir("/proc/self/task")) {
            while (const dirent *entry = readdir(tasks))
                if (const pid_t tid = pid_t(std::atoi(entry->d_name)); tid > 0)
                    if (const int64_t time = cpuTime(tid); time > 0)
                        all.push_back({tid, time});
            closedir(tasks);
        }
        std::vector<std::pair<int64_t, Thread>> work;
        for (const auto &thread : all) {
            const auto before = std::find_if(seen_.begin(), seen_.end(), [&](const Thread &t) { return t.tid == thread.tid; });
            work.push_back({thread.last - (before == seen_.end() ? 0 : before->last), thread});
        }
        seen_ = std::move(all);
        std::sort(work.begin(), work.end(), [](const auto &a, const auto &b) { return a.first > b.first; });
        if (work.size() > 8)
            work.resize(8);
        std::vector<Thread> next;
        for (const auto &item : work)
            next.push_back(item.second);
        const auto same = [&] {
            return next.size() == threads_.size() && std::all_of(next.begin(), next.end(), [&](const Thread &t) {
                       return std::any_of(threads_.begin(), threads_.end(), [&](const Thread &o) { return o.tid == t.tid; });
                   });
        };
        if (same() && (session_ || !manager_) && target == target_)
            return;
        clampThreads(1024);
        threads_ = std::move(next);
        target_ = target;
        if (session_)
            close_(std::exchange(session_, nullptr));
        if (manager_) {
            std::vector<int32_t> ids;
            for (const auto &thread : threads_)
                ids.push_back(thread.tid);
            session_ = create_(manager_, ids.data(), ids.size(), target);
        }
        clampThreads(clamp_);
    }
    void clampThreads(int maximum) {
        if (!clamp_ || !maximum)
            return;
        struct {
            uint32_t size, policy;
            uint64_t flags;
            int32_t nice;
            uint32_t priority;
            uint64_t runtime, deadline, period;
            uint32_t minimum, maximum;
        } attributes{};
        attributes.size = sizeof(attributes);
        attributes.flags = 0x08 | 0x10 | 0x40; // Keep policy and parameters; set the maximum.
        attributes.maximum = uint32_t(maximum);
        for (const auto &thread : threads_)
            if (syscall(__NR_sched_setattr, thread.tid, &attributes, 0))
                ++clampErrors_;
    }

    GetManager getManager_ = nullptr;
    Create create_ = nullptr;
    Report report_ = nullptr;
    Close close_ = nullptr;
    Manager *manager_ = nullptr;
    Session *session_ = nullptr;
    std::vector<Thread> threads_, seen_;
    int64_t target_ = 0, busyTotal_ = 0;
    uint64_t reported_ = 0;
    std::chrono::steady_clock::time_point lastFrame_ = std::chrono::steady_clock::now();
    unsigned frames_ = 0, clampErrors_ = 0, lateFrames_ = 0;
    int clamp_ = 0;
};
