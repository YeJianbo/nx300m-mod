/* Single-window feature navigation. Readiness is sampled on entry, not polled. */
#include "mode_dial_x11.h"
#include "settings_animation_status.h"
/* Custom key values, reader, defaults and token names are the dispatch
 * daemon's own; the settings page must not re-implement them. */
#include "remote/shortcut_actions.h"
struct nx_ui_lens {char id[64],label[128];int min,max;};
static void feature_lens_add_manage_rows(void);
static struct nx_ui_lens feature_lenses[64];
static int feature_lens_count,feature_lens_selected=-1,feature_focal;
static int feature_fw_loaded,feature_iso_loaded,feature_preview_enabled,feature_mode_locked=-1;
static int feature_x11_mode_ready;
static int feature_dial_boot;
static const char *const dial_boot_names[]={"沿用上次","保持解锁","取景后锁定"};
static const char *const dial_mode_names[]={"P","A","S","M"};
static int feature_animation_ram_ready;
static int feature_animation_mode=-1,feature_iso_lock=-1,feature_current_mode=-1;
static int feature_auto_iso_max;
/* Pure-MFW companions present (control script + RAM helper), and the
 * live ceiling read back on page entry (-1 = not read). The saved
 * preference above and this live value are separate facts. */
static int feature_auto_iso_ram_ready,feature_auto_iso_live=-1;
static int feature_shutter_safe_loaded,feature_shutter_safe_choice=-1,feature_shutter_safe_equiv;
static int feature_shutter_safe_ram_ready;
static int feature_saved_shutter_safe;
static const char *const feature_shutter_safe_names[]={"关","1/60","1/125","1/250","1/500","焦距"};
/* Single-select popup. A settings row must never cycle its value on
 * one press. Keep the owning page and row while the choice floats above it;
 * only the confirmation changes the saved value. */
#define NX_FEATURE_POPUP_MAX 68
static int feature_popup_open,feature_popup_page,feature_popup_row,feature_popup_count;
static int feature_popup_selected,feature_popup_current;
/* Set while a confirmed option is being applied. It prevents an option whose
 * name is also a row opener (autostart/disable) from reopening the popup. */
static int feature_popup_applying;
static char feature_popup_labels[NX_FEATURE_POPUP_MAX][128];
static char feature_popup_actions[NX_FEATURE_POPUP_MAX][64];
extern int __lxstat64(int,const char *,struct stat64 *);
extern int __fxstat64(int,int,struct stat64 *);
/* This is the saved preference. The running cap changes at enable/sync. */
static int feature_saved_fps=30;
/* 0 = classic 800x480 panel, 1 = floating HUD, 2 = fullscreen live carousel.
 * Sampled on page entry from the same strict reader the LUT panel uses. */
static int feature_saved_layout;
/* Reference sample is a classic-fullscreen-only presentation switch. */
static int feature_reference_sample;
static enum nx_hud_theme feature_hud_theme;
static const char *const feature_hud_theme_names[]={
    [NX_HUD_THEME_CLASSIC]="原版",
    [NX_HUD_THEME_CAROUSEL]="胶片轮播",
    [NX_HUD_THEME_SLIM]="精简轮播"
};
static int feature_hud_motion,feature_hud_auto_hide,feature_panel_preview;
static int feature_lut_keep_awake;
/* 0 = standard photo LUT only (no S2 liveview modification), 1 = experimental S2 live preview. */
static int feature_saved_preview;
static int feature_saved_mode_lock,feature_saved_animation,feature_saved_iso_lock;
static char feature_values[NXUI_MAX_ITEMS][128];
static unsigned char feature_disabled[NXUI_MAX_ITEMS];
/* Wireless controls (2026-11-11): runtime state markers under /var/run,
 * sampled when the page opens. off/starting:<stage>/on/stopping/failed:<stage>
 * come from the control scripts; the page never starts anything on its own.
 * The hotspot address comes from the address file the script writes on a
 * successful start, never from an assumption. */
static char feature_hotspot_state[32],feature_hotspot_ssid[40],feature_hotspot_address[32];
static char feature_telnet_state[32],feature_telnet_address[64];
/* Saved password-mode preference (0 = WPA2, 1 = open AP) and the mode the
 * running hostapd actually uses. The live value comes from the runtime
 * security marker so a preference changed while the AP is up cannot make the
 * pairing card claim the wrong QR type. Neither flag is the HTTP auth switch:
 * .state/remote-auth.enabled stays independent in both modes. */
static int feature_hotspot_open,feature_hotspot_live_open,feature_hotspot_live_security_known;
/* On-screen credential. The value comes from the HOTSPOT_CREDENTIALS line the
 * script prints on the child pipe; nxui masks it before anything reaches a log,
 * and this buffer is never written to a file. It is cleared when the page
 * closes or the hotspot stops. */
static int feature_saved_value(const char *name,int fallback);
static char feature_hotspot_password[24],feature_remote_address[48];
static char feature_auth_key[17];
static int feature_auth_pairing;
static int feature_wifi_key_bind;
/* Body status (H04): last manual helper refresh only. Opening this page
 * samples nothing; the values stay at 尚未读取 until the user presses the
 * refresh row, whose one helper run (panel-actions.sh body-status) is the
 * only thermister/prefman access. A field the helper could not read stays
 * 未知 here, never 0 and never a percent or millivolt conversion. */
static int feature_body_sampled;
static long long feature_body_shutter,feature_body_release,feature_body_capacity_raw;
static int feature_body_shutter_known,feature_body_release_known,feature_body_capacity_raw_known;
static int feature_body_level,feature_body_charging;
static int feature_body_level_known,feature_body_charging_known;
static long feature_body_temperature,feature_body_dsp_temperature;
static int feature_body_temperature_known,feature_body_dsp_temperature_known;
/* Millivolt reading (H03): only the helper's own voltage_mv line counts.
 * The stock 1.15 kernel exposes no voltage_now source, so the field is
 * normally unknown; a capacity digit is never converted into millivolts. */
static long feature_body_voltage_mv;
static int feature_body_voltage_known;
/* View assist: five saved .state switches; legacy view-grid/view-hist
 * files are ignored. Live state comes from the daemon's /var/run status
 * file, sampled on entry: alive is the control script's pidfile identity,
 * fresh is a heartbeat_ms within 3000 ms on the same CLOCK_MONOTONIC clock
 * (the daemon's own expiry contract). Numbers are exposed only from a
 * fresh dynamic frame; a missing clip/center line stays unknown, never 0. */
static int feature_view_mask,feature_view_zebra;
static int feature_view_center,feature_view_pip,feature_view_ghost;
static char feature_view_sync_notice[64];
static const char *const feature_view_mask_names[]={"关","65:24","2.35:1"};
static const char *const feature_view_zebra_names[]={"关","95%","99%"};
static const char *const feature_view_onoff[]={"关","开"};
static int feature_view_alive,feature_view_fresh,feature_view_overlay_shown;
/* -1 unknown, 0 off (static aids only), 1 on (fresh frame), 2 unavailable. */
static int feature_view_dynamic=-1;
static int feature_view_clip95_known,feature_view_clip99_known;
static int feature_view_center_ire=-1;
static unsigned feature_view_clip95_x10,feature_view_clip99_x10;
/* REC-key bindings (K01/K02): the remote daemon re-reads these three
 * .state files per gesture, so a confirmed choice applies to the next
 * press with no restart. Values are the daemon's fixed tokens; anything
 * unrecognised reads back as stock (0), never as a fabricated action. */
static int feature_rec_short,feature_rec_double,feature_rec_long;
static const char *const feature_rec_names[]={"原厂录像","预览","RAW+JPEG","录像","短半按","对焦点回中","转接环检焦"};
static const char *const feature_rec_tokens[]={"stock","preview","raw-jpeg","record","af-on","af-centre","mf-zoom"};
/* REC back-focus (K02): runtime-only switch state sampled on page entry:
 * 0 off, 1 on, 2 unknown. Available only with both shipped companions. */
static int feature_back_focus_state=2,feature_back_focus_available;
static pid_t feature_back_focus_pid;
static int feature_back_focus_fd=-1,feature_back_focus_requested;
static long long feature_back_focus_deadline;
/* High-ISO NR (N01): the panel action writes this preference only after
 * the control script's verified read-back, mirroring fw-shutter-safe. */
static int feature_highiso_nr;
static const char *const feature_highiso_nr_names[]={"原厂","细节优先","低降噪"};
/* Interval shooting (I01/I02): saved presets only; the daemon owns the
 * running state and publishes status.txt under the runtime state dir. */
static int feature_interval_sec=10,feature_interval_count=30;
static int feature_interval_alive,feature_interval_ok,feature_interval_skipped;
static int feature_keepawake_on;
static int feature_interval_lcd_saved,feature_interval_lcd_available;
static char feature_interval_phase[24],feature_interval_reason[32],feature_interval_lcd_effective[16];
static const int feature_interval_secs[]={5,10,30,60};
static const int feature_interval_counts[]={10,30,100,0};
static const char *const feature_interval_count_names[]={"10 张","30 张","100 张","不限"};
static int feature_body_number(const char *value,long long *out) {
    if(!value||!*value||!strcmp(value,"unknown"))return 0;
    char *end=NULL;long long parsed=strtoll(value,&end,10);
    if(end==value||*end)return 0;
    *out=parsed;return 1;
}
/* Parse the helper's --panel key=value lines. Returns 1 and marks the
 * sample taken only when at least one recognised field was present, so a
 * garbled or empty child output can never replace the last good values
 * with fabricated ones. */
static int feature_body_parse(const char *output) {
    if(!output)return 0;
    int seen=0;const char *p=output;
    while(*p) {
        const char *e=strchr(p,'\n');
        int len=e?(int)(e-p):(int)strlen(p);
        while(len>0&&(p[len-1]=='\r'||p[len-1]==' '||p[len-1]=='\t'))len--;
        char line[128];
        if(len>=(int)sizeof line)len=(int)sizeof line-1;
        memcpy(line,p,(size_t)len);line[len]=0;
        char *eq=strchr(line,'=');
        if(eq) {
            *eq=0;const char *value=eq+1;long long parsed=0;int known=feature_body_number(value,&parsed);
            if(!strcmp(line,"shutter_count")){seen=1;feature_body_shutter_known=known;if(known)feature_body_shutter=parsed;}
            else if(!strcmp(line,"capture_release_count")){seen=1;feature_body_release_known=known;if(known)feature_body_release=parsed;}
            else if(!strcmp(line,"battery_level")){seen=1;feature_body_level_known=known;if(known)feature_body_level=(int)parsed;}
            else if(!strcmp(line,"battery_charging")){
                seen=1;
                if(!strcmp(value,"true")){feature_body_charging_known=1;feature_body_charging=1;}
                else if(!strcmp(value,"false")){feature_body_charging_known=1;feature_body_charging=0;}
                else feature_body_charging_known=0;
            }
            else if(!strcmp(line,"battery_capacity_raw")){seen=1;feature_body_capacity_raw_known=known;if(known)feature_body_capacity_raw=parsed;}
            else if(!strcmp(line,"voltage_mv")){seen=1;feature_body_voltage_known=known;if(known)feature_body_voltage_mv=(long)parsed;}
            else if(!strcmp(line,"temperature_c")){seen=1;feature_body_temperature_known=known;if(known)feature_body_temperature=(long)parsed;}
            else if(!strcmp(line,"dsp_temperature_c")){seen=1;feature_body_dsp_temperature_known=known;if(known)feature_body_dsp_temperature=(long)parsed;}
        }
        if(!e)break;
        p=e+1;
    }
    if(seen)feature_body_sampled=1;
    return seen;
}
/* Last daemon-published aid readouts. A missing or garbled status file
 * leaves every number unknown: the page shows the saved switch state
 * only, never a fabricated percentage. */
static int feature_rec_read(const char *name) {
    char path[NXUI_PATH],token[32];
    if(snprintf(path,sizeof path,"%s/.state/%s",nx_ui_data_root(),name)>=(int)sizeof path)return 0;
    FILE *in=fopen(path,"r");
    if(!in)return 0;
    int found=fscanf(in,"%31s",token)==1;
    fclose(in);
    if(!found)return 0;
    for(int i=0;i<7;i++)if(!strcmp(token,feature_rec_tokens[i])||
       (i==0&&!strcmp(token,"none")))return i;
    return 0;
}
/* LCD-off capability for page 14: the same probe interval.sh status
 * reports as lcd_off_available (helper opens the panel node, no ioctl).
 * Bounded at 2 s; any failure leaves the row hidden, never a fake switch. */
static int feature_interval_lcd_probe(const char *helper) {
    if(!helper||access(helper,X_OK))return 0;
    int pipefd[2];if(pipe(pipefd))return 0;
    pid_t parent=getpid(),pid=fork();
    if(pid<0){close(pipefd[0]);close(pipefd[1]);return 0;}
    if(!pid){
        if(prctl(PR_SET_PDEATHSIG,SIGKILL)||getppid()!=parent)_exit(126);
        close(pipefd[0]);
        if(dup2(pipefd[1],STDOUT_FILENO)<0)_exit(126);
        int devnull=open("/dev/null",O_WRONLY);
        if(devnull>=0){dup2(devnull,STDERR_FILENO);if(devnull>2)close(devnull);}
        close(pipefd[1]);mfw_child_close_fds();
        execl(helper,helper,"lcd","probe",(char *)0);
        _exit(127);
    }
    close(pipefd[1]);
    fcntl(pipefd[0],F_SETFL,O_NONBLOCK);
    char text[128];unsigned used=0;int status=0,exited=0;
    long long deadline=now_ms()+2000;
    while(!exited&&now_ms()<deadline){
        ssize_t n=read(pipefd[0],text+used,sizeof text-1-used);
        if(n>0)used+=(unsigned)n;
        pid_t done=waitpid(pid,&status,WNOHANG);
        if(done==pid)exited=1;
        else if(done<0&&errno!=EINTR)break;
        else{struct timespec pause={0,20000000};nanosleep(&pause,NULL);}
    }
    if(!exited){kill(pid,SIGKILL);while(waitpid(pid,&status,0)<0&&errno==EINTR);}
    else{ssize_t n;while((n=read(pipefd[0],text+used,sizeof text-1-used))>0)used+=(unsigned)n;}
    close(pipefd[0]);text[used]=0;
    return exited&&WIFEXITED(status)&&WEXITSTATUS(status)==0&&strstr(text,"ok=1")!=NULL;
}
/* Short failure label for the daemon's published reason, or NULL when the
 * last run ended normally (done/stopped) or never started. */
static const char *feature_interval_failure(void) {
    int failed=!strcmp(feature_interval_phase,"failed");
    if(!failed&&strcmp(feature_interval_phase,"finished"))return NULL;
    if(!strcmp(feature_interval_reason,"low-battery"))return "电量不足";
    if(!strcmp(feature_interval_reason,"card-full"))return "存储已满";
    if(!strcmp(feature_interval_reason,"config-invalid"))return "设置无效";
    if(!strcmp(feature_interval_reason,"helper-unavailable"))return "拍摄程序不可用";
    if(!strcmp(feature_interval_reason,"viewfinder-timeout")||
       !strcmp(feature_interval_reason,"viewfinder-not-ready")||
       !strcmp(feature_interval_reason,"not-ready")||
       !strcmp(feature_interval_reason,"waiting-timeout"))return "取景未就绪";
    return failed?"启动失败":NULL;
}
/* Interval daemon snapshot (page 14 entry only): alive comes from the
 * pidfile identity the daemon keeps; counters, phase, reason and the
 * effective LCD state come from its published status.txt, read even
 * after the daemon exits so a failure stays visible. A missing status
 * leaves the row at 未运行, never a count. */
