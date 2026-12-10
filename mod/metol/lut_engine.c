/* Metol backend protocol for NX300M's native LUT-call adapter.
 * Selection is staged in private runtime storage. Firmware owns reload timing.
 */
#define _XOPEN_SOURCE 700
#include <dirent.h>
#include <time.h>
#include <sys/syscall.h>
#include "lut_engine_shared.h"
#include "lut_blend_cache.h"

static unsigned long long control_ms(void) {
    return nx_lut_control_ms();
}

/* Runs only on a user control event. The engine lock stays in this process;
 * lut-load must not recursively restore selection through a second engine. */
static int service_control(const char *name,const char *operation,int optional) {
    unsigned long long started=control_ms();
    fprintf(stderr,"LUT_CONTROL script=%s operation=%s phase=begin\n",name,operation);
    char began[160];
    snprintf(began,sizeof began,"script=%s op=%s",name,operation);
    nx_lut_journal("control-begin",began);
    const char *data=nx_lut_data_root(),*runtime=nx_mod_root();
    const char *base=getenv("NX300M_MFW_RAM_BASE");
    char directory[PATH_MAX],state_dir[PATH_MAX],script[PATH_MAX],canonical[PATH_MAX],identity[64];
    struct stat source,asset;
    if(base&&*base) {
        if(!nx_mod_root_valid(base)||snprintf(directory,sizeof directory,"%s/runtime",base)>=(int)sizeof directory||
           snprintf(state_dir,sizeof state_dir,"%s/state",base)>=(int)sizeof state_dir) return 4;
        runtime=directory;
    }
    if(!data||!runtime||stat(data,&source)||!S_ISDIR(source.st_mode)||
       !realpath(runtime,canonical)||strcmp(runtime,canonical)||
       snprintf(script,sizeof script,"%s/%s",runtime,name)>=(int)sizeof script) return 4;
    if(lstat(script,&asset)) return optional&&errno==ENOENT?0:4;
    if(!S_ISREG(asset.st_mode)||asset.st_uid!=geteuid()||access(script,R_OK)) return 4;
    snprintf(identity,sizeof identity,"%llu:%llu",(unsigned long long)source.st_dev,(unsigned long long)source.st_ino);
    pid_t child=fork();
    if(!child) {
        if(setenv("NX300M_MOD_ROOT",runtime,1)||setenv("NX_MOD_ROOT",runtime,1)||
           setenv("NX300M_MOD_SOURCE_ROOT",data,1)||setenv("NX300M_MOD_SOURCE_ID",identity,1)||
           setenv("NX300M_LUT_ENGINE_OWNS_LOCK","1",1)||setenv("NX300M_LUT_SKIP_PREVIEW_SYNC","1",1)||
           (base&&*base&&setenv("NX_STATE_DIR",state_dir,1))) _exit(126);
        DIR *fds=opendir("/proc/self/fd");if(!fds) _exit(126);
        int own=dirfd(fds);struct dirent *entry;
        while((entry=readdir(fds))) {
            char *end;long fd=strtol(entry->d_name,&end,10);
            if(*entry->d_name&&!*end&&fd>2&&fd!=own) close((int)fd);
        }
        closedir(fds);
        if (!strcmp(operation,"sync") || !strcmp(operation,"sync-ram"))
            nx_lut_sync_exec_op(runtime,script,data,identity,(base&&*base)?state_dir:getenv("NX_STATE_DIR"),operation);
        char *const args[]={"sh",script,(char *)operation,NULL};
        extern char **environ;
        execve("/bin/sh",args,environ);_exit(127);
    }
    int status=0;pid_t done=-1;
    if(child>0) {
        /* Bound the engine-side wait so a slow chain cannot hang the panel.
         * Recovery state machine: idle -> requested(fork) -> running(within
         * the outer budget below) -> draining/recovering(past this budget:
         * the inner launcher/loader own their own 30s+ budgets, recovery
         * workers and the uncertainty guard) -> confirmed/failed(reaped
         * below) or uncertain(deadline hit). Reaching the deadline NEVER
         * kills the chain: killing only the shell would orphan the loader's
         * recovery worker before the launcher can publish its guard, and the
         * outcome must be reported as uncertain, not failed or recovered. */
        unsigned long long budget=20000;
        { const char *override=getenv("NX_LUT_CONTROL_BUDGET_MS");
          if(override&&*override){long v=atol(override);if(v>=100)budget=(unsigned long long)v;} }
        unsigned long long deadline=control_ms()+budget;
        unsigned attempts=0;
        while(done<0) {
            done=waitpid(child,&status,WNOHANG);
            if(done==child)break;
            if(done<0&&errno!=EINTR)break;
            if(done==0) {
                done=-1;
                if(control_ms()>=deadline)break;
                nx_lut_backoff(attempts++);
            }
        }
        if(done!=child) {
            /* Abandon, do not signal: the orphaned chain finishes under its
             * own owner (launcher publishes the uncertainty guard on ITS 30s
             * budget; scripts refuse re-entry while the guard exists). The
             * engine lock is not inherited past exec, so it releases with
             * this process. Residual: an orphan that hangs forever outside
             * the preview chain still needs a future janitor. */
            fprintf(stderr,"LUT_CONTROL script=%s operation=%s phase=timeout-uncertain child=%ld\n",
                    name,operation,(long)child);
            fprintf(stderr,"CONTROL-UNCERTAIN script=%s operation=%s; chain left running for its recovery owner\n",
                    name,operation);
            nx_lut_journal("control-uncertain",began);
            return 4;
        }
    }
    int result=child>0&&done==child&&WIFEXITED(status)?WEXITSTATUS(status):4;
    fprintf(stderr,"LUT_CONTROL script=%s operation=%s phase=end rc=%d elapsed_ms=%llu\n",name,operation,result,control_ms()-started);
    char ended[160];
    snprintf(ended,sizeof ended,"script=%s op=%s rc=%d elapsed_ms=%llu",name,operation,result,control_ms()-started);
    nx_lut_journal(result?"control-failed":"control-end",ended);
    return result;
}
static int ensure_adapter(void) {
    if(nx_lut_hook_ready()) return 0;
    int result=service_control("lut-load.sh","apply",0);
    if(result) return result;
    if(!nx_lut_hook_ready()) {
        fputs("REJECT native LUT adapter did not become ready\n",stderr);
        nx_lut_journal("adapter-reject","hook not ready after successful loader apply");
        return 3;
    }
    return 0;
}
static int stage_full(const char *path,unsigned int strength,unsigned int *generation_out,int announce) {
    unsigned long long started=control_ms();
    int ready=ensure_adapter();if(ready) return ready;
    fprintf(stderr,"LUT_CONTROL phase=adapter-ready elapsed_ms=%llu\n",control_ms()-started);
    unsigned int generation=0;int result=nx_lut_stage_with_strength(path,strength,&generation);
    fprintf(stderr,"LUT_CONTROL phase=selection-complete rc=%d elapsed_ms=%llu\n",result,control_ms()-started);
    char st[224];
    snprintf(st,sizeof st,"rc=%d strength=%u path=%s",result,strength,path);
    nx_lut_journal(result?"stage-failed":"stage",st);
    if (!result&&announce) printf("STAGED generation=%u strength=%u path=%s; awaiting original firmware LUT callback\n",generation,strength,path);
    if (generation_out) *generation_out=generation;
    return result;
}
static int stage(const char *path,unsigned int strength) {
    return stage_full(path,strength,NULL,1);
}
/* Viewfinder stage evidence. libudd.so.3.1 exports ipcs_reg_base (pointer to
 * the IPCS register block) and ipcs_hl_3d_lut_onoff toggles bit 13 at
 * +0x1040; read that bit from outside the camera to learn whether the 3D LUT
 * stage is running in the current mode (preview vs capture). */
