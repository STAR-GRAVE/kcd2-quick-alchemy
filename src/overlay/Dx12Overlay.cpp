#include "overlay/Dx12Overlay.h"

#include <Windows.h>
#include <imm.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <MinHook.h>
#include <imgui.h>
#include <imgui_impl_dx12.h>
#include <imgui_impl_win32.h>
#include <spdlog/spdlog.h>

#pragma comment(lib, "imm32.lib")

#include <atomic>
#include <filesystem>
#include <mutex>
#include <vector>

#include "Config.h"
#include "KCSE/KCSEAPI.h"
#include "Offsets/vtables/IInput.h"
#include "alchemy/RecipeService.h"
#include "crysystem/CCryAction.h"
#include "crysystem/SSystemGlobalEnvironment.h"
#include "hooks/AlchemyHooks.h"
#include "ui/AlchemyPanel.h"

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);
extern ImGuiKey ImGui_ImplWin32_KeyEventToImGuiKey(WPARAM wParam, LPARAM lParam);

namespace QuickAlchemy::Overlay {

namespace {

std::atomic<bool> g_panelOpen{false};
std::atomic<bool> g_openedFromBenchPrompt{false};
std::atomic<bool> g_hooksInstalled{false};
std::atomic<bool> g_windowCaptured{false};
std::atomic<uint64_t> g_lastToggleTickMs{0};

std::mutex g_dxMutex;

std::atomic<HWND> g_hwnd{nullptr};
std::atomic<WNDPROC> g_origWndProc{nullptr};
std::atomic<IDXGISwapChain3*> g_capturedSwapChain{nullptr};

constexpr GUID kKcd2ModUploadQueueGuid = {
    0x8d4f6a12, 0x3b9c, 0x4e71, { 0x9a, 0x2e, 0x5c, 0x0f, 0x1d, 0x8b, 0x7e, 0x43 }
};

struct QueuedWinMsg {
    HWND hwnd;
    UINT msg;
    WPARAM wParam;
    LPARAM lParam;
    bool ctrl;
    bool shift;
    bool alt;
    bool super;
};

constexpr size_t kMaxQueuedWinMsgs = 512;
std::mutex g_winMsgMutex;
std::vector<QueuedWinMsg> g_winMsgQueue;
std::atomic<bool> g_wantTextInput{false};

const UINT g_msgSyncIme = RegisterWindowMessageW(L"KCD2QuickAlchemy_SyncIme");
std::atomic<bool> g_imeWantVisible{false};
std::atomic<int> g_imePosX{0};
std::atomic<int> g_imePosY{0};
std::atomic<int> g_imeLineHeight{20};

// Window-thread-only IME / key-up state (accessed exclusively in HookedWndProc)
bool g_imeSessionActive = false;
bool g_gameHadImeContext = false;
bool g_imeCurrentlyEnabled = false;
uint32_t g_swallowKeyUpVk = 0;

// Main-thread-only pause/input-lock state (accessed exclusively via KCSE TaskInterface)
bool g_gamePausedByMod = false;
bool g_inputLockedByMod = false;
constexpr uint16_t kPauseSourceSlot = 0;

std::atomic<DWORD> g_presentThreadId{0};
std::atomic<ID3D12Device*> g_device{nullptr};
std::atomic<ID3D12CommandQueue*> g_presentThreadQueue{nullptr};
std::atomic<ID3D12CommandQueue*> g_lastDirectQueue{nullptr};
std::atomic<ID3D12CommandQueue*> g_uploadQueue{nullptr};

ID3D12DescriptorHeap* g_rtvHeap = nullptr;
ID3D12DescriptorHeap* g_srvHeap = nullptr;
ID3D12GraphicsCommandList* g_cmdList = nullptr;
ID3D12Fence* g_fence = nullptr;
HANDLE g_fenceEvent = nullptr;
uint64_t g_nextFenceValue = 0;
std::vector<uint64_t> g_frameFenceValues;
std::vector<ID3D12CommandAllocator*> g_allocators;
std::vector<ID3D12Resource*> g_renderTargets;
std::vector<D3D12_CPU_DESCRIPTOR_HANDLE> g_rtvHandles;
DXGI_FORMAT g_rtvFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
DXGI_FORMAT g_imguiRtvFormat = DXGI_FORMAT_UNKNOWN;
UINT g_imguiBufferCount = 0;
bool g_imguiContextCreated = false;
bool g_imguiInitialized = false;
bool g_renderTargetsReady = false;

using PresentFn = HRESULT(WINAPI*)(IDXGISwapChain3*, UINT, UINT);
using Present1Fn = HRESULT(WINAPI*)(IDXGISwapChain3*, UINT, UINT, const DXGI_PRESENT_PARAMETERS*);
using ResizeBuffersFn = HRESULT(WINAPI*)(IDXGISwapChain*, UINT, UINT, UINT, DXGI_FORMAT, UINT);
using ResizeBuffers1Fn = HRESULT(WINAPI*)(IDXGISwapChain3*, UINT, UINT, UINT, DXGI_FORMAT, UINT, const UINT*, IUnknown* const*);
using ExecuteCommandListsFn = void(WINAPI*)(ID3D12CommandQueue*, UINT, ID3D12CommandList* const*);
using ClipCursorFn = BOOL(WINAPI*)(const RECT*);
using SetCursorPosFn = BOOL(WINAPI*)(int, int);

PresentFn g_origPresent = nullptr;
Present1Fn g_origPresent1 = nullptr;
ResizeBuffersFn g_origResizeBuffers = nullptr;
ResizeBuffers1Fn g_origResizeBuffers1 = nullptr;
ExecuteCommandListsFn g_origExecuteCommandLists = nullptr;
ClipCursorFn g_origClipCursor = nullptr;
SetCursorPosFn g_origSetCursorPos = nullptr;

thread_local bool t_inPresent = false;

struct ScopedBoolGuard {
    bool& flag;
    explicit ScopedBoolGuard(bool& f) : flag(f) { flag = true; }
    ~ScopedBoolGuard() { flag = false; }
};

ID3D12CommandQueue* GetActiveDrawQueue()
{
    ID3D12CommandQueue* q = g_presentThreadQueue.load(std::memory_order_acquire);
    return q ? q : g_lastDirectQueue.load(std::memory_order_acquire);
}

DXGI_FORMAT NormalizeRtvFormat(DXGI_FORMAT fmt)
{
    if (fmt == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB)
        return DXGI_FORMAT_R8G8B8A8_UNORM;
    if (fmt == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB)
        return DXGI_FORMAT_B8G8R8A8_UNORM;
    return fmt;
}

void WaitForFenceValue(uint64_t value)
{
    if (value == 0 || !g_fence)
        return;

    if (g_fence->GetCompletedValue() < value && g_fenceEvent) {
        if (SUCCEEDED(g_fence->SetEventOnCompletion(value, g_fenceEvent))) {
            WaitForSingleObject(g_fenceEvent, 5000);
        }
    }
}

void ReleaseRenderTargets()
{
    WaitForFenceValue(g_nextFenceValue);

    for (auto*& rt : g_renderTargets) {
        if (rt) {
            rt->Release();
            rt = nullptr;
        }
    }
    g_renderTargets.clear();
    g_rtvHandles.clear();
    for (auto*& alloc : g_allocators) {
        if (alloc) {
            alloc->Release();
            alloc = nullptr;
        }
    }
    g_allocators.clear();
    g_frameFenceValues.clear();
    g_nextFenceValue = 0;

    if (g_cmdList) {
        g_cmdList->Release();
        g_cmdList = nullptr;
    }
    if (g_rtvHeap) {
        g_rtvHeap->Release();
        g_rtvHeap = nullptr;
    }
    if (g_fence) {
        g_fence->Release();
        g_fence = nullptr;
    }
    if (g_fenceEvent) {
        CloseHandle(g_fenceEvent);
        g_fenceEvent = nullptr;
    }
    g_renderTargetsReady = false;
}

bool CreateRenderTargets(IDXGISwapChain3* swapChain)
{
    ID3D12Device* dev = g_device.load(std::memory_order_acquire);
    if (!dev || !swapChain)
        return false;

    DXGI_SWAP_CHAIN_DESC desc{};
    if (FAILED(swapChain->GetDesc(&desc)) || desc.BufferCount == 0)
        return false;

    const UINT bufCount = desc.BufferCount;
    g_rtvFormat = NormalizeRtvFormat(desc.BufferDesc.Format);

    D3D12_DESCRIPTOR_HEAP_DESC rtvDesc{};
    rtvDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    rtvDesc.NumDescriptors = bufCount;
    rtvDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
    if (FAILED(dev->CreateDescriptorHeap(&rtvDesc, IID_PPV_ARGS(&g_rtvHeap))))
        return false;

    const UINT rtvStep = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    D3D12_CPU_DESCRIPTOR_HANDLE cpuHandle = g_rtvHeap->GetCPUDescriptorHandleForHeapStart();

    g_renderTargets.resize(bufCount, nullptr);
    g_rtvHandles.resize(bufCount);
    g_allocators.resize(bufCount, nullptr);
    g_frameFenceValues.assign(bufCount, 0);

    for (UINT i = 0; i < bufCount; ++i) {
        ID3D12Resource* backBuf = nullptr;
        if (FAILED(swapChain->GetBuffer(i, IID_PPV_ARGS(&backBuf)))) {
            ReleaseRenderTargets();
            return false;
        }
        D3D12_RENDER_TARGET_VIEW_DESC viewDesc{};
        viewDesc.Format = g_rtvFormat;
        viewDesc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
        dev->CreateRenderTargetView(backBuf, &viewDesc, cpuHandle);
        g_renderTargets[i] = backBuf;
        g_rtvHandles[i] = cpuHandle;
        cpuHandle.ptr += rtvStep;

        if (FAILED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&g_allocators[i])))) {
            ReleaseRenderTargets();
            return false;
        }
    }

    if (FAILED(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, g_allocators[0], nullptr, IID_PPV_ARGS(&g_cmdList)))) {
        ReleaseRenderTargets();
        return false;
    }
    g_cmdList->Close();

    if (FAILED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g_fence)))) {
        ReleaseRenderTargets();
        return false;
    }
    g_fenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!g_fenceEvent) {
        ReleaseRenderTargets();
        return false;
    }
    g_nextFenceValue = 0;
    g_renderTargetsReady = true;
    return true;
}