static void feature_interval_snapshot(const char *state_dir,const char *helper) {
    feature_interval_alive=0;feature_interval_ok=feature_interval_skipped=0;
    feature_keepawake_on=0;feature_interval_lcd_available=0;
    feature_interval_phase[0]=feature_interval_reason[0]=feature_interval_lcd_effective[0]=0;
    feature_interval_lcd_available=feature_interval_lcd_probe(helper);
    char path[NXUI_PATH],line[256];
    /* panel-ui lease validity mirrors interval_power.sh lease_valid:
     * same boot, owner fence, and expiry on expires_mono (/proc/uptime
     * centiseconds) when present, epoch expires only for legacy leases.
     * Malformed fields never claim the switch; local file reads only,
     * so sampling on page entry cannot block on a child process. */
    {
        struct stat64 lease_stat;
        const char *lease_path="/var/run/nx300m-interval/power-panel-ui.lease";
        FILE *lease=NULL;
        if(!__lxstat64(3,lease_path,&lease_stat)&&S_ISREG(lease_stat.st_mode))
            lease=fopen(lease_path,"r");
        if(lease){
            char lease_boot[256],lease_start[64],current_boot[256];
            unsigned long long lease_pid=0,expires=0,expires_mono=0;
            int have_pid=0,have_expires=0,have_mono=0,mono_bad=0,valid;
            lease_boot[0]=lease_start[0]=current_boot[0]=0;
            while(fgets(line,sizeof line,lease)){
                line[strcspn(line,"\r\n")]=0;
                char *eq=strchr(line,'=');
                if(!eq)continue;
                *eq=0;const char *value=eq+1;
                unsigned long long *num=NULL;int *have=NULL,*bad=NULL;
                if(!strcmp(line,"pid")){num=&lease_pid;have=&have_pid;}
                else if(!strcmp(line,"expires")){num=&expires;have=&have_expires;}
                else if(!strcmp(line,"expires_mono")){num=&expires_mono;have=&have_mono;bad=&mono_bad;}
                else if(!strcmp(line,"boot_id"))snprintf(lease_boot,sizeof lease_boot,"%s",value);
                else if(!strcmp(line,"start"))snprintf(lease_start,sizeof lease_start,"%s",value);
                if(!num)continue;
                unsigned long long parsed=0;int ok=*value!=0;
                if(bad)*bad=0;
                for(const char *p=value;ok&&*p;p++){
                    unsigned digit=(unsigned)(*p-'0');
                    if(digit>9||parsed>(~0ULL-digit)/10)ok=0;
                    else parsed=parsed*10+digit;
                }
                *num=ok?parsed:0;*have=ok;
                if(bad&&!ok&&*value&&strcmp(value,"-"))*bad=1;
            }
            fclose(lease);
            {
                FILE *boot=fopen("/proc/sys/kernel/random/boot_id","r");
                if(boot){
                    if(fgets(current_boot,sizeof current_boot,boot))
                        current_boot[strcspn(current_boot,"\r\n")]=0;
                    fclose(boot);
                }
                if(!current_boot[0])snprintf(current_boot,sizeof current_boot,"%s","unknown");
            }
            valid=have_pid&&have_expires&&!strcmp(lease_boot,current_boot);
            if(valid&&lease_pid){
                if(lease_pid>2147483647ULL||kill((pid_t)lease_pid,0))valid=0;
                else if(lease_start[0]&&strcmp(lease_start,"-")){
                    char proc_path[64],stat_line[512];
                    if(snprintf(proc_path,sizeof proc_path,"/proc/%llu/stat",lease_pid)<(int)sizeof proc_path){
                        FILE *proc=fopen(proc_path,"r");
                        if(proc){
                            if(fgets(stat_line,sizeof stat_line,proc)){
                                char *comm=NULL,*hit=stat_line;
                                while((hit=strstr(hit,") ")))comm=hit++;
                                if(comm){
                                    char *p=comm+2,*token=NULL;
                                    for(int i=0;i<20;i++){
                                        while(*p==' ')p++;
                                        if(!*p)break;
                                        token=p;
                                        if(i==19)break;
                                        p=strchr(p,' ');
                                        if(!p)break;
                                        p++;
                                    }
                                    if(token){
                                        char start_token[64];size_t len=0;
                                        while(token[len]&&token[len]!=' '&&token[len]!='\n'&&token[len]!='\r')len++;
                                        if(len>=sizeof start_token)valid=0;
                                        else{memcpy(start_token,token,len);start_token[len]=0;
                                             if(strcmp(start_token,lease_start))valid=0;}
                                    }
                                }
                            }
                            fclose(proc);
                        }
                    }
                }
            }
            if(valid){
                if(mono_bad)valid=0;
                else if(have_mono){
                    unsigned long long mono_cs=(unsigned long long)time(NULL)*100ULL;
                    FILE *uptime=fopen("/proc/uptime","r");
                    if(uptime){
                        char up[64];
                        if(fgets(up,sizeof up,uptime)){
                            const char *p=up;unsigned long long sec=0;int digits=0;
                            while(*p==' ')p++;
                            while(*p>='0'&&*p<='9'){
                                unsigned digit=(unsigned)(*p-'0');
                                if(sec>(~0ULL-digit)/10){digits=0;break;}
                                sec=sec*10+digit;digits++;p++;
                            }
                            if(digits){
                                unsigned frac=0;int frac_digits=0;
                                if(*p=='.'){
                                    p++;
                                    while(*p>='0'&&*p<='9'){
                                        if(frac_digits<2)frac=frac*10+(unsigned)(*p-'0');
                                        frac_digits++;p++;
                                    }
                                    while(frac_digits<2){frac*=10;frac_digits++;}
                                }
                                mono_cs=sec*100+frac;
                            }
                        }
                        fclose(uptime);
                    }
                    valid=expires_mono>mono_cs;
                }else valid=expires>(unsigned long long)time(NULL);
            }
            feature_keepawake_on=valid;
        }
    }
    if(!state_dir||!*state_dir)return;
    FILE *in=NULL;
    if(snprintf(path,sizeof path,"%s/interval/daemon.pid",state_dir)<(int)sizeof path){
        in=fopen(path,"r");
        if(in){
            long pid=0;
            while(fgets(line,sizeof line,in))if(!strncmp(line,"pid=",4))pid=strtol(line+4,NULL,10);
            fclose(in);in=NULL;
            if(pid>1&&kill((pid_t)pid,0)==0)feature_interval_alive=1;
        }
    }
    if(snprintf(path,sizeof path,"%s/interval/status.txt",state_dir)>=(int)sizeof path)return;
    in=fopen(path,"r");
    if(!in)return;
    while(fgets(line,sizeof line,in)){
        char *eq=strchr(line,'=');
        if(!eq)continue;
        *eq=0;char *value=eq+1;value[strcspn(value,"\r\n")]=0;
        if(!strcmp(line,"phase"))snprintf(feature_interval_phase,sizeof feature_interval_phase,"%s",value);
        else if(!strcmp(line,"reason"))snprintf(feature_interval_reason,sizeof feature_interval_reason,"%s",value);
        else if(!strcmp(line,"lcd_effective"))snprintf(feature_interval_lcd_effective,sizeof feature_interval_lcd_effective,"%s",value);
        else{
            long long parsed=0;
            if(!feature_body_number(value,&parsed))continue;
            if(!strcmp(line,"ok"))feature_interval_ok=(int)parsed;
            else if(!strcmp(line,"skipped"))feature_interval_skipped=(int)parsed;
        }
    }
    fclose(in);
}
/* Mirror view-assist.sh running_pid: the pidfile pid whose live exe is
 * exactly <service>/bin/view_assist.arm. The service/state roots here are
 * the same mfw_control_root pair the panel hands the sync script, so a
 * recycled pid or an unrelated process never counts as the daemon. */
static int feature_view_daemon_alive(const char *state_dir,const char *service) {
    if(!state_dir||!*state_dir||!service||!*service)return 0;
    char path[NXUI_PATH],want[NXUI_PATH],exe[256];
    struct stat64 path_stat;
    if(snprintf(path,sizeof path,"%s/view-assist.pid",state_dir)>=(int)sizeof path||
       snprintf(want,sizeof want,"%s/bin/view_assist.arm",service)>=(int)sizeof want||
       __lxstat64(3,path,&path_stat)||!S_ISREG(path_stat.st_mode))return 0;
    FILE *in=fopen(path,"r");if(!in)return 0;
    long pid=0;char extra;
    int fields=fscanf(in,"%ld %c",&pid,&extra);fclose(in);
    if(fields!=1||pid<2||kill((pid_t)pid,0))return 0;
    char proc_exe[64];
    if(snprintf(proc_exe,sizeof proc_exe,"/proc/%ld/exe",pid)>=(int)sizeof proc_exe)return 0;
    ssize_t bytes=readlink(proc_exe,exe,sizeof exe-1);if(bytes<0)return 0;
    exe[bytes]=0;
    return !strcmp(exe,want);
}
static void feature_view_status_snapshot(const char *state_dir,const char *service) {
    feature_view_alive=feature_view_daemon_alive(state_dir,service);
    feature_view_fresh=0;feature_view_overlay_shown=0;feature_view_dynamic=-1;
    feature_view_clip95_x10=feature_view_clip99_x10=0;
    feature_view_clip95_known=feature_view_clip99_known=0;
    feature_view_center_ire=-1;
    FILE *in=fopen("/var/run/nx300m-view-assist-status","r");
    if(!in)return;
    /* Parsed locally first: nothing from this file is trusted for display
     * until the pid identity and the heartbeat age check out below. */
    long long heartbeat=0,clip95=0,clip99=0,center=-1;
    int have_heartbeat=0,clip95_known=0,clip99_known=0,center_known=0;
    int overlay_shown=0,stock_idle=0,dynamic=-1,source_known=0;
    char line[128];
    while(fgets(line,sizeof line,in)){
        char *eq=strchr(line,'=');
        if(!eq)continue;
        *eq=0;char *value=eq+1;value[strcspn(value,"\r\n")]=0;
        long long parsed=0;int known=feature_body_number(value,&parsed);
        if(!strcmp(line,"heartbeat_ms")&&known){have_heartbeat=1;heartbeat=parsed;}
        else if(!strcmp(line,"overlay"))overlay_shown=!strcmp(value,"shown");
        else if(!strcmp(line,"stock"))stock_idle=!strcmp(value,"idle");
        else if(!strcmp(line,"dynamic"))
            dynamic=!strcmp(value,"on")?1:!strcmp(value,"unavailable")?2:
                    !strcmp(value,"off")?0:-1;
        else if(!strcmp(line,"source"))
            source_known=!strcmp(value,"lcd")||!strcmp(value,"menu");
        else if(known&&parsed>=0&&parsed<=1000&&!strcmp(line,"clip95_x10"))
            {clip95_known=1;clip95=parsed;}
        else if(known&&parsed>=0&&parsed<=1000&&!strcmp(line,"clip99_x10"))
            {clip99_known=1;clip99=parsed;}
        else if(known&&parsed>=0&&parsed<=100&&!strcmp(line,"center_ire"))
            {center_known=1;center=parsed;}
    }
    fclose(in);
    if(!feature_view_alive||!have_heartbeat)return;
    long long age=now_ms()-heartbeat;
    feature_view_fresh=age>=0&&age<=3000;
    if(!feature_view_fresh)return;
    /* The daemon only shows the overlay on an idle stock context, so a
     * shown flag beside a non-idle stock state is contradictory and the
     * overlay counts as hidden. A dynamic=on claim without a real frame
     * source is likewise no frame at all. */
    feature_view_overlay_shown=overlay_shown&&stock_idle;
    feature_view_dynamic=dynamic==1&&!source_known?2:dynamic;
    if(feature_view_dynamic!=1)return;
    if(clip95_known){feature_view_clip95_known=1;feature_view_clip95_x10=(unsigned)clip95;}
    if(clip99_known){feature_view_clip99_known=1;feature_view_clip99_x10=(unsigned)clip99;}
    if(center_known)feature_view_center_ire=(int)center;
}
/* Refresh-row value: pid identity separates running from not running;
 * among the running, a fresh heartbeat's overlay/dynamic separates
 * temporarily hidden (menu/playback/recording yield), static-only and
 * dynamic-without-frame. A stale heartbeat is named as such instead of
 * reusing its numbers. */
static const char *feature_view_status_text(void) {
    if(!feature_view_alive)return "叠层未运行";
    if(!feature_view_fresh)return "状态已过期";
    if(!feature_view_overlay_shown)return "已暂隐";
    if(feature_view_dynamic==1)return "点按更新";
    if(feature_view_dynamic==2)return "动态无帧";
    if(feature_view_dynamic==0)return "静态叠层";
    return "叠层运行中";
}
static void feature_wireless_credentials_snapshot(void) {
    feature_hotspot_password[0]=0;
    if(mfw_preview==7&&!strcmp(feature_hotspot_state,"on")&&
       feature_hotspot_live_security_known&&!feature_hotspot_live_open){
        FILE *conf=fopen("/var/run/nx300m-hotspot/runtime/hostapd.conf","r");
        if(conf){
            char line[256],pass[sizeof feature_hotspot_password]={0};
            int match=0;
            while(fgets(line,sizeof line,conf)){
                line[strcspn(line,"\r\n")]=0;
                if(!strncmp(line,"ssid=",5))match=!strcmp(line+5,feature_hotspot_ssid);
                if(!strncmp(line,"wpa_passphrase=",15)){
                    size_t len=strlen(line+15);
                    if(len>=8&&len<sizeof pass)memcpy(pass,line+15,len+1);
                }
            }
            if(match&&!ferror(conf))memcpy(feature_hotspot_password,pass,sizeof pass);
            fclose(conf);
        }
    }
    feature_remote_address[0]=0;
    /* The pairing address is the hotspot address with the remote port; it is
     * only meaningful while the hotspot is up. */
    if(*feature_hotspot_address)
        snprintf(feature_remote_address,sizeof feature_remote_address,"http://%s:8781",
                 feature_hotspot_address);
    feature_wifi_key_bind=feature_saved_value("wifi-key-bind",0);
    if(feature_wifi_key_bind<0||feature_wifi_key_bind>2)feature_wifi_key_bind=0;
}
static int feature_hotspot_config_security(int *open) {
    char line[256];int have_ssid=0,have_auth=0,have_wpa=0;
    FILE *in=fopen("/var/run/nx300m-hotspot/runtime/hostapd.conf","r");
    if(!in)return 0;
    while(fgets(line,sizeof line,in)) {
        line[strcspn(line,"\r\n")]=0;
        if(!strncmp(line,"ssid=",5)&&line[5])have_ssid=1;
        else if(!strcmp(line,"auth_algs=1"))have_auth=1;
        else if(!strncmp(line,"wpa=",4)) {
            if(strcmp(line,"wpa=2")){fclose(in);return 0;}
            have_wpa=1;
        }
    }
    fclose(in);
    if(!have_ssid||!have_auth)return 0;
    *open=!have_wpa;
    return 1;
}
static void feature_wireless_snapshot(void) {
    char line[256];FILE *in;
    feature_hotspot_state[0]=feature_hotspot_ssid[0]=feature_hotspot_address[0]=0;
    feature_telnet_state[0]=feature_telnet_address[0]=0;
    in=fopen("/var/run/nx300m-hotspot/state","r");
    if(in){if(fgets(line,sizeof line,in)){line[strcspn(line,"\r\n")]=0;snprintf(feature_hotspot_state,sizeof feature_hotspot_state,"%.*s",31,line);}fclose(in);}
    in=fopen("/var/run/nx300m-hotspot/ssid","r");
    if(in){if(fgets(line,sizeof line,in)){line[strcspn(line,"\r\n")]=0;snprintf(feature_hotspot_ssid,sizeof feature_hotspot_ssid,"%.*s",39,line);}fclose(in);}
    feature_hotspot_open=feature_saved_value("hotspot-open",0)==1;
    feature_hotspot_live_open=0;feature_hotspot_live_security_known=0;
    in=fopen("/var/run/nx300m-hotspot/security","r");
    if(in){
        if(fgets(line,sizeof line,in)){
            line[strcspn(line,"\r\n")]=0;
            if(!strcmp(line,"open")){feature_hotspot_live_open=1;feature_hotspot_live_security_known=1;}
            else if(!strcmp(line,"wpa2")){feature_hotspot_live_open=0;feature_hotspot_live_security_known=1;}
        }
        fclose(in);
    }
    if(!feature_hotspot_live_security_known&&*feature_hotspot_state&&
       !strcmp(feature_hotspot_state,"on"))
        feature_hotspot_live_security_known=feature_hotspot_config_security(&feature_hotspot_live_open);
    if(*feature_hotspot_state&&!strcmp(feature_hotspot_state,"on")){
        in=fopen("/var/run/nx300m-hotspot/address","r");
        if(in){if(fgets(line,sizeof line,in)){line[strcspn(line,"\r\n")]=0;snprintf(feature_hotspot_address,sizeof feature_hotspot_address,"%.*s",31,line);}fclose(in);}
    }
    in=fopen("/var/run/nx300m-telnet/state","r");
    if(in){if(fgets(line,sizeof line,in)){line[strcspn(line,"\r\n")]=0;snprintf(feature_telnet_state,sizeof feature_telnet_state,"%.*s",31,line);}fclose(in);}
    in=fopen("/var/run/nx300m-telnet/listen","r");
    if(in){if(fgets(line,sizeof line,in)){line[strcspn(line,"\r\n")]=0;snprintf(feature_telnet_address,sizeof feature_telnet_address,"%.*s",63,line);}fclose(in);}
}
/* Persisted hotspot band and the band the running AP actually brought up.
 * 0/1/2 = 2.4 GHz, 5 GHz, 5 GHz HT40. A 2g-fallback marker means the 5 GHz
 * attempt failed and hotspot.sh retried on 2.4 GHz, so the page reports the
 * real band instead of the requested one. */
static int feature_hotspot_band(void) {
    char path[NXUI_PATH],line[16]={0};
    snprintf(path,sizeof path,"%s/.state/hotspot-band",nx_ui_data_root());
    FILE *in=fopen(path,"r");
    if(!in)return 0;
    if(fgets(line,sizeof line,in)){line[strcspn(line,"\r\n")]=0;}
    fclose(in);
    if(!strcmp(line,"5g"))return 1;
    if(!strcmp(line,"5g_ht40"))return 2;
    return 0;
}
static int feature_hotspot_fallback(void) {
    char line[24]={0};
    FILE *in=fopen("/var/run/nx300m-hotspot/band-active","r");
    if(!in)return 0;
    if(fgets(line,sizeof line,in)){line[strcspn(line,"\r\n")]=0;}
    fclose(in);
    return !strcmp(line,"2g-fallback");
}
/* Live AP band: -1 when no hotspot is running, else 0/1/2. */
static int feature_hotspot_active_band(void) {
    char line[24]={0};
    FILE *in=fopen("/var/run/nx300m-hotspot/band-active","r");
    if(!in)return -1;
    if(fgets(line,sizeof line,in)){line[strcspn(line,"\r\n")]=0;}
    fclose(in);
    if(!strcmp(line,"2g"))return 0;
    if(!strcmp(line,"5g"))return 1;
    if(!strcmp(line,"5g_ht40"))return 2;
    return -1;
}
static void feature_read_lut_fps(const char *path) {
    struct stat64 path_stat,fd_stat;
    char bytes[4];size_t used=0;int fd,bad=0;
    feature_saved_fps=30;
    if(__lxstat64(3,path,&path_stat)||!S_ISREG(path_stat.st_mode))return;
    fd=open(path,O_RDONLY|O_NOFOLLOW|O_CLOEXEC|O_NONBLOCK);
    if(fd<0)return;
    if(__fxstat64(3,fd,&fd_stat)||!S_ISREG(fd_stat.st_mode))bad=1;
    while(!bad&&used<sizeof bytes){
        ssize_t n=read(fd,bytes+used,sizeof bytes-used);
        if(n<0&&errno==EINTR)continue;
        if(n<0){bad=1;break;}
        if(!n)break;
        used+=(size_t)n;
    }
    close(fd);
    if(!bad&&used==3&&bytes[2]=='\n'){
        if(bytes[0]=='4'&&bytes[1]=='5')feature_saved_fps=45;
        else if(bytes[0]=='6'&&bytes[1]=='0')feature_saved_fps=60;
    }
}
static int feature_saved_value(const char *name,int fallback) {
    char path[NXUI_PATH],extra;int value;
    snprintf(path,sizeof path,"%s/.state/%s",nx_ui_data_root(),name);
    FILE *in=fopen(path,"r");if(!in)return fallback;
    int fields=fscanf(in,"%d %c",&value,&extra);fclose(in);
    return fields==1?value:fallback;
}
/* The menu candidate is opt-in on the SD source. The default package has no
 * marker, so its settings page keeps the existing DISABLED rescue row. */
static int feature_nxmod_candidate(void) {
    const char *env=getenv("NXMOD_MENU_CANDIDATE");
    if(env&&!strcmp(env,"1"))return 1;
    char path[NXUI_PATH];struct stat64 st;
    if(snprintf(path,sizeof path,"%s/MENU_CANDIDATE",nx_ui_data_root())>=(int)sizeof path)return 0;
    return !__lxstat64(3,path,&st)&&S_ISREG(st.st_mode);
}
/* ---- NX_SHORTCUT_PREFS_BEGIN (the host test extracts this block) ----
 * Custom key tap/hold/double bindings for the single-token files the
 * dispatch daemon re-reads on every gesture:
 *   NX_SHORTCUT_SHORT_STATE   default NX_SHORTCUT_LUT   40-1199 ms tap, preview
 *   NX_SHORTCUT_LONG_STATE    default NX_SHORTCUT_MENU  1200-10000 ms hold
 *   NX_SHORTCUT_DOUBLE_STATE  default NX_SHORTCUT_NONE  second tap, off by default
 *   NX_SHORTCUT_FN_LONG_STATE   default NX_SHORTCUT_NONE  Fn hold outside single
 *                              playback (in stock single playback the Fn hold
 *                              is fixed to SRW develop and never reads this)
 *   NX_SHORTCUT_MENU_LONG_STATE default NX_SHORTCUT_NONE  MENU hold (stock)
 * The two new state names come from remote/shortcut_actions.h like the
 * originals; this page does not edit that shared header.
 * Everything about the values comes from remote/shortcut_actions.h, the header
 * the daemon itself compiles: the accepted tokens, the strict reader, the
 * per-file defaults and the canonical name written back. This page only adds
 * the display order and the Chinese labels, so a row cannot disagree with the
 * daemon about what a file means (a value with an embedded NUL, an unknown
 * token or a non-regular file all read as the daemon's fallback here too).
 * `settings` is the daemon's alias of `menu`, so it maps onto the single
 * 系统设置 row; `mode` has no row because the card-only entry has no firmware
 * bridge to perform it, and as a double tap it would only add the 500 ms
 * single-tap delay. */
