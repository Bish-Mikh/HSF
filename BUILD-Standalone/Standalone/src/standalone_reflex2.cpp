#include "standalone_reflex2.h"

#include <windows.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <wrl/client.h>

#include <sl.h>
#include <sl_consts.h>
#include <sl_core_api.h>

#include <atomic>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <mutex>
#include <string>
#include <unordered_map>

#include "hsf_log.h"
#include "ngx_input.h"
#include "sl_game.h"
#include "reflex2/flow_camera.h"
#include "reflex2/hud_capture.h"
#include "reflex2/reflex2.h"

namespace hsf::standalone_r2 {
namespace {
std::atomic<LogFn> g_log{nullptr};

void WriteLog(const char* line) {
    if (const auto fn = g_log.load(std::memory_order_acquire)) fn(line);
}

void WriteLogf(const char* fmt, ...) {
    char buf[1024];
    va_list args;
    va_start(args, fmt);
    std::vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);
    WriteLog(buf);
}
}  // namespace
}  // namespace hsf::standalone_r2

// ----------------------------------------------------------------------------------------------------
// Minimal bridges for shared BUILD-HSF/src/reflex2 sources in Standalone mode (no ReShade)
// ----------------------------------------------------------------------------------------------------

namespace hsf::hsflog {
void Write(const char* /*part*/, const char* text) {
    hsf::standalone_r2::WriteLog(text);
}
}  // namespace hsf::hsflog

namespace hsf::reflex2::hud {
void RegisterEvents() {}
void AtPresent(bool /*wanted*/) {}
void Stop() {}
}  // namespace hsf::reflex2::hud

namespace hsf::reflex2::flowcam {
bool Learning() { return false; }
bool Extrapolating() { return false; }
void Stop() {}
}  // namespace hsf::reflex2::flowcam

// ----------------------------------------------------------------------------------------------------
// Passive Streamline tag & constants watcher (zero overlap with fractional_fg.cpp's DLSS-G/Reflex hooks)
// ----------------------------------------------------------------------------------------------------

