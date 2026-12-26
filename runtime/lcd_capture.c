/* Read-only observer of accepted NX300M LCD video submissions. This module
 * never replaces a driver ioctl, a DMA completion, or a display interrupt.
 * Build against the ARM EABI, with the stock glibc 2.13 resolved at runtime. */
typedef unsigned int u32;
typedef unsigned short u16;
typedef unsigned long long u64;
extern void *dlsym(void *, const char *);
extern int *__errno_location(void);
extern int open(const char *, int, ...), close(int), pipe(int *);
extern int fcntl(int, int, long);
extern int read(int, void *, u32), write(int, const void *, u32);
struct lcd_iovec { const unsigned char *base; u32 len; };
extern int writev(int, const struct lcd_iovec *, int);
extern int readlink(const char *, char *, u32), strcmp(const char *, const char *);
extern int snprintf(char *, u32, const char *, ...);
extern int rename(const char *, const char *), unlink(const char *);
extern int link(const char *, const char *);
extern int ftruncate(int, long);
extern int getpid(void);
extern int __fxstat64(int, int, void *);
extern char *getenv(const char *);
extern void *mmap64(void *, u32, int, int, int, u64);
extern int munmap(void *, u32);
extern int sched_yield(void);

#include "lcd_capture_readers.h"

struct lcd_video {
    u32 window,on,format,bit,address_mode;
    u16 stride,padding;
    u32 width,height,x,display_width,y,display_height,y0,y1,c0,c1;
};
struct lcd_window { struct lcd_video video; u32 configured,visible,ring_size,irq,submitted,completed,failed; };
struct lcd_state { u32 magic,version,sequence,reserved; struct lcd_window windows[4]; };
typedef char video_abi_check[sizeof(struct lcd_video)==64 ? 1 : -1];
typedef char state_abi_check[sizeof(struct lcd_state)==384 ? 1 : -1];
typedef char readers_abi_check[sizeof(struct nx_lcd_readers)==80 ? 1 : -1];
static struct lcd_state state = { .magic=0x434c584eU, .version=1, .reserved=1 };
static volatile int capture_lock;
static int (*original_ioctl)(int, u32, void *);

static int write_all(int fd, const void *data, u32 bytes) {
    const unsigned char *p=data;
    while (bytes) {
        int n=write(fd,p,bytes);
        if (n<0 && *__errno_location()==4) continue;
        if (n<=0) return -1;
        bytes-=(u32)n; p+=n;
    }
    return 0;
}

/* A private pipe uses the existing kernel copy_from_user path. A successful
 * driver call does not guarantee the argument is still readable afterwards.
 * Never memcpy/dereference application pointers in the observer. The pipe is
 * kept across observations (one write + read instead of pipe()/close() pair
 * per call); failure paths reset it so no partial record can leak forward. */
static int copy_pipe[2]={-1,-1};
static int copy_argument(void *target, const void *source, u32 bytes) {
    if (copy_pipe[0]<0) {
        int fds[2];
        if (pipe(fds)<0) return -1;
        fcntl(fds[0],2,1); /* F_SETFD / FD_CLOEXEC */
        fcntl(fds[1],2,1);
        copy_pipe[0]=fds[0]; copy_pipe[1]=fds[1];
    }
    const unsigned char *input=source;
    unsigned char *output=target;
    u32 written=0;
    while (written<bytes) {
        int n=write(copy_pipe[1],input+written,bytes-written);
        if (n<0 && *__errno_location()==4) continue;
        if (n<=0) break;
        written+=(u32)n;
    }
    int ok=written==bytes;
    u32 done=0;
    while (ok && done<bytes) {
        int n=read(copy_pipe[0],output+done,bytes-done);
        if (n<0 && *__errno_location()==4) continue;
        if (n<=0) { ok=0; break; }
        done+=(u32)n;
    }
    if (!ok) {
        close(copy_pipe[0]); close(copy_pipe[1]);
        copy_pipe[0]=copy_pipe[1]=-1;
        return -1;
    }
    return 0;
}