void ApplyImGuiStyleAndFonts()
{
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.ConfigFlags |= ImGuiConfigFlags_NoMouseCursorChange;

    ImGuiStyle& style = ImGui::GetStyle();
    style.WindowRounding = 8.0f;
    style.ChildRounding = 5.0f;
    style.FrameRounding = 4.0f;
    style.ScrollbarRounding = 6.0f;
    style.WindowPadding = ImVec2(14.0f, 12.0f);
    style.FramePadding = ImVec2(8.0f, 5.0f);
    style.ItemSpacing = ImVec2(10.0f, 8.0f);
    style.Colors[ImGuiCol_WindowBg] = ImVec4(0.08f, 0.08f, 0.10f, 0.94f);
    style.Colors[ImGuiCol_ChildBg] = ImVec4(0.11f, 0.11f, 0.14f, 0.85f);
    style.Colors[ImGuiCol_TitleBg] = ImVec4(0.12f, 0.11f, 0.14f, 1.00f);
    style.Colors[ImGuiCol_TitleBgActive] = ImVec4(0.18f, 0.15f, 0.12f, 1.00f);
    style.Colors[ImGuiCol_Header] = ImVec4(0.28f, 0.24f, 0.16f, 0.85f);
    style.Colors[ImGuiCol_HeaderHovered] = ImVec4(0.38f, 0.32f, 0.20f, 0.95f);
    style.Colors[ImGuiCol_HeaderActive] = ImVec4(0.45f, 0.37f, 0.22f, 1.00f);
    style.Colors[ImGuiCol_Button] = ImVec4(0.24f, 0.22f, 0.20f, 1.00f);
    style.Colors[ImGuiCol_ButtonHovered] = ImVec4(0.34f, 0.30f, 0.26f, 1.00f);
    style.Colors[ImGuiCol_ButtonActive] = ImVec4(0.42f, 0.36f, 0.30f, 1.00f);

    const float fontSize = GetConfigSnapshot().fontSize;
    wchar_t winDir[MAX_PATH]{};
    GetWindowsDirectoryW(winDir, MAX_PATH);
    std::filesystem::path fontsDir = std::filesystem::path(winDir) / L"Fonts";

    const wchar_t* candidates[] = { L"msyh.ttc", L"msyh.ttf", L"simhei.ttf", L"simsun.ttc" };
    bool loaded = false;
    for (const wchar_t* name : candidates) {
        std::filesystem::path p = fontsDir / name;
        if (std::filesystem::exists(p)) {
            std::string pathUtf8 = p.u8string();
            if (io.Fonts->AddFontFromFileTTF(pathUtf8.c_str(), fontSize, nullptr,
                                             io.Fonts->GetGlyphRangesChineseSimplifiedCommon())) {
                spdlog::info("Loaded UI font: {} ({:.1f}px)", pathUtf8, fontSize);
                loaded = true;
                break;
            }
        }
    }
    if (!loaded) {
        spdlog::warn("Chinese system font not found, falling back to ImGui default font");
        io.Fonts->AddFontDefault();
    }
}

