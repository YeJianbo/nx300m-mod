/* NX300M 1.15: one manually requested CS submission. DEFAULT/STOCK never
 * override lens state and still call stock Init from the Update thread.
 * MANUAL (explicit user recovery) is only observed in Update (stability
 * signature + bounded observation count; 30 observations is a count,
 * not a duration in seconds) and is acted on solely at the stock Init
 * PLT entry, i.e. inside the natural Init the stock SetCore/Update flow
 * already performs: modes 1..3 submit the stock 2D default fill only
 * after >=3 stable observations, mode 0 fills with this-shot
 * IQ_AE_GetCaptureCSGain() read at that Init entry. A double-empty IQ
 * at that Init is consumed by the verified stock passthrough. MANUAL
 * never writes the shared IQ object, the IQ singleton slot or AE state,
 * and never triggers an extra Init/submit from Update. While a verified
 * MANUAL binding holds, Update is skipped exactly as stock Update with
 * ready=0 would return. No event injection, register write or
 * factory-data edit happens anywhere.
 * The opt-in session switch waits for a natural Init without the
 * fixture timeout. Entry checks detect overlap but do not establish
 * a global stock SetCore lock or hardware DMA completion.
 * SPDX-License-Identifier: AGPL-3.0-or-later */
#include "manual_lens_cs_ram.h"

struct nx_cs_ram_config nx_cs_ram_config;
typedef void (*update_fn)(void *,unsigned);
typedef void (*init_fn)(void *);
typedef int (*common_fn)(unsigned,const void *);
typedef void (*info_fn)(const void *);
typedef void (*onoff_fn)(unsigned);
typedef unsigned (*ready_fn)(void *);

static unsigned tid(void) {
    register unsigned r0 __asm__("r0");
    register unsigned r7 __asm__("r7")=224;
    __asm__ volatile("svc 0" : "=r"(r0) : "r"(r7) : "memory");
    return r0;
}
static unsigned word(const void *p,unsigned offset) {
    return *(const volatile unsigned *)((const unsigned char *)p+offset);
}
static unsigned byte(const void *p,unsigned offset) {
    return *(const volatile unsigned char *)((const unsigned char *)p+offset);
}
static unsigned short_word(const void *p,unsigned offset) {
    return *(const volatile unsigned short *)((const unsigned char *)p+offset);
}
static volatile struct nx_cs_ram_config *cfg(void) { return &nx_cs_ram_config; }
static void enter(volatile struct nx_cs_ram_config *c) {
    __atomic_add_fetch(&c->inflight,1U,__ATOMIC_ACQUIRE);
}
static void leave(volatile struct nx_cs_ram_config *c) {
    __atomic_sub_fetch(&c->inflight,1U,__ATOMIC_RELEASE);
}
/* MANUAL stability state (blob-local, never persisted camera state): a
 * stale-IQ request triggers only after 3 consecutive Update observations
 * with identical operation/IQ/shading/ready signature and warm init done,
 * and exits bounded after NX_CS_MANUAL_MAX_AGE observations in any case. */
#define NX_CS_MANUAL_MAX_AGE 30U
static unsigned manual_seq,manual_count,manual_age,manual_iq_ptr,manual_op_ptr,manual_shading,manual_ready_result;
static unsigned manual_backing,manual_mode,manual_width,manual_height,manual_empty_ready;
/* Suppression binding, set only after a direct MANUAL generation submits.
 * While every bound field still matches and the lens stays non-electronic,
 * Update must not regenerate the old table. Any mismatch, electronic or
 * transition state, disable, or restore lifecycle clears it permanently
 * (no revival); re-triggering requires a fresh MANUAL request. */
static unsigned manual_active,active_pp,active_iq,active_op,active_shading;
static unsigned active_mode,active_width,active_height,active_seq,active_backing,active_init_gen;
static unsigned init_gen; /* incremented at every Init gate entry */
static void manual_reset(void) { manual_seq=0;manual_count=0;manual_age=0;manual_iq_ptr=0;manual_op_ptr=0;manual_shading=0;manual_ready_result=0;manual_backing=0;manual_mode=0;manual_width=0;manual_height=0;manual_empty_ready=0; }
static void manual_clear_active(void) { manual_active=0;active_pp=0;active_iq=0;active_op=0;active_shading=0;active_mode=0;active_width=0;active_height=0;active_seq=0;active_backing=0;active_init_gen=0; }
static void manual_pending(volatile struct nx_cs_ram_config *c,unsigned warm) {
    /* Status mirrors while pending only: ready_after=warmboot_initialized,
     * iq_shading_after=stable count, source_bytes=pending age. Init or a
     * terminal finish overwrites them with attempt values. */
    c->ready_after=warm; c->iq_shading_after=manual_count; c->source_bytes=manual_age;
    c->reason=NX_CS_OK; c->phase=NX_CS_PENDING;
    __atomic_store_n(&c->busy,0U,__ATOMIC_RELEASE);
}
static int recording(volatile struct nx_cs_ram_config *c) {
    return c->active_tid && c->active_tid==tid() && c->active_pp && c->busy;
}

