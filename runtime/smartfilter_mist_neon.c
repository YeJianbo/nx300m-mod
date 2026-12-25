/* Built separately with NEON, called only on a kernel-advertised ARM
 * Advanced SIMD CPU. Match scalar energy, diffusion and grain rounding. */
#include <arm_neon.h>
static void mist_blur16(unsigned short *p,unsigned pitch,unsigned w,unsigned h);
#define NX_MIST_FINISH_BLUR mist_blur16
#include "nx_texture.h"

/* Bit-exact nx_mist_blur over u16 lanes. Every plane blurred here enters
 * post-clamp: map energy is at most 39936, clamped to at most 15744, and
 * the coarse/far reductions average clamped values, so the four-term
 * sum fits u16. The finish below keeps nx_mist_finish's stage order. */
static void mist_blur16(unsigned short *p,unsigned pitch,unsigned w,unsigned h) {
    for(unsigned y=0;y<h;y++) {
        unsigned short *row=p+y*pitch;
        uint16x8_t prevc=vdupq_n_u16(row[0]);
        unsigned x=0;
        for(;x+8<=w;x+=8) {
            uint16x8_t c=vld1q_u16(row+x);
            uint16x8_t left=vextq_u16(prevc,c,7);
            uint16x8_t right=x+8<w?vld1q_u16(row+x+1):
                vsetq_lane_u16(vgetq_lane_u16(c,7),vextq_u16(c,c,1),7);
            vst1q_u16(row+x,vrshrq_n_u16(vaddq_u16(vaddq_u16(left,right),
                                                    vmulq_n_u16(c,2)),2));
            prevc=c;
        }
        if(x<w) {
            unsigned prev=x>0?vgetq_lane_u16(prevc,7):row[0];
            for(;x<w;x++) {
                unsigned c=row[x],r=x+1<w?row[x+1]:c;
                row[x]=(unsigned short)((prev+2*c+r+2)>>2);
                prev=c;
            }
        }
    }
    for(unsigned x=0;x+8<=w;x+=8) {
        uint16x8_t prevc=vld1q_u16(p+x);
        for(unsigned y=0;y<h;y++) {
            unsigned short *row=p+y*pitch+x;
            uint16x8_t c=y==0?prevc:vld1q_u16(row);
            uint16x8_t bot=y+1<h?vld1q_u16(row+pitch):c;
            vst1q_u16(row,vrshrq_n_u16(vaddq_u16(vaddq_u16(prevc,bot),
                                                  vmulq_n_u16(c,2)),2));
            prevc=c;
        }
    }
    for(unsigned x=w&~7u;x<w;x++) {
        unsigned prev=p[x];
        for(unsigned y=0;y<h;y++) {
            unsigned short *row=p+y*pitch+x;
            unsigned c=*row;
            unsigned bot=y+1<h?row[pitch]:c;
            *row=(unsigned short)((prev+2*c+bot+2)>>2);
            prev=c;
        }
    }
}
/* The caller guarantees multiples of 16 pixels. The last partial
 * cell extends the last valid column, just like nx_mist_prepare. */
void nx_mist_map_neon(unsigned fx,struct nx_tex_work *t,const unsigned char *src,
                     unsigned w,unsigned h,unsigned stride) {
    nx_mist_geometry(t,w,h);
    unsigned s=t->shift-1,step=1u<<s;
    for(unsigned by=0;by<t->mh;by++)for(unsigned bx=0;bx<t->mw;bx++) {
        unsigned x=bx<<s,n=w-x<step?w-x:step;
        /* Up to 32 rows of 64 pixels per group. Each 16-bit lane sums
         * at most 256 bytes, then widens before applying the weights. */
        unsigned sum=0;
        for(unsigned block=0;block<step;block+=32) {
            unsigned last=block+32<step?block+32:step;
            uint16x8_t light=vdupq_n_u16(0),mid=vdupq_n_u16(0),hot=vdupq_n_u16(0);
            for(unsigned j=block;j<last;j++) {
                unsigned y=(by<<s)+j;
                const unsigned char *row=src+(y<h?y:h-1)*stride+x;
                /* The 20 MP frame uses 32-pixel cells. Accumulate both
                 * vectors without a loop branch between loads. */
                if(n==32){
                    uint8x16_t a=vld1q_u8(row),b=vld1q_u8(row+16);
                    light=vpadalq_u8(vpadalq_u8(light,a),b);
                    mid=vpadalq_u8(vpadalq_u8(mid,vqsubq_u8(a,vdupq_n_u8(96))),
                                    vqsubq_u8(b,vdupq_n_u8(96)));
                    hot=vpadalq_u8(vpadalq_u8(hot,vqsubq_u8(a,vdupq_n_u8(192))),
                                    vqsubq_u8(b,vdupq_n_u8(192)));
                }else for(unsigned i=0;i<n;i+=16) {
                    uint8x16_t v=vld1q_u8(row+i);
                    light=vpadalq_u8(light,v);
                    mid=vpadalq_u8(mid,vqsubq_u8(v,vdupq_n_u8(96)));
                    hot=vpadalq_u8(hot,vqsubq_u8(v,vdupq_n_u8(192)));
                }
                if(n<step)sum+=nx_mist_exposure(row[n-1])*(step-n);
            }
            uint32x4_t total=vmlaq_n_u32(vpaddlq_u16(light),vpaddlq_u16(mid),3);
            total=vmlaq_n_u32(total,vpaddlq_u16(hot),28);
            uint32x2_t pair=vadd_u32(vget_low_u32(total),vget_high_u32(total));
            sum+=vget_lane_u32(vpadd_u32(pair,pair),0);
        }
        t->energy[by*NX_MIST_W+bx]=((sum<<4)+(step*step>>1))>>(2*s);
    }
    nx_mist_finish(t,fx);
}

