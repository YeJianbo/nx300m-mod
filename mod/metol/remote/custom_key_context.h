#ifndef NX_CUSTOM_KEY_CONTEXT_H
#define NX_CUSTOM_KEY_CONTEXT_H
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/* Stock glibc 2.13 exports the versioned stat64 ABI. The modern cross-build
 * headers otherwise emit a reference to a plain stat symbol it does not have. */
extern int __xstat64(int,const char *,struct stat64 *);
static int custom_key_context_stat(const char *path,struct stat64 *value) {
    return __xstat64(3,path,value);
}

/* Generated from the stock 1.15 ELF by tools/generate_custom_key_context.py.
 * Validate the complete accessors before interpreting their fixed data layout. */
/* BEGIN STOCK ACCESSORS */
/* _ZN18CAPPGUIApplication11getInstanceEv */
static const unsigned char custom_key_bytes_0[]={0x18,0x48,0x2d,0xe9,0x0c,0xb0,0x8d,0xe2,0x54,0x3c,0x09,0xe3,0x4c,0x30,0x40,0xe3,0x00,0x30,0x93,0xe5,0x01,0x30,0x03,0xe2,0x00,0x00,0x53,0xe3,0x18,0x00,0x00,0x1a,0x54,0x0c,0x09,0xe3,0x4c,0x00,0x40,0xe3,0x00,0xd6,0xfd,0xeb,0x00,0x30,0xa0,0xe1,0x00,0x00,0x53,0xe3,0x00,0x30,0xa0,0x03,0x01,0x30,0xa0,0x13,0x73,0x30,0xef,0xe6,0x00,0x00,0x53,0xe3,0x0e,0x00,0x00,0x0a,0x00,0x40,0xa0,0xe3,0x5c,0x0c,0x09,0xe3,0x4c,0x00,0x40,0xe3,0x7b,0xff,0xff,0xeb,0x54,0x0c,0x09,0xe3,0x4c,0x00,0x40,0xe3,0xbd,0xd7,0xfd,0xeb,0x20,0x38,0x05,0xe3,0x0f,0x30,0x40,0xe3,0x5c,0x0c,0x09,0xe3,0x4c,0x00,0x40,0xe3,0x03,0x10,0xa0,0xe1,0xac,0x22,0x09,0xe3,0x29,0x20,0x40,0xe3,0x28,0xda,0xfd,0xeb,0x5c,0x3c,0x09,0xe3,0x4c,0x30,0x40,0xe3,0x03,0x00,0xa0,0xe1,0x18,0x88,0xbd,0xe8,0x00,0x00,0x54,0xe3,0x02,0x00,0x00,0x1a,0x54,0x0c,0x09,0xe3,0x4c,0x00,0x40,0xe3,0x6b,0xd6,0xfd,0xeb,0xf2,0xdb,0xfd,0xeb};
/* _ZN19CAPPGUIPreviewState11getInstanceEv */
static const unsigned char custom_key_bytes_1[]={0x18,0x48,0x2d,0xe9,0x0c,0xb0,0x8d,0xe2,0x00,0x3f,0x09,0xe3,0x4c,0x30,0x40,0xe3,0x00,0x30,0x93,0xe5,0x01,0x30,0x03,0xe2,0x00,0x00,0x53,0xe3,0x18,0x00,0x00,0x1a,0x00,0x0f,0x09,0xe3,0x4c,0x00,0x40,0xe3,0x37,0xc8,0xfd,0xeb,0x00,0x30,0xa0,0xe1,0x00,0x00,0x53,0xe3,0x00,0x30,0xa0,0x03,0x01,0x30,0xa0,0x13,0x73,0x30,0xef,0xe6,0x00,0x00,0x53,0xe3,0x0e,0x00,0x00,0x0a,0x00,0x40,0xa0,0xe3,0x04,0x0f,0x09,0xe3,0x4c,0x00,0x40,0xe3,0xfd,0x06,0x00,0xeb,0x00,0x0f,0x09,0xe3,0x4c,0x00,0x40,0xe3,0xf4,0xc9,0xfd,0xeb,0x78,0x3c,0x0a,0xe3,0x0f,0x30,0x40,0xe3,0x04,0x0f,0x09,0xe3,0x4c,0x00,0x40,0xe3,0x03,0x10,0xa0,0xe1,0xac,0x22,0x09,0xe3,0x29,0x20,0x40,0xe3,0x5f,0xcc,0xfd,0xeb,0x04,0x3f,0x09,0xe3,0x4c,0x30,0x40,0xe3,0x03,0x00,0xa0,0xe1,0x18,0x88,0xbd,0xe8,0x00,0x00,0x54,0xe3,0x02,0x00,0x00,0x1a,0x00,0x0f,0x09,0xe3,0x4c,0x00,0x40,0xe3,0xa2,0xc8,0xfd,0xeb,0x29,0xce,0xfd,0xeb};
/* _ZNK16CSAFStateMachine15getCurrentStateEv */
static const unsigned char custom_key_bytes_2[]={0x04,0xb0,0x2d,0xe5,0x00,0xb0,0x8d,0xe2,0x0c,0xd0,0x4d,0xe2,0x08,0x00,0x0b,0xe5,0x08,0x30,0x1b,0xe5,0x08,0x30,0x93,0xe5,0x03,0x00,0xa0,0xe1,0x00,0xd0,0x8b,0xe2,0x00,0x08,0xbd,0xe8,0x1e,0xff,0x2f,0xe1};
/* _Z20Ui_Get_Cap_Run_Statev */
static const unsigned char custom_key_bytes_3[]={0x00,0x48,0x2d,0xe9,0x04,0xb0,0x8d,0xe2,0x03,0x00,0xa0,0xe3,0x0c,0x02,0x00,0xeb,0x00,0x30,0xa0,0xe1,0x00,0x30,0x93,0xe5,0x03,0x00,0xa0,0xe1,0x00,0x88,0xbd,0xe8};
/* _ZN20CAPPGUIPlaybackState11getInstanceEv */
static const unsigned char custom_key_bytes_4[]={0x18,0x48,0x2d,0xe9,0x0c,0xb0,0x8d,0xe2,0xec,0x30,0x0a,0xe3,0x4d,0x30,0x40,0xe3,0x00,0x30,0x93,0xe5,0x01,0x30,0x03,0xe2,0x00,0x00,0x53,0xe3,0x18,0x00,0x00,0x1a,0xec,0x00,0x0a,0xe3,0x4d,0x00,0x40,0xe3,0x1d,0x8f,0xfd,0xeb,0x00,0x30,0xa0,0xe1,0x00,0x00,0x53,0xe3,0x00,0x30,0xa0,0x03,0x01,0x30,0xa0,0x13,0x73,0x30,0xef,0xe6,0x00,0x00,0x53,0xe3,0x0e,0x00,0x00,0x0a,0x00,0x40,0xa0,0xe3,0xf0,0x00,0x0a,0xe3,0x4d,0x00,0x40,0xe3,0xca,0x04,0x00,0xeb,0xec,0x00,0x0a,0xe3,0x4d,0x00,0x40,0xe3,0xda,0x90,0xfd,0xeb,0x14,0x38,0x08,0xe3,0x10,0x30,0x40,0xe3,0xf0,0x00,0x0a,0xe3,0x4d,0x00,0x40,0xe3,0x03,0x10,0xa0,0xe1,0xac,0x22,0x09,0xe3,0x29,0x20,0x40,0xe3,0x45,0x93,0xfd,0xeb,0xf0,0x30,0x0a,0xe3,0x4d,0x30,0x40,0xe3,0x03,0x00,0xa0,0xe1,0x18,0x88,0xbd,0xe8,0x00,0x00,0x54,0xe3,0x02,0x00,0x00,0x1a,0xec,0x00,0x0a,0xe3,0x4d,0x00,0x40,0xe3,0x88,0x8f,0xfd,0xeb,0x0f,0x95,0xfd,0xeb};
struct custom_key_stock_entry { uint32_t address;size_t size;const unsigned char *bytes; };
static const struct custom_key_stock_entry custom_key_stock[]={{0xf58c8,sizeof custom_key_bytes_0,custom_key_bytes_0},{0xf8fec,sizeof custom_key_bytes_1,custom_key_bytes_1},{0x85e04,sizeof custom_key_bytes_2,custom_key_bytes_2},{0x1bbc54,sizeof custom_key_bytes_3,custom_key_bytes_3},{0x107454,sizeof custom_key_bytes_4,custom_key_bytes_4}};
/* END STOCK ACCESSORS */

