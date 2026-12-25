/* Native API adapter. The VM replaces the UDD device boundary, not this
 * transaction, cache handoff, LUT upload or restoration implementation. */
#include "smartfilter_ipcs.h"
#ifdef NX_SFR_SESSION
#define NX_TEXTURE_PREVIEW_TINT_BOUNDS
#endif
#include "nx_texture.h"
#undef NX_TEXTURE_PREVIEW_TINT_BOUNDS

static void clear(void *p, unsigned n) { unsigned char *v=p; while(n--) *v++=0; }
static __attribute__((noinline)) void copy(void *to, const void *from, unsigned n) {
    unsigned char *d=to; const unsigned char *s=from;
    if (d==s) return;
    /* A busy capture still needs a clean preview frame. Equal offsets let
     * both pointers reach word alignment after at most three bytes. Keep
     * short forward overlaps bytewise so a block never reads ahead of a
     * write that supplies its input. */
    if(n>=32 && !(((unsigned long)d^(unsigned long)s)&3u) && (unsigned long)d-(unsigned long)s>=32u) {
        unsigned head=(-(unsigned long)d)&3u;
        n-=head;
#if defined(__clang__)
#pragma clang loop unroll(disable)
#endif
        while(head--) *d++=*s++;
#if defined(__arm__) && !defined(__thumb__)
        while(n>=32) {
            __asm__ volatile("ldmia %0!, {r2-r6,r8,r10,r12}\n\t"
                             "stmia %1!, {r2-r6,r8,r10,r12}"
                             : "+&r"(s), "+&r"(d) :
                             : "r2","r3","r4","r5","r6","r8","r10","r12","memory");
            n-=32;
        }
#else
        while(n>=4) {
            unsigned v;
            __builtin_memcpy(&v,s,4);
            __builtin_memcpy(d,&v,4);
            s+=4;d+=4;n-=4;
        }
#endif
    }
    while(n--) *d++=*s++;
}
static struct nx_sft_record *trace(struct nx_sf_ipcs *s) {
    return s->trace_current?s->trace_current():(void *)0;
}
static int failure(struct nx_sf_ipcs *s, int error) {
    ++s->failures; s->last_error=error;
    return error;
}
static void quarantine(struct nx_sf_ipcs *s, int error) {
    failure(s,error);
    __atomic_store_n(&s->bridge->fault,1,__ATOMIC_RELEASE);
    __atomic_store_n(&s->bridge->paused,1,__ATOMIC_RELEASE);
    __atomic_store_n(&s->bridge->stats.last_error,error,__ATOMIC_RELEASE);
}
static void release_locks(struct nx_sf_ipcs *s,struct nx_sft_record *r) {
    while(s->held) {
        unsigned i=--s->held;
        struct nx_sft_mark m=nx_sft_enter_stage(r,NX_SFT_UNLOCK);
        int rc=s->api.post(s->api.semaphore[i]);
        nx_sft_leave_stage(r,m,rc);
        if(rc) {
            if(r) { r->flags|=NX_SFT_F_UNLOCK; r->fault=1; }
            quarantine(s,-44);
        }
    }
}
int nx_sf_ipcs_init(struct nx_sf_ipcs *s, const struct nx_sf_ipcs_api *a, struct nx_sf_bridge *b) {
    if(!s||!a||!b||!a->trywait||!a->post||!a->open||!a->close||!a->reset||!a->ade_init||
       !a->write_lut||!a->ycc||!a->iq_initialize||!a->iq_process||!a->width||!a->height||
       !a->stride||!a->sampling||!a->address||!a->flush||a->rgb3d_index>=NX_SF_ADE_SWITCHES)
        return NX_SF_INVALID;
    for(unsigned i=0;i<NX_SF_IPCS_SEMAPHORES;++i) if(!a->semaphore[i]) return NX_SF_INVALID;
    for(unsigned i=0;i<NX_SF_ADE_SWITCHES;++i) if(!a->ade_switch[i]) return NX_SF_INVALID;
    /* trace_current deliberately stays NULL until the runtime's ensure sets it. */
    clear(s,sizeof *s); copy(&s->api,a,sizeof *a); s->bridge=b;
    return NX_SF_OK;
}
int nx_sf_ipcs_begin(void *opaque) {
    struct nx_sf_ipcs *s=opaque;
    struct nx_sft_record *r=trace(s);
    if(s->held||s->opened||s->touched) {
        if(r) r->path=NX_SFT_PATH_BUSY;
        return NX_SF_BUSY;
    }
    /* Same ascending order as the native wrappers; never wait in preview. */
    for(unsigned i=0;i<NX_SF_IPCS_SEMAPHORES;++i) {
        struct nx_sft_mark m=nx_sft_enter_stage(r,NX_SFT_TRY0+i);
        int rc=s->api.trywait(s->api.semaphore[i]);
        nx_sft_leave_stage(r,m,rc);
        if(rc) {
            if(r) r->path=NX_SFT_PATH_BUSY;
            ++s->busy; release_locks(s,r); return NX_SF_BUSY;
        }
        ++s->held;
    }
    for(unsigned i=0;i<NX_SF_ADE_SWITCHES;++i) s->saved_switch[i]=*s->api.ade_switch[i];
    ++s->transactions;
    return NX_SF_OK;
}

