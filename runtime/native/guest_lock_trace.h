#pragma once
#include <cstdint>

// A flight recorder for the title's own lock and the kernel events around it.
// Each guest thread keeps its last operations in a fixed ring in memory. Nothing
// is written until a thread has waited for one lock for several seconds, or the
// process crashes; then the rings show who holds the lock and what led there.
namespace DarkRecomp::Native::GuestLockTrace {
enum class Op : uint8_t { None, LockTry, LockGot, LockTryFailed, Unlock, SetEvent, WaitBegin, WaitEnd };
void record(uint32_t guestThread, Op op, uint32_t object, uint32_t caller) noexcept;
// Prints every ring when some thread has been in LockTry for `seconds`; each
// stuck wait once. Reads guest memory through `base`.
bool reportStuckLocks(const uint8_t* base, unsigned seconds) noexcept;
// Prints every ring now. Only formats into stack buffers and calls write(2).
void dump(const uint8_t* base, const char* reason) noexcept;
}
