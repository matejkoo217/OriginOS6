// SPDX-License-Identifier: MIT
// Standalone "Move" sub-HAL for the AOSP multi-HAL 2.1 (HIDL sub-HAL) ABI.
#include <android/log.h>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <dlfcn.h>
#include <functional>
#include <mutex>
#include <string>
#include <vector>
#include "hidl_abi.h"
#include "move_engine.h"

using android::hardware::Return;
using android::hardware::Status;
using android::hardware::Void;
using android::hardware::sensors::V1_0::Event;
using android::hardware::sensors::V1_0::OperationMode;
using android::hardware::sensors::V1_0::Result;
using android::hardware::sensors::V2_1::SensorInfo;

#define LOG_TAG "sensors-move"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, LOG_TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, __VA_ARGS__)
#define LOGD(...) __android_log_print(ANDROID_LOG_DEBUG, LOG_TAG, __VA_ARGS__)

namespace {
constexpr uint32_t kSubHalVersion = 0x02010000;
constexpr int32_t kMoveHandle = 0x850;   // non-wakeup
constexpr int32_t kMoveWHandle = 0x851;  // wakeup
constexpr int32_t kMoveType = 66540;     // vivo TYPE_VIVOMOTION_DETECT

void* gHalProxyCallback = nullptr;
MoveEngine gEngine;
std::mutex gStateLock;
uint32_t gMoveMask = 0;
constexpr uint32_t kMoveBit = 1u;
constexpr uint32_t kMoveWBit = 2u;

void incStrongCallback(void* cb) {
    if (cb == nullptr) return;
    void** vt = *(void***)cb;
    intptr_t vbase = (intptr_t)vt[-(intptr_t)move_hal::kVbaseOffsetSlot];
    if (vbase < -0x1000 || vbase > 0x1000) {
        LOGW("unexpected callback vbase offset %ld", (long)vbase);
        return;
    }
    auto* refbase = reinterpret_cast<android::RefBase*>((char*)cb + vbase);
    refbase->incStrong(cb);
    LOGI("callback %p pinned (vbase=%ld)", cb, (long)vbase);
}
struct ScopedWakelock {
    void* vptr;
    void* refCounter;
    int64_t createdAtNs;
    bool locked;
    uint8_t pad[7];
    ~ScopedWakelock() {}
};
void releaseScopedWakelock(ScopedWakelock* wl) {
    if (wl == nullptr || !wl->locked || wl->refCounter == nullptr) return;
    typedef void (*DtorFn)(void*);
    static DtorFn dtor = nullptr;
    static bool resolved = false;
    if (!resolved) {
        resolved = true;
        dtor = (DtorFn)dlsym(
                RTLD_DEFAULT,
                "_ZN7android8hardware7sensors4V2_014implementation14ScopedWakelockD1Ev");
    }
    if (dtor != nullptr) {
        dtor(wl);
    } else {
        // Fallback: IScopedWakelockRefCounter::decrementRefCountAndMaybeReleaseWakelock(1, ts)
        void** rcVt = *(void***)wl->refCounter;
        typedef void (*DecFn)(void*, size_t, int64_t);
        ((DecFn)rcVt[0x38 / 8])(wl->refCounter, (size_t)1, wl->createdAtNs);
    }
    wl->locked = false;
}
void postSensorEvent(int32_t handle, int32_t type, const float* values, int count, int64_t tsNs,
                     bool wakeup) {
    void* cb = gHalProxyCallback;
    if (cb == nullptr) return;
    void** vt = *(void***)cb;
    typedef ScopedWakelock (*CreateWakelockFn)(void*, bool);
    typedef void (*PostEventsFn)(void*, const void*, void*);
    CreateWakelockFn create = (CreateWakelockFn)vt[move_hal::kCallbackCreateScopedWakelock / 8];
    PostEventsFn post = (PostEventsFn)vt[move_hal::kCallbackPostEvents / 8];
    ScopedWakelock wakelock = create(cb, wakeup);
    std::vector<Event> events(1);
    Event& e = events[0];
    memset(&e, 0, sizeof(e));
    e.timestamp = tsNs;
    e.sensorHandle = handle;
    e.sensorType = type;
    if (count > 16) count = 16;
    if (count < 0) count = 0;
    for (int i = 0; i < count; i++) e.u.data[i] = values[i];
    post(cb, &events, &wakelock);
    releaseScopedWakelock(&wakelock);
}
void onEngineEvent(const float* values, int count, int64_t tsNs) {
    if (count <= 0) return;
    bool postMove = false, postMoveW = false;
    {
        std::lock_guard<std::mutex> lk(gStateLock);
        postMove = (gMoveMask & kMoveBit) != 0;
        postMoveW = (gMoveMask & kMoveWBit) != 0;
    }
    if (postMove) postSensorEvent(kMoveHandle, kMoveType, values, count, tsNs, false);
    if (postMoveW) postSensorEvent(kMoveWHandle, kMoveType, values, count, tsNs, true);
}
SensorInfo makeMoveInfo(int32_t handle, bool wakeup) {
    SensorInfo si{};
    si.sensorHandle = handle;
    si.name = hidl_string(wakeup ? "Move Sensor Wakeup" : "Move Sensor Non-wakeup");
    si.vendor = hidl_string("vivo");
    si.version = 1;
    si.type = kMoveType;
    si.typeAsString = hidl_string("");
    si.maxRange = 1.0f;
    si.resolution = 1.0f;
    si.power = 0.001f;
    si.minDelay = 0;
    si.fifoReservedEventCount = 0;
    si.fifoMaxEventCount = 10000;
    si.requiredPermission = hidl_string("");
    si.maxDelay = 0;
    si.flags = wakeup ? 0x03 : 0x02;
    return si;
}
}  // namespace
extern "C" {
Return<void> subhal_debug(void* self, const hidl_handle* fd, const hidl_vec<hidl_string>* args) {
    return Void();
}
Return<Result> subhal_set_operation_mode(void* self, int32_t mode) {
    return Result::OK;
}
//🐥
Return<Result> subhal_activate(void* self, int32_t handle, bool enable) {
    LOGI("activate handle=0x%x enable=%d", handle, (int)enable);
    if (handle != kMoveHandle && handle != kMoveWHandle) return Result::BAD_VALUE;
    bool any;
    {
        std::lock_guard<std::mutex> lk(gStateLock);
        const uint32_t bit = (handle == kMoveHandle) ? kMoveBit : kMoveWBit;
        if (enable) {
            gMoveMask |= bit;
        } else {
            gMoveMask &= ~bit;
        }
        any = gMoveMask != 0;
    }
    gEngine.setActive(any);
    return Result::OK;
}
Return<Result> subhal_batch(void* self, int32_t handle, int64_t periodNs, int64_t latencyNs) {
    return Result::OK;
}
Return<Result> subhal_flush(void* self, int32_t handle) {
    return Result::OK;
}
Return<void> subhal_get_sensors_list(void* self, const std::function<void(const hidl_vec<SensorInfo>&)>* cb) {
    std::vector<SensorInfo> list;
    list.push_back(makeMoveInfo(kMoveHandle, false));
    list.push_back(makeMoveInfo(kMoveWHandle, true));
    hidl_vec<SensorInfo> vec(list);
    (*cb)(vec);
    return Void();
}
Return<void> subhal_register_direct_channel(void* self) { return Void(); }
Return<Result> subhal_unregister_direct_channel(void* self, int32_t handle) {
    return Result::INVALID_OPERATION;
}
Return<void> subhal_config_direct_report(void* self) { return Void(); }
Return<Result> subhal_inject_sensor_data(void* self) { return Result::INVALID_OPERATION; }
std::string subhal_get_name(void* self) { return std::string("sensors.move"); }
Return<Result> subhal_initialize(void* self, const void* callbackSp) {
    void* cb = (callbackSp != nullptr) ? *(void* const*)callbackSp : nullptr;
    LOGI("initialize callback=%p", cb);
    if (cb != nullptr) {
        incStrongCallback(cb);
        gHalProxyCallback = cb;
    }
    if (!gEngine.started()) {
        gEngine.setEventSink(onEngineEvent);
        if (!gEngine.init()) {
            LOGE("engine init failed");
            return Result::NO_MEMORY;
        }
    }
    return Result::OK;
}
Return<Result> subhal_stub_result(void* self) { return Result::INVALID_OPERATION; }
Return<void> subhal_stub_void(void* self) { return Void(); }
struct SubHalVTable {
    void* typeinfo;
    void* offsetToTop;
    void* slots[28];
};
const SubHalVTable gVtable = {
        /* typeinfo */ nullptr,
        /* offsetToTop */ nullptr,
        {
                /*  0 interfaceChain            */ (void*)subhal_stub_void,
                /*  1 interfaceDescriptor       */ (void*)subhal_stub_void,
                /*  2 debug                     */ (void*)subhal_debug,
                /*  3 getHashChain              */ (void*)subhal_stub_void,
                /*  4 setHALInstrumentation     */ (void*)subhal_stub_void,
                /*  5 ping                      */ (void*)subhal_stub_void,
                /*  6 getDebugInfo              */ (void*)subhal_stub_void,
                /*  7 notifySyspropsChanged     */ (void*)subhal_stub_void,
                /*  8 linkToDeath               */ (void*)subhal_stub_void,
                /*  9 unlinkToDeath             */ (void*)subhal_stub_void,
                /* 10 (reserved IBase)          */ (void*)subhal_stub_void,
                /* 11 ~sub-HAL D1               */ (void*)subhal_stub_void,
                /* 12 ~sub-HAL D0               */ (void*)subhal_stub_void,
                /* 13 getSensorsList (1.0)      */ (void*)subhal_stub_void,
                /* 14 setOperationMode          */ (void*)subhal_set_operation_mode,
                /* 15 activate                  */ (void*)subhal_activate,
                /* 16 initialize (1.0)          */ (void*)subhal_stub_result,
                /* 17 batch                     */ (void*)subhal_batch,
                /* 18 flush                     */ (void*)subhal_flush,
                /* 19 injectSensorData (1.0)    */ (void*)subhal_stub_result,
                /* 20 registerDirectChannel     */ (void*)subhal_register_direct_channel,
                /* 21 unregisterDirectChannel   */ (void*)subhal_unregister_direct_channel,
                /* 22 configDirectReport        */ (void*)subhal_config_direct_report,
                /* 23 getSensorsList_2_1        */ (void*)subhal_get_sensors_list,
                /* 24 initialize_2_1            */ (void*)subhal_stub_result,
                /* 25 injectSensorData_2_1      */ (void*)subhal_inject_sensor_data,
                /* 26 getName                   */ (void*)subhal_get_name,
                /* 27 initialize(sp<cb>)        */ (void*)subhal_initialize,
        }};

struct SubHalModule {
    void** vptr;
};
SubHalModule gModule = {const_cast<void**>(&gVtable.slots[0])};

__attribute__((visibility("default"))) void* sensorsHalGetSubHal_2_1(uint32_t* version) {
    if (version != nullptr) *version = kSubHalVersion;
    return &gModule;
}
}  // extern "C"
