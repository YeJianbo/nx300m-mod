/* Physical wireless-key binding (XF86Mail on the NX300M top plate).
 *
 * The stock camera turns that key into its own Wi-Fi menu, which deadlocks when
 * the MOD hotspot owns the radio. Opt-in modes, read from
 * <data>/.state/wifi-key-bind on every poll:
 *   0 (default)  stock key when the MOD hotspot is off
 *   1            the key opens the MOD phone-connection page
 *   2            the key toggles the MOD hotspot
 *
 * The grab itself reuses the architecture the Custom key already ships: one
 * bounded helper owns the display connection, takes a passive ASYNC grab on the
 * focused stock window and, when the context is not eligible, forwards the
 * exact press/release pair back to stock so no edge is lost. Setting the mode
 * back to 0 terminates the helper, whose connection close releases the grab -
 * X11 does the restore, so a crash cannot leave the key held.
 */
#ifndef NX_REMOTE_WIFI_KEY_H
#define NX_REMOTE_WIFI_KEY_H
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/file.h>
#include <sys/inotify.h>
#include <sys/wait.h>
#include <unistd.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/keysym.h>
#include "../mod_paths.h"

extern int __fxstat64(int,int,struct stat64 *);

#define NX_WIFI_KEY_STATE "wifi-key-bind"
#define NX_WIFI_KEY_SYMBOL "XF86Mail"
/* Idle helper cadence: one heartbeat and one poll wake per interval. The
 * parent heartbeat timeout stays synchronized with it. */
#define NX_WIFI_KEY_IDLE_MS 1000
#define NX_WIFI_KEY_INIT_MS 2000
#define NX_WIFI_KEY_HEARTBEAT_MS 3000
#define NX_WIFI_KEY_WINDOW_CHECK_MS 20000
#define NX_WIFI_KEY_WINDOW_WAIT_MS 1500
#define NX_WIFI_KEY_WINDOW_POLL_MS 250
#define NX_WIFI_KEY_RETRY_MS 1000
#define NX_WIFI_KEY_RESOURCE_TTL_MS 1000
#define NX_WIFI_KEY_HOTSPOT_POLL_MS 250
#define NX_WIFI_KEY_HOTSPOT_RUN "/var/run/nx300m-hotspot"

enum { WK_STARTING=1,WK_WAIT_RELEASE,WK_READY,WK_HOLDING,WK_FAILED };
struct wifi_key_message {
    unsigned int type,state,reason,mode;
    unsigned int consumed,blocked,cancelled,forwarded;
    long long triggered_at;
};

static struct {
    int enabled,mode,fd,terminating,state,reason,hotspot_owned;
    int watch_fd,watch_state,mode_loaded,mode_dirty;
    pid_t pid;
    long long started,heartbeat,retry,resource_at,state_at,hotspot_at,watch_retry_at;
    unsigned int consumed,blocked,cancelled,forwarded,triggers,timeouts,failures;
    int resources;
    unsigned int resource_checks,resource_probes;
    /* runtime: the verified RAM tree, which owns the launcher scripts.
     * data:    the SD card the user edits. Under ram-stage.sh the daemon runs
     *          from RAM and NX300M_MOD_SOURCE_ROOT is the only place .state
     *          exists, so the mode file must be read there or every binding
     *          silently reads as 0 on a real camera. */
    char runtime[192],data[192];
} wifi_key_service;
static int wifi_key_launch_allowed(void);
static int wifi_key_hotspot_owned(void);

static int wifi_key_x_error;
static int wifi_key_error_handler(Display *display,XErrorEvent *error) {
    (void)display;(void)error;wifi_key_x_error=1;return 0;
}
static int wifi_key_send(int fd,const struct wifi_key_message *message) {
    return send(fd,message,sizeof *message,MSG_DONTWAIT|MSG_NOSIGNAL)==(ssize_t)sizeof *message;
}
/* Same stock-window recogniser the Custom key uses: the class hint names the
 * camera application, never a title, so a menu from another process is ignored. */
