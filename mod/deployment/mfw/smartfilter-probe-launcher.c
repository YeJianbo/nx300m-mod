/* Independent Linux launcher for the UI-owned ABI4 probe collector.
 * Build separately from the loader/runtime. No camera or ptrace code here.
 * --launch JOB NONCE SOURCE DEV:INO STATE CAMERA_PID CAMERA_START
 * --ready JOB NONCE                 (caller must be the collector shell)
 * --run SECONDS STDOUT STDERR GUARD PROGRAM [ARG...]
 * --prepare SOURCE DEV:INO NONCE    (exclusive, empty probe target)
 * --camera-identity [--fixture]     (read-only executable/PID/starttime scan)
 */
#define _GNU_SOURCE
#include <sys/types.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <sys/syscall.h>
#include <sys/file.h>
#include <fcntl.h>
#include <unistd.h>
#include <dirent.h>
#include <signal.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* Match the loader's old-glibc stat ABI when using modern ARM headers. */
#if defined(__arm__)
extern unsigned long long old_strtoull(const char *, char **, int) __asm__("strtoull");
#define strtoull old_strtoull
extern unsigned long old_strtoul(const char *, char **, int) __asm__("strtoul");
#define strtoul old_strtoul
extern int old_sscanf(const char *, const char *, ...) __asm__("sscanf");
#define sscanf old_sscanf
extern int __fxstat64(int, int, struct stat64 *);
extern int __lxstat64(int, const char *, struct stat64 *);
#define stat stat64
#define fstat(fd, st) __fxstat64(3, (fd), (st))
#define lstat(path, st) __lxstat64(3, (path), (st))
#endif
#include "smartfilter_media.h"
static int launcher_media_stat(int fd,struct nx_sfm_meta *m) {
    struct stat s;
    if(fstat(fd,&s)) return -1;
    m->device=s.st_dev; m->inode=s.st_ino; m->uid=s.st_uid; m->nlink=s.st_nlink;
    m->size=s.st_size; m->mode=s.st_mode; return 0;
}
#ifndef NX_SF_FIXTURE_SOURCE
#define NX_SF_FIXTURE_SOURCE "/perf"
#endif
#define READY_MS 2500
#define ACK_MS 3500
static void die(const char *s) { fprintf(stderr, "sf-probe-launcher: %s (%s)\n", s, strerror(errno)); exit(1); }
static long long now_ms(void) {
    struct timespec t;
    /* glibc 2.13 keeps clock_gettime in librt; avoid a new dependency. */
    if (syscall(SYS_clock_gettime, CLOCK_MONOTONIC, &t)) die("clock");
    return (long long)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}