int nx_cs_ram_common(unsigned kind,const void *parameters) {
    volatile struct nx_cs_ram_config *c=cfg(); enter(c);
    int result=((common_fn)c->original_common)(kind,parameters);
    if(kind==3 && recording(c)) {
        c->common_calls++; c->common_rc=(unsigned)result;
        c->source_ptr=parameters?word(parameters,0):0;
        c->source_bytes=parameters?word(parameters,4):0;
        c->source_lut_kind=kind;
        c->order=(c->order<<2)|1U;
    }
    leave(c); return result;
}
void nx_cs_ram_info(const void *parameters) {
    volatile struct nx_cs_ram_config *c=cfg(); enter(c);
    ((info_fn)c->original_info)(parameters);
    if(recording(c)) {
        /* The vendor API is void: r0 is not a submission result. */
        c->info_calls++;
        c->order=(c->order<<2)|2U;
    }
    leave(c);
}
void nx_cs_ram_onoff(unsigned on) {
    volatile struct nx_cs_ram_config *c=cfg(); enter(c);
    ((onoff_fn)c->original_onoff)(on);
    if(recording(c)) {
        c->onoff_calls++; c->onoff_arg=on;
        c->order=(c->order<<2)|3U;
    }
    leave(c);
}
/* Local generation for the gated MANUAL Init case only (2D, geometry/
 * backing already checked at the Init entry): the modes 1..3 fill word
 * is the stock default 0x2000; a mode 0 fill word is the this-shot
 * capture gain derived at the Init entry. Same LUT load, cs_info and
 * flag update as the stock InitCsParam default branch (0x3433d0),
 * submitted through the recording wrappers above. It writes only this
 * pp backing/flags and never the
 * shared IQ object or iq singleton slot, so concurrent readers always
 * see the real IQ and there is no restore that could overwrite a slot
 * changed by another caller in between. It does not exclude a concurrent
 * stock caller from rewriting the same backing; attempt()'s post-checks
 * only detect the state changes they re-read. */
