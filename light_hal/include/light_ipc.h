// SPDX-License-Identifier: MIT
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <sys/un.h>
//🐥
namespace light_hal {
constexpr char kSocketName[] = "light_hal";
constexpr uint32_t kFrameMagic = 0x314c484c; // "LHL1"
constexpr uint8_t kCtlResume = 'R';
constexpr uint8_t kCtlRearm  = 'A';
constexpr int kMaxClients = 8;
inline socklen_t sockAddr(sockaddr_un* addr) {
    memset(addr, 0, sizeof(*addr));
    addr->sun_family = AF_UNIX;
    addr->sun_path[0] = '\0';
    memcpy(addr->sun_path + 1, kSocketName, sizeof(kSocketName) - 1);
    return (socklen_t)(offsetof(sockaddr_un, sun_path) + 1 + sizeof(kSocketName) - 1);
}
struct Frame {
    uint32_t magic;
    uint32_t seq;
    uint64_t tsNs;
    float lux;
    float ch[4];
    uint32_t luxValid;
    uint32_t channelsValid;
};
static_assert(sizeof(Frame) == 48, "frame layout is part of the ABI");
}  // namespace light_hal