static const int feature_shortcut_order[]={
    NX_SHORTCUT_MENU,NX_SHORTCUT_LUT,NX_SHORTCUT_CONNECTION,NX_SHORTCUT_CYCLE,
    NX_SHORTCUT_LUT_OFF,NX_SHORTCUT_PREVIEW,NX_SHORTCUT_NONE};
static const char *const feature_shortcut_labels[]={
    "系统设置","LUT","手机连接","下一款收藏","关闭 LUT","开关实时预览","原厂功能"};
#define NX_FEATURE_SHORTCUT_COUNT ((int)(sizeof feature_shortcut_order/sizeof feature_shortcut_order[0]))
static int feature_shortcut_short,feature_shortcut_long,feature_shortcut_double;
static int feature_shortcut_fn_long,feature_shortcut_menu_long;
#define NX_FEATURE_FN_LONG_STATE NX_SHORTCUT_FN_LONG_STATE
#define NX_FEATURE_MENU_LONG_STATE NX_SHORTCUT_MENU_LONG_STATE
/* Row of a stored value; -1 for a value this page does not offer (mode). */
static int feature_shortcut_row(int action) {
    if(action==NX_SHORTCUT_SETTINGS)action=NX_SHORTCUT_MENU;
    for(int i=0;i<NX_FEATURE_SHORTCUT_COUNT;i++)
        if(feature_shortcut_order[i]==action)return i;
    return -1;
}
/* Row value: the label of the action the daemon will actually run. */
static const char *feature_shortcut_label(int action) {
    int row=feature_shortcut_row(action);
    if(row>=0)return feature_shortcut_labels[row];
    if(action==NX_SHORTCUT_MODE)return "模式切换 · 未加载";
    return shortcut_action_name(action);
}
static void feature_shortcut_snapshot(void) {
    const char *data=nx_ui_data_root();
    feature_shortcut_short=shortcut_action_read(data,NX_SHORTCUT_SHORT_STATE,NX_SHORTCUT_LUT);
    feature_shortcut_long=shortcut_action_read(data,NX_SHORTCUT_LONG_STATE,NX_SHORTCUT_MENU);
    feature_shortcut_double=shortcut_action_read(data,NX_SHORTCUT_DOUBLE_STATE,NX_SHORTCUT_NONE);
    feature_shortcut_fn_long=shortcut_action_read(data,NX_FEATURE_FN_LONG_STATE,NX_SHORTCUT_NONE);
    feature_shortcut_menu_long=shortcut_action_read(data,NX_FEATURE_MENU_LONG_STATE,NX_SHORTCUT_NONE);
}
/* Writes the token the daemon publishes for that row, one token plus newline,
 * through the same atomic SD preference writer the other rows use
 * (nx_ui_data_root() resolves ${NX300M_MOD_SOURCE_ROOT:-$NX300M_MOD_ROOT}/.state,
 * never the fn-panel subdirectory and never the RAM stage). */
static int feature_shortcut_save(const char *name,int row) {
    char text[16];
    if(row<0||row>=NX_FEATURE_SHORTCUT_COUNT)return 0;
    snprintf(text,sizeof text,"%s\n",shortcut_action_name(feature_shortcut_order[row]));
    return nx_ui_pref_write(name,text);
}
/* ---- NX_SHORTCUT_PREFS_END ---- */
static int feature_ready(const char *prefix,const char *module) {
    char path[NXUI_PATH],exe[256],line[512],extra;int pid=0;
    snprintf(path,sizeof path,"/var/run/%s-ready",prefix);FILE *in=fopen(path,"r");if(!in)return 0;
    int n=fscanf(in,"%d %c",&pid,&extra);fclose(in);if(n!=1||pid<2||kill(pid,0))return 0;
    snprintf(path,sizeof path,"/proc/%d/exe",pid);ssize_t bytes=readlink(path,exe,sizeof exe-1);
    if(bytes<0)return 0;
    exe[bytes]=0;
    if(strcmp(exe,"/usr/bin/di-camera-app-nx300"))return 0;
    snprintf(path,sizeof path,"/proc/%d/maps",pid);in=fopen(path,"r");if(!in)return 0;
    int found=0;while(fgets(line,sizeof line,in))if(strstr(line,module)){found=pid;break;}fclose(in);return found;
}
/* One read-only RAM-helper status query; the 10-field line matches
 * the preload bridge response so both owners display identically. */
static int feature_shutter_safe_ram_query(const char *helper,int *choice,int *equiv) {
    int pipefd[2];if(pipe(pipefd))return 0;
    pid_t pid=fork();
    if(pid<0){close(pipefd[0]);close(pipefd[1]);return 0;}
    if(!pid){
        close(pipefd[0]);if(dup2(pipefd[1],STDOUT_FILENO)<0)_exit(69);
        close(pipefd[1]);execl(helper,helper,"status",(char *)0);_exit(69);
    }
    close(pipefd[1]);char text[128];unsigned used=0;ssize_t n;
    while(used<sizeof text-1){n=read(pipefd[0],text+used,sizeof text-1-used);if(n>0)used+=(unsigned)n;else if(n<0&&errno==EINTR)continue;else break;}
    close(pipefd[0]);text[used]=0;int status;pid_t got;
    do {got=waitpid(pid,&status,0);}while(got<0&&errno==EINTR);
    long v[10];char extra;
    if(got!=pid||!WIFEXITED(status)||WEXITSTATUS(status)||
       sscanf(text,"%ld %ld %ld %ld %ld %ld %ld %ld %ld %ld %c",
              &v[0],&v[1],&v[2],&v[3],&v[4],&v[5],&v[6],&v[7],&v[8],&v[9],&extra)!=10)return 0;
    if(v[1]!=0||v[2]<0||v[2]>5)return 0;
    *choice=(int)v[2];*equiv=(int)v[5];return 1;
}
/* One bounded read-only Auto ISO query through auto-iso-control.sh.
 * The control script owns both live bridges and prints their response;
 * field 9 (the instant IQ value) outranks field 4, which on an
 * uninstalled RAM blob is only the stock code that IQ implies. A
 * 15-field line decodes all sixteen stock codes plus the two extended
 * codes, but only when field 9 agrees with field 4 (a field-4 stock
 * code of 003b000f beside an extended IQ value stays legal, as before);
 * any disagreement names nothing. Other column counts keep the original
 * four-code contract, and anything else (the 3-field installer print,
 * an 18-column line) is rejected, never swallowed. */
static int feature_auto_iso_query(const char *control,const char *service,int *ceiling) {
    if(!control||access(control,R_OK)||!ceiling)return 0;
    int pipefd[2];if(pipe(pipefd))return 0;
    pid_t parent=getpid(),pid=fork();
    if(pid<0){close(pipefd[0]);close(pipefd[1]);return 0;}
    if(!pid){
        if(prctl(PR_SET_PDEATHSIG,SIGKILL)||getppid()!=parent)_exit(126);
        close(pipefd[0]);
        if(dup2(pipefd[1],STDOUT_FILENO)<0)_exit(126);
        int devnull=open("/dev/null",O_WRONLY);
        if(devnull>=0){dup2(devnull,STDERR_FILENO);if(devnull>2)close(devnull);}
        close(pipefd[1]);mfw_child_close_fds();
        if(service&&*service&&setenv("NX300M_MOD_ROOT",service,1))_exit(126);
        execl("/bin/sh","sh",control,"read",(char *)0);
        _exit(127);
    }
    close(pipefd[1]);
    fcntl(pipefd[0],F_SETFL,O_NONBLOCK);
    char text[256];unsigned used=0;int status=0,exited=0;
    long long deadline=now_ms()+2000;
    while(!exited&&now_ms()<deadline){
        ssize_t n=read(pipefd[0],text+used,sizeof text-1-used);
        if(n>0)used+=(unsigned)n;
        pid_t done=waitpid(pid,&status,WNOHANG);
        if(done==pid)exited=1;
        else if(done<0&&errno!=EINTR)break;
        else{struct timespec pause={0,20000000};nanosleep(&pause,NULL);}
    }
    if(!exited){kill(pid,SIGKILL);while(waitpid(pid,&status,0)<0&&errno==EINTR);}
    else{ssize_t n;while((n=read(pipefd[0],text+used,sizeof text-1-used))>0)used+=(unsigned)n;}
    close(pipefd[0]);text[used]=0;
    if(!exited||!WIFEXITED(status)||WEXITSTATUS(status))return 0;
    char *tokens[15];int count=0;char *p=text;
    while(*p&&count<15){
        while(*p==' '||*p=='\t'||*p=='\r'||*p=='\n')p++;
        if(!*p)break;
        tokens[count++]=p;
        while(*p&&*p!=' '&&*p!='\t'&&*p!='\r'&&*p!='\n')p++;
        if(*p)*p++=0;
    }
    while(*p==' '||*p=='\t'||*p=='\r'||*p=='\n')p++;
    if(*p)return 0; /* a 16th column is not a response this page can trust */
    if(count!=6&&count!=12&&count!=14&&count!=15)return 0;
    if(strcmp(tokens[1],"0"))return 0;
    char *end=NULL;long raw=strtol(tokens[3],&end,16);
    if(end==tokens[3]||*end)return 0;
    static const int steps[]={3200,6400,12800,25600};
    static const long codes[]={0x003b000eL,0x003b000fL,0x003b0010L,0x003b0011L};
    if(count==15){
        long iq=strtol(tokens[8],&end,10);
        if(end==tokens[8]||*end)return 0;
        /* Codes 003b0000..000f name the sixteen stock ceilings in
         * auto_iso_stock_max order; 003b0010/11 name the extended
         * ceilings. Field 4 must agree with field 9, except the legacy
         * extended trajectory where 003b000f is reported while IQ still
         * holds 12800/25600; anything else contradicts the read-back.
         * A low stock ceiling is a real live value here -- the popup
         * and save paths below still offer only the four steps. */
        static const int stock_steps[]={125,160,200,250,320,400,500,640,
                                        800,1000,1250,1600,2000,2500,3200,6400};
        if(raw>=0x003b0000L&&raw<=0x003b000fL){
            int idx=(int)(raw-0x003b0000L);
            if(iq==stock_steps[idx]){*ceiling=stock_steps[idx];return 1;}
            if(raw==0x003b000fL&&(iq==12800||iq==25600)){*ceiling=(int)iq;return 1;}
            return 0;
        }
        if(raw==0x003b0010L&&iq==12800){*ceiling=12800;return 1;}
        if(raw==0x003b0011L&&iq==25600){*ceiling=25600;return 1;}
        return 0;
    }
    for(int i=0;i<4;i++)if(raw==codes[i]){*ceiling=steps[i];return 1;}
    return 0;
}
static void feature_back_focus_start(void) {
    char runtime[NXUI_PATH],state_dir[NXUI_PATH],launcher[NXUI_PATH];
    const char *service=mfw_control_root(runtime,state_dir);
    if(!service||snprintf(launcher,sizeof launcher,"%s/mfw-panel-actions.sh",service)>=(int)sizeof launcher||
       access(launcher,R_OK))return;
    int pipefd[2];if(pipe(pipefd))return;
    if(fcntl(pipefd[0],F_SETFL,O_NONBLOCK)<0){close(pipefd[0]);close(pipefd[1]);return;}
    pid_t parent=getpid(),pid=fork();
    if(pid<0){close(pipefd[0]);close(pipefd[1]);return;}
    if(!pid){
        if(prctl(PR_SET_PDEATHSIG,SIGKILL)||getppid()!=parent)_exit(126);
        setpgid(0,0);
        setpriority(PRIO_PROCESS,0,10);
        close(pipefd[0]);
        if(dup2(pipefd[1],STDOUT_FILENO)<0)_exit(126);
        int devnull=open("/dev/null",O_WRONLY);
        if(devnull>=0){dup2(devnull,STDERR_FILENO);if(devnull>2)close(devnull);}
        close(pipefd[1]);mfw_child_close_fds();
        if(service&&*service&&setenv("NX300M_MOD_ROOT",service,1))_exit(126);
        if(service&&*service&&setenv("NX_FN_SERVICE_ROOT",service,1))_exit(126);
        if(*state_dir&&setenv("NX_STATE_DIR",state_dir,1))_exit(126);
        execl("/bin/sh","sh",launcher,"back-focus-status",(char *)0);
        _exit(127);
    }
    setpgid(pid,pid);
    close(pipefd[1]);
    feature_back_focus_pid=pid;
    feature_back_focus_fd=pipefd[0];
    feature_back_focus_deadline=now_ms()+2000;
}
static void feature_back_focus_tick(long long now) {
    int active=mfw_services&&mfw_preview==5&&!queue.close_requested;
    if(feature_back_focus_pid){
        int status;
        pid_t done=waitpid(feature_back_focus_pid,&status,WNOHANG);
        if(done==0){
            if(now>=feature_back_focus_deadline||!active||feature_back_focus_requested)
                kill(-feature_back_focus_pid,SIGKILL);
            return;
        }
        if(done<0&&errno==EINTR)return;
        char text[128];
        ssize_t got=read(feature_back_focus_fd,text,sizeof text-1);
        close(feature_back_focus_fd);
        feature_back_focus_fd=-1;feature_back_focus_pid=0;
        if(!active||feature_back_focus_requested||done<0||!WIFEXITED(status)||WEXITSTATUS(status)||got<=0)return;
        text[got]=0;
        /* The loader and the published marker must agree. */
        const char *enabled=strstr(text,"enabled="),*published=strstr(text,"published=");
        if(!enabled||!published||!strstr(text,"phase=")||!strstr(text,"installed="))return;
        char e=enabled[8],p=published[10];
        if(e!=p||(e!='0'&&e!='1'))return;
        feature_back_focus_state=e=='1';
        for(int i=0;i<item_count;i++){
            if(strcmp(items[i].command,"back-focus-menu"))continue;
            snprintf(feature_values[i],sizeof feature_values[i],"%s",e=='1'?"开":"关");
            dirty=1;
            break;
        }
    }else if(active&&!child&&feature_back_focus_requested){
        feature_back_focus_requested=0;
        feature_back_focus_start();
    }
}
static void feature_snapshot(void) {
    char path[NXUI_PATH],line[256];
    if(!mfw_services||mfw_preview!=7)feature_hotspot_password[0]=0;
    feature_saved_mode_lock=feature_saved_value("fw-mode-lock",0);
    if(feature_saved_mode_lock!=0&&feature_saved_mode_lock!=1)feature_saved_mode_lock=0;
    /* -1 = no usable saved preference (missing or invalid); the settings
     * row must never show that state as 已设为原厂. */
    feature_saved_animation=feature_saved_value("fw-animation",-1);
    if(feature_saved_animation<0||feature_saved_animation>2)feature_saved_animation=-1;
    feature_saved_iso_lock=feature_saved_value("fw-auto-iso-lock",0);
    if(feature_saved_iso_lock!=0&&feature_saved_iso_lock!=6400)feature_saved_iso_lock=0;
    feature_saved_shutter_safe=feature_saved_value("fw-shutter-safe",0);
    if(feature_saved_shutter_safe<0||feature_saved_shutter_safe>5)feature_saved_shutter_safe=0;
    feature_shortcut_snapshot();
    feature_fw_loaded=feature_ready("nx300m-firmware-mod","/camera_firmware_mod.so");
    feature_iso_loaded=feature_ready("nx300m-exposure","/exposure_controls.so");
    feature_shutter_safe_loaded=feature_ready("nx300m-shutter-safe","/shutter_safe.so");
    feature_shutter_safe_choice=-1;feature_shutter_safe_equiv=0;
    if(feature_shutter_safe_loaded){
        /* Last acknowledged bridge response (10 fields). Only a complete,
         * successful response names the live selection; anything else
         * leaves the saved preference as the displayed value. */
        FILE *safe_in=fopen("/var/run/nx300m-shutter-safe-response","r");
        if(safe_in){long values[10];int i=0;while(i<10&&fscanf(safe_in,"%ld",&values[i])==1)i++;fclose(safe_in);
            if(i==10&&values[1]==0&&values[2]>=0&&values[2]<=5){
                feature_shutter_safe_choice=(int)values[2];
                feature_shutter_safe_equiv=(int)values[5];
            }}
    }
    feature_mode_locked=feature_animation_mode=feature_iso_lock=feature_current_mode=-1;
    FILE *in=fopen("/var/run/nx300m-firmware-mod-response","r");
    if(in){long values[26];int i=0;while(i<26&&fscanf(in,"%ld",&values[i])==1)i++;fclose(in);
        if(i==26&&values[1]==0&&values[2]==feature_fw_loaded){
            /* Response layout per FIRMWARE_ENTRY_CONTROLS.md: values[3]=current
             * mode, [13]=dial lock, [14]=animation, [16]=ISO lock. -1 elsewhere
             * means the bridge never answered, never a fabricated default. */
            feature_mode_locked=(int)values[13];
            feature_animation_mode=(int)values[14];
            feature_iso_lock=(int)values[16];
            feature_current_mode=(int)values[3];
        }}
    char runtime[NXUI_PATH],state_dir[NXUI_PATH];
    const char *service=mfw_control_root(runtime,state_dir);
    feature_x11_mode_ready=service&&snprintf(path,sizeof path,"%s/bin/mode_dial_x11.arm",service)<(int)sizeof path&&access(path,X_OK)==0;
    if(feature_x11_mode_ready){
        int locked=nx_mode_dial_status(display);
        feature_x11_mode_ready=locked>=0;
        if(locked>=0)feature_mode_locked=locked;
    }
    feature_animation_ram_ready=service&&
        snprintf(path,sizeof path,"%s/bin/settings_animation.arm",service)<(int)sizeof path&&access(path,X_OK)==0;
    if(feature_animation_ram_ready){
        int mode=nx_animation_query(path);
        feature_animation_ram_ready=mode>=0;
        if(mode>=0)feature_animation_mode=mode;
    }
    feature_shutter_safe_ram_ready=0;
    if(service&&snprintf(path,sizeof path,"%s/bin/shutter_safe_ram.arm",service)<(int)sizeof path&&access(path,X_OK)==0){
        feature_shutter_safe_ram_ready=1;
        /* Live RAM choice only on the pages that display it; the query
         * is one bounded fork/exec, never a poll. */
        if(!feature_shutter_safe_loaded&&feature_shutter_safe_choice<0&&
           (mfw_preview==4||mfw_preview==5)){
            int ram_choice=-1,ram_equiv=0;
            if(feature_shutter_safe_ram_query(path,&ram_choice,&ram_equiv)){
                feature_shutter_safe_choice=ram_choice;
                feature_shutter_safe_equiv=ram_equiv;
            }
        }
    }
    feature_auto_iso_ram_ready=0;feature_auto_iso_live=-1;
    if(service&&
       snprintf(path,sizeof path,"%s/auto-iso-control.sh",service)<(int)sizeof path&&
       access(path,R_OK)==0&&
       snprintf(path,sizeof path,"%s/bin/auto_iso_ram.arm",service)<(int)sizeof path&&
       access(path,X_OK)==0)
        feature_auto_iso_ram_ready=1;
    /* Live ceiling read-back only on the exposure page that shows it:
     * one bounded control query, never a poll. The saved preference
     * stays a separate fact from this live value. */
    if(mfw_preview==4&&(feature_iso_loaded||feature_auto_iso_ram_ready)&&service&&
       snprintf(path,sizeof path,"%s/auto-iso-control.sh",service)<(int)sizeof path){
        int live=-1;
        if(feature_auto_iso_query(path,service,&live))feature_auto_iso_live=live;
    }
    feature_back_focus_state=2;feature_back_focus_available=0;feature_back_focus_requested=0;
    if(service&&snprintf(path,sizeof path,"%s/mfw-back-focus-control.sh",service)<(int)sizeof path&&
       access(path,R_OK)==0&&
       snprintf(path,sizeof path,"%s/bin/back_focus_ram.arm",service)<(int)sizeof path&&
       access(path,X_OK)==0){
        feature_back_focus_available=1;
        if(mfw_preview==5)feature_back_focus_requested=1;
    }
    fprintf(stderr,"FW_STATE loaded=%d current=%d locked=%d animation=%d iso=%d\n",
        feature_fw_loaded,feature_current_mode,feature_mode_locked,feature_animation_mode,feature_iso_lock);
    in=fopen("/var/run/nx300m-preview-backend","r");feature_preview_enabled=0;
    if(in){if(fgets(line,sizeof line,in))feature_preview_enabled=!strncmp(line,"smartfilter",11);fclose(in);}
    /* Persisted Auto ISO ceiling preference (exposure bridge domain). Zero
     * means no saved extension; the live ceiling is only shown by the action's
     * real read-back, never fabricated here. */
    feature_auto_iso_max=0;
    snprintf(path,sizeof path,"%s/.state/fw-auto-iso-max",nx_ui_data_root());
    in=fopen(path,"r");
    if(in){int ceiling=0;if(fscanf(in,"%d",&ceiling)==1&&
        (ceiling==3200||ceiling==6400||ceiling==12800||ceiling==25600))feature_auto_iso_max=ceiling;
        fclose(in);}
    feature_lens_count=0;feature_lens_selected=-1;feature_focal=0;
    /* Persisted LUT liveview fps cap. A missing file is the old-card default
     * (30); a present but unreadable/invalid value shows its own fallback
     * state instead of pretending it was selected. The same strict enum is
     * re-validated by the preview script and the loader. */
    snprintf(path,sizeof path,"%s/.state/lut-fps",nx_ui_data_root());
    feature_read_lut_fps(path);
    feature_saved_layout=nx_ui_pref_read_layout();
    feature_reference_sample=nx_ui_pref_read_switch("lut-reference-sample",1);
    feature_hud_theme=nx_ui_pref_read_hud_theme();
    feature_hud_motion=nx_ui_pref_read_switch("lut-hud-motion",1);
    feature_hud_auto_hide=nx_ui_pref_read_switch("lut-hud-auto-hide",1);
    feature_panel_preview=nx_ui_pref_read_switch("lut-panel-preview",0);
    feature_lut_keep_awake=nx_ui_pref_read_switch("lut-keep-awake",1);
    feature_view_mask=feature_saved_value("view-mask",0);
    if(feature_view_mask<0||feature_view_mask>2)feature_view_mask=0;
    feature_view_zebra=feature_saved_value("view-zebra",0);
    if(feature_view_zebra<0||feature_view_zebra>2)feature_view_zebra=0;
    feature_view_center=feature_saved_value("view-center",0)==1;
    feature_view_pip=feature_saved_value("view-pip",0)==1;
    feature_view_ghost=feature_saved_value("view-ghost",0)==1;
    if(mfw_preview==13){
        /* Same state resolution the sync script receives as its env:
         * RAM state dir when present, else <service>/.state. */
        const char *view_state=state_dir[0]?state_dir:service;
        char view_fallback[NXUI_PATH];
        if(service&&view_state==service&&
           snprintf(view_fallback,sizeof view_fallback,"%s/.state",service)<(int)sizeof view_fallback)
            view_state=view_fallback;
        feature_view_status_snapshot(view_state,service);
    }
    feature_rec_short=feature_rec_read("panel-key-rec-short");
    feature_rec_double=feature_rec_read("panel-key-rec-double");
    feature_rec_long=feature_rec_read("panel-key-rec-long");
    feature_highiso_nr=feature_saved_value("fw-highiso-nr",0);
    if(feature_highiso_nr<0||feature_highiso_nr>2)feature_highiso_nr=0;
    {int sec=feature_saved_value("interval-sec",10),count=feature_saved_value("interval-count",30);
     feature_interval_sec=10;feature_interval_count=30;
     feature_interval_lcd_saved=feature_saved_value("interval-lcd",0)==1;
     for(int i=0;i<4;i++){
        if(sec==feature_interval_secs[i])feature_interval_sec=sec;
        if(count==feature_interval_counts[i])feature_interval_count=count;
     }}
    if(mfw_preview==14){
        const char *state=state_dir[0]?state_dir:service;
        char fallback[NXUI_PATH],helper[NXUI_PATH];
        const char *helper_path=NULL;
        if(service&&state==service&&snprintf(fallback,sizeof fallback,"%s/.state",service)<(int)sizeof fallback)state=fallback;
        if(service&&snprintf(helper,sizeof helper,"%s/bin/interval_shutter.arm",service)<(int)sizeof helper)helper_path=helper;
        feature_interval_snapshot(state,helper_path);
    }
    feature_saved_preview=nx_ui_pref_read_switch("lut-preview",0);
    snprintf(path,sizeof path,"%s/lenses.txt",nx_ui_data_root());in=fopen(path,"r");
    if(in){while(feature_lens_count<64&&fgets(line,sizeof line,in)){
        struct nx_ui_lens *lens=&feature_lenses[feature_lens_count];
        if(sscanf(line,"%63[^|]|%127[^|]|%d|%d",lens->id,lens->label,&lens->min,&lens->max)==4&&
            lens->min>=1&&lens->max>=lens->min&&lens->max<=2000)feature_lens_count++;
    }fclose(in);}
    snprintf(path,sizeof path,"%s/.state/lens-choice",nx_ui_data_root());in=fopen(path,"r");
    if(in){char id[64];int focal;
        if(fscanf(in,"%63s %d",id,&focal)==2)for(int i=0;i<feature_lens_count;i++)if(!strcmp(id,feature_lenses[i].id)&&focal>=feature_lenses[i].min&&focal<=feature_lenses[i].max){feature_lens_selected=i;feature_focal=focal;break;}
        fclose(in);
    }
}
static const char *feature_mode_name(int mode) {
    switch(mode){case 1:return "SMART";case 2:return "P";case 3:return "A";case 4:return "S";
    case 5:return "M";case 6:return "BULB";case 7:return "iFn";case 8:return "SMARTPRO";
    case 30:return "Wi-Fi";default:return mode<0?"未读回":"未知";}
}
static void feature_add(const char *label,const char *action,const char *value,int enabled) {
    if(item_count>=NXUI_MAX_ITEMS)return;
    struct nx_item *item=&items[item_count];memset(item,0,sizeof *item);
    snprintf(item->label,sizeof item->label,"%s",label);snprintf(item->command,sizeof item->command,"%s",action);
    snprintf(feature_values[item_count],sizeof feature_values[0],"%s",value);feature_disabled[item_count]=!enabled;item_count++;
}
static int feature_action(const char *action);
/* ---------- right-side single-select popup ---------- */
static void feature_popup_close(void) {
    feature_popup_open=0;feature_popup_count=0;feature_popup_page=0;feature_popup_row=-1;
    feature_popup_selected=feature_popup_current=0;feature_popup_applying=0;dirty=1;
}
static int feature_popup_begin(int page,int row,int current) {
    feature_popup_open=1;feature_popup_page=page;feature_popup_row=row;
    feature_popup_count=0;feature_popup_current=current;feature_popup_selected=current;dirty=1;
    return 1;
}
static void feature_popup_add(const char *label,const char *action) {
    if(feature_popup_count>=NX_FEATURE_POPUP_MAX)return;
    snprintf(feature_popup_labels[feature_popup_count],sizeof feature_popup_labels[0],"%s",label);
    snprintf(feature_popup_actions[feature_popup_count],sizeof feature_popup_actions[0],"%s",action);
    feature_popup_count++;
}
/* The popup only opens for a row it actually owns options for. Returning 0
 * leaves the caller's old behaviour in place, so a page the popup does not
 * cover can never be blocked by a half-built menu. */
