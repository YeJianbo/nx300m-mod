#ifndef NX_TEXTURE_H
#define NX_TEXTURE_H
#if defined(__ARM_NEON) && defined(__ARMEL__)
#include <arm_neon.h>
#endif

/* Packed settings shared by the panel, export worker and freestanding S2.
 * Zero is the unconfigured, bit-exact bypass. */
static inline int nx_tex_valid(unsigned fx) {
    return fx < 65536 && (fx & 3) < 3 && ((fx >> 2) & 15) <= 10 &&
           ((fx >> 8) & 3) < 3 && (fx >> 12) <= 10;
}
static inline int nx_tex_active(unsigned fx) {
    return fx && (((fx & 3) && (fx & 60)) || (fx & 0xcc0) || (fx >> 12) != 5);
}
static inline int nx_tex_spatial(unsigned fx) {
    return fx && (((fx & 3) && (fx & 60)) || (fx & 0xc00) || (fx >> 12) != 5);
}
static inline int nx_tex_plain_mist(unsigned fx) {
    /* Mist with optional grain, without clarity or halation. */
    return (fx>>12)==5 && (fx&3) && (fx&60) && !(fx&0xc00);
}
#define NX_TEX_W 128
#define NX_TEX_H 96
#define NX_MIST_W (2*NX_TEX_W)
struct nx_tex_work {
    unsigned short energy[NX_MIST_W*2*NX_TEX_H];
    unsigned short mid[NX_TEX_W*NX_TEX_H], coarse[NX_TEX_W*NX_TEX_H/4], far[NX_TEX_W*NX_TEX_H/16];
    unsigned mw,mh;
    unsigned char glow[NX_TEX_W*NX_TEX_H], light[NX_TEX_W*NX_TEX_H];
    unsigned cols, rows, shift;
};
static inline unsigned char nx_tex_clip(int x) {
#if defined(__arm__) && defined(__ARM_FEATURE_DSP)
    unsigned v;
    __asm__("usat %0,#8,%1":"=r"(v):"r"(x));
    return (unsigned char)v;
#else
    return (unsigned char)(x < 0 ? 0 : x > 255 ? 255 : x);
#endif
}
/* The separable kernel preserves constants, including the boundary. */
static inline void nx_tex_blur(unsigned char *map, unsigned cols, unsigned rows) {
    for (unsigned y=0; y<rows; ++y) {
        unsigned char *p=map+y*NX_TEX_W;
        unsigned left=p[0];
        for (unsigned x=0; x<cols; ++x) {
            unsigned c=p[x], right=x+1<cols?p[x+1]:c;
            p[x]=(unsigned char)((left+2*c+right+2)>>2);
            left=c;
        }
    }
    for (unsigned x=0; x<cols; ++x) {
        unsigned char *p=map+x;
        unsigned top=p[0];
        for (unsigned y=0; y<rows; ++y,p+=NX_TEX_W) {
            unsigned c=p[0], bottom=y+1<rows?p[NX_TEX_W]:c;
            p[0]=(unsigned char)((top+2*c+bottom+2)>>2);
            top=c;
        }
    }
}
static inline unsigned nx_tex_scale_shift(unsigned w, unsigned h) {
    unsigned s=1;
    while (w>((unsigned)NX_TEX_W<<s) || h>((unsigned)NX_TEX_H<<s)) ++s;
    return s;
}
static inline void nx_tex_prepare_detail(struct nx_tex_work *t, const unsigned char *luma,
                                  unsigned w, unsigned h, unsigned stride) {
    unsigned s=nx_tex_scale_shift(w,h);
    const unsigned step=1u<<s;
    t->shift=s;
    t->cols=(w+step-1)>>s;
    t->rows=(h+step-1)>>s;
    for (unsigned by=0; by<t->rows; ++by) for (unsigned bx=0; bx<t->cols; ++bx) {
        unsigned light=0, glow=0, peak=0;
#if defined(__arm__) && defined(__ARM_FEATURE_DSP)
        /* Keep the four lane maxima across the whole tile. Any skipped
         * word is below the threshold, so a nonzero maximum is >175. */
        unsigned peaks=0;
#endif
        for (unsigned dy=0; dy<step; ++dy) {
            unsigned y=(by<<s)+dy;
            const unsigned char *line=luma+(y<h?y:h-1)*stride;
            unsigned dx=0;
#if defined(__arm__) && defined(__ARM_FEATURE_DSP)
            /* Full words within the image only. Keep the exact peak as well
             * as the sum, including isolated highlights. */
            if(step>=4 && ((bx+1)<<s)<=w && !((unsigned long)line&3u)) {
                const unsigned char *p=line+(bx<<s);
                unsigned n=step>>2;
                unsigned bias=0xafafafafu;
                /* Keep the threshold and zero in registers through the
                 * row. A word without highlights only contributes light. */
                unsigned a,lo,tmp;
                __asm__ volatile(
                    "1: ldr %[a],[%[p]],#4\n\t"
                    "uqsub8 %[lo],%[a],%[bias]\n\t"
                    "usada8 %[l],%[a],%[z],%[l]\n\t"
                    "cmp %[lo],#0\n\t"
                    "beq 2f\n\t"
                    "usada8 %[g],%[lo],%[z],%[g]\n\t"
                    "usub8 %[tmp],%[a],%[pk]\n\t"
                    "sel %[pk],%[a],%[pk]\n\t"
                    "2: subs %[n],%[n],#1\n\t"
                    "bne 1b"
                    : [a]"=&r"(a),[lo]"=&r"(lo),[tmp]"=&r"(tmp),
                      [p]"+&r"(p),[n]"+&r"(n),[l]"+&r"(light),[g]"+&r"(glow),[pk]"+&r"(peaks)
                    : [bias]"r"(bias),[z]"r"(0u) : "memory","cc");
                dx=step;
            }
#endif
            for (; dx<step; ++dx) {
                unsigned x=(bx<<s)+dx;
                unsigned v=line[x<w?x:w-1];
                light+=v;
                if (v>175) {
                    glow+=v-175;
                    if (v>peak) peak=v;
                }
            }
        }
#if defined(__arm__) && defined(__ARM_FEATURE_DSP)
        if(peaks) {
            for(unsigned shift=0;shift<32;shift+=8) {
                unsigned v=(peaks>>shift)&255;
                if(v>peak)peak=v;
            }
        }
#endif
        /* Extract before reduction so small point lights survive. */
        unsigned i=by*NX_TEX_W+bx;
        t->light[i]=(unsigned char)(light>>(2*s));
        t->glow[i]=(unsigned char)((3*((3*glow)>>(2*s))+(peak?3*(peak-175):0)+2)>>2);
    }
    nx_tex_blur(t->light,t->cols,t->rows);
    nx_tex_blur(t->glow,t->cols,t->rows);
    nx_tex_blur(t->glow,t->cols,t->rows);
}
/* Integrate highlight-weighted luma before reducing. All three lobes
 * share one interpolated field. The fine plane is consumed in raster order,
 * so each finished byte can replace two already-consumed energy bytes. */
