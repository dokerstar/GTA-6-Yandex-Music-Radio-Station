// ym_cover_art.hpp -- Dynamic track cover art on the GTA VI radio wheel.
// Retargets Custom's loaded wheel texture view descriptor (+0x18) to a 256x256 RGBA8
// texture created via the game's texture thunk, with instant fallback to the original
// station logo when paused, when artwork is missing, or when cover_art_on_wheel=0.
// GTA VI 1.0.2.1 wheel texture layout & view-retargeting technique based on
// Yuskay0/VK-Music-GTA-VI (MIT).
#pragma once

#include <windows.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <memory>
#include <vector>

#include "cover_art.hpp"
#include "wheel_inject.hpp"
#include "wheel_probe.hpp"

namespace ym {

class WheelCoverArt {
public:
    static constexpr int kSide = 256;
    static constexpr size_t kPixels = static_cast<size_t>(kSide) * kSide * 4;
    static constexpr size_t kMaxCovers = 16; // 4 MiB LRU pixel cache
    static constexpr uint64_t kSwapIntervalMs = 250;

    void start(fm::LogFn log) {
        log_ = log;
        base_ = reinterpret_cast<uintptr_t>(fm::find_game_base());
        checked_ = false;
        supported_ = false;
    }

    void set_enabled(bool enabled) {
        enabled_ = enabled;
        if (!enabled_) restore_original();
    }

    // Called from on_tick (game thread). Pass the active CoverImage when playing on Custom,
    // or nullptr when paused / no cover / not on Custom to restore the default station logo.
    void tick(const std::shared_ptr<const fm::CoverImage>& cover) {
        if (!base_) base_ = reinterpret_cast<uintptr_t>(fm::find_game_base());
        if (!base_) return;
        if (!enabled_ || !cover || cover->w <= 0 || cover->h <= 0 ||
            cover->rgba.size() < static_cast<size_t>(cover->w) * cover->h * 4) {
            restore_original();
            return;
        }
        if (!verify_game()) return;

        const ULONGLONG now = GetTickCount64();
        if (now < next_swap_ms_) return;

        uintptr_t slot_tex = 0, view = 0;
        uint64_t icon_key = 0;
        if (!locate_custom_view(icon_key, slot_tex, view)) return;

        // Track original descriptor record; re-track cleanly if the game reloaded the texture.
        if (slot_tex != tracked_tex_ || view != tracked_view_) {
            const uintptr_t cur_rec = read_uptr(view + 0x18);
            if (!cur_rec) return;
            tracked_tex_ = slot_tex;
            tracked_view_ = view;
            orig_record_ = cur_rec;
            last_written_ = cur_rec;
            shown_hash_ = 0;
        }

        // Guard: if something else modified the view record, back off and don't touch it.
        const uintptr_t cur_rec = read_uptr(tracked_view_ + 0x18);
        if (cur_rec != last_written_) {
            tracked_tex_ = 0;
            tracked_view_ = 0;
            orig_record_ = 0;
            last_written_ = 0;
            shown_hash_ = 0;
            return;
        }

        const uint64_t h = hash_cover(*cover);
        if (h == shown_hash_) return;

        next_swap_ms_ = now + kSwapIntervalMs;
        const uintptr_t rec = get_or_create_cover_record(h, *cover, icon_key);
        if (!rec) return;

        if (write_uptr(tracked_view_ + 0x18, rec)) {
            last_written_ = rec;
            shown_hash_ = h;
        }
    }

    void stop() {
        restore_original();
        tracked_tex_ = 0;
        tracked_view_ = 0;
        orig_record_ = 0;
        last_written_ = 0;
        shown_hash_ = 0;
    }

private:
    // GTA VI 1.0.2.1 RVAs (verified against Yuskay0/VK-Music-GTA-VI)
    static constexpr uintptr_t kRadioPtrRva  = 0x0AB5CDF8;
    static constexpr uintptr_t kRadioVtRva   = 0x061DA110;
    static constexpr uintptr_t kLookupFnRva  = 0x04F66960;
    static constexpr uintptr_t kTexCreateRva = 0x05204E60;
    static constexpr uintptr_t kMipSlotsRva  = 0x09C3E108;
    static constexpr uint32_t  kTabOff       = 0x8;
    static constexpr uint32_t  kTabCntOff    = 0x10;

