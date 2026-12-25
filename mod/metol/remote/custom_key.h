#ifndef NX_REMOTE_CUSTOM_KEY_H
#define NX_REMOTE_CUSTOM_KEY_H
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <unistd.h>
#include <X11/Xatom.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/keysym.h>
#include "../mod_paths.h"
#include "custom_key_context.h"

/* The parent owns panel launch and its existing lock/resource checks. No X11
 * operation or camera-memory read runs in the HTTP process. */
static void custom_key_launch_panel(long long triggered_at);
extern Bool XkbSetDetectableAutoRepeat(Display *,Bool,Bool *);
/* Overridable so a measurement build can compare retry policies without a
 * second source copy; the shipped defaults are unchanged. */
#ifndef NX_CUSTOM_KEY_INIT_MS
#define NX_CUSTOM_KEY_INIT_MS 2000
#endif
/* Idle helper cadence: one heartbeat and one poll wake per interval. The
 * parent heartbeat timeout below stays synchronized with it. */
#define NX_CUSTOM_KEY_IDLE_MS 1000
#define NX_CUSTOM_KEY_HEARTBEAT_MS 3000
#define NX_CUSTOM_KEY_WINDOW_CHECK_MS 20000
/* Boot window: the menu process can start after this helper. One helper
 * polls the (small) X tree for a bounded time instead of failing on its
 * first sample; failures before any READY state then retry quickly for a
 * bounded number of attempts before the normal error ladder applies. The
 * wait stays comfortably below the supervisor's NX_CUSTOM_KEY_INIT_MS so a
 * boot-phase helper always exits as window-unavailable (fast retry), never
 * as a helper timeout. */
#ifndef NX_CUSTOM_KEY_WINDOW_WAIT_MS
#define NX_CUSTOM_KEY_WINDOW_WAIT_MS 1500
#endif
#define NX_CUSTOM_KEY_WINDOW_POLL_MS 250
/* Retry gap while the helper has never reached READY. The helper is alive for
 * NX_CUSTOM_KEY_WINDOW_WAIT_MS and then absent for this gap, so the gap alone
 * bounds how late a window that appears just after a helper exits can be
 * detected. It was one second for every reason, which put up to ~1 s between
 * the stock window appearing and the shortcut becoming usable (measured in the
 * ARM fixture: worst 760 ms, median 480 ms).
 *
 * The two reasons are separated because they cost different things:
 *  - window-unavailable (3) means the X server and the camera process are both
 *    there and only the window is missing. That is self-limiting: the helper
 *    still polls for NX_CUSTOM_KEY_WINDOW_WAIT_MS, so a short gap here only
 *    overlaps the next wait instead of spawning in a tight loop.
 *  - context/X unavailable (1, 2) fail in milliseconds, so a short gap would
 *    spin fork+exec. They keep the one-second ladder entry. */
#ifndef NX_CUSTOM_KEY_BOOT_RETRY_MS
#define NX_CUSTOM_KEY_BOOT_RETRY_MS 100
#endif
#ifndef NX_CUSTOM_KEY_BOOT_STARTUP_RETRY_MS
#define NX_CUSTOM_KEY_BOOT_STARTUP_RETRY_MS 1000
#endif
#ifndef NX_CUSTOM_KEY_BOOT_ATTEMPTS
#define NX_CUSTOM_KEY_BOOT_ATTEMPTS 38
#endif
enum { CK_STARTING=1,CK_WAIT_RELEASE,CK_READY,CK_HOLDING,CK_FAILED };
struct custom_key_message {
    unsigned int type,state,fallbacks,consumed,cancelled,forwarded,reason;
    unsigned int context_stage,context_errno,context_address;
    long long triggered_at;
};
static struct {
    int enabled,fd,terminating,state,reason;
    pid_t pid;
    long long started,heartbeat,retry;
    unsigned int fallbacks,consumed,cancelled,forwarded,triggers,timeouts,failures;
    unsigned int failure_streak,context_stage,context_errno,context_address;
    /* not_ready_streak spans helpers (consecutive context/display/window
     * failures that never reached READY); ever_ready is per helper. */
    unsigned int not_ready_streak,ever_ready;
    /* IDLE-CHECK: cached resource answer plus its probe counters. */
    int resources;
    long long resource_at;
    unsigned int resource_checks,resource_probes;
    char root[192];
} custom_key_service;

