#include "guest_lock_trace.h"
#include "ppc_context.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <ctime>
#include <unistd.h>
#if defined(__linux__)
#include <sys/syscall.h>
#endif

namespace DarkRecomp::Native::GuestLockTrace {
namespace {
constexpr uint32_t kEntries = 256, kThreads = 96, kPrinted = 40;
struct Entry {
    std::atomic<uint64_t> time;
    std::atomic<uint32_t> object, caller;
    std::atomic<uint32_t> op;
};
struct Ring {
    std::atomic<uint32_t> guestThread{0}, next{0};
    std::atomic<int> hostThread{0};
    std::atomic<uint64_t> reported{0};
    std::array<Entry, kEntries> entries;
};
// Static storage: no allocation, and rings outlive their threads.
std::array<Ring, kThreads> rings;
std::atomic<uint32_t> claimed{0};
thread_local Ring* own = nullptr;
thread_local bool refused = false;

uint64_t now() noexcept {
    timespec t{};
    clock_gettime(CLOCK_MONOTONIC, &t);
    return uint64_t(t.tv_sec) * 1000000 + uint64_t(t.tv_nsec) / 1000;
}
int hostThreadId() noexcept {
#if defined(__linux__)
    return int(syscall(SYS_gettid));
#else
    return 0;
#endif
}
template <typename... T> void print(const char* format, T... values) noexcept {
    char line[256];
    const int n = std::snprintf(line, sizeof line, format, values...);
    if (n > 0) (void)!write(STDOUT_FILENO, line, std::min<size_t>(size_t(n), sizeof line - 1));
}
const char* name(Op op) noexcept {
    static constexpr const char* names[] = {"-", "lock?", "locked", "lock busy", "unlock", "set event", "wait", "woke"};
    return size_t(op) < std::size(names) ? names[size_t(op)] : "?";
}
uint32_t guestWord(const uint8_t* base, uint32_t address) noexcept {
    return __builtin_bswap32(*reinterpret_cast<const volatile uint32_t*>(PPCGuestPointer(base, address)));
}
// The lock being waited for, or 0. A thread inside LockTry may record the event
// wait of the same lock, so look back to the last lock operation.
uint32_t pendingLock(const Ring& ring, uint64_t& since) noexcept {
    const uint32_t next = ring.next.load(std::memory_order_acquire);
    for (uint32_t back = 1; back <= std::min(next, kEntries); ++back) {
        const auto& entry = ring.entries[(next - back) % kEntries];
        const auto op = Op(entry.op.load(std::memory_order_relaxed));
        if (op == Op::LockTry) {
            since = entry.time.load(std::memory_order_relaxed);
            return entry.object.load(std::memory_order_relaxed);
        }
        if (op == Op::LockGot || op == Op::Unlock) return 0;
    }
    return 0;
}
}

void record(uint32_t guestThread, Op op, uint32_t object, uint32_t caller) noexcept {
    Ring* ring = own;
    if (!ring) {
        if (refused) return;
        const uint32_t slot = claimed.fetch_add(1, std::memory_order_relaxed);
        if (slot >= kThreads) { refused = true; return; }
        ring = own = &rings[slot];
        ring->hostThread.store(hostThreadId(), std::memory_order_relaxed);
    }
    // Relaxed on purpose: the recorder must not add the ordering it looks for.
    ring->guestThread.store(guestThread, std::memory_order_relaxed);
    const uint32_t next = ring->next.load(std::memory_order_relaxed);
    auto& entry = ring->entries[next % kEntries];
    entry.time.store(now(), std::memory_order_relaxed);
    entry.object.store(object, std::memory_order_relaxed);
    entry.caller.store(caller, std::memory_order_relaxed);
    entry.op.store(uint32_t(op), std::memory_order_relaxed);
    ring->next.store(next + 1, std::memory_order_release);
}

void dump(const uint8_t* base, const char* reason) noexcept {
    const uint64_t time = now();
    const uint32_t count = std::min(claimed.load(std::memory_order_relaxed), kThreads);
    print("[LockTrace] ==== %s; %u threads ====\n", reason, count);
    for (uint32_t i = 0; i < count; ++i) {
        const auto& ring = rings[i];
        uint64_t since = 0;
        const uint32_t lock = pendingLock(ring, since);
        const uint32_t next = ring.next.load(std::memory_order_acquire);
        print("[LockTrace] thread guest=%u host=%d operations=%u\n", ring.guestThread.load(std::memory_order_relaxed),
              ring.hostThread.load(std::memory_order_relaxed), next);
        if (lock && base)
            print("[LockTrace]  WAITS %llu ms for lock %08X: count=%d state=%d owner=%u depth=%d event=%08X\n",
                  (unsigned long long)((time - since) / 1000), lock, int(guestWord(base, lock)),
                  int(guestWord(base, lock + 4)), guestWord(base, lock + 8), int(guestWord(base, lock + 12)),
                  guestWord(base, lock + 16));
        for (uint32_t back = std::min({next, kEntries, kPrinted}); back; --back) {
            const auto& entry = ring.entries[(next - back) % kEntries];
            const uint64_t at = entry.time.load(std::memory_order_relaxed);
            print("[LockTrace]  -%.3f ms %s %08X from %08X\n", double(time - std::min(at, time)) / 1000,
                  name(Op(entry.op.load(std::memory_order_relaxed))), entry.object.load(std::memory_order_relaxed),
                  entry.caller.load(std::memory_order_relaxed));
        }
    }
    print("[LockTrace] ==== end ====\n");
}

bool reportStuckLocks(const uint8_t* base, unsigned seconds) noexcept {
    const uint64_t time = now();
    bool found = false;
    const uint32_t count = std::min(claimed.load(std::memory_order_relaxed), kThreads);
    for (uint32_t i = 0; i < count; ++i) {
        uint64_t since = 0;
        if (!pendingLock(rings[i], since) || time < since + uint64_t(seconds) * 1000000) continue;
        if (rings[i].reported.exchange(since, std::memory_order_relaxed) != since) found = true;
    }
    if (found) dump(base, "a thread is stuck waiting for a lock");
    return found;
}
}

using DarkRecomp::Native::GuestLockTrace::Op;
namespace {
uint32_t guestThreadId(const PPCContext& ctx, uint8_t* base) {
    return PPC_LOAD_U32(PPC_LOAD_U32(ctx.r13.u32 + 256) + 332); // As the title's own 828A7CF8.
}
}
// The title's recursive lock: +0 count, +4 wait state, +8 owner, +12 depth, +16 event.
extern "C" PPC_FUNC(__imp__sub_820C85A8);
PPC_FUNC(sub_820C85A8) {
    const uint32_t thread = guestThreadId(ctx, base), lock = ctx.r3.u32, caller = uint32_t(ctx.lr);
    DarkRecomp::Native::GuestLockTrace::record(thread, Op::LockTry, lock, caller);
    __imp__sub_820C85A8(ctx, base);
    DarkRecomp::Native::GuestLockTrace::record(thread, Op::LockGot, lock, caller);
}
extern "C" PPC_FUNC(__imp__sub_820C88B0);
PPC_FUNC(sub_820C88B0) {
    DarkRecomp::Native::GuestLockTrace::record(guestThreadId(ctx, base), Op::Unlock, ctx.r3.u32, uint32_t(ctx.lr));
    __imp__sub_820C88B0(ctx, base);
}
