// Windows-API-on-Linux layer for the shared guest runtime, Android (Bionic)
// edition. Ported from platform/macos/native_shim.mm; the POSIX parts are
// unchanged and every Darwin call has a Linux stand-in marked "ANDROID:".
#include "windows.h"
#include "winternl.h"
#include "bcrypt.h"
#include "psapi.h"
#include "Xinput.h"
#include "android_shim.h"
#include "third_party/tiny-aes/aes.h"
#include "third_party/sha256/sha256.h"
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/file.h>
#include <sys/time.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/random.h>
#include <sys/types.h>
#include <sched.h>
#include <semaphore.h>
#include <signal.h>
#include <fcntl.h>
#include <unistd.h>
#include <dlfcn.h>
#include <errno.h>
#include <fnmatch.h>
#include <dirent.h>
#include <limits.h>
#include <time.h>
#include <cstdarg>
#include <chrono>
#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdlib>
#include <exception>
#include <map>
#include <unordered_map>
#include <memory>
#include <vector>
#include <deque>
#include <thread>
#include <fstream>
#include <locale>
#include <optional>
#include <shared_mutex>
#include <stdexcept>
#if defined(__ANDROID__)
#include <android/log.h>
#include <sys/system_properties.h>
#endif

namespace {
using Clock = std::chrono::steady_clock;
thread_local DWORD lastError = 0;
constexpr uint64_t windowsEpoch = 11644473600ull * 10000000;
uint64_t fileTicks(timespec t) {
    return windowsEpoch + uint64_t(t.tv_sec) * 10000000 + uint64_t(t.tv_nsec) / 100;
}
DWORD dosError(int e) {
    switch (e) {
    case 0:
        return 0;
    case ENOENT:
        return ERROR_FILE_NOT_FOUND;
    case ENOTDIR:
        return ERROR_PATH_NOT_FOUND;
    case EACCES:
    case EPERM:
        return ERROR_ACCESS_DENIED;
    case EEXIST:
        return ERROR_FILE_EXISTS;
    case ENOMEM:
        return ERROR_NOT_ENOUGH_MEMORY;
    case EINVAL:
        return ERROR_INVALID_PARAMETER;
    default:
        return ERROR_INVALID_DATA;
    }
}
NTSTATUS ntError(int e) {
    switch (e) {
    case 0:
        return 0;
    case ENOENT:
        return NTSTATUS(0xc0000034u);
    case ENOTDIR:
        return NTSTATUS(0xc000003au);
    case EACCES:
    case EPERM:
        return NTSTATUS(0xc0000022u);
    case EEXIST:
        return NTSTATUS(0xc0000035u);
    case EINVAL:
        return NTSTATUS(0xc000000du);
    case ENOSPC:
        return NTSTATUS(0xc000007fu);
    default:
        return NTSTATUS(0xc0000001u);
    }
}
// ANDROID: the extracted disc dump keeps the disc's casing, the game asks for
// other casings, and ext4/f2fs app storage is case-sensitive (macOS and
// Windows are not). Paths are tried exactly first; only an ENOENT walks the
// components and matches each one ASCII-case-insensitively. Listings are
// cached per directory: lowercase name -> on-disk names (sorted, first wins).
struct CaseListing {
    timespec modified{};
    std::unordered_map<std::string, std::string> names;
};
std::mutex caseCacheMutex;
std::unordered_map<std::string, std::shared_ptr<const CaseListing>> caseCache;
constexpr size_t caseCacheLimit = 512;
std::string asciiLower(std::string_view s) {
    std::string out(s);
    for (auto &c : out)
        if (c >= 'A' && c <= 'Z')
            c = char(c - 'A' + 'a');
    return out;
}
// A cached listing stays valid while the directory's mtime is unchanged
// (creating, removing or renaming an entry bumps it), so a lookup for a file
// that really is missing costs one stat, not a re-read of the directory.
std::shared_ptr<const CaseListing> listDirectory(const std::string &dir) {
    const char *name = dir.empty() ? "." : dir.c_str();
    struct stat ds{};
    if (stat(name, &ds) || !S_ISDIR(ds.st_mode))
        return {};
    {
        std::lock_guard lock(caseCacheMutex);
        if (auto found = caseCache.find(dir); found != caseCache.end() &&
            found->second->modified.tv_sec == ds.st_mtim.tv_sec &&
            found->second->modified.tv_nsec == ds.st_mtim.tv_nsec)
            return found->second;
    }
    DIR *d = opendir(name);
    if (!d)
        return {};
    auto listing = std::make_shared<CaseListing>();
    listing->modified = ds.st_mtim;
    std::vector<std::string> entries;
    while (dirent *e = readdir(d))
        if (strcmp(e->d_name, ".") && strcmp(e->d_name, ".."))
            entries.emplace_back(e->d_name);
    closedir(d);
    // Sorted so that a dump holding two casings of one name resolves the same
    // way on every run.
    std::sort(entries.begin(), entries.end());
    for (auto &entry : entries)
        listing->names.emplace(asciiLower(entry), entry);
    std::lock_guard lock(caseCacheMutex);
    if (caseCache.size() >= caseCacheLimit)
        caseCache.clear();
    caseCache[dir] = listing;
    return listing;
}
// The on-disk spelling of `name` inside `dir`, if any entry matches.
std::optional<std::string> matchComponent(const std::string &dir, const std::string &name) {
    auto listing = listDirectory(dir);
    if (!listing)
        return std::nullopt;
    if (auto found = listing->names.find(asciiLower(name)); found != listing->names.end())
        return found->second;
    return std::nullopt;
}
} // namespace

std::string DarkAndroidResolvePathCase(const std::string &path) {
    struct stat s{};
    if (path.empty() || !lstat(path.c_str(), &s) || errno != ENOENT)
        return path;
    // Walk from the root (or the working directory). The first component that
    // matches nothing ends the walk: the rest keeps the requested spelling, so
    // a new file is created under its own name inside the resolved parents.
    const bool absolute = path.front() == '/';
    std::string resolved = absolute ? "/" : "";
    auto child = [&](const std::string &name) {
        return resolved.empty() ? name : resolved.back() == '/' ? resolved + name : resolved + "/" + name;
    };
    size_t start = absolute ? 1 : 0;
    while (start < path.size()) {
        size_t end = path.find('/', start);
        if (end == std::string::npos)
            end = path.size();
        const std::string name = path.substr(start, end - start);
        start = end + 1;
        if (name.empty())
            continue;
        std::string next = child(name);
        if (name != "." && name != ".." && lstat(next.c_str(), &s)) {
            auto match = matchComponent(resolved, name);
            if (!match) {
                if (start < path.size())
                    next += "/" + path.substr(start);
                return next;
            }
            next = child(*match);
        }
        resolved = std::move(next);
    }
    if (path.back() == '/' && resolved.back() != '/')
        resolved += '/';
    return resolved.empty() ? path : resolved;
}