static void direct_default(void *pp,unsigned columns,unsigned rows,unsigned fill_word) {
    unsigned backing=word(pp,0);
    unsigned bytes=columns*rows*8U;
    unsigned short *bk=(unsigned short *)(unsigned)backing;
    for(unsigned i=0;i<bytes/2U;i++) bk[i]=(unsigned short)fill_word;
    unsigned lut[3]; lut[0]=backing; lut[1]=bytes; lut[2]=10U;
    /* cs_info defined fields (SDK struct, 20 bytes): ch_num mapped from
     * pp+0x54 (1/2 kept, else 0), area_set halves at +4..+11, sample
     * point 0x40 at +12, gain_ratio 0x64 byte at +16. Rest zeroed. */
    unsigned info[5];
    for(unsigned i=0;i<5;i++) info[i]=0;
    unsigned ch=word(pp,0x54);
    info[0]=(ch==1U||ch==2U)?ch:0U;
    ((unsigned short *)info)[2]=short_word(pp,0x4c);
    ((unsigned short *)info)[3]=short_word(pp,0x44);
    ((unsigned short *)info)[4]=short_word(pp,0x50);
    ((unsigned short *)info)[5]=short_word(pp,0x48);
    info[3]=0x40U;
    ((unsigned char *)info)[16]=0x64U;
    int rc=nx_cs_ram_common(3U,lut);
    nx_cs_ram_info(info);
    nx_cs_ram_onoff(1U);
    *(volatile unsigned *)((unsigned char *)pp+0x18U)|=(rc==0)?5U:1U;
}
static void finish(volatile struct nx_cs_ram_config *c,unsigned seq,
                   unsigned phase,unsigned reason) {
    c->reason=reason; c->phase=phase;
    __atomic_store_n(&c->done_seq,seq,__ATOMIC_RELEASE);
    __atomic_store_n(&c->busy,0U,__ATOMIC_RELEASE);
}
static void attempt(volatile struct nx_cs_ram_config *c,void *pp,unsigned seq,unsigned action) {
    c->phase=NX_CS_RUNNING; c->reason=NX_CS_OK; c->update_tid=tid();
    c->common_calls=0; c->info_calls=0; c->onoff_calls=0; c->order=0;
    c->common_rc=0xffffffffU; c->info_rc=0xffffffffU; c->onoff_rc=0xffffffffU;
    c->source_ptr=0; c->source_bytes=0; c->source_lut_kind=0; c->onoff_arg=0;
    c->operation_ptr=word((const void *)c->operation_slot,0);
    c->iq_ptr=word((const void *)c->iq_slot,0);
    if(!pp || (unsigned)pp!=word((const void *)c->pp_slot,0)) {
        finish(c,seq,NX_CS_REFUSED,NX_CS_WRONG_PP); return;
    }
    c->mode=word(pp,0x2c); c->three_dimensional=byte(pp,0x14);
    c->flags_before=word(pp,0x18); c->flags_after=c->flags_before;
    c->width=short_word(pp,0x44); c->height=short_word(pp,0x48);
    if(c->three_dimensional) { finish(c,seq,NX_CS_REFUSED,NX_CS_NOT_2D); return; }
    if(c->mode>3) { finish(c,seq,NX_CS_REFUSED,NX_CS_UNREVIEWED_MODE); return; }
    if(c->flags_before&2U) { finish(c,seq,NX_CS_DEFERRED,NX_CS_DMA_PENDING); return; }
    unsigned columns=(c->width>>6)+1U+((c->width&63U)!=0);
    unsigned rows=((c->height>>6)+2U+((c->height&63U)!=0))&~1U;
    if(!(c->flags_before&1U) || !word(pp,0) || !c->width || !c->height ||
       columns>256 || rows>256 || columns*rows*8U>0x27c00U) {
        finish(c,seq,NX_CS_REFUSED,NX_CS_BAD_GEOMETRY); return;
    }
    if(!c->operation_ptr || !c->iq_ptr) {
        finish(c,seq,NX_CS_REFUSED,NX_CS_NO_OPERATION); return;
    }
    c->operation_state=word((const void *)c->operation_ptr,0x70);
    c->ready_result=((ready_fn)c->original_ready)((void *)c->operation_ptr);
    c->iq_ready=byte((const void *)c->iq_ptr,8);
    c->iq_shading=word((const void *)c->iq_ptr,0x20);
    if(action==NX_CS_DEFAULT) {
        if(c->ready_result==0x20000019U) {
            finish(c,seq,NX_CS_REFUSED,NX_CS_ELECTRONIC_READY); return;
        }
        if(c->operation_state!=c->detached_state) {
            finish(c,seq,NX_CS_REFUSED,NX_CS_UNKNOWN_LENS_STATE); return;
        }
        /* Both must already be empty: never rewrite stale shared lens state.
         * Other states require observation rather than a broader force gate. */
        if(c->iq_ready || c->iq_shading) {
            finish(c,seq,NX_CS_REFUSED,NX_CS_IQ_NOT_EMPTY); return;
        }
    } else if(action==NX_CS_STOCK) {
        if(c->ready_result!=0x20000019U || !c->iq_ready || !c->iq_shading) {
            finish(c,seq,NX_CS_REFUSED,NX_CS_STOCK_NOT_READY); return;
        }
    } else { finish(c,seq,NX_CS_REFUSED,NX_CS_REQUEST_CANCELLED); return; }
    c->active_pp=(unsigned)pp;
    __atomic_store_n(&c->active_tid,c->update_tid,__ATOMIC_RELEASE);
    /* DEFAULT/STOCK keep the stock Init call with the real IQ. MANUAL
     * never reaches attempt(): it is observed in Update and acted on
     * only at the natural Init PLT entry (nx_cs_ram_init below). */
    ((init_fn)c->original_init)(pp);
    __atomic_store_n(&c->active_tid,0U,__ATOMIC_RELEASE); c->active_pp=0;
    c->flags_after=word(pp,0x18);
    if(c->operation_ptr!=word((const void *)c->operation_slot,0) ||
       c->iq_ptr!=word((const void *)c->iq_slot,0)) {
        finish(c,seq,NX_CS_FAILED,NX_CS_STATE_CHANGED); return;
    }
    c->ready_after=((ready_fn)c->original_ready)((void *)c->operation_ptr);
    c->iq_ready_after=byte((const void *)c->iq_ptr,8);
    c->iq_shading_after=word((const void *)c->iq_ptr,0x20);
    if(c->operation_state!=word((const void *)c->operation_ptr,0x70) ||
       c->ready_result!=c->ready_after || c->iq_ready!=c->iq_ready_after ||
       c->iq_shading!=c->iq_shading_after) {
        finish(c,seq,NX_CS_FAILED,NX_CS_STATE_CHANGED); return;
    }
    if(c->common_calls!=1 || c->info_calls!=1 || c->onoff_calls!=1 ||
       c->onoff_arg!=1 || c->order!=27U) {
        finish(c,seq,NX_CS_FAILED,NX_CS_MISSING_RECEIPT); return;
    }
    if(c->common_rc) {
        finish(c,seq,NX_CS_FAILED,NX_CS_SUBMISSION_FAILED); return;
    }
    /* Only common_init has a result. The two void calls are observations,
     * not acknowledgement of hardware success or DMA/color correctness. */
    finish(c,seq,NX_CS_SUBMITTED,NX_CS_OK);
}
/* MANUAL observation in Update: stability signature and bounded age
 * only. This never calls Init and never submits; a pending MANUAL is
 * consumed later, at the natural Init PLT entry, or refused here when
 * the observed state can never be selected (wrong pp, 3D, mode>3, bad
 * geometry, electronic/unknown lens, half-empty IQ, age bound). The
 * age bound counts Update observations (NX_CS_MANUAL_MAX_AGE), not
 * wall-clock seconds: with no Update traffic it never expires, with
 * none it also never proves stability. Mode 0 needs no stable count
 * (the Still chain has no Update before Init); its bound is the same
 * observation age, taken at this natural Init moment. */
