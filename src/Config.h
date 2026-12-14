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

Config& GetConfig();
void LoadConfig();
void SaveConfig();

} // namespace QuickAlchemy