/* Still has checked disjoint planes. Keep the UV transfer sequential,
 * using full bursts even when the frame is much larger than the cache. */
void nx_mist_copy_neon(unsigned char *restrict dst,const unsigned char *restrict src,unsigned bytes) {
    for(unsigned i=0;i<bytes;i+=128) {
        if(i+512<bytes)__builtin_prefetch(src+i+512);
        uint8x16x4_t a=vld1q_u8_x4(src+i);
        uint8x16x4_t b=vld1q_u8_x4(src+i+64);
        vst1q_u8_x4(dst+i,a);
        vst1q_u8_x4(dst+i+64,b);
    }
}

void nx_mist_uv_neon(const struct nx_tex_work *t,const unsigned char *src,unsigned char *uv,
                     unsigned w,unsigned h,unsigned stride,unsigned sub) {
    nx_mist_uv(t,src,uv,w,h,stride,sub);
}

/* With 0 < gain < 256 the complementary coefficient fits a byte,
 * including field=255 (weight zero). A bias of 127 exactly reproduces
 * y - ((y*alpha + 128) >> 8), including the half-way case. */
static inline uint8x16_t mist_weight(uint8x16_t field,uint8x16_t gain) {
    /* Apply the high-bit carry only to the field. A strong white mist
     * may itself have gain >= 128. Field 255 denotes alpha 256. */
    uint8x16_t carry=vshrq_n_u8(field,7);
    uint8x16_t alpha=vaddq_u8(vmaxq_u8(field,vsubq_u8(gain,carry)),carry);
    return vsubq_u8(vdupq_n_u8(0),alpha);
}
static inline uint8x16_t mist_mix16(uint8x16_t y,uint8x16_t field,uint8x16_t weight) {
    uint16x8_t bias=vdupq_n_u16(127);
    uint8x8_t lo=vshrn_n_u16(vmlal_u8(bias,vget_low_u8(y),vget_low_u8(weight)),8);
    uint8x8_t hi=vshrn_n_u16(vmlal_u8(bias,vget_high_u8(y),vget_high_u8(weight)),8);
    return vaddq_u8(field,vcombine_u8(lo,hi));
}

static inline uint16x8_t sample8(int32x4_t a,int32x4_t b) {
    return vcombine_u16(vshrn_n_u32(vreinterpretq_u32_s32(a),16),
                        vshrn_n_u32(vreinterpretq_u32_s32(b),16));
}

static inline __attribute__((always_inline)) uint8x8_t mist_pack(
        int16x8_t value,uint16x8_t y,const short *grain,unsigned tile) {
    if(!grain)return vmovn_u16(vreinterpretq_u16_s16(value));
    /* QDMULH truncates at bit 15. Rounding only the final five bits gives
     * (noise*y*(255-y)+2^19)>>20 even for negative noise. The envelope
     * is <=16256 and |noise|<=765, so the multiply never saturates. */
    int16x8_t weight=vreinterpretq_s16_u16(vmulq_u16(y,vsubq_u16(vdupq_n_u16(255),y)));
    int16x8_t scaled=vqdmulhq_n_s16(weight,grain[tile]);
    return vqmovun_s16(vrsraq_n_s16(value,scaled,5));
}