static void tick(void) { struct timespec t = {0, 20000000}; while (nanosleep(&t, &t) && errno == EINTR) {} }
static int decimal(const char *s) {
    if (!*s) return 0;
    for (; *s; ++s) if (*s < '0' || *s > '9') return 0;
    return 1;
}
static int nonce_ok(const char *s) {
    size_t i;
    if (strlen(s) != 32) return 0;
    for (i=0; i<32; ++i) if (!((s[i]>='0' && s[i]<='9') || (s[i]>='a' && s[i]<='f'))) return 0;
    return 1;
}
static unsigned long long starttime(pid_t pid) {
    char path[80], text[4096], *p, *save, *field;
    FILE *f; int n;
    snprintf(path, sizeof path, "/proc/%ld/stat", (long)pid);
    f=fopen(path,"r"); if (!f) return 0;
    if (!fgets(text,sizeof text,f)) { fclose(f); return 0; }
    fclose(f); p=strrchr(text,')'); if (!p || p[1]!=' ') return 0;
    p+=2; save=NULL;
    for (n=3, field=strtok_r(p," ", &save); field; ++n, field=strtok_r(NULL," ", &save)) {
        if (n==3 && (*field=='Z' || *field=='X')) return 0;
        if (n==22) return strtoull(field,NULL,10);
    }
    return 0;
}
static int camera_lookup(int fixture,pid_t *camera_out,unsigned long long *started_out,
                         unsigned *scanned_out) {
    /* One native scan replaces one shell/readlink process per /proc entry.
     * Keep exact executable paths and uniqueness, not a comm/pidof match.
     * The loader independently authenticates this process before any change. */
    DIR *directory=opendir("/proc");
    if(!directory) die("camera process directory");
    struct dirent *entry;unsigned matches=0,scanned=0;pid_t camera=0;
    unsigned long long started=0;long long began=now_ms();
    while((entry=readdir(directory))) {
        if(!decimal(entry->d_name)) continue;
        char *end;unsigned long number=strtoul(entry->d_name,&end,10);
        if(*end||number<=1||number>0x7fffffffUL)continue;
        char path[80],target[512];
        snprintf(path,sizeof path,"/proc/%lu/exe",number);
        ssize_t bytes=readlink(path,target,sizeof target-1);scanned++;
        if(bytes<=0||bytes>=(ssize_t)sizeof target-1)continue;
        target[bytes]=0;
        int match=fixture?(!strcmp(target,"/mnt/mmc/bin/smartfilter_fixture.arm")||
                          !strcmp(target,"/perf/smartfilter_fixture.arm")):
                         !strcmp(target,"/usr/bin/di-camera-app-nx300");
        if(match){matches++;camera=(pid_t)number;started=starttime(camera);}
    }
    closedir(directory);
    fprintf(stderr,"Control process scan: processes=%u elapsed_ms=%lld\n",scanned,now_ms()-began);
    if(matches!=1||!started||starttime(camera)!=started) return 0;
    *camera_out=camera;*started_out=started;
    if(scanned_out)*scanned_out=scanned;
    return 1;
}
static int camera_identity(int fixture) {
    pid_t camera;unsigned long long started;
    if(!camera_lookup(fixture,&camera,&started,NULL)) {
        errno=ESRCH;die("expected one live original camera process");
    }
    printf("%ld %llu\n",(long)camera,started);return 0;
}
static void detach_signals(void) {
    sigset_t empty;
    /* Linux clears PDEATHSIG at fork; explicitly clear before every exec too. */
    if (prctl(PR_SET_PDEATHSIG,0,0,0,0)) die("clear PDEATHSIG");
    signal(SIGHUP,SIG_IGN); signal(SIGINT,SIG_DFL); signal(SIGTERM,SIG_DFL);
    signal(SIGCHLD,SIG_DFL); signal(SIGPIPE,SIG_DFL);
    sigemptyset(&empty); if (sigprocmask(SIG_SETMASK,&empty,NULL)) die("signal mask");
    unsetenv("LD_PRELOAD"); unsetenv("LD_AUDIT"); unsetenv("LD_LIBRARY_PATH");
    unsetenv("ENV"); unsetenv("BASH_ENV"); unsetenv("NX_FN_KEY_LOG");
}
static void close_fds(int keep_locks) {
    DIR *d=opendir("/proc/self/fd"); struct dirent *e; int own;
    if (!d) die("enumerate descriptors");
    own=dirfd(d);
    while ((e=readdir(d))) if (decimal(e->d_name)) {
        int fd=atoi(e->d_name);
        if (fd>2 && fd!=own && !(keep_locks && (fd==6 || fd==9))) close(fd);
    }
    closedir(d);
}
static int open_regular(const char *p, int flags, mode_t mode) {
    struct stat s; int fd=open(p,flags|O_NOFOLLOW|O_CLOEXEC,mode);
    if (fd<0) die("open output");
    if (fstat(fd,&s) || !S_ISREG(s.st_mode) || s.st_nlink!=1 || s.st_uid!=geteuid()) die("unsafe output");
    return fd;
}
static void redirect(const char *out, const char *err, int keep_locks) {
    int a,b,c;
    close_fds(keep_locks);
    a=open("/dev/null",O_RDONLY); if (a<0 || dup2(a,0)<0) die("stdin"); if (a>2) close(a);
    b=open_regular(out,O_WRONLY|O_CREAT|O_APPEND,0600);
    if (dup2(b,1)<0) die("stdout");
    if (b>2) close(b);
    c=open_regular(err,O_WRONLY|O_CREAT|O_APPEND,0600);
    if (dup2(c,2)<0) die("stderr");
    if (c>2) close(c);
    /* open_regular sets FD_CLOEXEC; dup2 onto the same descriptor is a no-op. */
    if (syscall(SYS_fcntl,1,F_SETFD,0)<0 || syscall(SYS_fcntl,2,F_SETFD,0)<0) die("clear close-on-exec");
}
static void job_ok(const char *p) {
    struct stat s; struct statfs fs;
    if (strncmp(p,"/tmp/nx300m-sf-job.",19) || strchr(p+19,'/') || !p[19] ||
        lstat(p,&s) || !S_ISDIR(s.st_mode) || s.st_uid!=geteuid() || (s.st_mode&077) ||
        statfs(p,&fs) || ((unsigned long)fs.f_type!=0x01021994UL && (unsigned long)fs.f_type!=0x858458f6UL)) {
        errno=EINVAL; die("private job must be root-owned RAM directory");
    }
}
static void publish(const char *path, const char *data) {
    char temp[1024]; int fd; size_t n=strlen(data);
    if (snprintf(temp,sizeof temp,"%s.%ld.tmp",path,(long)getpid()) >= (int)sizeof temp) die("path length");
    fd=open_regular(temp,O_WRONLY|O_CREAT|O_EXCL,0600);
    if (write(fd,data,n)!=(ssize_t)n || close(fd)) die("write handshake");
    if (rename(temp,path)) die("publish handshake");
}
static int read_line(const char *path, char *text, size_t size) {
    struct stat s; int fd=open(path,O_RDONLY|O_NOFOLLOW|O_CLOEXEC); ssize_t n;
    if (fd<0) return 0;
    if (fstat(fd,&s) || !S_ISREG(s.st_mode) || s.st_uid!=geteuid() || s.st_size<1 || s.st_size>=(off_t)size) { close(fd); return 0; }
    n=read(fd,text,size-1); close(fd); if (n<=0) return 0;
    text[n]=0; return 1;
}
static int ready(const char *job,const char *nonce) {
    char path[1024], text[256], seen[256]; pid_t shell=getppid();
    unsigned long long start=starttime(shell); long long until;
    job_ok(job); if (!nonce_ok(nonce) || !start) { errno=EINVAL; die("ready identity"); }
    snprintf(path,sizeof path,"%s/ready",job);
    snprintf(text,sizeof text,"%s %ld %llu\n",nonce,(long)shell,start);
    publish(path,text);
    snprintf(path,sizeof path,"%s/ack",job); until=now_ms()+ACK_MS;
    while (now_ms()<until) {
        if (read_line(path,seen,sizeof seen) && !strcmp(seen,text) && starttime(shell)==start) return 0;
        tick();
    }
    errno=ETIMEDOUT; die("UI acknowledgment absent; no operation started"); return 1;
}
static int launch(int argc,char **argv) {
    const char *job=argv[2], *nonce=argv[3];
    char path[1024], log[1024], text[256], got_nonce[80], tail;
    long got_pid=0; unsigned long long got_start=0; pid_t child, sid=getsid(0), pg=getpgrp(); long long until;
    (void)argc;
    job_ok(job); if (!nonce_ok(nonce)) { errno=EINVAL; die("nonce"); }
    child=fork(); if (child<0) die("fork");
    if (!child) {
        pid_t worker;
        detach_signals(); if (setsid()<0) die("setsid");
        worker=fork(); if (worker<0) die("second fork"); if (worker) _exit(0);
        detach_signals();
        snprintf(log,sizeof log,"%s/collector.log",job); redirect(log,log,0);
        if (chdir(job)) die("chdir job");
        snprintf(text,sizeof text,"%ld",(long)getpid());
        if (setenv("NX_SF_COLLECTOR_PID",text,1) || setenv("NX_STATE_DIR",argv[6],1)) die("collector environment");
        snprintf(path,sizeof path,"%s/collector.sh",job);
        execl("/bin/sh","sh",path,nonce,argv[4],argv[5],argv[6],argv[7],argv[8],(char *)NULL);
        die("exec collector");
    }
    /* Only the first, already-exited fork is reaped, never the real job. */
    while (waitpid(child,NULL,0)<0 && errno==EINTR) {}
    snprintf(path,sizeof path,"%s/ready",job); until=now_ms()+READY_MS;
    while (now_ms()<until) {
        if (read_line(path,text,sizeof text) &&
            sscanf(text,"%79s %ld %llu %c",got_nonce,&got_pid,&got_start,&tail)==3 &&
            !strcmp(nonce,got_nonce) && got_pid>1 && got_start &&
            starttime((pid_t)got_pid)==got_start && getsid((pid_t)got_pid)>0 &&
            getsid((pid_t)got_pid)!=sid && getpgid((pid_t)got_pid)!=pg) {
            snprintf(path,sizeof path,"%s/ack",job); publish(path,text);
            printf("accepted nonce=%s pid=%ld start=%llu ram=%s\n",nonce,got_pid,got_start,job);
            return 0;
        }
        tick();
    }
    errno=ETIMEDOUT; die("READY deadline; RAM retained, no retry"); return 1;
}
static int lock_matches(int fd,const char *path) {
    struct stat a,b;
    return !fstat(fd,&a) && !lstat(path,&b) && S_ISREG(a.st_mode) && S_ISREG(b.st_mode) &&
        a.st_uid==geteuid() && b.st_uid==geteuid() && a.st_dev==b.st_dev && a.st_ino==b.st_ino;
}
static int collector_locks(void) {
    const char *owner=getenv("NX_SF_COLLECTOR_PID"), *state=getenv("NX_STATE_DIR");
    char cwd[1024],path[1200],text[256],nonce[80],tail; long pid; unsigned long long start;
    if (!owner || !decimal(owner) || atol(owner)!=(long)getppid() || !state || !getcwd(cwd,sizeof cwd)) return 0;
    snprintf(path,sizeof path,"%s/ready",cwd);
    if (!read_line(path,text,sizeof text) || sscanf(text,"%79s %ld %llu %c",nonce,&pid,&start,&tail)!=3 ||
        pid!=(long)getppid() || starttime((pid_t)pid)!=start) return 0;
    snprintf(path,sizeof path,"%s/media-io.lock",state);
    if (!lock_matches(6,path) || !lock_matches(9,"/tmp/nx300m-smartfilter-preview.lock")) { errno=EPERM; die("collector lock identity"); }
    return 1;
}
static int run(int argc,char **argv) {
    unsigned sec; pid_t child; long long until; int status,keep_locks=collector_locks();
    if (!decimal(argv[2]) || strlen(argv[2])>2 || (sec=(unsigned)atoi(argv[2]))<1) { errno=EINVAL; die("invalid deadline"); }
    if(sec>30) {
        char cwd[1024],loader[1200];
        /* Only the acknowledged read-only observer waits for a real frame.
         * Mutating controls keep their existing thirty-second outer limit. */
        if(sec!=90||!keep_locks||argc<8||strcmp(argv[7],"kdd-probe")||!getcwd(cwd,sizeof cwd)||
           snprintf(loader,sizeof loader,"%s/loader.arm",cwd)>=(int)sizeof loader||strcmp(argv[6],loader)) {
            errno=EINVAL; die("extended deadline requires the job-owned KDD observer");
        }
    }
    child=fork(); if (child<0) die("run fork");
    if (!child) {
        detach_signals(); redirect(argv[3],argv[4],keep_locks);
        execv(argv[6],argv+6); die("run exec");
    }
    until=now_ms()+(long long)sec*1000;
    while (now_ms()<until) {
        pid_t p=waitpid(child,&status,WNOHANG);
        if (p==child) return WIFEXITED(status) ? WEXITSTATUS(status) : 128+WTERMSIG(status);
        if (p<0 && errno!=EINTR) die("run wait");
        tick();
    }
    {
        char text[256]; int fd;
        snprintf(text,sizeof text,"timeout child=%ld start=%llu; no process killed; reboot before another preview operation\n",(long)child,starttime(child));
        fd=open(argv[5],O_WRONLY|O_CREAT|O_EXCL|O_NOFOLLOW|O_CLOEXEC,0600);
        if (fd>=0) { ssize_t ignored=write(fd,text,strlen(text)); (void)ignored; close(fd); }
        else if (errno!=EEXIST) fprintf(stderr,"sf-probe-launcher: cannot publish uncertainty guard\n");
        fputs(text,stderr);
    }
    /* No signal to loader/restore tracer. A timed-out collector writer retains
     * its verified job-owned media/preview leases until it really exits. It is
     * impossible to bound blocked I/O and safely drop its lease simultaneously. */
    return 124;
}
static void prepare_quote(FILE *out,const char *text) {
    unsigned i;fputc('"',out);
    for(i=0;i<191&&text[i];++i) {
        unsigned char v=(unsigned char)text[i];
        if(v=='"'||v=='\\') {fputc('\\',out);fputc(v,out);}
        else if(v<32||v>=127) fprintf(out,"\\u%04x",(unsigned)v);
        else fputc(v,out);
    }
    fputc('"',out);
}
static int sync_prefix(const char *path) {
    return path && !strncmp(path,"/tmp/nx300m-sf-job.",19) && path[19] && !strchr(path+19,'/');
}
static void sync_job(const char *job) {
    struct stat s;
    if (lstat(job,&s)) {
        if (errno!=ENOENT) die("sync job stat");
        if (mkdir(job,0700)) die("sync job mkdir");
    }
    job_ok(job);
}
static ssize_t read_block(int fd,unsigned char *bytes,size_t size) {
    size_t used=0;
    while (used<size) {
        ssize_t n=read(fd,bytes+used,size-used);
        if (n<0) { if (errno==EINTR) continue; return -1; }
        if (!n) break;
        used+=(size_t)n;
    }
    return (ssize_t)used;
}
static int same_bytes(const char *source,const char *staged,mode_t mode) {
    static unsigned char a_bytes[32768],b_bytes[32768];
    int a=open(source,O_RDONLY|O_NOFOLLOW|O_NONBLOCK|O_CLOEXEC);
    int b=open(staged,O_RDONLY|O_NOFOLLOW|O_NONBLOCK|O_CLOEXEC);
    struct stat sa,sb;
    int ok=a>=0&&b>=0&&!fstat(a,&sa)&&!fstat(b,&sb)&&
        S_ISREG(sa.st_mode)&&S_ISREG(sb.st_mode)&&sa.st_uid==geteuid()&&
        sa.st_size==sb.st_size&&sb.st_uid==geteuid()&&sb.st_nlink==1&&
        (sb.st_mode&07777)==mode;
    while (ok) {
        ssize_t an=read_block(a,a_bytes,sizeof a_bytes),bn=read_block(b,b_bytes,sizeof b_bytes);
        if (an<0||bn<0||an!=bn||(an&&memcmp(a_bytes,b_bytes,(size_t)an))) {ok=0;break;}
        if (!an) break;
    }
    if (a>=0) close(a);
    if (b>=0) close(b);
    return ok;
}
static int run_copy(const char *tool,const char *runtime,const char *job,
                    const char *mode,const char *source,const char *dest) {
    pid_t child=fork();int status,waited;
    if (child<0) die("copy fork");
    if (!child) {
        char *args[]={(char*)tool,"--copy",(char*)runtime,(char*)job,(char*)mode,"any",
                      (char*)source,(char*)dest,NULL};
        detach_signals();execv(tool,args);die("copy exec");
    }
    do { waited=waitpid(child,&status,0); } while (waited<0&&errno==EINTR);
    if (waited<0) die("copy wait");
    return WIFEXITED(status)?WEXITSTATUS(status):1;
}
static void sync_asset(const char *runtime,const char *job,const char *source,
                       const char *dest,const char *mode,const char *tool) {
    char source_path[1200],dest_path[1200];
    mode_t bits=!strcmp(mode,"500")?0500:0400;
    if (snprintf(source_path,sizeof source_path,"%s/%s",runtime,source)>=(int)sizeof source_path||
        snprintf(dest_path,sizeof dest_path,"%s/%s",job,dest)>=(int)sizeof dest_path) {
        errno=ENAMETOOLONG;die("sync asset path");
    }
    if (!same_bytes(source_path,dest_path,bits)) {
        if (unlink(dest_path)&&errno!=ENOENT) die("sync asset unlink");
        if (run_copy(tool,runtime,job,mode,source,dest)) {errno=EIO;die("sync asset copy");}
        if (!same_bytes(source_path,dest_path,bits)) {errno=EIO;die("sync asset verification");}
    }
    if (access(source_path,R_OK)) die("sync source asset");
    if (access(dest_path,bits==0500?X_OK:R_OK)) die("sync staged asset");
}
static int sync_look(const char *look) {
    size_t n=look?strlen(look):0;
    if (!n||n>63) return 0;
    for (size_t i=0;i<n;++i)
        if (!((look[i]>='a'&&look[i]<='z')||(look[i]>='0'&&look[i]<='9')||
              look[i]=='_'||look[i]=='-')) return 0;
    return 1;
}
static void sync_table(const char *source,const char *source_id,const char *look,
                       const char *table,const char *job) {
    struct stat root_before,root_after,table_before,table_after,final;
    unsigned long long dev=0,ino=0;char tail;
    const unsigned size=4380;
    unsigned char *bytes=NULL,*check=NULL;
    char expected[1200],temp[1200],final_path[1200];
    int fd=-1,temp_fd=-1;
    if (sscanf(source_id,"%llu:%llu%c",&dev,&ino,&tail)!=2) {
        errno=EINVAL;die("sync source identity");
    }
    if (lstat(source,&root_before)||!S_ISDIR(root_before.st_mode)||
        root_before.st_dev!=(dev_t)dev||root_before.st_ino!=(ino_t)ino) {
        errno=EINVAL;die("sync source changed");
    }
    if (snprintf(expected,sizeof expected,"%s/looks/%s/table.d4lut",source,look)>=(int)sizeof expected||
        strcmp(table,expected)) {errno=EINVAL;die("sync table path");}
    {
        char parent[1200];
        struct stat p;
        if (snprintf(parent,sizeof parent,"%s/looks",source)>=(int)sizeof parent) {
            errno=ENAMETOOLONG;die("sync look path");
        }
        if (lstat(parent,&p)) {
            if (errno==ENOENT) {errno=ENOENT;die("compiled LUT table is missing or linked; preview was not updated");}
            die("sync look path");
        }
        if (!S_ISDIR(p.st_mode)) {errno=EINVAL;die("compiled LUT table is missing or linked; preview was not updated");}
        if (snprintf(parent,sizeof parent,"%s/looks/%s",source,look)>=(int)sizeof parent) {
            errno=ENAMETOOLONG;die("sync look path");
        }
        if (lstat(parent,&p)) {
            if (errno==ENOENT) {errno=ENOENT;die("compiled LUT table is missing or linked; preview was not updated");}
            die("sync look path");
        }
        if (!S_ISDIR(p.st_mode)) {errno=EINVAL;die("compiled LUT table is missing or linked; preview was not updated");}
    }
    if (lstat(table,&table_before)) {
        if (errno==ENOENT) {errno=ENOENT;die("compiled LUT table is missing or linked; preview was not updated");}
        die("sync table stat");
    }
    if (!S_ISREG(table_before.st_mode)||S_ISLNK(table_before.st_mode)) {
        errno=EINVAL;die("compiled LUT table is missing or linked; preview was not updated");
    }
    if (table_before.st_size<0||(unsigned long long)table_before.st_size!=size) {
        errno=EINVAL;die("compiled LUT table size is invalid");
    }
    fd=open(table,O_RDONLY|O_NOFOLLOW|O_CLOEXEC);
    if (fd<0||fstat(fd,&table_after)||!S_ISREG(table_after.st_mode)||
        table_after.st_dev!=table_before.st_dev||table_after.st_ino!=table_before.st_ino||
        table_after.st_size<0||(unsigned long long)table_after.st_size!=size) {
        errno=EINVAL;die("sync table open");
    }
    bytes=malloc(size);check=malloc(size);
    if (!bytes||!check||read_block(fd,bytes,size)!=(ssize_t)size) {errno=EIO;die("sync table read");}
    {
        unsigned char extra;
        if (read(fd,&extra,1)>0) {errno=EINVAL;die("sync table length");}
    }
    close(fd);fd=-1;
    if (lstat(table,&table_after)||table_after.st_dev!=table_before.st_dev||
        table_after.st_ino!=table_before.st_ino||table_after.st_size!=table_before.st_size||
        table_after.st_mtime!=table_before.st_mtime) {errno=EAGAIN;die("sync table changed");}
    if (snprintf(temp,sizeof temp,"%s/table.%ld.tmp",job,(long)getpid())>=(int)sizeof temp||
        snprintf(final_path,sizeof final_path,"%s/table.d4lut",job)>=(int)sizeof final_path) {
        errno=ENAMETOOLONG;die("sync table path");
    }
    unlink(temp);
    temp_fd=open(temp,O_WRONLY|O_CREAT|O_EXCL|O_NOFOLLOW|O_CLOEXEC,0600);
    if (temp_fd<0) die("sync table create");
    {
        size_t used=0;
        while (used<size) {
            ssize_t n=write(temp_fd,bytes+used,size-used);
            if (n<0&&errno==EINTR) continue;
            if (n<=0) {errno=EIO;die("sync table write");}
            used+=(size_t)n;
        }
    }
    if (fchmod(temp_fd,0400)||close(temp_fd)) {temp_fd=-1;die("sync table mode");}
    temp_fd=-1;
    temp_fd=open(temp,O_RDONLY|O_NOFOLLOW|O_CLOEXEC);
    if (temp_fd<0||read_block(temp_fd,check,size)!=(ssize_t)size||memcmp(bytes,check,size)) {
        errno=EIO;die("sync table verification");
    }
    close(temp_fd);temp_fd=-1;
    if (rename(temp,final_path)) die("sync table publish");
    if (lstat(final_path,&final)||!S_ISREG(final.st_mode)||final.st_uid!=geteuid()||
        final.st_nlink!=1||final.st_size<0||(unsigned long long)final.st_size!=size||
        (final.st_mode&07777)!=0400) {
        errno=EIO;die("sync table final");
    }
    if (lstat(source,&root_after)||root_after.st_dev!=root_before.st_dev||
        root_after.st_ino!=root_before.st_ino) {errno=EAGAIN;die("sync source changed during table copy");}
    free(bytes);free(check);
}
static void sync_tick(unsigned attempt) {
    unsigned ms=attempt<10?2:attempt<20?5:20;
    struct timespec t={0,(long)ms*1000000};
    while (nanosleep(&t,&t)&&errno==EINTR) {}
}
static int sync_run(const char *program,char **args,const char *outjson,const char *outerr,
                    const char *guard) {
    pid_t child=fork();int status;unsigned attempt=0;
    if (child<0) die("sync run fork");
    if (!child) {
        detach_signals();redirect(outjson,outerr,0);
        execv(program,args);die("sync run exec");
    }
    long long until=now_ms()+30000;
    for (;;) {
        pid_t p=waitpid(child,&status,WNOHANG);
        if (p==child) return WIFEXITED(status)?WEXITSTATUS(status):128+WTERMSIG(status);
        if (p<0&&errno!=EINTR) die("sync run wait");
        if (now_ms()>=until) break;
        sync_tick(attempt++);
    }
    {
        char text[256];int fd;
        snprintf(text,sizeof text,"timeout child=%ld start=%llu; no process killed; reboot before another preview operation\n",
                 (long)child,starttime(child));
        fd=open(guard,O_WRONLY|O_CREAT|O_EXCL|O_NOFOLLOW|O_CLOEXEC,0600);
        if (fd>=0) {ssize_t ignored=write(fd,text,strlen(text));(void)ignored;close(fd);}
        else if (errno!=EEXIST) fprintf(stderr,"sf-probe-launcher: cannot publish uncertainty guard\n");
        fputs(text,stderr);
    }
    return 124;
}
static int sync_lock(const char *path,int operation,const char *busy) {
    int fd=open(path,O_RDWR|O_CREAT|O_NOFOLLOW|O_CLOEXEC,0600);
    struct stat s;
    if (fd<0||fstat(fd,&s)||!S_ISREG(s.st_mode)||s.st_uid!=geteuid()||
        flock(fd,operation|LOCK_NB)) {
        if (fd>=0) close(fd);
        die(busy);
    }
    return fd;
}
static unsigned sync_fps(const char *source) {
    char path[1200],value[4]={0};
    struct stat s;int fd;ssize_t n;
    if (snprintf(path,sizeof path,"%s/.state/lut-fps",source)>=(int)sizeof path) {
        errno=ENAMETOOLONG;die("sync fps path");
    }
    if (lstat(path,&s)) {
        if (errno==ENOENT) return 30;
        die("sync fps stat");
    }
    if (!S_ISREG(s.st_mode)) {
        if (S_ISLNK(s.st_mode)) {errno=EINVAL;die("LUT fps preference is a symbolic link");}
        errno=EINVAL;die("invalid LUT fps preference");
    }
    fd=open(path,O_RDONLY|O_NOFOLLOW|O_CLOEXEC);
    if (fd<0) die("sync fps open");
    n=read(fd,value,4);close(fd);
    if (n==3&&value[2]=='\n') {
        if (value[0]=='3'&&value[1]=='0') return 30;
        if (value[0]=='4'&&value[1]=='5') return 45;
        if (value[0]=='6'&&value[1]=='0') return 60;
    }
    return 30;
}
static void sync_backend(void) {
    char value[64];int fd=open("/var/run/nx300m-preview-backend",O_RDONLY|O_NOFOLLOW|O_CLOEXEC);
    struct stat s;
    if (fd<0||fstat(fd,&s)||!S_ISREG(s.st_mode)||s.st_uid!=geteuid()) {
        if (fd>=0) close(fd);
        errno=ENOENT;die("continuous S2 is not enabled");
    }
    ssize_t n=read(fd,value,sizeof value-1);close(fd);
    if (n<=0) {errno=EINVAL;die("backend marker");}
    value[n]=0;
    if (strcmp(value,"smartfilter\n")) {errno=ENOENT;die("continuous S2 was stopped before sync");}
}
static int sync_marker(const char *runtime,const char *name) {
    char path[1200],value[4];struct stat s;int fd;
    if (snprintf(path,sizeof path,"%s/%s",runtime,name)>=(int)sizeof path) {
        errno=ENAMETOOLONG;die("sync marker path");
    }
    if (lstat(path,&s)) {
        if (errno==ENOENT) return 0;
        die("sync marker stat");
    }
    if (!S_ISREG(s.st_mode)||S_ISLNK(s.st_mode)||s.st_uid!=geteuid()) {
        errno=EINVAL;die("invalid IPCS marker");
    }
    fd=open(path,O_RDONLY|O_NOFOLLOW|O_CLOEXEC);
    if (fd<0) die("sync marker open");
    ssize_t n=read(fd,value,3);close(fd);
    if (n!=2||value[0]!='1'||value[1]!='\n') {errno=EINVAL;die("invalid IPCS marker value");}
    return 1;
}
static void sync_ram_dir(const char *path) {
    struct stat s;struct statfs fs;
    if (lstat(path,&s)||!S_ISDIR(s.st_mode)||S_ISLNK(s.st_mode)||s.st_uid!=geteuid()||
        (s.st_mode&022)||statfs(path,&fs)||
        ((unsigned long)fs.f_type!=0x01021994UL&&(unsigned long)fs.f_type!=0x858458f6UL)) {
        errno=EINVAL;die("unsafe RAM directory");
    }
}
static void sync_echo(const char *path,int to_stdout) {
    FILE *file=fopen(path,"r");char line[2048];
    if (!file) return;
    while (fgets(line,sizeof line,file)) {
        if (to_stdout) fputs(line,stdout);
        else if (!strncmp(line,"Control admission:",18)||!strncmp(line,"Target stop window:",19)||
                 !strncmp(line,"Pause attempt:",14)||!strncmp(line,"Control attempts:",17)||
                 !strncmp(line,"Hot transaction:",16)) fputs(line,stderr);
    }
    fclose(file);
}
static void sync_dump(FILE *out,const char *path) {
    FILE *file=fopen(path,"r");char line[2048];
    if (!file) return;
    while (fgets(line,sizeof line,file)) fputs(line,out);
    fclose(file);
}
static int sync_log_open(const char *path) {
    char parent[1200];const char *slash=strrchr(path,'/');
    struct stat s;size_t length;
    if (!slash||slash==path||(length=(size_t)(slash-path))>=sizeof parent) return -1;
    memcpy(parent,path,length);parent[length]=0;
    if (lstat(parent,&s)||!S_ISDIR(s.st_mode)||S_ISLNK(s.st_mode)||
        s.st_uid!=geteuid()||(s.st_mode&022)) return -1;
    if (!lstat(path,&s)) {
        if (!S_ISREG(s.st_mode)||S_ISLNK(s.st_mode)||s.st_uid!=geteuid()) return -1;
    } else if (errno!=ENOENT) {
        return -1;
    }
    int fd=open(path,O_WRONLY|O_CREAT|O_APPEND|O_NOFOLLOW|O_CLOEXEC,0600);
    if (fd<0) return -1;
    if (fstat(fd,&s)||!S_ISREG(s.st_mode)||s.st_uid!=geteuid()) {
        close(fd);return -1;
    }
    return fd;
}
static int sync_result(int rc,const char *job,pid_t camera,unsigned long long started,
                       const char *source,int fixture,const char *command) {
    char json[1200],error[1200];
    if (snprintf(json,sizeof json,"%s/control.json",job)>=(int)sizeof json||
        snprintf(error,sizeof error,"%s/control.stderr",job)>=(int)sizeof error) {
        errno=ENAMETOOLONG;die("sync output path");
    }
    if ((rc==75||rc==76)&&!strcmp(command,"sync-ram")) {
        sync_echo(error,0);sync_echo(json,1);
        return rc;
    }
    if (rc==76) {
        sync_echo(error,0);sync_echo(json,1);
        char generation[32]="0",line[2048];FILE *file=fopen(json,"r");
        if (file) {
            while (fgets(line,sizeof line,file)) {
                char *found=strstr(line,"\"generation\":");
                if (found) {strncpy(generation,found+13,sizeof generation-1);generation[sizeof generation-1]=0;
                    for (char *p=generation;*p;++p) if (*p<'0'||*p>'9') {*p=0;break;}
                    break;}
            }
            fclose(file);
        }
        printf("LUT_PREVIEW_BUSY_PENDING generation=%s\n",generation);
        printf("LUT 已保存；拍摄或场景切换结束后自动生效（generation=%s）。\n",generation);
        const char *engine=getenv("NX300M_SF_ENGINE_SYNC");
        return engine&&!strcmp(engine,"1")?76:0;
    }
    if (rc) {
        char failure[1200],log_path[1200];int fd=-1;FILE *block=NULL;
        if (snprintf(failure,sizeof failure,"%s/failure.log",job)<(int)sizeof failure) {
            fd=open(failure,O_WRONLY|O_CREAT|O_TRUNC|O_NOFOLLOW|O_CLOEXEC,0600);
            if (fd>=0) block=fdopen(fd,"w");
            if (fd>=0&&!block) close(fd);
        }
        FILE *out=block?block:stderr;
        fprintf(out,"NX_PREVIEW_FAILURE command=%s rc=%d pid=%ld start=%llu ram=%s\n",
                command,rc,(long)camera,started,job);
        sync_dump(out,error);sync_dump(out,json);
        fputs("NX_PREVIEW_FAILURE_END\n",out);
        if (block) {
            if (fclose(block)) block=NULL;
            sync_dump(stderr,failure);
        }
        if (snprintf(log_path,sizeof log_path,fixture?"/perf/fn-key.log":"%s/logs/fn-key.log",source)<(int)sizeof log_path) {
            const char *target=getenv("NX_FN_KEY_LOG");
            if (target&&!strcmp(target,log_path)) {
                int log_fd=sync_log_open(log_path);
                FILE *log=log_fd>=0?fdopen(log_fd,"a"):NULL;
                if (log_fd>=0&&!log) close(log_fd);
                int appended=0;
                if (log) {
                    if (block) sync_dump(log,failure);
                    else {
                        fprintf(log,"NX_PREVIEW_FAILURE command=%s rc=%d pid=%ld start=%llu ram=%s\n",
                                command,rc,(long)camera,started,job);
                        sync_dump(log,error);sync_dump(log,json);
                        fputs("NX_PREVIEW_FAILURE_END\n",log);
                    }
                    appended=fclose(log)==0;
                }
                if (appended) fputs("完整失败原因已保存到相机卡 logs/fn-key.log。\n",stderr);
                else fputs("失败原因仅保留 RAM failure.log。\n",stderr);
            }
        }
        fprintf(stderr,"SmartFilter preview: operation failed rc=%d; no automatic retry, RAM=%s\n",rc,job);
        return rc;
    }
    sync_echo(error,0);sync_echo(json,1);
    return 0;
}
static int sync_selection(const char *source,char *table,size_t table_size,
                          char *look,size_t look_size,unsigned *strength_out,
                          unsigned *generation_out) {
    char text[256],selected[512];
    unsigned generation,strength;int used=0;
    struct stat sel;
    if (lstat("/var/run/nx300m-lut-selection",&sel)<0) {
        if (errno==ENOENT) return 0;
        die("invalid current selection");
    }
    if (S_ISLNK(sel.st_mode)||!S_ISREG(sel.st_mode)||sel.st_uid!=geteuid()) {
        errno=EINVAL;die("invalid current selection");
    }
    if (read_line("/var/run/nx300m-lut-selection",text,sizeof text)!=1) {
        errno=EINVAL;die("invalid current selection");
    }
    if (sscanf(text,"%u %511s %u %n",&generation,selected,&strength,&used)!=3) {
        errno=EINVAL;die("invalid current selection");
    }
    for (char *p=text+used;*p;++p)
        if (*p!=' '&&*p!='\t'&&*p!='\r'&&*p!='\n') {errno=EINVAL;die("invalid current selection");}
    if (strength>100) {errno=EINVAL;die("strength must be 0..100");}
    size_t prefix=strlen(source);
    size_t selected_length=strlen(selected);
    if (selected_length<=prefix||strncmp(selected,source,prefix)||
        strncmp(selected+prefix,"/looks/",7)) {
        errno=EINVAL;die("selection belongs to another source");
    }
    const char *name=selected+prefix+7;
    size_t length=strlen(name);
    if (length<=12||strcmp(name+length-12,"/table.d4lut")) {
        errno=EINVAL;die("selection has no table");
    }
    length-=12;
    if (!length||length>=look_size) {errno=EINVAL;die("invalid look ID");}
    memcpy(look,name,length);look[length]=0;
    if (!sync_look(look)) {errno=EINVAL;die("invalid look ID");}
    if (strlen(selected)>=table_size) {errno=ENAMETOOLONG;die("sync table path");}
    strcpy(table,selected);
    *strength_out=strength;*generation_out=generation;
    return 1;
}
struct sync_env {
    const char *runtime,*job,*source,*source_id,*state,*guard;
    int fixture,diag,session;
    unsigned fps;
};
static void sync_stage(const char *name) {
    char buffer[64]="0",value[32]="0";
    int fd=open("/proc/uptime",O_RDONLY|O_CLOEXEC);
    if (fd>=0) {
        ssize_t n=read(fd,buffer,sizeof buffer-1);
        close(fd);
        if (n>0) {
            size_t used=0;buffer[n]=0;
            while (used<sizeof value-1&&buffer[used]&&buffer[used]!=' '&&buffer[used]!='\n') {
                value[used]=buffer[used];++used;
            }
            value[used]=0;
        }
    }
    fprintf(stderr,"SF_STAGE script=smartfilter-live-preview.sh stage=%s uptime=%s\n",name,value);
}
/* Shared preconditions for the two native sync entries. The card path keeps
 * its historical messages; the RAM path uses the wrapper's wording so a panel
 * or log reader sees the same rejection text as the shell it replaces. */
