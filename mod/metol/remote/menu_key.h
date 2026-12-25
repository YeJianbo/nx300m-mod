/* Passive Fn, MENU or Custom hold/release entry, independent of the capture X
 * client. One selected evdev entry only, no evdev grab or injection.
 * Custom reads stock context once per release: a short press stays out of
 * playback so album Delete is untouched, a long press may enter from
 * capture or playback. The short/long/double MOD actions come from
 * .state/panel-key-short, .state/panel-key-long and
 * .state/panel-key-double; absent or invalid files keep lut/menu/none.
 * Only a configured double delays the single tap.
 *
 * Independent of the evdev entry, fn_srw_child (below) conditionally grabs
 * XF86HomePage and Menu on the stock window through X11: stock 1.15 acts
 * on the Fn press itself in playback (single view destructs into Photo
 * Edit), so a passive release-only check can never see that context still
 * standing. The grab is installed only while its condition holds (playback
 * photo-single for Fn, or a configured Fn/MENU long action) and only
 * while the stock window is focused; every captured press is either
 * consumed by a verified long hold or forwarded to stock exactly once as
 * the saved press/release pair. Grab failure leaves the key stock. */
#ifndef NX_REMOTE_MENU_KEY_H
#define NX_REMOTE_MENU_KEY_H
#include <linux/input.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include "shortcut_actions.h"
#include "fn_srw_gesture.h"

/* Idle helper cadence: one heartbeat and one poll wake per interval. The
 * parent heartbeat timeout stays synchronized with it. */
#define NX_MENU_KEY_IDLE_MS 1000
#define NX_MENU_KEY_HEARTBEAT_TIMEOUT_MS 3000
#define NX_MENU_KEY_WINDOW_CHECK_MS 20000

struct menu_key_message { unsigned char type, reason; unsigned int code; long long triggered_at; };
/* Physical key entry, selected by NX_REMOTE_PANEL_KEY: f=Fn, m=MENU, c=Custom.
 * Fn keeps its stock function untouched; Custom carries the mod gestures. */
static struct {
    int enabled, fd, terminating;
    char mode;
    pid_t pid, cycle_pid, action_pid, srw_pid;
    unsigned int reason, code, triggers, cycles, failures;
    /* fn_srw_child supervision: separate socket/pid so its life never
     * disturbs the evdev helper. srw_armed mirrors the last heartbeat
     * (a grab is installed). While the X11 child is alive it owns every
     * Fn/Menu long decision in all modes; the evdev f/m long dispatch
     * below is a fallback for when no X11 child exists at all, never a
     * second source for the same press. */
    int srw_fd, srw_terminating, srw_armed;
    unsigned int srw_reason, srw_code, srw_triggers, srw_failures;
    long long srw_heartbeat, srw_retry;
    long long heartbeat, retry;
    /* IDLE-CHECK: cached resource answer plus probe counters. */
    int resources;
    long long resource_at;
    unsigned int resource_checks, resource_probes;
    /* RAM runtime that owns the staged scripts, and the SD card tree that owns
     * .state, the same split the Wi-Fi key uses. */
    char runtime[192], data[192];
} menu_key_service = {.fd = -1, .srw_fd = -1, .mode = 'f', .resource_at = -1};