static int wifi_key_class(Display *display,Window window) {
    XClassHint hint;int match=0;
    if(XGetClassHint(display,window,&hint)) {
        match=(hint.res_name && (!strcmp(hint.res_name,"di-camera-app") || !strcmp(hint.res_name,"di-camera-app-nx300"))) ||
            (hint.res_class && (!strcmp(hint.res_class,"di-camera-app") || !strcmp(hint.res_class,"di-camera-app-nx300")));
        if(hint.res_name)XFree(hint.res_name);if(hint.res_class)XFree(hint.res_class);
    }
    return match;
}
static int wifi_key_window_is_mod_panel(Display *display,Window window) {
    char *name=NULL;int is_mod=0;
    if(XFetchName(display,window,&name) && name)
        is_mod=!strcmp(name,"Metol-NX300M");
    if(name)XFree(name);
    return is_mod;
}
static int wifi_key_focus_mod_panel(Display *display,Window window) {
    Window focus;int revert;XGetInputFocus(display,&focus,&revert);
    for(unsigned i=0;i<16;i++) {
        if(focus==window)return 0;
        if(focus==None || focus==PointerRoot || focus==DefaultRootWindow(display))return 0;
        if(wifi_key_window_is_mod_panel(display,focus))return 1;
        Window root,parent,*children=NULL;unsigned count;
        if(!XQueryTree(display,focus,&root,&parent,&children,&count))return 0;
        if(children)XFree(children);focus=parent;
    }
    return 0;
}
static int wifi_key_focus(Display *display,Window window);
static void wifi_key_find(Display *display,Window root,int depth,Window *found,unsigned *count) {
    if(depth>4)return;
    Window returned,parent,*children=NULL;unsigned number=0;
    if(!XQueryTree(display,root,&returned,&parent,&children,&number))return;
    for(unsigned i=0;i<number;i++) {
        XWindowAttributes attributes;
        if(!XGetWindowAttributes(display,children[i],&attributes) || attributes.map_state!=IsViewable)continue;
        if(wifi_key_class(display,children[i])){
            /* The stock application can publish more than one camera-class
             * window, while a passive grab only fires for the window that owns
             * the keyboard. Prefer the candidate the current focus is inside;
             * an ambiguous count must not end the grab, or the stock Wi-Fi entry
             * stays reachable while MOD owns wlan0. */
            if(!*found || (wifi_key_focus(display,children[i]) && !wifi_key_focus(display,*found)))
                *found=children[i];
            (*count)++;
        }
        else wifi_key_find(display,children[i],depth+1,found,count);
    }
    if(children)XFree(children);
}
static int wifi_key_focus(Display *display,Window window) {
    Window focus;int revert;XGetInputFocus(display,&focus,&revert);
    for(unsigned i=0;i<16;i++) {
        if(focus==window)return 1;
        if(focus==None || focus==PointerRoot || focus==DefaultRootWindow(display))return 0;
        if(wifi_key_window_is_mod_panel(display,focus))return 0;
        Window root,parent,*children=NULL;unsigned count;
        if(!XQueryTree(display,focus,&root,&parent,&children,&count))return 0;
        if(children)XFree(children);focus=parent;
    }
    return 0;
}
static int wifi_key_code_match(const KeyCode *codes,unsigned ncodes,unsigned int keycode) {
    for(unsigned i=0;i<ncodes;i++)if((unsigned int)codes[i]==keycode)return 1;
    return 0;
}
/* NX300M loads /opt/etc/X11/Xmodmap without a 223 override while XKB inet maps
 * both <I163> (KEY_MAIL) and <I223> (KEY_EMAIL, stock wifi hot key) to XF86Mail,
 * so XKeysymToKeycode returns 163 first and misses 223. Collect every level-0
 * keycode mapped to NX_WIFI_KEY_SYMBOL so all aliases stay covered. */