static inline __attribute__((always_inline)) void mist_rows(
        unsigned fx,const unsigned char *src,unsigned char *dst,unsigned w,
        unsigned first,unsigned end,unsigned stride,const struct nx_tex_work *t,
        unsigned seed,short *grain) {
    unsigned shift=t->shift,step=1u<<(shift-1),half=step>>1,inc=256u>>(shift-1);
    unsigned gain=nx_mist_gain(fx);
    const int32x4_t indices={0,1,2,3};
    for(unsigned j=first;j<end;++j) {
        if(grain && !(j&(2*step-1)))for(unsigned i=0;i<t->cols;i++)
            grain[i]=(short)nx_tex_grain_factor(fx,i,j>>shift,seed);
        unsigned v=j>half?(j-half)*inc:0,dy=v&255;
        const unsigned char *a=(const unsigned char *)t->energy+(v>>8)*NX_MIST_W;
        const unsigned char *b=(v>>8)+1<t->mh?a+NX_MIST_W:a;
        const unsigned char *in=src+j*stride;
        unsigned char *out=dst+j*stride;
        int left=a[0]*(256-dy)+b[0]*dy;
        unsigned x=0;
        for(unsigned col=0;x<w;++col) {
            unsigned last=half+col*step;
            if(last>w)last=w;
            unsigned k=col<t->mw?col:t->mw-1;
            int right=a[k]*(256-dy)+b[k]*dy;
            /* Equal rounded endpoints imply a constant field throughout
             * this linear span. Avoid interpolation on flat areas. */
            if(!grain && step>=32 && ((left+128)>>8)==((right+128)>>8)) {
                uint8x16_t field=vdupq_n_u8((left+128)>>8);
                uint8x16_t weight=mist_weight(field,vdupq_n_u8(gain));
                for(;x<last;x+=16) {
                    uint8x16_t y=vld1q_u8(in+x);
                    vst1q_u8(out+x,mist_mix16(y,field,weight));
                }
                left=right;
                continue;
            }
            /* A 32-pixel span has Q8 endpoints divisible by eight. With
             * both rounded values below gain, alpha is constant. Keep
             * the fractional ramp in signed Q10 relative to the first
             * rounded value: 0..1020 + 0..31 * [-1024,1023] fits int16.
             * Steeper ramps and highlight knees use the Q16 path below. */
            if(step==32 && (unsigned)(right-left+8192)<16384u &&
               left<(int)gain*256-128 && right<(int)gain*256-128) {
                int delta=(right-left)>>3;
                const int16x8_t lane={0,1,2,3,4,5,6,7};
                int16x8_t start=vmlaq_n_s16(vdupq_n_s16(((left+128)&255)*4),lane,delta);
                int16x8_t jump=vdupq_n_s16(8*delta);
                if(grain) {
                    int16x8_t bias=vdupq_n_s16((left+128)>>8);
                    for(;x<last;x+=8) {
                        uint16x8_t y=vmovl_u8(vld1_u8(__builtin_assume_aligned(in+x,8)));
                        int16x8_t field=vsraq_n_s16(bias,start,10);
                        uint16x8_t loss=vrshrq_n_u16(vmulq_n_u16(y,gain),8);
                        int16x8_t r=vaddq_s16(field,vreinterpretq_s16_u16(vsubq_u16(y,loss)));
                        vst1_u8(__builtin_assume_aligned(out+x,8),mist_pack(r,y,grain,x>>shift));
                        start=vaddq_s16(start,jump);
                    }
                    left=right;
                    continue;
                }
                uint8x16_t bias=vdupq_n_u8((left+128)>>8);
                uint8x16_t weight=vdupq_n_u8(256-gain);
                for(;x<last;x+=16) {
                    uint8x16_t y=vld1q_u8(in+x);
                    int16x8_t next=vaddq_s16(start,jump);
                    int16x8_t f0=vshrq_n_s16(start,10),f1=vshrq_n_s16(next,10);
                    uint8x16_t field=vaddq_u8(bias,vreinterpretq_u8_s8(vcombine_s8(vmovn_s16(f0),vmovn_s16(f1))));
                    vst1q_u8(out+x,mist_mix16(y,field,weight));
                    start=vaddq_s16(next,jump);
                }
                left=right;
                continue;
            }
            int dl=(right-left)*(int)inc;
            int32x4_t l0=vmlaq_n_s32(vdupq_n_s32(left*256+32768),indices,dl);
            int32x4_t l1=vaddq_s32(l0,vdupq_n_s32(4*dl)),ls=vdupq_n_s32(8*dl);
            for(;x<last;x+=8) {
                uint16x8_t y=vmovl_u8(vld1_u8(__builtin_assume_aligned(in+x,8)));
                uint16x8_t field=sample8(l0,l1);
                uint16x8_t alpha=vmaxq_u16(vdupq_n_u16(gain),
                    vaddq_u16(field,vshrq_n_u16(field,7)));
                uint16x8_t loss=vrshrq_n_u16(vmulq_u16(y,alpha),8);
                int16x8_t r=vreinterpretq_s16_u16(vsubq_u16(vaddq_u16(y,field),loss));
                vst1_u8(__builtin_assume_aligned(out+x,8),mist_pack(r,y,grain,x>>shift));
                l0=vaddq_s32(l0,ls);l1=vaddq_s32(l1,ls);
            }
            left=right;
        }
        for(;x<stride;++x)out[x]=in[x];
    }
}

