/* RAM-only runtime-settings installer (2026-11-08 rev2). Fixes B1-B4:
 * B1: main_thread selected from attach list; libc opened and verified.
 * B2: region+symbol addresses; full config copy; RX/RW mprotect; cacheflush.
 * B4: existing install detected by slot value; remove restores both slots;
 *     patch_attempted set before first write; keyed recovery. */
#define _GNU_SOURCE
#define _LARGEFILE64_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <dirent.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/file.h>
#include <sys/vfs.h>
#include <elf.h>
#include <errno.h>
#include <sys/ptrace.h>
#include <sys/wait.h>
#include <signal.h>
#include <time.h>
#include "settings_runtime_stock.h"
#include "settings_runtime_blob.h"
extern int __fxstat64(int,int,struct stat64 *);
extern unsigned long long old_strtoull(const char *,char **,int) __asm__("strtoull");
extern unsigned long old_strtoul(const char *,char **,int) __asm__("strtoul");
extern long old_strtol(const char *,char **,int) __asm__("strtol");
extern int old_sscanf(const char *,const char *,...) __asm__("sscanf");
#define strtoull old_strtoull
#define strtoul old_strtoul
#define strtol old_strtol
#define sscanf old_sscanf
/* Reuse the shared verified-file proof cache; cold misses still run the
 * original full-file SHA-256 and post-read identity check. */
#define NX_ADMISSION_CACHE_BUILD 0x53525431U
static int admission_file_hash_path(int,unsigned,const char *,const char *);
#define NX_LOADER_FILE_HASH_PATH admission_file_hash_path
#include "live_loader_core.h"
#include "smartfilter_admission_cache.h"

struct runtime_config {uint32_t magic,abi;volatile uint32_t bootstrapped;
    uint32_t select_slot,orig_select,wrapper_addr,pt_func;
    volatile uint32_t pt_state;uint32_t pt_deadline;
    uint32_t key_entry,orig_key_handler,custom_enabled,launch_action,last_launch;
    char launch_cmd[128];char request_path[96];char bootstrap_marker[96];char seen[128];
    uint32_t menu_abi,menu_installed;};
#define CFG(field) (region + BLOB_NX_SETTINGS_CONFIG + offsetof(struct runtime_config,field))
/* power_only: install the Ecore select slot (which carries the UI_Set_Power_Timer
 * request polling and its 45 s watchdog) but leave the Custom key slot exactly
 * as stock found it and keep custom_enabled at zero, so nx-remote-controller's
 * own key path is never shadowed. A later full install upgrades in place. */
struct admitted {int mem;struct image libc,ecore;struct stat64 executable;
    unsigned long long start;uint32_t region;struct runtime_config config;int fixture;
    int installed,power_only;uint32_t handler_prot,key_prot;
    /* Coexistence with the shutter-safe RAM blob on the same select
     * slot: this layer may sit below its wrapper in the chain.
     * above_cfg is the shutter-safe config address in that case. */
    int below_shutter;uint32_t above_cfg;
    char fixture_exe[256];unsigned fixture_slot,fixture_pt,fixture_key_entry,fixture_key_orig;};
/* First fields of the shutter-safe RAM blob config (offsets mirror
 * shutter_safe_ram_config.h: select_slot at 12, orig_select at 16,
 * wrapper_addr at 20). Only chain fields are read or spliced. */
struct shutter_probe {uint32_t magic,abi,selection,select_slot,orig_select,wrapper_addr;};
#define NX_SHUTTER_SAFE_RAM_MAGIC_PROBE 0x4e585353U
/* Scan every candidate: uninstalled layers leave their config page
 * mapped, so an early hit may be stale. Only the config actually in
 * the live chain (wrapper is the slot value, orig points at us) counts. */
