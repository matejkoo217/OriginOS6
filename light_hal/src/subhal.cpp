// SPDX-License-Identifier: MIT
// Light sub-HAL *frontend* for the AOSP multi-HAL 2.1 (HIDL sub-HAL) ABI.
// For MIUI 14 vendor for Xiaomi 13, OriginOS6.
#include <android/log.h>
#include <fcntl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/system_properties.h>
#include <sys/un.h>
#include <unistd.h>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <dlfcn.h>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include "hidl_abi.h"
#include "light_debug.h"
#include "light_ipc.h"

using android::hardware::Return;
using android::hardware::Status;
using android::hardware::Void;
using android::hardware::sensors::V1_0::Event;
using android::hardware::sensors::V1_0::OperationMode;
using android::hardware::sensors::V1_0::Result;
using android::hardware::sensors::V2_1::SensorInfo;

#define LOG_TAG "sensors-light"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, LOG_TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, __VA_ARGS__)
#define LOGD(...) __android_log_print(ANDROID_LOG_DEBUG, LOG_TAG, __VA_ARGS__)

namespace {
constexpr uint32_t kSubHalVersion = 0x02010000;
constexpr int32_t kLightHandle = 0x33;
constexpr int32_t kRawHandle = 0x83f;
constexpr int32_t kSceneHandle = 0x844;
constexpr int32_t kSceneWHandle = 0x845;
constexpr int32_t kLightType = 5;
constexpr int32_t kRawType = 33171111;
constexpr int32_t kSceneType = 66544;
constexpr int64_t kLightPostIntervalNs = 40LL * 1000000;
constexpr int64_t kReconnectDelayNs = 500LL * 1000000;
void* gHalProxyCallback = nullptr;
std::mutex gStateLock;
bool gLightActive = false;
bool gRawActive = false;
uint32_t gSceneMask = 0;
constexpr uint32_t kSceneBit = 1u;
constexpr uint32_t kSceneWBit = 2u;
int64_t gLastCalibratedNs = 0;
int64_t gLastLightPostNs = 0;
int64_t gLastLightPostLocalNs = 0;
int64_t gLightPostCount = 0;
int64_t gLightDropCount = 0;
int64_t gMaxPostGapNs = 0;
std::atomic<bool> gClientStarted{false};
std::atomic<bool> gClientRun{true};
std::atomic<int64_t> gFrames{0};
std::atomic<int64_t> gReconnects{0};
std::atomic<int64_t> gLastFrameNs{0};
std::atomic<int> gBackendFd{-1};

static int openOverwrite(const char* path) {
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0 && (errno == EACCES || errno == EPERM)) {
        unlink(path);
        fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    }
    return fd;
}
void incStrongCallback(void* cb) {
    if (cb == nullptr) return;
    void** vt = *(void***)cb;
    intptr_t vbase = (intptr_t)vt[-(intptr_t)light_hal::kVbaseOffsetSlot];
    if (vbase < -0x1000 || vbase > 0x1000) {
        LOGW("unexpected callback vbase offset %ld, callback may be short-lived", (long)vbase);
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
    CreateWakelockFn create = (CreateWakelockFn)vt[light_hal::kCallbackCreateScopedWakelock / 8];
    PostEventsFn post = (PostEventsFn)vt[light_hal::kCallbackPostEvents / 8];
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
int64_t gStateWrittenNs = 0;
constexpr int64_t kStateMinGapNs = 5000LL * 1000000;
void writeFrontState() {
    if (!light_hal::debugEnabled()) return;
    const int64_t now = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    if (now - gStateWrittenNs < kStateMinGapNs) return;
    gStateWrittenNs = now;
    char buf[320];
    int64_t lastFrame = gLastFrameNs.load();
    int n = snprintf(buf, sizeof(buf),
                     "front: frames=%lld last=%lldms reconnects=%lld | post light=%lld dropped=%lld "
                     "since=%lldms maxGap=%lldms | client(light=%d raw=%d scene=0x%x)\n",
                     (long long)gFrames.load(),
                     lastFrame ? (long long)((now - lastFrame) / 1000000) : -1LL,
                     (long long)gReconnects.load(), (long long)gLightPostCount,
                     (long long)gLightDropCount,
                     gLastLightPostLocalNs ? (long long)((now - gLastLightPostLocalNs) / 1000000)
                                           : -1LL,
                     (long long)(gMaxPostGapNs / 1000000), (int)gLightActive, (int)gRawActive,
                     gSceneMask);
    if (n <= 0) return;
    int fd = openOverwrite("/data/vendor/display/light_front");
    if (fd < 0) return;
    ssize_t w = write(fd, buf, (size_t)n);
    (void)w;
    close(fd);
}
bool readFull(int fd, void* dst, size_t len) {
    uint8_t* p = (uint8_t*)dst;
    size_t got = 0;
    while (got < len) {
        ssize_t n = read(fd, p + got, len - got);
        if (n <= 0) return false;
        got += (size_t)n;
    }
    return true;
}
void onFrame(const light_hal::Frame& f) {
    const int64_t now = (int64_t)f.tsNs;
    gFrames.fetch_add(1);
    gLastFrameNs.store(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
    writeFrontState();
    if (f.channelsValid != 0 && gRawActive) {
        postSensorEvent(kRawHandle, kRawType, f.ch, 4, now, false);
    }
    if (f.luxValid == 0) return;
    bool postLight = false, postScene = false, postSceneW = false;
    {
        std::lock_guard<std::mutex> lk(gStateLock);
        gLastCalibratedNs = now;
        if (!gLightActive && gSceneMask == 0) return;
        const int64_t local = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
        if (gLastLightPostLocalNs != 0) {
            const int64_t gap = local - gLastLightPostLocalNs;
            if (gap > gMaxPostGapNs) gMaxPostGapNs = gap;
            if (gap < kLightPostIntervalNs) {
                gLightDropCount++;
                return;
            }
        }
        gLastLightPostLocalNs = local;
        gLastLightPostNs = now;
        gLightPostCount++;
        postLight = gLightActive;
        postScene = (gSceneMask & kSceneBit) != 0;
        postSceneW = (gSceneMask & kSceneWBit) != 0;
    }
    const float lux = f.lux;
    if (postLight) postSensorEvent(kLightHandle, kLightType, &lux, 1, now, false);
    if (postScene) postSensorEvent(kSceneHandle, kSceneType, &lux, 1, now, false);
    if (postSceneW) postSensorEvent(kSceneWHandle, kSceneType, &lux, 1, now, true);
}
int connectBackend() {
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    sockaddr_un addr{};
    const socklen_t len = light_hal::sockAddr(&addr);
    if (connect(fd, (sockaddr*)&addr, len) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}
void clientLoop() {
    bool loggedUp = false;
    bool everConnected = false;
    while (gClientRun.load()) {
        int fd = connectBackend();
        if (fd < 0) {
            if (!loggedUp) {
                LOGW("backend not available yet (@%s), retrying", light_hal::kSocketName);
            }
            loggedUp = false;
            std::this_thread::sleep_for(std::chrono::nanoseconds(kReconnectDelayNs));
            continue;
        }
        if (everConnected) gReconnects.fetch_add(1);
        everConnected = true;
        gBackendFd.store(fd);
        LOGI("connected to light backend");
        loggedUp = true;
        light_hal::Frame f;
        while (readFull(fd, &f, sizeof(f))) {
            if (f.magic != light_hal::kFrameMagic) {
                LOGW("bad frame magic 0x%x, dropping backend", f.magic);
                break;
            }
            onFrame(f);
        }
        gBackendFd.store(-1);
        close(fd);
        LOGW("light backend went away, reconnecting");
    }
}
//🐥
SensorInfo makeLightInfo() {
    SensorInfo si{};
    si.sensorHandle = kLightHandle;
    si.name = hidl_string("TCS3720ALSPRX Ambient Light Sensor Non-wakeup");
    si.vendor = hidl_string("xiaomi");
    si.version = 66048;
    si.type = kLightType;
    si.typeAsString = hidl_string("");
    si.maxRange = 40960.0f;
    si.resolution = 1.0f;
    si.power = 0.1f;
    si.minDelay = 0;
    si.fifoReservedEventCount = 0;
    si.fifoMaxEventCount = 10000;
    si.requiredPermission = hidl_string("");
    si.maxDelay = 0;
    si.flags = 0x02;
    return si;
}
SensorInfo makeRawInfo() {
    SensorInfo si{};
    si.sensorHandle = kRawHandle;
    si.name = hidl_string("TCS3720 ALSPRX Ambient Light Sensor Raw Data Non-wakeup");
    si.vendor = hidl_string("xiaomi");
    si.version = 66048;
    si.type = kRawType;
    si.typeAsString = hidl_string("xiaomi.sensor.ambientlight.raw");
    si.maxRange = 65535.0f;
    si.resolution = 1.0f;
    si.power = 0.1f;
    si.minDelay = 0;
    si.fifoReservedEventCount = 0;
    si.fifoMaxEventCount = 10000;
    si.requiredPermission = hidl_string("");
    si.maxDelay = 0;
    si.flags = 0x06;
    return si;
}
SensorInfo makeSceneInfo(int32_t handle, bool wakeup) {
    SensorInfo si{};
    si.sensorHandle = handle;
    si.name = hidl_string(wakeup ? "Ambient Light Scene Sensor Wakeup"
                                 : "Ambient Light Scene Sensor Non-wakeup");
    si.vendor = hidl_string("vivo");
    si.version = 1;
    si.type = kSceneType;
    si.typeAsString = hidl_string("android.sensor.ambient_light_scene");
    si.maxRange = 40960.0f;
    si.resolution = 1.0f;
    si.power = 0.1f;
    si.minDelay = 0;
    si.fifoReservedEventCount = 0;
    si.fifoMaxEventCount = 10000;
    si.requiredPermission = hidl_string("");
    si.maxDelay = 0;
    si.flags = wakeup ? 0x03 : 0x02;
    return si;
}
}  // namespace
void lightHalPostStats(char* out, size_t len) {
    std::lock_guard<std::mutex> lk(gStateLock);
    const int64_t local = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    char since[24];
    if (gLastLightPostLocalNs == 0) {
        snprintf(since, sizeof(since), "n/a");
    } else {
        snprintf(since, sizeof(since), "%lldms",
                 (long long)((local - gLastLightPostLocalNs) / 1000000));
    }
    snprintf(out, len,
             "post: light=%lld dropped=%lld since=%s maxGap=%lldms client(light=%d raw=%d "
             "scene=0x%x) frames=%lld",
             (long long)gLightPostCount, (long long)gLightDropCount, since,
             (long long)(gMaxPostGapNs / 1000000), (int)gLightActive, (int)gRawActive, gSceneMask,
             (long long)gFrames.load());
}
extern "C" {
Return<void> subhal_debug(void* self, const hidl_handle* fd, const hidl_vec<hidl_string>* args) {
    return Void();
}
Return<Result> subhal_set_operation_mode(void* self, int32_t mode) {
    return Result::OK;
}
Return<Result> subhal_activate(void* self, int32_t handle, bool enable) {
    if (handle != kLightHandle && handle != kSceneHandle && handle != kSceneWHandle &&
        handle != kRawHandle) {
        return Result::BAD_VALUE;
    }
    LOGDBG("activate handle=0x%x enable=%d", handle, (int)enable);
    std::lock_guard<std::mutex> lk(gStateLock);
    if (handle == kLightHandle) {
        gLightActive = enable;
    } else if (handle == kSceneHandle) {
        if (enable) gSceneMask |= kSceneBit; else gSceneMask &= ~kSceneBit;
    } else if (handle == kSceneWHandle) {
        if (enable) gSceneMask |= kSceneWBit; else gSceneMask &= ~kSceneWBit;
    } else {
        gRawActive = enable;
    }
    if (enable && (handle == kLightHandle || handle == kSceneHandle || handle == kSceneWHandle)) {
        const int fd = gBackendFd.load();
        if (fd >= 0) {
            const uint8_t ctl = light_hal::kCtlRearm;
            ssize_t n = send(fd, &ctl, 1, MSG_DONTWAIT | MSG_NOSIGNAL);
            (void)n;
        }
    }
    gLastCalibratedNs = 0;
    gLastLightPostNs = 0;
    gLastLightPostLocalNs = 0;
    gMaxPostGapNs = 0;
    return Result::OK;
}
// 🐥
Return<Result> subhal_batch(void* self, int32_t handle, int64_t periodNs, int64_t latencyNs) {
    return Result::OK;
}
Return<Result> subhal_flush(void* self, int32_t handle) {
    return Result::OK;
}
Return<void> subhal_get_sensors_list(void* self, const std::function<void(const hidl_vec<SensorInfo>&)>* cb) {
    std::vector<SensorInfo> list;
    list.push_back(makeLightInfo());
    list.push_back(makeRawInfo());
    list.push_back(makeSceneInfo(kSceneHandle, false));
    list.push_back(makeSceneInfo(kSceneWHandle, true));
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
std::string subhal_get_name(void* self) { return std::string("sensors.light"); }
Return<Result> subhal_initialize(void* self, const void* callbackSp) {
    void* cb = (callbackSp != nullptr) ? *(void* const*)callbackSp : nullptr;
    LOGI("initialize callback=%p", cb);
    if (cb != nullptr) {
        incStrongCallback(cb);
        gHalProxyCallback = cb;
    }
    if (!gClientStarted.exchange(true)) {
        std::thread(clientLoop).detach();
    }
    {
        std::lock_guard<std::mutex> lk(gStateLock);
        gLastLightPostLocalNs = 0;
        gMaxPostGapNs = 0;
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
//🐥
__attribute__((visibility("default"))) void* sensorsHalGetSubHal_2_1(uint32_t* version) {
    if (version != nullptr) *version = kSubHalVersion;
    return &gModule;
}
}  // extern "C"