void nx_mist_neon(unsigned fx,const unsigned char *src,unsigned char *dst,
                  unsigned w,unsigned h,unsigned stride,struct nx_tex_work *t) {
    mist_rows(fx,src,dst,w,0,h,stride,t,0,0);
}

void nx_mist_grain_rows(unsigned fx,const unsigned char *src,unsigned char *dst,
                        unsigned w,unsigned first,unsigned end,unsigned stride,
                        unsigned seed,const struct nx_tex_work *t) {
    short grain[NX_TEX_W];
    mist_rows(fx,src,dst,w,first,end,stride,t,seed,grain);
}

/* Eight adjacent samples never straddle a ramp boundary at shift >= 5.
 * Interpolate the same Q16 values as nx_tex_render_prepared, including
 * the clamped left edge. */
static inline uint16x8_t mix_samples(int base,int delta) {
    const int32x4_t indices={0,1,2,3};
    int32x4_t a=vmlaq_n_s32(vdupq_n_s32(base),indices,delta);
    return sample8(a,vaddq_s32(a,vdupq_n_s32(4*delta)));
}
/* Whole tiles and the replicated bottom/right borders use the same peak
 * and truncated averages as nx_tex_prepare_detail. Each 16-bit lane sees
 * at most 256 bytes before widening. */
