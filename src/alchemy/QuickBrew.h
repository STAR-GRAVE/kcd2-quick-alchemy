#pragma once

#include <cstdint>

#include "CryEngine/CryCommon/CryExtension/CryGUID.h"

namespace QuickAlchemy::QuickBrew {

void QueueBrew(uint32_t recipeId, int count, bool preferFreshFirst);
void QueueRestockIngredient(uint32_t recipeId, const CryGUID& freshGuid, int targetBatches, bool preferFreshFirst);
void QueueRestockRecipe(uint32_t recipeId, int targetBatches, bool preferFreshFirst);
void ProcessOnMainThread();

} // namespace QuickAlchemy::QuickBrew
