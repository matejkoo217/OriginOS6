// SPDX-License-Identifier: MIT
// For MIUI 14 vendor for Xiaomi 13, OriginOS6.
#include "light_engine.h"
#include "light_debug.h"
#include <android/log.h>
#include <sys/system_properties.h>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <dlfcn.h>
#include <chrono>
#include <cstddef>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <unistd.h>

#define LOG_TAG "sensors-light"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, LOG_TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, __VA_ARGS__)
#define LOGD(...) __android_log_print(ANDROID_LOG_DEBUG, LOG_TAG, __VA_ARGS__)

void lightHalPostStats(char* out, size_t len) __attribute__((weak));

namespace {
constexpr char kCreateSymbol[] = "_ZN13ssc_interface6createE19ssc_connection_type15ssc_conn_config";
constexpr char kDestroySymbol[] = "_ZN13ssc_interfaceD1Ev";
constexpr sensor_uid kLightSuid = {1103175175223494815ULL, 14038004250674766477ULL};
constexpr sensor_uid kRawSuid = {17238055035138963352ULL, 6315905935778584253ULL};
constexpr uint32_t kMsgSensorConfig = 513;
constexpr uint32_t kMsgOnChangeConfig = 514;
constexpr uint32_t kMsgDisable = 10;
constexpr uint32_t kMsgStdSensorEvent = 1025;
constexpr uint32_t kMsgStdSensorConfigEvent = 513;
uint32_t gLightMsgId = kMsgOnChangeConfig;
uint32_t gRawMsgId = kMsgOnChangeConfig;
uint32_t gDelivery = 1;
constexpr float kStreamRateHz = 20.0f;
constexpr int64_t kSlowHeartbeatNs = 500LL * 1000000;
float gLastRawCount = -1.0f;
int64_t gLastRawCountNs = 0;
float gLastLightValue = -1.0f;
int64_t gLastLightValueNs = 0;

void loadEnvOverrides() {
    const char* v;
    if ((v = getenv("LIGHT_HAL_MSGID")) != nullptr) gLightMsgId = (uint32_t)atoi(v);
    if ((v = getenv("LIGHT_HAL_RAW_MSGID")) != nullptr) gRawMsgId = (uint32_t)atoi(v);
    if ((v = getenv("LIGHT_HAL_DELIVERY")) != nullptr) gDelivery = (uint32_t)atoi(v);
}
int64_t nowNs() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
int64_t nowBootNs() {
    struct timespec ts;
    clock_gettime(CLOCK_BOOTTIME, &ts);
    return (int64_t)ts.tv_sec * 1000000000LL + (int64_t)ts.tv_nsec;
}
constexpr int64_t kTsPlausibleWindowNs = 5LL * 1000000000;
constexpr int64_t kTsWarnIntervalNs = 10LL * 1000000000;
bool gTsBadActive = false;
int64_t gLastSinkTs[2] = {0, 0};
int64_t gLastSkewNs[2] = {0, 0};
int64_t gTsBadCount = 0;
int64_t gTsBadLoggedNs = 0;
int64_t sanitizeTs(uint64_t raw, int idx, const char* what) {
    const int64_t local = nowBootNs();
    const int64_t ts = (int64_t)raw;
    const int64_t last = gLastSinkTs[idx];
    const bool wild = ts <= 0 || ts > local + kTsPlausibleWindowNs || ts < local - kTsPlausibleWindowNs;
    const bool backwards = last != 0 && ts <= last;
    if (!wild && !backwards) {
        gLastSinkTs[idx] = ts;
        gLastSkewNs[idx] = ts - local;
        if (gTsBadActive) {
            gTsBadActive = false;
            LOGI("event timestamps sane again (%lld substituted)", (long long)gTsBadCount);
        }
        return ts;
    }
    int64_t out = local;
    if (out <= last) out = last + 1;
    gLastSinkTs[idx] = out;
    gTsBadCount++;
    if (!gTsBadActive || local - gTsBadLoggedNs > kTsWarnIntervalNs) {
        gTsBadLoggedNs = local;
        gTsBadActive = true;
        LOGW("%s timestamp %lld (%s, last %lld, local %lld, %lld total): using %lld", what,
             (long long)ts, wild ? "off the local clock" : "went backwards", (long long)last,
             (long long)local, (long long)gTsBadCount, (long long)out);
    }
    return out;
}
struct LuxPoint {
    float count;
    float lux;
};
constexpr LuxPoint kLuxTable[] = {
#include "lux_table.inc"
};
float luxFromCount(float count) {
    constexpr size_t n = sizeof(kLuxTable) / sizeof(kLuxTable[0]);
    if (count <= kLuxTable[0].count) return kLuxTable[0].lux;
    if (count >= kLuxTable[n - 1].count) return kLuxTable[n - 1].lux;
    const float x = log10f(count);
    size_t i = 0;
    while (i + 2 < n && kLuxTable[i + 1].count < count) i++;
    const float x0 = log10f(kLuxTable[i].count);
    const float x1 = log10f(kLuxTable[i + 1].count);
    const float t = (x - x0) / (x1 - x0);
    return kLuxTable[i].lux + t * (kLuxTable[i + 1].lux - kLuxTable[i].lux);
}
constexpr float kDefaultScaleMul = 1.0f;
constexpr int64_t kScaleCacheNs = 2000000000LL;
constexpr float kLuxFloor = 0.051f;

float gScaleMul = kDefaultScaleMul;
float gLuxOverride = -1.0f;
constexpr int64_t kLightTriggerNs = 10LL * 1000000000;
float gLastGoodLux = -1.0f;
int64_t gLastGoodLuxNs = 0;
float gPrevLightValue = -1.0f;
int64_t gLastLightTriggerNs = 0;
int64_t gLastCreateMs = -1;
float gOverrideLogged = -2.0f;
int64_t gScaleReadNs = 0;
float gScaleLogged = -1.0f;
float readScaleProp(const char* name, float fallback) {
    char buf[PROP_VALUE_MAX] = {0};
    if (__system_property_get(name, buf) > 0) {
        float v = strtof(buf, nullptr);
        if (v > 0.0f && v <= 100.0f) return v;
    }
    return fallback;
}
void refreshScales() {
    const int64_t now = nowNs();
    if (now - gScaleReadNs <= kScaleCacheNs) return;
    gScaleReadNs = now;
    gScaleMul = readScaleProp("persist.vendor.light_hal.scale_mul", kDefaultScaleMul);
    {
        char buf[PROP_VALUE_MAX] = {0};
        float ov = -1.0f;
        if (__system_property_get("persist.vendor.light_hal.lux_override", buf) > 0) {
            ov = strtof(buf, nullptr);
            if (ov < 0.0f || ov > 20000.0f) {
                ov = -1.0f;
            } else if (ov < kLuxFloor) {
                LOGW("lux_override %f below the sensor's floor, clamping to %f", (double)ov,
                     (double)kLuxFloor);
                ov = kLuxFloor;
            }
        }
        gLuxOverride = ov;
    }
    if (gScaleMul != gScaleLogged || gLuxOverride != gOverrideLogged) {
        gScaleLogged = gScaleMul;
        gOverrideLogged = gLuxOverride;
        LOGI("mapping: scale_mul=%f override=%f", gScaleMul, gLuxOverride);
    }
}
constexpr int64_t kPanelCacheNs = 300LL * 1000000;
constexpr int64_t kPanelOffProbeNs = 60LL * 1000000000;
constexpr int64_t kBridgeRatioFreshNs = 3LL * 1000000000;
constexpr float kBridgeRatioMin = 0.01f;
constexpr float kBridgeRatioMax = 10000.0f;
constexpr float kBridgeCountMax = 400000.0f;
int gPanelOnState = -1;
int64_t gPanelReadNs = 0;
float gLightToRaw = 0.0f;
constexpr char kRatioPath[] = "/data/vendor/display/light_ratio";
constexpr int64_t kRatioSaveMinNs = 10LL * 1000000000LL;
int64_t gRatioSavedNs = 0;
bool panelOn() {
    const int64_t now = nowNs();
    if (gPanelOnState >= 0 && now - gPanelReadNs < kPanelCacheNs) return gPanelOnState == 1;
    gPanelReadNs = now;
    char buf[PROP_VALUE_MAX] = {0};
    if (__system_property_get("debug.tracing.screen_state", buf) > 0 && buf[0] != 0) {
        gPanelOnState = (buf[0] == '2') ? 1 : 0;
        return gPanelOnState == 1;
    }
    const char* paths[] = {"/sys/class/vts/vivo_ts/status/lcd_on", "/sys/lcm/screen_on"};
    for (const char* path : paths) {
        int fd = open(path, O_RDONLY | O_CLOEXEC);
        if (fd < 0) continue;
        char b[8] = {0};
        ssize_t n = read(fd, b, sizeof(b) - 1);
        close(fd);
        if (n <= 0) continue;
        gPanelOnState = (b[0] == '1') ? 1 : 0;
        return gPanelOnState == 1;
    }
    gPanelOnState = 1;
    return true;
}
void loadLightRatio() {
    int fd = open(kRatioPath, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return;
    char b[32] = {0};
    ssize_t n = read(fd, b, sizeof(b) - 1);
    close(fd);
    if (n <= 0) return;
    char* end = nullptr;
    const float v = strtof(b, &end);
    if (end == b || !(v > kBridgeRatioMin) || !(v < kBridgeRatioMax)) return;
    gLightToRaw = v;
    LOGI("loaded light ratio %.1f from %s", (double)v, kRatioPath);
}
void saveLightRatio() {
    const int64_t now = nowNs();
    if (gRatioSavedNs != 0 && now - gRatioSavedNs < kRatioSaveMinNs) return;
    gRatioSavedNs = now;
    char b[32];
    const int n = snprintf(b, sizeof(b), "%.3f\n", (double)gLightToRaw);
    if (n <= 0) return;
    int fd = open(kRatioPath, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) return;
    const ssize_t w = write(fd, b, (size_t)n);
    (void)w;
    close(fd);
}
void learnLightRatio(float rawCount, float lightValue, int64_t lightNs, int64_t now) {
    if (!(lightValue > 1.0f) || lightNs == 0 || now - lightNs > kBridgeRatioFreshNs) return;
    if (!(rawCount > 1.0f)) return;
    const float r = rawCount / lightValue;
    if (!(r > kBridgeRatioMin) || !(r < kBridgeRatioMax)) return;
    if (gLightToRaw > 0.0f) {
        const float band = gLightToRaw;
        if (r > band * 2.0f || r < band * 0.5f) {
            gLightToRaw = r;
        } else {
            gLightToRaw = 0.8f * gLightToRaw + 0.2f * r;
        }
    } else {
        gLightToRaw = r;
    }
    saveLightRatio();
}
float bridgedLux(float lightValue) {
    if (!(lightValue > 1.0f) || !(gLightToRaw > 0.0f)) return -1.0f;
    const float count = lightValue * gLightToRaw;
    if (!(count > 1.0f) || count > kBridgeCountMax) return -1.0f;
    const float lux = luxFromCount(count) * gScaleMul;
    if (!std::isfinite(lux) || !(lux > 0.0f)) return -1.0f;
    return lux;
}
constexpr int64_t kBootstrapNs = 2500LL * 1000000;
constexpr int64_t kFastHeartbeatNs = 200LL * 1000000;
constexpr int64_t kHealthRecreateQuietSends = 8;
constexpr int64_t kWatchdogTickNs = 250LL * 1000000;
constexpr int64_t kMinHealthEvents = 5;
constexpr int64_t kQuietWindowNs = 10LL * 1000000000;
constexpr int64_t kPanelOffArmNs = 2LL * 1000000000;
constexpr int64_t kLightQuietWindowNs = 30LL * 1000000000;
constexpr int kMaxRebuilds = 3;
constexpr int64_t kRebuildMinIntervalNs = 60LL * 1000000000;
constexpr int64_t kRearmDebounceNs = 1LL * 1000000000;
constexpr int64_t kRearmLiveNs = 2LL * 1000000000;

void putVarint(std::string& out, uint64_t v) {
    while (v >= 0x80) {
        out.push_back((char)((v & 0x7f) | 0x80));
        v >>= 7;
    }
    out.push_back((char)v);
}
void putTag(std::string& out, uint32_t field, uint32_t wire) {
    putVarint(out, ((uint64_t)field << 3) | wire);
}
void putBytes(std::string& out, uint32_t field, const void* data, size_t len) {
    putTag(out, field, 2);
    putVarint(out, len);
    out.append((const char*)data, len);
}
void putString(std::string& out, uint32_t field, const std::string& s) {
    putBytes(out, field, s.data(), s.size());
}
void putFixed32(std::string& out, uint32_t field, uint32_t v) {
    putTag(out, field, 5);
    char b[4];
    memcpy(b, &v, 4);
    out.append(b, 4);
}
void putFloat(std::string& out, uint32_t field, float f) {
    uint32_t v;
    memcpy(&v, &f, 4);
    putFixed32(out, field, v);
}
void putFixed64(std::string& out, uint32_t field, uint64_t v) {
    putTag(out, field, 1);
    char b[8];
    memcpy(b, &v, 8);
    out.append(b, 8);
}
//🐥
struct PbCursor {
    const uint8_t* p;
    const uint8_t* end;
    bool eof() const { return p >= end; }
    bool varint(uint64_t& v) {
        v = 0;
        int shift = 0;
        while (p < end && shift < 64) {
            uint8_t b = *p++;
            v |= (uint64_t)(b & 0x7f) << shift;
            if (!(b & 0x80)) return true;
            shift += 7;
        }
        return false;
    }
    bool key(uint32_t& field, uint32_t& wire) {
        uint64_t k;
        if (!varint(k)) return false;
        field = (uint32_t)(k >> 3);
        wire = (uint32_t)(k & 7);
        return true;
    }
    bool bytes(const uint8_t*& data, size_t& len) {
        uint64_t l;
        if (!varint(l)) return false;
        if ((uint64_t)(end - p) < l) return false;
        data = p;
        len = (size_t)l;
        p += l;
        return true;
    }
    bool skip(uint32_t wire) {
        uint64_t v;
        switch (wire) {
            case 0:
                return varint(v);
            case 1:
                if (end - p < 8) return false;
                p += 8;
                return true;
            case 2: {
                const uint8_t* d;
                size_t l;
                return bytes(d, l);
            }
            case 5:
                if (end - p < 4) return false;
                p += 4;
                return true;
            default:
                return false;
        }
    }
};
bool decodeStdSensorEvent(const uint8_t* data, size_t len, std::vector<float>& out) {
    out.clear();
    PbCursor c{data, data + len};
    while (!c.eof()) {
        uint32_t field, wire;
        if (!c.key(field, wire)) return false;
        if (field == 1 && wire == 5) {
            if (c.end - c.p < 4) return false;
            float f;
            memcpy(&f, c.p, 4);
            c.p += 4;
            out.push_back(f);
        } else if (field == 1 && wire == 2) {
            const uint8_t* d;
            size_t l;
            if (!c.bytes(d, l)) return false;
            if (l % 4 != 0) return false;
            for (size_t i = 0; i < l; i += 4) {
                float f;
                memcpy(&f, d + i, 4);
                out.push_back(f);
            }
        } else if (!c.skip(wire)) {
            return false;
        }
    }
    return true;
}
} //namespace end

SscEngine::SscEngine() {
    mSources[kSourceLight].suid = kLightSuid;
    mSources[kSourceRaw].suid = kRawSuid;
}
SscEngine::~SscEngine() { shutdown(); }
std::string SscEngine::buildRequest(const sensor_uid& suid, uint32_t msgId, bool withRate, float rateHz) {
    std::string suidMsg;
    putFixed64(suidMsg, 1, suid.low);
    putFixed64(suidMsg, 2, suid.high);
    std::string req;
    {
        std::string batching;
        putTag(batching, 1, 0);
        putVarint(batching, 0);
        putBytes(req, 1, batching.data(), batching.size());
    }
    if (withRate) {
        std::string cfg;
        putFloat(cfg, 1, rateHz);
        putBytes(req, 2, cfg.data(), cfg.size());
    }
    std::string susp;
    {
        putTag(susp, 1, 0);
        putVarint(susp, 1);
        putTag(susp, 2, 0);
        putVarint(susp, gDelivery);
    }
    std::string msg;
    putBytes(msg, 1, suidMsg.data(), suidMsg.size());
    putFixed32(msg, 2, msgId);
    putBytes(msg, 3, susp.data(), susp.size());
    putBytes(msg, 4, req.data(), req.size());
    return msg;
}
void SscEngine::registerCallbacksLocked(Source src) {
    void* iface = mIface[src];
    void** vt = *(void***)iface;
    mRegisterCbFn = vt[0];
    mSendRequestFn[src] = vt[1];
    typedef void (*RegisterCbFn)(void*, sensor_uid, std::function<void(uint32_t, uint64_t)>, std::function<void(int)>, std::function<void(const uint8_t*, size_t, uint64_t)>);
    const uint32_t gen = mGeneration.fetch_add(1) + 1;
    mSourceGen[src].store(gen, std::memory_order_release);
    mRespCb[src] = [this, src, gen](uint32_t msgId, uint64_t ts) {
        if (gen != mSourceGen[src].load(std::memory_order_acquire)) return;
        onResponse(msgId, ts, src);
    };
    mErrCb[src] = [this, src, gen](int error) {
        if (gen != mSourceGen[src].load(std::memory_order_acquire)) return;
        onError(error, src);
    };
    mEvtCb[src] = [this, src, gen](const uint8_t* data, size_t size, uint64_t ts) {
        if (gen != mSourceGen[src].load(std::memory_order_acquire)) return;
        onEvent(data, size, ts, src);
    };
    ((RegisterCbFn)mRegisterCbFn)(iface, mSources[src].suid, mRespCb[src], mErrCb[src],
                                 mEvtCb[src]);
}
bool SscEngine::init() {
    if (mStarted) return true;
    if (!light_hal::debugEnabled()) unlink("/data/vendor/display/light_state");
    loadEnvOverrides();
    loadLightRatio();
    mLibHandle = dlopen("libssc.so", RTLD_NOW | RTLD_LOCAL);
    if (mLibHandle == nullptr) {
        mLibHandle = dlopen("/vendor/lib64/libssc.so", RTLD_NOW | RTLD_LOCAL);
    }
    if (mLibHandle == nullptr) {
        LOGE("dlopen libssc.so failed: %s", dlerror());
        return false;
    }
    mCreateFn = dlsym(mLibHandle, kCreateSymbol);
    if (mCreateFn == nullptr) {
        LOGE("dlsym create failed: %s", dlerror());
        return false;
    }
    mDestroyFn = dlsym(mLibHandle, kDestroySymbol);
    if (mDestroyFn == nullptr) {
        LOGW("dlsym %s failed: %s -- rebuilds will leak ssc sessions", kDestroySymbol,
             dlerror());
    }
    typedef void* (*CreateFn)(uint32_t, void*);
    for (int i = 0; i < kSourceCount; i++) {
        mIface[i] = ((CreateFn)mCreateFn)(0, nullptr);
        if (mIface[i] == nullptr) {
            LOGE("ssc_interface::create returned null (source %d)", i);
            for (int k = 0; k < i; k++) destroyInterface(mIface[k]);
            for (int k = 0; k < kSourceCount; k++) {
                mIface[k] = nullptr;
                mSendRequestFn[k] = nullptr;
            }
            return false;
        }
        LOGI("ssc_interface created for source %d: %p", i, mIface[i]);
        registerCallbacksLocked((Source)i);
    }
    mStartedNs = nowNs();
    mRun = true;
    mStarted = true;
    mWatchdog = std::thread([this] { watchdogLoop(); });
    LOGI("engine started (light=%016llx/%016llx raw=%016llx/%016llx)",
         (unsigned long long)kLightSuid.low, (unsigned long long)kLightSuid.high,
         (unsigned long long)kRawSuid.low, (unsigned long long)kRawSuid.high);
    return true;
}
bool SscEngine::sendRequest(Source src, const std::string& msg) {
    if (mIface[src] == nullptr || mSendRequestFn[src] == nullptr) return false;
    typedef void (*SendRequestFn)(void*, sensor_uid, bool, std::string);
    ((SendRequestFn)mSendRequestFn[src])(mIface[src], mSources[src].suid, true, msg);
    return true;
}
bool SscEngine::sendConfigLocked(Source src, bool enable) {
    uint32_t msgId = enable ? (src == kSourceLight ? gLightMsgId : gRawMsgId) : kMsgDisable;
    if (getenv("LIGHT_HAL_ATTR") != nullptr) msgId = 1;
    bool withRate = enable && msgId == kMsgSensorConfig;
    std::string msg = buildRequest(mSources[src].suid, msgId, withRate, kStreamRateHz);
    bool ok = sendRequest(src, msg);
    if (!ok || getenv("LIGHT_HAL_VERBOSE") != nullptr) {
        LOGI("sendConfig src=%d enable=%d -> %s (%zu bytes)", (int)src, (int)enable,
             ok ? "ok" : "fail", msg.size());
    }
    return ok;
}
bool SscEngine::sendConfig(Source src, bool enable) {
    std::lock_guard<std::mutex> lk(mSendLock);
    return sendConfigLocked(src, enable);
}
void SscEngine::kickLocked() {
    mKick = true;
    mWake.notify_one();
}
void SscEngine::updateDesiredLocked(const char* why) {
    const bool light = mLightClient;
    const bool raw = mRawClient || mLightClient;
    SourceState& l = mSources[kSourceLight];
    if (l.active != light) {
        l.active = light;
        l.healthFails = 0;
        if (light) {
            mRebuilds.store(0, std::memory_order_relaxed);
        }
        LOGI("configureSource src=0 active=%d (%s)", (int)light, why);
    }
    SourceState& r = mSources[kSourceRaw];
    if (r.active != raw) {
        r.active = raw;
        r.healthFails = 0;
        LOGI("configureSource src=1 active=%d (%s)", (int)raw,
             (raw && !mRawClient) ? "raw-for-light" : why);
    }
    kickLocked();
}
void SscEngine::setSensorActive(int32_t type, bool active) {
    std::lock_guard<std::mutex> lk(mLock);
    if (type == kLightType) {
        mLightClient = active;
        updateDesiredLocked("light-client");
    } else if (type == kRawType) {
        mRawClient = active;
        updateDesiredLocked("raw-client");
    }
}
void SscEngine::rearm(const char* why) {
    std::lock_guard<std::mutex> lk(mLock);
    for (int i = 0; i < kSourceCount; i++) {
        if (!mSources[i].active) continue;
        mSources[i].configured = false;
        mSources[i].lastSendNs = 0;
    }
    LOGI("rearm (%s)", why);
    kickLocked();
}
void SscEngine::requestRearm(const char* why) {
    LOGI("rearm requested (%s)", why);
    mForceRearm.store(true, std::memory_order_relaxed);
    rearm(why);
}
void SscEngine::maybeEnableFallback(Source stalled) {
    if (stalled != kSourceRaw) return;
    bool expected = false;
    if (!mFallback.compare_exchange_strong(expected, true, std::memory_order_relaxed)) return;
    std::lock_guard<std::mutex> lk(mLock);
    LOGW("enabling light-source lux fallback (light client=%d)", (int)mLightClient);
    updateDesiredLocked("raw-fallback");
}
void SscEngine::markResubscribeLocked(Source src, const char* why) {
    SourceState& s = mSources[src];
    if (!s.active) return;
    s.configured = false;
    s.needsDisable = true;
    s.lastSendNs = 0;
    s.lastResubscribeNs = nowNs();
    s.resubCount++;
    LOGI("resubscribe src=%d (%s) #%lld", (int)src, why, (long long)s.resubCount);
    kickLocked();
}
bool SscEngine::applySource(Source src, bool enable) {
    const bool ok = sendConfig(src, enable);
    LOGI("applySource src=%d enable=%d -> %s", (int)src, (int)enable, ok ? "ok" : "fail");
    std::lock_guard<std::mutex> lk(mLock);
    SourceState& s = mSources[src];
    if (ok) {
        s.configured = enable;
        if (enable) {
            const int64_t now = nowNs();
            s.lastEventNs = now;
            s.lastSampleNs = now;
            s.lastSendNs = now;
            s.fastUntilNs = now + kBootstrapNs;
        }
    } else {
        s.configured = !enable;
    }
    return ok;
}
void SscEngine::formatStateLocked(char* buf, size_t len, int64_t now) {
    char post[192];
    post[0] = 0;
    if (lightHalPostStats != nullptr) lightHalPostStats(post, sizeof(post));
    const SourceState& l = mSources[kSourceLight];
    const SourceState& r = mSources[kSourceRaw];
    snprintf(buf, len,
                     "lux=%.1f raw_count=%.0f light_value=%.0f fallback=%d rebuilds=%d "
                     "total_rebuilds=%d "
                     "light_active=%d light_cfg=%d light_fails=%d light_ev=%lld light_smp=%lld "
                     "light_slast_ms=%lld raw_active=%d raw_cfg=%d raw_fails=%d raw_ev=%lld "
                     "raw_smp=%lld raw_slast_ms=%lld resub_light=%lld resub_raw=%lld "
                     "last_create_ms=%lld panel=%d light_ratio=%.1f bridge_lux=%.1f\n%s\n",
                     (double)l.lastLux, (double)gLastRawCount, (double)gLastLightValue,
                     (int)mFallback.load(std::memory_order_relaxed), mRebuilds.load(),
                     mTotalRebuilds.load(std::memory_order_relaxed), (int)l.active,
                     (int)l.configured, l.healthFails, (long long)l.eventCount,
                     (long long)l.sampleCount,
                     l.lastSampleNs ? (long long)((now - l.lastSampleNs) / 1000000) : -1LL,
                     (int)r.active, (int)r.configured, r.healthFails, (long long)r.eventCount,
                     (long long)r.sampleCount,
                     r.lastSampleNs ? (long long)((now - r.lastSampleNs) / 1000000) : -1LL,
                     (long long)l.resubCount, (long long)r.resubCount, (long long)gLastCreateMs,
                     panelOn() ? 1 : 0, (double)gLightToRaw, (double)bridgedLux(gLastLightValue),
                     post);
}
static int openOverwrite(const char* path) {
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0 && (errno == EACCES || errno == EPERM)) {
        unlink(path);
        fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    }
    return fd;
}