static int feature_popup_open_for(const char *action,int row) {
    feature_popup_close();
    if(!strcmp(action,"lut-fps-menu")){
        feature_popup_begin(mfw_preview,row,feature_saved_fps==45?1:feature_saved_fps==60?2:0);
        feature_popup_add("30 fps","lut-fps-30");
        feature_popup_add("45 fps","lut-fps-45");
        feature_popup_add("60 fps","lut-fps-60");
        return 1;
    }
    if(!strcmp(action,"lut-hud-layout")){
        feature_popup_begin(mfw_preview,row,feature_saved_layout);
        feature_popup_add("全屏","lut-hud-layout-0");
        feature_popup_add("悬浮","lut-hud-layout-1");
        feature_popup_add("全屏轮播","lut-hud-layout-2");
        return 1;
    }
    if(!strcmp(action,"lut-reference-sample")){
        feature_popup_begin(mfw_preview,row,feature_reference_sample);
        feature_popup_add("关","lut-reference-sample-0");
        feature_popup_add("开","lut-reference-sample-1");
        return 1;
    }
    if(!strcmp(action,"lut-hud-motion")){
        feature_popup_begin(mfw_preview,row,feature_hud_motion);
        feature_popup_add("关","lut-hud-motion-0");
        feature_popup_add("开","lut-hud-motion-1");
        return 1;
    }
    if(!strcmp(action,"lut-hud-auto-hide")){
        feature_popup_begin(mfw_preview,row,feature_hud_auto_hide);
        feature_popup_add("关","lut-hud-auto-hide-0");
        feature_popup_add("开","lut-hud-auto-hide-1");
        return 1;
    }
    if(!strcmp(action,"lut-panel-preview")){
        feature_popup_begin(mfw_preview,row,feature_panel_preview);
        feature_popup_add("关","lut-panel-preview-0");
        feature_popup_add("开","lut-panel-preview-1");
        return 1;
    }
    if(!strcmp(action,"lut-keep-awake")){
        feature_popup_begin(mfw_preview,row,feature_lut_keep_awake);
        feature_popup_add("关","lut-keep-awake-off");
        feature_popup_add("开","lut-keep-awake-on");
        return 1;
    }
    if(!strcmp(action,"lut-hud-theme")){
        feature_popup_begin(mfw_preview,row,feature_hud_theme);
        feature_popup_add(feature_hud_theme_names[NX_HUD_THEME_CLASSIC],"lut-hud-theme-0");
        feature_popup_add(feature_hud_theme_names[NX_HUD_THEME_CAROUSEL],"lut-hud-theme-1");
        feature_popup_add(feature_hud_theme_names[NX_HUD_THEME_SLIM],"lut-hud-theme-2");
        return 1;
    }
    if(!strcmp(action,"fw-mode-lock")){
        feature_popup_begin(mfw_preview,row,feature_mode_locked<0?feature_saved_mode_lock:feature_mode_locked==1);
        feature_popup_add("关","fw-mode-lock-off");
        feature_popup_add("开","fw-mode-lock-on");
        return 1;
    }
    if(!strcmp(action,"dial-boot")){
        feature_popup_begin(mfw_preview,row,feature_dial_boot);
        for(int i=0;i<3;i++){
            char command[16];snprintf(command,sizeof command,"dial-boot-%d",i);
            feature_popup_add(dial_boot_names[i],command);
        }
        return 1;
    }
    if(!strcmp(action,"fw-animation")){
        int mode=feature_animation_mode<0?feature_saved_animation:feature_animation_mode;
        feature_popup_begin(mfw_preview,row,mode<0?0:mode%3);
        feature_popup_add("原厂","fw-animation-0");
        feature_popup_add("瞬切","fw-animation-1");
        feature_popup_add("隐藏","fw-animation-2");
        return 1;
    }
    if(!strcmp(action,"fw-mode")){
        int current=feature_fw_loaded&&feature_current_mode>=2&&feature_current_mode<=5?feature_current_mode-2:-1;
        feature_popup_begin(mfw_preview,row,current<0?0:current);
        feature_popup_current=current;
        for(int i=0;i<4;i++){
            char label[16],command[16];
            snprintf(label,sizeof label,"%s 档",dial_mode_names[i]);
            snprintf(command,sizeof command,"fw-mode-%s",dial_mode_names[i]);
            feature_popup_add(label,command);
        }
        return 1;
    }
    if(!strcmp(action,"fw-auto-iso")){
        int limit=feature_iso_lock<0?feature_saved_iso_lock:feature_iso_lock;
        feature_popup_begin(mfw_preview,row,limit==6400);
        feature_popup_add("关","fw-auto-iso-0");
        feature_popup_add("开","fw-auto-iso-6400");
        return 1;
    }
    /* Only the base row name opens this popup; a confirmed
     * fw-auto-iso-max-25600-style value goes straight to the panel
     * action and must never reopen the choice that produced it. */
    if(!strcmp(action,"fw-auto-iso-max")){
        static const int steps[]={3200,6400,12800,25600};
        /* The tick marks the live read-back, never the saved preference:
         * with no live value nothing is ticked and the highlight starts
         * on the saved ceiling (or the first step), never a default. */
        int live=-1,saved=-1;
        for(int i=0;i<4;i++){
            if(feature_auto_iso_live==steps[i])live=i;
            if(feature_auto_iso_max==steps[i])saved=i;
        }
        feature_popup_begin(mfw_preview,row,live>=0?live:saved>=0?saved:0);
        feature_popup_current=live;
        for(int i=0;i<4;i++){
            char label[32],command[40];
            snprintf(label,sizeof label,"%d",steps[i]);
            snprintf(command,sizeof command,"fw-auto-iso-max-%d",steps[i]);
            feature_popup_add(label,command);
        }
        return 1;
    }
    if(!strcmp(action,"fw-shutter-safe")){
        int current=feature_shutter_safe_choice>=0?feature_shutter_safe_choice:feature_saved_shutter_safe;
        feature_popup_begin(mfw_preview,row,current);
        for(int i=0;i<6;i++){
            char command[32];snprintf(command,sizeof command,"fw-shutter-safe-%d",i);
            feature_popup_add(feature_shutter_safe_names[i],command);
        }
        return 1;
    }
    if(!strcmp(action,"lens-select")){
        int current=feature_lens_selected>=0&&feature_lens_selected<feature_lens_count?
            feature_lens_selected:feature_lens_count;
        feature_popup_begin(mfw_preview,row,current);
        for(int i=0;i<feature_lens_count&&i<NX_FEATURE_POPUP_MAX-1;i++){
            char command[32];snprintf(command,sizeof command,"lens-%d",i);
            feature_popup_add(feature_lenses[i].label,command);
        }
        feature_popup_add("不记录手动镜头","lens-clear");
        return feature_popup_count>0;
    }
    if(!strcmp(action,"lens-focal")){
        feature_popup_begin(mfw_preview,row,0);
        feature_popup_add("-10 mm","lens-focal-m10");
        feature_popup_add("-1 mm","lens-focal-m1");
        feature_popup_add("+1 mm","lens-focal-p1");
        feature_popup_add("+10 mm","lens-focal-p10");
        return 1;
    }
    if(!strcmp(action,"disable-autostart")||!strcmp(action,"enable-autostart")){
        char flag[NXUI_PATH];snprintf(flag,sizeof flag,"%s/DISABLED",nx_ui_data_root());
        feature_popup_begin(mfw_preview,row,access(flag,F_OK)?1:0);
        feature_popup_add("关","disable-autostart");
        feature_popup_add("开","enable-autostart");
        return 1;
    }
    if(!strcmp(action,"nxmod-autostart-on")||!strcmp(action,"nxmod-autostart-off")){
        feature_popup_begin(mfw_preview,row,!strcmp(action,"nxmod-autostart-on")?1:0);
        feature_popup_add("关","nxmod-autostart-off");
        feature_popup_add("开","nxmod-autostart-on");
        return 1;
    }
    if(!strcmp(action,"hotspot-autostart")){
        feature_popup_begin(mfw_preview,row,feature_saved_value("hotspot-autostart",0)?1:0);
        feature_popup_add("关","hotspot-autostart-0");
        feature_popup_add("开","hotspot-autostart-1");
        return 1;
    }
    if(!strcmp(action,"hotspot-band")){
        feature_popup_begin(mfw_preview,row,feature_hotspot_band());
        feature_popup_add("2.4 GHz","hotspot-band-2g");
        feature_popup_add("5 GHz（149 信道）","hotspot-band-5g");
        feature_popup_add("5 GHz 40 MHz","hotspot-band-5g-ht40");
        return 1;
    }
    if(!strcmp(action,"remote-auth-on")||!strcmp(action,"remote-auth-off")){
        feature_popup_begin(mfw_preview,row,!strcmp(action,"remote-auth-on")?0:1);
        if(feature_auth_pairing){feature_popup_current=-1;feature_popup_selected=1;}
        feature_popup_add("关 · 免登录","remote-auth-off");
        feature_popup_add("开","remote-auth-on");
        return 1;
    }
    if(!strcmp(action,"panel-key-short")||!strcmp(action,"panel-key-long")||
       !strcmp(action,"panel-key-double")||!strcmp(action,"panel-key-fn-long")||
       !strcmp(action,"panel-key-menu-long")){
        int current=!strcmp(action,"panel-key-short")?feature_shortcut_short:
                    !strcmp(action,"panel-key-long")?feature_shortcut_long:
                    !strcmp(action,"panel-key-double")?feature_shortcut_double:
                    !strcmp(action,"panel-key-fn-long")?feature_shortcut_fn_long:
                    feature_shortcut_menu_long;
        int current_row=feature_shortcut_row(current);
        /* One shared option list for all three gestures. A stored value this
         * page does not offer (mode) marks no row: the popup starts on the
         * first row it can actually write, while the row value keeps
         * reporting the pending state. */
        feature_popup_begin(mfw_preview,row,current_row>=0?current_row:0);
        if(current_row<0)feature_popup_current=-1;
        for(int i=0;i<NX_FEATURE_SHORTCUT_COUNT;i++){
            char command[48];
            snprintf(command,sizeof command,"%s-%d",action,i);
            feature_popup_add(feature_shortcut_labels[i],command);
        }
        return 1;
    }
    if(!strcmp(action,"wifi-key-bind")){
        int mode=feature_saved_value("wifi-key-bind",0);
        if(mode<0||mode>2)mode=0;
        feature_popup_begin(mfw_preview,row,mode);
        feature_popup_add("原厂无线","wifi-key-0");
        feature_popup_add("打开连接页","wifi-key-1");
        feature_popup_add("开关 MOD 热点","wifi-key-2");
        return 1;
    }
    if(!strcmp(action,"view-mask-menu")){
        feature_popup_begin(mfw_preview,row,feature_view_mask);
        for(int i=0;i<3;i++){
            char command[24];snprintf(command,sizeof command,"view-mask-%d",i);
            feature_popup_add(feature_view_mask_names[i],command);
        }
        return 1;
    }
    if(!strcmp(action,"view-zebra-menu")){
        feature_popup_begin(mfw_preview,row,feature_view_zebra);
        for(int i=0;i<3;i++){
            char command[24];snprintf(command,sizeof command,"view-zebra-%d",i);
            feature_popup_add(feature_view_zebra_names[i],command);
        }
        return 1;
    }
    if(!strcmp(action,"back-focus-menu")){
        feature_popup_begin(mfw_preview,row,feature_back_focus_state==1);
        feature_popup_add("关","back-focus-off");
        feature_popup_add("开","back-focus-on");
        return 1;
    }
    if(!strcmp(action,"panel-key-rec-short")||!strcmp(action,"panel-key-rec-double")||
       !strcmp(action,"panel-key-rec-long")){
        int current=!strcmp(action,"panel-key-rec-short")?feature_rec_short:
                    !strcmp(action,"panel-key-rec-double")?feature_rec_double:feature_rec_long;
        feature_popup_begin(mfw_preview,row,current);
        for(int i=0;i<7;i++){
            char command[40];snprintf(command,sizeof command,"%s-%d",action,i);
            feature_popup_add(feature_rec_names[i],command);
        }
        return 1;
    }
    if(!strcmp(action,"highiso-nr-menu")){
        feature_popup_begin(mfw_preview,row,feature_highiso_nr);
        for(int i=0;i<3;i++){
            char command[24];snprintf(command,sizeof command,"highiso-nr-%d",i);
            feature_popup_add(feature_highiso_nr_names[i],command);
        }
        return 1;
    }
    if(!strcmp(action,"interval-sec-menu")){
        int current=1;
        for(int i=0;i<4;i++)if(feature_interval_secs[i]==feature_interval_sec)current=i;
        feature_popup_begin(mfw_preview,row,current);
        for(int i=0;i<4;i++){
            char label[16],command[32];
            snprintf(label,sizeof label,"%d 秒",feature_interval_secs[i]);
            snprintf(command,sizeof command,"interval-sec-%d",feature_interval_secs[i]);
            feature_popup_add(label,command);
        }
        return 1;
    }
    if(!strcmp(action,"interval-count-menu")){
        int current=1;
        for(int i=0;i<4;i++)if(feature_interval_counts[i]==feature_interval_count)current=i;
        feature_popup_begin(mfw_preview,row,current);
        for(int i=0;i<4;i++){
            char command[32];snprintf(command,sizeof command,"interval-count-%d",feature_interval_counts[i]);
            feature_popup_add(feature_interval_count_names[i],command);
        }
        return 1;
    }
    if(!strcmp(action,"interval-lcd-menu")){
        feature_popup_begin(mfw_preview,row,feature_interval_lcd_saved?1:0);
        feature_popup_add("关","interval-lcd-0");
        feature_popup_add("开","interval-lcd-1");
        return 1;
    }
    if(!strcmp(action,"view-center-menu")||
       !strcmp(action,"view-pip-menu")||!strcmp(action,"view-ghost-menu")){
        int on=!strcmp(action,"view-center-menu")?feature_view_center:
               !strcmp(action,"view-pip-menu")?feature_view_pip:feature_view_ghost;
        feature_popup_begin(mfw_preview,row,on);
        char stem[24];
        snprintf(stem,sizeof stem,"%s",action);
        stem[strlen(stem)-5]=0; /* strip "-menu" */
        for(int i=0;i<2;i++){
            char command[32];snprintf(command,sizeof command,"%s-%d",stem,i);
            feature_popup_add(feature_view_onoff[i],command);
        }
        return 1;
    }
    return 0;
}
static void feature_popup_confirm(void) {
    if(!feature_popup_open||feature_popup_selected<0||
       feature_popup_selected>=feature_popup_count)return;
    char action[64];
    snprintf(action,sizeof action,"%s",feature_popup_actions[feature_popup_selected]);
    int page=feature_popup_page,row=feature_popup_row;
    feature_popup_close();
    feature_popup_applying=1;
    feature_action(action);
    feature_popup_applying=0;
    if(mfw_preview==page&&row>=0&&row<item_count)mfw_selected=row;
    dirty=1;
}
static const struct {const char *label,*key;int initial;} capture_options[]={
    {"跳过重复取景重建","capture-rebuild",1},
    {"按需唤醒取景锁","capture-lock",1},
    {"合并逐帧唤醒","capture-wake",1},
    {"精简取景计时","capture-clock",0},
    {"按需唤醒拍摄线程","capture-backend",0},
    {"快门优先交接","capture-handoff",0},
    {"开机优先恢复 LUT","capture-boot",0}
};
/* Page 14 logical rows across rebuilds: start/stop are one toggle row
 * and keepawake on/off are one toggle row, so the flipped counterpart
 * keeps the focus. Every other row's command is its own identity. The
 * LCD row sits before both toggles and may appear or disappear between
 * the press-time snapshot and the poll-time rebuild, so restoring by
 * array index would land on the neighbouring row; restoring by logical
 * row does not. The caller must copy the pressed command before
 * feature_page() overwrites items[]. */