static int menu_key_bit(const unsigned char *bits, unsigned code) {
    return !!(bits[code/8] & (1u << (code%8)));
}
static int menu_key_device(const char *path, unsigned code, unsigned char *held, size_t held_size) {
    unsigned char capabilities[(KEY_MAX+8)/8] = {0};
    int fd = open(path, O_RDONLY|O_NONBLOCK|O_CLOEXEC);
    if (fd < 0) return -1;
    if (ioctl(fd, EVIOCGBIT(EV_KEY,sizeof capabilities), capabilities) < 0 ||
        !menu_key_bit(capabilities,code) || ioctl(fd,EVIOCGKEY(held_size),held) < 0) {
        close(fd);return -1;
    }
    return fd;
}
static void menu_key_child(int channel, pid_t parent) {
    struct menu_key_message message = {.type='H', .reason=1};
    char mode=menu_key_service.mode;
    signal(SIGINT,SIG_DFL);signal(SIGTERM,SIG_DFL);signal(SIGCHLD,SIG_DFL);
    struct sigaction deadline = {0};deadline.sa_handler=custom_key_deadline;
    sigemptyset(&deadline.sa_mask);sigaction(SIGALRM,&deadline,NULL);alarm(2);
    if (prctl(PR_SET_PDEATHSIG,SIGKILL) || getppid()!=parent) _exit(125);
    prctl(PR_SET_NAME,"nx-menu-key",0,0,0);
    fn_log("helper start mode=%c",mode);
    int duplicate=dup(channel);
    if (duplicate<0 || dup2(duplicate,3)<0) _exit(120);
    if (duplicate!=3) close(duplicate);
    DIR *fds=opendir("/proc/self/fd");if(!fds)_exit(120);
    int scan=dirfd(fds);struct dirent *entry;
    while((entry=readdir(fds))) {
        char *end;long fd=strtol(entry->d_name,&end,10);
        if(*entry->d_name && !*end && fd>3 && fd<=INT_MAX && fd!=scan)close((int)fd);
    }
    closedir(fds);channel=3;fcntl(channel,F_SETFD,FD_CLOEXEC);
    /* Xorg's evdev driver maps Linux codes at +8. Resolve the current Menu
     * keysym once, then close X11; no polling or focus operations follow. */
    Display *mapping=XOpenDisplay(NULL);
    if(!mapping){fn_log("helper x11 open failed display=%s",getenv("DISPLAY")?getenv("DISPLAY"):"(unset)");goto failed;}
    const char *sym_names[]={"XF86HomePage","Menu","KP_Delete","Super_L","Super_R"};
    KeySym symbols[5];unsigned nsyms=0;
    symbols[nsyms++]=menu_key_service.mode=='c' ? XStringToKeysym("KP_Delete")
                   : menu_key_service.mode=='m' ? XK_Menu : XStringToKeysym("XF86HomePage");
    if(menu_key_service.mode=='c')
        symbols[nsyms++]=XStringToKeysym("Super_L"),symbols[nsyms++]=XStringToKeysym("Super_R");
    KeyCode mapped[5]={0};unsigned ncodes=0;
    for(unsigned i=0;i<nsyms;i++) {
        if(!symbols[i]) continue;
        KeyCode code=XKeysymToKeycode(mapping,symbols[i]);
        if(code>=8) mapped[ncodes++]=(unsigned)(code-8);
    }
    XCloseDisplay(mapping);
    if(!ncodes){fn_log("helper keysym unresolved candidates=%u",nsyms);goto failed;}
    const char *paths[]={"/dev/input/event0","/dev/event0","/dev/input/event1","/dev/event1"};
    int device=-1;
    unsigned char held[(KEY_MAX+8)/8]={0};
    message.reason=2;
    for(unsigned c=0;c<ncodes && device<0;c++) {
        for(unsigned i=0;i<sizeof paths/sizeof *paths;i++) {
            int saved=errno;
            device=menu_key_device(paths[i],mapped[c],held,sizeof held);
            if(device>=0)break;
            fn_log("helper device %s rejected errno=%d code=%u",paths[i],errno,mapped[c]);
            errno=saved;
        }
        if(device>=0) message.code=mapped[c];
    }
    if(device<0){fn_log("helper no evdev device carries code=%u (first candidate)",mapped[0]);goto failed;}
    fprintf(stderr,"%s code=%u hold_ms=1200 input=passive\n",
        menu_key_service.mode=='c'?"NX_CUSTOM_KEY_READY":menu_key_service.mode=='m'?"NX_MENU_KEY_READY":"NX_FN_KEY_READY",message.code);
    fn_log("helper ready mode=%c code=%u",mode,message.code);
    message.reason=0;
    int pressed=0,cancelled=0,wait_release=menu_key_bit(held,message.code),suppress_trigger=0;
    /* Custom double-tap state. `double_enabled` is read once per press so a
     * config change never splits one gesture; `pending_single` holds the first
     * tap until the double window closes. */
    int double_enabled=0,double_pending=0,pending_single=0;
    uint32_t press_folder=0,press_number=0;
    long long pressed_at=0,prev_press=0,prev_release=0,beat=0,pending_release=0;
    for(;;) {
        alarm(2);
        long long now=now_ms();
        if(now-beat>=NX_MENU_KEY_IDLE_MS) {
            message.type='H';
            if(send(channel,&message,sizeof message,MSG_DONTWAIT|MSG_NOSIGNAL)!=(ssize_t)sizeof message)break;
            beat=now;
        }
        struct pollfd descriptors[2]={{channel,POLLIN,0},{device,POLLIN,0}};
        /* Input and parent shutdown wake poll immediately. The only idle
         * deadline is the heartbeat. Its idle interval stays inside the
         * two-second X11 deadline and the supervisor's heartbeat timeout,
         * without an extra wakeup between heartbeats. A pending single tap
         * pulls the deadline in to its double-window edge. */
        long long wait_ms=NX_MENU_KEY_IDLE_MS-(now-beat);
        if(mode=='c' && pending_single) {
            long long due=pending_release+NX_SHORTCUT_DOUBLE_GAP_MS-now;
            if(due<0)due=0;
            if(due<wait_ms)wait_ms=due;
        }
        if(wait_ms<0)wait_ms=0;
        alarm(0);int result=poll(descriptors,2,(int)wait_ms);alarm(2);
        if(result<0){if(errno==EINTR)continue;break;}
        if(descriptors[0].revents || (descriptors[1].revents&(POLLHUP|POLLERR|POLLNVAL)))break;
        /* Bound each batch even under a noisy device. Each reader has its own
         * evdev queue, so these reads never consume stock application's keys. */
        for(unsigned i=0;i<64;i++) {
            struct input_event event;ssize_t size=read(device,&event,sizeof event);
            if(size<0 && (errno==EAGAIN || errno==EWOULDBLOCK))break;
            if(size<0 && errno==EINTR)continue;
            if(size!=(ssize_t)sizeof event)goto closed;
            if(event.type==EV_SYN && event.code==SYN_DROPPED) {
                pressed=0;wait_release=1;memset(held,0,sizeof held);
                pending_single=0;double_pending=0;continue;
            }
            if(event.type!=EV_KEY)continue;
            if(event.code>KEY_MAX)continue;
            if(event.value==1)held[event.code/8]|=1u<<(event.code%8);
            else if(event.value==0)held[event.code/8]&=~(1u<<(event.code%8));
            if(event.code!=message.code) {
                if(event.value==1)cancelled=1;
                continue;
            }
            if(wait_release){if(event.value==0)wait_release=0;continue;}
            if(event.value==1 && !pressed) {
                pressed=1;cancelled=0;pressed_at=now_ms();
                for(unsigned key=0;key<=KEY_MAX;key++)
                    if(key!=message.code && menu_key_bit(held,key)){cancelled=1;break;}
                /* Fn mode: double short tap dispatches zero-UI cycling. Custom
                 * mode decides at press time whether this press completes a
                 * configured double; the release then dispatches exactly one
                 * action. The recognizer is the Fn timing above. */
                if(mode!='c' && !cancelled && !wait_release && prev_release &&
                    pressed_at-prev_release<=500 && prev_release-prev_press<=350) {
                    message.type='D';message.triggered_at=pressed_at;
                    if(send(channel,&message,sizeof message,MSG_DONTWAIT|MSG_NOSIGNAL)==(ssize_t)sizeof message) {
                        fn_log("double tap dispatched");
                        suppress_trigger=1;prev_press=prev_release=0;
                    }
                } else if(mode!='c') { prev_press=pressed_at;prev_release=0; }
                else {
                    /* The stock Delete action can change playback UI during the
                     * hold. Bind the gesture to the photo before that change. */
                    press_folder=press_number=0;
                    struct custom_key_context press_context;
                    if(!cancelled&&custom_key_context_open(&press_context)){
                        custom_key_context_ready_playback_photo_id(&press_context,&press_folder,&press_number);
                        custom_key_context_close(&press_context);
                    }
                    double_enabled=shortcut_action_read(menu_key_service.data,
                        NX_SHORTCUT_DOUBLE_STATE,NX_SHORTCUT_NONE)!=NX_SHORTCUT_NONE;
                    if(!cancelled && !wait_release && pending_single && prev_release &&
                       pressed_at-prev_release<=NX_SHORTCUT_DOUBLE_GAP_MS &&
                       prev_release-prev_press<=NX_SHORTCUT_DOUBLE_PRESS_MS) {
                        /* Second tap of a configured double: the held single is
                         * consumed, so only the double can dispatch. */
                        double_pending=1;pending_single=0;
                    } else double_pending=0;
                    prev_press=pressed_at;prev_release=0;
                }
                fn_log("key press held_others=%d",cancelled);
            } else if(event.value==0) {
                long long released=now_ms(),duration=released-pressed_at;
                int tap=pressed && !cancelled && !suppress_trigger && duration>=40 && duration<1200;
                int hold=pressed && !cancelled && !suppress_trigger && duration>=1200 && duration<=10000;
                if(mode=='c') {
                    struct custom_key_context context;
                    if(hold) {
                        double_pending=0;
                        int opened=custom_key_context_open(&context);
                        uint32_t state=0,ui=0,run=0,folder=0,number=0;
                        /* Playback SRW needs a verified still-photo playback page;
                         * liveview keeps the configured MOD long action. Video,
                         * thumbnail/menu/popup and unreadable contexts keep stock. */
                        int playback=opened&&custom_key_context_ready_playback_photo(&context);
                        int allowed=playback||(opened&&custom_key_context_ready(&context,0));
                        if(opened){
                            custom_key_context_read(&context,0x4c9c64,&state,4);
                            custom_key_context_read_ui_run(&context,&ui,&run);
                        }
                        if(press_folder){
                            allowed=playback&&custom_key_context_ready_playback_photo_id(&context,&folder,&number)
                                    &&folder==press_folder&&number==press_number;
                        }
                        custom_key_context_close(&context);
                        if(allowed) {
                            message.type=playback?'S':'T';message.triggered_at=released;
                            if(send(channel,&message,sizeof message,MSG_DONTWAIT|MSG_NOSIGNAL)!=(ssize_t)sizeof message)goto closed;
                            fprintf(stderr,"NX_CUSTOM_KEY_TRIGGER held_ms=%lld release_ms=%lld\n",duration,released);
                            fn_log("trigger held_ms=%lld",duration);
                        } else fn_log("custom hold kept stock held_ms=%lld state=%08x ui=%u run=%x photo=%u/%u stage=%d errno=%d",
                                      duration,state,ui,run,press_folder,press_number,context.failure,context.error);
                    } else if(tap) {
                        int allowed=custom_key_context_open(&context)&&custom_key_context_ready(&context,0);
                        custom_key_context_close(&context);
                        if(double_pending) {
                            double_pending=0;
                            if(allowed) {
                                message.type='X';message.triggered_at=released;
                                if(send(channel,&message,sizeof message,MSG_DONTWAIT|MSG_NOSIGNAL)==(ssize_t)sizeof message)
                                    fn_log("custom double dispatched held_ms=%lld",duration);
                                else goto closed;
                            } else fn_log("custom double kept stock outside preview held_ms=%lld",duration);
                        } else if(double_enabled && duration<=NX_SHORTCUT_DOUBLE_PRESS_MS) {
                            /* Only a qualifying first tap can become a double.
                             * Longer taps dispatch immediately on release. */
                            if(allowed) {
                                pending_single=1;pending_release=released;
                                fn_log("custom tap pending double window held_ms=%lld",duration);
                            } else fn_log("custom tap kept stock outside preview held_ms=%lld",duration);
                        } else if(allowed) {
                            message.type='D';message.triggered_at=released;
                            if(send(channel,&message,sizeof message,MSG_DONTWAIT|MSG_NOSIGNAL)==(ssize_t)sizeof message)
                                fn_log("custom tap dispatched held_ms=%lld",duration);
                            else goto closed;
                        } else fn_log("custom tap kept stock outside preview held_ms=%lld",duration);
                    } else double_pending=0;
                    prev_release=pressed?released:prev_release;
                } else if(hold) {
                    /* Fn/MENU keep the original unconditional hold dispatch. */
                    message.type='T';message.triggered_at=released;
                    if(send(channel,&message,sizeof message,MSG_DONTWAIT|MSG_NOSIGNAL)!=(ssize_t)sizeof message)goto closed;
                    fprintf(stderr,"%s held_ms=%lld release_ms=%lld\n",
                        mode=='m'?"NX_MENU_KEY_TRIGGER":"NX_FN_KEY_TRIGGER",duration,released);
                    fn_log("trigger held_ms=%lld",duration);
                } else
                    fn_log("key release held_ms=%lld cancelled=%d suppressed=%d in_window=%d",
                        pressed?duration:-1,cancelled,suppress_trigger,duration>=1200&&duration<=10000);
                if(mode!='c' && !suppress_trigger) prev_release=pressed?released:prev_release;
                suppress_trigger=0;
                pressed=0;
            }
        }
        /* Flush a held single tap once its double window closes. The context is
         * re-checked so a tap that started in preview but moved into playback is
         * dropped instead of opening a panel there. */
        if(mode=='c' && pending_single && now_ms()-pending_release>=NX_SHORTCUT_DOUBLE_GAP_MS) {
            pending_single=0;
            struct custom_key_context context;
            int allowed=custom_key_context_open(&context)&&custom_key_context_ready(&context,0);
            custom_key_context_close(&context);
            if(allowed) {
                message.type='D';message.triggered_at=pending_release;
                if(send(channel,&message,sizeof message,MSG_DONTWAIT|MSG_NOSIGNAL)==(ssize_t)sizeof message)
                    fn_log("custom tap dispatched after double window");
                else goto closed;
            } else fn_log("custom pending tap kept stock outside preview");
        }
    }
closed:
    close(device);message.reason=3;
failed:
    fprintf(stderr,"%s reason=%u code=%u errno=%d\n",
        menu_key_service.mode=='c'?"NX_CUSTOM_KEY_UNAVAILABLE":menu_key_service.mode=='m'?"NX_MENU_KEY_UNAVAILABLE":"NX_FN_KEY_UNAVAILABLE",message.reason,message.code,errno);
    fn_log("helper exit reason=%u code=%u errno=%d",message.reason,message.code,errno);
    message.type='F';send(channel,&message,sizeof message,MSG_DONTWAIT|MSG_NOSIGNAL);
    close(channel);_exit(0);
}
/* ---- Conditional X11 Fn/MENU grab helper (fn_srw_child) ----
 * Reuses the custom_key.h X11 statics (same translation unit): passive
 * async grabs on the stock window, saved-pair forwarding, shutter-clear
 * and mapping snapshots. Installed grabs, by key:
 *   Fn    - while the stock context is a playback photo-single (fixed
 *           SRW on a verified long hold; wins over any Fn-long setting),
 *           or while .state/panel-key-fn-long names an action.
 *   Menu  - while .state/panel-key-menu-long names an action, in any
 *           stock context including playback photo-single.
 * Both additionally require the stock window focused and neither shutter
 * stage held. With no condition met nothing is grabbed and both keys keep
 * their exact stock behaviour. A captured press is consumed only by the
 * release-time decision in fn_srw_child; anything else forwards the saved
 * press/release pair to the stock window, in order, exactly once. */
