#ifndef NX300M_LUT_ENGINE_SHARED_H
#define NX300M_LUT_ENGINE_SHARED_H
#include <errno.h>
#include <ctype.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/vfs.h>
#include <sys/wait.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>
#include "mod_paths.h"
#include "nx_atomic_write.h"
#include "lut_tune.h"
#include "../../runtime/nx_texture.h"
#include "lut_choice_store.h"
#include "nx_favorites_store.h"
#include "lut_table_cache.h"
#include "lut_common.h"
#include "../../runtime/lut_ram_blob.h"
#include "../../runtime/lut_ram_blob_build.h"

#include <dirent.h>
#define NX_LUT_SELECTION "/var/run/nx300m-lut-selection"
#define NX_LUT_BACKUP "/var/run/nx300m-lut-panel-backup"
#define NX_LUT_COUNTER "/var/run/nx300m-lut-generation"
#define NX_LUT_SESSION "/var/run/nx300m-lut-selection-session"
#define NX_LUT_MAX_LOOKS 256
#define NX_LUT_RAM_MARKER "/var/run/nx300m-lut-ram-hook"
#define NX_LUT_JOURNAL "/var/run/nx300m-lut-journal.log"
/* Deferred preview sync owed by an apply made while the stock UI was in
 * playback or a menu (no live view to attach to). RAM state, one line:
 * staged_generation state synced_generation. Advisory only: no consumer
 * gates a control on it, and it dies with the camera at power-off. */
#define NX_LUT_PREVIEW_PENDING "/var/run/nx300m-lut-preview-pending"
#define NX_LUT_PREVIEW_PENDING_LOG "/var/run/nx300m-lut-preview-pending.log"
struct nx_lut_look { char id[64],label[192];int table_valid,composed_available; };
static inline unsigned long long nx_lut_control_ms(void) {
    struct timespec t={0,0};
    if(!syscall(SYS_clock_gettime,CLOCK_MONOTONIC,&t)&&t.tv_sec>=0&&t.tv_nsec>=0&&t.tv_nsec<1000000000L)
        return (unsigned long long)t.tv_sec*1000+(unsigned long long)t.tv_nsec/1000000;
    struct timeval tv;
    if(!gettimeofday(&tv,NULL)&&tv.tv_sec>=0) {
        static unsigned long long last;
        unsigned long long value=(unsigned long long)tv.tv_sec*1000+(unsigned)tv.tv_usec/1000;
        if(value<last)value=last;
        last=value;return value;
    }
    return 0;
}
/* Control waits start short so an already-finished helper is reaped without
 * paying a full 20 ms quantum; slow chains fall back to the old cadence. */
static inline __attribute__((unused)) void nx_lut_backoff(unsigned attempt) {
    unsigned ms=attempt<10?2:attempt<20?5:20;
    struct timespec pause={0,(long)ms*1000000};
    while(nanosleep(&pause,&pause)&&errno==EINTR) {}
}
/* One persistent RAM line per user control event (apply, restore, disable,
 * boot, panel entry). The capture-path hook in lut_ram_blob never writes here,
 * so the published-state throttling from the 2026-11-15 capture round keeps
 * its per-Update syscall budget. Failures must survive the panel's stderr
 * redirect so a failed apply can be triaged after the fact.
 *
 * O_RDWR is required: the rotation below pread()s the tail before truncating,
 * and pread() on an O_WRONLY descriptor fails with EBADF, which silently kept
 * the file unbounded. Rotation and append take one non-blocking exclusive
 * flock; a busy lock means another instance is mid-rotation, so this call
 * skips its single line rather than stalling a control path that sits in
 * front of the loader handshake. */
static inline void nx_lut_journal(const char *event,const char *detail) {
    int fd=open(NX_LUT_JOURNAL,O_RDWR|O_APPEND|O_CREAT|O_CLOEXEC,0600);
    if (fd<0) return;
    if (flock(fd,LOCK_EX|LOCK_NB)) {close(fd);return;}
    struct stat info;
    if (!fstat(fd,&info) && info.st_size>32768) {
        /* Keep the newest half so a long session cannot grow the file. */
        char tail[16384];
        off_t keep=info.st_size>(off_t)sizeof tail?(off_t)sizeof tail:info.st_size;
        ssize_t got=pread(fd,tail,(size_t)keep,info.st_size-keep);
        if (got==keep && ftruncate(fd,0)==0) {
            ssize_t done=0;
            while (done<keep) {
                ssize_t wrote=pwrite(fd,tail+done,(size_t)(keep-done),(off_t)done);
                if (wrote<0) { if (errno==EINTR) continue; break; }
                if (!wrote) break;
                done+=wrote;
            }
            if (done==keep) fdatasync(fd);
        }
    }
    char line[256];
    int len=snprintf(line,sizeof line,"%llu %s %s\n",nx_lut_control_ms(),event,detail?detail:"");
    if (len>0) {
        if (len>=(int)sizeof line) {len=(int)sizeof line-1;line[len-1]='\n';}
        ssize_t done=0;
        while (done<len) {
            ssize_t wrote=write(fd,line+done,(size_t)(len-done));
            if (wrote<0) { if (errno==EINTR) continue; break; }
            if (!wrote) break;
            done+=wrote;
        }
    }
    flock(fd,LOCK_UN);
    close(fd);
}
/* The RAM journal dies with the camera. A deferred preview sync ends after
 * the panel closed, so its outcome also lands as one bounded control-event
 * line on the card log (same guard lut-boot.sh uses) for triage after
 * power-off. Never frame I/O, never a retry loop. */
static inline void nx_lut_card_log(const char *event,const char *detail) {
    const char *log=getenv("NX_FN_KEY_LOG");
    struct stat state;
    if (!log || !*log || lstat(log,&state) || !S_ISREG(state.st_mode)) return;
    int fd=open(log,O_WRONLY|O_APPEND|O_CLOEXEC);
    if (fd<0) return;
    char line[256];
    int len=snprintf(line,sizeof line,"%llu %s %s\n",nx_lut_control_ms(),event,detail?detail:"");
    if (len>0) { ssize_t ignored=write(fd,line,(size_t)len);(void)ignored; }
    close(fd);
}
/* Independent record of the preview sync a playback apply still owes: saved
 * (card record + staged selection) and pending (preview table) stay separate
 * facts, each with its own state: pending/syncing/synced/failed/uncertain/
 * cancelled/expired. */
static inline int nx_lut_preview_pending_write_fx(unsigned staged,const char *state,unsigned synced,int fx) {
    if (!state || !*state) return 0;
    char tmp[128],body[96];
    if (snprintf(tmp,sizeof tmp,NX_LUT_PREVIEW_PENDING ".tmp.%ld",(long)getpid())>=(int)sizeof tmp) return 0;
    int len;
    if (fx>=0) len=snprintf(body,sizeof body,"%u %s %u %d\n",staged,state,synced,fx);
    else len=snprintf(body,sizeof body,"%u %s %u\n",staged,state,synced);
    if (len<0||len>=(int)sizeof body) return 0;
    FILE *out=fopen(tmp,"w");if (!out) return 0;
    int ok=fwrite(body,1,(size_t)len,out)==(size_t)len;
    if (fclose(out)) ok=0;
    if (!ok||rename(tmp,NX_LUT_PREVIEW_PENDING)) { unlink(tmp);return 0; }
    return 1;
}
static inline int nx_lut_preview_pending_write(unsigned staged,const char *state,unsigned synced) {
    return nx_lut_preview_pending_write_fx(staged,state,synced,-1);
}
static inline int nx_lut_preview_pending_read_fx(unsigned *staged,char *state,size_t cap,unsigned *synced,int *fx) {
    FILE *in=fopen(NX_LUT_PREVIEW_PENDING,"r");if (!in) return 0;
    char body[128];
    int got=fgets(body,sizeof body,in)!=NULL;fclose(in);
    if (!got) return 0;
    body[strcspn(body,"\r\n")]=0;
    unsigned parsed_staged=0,parsed_synced=0;char parsed_state[24];int parsed_fx=-1;
    int fields=sscanf(body,"%u %23s %u %d",&parsed_staged,parsed_state,&parsed_synced,&parsed_fx);
    if (fields<2) return 0;
    *staged=parsed_staged;
    snprintf(state,cap,"%s",parsed_state);
    if (synced) *synced=parsed_synced;
    if (fx) *fx=(fields>=4 && parsed_fx>=0 && nx_tex_valid((unsigned)parsed_fx))?parsed_fx:-1;
    return 1;
}
static inline int nx_lut_preview_pending_read(unsigned *staged,char *state,size_t cap,unsigned *synced) {
    return nx_lut_preview_pending_read_fx(staged,state,cap,synced,NULL);
}

/* RAM deployment changes executable paths, but the already-running camera
 * hook still owns its original data root. Never substitute a different card. */
static inline const char *nx_lut_data_root(void) {
    const char *source=getenv("NX300M_MOD_SOURCE_ROOT"),*identity=getenv("NX300M_MOD_SOURCE_ID");
    if (!source && !identity) return nx_mod_root();
    if (!source || !identity || !*identity || !nx_mod_root_valid(source)) return NULL;
    char canonical[PATH_MAX],actual[64];struct stat state;
    if (!realpath(source,canonical) || strcmp(source,canonical) || stat(source,&state) || !S_ISDIR(state.st_mode)) return NULL;
    int n=snprintf(actual,sizeof actual,"%llu:%llu",(unsigned long long)state.st_dev,(unsigned long long)state.st_ino);
    return n>0 && n<(int)sizeof actual && !strcmp(actual,identity)?source:NULL;
}
static inline int nx_lut_root(char *canonical) {
    const char *root=nx_lut_data_root();struct stat state;
    if (!root || !realpath(root,canonical) || stat(canonical,&state) || !S_ISDIR(state.st_mode)) return 0;
    return 1;
}
/* Resolve the configured root, then forbid file/ID symlinks escaping it or
 * aliasing a different library entry. Root itself may be a mounted SD path. */
static inline int nx_lut_file(const char *relative,char *path) {
    char root[PATH_MAX],expected[PATH_MAX],actual[PATH_MAX];
    const char *configured=nx_lut_data_root();
    if (!configured || !nx_lut_root(root)) return 0;
    int n=snprintf(path,256,"%s/%s",configured,relative);
    int m=snprintf(expected,sizeof expected,"%s/%s",root,relative);
    if (n<0 || n>=256 || m<0 || m>=(int)sizeof expected || !realpath(path,actual) || strcmp(actual,expected)) return 0;
    struct stat state;return !stat(actual,&state) && S_ISREG(state.st_mode) && !access(actual,R_OK);
}
static inline int nx_lut_validate_look(const char *id,char *path,int *composed_available) {
    char relative[128],variant[256];*composed_available=0;
    if (!nx_lut_id_valid(id)) return 0;
    snprintf(relative,sizeof relative,"looks/%s/table.d4lut",id);
    if (!nx_lut_file(relative,path) || !nx_lut_table_valid(path)) return 0;
    snprintf(relative,sizeof relative,"looks/%s/table-stock3d.d4lut",id);
    const char *root=nx_lut_data_root();if (!root) return 0;
    snprintf(variant,sizeof variant,"%s/%s",root,relative);
    struct stat state;
    if (lstat(variant,&state)) return errno==ENOENT;
    *composed_available=1;
    return nx_lut_file(relative,variant) && nx_lut_table_valid(variant);
}
/* Read the primary source id out of a blend cache blend.txt. Fixed
 * key=value line format written by lut_blend_cache.h; unknown lines are
 * ignored and the first a= line decides. */
static inline int nx_blend_recipe_source(const char *file,char *out,size_t size) {
    FILE *in=fopen(file,"r");if(!in)return 0;
    char line[256];int found=0;
    while(fgets(line,sizeof line,in)) {
        line[strcspn(line,"\r\n")]=0;
        if(strncmp(line,"a=",2))continue;
        const char *value=line+2;
        size_t n=strlen(value);
        if(n&&n<size&&nx_lut_id_valid(value)){memcpy(out,value,n+1);found=1;}
        break;
    }
    fclose(in);return found;
}
/* Resolve cached output tables back to their catalogue identity. Selection
 * syntax and the existing RAM hook ABI do not change. */
static inline int nx_lut_selection_id(const char *selected,char id[64],struct nx_lut_tune *t) {
    const char *root=nx_lut_data_root();if(!root)return 0;
    size_t n=strlen(root);if(strncmp(selected,root,n)||strncmp(selected+n,"/looks/",7))return 0;
    const char *key=selected+n+7,*end=strchr(key,'/');if(!end||end-key<1||end-key>63||strcmp(end,"/table.d4lut"))return 0;
    memcpy(id,key,(size_t)(end-key));id[end-key]=0;
    if(!nx_lut_id_valid(id))return 0;
    memset(t,0,sizeof *t);
    if(!strncmp(id,"nx-blend-",9)) {
        /* Blend cache output is a first-class generated look. Validate its
         * recipe and generated table, then keep the blend id: the catalogue
         * scan discovers the directory, so restart restores this table
         * instead of silently falling back to source A. */
        char relative[128],file[256],base[64];
        /* The id is already format-checked above; snprintf still bounds it
         * so a future caller cannot overflow the relative path. */
        if(snprintf(relative,sizeof relative,"looks/%s/blend.txt",id)>=(int)sizeof relative)return 0;
        if(!nx_lut_file(relative,file))return 0;
        if(!nx_blend_recipe_source(file,base,sizeof base))return 0;
        if(!nx_lut_id_valid(base)||!strncmp(base,"nx-blend-",9)||!strncmp(base,"nx-tune-",8))return 0;
        snprintf(relative,sizeof relative,"looks/%s/table.d4lut",id);
        if(!nx_lut_file(relative,file))return 0;
        return 1;
    }
    if(strncmp(id,"nx-tune-",8))return 1;
    char relative[128],file[256],base[64];unsigned strength;
    snprintf(relative,sizeof relative,"looks/%s/tune.txt",id);
    if(!nx_lut_file(relative,file)||!nx_tune_read(file,base,t,&strength)||!nx_lut_id_valid(base)||!strncmp(base,"nx-tune-",8))return 0;
    strcpy(id,base);return 1;
}
/* Validated-table verdict memo. The HTTP catalogue re-validates every
 * deployed look on every request; before this memo that cost two full 4380
 * byte data reads per look per request (~500 card reads for a 252-look
 * deployment). The memo answers "was this exact file already validated
 * good?" from its identity alone, so a re-validation pass issues only
 * stat-class calls and no data reads. Freshness contract is identical to
 * lut_table_cache.h: dev/ino/size/mtime/ctime identity, same-tick same-size
 * rewrites are the documented residual and deployable composers publish via
 * rename. Entries are bounded at 2x the catalogue maximum with LRU reuse. */
#define NX_TABLE_VERDICT_SLOTS (2*NX_LUT_MAX_LOOKS)
struct nx_table_verdict_slot { nx_table_stat_t st; int verdict; unsigned long long last_use; };
static struct { unsigned used, clock; unsigned data_reads, memo_hits;
    struct nx_table_verdict_slot slots[NX_TABLE_VERDICT_SLOTS]; }
    nx_table_verdict_memo;
static int nx_table_verdict_lookup(const nx_table_stat_t *st,int *verdict) {
    for (unsigned i=0;i<nx_table_verdict_memo.used;i++) {
        struct nx_table_verdict_slot *s=&nx_table_verdict_memo.slots[i];
        if (nx_table_meta_equal(&s->st,st)) {
            *verdict=s->verdict;
            s->last_use=++nx_table_verdict_memo.clock;
            return 1;
        }
    }
    return 0;
}
static void nx_table_verdict_store(const nx_table_stat_t *st,int verdict) {
    struct nx_table_verdict_slot *victim;
    if (nx_table_verdict_memo.used<NX_TABLE_VERDICT_SLOTS)
        victim=&nx_table_verdict_memo.slots[nx_table_verdict_memo.used++];
    else {
        victim=&nx_table_verdict_memo.slots[0];
        for (unsigned i=1;i<NX_TABLE_VERDICT_SLOTS;i++)
            if (nx_table_verdict_memo.slots[i].last_use<victim->last_use)
                victim=&nx_table_verdict_memo.slots[i];
    }
    victim->st=*st;victim->verdict=verdict;
    victim->last_use=++nx_table_verdict_memo.clock;
}
/* Same verdict and path output as nx_lut_validate_look, with each table file
 * read at most once per identity: a memo hit replaces the data read with a
 * stat the caller already needed. */
