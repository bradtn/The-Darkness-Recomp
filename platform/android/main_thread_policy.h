#pragma once
#if !defined(_WIN32)
#include "thread_diagnostics.h"

namespace DarkRecomp::MacMainThreadPolicy {
// Called exactly once by the app, after the activity is up, on its main thread.
// ANDROID: Linux has no QoS classes. The policy keeps the macOS observation
// shape (so logs stay comparable) but the setter is a no-op that reports
// "unavailable"; the namespace name stays so shared callers compile.
inline void applyRequested() noexcept {
    using namespace MacThreadDiagnostics;
    const char *value = std::getenv("DARK_MAC_RENDER_THREAD_QOS");
    const bool requested = value && std::strcmp(value, "1") == 0;
    const int mainThread = Detail::isMainThread() ? 1 : 0;
    uint64_t threadId = 0;
    const int threadIdResult = Detail::threadId(threadId);
    Detail::SelfQosOperations operations;
    ProducerQosPolicy policy;
    auto observation = policy.observe(requested && mainThread == 1, operations);
    if (!observation.setAttempted) observation.after = operations.get();
    const auto &before = observation.before;
    const auto &after = observation.after;
    std::fprintf(stderr,
        "[MacRenderThreadQoS] tid=%llu threadIdResult=%d pthreadMain=%d requested=%u "
        "beforeGetterResult=%d beforeClass=%u beforeName=%s beforeRelativePriority=%d "
        "setAttempted=%u setResult=%d afterGetterResult=%d afterClass=%u afterName=%s afterRelativePriority=%d\n",
        static_cast<unsigned long long>(threadId), threadIdResult, mainThread, unsigned(requested),
        before.getterResult, before.requestedClass, Detail::qosName(before.requestedClass),
        before.relativePriority, unsigned(observation.setAttempted), observation.setResult,
        after.getterResult, after.requestedClass, Detail::qosName(after.requestedClass),
        after.relativePriority);
    // A failed getter/setter is an observable optimization miss, never fatal.
}
} // namespace DarkRecomp::MacMainThreadPolicy
#endif