static int fn_srw_mapping_snapshot(Display *display,struct custom_key_mapping *snapshot,
                                   KeyCode *menu_code) {
    const KeySym symbols[3]={XStringToKeysym("XF86HomePage"),XK_Super_L,XK_Super_R};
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
    *menu_code=XKeysymToKeycode(display,XK_Menu);
    if(!*menu_code)return 0;
    int width;KeySym *mapping=XGetKeyboardMapping(display,*menu_code,1,&width);
    if(!mapping)return 0;
    KeySym level0=width>0?mapping[0]:0;XFree(mapping);
    return level0==XK_Menu && !custom_key_x_error;
}
static int fn_srw_mapping_unchanged(Display *display,XEvent *event,
                                    const struct custom_key_mapping *initial,
                                    KeyCode menu_code) {
    if(event->xmapping.request==MappingPointer)return 1;
    if(event->xmapping.request!=MappingKeyboard && event->xmapping.request!=MappingModifier)return 0;
    XRefreshKeyboardMapping(&event->xmapping);
    struct custom_key_mapping current;KeyCode menu_now=0;
    if(!fn_srw_mapping_snapshot(display,&current,&menu_now))return 0;
    if(menu_now!=menu_code)return 0;
    for(unsigned i=0;i<3;i++)
        if(current.code[i]!=initial->code[i] || current.level0[i]!=initial->level0[i] ||
            current.modifiers[i]!=initial->modifiers[i])return 0;
    return 1;
}
static void fn_srw_child(int channel,pid_t parent) {
    struct menu_key_message message={.type='H',.reason=1};
    struct custom_key_context context;
    Display *display=NULL;Window window=None;
    KeyCode fn_code=0,menu_code=0,s1=0,s2=0;
    XEvent pressed_event={0};
    struct fn_srw_gesture gesture;
    int fn_grabbed=0,menu_grabbed=0,active=0,active_menu=0,txn_modifiers=0;
    int waiting_fn=0,waiting_menu=0,fn_armed_photo_page=0;
    int custom_grabbed=0,active_custom=0;
    long long custom_retry=0;
    KeyCode custom_code=0;
    struct custom_key_mapping custom_mapping;
    uint32_t arm_folder=0,arm_number=0;
    unsigned forwarded=0,cancelled_txns=0;
    long long beat=0,arm_check=0,window_check=0,grab_retry_fn=0,grab_retry_menu=0;
    struct nx_idle_bindings idle={-1,0};
    int optional_grabs=0,fn_setting=NX_SHORTCUT_NONE,menu_setting=NX_SHORTCUT_NONE;
    fn_srw_gesture_init(&gesture,0);
    signal(SIGINT,SIG_DFL);signal(SIGTERM,SIG_DFL);signal(SIGCHLD,SIG_DFL);
    struct sigaction deadline={0};deadline.sa_handler=custom_key_deadline;
    sigemptyset(&deadline.sa_mask);sigaction(SIGALRM,&deadline,NULL);alarm(2);
    if(prctl(PR_SET_PDEATHSIG,SIGKILL) || getppid()!=parent)_exit(125);
    prctl(PR_SET_NAME,"nx-fn-srw",0,0,0);
    fn_log("fn-srw helper start");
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
    if(!fn_srw_mapping_snapshot(display,&initial_mapping,&menu_code))goto failed;
    fn_code=initial_mapping.code[0];s1=initial_mapping.code[1];s2=initial_mapping.code[2];
    message.code=fn_code;
    if(menu_key_service.mode=='c'&&custom_key_mapping_snapshot(display,&custom_mapping)
       &&custom_mapping.code[0]!=fn_code&&custom_mapping.code[0]!=menu_code)
        custom_code=custom_mapping.code[0];
    XSelectInput(display,window,StructureNotifyMask|KeyReleaseMask);
    char held[32];XQueryKeymap(display,held);
    waiting_fn=!!((unsigned char)held[fn_code>>3]&(1u<<(fn_code&7)));
    waiting_menu=!!((unsigned char)held[menu_code>>3]&(1u<<(menu_code&7)));
    fprintf(stderr,"NX_FN_SRW_READY fn_code=%u menu_code=%u waiting_fn=%d waiting_menu=%d\n",
            fn_code,menu_code,waiting_fn,waiting_menu);
    fn_log("fn-srw helper ready fn_code=%u menu_code=%u waiting_fn=%d waiting_menu=%d",
           fn_code,menu_code,waiting_fn,waiting_menu);
    message.reason=0;window_check=now_ms();
    for(;;) {
        alarm(2);
        long long now=now_ms();
        if(now-beat>=NX_MENU_KEY_IDLE_MS) {
            message.type='H';message.code=fn_code;
            message.reason=active?3:(fn_grabbed&&menu_grabbed)?2:(fn_grabbed||menu_grabbed)?1:0;
            if(send(channel,&message,sizeof message,MSG_DONTWAIT|MSG_NOSIGNAL)!=(ssize_t)sizeof message)break;
            beat=now;
        }
        if(!active && now-arm_check>=400) {
            arm_check=now;
            /* A binding change must not reuse the monitor identity cache:
             * re-reading the bindings also forces a fresh process check. */
            if(!nx_idle_bindings_unchanged(&idle,menu_key_service.data,now)) {
                custom_key_context_identity_reset(&context);
                fn_setting=shortcut_action_read(menu_key_service.data,
                    NX_SHORTCUT_FN_LONG_STATE,NX_SHORTCUT_NONE);
                menu_setting=shortcut_action_read(menu_key_service.data,
                    NX_SHORTCUT_MENU_LONG_STATE,NX_SHORTCUT_NONE);
                optional_grabs=fn_setting!=NX_SHORTCUT_NONE||menu_setting!=NX_SHORTCUT_NONE;
            }
            arm_folder=arm_number=0;
            unsigned int prior_failure=context.failure_count;
            if(!custom_key_context_identity_monitored(&context,now,NX_CUSTOM_KEY_IDENTITY_TTL_MS)){
                message.reason=1;goto failed;
            }
            uint32_t state=0;
            int photo=custom_key_context_sample_playback_photo_id_identified(&context,&arm_folder,&arm_number,&state);
            int playback_photo=photo;
            /* A confirmed playback state can still need the photo-page
             * check when its DCF number is missing. Live view needs no
             * second read of the same state. */
            if(!photo && state==0x4da0f0)
                playback_photo=custom_key_context_ready_playback_photo_identified(&context);
            /* Quick invalidation stays fresh: a context read failure must not
             * wait out the monitor TTL before retiring the helper. */
            if(context.failure_count!=prior_failure &&
               !custom_key_context_identity(&context)){message.reason=1;goto failed;}
            int focus_ok=(optional_grabs||playback_photo)&&custom_key_focus(display,window);
            int shutter_ok=focus_ok && custom_key_shutter_clear(display,s1,s2);
            photo=photo&&shutter_ok;
            playback_photo=playback_photo&&shutter_ok;
            fn_armed_photo_page=playback_photo;
            int want_fn=!waiting_fn && now>=grab_retry_fn && focus_ok && shutter_ok &&
                (playback_photo || fn_setting!=NX_SHORTCUT_NONE);
            int want_menu=!waiting_menu && now>=grab_retry_menu && focus_ok && shutter_ok &&
                menu_setting!=NX_SHORTCUT_NONE;
            /* On a playback still-photo page a stock Custom press can enter
             * Delete before the passive reader sees release. Hold the X pair
             * here (even without a locatable folder/number, so the passive
             * reader can open the manual SRW list). The passive reader remains
             * the sole Custom dispatcher. */
            int want_custom=0;
            if(playback_photo&&custom_code&&now>=custom_retry){
                int action=shortcut_action_read(menu_key_service.data,NX_SHORTCUT_LONG_STATE,NX_SHORTCUT_MENU);
                want_custom=action==NX_SHORTCUT_MENU||action==NX_SHORTCUT_LUT;
            }
            if(want_custom&&!custom_grabbed){
                XQueryKeymap(display,held);
                if(!((unsigned char)held[custom_code>>3]&(1u<<(custom_code&7)))){
                    if(custom_key_grab(display,window,custom_code))custom_grabbed=1;
                    else {custom_retry=now+1000;custom_key_x_error=0;}
                }
            }else if(!want_custom&&custom_grabbed){
                XUngrabKey(display,custom_code,AnyModifier,window);
                XSync(display,False);custom_grabbed=0;
            }
            if(want_fn && !fn_grabbed) {
                if(custom_key_grab(display,window,fn_code)){
                    fn_grabbed=1;
                    fn_log("fn grab armed photo=%d fn_long=%d page=%d",photo,fn_setting,playback_photo);
                } else {
                    /* Another client (or stock's own property grab) owns
                     * the key: leave it stock and retry later. */
                    grab_retry_fn=now+1000;custom_key_x_error=0;
                    fn_log("fn grab unavailable; stock Fn untouched");
                }
            } else if(!want_fn && fn_grabbed) {
                XUngrabKey(display,fn_code,AnyModifier,window);XSync(display,False);
                fn_grabbed=0;fn_log("fn grab released photo=%d fn_long=%d page=%d",photo,fn_setting,playback_photo);
            }
            if(want_menu && !menu_grabbed) {
                if(custom_key_grab(display,window,menu_code)){
                    menu_grabbed=1;
                    fn_log("menu grab armed menu_long=%d",menu_setting);
                } else {
                    grab_retry_menu=now+1000;custom_key_x_error=0;
                    fn_log("menu grab unavailable; stock MENU untouched");
                }
            } else if(!want_menu && menu_grabbed) {
                XUngrabKey(display,menu_code,AnyModifier,window);XSync(display,False);
                menu_grabbed=0;fn_log("menu grab released menu_long=%d",menu_setting);
            }
            if(custom_key_x_error){message.reason=5;break;}
        }
        if(!active && now-window_check>=NX_MENU_KEY_WINDOW_CHECK_MS) {
            Window current=None;unsigned count=0;
            custom_key_find(display,DefaultRootWindow(display),0,&current,&count);
            if(count!=1 || current!=window || !custom_key_context_identity(&context)){
                message.reason=3;goto failed;
            }
            window_check=now;
        }
        struct pollfd descriptors[2]={{channel,POLLIN,0},{ConnectionNumber(display),POLLIN,0}};
        if(!XPending(display)) {
            alarm(0);
            long long poll_now=now_ms();
            long long wait_ms=NX_MENU_KEY_IDLE_MS-(poll_now-beat);
            if(wait_ms<0)wait_ms=0;
            int result=poll(descriptors,2,(int)wait_ms);
            alarm(2);
            if(result<0){if(errno==EINTR)continue;break;}
            if(descriptors[0].revents&(POLLIN|POLLHUP|POLLERR|POLLNVAL))break;
            if(descriptors[1].revents&(POLLHUP|POLLERR|POLLNVAL))break;
        }
        while(XPending(display)) {
            XEvent event;XNextEvent(display,&event);
            if(event.type==MappingNotify) {
                if(fn_srw_mapping_unchanged(display,&event,&initial_mapping,menu_code)&&
                   (!custom_code||XKeysymToKeycode(display,XK_KP_Delete)==custom_code))continue;
                message.reason=4;goto failed;
            }
            if(event.type==DestroyNotify || event.type==UnmapNotify)goto failed;
            if(event.type!=KeyPress && event.type!=KeyRelease)continue;
            if(event.xkey.send_event)continue;
            /* Startup-held waits are per key: only that key's edges are
             * held, the other grabbed key still starts a transaction.
             * While a transaction is active the waiting flags cannot
             * apply to its key (never armed), and other-key edges take
             * the cancel-and-forward path below instead. */
            if(!active) {
                if(waiting_fn && event.xkey.keycode==fn_code) {
                    if(event.type==KeyRelease)waiting_fn=0;
                    continue;
                }
                if(waiting_menu && event.xkey.keycode==menu_code) {
                    if(event.type==KeyRelease)waiting_menu=0;
                    continue;
                }
            }
            if(!active) {
                if(event.type!=KeyPress)continue;
                active_custom=event.xkey.keycode==custom_code&&custom_grabbed;
                if(active_custom){active=1;active_menu=0;}
                else if(event.xkey.keycode==fn_code && fn_grabbed){active=1;active_menu=0;}
                else if(event.xkey.keycode==menu_code && menu_grabbed){active=1;active_menu=1;}
                else continue;
                pressed_event=event;
                unsigned modifiers=ShiftMask|LockMask|ControlMask|Mod1Mask|Mod2Mask|Mod3Mask|Mod4Mask|Mod5Mask;
                txn_modifiers=!!(event.xkey.state&modifiers);
                fn_srw_gesture_init(&gesture,0);
                if(active_menu)
                    fn_srw_gesture_feed(&gesture,1,1,(long long)event.xkey.time,0,!txn_modifiers);
                else
                    /* Press context is the arming poll's verdict: no
                     * synchronous read runs while the async grab holds
                     * the transaction. The release re-check below is
                     * the fence that can still veto the trigger. */
                    fn_srw_gesture_feed(&gesture,1,1,(long long)event.xkey.time,0,
                                        fn_armed_photo_page && !txn_modifiers);
                continue;
            }
            unsigned active_code=active_custom?custom_code:active_menu?menu_code:fn_code;
            if(event.xkey.keycode!=active_code) {
                /* Combination during the hold: deliver that key to the
                 * server's current focus first (panel if the panel took
                 * focus mid-hold; see custom_key_forward_chord), end the
                 * grab, and drop the captured press. */
                if(custom_key_forward_chord(display,&event))forwarded++;
                XUngrabKeyboard(display,CurrentTime);XSync(display,False);
                int drain_fail=0;
                while(XPending(display)) {
                    XEvent queued;XNextEvent(display,&queued);
                    if((queued.type==KeyPress || queued.type==KeyRelease) &&
                       !queued.xkey.send_event && queued.xkey.keycode!=active_code) {
                        if(custom_key_forward_chord(display,&queued))forwarded++;
                    } else if(queued.type==KeyPress && queued.xkey.keycode==active_code) {
                        message.reason=5;drain_fail=1;break;
                    } else if(queued.type==MappingNotify) {
                        if(!fn_srw_mapping_unchanged(display,&queued,&initial_mapping,menu_code)){
                            message.reason=4;drain_fail=1;break;
                        }
                    } else if(queued.type==DestroyNotify || queued.type==UnmapNotify){drain_fail=1;break;}
                }
                if(drain_fail)goto failed;
                XFlush(display);active=0;cancelled_txns++;
                fn_srw_gesture_init(&gesture,0);txn_modifiers=0;
                fn_log("fn-srw transaction cancelled by other key menu=%d forwarded=%u",
                       active_menu,forwarded);
                continue;
            }
            if(event.type==KeyPress) {
                /* Duplicate/repeat press: the recognizer ignores it and
                 * keeps the original press time. */
                fn_srw_gesture_feed(&gesture,1,1,(long long)event.xkey.time,0,0);
                continue;
            }
            /* Release of the grabbed key ends the passive grab at the
             * server; synchronous checks are safe again from here. */
            alarm(1);XSync(display,False);
            long long release_now=now_ms();
            int focus_ok=custom_key_focus(display,window);
            int mod_panel=custom_key_focus_mod_panel(display,window);
            int shutter_ok=custom_key_shutter_clear(display,s1,s2);
            uint32_t rel_folder=0,rel_number=0;
            /* Gesture dispatch never uses the monitor identity cache: verify
             * the stock process once here, then sample its context without
             * repeating the /proc checks for the three release verdicts. */
            int identity_ok=custom_key_context_identity(&context);
            int photo=focus_ok && identity_ok &&
                custom_key_context_ready_playback_photo_id_identified(&context,&rel_folder,&rel_number);
            int photo_page=focus_ok &&
                (photo || (identity_ok && custom_key_context_ready_playback_photo_identified(&context)));
            int readable=identity_ok && custom_key_context_playback_readable_identified(&context);
            /* Same image as at the arming poll: a page/image switch
             * during the hold (folder/number changed) forfeits SRW.
             * photo_stable gates only the SRW branch below; the gesture
             * recognizer and the Fn-action branch must see the actual
             * photo verdict at release, otherwise a non-photo press
             * landing on a photo page would read as "not single" at
             * both ends and wrongly fire the configured Fn action. */
            int photo_stable=photo && fn_armed_photo_page &&
                arm_folder && arm_number &&
                rel_folder==arm_folder && rel_number==arm_number;
            int photo_release_single=photo_page &&
                !(fn_armed_photo_page && arm_folder && arm_number && !photo_stable);
            int photo_page_stable=photo_page && fn_armed_photo_page &&
                !(arm_folder && arm_number && !photo_stable);
            char held_now[32];XQueryKeymap(display,held_now);
            int other_held=0;
            for(unsigned kc=0;kc<256;kc++) {
                /* Only the active key is exempt (it is the one being
                 * released); the other grabbed key counts as held, so
                 * pre-holding Menu during Fn (or Fn during Menu) can
                 * never satisfy a long-press trigger. */
                if(kc==(unsigned)active_code)continue;
                if((unsigned char)held_now[kc>>3]&(1u<<(kc&7))){other_held=1;break;}
            }
            int trigger;
            if(active_menu)
                trigger=fn_srw_gesture_feed(&gesture,1,0,(long long)event.xkey.time,0,
                                            !txn_modifiers && shutter_ok && focus_ok && !other_held);
            else
                trigger=fn_srw_gesture_feed(&gesture,1,0,(long long)event.xkey.time,0,
                                            photo_release_single && shutter_ok && !other_held);
            alarm(2);
            unsigned long held_ms=(unsigned long)gesture.last_held_ms;
            if(active_custom && trigger && photo_page_stable){
                fn_log("custom playback hold retained held_ms=%lu",held_ms);
            } else if(active_custom && held_ms>=NX_FN_SRW_HOLD_MIN_MS){
                /* An invalidated hold must not become a late Delete. */
                fn_log("custom playback hold cancelled held_ms=%lu",held_ms);
            } else if(trigger && !active_menu && photo_page_stable) {
                message.type='S';message.reason=0;message.code=fn_code;
                message.triggered_at=release_now;
                if(send(channel,&message,sizeof message,MSG_DONTWAIT|MSG_NOSIGNAL)!=(ssize_t)sizeof message){
                    message.reason=5;goto failed;
                }
                fprintf(stderr,"NX_FN_SRW_TRIGGER held_ms=%lu release_ms=%lld\n",held_ms,release_now);
                fn_log("fn srw trigger held_ms=%lu",held_ms);
            } else if(trigger && active_menu) {
                int action=shortcut_action_read(menu_key_service.data,
                    NX_SHORTCUT_MENU_LONG_STATE,NX_SHORTCUT_NONE);
                if(action!=NX_SHORTCUT_NONE) {
                    message.type='A';message.reason=1;message.code=(unsigned)action;
                    message.triggered_at=release_now;
                    if(send(channel,&message,sizeof message,MSG_DONTWAIT|MSG_NOSIGNAL)!=(ssize_t)sizeof message){
                        message.reason=5;goto failed;
                    }
                    fn_log("menu long action=%s held_ms=%lu",shortcut_action_name(action),held_ms);
                } else if(mod_panel) {
                    fn_log("menu stock pair dropped: MOD panel focused at release");
                } else {
                    if(custom_key_forward(display,window,&pressed_event))forwarded++;
                    if(custom_key_forward(display,window,&event))forwarded++;
                    XFlush(display);
                }
            } else if(!active_custom && !active_menu && !txn_modifiers && focus_ok && shutter_ok && readable && !other_held && !photo_page &&
                      gesture.reject==FN_SRW_REJECT_PRESS_NOT_SINGLE &&
                      !gesture.release_single &&
                      gesture.last_held_ms>=NX_FN_SRW_HOLD_MIN_MS &&
                      gesture.last_held_ms<=NX_FN_SRW_HOLD_MAX_MS) {
                int action=shortcut_action_read(menu_key_service.data,
                    NX_SHORTCUT_FN_LONG_STATE,NX_SHORTCUT_NONE);
                if(action!=NX_SHORTCUT_NONE) {
                    message.type='A';message.reason=0;message.code=(unsigned)action;
                    message.triggered_at=release_now;
                    if(send(channel,&message,sizeof message,MSG_DONTWAIT|MSG_NOSIGNAL)!=(ssize_t)sizeof message){
                        message.reason=5;goto failed;
                    }
                    fn_log("fn long action=%s held_ms=%lu",shortcut_action_name(action),held_ms);
                } else if(mod_panel) {
                    fn_log("fn stock pair dropped: MOD panel focused at release");
                } else {
                    if(custom_key_forward(display,window,&pressed_event))forwarded++;
                    if(custom_key_forward(display,window,&event))forwarded++;
                    XFlush(display);
                }
            } else if(mod_panel) {
                /* Panel took focus during the hold: never forward the
                 * captured pair to stock behind the panel. */
                fn_log("fn-srw pair dropped: MOD panel focused at release menu=%d reject=%d forwarded=%u cancelled=%u",
                       active_menu,gesture.reject,forwarded,cancelled_txns);
            } else {
                if(custom_key_forward(display,window,&pressed_event))forwarded++;
                if(custom_key_forward(display,window,&event))forwarded++;
                XFlush(display);
                fn_log("fn-srw stock pair forwarded menu=%d held_ms=%lu reject=%d press_photo=%d release_photo=%d forwarded=%u cancelled=%u",
                       active_menu,held_ms,gesture.reject,gesture.press_single,
                       gesture.release_single,forwarded,cancelled_txns);
            }
            active=0;active_menu=0;txn_modifiers=0;
            fn_srw_gesture_init(&gesture,0);
        }
        if(custom_key_x_error){message.reason=5;break;}
    }
failed:
    if(display) {
        if(fn_grabbed)XUngrabKey(display,fn_code,AnyModifier,window);
        if(menu_grabbed)XUngrabKey(display,menu_code,AnyModifier,window);
        XUngrabKeyboard(display,CurrentTime);XSync(display,False);XCloseDisplay(display);
    }
    custom_key_context_close(&context);
    if(!message.reason)message.reason=5;
    message.type='F';message.code=fn_code;
    send(channel,&message,sizeof message,MSG_DONTWAIT|MSG_NOSIGNAL);
    fn_log("fn-srw helper exit reason=%u forwarded=%u cancelled=%u",message.reason,forwarded,cancelled_txns);
    close(channel);_exit(0);
}
static int menu_key_allowed_probe(void) {
    menu_key_service.resource_probes+=2;
    return menu_key_service.enabled && !media_paused && !stopping && panel_shortcut.launcher[0] &&
        access(panel_shortcut.disabled,F_OK) && access(panel_shortcut.no_shortcut,F_OK);
}
/* Same 50 ms poll as the Custom key: cache the two metadata lookups for one
 * second, but re-probe before launching anything so a newly created DISABLED
 * or NO_PANEL_SHORTCUT takes effect on the very next key. */