static inline int nx_lut_validate_look_memo(const char *id,char *path,int *composed_available) {
    char relative[128],variant[256];
    *composed_available=0;
    if (!nx_lut_id_valid(id)) return 0;
    snprintf(relative,sizeof relative,"looks/%s/table.d4lut",id);
    if (!nx_lut_file(relative,path)) return 0;
    nx_table_stat_t st;
    if (nx_table_stat(path,&st) || !S_ISREG(st.st_mode)) return 0;
    int verdict=0;
    if (!nx_table_verdict_lookup(&st,&verdict)) {
        verdict=nx_lut_table_valid(path);
        nx_table_verdict_memo.data_reads++;
        nx_table_verdict_store(&st,verdict);
    } else nx_table_verdict_memo.memo_hits++;
    if (!verdict) return 0;
    snprintf(relative,sizeof relative,"looks/%s/table-stock3d.d4lut",id);
    const char *root=nx_lut_data_root();if (!root) return 0;
    snprintf(variant,sizeof variant,"%s/%s",root,relative);
    struct stat state;
    if (lstat(variant,&state)) return errno==ENOENT;
    *composed_available=1;
    if (!nx_lut_file(relative,variant)) return 0;
    if (nx_table_stat(variant,&st) || !S_ISREG(st.st_mode)) return 0;
    if (!nx_table_verdict_lookup(&st,&verdict)) {
        verdict=nx_lut_table_valid(variant);
        nx_table_verdict_memo.data_reads++;
        nx_table_verdict_store(&st,verdict);
    } else nx_table_verdict_memo.memo_hits++;
    return verdict;
}
/* Blend outputs are generated below looks/ and therefore have no looks.txt
 * row. Discover them as catalogue entries so a saved blend selection can be
 * validated and restored after a restart. */
#define NX_LUT_BLEND_SCAN_MAX 32
static inline int nx_lut_blend_name(const char *name) {
    if (strlen(name)!=25||strncmp(name,"nx-blend-",9)) return 0;
    for (int i=9;i<25;i++) if (!((name[i]>='0'&&name[i]<='9')||(name[i]>='a'&&name[i]<='f'))) return 0;
    return 1;
}
static inline void nx_lut_blend_label(const char *id,char *label,size_t size) {
    char relative[128],file[256],a[64]="",b[64]="";unsigned percent=50;
    if(snprintf(relative,sizeof relative,"looks/%s/blend.txt",id)<(int)sizeof relative &&
       nx_lut_file(relative,file)) {
        FILE *in=fopen(file,"r");
        if (in) {
            char line[256];
            while (fgets(line,sizeof line,in)) {
                line[strcspn(line,"\r\n")]=0;
                if (!strncmp(line,"a=",2)&&nx_lut_id_valid(line+2)) snprintf(a,sizeof a,"%.63s",line+2);
                else if (!strncmp(line,"b=",2)&&nx_lut_id_valid(line+2)) snprintf(b,sizeof b,"%.63s",line+2);
                else if (!strncmp(line,"percent_b=",10)) {
                    char *end;unsigned long value=strtoul(line+10,&end,10);
                    if (end!=line+10&&!*end&&value<=100) percent=(unsigned)value;
                }
            }
            fclose(in);
        }
    }
    if (*a&&*b) snprintf(label,size,"混合 %.63s + %.63s %u%%",a,b,percent);
    else snprintf(label,size,"混合 %.25s",id);
    label[size-1]=0;
}
static inline int nx_lut_blend_catalog(struct nx_lut_look *looks,int *count,int verify_tables) {
    const char *root=nx_lut_data_root();
    if (!root||*count>=NX_LUT_MAX_LOOKS) return 0;
    char directory[768];
    if (snprintf(directory,sizeof directory,"%s/looks",root)>=(int)sizeof directory) return 0;
    DIR *dir=opendir(directory);if (!dir) return 0;
    char names[NX_LUT_BLEND_SCAN_MAX][32];int found=0;
    struct dirent *entry;
    while ((entry=readdir(dir))) {
        if (nx_lut_blend_name(entry->d_name)&&found<NX_LUT_BLEND_SCAN_MAX) {
            strcpy(names[found],entry->d_name);
            found++;
        }
    }
    closedir(dir);
    /* readdir order is filesystem order; keep the catalog deterministic. */
    for (int i=1;i<found;i++) {
        char name[32];strcpy(name,names[i]);int j=i;
        while (j>0&&strcmp(names[j-1],name)>0) {strcpy(names[j],names[j-1]);j--;}
        strcpy(names[j],name);
    }
    for (int i=0;i<found&&*count<NX_LUT_MAX_LOOKS;i++) {
        int duplicate=0;
        for (int k=0;k<*count;k++) if (!strcmp(looks[k].id,names[i])) {duplicate=1;break;}
        if (duplicate) continue;
        char relative[128],path[256];
        snprintf(relative,sizeof relative,"looks/%.25s/table.d4lut",names[i]);
        if (!nx_lut_file(relative,path)) continue;
        struct nx_lut_look *look=&looks[(*count)++];
        snprintf(look->id,sizeof look->id,"%.25s",names[i]);
        nx_lut_blend_label(names[i],look->label,sizeof look->label);
        int composed=0;
        snprintf(relative,sizeof relative,"looks/%.25s/table-stock3d.d4lut",names[i]);
        if (nx_lut_file(relative,path)) composed=1;
        look->composed_available=composed;
        look->table_valid=verify_tables?nx_lut_validate_look_memo(names[i],path,&composed):0;
        if (verify_tables) look->composed_available=composed;
    }
    return 0;
}
/* looks.txt uses the same 9-column format as NXUI. Refuse ambiguous IDs and
 * malformed metadata instead of letting CLI and HTTP select different rows. */
/* Defined with the publish helpers below; declared here so the catalogue
 * reader can serve the rollback copy while a publish is in flight. */
static inline int nx_lut_pub_dir(char *out,size_t cap,int create);
static inline int nx_lut_pub_previous(const char *dir,const char *base,char *out,size_t cap);
static inline int nx_lut_catalog_read(struct nx_lut_look *looks,int *count,int verify_tables) {
    char path[256];*count=0;
    unsigned hits_before=nx_table_verdict_memo.memo_hits;
    unsigned reads_before=nx_table_verdict_memo.data_reads;
    if (!nx_lut_file("looks.txt",path)) {
        /* A publish moves the old name aside before installing the new one.
         * Serve the rollback copy instead of an empty catalogue. */
        char dir[256],previous[640];
        const char *root=nx_lut_data_root();
        if (!root||!nx_lut_pub_dir(dir,sizeof dir,0)||
            !nx_lut_pub_previous(dir,"looks.txt",previous,sizeof previous)||
            strncmp(previous,root,strlen(root))||
            snprintf(path,sizeof path,"%s",previous)>=(int)sizeof path) return 4;
    }
    FILE *in=fopen(path,"r");if (!in) return 4;
    char line[1024];int result=0;
    while (fgets(line,sizeof line,in)) {
        if (!strchr(line,'\n') && !feof(in)) { result=5;break; }
        line[strcspn(line,"\r\n")]=0;
        if (!*line) continue;
        if (*count>=NX_LUT_MAX_LOOKS) { result=5;break; }
        char *columns[9],*p=line;int n=0;
        for (;;) { columns[n++]=p;char *end=strchr(p,'|');if (!end) break;if (n==9) { result=5;break; }*end=0;p=end+1; }
        if (result || n!=9 || !nx_lut_id_valid(columns[0]) || !*columns[1] || strlen(columns[1])>191) { result=5;break; }
        for (const unsigned char *label=(const unsigned char *)columns[1];*label;label++) if (*label<32 || *label==127) result=5;
        for (int i=2;i<9;i++) { char *end;errno=0;strtol(columns[i],&end,10);if (errno || end==columns[i] || *end) result=5; }
        for (int i=0;i<*count;i++) if (!strcmp(looks[i].id,columns[0])) result=5;
        if (result) break;
        struct nx_lut_look *look=&looks[(*count)++];
        strcpy(look->id,columns[0]);strcpy(look->label,columns[1]);
        look->composed_available=0;
        look->table_valid=verify_tables?nx_lut_validate_look_memo(look->id,path,&look->composed_available):0;
    }
    if (ferror(in)) result=4;
    fclose(in);
    if (!result) result=nx_lut_blend_catalog(looks,count,verify_tables);
    /* One bounded line per full validation pass (control/HTTP events only,
     * never per frame). data_reads is the card-read amplification the memo
     * removed: a warm pass must show data_reads=0. */
    if (verify_tables && !result)
        fprintf(stderr,"CATALOG_VALIDATION looks=%d memo_hits=%u data_reads=%u slots=%u/%d\n",
            *count,nx_table_verdict_memo.memo_hits-hits_before,
            nx_table_verdict_memo.data_reads-reads_before,
            nx_table_verdict_memo.used,NX_TABLE_VERDICT_SLOTS);
    return result;
}
/* Selection needs the index and its one table. HTTP catalogue requests retain
 * full availability checks for every entry. */
static inline int nx_lut_catalog_index(struct nx_lut_look *looks,int *count) {
    return nx_lut_catalog_read(looks,count,0);
}
static inline int nx_lut_catalog(struct nx_lut_look *looks,int *count) {
    return nx_lut_catalog_read(looks,count,1);
}
/* ------------------------------------------------------------------ *
 * Catalogue order update (NXConnect V15).
 *
 * looks.txt is the real camera order: the native menu, the panel and the
 * Custom-key cycle all read it first. looks-cycle.txt is only the cycle
 * subset preferred while no favourites exist, so it keeps its membership and
 * merely adopts the new relative order.
 *
 * Version contract: callers send the FNV-1a hash of the looks.txt bytes they
 * last read. A different hash means another writer changed the catalogue in
 * between, which is a conflict, not something to overwrite. Every failure
 * path restores the previous bytes, so a refused request never leaves a
 * half-applied order behind.
 * ------------------------------------------------------------------ */
#define NX_LUT_ORDER_MAX_BYTES (512*1024)
#define NX_LUT_ORDER_PATH 320
struct nx_lut_order_row { char *fields[9]; };
static inline void nx_lut_order_hash(const unsigned char *data,size_t size,char out[17]) {
    unsigned long long hash=1469598103934665603ULL;
    for (size_t i=0;i<size;i++) { hash^=data[i];hash*=1099511628211ULL; }
    snprintf(out,17,"%016llx",hash);
}
/* ------------------------------------------------------------------ *
 * Crash-safe card publishing.
 *
 * The camera's exFAT driver corrupts the directory when rename() replaces an
 * existing dirent (docs/DEPLOY_READY_2026-11-20.md section 7, and the same
 * rule documented in autoexec-connected.sh: never rename over an existing
 * name). Every publish here therefore only renames onto absent names:
 *
 *   write <publish-dir>/<base>.new.<pid>.<n>
 *   rename(target, <publish-dir>/<base>.prev.<pid>.<n>)   (target absent now)
 *   rename(new, target)                                    (target absent now)
 *   fsync(target dir) + fsync(publish dir) -> read back
 *
 * The previous bytes stay in .state/lut-publish until commit, which is the
 * durable rollback point for a failed second file, a failed fsync or a power
 * cut. While the target is briefly absent, readers fall back to the newest
 * .prev copy instead of seeing a missing catalogue. A busy marker keeps a
 * concurrent reader from consuming the rollback copy mid-publish.
 * ------------------------------------------------------------------ */
#define NX_LUT_PUB_DIR_NAME ".state/lut-publish"
#define NX_LUT_PUB_BUSY_AGE 120
struct nx_lut_pub { char target[NX_LUT_ORDER_PATH]; char prev[640]; int have_prev,published; };
static inline unsigned long nx_lut_pub_serial(void) {
    static unsigned long counter;
    return ++counter;
}
static inline int nx_lut_pub_dir(char *out,size_t cap,int create) {
    const char *root=nx_lut_data_root();
    if (!root||snprintf(out,cap,"%s/%s",root,NX_LUT_PUB_DIR_NAME)>=(int)cap) return 0;
    struct stat state;
    if (!lstat(out,&state)) return S_ISDIR(state.st_mode);
    if (!create||errno!=ENOENT) return 0;
    if (mkdir(out,0755)&&errno!=EEXIST) return 0;
    return !lstat(out,&state)&&S_ISDIR(state.st_mode);
}
static inline int nx_lut_fsync_dir(const char *file) {
    char directory[NX_LUT_ORDER_PATH];
    if (snprintf(directory,sizeof directory,"%s",file)>=(int)sizeof directory) return 0;
    char *slash=strrchr(directory,'/');
    if (slash) *slash=0;
    int fd=open(directory,O_RDONLY|O_DIRECTORY|O_CLOEXEC);
    if (fd<0) return 0;
    int ok=!fsync(fd);
    close(fd);
    return ok;
}
static inline int nx_lut_pub_name(char *out,size_t cap,const char *dir,const char *base,
                                  const char *kind,unsigned long serial) {
    int n=snprintf(out,cap,"%s/%s.%s.%ld.%lu",dir,base,kind,(long)getpid(),serial);
    return n>0&&n<(int)cap;
}
static inline const char *nx_lut_pub_base(const char *path) {
    const char *slash=strrchr(path,'/');
    return slash?slash+1:path;
}
static inline int nx_lut_pub_absent(const char *path) {
    struct stat state;
    return lstat(path,&state)&&errno==ENOENT;
}
/* Newest regular <base>.prev.* in the publish dir, or 0. Read-only: callers
 * either publish to it or read from it without renaming. */
static inline int nx_lut_pub_previous(const char *dir,const char *base,char *out,size_t cap) {
    DIR *entries=opendir(dir);
    if (!entries) return 0;
    size_t prefix_length=strlen(base)+6; /* "<base>.prev." */
    char best[640]="";time_t best_time=0;
    struct dirent *entry;
    while ((entry=readdir(entries))) {
        if (strncmp(entry->d_name,base,strlen(base))||strncmp(entry->d_name+strlen(base),".prev.",6)) continue;
        (void)prefix_length;
        char candidate[640];
        if (snprintf(candidate,sizeof candidate,"%s/%s",dir,entry->d_name)>=(int)sizeof candidate) continue;
        struct stat state;
        if (lstat(candidate,&state)||!S_ISREG(state.st_mode)) continue;
        if (!best[0]||state.st_mtime>best_time) { strcpy(best,candidate);best_time=state.st_mtime; }
    }
    closedir(entries);
    if (!best[0]||strlen(best)>=cap) return 0;
    strcpy(out,best);
    return 1;
}
static inline int nx_lut_pub_busy_path(char *out,size_t cap,const char *dir) {
    int n=snprintf(out,cap,"%s/publish.busy",dir);
    return n>0&&n<(int)cap;
}
static inline int nx_lut_pub_busy_fresh(const char *dir) {
    char busy[640];
    if (!nx_lut_pub_busy_path(busy,sizeof busy,dir)) return 0;
    struct stat state;
    if (lstat(busy,&state)) return 0;
    time_t now=time(NULL);
    return now>=state.st_mtime&&now-state.st_mtime<NX_LUT_PUB_BUSY_AGE;
}
static inline int nx_lut_pub_begin(const char *dir) {
    char busy[640];
    if (!nx_lut_pub_busy_path(busy,sizeof busy,dir)) return 0;
    if (!nx_lut_pub_absent(busy)) {
        if (nx_lut_pub_busy_fresh(dir)) return 0;
        unlink(busy); /* stale marker from a crash */
    }
    int fd=open(busy,O_WRONLY|O_CREAT|O_EXCL|O_CLOEXEC,0644);
    if (fd<0) return 0;
    close(fd);
    return 1;
}
static inline void nx_lut_pub_end(const char *dir) {
    char busy[640];
    if (nx_lut_pub_busy_path(busy,sizeof busy,dir)) unlink(busy);
}
/* Returns 1 = published and both directory entries durable, -1 = published but
 * directory fsync failed (durability unconfirmed), 0 = not published (target
 * keeps its previous bytes). Never renames onto an existing name. */
