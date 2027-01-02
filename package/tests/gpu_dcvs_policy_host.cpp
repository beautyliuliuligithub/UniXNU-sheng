// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host unit tests for SM8550 GPU DCVS policy (package/GpuDcvsPolicy.h) and
// production interruptible wait/wake/quiesce state machine (package/GpuDcvsWake.h).
#include <atomic>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstdint>
#include <mutex>
#include <thread>
#include "../GpuDcvsPolicy.h"

// Minimal XNU kernel wait-queue host stubs for exercising production package/GpuDcvsWake.h.
namespace gpu_wake_host {
using event_t = void *;
using thread_t = void *;
using wait_result_t = int;
using thread_continue_t = void (*)(void *, wait_result_t);
static constexpr int THREAD_UNINT = 0;
static constexpr wait_result_t THREAD_WAITING = -1;
static constexpr wait_result_t THREAD_AWAKENED = 0;
static constexpr wait_result_t THREAD_TIMED_OUT = 1;
static constexpr thread_continue_t THREAD_CONTINUE_NULL = nullptr;
static constexpr uint32_t kMillisecondScale = 1000000u;

static std::atomic<uint64_t> gClockNs{100000000ull};
static std::mutex gMutex;
static std::condition_variable gCv;
static event_t gArmedEv = nullptr;
static uint64_t gDeadlineNs = 0;
static bool gArmed = false;
static bool gWoken = false;
static bool gLiveBlock = false;
static event_t gLiveBlockEv = nullptr;
static bool gInBlock = false;
static bool gAutoTimeout = true;
static uint32_t gSleepCalls = 0, gBlockCalls = 0, gClearCalls = 0, gWakeupCalls = 0;

static void reset() {
    std::lock_guard<std::mutex> lk(gMutex);
    gClockNs.store(100000000ull, std::memory_order_relaxed);
    gArmedEv = nullptr;
    gDeadlineNs = 0;
    gArmed = false;
    gWoken = false;
    gLiveBlock = false;
    gLiveBlockEv = nullptr;
    gInBlock = false;
    gAutoTimeout = true;
    gSleepCalls = gBlockCalls = gClearCalls = gWakeupCalls = 0;
}

static inline uint64_t mach_absolute_time() { return gClockNs.load(std::memory_order_relaxed); }
static inline void nanoseconds_to_absolutetime(uint64_t ns, uint64_t *out) { *out = ns; }
static inline void absolutetime_to_nanoseconds(uint64_t abs, uint64_t *out) { *out = abs; }
static inline void clock_interval_to_deadline(unsigned interval, uint32_t scale, uint64_t *out) {
    *out = mach_absolute_time() + static_cast<uint64_t>(interval) * static_cast<uint64_t>(scale);
}
static inline void IOSleep(unsigned ms) {
    ++gSleepCalls;
    gClockNs.fetch_add(static_cast<uint64_t>(ms) * 1000000ull, std::memory_order_relaxed);
}
static inline thread_t current_thread() { return reinterpret_cast<thread_t>(uintptr_t(1)); }
static inline wait_result_t assert_wait_deadline(event_t ev, int, uint64_t deadline) {
    std::lock_guard<std::mutex> lk(gMutex);
    gArmedEv = ev;
    gDeadlineNs = deadline;
    gArmed = true;
    gWoken = false;
    return THREAD_WAITING;
}
static inline int clear_wait(thread_t, wait_result_t) {
    std::lock_guard<std::mutex> lk(gMutex);
    ++gClearCalls;
    gArmed = false;
    gArmedEv = nullptr;
    gWoken = false;
    return 0;
}
static inline int thread_wakeup(event_t ev) {
    std::lock_guard<std::mutex> lk(gMutex);
    ++gWakeupCalls;
    if (gArmed && gArmedEv == ev) {
        gWoken = true;
        gCv.notify_all();
    }
    return 0;
}
static inline wait_result_t thread_block(thread_continue_t) {
    std::unique_lock<std::mutex> lk(gMutex);
    ++gBlockCalls;
    const uint64_t dl = gDeadlineNs;
    if (gLiveBlock && gArmedEv == gLiveBlockEv) {
        gInBlock = true;
        gCv.notify_all();
        gCv.wait(lk, [] { return gWoken || !gArmed; });
        const bool w = gWoken;
        gInBlock = false;
        gArmed = false;
        gArmedEv = nullptr;
        gWoken = false;
        return w ? THREAD_AWAKENED : THREAD_TIMED_OUT;
    }
    gArmed = false;
    gArmedEv = nullptr;
    if (gWoken) {
        gWoken = false;
        return THREAD_AWAKENED;
    }
    if (gAutoTimeout && dl > gClockNs.load(std::memory_order_relaxed)) {
        gClockNs.store(dl, std::memory_order_relaxed);
    }
    return THREAD_TIMED_OUT;
}
} // namespace gpu_wake_host