struct frame {
    unsigned y,uv,oy,ouv,bytes,chroma,w,h,stride;
    struct nx_tex_dirty_rows texture_uv;
    unsigned texture_start;
};
/* Only the single admitted preview frame uses this slot. Emergency
 * passthrough has fx=0 and cannot touch it or the static grain cache. */
#ifdef NX_SFR_SESSION
#include "smartfilter_ram.h"
/* The live frame runs inside the camera's IPCS transaction. Keep its cost
 * bounded even for an uncached output plane. Still/JPEG use nx_tex_yuv. */
static unsigned tex_last_fx,tex_overruns,tex_active,tex_cooldown;
#ifdef NX_SFR_MIST_NEON
static unsigned tex_trial,tex_best[2];
void nx_preview_map_neon(struct nx_tex_work *,const unsigned char *,unsigned,unsigned,unsigned,unsigned,int);
void nx_preview_luma_neon(struct nx_tex_work *,unsigned char *,unsigned,unsigned,unsigned,unsigned);
void nx_preview_luma_grain_neon(struct nx_tex_work *,unsigned char *,unsigned,unsigned,unsigned,unsigned,const short (*)[100]);
void nx_preview_detail_neon(struct nx_tex_work *,const unsigned char *,unsigned,unsigned,unsigned);
void nx_preview_mix_neon(const struct nx_tex_work *,unsigned char *,unsigned char *,unsigned,unsigned,
                         unsigned,unsigned,const short (*)[100],struct nx_tex_dirty_rows *);
#endif
static unsigned tex_us(void) {
    unsigned ts[2];
    register unsigned r0 __asm__("r0")=1;
    register unsigned r1 __asm__("r1")=(unsigned)ts;
    register unsigned r7 __asm__("r7")=263; /* CLOCK_MONOTONIC, ARM EABI */
    __asm__ volatile("svc 0" : "+r"(r0) : "r"(r1),"r"(r7) : "memory","cc");
    return r0?0:ts[0]*1000000u+ts[1]/1000u;
}
#if defined(__arm__) && defined(__ARM_FEATURE_DSP) && defined(__ARMEL__)
/* Per byte, (a+2*b+c+2)>>2 = ceil((floor((a+c)/2)+b)/2).
 * The parity correction never carries: an odd sum averages at most 254. */
static inline unsigned preview_blur4(unsigned a,unsigned b,unsigned c) {
    unsigned mid,out;
    __asm__("uhadd8 %0,%1,%2":"=r"(mid):"r"(a),"r"(c));
    __asm__("uhadd8 %0,%1,%2":"=r"(out):"r"(mid),"r"(b));
    return out+((mid^b)&0x01010101u);
}
#endif

