static size_t feature_wifi_escape(const char *src,char *dst,size_t cap) {
    size_t j=0;
    if(!src||!cap)return 0;
    for(size_t i=0;src[i]&&j+2<cap;i++){
        char ch=src[i];
        if(ch=='\\'||ch==';'||ch==','||ch=='"'||ch==':')dst[j++]='\\';
        dst[j++]=ch;
    }
    dst[j]=0;
    return j;
}

/* Overwrite a buffer that held the pairing password. A plain memset on a local
 * whose lifetime ends right there can be dropped by the optimizer, so the wipe
 * goes through a volatile pointer and stays in the binary. */
static void feature_wifi_wipe(void *buf,size_t len) {
    volatile unsigned char *p=(volatile unsigned char *)buf;
    while(len--)*p++=0;
}

/* Show the pairing address without assuming one fixed scheme. The panel builds
 * "http://<address>:8781", but the same caption must not mangle a value that
 * already differs (empty, bare host, or another scheme). */
static const char *feature_wireless_display_address(const char *value) {
    static const char http[]="http://";
    if(!value||!*value)return NULL;
    if(!strncmp(value,http,sizeof http-1))return value+(sizeof http-1);
    return value;
}

/* The credential QR is encoded once per credential pair, not once per paint.
 * Only the module bitmap and a short fingerprint are cached; the Wi-Fi payload
 * (which contains the password) is never kept here. The password itself stays
 * in the RAM buffer owned by nxui_feature_pages.h and is cleared when page 7
 * closes or the hotspot stops. */
static struct {
    int valid;
    int failed;
    uint64_t key;
    struct nx_qr qr;
} feature_wireless_qr_cache;

static void feature_wireless_qr_clear(void) {
    if(feature_wireless_qr_cache.valid||feature_wireless_qr_cache.failed||
       feature_wireless_qr_cache.key){
        memset(&feature_wireless_qr_cache,0,sizeof feature_wireless_qr_cache);
    }
}

static uint64_t feature_wireless_qr_key(const char *ssid,const char *pass,int open) {
    uint64_t h=1469598103934665603ULL;
    const char *parts[3]={ssid,pass?pass:"",feature_auth_key};
    for(int p=0;p<3;p++){
        for(const unsigned char *s=(const unsigned char *)parts[p];*s;s++){
            h^=(uint64_t)(*s);
            h*=1099511628211ULL;
        }
        h^=0xffu;
        h*=1099511628211ULL;
    }
    h^=(uint64_t)(open?1:2);
    h*=1099511628211ULL;
    return h;
}

static const struct nx_qr *feature_wireless_qr_get(const char *ssid,const char *pass,int open) {
    if(!ssid||!*ssid||(!open&&(!pass||!*pass))){feature_wireless_qr_clear();return NULL;}
    uint64_t key=feature_wireless_qr_key(ssid,pass,open);
    if(feature_wireless_qr_cache.key==key){
        if(feature_wireless_qr_cache.valid)return &feature_wireless_qr_cache.qr;
        if(feature_wireless_qr_cache.failed)return NULL;
    }
    feature_wireless_qr_clear();
    char esc_ssid[140],esc_pass[140],payload[300];
    feature_wifi_escape(ssid,esc_ssid,sizeof esc_ssid);
    if(open)esc_pass[0]=0;
    else feature_wifi_escape(pass,esc_pass,sizeof esc_pass);
    int len=open?
        snprintf(payload,sizeof payload,"WIFI:T:nopass;S:%s;;",esc_ssid):
        snprintf(payload,sizeof payload,"WIFI:T:WPA;S:%s;P:%s;;",esc_ssid,esc_pass);
    if(feature_auth_key[0]&&len>1&&len<(int)sizeof payload){
        len-=1;
        len+=snprintf(payload+len,sizeof payload-len,"K:%s;;",feature_auth_key);
    }
    if(len<=0||len>=(int)sizeof payload){
        feature_wireless_qr_cache.key=key;
        feature_wireless_qr_cache.failed=1;
        feature_wifi_wipe(esc_pass,sizeof esc_pass);
        feature_wifi_wipe(payload,sizeof payload);
        return NULL;
    }
    struct nx_qr qr={0};
    if(!nx_qr_encode(payload,&qr)){
        feature_wireless_qr_cache.key=key;
        feature_wireless_qr_cache.failed=1;
        feature_wifi_wipe(esc_pass,sizeof esc_pass);
        feature_wifi_wipe(payload,sizeof payload);
        return NULL;
    }
    feature_wireless_qr_cache.valid=1;
    feature_wireless_qr_cache.key=key;
    feature_wireless_qr_cache.qr=qr;
    feature_wifi_wipe(esc_pass,sizeof esc_pass);
    feature_wifi_wipe(payload,sizeof payload);
    return &feature_wireless_qr_cache.qr;
}

