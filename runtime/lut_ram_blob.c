/* RAM-only ARM adapter. No ELF loader, libc, TLS, heap or remote C calls.
 * Each original Update owns a snapshot until all its channel calls return.
 * Calls already inside SetParam at installation have no context and pass
 * through. Fixed slots fail open when busy; no waiting on stopped threads.
 */
#include "lut_ram_blob.h"
typedef unsigned u32;
typedef unsigned short u16;
enum { WORDS=730, TOTAL=2190, SLOTS=8, DIRECT=0, COMPOSED=1, TABLE_ERROR=2 };
__attribute__((visibility("hidden")))
struct nx_lut_ram_config nx_lut_ram_config;
struct context {
    volatile u32 tid;
    u32 active, generation, strength, forwarded, composed;
    char path[256];
    /* One table per source branch: the stock preview and still paths hand the
     * adapter different source pointers, and a branch flip on one thread must
     * never fall back to a synchronous SD read inside the IPCS callback. */
    u16 tables[2][TOTAL];
    u32 loaded_slot;
    u32 source_branch, channel_order[3], order_count, writer_tids[3];
    u32 source_ptrs[3], forwarded_ptrs[3], trace_enabled;
    /* R4 step-1 frequency counters: always incremented (memory writes in
     * control context), reported only through the gated trace channel. Field
     * layout stays private to this file, but the total stride is
     * loader-visible via the blob header; lut_ram_blob.ld pins it and the
     * build guard fails if it drifts. */
    u32 stat_updates, stat_ipcs_completes, stat_publishes, stat_reads;
};
__attribute__((visibility("hidden"))) struct context nx_lut_ram_contexts[SLOTS];
#define contexts nx_lut_ram_contexts

/* Linux ARM EABI stat64, checked against asm/stat.h in the ARM toolchain.
 * Keep this private: the loader's config and context layouts stay unchanged. */
struct file_stamp {
    unsigned long long device;
    unsigned char pad0[4];
    u32 old_inode, mode, links, uid, gid;
    unsigned long long rdev;
    unsigned char pad3[4];
    long long size;
    u32 block_size;
    unsigned long long blocks;
    u32 atime, atime_ns, mtime, mtime_ns, ctime, ctime_ns;
    unsigned long long inode;
};
typedef char config_size_check[sizeof(struct nx_lut_ram_config)==212?1:-1];
typedef char config_tail_check[__builtin_offsetof(struct nx_lut_ram_config,lut_steady_poll)==196?1:-1];
typedef char stamp_size_check[sizeof(struct file_stamp)==104?1:-1];
typedef char stamp_size_offset_check[__builtin_offsetof(struct file_stamp,size)==48?1:-1];
typedef char stamp_mtime_offset_check[__builtin_offsetof(struct file_stamp,mtime)==80?1:-1];
typedef char stage_entry_size_check[sizeof(struct nx_lut_ram_stage_entry)==4712?1:-1];
typedef char stage_hdr_size_check[sizeof(struct nx_lut_ram_stage)==16+2*4712?1:-1];
struct table_cache {
    u32 valid, generation, branch, reads, hit, composed, staged, checked;
    struct file_stamp stamp, stage_stamp;
    char path[272];
};
/* A context slot owns both its branch tables and these caches until Update
 * returns. Other threads never wait for it or reuse its tables while a writer
 * runs. Slot 0 is the direct branch, slot 1 the stock-composed branch. */
static struct table_cache table_caches[SLOTS][2];
struct mix_cache {
    u32 valid, slot, strength;
    u16 source[3][WORDS], output[3][WORDS];
};
static struct mix_cache mix_caches[SLOTS];
struct selection_cache {
    u32 valid, generation, strength, reads, hit;
    struct file_stamp stamp;
    char path[256];
};
static struct selection_cache selection_caches[SLOTS];
/* The stock camera may submit an unchanged selection repeatedly. Rewriting the
 * same status through open/write/rename each time is repeated I/O inside the
 * capture thread, so one published state is reused until it stops matching.
 * The cached key covers only the fields that define the state; the counters are
 * refreshed periodically. Every obligation that made the write
 * necessary is kept: first publish, any state change, error and recovery, a
 * deleted or externally rewritten file, a failed write (no cache), and a
 * bounded counter refresh. */
