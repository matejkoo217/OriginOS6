// SPDX-License-Identifier: MIT
// SSC "Move" engine subscribes to the Xiaomi pickup SUID and republishes its
// values for the 66540 (vivo TYPE_VIVOMOTION_DETECT) sub-HAL sensor.
#include "move_engine.h"
#include <android/log.h>
#include <dlfcn.h>
#include <sys/socket.h>
#include <sys/system_properties.h>
#include <sys/un.h>
#include <unistd.h>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <vector>

#define LOG_TAG "sensors-move"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, LOG_TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, __VA_ARGS__)
#define LOGD(...) __android_log_print(ANDROID_LOG_DEBUG, LOG_TAG, __VA_ARGS__)

namespace {
constexpr char kCreateSymbol[] = "_ZN13ssc_interface6createE19ssc_connection_type15ssc_conn_config";
constexpr char kDestroySymbol[] = "_ZN13ssc_interfaceD1Ev";
constexpr uint32_t kMsgSensorConfig = 513;   // sns_std_sensor_config
constexpr uint32_t kMsgOnChangeConfig = 514; // sns_std_sensor_config (on change)
constexpr uint32_t kMsgDisable = 10;
constexpr uint32_t kMsgStdSensorEvent = 1025;
constexpr uint32_t kMsgVendorEvent = 1024;   // Xiaomi pickup/oem event
constexpr int64_t kHeartbeatNs = 2000LL * 1000000;   // re-send config every 2 s
constexpr int64_t kTsWindowNs = 60LL * 1000000000;
constexpr char kMoveIpcName[] = "move_hal";
bool gDebug = false;
uint32_t gMsgId = kMsgOnChangeConfig;
std::string gSource = "accel";
int64_t gPulseMs = 5100;
float gThreshold = 0.12f;
int gSustain = 3;
float gVelThreshold = 0.05f;
int64_t gCooldownMs = 3000;
float gRateHz = 25.0f;
bool gProxGate = true;
float gProxCoveredMax = 5.0f;
float propFloat(const char* name, float cur, float lo, float hi) {
    char buf[PROP_VALUE_MAX] = {0};
    if (__system_property_get(name, buf) > 0) {
        float f = strtof(buf, nullptr);
        if (f >= lo && f <= hi) return f;
    }
    return cur;
}
int64_t propInt(const char* name, int64_t cur, int64_t lo, int64_t hi) {
    char buf[PROP_VALUE_MAX] = {0};
    if (__system_property_get(name, buf) > 0) {
        long long v = strtoll(buf, nullptr, 0);
        if (v >= lo && v <= hi) return v;
    }
    return cur;
}
void loadEnv() {
    // props for runtime tuning
    {
        char buf[PROP_VALUE_MAX] = {0};
        if (__system_property_get("persist.vendor.move_hal.source", buf) > 0 && buf[0])
            gSource = buf;
        if (__system_property_get("persist.vendor.move_hal.debug", buf) > 0)
            gDebug = atoi(buf) != 0;
    }
    gThreshold = propFloat("persist.vendor.move_hal.threshold", gThreshold, 0.001f, 20.0f);
    gSustain = (int)propInt("persist.vendor.move_hal.sustain", gSustain, 1, 50);
    gVelThreshold = propFloat("persist.vendor.move_hal.vel", gVelThreshold, 0.001f, 5.0f);
    gCooldownMs = propInt("persist.vendor.move_hal.cooldown_ms", gCooldownMs, 0, 600000);
    gPulseMs = propInt("persist.vendor.move_hal.pulse_ms", gPulseMs, 1, 60000);
    gRateHz = propFloat("persist.vendor.move_hal.rate", gRateHz, 1.0f, 200.0f);
    gProxGate = propInt("persist.vendor.move_hal.prox_gate", gProxGate ? 1 : 0, 0, 1) != 0;
    gProxCoveredMax = propFloat("persist.vendor.move_hal.prox_max", gProxCoveredMax, 0.1f, 10.0f);
    const char* v = getenv("MOVE_HAL_MSGID");
    if (v != nullptr) gMsgId = (uint32_t)atoi(v);
    v = getenv("MOVE_HAL_SOURCE");
    if (v != nullptr && *v != 0) gSource = v;
    v = getenv("MOVE_HAL_PULSE_MS");
    if (v != nullptr && atoi(v) > 0) gPulseMs = atoi(v);
    v = getenv("MOVE_HAL_THRESHOLD");
    if (v != nullptr) {
        float f = strtof(v, nullptr);
        if (f > 0.001f && f < 20.0f) gThreshold = f;
    }
    v = getenv("MOVE_HAL_COOLDOWN_MS");
    if (v != nullptr && atoi(v) >= 0) gCooldownMs = atoi(v);
    v = getenv("MOVE_HAL_RATE");
    if (v != nullptr) {
        float f = strtof(v, nullptr);
        if (f >= 1.0f && f <= 200.0f) gRateHz = f;
    }
    v = getenv("MOVE_HAL_DEBUG");
    if (v != nullptr) gDebug = atoi(v) != 0;
    v = getenv("MOVE_HAL_PROX_GATE");
    if (v != nullptr) gProxGate = atoi(v) != 0;
}
int64_t nowBootNs() {
    struct timespec ts;
    clock_gettime(CLOCK_BOOTTIME, &ts);
    return (int64_t)ts.tv_sec * 1000000000LL + (int64_t)ts.tv_nsec;
}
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
void putFixed32(std::string& out, uint32_t field, uint32_t v) {
    putTag(out, field, 5);
    char b[4];
    memcpy(b, &v, 4);
    out.append(b, 4);
}
void putFixed64(std::string& out, uint32_t field, uint64_t v) {
    putTag(out, field, 1);
    char b[8];
    memcpy(b, &v, 8);
    out.append(b, 8);
}
void putFloat(std::string& out, uint32_t field, float f) {
    uint32_t v;
    memcpy(&v, &f, 4);
    putFixed32(out, field, v);
}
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
std::string buildRequest(const sensor_uid& suid, uint32_t msgId, bool withRate, float rateHz) {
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
        putVarint(susp, 1);
    }
    std::string msg;
    putBytes(msg, 1, suidMsg.data(), suidMsg.size());
    putFixed32(msg, 2, msgId);
    putBytes(msg, 3, susp.data(), susp.size());
    putBytes(msg, 4, req.data(), req.size());
    return msg;
}
}  // namespace

