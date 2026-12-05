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
#include "lut_tune.h"
#include "lut_choice_store.h"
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
static inline int nx_lut_preview_pending_write(unsigned staged,const char *state,unsigned synced) {
    if (!state || !*state) return 0;
    char tmp[128],body[96];
    if (snprintf(tmp,sizeof tmp,NX_LUT_PREVIEW_PENDING ".tmp.%ld",(long)getpid())>=(int)sizeof tmp) return 0;
    int len=snprintf(body,sizeof body,"%u %s %u\n",staged,state,synced);
    if (len<0||len>=(int)sizeof body) return 0;
    FILE *out=fopen(tmp,"w");if (!out) return 0;
    int ok=fwrite(body,1,(size_t)len,out)==(size_t)len;
    if (fclose(out)) ok=0;
    if (!ok||rename(tmp,NX_LUT_PREVIEW_PENDING)) { unlink(tmp);return 0; }
    return 1;
}
static inline int nx_lut_preview_pending_read(unsigned *staged,char *state,size_t cap,unsigned *synced) {
    FILE *in=fopen(NX_LUT_PREVIEW_PENDING,"r");if (!in) return 0;
    char body[128];
    int got=fgets(body,sizeof body,in)!=NULL;fclose(in);
    if (!got) return 0;
    body[strcspn(body,"\r\n")]=0;
    unsigned parsed_staged=0,parsed_synced=0;char parsed_state[24];
    int fields=sscanf(body,"%u %23s %u",&parsed_staged,parsed_state,&parsed_synced);
    if (fields<2) return 0;
    *staged=parsed_staged;
    snprintf(state,cap,"%s",parsed_state);
    if (synced) *synced=parsed_synced;
    return 1;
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
static inline int nx_lut_catalog_read(struct nx_lut_look *looks,int *count,int verify_tables) {
    char path[256];*count=0;
    unsigned hits_before=nx_table_verdict_memo.memo_hits;
    unsigned reads_before=nx_table_verdict_memo.data_reads;
    if (!nx_lut_file("looks.txt",path)) return 4;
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
    const char *root=nx_lut_data_root();char directory[PATH_MAX],file[PATH_MAX];struct stat st;
    if(!root||enabled>1)return 0;
    if(snprintf(directory,sizeof directory,"%s/.state",root)>=(int)sizeof directory||
       snprintf(file,sizeof file,"%s/lut-preview",directory)>=(int)sizeof file)return 0;
    if((mkdir(directory,0700)&&errno!=EEXIST)||lstat(directory,&st)||!S_ISDIR(st.st_mode))return 0;
    int fd=open(file,O_RDWR|O_CREAT|O_NOFOLLOW,0600);if(fd<0)return 0;
    char data[2]={(char)('0'+enabled),'\n'},old[3];
    ssize_t n=read(fd,old,sizeof old);if(n==2&&!memcmp(data,old,2)){close(fd);return 1;}
    int ok=!ftruncate(fd,0)&&lseek(fd,0,SEEK_SET)==0&&write(fd,data,2)==2&&!fsync(fd);
    if(close(fd))ok=0;
    fd=open(directory,O_RDONLY|O_DIRECTORY);if(fd<0)return 0;
    if(fsync(fd))ok=0;
    close(fd);return ok;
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
    FILE *in=fopen(path,"r");if(!in)return 0;
    int first=fgetc(in);fclose(in);
    return first=='1';
}
/* Defined after nx_lut_lock; forward-declared so the playback deferral can
 * hand the sync to the detached worker from inside the sync entry point. */
static inline int nx_lut_lock(int nonblocking,int exclusive);
static inline int nx_lut_deferred_sync_start(unsigned staged,const char *runtime,
    const char *state_dir,const char *script,const char *source_root,const char *source_id);
/* The S1 sync and S2 sync-ram entries are safe to exec directly only from the
 * verified /tmp RAM runtime with the private copy verifier present (and for
 * sync-ram, without diagnostic markers that route through shell). Every
 * preflight check remains inside the launcher; this removes the /bin/sh
 * parser from hot paths and falls back to sh whenever a condition differs. */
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
          lstat(diag_marker,&info)<0 && errno==ENOENT &&
          lstat(session_marker,&info)<0 && errno==ENOENT))) {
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
                if (setenv("NX_STATE_DIR",control_state,1) ||
                        setenv("NX_SERVICE_STATE_DIR",control_state,1)) _exit(126);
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
            nx_lut_preview_pending_write(defer_generation,already_synced?"synced":"pending",already_synced?synced_generation:0);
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
            if (allow_defer && defer_generation) nx_lut_preview_pending_write(defer_generation,"uncertain",0);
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
        nx_lut_preview_pending_write(defer_generation,"pending",keep);
        fprintf(stderr,"LUT_PREVIEW_BUSY_PENDING reason=mailbox-armed generation=%u\n",defer_generation);
        return 0;
    }
    if (child<0 || done!=child || !WIFEXITED(status) || WEXITSTATUS(status)) {
        if(!access("/tmp/nx300m-smartfilter-preview.uncertain",F_OK))
            fputs("PREVIEW-UNCERTAIN script failed and the launcher uncertainty guard is present; do not re-arm before it is resolved\n",stderr);
        fprintf(stderr,"PREVIEW-WARNING SmartFilter preview %s failed; still selection retained\n",operation);
        if (allow_defer && defer_generation) nx_lut_preview_pending_write(defer_generation,"failed",0);
        return 6;
    }
    if (allow_defer && defer_generation) nx_lut_preview_pending_write(defer_generation,"synced",defer_generation);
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
    if (fd<0) return;
    size_t used=0; int ok=1;
    while (used<sizeof stage) {
        ssize_t w=write(fd,(const char *)&stage+used,sizeof stage-used);
        if (w<0 && errno==EINTR) continue;
        if (w<=0) { ok=0; break; }
        used+=(size_t)w;
    }
    if (close(fd)) ok=0;
    if (!ok || rename(NX_LUT_RAM_STAGE_PATH ".tmp",NX_LUT_RAM_STAGE_PATH))
        unlink(NX_LUT_RAM_STAGE_PATH ".tmp");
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
    if (!nx_lut_mark_session()) return 4;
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
    unlink(NX_LUT_RAM_STAGE_PATH);
    if (unlink(NX_LUT_SELECTION) && errno!=ENOENT) return 4;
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
    if (nx_lut_preview_pending_read(&pending_staged,pending_state,sizeof pending_state,&synced_generation) &&
        synced_generation>=generation) {
        nx_lut_preview_pending_write(pending_staged>staged?pending_staged:staged,"synced",synced_generation);
        nx_lut_journal("preview-sync-skipped","a newer control already synced the current request");
        close(lock);_exit(0);
    }
    /* From here on the pending record tracks the LATEST saved generation the
     * sync actually targets, not this worker's armed value: rapid re-selection
     * during playback must leave "synced 5", never a stale "3". */
    nx_lut_preview_pending_write(generation,"syncing",synced_generation);
    unsigned long long started=nx_lut_control_ms();
    pid_t child=fork();
    if (!child) {
        /* Engine-owned sync: the chain passes an armed-but-unapplied mailbox
         * through as rc 76 (2026-11-19 acceptance A3) so this worker records
         * the honest pending fact instead of a synced preview that never
         * happened. */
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
        nx_lut_preview_pending_write(generation,"uncertain",synced_generation);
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
        nx_lut_preview_pending_write(generation,"pending",synced_generation);
        snprintf(note,sizeof note,"generation=%u armed elapsed_ms=%llu",generation,elapsed);
        nx_lut_journal("preview-armed",note);
        nx_lut_card_log("LUT_PREVIEW_ARMED",note);
        _exit(0);
    }
    if (rc) {
        nx_lut_preview_pending_write(generation,"failed",synced_generation);
        snprintf(note,sizeof note,"generation=%u rc=%d elapsed_ms=%llu",generation,rc,elapsed);
        nx_lut_journal("preview-failed",note);
        nx_lut_card_log("LUT_PREVIEW_FAILED",note);
        _exit(6);
    }
    nx_lut_preview_pending_write(generation,"synced",generation);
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