static void sync_begin(int argc,char **argv,struct sync_env *e,int ram_messages) {
    const char *fixture_text;
    char media_lock[1200];
    struct stat root,info;
    if (argc!=9) {errno=EINVAL;die("invalid sync arguments");}
    if (geteuid()) {errno=EPERM;die("root required");}
    e->runtime=argv[2];e->job=argv[3];e->source=argv[4];e->source_id=argv[5];
    e->state=argv[6];e->guard=argv[7];fixture_text=argv[8];
    if (e->runtime[0]!='/'||e->source[0]!='/'||e->state[0]!='/'||e->guard[0]!='/') {
        errno=EINVAL;die("sync absolute path");
    }
    if (!sync_prefix(e->job)||(strcmp(fixture_text,"0")&&strcmp(fixture_text,"1"))) {
        errno=EINVAL;die("sync arguments");
    }
    e->fixture=fixture_text[0]-'0';
    if (e->fixture?strcmp(e->source,"/perf"):strcmp(e->source,"/mnt/mmc/nx300m-mod")) {
        errno=EINVAL;die("sync source path");
    }
    unsetenv("LD_PRELOAD");unsetenv("LD_AUDIT");unsetenv("LD_LIBRARY_PATH");
    unsetenv("ENV");unsetenv("BASH_ENV");
    sync_ram_dir(e->runtime);sync_ram_dir(e->state);
    e->diag=sync_marker(e->runtime,"IPCS_OPEN_DIAGNOSTIC");
    e->session=sync_marker(e->runtime,"IPCS_SESSION_PREVIEW");
    if (e->session&&!e->diag) {errno=EINVAL;die("invalid Session preview marker");}
    if (lstat(e->source,&root)||!S_ISDIR(root.st_mode)||S_ISLNK(root.st_mode)) {
        errno=EINVAL;die("sync source changed");
    }
    {
        unsigned long long dev=0,ino=0;char tail;
        if (sscanf(e->source_id,"%llu:%llu%c",&dev,&ino,&tail)!=2||
            root.st_dev!=(dev_t)dev||root.st_ino!=(ino_t)ino) {
            errno=EINVAL;die("source identity changed");
        }
    }
    if (!lstat(e->guard,&info)||errno!=ENOENT) {
        errno=EBUSY;die("上次操作未解决；保留 RAM 现场，禁止重武装");
    }
    sync_backend();
    if (snprintf(media_lock,sizeof media_lock,"%s/media-io.lock",e->state)>=(int)sizeof media_lock) {
        errno=ENAMETOOLONG;die("sync media lock path");
    }
    (void)sync_lock(media_lock,LOCK_SH,ram_messages?"media access is paused or draining":"sync lock");
    if (!lstat(e->state,&info)) {
        char paused[1200];
        if (snprintf(paused,sizeof paused,"%s/media-paused",e->state)<(int)sizeof paused&&!lstat(paused,&info)) {
            errno=EBUSY;die("media access is paused");
        }
    }
    (void)sync_lock("/tmp/nx300m-smartfilter-preview.lock",LOCK_EX,
                    ram_messages?"another preview operation is running":"sync lock");
    if (!lstat(e->guard,&info)||errno!=ENOENT) {
        errno=EBUSY;die("上次操作未解决；保留 RAM 现场，禁止重武装");
    }
    sync_backend();
    e->fps=sync_fps(e->source);
}
static int sync_mode(int argc,char **argv) {
    struct sync_env e;
    char table[512],look[64],strength_text[8],fps_text[8];
    char tool[1200],loader[1200],blob[1200],table_path[1200],json_path[1200],error_path[1200];
    char identity[1200],identity_text[128],ipcm[160],pid_text[32];
    unsigned strength=0,generation=0;pid_t camera;unsigned long long started;
    char *args[40];unsigned n=0;
    sync_begin(argc,argv,&e,0);
    table[0]=0;look[0]=0;
    int has_selection=sync_selection(e.source,table,sizeof table,look,sizeof look,&strength,&generation);
    snprintf(strength_text,sizeof strength_text,"%u",strength);
    snprintf(fps_text,sizeof fps_text,"%u",e.fps);
    sync_job(e.job);
    if (snprintf(tool,sizeof tool,"%s/bin/ram_asset_verify.arm",e.runtime)>=(int)sizeof tool) {
        errno=ENAMETOOLONG;die("sync tool path");
    }
    if (e.diag) {
        sync_asset(e.runtime,e.job,"ipcs-diagnostic/bin/smartfilter_loader.arm","loader.arm","500",tool);
        sync_asset(e.runtime,e.job,"ipcs-diagnostic/lib/smartfilter_ram.bin","blob.bin","400",tool);
    } else {
        sync_asset(e.runtime,e.job,"bin/smartfilter_loader.arm","loader.arm","500",tool);
        sync_asset(e.runtime,e.job,"lib/smartfilter_ram.bin","blob.bin","400",tool);
    }
    if (has_selection) sync_table(e.source,e.source_id,look,table,e.job);
    if (!camera_lookup(e.fixture,&camera,&started,NULL)) {
        errno=ESRCH;die("expected one live original camera process");
    }
    if (snprintf(ipcm,sizeof ipcm,"/var/run/nx300m-ipcm-preview-%ld.state",(long)camera)<(int)sizeof ipcm&&
        !access(ipcm,F_OK)) {errno=EBUSY;die("restore IPCM and restart camera before sync");}
    if (snprintf(loader,sizeof loader,"%s/loader.arm",e.job)>=(int)sizeof loader||
        snprintf(blob,sizeof blob,"%s/blob.bin",e.job)>=(int)sizeof blob||
        snprintf(table_path,sizeof table_path,"%s/table.d4lut",e.job)>=(int)sizeof table_path||
        snprintf(json_path,sizeof json_path,"%s/control.json",e.job)>=(int)sizeof json_path||
        snprintf(error_path,sizeof error_path,"%s/control.stderr",e.job)>=(int)sizeof error_path||
        snprintf(identity,sizeof identity,"%s/identity",e.job)>=(int)sizeof identity) {
        errno=ENAMETOOLONG;die("sync job path");
    }
    snprintf(identity_text,sizeof identity_text,"%ld %llu\n",(long)camera,started);
    publish(identity,identity_text);
    if (unlink(json_path)&&errno!=ENOENT) die("sync output unlink");
    if (unlink(error_path)&&errno!=ENOENT) die("sync error unlink");
    snprintf(pid_text,sizeof pid_text,"%ld",(long)camera);
    args[n++]=loader;args[n++]=has_selection?"hot-apply":"stock";args[n++]="--pid";args[n++]=pid_text;
    args[n++]="--blob";args[n++]=blob;
    if (has_selection) {
        args[n++]="--table";args[n++]=table_path;
        args[n++]="--look";args[n++]=look;args[n++]="--strength";args[n++]=strength_text;
    }
    args[n++]="--s2";args[n++]="--fps-limit";args[n++]=fps_text;
    args[n++]="--timing";args[n++]="0";
    if (e.diag) {args[n++]="--session";args[n++]=e.session?"1":"0";args[n++]="--calltrace";args[n++]="0";}
    if (e.fixture) args[n++]="--fixture";
    args[n]=NULL;
    {
        int rc=sync_run(loader,args,json_path,error_path,e.guard);
        return sync_result(rc,e.job,camera,started,e.source,e.fixture,"sync");
    }
}
/* HUD sync-ram: the engine already wrote the composed table, the look id and
 * the RAM selection. The wrapper used a fresh mktemp job and a BusyBox fork
 * for every check on every viewfinder step; this entry validates the same
 * three RAM files, keeps the same preview/media serialization, stages only
 * the loader and blob into a persistent private job, and hands the RAM table
 * straight to the loader. Errors keep the previous applied image: nothing here
 * writes the target until the loader's own hot path commits a frame. */