enum { PUBLISH_REFRESH_UPDATES = 32, PUBLISH_STAGED_UPDATES = 256 };
struct publish_cache {
    u32 valid, updates, skips, generation, strength, active, composed;
    char path[256];
    struct file_stamp stamp;
};
/* Same ownership rule as the table and selection caches: one slot per slot. */
static struct publish_cache publish_caches[SLOTS];
/* Short-period control-file state.  These live outside struct context so
 * the loader-visible context stride stays unchanged.  Event mode (poll=0)
 * skips selection/trace/status metadata and periodic status refresh on a
 * stable staged hit; stage changes and errors still revalidate immediately. */
enum { THROTTLE_FALLBACK_MS = 500U };
struct throttle_state {
    u32 now_valid, now_ms, now_sec;
    u32 selection_checked, selection_ms;
    u32 publish_checked, publish_ms;
    u32 trace_checked, trace_ms, trace_enabled;
    u32 stage_known, stage_present, stage_changed, stage_ready;
    u32 sd_checked, sd_ms, sd_due, time_bad;
    struct file_stamp stage_stamp;
};
static struct throttle_state throttles[SLOTS];

static int sys3(int n, int a, int b, int c) {
    register int r0 __asm__("r0")=a;
    register int r1 __asm__("r1")=b;
    register int r2 __asm__("r2")=c;
    register int r7 __asm__("r7")=n;
    __asm__ volatile("svc 0" : "+r"(r0) : "r"(r1),"r"(r2),"r"(r7) : "memory","cc");
    return r0;
}
static unsigned length(const char *s) { unsigned n=0; while(s[n]) n++; return n; }
static int equal(const char *a,const char *b) { while(*a && *a==*b) {a++;b++;} return *a==*b; }
static char *append(char *p,const char *s) { while(*s) *p++=*s++; *p=0; return p; }
static char *number(char *p,u32 v) {
    char b[10]; unsigned n=0;
    do {b[n++]=(char)('0'+v%10);v/=10;} while(v);
    while(n) *p++=b[--n];
    *p=0; return p;
}
static int read_file(const char *path,void *dst,unsigned capacity) {
    int fd=sys3(5,(int)path,0,0); if(fd<0) return fd;
    unsigned n=0; int rc=0;
    while(n<capacity) {
        rc=sys3(3,fd,(int)((char *)dst+n),(int)(capacity-n));
        if(rc==-4) continue;
        if(rc<=0) break;
        n+=(unsigned)rc;
    }
    char extra;
    if(n==capacity) { do {rc=sys3(3,fd,(int)&extra,1);} while(rc==-4); if(rc>0) rc=-1; }
    sys3(6,fd,0,0);
    return rc<0 ? -1 : (int)n;
}
static int write_file(const char *path,const char *data,unsigned n) {
    int fd=sys3(5,(int)path,1|64|512,0600); if(fd<0) return -1;
    unsigned done=0;
    while(done<n) {
        int rc=sys3(4,fd,(int)(data+done),(int)(n-done));
        if(rc==-4) continue;
        if(rc<=0) {sys3(6,fd,0,0);return -1;}
        done+=(unsigned)rc;
    }
    return sys3(6,fd,0,0);
}
static int tracing(void) { return sys3(33,(int)"/var/run/nx300m-lut-trace-enabled",0,0)==0; }
static int monotonic_ms(u32 *ms,u32 *sec) {
    u32 ts[2];
    int rc=sys3(263,1,(int)ts,0);
    if(rc<0 || ts[1]>=1000000000U) return 0;
    if(ms) *ms=ts[0]*1000U+ts[1]/1000000U;
    if(sec) *sec=ts[0];
    return 1;
}
/* A shorter configuration means a pre-tail layout (196/200 bytes).  Do not
 * read the tail fields then; preserve the legacy 1/500/1/1 behavior. */
