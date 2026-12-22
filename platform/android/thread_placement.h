#pragma once
// Cores of one cluster share a clock, so the busiest thread sets the speed for
// everything beside it. Give the render loop, the busiest thread, the single
// prime core and keep the other busy threads off it.
// DARK_ANDROID_PRIME_RENDER=1 enables it.
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <dirent.h>
#include <sched.h>
#include <string>
#include <unistd.h>
#include <vector>

class DarkAndroidThreadPlacement {
public:
    DarkAndroidThreadPlacement() {
        const char *value = std::getenv("DARK_ANDROID_PRIME_RENDER");
        if (!value || value[0] != '1')
            return;
        long fastest = 0;
        for (int cpu = 0; cpu < CPU_SETSIZE; ++cpu) {
            const auto path = "/sys/devices/system/cpu/cpu" + std::to_string(cpu) + "/cpufreq/cpuinfo_max_freq";
            std::FILE *file = std::fopen(path.c_str(), "re");
            if (!file)
                break;
            long frequency = 0;
            if (std::fscanf(file, "%ld", &frequency) != 1)
                frequency = 0;
            std::fclose(file);
            cpus_ = cpu + 1;
            if (frequency > fastest) {
                fastest = frequency;
                prime_ = cpu;
                primes_ = 1;
            } else if (frequency == fastest)
                ++primes_;
        }
        usable_ = primes_ == 1 && cpus_ >= 4; // Only chips with one distinct prime core.
        std::printf("[Placement] cpus=%d prime=%d usable=%u\n", cpus_, prime_, unsigned(usable_));
    }
    // From the render loop, once per finished frame.
    void frame(bool enabled) {
        if (!usable_)
            return;
        if (enabled != active_ || (active_ && ++frames_ >= 600)) {
            frames_ = 0;
            apply(enabled);
        }
    }

private:
    void apply(bool enabled) {
        cpu_set_t all, prime, others;
        CPU_ZERO(&all);
        CPU_ZERO(&prime);
        CPU_ZERO(&others);
        for (int cpu = 0; cpu < cpus_; ++cpu) {
            CPU_SET(cpu, &all);
            if (cpu == prime_)
                CPU_SET(cpu, &prime);
            else
                CPU_SET(cpu, &others);
        }
        const pid_t self = gettid();
        unsigned errors = 0, moved = 0;
        // Every thread but this one, so new ones are caught on the next pass.
        if (DIR *tasks = opendir("/proc/self/task")) {
            while (const dirent *entry = readdir(tasks))
                if (const pid_t tid = pid_t(std::atoi(entry->d_name)); tid > 0) {
                    const cpu_set_t &set = !enabled ? all : tid == self ? prime : others;
                    sched_setaffinity(tid, sizeof(set), &set) ? ++errors : ++moved;
                }
            closedir(tasks);
        }
        if (enabled != active_)
            std::printf("[Placement] active=%u threads=%u errors=%u\n", unsigned(enabled), moved, errors);
        active_ = enabled;
    }
    int cpus_ = 0, prime_ = 0, primes_ = 0;
    unsigned frames_ = 0;
    bool usable_ = false, active_ = false;
};