void ApplyGamePauseOnMainThread()
{
    const bool wantPause = g_panelOpen.load(std::memory_order_acquire);
    if (wantPause == g_gamePausedByMod)
        return;

    auto* fw = CCryAction::GetInstance();
    if (!fw)
        return;

    using PauseGameFn = void(__fastcall*)(Offsets::IGameFramework*, bool, uint16_t, bool);
    auto** vtbl = *reinterpret_cast<void***>(fw);
    auto pauseGame = reinterpret_cast<PauseGameFn>(vtbl[13]);
    if (!pauseGame)
        return;

    pauseGame(fw, wantPause, kPauseSourceSlot, false);
    g_gamePausedByMod = wantPause;
    spdlog::info("Game pause state synced: paused={} (source={})", wantPause, kPauseSourceSlot);
}

void SyncGameInputLock()
{
    if (auto* kcse = KCSE::GetTaskInterface()) {
        kcse->AddTask([]() {
            const bool openNow = g_panelOpen.load(std::memory_order_acquire);
            ApplyGamePauseOnMainThread();
            auto* env = SSystemGlobalEnvironment::GetInstance();
            if (env && env->pInput && openNow != g_inputLockedByMod) {
                env->pInput->EnableEventPosting(!openNow);
                env->pInput->ClearKeyState();
                env->pInput->ClearAnalogKeyState();
                g_inputLockedByMod = openNow;
            }
        });
    }
}

bool IsImGuiQueuedMessage(UINT msg)
{
    switch (msg) {
    case WM_MOUSEMOVE:
    case WM_NCMOUSEMOVE:
    case WM_MOUSELEAVE:
    case WM_NCMOUSELEAVE:
    case WM_LBUTTONDOWN:
    case WM_LBUTTONDBLCLK:
    case WM_LBUTTONUP:
    case WM_RBUTTONDOWN:
    case WM_RBUTTONDBLCLK:
    case WM_RBUTTONUP:
    case WM_MBUTTONDOWN:
    case WM_MBUTTONDBLCLK:
    case WM_MBUTTONUP:
    case WM_XBUTTONDOWN:
    case WM_XBUTTONDBLCLK:
    case WM_XBUTTONUP:
    case WM_MOUSEWHEEL:
    case WM_MOUSEHWHEEL:
    case WM_KEYDOWN:
    case WM_KEYUP:
    case WM_SYSKEYDOWN:
    case WM_SYSKEYUP:
    case WM_CHAR:
    case WM_SETFOCUS:
    case WM_KILLFOCUS:
    case WM_INPUTLANGCHANGE:
        return true;
    default:
        return false;
    }
}

void EnqueueWinMsg(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    const bool ctrl = (::GetKeyState(VK_CONTROL) & 0x8000) != 0;
    const bool shift = (::GetKeyState(VK_SHIFT) & 0x8000) != 0;
    const bool alt = (::GetKeyState(VK_MENU) & 0x8000) != 0;
    const bool super = ((::GetKeyState(VK_LWIN) | ::GetKeyState(VK_RWIN)) & 0x8000) != 0;

    std::lock_guard lock(g_winMsgMutex);
    if (g_winMsgQueue.size() < kMaxQueuedWinMsgs) {
        g_winMsgQueue.push_back({hwnd, msg, wParam, lParam, ctrl, shift, alt, super});
    }
}

void EnqueueKillFocusAndClearQueue()
{
    std::lock_guard lock(g_winMsgMutex);
    g_winMsgQueue.clear();
    if (HWND hwnd = g_hwnd.load(std::memory_order_acquire)) {
        g_winMsgQueue.push_back({hwnd, WM_KILLFOCUS, 0, 0, false, false, false, false});
    }
}

void DrainQueuedWinMsgsToImGui()
{
    std::vector<QueuedWinMsg> queuedMsgs;
    {
        std::lock_guard msgLock(g_winMsgMutex);
        queuedMsgs.swap(g_winMsgQueue);
    }

    ImGuiIO& io = ImGui::GetIO();
    for (const auto& m : queuedMsgs) {
        if (m.msg == WM_KEYDOWN || m.msg == WM_KEYUP ||
            m.msg == WM_SYSKEYDOWN || m.msg == WM_SYSKEYUP) {
            if (m.wParam < 256) {
                const bool isKeyDown = (m.msg == WM_KEYDOWN || m.msg == WM_SYSKEYDOWN);
                io.AddKeyEvent(ImGuiMod_Ctrl, m.ctrl);
                io.AddKeyEvent(ImGuiMod_Shift, m.shift);
                io.AddKeyEvent(ImGuiMod_Alt, m.alt);
                io.AddKeyEvent(ImGuiMod_Super, m.super);

                const ImGuiKey key = ImGui_ImplWin32_KeyEventToImGuiKey(m.wParam, m.lParam);
                const int vk = static_cast<int>(m.wParam);
                const int scancode = static_cast<int>(LOBYTE(HIWORD(m.lParam)));
                if (key == ImGuiKey_PrintScreen && !isKeyDown) {
                    io.AddKeyEvent(key, true);
                    io.SetKeyEventNativeData(key, vk, scancode);
                }
                if (key != ImGuiKey_None) {
                    io.AddKeyEvent(key, isKeyDown);
                    io.SetKeyEventNativeData(key, vk, scancode);
                }
                const bool isExt = (HIWORD(m.lParam) & KF_EXTENDED) != 0;
                if (vk == VK_SHIFT) {
                    const bool right = (MapVirtualKeyW(static_cast<UINT>(scancode), MAPVK_VSC_TO_VK_EX) == VK_RSHIFT);
                    io.AddKeyEvent(right ? ImGuiKey_RightShift : ImGuiKey_LeftShift, isKeyDown);
                } else if (vk == VK_CONTROL) {
                    io.AddKeyEvent(isExt ? ImGuiKey_RightCtrl : ImGuiKey_LeftCtrl, isKeyDown);
                } else if (vk == VK_MENU) {
                    io.AddKeyEvent(isExt ? ImGuiKey_RightAlt : ImGuiKey_LeftAlt, isKeyDown);
                }
            }
            continue;
        }
        if (m.msg >= WM_MOUSEFIRST && m.msg <= WM_MOUSELAST) {
            io.AddKeyEvent(ImGuiMod_Ctrl, m.ctrl);
            io.AddKeyEvent(ImGuiMod_Shift, m.shift);
            io.AddKeyEvent(ImGuiMod_Alt, m.alt);
            io.AddKeyEvent(ImGuiMod_Super, m.super);
        }
        ImGui_ImplWin32_WndProcHandler(m.hwnd, m.msg, m.wParam, m.lParam);
    }
}

void PostSyncIme(HWND hwnd)
{
    if (hwnd && g_msgSyncIme != 0) {
        PostMessageW(hwnd, g_msgSyncIme, 0, 0);
    }
}

void CancelImeCompositionOnWindowThread(HWND hwnd)
{
    if (HIMC himc = ImmGetContext(hwnd)) {
        ImmNotifyIME(himc, NI_COMPOSITIONSTR, CPS_CANCEL, 0);
        ImmReleaseContext(hwnd, himc);
    }
}