static unsigned wifi_key_resolve_codes(Display *display,KeyCode *codes,unsigned capacity) {
    KeySym target=XStringToKeysym(NX_WIFI_KEY_SYMBOL);
    if(!target || !capacity)return 0;
    int min_code=0,max_code=0,syms_per=0;
    XDisplayKeycodes(display,&min_code,&max_code);
    if(min_code<8)min_code=8;
    if(max_code>255)max_code=255;
    unsigned count=0;
    KeySym *all_maps=(max_code>=min_code)?XGetKeyboardMapping(display,(KeyCode)min_code,max_code-min_code+1,&syms_per):NULL;
    if(all_maps && syms_per>0) {
        for(int k=min_code;k<=max_code && count<capacity;k++) {
            if(all_maps[(k-min_code)*syms_per]==target)codes[count++]=(KeyCode)k;
        }
    }
    if(all_maps)XFree(all_maps);
    if(count)return count;
    KeyCode single=XKeysymToKeycode(display,target);
    if(!single)return 0;
    int width=0;KeySym *mapping=XGetKeyboardMapping(display,single,1,&width);
    int ok=mapping && width>0 && mapping[0]==target;
    if(mapping)XFree(mapping);
    if(ok)codes[count++]=single;
    return count;
}
static int wifi_key_grab(Display *display,Window window,KeyCode code) {
    wifi_key_x_error=0;
    XGrabKey(display,code,AnyModifier,window,False,GrabModeAsync,GrabModeAsync);
    XSync(display,False);return !wifi_key_x_error;
}
static int wifi_key_forward(Display *display,Window window,XEvent *event) {
    /* Re-check the identity at send time. A window id can outlive the client that
     * owned it, and this key must never be handed to a process that is not the
     * stock camera; without the check the press would be forwarded to whatever
     * window now carries that id. */
    if(!wifi_key_class(display,window))return 0;
    XEvent forwarded=*event;forwarded.xkey.window=window;
    return XSendEvent(display,window,True,event->type==KeyPress?KeyPressMask:KeyReleaseMask,&forwarded)!=0;
}
/* The launch command distinguishes the MOD AP from the original hostapd. */
static int wifi_key_is_mod_hostapd(pid_t pid) {
    if(pid<2)return 0;
    char path[64],command[512];
    snprintf(path,sizeof path,"/proc/%ld/cmdline",(long)pid);
    int fd=open(path,O_RDONLY|O_CLOEXEC);
    if(fd<0)return 0;
    ssize_t size=read(fd,command,sizeof command-1);
    close(fd);
    if(size<=0)return 0;
    command[size]=0;
    const char *slash=strrchr(command,'/');
    const char *base=slash?slash+1:command;
    if(strcmp(base,"hostapd"))return 0;
    for(const char *arg=command+strlen(command)+1;arg<command+size;arg+=strlen(arg)+1)
        if(!strcmp(arg,NX_WIFI_KEY_HOTSPOT_RUN "/runtime/hostapd.conf"))return 1;
    return 0;
}
static int wifi_key_read_small_file(const char *path,char *text,size_t capacity) {
    int fd=open(path,O_RDONLY|O_NOFOLLOW|O_CLOEXEC);
    if(fd<0)return errno==ENOENT?0:-1;
    struct stat64 file_stat;size_t used=0;
    if(__fxstat64(3,fd,&file_stat)||!S_ISREG(file_stat.st_mode)){close(fd);return -1;}
    while(used+1<capacity) {
        ssize_t size=read(fd,text+used,capacity-1-used);
        if(size<0&&errno==EINTR)continue;
        if(size<0){close(fd);return -1;}
        if(!size)break;
        used+=(size_t)size;
    }
    if(used+1==capacity) {
        char extra;ssize_t size=read(fd,&extra,1);
        if(size>0){close(fd);return -1;}
    }
    close(fd);text[used]=0;return 1;
}
static int wifi_key_hotspot_owned(void) {
    char state[48],owners[160];
    /* The MOD AP daemon owns the radio after the short-lived start script exits.
     * DHCP failure must not make the stock Wi-Fi key available while it lives. */
    if(wifi_key_read_small_file(NX_WIFI_KEY_HOTSPOT_RUN "/owner",owners,sizeof owners)>0) {
        for(char *line=owners,*next;line&&*line;line=next) {
            next=strchr(line,'\n');if(next)*next++=0;
            long pid;char extra;
            if(sscanf(line,"hostapd %ld %c",&pid,&extra)==1 && pid>1 && pid<=INT_MAX &&
               wifi_key_is_mod_hostapd((pid_t)pid))return 1;
        }
    }
    if(wifi_key_read_small_file(NX_WIFI_KEY_HOTSPOT_RUN "/state",state,sizeof state)<=0)
        return 0;
    state[strcspn(state,"\r\n")]=0;
    if(strncmp(state,"starting:",9)&&strcmp(state,"stopping"))return 0;
    int lock=open(NX_WIFI_KEY_HOTSPOT_RUN "/lock",O_RDONLY|O_NOFOLLOW|O_CLOEXEC);
    if(lock<0)return 0;
    int locked=flock(lock,LOCK_SH|LOCK_NB)!=0;
    int lock_error=locked?errno:0;
    close(lock);
    return locked && (lock_error==EWOULDBLOCK || lock_error==EAGAIN);
}
/* S1 clears the binding: a half-pressed shutter belongs to the photographer,
 * never to a shortcut. */
static int wifi_key_shutter_clear(Display *display) {
    KeyCode s1=XKeysymToKeycode(display,XK_Super_L),s2=XKeysymToKeycode(display,XK_Super_R);
    char held[32];XQueryKeymap(display,held);
    return !((unsigned char)held[s1>>3]&(1u<<(s1&7))) &&
        !((unsigned char)held[s2>>3]&(1u<<(s2&7))) && !wifi_key_x_error;
}
static void wifi_key_deadline(int signal_number) {
    (void)signal_number;_exit(124);
}
/* One bounded helper. It exits on any context change, exactly like the Custom
 * key helper, and the supervisor restarts it after the retry gap. */