static int find_shutter_config(int mem,uint32_t slot_va,uint32_t live_slot,uint32_t my_wrapper,
                               uint32_t *cfg_addr,struct shutter_probe *out) {
    for(unsigned i=0;i<nmaps;i++){
        if(maps[i].inode||strcmp(maps[i].perm,"rw-p"))continue;
        if(maps[i].hi-maps[i].lo<sizeof(struct shutter_probe))continue;
        for(uint32_t base=maps[i].lo;base+sizeof(struct shutter_probe)<=maps[i].hi;base+=4096){
            struct shutter_probe probe;
            if(!read_exact(mem,&probe,sizeof probe,base))continue;
            if(probe.magic==NX_SHUTTER_SAFE_RAM_MAGIC_PROBE&&probe.abi==1&&probe.select_slot==slot_va&&
               probe.wrapper_addr==live_slot&&probe.orig_select==my_wrapper){
                *cfg_addr=base;*out=probe;return 1;}
        }
    }
    return 0;
}
static uint32_t address_prot(uint32_t address,uint32_t fallback) {
    for(unsigned i=0;i<nmaps;i++){
        if(address<maps[i].lo||address>=maps[i].hi)continue;
        const char *p=maps[i].perm;uint32_t prot=0;
        if(p[0]=='r')prot|=1;
        if(p[1]=='w')prot|=2;
        if(p[2]=='x')prot|=4;
        return prot?prot:fallback;
    }
    return fallback;
}
static int match(int mem,uint32_t at,const void *data,unsigned size) {
    unsigned char buf[4096];const unsigned char *p=data;
    while(size){unsigned n=size>sizeof buf?sizeof buf:size;if(!read_exact(mem,buf,n,at)||memcmp(buf,p,n))return 0;at+=n;p+=n;size-=n;}return 1;
}
static void close_target(struct admitted *t) {if(t->mem>=0)close(t->mem);if(t->libc.fd>=0)close(t->libc.fd);if(t->ecore.fd>=0)close(t->ecore.fd);}
static int executable(unsigned pid,struct stat64 *st,int auth,const struct admitted *t) {
    char path[64],exe[512];snprintf(path,sizeof path,"/proc/%u/exe",pid);
    ssize_t n=readlink(path,exe,sizeof exe-1);if(n<0)return 0;exe[n]=0;
    const char *want=t->fixture?t->fixture_exe:"/usr/bin/di-camera-app-nx300";
    if(strcmp(exe,want))return 0;
    int fd=open(path,O_RDONLY|O_CLOEXEC);if(fd<0)return 0;
    int ok=!__fxstat64(3,fd,st)&&S_ISREG(st->st_mode);
    if(ok&&auth&&!t->fixture)ok=admission_file_hash_path(fd,STOCK_APP_SIZE,STOCK_APP_SHA,exe);
    close(fd);return ok;
}
static int same_file(const struct stat64 *a,const struct stat64 *b) {
    return a->st_dev==b->st_dev&&a->st_ino==b->st_ino&&a->st_size==b->st_size&&
        a->st_mtim.tv_sec==b->st_mtim.tv_sec&&a->st_mtim.tv_nsec==b->st_mtim.tv_nsec;
}
static int app_bytes(const struct admitted *t,uint32_t at,unsigned n) {
    if(t->fixture)return 1;
    struct mapping *m=cover(at,n,0,1);
    return m&&m->inode==(unsigned long long)t->executable.st_ino&&
        m->devmajor==major(t->executable.st_dev)&&m->devminor==minor(t->executable.st_dev);
}
static int fixture_manifest(struct admitted *t) {
    const char *flag=getenv("NX_SETTINGS_RUNTIME_FIXTURE");
    t->fixture=flag&&!strcmp(flag,"1");
    if(!t->fixture)return 1;
    const char *path="/perf/settings-fixture.json";
    int fd=open(path,O_RDONLY);if(fd<0)return 0;
    char body[1024];ssize_t n=read(fd,body,(sizeof body)-1);close(fd);
    if(n<=0)return 0;
    body[n]=0;
    char exe[256]={0};unsigned slot=0,pt=0,entry=0,orig=0;
    /* Every numeric field is written as "key":"0x........". Locate the
     * needle, then start the number at the needle's trailing "0x". */
    static const char *const keys[]={"\"exe\":\"","\"slot\":\"0x","\"pt\":\"0x",
        "\"key_entry\":\"0x","\"key_orig\":\"0x"};
    char *p=strstr(body,keys[0]);
    if(!p)return 0;
    p+=strlen(keys[0]);
    for(int i=0;*p&&*p!='"'&&i<255;i++)exe[i]=*p++;
    unsigned *dst[4]={&slot,&pt,&entry,&orig};
    for(unsigned k=0;k<4;k++){
        p=strstr(body,keys[k+1]);
        if(!p)return 0;
        *dst[k]=strtoul(p+strlen(keys[k+1])-2,0,16);
    }
    snprintf(t->fixture_exe,sizeof t->fixture_exe,"%s",exe);
    t->fixture_slot=slot;t->fixture_pt=pt;t->fixture_key_entry=entry;t->fixture_key_orig=orig;
    return exe[0]&&slot&&pt&&entry&&orig;
}
static unsigned key_entry_addr(const struct admitted *t){return t->fixture?t->fixture_key_entry:NX_KEY_ENTRY;}
static int verify_stock_bytes(const struct admitted *t) {
    if(t->fixture)return 1;
    for(unsigned i=0;i<sizeof settings_checks/sizeof settings_checks[0];i++){
        const struct settings_check *c=&settings_checks[i];
        unsigned skip=0;
        if(!app_bytes(t,c->address,c->size)||!match(t->mem,c->address+skip,c->bytes+skip,c->size-skip))return 0;
    }
    return 1;
}
static int inspect(unsigned pid,struct admitted *t,int auth) {
    memset(t,0,sizeof *t);t->mem=t->libc.fd=t->ecore.fd=-1;
    if(!fixture_manifest(t))return 0;
    struct thread id;char path[64];
    if(!task_identity(pid,pid,&id))return 0;
    admission_cache_begin(pid,id.start,t->fixture);
    if(!executable(pid,&t->executable,auth,t)||!load_maps(pid))return 0;
    t->handler_prot=address_prot(NX_MENU_HANDLER,5);
    t->start=id.start;
    snprintf(path,sizeof path,"/proc/%u/mem",pid);t->mem=open(path,O_RDONLY|O_CLOEXEC);if(t->mem<0)return 0;
    /* B1: libc must be opened and verified for remote_syscall's svc. The
     * fixture links the same stock libc, so this applies to both modes. */
    if(!image_open(pid,"libc-2.13.so",STOCK_LIBC_SIZE,STOCK_LIBC_SHA,&t->libc)&&
       !image_open(pid,"libc.so.6",STOCK_LIBC_SIZE,STOCK_LIBC_SHA,&t->libc))return 0;
    if(!code_check(t->mem,t->libc.bias+STOCK_SVC,stock_svc))return 0;
    unsigned slot_addr,pt_func,key_entry;
    if(t->fixture){slot_addr=t->fixture_slot;pt_func=t->fixture_pt;key_entry=t->fixture_key_entry;}
    else{
        if(!image_open(pid,"libecore.so.1.2.0",ECORE_SIZE,ECORE_SHA,&t->ecore))return 0;
        slot_addr=t->ecore.bias+NX_SELECT_SLOT_OFF;pt_func=NX_PT_FUNC;key_entry=NX_KEY_ENTRY;
    }
    t->config.magic=0x4e585352;t->config.abi=1;
    t->config.select_slot=slot_addr;t->config.pt_func=pt_func;t->config.key_entry=key_entry;
    t->config.wrapper_addr=BLOB_NX_ECORE_SELECT_WRAPPER;
    if(!read_exact(t->mem,&t->config.orig_select,4,slot_addr))return 0;
    if(!read_exact(t->mem,&t->config.orig_key_handler,4,key_entry))return 0;
    t->key_prot=address_prot(key_entry,5);
    /* B4: an existing install is only "installed" if this layer is in
     * the live select chain. After a successful uninstall the page stays
     * mapped with a valid config, so matching the config page alone would
     * report a stale install and silently skip the real work. */
    t->region=0;t->installed=0;
    /* Every mapped config page is a candidate: uninstalled layers
     * leave theirs behind, so the first hit may be stale. A candidate
     * counts as installed only when this layer is in the live select
     * chain — on top, or below the shutter-safe wrapper whose
     * orig_select chains back to it. */
    {unsigned found=0;
    uint32_t sel=0;int sel_read=0;
    for(unsigned i=0;i<nmaps;i++){
        if(maps[i].inode||strcmp(maps[i].perm,"rw-p"))continue;
        if(maps[i].hi-maps[i].lo<sizeof(struct runtime_config))continue;
        struct runtime_config probe;
        /* The mapping may be merged with neighbours, so try every page. */
        for(uint32_t base=maps[i].lo;base+sizeof probe<=maps[i].hi;base+=4096){
            if(!read_exact(t->mem,&probe,sizeof probe,base))continue;
            if(probe.magic!=0x4e585352||probe.abi!=1||probe.select_slot!=slot_addr||
               base<BLOB_NX_SETTINGS_CONFIG)continue;
            struct runtime_config cand;
            if(!read_exact(t->mem,&cand,sizeof cand,base))continue;
            if(cand.magic!=0x4e585352||cand.abi!=1)continue;
            if(!sel_read)sel_read=read_exact(t->mem,&sel,4,slot_addr);
            uint32_t key=0;int member=0,below=0;uint32_t above_cfg=0;
            if(sel_read&&read_exact(t->mem,&key,4,cand.key_entry)){
                if(sel==cand.wrapper_addr)member=1;
                else{
                    struct shutter_probe above;
                    if(find_shutter_config(t->mem,slot_addr,sel,cand.wrapper_addr,&above_cfg,&above)){
                        member=1;below=1;
                    }
                }
            }
            if(member){
                /* A live layer from a different build has a different
                 * wrapper offset inside the config page. Adopting it would
                 * patch the wrong addresses with this build's offsets, while
                 * treating it as absent would stack a second layer. Refuse. */
                uint32_t expected_wrapper=base-BLOB_NX_SETTINGS_CONFIG+
                    BLOB_NX_ECORE_SELECT_WRAPPER;
                if(cand.wrapper_addr!=expected_wrapper){
                    fprintf(stderr,"FATAL: installed runtime layout differs "
                            "(wrapper %08x != expected %08x); refusing.\n",
                            cand.wrapper_addr,expected_wrapper);
                    return 0;
                }
                found=base-BLOB_NX_SETTINGS_CONFIG;
                t->config=cand;t->installed=1;
                t->key_prot=address_prot(cand.key_entry,5);
                t->below_shutter=below;t->above_cfg=above_cfg;
                break;
            }
        }
        if(found)break;
    }
    /* No member candidate: keep the preset config above, whose
     * orig_select is the live slot read at inspect time. Adopting a
     * stale candidate's config instead would resurrect its old
     * predecessor and bypass a layer inserted since (the shutter
     * wrapper) on a fresh install. */
    if(found)t->region=found;
    }
    if(!verify_stock_bytes(t))return 0;
    if(auth)admission_cache_save();
    return 1;
}
static int cacheflush(struct stopped *thread,uint32_t svc,uint32_t address,unsigned size) {
    uint32_t args[6]={address,address+size,0,0,0,0},rc;
    return remote_syscall(thread,svc,0xf0002,args,&rc)&&!kernel_error(rc);
}
static int menu_mprotect(struct stopped *thread,uint32_t svc,uint32_t address,unsigned prot) {
    uint32_t args[6]={address&~4095u,4096,prot,0,0,0},rc;
    return remote_syscall(thread,svc,125,args,&rc)&&!kernel_error(rc);
}
/* Write a key-entry pointer on a stopped target and restore the page's
 * original permission (a .data page must stay rw- instead of becoming
 * r-x; a .text page must return to r-x after the write). */
