// What the system's battery reports about itself beyond its level: the power now, its capacity
// against the one it was made with, and its charge cycles, for the menu bar's battery card. May block.
#pragma once

namespace atrium {

struct BatteryInfo {
    int watts10 = 0;        // tenths of a watt, > 0 charging, < 0 in use; 0: unknown or neither
    int minutesToFull = -1; // while charging; -1 unknown
    int health = -1;        // 0..100: what it holds full against its design; -1 unknown
    int cycles = 0;         // 0: not counted
};

BatteryInfo ReadBatteryInfo(); // several batteries added up

} // namespace atrium
