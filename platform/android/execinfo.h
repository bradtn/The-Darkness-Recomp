#pragma once
// Bionic declares backtrace()/backtrace_symbols_fd() only from API 33, and we
// target 29. runtime/native/runtime.cpp uses them for its crash report, so this
// header shadows <execinfo.h> via the platform include path and supplies both
// on top of the unwinder. The macros keep the names off libc's API-33 symbols.
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <dlfcn.h>
#include <unistd.h>
#include <unwind.h>

namespace DarkAndroidExecinfo {
struct Walk {
    void **frames;
    int capacity, count;
};
inline _Unwind_Reason_Code step(_Unwind_Context *context, void *raw) {
    auto &walk = *static_cast<Walk *>(raw);
    const uintptr_t pc = _Unwind_GetIP(context);
    if (!pc)
        return _URC_NO_REASON;
    if (walk.count == walk.capacity)
        return _URC_END_OF_STACK;
    walk.frames[walk.count++] = reinterpret_cast<void *>(pc);
    return _URC_NO_REASON;
}
inline int backtrace(void **frames, int capacity) {
    if (!frames || capacity <= 0)
        return 0;
    Walk walk{frames, capacity, 0};
    _Unwind_Backtrace(&step, &walk);
    return walk.count;
}
// Async-signal-tolerant: dladdr plus dprintf, no heap allocation.
inline void backtrace_symbols_fd(void *const *frames, int count, int fd) {
    for (int i = 0; i < count; ++i) {
        Dl_info info{};
        const auto pc = reinterpret_cast<uintptr_t>(frames[i]);
        if (dladdr(frames[i], &info) && info.dli_fname) {
            const auto offset = pc - reinterpret_cast<uintptr_t>(info.dli_fbase);
            if (info.dli_sname)
                dprintf(fd, "#%02d pc 0x%zx %s (%s+0x%zx)\n", i, size_t(offset), info.dli_fname, info.dli_sname,
                        size_t(pc - reinterpret_cast<uintptr_t>(info.dli_saddr)));
            else
                dprintf(fd, "#%02d pc 0x%zx %s\n", i, size_t(offset), info.dli_fname);
        } else {
            dprintf(fd, "#%02d pc 0x%zx\n", i, size_t(pc));
        }
    }
}
} // namespace DarkAndroidExecinfo
#define backtrace DarkAndroidExecinfo::backtrace
#define backtrace_symbols_fd DarkAndroidExecinfo::backtrace_symbols_fd
