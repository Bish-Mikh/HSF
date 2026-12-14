#include <cuda_fp16.h>
#include <cuda_runtime.h>

using u8  = unsigned char;
using u32 = unsigned int;
using u64 = unsigned long long;

constexpr u64 kInvalidWarp = 0x7FFFFFFF7FFFFFFFULL;

// Exact 248-byte parameter block layout matching the vendor candidate blend stage.
// Passed verbatim without repacking so every handle, dimension, and flag stays intact.
struct alignas(8) RawCandidateArgs {
    u64 texA;           // +0
    u64 texB;           // +8
    u64 texAux;         // +16
    u64 warpB;          // +24  (used for texB -> surfCand1)
    u64 warpA;          // +32  (used for texA -> surfCand0)
    u64 texWeights;     // +40
    u8  pad48[64];      // +48..+111
    u32 mvecW;          // +112
    u32 mvecH;          // +116
    u32 outW;           // +120
    u32 outH;           // +124
    u8  hasHud;         // +128
    u8  pad129[7];      // +129..+135
    u64 texHudA;        // +136
    u64 texHudB;        // +144
    u64 surfCand0;      // +152
    u64 surfCand1;      // +160
    u8  pad168[80];     // +168..+247
};
static_assert(sizeof(RawCandidateArgs) == 248, "RawCandidateArgs must be 248 bytes");

__device__ __forceinline__ float HalfFromU16(unsigned short bits) {
    return __half2float(__ushort_as_half(bits));
}

// Velocity-adaptive depth & motion coherence check: keeps strict 2% depth edge guard
// while allowing smooth camera zoom/rotation velocity gradients (12% relative tolerance).
__device__ __forceinline__ bool WarpCoherent(u64 center, u64 neighbor, float invW, float invH) {
    if (neighbor == center) return true;
    if (neighbor == kInvalidWarp) return false;
    const float cDepth = __uint_as_float(static_cast<u32>(center >> 32));
    const float nDepth = __uint_as_float(static_cast<u32>(neighbor >> 32));
    const float allowance = fminf(cDepth, nDepth) * 0.02f;
    if (fabsf(nDepth - cDepth) > allowance) return false;

    const float cDx = HalfFromU16(static_cast<unsigned short>((center >> 16) & 0xFFFFu));
    const float nDx = HalfFromU16(static_cast<unsigned short>((neighbor >> 16) & 0xFFFFu));
    const float tolX = fmaxf(1.5f * invW, 0.12f * fabsf(cDx));
    if (fabsf(nDx - cDx) > tolX) return false;

    const float cDy = HalfFromU16(static_cast<unsigned short>(center & 0xFFFFu));
    const float nDy = HalfFromU16(static_cast<unsigned short>(neighbor & 0xFFFFu));
    const float tolY = fmaxf(1.5f * invH, 0.12f * fabsf(cDy));
    if (fabsf(nDy - cDy) > tolY) return false;

    return true;
}

__device__ __forceinline__ void CatmullRomWeights(float f, float w[4]) {
    const float f2 = f * f;
    const float f3 = f2 * f;
    w[0] = -0.5f * f + f2 - 0.5f * f3;
    w[1] = 1.0f - 2.5f * f2 + 1.5f * f3;
    w[2] = 0.5f * f + 2.0f * f2 - 1.5f * f3;
    w[3] = -0.5f * f2 + 0.5f * f3;
}

__device__ __forceinline__ float3 Tex2D(u64 tex, float u, float v) {
    float r, g, b, a;
    asm volatile("tex.2d.v4.f32.f32 {%0,%1,%2,%3}, [%4, {%5,%6}];"
                 : "=f"(r), "=f"(g), "=f"(b), "=f"(a)
                 : "l"(tex), "f"(u), "f"(v));
    (void)a;
    return make_float3(r, g, b);
}

__device__ __forceinline__ float4 Tex2D4(u64 tex, float u, float v) {
    float r, g, b, a;
    asm volatile("tex.2d.v4.f32.f32 {%0,%1,%2,%3}, [%4, {%5,%6}];"
                 : "=f"(r), "=f"(g), "=f"(b), "=f"(a)
                 : "l"(tex), "f"(u), "f"(v));
    return make_float4(r, g, b, a);
}