static inline unsigned char *nx_mist_field(struct nx_tex_work *t) {
    return (unsigned char *)t->energy;
}
static inline void nx_mist_geometry(struct nx_tex_work *t,unsigned w,unsigned h) {
    unsigned s=nx_tex_scale_shift(w,h),step=1u<<s;
    t->shift=s;
    t->cols=(w+step-1)>>s;t->rows=(h+step-1)>>s;
    t->mw=(w+(step>>1)-1)>>(s-1);t->mh=(h+(step>>1)-1)>>(s-1);
}
static inline void nx_mist_reduce(const unsigned short *src,unsigned pitch,
                                  unsigned w,unsigned h,unsigned short *dst) {
    for(unsigned y=0;y<h;y+=2) {
        const unsigned short *a=src+y*pitch,*b=y+1<h?a+pitch:a;
        for(unsigned x=0;x<w;x+=2) {
            unsigned r=x+1<w?x+1:x;
            dst[x>>1]=(a[x]+a[r]+b[x]+b[r]+2)>>2;
        }
        dst+=pitch>>1;
    }
}
static inline void nx_mist_blur(unsigned short *p,unsigned pitch,unsigned w,unsigned h) {
    for(unsigned y=0;y<h;y++) {
        unsigned short *row=p+y*pitch;
        unsigned a=row[0];
        for(unsigned x=0;x<w;x++) {
            unsigned b=row[x],c=x+1<w?row[x+1]:b;
            row[x]=(a+2*b+c+2)>>2;a=b;
        }
    }
    for(unsigned x=0;x<w;x++) {
        unsigned a=p[x];
        for(unsigned y=0;y<h;y++) {
            unsigned short *row=p+y*pitch+x;
            unsigned b=*row,c=y+1<h?row[pitch]:b;
            *row=(a+2*b+c+2)>>2;a=b;
        }
    }
}
/* Reuse the vertically interpolated values for a whole fine row.
 * Replicate both endpoints so the horizontal pass needs no edge tests. */
static inline void nx_mist_row(unsigned *row,const unsigned short *p,unsigned pitch,
        unsigned w,unsigned h,unsigned y,unsigned bits) {
    unsigned n=1u<<bits;
    y=2*y+1>n?2*y+1-n:0;
    unsigned j=y>>(bits+1),dy=y&(2*n-1);
    const unsigned short *a=p+j*pitch,*b=j+1<h?a+pitch:a;
    for(unsigned x=0;x<w;x++)row[x+1]=a[x]*(2*n-dy)+b[x]*dy;
    row[0]=row[1];row[w+1]=row[w];
}
static inline unsigned nx_mist_energy(const unsigned *row,unsigned x,unsigned bits) {
    unsigned n=1u<<bits,u=2*x+1+n,i=u>>(bits+1),dx=u&(2*n-1);
    return (row[i]*(2*n-dx)+row[i+1]*dx+2*n*n)>>(2*bits+2);
}
/* Q8 fractions of the near, middle and far lobes. Panel values 2/4/8
 * are 1/8, 1/4 and 1/2. Keep clipped-light compensation independent. */
struct nx_mist_weights { unsigned char near_y,mid_y,far_y,spill; };
static inline struct nx_mist_weights nx_mist_profile(unsigned fx) {
    static const struct nx_mist_weights profiles[2][11]={
        {{0,0,0,0},{20,7,1,5},{38,13,1,9},{56,20,2,14},{73,26,2,19},
         {80,30,3,23},{87,34,3,27},{93,38,4,30},{100,42,4,34},{104,46,5,37},{108,50,6,40}},
        {{0,0,0,0},{27,12,2,9},{54,23,4,17},{73,35,7,26},{91,47,10,34},
         {96,52,12,42},{101,57,15,49},{106,63,17,55},{110,68,19,61},{114,72,21,67},{118,76,23,72}}
    };
    return profiles[(fx&3)==2][(fx>>2)&15];
}
static inline int nx_mist_gain(unsigned fx) {
    struct nx_mist_weights p=nx_mist_profile(fx);
    return p.near_y+p.mid_y+p.far_y;
}
/* The upper half of energy is free once the fine map has been reduced
 * to bytes. Use it for a 16-bit light field and two centred chroma maps.
 * This storage is private to a single frame, including concurrent stills. */
