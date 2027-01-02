// SPDX-License-Identifier: BSD-2-Clause-Patent
// Shared single-owner scheduling ABI and v1 scheduler telemetry between
// the sheng 26C5035r display frontend and ShengDpu9Backend.
#pragma once
#include <stdint.h>

struct NativeDpuBackendOps;
namespace native_dpu {
struct LayerDesc;
}

enum class ShengPresentResult : uint32_t {
    Submitted = 0,
    NotClaimedRetry = 1,
    Failed = 2,
    Unsupported = 3,
};

using ShengClaimOwnerFn = bool (*)(void *cookie);

#ifdef SHENG_DPU9_SCHED_DECLS_ONLY
extern "C" ShengPresentResult sheng_dpu9_present_checked(
    const NativeDpuBackendOps *ops, const native_dpu::LayerDesc *layers,
    uint32_t layerCount, uint32_t backgroundArgb, bool fastFlip,
    uint64_t *outLatchHint, ShengClaimOwnerFn claimOwner, void *claimCookie);
#else
extern "C" ShengPresentResult sheng_dpu9_present_checked(
    const NativeDpuBackendOps *ops, const native_dpu::LayerDesc *layers,
    uint32_t layerCount, uint32_t backgroundArgb, bool fastFlip,
    uint64_t *outLatchHint, ShengClaimOwnerFn claimOwner, void *claimCookie)
    __attribute__((weak_import));
#endif

extern "C" unsigned sheng_dpu_owner_rejects_v1(uint64_t *value);

// Pure standalone-cursor pre-VBlank deferral deadline calculation (Candidate C).
// Returns 0 to dispatch immediately; returns a Mach absolute-time deadline > nowAbs
// to hold a lone pure-cursor move until `deferAbs` before the next hardware VSync edge.
// Once armed, `*inOutDeadline` is NEVER extended by subsequent cursor moves.
// A stale PLL anchor (> 16 periods old), missing anchor, or already-dispatched edge
// always returns 0 so wake/idle-resume never stalls.
static inline uint64_t shengComputeCursorDeferDeadline(
    uint64_t nowAbs,
    uint64_t lastVsyncAbs,
    uint64_t effPeriodAbs,
    uint64_t deferAbs,
    bool *inOutArmed,
    uint64_t *inOutDeadline,
    uint64_t *inOutTargetEdge,
    uint64_t dispatchedEdge) {
    if (!inOutArmed || !inOutDeadline || !inOutTargetEdge) return 0ull;
    if (!deferAbs || !effPeriodAbs || !lastVsyncAbs || nowAbs < lastVsyncAbs) {
        *inOutArmed = false;
        *inOutDeadline = 0ull;
        *inOutTargetEdge = 0ull;
        return 0ull;
    }
    if (*inOutArmed) {
        if (nowAbs >= *inOutDeadline) {
            *inOutArmed = false;
            return 0ull;
        }
        return *inOutDeadline;
    }
    if ((nowAbs - lastVsyncAbs) > effPeriodAbs * 16ull) {
        return 0ull;
    }
    const uint64_t halfPeriod = effPeriodAbs / 2ull;
    const uint64_t margin = (deferAbs > halfPeriod) ? halfPeriod : deferAbs;
    if (!margin) return 0ull;
    const uint64_t elapsed = (nowAbs - lastVsyncAbs) % effPeriodAbs;
    const uint64_t nextEdge = nowAbs + (effPeriodAbs - elapsed);
    if (dispatchedEdge && nextEdge <= dispatchedEdge) {
        return 0ull;
    }
    if (nextEdge <= margin) return 0ull;
    const uint64_t deadline = nextEdge - margin;
    if (nowAbs >= deadline) {
        return 0ull;
    }
    *inOutArmed = true;
    *inOutDeadline = deadline;
    *inOutTargetEdge = nextEdge;
    return deadline;
}