MoveEngine::MoveEngine() = default;
MoveEngine::~MoveEngine() { shutdown(); }
int64_t MoveEngine::nowBootNs() { return ::nowBootNs(); }
bool MoveEngine::init() {
    if (mStarted) return true;
    loadEnv();
    mLib = dlopen("libssc.so", RTLD_NOW | RTLD_LOCAL);
    if (mLib == nullptr) mLib = dlopen("/vendor/lib64/libssc.so", RTLD_NOW | RTLD_LOCAL);
    if (mLib == nullptr) {
        LOGE("dlopen libssc.so failed: %s", dlerror());
        return false;
    }
    mCreateFn = dlsym(mLib, kCreateSymbol);
    if (mCreateFn == nullptr) {
        LOGE("dlsym %s failed: %s", kCreateSymbol, dlerror());
        return false;
    }
    mDestroyFn = dlsym(mLib, kDestroySymbol);
    if (mDestroyFn == nullptr) {
        LOGW("dlsym %s failed: %s (sessions will leak on rebuild)",
             kDestroySymbol, dlerror());
    }
    typedef void* (*CreateFn)(uint32_t, void*);
    mIface = ((CreateFn)mCreateFn)(0, nullptr);
    if (mIface == nullptr) {
        LOGE("ssc_interface::create returned null");
        return false;
    }
    if (gSource == "pickup") {
        mSource = kSrcPickup;
        mSuid = kPickupSuid;
        mPulse = false;
    } else if (gSource == "oem") {
        mSource = kSrcOem;
        mSuid = kOemSuid;
        mPulse = true;
    } else {
        mSource = kSrcAccel;
        mSuid = kAccelSuid;
        mPulse = true;
    }
    mPulseMs = gPulseMs;
    mThreshold = gThreshold;
    mSustain = gSustain;
    mVelThreshold = gVelThreshold;
    mCooldownNs = gCooldownMs * 1000000LL;
    mRateHz = gRateHz;
    registerCallbacks();
    mIpcFd = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (mIpcFd >= 0) {
        struct sockaddr_un sa;
        memset(&sa, 0, sizeof(sa));
        sa.sun_family = AF_UNIX;
        sa.sun_path[0] = 0;
        strncpy(sa.sun_path + 1, kMoveIpcName, sizeof(sa.sun_path) - 2);
        const socklen_t len = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 1 + strlen(kMoveIpcName));
        if (bind(mIpcFd, (struct sockaddr*)&sa, len) != 0) {
            LOGW("bind @%s failed: %d", kMoveIpcName, errno);
            close(mIpcFd);
            mIpcFd = -1;
        } else {
            LOGI("control socket @%s ready", kMoveIpcName);
        }
    } else {
        LOGW("socket() failed: %d", errno);
    }
    mRun = true;
    mStarted = true;
    mIpcRun = true;
    if (mIpcFd >= 0) mIpc = std::thread([this] { ipcLoop(); });
    mHeartbeat = std::thread([this] { heartbeatLoop(); });
    LOGI("engine started: source=%s suid=%016llx/%016llx msg=%u pulse=%d/%lldms "
         "thr=%.3f sustain=%d cool=%lldms rate=%.1fHz",
         gSource.c_str(), (unsigned long long)mSuid.low, (unsigned long long)mSuid.high,
         gMsgId, (int)mPulse, (long long)mPulseMs, (double)mThreshold, mSustain,
         (long long)(mCooldownNs / 1000000), (double)mRateHz);
    return true;
}