static void wifi_key_child(int fd,pid_t parent) {
    struct wifi_key_message message={0};
    Display *display=NULL;Window window=None;
    KeyCode codes[8]={0},active_code=0;
    unsigned ncodes=0,registered=0;
    XEvent pressed={0};
    int active=0,cancelled=0,waiting=0,shutter_clear=0;
    int assigned_mode=wifi_key_service.mode;
    long long beat=0,window_check=0,focus_check=0;
    signal(SIGINT,SIG_DFL);signal(SIGTERM,SIG_DFL);signal(SIGCHLD,SIG_DFL);
    struct sigaction deadline={0};deadline.sa_handler=wifi_key_deadline;
    sigemptyset(&deadline.sa_mask);sigaction(SIGALRM,&deadline,NULL);alarm(2);
    if(prctl(PR_SET_PDEATHSIG,SIGKILL) || getppid()!=parent)_exit(125);
    prctl(PR_SET_NAME,"nx-wifi-key",0,0,0);
    if(chdir("/"))_exit(120);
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
    message.reason=2;
    display=XOpenDisplay(NULL);if(!display)goto done;
    XSetErrorHandler(wifi_key_error_handler);
    Bool supported=False;
    if(!XkbSetDetectableAutoRepeat(display,True,&supported) || !supported)goto done;
    message.reason=3;
    unsigned windows=0;
    alarm((unsigned)(NX_WIFI_KEY_WINDOW_WAIT_MS/1000+2));
    for(long long window_deadline=now_ms()+NX_WIFI_KEY_WINDOW_WAIT_MS;;) {
        wifi_key_x_error=0;window=None;windows=0;
        wifi_key_find(display,DefaultRootWindow(display),0,&window,&windows);
        if(windows && !wifi_key_x_error)break;
        if(now_ms()>=window_deadline)goto done;
        usleep(NX_WIFI_KEY_WINDOW_POLL_MS*1000);
    }
    alarm(0);
    ncodes=wifi_key_resolve_codes(display,codes,(unsigned)(sizeof codes/sizeof *codes));
    if(!ncodes)goto done;
    {char code_list[64];size_t used=0;code_list[0]=0;
     for(unsigned i=0;i<ncodes && used+8<sizeof code_list;i++)
         used+=(size_t)snprintf(code_list+used,sizeof code_list-used,"%s%u",i?",":"",(unsigned)codes[i]);
     fprintf(stderr,"NX_WIFI_KEY_MAP symbol=%s codes=%s\n",NX_WIFI_KEY_SYMBOL,code_list);
     fn_log("wifi key helper ready mode=%d codes=%s",assigned_mode,code_list);}
    message.reason=4;
    XSelectInput(display,window,StructureNotifyMask|KeyReleaseMask);
    char held[32];XQueryKeymap(display,held);
    for(unsigned i=0;i<ncodes;i++)
        if((unsigned char)held[codes[i]>>3]&(1u<<(codes[i]&7))){waiting=1;break;}
    XSelectInput(display,window,StructureNotifyMask|(waiting?KeyReleaseMask:0));
    if(!waiting){
        for(unsigned i=0;i<ncodes;i++){
            if(!wifi_key_grab(display,window,codes[i]))goto done;
            registered|=(1u<<i);
        }
    }
    message.state=waiting?WK_WAIT_RELEASE:WK_READY;message.reason=0;
    window_check=now_ms();
    for(;;) {
        alarm(2);
        long long now=now_ms();
        if(now-beat>=NX_WIFI_KEY_IDLE_MS) {
            message.type='H';if(!wifi_key_send(fd,&message))break;beat=now;
        }
        struct pollfd descriptors[2]={{fd,POLLIN,0},{ConnectionNumber(display),POLLIN,0}};
        if(!XPending(display)) {
            alarm(0);
            long long wait_ms=NX_WIFI_KEY_IDLE_MS-(now-beat);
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
                /* The keysym moved: this helper no longer owns the intended key.
                 * Exit; the supervisor's next helper re-resolves it. */
                goto done;
            }
            if(event.type==DestroyNotify || event.type==UnmapNotify)goto done;
            if(event.type!=KeyPress && event.type!=KeyRelease)continue;
            if(event.xkey.send_event)continue;
            if(waiting) {
                if(event.type==KeyRelease && wifi_key_code_match(codes,ncodes,event.xkey.keycode)) {
                    XQueryKeymap(display,held);
                    int still=0;
                    for(unsigned i=0;i<ncodes;i++)
                        if((unsigned char)held[codes[i]>>3]&(1u<<(codes[i]&7))){still=1;break;}
                    if(!still) {
                        XSelectInput(display,window,StructureNotifyMask);
                        for(unsigned i=0;i<ncodes;i++){
                            if(!wifi_key_grab(display,window,codes[i]))goto done;
                            registered|=(1u<<i);
                        }
                        waiting=0;message.state=WK_READY;
                    }
                }
                continue;
            }
            if(!active) {
                if(event.type!=KeyPress || !wifi_key_code_match(codes,ncodes,event.xkey.keycode))continue;
                pressed=event;active=1;active_code=(KeyCode)event.xkey.keycode;cancelled=0;message.state=WK_HOLDING;continue;
            }
            if(event.xkey.keycode!=active_code) {
                if(wifi_key_forward(display,window,&event))message.forwarded++;
                XUngrabKeyboard(display,CurrentTime);XSync(display,False);
                while(XPending(display)) {
                    XEvent queued;XNextEvent(display,&queued);
                    if((queued.type==KeyPress || queued.type==KeyRelease) && !queued.xkey.send_event && queued.xkey.keycode!=active_code) {
                        if(wifi_key_forward(display,window,&queued))message.forwarded++;
                    } else if(queued.type==MappingNotify || queued.type==DestroyNotify || queued.type==UnmapNotify) goto done;
                }
                XFlush(display);active=0;active_code=0;message.cancelled++;message.state=WK_READY;continue;
            }
            if(event.type==KeyPress){cancelled=1;continue;}
            active=0;active_code=0;message.state=WK_READY;message.consumed++;message.triggered_at=now_ms();
            XSync(display,False);
            unsigned modifiers=ShiftMask|LockMask|ControlMask|Mod1Mask|Mod2Mask|Mod3Mask|Mod4Mask|Mod5Mask;
            shutter_clear=wifi_key_shutter_clear(display);
            /* This helper is forked before the access point can start. */
            int hotspot_owned=wifi_key_hotspot_owned();
            int eligible=!cancelled && !(pressed.xkey.state&modifiers) &&
                wifi_key_focus(display,window) && shutter_clear;
            if(eligible && (assigned_mode==1 || assigned_mode==2)) {
                message.type='T';
                if(!wifi_key_send(fd,&message))goto done;
            } else if(hotspot_owned) {
                /* The stock action for XF86Mail cannot be delivered while the
                 * same wlan0 belongs to MOD. A refused S1/modifier press also
                 * stays consumed so no stock edge can enter its menu. */
                message.blocked++;
            } else if(!cancelled && wifi_key_focus_mod_panel(display,window)) {
                /* The MOD panel took focus during the hold; never forward the
                 * captured pair to stock behind the panel. */
                message.cancelled++;
            } else if(!cancelled) {
                /* Not eligible: hand the exact stock pair back so the key keeps
                 * whatever meaning it had in this state. */
                if(wifi_key_forward(display,window,&pressed))message.forwarded++;
                if(wifi_key_forward(display,window,&event))message.forwarded++;
                XFlush(display);message.cancelled++;
            } else message.cancelled++;
        }
        if(wifi_key_x_error)break;
        /* Keep the passive grab unregistered while focus is outside the stock
         * hierarchy (MOD panel or elsewhere) so panel keys reach the panel
         * directly; re-register when stock focus returns. Only between
         * transactions: a live grab is never touched. */
        if(!active && !waiting && now-focus_check>=400) {
            focus_check=now;
            int stocked=wifi_key_focus(display,window);
            if(registered && !stocked) {
                for(unsigned i=0;i<ncodes;i++)
                    if(registered&(1u<<i))XUngrabKey(display,codes[i],AnyModifier,window);
                XSync(display,False);registered=0;
            } else if(!registered && stocked) {
                unsigned mask=0;int failed=0;
                for(unsigned i=0;i<ncodes;i++) {
                    if(!wifi_key_grab(display,window,codes[i])){failed=1;break;}
                    mask|=(1u<<i);
                }
                if(failed) {
                    for(unsigned i=0;i<ncodes;i++)
                        if(mask&(1u<<i))XUngrabKey(display,codes[i],AnyModifier,window);
                    XSync(display,False);wifi_key_x_error=0;focus_check=now+800;
                } else registered=mask;
            }
        }
        if(now-window_check>=NX_WIFI_KEY_WINDOW_CHECK_MS && !active) {
            Window current=None;unsigned count=0;
            wifi_key_find(display,DefaultRootWindow(display),0,&current,&count);
            if(!count || current!=window)break;
            window_check=now;
        }
    }