/* Legacy ARM stat64 layout returned by stock glibc __fxstat64 (104 bytes,
 * 32-bit time). Read fields by offset to avoid depending on any header. */
static u32 stat_u32(const unsigned char *p) {
    return (u32)p[0] | ((u32)p[1]<<8) | ((u32)p[2]<<16) | ((u32)p[3]<<24);
}
static u64 stat_u64(const unsigned char *p) {
    return (u64)stat_u32(p) | ((u64)stat_u32(p+4)<<32);
}
struct fb0_identity {
    u64 dev, ino, rdev;
    u32 mode, nlink;
    int valid;
};
static struct fb0_identity fb0_identity;
static int is_fb0_path(int fd) {
    char path[48],target[80];
    if (fd<0) return 0;
    snprintf(path,sizeof path,"/proc/self/fd/%d",fd);
    int length=readlink(path,target,sizeof target-1);
    if (length<0) return 0;
    target[length]=0;
    return !strcmp(target,"/dev/fb0");
}
/* Called under capture_lock right before the original ioctl. One stock
 * fstat per watched ioctl identifies the open file (dup shares the identity;
 * close/reuse changes inode/rdev/mode). readlink runs only when the identity
 * is new or changes, never on the per-frame steady path. */
static int is_lcd(int fd) {
    if (fd<0) return 0;
    struct { unsigned char bytes[104]; } st;
    if (__fxstat64(3,fd,st.bytes)) return 0;
    u64 dev=stat_u64(st.bytes);
    u32 __st_ino=stat_u32(st.bytes+12);
    u32 mode=stat_u32(st.bytes+16);
    u32 nlink=stat_u32(st.bytes+20);
    u64 rdev=stat_u64(st.bytes+32);
    u64 ino=stat_u64(st.bytes+96);
    if (!ino) ino=(u64)__st_ino;
    if (fb0_identity.valid && fb0_identity.dev==dev && fb0_identity.ino==ino &&
        fb0_identity.rdev==rdev && fb0_identity.mode==mode && fb0_identity.nlink==nlink)
        return 1;
    if (!is_fb0_path(fd)) return 0;
    fb0_identity.dev=dev; fb0_identity.ino=ino; fb0_identity.rdev=rdev;
    fb0_identity.mode=mode; fb0_identity.nlink=nlink; fb0_identity.valid=1;
    return 1;
}

/* Both state and image files are replaced atomically. Publishing odd before
 * the image rename prevents existing readers from mixing two generations. */
static int publish_state(void) {
    static const unsigned char zeros[4096-sizeof(struct lcd_state)];
    const char *temp="/var/run/nx300m-lcd-state.bin.capture.tmp";
    int fd=open(temp,0101|01000|02000000,0600);
    if (fd<0) return -1;
    int result=write_all(fd,&state,sizeof state);
    if (!result) result=write_all(fd,zeros,sizeof zeros);
    if (close(fd)<0) result=-1;
    if (!result) result=rename(temp,"/var/run/nx300m-lcd-state.bin");
    if (result) unlink(temp);
    return result;
}

/* On-demand subscription state. A launcher-provided environment variable opts
 * the process into lease-gated export; standalone probes and
 * tools/run_stock.py --lcd-capture keep the eager path. Without a valid reader
 * mailbox the observer also fails open to eager export. */
static int gate_state=-1;          /* -1 uninitialised, 0 eager, 1 lease-gated */
static int active_mode=1;          /* last applied branch (gated mode) */
static struct nx_lcd_readers *reader_map;
static int (*clock_monotonic_next)(int, void *);
static void subscription_init(void);
static void gate_step(void);
static void clear_completed_state(void);