static void mix_detail(struct nx_tex_work *t,const unsigned char *src,unsigned w,
                       unsigned h,unsigned stride,unsigned fx) {
    nx_mist_geometry(t,w,h);
    unsigned step=1u<<t->shift,shift=2*t->shift;
    for(unsigned by=0;by<t->rows;by++)for(unsigned bx=0;bx<t->cols;bx++) {
        unsigned x=bx*step,n=w-x<step?w-x:step;
        unsigned sum=0,glow=0,peak=0;
        uint8x16_t peaks=vdupq_n_u8(0);
        for(unsigned block=0;block<step;block+=(2048u>>t->shift)) {
            unsigned end=block+(2048u>>t->shift);
            if(end>step)end=step;
            uint16x8_t a=vdupq_n_u16(0),b=a;
            for(unsigned r=block;r<end;r++) {
                unsigned y=by*step+r;
                const unsigned char *p=src+(y<h?y:h-1)*stride+x;
                for(unsigned i=0;i<n;i+=16) {
                    uint8x16_t v=vld1q_u8(p+i);
                    a=vpadalq_u8(a,v);
                    if(fx&0xc00) {
                        b=vpadalq_u8(b,vqsubq_u8(v,vdupq_n_u8(175)));
                        peaks=vmaxq_u8(peaks,v);
                    }
                }
                if(n<step) {
                    unsigned v=p[n-1];
                    sum+=v*(step-n);
                    if(v>175)glow+=(v-175)*(step-n);
                }
            }
            uint32x4_t c=vpaddlq_u16(a),d=vpaddlq_u16(b);
            uint32x2_t pair=vpadd_u32(vadd_u32(vget_low_u32(c),vget_high_u32(c)),
                                      vadd_u32(vget_low_u32(d),vget_high_u32(d)));
            sum+=vget_lane_u32(pair,0);glow+=vget_lane_u32(pair,1);
        }
        unsigned k=by*NX_TEX_W+bx;
        if((fx>>12)!=5)t->light[k]=sum>>shift;
        if(fx&0xc00) {
            uint8x8_t p=vmax_u8(vget_low_u8(peaks),vget_high_u8(peaks));
            p=vpmax_u8(p,p);p=vpmax_u8(p,p);p=vpmax_u8(p,p);
            peak=vget_lane_u8(p,0);
            t->glow[k]=(3*((3*glow)>>shift)+(peak>175?3*(peak-175):0)+2)>>2;
        }
    }
    if((fx>>12)!=5)nx_tex_blur(t->light,t->cols,t->rows);
    if(fx&0xc00)for(unsigned i=0;i<2;i++)nx_tex_blur(t->glow,t->cols,t->rows);
}
void nx_texture_mix_neon(unsigned fx,const unsigned char *src,unsigned char *dst,
                         unsigned char *uv,unsigned w,unsigned h,unsigned stride,
                         unsigned sub,unsigned seed,struct nx_tex_work *t) {
    mix_detail(t,src,w,h,stride,fx);
    unsigned shift=t->shift,span=1u<<(shift-2),inc=256u>>shift;
    int clarity=(int)(fx>>12)-5,halo=(fx>>10)&3,mist=(fx&3)&&(fx&60);
    uint16x8_t gain=vdupq_n_u16(nx_mist_gain(fx));
    short grain[NX_TEX_W];
    for(unsigned j=0;j<h;j++) {
        if((fx&0xc0)&&!(j&((1u<<shift)-1)))for(unsigned i=0;i<t->cols;i++)
            grain[i]=(short)nx_tex_grain_factor(fx,i,j>>shift,seed);
        const unsigned char *in=src+j*stride;
        unsigned char *out=dst+j*stride;
        unsigned char *chroma=sub==1?uv+j*stride:((j&1)?0:uv+(j>>1)*stride);
        unsigned x=0;
        while(x<w) {
            unsigned last=x+span<w?x+span:w,u=x*inc,v=j*inc;
            int dl=0,dg=0,dm=0,l=0,g=0,m=0;
            if(clarity)l=nx_tex_ramp(t->light,NX_TEX_W,t->cols,t->rows,u,v,inc,&dl);
            if(halo)g=nx_tex_ramp(t->glow,NX_TEX_W,t->cols,t->rows,u,v,inc,&dg);
            if(mist)m=nx_tex_ramp(nx_mist_field(t),NX_MIST_W,t->mw,t->mh,2*u,2*v,2*inc,&dm);
            for(;x<last;x+=8,l+=8*dl,g+=8*dg,m+=8*dm) {
                uint16x8_t y=vmovl_u8(vld1_u8(in+x));
                int16x8_t r=vreinterpretq_s16_u16(y);
                if(mist) {
                    uint16x8_t field=mix_samples(m,dm);
                    uint16x8_t alpha=vmaxq_u16(gain,vaddq_u16(field,vshrq_n_u16(field,7)));
                    uint16x8_t loss=vrshrq_n_u16(vmulq_u16(y,alpha),8);
                    r=vreinterpretq_s16_u16(vsubq_u16(vaddq_u16(y,field),loss));
                }
                if(clarity) {
                    int16x8_t d=vreinterpretq_s16_u16(vsubq_u16(y,mix_samples(l,dl)));
                    d=vmaxq_s16(vdupq_n_s16(-64),vminq_s16(vdupq_n_s16(64),d));
                    r=vrsraq_n_s16(r,vmulq_n_s16(d,clarity),4);
                }
                if(halo && (g>=65536 || g+7*dg>=65536)) {
                    uint16x8_t excess=vqsubq_u16(y,vdupq_n_u16(175));
                    uint16x8_t fringe=vqsubq_u16(mix_samples(g,dg),vmulq_n_u16(excess,3));
                    uint16x8_t warm=vrshrq_n_u16(vmulq_n_u16(fringe,halo),4);
                    r=vaddq_s16(r,vreinterpretq_s16_u16(warm));
                    if(chroma) {
                        /* CbCr uses the even pixel's warmth for each pair. */
                        uint8x8_t even=vmovn_u16(vuzpq_u16(warm,warm).val[0]);
                        uint8x8_t zero=vdup_n_u8(0);
                        uint8x8_t minus=vzip_u8(vrshr_n_u8(even,1),zero).val[0];
                        uint8x8_t plus=vzip_u8(zero,even).val[0];
                        vst1_u8(chroma+x,vqadd_u8(vqsub_u8(vld1_u8(chroma+x),minus),plus));
                    }
                }
                vst1_u8(out+x,(fx&0xc0)?mist_pack(r,y,grain,x>>shift):vqmovun_s16(r));
            }
        }
        for(;x<stride;x++)out[x]=in[x];
    }
}

/* Same 4x4 exposure and per-cell transfer as the scalar preview. Each
 * 16-byte load contributes four cells. Even 16 clipped samples fit u16. */
