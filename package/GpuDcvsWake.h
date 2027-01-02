// SPDX-License-Identifier: BSD-2-Clause-Patent
// Shared interruptible wait/wake/quiesce state machine for GpuPowerProbe.cpp so host
// ASan+UBSan suites compile and exercise the exact production concurrency code.
#ifndef SHENG_GPU_DCVS_WAKE_H
#define SHENG_GPU_DCVS_WAKE_H

#include <stdint.h>

struct ShengGpuDcvsWakeState {
    uint64_t last_display_wait;
    uint64_t pending_display_wait;
    uint64_t pending_submit;
    uint32_t armed;
    uint32_t submit_armed;
    bool display_wake;
    bool submit_wake;
};

static inline void sheng_gpu_wake_note_display_wait(
    ShengGpuDcvsWakeState *s,
    volatile uint32_t extra[5])
{
    if (!s) return;
    const uint64_t now = mach_absolute_time();
    __atomic_store_n(&s->last_display_wait, now, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    if (!__atomic_load_n(&s->armed, __ATOMIC_SEQ_CST)) return;
    uint64_t empty = 0;
    if (__atomic_compare_exchange_n(&s->pending_display_wait, &empty, now ? now : 1ull, false,
            __ATOMIC_SEQ_CST, __ATOMIC_RELAXED)) {
        if (extra) __atomic_fetch_add(&extra[0], 1u, __ATOMIC_RELAXED);
        if (__atomic_load_n(&s->armed, __ATOMIC_SEQ_CST))
            thread_wakeup(event_t(&s->armed));
    }
}

static inline void sheng_gpu_wake_note_submit(
    ShengGpuDcvsWakeState *s,
    volatile uint32_t submit_extra[3])
{
    if (!s) return;
    // Full barrier BEFORE reading submit_armed so the caller's submit_count++ in
    // Adreno740 cannot reorder past our check of submit_armed == 0 on ARM64.
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    if (!__atomic_load_n(&s->submit_armed, __ATOMIC_SEQ_CST)) return;
    const uint64_t now = mach_absolute_time();
    const uint64_t stamped = now ? now : 1ull;
    uint64_t empty = 0;
    if (__atomic_compare_exchange_n(&s->pending_submit, &empty, stamped, false,
            __ATOMIC_SEQ_CST, __ATOMIC_RELAXED)) {
        if (submit_extra) __atomic_fetch_add(&submit_extra[0], 1u, __ATOMIC_RELAXED);
        if (__atomic_load_n(&s->submit_armed, __ATOMIC_SEQ_CST))
            thread_wakeup(event_t(&s->armed));
    }
}

static inline void sheng_gpu_wake_quiesce(ShengGpuDcvsWakeState *s)
{
    if (!s) return;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    if (__atomic_load_n(&s->armed, __ATOMIC_SEQ_CST) ||
        __atomic_load_n(&s->submit_armed, __ATOMIC_SEQ_CST))
        thread_wakeup(event_t(&s->armed));
}

static inline bool sheng_gpu_wait_for_demand(
    ShengGpuDcvsWakeState *s,
    bool displayEligible,
    bool submitEligible,
    unsigned sleepMs,
    uint64_t lastT,
    uint32_t armedSubmits,
    uint32_t (*readSubmits)(void),
    const volatile uint32_t *sleepingFlag,
    volatile uint32_t extra[5],
    volatile uint32_t submit_extra[3])
{
    const bool useDisp = s != nullptr && displayEligible && __atomic_load_n(&s->display_wake, __ATOMIC_RELAXED);
    const bool useSubmit = s != nullptr && submitEligible && __atomic_load_n(&s->submit_wake, __ATOMIC_RELAXED);
    if (!useDisp && !useSubmit) {
        IOSleep(sleepMs);
        return false;
    }
    const uint64_t waitStart = mach_absolute_time();
    uint64_t deadline = 0;
    clock_interval_to_deadline(sleepMs, kMillisecondScale, &deadline);
    if (assert_wait_deadline(event_t(&s->armed), THREAD_UNINT, deadline) != THREAD_WAITING)
        return false;
    if (useDisp) __atomic_store_n(&s->armed, 1u, __ATOMIC_SEQ_CST);
    if (useSubmit) __atomic_store_n(&s->submit_armed, 1u, __ATOMIC_SEQ_CST);
    bool early = true;
    const bool sleepPending = sleepingFlag &&
        __atomic_load_n(sleepingFlag, __ATOMIC_SEQ_CST) != 0;
    const bool dispPending = useDisp && __atomic_load_n(&s->pending_display_wait, __ATOMIC_SEQ_CST) != 0;
    const bool subPending = useSubmit &&
        (__atomic_load_n(&s->pending_submit, __ATOMIC_SEQ_CST) != 0 ||
         (readSubmits != nullptr && readSubmits() != armedSubmits));
    if (sleepPending || dispPending || subPending)
        clear_wait(current_thread(), THREAD_AWAKENED);
    else
        early = (thread_block(THREAD_CONTINUE_NULL) == THREAD_AWAKENED);
    if (useDisp) __atomic_store_n(&s->armed, 0u, __ATOMIC_RELEASE);
    if (useSubmit) __atomic_store_n(&s->submit_armed, 0u, __ATOMIC_RELEASE);
    if (!early || mach_absolute_time() >= deadline) return false;
    if (sleepingFlag && __atomic_load_n(sleepingFlag, __ATOMIC_ACQUIRE)) return false;
    // Preserve >= 2 ms integration interval for the 19.2 MHz XO busy counter.
    uint64_t minAbs = 0;
    nanoseconds_to_absolutetime(2000000ull, &minAbs);
    const uint64_t now = mach_absolute_time();
    if (now >= lastT && now - lastT < minAbs &&
        assert_wait_deadline(event_t(&s->pending_display_wait), THREAD_UNINT, lastT + minAbs) == THREAD_WAITING)
        (void)thread_block(THREAD_CONTINUE_NULL);
    const uint64_t subTs = __atomic_load_n(&s->pending_submit, __ATOMIC_ACQUIRE);
    const bool wokeBySubmit = useSubmit && (subTs != 0 || (readSubmits != nullptr && readSubmits() != armedSubmits));
    if (wokeBySubmit) {
        if (submit_extra) __atomic_fetch_add(&submit_extra[1], 1u, __ATOMIC_RELAXED);
        if (subTs >= waitStart && submit_extra) {
            const uint64_t wokeNow = mach_absolute_time();
            if (wokeNow >= subTs) {
                uint64_t wakeNs = 0;
                absolutetime_to_nanoseconds(wokeNow - subTs, &wakeNs);
                const uint64_t wakeUs = wakeNs / 1000ull;
                __atomic_store_n(&submit_extra[2],
                                 wakeUs > UINT32_MAX ? UINT32_MAX : (uint32_t)wakeUs, __ATOMIC_RELAXED);
            }
        }
    } else if (useDisp && extra) {
        __atomic_fetch_add(&extra[1], 1u, __ATOMIC_RELAXED);
    }
    return true;
}

#endif
