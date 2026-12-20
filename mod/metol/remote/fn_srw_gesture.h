#ifndef NX_FN_SRW_GESTURE_H
#define NX_FN_SRW_GESTURE_H
/* Pure Fn-hold recognizer for the playback-single SRW entry. The caller owns
 * evdev polling and the stock-context check; this state machine only decides
 * whether one press/release pair earns a trigger, so the host fixture can
 * drive the exact shipped logic with scripted events and timestamps.
 *
 * A trigger needs all of: a fresh press (not one already held when the
 * helper started or after a SYN_DROPPED), no other key held at press or
 * pressed during the hold (multi-key / half-press cancels), autorepeat and
 * duplicate presses ignored, release inside the 1200..10000 ms window, and
 * the playback-single context true at BOTH press and release. If the context
 * was single at press but not at release the stock app moved during the
 * hold (for example it took the Fn press itself); `reject` records that so
 * the caller can log it instead of silently swallowing the gesture. */
#define NX_FN_SRW_HOLD_MIN_MS 1200
#define NX_FN_SRW_HOLD_MAX_MS 10000

enum {
    FN_SRW_REJECT_NONE = 0,
    FN_SRW_REJECT_DURATION,
    FN_SRW_REJECT_CANCELLED,
    FN_SRW_REJECT_PRESS_NOT_SINGLE,
    FN_SRW_REJECT_RELEASE_NOT_SINGLE,
    FN_SRW_REJECT_WAIT_RELEASE
};

struct fn_srw_gesture {
    int pressed, cancelled, wait_release, press_single, release_single;
    long long pressed_at, last_held_ms;
    int reject;
};

static void fn_srw_gesture_init(struct fn_srw_gesture *gesture, int initially_held) {
    gesture->pressed = 0;
    gesture->cancelled = 0;
    gesture->wait_release = !!initially_held;
    gesture->press_single = 0;
    gesture->release_single = 0;
    gesture->pressed_at = 0;
    gesture->last_held_ms = 0;
    gesture->reject = initially_held ? FN_SRW_REJECT_WAIT_RELEASE : FN_SRW_REJECT_NONE;
}

/* Lost events are modelled by re-initialising with initially_held=1: the
 * next release only clears wait_release and a fresh press is required
 * before anything can trigger. */

/* Feed one EV_KEY event. `held_other` is only consulted on an Fn press and
 * `single` only on the Fn press/release transitions, so the caller may pass
 * 0 for every other event. Returns nonzero exactly once, on the release
 * that completes a valid hold. */
static int fn_srw_gesture_feed(struct fn_srw_gesture *gesture, int is_fn,
                               int value, long long now_ms,
                               int held_other, int single) {
    if (value == 2) return 0; /* autorepeat: never a press, never a cancel */
    if (!is_fn) {
        if (value == 1 && gesture->pressed) gesture->cancelled = 1;
        return 0;
    }
    if (value == 1) {
        if (gesture->wait_release || gesture->pressed) return 0;
        gesture->pressed = 1;
        gesture->cancelled = !!held_other;
        gesture->press_single = !!single;
        gesture->release_single = 0;
        gesture->pressed_at = now_ms;
        gesture->last_held_ms = 0;
        gesture->reject = FN_SRW_REJECT_NONE;
        return 0;
    }
    if (value != 0) return 0;
    if (gesture->wait_release) {
        gesture->wait_release = 0;
        gesture->reject = FN_SRW_REJECT_WAIT_RELEASE;
        return 0;
    }
    if (!gesture->pressed) return 0;
    long long duration = now_ms - gesture->pressed_at;
    gesture->last_held_ms = duration;
    gesture->release_single = !!single;
    int trigger = !gesture->cancelled &&
        duration >= NX_FN_SRW_HOLD_MIN_MS && duration <= NX_FN_SRW_HOLD_MAX_MS &&
        gesture->press_single && single;
    gesture->reject = trigger ? FN_SRW_REJECT_NONE :
        gesture->cancelled ? FN_SRW_REJECT_CANCELLED :
        duration < NX_FN_SRW_HOLD_MIN_MS || duration > NX_FN_SRW_HOLD_MAX_MS ?
            FN_SRW_REJECT_DURATION :
        !gesture->press_single ? FN_SRW_REJECT_PRESS_NOT_SINGLE :
        FN_SRW_REJECT_RELEASE_NOT_SINGLE;
    /* Keep press_single/release_single/last_held_ms/reject readable after
     * the feed returns so the caller can log the outcome. */
    gesture->pressed = 0;
    gesture->cancelled = 0;
    gesture->pressed_at = 0;
    return trigger;
}
#endif