static inline __attribute__((always_inline)) void preview_blur(unsigned char *map,unsigned cols,unsigned rows) {
#if defined(__arm__) && defined(__ARM_FEATURE_DSP) && defined(__ARMEL__)
    if (cols && !(cols&3u) && rows) {
        for (unsigned y=0;y<rows;y++) {
            unsigned char *p=map+y*NX_TEX_W;
            unsigned cur,next;
            __builtin_memcpy(&cur,p,4);
            unsigned prev=cur&255u;
            for (unsigned x=0;x<cols;x+=4) {
                if (x+4<cols) __builtin_memcpy(&next,p+x+4,4);
                else next=cur>>24;
                unsigned v=preview_blur4((cur<<8)|prev,cur,(cur>>8)|(next<<24));
                __builtin_memcpy(p+x,&v,4);
                prev=cur>>24;cur=next;
            }
        }
        for (unsigned x=0;x<cols;x+=4) {
            unsigned cur,next;
            __builtin_memcpy(&cur,map+x,4);
            unsigned prev=cur;
            for (unsigned y=0;y<rows;y++) {
                unsigned char *p=map+y*NX_TEX_W+x;
                if (y+1<rows) __builtin_memcpy(&next,p+NX_TEX_W,4);
                else next=cur;
                unsigned v=preview_blur4(prev,cur,next);
                __builtin_memcpy(p,&v,4);
                prev=cur;cur=next;
            }
        }
        return;
    }
#endif
    nx_tex_blur(map,cols,rows);
}
static void preview_detail(struct nx_tex_work *t,const unsigned char *y,unsigned w,
                        unsigned h,unsigned stride,unsigned fx,int simd) {
    unsigned s=nx_tex_scale_shift(w,h),step=1u<<s;
    t->shift=s;t->cols=(w+step-1)>>s;t->rows=(h+step-1)>>s;
    if(!nx_tex_spatial(fx))return;
    /* Four samples per axis, clamped at the actual picture boundary.
     * Retain the peak term so highlights survive downsampling. */
    unsigned skip=step>4?step>>2:1, bits=s>2?4:2*s;
#ifdef NX_SFR_MIST_NEON
    if(simd&&!(w&31))nx_preview_detail_neon(t,y,stride,(fx>>12)!=5,fx&0xc00);
    else
#else
    (void)simd;
#endif
#ifdef __arm__
    /* At 800x480 with an eight-byte aligned plane, unroll the four sampled
     * words per tile and keep the alignment test and DSP constants outside
     * the tile loops. Other alignments keep the generic path below. */
    if(s==3 && !((w|h)&7u) && !(((unsigned)y|stride)&7u)) {
        unsigned bias=0xafafafafu,zero=0u;
        unsigned cols=t->cols,rows=t->rows;
        for(unsigned by=0;by<rows;++by) {
            const unsigned char *r1=y+(((by<<3)+1)*stride);
            const unsigned char *r3=y+(((by<<3)+3)*stride);
            const unsigned char *r5=y+(((by<<3)+5)*stride);
            const unsigned char *r7=y+(((by<<3)+7)*stride);
            unsigned char *outl=t->light+by*NX_TEX_W;
            unsigned char *outg=t->glow+by*NX_TEX_W;
            for(unsigned bx=0;bx<cols;++bx) {
                unsigned off=bx<<3;
                unsigned words[4];
                __builtin_memcpy(&words[0],r1+off,4);
                __builtin_memcpy(&words[1],r3+off+4,4);
                __builtin_memcpy(&words[2],r5+off,4);
                __builtin_memcpy(&words[3],r7+off+4,4);
                unsigned sum=0,glow=0,peak=0;
#if defined(__clang__)
#pragma clang loop unroll(full)
#endif
                for(unsigned j=0;j<4;++j) {
                    unsigned word=words[j],light_sum,excess;
                    __asm__("usad8 %0,%1,%2":"=r"(light_sum):"r"(word),"r"(zero));
                    __asm__("uqsub8 %0,%1,%2":"=r"(excess):"r"(word),"r"(bias));
                    sum+=light_sum;
                    if(!excess)continue;
                    unsigned excess_sum;
                    __asm__("usad8 %0,%1,%2":"=r"(excess_sum):"r"(excess),"r"(zero));
                    glow+=3*excess_sum;
                    unsigned v=word&255u; if(v>peak)peak=v;
                    v=(word>>8)&255u; if(v>peak)peak=v;
                    v=(word>>16)&255u; if(v>peak)peak=v;
                    v=word>>24; if(v>peak)peak=v;
                }
                outl[bx]=(unsigned char)(sum>>4);
                outg[bx]=(unsigned char)((3*(glow>>4)+(peak?3*(peak-175):0)+2)>>2);
            }
        }
    } else
#endif
    for(unsigned by=0;by<t->rows;++by)for(unsigned bx=0;bx<t->cols;++bx){
        unsigned sum=0,glow=0,peak=0;
        /* At 800x480 each tile spans eight pixels. Four aligned
         * reads cover both halves without sixteen uncached byte loads. */
#ifdef __arm__
        if(s==3 && !((w|h)&7u) && !(((unsigned)y|stride)&3u)){
            const unsigned char *p=y+(by<<3)*stride+(bx<<3);
            for(unsigned j=0;j<4;j++){
                unsigned word,excess,light_sum,excess_sum;
                const unsigned char *line=p+(2*j+1)*stride;
                /* Preserve the scalar sampler's odd columns on buffers with
                 * only word alignment. Lane order does not affect the sum or
                 * maximum. */
                unsigned lo,hi;
                __builtin_memcpy(&lo,line,4);
                __builtin_memcpy(&hi,line+4,4);
                word=((lo>>8)&0x00ff00ffu)|(hi&0xff00ff00u);
                __asm__("usad8 %0,%1,%2":"=r"(light_sum):"r"(word),"r"(0u));
                __asm__("uqsub8 %0,%1,%2":"=r"(excess):"r"(word),"r"(0xafafafafu));
                sum+=light_sum;
                if(!excess)continue;
                __asm__("usad8 %0,%1,%2":"=r"(excess_sum):"r"(excess),"r"(0u));
                glow+=3*excess_sum;
                for(unsigned k=0;k<32;k+=8){
                    unsigned v=(word>>k)&255u;
                    if(v>peak)peak=v;
                }
            }
        }else
#endif
        for(unsigned j=skip>>1;j<step;j+=skip){
            unsigned row=(by<<s)+j;
            const unsigned char *p=y+(row<h?row:h-1)*stride;
            for(unsigned i=skip>>1;i<step;i+=skip){
                unsigned x=(bx<<s)+i,v=p[x<w?x:w-1];
                sum+=v;
                if(v>175){glow+=3*(v-175);if(v>peak)peak=v;}
            }
        }
        unsigned k=by*NX_TEX_W+bx;
        t->light[k]=(unsigned char)(sum>>bits);
        t->glow[k]=(unsigned char)((3*(glow>>bits)+(peak?3*(peak-175):0)+2)>>2);
    }
    if((fx>>12)!=5)preview_blur(t->light,t->cols,t->rows);
    if(fx&0xc00){
        preview_blur(t->glow,t->cols,t->rows);
        preview_blur(t->glow,t->cols,t->rows);
    }
}
/* Keep the sampling loop independent of register pressure in scatter. */
static __attribute__((noinline)) void preview_map(struct nx_tex_work *t,const unsigned char *y,unsigned w,
                        unsigned h,unsigned stride,unsigned fx,int light) {
    if(!nx_tex_plain_mist(fx))preview_detail(t,y,w,h,stride,fx,0);
    if(!(fx&3)||!(fx&60))return;
    if(nx_tex_scale_shift(w,h)!=3 || ((w|h)&3u) || (((unsigned long)y|stride)&3u)) {
        nx_mist_prepare(t,y,w,h,stride,fx);
        return;
    }
    nx_mist_geometry(t,w,h);
    static unsigned short response[256];
    if(!response[255])for(unsigned v=0;v<256;v++)response[v]=nx_mist_exposure(v);
    for(unsigned j=0;j<h;j+=4) {
        unsigned short *out=t->energy+(j>>2)*NX_MIST_W;
        const unsigned char *row=y+j*stride;
        for(unsigned x=0;x<w;x+=4) {
            unsigned sum=0;
            for(unsigned r=0;r<4;r++) {
                if(light&&(r==1||r==2))continue;
                unsigned v;
                __builtin_memcpy(&v,row+r*stride+x,4);
                __asm__("" : "+r"(v));
                sum+=response[v&255]+response[(v>>8)&255]+response[(v>>16)&255]+response[v>>24];
            }
            out[x>>2]=light?sum*2:sum; /* Normalise both samplers to Q4. */
        }
    }
    nx_mist_finish(t,fx);
}
static inline void preview_delta(unsigned char *p,unsigned n,int delta) {
    if(!delta)return;
#ifdef __arm__
    /* Four saturating byte lanes, no NEON/VFP state or unaligned loads. */
    if(n==4&&!((unsigned)p&3)){
        unsigned v,amount=(unsigned)(delta<0?-delta:delta)*0x01010101u;
        __builtin_memcpy(&v,p,4);
        if(delta>0)__asm__("uqadd8 %0,%1,%2":"=r"(v):"r"(v),"r"(amount));
        else __asm__("uqsub8 %0,%1,%2":"=r"(v):"r"(v),"r"(amount));
        __builtin_memcpy(p,&v,4);
        return;
    }
#endif
    for(unsigned i=0;i<n;i++)p[i]=nx_tex_clip(p[i]+delta);
}
/* A live cell shares its illumination, never its pixel correction.
 * The admitted preview path owns the table. Build only rows encountered
 * at this gain, outside the per-pixel loop, with the same mix as Still. */