static int legacy_config(void) {
    return nx_lut_ram_config.size!=sizeof(struct nx_lut_ram_config);
}
static int tuning_poll(void) {
    return legacy_config()?1:(nx_lut_ram_config.lut_steady_poll!=0);
}
static u32 tuning_throttle(void) {
    if(legacy_config()) return THROTTLE_FALLBACK_MS;
    u32 period=nx_lut_ram_config.lut_throttle_ms;
    return period?period:THROTTLE_FALLBACK_MS;
}
static u32 tuning_sd_sec(void) {
    return legacy_config()?1U:nx_lut_ram_config.lut_sd_check_sec;
}
static int tuning_status_periodic(void) {
    return legacy_config()?1:(nx_lut_ram_config.lut_status_periodic!=0);
}
static u32 throttle_period(void) { return tuning_throttle(); }
static int throttle_due(u32 have_now,u32 now,u32 checked,u32 last,u32 period) {
    return !have_now || !checked || (u32)(now-last)>=period;
}
static int staged_steady(struct context *s) {
    struct throttle_state *t=&throttles[s-contexts];
    return (table_caches[s-contexts][0].staged || table_caches[s-contexts][1].staged) &&
        t->stage_known && t->stage_present;
}
static int trace_enabled_slot(struct context *s,u32 have_now,u32 now_ms) {
    struct throttle_state *t=&throttles[s-contexts];
    int poll=tuning_poll();
    if(!staged_steady(s) || t->time_bad || t->stage_changed ||
       !selection_caches[s-contexts].valid ||
       (poll && throttle_due(have_now,now_ms,t->trace_checked,t->trace_ms,throttle_period()))) {
        t->trace_enabled=(u32)tracing();
        t->trace_ms=now_ms;
        t->trace_checked=have_now;
    }
    return (int)t->trace_enabled;
}
static int file_stamp(const char *path,struct file_stamp *stamp) {
    int rc;
    do {rc=sys3(195,(int)path,(int)stamp,0);} while(rc==-4);
    return rc;
}
static int same_stamp(const struct file_stamp *a,const struct file_stamp *b) {
    /* Reads may change atime; it does not change the contents. */
    return a->device==b->device && a->inode==b->inode && a->mode==b->mode &&
        a->size==b->size && a->mtime==b->mtime && a->mtime_ns==b->mtime_ns &&
        a->ctime==b->ctime && a->ctime_ns==b->ctime_ns;
}
static void save_stamp(struct file_stamp *dst,const struct file_stamp *src) {
    /* A whole-struct assignment emits an unavailable libc memcpy on ARM. */
    dst->device=src->device;dst->inode=src->inode;dst->mode=src->mode;
    dst->size=src->size;dst->mtime=src->mtime;dst->mtime_ns=src->mtime_ns;
    dst->ctime=src->ctime;dst->ctime_ns=src->ctime_ns;
}
static char *array(char *p,const u32 *values,unsigned count) {
    p=append(p,"[");
    for(unsigned i=0;i<count;i++) {if(i) p=append(p,",");p=number(p,values[i]);}
    return append(p,"]");
}
static void trace(struct context *s,const char *stage) {
    if(!s->trace_enabled) return;
    char text[1200],path[96],temp[104];char *p=text;
    p=append(p,"{\"stage\":\"");p=append(p,stage);
    p=append(p,"\",\"update_tid\":");p=number(p,s->tid);
    p=append(p,",\"writer_tids\":");p=array(p,s->writer_tids,3);
    p=append(p,",\"channel_order\":");p=array(p,s->channel_order,s->order_count<3?s->order_count:3);
    p=append(p,",\"write_calls\":");p=number(p,s->order_count);
    p=append(p,",\"source_branch\":\"");
    p=append(p,s->source_branch==1?"factory":s->source_branch==2?"unity":"unknown");
    p=append(p,"\",\"source_ptrs\":");p=array(p,s->source_ptrs,3);
    p=append(p,",\"forwarded_ptrs\":");p=array(p,s->forwarded_ptrs,3);
    p=append(p,",\"generation\":");p=number(p,s->generation);
    p=append(p,",\"strength\":");p=number(p,s->strength);
    struct table_cache *cache=&table_caches[s-contexts][0];
    struct table_cache *composed=&table_caches[s-contexts][1];
    struct selection_cache *choice=&selection_caches[s-contexts];
    p=append(p,",\"selection_reads\":");p=number(p,choice->reads);
    p=append(p,",\"selection_cache_hit\":");p=append(p,choice->hit?"true":"false");
    p=append(p,",\"table_reads\":");p=number(p,cache->reads+composed->reads);
    p=append(p,",\"table_cache_hit\":");p=append(p,(cache->hit||composed->hit)?"true":"false");
    p=append(p,",\"selection_path\":\"");p=append(p,s->path);p=append(p,"\"}\n");
    char *q=append(path,"/var/run/nx300m-lut-trace-");q=number(q,s->tid);append(q,".json");
    q=append(temp,path);append(q,".tmp");
    if(!write_file(temp,text,(unsigned)(p-text))) sys3(38,(int)temp,(int)path,0);
}
static void unmatched(u32 tid,unsigned channel,const u16 *source) {
    if(!tracing()) return;
    char text[192],path[96],temp[104];char *p=text;
    p=append(p,"{\"context_found\":false,\"writer_tid\":");p=number(p,tid);
    p=append(p,",\"channel\":");p=number(p,channel);
    p=append(p,",\"source_ptr\":");p=number(p,(u32)source);
    p=append(p,",\"forwarded_ptr\":");p=number(p,(u32)source);p=append(p,"}\n");
    char *q=append(path,"/var/run/nx300m-lut-unmatched-");q=number(q,tid);append(q,".json");
    q=append(temp,path);append(q,".tmp");
    if(!write_file(temp,text,(unsigned)(p-text))) sys3(38,(int)temp,(int)path,0);
}
static int decimal(const char **p,u32 *value) {
    unsigned n=0,v=0;
    while(**p>='0' && **p<='9') {
        unsigned d=(unsigned)(*(*p)++-'0');
        if(v>429496729U || (v==429496729U && d>5)) return 0;
        v=v*10+d;n++;
    }
    *value=v;return n!=0;
}
static int space(char c) { return c==' ' || c=='\t' || c=='\r' || c=='\n'; }
static int valid_path(const char *path) {
    const char *r=nx_lut_ram_config.root;
    while(*r) if(*path++!=*r++) return 0;
    r="/looks/"; while(*r) if(*path++!=*r++) return 0;
    if(!*path) return 0;
    for(;*path;path++) {
        unsigned c=(unsigned char)*path;
        if(c=='.' && path[1]=='.') return 0;
        if(!((c>='a'&&c<='z')||(c>='0'&&c<='9')||c=='/'||c=='_'||c=='-'||c=='.')) return 0;
    }
    return 1;
}
static void selection(struct context *s) {
    char text[320]; const char *p=text; unsigned k=0;
    struct selection_cache *cache=&selection_caches[s-contexts];
    struct throttle_state *th=&throttles[s-contexts];
    struct file_stamp before,after;
    cache->hit=0;
    s->active=0;s->generation=0;s->strength=100;s->forwarded=0;s->composed=0;s->path[0]=0;
    /* A valid selection identity may skip the stat only on the staged steady
     * path while the staged table file identity is unchanged.  Event mode
     * skips steady polling entirely; poll=1 uses the configured period.
     * A stage change/deletion or missing clock forces immediate revalidation. */
    if(cache->valid && staged_steady(s) && !th->stage_changed &&
       (tuning_poll()
          ? (th->now_valid && !throttle_due(th->now_valid,th->now_ms,th->selection_checked,
                                           th->selection_ms,throttle_period()))
          : !th->time_bad)) {
        cache->hit=1;
        s->active=1;s->generation=cache->generation;s->strength=cache->strength;
        append(s->path,cache->path);return;
    }
    int rc=file_stamp("/var/run/nx300m-lut-selection",&before);
    if(rc==-2) {
        cache->valid=0;
        th->selection_ms=th->now_ms;th->selection_checked=th->now_valid;
        return; /* Missing: no read can succeed, skip the failed open. */
    }
    int stamped=!rc;
    if(stamped && cache->valid && same_stamp(&cache->stamp,&before)) {
        cache->hit=1;
        th->selection_ms=th->now_ms;th->selection_checked=th->now_valid;
        s->active=1;s->generation=cache->generation;s->strength=cache->strength;
        append(s->path,cache->path);return;
    }
    cache->valid=0;
    ++cache->reads;
    int n=read_file("/var/run/nx300m-lut-selection",text,sizeof(text)-1);
    if(n<=0) {
        th->selection_ms=th->now_ms;th->selection_checked=th->now_valid;
        return;
    }
    /* A NUL inside the file must not hide a malformed tail. */
    for(int i=0;i<n;i++) if(!text[i]) return;
    text[n]=0;
    if(!decimal(&p,&s->generation)||!s->generation||!space(*p)) goto invalid;
    while(space(*p)) p++;
    while(*p&&!space(*p)) {if(k>=255) goto invalid;s->path[k++]=*p++;}
    s->path[k]=0;
    while(space(*p)) p++;
    if(*p) {
        if(!decimal(&p,&s->strength)||s->strength>100) goto invalid;
        while(space(*p)) p++;
        if(*p) goto invalid;
    }
    if(!valid_path(s->path)) goto invalid;
    s->active=1;
    /* Controls publish by rename. Also detect same-size edits and refuse a
     * changing read; each context owns its cache without any shared lock. */
    if(stamped && !file_stamp("/var/run/nx300m-lut-selection",&after)) {
        if(!same_stamp(&before,&after)) goto invalid;
        save_stamp(&cache->stamp,&after);append(cache->path,s->path);
        cache->generation=s->generation;cache->strength=s->strength;cache->valid=1;
    }
    th->selection_ms=th->now_ms;th->selection_checked=th->now_valid;
    return;
invalid:
    s->active=0;s->path[0]=0;s->generation=0;s->strength=100;
    th->selection_ms=th->now_ms;th->selection_checked=th->now_valid;
}
static int read_fd(int fd,void *dst,unsigned size) {
    unsigned off=0;
    while(off<size) {
        int r=sys3(3,fd,(int)((char *)dst+off),(int)(size-off));
        if(r==-4) continue;
        if(r<=0) return 0;
        off+=(unsigned)r;
    }
    return 1;
}
struct stage_meta {
    u32 present, mode, mtime, mtime_ns, ctime, ctime_ns, checksum, pad;
    unsigned long long device, inode, size;
    char path[272];
};
typedef char meta_size_check[sizeof(struct stage_meta)==__builtin_offsetof(struct nx_lut_ram_stage_entry,words)?1:-1];
static int load_staged_table(const char *path,const struct file_stamp *before,u16 *table) {
    int fd=sys3(5,(int)NX_LUT_RAM_STAGE_PATH,0,0);
    if(fd<0) return 0;
    u32 hdr[4];
    if(!read_fd(fd,hdr,sizeof hdr) || hdr[0]!=NX_LUT_RAM_STAGE_MAGIC ||
       hdr[1]!=NX_LUT_RAM_STAGE_ABI || hdr[2] || hdr[3]) {
        sys3(6,fd,0,0); return 0;
    }
    for(unsigned i=0;i<2;i++) {
        if(i && sys3(19,fd,(int)(sizeof hdr+sizeof(struct nx_lut_ram_stage_entry)),0)<0) break;
        struct stage_meta meta;
        if(!read_fd(fd,&meta,sizeof meta)) break;
        if(meta.present!=1 || meta.pad || meta.path[271]) continue;
        if(meta.device!=before->device || meta.inode!=before->inode || meta.mode!=before->mode ||
           meta.size!=(unsigned long long)before->size || meta.mtime!=before->mtime ||
           meta.mtime_ns!=before->mtime_ns || meta.ctime!=before->ctime || meta.ctime_ns!=before->ctime_ns) continue;
        if(!equal(meta.path,path)) continue;
        /* An already validated cached table only needs the stage binding. */
        if(!table) {sys3(6,fd,0,0);return 1;}
        unsigned table_bytes=TOTAL*(unsigned)sizeof(u16);
        u32 pad_tail=1;
        if(!read_fd(fd,table,table_bytes) || !read_fd(fd,&pad_tail,sizeof pad_tail) || pad_tail) break;
        u32 expected=meta.checksum; meta.checksum=0;
        u32 h=2166136261U;
        const unsigned char *p=(const unsigned char *)&meta;
        for(unsigned k=0;k<sizeof meta;k++) { h^=p[k]; h*=16777619U; }
        p=(const unsigned char *)table;
        for(unsigned k=0;k<table_bytes;k++) { h^=p[k]; h*=16777619U; }
        p=(const unsigned char *)&pad_tail;
        for(unsigned k=0;k<sizeof pad_tail;k++) { h^=p[k]; h*=16777619U; }
        if(h!=expected) break;
        sys3(6,fd,0,0);
        return 1;
    }
    sys3(6,fd,0,0);
    return 0;
}
static int load_table(struct context *s,int stock) {
    unsigned slot=stock?1:0;
    struct table_cache *cache=&table_caches[s-contexts][slot];
    struct throttle_state *th=&throttles[s-contexts];
    /* On the staged steady path the stage stamp was read once at Update entry
     * for selection throttle invalidation; reuse it here.  Other paths keep
     * their previous single load_table stage stat. */
    if(!th->stage_ready) {
        th->stage_present=(u32)!file_stamp(NX_LUT_RAM_STAGE_PATH,&th->stage_stamp);
        th->stage_known=1;th->stage_ready=1;
    }
    int staged=(int)th->stage_present;
    const struct file_stamp *stage=&th->stage_stamp;
    unsigned now=th->now_valid?th->now_sec:0;
    /* Staged steady hit: after the single Update-entry stage stat, reuse the
     * validated table cache while no SD check is due.  Event mode still
     * revalidates immediately when the stage stamp changed or disappeared. */
    if(staged && !th->time_bad && !th->sd_due && cache->valid && cache->staged &&
       selection_caches[s-contexts].hit && cache->generation==s->generation &&
       cache->branch==s->source_branch && same_stamp(&cache->stage_stamp,stage)) {
        cache->hit=1;s->loaded_slot=slot;s->composed=cache->composed;return 1;
    }
    u16 *table=s->tables[slot];
    /* sizeof on the member array, not on the local pointer: the local is a
     * u16* and sizeof(*table) would be 2. */
    const unsigned table_bytes=sizeof(s->tables[slot]);
    struct file_stamp before,after;
    char path[272]; append(path,s->path);
    unsigned n=length(path);
    int rc;
    if(stock && n>=12 && equal(path+n-12,"/table.d4lut")) {
        append(path+n-12,"/table-stock3d.d4lut");
        rc=file_stamp(path,&before);
        if(rc==-2) {
            append(path,s->path);
            rc=file_stamp(path,&before);
        } else s->composed=1;
    } else rc=file_stamp(path,&before);
    if(!rc) { th->sd_checked=th->now_valid; th->sd_ms=th->now_ms; }
    /* Path + stamp fully identify the table contents: a selection write that
     * only bumps the generation (every engine stage does) must not force a
     * synchronous card read of unchanged bytes inside the capture callback. */
    if(!rc && cache->valid &&
       cache->branch==s->source_branch && equal(cache->path,path) &&
       same_stamp(&cache->stamp,&before)) {
        cache->staged=staged && ((cache->staged && same_stamp(&cache->stage_stamp,stage)) ||
                                load_staged_table(path,&before,0));
        cache->checked=now;
        if(cache->staged) save_stamp(&cache->stage_stamp,stage);
        cache->generation=s->generation;cache->composed=s->composed;
        cache->hit=1;s->loaded_slot=slot;return 1;
    }
    cache->valid=0;cache->staged=0;
    mix_caches[s-contexts].valid=0;
    /* If stat64 is unavailable, retain the uncached reader. Never serve an
     * old table after a missing, replaced, edited or unreadable file. */
    if(!rc && before.size!=(long long)table_bytes) return 0;
    ++cache->reads;++s->stat_reads;
    int from_stage=!rc && staged && load_staged_table(path,&before,table);
    int got=from_stage?(int)table_bytes:read_file(path,table,table_bytes);
    if(got==-2 && s->composed) {
        s->composed=0;append(path,s->path);rc=file_stamp(path,&before);
        ++cache->reads;++s->stat_reads;
        got=(!rc && load_staged_table(path,&before,table))?(int)table_bytes:read_file(path,table,table_bytes);
    }
    if(got!=(int)table_bytes) return 0;
    for(unsigned i=0;i<TOTAL;i++) if(table[i]>1023 || (i%WORDS==WORDS-1 && table[i])) return 0;
    if(!rc && !file_stamp(path,&after)) {
        if(!same_stamp(&before,&after)) return 0;
        save_stamp(&cache->stamp,&after);append(cache->path,path);
        cache->generation=s->generation;cache->branch=s->source_branch;cache->valid=1;
        cache->composed=s->composed;
        cache->staged=from_stage;cache->checked=now;
        if(from_stage) save_stamp(&cache->stage_stamp,stage);
    }
    s->loaded_slot=slot;
    return 1;
}
/* Keep status writes out of libc; only a complete channel triplet is published.
 * The pid-specific temporary path cannot collide with the preload adapter. */
