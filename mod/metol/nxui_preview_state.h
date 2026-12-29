#ifndef NXUI_PREVIEW_STATE_H
#define NXUI_PREVIEW_STATE_H
#include "lut_tune.h"
#include "lut_choice_store.h"

enum { NX_PREVIEW_OFF, NX_PREVIEW_ON, NX_PREVIEW_WAIT, NX_PREVIEW_BUSY, NX_PREVIEW_FAILED, NX_PREVIEW_SUSPENDED };

/* The LUT choice on the card, read through the same dual-slot store as the
 * engine and boot. A record counts as applied only when it is a complete,
 * checksummed (or legacy) valid selection: missing, empty, truncated and
 * otherwise damaged records are all "not applied" — an empty file used to
 * read back as applied here. A valid Off record is a real choice and reads
 * as not applied. */
static int nx_preview_lut_applied(const char *data_root) {
    struct nx_lut_choice choice;
    if(!nx_lut_choice_read_root(data_root,&choice)||!choice.valid)return 0;
    return choice.off?0:1;
}

/* Only RAM acknowledgements mean enabled. A saved preference describes intent,
 * and the boot worker's lock distinguishes active restoration from a dead job.
 * LUT Off with the user's preview preference still on is a distinct state: the
 * preference is intact but the hardware path is suspended with the LUT. */
static int nx_preview_state_ex(const char *data_root,int *lut_applied_result) {
    int lut_applied=nx_preview_lut_applied(data_root);
    if(lut_applied_result)*lut_applied_result=lut_applied;
    char path[1024], service_state[1024], text[64]="";
    const char *state=getenv("NX_STATE_DIR");
    const char *base=getenv("NX300M_MFW_RAM_BASE");
    /* lut-panel.sh assigns NX_STATE_DIR to its private UI directory. Control
     * actions and boot share the RAM service state under the staging base. */
    if(base&&*base){
        if(snprintf(service_state,sizeof service_state,"%s/state",base)>=(int)sizeof service_state)return NX_PREVIEW_FAILED;
        state=service_state;
    }
    if(!state||!*state)state="/tmp/nx300m-mfw/state";
    if(snprintf(path,sizeof path,"%s/lut-boot.lock",state)>=(int)sizeof path)return NX_PREVIEW_FAILED;
    int fd=open(path,O_RDONLY|O_CLOEXEC|O_NOFOLLOW);
    if(fd>=0){
        int rc=flock(fd,LOCK_SH|LOCK_NB),err=errno;
        close(fd);
        if(rc<0&&(err==EWOULDBLOCK||err==EAGAIN))return NX_PREVIEW_BUSY;
    }
    FILE *f=fopen("/var/run/nx300m-preview-backend","r");
    if(f){if(!fgets(text,sizeof text,f))text[0]=0;fclose(f);}
    if(!strcmp(text,"smartfilter\n")||!strcmp(text,"smartfilter"))return NX_PREVIEW_ON;
    if(snprintf(path,sizeof path,"%s/.state/lut-preview",data_root)>=(int)sizeof path)return NX_PREVIEW_FAILED;
    int pref_on=0;
    {
        int pfd=open(path,O_RDONLY|O_NOFOLLOW|O_CLOEXEC);struct stat64 pst;char preference[3];size_t got=0;
        if(pfd>=0&&!__fxstat64(3,pfd,&pst)&&S_ISREG(pst.st_mode)){
            while(got<sizeof preference){
                ssize_t n=read(pfd,preference+got,sizeof preference-got);
                if(n<0&&errno==EINTR)continue;
                if(n<=0)break;
                got+=(size_t)n;
            }
            if(got==2&&preference[0]=='1'&&preference[1]=='\n')pref_on=1;
        }
        if(pfd>=0)close(pfd);
    }
    if(!lut_applied&&pref_on)return NX_PREVIEW_SUSPENDED;
    if(snprintf(path,sizeof path,"%s/lut-boot.status",state)>=(int)sizeof path)return NX_PREVIEW_FAILED;
    text[0]=0;f=fopen(path,"r");
    if(f){if(!fgets(text,sizeof text,f))text[0]=0;fclose(f);}
    if(!pref_on)return NX_PREVIEW_OFF;
    if(!strcmp(text,"restoring\n")||!strcmp(text,"restoring"))return NX_PREVIEW_WAIT;
    int finished=*text!=0;
    return finished?NX_PREVIEW_FAILED:NX_PREVIEW_WAIT;
}
static int nx_preview_state(const char *data_root) {
    return nx_preview_state_ex(data_root,NULL);
}

static const char *nx_preview_action(int displayed,int lut_applied) {
    /* Waiting for the boot restore: submit a stop to record the cancellation
     * intent instead of trying to enable a second session. */
    if(displayed==NX_PREVIEW_ON||displayed==NX_PREVIEW_WAIT)return "preview-stop";
    if(!lut_applied)return "preview-preference";
    return "preview-s2-enable";
}

static const char *nx_preview_label(int state) {
    switch(state){
        case NX_PREVIEW_ON:return "预览 开";
        case NX_PREVIEW_WAIT:return "恢复中";
        case NX_PREVIEW_BUSY:return "恢复中";
        case NX_PREVIEW_FAILED:return "预览失败";
        default:return "预览 关";
    }
}
#endif