static unsigned char preview_gain[256];
static inline unsigned preview_mist_word(unsigned y,const unsigned char *row) {
    return row[y&255] | ((unsigned)row[(y>>8)&255]<<8) |
           ((unsigned)row[(y>>16)&255]<<16) | ((unsigned)row[y>>24]<<24);
}
/* The preview seed is fixed. Cache only the grain factors for the
 * 800x480 grid, never luma or the brightness-dependent grain delta. */
static short preview_noise[60][100];
static unsigned preview_noise_fx;
static unsigned preview_grain_tiles[60][4];
static void preview_cache_grain(unsigned fx) {
    unsigned grain_fx=fx&0x3c0;
    if(preview_noise_fx!=grain_fx) {
        for(unsigned by=0;by<60;by++) {
            unsigned mask=0;
            for(unsigned bx=0;bx<100;bx++) {
                int noise=nx_tex_grain_factor(fx,bx,by,0x529af137u);
                preview_noise[by][bx]=noise;
                /* At peak luma envelope 16256, |noise| <= 32 still
                 * rounds to zero. Those tiles need no pixel reads. */
                if(noise < -32 || noise > 32)mask|=1u<<(bx&31);
                if((bx&31)==31||bx==99) {
                    preview_grain_tiles[by][bx>>5]=mask;
                    mask=0;
                }
            }
        }
        preview_noise_fx=grain_fx;
    }
}
static inline __attribute__((always_inline)) void preview_grain_tile(unsigned char *p,
        unsigned stride,int noise) {
#ifdef __arm__
    unsigned a2;
    __builtin_memcpy(&a2,p+2*stride,4);
    /* Reuse the centre word when applying the correction. */
    __asm__("" : "+r"(a2));
    int v=((unsigned char *)&a2)[2];
#else
    int v=p[2*stride+2];
#endif
    /* Even the largest factor (765) shifts the centre by less than its
     * distance to either endpoint, after rounding. */
    int delta=(noise*v*(255-v)+524288)>>20;
    if(!delta)return;
#ifdef __arm__
    unsigned a0,a1,a3;
    unsigned amount=(unsigned)(delta<0?-delta:delta)*0x01010101u;
    __builtin_memcpy(&a0,p,4);
    __builtin_memcpy(&a1,p+stride,4);
    __builtin_memcpy(&a3,p+3*stride,4);
    if(delta>0) {
        __asm__("uqadd8 %0,%0,%4\n\tuqadd8 %1,%1,%4\n\tuqadd8 %2,%2,%4\n\tuqadd8 %3,%3,%4"
            :"+&r"(a0),"+&r"(a1),"+&r"(a2),"+r"(a3):"r"(amount));
    } else {
        __asm__("uqsub8 %0,%0,%4\n\tuqsub8 %1,%1,%4\n\tuqsub8 %2,%2,%4\n\tuqsub8 %3,%3,%4"
            :"+&r"(a0),"+&r"(a1),"+&r"(a2),"+r"(a3):"r"(amount));
    }
    __builtin_memcpy(p,&a0,4);
    __builtin_memcpy(p+stride,&a1,4);
    __builtin_memcpy(p+2*stride,&a2,4);
    __builtin_memcpy(p+3*stride,&a3,4);
#else
    for(unsigned row=0;row<4;row++)preview_delta(p+row*stride,4,delta);
#endif
}
static void preview_grain_800(unsigned char *y,unsigned stride,unsigned fx) {
    preview_cache_grain(fx);
    for(unsigned j=0;j<480;j+=4) {
        const short *noise=preview_noise[j>>3];
        const unsigned *tiles=preview_grain_tiles[j>>3];
        unsigned char *row=y+j*stride;
        for(unsigned group=0;group<4;group++) {
            unsigned mask=tiles[group];
            while(mask) {
                unsigned col=group*32+__builtin_ctz(mask);
                mask&=mask-1;
                unsigned char *p=row+8*col;
                int factor=noise[col];
                preview_grain_tile(p,stride,factor);
                preview_grain_tile(p+4,stride,factor);
            }
        }
    }
}
static inline __attribute__((always_inline)) void preview_luma8(const struct nx_tex_work *t,unsigned char *y,
        unsigned w,unsigned h,unsigned stride,unsigned fx,int mist,int grain) {
    unsigned gain=mist?nx_mist_gain(fx):0;
    int cached=grain && w==800 && h==480;
    if(cached)preview_cache_grain(fx);
    for(unsigned j=0;j<h;j+=4) {
        unsigned char *p=y+j*stride;
        const unsigned char *field=(const unsigned char *)t->energy+(j>>2)*NX_MIST_W;
        int noise=0;
        for(unsigned i=0;i<w;i+=4,p+=4) {
            if(mist) {
                unsigned a=field[i>>2];
                unsigned char *tab=(unsigned char *)(unsigned long)
                    (nx_sfr_config.work_base+NX_SFR_MIST_TABLE_OFFSET+(a<<8));
                if(preview_gain[a]!=gain) {
                    for(unsigned v=0;v<256;v++)tab[v]=nx_mist_mix(v,a,gain);
                    preview_gain[a]=(unsigned char)gain;
                }
                unsigned rows[4];
                for(unsigned z=0;z<4;z++)__builtin_memcpy(&rows[z],p+z*stride,4);
                int extra=0;
                if(grain) {
                    if(cached)noise=preview_noise[j>>3][i>>3];
                    else if(!(i&4))noise=nx_tex_grain_factor(fx,i>>3,j>>3,0x529af137u);
                    /* Estimate the grain envelope from the centre row rather
                     * than the blurred mist map. Round grain separately, as
                     * the still kernel does. */
#ifdef __arm__
                    unsigned sum;
                    __asm__("usad8 %0,%1,%2":"=r"(sum):"r"(rows[2]),"r"(0u));
#else
                    unsigned sum=p[2*stride]+p[2*stride+1]+p[2*stride+2]+p[2*stride+3];
#endif
                    int g=(sum+2)>>2;
                    extra=(noise*g*(255-g)+524288)>>20;
                }
                for(unsigned z=0;z<4;z++)rows[z]=preview_mist_word(rows[z],tab);
                if(extra)for(unsigned z=0;z<4;z++)
                    preview_delta((unsigned char *)&rows[z],4,extra);
                for(unsigned z=0;z<4;z++)__builtin_memcpy(p+z*stride,&rows[z],4);
                continue;
            }
            if(cached)noise=preview_noise[j>>3][i>>3];
            else if(!(i&4))noise=nx_tex_grain_factor(fx,i>>3,j>>3,0x529af137u);
            preview_grain_tile(p,stride,noise);
        }
    }
}
/* Keep the grain-free loop separate so it carries no noise state. */
static __attribute__((noinline)) void preview_mist_only8(const struct nx_tex_work *t,unsigned char *y,
        unsigned w,unsigned h,unsigned stride,unsigned fx) {
    preview_luma8(t,y,w,h,stride,fx,1,0);
}
static __attribute__((noinline)) void preview_grain_only8(const struct nx_tex_work *t,unsigned char *y,
        unsigned w,unsigned h,unsigned stride,unsigned fx) {
    preview_luma8(t,y,w,h,stride,fx,0,1);
}
static void preview_texture(struct frame *f,unsigned char *y,unsigned char *uv,unsigned fx,int simd,int light) {
#ifndef NX_SFR_MIST_NEON
    (void)simd;
#endif
    unsigned w=f->w,h=f->h,stride=f->stride;
    struct nx_tex_work *work=(struct nx_tex_work *)(unsigned long)
        (nx_sfr_config.work_base+NX_SFR_PREVIEW_WORK_OFFSET);
    int spatial=nx_tex_spatial(fx);
#ifdef NX_SFR_MIST_NEON
    if(simd) {
        if(!nx_tex_plain_mist(fx))preview_detail(work,y,w,h,stride,fx,1);
        if((fx&3)&&(fx&60)) {
            nx_mist_geometry(work,w,h);
            nx_preview_map_neon(work,y,w,h,stride,fx,light);
        }
    } else
#endif
        preview_map(work,y,w,h,stride,fx,light);
    f->texture_uv=(struct nx_tex_dirty_rows){h,0};
    if((fx&3)&&(fx&60)&&nx_mist_scatter(work,fx,y,w,h,stride,uv,2,0,0)){
        f->texture_uv=nx_mist_uv(work,y,uv,w,h,stride,2);
    }
#ifdef NX_SFR_MIST_NEON
    if(simd && nx_tex_plain_mist(fx)) {
        if(fx&0xc0) {
            preview_cache_grain(fx);
            nx_preview_luma_grain_neon(work,y,w,h,stride,fx,preview_noise);
        } else nx_preview_luma_neon(work,y,w,h,stride,fx);
        return;
    }
    if(simd && spatial) {
        if(fx&0xc0)preview_cache_grain(fx);
        nx_preview_mix_neon(work,y,uv,w,h,stride,fx,(fx&0xc0)?preview_noise:0,&f->texture_uv);
        return;
    }
#endif
    if(work->shift==3 && !((w|h)&7u) &&
       !(((unsigned long)y|stride)&3u)) {
        if(!spatial) {
            if(w==800&&h==480)preview_grain_800(y,stride,fx);
            else preview_grain_only8(work,y,w,h,stride,fx);
            return;
        }
        if(nx_tex_plain_mist(fx)) {
            if(fx&0xc0)preview_luma8(work,y,w,h,stride,fx,1,1);
            else preview_mist_only8(work,y,w,h,stride,fx);
            return;
        }
    }
    unsigned shift=8-work->shift;
    int cached_grain=(fx&0xc0)&&w==800&&h==480;
    if(cached_grain)preview_cache_grain(fx);
    /* At 800x480 each 4x4 centre already lies on a mist sample. Keep
     * that same centre under load, including near the edge of a light. */
    for(unsigned j=0;j<h;j+=4)for(unsigned i=0;i<w;i+=4){
        unsigned nx=w-i<4?w-i:4,ny=h-j<4?h-j:4;
        unsigned x=i+nx/2,row=j+ny/2;
        int warm,base=y[row*stride+x],delta;
        if(work->shift==3 && nx==4 && ny==4) {
            int detail=(fx>>12)!=5?nx_tex_sample(work->light,NX_TEX_W,work->cols,work->rows,x<<5,row<<5):0;
            int glow=(fx&0xc00)?nx_tex_sample(work->glow,NX_TEX_W,work->cols,work->rows,x<<5,row<<5):0;
            int mist=(fx&3)&&(fx&60)?nx_mist_field(work)[(j>>2)*NX_MIST_W+(i>>2)]:0;
            int noise=cached_grain?preview_noise[row>>3][x>>3]:
                (fx&0xc0)?nx_tex_grain_factor(fx,x>>3,row>>3,0x529af137u):0;
            delta=nx_tex_mapped(fx,detail,glow,mist,noise,base,&warm)-base;
        } else delta=nx_tex_pixel(fx,work,x<<shift,row<<shift,x,row,
                               0x529af137u,base,&warm)-base;
        if(delta)for(unsigned k=0;k<ny;k++)preview_delta(y+(j+k)*stride+i,nx,delta);
        if(warm){
            if(j<f->texture_uv.first)f->texture_uv.first=j;
            if(j+ny>f->texture_uv.end)f->texture_uv.end=j+ny;
            for(unsigned k=0;k<ny;k+=2)for(unsigned a=0;a<nx;a+=2){
                unsigned char *c=uv+((j+k)>>1)*stride+i+a;
                c[0]=nx_tex_clip(c[0]-((warm+1)>>1));c[1]=nx_tex_clip(c[1]+warm);
            }
        }
    }
}
#endif
/* Returns 1 when the output planes were textured, 0 when fx is the bypass
 * (frame untouched), -1 when the texture call rejected the frame (counted;
 * nx_tex_yuv itself refuses before touching any pixel on bad parameters).
 * A -1 keeps the already-correct/flushed pixels: texture must never fail a
 * preview frame. Geometry here is sampling 0, which the adapter maps to
 * YCC420, hence subsample_y=2; UV is the interleaved CbCr output plane. */
