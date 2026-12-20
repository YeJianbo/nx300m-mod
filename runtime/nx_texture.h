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
static inline int nx_mist_strength(unsigned fx) {
    static const unsigned char gain[2][11]={
        {0,5,9,14,19,23,27,30,34,37,40},
        {0,9,17,26,34,42,49,55,61,67,72}
    };
    return gain[(fx&3)==2][(fx>>2)&15];
}
/* A little more local mixing in white mist. Scatter energy keeps the
 * original strength so smoothing a face does not raise the distant veil. */
static inline int nx_mist_gain(unsigned fx) {
    int g=nx_mist_strength(fx);
    return (fx&3)==2?g+((g*3+2)>>2):g;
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
static inline void nx_mist_finish(struct nx_tex_work *t,unsigned fx) {
    nx_mist_reduce(t->energy,NX_MIST_W,t->mw,t->mh,t->mid);
    int gain=nx_mist_gain(fx);
    for(unsigned y=0;y<t->mh;y++)for(unsigned x=0;x<t->mw;x++){
        unsigned i=y*NX_MIST_W+x,v=t->energy[i];
        unsigned a=v>480*16?192+((v-480*16+256)>>9):
            v>96*16?96+((v-96*16+32)>>6):(v+8)>>4;
        nx_mist_field(t)[i]=(unsigned char)((a*gain+128)>>8);
    }
}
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
    int cb=0,cr=0;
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
            cb+=u*weight;cr+=a*weight;
        }
    }
    *b=cb;*r=cr;
}
/* Piecewise approximation of sqrt for a nonnegative Q12 exposure.
 * Interpolate between powers of four, preserving zero exactly. */
static inline unsigned nx_mist_root(unsigned v) {
    if(!v)return 0;
    unsigned s=(31-__builtin_clz(v))>>1;
    return (((v>>s)+(2u<<s))*85+128)>>8;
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
        int offset=(v*(white?45:52)+512)>>10;
        if(offset>20)offset=20+(offset-20)/6;
        if(offset< -20)offset=-20+(offset+20)/6;
        c[k]=nx_tex_clip(128+offset);
        changed|=c[k]^128;
    }
    return changed!=0;
}
/* The point map occupies the first quarter of mid. The next half is
 * free after the reductions. Store the white core there at light-grid
 * resolution, separate from the wider, coloured halo. */
