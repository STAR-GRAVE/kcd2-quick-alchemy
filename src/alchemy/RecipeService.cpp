#include "alchemy/RecipeService.h"

#include <spdlog/spdlog.h>
#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <unordered_map>

#include "kcd.h"
#include "crysystem/SSystemGlobalEnvironment.h"
#include "crysystem/ScriptAnyValue.h"
#include "Offsets/vtables/IScriptSystem.h"
#include "entitymodule/C_InventoryManager.h"
#include "game/S_GameContext.h"
#include "hooks/AlchemyHooks.h"
#include "overlay/Dx12Overlay.h"

namespace QuickAlchemy::RecipeService {

namespace {

std::mutex g_snapshotMutex;
AlchemySnapshot g_snapshot;
std::atomic<bool> g_refreshRequested{true};
std::atomic<bool> g_resetStorageRequested{false};
uint64_t g_lastRefreshMs = 0;

wh::framework::WUID g_cachedStashWuid{0};
uint64_t g_lastStashScanMs = 0;
bool g_loggedHorseFound = false;
bool g_loggedStashFound = false;

uint64_t NowMs()
{
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
}

std::string LocalizeKey(const CryStringT<char>& rawKey)
{
    if (rawKey.empty())
        return {};

    std::string rawStr(rawKey.c_str());
    std::string bareKey = (!rawStr.empty() && rawStr.front() == '@') ? rawStr.substr(1) : rawStr;
    if (bareKey.empty())
        return rawStr;

    CryStringT<char> bareCry(bareKey.c_str());
    CryStringT<char> standardized = wh::framework::C_LocalizedString::Standardize(bareCry);

    auto* env = SSystemGlobalEnvironment::GetInstance();
    auto* sys = env ? env->pSystem : nullptr;
    auto* locMgr = sys ? sys->GetLocalizationManager() : nullptr;

    auto tryAccept = [&](const CryStringT<char>& candidate, const char* extraReject = nullptr) -> std::string {
        if (candidate.empty())
            return {};
        std::string res(candidate.c_str());
        if (res == bareKey || res == rawStr || res.front() == '@')
            return {};
        if (extraReject && res == extraReject)
            return {};
        return res;
    };

    CryStringT<char> out;
    if (locMgr) {
        if (locMgr->LocalizeLabel(bareKey.c_str(), out, false)) {
            if (std::string res = tryAccept(out); !res.empty())
                return res;
        }
        if (locMgr->LocalizeCryString(standardized, out, false)) {
            if (std::string res = tryAccept(out, standardized.c_str()); !res.empty())
                return res;
        }
    }

    if (wh::framework::C_LocalizedString::Localize(standardized, out, false)) {
        if (std::string res = tryAccept(out, standardized.c_str()); !res.empty())
            return res;
    }

    return rawStr;
}

std::string GetItemDisplayName(const CryGUID& classGuid)
{
    CryStringT<char> name;
    CryStringT<char> icon;
    float price = 0.0f;
    wh::guimodule::GetItemUiPresentation(classGuid, 0, name, icon, price);
    if (!name.empty()) {
        std::string localized = LocalizeKey(name);
        if (!localized.empty())
            return localized;
    }
    return FormatGuidString(classGuid);
}

bool IsAlchemyBaseItem(const CryGUID& classGuid)
{
    auto* db = wh::entitymodule::C_ItemDatabase::GetInstance();
    auto* classDef = db ? db->FindClassByGuid(classGuid) : nullptr;
    return classDef && classDef->IsType(wh::entitymodule::E_ItemType::AlchemyBase);
}

CryGUID FindDriedVariant(const CryGUID& classGuid)
{
    auto* db = wh::entitymodule::C_ItemDatabase::GetInstance();
    auto* classDef = db ? db->FindClassByGuid(classGuid) : nullptr;
    if (!classDef || !classDef->IsType(wh::entitymodule::E_ItemType::Herb))
        return CryGUID{};
    return classDef->GetAsHerbItemClass()->m_driedItemId;
}

const char* GetBaseMaterialNameCN(uint8_t baseMaterial)
{
    switch (baseMaterial) {
    case wh::playermodule::E_AlchemyPotionBaseType::Spiritus: return "烈酒";
    case wh::playermodule::E_AlchemyPotionBaseType::Oil:      return "油";
    case wh::playermodule::E_AlchemyPotionBaseType::Wine:     return "葡萄酒";
    case wh::playermodule::E_AlchemyPotionBaseType::Water:    return "水";
    default:                                                   return "未知基底";
    }
}

struct InventoryItemCounts {
    int fresh = 0;
    int decayed = 0;