enum {
    FEATURE_WIRELESS_OFF=0,
    FEATURE_WIRELESS_STARTING,
    FEATURE_WIRELESS_ON,
    FEATURE_WIRELESS_STOPPING,
    FEATURE_WIRELESS_FAILED,
    FEATURE_WIRELESS_UNKNOWN
};

static int feature_wireless_state_kind(const char *state) {
    if(!state||!*state||!strcmp(state,"off"))return FEATURE_WIRELESS_OFF;
    if(!strncmp(state,"starting",8))return FEATURE_WIRELESS_STARTING;
    if(!strcmp(state,"on"))return FEATURE_WIRELESS_ON;
    if(!strcmp(state,"stopping"))return FEATURE_WIRELESS_STOPPING;
    if(!strncmp(state,"failed",6))return FEATURE_WIRELESS_FAILED;
    return FEATURE_WIRELESS_UNKNOWN;
}

static void feature_wireless_failure_text(const char *state,char *dst,size_t cap) {
    const char *p=strchr(state,':');
    p=p?p+1:"";
    if(!strncmp(p,"conflict:",9)){
        const char *who=p+9;
        if(*who)snprintf(dst,cap,"原厂无线正在占用网卡（%.*s）",24,who);
        else snprintf(dst,cap,"原厂无线正在占用网卡");
    }else if(!strncmp(p,"no-driver",9)||!strncmp(p,"load-driver",11)){
        snprintf(dst,cap,"无线驱动未能加载");
    }else if(!strncmp(p,"no-interface",12)){
        snprintf(dst,cap,"无线网卡未出现");
    }else if(!strncmp(p,"worker-dead",11)){
        snprintf(dst,cap,"热点进程已退出");
    }else if(!strncmp(p,"address-lost",12)||!strncmp(p,"address",7)){
        snprintf(dst,cap,"相机热点地址未建立");
    }else if(!strncmp(p,"hostapd",7)){
        snprintf(dst,cap,"热点服务未能启动");
    }else if(!strncmp(p,"udhcpd",6)){
        snprintf(dst,cap,"手机地址分配服务未能启动");
    }else if(!strncmp(p,"no-hostapd",10)||!strncmp(p,"no-udhcpd",9)){
        snprintf(dst,cap,"系统缺少热点组件");
    }else if(!strncmp(p,"password-length",15)){
        snprintf(dst,cap,"热点密码长度异常");
    }else if(!strncmp(p,"busy",4)||!strncmp(p,"lock",4)){
        snprintf(dst,cap,"另一个热点操作仍在进行");
    }else if(!strncmp(p,"runtime-dir",11)){
        snprintf(dst,cap,"热点运行目录不可用");
    }else if(*p){
        snprintf(dst,cap,"热点未能开启（%.*s）",24,p);
    }else{
        snprintf(dst,cap,"热点未能开启");
    }
}

static const char *feature_wireless_failure_hint(const char *state) {
    const char *p=strchr(state,':');
    p=p?p+1:"";
    if(!strncmp(p,"conflict",8)||!strncmp(p,"hostapd",7))
        return "先关闭原厂无线，再点左侧「开启 MOD 热点」重试";
    if(!strncmp(p,"no-driver",9)||!strncmp(p,"load-driver",11)||
       !strncmp(p,"no-interface",12))
        return "重启相机后，再点左侧「开启 MOD 热点」重试";
    if(!strncmp(p,"password-length",15))
        return "重新开启热点生成新密码，再重试";
    return "点左侧「开启 MOD 热点」重试";
}

static void feature_wireless_caption(float x,float y,float w,const char *text,
                                     struct nk_color color) {
    const struct nk_user_font *main_font=ctx->style.font;
    const struct nk_user_font *small=panel_hint_font();
    if(!small)small=main_font;
    nk_style_set_font(ctx,small);
    lut_place(x,y,w,22);
    nk_label_colored(ctx,text,NK_TEXT_LEFT,color);
    nk_style_set_font(ctx,main_font);
}

static void feature_wireless_wrap(float x,float y,float w,float h,const char *text,
                                  struct nk_color color) {
    const struct nk_user_font *main_font=ctx->style.font;
    const struct nk_user_font *small=panel_hint_font();
    if(!small)small=main_font;
    nk_style_set_font(ctx,small);
    lut_place(x,y,w,h);
    nk_label_colored_wrap(ctx,text,color);
    nk_style_set_font(ctx,main_font);
}

/* Five-module quiet zone on every side and one rectangle per run of black
 * modules. That keeps the code scannable without issuing one draw command per
 * module; module edges stay on whole pixels. */