using namespace gpu_wake_host;
#include "../GpuDcvsWake.h"

namespace {
int gFails = 0;
#define CHECK(cond) do { \
    if (!(cond)) { \
        std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        ++gFails; \
    } \
} while (0)

ShengGpuDcvsInput baseInput(unsigned cur) {
    ShengGpuDcvsInput in = {};
    in.cur = cur;
    in.hold = 0;
    in.span_active = 1;
    in.active = true;
    in.busy_active = true;
    in.sum_busy = 1600000ull;   // 10% busy in 16 ms
    in.sum_ns = 16000000ull;
    in.need_mhz = 100ull;
    in.peak_mhz = 100ull;
    in.run_ns = 0;
    in.quiet_ns = 0;
    in.disp_age_ns = UINT64_MAX;
    in.touch_active = false;
    in.wake_active = false;
    in.gpu_mc = 65000;          // 65 C nominal
    return in;
}

void testConfigClamps() {
    auto c = sheng_gpu_dcvs_make_config(3, 6, 400, true, 90, 5);
    CHECK(c.floor == 3 && c.active_floor == 6 && c.idle_ns == 400000000ull);
    CHECK(c.max_mc == 90000 && c.hyst_mc == 5000 && c.display_wake);

    auto cLow = sheng_gpu_dcvs_make_config(0, 1, 10, false, 40, 1);
    CHECK(cLow.floor == 1 && cLow.active_floor == 1 && cLow.idle_ns == 80000000ull);
    CHECK(cLow.max_mc == 70000 && cLow.hyst_mc == 2000 && !cLow.display_wake);

    auto cHigh = sheng_gpu_dcvs_make_config(99, 99, 99999, true, 200, 99);
    CHECK(cHigh.floor == SHENG_GPU_TOP && cHigh.active_floor == SHENG_GPU_TOP && cHigh.idle_ns == 5000000000ull);
    CHECK(cHigh.max_mc == 105000 && cHigh.hyst_mc == 5000);
}

void testImmediateTopAndStepRamp() {
    const auto cfg = sheng_gpu_dcvs_make_config(3, 6, 400, true, 90, 5);
    ShengGpuDcvsState st = {};

    // 85% busy jumps immediately from L3 -> L8 (680 MHz)
    auto in = baseInput(3);
    in.sum_busy = 13600000ull; // 85%
    auto d = sheng_gpu_dcvs_decide(&cfg, &in, &st);
    CHECK(d.want == SHENG_GPU_TOP && d.reason == 1 && !d.display_boosted);

    // 45% busy scales smoothly by 1.1x need_mhz (not jumping straight to L8)
    in = baseInput(3);
    in.sum_busy = 7200000ull; // 45%
    in.need_mhz = 350ull;     // 350 * 1.1 = 385 -> L4 (401 MHz)
    d = sheng_gpu_dcvs_decide(&cfg, &in, &st);
    CHECK(d.want == 4 && d.reason == 2);

    // 25% busy with low need_mhz does NOT apply an artificial +2 jump; obeys active_floor=6
    in = baseInput(3);
    in.sum_busy = 4000000ull; // 25%
    in.need_mhz = 200ull;     // 200 * 1.1 = 220 -> L1 (< cur)
    d = sheng_gpu_dcvs_decide(&cfg, &in, &st);
    CHECK(d.want == 6 && d.reason == 7);

    // High need_mhz caps at L8
    in = baseInput(7);
    in.need_mhz = 700ull;
    d = sheng_gpu_dcvs_decide(&cfg, &in, &st);
    CHECK(d.want == SHENG_GPU_TOP && d.reason == 2);
}