#define UDD_REG_BASE_OFFSET 0x127bd8U
#define UDD_REG_BASE_SIZE 4U
#define IPCS_LUT_ENABLE 0x1040U
#define IPCS_LUT_ENABLE_BIT 13U
static int udd_base(int pid,unsigned long *base) {
    char path[64];snprintf(path,sizeof path,"/proc/%d/maps",pid);
    FILE *maps=fopen(path,"r");if (!maps) return 0;
    char line[512];int found=0;
    while (fgets(line,sizeof line,maps)) {
        if (!strstr(line,"libudd.so.3.1") || !strstr(line,"r")) continue;
        unsigned long lo=0,hi;char perms[8],rest[400];
        if (sscanf(line,"%lx-%lx %7s %*s %*s %*s %399s",&lo,&hi,perms,rest)>=3) {*base=lo;found=1;break;}
    }
    fclose(maps);return found;
}
static int stage_state(void) {
    int pid=nx_lut_camera_pid_scan();
    if (!pid) { puts("REJECT original camera process not found");return 3; }
    unsigned long udd=0;
    if (!udd_base(pid,&udd)) { puts("REJECT libudd mapping not found");return 3; }
    char path[64];snprintf(path,sizeof path,"/proc/%d/mem",pid);
    int fd=open(path,O_RDONLY);
    if (fd<0) { printf("REJECT camera memory open failed errno=%d\n",errno);return 3; }
    unsigned int regs=0,control=0,location=0;
    if (pread(fd,&regs,UDD_REG_BASE_SIZE,(off_t)(udd+UDD_REG_BASE_OFFSET))!=UDD_REG_BASE_SIZE || !regs) {
        printf("REJECT ipcs_reg_base unreadable errno=%d\n",errno);close(fd);return 3;
    }
    location=regs+IPCS_LUT_ENABLE;
    if (pread(fd,&control,sizeof control,(off_t)location)!=sizeof control) {
        printf("REJECT stage register unreadable at %08lx errno=%d\n",(unsigned long)location,errno);close(fd);return 3;
    }
    close(fd);
    printf("{\"camera_pid\":%d,\"regs\":\"0x%08x\",\"control\":\"0x%08x\",\"lut_stage_on\":%s}\n",
        pid,regs,control,(control>>IPCS_LUT_ENABLE_BIT)&1?"true":"false");
    return 0;
}
/* HUD live preview: compose the look table with the current tune into RAM and
 * publish it through the existing mailbox hot path. Nothing is written to the
 * card: no nx-tune-* cache directory, no .state/lut-choice. The card copy and
 * the persisted choice stay untouched until the user presses OK. */