    struct CoverSlot {
        uint64_t hash = 0;
        uint8_t* pixels = nullptr;
        uintptr_t tex = 0;
        uintptr_t record = 0;
        uint64_t used = 0;
    };

    static uintptr_t read_uptr(uintptr_t addr) {
        if (addr < 0x10000) return 0;
        uintptr_t v = 0;
        std::memcpy(&v, reinterpret_cast<const void*>(addr), sizeof(v));
        return v;
    }
    static uint32_t read_u32(uintptr_t addr) {
        if (addr < 0x10000) return 0;
        uint32_t v = 0;
        std::memcpy(&v, reinterpret_cast<const void*>(addr), sizeof(v));
        return v;
    }
    static uint16_t read_u16(uintptr_t addr) {
        if (addr < 0x10000) return 0;
        uint16_t v = 0;
        std::memcpy(&v, reinterpret_cast<const void*>(addr), sizeof(v));
        return v;
    }
    static uint8_t read_u8(uintptr_t addr) {
        if (addr < 0x10000) return 0;
        return *reinterpret_cast<const uint8_t*>(addr);
    }
    static bool write_uptr(uintptr_t addr, uintptr_t v) {
        if (addr < 0x10000) return false;
        std::memcpy(reinterpret_cast<void*>(addr), &v, sizeof(v));
        return true;
    }

    bool verify_game() {
        if (checked_) return supported_;
        checked_ = true;
        // Verify lookup prologue: 56 48 83 EC 20 (push rsi; sub rsp, 0x20)
        const uint8_t* p = reinterpret_cast<const uint8_t*>(base_ + kLookupFnRva);
        static constexpr uint8_t kPro[5] = {0x56, 0x48, 0x83, 0xEC, 0x20};
        if (std::memcmp(p, kPro, sizeof(kPro)) != 0) {
            if (log_) log_("ym-cover: game build mismatch (lookup prologue); wheel cover art disabled");
            supported_ = false;
            return false;
        }
        supported_ = true;
        return true;
    }

    bool locate_custom_view(uint64_t& out_key, uintptr_t& out_tex, uintptr_t& out_view) {
        const uintptr_t radio = read_uptr(base_ + kRadioPtrRva);
        if (!radio || read_uptr(radio) != base_ + kRadioVtRva) return false;
        const uintptr_t slots = read_uptr(base_ + kMipSlotsRva);
        if (!slots) return false;

        const uintptr_t tab = read_uptr(radio + kTabOff);
        const uint16_t cnt = read_u16(radio + kTabCntOff);
        if (!tab || cnt == 0 || cnt > 256) return false;

        uint64_t key = 0;
        for (uint16_t i = 0; i < cnt; ++i) {
            const uintptr_t row = tab + static_cast<uintptr_t>(i) * 0x18;
            if (read_u32(row) == fm::kCustomHash) {
                key = static_cast<uint64_t>(read_uptr(row + 8));
                break;
            }
        }
        if (!key) return false;

        using LookupFn = uint64_t(__fastcall*)(uint64_t, uint64_t);
        const auto fn = reinterpret_cast<LookupFn>(base_ + kLookupFnRva);
        const uintptr_t entry = static_cast<uintptr_t>(fn(key, 0));
        if (!entry) return false;

        const uint16_t mip_idx = read_u16(entry + 6);
        if (!mip_idx) return false;

        const uintptr_t slot = slots + 16ull * mip_idx;
        const uintptr_t tex = read_uptr(slot);
        if (!tex) return false;
        if (read_u8(slot + 0xC) == 0 || read_u8(slot + 0xE) == 0) return false; // not resident yet

        const uintptr_t view = read_uptr(tex + 0x28);
        if (!view) return false;

        out_key = key;
        out_tex = tex;
        out_view = view;
        return true;
    }