static void feature_wireless_draw_qr(struct nk_command_buffer *canvas,
                                     const struct nx_qr *qr,float x,float y,
                                     float target) {
    const int quiet=5;
    int mod_px=(int)(target/(float)(qr->size+quiet*2));
    if(mod_px<1)return;
    float box=(float)((qr->size+quiet*2)*mod_px);
    float qx=x+(target-box)/2.0f;
    float qy=y+(target-box)/2.0f;
    qx=(float)(int)qx;
    qy=(float)(int)qy;
    nk_fill_rect(canvas,nk_layout_space_rect_to_screen(ctx,nk_rect(qx,qy,box,box)),
                 2,nk_rgb(255,255,255));
    for(int r=0;r<qr->size;r++){
        int c=0;
        while(c<qr->size){
            while(c<qr->size&&!qr->modules[r*qr->size+c])c++;
            int start=c;
            while(c<qr->size&&qr->modules[r*qr->size+c])c++;
            if(c>start){
                nk_fill_rect(canvas,nk_layout_space_rect_to_screen(ctx,
                    nk_rect(qx+(float)((quiet+start)*mod_px),
                            qy+(float)((quiet+r)*mod_px),
                            (float)((c-start)*mod_px),(float)mod_px)),
                    0,nk_rgb(0,0,0));
            }
        }
    }
}

static void feature_draw_wireless_card(void) {
    struct nk_command_buffer *canvas=nk_window_get_canvas(ctx);
    const float x=440.0f,w=(float)width-28.0f-x;
    if(w<240.0f)return;
    struct nk_rect frame=nk_layout_space_rect_to_screen(ctx,nk_rect(x,60,w,360));
    nk_fill_rect(canvas,frame,4,nk_rgb(27,32,39));
    nk_stroke_rect(canvas,frame,4,1,nk_rgb(62,73,88));

    int kind=feature_wireless_state_kind(feature_hotspot_state);
    if(child&&!strcmp(mfw_child_action,"hotspot-toggle"))kind=FEATURE_WIRELESS_STARTING;
    if(child&&!strcmp(mfw_child_action,"hotspot-stop"))kind=FEATURE_WIRELESS_STOPPING;
    static const char *titles[]={"热点未开启","正在开启热点","热点已开启",
        "正在关闭热点","热点启动失败","热点状态未知"};
    const struct nk_color soft=nk_rgb(164,179,196),white=nk_rgb(228,236,246);
    if(feature_auth_key[0]&&(mfw_selected<0||mfw_selected>=item_count||
       strcmp(items[mfw_selected].command,"remote-auth-key"))){
        memset(feature_auth_key,0,sizeof feature_auth_key);
        feature_wireless_qr_clear();
    }
    const int open=feature_hotspot_live_open;
    const struct nx_qr *qr=NULL;
    if(kind==FEATURE_WIRELESS_ON&&feature_hotspot_live_security_known)
        qr=feature_wireless_qr_get(feature_hotspot_ssid,feature_hotspot_password,open);
    else feature_wireless_qr_clear();
    if(feature_auth_key[0]){
        lut_place(x+12,68,w-24,28);
        nk_label_colored(ctx,qr?"NXConnect 扫码配对":"连接密钥",NK_TEXT_CENTERED,white);
        if(qr)feature_wireless_draw_qr(canvas,qr,x+(w-235.0f)/2.0f,96.0f,235.0f);
        lut_place(x+12,qr?350:210,w-24,36);
        nk_label_colored(ctx,feature_auth_key,NK_TEXT_CENTERED,white);
        return;
    }
    struct nk_color state_color=kind==FEATURE_WIRELESS_ON?nk_rgb(150,232,186):
        kind==FEATURE_WIRELESS_FAILED?nk_rgb(240,150,140):soft;
    nk_fill_rect(canvas,nk_layout_space_rect_to_screen(ctx,nk_rect(x,60,w,4)),2,state_color);
    lut_place(x+14,68,w-28,28);
    nk_label_colored(ctx,qr?(open?"扫码连接开放网络":"扫码连接 Wi-Fi"):titles[kind],
                     NK_TEXT_CENTERED,state_color);

    if(kind==FEATURE_WIRELESS_FAILED){
        char reason[128];
        feature_wireless_failure_text(feature_hotspot_state,reason,sizeof reason);
        feature_wireless_wrap(x+16,110,w-32,62,reason,white);
        feature_wireless_wrap(x+16,186,w-32,72,feature_wireless_failure_hint(feature_hotspot_state),soft);
        return;
    }
    if(kind!=FEATURE_WIRELESS_ON){
        const char *guide=kind==FEATURE_WIRELESS_STARTING?"正在启动无线热点，通常需 2–3 秒…":
            kind==FEATURE_WIRELESS_STOPPING?"正在关闭无线热点，请稍候…":
            "开启热点后，此处将显示 Wi-Fi 二维码与连接信息。";
        feature_wireless_wrap(x+18,188,w-36,72,guide,soft);
        return;
    }

    float detail_y=qr?339.0f:112.0f;
    if(qr){
        feature_wireless_draw_qr(canvas,qr,x+(w-235.0f)/2.0f,96.0f,235.0f);
        nk_fill_rect(canvas,nk_layout_space_rect_to_screen(ctx,nk_rect(x+16,333,w-32,1)),0,nk_rgba(255,255,255,18));
    }else if(open){
        feature_wireless_wrap(x+16,218,w-32,60,"二维码未生成；这是开放网络，无需密码。",white);
    }else if(feature_hotspot_password[0]){
        feature_wireless_wrap(x+16,218,w-32,60,"二维码未生成，请用密码连接 Wi-Fi。",white);
    }else{
        feature_wireless_wrap(x+16,218,w-32,58,"未读到热点密码，请重新开启热点。",white);
    }
    const char *labels[]={"网络","密码","App 地址"};
    const char *remote=feature_wireless_display_address(feature_remote_address);
    const char *values[]={feature_hotspot_ssid[0]?feature_hotspot_ssid:"未读到名称",
        open?"开放网络（无密码）":feature_hotspot_password[0]?feature_hotspot_password:"未显示",
        remote?remote:"未读到地址"};
    for(int i=0;i<3;i++){
        float y=detail_y+i*27;
        feature_wireless_caption(x+14,y,92,labels[i],soft);
        feature_wireless_caption(x+108,y,w-122,values[i],i==2?nk_rgb(198,212,226):white);
    }
}

