/* Custom-key short/long/double action names, read from three single-value
 * files:
 *
 *   .state/panel-key-short    default: lut
 *   .state/panel-key-long     default: menu
 *   .state/panel-key-double   default: none (double tap not detected)
 *
 * Recognised values are the fixed launcher actions below. Anything else,
 * a missing file or a non-regular file keeps the default; the files are
 * re-read per dispatch so a setting change needs no daemon restart. Only
 * launcher names are accepted - no script path, argument or program is ever
 * taken from the card. */
#ifndef NX_REMOTE_SHORTCUT_ACTIONS_H
#define NX_REMOTE_SHORTCUT_ACTIONS_H
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

extern int __fxstat64(int,int,struct stat64 *);
extern int __xstat64(int,const char *,struct stat64 *);

#define NX_SHORTCUT_SHORT_STATE  "panel-key-short"
#define NX_SHORTCUT_LONG_STATE   "panel-key-long"
#define NX_SHORTCUT_DOUBLE_STATE "panel-key-double"

/* Double-tap timing, reused from the Fn recognizer: each tap is shorter than
 * 350 ms and the second press starts within 500 ms of the first release. The
 * window only delays a single tap when panel-key-double is not `none`. */
#define NX_SHORTCUT_DOUBLE_PRESS_MS 350
#define NX_SHORTCUT_DOUBLE_GAP_MS   500

/* Fixed action set. `settings` and `menu` both open the MFW panel, whose main
 * page is titled 系统设置; the alias exists so a settings UI can name the
 * destination without implying a sub-page this build cannot select. */
enum {
    NX_SHORTCUT_NONE=0,
    NX_SHORTCUT_LUT,
    NX_SHORTCUT_MENU,
    NX_SHORTCUT_SETTINGS,
    NX_SHORTCUT_CONNECTION,
    NX_SHORTCUT_CYCLE,
    NX_SHORTCUT_LUT_OFF,
    NX_SHORTCUT_PREVIEW,
    /* Accepted so a settings UI that writes `mode` never falls back to a
     * different action. Dispatch reports it unavailable instead of switching:
     * the card-only build has no /var/run/nx300m-firmware-mod-ready backend. */
    NX_SHORTCUT_MODE
};

static const char *shortcut_action_name(int action) {
    switch(action) {
    case NX_SHORTCUT_LUT:return "lut";
    case NX_SHORTCUT_MENU:return "menu";
    case NX_SHORTCUT_SETTINGS:return "settings";
    case NX_SHORTCUT_CONNECTION:return "connection";
    case NX_SHORTCUT_CYCLE:return "cycle";
    case NX_SHORTCUT_LUT_OFF:return "lut-off";
    case NX_SHORTCUT_PREVIEW:return "preview";
    case NX_SHORTCUT_MODE:return "mode";
    default:return "none";
    }
}
/* Trim surrounding ASCII whitespace so an editor's trailing newline is not a
 * different value. The token itself must match completely. */
static int shortcut_action_parse(const char *text,size_t length) {
    while(length && (text[length-1]=='\n'||text[length-1]=='\r'||
                     text[length-1]==' '||text[length-1]=='\t'))length--;
    while(length && (*text==' '||*text=='\t')){text++;length--;}
    if(length==3 && !memcmp(text,"lut",3))return NX_SHORTCUT_LUT;
    if(length==4 && !memcmp(text,"menu",4))return NX_SHORTCUT_MENU;
    if(length==4 && !memcmp(text,"none",4))return NX_SHORTCUT_NONE;
    if(length==10 && !memcmp(text,"connection",10))return NX_SHORTCUT_CONNECTION;
    if(length==8 && !memcmp(text,"settings",8))return NX_SHORTCUT_SETTINGS;
    if(length==5 && !memcmp(text,"cycle",5))return NX_SHORTCUT_CYCLE;
    if(length==7 && !memcmp(text,"lut-off",7))return NX_SHORTCUT_LUT_OFF;
    if(length==7 && !memcmp(text,"preview",7))return NX_SHORTCUT_PREVIEW;
    if(length==4 && !memcmp(text,"mode",4))return NX_SHORTCUT_MODE;
    return -1;
}
/* Returns the configured action or `fallback` when the file is absent,
 * unreadable, oversized or holds an unrecognised value. */
static int shortcut_action_read(const char *root,const char *name,int fallback) {
    char path[PATH_MAX],text[32];
    if(!root || !*root)return fallback;
    if(snprintf(path,sizeof path,"%s/.state/%s",root,name)>=(int)sizeof path)return fallback;
    /* O_NONBLOCK keeps a stray FIFO from stalling the status/poll thread; the
     * regular-file check below rejects it before any read. */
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
    int action=shortcut_action_parse(text,used);
    return action<0?fallback:action;
}
#endif
