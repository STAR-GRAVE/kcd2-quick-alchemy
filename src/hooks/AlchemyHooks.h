#pragma once

namespace wh::playermodule {
class C_Alchemy;
}

namespace QuickAlchemy::Hooks {

bool InstallAlchemyHooks();

wh::playermodule::C_Alchemy* GetActiveAlchemySession();
bool IsAtAlchemyBench();

} // namespace QuickAlchemy::Hooks
