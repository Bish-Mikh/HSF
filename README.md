# HSF 0.13.0 — Pure-Integer VRR, Native FP16 scRGB Apex FG & Reflex 2 Frame Warp Research Fork

Noncommercial research fork built on top of **[Capt-Hunter/HSF](https://github.com/Capt-Hunter/HSF) v0.13.0**, combining VRR-aware pure-integer Dynamic Multi Frame Generation (DMFG), an Anti-Present-Stall Guard, **Native FP16 scRGB Apex ANR Frame Generation (`2X–6X`)**, clean-room contrast-adaptive bicubic post-processing, native UI protection, a multi-proxy standalone loader, and an optimized **Reflex 2 Frame Warp** pipeline.

> **Upstream Attribution & License**
>
> Required Notice: `Copyright (c) 2026 Capt-Hunter (https://github.com/Capt-Hunter/HSF)`
>
> Fork Modifications & Research Additions: `Copyright (c) 2026 Bishoy Mikhail (https://github.com/Bish-Mikh/HSF)`
>
> Licensed under the **PolyForm Noncommercial License 1.0.0** (see [`LICENSE`](LICENSE)).
> This repository contains **source code and build scripts only**. Pre-compiled binaries and proprietary third-party SDKs/libraries (such as NVIDIA Streamline SDK, DLSS-G, Latewarp, and Intel XeSS-FG) are intentionally excluded and must be obtained directly from their respective vendors to build.

## Why This Fork Exists: Problems Solved vs. Native Dynamic MFG

1. **Premature `3x` Lock & VRR Blindness**:
   - **Problem:** Native Dynamic MFG tries to keep output glued to the display refresh ceiling (`~138–144 FPS` on 144 Hz) even when VRR is active. The moment base FPS dips slightly below `69.1 FPS`, native DMFG jumps to `3x` (or mixes `2x/3x`), causing Reflex to clamp real base FPS down to `46 FPS`—sacrificing `15–20` real frames and inflating input latency just to recover ~10 output frames that VRR already absorbs smoothly.
   - **Solution:** `VrrIntegerFollower` (`dfg_clamp_policy.h`) leverages VRR properly: it stays locked on **`2x`** across the entire `50.3–69.1` real FPS window (`101–138 FPS` smooth VRR output with maximum real frames and low PCL), stepping up to **`3x`** only when real FPS genuinely drops below **`50.3 FPS`** (and recovering to `2x` above **`54.2 FPS`**), with a **`3000 ms` single-step down-dwell** for `>= 3x` tiers to eliminate boundary ping-pong.
2. **Fractional Alternation Micro-Judder & `0.1%` Low Drops**:
   - **Problem:** Alternating multipliers frame-by-frame (`2x/3x` fractional cadence) produces uneven real-frame spacing (e.g., `13.9 ms` vs. `20.8 ms` on 144 Hz), causing noticeable camera-pan micro-judder and degraded `0.1%` lows.
   - **Solution:** Strictly **Pure-Integer VRR (`1x / 2x / 3x / 4x`)** with 100% raw real-frame passthrough (never discarding real frames) and **unified pure-integer overlays (`1X–6X`)** across the HSF ReShade OSD, `hsf-monitor.exe`, and Standalone.
3. **OLED Sample-and-Hold Motion Clarity (`1x <-> 2x` Sweet Spot)**:
   - **Problem:** On 144 Hz OLED displays, native `85–105 FPS` exhibits noticeably more sample-and-hold persistence blur than `69.1 x 2x = 138.2 FPS` (`7.24 ms` MPRT), while `2x` adds only `~2–3 ms` PCL.
   - **Solution:** Calibrated `1x <-> 2x` VRR switchover at **`1.31 / 1.21`** (**`~105.5 / 114.2 FPS`** on 144 Hz), keeping OLED motion crisp up to the `~114 FPS` diminishing-returns cutoff while leaving `2x <-> 3x` (`50.3 / 54.2`) and `3x <-> 4x` (`36.9`) intact.
4. **GPU-Bound DXGI / DLSS-G `Present` Stalls Inflating Reflex Latency**:
   - **Problem:** Under heavy GPU load, blocking inside `Present` (`> 2.5 ms`) inflates end-to-end Reflex pipeline latency even when output FPS looks stable.
   - **Solution:** Production VRR-only **`Anti-Present-Stall Guard`** (`BUILD-HSF/HSF/src/sl_bring.cpp`, automatically disabled on Indirect Display and Non-VRR fixed-refresh via `NonVrrActive()`) shifts GPU-bound `Present` stalls back into pre-input sleep before `eSimulationStart`. Verified A/B on 4K 144 Hz OLED: `Present worst` dropped from `19.5 ms` to `1.2–4.2 ms` and Reflex pipeline latency dropped from `42–50 ms` to `22.6–30.0 ms` with `0.0 FPS` loss.

## Native FP16 scRGB Apex ANR Frame Generation (`FgEngine=apex`, D3D12)

HSF v0.13 Apex adds an optional **`APEX`** frame-generation engine (`FgEngine=apex`, `2X–6X`) designed for D3D12 games—especially native **FP16 `scRGB` (`DXGI_FORMAT_R16G16B16A16_FLOAT`)** titles—while leaving existing DLSS-G, XeSS-FG, and Reflex 2 paths completely untouched:

- **Native FP16 `scRGB` Evaluation (`src/apex_fg.h/.cpp`)**: Evaluates directly on `R16G16B16A16_FLOAT` backbuffers with auto-detected `DLSSG.ColorBuffersHDR` (`1` for FP16/HDR10/HDR, `0` for SDR), a 4-slot ring buffer (`RING_SLOTS = 4`) guarded by GPU-side `copy_fence` waits before slot reuse, and a 1-frame `WaitPrevEval()` GPU queue cap.
- **Dedicated Async High-Priority Present & 2-Slot FIFO Pacer (`src/apex_present.h/.cpp`)**: Presents generated and real frames on a dedicated `D3D12_COMMAND_QUEUE_PRIORITY_HIGH` queue with GPU-synced `WaitForEval` pacing, two-sided `dt` clamping (`0.6x..1.6x`), and a 2-slot FIFO packet queue (`g_packet_queue`) that prevents frame drops and premature flushes on `3X/4X`.
- **Cadence-Preserving Scene-Cut Bypass (`DLSSG.OutputDisableInterpolation`)**: Reads the model's `OutputDisableInterpolation` signal with zero-stall mapped readback and repeats the clean new real frame on the exact `step_ms` beat across camera cuts—eliminating stale-frame flashes and pacing hitches.
- **Direct NVAPI Reflex & Official ETW PCL Telemetry (`src/apex_reflex.h/.cpp`, `src/sl_bring.cpp`)**: Drives Reflex directly via NVAPI with `PCLStatsTraceLoggingProvider` ETW (`0D216F06-82A6-4D49-BC4F-8F38AE56EFAB`) and `PC_Latency_Stats_Ping`, paired with stabilized `2500 ms` snap-on hysteresis (`ApplyApexReflex`).
- **Automatic FP16 UI Recommendation (`src/hsf_addon.cpp`)**: Automatically detects FP16 D3D12 swapchains and displays a green **`RECOMMENDED (FP16)`** badge above `APEX` in HSF's `FG ENGINE` menu row, along with a live format tag (`FP16`, `HDR10`, or `SDR`).
- **`ANR 0.2.0` Compatibility & Pre-Init (`src/apex_fg.{h,cpp}`, `src/sl_bring.cpp`)**: Sets `DLSSG.ColorBuffersHDR` before `CreateFeature`, runs `PreInitNgxForApex` for clean NGX initialization, and splits `hudless_state` / `ui_state` D3D12 barrier transitions.
- **Exclusive-Fullscreen & Tearing Safety (`src/apex_present.cpp`)**: Hooks `SetFullscreenState` (`g_fullscreen`), gates `DXGI_PRESENT_ALLOW_TEARING` in exclusive fullscreen, and retries cleanly on `DXGI_ERROR_INVALID_CALL`.
- **Overlay & Post-Mod (`Uplift.fx`) HUD Protection (`src/hsf_addon.cpp`, `src/sl_bring.{h,cpp}`)**: Suppresses pre-effect `DLSSG.HUDLess` tagging when the ReShade menu or `gitc-uplift.addon64` (`Uplift.fx`) is active (`suppress_apex_hud`), removes the synthetic `f->colour` `HUDLess` fallback, and routes `f->colour` cleanly to HSF's motion-vector HUD mask (`fg_uses_hud_tags`)—preventing fullscreen flashing while leaving games without `hudless` tags unaffected.

## v0.13 Reflex 2 Frame Warp Optimizations

Built on **HSF v0.13.0** (`v0.13.0-fractional-research`), this fork integrates Reflex 2 Frame Warp directly into `BUILD-Standalone` (`Ctrl+Shift+F8` live toggle) alongside the ReShade add-on (`BUILD-HSF`), with a full GPU, CPU, and settling optimization pass verified on 4K HDR10 (`3840x2160` `R10G10B10A2_UNORM`, RTX 5090, `3.00x` Pure-Integer DLSS-G):

- **Fast HUD Mask (`kCoverageFgFast`, Phase 1.5)**: Reduced `hud_mask` GPU time by **~94.8%** (`~1.56 ms -> 0.085 ms`) without altering mask output.
- **Zero-Copy & Single-Pass `carry_3` (Phase 5.1–5.2)**: Single-Pass Sp16 `carry_3` default (`Reflex2CarryPatchMode=1`), zero-copy `fg_depth` & backbuffer SRV (`-70%` `copies+depth`), GEN clean identity carry bypass, and Late-Latching-safe GPU `carry_3` zero-motion early-out (`Reflex2ZeroMotionOpt=1`).
- **Zero CPU Fence Stalls (Phase 5.3 + 5.5A)**: Expanded ring buffer `kSlots` `4 -> 8` with chronological all-completed-slots polling and targeted resource UAV barriers (`0/5243` CPU `fence_wait` stalls).
- **Exact 32-Bit Directional Bitmask `carry_2` & Latency-Guarded REAL Hybrid (Phase 5.4)**: `-75%` to `-85%` `carry_2` cost with `0` bit diffs (`Reflex2Carry2Mode=1`), plus `RealQueueGuard` (`Reflex2RealCleanHybrid=1`) that accelerates `REAL` frames via Single Gather when GPU queue depth is low (`<= 2.2 ms`) and automatically stays safe under heavy 4K queues.
- **Standalone Passive Raw Input & Live-Tail Settle Brake (Phase 6.1–6.2)**: Passive `GetRawInputData` / `GetRawInputBuffer` hooks in Standalone (`#ifdef HSF_STANDALONE_NO_RESHADE`) feeding a live-tail stop/deceleration settle brake (`Reflex2SettleBrake=1`) with directional `input_turn` coupling. Cut snap-stop overshoot from `2.40 px` to `0.23–0.52 px` and continuous-motion overshoot by `~66–69%`.
- **HUD Stability, Accurate PCL & Scene-Cut Recovery (Phase 6.4)**: Fixed `TurnSaved` / `PCL` cap in `latch_slot()` (honest PCL reporting), added 1-time 8-frame retest of `before draw 0` (`g_copy_skip`) to eliminate translucent HUD panel shifting, lowered intro/loading HUD merge rest from `5 s` to `1 s` (`kMergeRestMs = 1000`), tuned auto HUD diff threshold (`0.008` on exact backbuffer/final copies, `0.03` other, overridable via `Reflex2HudThreshold`) with `15%` wide-panel ceiling (`max_wide = 0.15`), and added automatic `150 ms` `OFF -> ON` DLSS-G stall recovery in `sl_game.cpp` after scene transitions and focus restoration.
- **Apex Reflex 2 Integration & Optical-Flow Camera Extrapolation (Phase 6.5)**: Integrated **Reflex 2 Frame Warp** directly with **Native FP16 scRGB Apex ANR FG** (`FgEngine=apex`) and broadcast/auto-camera games via optical-flow camera extrapolation (`flow_camera.cpp`, `57f1dfd`), and stabilized `fg=0` (Frame Generation OFF) in Apex mode with paired tag forwarding, Present-synchronized warp deferral, and extrapolation safety caps (`5949d2a`).
- **Reflex 2 Flow Ring Buffer, HUD Proven-Streak & Zero-Angle Passthrough (Phase 6.6)**: Expanded optical-flow `Samples` readback to a 4-slot FIFO ring buffer with `!got_grid` guard (`frame_checks.{h,cpp}`, `reflex2/flow_camera.cpp`) to eliminate dropped GPU grids (`0` drops), added an 8-frame `g_hud_proven_streak` lock (`reflex2/warp.cpp`) to prevent single-frame false HUD locks and mid-match pauses, and added **Zero-Angle Passthrough** (`in.route == WarpRoute::clean && is_identity_4x4`) to bypass `nvngx_latewarp` + `final_blit` on exact `0.00°` frames—cutting static-camera Reflex 2 GPU cost by **~84%** (`0.254 ms -> 0.040 ms` per group) with bit-exact backbuffer passthrough and `0.00 ms` turn-latency loss.
- **Dark-Background Translucent HUD Mask Hold (Phase 6.7)**: Eliminated bright `hudless` warp-leak streaks inside translucent dark HUD panels (e.g., HDR10 PQ overlays where `hudless < 0.06` drops the frame-vs-hudless diff below `eff_threshold`) by binding `f.previous_ui` (1 REAL frame prior) to `kCoverageFgFast` via SRV `t2` with a 60-frame decaying TTL in `coverage.r` (zero extra VRAM, zero typed UAV load, `+0.000 ms` GPU overhead, auto-clears on panel close / cut / pause / resize), and removed the superseded HDR see-through shader path (`kCoverageFgFastSee` / `Reflex2HdrSeeThroughHud`).
- **GEN-Only `carry_3`, Overlay Continuity & `kForeign` Scrub (`29e0adf`, `889c5b9`, `3d63c7d`, `da9fdfe`)**: Skips `carry_3` on `REAL` frames, removes crash auto-disable, adds mode 4 dark-hole hold, enables `frame_scrub` for `kForeign` + GEN overlay scrub fix, keeps **Reflex 2 Frame Warp** live while the ReShade overlay is open via a 3-slot clean overlay ring, and bridges single-frame camera misses.
- **Offscreen UI Layer Extraction (Pattern B) & `ANR 0.2.0` Discovery (`a84cf8b`, `ae65fde`)**: Adds full-res offscreen UI alpha extraction (`RecordExtract` for UE5 HDR / Unity HDRP / Frostbite HDR) and expands `reflex2.cpp` / `warp.cpp` (`IsApexFolder()`, `SlNgxPath`, `HSF_streamline`) so **Reflex 2 Frame Warp** initializes cleanly alongside `ANR 0.2.0`.
- **Overall Verified Overhead Reduction (4K HDR10 `3.00x`)**: Base FPS cost reduced from **~10–12%** down to **4.22%** (`43.77 -> 41.92 FPS`), with `hud_mask` at **`0.087 ms`** and `0` CPU fence stalls.

## Reflex 2 Actual Compatibility Matrix

| Target / Route | Reflex 2 Status | Exact Technical Scope |
| :--- | :--- | :--- |
| **Standalone (`xinput1_3.dll` / `xinput1_4.dll` / `version.dll`)** | **Fully Supported (D3D12 native Streamline/FG)** | Full shared `src/reflex2/` engine (Phases 1.5–6.7) + passive in-process Raw Input hooks (`Phase 6.1`) + `SettleBrake` (`Phase 6.2`). |
| **ReShade `hsf.addon64` — Native Streamline D3D12 (`g_sl_game`)** | **Fully Supported** | Full shared `src/reflex2/` engine (`OnReflex2Present`, Phases 1.5–6.7) + `SettleBrake` (`!base.ngx`), using `hsf-dlssg-helper64.exe --mouse-reader` for Raw Input. |
| **ReShade `hsf.addon64` — Non-Native FG D3D12 (`g_sl_bring` — DLSS-G, XeSS-FG, Apex)** | **Supported (Flow Camera + Extrapolation)** | Wired via `Reflex2BringFrame` / `BringPresent` / `BringOverlaysDrawn`; receives all GPU, shader, `kSlots=8`, `carry_2`, `RealQueueGuard`, and Phase 6.4–6.7 optimizations. Synthesizes camera via `flow_camera.cpp` (`base.ngx == true`); **`SettleBrake` (`camera.cpp:935`, guarded by `!base.ngx`) does not run on this route**. |
| **Older / D3D11 / DX9 / 32-bit / Vulkan via `hsf-dlssg-helper64.exe`** | **Not Wired in v0.13** | `hsf-dlssg-helper64.exe` currently links `reflex2/mouse_reader.cpp` only (for the mouse-reader subprocess), not `reflex2/warp.cpp` or `reflex2/reflex2.cpp`. |

## Base Version & Merged Research Features

Built on **HSF v0.13.0**, this fork integrates the following components across both the ReShade add-on (`BUILD-HSF/`) and standalone (`BUILD-Standalone/`) targets:

1. **Native FP16 scRGB Apex ANR Frame Generation (`BUILD-HSF/HSF/src/apex_*.{h,cpp}`)**: Native `R16G16B16A16_FLOAT` `2X–6X` frame generation (`FgEngine=apex`), dedicated async HIGH-priority present queue, 2-slot FIFO pacer, direct NVAPI Reflex + ETW PCL telemetry, `OutputDisableInterpolation` scene-cut sync, and automatic `RECOMMENDED (FP16)` UI detection.
2. **Reflex 2 Frame Warp (`BUILD-HSF/HSF/src/reflex2/`, `BUILD-Standalone/`)**: Shared GPU/CPU/HUD/settling pipeline with live `Ctrl+Shift+F8` toggle in Standalone and shared-memory latency telemetry (`Local\HSF.Reflex2.TurnSaved.v1.<PID>`).
3. **Pure-Integer VRR Follower & Adaptive Pacing (`dfg_clamp_policy.h`, `fractional_fg.cpp`)**: VRR-aware `1x–6x` integer multiplier switching (`1.31 / 1.21` OLED `1x<->2x`, `50.3 / 54.2` `2x<->3x`, `36.9` `3x<->4x`), `3000 ms` `>= 3x` single-step down-dwell, Non-VRR fixed-refresh divisor locking, and indirect-display protection (`262a60b`, preventing accidental Sub-2x fractional fallback). Also includes selective v0.14 menu/pipeline cherry-picks and DX12 first-launch without restart (`94ecd9d`, `889c5b9`, `3d63c7d`).
4. **VRR-Only `Anti-Present-Stall Guard` (`sl_bring.cpp`, `fractional_fg.h/.cpp`)**: Pre-input sleep shifting for GPU-bound DXGI/DLSS-G `Present` stalls with automatic Non-VRR (`NonVrrActive()`) and indirect-display bypass.
5. **Unified Pure-Integer Overlays (`hsf_addon.cpp`, `monitor.cpp`, `overlay_integer_meter.h`)**: Clean `1X–6X` integer multiplier readouts without transient transition decimals.
6. **Clean-Room Contrast-Adaptive Bicubic v2 (`candidate_bicubic.cu`)**: Dynamic-resolution contrast-adaptive clamped bicubic candidate synthesis for interpolated frames.
7. **Clean-Room Native UI v2 + CAS-Lite (`native-ui/`)**: Dynamic-resolution static and motion-tracked HUD/UI protection kernels.
8. **Standalone Multi-Proxy Loader (`BUILD-Standalone/`)**: Proxy DLL entry points (`xinput1_3`, `xinput1_4`, `version`) sharing the core `dfg_clamp_policy.h`, `overlay_integer_meter.h`, and `reflex2/` pipelines.

## Repository Layout

- `BUILD-HSF/` — ReShade add-on C++/CUDA/HLSL source, Apex ANR FG engine (`src/apex_*.{h,cpp}`), shared `src/reflex2/` engine, CMake configuration, unit tests, and native UI kernels.
- `BUILD-Standalone/` — Standalone multi-proxy loader source and PowerShell build scripts.
- `LICENSE` — PolyForm Noncommercial License 1.0.0 (preserved verbatim from upstream).

## Experimental Research & Open Problem (Paused Track)

In addition to the Pure-Integer VRR path used for smooth daily delivery, this branch preserves the full **continuous fractional ratio scheduler** (`BUILD-HSF/HSF/src/fractional_fg.cpp`, `dfg_clamp_policy.h`, `pacing_policy.h`, `sub2_pacing_probe.h`, and `BUILD-Standalone/Standalone/src/fractional_fg.cpp`).

- **What works:** Stable continuous fractional target scheduling (`1.00x - 6.00x`), sub-2x activation/completion guards, and dynamic headroom tracking across both the ReShade add-on and standalone targets.
- **Open limitation (paused):** Hardware flip-meter testing on 4K 144 Hz OLED VRR confirmed that non-integer fractional cadence with 100% raw real-frame passthrough still exhibits inherent real-frame phase judder. Because of this physical trade-off, daily production use relies on Pure-Integer VRR + Reflex capping.
- **Contributions / ideas welcome:** This pure fractional cadence track is documented here as a paused research baseline—if you have ideas on smoother non-integer present pacing or distribution algorithms, feel free to fork or open a discussion.
- **Archived experimental source code:** The archived pure fractional cadence prototype is preserved as source-only on the [experimental/pure-fractional-cadence](https://github.com/Bish-Mikh/HSF/tree/experimental/pure-fractional-cadence) branch.