static void manual_sig_snapshot(volatile struct nx_cs_ram_config *c,void *pp) {
    manual_iq_ptr=c->iq_ptr;manual_op_ptr=c->operation_ptr;
    manual_shading=c->iq_shading;manual_ready_result=c->ready_result;
    manual_backing=word(pp,0);manual_mode=c->mode;
    manual_width=c->width;manual_height=c->height;
}
static int manual_sig_matches(volatile struct nx_cs_ram_config *c,void *pp) {
    return manual_iq_ptr==c->iq_ptr && manual_op_ptr==c->operation_ptr &&
           manual_shading==c->iq_shading && manual_ready_result==c->ready_result &&
           manual_backing==word(pp,0) && manual_mode==c->mode &&
           manual_width==c->width && manual_height==c->height;
}
static void manual_sig_clear(void) {
    manual_iq_ptr=0;manual_op_ptr=0;manual_shading=0;manual_ready_result=0;
    manual_backing=0;manual_mode=0;manual_width=0;manual_height=0;
}
/* One age tick per observed Update for this request, whatever the
 * branch: a request that never meets a natural Init must still expire
 * (observation count bound, not seconds), and any interrupted
 * observation (DMA-pending, missing objects, double-empty) discards
 * the previous stability signature so a returning state must collect
 * 3 fresh consecutive matches before it can be selected. */
static int manual_expired(volatile struct nx_cs_ram_config *c,unsigned seq) {
    if(c->request_action!=NX_CS_SWITCH && manual_age>=NX_CS_MANUAL_MAX_AGE) {
        manual_reset();finish(c,seq,NX_CS_REFUSED,NX_CS_MANUAL_TIMEOUT);return 1;
    }
    return 0;
}
/* An adapter can hold GPIO88 low with raw -2. Require the matching
 * stock IsModuleReady result, and keep one-shot requests detach-only. */