static inline int nx_lut_pub_publish(struct nx_lut_pub *pub,const char *dir,const char *path,
                                     const unsigned char *data,size_t size) {
    memset(pub,0,sizeof *pub);
    if (strlen(path)>=(size_t)sizeof pub->target) return 0;
    strcpy(pub->target,path);
    const char *base=nx_lut_pub_base(path);
    unsigned long serial=nx_lut_pub_serial();
    char temp[640],prev[640];
    if (!nx_lut_pub_name(temp,sizeof temp,dir,base,"new",serial)) return 0;
    int fd=open(temp,O_WRONLY|O_CREAT|O_EXCL|O_CLOEXEC,0644);
    if (fd<0) return 0;
    size_t done=0;int ok=1;
    while (done<size) {
        ssize_t wrote=write(fd,data+done,size-done);
        if (wrote<0) { if (errno==EINTR) continue;ok=0;break; }
        if (!wrote) {ok=0;break;}
        done+=(size_t)wrote;
    }
    if (ok&&fsync(fd)) ok=0;
    if (close(fd)) ok=0;
    if (!ok) {unlink(temp);return 0;}
    struct stat state;
    int exists=!lstat(path,&state);
    if (exists&&!S_ISREG(state.st_mode)) {unlink(temp);return 0;}
    if (exists) {
        if (!nx_lut_pub_name(prev,sizeof prev,dir,base,"prev",serial)||rename(path,prev)) {
            unlink(temp);return 0;
        }
        strcpy(pub->prev,prev);
        pub->have_prev=1;
    }
    /* A reader-side recovery or another writer could have recreated the name
     * in between; never rename onto it. The previous bytes stay in .prev as a
     * durable copy; leaving the other writer's name intact is safer than
     * overwriting it. */
    if (!nx_lut_pub_absent(path)) {
        unlink(temp);
        memset(pub,0,sizeof *pub);
        return 0;
    }
    if (rename(temp,path)) {
        if (pub->have_prev) rename(pub->prev,path);
        unlink(temp);
        memset(pub,0,sizeof *pub);
        return 0;
    }
    pub->published=1;
    int durable=nx_lut_fsync_dir(path)&&nx_lut_fsync_dir(dir);
    return durable?1:-1;
}
static inline int nx_lut_pub_rollback(struct nx_lut_pub *pub,const char *dir) {
    if (!pub->published) {
        if (pub->have_prev) { rename(pub->prev,pub->target);pub->have_prev=0; }
        return 1;
    }
    char bad[640];
    if (!nx_lut_pub_name(bad,sizeof bad,dir,nx_lut_pub_base(pub->target),"bad",nx_lut_pub_serial())) return 0;
    if (rename(pub->target,bad)) return 0;
    if (pub->have_prev&&rename(pub->prev,pub->target)) { rename(bad,pub->target);return 0; }
    unlink(bad);
    int durable=nx_lut_fsync_dir(pub->target);
    pub->published=0;
    pub->have_prev=0;
    return durable;
}
static inline void nx_lut_pub_commit(struct nx_lut_pub *pub) {
    if (pub->have_prev) unlink(pub->prev);
    pub->have_prev=0;
    pub->published=0;
}
/* Restores a target that a crash left missing, using the newest rollback copy.
 * A fresh busy marker means a publish is in flight, so recovery must not
 * consume its .prev file. */
static inline int nx_lut_pub_recover(const char *dir,const char *base,const char *target) {
    struct stat state;
    if (!lstat(target,&state)) return 1;
    if (errno!=ENOENT) return 0;
    if (nx_lut_pub_busy_fresh(dir)) return 0;
    char prev[640];
    if (!nx_lut_pub_previous(dir,base,prev,sizeof prev)) return 0;
    struct stat prev_state;
    if (lstat(prev,&prev_state)||!S_ISREG(prev_state.st_mode)) return 0;
    if (!nx_lut_pub_absent(target)) return 0;
    if (rename(prev,target)) return 0;
    int durable=nx_lut_fsync_dir(target);
    nx_lut_pub_end(dir);
    return durable;
}
/* Called by the looks API under the engine lock before reading or mutating. */
static inline void nx_lut_pub_recover_all(void) {
    const char *root=nx_lut_data_root();
    char dir[256];
    if (!root||!nx_lut_pub_dir(dir,sizeof dir,0)) return;
    static const struct { const char *base,*relative; } files[] = {
        {"looks.txt","looks.txt"},
        {"looks-cycle.txt","looks-cycle.txt"},
        {"lut-favorites",".state/lut-favorites"},
        {"lut-groups.txt",".state/lut-groups.txt"},
    };
    for (unsigned i=0;i<sizeof files/sizeof files[0];i++) {
        char target[512];
        if (snprintf(target,sizeof target,"%s/%s",root,files[i].relative)<(int)sizeof target)
            nx_lut_pub_recover(dir,files[i].base,target);
    }
}
/* Capability probe: a publish briefly removes the target name, so the
 * rollback copy keeps "LUT library present" true for that window. */
static inline int nx_lut_catalog_available(void) {
    char path[256];
    if (nx_lut_file("looks.txt",path)) return 1;
    char dir[256],previous[640];
    const char *root=nx_lut_data_root();
    return root&&nx_lut_pub_dir(dir,sizeof dir,0)&&
        nx_lut_pub_previous(dir,"looks.txt",previous,sizeof previous);
}
/* Target path for a catalogue file. During the short publish window the name
 * is absent; nx_lut_order_read then serves the newest .prev copy. */
static inline int nx_lut_order_target(const char *relative,char *out,size_t cap) {
    if (nx_lut_file(relative,out)) return 1;
    const char *root=nx_lut_data_root();
    if (!root) return 0;
    int n=snprintf(out,cap,"%s/%s",root,relative);
    return n>0&&n<(int)cap;
}
static inline int nx_lut_order_read(const char *path,unsigned char **out,size_t *size) {
    *out=NULL;*size=0;
    int fd=open(path,O_RDONLY|O_CLOEXEC);
    if (fd<0) {
        /* Publish moves the old name aside before installing the new one; a
         * concurrent reader must still see the previous catalogue. */
        char dir[256],previous[640];
        const char *root=nx_lut_data_root();
        if (root&&nx_lut_pub_dir(dir,sizeof dir,0)&&
            nx_lut_pub_previous(dir,nx_lut_pub_base(path),previous,sizeof previous)&&
            !strncmp(previous,root,strlen(root)))
            fd=open(previous,O_RDONLY|O_CLOEXEC);
    }
    if (fd<0) return 0;
    struct stat state;
    if (fstat(fd,&state)||!S_ISREG(state.st_mode)||state.st_size<0||state.st_size>(off_t)NX_LUT_ORDER_MAX_BYTES) {close(fd);return 0;}
    size_t capacity=(size_t)state.st_size+1;
    unsigned char *buffer=malloc(capacity);
    if (!buffer) {close(fd);return 0;}
    size_t total=0;
    while (total<capacity-1) {
        ssize_t got=read(fd,buffer+total,capacity-1-total);
        if (got<0) { if (errno==EINTR) continue;free(buffer);close(fd);return 0; }
        if (!got) break;
        total+=(size_t)got;
    }
    close(fd);
    buffer[total]=0;
    *out=buffer;*size=total;return 1;
}
static inline int nx_lut_order_split(char *line,char *fields[9]) {
    int count=0;char *p=line;
    for (;;) {
        fields[count++]=p;
        char *bar=strchr(p,'|');
        if (!bar) break;
        if (count==9) return 0;
        *bar=0;p=bar+1;
    }
    return count==9;
}
static inline int nx_lut_order_fields_valid(char *const fields[9]) {
    if (!nx_lut_id_valid(fields[0])) return 0;
    size_t label=strlen(fields[1]);
    if (!label||label>191) return 0;
    for (const unsigned char *p=(const unsigned char *)fields[1];*p;p++) if (*p<32||*p==127) return 0;
    for (int i=2;i<9;i++) { char *end;errno=0;strtol(fields[i],&end,10);if (errno||end==fields[i]||*end) return 0; }
    return 1;
}
/* Turns the raw file into newline-separated rows. Blank lines are dropped,
 * matching nx_lut_catalog_read; a CRLF file is normalised to LF. */
static inline int nx_lut_order_parse(unsigned char *buffer,size_t size,struct nx_lut_order_row *rows,unsigned *count) {
    *count=0;char *p=(char *)buffer,*end=(char *)buffer+size;
    while (p<end) {
        char *nl=memchr(p,'\n',(size_t)(end-p));
        char *line_end=nl?nl:end;
        size_t length=(size_t)(line_end-p);
        if (length&&p[length-1]=='\r') {p[--length]=0;}
        if (nl) *nl=0;
        char *line=p;p=nl?nl+1:end;
        if (!length) continue;
        if (*count>=NX_LUT_MAX_LOOKS) return 0;
        char *fields[9];
        if (!nx_lut_order_split(line,fields)||!nx_lut_order_fields_valid(fields)) return 0;
        for (unsigned i=0;i<*count;i++) if (!strcmp(rows[i].fields[0],fields[0])) return 0;
        memcpy(rows[*count].fields,fields,sizeof fields);(*count)++;
    }
    return 1;
}
static inline int nx_lut_order_append_row(unsigned char *out,size_t capacity,size_t *used,char *const fields[9]) {
    size_t need=0;
    for (int i=0;i<9;i++) need+=strlen(fields[i])+(i?1:0);
    if (*used+need+1>capacity) return 0;
    for (int i=0;i<9;i++) {
        if (i) out[(*used)++]='|';
        size_t length=strlen(fields[i]);
        memcpy(out+*used,fields[i],length);*used+=length;
    }
    out[(*used)++]='\n';return 1;
}
static inline int nx_lut_order_cycle(unsigned char *out,size_t *used,struct nx_lut_order_row *rows,
                                     unsigned cycle_count,const char *const *ids,unsigned count) {
    int key[NX_LUT_MAX_LOOKS];
    for (unsigned r=0;r<cycle_count;r++) {
        int rank=INT_MAX;
        for (unsigned i=0;i<count;i++) if (!strcmp(rows[r].fields[0],ids[i])) {rank=(int)i;break;}
        key[r]=rank;
    }
    /* Stable insertion sort: unknown ids keep their previous relative order
     * at the end, so the cycle subset never gains or loses an entry. */
    for (unsigned i=1;i<cycle_count;i++) {
        int value=key[i];struct nx_lut_order_row row=rows[i];unsigned j=i;
        while (j>0&&key[j-1]>value) {key[j]=key[j-1];rows[j]=rows[j-1];j--;}
        key[j]=value;rows[j]=row;
    }
    *used=0;
    for (unsigned r=0;r<cycle_count;r++)
        if (!nx_lut_order_append_row(out,NX_LUT_ORDER_MAX_BYTES,used,rows[r].fields)) return 0;
    return 1;
}
/* Writes both files or neither. reason is an ASCII token the App maps to a
 * user-facing message. Files whose normalized bytes are unchanged are not
 * rewritten and not fsynced; every real publish uses the non-overwriting
 * protocol above and keeps its rollback copy until both files verify. */
static inline int nx_lut_reorder_catalog(const char *version,const char *const *ids,unsigned count,
                                         char *reason,size_t cap) {
    char catalog[256],cycle[256];
    snprintf(reason,cap,"lut_order_catalog_invalid");
    if (!nx_lut_file("looks.txt",catalog)) return 0;
    unsigned char *old=NULL,*old_cycle=NULL,*old_raw=NULL,*old_cycle_raw=NULL;
    size_t old_size=0,old_cycle_size=0;
    struct nx_lut_order_row *rows=NULL,*cycle_rows=NULL;
    unsigned char *catalog_out=NULL,*cycle_out=NULL;
    int *order=NULL,result=0,catalog_changed=0,cycle_changed=0;
    size_t used=0,cycle_used=0;
    if (!nx_lut_order_read(catalog,&old,&old_size)) return 0;
    /* nx_lut_order_parse rewrites the buffer in place, so keep the raw bytes
     * for the "normalized content unchanged" comparison below. */
    old_raw=malloc(old_size?old_size:1);
    if (!old_raw) {snprintf(reason,cap,"lut_order_write_failed");goto done;}
    memcpy(old_raw,old,old_size);
    char current[17];
    nx_lut_order_hash(old,old_size,current);
    if (!version||strcmp(version,current)) {snprintf(reason,cap,"lut_order_version_mismatch");goto done;}
    rows=calloc(NX_LUT_MAX_LOOKS,sizeof *rows);
    cycle_rows=calloc(NX_LUT_MAX_LOOKS,sizeof *cycle_rows);
    catalog_out=malloc(NX_LUT_ORDER_MAX_BYTES+1);
    order=calloc(NX_LUT_MAX_LOOKS,sizeof *order);
    if (!rows||!cycle_rows||!catalog_out||!order) {snprintf(reason,cap,"lut_order_write_failed");goto free_all;}
    unsigned row_count=0,cycle_count=0;
    if (!nx_lut_order_parse(old,old_size,rows,&row_count)) goto free_all;
    if (row_count!=count) {snprintf(reason,cap,"lut_order_not_a_permutation");goto free_all;}
    for (unsigned i=0;i<count;i++) {
        int found=-1;for (unsigned r=0;r<row_count;r++) if (!strcmp(rows[r].fields[0],ids[i])) {found=(int)r;break;}
        /* A repeated caller id resolves to the same row a second time; the
         * earlier slot already holds it, so this is not a permutation. */
        for (unsigned j=0;j<i;j++) if (found>=0&&order[j]==found+1) found=-1;
        if (found<0) {snprintf(reason,cap,"lut_order_not_a_permutation");goto free_all;}
        order[i]=found+1;
    }
    for (unsigned i=0;i<count;i++)
        if (!nx_lut_order_append_row(catalog_out,NX_LUT_ORDER_MAX_BYTES,&used,rows[order[i]-1].fields)) {
            snprintf(reason,cap,"lut_order_write_failed");goto free_all;
        }
    catalog_changed=used!=old_size||memcmp(catalog_out,old_raw,used);
    /* Resolve the cycle path before lstat: an uninitialised buffer would
     * silently look like a missing file and skip the subset write. */
    const char *order_root=nx_lut_data_root();
    char cycle_probe[256]="";
    int cycle_present=0;
    if (order_root&&snprintf(cycle_probe,sizeof cycle_probe,"%s/looks-cycle.txt",order_root)<(int)sizeof cycle_probe) {
        struct stat probe_state;
        cycle_present=!lstat(cycle_probe,&probe_state);
    }
    if (cycle_present) {
        if (!nx_lut_file("looks-cycle.txt",cycle)||!nx_lut_order_read(cycle,&old_cycle,&old_cycle_size)) {
            snprintf(reason,cap,"lut_order_cycle_invalid");goto free_all;
        }
        old_cycle_raw=malloc(old_cycle_size?old_cycle_size:1);
        if (!old_cycle_raw) {snprintf(reason,cap,"lut_order_write_failed");goto free_all;}
        memcpy(old_cycle_raw,old_cycle,old_cycle_size);
        if (!nx_lut_order_parse(old_cycle,old_cycle_size,cycle_rows,&cycle_count)) {
            snprintf(reason,cap,"lut_order_cycle_invalid");goto free_all;
        }
        cycle_out=malloc(NX_LUT_ORDER_MAX_BYTES+1);
        if (!cycle_out||!nx_lut_order_cycle(cycle_out,&cycle_used,cycle_rows,cycle_count,ids,count)) {
            snprintf(reason,cap,"lut_order_write_failed");goto free_all;
        }
        cycle_changed=cycle_used!=old_cycle_size||memcmp(cycle_out,old_cycle_raw,cycle_used);
    }
    if (!catalog_changed&&!cycle_changed) {result=1;reason[0]=0;goto free_all;}
    {
        char dir[256];
        struct nx_lut_pub pub_catalog,pub_cycle;
        memset(&pub_catalog,0,sizeof pub_catalog);
        memset(&pub_cycle,0,sizeof pub_cycle);
        if (!nx_lut_pub_dir(dir,sizeof dir,1)) {
            snprintf(reason,cap,"lut_order_write_failed");goto free_all;
        }
        if (!nx_lut_pub_begin(dir)) {
            snprintf(reason,cap,"lut_order_busy");goto free_all;
        }
        if (catalog_changed) {
            int published=nx_lut_pub_publish(&pub_catalog,dir,catalog,catalog_out,used);
            if (published<=0) {
                if (published<0) nx_lut_pub_rollback(&pub_catalog,dir);
                snprintf(reason,cap,published<0?"lut_order_durability_unconfirmed":"lut_order_write_failed");
                goto end_publish;
            }
        }
        if (cycle_changed) {
            int published=nx_lut_pub_publish(&pub_cycle,dir,cycle,cycle_out,cycle_used);
            if (published<=0) {
                if (published<0) nx_lut_pub_rollback(&pub_cycle,dir);
                if (catalog_changed) nx_lut_pub_rollback(&pub_catalog,dir);
                snprintf(reason,cap,published<0?"lut_order_durability_unconfirmed":"lut_order_write_failed");
                goto end_publish;
            }
        }
        /* Read back both files: a short write must never be reported as success. */
        {
            unsigned char *check=NULL;size_t check_size=0;
            int ok=1;
            if (catalog_changed&&(!nx_lut_order_read(catalog,&check,&check_size)||
                check_size!=used||memcmp(check,catalog_out,used))) ok=0;
            free(check);check=NULL;
            if (ok&&cycle_changed&&(!nx_lut_order_read(cycle,&check,&check_size)||
                check_size!=cycle_used||memcmp(check,cycle_out,cycle_used))) ok=0;
            free(check);
            if (!ok) {
                if (cycle_changed) nx_lut_pub_rollback(&pub_cycle,dir);
                if (catalog_changed) nx_lut_pub_rollback(&pub_catalog,dir);
                snprintf(reason,cap,"lut_order_write_failed");
                goto end_publish;
            }
        }
        if (catalog_changed) nx_lut_pub_commit(&pub_catalog);
        if (cycle_changed) nx_lut_pub_commit(&pub_cycle);
        result=1;reason[0]=0;
end_publish:
        nx_lut_pub_end(dir);
    }
free_all:
    free(old);free(old_cycle);free(old_raw);free(old_cycle_raw);
    free(rows);free(cycle_rows);free(catalog_out);free(cycle_out);free(order);
    return result;
done:
    free(old);free(old_cycle);free(old_raw);free(old_cycle_raw);
    return 0;
}
static inline int nx_lut_order_version(char out[17]) {
    char path[256];unsigned char *data=NULL;size_t size=0;
    if (!nx_lut_order_target("looks.txt",path,sizeof path)||!nx_lut_order_read(path,&data,&size)) return 0;
    nx_lut_order_hash(data,size,out);free(data);return 1;
}
/* ------------------------------------------------------------------ *
 * Catalogue management (NXConnect V16): rename and backup-then-remove.
 *
 * Both mutations use the same version contract as the order write, so a
 * concurrent card change is refused instead of overwritten. Removal moves the
 * whole look directory into .state/lut-backups on the same filesystem: the
 * runtime stops seeing it, the bytes stay on the card, and no recursive
 * delete runs on the camera.
 * ------------------------------------------------------------------ */
