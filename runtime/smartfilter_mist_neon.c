/* Built separately with NEON, called only on a kernel-advertised ARM
 * Advanced SIMD CPU. Match scalar energy, diffusion and grain rounding. */
#include <arm_neon.h>
#include "nx_texture.h"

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

/* With 0 < gain < 128 the complementary coefficient fits a byte,
 * including field=255 (weight zero). A bias of 127 exactly reproduces
 * y - ((y*alpha + 128) >> 8), including the half-way case. */
static inline uint8x16_t mist_weight(uint8x16_t field,uint8x16_t gain) {
    return vsubq_u8(vsubq_u8(vdupq_n_u8(0),vmaxq_u8(field,gain)),vshrq_n_u8(field,7));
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

/* Same 4x4 exposure and per-cell transfer as the scalar preview. Each
 * 16-byte load contributes four cells. Even 16 clipped samples fit u16. */
void nx_preview_map_neon(struct nx_tex_work *t,const unsigned char *y,
                         unsigned w,unsigned h,unsigned stride,unsigned fx) {
    for(unsigned j=0;j<h;j+=4) {
        const unsigned char *row=y+j*stride;
        unsigned short *out=t->energy+(j>>2)*NX_MIST_W;
        for(unsigned x=0;x<w;x+=16) {
            uint16x8_t light=vdupq_n_u16(0),mid=light,hot=light;
            for(unsigned r=0;r<4;r++) {
                uint8x16_t a=vld1q_u8(row+x+r*stride);
                light=vpadalq_u8(light,a);
                mid=vpadalq_u8(mid,vqsubq_u8(a,vdupq_n_u8(96)));
                hot=vpadalq_u8(hot,vqsubq_u8(a,vdupq_n_u8(192)));
            }
            uint16x8_t v=vmlaq_n_u16(vmlaq_n_u16(light,mid,3),hot,28);
            vst1_u16(out+(x>>2),vpadd_u16(vget_low_u16(v),vget_high_u16(v)));
        }
    }
    nx_mist_finish(t,fx);
}

void nx_preview_luma_neon(struct nx_tex_work *t,unsigned char *y,
                          unsigned w,unsigned h,unsigned stride,unsigned fx) {
    uint8x16_t gain=vdupq_n_u8(nx_mist_gain(fx));
    for(unsigned j=0;j<h;j+=4) {
        unsigned char *row=y+j*stride;
        const unsigned char *map=nx_mist_field(t)+(j>>2)*NX_MIST_W;
        for(unsigned x=0;x<w;x+=16) {
            unsigned word;
            __builtin_memcpy(&word,map+(x>>2),4);
            uint8x8_t f=vreinterpret_u8_u32(vdup_n_u32(word));
            uint8x8_t pairs=vzip_u8(f,f).val[0];
            uint8x16_t twice=vcombine_u8(pairs,pairs);
            uint8x16_t field=vzipq_u8(twice,twice).val[0];
            uint8x16_t weight=mist_weight(field,gain);
            for(unsigned r=0;r<4;r++) {
                unsigned char *p=row+x+r*stride;
                vst1q_u8(p,mist_mix16(vld1q_u8(p),field,weight));
            }
        }
    }
}
