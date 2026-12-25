/* NX300M 1.15. The Still recipe owns a separate full-resolution output,
 * upstream of screennail, thumbnail and JPEG. Never borrow preview scratch.
 * Texture scratch lives in the loader work mapping tail (see ram.h): slot
 * i uses the i-th page-aligned block past NX_SFR_WORK_BYTES, so every
 * reservation owns its work for as long as its state machine holds it and
 * the 256 KiB blob stays unchanged. */
typedef char nx_sfr_still_stride_check[(
    NX_SFR_STILL_WORK_STRIDE>=sizeof(struct nx_tex_work))?1:-1];
static struct nx_tex_work *still_work_for_slot(unsigned slot) {
    struct nx_sfr_config *c=&nx_sfr_config;
    unsigned base=c->work_base;
    if(slot>=NX_SFR_STILL_SLOTS||c->profile!=NX_SFR_S2||!base||base%4096U||
       c->work_size!=NX_SFR_WORK_BYTES||base>~0U-NX_SFR_WORK_ALLOC_BYTES)
        return (void *)0;
    return (struct nx_tex_work *)(unsigned long)(
        base+NX_SFR_WORK_BYTES+slot*NX_SFR_STILL_WORK_STRIDE);
}
static unsigned still_site(unsigned lr) {
    return lr-(nx_sfr_config.mode_lr[NX_SFR_CREATE]-0x292c24U);
}
static volatile unsigned *still_state_at(struct nx_sfr_runtime *s,unsigned i) {
    return i?&s->still_extra[i-1].state:&s->still_pending;
}
static volatile unsigned *still_owner_at(struct nx_sfr_runtime *s,unsigned i) {
    return i?&s->still_extra[i-1].owner:&s->still_owner;
}
static volatile unsigned *still_param_at(struct nx_sfr_runtime *s,unsigned i) {
    return i?&s->still_extra[i-1].param:&s->still_param;
}
static volatile unsigned *still_recipe_at(struct nx_sfr_runtime *s,unsigned i) {
    return i?&s->still_extra[i-1].recipe:&s->still_recipe;
}
static volatile unsigned *still_started_at(struct nx_sfr_runtime *s,unsigned i) {
    return i?&s->still_extra[i-1].started:&s->still_started;
}
static volatile unsigned *still_fx_at(struct nx_sfr_runtime *s,unsigned i) {
    return i?&s->still_extra[i-1].fx:&s->still_fx;
}
static volatile unsigned *still_work_at(struct nx_sfr_runtime *s,unsigned i) {
    return i?&s->still_extra[i-1].work:&s->still_workth;
}
static volatile unsigned *still_generation_at(struct nx_sfr_runtime *s,unsigned i) {
    return i?&s->still_extra[i-1].generation:&s->still_generation;
}
static volatile unsigned *still_seq_at(struct nx_sfr_runtime *s,unsigned i) {
    return i?&s->still_extra[i-1].seq:&s->still_seq;
}
static unsigned still_load(const volatile unsigned *p) {
    return __atomic_load_n(p,__ATOMIC_ACQUIRE);
}
static void still_store(volatile unsigned *p,unsigned value) {
    __atomic_store_n(p,value,__ATOMIC_RELEASE);
}
static void still_clear_fields(struct nx_sfr_runtime *s,unsigned i) {
    still_store(still_owner_at(s,i),0);
    still_store(still_param_at(s,i),0);
    still_store(still_recipe_at(s,i),0);
    still_store(still_started_at(s,i),0);
    still_store(still_fx_at(s,i),0);
    still_store(still_work_at(s,i),~0U);
    still_store(still_generation_at(s,i),0);
    still_store(still_seq_at(s,i),0);
}
static void still_drop_slot(struct nx_sfr_runtime *s,unsigned i) {
    still_clear_fields(s,i);
    /* Publish EMPTY last: a builder may immediately reuse all cleared fields. */
    still_store(still_state_at(s,i),STILL_EMPTY);
}
static int still_claim_slot(struct nx_sfr_runtime *s,unsigned initial) {
    for(unsigned i=0;i<NX_SFR_STILL_SLOTS;++i) {
        volatile unsigned *st=still_state_at(s,i);
        if(__sync_bool_compare_and_swap(st,STILL_EMPTY,initial)) {
            still_clear_fields(s,i);
            still_store(still_work_at(s,i),~0U);
            return (int)i;
        }
    }
    return -1;
}
static int still_reclaim_expired(struct nx_sfr_runtime *s) {
    int best=-1;
    unsigned oldest=~0U;
    for(unsigned i=0;i<NX_SFR_STILL_SLOTS;++i) {
        if(still_load(still_state_at(s,i))!=STILL_EXPIRED) continue;
        unsigned started=still_load(still_started_at(s,i));
        if(best<0||started<oldest) { best=(int)i; oldest=started; }
    }
    if(best>=0&&__sync_bool_compare_and_swap(still_state_at(s,(unsigned)best),
                                             STILL_EXPIRED,STILL_BUILD)) {
        still_clear_fields(s,(unsigned)best);
        return best;
    }
    return -1;
}
/* WAIT reservations and dispatched-but-not-yet-entered PROCESS/COPY slots
 * expire on timeout; the expiring thread only CASes the state, so it can
 * never steal a slot whose ADE entry (PROCESS/COPY -> ACTIVE) won the race.
 * BUILD is synchronous in its maker and ACTIVE is executing its own ADE:
 * both are never expired or stolen here. EXPIRED never reads fx. Do not
 * touch any field after publishing it: a new builder may own it already. */