/* Monitor-only identity cache lifetime. Gesture dispatch, binding changes and
 * failure checks call custom_key_context_identity() directly. */
#define NX_CUSTOM_KEY_IDENTITY_TTL_MS 3000
enum { CKC_NONE,CKC_EXECUTABLE,CKC_PROC,CKC_COUNT,CKC_START,CKC_MEM,CKC_READ,CKC_ACCESSOR,CKC_IDENTITY };
struct custom_key_context {
    int pid,fd,failure,error;uint32_t failed_address;
    char start[32];dev_t device;ino_t inode;
    long long identity_at;unsigned int failure_count;
};
static int custom_key_context_fail(struct custom_key_context *context,int failure,int error,uint32_t address) {
    context->failure=failure;context->error=error;context->failed_address=address;
    context->failure_count++;context->identity_at=0;return 0;
}
static int custom_key_context_start(int pid,char value[32]) {
    char path[64],line[2048];snprintf(path,sizeof path,"/proc/%d/stat",pid);
    /* procfs supplies a single short stat record. Reject a partial read
     * rather than comparing a truncated process start time. */
    int fd=open(path,O_RDONLY|O_CLOEXEC);if(fd<0)return 0;
    ssize_t got;
    do got=read(fd,line,sizeof line-1);while(got<0&&errno==EINTR);
    close(fd);
    if(got<=0||line[got-1]!='\n')return 0;
    line[got]=0;
    char *p=strrchr(line,')');if(!p || p[1]!=' ' || p[2]=='Z')return 0;p+=2;
    for(int field=3;field<22;field++){p=strchr(p,' ');if(!p)return 0;p++;}
    size_t n=strcspn(p," \n");if(!n || n>=32)return 0;
    memcpy(value,p,n);value[n]=0;return 1;
}
static int custom_key_context_read(struct custom_key_context *context,uint32_t address,void *data,size_t size) {
    ssize_t got;
    do got=pread(context->fd,data,size,(off_t)address);while(got<0&&errno==EINTR);
    return got==(ssize_t)size || custom_key_context_fail(context,CKC_READ,got<0?errno:0,address);
}
static uint32_t custom_key_context_u32(const unsigned char *bytes) {
    return (uint32_t)bytes[0]|((uint32_t)bytes[1]<<8)|
        ((uint32_t)bytes[2]<<16)|((uint32_t)bytes[3]<<24);
}
/* 0x4c9c5c application and 0x4c9c64 state sit in one 16-byte stock slot; a
 * single pread covers the untouched word between them too. */
