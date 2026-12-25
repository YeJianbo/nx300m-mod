#ifndef NX_REMOTE_REC_KEY_H
#define NX_REMOTE_REC_KEY_H
/* REC-key remapping in photo liveview (K01, with the evidence-backed part
 * of K02). One passive async X11 grab on the stock window, installed only
 * while ALL of these hold: the stock window is focused, neither shutter
 * stage is held, the stock context is capture-idle (photo liveview, not
 * busy, not movie-recording - custom_key_context_ready_capture_idle),
 * and at least one REC gesture is bound to a non-stock action below.
 * In every other context nothing is grabbed and the physical REC press
 * reaches stock untouched (start/stop movie recording, playback, menu).
 *
 * A captured press is decided at release, after an XSync fence and a
 * fresh context re-check (the fn_srw_child pattern in menu_key.h):
 *   - a configured tap/long/double action dispatches exactly once;
 *   - anything else forwards the saved press/release pair to stock
 *     exactly once, in order. The `record` action is that forward,
 *     reported to the supervisor for counting.
 * A second key during the hold cancels the transaction: that key is
 * forwarded first and the REC press is dropped. A pending single tap
 * (held for a possible double) whose context is no longer capture-idle
 * at flush time is dropped without forwarding, so a stale pair can
 * never start a recording.
 *
 * Bindings are single-value files under <data>/.state/, re-read per
 * dispatch (absent/invalid keeps the default):
 *   panel-key-rec-short   default: stock
 *   panel-key-rec-double  default: stock (no double detection, no delay)
 *   panel-key-rec-long    default: stock
 * Values: stock|none (stock REC action), preview (LUT preview toggle via
 * mfw-rec-key.sh -> panel-actions.sh preview-toggle), raw-jpeg (stock
 * APPPREF_QUALITY RAW toggle via mfw-rec-key.sh), record (forward the
 * stock REC pair), af-on (synthetic S1 pulse via XTestFakeKeyEvent, the
 * proven Super_L half-press path; metering stays coupled to S1, so this
 * is a short half-press pulse, not a decoupled AF-ON hold), af-centre
 * (AF-point centring via mfw-rec-key.sh -> focus_ctl centre: stock OK
 * enters AF selection state 10, stock Custom resets the frame, stock
 * OK confirms; every step verified against the capture UI state at
 * 0x4de4d4), mf-zoom (MF magnification toggle via focus_ctl mf-zoom:
 * the same stock OK press, whose adapter branch calls
 * UI_Set_Liveview_Enlarge(3); the non-adapter branch enters selection
 * instead and is immediately confirm-exited untouched). Only these
 * fixed words are accepted; no path or program is taken from the card.
 *
 * Back-focus override (K02): while the RAM-only enabled file
 * /var/run/nx300m-back-focus-enabled (published by the foreground UI
 * after a successful blob enable; exactly "<stock pid> <stock start
 * ticks>\n", validated against the current stock identity on every
 * arm poll and again at the press edge) holds, capture-idle REC is
 * grabbed regardless of the three gesture bindings above (the saved
 * settings are preserved and resume untouched once back-focus is
 * off). The press edge immediately enqueues a blob press and the
 * release edge a blob release - never after long/double
 * classification, never a synthetic S1 pulse, and the captured pair
 * is never forwarded to stock, so back-focus cannot start a
 * recording. Edges ride a one-byte pipe to a dedicated serializer
 * worker (see rec_bf_worker_run): strict in-order execution, no
 * blocking of the grab loop, and pipe EOF (helper exit for any
 * reason, supervisor kill, daemon death) releases a press whose
 * physical release was never seen - pairing never depends on the
 * blob 30 s watchdog. Other keys during a back-focus hold
 * (notably the shutter) are forwarded to stock;
 * AF stays on. With back-focus off/unavailable, recording,
 * playback and every non-idle context keep the original behaviour
 * exactly.
 *
 * Requires the menu_key.h statics above it in this translation unit
 * (custom_key_* grab helpers, menu_key_launch_script_action). */
#include <sys/wait.h>
#include "rec_gesture.h"
#include "shortcut_actions.h"

/* Idle helper cadence: one heartbeat and one poll wake per interval. The
 * parent heartbeat timeout stays synchronized with it. */
#define NX_REC_KEY_IDLE_MS 1000
#define NX_REC_KEY_HEARTBEAT_TIMEOUT_MS 3000
#define NX_REC_KEY_WINDOW_CHECK_MS 20000
#define NX_REC_SHORT_STATE  "panel-key-rec-short"
#define NX_REC_DOUBLE_STATE "panel-key-rec-double"
#define NX_REC_LONG_STATE   "panel-key-rec-long"
#define NX_REC_SCRIPT_NAME  "mfw-rec-key.sh"
#define NX_REC_AF_PULSE_MS  350
#define NX_REC_BF_ENABLED_FILE "/var/run/nx300m-back-focus-enabled"
/* Supervisor-visible back-focus message reasons (type 'B'): 1 press
 * enqueued, 2 release enqueued, 3 press result, 4 release result
 * (code = script exit status for results). */
enum { NX_REC_BF_PRESS_QUEUED=1,NX_REC_BF_RELEASE_QUEUED=2,
       NX_REC_BF_PRESS_RESULT=3,NX_REC_BF_RELEASE_RESULT=4 };

enum {
    NX_REC_STOCK = 0,
    NX_REC_PREVIEW,
    NX_REC_RAW_JPEG,
    NX_REC_RECORD,
    NX_REC_AF_ON,
    NX_REC_AF_CENTRE,
    NX_REC_MF_ZOOM
};

static const char *rec_action_name(int action) {
    switch(action) {
    case NX_REC_PREVIEW:return "preview";
    case NX_REC_RAW_JPEG:return "raw-jpeg";
    case NX_REC_RECORD:return "record";
    case NX_REC_AF_ON:return "af-on";
    case NX_REC_AF_CENTRE:return "af-centre";
    case NX_REC_MF_ZOOM:return "mf-zoom";
    default:return "stock";
    }
}
static int rec_action_parse(const char *text,size_t length) {
    while(length && (text[length-1]=='\n'||text[length-1]=='\r'||
                     text[length-1]==' '||text[length-1]=='\t'))length--;
    while(length && (*text==' '||*text=='\t')){text++;length--;}
    if(length==5 && !memcmp(text,"stock",5))return NX_REC_STOCK;
    if(length==4 && !memcmp(text,"none",4))return NX_REC_STOCK;
    if(length==7 && !memcmp(text,"preview",7))return NX_REC_PREVIEW;
    if(length==8 && !memcmp(text,"raw-jpeg",8))return NX_REC_RAW_JPEG;
    if(length==6 && !memcmp(text,"record",6))return NX_REC_RECORD;
    if(length==5 && !memcmp(text,"af-on",5))return NX_REC_AF_ON;
    if(length==9 && !memcmp(text,"af-centre",9))return NX_REC_AF_CENTRE;
    if(length==9 && !memcmp(text,"af-center",9))return NX_REC_AF_CENTRE;
    if(length==7 && !memcmp(text,"mf-zoom",7))return NX_REC_MF_ZOOM;
    return -1;
}
/* Same regular-file discipline as shortcut_action_read: a FIFO, symlink
 * target, oversized or unrecognised file keeps the fallback (stock). */