static void still_expire_pending(struct nx_sfr_runtime *s,unsigned now,unsigned owner,unsigned keep_param) {
    for(unsigned i=0;i<NX_SFR_STILL_SLOTS;++i) {
        volatile unsigned *st=still_state_at(s,i);
        unsigned state=still_load(st);
        if(state!=STILL_WAIT&&state!=STILL_PROCESS&&state!=STILL_COPY) continue;
        if(owner&&keep_param!=still_load(still_param_at(s,i))&&
           state!=STILL_WAIT&&still_load(still_owner_at(s,i))==owner) {
            /* This tid dispatched again: its previous invocation ended
             * without ADE (dispatch->ADE is synchronous on one thread), so
             * the pending entry is a closed leftover regardless of age. */
            __sync_bool_compare_and_swap(st,state,STILL_EXPIRED);
            continue;
        }
        unsigned started=still_load(still_started_at(s,i));
        if(now-started>NX_SFR_STILL_TIMEOUT_MS)
            __sync_bool_compare_and_swap(st,state,STILL_EXPIRED);
    }
}
static unsigned still_next_seq(struct nx_sfr_runtime *s) {
    return __sync_fetch_and_add(&s->still_dispatch_seq,1)+1U;
}
__attribute__((noinline)) int nx_sfr_make_effect(void *recipe,int source,unsigned ldc) {
    unsigned lr=(unsigned)__builtin_return_address(0)&~1U;
    enter();
    struct nx_sfr_config *c=&nx_sfr_config;
    struct nx_sfr_runtime *s=&nx_sfr_runtime;
    int (*make)(void *,int,unsigned)=(void *)c->original[NX_SFR_MAKE_EFFECT];
    unsigned (*mode)(void *)=(void *)c->original[NX_SFR_STILL_MODE];
    unsigned *r=recipe;
    unsigned fx=get(&c->fx);
    /* Only the call in createNormalRecipe, after B2Y. Recipe type +0x20,
     * effect mask +0x24 and CProcessParameter +0x0c belong to this shot. */
    /* Texture is a still-only operation: preview disabled (cfg.enabled=0)
     * must not disable it on photographs. */
    if(!nx_tex_active(fx)||still_site(lr)!=0x1fbf88U||source<0||c->profile!=NX_SFR_S2||
       c->probe_once||!nx_tex_valid(fx)||
       get(&s->control_pause)||get(&s->s2_fault)||get(&s->bridge.fault)||
       r[8]!=1||r[9]||!r[3]||mode((void *)r[3])) {
        int rc=make(recipe,source,ldc);
        leave();return rc;
    }
    unsigned now=session_ms();
    still_expire_pending(s,now,0,0);
    int idx=still_claim_slot(s,STILL_BUILD);
    if(idx<0) idx=still_reclaim_expired(s);
    if(idx<0) {
        /* Capacity exhausted by other active/pending shots: never steal their
         * work or settings; this one stays clean stock, once, with a counter. */
        __sync_fetch_and_add(&s->still_skipped,1);
        int rc=make(recipe,source,ldc);
        leave();return rc;
    }
    unsigned slot=(unsigned)idx;
    still_store(still_param_at(s,slot),r[3]);
    still_store(still_recipe_at(s,slot),(unsigned)(unsigned long)recipe);
    still_store(still_fx_at(s,slot),fx);
    still_store(still_generation_at(s,slot),get(&c->generation));
    still_store(still_started_at(s,slot),now);
    /* Let the stock builder allocate path 41 and register its own YCC
     * get/free callbacks. Do not write UserData or the global filter mode. */
    r[9]=4;
    int rc=make(recipe,source,ldc);
    r[9]=0;
    /* BUILD is private until WAIT or EMPTY is published. */
    if(rc>=0) {
        still_store(still_state_at(s,slot),STILL_WAIT);
        __sync_fetch_and_add(&s->still_inserted,1);
    } else {
        still_drop_slot(s,slot);
        __sync_fetch_and_add(&s->still_errors,1);
    }
    leave();return rc;
}
static unsigned still_dispatch(unsigned lr,void *param,unsigned mode) {
    struct nx_sfr_runtime *s=&nx_sfr_runtime;
    if(mode||still_site(lr)!=0x2a8154U)return mode;
    unsigned now=session_ms();
    unsigned owner=tid((void *)0);
    if(!owner)return mode;
    /* Expire timed-out reservations, plus this tid's dispatched-but-never-
     * entered leftovers from an invocation that returned before ADE. A
     * pending entry for this very param is a duplicate mode read for the
     * invocation already dispatched, not a leftover: keep it. */
    still_expire_pending(s,now,owner,(unsigned)(unsigned long)param);
    unsigned key=(unsigned)(unsigned long)param;
    for(unsigned attempt=0;attempt<2;++attempt) {
        int match=-1,expired=-1,pending=-1;
        for(unsigned i=0;i<NX_SFR_STILL_SLOTS;++i) {
            unsigned st=still_load(still_state_at(s,i));
            if(st==STILL_WAIT&&still_load(still_param_at(s,i))==key) { match=(int)i; break; }
            if((st==STILL_PROCESS||st==STILL_COPY)&&
               still_load(still_owner_at(s,i))==owner&&
               still_load(still_param_at(s,i))==key&&pending<0) pending=(int)i;
            if(st==STILL_EXPIRED&&still_load(still_param_at(s,i))==key&&expired<0) expired=(int)i;
        }
        if(match>=0) {
            unsigned slot=(unsigned)match;
            if(!__sync_bool_compare_and_swap(still_state_at(s,slot),STILL_WAIT,STILL_BUILD))
                continue;
            if(still_load(still_param_at(s,slot))!=key) {
                still_store(still_state_at(s,slot),STILL_WAIT);
                continue;
            }
            still_store(still_owner_at(s,slot),owner);
            still_store(still_seq_at(s,slot),still_next_seq(s));
            still_store(still_work_at(s,slot),~0U);
            unsigned fx=still_load(still_fx_at(s,slot));
            unsigned gen=still_load(still_generation_at(s,slot));
            int stale=gen!=get(&nx_sfr_config.generation);
            if(stale||!fx||!nx_tex_active(fx)) {
                still_store(still_fx_at(s,slot),0);
                still_store(still_state_at(s,slot),STILL_COPY);
                __sync_fetch_and_add(&s->still_skipped,1);
            } else still_store(still_state_at(s,slot),STILL_PROCESS);
            /* PROCESS is only a pending-ADE marker: the slot's own scratch
             * (slot index) is fixed, so a second shot dispatching while the
             * first ADE runs keeps its own work either way. */
            return 1; /* processSmartFilter case 1 calls ADE mode 10 at 0x2a8240. */
        }
        if(pending>=0) return 1; /* Duplicate read: ADE already claimed. */
        if(expired>=0) {
            unsigned slot=(unsigned)expired;
            if(!__sync_bool_compare_and_swap(still_state_at(s,slot),STILL_EXPIRED,STILL_BUILD))
                continue;
            if(still_load(still_param_at(s,slot))!=key) {
                still_store(still_state_at(s,slot),STILL_EXPIRED);
                continue;
            }
            still_store(still_owner_at(s,slot),owner);
            still_store(still_seq_at(s,slot),still_next_seq(s));
            still_store(still_fx_at(s,slot),0);
            still_store(still_work_at(s,slot),~0U);
            still_store(still_state_at(s,slot),STILL_COPY);
            __sync_fetch_and_add(&s->still_skipped,1);
            return 1;
        }
        break;
    }
    /* No matching reservation (WAIT or retained EXPIRED param): this is a
     * genuine stock node at the mode-0 site, unrelated to any inserted
     * still. Pass the stock mode through untouched; a late inserted node
     * whose reservation expired is matched above by param and clean-copied
     * there, never by forcing every unmatched node into ADE. */
    return mode;
}
#ifdef NX_SFR_MIST_NEON
void nx_mist_copy_neon(unsigned char *,const unsigned char *,unsigned);
#endif
static void still_copy_plane(unsigned dst,unsigned src,unsigned bytes) {
    if(dst==src)return;
#ifdef NX_SFR_MIST_NEON
    if(nx_sfr_config.still_neon && !(bytes&127) && !((dst|src)&15)) {
        nx_mist_copy_neon((void *)dst,(const void *)src,bytes);
        return;
    }
#endif
    /* Full-size 4:2:2 is about 40 MB. Use aligned words for stock buffers. */
    if(!((dst|src|bytes)&3U)) {
        unsigned *restrict d=(void *)dst;
        const unsigned *restrict p=(const void *)src;
        unsigned words=bytes/4;
#if defined(__arm__) && !defined(__thumb__)
        /* Copy one 32-byte group at a time without requiring NEON. */
        for(;words>=8;words-=8)
            __asm__ volatile("ldmia %0!, {r2-r6,r8,r10,r12}\n\t"
                             "stmia %1!, {r2-r6,r8,r10,r12}"
                             : "+&r"(p), "+&r"(d) :
                             : "r2","r3","r4","r5","r6","r8","r10","r12","memory");
#endif
        while(words--)*d++=*p++;
    } else copy((void *)dst,(const void *)src,bytes);
}
static int still_flush_planes(void *image,unsigned y,unsigned uv,unsigned bytes,unsigned uv_bytes,
                              unsigned start,unsigned *end) {
    const struct nx_sf_ipcs_api *a=&nx_sfr_config.api;
    struct nx_sfr_runtime *s=&nx_sfr_runtime;
    /* As in the preview adapter, join only adjacent validated ranges. */
    int adjacent=uv==y+bytes;
    int rc=a->flush(image,y,adjacent?bytes+uv_bytes:bytes);
    if(!rc&&!adjacent)rc=a->flush(image,uv,uv_bytes);
    *end=record_elapsed_ms(start,(void *)0,&s->still_cache_total_ms,&s->still_cache_max_ms);
    return rc;
}
#ifdef NX_SFR_MIST_NEON
void nx_texture_mix_neon(unsigned,const unsigned char *,unsigned char *,unsigned char *,
                         unsigned,unsigned,unsigned,unsigned,unsigned,struct nx_tex_work *);
