// Ported from Reflex2Warp v0.6.1 by JeanueOW (MIT, Copyright (c) 2026 JeanueOW; HSF/third_party/reflex2warp/LICENSE) and changed for HSF.
// See mouse_reader.h.
#include "mouse_reader.h"

#include <windows.h>
#include <hidsdi.h>

#include <cstdlib>
#include <cwchar>
#include <map>
#include <vector>

#include "camera_input.h"
#include "mouse_link.h"
#include "pad_sticks.h"
#ifdef HSF_STANDALONE_NO_RESHADE
#include "../hook_patch.h"
#include "common.h"
#endif

namespace hsf::reflex2 {
namespace {

MouseShared* g_shared = nullptr;
HWND g_hwnd = nullptr;

// One controller outside XInput.
struct Pad {
    bool usable = false, active = false;
    pads::Kind kind = pads::Kind::other;
    std::vector<BYTE> description;  // HID preparsed data, for a pad that is not known by name
    struct Axis { bool ok = false; LONG low = 0, high = 0; } axes[4];
    pads::PairGate left, right;
};
std::map<HANDLE, Pad> g_pads;
constexpr USAGE kAxes[4] = {HID_USAGE_GENERIC_X, HID_USAGE_GENERIC_Y, HID_USAGE_GENERIC_Z, HID_USAGE_GENERIC_RZ};

Pad OpenPad(HANDLE device) {
    Pad pad;
    RID_DEVICE_INFO info{};
    UINT size = info.cbSize = sizeof(info);
    if (GetRawInputDeviceInfoW(device, RIDI_DEVICEINFO, &info, &size) == UINT(-1) || info.dwType != RIM_TYPEHID) return pad;
    wchar_t name[512] = L"";
    size = ARRAYSIZE(name) - 1;
    // "IG_" in the name: an XInput pad (Xbox, or a virtual one). The add-on asks XInput itself.
    if (GetRawInputDeviceInfoW(device, RIDI_DEVICENAME, name, &size) == UINT(-1) || wcsstr(name, L"IG_") || wcsstr(name, L"ig_")) return pad;
    pad.kind = pads::kind_of(info.hid.dwVendorId, info.hid.dwProductId);
    size = 0;
    if (GetRawInputDeviceInfoW(device, RIDI_PREPARSEDDATA, nullptr, &size) == 0 && size) {
        pad.description.resize(size);
        if (GetRawInputDeviceInfoW(device, RIDI_PREPARSEDDATA, pad.description.data(), &size) == UINT(-1)) pad.description.clear();
    }
    if (!pad.description.empty()) {
        const auto data = reinterpret_cast<PHIDP_PREPARSED_DATA>(pad.description.data());
        for (int i = 0; i < 4; ++i) {
            HIDP_VALUE_CAPS caps{};
            USHORT count = 1;
            const NTSTATUS got = HidP_GetSpecificValueCaps(HidP_Input, HID_USAGE_PAGE_GENERIC, 0, kAxes[i], &caps, &count, data);
            if ((got != HIDP_STATUS_SUCCESS && got != HIDP_STATUS_BUFFER_TOO_SMALL) || !count || !caps.BitSize || caps.BitSize > 16) continue;
            LONG low = caps.LogicalMin, high = caps.LogicalMax;
            if (high <= low) low = 0, high = (1L << caps.BitSize) - 1;  // some pads give 65535 as -1
            pad.axes[i] = {true, low, high};
        }
    }
    pad.usable = pad.kind != pads::Kind::other || (pad.axes[0].ok && pad.axes[1].ok);
    return pad;
}

bool ReadDescribed(Pad& pad, const BYTE* report, UINT size, pads::Sticks& s) {
    if (!pad.axes[0].ok || !pad.axes[1].ok) return false;
    int v[4] = {};
    for (int i = 0; i < 4; ++i) {
        const auto& a = pad.axes[i];
        ULONG raw = 0;
        if (!a.ok) continue;
        if (HidP_GetUsageValue(HidP_Input, HID_USAGE_PAGE_GENERIC, 0, kAxes[i], &raw, reinterpret_cast<PHIDP_PREPARSED_DATA>(pad.description.data()),
                               reinterpret_cast<PCHAR>(const_cast<BYTE*>(report)), size) != HIDP_STATUS_SUCCESS) return false;
        const LONG value = a.low < 0 ? LONG(SHORT(raw)) : LONG(raw);
        v[i] = int((double(value) - a.low) / double(a.high - a.low) * 65535.0) - 32768;
    }
    if (!pad.axes[2].ok || !pad.axes[3].ok) v[2] = v[3] = 0;
    pad.left.pass(v[0], v[1]);
    pad.right.pass(v[2], v[3]);
    s = {v[0], v[1], v[2], v[3]};
    return true;
}

void MarkPad(const Pad& pad) {
    InterlockedExchange(reinterpret_cast<volatile LONG*>(&g_shared->pad_kind), LONG(pad.kind) + 1);
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    InterlockedExchange64(&g_shared->pad_qpc, now.QuadPart);
}

void OnPad(HANDLE device, const RAWHID& hid) {
    if (!device || !hid.dwSizeHid || !hid.dwCount) return;
    auto found = g_pads.find(device);
    if (found == g_pads.end()) found = g_pads.emplace(device, OpenPad(device)).first;
    Pad& pad = found->second;
    if (!pad.usable) return;
    const BYTE* const report = hid.bRawData + size_t(hid.dwCount - 1) * hid.dwSizeHid;  // the newest
    pads::Sticks s;
    if (!pads::decode(pad.kind, report, hid.dwSizeHid, s) && !ReadDescribed(pad, report, hid.dwSizeHid, s)) return;
    const bool was_active = pad.active;
    pad.active = camera::input::stick_active(s.lx, s.ly, s.rx, s.ry);
    if (pad.active || was_active) {  // the report that lets go counts too: the warp has to know at once
        InterlockedExchange(reinterpret_cast<volatile LONG*>(&g_shared->right_x), s.rx);
        InterlockedExchange(reinterpret_cast<volatile LONG*>(&g_shared->right_y), s.ry);
    }
    if (pad.active) MarkPad(pad);
}

#ifdef HSF_STANDALONE_NO_RESHADE
using GetRawInputDataFn = UINT(WINAPI*)(HRAWINPUT, UINT, LPVOID, PUINT, UINT);
using GetRawInputBufferFn = UINT(WINAPI*)(PRAWINPUT, PUINT, UINT);
GetRawInputDataFn g_orig_GetRawInputData = nullptr;
GetRawInputBufferFn g_orig_GetRawInputBuffer = nullptr;
hsf::hookpatch::HookSet g_raw_input_hooks;
thread_local bool g_in_own_rawinput = false;
thread_local HRAWINPUT g_last_raw_handle = nullptr;
thread_local int64_t g_last_raw_qpc = 0;

void RecordRawMouse(const RAWINPUT* ri) {
    MouseShared* const s = g_shared;
    if (!s || !ri || ri->header.dwType != RIM_TYPEMOUSE) return;
    const RAWMOUSE& m = ri->data.mouse;
    if (m.usFlags & MOUSE_MOVE_ABSOLUTE) return;
    if (m.lLastX) InterlockedExchangeAdd64(&s->acc_x, m.lLastX);
    if (m.lLastY) InterlockedExchangeAdd64(&s->acc_y, m.lLastY);
}

UINT WINAPI HookGetRawInputData(HRAWINPUT hRawInput, UINT uiCommand, LPVOID pData, PUINT pcbSize, UINT cbSizeHeader) {
    const UINT ret = g_orig_GetRawInputData(hRawInput, uiCommand, pData, pcbSize, cbSizeHeader);
    if (!g_in_own_rawinput && uiCommand == RID_INPUT && pData != nullptr && ret != UINT(-1) && ret >= sizeof(RAWINPUTHEADER)) {
        const int64_t now = qpc_now();
        if (hRawInput != g_last_raw_handle || (now - g_last_raw_qpc) >= qpc_freq() / 1000) {
            g_last_raw_handle = hRawInput;
            g_last_raw_qpc = now;
            RecordRawMouse(reinterpret_cast<const RAWINPUT*>(pData));
        }
    }
    return ret;
}

UINT WINAPI HookGetRawInputBuffer(PRAWINPUT pData, PUINT pcbSize, UINT cbSizeHeader) {
    const UINT count = g_orig_GetRawInputBuffer(pData, pcbSize, cbSizeHeader);
    if (!g_in_own_rawinput && pData != nullptr && count > 0 && count != UINT(-1)) {
        PRAWINPUT cur = pData;
        for (UINT i = 0; i < count; ++i) {
            RecordRawMouse(cur);
            cur = reinterpret_cast<PRAWINPUT>((reinterpret_cast<uintptr_t>(cur) + cur->header.dwSize + 7u) & ~uintptr_t(7u));
        }
    }
    return count;
}
#endif

void OnInput(HRAWINPUT handle) {
    alignas(8) static BYTE buffer[4096];
    UINT size = sizeof(buffer);
#ifdef HSF_STANDALONE_NO_RESHADE
    g_in_own_rawinput = true;
    const UINT got = GetRawInputData(handle, RID_INPUT, buffer, &size, sizeof(RAWINPUTHEADER));
    g_in_own_rawinput = false;
    if (got == UINT(-1)) return;
#else
    if (GetRawInputData(handle, RID_INPUT, buffer, &size, sizeof(RAWINPUTHEADER)) == UINT(-1)) return;
#endif
    const RAWINPUT* ri = reinterpret_cast<const RAWINPUT*>(buffer);
    if (ri->header.dwType == RIM_TYPEHID) {
        OnPad(ri->header.hDevice, ri->data.hid);
        return;
    }
    if (ri->header.dwType != RIM_TYPEMOUSE) return;
    const RAWMOUSE& m = ri->data.mouse;
    if (m.usFlags & MOUSE_MOVE_ABSOLUTE) return;  // pen tablets, remote desktop: not relative counts
    if (m.lLastX) InterlockedExchangeAdd64(&g_shared->acc_x, m.lLastX);
    if (m.lLastY) InterlockedExchangeAdd64(&g_shared->acc_y, m.lLastY);
}

LRESULT CALLBACK Proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_INPUT:
        OnInput(reinterpret_cast<HRAWINPUT>(lp));
        break;  // DefWindowProc still has to run for WM_INPUT
    case WM_INPUT_DEVICE_CHANGE:  // unplugged, or another pad took the number
        g_pads.erase(reinterpret_cast<HANDLE>(lp));
        return 0;
    case WM_TIMER:
        InterlockedIncrement64(&g_shared->heartbeat);
        // Some pads only report a change: a stick held still stays active.
        for (const auto& [device, pad] : g_pads)
            if (pad.active) MarkPad(pad);
        if (g_shared->quit) DestroyWindow(hwnd);
        return 0;
    case WM_CLOSE:
        DestroyWindow(hwnd);
        return 0;
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

}  // namespace

int RunMouseReader(const wchar_t* game_pid) {
    const DWORD parent = static_cast<DWORD>(wcstoul(game_pid, nullptr, 10));
    const HANDLE game = parent ? OpenProcess(SYNCHRONIZE, FALSE, parent) : nullptr;
    if (!game) return 2;
    wchar_t name[64];
    swprintf_s(name, kMouseMappingFormat, static_cast<unsigned long>(parent));
    const HANDLE mapping = OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE, name);
    if (!mapping) return 3;
    g_shared = static_cast<MouseShared*>(MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(MouseShared)));
    if (!g_shared || g_shared->magic != kMouseMagic || g_shared->version != kMouseVersion) return 4;

    // Mouse events are handled the moment they arrive; this keeps them from waiting behind other work.
    SetPriorityClass(GetCurrentProcess(), ABOVE_NORMAL_PRIORITY_CLASS);
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);

    WNDCLASSW wc{};
    wc.lpfnWndProc = Proc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"HsfReflex2Mouse";
    if (!RegisterClassW(&wc)) return 5;
    // A hidden top-level window that is never shown: RIDEV_INPUTSINK needs a target window.
    g_hwnd = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, wc.lpszClassName, L"HSF mouse reader", WS_POPUP, 0, 0, 0, 0, nullptr, nullptr, wc.hInstance, nullptr);
    if (!g_hwnd) return 6;
    RAWINPUTDEVICE device{};
    device.usUsagePage = 0x01;  // generic desktop
    device.usUsage = 0x02;      // mouse
    device.dwFlags = RIDEV_INPUTSINK;
    device.hwndTarget = g_hwnd;
    if (!RegisterRawInputDevices(&device, 1, sizeof(device))) return 7;
    // Controllers: joysticks (4) and gamepads (5). Without them the mouse still works.
    RAWINPUTDEVICE sticks[2]{};
    for (int i = 0; i < 2; ++i) {
        sticks[i].usUsagePage = 0x01;
        sticks[i].usUsage = USHORT(4 + i);
        sticks[i].dwFlags = RIDEV_INPUTSINK | RIDEV_DEVNOTIFY;
        sticks[i].hwndTarget = g_hwnd;
    }
    RegisterRawInputDevices(sticks, 2, sizeof(sticks[0]));

    InterlockedExchange(reinterpret_cast<volatile LONG*>(&g_shared->reader_pid), static_cast<LONG>(GetCurrentProcessId()));
    SetTimer(g_hwnd, 1, 100, nullptr);
    // Ends with the game, whether or not HSF said so first.
    for (;;) {
        const DWORD woke = MsgWaitForMultipleObjects(1, &game, FALSE, INFINITE, QS_ALLINPUT);
        if (woke == WAIT_OBJECT_0 || woke == WAIT_FAILED) break;
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) {
                InterlockedExchange(reinterpret_cast<volatile LONG*>(&g_shared->reader_pid), 0);
                return 0;
            }
            DispatchMessageW(&msg);
        }
    }
    return 0;
}


