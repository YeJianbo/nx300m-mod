/* Shared panel launcher. The passive evdev helper recognizes Fn hold/release;
 * no key grab, synthetic stock input or periodic X keymap query is needed. */
#include "../mod_paths.h"
#include <sys/prctl.h>
#include "fn_log.h"
static struct {
    char launcher[PATH_MAX],lut_launcher[PATH_MAX],disabled[PATH_MAX],no_shortcut[PATH_MAX];
    pid_t pid;
    int enabled;
} panel_shortcut;

static void panel_shortcut_init(void) {
    const char *opt_in=getenv("NX_REMOTE_PANEL_SHORTCUT");
    const char *root=getenv("NX300M_MOD_ROOT");
    struct stat state;
    fn_log("panel shortcut init root=%s opt_in=%s", root?root:"(unset)", opt_in?opt_in:"(unset)");
    if (!nx_mod_root_valid(root)) { fn_log("panel shortcut disabled: invalid mod root"); return; }
    snprintf(panel_shortcut.launcher,sizeof panel_shortcut.launcher,"%s/mfw-panel.sh",root);
    snprintf(panel_shortcut.lut_launcher,sizeof panel_shortcut.lut_launcher,"%s/lut-panel.sh",root);
    snprintf(panel_shortcut.disabled,sizeof panel_shortcut.disabled,"%s/DISABLED",root);
    snprintf(panel_shortcut.no_shortcut,sizeof panel_shortcut.no_shortcut,"%s/NO_PANEL_SHORTCUT",root);
    if (stat(panel_shortcut.launcher,&state) || !S_ISREG(state.st_mode) || access(panel_shortcut.launcher,R_OK)) {
        fn_log("panel shortcut disabled: launcher missing path=%s",panel_shortcut.launcher);
        return;
    }
    panel_shortcut.enabled=opt_in && !strcmp(opt_in,"1");
    if (panel_shortcut.enabled)
        fputs("NX_PANEL_SHORTCUT passive Fn hold 1200ms, launch on release\n",stderr);
    fn_log("panel shortcut enabled=%d launcher=%s",panel_shortcut.enabled,panel_shortcut.launcher);
}
static void fn_log_exit(const char *stage) {
    fn_log("daemon exit stage=%s",stage);
}
static int panel_shortcut_allowed(void) {
    return panel_shortcut.enabled && !media_paused && !stopping &&
        access(panel_shortcut.disabled,F_OK) && access(panel_shortcut.no_shortcut,F_OK);
}
static void panel_launch_script(long long triggered_at,const char *script,int lut);
/* Wi-Fi key mode 1: same launcher, one extra argument that makes panel.sh
 * open the phone-connection guide. Kept separate so the Fn path keeps its
 * argument-free exec. */
static void panel_launch_connection(long long triggered_at);
/* Playback-photo Fn long-press: same launcher with the fixed `srw`
 * argument (mode 3 below; fn-panel.sh forces --mfw-services --srw). */
