/* Single-window feature navigation. Readiness is sampled on entry, not polled. */
#include "mode_dial_x11.h"
#include "settings_animation_status.h"
/* Custom key values, reader, defaults and token names are the dispatch
 * daemon's own; the settings page must not re-implement them. */
#include "remote/shortcut_actions.h"
struct nx_ui_lens {char id[64],label[128];int min,max;};
static struct nx_ui_lens feature_lenses[64];
static int feature_lens_count,feature_lens_selected=-1,feature_focal;
static int feature_fw_loaded,feature_iso_loaded,feature_preview_enabled,feature_mode_locked=-1;
static int feature_x11_mode_ready;
static int feature_animation_ram_ready;
static int feature_animation_mode=-1,feature_iso_lock=-1,feature_current_mode=-1;
static int feature_auto_iso_max;
/* Single-select popup. A settings row must never cycle its value on
 * one press. Keep the owning page and row while the choice floats above it;
 * only the confirmation changes the saved value. */
#define NX_FEATURE_POPUP_MAX 8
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
static char feature_hotspot_password[24],feature_remote_address[32];
static int feature_wifi_key_bind;
static void feature_wireless_credentials_snapshot(void) {
    if(mfw_preview!=7||strcmp(feature_hotspot_state,"on")!=0||
       !feature_hotspot_live_security_known||feature_hotspot_live_open)
        feature_hotspot_password[0]=0;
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
 * Custom key tap/hold/double bindings for the three single-token files the
 * dispatch daemon re-reads on every gesture:
 *   NX_SHORTCUT_SHORT_STATE   default NX_SHORTCUT_LUT   40-1199 ms tap, preview
 *   NX_SHORTCUT_LONG_STATE    default NX_SHORTCUT_MENU  1200-10000 ms hold
 *   NX_SHORTCUT_DOUBLE_STATE  default NX_SHORTCUT_NONE  second tap, off by default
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
static void feature_snapshot(void) {
    char path[NXUI_PATH],line[256];
    if(!mfw_services||mfw_preview!=7)feature_hotspot_password[0]=0;
    feature_saved_mode_lock=feature_saved_value("fw-mode-lock",0);
    if(feature_saved_mode_lock!=0&&feature_saved_mode_lock!=1)feature_saved_mode_lock=0;
    feature_saved_animation=feature_saved_value("fw-animation",0);
    if(feature_saved_animation<0||feature_saved_animation>2)feature_saved_animation=0;
    feature_saved_iso_lock=feature_saved_value("fw-auto-iso-lock",0);
    if(feature_saved_iso_lock!=0&&feature_saved_iso_lock!=6400)feature_saved_iso_lock=0;
    feature_shortcut_snapshot();
    feature_fw_loaded=feature_ready("nx300m-firmware-mod","/camera_firmware_mod.so");
    feature_iso_loaded=feature_ready("nx300m-exposure","/exposure_controls.so");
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
    snprintf(path,sizeof path,"%s/bin/mode_dial_x11.arm",root);
    feature_x11_mode_ready=access(path,X_OK)==0;
    if(feature_x11_mode_ready){
        int locked=nx_mode_dial_status(display);
        feature_x11_mode_ready=locked>=0;
        if(locked>=0)feature_mode_locked=locked;
    }
    snprintf(path,sizeof path,"%s/bin/settings_animation.arm",root);
    feature_animation_ram_ready=mfw_preview==5&&access(path,X_OK)==0;
    if(feature_animation_ram_ready){
        int mode=nx_animation_query(path);
        feature_animation_ram_ready=mode>=0;
        if(mode>=0)feature_animation_mode=mode;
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
    feature_saved_preview=feature_saved_value("lut-preview",0)==1;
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
    if(!strcmp(action,"fw-animation")){
        int mode=feature_animation_mode<0?feature_saved_animation:feature_animation_mode;
        feature_popup_begin(mfw_preview,row,mode<0?0:mode%3);
        feature_popup_add("原厂","fw-animation-0");
        feature_popup_add("瞬切","fw-animation-1");
        feature_popup_add("隐藏","fw-animation-2");
        return 1;
    }
    if(!strcmp(action,"fw-mode")){
        static const char *names[]={"P","A","S","M"};
        static const int values[]={2,3,4,5};
        int current=0;
        for(int i=0;i<4;i++)if(feature_current_mode==values[i])current=i;
        feature_popup_begin(mfw_preview,row,current);
        for(int i=0;i<4;i++){
            char label[16],command[16];
            snprintf(label,sizeof label,"%s 档",names[i]);
            snprintf(command,sizeof command,"fw-mode-%s",names[i]);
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
    if(!strncmp(action,"fw-auto-iso-max-",16)){
        static const int steps[]={3200,6400,12800,25600};
        int current=1;
        for(int i=0;i<4;i++)if(feature_auto_iso_max==steps[i])current=i;
        feature_popup_begin(mfw_preview,row,current);
        for(int i=0;i<4;i++){
            char label[32],command[40];
            snprintf(label,sizeof label,"%d",steps[i]);
            snprintf(command,sizeof command,"fw-auto-iso-max-%d",steps[i]);
            feature_popup_add(label,command);
        }
        return 1;
    }
    if(!strcmp(action,"lens-select")){
        feature_popup_begin(mfw_preview,row,feature_lens_selected<0?0:feature_lens_selected);
        for(int i=0;i<feature_lens_count&&i<NX_FEATURE_POPUP_MAX;i++){
            char command[32];snprintf(command,sizeof command,"lens-%d",i);
            feature_popup_add(feature_lenses[i].label,command);
        }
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
        feature_popup_add("关","remote-auth-off");
        feature_popup_add("开","remote-auth-on");
        return 1;
    }
    if(!strcmp(action,"panel-key-short")||!strcmp(action,"panel-key-long")||
       !strcmp(action,"panel-key-double")){
        int current=!strcmp(action,"panel-key-short")?feature_shortcut_short:
                    !strcmp(action,"panel-key-long")?feature_shortcut_long:feature_shortcut_double;
        int row=feature_shortcut_row(current);
        /* One shared option list for all three gestures. A stored value this
         * page does not offer (mode) marks no row: the popup starts on the
         * first row it can actually write, while the row value keeps
         * reporting the pending state. */
        feature_popup_begin(mfw_preview,row,row>=0?row:0);
        if(row<0)feature_popup_current=-1;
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
static void feature_page(int page_id) {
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
        feature_add("记录焦距","lens-focal",feature_lens_selected<0?"先选择镜头":value,feature_lens_selected>=0&&feature_lenses[feature_lens_selected].max>feature_lenses[feature_lens_selected].min);
    }else if(page_id==4){
        int limit=feature_iso_lock<0?feature_saved_iso_lock:feature_iso_lock;
        feature_add("Auto ISO 6400 上限锁定","fw-auto-iso",limit==6400?"开":"关",1);
        snprintf(value,sizeof value,"%d",feature_auto_iso_max?feature_auto_iso_max:3200);
        feature_add("Auto ISO 扩展上限","fw-auto-iso-max",value,1);
    }else if(page_id==5){
        int locked=feature_mode_locked<0?feature_saved_mode_lock:feature_mode_locked;
        int animation=feature_animation_mode<0?feature_saved_animation:feature_animation_mode;
        feature_add("模式拨盘锁定","fw-mode-lock",locked==1?"开":"关",1);
        feature_add("切档动画","fw-animation",animation==1?"瞬切":animation==2?"隐藏":"原厂",1);
        feature_add("软件切档","fw-mode",
            feature_fw_loaded&&feature_current_mode>=0?feature_mode_name(feature_current_mode):"未加载",
            feature_fw_loaded&&feature_current_mode>=0);
        if(feature_nxmod_candidate()){
            int autostart=feature_saved_value("nxmod-autostart",1)!=0;
            feature_add("开机自动启用 MOD",
                autostart?"nxmod-autostart-on":"nxmod-autostart-off",
                autostart?"开":"关",1);
        }else{
            char flag[NXUI_PATH];snprintf(flag,sizeof flag,"%s/DISABLED",nx_ui_data_root());
            feature_add("开机自动启用 MOD",access(flag,F_OK)?"disable-autostart":"enable-autostart",access(flag,F_OK)?"开":"关",1);
        }
        snprintf(value,sizeof value,"%d fps",feature_saved_fps);
        feature_add("LUT 取景帧率","lut-fps-menu",value,1);
        feature_add("LUT 界面布局","lut-hud-layout",
            feature_saved_layout==0?"全屏":feature_saved_layout==1?"悬浮":"全屏轮播",1);
        if(feature_saved_layout==1){
            feature_add("悬浮界面主题","lut-hud-theme",feature_hud_theme_names[feature_hud_theme],1);
            if(feature_hud_theme){
                feature_add("轮播动效","lut-hud-motion",feature_hud_motion?"开":"关",1);
                feature_add("卡片自动收起","lut-hud-auto-hide",feature_hud_auto_hide?"开":"关",1);
            }
            feature_add("仅面板内预览","lut-panel-preview",feature_panel_preview?"开":"关",1);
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
        feature_add("系统调试与状态","debug","",1);
    }else if(page_id==6){
        feature_add("不记录手动镜头","lens-clear",feature_lens_selected<0?"当前":"",1);
        for(int i=0;i<feature_lens_count;i++){char action[80];snprintf(action,sizeof action,"lens-%d",i);
            feature_add(feature_lenses[i].label,action,i==feature_lens_selected?"当前":"",1);}
        mfw_selected=feature_lens_selected+1;
    }else if(page_id==7){
        /* Left menu = real actions; the right side is a persistent pairing
         * card drawn by nxui_feature_draw.h. Rows stay in this order because
         * the VM probe drives them by position. */
        feature_wireless_snapshot();feature_wireless_credentials_snapshot();
        int hotspot_on=feature_hotspot_state[0]&&!strcmp(feature_hotspot_state,"on");
        int hotspot_busy=!strncmp(feature_hotspot_state,"starting",8)||!strcmp(feature_hotspot_state,"stopping");
        feature_add(hotspot_on?"关闭 MOD 热点":hotspot_busy?"热点切换中":"开启 MOD 热点",
            hotspot_on?"hotspot-stop":hotspot_busy?"unavailable":"hotspot-start","",!hotspot_busy);
        if(hotspot_on)
            feature_add("显示热点密码","hotspot-credentials","",1);
        else
            feature_add("显示热点密码","unavailable","",0);
        /* Saved AP security. The write goes straight to the SD preference
         * because the panel action whitelist is not part of this change; the
         * hotspot script applies it on the next start. */
        feature_add("热点密码","hotspot-password-toggle",
            feature_hotspot_open?"关 · 开放网络":"开",1);
        feature_add("网络信息","network-info","",1);
        /* 连接鉴权 state combines the persisted flag with the runtime's own
         * publication (.state/remote-auth.status = on/off/failed, rewritten by
         * the daemon after every load and reload). A flag the daemon has not
         * confirmed shows 待确认 instead of pretending the toggle already
         * applies — e.g. the service is down or the fsync was unconfirmed.
         * Damaged or non-regular files show 配置异常: the daemon fails closed
         * and rejects outside connections until the config is repaired. */
        char auth_path[NXUI_PATH],auth_status_path[NXUI_PATH];
        snprintf(auth_path,sizeof auth_path,"%s/.state/remote-auth.enabled",nx_ui_data_root());
        snprintf(auth_status_path,sizeof auth_status_path,"%s/.state/remote-auth.status",nx_ui_data_root());
        char auth_mode[8]="0\n",auth_status[16]="";
        int auth_bad=0,auth_saved_on=0;
        extern int __fxstat(int,int,struct stat *);   /* glibc 2.13 strict-c99: fstat has no plain symbol */
        int auth_fd=open(auth_path,O_RDONLY|O_NOFOLLOW|O_CLOEXEC);
        if(auth_fd>=0){
            struct stat auth_st;
            ssize_t auth_n=-1;
            if(!__fxstat(3,auth_fd,&auth_st)&&S_ISREG(auth_st.st_mode)&&auth_st.st_size>0&&auth_st.st_size<(off_t)sizeof auth_mode)
                auth_n=read(auth_fd,auth_mode,sizeof auth_mode-1);
            if(auth_n>0){auth_mode[auth_n]=0;
                if(!strcmp(auth_mode,"1\n"))auth_saved_on=1;
                else if(strcmp(auth_mode,"0\n"))auth_bad=1;
            }else{auth_bad=1;strcpy(auth_mode,"0\n");}
            close(auth_fd);
        }else if(errno!=ENOENT)auth_bad=1;
        auth_fd=open(auth_status_path,O_RDONLY|O_NOFOLLOW|O_CLOEXEC);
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
            auth_saved_on?auth_confirmed?"开":"开 · 待确认":
            open_network?"关 · 建议开启":
            auth_confirmed?"关 · 兼容旧版":"关 · 待确认";
        const char *auth_action=(auth_saved_on||auth_bad)?"remote-auth-off":"remote-auth-on";
        feature_add("连接鉴权",auth_action,auth_value,1);
        if(auth_saved_on&&!auth_bad&&!auth_runtime_failed)
            feature_add("显示连接密钥","remote-auth-key","",1);
        /* Boot-time hotspot opt-in. Kept last so the existing toggle/password
         * row positions stay stable for the panel tests. The service reads the
         * same preference after its HTTP listener is ready; the hotspot script
         * still refuses to take a radio already owned by the stock RVF. */
        {int autostart=feature_saved_value("hotspot-autostart",0);
         feature_add("开机开启热点","hotspot-autostart",autostart?"开":"关",1);}
        feature_add("机顶无线键绑定","wifi-key-bind",
            feature_wifi_key_bind==1?"打开连接页":
            feature_wifi_key_bind==2?"开关热点":"原厂无线",1);
        /* 5 GHz is an experimental speed-up path; the value names the band the
         * AP really uses, including the honest 2.4 GHz fallback state. */
        {int band=feature_hotspot_band(),fallback=feature_hotspot_fallback();
         int active=feature_hotspot_active_band();
         const char *band_text=fallback?"5G 不可用→2.4G":
             active>=0&&active!=band?(band==1?"5G · 待重启":
                 band==2?"5G 40M · 待重启":"2.4G · 待重启"):
             band==1?"5 GHz (149)":band==2?"5 GHz 40MHz":"2.4 GHz";
         feature_add("Wi-Fi 频段","hotspot-band",band_text,1);}
        feature_add("检测 5G 硬件能力","hotspot-probe-5g","",1);
    }else if(page_id==8){
        feature_add("刷新状态","status","读取一次",1);
    }else if(page_id==9){
        feature_add("镜头标注","unavailable",feature_lens_selected<0?"未记录":feature_lenses[feature_lens_selected].label,0);
        feature_add("保存范围","unavailable","仅记录预设和焦距",0);
    }
    resize_panel();dirty=1;
}
static int feature_action(const char *action) {
    if(!strcmp(action,"lenses")){feature_page(3);return 1;}
    if(!strcmp(action,"exposure")){feature_page(4);return 1;}
    if(!strcmp(action,"settings")){feature_page(5);return 1;}
    /* A configurable row opens the right-side single-select popup. It never
     * cycles the value in place and never swaps the whole page. The
     * applying guard lets a confirmed option with the same spelling as its
     * row reach the real panel action below instead of reopening the popup. */
    if(!feature_popup_applying&&
       (!strcmp(action,"disable-autostart")||!strcmp(action,"enable-autostart")||
        !strcmp(action,"nxmod-autostart-on")||!strcmp(action,"nxmod-autostart-off"))){
        if(feature_popup_open_for(action,mfw_selected))return 1;
    }
    if(!strcmp(action,"lut-fps-menu")||!strcmp(action,"lut-hud-layout")||!strcmp(action,"lut-hud-motion")||
       !strcmp(action,"lut-hud-theme")||!strcmp(action,"lut-hud-auto-hide")||!strcmp(action,"lut-panel-preview")||
       !strcmp(action,"lut-reference-sample")||
       !strcmp(action,"fw-mode-lock")||!strcmp(action,"fw-animation")||
       !strcmp(action,"fw-mode")||!strcmp(action,"fw-auto-iso")||
       !strcmp(action,"fw-auto-iso-max")||!strncmp(action,"fw-auto-iso-max-",16)||
       !strcmp(action,"lens-select")||!strcmp(action,"lens-focal")||
       !strcmp(action,"hotspot-autostart")||!strcmp(action,"hotspot-band")||
       !strcmp(action,"remote-auth-on")||!strcmp(action,"remote-auth-off")||
       !strcmp(action,"wifi-key-bind")||
       !strcmp(action,"panel-key-short")||!strcmp(action,"panel-key-long")||
       !strcmp(action,"panel-key-double")){
        if(feature_popup_open_for(action,mfw_selected))return 1;
    }
    if(!strcmp(action,"disable-autostart")||!strcmp(action,"enable-autostart")||
       !strcmp(action,"nxmod-autostart-on")||!strcmp(action,"nxmod-autostart-off")){
        if(mfw_readonly){message("截图模式不执行操作");return 1;}
        if(!start_mfw_action(action))message("操作未能启动");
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
       !strncmp(action,"panel-key-double-",17)){
        /* Only reached from the popup confirmation: MENU closes the popup in
         * feature_popup_close() and writes nothing. The suffix is the row
         * index the popup generated, never a token from the card. */
        if(mfw_readonly){message("截图模式不保存设置");return 1;}
        const char *name,*suffix;
        if(!strncmp(action,"panel-key-short-",16)){name=NX_SHORTCUT_SHORT_STATE;suffix=action+16;}
        else if(!strncmp(action,"panel-key-long-",15)){name=NX_SHORTCUT_LONG_STATE;suffix=action+15;}
        else {name=NX_SHORTCUT_DOUBLE_STATE;suffix=action+17;}
        if(suffix[0]<'0'||suffix[0]>'9'||suffix[1])return 1;
        int row=suffix[0]-'0';
        if(!feature_shortcut_save(name,row)){message("保存失败");return 1;}
        feature_page(5);
        message("已保存");
        return 1;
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
    if(!strcmp(action,"hotspot-start")||!strcmp(action,"hotspot-stop")||
       !strcmp(action,"hotspot-credentials")){
        if(mfw_readonly){message("截图模式不执行操作");return 1;}
        if(child){message("上一个操作仍在执行");return 1;}
        const char *panel_action=!strcmp(action,"hotspot-start")?"hotspot-toggle":
            !strcmp(action,"hotspot-stop")?"hotspot-stop":"hotspot-credentials";
        if(start_mfw_action(panel_action))message(!strcmp(action,"hotspot-credentials")?"正在读取热点密码…":"正在切换热点…");
        else message("操作未能启动");
        return 1;
    }
    /* Firmware control toggles: the concrete request value comes from the
     * read-back bridge state, never from the label. */
    if(!strncmp(action,"fw-",3)) {
        if(mfw_readonly){message("截图模式不执行操作");return 1;}
        /* The Auto ISO ceiling lives in the exposure module, not the firmware
         * control bridge; check the module that actually owns the action. */
        if(!strncmp(action,"fw-auto-iso-max-",16)) {
            if(!feature_iso_loaded){
                int ceiling=atoi(action+16);
                if(ceiling!=3200&&ceiling!=6400&&ceiling!=12800&&ceiling!=25600)return 1;
                char text[32];snprintf(text,sizeof text,"%d\n",ceiling);
                int saved=nx_ui_pref_write("fw-auto-iso-max",text);
                if(saved&&ceiling!=6400)saved=nx_ui_pref_write("fw-auto-iso-lock","0\n");
                if(saved){feature_page(4);message("已保存，待生效");}
                else message("保存失败");
                return 1;
            }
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
                value=!strcmp(action,"fw-animation")?(feature_saved_animation+1)%3:atoi(action+12);
                if(value<0||value>2)value=0;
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
            int next=!strcmp(action,"fw-animation")?
                (feature_animation_mode<0?1:(feature_animation_mode+1)%3):atoi(action+12);
            if(next<0||next>2)next=0;
            char request[32];snprintf(request,sizeof request,"fw-animation-%d",next);
            start_mfw_action(request);
        }
        else if(!strcmp(action,"fw-auto-iso"))
            start_mfw_action(feature_iso_lock==6400?"fw-auto-iso-0":"fw-auto-iso-6400");
        else if(!strcmp(action,"fw-auto-iso-0")||!strcmp(action,"fw-auto-iso-6400"))
            start_mfw_action(action);
        else if(!strcmp(action,"fw-auto-iso-max-6400")||!strcmp(action,"fw-auto-iso-max-12800")||!strcmp(action,"fw-auto-iso-max-25600")||
                !strcmp(action,"fw-auto-iso-max-3200"))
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
    if(!strncmp(action,"lens-",5)&&strcmp(action,"lens-focal")){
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