static int mono_ms(u32 *out) {
    if (!clock_monotonic_next) return -1;
    struct { long sec, nsec; } ts={0,0};
    if (clock_monotonic_next(1 /*CLOCK_MONOTONIC*/,&ts)) return -1;
    if (ts.sec<0 || ts.nsec<0 || ts.nsec>=1000000000L) return -1;
    *out=(u32)((u64)ts.sec*1000ULL+(u32)ts.nsec/1000000U);
    return 0;
}
static int readers_active(u32 now) {
    struct nx_lcd_readers *r=reader_map;
    if (!r) return 1; /* mailbox lost: fail open */
    for (u32 i=0;i<NX_LCD_READERS_SLOTS;i++) {
        u32 owner=__atomic_load_n(&r->slot[i].owner,__ATOMIC_ACQUIRE);
        if (!owner) continue;
        u32 heartbeat=__atomic_load_n(&r->slot[i].heartbeat,__ATOMIC_ACQUIRE);
        if ((u32)(now-heartbeat)<=NX_LCD_READER_TTL_MS) return 1;
    }
    return 0;
}
static void subscription_init(void) {
    gate_state=0; active_mode=1;
    char *enabled=getenv("NX300M_LCD_SUBSCRIBE");
    if (!enabled || !enabled[0] || !strcmp(enabled,"0")) return;
    clock_monotonic_next=(int (*)(int,void *))dlsym((void *)0,"clock_gettime");
    if (!clock_monotonic_next) return;
    int fd=open(NX_LCD_READERS_PATH,2|0400000|02000000,0); /* O_RDWR|O_NOFOLLOW|O_CLOEXEC */
    if (fd<0) {
        char temporary[128];
        snprintf(temporary,sizeof temporary,"%s.tmp.%d",NX_LCD_READERS_PATH,getpid());
        unlink(temporary);
        int created=open(temporary,2|0100|0200|0400000|02000000,0600);
        if (created<0) return;
        struct nx_lcd_readers initial;
        unsigned char *bytes=(unsigned char *)&initial;
        for (u32 i=0;i<sizeof initial;i++) bytes[i]=0;
        initial.magic=NX_LCD_READERS_MAGIC;
        initial.version=NX_LCD_READERS_VERSION;
        initial.slots=NX_LCD_READERS_SLOTS;
        int ok=!ftruncate(created,(long)sizeof initial);
        if (ok && write_all(created,&initial,sizeof initial)) ok=0;
        if (close(created)<0) ok=0;
        if (ok && link(temporary,NX_LCD_READERS_PATH) && *__errno_location()!=17) ok=0;
        unlink(temporary);
        if (!ok) return;
        fd=open(NX_LCD_READERS_PATH,2|0400000|02000000,0);
        if (fd<0) return;
    }
    if (ftruncate(fd,(long)sizeof(struct nx_lcd_readers))) { close(fd); return; }
    void *mapping=mmap64(0,sizeof(struct nx_lcd_readers),1,1,fd,0);
    close(fd);
    if (mapping==(void *)-1) return;
    struct nx_lcd_readers *r=mapping;
    if (r->magic!=NX_LCD_READERS_MAGIC || r->version!=NX_LCD_READERS_VERSION ||
        r->slots!=NX_LCD_READERS_SLOTS) { munmap(mapping,sizeof *r); return; }
    reader_map=r;
    gate_state=1;
    active_mode=0;
}
static void gate_step(void) {
    if (gate_state!=1) return;
    u32 now=0;
    if (mono_ms(&now)) { gate_state=0; active_mode=1; return; } /* clock lost: eager */
    int want=readers_active(now);
    if (want && !active_mode) active_mode=1;
    else if (!want && active_mode) {
        active_mode=0;
        clear_completed_state();
    }
}
/* Invalidate exported frames once when entering the idle branch so a later
 * reader can never mistake a retained .yuv file for a fresh frame. */
static void clear_completed_state(void) {
    int changed=0;
    for (u32 i=0;i<4;i++) {
        if (state.windows[i].completed) { state.windows[i].completed=0; changed=1; }
    }
    if (!changed) return;
    state.sequence|=1U;
    publish_state();
    __sync_synchronize();
    state.sequence++;
    publish_state();
}

static int validate_video(const struct lcd_video *v) {
    u32 pitch=v->stride/2;
    if (v->window>3 || v->on>1 || v->format>1 || v->bit || v->address_mode>1 ||
        !v->width || !v->height || v->width>8192 || v->height>8192 ||
        ((v->width|v->height)&1) || (v->stride&7) || pitch<v->width ||
        v->display_width!=v->width || v->display_height!=v->height ||
        (u64)v->y0+pitch!=v->y1 || (u64)v->c0+pitch!=v->c1) return -1;
    return 0;
}

