#include "hooks/AlchemyHooks.h"

#include <MinHook.h>
#include <spdlog/spdlog.h>
#include <atomic>
#include <cstdint>

#include "REL.h"
#include "crysystem/CCryAction.h"
#include "playermodule/C_Alchemy.h"
#include "overlay/Dx12Overlay.h"

namespace QuickAlchemy::Hooks {

namespace {

std::atomic<wh::playermodule::C_Alchemy*> g_activeSession{nullptr};

using AlchemyStartFn = char(__fastcall*)(wh::playermodule::C_Alchemy* self, uint32_t tableEntityId);
using AlchemyEndFn = uint64_t(__fastcall*)(wh::playermodule::C_Alchemy* self);

AlchemyStartFn g_origAlchemyStart = nullptr;
AlchemyEndFn g_origAlchemyEnd = nullptr;

char __fastcall HookedAlchemyStart(wh::playermodule::C_Alchemy* self, uint32_t tableEntityId)
{
    const char ok = g_origAlchemyStart(self, tableEntityId);
    if (!ok || !self) {
        spdlog::info("AlchemyStart(self={}, tableEntityId={}) -> {}", static_cast<void*>(self), tableEntityId, static_cast<int>(ok));
        return ok;
    }

    auto* fw = CCryAction::GetInstance();
    auto* clientActor = fw ? reinterpret_cast<wh::entitymodule::C_Actor*>(fw->GetClientActor()) : nullptr;
    if (!self->m_pPlayerActor || !clientActor || self->m_pPlayerActor != clientActor) {
        spdlog::info("AlchemyStart ignored (non-player session): self={}, sessionActor={}, clientActor={}, tableEntityId={}",
                     static_cast<void*>(self),
                     static_cast<void*>(self->m_pPlayerActor),
                     static_cast<void*>(clientActor),
                     tableEntityId);
        return ok;
    }

    spdlog::info("AlchemyStart(player self={}, tableEntityId={}) -> 1", static_cast<void*>(self), tableEntityId);
    g_activeSession.store(self, std::memory_order_release);
    return ok;
}

uint64_t __fastcall HookedAlchemyEnd(wh::playermodule::C_Alchemy* self)
{
    if (self != nullptr) {
        wh::playermodule::C_Alchemy* expected = self;
        if (g_activeSession.compare_exchange_strong(expected, nullptr, std::memory_order_acq_rel)) {
            spdlog::info("AlchemyEnd(player self={}): clearing active session and closing panel", static_cast<void*>(self));
            Overlay::ClosePanel();
        } else {
            spdlog::debug("AlchemyEnd(non-active self={}): ignored (active={})",
                          static_cast<void*>(self), static_cast<void*>(expected));
        }
    }
    return g_origAlchemyEnd(self);
}

} // namespace

bool InstallAlchemyHooks()
{
    void* startTarget = reinterpret_cast<void*>(REL::ID(47131).address());
    void* endTarget = reinterpret_cast<void*>(REL::ID(54603).address());
    spdlog::info("Installing alchemy hooks: AlchemyStart={}, AlchemyEnd={}", startTarget, endTarget);

    const MH_STATUS cStart = MH_CreateHook(startTarget, reinterpret_cast<void*>(&HookedAlchemyStart),
                                           reinterpret_cast<void**>(&g_origAlchemyStart));
    if (cStart != MH_OK) {
        spdlog::error("MH_CreateHook(AlchemyStart) failed: {}", static_cast<int>(cStart));
        return false;
    }
    const MH_STATUS cEnd = MH_CreateHook(endTarget, reinterpret_cast<void*>(&HookedAlchemyEnd),
                                         reinterpret_cast<void**>(&g_origAlchemyEnd));
    if (cEnd != MH_OK) {
        spdlog::error("MH_CreateHook(AlchemyEnd) failed: {}", static_cast<int>(cEnd));
        return false;
    }

    const MH_STATUS eStart = MH_EnableHook(startTarget);
    if (eStart != MH_OK) {
        spdlog::error("MH_EnableHook(AlchemyStart) failed: {}", static_cast<int>(eStart));
        return false;
    }
    const MH_STATUS eEnd = MH_EnableHook(endTarget);
    if (eEnd != MH_OK) {
        spdlog::error("MH_EnableHook(AlchemyEnd) failed: {}", static_cast<int>(eEnd));
        return false;
    }

    spdlog::info("Alchemy hooks installed successfully");
    return true;
}

wh::playermodule::C_Alchemy* GetActiveAlchemySession()
{
    return g_activeSession.load(std::memory_order_acquire);
}

bool IsAtAlchemyBench()
{
    return g_activeSession.load(std::memory_order_acquire) != nullptr;
}

void ClearActiveSession()
{
    auto* prev = g_activeSession.exchange(nullptr, std::memory_order_acq_rel);
    if (prev) {
        spdlog::info("ClearActiveSession: cleared active session {}", static_cast<void*>(prev));
    }
}

} // namespace QuickAlchemy::Hooks
