#pragma once
#include <cstdint>
#include <string>

namespace QuickAlchemy {

struct Config {
    uint32_t toggleVirtualKey = 0x71; // VK_F2
    std::string toggleKeyName = "F2";
    bool showOnlyLearned = true;
    bool showOnlyCraftable = false;
    bool preferFreshHerbs = true;
    float fontSize = 20.0f;
};

Config GetConfigSnapshot();
uint32_t GetToggleVirtualKey();
void UpdateUiFilters(bool showOnlyLearned, bool showOnlyCraftable, bool preferFreshHerbs);
void LoadConfig();
void FlushPendingSaveOnMainThread();

} // namespace QuickAlchemy