#define NX_SYNC_RAM_TABLE "/var/run/nx300m-lut-preview-table.d4lut"
#define NX_SYNC_RAM_LOOK "/var/run/nx300m-lut-preview-look"
#define NX_SYNC_RAM_SELECTION "/var/run/nx300m-lut-preview-selection"
static void sync_ram_table(struct stat *before) {
    struct stat s;
    if (lstat(NX_SYNC_RAM_TABLE,&s)) {errno=EINVAL;die("HUD preview asset missing or linked");}
    if (S_ISLNK(s.st_mode)||!S_ISREG(s.st_mode)) {errno=EINVAL;die("HUD preview asset missing or linked");}
    if (s.st_uid!=geteuid()) {errno=EINVAL;die("HUD preview asset has a foreign owner");}
    if (s.st_size<0||(unsigned long long)s.st_size!=4380) {
        errno=EINVAL;die("HUD preview table size is invalid");
    }
    *before=s;
}
static void sync_ram_look(char *look,size_t size) {
    struct stat s;char text[256];ssize_t n;int fd;size_t length;
    if (lstat(NX_SYNC_RAM_LOOK,&s)) {errno=EINVAL;die("HUD preview asset missing or linked");}
    if (S_ISLNK(s.st_mode)||!S_ISREG(s.st_mode)) {errno=EINVAL;die("HUD preview asset missing or linked");}
    if (s.st_uid!=geteuid()) {errno=EINVAL;die("HUD preview asset has a foreign owner");}
    fd=open(NX_SYNC_RAM_LOOK,O_RDONLY|O_NOFOLLOW|O_CLOEXEC);
    if (fd<0) {errno=EINVAL;die("HUD preview asset missing or linked");}
    n=read(fd,text,sizeof text-1);close(fd);
    if (n<=0) {errno=EINVAL;die("invalid HUD preview look");}
    text[n]=0;length=(size_t)n;
    /* Same grammar as the wrapper: exactly one LF-terminated line, 1..63
     * chars of [a-z0-9_-], no second line and no path separator. */
    if (text[length-1]!='\n'||memchr(text,'\n',length-1)) {
        errno=EINVAL;die("invalid HUD preview look");
    }
    length--;
    if (length>=size) {errno=EINVAL;die("HUD preview look too long");}
    if (!length) {errno=EINVAL;die("invalid HUD preview look");}
    memcpy(look,text,length);look[length]=0;
    if (!sync_look(look)) {errno=EINVAL;die("invalid HUD preview look");}
}
static void sync_ram_selection(unsigned *strength_out) {
    struct stat s;char text[256];ssize_t n;int fd;char *p,*token[3];unsigned count=0,value=0;
    size_t length;
    if (lstat(NX_SYNC_RAM_SELECTION,&s)) {errno=EINVAL;die("invalid current selection");}
    if (S_ISLNK(s.st_mode)||!S_ISREG(s.st_mode)||s.st_uid!=geteuid()) {
        errno=EINVAL;die("invalid current selection");
    }
    fd=open(NX_SYNC_RAM_SELECTION,O_RDONLY|O_NOFOLLOW|O_CLOEXEC);
    if (fd<0) {errno=EINVAL;die("invalid current selection");}
    n=read(fd,text,sizeof text-1);close(fd);
    if (n<=0) {errno=EINVAL;die("invalid current selection");}
    /* A selection line never approaches the buffer; treating a full read as
     * malformed keeps a truncated field from passing as a shorter number. */
    if ((size_t)n>=sizeof text-1) {errno=EINVAL;die("invalid current selection");}
    text[n]=0;
    /* read -r generation selected strength extra: three whitespace-separated
     * fields, and nothing but whitespace after the third. */
    p=text;
    for (;;) {
        while (*p==' '||*p=='\t'||*p=='\r'||*p=='\n') ++p;
        if (!*p) break;
        if (count==3) {errno=EINVAL;die("unexpected selection fields");}
        token[count++]=p;
        while (*p&&*p!=' '&&*p!='\t'&&*p!='\r'&&*p!='\n') ++p;
        if (*p) *p++=0;
    }
    if (count!=3) {errno=EINVAL;die("invalid current selection");}
    if (strcmp(token[1],NX_SYNC_RAM_TABLE)) {
        errno=EINVAL;die("HUD preview selection does not point at the RAM table");
    }
    length=strlen(token[2]);
    if (!length||length>3) {errno=EINVAL;die("strength must be 0..100");}
    for (size_t i=0;i<length;++i) {
        if (token[2][i]<'0'||token[2][i]>'9') {errno=EINVAL;die("strength must be 0..100");}
        value=value*10U+(unsigned)(token[2][i]-'0');
    }
    if (value>100) {errno=EINVAL;die("strength must be 0..100");}
    *strength_out=value;
}
static int sync_ram_mode(int argc,char **argv) {
    struct sync_env e;struct stat before,after;
    char look[64],strength_text[8],fps_text[8];
    char tool[1200],loader[1200],blob[1200],json_path[1200],error_path[1200],failure_path[1200];
    char identity[1200],identity_text[128],pid_text[32];
    unsigned strength=0;pid_t camera;unsigned long long started;char *args[40];unsigned n=0;
    sync_stage("preamble");
    sync_begin(argc,argv,&e,1);
    if (!camera_lookup(e.fixture,&camera,&started,NULL)) {
        errno=ESRCH;die("expected one live original camera process");
    }
    sync_stage("identity");
    sync_ram_table(&before);
    sync_ram_look(look,sizeof look);
    sync_ram_selection(&strength);
    snprintf(strength_text,sizeof strength_text,"%u",strength);
    snprintf(fps_text,sizeof fps_text,"%u",e.fps);
    sync_job(e.job);
    if (snprintf(tool,sizeof tool,"%s/bin/ram_asset_verify.arm",e.runtime)>=(int)sizeof tool) {
        errno=ENAMETOOLONG;die("sync tool path");
    }
    if (e.diag) {
        sync_asset(e.runtime,e.job,"ipcs-diagnostic/bin/smartfilter_loader.arm","loader.arm","500",tool);
        sync_asset(e.runtime,e.job,"ipcs-diagnostic/lib/smartfilter_ram.bin","blob.bin","400",tool);
    } else {
        sync_asset(e.runtime,e.job,"bin/smartfilter_loader.arm","loader.arm","500",tool);
        sync_asset(e.runtime,e.job,"lib/smartfilter_ram.bin","blob.bin","400",tool);
    }
    sync_stage("job-ready");
    /* Proving the RAM table did not change between validation and staging is
     * the same-generation guard: a newer engine publish aborts this request
     * before the loader can mix it with the older look/strength. */
    if (lstat(NX_SYNC_RAM_TABLE,&after)||after.st_dev!=before.st_dev||
        after.st_ino!=before.st_ino||after.st_size!=before.st_size||
        after.st_mtime!=before.st_mtime) {
        errno=EAGAIN;die("RAM table changed while preparing LUT");
    }
    sync_stage("table-ready");
    if (snprintf(loader,sizeof loader,"%s/loader.arm",e.job)>=(int)sizeof loader||
        snprintf(blob,sizeof blob,"%s/blob.bin",e.job)>=(int)sizeof blob||
        snprintf(json_path,sizeof json_path,"%s/control.json",e.job)>=(int)sizeof json_path||
        snprintf(error_path,sizeof error_path,"%s/control.stderr",e.job)>=(int)sizeof error_path||
        snprintf(failure_path,sizeof failure_path,"%s/failure.log",e.job)>=(int)sizeof failure_path||
        snprintf(identity,sizeof identity,"%s/identity",e.job)>=(int)sizeof identity) {
        errno=ENAMETOOLONG;die("sync job path");
    }
    snprintf(identity_text,sizeof identity_text,"%ld %llu\n",(long)camera,started);
    publish(identity,identity_text);
    if (unlink(json_path)&&errno!=ENOENT) die("sync output unlink");
    if (unlink(error_path)&&errno!=ENOENT) die("sync error unlink");
    /* The persistent job replaces the wrapper's per-call mktemp; clear last
     * call's failure summary so a fresh success cannot leave a stale reason. */
    if (unlink(failure_path)&&errno!=ENOENT) die("sync failure unlink");
    snprintf(pid_text,sizeof pid_text,"%ld",(long)camera);
    args[n++]=loader;args[n++]="hot-apply";args[n++]="--mailbox-only";args[n++]="--pid";args[n++]=pid_text;
    args[n++]="--blob";args[n++]=blob;args[n++]="--table";args[n++]=(char *)NX_SYNC_RAM_TABLE;
    args[n++]="--look";args[n++]=look;args[n++]="--strength";args[n++]=strength_text;
    args[n++]="--s2";args[n++]="--fps-limit";args[n++]=fps_text;
    args[n++]="--timing";args[n++]="0";
    if (e.diag) {args[n++]="--session";args[n++]=e.session?"1":"0";args[n++]="--calltrace";args[n++]="0";}
    if (e.fixture) args[n++]="--fixture";
    args[n]=NULL;
    {
        int rc=sync_run(loader,args,json_path,error_path,e.guard);
        sync_stage("launcher");
        int result=sync_result(rc,e.job,camera,started,e.source,e.fixture,"sync-ram");
        sync_stage("output");
        return result;
    }
}