static int custom_key_context_read_application_state(struct custom_key_context *context,
        uint32_t *application,uint32_t *state) {
    unsigned char bytes[12];
    if(!custom_key_context_read(context,0x4c9c5c,bytes,sizeof bytes))return 0;
    *application=custom_key_context_u32(bytes);*state=custom_key_context_u32(bytes+8);return 1;
}
/* 0x4de4d4 UI state and 0x4de4d8 capture run state are contiguous. */
static int custom_key_context_read_ui_run(struct custom_key_context *context,uint32_t *ui,uint32_t *run) {
    unsigned char bytes[8];
    if(!custom_key_context_read(context,0x4de4d4,bytes,sizeof bytes))return 0;
    *ui=custom_key_context_u32(bytes);*run=custom_key_context_u32(bytes+4);return 1;
}
/* 0x4db3b4 DCF folder and 0x4db3b8 photo number are contiguous. */
static int custom_key_context_read_folder_number(struct custom_key_context *context,
        uint32_t *folder,uint32_t *number) {
    unsigned char bytes[8];
    if(!custom_key_context_read(context,0x4db3b4,bytes,sizeof bytes))return 0;
    *folder=custom_key_context_u32(bytes);*number=custom_key_context_u32(bytes+4);return 1;
}
static int custom_key_context_identity(struct custom_key_context *context) {
    char path[64],start[32];struct stat64 info;
    snprintf(path,sizeof path,"/proc/%d/exe",context->pid);
    if(custom_key_context_stat(path,&info))return custom_key_context_fail(context,CKC_IDENTITY,errno,0);
    if(info.st_dev!=context->device || info.st_ino!=context->inode)
        return custom_key_context_fail(context,CKC_IDENTITY,0,0);
    errno=0;
    if(!custom_key_context_start(context->pid,start) || strcmp(start,context->start))
        return custom_key_context_fail(context,CKC_IDENTITY,errno,0);
    return 1;
}
/* A successful fresh identity is reusable for a short interval only on idle
 * monitoring paths. Failures are never cached: custom_key_context_fail()
 * clears the timestamp, and callers that dispatch a gesture or react to a
 * binding change call the fresh check above. */