#define NX_LUT_BASE_ID "nx300-adjust-base"
static inline int nx_lut_manage_label(const char *value) {
    size_t length=strlen(value);
    if (!length||length>191) return 0;
    for (const unsigned char *p=(const unsigned char *)value;*p;p++)
        if (*p<32||*p==127||*p=='|') return 0;
    return 1;
}
static inline int nx_lut_manage_prepare(const char *version,char *path,unsigned char **data,size_t *size,
                                        char *reason,size_t cap) {
    /* Mutations require the real target: the rollback copy is only for readers. */
    if (!nx_lut_file("looks.txt",path)) {snprintf(reason,cap,"lut_manage_catalog_invalid");return 0;}
    if (!nx_lut_order_read(path,data,size)) {snprintf(reason,cap,"lut_manage_catalog_invalid");return 0;}
    char current[17];nx_lut_order_hash(*data,*size,current);
    if (!version||strcmp(version,current)) {
        snprintf(reason,cap,"lut_manage_version_mismatch");
        free(*data);*data=NULL;*size=0;return 0;
    }
    return 1;
}
static inline int nx_lut_manage_verify_label(const char *path,const char *id,const char *label) {
    unsigned char *data=NULL;size_t size=0;
    if (!nx_lut_order_read(path,&data,&size)) return 0;
    struct nx_lut_order_row *rows=calloc(NX_LUT_MAX_LOOKS,sizeof *rows);
    unsigned count=0;int ok=0;
    if (rows&&nx_lut_order_parse(data,size,rows,&count))
        for (unsigned i=0;i<count;i++)
            if (!strcmp(rows[i].fields[0],id)) {ok=!strcmp(rows[i].fields[1],label);break;}
    free(rows);free(data);return ok;
}
static inline int nx_lut_rename_look(const char *version,const char *id,const char *label,
                                     char *reason,size_t cap) {
    if (!nx_lut_id_valid(id)) {snprintf(reason,cap,"lut_manage_not_found");return 0;}
    if (!nx_lut_manage_label(label)) {snprintf(reason,cap,"lut_manage_label_invalid");return 0;}
    char path[256];unsigned char *old=NULL;size_t size=0;
    if (!nx_lut_manage_prepare(version,path,&old,&size,reason,cap)) return 0;
    struct nx_lut_order_row *rows=calloc(NX_LUT_MAX_LOOKS,sizeof *rows);
    unsigned char *out=malloc(NX_LUT_ORDER_MAX_BYTES+1);
    int result=0,found=0,same=0;unsigned count=0;size_t used=0;
    if (!rows||!out) {snprintf(reason,cap,"lut_manage_write_failed");goto done;}
    if (!nx_lut_order_parse(old,size,rows,&count)) {snprintf(reason,cap,"lut_manage_catalog_invalid");goto done;}
    for (unsigned i=0;i<count;i++) {
        char *fields[9];memcpy(fields,rows[i].fields,sizeof fields);
        if (!strcmp(fields[0],id)) {found=1;if (!strcmp(fields[1],label)) same=1;fields[1]=(char *)label;}
        if (!nx_lut_order_append_row(out,NX_LUT_ORDER_MAX_BYTES,&used,fields)) {
            snprintf(reason,cap,"lut_manage_write_failed");goto done;
        }
    }
    if (!found) {snprintf(reason,cap,"lut_manage_not_found");goto done;}
    /* Same id and same label: no card write and no fsync. */
    if (same) {result=1;reason[0]=0;goto done;}
    {
        char dir[256];
        struct nx_lut_pub pub;
        if (!nx_lut_pub_dir(dir,sizeof dir,1)) {
            snprintf(reason,cap,"lut_manage_write_failed");goto done;
        }
        if (!nx_lut_pub_begin(dir)) {
            snprintf(reason,cap,"lut_manage_busy");goto done;
        }
        int published=nx_lut_pub_publish(&pub,dir,path,out,used);
        if (published<=0) {
            if (published<0) nx_lut_pub_rollback(&pub,dir);
            snprintf(reason,cap,published<0?"lut_manage_durability_unconfirmed":"lut_manage_write_failed");
            nx_lut_pub_end(dir);
            goto done;
        }
        if (!nx_lut_manage_verify_label(path,id,label)) {
            nx_lut_pub_rollback(&pub,dir);
            snprintf(reason,cap,"lut_manage_write_failed");
            nx_lut_pub_end(dir);
            goto done;
        }
        nx_lut_pub_commit(&pub);
        nx_lut_pub_end(dir);
    }
    result=1;
done:
    free(rows);free(out);free(old);
    if (result) reason[0]=0;
    return result;
}
/* True when another deployed blend recipe names this look as source A or B.
 * Removing it would leave a blend that can no longer be reconstructed. */
static inline int nx_lut_manage_blend_reference(const char *id) {
    const char *root=nx_lut_data_root();if (!root) return 1;
    char directory[768];
    if (snprintf(directory,sizeof directory,"%s/looks",root)>=(int)sizeof directory) return 1;
    DIR *dir=opendir(directory);if (!dir) return 0;
    struct dirent *entry;int referenced=0;
    while (!referenced&&(entry=readdir(dir))) {
        if (entry->d_name[0]=='.') continue;
        char file[1024];
        if (snprintf(file,sizeof file,"%s/%s/blend.txt",directory,entry->d_name)>=(int)sizeof file) continue;
        FILE *in=fopen(file,"r");if (!in) continue;
        char line[256];
        while (fgets(line,sizeof line,in)) {
            line[strcspn(line,"\r\n")]=0;
            if (!strncmp(line,"a=",2)&&!strcmp(line+2,id)) {referenced=1;break;}
            if (!strncmp(line,"b=",2)&&!strcmp(line+2,id)) {referenced=1;break;}
        }
        fclose(in);
    }
    closedir(dir);return referenced;
}
/* Defined later; declared here so the management helpers can read the
 * published selection without reordering the whole header. */
static inline int nx_lut_read_selection_with_strength(const char *file,unsigned int *generation,char *path,unsigned int *strength);
static inline int nx_lut_selection_id(const char *selected,char id[64],struct nx_lut_tune *t);
static inline int nx_lut_manage_selected(const char *id) {
    unsigned int generation=0,strength=100;char path[256],selected[64];struct nx_lut_tune tune={{0}};
    if (!nx_lut_read_selection_with_strength(NX_LUT_SELECTION,&generation,path,&strength)||!generation) return 0;
    if (!nx_lut_selection_id(path,selected,&tune)) return 0;
    return !strcmp(selected,id);
}
/* Line-oriented helpers used by removal. They never write: the caller
 * publishes the returned bytes through the non-overwriting protocol, so a
 * failed later step restores every file together. */
static inline int nx_lut_manage_favorites_filter(const char *path,const char *id,
        unsigned char **out,size_t *out_size,int *present,int *changed) {
    *out=NULL;*out_size=0;*present=0;*changed=0;
    struct stat state;
    if (lstat(path,&state)) return errno==ENOENT;
    *present=1;
    unsigned char *data=NULL;size_t size=0;
    if (!nx_lut_order_read(path,&data,&size)) return 0;
    unsigned char *buffer=malloc(size+1);
    if (!buffer) {free(data);return 0;}
    size_t used=0;
    char *p=(char *)data,*end=(char *)data+size;
    while (p<end) {
        char *nl=memchr(p,'\n',(size_t)(end-p));char *line_end=nl?nl:end;
        size_t length=(size_t)(line_end-p);
        if (length&&p[length-1]=='\r') length--;
        if (length==strlen(id)&&!strncmp(p,id,length)) *changed=1;
        else { memcpy(buffer+used,p,length);used+=length;buffer[used++]='\n'; }
        p=nl?nl+1:end;
    }
    free(data);
    *out=buffer;*out_size=used;return 1;
}
/* Dual-slot favourites live in NXFAV1 checksummed records, not plain lines.
 * Return a freshly addressed record for the older slot when the logical list
 * contains the deleted look; the other slot stays as the older rollback copy. */
static inline int nx_lut_manage_favorites_slots_filter(const char *root,const char *id,
        char slot_path[768],unsigned char **out,size_t *out_size,int *changed) {
    *out=NULL;*out_size=0;*changed=0;slot_path[0]=0;
    char paths[2][768];unsigned long long gen[2]={0,0};
    char candidate[NX_FAVORITES_BODY_MAX],body[NX_FAVORITES_BODY_MAX];
    int best=-1;unsigned long long best_gen=0;
    body[0]=0;
    for(int i=0;i<2;i++) {
        if(!nx_favorites_slot_path(paths[i],sizeof paths[i],root,i))return 0;
        unsigned long long value=0;
        if(nx_favorites_slot_read(paths[i],candidate,sizeof candidate,&value)) {
            gen[i]=value;
            if(best<0||value>best_gen) {
                memcpy(body,candidate,sizeof body);
                best=i;best_gen=value;
            }
        }
    }
    if(best<0)return 1;
    int found=0;size_t used=0,length=strlen(body);
    char *p=body,*end=body+length;
    while(p<end) {
        char *nl=memchr(p,'\n',(size_t)(end-p));char *line_end=nl?nl:end;
        size_t len=(size_t)(line_end-p);
        if(len==strlen(id)&&!strncmp(p,id,len))found=1;
        else {memcpy(candidate+used,p,len);used+=len;candidate[used++]='\n';}
        p=nl?nl+1:end;
    }
    if(!found)return 1;
    candidate[used]=0;
    if(!nx_favorites_body_valid(candidate,used))return 0;
    unsigned long long next=(gen[0]>gen[1]?gen[0]:gen[1])+1;
    if(!next)return 0;
    int slot=gen[0]<=gen[1]?0:1;
    size_t record_cap=NX_FAVORITES_BODY_MAX+80;
    char *record=malloc(record_cap);
    if(!record)return 0;
    int record_len=snprintf(record,record_cap,"NXFAV1 %llu %08x %s",next,
                            nx_tune_checksum(candidate),candidate);
    if(record_len<0||(size_t)record_len>=record_cap){free(record);return 0;}
    if(snprintf(slot_path,768,"%s",paths[slot])>=768){free(record);return 0;}
    *out=(unsigned char *)record;*out_size=(size_t)record_len;*changed=1;
    return 1;
}
static inline int nx_lut_manage_cycle_filter(const char *path,const char *id,
        unsigned char **out,size_t *out_size,int *present,int *changed) {
    *out=NULL;*out_size=0;*present=0;*changed=0;
    struct stat state;
    if (lstat(path,&state)) return errno==ENOENT;
    *present=1;
    unsigned char *data=NULL;size_t size=0;
    if (!nx_lut_order_read(path,&data,&size)) return 0;
    struct nx_lut_order_row *rows=calloc(NX_LUT_MAX_LOOKS,sizeof *rows);
    unsigned char *buffer=malloc(NX_LUT_ORDER_MAX_BYTES+1);
    unsigned count=0;int ok=rows&&buffer&&nx_lut_order_parse(data,size,rows,&count);
    size_t used=0;
    for (unsigned i=0;ok&&i<count;i++) {
        if (!strcmp(rows[i].fields[0],id)) {*changed=1;continue;}
        if (!nx_lut_order_append_row(buffer,NX_LUT_ORDER_MAX_BYTES,&used,rows[i].fields)) ok=0;
    }
    free(rows);free(data);
    if (!ok) {free(buffer);return 0;}
    *out=buffer;*out_size=used;return 1;
}
/* Camera groups are line records (G|... and L|<look>|<groups>). Only the
 * look's own L record is dropped; the look id is never a group id. */