namespace {
std::string nativePath(const char *p) {
    std::string s = p ? p : "";
    if (s.starts_with("\\??\\"))
        s.erase(0, 4);
    std::replace(s.begin(), s.end(), '\\', '/');
    return DarkAndroidResolvePathCase(s);
}
std::string nativePath(const wchar_t *p) { return nativePath(DarkMacUtf8(p).c_str()); }
// ANDROID: the Linux thread id is a syscall; cache it per thread. The macOS
// code used pthread_threadid_np, which is a cheap library read.
pid_t cachedThreadId() {
    thread_local pid_t id = 0;
    if (!id)
        id = pid_t(syscall(SYS_gettid));
    return id;
}
// App-provided paths (android_shim.h). Set once before the runtime starts.
std::mutex pathMutex;
std::string modulePathOverride, dataDirectoryOverride;
std::string saveRootPath, savePendingPath; // DarkAndroidSetSaveRoot
std::filesystem::path scratchDirectory() {
    // ANDROID: std::filesystem::temp_directory_path() throws on Android when
    // TMPDIR is unset because /tmp does not exist. Prefer the app's data
    // directory, then TMPDIR, then the platform default.
    {
        std::lock_guard lock(pathMutex);
        if (!dataDirectoryOverride.empty())
            return dataDirectoryOverride;
    }
    if (const char *t = std::getenv("TMPDIR"); t && *t)
        return t;
#if defined(__ANDROID__)
    return "/data/local/tmp";
#else
    return "/tmp";
#endif
}
std::mutex resourceMutex;
// Thread start and suspend/resume only (rare). Object waits use Waiter below:
// one broadcast per SetEvent woke every waiting guest thread in the process.
std::condition_variable resourceChanged;
// A blocked WaitForMultipleObjectsEx call, registered on each object it waits
// for (and on its own thread for APCs). Guarded by resourceMutex.
struct Waiter {
    std::condition_variable cv;
    pid_t tid = 0;
    Clock::time_point since{};
    bool infinite = false, reported = false;
    const void *objects = nullptr; // std::vector<std::shared_ptr<Resource>>
};
std::vector<Waiter *> blockedWaiters; // Guarded by resourceMutex; for DarkAndroidLongWaits.
struct Resource {
    enum class Kind { Event, Semaphore, Mutex, Thread, File, Timer } kind = Kind::Event;
    bool manual = false, signaled = false, complete = false, started = false, signalSuspended = false;
    int64_t count = 0, maximum = 0;
    DWORD exitCode = STILL_ACTIVE, threadId = 0, suspendCount = 0;
    pthread_t thread{};
    DWORD_PTR affinity = ~uintptr_t(0);
    uint32_t owner = 0;
    unsigned recursion = 0;
    int fd = -1;
    std::string path;
    DWORD access = 0, sharing = 0, openOptions = 0;
    bool deleteOnClose = false;
    std::vector<std::filesystem::path> directory;
    size_t directoryCursor = 0;
    bool directoryReady = false;
    std::string directoryFilter;
    Clock::time_point due = Clock::time_point::max();
    LONG period = 0;
    std::deque<std::pair<PAPCFUNC, ULONG_PTR>> apcs;
    std::vector<Waiter *> waiters; // Guarded by resourceMutex.
    void wake() {
        for (auto *waiter : waiters)
            waiter->cv.notify_one();
    }
    // ANDROID: thread_suspend/thread_resume stand-in. The target parks inside
    // a signal handler on resumeGate and acknowledges on suspendAck.
    sem_t suspendAck{}, resumeGate{};
    bool semaphores = false;
    void prepareSuspend() {
        if (semaphores)
            return;
        sem_init(&suspendAck, 0, 0);
        sem_init(&resumeGate, 0, 0);
        semaphores = true;
    }
    // Crash-safe save: writes go to this pending file's fd; closing the last
    // handle syncs it and renames it over commitPath in one step.
    std::string commitPath;
    ~Resource() {
        if (fd >= 0 && !commitPath.empty()) {
            const bool synced = fsync(fd) == 0;
            close(fd);
            fd = -1;
            if (!synced || rename(path.c_str(), commitPath.c_str()) != 0) {
                DarkAndroidLog("[Saves] could not commit '%s' (errno %d); previous file kept", commitPath.c_str(), errno);
                unlink(path.c_str());
            }
        }
        if (fd >= 0)
            close(fd);
        if (deleteOnClose && !path.empty())
            unlink(path.c_str());
        if (semaphores) {
            sem_destroy(&suspendAck);
            sem_destroy(&resumeGate);
        }
    }
};
struct HostHandle {
    std::shared_ptr<Resource> resource;
};
thread_local std::shared_ptr<Resource> ownThread;
std::vector<std::weak_ptr<Resource>> openFiles;
std::map<std::wstring, std::weak_ptr<Resource>> namedMutexes;
std::shared_ptr<Resource> currentThreadResource() {
    if (!ownThread) {
        ownThread = std::make_shared<Resource>();
        ownThread->kind = Resource::Kind::Thread;
        ownThread->started = true;
        ownThread->thread = pthread_self();
        ownThread->threadId = GetCurrentThreadId();
        ownThread->prepareSuspend();
    }
    return ownThread;
}
std::shared_ptr<Resource> get(HANDLE h) {
    if (h == reinterpret_cast<HANDLE>(intptr_t(-2)))
        return currentThreadResource();
    if (!h || h == INVALID_HANDLE_VALUE)
        return {};
    return static_cast<HostHandle *>(h)->resource;
}
HANDLE handle(std::shared_ptr<Resource> r) { return new HostHandle{std::move(r)}; }
bool ready(Resource &r, bool consume) {
    if (r.kind == Resource::Kind::Timer && Clock::now() >= r.due) {
        r.signaled = true;
        r.due = r.period > 0 ? Clock::now() + std::chrono::milliseconds(r.period) : Clock::time_point::max();
    }
    switch (r.kind) {
    case Resource::Kind::Event:
    case Resource::Kind::Timer:
        if (!r.signaled)
            return false;
        if (consume && !r.manual)
            r.signaled = false;
        return true;
    case Resource::Kind::Semaphore:
        if (!r.count)
            return false;
        if (consume)
            --r.count;
        return true;
    case Resource::Kind::Mutex:
        if (r.owner && r.owner != GetCurrentThreadId())
            return false;
        if (!r.owner && r.fd >= 0) {
            if (flock(r.fd, LOCK_EX | LOCK_NB))
                return false;
            if (!consume)
                flock(r.fd, LOCK_UN);
        }
        if (consume) {
            r.owner = GetCurrentThreadId();
            ++r.recursion;
        }
        return true;
    case Resource::Kind::Thread:
        return r.complete;
    case Resource::Kind::File:
        return true;
    }
    return false;
}
void setFileTime(FILETIME &out, uint64_t t) { out = {DWORD(t), DWORD(t >> 32)}; }
DWORD attributes(const struct stat &s) {
    if (S_ISDIR(s.st_mode)) return FILE_ATTRIBUTE_DIRECTORY;
    if (S_ISLNK(s.st_mode)) return FILE_ATTRIBUTE_REPARSE_POINT;
    return s.st_mode & (S_IWUSR | S_IWGRP | S_IWOTH) ? FILE_ATTRIBUTE_NORMAL : FILE_ATTRIBUTE_READONLY;
}
// ANDROID: struct stat has no birth time on Linux without statx (Bionic API
// 30+). The change time stands in for creation, as most Linux ports do.
timespec birthTime(const struct stat &s) { return s.st_ctim; }
void basicInfo(uint8_t *b, const struct stat &s) {
    uint64_t t[4]{fileTicks(birthTime(s)), fileTicks(s.st_atim), fileTicks(s.st_mtim), fileTicks(s.st_ctim)};
    memcpy(b, t, 32);
    uint32_t a = attributes(s);
    memcpy(b + 32, &a, 4);
}
void networkInfo(uint8_t *b, const struct stat &s) {
    basicInfo(b, s);
    uint64_t size[2]{uint64_t(s.st_blocks) * 512, uint64_t(s.st_size)};
    memcpy(b + 32, size, 16);
    uint32_t a = attributes(s);
    memcpy(b + 48, &a, 4);
}
BOOL fail(int e) {
    SetLastError(dosError(e));
    return FALSE;
}
std::shared_ptr<Resource> openFile(const std::string &path, DWORD access, DWORD sharing, int flags,
                                   mode_t mode, bool deleteClose, NTSTATUS &status) {
    std::lock_guard lock(resourceMutex);
    const bool reads = (access & (GENERIC_READ | GENERIC_ALL | FILE_READ_DATA)) != 0,
               writes = (access & (GENERIC_WRITE | GENERIC_ALL | FILE_WRITE_DATA | FILE_APPEND_DATA)) != 0,
               del = (access & DELETE) != 0;
    for (auto it = openFiles.begin(); it != openFiles.end();) {
        auto other = it->lock();
        if (!other) {
            it = openFiles.erase(it);
            continue;
        }
        ++it;
        if (other->path != path)
            continue;
        const bool orr = (other->access & (GENERIC_READ | GENERIC_ALL | FILE_READ_DATA)) != 0,
                   ow = (other->access &
                         (GENERIC_WRITE | GENERIC_ALL | FILE_WRITE_DATA | FILE_APPEND_DATA)) != 0,
                   od = (other->access & DELETE) != 0;
        if ((reads && !(other->sharing & FILE_SHARE_READ)) ||
            (writes && !(other->sharing & FILE_SHARE_WRITE)) ||
            (del && !(other->sharing & FILE_SHARE_DELETE)) || (orr && !(sharing & FILE_SHARE_READ)) ||
            (ow && !(sharing & FILE_SHARE_WRITE)) || (od && !(sharing & FILE_SHARE_DELETE))) {
            status = NTSTATUS(0xc0000043u);
            return {};
        }
    }
    const int fd = open(path.c_str(), flags | O_CLOEXEC, mode);
    if (fd < 0) {
        status = ntError(errno);
        SetLastError(dosError(errno));
        return {};
    }
    auto r = std::make_shared<Resource>();
    r->kind = Resource::Kind::File;
    r->fd = fd;
    r->path = path;
    r->access = access;
    r->sharing = sharing;
    r->deleteOnClose = deleteClose;
    openFiles.push_back(r);
    status = 0;
    return r;
}
} // namespace
// ANDROID: std::wstring_convert/<codecvt> are deprecated and removed from
// libc++ in newer NDKs, so the UTF-8 <-> UTF-32 (wchar_t is 32-bit on
// Linux) conversion is spelled out. Invalid input throws std::range_error,
// matching what wstring_convert did for MultiByteToWideChar's try/catch.
std::string DarkMacUtf8(const wchar_t *p) {
    if (!p)
        return {};
    std::string out;
    for (; *p; ++p) {
        const uint32_t c = uint32_t(*p);
        if (c < 0x80)
            out.push_back(char(c));
        else if (c < 0x800) {
            out.push_back(char(0xc0 | (c >> 6)));
            out.push_back(char(0x80 | (c & 0x3f)));
        } else if (c < 0x10000) {
            out.push_back(char(0xe0 | (c >> 12)));
            out.push_back(char(0x80 | ((c >> 6) & 0x3f)));
            out.push_back(char(0x80 | (c & 0x3f)));
        } else if (c <= 0x10ffff) {
            out.push_back(char(0xf0 | (c >> 18)));
            out.push_back(char(0x80 | ((c >> 12) & 0x3f)));
            out.push_back(char(0x80 | ((c >> 6) & 0x3f)));
            out.push_back(char(0x80 | (c & 0x3f)));
        } else
            throw std::range_error("wide character outside Unicode");
    }
    return out;
}
std::wstring DarkMacWide(const char *p) {
    if (!p)
        return {};
    std::wstring out;
    const auto *s = reinterpret_cast<const unsigned char *>(p);
    while (*s) {
        uint32_t c = *s++;
        unsigned extra = 0;
        if (c < 0x80)
            extra = 0;
        else if ((c & 0xe0) == 0xc0) {
            extra = 1;
            c &= 0x1f;
        } else if ((c & 0xf0) == 0xe0) {
            extra = 2;
            c &= 0x0f;
        } else if ((c & 0xf8) == 0xf0) {
            extra = 3;
            c &= 0x07;
        } else
            throw std::range_error("invalid UTF-8 lead byte");
        for (unsigned i = 0; i < extra; ++i) {
            if ((*s & 0xc0) != 0x80)
                throw std::range_error("invalid UTF-8 continuation");
            c = (c << 6) | (*s++ & 0x3f);
        }
        if ((extra == 1 && c < 0x80) || (extra == 2 && c < 0x800) || (extra == 3 && c < 0x10000) ||
            c > 0x10ffff)
            throw std::range_error("invalid UTF-8 sequence");
        out.push_back(wchar_t(c));
    }
    return out;
}
void DarkAndroidLog(const char *format, ...) {
    va_list args;
    va_start(args, format);
#if defined(__ANDROID__)
    __android_log_vprint(ANDROID_LOG_INFO, "DarkRecomp", format, args);
#else
    std::vfprintf(stderr, format, args);
    std::fputc('\n', stderr);
#endif
    va_end(args);
}
void DarkAndroidSetModulePath(const char *path) {
    std::lock_guard lock(pathMutex);
    modulePathOverride = path ? path : "";
}
void DarkAndroidSetDataDirectory(const char *path) {
    std::lock_guard lock(pathMutex);
    dataDirectoryOverride = path ? path : "";
}
const char *DarkAndroidModulePath() {
    std::lock_guard lock(pathMutex);
    return modulePathOverride.c_str();
}
const char *DarkAndroidDataDirectory() {
    std::lock_guard lock(pathMutex);
    return dataDirectoryOverride.c_str();
}
DWORD GetLastError() { return lastError; }
void SetLastError(DWORD e) { lastError = e; }
// ANDROID: steady_clock is clock_gettime(CLOCK_MONOTONIC) on Bionic and
// glibc, so the macOS 1 GHz performance counter contract carries over as is.
BOOL QueryPerformanceCounter(LARGE_INTEGER *v) {
    v->QuadPart =
        std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch()).count();
    return TRUE;
}
BOOL QueryPerformanceFrequency(LARGE_INTEGER *v) {
    v->QuadPart = 1000000000;
    return TRUE;
}
ULONGLONG GetTickCount64() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now().time_since_epoch()).count();
}
DWORD GetCurrentThreadId() { return DWORD(cachedThreadId()); }
DWORD GetThreadId(HANDLE h) {
    if (h == GetCurrentThread()) return GetCurrentThreadId();
    auto r = get(h);
    if (!r || r->kind != Resource::Kind::Thread) {
        SetLastError(ERROR_INVALID_HANDLE);
        return 0;
    }
    return r->threadId;
}
DWORD GetCurrentProcessId() { return DWORD(getpid()); }
HANDLE GetCurrentProcess() { return INVALID_HANDLE_VALUE; }
HANDLE GetCurrentThread() { return reinterpret_cast<HANDLE>(intptr_t(-2)); }
void Sleep(DWORD ms) { SleepEx(ms, FALSE); }
BOOL SwitchToThread() {
    std::this_thread::yield();
    return TRUE;
}
[[noreturn]] void ExitProcess(UINT code) { std::exit(int(code)); }
void InitializeCriticalSection(CRITICAL_SECTION *) {}
void DeleteCriticalSection(CRITICAL_SECTION *) {}
void EnterCriticalSection(CRITICAL_SECTION *p) {
    p->mutex.lock();
    ++p->RecursionCount;
}
void LeaveCriticalSection(CRITICAL_SECTION *p) {
    --p->RecursionCount;
    p->mutex.unlock();
}
BOOL TryEnterCriticalSection(CRITICAL_SECTION *p) {
    if (!p->mutex.try_lock())
        return FALSE;
    ++p->RecursionCount;
    return TRUE;
}
HANDLE CreateEventW(void *, BOOL m, BOOL initial, const wchar_t *) {
    auto r = std::make_shared<Resource>();
    r->manual = m;
    r->signaled = initial;
    return handle(r);
}
BOOL SetEvent(HANDLE h) {
    auto r = get(h);
    if (!r)
        return fail(EBADF);
    {
        std::lock_guard lock(resourceMutex);
        r->signaled = true;
        r->wake();
    }
    return TRUE;
}
BOOL ResetEvent(HANDLE h) {
    auto r = get(h);
    if (!r)
        return fail(EBADF);
    std::lock_guard lock(resourceMutex);
    r->signaled = false;
    return TRUE;
}
HANDLE CreateSemaphoreW(void *, LONG initial, LONG maximum, const wchar_t *) {
    if (initial < 0 || maximum <= 0 || initial > maximum) {
        fail(EINVAL);
        return nullptr;
    }
    auto r = std::make_shared<Resource>();
    r->kind = Resource::Kind::Semaphore;
    r->count = initial;
    r->maximum = maximum;
    return handle(r);
}
BOOL ReleaseSemaphore(HANDLE h, LONG count, LONG *previous) {
    auto r = get(h);
    if (!r || count < 1)
        return fail(EINVAL);
    {
        std::lock_guard lock(resourceMutex);
        if (r->count + count > r->maximum)
            return fail(EINVAL);
        if (previous)
            *previous = LONG(r->count);
        r->count += count;
        r->wake();
    }
    return TRUE;
}
HANDLE CreateMutexW(void *, BOOL owned, const wchar_t *name) {
    std::lock_guard lock(resourceMutex);
    if (name && *name) {
        auto found = namedMutexes.find(name);
        if (found != namedMutexes.end())
            if (auto existing = found->second.lock()) {
                SetLastError(ERROR_ALREADY_EXISTS);
                return handle(existing);
            }
    }
    auto r = std::make_shared<Resource>();
    r->kind = Resource::Kind::Mutex;
    if (name && *name) {
        const auto path = scratchDirectory() /
                          ("darkrecomp-mutex-" + std::to_string(std::hash<std::wstring>{}(name)));
        r->fd = open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
        if (r->fd < 0) {
            fail(errno);
            return nullptr;
        }
        namedMutexes[name] = r;
    }
    if (owned) {
        if (r->fd >= 0 && flock(r->fd, LOCK_EX)) {
            fail(errno);
            return nullptr;
        }
        r->owner = GetCurrentThreadId();
        r->recursion = 1;
    }
    SetLastError(ERROR_SUCCESS);
    return handle(r);
}
BOOL ReleaseMutex(HANDLE h) {
    auto r = get(h);
    if (!r)
        return fail(EBADF);
    {
        std::lock_guard lock(resourceMutex);
        if (r->owner != GetCurrentThreadId() || !r->recursion)
            return fail(EPERM);
        if (!--r->recursion) {
            r->owner = 0;
            if (r->fd >= 0)
                flock(r->fd, LOCK_UN);
            r->wake();
        }
    }
    return TRUE;
}
DWORD WaitForMultipleObjectsEx(DWORD count, const HANDLE *objects, BOOL all, DWORD ms, BOOL alertable) {
    if (!count || count > 64)
        return WAIT_FAILED;
    std::vector<std::shared_ptr<Resource>> rs;
    for (DWORD i = 0; i < count; ++i) {
        auto r = get(objects[i]);
        if (!r)
            return WAIT_FAILED;
        rs.push_back(r);
    }
    const auto deadline =
        ms == INFINITE ? Clock::time_point::max() : Clock::now() + std::chrono::milliseconds(ms);
    auto own = currentThreadResource();
    std::unique_lock lock(resourceMutex);
    Waiter waiter;
    bool registered = false;
    // Unregister before the lock is released (it is held at every return).
    struct Registration {
        std::vector<std::shared_ptr<Resource>> &objects;
        Resource &own;
        Waiter &waiter;
        bool &registered;
        void remove() {
            if (!registered)
                return;
            auto drop = [&](Resource &r) {
                auto &list = r.waiters;
                if (auto it = std::find(list.begin(), list.end(), &waiter); it != list.end())
                    list.erase(it);
            };
            for (auto &r : objects)
                drop(*r);
            drop(own);
            if (auto it = std::find(blockedWaiters.begin(), blockedWaiters.end(), &waiter);
                it != blockedWaiters.end())
                blockedWaiters.erase(it);
            registered = false;
        }
        ~Registration() { remove(); }
    } registration{rs, *own, waiter, registered};
    for (;;) {
        if (alertable && !own->apcs.empty()) {
            auto apcs = std::move(own->apcs);
            own->apcs.clear();
            registration.remove();
            lock.unlock();
            for (auto [fn, arg] : apcs)
                fn(arg);
            return WAIT_IO_COMPLETION;
        }
        if (all) {
            bool ok = true;
            for (auto &r : rs)
                if (!ready(*r, false)) {
                    ok = false;
                    break;
                }
            if (ok) {
                for (auto &r : rs)
                    ready(*r, true);
                return WAIT_OBJECT_0;
            }
        } else
            for (DWORD i = 0; i < count; ++i)
                if (ready(*rs[i], true))
                    return WAIT_OBJECT_0 + i;
        if (Clock::now() >= deadline)
            return WAIT_TIMEOUT;
        auto until = deadline;
        for (auto &r : rs) {
            if (r->kind == Resource::Kind::Timer)
                until = std::min(until, r->due);
            if (r->kind == Resource::Kind::Mutex && r->fd >= 0)
                until = std::min(until, Clock::now() + std::chrono::milliseconds(2));
        }
        if (!registered) {
            for (auto &r : rs)
                r->waiters.push_back(&waiter);
            own->waiters.push_back(&waiter);
            waiter.tid = pid_t(GetCurrentThreadId());
            waiter.since = Clock::now();
            waiter.infinite = deadline == Clock::time_point::max();
            waiter.objects = &rs;
            blockedWaiters.push_back(&waiter);
            registered = true;
        }
        if (until == Clock::time_point::max())
            waiter.cv.wait(lock);
        else
            waiter.cv.wait_until(lock, until);
    }
}
DWORD WaitForMultipleObjects(DWORD n, const HANDLE *h, BOOL a, DWORD t) {
    return WaitForMultipleObjectsEx(n, h, a, t, FALSE);
}
DWORD WaitForSingleObjectEx(HANDLE h, DWORD t, BOOL a) {
    return WaitForMultipleObjectsEx(1, &h, FALSE, t, a);
}
DWORD WaitForSingleObject(HANDLE h, DWORD t) { return WaitForSingleObjectEx(h, t, FALSE); }
DWORD SleepEx(DWORD ms, BOOL alertable) {
    HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    DWORD r = WaitForSingleObjectEx(event, ms, alertable);
    CloseHandle(event);
    return r == WAIT_IO_COMPLETION ? r : 0;
}
BOOL CloseHandle(HANDLE h) {
    if (!h || h == INVALID_HANDLE_VALUE || h == GetCurrentThread())
        return fail(EBADF);
    delete static_cast<HostHandle *>(h);
    return TRUE;
}
BOOL DuplicateHandle(HANDLE, HANDLE source, HANDLE, HANDLE *out, DWORD, BOOL, DWORD) {
    auto r = get(source);
    if (!r)
        return fail(EBADF);
    *out = handle(r);
    return TRUE;
}
HANDLE CreateThread(void *, size_t stack, LPTHREAD_START_ROUTINE entry, void *arg, DWORD flags, DWORD *id) {
    auto r = std::make_shared<Resource>();
    r->kind = Resource::Kind::Thread;
    r->suspendCount = (flags & CREATE_SUSPENDED) ? 1 : 0;
    r->prepareSuspend();
    struct Start {
        std::shared_ptr<Resource> r;
        LPTHREAD_START_ROUTINE fn;
        void *arg;
    };
    auto *start = new Start{r, entry, arg};
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    // A zero size requests the same 64 MiB the macOS build gives guest threads;
    // the translated PowerPC code needs it, and Android's default is 1 MiB.
    pthread_attr_setstacksize(&attr,
                              std::max(stack ? stack : size_t(64) * 1024 * 1024, size_t(PTHREAD_STACK_MIN)));
    int e = pthread_create(
        &r->thread, &attr,
        [](void *raw) -> void * {
            std::unique_ptr<Start> s(static_cast<Start *>(raw));
            ownThread = s->r;
            {
                std::unique_lock lock(resourceMutex);
                s->r->threadId = GetCurrentThreadId();
                s->r->started = true;
                resourceChanged.notify_all();
                resourceChanged.wait(lock, [&] { return s->r->suspendCount == 0; });
            }
            DWORD result = s->fn(s->arg);
            {
                std::lock_guard lock(resourceMutex);
                s->r->exitCode = result;
                s->r->complete = true;
                s->r->wake();
            }
            ownThread.reset();
            return nullptr;
        },
        start);
    pthread_attr_destroy(&attr);
    if (e) {
        delete start;
        fail(e);
        return nullptr;
    }
    {
        std::unique_lock lock(resourceMutex);
        resourceChanged.wait(lock, [&] { return r->started; });
        if (id)
            *id = r->threadId;
    }
    return handle(r);
}
namespace {
// ANDROID: Linux has no thread_suspend. The suspender (holding resourceMutex,
// so only one suspension is in flight) publishes the target, sends a
// real-time signal and waits for the acknowledgement; the target's handler
// parks on resumeGate until ResumeThread posts it. Only async-signal-safe
// calls are used in the handler. SIGRTMIN+4 stays clear of Bionic's reserved
// real-time signals (SIGRTMIN already skips them) and of the common debugger
// and profiler slots.
int suspendSignal() { return SIGRTMIN + 4; }
std::atomic<Resource *> suspendTarget{nullptr};
void suspendHandler(int, siginfo_t *, void *) {
    const int saved = errno;
    if (Resource *r = suspendTarget.load(std::memory_order_acquire)) {
        sem_post(&r->suspendAck);
        while (sem_wait(&r->resumeGate) != 0 && errno == EINTR) {
        }
    }
    errno = saved;
}
bool installSuspendHandler() {
    static const bool installed = [] {
        struct sigaction action {};
        action.sa_sigaction = suspendHandler;
        action.sa_flags = SA_SIGINFO | SA_RESTART;
        sigfillset(&action.sa_mask);
        return sigaction(suspendSignal(), &action, nullptr) == 0;
    }();
    return installed;
}
} // namespace
DWORD ResumeThread(HANDLE h) {
    auto r = get(h);
    if (!r || r->kind != Resource::Kind::Thread)
        return DWORD(-1);
    std::lock_guard lock(resourceMutex);
    const DWORD previous = r->suspendCount;
    if (previous && !--r->suspendCount) {
        if (r->signalSuspended) {
            if (sem_post(&r->resumeGate) != 0) {
                ++r->suspendCount;
                return DWORD(-1);
            }
            r->signalSuspended = false;
        }
        resourceChanged.notify_all();
    }
    return previous;
}
DWORD SuspendThread(HANDLE h) {
    auto r = get(h);
    if (!r || r->kind != Resource::Kind::Thread)
        return DWORD(-1);
    std::unique_lock lock(resourceMutex);
    const DWORD previous = r->suspendCount;
    if (pthread_equal(r->thread, pthread_self())) {
        // The target cannot be stopped while it owns a runtime lock: its
        // matching ResumeThread needs that same lock. Park cooperatively at
        // this explicit guest boundary, releasing the lock while suspended.
        ++r->suspendCount;
        resourceChanged.wait(lock, [&] { return r->suspendCount == 0; });
        return previous;
    }
    if (!previous) {
        if (!r->started || r->complete || !installSuspendHandler())
            return DWORD(-1);
        r->prepareSuspend();
        suspendTarget.store(r.get(), std::memory_order_release);
        if (pthread_kill(r->thread, suspendSignal()) != 0) {
            suspendTarget.store(nullptr, std::memory_order_release);
            return DWORD(-1);
        }
        while (sem_wait(&r->suspendAck) != 0 && errno == EINTR) {
        }
        suspendTarget.store(nullptr, std::memory_order_release);
        r->signalSuspended = true;
    }
    ++r->suspendCount;
    return previous;
}
BOOL GetExitCodeThread(HANDLE h, DWORD *code) {
    auto r = get(h);
    if (!r)
        return fail(EBADF);
    std::lock_guard lock(resourceMutex);
    *code = r->exitCode;
    return TRUE;
}
namespace {
// ANDROID: Windows priority levels to nice values. Negative nice needs
// RLIMIT_NICE headroom, which Android grants app processes; a refusal is
// logged once and ignored, never reported as failure (SCHED_FIFO is not
// available to apps at all).
int niceFor(int priority) {
    switch (priority) {
    case THREAD_PRIORITY_TIME_CRITICAL:
        return -10;
    case THREAD_PRIORITY_HIGHEST:
        return -8;
    case THREAD_PRIORITY_ABOVE_NORMAL:
        return -4;
    case 0:
        return 0;
    case -1:
        return 4;
    case -2:
        return 8;
    case -15:
        return 10;
    default:
        return std::clamp(-priority * 4, -10, 10);
    }
}
bool threadAffinityOptIn() {
    static const bool enabled = [] {
        const char *value = std::getenv("DARK_ANDROID_THREAD_AFFINITY");
        return value && std::strcmp(value, "1") == 0;
    }();
    return enabled;
}
} // namespace
BOOL SetThreadPriority(HANDLE h, int p) {
    auto r = get(h);
    if (!r)
        return fail(EBADF);
    const pid_t tid = pthread_equal(r->thread, pthread_self()) ? cachedThreadId() : pid_t(r->threadId);
    if (!tid)
        return TRUE;
    if (setpriority(PRIO_PROCESS, id_t(tid), niceFor(p)) != 0) {
        static std::atomic<bool> reported{false};
        if (!reported.exchange(true))
            DarkAndroidLog("[Scheduling] setpriority(nice=%d) refused: %s; thread priorities stay at default",
                           niceFor(p), std::strerror(errno));
    }
    return TRUE;
}
DWORD_PTR SetThreadAffinityMask(HANDLE h, DWORD_PTR mask) {
    auto r = get(h);
    if (!r || !mask) {
        fail(EINVAL);
        return 0;
    }
    auto old = r->affinity;
    r->affinity = mask;
    // ANDROID: the macOS call set an affinity *tag* (a cache-sharing hint),
    // not a CPU pin. A real sched_setaffinity pin to guest processor numbers
    // would land threads on little cores, so it is opt-in
    // (DARK_ANDROID_THREAD_AFFINITY=1) and otherwise only recorded.
    if (threadAffinityOptIn() && r->threadId) {
        cpu_set_t set;
        CPU_ZERO(&set);
        const unsigned online = unsigned(sysconf(_SC_NPROCESSORS_ONLN));
        for (unsigned cpu = 0; cpu < std::min<unsigned>(online, CPU_SETSIZE) && cpu < sizeof(mask) * 8; ++cpu)
            if (mask & (DWORD_PTR(1) << cpu))
                CPU_SET(cpu, &set);
        if (CPU_COUNT(&set))
            sched_setaffinity(pid_t(r->threadId), sizeof(set), &set);
    }
    return old;
}
BOOL GetProcessAffinityMask(HANDLE, DWORD_PTR *a, DWORD_PTR *s) {
    unsigned n = unsigned(sysconf(_SC_NPROCESSORS_ONLN));
    *a = *s = n >= sizeof(uintptr_t) * 8 ? ~uintptr_t(0) : (uintptr_t(1) << n) - 1;
    return TRUE;
}
BOOL GetThreadGroupAffinity(HANDLE h, GROUP_AFFINITY *out) {
    auto r = get(h);
    if (!r)
        return FALSE;
    *out = {r->affinity, 0, {0, 0, 0}};
    return TRUE;
}
BOOL QueryThreadCycleTime(HANDLE h, ULONGLONG *cycles) {
    auto r = get(h);
    if (!r || r->kind != Resource::Kind::Thread || !r->started || r->complete)
        return FALSE;
    // ANDROID: thread_info(THREAD_BASIC_INFO) -> the thread's CPU clock.
    clockid_t clock;
    if (pthread_getcpuclockid(r->thread, &clock) != 0)
        return FALSE;
    timespec t{};
    if (clock_gettime(clock, &t) != 0)
        return FALSE;
    *cycles = uint64_t(t.tv_sec) * 1000000000 + uint64_t(t.tv_nsec);
    return TRUE;
}
DWORD QueueUserAPC(PAPCFUNC fn, HANDLE h, ULONG_PTR arg) {
    auto r = get(h);
    if (!r)
        return 0;
    {
        std::lock_guard lock(resourceMutex);
        r->apcs.emplace_back(fn, arg);
        r->wake();
    }
    return 1;
}
namespace {
// ANDROID: big.LITTLE. /sys/devices/system/cpu/cpuN/cpu_capacity ranks the
// cores; the rank becomes EfficiencyClass (higher = faster, as on Windows)
// so thread_topology.h prefers the big cores. Without the file every core
// reports class 1, exactly as the macOS code did.
std::vector<BYTE> efficiencyClasses(unsigned cpus) {
    std::vector<long> capacity(cpus, -1);
    bool complete = cpus > 0;
    for (unsigned i = 0; i < cpus && complete; ++i) {
        char path[96];
        std::snprintf(path, sizeof path, "/sys/devices/system/cpu/cpu%u/cpu_capacity", i);
        std::ifstream in(path);
        if (!(in >> capacity[i]))
            complete = false;
    }
    std::vector<BYTE> classes(cpus, 1);
    if (!complete)
        return classes;
    std::vector<long> distinct(capacity);
    std::sort(distinct.begin(), distinct.end());
    distinct.erase(std::unique(distinct.begin(), distinct.end()), distinct.end());
    for (unsigned i = 0; i < cpus; ++i)
        classes[i] = BYTE(std::lower_bound(distinct.begin(), distinct.end(), capacity[i]) - distinct.begin());
    return classes;
}
} // namespace
BOOL GetSystemCpuSetInformation(PSYSTEM_CPU_SET_INFORMATION p, ULONG size, ULONG *returned, HANDLE, ULONG) {
    unsigned n = unsigned(sysconf(_SC_NPROCESSORS_ONLN));
    *returned = ULONG(n * sizeof(*p));
    if (!p || size < *returned)
        return fail(ENOBUFS);
    static const std::vector<BYTE> classes = efficiencyClasses(n);
    for (unsigned i = 0; i < n; ++i) {
        p[i] = {};
        p[i].Size = sizeof(*p);
        p[i].Type = CpuSetInformation;
        p[i].CpuSet.Id = i;
        p[i].CpuSet.LogicalProcessorIndex = BYTE(i);
        p[i].CpuSet.CoreIndex = BYTE(i);
        p[i].CpuSet.EfficiencyClass = i < classes.size() ? classes[i] : 1;
    }
    return TRUE;
}
HANDLE CreateWaitableTimerExW(void *, const wchar_t *, DWORD flags, DWORD) {
    auto r = std::make_shared<Resource>();
    r->kind = Resource::Kind::Timer;
    r->manual = flags & CREATE_WAITABLE_TIMER_MANUAL_RESET;
    return handle(r);
}
BOOL SetWaitableTimer(HANDLE h, const LARGE_INTEGER *due, LONG period, void *, void *, BOOL) {
    auto r = get(h);
    if (!r)
        return FALSE;
    int64_t delay;
    if (due->QuadPart <= 0)
        delay = -(due->QuadPart + 1) + 1;
    else {
        FILETIME now;
        GetSystemTimeAsFileTime(&now);
        uint64_t n = (uint64_t(now.dwHighDateTime) << 32) | now.dwLowDateTime;
        delay = due->QuadPart > int64_t(n) ? due->QuadPart - int64_t(n) : 0;
    }
    {
        std::lock_guard lock(resourceMutex);
        r->signaled = false;
        r->due = Clock::now() + std::chrono::nanoseconds(delay * 100);
        r->period = period;
        r->wake();
    }
    return TRUE;
}
BOOL CancelWaitableTimer(HANDLE h) {
    auto r = get(h);
    if (!r)
        return FALSE;
    std::lock_guard lock(resourceMutex);
    r->due = Clock::time_point::max();
    r->signaled = false;
    return TRUE;
}
namespace {
struct Region {
    uintptr_t end, allocation;
    DWORD state, protect;
};
std::shared_mutex memoryMutex;
struct GuestReadSpan {
    uintptr_t begin;
    const Region *region;
};
struct GuestReadLeaseState {
    unsigned depth = 0, spanCount = 0, nextSpan = 0;
    bool cacheTrackedSpans = false;
    std::array<GuestReadSpan, 4> spans{};
};
thread_local GuestReadLeaseState guestReadLease;
std::map<uintptr_t, Region> regions;
std::map<uintptr_t, size_t> reservations;
constexpr size_t guestPage = 4096;
uintptr_t alignDown(uintptr_t p, size_t a) { return p & ~(a - 1); }
uintptr_t alignUp(uintptr_t p, size_t a) { return (p + a - 1) & ~(a - 1); }
// ANDROID: lock-free readability for guest reads. Every render capture read
// took memoryMutex (a mutex inside libc++'s shared_mutex) and searched the
// region map; on the Thor that was a fifth of the game thread. One byte per
// 4 KiB page of the guest reservation says "committed and readable". A reader
// raises its own flag, checks the bytes, copies, lowers the flag; a writer
// that may remove access clears the bytes, then waits for raised flags before
// changing the mapping (Dekker ordering through seq_cst fences).
bool fastGuestReadsEnabled() {
    const char *value = std::getenv("DARK_ANDROID_FAST_GUEST_READS");
    return !value || std::strcmp(value, "0") != 0;
}
// Asymmetric fence: readers use a compiler barrier only and the rare writer
// forces a barrier on every thread with membarrier(2). Without it, readers
// fall back to a full fence, which costs ~11% of the Thor's game thread.
bool membarrierReady = [] {
    constexpr int query = 0, privateExpedited = 1 << 3, registerPrivateExpedited = 1 << 4;
    const long supported = syscall(__NR_membarrier, query, 0);
    return supported > 0 && (supported & privateExpedited) &&
           syscall(__NR_membarrier, registerPrivateExpedited, 0) == 0;
}();
inline void readerFence() noexcept {
    if (membarrierReady)
        std::atomic_signal_fence(std::memory_order_seq_cst);
    else
        std::atomic_thread_fence(std::memory_order_seq_cst);
}
void writerFence() noexcept {
    std::atomic_thread_fence(std::memory_order_seq_cst);
    if (membarrierReady)
        syscall(__NR_membarrier, 1 << 3, 0);
}
std::atomic<uint8_t> *readableTable = nullptr;
uintptr_t readableBegin = 0, readableEnd = 0;
struct alignas(64) ReaderSlot {
    std::atomic<int> active{0};
};
std::mutex readerSlotsMutex;
std::deque<ReaderSlot> readerSlots; // Never shrinks: slots outlive their threads.
std::atomic<size_t> readerSlotCount{0};
ReaderSlot &readerSlot() {
    thread_local ReaderSlot *slot = [] {
        std::lock_guard lock(readerSlotsMutex);
        auto &created = readerSlots.emplace_back();
        readerSlotCount.store(readerSlots.size(), std::memory_order_release);
        return &created;
    }();
    return *slot;
}
bool readableProtection(const Region &r) {
    const auto protection = r.protect & 0xff;
    return r.state == MEM_COMMIT && !(r.protect & (PAGE_NOACCESS | PAGE_GUARD)) &&
           (protection == PAGE_READONLY || protection == PAGE_READWRITE || protection == PAGE_WRITECOPY ||
            protection == PAGE_EXECUTE_READ || protection == PAGE_EXECUTE_READWRITE ||
            protection == PAGE_EXECUTE_WRITECOPY);
}
// Caller holds memoryMutex exclusively. Before access in [begin, end) may shrink.
void revokeReadable(uintptr_t begin, uintptr_t end) {
    if (!readableTable)
        return;
    begin = std::max(begin, readableBegin);
    end = std::min(end, readableEnd);
    if (begin >= end)
        return;
    for (uintptr_t p = alignDown(begin, guestPage); p < end; p += guestPage)
        readableTable[(p - readableBegin) / guestPage].store(0, std::memory_order_relaxed);
    writerFence();
    std::unique_lock lock(readerSlotsMutex);
    for (auto &slot : readerSlots)
        while (slot.active.load(std::memory_order_seq_cst))
            std::this_thread::yield();
}
// Caller holds memoryMutex exclusively. After the mapping for [begin, end) changed.
void publishReadable(uintptr_t begin, uintptr_t end) {
    if (!readableTable)
        return;
    begin = std::max(alignDown(begin, guestPage), readableBegin);
    end = std::min(end, readableEnd);
    for (uintptr_t p = begin; p < end; p += guestPage) {
        auto it = regions.upper_bound(p);
        bool readable = false;
        if (it != regions.begin()) {
            --it;
            // Readable only if one region covers the whole page.
            readable = p + guestPage <= it->second.end && readableProtection(it->second);
        }
        readableTable[(p - readableBegin) / guestPage].store(readable, std::memory_order_release);
    }
}
bool fastGuestRead(uint8_t *base, uint64_t address, void *output, size_t size) noexcept {
    if (!readableTable || !size)
        return false;
    const uint64_t boundary = address < 0xe0000000ull ? 0xe0000000ull : address < 0xfffff000ull ? 0xfffff000ull : 0x100000000ull;
    if (address >= 0x100000000ull || size > boundary - address)
        return false;
    const auto pointer = reinterpret_cast<uintptr_t>(DarkMacGuestPointer(base, uint32_t(address)));
    if (pointer < readableBegin || pointer + size > readableEnd)
        return false;
    const size_t first = (pointer - readableBegin) / guestPage, last = (pointer + size - 1 - readableBegin) / guestPage;
    if (guestReadLease.depth) {
        // The lease holds memoryMutex shared: no writer can change mappings.
        for (size_t page = first; page <= last; ++page)
            if (!readableTable[page].load(std::memory_order_relaxed))
                return false;
        std::memcpy(output, reinterpret_cast<const void *>(pointer), size);
        return true;
    }
    auto &slot = readerSlot();
    slot.active.store(1, std::memory_order_relaxed);
    readerFence();
    for (size_t page = first; page <= last; ++page)
        if (!readableTable[page].load(std::memory_order_relaxed)) {
            slot.active.store(0, std::memory_order_release);
            return false;
        }
    std::memcpy(output, reinterpret_cast<const void *>(pointer), size);
    slot.active.store(0, std::memory_order_release);
    return true;
}
int posixProtection(DWORD p) {
    if (p & PAGE_NOACCESS)
        return PROT_NONE;
    int r = PROT_READ;
    if (p & (PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY))
        r |= PROT_WRITE;
    if (p & (PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY))
        r |= PROT_EXEC;
    return r;
}
void splitRegion(uintptr_t at) {
    auto it = regions.upper_bound(at);
    if (it == regions.begin())
        return;
    --it;
    if (at > it->first && at < it->second.end) {
        auto copy = it->second;
        it->second.end = at;
        regions.emplace(at, copy);
    }
}
bool updateMemory(uintptr_t begin, uintptr_t end, DWORD state, DWORD protect) {
    splitRegion(begin);
    splitRegion(end);
    auto it = regions.lower_bound(begin);
    if (it == regions.end() || it->first != begin)
        return false;
    uintptr_t cursor = begin;
    for (; it != regions.end() && it->first < end; ++it) {
        if (it->first != cursor)
            return false;
        it->second.state = state;
        it->second.protect = protect;
        cursor = it->second.end;
    }
    return cursor == end;
}
BOOL applyHostProtection(uintptr_t begin, uintptr_t end) {
    const size_t page = size_t(getpagesize());
    for (auto p = alignDown(begin, page), last = alignUp(end, page); p < last; p += page) {
        int protection = 0;
        auto it = regions.upper_bound(p);
        if (it != regions.begin())
            --it;
        for (; it != regions.end() && it->first < p + page; ++it)
            if (it->second.end > p && it->second.state == MEM_COMMIT)
                protection |= posixProtection(it->second.protect);
        if (mprotect(reinterpret_cast<void *>(p), page, protection))
            return fail(errno);
    }
    return TRUE;
}
// ANDROID: mach_vm_region stand-in for memory the shim does not track.
// /proc/self/maps is sorted by address; the first line past `at` ends the scan.
bool queryHostMapping(uintptr_t at, uintptr_t &begin, uintptr_t &end, DWORD &protect) {
    FILE *maps = std::fopen("/proc/self/maps", "re");
    if (!maps)
        return false;
    bool found = false;
    char line[512];
    while (std::fgets(line, sizeof line, maps)) {
        unsigned long long s = 0, e = 0;
        char perms[8]{};
        if (std::sscanf(line, "%llx-%llx %7s", &s, &e, perms) != 3)
            continue;
        if (at < s)
            break;
        if (at >= e)
            continue;
        begin = uintptr_t(s);
        end = uintptr_t(e);
        protect = perms[1] == 'w' ? PAGE_READWRITE : perms[0] == 'r' ? PAGE_READONLY : PAGE_NOACCESS;
        found = true;
        break;
    }
    std::fclose(maps);
    return found;
}
// ANDROID: mach_vm_read_overwrite stand-in. process_vm_readv on our own pid
// returns EFAULT instead of faulting when a page is unmapped or PROT_NONE,
// and Android's app seccomp policy allows it. If a kernel or policy refuses
// the syscall, pread on /proc/self/mem gives the same fault-safe semantics.
bool faultSafeCopy(void *destination, uintptr_t source, size_t count) noexcept {
    iovec local{destination, count}, remote{reinterpret_cast<void *>(source), count};
    const ssize_t copied = process_vm_readv(getpid(), &local, 1, &remote, 1, 0);
    if (copied == ssize_t(count))
        return true;
    if (copied >= 0 || (errno != ENOSYS && errno != EPERM))
        return false;
    static const int memory = open("/proc/self/mem", O_RDONLY | O_CLOEXEC);
    if (memory < 0)
        return false;
    size_t done = 0;
    while (done < count) {
        const ssize_t n =
            pread(memory, static_cast<uint8_t *>(destination) + done, count - done, off_t(source + done));
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            return false;
        done += size_t(n);
    }
    return true;
}
} // namespace
DarkMacGuestMemoryReadLease::DarkMacGuestMemoryReadLease(bool enabled, bool cacheTrackedSpans) {
    if (!enabled)
        return;
    if (!guestReadLease.depth) {
        memoryMutex.lock_shared();
        guestReadLease.spanCount = guestReadLease.nextSpan = 0;
        guestReadLease.cacheTrackedSpans = cacheTrackedSpans;
    }
    ++guestReadLease.depth;
    owner_ = &guestReadLease;
}
DarkMacGuestMemoryReadLease::~DarkMacGuestMemoryReadLease() noexcept {
    if (!owner_)
        return;
    // A lease cannot transfer its lock to another thread, even indirectly
    // through heap ownership. Diagnose misuse instead of unlocking its mutex.
    if (owner_ != &guestReadLease || !guestReadLease.depth)
        std::terminate();
    if (!--guestReadLease.depth) {
        // Invalidate every node reference before an exclusive writer can
        // split, change or erase it. Nothing is cached between outer leases.
        if (guestReadLease.cacheTrackedSpans)
            guestReadLease.spans = {};
        guestReadLease.spanCount = guestReadLease.nextSpan = 0;
        guestReadLease.cacheTrackedSpans = false;
        memoryMutex.unlock_shared();
    }
}
bool DarkMacBatchGuestReadsEnabled() noexcept {
    static const bool enabled = [] {
        const char *value = std::getenv("DARK_MAC_BATCH_GUEST_READS");
        return value && std::strcmp(value, "1") == 0;
    }();
    return enabled;
}
bool DarkMacGuestReadSpanCacheEnabled() noexcept {
    static const bool enabled = [] {
        const char *value = std::getenv("DARK_MAC_GUEST_READ_SPAN_CACHE");
        return value && std::strcmp(value, "1") == 0;
    }();
    return enabled;
}
unsigned DarkMacGuestReadCachedSpanCount() noexcept {
    return guestReadLease.depth ? guestReadLease.spanCount : 0;
}
bool DarkMacExtraMetadataLeasesEnabled() noexcept {
    static const bool enabled = [] {
        const char *value = std::getenv("DARK_MAC_EXTRA_METADATA_LEASES");
        return value && std::strcmp(value, "1") == 0 && DarkMacBatchGuestReadsEnabled();
    }();
    return enabled;
}
bool DarkMacStoredDrawIntoEnabled() noexcept {
    static const bool enabled = [] {
        const char *value = std::getenv("DARK_MAC_STORED_DRAW_INTO");
        return value && std::strcmp(value, "1") == 0;
    }();
    return enabled;
}
bool DarkMacFixedSmallGuestCopiesEnabled() noexcept {
    static const bool enabled = [] {
        const char *value = std::getenv("DARK_MAC_FIXED_SMALL_GUEST_COPIES");
        return value && std::strcmp(value, "1") == 0;
    }();
    return enabled;
}
bool DarkMacCachedFullReadWrapperEnabled() noexcept {
    static const bool enabled = [] {
        const char *value = std::getenv("DARK_MAC_CACHED_FULL_READ_WRAPPER");
        return value && std::strcmp(value, "1") == 0;
    }();
    return enabled;
}
void *VirtualAlloc(void *pointer, size_t bytes, DWORD flags, DWORD protection) {
    if (!bytes)
        return nullptr;
    std::lock_guard lock(memoryMutex);
    uintptr_t begin = alignDown(uintptr_t(pointer), guestPage),
              end = alignUp(uintptr_t(pointer) + bytes, guestPage);
    if (flags & MEM_RESERVE) {
        size_t size = pointer ? end - begin : alignUp(bytes, size_t(getpagesize()));
        // ANDROID: MAP_NORESERVE keeps the 4 GiB PROT_NONE guest reservation
        // out of the overcommit accounting; commits mprotect pages in later.
        const int mapFlags = MAP_PRIVATE | MAP_ANONYMOUS | ((flags & MEM_COMMIT) ? 0 : MAP_NORESERVE);
        void *p = mmap(pointer, size, (flags & MEM_COMMIT) ? posixProtection(protection) : PROT_NONE,
                       mapFlags, -1, 0);
        if (p == MAP_FAILED) {
            fail(errno);
            return nullptr;
        }
        begin = uintptr_t(p);
        end = begin + size;
        regions[begin] = {end, begin, (flags & MEM_COMMIT) ? MEM_COMMIT : MEM_RESERVE,
                          (flags & MEM_COMMIT) ? protection : PAGE_NOACCESS};
        reservations[begin] = size;
        if (!readableTable && size >= (size_t(1) << 32) && fastGuestReadsEnabled()) {
            // The guest address space: readers start using the table only once
            // its bounds are set, and it lives as long as the process.
            readableTable = new std::atomic<uint8_t>[size / guestPage]();
            readableBegin = begin;
            readableEnd = end;
        }
        publishReadable(begin, end);
        return p;
    }
    revokeReadable(begin, end);
    struct Publish {
        uintptr_t b, e;
        ~Publish() { publishReadable(b, e); }
    } publish{begin, end};
    if (!(flags & MEM_COMMIT) || !pointer || !updateMemory(begin, end, MEM_COMMIT, protection))
        return nullptr;
    if (!applyHostProtection(begin, end))
        return nullptr;
    return pointer;
}
BOOL VirtualFree(void *p, size_t bytes, DWORD flags) {
    std::lock_guard lock(memoryMutex);
    uintptr_t begin = uintptr_t(p);
    if (flags & MEM_RELEASE) {
        auto found = reservations.find(begin);
        if (found == reservations.end())
            return fail(EINVAL);
        revokeReadable(begin, begin + found->second);
        if (munmap(p, found->second))
            return fail(errno);
        const uintptr_t end = begin + found->second;
        for (auto it = regions.lower_bound(begin); it != regions.end() && it->first < end;)
            it = regions.erase(it);
        reservations.erase(found);
        return TRUE;
    }
    uintptr_t end = alignUp(begin + bytes, guestPage);
    begin = alignDown(begin, guestPage);
    revokeReadable(begin, end);
    struct Publish {
        uintptr_t b, e;
        ~Publish() { publishReadable(b, e); }
    } publish{begin, end};
    if (!(flags & MEM_DECOMMIT) || !updateMemory(begin, end, MEM_RESERVE, PAGE_NOACCESS))
        return fail(EINVAL);
    return applyHostProtection(begin, end);
}
BOOL VirtualProtect(void *p, size_t bytes, DWORD protection, DWORD *previous) {
    if (!p || !bytes)
        return fail(EINVAL);
    std::lock_guard lock(memoryMutex);
    uintptr_t begin = alignDown(uintptr_t(p), guestPage), end = alignUp(uintptr_t(p) + bytes, guestPage);
    auto it = regions.upper_bound(begin);
    if (it == regions.begin())
        return fail(EINVAL);
    --it;
    if (it->second.end <= begin)
        return fail(EINVAL);
    if (previous)
        *previous = it->second.protect;
    revokeReadable(begin, end);
    struct Publish {
        uintptr_t b, e;
        ~Publish() { publishReadable(b, e); }
    } publish{begin, end};
    if (!updateMemory(begin, end, MEM_COMMIT, protection))
        return fail(EINVAL);
    return applyHostProtection(begin, end);
}
size_t VirtualQuery(const void *p, MEMORY_BASIC_INFORMATION *out, size_t size) {
    if (!out || size < sizeof(*out))
        return 0;
    uintptr_t at = uintptr_t(p);
    {
        std::shared_lock lock(memoryMutex, std::defer_lock);
        if (!guestReadLease.depth)
            lock.lock();
        auto it = regions.upper_bound(at);
        if (it != regions.begin()) {
            --it;
            if (it->second.end > at) {
                uintptr_t first = it->first, last = it->second.end;
                const auto r = it->second;
                auto next = std::next(it);
                while (next != regions.end() && next->first == last &&
                       next->second.allocation == r.allocation && next->second.state == r.state &&
                       next->second.protect == r.protect) {
                    last = next->second.end;
                    ++next;
                }
                *out = {reinterpret_cast<void *>(first),
                        reinterpret_cast<void *>(r.allocation),
                        PAGE_NOACCESS,
                        last - first,
                        r.state,
                        r.protect,
                        MEM_PRIVATE};
                return sizeof(*out);
            }
        }
    }
    uintptr_t begin = 0, end = 0;
    DWORD protect = PAGE_NOACCESS;
    if (!queryHostMapping(at, begin, end, protect))
        return 0;
    *out = {reinterpret_cast<void *>(begin),
            reinterpret_cast<void *>(begin),
            protect,
            size_t(end - begin),
            MEM_COMMIT,
            protect,
            MEM_PRIVATE};
    return sizeof(*out);
}
namespace {
__attribute__((noinline)) bool readGuestMemoryGeneric(uint8_t *base, uint64_t address, void *output, size_t size) noexcept {
    constexpr uint64_t guestEnd = 0x100000000ull;
    if (!base || !output || address >= guestEnd || size > guestEnd - address)
        return false;
    auto *destination = static_cast<uint8_t *>(output);
    const bool fixedSmallCopies = DarkMacFixedSmallGuestCopiesEnabled();
    // Every change to our logical protections and their host VM mappings takes
    // the exclusive lock. Keep it shared from validation through the copy, so
    // a concurrent protect/decommit/release cannot invalidate a checked page.
    // Readers can copy independent snapshots concurrently.
    std::shared_lock lock(memoryMutex, std::defer_lock);
    if (!guestReadLease.depth)
        lock.lock();
    const bool cacheSpans = guestReadLease.depth && guestReadLease.cacheTrackedSpans;
    while (size) {
        // At FFFFF000 the biased E view ends and identity addressing resumes.
        // A read crossing either edge must translate each side independently.
        const uint64_t boundary = address < 0xe0000000ull   ? 0xe0000000ull
                                  : address < 0xfffff000ull ? 0xfffff000ull
                                                           : guestEnd;
        const auto *input = DarkMacGuestPointer(base, uint32_t(address));
        const auto pointer = reinterpret_cast<uintptr_t>(input);
        size_t count = std::min(size, size_t(boundary - address));
        const Region *tracked = nullptr;
        if (cacheSpans) {
            // Canonical host intervals preserve independently protected C
            // aliases. E has already received its original A-view bias above.
            for (unsigned i = 0; i < guestReadLease.spanCount; ++i) {
                const auto &span = guestReadLease.spans[i];
                if (pointer >= span.begin && pointer < span.region->end) {
                    tracked = span.region;
                    break;
                }
            }
        }
        auto next = regions.end();
        uintptr_t trackedBegin = 0;
        const bool cached = tracked != nullptr;
        if (!tracked) {
            next = regions.upper_bound(pointer);
            auto region = next;
            if (region != regions.begin()) {
                --region;
                if (pointer < region->second.end) {
                    tracked = &region->second;
                    trackedBegin = region->first;
                }
            }
        }
        if (tracked) {
            const auto &r = *tracked;
            const auto protection = r.protect & 0xff;
            if (r.state != MEM_COMMIT || (r.protect & (PAGE_NOACCESS | PAGE_GUARD)) ||
                (protection != PAGE_READONLY && protection != PAGE_READWRITE &&
                 protection != PAGE_WRITECOPY && protection != PAGE_EXECUTE_READ &&
                 protection != PAGE_EXECUTE_READWRITE && protection != PAGE_EXECUTE_WRITECOPY))
                return false;
            if (cacheSpans && !cached) {
                // Cache one exact immutable map node only after its normal
                // readability predicate succeeds. Repeat that predicate on
                // hits too; never merge adjacent nodes or cache a fallback.
                unsigned slot;
                if (guestReadLease.spanCount < guestReadLease.spans.size())
                    slot = guestReadLease.spanCount++;
                else {
                    slot = guestReadLease.nextSpan;
                    guestReadLease.nextSpan = (slot + 1) % guestReadLease.spans.size();
                }
                guestReadLease.spans[slot] = {trackedBegin, tracked};
            }
            // Inspect only the intervals touched by this read. VirtualQuery's
            // forward scan of all equivalent intervals is unnecessary here.
            count = std::min(count, size_t(r.end - pointer));
            if (fixedSmallCopies) {
                // Both pointers may be unaligned. Constant-sized memcpy keeps
                // byte/alias semantics while allowing native load/store pairs.
                // This dispatch follows every original per-segment guard.
                switch (count) {
                case 1: std::memcpy(destination, input, 1); break;
                case 2: std::memcpy(destination, input, 2); break;
                case 4: std::memcpy(destination, input, 4); break;
                case 8: std::memcpy(destination, input, 8); break;
                default: std::memcpy(destination, input, count); break;
                }
            } else
                std::memcpy(destination, input, count);
        } else {
            // Tests and auxiliary callers can supply ordinary host storage.
            // Its lifetime is not governed by memoryMutex, so retain the
            // kernel's fault-safe copy. Stop before any tracked interval to
            // preserve its finer 4 KiB logical protections on 16 KiB host pages.
            if (next != regions.end())
                count = std::min(count, size_t(next->first - pointer));
            if (!faultSafeCopy(destination, pointer, count))
                return false;
        }
        address += count;
        destination += count;
        size -= count;
    }
    return true;
}
} // namespace