static inline __attribute__((always_inline)) void preview_map_acc(
        uint16x8_t *light,uint16x8_t *mid,uint16x8_t *hot,uint8x16_t a) {
    *light=vpadalq_u8(*light,a);
    *mid=vpadalq_u8(*mid,vqsubq_u8(a,vdupq_n_u8(96)));
    *hot=vpadalq_u8(*hot,vqsubq_u8(a,vdupq_n_u8(192)));
}
void nx_preview_map_neon(struct nx_tex_work *t,const unsigned char *y,
                         unsigned w,unsigned h,unsigned stride,unsigned fx,int reduced) {
    for(unsigned j=0;j<h;j+=4) {
        const unsigned char *r0=y+j*stride,*r1=r0+stride,*r2=r1+stride,*r3=r2+stride;
        unsigned short *out=t->energy+(j>>2)*NX_MIST_W;
        for(unsigned x=0;x<w;x+=16,r0+=16,r1+=16,r2+=16,r3+=16,out+=4) {
            uint16x8_t light=vdupq_n_u16(0),mid=light,hot=light;
            if(reduced) {
                preview_map_acc(&light,&mid,&hot,vld1q_u8(r0));
                preview_map_acc(&light,&mid,&hot,vld1q_u8(r3));
            } else {
                preview_map_acc(&light,&mid,&hot,vld1q_u8(r0));
                preview_map_acc(&light,&mid,&hot,vld1q_u8(r1));
                preview_map_acc(&light,&mid,&hot,vld1q_u8(r2));
                preview_map_acc(&light,&mid,&hot,vld1q_u8(r3));
            }
            uint16x8_t v=vmlaq_n_u16(vmlaq_n_u16(light,mid,3),hot,28);
            if(reduced)v=vaddq_u16(v,v);
            vst1_u16(out,vpadd_u16(vget_low_u16(v),vget_high_u16(v)));
        }
    }
    nx_mist_finish(t,fx);
}

static inline uint32x4_t preview_sum_tiles(uint8x16_t a,uint8x16_t b,uint8x16_t c,uint8x16_t d) {
    return vpaddlq_u16(vpadalq_u8(vpadalq_u8(vpadalq_u8(vpaddlq_u8(a),b),c),d));
}

static inline void preview_store_tiles(unsigned char *p,uint32x4_t values) {
    uint8x8_t bytes=vmovn_u16(vcombine_u16(vmovn_u32(values),vdup_n_u16(0)));
    unsigned word=vget_lane_u32(vreinterpret_u32_u8(bytes),0);
    __builtin_memcpy(p,&word,4);
}

/* Four tiles at a time, with the same alternating half-rows as the
 * aligned scalar sampler. Only the requested maps need to be built. */
void nx_preview_detail_neon(struct nx_tex_work *t,const unsigned char *y,
        unsigned stride,unsigned clarity,unsigned halo) {
    const uint8x16_t cutoff=vdupq_n_u8(175);
    for(unsigned j=0;j<t->rows;j++) {
        const unsigned char *row=y+((j<<3)+1)*stride;
        unsigned char *light=t->light+j*NX_TEX_W,*glow=t->glow+j*NX_TEX_W;
        for(unsigned i=0;i<t->cols;i+=4) {
            const unsigned char *p=row+(i<<3);
            uint8x16_t a=vreinterpretq_u8_u32(vld2q_u32((const unsigned *)p).val[0]);
            uint8x16_t b=vreinterpretq_u8_u32(vld2q_u32((const unsigned *)(p+2*stride)).val[1]);
            uint8x16_t c=vreinterpretq_u8_u32(vld2q_u32((const unsigned *)(p+4*stride)).val[0]);
            uint8x16_t d=vreinterpretq_u8_u32(vld2q_u32((const unsigned *)(p+6*stride)).val[1]);
            if(clarity)preview_store_tiles(light+i,vshrq_n_u32(preview_sum_tiles(a,b,c,d),4));
            if(halo) {
                a=vqsubq_u8(a,cutoff);b=vqsubq_u8(b,cutoff);
                c=vqsubq_u8(c,cutoff);d=vqsubq_u8(d,cutoff);
                uint8x16_t peak=vmaxq_u8(vmaxq_u8(a,b),vmaxq_u8(c,d));
                uint8x8_t pairs=vpmax_u8(vget_low_u8(peak),vget_high_u8(peak));
                uint32x4_t max=vmovl_u16(vget_low_u16(vmovl_u8(vpmax_u8(pairs,pairs))));
                uint32x4_t avg=vshrq_n_u32(vmulq_n_u32(preview_sum_tiles(a,b,c,d),3),4);
                preview_store_tiles(glow+i,vrshrq_n_u32(vmulq_n_u32(vaddq_u32(avg,max),3),2));
            }
        }
    }
}

static inline __attribute__((always_inline)) uint8x16_t preview_expand_cells(uint8x8_t cells) {
    uint8x8_t pairs=vzip_u8(cells,cells).val[0];
    uint8x16_t twice=vcombine_u8(pairs,pairs);
    return vzipq_u8(twice,twice).val[0];
}

static inline int32x4_t preview_grain_delta(int32x4_t y,const short *grain) {
    int32x4_t n=vcombine_s32(vdup_n_s32(grain[0]),vdup_n_s32(grain[1]));
    return vrshrq_n_s32(vmulq_s32(n,vmulq_s32(y,vsubq_s32(vdupq_n_s32(255),y))),20);
}