#define NX_MENU_KEY_RESOURCE_TTL_MS 1000
static int menu_key_allowed(int force) {
    long long now=now_ms();
    menu_key_service.resource_checks++;
    if(force || menu_key_service.resource_at<0 ||
       now-menu_key_service.resource_at>=NX_MENU_KEY_RESOURCE_TTL_MS) {
        menu_key_service.resources=menu_key_allowed_probe();
        menu_key_service.resource_at=now;
    }
    return menu_key_service.resources;
}
static void menu_key_srw_shutdown(void) {
    if(menu_key_service.srw_fd>=0){close(menu_key_service.srw_fd);menu_key_service.srw_fd=-1;}
    if(menu_key_service.srw_pid && !menu_key_service.srw_terminating) {
        kill(menu_key_service.srw_pid,SIGKILL);menu_key_service.srw_terminating=1;
    }
    menu_key_service.srw_armed=0;
}
static void menu_key_shutdown(void) {
    if(media_paused||stopping) {
        if(menu_key_service.cycle_pid) kill(menu_key_service.cycle_pid,SIGTERM);
        if(menu_key_service.action_pid) kill(menu_key_service.action_pid,SIGTERM);
    }
    if(menu_key_service.fd>=0){close(menu_key_service.fd);menu_key_service.fd=-1;}
    if(menu_key_service.pid && !menu_key_service.terminating) {
        kill(menu_key_service.pid,SIGKILL);menu_key_service.terminating=1;
    }
    menu_key_srw_shutdown();
}
static void lut_cycle_launch(void) {
    if(menu_key_service.cycle_pid) return;
    const char *runtime=menu_key_service.runtime,*source=menu_key_service.data;
    char script[PATH_MAX];
    if(!runtime || !*runtime || snprintf(script,sizeof script,"%s/lut-cycle.sh",runtime)>=(int)sizeof script) {
        fn_log("lut cycle skipped: no runtime root");return;
    }
    if(!source || !*source) { fn_log("lut cycle skipped: no source root");return; }
    if(access(script,R_OK)) { fn_log("lut cycle skipped: script missing path=%s",script);return; }
    pid_t parent=getpid(),pid=fork();
    if(pid<0) { fn_log("lut cycle fork failed errno=%d",errno);return; }
    if(!pid) {
        signal(SIGINT,SIG_DFL);signal(SIGTERM,SIG_DFL);signal(SIGCHLD,SIG_DFL);
        if(prctl(PR_SET_PDEATHSIG,SIGTERM) || getppid()!=parent) _exit(125);
        close_inherited_fds();
        if(setenv("NX300M_MOD_ROOT",runtime,1) ||
           setenv("NX300M_MOD_SOURCE_ROOT",source,1)) _exit(126);
        fn_log("lut cycle exec script=%s",script);
        execl("/bin/sh","sh",script,(char *)0);
        fn_log("lut cycle exec failed errno=%d",errno);
        _exit(127);
    }
    menu_key_service.cycle_pid=pid;
    fn_log("lut cycle forked pid=%ld",(long)pid);
}
/* One-shot fixed action (preview toggle). Unlike a panel it returns by itself,
 * so the pid is tracked and a second gesture is ignored while it runs. The
 * action word comes from the whitelist; the script path is the staged copy. */
