// SPDX-License-Identifier: MIT
// move_probe standalone SSC pickup probe.
// Prints every event the pickup SUID delivers, so the HAL can be tested.
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstring>
#include <thread>
#include "move_engine.h"

static std::atomic<bool> gRun{true};
static std::atomic<int> gCount{0};

static void onEvent(const float* values, int count, int64_t ts) {
    int n = gCount.fetch_add(1) + 1;
    printf("[%6d] ts=%lld count=%d", n, (long long)ts, count);
    for (int i = 0; i < count && i < 8; i++) printf(" %.2f", values[i]);
    printf("\n");
    fflush(stdout);
}
static int send_ipc(const char* cmd) {
    int fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    struct sockaddr_un sa;
    memset(&sa, 0, sizeof(sa));
    sa.sun_family = AF_UNIX;
    sa.sun_path[0] = 0;
    strncpy(sa.sun_path + 1, "move_hal", sizeof(sa.sun_path) - 2);
    socklen_t len = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 1 + strlen("move_hal"));
    ssize_t n = sendto(fd, cmd, strlen(cmd), 0, (struct sockaddr*)&sa, len);
    close(fd);
    return (int)n;
}
//🐥
int main(int argc, char** argv) {
    if (argc > 1 && strcmp(argv[1], "--send") == 0) {
        const char* cmd = (argc > 2) ? argv[2] : "move";
        int n = send_ipc(cmd);
        printf("send @move_hal '%s' -> %d\n", cmd, n);
        return n < 0 ? 1 : 0;
    }
    int seconds = (argc > 1) ? atoi(argv[1]) : 30;
    printf("move probe: source=%s running %d s (msgid=%s thr=%s)\n",
           getenv("MOVE_HAL_SOURCE") ? getenv("MOVE_HAL_SOURCE") : "accel", seconds,
           getenv("MOVE_HAL_MSGID") ? getenv("MOVE_HAL_MSGID") : "default",
           getenv("MOVE_HAL_THRESHOLD") ? getenv("MOVE_HAL_THRESHOLD") : "default");
    MoveEngine engine;
    engine.setEventSink(onEvent);
    if (!engine.init()) {
        printf("engine init failed\n");
        return 1;
    }
    engine.setActive(true);
    for (int i = 0; i < seconds && gRun; i++) {
        std::this_thread::sleep_for(std::chrono::seconds(1));
    }
    engine.setActive(false);
    engine.shutdown();
    printf("total events: %d\n", gCount.load());
    return 0;
}