static int apply_texture(struct nx_sf_ipcs *s, struct frame *f, unsigned y, unsigned uv, unsigned fx) {
    /* The ABI4 blob has no texture: its 128 KiB ceiling has no room for the
     * work buffer, and its fx is invariantly 0 (session/S2 carries texture). */
#ifndef NX_SFR_SESSION
    (void)s; (void)f; (void)y; (void)uv; (void)fx; return 0;
#else
    if(!fx)return 0; /* Emergency copies do not own the sampler state. */
    if(fx!=tex_last_fx){
        if (!nx_tex_valid(fx)) { ++s->tex_failures; return -1; }
        tex_last_fx=fx;tex_overruns=tex_cooldown=0;
#ifdef NX_SFR_MIST_NEON
        tex_trial=0;tex_best[0]=tex_best[1]=~0u;
#endif
        /* Preserve the full requested word for readback, including a saved
         * mist amount with mist switched off. Only active words need work. */
        tex_active=nx_tex_active(fx);
    }
    if(!tex_active)return 0;
    /* Under pressure keep the current frame, colour and scattering radii.
     * Reduce exposure samples until compute plus cache publication recovers. */
    int light=tex_cooldown!=0;
    int simd=0;
#ifdef NX_SFR_MIST_NEON
    /* Compare complete frames in ABBA order. Do not run both kernels on
     * one frame or use a stale frame when capture delays the next one. */
    int eligible=nx_sfr_config.still_neon && nx_tex_spatial(fx) &&
        !(f->w&15) && !(f->h&7) && !((y|f->stride)&7) && nx_tex_scale_shift(f->w,f->h)==3 &&
        (!(fx&0xc0) || (f->w==800 && f->h==480));
    if(eligible)simd=!light&&tex_trial<4?(tex_trial==1||tex_trial==2):tex_best[1]<tex_best[0];
#endif
    unsigned begin=tex_us();
    f->texture_start=begin;
    ++s->tex_frames;
    preview_texture(f,(unsigned char *)y,(unsigned char *)uv,fx,simd,light);
    unsigned end=tex_us();
    s->tex_done_us=end;
    s->tex_width=f->w;s->tex_height=f->h;s->tex_stride=f->stride;
    if(begin&&end) {
#ifdef NX_SFR_MIST_NEON
        if(eligible && !light && tex_trial<4) {
            if(end-begin<tex_best[simd])tex_best[simd]=end-begin;
            ++tex_trial;
        }
#endif
        s->tex_compute_us+=end-begin;
        if(end-begin>s->tex_compute_max_us)s->tex_compute_max_us=end-begin;
    }
    return 1;
#endif
}
#ifdef NX_SFR_SESSION
static void texture_budget(const struct frame *f,unsigned published) {
    if(!f->texture_start||!published)return;
    unsigned elapsed=published-f->texture_start;
    unsigned budget=nx_sfr_config.fps_limit==30?24000u:16000u;
    if(tex_cooldown) {
        if(elapsed<budget-budget/4)--tex_cooldown;
        else tex_cooldown=4;
    } else {
        tex_overruns=elapsed>budget?tex_overruns+1:0;
        if(tex_overruns>=2){tex_overruns=0;tex_cooldown=4;}
    }
}
#endif
static int geometry(struct nx_sf_ipcs *s,void *image,struct frame *f,struct nx_sft_record *r) {
    const struct nx_sf_ipcs_api *a=&s->api;
    unsigned w=a->width(image),h=a->height(image),stride=a->stride(image);
    if(r) { r->width=w; r->height=h; r->stride=stride; r->sampling=~0U; }
    /* Preserve the original short circuit: do not call sampling on invalid
     * dimensions, or add any diagnostic geometry calls on another path. */
    if(!w||!h||(w&1)||(h&1)||stride<w||stride>8192||h>8192) return -41;
    unsigned sampling=a->sampling(image);
    if(r) r->sampling=sampling;
    /* SmartFilter constructs sADEPixelType {0,1,0}; GetSamType reads the
     * first word. ADE maps zero to IPCS_YCC420 (also zero), not to the
     * adjacent plane-format value 1. */
    if(sampling!=0) return -41;
    f->bytes=stride*h; f->chroma=f->bytes/2; f->w=w; f->h=h; f->stride=stride;
    f->y=a->address(image,1); f->uv=a->address(image,3);
    f->oy=a->address(image,6); f->ouv=a->address(image,8);
    if(!f->y||!f->uv||!f->oy||!f->ouv||
       f->y>~0U-f->bytes||f->oy>~0U-f->bytes||f->uv>~0U-f->chroma||f->ouv>~0U-f->chroma)
        return -41;
    return 0;
}
static int timed_geometry(struct nx_sf_ipcs *s,void *image,struct frame *f,struct nx_sft_record *r) {
    struct nx_sft_mark m=nx_sft_enter_stage(r,NX_SFT_GEOMETRY);
    int rc=geometry(s,image,f,r);
    nx_sft_leave_stage(r,m,rc); return rc;
}
static int cache(struct nx_sf_ipcs *s,void *image,unsigned y,unsigned uv,const struct frame *f) {
    /* Merge adjacent planes, otherwise flush each explicit plane. */
    if(uv==y+f->bytes) return s->api.flush(image,y,f->bytes+f->chroma);
    int rc=s->api.flush(image,y,f->bytes);
    return rc?rc:s->api.flush(image,uv,f->chroma);
}
static int timed_cache(struct nx_sf_ipcs *s,void *image,unsigned y,unsigned uv,
                       const struct frame *f,struct nx_sft_record *r,unsigned stage) {
    struct nx_sft_mark m=nx_sft_enter_stage(r,stage);
    int rc=cache(s,image,y,uv,f);
    nx_sft_leave_stage(r,m,rc); return rc;
}
int nx_sf_ipcs_render(void *opaque,void *image,const unsigned short *lut) {
    struct nx_sf_ipcs *s=opaque;
    struct nx_sft_record *r=trace(s);
    struct frame f;
    if(r) r->path=NX_SFT_PATH_RENDER;
    if(s->held!=NX_SF_IPCS_SEMAPHORES||s->opened||s->touched||timed_geometry(s,image,&f,r)) return failure(s,-41);
    struct nx_sft_mark m=nx_sft_enter_stage(r,NX_SFT_OPEN);
    int rc=s->api.open();
    nx_sft_leave_stage(r,m,rc);
    if(rc<0) return failure(s,rc);
    s->opened=1; s->touched=1;
    m=nx_sft_enter_stage(r,NX_SFT_ADE_INIT);
    s->api.ade_init();
    nx_sft_leave_stage(r,m,0);
    for(unsigned i=0;i<NX_SF_ADE_SWITCHES;++i) *s->api.ade_switch[i]=(i==s->api.rgb3d_index);
    for(unsigned c=0;c<3;++c) {
        m=nx_sft_enter_stage(r,NX_SFT_LUT0+c);
        s->api.write_lut(c,lut+c*NX_SF_CHANNEL_WORDS);
        nx_sft_leave_stage(r,m,0); ++s->uploads;
    }
    rc=timed_cache(s,image,f.y,f.uv,&f,r,NX_SFT_FLUSH_IN);
    if(rc) return failure(s,rc);
    ++s->operations;
    m=nx_sft_enter_stage(r,NX_SFT_YCC);
    rc=s->api.ycc(image);
    nx_sft_leave_stage(r,m,rc);
    if(rc) return failure(s,rc);
    rc=timed_cache(s,image,f.oy,f.ouv,&f,r,NX_SFT_FLUSH_OUT);
    if(rc) return failure(s,rc);
    /* Hardware wrote the output planes. The flush above (the same one the
     * stock downstream path relies on before reading the output) makes the
     * CPU read the just-rendered frame instead of a stale cached copy;
     * texture then runs in place on that current frame and a second flush
     * publishes the CPU writes. Inactive fx skips both extra touches. */
    unsigned fx=s->bridge->profile.fx;
#ifdef NX_SFR_SESSION
    if(fx==tex_last_fx&&!tex_active)return 0;
#endif
    int tex=apply_texture(s,&f,f.oy,f.ouv,fx);
    if(tex<=0) return 0;
#ifdef NX_SFR_SESSION
    unsigned publish_begin=s->tex_done_us;
    ++s->tex_publishes;
#endif
    /* The CPU edits chroma only in affected rows. The earlier full flush
     * already handles the device's writes for all other UV rows. */
    if(f.texture_uv.first==0&&f.texture_uv.end==f.h)
        rc=timed_cache(s,image,f.oy,f.ouv,&f,r,NX_SFT_FLUSH_OUT);
    else {
        m=nx_sft_enter_stage(r,NX_SFT_FLUSH_OUT);
        rc=s->api.flush(image,f.oy,f.bytes);
        if(!rc&&f.texture_uv.end) {
            unsigned first=f.texture_uv.first/2*f.stride;
            unsigned end=f.texture_uv.end/2*f.stride;
            rc=s->api.flush(image,f.ouv+first,end-first);
        }
        nx_sft_leave_stage(r,m,rc);
    }
#ifdef NX_SFR_SESSION
    unsigned published=tex_us();
    texture_budget(&f,published);
    if(publish_begin&&published) {
        s->tex_publish_us+=published-publish_begin;
        if(published-publish_begin>s->tex_publish_max_us)s->tex_publish_max_us=published-publish_begin;
    }
#endif
    return rc?failure(s,rc):0;
}
int nx_sf_ipcs_restore(void *opaque) {
    struct nx_sf_ipcs *s=opaque;
    struct nx_sft_record *r=trace(s);
    int result=0;
    if(s->touched) {
        /* Native reset also runs on an operation error before any CPU fallback.
         * Initialize(0) invalidates Still parameter-node indices; Process(0)
         * forwards fresh native colour settings through the existing JPEG hook. */
        struct nx_sft_mark m=nx_sft_enter_stage(r,NX_SFT_RESET);
        result=s->api.reset();
        nx_sft_leave_stage(r,m,result);
        if(!result) {
            m=nx_sft_enter_stage(r,NX_SFT_IQ_INIT);
            s->api.iq_initialize(0);
            nx_sft_leave_stage(r,m,0);
            m=nx_sft_enter_stage(r,NX_SFT_IQ_PROCESS);
            s->api.iq_process(0);
            nx_sft_leave_stage(r,m,0);
            ++s->reloads;
        }
    }
    for(unsigned i=0;i<NX_SF_ADE_SWITCHES;++i) *s->api.ade_switch[i]=s->saved_switch[i];
    if(s->opened) {
        struct nx_sft_mark m=nx_sft_enter_stage(r,NX_SFT_CLOSE);
        int rc=s->api.close();
        nx_sft_leave_stage(r,m,rc);
        if(!result) result=rc;
        s->opened=0;
    }
    s->touched=0;
    if(result&&r) { r->flags|=NX_SFT_F_RESTORE; r->fault=1; }
    return result?failure(s,result):0;
}
void nx_sf_ipcs_end(void *opaque) {
    struct nx_sf_ipcs *s=opaque;
    struct nx_sft_record *r=trace(s);
    release_locks(s,r);
}
int nx_sf_ipcs_passthrough(void *opaque,void *image,unsigned fx) {
    struct nx_sf_ipcs *s=opaque; struct frame f;
    struct nx_sft_record *r=trace(s);
    int rc=timed_geometry(s,image,&f,r);
    if(rc) return rc;
    struct nx_sft_mark m=nx_sft_enter_stage(r,NX_SFT_COPY);
    copy((void *)f.oy,(const void *)f.y,f.bytes);
    copy((void *)f.ouv,(const void *)f.uv,f.chroma);
    nx_sft_leave_stage(r,m,0);
    /* Strength-0 / identity selections reach the output through this copy;
     * texture belongs on the just-copied current frame, before the single
     * flush below publishes it. A rejected texture keeps the clean copy. */
    int tex=apply_texture(s,&f,f.oy,f.ouv,fx);
    rc=timed_cache(s,image,f.oy,f.ouv,&f,r,NX_SFT_FLUSH_OUT);
#ifdef NX_SFR_SESSION
    if(tex>0)texture_budget(&f,tex_us());
#else
    (void)tex;
#endif
    return rc;
}