struct plane { const unsigned char *data; void *mapping; u32 length; };
static int map_plane(struct plane *plane, int fd, u32 address, u32 bytes, u32 base, u32 size) {
    if (!address || !bytes || (u64)address+bytes>0x100000000ULL) return -1;
    if (fd<0) { plane->data=(void *)address; return 0; }
    if (address<base || (u64)address+bytes>(u64)base+size) return -1;
    u32 start=address&~4095U,delta=address-start;
    u64 mapping_end=((u64)address+bytes+4095)&~4095ULL;
    if (start<base || mapping_end>(u64)base+size) return -1;
    if ((u64)delta+bytes>0xffffffffULL) return -1;
    plane->length=delta+bytes;
    plane->mapping=mmap64(0,plane->length,1,1,fd,(u64)start);
    if (plane->mapping==(void *)-1) { plane->mapping=0; return -1; }
    plane->data=(const unsigned char *)plane->mapping+delta;
    return 0;
}

static int write_plane(int fd,const unsigned char *data,u32 width,u32 pitch,u32 rows) {
    if (pitch==width) return write_all(fd,data,width*rows);
    /* Omit pitch padding without copying or dereferencing device memory. */
    struct lcd_iovec batch[64];
    for (u32 row=0;row<rows;) {
        u32 count=rows-row;
        if (count>64) count=64;
        for (u32 i=0;i<count;i++) {
            batch[i].base=data+(row+i)*pitch;
            batch[i].len=width;
        }
        u32 first=0;
        while (first<count) {
            int n=writev(fd,batch+first,count-first);
            if (n<0 && *__errno_location()==4) continue;
            if (n<=0) return -1;
            u32 used=(u32)n;
            while (first<count && used>=batch[first].len) {
                used-=batch[first].len;
                ++first;
            }
            if (used) {
                batch[first].base+=used;
                batch[first].len-=used;
            }
        }
        row+=count;
    }
    return 0;
}

static int export_video(const struct lcd_video *v, char *temporary, char *target) {
    if (validate_video(v)) return -1;
    u32 pitch=v->stride/2;
    u32 chroma_rows=v->height/(v->format==0 ? 2 : 1);
    u32 ybytes=(v->height-1)*pitch+v->width;
    u32 cbytes=(chroma_rows-1)*pitch+v->width;
    int sma=-1,output=-1,result=-1;
    u32 base=0,size=0;
    struct plane yp={0},cp={0};
    if (v->address_mode==1) {
        /* Stock sma_mmap honors O_SYNC by using pgprot_noncached. */
        sma=open("/dev/d4_sma",02000000|04010000,0);
        if (sma<0 || original_ioctl(sma,0x80047304U,&base)<0 ||
            original_ioctl(sma,0x80047301U,&size)<0 || !base || !size ||
            (u64)base+size>0x100000000ULL) goto done;
    }
    if (map_plane(&yp,sma,v->y0,ybytes,base,size) ||
        map_plane(&cp,sma,v->c0,cbytes,base,size)) goto done;
    snprintf(temporary,96,"/var/run/nx300m-lcd-video-%u.yuv.capture.tmp",v->window);
    snprintf(target,96,"/var/run/nx300m-lcd-video-%u.yuv",v->window);
    output=open(temporary,0101|01000|02000000,0600);
    if (output<0) goto done;
    result=write_all(output,v,sizeof *v);
    if (!result) result=write_plane(output,yp.data,v->width,pitch,v->height);
    if (!result) result=write_plane(output,cp.data,v->width,pitch,chroma_rows);
done:
    if (output>=0 && close(output)<0) result=-1;
    if (yp.mapping) munmap(yp.mapping,yp.length);
    if (cp.mapping) munmap(cp.mapping,cp.length);
    if (sma>=0) close(sma);
    if (result && *temporary) unlink(temporary);
    return result;
}