    int Total() const { return fresh + decayed; }
};

std::unordered_map<CryGUID, InventoryItemCounts> BuildInventoryCounts(wh::entitymodule::C_Inventory* inventory)
{
    std::unordered_map<CryGUID, InventoryItemCounts> counts;
    if (!inventory)
        return counts;

    for (wh::entitymodule::C_Item* item : inventory->m_items) {
        if (!item || item->m_amount <= 0)
            continue;
        if ((item->m_flags & 2u) != 0) // excluded from inventory ops
            continue;
        auto* cls = item->GetClassData();
        if (!cls)
            continue;

        const float cond = item->GetCondition();
        auto& bucket = counts[cls->m_guid];
        if (cond < 0.5f) {
            bucket.decayed += item->m_amount;
        } else {
            bucket.fresh += item->m_amount;
        }
    }
    return counts;
}

AlchemyRulesParams ReadRulesParams(wh::rpgmodule::C_Soul* soul)
{
    AlchemyRulesParams p;
    auto* defs = wh::rpgmodule::S_RpgParamDefs::Get();
    if (defs) {
        if (defs->AlchemyDryHerbQuality.Value().asFloat > 0.0f)
            p.dryHerbQuality = defs->AlchemyDryHerbQuality.Value().asFloat;
        if (defs->AlchemyFreshHerbQuality.Value().asFloat > 0.0f)
            p.freshHerbQuality = defs->AlchemyFreshHerbQuality.Value().asFloat;
        if (defs->AlchemyDecayedHerbQuality.Value().asFloat > 0.0f)
            p.decayedHerbQuality = defs->AlchemyDecayedHerbQuality.Value().asFloat;
        if (defs->AlchemyResourcesQualityWeight.Value().asFloat >= 0.0f)
            p.resourcesQualityWeight = defs->AlchemyResourcesQualityWeight.Value().asFloat;
        if (defs->AlchemyResultCoefToFirstQuality.Value().asFloat > 0.0f)
            p.firstQualityThresh = defs->AlchemyResultCoefToFirstQuality.Value().asFloat;
        if (defs->AlchemyResultCoefToSecondQuality.Value().asFloat > 0.0f)
            p.secondQualityThresh = defs->AlchemyResultCoefToSecondQuality.Value().asFloat;
        if (defs->AlchemyXPMultiplierSecondQualityPotion.Value().asFloat > 0.0f)
            p.xpMultSecond = defs->AlchemyXPMultiplierSecondQualityPotion.Value().asFloat;
        if (defs->AlchemyXPMultiplierThirdQualityPotion.Value().asFloat > 0.0f)
            p.xpMultThird = defs->AlchemyXPMultiplierThirdQualityPotion.Value().asFloat;
    }

    if (soul) {
        p.apqBonus = soul->GetPerkStatModifier(wh::rpgmodule::E_PerkStat::apq);
        p.bapBonus = soul->GetDerivedStat(wh::rpgmodule::E_DerivedStat::Bap);
        p.extraYieldFromPerks = static_cast<int>(
            std::lround(soul->GetPerkStatModifier(wh::rpgmodule::E_PerkStat::ala)));
        // soul_ability_id 30 (0x1E) = Bundle Alchemist; soul_ability_id 63 = Secret of secrets
        if (defs && soul->HasAbility(0x1E)) {
            p.bundleAlchemistBonus = defs->BundleAlchemistPerkAdd.Value().asInt;
        }
        p.hasSecretOfSecrets = soul->HasAbility(63);
        p.alchemySkillPercent = static_cast<int>(
            std::lround(soul->GetSkillFraction(static_cast<uint32_t>(wh::rpgmodule::E_SoulSkill::alchemy)) * 100.0f));
    }
    return p;
}

ContainerHerbCounts ReadContainerHerbCounts(
    const std::unordered_map<CryGUID, InventoryItemCounts>& counts,
    const CryGUID& freshGuid,
    const CryGUID& driedGuid,
    bool hasDriedVariant)
{
    ContainerHerbCounts out;
    if (auto it = counts.find(freshGuid); it != counts.end()) {
        out.fresh = it->second.fresh;
        out.decayed = it->second.decayed;
    }
    if (hasDriedVariant) {
        if (auto it = counts.find(driedGuid); it != counts.end()) {
            out.dried = it->second.Total();
        }
    }
    return out;
}

RecipeView BuildRecipeView(
    const wh::playermodule::C_AlchemyRecipe& raw,
    wh::rpgmodule::C_Soul* soul,
    wh::rpgmodule::I_RPGMinigames* minigames,
    const std::unordered_map<CryGUID, InventoryItemCounts>& invCounts,
    const std::unordered_map<CryGUID, InventoryItemCounts>& horseCounts,
    const std::unordered_map<CryGUID, InventoryItemCounts>& stashCounts)
{
    RecipeView rv;
    rv.recipeId = raw.m_recipeId;
    rv.baseMaterial = static_cast<uint8_t>(raw.m_baseMaterial);
    rv.baseName = GetBaseMaterialNameCN(rv.baseMaterial);
    rv.name = LocalizeKey(raw.m_uiName);
    if (rv.name.empty())
        rv.name = "配方 #" + std::to_string(raw.m_recipeId);
    rv.usage = LocalizeKey(raw.m_uiUsage);
    rv.baseXP = raw.m_baseQualityRewardXP;
    rv.learned = (minigames && soul) ? minigames->IsRecipeLearned(soul, raw.m_recipeId) : false;

    std::unordered_map<CryGUID, size_t> ingIndexByGuid;
    for (const auto& ing : raw.m_ingredients) {
        // Mirrors WHGame 0x18175A4BC: AlchemyBase liquids (water/wine/oil/spiritus) are always
        // supplied by the bench and never counted against or deducted from inventory.
        if (IsAlchemyBaseItem(ing.m_ingredientItemId))
            continue;

        const int qty = (std::max)(static_cast<int>(ing.m_quantity), 1);
        auto [it, inserted] = ingIndexByGuid.emplace(ing.m_ingredientItemId, rv.ingredients.size());
        if (inserted) {
            IngredientView iv;
            iv.freshGuid = ing.m_ingredientItemId;
            iv.driedGuid = FindDriedVariant(ing.m_ingredientItemId);
            iv.hasDriedVariant = (iv.driedGuid != CryGUID{});
            iv.name = GetItemDisplayName(ing.m_ingredientItemId);
            iv.requiredQty = qty;

            const ContainerHerbCounts bag = ReadContainerHerbCounts(invCounts, iv.freshGuid, iv.driedGuid, iv.hasDriedVariant);
            iv.freshCount = bag.fresh;
            iv.decayedCount = bag.decayed;
            iv.driedCount = bag.dried;
            iv.horse = ReadContainerHerbCounts(horseCounts, iv.freshGuid, iv.driedGuid, iv.hasDriedVariant);
            iv.stash = ReadContainerHerbCounts(stashCounts, iv.freshGuid, iv.driedGuid, iv.hasDriedVariant);

            rv.ingredients.push_back(std::move(iv));
        } else {
            rv.ingredients[it->second].requiredQty += qty;
        }
    }

    int minBatches = rv.ingredients.empty() ? 0 : INT_MAX;
    int minBatchesStorage = rv.ingredients.empty() ? 0 : INT_MAX;
    for (const auto& iv : rv.ingredients) {
        const int canMakeBag = iv.TotalAvailable() / iv.requiredQty;
        const int canMakeAll = iv.TotalWithStorage() / iv.requiredQty;
        minBatches = (std::min)(minBatches, canMakeBag);
        minBatchesStorage = (std::min)(minBatchesStorage, canMakeAll);
    }
    rv.maxCraftable = (minBatches == INT_MAX) ? 0 : minBatches;
    rv.maxCraftableWithStorage = (minBatchesStorage == INT_MAX) ? 0 : minBatchesStorage;

    for (const auto& prod : raw.m_products) {
        ProductTierView pv;
        pv.quality = prod.m_quality;
        pv.itemId = prod.m_productItemId;
        pv.name = GetItemDisplayName(prod.m_productItemId);
        pv.maxYield = (std::max)(prod.m_maxYield, 1);
        rv.products.push_back(std::move(pv));
    }
    std::sort(rv.products.begin(), rv.products.end(),
              [](const ProductTierView& a, const ProductTierView& b) {
                  return a.quality < b.quality;
              });

    for (const auto& step : raw.m_steps) {
        if (!step.m_uiText.empty()) {
            std::string text = LocalizeKey(step.m_uiText);
            if (!text.empty())
                rv.steps.push_back(std::move(text));
        }
    }

    return rv;
}

void GetPlayerPointers(wh::entitymodule::C_Inventory*& outInv, wh::rpgmodule::C_Soul*& outSoul)
{
    outInv = nullptr;
    outSoul = nullptr;

    if (auto* session = Hooks::GetActiveAlchemySession()) {
        if (auto* actor = session->m_pPlayerActor) {
            outInv = actor->GetInventory();
            outSoul = actor->m_pSoul;
            if (outInv && outSoul)
                return;
        }
    }

    auto* fw = CCryAction::GetInstance();
    auto* clientActor = fw ? reinterpret_cast<wh::entitymodule::C_Actor*>(fw->GetClientActor()) : nullptr;
    if (clientActor) {
        if (!outInv) outInv = clientActor->GetInventory();
        if (!outSoul) outSoul = clientActor->m_pSoul;
    }
}

wh::entitymodule::C_Inventory* LookupInventoryWuid(
    wh::entitymodule::C_InventoryManager* invMgr,
    wh::framework::WUID wuid)
{
    if (!invMgr || wuid.m_value == 0 || wuid.tag() != wh::framework::E_WUIDTag::Inventory)
        return nullptr;
    return invMgr->LookupByWUID(wuid);
}

wh::framework::WUID ParseWuidFromLuaString(const char* text)
{
    if (!text || !*text)
        return wh::framework::WUID{0};

    // Lua tostring(wuid) formats as "userdata: 030000000000067F"
    for (const char* p = text; *p; ++p) {
        if (!std::isxdigit(static_cast<unsigned char>(*p)))
            continue;
        const char* end = p;
        while (std::isxdigit(static_cast<unsigned char>(*end)))
            ++end;
        if (end - p == 16) {
            char buf[17];
            std::memcpy(buf, p, 16);
            buf[16] = '\0';
            const uint64_t val = std::strtoull(buf, nullptr, 16);
            if (val != 0)
                return wh::framework::WUID{val};
        }
        p = end - 1;
    }
    return wh::framework::WUID{0};
}

wh::entitymodule::C_Inventory* QueryHorseInventory(
    Offsets::IScriptSystem* scriptSys,
    wh::entitymodule::C_Inventory* playerInv)
{
    if (!scriptSys)
        return nullptr;

    static const char* kHorseLua =
        "_G.__KCD2QA_HorseEntId = (player and player.player and player.player.GetHorseId) and player.player:GetHorseId() or nil";
    scriptSys->ExecuteBuffer(kHorseLua, std::strlen(kHorseLua), "KCD2QA_HorseInv", nullptr);

    ScriptAnyValue entVal;
    if (!scriptSys->GetGlobalAny("__KCD2QA_HorseEntId", entVal))
        return nullptr;

    EntityId horseEntId = 0;
    if (entVal.type == ANY_THANDLE && entVal.nHandle != 0) {
        horseEntId = static_cast<EntityId>(entVal.nHandle);
    } else if (entVal.type == ANY_TNUMBER && entVal.number > 0.0f) {
        horseEntId = static_cast<EntityId>(entVal.number);
    }
    if (horseEntId == 0)
        return nullptr;

    auto* ctx = wh::game::S_GameContext::GetInstance();
    auto* horseActor = ctx ? ctx->GetActorById(horseEntId) : nullptr;
    auto* inv = horseActor ? horseActor->GetInventory() : nullptr;
    if (inv && inv != playerInv) {
        if (!g_loggedHorseFound) {
            g_loggedHorseFound = true;
            spdlog::info("Resolved horse inventory: entId={}, wuid=0x{:016X}, items={}",
                         horseEntId, inv->m_wuid.m_value, inv->m_items.size());
        }
        return inv;
    }
    return nullptr;
}

wh::entitymodule::C_Inventory* QueryPlayerStashInventory(
    Offsets::IScriptSystem* scriptSys,
    wh::entitymodule::C_InventoryManager* invMgr,
    wh::entitymodule::C_Inventory* playerInv,
    wh::entitymodule::C_Inventory* horseInv,
    wh::framework::WUID& outStashWuid)
{
    outStashWuid = wh::framework::WUID{0};
    if (!scriptSys || !invMgr)
        return nullptr;

    static const char* kStashLua = R"lua(
_G.__KCD2QA_StashWuidStr = ""
if player and player.this and player.this.id and System and System.GetEntitiesByClass and EntityModule and EntityModule.GetInventoryOwner and Framework and Framework.IsValidWUID then
  local playerWuidStr = tostring(player.this.id)
  local stashes = System.GetEntitiesByClass("Stash")
  if stashes then
    local byMaster = {}
    for _, ent in pairs(stashes) do
      if ent and ent.stash and ent.stash.GetMasterInventory then
        local masterInv = ent.stash:GetMasterInventory()
        if masterInv and Framework.IsValidWUID(masterInv) then
          local mStr = tostring(masterInv)
          local rec = byMaster[mStr]
          if not rec then
            local oStr = tostring(EntityModule.GetInventoryOwner(masterInv))
            local isPlayerOrUnowned = (oStr == playerWuidStr) or (string.find(oStr, "0000000000000000", 1, true) ~= nil)
            rec = { str = mStr, count = 0, eligible = isPlayerOrUnowned }
            byMaster[mStr] = rec
          end
          rec.count = rec.count + 1
        end
      end
    end

    local bestStr = ""
    local bestCount = 0
    for _, rec in pairs(byMaster) do
      if rec.eligible and rec.count > bestCount then
        bestCount = rec.count
        bestStr = rec.str
      end
    end
    _G.__KCD2QA_StashWuidStr = bestStr
  end
end
)lua";

