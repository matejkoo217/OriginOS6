// SPDX-License-Identifier: MIT
// SSC light engine
// For MIUI 14 vendor for Xiaomi 13, OriginOS6.
#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

struct sensor_uid {
    uint64_t low;
    uint64_t high;
};

class SscEngine {
  public:
    using EventSink = std::function<void(int32_t type, const float* values, int count, int64_t ts_ns)>;
    using ErrorSink = std::function<void(const std::string& what)>;
    SscEngine();
    ~SscEngine();
    bool init();
    void setEventSink(EventSink sink) { mEventSink = std::move(sink); }
    void setErrorSink(ErrorSink sink) { mErrorSink = std::move(sink); }
    void setSensorActive(int32_t type, bool active);
    void rearm(const char* why);
    void requestRearm(const char* why);
    bool rawStreamStale(int64_t quietNs);
    bool lightStreamStale(int64_t quietNs);
    void shutdown();
    bool started() const { return mStarted; }
    bool panelIsOn();
    int totalRebuilds() const { return mTotalRebuilds.load(std::memory_order_relaxed); }

  private:
    static constexpr int32_t kLightType = 5;
    static constexpr int32_t kRawType = 33171111; // 0x1FA26A7 xiaomi raw ALS 🐥
    enum Source { kSourceLight = 0, kSourceRaw = 1, kSourceCount = 2 };
    struct SourceState {
        sensor_uid suid{0, 0};
        bool active = false;
        bool configured = false;
        bool needsDisable = false;
        int64_t lastEventNs = 0;
        int64_t lastSampleNs = 0;
        int64_t lastRealSampleNs = 0;
        int64_t lastSendNs = 0;
        int64_t fastUntilNs = 0;
        int64_t eventCount = 0;
        int64_t sampleCount = 0;
        int healthFails = 0;
        int64_t resubCount = 0;
        int64_t lastResubscribeNs = 0;
        float lastRaw = 0.0f;
        float lastLux = 0.0f;
    };
    void watchdogLoop();
    void rebuildInterface(Source src);
    void destroyInterface(void* iface);
    void registerCallbacksLocked(Source src);
    void onResponse(uint32_t msgId, uint64_t ts, Source src);
    void onError(int error, Source src);
    void onEvent(const uint8_t* data, size_t size, uint64_t ts, Source src);
    bool applySource(Source src, bool enable);
    bool sendConfig(Source src, bool enable);
    bool sendConfigLocked(Source src, bool enable);
    bool sendRequest(Source src, const std::string& msg);
    void maybeEnableFallback(Source stalled);
    void markResubscribeLocked(Source src, const char* why);
    void formatStateLocked(char* buf, size_t len, int64_t now);
    void updateDesiredLocked(const char* why);
    void kickLocked();
    void logStatsLocked(int64_t now);
    static std::string buildRequest(const sensor_uid& suid, uint32_t msgId, bool withRate, float rateHz);
    std::string decodeError() const;
    void* mLibHandle = nullptr;
    void* mIface[2] = {nullptr, nullptr};
    void* mCreateFn = nullptr;
    void* mRegisterCbFn = nullptr;
    void* mSendRequestFn[2] = {nullptr, nullptr};
    void* mDestroyFn = nullptr;
    std::function<void(uint32_t, uint64_t)> mRespCb[kSourceCount];
    std::function<void(int)> mErrCb[kSourceCount];
    std::function<void(const uint8_t*, size_t, uint64_t)> mEvtCb[kSourceCount];
    SourceState mSources[kSourceCount];
    EventSink mEventSink;
    ErrorSink mErrorSink;
    bool mLightClient = false;
    bool mRawClient = false;
    std::mutex mLock;
    std::mutex mSendLock;
    std::condition_variable mWake;
    bool mKick = false;
    std::atomic<uint32_t> mGeneration{0};
    std::atomic<uint32_t> mSourceGen[2] = {{0}, {0}};
    std::atomic<int> mRebuilds{0};
    std::atomic<int> mTotalRebuilds{0};
    std::atomic<int64_t> mLastRebuildNs{0};
    int64_t mStartedNs = 0;
    std::atomic<bool> mFallback{false};
    std::atomic<bool> mForceRearm{false};
    std::atomic<bool> mRearmPending{false};
    std::atomic<int64_t> mParkProbeNs{0};
    std::thread mWatchdog;
    std::atomic<bool> mRun{false};
    std::atomic<bool> mStarted{false};
    int64_t lastWatchdogLog = 0;
};
//🐥