void nx_mist_map_neon(unsigned,struct nx_tex_work *,const unsigned char *,unsigned,unsigned,unsigned);
void nx_mist_uv_neon(const struct nx_tex_work *,const unsigned char *,unsigned char *,
                     unsigned,unsigned,unsigned,unsigned);
void nx_mist_neon(unsigned,const unsigned char *,unsigned char *,unsigned,unsigned,unsigned,struct nx_tex_work *);
void nx_mist_grain_rows(unsigned,const unsigned char *,unsigned char *,unsigned,unsigned,
                        unsigned,unsigned,unsigned,const struct nx_tex_work *);

static int session_clock(unsigned,struct nx_ipct_time *);
static unsigned still_sample_us(void) {
    struct nx_ipct_time t;
    if(session_clock(1,&t))return 0;
    return t.sec*1000000U+t.nsec/1000U;
}
static int mist_grain_neon_cached=-1;
static __attribute__((noinline)) int still_mist_grain(unsigned fx,const unsigned char *src,unsigned char *dst,
                            unsigned w,unsigned h,unsigned stride,unsigned seed,
                            struct nx_tex_work *work) {
    unsigned rows=1u<<work->shift,first=0;
    int use_neon=mist_grain_neon_cached;
    /* Probe four tile rows once in ABBA order and cache the winner so
     * subsequent photos skip repeated runtime benchmarking. A failed
     * clock keeps the scalar path without poisoning the cache. */
    if(use_neon<0 && h>=16*rows) {
        unsigned best[2]={~0u,~0u},start=still_sample_us();
        int clock_ok=start!=0;
        for(unsigned i=0;i<4 && clock_ok;i++) {
            unsigned simd=i==1 || i==2;
            unsigned end=first+rows;
            if(simd)nx_mist_grain_rows(fx,src,dst,w,first,end,stride,seed,work);
            else nx_tex_render_prepared(fx,src,dst,0,w,first,end,stride,1,seed,work);
            first=end;
            unsigned now=still_sample_us();
            if(!now){clock_ok=0;break;}
            unsigned elapsed=now-start;
            if(elapsed<best[simd])best[simd]=elapsed;
            start=now;
        }
        if(clock_ok) {
            use_neon=best[1]<best[0]-(best[0]>>4);
            mist_grain_neon_cached=use_neon;
        } else {
            use_neon=0;
        }
    }
    if(use_neon>0) {
        nx_mist_grain_rows(fx,src,dst,w,first,h,stride,seed,work);
        return 0;
    }
    return nx_tex_render_prepared(fx,src,dst,0,w,first,h,stride,1,seed,work);
}
#endif
/* A single grain factor covers at least 4096 pixels at full resolution.
 * Map the 256 possible luma values once per tile. The caller supplies
 * disjoint planes and a width divisible by four. */
