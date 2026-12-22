#pragma once
// Live A/B of performance changes: DARK_ANDROID_AB=<seconds> alternates between
// the new paths (phase 0) and the old ones (phase 1) while the game runs, so
// both are measured in the same view and at the same temperature.
#include <atomic>
inline std::atomic<bool> darkAndroidOldPaths{false};
// DARK_ANDROID_AB_ONLY=phase alternates just the present phase lock.
inline std::atomic<bool> darkAndroidPhaseLockOff{false};
// DARK_ANDROID_AB_ONLY=draw alternates just the per-draw lookup shortcuts.
inline std::atomic<bool> darkAndroidDrawShortcutsOff{false};
// DARK_ANDROID_AB_ONLY=hint alternates the system performance hints.
inline std::atomic<bool> darkAndroidPerformanceHintOff{false};
// DARK_ANDROID_AB_ONLY=place alternates the prime core placement.
inline std::atomic<bool> darkAndroidPlacementOff{false};
