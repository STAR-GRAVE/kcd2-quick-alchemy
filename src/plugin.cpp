#include <Windows.h>
#include <MinHook.h>
#include <spdlog/sinks/basic_file_sink.h>
#include <spdlog/spdlog.h>
#include <cstring>
#include <filesystem>
#include <string>

#include "KCSE/KCSEAPI.h"
#include "REL.h"
#include "kcd.h"
#include "crysystem/SSystemGlobalEnvironment.h"
#include "crysystem/ScriptAnyValue.h"
#include "Offsets/vtables/IScriptSystem.h"
#include "Config.h"
#include "alchemy/QuickBrew.h"
#include "alchemy/RecipeService.h"
#include "hooks/AlchemyHooks.h"
#include "overlay/Dx12Overlay.h"

namespace {

uint64_t g_lastLuaSyncTickMs = 0;
bool g_benchPromptSynced = false;

std::string WideToAcp(const std::wstring& w)
{
    if (w.empty())
        return {};
    const int n = WideCharToMultiByte(CP_ACP, 0, w.c_str(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    if (n <= 0)
        return {};
    std::string out(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_ACP, 0, w.c_str(), static_cast<int>(w.size()), out.data(), n, nullptr, nullptr);
    return out;
}

void InitFileLogger()
{
    try {
        const std::filesystem::path logDir = std::filesystem::path(REL::Module::get().game_root()) / L"KCSE" / L"logs";
        std::error_code ec;
        std::filesystem::create_directories(logDir, ec);
        const std::filesystem::path logPath = logDir / L"KCD2QuickAlchemy.log";
        auto logger = spdlog::basic_logger_mt("KCD2QuickAlchemy", WideToAcp(logPath.wstring()), true);
        logger->set_level(spdlog::level::info);
        logger->flush_on(spdlog::level::info);
        logger->set_pattern("[%Y-%m-%d %H:%M:%S.%e] [%l] %v");
        spdlog::set_default_logger(logger);
        spdlog::info("KCD2QuickAlchemy logger initialized at {}", logPath.u8string());
    } catch (...) {
    }
}

constexpr const char* kQuickAlchemyHintKey = "ui_hud_quick_alchemy";
constexpr const char* kQuickAlchemyHintText = "一键炼金";

using LocalizeCryStringFn = bool(__fastcall*)(Offsets::ILocalizationManager*, const CryStringT<char>&, CryStringT<char>&, bool);
using LocalizeStringFn = bool(__fastcall*)(Offsets::ILocalizationManager*, const char*, CryStringT<char>&, bool);
using LocalizeLabelFn = bool(__fastcall*)(Offsets::ILocalizationManager*, const char*, CryStringT<char>&, bool);

LocalizeCryStringFn g_origLocalizeCryString = nullptr;
LocalizeStringFn g_origLocalizeString = nullptr;
LocalizeLabelFn g_origLocalizeLabel = nullptr;

bool IsQuickAlchemyHintKey(const char* s)
{
    if (!s)
        return false;
    if (*s == '@')
        ++s;
    return std::strcmp(s, kQuickAlchemyHintKey) == 0;
}

bool __fastcall HookedLocalizeCryString(Offsets::ILocalizationManager* self,
                                        const CryStringT<char>& text,
                                        CryStringT<char>& output,
                                        bool english)
{
    if (IsQuickAlchemyHintKey(text.c_str())) {
        output = kQuickAlchemyHintText;
        return true;
    }
    return g_origLocalizeCryString(self, text, output, english);
}

bool __fastcall HookedLocalizeString(Offsets::ILocalizationManager* self,
                                     const char* text,
                                     CryStringT<char>& output,
                                     bool english)
{
    if (IsQuickAlchemyHintKey(text)) {
        output = kQuickAlchemyHintText;
        return true;
    }
    return g_origLocalizeString(self, text, output, english);
}

bool __fastcall HookedLocalizeLabel(Offsets::ILocalizationManager* self,
                                    const char* label,
                                    CryStringT<char>& output,
                                    bool english)
{
    if (IsQuickAlchemyHintKey(label)) {
        output = kQuickAlchemyHintText;
        return true;
    }
    return g_origLocalizeLabel(self, label, output, english);
}

void EnsureLocalizationHook()
{
    static bool s_installed = false;
    if (s_installed)
        return;

    auto* env = SSystemGlobalEnvironment::GetInstance();
    auto* sys = env ? env->pSystem : nullptr;
    auto* locMgr = sys ? sys->GetLocalizationManager() : nullptr;
    if (!locMgr)
        return;

    auto** vtbl = *reinterpret_cast<void***>(locMgr);
    auto hookLoc = [](void* target, void* detour, void** orig, const char* name) -> bool {
        const MH_STATUS c = MH_CreateHook(target, detour, orig);
        const MH_STATUS e = (c == MH_OK || c == MH_ERROR_ALREADY_CREATED) ? MH_EnableHook(target) : c;
        spdlog::info("EnsureLocalizationHook({}): target={}, c={}, e={}",
                     name, target, static_cast<int>(c), static_cast<int>(e));
        return (c == MH_OK || c == MH_ERROR_ALREADY_CREATED) &&
               (e == MH_OK || e == MH_ERROR_ENABLED);
    };

    const bool ok0 = hookLoc(vtbl[21], reinterpret_cast<void*>(&HookedLocalizeCryString), reinterpret_cast<void**>(&g_origLocalizeCryString), "CryString");
    const bool ok1 = hookLoc(vtbl[22], reinterpret_cast<void*>(&HookedLocalizeString), reinterpret_cast<void**>(&g_origLocalizeString), "String");
    const bool ok2 = hookLoc(vtbl[23], reinterpret_cast<void*>(&HookedLocalizeLabel), reinterpret_cast<void**>(&g_origLocalizeLabel), "Label");

    if (ok0 && ok1 && ok2) {
        s_installed = true;
    }
}

bool IsBenchPromptLuaWrapped(Offsets::IScriptSystem* scriptSys)
{
    if (!scriptSys)
        return false;
    ScriptAnyValue wrappedVal;
    bool wrapped = false;
    return scriptSys->GetGlobalAny("__KCD2QuickAlchemy_Wrapped", wrappedVal) &&
           wrappedVal.CopyTo(wrapped) && wrapped;
}

void EnsureBenchPromptLuaHook(bool forceExecute = false)
{
    auto* env = SSystemGlobalEnvironment::GetInstance();
    auto* scriptSys = env ? env->pScriptSystem : nullptr;
    if (!scriptSys)
        return;

    if (!forceExecute && g_benchPromptSynced && IsBenchPromptLuaWrapped(scriptSys))
        return;

    static const char* kHookLua = R"lua(
if AlchemyTable and AlchemyTable.GetActions then
  if AlchemyTable.GetActions ~= _G.__KCD2QuickAlchemyWrappedFn then
    local origGetActions = AlchemyTable.GetActions
    AlchemyTable.OnQuickAlchemyHold = function(self, user)
      if not user or not user.id then
        return
      end
      if self and self.nUserId ~= nil and self.nUserId ~= 0 then
        return
      end
      if Minigame and Minigame.CanUseMinigame and not Minigame.CanUseMinigame(user.id) then
        return
      end
      _G.__KCD2QuickAlchemy_PendingOpen = true
    end
    local wrapped = function(self, user, firstFast)
      local out = origGetActions(self, user, firstFast)
      if out and #out > 0 then
        local canUse = true
        if out[1] and out[1].enabled ~= nil then
          canUse = out[1].enabled
        end
        if Action and AddInteractorAction and AHT_HOLD and inr_alchemy then
          AddInteractorAction(
            out,
            firstFast,
            Action():hint("@ui_hud_quick_alchemy"):action("use_other"):hintType(AHT_HOLD):func(AlchemyTable.OnQuickAlchemyHold):enabled(canUse):interaction(inr_alchemy)
          )
        end
      end
      return out
    end
    AlchemyTable.GetActions = wrapped
    _G.__KCD2QuickAlchemyWrappedFn = wrapped
  end
  _G.__KCD2QuickAlchemy_Wrapped = true
  if System and System.GetEntitiesByClass then
    local ents = System.GetEntitiesByClass("AlchemyTable")
    if ents then
      for _, ent in pairs(ents) do
        if ent then
          ent.OnQuickAlchemyHold = AlchemyTable.OnQuickAlchemyHold
          if ent.GetActions ~= AlchemyTable.GetActions then
            ent.GetActions = AlchemyTable.GetActions
          end
        end
      end
    end
  end
end
)lua";

    scriptSys->ExecuteBuffer(kHookLua, std::strlen(kHookLua), "KCD2QuickAlchemy_BenchPrompt", nullptr);

    if (IsBenchPromptLuaWrapped(scriptSys)) {
        g_benchPromptSynced = true;
        static bool s_loggedWrapped = false;
        if (!s_loggedWrapped) {
            s_loggedWrapped = true;
            spdlog::info("AlchemyTable bench prompt wrapper installed");
        }
    }
}

void PollBenchPromptOpenRequest()
{
    auto* env = SSystemGlobalEnvironment::GetInstance();
    auto* scriptSys = env ? env->pScriptSystem : nullptr;
    if (!scriptSys)
        return;

    ScriptAnyValue pending;
    if (scriptSys->GetGlobalAny("__KCD2QuickAlchemy_PendingOpen", pending) &&
        pending.type == ANY_TBOOLEAN && pending.b) {
        scriptSys->SetGlobalAny("__KCD2QuickAlchemy_PendingOpen", ScriptAnyValue(false));
        spdlog::info("Received __KCD2QuickAlchemy_PendingOpen from AlchemyTable hold action");
        QuickAlchemy::Overlay::OpenPanelFromBenchPrompt();
    }
}

void MainTick()
{
    const uint64_t now = GetTickCount64();
    if (now - g_lastLuaSyncTickMs >= 2000) {
        g_lastLuaSyncTickMs = now;
        EnsureLocalizationHook();
        EnsureBenchPromptLuaHook(false);
    }
    PollBenchPromptOpenRequest();
    QuickAlchemy::FlushPendingSaveOnMainThread();
    QuickAlchemy::QuickBrew::ProcessOnMainThread();
    QuickAlchemy::RecipeService::UpdateOnMainThread(false);
    KCSE::GetTaskInterface()->AddTask(&MainTick);
}

} // namespace

KCSE_PLUGIN_INFO("KCD2QuickAlchemy", "DeathNote", 1);

KCSE_PLUGIN_LOAD(kcse)
{
    InitFileLogger();
    QuickAlchemy::LoadConfig();

    const QuickAlchemy::Config cfg = QuickAlchemy::GetConfigSnapshot();
    spdlog::info("Config loaded: ToggleKey={} (VK=0x{:X}), ShowOnlyLearned={}, ShowOnlyCraftable={}, PreferFreshHerbs={}, FontSize={:.1f}",
                 cfg.toggleKeyName, cfg.toggleVirtualKey,
                 cfg.showOnlyLearned, cfg.showOnlyCraftable, cfg.preferFreshHerbs, cfg.fontSize);

    const MH_STATUS mhInit = MH_Initialize();
    spdlog::info("MH_Initialize -> {}", static_cast<int>(mhInit));
    if (mhInit != MH_OK && mhInit != MH_ERROR_ALREADY_INITIALIZED)
        return false;

    const bool alchemyOk = QuickAlchemy::Hooks::InstallAlchemyHooks();
    spdlog::info("InstallAlchemyHooks -> {}", alchemyOk);
    if (!alchemyOk)
        return false;

    kcse->GetMessagingInterface()->RegisterListener([](KCSE::Message* msg) {
        if (!msg)
            return;

        if (msg->type == KCSE::IMessagingInterface::kMessage_DataLoaded) {
            const bool overlayOk = QuickAlchemy::Overlay::InstallOverlayHooks();
            spdlog::info("kMessage_DataLoaded: InstallOverlayHooks -> {}", overlayOk);
            EnsureLocalizationHook();
            EnsureBenchPromptLuaHook(true);
            QuickAlchemy::RecipeService::ResetCachedStorage();
            QuickAlchemy::RecipeService::RequestRefresh();
            KCSE::GetTaskInterface()->AddTask(&MainTick);
        } else if (msg->type == KCSE::IMessagingInterface::kMessage_LoadGame ||
                   msg->type == KCSE::IMessagingInterface::kMessage_NewGame) {
            spdlog::info("Game load/new game message ({}): closing panel, clearing active session, and refreshing recipes", msg->type);
            QuickAlchemy::Overlay::ClosePanel();
            QuickAlchemy::Hooks::ClearActiveSession();
            g_benchPromptSynced = false;
            g_lastLuaSyncTickMs = 0;
            if (auto* env = SSystemGlobalEnvironment::GetInstance(); env && env->pScriptSystem) {
                env->pScriptSystem->SetGlobalAny("__KCD2QuickAlchemy_PendingOpen", ScriptAnyValue(false));
                env->pScriptSystem->SetGlobalAny("__KCD2QuickAlchemy_Wrapped", ScriptAnyValue(false));
            }
            EnsureLocalizationHook();
            EnsureBenchPromptLuaHook(true);
            QuickAlchemy::RecipeService::ResetCachedStorage();
            QuickAlchemy::RecipeService::RequestRefresh();
        }
    });

    spdlog::info("KCSEPlugin_Load completed successfully");
    return true;
}