__device__ __forceinline__ float4 TexBase2D4(u64 tex, int x, int y) {
    float r, g, b, a;
    asm volatile("tex.base.2d.v4.f32.s32 {%0,%1,%2,%3}, [%4, {%5,%6}];"
                 : "=f"(r), "=f"(g), "=f"(b), "=f"(a)
                 : "l"(tex), "r"(x), "r"(y));
    return make_float4(r, g, b, a);
}

__device__ __forceinline__ float3 SampleAdaptiveBicubic(u64 tex, float u, float v, float outW, float outH,
                                                        float invW, float invH, u32 arMode, float3& outBilin) {
    const float px = u * outW - 0.5f;
    const float py = v * outH - 0.5f;
    const float ix = floorf(px);
    const float iy = floorf(py);
    const float fx = px - ix;
    const float fy = py - iy;

    float wx[4], wy[4];
    CatmullRomWeights(fx, wx);
    CatmullRomWeights(fy, wy);

    const float w12x = wx[1] + wx[2];
    const float w12y = wy[1] + wy[2];
    const float u0 = (ix - 0.5f) * invW;
    const float u12 = (ix + 0.5f + wx[2] / w12x) * invW;
    const float u3 = (ix + 2.5f) * invW;
    const float v0 = (iy - 0.5f) * invH;
    const float v12 = (iy + 0.5f + wy[2] / w12y) * invH;
    const float v3 = (iy + 2.5f) * invH;

    if (arMode == 0) {
        const float us[3] = {u0, u12, u3};
        const float vs[3] = {v0, v12, v3};
        const float kx[3] = {wx[0], w12x, wx[3]};
        const float ky[3] = {wy[0], w12y, wy[3]};

        float3 sum = make_float3(0.0f, 0.0f, 0.0f);
        #pragma unroll
        for (int j = 0; j < 3; ++j) {
            float3 row = make_float3(0.0f, 0.0f, 0.0f);
            #pragma unroll
            for (int i = 0; i < 3; ++i) {
                const float3 c = Tex2D(tex, us[i], vs[j]);
                row.x += kx[i] * c.x;
                row.y += kx[i] * c.y;
                row.z += kx[i] * c.z;
            }
            sum.x += ky[j] * row.x;
            sum.y += ky[j] * row.y;
            sum.z += ky[j] * row.z;
        }
        outBilin = sum;
        return sum;
    }

    const float u1 = (ix + 0.5f) * invW;
    const float u2 = (ix + 1.5f) * invW;
    const float v1 = (iy + 0.5f) * invH;
    const float v2 = (iy + 1.5f) * invH;

    const float3 c11 = Tex2D(tex, u1, v1);
    const float3 c21 = Tex2D(tex, u2, v1);
    const float3 c12 = Tex2D(tex, u1, v2);
    const float3 c22 = Tex2D(tex, u2, v2);
    const float bw00 = (1.0f - fx) * (1.0f - fy);
    const float bw10 = fx * (1.0f - fy);
    const float bw01 = (1.0f - fx) * fy;
    const float bw11 = fx * fy;
    outBilin = make_float3(
        bw00 * c11.x + bw10 * c21.x + bw01 * c12.x + bw11 * c22.x,
        bw00 * c11.y + bw10 * c21.y + bw01 * c12.y + bw11 * c22.y,
        bw00 * c11.z + bw10 * c21.z + bw01 * c12.z + bw11 * c22.z);

    const float3 topL = Tex2D(tex, u0, v0), topC = Tex2D(tex, u12, v0), topR = Tex2D(tex, u3, v0);
    const float3 midL = Tex2D(tex, u0, v12),                            midR = Tex2D(tex, u3, v12);
    const float3 botL = Tex2D(tex, u0, v3), botC = Tex2D(tex, u12, v3), botR = Tex2D(tex, u3, v3);

    float3 sum;
    sum.x = wy[0] * (wx[0] * topL.x + w12x * topC.x + wx[3] * topR.x) +
            w12y  * (wx[0] * midL.x                 + wx[3] * midR.x) +
            wy[1] * (wx[1] * c11.x  + wx[2] * c21.x) +
            wy[2] * (wx[1] * c12.x  + wx[2] * c22.x) +
            wy[3] * (wx[0] * botL.x + w12x * botC.x + wx[3] * botR.x);
    sum.y = wy[0] * (wx[0] * topL.y + w12x * topC.y + wx[3] * topR.y) +
            w12y  * (wx[0] * midL.y                 + wx[3] * midR.y) +
            wy[1] * (wx[1] * c11.y  + wx[2] * c21.y) +
            wy[2] * (wx[1] * c12.y  + wx[2] * c22.y) +
            wy[3] * (wx[0] * botL.y + w12x * botC.y + wx[3] * botR.y);
    sum.z = wy[0] * (wx[0] * topL.z + w12x * topC.z + wx[3] * topR.z) +
            w12y  * (wx[0] * midL.z                 + wx[3] * midR.z) +
            wy[1] * (wx[1] * c11.z  + wx[2] * c21.z) +
            wy[2] * (wx[1] * c12.z  + wx[2] * c22.z) +
            wy[3] * (wx[0] * botL.z + w12x * botC.z + wx[3] * botR.z);

    const float3 cmin = make_float3(
        fminf(fminf(c11.x, c21.x), fminf(c12.x, c22.x)),
        fminf(fminf(c11.y, c21.y), fminf(c12.y, c22.y)),
        fminf(fminf(c11.z, c21.z), fminf(c12.z, c22.z)));
    const float3 cmax = make_float3(
        fmaxf(fmaxf(c11.x, c21.x), fmaxf(c12.x, c22.x)),
        fmaxf(fmaxf(c11.y, c21.y), fmaxf(c12.y, c22.y)),
        fmaxf(fmaxf(c11.z, c21.z), fmaxf(c12.z, c22.z)));

    const float3 clamped = make_float3(
        fminf(fmaxf(sum.x, cmin.x), cmax.x),
        fminf(fmaxf(sum.y, cmin.y), cmax.y),
        fminf(fmaxf(sum.z, cmin.z), cmax.z));

    if (arMode == 1) return clamped;

    float3 rmin = cmin, rmax = cmax;
    const float3 outer[8] = {topL, topC, topR, midL, midR, botL, botC, botR};
    #pragma unroll
    for (int k = 0; k < 8; ++k) {
        rmin.x = fminf(rmin.x, outer[k].x); rmin.y = fminf(rmin.y, outer[k].y); rmin.z = fminf(rmin.z, outer[k].z);
        rmax.x = fmaxf(rmax.x, outer[k].x); rmax.y = fmaxf(rmax.y, outer[k].y); rmax.z = fmaxf(rmax.z, outer[k].z);
    }
    const float span = fmaxf(fmaxf(rmax.x - rmin.x, rmax.y - rmin.y), rmax.z - rmin.z);
    const float strength = fminf(fmaxf((span - 0.25f) / 0.20f, 0.0f), 1.0f);
    return make_float3(
        fmaxf(sum.x + strength * (clamped.x - sum.x), 0.0f),
        fmaxf(sum.y + strength * (clamped.y - sum.y), 0.0f),
        fmaxf(sum.z + strength * (clamped.z - sum.z), 0.0f));
}