void ApplyImeStateOnWindowThread(HWND hwnd)
{
    if (!hwnd)
        return;

    const bool panelOpen = g_panelOpen.load(std::memory_order_acquire);
    const bool wantText = panelOpen && g_imeWantVisible.load(std::memory_order_acquire);

    if (panelOpen && !g_imeSessionActive) {
        HIMC orig = ImmGetContext(hwnd);
        g_gameHadImeContext = (orig != nullptr);
        if (orig) {
            ImmNotifyIME(orig, NI_COMPOSITIONSTR, CPS_CANCEL, 0);
            ImmReleaseContext(hwnd, orig);
        }
        g_imeSessionActive = true;
        g_imeCurrentlyEnabled = g_gameHadImeContext;
    }

    if (!panelOpen) {
        if (g_imeSessionActive) {
            CancelImeCompositionOnWindowThread(hwnd);
            ImmAssociateContextEx(hwnd, nullptr, g_gameHadImeContext ? IACE_DEFAULT : 0);
            g_imeCurrentlyEnabled = g_gameHadImeContext;
            g_imeSessionActive = false;
        }
        return;
    }

    if (wantText) {
        if (!g_imeCurrentlyEnabled) {
            ImmAssociateContextEx(hwnd, nullptr, IACE_DEFAULT);
            g_imeCurrentlyEnabled = true;
        }
        if (HIMC himc = ImmGetContext(hwnd)) {
            const LONG x = static_cast<LONG>(g_imePosX.load(std::memory_order_acquire));
            const LONG y = static_cast<LONG>(g_imePosY.load(std::memory_order_acquire));
            const LONG lh = static_cast<LONG>(g_imeLineHeight.load(std::memory_order_acquire));

            COMPOSITIONFORM cf{};
            cf.dwStyle = CFS_FORCE_POSITION;
            cf.ptCurrentPos.x = x;
            cf.ptCurrentPos.y = y;
            ImmSetCompositionWindow(himc, &cf);

            CANDIDATEFORM cand{};
            cand.dwIndex = 0;
            cand.dwStyle = CFS_EXCLUDE;
            cand.ptCurrentPos.x = x;
            cand.ptCurrentPos.y = y;
            cand.rcArea = { x, y, x + 1, y + (lh > 0 ? lh : 20) };
            ImmSetCandidateWindow(himc, &cand);

            ImmReleaseContext(hwnd, himc);
        }
    } else {
        if (g_imeCurrentlyEnabled) {
            CancelImeCompositionOnWindowThread(hwnd);
            ImmAssociateContextEx(hwnd, nullptr, 0);
            g_imeCurrentlyEnabled = false;
        }
    }
}

bool IsImeMessage(UINT msg)
{
    switch (msg) {
        case WM_IME_SETCONTEXT:
        case WM_IME_NOTIFY:
        case WM_IME_CONTROL:
        case WM_IME_COMPOSITIONFULL:
        case WM_IME_SELECT:
        case WM_IME_CHAR:
        case WM_IME_REQUEST:
        case WM_IME_KEYDOWN:
        case WM_IME_KEYUP:
        case WM_IME_STARTCOMPOSITION:
        case WM_IME_ENDCOMPOSITION:
        case WM_IME_COMPOSITION:
        case WM_INPUTLANGCHANGEREQUEST:
        case WM_INPUTLANGCHANGE:
            return true;
        default:
            return false;
    }
}

void OpenPanelInternal(bool fromBenchPrompt)
{
    if (fromBenchPrompt) {
        g_openedFromBenchPrompt.store(true, std::memory_order_release);
    } else if (!Hooks::IsAtAlchemyBench()) {
        spdlog::info("OpenPanel ignored: not at alchemy bench");
        return;
    }

    bool expected = false;
    if (g_panelOpen.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
        if (!fromBenchPrompt) {
            g_openedFromBenchPrompt.store(false, std::memory_order_release);
        }
        spdlog::info(fromBenchPrompt ? "Panel opened from alchemy bench prompt" : "Panel opened");
        if (g_origClipCursor) {
            g_origClipCursor(nullptr);
        }
        g_imeWantVisible.store(false, std::memory_order_release);
        PostSyncIme(g_hwnd.load(std::memory_order_acquire));
        RecipeService::RequestRefresh();
        SyncGameInputLock();
    }
}

void TogglePanel()
{
    if (IsPanelOpen()) {
        ClosePanel();
    } else {
        OpenPanelInternal(false);
    }
}

BOOL WINAPI HookedClipCursor(const RECT* lpRect)
{
    if (g_panelOpen.load(std::memory_order_acquire)) {
        return TRUE;
    }
    return g_origClipCursor(lpRect);
}

BOOL WINAPI HookedSetCursorPos(int X, int Y)
{
    if (g_panelOpen.load(std::memory_order_acquire)) {
        return TRUE;
    }
    return g_origSetCursorPos(X, Y);
}

bool ShouldDeferToggleToTextInput(uint32_t vk)
{
    if (!g_panelOpen.load(std::memory_order_acquire) ||
        !g_wantTextInput.load(std::memory_order_acquire)) {
        return false;
    }
    if ((vk >= VK_F1 && vk <= VK_F24) || vk == VK_INSERT) {
        return false;
    }
    return true;
}

bool TryTriggerToggle(const char* source)
{
    const bool openNow = g_panelOpen.load(std::memory_order_acquire);
    const bool atBench = Hooks::IsAtAlchemyBench();
    if (!openNow && !atBench) {
        return false;
    }

    const uint64_t now = GetTickCount64();
    uint64_t prev = g_lastToggleTickMs.load(std::memory_order_acquire);
    if (now >= prev && (now - prev) < 180) {
        return false;
    }
    if (!g_lastToggleTickMs.compare_exchange_strong(prev, now, std::memory_order_acq_rel)) {
        return false;
    }

    spdlog::info("Toggle hotkey ({}) via {}: panelOpen={}, atBench={}",
                 GetConfigSnapshot().toggleKeyName, source, openNow, atBench);
    TogglePanel();
    return true;
}

