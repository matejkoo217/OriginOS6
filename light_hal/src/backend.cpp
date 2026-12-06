// SPDX-License-Identifier: MIT
// Persistent light sensor backend for fuxi.
// Owns the *only* SSC/DSP session: ssc_interface is created once, both ALS
// streams are subscribed at startup and are never torn down. 
// Samples are published to:
//   * /data/vendor/display/light_lux   (vivo's policy stack reads this)
//   * /data/vendor/display/light_cct   (composer true tone)
//   * every connected frontend, over the abstract socket @light_hal
// ;P
#include <android/log.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <limits.h>
#include <sys/system_properties.h>
#include <sys/un.h>
#include <unistd.h>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>
#include "light_engine.h"
#include "light_debug.h"
#include "light_ipc.h"

#define LOG_TAG "sensors-light"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, LOG_TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, __VA_ARGS__)
#define LOGD(...) __android_log_print(ANDROID_LOG_DEBUG, LOG_TAG, __VA_ARGS__)

namespace {
constexpr int32_t kLightType = 5;
constexpr int32_t kRawType = 33171111;
constexpr int kMaxLeakedIfaces = 8;
constexpr int kHardLeakLimit = 16;
static int openOverwrite(const char* path) {
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0 && (errno == EACCES || errno == EPERM)) {
        unlink(path);
        fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    }
    return fd;
}
SscEngine gEngine;
float gLastLux = -1.0f;
float gLastCct = -1.0f;
constexpr char kLuxPath[] = "/data/vendor/display/light_lux";
constexpr int64_t kLuxMinGapNs = 1000LL * 1000000;
constexpr int64_t kLuxOpenRetryNs = 5LL * 1000000000;
constexpr float kLuxRelDelta = 0.10f;
constexpr float kLuxMaxPublish = 99999.0f;

int gLuxFd = -1;
int64_t gLuxOpenTriedNs = -kLuxOpenRetryNs;
int64_t gLuxWrittenNs = 0;
float gLuxWritten = -1.0f;

int64_t clockNs() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
                   std::chrono::steady_clock::now().time_since_epoch())
            .count();
}