static void menu_key_launch_script_action(const char *script,const char *action) {
    if(!script||!*script)return;
    if(access(script,R_OK)){fn_log("custom %s skipped: script missing path=%s",action,script);return;}
    pid_t parent=getpid(),pid=fork();
    if(pid<0){fn_log("custom %s fork failed errno=%d",action,errno);return;}
    if(!pid) {
        signal(SIGINT,SIG_DFL);signal(SIGTERM,SIG_DFL);signal(SIGCHLD,SIG_DFL);
        if(prctl(PR_SET_PDEATHSIG,SIGTERM) || getppid()!=parent) _exit(125);
        close_inherited_fds();
        /* Recompute the source identity in the child, the same way lut-cycle.sh
         * does: FAT gives the card a new dev:ino after a reader round trip, and
         * panel-actions.sh refuses a stale identity instead of writing the
         * preference to the wrong tree. */
        const char *source=menu_key_service.data;
        char canonical[PATH_MAX];struct stat64 info;char identity[64];
        if(source&&*source&&realpath(source,canonical)&&!__xstat64(3,canonical,&info)&&S_ISDIR(info.st_mode)) {
            snprintf(identity,sizeof identity,"%llu:%llu",
                (unsigned long long)info.st_dev,(unsigned long long)info.st_ino);
            if(setenv("NX300M_MOD_SOURCE_ROOT",canonical,1)||
               setenv("NX300M_MOD_SOURCE_ID",identity,1)) _exit(126);
        }
        execl("/bin/sh","sh",script,action,(char *)0);
        _exit(127);
    }
    menu_key_service.action_pid=pid;
    fn_log("custom %s forked pid=%ld",action,(long)pid);
}
/* Close LUT through the same engine command the panel's "关" entry uses. The
 * engine requires a matching source root and dev:ino identity; the daemon
 * environment carries the root but not the identity, so compute it here. */
