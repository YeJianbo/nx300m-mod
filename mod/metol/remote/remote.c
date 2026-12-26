/* NX300M remote backend, AGPL-3.0.
 * Uses mewlips/nx-remote-controller-mod's model/status code and OSD wire format,
 * with Metol's web and NXConnect Android clients. The stock LCD video plane
 * and X11 supply screen pixels; XTest supplies the original application's input.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <arpa/inet.h>
#include "../../../runtime/perf_tuning.h"
#include <ctype.h>
#include <dirent.h>
#include <limits.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/inotify.h>
#include <sys/time.h>
#include <sys/resource.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <netinet/tcp.h>
#include <sys/wait.h>
#include <fcntl.h>
#include <errno.h>
#include <time.h>
#include <unistd.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include "xshm_capture.h"
#include "mongoose.h"
#include "nx_model.h"
#include "status.h"
#include "http_auth.h"
#include "media_replace.h"
#include "manual_lens_exif.h"

extern Bool XTestFakeKeyEvent(Display *, unsigned int, Bool, unsigned long);
extern Bool XTestFakeButtonEvent(Display *, unsigned int, Bool, unsigned long);
extern Bool XTestFakeMotionEvent(Display *, int, int, int, unsigned long);
static Display *display;
static struct nx_xshm_capture xshm_capture;
static int xshm_verified;
static int xshm_verify_attempts;
static const char *media_root;
static int media_paused;
static struct mg_serve_http_opts assets;
static volatile sig_atomic_t stopping;
static int trace_http;
static int media_transfers_active;
static unsigned int trace_http_events;
static volatile unsigned char *held_keys, *held_buttons;
static long long input_alive;
static void close_inherited_fds(void) {
    /* MFW launches from the stock app, whose device and pipe descriptors are
     * not all CLOEXEC. Release only our inherited copies before opening X11. */
    DIR *fds=opendir("/proc/self/fd");
    if (!fds) return;
    int scan_fd=dirfd(fds);
    struct dirent *entry;
    while ((entry=readdir(fds))) {
        char *end;long fd=strtol(entry->d_name,&end,10);
        if (*entry->d_name && !*end && fd>2 && fd<=INT_MAX && fd!=scan_fd) close((int)fd);
    }
    closedir(fds);
}
static long long now_ms(void) {
    struct timespec value;
    if (!clock_gettime(CLOCK_MONOTONIC,&value)&&value.tv_sec>=0&&value.tv_nsec>=0&&
        value.tv_nsec<1000000000L) return (long long)value.tv_sec*1000+value.tv_nsec/1000000;
    struct timeval tv;
    if (!gettimeofday(&tv,NULL)&&tv.tv_sec>=0) {
        static long long last;
        long long now=(long long)tv.tv_sec*1000+tv.tv_usec/1000;
        if(now<last)now=last;
        last=now;return now;
    }
    return 0;
}
static int publish_ready(void) {
    const char *path=getenv("NX_REMOTE_READY_FILE");
    if (!path || !*path) return 0;
    char temporary[PATH_MAX];
    if (*path!='/' || snprintf(temporary,sizeof temporary,"%s.XXXXXX",path)>=(int)sizeof temporary) {
        errno=EINVAL;return -1;
    }
    int fd=mkstemp(temporary);
    if (fd<0) return -1;
    const char ready[]="ready\n";
    size_t offset=0;
    while (offset<sizeof ready-1) {
        ssize_t count=write(fd,ready+offset,sizeof ready-1-offset);
        if (count<0 && errno==EINTR) continue;
        if (count<=0) {
            int error=count<0?errno:EIO;close(fd);unlink(temporary);errno=error;return -1;
        }
        offset+=(size_t)count;
    }
    if (close(fd)<0 || rename(temporary,path)<0) {
        int error=errno;unlink(temporary);errno=error;return -1;
    }
    return 0;
}
static void stop(int signal_number) { (void)signal_number; stopping = 1; }
static void reply(struct mg_connection *c, int code, const char *json) {
    mg_send_head(c, code, strlen(json), "Content-Type: application/json; charset=utf-8\r\nCache-Control: no-store");
    mg_send(c, json, strlen(json));
}
static void release_inputs_x11(void) {
    int dirty=0;
    for (int i=1; i<256; i++) if (held_keys[i]) { dirty=1;XTestFakeKeyEvent(display, i, False, 0); }
    for (int i=1; i<8; i++) if (held_buttons[i]) { dirty=1;XTestFakeButtonEvent(display, i, False, 0); }
    if (!dirty) return;
    /* A dead X connection or killed helper must leave the recovery ledger
     * intact until the server has acknowledged every release. */
    XSync(display,False);
    memset((void *)held_keys,0,256);memset((void *)held_buttons,0,8);
}
static void focus_input(void) {
    Window focus, root = DefaultRootWindow(display); int revert;
    XGetInputFocus(display, &focus, &revert);
    XWindowAttributes a;
    if (focus != None && focus != PointerRoot && focus != root && XGetWindowAttributes(display, focus, &a) && a.map_state == IsViewable) return;
    Window parent, returned_root, *children = NULL, chosen = None; unsigned int count;
    unsigned long area=0;
    if (XQueryTree(display, root, &returned_root, &parent, &children, &count)) {
        for (unsigned int i=0; i<count; i++) {
            if (XGetWindowAttributes(display, children[i], &a) && a.map_state == IsViewable && (unsigned long)a.width*a.height>area) {
                area=(unsigned long)a.width*a.height; chosen=children[i];
            }
        }
        if (children) XFree(children);
    }
    if (chosen) XSetInputFocus(display, chosen, RevertToPointerRoot, CurrentTime);
}
static void refresh_input_mapping(void) {
    XEvent event;
    while (XCheckTypedEvent(display,MappingNotify,&event)) XRefreshKeyboardMapping(&event.xmapping);
}
static int inject_x11(const char *query) {
    struct mg_str query_string=mg_mk_str(query);
    char value[80]; const char *actions[]={"key","keydown","keyup"};
    refresh_input_mapping();focus_input();
    for (int action=0; action<3; action++) {
        int length=mg_get_http_var(&query_string, actions[action], value, sizeof value);
        if (length<0) continue;
        if (!length) return 400;
        for (int i=0; i<length; i++) if (!isalnum((unsigned char)value[i]) && value[i]!='_') return 400;
        KeySym symbol=XStringToKeysym(value);
        if (symbol==NoSymbol) return 400;
        KeyCode key=XKeysymToKeycode(display,symbol);
        /* Match the standalone simulator's spare-key binding, only when the
         * laboratory launcher explicitly enables it. Camera mappings stay put. */
        char bind[8];const char *lab=getenv("NX_REMOTE_LAB_INPUT");
        if (!key && action==0 && lab && !strcmp(lab,"1") && !held_keys[255] &&
            mg_get_http_var(&query_string,"bind",bind,sizeof bind)==1 && bind[0]=='1') {
            key=255;XChangeKeyboardMapping(display,key,1,&symbol,1);XSync(display,False);refresh_input_mapping();
        }
        if (!key) return 400;
        if (action!=2) { held_keys[key]=1;XTestFakeKeyEvent(display,key,True,0); }
        if (action!=1) XTestFakeKeyEvent(display,key,False,0);
        input_alive=now_ms(); XSync(display,False);
        if (action!=1) held_keys[key]=0;
        fprintf(stderr,"[NX REMOTE] input action=%s key=%s code=%u\n",actions[action],value,key);
        return 200;
    }
    if (mg_get_http_var(&query_string,"click",value,sizeof value)>=0) {
        int x,y;char extra;
        if (sscanf(value,"%d-%d%c",&x,&y,&extra)!=2 || x<0 || x>=800 || y<0 || y>=480) return 400;
        int w=DisplayWidth(display,DefaultScreen(display)),hgt=DisplayHeight(display,DefaultScreen(display));
        XTestFakeMotionEvent(display,-1,w==480 && hgt==800?479-y:x,w==480 && hgt==800?x:y,0);
        /* One queued command keeps motion/down/up together. Preserve the
         * standalone viewer's press/release delays and recovery ledger. */
        held_buttons[1]=1;
        XTestFakeButtonEvent(display,1,True,15);XTestFakeButtonEvent(display,1,False,50);
        input_alive=now_ms();XSync(display,False);held_buttons[1]=0;
        return 200;
    }
    int released_button=0;
    if (mg_get_http_var(&query_string,"mousemove",value,sizeof value)>=0) {
        int x,y;char extra;
        if (sscanf(value,"%d-%d%c",&x,&y,&extra)!=2 || x<0 || x>=800 || y<0 || y>=480) return 400;
        int w=DisplayWidth(display,DefaultScreen(display)), hgt=DisplayHeight(display,DefaultScreen(display));
        if (w==480 && hgt==800) XTestFakeMotionEvent(display,-1,479-y,x,0);
        else XTestFakeMotionEvent(display,-1,x,y,0);
    } else {
        const char *buttons[]={"mousedown","mouseup"};
        int found=0;
        for (int action=0; action<2; action++) if (mg_get_http_var(&query_string,buttons[action],value,sizeof value)>=0) {
            int button;char extra;
            if (sscanf(value,"%d%c",&button,&extra)!=1 || button<1 || button>7) return 400;
            if (!action) held_buttons[button]=1;
            else released_button=button;
            XTestFakeButtonEvent(display,button,action==0,0);found=1;break;
        }
        if (!found) return 400;
    }
    input_alive=now_ms();XSync(display,False);
    if (released_button) held_buttons[released_button]=0;
    return 200;
}

#include "osd_blocks.h"
/* Wire geometry is shared with the compositor header so both sides always
 * describe the same grid. */
enum { WIDTH=OSD_WIDTH, HEIGHT=OSD_HEIGHT, BW=OSD_BW, BH=OSD_BH, BLOCKS=OSD_BLOCKS };
static long long frame_time;
static int frame_ready;
static int frame_overlay;
#include "screen.h"
#include "nv12_jpeg.h"
/* Compare the first shared read with the core path on the actual server. A
 * server that advertises MIT-SHM but returns a different image is disabled
 * for the rest of this worker, so later captures use XGetImage. */
static int same_image(const XImage *left,const XImage *right,int width,int height) {
    /* 逐行按 width*4 比较；先要求 32bpp 且行跨足够，否则 16bpp 图会越读。 */
    if (left->bits_per_pixel!=32 || right->bits_per_pixel!=32) return 0;
    if (left->bytes_per_line!=right->bytes_per_line) return 0;
    size_t row=(size_t)width*4;
    if ((size_t)left->bytes_per_line<row || (size_t)right->bytes_per_line<row) return 0;
    if (!left->data || !right->data) return 0;
    for (int y=0;y<height;y++)
        if (memcmp((const char *)left->data+(size_t)y*left->bytes_per_line,
                   (const char *)right->data+(size_t)y*right->bytes_per_line,
                   row)) return 0;
    return 1;
}
/* overlay=0: composite X11 over the stock video plane, alpha forced opaque.
 * overlay=1: return the premultiplied X11 layer alone so a client that already
 * has the video (e.g. /liveview.mjpg) can draw it once.
 *
 * The worker writes the completed frame straight into its shared mapping; the
 * parent only reads it after the result datagram, so there is no per-frame
 * worker->shared or shared->parent copy. */
static int capture(int overlay,struct block *frame,uint32_t *hashes) {
    int width=DisplayWidth(display,DefaultScreen(display)), height=DisplayHeight(display,DefaultScreen(display));
    if (!((width==480 && height==800) || (width==800 && height==480))) return 0;
    if (!overlay && !lcd_video_read(width,height)) return 0;
    opaque_windows(width,height);
    /* XShmGetImage avoids the per-frame core round trip; any unsupported or
     * failed attach/get falls straight back to the original XGetImage path. */
    XImage *image=nx_xshm_get_image(display,DefaultRootWindow(display),width,height,&xshm_capture);
    int shared_image=image!=NULL;
    if (!image)
        image=XGetImage(display,DefaultRootWindow(display),0,0,width,height,AllPlanes,ZPixmap);
    if (!image) return 0;
    if (shared_image && !xshm_verified) {
        XImage *check=XGetImage(display,DefaultRootWindow(display),0,0,width,height,AllPlanes,ZPixmap);
        if (!check) return 0;
        if (same_image(image,check,width,height)) {
            XDestroyImage(check);
            xshm_verified=1;
        } else {
            /* A changing screen can differ between the two reads. Use the
             * core image for this frame and retry; only a persistent mismatch
             * disables SHM for this worker. */
            shared_image=0;
            image=check;
            if (++xshm_verify_attempts>=3) {
                nx_xshm_release(&xshm_capture);
                xshm_capture.failed=1;
            }
        }
    }
    if (image->bits_per_pixel!=32 || image->byte_order!=LSBFirst || image->red_mask!=0xff0000 || image->green_mask!=0xff00 || image->blue_mask!=0xff) {
        if (shared_image) {
            nx_xshm_release(&xshm_capture);
            xshm_capture.failed=1;
            shared_image=0;
            image=XGetImage(display,DefaultRootWindow(display),0,0,width,height,AllPlanes,ZPixmap);
            if (!image) return 0;
        }
        if (image->bits_per_pixel!=32 || image->byte_order!=LSBFirst || image->red_mask!=0xff0000 || image->green_mask!=0xff00 || image->blue_mask!=0xff) {
            XDestroyImage(image);
            return 0;
        }
    }
    osd_compose_blocks((const unsigned char *)image->data,image->bytes_per_line,width,height,overlay,
                       screen_opaque,screen_video,frame,hashes);
    if (!shared_image) XDestroyImage(image);
    return 1;
}
static void osd_reply(struct mg_connection *c,const uint32_t previous[BLOCKS],
                      const struct block frame[BLOCKS],const uint32_t hashes[BLOCKS]) {
    int count=0;for (int i=0;i<BLOCKS;i++) if (previous[i]!=hashes[i]) count++;
    uint16_t header[4]={htons(WIDTH),htons(HEIGHT),htons(BW),htons(BH)};
    uint32_t end=0xffffffffU;
    mg_send_head(c,200,8+count*sizeof(struct block)+4,"Content-Type: text/plain; charset=x-user-defined\r\nCache-Control: no-store");
    mg_send(c,header,sizeof header);
    for (int i=0;i<BLOCKS;i++) if (previous[i]!=hashes[i]) mg_send(c,&frame[i],sizeof frame[i]);
    mg_send(c,&end,sizeof end);
}
#define MJPEG_BOUNDARY "nx300mframe"
#define MJPEG_SEND_LIMIT (512U*1024U)
struct mjpeg_stream {
    unsigned char *frame;
    size_t capacity;
    unsigned width,height;
    int downsample;
    int have_frame;
    /* frame_sec/nsec is the last frame this stream actually delivered. It is
     * committed only after the whole chunk is queued, so a failed send leaves
     * the stream looking at the previous frame and the next tick picks the new
     * one up again instead of short-circuiting on its own read stamp. */
    unsigned long long frame_sec;
    long frame_nsec;
    unsigned long long pending_sec;
    long pending_nsec;
    unsigned long frames;
    int reported;
};
/* One encoded frame is shared by every open stream. Each connection used to
 * re-encode the same NV12 frame, so N viewers cost N full soft-JPEG passes on
 * one ARMv7 core. The key is the source timestamp plus the encode parameters:
 * a cached JPEG is only reused when all of them still match, so a new frame
 * or a changed quality can never be served stale bytes.
 *
 * The cached bytes are not a private copy: they are the encoder's own output
 * buffer, which nv12_jpeg.h guarantees to hold the last encoded JPEG until the
 * next encode or free. `valid` is cleared before every encode, so a failed or
 * partial encode can never be served from the cache, and clearing it first is
 * also what makes the aliased pointer safe: whenever `valid` is set, the last
 * encode succeeded and its bytes are still in place. */