/* Draw above the existing list without changing its columns or scroll position. */
static void feature_draw_popup(void) {
    if(!feature_popup_open||!feature_popup_count)return;
    struct nk_command_buffer *canvas=nk_window_get_canvas(ctx);
    const float w=312,header_h=44,row_h=48;
    const float x=(float)width-28-w;
    int count=NK_MIN(5,feature_popup_count);
    int first=NK_CLAMP(0,feature_popup_selected-2,feature_popup_count-count);
    float h=header_h+row_h*count+8;
    float top=((float)height-16-h)/2;
    struct nk_rect frame=nk_layout_space_rect_to_screen(ctx,nk_rect(x,top,w,h));
    struct nk_rect shadow=frame;
    shadow.x+=4;shadow.y+=5;
    nk_fill_rect(canvas,shadow,5,nk_rgb(12,16,22));
    nk_fill_rect(canvas,frame,4,nk_rgb(207,216,227));
    nk_fill_rect(canvas,nk_layout_space_rect_to_screen(ctx,nk_rect(x,top,w,header_h)),4,nk_rgb(53,64,78));
    lut_place(x+16,top+6,w-32,32);
    nk_label_colored(ctx,feature_popup_row>=0&&feature_popup_row<item_count?
        items[feature_popup_row].label:"选择",NK_TEXT_LEFT,nk_rgb(210,222,236));
    struct nk_style_button saved_button=ctx->style.button;
    ctx->style.button.normal=nk_style_item_color(nk_rgb(230,236,243));
    ctx->style.button.hover=nk_style_item_color(nk_rgb(200,220,239));
    for(int row=0;row<count;row++){
        int i=first+row;
        float ry=top+header_h+row*row_h;
        int chosen=i==feature_popup_selected;
        lut_place(x+8,ry+2,w-16,row_h-4);
        if(lut_button("",chosen)){
            feature_popup_selected=i;
            dirty=1;
        }
        lut_place(x+20,ry+2,w-64,row_h-4);
        nk_label_colored(ctx,feature_popup_labels[i],NK_TEXT_LEFT,
            chosen?nk_rgb(247,251,255):nk_rgb(29,40,54));
        if(i==feature_popup_current){
            struct nk_rect mark=nk_layout_space_rect_to_screen(ctx,nk_rect(x+w-34,ry+row_h/2,14,0));
            struct nk_color ink=chosen?nk_rgb(229,253,239):nk_rgb(34,111,70);
            nk_stroke_line(canvas,mark.x,mark.y,mark.x+4,mark.y+4,3,ink);
            nk_stroke_line(canvas,mark.x+4,mark.y+4,mark.x+14,mark.y-5,3,ink);
        }
    }
    if(count<feature_popup_count){
        float track_h=row_h*count;
        struct nk_rect thumb=nk_layout_space_rect_to_screen(ctx,nk_rect(x+w-5,
            top+header_h+track_h*first/feature_popup_count,3,track_h*count/feature_popup_count));
        nk_fill_rect(canvas,thumb,1,nk_rgb(91,116,146));
    }
    ctx->style.button=saved_button;
}