bool DarkMacReadGuestMemory(uint8_t *base, uint64_t address, void *output, size_t size) noexcept {
    if (output && fastGuestRead(base, address, output, size))
        return true;
    if (!DarkMacCachedFullReadWrapperEnabled())
        return readGuestMemoryGeneric(base, address, output, size);
    constexpr uint64_t guestEnd = 0x100000000ull;
    // Eligibility never changes output or cache state. Even invalid/empty
    // requests delegate, preserving the original generic error/lock behavior.
    if (!base || !output || address >= guestEnd || !size || size > guestEnd - address)
        return readGuestMemoryGeneric(base, address, output, size);
    const auto &lease = guestReadLease;
    if (!lease.depth || !lease.cacheTrackedSpans || !lease.spanCount)
        return readGuestMemoryGeneric(base, address, output, size);
    const uint64_t boundary = address < 0xe0000000ull   ? 0xe0000000ull
                              : address < 0xfffff000ull ? 0xfffff000ull
                                                       : guestEnd;
    if (size > boundary - address)
        return readGuestMemoryGeneric(base, address, output, size);
    const auto *input = DarkMacGuestPointer(base, uint32_t(address));
    const auto pointer = reinterpret_cast<uintptr_t>(input);
    for (unsigned i = 0; i < lease.spanCount; ++i) {
        const auto &span = lease.spans[i];
        if (pointer < span.begin || pointer >= span.region->end)
            continue;
        const auto &r = *span.region;
        if (size > r.end - pointer)
            break;
        // Repeat the generic readability predicate on every hit. The outer
        // lease keeps the exact map node alive; it does not cache guest bytes.
        const auto protection = r.protect & 0xff;
        if (r.state != MEM_COMMIT || (r.protect & (PAGE_NOACCESS | PAGE_GUARD)) ||
            (protection != PAGE_READONLY && protection != PAGE_READWRITE &&
             protection != PAGE_WRITECOPY && protection != PAGE_EXECUTE_READ &&
             protection != PAGE_EXECUTE_READWRITE && protection != PAGE_EXECUTE_WRITECOPY))
            break;
        // Keep this an ordinary fresh copy. The independent small-copy
        // experiment's width dispatch remains in the preserved generic body.
        std::memcpy(output, input, size);
        return true;
    }
    // Partial/missing spans retain generic segment ordering, including bytes
    // copied before a later guard failure and the untracked fault-safe fallback.
    return readGuestMemoryGeneric(base, address, output, size);
}
BOOL K32QueryWorkingSetEx(HANDLE, void *p, DWORD bytes) {
    auto *entries = static_cast<PSAPI_WORKING_SET_EX_INFORMATION *>(p);
    for (size_t i = 0; i < bytes / sizeof(*entries); ++i) {
        MEMORY_BASIC_INFORMATION info{};
        entries[i].VirtualAttributes = {};
        if (VirtualQuery(entries[i].VirtualAddress, &info, sizeof(info))) {
            entries[i].VirtualAttributes.Valid = info.State == MEM_COMMIT;
            entries[i].VirtualAttributes.Win32Protection = info.Protect;
        }
    }
    return TRUE;
}
DWORD GetFileAttributesW(const char *path) {
    struct stat s{};
    if (lstat(nativePath(path).c_str(), &s)) {
        fail(errno);
        return INVALID_FILE_ATTRIBUTES;
    }
    return attributes(s);
}
DWORD GetFileAttributesW(const wchar_t *path) { return GetFileAttributesW(DarkMacUtf8(path).c_str()); }
HANDLE CreateFileW(const char *p, DWORD access, DWORD sharing, void *, DWORD disposition, DWORD flags,
                   HANDLE) {
    bool write = access & (GENERIC_WRITE | GENERIC_ALL | FILE_WRITE_DATA | FILE_APPEND_DATA);
    int f = write ? ((access & (GENERIC_READ | GENERIC_ALL | FILE_READ_DATA)) ? O_RDWR : O_WRONLY) : O_RDONLY;
    switch (disposition) {
    case CREATE_NEW:
        f |= O_CREAT | O_EXCL;
        break;
    case CREATE_ALWAYS:
        f |= O_CREAT | O_TRUNC;
        break;
    case OPEN_ALWAYS:
        f |= O_CREAT;
        break;
    case TRUNCATE_EXISTING:
        f |= O_TRUNC;
        break;
    case OPEN_EXISTING:
        break;
    default:
        fail(EINVAL);
        return INVALID_HANDLE_VALUE;
    }
    if (flags & FILE_FLAG_OPEN_REPARSE_POINT)
        f |= O_NOFOLLOW;
    NTSTATUS status;
    auto r = openFile(nativePath(p), access, sharing, f, 0600, flags & FILE_FLAG_DELETE_ON_CLOSE, status);
    if (!r)
        return INVALID_HANDLE_VALUE;
    if (flags & FILE_FLAG_SEQUENTIAL_SCAN)
        posix_fadvise(r->fd, 0, 0, POSIX_FADV_SEQUENTIAL);
    return handle(r);
}
HANDLE CreateFileW(const wchar_t *p, DWORD a, DWORD s, void *x, DWORD d, DWORD f, HANDLE t) {
    return CreateFileW(DarkMacUtf8(p).c_str(), a, s, x, d, f, t);
}
BOOL ReadFile(HANDLE h, void *p, DWORD n, DWORD *done, void *) {
    auto r = get(h);
    if (!r || r->fd < 0)
        return fail(EBADF);
    ssize_t count;
    do {
        count = read(r->fd, p, n);
    } while (count < 0 && errno == EINTR);
    if (count < 0)
        return fail(errno);
    if (done)
        *done = DWORD(count);
    return TRUE;
}
BOOL WriteFile(HANDLE h, const void *p, DWORD n, DWORD *done, void *) {
    auto r = get(h);
    if (!r || r->fd < 0)
        return fail(EBADF);
    size_t total = 0;
    while (total < n) {
        ssize_t count = write(r->fd, static_cast<const uint8_t *>(p) + total, n - total);
        if (count < 0 && errno == EINTR)
            continue;
        if (count <= 0)
            return fail(errno);
        total += size_t(count);
    }
    if (done)
        *done = DWORD(total);
    return TRUE;
}
BOOL FlushFileBuffers(HANDLE h) {
    auto r = get(h);
    return r && r->fd >= 0 && fsync(r->fd) == 0 ? TRUE : fail(errno);
}
BOOL SetFilePointerEx(HANDLE h, LARGE_INTEGER offset, LARGE_INTEGER *result, DWORD origin) {
    auto r = get(h);
    if (!r || origin > 2)
        return fail(EINVAL);
    auto p = lseek(r->fd, offset.QuadPart,
                   origin == FILE_BEGIN     ? SEEK_SET
                   : origin == FILE_CURRENT ? SEEK_CUR
                                            : SEEK_END);
    if (p < 0)
        return fail(errno);
    if (result)
        result->QuadPart = p;
    return TRUE;
}
BOOL SetEndOfFile(HANDLE h) {
    auto r = get(h);
    if (!r)
        return fail(EBADF);
    off_t at = lseek(r->fd, 0, SEEK_CUR);
    return at >= 0 && ftruncate(r->fd, at) == 0 ? TRUE : fail(errno);
}
BOOL GetFileInformationByHandle(HANDLE h, BY_HANDLE_FILE_INFORMATION *out) {
    auto r = get(h);
    struct stat s;
    if (!r || fstat(r->fd, &s))
        return fail(errno);
    *out = {};
    out->dwFileAttributes = attributes(s);
    setFileTime(out->ftCreationTime, fileTicks(birthTime(s)));
    setFileTime(out->ftLastAccessTime, fileTicks(s.st_atim));
    setFileTime(out->ftLastWriteTime, fileTicks(s.st_mtim));
    out->nFileSizeHigh = DWORD(uint64_t(s.st_size) >> 32);
    out->nFileSizeLow = DWORD(s.st_size);
    out->nNumberOfLinks = DWORD(s.st_nlink);
    out->nFileIndexHigh = DWORD(uint64_t(s.st_ino) >> 32);
    out->nFileIndexLow = DWORD(s.st_ino);
    out->dwVolumeSerialNumber = DWORD(s.st_dev);
    return TRUE;
}
BOOL DeleteFileW(const char *p) { return unlink(nativePath(p).c_str()) == 0 ? TRUE : fail(errno); }
BOOL DeleteFileW(const wchar_t *p) { return DeleteFileW(DarkMacUtf8(p).c_str()); }
BOOL MoveFileExW(const wchar_t *source, const char *dest, DWORD flags) {
    auto src = nativePath(source), dst = nativePath(dest);
    if (!(flags & MOVEFILE_REPLACE_EXISTING)) {
        if (link(src.c_str(), dst.c_str()))
            return fail(errno);
        if (unlink(src.c_str())) {
            int e = errno;
            unlink(dst.c_str());
            return fail(e);
        }
        return TRUE;
    }
    return rename(src.c_str(), dst.c_str()) == 0 ? TRUE : fail(errno);
}
BOOL MoveFileExW(const wchar_t *s, const wchar_t *d, DWORD f) {
    return MoveFileExW(s, DarkMacUtf8(d).c_str(), f);
}
BOOL DeviceIoControl(HANDLE h, DWORD command, void *, DWORD, void *, DWORD, DWORD *count, void *) {
    if (command != 0x900c4)
        return fail(ENOTSUP);
    auto r = get(h);
    if (!r || r->fd < 0)
        return fail(EBADF);
    if (count)
        *count = 0;
    return TRUE;
} // ext4/f2fs files are sparse by default, so FSCTL_SET_SPARSE is a no-op.
void GetSystemTimeAsFileTime(FILETIME *out) {
    timespec t{};
    clock_gettime(CLOCK_REALTIME, &t);
    setFileTime(*out, fileTicks(t));
}
BOOL FileTimeToSystemTime(const FILETIME *in, SYSTEMTIME *out) {
    uint64_t ticks = (uint64_t(in->dwHighDateTime) << 32) | in->dwLowDateTime;
    if (ticks < windowsEpoch)
        return FALSE;
    time_t seconds = time_t((ticks - windowsEpoch) / 10000000);
    tm t{};
    if (!gmtime_r(&seconds, &t))
        return FALSE;
    *out = {WORD(t.tm_year + 1900), WORD(t.tm_mon + 1), WORD(t.tm_wday), WORD(t.tm_mday),
            WORD(t.tm_hour),        WORD(t.tm_min),     WORD(t.tm_sec),  WORD((ticks % 10000000) / 10000)};
    return TRUE;
}
BOOL SystemTimeToFileTime(const SYSTEMTIME *in, FILETIME *out) {
    if (in->wYear < 1601 || in->wMonth < 1 || in->wMonth > 12 || in->wDay < 1 || in->wDay > 31 ||
        in->wHour > 23 || in->wMinute > 59 || in->wSecond > 59 || in->wMilliseconds > 999)
        return FALSE;
    tm t{};
    t.tm_year = in->wYear - 1900;
    t.tm_mon = in->wMonth - 1;
    t.tm_mday = in->wDay;
    t.tm_hour = in->wHour;
    t.tm_min = in->wMinute;
    t.tm_sec = in->wSecond;
    time_t seconds = timegm(&t);
    if (t.tm_year != in->wYear - 1900 || t.tm_mon != in->wMonth - 1 || t.tm_mday != in->wDay)
        return FALSE;
    uint64_t ticks = uint64_t(int64_t(seconds) + 11644473600ll) * 10000000 + in->wMilliseconds * 10000;
    setFileTime(*out, ticks);
    return TRUE;
}
DWORD GetTimeZoneInformation(TIME_ZONE_INFORMATION *out) {
    *out = {};
    time_t now = time(nullptr);
    tm local{};
    localtime_r(&now, &local);
    out->Bias = LONG(-local.tm_gmtoff / 60);
    const auto name = DarkMacWide(local.tm_zone ? local.tm_zone : "Local");
    wcsncpy(out->StandardName, name.c_str(), 31);
    wcsncpy(out->DaylightName, name.c_str(), 31);
    return local.tm_isdst ? 2 : 1;
}
DWORD GetDynamicTimeZoneInformation(DYNAMIC_TIME_ZONE_INFORMATION *out) {
    *out = {};
    return GetTimeZoneInformation(out);
}
WORD GetUserDefaultUILanguage() {
    // ANDROID: NSLocale.preferredLanguages -> the persist.sys.locale system
    // property (BCP 47, e.g. "fr-CA"), then LANG. The return values are the
    // primary language ids the macOS code returned (9 == English).
    std::string locale;
#if defined(__ANDROID__)
    char value[PROP_VALUE_MAX]{};
    if (__system_property_get("persist.sys.locale", value) > 0)
        locale = value;
#endif
    if (locale.empty())
        if (const char *lang = std::getenv("LANG"); lang && *lang)
            locale = lang;
    return locale.starts_with("fr")   ? LANG_FRENCH
           : locale.starts_with("de") ? LANG_GERMAN
           : locale.starts_with("it") ? LANG_ITALIAN
           : locale.starts_with("es") ? LANG_SPANISH
                                      : 9;
}
DWORD GetModuleFileNameW(HMODULE, wchar_t *out, DWORD size) {
    // ANDROID: _NSGetExecutablePath -> the app-provided module path, else
    // readlink(/proc/self/exe). Inside an APK the latter is app_process64, so
    // the NativeActivity must call DarkAndroidSetModulePath first.
    std::string path;
    {
        std::lock_guard lock(pathMutex);
        path = modulePathOverride;
    }
    if (path.empty()) {
        char buffer[PATH_MAX]{};
        const ssize_t n = readlink("/proc/self/exe", buffer, sizeof buffer - 1);
        if (n <= 0)
            return 0;
        path.assign(buffer, size_t(n));
    }
    auto wide = DarkMacWide(path.c_str());
    if (!size)
        return 0;
    size_t n = std::min(wide.size(), size_t(size - 1));
    wmemcpy(out, wide.c_str(), n);
    out[n] = 0;
    return DWORD(n);
}
HMODULE GetModuleHandleW(const wchar_t *) { return reinterpret_cast<void *>(1); }
HMODULE LoadLibraryExW(const wchar_t *p, HANDLE, DWORD) {
    return dlopen(DarkMacUtf8(p).c_str(), RTLD_LAZY | RTLD_LOCAL);
}
BOOL FreeLibrary(HMODULE h) { return h && h != reinterpret_cast<void *>(1) ? dlclose(h) == 0 : TRUE; }
int MultiByteToWideChar(UINT, DWORD, const char *p, int n, wchar_t *out, int capacity) {
    if (!p)
        return 0;
    bool terminated = n < 0;
    std::string source(p, n < 0 ? strlen(p) : size_t(n));
    std::wstring wide;
    try {
        wide = DarkMacWide(source.c_str());
    } catch (...) {
        return 0;
    }
    if (terminated)
        wide.push_back(0);
    if (!out)
        return int(wide.size());
    if (capacity < int(wide.size()))
        return 0;
    wmemcpy(out, wide.data(), wide.size());
    return int(wide.size());
}
int WideCharToMultiByte(UINT, DWORD, const wchar_t *p, int n, char *out, int capacity, const char *, BOOL *) {
    if (!p)
        return 0;
    bool terminated = n < 0;
    std::wstring source(p, n < 0 ? wcslen(p) : size_t(n));
    std::string text;
    try {
        text = DarkMacUtf8(source.c_str());
    } catch (...) {
        return 0;
    }
    if (terminated)
        text.push_back(0);
    if (!out)
        return int(text.size());
    if (capacity < int(text.size()))
        return 0;
    memcpy(out, text.data(), text.size());
    return int(text.size());
}
DWORD GetEnvironmentVariableA(const char *name, char *out, DWORD size) {
    const char *p = getenv(name);
    if (!p)
        return 0;
    size_t n = strlen(p);
    if (n >= size)
        return DWORD(n + 1);
    if (out)
        memcpy(out, p, n + 1);
    return DWORD(n);
}
DWORD GetEnvironmentVariableW(const wchar_t *name, wchar_t *out, DWORD size) {
    const char *p = getenv(DarkMacUtf8(name).c_str());
    if (!p)
        return 0;
    auto wide = DarkMacWide(p);
    if (wide.size() >= size)
        return DWORD(wide.size() + 1);
    if (out)
        wmemcpy(out, wide.c_str(), wide.size() + 1);
    return DWORD(wide.size());
}
wchar_t *_wgetenv(const wchar_t *name) {
    thread_local std::wstring result;
    auto p = getenv(DarkMacUtf8(name).c_str());
    if (!p)
        return nullptr;
    result = DarkMacWide(p);
    return result.data();
}
namespace {
std::mutex profileMutex;
using Profile = std::map<std::wstring, std::map<std::wstring, std::wstring>>;
Profile readProfile(const std::string &file) {
    Profile p;
    std::ifstream in(file);
    std::string line;
    std::wstring section;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        if (line.empty() || line[0] == ';' || line[0] == '#')
            continue;
        if (line.front() == '[' && line.back() == ']') {
            section = DarkMacWide(line.substr(1, line.size() - 2).c_str());
            continue;
        }
        auto at = line.find('=');
        if (at != std::string::npos)
            p[section][DarkMacWide(line.substr(0, at).c_str())] = DarkMacWide(line.substr(at + 1).c_str());
    }
    return p;
}
} // namespace
DWORD GetPrivateProfileStringW(const wchar_t *section, const wchar_t *key, const wchar_t *fallback,
                               wchar_t *out, DWORD size, const char *file) {
    if (!size)
        return 0;
    std::lock_guard lock(profileMutex);
    auto p = readProfile(nativePath(file));
    auto s = p.find(section ? section : L"");
    std::wstring v = fallback ? fallback : L"";
    if (s != p.end()) {
        auto k = s->second.find(key ? key : L"");
        if (k != s->second.end())
            v = k->second;
    }
    size_t n = std::min(v.size(), size_t(size - 1));
    wmemcpy(out, v.data(), n);
    out[n] = 0;
    return DWORD(n);
}
DWORD GetPrivateProfileStringW(const wchar_t *s, const wchar_t *k, const wchar_t *f, wchar_t *o, DWORD n,
                               const wchar_t *file) {
    return GetPrivateProfileStringW(s, k, f, o, n, DarkMacUtf8(file).c_str());
}
BOOL WritePrivateProfileStringW(const wchar_t *section, const wchar_t *key, const wchar_t *value,
                                const char *file) {
    std::lock_guard lock(profileMutex);
    auto path = nativePath(file);
    auto p = readProfile(path);
    if (!section)
        return TRUE;
    if (!key)
        p.erase(section);
    else if (!value)
        p[section].erase(key);
    else
        p[section][key] = value;
    std::string tmp = path + ".tmp." + std::to_string(GetCurrentProcessId());
    std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
    if (!out)
        return FALSE;
    for (auto &[s, values] : p) {
        out << '[' << DarkMacUtf8(s.c_str()) << "]\n";
        for (auto &[k, v] : values)
            out << DarkMacUtf8(k.c_str()) << '=' << DarkMacUtf8(v.c_str()) << '\n';
    }
    out.close();
    if (!out || rename(tmp.c_str(), path.c_str())) {
        unlink(tmp.c_str());
        return FALSE;
    }
    return TRUE;
}
BOOL WritePrivateProfileStringW(const wchar_t *s, const wchar_t *k, const wchar_t *v, const wchar_t *file) {
    return WritePrivateProfileStringW(s, k, v, DarkMacUtf8(file).c_str());
}
UINT MapVirtualKeyW(UINT key, UINT) { return key; }
int GetKeyNameTextW(LONG code, wchar_t *out, int size) {
    if (size < 2)
        return 0;
    UINT key = UINT(code >> 16) & 0xff;
    if (key >= 32 && key < 127) {
        out[0] = wchar_t(key);
        out[1] = 0;
        return 1;
    }
    return 0;
}
DWORD CharUpperBuffW(wchar_t *p, DWORD n) {
    for (DWORD i = 0; i < n; ++i)
        p[i] = towupper(p[i]);
    return n;
}
DWORD CharLowerBuffW(wchar_t *p, DWORD n) {
    for (DWORD i = 0; i < n; ++i)
        p[i] = towlower(p[i]);
    return n;
}
thread_local EXCEPTION_RECORD nativeException;
thread_local EXCEPTION_POINTERS nativePointers{&nativeException, nullptr};
EXCEPTION_POINTERS *GetExceptionInformation() { return &nativePointers; }
DWORD GetExceptionCode() { return nativeException.ExceptionCode; }
[[noreturn]] void RaiseException(DWORD code, DWORD flags, DWORD n, const ULONG_PTR *args) {
    nativeException = {};
    nativeException.ExceptionCode = code;
    nativeException.ExceptionFlags = flags;
    nativeException.NumberParameters = std::min(n, 15u);
    for (DWORD i = 0; i < nativeException.NumberParameters; ++i)
        nativeException.ExceptionInformation[i] = args[i];
    throw DarkMacNativeException{nativeException};
}
namespace {
NTSTATUS completeIo(IO_STATUS_BLOCK *io, NTSTATUS status, uintptr_t count = 0) {
    if (io) {
        io->Status = status;
        io->Information = count;
    }
    return status;
}
std::string objectPath(OBJECT_ATTRIBUTES *attrs) {
    if (!attrs || !attrs->ObjectName || !attrs->ObjectName->Buffer)
        return {};
    return nativePath(std::wstring(attrs->ObjectName->Buffer, attrs->ObjectName->Length / 2).c_str());
}
NTSTATUS hostNtCreateFile(HANDLE *out, ACCESS_MASK access, OBJECT_ATTRIBUTES *attrs, IO_STATUS_BLOCK *io,
                          LARGE_INTEGER *, ULONG, ULONG sharing, ULONG disposition, ULONG options, void *,
                          ULONG) {
    const auto path = objectPath(attrs);
    if (path.empty())
        return completeIo(io, NTSTATUS(0xc0000033u));
    bool write = access & (GENERIC_WRITE | GENERIC_ALL | FILE_WRITE_DATA | FILE_APPEND_DATA);
    int f = write ? ((access & (GENERIC_READ | GENERIC_ALL | FILE_READ_DATA)) ? O_RDWR : O_WRONLY) : O_RDONLY;
    std::error_code existsError;
    const bool existed = std::filesystem::exists(path, existsError);
    switch (disposition) {
    case 0:
        f |= O_CREAT | O_TRUNC;
        break;
    case 1:
        break;
    case 2:
        f |= O_CREAT | O_EXCL;
        break;
    case 3:
        f |= O_CREAT;
        break;
    case 4:
        f |= O_TRUNC;
        break;
    case 5:
        f |= O_CREAT | O_TRUNC;
        break;
    default:
        return completeIo(io, NTSTATUS(0xc000000du));
    }
    if (options & 1) {
        if (disposition != 1 && disposition != 4) {
            if (mkdir(path.c_str(), 0775) && errno != EEXIST)
                return completeIo(io, ntError(errno));
        }
        f = O_RDONLY | O_DIRECTORY;
    }
    // A save file being replaced (create/overwrite) is written beside the
    // saves folder and renamed over the old one when closed, so a crash or
    // freeze mid-save leaves the previous save intact instead of a cut-off one.
    std::string pending;
    if (!(options & 1) && write && (f & O_TRUNC) && !(options & 0x1000)) {
        std::lock_guard lock(pathMutex);
        if (!saveRootPath.empty() && path.size() > saveRootPath.size() &&
            path.compare(0, saveRootPath.size(), saveRootPath) == 0 && path[saveRootPath.size()] == '/') {
            if (disposition == 4 && !existed)
                return completeIo(io, NTSTATUS(0xc0000034u));
            char name[40];
            std::snprintf(name, sizeof name, "%016zx-%u", std::hash<std::string>{}(path), unsigned(cachedThreadId()));
            pending = savePendingPath + "/" + name;
        }
    }
    NTSTATUS status;
    // Group/other readable: saves sit in Android/data, where adb and file tools reach them.
    auto r = pending.empty() ? openFile(path, access, sharing, f, 0664, options & 0x1000, status)
                             : openFile(pending, access, sharing, (f & ~O_EXCL) | O_CREAT | O_TRUNC, 0664, false, status);
    if (!r)
        return completeIo(io, status);
    r->commitPath = pending.empty() ? std::string() : path;
    r->openOptions = options;
    *out = handle(r);
    return completeIo(io, 0, existed ? 1 : 2);
}
NTSTATUS hostNtQueryFullAttributesFile(OBJECT_ATTRIBUTES *attrs, void *out) {
    struct stat s{};
    if (stat(objectPath(attrs).c_str(), &s))
        return ntError(errno);
    memset(out, 0, 56);
    networkInfo(static_cast<uint8_t *>(out), s);
    return 0;
}
NTSTATUS hostNtReadFile(HANDLE h, HANDLE event, PIO_APC_ROUTINE, void *, IO_STATUS_BLOCK *io, void *buffer,
                        ULONG bytes, LARGE_INTEGER *offset, ULONG *) {
    auto r = get(h);
    if (!r || r->fd < 0)
        return completeIo(io, NTSTATUS(0xc0000008u));
    ssize_t n;
    do {
        n = offset && offset->QuadPart >= 0 ? pread(r->fd, buffer, bytes, offset->QuadPart)
                                            : read(r->fd, buffer, bytes);
    } while (n < 0 && errno == EINTR);
    NTSTATUS status = n < 0 ? ntError(errno) : !n && bytes ? NTSTATUS(0xc0000011u) : 0;
    completeIo(io, status, n > 0 ? uintptr_t(n) : 0);
    if (event)
        SetEvent(event);
    return status;
}
NTSTATUS hostNtWriteFile(HANDLE h, HANDLE event, PIO_APC_ROUTINE, void *, IO_STATUS_BLOCK *io, void *buffer,
                         ULONG bytes, LARGE_INTEGER *offset, ULONG *) {
    auto r = get(h);
    if (!r || r->fd < 0)
        return completeIo(io, NTSTATUS(0xc0000008u));
    ssize_t n;
    do {
        n = offset && offset->QuadPart >= 0 ? pwrite(r->fd, buffer, bytes, offset->QuadPart)
                                            : write(r->fd, buffer, bytes);
    } while (n < 0 && errno == EINTR);
    NTSTATUS status = n < 0 ? ntError(errno) : 0;
    completeIo(io, status, n > 0 ? uintptr_t(n) : 0);
    if (event)
        SetEvent(event);
    return status;
}
NTSTATUS hostNtQueryInformationFile(HANDLE h, IO_STATUS_BLOCK *io, void *output, ULONG bytes,
                                    FILE_INFORMATION_CLASS kind) {
    auto r = get(h);
    struct stat s{};
    if (!r || fstat(r->fd, &s))
        return completeIo(io, NTSTATUS(0xc0000008u));
    auto *b = static_cast<uint8_t *>(output);
    memset(b, 0, bytes);
    ULONG size = 0;
    switch (kind) {
    case 4:
        size = 40;
        if (bytes >= size)
            basicInfo(b, s);
        break;
    case 5:
        size = 24;
        if (bytes >= size) {
            uint64_t v[2]{uint64_t(s.st_blocks) * 512, uint64_t(s.st_size)};
            memcpy(b, v, 16);
            uint32_t links = uint32_t(s.st_nlink);
            memcpy(b + 16, &links, 4);
            b[20] = r->deleteOnClose;
            b[21] = S_ISDIR(s.st_mode);
        }
        break;
    case 6:
        size = 8;
        if (bytes >= size) {
            uint64_t inode = s.st_ino;
            memcpy(b, &inode, 8);
        }
        break;
    case 14:
        size = 8;
        if (bytes >= size) {
            int64_t pos = lseek(r->fd, 0, SEEK_CUR);
            if (pos < 0)
                return completeIo(io, ntError(errno));
            memcpy(b, &pos, 8);
        }
        break;
    case 16:
        size = 4;
        if (bytes >= size) {
            uint32_t value = r->openOptions & 0x103e;
            memcpy(b, &value, 4);
        }
        break;
    case 17:
        size = 4;
        if (bytes >= size) {
            uint32_t value = 4095;
            memcpy(b, &value, 4);
        }
        break;
    case 34:
        size = 56;
        if (bytes >= size)
            networkInfo(b, s);
        break;
    default:
        return completeIo(io, NTSTATUS(0xc0000002u));
    }
    if (bytes < size)
        return completeIo(io, NTSTATUS(0xc0000004u));
    return completeIo(io, 0, size);
}
NTSTATUS hostNtSetInformationFile(HANDLE h, IO_STATUS_BLOCK *io, void *input, ULONG bytes,
                                  FILE_INFORMATION_CLASS kind) {
    auto r = get(h);
    if (!r)
        return completeIo(io, NTSTATUS(0xc0000008u));
    int64_t value = 0;
    if (bytes >= 8)
        memcpy(&value, input, 8);
    int result = 0;
    switch (kind) {
    case 13:
        if (!(r->access & DELETE))
            return completeIo(io, NTSTATUS(0xc0000022u));
        r->deleteOnClose = *static_cast<uint8_t *>(input) != 0;
        break;
    case 14:
        result = lseek(r->fd, value, SEEK_SET) < 0 ? -1 : 0;
        break;
    case 19:
    case 20:
        if (!(r->access & (GENERIC_WRITE | GENERIC_ALL | FILE_WRITE_DATA)))
            return completeIo(io, NTSTATUS(0xc0000022u));
        if (kind == 20)
            result = ftruncate(r->fd, value);
        break;
    default:
        return completeIo(io, NTSTATUS(0xc0000002u));
    }
    return completeIo(io, result ? ntError(errno) : 0);
}
NTSTATUS hostNtQueryDirectoryFile(HANDLE h, HANDLE event, PIO_APC_ROUTINE, void *, IO_STATUS_BLOCK *io,
                                  void *output, ULONG bytes, FILE_INFORMATION_CLASS kind, BOOLEAN,
                                  UNICODE_STRING *pattern, BOOLEAN restart) {
    auto r = get(h);
    if (!r)
        return completeIo(io, NTSTATUS(0xc0000008u));
    if (kind != 1)
        return completeIo(io, NTSTATUS(0xc0000002u));
    if (bytes < 64)
        return completeIo(io, NTSTATUS(0xc0000004u));
    const bool firstQuery = !r->directoryReady;
    if (firstQuery)
        r->directoryFilter =
            pattern ? DarkMacUtf8(std::wstring(pattern->Buffer, pattern->Length / 2).c_str()) : "*";
    if (restart || !r->directoryReady) {
        r->directory.clear();
        r->directoryCursor = 0;
        r->directoryReady = true;
        std::error_code ec;
        for (auto &e : std::filesystem::directory_iterator(r->path, ec))
            r->directory.push_back(e.path());
        if (ec)
            return completeIo(io, ntError(ec.value()));
        std::sort(r->directory.begin(), r->directory.end());
    }
    const std::string &filter = r->directoryFilter;
    for (; r->directoryCursor < r->directory.size();) {
        const auto path = r->directory[r->directoryCursor++];
        auto name = path.filename().string();
        if (fnmatch(filter.c_str(), name.c_str(), FNM_CASEFOLD))
            continue;
        auto wide = DarkMacWide(name.c_str());
        const uint32_t nameBytes = uint32_t(wide.size() * 2);
        if (bytes < 64 + nameBytes)
            return completeIo(io, NTSTATUS(0x80000005u));
        struct stat s{};
        if (stat(path.c_str(), &s))
            continue;
        auto *b = static_cast<uint8_t *>(output);
        memset(b, 0, 64 + nameBytes);
        uint32_t index = uint32_t(r->directoryCursor);
        memcpy(b + 4, &index, 4);
        basicInfo(b + 8, s);
        uint64_t sizes[2]{uint64_t(s.st_size), uint64_t(s.st_blocks) * 512};
        memcpy(b + 40, sizes, 16);
        uint32_t a = attributes(s);
        memcpy(b + 56, &a, 4);
        memcpy(b + 60, &nameBytes, 4);
        auto *utf16 = reinterpret_cast<uint16_t *>(b + 64);
        for (size_t i = 0; i < wide.size(); ++i)
            utf16[i] = uint16_t(wide[i]);
        completeIo(io, 0, 64 + nameBytes);
        if (event)
            SetEvent(event);
        return 0;
    }
    const NTSTATUS exhausted = NTSTATUS(firstQuery ? 0xc000000fu : 0x80000006u);
    completeIo(io, exhausted);
    if (event)
        SetEvent(event);
    return exhausted;
}
NTSTATUS hostNtFlushBuffersFile(HANDLE h, IO_STATUS_BLOCK *io) {
    return completeIo(io, FlushFileBuffers(h) ? 0 : NTSTATUS(0xc0000001u));
}
NTSTATUS hostNtSetEvent(HANDLE h, LONG *previous) {
    auto r = get(h);
    if (!r)
        return NTSTATUS(0xc0000008u);
    {
        std::lock_guard lock(resourceMutex);
        if (previous)
            *previous = r->signaled;
        r->signaled = true;
        r->wake();
    }
    return 0;
}
ULONG hostRtlNtStatusToDosError(NTSTATUS status) {
    switch (uint32_t(status)) {
    case 0:
        return 0;
    case 0xc0000008:
        return ERROR_INVALID_HANDLE;
    case 0xc000000d:
        return ERROR_INVALID_PARAMETER;
    case 0xc0000022:
        return ERROR_ACCESS_DENIED;
    case 0xc0000034:
        return ERROR_FILE_NOT_FOUND;
    case 0xc0000035:
        return ERROR_FILE_EXISTS;
    case 0xc000003a:
        return ERROR_PATH_NOT_FOUND;
    case 0xc000000f:
        return ERROR_FILE_NOT_FOUND;
    case 0x80000006:
        return ERROR_NO_MORE_FILES;
    case 0x80000005:
        return 234; // ERROR_MORE_DATA
    case 0xc0000011:
        return 38; // ERROR_HANDLE_EOF
    case 0xc0000043:
        return 32; // ERROR_SHARING_VIOLATION
    case 0xc000003e:
        return 23; // ERROR_CRC
    case 0xc0000004:
        return 24; // ERROR_BAD_LENGTH
    case 0xc000007f:
        return 112; // ERROR_DISK_FULL
    case 0xc0000023:
        return ERROR_INSUFFICIENT_BUFFER;
    case 0xc0000002:
        return 120; // ERROR_CALL_NOT_IMPLEMENTED
    case 0xc00000ba:
        return ERROR_ACCESS_DENIED;
    case 0xc0000103:
        return 267; // ERROR_DIRECTORY
    case 0xc0000101:
        return 145; // ERROR_DIR_NOT_EMPTY
    case 0x103:
        return 997; // ERROR_IO_PENDING
    default:
        return ERROR_INVALID_DATA;
    }
}
} // namespace
FARPROC GetProcAddress(HMODULE module, const char *name) {
#define DARK_NATIVE_PROC(n)                                                                                  \
    if (strcmp(name, #n) == 0)                                                                               \
    return reinterpret_cast<FARPROC>(&host##n)
    DARK_NATIVE_PROC(NtCreateFile);
    DARK_NATIVE_PROC(NtQueryFullAttributesFile);
    DARK_NATIVE_PROC(NtReadFile);
    DARK_NATIVE_PROC(NtWriteFile);
    DARK_NATIVE_PROC(NtQueryInformationFile);
    DARK_NATIVE_PROC(NtSetInformationFile);
    DARK_NATIVE_PROC(NtQueryDirectoryFile);
    DARK_NATIVE_PROC(NtFlushBuffersFile);
    DARK_NATIVE_PROC(NtSetEvent);
    DARK_NATIVE_PROC(RtlNtStatusToDosError);
#undef DARK_NATIVE_PROC
    return module && module != reinterpret_cast<void *>(1) ? reinterpret_cast<FARPROC>(dlsym(module, name))
                                                           : nullptr;
}
// ANDROID: CommonCrypto -> vendored public-domain tiny-AES-c (AES-128-CBC)
// and Brad Conte's SHA-256 (third_party/). The XEX loader only needs these
// two primitives; the provider handles keep the macOS 1 == SHA-256, 2 == AES
// convention.
namespace {
struct Hash {
    SHA256_CTX ctx;
};
struct CipherKey {
    std::vector<uint8_t> bytes;
};
} // namespace
NTSTATUS BCryptOpenAlgorithmProvider(BCRYPT_ALG_HANDLE *p, const wchar_t *name, const wchar_t *, ULONG) {
    if (!wcscmp(name, BCRYPT_SHA256_ALGORITHM)) {
        *p = reinterpret_cast<void *>(1);
        return 0;
    }
    if (!wcscmp(name, BCRYPT_AES_ALGORITHM)) {
        *p = reinterpret_cast<void *>(2);
        return 0;
    }
    return NTSTATUS(0xc00000bbu);
}
NTSTATUS BCryptCloseAlgorithmProvider(BCRYPT_ALG_HANDLE, ULONG) { return 0; }
NTSTATUS BCryptSetProperty(void *a, const wchar_t *key, PUCHAR value, ULONG, ULONG) {
    return a == reinterpret_cast<void *>(2) && !wcscmp(key, BCRYPT_CHAINING_MODE) &&
                   !wcscmp(reinterpret_cast<wchar_t *>(value), BCRYPT_CHAIN_MODE_CBC)
               ? 0
               : NTSTATUS(0xc000000du);
}
NTSTATUS BCryptHash(BCRYPT_ALG_HANDLE a, PUCHAR, ULONG, PUCHAR input, ULONG n, PUCHAR out, ULONG size) {
    if (a != reinterpret_cast<void *>(1) || size != SHA256_BLOCK_SIZE)
        return NTSTATUS(0xc000000du);
    SHA256_CTX ctx;
    sha256_init(&ctx);
    sha256_update(&ctx, input, n);
    sha256_final(&ctx, out);
    return 0;
}
NTSTATUS BCryptCreateHash(BCRYPT_ALG_HANDLE a, BCRYPT_HASH_HANDLE *out, PUCHAR, ULONG, PUCHAR, ULONG, ULONG) {
    if (a != reinterpret_cast<void *>(1))
        return NTSTATUS(0xc000000du);
    auto *h = new Hash;
    sha256_init(&h->ctx);
    *out = h;
    return 0;
}
NTSTATUS BCryptHashData(BCRYPT_HASH_HANDLE h, PUCHAR p, ULONG n, ULONG) {
    if (!h)
        return NTSTATUS(0xc000000du);
    sha256_update(&static_cast<Hash *>(h)->ctx, p, n);
    return 0;
}
NTSTATUS BCryptFinishHash(BCRYPT_HASH_HANDLE h, PUCHAR p, ULONG n, ULONG) {
    if (!h || n != 32)
        return NTSTATUS(0xc000000du);
    sha256_final(&static_cast<Hash *>(h)->ctx, p);
    return 0;
}
NTSTATUS BCryptDestroyHash(BCRYPT_HASH_HANDLE h) {
    delete static_cast<Hash *>(h);
    return 0;
}
NTSTATUS BCryptGenerateSymmetricKey(BCRYPT_ALG_HANDLE a, BCRYPT_KEY_HANDLE *out, PUCHAR, ULONG, PUCHAR key,
                                    ULONG n, ULONG) {
    if (a != reinterpret_cast<void *>(2) || n != 16)
        return NTSTATUS(0xc000000du);
    auto *k = new CipherKey;
    k->bytes.assign(key, key + n);
    *out = k;
    return 0;
}
NTSTATUS BCryptDestroyKey(BCRYPT_KEY_HANDLE p) {
    auto *k = static_cast<CipherKey *>(p);
    SecureZeroMemory(k->bytes.data(), k->bytes.size());
    delete k;
    return 0;
}
NTSTATUS BCryptDecrypt(BCRYPT_KEY_HANDLE p, PUCHAR input, ULONG n, void *, PUCHAR iv, ULONG ivBytes,
                       PUCHAR out, ULONG capacity, ULONG *written, ULONG) {
    if (!p || ivBytes != 16 || n % 16 || capacity < n)
        return NTSTATUS(0xc000000du);
    auto *k = static_cast<CipherKey *>(p);
    // tiny-AES decrypts in place; CCCrypt wrote to a separate output buffer.
    if (out != input)
        memmove(out, input, n);
    AES_ctx ctx;
    AES_init_ctx_iv(&ctx, k->bytes.data(), iv);
    AES_CBC_decrypt_buffer(&ctx, out, n);
    // CNG advances the caller's IV for chained calls; CCCrypt did not touch it
    // and the XEX loader decrypts in one call, so leave iv alone as before.
    SecureZeroMemory(&ctx, sizeof ctx);
    *written = n;
    return 0;
}
NTSTATUS BCryptGenRandom(BCRYPT_ALG_HANDLE, PUCHAR p, ULONG n, ULONG) {
    // ANDROID: arc4random_buf -> getrandom(2) (Bionic API 28+, glibc 2.25+).
    size_t done = 0;
    while (done < n) {
        const ssize_t got = getrandom(p + done, n - done, 0);
        if (got < 0) {
            if (errno == EINTR)
                continue;
            return NTSTATUS(0xc0000001u);
        }
        done += size_t(got);
    }
    return 0;
}

struct DarkMacThreadpoolTimer {
    std::mutex mutex;
    std::condition_variable changed;
    PTP_TIMER_CALLBACK callback;
    void *context;
    std::thread worker;
    bool stop = false, active = false, running = false;
    Clock::time_point due = Clock::time_point::max();
    DWORD period = 0;
};
PTP_TIMER CreateThreadpoolTimer(PTP_TIMER_CALLBACK callback, void *context, void *) {
    auto *t = new DarkMacThreadpoolTimer;
    t->callback = callback;
    t->context = context;
    t->worker = std::thread([t] {
        std::unique_lock lock(t->mutex);
        while (!t->stop) {
            if (!t->active) {
                t->changed.wait(lock);
                continue;
            }
            auto due = t->due;
            if (t->changed.wait_until(lock, due) != std::cv_status::timeout)
                continue;
            if (t->stop || !t->active || t->due != due)
                continue;
            t->running = true;
            if (t->period)
                t->due = Clock::now() + std::chrono::milliseconds(t->period);
            else
                t->active = false;
            lock.unlock();
            t->callback(nullptr, t->context, t);
            lock.lock();
            t->running = false;
            t->changed.notify_all();
        }
    });
    return t;
}
void SetThreadpoolTimer(PTP_TIMER t, const FILETIME *due, DWORD period, DWORD) {
    std::lock_guard lock(t->mutex);
    t->active = due;
    t->period = period;
    if (due) {
        int64_t ticks = int64_t((uint64_t(due->dwHighDateTime) << 32) | due->dwLowDateTime);
        if (ticks < 0)
            t->due = Clock::now() + std::chrono::nanoseconds((-ticks) * 100);
        else {
            FILETIME now;
            GetSystemTimeAsFileTime(&now);
            uint64_t n = (uint64_t(now.dwHighDateTime) << 32) | now.dwLowDateTime;
            t->due =
                Clock::now() + std::chrono::nanoseconds(ticks > int64_t(n) ? (ticks - int64_t(n)) * 100 : 0);
        }
    }
    t->changed.notify_all();
}
void WaitForThreadpoolTimerCallbacks(PTP_TIMER t, BOOL cancel) {
    std::unique_lock lock(t->mutex);
    if (cancel)
        t->active = false;
    t->changed.wait(lock, [&] { return !t->running; });
}
void CloseThreadpoolTimer(PTP_TIMER t) {
    {
        std::lock_guard lock(t->mutex);
        t->active = false;
        t->stop = true;
        t->changed.notify_all();
    }
    t->worker.join();
    delete t;
}

// ANDROID: GCController -> a state bridge the NativeActivity feeds from its
// AInputEvent queue (android_shim.h). The activity does the keycode/axis to
// XINPUT_GAMEPAD_* mapping; XInputGetState only masks to the flags the macOS
// GCController mapping could produce (A/B/X/Y, shoulders, thumb clicks,
// start/back, d-pad) and copies triggers and sticks through.
namespace {
struct GamepadSlot {
    std::mutex mutex;
    DarkAndroidGamepadState state;
};
std::array<GamepadSlot, XUSER_MAX_COUNT> gamepads;
std::atomic<void (*)(unsigned, uint16_t, uint16_t)> rumbleCallback{nullptr};
constexpr WORD knownButtons = XINPUT_GAMEPAD_DPAD_UP | XINPUT_GAMEPAD_DPAD_DOWN | XINPUT_GAMEPAD_DPAD_LEFT |
                              XINPUT_GAMEPAD_DPAD_RIGHT | XINPUT_GAMEPAD_START | XINPUT_GAMEPAD_BACK |
                              XINPUT_GAMEPAD_LEFT_THUMB | XINPUT_GAMEPAD_RIGHT_THUMB |
                              XINPUT_GAMEPAD_LEFT_SHOULDER | XINPUT_GAMEPAD_RIGHT_SHOULDER |
                              XINPUT_GAMEPAD_A | XINPUT_GAMEPAD_B | XINPUT_GAMEPAD_X | XINPUT_GAMEPAD_Y;
} // namespace
void DarkAndroidSetGamepadState(unsigned user, const DarkAndroidGamepadState &state) {
    if (user >= gamepads.size())
        return;
    std::lock_guard lock(gamepads[user].mutex);
    gamepads[user].state = state;
}
bool DarkAndroidGetGamepadState(unsigned user, DarkAndroidGamepadState &state) {
    if (user >= gamepads.size())
        return false;
    std::lock_guard lock(gamepads[user].mutex);
    state = gamepads[user].state;
    return state.connected;
}
void DarkAndroidSetRumbleCallback(void (*callback)(unsigned user, uint16_t low, uint16_t high)) {
    rumbleCallback.store(callback, std::memory_order_release);
}

bool darkMacControllerIsPlayStation(uint32_t user) noexcept {
    // ANDROID: replaces the GCDualSenseGamepad/GCDualShockGamepad class check.
    // The shell sets playStation from InputDevice.getVendorId() == 0x054c.
    DarkAndroidGamepadState g;
    return DarkAndroidGetGamepadState(user, g) && g.playStation;
}

DWORD XInputGetState(DWORD user, XINPUT_STATE *state) {
    if (user >= gamepads.size())
        return ERROR_DEVICE_NOT_CONNECTED;
    DarkAndroidGamepadState g;
    if (!DarkAndroidGetGamepadState(user, g))
        return ERROR_DEVICE_NOT_CONNECTED;
    *state = {};
    state->dwPacketNumber = DWORD(GetTickCount64());
    auto &p = state->Gamepad;
    p.wButtons = WORD(g.buttons & knownButtons);
    p.sThumbLX = g.lx;
    p.sThumbLY = g.ly;
    p.sThumbRX = g.rx;
    p.sThumbRY = g.ry;
    p.bLeftTrigger = g.leftTrigger;
    p.bRightTrigger = g.rightTrigger;
    return ERROR_SUCCESS;
}
DWORD XInputGetCapabilities(DWORD user, DWORD, XINPUT_CAPABILITIES *caps) {
    XINPUT_STATE state{};
    auto status = XInputGetState(user, &state);
    if (status)
        return status;
    *caps = {};
    caps->Type = XINPUT_DEVTYPE_GAMEPAD;
    caps->SubType = XINPUT_DEVSUBTYPE_GAMEPAD;
    caps->Gamepad.wButtons = 0xf3ff;
    caps->Gamepad.bLeftTrigger = caps->Gamepad.bRightTrigger = 255;
    caps->Gamepad.sThumbLX = caps->Gamepad.sThumbLY = caps->Gamepad.sThumbRX = caps->Gamepad.sThumbRY = 32767;
    return 0;
}
DWORD XInputSetState(DWORD user, XINPUT_VIBRATION *vibration) {
    DarkAndroidGamepadState g;
    if (user >= gamepads.size() || !DarkAndroidGetGamepadState(user, g))
        return ERROR_DEVICE_NOT_CONNECTED;
    if (auto callback = rumbleCallback.load(std::memory_order_acquire)) {
        callback(user, vibration->wLeftMotorSpeed, vibration->wRightMotorSpeed);
        return 0;
    }
    if (!vibration->wLeftMotorSpeed && !vibration->wRightMotorSpeed)
        return 0;
    return ERROR_NOT_SUPPORTED;
}

// Waits blocked longer than `seconds`, each reported once: thread id plus the
// state of every object it waits on. A wait whose object is already signalled
// means a wake-up was lost.
size_t DarkAndroidLongWaits(unsigned seconds, DarkAndroidLongWait *out, size_t capacity) {
    std::lock_guard lock(resourceMutex);
    const auto now = Clock::now();
    size_t found = 0;
    for (auto *waiter : blockedWaiters) {
        if (found >= capacity)
            break;
        if (waiter->reported || now - waiter->since < std::chrono::seconds(seconds))
            continue;
        waiter->reported = true;
        auto &entry = out[found++];
        entry.tid = waiter->tid;
        entry.seconds = unsigned(std::chrono::duration_cast<std::chrono::seconds>(now - waiter->since).count());
        entry.infinite = waiter->infinite;
        entry.lostWake = false;
        std::string text;
        static const char *kinds[] = {"event", "semaphore", "mutex", "thread", "file", "timer"};
        for (auto &r : *static_cast<const std::vector<std::shared_ptr<Resource>> *>(waiter->objects)) {
            char item[96];
            std::snprintf(item, sizeof item, "%s%s(sig=%d count=%lld owner=%u done=%d)", text.empty() ? "" : " ",
                          kinds[int(r->kind)], int(r->signaled), (long long)r->count, r->owner, int(r->complete));
            text += item;
            const bool timerDue = r->kind == Resource::Kind::Timer && now >= r->due;
            if (r->signaled || timerDue || (r->kind == Resource::Kind::Semaphore && r->count) ||
                (r->kind == Resource::Kind::Thread && r->complete) ||
                (r->kind == Resource::Kind::Mutex && !r->owner && r->fd < 0))
                entry.lostWake = true;
        }
        std::snprintf(entry.objects, sizeof entry.objects, "%s", text.c_str());
    }
    return found;
}

void DarkAndroidSetSaveRoot(const char *saves, const char *pending) {
    std::error_code ec;
    std::filesystem::create_directories(pending, ec);
    // Anything left here is a save that never finished: the old file stands.
    for (const auto &entry : std::filesystem::directory_iterator(pending, ec))
        std::filesystem::remove(entry.path(), ec);
    std::lock_guard lock(pathMutex);
    saveRootPath = saves;
    while (saveRootPath.size() > 1 && saveRootPath.back() == '/')
        saveRootPath.pop_back();
    savePendingPath = pending;
}