struct mjpeg_cache_entry {
    size_t size;
    unsigned long long sec;
    long nsec;
    unsigned width,height;
    int downsample;
    int quality;
    int valid;
};
static struct mjpeg_cache_entry mjpeg_cache;
static struct nv12_jpeg_encoder mjpeg_encoder;
static unsigned char *mjpeg_scratch;
static size_t mjpeg_scratch_cap;
static void mjpeg_cache_store(unsigned long long sec,long nsec,unsigned width,unsigned height,
                              int downsample,int quality,size_t size) {
    mjpeg_cache.size=size;
    mjpeg_cache.sec=sec;mjpeg_cache.nsec=nsec;
    mjpeg_cache.width=width;mjpeg_cache.height=height;
    mjpeg_cache.downsample=downsample;mjpeg_cache.quality=quality;
    mjpeg_cache.valid=1;
}
static int mjpeg_read_all(int fd,void *buffer,size_t bytes) {
    unsigned char *p=buffer;
    while (bytes) {
        ssize_t got=read(fd,p,bytes);
        if (got<0&&errno==EINTR) continue;
        if (got<=0) return 0;
        p+=got;bytes-=(size_t)got;
    }
    return 1;
}
/* 0 unavailable/no state, 1 new frame, 2 unchanged frame, 3 shared JPEG cache hit. */
static int mjpeg_portrait_panel(const struct lcd_video *v) {
    /* NX300M's physical LCD panel is portrait 480x800 (e.g. video 480x720 at y=80)
     * while the X11 capture() rotates 480x800 -> 800x480 landscape. Do not touch
     * Xlib Display* from the main HTTP process (X11 runs in x11_worker). */
    /* Rotating the UV plane writes pairs beginning at y; an odd offset would
     * shift those pairs by one byte in the destination NV12 chroma rows. */
    return !(v->y&1U) && v->width<=480 && v->height<=800 && v->height>v->width &&
           v->x+v->width<=480 && v->y+v->height<=800;
}
static int mjpeg_scratch_reserve(size_t required) {
    if (required<=mjpeg_scratch_cap) return 1;
    unsigned char *grown=realloc(mjpeg_scratch,required);
    if (!grown) return 0;
    mjpeg_scratch=grown;mjpeg_scratch_cap=required;
    return 1;
}
static int mjpeg_read_nv12(struct mjpeg_stream *stream,int quality) {
    struct lcd_state state;
    if (lcd_state_read(&state)!=1) {
        if (!stream->reported) fprintf(stderr,"NX_REMOTE_MJPEG state unavailable\n");
        return 0;
    }
    const struct lcd_window *window=&state.windows[0];
    if (!window->visible||!window->completed||window->video.format>1||window->video.bit) {
        if (!stream->reported) fprintf(stderr,"NX_REMOTE_MJPEG window unavailable visible=%u completed=%u format=%u bit=%u\n",
                                        window->visible,window->completed,window->video.format,window->video.bit);
        return 0;
    }
    const char *path="/var/run/nx300m-lcd-video-0.yuv";
    struct stat before;
    if (stat(path,&before)) {
        if (!stream->reported) fprintf(stderr,"NX_REMOTE_MJPEG frame stat errno=%d\n",errno);
        return 0;
    }
    unsigned long long sec=(unsigned long long)before.st_mtim.tv_sec;
    long nsec=before.st_mtim.tv_nsec;
    if (stream->have_frame&&sec==stream->frame_sec&&nsec==stream->frame_nsec) return 2;
    int rotate=mjpeg_portrait_panel(&window->video);
    unsigned target_w=rotate?800U:window->video.width;
    unsigned target_h=rotate?480U:window->video.height;
    if (mjpeg_cache.valid&&mjpeg_cache.sec==sec&&mjpeg_cache.nsec==nsec&&
        mjpeg_cache.width==target_w&&mjpeg_cache.height==target_h&&
        mjpeg_cache.downsample==stream->downsample&&mjpeg_cache.quality==quality) {
        stream->width=mjpeg_cache.width;stream->height=mjpeg_cache.height;
        /* A cache hit is still only "read but not delivered": the caller may
         * still fail to queue the chunk, and then this stamp must be retried. */
        stream->pending_sec=sec;stream->pending_nsec=nsec;
        return 3;
    }
    int fd=open(path,O_RDONLY|O_NOFOLLOW|O_CLOEXEC);
    if (fd<0) return 0;
    struct stat after;
    if (fstat(fd,&after)||!S_ISREG(after.st_mode)) {close(fd);return 0;}
    struct lcd_video info;
    if (mjpeg_read_all(fd,&info,sizeof info)!=1) {close(fd);return 0;}
    if (info.window!=0||info.format>1||info.bit||!info.width||!info.height||
        (info.width&1U)||(info.height&1U)||info.width>4096||info.height>4096||
        info.display_width!=info.width||info.display_height!=info.height||
        info.width!=window->video.width||info.height!=window->video.height) {
        if (!stream->reported) fprintf(stderr,"NX_REMOTE_MJPEG header window=%u format=%u bit=%u %ux%u state=%ux%u display=%ux%u\n",
            info.window,info.format,info.bit,info.width,info.height,
            window->video.width,window->video.height,info.display_width,info.display_height);
        close(fd);return 0;
    }
    rotate=mjpeg_portrait_panel(&info);
    unsigned out_w=rotate?800U:info.width;
    unsigned out_h=rotate?480U:info.height;
    size_t luma=(size_t)info.width*info.height;
    size_t chroma=(size_t)info.width*(info.format==0?info.height/2:info.height);
    size_t file_bytes=luma+chroma;
    size_t nv12_bytes=(size_t)out_w*out_h+((size_t)out_w*(out_h/2));
    if (after.st_size<(off_t)(sizeof info+file_bytes)) {close(fd);return 0;}
    if (nv12_bytes>stream->capacity) {
        unsigned char *grown=realloc(stream->frame,nv12_bytes);
        if (!grown) {close(fd);return 0;}
        stream->frame=grown;stream->capacity=nv12_bytes;
    }
    if (!rotate && info.format==0) {
        if (mjpeg_read_all(fd,stream->frame,file_bytes)!=1) {close(fd);return 0;}
    } else {
        if (!mjpeg_scratch_reserve(file_bytes)) {close(fd);return 0;}
        if (mjpeg_read_all(fd,mjpeg_scratch,file_bytes)!=1) {close(fd);return 0;}
        const unsigned char *scratch=mjpeg_scratch;
        if (!rotate) {
            /* 4:2:2 (NV16) -> 4:2:0 (NV12) by taking even chroma rows. */
            memcpy(stream->frame,scratch,luma);
            unsigned char *dst_uv=stream->frame+luma;
            const unsigned char *src_uv=scratch+luma;
            for (unsigned y=0;y<out_h/2;y++) {
                memcpy(dst_uv+(size_t)y*out_w,src_uv+(size_t)(y*2U)*info.width,out_w);
            }
        } else {
            /* Rotate portrait LCD frame (e.g. 480x720 @ y=80) to landscape 800x480
             * using the exact coordinate transform of capture() in X11 OSD. */
            size_t out_luma=(size_t)out_w*out_h;
            memset(stream->frame,0,out_luma);
            memset(stream->frame+out_luma,128,(size_t)out_w*(out_h/2));
            for (unsigned oy=0;oy<out_h;oy++) {
                unsigned sx=479U-oy;
                if (sx<info.x || sx>=info.x+info.width) continue;
                unsigned lx=sx-info.x;
                unsigned char *row=stream->frame+(size_t)oy*out_w;
                for (unsigned ox=info.y;ox<info.y+info.height && ox<out_w;ox++) {
                    unsigned ly=ox-info.y;
                    row[ox]=scratch[(size_t)ly*info.width+lx];
                }
            }
            const unsigned char *src_uv=scratch+luma;
            unsigned char *dst_uv=stream->frame+out_luma;
            for (unsigned oyh=0;oyh<out_h/2;oyh++) {
                unsigned sx=479U-(oyh*2U);
                if (sx<info.x || sx>=info.x+info.width) continue;
                unsigned lcx=(sx-info.x)&~1U;
                unsigned char *uv_row=dst_uv+(size_t)oyh*out_w;
                for (unsigned ox=info.y;ox+1<info.y+info.height && ox+1<out_w;ox+=2) {
                    unsigned ly=ox-info.y;
                    unsigned uvy=(info.format==0)?(ly/2U):ly;
                    const unsigned char *p=src_uv+(size_t)uvy*info.width+lcx;
                    uv_row[ox]=p[0];
                    uv_row[ox+1]=p[1];
                }
            }
        }
    }
    char extra;
    if (read(fd,&extra,1)!=0) {close(fd);return 0;}
    close(fd);
    stream->width=out_w;stream->height=out_h;
    /* Reading a frame does not deliver it. Until mjpeg_tick has queued the
     * whole chunk, frame_* stays on the last frame the peer actually got. */
    stream->pending_sec=(unsigned long long)after.st_mtim.tv_sec;
    stream->pending_nsec=after.st_mtim.tv_nsec;
    return 1;
}
static void mjpeg_tick(struct mg_connection *c) {
    struct mjpeg_stream *stream=c->user_data;
    if (!stream) return;
    if (c->send_mbuf.len>MJPEG_SEND_LIMIT) return;
    const char *quality_text=getenv("NX_REMOTE_MJPEG_QUALITY");
    int quality=quality_text&&*quality_text?atoi(quality_text):70;
    int read=mjpeg_read_nv12(stream,quality);
    if (read==2) return;
    if (read!=1&&read!=3) {
        if (!stream->reported) {
            fprintf(stderr,"NX_REMOTE_MJPEG source unavailable\n");
            stream->reported=1;
        }
        return;
    }
    const unsigned char *jpeg_src=mjpeg_encoder.output.data;
    size_t jpeg_size=mjpeg_cache.size;
    if (read==1) {
        const unsigned char *encoded=NULL;unsigned long encoded_size=0;
        /* The cache aliases the encoder buffer, so it stops being valid the
         * moment a new encode starts touching those bytes. */
        mjpeg_cache.valid=0;
        if (!nv12_jpeg_encoder_encode(&mjpeg_encoder,stream->frame,stream->width,stream->height,quality,
                                      stream->downsample,&encoded,&encoded_size)) {
            if (!stream->reported) {
                fprintf(stderr,"NX_REMOTE_MJPEG encode failed\n");
                stream->reported=1;
            }
            return;
        }
        jpeg_src=encoded;jpeg_size=(size_t)encoded_size;
        mjpeg_cache_store(stream->pending_sec,stream->pending_nsec,stream->width,stream->height,
                          stream->downsample,quality,(size_t)encoded_size);
    }
    char header[256];
    int header_size=snprintf(header,sizeof header,
        "--%s\r\nContent-Type: image/jpeg\r\nContent-Length: %lu\r\n\r\n",
        MJPEG_BOUNDARY,(unsigned long)jpeg_size);
    if (header_size<=0||header_size>=(int)sizeof header||jpeg_size>(size_t)-1-(size_t)header_size-2) return;
    /* One HTTP chunk carrying part header + JPEG + CRLF, wire bytes unchanged.
     * The framing goes straight into the send mbuf instead of through a staging
     * copy of the whole frame. Capacity for the entire chunk is reserved first:
     * mg_send grows send_mbuf on demand and silently drops the bytes when that
     * realloc fails, which would leave a chunk header announcing a payload the
     * peer never receives. After the reservation every append below is a plain
     * memcpy into existing capacity, so a short write cannot happen. */
    size_t payload=(size_t)header_size+jpeg_size+2;
    char chunk_size[32];
    int chunk_header=snprintf(chunk_size,sizeof chunk_size,"%lX\r\n",(unsigned long)payload);
    if (chunk_header<=0||(size_t)chunk_header>=sizeof chunk_size) return;
    size_t need=(size_t)chunk_header+payload+2;
    if (c->send_mbuf.size-c->send_mbuf.len<need) {
        mbuf_resize(&c->send_mbuf,c->send_mbuf.len+need);
        if (c->send_mbuf.size-c->send_mbuf.len<need) return;
    }
    mg_send(c,chunk_size,chunk_header);
    mg_send(c,header,header_size);
    mg_send(c,jpeg_src,(int)jpeg_size);
    mg_send(c,"\r\n",2);
    mg_send(c,"\r\n",2);
    /* The chunk is fully queued: only now may the delivered stamp advance.
     * Committing it earlier would make the next tick short-circuit on a frame
     * the peer never received. */
    stream->frame_sec=stream->pending_sec;stream->frame_nsec=stream->pending_nsec;
    stream->have_frame=1;stream->frames++;stream->reported=0;
}
static int mjpeg_active_count;
static void mjpeg_release(struct mg_connection *c) {
    struct mjpeg_stream *stream=c->user_data;
    if (!stream) return;
    if (mjpeg_active_count>0) mjpeg_active_count--;
    free(stream->frame);free(stream);c->user_data=NULL;
}
static int mjpeg_source_ready(const char **why) {
    struct lcd_state state;
    if (lcd_state_read(&state)!=1) { *why="lcd_state_unavailable"; return 0; }
    const struct lcd_window *w=&state.windows[0];
    if (!w->visible) { *why="lcd_window_hidden"; return 0; }
    if (!w->completed) { *why="lcd_frame_incomplete"; return 0; }
    if (w->video.format>1) { *why="lcd_format_unsupported"; return 0; }
    if (w->video.bit) { *why="lcd_bit_depth_unsupported"; return 0; }
    if (!w->video.width || !w->video.height) { *why="lcd_geometry_missing"; return 0; }
    return 1;
}
static void mjpeg_request(struct mg_connection *c,struct http_message *h) {
    if (mg_vcmp(&h->method,"GET")) {reply(c,405,"{\"error\":\"GET required\"}");return;}
    if (c->user_data) {reply(c,409,"{\"error\":\"stream already active\"}");return;}
    const char *why=NULL;
    if (!mjpeg_source_ready(&why)) {
        char body[192];
        snprintf(body,sizeof body,
            "{\"error\":\"lcd video source unavailable\",\"reason\":\"%s\",\"video_source\":\"%s\"}",
            why,lcd_video_source());
        reply(c,503,body);
        return;
    }
    struct mjpeg_stream *stream=calloc(1,sizeof *stream);
    if (!stream) {reply(c,503,"{\"error\":\"stream memory unavailable\"}");return;}
    char value[8];
    if (mg_get_http_var(&h->query_string,"downsample",value,sizeof value)>=0)
        stream->downsample=!strcmp(value,"1")||!strcasecmp(value,"true");
    c->user_data=stream;
    mjpeg_active_count++;
    c->flags&=~MG_F_USER_1; /* a streaming response must outlive the request */
    /* Every header line ends with CRLF except the last one: mg_send_response_line
     * appends that CRLF itself, and a trailing one here closes the header block
     * before mg_send_head writes Transfer-Encoding, which put that line and the
     * chunk framing into the body. */
    mg_send_head(c,200,-1,
        "Content-Type: multipart/x-mixed-replace; boundary=" MJPEG_BOUNDARY "\r\n"
        "Cache-Control: no-store\r\n"
        "X-Accel-Buffering: no");
    mg_set_timer(c,mg_time());
}
#include "x11_worker.h"

static void json_string(struct mg_connection *c,const char *value) {
    mg_printf_http_chunk(c,"\"");
    const unsigned char *p=(const unsigned char *)value,*run=p;
    for (;*p;p++) {
        if (*p!='"' && *p!='\\' && *p>=32) continue;
        if (p!=run) mg_send_http_chunk(c,(const char *)run,(size_t)(p-run));
        if (*p=='"' || *p=='\\') mg_printf_http_chunk(c,"\\%c",*p);
        else mg_printf_http_chunk(c,"\\u%04x",*p);
        run=p+1;
    }
    if (p!=run) mg_send_http_chunk(c,(const char *)run,(size_t)(p-run));
    mg_printf_http_chunk(c,"\"");
}
static int media_path_from_base(const char *base,const char *relative,char *result) {
    char candidate[PATH_MAX];
    if (*relative=='/' || strchr(relative,'\\')) return 0;
    int n=snprintf(candidate,sizeof candidate,"%s/%s",base,relative);
    if (n<0 || n>=(int)sizeof candidate || !realpath(candidate,result)) return 0;
    size_t size=strlen(base);
    return !strncmp(result,base,size) && (!result[size] || result[size]=='/');
}
static int media_path(const char *relative,char *result) {
    char base[PATH_MAX];
    return !media_paused && realpath(media_root,base) && media_path_from_base(base,relative,result);
}
static void dirlist(struct mg_connection *c,struct http_message *h) {
    char relative[1024]="",base[PATH_MAX],path[PATH_MAX];
    if (mg_get_http_var(&h->query_string,"p",relative,sizeof relative)<-1 || media_paused ||
        !realpath(media_root,base) || !media_path_from_base(base,relative,path)) { reply(c,404,"{\"ok\":false,\"err\":\"media directory unavailable\"}");return; }
    struct dirent **entries;int count=scandir(path,&entries,NULL,alphasort);
    if (count<0) { reply(c,404,"{\"ok\":false,\"err\":\"directory unavailable\"}");return; }
    /* Recovery only runs under the album edit lock, on a fixed directory fd
     * opened after taking the lock, and only for dedicated transaction
     * markers read from this listing. No card mutation happens before the
     * lock, and a concurrent upload/restore simply leaves recovery to its
     * own locked path. */
    int transaction_pending=0;
    for (int i=0;i<count;i++)
        if (nx_media_is_transaction_name(entries[i]->d_name)) { transaction_pending=1;break; }
    if (transaction_pending) {
        int lock=nx_media_edit_lock(media_root);
        if (lock>=0) {
            int dir_fd=open(path,O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC);
            int recovered=0;
            if (dir_fd>=0) {
                recovered=nx_media_recover_dir_transactions(dir_fd);
                close(dir_fd);
            }
            close(lock);
            if (recovered>0) {
                for (int i=0;i<count;i++) free(entries[i]);
                free(entries);
                count=scandir(path,&entries,NULL,alphasort);
                if (count<0) { reply(c,404,"{\"ok\":false,\"err\":\"directory unavailable\"}");return; }
            }
        }
    }
    struct directory_item { int kind;off_t size;long long mtime_ms; };
    struct directory_item *items=calloc(count?count:1,sizeof *items);
    if (!items) {
        for (int i=0;i<count;i++) free(entries[i]);
        free(entries);reply(c,503,"{\"ok\":false,\"err\":\"directory memory unavailable\"}");return;
    }
    /* Resolve and stat each visible entry once. All three JSON sections use
     * this snapshot, preserving alphabetical order and symlink containment.
     * Ordinary files and subdirectories only need metadata: one lstat on the
     * already-verified parent path, no per-entry realpath() (a large
     * directory previously paid one full path resolution per entry). Only
     * symlinks keep the full containment check, because their target can
     * resolve anywhere, including outside the media root. */
    for (int i=0;i<count;i++) {
        if (entries[i]->d_name[0]=='.') continue;
        char joined[PATH_MAX],full[PATH_MAX];struct stat st;
        int n=snprintf(joined,sizeof joined,"%s%s%s",relative,*relative?"/":"",entries[i]->d_name);
        if (n<0 || n>=(int)sizeof joined) continue;
        if (snprintf(full,sizeof full,"%s/%s",path,entries[i]->d_name)>=(int)sizeof full) continue;
        if (!lstat(full,&st) && !S_ISLNK(st.st_mode)) {
            if (!strchr(entries[i]->d_name,'\\')) {
                items[i].kind=S_ISDIR(st.st_mode)?1:S_ISREG(st.st_mode)?2:0;
                items[i].size=st.st_size;
                items[i].mtime_ms=(long long)st.st_mtim.tv_sec*1000+st.st_mtim.tv_nsec/1000000;
                continue;
            }
        }
        char child[PATH_MAX];
        if (media_path_from_base(base,joined,child) && !stat(child,&st)) {
            items[i].kind=S_ISDIR(st.st_mode)?1:S_ISREG(st.st_mode)?2:0;
            items[i].size=st.st_size;
            items[i].mtime_ms=(long long)st.st_mtim.tv_sec*1000+st.st_mtim.tv_nsec/1000000;
        }
    }
    mg_printf(c,"HTTP/1.1 200 OK\r\nContent-Type: application/json; charset=utf-8\r\nTransfer-Encoding: chunked\r\nCache-Control: no-store\r\n\r\n");
    mg_printf_http_chunk(c,"{\"ok\":true,\"path\":");json_string(c,relative);
    for (int isdir=1;isdir>=0;isdir--) {
        mg_printf_http_chunk(c,isdir?",\"dirs\":[":",\"files\":[");int comma=0;
        for (int i=0;i<count;i++) {
            if (items[i].kind!=(isdir?1:2)) continue;
            if (comma++) mg_printf_http_chunk(c,",");
            json_string(c,entries[i]->d_name);
        }
        mg_printf_http_chunk(c,"]");
    }
    mg_printf_http_chunk(c,",\"sizes\":{");int comma=0;
    for (int i=0;i<count;i++) {
        if (items[i].kind!=2) continue;
        if (comma++) mg_printf_http_chunk(c,",");
        json_string(c,entries[i]->d_name);mg_printf_http_chunk(c,":%lld",(long long)items[i].size);
    }
    mg_printf_http_chunk(c,"},\"mtimes\":{");comma=0;
    for (int i=0;i<count;i++) {
        if (items[i].kind!=2) continue;
        if (comma++) mg_printf_http_chunk(c,",");
        json_string(c,entries[i]->d_name);mg_printf_http_chunk(c,":%lld",items[i].mtime_ms);
    }
    mg_printf_http_chunk(c,"}");
    for (int i=0;i<count;i++) free(entries[i]);
    free(entries);free(items);
    mg_printf_http_chunk(c,"}");mg_send_http_chunk(c,"",0);
}
/* FNV-1a over fixed-width fields: a short fingerprint for change detection,
 * never the raw device/inode numbers themselves. */
static unsigned long long nx_media_fp_mix(unsigned long long h,const void *data,size_t len) {
    const unsigned char *p=(const unsigned char *)data;
    for (size_t i=0;i<len;i++) { h^=p[i];h*=1099511628211ULL; }
    return h;
}
static unsigned long long nx_media_fp_u64(unsigned long long h,unsigned long long v) {
    unsigned char bytes[8];
    for (int i=0;i<8;i++) bytes[i]=(unsigned char)(v>>(i*8));
    return nx_media_fp_mix(h,bytes,sizeof bytes);
}
/* --- media change watch: inotify on DCIM folders -------------------------
 * The stock camera closes each finished file (IN_CLOSE_WRITE observed on
 * device), so closed records are the "write complete" signal; folder event
 * counters keep the revision moving even when a same-second burst leaves
 * folder mtime/size unchanged. Watches are added lazily and scanned at
 * 1 Hz; event draining is one nonblocking read per main-loop pass. */
#define NX_MEDIA_MAX_WATCH_FOLDERS 64
#define NX_MEDIA_CLOSED_RING 256
#define NX_MEDIA_CLOSED_PER_FOLDER 16
static struct { int wd; char name[256]; unsigned long long events; } media_watch_folders[NX_MEDIA_MAX_WATCH_FOLDERS];
static int media_watch_folder_count;
static int media_watch_fd=-1;
static long long media_watch_next_scan;
static unsigned long long media_watch_overflow_count;
static long long media_watch_lease_until;
static int media_watch_mount_id;
static char media_watch_base[PATH_MAX];
struct nx_media_closed { char folder[256]; char name[256]; long long size; long long mtime_ms; long long closed_ms; };
static struct nx_media_closed media_closed_ring[NX_MEDIA_CLOSED_RING];
static unsigned int media_closed_next;
static unsigned long long media_closed_total;
static unsigned long long media_session_salt;
static int media_session_salt_ready;
static unsigned long long nx_media_session_salt(void) {
    if (media_session_salt_ready) return media_session_salt;
    unsigned long long v=0;
    int fd=open("/dev/urandom",O_RDONLY|O_CLOEXEC|O_NONBLOCK);
    if (fd>=0) {
        unsigned char bytes[8];size_t got=0;
        while (got<sizeof bytes) { ssize_t n=read(fd,bytes+got,sizeof bytes-got);if (n<=0) break;got+=(size_t)n; }
        close(fd);
        if (got==sizeof bytes) memcpy(&v,bytes,sizeof v);
    }
    if (!v) v=(unsigned long long)now_ms()^((unsigned long long)getpid()<<32)^0x9e3779b97f4a7c15ULL;
    v^=v>>33;v*=0xff51afd7ed558ccdULL;v^=v>>33;
    media_session_salt=v;media_session_salt_ready=1;return v;
}
/* Card/session token: per-service-process salt crossed with the kernel
 * mount generation, read live from /proc/self/mountinfo at request time
 * (never the USB worker's lagged sample) and minted only when the mount
 * generation is stable across the whole media-changes scan.
 * st_dev/st_ino of FAT/exFAT roots are reused by a different card in the
 * same slot, so they never identify a card here. The mount generation is
 * a per-mount-session value, not a persistent card serial. When it is
 * unknown or moved during the scan the token is withheld (card:null)
 * and clients must rebuild their baseline conservatively. Nothing raw
 * (no serial, no mount id, no device) leaves this process. */