static void menu_key_launch_lut_off(void) {
    char engine[PATH_MAX],canonical[PATH_MAX];
    const char *runtime=menu_key_service.runtime,*source=menu_key_service.data;
    if(!runtime||!*runtime)return;
    if(snprintf(engine,sizeof engine,"%s/bin/lut_engine.arm",runtime)>=(int)sizeof engine)return;
    if(access(engine,X_OK)){fn_log("lut off skipped: engine missing path=%s",engine);return;}
    struct stat64 info;
    if(!source||!*source||!realpath(source,canonical)||__xstat64(3,canonical,&info)||!S_ISDIR(info.st_mode)) {
        fn_log("lut off skipped: source root unavailable");
        return;
    }
    char identity[64];
    snprintf(identity,sizeof identity,"%llu:%llu",
        (unsigned long long)info.st_dev,(unsigned long long)info.st_ino);
    pid_t parent=getpid(),pid=fork();
    if(pid<0){fn_log("lut off fork failed errno=%d",errno);return;}
    if(!pid) {
        signal(SIGINT,SIG_DFL);signal(SIGTERM,SIG_DFL);signal(SIGCHLD,SIG_DFL);
        if(prctl(PR_SET_PDEATHSIG,SIGTERM) || getppid()!=parent) _exit(125);
        close_inherited_fds();
        if(setenv("NX300M_MOD_ROOT",runtime,1) || setenv("NX300M_MOD_SOURCE_ROOT",canonical,1) ||
           setenv("NX300M_MOD_SOURCE_ID",identity,1)) _exit(126);
        execl(engine,engine,"disable",(char *)0);
        _exit(127);
    }
    menu_key_service.action_pid=pid;
    fn_log("lut off forked pid=%ld",(long)pid);
}
/* Custom gesture dispatch. The action name comes only from the fixed
 * whitelist; the launcher still owns the media-paused/stopping/DISABLED checks.
 * `none` deliberately dispatches nothing, so the passive key keeps its stock
 * action instead of inventing a MOD action. */
