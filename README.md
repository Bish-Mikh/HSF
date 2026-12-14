# HSF 0.12.0 â€” Fractional & Adaptive Frame Generation Research Fork

Noncommercial research fork built on top of **[Capt-Hunter/HSF](https://github.com/Capt-Hunter/HSF) v0.12.0**, exploring continuous dynamic fractional frame generation, sub-2x pacing policies, clean-room contrast-adaptive bicubic post-processing, native UI protection, and a multi-proxy standalone loader.

> **Upstream Attribution & License**
>
> Required Notice: `Copyright (c) 2026 Capt-Hunter (https://github.com/Capt-Hunter/HSF)`
>
> Fork Modifications & Research Additions: `Copyright (c) 2026 Bishoy Mikhail (https://github.com/Bish-Mikh/HSF)`
>
> Licensed under the **PolyForm Noncommercial License 1.0.0** (see [`LICENSE`](LICENSE)).
> This repository contains **source code and build scripts only**. Pre-compiled binaries and proprietary third-party SDKs/libraries (such as NVIDIA Streamline SDK, DLSS-G, and Intel XeSS-FG) are intentionally excluded and must be obtained directly from their respective vendors to build.

## Base Version & Merged Research Features

Built on **HSF v0.12.0**, this branch (`v0.12.0-fractional-research`) integrates and documents the following research components across both the ReShade add-on (`BUILD-HSF/`) and standalone (`BUILD-Standalone/`) targets:

1. **Continuous Dynamic Fractional Frame Generation (`1.00x - 6.00x`)**: Sub-2x activation/completion guards, `DfgClamp` policy (`dfg_clamp_policy.h`, `fractional_fg.cpp`), and fractional pacing probes (`sub2_pacing_probe.h`, `pacing_policy.h`).
2. **Smart Upper-Edge Integer Snap & VRR Pacing**: Hardware flip alignment, native Reflex VRR capping, downward headroom unsnap, and `Sub2PacingProbe` / render pacing recovery tuning.
3. **Clean-Room Contrast-Adaptive Bicubic v2 (`candidate_bicubic.cu`)**: Dynamic-resolution contrast-adaptive clamped bicubic candidate synthesis for interpolated frames.
4. **Clean-Room Native UI v2 + CAS-Lite (`native-ui/`)**: Dynamic-resolution static and motion-tracked HUD/UI protection kernels.
5. **Standalone Multi-Proxy Loader (`BUILD-Standalone/`)**: Proxy DLL entry points (`xinput1_3`, `xinput1_4`, `version`) sharing the core HSF fractional/pacing pipeline, with standalone parity fix (`uncapped_ratio_snap > 0.05` synchronized in `BUILD-Standalone/Standalone/src/fractional_fg.cpp`).

## Repository Layout

- `BUILD-HSF/` â€” ReShade add-on C++/CUDA/HLSL source, CMake configuration, and native UI kernels.
- `BUILD-Standalone/` â€” Standalone multi-proxy loader source and PowerShell build scripts.
- `LICENSE` â€” PolyForm Noncommercial License 1.0.0 (preserved verbatim from upstream).

## Experimental Research & Open Problem (Paused Track)

In addition to the Smart Upper-Edge Integer Snap path used for smooth daily VRR delivery, this branch preserves the full **continuous fractional ratio scheduler** (`BUILD-HSF/HSF/src/fractional_fg.cpp`, `dfg_clamp_policy.h`, `pacing_policy.h`, `sub2_pacing_probe.h`, and `BUILD-Standalone/Standalone/src/fractional_fg.cpp`).

- **What works:** Stable continuous fractional target scheduling (`1.00x - 6.00x`), sub-2x activation/completion guards, and dynamic headroom tracking across both the ReShade add-on and standalone targets.
- **Open limitation (paused):** Under pure non-integer fractional cadence distribution, frame delivery is functionally stable but does not achieve 100% glass-smooth visual fluidity due to inherent non-integer interval distribution jitter. Because of this trade-off, daily use pivots to Smart Upper-Edge Integer Snap + Reflex VRR capping.
- **Contributions / ideas welcome:** This pure fractional cadence track is documented here as a paused research baseline—if you have ideas on smoother non-integer present pacing or distribution algorithms, feel free to fork or open a discussion.
- **Archived experimental source code:** The earlier HSF 0.10 pure fractional cadence prototype is preserved as source-only on the [experimental/0.10-pure-fractional-cadence](https://github.com/Bish-Mikh/HSF/tree/experimental/0.10-pure-fractional-cadence) branch.