static int nx_media_card_token_for_mount(int mount_id,char *out,size_t capacity);
static int nx_media_watch_find(int wd) {
    for (int i=0;i<media_watch_folder_count;i++) if (media_watch_folders[i].wd==wd) return i;
    return -1;
}
static void nx_media_watch_add(const char *base,const char *name) {
    if (media_watch_fd<0) return;
    for (int i=0;i<media_watch_folder_count;i++)
        if (!strcmp(media_watch_folders[i].name,name)) return;
    if (media_watch_folder_count>=NX_MEDIA_MAX_WATCH_FOLDERS) return;
    char full[PATH_MAX];
    int n=name[0]?snprintf(full,sizeof full,"%s/%s",base,name):snprintf(full,sizeof full,"%s",base);
    if (n<0 || n>=(int)sizeof full) return;
    uint32_t mask=IN_CLOSE_WRITE|IN_CREATE|IN_MOVED_TO|IN_MODIFY|IN_DELETE|IN_MOVED_FROM|IN_MOVE_SELF|IN_ONLYDIR;
    int wd=inotify_add_watch(media_watch_fd,full,mask);
    if (wd<0) return;
    media_watch_folders[media_watch_folder_count].wd=wd;
    snprintf(media_watch_folders[media_watch_folder_count].name,sizeof media_watch_folders[0].name,"%s",name);
    media_watch_folders[media_watch_folder_count].events=0;
    media_watch_folder_count++;
}
static void nx_media_watch_scan(const char *base) {
    nx_media_watch_add(base,"");
    struct dirent **entries;int count=scandir(base,&entries,NULL,alphasort);
    if (count<0) return;
    for (int i=0;i<count;i++) {
        if (entries[i]->d_name[0]!='.' && !strchr(entries[i]->d_name,'\\')) {
            char full[PATH_MAX];struct stat st;
            if (snprintf(full,sizeof full,"%s/%s",base,entries[i]->d_name)<(int)sizeof full &&
                !lstat(full,&st) && S_ISDIR(st.st_mode))
                nx_media_watch_add(base,entries[i]->d_name);
        }
        free(entries[i]);
    }
    free(entries);
}
static void nx_media_watch_record_closed(const char *base,const char *folder,const char *name) {
    char full[PATH_MAX];struct stat st;
    int n=folder[0]?snprintf(full,sizeof full,"%s/%s/%s",base,folder,name):snprintf(full,sizeof full,"%s/%s",base,name);
    if (n<0 || n>=(int)sizeof full || stat(full,&st) || !S_ISREG(st.st_mode)) return;
    struct nx_media_closed *slot=&media_closed_ring[media_closed_next];
    snprintf(slot->folder,sizeof slot->folder,"%s",folder);
    snprintf(slot->name,sizeof slot->name,"%s",name);
    slot->size=(long long)st.st_size;
    slot->mtime_ms=(long long)st.st_mtim.tv_sec*1000+st.st_mtim.tv_nsec/1000000;
    slot->closed_ms=now_ms();
    media_closed_next=(media_closed_next+1)%NX_MEDIA_CLOSED_RING;
    media_closed_total++;
}
static int nx_media_current_mount_id(void);
static void nx_media_watch_check_mount(void);
static void nx_media_watch_clear(void) {
    if (media_watch_fd>=0) close(media_watch_fd);
    media_watch_fd=-1;
    media_watch_folder_count=0;
    media_watch_next_scan=0;
    media_watch_base[0]=0;
    media_closed_next=0;
    media_closed_total=0;
}
static void nx_media_watch_poll(void) {
    long long now=now_ms();
    if (media_paused) {
        if (media_watch_fd>=0 || media_closed_total) nx_media_watch_clear();
        media_watch_mount_id=0;
        return;
    }
    /* Demand-driven: watches live only while media-changes clients keep
     * renewing the lease. Idle expiry releases the card entirely. */
    if (now>media_watch_lease_until) {
        if (media_watch_fd>=0 || media_closed_total) nx_media_watch_clear();
        return;
    }
    if (now>=media_watch_next_scan || !media_watch_base[0]) {
        /* Mount-generation check at scan cadence (and per media-changes
         * request), never per main-loop frame. */
        nx_media_watch_check_mount();
        if (media_watch_fd<0) {
            media_watch_fd=inotify_init1(IN_NONBLOCK|IN_CLOEXEC);
            if (media_watch_fd<0) return;
        }
        if (!realpath(media_root,media_watch_base)) { media_watch_next_scan=now+1000;return; }
        nx_media_watch_scan(media_watch_base);
        media_watch_next_scan=now+15000;
    }
    if (media_watch_fd<0) return;
    char buffer[8192];
    for (;;) {
        ssize_t got=read(media_watch_fd,buffer,sizeof buffer);
        if (got<=0) break;
        for (size_t off=0;off+(size_t)sizeof(struct inotify_event)<=(size_t)got;) {
            struct inotify_event *e=(struct inotify_event *)(buffer+off);
            off+=sizeof(struct inotify_event)+e->len;
            if (e->mask&IN_Q_OVERFLOW) { media_watch_overflow_count++;continue; }
            int idx=nx_media_watch_find(e->wd);
            if (idx<0) continue;
            if (e->mask&IN_IGNORED) {
                for (int i=idx+1;i<media_watch_folder_count;i++) media_watch_folders[i-1]=media_watch_folders[i];
                if (media_watch_folder_count>0) media_watch_folder_count--;
                continue;
            }
            if (e->mask&(IN_CREATE|IN_MODIFY|IN_CLOSE_WRITE|IN_MOVED_TO|IN_DELETE|IN_MOVED_FROM))
                media_watch_folders[idx].events++;
            if ((e->mask&IN_ISDIR) && (e->mask&(IN_CREATE|IN_MOVED_TO)) && !media_watch_folders[idx].name[0] && e->len)
                nx_media_watch_add(media_watch_base,e->name);
            else if (!(e->mask&IN_ISDIR) && e->len && (e->mask&IN_CLOSE_WRITE))
                nx_media_watch_record_closed(media_watch_base,media_watch_folders[idx].name,e->name);
        }
    }
}
static unsigned long long nx_media_watch_events(const char *name) {
    for (int i=0;i<media_watch_folder_count;i++)
        if (!strcmp(media_watch_folders[i].name,name)) return media_watch_folders[i].events;
    return 0;
}
/* Cheap read-only change probe for auto-transfer polling: stat the media
 * root and each top-level folder only (no per-file scan). A folder's rev
 * mixes its directory stat with the inotify event counter and the closed
 * records below, so clients re-list only folders whose rev moved and can
 * treat a listed file whose size+mtime matches a closed record as fully
 * written. Against any missed event, clients re-list on a low-frequency
 * guarantee as well. */
static void media_changes(struct mg_connection *c,struct http_message *h) {
    if (mg_vcmp(&h->method,"GET")) { reply(c,405,"{\"ok\":false,\"err\":\"GET required\"}");return; }
    char base[PATH_MAX];
    if (media_paused || !realpath(media_root,base)) { reply(c,503,"{\"ok\":false,\"err\":\"media directory unavailable\",\"code\":\"media_paused\"}");return; }
    media_watch_lease_until=now_ms()+15000;
    /* Bind the whole answer to one mount generation. Read it before any
     * watch work, then let check_mount drop the previous mount's watches
     * and closed records before poll drains/re-arms on the live card, so
     * no event from the old card can be recorded under the new one.
     * Snapshot every folder revision, then re-read: the worker sample can
     * be a second stale, so a card swapped just before the request would
     * otherwise be answered with the previous mount's token. Any move
     * between the reads -- including one side becoming unknown -- is a
     * retryable 503 with no snapshot at all, never a list paired with a
     * null/old identity: clients treat a successful null-card snapshot as
     * a fresh baseline and could claim unidentified tasks against it.
     * A 503 (not 404) also matters because clients permanently cache 404
     * from this probe as "unsupported" for the whole connection, while a
     * scan failing mid-swap is transient. Only when both reads are
     * unknown -- the historical platform shape -- keep answering
     * card:null. The next request on a stable mount mints that mount
     * session's token at once. */
    int mount_before=nx_media_current_mount_id();
    nx_media_watch_check_mount();
    nx_media_watch_poll();
    struct dirent **entries;int count=scandir(base,&entries,NULL,alphasort);
    if (count<0) { nx_media_watch_check_mount();reply(c,503,"{\"ok\":false,\"err\":\"media directory unavailable\",\"code\":\"media_scan_failed\"}");return; }
    struct nx_media_folder_snapshot { unsigned long long rev; long long mtime_ms; int valid; };
    struct nx_media_folder_snapshot *folders=calloc(count?count:1,sizeof *folders);
    if (!folders) {
        for (int i=0;i<count;i++) free(entries[i]);
        free(entries);reply(c,503,"{\"ok\":false,\"err\":\"media directory unavailable\"}");return;
    }
    for (int i=0;i<count;i++) {
        if (entries[i]->d_name[0]=='.' || strchr(entries[i]->d_name,'\\')) continue;
        char full[PATH_MAX];struct stat st;
        if (snprintf(full,sizeof full,"%s/%s",base,entries[i]->d_name)>=(int)sizeof full) continue;
        if (lstat(full,&st) || !S_ISDIR(st.st_mode)) continue;
        unsigned long long rev=1469598103934665603ULL;
        rev=nx_media_fp_mix(rev,"nx-media-folder-v1",17);
        rev=nx_media_fp_mix(rev,entries[i]->d_name,strlen(entries[i]->d_name));
        rev=nx_media_fp_u64(rev,(unsigned long long)st.st_dev);
        rev=nx_media_fp_u64(rev,(unsigned long long)st.st_ino);
        rev=nx_media_fp_u64(rev,(unsigned long long)st.st_mtim.tv_sec);
        rev=nx_media_fp_u64(rev,(unsigned long long)st.st_mtim.tv_nsec);
        rev=nx_media_fp_u64(rev,(unsigned long long)st.st_size);
        rev=nx_media_fp_u64(rev,nx_media_watch_events(entries[i]->d_name));
        folders[i].rev=rev;
        folders[i].mtime_ms=(long long)st.st_mtim.tv_sec*1000+st.st_mtim.tv_nsec/1000000;
        folders[i].valid=1;
    }
    int mount_after=nx_media_current_mount_id();
    if (mount_before!=mount_after) {
        for (int i=0;i<count;i++) free(entries[i]);
        free(entries);free(folders);
        nx_media_watch_check_mount();
        reply(c,503,"{\"ok\":false,\"err\":\"media mount changed during scan\",\"code\":\"media_mount_changed\"}");return;
    }
    char card[24];int card_known=mount_before>0 &&
        nx_media_card_token_for_mount(mount_before,card,sizeof card);
    mg_printf(c,"HTTP/1.1 200 OK\r\nContent-Type: application/json; charset=utf-8\r\nTransfer-Encoding: chunked\r\nCache-Control: no-store\r\n\r\n");
    mg_printf_http_chunk(c,"{\"ok\":true,\"card\":");
    if (card_known) { mg_printf_http_chunk(c,"\"%s\"",card); } else { mg_printf_http_chunk(c,"null"); }
    mg_printf_http_chunk(c,",\"watch_overflow\":%llu,\"folders\":[",media_watch_overflow_count);
    int comma=0;
    for (int i=0;i<count;i++) {
        if (!folders[i].valid) continue;
        unsigned long long rev=folders[i].rev;
        long long mtime_ms=folders[i].mtime_ms;
        if (comma++) mg_printf_http_chunk(c,",");
        mg_printf_http_chunk(c,"{\"name\":");json_string(c,entries[i]->d_name);
        mg_printf_http_chunk(c,",\"rev\":\"%016llx\",\"mtime_ms\":%lld,\"closed\":[",rev,mtime_ms);
        int ccomma=0,shown=0;
        unsigned long long total=media_closed_total<NX_MEDIA_CLOSED_RING?media_closed_total:NX_MEDIA_CLOSED_RING;
        for (unsigned long long k=0;k<total && shown<NX_MEDIA_CLOSED_PER_FOLDER;k++) {
            unsigned int slot=(media_closed_next+NX_MEDIA_CLOSED_RING-1-(unsigned int)k)%NX_MEDIA_CLOSED_RING;
            struct nx_media_closed *rec=&media_closed_ring[slot];
            if (strcmp(rec->folder,entries[i]->d_name)) continue;
            if (ccomma++) mg_printf_http_chunk(c,",");
            mg_printf_http_chunk(c,"{\"name\":");json_string(c,rec->name);
            mg_printf_http_chunk(c,",\"size\":%lld,\"mtime_ms\":%lld}",rec->size,rec->mtime_ms);
            shown++;
        }
        mg_printf_http_chunk(c,"]}");
    }
    mg_printf_http_chunk(c,"]}");
    for (int i=0;i<count;i++) free(entries[i]);
    free(entries);free(folders);mg_send_http_chunk(c,"",0);
}
/* --- Wi-Fi transfer power lease (I01) -----------------------------------
 * Original downloads (DCIM files and the gallery original) stream through
 * serve_media_path with MG_F_USER_5; media_transfers_active counts them.
 * While at least one such transfer is making send progress, this process
 * holds one interval_power lease through mfw-interval-power.sh (see
 * mod/metol/interval_integration.md): acquire on the first transfer,
 * renew every 15 s on long transfers under a 60 s TTL, release after the
 * last transfer ended. The holder is unique to this backend process
 * (remote-<pid>-<proc-start>), and the lease file itself also carries
 * pid+start, so the script fences owner death and pid reuse. The script
 * alone writes pt requests - this process never writes pt or vconf. A
 * killed backend cannot run cleanup, but its lease stops validating the
 * moment the owner pid/start dies, so the script keeper reaps it and the
 * blob's 45 s watchdog restores stock timers regardless.
 * Script calls run in a short-lived child spawned from the poll loop and
 * reaped with WNOHANG (all inherited fds closed, PDEATHSIG set), so the
 * script's multi-second arm/keeper waits never stall the HTTP loop.
 * Only the latest desired state is acted on: a release that has not
 * spawned yet is dropped when a transfer resumes inside the 1 s release
 * debounce, and a release already running is followed by a fresh acquire
 * if transfers resumed meanwhile, so a stale release never swallows a
 * newer acquire. A transfer with no send progress for 30 s (stalled
 * client holding the connection open) drops the lease; resumed progress
 * re-acquires. Idle polling alone (media-changes, health, previews)
 * never sets MG_F_USER_5 and never holds the lease. When the lease
 * script is absent (older package) downloads proceed unprotected, the
 * log says so once, and nothing here claims protection it does not hold.
 * Script location mirrors nxui: $NX300M_MFW_RAM_BASE/runtime when the
 * RAM base is set, else $NX300M_MOD_ROOT, else $NX_MOD_ROOT, else the
 * card default /mnt/mmc/nx300m-mod. */