namespace hsf::slgame {
namespace {
std::atomic<const GameWatch*> g_watch{nullptr};
std::mutex g_sl_mutex;
hsf::hookpatch::HookSet g_sl_hooks;
HMODULE g_sl_module = nullptr;

using SetTagFn = sl::Result (*)(const sl::ViewportHandle&, const sl::ResourceTag*, uint32_t, sl::CommandBuffer*);
using SetTagForFrameFn = sl::Result (*)(const sl::FrameToken&, const sl::ViewportHandle&, const sl::ResourceTag*, uint32_t, sl::CommandBuffer*);
using SetConstantsFn = sl::Result (*)(const sl::Constants&, const sl::FrameToken&, const sl::ViewportHandle&);

SetTagFn g_real_set_tag = nullptr;
SetTagForFrameFn g_real_tag_for_frame = nullptr;
SetConstantsFn g_real_constants = nullptr;
using EvaluateFeatureFn = sl::Result (*)(sl::Feature, const sl::FrameToken&, const sl::BaseStructure**, uint32_t, sl::CommandBuffer*);
EvaluateFeatureFn g_real_evaluate = nullptr;
std::atomic<uint64_t> g_set_tag_calls{0}, g_eval_calls{0}, g_eval_tag_forwards{0};
std::atomic<uint32_t> g_last_constants_token{0};
std::atomic<bool> g_have_constants_token{false};

uint32_t SafeToken(const sl::FrameToken* token) {
    if (!token) return 0;
    __try {
        return static_cast<uint32_t>(*token);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

uint32_t SafeViewport(const sl::ViewportHandle* vp) {
    if (!vp) return 0;
    __try {
        return static_cast<uint32_t>(*vp);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

bool SafeCopyBytes(void* dst, const void* src, size_t n) {
    if (!src || !n) return false;
    __try {
        std::memcpy(dst, src, n);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

sl::Result HookSetTag(const sl::ViewportHandle& viewport, const sl::ResourceTag* tags, uint32_t count, sl::CommandBuffer* cmd) {
    if (const GameWatch* const w = g_watch.load(std::memory_order_acquire); w && w->tags) {
        const bool has_token = g_have_constants_token.load(std::memory_order_acquire);
        const uint32_t token = has_token ? g_last_constants_token.load(std::memory_order_acquire) : 0;
        w->tags(tags, count, cmd, has_token, token);
    }
    return g_real_set_tag(viewport, tags, count, cmd);
}
sl::Result HookTagForFrame(const sl::FrameToken& frame, const sl::ViewportHandle& viewport, const sl::ResourceTag* tags, uint32_t count, sl::CommandBuffer* cmd) {
    if (const GameWatch* const w = g_watch.load(std::memory_order_acquire); w && w->tags)
        w->tags(tags, count, cmd, true, SafeToken(&frame));
    return g_real_tag_for_frame(frame, viewport, tags, count, cmd);
}

sl::Result HookConstants(const sl::Constants& values, const sl::FrameToken& frame, const sl::ViewportHandle& viewport) {
    const uint32_t token = SafeToken(&frame);
    g_last_constants_token.store(token, std::memory_order_release);
    g_have_constants_token.store(true, std::memory_order_release);
    if (const GameWatch* const w = g_watch.load(std::memory_order_acquire); w && w->constants)
        w->constants(&values, token, SafeViewport(&viewport));
    return g_real_constants(values, frame, viewport);
}

sl::Result HookEvaluateFeature(sl::Feature feature, const sl::FrameToken& frame, const sl::BaseStructure** inputs, uint32_t count, sl::CommandBuffer* cmd) {
    const uint64_t n = g_eval_calls.fetch_add(1, std::memory_order_relaxed);
    const GameWatch* const w = g_watch.load(std::memory_order_acquire);
    if (w && w->tags && inputs && count > 0 && count <= 64) {
        const uint32_t token = SafeToken(&frame);
        for (uint32_t i = 0; i < count; ++i) {
            const sl::BaseStructure* item = nullptr;
            if (!SafeCopyBytes(&item, &inputs[i], sizeof(item)) || !item) continue;
            uint32_t d1 = 0;
            if (!SafeCopyBytes(&d1, reinterpret_cast<const uint8_t*>(item) + 8, 4)) continue;
            if (d1 == 0x4c6a5aad) {
                const uint64_t f = g_eval_tag_forwards.fetch_add(1, std::memory_order_relaxed);
                if (f == 0) hsf::standalone_r2::WriteLogf("Reflex 2 Standalone: forwarding ResourceTag from slEvaluateFeature (feature=%u, token=%u, cmd=%d)", static_cast<unsigned>(feature), token, cmd ? 1 : 0);
                w->tags(item, 1, cmd, true, token);
            }
        }
    }
    if (n == 0) hsf::standalone_r2::WriteLogf("Reflex 2 Standalone: first slEvaluateFeature call (feature=%u, inputs=%u, cmd=%d)", static_cast<unsigned>(feature), count, cmd ? 1 : 0);
    return g_real_evaluate(feature, frame, inputs, count, cmd);
}

void PollSlInterposer() {
    const HMODULE mod = GetModuleHandleW(L"sl.interposer.dll");
    if (!mod || mod == g_sl_module) return;
    std::lock_guard<std::mutex> lock(g_sl_mutex);
    if (mod == g_sl_module) return;
    g_sl_module = mod;

    int hooked = 0;
    if (auto* p = GetProcAddress(mod, "slSetTag")) {
        if (g_sl_hooks.Add("slSetTag", reinterpret_cast<void*>(p), reinterpret_cast<void*>(&HookSetTag),
                           reinterpret_cast<void**>(&g_real_set_tag), hsf::standalone_r2::WriteLog))
            ++hooked;
    }
    if (auto* p = GetProcAddress(mod, "slSetTagForFrame")) {
        if (g_sl_hooks.Add("slSetTagForFrame", reinterpret_cast<void*>(p), reinterpret_cast<void*>(&HookTagForFrame),
                           reinterpret_cast<void**>(&g_real_tag_for_frame), hsf::standalone_r2::WriteLog))
            ++hooked;
    }
    if (auto* p = GetProcAddress(mod, "slSetConstants")) {
        if (g_sl_hooks.Add("slSetConstants", reinterpret_cast<void*>(p), reinterpret_cast<void*>(&HookConstants),
                           reinterpret_cast<void**>(&g_real_constants), hsf::standalone_r2::WriteLog))
            ++hooked;
    }
    if (auto* p = GetProcAddress(mod, "slEvaluateFeature")) {
        if (g_sl_hooks.Add("slEvaluateFeature", reinterpret_cast<void*>(p), reinterpret_cast<void*>(&HookEvaluateFeature),
                           reinterpret_cast<void**>(&g_real_evaluate), hsf::standalone_r2::WriteLog))
            ++hooked;
    }
    hsf::standalone_r2::WriteLogf("Reflex 2 Standalone: passive Streamline hooks installed (%d/4 exports on sl.interposer.dll)", hooked);
}
}  // namespace

void SetGameWatch(const GameWatch* watch) {
    g_watch.store(watch, std::memory_order_release);
}
}  // namespace hsf::slgame

// ----------------------------------------------------------------------------------------------------
// Real DXGI Factory & SwapChain hooks (captures real + DLSS-G generated presents without ReShade)
// ----------------------------------------------------------------------------------------------------

namespace hsf::standalone_r2 {
namespace {

using Microsoft::WRL::ComPtr;

constexpr size_t kFactorySlotCreateSwapChain = 10;
constexpr size_t kFactorySlotCreateSwapChainForHwnd = 15;
constexpr size_t kFactorySlotCreateSwapChainForCoreWindow = 16;

constexpr size_t kSwapChainSlotPresent = 8;
constexpr size_t kSwapChainSlotResizeBuffers = 13;
constexpr size_t kSwapChainSlotPresent1 = 22;
constexpr size_t kSwapChainSlotResizeBuffers1 = 39;

using CreateSwapChainFn = HRESULT(STDMETHODCALLTYPE*)(IDXGIFactory*, IUnknown*, DXGI_SWAP_CHAIN_DESC*, IDXGISwapChain**);
using CreateSwapChainForHwndFn = HRESULT(STDMETHODCALLTYPE*)(IDXGIFactory2*, IUnknown*, HWND, const DXGI_SWAP_CHAIN_DESC1*,
                                                             const DXGI_SWAP_CHAIN_FULLSCREEN_DESC*, IDXGIOutput*, IDXGISwapChain1**);
using CreateSwapChainForCoreWindowFn = HRESULT(STDMETHODCALLTYPE*)(IDXGIFactory2*, IUnknown*, IUnknown*, const DXGI_SWAP_CHAIN_DESC1*,
                                                                   IDXGIOutput*, IDXGISwapChain1**);
using PresentFn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT);
using Present1Fn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain1*, UINT, UINT, const DXGI_PRESENT_PARAMETERS*);
using ResizeBuffersFn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT, UINT, DXGI_FORMAT, UINT);
using ResizeBuffers1Fn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain3*, UINT, UINT, UINT, DXGI_FORMAT, UINT, const UINT*, IUnknown* const*);

CreateSwapChainFn g_orig_create_sc = nullptr;
CreateSwapChainForHwndFn g_orig_create_sc_hwnd = nullptr;
CreateSwapChainForCoreWindowFn g_orig_create_sc_core = nullptr;
PresentFn g_orig_present = nullptr;
Present1Fn g_orig_present1 = nullptr;
ResizeBuffersFn g_orig_resize = nullptr;
ResizeBuffers1Fn g_orig_resize1 = nullptr;

hsf::hookpatch::HookSet g_dxgi_hooks;
std::atomic<bool> g_dxgi_hooked{false};
std::atomic<bool> g_r2_enabled{true};

std::mutex g_queue_map_mutex;
std::unordered_map<void*, ID3D12CommandQueue*> g_swapchain_queues;
std::atomic<ID3D12CommandQueue*> g_last_d3d12_queue{nullptr};

void RecordSwapChainQueue(void* swapchain, IUnknown* device_or_queue) {
    if (!swapchain || !device_or_queue) return;
    ComPtr<ID3D12CommandQueue> queue;
    if (FAILED(device_or_queue->QueryInterface(IID_PPV_ARGS(&queue))) || !queue) return;
    {
        std::lock_guard<std::mutex> lock(g_queue_map_mutex);
        g_swapchain_queues[swapchain] = queue.Get();
    }
    g_last_d3d12_queue.store(queue.Get(), std::memory_order_release);
}

ID3D12CommandQueue* LookupSwapChainQueue(IDXGISwapChain* swapchain) {
    {
        std::lock_guard<std::mutex> lock(g_queue_map_mutex);
        if (const auto it = g_swapchain_queues.find(swapchain); it != g_swapchain_queues.end()) return it->second;
    }
    ComPtr<ID3D12CommandQueue> queue;
    if (SUCCEEDED(swapchain->GetDevice(IID_PPV_ARGS(&queue))) && queue) {
        std::lock_guard<std::mutex> lock(g_queue_map_mutex);
        g_swapchain_queues[swapchain] = queue.Get();
        g_last_d3d12_queue.store(queue.Get(), std::memory_order_release);
        return queue.Get();
    }
    return g_last_d3d12_queue.load(std::memory_order_acquire);
}

HRESULT STDMETHODCALLTYPE HookCreateSwapChain(IDXGIFactory* self, IUnknown* pDevice, DXGI_SWAP_CHAIN_DESC* pDesc, IDXGISwapChain** ppSwapChain) {
    const HRESULT hr = g_orig_create_sc(self, pDevice, pDesc, ppSwapChain);
    if (SUCCEEDED(hr) && ppSwapChain && *ppSwapChain) RecordSwapChainQueue(*ppSwapChain, pDevice);
    return hr;
}

HRESULT STDMETHODCALLTYPE HookCreateSwapChainForHwnd(IDXGIFactory2* self, IUnknown* pDevice, HWND hWnd, const DXGI_SWAP_CHAIN_DESC1* pDesc,
                                                     const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* pFullscreenDesc, IDXGIOutput* pRestrictToOutput,
                                                     IDXGISwapChain1** ppSwapChain) {
    const HRESULT hr = g_orig_create_sc_hwnd(self, pDevice, hWnd, pDesc, pFullscreenDesc, pRestrictToOutput, ppSwapChain);
    if (SUCCEEDED(hr) && ppSwapChain && *ppSwapChain) RecordSwapChainQueue(*ppSwapChain, pDevice);
    return hr;
}

HRESULT STDMETHODCALLTYPE HookCreateSwapChainForCoreWindow(IDXGIFactory2* self, IUnknown* pDevice, IUnknown* pWindow, const DXGI_SWAP_CHAIN_DESC1* pDesc,
                                                           IDXGIOutput* pRestrictToOutput, IDXGISwapChain1** ppSwapChain) {
    const HRESULT hr = g_orig_create_sc_core(self, pDevice, pWindow, pDesc, pRestrictToOutput, ppSwapChain);
    if (SUCCEEDED(hr) && ppSwapChain && *ppSwapChain) RecordSwapChainQueue(*ppSwapChain, pDevice);
    return hr;
}

void CheckToggleHotkey() {
    static bool was_down = false;
    const bool down = (GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0 &&
                      (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0 &&
                      (GetAsyncKeyState(VK_F8) & 0x8000) != 0;
    if (down && !was_down) {
        const bool next = !g_r2_enabled.load(std::memory_order_relaxed);
        g_r2_enabled.store(next, std::memory_order_relaxed);
        hsf::reflex2::SetEnabled(next);
        WriteLogf("Reflex 2 Standalone: toggled %s via Ctrl+Shift+F8", next ? "ON" : "OFF");
    }
    was_down = down;
}

void RunWarpOnPresent(IDXGISwapChain* swapchain, UINT flags) {
    if (!swapchain || (flags & DXGI_PRESENT_TEST) != 0) return;

    static thread_local bool in_present = false;
    if (in_present) return;
    struct Guard {
        bool& b;
        ~Guard() { b = false; }
    } guard{in_present};
    in_present = true;

    // Periodically poll NGX and Streamline hooks on the present thread.
    static std::atomic<ULONGLONG> last_poll_ms{0};
    const ULONGLONG now_ms = GetTickCount64();
    ULONGLONG prev_ms = last_poll_ms.load(std::memory_order_relaxed);
    if (now_ms - prev_ms >= 250 && last_poll_ms.compare_exchange_strong(prev_ms, now_ms)) {
        hsf::ngx::Poll();
        hsf::slgame::PollSlInterposer();
        CheckToggleHotkey();
    }

    ComPtr<IDXGISwapChain3> swap3;
    if (FAILED(swapchain->QueryInterface(IID_PPV_ARGS(&swap3))) || !swap3) return;
    ID3D12CommandQueue* const queue = LookupSwapChainQueue(swapchain);
    if (!queue) return;

    ComPtr<ID3D12Device> device;
    if (FAILED(queue->GetDevice(IID_PPV_ARGS(&device))) || !device) return;

    ComPtr<ID3D12Resource> back_buffer;
    if (FAILED(swap3->GetBuffer(swap3->GetCurrentBackBufferIndex(), IID_PPV_ARGS(&back_buffer))) || !back_buffer) return;

    hsf::reflex2::OnNativePresent(queue, device.Get(), back_buffer.Get(), D3D12_RESOURCE_STATE_PRESENT);
}

HRESULT STDMETHODCALLTYPE HookPresent(IDXGISwapChain* self, UINT sync, UINT flags) {
    RunWarpOnPresent(self, flags);
    return g_orig_present(self, sync, flags);
}

HRESULT STDMETHODCALLTYPE HookPresent1(IDXGISwapChain1* self, UINT sync, UINT flags, const DXGI_PRESENT_PARAMETERS* params) {
    RunWarpOnPresent(self, flags);
    return g_orig_present1(self, sync, flags, params);
}

HRESULT STDMETHODCALLTYPE HookResizeBuffers(IDXGISwapChain* self, UINT count, UINT w, UINT h, DXGI_FORMAT fmt, UINT flags) {
    hsf::reflex2::OnNativeResize();
    return g_orig_resize(self, count, w, h, fmt, flags);
}

HRESULT STDMETHODCALLTYPE HookResizeBuffers1(IDXGISwapChain3* self, UINT count, UINT w, UINT h, DXGI_FORMAT fmt, UINT flags,
                                             const UINT* node_mask, IUnknown* const* queues) {
    hsf::reflex2::OnNativeResize();
    return g_orig_resize1(self, count, w, h, fmt, flags, node_mask, queues);
}

bool InstallDxgiHooks() {
    if (g_dxgi_hooked.load(std::memory_order_acquire)) return true;

    const HMODULE dxgi = LoadLibraryW(L"dxgi.dll");
    const HMODULE d3d12 = LoadLibraryW(L"d3d12.dll");
    if (!dxgi || !d3d12) {
        WriteLog("Reflex 2 Standalone: dxgi.dll or d3d12.dll could not be loaded");
        return false;
    }

    using CreateFactory1Fn = HRESULT(WINAPI*)(REFIID, void**);
    using CreateDeviceFn = HRESULT(WINAPI*)(IUnknown*, D3D_FEATURE_LEVEL, REFIID, void**);
    const auto create_factory = reinterpret_cast<CreateFactory1Fn>(GetProcAddress(dxgi, "CreateDXGIFactory1"));
    const auto create_device = reinterpret_cast<CreateDeviceFn>(GetProcAddress(d3d12, "D3D12CreateDevice"));
    if (!create_factory || !create_device) {
        WriteLog("Reflex 2 Standalone: DXGI/D3D12 entry points not found");
        return false;
    }

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"HSF_Standalone_R2_DummyWnd";
    RegisterClassExW(&wc);
    HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"", WS_OVERLAPPEDWINDOW, 0, 0, 64, 64, nullptr, nullptr, wc.hInstance, nullptr);
    if (!hwnd) {
        WriteLog("Reflex 2 Standalone: dummy window creation failed");
        return false;
    }

    void* fn_create_sc = nullptr;
    void* fn_create_sc_hwnd = nullptr;
    void* fn_create_sc_core = nullptr;
    void* fn_present = nullptr;
    void* fn_present1 = nullptr;
    void* fn_resize = nullptr;
    void* fn_resize1 = nullptr;

    {
        ComPtr<IDXGIFactory4> factory;
        ComPtr<ID3D12Device> device;
        ComPtr<ID3D12CommandQueue> queue;
        ComPtr<IDXGISwapChain1> swap1;
        ComPtr<IDXGISwapChain3> swap3;

        if (SUCCEEDED(create_factory(IID_PPV_ARGS(&factory))) && factory &&
            SUCCEEDED(create_device(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device))) && device) {
            D3D12_COMMAND_QUEUE_DESC qd{};
            qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
            if (SUCCEEDED(device->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue))) && queue) {
                DXGI_SWAP_CHAIN_DESC1 sd{};
                sd.Width = 64;
                sd.Height = 64;
                sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
                sd.SampleDesc.Count = 1;
                sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
                sd.BufferCount = 2;
                sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
                if (SUCCEEDED(factory->CreateSwapChainForHwnd(queue.Get(), hwnd, &sd, nullptr, nullptr, &swap1)) && swap1) {
                    auto** const fv = *reinterpret_cast<void***>(factory.Get());
                    fn_create_sc = fv[kFactorySlotCreateSwapChain];
                    fn_create_sc_hwnd = fv[kFactorySlotCreateSwapChainForHwnd];
                    fn_create_sc_core = fv[kFactorySlotCreateSwapChainForCoreWindow];

                    auto** const sv = *reinterpret_cast<void***>(swap1.Get());
                    fn_present = sv[kSwapChainSlotPresent];
                    fn_resize = sv[kSwapChainSlotResizeBuffers];
                    fn_present1 = sv[kSwapChainSlotPresent1];
                    if (SUCCEEDED(swap1.As(&swap3)) && swap3) {
                        auto** const sv3 = *reinterpret_cast<void***>(swap3.Get());
                        fn_resize1 = sv3[kSwapChainSlotResizeBuffers1];
                    }
                }
            }
        }
    }

    DestroyWindow(hwnd);
    UnregisterClassW(wc.lpszClassName, wc.hInstance);

    if (!fn_present || !fn_present1 || !fn_create_sc_hwnd) {
        WriteLog("Reflex 2 Standalone: could not resolve DXGI D3D12 vtable slots");
        return false;
    }

    int ok = 0;
    if (fn_create_sc && g_dxgi_hooks.Add("IDXGIFactory::CreateSwapChain", fn_create_sc, reinterpret_cast<void*>(&HookCreateSwapChain),
                                         reinterpret_cast<void**>(&g_orig_create_sc), WriteLog)) ++ok;
    if (fn_create_sc_hwnd && g_dxgi_hooks.Add("IDXGIFactory2::CreateSwapChainForHwnd", fn_create_sc_hwnd, reinterpret_cast<void*>(&HookCreateSwapChainForHwnd),
                                              reinterpret_cast<void**>(&g_orig_create_sc_hwnd), WriteLog)) ++ok;
    if (fn_create_sc_core && g_dxgi_hooks.Add("IDXGIFactory2::CreateSwapChainForCoreWindow", fn_create_sc_core, reinterpret_cast<void*>(&HookCreateSwapChainForCoreWindow),
                                              reinterpret_cast<void**>(&g_orig_create_sc_core), WriteLog)) ++ok;
    if (fn_present && g_dxgi_hooks.Add("IDXGISwapChain::Present", fn_present, reinterpret_cast<void*>(&HookPresent),
                                       reinterpret_cast<void**>(&g_orig_present), WriteLog)) ++ok;
    if (fn_present1 && g_dxgi_hooks.Add("IDXGISwapChain1::Present1", fn_present1, reinterpret_cast<void*>(&HookPresent1),
                                        reinterpret_cast<void**>(&g_orig_present1), WriteLog)) ++ok;
    if (fn_resize && g_dxgi_hooks.Add("IDXGISwapChain::ResizeBuffers", fn_resize, reinterpret_cast<void*>(&HookResizeBuffers),
                                      reinterpret_cast<void**>(&g_orig_resize), WriteLog)) ++ok;
    if (fn_resize1 && g_dxgi_hooks.Add("IDXGISwapChain3::ResizeBuffers1", fn_resize1, reinterpret_cast<void*>(&HookResizeBuffers1),
                                       reinterpret_cast<void**>(&g_orig_resize1), WriteLog)) ++ok;

    g_dxgi_hooked.store(true, std::memory_order_release);
    WriteLogf("Reflex 2 Standalone: DXGI D3D12 hooks installed (%d/7 methods, hotkey Ctrl+Shift+F8)", ok);
    return ok >= 2;
}

}  // namespace

void Start(HMODULE self_module, LogFn log) {
    g_log.store(log, std::memory_order_release);

    wchar_t self_path[MAX_PATH] = L"";
    GetModuleFileNameW(self_module, self_path, MAX_PATH);
    std::wstring folder = self_path;
    const size_t slash = folder.find_last_of(L'\\');
    if (slash != std::wstring::npos) folder.resize(slash);
    const std::wstring ini_path = folder + L"\\HSF_Standalone.ini";

    const bool enabled = GetPrivateProfileIntW(L"HSF", L"Reflex2", 1, ini_path.c_str()) != 0;
    g_r2_enabled.store(enabled, std::memory_order_relaxed);

    hsf::ngx::SetSkipCopies([]() -> bool { return true; });
    hsf::ngx::Start(WriteLog);
    hsf::reflex2::Start(ini_path.c_str(), folder.c_str());

    if (!enabled) {
        WriteLog("Reflex 2 Standalone: disabled by HSF_Standalone.ini ([HSF] Reflex2=0)");
        return;
    }

    InstallDxgiHooks();
    hsf::reflex2::SetEnabled(true);
    Poll();
}

void Poll() {
    hsf::ngx::Poll();
    hsf::slgame::PollSlInterposer();
}

}  // namespace hsf::standalone_r2
