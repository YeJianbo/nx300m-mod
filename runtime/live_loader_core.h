/* Shared original-ELF admission and ARM ptrace pure-syscall backend. */
#ifndef NX_LIVE_LOADER_CORE_H
#define NX_LIVE_LOADER_CORE_H
/* This backend ptraces ARM processes and issues raw ARM EABI numbers
 * (clock_gettime=263, gettid=224, futex=240). Compiling it for a host target
 * would silently address different syscalls. */
#if !defined(__arm__) && !defined(__thumb__)
#error "live_loader_core.h is an ARM-only ptrace backend"
#endif
#include <sys/time.h>
enum { MAX_MAPS=2048, MAX_THREADS=1024 };
struct mapping { uint32_t lo, hi, offset; unsigned devmajor, devminor;
    unsigned long long inode; char perm[5], path[512]; };
static struct mapping maps[MAX_MAPS];
static unsigned nmaps;
struct thread { unsigned tid; unsigned long long start, sigpnd, sigcgt; char state; int tracer; };
static struct thread before[MAX_THREADS], after[MAX_THREADS];

/* SHA-256 authenticates the actual mapped file against the build's original
 * 1.15 ELF. Runtime executable bytes are checked separately below. */
struct sha { uint32_t h[8]; unsigned char block[64]; unsigned fill; uint64_t bytes; };
static uint32_t rotr(uint32_t x, unsigned n) { return x>>n | x<<(32-n); }
static void sha_block(struct sha *s) {
    static const uint32_t k[64]={
        0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,
        0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,
        0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,
        0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,0x06ca6351,0x14292967,
        0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,
        0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
        0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,
        0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2};
    uint32_t w[64],a=s->h[0],b=s->h[1],c=s->h[2],d=s->h[3],e=s->h[4],f=s->h[5],g=s->h[6],h=s->h[7];
    for(unsigned i=0;i<16;i++) w[i]=(uint32_t)s->block[4*i]<<24 | (uint32_t)s->block[4*i+1]<<16 |
        (uint32_t)s->block[4*i+2]<<8 | s->block[4*i+3];
    for(unsigned i=16;i<64;i++) {uint32_t x=w[i-15],y=w[i-2];w[i]=w[i-16]+(rotr(x,7)^rotr(x,18)^(x>>3))+w[i-7]+(rotr(y,17)^rotr(y,19)^(y>>10));}
    for(unsigned i=0;i<64;i++) {uint32_t t=h+(rotr(e,6)^rotr(e,11)^rotr(e,25))+((e&f)^(~e&g))+k[i]+w[i];
        uint32_t u=(rotr(a,2)^rotr(a,13)^rotr(a,22))+((a&b)^(a&c)^(b&c));h=g;g=f;f=e;e=d+t;d=c;c=b;b=a;a=t+u;}
    s->h[0]+=a;s->h[1]+=b;s->h[2]+=c;s->h[3]+=d;s->h[4]+=e;s->h[5]+=f;s->h[6]+=g;s->h[7]+=h;
}
static void sha_feed(struct sha *s,const void *data,unsigned n) {
    const unsigned char *p=data;s->bytes+=n;
    if(s->fill) {
        unsigned take=64-s->fill;if(take>n)take=n;
        memcpy(s->block+s->fill,p,take);s->fill+=take;p+=take;n-=take;
        if(s->fill==64){sha_block(s);s->fill=0;}
    }
    while(n>=64) {memcpy(s->block,p,64);sha_block(s);p+=64;n-=64;}
    if(n){memcpy(s->block,p,n);s->fill=n;}
}
static int file_hash(int fd,unsigned size,const char *expected) {
    struct sha s={{0x6a09e667,0xbb67ae85,0x3c6ef372,0xa54ff53a,0x510e527f,0x9b05688c,0x1f83d9ab,0x5be0cd19},{0},0,0};
    unsigned char buf[4096];unsigned total=0;ssize_t n;
    if(lseek(fd,0,SEEK_SET)<0) return 0;
    while((n=read(fd,buf,sizeof buf))>0) {if((unsigned)n>size-total)return 0;sha_feed(&s,buf,(unsigned)n);total+=(unsigned)n;}
    if(n<0 || total!=size)return 0;
    uint64_t bits=s.bytes*8;unsigned char one=128,zero=0;sha_feed(&s,&one,1);
    while(s.fill!=56)sha_feed(&s,&zero,1);
    for(int i=7;i>=0;i--) {unsigned char v=(unsigned char)(bits>>(8*i));sha_feed(&s,&v,1);}
    char hex[65];for(unsigned i=0;i<8;i++)snprintf(hex+8*i,9,"%08x",s.h[i]);
    return !strcmp(hex,expected);
}
static const char *base(const char *p) {const char *q=strrchr(p,'/');return q?q+1:p;}
static int decimal(const char *s,unsigned *out) {
    unsigned n=0;if(!*s)return 0;
    for(;*s;s++){if(*s<'0'||*s>'9'||n>(0x7fffffffU-(*s-'0'))/10)return 0;n=n*10+(*s-'0');}
    *out=n;return n>0;
}
static int read_exact(int fd,void *buf,unsigned n,uint32_t pos) {
    return pread64(fd,buf,n,(off64_t)pos)==(ssize_t)n;
}
static int task_identity_at(int dirfd,unsigned pid,unsigned tid,struct thread *t) {
    char rel[64],line[4096];
    snprintf(rel,sizeof rel,"%u/stat",tid);
    int fd=openat(dirfd,rel,O_RDONLY|O_CLOEXEC);
    FILE *f=fd>=0?fdopen(fd,"r"):NULL;
    if(fd>=0&&!f)close(fd);
    if(!f)return 0;
    int ok=fgets(line,sizeof line,f)!=NULL;fclose(f);if(!ok)return 0;
    char *p=strrchr(line,')');if(!p||p[1]!=' ')return 0;p+=2;t->state=*p;
    /* stat fields after comm start at field 3; field 22 is starttime. */
    for(unsigned field=3;field<22;field++){p=strchr(p,' ');if(!p)return 0;p++;}
    char *end;t->start=strtoull(p,&end,10);if(end==p||!t->start)return 0;
    snprintf(rel,sizeof rel,"%u/status",tid);fd=openat(dirfd,rel,O_RDONLY|O_CLOEXEC);
    f=fd>=0?fdopen(fd,"r"):NULL;
    if(fd>=0&&!f)close(fd);
    if(!f)return 0;
    unsigned tgid=0;t->tracer=-1;t->sigpnd=0;t->sigcgt=0;
    while(fgets(line,sizeof line,f)){if(!strncmp(line,"Tgid:",5))tgid=(unsigned)strtoul(line+5,NULL,10);
        if(!strncmp(line,"TracerPid:",10))t->tracer=(int)strtol(line+10,NULL,10);
        if(!strncmp(line,"SigPnd:",7))t->sigpnd=strtoull(line+7,NULL,16);
        if(!strncmp(line,"SigCgt:",7))t->sigcgt=strtoull(line+7,NULL,16);}
    ok=!ferror(f);fclose(f);t->tid=tid;return ok && tgid==pid && t->tracer>=0;
}
static inline int task_identity(unsigned pid,unsigned tid,struct thread *t) {
    char path[64];snprintf(path,sizeof path,"/proc/%u/task",pid);
    int dirfd=open(path,O_RDONLY|O_DIRECTORY|O_CLOEXEC);if(dirfd<0)return 0;
    int ok=task_identity_at(dirfd,pid,tid,t);close(dirfd);return ok;
}
static int thread_cmp(const void *a,const void *b) {unsigned x=((const struct thread*)a)->tid,y=((const struct thread*)b)->tid;return (x>y)-(x<y);}
static int threads_once(unsigned pid,struct thread *out,unsigned *count) {
    char path[64];snprintf(path,sizeof path,"/proc/%u/task",pid);
    int dfd=open(path,O_RDONLY|O_DIRECTORY|O_CLOEXEC);if(dfd<0)return 0;
    DIR *d=fdopendir(dfd);if(!d){close(dfd);return 0;}
    struct dirent *e;unsigned n=0;int ok=1;errno=0;
    while((e=readdir(d))){unsigned tid;if(!decimal(e->d_name,&tid))continue;
        if(n==MAX_THREADS || !task_identity_at(dfd,pid,tid,&out[n])){ok=0;break;}n++;errno=0;}
    if(errno)ok=0;
    closedir(d);if(!n)return 0;qsort(out,n,sizeof *out,thread_cmp);*count=n;return ok;
}
static int threads(unsigned pid,struct thread *out,unsigned *count) {
    /* A TID can exit between readdir and openat. Retry the snapshot instead
     * of treating normal thread churn as an admission failure. */
    for(unsigned attempt=0;attempt<4;attempt++) {
        if(threads_once(pid,out,count)) return 1;
        if(errno!=ENOENT&&errno!=ESRCH) return 0;
        struct timespec pause={0,1000000};nanosleep(&pause,NULL);
    }
    return 0;
}
/* The raw ARM clock_gettime syscall is the normal path. If a sandbox blocks
 * it, gettimeofday keeps admission deadlines bounded and is clamped against
 * wall-clock steps so a backwards jump cannot revive an expired wait. */