#include <sys/prctl.h>
#include "../mod_paths.h"
#define NX_MEDIA_POWER_TTL_STRING "60" /* lease TTL passed to the script; renewed while transfers progress */
#define NX_MEDIA_POWER_RENEW_MS 15000LL
#define NX_MEDIA_POWER_STALL_MS 30000LL
#define NX_MEDIA_POWER_RELEASE_DEBOUNCE_MS 1000LL
#define NX_MEDIA_POWER_RETRY_MS 5000LL
#define NX_MEDIA_POWER_CHILD_TIMEOUT_MS 20000LL
static struct {
    char script[PATH_MAX],service[PATH_MAX],holder[64],child_op[8];
    pid_t child;
    int child_is_release,child_kill_sent,held,release_unconfirmed,release_failures;
    int unavailable_logged;
    long long child_since_ms,last_progress_ms,idle_since_ms,next_attempt_ms,last_acquired_ms;
} media_power;
static int media_power_self_start(char *out,size_t size) {
    char buf[1024];
    int fd=open("/proc/self/stat",O_RDONLY|O_CLOEXEC|O_NOFOLLOW);
    if (fd<0) return 0;
    ssize_t got=read(fd,buf,sizeof buf-1);
    close(fd);
    if (got<=0) return 0;
    buf[got]=0;
    char *point=strrchr(buf,')');
    if (!point || point[1]!=' ' || !point[2]) return 0;
    char *field=point+2; /* field 3 (state) */
    for (int number=3;number<22;number++) {
        char *space=strchr(field,' ');
        if (!space) return 0;
        field=space+1;
    }
    char *space=strchr(field,' ');
    size_t length=space?(size_t)(space-field):strlen(field);
    if (!length || length>=size) return 0;
    memcpy(out,field,length);out[length]=0;
    return 1;
}
static void media_power_holder_init(void) {
    if (media_power.holder[0]) return;
    char start[32];
    if (media_power_self_start(start,sizeof start) &&
        snprintf(media_power.holder,sizeof media_power.holder,"remote-%ld-%s",
                 (long)getpid(),start)<(int)sizeof media_power.holder) return;
    snprintf(media_power.holder,sizeof media_power.holder,"remote-%ld",(long)getpid());
}
static int media_power_resolve(void) {
    const char *base=getenv("NX300M_MFW_RAM_BASE");
    char runtime[PATH_MAX];
    const char *service;
    if (base && *base) {
        if (!nx_mod_root_valid(base)) return 0;
        if (snprintf(runtime,sizeof runtime,"%s/runtime",base)>=(int)sizeof runtime) return 0;
        service=runtime;
    } else {
        service=getenv("NX300M_MOD_ROOT");
        if (!service || !*service) service=getenv("NX_MOD_ROOT");
        if (!service || !*service) service="/mnt/mmc/nx300m-mod";
        if (!nx_mod_root_valid(service)) return 0;
    }
    if (snprintf(media_power.service,sizeof media_power.service,"%s",service)>=(int)sizeof media_power.service) return 0;
    if (snprintf(media_power.script,sizeof media_power.script,"%s/mfw-interval-power.sh",service)>=(int)sizeof media_power.script) return 0;
    struct stat info;
    if (lstat(media_power.script,&info) || !S_ISREG(info.st_mode) || access(media_power.script,R_OK)) return 0;
    return 1;
}
static int media_power_spawn(const char *op) {
    if (media_power.child) return 0;
    media_power_holder_init();
    long long now=now_ms();
    if (!media_power_resolve()) {
        if (!media_power.unavailable_logged) {
            fprintf(stderr,"NX_REMOTE_POWER unavailable lease script missing service=%s; downloads continue without sleep protection\n",
                    media_power.service[0]?media_power.service:"(invalid)");
            media_power.unavailable_logged=1;
        }
        media_power.next_attempt_ms=now+NX_MEDIA_POWER_RETRY_MS;
        return 0;
    }
    media_power.unavailable_logged=0;
    char pid_text[24];
    snprintf(pid_text,sizeof pid_text,"%ld",(long)getpid());
    pid_t parent=getpid(),pid=fork();
    if (pid<0) {
        fprintf(stderr,"NX_REMOTE_POWER %s fork failed errno=%d holder=%s\n",op,errno,media_power.holder);
        media_power.next_attempt_ms=now+NX_MEDIA_POWER_RETRY_MS;
        return 0;
    }
    if (!pid) {
        signal(SIGINT,SIG_DFL);signal(SIGTERM,SIG_DFL);signal(SIGCHLD,SIG_DFL);
        if (prctl(PR_SET_PDEATHSIG,SIGKILL) || getppid()!=parent) _exit(125);
        int devnull=open("/dev/null",O_RDWR);
        if (devnull<0) _exit(120);
        if (dup2(devnull,0)<0 || dup2(devnull,1)<0 || dup2(devnull,2)<0) _exit(120);
        if (devnull>2) close(devnull);
        close_inherited_fds();
        if (chdir("/")) _exit(120);
        if (media_power.service[0] && setenv("NX300M_MOD_ROOT",media_power.service,1)) _exit(120);
        if (!strcmp(op,"release"))
            execl("/bin/sh","sh",media_power.script,"release",media_power.holder,(char *)0);
        else
            execl("/bin/sh","sh",media_power.script,op,media_power.holder,
                  NX_MEDIA_POWER_TTL_STRING,pid_text,(char *)0);
        _exit(127);
    }
    media_power.child=pid;
    media_power.child_is_release=!strcmp(op,"release");
    media_power.child_kill_sent=0;
    media_power.child_since_ms=now;
    snprintf(media_power.child_op,sizeof media_power.child_op,"%s",op);
    fprintf(stderr,"NX_REMOTE_POWER %s spawned pid=%ld holder=%s\n",op,(long)pid,media_power.holder);
    return 1;
}
static void media_power_reap(long long now) {
    if (!media_power.child) return;
    int status;
    pid_t done=waitpid(media_power.child,&status,WNOHANG);
    if (done==0) {
        if (!media_power.child_kill_sent && now-media_power.child_since_ms>NX_MEDIA_POWER_CHILD_TIMEOUT_MS) {
            fprintf(stderr,"NX_REMOTE_POWER %s timeout pid=%ld; terminating\n",media_power.child_op,(long)media_power.child);
            kill(media_power.child,SIGTERM);
            media_power.child_kill_sent=1;media_power.child_since_ms=now;
        } else if (media_power.child_kill_sent==1 && now-media_power.child_since_ms>1000) {
            fprintf(stderr,"NX_REMOTE_POWER %s pid=%ld did not exit; killing\n",media_power.child_op,(long)media_power.child);
            kill(media_power.child,SIGKILL);
            media_power.child_kill_sent=2;media_power.child_since_ms=now;
        } else if (media_power.child_kill_sent==2 && now-media_power.child_since_ms>1000) {
            kill(media_power.child,SIGKILL);
            media_power.child_since_ms=now;
        }
        return;
    }
    if (done<0 && errno==EINTR) return; /* child still running; reap next pass */
    int ok=done==media_power.child && WIFEXITED(status) && WEXITSTATUS(status)==0;
    fprintf(stderr,"NX_REMOTE_POWER %s done pid=%ld ok=%d status=%d holder=%s\n",
            media_power.child_op,(long)media_power.child,ok,done==media_power.child?status:-1,media_power.holder);
    if (media_power.child_is_release) {
        media_power.held=0;
        if (ok) {
            media_power.release_unconfirmed=0;media_power.release_failures=0;
        } else if (++media_power.release_failures>=3) {
            fprintf(stderr,"NX_REMOTE_POWER release giving up after %d failures holder=%s; lease expiry is the fallback\n",
                    media_power.release_failures,media_power.holder);
            media_power.release_unconfirmed=0;media_power.release_failures=0;
        } else {
            media_power.release_unconfirmed=1;
            media_power.next_attempt_ms=now+NX_MEDIA_POWER_RETRY_MS;
        }
    } else if (ok) {
        media_power.held=1;media_power.release_unconfirmed=0;media_power.release_failures=0;
        media_power.last_acquired_ms=now;
    } else {
        /* The script rolls its lease file back when acquire/renew fails,
         * so a failed renew really means the lease is gone. */
        media_power.held=0;
        media_power.next_attempt_ms=now+NX_MEDIA_POWER_RETRY_MS;
    }
    media_power.child=0;media_power.child_op[0]=0;
}
static void media_power_poll(void) {
    long long now=now_ms();
    if (!now) now=1;
    int active=media_transfers_active>0;
    if (active) {
        media_power.idle_since_ms=0;
        if (!media_power.last_progress_ms) media_power.last_progress_ms=now;
    } else if (!media_power.idle_since_ms) {
        media_power.idle_since_ms=now;
    }
    media_power_reap(now);
    if (media_power.child) return;
    /* Desired state is recomputed from the live transfer count every
     * pass: transfers that restarted during a debounce (or during a
     * running release) flip it back to held before any stale action. */
    int desired;
    if (active) desired=now-media_power.last_progress_ms<=NX_MEDIA_POWER_STALL_MS;
    else desired=media_power.held && now-media_power.idle_since_ms<NX_MEDIA_POWER_RELEASE_DEBOUNCE_MS;
    if (desired && !media_power.held) {
        if (now>=media_power.next_attempt_ms) media_power_spawn("acquire");
    } else if (desired && active && media_power.held &&
               now-media_power.last_acquired_ms>=NX_MEDIA_POWER_RENEW_MS &&
               now>=media_power.next_attempt_ms) {
        media_power_spawn("renew");
    } else if (!desired && (media_power.held || media_power.release_unconfirmed) &&
               now>=media_power.next_attempt_ms) {
        media_power_spawn("release");
    }
}
static void media_power_wait_bounded(long long budget_ms) {
    if (!media_power.child) return;
    long long deadline=now_ms()+budget_ms;
    int stage=0;
    for (;;) {
        int status;
        pid_t done=waitpid(media_power.child,&status,WNOHANG);
        if (done==media_power.child || (done<0 && errno!=EINTR)) {
            media_power.child=0;media_power.child_op[0]=0;return;
        }
        long long now=now_ms();
        if (now>=deadline) {
            if (stage==0) { kill(media_power.child,SIGTERM);stage=1;deadline=now+500; }
            else if (stage==1) { kill(media_power.child,SIGKILL);stage=2;deadline=now+500; }
            else { media_power.child=0;media_power.child_op[0]=0;return; }
        } else usleep(10000);
    }
}
static void media_power_shutdown(void) {
    int maybe_held=media_power.held || media_power.release_unconfirmed;
    if (media_power.child) {
        /* An acquire still in flight may already have written the lease;
         * a killed release may have been its only cleanup. Either way a
         * final bounded release below is idempotent and safe. */
        maybe_held=1;
        kill(media_power.child,SIGTERM);
        media_power_wait_bounded(1000);
    }
    if (maybe_held && !media_power.child && media_power_spawn("release"))
        media_power_wait_bounded(3000);
}
static void serve_media_path(struct mg_connection *c,struct http_message *h,const char *path,const char *type) {
    struct mg_str mime=mg_mk_str(type);
    /* Large downloads (JPEG/DNG originals) leave the 2.4/5 GHz link sooner
     * with a deeper kernel send buffer and no Nagle delay. Both are hints:
     * a socket that refuses them still transfers correctly. */
    if (c->sock!=INVALID_SOCKET) {
        int send_buffer=256*1024,no_delay=1;
        (void)setsockopt(c->sock,SOL_SOCKET,SO_SNDBUF,&send_buffer,sizeof send_buffer);
        (void)setsockopt(c->sock,IPPROTO_TCP,TCP_NODELAY,&no_delay,sizeof no_delay);
    }
    /* Mongoose keeps a FILE until transfer completion or connection teardown. */
    c->flags|=MG_F_USER_1|MG_F_USER_2;
    /* Bounded idle poll while a file is streaming; select() still wakes on
     * every writable callback, this only shortens the final drain window. */
    if (!(c->flags&MG_F_USER_5)) { c->flags|=MG_F_USER_5;media_transfers_active++;media_power.last_progress_ms=now_ms(); }
    /* Its generated Connection header follows request metadata, not extra
     * response headers. Force both its bookkeeping and header to close. */
    struct http_message request=*h;
    request.proto=mg_mk_str("HTTP/1.0");
    struct mg_str *connection=mg_get_http_header(&request,"Connection");
    if (connection) *connection=mg_mk_str("close");
    mg_http_serve_file(c,&request,path,mime,mg_mk_str("Cache-Control: no-store"));
}
static void serve_media(struct mg_connection *c,struct http_message *h,const char *relative) {
    char path[PATH_MAX];struct stat st;
    if (!media_path(relative,path) || stat(path,&st) || !S_ISREG(st.st_mode)) { reply(c,404,"{\"error\":\"media file unavailable\"}");return; }
    const char *ext=strrchr(path,'.'),*type="application/octet-stream";
    if (ext) {
        if (!strcasecmp(ext,".jpg") || !strcasecmp(ext,".jpeg")) type="image/jpeg";
        else if (!strcasecmp(ext,".png")) type="image/png";
        else if (!strcasecmp(ext,".gif")) type="image/gif";
        else if (!strcasecmp(ext,".mp4")) type="video/mp4";
        else if (!strcasecmp(ext,".mov")) type="video/quicktime";
    }
    serve_media_path(c,h,path,type);
}
/* --- upload receive gating (2026-11-12) -----------------------------------
 * Upload bodies are received into the connection's own buffer before the
 * request event fires, so the per-connection receive limit below is also the
 * per-upload memory bound. The gate decides from the request header as soon
 * as that header is fully buffered: oversized uploads are refused before
 * their payload arrives, chunked uploads are refused (this first version
 * receives fixed-length bodies only), and at most one upload is buffered at
 * a time so several individually legal bodies cannot stack into an unbounded
 * total receive budget. The listener's recv_mbuf_limit bounds every other
 * receive path, including a stalled client that stops mid-body. */
#define NX_UPLOAD_MAX_BYTES (24U*1024U*1024U)
/* Receive headroom over the body limit: request line plus headers parse from
 * the same buffer (Mongoose's own request-header cap is 8 KiB). */
#define NX_RECV_LIMIT_BYTES (NX_UPLOAD_MAX_BYTES+(512U*1024U))
static int upload_sessions_active;
static void upload_release(struct mg_connection *c) {
    if (c->flags&MG_F_USER_3) {
        c->flags&=~MG_F_USER_3;
        upload_sessions_active--;
    }
}
static void upload_reject(struct mg_connection *c,int code,const char *message) {
    c->flags|=MG_F_USER_4;
    reply(c,code,message);
    c->flags|=MG_F_SEND_AND_CLOSE;
}
static int upload_uri(const struct mg_str *uri) {
    size_t n=sizeof "/api/v1/gallery/upload"-1;
    return uri->len>=n && !memcmp(uri->p,"/api/v1/gallery/upload",n) &&
        (uri->len==n || uri->p[n]=='/' || uri->p[n]=='?');
}
static int upload_parse_length(const char *value,size_t size,unsigned long long *length) {
    if (!size) return 0;
    unsigned long long result=0;
    for (size_t i=0;i<size;i++) {
        if (value[i]<'0' || value[i]>'9' || result>(ULLONG_MAX-(unsigned)(value[i]-'0'))/10) return 0;
        result=result*10+(unsigned)(value[i]-'0');
    }
    *length=result;return 1;
}
/* --- gallery card guard --------------------------------------------------
 * A bound-card client freezes the media-changes card token for its listing
 * and sends it back as ?card=<token> on gallery/upload and gallery/restore.
 * When the parameter is present it must prove, against a live mountinfo
 * re-read (nx_media_current_mount_id, never the USB worker's lagged sample
 * or the watch cache), that the listing card is still the mounted card:
 * a mismatch, an empty value, a truncated/oversized value, or a mount
 * generation that cannot be proven all refuse with 409 before any card
 * write. A missing parameter keeps the legacy behaviour for pre-guard
 * callers; missing is never treated as proof for any card, and the new
 * client must confirm card_guard in the capabilities answer before it
 * relies on this. Checks run at receive/header time, at handler start,
 * at every staged-write slice, and immediately before each commit.
 * Bound writes additionally pin the media-root and photo-parent
 * directories with fds proved against the token (open before/after
 * checks in gallery_guard_pin_dirs), and every name operation -- lock
 * file, temp creation, source/backup reads, rename, unlink, directory
 * fsync -- resolves its leaf inside the pinned directory via *at calls.
 * A swap after the last check therefore cannot redirect an operation
 * onto the new card by name: at worst a rename commits inside the
 * pinned old directory, and the caller re-proves the token right after
 * committing and fails honestly (409) instead of confirming it. Legacy
 * token-less writes keep the original path-based behaviour. */
struct gallery_card_guard { int present; char token[64]; };
static int gallery_card_guard_param_present(const struct mg_str *query) {
    if (!query || !query->p) return 0;
    for (size_t i=0;i+4<=query->len;i++) {
        if (i && query->p[i-1]!='&') continue;
        if (strncasecmp(query->p+i,"card",4)) continue;
        size_t after=i+4;
        if (after==query->len || query->p[after]=='=' || query->p[after]=='&') return 1;
    }
    return 0;
}
/* 1: extracted (guard->present says whether a card value was supplied at
 * all; an empty supplied value extracts as length 0). 0: a card parameter
 * is present but bare or too long for the buffer -- a specified token that
 * cannot be proven, never the same as missing. */
static int gallery_card_guard_extract(const struct mg_str *query,struct gallery_card_guard *guard) {
    memset(guard,0,sizeof *guard);
    guard->present=gallery_card_guard_param_present(query);
    if (!guard->present) return 1;
    return mg_get_http_var(query,"card",guard->token,sizeof guard->token)>=0;
}
static int gallery_card_guard_token_matches(const char *token) {
    if (!token || !*token) return 0;
    int mount_id=nx_media_current_mount_id();
    if (mount_id<=0) return 0;
    char current[24];
    if (!nx_media_card_token_for_mount(mount_id,current,sizeof current)) return 0;
    return !strcmp(token,current);
}
static int gallery_card_guard_context_matches(void *context) {
    struct gallery_card_guard *guard=(struct gallery_card_guard *)context;
    return !guard || !guard->present || gallery_card_guard_token_matches(guard->token);
}
/* Handler-side check: replies 409 itself on a specified-but-unproven token. */
static int gallery_card_guard_check_reply(struct mg_connection *c,struct http_message *h,
                                          struct gallery_card_guard *guard) {
    if (!gallery_card_guard_extract(&h->query_string,guard) ||
        (guard->present && !gallery_card_guard_token_matches(guard->token))) {
        fprintf(stderr,"NX_REMOTE_GALLERY card guard reject present=%d\n",guard->present);
        reply(c,409,"{\"ok\":false,\"err\":\"media card changed or unverifiable\",\"code\":\"card_mismatch\"}");
        return 0;
    }
    return 1;
}
static const char *gallery_leaf_of(const char *path) {
    const char *leaf=path?strrchr(path,'/'):NULL;
    return leaf?leaf+1:path;
}
/* Stat a leaf inside a pinned directory via openat+fstat (the stock ARM
 * libc has no linkable public fstatat64; openat64/fstat64 both exist). */
static int gallery_stat_leaf_at(int dir_fd,const char *leaf,struct stat *out) {
    int fd=openat(dir_fd,leaf,O_RDONLY|O_NOFOLLOW|O_CLOEXEC|O_NONBLOCK);
    if (fd<0) return -1;
    int failed=fstat(fd,out)!=0;
    int error=errno;
    close(fd);
    if (failed) errno=error;
    return failed?-1:0;
}
static int gallery_guard_dup_fd(int fd) {
    int copy=dup(fd);
    if (copy<0) return -1;
    if (fcntl(copy,F_SETFD,FD_CLOEXEC)<0) { close(copy);return -1; }
    return copy;
}
/* Pin the media root and the photo's parent directory for a bound write.
 * The token is proved before the root open and again after it (and after
 * the parent open): an fd pinned in the check-to-open window is discarded
 * unused when the second proof fails, so nothing is ever operated on
 * through a directory from an unproved mount. The *at capability is
 * probed on the pinned root before success is reported -- if the stock
 * libc/kernel cannot do dirfd-relative opens, the bound request refuses
 * rather than falling back to path-based operations. On success both fds
 * are >=0 (parent dup'd when it is the root itself) and owned by the
 * caller; on failure both are closed and *-1. */
static int gallery_guard_pin_dirs(struct gallery_card_guard *guard,const char *path,
                                  int *root_fd_out,int *dir_fd_out) {
    *root_fd_out=-1;*dir_fd_out=-1;
    if (!guard || !guard->present || !path) return 0;
    if (!gallery_card_guard_token_matches(guard->token)) return 0;
    char base[PATH_MAX];
    if (!realpath(media_root,base)) return 0;
    size_t base_len=strlen(base);
    if (strncmp(path,base,base_len) || path[base_len]!='/') return 0;
    const char *leaf=strrchr(path,'/');
    if (!leaf || !leaf[1]) return 0;
    /* Photo directly in media_root: leaf is the slash at base_len and the
     * relative parent length is 0 (dup branch below), never -1. */
    size_t relative_len=leaf==path+base_len?0:(size_t)(leaf-(path+base_len+1));
    char relative[PATH_MAX];
    if (relative_len>=sizeof relative) return 0;
    memcpy(relative,path+base_len+1,relative_len);relative[relative_len]=0;
    int root_fd=open(base,O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC);
    if (root_fd<0) return 0;
    if (!gallery_card_guard_token_matches(guard->token)) { close(root_fd);return 0; }
    int probe=openat(root_fd,".",O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC);
    if (probe<0) {
        fprintf(stderr,"NX_REMOTE_GALLERY card guard pin failed: dirfd *at unavailable errno=%d\n",errno);
        close(root_fd);return 0;
    }
    close(probe);
    /* Probe the other two syscalls the bound path relies on with nameless
     * no-ops (renames/unlinks of "." can only fail with EINVAL/EISDIR);
     * ENOSYS here means the kernel cannot do pinned rename/unlink, so the
     * bound request refuses at pin time instead of failing mid-stage. */
    errno=0;renameat(root_fd,".",root_fd,".");
    int rename_errno=errno;
    errno=0;unlinkat(root_fd,".",0);
    if (rename_errno==ENOSYS || errno==ENOSYS) {
        fprintf(stderr,"NX_REMOTE_GALLERY card guard pin failed: renameat/unlinkat ENOSYS\n");
        close(root_fd);return 0;
    }
    int dir_fd=relative_len?openat(root_fd,relative,O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC)
                            :gallery_guard_dup_fd(root_fd);
    if (dir_fd<0) { close(root_fd);return 0; }
    if (!gallery_card_guard_token_matches(guard->token)) {
        close(dir_fd);close(root_fd);return 0;
    }
    *root_fd_out=root_fd;*dir_fd_out=dir_fd;return 1;
}
static void upload_gate(struct mg_connection *c) {
    /* A connection acquires its slot once, when the header first arrives.
     * Later body segments must neither reparse megabytes nor reject itself. */
    if (c->flags&(MG_F_USER_3|MG_F_USER_4)) return;
    struct mbuf *io=&c->recv_mbuf;
    const char *header_end=NULL;
    for (size_t i=0;i+3<io->len;i++) {
        if (!memcmp(io->buf+i,"\r\n\r\n",4)) {header_end=io->buf+i+2;break;}
    }
    if (!header_end) return;   /* header still arriving in segments */
    if(nx_http_auth_enabled) {
        struct http_message request;
        if(mg_parse_http(io->buf,(int)io->len,&request,1)>0&&!nx_auth_request(c,&request)) {
            c->flags|=MG_F_USER_4|MG_F_SEND_AND_CLOSE;return;
        }
    }
    const char *line_end=memchr(io->buf,'\r',io->len);
    if (!line_end) return;
    const char *method_end=memchr(io->buf,' ',(size_t)(line_end-io->buf));
    if (!method_end) return;
    const char *target=method_end+1;
    const char *target_end=memchr(target,' ',(size_t)(line_end-target));
    if (!target_end) return;
    struct mg_str uri={target,(size_t)(target_end-target)};
    unsigned long long content_length=0;int have_length=0,have_encoding=0;
    for (const char *p=line_end+2;p<header_end;) {
        const char *end=memchr(p,'\r',(size_t)(header_end-p));
        if (!end) return;
        const char *colon=memchr(p,':',(size_t)(end-p));
        if (!colon) {upload_reject(c,400,"{\"ok\":false,\"err\":\"invalid header\"}");return;}
        const char *value=colon+1,*value_end=end;
        while (value<value_end && (*value==' '||*value=='\t')) value++;
        while (value_end>value && (value_end[-1]==' '||value_end[-1]=='\t')) value_end--;
        if (colon-p==14 && !strncasecmp(p,"content-length",14)) {
            if (have_length || !upload_parse_length(value,(size_t)(value_end-value),&content_length)) {
                fprintf(stderr,"NX_REMOTE_UPLOAD reject stage=bad-length active=%d\n",upload_sessions_active);
                upload_reject(c,400,"{\"ok\":false,\"err\":\"invalid Content-Length\"}");
                return;
            }
            have_length=1;
        }
        if (colon-p==17 && !strncasecmp(p,"transfer-encoding",17)) have_encoding=1;
        p=end+2;
    }
    if (have_length && content_length>NX_UPLOAD_MAX_BYTES) {
        fprintf(stderr,"NX_REMOTE_UPLOAD reject stage=oversize bytes=%llu active=%d\n",
                content_length,upload_sessions_active);
        upload_reject(c,413,"{\"ok\":false,\"err\":\"upload exceeds the 24 MiB receive limit\"}");
        return;
    }
    int body_method=(method_end-io->buf==4 && !memcmp(io->buf,"POST",4)) ||
        (method_end-io->buf==3 && !memcmp(io->buf,"PUT",3));
    if (media_paused && upload_uri(&uri) && body_method) {
        upload_reject(c,503,"{\"ok\":false,\"err\":\"media access paused\",\"code\":\"media_paused\"}");
        return;
    }
    if (upload_uri(&uri) && body_method) {
        /* Card binding is decided from the header, before the body is
         * buffered or a write slot is taken: a specified token that no
         * longer proves the mounted card refuses the upload outright. */
        const char *question=memchr(uri.p,'?',uri.len);
        if (question) {
            struct mg_str query={question+1,uri.len-(size_t)(question-uri.p)-1};
            struct gallery_card_guard guard;
            if (!gallery_card_guard_extract(&query,&guard) ||
                (guard.present && !gallery_card_guard_token_matches(guard.token))) {
                fprintf(stderr,"NX_REMOTE_UPLOAD reject stage=card-guard present=%d\n",guard.present);
                upload_reject(c,409,"{\"ok\":false,\"err\":\"media card changed or unverifiable\",\"code\":\"card_mismatch\"}");
                return;
            }
        }
        if (have_encoding) {
            fprintf(stderr,"NX_REMOTE_UPLOAD reject stage=chunked active=%d\n",upload_sessions_active);
            upload_reject(c,411,"{\"ok\":false,\"err\":\"Transfer-Encoding unsupported; send Content-Length\"}");
            return;
        }
        if (!have_length) {upload_reject(c,411,"{\"ok\":false,\"err\":\"Content-Length required\"}");return;}
        if (have_length && content_length>0) {
            if (upload_sessions_active>=1) {
                fprintf(stderr,"NX_REMOTE_UPLOAD reject stage=busy bytes=%llu active=%d\n",
                        content_length,upload_sessions_active);
                upload_reject(c,503,"{\"ok\":false,\"err\":\"another upload is in progress\"}");
                return;
            }
            upload_sessions_active++;
            c->flags|=MG_F_USER_3;
            /* This connection's own upload request: it must be handled now even
             * though the slot is held. Cleared as soon as the request has been
             * routed, so anything after it is queued in order. */
            c->flags|=MG_F_USER_6;
            fprintf(stderr,"NX_REMOTE_UPLOAD accept stage=header bytes=%llu active=%d\n",
                    content_length,upload_sessions_active);
        }
    }
}
static void gp_clear(void);   /* gallery.h, included below */

