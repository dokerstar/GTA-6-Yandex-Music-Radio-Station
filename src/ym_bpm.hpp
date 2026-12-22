// ym_bpm.hpp -- Real-time BPM feed to GTA VI for in-car character head-bobbing animations.
// Hooks the 12 dance-only radio stream query call sites (never touching audio decoding or
// real_station.cpp) and supplies a dance-only stream struct carrying the live BPM (+0x360)
// and beat phase (+0x364) measured by ym_audio_dsp.hpp.
// GTA VI 1.0.2.1 dance stream layout & call sites based on Yuskay0/VK-Music-GTA-VI (MIT).
#pragma once

#include <windows.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>

#include "radio_engine.hpp"
#include "wheel_inject.hpp"
#include "wheel_probe.hpp"
#include "ym_audio_dsp.hpp"

namespace ym {

namespace detail {

inline constexpr uintptr_t kGlobalRva        = 0x0AB5CDF8;
inline constexpr uintptr_t kVtableRva        = 0x061DA110;
inline constexpr uintptr_t kCurStationOff    = 0x0F60;
inline constexpr uintptr_t kRadioOnOff       = 0x1000;
inline constexpr uintptr_t kFnStreamFor      = 0x01775AB0;
inline constexpr uintptr_t kFnStationFor     = 0x05103010;
inline constexpr uintptr_t kFnStationStream  = 0x05103000;

inline constexpr std::array<uintptr_t, 10> kSites = {
    0x1775609, 0x1775912, 0x4330683, 0x20C4BDC, 0x20C4D0C,
    0x245DB60, 0x433081E, 0x4331A6B, 0x4342EBF, 0x43E2D25
};
inline constexpr std::array<uintptr_t, 2> kDirect = {
    0x0FBBB52, 0x08DC1DD
};

inline constexpr size_t kOMeta     = 0x380;
inline constexpr size_t kOSections = 0x3A0;
inline constexpr size_t kOBeats    = 0x3C0;
inline constexpr size_t kOTime     = 0x3E0;
inline constexpr size_t kOVtable   = 0x400;
inline constexpr size_t kNVt       = 64;
inline constexpr size_t kORet0     = 0x600;
inline constexpr size_t kOTimeFn   = 0x610;
inline constexpr size_t kOThunk    = 0x620;
inline constexpr size_t kOThunk2   = 0x640;

inline std::atomic<uintptr_t> g_base{0};
inline std::atomic<uintptr_t> g_page{0};
inline std::atomic<uint32_t>  g_mask{0};
inline std::atomic<bool>      g_playing{false};
inline std::atomic<bool>      g_enabled{true};
inline std::atomic<double>    g_t0_s{0.0};
inline std::atomic<bool>      g_gave_up{false};
inline double                 g_qpf_inv = 0.0;

inline double qpc_now_s() {
    LARGE_INTEGER c{};
    QueryPerformanceCounter(&c);
    return static_cast<double>(c.QuadPart) * g_qpf_inv;
}

inline uintptr_t read_uptr(uintptr_t a) {
    if (a < 0x10000) return 0;
    uintptr_t v = 0;
    std::memcpy(&v, reinterpret_cast<const void*>(a), sizeof(v));
    return v;
}

inline void write_u32(uintptr_t a, uint32_t v) { std::memcpy(reinterpret_cast<void*>(a), &v, 4); }
inline void write_u64(uintptr_t a, uint64_t v) { std::memcpy(reinterpret_cast<void*>(a), &v, 8); }
inline void write_f32(uintptr_t a, float v)    { std::memcpy(reinterpret_cast<void*>(a), &v, 4); }
inline void write_f64(uintptr_t a, double v)   { std::memcpy(reinterpret_cast<void*>(a), &v, 8); }

inline bool is_custom_current(uintptr_t base, uintptr_t& out_clone) {
    out_clone = fm::wheel_clone();
    if (!out_clone) return false;
    const uintptr_t r = read_uptr(base + kGlobalRva);
    if (!r || read_uptr(r) != base + kVtableRva) return false;
    if (*reinterpret_cast<const uint8_t*>(r + kRadioOnOff) != 1) return false;
    return read_uptr(r + kCurStationOff) == out_clone;
}

inline uintptr_t hand_out_fake(uintptr_t clone) {
    const uintptr_t page = g_page.load(std::memory_order_acquire);
    if (!page) return 0;
    write_u64(page + 0x78, static_cast<uint64_t>(clone));

    const double base_s = g_t0_s.load(std::memory_order_relaxed);
    const double now_s = qpc_now_s();
    const double since = std::max(0.0, now_s - base_s);
    const double t = std::fmod(since, 3600.0) + 1.0;
    write_f64(page + kOTime, t);

    float bpm = ym::live_bpm_value();
    if (bpm >= 50.0f && bpm <= 200.0f) {
        const double per = 60.0 / static_cast<double>(bpm);
        const double beat_at = ym::live_beat_at_s();
        const double tb = beat_at - base_s - 3600.0 * std::floor(since / 3600.0) + 1.0;
        double phase = std::fmod(tb, per);
        if (phase < 0.0) phase += per;
        write_f32(page + 0x360, bpm);
        write_f32(page + 0x364, static_cast<float>(phase));
    } else {
        write_f32(page + 0x360, 120.0f);
        write_f32(page + 0x364, 0.0f);
    }
    return page;
}

inline uintptr_t __fastcall hook_stream_for(uintptr_t global, uintptr_t query) {
    const uintptr_t base = g_base.load(std::memory_order_relaxed);
    using StationForFn = uintptr_t(__fastcall*)(uintptr_t, uintptr_t);
    using StationStreamFn = uintptr_t(__fastcall*)(uintptr_t);
    const uintptr_t st = reinterpret_cast<StationForFn>(base + kFnStationFor)(global, query);

    uintptr_t clone = 0;
    if (g_enabled.load(std::memory_order_relaxed) &&
        g_playing.load(std::memory_order_relaxed) &&
        is_custom_current(base, clone) &&
        (st == clone || st == 0)) {
        return hand_out_fake(clone);
    }
    return st ? reinterpret_cast<StationStreamFn>(base + kFnStationStream)(st) : 0;
}

inline uintptr_t __fastcall hook_station_stream(uintptr_t station) {
    const uintptr_t base = g_base.load(std::memory_order_relaxed);
    uintptr_t clone = 0;
    if (g_enabled.load(std::memory_order_relaxed) &&
        g_playing.load(std::memory_order_relaxed) &&
        is_custom_current(base, clone) &&
        station == clone) {
        return hand_out_fake(clone);
    }
    using StationStreamFn = uintptr_t(__fastcall*)(uintptr_t);
    return reinterpret_cast<StationStreamFn>(base + kFnStationStream)(station);
}

inline void make_rel32_call(uintptr_t site, uintptr_t target, uint8_t out[5]) {
    const int64_t diff = static_cast<int64_t>(target) - static_cast<int64_t>(site + 5);
    out[0] = 0xE8;
    const int32_t rel = static_cast<int32_t>(diff);
    std::memcpy(out + 1, &rel, 4);
}

inline bool patch5(uintptr_t site, const uint8_t expect[5], const uint8_t replace[5]) {
    if (std::memcmp(reinterpret_cast<const void*>(site), expect, 5) != 0) return false;
    DWORD old_prot = 0;
    if (!VirtualProtect(reinterpret_cast<void*>(site), 5, PAGE_EXECUTE_READWRITE, &old_prot)) return false;
    std::memcpy(reinterpret_cast<void*>(site), replace, 5);
    VirtualProtect(reinterpret_cast<void*>(site), 5, old_prot, &old_prot);
    FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<const void*>(site), 5);
    return true;
}

inline uintptr_t alloc_near_page(uintptr_t base) {
    SYSTEM_INFO si{};
    GetSystemInfo(&si);
    const uintptr_t gran = si.dwAllocationGranularity ? si.dwAllocationGranularity : 0x10000;
    const uintptr_t max_dist = 0x70000000ull;
    for (uintptr_t off = gran; off < max_dist; off += gran) {
        for (int dir = 0; dir < 2; ++dir) {
            if (dir == 1 && base <= off + 0x10000) continue;
            const uintptr_t cand = (dir == 0) ? (base + off) : (base - off);
            if (void* p = VirtualAlloc(reinterpret_cast<void*>(cand), 0x1000,
                                       MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE)) {
                return reinterpret_cast<uintptr_t>(p);
            }
        }
    }
    return 0;
}

} // namespace detail