LRESULT CALLBACK HookedWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    if (g_msgSyncIme != 0 && msg == g_msgSyncIme) {
        ApplyImeStateOnWindowThread(hwnd);
        return 0;
    }

    if (msg == WM_KILLFOCUS) {
        g_swallowKeyUpVk = 0;
    }

    const uint32_t toggleVk = GetToggleVirtualKey();
    const bool panelOpen = g_panelOpen.load(std::memory_order_acquire);

    if (!panelOpen && g_imeSessionActive) {
        ApplyImeStateOnWindowThread(hwnd);
    }

    if ((msg == WM_KEYUP || msg == WM_SYSKEYUP) &&
        g_swallowKeyUpVk != 0 && wParam == g_swallowKeyUpVk) {
        g_swallowKeyUpVk = 0;
        return 0;
    }

    if (msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN) {
        const bool isRepeat = (lParam & (1LL << 30)) != 0;
        const bool altDown = (lParam & (1LL << 29)) != 0;
        if (!altDown && wParam == toggleVk && !ShouldDeferToggleToTextInput(toggleVk)) {
            if (!isRepeat) {
                if (TryTriggerToggle("WndProc")) {
                    g_swallowKeyUpVk = toggleVk;
                    return 0;
                }
            } else if (g_swallowKeyUpVk == toggleVk) {
                return 0;
            }
        }
        if (!altDown && wParam == VK_ESCAPE && panelOpen) {
            if (!isRepeat) {
                ClosePanel();
                g_swallowKeyUpVk = VK_ESCAPE;
            }
            return 0;
        }
    }

    if (panelOpen) {
        if (!g_imeSessionActive) {
            ApplyImeStateOnWindowThread(hwnd);
        }

        if (msg == WM_SETCURSOR && LOWORD(lParam) == HTCLIENT && GetForegroundWindow() == hwnd) {
            // Hide OS cursor in client area; ImGui renders software cursor (io.MouseDrawCursor = true).
            ::SetCursor(nullptr);
            return TRUE;
        }

        if (IsImGuiQueuedMessage(msg)) {
            EnqueueWinMsg(hwnd, msg, wParam, lParam);
        }

        if (IsImeMessage(msg) || msg == WM_SYSKEYDOWN || msg == WM_SYSKEYUP || msg == WM_SYSCHAR) {
            return DefWindowProcW(hwnd, msg, wParam, lParam);
        }

        const bool isMouse = (msg >= WM_MOUSEFIRST && msg <= WM_MOUSELAST) || msg == WM_INPUT;
        const bool isKey = (msg >= WM_KEYFIRST && msg <= WM_KEYLAST) || msg == WM_CHAR;
        if (isMouse || isKey) {
            return 0;
        }
    }

    WNDPROC orig = g_origWndProc.load(std::memory_order_acquire);
    return orig ? CallWindowProcW(orig, hwnd, msg, wParam, lParam)
                : DefWindowProcW(hwnd, msg, wParam, lParam);
}

void EnsureWindowAndDeviceCaptured(IDXGISwapChain3* swapChain)
{
    if (g_windowCaptured.load(std::memory_order_acquire))
        return;

    std::lock_guard lock(g_dxMutex);
    if (g_windowCaptured.load(std::memory_order_acquire))
        return;

    DXGI_SWAP_CHAIN_DESC desc{};
    if (FAILED(swapChain->GetDesc(&desc)) || !desc.OutputWindow || desc.BufferCount < 1)
        return;

    if (!g_capturedSwapChain.load(std::memory_order_acquire)) {
        g_capturedSwapChain.store(swapChain, std::memory_order_release);
        spdlog::info("Captured IDXGISwapChain3={}", static_cast<void*>(swapChain));
    }

    if (!g_device.load(std::memory_order_acquire)) {
        ID3D12Device* dev = nullptr;
        if (SUCCEEDED(swapChain->GetDevice(IID_PPV_ARGS(&dev))) && dev) {
            g_device.store(dev, std::memory_order_release);
            spdlog::info("Captured ID3D12Device={}", static_cast<void*>(dev));
        }
    }

    if (!g_hwnd.load(std::memory_order_acquire)) {
        g_hwnd.store(desc.OutputWindow, std::memory_order_release);
        spdlog::info("Captured game HWND={}", static_cast<void*>(desc.OutputWindow));
    }

    HWND hwnd = g_hwnd.load(std::memory_order_acquire);
    if (hwnd && g_origWndProc.load(std::memory_order_acquire) == nullptr) {
        const LONG_PTR current = GetWindowLongPtrW(hwnd, GWLP_WNDPROC);
        if (current != 0 && current != reinterpret_cast<LONG_PTR>(&HookedWndProc)) {
            g_origWndProc.store(reinterpret_cast<WNDPROC>(current), std::memory_order_release);
            const LONG_PTR prev = SetWindowLongPtrW(hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&HookedWndProc));
            if (prev == 0) {
                g_origWndProc.store(nullptr, std::memory_order_release);
            } else {
                if (prev != reinterpret_cast<LONG_PTR>(&HookedWndProc)) {
                    g_origWndProc.store(reinterpret_cast<WNDPROC>(prev), std::memory_order_release);
                }
                spdlog::info("Installed HookedWndProc on HWND={}", static_cast<void*>(hwnd));
            }
        }
    }

    if (g_device.load(std::memory_order_acquire) &&
        g_hwnd.load(std::memory_order_acquire) &&
        g_origWndProc.load(std::memory_order_acquire) != nullptr) {
        g_windowCaptured.store(true, std::memory_order_release);
    }
}

void PollToggleHotkeyFallback()
{
    static bool s_wasDown = false;
    const uint32_t vk = GetToggleVirtualKey();
    HWND hwnd = g_hwnd.load(std::memory_order_acquire);
    if (vk == 0 || vk > 254 || !hwnd) {
        s_wasDown = false;
        return;
    }

    HWND fg = GetForegroundWindow();
    if (fg != hwnd && (!fg || GetAncestor(fg, GA_ROOT) != hwnd)) {
        s_wasDown = false;
        return;
    }

    const bool isDown = (GetAsyncKeyState(static_cast<int>(vk)) & 0x8000) != 0;
    if (isDown && !s_wasDown && !ShouldDeferToggleToTextInput(vk)) {
        TryTriggerToggle("AsyncKeyState");
    }
    s_wasDown = isDown;
}