static int manual_state(volatile struct nx_cs_ram_config *c,unsigned raw,unsigned rr) {
    return (raw==c->detached_state && rr!=0x20000019U) ||
           (c->request_action==NX_CS_SWITCH && raw==0xfffffffeU && rr==0x2000001aU);
}
static void observe_manual(volatile struct nx_cs_ram_config *c,void *pp,unsigned seq) {
    c->reason=NX_CS_OK; c->phase=NX_CS_PENDING; c->update_tid=tid();
    /* Same counter hygiene as attempt(): a refusal must not inherit the
     * previous request's receipts. manual_pending() re-mirrors age. */
    c->common_calls=0;c->info_calls=0;c->onoff_calls=0;c->order=0;
    c->common_rc=0xffffffffU;c->info_rc=0xffffffffU;c->onoff_rc=0xffffffffU;
    c->source_ptr=0;c->source_bytes=0;c->source_lut_kind=0;c->onoff_arg=0;
    c->operation_ptr=word((const void *)c->operation_slot,0);
    c->iq_ptr=word((const void *)c->iq_slot,0);
    if(!pp || (unsigned)pp!=word((const void *)c->pp_slot,0)) {
        c->mode=0;c->three_dimensional=0;c->width=0;c->height=0;
        c->flags_before=0;c->flags_after=0;c->operation_state=0;
        c->ready_result=0;c->iq_ready=0;c->iq_shading=0;
        manual_reset();manual_clear_active();
        finish(c,seq,NX_CS_REFUSED,NX_CS_WRONG_PP); return;
    }
    c->mode=word(pp,0x2c); c->three_dimensional=byte(pp,0x14);
    c->flags_before=word(pp,0x18); c->flags_after=c->flags_before;
    c->width=short_word(pp,0x44); c->height=short_word(pp,0x48);
    if(c->three_dimensional) {
        manual_reset();manual_clear_active();finish(c,seq,NX_CS_REFUSED,NX_CS_NOT_2D);return;
    }
    if(c->mode>3) {
        manual_reset();manual_clear_active();finish(c,seq,NX_CS_REFUSED,NX_CS_UNREVIEWED_MODE);return;
    }
    if(manual_seq!=seq) { manual_reset(); manual_seq=seq; }
    if(manual_age<NX_CS_MANUAL_MAX_AGE) manual_age++;
    if(c->flags_before&2U) { /* DMA pending: interrupted observation. */
        manual_count=0; manual_sig_clear();
        if(manual_expired(c,seq)) return;
        manual_pending(c,c->operation_ptr?byte((const void *)c->operation_ptr,0xae):0); return;
    }
    unsigned columns=(c->width>>6)+1U+((c->width&63U)!=0);
    unsigned rows=((c->height>>6)+2U+((c->height&63U)!=0))&~1U;
    if(!(c->flags_before&1U) || !word(pp,0) || !c->width || !c->height ||
       columns>256 || rows>256 || columns*rows*8U>0x27c00U) {
        manual_reset();manual_clear_active();finish(c,seq,NX_CS_REFUSED,NX_CS_BAD_GEOMETRY);return;
    }
    if(!c->operation_ptr || !c->iq_ptr) { /* cannot observe yet: interrupted. */
        manual_count=0; manual_sig_clear();
        if(manual_expired(c,seq)) return;
        manual_pending(c,0); return;
    }
    c->operation_state=word((const void *)c->operation_ptr,0x70);
    c->ready_result=((ready_fn)c->original_ready)((void *)c->operation_ptr);
    c->iq_ready=byte((const void *)c->iq_ptr,8);
    c->iq_shading=word((const void *)c->iq_ptr,0x20);
    if(c->ready_result==0x20000019U) {
        manual_reset();manual_clear_active();finish(c,seq,NX_CS_REFUSED,NX_CS_ELECTRONIC_READY);return;
    }
    if(!manual_state(c,c->operation_state,c->ready_result)) {
        manual_reset();manual_clear_active();finish(c,seq,NX_CS_REFUSED,NX_CS_UNKNOWN_LENS_STATE);return;
    }
    unsigned warm=byte((const void *)c->operation_ptr,0xae);
    if(!c->iq_ready && !c->iq_shading) {
        /* Double-empty: handled by the verified stock passthrough at
         * the natural Init, but it ages the request like every other
         * observation and discards any prior stability signature. */
        manual_count=0; manual_sig_clear(); manual_empty_ready=1;
        if(manual_expired(c,seq)) return;
        manual_pending(c,warm); return;
    }
    if(!c->iq_ready || !c->iq_shading) { /* half-empty: transition, never submit. */
        manual_reset();manual_clear_active();finish(c,seq,NX_CS_REFUSED,NX_CS_IQ_HALF_EMPTY);return;
    }
    manual_empty_ready=0;
    if(!c->mode) { /* mode 0: pending for the Init-moment gain decision. */
        if(manual_expired(c,seq)) return;
        manual_pending(c,warm);return;
    }
    if(warm!=1U) {
        manual_count=0;manual_sig_snapshot(c,pp);
    } else if(manual_sig_matches(c,pp)) { if(manual_count<3U) manual_count++; }
    else { manual_count=1;manual_sig_snapshot(c,pp); }
    if(manual_expired(c,seq)) return; /* bounded even once stable */
    manual_pending(c,warm);
}
typedef unsigned (*gain_fn)(void);
/* Natural-Init gate. The session switch uses only this submission path.
 * Every entry first supersedes any suppression binding and bumps the
 * Init generation, so a same-object rebuild, a relocated backing, an
 * electronic reconnect or a cancelled/disabled request can never be
 * suppressed by a stale binding. Only a MANUAL request still pending
 * (undone, enabled, claimed by this entry) may select; every other
 * entry is an unrecorded stock passthrough by the original Init.
 * Selection re-reads geometry/mode/backing at this Init moment:
 * modes 1..3 require warm==1 and the >=3-stable signature still
 * matching; mode 0 requires only detached/non-electronic/2D/geometry
 * and reads IQ_AE_GetCaptureCSGain() here, filling (gain<<5)&0xffe0.
 * A double-empty IQ is consumed by a recorded stock passthrough.
 * Receipts (single common/info/onoff, order, source ptr/bytes, common
 * return code) and the before/after lens/IQ state are re-verified on
 * this thread before SUBMITTED is reported or a binding is created;
 * a failed submission creates no suppression. If busy is already
 * claimed by a concurrent attempt claiming this entry would borrow
 * another thread's receipts, so it passes through unrecorded and the
 * request stays pending for its owning flow. No common operation/pp
 * mutex is assumed here. The switch never injects an extra Init from Update. */