static int patch_key_entry(unsigned pid,const struct admitted *t,struct stopped *thread,
                           uint32_t address,uint32_t value) {
    uint32_t args[6]={address&~4095u,4096,3,0,0,0},rc;
    if(!remote_syscall(thread,t->libc.bias+STOCK_SVC,125,args,&rc)||kernel_error(rc))return 0;
    int ok=poke(pid,address,&value,4)&&match(t->mem,address,&value,4);
    uint32_t prot=t->key_prot?t->key_prot:5;
    if(ok&&(prot&4))ok=cacheflush(thread,t->libc.bias+STOCK_SVC,address,4);
    uint32_t restore[6]={address&~4095u,4096,prot,0,0,0};
    if(!remote_syscall(thread,t->libc.bias+STOCK_SVC,125,restore,&rc)||kernel_error(rc))ok=0;
    return ok;
}
static int key_entry_state_matches(unsigned pid,const struct admitted *t,uint32_t address,
                                   uint32_t value,uint32_t prot) {
    if(!load_maps(pid))return 0;
    if(address_prot(address,0xffffffffu)!=prot)return 0;
    return match(t->mem,address,&value,4);
}
/* Upgrade rollback must repair both the pointer and its page permission:
 * patch_key_entry can fail after the write or after leaving the page RW. */
static int restore_key_entry(unsigned pid,const struct admitted *t,struct stopped *thread,
                             uint32_t address,uint32_t value) {
    uint32_t prot=t->key_prot?t->key_prot:5;
    if(key_entry_state_matches(pid,t,address,value,prot))return 1;
    uint32_t args[6]={address&~4095u,4096,3,0,0,0},rc;
    if(!remote_syscall(thread,t->libc.bias+STOCK_SVC,125,args,&rc)||kernel_error(rc))return 0;
    int ok=poke(pid,address,&value,4)&&match(t->mem,address,&value,4);
    if(ok&&(prot&4))ok=cacheflush(thread,t->libc.bias+STOCK_SVC,address,4);
    uint32_t restore[6]={address&~4095u,4096,prot,0,0,0};
    if(!remote_syscall(thread,t->libc.bias+STOCK_SVC,125,restore,&rc)||kernel_error(rc))ok=0;
    if(ok&&!key_entry_state_matches(pid,t,address,value,prot))ok=0;
    return ok;
}
static int restore_config_word(unsigned pid,const struct admitted *t,uint32_t address,uint32_t value) {
    (void)poke(pid,address,&value,4);
    uint32_t actual=0;
    return read_exact(t->mem,&actual,4,address)&&actual==value;
}
static int menu_poke_data(unsigned pid,uint32_t address,uint32_t value) {
    /* The Settings tables live in the stock writable .data segment. */
    return poke(pid,address,&value,4);
}
#define MENU_TABLE_COUNT (sizeof nx_menu_tables/sizeof nx_menu_tables[0])
#define MENU_STOCK 0
#define MENU_PATCHED 1
#define MENU_PARTIAL 2
#define MENU_NO_ABI 3