static int custom_key_context_identity_monitored(struct custom_key_context *context,
        long long now,long long ttl_ms) {
    if(context->identity_at>0 && now>=context->identity_at &&
       now-context->identity_at<ttl_ms)return 1;
    if(!custom_key_context_identity(context))return 0;
    context->identity_at=now;return 1;
}
static void custom_key_context_identity_reset(struct custom_key_context *context) {
    context->identity_at=0;
}
static void custom_key_context_close(struct custom_key_context *context) {
    if(context->fd>=0)close(context->fd);
    context->fd=-1;context->pid=0;context->identity_at=0;
}
static int custom_key_context_find(struct custom_key_context *context) {
    struct stat64 stock;memset(context,0,sizeof *context);context->fd=-1;
    if(custom_key_context_stat("/usr/bin/di-camera-app-nx300",&stock))return custom_key_context_fail(context,CKC_EXECUTABLE,errno,0);
    if(!S_ISREG(stock.st_mode))return custom_key_context_fail(context,CKC_EXECUTABLE,0,0);
    DIR *directory=opendir("/proc");if(!directory)return custom_key_context_fail(context,CKC_PROC,errno,0);
    struct dirent *entry;unsigned matches=0;
    char path[64]="/proc/";
    for(;;) {
        errno=0;entry=readdir(directory);
        if(!entry){
            int error=errno;closedir(directory);
            if(error)return custom_key_context_fail(context,CKC_PROC,error,0);
            break;
        }
        /* Keep procfs's decimal spelling. Only a matching executable needs
         * its PID converted to an integer, but still check the whole list. */
        const char *name=entry->d_name;
        if(name[0]<'1'||name[0]>'9')continue;
        size_t len=1;
        while(name[len]>='0'&&name[len]<='9')len++;
        if(name[len]||len>10||(len==1&&name[0]=='1'))continue;
        memcpy(path+6,name,len);
        memcpy(path+6+len,"/exe",sizeof "/exe");
        struct stat64 candidate;
        if(!custom_key_context_stat(path,&candidate) && candidate.st_dev==stock.st_dev && candidate.st_ino==stock.st_ino) {
            errno=0;long pid=strtol(name,NULL,10);
            if(errno==ERANGE||pid>INT_MAX)continue;
            context->pid=(int)pid;matches++;
        }
    }
    if(matches!=1)return custom_key_context_fail(context,CKC_COUNT,0,0);
    context->device=stock.st_dev;context->inode=stock.st_ino;
    errno=0;
    if(!custom_key_context_start(context->pid,context->start))return custom_key_context_fail(context,CKC_START,errno,0);
    return 1;
}
static int custom_key_context_open(struct custom_key_context *context) {
    if(!custom_key_context_find(context))return 0;
    char path[64];
    snprintf(path,sizeof path,"/proc/%d/mem",context->pid);
    context->fd=open(path,O_RDONLY|O_CLOEXEC);if(context->fd<0)return custom_key_context_fail(context,CKC_MEM,errno,0);
    unsigned char actual[256];
    for(unsigned i=0;i<sizeof custom_key_stock/sizeof custom_key_stock[0];i++) {
        const struct custom_key_stock_entry *expected=&custom_key_stock[i];
        if(expected->size>sizeof actual) {
            custom_key_context_fail(context,CKC_ACCESSOR,0,expected->address);custom_key_context_close(context);return 0;
        }
        if(!custom_key_context_read(context,expected->address,actual,expected->size)) {custom_key_context_close(context);return 0;}
        if(memcmp(actual,expected->bytes,expected->size)) {
            custom_key_context_fail(context,CKC_ACCESSOR,0,expected->address);custom_key_context_close(context);return 0;
        }
    }
    if(!custom_key_context_identity(context)){custom_key_context_close(context);return 0;}
    return 1;
}
/* The singleton application inherits CSAFStateMachine at offset zero. Its
 * getCurrentState reads [this+8]; never execute code in the camera process. */