void nx_cs_ram_init(void *pp) {
    volatile struct nx_cs_ram_config *c=cfg(); enter(c);
    /* Atomic generation bump: every entry (including a nested or
     * concurrent one that loses the busy claim below) advances the
     * generation, which is exactly how a claimed outer entry later
     * detects that another Init interrupted it. Unclaimed entries
     * write no other status field, so they cannot corrupt an outer
     * entry's snapshot or borrow its receipts. */
    unsigned mygen=__atomic_add_fetch(&init_gen,1U,__ATOMIC_ACQ_REL);
    c->init_gen=mygen;
    if(manual_active) manual_clear_active();
    if(!pp) { leave(c); return; }
    if(!c->enabled) { ((init_fn)c->original_init)(pp); leave(c); return; }
    unsigned seq=__atomic_load_n(&c->request_seq,__ATOMIC_ACQUIRE);
    /* A subsequent stock Init supersedes the previous submission. Rearm
     * only a successful session, never a refusal, cancellation or failure. */
    if(c->request_action==NX_CS_SWITCH && seq && seq==c->done_seq &&
       c->phase==NX_CS_SUBMITTED && !c->busy && seq!=0xffffffffU) {
        unsigned old=seq;
        if(__atomic_compare_exchange_n(&c->request_seq,&old,seq+1,0,__ATOMIC_ACQ_REL,__ATOMIC_RELAXED)) {
            seq++; c->phase=NX_CS_PENDING;
        }
    }
    if((c->request_action!=NX_CS_MANUAL && c->request_action!=NX_CS_SWITCH) || !seq || seq==c->done_seq) {
        ((init_fn)c->original_init)(pp); leave(c); return;
    }
    unsigned pp_expect=word((const void *)c->pp_slot,0);
    unsigned iq_ptr=word((const void *)c->iq_slot,0);
    unsigned op_ptr=word((const void *)c->operation_slot,0);
    unsigned mode=word(pp,0x2c), dim3=byte(pp,0x14);
    unsigned width=short_word(pp,0x44), height=short_word(pp,0x48);
    unsigned backing=word(pp,0), flags_before=word(pp,0x18);
    unsigned columns=(width>>6)+1U+((width&63U)!=0);
    unsigned rows=((height>>6)+2U+((height&63U)!=0))&~1U;
    unsigned bytes=columns*rows*8U;
    /* verdict: 0 keep pending, 1 select, 2 verified empty passthrough,
     * 3 consume-refuse (reason in refuse_reason) */
    unsigned verdict=0, refuse_reason=NX_CS_OK;
    unsigned raw=0, rr=0, iqready=0, shading=0, warm=0;
    int have_state=0;
    if((unsigned)pp!=pp_expect) { verdict=3; refuse_reason=NX_CS_WRONG_PP; }
    else if(dim3) { verdict=3; refuse_reason=NX_CS_NOT_2D; }
    else if(mode>3) { verdict=3; refuse_reason=NX_CS_UNREVIEWED_MODE; }
    else if(!iq_ptr || !op_ptr) { /* keep pending */ }
    else {
        have_state=1;
        raw=word((const void *)op_ptr,0x70);
        rr=((ready_fn)c->original_ready)((void *)op_ptr);
        iqready=byte((const void *)iq_ptr,8);
        shading=word((const void *)iq_ptr,0x20);
        warm=byte((const void *)op_ptr,0xae);
        if(rr==0x20000019U) { verdict=3; refuse_reason=NX_CS_ELECTRONIC_READY; }
        else if(!manual_state(c,raw,rr)) { verdict=3; refuse_reason=NX_CS_UNKNOWN_LENS_STATE; }
        else if(!backing || !width || !height || columns>256 || rows>256 || bytes>0x27c00U) { verdict=3; refuse_reason=NX_CS_BAD_GEOMETRY; }
        else if(!iqready && !shading) { verdict=2; }
        else if(!iqready || !shading) { verdict=3; refuse_reason=NX_CS_IQ_HALF_EMPTY; }
        else if(!mode) { verdict=1; }
        else if(warm==1U && manual_seq==seq && manual_count>=3U &&
                manual_iq_ptr==iq_ptr && manual_op_ptr==op_ptr &&
                manual_shading==shading && manual_ready_result==rr &&
                manual_backing==backing && manual_mode==mode &&
                manual_width==width && manual_height==height) { verdict=1; }
        /* else: not stably observed yet -> keep pending */
    }
    if(c->request_action==NX_CS_SWITCH && verdict==1 &&
       ((flags_before&2U) || c->inflight!=1 || (backing&3U) || backing>0xffffffffU-bytes))
        verdict=0;
    if(!verdict) { ((init_fn)c->original_init)(pp); leave(c); return; }
    unsigned expected=0;
    if(!__atomic_compare_exchange_n(&c->busy,&expected,1U,0,__ATOMIC_ACQUIRE,__ATOMIC_RELAXED)) {
        ((init_fn)c->original_init)(pp); leave(c); return;
    }
    /* Lifecycle recheck BEFORE publishing any status or touching the
     * counters: between the entry snapshot (seq/done read, ready call)
     * and this claim, a nested/concurrent Init may already have
     * settled this very request (submitted or timed out) and released
     * busy. Mode 0 and double-empty verdicts do not depend on the
     * stability counter, so they would otherwise re-submit with the
     * stale seq and overwrite that settlement. A settled or
     * generation-advanced request is never candidate-filled here:
     * release and pass through to the stock Init unrecorded. */
    if(__atomic_load_n(&init_gen,__ATOMIC_ACQUIRE)!=mygen || !c->enabled ||
       (c->request_action!=NX_CS_MANUAL && c->request_action!=NX_CS_SWITCH) ||
       __atomic_load_n(&c->request_seq,__ATOMIC_ACQUIRE)!=seq ||
       __atomic_load_n(&c->done_seq,__ATOMIC_ACQUIRE)==seq) {
        __atomic_store_n(&c->busy,0U,__ATOMIC_RELEASE);
        ((init_fn)c->original_init)(pp); leave(c); return;
    }
    /* Claimed: only now publish the snapshot into status, then re-read
     * pp-expectation, singleton slots and pp geometry/backing. Any
     * change since the entry snapshot means this entry no longer
     * describes the current Init: release and pass through unrecorded
     * with the request still pending, instead of consuming it (or,
     * for a selection, submitting into the wrong backing). */
    c->mode=mode; c->three_dimensional=dim3; c->width=width; c->height=height;
    c->flags_before=flags_before; c->flags_after=flags_before;
    c->operation_ptr=op_ptr; c->iq_ptr=iq_ptr;
    if(have_state) {
        c->operation_state=raw; c->ready_result=rr;
        c->iq_ready=iqready; c->iq_shading=shading;
    }
    if(word((const void *)c->pp_slot,0)!=pp_expect ||
       word((const void *)c->iq_slot,0)!=iq_ptr ||
       word((const void *)c->operation_slot,0)!=op_ptr ||
       word(pp,0x2c)!=mode || byte(pp,0x14)!=dim3 ||
       short_word(pp,0x44)!=width || short_word(pp,0x48)!=height ||
       word(pp,0)!=backing) {
        __atomic_store_n(&c->busy,0U,__ATOMIC_RELEASE);
        ((init_fn)c->original_init)(pp); leave(c); return;
    }
    c->common_calls=0;c->info_calls=0;c->onoff_calls=0;c->order=0;
    c->common_rc=0xffffffffU;c->info_rc=0xffffffffU;c->onoff_rc=0xffffffffU;
    c->source_ptr=0;c->source_bytes=0;c->source_lut_kind=0;c->onoff_arg=0;
    if(verdict==3) {
        ((init_fn)c->original_init)(pp); /* unrecorded passthrough */
        c->flags_after=word(pp,0x18);
        manual_reset();
        finish(c,seq,NX_CS_REFUSED,refuse_reason); leave(c); return;
    }
    unsigned fill_word=0x2000U;
    if(verdict==1 && !mode && !c->original_gain) {
        __atomic_store_n(&c->busy,0U,__ATOMIC_RELEASE);
        ((init_fn)c->original_init)(pp); leave(c); return;
    }
    c->update_tid=tid();
    c->active_pp=(unsigned)pp;
    __atomic_store_n(&c->active_tid,c->update_tid,__ATOMIC_RELEASE);
    if(verdict==1) {
        if(!mode) {
            unsigned gain=((gain_fn)c->original_gain)();
            c->capture_gain=gain; fill_word=(gain<<5)&0xffe0U;
        }
        if(c->request_action==NX_CS_SWITCH &&
           (c->inflight!=1 || init_gen!=mygen || (word(pp,0x18)&2U) ||
            word(pp,0)!=backing || word((const void *)c->operation_slot,0)!=op_ptr ||
            word((const void *)c->iq_slot,0)!=iq_ptr ||
            word((const void *)op_ptr,0x70)!=raw || byte((const void *)iq_ptr,8)!=iqready ||
            word((const void *)iq_ptr,0x20)!=shading ||
            ((ready_fn)c->original_ready)((void *)op_ptr)!=rr)) {
            __atomic_store_n(&c->active_tid,0U,__ATOMIC_RELEASE);c->active_pp=0;
            manual_reset();finish(c,seq,NX_CS_REFUSED,NX_CS_STATE_CHANGED);
            ((init_fn)c->original_init)(pp);leave(c);return;
        }
        direct_default(pp,columns,rows,fill_word);
    } else {
        ((init_fn)c->original_init)(pp);
    }
    __atomic_store_n(&c->active_tid,0U,__ATOMIC_RELEASE); c->active_pp=0;
    c->flags_after=word(pp,0x18);
    /* Never overwrite a settlement made by another flow while this
     * entry was submitting (e.g. loader cancellation): if this seq is
     * already done or superseded, drop busy silently - no finish, no
     * binding, no second passthrough (this entry already submitted). */
    if(__atomic_load_n(&c->done_seq,__ATOMIC_ACQUIRE)==seq ||
       __atomic_load_n(&c->request_seq,__ATOMIC_ACQUIRE)!=seq) {
        __atomic_store_n(&c->busy,0U,__ATOMIC_RELEASE); leave(c); return;
    }
    /* Interruption check BEFORE dereferencing op/iq again: generation,
     * singleton slots, pp identity and pp geometry/backing must all
     * still be this entry's. A nested same-thread entry (recorded into
     * this thread's receipts) or a concurrent entry (unrecorded) both
     * advance the generation, so either fails here with no binding
     * and no stale-object dereference. */
    if(__atomic_load_n(&init_gen,__ATOMIC_ACQUIRE)!=mygen ||
       word((const void *)c->operation_slot,0)!=op_ptr ||
       word((const void *)c->iq_slot,0)!=iq_ptr ||
       word((const void *)c->pp_slot,0)!=pp_expect ||
       word(pp,0x2c)!=mode || byte(pp,0x14)!=dim3 ||
       short_word(pp,0x44)!=width || short_word(pp,0x48)!=height ||
       word(pp,0)!=backing) {
        manual_reset();finish(c,seq,NX_CS_FAILED,NX_CS_STATE_CHANGED);leave(c);return;
    }
    c->ready_after=((ready_fn)c->original_ready)((void *)op_ptr);
    c->iq_ready_after=byte((const void *)iq_ptr,8);
    c->iq_shading_after=word((const void *)iq_ptr,0x20);
    if(raw!=word((const void *)op_ptr,0x70) || rr!=c->ready_after ||
       iqready!=c->iq_ready_after || shading!=c->iq_shading_after) {
        manual_reset();finish(c,seq,NX_CS_FAILED,NX_CS_STATE_CHANGED);leave(c);return;
    }
    if(c->common_calls!=1 || c->info_calls!=1 || c->onoff_calls!=1 ||
       c->onoff_arg!=1 || c->order!=27U || c->source_ptr!=backing ||
       c->source_bytes!=bytes || c->source_lut_kind!=3U) {
        manual_reset();finish(c,seq,NX_CS_FAILED,NX_CS_MISSING_RECEIPT);leave(c);return;
    }
    if(c->common_rc) {
        manual_reset();finish(c,seq,NX_CS_FAILED,NX_CS_SUBMISSION_FAILED);leave(c);return;
    }
    if(verdict==1) {
        manual_active=1;active_pp=(unsigned)pp;active_iq=iq_ptr;
        active_op=op_ptr;active_shading=shading;
        active_mode=mode;active_width=width;active_height=height;
        active_backing=backing;active_init_gen=mygen;active_seq=seq;
    }
    manual_reset();
    finish(c,seq,NX_CS_SUBMITTED,NX_CS_OK);
    leave(c);
}
void nx_cs_ram_update(void *pp,unsigned force) {
    volatile struct nx_cs_ram_config *c=cfg(); enter(c);
    __atomic_add_fetch(&c->total_updates,1U,__ATOMIC_RELAXED);
    if(!c->enabled) {
        manual_clear_active(); manual_reset(); c->ready_after=0;
        ((update_fn)c->original_update)(pp,force); leave(c); return;
    }
    unsigned seq=__atomic_load_n(&c->request_seq,__ATOMIC_ACQUIRE);
    if(seq && seq!=c->done_seq) {
        unsigned expected=0;
        if(__atomic_compare_exchange_n(&c->busy,&expected,1U,0,__ATOMIC_ACQUIRE,__ATOMIC_RELAXED)) {
            if(c->request_action==NX_CS_MANUAL || c->request_action==NX_CS_SWITCH) observe_manual(c,pp,seq);
            else attempt(c,pp,seq,c->request_action);
        }
    }
    if(c->request_action==NX_CS_SWITCH && c->phase==NX_CS_SUBMITTED) {
        unsigned op=word((const void *)c->operation_slot,0);
        if(!op || word((const void *)op,0x70)!=c->operation_state ||
           !manual_state(c,c->operation_state,((ready_fn)c->original_ready)((void *)op))) {
            manual_clear_active();c->reason=NX_CS_ELECTRONIC_READY;c->phase=NX_CS_REFUSED;
        }
    }
    if(manual_active) {
        unsigned iq_ptr=0; int suppress=0;
        if(c->request_action!=NX_CS_NONE && active_seq==c->request_seq &&
           pp && (unsigned)pp==active_pp && (unsigned)pp==word((const void *)c->pp_slot,0) &&
           word(pp,0x2c)==active_mode && short_word(pp,0x44)==active_width &&
           short_word(pp,0x48)==active_height && !byte(pp,0x14) &&
           word(pp,0)==active_backing && __atomic_load_n(&init_gen,__ATOMIC_ACQUIRE)==active_init_gen) {
            unsigned op_ptr=word((const void *)c->operation_slot,0);
            iq_ptr=word((const void *)c->iq_slot,0);
            if(iq_ptr && op_ptr==active_op && iq_ptr==active_iq) {
                unsigned raw=word((const void *)op_ptr,0x70);
                unsigned rr=((ready_fn)c->original_ready)((void *)op_ptr);
                if(raw==c->operation_state && manual_state(c,raw,rr) && byte((const void *)iq_ptr,8) &&
                   word((const void *)iq_ptr,0x20)==active_shading) {
                    suppress=1; c->ready_after=rr; /* suppression mirror for status */
                }
            }
        }
        if(suppress) {
            /* Stock UpdateCsParam with iq ready=0 returns before any
             * table/flag/UDD effect; its IQ singleton is already non-null
             * here (iq_ptr==active_iq), so skipping the call is that exact
             * no-op without touching iq_slot. (A null param singleton
             * would only defer its lazy construction to the next
             * legitimate stock caller.) All non-suppressed Updates below
             * still run the original Update with its own side effects. */
            leave(c); return;
        }
        manual_clear_active(); c->ready_after=0; /* mismatch/lifecycle: never revive */
    }
    ((update_fn)c->original_update)(pp,force);
    leave(c);
}
