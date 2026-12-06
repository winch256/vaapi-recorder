#pragma once

#include <string>

// Test-only embedded levels. Keep them out of release builds by only
// compiling this header from playtest.cpp behind VAAPI_PLAYTEST.

namespace vaapi_recorder::playtest {

// A flat, obstacle-free corridor. The furthest object is at x=2000, so the
// classic end-of-level wall arrives after about 6.4 seconds at 1x speed. The
// 3600 End Trigger stack is kept as a fallback for platformer-mode builds and
// covers the common player heights.
inline constexpr char const* kAutoFlat = R"VAAPI_LEVEL(kS38,1_40_2_125_3_255_11_255_12_255_13_255_4_-1_6_1000_7_1_15_1_18_0_8_1|1_0_2_102_3_255_11_255_12_255_13_255_4_-1_6_1001_7_1_15_1_18_0_8_1|1_0_2_102_3_255_11_255_12_255_13_255_4_-1_6_1009_7_1_15_1_18_0_8_1|1_255_2_255_3_255_11_255_12_255_13_255_4_-1_6_1002_5_1_7_1_15_1_18_0_8_1|1_40_2_125_3_255_11_255_12_255_13_255_4_-1_6_1013_7_1_15_1_18_0_8_1|1_40_2_125_3_255_11_255_12_255_13_255_4_-1_6_1014_7_1_15_1_18_0_8_1|1_125_2_255_3_0_11_255_12_255_13_255_4_-1_6_1005_5_1_7_1_15_1_18_0_8_1|1_0_2_255_3_255_11_255_12_255_13_255_4_-1_6_1006_5_1_7_1_15_1_18_0_8_1|,kA13,0,kA15,0,kA16,0,kA14,,kA6,0,kA7,0,kA25,0,kA17,0,kA18,0,kS39,0,kA2,0,kA3,0,kA8,0,kA4,0,kA9,0,kA10,0,kA22,0,kA23,0,kA24,0,kA27,1,kA40,1,kA48,1,kA41,1,kA42,1,kA28,0,kA29,0,kA31,1,kA32,1,kA36,0,kA43,0,kA44,0,kA45,1,kA46,0,kA47,0,kA33,1,kA34,1,kA35,0,kA37,1,kA38,1,kA39,1,kA19,0,kA26,0,kA20,0,kA21,0,kA11,0;1,3600,2,2000,3,15,155,1,36,1,460,1,461,1,487,1;1,3600,2,2000,3,45,155,1,36,1,460,1,461,1,487,1;1,3600,2,2000,3,75,155,1,36,1,460,1,461,1,487,1;1,3600,2,2000,3,105,155,1,36,1,460,1,461,1,487,1;)VAAPI_LEVEL";

// The same no-input corridor with a full-strength grayscale shader trigger
// ahead of the player. Key 176 is the shader trigger's strength property.
inline std::string makeAutoShaderLevel() {
    std::string level(kAutoFlat);
    auto pos = level.find(';');
    if (pos != std::string::npos) level.insert(pos + 1, "1,2919,2,300,3,15,176,1;");
    return level;
}

// The same corridor with one spike on the ground at x=300. With no input the
// player dies there, the recorder discards the attempt on reset, and the
// harness stops shortly after the respawn. The spike sits far enough from the
// spawn point that a short post-respawn delay cannot cause a second death.
inline std::string makeAutoDeathLevel() {
    std::string level(kAutoFlat);
    auto pos = level.find(';');
    if (pos != std::string::npos) level.insert(pos + 1, "1,8,2,300,3,15;");
    return level;
}

} // namespace vaapi_recorder::playtest