    scriptSys->ExecuteBuffer(kStashLua, std::strlen(kStashLua), "KCD2QA_StashInv", nullptr);

    ScriptAnyValue val;
    if (!scriptSys->GetGlobalAny("__KCD2QA_StashWuidStr", val) || val.type != ANY_TSTRING)
        return nullptr;

    const wh::framework::WUID wuid = ParseWuidFromLuaString(val.str);
    if (auto* inv = LookupInventoryWuid(invMgr, wuid); inv && inv != playerInv && inv != horseInv) {
        outStashWuid = wuid;
        if (!g_loggedStashFound) {
            g_loggedStashFound = true;
            spdlog::info("Resolved player shared stash: wuid=0x{:016X}, items={}",
                         wuid.m_value, inv->m_items.size());
        }
        return inv;
    }
    return nullptr;
}

} // namespace

std::string FormatGuidString(const CryGUID& guid)
{
    struct WinGuidLayout {
        uint32_t data1;
        uint16_t data2;
        uint16_t data3;
        uint8_t data4[8];
    };
    static_assert(sizeof(WinGuidLayout) == sizeof(CryGUID), "GUID size mismatch");
    WinGuidLayout g{};
    std::memcpy(&g, &guid, sizeof(g));

    char buf[40]{};
    std::snprintf(
        buf, sizeof(buf),
        "%08x-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x",
        g.data1, g.data2, g.data3,
        g.data4[0], g.data4[1], g.data4[2], g.data4[3],
        g.data4[4], g.data4[5], g.data4[6], g.data4[7]);
    return std::string(buf);
}