static int menu_state(const struct admitted *t,uint32_t region) {
    if(!region)return MENU_STOCK;
    unsigned char handler[8];
    if(!read_exact(t->mem,handler,sizeof handler,NX_MENU_HANDLER))return MENU_PARTIAL;
    int handler_stock=!memcmp(handler,stock_menu_prologue,sizeof handler);
    int handler_patch=((uint32_t *)handler)[0]==0xe51ff004u&&
        ((uint32_t *)handler)[1]==region+BLOB_NX_MENU_HANDLER;
    uint32_t shadow=region+BLOB_NX_MENU_SHADOW;
    int all_stock=1,all_patch=1;
    for(unsigned i=0;i<MENU_TABLE_COUNT;i++){
        uint32_t item=nx_menu_tables[i]+3*32,count=0,child=0;
        if(!read_exact(t->mem,&count,4,item+0x0c)||!read_exact(t->mem,&child,4,item+0x10))
            return MENU_PARTIAL;
        if(count!=23||child!=NX_MENU_CHILD)all_stock=0;
        if(count!=24||child!=shadow)all_patch=0;
    }
    if(handler_stock&&all_stock)return MENU_STOCK;
    if(handler_patch&&all_patch)return MENU_PATCHED;
    return MENU_PARTIAL;
}

static int menu_set_installed(unsigned pid,const struct admitted *t,uint32_t region,unsigned value) {
    uint32_t at=region+BLOB_NX_SETTINGS_CONFIG+offsetof(struct runtime_config,menu_installed);
    return poke(pid,at,&value,4)&&match(t->mem,at,&value,4);
}
static int menu_restore_handler(unsigned pid,const struct admitted *t,struct stopped *thread) {
    unsigned char handler[8];
    if(!read_exact(t->mem,handler,sizeof handler,NX_MENU_HANDLER))return 0;
    if(!memcmp(handler,stock_menu_prologue,sizeof handler))
        return menu_mprotect(thread,t->libc.bias+STOCK_SVC,NX_MENU_HANDLER,
                             t->handler_prot?t->handler_prot:5);
    for(unsigned i=0;i<nstops;i++){
        uint32_t pc=stops[i].regs.r[15];
        if(pc>=NX_MENU_HANDLER&&pc<NX_MENU_HANDLER+8){
            fprintf(stderr,"Menu handler prologue in flight; restore deferred.\n");
            return 0;
        }
    }
    if(!menu_mprotect(thread,t->libc.bias+STOCK_SVC,NX_MENU_HANDLER,3))return 0;
    int ok=poke(pid,NX_MENU_HANDLER,stock_menu_prologue,8);
    if(ok)ok=cacheflush(thread,t->libc.bias+STOCK_SVC,NX_MENU_HANDLER,8);
    if(!menu_mprotect(thread,t->libc.bias+STOCK_SVC,NX_MENU_HANDLER,
                       t->handler_prot?t->handler_prot:5))ok=0;
    unsigned char check[8];
    if(!read_exact(t->mem,check,sizeof check,NX_MENU_HANDLER)||
       memcmp(check,stock_menu_prologue,sizeof check))ok=0;
    return ok;
}

/* Restore both fields of every item that is not exactly stock, including a
 * half-written count=24/child=stock row. Verify every readback. */
static int menu_restore_tables(unsigned pid,const struct admitted *t) {
    int ok=1;
    for(unsigned i=0;i<MENU_TABLE_COUNT;i++){
        uint32_t item=nx_menu_tables[i]+3*32,count=0,child=0;
        if(!read_exact(t->mem,&count,4,item+0x0c)||!read_exact(t->mem,&child,4,item+0x10)){
            ok=0;continue;
        }
        if(count==23&&child==NX_MENU_CHILD)continue;
        if(!menu_poke_data(pid,item+0x0c,23)||!menu_poke_data(pid,item+0x10,NX_MENU_CHILD)){
            ok=0;continue;
        }
        uint32_t back_count=0,back_child=0;
        if(!read_exact(t->mem,&back_count,4,item+0x0c)||back_count!=23||
           !read_exact(t->mem,&back_child,4,item+0x10)||back_child!=NX_MENU_CHILD)
            ok=0;
    }
    return ok;
}

static int menu_restore(unsigned pid,const struct admitted *t,struct stopped *thread,uint32_t region) {
    int state=menu_state(t,region);
    if(state==MENU_STOCK)return 1;
    if(state==MENU_NO_ABI)return 0;
    int handler_ok=menu_restore_handler(pid,t,thread);
    int tables_ok=menu_restore_tables(pid,t);
    return handler_ok&&tables_ok;
}

/* Record the exact pre-write values. A failed second field write must restore
 * both fields; a failed handler write must restore the complete prologue and
 * the original text permission. Return 1=installed, 0=clean refusal,
 * -1=recovery failed (caller must poison the transaction). */
