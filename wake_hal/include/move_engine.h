// SPDX-License-Identifier: MIT
// SSC "Move" engine. vivo TYPE_VIVOMOTION_DETECT (66540) fed by the
// Xiaomi pickup SUID. For MIUI 14 vendor on Xiaomi 13, OriginOS6.
#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>

struct sensor_uid {
    uint64_t low;
    uint64_t high;
};

class MoveEngine {
  public:
    using EventSink = std::function<void(const float* values, int count, int64_t ts_ns)>;
    MoveEngine();
    ~MoveEngine();
    bool init();
    void shutdown();
    void setActive(bool on);
    void setEventSink(EventSink sink) { mSink = std::move(sink); }
    bool started() const { return mStarted; }
  private:
    // Two candidate sources (chosen with MOVE_HAL_SOURCE):
    //   pickup  `xiaomi.sensor.pickup` (pug)        -> values 1/2, but the same
    //           raise that wakes the phone through 66538
    //   oem     `xiaomi.sensor.oem_small_movement`  -> micro-motion, value 4
    // Default: oem (slight movement only), mapped to a state-1 pulse.
    static constexpr sensor_uid kPickupSuid = {12111997066682954990ULL, 16205067993209345697ULL};
    static constexpr sensor_uid kOemSuid = {6782278286726723043ULL, 17871690821106150223ULL};
    // bmi26x accelerometer (same SUID the vendor HAL uses)
    static constexpr sensor_uid kAccelSuid = {16722293198261467086ULL, 4777650670785151670ULL};
    // TCS3720 proximity (for pocket gating)
    static constexpr sensor_uid kProxSuid = {12039869966451072734ULL, 16205067581060284402ULL};
    static constexpr float kProxCoveredMax = 5.0f;
    static constexpr int32_t kEventType = 66540;  // TYPE_VIVOMOTION_DETECT
    enum Source { kSrcAccel = 0, kSrcOem = 1, kSrcPickup = 2 };
    sensor_uid mSuid{0, 0};
    Source mSource = kSrcAccel;
    bool mPulse = true;
    int64_t mPulseMs = 5100;
    std::atomic<int64_t> mPulseUntilNs{0};
    // accelerometer "slight movement" detector
    float mBaseline[3] = {0, 0, 0};
    bool mBaselineInit = false;
    int64_t mLastTriggerNs = 0;
    float mThreshold = 0.12f;
    int mSustain = 3;
    int mAboveCount = 0;
    float mVel[3] = {0, 0, 0};
    float mVelThreshold = 0.05f;
    int mVelCount = 0;
    int64_t mCooldownNs = 3000LL * 1000000;
    float mRateHz = 25.0f;
    void heartbeatLoop();
    void sendConfig(bool enable);
    void handleEvent(const uint8_t* data, size_t size, uint64_t ts);
    void handleError(int error);
    void registerCallbacks();
    static int64_t nowBootNs();
    void* mLib = nullptr;
    void* mIface = nullptr;
    void* mCreateFn = nullptr;
    void* mSendFn = nullptr;
    void* mDestroyFn = nullptr;
    std::function<void(uint32_t, uint64_t)> mRespCb;
    std::function<void(int)> mErrCb;
    std::function<void(const uint8_t*, size_t, uint64_t)> mEvtCb;
    std::function<void(uint32_t, uint64_t)> mProxRespCb;
    std::function<void(int)> mProxErrCb;
    std::function<void(const uint8_t*, size_t, uint64_t)> mProxEvtCb;
    std::atomic<bool> mProxCovered{false};
    bool mProxGate = true;
    void handleProxEvent(const uint8_t* data, size_t size, uint64_t ts);
    void sendProxConfig(bool enable);
    // Test hooks
    void reloadTuning();
    void rebuildInterface();
    void ipcLoop();
    void handleInject(const std::string& cmd);
    void emitValues(const float* values, int count);
    EventSink mSink;
    std::mutex mLock;
    std::mutex mSendLock;
    std::thread mHeartbeat;
    std::thread mIpc;
    int mIpcFd = -1;
    std::atomic<bool> mIpcRun{false};
    std::atomic<bool> mRun{false};
    std::atomic<bool> mStarted{false};
    std::atomic<bool> mActive{false};
    std::atomic<bool> mConfigured{false};
    std::atomic<int64_t> mLastEventNs{0};
    std::atomic<int> mRebuilds{0};
    std::atomic<uint64_t> mEventCount{0};
    std::atomic<uint64_t> mHexLogged{0};
    int64_t mLastSinkTs = 0;
};
// 🐥