static void writeStateFile(const char* buf) {
    int fd = openOverwrite("/data/vendor/display/light_state");
    if (fd < 0) return;
    ssize_t w = write(fd, buf, strlen(buf));
    (void)w;
    close(fd);
}
void SscEngine::logStatsLocked(int64_t now) {
    if (!light_hal::debugEnabled()) return;
    LOGI("stats: light(%s) events=%lld samples=%lld slast=%lldms raw=%.0f lux=%.1f (mul %.3f ovr %.1f) | raw(%s) events=%lld samples=%lld slast=%lldms",
         mSources[kSourceLight].active ? "on" : "off",
         (long long)mSources[kSourceLight].eventCount,
         (long long)mSources[kSourceLight].sampleCount,
         (long long)(mSources[kSourceLight].lastSampleNs
                             ? (now - mSources[kSourceLight].lastSampleNs) / 1000000
                             : -1),
         (double)mSources[kSourceLight].lastRaw,
         (double)mSources[kSourceLight].lastLux, (double)gScaleMul,
         (double)gLuxOverride,
         mSources[kSourceRaw].active ? "on" : "off",
         (long long)mSources[kSourceRaw].eventCount,
         (long long)mSources[kSourceRaw].sampleCount,
         (long long)(mSources[kSourceRaw].lastSampleNs
                             ? (now - mSources[kSourceRaw].lastSampleNs) / 1000000
                             : -1));
    LOGI("state: light(act=%d cfg=%d fails=%d) raw(act=%d cfg=%d fails=%d) fallback=%d rebuilds=%d total=%d lastRebuildAgo=%lldms",
         mSources[kSourceLight].active, mSources[kSourceLight].configured,
         mSources[kSourceLight].healthFails,
         mSources[kSourceRaw].active, mSources[kSourceRaw].configured,
         mSources[kSourceRaw].healthFails,
         mFallback.load(std::memory_order_relaxed), mRebuilds.load(),
         mTotalRebuilds.load(std::memory_order_relaxed),
         mLastRebuildNs.load() ? (long long)((now - mLastRebuildNs.load()) / 1000000) : -1LL);
    LOGI("resub: light=%lld last=%lldms raw=%lld last=%lldms",
         (long long)mSources[kSourceLight].resubCount,
         mSources[kSourceLight].lastResubscribeNs
                 ? (long long)((now - mSources[kSourceLight].lastResubscribeNs) / 1000000)
                 : -1LL,
         (long long)mSources[kSourceRaw].resubCount,
         mSources[kSourceRaw].lastResubscribeNs
                 ? (long long)((now - mSources[kSourceRaw].lastResubscribeNs) / 1000000)
                 : -1LL);
    if (gLastLightValue > 0.0f && gLastRawCount >= 0.0f) {
        LOGI("pair: rawCount=%.0f (%lldms old) lightValue=%.0f (%lldms old) light*100=%.0f ratio=%.1f",
             (double)gLastRawCount,
             gLastRawCountNs ? (long long)((now - gLastRawCountNs) / 1000000) : -1LL,
             (double)gLastLightValue,
             gLastLightValueNs ? (long long)((now - gLastLightValueNs) / 1000000) : -1LL,
             (double)(gLastLightValue * 100.0f), (double)(gLastRawCount / gLastLightValue));
    }
    LOGI("held: lux=%.1f, lastCreate=%lldms, panel=%d light_ratio=%.1f bridge_lux=%.1f",
         (double)gLastGoodLux, (long long)gLastCreateMs, panelOn() ? 1 : 0,
         (double)gLightToRaw, (double)bridgedLux(gLastLightValue));
    LOGI("clock: skew raw=%+lldms light=%+lldms | age raw=%lldms light=%lldms | substituted=%lld",
         gLastSinkTs[1] ? (long long)(gLastSkewNs[1] / 1000000) : 0LL,
         gLastSinkTs[0] ? (long long)(gLastSkewNs[0] / 1000000) : 0LL,
         gLastSinkTs[1] ? (long long)((nowBootNs() - gLastSinkTs[1]) / 1000000) : -1LL,
         gLastSinkTs[0] ? (long long)((nowBootNs() - gLastSinkTs[0]) / 1000000) : -1LL,
         (long long)gTsBadCount);
    if (lightHalPostStats != nullptr) {
        char buf[192];
        buf[0] = 0;
        lightHalPostStats(buf, sizeof(buf));
        if (buf[0] != 0) LOGI("%s", buf);
    }
}
void SscEngine::onResponse(uint32_t msgId, uint64_t ts, Source src) {
    if (light_hal::debugEnabled())
        LOGD("resp src=%d msg=%u ts=%llu", (int)src, msgId, (unsigned long long)ts);
    std::lock_guard<std::mutex> lk(mLock);
}
void SscEngine::onError(int error, Source src) {
    LOGW("ssc error src=%d err=%d", (int)src, error);
    {
        std::lock_guard<std::mutex> lk(mLock);
        mSources[src].configured = false;
    }
    if (mErrorSink) mErrorSink("ssc-error");
}
static FILE* gDumpFile = nullptr;
void SscEngine::onEvent(const uint8_t* data, size_t size, uint64_t ts, Source src) {
    const int64_t now = nowNs();
    if (gDumpFile == nullptr) {
        const char* f = getenv("LIGHT_HAL_DUMPFILE");
        if (f != nullptr) gDumpFile = fopen(f, "wb");
    }
    if (gDumpFile != nullptr && size > 0) {
        uint8_t hdr[12];
        uint32_t s = (uint32_t)size;
        uint32_t st = (uint32_t)src;
        memcpy(hdr, &s, 4);
        memcpy(hdr + 4, &st, 4);
        memcpy(hdr + 8, &ts, 4);
        fwrite(hdr, 1, 12, gDumpFile);
        fwrite(data, 1, size, gDumpFile);
        fflush(gDumpFile);
    }
    bool gotSample = false;
    std::vector<float> values;
    {
        std::lock_guard<std::mutex> lk(mLock);
        mSources[src].lastEventNs = now;
        mSources[src].eventCount++;
        mSources[src].healthFails = 0;
            if (light_hal::debugEnabled() && mSources[src].eventCount <= 6) {
            char hex[3 * 48 + 1];
            size_t n = size < 48 ? size : 48;
            for (size_t i = 0; i < n; i++) snprintf(hex + 3 * i, 4, "%02x ", data[i]);
            hex[3 * n] = 0;
            LOGI("event src=%d ts=%llu size=%zu: %s", (int)src, (unsigned long long)ts, size, hex);
        }
    }
    PbCursor c{data, data + size};
    while (!c.eof()) {
        uint32_t field, wire;
        if (!c.key(field, wire)) break;
        if (field == 2 && wire == 2) {
            const uint8_t* ev;
            size_t evLen;
            if (!c.bytes(ev, evLen)) break;
            PbCursor e{ev, ev + evLen};
            uint32_t msgId = 0;
            uint64_t evTs = 0;
            const uint8_t* payload = nullptr;
            size_t payloadLen = 0;
            while (!e.eof()) {
                uint32_t f, w;
                if (!e.key(f, w)) break;
                if (f == 1 && w == 5) {
                    if (e.end - e.p < 4) break;
                    memcpy(&msgId, e.p, 4);
                    e.p += 4;
                } else if (f == 2 && w == 1) {
                    if (e.end - e.p < 8) break;
                    memcpy(&evTs, e.p, 8);
                    e.p += 8;
                } else if (f == 3 && w == 2) {
                    if (!e.bytes(payload, payloadLen)) break;
                } else if (!e.skip(w)) {
                    break;
                }
            }
            if (msgId == kMsgStdSensorEvent && payload != nullptr &&
                decodeStdSensorEvent(payload, payloadLen, values)) {
                gotSample = !values.empty();
                if (light_hal::debugEnabled() && mSources[src].eventCount <= 6) {
                    char hex[3 * 32 + 1];
                    size_t n = payloadLen < 32 ? payloadLen : 32;
                    for (size_t i = 0; i < n; i++) snprintf(hex + 3 * i, 4, "%02x ", payload[i]);
                    hex[3 * n] = 0;
                    LOGI("payload src=%d len=%zu: %s", (int)src, payloadLen, hex);
                }
            } else if (msgId == kMsgStdSensorEvent) {
                LOGD("event src=%d msg=%u payload=%zu (decode failed)", (int)src, msgId,
                     payloadLen);
            } else if (light_hal::debugEnabled() &&
                       (mSources[src].eventCount <= 6 || getenv("LIGHT_HAL_ATTR") != nullptr)) {
                char hex[3 * 64 + 1];
                size_t n = payloadLen < 400 ? payloadLen : 400;
                for (size_t i = 0; i < n; i++) snprintf(hex + 3 * i, 4, "%02x ", payload ? payload[i] : 0);
                hex[3 * n] = 0;
                LOGI("event src=%d msg=%u payload=%zu: %s", (int)src, msgId, payloadLen, hex);
            }
            continue;
        }
        if (!c.skip(wire)) break;
    }
    if (gotSample) {
        std::lock_guard<std::mutex> lk(mLock);
        mSources[src].lastSampleNs = now;
        mSources[src].lastRealSampleNs = now;
        mSources[src].sampleCount++;
        if (src == kSourceRaw) {
            gLastRawCount = values[0];
            gLastRawCountNs = now;
            mParkProbeNs.store(0, std::memory_order_relaxed);
            mRearmPending.store(false, std::memory_order_relaxed);
            learnLightRatio(values[0], gLastLightValue, gLastLightValueNs, now);
        } else {
            gLastLightValue = values[0];
            gLastLightValueNs = now;
        }
    }
    if (!gotSample || mEventSink == nullptr) return;
    if (src == kSourceLight) {
        if (!mFallback.load(std::memory_order_relaxed)) return;
        refreshScales();
        const float v = values[0];
        if (!std::isfinite(v) || v < 0.0f || v > 1.0e6f) {
            LOGD("fallback sample rejected: %f", (double)v);
            return;
        }
        const bool moved = gPrevLightValue < 0.0f || std::fabs(v - gPrevLightValue) > 0.05f * std::fabs(gPrevLightValue);
        gPrevLightValue = v;
        if (moved && now - gLastLightTriggerNs > kLightTriggerNs) {
            gLastLightTriggerNs = now;
            LOGI("light stream moved (%f), re-subscribing raw", (double)v);
            std::lock_guard<std::mutex> lk(mLock);
            markResubscribeLocked(kSourceRaw, "light-changed");
        }
        if (gLastGoodLux < 0.0f && gLuxOverride < 0.0f && !(gLightToRaw > 0.0f)) return;
        float lux = gLastGoodLux;
        if (gLightToRaw > 0.0f) {
            const float bridge = bridgedLux(v);
            if (bridge > 0.0f) lux = bridge;
        }
        if (gLuxOverride >= 0.0f) lux = gLuxOverride;
        if (!(lux >= kLuxFloor)) lux = kLuxFloor;
        {
            std::lock_guard<std::mutex> lk(mLock);
            mSources[kSourceLight].lastRaw = v;
            mSources[kSourceLight].lastLux = lux;
        }
        mEventSink(kLightType, &lux, 1, sanitizeTs(ts, 0, "light"));
        return;
    }
    mEventSink(kRawType, values.data(), (int)values.size(), sanitizeTs(ts, 1, "raw"));
    refreshScales();
    float lux = (gLuxOverride >= 0.0f) ? gLuxOverride : luxFromCount(values[0]) * gScaleMul;
    if (!(lux >= kLuxFloor)) lux = kLuxFloor;
    gLastGoodLux = lux;
    gLastGoodLuxNs = now;
    gPrevLightValue = -1.0f;
    {
        std::lock_guard<std::mutex> lk(mLock);
        mSources[kSourceLight].lastRaw = values[0];
        mSources[kSourceLight].lastLux = lux;
        if (mRebuilds.load(std::memory_order_relaxed) != 0) {
            mRebuilds.store(0, std::memory_order_relaxed);
        }
    }
    if (mFallback.exchange(false, std::memory_order_relaxed)) {
        LOGI("raw stream recovered, disabling light-source fallback");
        updateDesiredLocked("raw-recovered");
    }
    mEventSink(kLightType, &lux, 1, sanitizeTs(ts, 0, "lux"));
}
void SscEngine::watchdogLoop() {
    int64_t lastStats = nowNs();
    struct Job {
        Source src;
        bool enable;
        bool stateChange;
    };
    while (true) {
        Job jobs[kSourceCount];
        int nJobs = 0;
        bool rebuild = false;
        bool rearmNeeded = false;
        bool fallbackNeeded = false;
        char stateBuf[640];
        stateBuf[0] = 0;
        {
            std::unique_lock<std::mutex> lk(mLock);
            mWake.wait_for(lk, std::chrono::nanoseconds(kWatchdogTickNs), [this] { return mKick || !mRun; });
            mKick = false;
            if (!mRun) break;
            const int64_t now = nowNs();
            if (now - lastStats > 30LL * 1000000000) {
                lastStats = now;
                logStatsLocked(now);
            }
            if (light_hal::debugEnabled()) {
                static int64_t lastStateNs = 0;
                if (now - lastStateNs >= 5LL * 1000000000) {
                    lastStateNs = now;
                    formatStateLocked(stateBuf, sizeof(stateBuf), now);
                }
            }
            for (int i = 0; i < kSourceCount; i++) {
                SourceState& s = mSources[i];
                if (s.configured != s.active) {
                    if (s.needsDisable) {
                        jobs[nJobs].src = (Source)i;
                        jobs[nJobs].enable = false;
                        jobs[nJobs].stateChange = true;
                        nJobs++;
                        s.needsDisable = false;
                        continue;
                    }
                    jobs[nJobs].src = (Source)i;
                    jobs[nJobs].enable = s.active;
                    jobs[nJobs].stateChange = true;
                    nJobs++;
                    continue;
                }
                if (!s.active || !s.configured) continue;
                const int64_t interval = (now < s.fastUntilNs) ? kFastHeartbeatNs : kSlowHeartbeatNs;
                if (now - s.lastSendNs < interval) continue;
                jobs[nJobs].src = (Source)i;
                jobs[nJobs].enable = true;
                jobs[nJobs].stateChange = false;
                nJobs++;
                s.lastSendNs = now;
                const bool panel = (i == kSourceRaw) ? panelOn() : true;
                const int64_t quietLimit = panel ? kQuietWindowNs : kPanelOffArmNs;
                if (i == kSourceRaw && s.active && now - s.lastSampleNs > quietLimit) {
                    const int64_t silent_ms = (now - s.lastSampleNs) / 1000000;
                    if (!panel) {
                        const bool probe = (mParkProbeNs != 0) && (now - mParkProbeNs >= kPanelOffProbeNs);
                        if (!probe) {
                            if (!mFallback.load(std::memory_order_relaxed)) fallbackNeeded = true;
                            s.lastSampleNs = now;
                            if (mParkProbeNs == 0) mParkProbeNs.store(now, std::memory_order_relaxed);
                            if (s.healthFails != 4) {
                                s.healthFails = 4;
                                LOGI("src=%d: quiet %lld ms with the panel off, bridging lux from the "
                                     "light stream (raw ALS is display-synced)",
                                     (int)i, (long long)silent_ms);
                            }
                            continue;
                        }
                        mParkProbeNs.store(now, std::memory_order_relaxed);
                        s.healthFails = 0;
                        LOGW("src=%d: still parked after %lld ms, panel state says off - probing "
                             "one rebuild in case the panel signal is stale",
                             (int)i, (long long)silent_ms);
                        rebuild = true;
                        s.lastSampleNs = now;
                        continue;
                    }
                    mParkProbeNs.store(0, std::memory_order_relaxed);
                    s.lastSampleNs = now;
                    if (s.healthFails == 4) s.healthFails = 0;
                    if (s.healthFails == 0) {
                        s.healthFails = 1;
                        rearmNeeded = true;
                        s.needsDisable = true;
                        s.configured = false;
                        s.lastSendNs = 0;
                        s.lastResubscribeNs = now;
                        s.resubCount++;
                        LOGW("src=%d: no samples for %lld ms (%lld total), resubscribing",
                             (int)i, (long long)silent_ms, (long long)s.eventCount);
                    } else {
                        if (!mFallback.load(std::memory_order_relaxed)) fallbackNeeded = true;
                        const int rebuilds = mRebuilds.load();
                        const int64_t lastNs = mLastRebuildNs.load();
                        const int64_t since = (lastNs != 0) ? (now - lastNs) : INT64_MAX;
                        const bool budgetLeft = rebuilds < kMaxRebuilds;
                        if (budgetLeft && since >= kRebuildMinIntervalNs) {
                            s.healthFails = 2;
                            rebuild = true;
                        } else {
                            if (s.healthFails != 3) {
                                s.healthFails = 3;
                                LOGE("src=%d: stream dead after %d rebuild(s) (%s), resubscribing "
                                     "every %lld s instead; light-stream fallback armed",
                                     (int)i, rebuilds, budgetLeft ? "throttled" : "budget spent",
                                     (long long)(kRebuildMinIntervalNs / 1000000000));
                            }
                            if (now - s.lastResubscribeNs >= kRebuildMinIntervalNs) {
                                markResubscribeLocked((Source)i, "quiet-no-rebuild");
                            }
                        }
                    }
                    continue;
                }
                if (i == kSourceLight && s.active && mFallback.load(std::memory_order_relaxed) &&
                    now - s.lastSampleNs > kLightQuietWindowNs) {
                    const int64_t silent_ms = (now - s.lastSampleNs) / 1000000;
                    s.lastSampleNs = now;
                    if (now - s.lastResubscribeNs >= kRebuildMinIntervalNs) {
                        LOGW("src=%d: fallback light stream silent for %lld ms, resubscribing",
                             (int)i, (long long)silent_ms);
                        markResubscribeLocked((Source)i, "fallback-quiet");
                    }
                }
            }
        }
        if (stateBuf[0] != 0) writeStateFile(stateBuf);
        for (int j = 0; j < nJobs; j++) {
            if (jobs[j].stateChange) {
                applySource(jobs[j].src, jobs[j].enable);
            } else {
                sendConfig(jobs[j].src, jobs[j].enable);
            }
        }
        if (fallbackNeeded) maybeEnableFallback(kSourceRaw);
        if (rearmNeeded) rearm("quiet-source");
        if (mForceRearm.exchange(false, std::memory_order_relaxed)) {
            const int64_t now = nowNs();
            const int64_t lastNs = mLastRebuildNs.load();
            if (!panelOn()) {
                mRearmPending.store(true, std::memory_order_relaxed);
                std::lock_guard<std::mutex> lk(mLock);
                mSources[kSourceRaw].lastResubscribeNs = now;
                LOGI("force re-arm deferred: panel reports off (raw ALS is display-synced)");
            } else if (lastNs != 0 && now - lastNs < kRearmDebounceNs) {
                mRearmPending.store(false, std::memory_order_relaxed);
                LOGI("force re-arm ignored: rebuilt %lld ms ago",
                     (long long)((now - lastNs) / 1000000));
            } else {
                int64_t lastReal = 0;
                {
                    std::lock_guard<std::mutex> lk(mLock);
                    lastReal = mSources[kSourceRaw].lastRealSampleNs;
                }
                if (lastReal != 0 && now - lastReal < kRearmLiveNs) {
                    mRearmPending.store(false, std::memory_order_relaxed);
                    LOGI("force re-arm skipped: raw samples are current (%lld ms old)",
                         (long long)((now - lastReal) / 1000000));
                } else {
                    mRearmPending.store(false, std::memory_order_relaxed);
                    mRebuilds.store(0, std::memory_order_relaxed);
                    {
                        std::lock_guard<std::mutex> lk(mLock);
                        mSources[kSourceRaw].healthFails = 0;
                        mSources[kSourceRaw].lastResubscribeNs = now;
                    }
                    LOGI("force re-arm: rebuilding the raw source");
                    rebuild = true;
                }
            }
        }
        if (mRearmPending.load(std::memory_order_relaxed) && panelOn()) {
            const int64_t now = nowNs();
            mRearmPending.store(false, std::memory_order_relaxed);
            mRebuilds.store(0, std::memory_order_relaxed);
            {
                std::lock_guard<std::mutex> lk(mLock);
                mSources[kSourceRaw].healthFails = 0;
                mSources[kSourceRaw].lastResubscribeNs = now;
            }
            LOGI("deferred re-arm: panel is back on, rebuilding the raw source");
            rebuild = true;
        }
        if (rebuild) rebuildInterface(kSourceRaw);
    }
}
void SscEngine::destroyInterface(void* iface) {
    if (iface == nullptr) return;
    if (mDestroyFn == nullptr) {
        LOGW("destroy: no ssc_interface destructor resolved, leaking %p", iface);
        return;
    }
    typedef void (*DestroyFn)(void*);
    ((DestroyFn)mDestroyFn)(iface);
    LOGI("dismantled ssc_interface %p (libssc has no real destructor; object leaked)", iface);
}
bool SscEngine::rawStreamStale(int64_t quietNs) {
    std::lock_guard<std::mutex> lk(mLock);
    const SourceState& s = mSources[kSourceRaw];
    if (!s.active) return false;
    if (s.lastRealSampleNs == 0) return true;
    return nowNs() - s.lastRealSampleNs >= quietNs;
}
bool SscEngine::lightStreamStale(int64_t quietNs) {
    std::lock_guard<std::mutex> lk(mLock);
    const SourceState& s = mSources[kSourceLight];
    if (!s.active) return true;
    if (s.lastRealSampleNs == 0) return true;
    return nowNs() - s.lastRealSampleNs >= quietNs;
}
bool SscEngine::panelIsOn() {
    return panelOn();
}
void SscEngine::rebuildInterface(Source src) {
    if (mRebuilds.load() >= kMaxRebuilds) return;
    typedef void* (*CreateFn)(uint32_t, void*);
    const int64_t t0 = nowNs();
    void* iface = ((CreateFn)mCreateFn)(0, nullptr);
    const int64_t tookNs = nowNs() - t0;
    gLastCreateMs = tookNs / 1000000;
    if (tookNs > 2000LL * 1000000) {
        LOGW("rebuildInterface: ssc_interface::create() blocked for %lld ms",
             (long long)(tookNs / 1000000));
    }
    if (iface == nullptr) {
        LOGE("rebuildInterface src=%d: create failed", (int)src);
        std::lock_guard<std::mutex> lk(mLock);
        mSources[src].configured = false;
        return;
    }
    bool active;
    {
        std::lock_guard<std::mutex> lk(mLock);
        active = mSources[src].active;
        mSources[src].configured = false;
    }
    std::lock_guard<std::mutex> send(mSendLock);
    const int n = mRebuilds.fetch_add(1) + 1;
    const int total = mTotalRebuilds.fetch_add(1, std::memory_order_relaxed) + 1;
    mLastRebuildNs.store(nowNs());
    void* previous = mIface[src];
    mIface[src] = iface;
    registerCallbacksLocked(src);
    destroyInterface(previous);
    LOGI("rebuild %d/%d src=%d: new ssc_interface %p (gen %u, total %d), previous %p leaked",
         n, (int)kMaxRebuilds, (int)src, iface, mSourceGen[src].load(), total, previous);
    if (!active) return;
    const bool ok = sendConfigLocked(src, true);
    std::lock_guard<std::mutex> lk(mLock);
    mSources[src].configured = ok;
    if (ok) {
        const int64_t now = nowNs();
        mSources[src].lastSendNs = now;
        mSources[src].lastEventNs = now;
        mSources[src].lastSampleNs = now;
        mSources[src].fastUntilNs = now + kBootstrapNs;
    }
}
void SscEngine::shutdown() {
    if (!mStarted) return;
    {
        std::lock_guard<std::mutex> lk(mLock);
        mRun = false;
        mWake.notify_all();
    }
    if (mWatchdog.joinable()) mWatchdog.join();
    for (int i = 0; i < kSourceCount; i++) {
        if (mSources[i].configured) sendConfig((Source)i, false);
    }
    for (int i = 0; i < kSourceCount; i++) {
        mSourceGen[i].store(0, std::memory_order_release);
        void* iface = mIface[i];
        mIface[i] = nullptr;
        mSendRequestFn[i] = nullptr;
        destroyInterface(iface);
    }
    mStarted = false;
}
//🐥
