#ifndef NXUI_TEXTURE_H
#define NXUI_TEXTURE_H
#include "../../runtime/nx_texture_store.h"

enum { TEX_MIST, TEX_AMOUNT, TEX_GRAIN, TEX_SIZE, TEX_HALO, TEX_CLARITY, TEX_FIELDS };
static const char *const tex_labels[]={"柔光","柔光强度","胶片颗粒","颗粒大小","红晕","清晰度"};
static const unsigned char tex_max[]={2,10,3,2,3,10};
static const unsigned char tex_shift[]={0,2,6,8,10,12};
static const unsigned char tex_mask[]={3,15,3,3,3,15};
static inline int tex_value(unsigned fx,int field) {
    if (!fx) fx=5u<<12;
    /* Dormant sub-parameters stay hidden while their parent effect is off. */
    if (field==TEX_MIST && !(fx&60)) return 0;
    if (field==TEX_AMOUNT && !(fx&3)) return 0;
    if (field==TEX_SIZE && !((fx>>tex_shift[TEX_GRAIN])&tex_mask[TEX_GRAIN])) return 0;
    return (fx>>tex_shift[field])&tex_mask[field];
}
static inline void tex_set(unsigned *fx,int field,int value) {
    unsigned word=*fx?*fx:5u<<12;
    if(word==(1u<<tex_shift[TEX_SIZE]))word=0; /* decode clarity-only -5 sentinel */
    if(value<0)value=0;
    if(value>tex_max[field])value=tex_max[field];
    word=(word&~((unsigned)tex_mask[field]<<tex_shift[field]))|((unsigned)value<<tex_shift[field]);
    if(field==TEX_MIST && value && !tex_value(word,TEX_AMOUNT))word|=4u<<2;
    /* Zero amount bypasses mist. Keep the type during a drag through zero. */
    if(field==TEX_AMOUNT && value && !(word&3))word|=1u;
    /* Zero is reserved for bypass. A clarity-only -5 value encodes as the
     * dormant grain-size bit, which nx_tex_valid/active accept and
     * nx_tex_pixel ignores while grain is off. */
    if(!word)word=1u<<tex_shift[TEX_SIZE];
    *fx=word;
}
/* Relative diffusion grades. The stored ten-step gain remains unchanged. */
static inline const char *tex_mist_grade(int value) {
    return value==2?"1/8":value==4?"1/4":value==8?"1/2":"";
}
static inline void tex_format(char *buf,size_t size,int field,int value) {
    static const char *const mist[]={"关","黑柔","白柔"};
    static const char *const level[]={"关","弱","中","强"};
    static const char *const grain[]={"细","中","粗"};
    if (field==TEX_CLARITY) snprintf(buf,size,"%+d",value-5);
    else if (field==TEX_AMOUNT) snprintf(buf,size,"%s",value?tex_mist_grade(value):"关");
    else snprintf(buf,size,"%s",field==TEX_MIST?mist[value]:field==TEX_SIZE?grain[value]:level[value]);
}
static inline void tex_apply_rgb(uint32_t *pixels,unsigned stride,unsigned dw,unsigned dh,
                                 unsigned fx,unsigned seed,struct nx_tex_work *map,unsigned char *y) {
    if (!nx_tex_active(fx)) return;
    for (unsigned j=0;j<dh;++j) for (unsigned i=0;i<dw;++i) {
        unsigned p=pixels[j*stride+i];
        y[j*dw+i]=(77*((p>>16)&255)+150*((p>>8)&255)+29*(p&255)+128)>>8;
    }
    nx_tex_prepare(map,y,dw,dh,dw,fx);
    /* Scatter reads the original pixels, then updates the mist luma
     * map and stores the colour offsets nx_mist_color returns. */
    int mist=(fx&3)&&(fx&60);
    if(mist)nx_mist_scatter(map,fx,y,dw,dh,dw,NULL,2,pixels,stride);
    unsigned shift=8-map->shift;
    for (unsigned j=0;j<dh;++j) for (unsigned i=0;i<dw;++i) {
        uint32_t *p=&pixels[j*stride+i];
        int warm,base=y[j*dw+i];
        unsigned u=i<<shift,v=j<<shift;
        int delta=nx_tex_pixel(fx,map,u,v,i,j,seed,base,&warm)-base;
        int cb=0,cr=0;
        int core=mist?nx_mist_color(map,u,v,&cb,&cr):0;
        /* BT.601 inverse; the warm terms are its warm-specialised form. */
        unsigned r=nx_tex_clip((int)((*p>>16)&255)+delta+((359*warm)>>8)+((359*cr)>>8));
        unsigned g=nx_tex_clip((int)((*p>>8)&255)+delta-((139*warm)>>8)+((-88*cb-183*cr)>>8));
        unsigned b=nx_tex_clip((int)(*p&255)+delta-((227*warm)>>8)+((454*cb)>>8));
        if(core){
            unsigned neutral=(base+delta)*core+128;
            r=(r*(256-core)+neutral)>>8;
            g=(g*(256-core)+neutral)>>8;
            b=(b*(256-core)+neutral)>>8;
        }
        *p=0xff000000u|(r<<16)|(g<<8)|b;
    }
}
#endif