static void panel_launch_srw(long long triggered_at);
static void custom_key_launch_panel(long long triggered_at) { panel_launch_script(triggered_at,panel_shortcut.launcher,0); }
static void custom_key_launch_lut_panel(long long triggered_at) {
    if (access(panel_shortcut.lut_launcher,R_OK)) { fn_log("lut panel skipped: launcher missing path=%s",panel_shortcut.lut_launcher); return; }
    panel_launch_script(triggered_at,panel_shortcut.lut_launcher,1);
}
static void panel_launch_connection(long long triggered_at) {
    panel_launch_script(triggered_at,panel_shortcut.launcher,2);
}
static void panel_launch_srw(long long triggered_at) {
    panel_launch_script(triggered_at,panel_shortcut.launcher,3);
}
static void panel_launch_script(long long triggered_at,const char *script,int lut) {
    if (media_paused || stopping) { fn_log("panel launch skipped: media_paused=%d stopping=%d",media_paused,stopping); return; }
    if (panel_shortcut.pid) { fn_log("panel launch skipped: previous panel pid=%ld still running",(long)panel_shortcut.pid); return; }
    if (!panel_shortcut.launcher[0] || !access(panel_shortcut.disabled,F_OK) || !access(panel_shortcut.no_shortcut,F_OK)) {
        fn_log("panel launch skipped: launcher=%s disabled=%d no_shortcut=%d",
            panel_shortcut.launcher[0]?"set":"empty",
            panel_shortcut.disabled[0]?!access(panel_shortcut.disabled,F_OK):-1,
            panel_shortcut.no_shortcut[0]?!access(panel_shortcut.no_shortcut,F_OK):-1);
        return;
    }
    long long fork_started=now_ms();
    pid_t parent=getpid(),pid=fork();
    if (pid<0) { fprintf(stderr,"NX_PANEL_START failed errno=%d\n",errno);fn_log("panel fork failed errno=%d",errno);return; }
    if (!pid) {
        /* The shell execs nxui, so the death signal also covers an open panel.
         * Check PPID after prctl to close the fork/parent-exit race. */
        signal(SIGINT,SIG_DFL);signal(SIGTERM,SIG_DFL);signal(SIGCHLD,SIG_DFL);
        if (prctl(PR_SET_PDEATHSIG,SIGTERM) || getppid()!=parent) _exit(125);
        /* The daemon runs at nice 19. Restore interactive priority before
         * the shell's preparation, not only after nxui reaches main(). */
        if (setpriority(PRIO_PROCESS,0,0))
            fprintf(stderr,"NX_PANEL_PRIORITY failed errno=%d\n",errno);
        close_inherited_fds();
        char trigger_value[32],fork_value[32];
        snprintf(trigger_value,sizeof trigger_value,"%lld",triggered_at);
        snprintf(fork_value,sizeof fork_value,"%lld",fork_started);
        if (setenv("NX_PANEL_TRIGGER_MS",trigger_value,1) || setenv("NX_PANEL_FORK_MS",fork_value,1))
            fprintf(stderr,"NX_PANEL_TIMING_ENV failed errno=%d\n",errno);
        if (lut==1 || lut==2) {
            /* mfw-panel.sh redirects itself; lut-panel.sh does not, and its
             * stderr is the only on-card evidence when the camera hangs. */
            const char *log=getenv("NX_FN_KEY_LOG");
            if (log && *log) {
                int fd=open(log,O_WRONLY|O_APPEND|O_CREAT|O_CLOEXEC,0600);
                if (fd>=0) { dup2(fd,1); dup2(fd,2); if (fd>2) close(fd); }
            }
            /* lut-panel.sh only opens the interactive panel when this is set;
             * without it the panel renders but every tap is swallowed by
             * --dry-run. The Fn long-press path is an explicit live launcher. */
            if (setenv("NX_LUT_PANEL_LIVE","1",1))
                fprintf(stderr,"NX_PANEL_ENV failed name=NX_LUT_PANEL_LIVE errno=%d\n",errno);
        }
        if (lut) {
            /* FAT gives the card a new inode identity after every card-reader
             * round trip; lut-panel.sh rejects a stale inherited identity.
             * Mode 3 (srw) needs the recomputed identity too: fn-panel.sh
             * passes the data root to nxui, whose SRW catalogue reads
             * looks from it. It gets no log redirect or LIVE flag here
             * because fn-panel.sh redirects itself. */
            const char *source=getenv("NX300M_MOD_SOURCE_ROOT");
            struct stat st; char id[64];
            if (source && *source && !stat(source,&st)) {
                snprintf(id,sizeof id,"%lu:%lu",(unsigned long)st.st_dev,(unsigned long)st.st_ino);
                setenv("NX300M_MOD_SOURCE_ID",id,1);
            } else { unsetenv("NX300M_MOD_SOURCE_ROOT"); unsetenv("NX300M_MOD_SOURCE_ID"); }
        }
        long long exec_at=now_ms();
        fprintf(stderr,"NX_PANEL_EXEC pid=%ld trigger_ms=%lld fork_ms=%lld exec_ms=%lld elapsed_ms=%lld nice=%d script=%s\n",
                (long)getpid(),triggered_at,fork_started,exec_at,exec_at-triggered_at,getpriority(PRIO_PROCESS,0),script);
        /* Record the last completed three-channel upload before another
         * look replaces it. No polling or SD I/O on the capture thread. */
        if(lut==1) {
            int status_fd=open("/var/run/nx300m-lut-status.json",O_RDONLY|O_NONBLOCK|O_NOFOLLOW|O_CLOEXEC);
            if(status_fd>=0) {
                char body[1040];
                ssize_t n=read(status_fd,body,sizeof body);
                close(status_fd);
                if(n>2 && body[0]=='{' && body[n-2]=='}' && body[n-1]=='\n' &&
                   !memchr(body,'\n',(size_t)n-1))
                    fprintf(stderr,"LUT_LAST_UPLOAD %.*s",(int)n,body);
            }
        }
        fn_log("panel exec pid=%ld elapsed_ms=%lld script=%s",(long)getpid(),exec_at-triggered_at,script);
        if(lut==2) execl("/bin/sh","sh",script,"connection",(char *)NULL);
        else if(lut==3) execl("/bin/sh","sh",script,"srw",(char *)NULL);
        else execl("/bin/sh","sh",script,(char *)NULL);
        fprintf(stderr,"NX_PANEL_EXEC failed errno=%d\n",errno);
        fn_log("panel exec failed errno=%d script=%s",errno,script);
        _exit(127);
    }
    panel_shortcut.pid=pid;
    long long fork_finished=now_ms();
    fprintf(stderr,"NX_PANEL_START pid=%ld trigger_ms=%lld fork_ms=%lld fork_elapsed_ms=%lld elapsed_ms=%lld\n",
            (long)pid,triggered_at,fork_started,fork_finished-fork_started,fork_finished-triggered_at);
    fn_log("panel forked pid=%ld elapsed_ms=%lld",(long)pid,fork_finished-triggered_at);
}
static void panel_shortcut_poll(void) {
    if (panel_shortcut.pid) {
        int status;
        pid_t result=waitpid(panel_shortcut.pid,&status,WNOHANG);
        if (result==panel_shortcut.pid || (result<0 && errno==ECHILD)) {
            if (result>0) {
                fprintf(stderr,"NX_PANEL_EXIT pid=%ld status=%d\n",(long)result,status);
                fn_log("panel exited pid=%ld status=%d",(long)result,status);
            } else fn_log("panel pid vanished without exit status");
            panel_shortcut.pid=0;
        }
    }
}