static int menu_install(unsigned pid,struct admitted *t,struct stopped *thread,uint32_t region) {
    uint32_t label=region+BLOB_NX_MENU_LABEL,dummy=region+BLOB_NX_MENU_DUMMY;
    uint32_t shadow=region+BLOB_NX_MENU_SHADOW;
    uint32_t orig_count[MENU_TABLE_COUNT],orig_child[MENU_TABLE_COUNT];
    unsigned char touched[MENU_TABLE_COUNT],rows[24*32];
    memset(touched,0,sizeof touched);
    for(unsigned i=0;i<nstops;i++){
        uint32_t pc=stops[i].regs.r[15];
        if(pc>=NX_MENU_HANDLER&&pc<NX_MENU_HANDLER+8){
            fprintf(stderr,"Menu handler prologue in flight; retry without changing target.\n");
            return 0;
        }
    }
    if(!match(t->mem,NX_MENU_HANDLER,stock_menu_prologue,8))return 0;
    for(unsigned i=0;i<MENU_TABLE_COUNT;i++){
        uint32_t item=nx_menu_tables[i]+3*32,w0=0,w1=0,w2=0;
        if(!read_exact(t->mem,&w0,4,item+4)||!read_exact(t->mem,&w1,4,item+0x0c)||
           !read_exact(t->mem,&w2,4,item+0x10))return 0;
        if(w0!=0x0023315cu||w1!=23u||w2!=NX_MENU_CHILD)return 0;
        orig_count[i]=w1;orig_child[i]=w2;
    }
    memcpy(rows,stock_menu_source,23*32);
    memset(rows+23*32,0,32);
    memcpy(rows+23*32,&label,4);
    memcpy(rows+23*32+8,&(uint32_t){NX_MENU_ID},4);
    memcpy(rows+23*32+0x10,&dummy,4);
    if(!poke(pid,shadow,rows,sizeof rows))return 0;
    if(!menu_mprotect(thread,t->libc.bias+STOCK_SVC,NX_MENU_HANDLER,3))return 0;
    int handler_touched=1;
    uint32_t patch[2]={0xe51ff004u,region+BLOB_NX_MENU_HANDLER};
    int ok;
    if(t->fixture&&getenv("NX_SETTINGS_RUNTIME_FAIL_MENU_HANDLER")){
        /* Fixture-only half-write: publish the first word, then fail. */
        ok=poke(pid,NX_MENU_HANDLER,&patch[0],4);ok=0;
    }else{
        ok=poke(pid,NX_MENU_HANDLER,patch,8)&&
           match(t->mem,NX_MENU_HANDLER,patch,8)&&
           cacheflush(thread,t->libc.bias+STOCK_SVC,NX_MENU_HANDLER,8);
    }
    if(!menu_mprotect(thread,t->libc.bias+STOCK_SVC,NX_MENU_HANDLER,
                      t->handler_prot?t->handler_prot:5))ok=0;
    if(ok){
        for(unsigned i=0;i<MENU_TABLE_COUNT;i++){
            uint32_t item=nx_menu_tables[i]+3*32,count=0,child=0;
            touched[i]=1;
            if(!menu_poke_data(pid,item+0x0c,24)||
               (t->fixture&&getenv("NX_SETTINGS_RUNTIME_FAIL_MENU_CHILD")&&i==0)||
               !menu_poke_data(pid,item+0x10,shadow)||
               !read_exact(t->mem,&count,4,item+0x0c)||count!=24||
               !read_exact(t->mem,&child,4,item+0x10)||child!=shadow){
                ok=0;break;
            }
        }
    }
    if(ok)return 1;
    int restored=1;
    for(unsigned i=0;i<MENU_TABLE_COUNT;i++){
        if(!touched[i])continue;
        uint32_t item=nx_menu_tables[i]+3*32,count=0,child=0;
        if(!menu_poke_data(pid,item+0x0c,orig_count[i])||
           !menu_poke_data(pid,item+0x10,orig_child[i])||
           !read_exact(t->mem,&count,4,item+0x0c)||count!=orig_count[i]||
           !read_exact(t->mem,&child,4,item+0x10)||child!=orig_child[i])
            restored=0;
    }
    if(handler_touched&&!menu_restore_handler(pid,t,thread))restored=0;
    return restored?0:-1;
}
/* install: 0 = uninstall, 1 = full install (key slot + select slot),
 *          2 = power-only (select slot only, custom_enabled stays 0). */