void RequestRefresh()
{
    g_refreshRequested.store(true, std::memory_order_release);
}

void ResetCachedStorage()
{
    g_resetStorageRequested.store(true, std::memory_order_release);
}

StorageInventories ResolveInventoriesOnMainThread(bool forceRescanStash)
{
    if (g_resetStorageRequested.exchange(false, std::memory_order_acq_rel)) {
        g_cachedStashWuid = wh::framework::WUID{0};
        g_lastStashScanMs = 0;
        g_loggedHorseFound = false;
        g_loggedStashFound = false;
    }

    StorageInventories res;
    GetPlayerPointers(res.player, res.soul);

    auto* invMgr = wh::entitymodule::C_InventoryManager::GetInstance();
    auto* env = SSystemGlobalEnvironment::GetInstance();
    auto* scriptSys = env ? env->pScriptSystem : nullptr;
    if (!invMgr || !scriptSys)
        return res;

    // 1. Horse inventory
    res.horse = QueryHorseInventory(scriptSys, res.player);

    // 2. Player shared stash (cached by WUID; rescans on miss/reset)
    if (g_cachedStashWuid.m_value != 0) {
        if (auto* stashInv = LookupInventoryWuid(invMgr, g_cachedStashWuid);
            stashInv && stashInv != res.player && stashInv != res.horse) {
            res.stash = stashInv;
        } else {
            g_cachedStashWuid = wh::framework::WUID{0};
            g_loggedStashFound = false;
        }
    }

    if (!res.stash) {
        const uint64_t now = NowMs();
        if (forceRescanStash || g_lastStashScanMs == 0 || (now - g_lastStashScanMs) >= 3000) {
            g_lastStashScanMs = now;
            wh::framework::WUID stashWuid{0};
            if (auto* stashInv = QueryPlayerStashInventory(scriptSys, invMgr, res.player, res.horse, stashWuid)) {
                g_cachedStashWuid = stashWuid;
                res.stash = stashInv;
            }
        }
    }

    return res;
}