static int prepare(const char *source,const char *id,const char *nonce) {
    struct nx_sfm_context media; struct nx_sfm_identity expected;
    char actual[100],name[100],tail; int fd=-1,changed=0;
    nx_sfm_init(&media,launcher_media_stat);
    if(!nonce_ok(nonce)) { nx_sfm_logic(&media,"destination","invalid_nonce"); goto failed; }
    if(sscanf(id,"%llu:%llu%c",&expected.device,&expected.inode,&tail)!=2) {
        nx_sfm_logic(&media,"media_identity","invalid_source_identity"); goto failed;
    }
    snprintf(actual,sizeof actual,"%llu:%llu",expected.device,expected.inode);
    if(strcmp(id,actual)) { nx_sfm_logic(&media,"media_identity","invalid_source_identity"); goto failed; }
    if(!nx_sfm_open(&media,source,NX_SF_FIXTURE_SOURCE,1,&expected,launcher_media_stat)) goto failed;
    snprintf(name,sizeof name,"sf-probe-%s.ndjson",nonce);
    fd=openat(media.logs,name,O_WRONLY|O_CREAT|O_EXCL|O_NOFOLLOW|O_CLOEXEC,0600);
    if(fd<0) { nx_sfm_system(&media,"destination","openat"); goto failed; }
    changed=1;
    if(!nx_sfm_target(&media,fd)) goto failed;
    if(media.t.meta.nlink!=1) { nx_sfm_logic(&media,"destination","link_count_mismatch"); goto failed; }
    if(media.t.meta.size) { nx_sfm_logic(&media,"destination","destination_not_empty"); goto failed; }
    if(!media.fat_exception&&(media.t.meta.mode&077)) { nx_sfm_logic(&media,"destination","unsafe_permissions"); goto failed; }
    printf("%s%s/%s %llu:%llu\n",source,media.production?"/logs":"",name,media.t.meta.device,media.t.meta.inode);
    close(fd); nx_sfm_close(&media); return 0;
failed:
    fputs("{\"command\":\"probe-prepare\",\"status\":\"prepare_failed\",\"snapshot_created\":false,\"persisted\":false,\"error_stage\":",stdout);
    prepare_quote(stdout,media.stage); fputs(",\"error_operation\":",stdout); prepare_quote(stdout,media.operation);
    fputs(",\"error_reason\":",stdout); prepare_quote(stdout,media.reason);
    fprintf(stdout,",\"error_errno\":%d,\"error_errno_valid\":%s,\"error_errno_text\":",media.error_errno,media.error_errno_valid?"true":"false");
    prepare_quote(stdout,media.error_errno_valid?strerror(media.error_errno):"not a system call error");
    fprintf(stdout,",\"write_attempted\":false,\"destination_may_have_changed\":%s,\"destination_bytes_verified\":false",changed?"true":"false");
    nx_sfm_fields(stdout,&media); fputs("}\n",stdout);
    fprintf(stderr,"sf-probe-launcher: stage=%s op=%s reason=%s errno=%d valid=%s text=",media.stage,media.operation,media.reason,media.error_errno,media.error_errno_valid?"true":"false");
    prepare_quote(stderr,media.error_errno_valid?strerror(media.error_errno):"not a system call error"); fputc('\n',stderr);
    if(fd>=0) close(fd);
    nx_sfm_close(&media); return 1;
}
int main(int argc,char **argv) {
    umask(077);
    if(argc==2&&!strcmp(argv[1],"--camera-identity"))return camera_identity(0);
    if(argc==3&&!strcmp(argv[1],"--camera-identity")&&!strcmp(argv[2],"--fixture"))return camera_identity(1);
    if (argc==9 && !strcmp(argv[1],"--launch")) return launch(argc,argv);
    if (argc==4 && !strcmp(argv[1],"--ready")) return ready(argv[2],argv[3]);
    if (argc>=7 && !strcmp(argv[1],"--run")) return run(argc,argv);
    if (argc==9 && !strcmp(argv[1],"--sync")) return sync_mode(argc,argv);
    if (argc==9 && !strcmp(argv[1],"--sync-ram")) return sync_ram_mode(argc,argv);
    if (argc==5 && !strcmp(argv[1],"--prepare")) return prepare(argv[2],argv[3],argv[4]);
    errno=EINVAL; die("invalid launcher arguments"); return 64;
}