static int rec_action_read(const char *root,const char *name,int fallback) {
    char path[PATH_MAX],text[32];
    if(!root || !*root)return fallback;
    if(snprintf(path,sizeof path,"%s/.state/%s",root,name)>=(int)sizeof path)return fallback;
    int fd=open(path,O_RDONLY|O_NOFOLLOW|O_NONBLOCK|O_CLOEXEC);
    if(fd<0)return fallback;
    struct stat64 info;
    if(__fxstat64(3,fd,&info) || !S_ISREG(info.st_mode)){close(fd);return fallback;}
    size_t used=0;
    while(used+1<sizeof text) {
        ssize_t size=read(fd,text+used,sizeof text-1-used);
        if(size<0 && errno==EINTR)continue;
        if(size<0){close(fd);return fallback;}
        if(!size)break;
        used+=(size_t)size;
    }
    if(used+1==sizeof text) {
        char extra;ssize_t size=read(fd,&extra,1);
        if(size>0){close(fd);return fallback;}
    }
    close(fd);
    int action=rec_action_parse(text,used);
    return action<0?fallback:action;
}
static void rec_actions_read(const char *root,int actions[3]) {
    actions[0]=rec_action_read(root,NX_REC_SHORT_STATE,NX_REC_STOCK);
    actions[1]=rec_action_read(root,NX_REC_DOUBLE_STATE,NX_REC_STOCK);
    actions[2]=rec_action_read(root,NX_REC_LONG_STATE,NX_REC_STOCK);
}

struct rec_key_message { unsigned char type,reason; unsigned int code,forwarded; long long triggered_at; };
static struct {
    int enabled,fd,terminating,armed,reason;
    pid_t pid;
    unsigned int code,triggers,fallbacks,failures,forwarded;
    /* Back-focus edge/result counters reported by the helper child.
     * bf_outstanding is the supervisor's last reported pairing state;
     * on helper exit it is cleared because the serializer worker owns
     * the EOF release from that point. */
    unsigned int bf_presses,bf_releases,bf_failures;
    int bf_last_rc,bf_outstanding;
    long long heartbeat,retry;
    char runtime[192],data[192];
} rec_key_service = {.fd=-1,.retry=0};

static int rec_key_mapping_snapshot(Display *display,struct custom_key_mapping *snapshot) {
    const KeySym symbols[3]={XStringToKeysym("XF86WebCam"),XK_Super_L,XK_Super_R};
    memset(snapshot,0,sizeof *snapshot);
    for(unsigned i=0;i<3;i++) {
        if(!symbols[i])return 0;
        snapshot->code[i]=XKeysymToKeycode(display,symbols[i]);
        if(!snapshot->code[i])return 0;
        for(unsigned j=0;j<i;j++)if(snapshot->code[i]==snapshot->code[j])return 0;
        int width;KeySym *mapping=XGetKeyboardMapping(display,snapshot->code[i],1,&width);
        if(!mapping)return 0;
        if(width>0)snapshot->level0[i]=mapping[0];
        XFree(mapping);if(snapshot->level0[i]!=symbols[i])return 0;
    }
    XModifierKeymap *modifiers=XGetModifierMapping(display);if(!modifiers)return 0;
    for(unsigned i=0;i<3;i++)for(int group=0;group<8;group++)
        for(int key=0;key<modifiers->max_keypermod;key++)
            if(modifiers->modifiermap[group*modifiers->max_keypermod+key]==snapshot->code[i])
                snapshot->modifiers[i]|=1u<<group;
    XFreeModifiermap(modifiers);
    return !custom_key_x_error;
}
static int rec_key_mapping_unchanged(Display *display,XEvent *event,
                                     const struct custom_key_mapping *initial) {
    if(event->xmapping.request==MappingPointer)return 1;
    if(event->xmapping.request!=MappingKeyboard && event->xmapping.request!=MappingModifier)return 0;
    XRefreshKeyboardMapping(&event->xmapping);
    struct custom_key_mapping current;
    if(!rec_key_mapping_snapshot(display,&current))return 0;
    for(unsigned i=0;i<3;i++)
        if(current.code[i]!=initial->code[i] || current.level0[i]!=initial->level0[i] ||
            current.modifiers[i]!=initial->modifiers[i])return 0;
    return 1;
}
/* Monitor/arm checks run on the idle loop, so the script access() answer is
 * cached. Binding changes (and each press, which re-reads the bindings)
 * refresh it; the supervisor launcher still checks the script before exec. */
static int rec_key_script_available_cached=-1;
static void rec_key_script_refresh(void) {
    char script[PATH_MAX];
    rec_key_script_available_cached=0;
    if(!rec_key_service.runtime[0])return;
    if(snprintf(script,sizeof script,"%s/%s",rec_key_service.runtime,NX_REC_SCRIPT_NAME)>=(int)sizeof script)return;
    rec_key_script_available_cached=access(script,R_OK)==0;
}
static int rec_key_script_available(void) {
    if(rec_key_script_available_cached<0)rec_key_script_refresh();
    return rec_key_script_available_cached;
}
/* One synthetic S1 half-press pulse (down, hold, up) on this display for
 * the af-on action. The passive grab has already ended at release, so
 * the edges reach the focused stock window like the proven
 * interval_shutter/input_stock Super_L path. Any failure releases S1
 * before returning so a synthetic half-press cannot leak. */
static int rec_key_af_pulse(Display *display,KeyCode s1) {
    alarm(0);
    int ok=XTestFakeKeyEvent(display,s1,True,0)!=0;
    if(ok){XSync(display,False);usleep(NX_REC_AF_PULSE_MS*1000);
           ok=XTestFakeKeyEvent(display,s1,False,0)!=0;}
    if(!ok)XTestFakeKeyEvent(display,s1,False,0);
    XSync(display,False);
    alarm(2);
    return ok;
}

/* Strict "<pid> <start ticks>\n" parse for the back-focus enabled
 * file: one LF only (at the end), exactly one space, decimal digits
 * only, no leading zeroes, pid in (1,INT_MAX]. Anything else -
 * partial write, extra line, stale format - is simply "not enabled". */
static int rec_bf_parse_enabled(const char *text,size_t length,int *pid_out,
                                char *ticks,size_t ticks_size) {
    if(!text || !pid_out || !ticks || length<4 || text[length-1]!='\n' ||
       text[length-2]=='\n')return 0;
    length--;
    const char *space=NULL;
    for(size_t i=0;i<length;i++) {
        if(text[i]=='\n' || text[i]=='\r')return 0;
        if(text[i]==' '){
            if(space)return 0;
            space=text+i;
        } else if(text[i]<'0' || text[i]>'9')return 0;
    }
    if(!space || space==text || space+1>=text+length)return 0;
    if(text[0]=='0' || space[1]=='0')return 0;
    size_t pid_length=(size_t)(space-text),ticks_length=length-pid_length-1;
    if(ticks_length>=ticks_size)return 0;
    long pid=0;
    for(size_t i=0;i<pid_length;i++) {
        int digit=text[i]-'0';
        if(pid>(INT_MAX-digit)/10)return 0;
        pid=pid*10+digit;
    }
    if(pid<=1)return 0;
    memcpy(ticks,space+1,ticks_length);ticks[ticks_length]=0;
    *pid_out=(int)pid;
    return 1;
}
static int rec_bf_read_enabled_file(int *pid_out,char *ticks,size_t ticks_size) {
    char text[64];
    int fd=open(NX_REC_BF_ENABLED_FILE,O_RDONLY|O_NOFOLLOW|O_NONBLOCK|O_CLOEXEC);
    if(fd<0)return 0;
    struct stat info;
    if(fstat(fd,&info) || !S_ISREG(info.st_mode)){close(fd);return 0;}
    size_t used=0;
    while(used+1<sizeof text) {
        ssize_t size=read(fd,text+used,sizeof text-1-used);
        if(size<0 && errno==EINTR)continue;
        if(size<0){close(fd);return 0;}
        if(!size)break;
        used+=(size_t)size;
    }
    if(used+1==sizeof text) {
        char extra;ssize_t size=read(fd,&extra,1);
        if(size>0){close(fd);return 0;}
    }
    close(fd);
    return rec_bf_parse_enabled(text,used,pid_out,ticks,ticks_size);
}
/* Helper-child validation: the file must name this exact stock
 * process instance (pid + start ticks from the context snapshot).
 * A restarted stock process changes the ticks and fails here even
 * before the context identity check retires the helper. */