void UpdateOnMainThread(bool force)
{
    const uint64_t now = NowMs();
    const bool requested = g_refreshRequested.exchange(false, std::memory_order_acq_rel);

    if (!force && !requested) {
        if (!Overlay::IsPanelOpen())
            return;
        if (now - g_lastRefreshMs < 350)
            return;
    }
    g_lastRefreshMs = now;

    auto* db = wh::playermodule::C_AlchemyRecipeDatabase::GetInstance();
    if (!db)
        return;

    const StorageInventories invs = ResolveInventoriesOnMainThread(force || requested);

    auto* rpg = wh::rpgmodule::C_RPGModule::GetInstance();
    auto* minigames = rpg ? static_cast<wh::rpgmodule::I_RPGMinigames*>(rpg->m_pMinigames) : nullptr;
    const auto invCounts = BuildInventoryCounts(invs.player);
    const auto horseCounts = BuildInventoryCounts(invs.horse);
    const auto stashCounts = BuildInventoryCounts(invs.stash);

    AlchemySnapshot next;
    next.rules = ReadRulesParams(invs.soul);
    next.hasHorseInventory = (invs.horse != nullptr);
    next.hasStashInventory = (invs.stash != nullptr);
    next.recipes.reserve(db->m_objects.size());

    for (const auto& raw : db->m_objects) {
        if (raw.m_recipeId == 0 || raw.m_products.empty())
            continue;
        next.recipes.push_back(BuildRecipeView(raw, invs.soul, minigames, invCounts, horseCounts, stashCounts));
    }

    std::sort(next.recipes.begin(), next.recipes.end(),
              [](const RecipeView& a, const RecipeView& b) {
                  if (a.learned != b.learned)
                      return a.learned > b.learned;
                  return a.recipeId < b.recipeId;
              });

    {
        std::lock_guard lock(g_snapshotMutex);
        g_snapshot = std::move(next);
    }
}

AlchemySnapshot GetSnapshotCopy()
{
    std::lock_guard lock(g_snapshotMutex);
    return g_snapshot;
}

bool TryBuildLiveRecipeAndRules(uint32_t recipeId, RecipeView& outRecipe, AlchemyRulesParams& outRules)
{
    auto* raw = wh::playermodule::C_AlchemyRecipeDatabase::GetRecipeById(recipeId);
    if (!raw)
        return false;

    const StorageInventories invs = ResolveInventoriesOnMainThread(false);
    if (!invs.player || !invs.soul)
        return false;

    auto* rpg = wh::rpgmodule::C_RPGModule::GetInstance();
    auto* minigames = rpg ? static_cast<wh::rpgmodule::I_RPGMinigames*>(rpg->m_pMinigames) : nullptr;
    const auto invCounts = BuildInventoryCounts(invs.player);
    const auto horseCounts = BuildInventoryCounts(invs.horse);
    const auto stashCounts = BuildInventoryCounts(invs.stash);

    outRules = ReadRulesParams(invs.soul);
    outRecipe = BuildRecipeView(*raw, invs.soul, minigames, invCounts, horseCounts, stashCounts);
    return true;
}

} // namespace QuickAlchemy::RecipeService