static int custom_key_x_error;
static int custom_key_error_handler(Display *display,XErrorEvent *error) {
    (void)display;(void)error;custom_key_x_error=1;return 0;
}
static int custom_key_send(int fd,const struct custom_key_message *message) {
    return send(fd,message,sizeof *message,MSG_DONTWAIT|MSG_NOSIGNAL)==(ssize_t)sizeof *message;
}
static int custom_key_class(Display *display,Window window) {
    XClassHint hint;int match=0;
    if(XGetClassHint(display,window,&hint)) {
        match=(hint.res_name && (!strcmp(hint.res_name,"di-camera-app") || !strcmp(hint.res_name,"di-camera-app-nx300"))) ||
            (hint.res_class && (!strcmp(hint.res_class,"di-camera-app") || !strcmp(hint.res_class,"di-camera-app-nx300")));
        if(hint.res_name)XFree(hint.res_name);if(hint.res_class)XFree(hint.res_class);
    }
    return match;
}
static void custom_key_find(Display *display,Window root,int depth,Window *found,unsigned *count) {
    if(depth>4)return;
    Window returned,parent,*children=NULL;unsigned number=0;
    if(!XQueryTree(display,root,&returned,&parent,&children,&number))return;
    for(unsigned i=0;i<number;i++) {
        XWindowAttributes attributes;
        if(!XGetWindowAttributes(display,children[i],&attributes) || attributes.map_state!=IsViewable)continue;
        if(custom_key_class(display,children[i])){*found=children[i];(*count)++;}
        else custom_key_find(display,children[i],depth+1,found,count);
    }
    if(children)XFree(children);
}
/* The MOD panel (nxui) is a child window of the stock window named
 * "Metol-NX300M" and holds keyboard focus while open. Focus ancestry
 * alone therefore cannot distinguish stock focus from MOD-panel focus:
 * every grab helper must treat the panel case as "not stock focused",
 * or its passive grab on the stock ancestor keeps intercepting keys
 * meant for the panel (and its release decision would forward the
 * captured pair to stock behind the panel). A missing window name is
 * never treated as the panel. */
static int custom_key_window_is_mod_panel(Display *display,Window window) {
    char *name=NULL;int is_mod=0;
    if(XFetchName(display,window,&name) && name)
        is_mod=!strcmp(name,"Metol-NX300M");
    if(name)XFree(name);
    return is_mod;
}
static int custom_key_focus_mod_panel(Display *display,Window window) {
    Window focus;int revert;XGetInputFocus(display,&focus,&revert);
    for(unsigned i=0;i<16;i++) {
        if(focus==window)return 0;
        if(focus==None || focus==PointerRoot || focus==DefaultRootWindow(display))return 0;
        if(custom_key_window_is_mod_panel(display,focus))return 1;
        Window root,parent,*children=NULL;unsigned count;
        if(!XQueryTree(display,focus,&root,&parent,&children,&count))return 0;
        if(children)XFree(children);focus=parent;
    }
    return 0;
}
static int custom_key_focus(Display *display,Window window) {
    Window focus;int revert;XGetInputFocus(display,&focus,&revert);
    for(unsigned i=0;i<16;i++) {
        if(focus==window)return 1;
        if(focus==None || focus==PointerRoot || focus==DefaultRootWindow(display))return 0;
        if(custom_key_window_is_mod_panel(display,focus))return 0;
        Window root,parent,*children=NULL;unsigned count;
        if(!XQueryTree(display,focus,&root,&parent,&children,&count))return 0;
        if(children)XFree(children);focus=parent;
    }
    return 0;
}
/* _NET_WM_PID is verified only as the canonical shape stock publishes
 * (XA_CARDINAL, 32-bit, exactly one item, nothing left over) carrying
 * this pid. A property that exists in any other shape is rejected; a
 * window with no such property at all (atom unknown, or type None)
 * keeps the pre-existing compatibility accept. */