static unsigned long long nx_monotonic_ms(void) {
    struct timespec ts;
    if(!syscall(263,CLOCK_MONOTONIC,&ts)&&ts.tv_sec>=0&&ts.tv_nsec>=0&&ts.tv_nsec<1000000000L)
        return (unsigned long long)ts.tv_sec*1000+(unsigned)ts.tv_nsec/1000000;
    struct timeval tv;
    if(!gettimeofday(&tv,NULL)&&tv.tv_sec>=0) {
        static unsigned long long last;
        unsigned long long value=(unsigned long long)tv.tv_sec*1000+(unsigned)tv.tv_usec/1000;
        if(value<last)value=last;
        last=value;return value;
    }
    return 0;
}
static unsigned long long core_now_ms(void) {
    return nx_monotonic_ms();
}
static int liveview_comm_count(unsigned pid,const char *wanted,unsigned *count) {
    char path[64],line[128];snprintf(path,sizeof path,"/proc/%u/task",pid);
    DIR *directory=opendir(path);if(!directory)return 0;
    *count=0;struct dirent *entry;int ok=1;errno=0;
    while((entry=readdir(directory))) {
        unsigned tid;if(!decimal(entry->d_name,&tid))continue;
        snprintf(path,sizeof path,"/proc/%u/task/%u/comm",pid,tid);
        FILE *comm=fopen(path,"r");
        if(!comm){ok=0;break;}
        int got=fgets(line,sizeof line,comm)!=NULL;int failed=ferror(comm);fclose(comm);
        if(!got||failed){ok=0;break;}
        line[strcspn(line,"\r\n")]=0;
        if(!strcmp(line,wanted))++*count;
        errno=0;
    }
    if(errno)ok=0;
    closedir(directory);return ok;
}
/* Stock Liveview reaches 7 only after the preview request has completed.
 * The task names distinguish that state from a page that merely looks like the
 * viewfinder while MIPI RX has not started. Fixture processes name their own
 * readiness boundary and do not expose these fixed stock addresses. */