static int publish_needed(struct context *s) {
    struct file_stamp stamp;
    struct publish_cache *cache=&publish_caches[s-contexts];
    struct throttle_state *th=&throttles[s-contexts];
    int staged=s->active&&s->strength&&table_caches[s-contexts][s->loaded_slot].staged;
    if(cache->valid && cache->generation==s->generation && cache->strength==s->strength &&
       cache->active==s->active && cache->composed==s->composed && equal(cache->path,s->path)) {
        if(staged) {
            int poll=tuning_poll();
            int refresh=tuning_status_periodic() &&
                s->stat_updates-cache->updates>=PUBLISH_STAGED_UPDATES;
            if(refresh) return 1;
            if(!poll && !th->time_bad) {
                ++cache->skips; return 0;
            }
            if(poll &&
               !throttle_due(th->now_valid,th->now_ms,th->publish_checked,th->publish_ms,
                             throttle_period())) {
                ++cache->skips; return 0;
            }
            /* Only an exact match with the file this hook last wrote may skip:
             * removal or an independent replacement changes inode/mtime/ctime. */
            if(!file_stamp("/var/run/nx300m-lut-status.json",&stamp)&&
               same_stamp(&cache->stamp,&stamp)) {
                th->publish_ms=th->now_ms;th->publish_checked=th->now_valid;
                ++cache->skips; return 0;
            }
            return 1;
        }
        if((!tuning_status_periodic() || s->stat_updates-cache->updates<PUBLISH_REFRESH_UPDATES) &&
           !file_stamp("/var/run/nx300m-lut-status.json",&stamp)&&
           same_stamp(&cache->stamp,&stamp)) {
            ++cache->skips; return 0;
        }
    }
    return 1;
}
static void publish(struct context *s) {
    char text[1040],temp[96]; char *p=text;
    struct file_stamp stamp;
    struct publish_cache *cache=&publish_caches[s-contexts];
    struct throttle_state *th=&throttles[s-contexts];
    cache->valid=0;
    s->stat_publishes++;
    unsigned pid=(unsigned)sys3(20,0,0,0);
    p=append(p,"{\"guest_pid\":");p=number(p,pid);
    p=append(p,",\"root\":\"");p=append(p,nx_lut_ram_config.root);
    p=append(p,"\",\"selection_path\":\"");p=append(p,s->path);
    p=append(p,"\",\"generation\":");p=number(p,s->generation);
    p=append(p,",\"strength\":");p=number(p,s->strength);
    p=append(p,",\"active\":");p=number(p,s->active);
    p=append(p,",\"forwarded_mask\":7,\"stage\":\"");
    p=append(p,s->active?"forwarded-to-stock-api":s->composed==TABLE_ERROR?"invalid-or-unreadable-table":"stock");
    p=append(p,"\",\"composition\":\"");
    p=append(p,s->active&&s->composed==COMPOSED?"after-stock-3d-lut":"direct");
    p=append(p,"\",\"image_verified\":false,\"loader\":\"ram-blob\",\"stats\":{\"updates\":");
    p=number(p,s->stat_updates);
    p=append(p,",\"ipcs_completes\":");p=number(p,s->stat_ipcs_completes);
    p=append(p,",\"publishes\":");p=number(p,s->stat_publishes);
    p=append(p,",\"publish_skips\":");p=number(p,cache->skips);
    p=append(p,",\"branch\":");p=number(p,s->source_branch);
    p=append(p,",\"cache_reads\":");p=number(p,s->stat_reads);
    p=append(p,"}}\n");
    char *q=append(temp,"/var/run/nx300m-lut-ram-");q=number(q,s->tid);append(q,".tmp");
    if(write_file(temp,text,(unsigned)(p-text))) return;
    if(sys3(38,(int)temp,(int)"/var/run/nx300m-lut-status.json",0)) return;
    /* Remember exactly the file this call produced; a later update republishes
     * as soon as that identity differs in any way. */
    if(!file_stamp("/var/run/nx300m-lut-status.json",&stamp)) {
        save_stamp(&cache->stamp,&stamp);
        append(cache->path,s->path);
        cache->generation=s->generation;cache->strength=s->strength;
        cache->active=s->active;cache->composed=s->composed;
        cache->updates=s->stat_updates;cache->valid=1;
        th->publish_ms=th->now_ms;th->publish_checked=th->now_valid;
    }
}