static int rec_bf_enabled_child(struct custom_key_context *context) {
    int pid;char ticks[32];
    if(!context || context->pid<=0 || !context->start[0])return 0;
    if(!rec_bf_read_enabled_file(&pid,ticks,sizeof ticks))return 0;
    return pid==context->pid && !strcmp(ticks,context->start);
}
/* Supervisor validation for status reporting: same file, verified
 * against the live stock exe (dev:ino) and current start ticks. No
 * camera-memory access from the supervisor, as everywhere here. */
static int rec_bf_enabled_supervisor(void) {
    int pid;char ticks[32],current[32],path[64];struct stat64 stock,exe;
    if(!rec_bf_read_enabled_file(&pid,ticks,sizeof ticks))return 0;
    if(custom_key_context_stat("/usr/bin/di-camera-app-nx300",&stock) ||
       !S_ISREG(stock.st_mode))return 0;
    snprintf(path,sizeof path,"/proc/%d/exe",pid);
    if(custom_key_context_stat(path,&exe))return 0;
    if(exe.st_dev!=stock.st_dev || exe.st_ino!=stock.st_ino)return 0;
    return custom_key_context_start(pid,current) && !strcmp(ticks,current);
}
/* One back-focus control invocation in the serializer worker: fork
 * the staged mfw-rec-key.sh with the fixed action word, mirroring
 * menu_key_launch_script_action's source-identity environment. The
 * worker (not the grab child, not the supervisor) waits, so script
 * latency can never block X11 handling or HTTP polls. Returns the
 * script exit status (69 script missing, 70 fork/wait failure). */
static int rec_bf_run_script(const char *word) {
    char script[PATH_MAX];
    if(!rec_key_service.runtime[0] ||
       snprintf(script,sizeof script,"%s/%s",rec_key_service.runtime,NX_REC_SCRIPT_NAME)>=(int)sizeof script)
        return 69;
    if(access(script,R_OK)){fprintf(stderr,"NX_REC_BF script missing path=%s\n",script);return 69;}
    pid_t pid=fork();
    if(pid<0){fprintf(stderr,"NX_REC_BF fork failed errno=%d\n",errno);return 70;}
    if(!pid) {
        signal(SIGINT,SIG_DFL);signal(SIGTERM,SIG_DFL);signal(SIGCHLD,SIG_DFL);
        signal(SIGPIPE,SIG_DFL);
        close_inherited_fds();
        const char *source=rec_key_service.data;
        char canonical[PATH_MAX];struct stat info;char identity[64];
        if(source&&*source&&realpath(source,canonical)&&!stat(canonical,&info)&&S_ISDIR(info.st_mode)) {
            snprintf(identity,sizeof identity,"%llu:%llu",
                (unsigned long long)info.st_dev,(unsigned long long)info.st_ino);
            if(setenv("NX300M_MOD_SOURCE_ROOT",canonical,1)||
               setenv("NX300M_MOD_SOURCE_ID",identity,1)) _exit(126);
        }
        if(setenv("NX300M_MOD_ROOT",rec_key_service.runtime,1))_exit(126);
        execl("/bin/sh","sh",script,word,(char *)0);
        _exit(127);
    }
    int status;
    for(;;) {
        pid_t done=waitpid(pid,&status,0);
        if(done==pid)break;
        if(errno!=EINTR){fprintf(stderr,"NX_REC_BF wait failed errno=%d\n",errno);return 70;}
    }
    if(WIFEXITED(status))return WEXITSTATUS(status);
    return 128+(WIFSIGNALED(status)?WTERMSIG(status):0);
}
/* Serializer worker body (grandchild of the supervisor, child of the
 * rec helper): blocking reads of one-byte edges, sequential script
 * execution, two-byte {result-reason,rc} reports back. It owns no
 * PDEATHSIG on purpose: when the helper dies for any reason the
 * command pipe reaches EOF only after every queued edge, and the
 * EOF cleanup below sends the release for a press whose physical
 * release was never seen. A release command is executed even when
 * its press reported failure (the blob may have taken the press
 * before the shell failed; a spurious release is a harmless blob
 * error), and a failed release keeps `pressed` set so the EOF path
 * retries it once. */
static void rec_bf_worker_run(int command_fd,int result_fd) {
    signal(SIGPIPE,SIG_IGN);
    prctl(PR_SET_NAME,"nx-rec-bf",0,0,0);
    int pressed=0;
    for(;;) {
        unsigned char operation;
        ssize_t got=read(command_fd,&operation,1);
        if(!got)break;
        if(got<0){if(errno==EINTR)continue;break;}
        if(operation!='P' && operation!='R')continue;
        int rc=rec_bf_run_script(operation=='P'?"back-focus-press":"back-focus-release");
        unsigned char result[2]={
            (unsigned char)(operation=='P'?NX_REC_BF_PRESS_RESULT:NX_REC_BF_RELEASE_RESULT),
            (unsigned char)(rc>250?250:rc)};
        ssize_t ignored=write(result_fd,result,sizeof result);(void)ignored;
        if(rc)fprintf(stderr,"NX_REC_BF op=%c rc=%d\n",operation,rc);
        if(operation=='P')pressed=1;
        else if(!rc)pressed=0;
    }
    if(pressed) {
        int rc=rec_bf_run_script("back-focus-release");
        fprintf(stderr,"NX_REC_BF eof-release rc=%d\n",rc);
    }
    close(command_fd);close(result_fd);
}
static int rec_bf_spawn_worker(int *command_fd,int *result_fd) {
    int commands[2],results[2];
    if(pipe2(commands,O_CLOEXEC))return -1;
    if(pipe2(results,O_CLOEXEC)){close(commands[0]);close(commands[1]);return -1;}
    pid_t pid=fork();
    if(pid<0){close(commands[0]);close(commands[1]);close(results[0]);close(results[1]);return -1;}
    if(!pid) {
        close(commands[1]);close(results[0]);
        DIR *fds=opendir("/proc/self/fd");
        if(fds) {
            int scan=dirfd(fds);struct dirent *entry;
            while((entry=readdir(fds))) {
                char *end;long fd=strtol(entry->d_name,&end,10);
                if(*entry->d_name && !*end && fd>2 && fd<=INT_MAX && fd!=scan &&
                   fd!=commands[0] && fd!=results[1])close((int)fd);
            }
            closedir(fds);
        }
        rec_bf_worker_run(commands[0],results[1]);
        _exit(0);
    }
    close(commands[0]);close(results[1]);
    *command_fd=commands[1];*result_fd=results[0];
    return 0;
}
/* Non-blocking one-byte edge enqueue. The grab loop never waits on
 * the serializer; EPIPE/EAGAIN is reported to the caller, which
 * drops the pair instead of ever forwarding it to stock. */