inline void bpm_set_enabled(bool on) {
    detail::g_enabled.store(on, std::memory_order_relaxed);
    dsp_set_bpm_enabled(on);
}

inline bool bpm_hook_install(fm::LogFn log);
// Retries the install when the game image wasn't found yet at startup (at most every 2 s).
inline void bpm_hook_retry(fm::LogFn log) {
    if (detail::g_page.load(std::memory_order_acquire) != 0) return;
    if (!detail::g_enabled.load(std::memory_order_relaxed)) return;
    static std::atomic<ULONGLONG> next{0};
    const ULONGLONG now = GetTickCount64();
    if (now < next.load(std::memory_order_relaxed)) return;
    next.store(now + 2000, std::memory_order_relaxed);
    if (detail::g_gave_up.load(std::memory_order_relaxed)) return;
    if (fm::find_game_base()) bpm_hook_install(log);
}

inline void bpm_set_playing(bool playing) {
    detail::g_playing.store(playing, std::memory_order_relaxed);
}

inline bool bpm_hook_install(fm::LogFn log) {
    if (detail::g_page.load(std::memory_order_acquire) != 0) return true;
    const uintptr_t base = reinterpret_cast<uintptr_t>(fm::find_game_base());
    if (!base) return false;   // game image not found yet: retried below

    LARGE_INTEGER f{};
    QueryPerformanceFrequency(&f);
    detail::g_qpf_inv = f.QuadPart ? (1.0 / static_cast<double>(f.QuadPart)) : 0.0;
    detail::g_base.store(base, std::memory_order_relaxed);
    detail::g_t0_s.store(detail::qpc_now_s(), std::memory_order_relaxed);

    // Quick sanity check on the first site before allocating anything.
    uint8_t expect0[5]{};
    detail::make_rel32_call(base + detail::kSites[0], base + detail::kFnStreamFor, expect0);
    if (std::memcmp(reinterpret_cast<const void*>(base + detail::kSites[0]), expect0, 5) != 0) {
        if (!detail::g_gave_up.exchange(true) && log)
            log("ym-bpm: game build mismatch at dance site 0; live BPM animations disabled");
        return false;
    }

    const uintptr_t page = detail::alloc_near_page(base);
    if (!page) {
        if (log) log("ym-bpm: could not allocate near page; live BPM animations disabled");
        return false;
    }

    std::memset(reinterpret_cast<void*>(page), 0, 0x1000);
    detail::write_u64(page, page + detail::kOVtable);
    detail::write_u32(page + 0x54, 5); // playing
    detail::write_u32(page + 0xA8, 1);
    detail::write_u32(page + 0xAC, 1);
    detail::write_u64(page + 0xB0, page + detail::kOSections);
    detail::write_u64(page + 0xC0, page + detail::kOBeats);
    detail::write_u32(page + 0xC8, 1);
    detail::write_u32(page + 0xCC, 1);
    detail::write_u64(page + 0xD0, page + detail::kOBeats);
    detail::write_u64(page + 0x2F0, page + detail::kOMeta);
    detail::write_f32(page + 0x360, 120.0f);
    detail::write_f32(page + 0x364, 0.0f);
    detail::write_u32(page + 0x36C, 4); // beats per bar
    detail::write_u32(page + detail::kOMeta + 0x18, 0x0D); // danceable flag
    detail::write_u32(page + detail::kOSections, 0);
    detail::write_u32(page + detail::kOSections + 4, 0x7FFFFFFFu);
    detail::write_u32(page + detail::kOSections + 8, 3); // high-energy dance section
    detail::write_u32(page + detail::kOBeats, 0);
    detail::write_u32(page + detail::kOBeats + 4, 4);
    detail::write_f64(page + detail::kOTime, 1.0);

    // vtable stubs: xor eax,eax; ret / movsd xmm0, [rip+disp]; ret
    static constexpr uint8_t kRet0[3] = {0x31, 0xC0, 0xC3};
    std::memcpy(reinterpret_cast<void*>(page + detail::kORet0), kRet0, sizeof(kRet0));
    const int32_t disp = static_cast<int32_t>(static_cast<int64_t>(page + detail::kOTime) -
                                              static_cast<int64_t>(page + detail::kOTimeFn + 8));
    uint8_t tf[9] = {0xF2, 0x0F, 0x10, 0x05, 0, 0, 0, 0, 0xC3};
    std::memcpy(tf + 4, &disp, 4);
    std::memcpy(reinterpret_cast<void*>(page + detail::kOTimeFn), tf, sizeof(tf));
    for (size_t i = 0; i < detail::kNVt; ++i) {
        detail::write_u64(page + detail::kOVtable + 8 * i,
                          page + (i == (0x88 / 8) ? detail::kOTimeFn : detail::kORet0));
    }

    // Trampoline 1: mov rax, &hook_stream_for; jmp rax
    {
        uint8_t th[12] = {0x48, 0xB8, 0, 0, 0, 0, 0, 0, 0, 0, 0xFF, 0xE0};
        const uint64_t fn = reinterpret_cast<uint64_t>(&detail::hook_stream_for);
        std::memcpy(th + 2, &fn, 8);
        std::memcpy(reinterpret_cast<void*>(page + detail::kOThunk), th, sizeof(th));
    }
    // Trampoline 2: mov rax, &hook_station_stream; jmp rax
    {
        uint8_t th[12] = {0x48, 0xB8, 0, 0, 0, 0, 0, 0, 0, 0, 0xFF, 0xE0};
        const uint64_t fn = reinterpret_cast<uint64_t>(&detail::hook_station_stream);
        std::memcpy(th + 2, &fn, 8);
        std::memcpy(reinterpret_cast<void*>(page + detail::kOThunk2), th, sizeof(th));
    }

    FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<const void*>(page), 0x1000);
    detail::g_page.store(page, std::memory_order_release);

    uint32_t mask = 0;
    int hooked = 0;
    for (size_t i = 0; i < detail::kSites.size(); ++i) {
        const uintptr_t s = base + detail::kSites[i];
        uint8_t exp[5]{}, rep[5]{};
        detail::make_rel32_call(s, base + detail::kFnStreamFor, exp);
        detail::make_rel32_call(s, page + detail::kOThunk, rep);
        if (detail::patch5(s, exp, rep)) {
            mask |= (1u << i);
            ++hooked;
        }
    }
    for (size_t j = 0; j < detail::kDirect.size(); ++j) {
        const uintptr_t s = base + detail::kDirect[j];
        uint8_t exp[5]{}, rep[5]{};
        detail::make_rel32_call(s, base + detail::kFnStationStream, exp);
        detail::make_rel32_call(s, page + detail::kOThunk2, rep);
        if (detail::patch5(s, exp, rep)) {
            mask |= (1u << (detail::kSites.size() + j));
            ++hooked;
        }
    }
    detail::g_mask.store(mask, std::memory_order_release);
    if (log) log("ym-bpm: live BPM animation hook active (%d/12 sites)", hooked);
    return hooked > 0;
}

inline void bpm_hook_stop() {
    const uint32_t mask = detail::g_mask.exchange(0, std::memory_order_acq_rel);
    const uintptr_t page = detail::g_page.load(std::memory_order_acquire);
    const uintptr_t base = detail::g_base.load(std::memory_order_relaxed);
    if (!mask || !page || !base) return;

    for (size_t i = 0; i < detail::kSites.size(); ++i) {
        if ((mask & (1u << i)) == 0) continue;
        const uintptr_t s = base + detail::kSites[i];
        uint8_t cur[5]{}, orig[5]{};
        detail::make_rel32_call(s, page + detail::kOThunk, cur);
        detail::make_rel32_call(s, base + detail::kFnStreamFor, orig);
        detail::patch5(s, cur, orig);
    }
    for (size_t j = 0; j < detail::kDirect.size(); ++j) {
        if ((mask & (1u << (detail::kSites.size() + j))) == 0) continue;
        const uintptr_t s = base + detail::kDirect[j];
        uint8_t cur[5]{}, orig[5]{};
        detail::make_rel32_call(s, page + detail::kOThunk2, cur);
        detail::make_rel32_call(s, base + detail::kFnStationStream, orig);
        detail::patch5(s, cur, orig);
    }
}

} // namespace ym
