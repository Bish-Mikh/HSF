#pragma once

#include <windows.h>

namespace hsf::standalone_r2 {

using LogFn = void (*)(const char* line);

// Initializes Reflex 2 (Frame Warp) in Standalone mode (no ReShade):
// - Starts passive NGX hooks (with SkipCopies=true so no extra GPU copy overhead)
// - Installs DXGI Factory/SwapChain hooks on real dxgi.dll (CreateSwapChain*, Present/Present1, ResizeBuffers*)
// - Starts Reflex 2 with optional HSF_Standalone.ini next to the proxy DLL (enabled by default)
void Start(HMODULE self_module, LogFn log);

// Polls for sl.interposer.dll (passive slSetTag/slSetTagForFrame/slSetConstants hooks) and _nvngx.dll.
// Safe to call from both the loader thread and Present.
void Poll();

}  // namespace hsf::standalone_r2