void MoveEngine::registerCallbacks() {
    void** vt = *(void***)mIface;
    mSendFn = vt[1];
    typedef void (*RegisterCbFn)(void*, sensor_uid, std::function<void(uint32_t, uint64_t)>,
                                 std::function<void(int)>,
                                 std::function<void(const uint8_t*, size_t, uint64_t)>);
    mRespCb = [this](uint32_t msgId, uint64_t ts) { LOGD("resp msg=%u", msgId); };
    mErrCb = [this](int err) { handleError(err); };
    mEvtCb = [this](const uint8_t* data, size_t size, uint64_t ts) {
        handleEvent(data, size, ts);
    };
    ((RegisterCbFn)vt[0])(mIface, mSuid, mRespCb, mErrCb, mEvtCb);
    mProxRespCb = [](uint32_t msgId, uint64_t ts) {};
    mProxErrCb = [this](int err) { LOGW("prox ssc error %d", err); };
    mProxEvtCb = [this](const uint8_t* data, size_t size, uint64_t ts) {
        handleProxEvent(data, size, ts);
    };
    ((RegisterCbFn)vt[0])(mIface, kProxSuid, mProxRespCb, mProxErrCb, mProxEvtCb);
}
//🐥
void MoveEngine::handleError(int error) {
    LOGW("ssc error %d", error);
    mConfigured = false;
}
void MoveEngine::sendConfig(bool enable) {
    std::lock_guard<std::mutex> lk(mSendLock);
    if (mIface == nullptr || mSendFn == nullptr) return;
    uint32_t msgId = enable ? gMsgId : kMsgDisable;
    if (enable && mSource == kSrcAccel) msgId = kMsgSensorConfig;
    const bool withRate = enable && (msgId == kMsgSensorConfig);
    std::string msg = buildRequest(mSuid, msgId, withRate, mRateHz);
    typedef void (*SendFn)(void*, sensor_uid, bool, std::string);
    ((SendFn)mSendFn)(mIface, mSuid, true, msg);
    LOGI("config enable=%d msg=%u -> sent (%zu bytes)", (int)enable, msgId, msg.size());
    if (mProxGate) {
        std::string pmsg = buildRequest(kProxSuid, enable ? kMsgOnChangeConfig : kMsgDisable, false, 0.0f);
        ((SendFn)mSendFn)(mIface, kProxSuid, true, pmsg);
    }
}
void MoveEngine::handleProxEvent(const uint8_t* data, size_t size, uint64_t ts) {
    std::vector<float> values;
    bool got = false;
    static uint64_t sProxLogged = 0;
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
                    e.p += 8;
                } else if (f == 3 && w == 2) {
                    if (!e.bytes(payload, payloadLen)) break;
                } else if (!e.skip(w)) {
                    break;
                }
            }
            if (payload != nullptr && sProxLogged < 6) {
                sProxLogged++;
                char hex[3 * 64 + 1];
                size_t n = payloadLen < 64 ? payloadLen : 64;
                for (size_t i = 0; i < n; i++) snprintf(hex + 3 * i, 4, "%02x ", payload[i]);
                hex[3 * n] = 0;
                LOGI("prox raw msg=%u len=%zu: %s", msgId, payloadLen, hex);
            }
            if (payload != nullptr && payloadLen >= 2) {
                PbCursor p{payload, payload + payloadLen};
                while (!p.eof()) {
                    uint32_t f, w;
                    if (!p.key(f, w)) break;
                    if (f == 1 && w == 0) {
                        uint64_t v = 0;
                        if (!p.varint(v)) break;
                        values.clear();
                        values.push_back(v != 0 ? 0.0f : 5.0f);
                        got = true;
                        break;
                    }
                    if (!p.skip(w)) break;
                }
            }
            continue;
        }
        if (!c.skip(wire)) break;
    }
    if (!got) return;
    const bool covered = values[0] < gProxCoveredMax;
    if (covered != mProxCovered.load(std::memory_order_relaxed)) {
        mProxCovered.store(covered, std::memory_order_relaxed);
        LOGI("proximity %s", covered ? "covered" : "uncovered");
    }
}
void MoveEngine::setActive(bool on) {
    if (on == mActive.load()) return;
    mActive = on;
    if (on) {
        mConfigured = false;
        mLastEventNs = nowBootNs();
        LOGI("client on");
        const float idle[3] = {1.0f, 0.0f, 0.0f};
        emitValues(idle, 3);
    } else {
        sendConfig(false);
        mConfigured = false;
        LOGI("client off");
    }
}
void MoveEngine::emitValues(const float* values, int count) {
    if (gDebug) {
        LOGI("emit n=%d v0=%.2f sink=%d active=%d", count, count > 0 ? values[0] : -1.0f, mSink ? 1 : 0, mActive.load() ? 1 : 0);
    }
    if (!mSink || count <= 0) return;
    if (count > 16) count = 16;
    int64_t ts = nowBootNs();
    if (ts <= mLastSinkTs) ts = mLastSinkTs + 1;
    mLastSinkTs = ts;
    mSink(values, count, ts);
}
void MoveEngine::handleInject(const std::string& raw) {
    std::string cmd = raw;
    while (!cmd.empty() && (cmd.back() == '\n' || cmd.back() == '\r' || cmd.back() == ' '))
        cmd.pop_back();
    if (cmd.empty()) return;
    LOGI("inject cmd='%s'", cmd.c_str());
    if (cmd.rfind("move", 0) == 0 || cmd == "wake" || cmd == "raise" ||
        cmd == "resume") {
        const float moving[3] = {2.0f, 0.0f, 0.0f};
        emitValues(moving, 3);
        mPulseUntilNs.store(nowBootNs() + mPulseMs * 1000000LL, std::memory_order_relaxed);
        return;
    }
    if (cmd.rfind("seq:", 0) == 0 || cmd.rfind("raw:", 0) == 0) {
        float vals[16];
        int n = 0;
        const char* p = cmd.c_str() + 4;
        while (*p && n < 16) {
            char* end = nullptr;
            float f = strtof(p, &end);
            if (end == p) break;
            vals[n++] = f;
            p = end;
            if (*p == ',') p++;
        }
        if (n > 0) emitValues(vals, n);
        return;
    }
    char* end = nullptr;
    float f = strtof(cmd.c_str(), &end);
    if (end != cmd.c_str()) {
        const float v[3] = {f, 0.0f, 0.0f};
        emitValues(v, 3);
        if (f >= 2.0f) {
            mPulseUntilNs.store(nowBootNs() + mPulseMs * 1000000LL,
                                std::memory_order_relaxed);
        }
    }
}
void MoveEngine::rebuildInterface() {
    if (mCreateFn == nullptr) return;
    typedef void* (*CreateFn)(uint32_t, void*);
    void* iface = ((CreateFn)mCreateFn)(0, nullptr);
    if (iface == nullptr) {
        LOGW("rebuild: ssc_interface::create failed");
        return;
    }
    void* old;
    {
        std::lock_guard<std::mutex> lk(mSendLock);
        old = mIface;
        mIface = iface;
        registerCallbacks();
    }
    if (old != nullptr && mDestroyFn != nullptr) {
        typedef void (*DestroyFn)(void*);
        ((DestroyFn)mDestroyFn)(old);
    }
    const int n = mRebuilds.fetch_add(1) + 1;
    mLastEventNs = nowBootNs();
    LOGI("rebuilt ssc_interface %p (old %p, #%d)", iface, old, n);
    if (mActive.load()) sendConfig(true);
}
void MoveEngine::ipcLoop() {
    while (mIpcRun) {
        char buf[128];
        const ssize_t n = recv(mIpcFd, buf, sizeof(buf) - 1, 0);
        if (n <= 0) {
            if (errno == EINTR) continue;
            break;
        }
        buf[n] = 0;
        handleInject(std::string(buf, (size_t)n));
    }
}
void MoveEngine::reloadTuning() {
    {
        char b[PROP_VALUE_MAX] = {0};
        if (__system_property_get("persist.vendor.move_hal.debug", b) > 0) {
            gDebug = atoi(b) != 0;
        }
    }
    gThreshold = propFloat("persist.vendor.move_hal.threshold", gThreshold, 0.001f, 20.0f);
    gSustain = (int)propInt("persist.vendor.move_hal.sustain", gSustain, 1, 50);
    gVelThreshold = propFloat("persist.vendor.move_hal.vel", gVelThreshold, 0.001f, 5.0f);
    gCooldownMs = propInt("persist.vendor.move_hal.cooldown_ms", gCooldownMs, 0, 600000);
    gPulseMs = propInt("persist.vendor.move_hal.pulse_ms", gPulseMs, 1, 60000);
    mThreshold = gThreshold;
    mSustain = gSustain;
    mVelThreshold = gVelThreshold;
    mCooldownNs = gCooldownMs * 1000000LL;
    mPulseMs = gPulseMs;
}
//🐥
void MoveEngine::heartbeatLoop() {
    int ticks = 0;
    while (mRun) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        if (!mRun) break;
        const int64_t until = mPulseUntilNs.load(std::memory_order_relaxed);
        if (until != 0 && nowBootNs() >= until) {
            mPulseUntilNs.store(0, std::memory_order_relaxed);
            const float still[3] = {1.0f, 0.0f, 0.0f};
            if (mSink) mSink(still, 3, nowBootNs());
        }
        if (++ticks >= 20) {
            ticks = 0;
            reloadTuning();
            const int64_t silentMs = (nowBootNs() - mLastEventNs.load()) / 1000000;
            if (mActive.load() && silentMs > 15000 && mRebuilds.load() < 8) {
                LOGW("accel stream silent for %lld ms, rebuilding", (long long)silentMs);
                rebuildInterface();
            } else if (mActive.load()) {
                sendConfig(true);
                mConfigured = true;
            }
        }
    }
}
void MoveEngine::handleEvent(const uint8_t* data, size_t size, uint64_t ts) {
    mLastEventNs = nowBootNs();
    mRebuilds = 0;
    mEventCount++;
    if (mEventCount <= 6) {
        char hex[3 * 64 + 1];
        size_t n = size < 64 ? size : 64;
        for (size_t i = 0; i < n; i++) snprintf(hex + 3 * i, 4, "%02x ", data[i]);
        hex[3 * n] = 0;
        LOGI("raw event size=%zu ts=%llu: %s", size, (unsigned long long)ts, hex);
    }
    std::vector<float> values;
    bool got = false;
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
            if ((msgId == kMsgVendorEvent || msgId == kMsgStdSensorEvent) &&
                payload != nullptr && decodeStdSensorEvent(payload, payloadLen, values)) {
                got = !values.empty();
                if (msgId == kMsgVendorEvent && mHexLogged < 6) {
                    mHexLogged++;
                    char hex[3 * 48 + 1];
                    size_t n = payloadLen < 48 ? payloadLen : 48;
                    for (size_t i = 0; i < n; i++) snprintf(hex + 3 * i, 4, "%02x ", payload[i]);
                    hex[3 * n] = 0;
                    LOGI("payload msg=%u len=%zu: %s", msgId, payloadLen, hex);
                }
            }
            continue;
        }
        if (!c.skip(wire)) break;
    }
    if (!got || !mSink) return;
    if (mSource == kSrcAccel) {
        if (values.size() < 3) return;
        const float x = values[0], y = values[1], z = values[2];
        const int64_t now = nowBootNs();
        if (!mBaselineInit) {
            mBaseline[0] = x;
            mBaseline[1] = y;
            mBaseline[2] = z;
            mBaselineInit = true;
            return;
        }
        const float dx = x - mBaseline[0];
        const float dy = y - mBaseline[1];
        const float dz = z - mBaseline[2];
        const float delta = sqrtf(dx * dx + dy * dy + dz * dz);
        const float alpha = 0.02f;
        mBaseline[0] += alpha * dx;
        mBaseline[1] += alpha * dy;
        mBaseline[2] += alpha * dz;
        const float dt = 1.0f / (mRateHz > 1.0f ? mRateHz : 25.0f);
        constexpr float kLeak = 0.97f;
        mVel[0] = mVel[0] * kLeak + dx * dt;
        mVel[1] = mVel[1] * kLeak + dy * dt;
        mVel[2] = mVel[2] * kLeak + dz * dt;
        const float vmag = sqrtf(mVel[0] * mVel[0] + mVel[1] * mVel[1] + mVel[2] * mVel[2]);
        if (gDebug && delta > 0.02f) {
            LOGI("sample delta=%.3f v=%.3f x=%.2f y=%.2f z=%.2f", (double)delta, (double)vmag, (double)x, (double)y, (double)z);
        }
        if (vmag < mVelThreshold || delta < mThreshold) {
            mVelCount = 0;
            return;
        }
        if (++mVelCount < 2) return;
        mVelCount = 0;
        if (now - mLastTriggerNs < mCooldownNs) return;
        if (gDebug) LOGI("TRIGGER delta=%.3f v=%.3f", (double)delta, (double)vmag);
        mVel[0] = mVel[1] = mVel[2] = 0.0f;
        mLastTriggerNs = now;
        if (mProxGate && mProxCovered.load(std::memory_order_relaxed)) {
            if (gDebug) LOGI("motion delta=%.3f suppressed (proximity covered)", (double)delta);
            return;
        }
        if (gDebug) {
            LOGI("motion delta=%.3f -> pulse", (double)delta);
        }
        const float moving[3] = {2.0f, 0.0f, 0.0f};
        int64_t ts = now;
        if (ts <= mLastSinkTs) ts = mLastSinkTs + 1;
        mLastSinkTs = ts;
        mPulseUntilNs.store(ts + mPulseMs * 1000000LL, std::memory_order_relaxed);
        mSink(moving, 3, ts);
        return;
    }
    if (mPulse) {
        const float moving[3] = {2.0f, 0.0f, 0.0f};
        int64_t now = nowBootNs();
        if (now <= mLastSinkTs) now = mLastSinkTs + 1;
        mLastSinkTs = now;
        mPulseUntilNs.store(now + mPulseMs * 1000000LL, std::memory_order_relaxed);
        mSink(moving, 3, now);
        return;
    }
    int64_t sts = (int64_t)ts;
    const int64_t local = nowBootNs();
    if (sts <= 0 || sts > local + kTsWindowNs || sts < local - kTsWindowNs ||
        sts <= mLastSinkTs) {
        sts = local;
        if (sts <= mLastSinkTs) sts = mLastSinkTs + 1;
    }
    mLastSinkTs = sts;
    mSink(values.data(), (int)values.size(), sts);
}
void MoveEngine::shutdown() {
    if (!mStarted) return;
    mRun = false;
    mIpcRun = false;
    if (mIpcFd >= 0) {
        ::shutdown(mIpcFd, SHUT_RDWR);
        close(mIpcFd);
        mIpcFd = -1;
    }
    if (mIpc.joinable()) mIpc.join();
    if (mHeartbeat.joinable()) mHeartbeat.join();
    if (mActive.load()) sendConfig(false);
    void* iface = mIface;
    mIface = nullptr;
    if (iface != nullptr && mDestroyFn != nullptr) {
        typedef void (*DestroyFn)(void*);
        ((DestroyFn)mDestroyFn)(iface);
    }
    mStarted = false;
}
