#include "alchemy/QuickBrew.h"

#include <spdlog/spdlog.h>
#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <map>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <vector>

#include "kcd.h"
#include "alchemy/AlchemyData.h"
#include "alchemy/RecipeService.h"
#include "hooks/AlchemyHooks.h"
#include "overlay/Dx12Overlay.h"

namespace QuickAlchemy::QuickBrew {

namespace {

#pragma pack(push, 4)
struct S_AlchemyRewardDesc {
    uint32_t recipeId = 0;        // +0x00
    uint32_t completedSteps = 0;  // +0x04
    uint32_t totalSteps = 0;      // +0x08
    int32_t  baseXPFixed = 0;     // +0x0C  (m_baseQualityRewardXP << 7)
    int32_t  bonusXPFixed = 0;    // +0x10
    int32_t  productQuality = 1;  // +0x14  (1..4)
    int32_t  productMaxYield = 1; // +0x18
    CryGUID  productItemId{};     // +0x1C
};
#pragma pack(pop)
static_assert(sizeof(S_AlchemyRewardDesc) == 0x2C, "S_AlchemyRewardDesc must be 0x2C");
static_assert(offsetof(S_AlchemyRewardDesc, productItemId) == 0x1C, "productItemId must be at 0x1C");

struct BrewRequest {
    uint32_t recipeId = 0;
    int count = 1;
    bool preferFreshFirst = true;
};

struct RestockRequest {
    uint32_t recipeId = 0;
    CryGUID freshGuid{}; // empty = restock all missing ingredients of recipe
    int targetBatches = 1;
    bool preferFreshFirst = true;
};

std::mutex g_queueMutex;
std::optional<BrewRequest> g_pendingBrew;
std::optional<RestockRequest> g_pendingRestock;
std::atomic<bool> g_brewInProgress{false};
std::atomic<bool> g_restockInProgress{false};

void ShowCenterToast(const std::string& text)
{
    auto* env = SSystemGlobalEnvironment::GetInstance();
    if (!env || !env->pFlashUI)
        return;

    _smart_ptr<Offsets::IUIElement> elem;
    env->pFlashUI->GetUIElement(elem, "hud");
    if (!elem)
        return;

    auto fp = elem->GetFlashPlayer();
    if (!fp)
        return;

    Offsets::FlashVarPtr root;
    if (!fp->GetVariable("_root", root.put()) || !root)
        return;

    SFlashVarValue args[4] = { text.c_str(), 2, 3000, true };
    root->Invoke("fc_showInfoText", args, 4, nullptr);
}

bool MatchesHerbBucket(HerbBucket itemBucket, HerbBucket filter)
{
    return filter == HerbBucket::Any || itemBucket == filter;
}

template <typename Fn>
void ForEachMatchingItem(
    wh::entitymodule::C_Inventory* inventory,
    const CryGUID& classGuid,
    HerbBucket bucket,
    Fn&& fn)
{
    if (!inventory)
        return;

    for (wh::entitymodule::C_Item* item : inventory->m_items) {
        if (!item || item->m_amount <= 0 || (item->m_flags & 2u) != 0)
            continue;
        auto* cls = item->GetClassData();
        if (!cls || cls->m_guid != classGuid)
            continue;

        if (!MatchesHerbBucket(RecipeService::ClassifyItemHerbBucket(item, cls), bucket))
            continue;

        const float cond = cls->IsType(wh::entitymodule::E_ItemType::Herb)
            ? item->GetCondition()
            : 1.0f;
        fn(item, cond);
    }
}

int CountMatchingInInventory(
    wh::entitymodule::C_Inventory* inventory,
    const CryGUID& classGuid,
    HerbBucket bucket)
{
    int total = 0;
    ForEachMatchingItem(inventory, classGuid, bucket, [&](wh::entitymodule::C_Item* item, float) {
        total += item->m_amount;
    });
    return total;
}

wh::entitymodule::C_Item* FindBestMatchingStack(
    wh::entitymodule::C_Inventory* inventory,
    const CryGUID& classGuid,
    HerbBucket bucket = HerbBucket::Any)
{
    wh::entitymodule::C_Item* best = nullptr;
    float bestCond = -1.0f;
    ForEachMatchingItem(inventory, classGuid, bucket, [&](wh::entitymodule::C_Item* item, float cond) {
        if (!best || cond > bestCond) {
            best = item;
            bestCond = cond;
        }
    });
    return best;
}

bool DeductFromInventory(
    wh::entitymodule::C_Inventory* inventory,
    const CryGUID& classGuid,
    int amount,
    HerbBucket bucket)
{
    if (!inventory || amount <= 0)
        return amount == 0;

    int remaining = amount;
    // Iterate stacks carefully because RemoveItem modifies m_items.
    // Pick the highest-condition matching stack first to match vanilla behavior.
    while (remaining > 0) {
        wh::entitymodule::C_Item* target = FindBestMatchingStack(inventory, classGuid, bucket);
        if (!target)
            return false;

        const int take = (std::min)(remaining, target->m_amount);
        if (take < target->m_amount) {
            if (!inventory->ChangeItemAmount(target, -take))
                return false;
        } else {
            inventory->RemoveItem(target, 2u, static_cast<uint32_t>(take));
        }
        remaining -= take;
    }

    return true;
}

std::vector<CryGUID> CollectSlottedKeys(wh::playermodule::C_Alchemy* session)
{
    std::vector<CryGUID> slottedKeys;
    if (!session)
        return slottedKeys;

    const auto& bs = session->m_brewState;
    slottedKeys.reserve(6);

    auto collectKey = [&](const CryGUID& key) {
        if (key == CryGUID{})
            return;
        if (std::find(slottedKeys.begin(), slottedKeys.end(), key) == slottedKeys.end()) {
            slottedKeys.push_back(key);
        }
    };

    for (const CryGUID& key : bs.m_herbSlotKey) {
        collectKey(key);
    }
    for (const CryGUID& key : bs.m_specialSlotKey) {
        collectKey(key);
    }
    return slottedKeys;
}

void RestockSlottedKeys(
    wh::playermodule::C_Alchemy* session,
    wh::entitymodule::C_Inventory* inventory,
    const std::vector<CryGUID>& slottedKeys)
{
    if (!session || !inventory || slottedKeys.empty())
        return;

    if (session->m_director.IsSlotOccupied(wh::playermodule::E_AlchemyDirectorSlot::Verb)) {
        spdlog::info("RestockSlottedKeys skipped: bench verb animation is active");
        return;
    }

    size_t restocked = 0;
    for (const CryGUID& key : slottedKeys) {
        if (auto* item = FindBestMatchingStack(inventory, key)) {
            session->ApplyIngredient(item->m_wuid);
            ++restocked;
        }
    }

    spdlog::info("RestockSlottedKeys: {} slotted key(s) -> restocked {} live stack(s)",
                 slottedKeys.size(), restocked);
}

void SyncAlchemyBenchSlots(
    wh::playermodule::C_Alchemy* session,
    wh::entitymodule::C_Inventory* inventory)
{
    if (!session || !inventory)
        return;

    if (session->m_director.IsSlotOccupied(wh::playermodule::E_AlchemyDirectorSlot::Verb)) {
        spdlog::info("SyncAlchemyBenchSlots skipped: bench verb animation is active");
        return;
    }

    const std::vector<CryGUID> slottedKeys = CollectSlottedKeys(session);
    if (slottedKeys.empty())
        return;

    session->ClearIngredientSlots();
    RestockSlottedKeys(session, inventory, slottedKeys);
}

void ExecuteBrew(const BrewRequest& req)
{
    spdlog::info("ExecuteBrew start: recipeId={}, count={}, preferFreshFirst={}",
                 req.recipeId, req.count, req.preferFreshFirst);

    auto* session = Hooks::GetActiveAlchemySession();
    if (!session && !Overlay::IsPanelOpen()) {
        spdlog::warn("ExecuteBrew aborted: no active alchemy session or open panel");
        return;
    }

    if (session && session->m_director.IsSlotOccupied(wh::playermodule::E_AlchemyDirectorSlot::Verb)) {
        spdlog::info("ExecuteBrew aborted: bench verb animation is active");
        ShowCenterToast("请等待当前动作完成");
        return;
    }

    wh::entitymodule::C_Actor* actor = session ? session->m_pPlayerActor : nullptr;
    if (!actor) {
        if (auto* fw = CCryAction::GetInstance()) {
            actor = reinterpret_cast<wh::entitymodule::C_Actor*>(fw->GetClientActor());
        }
    }
    auto* inventory = actor ? actor->GetInventory() : nullptr;
    auto* soul = actor ? actor->m_pSoul : nullptr;
    auto* rpg = wh::rpgmodule::C_RPGModule::GetInstance();
    auto* minigames = rpg ? static_cast<wh::rpgmodule::I_RPGMinigames*>(rpg->m_pMinigames) : nullptr;
    auto* rawRecipe = wh::playermodule::C_AlchemyRecipeDatabase::GetRecipeById(req.recipeId);
    if (!inventory || !soul || !minigames || !rawRecipe) {
        spdlog::warn("ExecuteBrew aborted: missing inventory={}, soul={}, minigames={}, rawRecipe={}",
                     static_cast<void*>(inventory), static_cast<void*>(soul),
                     static_cast<void*>(minigames), static_cast<void*>(rawRecipe));
        return;
    }

    RecipeView recipe;
    AlchemyRulesParams rules;
    const RecipeService::StorageInventories bagOnly{inventory, nullptr, nullptr, soul};
    if (!RecipeService::TryBuildLiveRecipeAndRules(req.recipeId, bagOnly, recipe, rules, false)) {
        spdlog::warn("ExecuteBrew aborted: TryBuildLiveRecipeAndRules failed for {}", req.recipeId);
        return;
    }

    const BrewPlanPreview plan = ComputeVanillaBrewPlan(recipe, rules, req.count, req.preferFreshFirst);
    if (!plan.valid) {
        spdlog::info("ExecuteBrew aborted: insufficient ingredients for {}", recipe.name);
        ShowCenterToast("材料不足，无法炼制");
        return;
    }

    // Verify all required stacks exist in sufficient quantity BEFORE mutating inventory or bench slots.
    for (const auto& cost : plan.classConsumptions) {
        const int have = CountMatchingInInventory(inventory, cost.classGuid, cost.bucket);
        if (have < cost.count) {
            spdlog::warn("ExecuteBrew pre-check failed for {} (need={}, have={}, bucket={})",
                         RecipeService::FormatGuidString(cost.classGuid), cost.count, have, static_cast<int>(cost.bucket));
            ShowCenterToast("材料不足，无法炼制");
            RecipeService::RequestRefresh();
            return;
        }
    }

    // Clear bench ingredient slots BEFORE deducting items so m_specialSlotKey[i] is cleared
    // while the slotted special C_Item still exists in C_ItemManager.
    std::vector<CryGUID> slottedKeys;
    if (session) {
        slottedKeys = CollectSlottedKeys(session);
        if (!slottedKeys.empty()) {
            session->ClearIngredientSlots();
        }
    }

    for (const auto& cost : plan.classConsumptions) {
        if (!DeductFromInventory(inventory, cost.classGuid, cost.count, cost.bucket)) {
            spdlog::error("ExecuteBrew failed deducting ingredient {} x{} (bucket={})",
                          RecipeService::FormatGuidString(cost.classGuid), cost.count, static_cast<int>(cost.bucket));
            RestockSlottedKeys(session, inventory, slottedKeys);
            ShowCenterToast("扣除草药失败，已中止");
            RecipeService::RequestRefresh();
            return;
        }
    }

    const uint32_t totalSteps = static_cast<uint32_t>(rawRecipe->m_steps.size());
    const int32_t baseXPFixed = rawRecipe->m_baseQualityRewardXP << 7;

    std::map<int, uint32_t> grantedByTier;
    uint32_t totalGrantedBottles = 0;

    for (const auto& batch : plan.batches) {
        S_AlchemyRewardDesc desc{};
        desc.recipeId = rawRecipe->m_recipeId;
        desc.completedSteps = totalSteps;
        desc.totalSteps = totalSteps;
        desc.baseXPFixed = baseXPFixed;
        desc.bonusXPFixed = recipe.stepBonusXPFixed;
        desc.productQuality = batch.qualityTier;
        desc.productMaxYield = batch.maxYield;
        desc.productItemId = batch.productId;

        CryGUID grantedId{};
        uint32_t grantedCount = 0;
        const bool ok = minigames->GrantAlchemyReward(soul, &desc, &grantedId, &grantedCount);
        if (!ok) {
            spdlog::warn("GrantAlchemyReward returned false for recipe {} (tier={}, product={})",
                         rawRecipe->m_recipeId, batch.qualityTier,
                         RecipeService::FormatGuidString(batch.productId));
            continue;
        }

        int tier = batch.qualityTier;
        if (grantedId != CryGUID{} && grantedId != batch.productId) {
            for (const auto& p : recipe.products) {
                if (p.itemId == grantedId) {
                    tier = p.quality;
                    break;
                }
            }
        }
        grantedByTier[tier] += grantedCount;
        totalGrantedBottles += grantedCount;
    }

    if (totalGrantedBottles > 0 && !minigames->IsRecipeLearned(soul, recipe.recipeId)) {
        minigames->MarkRecipeLearned(soul, recipe.recipeId);
    }

    RestockSlottedKeys(session, inventory, slottedKeys);

    spdlog::info("ExecuteBrew done (native GrantAlchemyReward): recipe={} ({}), batches={}, grantedBottles={}",
                 recipe.name, recipe.recipeId, plan.actualBatches, totalGrantedBottles);

    if (totalGrantedBottles > 0) {
        std::ostringstream toast;
        toast << "已炼制：" << recipe.name << "（";
        bool first = true;
        for (auto it = grantedByTier.rbegin(); it != grantedByTier.rend(); ++it) {
            if (!first) toast << "，";
            first = false;
            toast << QualityLabelCN(it->first) << " x" << it->second;
        }
        toast << "）";
        ShowCenterToast(toast.str());
    }

    RecipeService::UpdateOnMainThread(true);
}

int TransferClassFromInventory(
    wh::entitymodule::C_Inventory* destInv,
    wh::entitymodule::C_Inventory* srcInv,
    const CryGUID& classGuid,
    int amount,
    HerbBucket bucket)
{
    if (!destInv || !srcInv || destInv == srcInv || amount <= 0)
        return 0;

    int movedTotal = 0;
    int remaining = amount;
    while (remaining > 0) {
        wh::entitymodule::C_Item* stack = FindBestMatchingStack(srcInv, classGuid, bucket);
        if (!stack)
            break;

        const int stackAmt = stack->m_amount;
        const int take = (std::min)(remaining, stackAmt);
        const uint32_t moveCount = (take >= stackAmt) ? 0u : static_cast<uint32_t>(take);
        wh::entitymodule::C_Item* moved = destInv->MoveItemIn(stack, moveCount, true);
        if (!moved) {
            spdlog::warn("MoveItemIn returned null for class={} take={} stackAmt={}",
                         RecipeService::FormatGuidString(classGuid), take, stackAmt);
            break;
        }

        remaining -= take;
        movedTotal += take;
    }

    return movedTotal;
}

int TransferIngredientFromInventory(
    wh::entitymodule::C_Inventory* destInv,
    wh::entitymodule::C_Inventory* srcInv,
    const IngredientView& ing,
    int amount,
    bool preferFreshFirst)
{
    if (!destInv || !srcInv || destInv == srcInv || amount <= 0)
        return 0;

    int moved = 0;
    auto pull = [&](const CryGUID& guid, HerbBucket bucket) {
        if (moved >= amount)
            return;
        moved += TransferClassFromInventory(destInv, srcInv, guid, amount - moved, bucket);
    };

    const bool hasDried = ing.hasDriedVariant || ing.isZeroDecayHerb;
    const CryGUID& driedTarget = ing.hasDriedVariant ? ing.driedGuid : ing.freshGuid;

    if (preferFreshFirst) {
        pull(ing.freshGuid, HerbBucket::FreshOnly);
        if (hasDried) {
            pull(driedTarget, HerbBucket::DriedOnly);
        }
        pull(ing.freshGuid, HerbBucket::DecayedOnly);
    } else {
        if (hasDried) {
            pull(driedTarget, HerbBucket::DriedOnly);
        }
        pull(ing.freshGuid, HerbBucket::FreshOnly);
        pull(ing.freshGuid, HerbBucket::DecayedOnly);
    }

    return moved;
}

void ExecuteRestock(const RestockRequest& req)
{
    const bool singleIngredient = (req.freshGuid != CryGUID{});
    const int batches = (std::max)(req.targetBatches, 1);

    auto* session = Hooks::GetActiveAlchemySession();
    if (!session && !Overlay::IsPanelOpen()) {
        spdlog::warn("ExecuteRestock aborted: no active alchemy session or open panel");
        return;
    }

    const RecipeService::StorageInventories invs = RecipeService::ResolveInventoriesOnMainThread();
    if (!invs.player) {
        spdlog::warn("ExecuteRestock aborted: player inventory unavailable");
        return;
    }

    RecipeView recipe;
    AlchemyRulesParams rules;
    if (!RecipeService::TryBuildLiveRecipeAndRules(req.recipeId, invs, recipe, rules, true)) {
        spdlog::warn("ExecuteRestock aborted: TryBuildLiveRecipeAndRules failed for {}", req.recipeId);
        return;
    }

    int totalMoved = 0;
    int totalFromHorse = 0;
    int totalFromStash = 0;
    std::string singleName;

    for (const auto& ing : recipe.ingredients) {
        if (singleIngredient && ing.freshGuid != req.freshGuid)
            continue;

        singleName = ing.name;
        const int shortfall = ing.ShortfallForBatches(batches);
        if (shortfall <= 0)
            continue;

        int movedHorse = 0;
        if (invs.horse) {
            movedHorse = TransferIngredientFromInventory(invs.player, invs.horse, ing, shortfall, req.preferFreshFirst);
        }

        int movedStash = 0;
        if (movedHorse < shortfall && invs.stash) {
            movedStash = TransferIngredientFromInventory(invs.player, invs.stash, ing, shortfall - movedHorse, req.preferFreshFirst);
        }

        totalFromHorse += movedHorse;
        totalFromStash += movedStash;
        totalMoved += (movedHorse + movedStash);

        spdlog::info("ExecuteRestock ingredient={} shortfall={} -> horse={}, stash={}",
                     ing.name, shortfall, movedHorse, movedStash);
    }

    if (totalMoved > 0) {
        if (session) {
            SyncAlchemyBenchSlots(session, invs.player);
        }

        std::ostringstream toast;
        if (singleIngredient && !singleName.empty()) {
            toast << "已补齐 " << singleName << " x" << totalMoved << "（";
        } else {
            toast << "已补齐材料 x" << totalMoved << "（";
        }
        bool needSep = false;
        if (totalFromHorse > 0) {
            toast << "马包 x" << totalFromHorse;
            needSep = true;
        }
        if (totalFromStash > 0) {
            if (needSep) toast << "，";
            toast << "仓库 x" << totalFromStash;
        }
        toast << "）";
        ShowCenterToast(toast.str());
    } else {
        ShowCenterToast("马包和仓库中无可补齐的材料");
    }

    RecipeService::UpdateOnMainThread(true);
}

} // namespace

void QueueBrew(uint32_t recipeId, int count, bool preferFreshFirst)
{
    std::lock_guard lock(g_queueMutex);
    if (g_pendingBrew.has_value() || g_brewInProgress.load(std::memory_order_acquire))
        return;
    g_pendingBrew = BrewRequest{recipeId, count, preferFreshFirst};
}

void QueueRestockIngredient(uint32_t recipeId, const CryGUID& freshGuid, int targetBatches, bool preferFreshFirst)
{
    std::lock_guard lock(g_queueMutex);
    if (g_pendingRestock.has_value() || g_restockInProgress.load(std::memory_order_acquire))
        return;
    g_pendingRestock = RestockRequest{recipeId, freshGuid, targetBatches, preferFreshFirst};
}

void QueueRestockRecipe(uint32_t recipeId, int targetBatches, bool preferFreshFirst)
{
    std::lock_guard lock(g_queueMutex);
    if (g_pendingRestock.has_value() || g_restockInProgress.load(std::memory_order_acquire))
        return;
    g_pendingRestock = RestockRequest{recipeId, CryGUID{}, targetBatches, preferFreshFirst};
}

void ProcessOnMainThread()
{
    std::optional<RestockRequest> localRestock;
    std::optional<BrewRequest> localBrew;
    {
        std::lock_guard lock(g_queueMutex);
        if (!g_pendingRestock.has_value() && !g_pendingBrew.has_value())
            return;
        localRestock.swap(g_pendingRestock);
        localBrew.swap(g_pendingBrew);
    }

    if (localRestock.has_value()) {
        g_restockInProgress.store(true, std::memory_order_release);
        ExecuteRestock(*localRestock);
        g_restockInProgress.store(false, std::memory_order_release);
    }

    if (localBrew.has_value()) {
        g_brewInProgress.store(true, std::memory_order_release);
        ExecuteBrew(*localBrew);
        g_brewInProgress.store(false, std::memory_order_release);
    }
}

} // namespace QuickAlchemy::QuickBrew