static int rec_bf_enqueue(int fd,unsigned char operation) {
    if(fd<0){errno=EBADF;return -1;}
    ssize_t put;
    do{put=write(fd,&operation,1);}while(put<0 && errno==EINTR);
    return put==1?0:-1;
}

static void rec_key_child(int channel,pid_t parent) {
    struct rec_key_message message={.type='H',.reason=1};
    struct custom_key_context context;
    Display *display=NULL;Window window=None;
    KeyCode rec_code=0,s1=0,s2=0;
    XEvent pressed_event={0};
    struct rec_gesture gesture;
    int grabbed=0,active=0,txn_modifiers=0,waiting_rec=0,armed_idle=0;
    int bf_cmd_fd=-1,bf_result_fd=-1,bf_armed=0,bf_active_txn=0,bf_press_outstanding=0;
    unsigned char bf_result[2];unsigned bf_result_have=0;
    int txn_actions[3]={NX_REC_STOCK,NX_REC_STOCK,NX_REC_STOCK};
    int double_pending=0,pending_single=0,pending_action=NX_REC_STOCK;
    XEvent pending_pressed={0},pending_release_event={0};
    long long pending_release=0,prev_release=0,prev_tap_ms=0;
    unsigned forwarded=0;
    long long beat=0,arm_check=0,window_check=0,grab_retry=0;
    struct nx_idle_bindings idle={-1,0};
    int any_bound=0;
    int actions[3]={NX_REC_STOCK,NX_REC_STOCK,NX_REC_STOCK};
    rec_gesture_init(&gesture,0);
    signal(SIGINT,SIG_DFL);signal(SIGTERM,SIG_DFL);signal(SIGCHLD,SIG_DFL);
    struct sigaction deadline={0};deadline.sa_handler=custom_key_deadline;
    sigemptyset(&deadline.sa_mask);sigaction(SIGALRM,&deadline,NULL);alarm(2);
    if(prctl(PR_SET_PDEATHSIG,SIGKILL) || getppid()!=parent)_exit(125);
    prctl(PR_SET_NAME,"nx-rec-key",0,0,0);
    fn_log("rec-key helper start");
    int duplicate=dup(channel);
    if(duplicate<0 || dup2(duplicate,3)<0)_exit(120);
    if(duplicate!=3)close(duplicate);
    DIR *fds=opendir("/proc/self/fd");if(!fds)_exit(120);
    int scan=dirfd(fds);struct dirent *entry;
    while((entry=readdir(fds))) {
        char *end;long fd=strtol(entry->d_name,&end,10);
        if(*entry->d_name && !*end && fd>3 && fd<=INT_MAX && fd!=scan)close((int)fd);
    }
    closedir(fds);channel=3;fcntl(channel,F_SETFD,FD_CLOEXEC);
    signal(SIGPIPE,SIG_IGN);
    /* Back-focus serializer worker, spawned before any other fd is
     * opened so it inherits nothing but the channel (closed there).
     * Failure only disables back-focus mode; normal REC remapping
     * continues untouched. */
    if(!rec_bf_spawn_worker(&bf_cmd_fd,&bf_result_fd)) {
        fcntl(bf_cmd_fd,F_SETFL,O_NONBLOCK);
        fcntl(bf_result_fd,F_SETFL,O_NONBLOCK);
    } else {
        bf_cmd_fd=bf_result_fd=-1;
        fprintf(stderr,"NX_REC_BF worker spawn failed errno=%d; back-focus disabled\n",errno);
    }
    memset(&context,0,sizeof context);context.fd=-1;
    if(!custom_key_context_open(&context))goto failed;
    message.reason=2;
    display=XOpenDisplay(NULL);if(!display)goto failed;
    XSetErrorHandler(custom_key_error_handler);
    Bool supported=False;
    if(!XkbSetDetectableAutoRepeat(display,True,&supported) || !supported)goto failed;
    message.reason=3;
    alarm(3);
    for(long long window_deadline=now_ms()+NX_CUSTOM_KEY_WINDOW_WAIT_MS;;) {
        custom_key_x_error=0;window=None;unsigned windows=0;
        custom_key_find(display,DefaultRootWindow(display),0,&window,&windows);
        if(windows==1 && !custom_key_x_error && custom_key_window_pid(display,window,context.pid))break;
        if(now_ms()>=window_deadline)goto failed;
        usleep(NX_CUSTOM_KEY_WINDOW_POLL_MS*1000);
    }
    alarm(0);
    message.reason=4;struct custom_key_mapping initial_mapping;
    if(!rec_key_mapping_snapshot(display,&initial_mapping))goto failed;
    rec_code=initial_mapping.code[0];s1=initial_mapping.code[1];s2=initial_mapping.code[2];
    message.code=rec_code;
    XSelectInput(display,window,StructureNotifyMask|KeyReleaseMask);
    char held[32];XQueryKeymap(display,held);
    waiting_rec=!!((unsigned char)held[rec_code>>3]&(1u<<(rec_code&7)));
    fprintf(stderr,"NX_REC_KEY_READY rec_code=%u waiting=%d\n",rec_code,waiting_rec);
    fn_log("rec-key helper ready rec_code=%u waiting=%d",rec_code,waiting_rec);
    message.reason=0;window_check=now_ms();
    for(;;) {
        alarm(2);
        long long now=now_ms();
        if(now-beat>=NX_REC_KEY_IDLE_MS) {
            message.type='H';message.code=rec_code;
            message.reason=active?2:grabbed?1:0;
            message.forwarded=forwarded;
            if(send(channel,&message,sizeof message,MSG_DONTWAIT|MSG_NOSIGNAL)!=(ssize_t)sizeof message)break;
            beat=now;
        }
        /* Drain serializer results non-blockingly (also during a
         * hold: one quick read + socket note never waits on a
         * script). EOF means the worker died: back-focus mode is
         * off for this helper's life, and an outstanding press is
         * dropped at its release instead of reaching stock. */
        if(bf_result_fd>=0) {
            for(;;) {
                ssize_t got=read(bf_result_fd,&bf_result[bf_result_have],2-bf_result_have);
                if(got<0 && errno==EINTR)continue;
                if(got<0 && (errno==EAGAIN||errno==EWOULDBLOCK))break;
                if(got<=0) {
                    fprintf(stderr,"NX_REC_BF_WORKER_GONE\n");
                    fn_log("rec bf worker exited; back-focus disabled for this helper");
                    close(bf_result_fd);bf_result_fd=-1;
                    if(bf_cmd_fd>=0){close(bf_cmd_fd);bf_cmd_fd=-1;}
                    bf_armed=0;
                    break;
                }
                bf_result_have+=(unsigned)got;
                if(bf_result_have<2)break;
                bf_result_have=0;
                struct rec_key_message note={.type='B',.reason=bf_result[0],.code=bf_result[1]};
                if(send(channel,&note,sizeof note,MSG_DONTWAIT|MSG_NOSIGNAL)!=(ssize_t)sizeof note){
                    message.reason=5;goto failed;
                }
            }
        }
        /* Flush a held single tap once its double window closes. The
         * context is re-checked: still capture-idle dispatches the saved
         * short action; anything else is dropped without forwarding, so
         * a stale pair can never start a recording. */
        if(!active && pending_single && now-pending_release>=NX_REC_DOUBLE_GAP_MS) {
            pending_single=0;
            int idle=custom_key_focus(display,window) &&
                custom_key_shutter_clear(display,s1,s2) &&
                custom_key_context_ready_capture_idle(&context);
            if(bf_cmd_fd>=0 && rec_bf_enabled_child(&context)) {
                /* Back-focus took over after this tap: drop it rather
                 * than dispatching or forwarding a stale recorded pair. */
                fn_log("rec pending tap dropped: back-focus enabled");
            } else if(!idle) {
                fn_log("rec pending tap dropped: context no longer capture-idle");
            } else if(pending_action==NX_REC_STOCK || pending_action==NX_REC_RECORD) {
                if(custom_key_forward(display,window,&pending_pressed))forwarded++;
                if(custom_key_forward(display,window,&pending_release_event))forwarded++;
                XFlush(display);
                message.type='R';message.reason=4;message.code=(unsigned)pending_action;
                message.triggered_at=pending_release;message.forwarded=forwarded;
                if(send(channel,&message,sizeof message,MSG_DONTWAIT|MSG_NOSIGNAL)!=(ssize_t)sizeof message)goto failed;
                fn_log("rec record forwarded after double window");
            } else if(pending_action==NX_REC_AF_ON) {
                if(rec_key_af_pulse(display,s1)) {
                    message.type='A';message.reason=4;message.code=(unsigned)pending_action;
                    message.triggered_at=pending_release;message.forwarded=forwarded;
                    if(send(channel,&message,sizeof message,MSG_DONTWAIT|MSG_NOSIGNAL)!=(ssize_t)sizeof message)goto failed;
                } else fn_log("rec af-on pulse delivery failed");
            } else {
                message.type='A';message.reason=4;message.code=(unsigned)pending_action;
                message.triggered_at=pending_release;message.forwarded=forwarded;
                if(send(channel,&message,sizeof message,MSG_DONTWAIT|MSG_NOSIGNAL)!=(ssize_t)sizeof message)goto failed;
            }
            if(custom_key_x_error){message.reason=5;break;}
            now=now_ms();
        }
        if(!active && now-arm_check>=400) {
            arm_check=now;
            /* Binding changes refresh both the bindings and the cached script
             * availability, and force a fresh process identity check. */
            if(!nx_idle_bindings_unchanged(&idle,rec_key_service.data,now)) {
                custom_key_context_identity_reset(&context);
                rec_actions_read(rec_key_service.data,actions);
                any_bound=actions[0]!=NX_REC_STOCK||actions[1]!=NX_REC_STOCK||actions[2]!=NX_REC_STOCK;
                rec_key_script_refresh();
            }
            unsigned int prior_failure=context.failure_count;
            if(!custom_key_context_identity_monitored(&context,now,NX_CUSTOM_KEY_IDENTITY_TTL_MS)){
                message.reason=1;goto failed;
            }
            int bf_now=bf_cmd_fd>=0 && rec_bf_enabled_child(&context) &&
                       rec_key_script_available();
            int focus_ok=(any_bound||bf_now) && custom_key_focus(display,window);
            int shutter_ok=focus_ok && custom_key_shutter_clear(display,s1,s2);
            armed_idle=shutter_ok && custom_key_context_ready_capture_idle_identified(&context);
            /* Quick invalidation stays fresh: a context read failure must not
             * wait out the monitor TTL before retiring the helper. */
            if(context.failure_count!=prior_failure &&
               !custom_key_context_identity(&context)){message.reason=1;goto failed;}
            bf_armed=bf_now && armed_idle;
            int want=!waiting_rec && now>=grab_retry && (any_bound || bf_now) && armed_idle;
            if(want && !grabbed) {
                if(custom_key_grab(display,window,rec_code)){
                    grabbed=1;
                    fn_log("rec grab armed short=%s double=%s long=%s back_focus=%d",
                           rec_action_name(actions[0]),rec_action_name(actions[1]),
                           rec_action_name(actions[2]),bf_now);
                } else {
                    grab_retry=now+1000;custom_key_x_error=0;
                    fn_log("rec grab unavailable; stock REC untouched");
                }
            } else if(!want && grabbed) {
                XUngrabKey(display,rec_code,AnyModifier,window);XSync(display,False);
                grabbed=0;fn_log("rec grab released bound=%d idle=%d back_focus=%d",any_bound,armed_idle,bf_now);
            }
            if(custom_key_x_error){message.reason=5;break;}
        }
        if(!active && now-window_check>=NX_REC_KEY_WINDOW_CHECK_MS) {
            Window current=None;unsigned count=0;
            custom_key_find(display,DefaultRootWindow(display),0,&current,&count);
            /* Identity is verified by the arm poll above (monitor TTL with a
             * fresh re-check on any read failure); this fallback only walks
             * the window tree. */
            if(count!=1 || current!=window){message.reason=3;goto failed;}
            window_check=now;
        }
        struct pollfd descriptors[3]={{channel,POLLIN,0},{ConnectionNumber(display),POLLIN,0},{bf_result_fd,POLLIN,0}};
        if(!XPending(display)) {
            alarm(0);
            long long poll_now=now_ms();
            long long wait_ms=NX_REC_KEY_IDLE_MS-(poll_now-beat);
            if(pending_single) {
                long long due=pending_release+NX_REC_DOUBLE_GAP_MS-poll_now;
                if(due<0)due=0;
                if(due<wait_ms)wait_ms=due;
            }
            if(wait_ms<0)wait_ms=0;
            int result=poll(descriptors,3,(int)wait_ms);
            alarm(2);
            if(result<0){if(errno==EINTR)continue;break;}
            if(descriptors[0].revents&(POLLIN|POLLHUP|POLLERR|POLLNVAL))break;
            if(descriptors[1].revents&(POLLHUP|POLLERR|POLLNVAL))break;
        }
        while(XPending(display)) {
            XEvent event;XNextEvent(display,&event);
            if(event.type==MappingNotify) {
                if(rec_key_mapping_unchanged(display,&event,&initial_mapping))continue;
                message.reason=4;goto failed;
            }
            if(event.type==DestroyNotify || event.type==UnmapNotify)goto failed;
            if(event.type!=KeyPress && event.type!=KeyRelease)continue;
            if(event.xkey.send_event)continue;
            if(!active && waiting_rec && event.xkey.keycode==rec_code) {
                if(event.type==KeyRelease)waiting_rec=0;
                continue;
            }
            if(!active) {
                if(event.type!=KeyPress || event.xkey.keycode!=rec_code || !grabbed)continue;
                active=1;pressed_event=event;
                unsigned modifiers=ShiftMask|LockMask|ControlMask|Mod1Mask|Mod2Mask|Mod3Mask|Mod4Mask|Mod5Mask;
                txn_modifiers=!!(event.xkey.state&modifiers);
                /* A gesture edge verifies the stock process fresh; the arm
                 * monitor's identity cache is never enough to dispatch. */
                if(!custom_key_context_identity(&context)){message.reason=1;goto failed;}
                /* Back-focus press edge: validated again here (the
                 * enabled file may have been removed since the arm
                 * poll) and enqueued in this same iteration - no
                 * gesture classification, no double-window wait. */
                int bf_press=bf_armed && !txn_modifiers && bf_cmd_fd>=0 &&
                             rec_bf_enabled_child(&context);
                rec_gesture_init(&gesture,0);
                rec_gesture_feed(&gesture,1,1,(long long)event.xkey.time,0,
                                 armed_idle && !txn_modifiers);
                if(bf_press) {
                    bf_active_txn=1;bf_press_outstanding=0;
                    pending_single=0;double_pending=0;prev_release=0;
                    if(!rec_bf_enqueue(bf_cmd_fd,'P')) {
                        bf_press_outstanding=1;
                        struct rec_key_message note={.type='B',.reason=NX_REC_BF_PRESS_QUEUED};
                        if(send(channel,&note,sizeof note,MSG_DONTWAIT|MSG_NOSIGNAL)!=(ssize_t)sizeof note){
                            message.reason=5;goto failed;
                        }
                        fn_log("rec bf press enqueued");
                    } else {
                        int enqueue_errno=errno;
                        fprintf(stderr,"NX_REC_BF_PRESS_LOST errno=%d\n",enqueue_errno);
                        fn_log("rec bf press enqueue failed errno=%d; press dropped, no stock forward",enqueue_errno);
                        if(enqueue_errno==EPIPE){close(bf_cmd_fd);bf_cmd_fd=-1;bf_armed=0;}
                    }
                    continue;
                }
                /* Binding snapshot once per press, like menu_key.h: a
                 * config change never splits one gesture. Double-tap gaps
                 * use the same monotonic clock as pending_release/prev_release,
                 * never the X server event timestamp. */
                rec_actions_read(rec_key_service.data,txn_actions);
                rec_key_script_refresh();
                long long pressed_at=now_ms();
                if(pending_single && prev_release &&
                   pressed_at-prev_release<=NX_REC_DOUBLE_GAP_MS &&
                   prev_tap_ms<=NX_REC_DOUBLE_PRESS_MAX_MS) {
                    double_pending=1;pending_single=0;
                } else {
                    /* A new press cancels any stale single that missed the
                     * double window; it must never flush after this gesture. */
                    double_pending=0;pending_single=0;
                }
                prev_release=0;
                continue;
            }
            if(event.xkey.keycode!=rec_code) {
                if(bf_active_txn) {
                    /* Back-focus hold: other keys (notably the shutter)
                     * go to the server's current focus while AF stays on
                     * (see custom_key_forward_chord: a mid-hold panel
                     * must not receive them as stock shutter edges).
                     * Forward in order, keep the grab and the blob press;
                     * the REC release edge below still enqueues the
                     * unconditional blob release that ends the pairing. */
                    if(custom_key_forward_chord(display,&event))forwarded++;
                    XFlush(display);
                    continue;
                }
                /* Combination during the hold: deliver that key to the
                 * server's current focus first (panel if the panel took
                 * focus mid-hold; see custom_key_forward_chord), end the
                 * grab, and drop the captured REC press. */
                if(custom_key_forward_chord(display,&event))forwarded++;
                XUngrabKeyboard(display,CurrentTime);XSync(display,False);
                int drain_fail=0;
                while(XPending(display)) {
                    XEvent queued;XNextEvent(display,&queued);
                    if((queued.type==KeyPress || queued.type==KeyRelease) &&
                       !queued.xkey.send_event && queued.xkey.keycode!=rec_code) {
                        if(custom_key_forward_chord(display,&queued))forwarded++;
                    } else if(queued.type==KeyPress && queued.xkey.keycode==rec_code) {
                        message.reason=5;drain_fail=1;break;
                    } else if(queued.type==MappingNotify) {
                        if(!rec_key_mapping_unchanged(display,&queued,&initial_mapping)){
                            message.reason=4;drain_fail=1;break;
                        }
                    } else if(queued.type==DestroyNotify || queued.type==UnmapNotify){drain_fail=1;break;}
                }
                if(drain_fail)goto failed;
                XFlush(display);active=0;pending_single=0;double_pending=0;
                rec_gesture_init(&gesture,0);txn_modifiers=0;
                fn_log("rec transaction cancelled by other key forwarded=%u",forwarded);
                continue;
            }
            if(event.type==KeyPress) {
                /* Duplicate/repeat press: the recognizer ignores it and
                 * keeps the original press time. */
                rec_gesture_feed(&gesture,1,1,(long long)event.xkey.time,0,0);
                continue;
            }
            /* Release ends the passive grab at the server; synchronous
             * checks are safe again from here. */
            alarm(1);XSync(display,False);
            if(bf_active_txn) {
                /* Unconditional pairing: focus loss, a page switch, a
                 * completed capture and MOD-panel focus during the
                 * hold all land here too. The pair is never forwarded
                 * to stock, so no outcome can start a recording. */
                rec_gesture_feed(&gesture,1,0,(long long)event.xkey.time,0,0);
                long long bf_held_ms=gesture.last_ms;
                int mod_panel=custom_key_focus_mod_panel(display,window);
                if(bf_press_outstanding) {
                    bf_press_outstanding=0;
                    if(!rec_bf_enqueue(bf_cmd_fd,'R')) {
                        struct rec_key_message note={.type='B',.reason=NX_REC_BF_RELEASE_QUEUED};
                        if(send(channel,&note,sizeof note,MSG_DONTWAIT|MSG_NOSIGNAL)!=(ssize_t)sizeof note){
                            message.reason=5;goto failed;
                        }
                    } else {
                        int enqueue_errno=errno;
                        fprintf(stderr,"NX_REC_BF_RELEASE_LOST errno=%d\n",enqueue_errno);
                        fn_log("rec bf release enqueue failed errno=%d held_ms=%lld mod_panel=%d",enqueue_errno,bf_held_ms,mod_panel);
                        if(bf_cmd_fd>=0 && enqueue_errno==EPIPE){close(bf_cmd_fd);bf_cmd_fd=-1;}
                    }
                }
                fn_log("rec bf released held_ms=%lld mod_panel_focus=%d forwarded=%u",bf_held_ms,mod_panel,forwarded);
                active=0;bf_active_txn=0;txn_modifiers=0;pending_single=0;double_pending=0;
                rec_gesture_init(&gesture,0);
                alarm(2);
                continue;
            }
            long long release_now=now_ms();
            int focus_ok=custom_key_focus(display,window);
            int shutter_ok=custom_key_shutter_clear(display,s1,s2);
            int idle=focus_ok && shutter_ok &&
                custom_key_context_ready_capture_idle(&context);
            char held_now[32];XQueryKeymap(display,held_now);
            int other_held=0;
            for(unsigned kc=0;kc<256;kc++) {
                if(kc==(unsigned)rec_code)continue;
                if((unsigned char)held_now[kc>>3]&(1u<<(kc&7))){other_held=1;break;}
            }
            int kind=rec_gesture_feed(&gesture,1,0,(long long)event.xkey.time,0,
                                      idle && !txn_modifiers && !other_held);
            alarm(2);
            long long duration=gesture.last_ms;
            /* Decide the action for a completed gesture, then the caller
             * below either forwards the stock pair or dispatches it. */
            int dispatch_action=NX_REC_STOCK,gesture_reason=0,forward_pair=1;
            if(kind==REC_GESTURE_LONG) {
                pending_single=0;double_pending=0;
                dispatch_action=txn_actions[2];gesture_reason=2;forward_pair=0;
            } else if(kind==REC_GESTURE_TAP && double_pending) {
                double_pending=0;pending_single=0;
                dispatch_action=txn_actions[1];gesture_reason=3;forward_pair=0;
            } else if(kind==REC_GESTURE_TAP && txn_actions[1]!=NX_REC_STOCK) {
                /* Hold the single tap for one double window; the flush at
                 * the loop head dispatches it if no second press arrives. */
                pending_single=1;pending_action=txn_actions[0];
                pending_pressed=pressed_event;pending_release_event=event;
                pending_release=release_now;
                prev_tap_ms=duration;prev_release=release_now;
                forward_pair=0;dispatch_action=-1;
                fn_log("rec tap pending double window held_ms=%lld",duration);
            } else if(kind==REC_GESTURE_TAP) {
                dispatch_action=txn_actions[0];gesture_reason=1;forward_pair=0;
            } else {
                pending_single=0;double_pending=0;
                fn_log("rec stock pair forwarded held_ms=%lld reject=%d "
                       "press_idle=%d release_idle=%d forwarded=%u",
                       duration,gesture.reject,gesture.press_eligible,
                       gesture.release_eligible,forwarded);
            }
            if(custom_key_focus_mod_panel(display,window)) {
                /* MOD panel took focus during the hold: drop the pair and
                 * any decided action instead of forwarding REC to stock
                 * behind the panel (the pending-tap flush above already
                 * drops on focus loss via the focus check). */
                forward_pair=0;dispatch_action=-1;
                fn_log("rec pair dropped: MOD panel focused at release");
            }
            if(forward_pair) {
                if(custom_key_forward(display,window,&pressed_event))forwarded++;
                if(custom_key_forward(display,window,&event))forwarded++;
                XFlush(display);
            } else if(dispatch_action>=0) {
                if(dispatch_action==NX_REC_STOCK || dispatch_action==NX_REC_RECORD) {
                    if(custom_key_forward(display,window,&pressed_event))forwarded++;
                    if(custom_key_forward(display,window,&event))forwarded++;
                    XFlush(display);
                    if(dispatch_action==NX_REC_RECORD) {
                        message.type='R';message.reason=(unsigned)gesture_reason;
                        message.code=(unsigned)dispatch_action;
                        message.triggered_at=release_now;message.forwarded=forwarded;
                        if(send(channel,&message,sizeof message,MSG_DONTWAIT|MSG_NOSIGNAL)!=(ssize_t)sizeof message){
                            message.reason=5;goto failed;
                        }
                    }
                    fn_log("rec %s forwarded held_ms=%lld",
                           rec_action_name(dispatch_action),duration);
                } else if(dispatch_action==NX_REC_AF_ON) {
                    if(rec_key_af_pulse(display,s1)) {
                        message.type='A';message.reason=(unsigned)gesture_reason;
                        message.code=(unsigned)dispatch_action;
                        message.triggered_at=release_now;message.forwarded=forwarded;
                        if(send(channel,&message,sizeof message,MSG_DONTWAIT|MSG_NOSIGNAL)!=(ssize_t)sizeof message){
                            message.reason=5;goto failed;
                        }
                        fn_log("rec af-on pulse held_ms=%lld",duration);
                    } else {
                        fn_log("rec af-on pulse delivery failed held_ms=%lld",duration);
                        message.reason=6;goto failed;
                    }
                } else if(rec_key_script_available()) {
                    message.type='A';message.reason=(unsigned)gesture_reason;
                    message.code=(unsigned)dispatch_action;
                    message.triggered_at=release_now;message.forwarded=forwarded;
                    if(send(channel,&message,sizeof message,MSG_DONTWAIT|MSG_NOSIGNAL)!=(ssize_t)sizeof message){
                        message.reason=5;goto failed;
                    }
                    fn_log("rec action=%s dispatched held_ms=%lld",
                           rec_action_name(dispatch_action),duration);
                } else {
                    /* Bound action whose control script is not staged:
                     * drop the press and log it. Forwarding would start a
                     * stock recording the user never asked for; the
                     * integrator stages mfw-rec-key.sh next to the panel
                     * actions, after which this branch is unreachable. */
                    fn_log("rec action=%s unavailable (script missing); press dropped",
                           rec_action_name(dispatch_action));
                }
            }
            active=0;txn_modifiers=0;
            rec_gesture_init(&gesture,0);
        }
        if(custom_key_x_error){message.reason=5;break;}
    }
failed:
    /* Closing the command pipe is the pairing guarantee on every
     * helper exit path (channel loss, X error, window loss, mapping
     * change): the worker drains queued edges in order, then its
     * EOF cleanup releases a press that never saw its release.
     * SIGKILL reaches the same state through kernel fd teardown. */
    if(bf_cmd_fd>=0){close(bf_cmd_fd);bf_cmd_fd=-1;}
    if(bf_result_fd>=0){close(bf_result_fd);bf_result_fd=-1;}
    if(display) {
        if(grabbed)XUngrabKey(display,rec_code,AnyModifier,window);
        XUngrabKeyboard(display,CurrentTime);XSync(display,False);XCloseDisplay(display);
    }
    custom_key_context_close(&context);
    if(!message.reason)message.reason=5;
    message.type='F';message.code=rec_code;message.forwarded=forwarded;
    send(channel,&message,sizeof message,MSG_DONTWAIT|MSG_NOSIGNAL);
    fn_log("rec-key helper exit reason=%u forwarded=%u",message.reason,forwarded);
    close(channel);_exit(0);
}

