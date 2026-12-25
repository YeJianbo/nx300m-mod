#ifndef NXUI_LIVE_FRAME_H
#define NXUI_LIVE_FRAME_H
#include "../../runtime/menu_live_frame_posix.h"
static struct nx_menu_frame *lut_live_frame;
static unsigned lut_live_sequence;
static int lut_live_valid;
static long long lut_live_due;
static unsigned char lut_live_rgb[NX_REF_W*NX_REF_H*3];
static struct nx_menu_frame lut_live_snapshot;
static int lut_live_open(void) {
    lut_live_frame=nx_menu_frame_map();
    if(!lut_live_frame)return 0;
    fprintf(stderr,"LUT_LIVE mailbox_ready bytes=%u\n",(unsigned)sizeof *lut_live_frame);
    return 1;
}
static unsigned char lut_live_clamp(int n) {return n<0?0:n>255?255:(unsigned char)n;}
static void lut_live_convert(const struct nx_menu_frame *frame) {
    unsigned ox=(NX_MENU_FRAME_W-frame->width)/2,oy=(NX_MENU_FRAME_H-frame->height)/2;
    /* Keep the previous nearest-neighbour sample of the centred image,
     * converting only the pixels the LUT panel actually displays. */
    unsigned left=(ox*NX_REF_W+NX_MENU_FRAME_W-1)/NX_MENU_FRAME_W;
    unsigned right=((ox+frame->width)*NX_REF_W+NX_MENU_FRAME_W-1)/NX_MENU_FRAME_W;
    unsigned top=(oy*NX_REF_H+NX_MENU_FRAME_H-1)/NX_MENU_FRAME_H;
    unsigned bottom=((oy+frame->height)*NX_REF_H+NX_MENU_FRAME_H-1)/NX_MENU_FRAME_H;
    if(left||top||right<NX_REF_W||bottom<NX_REF_H)memset(lut_live_rgb,0,sizeof lut_live_rgb);
    unsigned source_x[NX_REF_W];
    for(unsigned x=left;x<right;x++)source_x[x]=x*NX_MENU_FRAME_W/NX_REF_W-ox;
    /* Full-range BT.601 CbCr used for the viewing reference. */
    for(unsigned y=top;y<bottom;y++) {
        unsigned sy=y*NX_MENU_FRAME_H/NX_REF_H-oy;
        const unsigned char *luma=frame->y+sy*NX_MENU_FRAME_W;
        const unsigned char *chroma=frame->uv+(sy/2)*NX_MENU_FRAME_W;
        unsigned char *rgb=lut_live_rgb+(y*NX_REF_W+left)*3;
        for(unsigned x=left;x<right;x++,rgb+=3) {
            unsigned sx=source_x[x],uv=sx&~1U;
            int yy=luma[sx],cb=chroma[uv]-128,cr=chroma[uv+1]-128;
            rgb[0]=lut_live_clamp(yy+((359*cr)>>8));
            rgb[1]=lut_live_clamp(yy-((88*cb+183*cr)>>8));
            rgb[2]=lut_live_clamp(yy+((454*cb)>>8));
        }
    }
}
/* Bit 0 signals a source change, bit 1 a new thumbnail. */
static int lut_live_poll(long long tick,int active) {
    struct nx_menu_frame *p=lut_live_frame;
    if(!active&&!lut_live_due)return 0;
    unsigned me=(unsigned)getpid(),now=(unsigned)tick;
    if(!active) {
        if(p)__sync_bool_compare_and_swap(&p->owner,me,0);
        int changed=lut_live_valid;
        lut_live_valid=0;
        lut_live_sequence=0;lut_live_due=0;
        return changed;
    }
    if(tick<lut_live_due)return 0;
    lut_live_due=tick+NX_MENU_FRAME_INTERVAL;
    if(!p){if(!lut_live_open()){lut_live_due=tick+1000;return 0;}p=lut_live_frame;}
    unsigned owner=__atomic_load_n(&p->owner,__ATOMIC_ACQUIRE);
    if(owner!=me) {
        if((owner&&now-__atomic_load_n(&p->heartbeat,__ATOMIC_ACQUIRE)<=1000U)||
           !__sync_bool_compare_and_swap(&p->owner,owner,me)){
            int changed=lut_live_valid;
            lut_live_valid=0;lut_live_sequence=0;lut_live_due=tick+500;
            return changed;
        }
    }
    __atomic_store_n(&p->heartbeat,now,__ATOMIC_RELEASE);
    unsigned seq=__atomic_load_n(&p->sequence,__ATOMIC_ACQUIRE);
    int was_valid=lut_live_valid;
    if(!(seq&1)&&seq&&seq!=lut_live_sequence) {
        struct nx_menu_frame *f=&lut_live_snapshot;
        f->width=__atomic_load_n(&p->width,__ATOMIC_RELAXED);
        f->height=__atomic_load_n(&p->height,__ATOMIC_RELAXED);
        f->timestamp=__atomic_load_n(&p->timestamp,__ATOMIC_RELAXED);
        /* Bounded by the seqlock sequence+fence recheck below, so bulk copies
         * avoid 115k per-byte atomic loads per frame. */
        memcpy(f->y,(const void *)p->y,sizeof f->y);
        memcpy(f->uv,(const void *)p->uv,sizeof f->uv);
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        if(seq==__atomic_load_n(&p->sequence,__ATOMIC_ACQUIRE)&&f->width&&f->height&&
           f->width<=NX_MENU_FRAME_W&&f->height<=NX_MENU_FRAME_H&&!((f->width|f->height)&1)&&now-f->timestamp<=1000U) {
            lut_live_convert(f);
            lut_live_sequence=seq;lut_live_valid=1;
            return 2|(!was_valid);
        }
    }
    if(now-__atomic_load_n(&p->timestamp,__ATOMIC_ACQUIRE)>1000U){lut_live_valid=0;lut_live_due=tick+500;}
    return was_valid!=lut_live_valid;
}
static void lut_live_close(void) {
    lut_live_poll(now_ms(),0);
    if(lut_live_frame){munmap(lut_live_frame,sizeof *lut_live_frame);lut_live_frame=NULL;}
    /* Keep the file: the resident camera has its own mapping until shutdown. */
}
#endif