#define NX_HUD_RAM_TABLE "/var/run/nx300m-lut-preview-table.d4lut"
#define NX_HUD_RAM_LOOK "/var/run/nx300m-lut-preview-look"
#define NX_HUD_RAM_SELECTION "/var/run/nx300m-lut-preview-selection"
static int nx_write_ram_file(const char *path,const void *bytes,size_t size) {
    char temp[128];
    int len=snprintf(temp,sizeof temp,"%s.%ld",path,(long)getpid());
    if(len<0||len>=(int)sizeof temp)return -1;
    int fd=open(temp,O_WRONLY|O_CREAT|O_EXCL|O_CLOEXEC,0600);
    if(fd<0)return -1;
    size_t used=0;int ok=1;
    while(used<size){
        ssize_t n=write(fd,(const char *)bytes+used,size-used);
        if(n<0&&errno==EINTR)continue;
        if(n<=0){ok=0;break;}
        used+=(size_t)n;
    }
    if(close(fd))ok=0;
    if(ok&&!rename(temp,path))return 0;
    unlink(temp);
    return -1;
}
/* Publish NX_HUD_RAM_SELECTION directly with O_NOFOLLOW + syscall write instead of
 * allocating a stdio FILE buffer on every preview-hot dial step. */
static int nx_publish_hud_ram_selection(unsigned int *out_gen,const char *table_path,unsigned int strength) {
    unsigned int generation=0;char previous[256];
    nx_lut_read_selection(NX_HUD_RAM_SELECTION,&generation,previous);
    if(++generation==0) generation=1;
    char line[128];
    int len=snprintf(line,sizeof line,"%u %s %u\n",generation,table_path,strength);
    if(len<=0||len>=(int)sizeof line)return 4;
    if(nx_write_ram_file(NX_HUD_RAM_SELECTION,line,(size_t)len)<0)return 4;
    *out_gen=generation;
    return 0;
}
static int preview_hot(const char *look,unsigned int strength,const struct nx_lut_tune *tune) {
    char path[256];
    unsigned char source[4380],tuned[4380];
    if(!nx_lut_id_valid(look)||strength>100) return 2;
    /* The memo validation used to read the direct table and then the cache read
     * it again. Read it once through the cache, validate the bytes in hand, and
     * keep its table-stock3d verdict: that variant is not an input to the hot
     * preview, but a damaged one still makes the look invalid. The legacy
     * switch keeps the old sequence available for a same-Image A/B. */
    const char *legacy=getenv("NX_LUT_HOT_LEGACY");
    if(legacy&&*legacy&&*legacy!='0') {
        int composed=0;
        if(!nx_lut_validate_look_memo(look,path,&composed)) {
            fputs("PREVIEW-HOT look table invalid\n",stderr);return 5;
        }
        if(nx_table_cache_load(path,(uint16_t *)source,sizeof source)!=0) {
            fputs("PREVIEW-HOT look table unreadable\n",stderr);return 4;
        }
    } else {
        char relative[128];
        if(nx_lut_id_valid(look)&&snprintf(relative,sizeof relative,"looks/%s/table.d4lut",look)<(int)sizeof relative&&
           nx_lut_file(relative,path)) {
            if(nx_table_cache_load(path,(uint16_t *)source,sizeof source)!=0) {
                /* Keep the old 5/4 split: a table that is actually invalid is
                 * reported as invalid even when the read failed first. */
                if(!nx_lut_table_valid(path)) {fputs("PREVIEW-HOT look table invalid\n",stderr);return 5;}
                fputs("PREVIEW-HOT look table unreadable\n",stderr);return 4;
            }
            if(!nx_table_cache_bytes_valid(source,sizeof source)) {
                nx_table_cache_invalidate(path);
                fputs("PREVIEW-HOT look table invalid\n",stderr);return 5;
            }
        } else {
            fputs("PREVIEW-HOT look table invalid\n",stderr);return 5;
        }
        snprintf(relative,sizeof relative,"looks/%s/table-stock3d.d4lut",look);
        const char *root=nx_lut_data_root();
        char variant[256];struct stat state;
        if(!root||snprintf(variant,sizeof variant,"%s/%s",root,relative)>=(int)sizeof variant)
            {fputs("PREVIEW-HOT look table invalid\n",stderr);return 5;}
        if(lstat(variant,&state)) {
            if(errno!=ENOENT){fputs("PREVIEW-HOT look table invalid\n",stderr);return 5;}
        } else {
            unsigned char variant_table[4380];
            if(!nx_lut_file(relative,variant)||
               nx_table_cache_load(variant,(uint16_t *)variant_table,sizeof variant_table)!=0||
               !nx_table_cache_bytes_valid(variant_table,sizeof variant_table)) {
                nx_table_cache_invalidate(variant);
                fputs("PREVIEW-HOT look table invalid\n",stderr);return 5;
            }
        }
    }
    nx_tune_table((const uint16_t *)source,(uint16_t *)tuned,tune);
    if(nx_write_ram_file(NX_HUD_RAM_TABLE,tuned,sizeof tuned)<0) {
        fputs("PREVIEW-HOT RAM table write failed\n",stderr);return 4;
    }
    char look_line[256],current_look[256];
    int line_len=snprintf(look_line,sizeof look_line,"%s\n",look);
    if(line_len<=0||line_len>=(int)sizeof look_line)return 4;
    int look_same=0;
    {
        int lfd=open(NX_HUD_RAM_LOOK,O_RDONLY|O_NOFOLLOW|O_CLOEXEC);
        if(lfd>=0){
            ssize_t ln=read(lfd,current_look,sizeof current_look);
            close(lfd);
            if(ln==line_len&&!memcmp(current_look,look_line,(size_t)line_len))look_same=1;
        }
    }
    if(!look_same&&nx_write_ram_file(NX_HUD_RAM_LOOK,look_line,(size_t)line_len)<0)return 4;
    unsigned int generation=0;
    if(nx_publish_hud_ram_selection(&generation,NX_HUD_RAM_TABLE,strength)) return 4;
    int result=service_control("smartfilter-preview.sh","sync-ram",0);
    printf("LUT_PREVIEW_HOT look=%s strength=%u generation=%u rc=%d\n",look,strength,generation,result);
    nx_lut_journal(result?"preview-hot-failed":"preview-hot",look);
    return result;
}
/* ------------------------------------------------------------------ */
/* HUD escape hatch: publish a stock passthrough at the RAM layer.
 *
 * Card 0 ("原厂关") and a discard from a stock start both need the S2 path to
 * stop applying a table without touching the user's saved choice. The
 * viewfinder uses a validated identity table in the dedicated RAM preview
 * selection. The Still hook retains the committed selection.
 *
 * Nothing below writes .state/: the card records are untouched, which is the
 * whole point of this command. */