/* --- asynchronous upload write stage (2026-11-14) --------------------------
 * The card write (preserve the original as a backup, then replace it) used to
 * run synchronously inside the request handler and blocked the whole event
 * loop for its duration (measured 632 ms on a slow backing with a 20 MiB
 * preserve). The write now advances in bounded slices on MG_EV_POLL, so
 * health, input and other requests are served between slices. Everything
 * else is unchanged: the receive slot stays held until the response has
 * left, a second upload is still 503, the edit lock is held across the whole
 * stage, and an interrupted client never disturbs the original — the temp
 * files are unlinked and nothing is renamed. The body stays in the
 * connection's own receive buffer (bounded by NX_UPLOAD_MAX_BYTES); the
 * header is removed so the body starts at offset 0 and survives later
 * buffer growth without copy. */
struct upload_stage {
    struct mg_connection *c;
    int edit_lock;                /* flock fd held for the whole stage */
    int src_fd,dst_fd,fd;         /* preserve: original -> backup temp; replace: body -> upload temp */
    int mode;                     /* original file mode for the replacement */
    char backup_temp[PATH_MAX],temp[PATH_MAX],path[PATH_MAX],backup[PATH_MAX];
    size_t body_len,written;
    int stage;                    /* 0 idle, 1 preserve, 2 replace */
    int err,unconfirmed;          /* preserved errno; committed-but-unsynced flag */
    long long stage_started;
    unsigned char *body_buf;      /* stolen recv allocation: body at offset 0 */
    size_t body_cap;
    int card_guard;               /* a ?card= token was supplied and proved at start */
    char card_token[64];          /* that supplied token, re-proved live at every commit */
    int dir_fd;                   /* pinned photo-parent dir for bound writes, -1 legacy */
    char temp_leaf[PATH_MAX],backup_temp_leaf[PATH_MAX]; /* bound temp leaves inside dir_fd */
    long long next_slice_ms;
};
static struct upload_stage upload_stage_state={.edit_lock=-1,.src_fd=-1,.dst_fd=-1,.fd=-1,.dir_fd=-1};
/* A pipelined request can share the packet with the upload body. The body
 * steal below takes the whole receive allocation, so those trailing bytes
 * must be copied out first and replayed after the upload response has fully
 * left (the receive slot is still held until then). Without this the second
 * request was silently dropped and the client waited forever. */
#define NX_UPLOAD_TAIL_MAX (1024U*1024U)
static unsigned char *upload_tail;
static size_t upload_tail_len;
static struct mg_connection *upload_tail_conn;
/* Request that arrived after the upload body on the same connection, while the
 * upload response is still outstanding. HTTP/1.1 requires responses in request
 * order, so these are queued verbatim and replayed only after the upload
 * response has fully left the socket. */
#define NX_DEFER_MAX_BYTES (256U*1024U)
struct nx_deferred { struct nx_deferred *next; size_t len; unsigned char data[1]; };
static struct nx_deferred *defer_head,*defer_tail;
static size_t defer_bytes;
static struct mg_connection *defer_conn;
static void upload_tail_drop(void) {
    free(upload_tail);upload_tail=NULL;upload_tail_len=0;upload_tail_conn=NULL;
}
static void defer_drop(void) {
    while (defer_head) { struct nx_deferred *next=defer_head->next;free(defer_head);defer_head=next; }
    defer_tail=NULL;defer_bytes=0;defer_conn=NULL;
}
static void defer_flush(struct mg_connection *c);
/* Returns 1 when the request was queued (caller must not answer it), 0 when it
 * can be handled now. */
static int defer_request(struct mg_connection *c,const struct http_message *h) {
    if (!(c->flags&MG_F_USER_3) || (c->flags&MG_F_USER_6)) return 0;
    if (defer_conn && defer_conn!=c) return 0;      /* per-connection order only */
    size_t length=h->message.len;
    if (!length || defer_bytes+length>NX_DEFER_MAX_BYTES) {
        /* Out of queue budget: answer in order by closing instead of letting a
         * later response overtake the pending upload. */
        c->flags|=MG_F_CLOSE_IMMEDIATELY;
        return 1;
    }
    struct nx_deferred *entry=(struct nx_deferred *)malloc(sizeof *entry+length);
    if (!entry) { c->flags|=MG_F_CLOSE_IMMEDIATELY;return 1; }
    entry->next=NULL;entry->len=length;
    memcpy(entry->data,h->message.p,length);
    if (defer_tail) defer_tail->next=entry; else defer_head=entry;
    defer_tail=entry;defer_bytes+=length;defer_conn=c;
    fprintf(stderr,"NX_REMOTE_DEFER queued=%zu pending=%zu\n",length,defer_bytes);
    return 1;
}
static void upload_tail_dispatch(struct mg_connection *c) {
    if (upload_tail_conn!=c) return;
    size_t length=upload_tail_len;unsigned char *data=upload_tail;
    upload_tail=NULL;upload_tail_len=0;upload_tail_conn=NULL;
    if (!c->recv_mbuf.len) {
        c->recv_mbuf.buf=(char *)data;c->recv_mbuf.len=length;c->recv_mbuf.size=length;
    } else if (!mbuf_insert(&c->recv_mbuf,0,data,length)) {
        free(data);c->flags|=MG_F_CLOSE_IMMEDIATELY;return;
    } else free(data);
    fprintf(stderr,"NX_REMOTE_UPLOAD tail bytes=%zu dispatched=1\n",length);
    if (c->proto_handler) c->proto_handler(c,MG_EV_RECV,NULL);
}
/* Replay queued requests in arrival order, one message at a time. Each entry is
 * a complete HTTP message, so the parser cannot merge them; the loop stops as
 * soon as another upload takes the slot, and resumes on that release. */
static void defer_flush(struct mg_connection *c) {
    if (defer_conn && defer_conn!=c) { if (!defer_head) defer_conn=NULL;return; }
    for (unsigned round=0;round<8 && defer_head && !(c->flags&MG_F_USER_3);round++) {
        struct nx_deferred *entry=defer_head;
        defer_head=entry->next;
        if (!defer_head) { defer_tail=NULL;defer_conn=NULL; }
        defer_bytes-=entry->len;
        /* Always copy through mbuf_insert: the queued bytes live inside the
         * queue node, and Mongoose frees recv_mbuf.buf as its own allocation. */
        if (!mbuf_insert(&c->recv_mbuf,0,entry->data,entry->len)) {
            free(entry);c->flags|=MG_F_CLOSE_IMMEDIATELY;defer_drop();return;
        }
        free(entry);
        fprintf(stderr,"NX_REMOTE_DEFER replayed=1 pending=%zu\n",defer_bytes);
        if (c->proto_handler) c->proto_handler(c,MG_EV_RECV,NULL);
    }
}
#define NX_UPLOAD_SLICE_BYTES (512U*1024U)
#define NX_UPLOAD_SLICE_INTERVAL_MS 5
#define NX_UPLOAD_STAGE_DEADLINE_MS 60000
static char upload_slice_buffer[NX_UPLOAD_SLICE_BYTES];
static void upload_stage_reset(void) {
    struct upload_stage *s=&upload_stage_state;
    free(s->body_buf);
    if (s->src_fd>=0) close(s->src_fd);
    if (s->dst_fd>=0) close(s->dst_fd);
    if (s->fd>=0) close(s->fd);
    /* Temp cleanup: a bound stage unlinks relative to its pinned parent
     * directory, so it can only ever remove its own temp on the original
     * mount -- never a same-named file on a swapped-in card, whatever the
     * token state now. Legacy token-less stages keep the old path unlink
     * under the token gate (no pin exists for them). */
    if (s->dir_fd>=0) {
        if (s->backup_temp_leaf[0]) unlinkat(s->dir_fd,s->backup_temp_leaf,0);
        if (s->temp_leaf[0]) unlinkat(s->dir_fd,s->temp_leaf,0);
    } else if (!s->card_guard || gallery_card_guard_token_matches(s->card_token)) {
        if (s->backup_temp[0]) unlink(s->backup_temp);
        if (s->temp[0]) unlink(s->temp);
    } else if (s->backup_temp[0] || s->temp[0]) {
        fprintf(stderr,"NX_REMOTE_UPLOAD write stage=card-mismatch temp-unlink-skipped\n");
    }
    if (s->edit_lock>=0) close(s->edit_lock);
    if (s->dir_fd>=0) close(s->dir_fd);
    memset(s,0,sizeof *s);
    s->src_fd=s->dst_fd=s->fd=s->edit_lock=s->dir_fd=-1;
}
/* Returns 0 while more slices remain, 1 when the response was sent, -1 on
 * failure (response sent, original untouched). */
static int upload_stage_step(struct mg_connection *c) {
    struct upload_stage *s=&upload_stage_state;
    int restore_stage=s->stage==3;
    /* Pause/USB mount may turn on between polls; never write another slice
     * while media is paused, and abandon the staged temp honestly. */
    if (media_paused) {
        fprintf(stderr,"%s write stage=aborted reason=media_pause bytes=%zu/%zu\n",
                restore_stage?"NX_REMOTE_RESTORE":"NX_REMOTE_UPLOAD",s->written,s->body_len);
        upload_stage_reset();
        reply(c,503,"{\"ok\":false,\"err\":\"media access paused\",\"code\":\"media_paused\"}");
        return -1;
    }
    /* Per-slice re-proof: a swap between slices stops the stage here, on
     * the next poll. Reset then unlinks relative to the pinned directory
     * (bound stages), so the abort cannot delete a same-named temp on
     * the new mount either. */
    if (s->card_guard && !gallery_card_guard_token_matches(s->card_token)) {
        fprintf(stderr,"%s write stage=card-mismatch stage=%d bytes=%zu/%zu\n",
                restore_stage?"NX_REMOTE_RESTORE":"NX_REMOTE_UPLOAD",
                s->stage,s->written,s->body_len);
        upload_stage_reset();
        reply(c,409,"{\"ok\":false,\"err\":\"media card changed or unverifiable\",\"code\":\"card_mismatch\"}");
        return -1;
    }
    if (now_ms()-s->stage_started>NX_UPLOAD_STAGE_DEADLINE_MS) {
        fprintf(stderr,"%s write stage=timeout bytes=%zu/%zu\n",
                restore_stage?"NX_REMOTE_RESTORE":"NX_REMOTE_UPLOAD",s->written,s->body_len);
        upload_stage_reset();
        reply(c,500,restore_stage?
            "{\"ok\":false,\"err\":\"restore timed out; original preserved\"}":
            "{\"ok\":false,\"err\":\"upload failed; original preserved\"}");
        return -1;
    }
    if (s->stage==3) {
        /* Gallery restore uses the same bounded slice loop as upload: copy
         * the synced original backup into a temp inside the pinned parent,
         * then publish without overwriting. The edit lock and pinned dirfd
         * stay held across slices; the card token is re-proved per slice and
         * immediately before/after publish. */
        int failed=0;size_t done=0;
        while (done<NX_UPLOAD_SLICE_BYTES) {
            size_t space=NX_UPLOAD_SLICE_BYTES-done;
            ssize_t count=read(s->src_fd,upload_slice_buffer+done,space);
            if (count<0 && errno==EINTR) continue;
            if (count<0) { failed=1;s->err=errno;break; }
            if (!count) break;
            if ((size_t)count>s->body_len-s->written) { failed=1;s->err=ESTALE;break; }
            const unsigned char *p=(const unsigned char *)upload_slice_buffer+done;
            size_t left=(size_t)count;
            while (left) {
                ssize_t wrote=write(s->dst_fd,p,left);
                if (wrote<0 && errno==EINTR) continue;
                if (wrote<=0) { failed=1;s->err=wrote<0?errno:EIO;break; }
                p+=wrote;left-=(size_t)wrote;
            }
            if (failed) break;
            s->written+=(size_t)count;done+=(size_t)count;
        }
        if (failed) {
            fprintf(stderr,"NX_REMOTE_RESTORE write stage=copy-error errno=%d\n",s->err);
            upload_stage_reset();
            reply(c,500,"{\"ok\":false,\"err\":\"restore failed; original preserved\"}");
            return -1;
        }
        if (done) return 0;
        if (s->written!=s->body_len) {
            fprintf(stderr,"NX_REMOTE_RESTORE write stage=size-mismatch bytes=%zu/%zu\n",
                    s->written,s->body_len);
            upload_stage_reset();
            reply(c,500,"{\"ok\":false,\"err\":\"restore failed; original preserved\"}");
            return -1;
        }
        {int sync_err=fsync(s->dst_fd)?errno:0;
         int close_err=close(s->dst_fd)?errno:0;
         int source_err=close(s->src_fd)?errno:0;
         s->dst_fd=-1;s->src_fd=-1;
         if (sync_err||close_err||source_err) {
            fprintf(stderr,"NX_REMOTE_RESTORE write stage=sync errno=%d\n",
                    sync_err?sync_err:close_err?close_err:source_err);
            upload_stage_reset();
            reply(c,500,"{\"ok\":false,\"err\":\"restore failed; original preserved\"}");
            return -1;
         }}
        if (s->card_guard && !gallery_card_guard_token_matches(s->card_token)) {
            fprintf(stderr,"NX_REMOTE_RESTORE write stage=card-mismatch stage=publish\n");
            upload_stage_reset();
            reply(c,409,"{\"ok\":false,\"err\":\"media card changed or unverifiable\",\"code\":\"card_mismatch\"}");
            return -1;
        }
        int published=s->dir_fd>=0
            ? nx_media_publish_dir_guarded(s->dir_fd,s->temp_leaf,gallery_leaf_of(s->path),NULL,NULL)
            : nx_media_publish_path_guarded(s->temp,s->path,NULL,NULL);
        if (published) {
            fprintf(stderr,"NX_REMOTE_RESTORE write stage=publish errno=%d\n",errno);
            upload_stage_reset();
            reply(c,500,"{\"ok\":false,\"err\":\"restore failed; original preserved\"}");
            return -1;
        }
        s->temp[0]=0;s->temp_leaf[0]=0;
        if (s->card_guard && !gallery_card_guard_token_matches(s->card_token)) {
            fprintf(stderr,"NX_REMOTE_RESTORE write stage=card-mismatch stage=committed\n");
            upload_stage_reset();
            reply(c,409,"{\"ok\":false,\"err\":\"media card changed or unverifiable\",\"code\":\"card_mismatch\"}");
            return -1;
        }
        int dirfsync=0;
        if (s->dir_fd>=0) {
            dirfsync=!fsync(s->dir_fd);
        } else {
            char parent[PATH_MAX];
            const char *slash=strrchr(s->path,'/');
            if (slash && (size_t)(slash-s->path)<sizeof parent) {
                memcpy(parent,s->path,(size_t)(slash-s->path));parent[slash-s->path]=0;
                int dir=open(parent,O_RDONLY|O_DIRECTORY);
                if (dir>=0) { dirfsync=!fsync(dir);close(dir); }
            }
        }
        if (!dirfsync) {
            fprintf(stderr,"NX_REMOTE_RESTORE write stage=dirsync errno=%d\n",errno);
        }
        struct stat restored;int stated=s->dir_fd>=0
            ? gallery_stat_leaf_at(s->dir_fd,gallery_leaf_of(s->path),&restored)
            : stat(s->path,&restored);
        if (stated) {
            fprintf(stderr,"NX_REMOTE_RESTORE write stage=stat-after-publish\n");
            upload_stage_reset();
            reply(c,500,"{\"ok\":false,\"err\":\"restored file unavailable\"}");
            return -1;
        }
        if (dirfsync) {
            if (s->dir_fd>=0) nx_media_finalize_dir(s->dir_fd,gallery_leaf_of(s->path));
            else nx_media_finalize_path(s->path);
        }
        size_t delivered=(size_t)restored.st_size;
        upload_stage_reset();
        gp_clear();
        char json[224];
        snprintf(json,sizeof json,"{\"ok\":true,\"backup_available\":true,\"bytes\":%zu,%s\"message\":\"original restored\"}",
                delivered,dirfsync?"":"\"durability\":\"unconfirmed\",");
        reply(c,200,json);
        return 1;
    }
    if (s->stage==1) {
        /* EOF and error are distinct: an error must never fall through to the
         * completion path below, or a truncated temp would be published as
         * the backup and the original then replaced with the new body. */
        int failed=0;size_t done=0;
        while (done<NX_UPLOAD_SLICE_BYTES) {
            size_t space=NX_UPLOAD_SLICE_BYTES-done;
            ssize_t n=read(s->src_fd,upload_slice_buffer+done,space);
            if (n<0 && errno==EINTR) continue;
            if (n<0) { failed=1;s->err=errno;break; }
            if (!n) break;   /* EOF only */
            const unsigned char *p=(const unsigned char *)upload_slice_buffer+done;
            size_t left=(size_t)n;
            while (left) {
                ssize_t w=write(s->dst_fd,p,left);
                if (w<0 && errno==EINTR) continue;
                if (w<=0) { failed=1;s->err=w<0?errno:EIO;break; }
                p+=w;left-=(size_t)w;
            }
            if (failed) break;
            done+=(size_t)n;
        }
        if (failed) {
            fprintf(stderr,"NX_REMOTE_UPLOAD write stage=preserve-error errno=%d\n",s->err);
            upload_stage_reset();
            reply(c,500,"{\"ok\":false,\"err\":\"upload failed; original preserved\"}");
            return -1; }
        if (done) return 0;   /* rest of the preserve next poll */
        /* Original fully copied: durable temp, then publish the backup. */
        {int sync_err=fsync(s->dst_fd)?errno:0;
         int close_err=close(s->dst_fd)?errno:0;
         s->dst_fd=-1;
         if (sync_err||close_err) {
            fprintf(stderr,"NX_REMOTE_UPLOAD write stage=preserve-sync errno=%d\n",sync_err?sync_err:close_err);
            upload_stage_reset();
            reply(c,500,"{\"ok\":false,\"err\":\"upload failed; original preserved\"}");
            return -1; }}
        /* Commit point for the backup: re-prove immediately before the
         * path-based rename, not just at slice start -- a swap during the
         * final slice must not publish a backup onto the new card. */
        if (s->card_guard && !gallery_card_guard_token_matches(s->card_token)) {
            fprintf(stderr,"NX_REMOTE_UPLOAD write stage=card-mismatch stage=preserve-rename\n");
            upload_stage_reset();
            reply(c,409,"{\"ok\":false,\"err\":\"media card changed or unverifiable\",\"code\":\"card_mismatch\"}");
            return -1;
        }
        /* Bound stages publish inside the pinned parent without overwriting
         * an existing dirent: a swap in the check-to-rename window can only
         * publish the backup on the old mount, never onto the new card. */
        int renamed=s->dir_fd>=0
            ? nx_media_publish_dir_guarded(s->dir_fd,s->backup_temp_leaf,gallery_leaf_of(s->backup),NULL,NULL)
            : nx_media_publish_path_guarded(s->backup_temp,s->backup,NULL,NULL);
        if (renamed) {
            fprintf(stderr,"NX_REMOTE_UPLOAD write stage=preserve-rename errno=%d\n",errno);
            upload_stage_reset();
            reply(c,500,"{\"ok\":false,\"err\":\"upload failed; original preserved\"}");
            return -1; }
        s->backup_temp[0]=0;s->backup_temp_leaf[0]=0;
        /* The backup may have committed on the pinned old mount in the
         * window above: re-prove now and fail honestly (409) instead of
         * proceeding to replace a photo on a card we can no longer prove. */
        if (s->card_guard && !gallery_card_guard_token_matches(s->card_token)) {
            fprintf(stderr,"NX_REMOTE_UPLOAD write stage=card-mismatch stage=preserve-committed\n");
            upload_stage_reset();
            reply(c,409,"{\"ok\":false,\"err\":\"media card changed or unverifiable\",\"code\":\"card_mismatch\"}");
            return -1;
        }
        int dirfsync=0;
        if (s->dir_fd>=0) {
            dirfsync=!fsync(s->dir_fd);
        } else {
            char parent[PATH_MAX];
            const char *slash=strrchr(s->backup,'/');
            if (slash && (size_t)(slash-s->backup)<sizeof parent) {
                memcpy(parent,s->backup,(size_t)(slash-s->backup));parent[slash-s->backup]=0;
                int dir=open(parent,O_RDONLY|O_DIRECTORY);
                if (dir>=0) { dirfsync=!fsync(dir);close(dir); }
            }
        }
        if (!dirfsync) {
            /* The backup rename already committed: keep going and report the
             * durability as unconfirmed instead of failing a committed state. */
            fprintf(stderr,"NX_REMOTE_UPLOAD write stage=preserve-dirsync errno=%d\n",errno);
            s->unconfirmed=1;
        } else {
            if (s->dir_fd>=0) nx_media_finalize_dir(s->dir_fd,gallery_leaf_of(s->backup));
            else nx_media_finalize_path(s->backup);
        }
        close(s->src_fd);s->src_fd=-1;
        s->stage=2;s->written=0;
        return 0;
    }
    if (s->stage==2) {
        if (s->body_buf==NULL) {   /* must not happen: ownership taken at start */
            fprintf(stderr,"NX_REMOTE_UPLOAD write stage=body-gone\n");
            upload_stage_reset();
            reply(c,500,"{\"ok\":false,\"err\":\"upload failed; original preserved\"}");
            return -1;
        }
        if (s->fd<0) {
            if (s->dir_fd>=0) {
                /* Temp leaf created inside the pinned parent: even a swap
                 * since the slice-start proof cannot create it on the new card. */
                s->fd=nx_media_temp_open_at(s->dir_fd,gallery_leaf_of(s->path),".upload-",s->mode,
                                            s->temp_leaf,sizeof s->temp_leaf);
                if (s->fd<0) {
                    fprintf(stderr,"NX_REMOTE_UPLOAD write stage=replace-open errno=%d\n",errno);
                    upload_stage_reset();
                    reply(c,500,"{\"ok\":false,\"err\":\"upload failed; original preserved\"}");
                    return -1;
                }
            } else {
                snprintf(s->temp,sizeof s->temp,"%s.upload-XXXXXX",s->path);
                s->fd=mkstemp(s->temp);
                if (s->fd<0 || fchmod(s->fd,s->mode)) {
                    fprintf(stderr,"NX_REMOTE_UPLOAD write stage=replace-open errno=%d\n",errno);
                    upload_stage_reset();
                    reply(c,500,"{\"ok\":false,\"err\":\"upload failed; original preserved\"}");
                    return -1;
                }
            }
        }
        size_t left=s->body_len-s->written;
        size_t take=left<NX_UPLOAD_SLICE_BYTES?left:NX_UPLOAD_SLICE_BYTES;
        const unsigned char *p=s->body_buf+s->written;
        size_t left2=take;
        while (left2) {
            ssize_t w=write(s->fd,p,left2);
            if (w<0 && errno==EINTR) continue;
            if (w<=0) { p=NULL;break; }
            p+=w;left2-=(size_t)w;
        }
        if (p==NULL) {
            fprintf(stderr,"NX_REMOTE_UPLOAD write stage=replace-error errno=%d\n",errno);
            upload_stage_reset();
            reply(c,500,"{\"ok\":false,\"err\":\"upload failed; original preserved\"}");
            return -1; }
        s->written+=take;
        if (s->written<s->body_len) return 0;   /* rest next poll */
        {int sync_err=fsync(s->fd)?errno:0;
         int close_err=close(s->fd)?errno:0;
         s->fd=-1;
         if (sync_err||close_err) {
            fprintf(stderr,"NX_REMOTE_UPLOAD write stage=replace-sync errno=%d\n",sync_err?sync_err:close_err);
            upload_stage_reset();
            reply(c,500,"{\"ok\":false,\"err\":\"upload failed; original preserved\"}");
            return -1; }}
        /* Commit point for the replacement: same immediate re-proof
         * before the rename onto the original, so a swap during the final
         * slice cannot overwrite the new card's same-named photo. */
        if (s->card_guard && !gallery_card_guard_token_matches(s->card_token)) {
            fprintf(stderr,"NX_REMOTE_UPLOAD write stage=card-mismatch stage=replace-rename\n");
            upload_stage_reset();
            reply(c,409,"{\"ok\":false,\"err\":\"media card changed or unverifiable\",\"code\":\"card_mismatch\"}");
            return -1;
        }
        /* Bound stages publish inside the pinned parent without overwriting
         * an existing dirent: the old photo is moved to its recoverable
         * intermediate before the new temp is published, never renamed over. */
        int renamed=s->dir_fd>=0
            ? nx_media_publish_dir_guarded(s->dir_fd,s->temp_leaf,gallery_leaf_of(s->path),NULL,NULL)
            : nx_media_publish_path_guarded(s->temp,s->path,NULL,NULL);
        if (renamed) {
            fprintf(stderr,"NX_REMOTE_UPLOAD write stage=replace-rename errno=%d\n",errno);
            upload_stage_reset();
            reply(c,500,"{\"ok\":false,\"err\":\"upload failed; original preserved\"}");
            return -1; }
        s->temp[0]=0;s->temp_leaf[0]=0;
        /* Committed on the pinned mount at most: if the card changed in
         * the window, report honest failure (409, committed-but-
         * unconfirmed) instead of confirming success for a card that is
         * no longer mounted. */
        if (s->card_guard && !gallery_card_guard_token_matches(s->card_token)) {
            fprintf(stderr,"NX_REMOTE_UPLOAD write stage=card-mismatch stage=replace-committed\n");
            upload_stage_reset();
            reply(c,409,"{\"ok\":false,\"err\":\"media card changed or unverifiable\",\"code\":\"card_mismatch\"}");
            return -1;
        }
        int dirfsync=0;
        if (s->dir_fd>=0) {
            dirfsync=!fsync(s->dir_fd);
        } else {
            char parent[PATH_MAX];
            const char *slash=strrchr(s->path,'/');
            if (slash && (size_t)(slash-s->path)<sizeof parent) {
                memcpy(parent,s->path,(size_t)(slash-s->path));parent[slash-s->path]=0;
                int dir=open(parent,O_RDONLY|O_DIRECTORY);
                if (dir>=0) { dirfsync=!fsync(dir);close(dir); }
            }
        }
        size_t delivered=s->body_len;   /* reset below clears the state */
        int unconfirmed=s->unconfirmed;
        if (!dirfsync) {
            /* The replacement rename already committed: report success with
             * durability unconfirmed, never "original preserved". Keep the
             * recoverable old intermediate for restart recovery. */
            fprintf(stderr,"NX_REMOTE_UPLOAD write stage=replace-dirsync errno=%d\n",errno);
            unconfirmed=1;
        } else {
            if (s->dir_fd>=0) nx_media_finalize_dir(s->dir_fd,gallery_leaf_of(s->path));
            else nx_media_finalize_path(s->path);
        }
        upload_stage_reset();
        gp_clear();
        char json[192];
        snprintf(json,sizeof json,"{\"ok\":true,\"backup_available\":true,\"bytes\":%zu,%s\"message\":\"media updated\"}",
            delivered,unconfirmed?"\"durability\":\"unconfirmed\",":"");
        reply(c,200,json);
        return 1;
    }
    return 0;
}
static void upload_stage_poll(struct mg_connection *c) {
    struct upload_stage *s=&upload_stage_state;
    if (s->c!=c || !s->stage) return;
    /* A readable socket can wake select early. Bound the write cadence
     * independently so network traffic cannot remove the gap between slices. */
    if (!media_paused && now_ms()<s->next_slice_ms) return;
    if (!upload_stage_step(c)) s->next_slice_ms=now_ms()+NX_UPLOAD_SLICE_INTERVAL_MS;
}
static void upload_closed(struct mg_connection *c) {
    c->flags&=~MG_F_USER_6;
    if (upload_tail_conn==c) upload_tail_drop();
    /* Queued requests belong to this connection's order; they die with it. */
    if (defer_conn==c) defer_drop();
    if (upload_stage_state.c==c && upload_stage_state.stage) {
        fprintf(stderr,"NX_REMOTE_UPLOAD write stage=aborted reason=disconnect bytes=%zu/%zu\n",
                upload_stage_state.written,upload_stage_state.body_len);
        upload_stage_reset();   /* original untouched: temps unlinked, nothing renamed */
    }
    upload_release(c);
}