int RunMouseReaderInProcess() {
    const DWORD pid = GetCurrentProcessId();
    wchar_t name[64];
    swprintf_s(name, kMouseMappingFormat, static_cast<unsigned long>(pid));
    const HANDLE mapping = OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE, name);
    if (!mapping) return 3;
    g_shared = static_cast<MouseShared*>(MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(MouseShared)));
    if (!g_shared || g_shared->magic != kMouseMagic || g_shared->version != kMouseVersion) return 4;

    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);

    WNDCLASSW wc{};
    wc.lpfnWndProc = Proc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"HsfReflex2MouseInProc";
    RegisterClassW(&wc);
    g_hwnd = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, wc.lpszClassName, L"HSF mouse reader", WS_POPUP, 0, 0, 0, 0, nullptr, nullptr, wc.hInstance, nullptr);
    if (!g_hwnd) return 6;
#ifdef HSF_STANDALONE_NO_RESHADE
    // Phase 6.2: RegisterRawInputDevices is per-process, so a game using Raw Input overwrites an in-process sink.
    // Passively hook GetRawInputData/GetRawInputBuffer to observe relative mouse motion without disturbing the game,
    // and only register our own mouse sink if the game has not registered one yet (for non-Raw-Input games).
    const bool hook_data = g_raw_input_hooks.Add("GetRawInputData", reinterpret_cast<void*>(&GetRawInputData),
        reinterpret_cast<void*>(&HookGetRawInputData), reinterpret_cast<void**>(&g_orig_GetRawInputData), nullptr);
    const bool hook_buf = g_raw_input_hooks.Add("GetRawInputBuffer", reinterpret_cast<void*>(&GetRawInputBuffer),
        reinterpret_cast<void*>(&HookGetRawInputBuffer), reinterpret_cast<void**>(&g_orig_GetRawInputBuffer), nullptr);
    bool mouse_registered_by_game = false;
    UINT reg_count = 0;
    if (GetRegisteredRawInputDevices(nullptr, &reg_count, sizeof(RAWINPUTDEVICE)) == 0 && reg_count > 0) {
        std::vector<RAWINPUTDEVICE> devs(reg_count);
        if (GetRegisteredRawInputDevices(devs.data(), &reg_count, sizeof(RAWINPUTDEVICE)) != UINT(-1)) {
            for (UINT i = 0; i < reg_count; ++i) {
                if (devs[i].usUsagePage == 0x01 && devs[i].usUsage == 0x02) {
                    mouse_registered_by_game = true;
                    break;
                }
            }
        }
    }
    bool own_mouse_sink = false;
    if (!mouse_registered_by_game) {
        RAWINPUTDEVICE device{};
        device.usUsagePage = 0x01;
        device.usUsage = 0x02;
        device.dwFlags = RIDEV_INPUTSINK;
        device.hwndTarget = g_hwnd;
        own_mouse_sink = RegisterRawInputDevices(&device, 1, sizeof(device)) != FALSE;
    }
    logf(Log::info, "in-process mouse reader: GetRawInputData=%d GetRawInputBuffer=%d own_sink=%d game_reg=%d",
         int(hook_data), int(hook_buf), int(own_mouse_sink), int(mouse_registered_by_game));