static int custom_key_window_pid(Display *display,Window window,int pid) {
    Atom property=XInternAtom(display,"_NET_WM_PID",True);
    if(property==None)return 1;
    Atom type;int format;unsigned long count,remaining;unsigned char *value=NULL;
    int ok=XGetWindowProperty(display,window,property,0,1,False,AnyPropertyType,
                             &type,&format,&count,&remaining,&value)==Success;
    if(ok && type!=None)ok=type==XA_CARDINAL && format==32 && count==1 && !remaining && value && *(unsigned long *)value==(unsigned long)pid;
    if(value)XFree(value);return ok;
}
static int custom_key_grab(Display *display,Window window,KeyCode code) {
    custom_key_x_error=0;
    XGrabKey(display,code,AnyModifier,window,False,GrabModeAsync,GrabModeAsync);
    XSync(display,False);return !custom_key_x_error;
}
struct custom_key_mapping { KeyCode code[3];KeySym level0[3];unsigned int modifiers[3]; };
static int custom_key_mapping_snapshot(Display *display,struct custom_key_mapping *snapshot) {
    const KeySym symbols[3]={XK_KP_Delete,XK_Super_L,XK_Super_R};
    memset(snapshot,0,sizeof *snapshot);
    for(unsigned i=0;i<3;i++) {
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
    XFreeModifiermap(modifiers);return !custom_key_x_error;
}
static int custom_key_mapping_unchanged(Display *display,XEvent *event,const struct custom_key_mapping *initial) {
    if(event->xmapping.request==MappingPointer)return 1;
    if(event->xmapping.request!=MappingKeyboard && event->xmapping.request!=MappingModifier)return 0;
    /* Refresh first: XKeysymToKeycode otherwise consults an obsolete cache.
     * Unrelated or repeated notifications must not discard a physical key. */
    XRefreshKeyboardMapping(&event->xmapping);
    struct custom_key_mapping current;
    if(!custom_key_mapping_snapshot(display,&current))return 0;
    for(unsigned i=0;i<3;i++)
        if(current.code[i]!=initial->code[i] || current.level0[i]!=initial->level0[i] ||
            current.modifiers[i]!=initial->modifiers[i])return 0;
    return 1;
}
static int custom_key_forward(Display *display,Window window,XEvent *event) {
    XEvent forwarded=*event;forwarded.xkey.window=window;
    return XSendEvent(display,window,True,event->type==KeyPress?KeyPressMask:KeyReleaseMask,&forwarded)!=0;
}
/* Combination edges captured during a hold go to whoever the server
 * currently has keyboard focus on, never hard-coded to stock: focus can
 * move to the MOD panel (a stock child window) after the grabbed press
 * was captured, and a Delete/OK edge sent to stock there would act
 * behind the panel. One XGetInputFocus round-trip to the server only
 * (an async grab does not freeze the server answering it; no ancestry
 * walk, no other-client read), then XSendEvent to that exact window,
 * which also becomes the delivered event's window. Callers send the
 * first combination press through here before ungrabbing, so a later
 * physical release follows to the same focus exactly once whether it
 * arrives directly after the ungrab or is drained from this queue.
 * None/PointerRoot/root focus has no keyboard recipient: drop. The
 * ordinary saved-pair forwarding above (to stock, after its own
 * release-time focus checks) deliberately does not use this path. */
static int custom_key_forward_chord(Display *display,XEvent *event) {
    Window focus;int revert;XGetInputFocus(display,&focus,&revert);
    if(focus==None || focus==PointerRoot || focus==DefaultRootWindow(display))return 0;
    XEvent forwarded=*event;forwarded.xkey.window=focus;
    return XSendEvent(display,focus,True,event->type==KeyPress?KeyPressMask:KeyReleaseMask,&forwarded)!=0;
}
static int custom_key_shutter_clear(Display *display,KeyCode s1,KeyCode s2) {
    char held[32];XQueryKeymap(display,held);
    return !((unsigned char)held[s1>>3]&(1u<<(s1&7))) &&
        !((unsigned char)held[s2>>3]&(1u<<(s2&7))) && !custom_key_x_error;
}
/* Only physical Custom transactions emit these markers. The existing RAM
 * remote log can then distinguish a state-check stall from a UI launch stall;
 * idle polling never produces a stream of diagnostic writes. */
static void custom_key_trace(const char *stage) {
    fprintf(stderr,"NX_CUSTOM_STAGE pid=%ld stage=%s at_ms=%lld\n",
            (long)getpid(),stage,now_ms());
}
static int custom_key_ready(Display *display,Window window,struct custom_key_context *context,
                            KeyCode s1,KeyCode s2,int allow_playback) {
    custom_key_trace("focus-check");
    if(!custom_key_focus(display,window))return 0;
    custom_key_trace("preview-check");
    if(!custom_key_context_ready(context,allow_playback))return 0;
    custom_key_trace("shutter-state-check");
    return custom_key_shutter_clear(display,s1,s2);
}
/* Closing this client's connection releases its passive/active keyboard grab.
 * Do not enter Xlib cleanup here: the request being timed out may be stuck in
 * that same connection. This deadline also works when HTTP dispatch is busy. */
static void custom_key_deadline(int signal_number) {
    (void)signal_number;_exit(124);
}
static void custom_key_child(int fd,pid_t parent) {
    struct custom_key_message message={0};struct custom_key_context context;
    Display *display=NULL;Window window=None;KeyCode code=0,s1=0,s2=0;
    XEvent pressed={0};
    int active=0,cancelled=0,waiting=0,registered=0;long long beat=0,window_check=0,focus_check=0;
    signal(SIGINT,SIG_DFL);signal(SIGTERM,SIG_DFL);signal(SIGCHLD,SIG_DFL);
    struct sigaction deadline={0};deadline.sa_handler=custom_key_deadline;
    sigemptyset(&deadline.sa_mask);sigaction(SIGALRM,&deadline,NULL);alarm(2);
    if(prctl(PR_SET_PDEATHSIG,SIGKILL) || getppid()!=parent)_exit(125);
    prctl(PR_SET_NAME,"nx-custom-key",0,0,0);
    if(chdir("/"))_exit(120);
    /* Keep only the supervisor socket after dropping inherited camera/HTTP FDs. */
    int channel=dup(fd);if(channel<0)_exit(120);
    if(dup2(channel,3)<0)_exit(120);if(channel!=3)close(channel);
    DIR *inherited=opendir("/proc/self/fd");
    if(!inherited)_exit(120);
    int scan=dirfd(inherited);struct dirent *entry;
    while((entry=readdir(inherited))) {
        char *end;long descriptor=strtol(entry->d_name,&end,10);
        if(*entry->d_name && !*end && descriptor>3 && descriptor<=INT_MAX && descriptor!=scan)close((int)descriptor);
    }
    closedir(inherited);
    fd=3;fcntl(fd,F_SETFD,FD_CLOEXEC);
    memset(&context,0,sizeof context);context.fd=-1;
    message.reason=1;if(!custom_key_context_open(&context))goto done;
    message.reason=2;
    display=XOpenDisplay(NULL);if(!display)goto done;
    XSetErrorHandler(custom_key_error_handler);
    Bool supported=False;
    if(!XkbSetDetectableAutoRepeat(display,True,&supported) || !supported)goto done;
    message.reason=3;
    /* Boot: the menu window can appear after this helper. Poll the tree with
     * a bounded deadline instead of failing on the first sample; the alarm
     * still exits if the X connection itself stalls. */
    unsigned windows=0;
    long long window_loop_started=now_ms();
    alarm((unsigned)(NX_CUSTOM_KEY_WINDOW_WAIT_MS/1000+2));
    for(long long window_deadline=now_ms()+NX_CUSTOM_KEY_WINDOW_WAIT_MS;;) {
        custom_key_x_error=0;window=None;windows=0;
        custom_key_find(display,DefaultRootWindow(display),0,&window,&windows);
        if(windows==1 && !custom_key_x_error && custom_key_window_pid(display,window,context.pid))break;
        if(now_ms()>=window_deadline)goto done;
        usleep(NX_CUSTOM_KEY_WINDOW_POLL_MS*1000);
    }
    alarm(0);
    /* Report the wait-loop time itself: since_start_ms also includes fork,
     * exec and XOpenDisplay, so it is not the bound the code enforces. */
    fprintf(stderr,"NX_CUSTOM_BOOT window_loop_ms=%lld since_start_ms=%lld\n",
            now_ms()-window_loop_started,now_ms()-custom_key_service.started);
    message.reason=4;struct custom_key_mapping initial_mapping;
    if(!custom_key_mapping_snapshot(display,&initial_mapping))goto done;
    code=initial_mapping.code[0];s1=initial_mapping.code[1];s2=initial_mapping.code[2];
    /* Exactly one startup sample. A held Custom key must reach stock release
     * before a new passive grab can own a subsequent, complete transaction. */
    XSelectInput(display,window,StructureNotifyMask|KeyReleaseMask);
    char held[32];XQueryKeymap(display,held);
    waiting=((unsigned char)held[code>>3]&(1u<<(code&7)))!=0;
    XSelectInput(display,window,StructureNotifyMask|(waiting?KeyReleaseMask:0));
    if(!waiting){if(!custom_key_grab(display,window,code))goto done;registered=1;}
    message.state=waiting?CK_WAIT_RELEASE:CK_READY;message.reason=0;
    /* The initial find already validated this window; wait a full interval
     * before repeating that synchronous tree walk. */
    window_check=now_ms();
    for(;;) {
        alarm(2);
        long long now=now_ms();
        if(now-beat>=NX_CUSTOM_KEY_IDLE_MS) {
            message.context_stage=context.failure;message.context_errno=context.error;
            message.context_address=context.failed_address;
            message.type='H';if(!custom_key_send(fd,&message))break;beat=now;
        }
        struct pollfd descriptors[2]={{fd,POLLIN,0},{ConnectionNumber(display),POLLIN,0}};
        if(!XPending(display)) {
            alarm(0); /* poll has its own finite timeout; do not time idle input. */
            long long wait_ms=NX_CUSTOM_KEY_IDLE_MS-(now-beat);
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
                if(custom_key_mapping_unchanged(display,&event,&initial_mapping))continue;
                message.reason=4;goto done;
            }
            if(event.type==DestroyNotify || event.type==UnmapNotify)goto done;
            if(event.type!=KeyPress && event.type!=KeyRelease)continue;
            if(event.xkey.send_event)continue;
            if(waiting) {
                if(event.type==KeyRelease && event.xkey.keycode==code) {
                    XSelectInput(display,window,StructureNotifyMask);
                    if(!custom_key_grab(display,window,code))goto done;
                    registered=1;waiting=0;message.state=CK_READY;
                }
                continue;
            }
            if(!active) {
                if(event.type!=KeyPress || event.xkey.keycode!=code)continue;
                /* Asynchronous passive grabs never freeze key delivery. Do
                 * not perform state reads or synchronous X11 queries while
                 * holding this transaction. The server ends it on release,
                 * independently of this helper and its HTTP supervisor. */
                pressed=event;active=1;cancelled=0;message.state=CK_HOLDING;
                custom_key_trace("press-captured-async");continue;
            }
            if(event.xkey.keycode!=code) {
                /* Queue the captured edge before ungrab on this connection,
                 * routed to the server's current focus (see
                 * custom_key_forward_chord). The server must deliver a
                 * captured S1 press before it can deliver a later physical
                 * release directly to that same focus. The grabbed key's
                 * own press stays dropped, and a grabbed-key release in
                 * the drain below stays dropped too. */
                if(custom_key_forward_chord(display,&event))message.forwarded++;
                XUngrabKeyboard(display,CurrentTime);XSync(display,False);
                while(XPending(display)) {
                    XEvent queued;XNextEvent(display,&queued);
                    if((queued.type==KeyPress || queued.type==KeyRelease) && !queued.xkey.send_event && queued.xkey.keycode!=code) {
                        if(custom_key_forward_chord(display,&queued))message.forwarded++;
                    } else if(queued.type==KeyPress && queued.xkey.keycode==code) {
                        /* A second asynchronous grab may already be active. Closing
                         * this connection releases it without forwarding the
                         * consumed Custom press from the cancelled sequence. */
                        goto done;
                    } else if(queued.type==MappingNotify) {
                        if(!custom_key_mapping_unchanged(display,&queued,&initial_mapping)){message.reason=4;goto done;}
                    } else if(queued.type==DestroyNotify || queued.type==UnmapNotify)goto done;
                }
                XFlush(display);active=0;message.cancelled++;message.state=CK_READY;continue;
            }
            if(event.type==KeyPress){cancelled=1;continue;}
            active=0;message.state=CK_READY;message.consumed++;message.triggered_at=now_ms();
            alarm(1);custom_key_trace("release-received");
            /* The release terminates the passive grab in the server. Fence
             * before any possibly blocking state read; no grab remains while
             * checking context or launching the UI. */
            XSync(display,False);custom_key_trace("release-fenced");
            unsigned modifiers=ShiftMask|LockMask|ControlMask|Mod1Mask|Mod2Mask|Mod3Mask|Mod4Mask|Mod5Mask;
            unsigned long held_ms=(uint32_t)(event.xkey.time-pressed.xkey.time);
            if(!cancelled && !(pressed.xkey.state&modifiers) &&
                custom_key_ready(display,window,&context,s1,s2,held_ms>=1200&&held_ms<=10000)) {
                long long sent=now_ms();
                fprintf(stderr,"NX_CUSTOM_TRIGGER trigger_ms=%lld sent_ms=%lld checks_ms=%lld\n",
                        message.triggered_at,sent,sent-message.triggered_at);
                message.type='T';if(!custom_key_send(fd,&message))goto done;
                custom_key_trace("panel-dispatch-sent");
            } else if(!cancelled && custom_key_focus_mod_panel(display,window)) {
                /* The MOD panel took focus during the hold. The captured
                 * pair must not be forwarded to stock behind the panel;
                 * drop it (the press never reaches the panel either: it
                 * was captured before the focus check could ungrab). */
                message.cancelled++;custom_key_trace("stock-pair-dropped-mod-panel-focus");
            } else if(!cancelled) {
                /* Async grabs cannot use ReplayKeyboard. Restore exactly the
                 * saved press/release pair outside the eligible context, in order. */
                if(custom_key_forward(display,window,&pressed))message.forwarded++;
                if(custom_key_forward(display,window,&event))message.forwarded++;
                XFlush(display);message.fallbacks++;custom_key_trace("stock-pair-forwarded");
            } else {message.cancelled++;custom_key_trace("transaction-cancelled");}
            alarm(2);
        }
        if(custom_key_x_error)break;
        /* Keep the passive grab unregistered while focus is outside the
         * stock hierarchy (MOD panel or elsewhere) so panel keys reach
         * the panel directly; re-register when stock focus returns.
         * Only between transactions: a live grab is never touched. */
        if(!active && !waiting && now-focus_check>=400) {
            focus_check=now;
            int stocked=custom_key_focus(display,window);
            if(registered && !stocked) {
                XUngrabKey(display,code,AnyModifier,window);XSync(display,False);
                registered=0;custom_key_trace("grab-released-focus-moved");
            } else if(!registered && stocked) {
                if(custom_key_grab(display,window,code)){
                    registered=1;custom_key_trace("grab-registered-focus-returned");
                } else {custom_key_x_error=0;focus_check=now+800;}
            }
            if(custom_key_x_error){message.reason=5;break;}
        }
        if(now-window_check>=NX_CUSTOM_KEY_WINDOW_CHECK_MS && !active) {
            Window current=None;unsigned count=0;
            custom_key_find(display,DefaultRootWindow(display),0,&current,&count);
            if(count!=1 || current!=window || !custom_key_context_identity(&context))break;
            window_check=now;
        }
    }
done:
    if(display) {
        /* Cleanup never forwards a consumed initial Custom press. */
        if(registered)XUngrabKey(display,code,AnyModifier,window);
        XUngrabKeyboard(display,CurrentTime);XSync(display,False);XCloseDisplay(display);
    }
    message.context_stage=context.failure;message.context_errno=context.error;
    message.context_address=context.failed_address;
    custom_key_context_close(&context);
    message.type='F';message.state=CK_FAILED;if(!message.reason)message.reason=5;
    custom_key_send(fd,&message);close(fd);_exit(0);
}
static int custom_key_resources_probe(void) {
    char launcher[256],binary[256],disabled[256],no_shortcut[256];const char *root=custom_key_service.root;
    if(!nx_mod_root_valid(root))return 0;
    snprintf(launcher,sizeof launcher,"%s/mfw-panel.sh",root);
    snprintf(binary,sizeof binary,"%s/bin/nxui.arm",root);
    snprintf(disabled,sizeof disabled,"%s/DISABLED",root);
    snprintf(no_shortcut,sizeof no_shortcut,"%s/NO_PANEL_SHORTCUT",root);
    /* Four metadata lookups per probe; counted so the idle cost is measurable
     * instead of asserted. */
    custom_key_service.resource_probes+=4;
    return !access(launcher,R_OK) && !access(binary,X_OK) && access(disabled,F_OK) && access(no_shortcut,F_OK);
}
/* The daemon polls every 50 ms, so probing four paths on every pass cost ~120
 * metadata lookups per second while nothing changed. The answer is cached for
 * NX_CUSTOM_KEY_RESOURCE_TTL_MS and re-probed immediately before an action
 * (helper launch) and whenever the status is queried with force=1. Keys and
 * messages are still consumed every pass; only the resource answer is cached. */
