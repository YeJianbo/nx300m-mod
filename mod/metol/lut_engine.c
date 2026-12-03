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
        if (!strcmp(operation,"sync"))
            nx_lut_sync_exec(runtime,script,data,identity,(base&&*base)?state_dir:getenv("NX_STATE_DIR"));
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
static int preview_hot(const char *look,unsigned int strength,const struct nx_lut_tune *tune) {
    char path[256];int composed=0;
    unsigned char source[4380],tuned[4380];
    if(!nx_lut_id_valid(look)||strength>100) return 2;
    if(!nx_lut_validate_look_memo(look,path,&composed)) {
        fputs("PREVIEW-HOT look table invalid\n",stderr);return 5;
    }
    if(nx_table_cache_load(path,(uint16_t *)source,sizeof source)!=0) {
        fputs("PREVIEW-HOT look table unreadable\n",stderr);return 4;
    }
    nx_tune_table((const uint16_t *)source,(uint16_t *)tuned,tune);
    int fd=open(NX_HUD_RAM_TABLE,O_WRONLY|O_CREAT|O_TRUNC|O_NOFOLLOW|O_CLOEXEC,0600);
    if(fd<0) {fputs("PREVIEW-HOT RAM table unavailable\n",stderr);return 4;}
    size_t used=0;int ok=1;
    while(used<sizeof tuned) {
        ssize_t n=write(fd,tuned+used,sizeof tuned-used);
        if(n<0&&errno==EINTR) continue;
        if(n<=0) {ok=0;break;}
        used+=(size_t)n;
    }
    if(fsync(fd)) ok=0;
    if(close(fd)) ok=0;
    if(!ok) {unlink(NX_HUD_RAM_TABLE);fputs("PREVIEW-HOT RAM table write failed\n",stderr);return 4;}
    fd=open(NX_HUD_RAM_LOOK,O_WRONLY|O_CREAT|O_TRUNC|O_NOFOLLOW|O_CLOEXEC,0600);
    if(fd<0) {unlink(NX_HUD_RAM_TABLE);return 4;}
    size_t length=strlen(look);
    ok=write(fd,look,length)==(ssize_t)length&&!fsync(fd);
    if(close(fd)) ok=0;
    if(!ok) {unlink(NX_HUD_RAM_TABLE);unlink(NX_HUD_RAM_LOOK);return 4;}
    unsigned int generation=0,old_strength=100;char old[256];
    nx_lut_read_selection_with_strength(NX_LUT_SELECTION,&generation,old,&old_strength);
    FILE *in=fopen(NX_LUT_COUNTER,"r");
    if(in) {unsigned int saved=0;if(fscanf(in,"%u",&saved)==1&&saved>generation) generation=saved;fclose(in);}
    if(++generation==0) generation=1;
    FILE *out=fopen(NX_LUT_COUNTER ".tmp","w");
    if(!out) return 4;
    ok=fprintf(out,"%u\n",generation)>=0;
    if(fclose(out)) ok=0;
    if(!ok||rename(NX_LUT_COUNTER ".tmp",NX_LUT_COUNTER)) return 4;
    out=fopen(NX_LUT_SELECTION ".tmp","w");
    if(!out) return 4;
    ok=fprintf(out,"%u %s %u\n",generation,NX_HUD_RAM_TABLE,strength)>=0;
    if(fclose(out)) ok=0;
    if(!ok||rename(NX_LUT_SELECTION ".tmp",NX_LUT_SELECTION)) return 4;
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
 * camera-side LUT nodes bypass their table whenever the published strength is
 * 0 (runtime/lut_port.c and runtime/lut_ram_blob.c both pass the stock source
 * straight through), so this writes a validated identity table plus a
 * strength-0 selection and asks the wrapper for the same RAM hot path.
 *
 * Nothing below writes .state/: the card records are untouched, which is the
 * whole point of this command. */
static int preview_hot_off(void) {
    /* d4lut: three channels of 730 16-bit words each (729 samples in a 9x9x9
     * grid plus one zero pad), 10-bit values. Validation rejects anything
     * else, so the table is built with the same layout the panel reads. */
    uint16_t identity[2190];
    memset(identity,0,sizeof identity);
    for(unsigned channel=0;channel<3;channel++){
        uint16_t *grid=identity+channel*730;
        for(unsigned a=0;a<9;a++)for(unsigned b=0;b<9;b++)for(unsigned c=0;c<9;c++){
            unsigned sample=channel==0?a:channel==1?b:c;
            grid[a*81u+b*9u+c]=(uint16_t)(sample*1023u/8u);
        }
    }
    int fd=open(NX_HUD_RAM_TABLE,O_WRONLY|O_CREAT|O_TRUNC|O_NOFOLLOW|O_CLOEXEC,0600);
    if(fd<0) {fputs("PREVIEW-HOT-OFF RAM table unavailable\n",stderr);return 4;}
    size_t used=0;int ok=1;
    while(used<sizeof identity){
        ssize_t n=write(fd,(const char *)identity+used,sizeof identity-used);
        if(n<0&&errno==EINTR) continue;
        if(n<=0) {ok=0;break;}
        used+=(size_t)n;
    }
    if(fsync(fd)) ok=0;
    if(close(fd)) ok=0;
    if(!ok) {unlink(NX_HUD_RAM_TABLE);fputs("PREVIEW-HOT-OFF RAM table write failed\n",stderr);return 4;}
    static const char look[]="off";
    fd=open(NX_HUD_RAM_LOOK,O_WRONLY|O_CREAT|O_TRUNC|O_NOFOLLOW|O_CLOEXEC,0600);
    if(fd<0) {unlink(NX_HUD_RAM_TABLE);return 4;}
    ok=write(fd,look,sizeof look-1)==(ssize_t)(sizeof look-1)&&!fsync(fd);
    if(close(fd)) ok=0;
    if(!ok) {unlink(NX_HUD_RAM_TABLE);unlink(NX_HUD_RAM_LOOK);return 4;}
    unsigned int generation=0,old_strength=100;char old[256];
    nx_lut_read_selection_with_strength(NX_LUT_SELECTION,&generation,old,&old_strength);
    FILE *in=fopen(NX_LUT_COUNTER,"r");
    if(in) {unsigned int saved=0;if(fscanf(in,"%u",&saved)==1&&saved>generation) generation=saved;fclose(in);}
    if(++generation==0) generation=1;
    FILE *out=fopen(NX_LUT_COUNTER ".tmp","w");
    if(!out) return 4;
    ok=fprintf(out,"%u\n",generation)>=0;
    if(fclose(out)) ok=0;
    if(!ok||rename(NX_LUT_COUNTER ".tmp",NX_LUT_COUNTER)) return 4;
    out=fopen(NX_LUT_SELECTION ".tmp","w");
    if(!out) return 4;
    ok=fprintf(out,"%u %s %u\n",generation,NX_HUD_RAM_TABLE,0)>=0;
    if(fclose(out)) ok=0;
    if(!ok||rename(NX_LUT_SELECTION ".tmp",NX_LUT_SELECTION)) return 4;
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
    if(strncmp(path,prefix,length)||strlen(path)<=length+11||
       strcmp(path+strlen(path)-11,"/table.d4lut")) return 2;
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
    unsigned int generation=0,old_strength=100;char old[256];
    nx_lut_read_selection_with_strength(NX_LUT_SELECTION,&generation,old,&old_strength);
    FILE *in=fopen(NX_LUT_COUNTER,"r");
    if(in) {unsigned int saved=0;if(fscanf(in,"%u",&saved)==1&&saved>generation) generation=saved;fclose(in);}
    if(++generation==0) generation=1;
    FILE *out=fopen(NX_LUT_COUNTER ".tmp","w");
    if(!out) return 4;
    int ok=fprintf(out,"%u\n",generation)>=0;
    if(fclose(out)) ok=0;
    if(!ok||rename(NX_LUT_COUNTER ".tmp",NX_LUT_COUNTER)) return 4;
    out=fopen(NX_LUT_SELECTION ".tmp","w");
    if(!out) return 4;
    ok=fprintf(out,"%u %s %u\n",generation,path,strength)>=0;
    if(fclose(out)) ok=0;
    if(!ok||rename(NX_LUT_SELECTION ".tmp",NX_LUT_SELECTION)) return 4;
    int result=service_control("smartfilter-preview.sh","sync",0);
    printf("LUT_PREVIEW_HOT_RESTORE path=%s strength=%u rc=%d\n",path,strength,result);
    return result;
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
            if(!access(NX_LUT_RAM_MARKER,F_OK)||!access("/var/run/nx300m-preview-backend",F_OK)||nx_lut_hook_ready()) {
                char *off[]={argv[0],"disable",NULL};return action(2,off);
            }
            /* A stock boot is the LUT being off, not the user changing the
             * preview preference; leave the saved preference untouched so a
             * later apply restores preview per that preference. */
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
            return result?result:stage(path,strength);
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
        if(!nx_lut_read_selection_with_strength(NX_LUT_SELECTION,&generation,path,&strength)) {
            fputs("LUT_OFF select a look before enabling its preview\n",stderr);return 3;
        }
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
        /* Ordinary Off drains the same native preview session as restore,
         * without attaching a second time just to export diagnostics. The
         * wrapper's `pause` keeps the user's preview preference: suspending
         * preview with the LUT is not the user turning preview off. */
        result=service_control("smartfilter-preview.sh","pause",1);
        if(result) { fputs("LUT_OFF_FAILED preview stop incomplete\n",stderr);nx_lut_journal("disable-failed","preview stop incomplete");return result; }
        if(!access(NX_LUT_RAM_MARKER,F_OK)||nx_lut_hook_ready()) {
            result=service_control("lut-load.sh","restore",0);
            if(result) { fputs("LUT_OFF_FAILED native Still restore incomplete\n",stderr);nx_lut_journal("disable-failed","still restore incomplete");return result; }
        }
        nx_lut_journal("disable","native_still_restored=true preview_processing=false");
        puts("LUT_DISABLED native_still_restored=true preview_processing=false");return 0;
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
    if (argc>=2 && (!strcmp(argv[1],"ready") || !strcmp(argv[1],"liveview-ready"))) return action(argc,argv);
    if (argc>=2 && !strcmp(argv[1],"stage-state")) return stage_state();
    /* Panel and HTTP requests share the same private runtime state. */
    int lock=nx_lut_lock(0,1);if (lock<0) return 4;
    int result=action(argc,argv);close(lock);return result;
}
