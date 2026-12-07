/* Shared cross-loader admission file-hash proof cache.
 * Caches only verified immutable file SHA-256 digests keyed by:
 *   boot_id + canonical_path + stat64(dev/ino/mode/size/mtime/ctime) + expected_sha + schema.
 * target_pid/target_start and producer pid/build are stored strictly for audit.
 * Live process identity, open/lstat, mapping, code and GOT checks still run on
 * every admission; this cache skips only redundant full-file SHA-256 reads. */
#ifndef NX_SMARTFILTER_ADMISSION_CACHE_H
#define NX_SMARTFILTER_ADMISSION_CACHE_H
#include <sys/file.h>

#define NX_ADMISSION_CACHE_MAGIC 0x48434653U
#ifndef NX_ADMISSION_CACHE_SCHEMA
#define NX_ADMISSION_CACHE_SCHEMA 2U
#endif
#ifndef NX_ADMISSION_CACHE_SLOTS
#define NX_ADMISSION_CACHE_SLOTS 16U
#endif
#define NX_ADMISSION_CACHE_PATH_MAX 256U
#ifndef NX_ADMISSION_CACHE_BUILD
#define NX_ADMISSION_CACHE_BUILD NX_SFR_BUILD
#endif

struct nx_sfr_file_proof {
    struct stat64 file;
    char path[NX_ADMISSION_CACHE_PATH_MAX];
    char sha[65];
    unsigned target_pid;
    unsigned producer_pid;
    unsigned producer_build;
    unsigned reserved;
    unsigned long long target_start;
};
struct nx_sfr_file_cache {
    unsigned magic, schema, fixture, count;
    char boot[40];
    struct nx_sfr_file_proof proof[NX_ADMISSION_CACHE_SLOTS];
};

static struct nx_sfr_file_cache admission_cache;
static struct nx_sfr_file_proof admission_pending[NX_ADMISSION_CACHE_SLOTS];
static unsigned admission_pending_count;
static char admission_cache_path[256], admission_lock_path[256], admission_boot_id[40];
static int admission_cache_active, admission_cache_fixture;
static unsigned admission_target_pid, admission_cache_hits, admission_cache_misses;
static unsigned long long admission_target_start, admission_cache_skipped_bytes, admission_cache_hashed_bytes;

static const char *admission_cache_dir(void) {
#ifdef NX_ADMISSION_CACHE_TEST
    const char *override=getenv("NX_ADMISSION_CACHE_DIR");
    if(override && override[0]=='/') return override;
#endif
    return "/var/run";
}
static int admission_read_boot_id(char boot[40]) {
    memset(boot,0,40);
#ifdef NX_ADMISSION_CACHE_TEST
    const char *override=getenv("NX_ADMISSION_TEST_BOOT_ID");
    if(override) {
        size_t len=strlen(override);
        if(len!=37 || override[36]!='\n') return 0;
        memcpy(boot,override,38);
        return 1;
    }
#endif
    int fd=open("/proc/sys/kernel/random/boot_id",O_RDONLY|O_CLOEXEC);
    ssize_t length=fd>=0?read(fd,boot,39):-1;
    if(fd>=0) close(fd);
    return length==37 && boot[36]=='\n';
}
static int admission_path_valid(const char *path) {
    if(!path || path[0]!='/') return 0;
    size_t len=strlen(path);
    if(len<2 || len>=NX_ADMISSION_CACHE_PATH_MAX) return 0;
    if(strstr(path,"//")) return 0;
    const char *p=path;
    while(*p) {
        if(*p=='/') {
            ++p;
            if(*p=='.' && (p[1]==0 || p[1]=='/')) return 0;
            if(*p=='.' && p[1]=='.' && (p[2]==0 || p[2]=='/')) return 0;
        }
        while(*p && *p!='/') ++p;
    }
    return 1;
}
static int admission_sha_valid(const char *sha) {
    if(!sha) return 0;
    for(unsigned i=0;i<64;i++) {
        unsigned char c=(unsigned char)sha[i];
        if(!((c>='0'&&c<='9')||(c>='a'&&c<='f')||(c>='A'&&c<='F'))) return 0;
    }
    return sha[64]==0;
}
static int admission_same_file(const struct stat64 *a,const struct stat64 *b) {
    return a->st_dev==b->st_dev&&a->st_ino==b->st_ino&&a->st_mode==b->st_mode&&
        a->st_size==b->st_size&&a->st_mtim.tv_sec==b->st_mtim.tv_sec&&
        a->st_mtim.tv_nsec==b->st_mtim.tv_nsec&&a->st_ctim.tv_sec==b->st_ctim.tv_sec&&
        a->st_ctim.tv_nsec==b->st_ctim.tv_nsec;
}
/* A signal mid-read or mid-write must not be mistaken for a short cache file.
 * Both calls below carry a fixed-size struct, so an exact-length loop is the
 * whole contract. */