static inline int nx_lut_manage_groups_filter(const char *path,const char *id,
        unsigned char **out,size_t *out_size,int *present,int *changed) {
    *out=NULL;*out_size=0;*present=0;*changed=0;
    struct stat state;
    if (lstat(path,&state)) return errno==ENOENT;
    *present=1;
    unsigned char *data=NULL;size_t size=0;
    if (!nx_lut_order_read(path,&data,&size)) return 0;
    unsigned char *buffer=malloc(size+1);
    if (!buffer) {free(data);return 0;}
    size_t used=0;
    char needle[128];
    int needle_length=snprintf(needle,sizeof needle,"L|%s|",id);
    char *p=(char *)data,*end=(char *)data+size;
    while (p<end) {
        char *nl=memchr(p,'\n',(size_t)(end-p));char *line_end=nl?nl:end;
        size_t length=(size_t)(line_end-p);
        if (length&&p[length-1]=='\r') length--;
        if (needle_length>0&&length>=(size_t)needle_length&&!strncmp(p,needle,(size_t)needle_length)) *changed=1;
        else { memcpy(buffer+used,p,length);used+=length;buffer[used++]='\n'; }
        p=nl?nl+1:end;
    }
    free(data);
    *out=buffer;*out_size=used;return 1;
}
static inline int nx_lut_manage_verify_absent(const char *path,const char *id) {
    unsigned char *data=NULL;size_t size=0;
    if (!nx_lut_order_read(path,&data,&size)) return 0;
    struct nx_lut_order_row *rows=calloc(NX_LUT_MAX_LOOKS,sizeof *rows);
    unsigned count=0;int ok=0;
    if (rows&&nx_lut_order_parse(data,size,rows,&count)) {
        ok=1;
        for (unsigned i=0;i<count;i++) if (!strcmp(rows[i].fields[0],id)) {ok=0;break;}
    }
    free(rows);free(data);return ok;
}
static inline int nx_lut_delete_look(const char *version,const char *id,char *reason,size_t cap,
                                     const char *backup_label) {
    if (!nx_lut_id_valid(id)) {snprintf(reason,cap,"lut_manage_not_found");return 0;}
    if (!strcmp(id,NX_LUT_BASE_ID)) {snprintf(reason,cap,"lut_manage_protected");return 0;}
    char path[256];unsigned char *old=NULL;size_t size=0;
    if (!nx_lut_manage_prepare(version,path,&old,&size,reason,cap)) return 0;
    struct nx_lut_order_row *rows=calloc(NX_LUT_MAX_LOOKS,sizeof *rows);
    unsigned char *out=malloc(NX_LUT_ORDER_MAX_BYTES+1);
    int result=0,found=0,moved=0,marker=0;
    unsigned count=0;size_t used=0;
    unsigned char *cycle_new=NULL,*fav_new=NULL,*fav_slot_new=NULL,*groups_new=NULL;
    size_t cycle_size=0,fav_size=0,fav_slot_size=0,groups_size=0;
    int cycle_present=0,cycle_changed=0,fav_present=0,fav_changed=0,
        fav_slot_changed=0,groups_present=0,groups_changed=0;
    char fav_slot_path[768]="";
    struct nx_lut_pub pubs[6];int pub_count=0;
    char dir[256];
    const char *pub_path[6];const unsigned char *pub_data[6];size_t pub_size[6];
    if (!rows||!out) {snprintf(reason,cap,"lut_manage_write_failed");goto done;}
    if (!nx_lut_order_parse(old,size,rows,&count)) {snprintf(reason,cap,"lut_manage_catalog_invalid");goto done;}
    for (unsigned i=0;i<count;i++) if (!strcmp(rows[i].fields[0],id)) {found=1;break;}
    if (!found) {snprintf(reason,cap,"lut_manage_not_found");goto done;}
    if (nx_lut_manage_selected(id)) {snprintf(reason,cap,"lut_manage_selected");goto done;}
    if (nx_lut_manage_blend_reference(id)) {snprintf(reason,cap,"lut_manage_blend_referenced");goto done;}
    for (unsigned i=0;i<count;i++) {
        if (!strcmp(rows[i].fields[0],id)) continue;
        if (!nx_lut_order_append_row(out,NX_LUT_ORDER_MAX_BYTES,&used,rows[i].fields)) {
            snprintf(reason,cap,"lut_manage_write_failed");goto done;
        }
    }
    const char *root=nx_lut_data_root();
    char cycle_path[512],fav_path[512],groups_path[512],backup_root[768],backup[1024],source[1024];
    if (!root||
        snprintf(cycle_path,sizeof cycle_path,"%s/looks-cycle.txt",root)>=(int)sizeof cycle_path||
        snprintf(fav_path,sizeof fav_path,"%s/.state/lut-favorites",root)>=(int)sizeof fav_path||
        snprintf(groups_path,sizeof groups_path,"%s/.state/lut-groups.txt",root)>=(int)sizeof groups_path||
        snprintf(backup_root,sizeof backup_root,"%s/.state/lut-backups",root)>=(int)sizeof backup_root||
        snprintf(source,sizeof source,"%s/looks/%s",root,id)>=(int)sizeof source) {
        snprintf(reason,cap,"lut_manage_write_failed");goto done;
    }
    /* Keep the cycle subset, favourites and the camera group record consistent
     * with the removal; every file is published through the same transaction. */
    if (!nx_lut_manage_cycle_filter(cycle_path,id,&cycle_new,&cycle_size,&cycle_present,&cycle_changed)) {
        snprintf(reason,cap,"lut_manage_cycle_invalid");goto done;
    }
    if (!nx_lut_manage_favorites_filter(fav_path,id,&fav_new,&fav_size,&fav_present,&fav_changed)||
        !nx_lut_manage_favorites_slots_filter(root,id,fav_slot_path,&fav_slot_new,&fav_slot_size,&fav_slot_changed)||
        !nx_lut_manage_groups_filter(groups_path,id,&groups_new,&groups_size,&groups_present,&groups_changed)) {
        snprintf(reason,cap,"lut_manage_write_failed");goto done;
    }
    if (!nx_lut_pub_dir(dir,sizeof dir,1)) {
        snprintf(reason,cap,"lut_manage_write_failed");goto done;
    }
    if (!nx_lut_pub_begin(dir)) {
        snprintf(reason,cap,"lut_manage_busy");goto done;
    }
    marker=1;
    pub_path[pub_count]=path;pub_data[pub_count]=out;pub_size[pub_count]=used;pub_count++;
    if (cycle_present&&cycle_changed) {pub_path[pub_count]=cycle_path;pub_data[pub_count]=cycle_new;pub_size[pub_count]=cycle_size;pub_count++;}
    if (fav_present&&fav_changed) {pub_path[pub_count]=fav_path;pub_data[pub_count]=fav_new;pub_size[pub_count]=fav_size;pub_count++;}
    if (fav_slot_changed) {pub_path[pub_count]=fav_slot_path;pub_data[pub_count]=fav_slot_new;pub_size[pub_count]=fav_slot_size;pub_count++;}
    if (groups_present&&groups_changed) {pub_path[pub_count]=groups_path;pub_data[pub_count]=groups_new;pub_size[pub_count]=groups_size;pub_count++;}
    int published=1;
    int index=0;
    for (;index<pub_count;index++) {
        published=nx_lut_pub_publish(&pubs[index],dir,pub_path[index],pub_data[index],pub_size[index]);
        if (published<=0) break;
    }
    if (published<=0) {
        if (published<0) nx_lut_pub_rollback(&pubs[index],dir);
        for (int i=index-1;i>=0;i--) nx_lut_pub_rollback(&pubs[i],dir);
        snprintf(reason,cap,published<0?"lut_manage_durability_unconfirmed":"lut_manage_write_failed");
        goto rollback_files;
    }
    if (mkdir(backup_root,0755)&&errno!=EEXIST) {
        snprintf(reason,cap,"lut_manage_backup_failed");
        goto rollback_published;
    }
    {
        unsigned long serial=nx_lut_pub_serial();
        int fits=0;
        for (int attempt=0;attempt<8&&!fits;attempt++) {
            /* The backup directory name must not exist: renaming onto an
             * existing directory entry is exactly what corrupts this exFAT. */
            fits=snprintf(backup,sizeof backup,"%s/%s-%s-%ld-%lu",
                backup_root,backup_label,id,(long)getpid(),serial+(unsigned long)attempt)<(int)sizeof backup&&
                nx_lut_pub_absent(backup);
        }
        if (!fits) {snprintf(reason,cap,"lut_manage_backup_failed");goto rollback_published;}
    }
    if (rename(source,backup)) {snprintf(reason,cap,"lut_manage_backup_failed");goto rollback_published;}
    moved=1;
    if (!nx_lut_manage_verify_absent(path,id)) {
        snprintf(reason,cap,"lut_manage_write_failed");goto restore_backup;
    }
    if (cycle_present&&cycle_changed) {
        unsigned char *check=NULL;size_t check_size=0;
        int ok=nx_lut_order_read(cycle_path,&check,&check_size)&&
            check_size==cycle_size&&!memcmp(check,cycle_new,cycle_size);
        free(check);
        if (!ok) {snprintf(reason,cap,"lut_manage_write_failed");goto restore_backup;}
    }
    for (int i=0;i<pub_count;i++) nx_lut_pub_commit(&pubs[i]);
    result=1;reason[0]=0;
    goto rollback_files;
restore_backup:
    if (moved&&nx_lut_pub_absent(source)) rename(backup,source);
rollback_published:
    for (int i=pub_count-1;i>=0;i--) nx_lut_pub_rollback(&pubs[i],dir);
rollback_files:
    if (marker) nx_lut_pub_end(dir);
done:
    free(rows);free(out);free(old);
    free(cycle_new);free(fav_new);free(fav_slot_new);free(groups_new);
    return result;
}
#include "lut_tune_cache.h"
static inline int nx_lut_uint(const char *value,unsigned int *out) {
    if (!*value) return 0;
    unsigned int number=0;
    for (const unsigned char *p=(const unsigned char *)value;*p;p++) {
        if (*p<'0' || *p>'9' || number>(UINT_MAX-(*p-'0'))/10U) return 0;
        number=number*10U+(*p-'0');
    }
    *out=number;return 1;
}
static inline int nx_lut_u64(const char *value,unsigned long long *out) {
    if (!*value) return 0;
    unsigned long long number=0;
    for (const unsigned char *p=(const unsigned char *)value;*p;p++) {
        if (*p<'0' || *p>'9' || number>(ULLONG_MAX-(*p-'0'))/10ULL) return 0;
        number=number*10ULL+(*p-'0');
    }
    *out=number;return 1;
}
static inline int nx_lut_starttime(int pid,unsigned long long *start) {
    char file[64],body[4096];snprintf(file,sizeof file,"/proc/%d/stat",pid);
    FILE *in=fopen(file,"r");if (!in) return 0;
    int ok=fgets(body,sizeof body,in)!=NULL;fclose(in);
    char *p=ok?strrchr(body,')'):NULL;if (!p || p[1]!=' ') return 0;p+=2;
    for (int field=3;field<22;field++) { p=strchr(p,' ');if (!p) return 0;p++; }
    char *end=p;while (*end && !isspace((unsigned char)*end)) end++;*end=0;
    return nx_lut_u64(p,start) && *start;
}
static inline int nx_lut_mem(int fd,unsigned int address,void *data,size_t size) {
    return pread(fd,data,size,(off_t)address)==(ssize_t)size;
}
/* Named-thread census, same protocol as runtime/live_loader_core.h and the
 * panel's liveview snapshot: videosrc plus udd_intr_handle. */
static inline int nx_lut_comm_count(int pid,const char *wanted,unsigned *count) {
    char path[64],line[128];
    snprintf(path,sizeof path,"/proc/%d/task",pid);
    DIR *directory=opendir(path);if (!directory) return 0;
    *count=0;int ok=1;errno=0;
    struct dirent *entry;
    while ((entry=readdir(directory))) {
        char *end;long tid=strtol(entry->d_name,&end,10);
        if (!*entry->d_name||*end||tid<=0) continue;
        snprintf(path,sizeof path,"/proc/%d/task/%ld/comm",pid,tid);
        FILE *comm=fopen(path,"r");if (!comm) {ok=0;break;}
        int got=fgets(line,sizeof line,comm)!=NULL,failed=ferror(comm);fclose(comm);
        if (!got||failed) {ok=0;break;}
        line[strcspn(line,"\r\n")]=0;
        if (!strcmp(line,wanted))++*count;
        errno=0;
    }
    if (errno) ok=0;
    closedir(directory);return ok;
}
static inline int nx_lut_mem_read(int pid,unsigned int address,void *data,size_t size) {
    char file[64];snprintf(file,sizeof file,"/proc/%d/mem",pid);
    int fd=open(file,O_RDONLY|O_CLOEXEC);if (fd<0) return 0;
    int ok=pread(fd,data,size,(off_t)address)==(ssize_t)size;
    close(fd);return ok;
}
/* Observation only — never a control. 1=live view ready, 0=not yet
 * (playback, menus, transition), -1=cannot observe. Same addresses and
 * thread checks the loader's admission and the panel's pre-show gate use. */
static inline int nx_lut_liveview_snapshot(int pid,unsigned *videosrc,unsigned *udd) {
    uint32_t application=0,state=0,preview=0,native=0;
    *videosrc=*udd=0;
    if (!nx_lut_mem_read(pid,0x4c9c5c,&application,4) || application!=0x24c0b8) return -1;
    if (!nx_lut_comm_count(pid,"videosrc",videosrc) || !nx_lut_comm_count(pid,"udd_intr_handle",udd)) return -1;
    if (!nx_lut_mem_read(pid,0x4c9c64,&state,4)) return -1;
    if (state!=0x4c9f04) return 0;
    if (!nx_lut_mem_read(pid,0x4c9f04,&preview,4) || preview!=0x24c838 || preview>UINT32_MAX-0x34) return -1;
    if (!nx_lut_mem_read(pid,preview+0x34,&native,4)) return -1;
    /* Healthy NX300M 1.15 liveview runs native_state=2231780; 7 is the ARM
     * fixture marker (live_loader_core.h). */
    return (native==7||native==2231780)&&*videosrc>=1&&*udd>=2?1:0;
}
/* Locate the original camera process by its executable identity, the same
 * names panel_is_stock_parent and the preview wrappers accept. Fixture mode
 * may pin the candidate through NX_LUT_CAMERA_PID: qemu's -L prefix rewrites
 * top-level /proc listing to the firmware dump, so user-space fixtures pin
 * the state double's pid instead. The snapshot below still rejects a pin
 * that does not carry the stock application identity, and the sync chain
 * re-verifies identity on every control. */
static inline int nx_lut_camera_pid_scan(void) {
    const char *fixture=getenv("NX_SF_PROBE_FIXTURE");
    if (fixture && !strcmp(fixture,"1")) {
        const char *override=getenv("NX_LUT_CAMERA_PID");
        if (override && *override) {
            unsigned long long value=0;
            if (nx_lut_u64(override,&value) && value>1 && value<=INT_MAX) return (int)value;
        }
    }
    DIR *tasks=opendir("/proc");if (!tasks) return 0;
    struct dirent *entry;int pid=0;
    while ((entry=readdir(tasks))) {
        char *end;long value=strtol(entry->d_name,&end,10);
        if (*entry->d_name && !*end && value>1) {
            char path[64],exe[128];ssize_t len;
            snprintf(path,sizeof path,"/proc/%ld/exe",value);
            len=readlink(path,exe,sizeof exe-1);
            if (len>0) { exe[len]=0;
                char *name=strrchr(exe,'/');name=name?name+1:exe;
                if (!strcmp(name,"di-camera-app-nx300")||!strcmp(name,"di-camera-app")) {pid=(int)value;break;}
            }
        }
    }
    closedir(tasks);return pid;
}
static inline int nx_lut_liveview_ready(int pid) {
    unsigned videosrc=0,udd=0;
    int observed=nx_lut_liveview_snapshot(pid,&videosrc,&udd);
    if (observed>=0) return observed;
    /* Fixture parity with the loader's admission: an unobservable target in
     * fixture mode counts as ready so existing chain-level fixtures keep
     * running their inline sync. Production stays conservative: the deferred
     * worker re-polls, and every sync still passes the full chain admission. */
    const char *fixture=getenv("NX_SF_PROBE_FIXTURE");
    if (fixture && !strcmp(fixture,"1")) return 1;
    return 0;
}
/* The caller has already verified the camera identity and translated its PID
 * through /proc when running under QEMU. RAM markers add a lifetime, layout,
 * permissions and live binding check; they are not readiness by themselves. */
static inline int nx_lut_ram_hook_ready(int camera_pid,int host_pid,const char *root) {
    const char *diag=getenv("NX_FN_KEY_LOG");
    FILE *in=fopen(NX_LUT_RAM_MARKER,"r");if (!in) return 0;
    char marker[384],*fields[5],*p=marker;int count=0;
    size_t bytes=fread(marker,1,sizeof marker-1,in);int extra=fgetc(in),failed=ferror(in);fclose(in);
    if (extra!=EOF || failed || !bytes) return 0;
    marker[bytes]=0;if (strlen(marker)!=bytes) return 0;
    while (*p) {
        while (isspace((unsigned char)*p)) p++;
        if (!*p) break;
        if (count==5) return 0;
        fields[count++]=p;
        while (*p && !isspace((unsigned char)*p)) p++;
        if (*p) *p++=0;
    }
    unsigned int pid,base,size;unsigned long long start,actual_start;
    if (count!=5 || !nx_lut_uint(fields[0],&pid) || pid!=(unsigned int)camera_pid ||
        !nx_lut_u64(fields[1],&start) || !start || !root || strcmp(root,fields[2]) ||
        !nx_lut_uint(fields[3],&base) || !base || base%4096 || !nx_lut_uint(fields[4],&size) ||
        !size || size>1024*1024 || size%4096 || base>UINT_MAX-size ||
        !nx_lut_starttime(host_pid,&actual_start) || start!=actual_start) return 0;
    char file[64];snprintf(file,sizeof file,"/proc/%d/mem",host_pid);
    int fd=open(file,O_RDONLY);if (fd<0) return 0;
    struct nx_lut_ram_header h;struct nx_lut_ram_config config;int ok=0;const char *why="ok";
    config.size=0;
    if (!nx_lut_mem(fd,base,&h,sizeof h)) {why="header-unreadable";goto done;}
    if (h.magic!=NX_LUT_RAM_MAGIC||h.abi!=NX_LUT_RAM_ABI) {why="header-magic";goto done;}
    if (h.reserved[3]!=NX_LUT_BLOB_BUILD) {why="resident-code-build";goto done;}
    if (h.blob_size!=size) {why="header-size";goto done;}
    if (h.code_size!=h.data_offset || h.data_offset<4096 || h.data_offset>=size ||
        h.data_offset%4096 || h.data_size!=size-h.data_offset) {why="header-layout";goto done;}
    if (h.config_size!=sizeof config) {why="config-size";goto done;}
    if (h.config_offset<h.data_offset || h.config_offset%4 ||
        h.config_offset>size-sizeof config || h.update_entry<sizeof h || h.update_entry>=h.code_size ||
        h.ipcs_entry<sizeof h || h.ipcs_entry>=h.code_size || h.update_entry==h.ipcs_entry || h.update_entry%4 || h.ipcs_entry%4) {why="entry-layout";goto done;}
    if (h.reserved[0]<h.data_offset || h.reserved[0]>size ||
        (h.reserved[1]!=NX_LUT_RAM_CONTEXT_STRIDE_V1 && h.reserved[1]!=NX_LUT_RAM_CONTEXT_STRIDE_DIAGNOSTIC_V1 &&
            h.reserved[1]!=NX_LUT_RAM_CONTEXT_STRIDE_STATS_V3 &&
            h.reserved[1]!=NX_LUT_RAM_CONTEXT_STRIDE_DUAL_V4) || h.reserved[2]!=8 ||
        h.reserved[1]*h.reserved[2]>size-h.reserved[0]) {why="context-layout";goto done;}
    if (!nx_lut_mem(fd,base+h.config_offset,&config,sizeof config)) {why="config-unreadable";goto done;}
    if (config.abi!=NX_LUT_RAM_ABI || config.size!=sizeof config || config.enabled!=1 ||
        !memchr(config.root,0,sizeof config.root) || strcmp(config.root,root)) {why="config-fields";goto done;}
    if (config.original_update<0x350dc0 || config.original_ipcs<0x955c8) {why="config-originals";goto done;}
    unsigned int iq=config.original_update-0x350dc0,udd=config.original_ipcs-0x955c8;
    if (iq>UINT_MAX-0x3c2ab8 || udd>UINT_MAX-0x956b8 || config.original_reset!=iq+0x350e0c ||
        config.lut_vptr!=iq+0x3bfd08 || config.factory_red!=iq+0x36b184) {why="config-offsets";goto done;}
    unsigned int update,ipcs;
    if (!nx_lut_mem(fd,iq+0x3bfd08,&update,4) || update!=base+h.update_entry ||
        !nx_lut_mem(fd,iq+0x3c2ab4,&ipcs,4) || ipcs!=base+h.ipcs_entry) {why="hook-slots";goto done;}
    snprintf(file,sizeof file,"/proc/%d/maps",host_pid);in=fopen(file,"r");if (!in) goto done;
    char line[1024];unsigned int seen=0;
    while (fgets(line,sizeof line,in)) {
        unsigned long long lo,hi,offset,inode;unsigned int major,minor;char perm[5],path[512]="";
        int n=sscanf(line,"%llx-%llx %4s %llx %x:%x %llu %511[^\n]",&lo,&hi,perm,&offset,&major,&minor,&inode,path);
        if (n<7) continue;
        char *name=path;while (*name==' ') name++;
        int anonymous=!inode && (!*name || !strncmp(name,"[anon:",6));
        if (anonymous && lo<=base && hi>=(unsigned long long)base+h.code_size && !strcmp(perm,"r-xp")) seen|=1;
        if (anonymous && lo<=(unsigned long long)base+h.data_offset && hi>=(unsigned long long)base+size && !strcmp(perm,"rw-p")) seen|=2;
        const char *last=strrchr(name,'/');last=last?last+1:name;
        if (!strcmp(last,"libiq-fw-slpcam.so")) {
            if (perm[0]=='r' && perm[2]=='x' && lo<=config.original_update && hi>=(unsigned long long)config.original_reset+12) seen|=4;
            if (perm[0]=='r' && perm[1]=='w' && perm[2]=='-' && lo<=iq+0x3bfd08 && hi>=(unsigned long long)iq+0x3c2ab8) seen|=8;
            if (perm[0]=='r' && lo<=config.factory_red && hi>=(unsigned long long)config.factory_red+1460) seen|=16;
        }
        if (!strcmp(last,"libudd.so.3.1") && perm[0]=='r' && perm[2]=='x' &&
            lo<=config.original_ipcs && hi>=(unsigned long long)config.original_ipcs+240) seen|=32;
    }
    ok=!ferror(in) && seen==63;fclose(in);
    if (!ok) {why="maps-coverage";goto done;}
    if (ok) ok=nx_lut_starttime(host_pid,&actual_start) && actual_start==start;
    if (!ok) {why="starttime";goto done;}
done:
    if (diag && !ok) {
        FILE *log=fopen(diag,"a");
        if (log) {
            fprintf(log,"%s hook-ready fail why=%s base=%u size=%u config_size=%u resident_config_size=%u build=%u\n",
                "NX_READY_DIAG:",why,base,size,(unsigned)sizeof config,config.size,NX_LUT_BLOB_BUILD);
            fclose(log);
        }
    }
    close(fd);return ok;
}
static inline int nx_lut_hook_binding_ready(int camera_pid,int host_pid,const char *root) {
    struct stat state;
    if (!lstat(NX_LUT_RAM_MARKER,&state)) return nx_lut_ram_hook_ready(camera_pid,host_pid,root);
    return errno==ENOENT; /* Existing preload hook protocol is unchanged. */
}
static inline int nx_lut_so_mapped(int pid) {
    char file[64],line[1024];snprintf(file,sizeof file,"/proc/%d/maps",pid);
    FILE *in=fopen(file,"r");if (!in) return 0;
    int found=0;
    while (fgets(line,sizeof line,in)) {
        unsigned long long lo,hi,offset,inode;unsigned int major,minor;char perm[5],path[512]="";
        if (sscanf(line,"%llx-%llx %4s %llx %x:%x %llu %511[^\n]",&lo,&hi,perm,&offset,&major,&minor,&inode,path)!=8) continue;
        const char *name=strrchr(path,'/');name=name?name+1:path;
        if (!strcmp(name,"lut_port.so") && !strcmp(perm,"r-xp")) { found=1;break; }
    }
    if (ferror(in)) found=0;
    fclose(in);return found;
}
static inline void nx_lut_ready_diag(const char *why) {
    const char *log=getenv("NX_FN_KEY_LOG");
    if (!log) return;
    FILE *out=fopen(log,"a");
    if (!out) return;
    fprintf(out,"%s hook-ready fail why=%s\n","NX_READY_DIAG:",why);
    fclose(out);
}
static inline int nx_lut_hook_ready(void) {
    FILE *in=fopen("/var/run/nx300m-lut-hook","r");if (!in) {nx_lut_ready_diag("no-hook-marker");return 0;}
    unsigned int pid=0;char text[16],root[161],extra;
    int fields=fscanf(in,"%15s %160s %c",text,root,&extra);fclose(in);
    const char *configured=nx_lut_data_root();
    if (fields!=2 || !nx_lut_uint(text,&pid) || !pid || pid>INT_MAX || !configured || strcmp(root,configured)) {
        nx_lut_ready_diag("marker-fields-or-root");return 0;
    }
    char file[64],exe[512];snprintf(file,sizeof file,"/proc/%u/exe",pid);
    ssize_t n=readlink(file,exe,sizeof exe-1);if (n<0) {nx_lut_ready_diag("exe-unreadable");return 0;}exe[n]=0;
    const char *name=strrchr(exe,'/');name=name?name+1:exe;
    if (strcmp(name,"di-camera-app-nx300") && strcmp(name,"di-camera-app")) {nx_lut_ready_diag("wrong-target");return 0;}
    struct stat state;
    if (!lstat(NX_LUT_RAM_MARKER,&state)) {
        /* Readiness comes from the resident immutable header and live call
         * slots. Per-shot telemetry may be absent or replaced at any time. */
        return nx_lut_ram_hook_ready((int)pid,(int)pid,configured);
    }
    if (errno==ENOENT && nx_lut_so_mapped((int)pid)) return 1;
    nx_lut_ready_diag("no-ram-marker");return 0;
}
static inline int nx_lut_strength(const char *value,unsigned int *out) {
    unsigned int number;
    if (!nx_lut_uint(value,&number) || number>100) return 0;
    *out=number;return 1;
}
static inline int nx_lut_selection_path(const char *path) {
    if (!path || path[0]!='/' || strlen(path)>255) return 0;
    for (const unsigned char *p=(const unsigned char *)path;*p;p++) if (*p<=32 || *p==127) return 0;
    return 1;
}
/* Two-field selections predate strength and retain their full-strength meaning.
 * Tokenize whole fields so a long path or malformed strength cannot be split
 * into an otherwise valid selection. Publish outputs only after full parsing. */
