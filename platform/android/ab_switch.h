#pragma once
// Live A/B of performance changes: DARK_ANDROID_AB=<seconds> alternates between
// the new paths (phase 0) and the old ones (phase 1) while the game runs, so
// both are measured in the same view and at the same temperature.
#include <atomic>
inline std::atomic<bool> darkAndroidOldPaths{false};