void publishLux(float lux) {
    if (!(lux >= 0.0f) || lux > kLuxMaxPublish) return;
    const int64_t now = clockNs();
    if (gLuxFd < 0) {
        if (now - gLuxOpenTriedNs < kLuxOpenRetryNs) return;
        gLuxOpenTriedNs = now;
        gLuxFd = openOverwrite(kLuxPath);
        if (gLuxFd < 0) return;
        LOGI("publishing ambient lux to %s", kLuxPath);
    }
    if (gLuxWritten >= 0.0f) {
        if (now - gLuxWrittenNs < kLuxMinGapNs) return;
        float d = lux - gLuxWritten;
        if (d < 0.0f) d = -d;
        if (d < 2.0f && d < gLuxWritten * kLuxRelDelta) return;
    }
    char buf[16];
    int n = snprintf(buf, sizeof(buf), "%7.1f\n", (double)lux);
    if (n != 8) return;
    if (pwrite(gLuxFd, buf, (size_t)n, 0) == (ssize_t)n) {
        gLuxWritten = lux;
        gLuxWrittenNs = now;
    }
}
constexpr char kCctPath[] = "/data/vendor/display/light_cct";
constexpr int64_t kCctMinGapNs = 1000LL * 1000000;
constexpr int64_t kCctOpenRetryNs = 5LL * 1000000000;
constexpr float kCctRelDelta = 0.03f;
constexpr float kCctMinDeltaK = 100.0f;
constexpr float kCctMinPublish = 1000.0f;
constexpr float kCctMaxPublish = 20000.0f;
constexpr float kCctDarkCounts = 70.0f;
constexpr double kCctMatrix[3][4] = {
        {-0.044044, 0.215624, 1.008479, -0.481487},
        {0.0, 0.0, 1.0, 0.0},
        {0.141225, -0.340530, -0.139768, 1.783844},
};
int gCctFd = -1;
int64_t gCctOpenTriedNs = -kCctOpenRetryNs;
int64_t gCctWrittenNs = 0;
float gCctWritten = -1.0f;
float gCctOverride = -1.0f;
int64_t gCctOverrideNs = 0;
void refreshCctOverride() {
    const int64_t now = clockNs();
    if (now - gCctOverrideNs < 2LL * 1000000000) return;
    gCctOverrideNs = now;
    char buf[PROP_VALUE_MAX] = {0};
    float ov = -1.0f;
    if (__system_property_get("persist.vendor.light_hal.cct_override", buf) > 0) {
        ov = strtof(buf, nullptr);
        if (!(ov >= kCctMinPublish && ov <= kCctMaxPublish)) ov = -1.0f;
    }
    if (ov != gCctOverride) {
        gCctOverride = ov;
        LOGI("cct override: %s", ov >= 0.0f ? buf : "off");
    }
}
int cctFromChannels(const float* v, int count, float* out) {
    if (count < 4) return -1;
    for (int i = 0; i < 4; i++) {
        if (!std::isfinite(v[i]) || v[i] < 0.0f) return -1;
    }
    if (v[0] < kCctDarkCounts) return -1;
    double ch[4] = {v[0], v[1], v[2], v[3]};
    double X = 0.0, Y = 0.0, Z = 0.0;
    for (int i = 0; i < 4; i++) {
        X += kCctMatrix[0][i] * ch[i];
        Y += kCctMatrix[1][i] * ch[i];
        Z += kCctMatrix[2][i] * ch[i];
    }
    const double sum = X + Y + Z;
    if (!(sum > 1.0) || !(Y > 1.0)) return -1;
    const double x = X / sum, y = Y / sum;
    if (!(x > 0.20 && x < 0.60) || !(y > 0.15 && y < 0.55)) return -1;
    if (!(std::fabs(0.1858 - y) > 0.02)) return -1;
    const double n = (x - 0.3320) / (0.1858 - y);
    const double cct = 437.0 * n * n * n + 3601.0 * n * n + 6861.0 * n + 5517.0;
    if (!(cct >= kCctMinPublish) || !(cct <= kCctMaxPublish)) return -1;
    *out = (float)cct;
    return 0;
}
void publishCctValue(float cct) {
    const int64_t now = clockNs();
    if (gCctFd < 0) {
        if (now - gCctOpenTriedNs < kCctOpenRetryNs) return;
        gCctOpenTriedNs = now;
        gCctFd = openOverwrite(kCctPath);
        if (gCctFd < 0) return;
        LOGI("publishing ambient cct to %s", kCctPath);
    }
    if (gCctWritten >= 0.0f) {
        if (now - gCctWrittenNs < kCctMinGapNs) return;
        float d = cct - gCctWritten;
        if (d < 0.0f) d = -d;
        if (d < kCctMinDeltaK && d < gCctWritten * kCctRelDelta) return;
    }
    char buf[16];
    int n = snprintf(buf, sizeof(buf), "%7.1f\n", (double)cct);
    if (n != 8) return;
    if (pwrite(gCctFd, buf, (size_t)n, 0) == (ssize_t)n) {
        gCctWritten = cct;
        gCctWrittenNs = now;
    }
}
void publishCct(const float* values, int count) {
    float cct;
    refreshCctOverride();
    if (gCctOverride >= 0.0f) {
        cct = gCctOverride;
    } else {
        static int logged = 0;
        if (cctFromChannels(values, count, &cct) != 0) {
            if (logged++ == 0)
                LOGI("cct: first sample has no usable colour (%d values, ch0=%.0f)", count,
                     values[0]);
            return;
        }
        if (logged++ == 0)
            LOGI("cct: first sample %.0f K (ch %.0f %.0f %.0f %.0f)", (double)cct, values[0],
                 values[1], values[2], values[3]);
    }
    gLastCct = cct;
    publishCctValue(cct);
}
char gSelfPath[PATH_MAX] = {0};
int gArgc = 0;
char** gArgv = nullptr;
int64_t gLastReExecNs = 0;
int64_t monoNs() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
void reExecSelf(const char* why) {
    const int64_t now = monoNs();
    if (gLastReExecNs != 0 && now - gLastReExecNs < 60LL * 1000000000) {
        LOGW("re-exec (%s) suppressed: last one was %lld ms ago", why,
             (long long)((now - gLastReExecNs) / 1000000));
        return;
    }
    gLastReExecNs = now;
    char stamp[32];
    snprintf(stamp, sizeof(stamp), "%lld", (long long)now);
    setenv("LIGHT_HAL_REEXEC_NS", stamp, 1);
    LOGI("re-exec (%s): replacing the process to get a fresh libssc client", why);
    if (gSelfPath[0] == 0 && readlink("/proc/self/exe", gSelfPath, sizeof(gSelfPath) - 1) < 0) {
        LOGE("re-exec: readlink(/proc/self/exe) failed: %s", strerror(errno));
        return;
    }
    std::vector<char*> args;
    if (gArgv != nullptr && gArgc > 0) {
        for (int i = 0; i < gArgc; i++) args.push_back(gArgv[i]);
    } else {
        args.push_back(gSelfPath);
    }
    args.push_back(nullptr);
    execv(gSelfPath, args.data());
    LOGE("re-exec failed: %s", strerror(errno));
}
int gListenFd = -1;
std::mutex gClientsLock;
int gClients[light_hal::kMaxClients] = {-1, -1, -1, -1, -1, -1, -1, -1};
std::atomic<uint32_t> gSeq{0};
std::atomic<int64_t> gFramesSent{0};
std::atomic<int64_t> gFrameDrops{0};
std::atomic<int64_t> gClientConnects{0};
std::atomic<int64_t> gSamples{0};
void writeBackendState() {
    if (!light_hal::debugEnabled()) return;
    int clients = 0;
    {
        std::lock_guard<std::mutex> lk(gClientsLock);
        for (int c : gClients)
            if (c >= 0) clients++;
    }
    char buf[256];
    int n = snprintf(buf, sizeof(buf),
                     "backend: clients=%d connects=%lld samples=%lld frames=%lld drops=%lld "
                     "seq=%u lux=%.1f cct=%.1f\n",
                     clients, (long long)gClientConnects.load(), (long long)gSamples.load(),
                     (long long)gFramesSent.load(), (long long)gFrameDrops.load(), gSeq.load(),
                     (double)gLastLux, (double)gLastCct);
    if (n <= 0) return;
    int fd = openOverwrite("/data/vendor/display/light_backend");
    if (fd < 0) return;
    ssize_t w = write(fd, buf, (size_t)n);
    (void)w;
    close(fd);
}
void clientReader(int fd) {
    uint8_t b;
    while (true) {
        ssize_t n = read(fd, &b, 1);
        if (n <= 0) break;
        if (b == light_hal::kCtlRearm) {
            gEngine.requestRearm("frontend-activate");
        } else if (b == light_hal::kCtlResume) {
            if (gEngine.rawStreamStale(2LL * 1000000000) &&
                gEngine.lightStreamStale(1LL * 1000000000)) {
                reExecSelf("resume");
            } else {
                LOGI("resume hint: streams are alive (or the panel is off), nothing to do");
            }
        }
    }
    {
        std::lock_guard<std::mutex> lk(gClientsLock);
        for (int& c : gClients) {
            if (c == fd) {
                c = -1;
                break;
            }
        }
    }
    close(fd);
    LOGI("frontend fd %d closed", fd);
}
void acceptLoop() {
    while (true) {
        int fd = accept4(gListenFd, nullptr, nullptr, SOCK_CLOEXEC);
        if (fd < 0) {
            if (errno == EINTR) continue;
            LOGE("accept failed: %s", strerror(errno));
            sleep(1);
            continue;
        }
        std::lock_guard<std::mutex> lk(gClientsLock);
        bool stored = false;
        for (int& c : gClients) {
            if (c < 0) {
                c = fd;
                stored = true;
                break;
            }
        }
        if (!stored) {
            LOGW("frontend rejected: all %d slots busy", light_hal::kMaxClients);
            close(fd);
            continue;
        }
        gClientConnects.fetch_add(1);
        LOGI("frontend connected (fd %d)", fd);
        std::thread(clientReader, fd).detach();
    }
}
void broadcast(const light_hal::Frame& f) {
    std::lock_guard<std::mutex> lk(gClientsLock);
    bool sent = false;
    for (int& c : gClients) {
        if (c < 0) continue;
        ssize_t n = send(c, &f, sizeof(f), MSG_DONTWAIT | MSG_NOSIGNAL);
        if (n == (ssize_t)sizeof(f)) {
            sent = true;
        } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            gFrameDrops.fetch_add(1);
        } else {
            LOGW("frontend fd %d gone (%s)", c, n < 0 ? strerror(errno) : "short write");
            c = -1;
        }
    }
    if (sent) gFramesSent.fetch_add(1);
}
//🐥 hi
bool gPendingChannels = false;
float gPendingCh[4] = {0, 0, 0, 0};
void onSample(int32_t type, const float* values, int count, int64_t tsNs) {
    if (count <= 0) return;
    if (type == kRawType) {
        if (count >= 4) {
            for (int i = 0; i < 4; i++) gPendingCh[i] = values[i];
            gPendingChannels = true;
        }
        publishCct(values, count);
        return;
    }
    if (type != kLightType) return;
    light_hal::Frame f{};
    f.magic = light_hal::kFrameMagic;
    f.seq = gSeq.fetch_add(1);
    f.tsNs = (uint64_t)tsNs;
    f.lux = values[0];
    f.luxValid = 1;
    if (gPendingChannels) {
        for (int i = 0; i < 4; i++) f.ch[i] = gPendingCh[i];
        f.channelsValid = 1;
        gPendingChannels = false;
    }
    gSamples.fetch_add(1);
    gLastLux = values[0];
    publishLux(values[0]);
    broadcast(f);
}
void statusLoop() {
    int ticks = 0;
    while (true) {
        sleep(5);
        writeBackendState();
        if (gEngine.started() && gEngine.rawStreamStale(30LL * 1000000000) &&
            gEngine.lightStreamStale(10LL * 1000000000)) {
            reExecSelf("raw stream dead");
        }
        const int leaked = gEngine.totalRebuilds();
        if (leaked >= kMaxLeakedIfaces) {
            const bool panel = gEngine.panelIsOn();
            if (!panel || leaked >= kHardLeakLimit) {
                LOGW("leak cap: %d ssc_interface rebuild(s), panel %s -> re-exec to free the leaked QMI clients",
                     leaked, panel ? "on" : "off");
                reExecSelf(panel ? "leak hard cap" : "leak cap (panel off)");
            }
        }
        if (++ticks % 6 != 0) continue;
        int64_t frames = gFramesSent.exchange(0);
        int64_t drops = gFrameDrops.exchange(0);
        int64_t conns = gClientConnects.exchange(0);
        int clients = 0;
        {
            std::lock_guard<std::mutex> lk(gClientsLock);
            for (int c : gClients)
                if (c >= 0) clients++;
        }
        LOGDBG("backend: clients=%d new=%lld frames/sample=%lld drops=%lld", clients,
             (long long)conns, (long long)frames, (long long)drops);
    }
}
int setupSocket() {
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        LOGE("socket: %s", strerror(errno));
        return -1;
    }
    sockaddr_un addr{};
    const socklen_t len = light_hal::sockAddr(&addr);
    if (bind(fd, (sockaddr*)&addr, len) != 0) {
        LOGE("bind @%s: %s", light_hal::kSocketName, strerror(errno));
        close(fd);
        return -1;
    }
    if (listen(fd, light_hal::kMaxClients) != 0) {
        LOGE("listen: %s", strerror(errno));
        close(fd);
        return -1;
    }
    return fd;
}
}  // namespace
int main(int argc, char** argv) {
    gArgc = argc;
    gArgv = argv;
    bool noEngine = false;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--no-engine") == 0) noEngine = true;
    }
    signal(SIGPIPE, SIG_IGN);
    if (const char* prev = getenv("LIGHT_HAL_REEXEC_NS")) {
        gLastReExecNs = atoll(prev);
        LOGI("re-exec chain: previous replacement %lld ms ago",
             (long long)((monoNs() - gLastReExecNs) / 1000000));
    }
    if (!light_hal::debugEnabled()) unlink("/data/vendor/display/light_backend");
    LOGI("light backend starting (pid %d, debug=%d)", (int)getpid(),
         (int)light_hal::debugEnabled());
    gListenFd = setupSocket();
    if (gListenFd < 0) return 1;
    std::thread(acceptLoop).detach();
    std::thread(statusLoop).detach();
    if (!noEngine) {
        gEngine.setEventSink(onSample);
        gEngine.setErrorSink([](const std::string& what) {
            LOGW("engine error: %s", what.c_str());
            gEngine.rearm("ssc-error");
        });
        std::thread([] {
            while (true) {
                if (gEngine.init()) {
                    gEngine.setSensorActive(kLightType, true);
                    gEngine.setSensorActive(kRawType, true);
                    LOGI("backend subscribed: light=%d raw=%d", kLightType, kRawType);
                    return;
                }
                LOGE("engine init failed, retrying in 5 s");
                sleep(5);
            }
        }).detach();
    }
    while (true) pause();
    return 0;
}
// 🐥 now gotta write readmes again..
