// SPDX-License-Identifier: MIT
// just debugging gate.
#pragma once

#include <android/log.h>
#include <sys/system_properties.h>
#include <cstring>

namespace light_hal {
inline bool debugEnabled() {
    static const bool on = [] {
        char buf[PROP_VALUE_MAX] = {0};
        if (__system_property_get("ro.jkoo.debug", buf) <= 0) return false;
        return strcmp(buf, "true") == 0;
    }();
    return on;
}
}  // namespace light_hal

#define LOGDBG(...)                                                       \
    do {                                                                  \
        if (light_hal::debugEnabled())                                    \
            __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__);   \
    } while (0)