static int custom_key_context_ready_identified(struct custom_key_context *context,int allow_playback) {
    uint32_t application,preview,state,again,run,ui=0,again_ui=0;
    return custom_key_context_read_application_state(context,&application,&state) &&
        application==0x24c0b8 &&
        /* Stock Playback is an inline singleton, returned directly by its
         * verified getInstance accessor. Keep capture/transition checks for
         * both states. Only a long press may enter the mod from the album;
         * a short press must retain the stock Delete action. */
        ((state==0x4c9f04 && custom_key_context_read(context,0x4c9f04,&preview,4) &&
            preview==0x24c838) || (allow_playback && state==0x4da0f0)) &&
        /* Capture UI state 10 is AF-point selection: its Custom key
         * (internal 12) is the stock centre-frame action, so the panel
         * grab must stand down there and forward the press to stock
         * instead of opening the panel over the selection UI (K02). */
        custom_key_context_read_ui_run(context,&ui,&run) && ui!=10 && !(run&0x200) &&
        custom_key_context_read(context,0x4c9c64,&again,4) && state==again &&
        custom_key_context_read(context,0x4de4d4,&again_ui,4) && ui==again_ui;
}
static int custom_key_context_ready(struct custom_key_context *context,int allow_playback) {
    return custom_key_context_identity(context) &&
        custom_key_context_ready_identified(context,allow_playback);
}
/* Movie-recording flag for the REC remap (K01): the stock byte behind
 * CAPPGUIPreviewView::IsRecordingStarted (m_bIsRecordingStarted at
 * 0x31f0b0 in the 1.15 ELF; StartMovieRecordMode stores 1 there, init
 * stores 0). While it reads nonzero the REC press must keep its stock
 * stop-recording meaning, so capture-idle requires it to be zero. An
 * unreadable byte fails closed (not idle), never as "not recording". */
static int custom_key_context_recording(struct custom_key_context *context,
                                        unsigned char *recording) {
    unsigned char value=0;
    if(!custom_key_context_read(context,0x31f0b0,&value,1))return 0;
    *recording=value;return 1;
}
/* Photo-liveview idle for REC remapping: ready(0) plus not recording,
 * with the app state re-read stable like ready(). Busy capture (run bit
 * 0x200), playback, menu transitions and an active movie recording all
 * fail, so the caller leaves those contexts to the stock REC action. */
static int custom_key_context_ready_capture_idle_identified(struct custom_key_context *context) {
    uint32_t application,preview,state,again,run,ui=0,again_ui=0;unsigned char recording=1;
    return custom_key_context_read_application_state(context,&application,&state) &&
        application==0x24c0b8 && state==0x4c9f04 &&
        custom_key_context_read(context,0x4c9f04,&preview,4) && preview==0x24c838 &&
        /* Liveview only (UI state 1): AF selection (10) and every other
         * capture sub-state keep the stock REC action untouched. */
        custom_key_context_read_ui_run(context,&ui,&run) && ui==1 && !(run&0x200) &&
        custom_key_context_recording(context,&recording) && !recording &&
        custom_key_context_read(context,0x4c9c64,&again,4) && state==again &&
        custom_key_context_read(context,0x4de4d4,&again_ui,4) && ui==again_ui;
}
static int custom_key_context_ready_capture_idle(struct custom_key_context *context) {
    return custom_key_context_identity(context) &&
        custom_key_context_ready_capture_idle_identified(context);
}
/* Stock 1.15 playback identity. 0x4de4d4 is UI_Get_State(2), the capture
 * UI state (mapper 0x1bc498 item 2); its value is stale across playback and
 * must not be used to prove a playback page (a real camera in playback had
 * ui=7 while the old ui==18 assumption rejected it). The verified
 * CAPPGUIPlaybackState singleton at 0x4da0f0 is the playback state; the
 * thumbnail grid, playback menu, photo edit and popup are separate state
 * objects (e.g. ThumbNailState 0x4d9fe8, PopupState 0x4c9bbc).
 *
 * Playback evidence (state + capture-not-busy, both reads stable) is enough
 * to open the SRW picker manually, but never proves a still photo: use
 * ready_playback_photo for that gate. Single-photo identity additionally
 * requires PB state 205 == 0 at 0x4de5c0 (protected/uploading sub-states
 * excluded), UI_Get_Value(502) at 0x4db294 in the still-image set (the
 * single-view OK handler @190bc4 sends 2/3 to Movie, 1/4/5/6/7 are still
 * images and 8 is empty), and in-range DCF folder/number globals at
 * 0x4db3b4/0x4db3b8. Every sample is double-read. */