#ifndef SHENG_DPU9_SCHED_DECLS_ONLY
namespace sheng_cursor_defer {
enum Counter : unsigned {
    DeferUs,
    Armed,
    Coalesced,
    Fired,
    CanceledContent,
    CanceledOther,
    ImmediateEdge,
    Words
};
static_assert(Words == 7, "sheng cursor defer v1 wire size");

static uint64_t counters[Words];

static inline void set(unsigned index, uint64_t value) {
    if (index < Words) __atomic_store_n(&counters[index], value, __ATOMIC_RELAXED);
}

static inline void add(unsigned index, uint64_t value = 1) {
    if (index < Words) __atomic_fetch_add(&counters[index], value, __ATOMIC_RELAXED);
}
} // namespace sheng_cursor_defer

extern "C" __attribute__((visibility("default"))) unsigned sheng_cursor_defer_snapshot_v1(uint64_t *values, unsigned count) {
    if (!values || count != sheng_cursor_defer::Words) return 0;
    for (unsigned i = 0; i < count; ++i)
        values[i] = __atomic_load_n(&sheng_cursor_defer::counters[i], __ATOMIC_RELAXED);
    return 1;
}

namespace sheng_sched {
enum Counter : unsigned {
    DesktopPromoted,
    CursorYielded,
    FenceProtected,
    FenceBudgetExpired,
    CursorCaptured,
    CursorSuperseded,
    CursorDrained,
    DrainThrottled,
    OwnerReject,
    BlankReject,
    PlanCapacityDegraded,
    ReentryDeferred,
    UbwcDesktopPromoted,
    EligibleWaitUs,
    EligibleWaitN,
    BlockedByLatchUs,
    BlockedByCursorUs,
    MaxQueueDepth,
    DrainPinDeferred,
    BarrierBreaks,
    Words,
    // [swap class] row. Content swaps are counted at validation against the state before them.
    ContentSwaps = Words,
    BgSame,
    BgChange,
    OffNoop,
    OffReal,
    TimedContent,
    // Cursor swaps chosen while due content waited, and the longest such wait of an untimed swap
    // since validation. Consecutive picks of one pair count once. Rej* says why that content did
    // not go first: cursor order keeps it behind the head, it leaves no plane lit, it is not due
    // (never a bypass), its shape does not qualify or its own cursor is unfinished, or it also
    // hides the cursor. A plain fairness yield has no reason.
    Bypass,
    BypassMaxUs,
    RejOrder,
    RejBlank,
    RejFuture,
    RejOther,
    RejHide,
    // Promoted content that could not take the head move along in the same flush.
    FoldMissImage,
    FoldMissFence,
    FoldMissOrder,
    AllWords
};
static constexpr unsigned ClassWords = AllWords - Words;
static_assert(Words == 20, "sheng swap sched v1 wire size");
static_assert(ClassWords == 16, "sheng swap class v1 wire size");

static uint64_t counters[AllWords];

static inline void add(unsigned index, uint64_t value = 1) {
    if (index < AllWords) __atomic_fetch_add(&counters[index], value, __ATOMIC_RELAXED);
}

static inline void recordMax(unsigned index, uint64_t value) {
    if (index >= AllWords) return;
    uint64_t cur = __atomic_load_n(&counters[index], __ATOMIC_RELAXED);
    while (value > cur &&
           !__atomic_compare_exchange_n(&counters[index], &cur, value, true,
                                        __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
    }
}
} // namespace sheng_sched

extern "C" __attribute__((visibility("default"))) unsigned sheng_swap_sched_snapshot_v1(uint64_t *values, unsigned count) {
    if (!values || count != sheng_sched::Words) return 0;
    for (unsigned i = 0; i < count; ++i)
        values[i] = __atomic_load_n(&sheng_sched::counters[i], __ATOMIC_RELAXED);
    return 1;
}

extern "C" __attribute__((visibility("default"))) unsigned sheng_swap_class_snapshot_v1(uint64_t *values, unsigned count) {
    if (!values || count != sheng_sched::ClassWords) return 0;
    for (unsigned i = 0; i < count; ++i)
        values[i] = __atomic_load_n(&sheng_sched::counters[sheng_sched::Words + i], __ATOMIC_RELAXED);
    return 1;
}
#endif