static void menu_key_dispatch_custom(int action,long long triggered_at,const char *edge) {
    const char *name=shortcut_action_name(action);
    if(action==NX_SHORTCUT_NONE) {
        fn_log("custom %s action=none (stock action remains)",edge);
        return;
    }
    if(action==NX_SHORTCUT_MODE) {
        /* Card-only build: camera_control.sh needs the firmware-mod backend
         * marker, so never switch modes. The settings UI shows this action as
         * pending instead of silently doing something else. */
        fn_log("custom %s action=mode unavailable: firmware backend not ready",edge);
        return;
    }
    if(panel_shortcut.pid) {
        fn_log("custom %s action=%s ignored: panel pid=%ld alive",edge,name,(long)panel_shortcut.pid);
        return;
    }
    if(menu_key_service.action_pid) {
        fn_log("custom %s action=%s ignored: action pid=%ld alive",edge,name,(long)menu_key_service.action_pid);
        return;
    }
    if(menu_key_service.cycle_pid) {
        fn_log("custom %s action=%s ignored: cycle pid=%ld alive",edge,name,(long)menu_key_service.cycle_pid);
        return;
    }
    fn_log("custom %s action=%s",edge,name);
    switch(action) {
    case NX_SHORTCUT_LUT:custom_key_launch_lut_panel(triggered_at);break;
    case NX_SHORTCUT_MENU:
    case NX_SHORTCUT_SETTINGS:custom_key_launch_panel(triggered_at);break;
    case NX_SHORTCUT_CONNECTION:panel_launch_connection(triggered_at);break;
    case NX_SHORTCUT_CYCLE:lut_cycle_launch();break;
    case NX_SHORTCUT_LUT_OFF:menu_key_launch_lut_off();break;
    case NX_SHORTCUT_PREVIEW:{
        char script[PATH_MAX];
        if(snprintf(script,sizeof script,"%s/mfw-panel-actions.sh",menu_key_service.runtime)<(int)sizeof script)
            menu_key_launch_script_action(script,"preview-toggle");
        break; }
    }
    if(panel_shortcut.pid||menu_key_service.action_pid||menu_key_service.cycle_pid)menu_key_service.triggers++;
}
static void menu_key_init(void) {
    const char *enabled=getenv("NX_REMOTE_MENU_KEY");
    const char *key=getenv("NX_REMOTE_PANEL_KEY");
    const char *root=getenv("NX300M_MOD_ROOT");
    const char *source=getenv("NX300M_MOD_SOURCE_ROOT");
    menu_key_service.mode = key && !strcmp(key,"custom") ? 'c'
                          : key && !strcmp(key,"menu") ? 'm' : 'f';
    menu_key_service.enabled=panel_shortcut.enabled || (enabled && !strcmp(enabled,"1"));
    /* ram-stage.sh runs from RAM while the user-edited .state files stay on the
     * SD source tree; without a source root both are the same card. */
    snprintf(menu_key_service.runtime,sizeof menu_key_service.runtime,"%s",
             root&&*root?root:"");
    snprintf(menu_key_service.data,sizeof menu_key_service.data,"%s",
             source&&*source?source:root?root:"");
    fn_log("menu key init mode=%c enabled=%d key_env=%s runtime=%s data=%s",
        menu_key_service.mode,menu_key_service.enabled,key?key:"(unset)",
        menu_key_service.runtime[0]?menu_key_service.runtime:"(unset)",
        menu_key_service.data[0]?menu_key_service.data:"(unset)");
}
/* Evdev f/m-mode long dispatch: the configured Fn/MENU long action,
 * hot-read per dispatch. Default none leaves the stock key action as the
 * only effect (the evdev reader is passive, so stock already ran). */