static void observe(u32 request, void *arg, int accepted, int idle) {
    union { struct lcd_video video; u32 words[16]; } input;
    u32 bytes=request==0x40407406U ? 64 : request==0x40207407U ? 32 : 8;
    if (copy_argument(&input,arg,bytes) || input.words[0]>3) {
        /* An accepted but unreadable descriptor cannot be attributed to a
         * particular plane. Invalidate exports rather than show stale data. */
        if (accepted) {
            for (u32 i=0;i<4;i++) { state.windows[i].completed=0; state.windows[i].failed++; }
            state.sequence=(state.sequence+2)&~1U;
            publish_state();
        }
        return;
    }
    struct lcd_window *w=&state.windows[input.words[0]];
    char temporary[96]={0},target[96]={0};
    int image=0;
    if (request==0x40407406U || request==0x40207407U) {
        w->submitted++;
        w->completed=0;
        if (accepted && request==0x40407406U) {
            w->video=input.video;
            w->configured=1;
            w->visible=input.video.on==1;
        } else if (accepted && w->configured) {
            w->video.address_mode=input.words[1];
            w->video.y0=input.words[2]; w->video.y1=input.words[3];
            w->video.c0=input.words[4]; w->video.c1=input.words[5];
        }
        if (accepted && w->configured) {
            if (idle) {
                /* No subscriber: validate the descriptor without touching
                 * /dev/d4_sma or publishing pixels. */
                if (validate_video(&w->video)) w->failed++;
            } else if (!export_video(&w->video,temporary,target)) image=1;
            else w->failed++;
        } else w->failed++;
    } else if (accepted && input.words[1]<=1) {
        w->visible=input.words[1];
        w->video.on=input.words[1];
    }
    state.sequence|=1U;
    int odd_published=!publish_state();
    if (image) {
        if (odd_published && !rename(temporary,target)) w->completed=1;
        else { w->failed++; unlink(temporary); }
    }
    __sync_synchronize();
    state.sequence++;
    publish_state();
}

/* libc's variadic entry receives the optional argument in r2. A fixed three
 * register EABI entry forwards it without va_arg, including argumentless
 * requests. All unrelated requests go straight to the original libc entry. */
int ioctl(int fd, u32 request, void *argument) {
    int previous_errno=*__errno_location();
    if (!original_ioctl) original_ioctl=dlsym((void *)-1,"ioctl");
    if (!original_ioctl) { *__errno_location()=38; return -1; }
    int candidate=request==0x40407406U || request==0x40207407U || request==0x40087405U;
    if (!candidate) {
        *__errno_location()=previous_errno;
        return original_ioctl(fd,request,argument);
    }
    while (__sync_lock_test_and_set(&capture_lock,1)) sched_yield();
    *__errno_location()=previous_errno;
    if (!is_lcd(fd)) {
        __sync_lock_release(&capture_lock);
        *__errno_location()=previous_errno;
        return original_ioctl(fd,request,argument);
    }
    if (gate_state<0) subscription_init();
    *__errno_location()=previous_errno;
    int result=original_ioctl(fd,request,argument);
    int original_errno=*__errno_location();
    int skip=result<0 && original_errno==9 /*EBADF*/ && !is_lcd(fd);
    if (!skip) {
        if (gate_state==1) gate_step();
        int idle=gate_state==1 && !active_mode;
        /* Hot path when nobody subscribed: the accepted per-frame VID_ADDRESS
         * is dropped before the pipe copy, D4 mapping and YUV/state publish.
         * Rare VID_SET/WINDOW_ONOFF and every rejected submission still go
         * through observe() so configuration, visibility and failure counters
         * keep their original meaning. Boundary: a still screen that submits
         * one final VID_ADDRESS and then stops would lose that frame, so
         * production launchers keep the eager path until a refresh contract
         * exists. */
        if (!(idle && result>=0 && request==0x40207407U))
            observe(request,argument,result>=0,idle);
    }
    __sync_lock_release(&capture_lock);
    *__errno_location()=original_errno;
    return result;
}