    void restore_original() {
        if (tracked_view_ && orig_record_ && last_written_ != orig_record_) {
            if (read_uptr(tracked_view_ + 0x18) == last_written_) {
                if (write_uptr(tracked_view_ + 0x18, orig_record_)) {
                    last_written_ = orig_record_;
                }
            }
        }
        shown_hash_ = 0;
    }

    static uint64_t hash_cover(const fm::CoverImage& img) {
        uint64_t h = 0xcbf29ce484222325ull;
        auto mix = [&](uint64_t v) { h ^= v; h *= 0x100000001b3ull; };
        mix(static_cast<uint64_t>(img.w));
        mix(static_cast<uint64_t>(img.h));
        const size_t n = img.rgba.size();
        const size_t step = std::max<size_t>(1, n / 2048);
        for (size_t i = 0; i < n; i += step) mix(img.rgba[i]);
        return h ? h : 1;
    }

    // Center-crop and bilinear-resample arbitrary CoverImage into 256x256 opaque RGBA8.
    static void render_256_rgba(const fm::CoverImage& src, uint8_t* dst) {
        const int sw = src.w;
        const int sh = src.h;
        const int crop = std::min(sw, sh);
        const int ox = (sw - crop) / 2;
        const int oy = (sh - crop) / 2;
        const uint8_t* sp = src.rgba.data();

        for (int y = 0; y < kSide; ++y) {
            const float fy = static_cast<float>(oy) + (static_cast<float>(y) + 0.5f) * static_cast<float>(crop) / static_cast<float>(kSide) - 0.5f;
            const int y0 = std::clamp(static_cast<int>(std::floor(fy)), 0, sh - 1);
            const int y1 = std::min(y0 + 1, sh - 1);
            const float wy = std::clamp(fy - static_cast<float>(y0), 0.0f, 1.0f);

            for (int x = 0; x < kSide; ++x) {
                const float fx = static_cast<float>(ox) + (static_cast<float>(x) + 0.5f) * static_cast<float>(crop) / static_cast<float>(kSide) - 0.5f;
                const int x0 = std::clamp(static_cast<int>(std::floor(fx)), 0, sw - 1);
                const int x1 = std::min(x0 + 1, sw - 1);
                const float wx = std::clamp(fx - static_cast<float>(x0), 0.0f, 1.0f);

                const uint8_t* p00 = sp + (static_cast<size_t>(y0) * sw + x0) * 4;
                const uint8_t* p10 = sp + (static_cast<size_t>(y0) * sw + x1) * 4;
                const uint8_t* p01 = sp + (static_cast<size_t>(y1) * sw + x0) * 4;
                const uint8_t* p11 = sp + (static_cast<size_t>(y1) * sw + x1) * 4;

                uint8_t* d = dst + (static_cast<size_t>(y) * kSide + x) * 4;
                for (int c = 0; c < 3; ++c) {
                    const float top = p00[c] * (1.0f - wx) + p10[c] * wx;
                    const float bot = p01[c] * (1.0f - wx) + p11[c] * wx;
                    const float val = top * (1.0f - wy) + bot * wy;
                    d[c] = static_cast<uint8_t>(std::clamp(static_cast<int>(val + 0.5f), 0, 255));
                }
                d[3] = 255;
            }
        }
    }