static int liveview_ready_snapshot(unsigned pid,unsigned *state,unsigned *native_state,
                                   unsigned *videosrc,unsigned *udd) {
    char path[64];snprintf(path,sizeof path,"/proc/%u/mem",pid);
    int fd=open(path,O_RDONLY|O_CLOEXEC);if(fd<0)return 0;
    uint32_t application=0,current=0,preview=0,native=0;
    int ok=read_exact(fd,&application,4,0x4c9c5c)&&application==0x24c0b8&&
           read_exact(fd,&current,4,0x4c9c64);
    close(fd);
    *state=current;*native_state=0;*videosrc=*udd=0;
    if(!ok||!liveview_comm_count(pid,"videosrc",videosrc)||
       !liveview_comm_count(pid,"udd_intr_handle",udd))return 0;
    if(current!=0x4c9f04)return current==0x4da0f0?2:-1;
    snprintf(path,sizeof path,"/proc/%u/mem",pid);
    fd=open(path,O_RDONLY|O_CLOEXEC);if(fd<0)return -1;
    ok=read_exact(fd,&preview,4,0x4c9f04)&&preview==0x24c838&&
       preview<=UINT32_MAX-0x34&&read_exact(fd,&native,4,preview+0x34);
    close(fd);*native_state=native;
    if(!ok)return -1;
    /* Healthy NX300M 1.15 liveview runs native_state=2231780; 7 is the ARM
     * fixture marker. Accepting only 7 made every on-device apply wait out the
     * full admission timeout (exit 75) while all three thread/state checks
     * already passed. */
    return (native==7||native==2231780)&&*videosrc>=1&&*udd>=2?1:0;
}
static int __attribute__((unused)) wait_for_liveview(const char *owner,unsigned pid,unsigned timeout_ms,int fixture) {
    if(fixture)return 1;
    unsigned long long deadline=core_now_ms()+timeout_ms,last=~0ULL;
    for(;;) {
        unsigned state=0,native=0,videosrc=0,udd=0;
        int status=liveview_ready_snapshot(pid,&state,&native,&videosrc,&udd);
        if(status==1)return 1;
        unsigned long long stamp=((unsigned long long)state<<48)^((unsigned long long)native<<32)^
                                 ((unsigned long long)videosrc<<16)^udd^(unsigned)(status<0);
        if(stamp!=last)fprintf(stderr,"%s Liveview admission waiting: state=%08x native_state=%u videosrc=%u udd_intr_handle=%u status=%d.\n",
            owner,state,native,videosrc,udd,status);
        last=stamp;
        if(core_now_ms()>=deadline) {
            fprintf(stderr,"%s Liveview admission timed out after %u ms; no camera thread attached.\n",owner,timeout_ms);
            return 0;
        }
        struct timespec pause={0,50000000};nanosleep(&pause,NULL);
    }
}
static int load_maps(unsigned pid) {
    char path[64],line[1024];snprintf(path,sizeof path,"/proc/%u/maps",pid);FILE *f=fopen(path,"r");if(!f)return 0;
    int ok=1;nmaps=0;
    while(fgets(line,sizeof line,f)) {if(!strchr(line,'\n')||nmaps==MAX_MAPS){ok=0;break;}
        struct mapping *m=&maps[nmaps];int used=0;
        if(sscanf(line,"%x-%x %4s %x %x:%x %llu %n",&m->lo,&m->hi,m->perm,&m->offset,&m->devmajor,&m->devminor,&m->inode,&used)!=7 || m->lo>=m->hi){ok=0;break;}
        char *p=line+used;size_t n=strcspn(p,"\n");if(n>=sizeof m->path){ok=0;break;}memcpy(m->path,p,n);m->path[n]=0;nmaps++;
    }
    if(ferror(f))ok=0;
    fclose(f);return ok;
}
static struct mapping *cover(uint32_t address,unsigned size,int writable,int executable) {
    for(unsigned i=0;i<nmaps;i++){struct mapping *m=&maps[i];
        if(address>=m->lo && size<=m->hi-address && address<m->hi && m->perm[0]=='r' &&
           (!writable || m->perm[1]=='w') && (!executable || m->perm[2]=='x'))return m;}
    return NULL;
}
struct image {int fd;uint32_t bias;struct mapping *first;Elf32_Ehdr eh;Elf32_Phdr ph[32];};
#ifndef NX_LOADER_FILE_HASH_PATH
#ifndef NX_LOADER_FILE_HASH
#define NX_LOADER_FILE_HASH file_hash
#endif
#define NX_LOADER_FILE_HASH_PATH(fd,size,sha,path) NX_LOADER_FILE_HASH((fd),(size),(sha))
#endif
static int image_open(unsigned pid,const char *name,unsigned size,const char *sha,struct image *out) {
    memset(out,0,sizeof *out);out->fd=-1;struct mapping *first=NULL;
    for(unsigned i=0;i<nmaps;i++)if(!strcmp(base(maps[i].path),name)){
        if(!first)first=&maps[i];
        if(first->inode!=maps[i].inode || first->devmajor!=maps[i].devmajor || first->devminor!=maps[i].devminor)return 0;
        if(!maps[i].offset)out->first=&maps[i];}
    if(!first||!out->first||out->first->path[0]!='/')return 0;
    char path[640];snprintf(path,sizeof path,"/proc/%u/root%s",pid,first->path);int fd=open(path,O_RDONLY|O_CLOEXEC|O_NOFOLLOW);if(fd<0)return 0;
    struct stat64 st;int ok=!__fxstat64(3,fd,&st)&&S_ISREG(st.st_mode)&&st.st_size==size &&
        (unsigned long long)st.st_ino==first->inode && major(st.st_dev)==first->devmajor && minor(st.st_dev)==first->devminor && NX_LOADER_FILE_HASH_PATH(fd,size,sha,first->path);
    if(ok)ok=read_exact(fd,&out->eh,sizeof out->eh,0);
    Elf32_Ehdr *h=&out->eh;
    if(ok)ok=!memcmp(h->e_ident,ELFMAG,SELFMAG)&&h->e_ident[EI_CLASS]==ELFCLASS32&&h->e_ident[EI_DATA]==ELFDATA2LSB&&
        h->e_machine==EM_ARM&&h->e_type==ET_DYN&&h->e_phentsize==sizeof(Elf32_Phdr)&&h->e_phnum>0&&h->e_phnum<=32;
    if(ok)ok=read_exact(fd,out->ph,h->e_phnum*sizeof(Elf32_Phdr),h->e_phoff);
    int found=0;
    for(unsigned i=0;ok&&i<h->e_phnum;i++)if(out->ph[i].p_type==PT_LOAD && out->ph[i].p_offset==0){
        if(found++)ok=0;
        out->bias=out->first->lo-out->ph[i].p_vaddr;}
    if(!found)ok=0;
    if(!ok){close(fd);return 0;}out->fd=fd;return 1;
}
static int file_vaddr(struct image *im,void *out,unsigned n,uint32_t address) {
    for(unsigned i=0;i<im->eh.e_phnum;i++){Elf32_Phdr *p=&im->ph[i];
        if(p->p_type==PT_LOAD && address>=p->p_vaddr && address-p->p_vaddr<=p->p_filesz && n<=p->p_filesz-(address-p->p_vaddr))
            return read_exact(im->fd,out,n,p->p_offset+address-p->p_vaddr);}
    return 0;
}
static int code_check(int mem,uint32_t address,const unsigned char *expected) {
    unsigned char actual[32];return cover(address,32,0,1)&&read_exact(mem,actual,32,address)&&!memcmp(actual,expected,32);
}
/* Mutation backend: only raw, bounded ARM syscalls through an existing,
 * verified SVC instruction. All other code runs in fresh anonymous pages.
 * No target stack or floating-point register is written. */