static void feature_interval_restore_focus(const char *pressed) {
    if(!pressed||!*pressed)return;
    const char *logical=pressed;
    if(!strcmp(pressed,"interval-start")||!strcmp(pressed,"interval-stop"))logical="interval-toggle";
    else if(!strcmp(pressed,"keepawake-on")||!strcmp(pressed,"keepawake-off"))logical="keepawake-toggle";
    for(int i=0;i<item_count;i++){
        const char *command=items[i].command;
        const char *row=!strcmp(command,"interval-start")||!strcmp(command,"interval-stop")?"interval-toggle":
            !strcmp(command,"keepawake-on")||!strcmp(command,"keepawake-off")?"keepawake-toggle":command;
        if(!strcmp(row,logical)){mfw_selected=i;return;}
    }
}
static unsigned feature_tex_fx;
static char feature_tex_look[96];
static int feature_tex_selected;
static void texture_list_jpegs(void);
static int texture_choose_jpeg(int index);
static const char *texture_output_name(void);
static int texture_current_look(char *key,size_t size) {
    char path[512];int strength;
    if(!lut_hud_read_runtime(path,sizeof path,&strength)){
        if(access("/var/run/nx300m-lut-selection",F_OK)==0)return -1;
        return 0;
    }
    const char *data=nx_ui_data_root();
    size_t len=strlen(data);
    if(strncmp(path,data,len)||strncmp(path+len,"/looks/",7))return -1;
    const char *p=path+len+7;
    const char *end=strchr(p,'/');
    char id[64];
    if(!end||strcmp(end,"/table.d4lut")||end==p||(size_t)(end-p)>=sizeof id)return -1;
    memcpy(id,p,end-p);id[end-p]=0;
    return nx_tex_look(data,id,key)?1:-1;
}
static void feature_page(int page_id) {
    memset(feature_auth_key,0,sizeof feature_auth_key);
    mfw_preview=page_id;feature_snapshot();item_count=0;mfw_selected=0;menu=1;mfw_services=1;mfw_quick=0;
    mfw_status[0]=status[0]=0;
    /* Every page rebuild drops a popup that belonged to the previous rows;
     * leaving it open would let a stale option apply to a new row index. */
    feature_popup_open=0;feature_popup_count=0;feature_popup_row=-1;
    char value[128];
    if(page_id==3){
        feature_add("当前镜头","lens-info",feature_lens_selected<0?"未记录":feature_lenses[feature_lens_selected].label,1);
        feature_add("选择镜头","lens-select",feature_lens_count?"选择预设":"暂无预设",feature_lens_count>0);
        snprintf(value,sizeof value,"%d mm",feature_focal);
        feature_lens_add_manage_rows();
        feature_add("记录焦距","lens-focal",feature_lens_selected<0?"先选择镜头":value,feature_lens_selected>=0&&feature_lenses[feature_lens_selected].max>feature_lenses[feature_lens_selected].min);
    }else if(page_id==4){
        int limit=feature_iso_lock<0?feature_saved_iso_lock:feature_iso_lock;
        feature_add("Auto ISO 6400 上限锁定","fw-auto-iso",limit==6400?"开":"关",1);
        /* Current and saved ceilings stay distinct facts: the live
         * read-back first, a differing saved value beside it, a saved
         * value with no read-back as 待生效, and 未读回 when neither
         * exists — never a fabricated 3200 shown as effective. */
        if(feature_auto_iso_live>=0&&feature_auto_iso_max&&
           feature_auto_iso_max!=feature_auto_iso_live)
            snprintf(value,sizeof value,"%d · 保存 %d",feature_auto_iso_live,feature_auto_iso_max);
        else if(feature_auto_iso_live>=0)
            snprintf(value,sizeof value,"%d",feature_auto_iso_live);
        else if(feature_auto_iso_max)
            snprintf(value,sizeof value,"%d · 待生效",feature_auto_iso_max);
        else snprintf(value,sizeof value,"未读回");
        feature_add("Auto ISO 扩展上限","fw-auto-iso-max",value,1);
        {int choice=feature_shutter_safe_choice>=0?feature_shutter_safe_choice:feature_saved_shutter_safe;
         if(choice==5&&feature_shutter_safe_choice==5&&feature_shutter_safe_equiv>=1)
             snprintf(value,sizeof value,"焦距 · 等效 %d mm",feature_shutter_safe_equiv);
         else if(choice==5&&feature_shutter_safe_choice==5)
             snprintf(value,sizeof value,"焦距 · 未读回");
         else snprintf(value,sizeof value,"%s",feature_shutter_safe_names[choice]);
         feature_add("安全快门","fw-shutter-safe",value,1);}
        feature_add("降噪控制","highiso-nr-menu",feature_highiso_nr_names[feature_highiso_nr],1);
    }else if(page_id==5){
        feature_dial_boot=feature_saved_value("dial-boot",0);
        if(feature_dial_boot<0||feature_dial_boot>2)feature_dial_boot=0;
        feature_add("模式拨盘锁定","fw-mode-lock",feature_mode_locked<0?"未确认":feature_mode_locked?"开":"关",1);
        /* Always openable: with no live owner the confirmed choice takes
         * the existing save-only branch and is applied by the boot
         * animation-restore. A live read-back wins outright; otherwise a
         * valid saved preference shows as 待生效, and a missing/invalid
         * one as 未加载 — never as the factory value. */
        {const char *animation_names[]={"原厂","瞬切","隐藏"};
         const char *animation_value="未加载";
         if(feature_animation_mode>=0&&feature_animation_mode<=2)
             animation_value=animation_names[feature_animation_mode];
         else if(feature_saved_animation>=0&&feature_saved_animation<=2){
             snprintf(value,sizeof value,"%s · 待生效",animation_names[feature_saved_animation]);
             animation_value=value;
         }
         feature_add("切档动画","fw-animation",animation_value,1);}
        feature_add("软件切档","fw-mode",
            feature_fw_loaded&&feature_current_mode>=0?feature_mode_name(feature_current_mode):feature_x11_mode_ready?"P / A / S / M":"未加载",
            feature_fw_loaded||feature_x11_mode_ready);
        feature_add("开机拨盘锁","dial-boot",dial_boot_names[feature_dial_boot],1);
        if(feature_nxmod_candidate()){
            int autostart=feature_saved_value("nxmod-autostart",1)!=0;
            feature_add("开机自动启用 MOD",
                autostart?"nxmod-autostart-on":"nxmod-autostart-off",
                autostart?"开":"关",1);
        }else{
            char flag[NXUI_PATH];snprintf(flag,sizeof flag,"%s/DISABLED",nx_ui_data_root());
            feature_add("开机自动启用 MOD",access(flag,F_OK)?"disable-autostart":"enable-autostart",access(flag,F_OK)?"开":"关",1);
        }
        int applied_lut=access("/var/run/nx300m-lut-selection",F_OK)==0;
        if(applied_lut){
            snprintf(value,sizeof value,"%d fps",feature_saved_fps);
            feature_add("LUT 取景帧率","lut-fps-menu",value,1);
        }
        feature_add("LUT 界面布局","lut-hud-layout",
            feature_saved_layout==0?"全屏":feature_saved_layout==1?"悬浮":"全屏轮播",1);
        feature_add("LUT 面板防息屏","lut-keep-awake",feature_lut_keep_awake?"开":"关",1);
        if(feature_saved_layout==1){
            feature_add("悬浮界面主题","lut-hud-theme",feature_hud_theme_names[feature_hud_theme],1);
            if(feature_hud_theme){
                feature_add("轮播动效","lut-hud-motion",feature_hud_motion?"开":"关",1);
                feature_add("卡片自动收起","lut-hud-auto-hide",feature_hud_auto_hide?"开":"关",1);
            }
            if(applied_lut)feature_add("仅面板内预览","lut-panel-preview",feature_panel_preview?"开":"关",1);
        }else if(feature_saved_layout==0){
            feature_add("参考样图","lut-reference-sample",feature_reference_sample?"开":"关",1);
        }
        /* Custom key tap/hold/double. The daemon re-reads the three files on
         * every gesture, so a confirmed choice applies to the next press with
         * no restart; the rows only name the saved value. */
        feature_add("自定义键单击","panel-key-short",feature_shortcut_label(feature_shortcut_short),1);
        feature_add("自定义键长按","panel-key-long",feature_shortcut_label(feature_shortcut_long),1);
        feature_add("自定义键双击","panel-key-double",
            feature_shortcut_double==NX_SHORTCUT_NONE?"关":
            feature_shortcut_label(feature_shortcut_double),1);
        /* Fn hold outside stock single playback and MENU hold, each in its
         * own hot-read file. The Fn row label doubles as its popup title,
         * so the fixed playback behaviour is named there. In stock single
         * playback the Fn hold never reaches these files: it is SRW. */
        feature_add("Fn 长按 · 单张固定换色","panel-key-fn-long",
            feature_shortcut_label(feature_shortcut_fn_long),1);
        feature_add("MENU 长按","panel-key-menu-long",
            feature_shortcut_label(feature_shortcut_menu_long),1);
        /* REC tap/double/hold in photo liveview only; defaults keep the
         * stock recorder behaviour and the daemon never grabs the key
         * outside capture-idle context. */
        feature_add("REC 单击","panel-key-rec-short",feature_rec_names[feature_rec_short],1);
        feature_add("REC 双击","panel-key-rec-double",feature_rec_names[feature_rec_double],1);
        feature_add("REC 长按","panel-key-rec-long",feature_rec_names[feature_rec_long],1);
        feature_add("REC 后键对焦","back-focus-menu",
            !feature_back_focus_available?"不可用":
            feature_back_focus_state==1?"开":
            feature_back_focus_state==0?"关":"未确认",
            feature_back_focus_available);
        {char flag[NXUI_PATH];
         if(snprintf(flag,sizeof flag,"%s/VIEW_ASSIST_DISABLED",nx_ui_data_root())<(int)sizeof flag&&access(flag,F_OK))
             feature_add("取景辅助","view-assist","",1);}
        {int tex_on=nx_tex_enabled(nx_ui_data_root());
         feature_add("柔光与颗粒（实验）","texture-master",tex_on?"开":"关",1);
         if(tex_on&&applied_lut)feature_add("调整柔光与颗粒","texture","",1);}
        feature_add("间隔拍摄","interval","",1);
        feature_add("拍摄优化","capture-options","",1);
        feature_add("系统调试与状态","debug","",1);
        feature_add("恢复相机设置默认值","camera-reset","重启后生效",1);
    }else if(page_id==6){
        feature_add("不记录手动镜头","lens-clear",feature_lens_selected<0?"当前":"",1);
        for(int i=0;i<feature_lens_count&&i<62;i++){char action[80];snprintf(action,sizeof action,"lens-%d",i);
            feature_add(feature_lenses[i].label,action,i==feature_lens_selected?"当前":"",1);}
        feature_add("新增镜头","lens-add","",1);
        mfw_selected=feature_lens_selected>=0&&feature_lens_selected<62?feature_lens_selected+1:0;
    }else if(page_id==7){
        /* Left menu = real actions; the right side is a persistent pairing
         * card drawn by nxui_feature_draw.h. Rows stay in this order because
         * the VM probe drives them by position. */
        feature_wireless_snapshot();feature_wireless_credentials_snapshot();
        int hotspot_on=feature_hotspot_state[0]&&!strcmp(feature_hotspot_state,"on");
        int hotspot_busy=!strncmp(feature_hotspot_state,"starting",8)||!strcmp(feature_hotspot_state,"stopping");
        feature_add(hotspot_on?"关闭 MOD 热点":hotspot_busy?"热点切换中":"开启 MOD 热点",
            hotspot_on?"hotspot-stop":hotspot_busy?"unavailable":"hotspot-start","",!hotspot_busy);
        /* 连接鉴权 state combines the persisted flag with the runtime's own
         * publication (remote-auth.status = pairing/on/off/failed, rewritten by
         * the daemon after every load and reload). A flag the daemon has not
         * confirmed shows 待确认 instead of pretending the toggle already
         * applies — e.g. the service is down or the fsync was unconfirmed.
         * Damaged or non-regular files show 配置异常: the daemon fails closed
         * and rejects outside connections until the config is repaired. */
        char auth_path[NXUI_PATH],auth_status_path[NXUI_PATH];
        char auth_runtime[NXUI_PATH],auth_state[NXUI_PATH];
        const char *auth_root=mfw_control_root(auth_runtime,auth_state);
        snprintf(auth_path,sizeof auth_path,"%s/.state/remote-auth.enabled",nx_ui_data_root());
        /* The preference belongs to the card. The daemon confirms it in
         * the same runtime STATE directory used by panel-actions. */
        const char *auth_dir=auth_state[0]?auth_state:getenv("NX_STATE_DIR");
        int status_len=auth_dir&&*auth_dir?
            snprintf(auth_status_path,sizeof auth_status_path,"%s/remote-auth.status",auth_dir):
            snprintf(auth_status_path,sizeof auth_status_path,"%s/.state/remote-auth.status",
                     auth_root?auth_root:nx_ui_data_root());
        char auth_mode[8]="0\n",auth_status[16]="";
        int auth_bad=0,auth_saved_on=0;
        feature_auth_pairing=0;
        extern int __fxstat(int,int,struct stat *);   /* glibc 2.13 strict-c99: fstat has no plain symbol */
        int auth_fd=open(auth_path,O_RDONLY|O_NOFOLLOW|O_CLOEXEC|O_NONBLOCK);
        if(auth_fd>=0){
            struct stat auth_st;
            ssize_t auth_n=-1;
            if(!__fxstat(3,auth_fd,&auth_st)&&S_ISREG(auth_st.st_mode)&&auth_st.st_size>0&&auth_st.st_size<(off_t)sizeof auth_mode)
                auth_n=read(auth_fd,auth_mode,sizeof auth_mode-1);
            if(auth_n==2&&auth_st.st_size==2){auth_mode[auth_n]=0;
                if(!strcmp(auth_mode,"1\n"))auth_saved_on=1;
                else if(strcmp(auth_mode,"0\n"))auth_bad=1;
            }else{auth_bad=1;strcpy(auth_mode,"0\n");}
            close(auth_fd);
        }else if(errno==ENOENT)feature_auth_pairing=1;
        else auth_bad=1;
        auth_fd=status_len>0&&status_len<(int)sizeof auth_status_path?
            open(auth_status_path,O_RDONLY|O_NOFOLLOW|O_CLOEXEC|O_NONBLOCK):-1;
        if(auth_fd>=0){
            struct stat auth_st;
            ssize_t auth_n=-1;
            if(!__fxstat(3,auth_fd,&auth_st)&&S_ISREG(auth_st.st_mode)&&auth_st.st_size>0&&auth_st.st_size<(off_t)sizeof auth_status)
                auth_n=read(auth_fd,auth_status,sizeof auth_status-1);
            if(auth_n>0)auth_status[auth_n]=0;else auth_status[0]=0;
            close(auth_fd);
        }
        auth_status[strcspn(auth_status,"\r\n")]=0;
        int auth_runtime_failed=!strcmp(auth_status,"failed");
        int auth_confirmed=auth_saved_on?!strcmp(auth_status,"on"):!strcmp(auth_status,"off");
        int open_network=feature_hotspot_open||(hotspot_on&&feature_hotspot_live_open);
        const char *auth_value=auth_bad||auth_runtime_failed?"配置异常":
            feature_auth_pairing?(!strcmp(auth_status,"pairing")?"未配对":"未配对 · 待确认"):
            auth_saved_on?auth_confirmed?"开":"开 · 待确认":
            open_network?"关 · 建议开启":
            auth_confirmed?"关 · 兼容旧版":"关 · 待确认";
        const char *auth_action=(auth_saved_on||auth_bad)?"remote-auth-off":"remote-auth-on";
        if(!auth_bad&&!auth_runtime_failed)
            feature_add("配对手机",auth_saved_on?"remote-auth-key":"pair-phone",
                        auth_saved_on?"显示配对码":"开启鉴权",1);
        /* Saved AP security. The write goes straight to the SD preference
         * because the panel action whitelist is not part of this change; the
         * hotspot script applies it on the next start. */
        feature_add("热点密码","hotspot-password-toggle",
            feature_hotspot_open?"关 · 开放网络":"开",1);
        feature_add("网络信息","network-info","",1);
        feature_add("连接鉴权",auth_action,auth_value,1);
        /* Boot-time hotspot opt-in. Kept last so the existing toggle/password
         * row positions stay stable for the panel tests. The service reads the
         * same preference after its HTTP listener is ready; the hotspot script
         * still refuses to take a radio already owned by the stock RVF. */
        {int autostart=feature_saved_value("hotspot-autostart",0);
         feature_add("开机开启热点","hotspot-autostart",autostart?"开":"关",1);}
        feature_add("机顶无线键绑定","wifi-key-bind",
            feature_wifi_key_bind==1?"打开连接页":
            feature_wifi_key_bind==2?"开关热点":"原厂无线",1);
        {static const char *const bands[]={"2.4 GHz","5 GHz (149)","5 GHz 40MHz"};
         int band=feature_hotspot_band();
         feature_add("Wi-Fi 频段","hotspot-band",bands[band],1);
         if(hotspot_on){
             int active=feature_hotspot_active_band();
             if(feature_hotspot_fallback()&&band!=0)
                 feature_add("实际频段","unavailable","回退 2.4 GHz",0);
             else if(active>=0&&active!=band)
                 feature_add("实际频段","unavailable",bands[active],0);
         }}
        feature_add("检测 5G 硬件能力","hotspot-probe-5g","",1);
    }else if(page_id==8){
        feature_add("刷新状态","status","读取一次",1);
    }else if(page_id==9){
        feature_add("镜头标注","unavailable",feature_lens_selected<0?"未记录":feature_lenses[feature_lens_selected].label,0);
        feature_add("保存范围","unavailable","仅记录预设和焦距",0);
    }else if(page_id==10){
        for(unsigned i=0;i<sizeof capture_options/sizeof capture_options[0];i++)
            feature_add(capture_options[i].label,capture_options[i].key,
                        nx_ui_pref_read_switch(capture_options[i].key,capture_options[i].initial)?"开":"关",1);
#ifdef NX_S01_VM
        feature_add("电子快门单拍","s01-capture","",1);
#else
        feature_add("电子快门单拍","unavailable","",0);
#endif
    }else if(page_id==12){
        /* SRW develop page: no list rows (draw_srw_page owns the screen);
         * entering only scans DCIM, it decodes nothing yet. */
        srw_page_init();
    }else if(page_id==15){
        if(!nx_tex_enabled(nx_ui_data_root())){
            feature_add("柔光与颗粒（实验）未开启","unavailable","",0);
        }else{
            feature_tex_selected=texture_current_look(feature_tex_look,sizeof feature_tex_look);
            if(!feature_tex_selected){
                feature_add("请先应用 LUT","unavailable","",0);
            }else if(feature_tex_selected<0||nx_tex_read_raw(nx_ui_data_root(),feature_tex_look,&feature_tex_fx)<0){
                feature_add("无法读取当前风格","unavailable","",0);
            }else{
                feature_add("当前风格","unavailable",feature_tex_look,0);
                for(int i=0;i<TEX_FIELDS;i++){
                    char cmd[32];snprintf(cmd,sizeof cmd,"texture-field-%d",i);
                    tex_format(value,sizeof value,i,tex_value(feature_tex_fx,i));
                    feature_add(tex_labels[i],cmd,*value?value:"自定",1);
                }
                feature_add("重置质感","texture-reset","",feature_tex_fx!=0);
                feature_add("另存 JPEG","texture-files","",nx_tex_active(feature_tex_fx));
            }
        }
    }else if(page_id==16){
        texture_list_jpegs();
    }else if(page_id==13){
        /* Five view-assist switches, all-off, and status refresh. Live
         * percentages appear only from the daemon's fresh dynamic sample. */
        feature_add("宽银幕遮幅","view-mask-menu",feature_view_mask_names[feature_view_mask],1);
        if(feature_view_zebra&&
           (feature_view_zebra==2?feature_view_clip99_known:feature_view_clip95_known)){
            unsigned clip=feature_view_zebra==2?feature_view_clip99_x10:feature_view_clip95_x10;
            snprintf(value,sizeof value,"%s · %u.%u%%",feature_view_zebra_names[feature_view_zebra],clip/10,clip%10);
        }else snprintf(value,sizeof value,"%s",feature_view_zebra_names[feature_view_zebra]);
        feature_add("高光斑马纹","view-zebra-menu",value,1);
        if(feature_view_center&&feature_view_center_ire>=0)snprintf(value,sizeof value,"%d%%",feature_view_center_ire);
        else snprintf(value,sizeof value,"%s",feature_view_onoff[feature_view_center]);
        feature_add("中心亮度","view-center-menu",value,1);
        feature_add("局部放大窗","view-pip-menu",feature_view_onoff[feature_view_pip],1);
        feature_add("上张叠影","view-ghost-menu",feature_view_onoff[feature_view_ghost],1);
        feature_add("全部关闭","view-assist-all-off","",1);
        feature_add("刷新读数","view-assist-refresh",feature_view_status_text(),1);
    }else if(page_id==14){
        /* Interval shooting (I01/I02). Presets only; the daemon validates
         * the config and refuses anything else. No B-gate row: bulb stays
         * unavailable until the stock hold/release semantics are verified
         * on hardware. The LCD-off row appears only when the helper probe
         * succeeds (the same signal interval.sh status reports); its
         * value is the saved preference, or the daemon's published
         * lcd_effective while a run holds the panel. */
        snprintf(value,sizeof value,"%d 秒",feature_interval_sec);
        feature_add("间隔","interval-sec-menu",value,1);
        feature_add("张数","interval-count-menu",
            feature_interval_count?feature_interval_count_names[feature_interval_count==10?0:feature_interval_count==30?1:2]:"不限",1);
        if(feature_interval_lcd_available){
            int lcd_on=feature_interval_alive&&feature_interval_lcd_effective[0]
                ?!strcmp(feature_interval_lcd_effective,"off")
                :feature_interval_lcd_saved;
            feature_add("息屏拍摄","interval-lcd-menu",lcd_on?"开":"关",1);
        }
        feature_add(feature_interval_alive?"停止拍摄":"开始拍摄",
            feature_interval_alive?"interval-stop":"interval-start","",1);
        feature_add("临时防休眠",feature_keepawake_on?"keepawake-off":"keepawake-on",
            feature_keepawake_on?"开":"关",1);
        {const char *failure=feature_interval_failure();
         if(failure)snprintf(value,sizeof value,"失败 · %s",failure);
         else if(feature_interval_alive)snprintf(value,sizeof value,"已拍 %d · 跳过 %d",feature_interval_ok,feature_interval_skipped);
         else snprintf(value,sizeof value,"未运行");}
        feature_add("状态","interval-refresh",value,1);
    }else if(page_id==11){
        /* Manual body status. Row values come from the last helper refresh
         * only; building this page reads no sensor, pref or battery file. */
        feature_add("刷新状态","body-status-refresh",
            feature_body_sampled?"点按重新读取（含温度）":"点按读取（含温度）",1);
        if(!feature_body_sampled){
            feature_add("快门计数","body-status-value","尚未读取",1);
            feature_add("拍摄释放计数","body-status-value","尚未读取",1);
            feature_add("电池档位","body-status-value","尚未读取",1);
            feature_add("充电状态","body-status-value","尚未读取",1);
            feature_add("电池电压","body-status-value","尚未读取",1);
            feature_add("传感器温度","body-status-value","尚未读取",1);
            feature_add("DSP 温度","body-status-value","尚未读取",1);
            feature_add("电池容量原始值","body-status-value","尚未读取",1);
        }else{
            if(feature_body_shutter_known)snprintf(value,sizeof value,"%lld",feature_body_shutter);
            else snprintf(value,sizeof value,"未知");
            feature_add("快门计数","body-status-value",value,1);
            if(feature_body_release_known)snprintf(value,sizeof value,"%lld",feature_body_release);
            else snprintf(value,sizeof value,"未知");
            feature_add("拍摄释放计数","body-status-value",value,1);
            if(feature_body_level_known)snprintf(value,sizeof value,"%d（档位，非百分比）",feature_body_level);
            else snprintf(value,sizeof value,"未知");
            feature_add("电池档位","body-status-value",value,1);
            if(!feature_body_charging_known)snprintf(value,sizeof value,"未知");
            else snprintf(value,sizeof value,"%s",feature_body_charging?"充电中":"未充电");
            feature_add("充电状态","body-status-value",value,1);
            if(feature_body_voltage_known)snprintf(value,sizeof value,"%ld mV",feature_body_voltage_mv);
            else snprintf(value,sizeof value,"未知");
            feature_add("电池电压","body-status-value",value,1);
            if(feature_body_temperature_known)snprintf(value,sizeof value,"%ld°C",feature_body_temperature);
            else snprintf(value,sizeof value,"未知");
            feature_add("传感器温度","body-status-value",value,1);
            if(feature_body_dsp_temperature_known)snprintf(value,sizeof value,"%ld°C（芯片，非机身）",feature_body_dsp_temperature);
            else snprintf(value,sizeof value,"未知");
            feature_add("DSP 温度","body-status-value",value,1);
            if(feature_body_capacity_raw_known)snprintf(value,sizeof value,"%lld（单位未知）",feature_body_capacity_raw);
            else snprintf(value,sizeof value,"未知");
            feature_add("电池容量原始值","body-status-value",value,1);
        }
    }
    resize_panel();dirty=1;
}
/* Absence lets each boot service use its own default, including the
 * camera's native ISO limit. Never remove the whole preference directory. */