void testDisplayBoundBoostAndExpiry() {
    const auto cfg = sheng_gpu_dcvs_make_config(3, 6, 400, true, 90, 5);
    ShengGpuDcvsState st = {};

    // Display fence wait 50 ms ago + active GPU at 10% busy -> instant L8 with display_boosted
    auto in = baseInput(3);
    in.disp_age_ns = 50000000ull;
    auto d = sheng_gpu_dcvs_decide(&cfg, &in, &st);
    CHECK(d.want == SHENG_GPU_TOP && d.reason == 1 && d.display_boosted);

    // Expired display wait (251 ms) does NOT boost to L8; raises to active_floor L6 instead
    in = baseInput(3);
    in.disp_age_ns = 251000000ull;
    d = sheng_gpu_dcvs_decide(&cfg, &in, &st);
    CHECK(d.want == 6 && d.reason == 7 && !d.display_boosted);

    // Disabled display_wake ignores fresh display wait
    const auto cfgOff = sheng_gpu_dcvs_make_config(3, 6, 400, false, 90, 5);
    in = baseInput(3);
    in.disp_age_ns = 10000000ull;
    d = sheng_gpu_dcvs_decide(&cfgOff, &in, &st);
    CHECK(d.want == 6 && d.reason == 7 && !d.display_boosted);

    // Inactive GPU does NOT trigger display_bound even with fresh wait
    in = baseInput(3);
    in.active = false;
    in.busy_active = false;
    in.span_active = 0;
    in.sum_busy = 0;
    in.disp_age_ns = 5000000ull;
    in.quiet_ns = 100000000ull;
    d = sheng_gpu_dcvs_decide(&cfg, &in, &st);
    CHECK(d.want == 3 && !d.display_boosted && !d.rested);
}

void testActiveFloorAndAntiSawtoothHysteresis() {
    const auto cfg = sheng_gpu_dcvs_make_config(3, 6, 400, true, 90, 5);
    ShengGpuDcvsState st = {};

    // Starting at L8 with light active load (10% busy): requires 4 + hold windows to step down L8->L7
    auto in = baseInput(8);
    in.hold = 1; // just stepped up -> needs 5 windows
    for (unsigned i = 0; i < 4; ++i) {
        auto d = sheng_gpu_dcvs_decide(&cfg, &in, &st);
        CHECK(d.want == 8);
    }
    auto d = sheng_gpu_dcvs_decide(&cfg, &in, &st);
    CHECK(d.want == 7 && d.reason == 3);

    // Once at active_floor L6 while busy_active, never steps down below L6
    st = {};
    in = baseInput(6);
    for (unsigned i = 0; i < 20; ++i) {
        d = sheng_gpu_dcvs_decide(&cfg, &in, &st);
        CHECK(d.want == 6);
    }

    // Brief 350 ms CPU stall (idle GPU) does NOT drop to L3; >= 400 ms drops cleanly and sets rested
    st = {};
    in = baseInput(8);
    in.span_active = 0;
    in.active = false;
    in.busy_active = false;
    in.sum_busy = 0;
    in.quiet_ns = 350000000ull;
    d = sheng_gpu_dcvs_decide(&cfg, &in, &st);
    CHECK(d.want == 8 && !d.rested);

    in.quiet_ns = 400000000ull;
    d = sheng_gpu_dcvs_decide(&cfg, &in, &st);
    CHECK(d.want == 3 && d.reason == 4 && d.rested);
}