#define NX_MIST_CELLS (NX_TEX_W*NX_TEX_H)
/* The tail after the two tint planes holds row flags and a frame flag. */
#define NX_MIST_CORE_ROWS (NX_MIST_CELLS-NX_TEX_H-1)
static inline const unsigned char *nx_mist_cb(const struct nx_tex_work *t) {
    return (const unsigned char *)t->energy+6*NX_MIST_CELLS;
}
/* The reducer supplies Q4 exposure with slopes 1/4/32. Retain the steep
 * shoulder in mid for emitter detection only. Diffuse with slopes 1/4/8
 * so a white surface cannot dominate its surroundings. */
static inline unsigned nx_mist_decode(unsigned v) {
    return v>7680?192+((v-7680+64)>>7):
           v>1536?96+((v-1536+32)>>6):(v+8)>>4;
}
#ifndef NX_MIST_FINISH_BLUR
#define NX_MIST_FINISH_BLUR nx_mist_blur
#endif
static inline void nx_mist_finish(struct nx_tex_work *t,unsigned fx) {
    unsigned w=t->mw,h=t->mh,cw=(w+3)>>2,ch=(h+3)>>2;
    unsigned fw=(cw+1)>>1,fh=(ch+1)>>1;
    struct nx_mist_weights p=nx_mist_profile(fx);
    nx_mist_reduce(t->energy,NX_MIST_W,w,h,t->mid);
    for(unsigned j=0;j<h;j++)for(unsigned i=0;i<w;i++){
        unsigned k=j*NX_MIST_W+i,v=t->energy[k];
        if(v>7680)t->energy[k]=7680+((v-7680+2)>>2);
    }
    nx_mist_reduce(t->mid,NX_TEX_W,t->cols,t->rows,t->coarse);
    for(unsigned j=0;j<ch;j++)for(unsigned i=0;i<cw;i++){
        unsigned k=j*(NX_TEX_W/2)+i,v=t->coarse[k];
        if(v>7680)t->coarse[k]=7680+((v-7680+2)>>2);
    }
    nx_mist_reduce(t->coarse,NX_TEX_W/2,cw,ch,t->far);
    /* Each separable pass adds half a cell squared to the variance.
     * Account for the cell integration and bilinear reconstruction. */
    unsigned side=w<h?w:h;
    unsigned near_pass=side<148?1:2,mid_pass=side<160?1:2;
    unsigned far_pass=(side*side+5120)/10240;
    for(unsigned i=0;i<near_pass;i++)NX_MIST_FINISH_BLUR(t->energy,NX_MIST_W,w,h);
    for(unsigned i=0;i<mid_pass;i++)NX_MIST_FINISH_BLUR(t->coarse,NX_TEX_W/2,cw,ch);
    for(unsigned i=0;i<far_pass;i++)NX_MIST_FINISH_BLUR(t->far,NX_TEX_W/4,fw,fh);
    unsigned middle[NX_TEX_W/2+2],far[NX_TEX_W/4+2];
    for(unsigned j=0;j<h;j++){
        nx_mist_row(middle,t->coarse,NX_TEX_W/2,cw,ch,j,2);
        nx_mist_row(far,t->far,NX_TEX_W/4,fw,fh,j,3);
        for(unsigned i=0;i<w;i++){
            unsigned k=j*NX_MIST_W+i;
            unsigned a=nx_mist_decode(t->energy[k])*p.near_y
                      +nx_mist_decode(nx_mist_energy(middle,i,2))*p.mid_y
                      +nx_mist_decode(nx_mist_energy(far,i,3))*p.far_y;
            nx_mist_field(t)[k]=(unsigned char)((a+128)>>8);
        }
    }
}
#undef NX_MIST_FINISH_BLUR
/* Averaging in the expanded domain keeps small lights in a busy scene. */
static inline unsigned nx_mist_exposure(unsigned y) {
    return y+3*(y>96?y-96:0)+28*(y>192?y-192:0);
}
static inline unsigned nx_mist_energy4(const unsigned char *p) {
#if defined(__arm__) && defined(__ARM_FEATURE_DSP)
    unsigned word,mid,hot,y,m,h;
    __builtin_memcpy(&word,p,4);
    __asm__("uqsub8 %0,%1,%2":"=r"(mid):"r"(word),"r"(0x60606060u));
    __asm__("uqsub8 %0,%1,%2":"=r"(hot):"r"(word),"r"(0xc0c0c0c0u));
    __asm__("usad8 %0,%1,%2":"=r"(y):"r"(word),"r"(0u));
    __asm__("usad8 %0,%1,%2":"=r"(m):"r"(mid),"r"(0u));
    __asm__("usad8 %0,%1,%2":"=r"(h):"r"(hot),"r"(0u));
    return y+3*m+28*h;
#else
    return nx_mist_exposure(p[0])+nx_mist_exposure(p[1])+nx_mist_exposure(p[2])+nx_mist_exposure(p[3]);
#endif
}
static inline void nx_mist_prepare(struct nx_tex_work *t,const unsigned char *src,
                                  unsigned w,unsigned h,unsigned stride,unsigned fx) {
    nx_mist_geometry(t,w,h);
    unsigned s=t->shift-1,step=1u<<s;
    for(unsigned by=0;by<t->mh;by++)for(unsigned bx=0;bx<t->mw;bx++) {
        unsigned sum=0;
        for(unsigned j=0;j<step;j++) {
            unsigned y=(by<<s)+j;
            const unsigned char *row=src+(y<h?y:h-1)*stride;
            unsigned x0=bx<<s;
            if(step>=4 && x0+step<=w && !((unsigned long)row&3u)) {
                for(unsigned i=0;i<step;i+=4)sum+=nx_mist_energy4(row+x0+i);
                continue;
            }
            for(unsigned i=0;i<step;i++) {
                unsigned x=x0+i,v=row[x<w?x:w-1];
                sum+=nx_mist_exposure(v);
            }
        }
        t->energy[by*NX_MIST_W+bx]=((sum<<4)+(step*step>>1))>>(2*s);
    }
    nx_mist_finish(t,fx);
}
static inline void nx_tex_prepare(struct nx_tex_work *t,const unsigned char *src,
                                  unsigned w,unsigned h,unsigned stride,unsigned fx) {
    if((fx&3)&&(fx&60))nx_mist_prepare(t,src,w,h,stride,fx);
    if((fx&0xc00)||(fx>>12)!=5)nx_tex_prepare_detail(t,src,w,h,stride);
    else if(!nx_tex_plain_mist(fx))nx_mist_geometry(t,w,h);
}
/* Estimate the light colour from the shoulder around a clipped core.
 * The four corners of each ring are symmetric in both sampling modes. */