    uintptr_t create_texture_over(uint8_t* buf, uint64_t owner_key) {
        // 256x256 R8G8B8A8_UNORM (0x1C), linear layout (swizzle 0), padded to 256 bytes for safety.
        alignas(16) uint8_t desc[256] = {};
        static constexpr uint8_t kDesc[16] = {
            0x00, 0x01, 0x00, 0x01, 0x01, 0x00, 0x01, 0x1C,
            0x00, 0x00, 0x01, 0x00, 0x40, 0x00, 0x00, 0x00
        };
        std::memcpy(desc, kDesc, sizeof(kDesc));

        alignas(16) uint8_t placement[256] = {};
        const uint64_t ptr_u64 = reinterpret_cast<uint64_t>(buf);
        const uint64_t len_u64 = static_cast<uint64_t>(kPixels);
        std::memcpy(placement + 0x10, &ptr_u64, 8);
        std::memcpy(placement + 0x18, &len_u64, 8);

        alignas(16) uint8_t clear_buf[256] = {};

        using CreateFn = uint64_t(__fastcall*)(uint64_t, uint64_t, uint64_t, uint64_t,
                                               uint64_t, uint64_t, uint64_t, uint64_t,
                                               uint64_t, uint64_t);
        const auto fn = reinterpret_cast<CreateFn>(base_ + kTexCreateRva);
        const uintptr_t tex = static_cast<uintptr_t>(fn(
            owner_key,
            reinterpret_cast<uint64_t>(desc),
            1, 2,
            reinterpret_cast<uint64_t>(placement),
            8, 0,
            reinterpret_cast<uint64_t>(clear_buf),
            0, 0));
        return tex;
    }

    uintptr_t get_or_create_cover_record(uint64_t hash, const fm::CoverImage& img, uint64_t owner_key) {
        ++uses_;
        for (auto& c : cache_) {
            if (c.hash == hash && c.record != 0) {
                c.used = uses_;
                return c.record;
            }
        }

        size_t idx = cache_.size();
        for (size_t i = 0; i < cache_.size(); ++i) {
            if (cache_[i].record == 0) { idx = i; break; }
        }
        if (idx == cache_.size()) {
            if (cache_.size() < kMaxCovers) {
                auto* mem = static_cast<uint8_t*>(VirtualAlloc(nullptr, kPixels, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
                if (!mem) return 0;
                cache_.push_back(CoverSlot{0, mem, 0, 0, 0});
                idx = cache_.size() - 1;
            } else {
                // Evict least-recently-used slot that is not currently shown.
                uint64_t best_used = UINT64_MAX;
                size_t best_i = 0;
                bool found = false;
                for (size_t i = 0; i < cache_.size(); ++i) {
                    if (cache_[i].record == last_written_) continue;
                    if (cache_[i].used < best_used) {
                        best_used = cache_[i].used;
                        best_i = i;
                        found = true;
                    }
                }
                if (!found) return 0;
                idx = best_i;
            }
        }

        auto& slot = cache_[idx];
        slot.hash = 0;
        slot.tex = 0;
        slot.record = 0;

        render_256_rgba(img, slot.pixels);
        const uintptr_t tex = create_texture_over(slot.pixels, owner_key);
        if (!tex) return 0;
        const uintptr_t view = read_uptr(tex + 0x28);
        const uintptr_t rec = view ? read_uptr(view + 0x18) : 0;
        if (!rec) return 0;

        slot.hash = hash;
        slot.tex = tex;
        slot.record = rec;
        slot.used = uses_;
        if (log_) log_("ym-cover: wheel cover texture ready (%dx%d -> 256x256)", img.w, img.h);
        return rec;
    }

    fm::LogFn log_ = nullptr;
    uintptr_t base_ = 0;
    bool checked_ = false;
    bool supported_ = false;
    bool enabled_ = true;
    uintptr_t tracked_tex_ = 0;
    uintptr_t tracked_view_ = 0;
    uintptr_t orig_record_ = 0;
    uintptr_t last_written_ = 0;
    uint64_t shown_hash_ = 0;
    ULONGLONG next_swap_ms_ = 0;
    uint64_t uses_ = 0;
    std::vector<CoverSlot> cache_;
};

} // namespace ym
