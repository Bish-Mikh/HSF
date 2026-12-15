# HSF 0.12.0 — Pure-Integer VRR & Adaptive Frame Generation Research Fork

Noncommercial research fork built on top of **[Capt-Hunter/HSF](https://github.com/Capt-Hunter/HSF) v0.12.0**, solving practical pacing, latency, and VRR multiplier-switching flaws in native Dynamic Multi Frame Generation (DMFG), alongside clean-room contrast-adaptive bicubic post-processing, native UI protection, and a multi-proxy standalone loader.

> **Upstream Attribution & License**
>
> Required Notice: `Copyright (c) 2026 Capt-Hunter (https://github.com/Capt-Hunter/HSF)`
>
> Fork Modifications & Research Additions: `Copyright (c) 2026 Bishoy Mikhail (https://github.com/Bish-Mikh/HSF)`
>
> Licensed under the **PolyForm Noncommercial License 1.0.0** (see [`LICENSE`](LICENSE)).
> This repository contains **source code and build scripts only**. Pre-compiled binaries and proprietary third-party SDKs/libraries (such as NVIDIA Streamline SDK, DLSS-G, and Intel XeSS-FG) are intentionally excluded and must be obtained directly from their respective vendors to build.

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

## Base Version & Merged Research Features

Built on **HSF v0.12.0**, this branch (`v0.12.0-fractional-research`) integrates the following components across both the ReShade add-on (`BUILD-HSF/`) and standalone (`BUILD-Standalone/`) targets:

1. **Pure-Integer VRR Follower & Adaptive Pacing (`dfg_clamp_policy.h`, `fractional_fg.cpp`)**: VRR-aware `1x–6x` integer multiplier switching (`1.31 / 1.21` OLED `1x<->2x`, `50.3 / 54.2` `2x<->3x`, `36.9` `3x<->4x`), `3000 ms` `>= 3x` single-step down-dwell, Non-VRR fixed-refresh divisor locking, and indirect-display support.
2. **VRR-Only `Anti-Present-Stall Guard` (`sl_bring.cpp`, `fractional_fg.h/.cpp`)**: Pre-input sleep shifting for GPU-bound DXGI/DLSS-G `Present` stalls with automatic Non-VRR (`NonVrrActive()`) and indirect-display bypass.
3. **Unified Pure-Integer Overlays (`hsf_addon.cpp`, `monitor.cpp`, `overlay_integer_meter.h`)**: Clean `1X–6X` integer multiplier readouts without transient transition decimals.
4. **Clean-Room Contrast-Adaptive Bicubic v2 (`candidate_bicubic.cu`)**: Dynamic-resolution contrast-adaptive clamped bicubic candidate synthesis for interpolated frames.
5. **Clean-Room Native UI v2 + CAS-Lite (`native-ui/`)**: Dynamic-resolution static and motion-tracked HUD/UI protection kernels.
6. **Standalone Multi-Proxy Loader (`BUILD-Standalone/`)**: Proxy DLL entry points (`xinput1_3`, `xinput1_4`, `version`) sharing the core `dfg_clamp_policy.h` / `overlay_integer_meter.h` pacing pipeline with standalone parity fix (`uncapped_ratio_snap > 0.05`).

## Repository Layout

- `BUILD-HSF/` — ReShade add-on C++/CUDA/HLSL source, CMake configuration, and native UI kernels.
- `BUILD-Standalone/` — Standalone multi-proxy loader source and PowerShell build scripts.
- `LICENSE` — PolyForm Noncommercial License 1.0.0 (preserved verbatim from upstream).

## Experimental Research & Open Problem (Paused Track)

In addition to the Pure-Integer VRR path used for smooth daily delivery, this branch preserves the full **continuous fractional ratio scheduler** (`BUILD-HSF/HSF/src/fractional_fg.cpp`, `dfg_clamp_policy.h`, `pacing_policy.h`, `sub2_pacing_probe.h`, and `BUILD-Standalone/Standalone/src/fractional_fg.cpp`).

- **What works:** Stable continuous fractional target scheduling (`1.00x - 6.00x`), sub-2x activation/completion guards, and dynamic headroom tracking across both the ReShade add-on and standalone targets.
- **Open limitation (paused):** Hardware flip-meter testing on 4K 144 Hz OLED VRR confirmed that non-integer fractional cadence with 100% raw real-frame passthrough still exhibits inherent real-frame phase judder. Because of this physical trade-off, daily production use relies on Pure-Integer VRR + Reflex capping.
- **Contributions / ideas welcome:** This pure fractional cadence track is documented here as a paused research baseline—if you have ideas on smoother non-integer present pacing or distribution algorithms, feel free to fork or open a discussion.
- **Archived experimental source code:** The earlier HSF 0.10 pure fractional cadence prototype is preserved as source-only on the [experimental/0.10-pure-fractional-cadence](https://github.com/Bish-Mikh/HSF/tree/experimental/0.10-pure-fractional-cadence) branch.
