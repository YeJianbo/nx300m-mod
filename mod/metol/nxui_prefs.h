/* Small card preferences; atomic publication (lut-category rewrites its
 * existing entry in place, see nx_ui_pref_write), never a per-frame path. */
static const char *nx_ui_data_root(void) {
    const char *data=getenv("NX300M_MOD_SOURCE_ROOT");return data&&*data?data:root;
}
/* LUT panel layout preference: 0 = classic full panel (default), 1 = the
 * floating horizontal-card HUD, 2 = the fullscreen live carousel. A missing
 * file, a symlink, a non-regular file or any value other than exactly
 * "0\n"/"1\n"/"2\n" reads as 0: a damaged record must never silently change
 * the panel into a live/translucent mode. */
static int nx_ui_pref_read_layout(void) {
    char path[NXUI_PATH];
    const char *data=nx_ui_data_root();
    struct stat64 path_stat,fd_stat;
    char bytes[4];size_t used=0;int fd;
    if(!data||snprintf(path,sizeof path,"%s/.state/lut-hud-layout",data)>=(int)sizeof path)return 0;
    if(__lxstat64(3,path,&path_stat))return 0;
    if(!S_ISREG(path_stat.st_mode))return 0;
    fd=open(path,O_RDONLY|O_NOFOLLOW|O_CLOEXEC);
    if(fd<0)return 0;
    if(__fxstat64(3,fd,&fd_stat)||!S_ISREG(fd_stat.st_mode)){close(fd);return 0;}
    while(used<sizeof bytes) {
        ssize_t n=read(fd,bytes+used,sizeof bytes-used);
        if(n<0&&errno==EINTR)continue;
        if(n<=0)break;
        used+=(size_t)n;
    }
    close(fd);
    if(used==2&&bytes[1]=='\n'&&(bytes[0]=='0'||bytes[0]=='1'||bytes[0]=='2'))return bytes[0]-'0';
    return 0;
}
static int nx_ui_pref_read_switch(const char *name,int fallback) {
    char path[NXUI_PATH], value[3];
    if(snprintf(path,sizeof path,"%s/.state/%s",nx_ui_data_root(),name)>=(int)sizeof path)return fallback;
    int fd=open(path,O_RDONLY|O_NOFOLLOW|O_NONBLOCK|O_CLOEXEC);
    if(fd<0)return fallback;
    struct stat64 st;
    ssize_t n=0;
    if(!__fxstat64(3,fd,&st)&&S_ISREG(st.st_mode))n=read(fd,value,sizeof value);
    close(fd);
    if(n==2&&value[1]=='\n'&&(value[0]=='0'||value[0]=='1'))return value[0]=='1';
    return fallback;
}
static enum nx_hud_theme nx_ui_pref_read_hud_theme(void) {
    char path[NXUI_PATH], value[3];
    if(snprintf(path,sizeof path,"%s/.state/lut-hud-theme",nx_ui_data_root())>=(int)sizeof path)return 0;
    int fd=open(path,O_RDONLY|O_NOFOLLOW|O_NONBLOCK|O_CLOEXEC);
    if(fd<0)return 0;
    struct stat64 st;
    ssize_t n=0;
    if(!__fxstat64(3,fd,&st)&&S_ISREG(st.st_mode))n=read(fd,value,sizeof value);
    close(fd);
    if(n==2&&value[1]=='\n'){
        if(value[0]=='1')return NX_HUD_THEME_CAROUSEL;
        if(value[0]=='2')return NX_HUD_THEME_SLIM;
    }
    return NX_HUD_THEME_CLASSIC;
}
static int nx_ui_pref_write(const char *name,const char *text) {
    char directory[NXUI_PATH],file[NXUI_PATH],lock_path[NXUI_PATH];struct stat64 st;
    const char *data=nx_ui_data_root();
    if(!nx_mod_root_valid(data)||strchr(name,'/')||strstr(name,".."))return 0;
    snprintf(directory,sizeof directory,"%s/.state",data);
    if((mkdir(directory,0700)&&errno!=EEXIST)||__lxstat64(3,directory,&st)||!S_ISDIR(st.st_mode))return 0;
    if(snprintf(file,sizeof file,"%s/%s",directory,name)>=(int)sizeof file||
       snprintf(lock_path,sizeof lock_path,"%s/.prefs.lock",directory)>=(int)sizeof lock_path)return 0;
    int lock=open(lock_path,O_RDWR|O_CREAT|O_NOFOLLOW|O_CLOEXEC,0600);
    if(lock<0||__fxstat64(3,lock,&st)||!S_ISREG(st.st_mode)){
        if(lock>=0)close(lock);
        return 0;
    }
    int locked;
    do locked=flock(lock,LOCK_EX); while(locked&&errno==EINTR);
    if(locked){close(lock);return 0;}
    int result=0,existing_regular=0,category_absent=0;
    int category=!strcmp(name,"lut-category");
    size_t length=strlen(text);
    {
        int existing=open(file,O_RDONLY|O_NOFOLLOW|O_CLOEXEC);
        if(existing>=0){
            char current[256];struct stat64 cst;
            if(__fxstat64(3,existing,&cst)){
                close(existing);
                if(category)goto done; /* stat failed: never replace the entry */
            }else if(!S_ISREG(cst.st_mode)){
                close(existing);
                if(category)goto done; /* non-regular target stays untouched */
            }else{
                existing_regular=1;
                if((size_t)cst.st_size==length&&length<=sizeof current){
                    size_t got=0;
                    while(got<length){
                        ssize_t n=read(existing,current+got,length-got);
                        if(n>0)got+=(size_t)n;
                        else if(n<0&&errno==EINTR)continue;
                        else break;
                    }
                    if(category&&got!=length){close(existing);goto done;}
                    if(got==length&&memcmp(current,text,length)==0){close(existing);result=1;goto done;}
                }
                close(existing);
            }
        }else if(category){
            /* Only a proven ENOENT may create lut-category, through the
             * atomic path below. Any other open/stat outcome fails this
             * save without unlink/rename; a later save retries. */
            if(errno!=ENOENT)goto done;
            if(!__lxstat64(3,file,&st))goto done;
            if(errno!=ENOENT)goto done;
            category_absent=1;
        }
    }
    /* Reuse the category entry on FAT. A torn navigation value simply
     * resets the initial group, so it is safe to update in place. */
    if(category){
        if(existing_regular)
            result=nx_text_write_card_existing(directory,name,text,length)==1;
        else if(category_absent)
            result=nx_atomic_text_write_card(directory,name,text,length)==1;
    }else
        result=nx_atomic_text_write_card(directory,name,text,length)==1;
done:
    close(lock);
    return result;
}
