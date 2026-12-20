#ifndef NX_REC_GESTURE_H
#define NX_REC_GESTURE_H
/* Pure REC-key gesture recognizer. The caller (rec_key.h child) owns the
 * X11 passive grab and the stock-context checks; this state machine only
 * classifies one press/release pair as tap, long hold, or nothing, so a
 * host fixture can drive the exact shipped logic with scripted events.
 *
 * Timing mirrors the shipped Custom/Fn recognizers (menu_key.h,
 * fn_srw_gesture.h): a tap is 40..1199 ms, a long hold is 1200..10000 ms.
 * Anything shorter (bounce), longer than the hold window, cancelled by a
 * second key, started with another key already held, or ineligible at
 * either end (stock context not capture-idle at the arming poll or at
 * release) classifies as NONE and the caller forwards the saved stock
 * press/release pair instead of dispatching. Autorepeat and duplicate
 * presses never start or cancel a transaction. Double-tap pairing lives
 * in the caller, which owns the pending-single flush like menu_key.h. */
#define NX_REC_TAP_MIN_MS 40
#define NX_REC_HOLD_MIN_MS 1200
#define NX_REC_HOLD_MAX_MS 10000
#define NX_REC_DOUBLE_PRESS_MAX_MS 350
#define NX_REC_DOUBLE_GAP_MS 500

enum {
    REC_GESTURE_NONE = 0,
    REC_GESTURE_TAP,
    REC_GESTURE_LONG
};

enum {
    REC_REJECT_NONE = 0,
    REC_REJECT_DURATION,
    REC_REJECT_CANCELLED,
    REC_REJECT_PRESS_NOT_ELIGIBLE,
    REC_REJECT_RELEASE_NOT_ELIGIBLE,
    REC_REJECT_WAIT_RELEASE
};

struct rec_gesture {
    int pressed, cancelled, wait_release, press_eligible, release_eligible;
    long long pressed_at, last_ms;
    int reject;
};

static void rec_gesture_init(struct rec_gesture *gesture, int initially_held) {
    gesture->pressed = 0;
    gesture->cancelled = 0;
    gesture->wait_release = !!initially_held;
    gesture->press_eligible = 0;
    gesture->release_eligible = 0;
    gesture->pressed_at = 0;
    gesture->last_ms = 0;
    gesture->reject = initially_held ? REC_REJECT_WAIT_RELEASE : REC_REJECT_NONE;
}

/* Feed one EV_KEY-style event. `held_other` is only consulted on a REC
 * press and `eligible` only on the REC press/release transitions, so the
 * caller may pass 0 for every other event. Returns REC_GESTURE_TAP or
 * REC_GESTURE_LONG exactly once, on the release that completes a valid
 * gesture; REC_GESTURE_NONE otherwise. press_eligible, release_eligible,
 * last_ms and reject stay readable after the completing feed so the
 * caller can log the outcome. */
static int rec_gesture_feed(struct rec_gesture *gesture, int is_rec,
                            int value, long long now_ms,
                            int held_other, int eligible) {
    if (value == 2) return REC_GESTURE_NONE; /* autorepeat */
    if (!is_rec) {
        if (value == 1 && gesture->pressed) gesture->cancelled = 1;
        return REC_GESTURE_NONE;
    }
    if (value == 1) {
        if (gesture->wait_release || gesture->pressed) return REC_GESTURE_NONE;
        gesture->pressed = 1;
        gesture->cancelled = !!held_other;
        gesture->press_eligible = !!eligible;
        gesture->release_eligible = 0;
        gesture->pressed_at = now_ms;
        gesture->last_ms = 0;
        gesture->reject = REC_REJECT_NONE;
        return REC_GESTURE_NONE;
    }
    if (value != 0) return REC_GESTURE_NONE;
    if (gesture->wait_release) {
        gesture->wait_release = 0;
        gesture->reject = REC_REJECT_WAIT_RELEASE;
        return REC_GESTURE_NONE;
    }
    if (!gesture->pressed) return REC_GESTURE_NONE;
    long long duration = now_ms - gesture->pressed_at;
    gesture->last_ms = duration;
    gesture->release_eligible = !!eligible;
    int kind = REC_GESTURE_NONE;
    if (!gesture->cancelled && gesture->press_eligible && eligible) {
        if (duration >= NX_REC_HOLD_MIN_MS && duration <= NX_REC_HOLD_MAX_MS)
            kind = REC_GESTURE_LONG;
        else if (duration >= NX_REC_TAP_MIN_MS && duration < NX_REC_HOLD_MIN_MS)
            kind = REC_GESTURE_TAP;
    }
    gesture->reject = kind != REC_GESTURE_NONE ? REC_REJECT_NONE :
        gesture->cancelled ? REC_REJECT_CANCELLED :
        duration < NX_REC_TAP_MIN_MS || duration > NX_REC_HOLD_MAX_MS ?
            REC_REJECT_DURATION :
        !gesture->press_eligible ? REC_REJECT_PRESS_NOT_ELIGIBLE :
        REC_REJECT_RELEASE_NOT_ELIGIBLE;
    gesture->pressed = 0;
    gesture->cancelled = 0;
    return kind;
}
#endif