static void still_grain(unsigned fx,const unsigned char *src,unsigned char *dst,
                        unsigned w,unsigned h,unsigned stride,unsigned seed) {
    unsigned shift=nx_tex_scale_shift(w,h),step=1u<<shift;
    unsigned char lut[256];
    for(unsigned by=0;by<h;by+=step) {
        unsigned bottom=by+step<h?by+step:h;
        for(unsigned bx=0;bx<w;bx+=step) {
            int n=nx_tex_grain_factor(fx,bx>>shift,by>>shift,seed);
            unsigned last=bx+step<w?bx+step:w;
            for(int i=0;i<256;i++)lut[i]=nx_tex_clip(i+((n*i*(255-i)+524288)>>20));
            for(unsigned j=by;j<bottom;j++) {
                const unsigned char *in=src+j*stride;
                unsigned char *out=dst+j*stride;
                for(unsigned x=bx;x<last;x+=4) {
                    out[x]=lut[in[x]];
                    out[x+1]=lut[in[x+1]];
                    out[x+2]=lut[in[x+2]];
                    out[x+3]=lut[in[x+3]];
                }
                if(last==w)for(unsigned x=w;x<stride;x++)out[x]=in[x];
            }
        }
    }
}
static int still_pixels(void *image,unsigned fx,unsigned seed,struct nx_tex_work *work,unsigned seq) {
    const struct nx_sf_ipcs_api *a=&nx_sfr_config.api;
    unsigned w=a->width(image),h=a->height(image),stride=a->stride(image);
    unsigned sam=a->sampling(image);
    if(!w||!h||((w|h)&1)||w>stride||stride>8192||h>8192||sam>1)return -1;
    unsigned bytes=stride*h,uv_bytes=sam?bytes:bytes/2;
    unsigned sy=a->address(image,1),suv=a->address(image,3);
    unsigned dy=a->address(image,6),duv=a->address(image,8);
    /* The stock ADE_Image may expose contiguous or separate Y/CbCr planes.
     * Validate all four bases and ranges instead of assuming dst+bytes. */
    if(!sy||!suv||!dy||!duv||
       sy>~0U-bytes||dy>~0U-bytes||suv>~0U-uv_bytes||duv>~0U-uv_bytes)return -1;
    if(sy==dy&&suv==duv)return 1; /* Input is already the output. */
    if(!(sy+bytes<=suv||suv+uv_bytes<=sy)||
       !(dy+bytes<=duv||duv+uv_bytes<=dy)||
       !(sy+bytes<=dy||dy+bytes<=sy)||
       !(sy+bytes<=duv||duv+uv_bytes<=sy)||
       !(suv+uv_bytes<=dy||dy+bytes<=suv)||
       !(suv+uv_bytes<=duv||duv+uv_bytes<=suv))return -1;
    unsigned begin=session_ms(),input_end,output_end;
    int rc=still_flush_planes(image,sy,suv,bytes,uv_bytes,begin,&input_end);
    if(rc)return 2;
    if(fx&&!work)return 2;
    unsigned started=session_ms();
    still_copy_plane(duv,suv,uv_bytes);
    unsigned uv_end=session_ms();
    int tex=0;
    if(!fx)still_copy_plane(dy,sy,bytes);
    else if((fx&0xc0)&&!nx_tex_spatial(fx)&&!(w&3)&&nx_tex_scale_shift(w,h)>=6)
        still_grain(fx,(const void *)sy,(void *)dy,w,h,stride,seed);
#ifdef NX_SFR_MIST_NEON
    /* Fine cells cover at least 16 pixels, output spans start on half-cell
     * boundaries and process eight pixels at a time. */
    else if(nx_sfr_config.still_neon && nx_tex_spatial(fx) &&
            !(w&15) && !((sy|dy|stride)&7) && nx_tex_scale_shift(w,h)>=5) {
        if((fx&3)&&(fx&60)) {
            nx_mist_map_neon(fx,work,(const void *)sy,w,h,stride);
            if(nx_mist_scatter(work,fx,(const void *)sy,w,h,stride,(const void *)duv,sam?1:2,0,0))
                nx_mist_uv_neon(work,(const void *)sy,(void *)duv,w,h,stride,sam?1:2);
        }
        if(!nx_tex_plain_mist(fx)) {
            nx_texture_mix_neon(fx,(const void *)sy,(void *)dy,(void *)duv,w,h,stride,sam?1:2,seed,work);
        } else if(fx&0xc0) {
            tex=still_mist_grain(fx,(const void *)sy,(void *)dy,w,h,stride,seed,work);
        } else nx_mist_neon(fx,(const void *)sy,(void *)dy,w,h,stride,work);
    }
#endif
    else tex=nx_tex_render(fx,(const void *)sy,(void *)dy,(void *)duv,
                           w,h,stride,sam?1:2,seed,work);
    struct nx_sfr_runtime *s=&nx_sfr_runtime;
    unsigned done=record_elapsed_ms(started,&s->still_plane_calls,&s->still_plane_total_ms,&s->still_plane_max_ms);
    unsigned output_start=session_ms();
    int out=still_flush_planes(image,dy,duv,bytes,uv_bytes,output_start,&output_end);
    if(!out&&!tex&&seq&&input_end&&uv_end&&done&&output_end) {
        /* The loader reads low addresses first. Claim the trailing stamp
         * before writing and publish the leading stamp last. Never wait
         * for a slower dispatch or overwrite a newer sample. */
        struct nx_sfr_still_sample *r=&s->still_recent[seq%NX_SFR_STILL_RECENT];
        unsigned old=still_load(&r->committed);
        if((!old||(int)(seq-old)>0)&&__sync_bool_compare_and_swap(&r->seq,old,seq)) {
            r->fx=fx;r->begin_ms=begin;r->input_ms=input_end-begin;
            r->uv_ms=uv_end-started;r->render_ms=done-uv_end;
            r->output_ms=output_end-output_start;
            still_store(&r->committed,seq);
        }
    }
    /* A missing cache callback cannot be fixed by applying a stock effect. */
    return out||tex?2:0;
}
static int still_ade(unsigned lr,unsigned mode,void *image,int *result) {
    struct nx_sfr_runtime *s=&nx_sfr_runtime;
    if(mode!=10||still_site(lr)!=0x2a8244U)return 0;
    unsigned owner=tid((void *)0);
    if(!owner)return 0;
    /* Claim the newest pending dispatch for this tid (PROCESS/COPY), or,
     * if expiry raced ahead of this ADE, its EXPIRED leftover as a clean
     * copy. The CAS into ACTIVE is the point of no return: from here the
     * slot is executing and expiry/reclaim must never touch it. A leftover
     * from an invocation that returned before ADE can never win over the
     * current dispatch: dispatch expires same-tid pending entries, and
     * the dispatch sequence orders anything that remains. */
    int idx=-1;unsigned state=0,seq=0;
    for(unsigned attempt=0;attempt<2&&idx<0;++attempt) {
        int expired=-1;unsigned expired_seq=0;
        for(unsigned i=0;i<NX_SFR_STILL_SLOTS;++i) {
            unsigned st=still_load(still_state_at(s,i));
            unsigned mine=0;
            if((st==STILL_PROCESS||st==STILL_COPY)&&
               still_load(still_owner_at(s,i))==owner) mine=1;
            else if(st==STILL_EXPIRED&&still_load(still_owner_at(s,i))==owner) {
                unsigned eseq=still_load(still_seq_at(s,i));
                if(expired<0||eseq>expired_seq) { expired=(int)i; expired_seq=eseq; }
                continue;
            }
            if(!mine) continue;
            unsigned sq=still_load(still_seq_at(s,i));
            if(idx<0||sq>seq) { idx=(int)i; state=st; seq=sq; }
        }
        if(idx<0&&expired>=0) { idx=expired; state=STILL_EXPIRED; seq=expired_seq; }
        if(idx>=0) {
            if(__sync_bool_compare_and_swap(still_state_at(s,(unsigned)idx),state,STILL_ACTIVE)) {
                if(still_load(still_owner_at(s,idx))==owner && still_load(still_seq_at(s,idx))==seq)
                    break;
                still_store(still_state_at(s,idx),state);
            }
            idx=-1; state=0; seq=0;
        }
    }
    if(idx<0)return 0;
    unsigned slot=(unsigned)idx;
    int was_process=state==STILL_PROCESS;
    unsigned fx=was_process?still_load(still_fx_at(s,slot)):0;
    int demoted=0;
    struct nx_tex_work *work=(void *)0;
    if(was_process) {
        unsigned started=still_load(still_started_at(s,slot));
        unsigned nowms=session_ms();
        if(nowms&&nowms-started>NX_SFR_STILL_TIMEOUT_MS) { fx=0; demoted=1; }
        else if(!fx||!nx_tex_active(fx)) { fx=0; demoted=1; }
        else {
            /* Slot index is the scratch index: exclusive by state. */
            work=still_work_for_slot(slot);
            if(!work) { fx=0; demoted=1; }
            else still_store(still_work_at(s,slot),slot);
        }
    }
    unsigned seed=still_load(still_started_at(s,slot));
    int rc=still_pixels(image,fx,seed,work,seq);
    int out;
    if(rc<0) {
        /* Our synthetic node owns no stock layout fallback. If the planes
         * cannot be validated/copied safely, fail explicitly rather than
         * applying ADE to our node or handing an unfilled buffer onward. */
        __sync_fetch_and_add(&s->still_errors,1);
        out=rc;
    } else if(rc==2) {
        __sync_fetch_and_add(&s->still_errors,1);
        out=-1;
    } else {
        if(was_process) {
            if(demoted||rc)__sync_fetch_and_add(&s->still_skipped,1);
            else __sync_fetch_and_add(&s->still_textured,1);
        } else if(state==STILL_EXPIRED) __sync_fetch_and_add(&s->still_skipped,1);
        /* COPY reservations already accounted their skip at dispatch and
         * always return to EMPTY; a late node never revives a stale WAIT. */
        out=0;
    }
    still_drop_slot(s,slot);
    *result=out;return 1;
}
