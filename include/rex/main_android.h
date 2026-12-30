#pragma once
/**
 * @file        rex/main_android.h
 * @brief       Android helpers (Android port).
 */

#include <android/api-level.h>

namespace rex {

// Runtime device API level (not the compile-time __ANDROID_API__).
inline int GetAndroidApiLevel() { return android_get_device_api_level(); }

}  // namespace rex