static int admission_io_exact(int fd,void *buffer,size_t length,int writing) {
    size_t done=0;
    while(done<length) {
        ssize_t n=writing?write(fd,(char *)buffer+done,length-done)
                         :read(fd,(char *)buffer+done,length-done);
        if(n<0) { if(errno==EINTR) continue; return 0; }
        if(!n) return 0;
        done+=(size_t)n;
    }
    return 1;
}
static void admission_cache_init_empty(struct nx_sfr_file_cache *cache,int fixture,const char boot[40]) {
    memset(cache,0,sizeof *cache);
    cache->magic=NX_ADMISSION_CACHE_MAGIC;
    cache->schema=NX_ADMISSION_CACHE_SCHEMA;
    cache->fixture=(unsigned)fixture;
    memcpy(cache->boot,boot,40);
}
static int admission_cache_read_disk(struct nx_sfr_file_cache *out,int fixture,const char boot[40]) {
    int fd=open(admission_cache_path,O_RDONLY|O_CLOEXEC|O_NOFOLLOW);
    if(fd<0) return 0;
    struct stat64 st; struct nx_sfr_file_cache saved;
    int ok=!__fxstat64(3,fd,&st)&&S_ISREG(st.st_mode)&&
        st.st_uid==geteuid()&&!(st.st_mode&077)&&st.st_size==(off_t)sizeof saved&&
        admission_io_exact(fd,&saved,sizeof saved,0);
    close(fd);
    if(!ok || saved.magic!=NX_ADMISSION_CACHE_MAGIC || saved.schema!=NX_ADMISSION_CACHE_SCHEMA ||
       saved.fixture!=(unsigned)fixture || saved.count>NX_ADMISSION_CACHE_SLOTS ||
       memcmp(saved.boot,boot,40)) return 0;
    for(unsigned i=0;i<saved.count;++i) {
        const struct nx_sfr_file_proof *p=&saved.proof[i];
        if(!memchr(p->path,0,NX_ADMISSION_CACHE_PATH_MAX) || !admission_path_valid(p->path) ||
           !admission_sha_valid(p->sha) || !S_ISREG(p->file.st_mode)) return 0;
    }
    *out=saved;
    return 1;
}
static void admission_cache_upsert(struct nx_sfr_file_cache *cache,const struct nx_sfr_file_proof *entry) {
    unsigned i;
    for(i=0;i<cache->count;++i) {
        if(!strcmp(cache->proof[i].path,entry->path)) {
            cache->proof[i]=*entry;
            return;
        }
    }
    if(cache->count<NX_ADMISSION_CACHE_SLOTS) {
        cache->proof[cache->count++]=*entry;
        return;
    }
    memmove(&cache->proof[0],&cache->proof[1],(NX_ADMISSION_CACHE_SLOTS-1)*sizeof cache->proof[0]);
    cache->proof[NX_ADMISSION_CACHE_SLOTS-1]=*entry;
}
static void admission_cache_begin(unsigned pid,unsigned long long start,int fixture) {
    memset(&admission_cache,0,sizeof admission_cache);
    memset(admission_pending,0,sizeof admission_pending);
    admission_pending_count=0;
    admission_cache_path[0]=0; admission_lock_path[0]=0;
    admission_cache_active=0; admission_cache_fixture=fixture?1:0;
    admission_target_pid=pid; admission_target_start=start;
    admission_cache_hits=admission_cache_misses=0;
    admission_cache_skipped_bytes=admission_cache_hashed_bytes=0;
    if(!admission_read_boot_id(admission_boot_id)) return;
    const char *dir=admission_cache_dir();
#ifndef NX_ADMISSION_CACHE_TEST
    struct statfs fs;
    if(statfs(dir,&fs)||
       ((unsigned long)fs.f_type!=0x01021994UL&&(unsigned long)fs.f_type!=0x858458f6UL)) return;
#endif
    const char *suffix=admission_cache_fixture?".fixture":"";
    if(snprintf(admission_cache_path,sizeof admission_cache_path,
                "%s/nx300m-admission-files%s.cache",dir,suffix)>=(int)sizeof admission_cache_path ||
       snprintf(admission_lock_path,sizeof admission_lock_path,
                "%s/nx300m-admission-files%s.lock",dir,suffix)>=(int)sizeof admission_lock_path) {
        admission_cache_path[0]=0; admission_lock_path[0]=0;
        return;
    }
    admission_cache_active=1;
    if(!admission_cache_read_disk(&admission_cache,admission_cache_fixture,admission_boot_id))
        admission_cache_init_empty(&admission_cache,admission_cache_fixture,admission_boot_id);
}
static int admission_file_hash_path(int fd,unsigned size,const char *expected,const char *canonical_path) {
    struct stat64 before,after;
    if(fd<0 || !admission_sha_valid(expected) || __fxstat64(3,fd,&before) ||
       !S_ISREG(before.st_mode) || before.st_size!=(off_t)size) return 0;
    int cacheable=admission_cache_active && admission_path_valid(canonical_path);
    if(cacheable) {
        for(unsigned i=0;i<admission_cache.count;++i) {
            const struct nx_sfr_file_proof *p=&admission_cache.proof[i];
            if(!strcmp(p->path,canonical_path) && !memcmp(p->sha,expected,65) &&
               admission_same_file(&p->file,&before)) {
                ++admission_cache_hits;
                admission_cache_skipped_bytes+=size;
                return 1;
            }
        }
    }
    ++admission_cache_misses;
    admission_cache_hashed_bytes+=size;
    if(!file_hash(fd,size,expected) || __fxstat64(3,fd,&after) ||
       !admission_same_file(&before,&after)) return 0;
    if(cacheable) {
        struct nx_sfr_file_proof entry;
        memset(&entry,0,sizeof entry);
        entry.file=after;
        memcpy(entry.path,canonical_path,strlen(canonical_path)+1);
        memcpy(entry.sha,expected,65);
        entry.target_pid=admission_target_pid;
        entry.target_start=admission_target_start;
        entry.producer_pid=(unsigned)getpid();
        entry.producer_build=NX_ADMISSION_CACHE_BUILD;
        admission_cache_upsert(&admission_cache,&entry);
        unsigned i;
        for(i=0;i<admission_pending_count;++i) {
            if(!strcmp(admission_pending[i].path,entry.path)) {
                admission_pending[i]=entry;
                break;
            }
        }
        if(i==admission_pending_count && admission_pending_count<NX_ADMISSION_CACHE_SLOTS)
            admission_pending[admission_pending_count++]=entry;
    }
    return 1;
}
static void admission_cache_save(void) {
    if(!admission_cache_active || !admission_pending_count) return;
    int lock_fd=open(admission_lock_path,O_RDONLY|O_CREAT|O_CLOEXEC|O_NOFOLLOW,0600);
    if(lock_fd<0) return;
    struct stat64 lst;
    if(__fxstat64(3,lock_fd,&lst) || !S_ISREG(lst.st_mode) ||
       lst.st_uid!=geteuid() || (lst.st_mode&077) || flock(lock_fd,LOCK_EX)) {
        close(lock_fd);
        return;
    }
    struct nx_sfr_file_cache merged;
    if(!admission_cache_read_disk(&merged,admission_cache_fixture,admission_boot_id))
        admission_cache_init_empty(&merged,admission_cache_fixture,admission_boot_id);
    for(unsigned i=0;i<admission_pending_count;++i)
        admission_cache_upsert(&merged,&admission_pending[i]);
    char temporary[300];
    int fd=-1;
    for(unsigned attempt=0;attempt<8;++attempt) {
        if(snprintf(temporary,sizeof temporary,"%s.%u.%u",
                    admission_cache_path,(unsigned)getpid(),attempt)>=(int)sizeof temporary) break;
        fd=open(temporary,O_WRONLY|O_CREAT|O_EXCL|O_CLOEXEC|O_NOFOLLOW,0600);
        if(fd>=0 || errno!=EEXIST) break;
    }
    if(fd>=0) {
        int ok=admission_io_exact(fd,&merged,sizeof merged,1);
        if(close(fd)) ok=0;
        if(!ok || rename(temporary,admission_cache_path)) unlink(temporary);
        else {
            admission_cache=merged;
            admission_pending_count=0;
        }
    }
    close(lock_fd);
}
#endif
