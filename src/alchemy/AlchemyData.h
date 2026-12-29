#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <map>
#include <string>
#include <utility>
#include <vector>

#include "CryEngine/CryCommon/CryExtension/CryGUID.h"

namespace QuickAlchemy {

enum class HerbBucket : uint8_t {
    Any = 0,
    FreshOnly = 1,
    DriedOnly = 2,
    DecayedOnly = 3,
};

struct ContainerHerbCounts {
    int fresh = 0;
    int decayed = 0;
    int dried = 0;

    int Total() const { return fresh + dried + decayed; }
};

struct IngredientView {
    CryGUID freshGuid{};
    CryGUID driedGuid{};
    std::string name;
    int requiredQty = 1;
    int freshCount = 0;
    int decayedCount = 0;
    int driedCount = 0;
    bool hasDriedVariant = false;
    bool isZeroDecayHerb = false;
    ContainerHerbCounts horse;
    ContainerHerbCounts stash;

    int TotalAvailable() const { return freshCount + driedCount + decayedCount; }
    int TotalWithStorage() const { return TotalAvailable() + horse.Total() + stash.Total(); }
    int NeededForBatches(int batches) const { return requiredQty * (std::max)(batches, 1); }
    int ShortfallForBatches(int batches) const { return (std::max)(0, NeededForBatches(batches) - TotalAvailable()); }
    bool CanRestockForBatches(int batches) const
    {
        const int need = NeededForBatches(batches);
        return TotalAvailable() < need && TotalWithStorage() >= need;
    }
};

struct ProductTierView {
    int quality = 1; // 1=Weak, 2=Standard, 3=Strong, 4=Henry's
    CryGUID itemId{};
    std::string name;
    int maxYield = 1;
};

struct RecipeView {
    uint32_t recipeId = 0;
    uint8_t baseMaterial = 0;
    std::string baseName;
    std::string name;
    std::string usage;
    int baseXP = 0;
    int32_t stepBonusXPFixed = 0;
    bool learned = false;
    std::vector<IngredientView> ingredients;
    std::vector<ProductTierView> products;
    std::vector<std::string> steps;
    int maxCraftable = 0;
    int maxCraftableWithStorage = 0;
};

struct PerkStatAffine {
    float scale = 1.0f;
    float add = 0.0f;