static inline void nx_mist_tint(const unsigned char *y,unsigned w,unsigned h,unsigned stride,
        const unsigned char *uv,unsigned sub,const unsigned *rgb,unsigned pitch,
        int x,int row,int step,int *b,int *r) {
    int cb=0,cr=0,total=0;
    for(int ring=1;ring<=2;ring++){
        int d=ring*step/2;
        for(int k=0;k<4;k++){
            int xx=x+(k&1?d:-d),yy=row+(k&2?d:-d);
            if((unsigned)xx>=w||(unsigned)yy>=h)continue;
            int v=y[yy*stride+xx];
            if(v<104||v>=252)continue;
            int u,a;
            if(rgb){
                unsigned p=rgb[yy*pitch+xx];
                u=(144*((int)(p&255)-v))>>8;
                a=(183*((int)((p>>16)&255)-v))>>8;
            }else{
                const unsigned char *c=uv+(sub==1?yy:yy>>1)*stride+(xx&~1);
                u=c[0]-128;a=c[1]-128;
            }
            int weight=v>=172?2:1;
            cb+=u*weight;cr+=a*weight;total+=weight;
        }
    }
    static const unsigned short inv[17]={0,256,128,85,64,51,43,37,32,28,26,23,21,20,18,17,16};
    *b=(cb*inv[total]+128)>>8;
    *r=(cr*inv[total]+128)>>8;
}
static inline int nx_mist_tint_blur(struct nx_tex_work *t,unsigned char *c,int white) {
    unsigned w=t->cols,h=t->rows,cw=(w+1)>>1,ch=(h+1)>>1;
    for(unsigned j=0;j<h;j+=2) {
        unsigned char *a=c+j*NX_TEX_W,*b=j+1<h?a+NX_TEX_W:a;
        for(unsigned i=0;i<w;i+=2){
            unsigned r=i+1<w?i+1:i;
            t->mid[(j>>1)*NX_TEX_W+(i>>1)]=(a[i]+a[r]+b[i]+b[r])*16;
        }
    }
    for(unsigned pass=0;pass<(white?6u:3u);pass++)nx_mist_blur(t->mid,NX_TEX_W,cw,ch);
    unsigned changed=0;
    /* Keep the blurred colour at half resolution. Each consumer samples
     * this grid directly, without two extra upsampling passes. */
    for(unsigned j=0;j<ch;j++)for(unsigned i=0;i<cw;i++){
        unsigned k=j*NX_TEX_W+i;
        int v=(int)t->mid[k]-8192;
        int offset=(v+32)>>6;
        if(offset>10)offset=10;
        if(offset< -10)offset=-10;
        c[k]=nx_tex_clip(128+offset);
        changed|=c[k]^128;
    }
    return changed!=0;
}
/* Leave the tail of mid free for the row and frame activity flags. */
static inline unsigned char *nx_mist_core(struct nx_tex_work *t) {
    return (unsigned char *)(t->mid+NX_MIST_CELLS/4);
}
static inline int nx_mist_scatter(struct nx_tex_work *t,unsigned fx,const unsigned char *y,
        unsigned w,unsigned h,unsigned stride,const unsigned char *uv,unsigned sub,
        const unsigned *rgb,unsigned pitch) {
    unsigned cols=t->cols,rows=t->rows,step=1u<<t->shift;
    unsigned short *light=t->energy+2*NX_MIST_CELLS;
    unsigned char *cb=(unsigned char *)(light+NX_MIST_CELLS),*cr=cb+NX_MIST_CELLS;
    unsigned white=(fx&3)==2,gain=nx_mist_profile(fx).spill;
    unsigned peak=0,colour=0;
    for(unsigned j=0;j<rows;j++)for(unsigned i=0;i<cols;i++){
        unsigned k=j*NX_TEX_W+i,v=t->mid[k];
        light[k]=0;cb[k]=cr[k]=128;
        /* Require a near-clipped cell with a darker surround. A constant
         * white region contributes only its ordinary three-lobe PSF. */
        if(v<=25600)continue;
        unsigned l=i>3?i-3:0,r=i+3<cols?i+3:cols-1;
        unsigned a=(j>3?j-3:0)*NX_TEX_W,b=(j+3<rows?j+3:rows-1)*NX_TEX_W;
        unsigned bg=(t->mid[a+l]+t->mid[a+r]+t->mid[b+l]+t->mid[b+r]+2)>>2;
        if(bg>=15000 || v<=bg+16000)continue;
        unsigned knee=(v-25600)>>6;
        unsigned power=(knee*knee*(15000-bg))>>14;
        if(bg<1536)power+=((power*(1536-bg))>>11);
        if(power>65535)power=65535;
        light[k]=(unsigned short)power;
        if(power>peak)peak=power;
        if((uv||rgb)&&power>2048){
            int blue=0,red=0;
            nx_mist_tint(y,w,h,stride,uv,sub,rgb,pitch,
                         i*step+step/2,j*step+step/2,step,&blue,&red);
            unsigned amount=(power*gain)>>15;
            if(amount>96)amount=96;
            cb[k]=nx_tex_clip(128+((blue*(int)amount+128)>>8));
            cr[k]=nx_tex_clip(128+((red*(int)amount+128)>>8));
            colour|=(cb[k]^128)|(cr[k]^128);
        }
    }
    if(colour){
        colour=nx_mist_tint_blur(t,cb,white);
        colour|=nx_mist_tint_blur(t,cr,white);
    }
    t->mid[NX_MIST_CELLS-1]=0;
    if(!peak)return 0;
    unsigned cw=(cols+1)>>1,ch=(rows+1)>>1,fw=(cw+1)>>1,fh=(ch+1)>>1;
    nx_mist_reduce(light,NX_TEX_W,cols,rows,t->coarse);
    nx_mist_reduce(t->coarse,NX_TEX_W/2,cw,ch,t->far);
    for(unsigned p=0;p<3;p++)nx_mist_blur(t->coarse,NX_TEX_W/2,cw,ch);
    for(unsigned p=0;p<(white?6u:4u);p++)nx_mist_blur(t->far,NX_TEX_W/4,fw,fh);
    unsigned nearrow[NX_TEX_W/2+2],farrow[NX_TEX_W/4+2];
    for(unsigned j=0;j<rows;j++){
        nx_mist_row(nearrow,t->coarse,NX_TEX_W/2,cw,ch,j,1);
        nx_mist_row(farrow,t->far,NX_TEX_W/4,fw,fh,j,2);
        unsigned active=0;
        for(unsigned i=0;i<cols;i++){
            unsigned k=j*NX_TEX_W+i;
            unsigned near=nx_mist_energy(nearrow,i,1),wide=nx_mist_energy(farrow,i,2);
            unsigned flux=(near*3+wide*(white?3:1))*gain;
            /* Bound local spill and roll it off before adding to the field. */
            unsigned v=(flux+16384)>>15;
            v=v<24?v:v<88?24+((v-24)>>2):40+((v-88)>>4);
            if(v>64)v=64;
            unsigned core=(light[k]*gain)>>16;
            nx_mist_core(t)[k]=(unsigned char)core;
            active|=core;
            light[k]=(unsigned short)v;
        }
        t->mid[NX_MIST_CORE_ROWS+j]=(unsigned short)active;
        t->mid[NX_MIST_CELLS-1]|=(unsigned short)active;
    }
    unsigned row[NX_TEX_W+2];
    for(unsigned j=0;j<t->mh;j++){
        nx_mist_row(row,light,NX_TEX_W,cols,rows,j,1);
        unsigned char *p=nx_mist_field(t)+j*NX_MIST_W;
        for(unsigned i=0;i<t->mw;i++){
            unsigned v=nx_mist_energy(row,i,1);
            p[i]+=(unsigned char)(((255-p[i])*v+128)>>8);
        }
    }
    return colour!=0||t->mid[NX_MIST_CELLS-1];
}
static inline int nx_mist_mix(int y,int a,int gain) {
    int alpha=gain>a?gain:a+(a>>7);
    return y+a-((alpha*y+128)>>8);
}
/* Map positions are in 1/256 of a tile, relative to tile centres. */
static inline int nx_tex_sample(const unsigned char *m,unsigned pitch,unsigned cols,unsigned rows,
                                unsigned u,unsigned v) {
    u=u>128?u-128:0; v=v>128?v-128:0;
    unsigned x=u>>8,y=v>>8,dx=u&255,dy=v&255;
    if (x>=cols) x=cols-1;
    if (y>=rows) y=rows-1;
    const unsigned char *a=m+y*pitch+x,*b=y+1<rows?a+pitch:a;
    unsigned k=x+1<cols;
    int top=a[0]*(256-dx)+a[k]*dx, bottom=b[0]*(256-dx)+b[k]*dx;
    return (top*(256-dy)+bottom*dy+32768)>>16;
}
static inline int nx_mist_core_sample(const struct nx_tex_work *t,unsigned u,unsigned v) {
    if(!t->mid[NX_MIST_CELLS-1])return 0;
    return nx_tex_sample((const unsigned char *)(t->mid+NX_MIST_CELLS/4),
                         NX_TEX_W,t->cols,t->rows,u,v);
}
static inline int nx_mist_color(const struct nx_tex_work *t,unsigned u,unsigned v,int *cb,int *cr) {
    const unsigned char *b=nx_mist_cb(t);
    unsigned cw=(t->cols+1)>>1,ch=(t->rows+1)>>1;
    *cb=nx_tex_sample(b,NX_TEX_W,cw,ch,u>>1,v>>1)-128;
    *cr=nx_tex_sample(b+NX_MIST_CELLS,NX_TEX_W,cw,ch,u>>1,v>>1)-128;
    return nx_mist_core_sample(t,u,v);
}
/* Skip neutral spans completely. Colour is much lower frequency than
 * luma. Sample once per patch and protect clipped cores at pixel scale. */