#include "gallery.h"

static int gallery_edit_origin(struct mg_connection *c,struct http_message *h) {
    struct mg_str *origin=mg_get_http_header(h,"Origin"),*host=mg_get_http_header(h,"Host");
    if (origin && (!host || origin->len!=host->len+7 || memcmp(origin->p,"http://",7) || memcmp(origin->p+7,host->p,host->len))) {
        reply(c,403,"{\"ok\":false,\"err\":\"origin mismatch\"}");return 0;
    }
    return 1;
}
static int gallery_edit_target(struct http_message *h,char *path,char *backup) {
    char relative[1024];
    int n=mg_get_http_var(&h->query_string,"p",relative,sizeof relative);
    if (n<=0 || !media_path(relative,path)) return 0;
    const char *leaf=strrchr(path,'/'),*extension=strrchr(path,'.');
    struct stat state;
    return leaf && leaf[1]!='.' && extension &&
        (!strcasecmp(extension,".jpg") || !strcasecmp(extension,".jpeg")) &&
        !stat(path,&state) && S_ISREG(state.st_mode) &&
        !nx_media_backup_path(path,backup,PATH_MAX);
}
static void gallery_upload_capabilities(struct mg_connection *c,struct http_message *h) {
    if (mg_vcmp(&h->method,"GET")) { reply(c,405,"{\"ok\":false,\"err\":\"GET required\"}");return; }
    char json[256];
    /* The receive limit, not the on-card backup size cap: uploads are held
     * in memory during reception, originals are streamed to disk.
     * card_guard advertises the ?card= binding above: a client that has
     * frozen a card token from media-changes must see this before it may
     * send bound writes; without it there is no protected path to fall
     * back to, so bound writes refuse rather than downgrade. */
    snprintf(json,sizeof json,"{\"ok\":true,\"backup_available\":true,\"restore_available\":true,"
        "\"original_download_available\":true,\"jpeg_only\":true,\"max_bytes\":%u,"
        "\"chunked_upload\":false,\"card_guard\":true}",NX_UPLOAD_MAX_BYTES);
    reply(c,200,json);
}
static void gallery_original(struct mg_connection *c,struct http_message *h) {
    if (mg_vcmp(&h->method,"GET")) { reply(c,405,"{\"ok\":false,\"err\":\"GET required\"}");return; }
    char path[PATH_MAX],backup[PATH_MAX];struct stat info;
    if (!gallery_edit_target(h,path,backup)) { reply(c,400,"{\"ok\":false,\"err\":\"existing JPEG required\"}");return; }
    int available=nx_media_backup_available(backup);
    if (available!=1 || lstat(backup,&info) || info.st_size>120*1024*1024) {
        reply(c,available==0?404:409,"{\"ok\":false,\"err\":\"original backup unavailable or invalid\"}");return;
    }
    serve_media_path(c,h,backup,"image/jpeg");
}
static void gallery_edit_status(struct mg_connection *c,struct http_message *h) {
    if (mg_vcmp(&h->method,"GET")) { reply(c,405,"{\"ok\":false,\"err\":\"GET required\"}");return; }
    char path[PATH_MAX],backup[PATH_MAX];struct stat state;
    if (!gallery_edit_target(h,path,backup) || stat(path,&state)) { reply(c,400,"{\"ok\":false,\"err\":\"existing JPEG required\"}");return; }
    int available=nx_media_backup_available(backup);
    if (available<0) { reply(c,409,"{\"ok\":false,\"err\":\"invalid original backup\"}");return; }
    char json[160];snprintf(json,sizeof json,"{\"ok\":true,\"backup_available\":%s,\"size\":%lld}",available?"true":"false",(long long)state.st_size);reply(c,200,json);
}
static void gallery_restore(struct mg_connection *c,struct http_message *h) {
    if (mg_vcmp(&h->method,"POST")) { reply(c,405,"{\"ok\":false,\"err\":\"POST required\"}");return; }
    if (!gallery_edit_origin(c,h)) return;
    /* Bound restore: a specified token that no longer proves the mounted
     * card refuses before the target, lock, or backup are even resolved
     * on whatever card is present now. */
    struct gallery_card_guard guard;
    if (!gallery_card_guard_check_reply(c,h,&guard)) return;
    char path[PATH_MAX],backup[PATH_MAX];
    if (!gallery_edit_target(h,path,backup)) { reply(c,400,"{\"ok\":false,\"err\":\"existing JPEG required\"}");return; }
    if (upload_stage_state.stage) {
        reply(c,409,"{\"ok\":false,\"err\":\"another write is in progress\"}");return;
    }
    /* Pin the media root and photo parent before the lock file is opened:
     * the lock is then opened relative to the pinned root (never created
     * on a swapped card), and the staged copy below resolves every leaf
     * inside the pinned parent. Pinning itself proves the token around the
     * opens and refuses when *at is unavailable. */
    if (guard.present && !gallery_card_guard_token_matches(guard.token)) {
        reply(c,409,"{\"ok\":false,\"err\":\"media card changed or unverifiable\",\"code\":\"card_mismatch\"}");return;
    }
    int pinned_root_fd=-1,pinned_dir_fd=-1;
    if (guard.present && !gallery_guard_pin_dirs(&guard,path,&pinned_root_fd,&pinned_dir_fd)) {
        fprintf(stderr,"NX_REMOTE_GALLERY restore card guard pin failed\n");
        reply(c,409,"{\"ok\":false,\"err\":\"media card changed or unverifiable\",\"code\":\"card_mismatch\"}");return;
    }
    int lock=guard.present?nx_media_edit_lock_at(pinned_root_fd):nx_media_edit_lock(media_root);
    if (pinned_root_fd>=0) { close(pinned_root_fd);pinned_root_fd=-1; }
    if (lock<0) {
        if (pinned_dir_fd>=0) close(pinned_dir_fd);
        reply(c,409,"{\"ok\":false,\"err\":\"media editing unavailable or busy\"}");return;
    }
    int available=pinned_dir_fd>=0?nx_media_backup_available_at(pinned_dir_fd,gallery_leaf_of(backup))
                                  :nx_media_backup_available(backup);
    if (available!=1) {
        close(lock);
        if (pinned_dir_fd>=0) close(pinned_dir_fd);
        if (guard.present && !gallery_card_guard_token_matches(guard.token))
            reply(c,409,"{\"ok\":false,\"err\":\"media card changed or unverifiable\",\"code\":\"card_mismatch\"}");
        else
            reply(c,500,"{\"ok\":false,\"err\":\"restore failed or backup unavailable\"}");
        return;
    }
    int src_fd=pinned_dir_fd>=0
        ? openat(pinned_dir_fd,gallery_leaf_of(backup),O_RDONLY|O_NOFOLLOW|O_CLOEXEC|O_NONBLOCK)
        : open(backup,O_RDONLY|O_NOFOLLOW|O_CLOEXEC|O_NONBLOCK);
    struct stat source_state;
    if (src_fd<0 || fstat(src_fd,&source_state) || !S_ISREG(source_state.st_mode) ||
        source_state.st_size<=0 || source_state.st_size>120*1024*1024) {
        int error=errno;
        if (src_fd>=0) close(src_fd);
        close(lock);
        if (pinned_dir_fd>=0) close(pinned_dir_fd);
        fprintf(stderr,"NX_REMOTE_RESTORE open-failed errno=%d\n",error);
        reply(c,500,"{\"ok\":false,\"err\":\"restore failed or backup unavailable\"}");
        return;
    }
    int mode=source_state.st_mode&0777;
    char temp_leaf[PATH_MAX]={0},temp_path[PATH_MAX]={0};
    int dst_fd=-1;
    if (pinned_dir_fd>=0) {
        dst_fd=nx_media_temp_open_at(pinned_dir_fd,gallery_leaf_of(path),".copy-",mode,
                                     temp_leaf,sizeof temp_leaf);
    } else {
        if (snprintf(temp_path,sizeof temp_path,"%s.copy-XXXXXX",path)<(int)sizeof temp_path) {
            dst_fd=mkstemp(temp_path);
            if (dst_fd>=0 && fchmod(dst_fd,mode)) {
                close(dst_fd);unlink(temp_path);dst_fd=-1;
            }
        }
    }
    if (dst_fd<0) {
        int error=errno;
        close(src_fd);close(lock);
        if (pinned_dir_fd>=0) close(pinned_dir_fd);
        fprintf(stderr,"NX_REMOTE_RESTORE temp-open-failed errno=%d\n",error);
        reply(c,500,"{\"ok\":false,\"err\":\"restore failed; original preserved\"}");
        return;
    }
    struct upload_stage *s=&upload_stage_state;
    memset(s,0,sizeof *s);
    s->src_fd=src_fd;s->dst_fd=dst_fd;s->fd=-1;
    s->dir_fd=pinned_dir_fd;pinned_dir_fd=-1;
    s->c=c;s->edit_lock=lock;s->mode=mode;s->stage=3;
    s->card_guard=guard.present;
    if (guard.present) snprintf(s->card_token,sizeof s->card_token,"%s",guard.token);
    snprintf(s->path,sizeof s->path,"%s",path);
    snprintf(s->backup,sizeof s->backup,"%s",backup);
    if (s->dir_fd>=0) snprintf(s->temp_leaf,sizeof s->temp_leaf,"%s",temp_leaf);
    else snprintf(s->temp,sizeof s->temp,"%s",temp_path);
    s->body_len=(size_t)source_state.st_size;
    s->stage_started=now_ms();
    fprintf(stderr,"NX_REMOTE_RESTORE write stage=begin bytes=%zu\n",s->body_len);
}
static void gallery_upload(struct mg_connection *c,struct http_message *h) {
    char path[PATH_MAX],backup[PATH_MAX],required[8];
    if (mg_vcmp(&h->method,"POST") && mg_vcmp(&h->method,"PUT")) { reply(c,405,"{\"ok\":false,\"err\":\"POST or PUT required\"}");return; }
    if (!gallery_edit_origin(c,h)) return;
    /* Bound upload, checked at receipt before the target is resolved on
     * whatever card is mounted now: a specified ?card= that mismatches,
     * is empty/truncated, or cannot be proven refuses 409 here (the gate
     * already refused it from the header; this covers every other route
     * into the handler). The proved token is then carried in the stage
     * and re-proved at every staged commit. */
    struct gallery_card_guard guard;
    if (!gallery_card_guard_check_reply(c,h,&guard)) return;
    /* Backstop only: upload_gate refuses oversized or chunked bodies at the
     * header stage, so a request event here always carries a bounded body. */
    struct mg_str *length=mg_get_http_header(h,"Content-Length");
    unsigned long long expected=0;
    /* This Mongoose also emits HTTP_REQUEST on close for an incomplete
     * request. A partial body, even one ending in JPEG EOI, must not write. */
    if (!length || !upload_parse_length(length->p,length->len,&expected) ||
        !h->body.len || expected!=h->body.len || h->body.len>NX_UPLOAD_MAX_BYTES) {
        reply(c,400,"{\"ok\":false,\"err\":\"complete bounded upload required\"}");return;
    }
    int n=mg_get_http_var(&h->query_string,"require_backup",required,sizeof required);
    if ((n!=-1 && (n!=1 || required[0]!='1')) || !gallery_edit_target(h,path,backup) ||
            h->body.len<4 || (unsigned char)h->body.p[0]!=0xff || (unsigned char)h->body.p[1]!=0xd8 ||
            (unsigned char)h->body.p[h->body.len-2]!=0xff || (unsigned char)h->body.p[h->body.len-1]!=0xd9) {
        reply(c,400,"{\"ok\":false,\"err\":\"existing JPEG and complete JPEG body required\"}");return;
    }
    /* Pin the media root and photo parent before the lock file is opened
     * (see gallery_restore): the lock opens relative to the pinned root,
     * and the staged write below keeps the pinned parent fd until reset,
     * resolving every temp/rename/unlink leaf inside it. */
    if (guard.present && !gallery_card_guard_token_matches(guard.token)) {
        reply(c,409,"{\"ok\":false,\"err\":\"media card changed or unverifiable\",\"code\":\"card_mismatch\"}");return;
    }
    int pinned_root_fd=-1,pinned_dir_fd=-1;
    if (guard.present && !gallery_guard_pin_dirs(&guard,path,&pinned_root_fd,&pinned_dir_fd)) {
        fprintf(stderr,"NX_REMOTE_GALLERY upload card guard pin failed\n");
        reply(c,409,"{\"ok\":false,\"err\":\"media card changed or unverifiable\",\"code\":\"card_mismatch\"}");return;
    }
    int lock=guard.present?nx_media_edit_lock_at(pinned_root_fd):nx_media_edit_lock(media_root);
    if (pinned_root_fd>=0) { close(pinned_root_fd);pinned_root_fd=-1; }
    if (lock<0) {
        if (pinned_dir_fd>=0) close(pinned_dir_fd);
        reply(c,409,"{\"ok\":false,\"err\":\"media editing unavailable or busy\"}");return;
    }
    /* Start the staged write: slices run on MG_EV_POLL so the event loop keeps
     * serving other requests; the original is never touched until the final
     * rename. An existing valid backup is kept (same rule as before). */
    if (upload_stage_state.stage) {
        close(lock);
        if (pinned_dir_fd>=0) close(pinned_dir_fd);
        reply(c,409,"{\"ok\":false,\"err\":\"another upload is being written\"}");return;
    }
    int available=pinned_dir_fd>=0?nx_media_backup_available_at(pinned_dir_fd,gallery_leaf_of(backup))
                                  :nx_media_backup_available(backup);
    struct stat original_state;
    int stated=pinned_dir_fd>=0?gallery_stat_leaf_at(pinned_dir_fd,gallery_leaf_of(path),&original_state)
                               :stat(path,&original_state);
    if (available<0 || stated || !S_ISREG(original_state.st_mode)) {
        close(lock);
        if (pinned_dir_fd>=0) close(pinned_dir_fd);
        reply(c,500,"{\"ok\":false,\"err\":\"upload failed; original preserved\"}");return;
    }
    struct upload_stage *s=&upload_stage_state;
    memset(s,0,sizeof *s);
    s->src_fd=s->dst_fd=s->fd=-1;
    s->dir_fd=pinned_dir_fd;pinned_dir_fd=-1;  /* stage owns the pin from here; reset closes it */
    s->c=c;s->edit_lock=lock;s->mode=original_state.st_mode&0777;
    s->card_guard=guard.present;
    if (guard.present) snprintf(s->card_token,sizeof s->card_token,"%s",guard.token);
    snprintf(s->path,sizeof s->path,"%s",path);
    snprintf(s->backup,sizeof s->backup,"%s",backup);
    s->body_len=h->body.len;
    s->stage_started=now_ms();
    /* Re-prove immediately before the first creation of this stage
     * (backup temp here, upload temp in the replace slices): a swap since
     * the receipt check aborts here; bound creations are pinned-dir
     * relative regardless. */
    if (s->card_guard && !gallery_card_guard_token_matches(s->card_token)) {
        upload_stage_reset();
        reply(c,409,"{\"ok\":false,\"err\":\"media card changed or unverifiable\",\"code\":\"card_mismatch\"}");return;
    }
    if (available) {
        s->stage=2;
        int dirfsync=0;
        if (s->dir_fd>=0) {
            dirfsync=!fsync(s->dir_fd);
        } else {
            char parent[PATH_MAX];
            const char *slash=strrchr(backup,'/');
            if (slash && (size_t)(slash-backup)<sizeof parent) {
                memcpy(parent,backup,(size_t)(slash-backup));parent[slash-backup]=0;
                int dir=open(parent,O_RDONLY|O_DIRECTORY);
                if (dir>=0) { dirfsync=!fsync(dir);close(dir); }
            }
        }
        if (!dirfsync) {
            upload_stage_reset();
            reply(c,500,"{\"ok\":false,\"err\":\"upload failed; original preserved\"}");return;
        }
    } else {
        s->stage=1;
        if (s->dir_fd>=0) {
            /* Source and backup temp both resolve inside the pinned parent. */
            s->src_fd=openat(s->dir_fd,gallery_leaf_of(path),O_RDONLY|O_NOFOLLOW|O_CLOEXEC|O_NONBLOCK);
            struct stat source_state;
            int source_bad=s->src_fd<0||fstat(s->src_fd,&source_state)||!S_ISREG(source_state.st_mode);
            s->dst_fd=(!source_bad)?nx_media_temp_open_at(s->dir_fd,gallery_leaf_of(backup),".copy-",s->mode,
                                                         s->backup_temp_leaf,sizeof s->backup_temp_leaf):-1;
            if (s->dst_fd<0) {
                fprintf(stderr,"NX_REMOTE_UPLOAD write stage=preserve-open errno=%d\n",errno);
                upload_stage_reset();
                reply(c,500,"{\"ok\":false,\"err\":\"upload failed; original preserved\"}");return;
            }
        } else {
            s->src_fd=open(path,O_RDONLY|O_NOFOLLOW|O_NONBLOCK);
            struct stat source_state;
            int source_bad=s->src_fd<0||fstat(s->src_fd,&source_state)||!S_ISREG(source_state.st_mode);
            snprintf(s->backup_temp,sizeof s->backup_temp,"%s.copy-XXXXXX",backup);
            s->dst_fd=(!source_bad)?mkstemp(s->backup_temp):-1;
            if (s->dst_fd<0 || fchmod(s->dst_fd,s->mode)) {
                fprintf(stderr,"NX_REMOTE_UPLOAD write stage=preserve-open errno=%d\n",errno);
                upload_stage_reset();
                reply(c,500,"{\"ok\":false,\"err\":\"upload failed; original preserved\"}");return;
            }
        }
    }
    /* Copy any request bytes that share the packet with the body's tail. They
     * are older than anything that arrives during the staged write, so the
     * dispatch prepends them. The 1 MiB bound keeps a pipelined 24 MiB body
     * from doubling the receive footprint; such a request is refused with a
     * visible status and the connection closes. */
    size_t buffered=c->recv_mbuf.len;
    size_t header_len=(size_t)(h->body.p-c->recv_mbuf.buf);
    size_t tail_len=buffered>(header_len+h->body.len)?buffered-(header_len+h->body.len):0;
    if (tail_len>NX_UPLOAD_TAIL_MAX || (tail_len && upload_tail_conn)) {
        int too_large=tail_len>NX_UPLOAD_TAIL_MAX;
        upload_stage_reset();
        fprintf(stderr,"NX_REMOTE_UPLOAD reject stage=%s bytes=%zu active=%d\n",
                too_large?"tail-overflow":"tail-busy",tail_len,upload_sessions_active);
        reply(c,too_large?413:409,too_large?
              "{\"ok\":false,\"err\":\"pipelined request too large after the upload body\"}":
              "{\"ok\":false,\"err\":\"previous pipelined request still pending\"}");
        c->flags|=MG_F_SEND_AND_CLOSE;return;
    }
    if (tail_len) {
        upload_tail=(unsigned char *)malloc(tail_len);
        if (!upload_tail) {
            upload_stage_reset();
            reply(c,500,"{\"ok\":false,\"err\":\"upload failed; original preserved\"}");
            c->flags|=MG_F_SEND_AND_CLOSE;return;
        }
        memcpy(upload_tail,c->recv_mbuf.buf+header_len+h->body.len,tail_len);
        upload_tail_len=tail_len;upload_tail_conn=c;
        fprintf(stderr,"NX_REMOTE_UPLOAD tail captured bytes=%zu\n",tail_len);
    }
    /* Take explicit ownership of the body: pinned mongoose removes the whole
     * parsed message (header+body) from recv_mbuf right after this handler
     * returns (mg_http_handler2 -> mbuf_remove(io, hm->message.len)), which
     * would discard or reshuffle a body left in the connection buffer once
     * pipelined or trailing bytes arrive. Steal the allocation instead: the
     * body already sits at offset 0 after the header removal, the connection
     * gets a fresh empty mbuf, and the stage frees it at reset. The
     * per-upload bound stays NX_UPLOAD_MAX_BYTES with no extra copy. */
    mbuf_remove(&c->recv_mbuf,header_len);
    s->body_buf=(unsigned char *)c->recv_mbuf.buf;
    s->body_cap=c->recv_mbuf.size;
    c->recv_mbuf.buf=NULL;c->recv_mbuf.len=0;c->recv_mbuf.size=0;
    fprintf(stderr,"NX_REMOTE_UPLOAD write stage=begin bytes=%zu preserve=%d\n",s->body_len,s->stage==1);
}