    float Eval(float seed) const
    {
        return (std::max)(0.0f, scale * seed + add);
    }
};

struct AlchemyRulesParams {
    float dryHerbQuality = 0.3f;
    float freshHerbQuality = 1.0f;
    float decayedHerbQuality = 0.01f;
    float resourcesQualityWeight = 0.2f;
    float firstQualityThresh = 0.9f;
    float secondQualityThresh = 0.7f;
    float xpMultSecond = 1.35f;
    float xpMultThird = 2.0f;
    PerkStatAffine apqMod{};
    PerkStatAffine alaMod{};
    float bapBonus = 0.0f;
    int bundleAlchemistBonus = 0;
    bool hasSecretOfSecrets = false;
    int alchemySkillPercent = 0;
};

struct BrewBatchSummary {
    int qualityTier = 1;
    std::string productName;
    int bottleCount = 0;
};

struct BrewBatchPlan {
    int qualityTier = 1;
    int maxYield = 1;
    CryGUID productId{};
    std::string productName;
};

struct HerbCostSummary {
    std::string name;
    int freshUsed = 0;
    int driedUsed = 0;
    int decayedUsed = 0;
};

struct ClassConsumption {
    CryGUID classGuid{};
    int count = 0;
    HerbBucket bucket = HerbBucket::Any;
};

struct BrewPlanPreview {
    bool valid = false;
    int requestedBatches = 0;
    int actualBatches = 0;
    int totalBottles = 0;
    float totalXP = 0.0f;
    std::vector<BrewBatchPlan> batches;
    std::vector<BrewBatchSummary> outputs;
    std::vector<HerbCostSummary> herbCosts;
    std::vector<ClassConsumption> classConsumptions;
};

struct AlchemySnapshot {
    AlchemyRulesParams rules;
    std::vector<RecipeView> recipes;
    bool hasHorseInventory = false;
    bool hasStashInventory = false;
};

inline const char* QualityLabelCN(int quality)
{
    switch (quality) {
    case 4: return "亨利特制";
    case 3: return "强效";
    case 2: return "普通";
    default: return "弱效";
    }
}

inline BrewPlanPreview ComputeVanillaBrewPlan(
    const RecipeView& recipe,
    const AlchemyRulesParams& rules,
    int requestedBatches,
    bool preferFreshFirst)
{
    BrewPlanPreview plan;
    plan.requestedBatches = requestedBatches;

    if (requestedBatches <= 0 || recipe.maxCraftable <= 0 || recipe.products.empty())
        return plan;

    const int batches = (std::min)(requestedBatches, recipe.maxCraftable);
    const size_t ingCount = recipe.ingredients.size();
    std::vector<int> remFresh(ingCount, 0);
    std::vector<int> remDried(ingCount, 0);
    std::vector<int> remDecayed(ingCount, 0);
    std::vector<int> usedFresh(ingCount, 0);
    std::vector<int> usedDried(ingCount, 0);
    std::vector<int> usedDecayed(ingCount, 0);

    for (size_t i = 0; i < ingCount; ++i) {
        remFresh[i] = recipe.ingredients[i].freshCount;
        remDried[i] = recipe.ingredients[i].driedCount;
        remDecayed[i] = recipe.ingredients[i].decayedCount;
    }

    std::map<int, BrewBatchSummary> byTier;
    plan.batches.reserve(static_cast<size_t>(batches));

    for (int b = 0; b < batches; ++b) {
        float qualitySum = 0.0f;
        int totalUnits = 0;

        for (size_t i = 0; i < ingCount; ++i) {
            const int need = (std::max)(recipe.ingredients[i].requiredQty, 1);
            int takeFresh = 0;
            int takeDried = 0;
            int takeDecayed = 0;

            if (preferFreshFirst) {
                takeFresh = (std::min)(need, remFresh[i]);
                int remNeed = need - takeFresh;
                takeDried = (std::min)(remNeed, remDried[i]);
                remNeed -= takeDried;
                takeDecayed = (std::min)(remNeed, remDecayed[i]);
            } else {
                takeDried = (std::min)(need, remDried[i]);
                int remNeed = need - takeDried;
                takeFresh = (std::min)(remNeed, remFresh[i]);
                remNeed -= takeFresh;
                takeDecayed = (std::min)(remNeed, remDecayed[i]);
            }

            if ((takeFresh + takeDried + takeDecayed) < need)
                return plan;

            remFresh[i] -= takeFresh;
            remDried[i] -= takeDried;
            remDecayed[i] -= takeDecayed;
            usedFresh[i] += takeFresh;
            usedDried[i] += takeDried;
            usedDecayed[i] += takeDecayed;

            qualitySum += static_cast<float>(takeFresh) * rules.freshHerbQuality +
                          static_cast<float>(takeDried) * rules.dryHerbQuality +
                          static_cast<float>(takeDecayed) * rules.decayedHerbQuality;
            totalUnits += need;
        }

        const float avgHerbQ = (totalUnits > 0) ? (qualitySum / static_cast<float>(totalUnits)) : 1.0f;
        const float wRes = rules.resourcesQualityWeight;
        const float baseScore = (1.0f - wRes) + wRes * avgHerbQ;
        const float coef = std::clamp(rules.apqMod.Eval(baseScore) + rules.bapBonus, 0.0f, 1.0f);

        // Matches WHGame.dll SelectProductByQuality (0x2E14BE0)
        const int prodCount = static_cast<int>(recipe.products.size());
        int idx = 0;
        if (prodCount == 4) {
            idx = (coef >= rules.firstQualityThresh) ? 2
                : (coef >= rules.secondQualityThresh ? 1 : 0);
        } else if (prodCount > 1) {
            idx = std::clamp<int>(
                static_cast<int>(std::lround(coef * static_cast<float>(prodCount - 2))),
                0,
                prodCount - 2);
        }
        if (rules.hasSecretOfSecrets && prodCount > 1) {
            idx = (std::min)(idx + 1, prodCount - 1);
        }

        const ProductTierView* prod = &recipe.products[static_cast<size_t>(idx)];

        // Matches WHGame.dll yield calculation (0x1FD44DE): floorf(GetPerkStatModifier(ala, maxYield + bundleAdd))
        const float baseYield = static_cast<float>(prod->maxYield + rules.bundleAlchemistBonus);
        const int bottles = (std::max)(1, static_cast<int>(std::floor(rules.alaMod.Eval(baseYield))));
        // Matches WHGame.dll XP multiplier (0x2CEEB58) + vanilla step bonus XP (fixed25_7)
        const int effectiveQuality = rules.hasSecretOfSecrets ? (std::max)(1, prod->quality - 1) : prod->quality;
        const float xpMult = (effectiveQuality >= 3) ? rules.xpMultThird
                           : (effectiveQuality == 2 ? rules.xpMultSecond : 1.0f);
        const float stepBonusXP = static_cast<float>((std::max)(recipe.stepBonusXPFixed, 0)) / 128.0f;
        const float batchXP = static_cast<float>((std::max)(recipe.baseXP, 0)) * xpMult + stepBonusXP;

        plan.batches.push_back({prod->quality, prod->maxYield, prod->itemId, prod->name});

        auto& agg = byTier[prod->quality];
        agg.qualityTier = prod->quality;
        agg.productName = prod->name;
        agg.bottleCount += bottles;

        plan.totalBottles += bottles;
        plan.totalXP += batchXP;
    }

    // Order outputs highest quality first (4 -> 1)
    for (auto it = byTier.rbegin(); it != byTier.rend(); ++it) {
        plan.outputs.push_back(it->second);
    }

    for (size_t i = 0; i < ingCount; ++i) {
        if (usedFresh[i] > 0 || usedDried[i] > 0 || usedDecayed[i] > 0) {
            plan.herbCosts.push_back({recipe.ingredients[i].name, usedFresh[i], usedDried[i], usedDecayed[i]});
        }
        if (usedFresh[i] > 0) {
            plan.classConsumptions.push_back({recipe.ingredients[i].freshGuid, usedFresh[i], HerbBucket::FreshOnly});
        }
        if (usedDecayed[i] > 0) {
            plan.classConsumptions.push_back({recipe.ingredients[i].freshGuid, usedDecayed[i], HerbBucket::DecayedOnly});
        }
        if (usedDried[i] > 0) {
            const CryGUID& driedTarget = recipe.ingredients[i].hasDriedVariant
                ? recipe.ingredients[i].driedGuid
                : recipe.ingredients[i].freshGuid;
            plan.classConsumptions.push_back({driedTarget, usedDried[i], HerbBucket::DriedOnly});
        }
    }

    plan.actualBatches = batches;
    plan.valid = true;
    return plan;
}

} // namespace QuickAlchemy