void testThermalHeadroomAndCoolingHysteresis() {
    const auto cfg = sheng_gpu_dcvs_make_config(3, 6, 400, true, 95, 5); // 90..95 C band
    ShengGpuDcvsState st = {};
    auto in = baseInput(8);
    in.sum_busy = 14000000ull; // 87.5% busy -> wants L8

    // 88.8 C (steady-state gaming) and 90.0 C: full 680 MHz (L8), not warm_capped
    in.gpu_mc = 88800;
    auto d = sheng_gpu_dcvs_decide(&cfg, &in, &st);
    CHECK(d.want == 8 && !d.warm_capped && !d.cooling_sample && !st.cooling);
    in.gpu_mc = 90000;
    d = sheng_gpu_dcvs_decide(&cfg, &in, &st);
    CHECK(d.want == 8 && !d.warm_capped && !d.cooling_sample && !st.cooling);

    // 90.6 C: rounded headroom keeps full 680 MHz (L8), no premature drop right above 90 C
    in.gpu_mc = 90600;
    d = sheng_gpu_dcvs_decide(&cfg, &in, &st);
    CHECK(d.want == 8 && !d.warm_capped && !st.cooling);

    // Warm band eases across 4 steps down to warm_floor = L4 (401 MHz), avoiding steep mid-band drops
    const struct { int32_t mc; unsigned expect; } ladder[] = {
        {91000, 7}, {92000, 6}, {93200, 5}, {94600, 4},
    };
    for (const auto &pt : ladder) {
        in.gpu_mc = pt.mc;
        d = sheng_gpu_dcvs_decide(&cfg, &in, &st);
        CHECK(d.want == pt.expect && d.warm_capped && !d.cooling_sample && !st.cooling);
    }
    // 1 C hysteresis holds L4 at 94.0 C (no jitter at boundary), then relaxes cleanly once >= 1 C below
    in.gpu_mc = 94000;
    d = sheng_gpu_dcvs_decide(&cfg, &in, &st);
    CHECK(d.want == 4 && d.warm_capped && !d.cooling_sample && !st.cooling);
    in.gpu_mc = 92800;
    d = sheng_gpu_dcvs_decide(&cfg, &in, &st);
    CHECK(d.want == 6 && d.warm_capped && !d.cooling_sample && !st.cooling);
    // 95.0 C enters cooling latch -> floor L3
    in.gpu_mc = 95000;
    d = sheng_gpu_dcvs_decide(&cfg, &in, &st);
    CHECK(d.want == 3 && d.cooling_sample && st.cooling);
    CHECK(!sheng_gpu_dcvs_eligible(&cfg, st.cooling, in.gpu_mc, 3));

    // Cooling latch holds at 91.0 C (above 90 C resume)
    in.gpu_mc = 91000;
    d = sheng_gpu_dcvs_decide(&cfg, &in, &st);
    CHECK(d.want == 3 && d.cooling_sample && st.cooling);

    // Exits cooling cleanly at <= 90.0 C -> back to L8
    in.gpu_mc = 90000;
    d = sheng_gpu_dcvs_decide(&cfg, &in, &st);
    CHECK(d.want == 8 && !d.cooling_sample && !d.warm_capped && !st.cooling);

    // THERMAL_NONE clears cooling safely without UB
    st.cooling = true;
    in.gpu_mc = SHENG_GPU_THERMAL_NONE;
    d = sheng_gpu_dcvs_decide(&cfg, &in, &st);
    CHECK(d.want == 8 && !st.cooling && !d.cooling_sample && !d.warm_capped);
    CHECK(sheng_gpu_dcvs_eligible(&cfg, st.cooling, SHENG_GPU_THERMAL_NONE, 3));
    CHECK(!sheng_gpu_dcvs_eligible(&cfg, st.cooling, SHENG_GPU_THERMAL_NONE, 8));

    // Runtime effective config (thermal_floor=1): warm band still floors at L4, hard cooldown drops to L1
    auto cfgLowFloor = cfg;
    cfgLowFloor.thermal_floor = 1;
    st = {};
    in.gpu_mc = 94600;
    d = sheng_gpu_dcvs_decide(&cfgLowFloor, &in, &st);
    CHECK(d.want == 4 && d.warm_capped && !d.cooling_sample && !st.cooling);
    in.gpu_mc = 95000;
    d = sheng_gpu_dcvs_decide(&cfgLowFloor, &in, &st);
    CHECK(d.want == 1 && d.cooling_sample && st.cooling);
}

void testBrightSaveDesktopFloor() {
    const auto base = sheng_gpu_dcvs_make_config(3, 6, 400, true, 95, 5);
    auto cfg = sheng_gpu_dcvs_effective_config_ex(&base, SHENG_GPU_PM_AUTO, false, 0, false);
    CHECK(cfg.floor == 3 && cfg.active_floor == 6 && cfg.allow_boost);
    sheng_gpu_dcvs_apply_bright_save(&cfg, SHENG_GPU_PM_AUTO, false, false, true);
    CHECK(cfg.floor == 1 && cfg.thermal_floor == 1 && cfg.active_floor == 6 && cfg.allow_boost);

    // Active GPU render (gaming) preserves floor=3 intact.
    auto gameCfg = sheng_gpu_dcvs_effective_config_ex(&base, SHENG_GPU_PM_AUTO, false, 0, true);
    sheng_gpu_dcvs_apply_bright_save(&gameCfg, SHENG_GPU_PM_AUTO, false, true, true);
    CHECK(gameCfg.floor == 3 && gameCfg.active_floor == 6);

    // bright_save=false keeps legacy floor=3.
    auto offCfg = sheng_gpu_dcvs_effective_config_ex(&base, SHENG_GPU_PM_AUTO, false, 0, false);
    sheng_gpu_dcvs_apply_bright_save(&offCfg, SHENG_GPU_PM_AUTO, false, false, false);
    CHECK(offCfg.floor == 3);
}