done:
    if(display) {
        for(unsigned i=0;i<ncodes;i++)
            if(registered&(1u<<i))XUngrabKey(display,codes[i],AnyModifier,window);
        XUngrabKeyboard(display,CurrentTime);XSync(display,False);XCloseDisplay(display);
    }
    message.type='F';message.state=WK_FAILED;if(!message.reason)message.reason=5;
    fn_log("wifi key helper exit reason=%u",message.reason);
    wifi_key_send(fd,&message);close(fd);_exit(0);
}
/* Mode reader. The file is small and read once at startup and on config
 * change notifications (inotify while the card is available); it is never
 * polled on the 250 ms tick. While media is paused the cached RAM mode is
 * used and no card path is opened. */
static int wifi_key_read_mode(void) {
    char path[PATH_MAX];
    if(snprintf(path,sizeof path,"%s/.state/%s",wifi_key_service.data,NX_WIFI_KEY_STATE)>=(int)sizeof path)return -1;
    int fd=open(path,O_RDONLY|O_NOFOLLOW|O_CLOEXEC);
    if(fd<0)return errno==ENOENT?0:-1;
    struct stat64 fd_stat;char bytes[8];ssize_t used=0;
    if(__fxstat64(3,fd,&fd_stat) || !S_ISREG(fd_stat.st_mode)){close(fd);return -1;}
    while(used<(ssize_t)sizeof bytes){
        ssize_t n=read(fd,bytes+used,sizeof bytes-used);
        if(n<0&&errno==EINTR)continue;
        if(n<=0)break;
        used+=n;
    }
    close(fd);
    if(used!=2||bytes[1]!='\n'||bytes[0]<'0'||bytes[0]>'2')return -1;
    return bytes[0]-'0';
}
static int wifi_key_launch_allowed(void) {
    char panel[PATH_MAX];
    if(!nx_mod_root_valid(wifi_key_service.runtime))return 0;
    /* The hotspot action is validated only when mode 2 actually dispatches a
     * press. A zero/invalid setting must remain able to launch the grab while
     * MOD owns wlan0; otherwise the stock XF86Mail handler would be restored. */
    if(wifi_key_service.mode!=1)return 1;
    /* Deployed runtime ships mfw-panel.sh (with connection arg support) directly;
     * do not require the standalone panel.sh wrapper that is not staged. */
    if(snprintf(panel,sizeof panel,"%s/mfw-panel.sh",wifi_key_service.runtime)>=(int)sizeof panel)return 0;
    return !access(panel,R_OK);
}
static void wifi_key_watch_close(void) {
    if(wifi_key_service.watch_fd>=0)close(wifi_key_service.watch_fd);
    wifi_key_service.watch_fd=-1;wifi_key_service.watch_state=0;
}
static int wifi_key_watch_open(void) {
    char state[PATH_MAX];
    if(!wifi_key_service.data[0]||
       snprintf(state,sizeof state,"%s/.state",wifi_key_service.data)>=(int)sizeof state)return 0;
    int fd=inotify_init1(IN_NONBLOCK|IN_CLOEXEC);
    if(fd<0)return 0;
    int wd=inotify_add_watch(fd,state,IN_CLOSE_WRITE|IN_MOVED_TO|IN_CREATE|IN_DELETE|
                            IN_ATTRIB|IN_DELETE_SELF|IN_MOVE_SELF);
    int watching=1;
    if(wd<0&&errno==ENOENT) {
        wd=inotify_add_watch(fd,wifi_key_service.data,IN_CREATE|IN_MOVED_TO|IN_ONLYDIR);
        watching=0;
    }
    if(wd<0){close(fd);return 0;}
    wifi_key_service.watch_fd=fd;wifi_key_service.watch_state=watching;
    return 1;
}
static void wifi_key_watch_drain(int *reload,int *reconnect) {
    if(wifi_key_service.watch_fd<0)return;
    char buffer[512] __attribute__((aligned(__alignof__(struct inotify_event))));
    for(;;) {
        ssize_t size=read(wifi_key_service.watch_fd,buffer,sizeof buffer);
        if(size<0&&errno==EINTR)continue;
        if(size<=0)break;
        for(size_t offset=0;offset+(size_t)sizeof(struct inotify_event)<=(size_t)size;) {
            struct inotify_event *event=(struct inotify_event *)(buffer+offset);
            offset+=sizeof(*event)+event->len;
            if(event->mask&IN_Q_OVERFLOW){*reload=1;continue;}
            if(!event->len&&(event->mask&(IN_DELETE_SELF|IN_MOVE_SELF))){
                *reconnect=1;*reload=1;continue;
            }
            if(!wifi_key_service.watch_state) {
                if(event->len&&!strcmp(event->name,".state")){
                    *reconnect=1;*reload=1;
                }
            } else if(event->mask&IN_IGNORED) {
                *reconnect=1;
            } else if(event->len&&!strcmp(event->name,NX_WIFI_KEY_STATE)) {
                *reload=1;
            }
        }
    }
}
static void wifi_key_shutdown(void) {
    if(wifi_key_service.fd>=0){close(wifi_key_service.fd);wifi_key_service.fd=-1;}
    if(wifi_key_service.pid && !wifi_key_service.terminating) {
        kill(wifi_key_service.pid,SIGKILL);wifi_key_service.terminating=1;
    }
}
static void wifi_key_init(void) {
    wifi_key_service.fd=-1;wifi_key_service.watch_fd=-1;
    wifi_key_service.resource_at=wifi_key_service.hotspot_at=wifi_key_service.watch_retry_at=-1;
    const char *root=getenv("NX300M_MOD_ROOT");
    /* NX300M_MOD_SOURCE_ROOT is the SD tree ram-stage.sh publishes; without it
     * the daemon runs straight from the card and both roots are the same. */
    const char *source=getenv("NX300M_MOD_SOURCE_ROOT");
    if(!nx_mod_root_valid(root))return;
    if(source&&*source&&!nx_mod_root_valid(source))return;
    snprintf(wifi_key_service.runtime,sizeof wifi_key_service.runtime,"%s",root);
    snprintf(wifi_key_service.data,sizeof wifi_key_service.data,"%s",
             source&&*source?source:root);
    wifi_key_service.enabled=1;
    if(media_paused) {
        /* Media pause restored from RAM at boot: do not open the card path. */
        wifi_key_service.mode=0;wifi_key_service.mode_loaded=0;wifi_key_service.mode_dirty=1;
    } else {
        if(wifi_key_watch_open())wifi_key_service.mode_dirty=1;
        else wifi_key_service.watch_retry_at=now_ms()+5000;
        wifi_key_service.mode=wifi_key_read_mode();
        wifi_key_service.mode_loaded=1;wifi_key_service.mode_dirty=0;
    }
    fn_log("wifi key init runtime=%s data=%s mode=%d",wifi_key_service.runtime,
           wifi_key_service.data,wifi_key_service.mode);
}
/* Mode 2: one-key hotspot toggle. The request goes through the same
 * panel-action wrapper the UI uses, so the script's flock, owner checks and
 * state publication are identical to a menu press. Double-forked: the daemon
 * never waits for a radio start, and the child is reparented away from the
 * helper's signal set. */