static void nx_build_identity_d4lut(uint16_t identity[2190]) {
    memset(identity,0,2190u*sizeof *identity);
    for(unsigned channel=0;channel<3;channel++){
        uint16_t *grid=identity+channel*730;
        for(unsigned a=0;a<9;a++)for(unsigned b=0;b<9;b++)for(unsigned c=0;c<9;c++){
            unsigned sample=channel==0?a:channel==1?b:c;
            grid[a*81u+b*9u+c]=(uint16_t)(sample*1023u/8u);
        }
    }
}
static int write_identity_d4lut_file(const char *path) {
    uint16_t identity[2190];
    nx_build_identity_d4lut(identity);
    int fd=open(path,O_WRONLY|O_CREAT|O_TRUNC|O_NOFOLLOW|O_CLOEXEC,0600);
    if(fd<0)return 4;
    size_t used=0;int ok=1;
    while(used<sizeof identity){
        ssize_t n=write(fd,(const char *)identity+used,sizeof identity-used);
        if(n<0&&errno==EINTR)continue;
        if(n<=0){ok=0;break;}
        used+=(size_t)n;
    }
    /* The preview caller uses a private RAM job. Keep the CLI's durability
     * guarantee when write-identity is given a path on persistent storage. */
    struct statfs filesystem;
    int ram=!fstatfs(fd,&filesystem)&&((unsigned long)filesystem.f_type==0x01021994UL||
                                      (unsigned long)filesystem.f_type==0x858458f6UL);
    if(!ram&&fsync(fd))ok=0;
    if(close(fd))ok=0;
    if(!ok)unlink(path);
    return ok?0:4;
}
static int preview_hot_off(void) {
    /* d4lut: three channels of 730 16-bit words each (729 samples in a 9x9x9
     * grid plus one zero pad), 10-bit values. Validation rejects anything
     * else, so the table is built with the same layout the panel reads. */
    uint16_t identity[2190];
    nx_build_identity_d4lut(identity);
    if(nx_write_ram_file(NX_HUD_RAM_TABLE,identity,sizeof identity)<0) {
        fputs("PREVIEW-HOT-OFF RAM table write failed\n",stderr);return 4;
    }
    static const char look[]="off\n";
    if(nx_write_ram_file(NX_HUD_RAM_LOOK,look,sizeof look-1)<0)return 4;
    unsigned int generation=0;
    /* strength 100, not 0: the identity table already passes the stock source
     * through, and keeping strength high is what keeps refresh_goal()==1 so
     * the S2 topology is never torn down. A strength-0 selection would send the
     * resident into the full stop-based disable path (the 1.7 s stop window).
     * A real disable is the toolbar's 预览关, which uses `pause` instead. */
    if(nx_publish_hud_ram_selection(&generation,NX_HUD_RAM_TABLE,100)) return 4;
    int result=service_control("smartfilter-preview.sh","sync-ram",0);
    printf("LUT_PREVIEW_HOT_OFF generation=%u rc=%d\n",generation,result);
    nx_lut_journal(result?"preview-hot-off-failed":"preview-hot-off","stock");
    return result;
}
/* Undo a transient HUD preview: re-point the RAM selection at the card table
 * the panel started from. No card write, so a discard leaves the persisted
 * choice exactly as it was. */
