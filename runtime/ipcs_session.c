#include "ipcs_session.h"

#define NX_IPS_IDLE_MS 350U
/* 0 free, 1 owned, 2 owned with possible waiters. A contended acquisition
 * keeps 2 until release so a queued waiter cannot lose its wakeup. */
static void lock(struct nx_ips *s) {
    if(s->legacy&NX_IPS_LEGACY_LOCK) {
        while(__atomic_exchange_n(&s->mutex,1,__ATOMIC_ACQUIRE))
            s->api.wait(&s->mutex,1,1000);
        return;
    }
    unsigned expected=0;
    if(__atomic_compare_exchange_n(&s->mutex,&expected,1,0,__ATOMIC_ACQUIRE,__ATOMIC_RELAXED)) return;
    while(__atomic_exchange_n(&s->mutex,2,__ATOMIC_ACQUIRE))
        s->api.wait(&s->mutex,2,1000);
}
static void unlock(struct nx_ips *s) {
    if(s->legacy&NX_IPS_LEGACY_LOCK) {
        __atomic_store_n(&s->mutex,0,__ATOMIC_RELEASE);
        s->api.wake(&s->mutex);
        return;
    }
    if(__atomic_exchange_n(&s->mutex,0,__ATOMIC_RELEASE)==2) s->api.wake(&s->mutex);
}
static void changed(struct nx_ips *s) { ++s->event; s->api.wake(&s->event); }
static unsigned blocked(struct nx_ips *s) {
    unsigned n=__atomic_load_n(&s->external_stop,__ATOMIC_ACQUIRE);
    for(unsigned i=0;i<NX_IPS_REASONS;++i) n|=s->blockers[i];
    return n;
}
static int recoverable(struct nx_ips *s) {
    return s->state==NX_IPS_FAILED&&s->held==2&&s->error==NX_IPS_OPEN_IRQ_ERROR&&
           !s->unlock_errors&&!s->close_errors&&s->recoveries<NX_IPS_RECOVERY_LIMIT;
}
static int release_locks(struct nx_ips *s,unsigned held) {
    int error=0;
    while(held) if(s->api.post(s->api.locks[--held])) error=NX_IPS_UNCERTAIN;
    return error;
}
static int acquire_locks(struct nx_ips *s) {
    for(unsigned i=0;i<NX_IPS_LOCKS;++i) if(s->api.trywait(s->api.locks[i])) {
        int rc=release_locks(s,i);
        return rc?rc:(i?NX_IPS_CHANNEL_BUSY:NX_IPS_BUSY);
    }
    return 0;
}
/* Native sem_post never wakes s->event; shrink busy-wait on drain/recovery
 * so capture and stop drains claim freed locks in ~1-2 ms instead of 20 ms
 * steps, while backing off cleanly under sustained contention. */
