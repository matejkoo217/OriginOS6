// SPDX-License-Identifier: MIT
// Used to test the IPC and the resume path. 🐥
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

struct frame {
    uint32_t magic, seq;
    uint64_t ts;
    float lux, ch[4];
    uint32_t luxValid, channelsValid;
};

int main(int argc, char** argv) {
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) { perror("socket"); return 1; }
    struct sockaddr_un a;
    memset(&a, 0, sizeof(a));
    a.sun_family = AF_UNIX;
    memcpy(a.sun_path + 1, "light_hal", 9);
    socklen_t len = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 10);
    if (connect(fd, (struct sockaddr*)&a, len) != 0) { perror("connect"); return 1; }
    if (argc > 1 && argv[1][0] == 'R') {
        char c = 'R';
        ssize_t w = write(fd, &c, 1);
        printf("sent resume hint (%zd)\n", w);
    }
    struct frame f;
    int n = 0;
    float last = -1;
    while (read(fd, &f, sizeof(f)) == (ssize_t)sizeof(f)) {
        if (n == 0) {
            printf("first: magic=%08x seq=%u lux=%.2f ch=%.0f/%.0f/%.0f/%.0f flags=%u/%u\n",
                   f.magic, f.seq, f.lux, f.ch[0], f.ch[1], f.ch[2], f.ch[3], f.luxValid,
                   f.channelsValid);
        }
        last = f.lux;
        if (++n >= 100) break;
    }
    printf("frames=%d lastLux=%.2f\n", n, last);
    return 0;
}