static int preview_hot_restore(const char *path,unsigned int strength) {
    const char *data=nx_lut_data_root();
    char prefix[PATH_MAX];
    if(!data||strength>100||!nx_lut_selection_path(path)) return 2;
    if(snprintf(prefix,sizeof prefix,"%s/looks/",data)>=(int)sizeof prefix) return 2;
    size_t length=strlen(prefix);
    if(strncmp(path,prefix,length)) return 2;
    /* Only a plain directory component may follow looks/: a composed
     * nx-tune-* cache or a look id, never a traversal or an empty segment.
     * The wrapper re-checks regular-file, ownership and look grammar. */
    {
        const char *component=path+length;
        const char *slash=strchr(component,'/');
        if(!slash||slash==component||strcmp(slash,"/table.d4lut")) return 2;
        if(slash-component>63) return 2;
        for(const char *p=component;p<slash;p++)
            if(!((*p>='a'&&*p<='z')||(*p>='0'&&*p<='9')||*p=='-'||*p=='_')) return 2;
    }
    /* Hot browsing never changes the Still selection. Sync the latest
     * committed selection, including an update made by NXConnect meanwhile. */
    int result=access(NX_LUT_SELECTION,F_OK)==0 ?
        service_control("smartfilter-preview.sh","sync",0) : preview_hot_off();
    printf("LUT_PREVIEW_HOT_RESTORE path=%s strength=%u rc=%d\n",path,strength,result);
    return result;
}
/* Bounded in-process equivalent of the boot shell's liveview poll loop.
 * Each sample re-scans the camera PID and re-reads the same application,
 * thread and native-state fields as liveview-ready; the preview backend
 * marker keeps its existing meaning (another actor already restored it).
 * Exit codes match the existing control: 0 ready/backend present, 3 not
 * ready within the budget (retryable), 2 bad arguments. */
