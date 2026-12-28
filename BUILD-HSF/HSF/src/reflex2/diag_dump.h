#pragma once
// Phase 4.0 — One-shot 7-stage native HDR diagnostic capture (REAL + GEN1 + GEN2).
// Inactive (zero allocation, zero GPU commands) unless Reflex2DiagDump != 0 in HSF_Standalone.ini.
// mode=1: F8 hotkey captures 1 group (REAL + GEN1 + GEN2) per press.
// mode=2: auto-captures 1 group after 180 valid gameplay frames (excludes menus/loading/braked/cam_bad).
// All outputs saved strictly on D:\HSF-0.13-Dev\diag-dumps\.
#include <d3d12.h>
#include <wrl/client.h>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <windows.h>

namespace hsf::reflex2::diag {

using Microsoft::WRL::ComPtr;

enum Stage : int {
    S_ORIG_HUDLESS = 0,
    S_GAME_COLOR   = 1,
    S_HUD_MASK     = 2,
    S_LATEWARP_IN  = 3,
    S_LATEWARP_OUT = 4,
    S_POST_CARRY   = 5,
    S_FINAL_COMP   = 6,
    S_COUNT        = 7
};

inline const char* stage_name(int s) {
    static const char* kNames[S_COUNT] = {
        "01_orig_hudless", "02_game_color", "03_hud_mask",
        "04_latewarp_in", "05_latewarp_out", "06_post_carry", "07_final_comp"
    };
    return (s >= 0 && s < S_COUNT) ? kNames[s] : "unknown";
}

struct FrameMeta {
    uint64_t frame = 0;
    uint32_t present_index = 0;
    uint32_t sl_index = 0;
    int hud_match = 0;
    uint32_t mask_index = 0;
    uint32_t mask_slot = 0;
    bool native_ui = false;
    bool valid_gameplay = false;
    bool generated = false;
    int place = 0;
    float fg_t = 1.0f;
};

struct StageCap {
    ComPtr<ID3D12Resource> rb;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
    uint64_t bytes = 0;
    DXGI_FORMAT fmt = DXGI_FORMAT_UNKNOWN;
    bool recorded = false;
};

struct State {
    bool armed = false;                // waiting for REAL (place == 0) to start capturing 3 frames
    bool active = false;               // currently capturing a 3-frame group (REAL, GEN1, GEN2)
    int captured_in_group = 0;         // 0..3
    uint64_t valid_gameplay_seen = 0;  // counts ONLY valid gameplay frames (excludes menus/loading)
    bool auto_triggered = false;
    bool frame_recording = false;
    std::string dir;
    uint32_t group_present_index = 0;
    uint64_t group_real_frame = 0;
    FrameMeta cur{};
    StageCap caps[S_COUNT];

    void reset_buffers() {
        for (auto& c : caps) {
            c.rb.Reset();
            c.bytes = 0;
            c.recorded = false;
        }
    }

