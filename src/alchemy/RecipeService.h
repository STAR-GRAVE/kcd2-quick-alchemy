#pragma once

#include "alchemy/AlchemyData.h"

namespace wh::entitymodule {
class C_Inventory;
class C_Item;
class S_ItemClass;
}
namespace wh::rpgmodule {
class C_Soul;
}

namespace QuickAlchemy::RecipeService {

struct StorageInventories {
    wh::entitymodule::C_Inventory* player = nullptr;
    wh::entitymodule::C_Inventory* horse = nullptr;
    wh::entitymodule::C_Inventory* stash = nullptr;
    wh::rpgmodule::C_Soul* soul = nullptr;
};

HerbBucket ClassifyItemHerbBucket(
    const wh::entitymodule::C_Item* item,
    wh::entitymodule::S_ItemClass* cls);
void RequestRefresh();
void ResetCachedStorage();
StorageInventories ResolveInventoriesOnMainThread();
void UpdateOnMainThread(bool force = false);
AlchemySnapshot GetSnapshotCopy();
bool TryBuildLiveRecipeAndRules(
    uint32_t recipeId,
    const StorageInventories& invs,
    RecipeView& outRecipe,
    AlchemyRulesParams& outRules,
    bool includeStorage = true);
std::string FormatGuidString(const CryGUID& guid);

} // namespace QuickAlchemy::RecipeService