static inline int32x4_t preview_cell_values(const unsigned char *p) {
    unsigned word;
    __builtin_memcpy(&word,p,4);
    uint8x8_t bytes=vreinterpret_u8_u32(vdup_n_u32(word));
    return vreinterpretq_s32_u32(vmovl_u16(vget_low_u16(vmovl_u8(bytes))));
}

/* At 1:8 map scale the 4x4 centres lie a quarter tile to each side
 * of a map centre. Interpolate vertical pairs only once per row. */
static void preview_grid_row(unsigned char *out,const unsigned char *map,
        unsigned cols,unsigned rows,unsigned j) {
    unsigned v=(j+2)<<5;
    v=v>128?v-128:0;
    unsigned y=v>>8,dy=v&255;
    const unsigned char *a=map+y*NX_TEX_W,*b=y+1<rows?a+NX_TEX_W:a;
    unsigned cur=a[0]*(256-dy)+b[0]*dy,prev=cur;
    for(unsigned i=0;i<cols;i++) {
        unsigned next=i+1<cols?a[i+1]*(256-dy)+b[i+1]*dy:cur;
        out[2*i]=(prev+3*cur+512)>>10;
        out[2*i+1]=(3*cur+next+512)>>10;
        prev=cur;cur=next;
    }
}

static inline uint8x8_t preview_pack_cells(int32x4_t values) {
    return vqmovun_s16(vcombine_s16(vmovn_s32(values),vdup_n_s16(0)));
}

/* Keep the 4x4 centre-sampled preview look. The still renderer uses
 * per-pixel interpolation, so its output kernel cannot be reused here. */
void nx_preview_mix_neon(const struct nx_tex_work *t,unsigned char *y,unsigned char *uv,
        unsigned w,unsigned h,unsigned stride,unsigned fx,const short (*grain)[100],
        struct nx_tex_dirty_rows *dirty) {
    int clarity=(int)(fx>>12)-5,halo=(fx>>10)&3,mist=(fx&3)&&(fx&60);
    const int32x4_t zero=vdupq_n_s32(0),max_y=vdupq_n_s32(255);
    int32x4_t gain=vdupq_n_s32(nx_mist_gain(fx));
    uint8x16_t cb_mask=vreinterpretq_u8_u16(vdupq_n_u16(255));
    unsigned char detail_row[2*NX_TEX_W],glow_row[2*NX_TEX_W];
    for(unsigned j=0;j<h;j+=4) {
        unsigned char *row=y+j*stride,*chroma=uv+(j>>1)*stride;
        const unsigned char *map=(const unsigned char *)t->energy+(j>>2)*NX_MIST_W;
        const short *noise=grain?grain[j>>3]:0;
        int wrote_uv=0,halo_row=halo;
        if(clarity)preview_grid_row(detail_row,t->light,t->cols,t->rows,j);
        if(halo) {
            /* preview_grid_row interpolates glow rows gv>>8 and the next
             * row. When both are all zero, every warm term here is zero. */
            unsigned gv=(j+2)<<5;
            gv=gv>128?gv-128:0;
            unsigned gy=gv>>8,any=0;
            const unsigned char *gp=t->glow+gy*NX_TEX_W;
            for(unsigned i=0;i<t->cols&&!any;i+=4) {
                unsigned wd;
                __builtin_memcpy(&wd,gp+i,4);
                any|=wd;
            }
            if(!any&&gy+1<t->rows) {
                gp+=NX_TEX_W;
                for(unsigned i=0;i<t->cols&&!any;i+=4) {
                    unsigned wd;
                    __builtin_memcpy(&wd,gp+i,4);
                    any|=wd;
                }
            }
            halo_row=any!=0;
            if(halo_row)preview_grid_row(glow_row,t->glow,t->cols,t->rows,j);
        }
        for(unsigned x=0;x<w;x+=16) {
            uint32x4_t centres=vreinterpretq_u32_u8(vld1q_u8(row+2*stride+x));
            int32x4_t base=vreinterpretq_s32_u32(vandq_u32(vshrq_n_u32(centres,16),vdupq_n_u32(255)));
            int32x4_t out=base;
            if(clarity) {
                int32x4_t d=vsubq_s32(base,preview_cell_values(detail_row+(x>>2)));
                d=vmaxq_s32(vdupq_n_s32(-64),vminq_s32(vdupq_n_s32(64),d));
                out=vrsraq_n_s32(out,vmulq_n_s32(d,clarity),4);
            }
            if(mist) {
                int32x4_t field=preview_cell_values(map+(x>>2));
                int32x4_t alpha=vmaxq_s32(gain,vaddq_s32(field,vshrq_n_s32(field,7)));
                out=vsubq_s32(vaddq_s32(out,field),vrshrq_n_s32(vmulq_s32(alpha,base),8));
            }
            if(halo_row) {
                int32x4_t excess=vmaxq_s32(zero,vsubq_s32(base,vdupq_n_s32(175)));
                int32x4_t fringe=vmaxq_s32(zero,vsubq_s32(preview_cell_values(glow_row+(x>>2)),
                    vmulq_n_s32(excess,3)));
                int32x4_t warm=vrshrq_n_s32(vmulq_n_s32(fringe,halo),4);
                uint8x8_t cells=preview_pack_cells(warm);
                if(vget_lane_u32(vreinterpret_u32_u8(cells),0)) {
                    uint8x16_t amount=preview_expand_cells(cells);
                    uint8x16_t add=vbicq_u8(amount,cb_mask);
                    uint8x16_t sub=vandq_u8(vrshrq_n_u8(amount,1),cb_mask);
                    for(unsigned k=0;k<2;k++) {
                        unsigned char *p=chroma+k*stride+x;
                        vst1q_u8(p,vqsubq_u8(vqaddq_u8(vld1q_u8(p),add),sub));
                    }
                    wrote_uv=1;
                    out=vaddq_s32(out,warm);
                }
            }
            if(noise)out=vaddq_s32(out,preview_grain_delta(base,noise+(x>>3)));
            int32x4_t delta=vsubq_s32(vmaxq_s32(zero,vminq_s32(max_y,out)),base);
            uint8x8_t positive=preview_pack_cells(delta),negative=preview_pack_cells(vnegq_s32(delta));
            if(vget_lane_u32(vreinterpret_u32_u8(vorr_u8(positive,negative)),0)) {
                uint8x16_t add=preview_expand_cells(positive),sub=preview_expand_cells(negative);
                for(unsigned k=0;k<4;k++) {
                    unsigned char *p=row+k*stride+x;
                    vst1q_u8(p,vqsubq_u8(vqaddq_u8(vld1q_u8(p),add),sub));
                }
            }
        }
        if(wrote_uv) {
            if(j<dirty->first)dirty->first=j;
            if(j+4>dirty->end)dirty->end=j+4;
        }
    }
}