static void wifi_key_hotspot_toggle(int stop) {
    char launcher[PATH_MAX];
    if(snprintf(launcher,sizeof launcher,"%s/mfw-panel-actions.sh",wifi_key_service.runtime)>=(int)sizeof launcher)return;
    if(access(launcher,R_OK))return;
    pid_t parent=getpid(),pid=fork();
    if(pid<0)return;
    if(!pid) {
        if(prctl(PR_SET_PDEATHSIG,SIGKILL) || getppid()!=parent)_exit(125);
        if(fork())_exit(0);
        setsid();
        int fd=open("/dev/null",O_RDWR);
        if(fd>=0){dup2(fd,0);dup2(fd,1);dup2(fd,2);if(fd>2)close(fd);}
        close_inherited_fds();
        execl("/bin/sh","sh",launcher,stop?"hotspot-stop":"hotspot-toggle",(char *)NULL);
        _exit(127);
    }
    /* Reap the short-lived intermediate so it cannot linger as a zombie. */
    int status;waitpid(pid,&status,0);
}
/* A confirmed press from the helper. Mode 1 opens the connection page; mode 2
 * toggles the hotspot. The mode is re-read here as well, because the helper
 * may have been started under a previous value. */
static void wifi_key_trigger(long long triggered_at) {
    int mode=wifi_key_service.mode;
    if(mode!=1&&mode!=2)return;
    fn_log("wifi key trigger mode=%d",mode);
    if(mode==1){panel_launch_connection(triggered_at);return;}
    int stop=wifi_key_hotspot_owned();
    fprintf(stderr,"NX_WIFI_KEY_HOTSPOT trigger_ms=%lld action=%s\n",triggered_at,stop?"stop":"start");
    wifi_key_hotspot_toggle(stop);
}
static void wifi_key_poll(void) {
    long long now=now_ms();
    if(!wifi_key_service.enabled)return;
    /* Reap the helper before any mode/ownership return so mode 0 and a
     * stopped hotspot cannot strand a zombie and pin the service pid. */
    if(wifi_key_service.pid) {
        int status;pid_t reaped=waitpid(wifi_key_service.pid,&status,WNOHANG);
        if(reaped==wifi_key_service.pid || (reaped<0 && errno==ECHILD)) {
            struct wifi_key_message final;
            for(unsigned i=0;wifi_key_service.fd>=0 && i<32;i++) {
                ssize_t size=recv(wifi_key_service.fd,&final,sizeof final,MSG_DONTWAIT);
                if(size!=(ssize_t)sizeof final)break;
                if(final.type=='F') {
                    wifi_key_service.reason=(int)final.reason;
                    wifi_key_service.consumed=final.consumed;
                    wifi_key_service.blocked=final.blocked;
                    wifi_key_service.cancelled=final.cancelled;
                    wifi_key_service.forwarded=final.forwarded;
                    wifi_key_service.failures++;
                }
            }
            if(reaped==wifi_key_service.pid && WIFEXITED(status) && WEXITSTATUS(status)==124) {
                wifi_key_service.timeouts++;wifi_key_service.reason=7;
                fputs("NX_WIFI_KEY_DEADLINE helper exited; grab released by connection close\n",stderr);
            }
            wifi_key_service.pid=0;wifi_key_service.terminating=0;wifi_key_shutdown();
            wifi_key_service.state=WK_FAILED;
            wifi_key_service.retry=now+NX_WIFI_KEY_RETRY_MS;
        }
    }
    if(now>=wifi_key_service.hotspot_at) {
        /* /var/run is tmpfs (RAM), safe while media is paused. */
        wifi_key_service.hotspot_owned=wifi_key_hotspot_owned();
        wifi_key_service.hotspot_at=now+NX_WIFI_KEY_HOTSPOT_POLL_MS;
    }
    int mode=wifi_key_service.mode;
    if(media_paused) {
        /* Card access is forbidden while media is paused: use the cached RAM
         * mode only and drop the card watch until media returns. */
        if(wifi_key_service.watch_fd>=0) {
            wifi_key_watch_close();
            wifi_key_service.mode_dirty=1;
        }
    } else {
        if(wifi_key_service.watch_fd<0&&now>=wifi_key_service.watch_retry_at) {
            if(wifi_key_watch_open())wifi_key_service.mode_dirty=1;
            else wifi_key_service.watch_retry_at=now+5000;
        }
        if(wifi_key_service.watch_fd>=0) {
            int reload=0,reconnect=0;
            wifi_key_watch_drain(&reload,&reconnect);
            if(reconnect) {
                wifi_key_watch_close();
                if(wifi_key_watch_open())wifi_key_service.watch_retry_at=-1;
                else wifi_key_service.watch_retry_at=now+5000;
                reload=1;
            }
            if(reload)wifi_key_service.mode_dirty=1;
        }
        if(!wifi_key_service.mode_loaded||wifi_key_service.mode_dirty) {
            mode=wifi_key_read_mode();
            wifi_key_service.mode_loaded=1;wifi_key_service.mode_dirty=0;
        }
    }
    if(mode!=wifi_key_service.mode) {
        /* Mode change is a real state transition: drop the current helper so
         * the grab is released by its connection close before the next mode
         * takes effect. An invalid value, such as the observed -3, remains
         * failed instead of being silently reported as stock mode 0. */
        wifi_key_service.mode=mode;
        wifi_key_service.state_at=now;
        if(wifi_key_service.pid)wifi_key_shutdown();
        fprintf(stderr,"NX_WIFI_KEY_MODE mode=%d\n",mode);
        fn_log("wifi key mode=%d hotspot=%d",mode,wifi_key_service.hotspot_owned);
    }
    if(mode<=0 && !wifi_key_service.hotspot_owned) {
        if(wifi_key_service.pid)wifi_key_shutdown();
        wifi_key_service.state=WK_FAILED;wifi_key_service.reason=mode<0?8:0;
        return;
    }
    if(mode<0)wifi_key_service.reason=8;
    else wifi_key_service.reason=0;
    if(stopping || (media_paused && !wifi_key_service.hotspot_owned)) {
        wifi_key_shutdown();return;
    }
    if(wifi_key_service.pid && !wifi_key_service.terminating) {
        struct wifi_key_message message;
        for(unsigned i=0;i<32;i++) {
            ssize_t size=recv(wifi_key_service.fd,&message,sizeof message,MSG_DONTWAIT);
            if(size<0 && (errno==EAGAIN || errno==EWOULDBLOCK))break;
            if(size!=(ssize_t)sizeof message){wifi_key_service.failures++;wifi_key_shutdown();break;}
            wifi_key_service.heartbeat=now;wifi_key_service.state=(int)message.state;
            wifi_key_service.reason=(int)message.reason;
            if(message.state==WK_WAIT_RELEASE||message.state==WK_READY||message.state==WK_HOLDING)
                wifi_key_service.state=message.state;
            wifi_key_service.consumed=message.consumed;
            wifi_key_service.blocked=message.blocked;
            wifi_key_service.cancelled=message.cancelled;
            wifi_key_service.forwarded=message.forwarded;
            if(message.type=='T') {
                wifi_key_service.triggers++;
                fprintf(stderr,"NX_WIFI_KEY_DISPATCH trigger_ms=%lld\n",message.triggered_at);
                wifi_key_trigger(message.triggered_at);
            } else if(message.type=='F'){wifi_key_service.failures++;wifi_key_shutdown();break;}
        }
        if(!wifi_key_service.terminating &&
            ((wifi_key_service.state==WK_STARTING && now-wifi_key_service.started>NX_WIFI_KEY_INIT_MS) ||
             (wifi_key_service.state!=WK_STARTING && now-wifi_key_service.heartbeat>NX_WIFI_KEY_HEARTBEAT_MS))) {
            wifi_key_service.timeouts++;wifi_key_service.reason=6;wifi_key_shutdown();
        }
    }
    if(wifi_key_service.pid || now<wifi_key_service.retry)return;
    if(!wifi_key_launch_allowed()){wifi_key_shutdown();return;}
    wifi_key_service.resource_probes++;
    int sockets[2];
    if(socketpair(AF_UNIX,SOCK_DGRAM,0,sockets)){wifi_key_service.retry=now+2000;return;}
    fcntl(sockets[0],F_SETFD,FD_CLOEXEC);fcntl(sockets[1],F_SETFD,FD_CLOEXEC);
    pid_t parent=getpid(),child=fork();
    if(!child){close(sockets[0]);wifi_key_child(sockets[1],parent);}
    close(sockets[1]);
    if(child<0){close(sockets[0]);wifi_key_service.retry=now+2000;return;}
    wifi_key_service.pid=child;wifi_key_service.fd=sockets[0];
    wifi_key_service.state=WK_STARTING;wifi_key_service.reason=0;
    wifi_key_service.started=wifi_key_service.heartbeat=now;
}
static void wifi_key_status(char *json,size_t capacity) {
    const char *state=!wifi_key_service.enabled?"disabled":wifi_key_service.mode<0?"invalid-mode":
        !wifi_key_service.mode&&!wifi_key_service.hotspot_owned?"off":
        stopping?"stopping":media_paused?"paused":wifi_key_service.terminating?"terminating":
        !wifi_key_service.pid?"unavailable":
        wifi_key_service.state==WK_STARTING?"starting":wifi_key_service.state==WK_WAIT_RELEASE?"waiting-release":
        wifi_key_service.state==WK_HOLDING?"holding":wifi_key_service.state==WK_READY?"ready":"failed";
    snprintf(json,capacity,"{\"mode\":%d,\"state\":\"%s\",\"reason\":%d,\"radio\":\"%s\","
        "\"helper_pid\":%ld,\"triggers\":%u,\"consumed\":%u,\"blocked\":%u,"
        "\"cancelled\":%u,\"forwarded\":%u,\"timeouts\":%u,\"failures\":%u}",
        wifi_key_service.mode,state,wifi_key_service.reason,
        wifi_key_service.hotspot_owned?"held":"idle",(long)wifi_key_service.pid,
        wifi_key_service.triggers,wifi_key_service.consumed,wifi_key_service.blocked,
        wifi_key_service.cancelled,wifi_key_service.forwarded,
        wifi_key_service.timeouts,wifi_key_service.failures);
}
#endif