static const u16 *mixed_table(struct context *s,unsigned channel,const u16 *source) {
    struct mix_cache *cache=&mix_caches[s-contexts];
    unsigned strength=s->strength,slot=s->loaded_slot,mask=1U<<channel;
    if(cache->slot!=slot || cache->strength!=strength) {
        cache->valid=0;cache->slot=slot;cache->strength=strength;
    }
    u16 *saved=cache->source[channel],*out=cache->output[channel];
    if(cache->valid&mask) {
        /* Stock can rewrite a plane at the same address between updates. */
        unsigned i=0;
        while(i<WORDS && saved[i]==source[i]) ++i;
        if(i==WORDS) return out;
    }
    const u16 *table=s->tables[slot]+channel*WORDS;
    for(unsigned i=0;i<WORDS;++i) {
        unsigned base=source[i];
        saved[i]=(u16)base;
        unsigned mix=base*(100U-strength)+(unsigned)table[i]*strength+50U;
        /* Exact unsigned division by 100 for the full halfword source range. */
        out[i]=(u16)((mix*0x51eb851fULL)>>37);
    }
    cache->valid|=mask;
    return out;
}

__attribute__((visibility("hidden")))
void nx_lut_ram_update(void *self,void *params) {
    void (*original)(void *,void *)=(void *)nx_lut_ram_config.original_update;
    if(!nx_lut_ram_config.enabled) {original(self,params);return;}
    u32 tid=(u32)sys3(224,0,0,0);
    struct context *s=0;
    for(unsigned i=0;i<SLOTS;i++) if(contexts[i].tid==tid) {original(self,params);return;}
    for(unsigned i=0;i<SLOTS;i++) if(__sync_bool_compare_and_swap(&contexts[i].tid,0,tid)) {s=&contexts[i];break;}
    if(!s) {original(self,params);return;}
    struct throttle_state *th=&throttles[s-contexts];
    int steady=staged_steady(s);
    th->stage_ready=0;
    th->stage_changed=0;
    th->sd_due=0;
    th->time_bad=0;
    if(steady) {
        struct file_stamp stage;
        int stage_present=!file_stamp(NX_LUT_RAM_STAGE_PATH,&stage);
        int stage_changed=!th->stage_known || (int)th->stage_present!=stage_present ||
            (stage_present && !same_stamp(&th->stage_stamp,&stage));
        th->stage_known=1;th->stage_present=(u32)stage_present;
        th->stage_changed=(u32)stage_changed;th->stage_ready=1;
        if(stage_present) save_stamp(&th->stage_stamp,&stage);
    }
    u32 now_ms=0,now_sec=0,have_now=0;
    /* Event mode (steady_poll=0) never reads the clock or checks SD on a
     * stable staged hit.  Polling mode owns both cadences. */
    int timed=steady && tuning_poll();
    if(timed) have_now=(u32)monotonic_ms(&now_ms,&now_sec);
    th->now_ms=now_ms;th->now_sec=now_sec;th->now_valid=have_now;
    th->time_bad=(u32)(timed && !have_now);
    if(timed) {
        unsigned sec=tuning_sd_sec();
        th->sd_due=(u32)(th->time_bad || (sec && (!th->sd_checked ||
            (u32)(now_ms-th->sd_ms)>=sec*1000U)));
    }
    selection(s);
    table_caches[s-contexts][0].hit=0;
    table_caches[s-contexts][1].hit=0;
    s->source_branch=0;s->order_count=0;
    s->trace_enabled=(u32)trace_enabled_slot(s,have_now,now_ms);
    s->stat_updates++;
    for(unsigned i=0;i<3;i++) {
        s->channel_order[i]=0;s->writer_tids[i]=0;s->source_ptrs[i]=0;s->forwarded_ptrs[i]=0;
    }
    trace(s,"update-enter");
    /* Stock Reset invalidates the original parameter index. A cached blend
     * does not prove that IPCS still holds this table after a native reset
     * or a preview transaction. Keep all three original writer calls. */
    ((u32 *)self)[1]=~0U;
    original(self,params);
    trace(s,"update-return");
    __sync_synchronize();s->tid=0;
}
__attribute__((visibility("hidden")))
void nx_lut_ram_ipcs(unsigned channel,const u16 *source) {
    void (*original)(unsigned,const u16 *)=(void *)nx_lut_ram_config.original_ipcs;
    u32 tid=(u32)sys3(224,0,0,0);struct context *s=0;
    for(unsigned i=0;i<SLOTS;i++) if(contexts[i].tid==tid) {s=&contexts[i];break;}
    if(!s || channel>=3 || !source) {unmatched(tid,channel,source);original(channel,source);return;}
    int first=s->order_count==0;
    if(s->order_count<3) s->channel_order[s->order_count]=channel;
    s->order_count++;s->writer_tids[channel]=tid;s->source_ptrs[channel]=(u32)source;
    if(first) {
        u32 factory=(u32)nx_lut_ram_config.factory_red+channel*WORDS*2;
        s->source_branch=(u32)source==factory?1:2;
        if(s->active && s->strength && !load_table(s,s->source_branch==1)) {
            s->active=0;s->composed=TABLE_ERROR;
        }
    }
    if(s->active && s->strength==100) {
        const u16 *table=s->tables[s->loaded_slot]+channel*WORDS;
        s->forwarded_ptrs[channel]=(u32)table;original(channel,table);
    } else if(s->active && s->strength) {
        const u16 *mixed=mixed_table(s,channel,source);
        s->forwarded_ptrs[channel]=(u32)mixed;original(channel,mixed);
    } else {s->forwarded_ptrs[channel]=(u32)source;original(channel,source);}
    s->forwarded|=1U<<channel;
    if(s->forwarded==7) {
        s->stat_ipcs_completes++;
        if(publish_needed(s)) publish(s);
    }
}