static volatile sig_atomic_t liveview_wait_signal;
static void liveview_wait_stop(int signal_number) { liveview_wait_signal=signal_number; }
static int liveview_wait(unsigned long long budget_ms) {
    static const int signals[]={SIGTERM,SIGINT,SIGHUP};
    struct sigaction handler,previous[3];
    memset(&handler,0,sizeof handler);
    handler.sa_handler=liveview_wait_stop;
    sigemptyset(&handler.sa_mask);
    for(size_t i=0;i<sizeof signals/sizeof signals[0];i++)
        if(sigaction(signals[i],&handler,&previous[i])) return 2;
    unsigned long long started=nx_lut_control_ms(),waited=0;
    int ready=0,backend=0;unsigned samples=0;
    for(;;) {
        unsigned long long now=nx_lut_control_ms();
        /* nx_lut_control_ms() returns 0 when both clocks fail; the sleep
         * accumulator then keeps the deadline bounded. The sample cap is
         * independent of both clocks, and the old loop's final 500 ms is
         * kept without turning the boundary into a 241st check. */
        unsigned long long elapsed=now>started?now-started:waited;
        if(samples>=240) {
            if(elapsed<budget_ms) {
                unsigned long long left=budget_ms-elapsed;
                long sleep_ms=(long)(left<500?left:500);
                struct timespec pause={0,sleep_ms*1000000};
                while(nanosleep(&pause,&pause)&&errno==EINTR&&!liveview_wait_signal) {}
                waited+=(unsigned long long)sleep_ms;
            }
            break;
        }
        ready=nx_lut_liveview_ready(nx_lut_camera_pid_scan());
        samples++;
        if(ready) break;
        if(!access("/var/run/nx300m-preview-backend",F_OK)) {backend=1;break;}
        if(liveview_wait_signal) break;
        now=nx_lut_control_ms();
        elapsed=now>started?now-started:waited;
        if(elapsed>=budget_ms) break;
        unsigned long long left=budget_ms-elapsed;
        long sleep_ms=(long)(left<500?left:500);
        struct timespec pause={0,sleep_ms*1000000};
        while(nanosleep(&pause,&pause)&&errno==EINTR&&!liveview_wait_signal) {}
        waited+=(unsigned long long)sleep_ms;
    }
    int stopped=(int)liveview_wait_signal;
    for(size_t i=0;i<sizeof signals/sizeof signals[0];i++) sigaction(signals[i],&previous[i],NULL);
    if(stopped) { signal(stopped,SIG_DFL); raise(stopped); }
    unsigned long long ended=nx_lut_control_ms();
    unsigned long long elapsed=ended>started?ended-started:waited;
    printf("{\"liveview_wait\":%s,\"backend\":%s,\"samples\":%u,\"elapsed_ms\":%llu}\n",
           ready?"true":"false",backend?"true":"false",samples,elapsed);
    return (ready||backend)?0:3;
}
static int action(int argc,char **argv) {
    if (argc<2) return 2;
    if(!strcmp(argv[1],"boot")) {
        if(argc!=2||setenv("NX300M_LUT_SKIP_PREVIEW_SYNC","1",1))return 2;
        /* The boot CLI reads the same unified choice store as the UI, the
         * restore path and the cache protection: one valid record, one
         * meaning. Missing records and damaged records stay distinct. */
        const char *boot_root=nx_lut_data_root();if(!boot_root)return 4;
        struct nx_lut_choice boot_choice;int boot_recorded=0;
        if(!nx_lut_choice_read_root_full(boot_root,&boot_choice,&boot_recorded)) {
            char detail[64];
            snprintf(detail,sizeof detail,"choice_recorded=%d",boot_recorded);
            nx_lut_journal("boot-failed",detail);
            return boot_recorded?5:0;
        }
        char path[256],id[64];unsigned gen,strength;struct nx_lut_tune tune;
        if(boot_choice.off) {
            /* A stock boot means Still photos stay stock; preview state stays
             * independent so enabling/keeping preview never requires applying a look. */
            return nx_lut_stock();
        }
        snprintf(path,sizeof path,"%s",boot_choice.table);
        strength=boot_choice.strength;gen=boot_choice.generation;(void)gen;
        if(!nx_lut_selection_id(path,id,&tune)) {
            nx_lut_journal("boot-failed","saved selection id unreadable");
            return 5;
        }
        struct nx_lut_look looks[NX_LUT_MAX_LOOKS];int count=0,result=nx_lut_catalog_index(looks,&count);
        if(result) { nx_lut_journal("boot-failed","catalog unavailable");return result; }
        for(int i=0;i<count;i++)if(!strcmp(id,looks[i].id)) {
            result=nx_tune_cache(id,&tune,strength,path);
            if(result) return result;
            return stage(path,strength);
        }
        {
            char detail[96];
            snprintf(detail,sizeof detail,"saved look=%s missing from catalog",id);
            nx_lut_journal("boot-failed",detail);
        }
        return 5;
    }
    if (!strcmp(argv[1],"ready")) {
        if (argc!=2) return 2;
        int ready=nx_lut_hook_ready();printf("{\"ready\":%s}\n",ready?"true":"false");
        return ready?0:3;
    }
    if (!strcmp(argv[1],"wait-liveview")) {
        unsigned long long budget=0;
        if (argc!=3 || !nx_lut_u64(argv[2],&budget) || budget>120000) return 2;
        return liveview_wait(budget);
    }
    if (!strcmp(argv[1],"liveview-ready")) {
        if (argc!=2) return 2;
        int ready=nx_lut_liveview_ready(nx_lut_camera_pid_scan());
        printf("{\"liveview_ready\":%s}\n",ready?"true":"false");
        return ready?0:3;
    }
    if (!strcmp(argv[1],"sync-preview")) {
        if (argc!=2) return 2;
        return nx_lut_sync_preview_ex(2);
    }
    if (!strcmp(argv[1],"begin")) {
        int restored=nx_lut_restore_selection();
        if (restored) fprintf(stderr,"RESTORE-WARNING saved selection unavailable (%d); keep current selection\n",restored);
        unsigned int generation=0,strength=100;char path[256]="";
        int selected=nx_lut_read_selection_with_strength(NX_LUT_SELECTION,&generation,path,&strength);
        FILE *out=fopen(NX_LUT_BACKUP,"w");if (!out) return 4;
        int written=(selected?fprintf(out,"%u %s %u\n",generation,path,strength):fprintf(out,"0\n"))>=0;
        if (fclose(out)) written=0;
        return written?0:4;
    }
    if (!strcmp(argv[1],"restore-selection")) return argc==2?nx_lut_restore_selection():2;
    if (!strcmp(argv[1],"activate")) {
        if(argc!=2) return 2;
        /* Preview takes its control lease after this action. Preserve the
         * engine -> preview lock order and do not recursively sync. */
        if(setenv("NX300M_LUT_SKIP_PREVIEW_SYNC","1",1)) return 4;
        int result=nx_lut_restore_selection();if(result) return result;
        unsigned int generation,strength;char path[256];
        if(!nx_lut_read_selection_with_strength(NX_LUT_SELECTION,&generation,path,&strength)) return 0;
        if(!nx_lut_table_valid(path)) return 5;
        result=ensure_adapter();
        if(!result) printf("LUT_ACTIVATED generation=%u strength=%u path=%s\n",generation,strength,path);
        return result;
    }
    if (!strcmp(argv[1],"persist-status")) {
        if (argc!=2) return 2;
        puts(nx_lut_selection_persisted()?"PERSISTED":"NOT_SAVED");return 0;
    }
    if (!strcmp(argv[1],"choice-status")) {
        if (argc!=2) return 2;
        /* Diagnostic view of the unified choice store: the same reader the
         * UI, boot, restore and cache protection share. */
        struct nx_lut_choice status;int recorded=0;
        int valid=nx_lut_choice_read_root_full(nx_lut_data_root(),&status,&recorded);
        printf("CHOICE valid=%d recorded=%d off=%d generation=%u strength=%u table=%s%s\n",
               valid,recorded,valid?status.off:0,valid?status.generation:0,
               valid?status.strength:0,valid&&!status.off?status.table:"(none)",
               valid&&status.slot_generation?" slot":" legacy");
        return 0;
    }
    if (!strcmp(argv[1],"disable")) {
        if(argc!=2) return 2;
        /* Save Off first, so an interrupted stop cannot revive an old look.
         * Stock here must not start another stock-only preview session. */
        if(setenv("NX300M_LUT_SKIP_PREVIEW_SYNC","1",1)) return 4;
        int result=nx_lut_stock();
        if(result) { nx_lut_journal("disable-failed","stock selection rc != 0");return result; }
        /* Saving LUT Off restores Still output without disabling live preview:
         * if preview is currently running, switch S2 to the 1:1 identity
         * passthrough instead of tearing down preview with pause. */
        int preview_on=0;
        {
            char backend[64]="";
            FILE *bf=fopen("/var/run/nx300m-preview-backend","r");
            if(bf){if(fgets(backend,sizeof backend,bf))preview_on=!strcmp(backend,"smartfilter\n")||!strcmp(backend,"smartfilter");fclose(bf);}
        }
        if(preview_on) {
            result=preview_hot_off();
            if(result) { fputs("LUT_OFF_FAILED preview passthrough sync incomplete\n",stderr);nx_lut_journal("disable-failed","preview passthrough incomplete");return result; }
        }
        if(!access(NX_LUT_RAM_MARKER,F_OK)||nx_lut_hook_ready()) {
            result=service_control("lut-load.sh","restore",0);
            if(result) { fputs("LUT_OFF_FAILED native Still restore incomplete\n",stderr);nx_lut_journal("disable-failed","still restore incomplete");return result; }
        }
        nx_lut_journal("disable",preview_on?"native_still_restored=true preview_processing=passthrough":"native_still_restored=true preview_processing=false");
        printf("LUT_DISABLED native_still_restored=true preview_processing=%s\n",preview_on?"passthrough":"false");return 0;
    }
    if (!strcmp(argv[1],"off") || !strcmp(argv[1],"stock")) {
        unsigned int generation,strength;char path[256];
        if (!strcmp(argv[1],"off") && nx_lut_read_selection_with_strength(NX_LUT_BACKUP,&generation,path,&strength)) return stage(path,strength);
        int result=nx_lut_stock();
        if (!result) puts("STOCK_SELECTED; awaiting original firmware LUT callback");
        return result;
    }
    if (!strcmp(argv[1],"status")) {
        unsigned int generation,strength;char path[256];
        if (nx_lut_read_selection_with_strength(NX_LUT_SELECTION,&generation,path,&strength)) printf("STAGED generation=%u path=%s strength=%u\n",generation,path,strength);
        else puts("STOCK_SELECTED");
        return 0;
    }
    if (!strcmp(argv[1],"blend")) {
        unsigned int percent=0;
        if (argc!=5 || !nx_lut_id_valid(argv[2]) || !nx_lut_id_valid(argv[3]) ||
            !nx_lut_uint(argv[4],&percent) || percent>100) return 2;
        /* One-shot in-camera blend (B-9³): generate or cache-hit the blended
         * direct table plus its factory-composed variant, then stage the
         * direct table. The hot path still receives one table at strength
         * 100; no per-frame multi-LUT mixing is introduced. */
        char blend_path[256];
        int result=nx_blend_cache(argv[2],argv[3],percent,blend_path);
        if (result) {
            char detail[224];
            snprintf(detail,sizeof detail,"a=%s b=%s percent_b=%u rc=%d",argv[2],argv[3],percent,result);
            nx_lut_journal("blend-failed",detail);
            return result;
        }
        unsigned int generation=0;
        result=stage_full(blend_path,100,&generation,0);
        if (result && result!=6) return result;
        printf("BLENDED dir=%s generation=%u a=%s b=%s percent_b=%u\n",blend_path,generation,argv[2],argv[3],percent);
        printf("STAGED generation=%u strength=100 path=%s; awaiting original firmware LUT callback\n",generation,blend_path);
        char detail[224];
        snprintf(detail,sizeof detail,"a=%s b=%s percent_b=%u generation=%u rc=%d",argv[2],argv[3],percent,generation,result);
        nx_lut_journal("blend",detail);
        return result;
    }
    unsigned int strength=100;
    if(!strcmp(argv[1],"preview-hot")) {
        struct nx_lut_tune tune={{0}};
        if(argc!=11||!nx_lut_id_valid(argv[2])||!nx_lut_strength(argv[3],&strength)) return 2;
        for(int i=0;i<NX_TUNE_FIELDS;i++) {
            char *end;errno=0;long v=strtol(argv[4+i],&end,10);
            if(errno||!argv[4+i][0]||*end||v<-10||v>10) return 2;
            tune.value[i]=(int)v;
        }
        return preview_hot(argv[2],strength,&tune);
    }
    if(!strcmp(argv[1],"preview-hot-off")) {
        if(argc!=2) return 2;
        return preview_hot_off();
    }
    if(!strcmp(argv[1],"preview-hot-restore")) {
        if(argc!=4||!nx_lut_strength(argv[3],&strength)) return 2;
        return preview_hot_restore(argv[2],strength);
    }
    if (strcmp(argv[1],"apply") || (argc!=3 && argc!=4 && argc!=11) || !nx_lut_id_valid(argv[2]) ||
        (argc>=4 && !nx_lut_strength(argv[3],&strength))) return 2;
    struct nx_lut_tune tune={{0}};
    if(argc==11) {
        for(int i=0;i<NX_TUNE_FIELDS;i++) {
            char *end;errno=0;long v=strtol(argv[4+i],&end,10);
            if(errno||!argv[4+i][0]||*end||v<-10||v>10)return 2;
            tune.value[i]=(int)v;
        }
    } else {
        /* CLI/App selection also recalls the camera's per-look tuning. The
         * supplied strength remains explicit and is never silently replaced. */
        nx_tune_load(nx_lut_data_root(),argv[2],&tune,NULL);
    }
    struct nx_lut_look looks[NX_LUT_MAX_LOOKS];int count=0;
    int result=nx_lut_catalog_index(looks,&count);
    if (result) { nx_lut_journal("apply-failed","catalog unavailable");return result; }
    for (int i=0;i<count;i++) if (!strcmp(looks[i].id,argv[2])) {
        char path[256];int composed;
        /* Memoized validation: apply is a control event and the catalog loop
         * above already revalidated every look this process has seen. */
        if (!nx_lut_validate_look_memo(argv[2],path,&composed)) {
            char detail[224];
            snprintf(detail,sizeof detail,"look=%s invalid table composed=%d",argv[2],composed);
            nx_lut_journal("apply-failed",detail);
            return 5;
        }
        result=nx_tune_cache(argv[2],&tune,strength,path);
        if(result) {
            char detail[224];
            snprintf(detail,sizeof detail,"look=%s tune_cache rc=%d",argv[2],result);
            nx_lut_journal("apply-failed",detail);
            return result;
        }
        result=stage(path,strength);
        /* A failed preview sync still leaves the Still selection staged. */
        if(!result||result==6) {
            int saved=nx_tune_save(argv[2],&tune,strength);
            if(!saved)fputs("PERSIST-WARNING per-look tuning was not saved\n",stderr);
            else if(saved<0)fputs("PERSIST-UNCONFIRMED per-look tuning written but directory sync failed\n",stderr);
        }
        return result;
    }
    {
        char detail[96];
        snprintf(detail,sizeof detail,"look=%s not in catalog (%d entries)",argv[2],count);
        nx_lut_journal("apply-failed",detail);
    }
    return 2;
}
int main(int argc,char **argv) {
    setvbuf(stdout,NULL,_IOLBF,0);
    char root[PATH_MAX];if (!nx_lut_root(root)) { fputs("Invalid or missing NX300M_MOD_ROOT\n",stderr);return 2; }
    /* This preference has its own single writer: the serialized preview
     * wrapper. Do not acquire engine -> preview locks in the inverse order. */
    if(argc==3&&!strcmp(argv[1],"save-preview")) {
        if(strcmp(argv[2],"0")&&strcmp(argv[2],"1"))return 2;
        return nx_lut_preview_preference((unsigned)(argv[2][0]-'0'))?0:4;
    }
    if (argc>=2 && (!strcmp(argv[1],"ready") || !strcmp(argv[1],"liveview-ready") ||
                    !strcmp(argv[1],"wait-liveview"))) return action(argc,argv);
    if (argc>=2 && !strcmp(argv[1],"stage-state")) return stage_state();
    /* The preview wrapper already owns its control lock. Generating a
     * private identity table does not need the shared engine lock. */
    if(argc>=2&&!strcmp(argv[1],"write-identity"))
        return argc==3&&argv[2][0]?write_identity_d4lut_file(argv[2]):2;
    /* Panel and HTTP requests share the same private runtime state. */
    int lock=nx_lut_lock(0,1);if (lock<0) return 4;
    int result=action(argc,argv);close(lock);return result;
}
