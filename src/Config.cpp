#include "Config.h"

#include <Windows.h>
#include <algorithm>
#include <atomic>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <mutex>

namespace QuickAlchemy {

namespace {

std::mutex g_configMutex;
Config g_config;
std::atomic<uint32_t> g_toggleVirtualKey{0x71};
std::atomic<bool> g_configSaveDirty{false};

std::string Trim(std::string s)
{
    auto isSpace = [](unsigned char c) { return std::isspace(c) != 0; };
    s.erase(s.begin(), std::find_if_not(s.begin(), s.end(), isSpace));
    s.erase(std::find_if_not(s.rbegin(), s.rend(), isSpace).base(), s.end());
    return s;
}

std::string ToUpper(std::string s)
{
    std::transform(s.begin(), s.end(), s.begin(),
                   [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
    return s;
}

uint32_t ParseVirtualKey(const std::string& raw, uint32_t fallback)
{
    const std::string key = ToUpper(Trim(raw));
    if (key.empty())
        return fallback;

    if (key.size() >= 2 && key[0] == 'F') {
        try {
            int fNum = std::stoi(key.substr(1));
            if (fNum >= 1 && fNum <= 24)
                return static_cast<uint32_t>(VK_F1 + (fNum - 1));
        } catch (...) {
        }
    }

    if (key == "TAB") return VK_TAB;
    if (key == "INSERT" || key == "INS") return VK_INSERT;
    if (key == "DELETE" || key == "DEL") return VK_DELETE;
    if (key == "HOME") return VK_HOME;
    if (key == "END") return VK_END;
    if (key == "PAGEUP" || key == "PGUP") return VK_PRIOR;
    if (key == "PAGEDOWN" || key == "PGDN") return VK_NEXT;
    if (key == "~" || key == "TILDE" || key == "GRAVE") return VK_OEM_3;
    if (key == "[" || key == "LBRACKET") return VK_OEM_4;
    if (key == "]" || key == "RBRACKET") return VK_OEM_6;
    if (key == "\\") return VK_OEM_5;

    if (key.size() == 1) {
        unsigned char c = static_cast<unsigned char>(key[0]);
        if ((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9'))
            return static_cast<uint32_t>(c);
    }

    if (key.rfind("0X", 0) == 0) {
        try {
            return static_cast<uint32_t>(std::stoul(key, nullptr, 16));
        } catch (...) {
        }
    }

    return fallback;
}

std::filesystem::path GetPluginDirectory()
{
    HMODULE self = nullptr;
    GetModuleHandleExW(
        GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
        reinterpret_cast<LPCWSTR>(&GetPluginDirectory),
        &self);

    wchar_t buf[MAX_PATH]{};
    DWORD len = GetModuleFileNameW(self, buf, MAX_PATH);
    if (len == 0)
        return std::filesystem::current_path();
    return std::filesystem::path(buf, buf + len).parent_path();
}

void SaveConfig()
{
    const Config snap = GetConfigSnapshot();
    const auto iniPath = GetPluginDirectory() / L"KCD2QuickAlchemy.ini";
    std::ofstream out(iniPath, std::ios::trunc);
    if (!out)
        return;

    out << "[General]\n";
    out << "; Hotkey to open/close the Quick Alchemy panel while at an alchemy bench (e.g. F2, F3, Tab, Insert)\n";
    out << "ToggleKey=" << snap.toggleKeyName << "\n";
    out << "ShowOnlyLearned=" << (snap.showOnlyLearned ? 1 : 0) << "\n";
    out << "ShowOnlyCraftable=" << (snap.showOnlyCraftable ? 1 : 0) << "\n";
    out << "PreferFreshHerbs=" << (snap.preferFreshHerbs ? 1 : 0) << "\n";
    out << "FontSize=" << static_cast<int>(snap.fontSize) << "\n";
}

} // namespace

Config GetConfigSnapshot()
{
    std::lock_guard lock(g_configMutex);
    return g_config;
}

uint32_t GetToggleVirtualKey()
{
    return g_toggleVirtualKey.load(std::memory_order_acquire);
}

void UpdateUiFilters(bool showOnlyLearned, bool showOnlyCraftable, bool preferFreshHerbs)
{
    {
        std::lock_guard lock(g_configMutex);
        g_config.showOnlyLearned = showOnlyLearned;
        g_config.showOnlyCraftable = showOnlyCraftable;
        g_config.preferFreshHerbs = preferFreshHerbs;
    }
    g_configSaveDirty.store(true, std::memory_order_release);
}

void LoadConfig()
{
    const auto iniPath = GetPluginDirectory() / L"KCD2QuickAlchemy.ini";
    if (!std::filesystem::exists(iniPath)) {
        {
            std::lock_guard lock(g_configMutex);
            g_toggleVirtualKey.store(g_config.toggleVirtualKey, std::memory_order_release);
        }
        SaveConfig();
        return;
    }

    std::ifstream in(iniPath);
    if (!in)
        return;

    Config loaded;
    {
        std::lock_guard lock(g_configMutex);
        loaded = g_config;
    }

    std::string line;
    while (std::getline(in, line)) {
        const auto hashPos = line.find_first_of("#;");
        if (hashPos != std::string::npos)
            line.erase(hashPos);
        line = Trim(line);
        if (line.empty() || line.front() == '[')
            continue;

        const auto eqPos = line.find('=');
        if (eqPos == std::string::npos)
            continue;

        const std::string k = ToUpper(Trim(line.substr(0, eqPos)));
        const std::string v = Trim(line.substr(eqPos + 1));

        if (k == "TOGGLEKEY") {
            loaded.toggleKeyName = v;
            loaded.toggleVirtualKey = ParseVirtualKey(v, VK_F2);
        } else if (k == "SHOWONLYLEARNED") {
            loaded.showOnlyLearned = (v == "1" || ToUpper(v) == "TRUE");
        } else if (k == "SHOWONLYCRAFTABLE") {
            loaded.showOnlyCraftable = (v == "1" || ToUpper(v) == "TRUE");
        } else if (k == "PREFERFRESHHERBS") {
            loaded.preferFreshHerbs = (v == "1" || ToUpper(v) == "TRUE");
        } else if (k == "FONTSIZE") {
            try {
                float fs = std::stof(v);
                if (fs >= 14.0f && fs <= 36.0f)
                    loaded.fontSize = fs;
            } catch (...) {
            }
        }
    }

    {
        std::lock_guard lock(g_configMutex);
        g_config = std::move(loaded);
        g_toggleVirtualKey.store(g_config.toggleVirtualKey, std::memory_order_release);
    }
}

void FlushPendingSaveOnMainThread()
{
    if (g_configSaveDirty.exchange(false, std::memory_order_acq_rel)) {
        SaveConfig();
    }
}

} // namespace QuickAlchemy