static int rec_key_allowed(void) {
    return rec_key_service.enabled && !media_paused && !stopping &&
        nx_mod_root_valid(rec_key_service.runtime);
}
/* Killing the helper also closes its back-focus command pipe, so
 * the serializer worker releases any outstanding press (EOF path)
 * even though this supervisor never waits for it. */
static void rec_key_shutdown(void) {
    if(rec_key_service.fd>=0){close(rec_key_service.fd);rec_key_service.fd=-1;}
    if(rec_key_service.pid && !rec_key_service.terminating) {
        kill(rec_key_service.pid,SIGKILL);rec_key_service.terminating=1;
    }
    rec_key_service.armed=0;
}
static void rec_key_init(void) {
    const char *disabled=getenv("NX_REMOTE_REC_KEY");
    const char *root=getenv("NX300M_MOD_ROOT");
    const char *source=getenv("NX300M_MOD_SOURCE_ROOT");
    rec_key_service.enabled=!(disabled && !strcmp(disabled,"0")) && nx_mod_root_valid(root);
    snprintf(rec_key_service.runtime,sizeof rec_key_service.runtime,"%s",root&&*root?root:"");
    snprintf(rec_key_service.data,sizeof rec_key_service.data,"%s",
             source&&*source?source:root?root:"");
    fn_log("rec key init enabled=%d runtime=%s data=%s",
        rec_key_service.enabled,rec_key_service.runtime[0]?rec_key_service.runtime:"(unset)",
        rec_key_service.data[0]?rec_key_service.data:"(unset)");
}
/* Supervisor dispatch for script actions. The child has already made the
 * release-time decision; a live panel/action/cycle makes this press a
 * logged no-op instead of a queued second trigger. */