#define NX_CUSTOM_KEY_RESOURCE_TTL_MS 1000
static int custom_key_resources(int force) {
    long long now=now_ms();
    custom_key_service.resource_checks++;
    if(force || custom_key_service.resource_at<0 ||
       now-custom_key_service.resource_at>=NX_CUSTOM_KEY_RESOURCE_TTL_MS) {
        custom_key_service.resources=custom_key_resources_probe();
        custom_key_service.resource_at=now;
    }
    return custom_key_service.resources;
}
static void custom_key_shutdown(void) {
    if(custom_key_service.fd>=0){close(custom_key_service.fd);custom_key_service.fd=-1;}
    if(custom_key_service.pid && !custom_key_service.terminating) {
        kill(custom_key_service.pid,SIGKILL);custom_key_service.terminating=1;
    }
}
static void custom_key_init(void) {
    custom_key_service.fd=-1;
    custom_key_service.resource_at=-1;   /* first poll probes for real */
    const char *enabled=getenv("NX_REMOTE_CUSTOM_KEY"),*root=getenv("NX300M_MOD_ROOT");
    if(!enabled || strcmp(enabled,"1") || !nx_mod_root_valid(root))return;
    snprintf(custom_key_service.root,sizeof custom_key_service.root,"%s",root);
    custom_key_service.enabled=1;
}
static void custom_key_poll(void) {
    long long now=now_ms();
    if(custom_key_service.pid) {
        int status;pid_t reaped=waitpid(custom_key_service.pid,&status,WNOHANG);
        if(reaped==custom_key_service.pid || (reaped<0 && errno==ECHILD)) {
            /* A fast startup failure can exit before the first parent poll.
             * Preserve its final reason, but never launch from a dead child's
             * queued trigger or retain its PID after waitpid has released it. */
            struct custom_key_message final;
            for(unsigned i=0;custom_key_service.fd>=0 && i<32;i++) {
                ssize_t size=recv(custom_key_service.fd,&final,sizeof final,MSG_DONTWAIT);
                if(size!=(ssize_t)sizeof final)break;
                if(final.type=='F') {
                    custom_key_service.reason=(int)final.reason;
                    custom_key_service.fallbacks=final.fallbacks;custom_key_service.consumed=final.consumed;
                    custom_key_service.cancelled=final.cancelled;custom_key_service.forwarded=final.forwarded;
                    custom_key_service.context_stage=final.context_stage;custom_key_service.context_errno=final.context_errno;
                    custom_key_service.context_address=final.context_address;
                    custom_key_service.failures++;
                }
            }
            if(reaped==custom_key_service.pid && WIFEXITED(status) && WEXITSTATUS(status)==124) {
                custom_key_service.timeouts++;custom_key_service.reason=7;
                fputs("NX_CUSTOM_DEADLINE helper exited; X11 connection closed\n",stderr);
            }
            custom_key_service.pid=0;custom_key_service.terminating=0;custom_key_shutdown();
            custom_key_service.state=CK_FAILED;
            /* A missing context/X server must not cause a full reinitialization
             * every two seconds throughout a shooting session. */
            if(custom_key_service.failure_streak<6)custom_key_service.failure_streak++;
            /* Boot vs real error: context/display/menu-window failures before
             * the helper ever reached READY are the startup order, not a
             * broken session — retry fast for a bounded count of attempts so
             * the shortcut is available shortly after the window appears;
             * anything else (or a long-lived absence) keeps the escalation. */
            if(!custom_key_service.ever_ready &&
               (custom_key_service.reason==1||custom_key_service.reason==2||custom_key_service.reason==3)) {
                if(custom_key_service.not_ready_streak<=NX_CUSTOM_KEY_BOOT_ATTEMPTS)
                    custom_key_service.not_ready_streak++;
            } else custom_key_service.not_ready_streak=0;
            unsigned delay=2000u<<(custom_key_service.failure_streak?custom_key_service.failure_streak-1:0);
            if(custom_key_service.not_ready_streak &&
               custom_key_service.not_ready_streak<=NX_CUSTOM_KEY_BOOT_ATTEMPTS)
                /* Only the window-missing exit is cheap to repeat: the next
                 * helper spends most of its life polling for the window.
                 * Context/X failures exit in milliseconds and keep the
                 * slower entry so boot cannot turn into a fork loop. */
                delay=custom_key_service.reason==3?NX_CUSTOM_KEY_BOOT_RETRY_MS
                                                  :NX_CUSTOM_KEY_BOOT_STARTUP_RETRY_MS;
            if(delay>60000)delay=60000;
            custom_key_service.retry=now+delay;
            fprintf(stderr,"NX_CUSTOM_RETRY reason=%u not_ready_streak=%u streak=%u retry_ms=%u\n",
                    (unsigned)custom_key_service.reason,custom_key_service.not_ready_streak,
                    custom_key_service.failure_streak,(unsigned)delay);
        }
    }
    if(!custom_key_service.enabled || stopping || media_paused || !custom_key_resources(0)) {
        custom_key_shutdown();return;
    }
    if(custom_key_service.pid && !custom_key_service.terminating) {
        struct custom_key_message message;
        for(unsigned i=0;i<32;i++) {
            ssize_t size=recv(custom_key_service.fd,&message,sizeof message,MSG_DONTWAIT);
            if(size<0 && (errno==EAGAIN || errno==EWOULDBLOCK))break;
            if(size!=(ssize_t)sizeof message){custom_key_service.failures++;custom_key_shutdown();break;}
            custom_key_service.heartbeat=now;custom_key_service.state=(int)message.state;
            custom_key_service.reason=(int)message.reason;
            custom_key_service.context_stage=message.context_stage;custom_key_service.context_errno=message.context_errno;
            custom_key_service.context_address=message.context_address;
            if((message.state==CK_WAIT_RELEASE||message.state==CK_READY||message.state==CK_HOLDING) &&
               !custom_key_service.ever_ready)
                fprintf(stderr,"NX_CUSTOM_BOOT_READY helper_ms=%lld\n",now-custom_key_service.started);
            if(message.state==CK_WAIT_RELEASE||message.state==CK_READY||message.state==CK_HOLDING)
                custom_key_service.ever_ready=1;
            if(message.state==CK_READY && now-custom_key_service.started>=5000)
                custom_key_service.failure_streak=0;
            custom_key_service.fallbacks=message.fallbacks;custom_key_service.consumed=message.consumed;
            custom_key_service.cancelled=message.cancelled;custom_key_service.forwarded=message.forwarded;
            if(message.type=='T') {
                long long received=now_ms();
                fprintf(stderr,"NX_CUSTOM_DISPATCH trigger_ms=%lld received_ms=%lld elapsed_ms=%lld\n",
                        message.triggered_at,received,received-message.triggered_at);
                custom_key_service.triggers++;custom_key_launch_panel(message.triggered_at);
            } else if(message.type=='F'){custom_key_service.failures++;custom_key_shutdown();break;}
        }
        if(!custom_key_service.terminating &&
            ((custom_key_service.state==CK_STARTING && now-custom_key_service.started>NX_CUSTOM_KEY_INIT_MS) ||
             (custom_key_service.state!=CK_STARTING && now-custom_key_service.heartbeat>NX_CUSTOM_KEY_HEARTBEAT_MS))) {
            custom_key_service.timeouts++;custom_key_service.reason=6;custom_key_shutdown();
        }
    }
    if(custom_key_service.pid || now<custom_key_service.retry)return;
    /* A launch is an action: re-probe even inside the cache window so a just
     * created DISABLED or a removed launcher is honoured immediately. */
    if(!custom_key_resources(1)){custom_key_shutdown();return;}
    int sockets[2];
    if(socketpair(AF_UNIX,SOCK_DGRAM,0,sockets)){custom_key_service.retry=now+2000;return;}
    fcntl(sockets[0],F_SETFD,FD_CLOEXEC);fcntl(sockets[1],F_SETFD,FD_CLOEXEC);
    pid_t parent=getpid(),child=fork();
    if(!child){close(sockets[0]);custom_key_child(sockets[1],parent);}
    close(sockets[1]);
    if(child<0){close(sockets[0]);custom_key_service.retry=now+2000;return;}
    custom_key_service.pid=child;custom_key_service.fd=sockets[0];custom_key_service.state=CK_STARTING;custom_key_service.reason=0;
    custom_key_service.started=custom_key_service.heartbeat=now;
    custom_key_service.ever_ready=0;   /* per helper; not_ready_streak persists across boot attempts */
}
static void custom_key_status(char *json,size_t capacity) {
    const char *state=!custom_key_service.enabled?"disabled":stopping?"stopping":media_paused?"paused":
        custom_key_service.terminating?"terminating":!custom_key_service.pid?"unavailable":
        custom_key_service.state==CK_STARTING?"starting":custom_key_service.state==CK_WAIT_RELEASE?"waiting-release":
        custom_key_service.state==CK_HOLDING?"holding":custom_key_service.state==CK_READY?"ready":"failed";
    const char *reason=custom_key_service.reason==1?"context-unavailable":custom_key_service.reason==2?"x11-unavailable":
        custom_key_service.reason==3?"window-unavailable":custom_key_service.reason==4?"keymap-unavailable":
        custom_key_service.reason==5?"connection-lost":custom_key_service.reason==6?"helper-timeout":
        custom_key_service.reason==7?"helper-deadline":"none";
    const char *stages[]={"none","stock-executable","proc-scan","stock-process-count","starttime","mem-open","mem-read","accessor-mismatch","identity"};
    const char *context=custom_key_service.context_stage<sizeof stages/sizeof *stages?stages[custom_key_service.context_stage]:"unknown";
    long long retry=custom_key_service.retry-now_ms();if(retry<0 || custom_key_service.pid)retry=0;
    snprintf(json,capacity,"{\"enabled\":%s,\"mode\":\"async\",\"state\":\"%s\",\"reason\":\"%s\",\"helper_pid\":%ld,\"triggers\":%u,\"fallbacks\":%u,\"consumed\":%u,\"cancelled\":%u,\"forwarded\":%u,\"timeouts\":%u,\"failures\":%u,\"failure_streak\":%u,\"boot_retries\":%u,\"resource_checks\":%u,\"resource_probes\":%u,\"retry_in_ms\":%lld,\"context_stage\":\"%s\",\"context_errno\":%u,\"context_address\":%u}",
        custom_key_service.enabled?"true":"false",state,reason,(long)custom_key_service.pid,
        custom_key_service.triggers,custom_key_service.fallbacks,custom_key_service.consumed,
        custom_key_service.cancelled,custom_key_service.forwarded,custom_key_service.timeouts,custom_key_service.failures,
        custom_key_service.failure_streak,custom_key_service.not_ready_streak,
        custom_key_service.resource_checks,custom_key_service.resource_probes,
        retry,context,custom_key_service.context_errno,custom_key_service.context_address);
}
#endif