struct arm_regs {uint32_t r[18];};
struct stopped {unsigned tid;int attached,stopped,signal,event;struct arm_regs regs;};
static struct stopped stops[MAX_THREADS];
static unsigned nstops,attached_pid;
static int transaction_poisoned;
static volatile sig_atomic_t abort_requested;
static void request_abort(int sig) {(void)sig;abort_requested=1;}
static unsigned long long now_ms(void) {
    return nx_monotonic_ms();
}
static int wait_stop(struct stopped *s,unsigned timeout) {
    unsigned long long deadline=now_ms()+timeout;
    for(unsigned spin=0;;spin++){int status;pid_t n=waitpid((pid_t)s->tid,&status,WNOHANG|__WALL);
        if(n==(pid_t)s->tid){if(!WIFSTOPPED(status))return 0;s->stopped=1;s->signal=WSTOPSIG(status);s->event=status>>16;return 1;}
        if(n<0&&errno!=EINTR)return 0;
        if(now_ms()>=deadline)return 0;
        long ns=spin<8?50000:spin<24?200000:1000000;
        struct timespec pause={0,ns};nanosleep(&pause,NULL);}
}
static unsigned long long stopped_sigcgt(unsigned tid) {
    unsigned long long cgt=0;
    for(unsigned i=0;i<nstops;i++)if(before[i].tid==tid)cgt|=before[i].sigcgt;
    return cgt;
}
static int drop_uncaught_timer_signal(unsigned tid,int sig) {
    if(sig<=0||sig>64)return 0;
    unsigned long long cgt=stopped_sigcgt(tid);
    if(cgt&(1ULL<<(sig-1)))return 0;
    return (sig>=SIGRTMIN&&sig<=SIGRTMAX)||
        sig==SIGALRM||sig==SIGVTALRM||sig==SIGPROF||sig==SIGIO;
}
static int detach_all(void) {
    int ok=1;
    for(unsigned i=0;i<nstops;i++)if(stops[i].attached){
        if(!stops[i].stopped){ok=0;continue;}
        int sig=stops[i].signal;
        if(stops[i].event==PTRACE_EVENT_STOP||sig==(SIGTRAP|0x80))sig=0;
        else if(drop_uncaught_timer_signal(stops[i].tid,sig)){
            unsigned long long cgt=stopped_sigcgt(stops[i].tid);
            fprintf(stderr,"Dropped uncaught signal replay: tid=%u sig=%d sigcgt=%08x%08x\n",
                stops[i].tid,sig,(unsigned)(cgt>>32),(unsigned)cgt);
            sig=0;
        }
        if(ptrace(PTRACE_DETACH,stops[i].tid,NULL,(void*)(long)sig)<0)ok=0;
        else stops[i].attached=0;
    }
    if(ok)attached_pid=0;
    return ok;
}
static int attach_all(unsigned pid) {
    nstops=0;transaction_poisoned=0;attached_pid=pid;
    /* Enumerate again after attach: no thread can escape through an unchecked
     * newly-created TID. Any churn aborts before writing target memory. */
    unsigned n=0;if(!threads(pid,before,&n))return 0;
    for(unsigned i=0;i<n;i++){
        if(abort_requested)return 0;
        if(before[i].tracer||before[i].state=='T'||before[i].state=='t')return 0;
        struct stopped *s=&stops[nstops++];memset(s,0,sizeof *s);s->tid=before[i].tid;
        if(ptrace(PTRACE_SEIZE,s->tid,NULL,(void*)(long)PTRACE_O_TRACESYSGOOD)<0)return 0;
        s->attached=1;
        if(ptrace(PTRACE_INTERRUPT,s->tid,NULL,NULL)<0)return 0;
        if(!wait_stop(s,1500))return 0;
        if(s->event!=PTRACE_EVENT_STOP&&!(s->event==0&&s->signal>0))return 0;
        if(ptrace(PTRACE_GETREGS,s->tid,NULL,&s->regs)<0)return 0;
    }
    unsigned m=0;if(!threads(pid,after,&m)||m!=n)return 0;
    for(unsigned i=0;i<n;i++){
        if(before[i].tid!=after[i].tid||before[i].start!=after[i].start)return 0;
        before[i].sigpnd|=after[i].sigpnd;
    }
    return 1;
}
static inline struct stopped *pick_syscall_thread(unsigned pid,const struct thread *meta,unsigned nmeta) {
    struct stopped *best=NULL;unsigned best_rank=0;
    for(unsigned i=0;i<nstops;i++){
        struct stopped *s=&stops[i];
        if(!s->attached||!s->stopped)continue;
        if(s->event!=PTRACE_EVENT_STOP&&!(s->event==0&&s->signal>0))continue;
        const struct thread *m=NULL;
        if(meta){
            if(i<nmeta&&meta[i].tid==s->tid)m=&meta[i];
            else for(unsigned j=0;j<nmeta;j++)if(meta[j].tid==s->tid){m=&meta[j];break;}
        }
        unsigned rank=0;
        if(s->tid!=pid){
            if(s->event==PTRACE_EVENT_STOP){
                if(m&&m->state=='S'&&!m->sigpnd&&s->regs.r[0]<0xfffffdf0U)rank=5;
                else if(s->regs.r[0]<0xfffffdf0U)rank=4;
                else rank=3;
            }else{
                rank=2;
            }
        }else{
            rank=1;
        }
        if(rank>best_rank){best_rank=rank;best=s;if(best_rank==5)break;}
    }
    return best;
}
static int poke(unsigned tid,uint32_t address,const void *data,unsigned length) {
    const unsigned char *p=data;
    if(address%4 || length%4)return 0;
    for(unsigned i=0;i<length;i+=4){uint32_t word;memcpy(&word,p+i,4);
        if(ptrace(PTRACE_POKEDATA,tid,(void*)(uintptr_t)(address+i),(void*)(uintptr_t)word)<0)return 0;}
    return 1;
}
enum { MAX_DEFERRED_SIGS=32 };
struct deferred_sig { int sig; int has_info; siginfo_t info; };
static int deferrable_signal(int sig) {
    if(sig>=SIGRTMIN&&sig<=SIGRTMAX)return 1;
    switch(sig){
        case SIGALRM:case SIGVTALRM:case SIGPROF:
        case SIGUSR1:case SIGUSR2:case SIGCHLD:
        case SIGWINCH:case SIGIO:case SIGURG:case SIGCONT:
            return 1;
        default:
            return 0;
    }
}
static int syscall_stop(struct stopped *s,uint32_t expected_pc,struct deferred_sig *deferred,unsigned *ndeferred,int *timed_out) {
    unsigned long long deadline=now_ms()+1500;
    unsigned stops_seen=0;
    for(;;){
        unsigned long long now=now_ms();
        if(now>=deadline){*timed_out=1;return 0;}
        unsigned budget=(unsigned)(deadline-now);
        s->stopped=0;
        if(ptrace(PTRACE_SYSCALL,s->tid,NULL,NULL)<0){
            if(errno==ESRCH)transaction_poisoned=1;
            s->stopped=1;return 0;
        }
        if(!wait_stop(s,budget)){
            *timed_out=1;
            /* These calls neither acquire userspace locks nor enter target functions.
             * Recover only after a real ptrace stop. Never detach a running borrowed
             * context. An uninterruptible kernel task is an explicit fatal state. */
            abort_requested=1;
            fprintf(stderr,"RECOVERY_PENDING: TID %u syscall deadline; waiting for a real stop before restoring context.\n",s->tid);
            fflush(stderr);
            /* A supervisor bounds the CLI wait. This tracer remains alive until the
             * target really stops, so its borrowed registers can never escape just
             * because a timeout expires. It performs no later installation on abort. */
            while(!s->stopped){
                ptrace(PTRACE_INTERRUPT,s->tid,NULL,NULL);
                if(wait_stop(s,1500))break;
                if(ptrace(PTRACE_GETREGS,s->tid,NULL,&s->regs)<0&&errno==ESRCH){transaction_poisoned=1;return 0;}
            }
            return 0;
        }
        if(s->signal==(SIGTRAP|0x80)&&s->event==0)return 1;
        if(s->event==PTRACE_EVENT_STOP){
            if(++stops_seen>=64)return 0;
            continue;
        }
        if(s->event==0&&deferrable_signal(s->signal)){
            if(*ndeferred>=MAX_DEFERRED_SIGS||++stops_seen>=64)return 0;
            struct arm_regs probe;
            if(ptrace(PTRACE_GETREGS,s->tid,NULL,&probe)<0||probe.r[15]!=expected_pc)return 0;
            struct deferred_sig *d=&deferred[(*ndeferred)++];
            d->sig=s->signal;
            d->has_info=ptrace(PTRACE_GETSIGINFO,s->tid,NULL,&d->info)==0;
            continue;
        }
        return 0;
    }
}
static int remote_syscall(struct stopped *s,uint32_t svc,unsigned nr,const uint32_t a[6],uint32_t *result) {
    struct arm_regs original,call,check={0},entry={0};
    if(!s->stopped||ptrace(PTRACE_GETREGS,s->tid,NULL,&original)<0)return 0;
    unsigned char vfp[272]={0},vfp_after[272]={0};
    if(ptrace((enum __ptrace_request)27,s->tid,NULL,vfp)<0){fprintf(stderr,"Cannot preserve ARM VFP state.\n");return 0;}
    call=original;for(unsigned i=0;i<6;i++)call.r[i]=a[i];
    call.r[7]=nr;call.r[15]=svc;call.r[16]=(original.r[16]&~(1U<<5));call.r[17]=a[0];
    struct deferred_sig deferred[MAX_DEFERRED_SIGS];
    unsigned ndeferred=0;
    const char *phase="setup";
    int timed_out=0,have_check=0;
    if(s->event==0&&s->signal>0&&s->signal!=(SIGTRAP|0x80)){
        if(!deferrable_signal(s->signal)){
            fprintf(stderr,"Remote syscall %u failed: tid=%u phase=setup pending_sig=%d\n",nr,s->tid,s->signal);
            return 0;
        }
        struct deferred_sig *d=&deferred[ndeferred++];
        d->sig=s->signal;
        d->has_info=ptrace(PTRACE_GETSIGINFO,s->tid,NULL,&d->info)==0;
        s->signal=0;s->event=PTRACE_EVENT_STOP;
    }
    int ok=ptrace(PTRACE_SETOPTIONS,s->tid,NULL,(void*)(long)PTRACE_O_TRACESYSGOOD)==0&&
           ptrace(PTRACE_SETREGS,s->tid,NULL,&call)==0;
    if(ok){
        phase="enter";
        ok=syscall_stop(s,svc,deferred,&ndeferred,&timed_out);
        if(ok){
            ok=ptrace(PTRACE_GETREGS,s->tid,NULL,&check)==0;
            if(ok){have_check=1;entry=check;ok=check.r[7]==nr&&check.r[15]==svc+4;}
        }
    }
    if(ok){
        phase="exit";have_check=0;
        ok=syscall_stop(s,svc+4,deferred,&ndeferred,&timed_out);
        if(ok){
            ok=ptrace(PTRACE_GETREGS,s->tid,NULL,&check)==0;
            if(ok){have_check=1;*result=check.r[0];}
        }
    }
    if(!ok){
        int saved_errno=errno;
        if(!have_check&&s->stopped)(void)ptrace(PTRACE_GETREGS,s->tid,NULL,&check);
        fprintf(stderr,"Remote syscall %u failed: tid=%u phase=%s timed_out=%d stopped=%d deferred=%u "
                "original pc=%08x r0=%08x r7=%u orig_r0=%08x; entry pc=%08x r0=%08x r7=%u orig_r0=%08x; "
                "latest pc=%08x r0=%08x r7=%u orig_r0=%08x sig=%d event=%d errno=%d\n",
                nr,s->tid,phase,timed_out,s->stopped,ndeferred,
                original.r[15],original.r[0],original.r[7],original.r[17],
                entry.r[15],entry.r[0],entry.r[7],entry.r[17],
                check.r[15],check.r[0],check.r[7],check.r[17],
                s->signal,s->event,saved_errno);
        errno=saved_errno;
    }
    (void)timed_out;
    if(!s->stopped){transaction_poisoned=1;return 0;}
    /* Bounded retry: a kernel that keeps refusing SETREGS/GETREGS would spin
     * here forever, flooding stderr while the target stays stopped. Eight
     * attempts is far above the observed one or two, so a healthy restore
     * always fits and a refusing one poisons the transaction instead. */
    for(unsigned restore_attempt=0;ptrace(PTRACE_SETREGS,s->tid,NULL,&original)<0||
        ptrace(PTRACE_GETREGS,s->tid,NULL,&check)<0||memcmp(&original,&check,sizeof original);
        restore_attempt++){
        if(errno==ESRCH){transaction_poisoned=1;return 0;}
        if(restore_attempt>=8){
            transaction_poisoned=1;
            fprintf(stderr,"RECOVERY_PENDING: register restoration refused after %u attempts errno=%d; transaction poisoned.\n",
                    restore_attempt,(int)errno);
            fflush(stderr);
            return 0;
        }
        abort_requested=1;fprintf(stderr,"RECOVERY_PENDING: original ARM register restoration not yet verified.\n");fflush(stderr);
        ptrace(PTRACE_INTERRUPT,s->tid,NULL,NULL);wait_stop(s,1500);
    }
    if(ptrace((enum __ptrace_request)27,s->tid,NULL,vfp_after)<0||memcmp(vfp,vfp_after,260)){
        abort_requested=1;
        if(ptrace((enum __ptrace_request)28,s->tid,NULL,vfp)<0){transaction_poisoned=1;return 0;}
    }
    if(s->stopped&&!transaction_poisoned&&ndeferred){
        int saved_errno=errno;
        unsigned tgid=attached_pid?attached_pid:s->tid;
        for(unsigned i=0;i<ndeferred;i++){
            long sent=-1;
            if(deferred[i].has_info){
                sent=syscall(
#ifdef __NR_rt_tgsigqueueinfo
                    __NR_rt_tgsigqueueinfo,
#else
                    363,
#endif
                    (long)tgid,(long)s->tid,(long)deferred[i].sig,&deferred[i].info);
            }
            if(sent<0){
                (void)syscall(
#ifdef __NR_tgkill
                    __NR_tgkill,
#else
                    268,
#endif
                    (long)tgid,(long)s->tid,(long)deferred[i].sig);
            }
        }
        errno=saved_errno;
    }
    if(ok&&!abort_requested&&ndeferred)
        fprintf(stderr,"Remote syscall %u deferred and replayed %u async signal(s) on tid=%u.\n",nr,ndeferred,s->tid);
    return ok&&!abort_requested;
}
static int kernel_error(uint32_t v){return v>=0xfffff001U;}
#endif