bool InitImGuiDx12Backend(ID3D12Device* dev, UINT bufCount)
{
    static std::vector<UINT> s_freeSrvIndices = []() {
        std::vector<UINT> v(64);
        for (UINT i = 0; i < 64; ++i)
            v[i] = 63 - i;
        return v;
    }();
    static std::mutex s_srvAllocMutex;

    ImGui_ImplDX12_InitInfo initInfo{};
    initInfo.Device = dev;
    initInfo.CommandQueue = g_uploadQueue.load(std::memory_order_acquire);
    initInfo.NumFramesInFlight = static_cast<int>(bufCount);
    initInfo.RTVFormat = g_rtvFormat;
    initInfo.DSVFormat = DXGI_FORMAT_UNKNOWN;
    initInfo.SrvDescriptorHeap = g_srvHeap;
    initInfo.SrvDescriptorAllocFn = [](ImGui_ImplDX12_InitInfo* info,
                                       D3D12_CPU_DESCRIPTOR_HANDLE* outCpu,
                                       D3D12_GPU_DESCRIPTOR_HANDLE* outGpu) {
        std::lock_guard lock(s_srvAllocMutex);
        if (s_freeSrvIndices.empty()) {
            outCpu->ptr = 0;
            outGpu->ptr = 0;
            return;
        }
        const UINT idx = s_freeSrvIndices.back();
        s_freeSrvIndices.pop_back();
        const UINT inc = info->Device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        outCpu->ptr = info->SrvDescriptorHeap->GetCPUDescriptorHandleForHeapStart().ptr + static_cast<SIZE_T>(idx) * inc;
        outGpu->ptr = info->SrvDescriptorHeap->GetGPUDescriptorHandleForHeapStart().ptr + static_cast<UINT64>(idx) * inc;
    };
    initInfo.SrvDescriptorFreeFn = [](ImGui_ImplDX12_InitInfo* info,
                                      D3D12_CPU_DESCRIPTOR_HANDLE cpu,
                                      D3D12_GPU_DESCRIPTOR_HANDLE /*gpu*/) {
        std::lock_guard lock(s_srvAllocMutex);
        const SIZE_T base = info->SrvDescriptorHeap->GetCPUDescriptorHandleForHeapStart().ptr;
        const UINT inc = info->Device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        if (inc > 0 && cpu.ptr >= base) {
            const UINT idx = static_cast<UINT>((cpu.ptr - base) / inc);
            if (idx < 64)
                s_freeSrvIndices.push_back(idx);
        }
    };

    return ImGui_ImplDX12_Init(&initInfo);
}

bool EnsureImGuiInitialized(IDXGISwapChain3* swapChain)
{
    if (g_imguiInitialized && g_renderTargetsReady)
        return true;

    ID3D12Device* dev = g_device.load(std::memory_order_acquire);
    HWND hwnd = g_hwnd.load(std::memory_order_acquire);
    ID3D12CommandQueue* drawQueue = GetActiveDrawQueue();
    if (!dev || !hwnd || !drawQueue)
        return false;

    if (!g_uploadQueue.load(std::memory_order_acquire)) {
        D3D12_COMMAND_QUEUE_DESC uqDesc{};
        uqDesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        uqDesc.Flags = D3D12_COMMAND_QUEUE_FLAG_NONE;
        ID3D12CommandQueue* uq = nullptr;
        const HRESULT hr = dev->CreateCommandQueue(&uqDesc, IID_PPV_ARGS(&uq));
        if (FAILED(hr) || !uq) {
            spdlog::error("CreateCommandQueue(g_uploadQueue) failed: hr=0x{:X}", static_cast<uint32_t>(hr));
            return false;
        }
        const uint32_t tag = 1;
        uq->SetPrivateData(kKcd2ModUploadQueueGuid, sizeof(tag), &tag);
        g_uploadQueue.store(uq, std::memory_order_release);
    }

    if (!g_srvHeap) {
        D3D12_DESCRIPTOR_HEAP_DESC srvDesc{};
        srvDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        srvDesc.NumDescriptors = 64;
        srvDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        const HRESULT hr = dev->CreateDescriptorHeap(&srvDesc, IID_PPV_ARGS(&g_srvHeap));
        if (FAILED(hr)) {
            spdlog::error("CreateDescriptorHeap(SRV) failed: hr=0x{:X}", static_cast<uint32_t>(hr));
            return false;
        }
    }

    if (!g_renderTargetsReady && !CreateRenderTargets(swapChain)) {
        spdlog::error("CreateRenderTargets failed");
        return false;
    }

    const UINT bufCount = static_cast<UINT>(g_renderTargets.size());

    if (!g_imguiContextCreated) {
        IMGUI_CHECKVERSION();
        ImGui::CreateContext();
        ApplyImGuiStyleAndFonts();

        if (!ImGui_ImplWin32_Init(hwnd)) {
            spdlog::error("ImGui_ImplWin32_Init failed");
            return false;
        }

        ImGui::GetPlatformIO().Platform_SetImeDataFn = [](ImGuiContext*, ImGuiViewport*, ImGuiPlatformImeData* data) {
            const bool want = data && data->WantVisible;
            g_imeWantVisible.store(want, std::memory_order_release);
            if (want) {
                g_imePosX.store(static_cast<int>(data->InputPos.x), std::memory_order_release);
                g_imePosY.store(static_cast<int>(data->InputPos.y), std::memory_order_release);
                g_imeLineHeight.store(static_cast<int>(data->InputLineHeight), std::memory_order_release);
            }
            PostSyncIme(g_hwnd.load(std::memory_order_acquire));
        };

        g_imguiContextCreated = true;
    }

    if (g_imguiInitialized && (g_rtvFormat != g_imguiRtvFormat || bufCount != g_imguiBufferCount)) {
        spdlog::info("SwapChain format/buffers changed (fmt {}->{}, bufs {}->{}): re-initializing ImGui DX12 backend",
                     static_cast<int>(g_imguiRtvFormat), static_cast<int>(g_rtvFormat),
                     g_imguiBufferCount, bufCount);
        ImGui_ImplDX12_Shutdown();
        g_imguiInitialized = false;
    }

    if (!g_imguiInitialized) {
        if (!InitImGuiDx12Backend(dev, bufCount)) {
            spdlog::error("ImGui_ImplDX12_Init failed");
            return false;
        }
        g_imguiRtvFormat = g_rtvFormat;
        g_imguiBufferCount = bufCount;
        g_imguiInitialized = true;
        spdlog::info("ImGui DX12 initialized: buffers={}, rtvFormat={}",
                     bufCount, static_cast<int>(g_rtvFormat));
    }

    return true;
}

void RenderFrame(IDXGISwapChain3* swapChain)
{
    EnsureWindowAndDeviceCaptured(swapChain);
    PollToggleHotkeyFallback();

    if (!g_panelOpen.load(std::memory_order_acquire))
        return;

    if (!Hooks::IsAtAlchemyBench() && !g_openedFromBenchPrompt.load(std::memory_order_acquire)) {
        ClosePanel();
        return;
    }

    std::lock_guard lock(g_dxMutex);
    if (!EnsureImGuiInitialized(swapChain))
        return;

    ID3D12CommandQueue* queue = GetActiveDrawQueue();
    if (!queue)
        return;

    DrainQueuedWinMsgsToImGui();

    ImGuiIO& io = ImGui::GetIO();
    io.MouseDrawCursor = true;

    ImGui_ImplDX12_NewFrame();
    ImGui_ImplWin32_NewFrame();
    ImGui::NewFrame();

    bool open = true;
    UI::DrawAlchemyPanel(&open);
    if (!open) {
        ClosePanel();
    }

    ImGui::Render();
    g_wantTextInput.store(open && io.WantTextInput, std::memory_order_release);

    const UINT backIdx = swapChain->GetCurrentBackBufferIndex();
    if (backIdx >= g_renderTargets.size() || !g_renderTargets[backIdx] || !g_allocators[backIdx])
        return;

    WaitForFenceValue(g_frameFenceValues[backIdx]);

    if (FAILED(g_allocators[backIdx]->Reset()))
        return;
    if (FAILED(g_cmdList->Reset(g_allocators[backIdx], nullptr)))
        return;

    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = g_renderTargets[backIdx];
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;

    g_cmdList->ResourceBarrier(1, &barrier);
    g_cmdList->OMSetRenderTargets(1, &g_rtvHandles[backIdx], FALSE, nullptr);
    g_cmdList->SetDescriptorHeaps(1, &g_srvHeap);

    ImGui_ImplDX12_RenderDrawData(ImGui::GetDrawData(), g_cmdList);

    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
    g_cmdList->ResourceBarrier(1, &barrier);

    if (FAILED(g_cmdList->Close()))
        return;

    ID3D12CommandList* cmdLists[] = { g_cmdList };
    g_origExecuteCommandLists(queue, 1, cmdLists);

    const uint64_t nextFv = g_nextFenceValue + 1;
    if (SUCCEEDED(queue->Signal(g_fence, nextFv))) {
        g_nextFenceValue = nextFv;
        g_frameFenceValues[backIdx] = nextFv;
    }
}