#include "status_values.h"
#include "body_status_runtime.h"
static void nx_camera_status_reply(struct mg_connection *c,int refresh_temperature) {
    nx_body_cache_init();
    /* Temperature refresh must not fork an unrelated counter read: the
     * kick below only starts one when none was ever sampled or the
     * cache has expired. */
    if (refresh_temperature) nx_body_sample_temperature_bounded();
    nx_body_pref_kick();
    struct nx_body_status fresh;
    nx_body_sample(&fresh,NULL,NULL,NULL,NULL,NULL);
    nx_body_sample_voltage_now(&fresh,NULL);
    char shutter[32],release[32],capacity_raw[32],temperature[32],dsp_temperature[32],voltage[32];
    nx_body_append_cached_number(shutter,sizeof shutter,nx_body_cache.shutter_count,
        (nx_body_cache.valid_mask&NX_BODY_VALID_SHUTTER_COUNT)!=0);
    nx_body_append_cached_number(release,sizeof release,nx_body_cache.capture_release_count,
        (nx_body_cache.valid_mask&NX_BODY_VALID_CAPTURE_RELEASE_COUNT)!=0);
    nx_body_append_cached_number(capacity_raw,sizeof capacity_raw,fresh.battery_capacity_raw,
        (fresh.valid_mask&NX_BODY_VALID_BATTERY_CAPACITY_RAW)!=0);
    nx_body_append_cached_number(temperature,sizeof temperature,nx_body_cache.temperature_c,
        (nx_body_cache.valid_mask&NX_BODY_VALID_TEMPERATURE)!=0);
    nx_body_append_cached_number(dsp_temperature,sizeof dsp_temperature,nx_body_cache.dsp_temperature_c,
        (nx_body_cache.valid_mask&NX_BODY_VALID_DSP_TEMPERATURE)!=0);
    nx_body_append_cached_number(voltage,sizeof voltage,fresh.voltage_mv,
        (fresh.valid_mask&NX_BODY_VALID_VOLTAGE)!=0);
    /* Upstream refreshes this cache through its input listener. This
     * backend uses XTest instead, so each status query rereads the dial.
     * The original fields keep their names, order and meanings; the body
     * fields are appended so older clients are unaffected. */
    set_dial_mode(MODE_UNKNOWN);
    char json[1024];
    /* body_counters_pending tells the client a first/expired counter
     * sample is still running in the background, so one bounded re-read
     * can pick up this round's values instead of showing the empty
     * cache. Once the sampler finishes it drops to false even when the
     * counters stayed unknown, so clients stop. */
    const char *counters_pending=nx_body_counters_pending()?"true":"false";
    snprintf(json,sizeof json,"{\"battery_charging\":%s,\"battery_percent\":%d,\"battery_level\":%d,\"drive\":\"%s\",\"mode\":\"%s\",\"hevc\":\"%s\",\"cameras\":[],\"shutter_count\":%s,\"capture_release_count\":%s,\"battery_capacity_raw\":%s,\"battery_capacity_raw_unit\":\"unknown\",\"temperature_c\":%s,\"dsp_temperature_c\":%s,\"voltage_mv\":%s,\"body_counters_pending\":%s}",
        camera_charging_json(),get_battery_percent(),camera_battery_level(),get_dial_drive_string(),camera_mode_string(),get_hevc_state_string(),
        shutter,release,capacity_raw,temperature,dsp_temperature,voltage,counters_pending);
    reply(c,200,json);
}
#include "quickshare.h"
#include "panel_shortcut.h"
#include "custom_key.h"
#include "wifi_key.h"
#include "menu_key.h"
#include "rec_key.h"
#include "exposure.h"
#include "dial.h"
#include "looks.h"
#include "recipe.h"
#include "system_time.h"
#include "mod_manager.h"
#include "diagnostics.h"
#include "media_io.h"
#include "usb_storage.h"
static int nx_media_card_token_for_mount(int mount_id,char *out,size_t capacity) {
    if (mount_id<=0) return 0;
    unsigned long long h=1469598103934665603ULL;
    h=nx_media_fp_mix(h,"nx-media-card-v2",16);
    h=nx_media_fp_u64(h,nx_media_session_salt());
    h=nx_media_fp_u64(h,(unsigned long long)mount_id);
    if (snprintf(out,capacity,"f:%016llx",h)>=(int)capacity) return 0;
    return 1;
}

static int nx_media_current_mount_id(void) {
    /* Fresh read-only mountinfo parse on each call, never the USB worker's
     * sample (up to its 1000 ms interval stale): a card swapped just
     * before the request must not be answered with the previous mount's
     * token. No sysfs is touched here; the worker keeps owning USB
     * backing/cable/mode sampling and the media pause. Returns 0 when no
     * non-root mount covers media_root or the parse is uncertain. */
    return usb_storage_live_mount_id();
}
static void nx_media_watch_check_mount(void) {
    int mount_id=nx_media_current_mount_id();
    if (mount_id>0) {
        /* Any generation change hands the watch over, including 0 -> known:
         * watches, event counters and closed records accumulated while the
         * mount generation was unknown belong to no vouchable session and
         * must not be carried under the first known token (it may be a
         * different card than the one present while unknown). Clearing
         * only on change keeps a stable known mount from reinstalling the
         * watch every round; the else branch likewise clears the known ->
         * unknown transition only once, so a stable unknown keeps its
         * watch across rounds. */
        if (media_watch_mount_id!=mount_id) {
            nx_media_watch_clear();
            gp_clear();
        }
        media_watch_mount_id=mount_id;
    } else if (media_watch_mount_id) {
        /* Card gone (or mount generation unknowable): drop the previous
         * mount's watches and closed records instead of letting them
         * outlive their card. */
        nx_media_watch_clear();
        gp_clear();
        media_watch_mount_id=0;
    }
}
#include "discovery.h"
/* Busy gate for writing the clock: an exposure/recipe bridge task, a staged
 * or in-flight card upload, or a real capture in progress. The capture half
 * reuses the existing read-only photo-liveview idle check from
 * custom_key_context.h (recording byte, run bit 0x200, stable re-read), so
 * a burst or a movie recording refuses instead of racing the shot. When no
 * stock context can be opened (firmware without the verified accessor
 * layout) only the task flags apply, preserving the previous behaviour. */
static int nx_system_time_camera_busy(void) {
    if (ex_task.active || rp_task.active || upload_stage_state.stage || upload_sessions_active) return 1;
    struct custom_key_context context;
    int opened=custom_key_context_open(&context);
    int idle=opened && custom_key_context_ready_capture_idle(&context);
    custom_key_context_close(&context);
    return opened && !idle;
}
/* POST /api/v1/system/time. Auth is forced by the handler gate even when
 * the global HTTP-auth switch is off (see http_auth.h). Busy camera work
 * (see nx_system_time_camera_busy) refuses the setting instead of
 * racing it. The target wall time is the phone's (epoch+offset), read back
 * through the camera's own zone via mktime/localtime -- no shell, no
 * assumed camera timezone. */
