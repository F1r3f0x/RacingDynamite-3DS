#pragma once
#include <cstdint>
using u32 = uint32_t;
constexpr unsigned SYSCLOCK_ARM11 = 268111856;
enum : unsigned {
    KEY_A = 1,
    KEY_B = 2,
    KEY_SELECT = 4,
    KEY_START = 8,
    KEY_DRIGHT = 16,
    KEY_DLEFT = 32,
    KEY_DUP = 64,
    KEY_DDOWN = 128,
    KEY_R = 256,
    KEY_L = 512,
    KEY_X = 1024,
    KEY_Y = 2048,
    KEY_ZL = 16384,
    KEY_ZR = 32768,
    KEY_TOUCH = 1 << 20,
    KEY_UP = KEY_DUP,
    KEY_DOWN = KEY_DDOWN,
    KEY_LEFT = KEY_DLEFT,
    KEY_RIGHT = KEY_DRIGHT
};
struct circlePosition {
    int16_t dx, dy;
};
struct touchPosition {
    uint16_t px, py;
};
inline uint64_t svcGetSystemTick() { return 0; }
inline unsigned held{}, down{};
inline unsigned scans{};
inline void hidScanInput() { ++scans; }
inline unsigned hidKeysHeld() { return held; }
inline unsigned hidKeysDown() { return down; }
inline void hidCircleRead(circlePosition *) {}
inline void hidTouchRead(touchPosition *t) {
    t->px = 20;
    t->py = 90;
}