static inline int nx_lut_read_selection_with_strength(const char *file,unsigned int *generation,char *path,unsigned int *strength) {
    FILE *in=fopen(file,"r");if (!in) return 0;
    char body[512];size_t bytes=fread(body,1,sizeof body-1,in);
    int extra=fgetc(in),failed=ferror(in);fclose(in);
    if (extra!=EOF || failed || !bytes) return 0;
    body[bytes]=0;if (strlen(body)!=bytes) return 0;
    char *fields[3],*p=body;int count=0;
    while (*p) {
        while (isspace((unsigned char)*p)) p++;
        if (!*p) break;
        if (count==3) return 0;
        fields[count++]=p;
        while (*p && !isspace((unsigned char)*p)) p++;
        if (*p) *p++=0;
    }
    unsigned int parsed_generation,parsed_strength=100;
    if (count<2 || !nx_lut_uint(fields[0],&parsed_generation) || !nx_lut_selection_path(fields[1]) ||
        (count==3 && !nx_lut_strength(fields[2],&parsed_strength))) return 0;
    *generation=parsed_generation;strcpy(path,fields[1]);
    if (strength) *strength=parsed_strength;
    return 1;
}
static inline int nx_lut_read_selection(const char *file,unsigned int *generation,char *path) {
    return nx_lut_read_selection_with_strength(file,generation,path,NULL);
}
static inline int nx_lut_saved_path(char *path) {
    char root[PATH_MAX];
    if (!nx_lut_root(root)) return 0;
    return snprintf(path,PATH_MAX,"%s/.state/lut-choice",root)<PATH_MAX;
}
static inline int nx_lut_preview_preference(unsigned enabled) {
    const char *root=nx_lut_data_root();char directory[PATH_MAX];struct stat st;
    if(!root||enabled>1)return 0;
    if(snprintf(directory,sizeof directory,"%s/.state",root)>=(int)sizeof directory)return 0;
    if((mkdir(directory,0700)&&errno!=EEXIST)||lstat(directory,&st)||!S_ISDIR(st.st_mode))return 0;
    char data[2]={(char)('0'+enabled),'\n'};
    return nx_atomic_text_write_card(directory,"lut-preview",data,2)==1;
}
static inline int nx_lut_saved_stock(const char *file) {
    FILE *in=fopen(file,"r");if (!in) return 0;
    int valid=fgetc(in)=='0' && fgetc(in)=='\n' && fgetc(in)==EOF && !ferror(in);
    fclose(in);return valid;
}
/* A stock choice has no RAM selection file. Remember that it was deliberate,
 * including when the SD write failed, so reopening cannot revive an old look. */
static inline int nx_lut_mark_session(void) {
    const char *root=nx_lut_data_root();if (!root) return 0;
    FILE *out=fopen(NX_LUT_SESSION,"w");if (!out) return 0;
    int ok=fprintf(out,"%s\n",root)>=0;
    if (fclose(out)) ok=0;
    return ok;
}
static inline int nx_lut_selection_persisted(void) {
    /* The saved choice is one fact read through the unified dual-slot store;
     * UI, boot, CLI and cache protection must agree with this reader. */
    const char *root=nx_lut_data_root();struct nx_lut_choice choice;
    if (!root || !nx_lut_choice_read_root(root,&choice)) return 0;
    char current_path[256];unsigned int gen,strength;
    if (access(NX_LUT_SELECTION,F_OK)) return errno==ENOENT && choice.valid && choice.off;
    if (!nx_lut_read_selection_with_strength(NX_LUT_SELECTION,&gen,current_path,&strength)) return 0;
    return choice.valid && !choice.off && choice.generation==gen &&
        choice.strength==strength && !strcmp(choice.table,current_path);
}
/* The caller holds the shared engine lock. Card choices use fixed slots;
 * incomplete writes leave the other valid slot available on restore. */
static inline int nx_lut_persist_selection(void) {
    if (nx_lut_selection_persisted()) return 1;
    const char *root=nx_lut_data_root();if (!root) return 0;
    struct nx_lut_choice record;memset(&record,0,sizeof record);
    char current_path[256];unsigned int gen=0,strength=100;
    int selected=access(NX_LUT_SELECTION,F_OK)==0;
    if (selected && !nx_lut_read_selection_with_strength(NX_LUT_SELECTION,&gen,current_path,&strength)) return 0;
    if (selected) {
        record.off=0;record.generation=gen;record.strength=strength;
        int n=snprintf(record.table,sizeof record.table,"%s",current_path);
        if (n<0||n>=(int)sizeof record.table) return 0;
    } else record.off=1;   /* no RAM selection: a deliberate Off record */
    int result=nx_lut_choice_write_root(root,&record);
    if (result<0) fputs("PERSIST-WARNING choice visible but durability unconfirmed\n",stderr);
    return result==1;
}
/* A control event only. The frame hook never launches a process or reads SD. */
/* Reader for the user's saved preview preference (single writer: the
 * serialized preview wrapper's save-preview, which bypasses the engine lock).
 * Missing file means the user never set it: treated as off. */
static inline int nx_lut_preview_pref_value(void) {
    const char *root=nx_lut_data_root();char path[PATH_MAX];
    if(!root||snprintf(path,sizeof path,"%s/.state/lut-preview",root)>=(int)sizeof path)return 0;
    int fd=open(path,O_RDONLY|O_NOFOLLOW|O_CLOEXEC);if(fd<0)return 0;
    struct stat st;char value[3];size_t got=0;
    if(fstat(fd,&st)||!S_ISREG(st.st_mode)){close(fd);return 0;}
    while(got<sizeof value) {
        ssize_t n=read(fd,value+got,sizeof value-got);
        if(n<0&&errno==EINTR)continue;
        if(n<=0)break;
        got+=(size_t)n;
    }
    close(fd);
    return got==2&&value[0]=='1'&&value[1]=='\n';
}
/* Defined after nx_lut_lock; forward-declared so the playback deferral can
 * hand the sync to the detached worker from inside the sync entry point. */
static inline int nx_lut_lock(int nonblocking,int exclusive);
static inline int nx_lut_deferred_sync_start(unsigned staged,const char *runtime,
    const char *state_dir,const char *script,const char *source_root,const char *source_id);
/* The S1 sync and S2 sync-ram entries are safe to exec directly only from the
 * verified /tmp RAM runtime with the private copy verifier present. For
 * sync-ram the launcher validates both production Session markers and
 * selects the matching assets. Keep diagnostic-only layouts on the wrapper. */