void OnResizeBuffers()
{
    std::lock_guard lock(g_dxMutex);
    ReleaseRenderTargets();
    if (g_imguiInitialized) {
        ImGui_ImplDX12_InvalidateDeviceObjects();
    }
}

void WINAPI HookedExecuteCommandLists(ID3D12CommandQueue* queue, UINT numLists, ID3D12CommandList* const* lists)
{
    if (queue && queue != g_uploadQueue.load(std::memory_order_acquire)) {
        ID3D12Device* dev = g_device.load(std::memory_order_acquire);
        if (dev) {
            const DWORD tid = GetCurrentThreadId();
            const DWORD presentTid = g_presentThreadId.load(std::memory_order_acquire);
            const bool isFastMatch =
                (tid == presentTid && queue == g_presentThreadQueue.load(std::memory_order_acquire)) ||
                (tid != presentTid && queue == g_lastDirectQueue.load(std::memory_order_acquire));

            if (!isFastMatch) {
                uint32_t modTag = 0;
                UINT tagSize = sizeof(modTag);
                const bool isModUploadQueue =
                    SUCCEEDED(queue->GetPrivateData(kKcd2ModUploadQueueGuid, &tagSize, &modTag)) &&
                    tagSize == sizeof(modTag);
                if (!isModUploadQueue) {
                    D3D12_COMMAND_QUEUE_DESC desc = queue->GetDesc();
                    if (desc.Type == D3D12_COMMAND_LIST_TYPE_DIRECT) {
                        ID3D12Device* qDev = nullptr;
                        bool match = false;
                        if (SUCCEEDED(queue->GetDevice(IID_PPV_ARGS(&qDev)))) {
                            match = (qDev == dev);
                            qDev->Release();
                        }
                        if (match) {
                            g_lastDirectQueue.store(queue, std::memory_order_release);
                            if (tid == presentTid) {
                                g_presentThreadQueue.store(queue, std::memory_order_release);
                            }
                        }
                    }
                }
            }
        }
    }
    g_origExecuteCommandLists(queue, numLists, lists);
}

bool IsOtherSwapChain(const IDXGISwapChain* swapChain)
{
    const IDXGISwapChain3* captured = g_capturedSwapChain.load(std::memory_order_acquire);
    return captured != nullptr && swapChain != captured;
}

bool EnsureCapturedSwapChain(IDXGISwapChain3* swapChain)
{
    IDXGISwapChain3* captured = g_capturedSwapChain.load(std::memory_order_acquire);
    if (captured == nullptr || swapChain == captured)
        return true;

    HWND hwnd = g_hwnd.load(std::memory_order_acquire);
    if (!hwnd)
        return false;

    DXGI_SWAP_CHAIN_DESC desc{};
    if (FAILED(swapChain->GetDesc(&desc)) || desc.OutputWindow != hwnd)
        return false;

    std::lock_guard lock(g_dxMutex);
    captured = g_capturedSwapChain.load(std::memory_order_acquire);
    if (swapChain == captured)
        return true;

    spdlog::info("SwapChain recreated for HWND={} ({} -> {}); resetting render targets",
                 static_cast<void*>(hwnd), static_cast<void*>(captured), static_cast<void*>(swapChain));

    ReleaseRenderTargets();

    ID3D12Device* oldDev = g_device.load(std::memory_order_acquire);
    ID3D12Device* newDev = nullptr;
    if (SUCCEEDED(swapChain->GetDevice(IID_PPV_ARGS(&newDev))) && newDev) {
        if (newDev != oldDev) {
            if (g_imguiInitialized) {
                ImGui_ImplDX12_Shutdown();
                ImGui_ImplWin32_Shutdown();
                ImGui::DestroyContext();
                g_imguiRtvFormat = DXGI_FORMAT_UNKNOWN;
                g_imguiBufferCount = 0;
                g_imguiInitialized = false;
            }
            if (g_srvHeap) {
                g_srvHeap->Release();
                g_srvHeap = nullptr;
            }
            if (ID3D12CommandQueue* uq = g_uploadQueue.exchange(nullptr, std::memory_order_acq_rel)) {
                uq->Release();
            }
            g_presentThreadQueue.store(nullptr, std::memory_order_release);
            g_lastDirectQueue.store(nullptr, std::memory_order_release);
            g_device.store(newDev, std::memory_order_release);
            if (oldDev) {
                oldDev->Release();
            }
        } else {
            newDev->Release();
            if (g_imguiInitialized) {
                ImGui_ImplDX12_InvalidateDeviceObjects();
            }
        }
    } else if (g_imguiInitialized) {
        ImGui_ImplDX12_InvalidateDeviceObjects();
    }

    g_capturedSwapChain.store(swapChain, std::memory_order_release);
    return true;
}

void HandlePresent(IDXGISwapChain3* swapChain, UINT flags)
{
    if (!EnsureCapturedSwapChain(swapChain))
        return;

    if (!t_inPresent && (flags & DXGI_PRESENT_TEST) == 0) {
        ScopedBoolGuard guard(t_inPresent);
        g_presentThreadId.store(GetCurrentThreadId(), std::memory_order_release);
        RenderFrame(swapChain);
    }
}

HRESULT WINAPI HookedPresent(IDXGISwapChain3* swapChain, UINT syncInterval, UINT flags)
{
    HandlePresent(swapChain, flags);
    return g_origPresent(swapChain, syncInterval, flags);
}

HRESULT WINAPI HookedPresent1(IDXGISwapChain3* swapChain, UINT syncInterval, UINT flags, const DXGI_PRESENT_PARAMETERS* params)
{
    HandlePresent(swapChain, flags);
    return g_origPresent1(swapChain, syncInterval, flags, params);
}