static int feature_reset_camera(void) {
    static const char *const keys[]={
        "fw-mode-lock","fw-animation","dial-boot","fw-auto-iso-lock","fw-auto-iso-max",
        "fw-shutter-safe","fw-highiso-nr",
        NX_SHORTCUT_SHORT_STATE,NX_SHORTCUT_LONG_STATE,NX_SHORTCUT_DOUBLE_STATE,
        NX_FEATURE_FN_LONG_STATE,NX_FEATURE_MENU_LONG_STATE,
        "panel-key-rec-short","panel-key-rec-double","panel-key-rec-long",
        "view-mask","view-zebra","view-center","view-pip","view-ghost",
        "interval-sec","interval-count","interval-lcd"
    };
    const char *data=nx_ui_data_root(),*expected=getenv("NX300M_MOD_SOURCE_ID");
    struct stat64 st;
    if(!nx_mod_root_valid(data))return 0;
    int base=open(data,O_DIRECTORY|O_NOFOLLOW|O_RDONLY|O_CLOEXEC);
    if(base<0)return 0;
    if(expected&&*expected){
        char id[64];
        if(__fxstat64(3,base,&st)){close(base);return 0;}
        snprintf(id,sizeof id,"%llu:%llu",(unsigned long long)st.st_dev,(unsigned long long)st.st_ino);
        if(strcmp(id,expected)){close(base);return 0;}
    }
    int dir=openat(base,".state",O_DIRECTORY|O_NOFOLLOW|O_RDONLY|O_CLOEXEC);
    int missing=dir<0&&errno==ENOENT;
    close(base);
    if(dir<0)return missing;
    int lock=openat(dir,".prefs.lock",O_RDWR|O_CREAT|O_NOFOLLOW|O_CLOEXEC,0600);
    int ok=lock>=0&&!__fxstat64(3,lock,&st)&&S_ISREG(st.st_mode)&&!flock(lock,LOCK_EX|LOCK_NB);
    const unsigned n=sizeof keys/sizeof keys[0];
    for(unsigned i=0;ok&&i<n+sizeof capture_options/sizeof capture_options[0];i++){
        const char *key=i<n?keys[i]:capture_options[i-n].key;
        if(unlinkat(dir,key,0)&&errno!=ENOENT)ok=0;
    }
    if(lock>=0)close(lock);
    close(dir);
    return ok;
}
static int feature_action(const char *action) {
    if(mfw_preview==5&&!strcmp(action,"camera-reset")){
        feature_popup_begin(5,mfw_selected,0);
        feature_popup_add("取消","camera-reset-cancel");
        feature_popup_add("恢复 NXMOD 相机设置","camera-reset-confirm");
        return 1;
    }
    if(!strcmp(action,"camera-reset-cancel"))return 1;
    if(!strcmp(action,"camera-reset-confirm")){
        if(mfw_preview!=5||!feature_popup_applying||mfw_readonly)return 1;
        if(child){message("上一个操作仍在执行");return 1;}
        int ok=feature_reset_camera();
        feature_page(5);
        message(ok?"已恢复默认，请重启相机":"恢复未完成，请重试");
        return 1;
    }
    if(!strcmp(action,"texture-master")){
        int cur=nx_tex_enabled(nx_ui_data_root());
        feature_popup_begin(5,mfw_selected,cur);
        feature_popup_add("关","texture-master-0");
        feature_popup_add("开","texture-master-1");
        return 1;
    }
    if(!strcmp(action,"texture-master-0")||!strcmp(action,"texture-master-1")){
        if(!feature_popup_applying||mfw_readonly)return 1;
        int on=action[15]=='1';
        if(!nx_ui_pref_write("texture-enabled",on?"1\n":"0\n")){message("保存失败");return 1;}
        int needs_sync=access("/var/run/nx300m-lut-selection",F_OK)==0;
        int synced=!needs_sync||start_mfw_action("texture-sync");
        feature_page(5);
        message(synced?(on?"已开启实验性柔光与颗粒":"已关闭柔光与颗粒"):(on?"已开启 · 同步失败":"已关闭 · 同步失败"));
        return 1;
    }
    if(!strcmp(action,"texture")){
        if(!nx_tex_enabled(nx_ui_data_root())){message("请先开启柔光与颗粒（实验）");return 1;}
        texture_from_home=mfw_preview==0;
        feature_page(15);return 1;
    }
    if(!strncmp(action,"texture-",8)){
        if(!strcmp(action,"texture-cancel"))return 1;
        if(mfw_preview==16){
            int index;char tail;
            if(sscanf(action,"texture-photo-%d%c",&index,&tail)==1&&index>=0&&index<item_count){
                feature_popup_begin(16,index,0);feature_popup_add("取消","texture-cancel");
                char cmd[48];snprintf(cmd,sizeof cmd,"texture-copy-%d",index);
                feature_popup_add("另存副本",cmd);
            }else if(feature_popup_applying&&!mfw_readonly&&
                     sscanf(action,"texture-copy-%d%c",&index,&tail)==1){
                if(!texture_choose_jpeg(index)||!start_mfw_action("texture-export"))message("无法另存照片");
            }
            return 1;
        }
        if(mfw_preview!=15)return 1;
        if(!strcmp(action,"texture-files")){feature_page(16);return 1;}
        int i,v;char tail;
        if(sscanf(action,"texture-field-%d%c",&i,&tail)==1&&i>=0&&i<TEX_FIELDS){
            int current=tex_value(feature_tex_fx,i);
            if(i==TEX_AMOUNT) current=!current?0:current<3?1:current<=6?2:3;
            feature_popup_begin(15,mfw_selected,current);
            for(v=0;v<=tex_max[i];v++){
                if(i==TEX_AMOUNT && v && !*tex_mist_grade(v))continue;
                char cmd[48],label[32];tex_format(label,sizeof label,i,v);
                snprintf(cmd,sizeof cmd,"texture-set-%d-%d",i,v);feature_popup_add(label,cmd);
            }
            return 1;
        }
        if(!strcmp(action,"texture-reset")){
            feature_popup_begin(15,mfw_selected,0);feature_popup_add("取消","texture-cancel");
            feature_popup_add("重置质感","texture-clear");return 1;
        }
        if(!feature_popup_applying||mfw_readonly)return 1;
        unsigned fx=feature_tex_fx;
        if(!strcmp(action,"texture-clear"))fx=0;
        else if(sscanf(action,"texture-set-%d-%d%c",&i,&v,&tail)==2&&i>=0&&i<TEX_FIELDS&&v>=0&&v<=tex_max[i])tex_set(&fx,i,v);
        else return 1;
        char key[sizeof feature_tex_look];
        if(texture_current_look(key,sizeof key)!=feature_tex_selected||strcmp(key,feature_tex_look)){
            feature_page(15);message("当前风格已切换");return 1;
        }
        if(!tex_save(key,fx)){message("质感保存失败");return 1;}
        int synced=start_mfw_action("texture-sync");
        feature_page(15);
        /* feature_page cleared the running status set by start_mfw_action;
         * put the in-flight sync back on the page-15 notice line. */
        if(synced)message("正在更新取景质感…");
        else message("质感已保存，同步启动失败");
        return 1;
    }
    if(!strcmp(action,"srw")){srw_direct=0;feature_page(12);return 1;}
    if(!strcmp(action,"lenses")){feature_page(3);return 1;}
    if(!strcmp(action,"exposure")){feature_page(4);return 1;}
    if(!strcmp(action,"settings")){feature_page(5);return 1;}
    if(!strcmp(action,"capture-options")){feature_page(10);return 1;}
    if(!strcmp(action,"body-status")){feature_page(11);return 1;}
    if(!strcmp(action,"body-status-refresh")){
        if(child){message("上一个操作仍在执行");return 1;}
        if(start_mfw_action("body-status"))message("正在读取机身状态…");
        else message("机身状态读取未能启动");
        return 1;
    }
    if(!strcmp(action,"body-status-value")){
        message(feature_body_sampled?"按首行“刷新状态”重新读取":"尚未读取 · 按首行刷新状态");
        return 1;
    }
    if(!strcmp(action,"view-assist")){feature_page(13);return 1;}
    if(!strcmp(action,"view-assist-refresh")){
        feature_page(13);
        for(int i=0;i<item_count;i++)
            if(!strcmp(items[i].command,"view-assist-refresh")){mfw_selected=i;break;}
        return 1;
    }
    if(!strcmp(action,"interval")||!strcmp(action,"interval-refresh")){
        feature_page(14);return 1;
    }
    if(!strcmp(action,"interval-start")){
        if(mfw_readonly){message("截图模式不执行操作");return 1;}
        if(child){message("上一个操作仍在执行");return 1;}
        char config[384];
        int written=snprintf(config,sizeof config,
            "interval=%d\ncount=%d\ndelay=0\nlcd=%s\naf_wait_ms=350\nsettle_timeout=30\nmin_battery=1\nmedia_root=/mnt/mmc/DCIM\n",
            feature_interval_sec,feature_interval_count,
            feature_interval_lcd_saved&&feature_interval_lcd_available?"off":"keep");
        if(written<0||written>=(int)sizeof config||
           !nx_ui_pref_write("interval.conf",config)){message("保存失败");return 1;}
        /* No page rebuild before launch: feature_page(14) would reset
         * the pressed row to the first row, and re-snapshotting here
         * must never be allowed to replace the pressed command. */
        if(start_mfw_action("interval-start"))message("正在启动间隔拍摄…");
        else message("间隔拍摄未能启动");
        return 1;
    }
    if(!strcmp(action,"interval-stop")||!strcmp(action,"keepawake-on")||!strcmp(action,"keepawake-off")){
        if(mfw_readonly){message("截图模式不执行操作");return 1;}
        if(child){message("上一个操作仍在执行");return 1;}
        /* No page rebuild before launch (see interval-start above): the
         * daemon/lease state may have changed since this page was built,
         * and start_mfw_action(action) must run the command the user
         * pressed, never its freshly rebuilt counterpart. */
        if(start_mfw_action(action))
            message(!strcmp(action,"interval-stop")?"正在停止间隔拍摄…":
                    !strcmp(action,"keepawake-on")?"正在开启临时防休眠…":"正在关闭临时防休眠…");
        else message("操作未能启动");
        return 1;
    }
    if(!strcmp(action,"highiso-nr-0")||!strcmp(action,"highiso-nr-1")||!strcmp(action,"highiso-nr-2")){
        if(mfw_readonly){message("截图模式不执行操作");return 1;}
        if(child){message("上一个操作仍在执行");return 1;}
        feature_page(4);
        if(start_mfw_action(action))message("正在调整降噪…");
        else message("降噪设置失败");
        return 1;
    }
    if(!strcmp(action,"interval-lcd-0")||!strcmp(action,"interval-lcd-1")){
        if(mfw_readonly){message("截图模式不保存设置");return 1;}
        if(!feature_interval_lcd_available)return 1;
        if(!nx_ui_pref_write("interval-lcd",action[13]=='1'?"1\n":"0\n")){message("保存失败");return 1;}
        feature_page(14);
        return 1;
    }
    /* Only an exact popup option commits. "-menu" must fall through to
     * the popup opener below (opening/cancelling/wheel-highlight write
     * nothing); atoi("menu")==0 must never become 不限. */
    if(!strncmp(action,"interval-sec-",13)&&strcmp(action,"interval-sec-menu")){
        if(mfw_readonly){message("截图模式不保存设置");return 1;}
        for(int i=0;i<4;i++){
            char command[24];snprintf(command,sizeof command,"interval-sec-%d",feature_interval_secs[i]);
            if(!strcmp(action,command)){
                char text[16];snprintf(text,sizeof text,"%d\n",feature_interval_secs[i]);
                if(!nx_ui_pref_write("interval-sec",text)){message("保存失败");return 1;}
                feature_page(14);
                return 1;
            }
        }
        return 1;
    }
    if(!strncmp(action,"interval-count-",15)&&strcmp(action,"interval-count-menu")){
        if(mfw_readonly){message("截图模式不保存设置");return 1;}
        for(int i=0;i<4;i++){
            char command[32];snprintf(command,sizeof command,"interval-count-%d",feature_interval_counts[i]);
            if(!strcmp(action,command)){
                char text[16];snprintf(text,sizeof text,"%d\n",feature_interval_counts[i]);
                if(!nx_ui_pref_write("interval-count",text)){message("保存失败");return 1;}
                feature_page(14);
                return 1;
            }
        }
        return 1;
    }
    if(!strcmp(action,"back-focus-on")||!strcmp(action,"back-focus-off")){
        if(mfw_readonly){message("截图模式不执行操作");return 1;}
        if(child){message("上一个操作仍在执行");return 1;}
        feature_page(5);
        if(start_mfw_action(action))
            message(!strcmp(action,"back-focus-on")?"正在开启 REC 后键对焦…":"正在关闭 REC 后键对焦…");
        else message("操作未能启动");
        return 1;
    }
    if(!strncmp(action,"panel-key-rec-short-",20)||!strncmp(action,"panel-key-rec-double-",21)||
       !strncmp(action,"panel-key-rec-long-",19)){
        /* Popup confirmation only: the suffix is the row index the popup
         * generated; the daemon re-reads the token on the next gesture. */
        if(mfw_readonly){message("截图模式不保存设置");return 1;}
        const char *name,*suffix;
        int prefix;
        if(!strncmp(action,"panel-key-rec-short-",20)){name="panel-key-rec-short";suffix=action+20;prefix=20;}
        else if(!strncmp(action,"panel-key-rec-double-",21)){name="panel-key-rec-double";suffix=action+21;prefix=21;}
        else {name="panel-key-rec-long";suffix=action+19;prefix=19;}
        (void)prefix;
        if(suffix[0]<'0'||suffix[0]>'6'||suffix[1])return 1;
        char text[24];snprintf(text,sizeof text,"%s\n",feature_rec_tokens[suffix[0]-'0']);
        if(!nx_ui_pref_write(name,text)){message("保存失败");return 1;}
        feature_page(5);
        message("已保存");
        return 1;
    }
#ifdef NX_S01_VM
    /* Must run before the page-10 switch block below: that block indexes
     * capture_options by the selected row, and this row sits past the
     * last switch entry. Starts /tmp/s01-capture with no arguments via
     * start_mfw_action; only exit 0 counts as success (poll_child).
     * Nothing is saved. */
    if(!strcmp(action,"s01-capture")){
        if(mfw_readonly){message("截图模式不执行操作");return 1;}
        if(child){message("上一个操作仍在执行");return 1;}
        if(s01_close_at)return 1;
        if(!start_mfw_action("s01-capture"))message("拍摄未能启动");
        return 1;
    }
#endif
    if(mfw_preview==10&&strcmp(action,"back")&&
       (unsigned)mfw_selected<sizeof capture_options/sizeof capture_options[0]){
        const char *key=capture_options[mfw_selected].key;
        if(!strcmp(action,key)){
            feature_popup_begin(10,mfw_selected,nx_ui_pref_read_switch(key,capture_options[mfw_selected].initial));
            feature_popup_add("关","capture-off");
            feature_popup_add("开","capture-on");
            return 1;
        }
        if(feature_popup_applying&&(!strcmp(action,"capture-on")||!strcmp(action,"capture-off"))){
            if(mfw_readonly){message("截图模式不保存设置");return 1;}
            if(!nx_ui_pref_write(key,!strcmp(action,"capture-on")?"1\n":"0\n")){
                message("保存失败");return 1;
            }
            feature_page(10);
            message("已保存，重启相机生效");return 1;
        }
    }
    /* A configurable row opens the right-side single-select popup. It never
     * cycles the value in place and never swaps the whole page. The
     * applying guard lets a confirmed option with the same spelling as its
     * row reach the real panel action below instead of reopening the popup. */
    if(!feature_popup_applying&&
       (!strcmp(action,"disable-autostart")||!strcmp(action,"enable-autostart")||
        !strcmp(action,"nxmod-autostart-on")||!strcmp(action,"nxmod-autostart-off"))){
        if(feature_popup_open_for(action,mfw_selected))return 1;
    }
    if(!feature_popup_applying&&
       (!strcmp(action,"lut-fps-menu")||!strcmp(action,"lut-hud-layout")||!strcmp(action,"lut-hud-motion")||
       !strcmp(action,"lut-hud-theme")||!strcmp(action,"lut-hud-auto-hide")||!strcmp(action,"lut-panel-preview")||
       !strcmp(action,"lut-reference-sample")||!strcmp(action,"lut-keep-awake")||
       !strcmp(action,"fw-mode-lock")||!strcmp(action,"dial-boot")||!strcmp(action,"fw-animation")||
       !strcmp(action,"fw-mode")||!strcmp(action,"fw-auto-iso")||
       !strcmp(action,"fw-auto-iso-max")||
       !strcmp(action,"fw-shutter-safe")||
       !strcmp(action,"lens-select")||!strcmp(action,"lens-focal")||
       !strcmp(action,"hotspot-autostart")||!strcmp(action,"hotspot-band")||
       !strcmp(action,"remote-auth-on")||!strcmp(action,"remote-auth-off")||
       !strcmp(action,"wifi-key-bind")||
       !strcmp(action,"panel-key-short")||!strcmp(action,"panel-key-long")||
       !strcmp(action,"panel-key-double")||!strcmp(action,"panel-key-fn-long")||
       !strcmp(action,"panel-key-menu-long")||
       !strcmp(action,"panel-key-rec-short")||!strcmp(action,"panel-key-rec-double")||
       !strcmp(action,"panel-key-rec-long")||!strcmp(action,"back-focus-menu")||!strcmp(action,"highiso-nr-menu")||
       !strcmp(action,"interval-sec-menu")||!strcmp(action,"interval-count-menu")||!strcmp(action,"interval-lcd-menu")||
       !strcmp(action,"view-mask-menu")||
       !strcmp(action,"view-zebra-menu")||
       !strcmp(action,"view-center-menu")||!strcmp(action,"view-pip-menu")||
       !strcmp(action,"view-ghost-menu"))){
        if(feature_popup_open_for(action,mfw_selected))return 1;
    }
    if(!strcmp(action,"disable-autostart")||!strcmp(action,"enable-autostart")||
       !strcmp(action,"nxmod-autostart-on")||!strcmp(action,"nxmod-autostart-off")){
        if(mfw_readonly){message("截图模式不执行操作");return 1;}
        if(!start_mfw_action(action))message("操作未能启动");
        return 1;
    }
    if(feature_popup_applying&&!strncmp(action,"dial-boot-",10)){
        if(mfw_readonly||child)return 1;
        char text[]={action[10],'\n',0};
        if(!nx_ui_pref_write("dial-boot",text)){message("保存失败");return 1;}
        feature_page(5);
        return 1;
    }
    if(!strcmp(action,"lut-fps-30")||!strcmp(action,"lut-fps-45")||!strcmp(action,"lut-fps-60")){
        /* Save failure and a saved selection stay distinct facts: the card
         * write decides the message, and a running preview re-syncs through
         * the same control chain a LUT change uses without auto-closing. */
        if(mfw_readonly){message("截图模式不保存设置");return 1;}
        if(child){message("上一个操作仍在执行");return 1;}
        int next=atoi(action+8);
        char text[32];snprintf(text,sizeof text,"%d\n",next);
        if(!nx_ui_pref_write("lut-fps",text)){message("保存失败");return 1;}
        int page=mfw_preview;feature_page(page);
        if(feature_preview_enabled&&access("/var/run/nx300m-lut-selection",F_OK)==0){
            if(start_mfw_action("preview-sync"))return 1;
            message("已保存，预览未同步");
            return 1;
        }
        message("已保存");
        return 1;
    }
    if(!strcmp(action,"lut-hud-layout")||!strcmp(action,"lut-hud-layout-0")||
       !strcmp(action,"lut-hud-layout-1")||!strcmp(action,"lut-hud-layout-2")){
        /* Layout is a panel-only preference: no engine or preview control is
         * involved, and the next LUT panel open reads the saved value. */
        if(mfw_readonly){message("截图模式不保存设置");return 1;}
        int next=!strcmp(action,"lut-hud-layout")?(feature_saved_layout==0?1:0):atoi(action+15);
        char text[8];snprintf(text,sizeof text,"%d\n",next);
        if(!nx_ui_pref_write("lut-hud-layout",text)){message("保存失败");return 1;}
        feature_page(5);
        message("已保存");
        return 1;
    }
    if(!strcmp(action,"lut-reference-sample-0")||!strcmp(action,"lut-reference-sample-1")){
        if(mfw_readonly){message("截图模式不保存设置");return 1;}
        if(!nx_ui_pref_write("lut-reference-sample",action[21]=='1'?"1\n":"0\n")){message("保存失败");return 1;}
        feature_page(5);message("已保存");return 1;
    }
    if(!strcmp(action,"lut-hud-motion-0")||!strcmp(action,"lut-hud-motion-1")){
        if(mfw_readonly)return 1;
        if(!nx_ui_pref_write("lut-hud-motion",action[15]=='1'?"1\n":"0\n")){message("保存失败");return 1;}
        feature_page(5);
        return 1;
    }
    if(!strcmp(action,"lut-hud-auto-hide-0")||!strcmp(action,"lut-hud-auto-hide-1")){
        if(mfw_readonly)return 1;
        if(!nx_ui_pref_write("lut-hud-auto-hide",action[18]=='1'?"1\n":"0\n")){message("保存失败");return 1;}
        feature_page(5);
        return 1;
    }
    if(!strcmp(action,"lut-panel-preview-0")||!strcmp(action,"lut-panel-preview-1")){
        if(mfw_readonly)return 1;
        if(!strcmp(action,"lut-panel-preview-1")){
            if(!feature_panel_preview&&!start_mfw_action("preview-panel-configure"))message("预览设置未保存");
        }else{
            if(!nx_ui_pref_write("lut-panel-preview","0\n")){message("保存失败");return 1;}
            feature_page(5);
        }
        return 1;
    }
    if(!strcmp(action,"lut-keep-awake-off")||!strcmp(action,"lut-keep-awake-on")){
        if(mfw_readonly)return 1;
        int enabled=!strcmp(action,"lut-keep-awake-on");
        if(!nx_ui_pref_write("lut-keep-awake",enabled?"1\n":"0\n")){message("保存失败");return 1;}
        feature_page(5);
        return 1;
    }
    if(!strcmp(action,"lut-hud-theme-0")||!strcmp(action,"lut-hud-theme-1")||!strcmp(action,"lut-hud-theme-2")){
        if(mfw_readonly)return 1;
        const char value[]={action[14],'\n','\0'};
        if(!nx_ui_pref_write("lut-hud-theme",value)){message("保存失败");return 1;}
        feature_page(5);
        return 1;
    }
    if(!strcmp(action,"lens-info")){feature_page(9);return 1;}
    if(!strcmp(action,"connection")){
        feature_page(7);
        /* Bounded async state query on entry: hotspot.sh status re-validates
         * the recorded workers and address and persists concrete failures
         * (failed:worker-dead / failed:address-lost), so a dead AP never
         * keeps reporting on from a stale state file. The completion handler
         * rebuilds the page from the refreshed files. */
        start_mfw_action("hotspot-status");
        return 1;
    }
    if(!strcmp(action,"hotspot-autostart")||!strcmp(action,"hotspot-autostart-0")||!strcmp(action,"hotspot-autostart-1")){
        if(mfw_readonly){message("截图模式不保存设置");return 1;}
        int next=!strcmp(action,"hotspot-autostart")?feature_saved_value("hotspot-autostart",0)?0:1:atoi(action+18);
        char text[8];snprintf(text,sizeof text,"%d\n",next);
        if(!nx_ui_pref_write("hotspot-autostart",text)){message("保存失败 · 请重试");return 1;}
        feature_page(7);
        message(next?"已保存 · 下次开机自动开启热点":"已保存 · 开机不再自动开启热点");
        return 1;
    }
    if(!strcmp(action,"hotspot-password-toggle")){
        /* The hotspot password switch is an SD preference, independent of the
         * HTTP Basic auth switch. It is applied when the AP next starts, so a
         * pending change must not be presented as the live pairing mode. */
        if(mfw_readonly){message("截图模式不保存设置");return 1;}
        if(child){message("上一个操作仍在执行");return 1;}
        int open=feature_saved_value("hotspot-open",0)==1;
        int next=open?0:1;
        char text[8];snprintf(text,sizeof text,"%d\n",next);
        if(!nx_ui_pref_write("hotspot-open",text)){message("保存失败 · 请重试");return 1;}
        feature_hotspot_password[0]=0;
        feature_wireless_qr_clear();
        int running=feature_hotspot_state[0]&&!strcmp(feature_hotspot_state,"on");
        feature_page(7);
        message(running?"已保存 · 重启热点后生效":
                next?"已保存 · 下次开启为开放网络":"已保存 · 下次开启需要密码");
        return 1;
    }
    if(!strcmp(action,"wifi-key-0")||!strcmp(action,"wifi-key-1")||!strcmp(action,"wifi-key-2")){
        /* Physical wireless-key binding. 0 restores the stock key; 1 opens the
         * connection page; 2 toggles the MOD hotspot. nx-remote-controller
         * re-reads the file on every SIGHUP-like poll; the write is atomic. */
        if(mfw_readonly){message("截图模式不保存设置");return 1;}
        int next=action[sizeof("wifi-key-")-1]-'0';
        char text[8];snprintf(text,sizeof text,"%d\n",next);
        if(!nx_ui_pref_write("wifi-key-bind",text)){message("保存失败 · 请重试");return 1;}
        feature_snapshot();
        feature_page(7);
        message(next?next==1?"已保存 · 机顶无线键打开连接界面":"已保存 · 机顶无线键一键开关热点":
                           "已保存 · 机顶无线键恢复原厂无线");
        return 1;
    }
    if(!strncmp(action,"panel-key-short-",16)||!strncmp(action,"panel-key-long-",15)||
       !strncmp(action,"panel-key-double-",17)||!strncmp(action,"panel-key-fn-long-",18)||
       !strncmp(action,"panel-key-menu-long-",20)){
        /* Only reached from the popup confirmation: MENU closes the popup in
         * feature_popup_close() and writes nothing. The suffix is the row
         * index the popup generated, never a token from the card. */
        if(mfw_readonly){message("截图模式不保存设置");return 1;}
        const char *name,*suffix;
        if(!strncmp(action,"panel-key-short-",16)){name=NX_SHORTCUT_SHORT_STATE;suffix=action+16;}
        else if(!strncmp(action,"panel-key-fn-long-",18)){name=NX_FEATURE_FN_LONG_STATE;suffix=action+18;}
        else if(!strncmp(action,"panel-key-menu-long-",20)){name=NX_FEATURE_MENU_LONG_STATE;suffix=action+20;}
        else if(!strncmp(action,"panel-key-long-",15)){name=NX_SHORTCUT_LONG_STATE;suffix=action+15;}
        else {name=NX_SHORTCUT_DOUBLE_STATE;suffix=action+17;}
        if(suffix[0]<'0'||suffix[0]>'9'||suffix[1])return 1;
        int row=suffix[0]-'0';
        if(!feature_shortcut_save(name,row)){message("保存失败");return 1;}
        feature_page(5);
        message("已保存");
        return 1;
    }
    if(!strcmp(action,"view-assist-all-off")){
        if(mfw_readonly){message("截图模式不保存设置");return 1;}
        if(child){message("上一个操作仍在执行");return 1;}
        static const char *const prefs[]={
            "view-mask","view-zebra","view-center","view-pip","view-ghost"};
        int failed=0;
        char notice[48]="";
        for(unsigned i=0;i<sizeof prefs/sizeof prefs[0];i++)
            if(!nx_ui_pref_write(prefs[i],"0\n"))failed++;
        if(failed){
            snprintf(notice,sizeof notice,
                     failed==(int)(sizeof prefs/sizeof prefs[0])?"全部关闭保存失败":"部分关闭保存失败");
            snprintf(feature_view_sync_notice,sizeof feature_view_sync_notice,"%s",notice);
        }else feature_view_sync_notice[0]=0;
        feature_page(13);
        for(int i=0;i<item_count;i++)
            if(!strcmp(items[i].command,"view-assist-all-off")){mfw_selected=i;break;}
        int synced=start_mfw_action("view-assist-sync");
        if(failed){
            char text[96];
            snprintf(text,sizeof text,"%s · %s",notice,
                     synced?"正在同步当前设置":"叠层未同步");
            message(text);
            if(!synced)feature_view_sync_notice[0]=0;
        }else if(synced)message("正在关闭全部辅助…");
        else{
            feature_view_sync_notice[0]=0;
            message("已保存 · 叠层未同步");
        }
        return 1;
    }
    if(!strncmp(action,"view-",5)&&action[5]){
        const char *pref=NULL;int max=1;
        if(!strncmp(action,"view-mask-",10)){pref="view-mask";max=2;}
        else if(!strncmp(action,"view-zebra-",11)){pref="view-zebra";max=2;}
        else if(!strncmp(action,"view-center-",12))pref="view-center";
        else if(!strncmp(action,"view-pip-",9))pref="view-pip";
        else if(!strncmp(action,"view-ghost-",11))pref="view-ghost";
        if(pref){
            if(mfw_readonly){message("截图模式不保存设置");return 1;}
            if(child){message("上一个操作仍在执行");return 1;}
            const char *suffix=action+strlen(pref)+1;
            if(suffix[0]<'0'||suffix[0]>'0'+max||suffix[1])return 1;
            char text[4];snprintf(text,sizeof text,"%c\n",suffix[0]);
            if(!nx_ui_pref_write(pref,text)){message("保存失败");return 1;}
            feature_view_sync_notice[0]=0;
            char row_action[32];
            snprintf(row_action,sizeof row_action,"%s-menu",pref);
            feature_page(13);
            for(int i=0;i<item_count;i++)
                if(!strcmp(items[i].command,row_action)){mfw_selected=i;break;}
            if(start_mfw_action("view-assist-sync"))message("正在同步叠层…");
            else message("已保存 · 叠层未同步");
            return 1;
        }
    }
    if(!strcmp(action,"hotspot-band-2g")||!strcmp(action,"hotspot-band-5g")||
       !strcmp(action,"hotspot-band-5g-ht40")){
        if(mfw_readonly){message("截图模式不保存设置");return 1;}
        if(child){message("上一个操作仍在执行");return 1;}
        if(start_mfw_action(action))message("正在保存 Wi-Fi 频段…");
        else message("操作未能启动");
        return 1;
    }
    if(!strcmp(action,"hotspot-probe-5g")){
        if(mfw_readonly){message("截图模式不执行操作");return 1;}
        if(child){message("上一个操作仍在执行");return 1;}
        if(start_mfw_action(action))message("正在检测 5G 硬件能力…");
        else message("操作未能启动");
        return 1;
    }
    if(!strcmp(action,"modules")){feature_page(8);start_mfw_action("status");return 1;}
    if(!strcmp(action,"unavailable")){message("当前不可用");return 1;}
    if(!strcmp(action,"pair-phone"))action="remote-auth-on";
    if(!strcmp(action,"remote-auth-on")||!strcmp(action,"remote-auth-off")||!strcmp(action,"remote-auth-key")) {
        if(mfw_readonly){message("截图模式不执行操作");return 1;}
        if(child){message("上一个操作仍在执行");return 1;}
        if(start_mfw_action(action))message("正在读取连接设置…");else message("操作未能启动");
        return 1;
    }
    /* Wireless toggles: one request at a time; the scripts themselves are
     * idempotent and serialize on a lock, so a second press while a child is
     * running is rejected here rather than queued. Telnet lives in the debug
     * menu (gui_debug.NX300M) and reaches the same scripts through the
     * standard panel-action path. */
    if(!strcmp(action,"hotspot-start")||!strcmp(action,"hotspot-stop")){
        if(mfw_readonly){message("截图模式不执行操作");return 1;}
        if(child){message("上一个操作仍在执行");return 1;}
        if(start_mfw_action(!strcmp(action,"hotspot-start")?"hotspot-toggle":"hotspot-stop"))
            message("正在切换热点…");
        else message("操作未能启动");
        return 1;
    }
    /* Firmware control toggles: the concrete request value comes from the
     * read-back bridge state, never from the label. */
    if(!strncmp(action,"fw-",3)) {
        if(mfw_readonly){message("截图模式不执行操作");return 1;}
        if(feature_popup_applying&&!feature_fw_loaded&&feature_x11_mode_ready&&
           !strncmp(action,"fw-mode-",8)&&action[8]&&!action[9]){
            for(int i=0;i<4;i++)if(action[8]==dial_mode_names[i][0]){
                mfw_dial_key=XK_F7+i;
                queue.close_requested=1;
                break;
            }
            return 1;
        }
        if(!strncmp(action,"fw-animation",12)) {
            /* The popup supplies the exact option ("fw-animation-0/1/2");
             * the bare row name is the legacy cycle fallback. Anything
             * else is junk the popup never generates: write nothing and
             * start nothing. atoi(action+12) would read "-1"/"-2" here. */
            char anim_request[32];
            if(!strcmp(action,"fw-animation-0")||!strcmp(action,"fw-animation-1")||
               !strcmp(action,"fw-animation-2"))
                snprintf(anim_request,sizeof anim_request,"%s",action);
            else if(!strcmp(action,"fw-animation")){
                int anim_next=feature_fw_loaded||feature_animation_ram_ready?
                    (feature_animation_mode<0?1:(feature_animation_mode+1)%3):
                    (feature_saved_animation+1)%3;
                if(anim_next<0||anim_next>2)anim_next=0;
                snprintf(anim_request,sizeof anim_request,"fw-animation-%d",anim_next);
            }else return 1;
            /* A confirmed different choice must not be swallowed by a
             * retry saved for the previous applied-but-unsaved value;
             * confirming the same value keeps the retry. */
            int anim_slot=mfw_fw_slot(action);
            if(anim_slot>=0&&mfw_fw_retry[anim_slot][0]&&
               strcmp(mfw_fw_retry[anim_slot],anim_request))mfw_fw_retry[anim_slot][0]=0;
        }
        /* The Auto ISO ceiling lives in the exposure module, not the firmware
         * control bridge; check the module that actually owns the action. */
        if(!strncmp(action,"fw-shutter-safe-",16)) {
            /* A confirmed different choice must not be swallowed by a
             * retry saved for the previous applied-but-unsaved value. */
            int safe_slot=mfw_fw_slot(action);
            if(safe_slot>=0&&mfw_fw_retry[safe_slot][0]&&
               strcmp(mfw_fw_retry[safe_slot],action))mfw_fw_retry[safe_slot][0]=0;
            if(!feature_shutter_safe_loaded&&!feature_shutter_safe_ram_ready){
                int sel=atoi(action+16);
                if(sel<0||sel>5)return 1;
                char text[32];snprintf(text,sizeof text,"%d\n",sel);
                if(nx_ui_pref_write("fw-shutter-safe",text)){feature_page(4);message("已保存，待生效");}
                else message("保存失败");
                return 1;
            }
        }
        else if(!strncmp(action,"fw-auto-iso-max-",16)) {
            int ceiling=atoi(action+16);
            char expected[40];
            snprintf(expected,sizeof expected,"fw-auto-iso-max-%d",ceiling);
            if((ceiling!=3200&&ceiling!=6400&&ceiling!=12800&&ceiling!=25600)||
               strcmp(action,expected))return 1;
            /* A confirmed different ceiling replaces any retry saved for
             * the previous applied-but-unsaved value instead of being
             * swallowed by it; confirming the same value keeps the retry. */
            int iso_slot=mfw_fw_slot(action);
            if(iso_slot>=0&&mfw_fw_retry[iso_slot][0]&&
               strcmp(mfw_fw_retry[iso_slot],action))mfw_fw_retry[iso_slot][0]=0;
            if(!feature_iso_loaded&&!feature_auto_iso_ram_ready){
                /* No live owner and no pure-MFW companions: keep the
                 * save-only behaviour, applied by the boot restore. */
                char text[32];snprintf(text,sizeof text,"%d\n",ceiling);
                int saved=nx_ui_pref_write("fw-auto-iso-max",text);
                if(saved&&ceiling!=6400)saved=nx_ui_pref_write("fw-auto-iso-lock","0\n");
                if(saved){feature_page(4);message("已保存，待生效");}
                else message("保存失败");
                return 1;
            }
            /* A live owner exists (preload bridge or the pure-MFW RAM
             * path): panel-actions runs auto-iso-control.sh, which
             * verifies the real read-back before saving the preference.
             * The start is asynchronous; the UI never waits on it. */
            if(child){message("上一个操作仍在执行");return 1;}
            if(start_mfw_action(action))message("正在设置 Auto ISO 上限…");
            else message("操作未能启动");
            return 1;
        }
        else if(!feature_fw_loaded&&!(feature_x11_mode_ready&&!strncmp(action,"fw-mode-lock",12))&&
                !(feature_animation_ram_ready&&!strncmp(action,"fw-animation",12))){
            /* The popup supplies the exact target value in the action suffix;
             * the prefix form ("fw-mode-lock" from the old in-place cycle) is
             * kept as a fallback so no caller loses its meaning. */
            const char *pref=NULL;int value=0;
            if(!strncmp(action,"fw-mode-lock",12)){
                pref="fw-mode-lock";
                value=!strcmp(action,"fw-mode-lock-on")?1:!strcmp(action,"fw-mode-lock-off")?0:!feature_saved_mode_lock;
            }
            else if(!strncmp(action,"fw-animation",12)){
                pref="fw-animation";
                /* Exact legal options only (junk was rejected above); the
                 * remaining value is fw-animation-0. */
                value=!strcmp(action,"fw-animation")?(feature_saved_animation+1)%3:
                       !strcmp(action,"fw-animation-1")?1:
                       !strcmp(action,"fw-animation-2")?2:0;
            }
            else if(!strcmp(action,"fw-auto-iso")){pref="fw-auto-iso-lock";value=feature_saved_iso_lock?0:6400;}
            else if(!strcmp(action,"fw-auto-iso-0")){pref="fw-auto-iso-lock";value=0;}
            else if(!strcmp(action,"fw-auto-iso-6400")){pref="fw-auto-iso-lock";value=6400;}
            if(pref){char text[32];snprintf(text,sizeof text,"%d\n",value);
                int page=mfw_preview;
                int saved=nx_ui_pref_write(pref,text);
                if(saved&&!strcmp(pref,"fw-auto-iso-lock")&&value==6400)saved=nx_ui_pref_write("fw-auto-iso-max",text);
                if(saved){feature_page(page);message("已保存，待生效");}
                else message("保存失败");
            }else message("固件控制模块未加载");
            return 1;
        }
        int retry_slot=mfw_fw_slot(action);
        if(retry_slot>=0&&mfw_fw_retry[retry_slot][0]) {
            start_mfw_action(mfw_fw_retry[retry_slot]);return 1;
        }
        if(!strncmp(action,"fw-mode-lock",12))
            start_mfw_action(!strcmp(action,"fw-mode-lock-on")?"fw-mode-lock-on":
                !strcmp(action,"fw-mode-lock-off")?"fw-mode-lock-off":
                feature_mode_locked==1?"fw-mode-lock-off":"fw-mode-lock-on");
        else if(!strncmp(action,"fw-animation",12)) {
            /* Explicit options pass through unchanged; only the bare
             * legacy row name cycles from the live read-back. */
            if(!strcmp(action,"fw-animation")){
                int next=feature_animation_mode<0?1:(feature_animation_mode+1)%3;
                if(next<0||next>2)next=0;
                char request[32];snprintf(request,sizeof request,"fw-animation-%d",next);
                start_mfw_action(request);
            }else start_mfw_action(action);
        }
        else if(!strcmp(action,"fw-auto-iso"))
            start_mfw_action(feature_iso_lock==6400?"fw-auto-iso-0":"fw-auto-iso-6400");
        else if(!strcmp(action,"fw-auto-iso-0")||!strcmp(action,"fw-auto-iso-6400"))
            start_mfw_action(action);
        else if(!strcmp(action,"fw-auto-iso-max-6400")||!strcmp(action,"fw-auto-iso-max-12800")||!strcmp(action,"fw-auto-iso-max-25600")||
                !strcmp(action,"fw-auto-iso-max-3200"))
            start_mfw_action(action);
        else if(!strncmp(action,"fw-shutter-safe-",16))
            start_mfw_action(action);
        else if(!strncmp(action,"fw-mode-",8)) {
            /* P/A/S/M carry their dial values; SMART/BULB/iFn/Wi-Fi keep their
             * physical positions and are never requested from this row. */
            if(!strcmp(action,"fw-mode")){
                if(feature_current_mode<0){message("模式未读回");return 1;}
                static const char *names[]={"P","A","S","M"};
                static const int values[]={2,3,4,5};
                int next=0;
                for(int i=0;i<4;i++)if(feature_current_mode==values[i])next=(i+1)%4;
                char request[32];snprintf(request,sizeof request,"fw-mode-%s",names[next]);
                start_mfw_action(request);
            }else start_mfw_action(action);
        }
        return 1;
    }
    if(!strncmp(action,"lens-",5)&&strncmp(action,"lens-focal",10)){
        char *end;long index=strtol(action+5,&end,10);int clear=!strcmp(action,"lens-clear");
        if(!clear&&(*end||index<0||index>=feature_lens_count))return 0;
        char value[128];if(clear)snprintf(value,sizeof value,"none 0\n");
        else snprintf(value,sizeof value,"%s %d\n",feature_lenses[index].id,feature_lenses[index].min);
        if(mfw_readonly){message("截图模式不保存设置");return 1;}
        if(nx_ui_pref_write("lens-choice",value)){feature_page(3);message("镜头记录已保存");}
        else message("镜头记录保存失败");
        return 1;
    }
    if(!strcmp(action,"lens-focal")||!strcmp(action,"lens-focal-m10")||!strcmp(action,"lens-focal-m1")||
       !strcmp(action,"lens-focal-p1")||!strcmp(action,"lens-focal-p10")){
        if(feature_lens_selected<0||mfw_readonly)return 1;
        struct nx_ui_lens *lens=&feature_lenses[feature_lens_selected];
        int step=!strcmp(action,"lens-focal")?1:
                 !strcmp(action,"lens-focal-m10")?-10:!strcmp(action,"lens-focal-m1")?-1:
                 !strcmp(action,"lens-focal-p1")?1:10;
        int next=feature_focal+step;
        if(next>lens->max)next=lens->max;
        if(next<lens->min)next=lens->min;
        char value[128];snprintf(value,sizeof value,"%s %d\n",lens->id,next);
        if(nx_ui_pref_write("lens-choice",value)){feature_page(3);message("焦距已保存");}else message("焦距保存失败");return 1;
    }
    return 0;
}