static void rec_key_dispatch(int action,long long triggered_at) {
    const char *word=NULL;
    if(action==NX_REC_PREVIEW)word="preview-toggle";
    else if(action==NX_REC_RAW_JPEG)word="raw-jpeg-toggle";
    else if(action==NX_REC_AF_CENTRE)word="af-centre";
    else if(action==NX_REC_MF_ZOOM)word="mf-zoom";
    else return;
    if(panel_shortcut.pid) {
        fn_log("rec action=%s ignored: panel pid=%ld alive",word,(long)panel_shortcut.pid);
        return;
    }
    if(menu_key_service.action_pid) {
        fn_log("rec action=%s ignored: action pid=%ld alive",word,(long)menu_key_service.action_pid);
        return;
    }
    if(menu_key_service.cycle_pid) {
        fn_log("rec action=%s ignored: cycle pid=%ld alive",word,(long)menu_key_service.cycle_pid);
        return;
    }
    char script[PATH_MAX];
    if(snprintf(script,sizeof script,"%s/%s",rec_key_service.runtime,NX_REC_SCRIPT_NAME)>=(int)sizeof script)return;
    fn_log("rec action=%s triggered_at=%lld",word,triggered_at);
    menu_key_launch_script_action(script,word);
    if(menu_key_service.action_pid)rec_key_service.triggers++;
}
static void rec_key_poll(void) {
    long long now=now_ms();
    if(rec_key_service.pid) {
        int status;pid_t reaped=waitpid(rec_key_service.pid,&status,WNOHANG);
        if(reaped==rec_key_service.pid || (reaped<0 && errno==ECHILD)) {
            struct rec_key_message final;
            for(unsigned i=0;rec_key_service.fd>=0 && i<16;i++) {
                if(recv(rec_key_service.fd,&final,sizeof final,MSG_DONTWAIT)!=(ssize_t)sizeof final)break;
                if(final.type=='F'){
                    rec_key_service.reason=final.reason;rec_key_service.code=final.code;
                    rec_key_service.forwarded=final.forwarded;
                } else if(final.type=='B'){
                    if(final.reason==NX_REC_BF_PRESS_QUEUED){rec_key_service.bf_presses++;rec_key_service.bf_outstanding=1;}
                    else if(final.reason==NX_REC_BF_RELEASE_QUEUED){rec_key_service.bf_releases++;rec_key_service.bf_outstanding=0;}
                    else if(final.reason==NX_REC_BF_PRESS_RESULT||final.reason==NX_REC_BF_RELEASE_RESULT){
                        rec_key_service.bf_last_rc=(int)final.code;
                        if(final.code)rec_key_service.bf_failures++;
                    }
                }
            }
            rec_key_service.pid=0;rec_key_service.terminating=0;rec_key_shutdown();
            rec_key_service.bf_outstanding=0;
            rec_key_service.failures++;rec_key_service.retry=now+5000;
            fn_log("rec-key helper exited pid=%ld status=%d failures=%u retry_ms=%lld",
                   (long)reaped,status,rec_key_service.failures,rec_key_service.retry);
        }
    }
    if(!rec_key_allowed()){rec_key_shutdown();return;}
    if(rec_key_service.pid && !rec_key_service.terminating) {
        for(unsigned i=0;i<16;i++) {
            struct rec_key_message message;
            ssize_t size=recv(rec_key_service.fd,&message,sizeof message,MSG_DONTWAIT);
            if(size<0 && (errno==EAGAIN || errno==EWOULDBLOCK))break;
            if(size!=(ssize_t)sizeof message){rec_key_shutdown();break;}
            rec_key_service.heartbeat=now;
            /* 'B' notes carry a back-focus rc/op in code, not the keycode. */
            if(message.type!='B'){rec_key_service.code=message.code;rec_key_service.forwarded=message.forwarded;}
            if(message.type=='H') {
                rec_key_service.armed=message.reason==1||message.reason==2;
            } else if(message.type=='A') {
                if(message.code==(unsigned)NX_REC_AF_ON) {
                    /* The child already pulsed S1; count and log only. */
                    rec_key_service.triggers++;
                    fn_log("rec af-on delivered by helper");
                } else rec_key_dispatch((int)message.code,message.triggered_at);
            } else if(message.type=='B') {
                /* The serializer worker already owns execution; these
                 * are edge/result reports for status only. A failed
                 * press/release stays visible here (and in the blob
                 * status the UI reads) until the user turns
                 * back-focus off in the panel, which restores the
                 * stock half-press; nothing is force-cleared. */
                if(message.reason==NX_REC_BF_PRESS_QUEUED){rec_key_service.bf_presses++;rec_key_service.bf_outstanding=1;}
                else if(message.reason==NX_REC_BF_RELEASE_QUEUED){rec_key_service.bf_releases++;rec_key_service.bf_outstanding=0;}
                else if(message.reason==NX_REC_BF_PRESS_RESULT||message.reason==NX_REC_BF_RELEASE_RESULT){
                    rec_key_service.bf_last_rc=(int)message.code;
                    if(message.code){rec_key_service.bf_failures++;fn_log("rec bf %s failed rc=%u",message.reason==NX_REC_BF_PRESS_RESULT?"press":"release",message.code);}
                }
            } else if(message.type=='R') {
                rec_key_service.triggers++;
                fn_log("rec record forwarded by helper");
            } else if(message.type=='F'){
                rec_key_service.reason=message.reason;rec_key_service.bf_outstanding=0;rec_key_shutdown();break;
            }
        }
        if(rec_key_service.pid && !rec_key_service.terminating &&
           now-rec_key_service.heartbeat>NX_REC_KEY_HEARTBEAT_TIMEOUT_MS){
            fn_log("rec-key helper heartbeat timeout");rec_key_shutdown();
        }
    }
    if(!rec_key_service.pid && now>=rec_key_service.retry) {
        int sockets[2];
        if(socketpair(AF_UNIX,SOCK_DGRAM,0,sockets)) rec_key_service.retry=now+5000;
        else {
            fcntl(sockets[0],F_SETFD,FD_CLOEXEC);fcntl(sockets[1],F_SETFD,FD_CLOEXEC);
            pid_t parent=getpid(),child=fork();
            if(!child){close(sockets[0]);rec_key_child(sockets[1],parent);}
            close(sockets[1]);
            if(child<0){fn_log("rec-key fork failed errno=%d",errno);close(sockets[0]);rec_key_service.retry=now+5000;}
            else {
                rec_key_service.pid=child;rec_key_service.fd=sockets[0];
                rec_key_service.heartbeat=now;rec_key_service.armed=0;
                rec_key_service.code=rec_key_service.reason=0;
                fn_log("rec-key helper spawned pid=%ld",(long)child);
            }
        }
    }
}
static void rec_key_status(char *json,size_t size) {
    int actions[3];rec_actions_read(rec_key_service.data,actions);
    const char *state=!rec_key_service.enabled?"disabled":!rec_key_allowed()?"paused":
        rec_key_service.terminating?"terminating":!rec_key_service.pid?"unavailable":
        rec_key_service.armed?"armed":"ready";
    int bf_enabled=rec_bf_enabled_supervisor();
    snprintf(json,size,"{\"enabled\":%s,\"state\":\"%s\",\"rec_keycode\":%u,\"helper_pid\":%ld,"
        "\"armed\":%s,\"short_action\":\"%s\",\"double_action\":\"%s\",\"long_action\":\"%s\","
        "\"triggers\":%u,\"forwarded\":%u,\"failures\":%u,\"reason\":%u,"
        "\"back_focus\":%s,\"bf_active\":%s,\"bf_presses\":%u,\"bf_releases\":%u,"
        "\"bf_failures\":%u,\"bf_last_rc\":%d}",
        rec_key_service.enabled?"true":"false",state,rec_key_service.code,
        (long)rec_key_service.pid,rec_key_service.armed?"true":"false",
        rec_action_name(actions[0]),rec_action_name(actions[1]),rec_action_name(actions[2]),
        rec_key_service.triggers,rec_key_service.forwarded,rec_key_service.failures,
        rec_key_service.reason,bf_enabled?"true":"false",
        rec_key_service.bf_outstanding?"true":"false",rec_key_service.bf_presses,
        rec_key_service.bf_releases,rec_key_service.bf_failures,rec_key_service.bf_last_rc);
}
#endif