    bool begin_frame(int mode, const FrameMeta& fm) {
        frame_recording = false;
        if (mode <= 0) return false;
        if (fm.valid_gameplay) ++valid_gameplay_seen;
        if (!armed && !active) {
            bool trigger = false;
            if (mode == 1 && (GetAsyncKeyState(VK_F8) & 1)) trigger = true;
            if (mode == 2 && !auto_triggered && fm.valid_gameplay && valid_gameplay_seen >= 180) {
                trigger = true;
                auto_triggered = true;
            }
            if (trigger) {
                armed = true;
                captured_in_group = 0;
                SYSTEMTIME st{};
                GetLocalTime(&st);
                char buf[256];
                CreateDirectoryA("D:\\HSF-0.13-Dev", nullptr);
                CreateDirectoryA("D:\\HSF-0.13-Dev\\diag-dumps", nullptr);
                std::snprintf(buf, sizeof(buf), "D:\\HSF-0.13-Dev\\diag-dumps\\cap_%04u%02u%02u_%02u%02u%02u",
                              st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
                CreateDirectoryA(buf, nullptr);
                dir = buf;
            }
        }
        if (armed && fm.valid_gameplay && fm.place == 0) {
            armed = false;
            active = true;
            captured_in_group = 0;
            group_present_index = fm.present_index;
            group_real_frame = fm.frame;
        }
        if (!active) return false;
        for (auto& c : caps) c.recorded = false;
        cur = fm;
        frame_recording = true;
        return true;
    }

    void record_stage(ID3D12Device* dev, ID3D12GraphicsCommandList* L, int st, ID3D12Resource* res, D3D12_RESOURCE_STATES cur_state) {
        if (!frame_recording || !dev || !L || !res || st < 0 || st >= S_COUNT) return;
        D3D12_RESOURCE_DESC d = res->GetDesc();
        if (d.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D) return;
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
        UINT num_rows = 0;
        UINT64 row_bytes = 0, total_bytes = 0;
        dev->GetCopyableFootprints(&d, 0, 1, 0, &fp, &num_rows, &row_bytes, &total_bytes);
        if (!total_bytes) return;
        StageCap& c = caps[st];
        if (!c.rb || c.bytes < total_bytes) {
            c.rb.Reset();
            D3D12_HEAP_PROPERTIES hp{};
            hp.Type = D3D12_HEAP_TYPE_READBACK;
            D3D12_RESOURCE_DESC bd{};
            bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            bd.Width = total_bytes;
            bd.Height = 1;
            bd.DepthOrArraySize = 1;
            bd.MipLevels = 1;
            bd.SampleDesc.Count = 1;
            bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&c.rb))))
                return;
            c.bytes = total_bytes;
        }
        c.fp = fp;
        c.fmt = d.Format;
        if (cur_state != D3D12_RESOURCE_STATE_COPY_SOURCE) {
            D3D12_RESOURCE_BARRIER b{};
            b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            b.Transition.pResource = res;
            b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            b.Transition.StateBefore = cur_state;
            b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
            L->ResourceBarrier(1, &b);
        }
        D3D12_TEXTURE_COPY_LOCATION dst{}, src{};
        dst.pResource = c.rb.Get();
        dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        dst.PlacedFootprint = fp;
        src.pResource = res;
        src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        src.SubresourceIndex = 0;
        L->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        if (cur_state != D3D12_RESOURCE_STATE_COPY_SOURCE) {
            D3D12_RESOURCE_BARRIER b{};
            b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            b.Transition.pResource = res;
            b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
            b.Transition.StateAfter = cur_state;
            L->ResourceBarrier(1, &b);
        }
        c.recorded = true;
    }

    void flush_frame(float angle_deg, float test_yaw_deg, int route, bool clean) {
        if (!frame_recording) return;
        frame_recording = false;
        const char* tag = !cur.generated ? "REAL" : (cur.place == 1 ? "GEN1" : (cur.place == 2 ? "GEN2" : "GENX"));
        const bool same_group = (cur.present_index == group_present_index);
        const uint32_t hudless_age = cur.present_index - cur.sl_index;
        const uint32_t mask_age = cur.present_index - cur.mask_index;
        char meta_path[320];
        std::snprintf(meta_path, sizeof(meta_path), "%s\\%d_%s_meta.json", dir.c_str(), captured_in_group, tag);
        FILE* mf = nullptr;
        fopen_s(&mf, meta_path, "wb");
        if (mf) {
            std::fprintf(mf,
                "{\n"
                "  \"index\": %d,\n"
                "  \"tag\": \"%s\",\n"
                "  \"frame\": %llu,\n"
                "  \"group_real_frame\": %llu,\n"
                "  \"group_present_index\": %u,\n"
                "  \"present_index\": %u,\n"
                "  \"same_group\": %s,\n"
                "  \"sl_index\": %u,\n"
                "  \"hud_match\": %d,\n"
                "  \"hudless_age_groups\": %u,\n"
                "  \"mask_index\": %u,\n"
                "  \"mask_age_groups\": %u,\n"
                "  \"mask_slot\": %u,\n"
                "  \"native_ui\": %s,\n"
                "  \"valid_gameplay\": %s,\n"
                "  \"generated\": %s,\n"
                "  \"place\": %d,\n"
                "  \"fg_t\": %.4f,\n"
                "  \"angle_deg\": %.4f,\n"
                "  \"test_yaw_deg\": %.4f,\n"
                "  \"route\": %d,\n"
                "  \"clean\": %s,\n"
                "  \"fp16_encoding\": \"PQ_ST2084_0_1\",\n"
                "  \"stages\": [\n",
                captured_in_group, tag,
                (unsigned long long)cur.frame, (unsigned long long)group_real_frame,
                group_present_index, cur.present_index, same_group ? "true" : "false",
                cur.sl_index, cur.hud_match, hudless_age,
                cur.mask_index, mask_age, cur.mask_slot, cur.native_ui ? "true" : "false",
                cur.valid_gameplay ? "true" : "false", cur.generated ? "true" : "false",
                cur.place, double(cur.fg_t), double(angle_deg), double(test_yaw_deg),
                route, clean ? "true" : "false");
        }
        bool first = true;
        for (int s = 0; s < S_COUNT; ++s) {
            const StageCap& c = caps[s];
            if (!c.recorded || !c.rb) continue;
            char bin_path[320];
            std::snprintf(bin_path, sizeof(bin_path), "%s\\%d_%s_%s.bin", dir.c_str(), captured_in_group, tag, stage_name(s));
            void* ptr = nullptr;
            D3D12_RANGE rr{0, SIZE_T(c.bytes)};
            if (SUCCEEDED(c.rb->Map(0, &rr, &ptr)) && ptr) {
                FILE* bf = nullptr;
                fopen_s(&bf, bin_path, "wb");
                if (bf) {
                    std::fwrite(ptr, 1, SIZE_T(c.bytes), bf);
                    std::fclose(bf);
                }
                D3D12_RANGE none{0, 0};
                c.rb->Unmap(0, &none);
            }
            if (mf) {
                std::fprintf(mf, "%s    {\"stage\": \"%s\", \"file\": \"%d_%s_%s.bin\", \"width\": %u, \"height\": %u, \"row_pitch\": %u, \"dxgi_format\": %u}",
                             first ? "" : ",\n", stage_name(s), captured_in_group, tag, stage_name(s),
                             c.fp.Footprint.Width, c.fp.Footprint.Height, c.fp.Footprint.RowPitch, unsigned(c.fmt));
                first = false;
            }
        }
        if (mf) {
            std::fprintf(mf, "\n  ]\n}\n");
            std::fclose(mf);
        }
        ++captured_in_group;
        if (captured_in_group >= 3) {
            active = false;
            reset_buffers();
        }
    }
};

}  // namespace hsf::reflex2::diag