static void nx_system_time_request(struct mg_connection *c,struct http_message *h) {
    if (mg_vcmp(&h->method,"POST")) { reply(c,405,"{\"error\":\"system_time_method_not_allowed\"}");return; }
    if (nx_system_time_camera_busy()) {
        reply(c,409,"{\"error\":\"system_time_busy\"}");return;
    }
    struct nx_system_time_request req;
    int parsed=nx_system_time_parse(h->body.p,h->body.len,&req);
    if (parsed==NX_SYSTEM_TIME_PARSE_RANGE) { reply(c,422,"{\"error\":\"system_time_out_of_range\"}");return; }
    if (parsed) { reply(c,400,"{\"error\":\"system_time_invalid_body\"}");return; }
    struct tm wall;time_t target;
    if (nx_system_time_compute(req.epoch_seconds,req.utc_offset_minutes,&wall,&target)) {
        reply(c,422,"{\"error\":\"system_time_wallclock_unrepresentable\"}");return;
    }
    struct timeval value;value.tv_sec=target;value.tv_usec=0;
    if (settimeofday(&value,NULL)<0) {
        fprintf(stderr,"NX_REMOTE_TIME settimeofday errno=%d\n",errno);
        reply(c,500,"{\"error\":\"system_time_set_failed\"}");return;
    }
    struct timeval now;gettimeofday(&now,NULL);
    struct tm local;
    char wall_text[80],readback_text[80]="";
    nx_system_time_format_wall(&wall,wall_text,sizeof wall_text);
    long long camera_offset_seconds=0;
    int reads_back=localtime_r(&now.tv_sec,&local)!=NULL;
    if (reads_back) {
        nx_system_time_format_wall(&local,readback_text,sizeof readback_text);
        camera_offset_seconds=(long long)local.tm_gmtoff;
    }
    long long drift=(long long)now.tv_sec-(long long)target;
    int verified=reads_back && drift>=0 && drift<=1 &&
        nx_system_time_fields_equal(&wall,&local);
    if (!verified && reads_back && drift==1) {
        /* One-second tick between set and readback: wall fields are the
         * target plus that second, which the readback string shows. */
        time_t expected_epoch=target+1;struct tm expected;
        if (localtime_r(&expected_epoch,&expected) &&
            nx_system_time_fields_equal(&expected,&local)) verified=1;
    }
    char body[512];
    snprintf(body,sizeof body,"{\"ok\":%s,%s\"epochSeconds\":%lld,"
        "\"readbackEpochSeconds\":%lld,\"utcOffsetMinutes\":%lld,"
        "\"cameraUtcOffsetSeconds\":%lld,\"wallclock\":\"%s\",\"targetWallclock\":\"%s\"}",
        verified?"true":"false",
        verified?"":"\"error\":\"system_time_verify_failed\",",
        (long long)target,(long long)now.tv_sec,req.utc_offset_minutes,
        camera_offset_seconds,readback_text,wall_text);
    reply(c,verified?200:500,body);
}
static int connection_token(const struct mg_str *header,const char *token) {
    if (!header) return 0;
    size_t start=0,length=strlen(token);
    while (start<header->len) {
        size_t end=start;
        while (end<header->len && header->p[end]!=',') end++;
        size_t first=start,last=end;
        while (first<last && isspace((unsigned char)header->p[first])) first++;
        while (last>first && isspace((unsigned char)header->p[last-1])) last--;
        if (last-first==length && !strncasecmp(header->p+first,token,length)) return 1;
        start=end+1;
    }
    return 0;
}
static void handler(struct mg_connection *c,int event,void *data) {
    if (trace_http && trace_http_events<32 &&
        (event==MG_EV_ACCEPT || event==MG_EV_RECV || event==MG_EV_SEND || event==MG_EV_HTTP_REQUEST || event==MG_EV_CLOSE)) {
        fprintf(stderr,"NX_REMOTE_HTTP event=%d socket=%d received=%lu pending=%lu\n",
                event,(int)c->sock,(unsigned long)c->recv_mbuf.len,(unsigned long)c->send_mbuf.len);
        trace_http_events++;
    }
    if (event==MG_EV_CLOSE) {
        if (c->flags&MG_F_USER_5) { c->flags&=~MG_F_USER_5;if(media_transfers_active>0)media_transfers_active--; }
        mjpeg_release(c);ex_closed(c);rp_closed(c);xw_closed(c);upload_closed(c);return;
    }
    if (event==MG_EV_TIMER) {
        if (c->user_data) {
            mjpeg_tick(c);
            if (!(c->flags&MG_F_CLOSE_IMMEDIATELY)) mg_set_timer(c,mg_time()+0.033);
        }
        return;
    }
    /* Early receive decision from the request header, before any body byte
     * of an oversized or chunked upload is buffered. */
    if (event==MG_EV_RECV) upload_gate(c);
    /* Staged upload write: bounded slices between polls keep the event loop
     * serving other requests while the card write is in progress. */
    if (event==MG_EV_POLL && media_paused) media_io_poll(c->mgr);
    if (event==MG_EV_POLL && upload_stage_state.stage) upload_stage_poll(c);
    /* Do not close when an asynchronous request has not produced a response.
     * SEND runs after bytes leave the buffer; Mongoose refills file transfers
     * before invoking this handler, so streaming files also finish normally. */
    if (event==MG_EV_SEND && (c->flags&MG_F_USER_5) && data && *(const int *)data>0)
        media_power.last_progress_ms=now_ms(); /* send progress feeds the lease stall check */
    if (event==MG_EV_SEND && (c->flags&MG_F_USER_1) && !c->send_mbuf.len) {
        c->flags|=MG_F_SEND_AND_CLOSE;
    }
    /* The upload's receive slot is held from its accepted header until the
     * response has fully left, or the connection dies mid-body. */
    if (event==MG_EV_SEND && (c->flags&MG_F_USER_3) && !c->send_mbuf.len) {
        c->flags&=~MG_F_USER_6;
        upload_release(c);
        /* Requests that shared the packet with the body wait until the slot
         * is free, so the second upload cannot bypass the busy accounting. */
        if (!(c->flags&MG_F_USER_1)) upload_tail_dispatch(c);
        /* Then anything that arrived later on this connection, in order. */
        if (!(c->flags&MG_F_USER_1)) defer_flush(c);
    }
    if (event!=MG_EV_HTTP_REQUEST) return;
    if (c->flags&MG_F_USER_4) return; /* rejected at receive time, including close-time callbacks */
    if (xw_pending(c)) { c->flags|=MG_F_CLOSE_IMMEDIATELY;return; }
    /* One file stream per connection: this Mongoose version overwrites its
     * FILE on a second pipelined request without closing the previous one. */
    if (c->flags&MG_F_USER_2) { c->flags|=MG_F_CLOSE_IMMEDIATELY;return; }
    struct http_message *h=data;
    if(!nx_auth_request(c,h)){c->flags|=MG_F_SEND_AND_CLOSE;return;}
    if (defer_request(c,h)) return;
    const struct mg_str *connection=mg_get_http_header(h,"Connection");
    if (connection_token(connection,"close") ||
        (mg_vcmp(&h->proto,"HTTP/1.1") && !connection_token(connection,"keep-alive"))) c->flags|=MG_F_USER_1;
    char uri[2048];
    if (h->uri.len>=sizeof uri || mg_url_decode(h->uri.p,h->uri.len,uri,sizeof uri,0)<0) { reply(c,400,"{\"error\":\"invalid URI\"}");return; }
    if (!strcmp(uri,"/liveview.mjpg")) { mjpeg_request(c,h);return; }
    usb_storage_poll(1);media_io_poll(c->mgr);
    if (!strncmp(uri,"/api/v1/media/",14)) { media_io_request(c,h,uri);return; }
    if (!strcmp(uri,"/api/v1/storage/status")) { usb_storage_request(c,h);return; }
    if (media_paused && !media_io_allowed(uri)) {
        reply(c,503,"{\"error\":\"media access paused\",\"code\":\"media_paused\"}");return;
    }
    /* Recipe batches and the existing nonblocking controls share one HTTP
     * execution slot. Catalogue reads are independent of camera mutations. */
    if (rp_task.active && (!strncmp(uri,"/api/v1/exposure/",17) ||
        (!strncmp(uri,"/api/v1/color/",14) && strcmp(uri,"/api/v1/color/recipes")))) {
        reply(c,409,"{\"error\":\"原生配方控制任务正在运行\"}");return;
    }
    if (!strcmp(uri,"/api/v1/health")) {
        reply(c,200,nx_auth_report_enabled()?"{\"ok\":true,\"service\":\"nx300m-remote\",\"http_auth\":true}":
                  nx_auth_pairing_required()?"{\"ok\":true,\"service\":\"nx300m-remote\",\"http_auth\":false,\"pairing_required\":true}":
                  "{\"ok\":true,\"service\":\"nx300m-remote\",\"http_auth\":false}");
    } else if (!strcmp(uri,"/api/v1/auth/status")) {
        reply(c,200,nx_auth_report_enabled()?"{\"http_auth\":true}":
                  nx_auth_pairing_required()?"{\"http_auth\":false,\"pairing_required\":true}":
                  "{\"http_auth\":false}");
    } else if (!strcmp(uri,"/api/v1/camera/info")) {
        /* Capability checks must not open the source card without a live hook. */
        int lut_ready=lk_ready(),recipe_ready=rp_ready(NULL);
        int lut_available=lut_ready && lk_library_available();
        int recipe_available=recipe_ready && rp_library_available();
        int pw_ready=ex_ready(3,NULL);
        int exposure_ready=ex_ready(0,NULL);
        int exposure_writable=exposure_ready && !ex_read_only(exposure_ready);
        nx_discovery_refresh(now_ms());
        char mac_json[20]="null",instance_json[44]="null";
        if (nx_discovery.mac[0]) snprintf(mac_json,sizeof mac_json,"\"%s\"",nx_discovery.mac);
        if (nx_discovery.instance[0]) snprintf(instance_json,sizeof instance_json,"\"%s\"",nx_discovery.instance);
        char custom_json[768],menu_json[768],wifi_json[512],rec_json[768];custom_key_status(custom_json,sizeof custom_json);menu_key_status(menu_json,sizeof menu_json);wifi_key_status(wifi_json,sizeof wifi_json);rec_key_status(rec_json,sizeof rec_json);
        char json[8192];snprintf(json,sizeof json,"{\"service_revision\":\"20261031-fn-evdev\",\"http_auth\":%s,\"pairing_required\":%s,\"model\":\"%s\",\"fw_ver\":\"%s\",\"mac_address\":%s,\"instance_id\":%s,\"media_paused\":%s,\"capabilities\":{\"osd\":true,\"osd_overlay\":true,\"input\":true,\"gallery\":true,\"gallery_preview\":true,\"gallery_writeback\":true,\"gallery_original_backup\":true,\"screen_mirroring\":true,\"sensor_liveview\":false,\"liveview\":false,\"liveview_mjpg\":true,\"lcd\":false,\"lcd_control\":false,\"silent_shutter\":false,\"key_input\":true,\"keep_alive\":true,\"time_sync\":true,\"body_status\":true,\"quickshare_native\":%s,\"exposure_status\":%s,\"iso_controls\":%s,\"shutter_limit\":%s,\"color_style\":%s,\"chroma_style\":%s,\"contrast_style\":%s,\"sharpness_style\":%s,\"source_rgb_style\":%s,\"picture_wizard\":%s,\"dial_lock\":%s,\"looks\":%s,\"looks_import\":true,\"media_changes\":true,\"lut_selection\":%s,\"recipes\":%s,\"recipe_style\":%s},\"osd\":{\"width\":800,\"height\":480,\"block_width\":80,\"block_height\":40},\"screen_source\":\"%s\",\"video_source\":\"%s\",\"custom_key\":%s,\"wifi_key\":%s,\"menu_key\":%s,\"rec_key\":%s,\"x11\":{\"background_enabled\":%s,\"helper_running\":%s,\"held_input\":%s}}",nx_auth_report_enabled()?"true":"false",nx_auth_pairing_required()?"true":"false",get_nx_model_name(),get_nx_model_version(),mac_json,instance_json,media_paused?"true":"false",qs_available()?"true":"false",exposure_ready?"true":"false",exposure_writable?"true":"false",ex_ready(1,NULL)?"true":"false",ex_ready(2,NULL)?"true":"false",ex_ready(4,NULL)?"true":"false",ex_ready(5,NULL)?"true":"false",ex_ready(6,NULL)?"true":"false",ex_ready(7,NULL)?"true":"false",pw_ready?"true":"false",pw_ready?"true":"false",lut_available?"true":"false",lut_ready?"true":"false",recipe_available?"true":"false",recipe_ready?"true":"false",lcd_screen_source(),lcd_video_source(),custom_json,wifi_json,menu_json,rec_json,panel_shortcut_allowed()?"true":"false",xw.pid && !xw.retiring?"true":"false",xw_has_held()?"true":"false");reply(c,200,json);
    } else if (!strcmp(uri,"/api/v1/mods/status")) mm_request(c,h,0);
    else if (!strcmp(uri,"/api/v1/panel/entry")) {
        if (mg_vcmp(&h->method,"GET")) reply(c,405,"{\"error\":\"GET required\"}");
        else { char json[768];fn_key_status(json,sizeof json);reply(c,200,json); }
    }
    else if (!strcmp(uri,"/api/v1/diagnostics")) diagnostic_request(c,h);
    else if (!strcmp(uri,"/api/v1/network/status")) nx_discovery_status(c,h,media_paused);
    else if (!strcmp(uri,"/api/v1/mods/install-plan")) mm_request(c,h,1);
    else if (!strcmp(uri,"/api/v1/camera/status")) nx_camera_status_reply(c,0);
    else if (!strcmp(uri,"/api/v1/camera/status/refresh-temperature")) {
        if (mg_vcmp(&h->method,"POST")) reply(c,405,"{\"error\":\"temperature refresh requires POST\"}");
        else nx_camera_status_reply(c,1);
    } else if (!strcmp(uri,"/api/v1/input/inject")) inject(c,h);
    else if (!strcmp(uri,"/api/v1/input/inject_keep_alive")) { input_alive=now_ms();reply(c,200,"{\"ok\":true}"); }
    else if (!strcmp(uri,"/api/v1/osd/get")) osd(c,h);
    else if (!strncmp(uri,"/api/v1/quickshare/",19)) qs_request(c,h,uri);
    else if (!strcmp(uri,"/api/v1/exposure/iso")) ex_request(c,h,0);
    else if (!strcmp(uri,"/api/v1/exposure/shutter")) ex_request(c,h,1);
    else if (!strcmp(uri,"/api/v1/color/recipes")) rp_request(c,h,1);
    else if (!strcmp(uri,"/api/v1/color/recipe")) rp_request(c,h,0);
    else if (!strcmp(uri,"/api/v1/color/rgb")) ex_request(c,h,2);
    else if (!strcmp(uri,"/api/v1/color/chroma")) ex_request(c,h,4);
    else if (!strcmp(uri,"/api/v1/color/contrast")) ex_request(c,h,5);
    else if (!strcmp(uri,"/api/v1/color/source-rgb")) ex_request(c,h,7);
    else if (!strcmp(uri,"/api/v1/color/sharpness")) ex_request(c,h,6);
    else if (!strcmp(uri,"/api/v1/color/picture-wizard")) ex_request(c,h,3);
    else if (!strcmp(uri,"/api/v1/controls/dial-lock")) dl_request(c,h);
    else if (!strcmp(uri,"/api/v1/looks")) lk_request(c,h,0);
    else if (!strcmp(uri,"/api/v1/looks/select")) lk_request(c,h,1);
    else if (!strcmp(uri,"/api/v1/looks/stock")) lk_request(c,h,2);
    else if (!strcmp(uri,"/api/v1/looks/order")) lk_request(c,h,3);
    else if (!strcmp(uri,"/api/v1/looks/rename")) lk_request(c,h,4);
    else if (!strcmp(uri,"/api/v1/looks/delete")) lk_request(c,h,5);
    else if (!strcmp(uri,"/api/v1/looks/tune")) lk_request(c,h,6);
    else if (!strcmp(uri,"/api/v1/looks/baseline")) lk_baseline_request(c,h);
    else if (!strcmp(uri,"/api/v1/looks/import")) lk_import_request(c,h);
    else if (!strcmp(uri,"/api/v1/system/time")) nx_system_time_request(c,h);
    else if (!strcmp(uri,"/api/v1/gallery/preview")) gallery_preview(c,h);
    else if (!strcmp(uri,"/api/v1/gallery/original")) gallery_original(c,h);
    else if (!strcmp(uri,"/api/v1/gallery/upload")) { c->flags&=~MG_F_USER_6;gallery_upload(c,h); }
    else if (!strcmp(uri,"/api/v1/gallery/upload/capabilities")) gallery_upload_capabilities(c,h);
    else if (!strcmp(uri,"/api/v1/gallery/edit-status")) gallery_edit_status(c,h);
    else if (!strcmp(uri,"/api/v1/gallery/restore")) gallery_restore(c,h);
    else if (!strcmp(uri,"/api/v1/media-changes")) media_changes(c,h);
    else if (!strcmp(uri,"/cgi-bin/dirlist")) dirlist(c,h);
    else if (!strncmp(uri,"/DCIM/",6)) serve_media(c,h,uri+6);
    else if (!strncmp(uri,"/api/",5) || !strncmp(uri,"/cgi-bin/",9)) reply(c,501,"{\"error\":\"capability not connected\"}");
    else mg_serve_http(c,h,assets);
}
int main(int argc,char **argv) {
    close_inherited_fds();
    if(argc==3&&!strcmp(argv[1],"--http-auth"))return nx_auth_configure(argv[2]);
    /* Initialize the card log before anything can fail: an X11 or media
     * failure must still leave evidence, and the log records whether the
     * environment variable reached this process at all. */
    fn_log_init();
    fn_log("daemon start pid=%ld listen_env=%s", (long)getpid(),
        getenv("NX_REMOTE_LISTEN")?getenv("NX_REMOTE_LISTEN"):"(unset)");
    const char *listen="127.0.0.1:8781",*web="/mod/remote/web_root";media_root="/mnt/mmc/DCIM";
    for (int i=1;i<argc;i++) {
        if (!strcmp(argv[i],"--listen") && i+1<argc) listen=argv[++i];
        else if (!strcmp(argv[i],"--web-root") && i+1<argc) web=argv[++i];
        else if (!strcmp(argv[i],"--media-root") && i+1<argc) media_root=argv[++i];
        else if (!strcmp(argv[i],"--quickshare-binary") && i+1<argc) qs_binary=argv[++i];
        else if (!strcmp(argv[i],"--quickshare-runner") && i+1<argc) qs_runner=argv[++i];
        else return 2;
    }
    trace_http=getenv("NX_REMOTE_TRACE_HTTP") && !strcmp(getenv("NX_REMOTE_TRACE_HTTP"),"1");
    signal(SIGPIPE,SIG_IGN);signal(SIGINT,stop);signal(SIGTERM,stop);signal(SIGCHLD,SIG_DFL);
    signal(SIGHUP,nx_auth_hup);
    nx_http_auth_in_daemon=1;
    if(!nx_auth_load())fputs("NX_REMOTE_AUTH invalid configuration; private routes locked\n",stderr);
    /* +19 starved multi-megabyte downloads behind the stock camera app on the
     * single-core SoC. +5 still yields to focus/shutter work without letting a
     * streaming transfer stall. NX_REMOTE_NICE overrides for diagnosis. */
    {int nice_value=5;const char *nice_env=getenv("NX_REMOTE_NICE");
     if(nice_env&&*nice_env){char *end;long v=strtol(nice_env,&end,10);
         if(!*end&&v>=0&&v<=19)nice_value=(int)v;}
     setpriority(PRIO_PROCESS,0,nice_value);}
    nx_model_init();
    if (!xw_init()) { fputs("NX REMOTE: X worker memory unavailable\n",stderr);fn_log_exit("xw-init");return 3; }
    panel_shortcut_init();
    struct mg_mgr manager;mg_mgr_init(&manager,NULL);
    assets.document_root=web;assets.enable_directory_listing="no";
    if (!media_io_init(web)) {
        fputs("NX REMOTE: invalid RAM media-pause state\n",stderr);fn_log_exit("media-io-init");
        mg_mgr_free(&manager);xw_shutdown();return 5;
    }
    usb_storage_init();media_io_poll(&manager);
    struct mg_connection *server=mg_bind(&manager,listen,handler);
    if (!server) { usb_storage_shutdown();mg_mgr_free(&manager);xw_shutdown();fn_log_exit("http-bind");return 4; }
    mg_set_protocol_http_websocket(server);
    /* Accepted connections inherit this receive bound; upload_gate refuses
     * oversized or chunked uploads long before it is reached, and it stops
     * reads from a stalled or malicious sender at a fixed ceiling. */
    server->recv_mbuf_limit=NX_RECV_LIMIT_BYTES;
    nx_discovery_init(server->sock,get_nx_model_name(),get_nx_model_version());
    nx_manual_lens_exif_init();
    fprintf(stderr,"NX_REMOTE_READY model=%s version=%s listen=%s media=%s source=stock-LCD-and-X11\n",get_nx_model_name(),get_nx_model_version(),listen,media_root);
    custom_key_init();
    wifi_key_init();
    menu_key_init();
    rec_key_init();
    input_alive=now_ms();
    /* The supervisor creates "starting" before fork. Publish only after the
     * HTTP listener and key helpers are initialized; readers still verify the
     * exact daemon identity before accepting this RAM-only notification. */
    struct nx_perf_tuning tuning;
    nx_perf_load(&tuning,nx_lut_data_root());
    int result=0;
    if (publish_ready()<0) { perror("NX REMOTE: readiness notification");stopping=1;result=6; }
    unsigned int traced_polls=0;
    long long last_slow_poll_ms=0;
    while (!stopping) {
        if(nx_http_auth_reload){nx_http_auth_reload=0;if(!nx_auth_load())fputs("NX_REMOTE_AUTH reload failed; private routes locked\n",stderr);}
        int trace_poll=trace_http && traced_polls<3;
        if (trace_poll) fprintf(stderr,"NX_REMOTE_HTTP poll_begin=%u\n",traced_polls);
        /* The idle 50 ms wait is also the only backpressure for the passive
         * evdev/X helpers: their socketpairs and the X worker result socket
         * are drained, and the panel PID is reaped, by polls after
         * mg_mgr_poll; no eventfd/self-pipe wakes it early. Lengthening it
         * would delay key reports, X capture completion, the 1.5 s X deadline,
         * the 5 s input watchdog and the 1 s discovery refresh. Keep 50 ms
         * until a wakeup channel and on-device latency measurements exist. */
        int poll_ms = upload_stage_state.stage || media_transfers_active ?
            NX_UPLOAD_SLICE_INTERVAL_MS : (mjpeg_active_count > 0 ? 16 : 50);
        mg_mgr_poll(&manager, poll_ms);
        if (trace_poll) { fprintf(stderr,"NX_REMOTE_HTTP poll_end=%u\n",traced_polls);traced_polls++; }
        /* Keep input, active transfers and pause handling on the fast path. */
        long long poll_now=now_ms();
        ex_poll();rp_poll();
        if (media_paused) media_io_poll(&manager);
        xw_poll();xw_input_watchdog();panel_shortcut_poll();custom_key_poll();wifi_key_poll();menu_key_poll();rec_key_poll();
        if (!last_slow_poll_ms || poll_now-last_slow_poll_ms>=tuning.remote_housekeeping_ms) {
            last_slow_poll_ms=poll_now;
            media_power_poll();qs_poll();nx_body_poll();usb_storage_poll(0);
            if (!media_paused) media_io_poll(&manager);
            nx_media_watch_poll();nx_manual_lens_exif_poll(media_root, media_paused, nx_media_current_mount_id);nx_discovery_poll(media_paused);
        }
    }
    usb_storage_shutdown();custom_key_shutdown();wifi_key_shutdown();menu_key_shutdown();rec_key_shutdown();ex_release();if (rp_task.active) rp_release();qs_shutdown();gp_clear();nv12_jpeg_encoder_free(&mjpeg_encoder);free(mjpeg_scratch);mjpeg_scratch=NULL;mjpeg_scratch_cap=0;media_power_shutdown();nx_manual_lens_exif_shutdown();mg_mgr_free(&manager);xw_shutdown();return result;
}