static int custom_key_context_playback_values(uint32_t application,uint32_t state,
        uint32_t run,uint32_t again_state,uint32_t again_run) {
    return application==0x24c0b8 && state==0x4da0f0 && !(run&0x200) &&
        again_state==state && again_run==run;
}
static int custom_key_context_playback_photo_page_values(uint32_t application,uint32_t state,
        uint32_t run,uint32_t pb_state,uint32_t media_value,
        uint32_t again_state,uint32_t again_run,uint32_t again_pb_state,
        uint32_t again_media_value) {
    return custom_key_context_playback_values(application,state,run,again_state,again_run) &&
        pb_state==0 && (media_value==1||media_value==4||media_value==5||
                        media_value==6||media_value==7) &&
        again_pb_state==pb_state && again_media_value==media_value;
}
static int custom_key_context_playback_photo_id_values(uint32_t application,uint32_t state,
        uint32_t run,uint32_t pb_state,uint32_t media_value,
        uint32_t folder,uint32_t number,uint32_t again_state,uint32_t again_run,
        uint32_t again_pb_state,uint32_t again_media_value,uint32_t again_folder,
        uint32_t again_number) {
    return custom_key_context_playback_photo_page_values(application,state,run,pb_state,
            media_value,again_state,again_run,again_pb_state,again_media_value) &&
        folder>=1 && folder<=999 && number>=1 && number<=9999 &&
        again_folder==folder && again_number==number;
}
/* Reliable playback evidence without claiming a single photo or a locatable
 * image: a still image is excluded here only by the photo-page helper. */
static int custom_key_context_ready_playback_identified(struct custom_key_context *context) {
    uint32_t application=0,state=0,run=0,again_state=0,again_run=0;
    return custom_key_context_read_application_state(context,&application,&state) &&
        state==0x4da0f0 &&
        custom_key_context_read(context,0x4de4d8,&run,4) &&
        custom_key_context_read(context,0x4c9c64,&again_state,4) &&
        custom_key_context_read(context,0x4de4d8,&again_run,4) &&
        custom_key_context_playback_values(application,state,run,again_state,again_run);
}
static int custom_key_context_ready_playback(struct custom_key_context *context) {
    return custom_key_context_identity(context) &&
        custom_key_context_ready_playback_identified(context);
}
/* Playback still-photo page: excludes video (media 2/3), empty (8), protected
 * PB205!=0, liveview, thumbnail grid, menus, popup and photo edit. Folder/
 * number may be unreadable/invalid; callers then open the manual SRW list. */