static inline __attribute__((always_inline)) void preview_luma(struct nx_tex_work *t,unsigned char *y,
        unsigned w,unsigned h,unsigned stride,unsigned fx,const short (*grain)[100],int with_grain) {
    uint8x16_t gain=vdupq_n_u8(nx_mist_gain(fx));
    for(unsigned j=0;j<h;j+=4) {
        unsigned char *row=y+j*stride;
        const unsigned char *map=nx_mist_field(t)+(j>>2)*NX_MIST_W;
        const short *noise=with_grain?grain[j>>3]:0;
        for(unsigned x=0;x<w;x+=16) {
            unsigned word;
            __builtin_memcpy(&word,map+(x>>2),4);
            uint8x16_t field=preview_expand_cells(vreinterpret_u8_u32(vdup_n_u32(word)));
            uint8x16_t weight=mist_weight(field,gain);
            uint8x16_t add,sub;
            if(with_grain) {
                /* Match the scalar four-pixel centre-row mean and apply
                 * its separately rounded grain after the mist mix. */
                uint8x16_t centre=vld1q_u8(row+2*stride+x);
                uint32x4_t sum=vpaddlq_u16(vpaddlq_u8(centre));
                int32x4_t mean=vreinterpretq_s32_u32(vrshrq_n_u32(sum,2));
                int32x4_t delta=preview_grain_delta(mean,noise+(x>>3));
                int16x4_t d=vmovn_s32(delta);
                add=preview_expand_cells(vqmovun_s16(vcombine_s16(d,d)));
                d=vneg_s16(d);
                sub=preview_expand_cells(vqmovun_s16(vcombine_s16(d,d)));
            }
            for(unsigned r=0;r<4;r++) {
                unsigned char *p=row+x+r*stride;
                uint8x16_t out=mist_mix16(vld1q_u8(p),field,weight);
                if(with_grain)out=vqsubq_u8(vqaddq_u8(out,add),sub);
                vst1q_u8(p,out);
            }
        }
    }
}

void nx_preview_luma_neon(struct nx_tex_work *t,unsigned char *y,
                          unsigned w,unsigned h,unsigned stride,unsigned fx) {
    preview_luma(t,y,w,h,stride,fx,0,0);
}

/* The cache covers the 800x480 live view, one fixed factor per 8x8 tile. */
void nx_preview_luma_grain_neon(struct nx_tex_work *t,unsigned char *y,
        unsigned w,unsigned h,unsigned stride,unsigned fx,const short (*grain)[100]) {
    preview_luma(t,y,w,h,stride,fx,grain,1);
}