static inline unsigned char *nx_mist_core(struct nx_tex_work *t) {
    return (unsigned char *)(t->mid+NX_MIST_CELLS/4);
}
static inline int nx_mist_scatter(struct nx_tex_work *t,unsigned fx,const unsigned char *y,
        unsigned w,unsigned h,unsigned stride,const unsigned char *uv,unsigned sub,
        const unsigned *rgb,unsigned pitch) {
    unsigned cols=t->cols,rows=t->rows,step=1u<<t->shift;
    unsigned short *light=t->energy+2*NX_MIST_CELLS;
    unsigned char *cb=(unsigned char *)(light+NX_MIST_CELLS),*cr=cb+NX_MIST_CELLS;
    int white=(fx&3)==2,gain=nx_mist_strength(fx);
    unsigned peak=0,colour=0;
    /* A high local density usually indicates a bright surface. Restrict
     * the large boost to points surrounded by substantially darker tiles. */
    for(unsigned j=0;j<rows;j++)for(unsigned i=0;i<cols;i++){
        unsigned k=j*NX_TEX_W+i,v=t->mid[k];
        light[k]=0;cb[k]=cr[k]=128;
        /* A point light can straddle multiple fine cells. Check the
         * whole tile for a clipped source, then use its integrated energy
         * rather than the sample count or the brightest quadrant. */
        if(v<384)continue;
        unsigned l=i>3?i-3:0,r=i+3<cols?i+3:cols-1;
        unsigned a=(j>3?j-3:0)*NX_TEX_W,b=(j+3<rows?j+3:rows-1)*NX_TEX_W;
        unsigned bg=(t->mid[a+l]+t->mid[a+r]+t->mid[b+l]+t->mid[b+r]+2)>>2;
        unsigned floor=bg>14592?bg:14592;
        unsigned e;
        if(v<=15872){
            if(bg>=768||v<=bg+160)continue;
            unsigned above=(j?j-1:j)*NX_TEX_W+i,below=(j+1<rows?j+1:j)*NX_TEX_W+i;
            if(t->mid[above]>2048||t->mid[below]>2048||
               (i&&t->mid[k-1]>2048)||(i+1<cols&&t->mid[k+1]>2048))continue;
            unsigned x0=i*step,y0=j*step,jump=step>=16?step>>4:1;
            int point=0;
            for(unsigned ry=jump>>1;ry<step&&y0+ry<h&&!point;ry+=jump){
                const unsigned char *row=y+(y0+ry)*stride+x0;
                for(unsigned rx=jump>>1;rx<step&&x0+rx<w;rx+=jump)
                    if(row[rx]>240){point=1;break;}
            }
            if(!point)continue;
            e=((v-bg)*(768-bg)+2048)>>12;
        }else{
            if(v<=floor)continue;
            e=(v-floor+2)>>2;
        }
        /* Turn the soft shoulder into a source mask. Large off-white
         * surfaces must not emit the colour of their surroundings. */
        if(v>15872 && v<32256){
            unsigned knee=(v-15872)>>6;
            e=(e*((knee*knee*3>>2)+16384)+32768)>>16;
        }
        unsigned sparse=bg<744?744-bg:0;
        unsigned surround=(t->mid[(j?j-1:j)*NX_TEX_W+i]+t->mid[(j+1<rows?j+1:j)*NX_TEX_W+i]+
                       t->mid[k-(i!=0)]+t->mid[k+(i+1<cols)]+2)>>2;
        unsigned focus=surround>30208?(surround-30208)>>5:0;
        if(focus){
            unsigned active=0,count=0;
            for(int dy=-6;dy<=6;dy+=2)for(int dx=-6;dx<=6;dx+=2){
                if(i+dx>=cols||j+dy>=rows)continue;
                if(t->mid[(j+dy)*NX_TEX_W+i+dx]>21000)active++;
                count++;
            }
            unsigned limit=count>>2;
            if(active>=limit)focus=0;
            else if(active+4>limit)focus=focus*(limit-active)>>2;
        }
        unsigned fade=bg>5500?(bg-5500)>>6:0;
        if(fade>96)fade=96;
        unsigned power=(e*(20+sparse+focus)*(128-fade)+1024)>>11;
        unsigned limit=47000+(sparse>145?18535:sparse*128);
        if(power>limit)power=limit;
        light[k]=(unsigned short)power;
        if(power>peak)peak=power;
        int blue=0,red=0;
        if(uv||rgb)nx_mist_tint(y,w,h,stride,uv,sub,rgb,pitch,
                   i*step+step/2,j*step+step/2,step,&blue,&red);
        int weight=(int)((e*gain+1024)>>11);
        if(weight>94)weight=94;
        /* Only a red-dominant shoulder carries strong amber. Pale
         * yellow reflections otherwise tint skin and light clothing. */
        if(blue<0&&red>0 && 2*red>=-blue){
            blue*=2;
            red*=2;
        }else if(blue<0&&red>=0){
            if(blue< -100)blue=-100;
            if(white){red=0;blue/=4;}
            else blue=blue*3/8;
        }
        if(bg>9000)weight>>=2;
        blue=blue>192?192:blue< -192?-192:blue;
        red=red>192?192:red< -192?-192:red;
        cb[k]=nx_tex_clip(128+((blue*weight+64)>>7));
        cr[k]=nx_tex_clip(128+((red*weight+64)>>7));
        colour|=(cb[k]^128)|(cr[k]^128);
    }
    t->mid[NX_MIST_CELLS-1]=0;
    if(!peak)return 0;
    nx_mist_reduce(light,NX_TEX_W,cols,rows,t->coarse);
    nx_mist_reduce(t->coarse,NX_TEX_W/2,(cols+1)>>1,(rows+1)>>1,t->far);
    unsigned fw=(cols+3)>>2,fh=(rows+3)>>2;
    for(unsigned pass=0;pass<4;pass++)nx_mist_blur(t->far,NX_TEX_W/4,fw,fh);
    unsigned cw=(cols+1)>>1,ch=(rows+1)>>1;
    for(unsigned n=0;n<3;n++)nx_mist_blur(t->coarse,NX_TEX_W/2,cw,ch);
    /* Separate broad scatter from isolated clipped points. Mid is free
     * after source extraction. Its last quarter survives both tint passes. */
    unsigned bw=(fw+1)>>1,bh=(fh+1)>>1;
    unsigned short *broad=t->mid+3*NX_MIST_CELLS/4;
    unsigned short *warm=broad+NX_MIST_CELLS/64;
    unsigned short *spot_colour=warm+NX_MIST_CELLS/16;
    for(unsigned j=0;j<rows;j++)for(unsigned i=0;i<cols;i++){
        unsigned k=j*NX_TEX_W+i,power=light[k];
        t->mid[k]=power<=30000?0:power<=47000?(power-30000)*3:power<64000?(64000-power)*3:0;
    }
    nx_mist_reduce(t->mid,NX_TEX_W,cols,rows,t->mid);
    nx_mist_reduce(t->mid,NX_TEX_W/2,cw,ch,t->mid);
    nx_mist_reduce(t->mid,NX_TEX_W/4,fw,fh,broad);
    /* Let scattered light leave the image instead of reflecting the
     * broad blur back into the corners on every pass. */
    for(unsigned n=0;n<(white?21u:11u);n++){
        nx_mist_blur(broad,NX_TEX_W/8,bw,bh);
        for(unsigned i=0;i<bw;i++){
            unsigned k=(bh-1)*(NX_TEX_W/8)+i;
            broad[i]-=(broad[i]+4)>>3;
            broad[k]-=(broad[k]+4)>>3;
        }
        for(unsigned j=0;j<bh;j++){
            unsigned k=j*(NX_TEX_W/8);
            broad[k]-=(broad[k]+4)>>3;
            broad[k+bw-1]-=(broad[k+bw-1]+4)>>3;
        }
    }
    /* Tint is local to the emitting lights. Smooth the colour support
     * before sampling it to avoid rectangular boundaries in the wings. */
    if(colour){
        for(unsigned j=0;j<fh;j++)for(unsigned i=0;i<fw;i++){
            unsigned z=j*(NX_TEX_W/4)+i;
            warm[z]=spot_colour[z]=0;
        }
        for(unsigned j=0;j<rows;j++)for(unsigned i=0;i<cols;i++){
            unsigned k=j*NX_TEX_W+i;
            if(light[k]<=30000)continue;
            unsigned z=(j>>2)*(NX_TEX_W/4)+(i>>2);
            if(light[k]>48000){
                if((cb[k]!=128||cr[k]!=128)&&cb[k]>96&&cb[k]<160&&cr[k]>96&&cr[k]<160)
                    spot_colour[z]=white?2048:4096;
            }else if(cb[k]<128)warm[z]=4096;
        }
        for(unsigned n=0;n<2;n++){
            nx_mist_blur(warm,NX_TEX_W/4,fw,fh);
            if(peak>48000)nx_mist_blur(spot_colour,NX_TEX_W/4,fw,fh);
        }
        colour=nx_mist_tint_blur(t,cb,white);
        colour|=nx_mist_tint_blur(t,cr,white);
    }
    /* Isolated light response. */
    unsigned short *spots=t->mid;
    if(peak>48000){
        for(unsigned j=0;j<rows;j++)for(unsigned i=0;i<cols;i++){
            unsigned a=light[j*NX_TEX_W+i];
            light[j*NX_TEX_W+i]=a>48000?(a-48000)*3:0;
        }
        nx_mist_reduce(light,NX_TEX_W,cols,rows,spots);
        for(unsigned n=0;n<15;n++)nx_mist_blur(spots,NX_TEX_W/2,cw,ch);
    }
    /* Evaluate both wide lobes just once per light cell. Blend the
     * result back into the finer field before the full-size pass. */
    unsigned broadrow[NX_TEX_W/8+2],warmrow[NX_TEX_W/4+2],pointrow[NX_TEX_W/4+2];
    unsigned spotrow[NX_TEX_W/2+2],nearrow[NX_TEX_W/2+2],farrow[NX_TEX_W/4+2];
    /* Q16 reciprocals of nx_mist_gain. Recover the local brightness
     * before applying the long tail, without per-cell integer division. */
    static const unsigned short reciprocal[2][11]={
        {0,13107,7282,4681,3449,2849,2427,2185,1928,1771,1638},
        {0,4096,2185,1425,1092,886,762,683,612,560,520}
    };
    unsigned inv=reciprocal[white][(fx>>2)&15];
    for(unsigned j=0;j<rows;j++){
        if(peak>48000)t->mid[NX_MIST_CORE_ROWS+j]=0;
        nx_mist_row(broadrow,broad,NX_TEX_W/8,bw,bh,j,3);
        if(colour&&!(j&1)){
            nx_mist_row(warmrow,warm,NX_TEX_W/4,fw,fh,j,2);
            if(peak>48000)nx_mist_row(pointrow,spot_colour,NX_TEX_W/4,fw,fh,j,2);
        }
        if(peak>48000)nx_mist_row(spotrow,spots,NX_TEX_W/2,cw,ch,j,1);
        nx_mist_row(nearrow,t->coarse,NX_TEX_W/2,cw,ch,j,1);
        nx_mist_row(farrow,t->far,NX_TEX_W/4,fw,fh,j,2);
        for(unsigned i=0;i<cols;i++){
            unsigned near=nx_mist_energy(nearrow,i,1),wide=nx_mist_energy(farrow,i,2);
            unsigned veil=nx_mist_energy(broadrow,i,3);
            const unsigned char *block=nx_mist_field(t)+2*j*NX_MIST_W+2*i;
            unsigned dx=2*i+1<t->mw,dy=2*j+1<t->mh?NX_MIST_W:0;
            unsigned pix=(block[0]+block[dx]+block[dy]+block[dy+dx]+2)>>2;
            unsigned lum=(pix*inv+128)>>8;
            unsigned att=lum<56?256:lum>=140?4:424-lum*3;
            unsigned low=nx_mist_root(wide);
            unsigned light_q=near*(white?21:22)+wide*(white?7:5)+(((veil*att+128)>>8)*(white?505:333));
            unsigned floor_q=low*(white?1960:1830);
            int chroma=colour&&!((i|j)&1);
            if(chroma&&veil){
                unsigned z=(j>>1)*NX_TEX_W+(i>>1);
                int tint=(int)((veil*gain+512)>>10);
                if(tint>12)tint=12;
                if(white)tint+=(tint+1)>>1;
                unsigned strength=nx_mist_energy(warmrow,i,2);
                if(strength>256)strength=256;
                int warmth=(int)((tint*att*strength+32768)>>16);
                cb[z]=nx_tex_clip(cb[z]-warmth);
                if(!white)cr[z]=nx_tex_clip(cr[z]+((warmth+1)>>1));
            }
            unsigned core=0;
            if(peak>48000){
                unsigned spot=nx_mist_energy(spotrow,i,1);
                light_q+=spot*(white?220:357);
                if(near>1250&&spot>240&&lum>60){
                    unsigned local=lum-60;
                    if(local>140)local=140;
                    unsigned density=near-1250;
                    if(density>1024)density=1024;
                    if(spot<368)density=(density*(spot-240)+64)>>7;
                    core=(local*density*gain*(white?4u:5u)+32768)>>16;
                    if(core>255)core=255;
                }
                if(chroma&&spot){
                    unsigned z=(j>>1)*NX_TEX_W+(i>>1);
                    int tint=(int)((spot*gain*(white?1:3)+1024)>>11);
                    if(tint>12)tint=12;
                    unsigned strength=nx_mist_energy(pointrow,i,2);
                    if(strength<256)tint=(tint*strength+128)>>8;
                    cb[z]=nx_tex_clip(cb[z]+(white?tint:-tint));
                    cr[z]=nx_tex_clip(cr[z]+(white?-tint/2:tint));
                }
            }
            if(floor_q>light_q)light_q+=((floor_q-light_q)*att)>>8;
            unsigned raw=(light_q*gain+8192)>>14;
            unsigned value=raw<168?raw:raw<240?168+((raw-168)>>1):
                raw<400?204+((raw-240)>>2):raw<576?244+((raw-400)>>4):255;
            unsigned k=j*NX_TEX_W+i;
            if(peak>48000)nx_mist_core(t)[k]=(unsigned char)core;
            if(core){
                t->mid[NX_MIST_CORE_ROWS+j]=t->mid[NX_MIST_CELLS-1]=1;
                value+=((255-value)*core+128)>>8;
            }
            light[k]=value;
        }
    }
    unsigned row[NX_TEX_W+2];
    for(unsigned j=0;j<t->mh;j++){
        nx_mist_row(row,light,NX_TEX_W,cols,rows,j,1);
        unsigned char *p=nx_mist_field(t)+j*NX_MIST_W;
        for(unsigned i=0;i<t->mw;i+=2){
            unsigned k=i>>1;
            unsigned a=row[k],b=row[k+1],c=row[k+2];
            if(!(a|b|c))continue;
            p[i]=nx_tex_clip(p[i]+((a+3*b+8)>>4));
            if(i+1<t->mw)p[i+1]=nx_tex_clip(p[i+1]+((3*b+c+8)>>4));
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
static inline void nx_mist_uv(const struct nx_tex_work *t,const unsigned char *y,
        unsigned char *uv,unsigned w,unsigned h,unsigned stride,unsigned sub) {
    if(!uv)return;
    unsigned step=2u<<t->shift,half=step>>1,inc=128u>>t->shift;
    int fusion=t->mid[NX_MIST_CELLS-1];
    unsigned span=step>=64?16:step>=32?8:step>=16?4:2;
    unsigned cw=(t->cols+1)>>1,ch=(t->rows+1)>>1;
    for(unsigned row=0;row<h;row+=span) {
        unsigned endrow=row+span<h?row+span:h;
        unsigned cv=(row+endrow)*inc;
        unsigned cy=cv>128?(cv-128)>>8:0;
        int active=fusion&&(t->mid[NX_MIST_CORE_ROWS+cy]||
            (cy+1<t->rows&&t->mid[NX_MIST_CORE_ROWS+cy+1]));
        unsigned v=((row+endrow)>>1)*inc;
        v=v>128?v-128:0;
        unsigned dy=v&255;
        const unsigned char *a=nx_mist_cb(t)+(v>>8)*NX_TEX_W;
        const unsigned char *b=(v>>8)+1<ch?a+NX_TEX_W:a;
        int cb=0,cr=0;
        for(unsigned i=0,x=0;x<w;i++){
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
                            dst[z]=nx_tex_clip(dst[z]+u);dst[z+1]=nx_tex_clip(dst[z+1]+r);
                        }
                    }
                }
            }
            cb=nextb;cr=nextr;
        }
    }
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