static int custom_key_context_ready_playback_photo_identified(struct custom_key_context *context) {
    uint32_t application=0,state=0,run=0,pb_state=0,media_value=0;
    uint32_t again_state=0,again_run=0,again_pb_state=0,again_media_value=0;
    return custom_key_context_read_application_state(context,&application,&state) &&
        state==0x4da0f0 &&
        custom_key_context_read(context,0x4de4d8,&run,4) &&
        custom_key_context_read(context,0x4de5c0,&pb_state,4) &&
        custom_key_context_read(context,0x4db294,&media_value,4) &&
        custom_key_context_read(context,0x4c9c64,&again_state,4) &&
        custom_key_context_read(context,0x4de4d8,&again_run,4) &&
        custom_key_context_read(context,0x4de5c0,&again_pb_state,4) &&
        custom_key_context_read(context,0x4db294,&again_media_value,4) &&
        custom_key_context_playback_photo_page_values(application,state,run,pb_state,
            media_value,again_state,again_run,again_pb_state,again_media_value);
}
static int custom_key_context_ready_playback_photo(struct custom_key_context *context) {
    return custom_key_context_identity(context) &&
        custom_key_context_ready_playback_photo_identified(context);
}
/* Playback-photo check reporting the stable folder/number so a caller
 * can detect an image change during a hold
 * (page/current-image switch must not inherit a trigger earned on the
 * previous image). Outputs are written only on success. */
static int custom_key_context_sample_playback_photo_id_identified(struct custom_key_context *context,
        uint32_t *folder_out,uint32_t *number_out,uint32_t *state_out) {
    uint32_t application=0,state=0,run=0,pb_state=0,media_value=0;
    uint32_t folder=0,number=0,again_state=0,again_run=0,again_pb_state=0;
    uint32_t again_media_value=0,again_folder=0,again_number=0;
    /* Most polls occur during live view. Reject it before reading the
     * playback fields, keeping both full identity samples for a photo. */
    if(state_out)*state_out=0;
    if(!custom_key_context_read_application_state(context,&application,&state))return 0;
    if(state_out)*state_out=state;
    if(state!=0x4da0f0)return 0;
    int ready=
        custom_key_context_read(context,0x4de4d8,&run,4) &&
        custom_key_context_read(context,0x4de5c0,&pb_state,4) &&
        custom_key_context_read(context,0x4db294,&media_value,4) &&
        custom_key_context_read_folder_number(context,&folder,&number) &&
        custom_key_context_read(context,0x4c9c64,&again_state,4) &&
        custom_key_context_read(context,0x4de4d8,&again_run,4) &&
        custom_key_context_read(context,0x4de5c0,&again_pb_state,4) &&
        custom_key_context_read(context,0x4db294,&again_media_value,4) &&
        custom_key_context_read_folder_number(context,&again_folder,&again_number) &&
        custom_key_context_playback_photo_id_values(application,state,run,pb_state,
            media_value,folder,number,again_state,again_run,again_pb_state,
            again_media_value,again_folder,again_number);
    if(ready) {
        if(folder_out)*folder_out=folder;
        if(number_out)*number_out=number;
    }
    return ready;
}
static int custom_key_context_sample_playback_photo_id(struct custom_key_context *context,
        uint32_t *folder_out,uint32_t *number_out,uint32_t *state_out) {
    if(state_out)*state_out=0;
    return custom_key_context_identity(context) &&
        custom_key_context_sample_playback_photo_id_identified(context,folder_out,number_out,state_out);
}
static int custom_key_context_ready_playback_photo_id_identified(struct custom_key_context *context,
        uint32_t *folder_out,uint32_t *number_out) {
    return custom_key_context_sample_playback_photo_id_identified(context,folder_out,number_out,0);
}
static int custom_key_context_ready_playback_photo_id(struct custom_key_context *context,
        uint32_t *folder_out,uint32_t *number_out) {
    return custom_key_context_identity(context) &&
        custom_key_context_ready_playback_photo_id_identified(context,folder_out,number_out);
}
/* Distinguishes "readable stock context, definitely not a photo-single"
 * from "context could not be read at all" (camera process gone, identity
 * mismatch, short read). Callers that treat not-photo as a positive
 * decision (configured Fn-long dispatch) must require this, so an
 * unreadable camera falls back to stock instead of firing an action. */
static int custom_key_context_playback_readable_identified(struct custom_key_context *context) {
    uint32_t application=0,state=0,ui=0;
    return custom_key_context_read_application_state(context,&application,&state) &&
        application==0x24c0b8 &&
        custom_key_context_read(context,0x4de4d4,&ui,4);
}
static int custom_key_context_playback_readable(struct custom_key_context *context) {
    return custom_key_context_identity(context) &&
        custom_key_context_playback_readable_identified(context);
}
#endif