static inline __attribute__((unused)) void nx_lut_sync_exec_op(
    const char *runtime,const char *script,const char *source,const char *source_id,
    const char *state,const char *operation) {
    char launcher[PATH_MAX],verify[PATH_MAX],default_state[PATH_MAX];
    char diag_marker[PATH_MAX],session_marker[PATH_MAX];
    struct stat info;
    int is_ram=!strcmp(operation,"sync-ram");
    if ((is_ram||!strcmp(operation,"sync")) &&
        runtime && source && source_id && !strncmp(runtime,"/tmp/",5) &&
        snprintf(launcher,sizeof launcher,"%s/bin/smartfilter_probe_launcher.arm",runtime)<(int)sizeof launcher &&
        snprintf(verify,sizeof verify,"%s/bin/ram_asset_verify.arm",runtime)<(int)sizeof verify &&
        !lstat(launcher,&info) && S_ISREG(info.st_mode) && info.st_uid==geteuid() &&
        !access(launcher,X_OK) &&
        !lstat(verify,&info) && S_ISREG(info.st_mode) && info.st_uid==geteuid() &&
        !access(verify,X_OK) &&
        (!is_ram ||
         (snprintf(diag_marker,sizeof diag_marker,"%s/IPCS_OPEN_DIAGNOSTIC",runtime)<(int)sizeof diag_marker &&
          snprintf(session_marker,sizeof session_marker,"%s/IPCS_SESSION_PREVIEW",runtime)<(int)sizeof session_marker &&
          ((!lstat(diag_marker,&info) && S_ISREG(info.st_mode) &&
            !lstat(session_marker,&info) && S_ISREG(info.st_mode)) ||
           (lstat(diag_marker,&info)<0 && errno==ENOENT &&
            lstat(session_marker,&info)<0 && errno==ENOENT))))) {
        if (!state||!*state) {
            if (snprintf(default_state,sizeof default_state,"/tmp/nx300m-mfw/state")>=(int)sizeof default_state)
                _exit(126);
            state=default_state;
        }
        const char *fixture=getenv("NX_SF_PROBE_FIXTURE");
        if (!fixture||!*fixture) fixture="0";
        if (is_ram) {
            unsetenv("LD_PRELOAD"); unsetenv("LD_AUDIT"); unsetenv("LD_LIBRARY_PATH");
            unsetenv("ENV"); unsetenv("BASH_ENV");
            execl(launcher,launcher,"--sync-ram",runtime,"/tmp/nx300m-sf-job.syncram",
                  source,source_id,state,"/tmp/nx300m-smartfilter-preview.uncertain",
                  fixture,(char *)0);
        } else {
            execl(launcher,launcher,"--sync",runtime,"/tmp/nx300m-sf-job.sync",
                  source,source_id,state,"/tmp/nx300m-smartfilter-preview.uncertain",
                  fixture,(char *)0);
        }
    }
    char *const args[]={"sh",(char *)script,(char *)operation,NULL};
    extern char **environ;
    execve("/bin/sh",args,environ);
    _exit(127);
}
static inline __attribute__((unused)) void nx_lut_sync_exec(
    const char *runtime,const char *script,const char *source,const char *source_id,
    const char *state) {
    nx_lut_sync_exec_op(runtime,script,source,source_id,state,"sync");
}
static inline int nx_lut_sync_preview_ex(int allow_defer) {
    const char *skip=getenv("NX300M_LUT_SKIP_PREVIEW_SYNC");
    if (skip && !strcmp(skip,"1")) return 0;
    /* The HUD tuner passes the selected texture in the per-request env. Pair
     * it with this apply's staged generation in the pending record; a later
     * deferred worker reading the latest selection must not inherit an older
     * engine's environment value. */
    int texture_fx=-1;
    const char *texture_env=getenv("NX300M_TEXTURE_PREVIEW");
    if(texture_env){
        const char *p=texture_env;unsigned v=0;int ok=*p!=0;
        for(;*p;p++){
            if(*p<'0'||*p>'9'||v>429496729U){ok=0;break;}
            v=v*10u+(unsigned)(*p-'0');
        }
        if(ok&&nx_tex_valid(v))texture_fx=(int)v;
    }
    char backend[32]="";int have_backend=0;
    FILE *flag=fopen("/var/run/nx300m-preview-backend","r");
    if (flag) { have_backend=fgets(backend,sizeof backend,flag)!=NULL;fclose(flag); }
    have_backend = have_backend && !strcmp(backend,"smartfilter\n");
    /* Three-way lifecycle: the applied LUT, the user's saved preview
     * preference and the actual backend marker are separate facts. With the
     * preview running, sync the new table. With it stopped and the user's
     * preference on, restore the preview per that preference instead of
     * leaving it suspended after every LUT change. Preference off (or unset)
     * never starts hardware. */
    int preference=nx_lut_preview_pref_value();
    if (!have_backend && preference!=1) return 0;
    const char *root=nx_lut_data_root(),*runtime=nx_mod_root();
    const char *base=getenv("NX300M_MFW_RAM_BASE"),*control_state=getenv("NX_STATE_DIR");
    char runtime_path[PATH_MAX],state_path[PATH_MAX],source_id[64];
    char script[PATH_MAX],canonical[PATH_MAX];struct stat state,source;struct statfs fs;
    /* The LUT panel uses MOD_ROOT for SD assets and STATE_DIR for its own UI.
     * Recover the service paths from the RAM base exported by ram-stage.sh. */
    if (base && *base) {
        if (!nx_mod_root_valid(base) ||
                snprintf(runtime_path,sizeof runtime_path,"%s/runtime",base)>=(int)sizeof runtime_path ||
                snprintf(state_path,sizeof state_path,"%s/state",base)>=(int)sizeof state_path) {
            fputs("PREVIEW-WARNING invalid RAM service base; still selection retained\n",stderr);return 6;
        }
        runtime=runtime_path;control_state=state_path;
    }
    if (!have_backend) {
        /* Preference on, backend stopped (LUT was off or suspended): hand the
         * restore to the same detached owner as power-on (lut-boot.sh). It
         * takes the boot lock so the UI shows 恢复中, re-applies the staged
         * selection idempotently and enables preview per the preference; on
         * failure it records 预览未恢复 and the preference stays untouched.
         * Detached with redirected fds: the engine must not wait a 30s+
         * control chain, and its stdout pipe must close for the menu. */
        char boot_script[PATH_MAX];struct stat boot_state;
        if (snprintf(boot_script,sizeof boot_script,"%s/lut-boot.sh",runtime)>=(int)sizeof boot_script ||
                lstat(boot_script,&boot_state) || !S_ISREG(boot_state.st_mode) ||
                boot_state.st_uid!=geteuid() || access(boot_script,R_OK)) {
            fputs("PREVIEW-WARNING verified boot restore worker unavailable; preference retained\n",stderr);return 6;
        }
        pid_t worker=fork();
        if (worker<0) {
            fputs("PREVIEW-WARNING cannot start the boot restore worker; preference retained\n",stderr);return 6;
        }
        if (!worker) {
            /* Double-fork: a long-lived host (the remote backend) must not
             * accumulate a zombie for the boot worker's whole runtime. */
            pid_t grand=fork();
            if (grand<0) _exit(126);
            if (!grand) {
                setsid();
                if (control_state && *control_state &&
                        (setenv("NX_STATE_DIR",control_state,1) ||
                         setenv("NX_SERVICE_STATE_DIR",control_state,1))) _exit(126);
                int devnull=open("/dev/null",O_RDWR);
                if (devnull>=0) { dup2(devnull,0);dup2(devnull,1);dup2(devnull,2);if(devnull>2)close(devnull); }
                char *const args[]={"sh",(char*)boot_script,NULL};
                extern char **environ;
                execve("/bin/sh",args,environ);_exit(127);
            }
            _exit(0);   /* intermediate exits; init reparents the real worker */
        }
        { int wstatus=0; while (waitpid(worker,&wstatus,0)<0 && errno==EINTR) {} }
        fputs("PREVIEW-RESTORE scheduled per saved preference; boot worker owns completion\n",stderr);
        return 0;
    }
    if (!root || stat(root,&source) || !S_ISDIR(source.st_mode) || !runtime || !strcmp(root,runtime) ||
            !realpath(runtime,canonical) || strcmp(runtime,canonical) ||
            statfs(runtime,&fs) || (unsigned long)fs.f_type!=0x01021994UL ||
            snprintf(script,sizeof script,"%s/smartfilter-preview.sh",runtime)>=(int)sizeof script ||
            lstat(script,&state) || !S_ISREG(state.st_mode) || state.st_uid!=geteuid() || access(script,R_OK)) {
        fputs("PREVIEW-WARNING verified RAM SmartFilter sync unavailable; still selection retained\n",stderr);return 6;
    }
    snprintf(source_id,sizeof source_id,"%llu:%llu",(unsigned long long)source.st_dev,(unsigned long long)source.st_ino);
    /* Playback apply (2026-11-18 card log): the admission wait inside the
     * chain cannot succeed without a live view and occupied the panel for
     * the whole 12 s while the selection was already saved. Separate the two
     * facts: return the saved outcome now, hand the preview table sync to a
     * bounded detached worker, and let it sync the LATEST saved request once
     * the stock viewfinder is back. Deferred only when a selection exists
     * (a sync without one is the stock path, which disable owns). */
    unsigned defer_generation=0;
    if (allow_defer) {
        unsigned read_generation=0,strength=0;char path[256];
        int have_selection=nx_lut_read_selection_with_strength(NX_LUT_SELECTION,&read_generation,path,&strength);
        if (have_selection && !nx_lut_liveview_ready(nx_lut_camera_pid_scan())) {
            defer_generation=read_generation;
            unsigned synced_generation=0;char pending_state[24];
            unsigned pending_staged=0;
            /* allow_defer==2 marks a setting change (such as lut-fps) for an
             * unchanged selection generation: never skip on prior synced_generation. */
            int already_synced=allow_defer==1 &&
                nx_lut_preview_pending_read(&pending_staged,pending_state,sizeof pending_state,&synced_generation) &&
                synced_generation>=defer_generation;
            nx_lut_preview_pending_write_fx(defer_generation,already_synced?"synced":"pending",already_synced?synced_generation:0,texture_fx);
            if (!already_synced) {
                char detail[96];
                snprintf(detail,sizeof detail,"generation=%u state=pending",defer_generation);
                nx_lut_journal("preview-pending",detail);
                nx_lut_card_log("LUT_PREVIEW_PENDING",detail);
                if (!nx_lut_deferred_sync_start(defer_generation,runtime,control_state,script,root,source_id)) {
                    fprintf(stderr,"LUT_PREVIEW_DEFERRED reason=no-liveview generation=%u\n",defer_generation);
                    return 0;
                }
                fputs("PREVIEW-WARNING cannot start the deferred sync worker; syncing inline\n",stderr);
            } else {
                fprintf(stderr,"LUT_PREVIEW_DEFERRED reason=already-synced generation=%u\n",defer_generation);
                return 0;
            }
        } else if (have_selection) defer_generation=read_generation;
    }
    const char *operation="sync";
    pid_t child=fork();
    if (!child) {
        /* Engine-owned sync: the chain passes an armed-but-unapplied mailbox
         * through as rc 76 (2026-11-19 acceptance A2) so this engine records
         * the honest pending fact instead of the wrapper's panel-facing
         * exit 0 being misread as a synced preview. */
        if (setenv("NX300M_MOD_ROOT",runtime,1) || setenv("NX_MOD_ROOT",runtime,1) ||
                setenv("NX300M_MOD_SOURCE_ROOT",root,1) || setenv("NX300M_MOD_SOURCE_ID",source_id,1) ||
                setenv("NX300M_SF_ENGINE_SYNC","1",1) ||
                (control_state && setenv("NX_STATE_DIR",control_state,1))) _exit(126);
        /* Close everything above stdio: in the remote backend this child
         * would otherwise hold the HTTP listener and every connection fd for
         * the whole sync chain lifetime. */
        DIR *fds=opendir("/proc/self/fd");
        if (fds) {
            int own=dirfd(fds);struct dirent *entry;
            while ((entry=readdir(fds))) {
                char *end;long fd=strtol(entry->d_name,&end,10);
                if (*entry->d_name && !*end && fd>2 && fd!=own) close((int)fd);
            }
            closedir(fds);
        }
        nx_lut_sync_exec(runtime,script,root,source_id,control_state);
    }
    int status=0;pid_t done=-1;
    if (child>0) {
        /* Bound the engine-side wait only. The inner chain owns its own
         * control budget: smartfilter-probe-launcher --run 30 publishes the
         * uncertainty guard without killing, the loader refuses to terminate
         * a live recovery tracer, and the preview scripts refuse re-entry
         * while the guard exists. Reaching the outer deadline therefore
         * abandons the chain to that owner instead of killing the shell:
         * killing here would orphan the recovery worker before the launcher
         * can publish its guard. Recovery state machine: idle -> requested
         * -> running -> draining/recovering -> confirmed/failed/uncertain;
         * "uncertain" is never reported as failed or recovered. */
        unsigned long long budget=15000;
        { const char *override=getenv("NX_LUT_SYNC_BUDGET_MS");
          if(override&&*override){long v=atol(override);if(v>=100)budget=(unsigned long long)v;} }
        unsigned long long deadline=nx_lut_control_ms()+budget;
        unsigned attempts=0;
        while(done<0) {
            done=waitpid(child,&status,WNOHANG);
            if(done==child)break;
            if(done<0&&errno!=EINTR)break;
            if(done==0) {
                done=-1;
                if(nx_lut_control_ms()>=deadline)break;
                nx_lut_backoff(attempts++);
            }
        }
        if(done!=child) {
            fputs("PREVIEW-UNCERTAIN outer deadline reached; SmartFilter chain left running for its recovery owner\n",stderr);
            if(!access("/tmp/nx300m-smartfilter-preview.uncertain",F_OK))
                fputs("PREVIEW-UNCERTAIN uncertainty guard already published by the launcher\n",stderr);
            if (allow_defer && defer_generation) nx_lut_preview_pending_write_fx(defer_generation,"uncertain",0,texture_fx);
            return 6;
        }
    }
    if (child>0 && done==child && WIFEXITED(status) && WEXITSTATUS(status)==76 && defer_generation) {
        /* The chain armed the resident mailbox (hot-apply honest pending):
         * the request applies at the next safe frame boundary without this
         * engine. Record pending — never a synced preview — and report the
         * saved outcome; the wrapper's BUSY_PENDING marker on the inherited
         * output drives the panel message. */
        unsigned prev_staged=0,prev_synced=0;char prev_state[24];
        unsigned keep=nx_lut_preview_pending_read(&prev_staged,prev_state,sizeof prev_state,&prev_synced)?prev_synced:0;
        nx_lut_preview_pending_write_fx(defer_generation,"pending",keep,texture_fx);
        fprintf(stderr,"LUT_PREVIEW_BUSY_PENDING reason=mailbox-armed generation=%u\n",defer_generation);
        return 0;
    }
    if (child<0 || done!=child || !WIFEXITED(status) || WEXITSTATUS(status)) {
        if(!access("/tmp/nx300m-smartfilter-preview.uncertain",F_OK))
            fputs("PREVIEW-UNCERTAIN script failed and the launcher uncertainty guard is present; do not re-arm before it is resolved\n",stderr);
        fprintf(stderr,"PREVIEW-WARNING SmartFilter preview %s failed; still selection retained\n",operation);
        if (allow_defer && defer_generation) nx_lut_preview_pending_write_fx(defer_generation,"failed",0,texture_fx);
        return 6;
    }
    if (allow_defer && defer_generation) nx_lut_preview_pending_write_fx(defer_generation,"synced",defer_generation,texture_fx);
    return 0;
}
static inline int nx_lut_sync_preview(void) {
    return nx_lut_sync_preview_ex(0);
}
static inline void nx_lut_fill_ram_stage_entry(const char *path,struct nx_lut_ram_stage_entry *entry) {
    memset(entry,0,sizeof *entry);
    if (!path || strlen(path)>=sizeof entry->path) return;
    int fd=open(path,O_RDONLY|O_NOFOLLOW|O_CLOEXEC);
    if (fd<0) return;
    nx_table_stat_t st1,st2;
    if (nx_table_fstat(fd,&st1) || !S_ISREG(st1.st_mode) ||
        (long long)st1.st_size!=(long long)(NX_LUT_TABLE_WORDS*sizeof(uint16_t))) {
        close(fd); return;
    }
    size_t want=NX_LUT_TABLE_WORDS*sizeof(uint16_t), got=0;
    while (got<want) {
        ssize_t n=read(fd,(char *)entry->words+got,want-got);
        if (n<0 && errno==EINTR) continue;
        if (n<=0) { close(fd); memset(entry,0,sizeof *entry); return; }
        got+=(size_t)n;
    }
    char extra=0; ssize_t tail=0;
    do { tail=read(fd,&extra,1); } while (tail<0 && errno==EINTR);
    int valid_meta=(tail==0 && !nx_table_fstat(fd,&st2) && nx_table_meta_equal(&st1,&st2));
    close(fd);
    if (!valid_meta) { memset(entry,0,sizeof *entry); return; }
    for (unsigned i=0;i<NX_LUT_TABLE_WORDS;i++) {
        if (entry->words[i]>1023 || (i%730==729 && entry->words[i])) {
            memset(entry,0,sizeof *entry); return;
        }
    }
    entry->present=1;
    entry->mode=(unsigned)st1.st_mode;
    entry->mtime=(unsigned)st1.st_mtim.tv_sec;
    entry->mtime_ns=(unsigned)st1.st_mtim.tv_nsec;
    entry->ctime=(unsigned)st1.st_ctim.tv_sec;
    entry->ctime_ns=(unsigned)st1.st_ctim.tv_nsec;
    entry->device=(unsigned long long)st1.st_dev;
    entry->inode=(unsigned long long)st1.st_ino;
    entry->size=(unsigned long long)st1.st_size;
    snprintf(entry->path,sizeof entry->path,"%s",path);
    entry->checksum=0; entry->pad=0; entry->pad_tail=0;
    unsigned h=2166136261U;
    const unsigned char *p=(const unsigned char *)entry;
    for (size_t k=0;k<sizeof *entry;k++) { h^=p[k]; h*=16777619U; }
    entry->checksum=h;
}
static inline void nx_lut_ram_stage_cache(const char *path) {
    struct nx_lut_ram_stage stage;
    memset(&stage,0,sizeof stage);
    stage.magic=NX_LUT_RAM_STAGE_MAGIC;
    stage.abi=NX_LUT_RAM_STAGE_ABI;
    nx_lut_fill_ram_stage_entry(path,&stage.entries[0]);
    if (!stage.entries[0].present) {
        unlink(NX_LUT_RAM_STAGE_PATH);
        return;
    }
    size_t n=path?strlen(path):0;
    if (n>12 && n<sizeof stage.entries[1].path-8 && !strcmp(path+n-12,"/table.d4lut")) {
        char stock[272];
        memcpy(stock,path,n-12);
        memcpy(stock+n-12,"/table-stock3d.d4lut",21);
        nx_lut_fill_ram_stage_entry(stock,&stage.entries[1]);
    }
    int fd=open(NX_LUT_RAM_STAGE_PATH ".tmp",O_WRONLY|O_CREAT|O_TRUNC|O_NOFOLLOW|O_CLOEXEC,0600);
    /* Selection is already committed. Invalidate a previous event token
     * even if tmpfs cannot accept a replacement table. */
    if (fd<0) { unlink(NX_LUT_RAM_STAGE_PATH); return; }
    size_t used=0; int ok=1;
    while (used<sizeof stage) {
        ssize_t w=write(fd,(const char *)&stage+used,sizeof stage-used);
        if (w<0 && errno==EINTR) continue;
        if (w<=0) { ok=0; break; }
        used+=(size_t)w;
    }
    if (close(fd)) ok=0;
    if (!ok || rename(NX_LUT_RAM_STAGE_PATH ".tmp",NX_LUT_RAM_STAGE_PATH)) {
        unlink(NX_LUT_RAM_STAGE_PATH ".tmp");
        unlink(NX_LUT_RAM_STAGE_PATH);
    }
}
static inline int nx_lut_stage_with_strength(const char *path,unsigned int strength,unsigned int *staged_generation) {
    unsigned long long started=nx_lut_control_ms();
    if (!nx_lut_selection_path(path) || strength>100) return 2;
    char old[256];unsigned int generation=0;
    nx_lut_read_selection(NX_LUT_SELECTION,&generation,old);
    FILE *in=fopen(NX_LUT_COUNTER,"r");
    if (in) { unsigned int saved=0;if (fscanf(in,"%u",&saved)==1 && saved>generation) generation=saved;fclose(in); }
    if (++generation==0) generation=1;
    FILE *out=fopen(NX_LUT_COUNTER ".tmp","w");if (!out) return 4;
    int written=fprintf(out,"%u\n",generation)>=0;
    if (fclose(out)) written=0;
    if (!written || rename(NX_LUT_COUNTER ".tmp",NX_LUT_COUNTER)) return 4;
    out=fopen(NX_LUT_SELECTION ".tmp","w");if (!out) return 4;
    written=fprintf(out,"%u %s %u\n",generation,path,strength)>=0;
    if (fclose(out)) written=0;
    if (!written || rename(NX_LUT_SELECTION ".tmp",NX_LUT_SELECTION)) return 4;
    if (!nx_lut_mark_session()) { unlink(NX_LUT_RAM_STAGE_PATH); return 4; }
    if (strength>0) nx_lut_ram_stage_cache(path);
    else unlink(NX_LUT_RAM_STAGE_PATH);
    fprintf(stderr,"LUT_CONTROL phase=ram-selection elapsed_ms=%llu\n",nx_lut_control_ms()-started);
    started=nx_lut_control_ms();
    if (!nx_lut_persist_selection()) fputs("PERSIST-WARNING selection staged but not saved to card\n",stderr);
    fprintf(stderr,"LUT_CONTROL phase=card-persist elapsed_ms=%llu\n",nx_lut_control_ms()-started);
    if (staged_generation) *staged_generation=generation;
    started=nx_lut_control_ms();
    /* Stage owns the deferral: a playback apply must return promptly so the
     * panel can hand focus back to the stock UI. Disable (nx_lut_stock)
     * keeps its synchronous pause semantics. */
    int result=nx_lut_sync_preview_ex(1);
    fprintf(stderr,"LUT_CONTROL phase=preview-sync rc=%d elapsed_ms=%llu\n",result,nx_lut_control_ms()-started);
    return result;
}
static inline int nx_lut_stage(const char *path,unsigned int *staged_generation) {
    return nx_lut_stage_with_strength(path,100,staged_generation);
}
/* Legacy stock keeps the adapters resident; disable restores native slots. */
static inline int nx_lut_stock(void) {
    if (!nx_lut_mark_session()) return 4;
    if (unlink(NX_LUT_SELECTION) && errno!=ENOENT) return 4;
    if (unlink(NX_LUT_RAM_STAGE_PATH) && errno!=ENOENT) return 4;
    if (!nx_lut_persist_selection()) fputs("PERSIST-WARNING stock selected but not saved to card\n",stderr);
    return nx_lut_sync_preview();
}
static inline int nx_lut_restore_selection(void) {
    if (!access(NX_LUT_SELECTION,F_OK)) return 0;
    if (errno!=ENOENT) return 4;
    char session[PATH_MAX]="";
    FILE *in=fopen(NX_LUT_SESSION,"r");
    if (in) {
        int read=fgets(session,sizeof session,in)!=NULL;fclose(in);
        session[strcspn(session,"\r\n")]=0;
        if (read && !strcmp(session,nx_lut_data_root())) return 0;
    }
    /* One unified reader for slots, legacy lut-choice and old lut-selection.
     * `recorded` separates a fresh card (nothing to restore) from records
     * that exist but are all invalid: damage is reported, never applied. */
    const char *root=nx_lut_data_root();if (!root) return 4;
    struct nx_lut_choice choice;int recorded=0;
    if (!nx_lut_choice_read_root_full(root,&choice,&recorded)) return recorded?5:0;
    if (choice.off) return nx_lut_mark_session()?0:4;
    char id[64];struct nx_lut_tune tune;
    if(!nx_lut_selection_id(choice.table,id,&tune))return 5;
    struct nx_lut_look looks[NX_LUT_MAX_LOOKS];int count=0;
    int result=nx_lut_catalog_index(looks,&count);if (result) return result;
    for (int i=0;i<count;i++) {
        char actual[256];int composed;
        if (!strcmp(id,looks[i].id) && nx_lut_validate_look(id,actual,&composed)) {
            int result=nx_tune_cache(id,&tune,choice.strength,actual);if(result)return result;
            return nx_lut_stage_with_strength(actual,choice.strength,NULL);
        }
    }
    return 5;
}
static inline int nx_lut_lock(int nonblocking,int exclusive) {
    /* CLOEXEC: control children must not inherit the engine lock across
     * exec. service_control's child closes inherited fds itself; the sync
     * child execs directly, so without CLOEXEC an abandoned chain would
     * keep the flock after this engine exits. Ownership stays with the
     * engine process only. */
    int fd=open("/var/run/nx300m-lut-engine.lock",O_RDONLY|O_CREAT|O_CLOEXEC,0600);if (fd<0) return -1;
    int flags=(exclusive?LOCK_EX:LOCK_SH)|(nonblocking?LOCK_NB:0);
    if (!flock(fd,flags)) return fd;
    int error=errno;
    if (nonblocking||(error!=EWOULDBLOCK&&error!=EINTR)) { close(fd);errno=error;return -1; }
    /* The panel blocks here while another engine owns the control lock. A
     * plain blocking flock has no bound: an orphaned control chain left
     * behind by an abandoned apply (see service_control's "abandon, do not
     * signal" path) keeps the lock until it finishes, and the panel then
     * hangs with no log line at all. Wait a bounded time, printing one line
     * so the next occurrence is diagnosable, then fail instead of hanging. */
    unsigned elapsed=0;
    int announced=0;
    while (elapsed<15000) {
        struct timespec pause={0,50000000};
        nanosleep(&pause,0);
        elapsed+=50;
        if (!flock(fd,flags)) return fd;
        error=errno;
        if (error!=EWOULDBLOCK&&error!=EINTR) { close(fd);errno=error;return -1; }
        if (!announced&&elapsed>=1000) {
            announced=1;
            fputs("LUT_LOCK waiting owner=another-engine elapsed_ms=1000\n",stderr);
        }
    }
    fputs("LUT_LOCK timeout elapsed_ms=15000; control lock still held by another engine\n",stderr);
    close(fd);errno=ETIMEDOUT;return -1;
}
/* Detached body of the playback-deferred preview sync. Runs after the engine
 * and the panel have exited, so every outcome goes to the journal, the
 * pending record and the card log instead of a pipe nobody reads.
 * Wait is bounded; the sync chain is never killed — a deadline leaves it to
 * its recovery owner and records uncertainty. */