struct nx_tex_dirty_rows { unsigned first,end; };
static inline struct nx_tex_dirty_rows nx_mist_uv(const struct nx_tex_work *t,const unsigned char *y,
        unsigned char *uv,unsigned w,unsigned h,unsigned stride,unsigned sub) {
    struct nx_tex_dirty_rows dirty={h,0};
    if(!uv)return dirty;
    unsigned step=2u<<t->shift,half=step>>1,inc=128u>>t->shift;
    int fusion=t->mid[NX_MIST_CELLS-1];
    unsigned span=step>=64?16:step>=32?8:step>=16?4:2;
    unsigned cw=(t->cols+1)>>1,ch=(t->rows+1)>>1;
#ifdef NX_TEXTURE_PREVIEW_TINT_BOUNDS
    unsigned tint_row=~0u,tint_first=0,tint_end=0;
#endif
    for(unsigned row=0;row<h;row+=span) {
        unsigned endrow=row+span<h?row+span:h;
        int wrote_uv=0;
        unsigned cv=(row+endrow)*inc;
        unsigned cy=cv>128?(cv-128)>>8:0;
        int active=fusion&&(t->mid[NX_MIST_CORE_ROWS+cy]||
            (cy+1<t->rows&&t->mid[NX_MIST_CORE_ROWS+cy+1]));
        unsigned v=((row+endrow)>>1)*inc;
        v=v>128?v-128:0;
        unsigned dy=v&255;
        unsigned colour_row=v>>8;
        const unsigned char *a=nx_mist_cb(t)+colour_row*NX_TEX_W;
        const unsigned char *b=colour_row+1<ch?a+NX_TEX_W:a;
#ifdef NX_TEXTURE_PREVIEW_TINT_BOUNDS
        unsigned first=0,end_col=cw+1;
        if(!active) {
            /* Four preview strips can use the same two map rows. Skip
             * neutral columns before and after their tint footprint. */
            if(tint_row!=colour_row) {
                tint_row=colour_row;tint_first=cw;tint_end=0;
                unsigned i=0;
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
                for(;i+4<=cw;i+=4) {
                    unsigned a0,a1,b0,b1;
                    __builtin_memcpy(&a0,a+i,4);
                    __builtin_memcpy(&b0,b+i,4);
                    __builtin_memcpy(&a1,a+NX_MIST_CELLS+i,4);
                    __builtin_memcpy(&b1,b+NX_MIST_CELLS+i,4);
                    unsigned bits=(a0^0x80808080u)|(b0^0x80808080u)|
                                  (a1^0x80808080u)|(b1^0x80808080u);
                    if(!bits)continue;
                    if(tint_first==cw)tint_first=i+(__builtin_ctz(bits)>>3);
                    tint_end=i+((31-__builtin_clz(bits))>>3)+2;
                }
#endif
                for(;i<cw;i++) {
                    if(!((a[i]^128)|(b[i]^128)|(a[i+NX_MIST_CELLS]^128)|(b[i+NX_MIST_CELLS]^128)))continue;
                    if(tint_first==cw)tint_first=i;
                    tint_end=i+2; /* The next segment still blends this cell. */
                }
            }
            if(!tint_end)continue;
            first=tint_first;end_col=tint_end;
        }
#endif
        int cb=0,cr=0;
#ifdef NX_TEXTURE_PREVIEW_TINT_BOUNDS
        for(unsigned i=first,x=first?half+(first-1)*step:0;x<w&&i<end_col;i++){
#else
        for(unsigned i=0,x=0;x<w;i++){
#endif
            unsigned c=i<cw?i:cw-1;
            int nextb=a[c]*(256-dy)+b[c]*dy-32768;
            int nextr=a[c+NX_MIST_CELLS]*(256-dy)+b[c+NX_MIST_CELLS]*dy-32768;
            if(!i){cb=nextb;cr=nextr;}
            unsigned end=half+i*step;
            if(end>w)end=w;
            if(!active&&!((cb+128)>>8)&&!((cr+128)>>8)&&!((nextb+128)>>8)&&!((nextr+128)>>8)){
                x=(end+1)&~1u;
            }else{
                int db=(nextb-cb)*(int)inc,dr=(nextr-cr)*(int)inc;
                for(;x<end;x+=span){
                    unsigned count=end-x<span?end-x:span;
                    int pos=i?(int)(x+count/2+half-i*step):0;
                    int u=(cb*256+db*pos+32768)>>16,r=(cr*256+dr*pos+32768)>>16;
                    int core=active?nx_mist_core_sample(t,(x+count/2)*inc*2,cv):0;
                    if(core){
                        wrote_uv=1;
                        for(unsigned j=row;j<endrow;j+=sub){
                            unsigned char *dst=uv+(sub==1?j:j>>1)*stride;
                            for(unsigned z=x;z<x+count;z+=2){
                                int du=dst[z]-128+u,dr=dst[z+1]-128+r;
                                dst[z]=nx_tex_clip(128+((du*(256-core)+128)>>8));
                                dst[z+1]=nx_tex_clip(128+((dr*(256-core)+128)>>8));
                            }
                        }
                        continue;
                    }
                    if(!(u|r))continue;
#if defined(__ARM_NEON) && defined(__ARMEL__)
                    if(count==16){
                        wrote_uv=1;
                        uint8x16_t add=vreinterpretq_u8_u16(vdupq_n_u16(
                            (u>0?u:0)|((r>0?r:0)<<8)));
                        uint8x16_t reduce=vreinterpretq_u8_u16(vdupq_n_u16(
                            (u<0?-u:0)|((r<0?-r:0)<<8)));
                        for(unsigned j=row;j<endrow;j+=sub){
                            unsigned char *dst=uv+(sub==1?j:j>>1)*stride+x;
                            uint16x8_t yy=vreinterpretq_u16_u8(vld1q_u8(y+j*stride+x));
                            uint8x16_t mask=vreinterpretq_u8_u16(vcltq_u16(
                                vandq_u16(yy,vdupq_n_u16(255)),vdupq_n_u16(245)));
                            uint8x16_t orig=vld1q_u8(dst);
                            uint8x16_t out=vqsubq_u8(vqaddq_u8(orig,add),reduce);
                            vst1q_u8(dst,vbslq_u8(mask,out,orig));
                        }
                        continue;
                    }
#endif
                    for(unsigned j=row;j<endrow;j+=sub){
                        unsigned char *dst=uv+(sub==1?j:j>>1)*stride;
                        const unsigned char *src=y+j*stride;
                        for(unsigned z=x;z<x+count;z+=2){
                            if(src[z]>=245)continue;
                            wrote_uv=1;
                            dst[z]=nx_tex_clip(dst[z]+u);dst[z+1]=nx_tex_clip(dst[z+1]+r);
                        }
                    }
                }
            }
            cb=nextb;cr=nextr;
        }
        if(wrote_uv) {
            if(!dirty.end)dirty.first=row;
            dirty.end=endrow;
        }
    }
    return dirty;
}
static inline int nx_tex_noise(unsigned x,unsigned y,unsigned seed) {
    unsigned n=(x*0x9e3779b9u)^(y*0x85ebca6bu)^seed;
    n^=n>>16; n*=0x7feb352du; n^=n>>15;
    return (int)(n&255)+(int)((n>>8)&255)-255;
}
static inline int nx_tex_grain_factor(unsigned fx,unsigned gx,unsigned gy,unsigned seed) {
    unsigned size=(fx>>8)&3;
    int n=nx_tex_noise(gx,gy,seed);
    if(size)n=(n+3*nx_tex_noise(gx>>size,gy>>size,seed^0x1bd11bdau))>>2;
    return n*(int)((fx>>6)&3);
}
static inline int nx_tex_mapped(unsigned fx,int light,int glow,int mist,int noise,int luma,int *warm) {
    int halo=(fx>>10)&3,clarity=(int)(fx>>12)-5;
    int out=luma;
    *warm=0;
    if(fx && clarity) {
        int detail=luma-light;
        detail=detail>64?64:detail< -64?-64:detail;
        out+=(detail*clarity+8)>>4;
    }
    if((fx&3)&&(fx&60)) {
        int gain=nx_mist_gain(fx);
        out+=nx_mist_mix(luma,mist,gain)-luma;
    }
    if(halo) {
        int fringe=glow-(luma>175?3*(luma-175):0);
        if(fringe>0) {
            *warm=(fringe*halo+8)>>4;
            out+=*warm;
        }
    }
    if(noise)out+=(noise*luma*(255-luma)+524288)>>20;
    return nx_tex_clip(out);
}
static inline int nx_tex_pixel(unsigned fx,const struct nx_tex_work *t,
        unsigned u,unsigned v,unsigned x,unsigned y,unsigned seed,int luma,int *warm) {
    int light=0,glow=0,mist=0,noise=0;
    if(fx && (fx>>12)!=5)light=nx_tex_sample(t->light,NX_TEX_W,t->cols,t->rows,u,v);
    if(fx&0xc00)glow=nx_tex_sample(t->glow,NX_TEX_W,t->cols,t->rows,u,v);
    if((fx&3)&&(fx&60))mist=nx_tex_sample((const unsigned char *)t->energy,NX_MIST_W,t->mw,t->mh,2*u,2*v);
    if(fx&0xc0) {
        unsigned shift=t&&t->shift<24?t->shift:0;
        noise=nx_tex_grain_factor(fx,x>>shift,y>>shift,seed);
    }
    return nx_tex_mapped(fx,light,glow,mist,noise,luma,warm);
}

/* A span ends before either map crosses its next cell centre. */
static inline int nx_tex_ramp(const unsigned char *p,unsigned pitch,unsigned w,unsigned h,
        unsigned u,unsigned v,unsigned inc,int *slope) {
    v=v>128?v-128:0;
    unsigned y=v>>8,dy=v&255,x=u>128?(u-128)>>8:0;
    unsigned dx=u>128?(u-128)&255:0,k=u>=128 && x+1<w;
    const unsigned char *a=p+y*pitch+x,*b=y+1<h?a+pitch:a;
    int left=a[0]*(256-dy)+b[0]*dy,right=a[k]*(256-dy)+b[k]*dy;
    *slope=(right-left)*(int)inc;
    return left*256+(right-left)*(int)dx+32768;
}

/* Grain still changes on the original tile boundaries. A mist cell is
 * half as wide. Interpolate just one field in the full-resolution loop. */
static inline int nx_tex_render_prepared(unsigned fx,const unsigned char *src,unsigned char *dst,
        unsigned char *uv,unsigned w,unsigned first,unsigned end_row,unsigned stride,unsigned subsample_y,
        unsigned seed,struct nx_tex_work *t) {
    unsigned shift=t->shift,step=1u<<(shift-1),half=step>>1,inc=256u>>(shift-1);
    int gain=nx_mist_gain(fx);
    short grain[NX_TEX_W];
    for(unsigned j=first;j<end_row;++j) {
        const unsigned char *in=src+j*stride;
        unsigned char *out=dst+j*stride;
        if(step==1 || !nx_tex_plain_mist(fx)) {
            for(unsigned x=0;x<w;) {
                unsigned last=x+(half?half:1);
                if(last>w)last=w;
                unsigned u=x*(inc>>1),v=j*(inc>>1);
                int dl=0,dg=0,dm=0,l=0,g=0,m=0;
                if((fx>>12)!=5)l=nx_tex_ramp(t->light,NX_TEX_W,t->cols,t->rows,u,v,inc>>1,&dl);
                if(fx&0xc00)g=nx_tex_ramp(t->glow,NX_TEX_W,t->cols,t->rows,u,v,inc>>1,&dg);
                if((fx&3)&&(fx&60))
                    m=nx_tex_ramp(nx_mist_field(t),NX_MIST_W,t->mw,t->mh,2*u,2*v,inc,&dm);
                int noise=(fx&0xc0)?nx_tex_grain_factor(fx,x>>shift,j>>shift,seed):0;
                for(;x<last;x++,l+=dl,g+=dg,m+=dm) {
                    int warm;
                    out[x]=nx_tex_mapped(fx,l>>16,g>>16,m>>16,noise,in[x],&warm);
                    if(warm&&!(x&1)&&(subsample_y==1||!(j&1))) {
                        unsigned char *c=uv+(subsample_y==1?j:j>>1)*stride+x;
                        c[0]=nx_tex_clip(c[0]-((warm+1)>>1));
                        c[1]=nx_tex_clip(c[1]+warm);
                    }
                }
            }
        } else {
            if((fx&0xc0) && !(j&(2*step-1)))for(unsigned i=0;i<t->cols;i++)
                grain[i]=(short)nx_tex_grain_factor(fx,i,j>>shift,seed);
            unsigned v=j*inc>128?j*inc-128:0,dy=v&255;
            const unsigned char *a=nx_mist_field(t)+(v>>8)*NX_MIST_W;
            const unsigned char *b=(v>>8)+1<t->mh?a+NX_MIST_W:a;
            int left=a[0]*(256-dy)+b[0]*dy;
            unsigned x=0;
            for(unsigned col=0;x<w;col++) {
                unsigned k=col<t->mw?col:t->mw-1;
                int right=a[k]*(256-dy)+b[k]*dy;
                unsigned last=half+col*step;
                if(last>w)last=w;
                int da=(right-left)*(int)inc;
                int val=left*256+32768;
                if(fx&0xc0) {
                    for(;x<last;x++,val+=da) {
                        int y=in[x],noise=grain[x>>shift];
                        out[x]=nx_tex_clip(nx_mist_mix(y,val>>16,gain)+((noise*y*(255-y)+524288)>>20));
                    }
                } else for(;x<last;x++,val+=da)
                    out[x]=(unsigned char)nx_mist_mix(in[x],val>>16,gain);
                left=right;
            }
        }
        if(in!=out)for(unsigned x=w;x<stride;++x)out[x]=in[x];
    }
    return 0;
}

static inline int nx_tex_render(unsigned fx,const unsigned char *src,unsigned char *dst,
        unsigned char *uv,unsigned w,unsigned h,unsigned stride,unsigned subsample_y,
        unsigned seed,struct nx_tex_work *t) {
    if(!nx_tex_spatial(fx)) {
        /* Grain is constant within a tile, including the clipped right edge. */
        unsigned shift=nx_tex_scale_shift(w,h),step=1u<<shift;
        t->shift=shift;t->cols=(w+step-1)>>shift;t->rows=(h+step-1)>>shift;
        for(unsigned j=0;j<h;++j) {
            const unsigned char *in=src+j*stride;
            unsigned char *out=dst+j*stride;
            unsigned x=0;
            while(x<w) {
                int noise=nx_tex_grain_factor(fx,x>>shift,j>>shift,seed);
                unsigned end=x+step;
                if(end>w)end=w;
                for(;x<end;++x) {
                    int y=in[x];
                    out[x]=nx_tex_clip(y+((noise*y*(255-y)+524288)>>20));
                }
            }
            if(in!=out)for(;x<stride;++x)out[x]=in[x];
        }
        return 0;
    }
    nx_tex_prepare(t,src,w,h,stride,fx);
    if((fx&3)&&(fx&60)){
        if(nx_mist_scatter(t,fx,src,w,h,stride,uv,subsample_y,0,0))
            nx_mist_uv(t,src,uv,w,h,stride,subsample_y);
    }
    return nx_tex_render_prepared(fx,src,dst,uv,w,0,h,stride,subsample_y,seed,t);
}
static inline int nx_tex_yuv(unsigned fx,unsigned char *y,unsigned char *uv,
        unsigned w,unsigned h,unsigned stride,unsigned subsample_y,unsigned seed,
        struct nx_tex_work *work) {
    if (!nx_tex_valid(fx)) return -1;
    if (!nx_tex_active(fx)) return 0;
    if (!y || !work || !w || !h || w>8192 || h>8192 || stride<w || stride>16384 ||
        (w&1) || (subsample_y!=1 && subsample_y!=2) ||
        (subsample_y==2 && (h&1)) || ((fx&0xc00) && !uv)) return -1;
    return nx_tex_render(fx,y,y,uv,w,h,stride,subsample_y,seed,work);
}
#endif
