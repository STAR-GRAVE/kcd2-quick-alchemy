#pragma once

#include "alchemy/AlchemyData.h"

namespace wh::entitymodule {
class C_Inventory;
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

void RequestRefresh();
void ResetCachedStorage();
StorageInventories ResolveInventoriesOnMainThread(bool forceRescanStash = false);
void UpdateOnMainThread(bool force = false);
AlchemySnapshot GetSnapshotCopy();
bool TryBuildLiveRecipeAndRules(uint32_t recipeId, RecipeView& outRecipe, AlchemyRulesParams& outRules);
std::string FormatGuidString(const CryGUID& guid);

} // namespace QuickAlchemy::RecipeService