void testSubmitWakeAndBoundedWakeLevel() {
    auto base = sheng_gpu_dcvs_make_config(1, 1, 80, true, 95, 5);
    CHECK(base.submit_wake && base.wake_level == 0u);

    // Decoupled from display_wake / active_gpu_render: even when active_gpu_render=true disables
    // display_wake in DESKTOP mode, submit_wake remains eligible ONLY while idle_at_floor=true.
    sheng_gpu_dcvs_set_display_wake_mode(&base, SHENG_GPU_DISPLAY_WAKE_DESKTOP);
    const auto gameEff = sheng_gpu_dcvs_effective_config_ex(&base, SHENG_GPU_PM_AUTO, false, 0, true);
    CHECK(!gameEff.display_wake && gameEff.submit_wake);
    CHECK(sheng_gpu_dcvs_submit_wake_eligible(&gameEff, false, false, 60000, 1, true));
    CHECK(!sheng_gpu_dcvs_submit_wake_eligible(&gameEff, false, false, 60000, 1, false));
    CHECK(!sheng_gpu_dcvs_submit_wake_eligible(&gameEff, false, false, 60000, 8, true));
    CHECK(!sheng_gpu_dcvs_submit_wake_eligible(&gameEff, false, true, 60000, 1, true));
    CHECK(!sheng_gpu_dcvs_submit_wake_eligible(&gameEff, false, false, 90000, 1, true));
    CHECK(!sheng_gpu_dcvs_submit_wake_eligible(&gameEff, true, false, 60000, 1, true));

    // Panel-off and thermal_level>=3 disable submit_wake in effective config.
    const auto poff = sheng_gpu_dcvs_effective_config_ex(&base, SHENG_GPU_PM_AUTO, true, 0, false);
    CHECK(!poff.submit_wake && !sheng_gpu_dcvs_submit_wake_eligible(&poff, true, false, 50000, 1, true));
    const auto trap = sheng_gpu_dcvs_effective_config_ex(&base, SHENG_GPU_PM_AUTO, false, 3, false);
    CHECK(!trap.submit_wake && !sheng_gpu_dcvs_submit_wake_eligible(&trap, false, false, 50000, 1, true));

    // Explicit opt-out gpu-dcvs-submit-wake=0 disables submit_wake.
    auto offSub = base;
    sheng_gpu_dcvs_set_submit_wake(&offSub, false);
    CHECK(!sheng_gpu_dcvs_submit_wake_eligible(&offSub, false, false, 50000, 1, true));

    // Wake level = 1: pure interruptible wake with NO one-shot boost (stays at load-driven level).
    auto pureWake = base;
    sheng_gpu_dcvs_set_wake_level(&pureWake, 1u);
    ShengGpuDcvsState st = {};
    ShengGpuDcvsInput in = {};
    in.cur = 1u;
    in.span_active = 1u;
    in.active = true;
    in.busy_active = true;
    in.sum_busy = 800000ull;
    in.sum_ns = 16000000ull;
    in.need_mhz = 40ull;
    in.peak_mhz = 40ull;
    in.disp_age_ns = UINT64_MAX;
    in.gpu_mc = 60000;
    in.wake_active = true;
    auto d = sheng_gpu_dcvs_decide(&pureWake, &in, &st);
    CHECK(d.want == 1u && d.reason != 6u);

    // Wake level = 4 (401 MHz): data-selected one-shot wake OPP, NOT locked high.
    auto wakeL4 = base;
    sheng_gpu_dcvs_set_wake_level(&wakeL4, 4u);
    d = sheng_gpu_dcvs_decide(&wakeL4, &in, &st);
    CHECK(d.want == 4u && d.reason == 6u);

    // Wake level = 6 (550 MHz) MUST still be thermally clamped at 93.2 C (L5) and 95 C (cooldown L1)!
    auto wakeL6 = base;
    sheng_gpu_dcvs_set_wake_level(&wakeL6, 6u);
    const auto effL6 = sheng_gpu_dcvs_effective_config_ex(&wakeL6, SHENG_GPU_PM_AUTO, false, 0, false);
    st = {};
    in.gpu_mc = 93200;
    d = sheng_gpu_dcvs_decide(&effL6, &in, &st);
    CHECK(d.want == 5u && d.warm_capped);
    in.gpu_mc = 95000;
    d = sheng_gpu_dcvs_decide(&effL6, &in, &st);
    CHECK(d.want == 1u && d.cooling_sample && st.cooling);

    // LPM sets allow_boost=false and submit_wake=false -> wake_level=6 does NOT boost or wake in LowPower!
    const auto lpmL6 = sheng_gpu_dcvs_effective_config_ex(&wakeL6, SHENG_GPU_PM_LOW_POWER, false, 0, false);
    CHECK(!lpmL6.submit_wake && !sheng_gpu_dcvs_submit_wake_eligible(&lpmL6, false, false, 50000, 1, true));
    st = {};
    in.gpu_mc = 50000;
    d = sheng_gpu_dcvs_decide(&lpmL6, &in, &st);
    CHECK(d.want == 1u && d.reason != 6u);
}