static unsigned lock_backoff_ms(unsigned streak,unsigned urgent) {
    if(urgent) {
        if(streak<8U) return 1U;
        if(streak<16U) return 2U;
        if(streak<32U) return 5U;
        return 10U;
    }
    if(streak<4U) return 2U;
    if(streak<8U) return 5U;
    if(streak<16U) return 10U;
    return 20U;
}
void nx_ips_init(struct nx_ips *s,const struct nx_ips_api *a) {
    unsigned char *p=(void *)s;
    for(unsigned i=0;i<sizeof *s;++i) p[i]=0;
    s->api=*a;
}
void nx_ips_hold(struct nx_ips *s,unsigned reason) {
    if(reason>=NX_IPS_REASONS) return;
    lock(s); ++s->blockers[reason]; s->requested=0;
    s->completed_ms=0; /* Do not charge deliberate stream/capture stops to preview. */
    /* Skip waking an already-idle owner so drains in stop/B2Y do not race
     * with a spurious wake on s->mutex. */
    if(s->held||s->active||s->state!=NX_IPS_IDLE) changed(s);
    else ++s->event;
    unlock(s);
}
void nx_ips_release(struct nx_ips *s,unsigned reason) {
    if(reason>=NX_IPS_REASONS) return;
    lock(s); if(s->blockers[reason]) --s->blockers[reason]; changed(s); unlock(s);
}
void nx_ips_fault(struct nx_ips *s,int error) {
    lock(s);
    /* Only a rejected Prepare preserves state, and only against an
     * already-verified recoverable open failure: overwriting that error
     * would strand held=2 where recoverable() can never retry it. Every
     * other fault, including other codes, keeps its original meaning. */
    if(error==NX_IPS_PREPARE_REJECTED&&recoverable(s)) { unlock(s); return; }
    s->error=error; s->requested=0; ++s->blockers[NX_IPS_RECOVERY]; changed(s); unlock(s);
}
int nx_ips_frame_enter(struct nx_ips *s) {
    lock(s);
    if(blocked(s)||s->error||!s->running) {
        ++s->busy;
        /* A failed state is only retried on renewed demand. Mark the attempt
         * and wake the owner; blockers already signal through hold/release. */
        if(recoverable(s)&&!blocked(s)&&s->running) {
            s->requested=1; s->last_frame_ms=s->api.ms(); changed(s);
        }
        unlock(s); return NX_IPS_BUSY;
    }
    unsigned new_demand=!s->requested;
    s->requested=1;
    if(s->state!=NX_IPS_READY||s->held!=1) {
        s->last_frame_ms=s->api.ms();
        ++s->busy; changed(s); unlock(s); return NX_IPS_BUSY;
    }
    /* Active frames prevent idle close. Leave stamps the completed frame. */
    if(s->legacy&NX_IPS_LEGACY_CLOCK) s->last_frame_ms=s->api.ms();
    ++s->active; ++s->frames;
    if(new_demand||(s->legacy&NX_IPS_LEGACY_WAKE)) changed(s);
    unlock(s); return 0;
}
void nx_ips_frame_leave(struct nx_ips *s) {
    lock(s);
    if(s->active) {
        --s->active;
        /* An expensive frame is not an idle gap. Start the idle lease after
         * its native Close/Reset has completed, rather than at admission. */
        if(s->requested&&!s->error) {
            unsigned now=s->api.ms();
            s->last_frame_ms=now;
            /* Reuse the lease clock. Keep unrequested idle gaps visible even
             * when a later frame has to reopen the session. */
            if(s->completed_ms&&now) {
                unsigned dt=now-s->completed_ms;
                ++s->intervals;s->interval_ms+=dt;
                if(dt>s->max_interval_ms)s->max_interval_ms=dt;
                if(dt>=100)++s->over100;
                if(dt>=350)++s->over350;
            }
            s->completed_ms=now;
        }
    }
    else { s->error=NX_IPS_UNCERTAIN; ++s->blockers[NX_IPS_RECOVERY]; }
    /* A normal frame only moves the idle deadline later. The owner will
     * recheck it on its existing timer. Drains need immediate notification. */
    if((s->legacy&NX_IPS_LEGACY_WAKE)||!s->requested||s->error||blocked(s)) changed(s);
    unlock(s);
}
static int drain(struct nx_ips *s,unsigned timeout_ms,int capture) {
    unsigned have_start=0,start=0,initial_busy=0;
    for(;;) {
        lock(s);
        unsigned event=s->event;
        if(s->state==NX_IPS_FAILED||s->held==2) { unlock(s); return NX_IPS_UNCERTAIN; }
        if(!s->active&&!s->held&&s->state!=NX_IPS_OPENING&&s->state!=NX_IPS_DRAINING) {
            unlock(s); return 0;
        }
        unsigned now=s->api.ms();
        if(!have_start) { start=now; initial_busy=s->close_channel_busy; have_start=1U; }
        unsigned elapsed=now-start;
        /* Only a failed channel acquisition after lifecycle was acquired and
         * released qualifies. Native Open still takes lifecycle itself. */
        if(capture&&elapsed>=16U&&s->close_channel_busy!=initial_busy&&
           s->state==NX_IPS_READY&&s->held==1&&!s->active&&!s->error&&
           s->blockers[NX_IPS_CAPTURE]==1&&!s->blockers[NX_IPS_STREAM]&&
           !s->blockers[NX_IPS_CONTROL]&&!s->blockers[NX_IPS_RECOVERY]&&
           !__atomic_load_n(&s->external_stop,__ATOMIC_ACQUIRE)) {
            ++s->capture_handoffs;
            unlock(s); return NX_IPS_RETAINED;
        }
        if(elapsed>=timeout_ms) {
            ++s->drain_timeouts; unlock(s); return NX_IPS_TIMEOUT;
        }
        unlock(s);
        s->api.wait(&s->event,event,timeout_ms-elapsed);
    }
}
int nx_ips_drain(struct nx_ips *s,unsigned timeout_ms) { return drain(s,timeout_ms,0); }
int nx_ips_capture_drain(struct nx_ips *s,unsigned timeout_ms) { return drain(s,timeout_ms,1); }
void nx_ips_owner(struct nx_ips *s) {
    lock(s);
    if(s->running) { unlock(s); return; }
    s->owner_tid=s->api.tid(); s->running=1; changed(s); unlock(s);
    unsigned busy_streak=0;
    for(;;) {
        lock(s);
        unsigned event=s->event;
        /* Stock 1.15 ipcs_open_irq returns -3 for a negative IRQ result and
         * ipcs_open forwards it before init. Other failures remain ambiguous.
         * Cleanup uses the same lifecycle/channel order as normal Close. */
        if(recoverable(s)&&!blocked(s)&&!s->active&&s->requested&&
           s->api.ms()-s->last_error_ms>=NX_IPS_RETRY_MS) {
            unlock(s);
            int rc=acquire_locks(s);
            if(rc) {
                lock(s); ++s->lock_busy;
                if(rc<0) { ++s->unlock_errors; s->error=rc; }
                changed(s); event=s->event; unlock(s);
                s->api.wait(&s->event,event,lock_backoff_ms(busy_streak++,1U)); continue;
            }
            busy_streak=0;
            lock(s);
            int cleanup=recoverable(s)&&!blocked(s)&&!s->active&&s->requested;
            if(cleanup) { ++s->recoveries; ++s->recovery_closes; }
            unlock(s);
            if(cleanup) rc=s->api.close();
            int post_error=release_locks(s,NX_IPS_LOCKS);
            lock(s);
            if(cleanup) {
                if(rc) { ++s->close_errors; s->error=rc; }
                else { s->held=0; s->error=0; s->state=NX_IPS_IDLE; }
            }
            if(post_error) { ++s->unlock_errors; s->error=post_error; s->state=NX_IPS_FAILED; }
            changed(s); unlock(s); continue;
        }
        unsigned elapsed=s->requested?s->api.ms()-s->last_frame_ms:0;
        int idle=s->requested&&elapsed>=NX_IPS_IDLE_MS;
        int want=s->requested&&!blocked(s)&&!s->error&&!idle;
        int opening=want&&!s->held&&!s->active;
        int closing=!want&&s->held==1&&!s->active;
        if(s->state==NX_IPS_FAILED||(!opening&&!closing)) {
            busy_streak=0;
            /* A frame in progress will refresh the idle deadline on exit.
             * Keep a timer even if an external pause is cancelled meanwhile. */
            unsigned timeout=0;
            if(s->legacy&NX_IPS_LEGACY_WAKE) {
                if(s->state!=NX_IPS_FAILED&&s->held&&!s->active&&s->requested&&!blocked(s)&&!s->error)
                    timeout=elapsed<NX_IPS_IDLE_MS?NX_IPS_IDLE_MS-elapsed:1U;
            } else if(s->active) timeout=NX_IPS_IDLE_MS;
            else if(want&&s->held) timeout=NX_IPS_IDLE_MS-elapsed;
            unlock(s); s->api.wait(&s->event,event,timeout); continue;
        }
        s->state=opening?NX_IPS_OPENING:NX_IPS_DRAINING;
        unlock(s);
        /* The admission state excludes new frames. Recheck all blockers after
         * acquiring the native locks: capture may arrive during trywait. */
        int rc=acquire_locks(s);
        if(rc) {
            lock(s); ++s->lock_busy;
            if(closing&&rc==NX_IPS_CHANNEL_BUSY) ++s->close_channel_busy;
            unsigned urgent=!opening||blocked(s);
            if(rc<0) { ++s->unlock_errors; s->error=rc; s->state=NX_IPS_FAILED; }
            else s->state=s->held?NX_IPS_READY:NX_IPS_IDLE;
            changed(s); event=s->event; unlock(s);
            s->api.wait(&s->event,event,lock_backoff_ms(busy_streak++,urgent)); continue;
        }
        busy_streak=0;
        lock(s);
        int fresh=s->requested&&!blocked(s)&&!s->error&&
                  s->api.ms()-s->last_frame_ms<NX_IPS_IDLE_MS;
        int cancel=opening?!fresh:fresh;
        unlock(s);
        if(!cancel) rc=opening?s->api.open():s->api.close();
        int post_error=release_locks(s,NX_IPS_LOCKS);
        lock(s);
        if(!cancel) {
            if(opening) {
                if(rc<0) { ++s->open_errors; s->held=2; s->last_error_ms=s->api.ms(); }
                else { ++s->opens; s->held=1; s->recoveries=0; }
            } else {
                if(rc) { ++s->close_errors; s->held=2; s->last_error_ms=s->api.ms(); }
                else { ++s->closes; s->held=0; s->requested=0; s->recoveries=0; if(idle) ++s->idle_releases; }
            }
        }
        if(post_error) { ++s->unlock_errors; s->error=post_error; }
        if((opening?rc<0:rc!=0)&&!cancel) s->error=rc;
        if(s->held==2||post_error) s->state=NX_IPS_FAILED;
        else s->state=s->held?NX_IPS_READY:NX_IPS_IDLE;
        /* A render error requests release, but a fully successful release
         * remains distinguishable from an uncertain Open/Close failure. */
        changed(s); unlock(s);
    }
}