static int mutate(unsigned pid,unsigned install,int power_only,int menu) {
    struct admitted t;memset(&t,0,sizeof t);t.mem=t.libc.fd=t.ecore.fd=-1;t.power_only=power_only;
    int rc=3,patch_attempted=0,menu_patched=0;uint32_t region=0;struct stopped *main_thread=NULL;
    const char *stage="running-file-admission";
    if(!inspect(pid,&t,1))goto done;
    stage="all-thread-attach";if(!attach_all(pid))goto done;
    {struct thread id;struct stat64 st;
    if(!task_identity(pid,pid,&id)||id.start!=t.start||!executable(pid,&st,0,&t)||!same_file(&st,&t.executable)||!load_maps(pid))goto done;}
    for(unsigned i=0;i<nstops;i++)if(stops[i].tid==pid)main_thread=&stops[i];
    if(!main_thread){fprintf(stderr,"Main thread not in attach list.\n");goto done;}
    if(!t.fixture&&!code_check(t.mem,t.libc.bias+STOCK_SVC,stock_svc))goto done;
    struct admitted stopped;
    if(!inspect(pid,&stopped,0)){close_target(&stopped);goto done;}
    if(stopped.start!=t.start||!same_file(&stopped.executable,&t.executable)){close_target(&stopped);goto done;}
    t.region=stopped.region;t.config=stopped.config;
    t.handler_prot=stopped.handler_prot;t.key_prot=stopped.key_prot;
    t.below_shutter=stopped.below_shutter;t.above_cfg=stopped.above_cfg;close_target(&stopped);
    /* CFG() addresses are relative to the installed region; the local
     * `region` is only filled on the fresh-install path, so seed it here or
     * the reinstall branch writes page 0. */
    region=t.region;
    if(t.region){
        stage="existing-install";
        if(!install){
            /* A menu installed by the explicit entry must be removed even
             * when the caller runs the ordinary uninstall command. A failed
             * readback never becomes a claimed success. Do not probe the
             * fixed stock addresses unless this runtime owns a menu row. */
            int menu_ok=1;
            if(t.config.menu_installed){
                menu_ok=menu_restore(pid,&t,main_thread,t.region);
                if(menu_ok)menu_ok=menu_set_installed(pid,&t,t.region,0);
            }
            unsigned orig_sel=t.config.orig_select,orig_key=t.config.orig_key_handler;
            /* Below the shutter-safe layer, splice this layer out of
             * the chain above it instead of overwriting the live slot
             * word that now belongs to that layer. */
            uint32_t sel_back_at=t.below_shutter
                ? t.above_cfg+offsetof(struct shutter_probe,orig_select)
                : t.config.select_slot;
            if(!poke(pid,sel_back_at,&orig_sel,4)||!match(t.mem,sel_back_at,&orig_sel,4)){
                fprintf(stderr,"FATAL: select slot restore failed.\n");rc=5;}
            if(!patch_key_entry(pid,&t,main_thread,t.config.key_entry,orig_key)){
                fprintf(stderr,"FATAL: key entry restore failed.\n");rc=5;}
            /* Read both slots back through the live mapping, not the local
             * copy, so the restore is proven against target memory. */
            unsigned back_sel=0,back_key=0;
            if(!read_exact(t.mem,&back_sel,4,sel_back_at)||back_sel!=orig_sel){
                fprintf(stderr,"FATAL: select slot readback %08x != %08x.\n",back_sel,orig_sel);rc=5;}
            if(!read_exact(t.mem,&back_key,4,t.config.key_entry)||back_key!=orig_key){
                fprintf(stderr,"FATAL: key entry readback %08x != %08x.\n",back_key,orig_key);rc=5;}
            if(!menu_ok){fprintf(stderr,"FATAL: menu restore incomplete.\n");rc=5;}
            if(rc!=5)printf("restored select=%08x key=%08x\n",back_sel,back_key);
            if(rc==5)goto done;
            rc=0;goto done;
        }
        if(menu){
            /* Explicit menu entry: do not change custom_enabled or either key
             * slot. The runtime was already published by power-only/full. */
            if(t.config.menu_abi!=1){
                fprintf(stderr,"Menu runtime ABI unavailable in the installed region.\n");rc=6;goto done;
            }
            int state=menu_state(&t,t.region);
            if(state==MENU_PATCHED){
                /* A fully patched table can belong to another module. Only
                 * this runtime's marker proves ownership; never adopt it. */
                if(!t.config.menu_installed){rc=6;goto done;}
                if(!menu_set_installed(pid,&t,t.region,1)){
                    if(!menu_restore(pid,&t,main_thread,t.region))transaction_poisoned=1;
                    rc=5;goto done;
                }
                menu_patched=1;rc=0;goto done;
            }
            if(state==MENU_PARTIAL){
                /* Only repair a partial state owned by this runtime. A bare
                 * fixture/other module must not be overwritten. */
                if(!t.config.menu_installed){rc=6;goto done;}
                if(!menu_restore(pid,&t,main_thread,t.region)||
                   !menu_set_installed(pid,&t,t.region,0)){
                    transaction_poisoned=1;rc=5;goto done;
                }
            }
            int mr=menu_install(pid,&t,main_thread,t.region);
            if(mr!=1){if(mr<0)transaction_poisoned=1;rc=mr<0?5:6;goto done;}
            if(!menu_set_installed(pid,&t,t.region,1)){
                menu_restore(pid,&t,main_thread,t.region);
                transaction_poisoned=1;rc=5;goto done;
            }
            menu_patched=1;rc=0;goto done;
        }
        unsigned key=0,orig=t.config.orig_key_handler;
        if(!read_exact(t.mem,&key,4,t.config.key_entry))goto done;
        if(power_only){
            /* Re-asserting power-only must not touch the Custom key slot;
             * a power-only install must still have the stock key pointer,
             * while an existing full install keeps its own handler. */
            if(key==orig){
                unsigned zero=0,actual=0;
                if(!poke(pid,CFG(custom_enabled),&zero,4)||
                   !read_exact(t.mem,&actual,4,CFG(custom_enabled))||actual!=0)goto done;
            } else if(key!=t.region+BLOB_NX_SETTINGS_CUSTOM_HANDLER){
                fprintf(stderr,"FATAL: power-only install found a foreign key slot.\n");rc=5;goto done;
            }
            rc=0;goto done;
        }
        /* Full install/upgrade on an existing layer: a power-only layer has
         * the stock key pointer, so patch the key entry and arm launch_action
         * exactly like a fresh full install; an already-full layer is
         * idempotent. */
        {
            uint32_t wrapper=t.region+BLOB_NX_SETTINGS_CUSTOM_HANDLER;
            uint32_t old_key=key,old_custom=t.config.custom_enabled,old_action=t.config.launch_action;
            int key_patched=0;
            if(key==orig){
                if(!patch_key_entry(pid,&t,main_thread,t.config.key_entry,wrapper)){
                    int restored=restore_key_entry(pid,&t,main_thread,t.config.key_entry,old_key);
                    uint32_t check_custom=0,check_action=0;
                    if(!read_exact(t.mem,&check_custom,4,CFG(custom_enabled))||check_custom!=old_custom||
                       !read_exact(t.mem,&check_action,4,CFG(launch_action))||check_action!=old_action)
                        restored=0;
                    if(!restored)transaction_poisoned=1;
                    goto done;
                }
                key_patched=1;
            } else if(key!=wrapper){
                fprintf(stderr,"FATAL: key slot holds an unknown handler; full install refused.\n");rc=5;goto done;
            }
            uint32_t one=1,actual=0;
            int ok=poke(pid,CFG(custom_enabled),&one,4)&&
                   poke(pid,CFG(launch_action),&one,4)&&
                   read_exact(t.mem,&actual,4,CFG(custom_enabled))&&actual==1&&
                   read_exact(t.mem,&actual,4,CFG(launch_action))&&actual==1;
            if(!ok){
                int restored=1;
                if(key_patched&&!restore_key_entry(pid,&t,main_thread,t.config.key_entry,old_key))restored=0;
                if(!restore_config_word(pid,&t,CFG(custom_enabled),old_custom))restored=0;
                if(!restore_config_word(pid,&t,CFG(launch_action),old_action))restored=0;
                uint32_t check_key=0,check_custom=0,check_action=0;
                if(!read_exact(t.mem,&check_key,4,t.config.key_entry)||check_key!=old_key||
                   !read_exact(t.mem,&check_custom,4,CFG(custom_enabled))||check_custom!=old_custom||
                   !read_exact(t.mem,&check_action,4,CFG(launch_action))||check_action!=old_action||
                   (restored&&!key_entry_state_matches(pid,&t,t.config.key_entry,old_key,
                                                       t.key_prot?t.key_prot:5)))
                    restored=0;
                if(!restored)transaction_poisoned=1;
                goto done;
            }
            rc=0;goto done;
        }
    }
    if(!install){rc=0;goto done;}
    {uint32_t args[6]={0,sizeof settings_blob,3,0x22,0xffffffff,0};
    stage="private-mmap";
    if(!remote_syscall(main_thread,t.libc.bias+STOCK_SVC,192,args,&region)||kernel_error(region)||region%4096)goto done;}
    if(!load_maps(pid)||!cover(region,sizeof settings_blob,1,0))goto done;
    if(!poke(pid,region,settings_blob,sizeof settings_blob))goto done;
    stage="config-init";
    {struct runtime_config cfg=t.config;
        cfg.magic=0x4e585352;cfg.abi=1;cfg.bootstrapped=0;
        cfg.wrapper_addr=region+BLOB_NX_ECORE_SELECT_WRAPPER;
        cfg.custom_enabled=power_only?0u:1u;cfg.launch_action=power_only?0u:1u;
        cfg.last_launch=0;cfg.pt_state=0;cfg.pt_deadline=0;cfg.menu_abi=1;cfg.menu_installed=0;
        if(t.fixture)snprintf(cfg.launch_cmd,sizeof cfg.launch_cmd,"echo ok >> /perf/custom-launch");
        else snprintf(cfg.launch_cmd,sizeof cfg.launch_cmd,"/mnt/mmc/nx300m-mod/panel.sh settings");
        snprintf(cfg.request_path,sizeof cfg.request_path,"/var/run/nx300m-settings-request");
        snprintf(cfg.bootstrap_marker,sizeof cfg.bootstrap_marker,"/var/run/nx300m-settings-bootstrap");
        memset(cfg.seen,0,sizeof cfg.seen);
        if(!poke(pid,region+BLOB_NX_SETTINGS_CONFIG,&cfg,sizeof cfg))goto done;}
    stage="cacheflush-rx";
    {if(!cacheflush(main_thread,t.libc.bias+STOCK_SVC,region,BLOB___DATA_START))goto done;
        {uint32_t rx[6]={region,BLOB___DATA_START,5,0,0,0},r0;
        if(!remote_syscall(main_thread,t.libc.bias+STOCK_SVC,125,rx,&r0)||kernel_error(r0))goto done;}}
    if(menu){
        stage="menu-patch";
        int mr=menu_install(pid,&t,main_thread,region);
        if(mr!=1){
            if(mr<0)transaction_poisoned=1;
            fprintf(stderr,mr<0?"NXMOD menu recovery incomplete.\n":
                    "NXMOD menu patch refused; stock Settings unchanged.\n");
            rc=mr<0?5:6;goto done;
        }
        if(!menu_set_installed(pid,&t,region,1)){
            menu_restore(pid,&t,main_thread,region);
            transaction_poisoned=1;rc=5;goto done;
        }
        menu_patched=1;
        fprintf(stderr,"NXMOD menu row installed in the stock Settings table.\n");
    }
    if(power_only){
        /* Power-only leaves the Custom key slot untouched: nx-remote-controller
         * keeps its own passive key path and there is no second owner. */
        stage="select-slot-patch";
        {unsigned wrapper=region+BLOB_NX_ECORE_SELECT_WRAPPER;
        if(!poke(pid,t.config.select_slot,&wrapper,4))goto done;
        if(!match(t.mem,t.config.select_slot,&wrapper,4))goto done;}
        t.region=region;rc=0;goto done;
    }
    stage="key-table-patch";
    {patch_attempted=1;
        unsigned wrapper=region+BLOB_NX_SETTINGS_CUSTOM_HANDLER;
        if(!patch_key_entry(pid,&t,main_thread,key_entry_addr(&t),wrapper))goto done;}
    stage="select-slot-patch";
    {unsigned wrapper=region+BLOB_NX_ECORE_SELECT_WRAPPER;
        /* Fixture-only fault injection: refuse the final slot write after the
         * key slot was already changed. That is the real failure shape B4 is
         * about, and it must roll the key slot back and report failure. */
        if(t.fixture&&getenv("NX_SETTINGS_RUNTIME_FAIL_SELECT"))
            {fprintf(stderr,"Injected fault before select-slot patch.\n");goto done;}
        if(!poke(pid,t.config.select_slot,&wrapper,4))goto done;
        if(!match(t.mem,t.config.select_slot,&wrapper,4))goto done;}
    t.region=region;rc=0;
done:
    if(rc&&menu_patched&&!menu_restore(pid,&t,main_thread,region))transaction_poisoned=1;
    if(rc&&patch_attempted){
        unsigned orig_sel=t.config.orig_select,orig_key=t.config.orig_key_handler;
        if(!poke(pid,t.config.select_slot,&orig_sel,4)||!match(t.mem,t.config.select_slot,&orig_sel,4))
            transaction_poisoned=1;
        if(!patch_key_entry(pid,&t,main_thread,key_entry_addr(&t),orig_key))
            transaction_poisoned=1;
    }
    close_target(&t);
    if(transaction_poisoned){fprintf(stderr,"FATAL: recovery incomplete; no success claimed.\n");return 5;}
    if(!detach_all())return 5;
    if(rc)fprintf(stderr,"Runtime settings refused at %s (errno=%d), exit=%d.\n",stage,errno,rc);
    else printf("%u %u %u region=%08x key=%08x power_only=%d menu=%d\n",
                pid,install,region?1u:0u,region,key_entry_addr(&t),power_only,
                menu_patched);
    return rc;
}
static void menu_readback(unsigned target_pid,const struct admitted *t) {
    printf("pid=%u start=%llu region=%08x menu_abi=%u menu_installed=%u\n",
           target_pid,t->start,t->region,t->region?t->config.menu_abi:0u,
           t->region?t->config.menu_installed:0u);
    if(!t->region)printf("region=0 (runtime page no longer owned)\n");
    unsigned char handler[8];
    if(read_exact(t->mem,handler,sizeof handler,NX_MENU_HANDLER)){
        printf("handler=");
        for(unsigned i=0;i<sizeof handler;i++)printf("%02x",handler[i]);
        printf("\n");
    }else printf("handler=read-failed\n");
    for(unsigned i=0;i<MENU_TABLE_COUNT;i++){
        uint32_t item=nx_menu_tables[i]+3*32,count=0,child=0;
        if(read_exact(t->mem,&count,4,item+0x0c)&&read_exact(t->mem,&child,4,item+0x10))
            printf("table=%08x count=%u child=%08x\n",nx_menu_tables[i],count,child);
        else printf("table=%08x read-failed\n",nx_menu_tables[i]);
    }
}
static int scan_camera(const char *want_exe,unsigned *pid_out) {
    DIR *d=opendir("/proc");if(!d)return 0;
    struct dirent *e;unsigned found=0,pid=0;
    while((e=readdir(d))){unsigned candidate;if(!decimal(e->d_name,&candidate))continue;
        char path[64],exe[512];snprintf(path,sizeof path,"/proc/%u/exe",candidate);
        ssize_t n=readlink(path,exe,sizeof exe-1);if(n<0)continue;exe[n]=0;
        if(strcmp(exe,want_exe))continue;
        fprintf(stderr,"  match %u %s\n",candidate,exe);
        pid=candidate;found++;}
    closedir(d);
    if(found!=1){fprintf(stderr,"scan: found=%u\n",found);return 0;}
    *pid_out=pid;return 1;
}
static int supervised(unsigned pid,unsigned install,int power_only,const char *menu_exe) {
    struct statfs fs;if(statfs("/var/run",&fs)||((unsigned long)fs.f_type!=0x01021994UL&&(unsigned long)fs.f_type!=0x858458f6UL))return 69;
    int guard=open("/var/run/nx300m-settings-runtime.lock",O_RDWR|O_CREAT|O_CLOEXEC|O_NOFOLLOW,0600);
    struct stat64 st;
    if(guard<0||__fxstat64(3,guard,&st)||!S_ISREG(st.st_mode)){if(guard>=0)close(guard);return 4;}
    /* One-shot menu registration can coincide with Auto ISO, safe shutter
     * or power restoration. Wait only for a busy guard, before any attach.
     * Resolve the unique camera after the wait so no stale PID is reused. */
    unsigned waits=0;
    while(flock(guard,LOCK_EX|LOCK_NB)){
        if(!menu_exe||errno!=EWOULDBLOCK||waits>=50){close(guard);return 4;}
        struct timespec pause={0,100000000};
        nanosleep(&pause,NULL);
        waits++;
    }
    if(menu_exe&&!scan_camera(menu_exe,&pid)){close(guard);return 69;}
    pid_t child=fork();if(child<0){close(guard);return 3;}
    if(!child){
        signal(SIGUSR1,request_abort);signal(SIGTERM,request_abort);signal(SIGINT,request_abort);signal(SIGPIPE,SIG_IGN);
        exit(mutate(pid,install,power_only,menu_exe!=NULL));
    }
    int status;unsigned long long deadline=now_ms()+20000;
    while(now_ms()<deadline){pid_t n=waitpid(child,&status,WNOHANG);if(n==child){close(guard);return WIFEXITED(status)?WEXITSTATUS(status):5;}
        if(n<0&&errno!=EINTR)break;
        struct timespec pause={0,10000000};nanosleep(&pause,NULL);}
    kill(child,SIGUSR1);close(guard);
    fprintf(stderr,"Runtime-settings worker %u still owns guard; do not kill it.\n",(unsigned)child);return 5;
}
int main(int argc,char **argv) {
    unsigned pid=0,mode;int power_only=0,menu_install=0,menu_status=0,menu_read=0;
    /* Fixture mode must still select exactly one process: the manifest's exe.
     * A NULL filter (the earlier revision) counted every numeric /proc entry. */
    struct admitted fixture;memset(&fixture,0,sizeof fixture);
    fixture.mem=fixture.libc.fd=fixture.ecore.fd=-1;
    if(!fixture_manifest(&fixture)){fprintf(stderr,"No fixture manifest (/perf/settings-fixture.json).\n");return 69;}
    const char *want_exe=fixture.fixture?fixture.fixture_exe:"/usr/bin/di-camera-app-nx300";
    fprintf(stderr,"scan: fixture=%d want=%s\n",fixture.fixture,want_exe);
    for(int i=1;i<argc;){
        if(!strcmp(argv[i],"--power-only")){
            power_only=1;
        }else if(!strcmp(argv[i],"--menu-install")){
            menu_install=1;power_only=1;
        }else if(!strcmp(argv[i],"--menu-status")){
            menu_status=1;
        }else if(!strcmp(argv[i],"--menu-readback")){
            menu_read=1;
        }else{i++;continue;}
        for(int j=i;j<argc-1;j++)argv[j]=argv[j+1];
        argc--;
    }
    if((menu_install&&menu_status)||(menu_install&&menu_read)||
       (menu_status&&menu_read))return 64;
    if((menu_status||menu_read)&&power_only)return 64;
    if(menu_status){
        if(argc!=1)return 64;
        if(!scan_camera(want_exe,&pid))return 69;
        struct admitted t;int ok=inspect(pid,&t,0);
        if(!ok){fprintf(stderr,"menu status: process inspection failed.\n");close_target(&t);return 69;}
        int state=MENU_STOCK;
        if(t.region&&t.config.menu_installed)state=menu_state(&t,t.region);
        if(t.region&&t.config.menu_installed&&t.config.menu_abi!=1)state=MENU_NO_ABI;
        printf("pid=%u start=%llu menu=%d\n",pid,t.start,state);
        close_target(&t);
        return state==MENU_PATCHED?0:1;
    }
    if(menu_read){
        if(argc!=1)return 64;
        if(!scan_camera(want_exe,&pid))return 69;
        struct admitted t;int ok=inspect(pid,&t,0);
        if(!ok){fprintf(stderr,"menu readback: process inspection failed.\n");close_target(&t);return 69;}
        menu_readback(pid,&t);
        close_target(&t);return 0;
    }
    if(menu_install){
        if(argc!=1)return 64;
        return supervised(0,1,1,want_exe);
    }
    if(argc==2){
        if(!scan_camera(want_exe,&pid))return 69;
    }else if(argc!=3||!decimal(argv[2],&pid))return 64;
    if(!strcmp(argv[1],"status")){
        struct admitted t;int ok=inspect(pid,&t,0);
        if(ok)printf("%u %u %u\n",pid,t.region?1u:0u,t.config.custom_enabled);
        close_target(&t);return ok?0:69;
    }
    if(strlen(argv[1])!=1||argv[1][0]<'0'||argv[1][0]>'1')return 64;
    mode=(unsigned)(argv[1][0]-'0');return supervised(pid,mode,power_only,NULL);
}