static void menu_key_dispatch_evdev_long(int kind,long long triggered_at) {
    const char *state=kind==2?NX_SHORTCUT_MENU_LONG_STATE:NX_SHORTCUT_FN_LONG_STATE;
    int action=shortcut_action_read(menu_key_service.data,state,NX_SHORTCUT_NONE);
    if(action==NX_SHORTCUT_NONE){
        fn_log("evdev %s long action=none (stock remains)",kind==2?"menu":"fn");
        return;
    }
    menu_key_dispatch_custom(action,triggered_at,kind==2?"menu hold":"fn hold");
}
static void menu_key_poll(void) {
    long long now=now_ms();
    if(menu_key_service.cycle_pid) {
        int status;pid_t done=waitpid(menu_key_service.cycle_pid,&status,WNOHANG);
        if(done==menu_key_service.cycle_pid || (done<0 && errno==ECHILD)) {
            if(done>0) {
                fn_log("lut cycle exited status=%d",status);
                if(WIFEXITED(status) && !WEXITSTATUS(status)) menu_key_service.cycles++;
            }
            menu_key_service.cycle_pid=0;
        }
    }
    if(menu_key_service.action_pid) {
        int status;pid_t done=waitpid(menu_key_service.action_pid,&status,WNOHANG);
        if(done==menu_key_service.action_pid || (done<0 && errno==ECHILD)) {
            if(done>0) fn_log("custom action exited pid=%ld status=%d",(long)done,status);
            menu_key_service.action_pid=0;
        }
    }
    if(menu_key_service.pid) {
        int status;pid_t reaped=waitpid(menu_key_service.pid,&status,WNOHANG);
        if(reaped==menu_key_service.pid || (reaped<0 && errno==ECHILD)) {
            struct menu_key_message final;
            for(unsigned i=0;menu_key_service.fd>=0 && i<16;i++) {
                if(recv(menu_key_service.fd,&final,sizeof final,MSG_DONTWAIT)!=(ssize_t)sizeof final)break;
                if(final.type=='F'){menu_key_service.reason=final.reason;menu_key_service.code=final.code;}
            }
            menu_key_service.pid=0;menu_key_service.terminating=0;menu_key_shutdown();
            menu_key_service.failures++;menu_key_service.retry=now+5000;
            fn_log("helper exited pid=%ld status=%d failures=%u retry_ms=%lld",(long)reaped,status,menu_key_service.failures,menu_key_service.retry);
        }
    }
    if(menu_key_service.srw_pid) {
        int status;pid_t reaped=waitpid(menu_key_service.srw_pid,&status,WNOHANG);
        if(reaped==menu_key_service.srw_pid || (reaped<0 && errno==ECHILD)) {
            struct menu_key_message final;
            for(unsigned i=0;menu_key_service.srw_fd>=0 && i<16;i++) {
                if(recv(menu_key_service.srw_fd,&final,sizeof final,MSG_DONTWAIT)!=(ssize_t)sizeof final)break;
                if(final.type=='F'){menu_key_service.srw_reason=final.reason;menu_key_service.srw_code=final.code;}
            }
            menu_key_service.srw_pid=0;menu_key_service.srw_terminating=0;menu_key_srw_shutdown();
            menu_key_service.srw_failures++;menu_key_service.srw_retry=now+5000;
            fn_log("fn-srw helper exited pid=%ld status=%d failures=%u retry_ms=%lld",
                   (long)reaped,status,menu_key_service.srw_failures,menu_key_service.srw_retry);
        }
    }
    if(!menu_key_allowed(0)){menu_key_shutdown();return;}
    if(menu_key_service.srw_pid && !menu_key_service.srw_terminating) {
        for(unsigned i=0;i<16;i++) {
            struct menu_key_message message;
            ssize_t size=recv(menu_key_service.srw_fd,&message,sizeof message,MSG_DONTWAIT);
            if(size<0 && (errno==EAGAIN || errno==EWOULDBLOCK))break;
            if(size!=(ssize_t)sizeof message){menu_key_srw_shutdown();break;}
            menu_key_service.srw_heartbeat=now;menu_key_service.srw_code=message.code;
            if(message.type=='H') {
                menu_key_service.srw_armed=message.reason>0;
            } else if(message.type=='S') {
                if(panel_shortcut.pid)
                    fn_log("fn srw ignored: panel pid=%ld alive",(long)panel_shortcut.pid);
                else if(!menu_key_allowed(1))
                    fn_log("fn srw ignored: resources unavailable");
                else {
                    fn_log("fn srw received dispatching srw panel");
                    panel_launch_srw(message.triggered_at);
                    if(panel_shortcut.pid){menu_key_service.triggers++;menu_key_service.srw_triggers++;}
                }
            } else if(message.type=='A') {
                int menu_kind=message.reason==1;
                int action=shortcut_action_read(menu_key_service.data,
                    menu_kind?NX_SHORTCUT_MENU_LONG_STATE:NX_SHORTCUT_FN_LONG_STATE,
                    NX_SHORTCUT_NONE);
                if(action==NX_SHORTCUT_NONE)
                    fn_log("x11 %s long ignored: action now none",menu_kind?"menu":"fn");
                else
                    menu_key_dispatch_custom(action,message.triggered_at,
                        menu_kind?"menu x11 hold":"fn x11 hold");
            } else if(message.type=='F'){menu_key_srw_shutdown();break;}
        }
        if(menu_key_service.srw_pid && now-menu_key_service.srw_heartbeat>NX_MENU_KEY_HEARTBEAT_TIMEOUT_MS){
            fn_log("fn-srw helper heartbeat timeout");menu_key_srw_shutdown();
        }
    }
    if(menu_key_service.pid && !menu_key_service.terminating) {
        for(unsigned i=0;i<16;i++) {
            struct menu_key_message message;
            ssize_t size=recv(menu_key_service.fd,&message,sizeof message,MSG_DONTWAIT);
            if(size<0 && (errno==EAGAIN || errno==EWOULDBLOCK))break;
            if(size!=(ssize_t)sizeof message){menu_key_shutdown();break;}
            menu_key_service.heartbeat=now;menu_key_service.reason=message.reason;menu_key_service.code=message.code;
            if(message.type=='S' && menu_key_service.mode=='c') {
                int action=shortcut_action_read(menu_key_service.data,NX_SHORTCUT_LONG_STATE,NX_SHORTCUT_MENU);
                if(action==NX_SHORTCUT_MENU||action==NX_SHORTCUT_LUT){
                    if(!panel_shortcut.pid&&menu_key_allowed(1)){
                        fn_log("custom hold playback opening SRW");
                        panel_launch_srw(message.triggered_at);
                        if(panel_shortcut.pid){menu_key_service.triggers++;menu_key_service.srw_triggers++;}
                    }
                }else menu_key_dispatch_custom(action,message.triggered_at,"hold");
            }else if(message.type=='T') {
                if(menu_key_service.mode=='c')
                    menu_key_dispatch_custom(shortcut_action_read(menu_key_service.data,
                        NX_SHORTCUT_LONG_STATE,NX_SHORTCUT_MENU),message.triggered_at,"hold");
                else if(panel_shortcut.pid)
                    fn_log("trigger received while panel pid=%ld alive",(long)panel_shortcut.pid);
                else if(menu_key_service.srw_pid) {
                    /* The X11 child is alive and owns this key's release
                     * decision in every mode (SRW priority, configured
                     * action, or forwarded stock pair). The same physical
                     * press also reaches this passive evdev reader; it
                     * must never become a second dispatch, not even as
                     * a timed fallback after a cancelled X11
                     * transaction. Pure stock remains the fallback
                     * whenever the X11 child is absent. */
                    fn_log("evdev %s long ignored: fn-srw x11 owns decision",
                           menu_key_service.mode=='m'?"menu":"fn");
                } else menu_key_dispatch_evdev_long(
                    menu_key_service.mode=='m'?2:1,message.triggered_at);
            } else if(message.type=='D') {
                if(menu_key_service.mode=='c')
                    menu_key_dispatch_custom(shortcut_action_read(menu_key_service.data,
                        NX_SHORTCUT_SHORT_STATE,NX_SHORTCUT_LUT),message.triggered_at,"tap");
                else if(!menu_key_service.cycle_pid) {
                    lut_cycle_launch();
                } else fn_log("double tap ignored: cycle pid=%ld running",(long)menu_key_service.cycle_pid);
            } else if(message.type=='X') {
                if(menu_key_service.mode=='c')
                    menu_key_dispatch_custom(shortcut_action_read(menu_key_service.data,
                        NX_SHORTCUT_DOUBLE_STATE,NX_SHORTCUT_NONE),message.triggered_at,"double");
                else fn_log("double message ignored in non-custom mode");
            } else if(message.type=='F'){menu_key_shutdown();break;}
        }
        if(now-menu_key_service.heartbeat>NX_MENU_KEY_HEARTBEAT_TIMEOUT_MS){fn_log("helper heartbeat timeout");menu_key_shutdown();}
    }
    if(!menu_key_service.pid && now>=menu_key_service.retry) {
        int sockets[2];
        if(socketpair(AF_UNIX,SOCK_DGRAM,0,sockets)) menu_key_service.retry=now+5000;
        else {
            fcntl(sockets[0],F_SETFD,FD_CLOEXEC);fcntl(sockets[1],F_SETFD,FD_CLOEXEC);
            pid_t parent=getpid(),child=fork();
            if(!child){close(sockets[0]);menu_key_child(sockets[1],parent);}
            close(sockets[1]);
            if(child<0){fn_log("helper fork failed errno=%d",errno);close(sockets[0]);menu_key_service.retry=now+5000;}
            else {
                menu_key_service.pid=child;menu_key_service.fd=sockets[0];menu_key_service.heartbeat=now;
                menu_key_service.code=menu_key_service.reason=0;
                fn_log("helper spawned pid=%ld mode=%c",(long)child,menu_key_service.mode);
            }
        }
    }
    if(!menu_key_service.srw_pid && now>=menu_key_service.srw_retry) {
        int sockets[2];
        if(socketpair(AF_UNIX,SOCK_DGRAM,0,sockets)) menu_key_service.srw_retry=now+5000;
        else {
            fcntl(sockets[0],F_SETFD,FD_CLOEXEC);fcntl(sockets[1],F_SETFD,FD_CLOEXEC);
            pid_t parent=getpid(),child=fork();
            if(!child){close(sockets[0]);fn_srw_child(sockets[1],parent);}
            close(sockets[1]);
            if(child<0){fn_log("fn-srw fork failed errno=%d",errno);close(sockets[0]);menu_key_service.srw_retry=now+5000;}
            else {
                menu_key_service.srw_pid=child;menu_key_service.srw_fd=sockets[0];
                menu_key_service.srw_heartbeat=now;menu_key_service.srw_armed=0;
                menu_key_service.srw_code=menu_key_service.srw_reason=0;
                fn_log("fn-srw helper spawned pid=%ld",(long)child);
            }
        }
    }
}
static void hold_key_status(char *json,size_t size,int want_menu) {
    int enabled=menu_key_service.enabled &&
        (want_menu ? menu_key_service.mode=='m' : menu_key_service.mode!='m');
    const char *state=!enabled?"disabled":!menu_key_allowed(1)?"paused":
        menu_key_service.terminating?"terminating":!menu_key_service.pid?"unavailable":menu_key_service.code?"ready":"starting";
    int custom=menu_key_service.mode=='c';
    /* `entry` is the legacy gesture label; the effective actions are the two
     * fields below so a settings UI does not have to parse this string. */
    const char *entry=custom?"tap-custom-lut-or-hold-panel":
                     want_menu?"hold-menu-release":"hold-fn-release";
    /* Report the effective binding, including the built-in default when the
     * user file is absent. Non-custom entries keep their stock action. */
    const char *short_action=custom?shortcut_action_name(shortcut_action_read(
        menu_key_service.data,NX_SHORTCUT_SHORT_STATE,NX_SHORTCUT_LUT)):"stock";
    const char *long_action=custom?shortcut_action_name(shortcut_action_read(
        menu_key_service.data,NX_SHORTCUT_LONG_STATE,NX_SHORTCUT_MENU)):"stock";
    const char *double_action=custom?shortcut_action_name(shortcut_action_read(
        menu_key_service.data,NX_SHORTCUT_DOUBLE_STATE,NX_SHORTCUT_NONE)):"stock";
    const char *fn_long_action=shortcut_action_name(shortcut_action_read(
        menu_key_service.data,NX_SHORTCUT_FN_LONG_STATE,NX_SHORTCUT_NONE));
    const char *menu_long_action=shortcut_action_name(shortcut_action_read(
        menu_key_service.data,NX_SHORTCUT_MENU_LONG_STATE,NX_SHORTCUT_NONE));
    snprintf(json,size,"{\"enabled\":%s,\"state\":\"%s\",\"entry\":\"%s\",\"hold_ms\":1200,\"linux_keycode\":%u,\"helper_pid\":%ld,\"triggers\":%u,\"failures\":%u,\"reason\":%u,\"resource_checks\":%u,\"resource_probes\":%u,\"short_action\":\"%s\",\"long_action\":\"%s\",\"double_action\":\"%s\",\"fn_long_action\":\"%s\",\"menu_long_action\":\"%s\",\"srw_triggers\":%u,\"srw_armed\":%s,\"srw_helper_pid\":%ld}",
        enabled?"true":"false",state,entry,enabled?menu_key_service.code:0,
        enabled?(long)menu_key_service.pid:0,enabled?menu_key_service.triggers:0,enabled?menu_key_service.failures:0,
        enabled?menu_key_service.reason:0,
        menu_key_service.resource_checks,menu_key_service.resource_probes,
        short_action,long_action,double_action,fn_long_action,menu_long_action,
        enabled?menu_key_service.srw_triggers:0,
        enabled&&menu_key_service.srw_armed?"true":"false",
        enabled?(long)menu_key_service.srw_pid:0);
}
static void menu_key_status(char *json,size_t size) {hold_key_status(json,size,0);}
/* The primary non-menu entry (Fn or Custom, by NX_REMOTE_PANEL_KEY). */
static void fn_key_status(char *json,size_t size) {hold_key_status(json,size,0);}
#endif