static inline void nx_lut_deferred_sync_worker(unsigned staged,const char *runtime,
        const char *state_dir,const char *script,const char *source_root,const char *source_id) {
    /* Forked, never exec'd: CLOEXEC does not cover fork, so every fd the
     * engine owned must go. That drops the inherited engine lock copy, the
     * panel's stderr pipe and the X connection before any wait begins. */
    DIR *fds=opendir("/proc/self/fd");
    if (fds) {
        int own=dirfd(fds);struct dirent *entry;
        while ((entry=readdir(fds))) {
            char *end;long fd=strtol(entry->d_name,&end,10);
            if (*entry->d_name && !*end && fd>2 && fd!=own) close((int)fd);
        }
        closedir(fds);
    }
    int devnull=open("/dev/null",O_RDWR);
    if (devnull>=0) { dup2(devnull,0);dup2(devnull,1);dup2(devnull,2);if (devnull>2) close(devnull); }
    /* One waiter at a time: a newer apply relies on THIS worker re-reading
     * the latest request when it wakes, so a second waiter would only
     * duplicate the sync and race the pending record. A newer control whose
     * worker cannot take this lock proceeds without a second waiter. */
    int singleton=open("/var/run/nx300m-lut-deferred-sync.lock",O_RDONLY|O_CREAT|O_CLOEXEC,0600);
    if (singleton<0) _exit(6);
    if (flock(singleton,LOCK_EX|LOCK_NB)) { close(singleton); _exit(0); }
    unsigned long long budget=120000;
    { const char *override=getenv("NX_LUT_DEFERRED_SYNC_WAIT_MS");
      if (override && *override) { long v=atol(override);if (v>=100) budget=(unsigned long long)v; } }
    /* Bounded post-expiry tail (2026-11-19 late-liveview acceptance): a
     * playback longer than the main budget still leaves the selection saved,
     * and the viewfinder's return must sync the latest saved request without
     * any new user action. The tail keeps the same cancellation checks and
     * the cached camera identity at a slow tick — no unbounded worker and no
     * continuous /proc enumeration; the tail itself is hard-capped. */
    unsigned long long tail=300000;
    { const char *override=getenv("NX_LUT_DEFERRED_SYNC_TAIL_MS");
      if (override && *override) { long v=atol(override);if (v>=1000) tail=(unsigned long long)v; } }
    char note[160];
    unsigned long long waited=0,tail_waited=0;
    int expired=0,cam_pid=0;
    for (;;) {
        /* Cancellation first: the user may have closed preview or selected
         * stock while this worker waited. */
        char backend[32]="";
        FILE *flag=fopen("/var/run/nx300m-preview-backend","r");
        if (flag) { (void)fgets(backend,sizeof backend,flag);fclose(flag); }
        if (strcmp(backend,"smartfilter\n")) {
            nx_lut_preview_pending_write(staged,"cancelled",0);
            nx_lut_journal("preview-cancelled","backend no longer smartfilter");
            snprintf(note,sizeof note,"generation=%u reason=backend-stopped",staged);
            nx_lut_card_log("LUT_PREVIEW_CANCELLED",note);
            _exit(0);
        }
        if (access(NX_LUT_SELECTION,F_OK)) {
            nx_lut_preview_pending_write(staged,"cancelled",0);
            nx_lut_journal("preview-cancelled","selection removed");
            snprintf(note,sizeof note,"generation=%u reason=selection-removed",staged);
            nx_lut_card_log("LUT_PREVIEW_CANCELLED",note);
            _exit(0);
        }
        /* The camera process is a singleton; cache the scan and re-scan only
         * when the cached identity is gone. */
        if (cam_pid && kill(cam_pid,0)) cam_pid=0;
        if (!cam_pid) cam_pid=nx_lut_camera_pid_scan();
        if (cam_pid && nx_lut_liveview_ready(cam_pid)) break;
        { const char *fixture=getenv("NX_SF_PROBE_FIXTURE");
          if (!cam_pid && fixture && !strcmp(fixture,"1")) break; }
        if (waited>=budget) {
            if (!expired) {
                unsigned pending_staged=0;char pending_state[24];unsigned pending_synced=0;
                /* A newer control re-armed the pending record while this
                 * waiter was waiting: its state stands, never expired. */
                if (!nx_lut_preview_pending_read(&pending_staged,pending_state,sizeof pending_state,&pending_synced) ||
                    pending_staged<=staged) {
                    expired=1;
                    nx_lut_preview_pending_write(staged,"expired",0);
                    nx_lut_journal("preview-expired","liveview never returned; selection stays saved");
                    snprintf(note,sizeof note,"generation=%u waited_ms=%llu",staged,waited);
                    nx_lut_card_log("LUT_PREVIEW_EXPIRED",note);
                }
            }
            if (tail_waited>=tail) {
                nx_lut_journal("preview-tail-expired","tail budget exhausted; selection stays saved");
                snprintf(note,sizeof note,"generation=%u waited_ms=%llu tail_ms=%llu",staged,waited,tail);
                nx_lut_card_log("LUT_PREVIEW_EXPIRED",note);
                _exit(0);
            }
            usleep(200000);waited+=200;tail_waited+=200;
            continue;
        }
        usleep(50000);waited+=50;
    }
    /* Serialize against any newer control, then re-read the LATEST saved
     * request so rapid re-selection during playback converges on one sync of
     * the newest generation. */
    int lock=nx_lut_lock(0,1);
    if (lock<0) {
        nx_lut_preview_pending_write(staged,"uncertain",0);
        nx_lut_journal("preview-uncertain","engine lock unavailable for the deferred sync");
        snprintf(note,sizeof note,"generation=%u reason=engine-lock",staged);
        nx_lut_card_log("LUT_PREVIEW_UNCERTAIN",note);
        _exit(6);
    }
    char backend[32]="";
    FILE *flag=fopen("/var/run/nx300m-preview-backend","r");
    if (flag) { (void)fgets(backend,sizeof backend,flag);fclose(flag); }
    unsigned generation=0,strength=0;char path[256];
    if (strcmp(backend,"smartfilter\n") ||
        !nx_lut_read_selection_with_strength(NX_LUT_SELECTION,&generation,path,&strength)) {
        nx_lut_preview_pending_write(staged,"cancelled",0);
        nx_lut_journal("preview-cancelled","state changed while waiting");
        snprintf(note,sizeof note,"generation=%u reason=state-changed",staged);
        nx_lut_card_log("LUT_PREVIEW_CANCELLED",note);
        close(lock);_exit(0);
    }
    unsigned synced_generation=0;char pending_state[24];unsigned pending_staged=0;
    int pending_fx=-1;
    if (nx_lut_preview_pending_read_fx(&pending_staged,pending_state,sizeof pending_state,&synced_generation,&pending_fx) &&
        synced_generation>=generation) {
        nx_lut_preview_pending_write_fx(pending_staged>staged?pending_staged:staged,"synced",synced_generation,pending_fx);
        nx_lut_journal("preview-sync-skipped","a newer control already synced the current request");
        close(lock);_exit(0);
    }
    /* Pair the latest selection generation with the texture recorded for that
     * same generation. Never inherit the spawning engine's older env value. */
    int sync_fx=(pending_staged==generation)?pending_fx:-1;
    /* From here on the pending record tracks the LATEST saved generation the
     * sync actually targets, not this worker's armed value: rapid re-selection
     * during playback must leave "synced 5", never a stale "3". */
    nx_lut_preview_pending_write_fx(generation,"syncing",synced_generation,sync_fx);
    unsigned long long started=nx_lut_control_ms();
    pid_t child=fork();
    if (!child) {
        /* Engine-owned sync: the chain passes an armed-but-unapplied mailbox
         * through as rc 76 (2026-11-19 acceptance A3) so this worker records
         * the honest pending fact instead of a synced preview that never
         * happened. */
        unsetenv("NX300M_TEXTURE_PREVIEW");
        if(sync_fx>=0){
            char texture[16];
            snprintf(texture,sizeof texture,"%d",sync_fx);
            if(setenv("NX300M_TEXTURE_PREVIEW",texture,1))_exit(126);
        }
        if (setenv("NX300M_MOD_ROOT",runtime,1) || setenv("NX_MOD_ROOT",runtime,1) ||
                setenv("NX300M_MOD_SOURCE_ROOT",source_root,1) || setenv("NX300M_MOD_SOURCE_ID",source_id,1) ||
                setenv("NX300M_SF_ENGINE_SYNC","1",1) ||
                (state_dir && setenv("NX_STATE_DIR",state_dir,1))) _exit(126);
        int logfd=open(NX_LUT_PREVIEW_PENDING_LOG,O_WRONLY|O_APPEND|O_CREAT|O_CLOEXEC,0600);
        if (logfd>=0) { dup2(logfd,1);dup2(logfd,2);if (logfd>2) close(logfd); }
        nx_lut_sync_exec(runtime,script,source_root,source_id,state_dir);
    }
    int status=0;pid_t done=-1;int uncertain=child<0;
    if (child>0) {
        /* Same abandonment contract as service_control: the outer deadline
         * never signals the chain. The launcher publishes its uncertainty
         * guard on its own budget and the scripts refuse re-entry while it
         * exists. */
        unsigned long long budget=20000;
        { const char *override=getenv("NX_LUT_CONTROL_BUDGET_MS");
          if (override && *override) { long v=atol(override);if (v>=100) budget=(unsigned long long)v; } }
        unsigned long long deadline=nx_lut_control_ms()+budget;
        unsigned attempts=0;
        while (done<0) {
            done=waitpid(child,&status,WNOHANG);
            if (done==child) break;
            if (done<0 && errno!=EINTR) break;
            if (done==0) { done=-1;if (nx_lut_control_ms()>=deadline) break;nx_lut_backoff(attempts++); }
        }
        if (done!=child) uncertain=1;
    }
    if (uncertain) {
        nx_lut_preview_pending_write_fx(generation,"uncertain",synced_generation,sync_fx);
        nx_lut_journal("preview-uncertain","deferred sync chain left running for its recovery owner");
        snprintf(note,sizeof note,"generation=%u reason=chain-deadline",staged);
        nx_lut_card_log("LUT_PREVIEW_UNCERTAIN",note);
        _exit(6);
    }
    int rc=WIFEXITED(status)?WEXITSTATUS(status):4;
    unsigned long long elapsed=nx_lut_control_ms()-started;
    if (rc==76) {
        /* Armed, not applied (hot-apply honest pending): the resident
         * consumes the request at the next safe frame boundary on its own.
         * Keep the pending record pending — never synced. */
        nx_lut_preview_pending_write_fx(generation,"pending",synced_generation,sync_fx);
        snprintf(note,sizeof note,"generation=%u armed elapsed_ms=%llu",generation,elapsed);
        nx_lut_journal("preview-armed",note);
        nx_lut_card_log("LUT_PREVIEW_ARMED",note);
        _exit(0);
    }
    if (rc) {
        nx_lut_preview_pending_write_fx(generation,"failed",synced_generation,sync_fx);
        snprintf(note,sizeof note,"generation=%u rc=%d elapsed_ms=%llu",generation,rc,elapsed);
        nx_lut_journal("preview-failed",note);
        nx_lut_card_log("LUT_PREVIEW_FAILED",note);
        _exit(6);
    }
    nx_lut_preview_pending_write_fx(generation,"synced",generation,sync_fx);
    snprintf(note,sizeof note,"generation=%u strength=%u elapsed_ms=%llu",generation,strength,elapsed);
    nx_lut_journal("preview-sync-complete",note);
    nx_lut_card_log("LUT_PREVIEW_SYNCED",note);
    _exit(0);
}
static inline int nx_lut_deferred_sync_start(unsigned staged,const char *runtime,
        const char *state_dir,const char *script,const char *source_root,const char *source_id) {
    /* Double-fork: a long-lived host must not hold a zombie for the worker's
     * whole wait (up to the budget plus the hard-capped tail). */
    pid_t worker=fork();
    if (worker<0) return -1;
    if (!worker) {
        pid_t grand=fork();
        if (grand<0) _exit(127);
        if (!grand) {
            setsid();
            nx_lut_deferred_sync_worker(staged,runtime,state_dir,script,source_root,source_id);
            _exit(0);
        }
        _exit(0);
    }
    int wstatus=0;
    while (waitpid(worker,&wstatus,0)<0 && errno==EINTR) {}
    return 0;
}
#endif