__device__ __forceinline__ void RunSplitPathBicubic(const RawCandidateArgs& a, u32 arMode) {
    const u32 tid = threadIdx.y * blockDim.x + threadIdx.x;
    const u32 lane = tid & 31u;
    const u32 quadInBlock = tid >> 2;
    const u32 sub = tid & 3u;

    const int x = static_cast<int>(blockIdx.x) * 16 + static_cast<int>((quadInBlock & 7u) * 2u + (sub & 1u));
    const int y = static_cast<int>(blockIdx.y) * 16 + static_cast<int>((quadInBlock >> 3) * 2u + (sub >> 1));

    const bool inBounds = (x < static_cast<int>(a.outW)) && (y < static_cast<int>(a.outH));

    const float outWf = static_cast<float>(a.outW);
    const float outHf = static_cast<float>(a.outH);
    const float invW = 1.0f / outWf;
    const float invH = 1.0f / outHf;

    const float u = __saturatef((static_cast<float>(x) + 0.5f) * invW);
    const float v = __saturatef((static_cast<float>(y) + 0.5f) * invH);

    const float epsCoord = __uint_as_float(0x34000000u);
    const int mx = inBounds ? __float2int_rn(u * static_cast<float>(a.mvecW) - 0.5f - epsCoord) : -1;
    const int my = inBounds ? __float2int_rn(v * static_cast<float>(a.mvecH) - 0.5f - epsCoord) : -1;

    // 3x3 half-res mvec guard matches Catmull-Rom's exact +/-2 full-res pixel support.
    const bool validCell = inBounds && (mx >= 1) && (my >= 1) &&
                           (mx < static_cast<int>(a.mvecW) - 1) && (my < static_cast<int>(a.mvecH) - 1);

    const u64* warpA = reinterpret_cast<const u64*>(a.warpA);
    const u64* warpB = reinterpret_cast<const u64*>(a.warpB);
    const int centerIdx = validCell ? (my * static_cast<int>(a.mvecW) + mx) : 0;
    const u64 cA = validCell ? warpA[centerIdx] : kInvalidWarp;
    const u64 cB = validCell ? warpB[centerIdx] : kInvalidWarp;

    // Independent per-candidate coherence: preserves razor-sharp Bicubic on the
    // unoccluded candidate during fast-motion disocclusions and asymmetric Fractional phases.
    bool failA = !validCell || (cA == kInvalidWarp);
    bool failB = !validCell || (cB == kInvalidWarp);

    const u32 mask = __activemask();
    const u32 quadShift = lane & ~3u;
    const bool fullQuadActive = (((mask >> quadShift) & 0xFu) == 0xFu);
    const int baseCell = __shfl_sync(mask, centerIdx, static_cast<int>(quadShift));
    const bool sameCellInQuad = fullQuadActive && (((( __ballot_sync(mask, centerIdx == baseCell) >> quadShift) & 0xFu) == 0xFu));

    if (sameCellInQuad) {
        if (!failA || !failB) {
            static constexpr int kOffX[8] = {-1, 0, 1, -1, 1, -1, 0, 1};
            static constexpr int kOffY[8] = {-1, -1, -1, 0, 0, 1, 1, 1};
            #pragma unroll
            for (int item = static_cast<int>(sub); item < 8; item += 4) {
                const int nIdx = (my + kOffY[item]) * static_cast<int>(a.mvecW) + (mx + kOffX[item]);
                if (!failA && !WarpCoherent(cA, warpA[nIdx], invW, invH)) failA = true;
                if (!failB && !WarpCoherent(cB, warpB[nIdx], invW, invH)) failB = true;
            }
        }
        failA = (((__ballot_sync(mask, failA) >> quadShift) & 0xFu) != 0u);
        failB = (((__ballot_sync(mask, failB) >> quadShift) & 0xFu) != 0u);
    } else if (!failA || !failB) {
        #pragma unroll
        for (int dy = -1; dy <= 1; ++dy) {
            #pragma unroll
            for (int dx = -1; dx <= 1; ++dx) {
                if (dx == 0 && dy == 0) continue;
                const int nIdx = (my + dy) * static_cast<int>(a.mvecW) + (mx + dx);
                if (!failA && !WarpCoherent(cA, warpA[nIdx], invW, invH)) failA = true;
                if (!failB && !WarpCoherent(cB, warpB[nIdx], invW, invH)) failB = true;
            }
        }
    }

    if ((failA && failB) || !inBounds) return;

    const float uA = u + HalfFromU16(static_cast<unsigned short>((cA >> 16) & 0xFFFFu));
    const float vA = v + HalfFromU16(static_cast<unsigned short>(cA & 0xFFFFu));
    const float uB = u + HalfFromU16(static_cast<unsigned short>((cB >> 16) & 0xFFFFu));
    const float vB = v + HalfFromU16(static_cast<unsigned short>(cB & 0xFFFFu));

    const bool doA = !failA && (uA >= 2.0f * invW && uA <= 1.0f - 2.0f * invW && vA >= 2.0f * invH && vA <= 1.0f - 2.0f * invH);
    const bool doB = !failB && (uB >= 2.0f * invW && uB <= 1.0f - 2.0f * invW && vB >= 2.0f * invH && vB <= 1.0f - 2.0f * invH);
    if (!doA && !doB) return;

    const float4 weights = Tex2D4(a.texWeights, u, v);
    const float4 auxC = Tex2D4(a.texAux, u, v);
    float4 hudA = make_float4(0.0f, 0.0f, 0.0f, 0.0f);
    float4 hudB = make_float4(0.0f, 0.0f, 0.0f, 0.0f);
    float hudDiff = 0.0f;
    if (a.hasHud) {
        hudA = TexBase2D4(a.texHudA, x, y);
        hudB = TexBase2D4(a.texHudB, x, y);
        hudDiff = __saturatef((fabsf(hudA.x - hudB.x) + fabsf(hudA.y - hudB.y) + fabsf(hudA.z - hudB.z)) / 3.0f);
    }

    float3 bicubA = make_float3(0.0f, 0.0f, 0.0f), bilinA = make_float3(0.0f, 0.0f, 0.0f);
    float3 bicubB = make_float3(0.0f, 0.0f, 0.0f), bilinB = make_float3(0.0f, 0.0f, 0.0f);
    if (doA) bicubA = SampleAdaptiveBicubic(a.texA, uA, vA, outWf, outHf, invW, invH, arMode, bilinA);
    if (doB) bicubB = SampleAdaptiveBicubic(a.texB, uB, vB, outWf, outHf, invW, invH, arMode, bilinB);

    // Photometric Disagreement Gate (PhotoBil_15): when both paths are MV-coherent
    // yet A and B strongly disagree in color (RT reflections, glass refraction,
    // moving RT shadows, HDR speculars, or flashes), blend smoothly to zero-cost bilinear.
    if (doA && doB) {
        const float maxL = fmaxf(fmaxf(bicubA.x, fmaxf(bicubA.y, bicubA.z)),
                                 fmaxf(bicubB.x, fmaxf(bicubB.y, bicubB.z)));
        const float diff = fmaxf(fabsf(bicubA.x - bicubB.x),
                                 fmaxf(fabsf(bicubA.y - bicubB.y), fabsf(bicubA.z - bicubB.z)));
        const float relDiff = diff / fmaxf(0.25f, maxL);
        const float photoGate = __saturatef((relDiff - 0.15f) * 5.0f);
        if (photoGate > 0.0f) {
            bicubA.x += photoGate * (bilinA.x - bicubA.x);
            bicubA.y += photoGate * (bilinA.y - bicubA.y);
            bicubA.z += photoGate * (bilinA.z - bicubA.z);
            bicubB.x += photoGate * (bilinB.x - bicubB.x);
            bicubB.y += photoGate * (bilinB.y - bicubB.y);
            bicubB.z += photoGate * (bilinB.z - bicubB.z);
        }
    }

    if (doA) {
        const float4 origA = TexBase2D4(a.texA, x, y);
        const float4 auxA = Tex2D4(a.texAux, uA, vA);
        float4 s0;
        s0.x = origA.x + weights.x * (bicubA.x - origA.x);
        s0.y = origA.y + weights.x * (bicubA.y - origA.y);
        s0.z = origA.z + weights.x * (bicubA.z - origA.z);
        s0.w = auxC.x  + weights.x * (auxA.x   - auxC.x);
        if (a.hasHud) {
            const float invHudA = 1.0f - hudA.w;
            s0.x = s0.x * invHudA + hudA.x;
            s0.y = s0.y * invHudA + hudA.y;
            s0.z = s0.z * invHudA + hudA.z;
            if (hudA.w > epsCoord) s0.w = hudDiff;
        }
        asm volatile("sust.p.2d.v4.b32.zero [%0, {%1,%2}], {%3,%4,%5,%6};"
                     :: "l"(a.surfCand0), "r"(x), "r"(y),
                        "f"(s0.x), "f"(s0.y), "f"(s0.z), "f"(s0.w));
    }

    if (doB) {
        const float4 origB = TexBase2D4(a.texB, x, y);
        const float4 auxB = Tex2D4(a.texAux, uB, vB);
        float4 s1;
        s1.x = origB.x + weights.y * (bicubB.x - origB.x);
        s1.y = origB.y + weights.y * (bicubB.y - origB.y);
        s1.z = origB.z + weights.y * (bicubB.z - origB.z);
        s1.w = auxC.y  + weights.y * (auxB.y   - auxC.y);
        if (a.hasHud) {
            const float invHudB = 1.0f - hudB.w;
            s1.x = s1.x * invHudB + hudB.x;
            s1.y = s1.y * invHudB + hudB.y;
            s1.z = s1.z * invHudB + hudB.z;
            if (hudB.w > epsCoord) s1.w = hudDiff;
        }
        asm volatile("sust.p.2d.v4.b32.zero [%0, {%1,%2}], {%3,%4,%5,%6};"
                     :: "l"(a.surfCand1), "r"(x), "r"(y),
                        "f"(s1.x), "f"(s1.y), "f"(s1.z), "f"(s1.w));
    }
}
extern "C" __global__ __launch_bounds__(256) void HsfSplitPathBicubicPost(RawCandidateArgs a) {
    RunSplitPathBicubic(a, 2u);
}

#ifdef HSF_BENCHMARK_MODES
extern "C" __global__ __launch_bounds__(256) void HsfSplitPathBicubicBench(RawCandidateArgs a, u32 arMode) {
    RunSplitPathBicubic(a, arMode);
}
#endif