static std::atomic<uint32_t> gHostSubmits{0u};
static uint32_t readHostSubmits() { return gHostSubmits.load(std::memory_order_relaxed); }

void testWakeStateMachineAndConcurrency() {
    volatile uint32_t extra[5] = {};
    volatile uint32_t subExtra[3] = {};
    volatile uint32_t sleeping = 0u;

    // 1. Both disabled -> plain IOSleep, zero wait-queue calls, note_submit is a no-op.
    gpu_wake_host::reset();
    ShengGpuDcvsWakeState ws = {0, 0, 0, 0, 0, false, false};
    gHostSubmits.store(10u, std::memory_order_relaxed);
    const uint64_t t0 = mach_absolute_time();
    CHECK(!sheng_gpu_wait_for_demand(&ws, true, true, 100, t0, 10u, readHostSubmits, &sleeping, extra, subExtra));
    sheng_gpu_wake_note_submit(&ws, subExtra);
    CHECK(gSleepCalls == 1u && gBlockCalls == 0u && gWakeupCalls == 0u && subExtra[0] == 0u && subExtra[1] == 0u);

    // 2. Pre-block Dekker fallback: submit_count incremented BEFORE waitForDemand -> cancels wait via clear_wait
    //    and enforces >= 2 ms minimum XO integration interval!
    gpu_wake_host::reset();
    ws = {0, 0, 0, 0, 0, false, true};
    for (unsigned i = 0; i < 5; ++i) extra[i] = 0;
    for (unsigned i = 0; i < 3; ++i) subExtra[i] = 0;
    gHostSubmits.store(11u, std::memory_order_relaxed);
    const uint64_t tStart = mach_absolute_time();
    gClockNs.fetch_add(400000ull, std::memory_order_relaxed); // +0.4 ms (< 2 ms min guard)
    CHECK(sheng_gpu_wait_for_demand(&ws, false, true, 100, tStart, 10u, readHostSubmits, &sleeping, extra, subExtra));
    CHECK(gClearCalls == 1u && gBlockCalls == 1u); // 1 block for the 2 ms minimum guard
    CHECK(mach_absolute_time() >= tStart + 2000000ull);
    CHECK(subExtra[1] == 1u && extra[1] == 0u);
    CHECK(ws.submit_armed == 0u && ws.armed == 0u);

    // 3. Display-wait only path (useDisp=true, useSubmit=false): display note wakes cleanly without bumping submit stats.
    gpu_wake_host::reset();
    ws = {0, 0, 0, 0, 0, true, false};
    for (unsigned i = 0; i < 5; ++i) extra[i] = 0;
    for (unsigned i = 0; i < 3; ++i) subExtra[i] = 0;
    gHostSubmits.store(10u, std::memory_order_relaxed);
    ws.pending_display_wait = mach_absolute_time();
    const uint64_t tDisp = mach_absolute_time();
    gClockNs.fetch_add(3000000ull, std::memory_order_relaxed);
    CHECK(sheng_gpu_wait_for_demand(&ws, true, true, 100, tDisp, 10u, readHostSubmits, &sleeping, extra, subExtra));
    CHECK(extra[1] == 1u && subExtra[1] == 0u && gClearCalls == 1u && gBlockCalls == 0u);

    // 4. Timeout path (no submit, no display wait) -> returns false after 100 ms deadline.
    gpu_wake_host::reset();
    ws = {0, 0, 0, 0, 0, false, true};
    for (unsigned i = 0; i < 3; ++i) subExtra[i] = 0;
    gHostSubmits.store(10u, std::memory_order_relaxed);
    const uint64_t tTo = mach_absolute_time();
    CHECK(!sheng_gpu_wait_for_demand(&ws, false, true, 100, tTo, 10u, readHostSubmits, &sleeping, extra, subExtra));
    CHECK(mach_absolute_time() >= tTo + 100000000ull && subExtra[1] == 0u && ws.submit_armed == 0u);

    // 5. Sleep Dekker guard & sheng_gpu_wake_quiesce(): sleeping cancels wait without spurious submit wake;
    //    quiesce wakes both display-armed and submit-armed channels.
    gpu_wake_host::reset();
    ws = {0, 0, 0, 0, 0, true, true};
    for (unsigned i = 0; i < 5; ++i) extra[i] = 0;
    for (unsigned i = 0; i < 3; ++i) subExtra[i] = 0;
    sleeping = 1u;
    CHECK(!sheng_gpu_wait_for_demand(&ws, true, true, 100, mach_absolute_time(), 10u, readHostSubmits, &sleeping, extra, subExtra));
    CHECK(gClearCalls == 1u && gBlockCalls == 0u && extra[1] == 0u && subExtra[1] == 0u);
    sleeping = 0u;
    ws.armed = 1u;
    sheng_gpu_wake_quiesce(&ws);
    CHECK(gWakeupCalls == 1u);
    ws.armed = 0u;
    ws.submit_armed = 1u;
    sheng_gpu_wake_quiesce(&ws);
    CHECK(gWakeupCalls == 2u);
    ws.submit_armed = 0u;

    // 6. Real cross-thread live wakeup via condition variable + sheng_gpu_wake_note_submit():
    //    verifies sub_hint, sub_wake, sub_us latency recording and thread_wakeup unblock!
    gpu_wake_host::reset();
    ws = {0, 0, 0, 0, 0, false, true};
    for (unsigned i = 0; i < 5; ++i) extra[i] = 0;
    for (unsigned i = 0; i < 3; ++i) subExtra[i] = 0;
    gHostSubmits.store(20u, std::memory_order_relaxed);
    gLiveBlock = true;
    gLiveBlockEv = event_t(&ws.armed);
    const uint64_t tLive = mach_absolute_time();
    std::atomic<bool> woke{false};
    std::thread waiter([&] {
        woke.store(
            sheng_gpu_wait_for_demand(&ws, false, true, 100, tLive, 20u, readHostSubmits, &sleeping, extra, subExtra),
            std::memory_order_release);
    });
    {
        std::unique_lock<std::mutex> lk(gMutex);
        gCv.wait(lk, [] { return gInBlock; });
    }
    gClockNs.fetch_add(500000ull, std::memory_order_relaxed); // +0.5 ms (< 2 ms min guard -> padded by +1.5 ms)
    gHostSubmits.store(21u, std::memory_order_relaxed);
    sheng_gpu_wake_note_submit(&ws, subExtra);
    waiter.join();
    gLiveBlock = false;
    CHECK(woke.load(std::memory_order_acquire));
    CHECK(subExtra[0] == 1u && subExtra[1] == 1u && subExtra[2] >= 1400u && subExtra[2] <= 1600u);
    CHECK(ws.submit_armed == 0u);
}
} // namespace

int main() {
    testConfigClamps();
    testImmediateTopAndStepRamp();
    testDisplayBoundBoostAndExpiry();
    testActiveFloorAndAntiSawtoothHysteresis();
    testThermalHeadroomAndCoolingHysteresis();
    testBrightSaveDesktopFloor();
    testSubmitWakeAndBoundedWakeLevel();
    testWakeStateMachineAndConcurrency();
    if (gFails) {
        std::fprintf(stderr, "gpu_dcvs_policy_host: %d failures\n", gFails);
        return 1;
    }
    std::printf("PASS: gpu_dcvs_policy_host (all scenarios)\n");
    return 0;
}