#else
    RAWINPUTDEVICE device{};
    device.usUsagePage = 0x01;
    device.usUsage = 0x02;
    device.dwFlags = RIDEV_INPUTSINK;
    device.hwndTarget = g_hwnd;
    if (!RegisterRawInputDevices(&device, 1, sizeof(device))) {
        DestroyWindow(g_hwnd);
        return 7;
    }
#endif
    RAWINPUTDEVICE sticks[2]{};
    for (int i = 0; i < 2; ++i) {
        sticks[i].usUsagePage = 0x01;
        sticks[i].usUsage = USHORT(4 + i);
        sticks[i].dwFlags = RIDEV_INPUTSINK | RIDEV_DEVNOTIFY;
        sticks[i].hwndTarget = g_hwnd;
    }
    RegisterRawInputDevices(sticks, 2, sizeof(sticks[0]));

    InterlockedExchange(reinterpret_cast<volatile LONG*>(&g_shared->reader_pid), static_cast<LONG>(pid));
    SetTimer(g_hwnd, 1, 100, nullptr);
    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        DispatchMessageW(&msg);
    }
#ifdef HSF_STANDALONE_NO_RESHADE
    g_raw_input_hooks.RemoveAll(nullptr);
#endif
    InterlockedExchange(reinterpret_cast<volatile LONG*>(&g_shared->reader_pid), 0);
    return 0;
}

}  // namespace hsf::reflex2