HRESULT WINAPI HookedResizeBuffers(IDXGISwapChain* swapChain, UINT bufferCount, UINT w, UINT h, DXGI_FORMAT fmt, UINT flags)
{
    if (!IsOtherSwapChain(swapChain)) {
        OnResizeBuffers();
    }
    return g_origResizeBuffers(swapChain, bufferCount, w, h, fmt, flags);
}

HRESULT WINAPI HookedResizeBuffers1(IDXGISwapChain3* swapChain, UINT bufferCount, UINT w, UINT h, DXGI_FORMAT fmt, UINT flags,
                                    const UINT* nodeMask, IUnknown* const* presentQueue)
{
    if (!IsOtherSwapChain(swapChain)) {
        OnResizeBuffers();
    }
    return g_origResizeBuffers1(swapChain, bufferCount, w, h, fmt, flags, nodeMask, presentQueue);
}

} // namespace

bool InstallOverlayHooks()
{
    if (g_hooksInstalled.load(std::memory_order_acquire))
        return true;

    spdlog::info("InstallOverlayHooks starting...");

    ID3D12Device* dev = nullptr;
    HRESULT hr = D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev));
    if (FAILED(hr)) {
        spdlog::error("Dummy D3D12CreateDevice failed: hr=0x{:X}", static_cast<uint32_t>(hr));
        return false;
    }

    IDXGIFactory4* factory = nullptr;
    hr = CreateDXGIFactory1(IID_PPV_ARGS(&factory));
    if (FAILED(hr)) {
        spdlog::error("Dummy CreateDXGIFactory1 failed: hr=0x{:X}", static_cast<uint32_t>(hr));
        dev->Release();
        return false;
    }

    D3D12_COMMAND_QUEUE_DESC qDesc{};
    qDesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    ID3D12CommandQueue* queue = nullptr;
    hr = dev->CreateCommandQueue(&qDesc, IID_PPV_ARGS(&queue));
    if (FAILED(hr)) {
        spdlog::error("Dummy CreateCommandQueue failed: hr=0x{:X}", static_cast<uint32_t>(hr));
        factory->Release();
        dev->Release();
        return false;
    }

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"KCD2QuickAlchemy_DummyDX12";
    RegisterClassExW(&wc);

    HWND dummyWnd = CreateWindowExW(0, wc.lpszClassName, L"", WS_OVERLAPPEDWINDOW,
                                    0, 0, 100, 100, nullptr, nullptr, wc.hInstance, nullptr);

    DXGI_SWAP_CHAIN_DESC1 scDesc{};
    scDesc.Width = 100;
    scDesc.Height = 100;
    scDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    scDesc.SampleDesc.Count = 1;
    scDesc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    scDesc.BufferCount = 2;
    scDesc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;

    IDXGISwapChain1* sc1 = nullptr;
    IDXGISwapChain3* sc3 = nullptr;
    hr = factory->CreateSwapChainForHwnd(queue, dummyWnd, &scDesc, nullptr, nullptr, &sc1);
    if (SUCCEEDED(hr) && SUCCEEDED(sc1->QueryInterface(IID_PPV_ARGS(&sc3)))) {
        void** scVtable = *reinterpret_cast<void***>(sc3);
        void** qVtable = *reinterpret_cast<void***>(queue);

        void* presentAddr = scVtable[8];
        void* resizeAddr = scVtable[13];
        void* present1Addr = scVtable[22];
        void* resize1Addr = scVtable[39];
        void* execListsAddr = qVtable[10];

        const MH_STATUS s0 = MH_CreateHook(presentAddr, reinterpret_cast<void*>(&HookedPresent), reinterpret_cast<void**>(&g_origPresent));
        const MH_STATUS s1 = MH_CreateHook(present1Addr, reinterpret_cast<void*>(&HookedPresent1), reinterpret_cast<void**>(&g_origPresent1));
        const MH_STATUS s2 = MH_CreateHook(resizeAddr, reinterpret_cast<void*>(&HookedResizeBuffers), reinterpret_cast<void**>(&g_origResizeBuffers));
        const MH_STATUS s3 = MH_CreateHook(resize1Addr, reinterpret_cast<void*>(&HookedResizeBuffers1), reinterpret_cast<void**>(&g_origResizeBuffers1));
        const MH_STATUS s4 = MH_CreateHook(execListsAddr, reinterpret_cast<void*>(&HookedExecuteCommandLists), reinterpret_cast<void**>(&g_origExecuteCommandLists));
        const MH_STATUS s5 = MH_CreateHookApi(L"user32.dll", "ClipCursor", reinterpret_cast<void*>(&HookedClipCursor), reinterpret_cast<void**>(&g_origClipCursor));
        const MH_STATUS s6 = MH_CreateHookApi(L"user32.dll", "SetCursorPos", reinterpret_cast<void*>(&HookedSetCursorPos), reinterpret_cast<void**>(&g_origSetCursorPos));
        const MH_STATUS en = MH_EnableHook(MH_ALL_HOOKS);

        spdlog::info("Overlay hooks created: Present={}, Present1={}, Resize={}, Resize1={}, ExecLists={}, ClipCursor={}, SetCursorPos={}, EnableAll={}",
                     static_cast<int>(s0), static_cast<int>(s1), static_cast<int>(s2),
                     static_cast<int>(s3), static_cast<int>(s4), static_cast<int>(s5),
                     static_cast<int>(s6), static_cast<int>(en));

        if (en == MH_OK && (s0 == MH_OK || s1 == MH_OK) && s4 == MH_OK) {
            g_hooksInstalled.store(true, std::memory_order_release);
        }
    } else {
        spdlog::error("Dummy CreateSwapChainForHwnd / QI(IDXGISwapChain3) failed: hr=0x{:X}", static_cast<uint32_t>(hr));
    }

    if (sc3) sc3->Release();
    if (sc1) sc1->Release();
    if (dummyWnd) DestroyWindow(dummyWnd);
    UnregisterClassW(wc.lpszClassName, wc.hInstance);
    queue->Release();
    factory->Release();
    dev->Release();

    return g_hooksInstalled.load(std::memory_order_acquire);
}

bool IsPanelOpen()
{
    return g_panelOpen.load(std::memory_order_acquire);
}

void OpenPanelFromBenchPrompt()
{
    OpenPanelInternal(true);
}

void ClosePanel()
{
    g_openedFromBenchPrompt.store(false, std::memory_order_release);
    g_wantTextInput.store(false, std::memory_order_release);
    bool expected = true;
    if (g_panelOpen.compare_exchange_strong(expected, false, std::memory_order_acq_rel)) {
        spdlog::info("Panel closed");
        g_imeWantVisible.store(false, std::memory_order_release);
        EnqueueKillFocusAndClearQueue();
        PostSyncIme(g_hwnd.load(std::memory_order_acquire));
        SyncGameInputLock();
    }
}

} // namespace QuickAlchemy::Overlay
