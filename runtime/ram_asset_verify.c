/* Finite RAM staging check and private control-job copy with byte readback. */
#define _GNU_SOURCE
#define _LARGEFILE64_SOURCE
#include <errno.h>
#include <dirent.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/vfs.h>
#include <unistd.h>

extern int __fxstat64(int, int, struct stat64 *);
static unsigned char source_bytes[32768], staged_bytes[32768];

static int regular(int fd) {
    struct stat64 st;
    return fd >= 0 && !__fxstat64(3, fd, &st) && S_ISREG(st.st_mode);
}
static ssize_t block(int fd, unsigned char *bytes) {
    size_t used = 0;
    while (used < sizeof source_bytes) {
        ssize_t n = read(fd, bytes + used, sizeof source_bytes - used);
        if (n < 0) { if (errno == EINTR) continue; return -1; }
        if (!n) break;
        used += (size_t)n;
    }
    return (ssize_t)used;
}
static int equal_fds(int a, int b) {
    for (;;) {
        ssize_t n=block(a,source_bytes),m=block(b,staged_bytes);
        if (n<0 || n!=m || (n && memcmp(source_bytes,staged_bytes,(size_t)n))) return 0;
        if (!n) return 1;
    }
}
static int same(int source, int staged, const char *name) {
    int a = openat(source, name, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    int b = openat(staged, name, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    int ok = regular(a) && regular(b) && equal_fds(a,b);
    if (a >= 0) close(a);
    if (b >= 0) close(b);
    if (!ok) fprintf(stderr, "RAM asset mismatch, missing or linked: %s\n", name);
    return ok;
}
static int relative(const char *name) {
    if (!*name || *name == '/') return 0;
    const char *part = name;
    for (const char *p = name;; p++) {
        if (!*p || *p == '/') {
            size_t n = (size_t)(p - part);
            if (!n || (n == 1 && part[0] == '.') || (n == 2 && part[0] == '.' && part[1] == '.')) return 0;
            if (!*p) return 1;
            part = p + 1;
        } else if (!((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') ||
                     (*p >= '0' && *p <= '9') || *p == '_' || *p == '-' || *p == '.')) return 0;
    }
}
static int copy_file(int source,int staged,const char *from,const char *to,mode_t mode,
                     int size_checked,unsigned long long expected,int verify_now) {
    int a=openat(source,from,O_RDONLY|O_NOFOLLOW|O_NONBLOCK|O_CLOEXEC),b=-1;
    int ok=regular(a),created=0;
    struct stat64 info;
    if (ok && size_checked) ok=!__fxstat64(3,a,&info) && info.st_size>=0 &&
        (unsigned long long)info.st_size==expected;
    if (ok) {
        b=openat(staged,to,O_RDWR|O_CREAT|O_EXCL|O_NOFOLLOW|O_CLOEXEC,0600);
        created=b>=0;ok=regular(b);
    }
    while (ok) {
        ssize_t n=block(a,source_bytes);
        if (n<0) {ok=0;break;}
        if (!n) break;
        ssize_t used=0;
        while (used<n) {
            ssize_t wrote=write(b,source_bytes+used,(size_t)(n-used));
            if (wrote<0 && errno==EINTR) continue;
            if (wrote<=0) {ok=0;break;}
            used+=wrote;
        }
    }
    if (a>=0) close(a);
    /* Private jobs read back immediately. Boot staging reopens both paths
     * in a complete second pass after the last asset has been copied. */
    a=-1;
    if (ok && verify_now) {
        a=openat(source,from,O_RDONLY|O_NOFOLLOW|O_NONBLOCK|O_CLOEXEC);
        ok=regular(a) && lseek64(b,0,SEEK_SET)==0 && equal_fds(a,b);
    }
    if (ok && size_checked) ok=!__fxstat64(3,b,&info) && info.st_size>=0 &&
        (unsigned long long)info.st_size==expected;
    if (ok) ok=fchmod(b,mode)==0;
    if (a>=0) close(a);
    if (b>=0 && close(b)) ok=0;
    if (!ok) {
        /* O_EXCL owns only a newly created destination. Preserve any existing
         * regular file or link that caused creation to be refused. */
        if (created) unlinkat(staged,to,0);
        fprintf(stderr,"RAM control copy rejected: %s -> %s\n",from,to);
    }
    return ok;
}
static int copy_files(int argc,char **argv) {
    /* --copy SOURCE DEST (MODE SIZE|any SOURCE_NAME DEST_NAME)... */
    if (argc<8 || (argc-4)%4 || argv[2][0]!='/' || argv[3][0]!='/') return 64;
    int source=open(argv[2],O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC);
    int staged=open(argv[3],O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC);
    struct statfs fs;
    if (source<0 || staged<0 || fstatfs(staged,&fs) ||
        ((unsigned long)fs.f_type!=0x01021994UL && (unsigned long)fs.f_type!=0x858458f6UL)) return 1;
    int ok=1;
    for (int i=4;ok && i<argc;i+=4) {
        mode_t mode=0;
        if (!strcmp(argv[i],"400")) mode=0400;
        else if (!strcmp(argv[i],"500")) mode=0500;
        else if (!strcmp(argv[i],"700")) mode=0700;
        else {ok=0;break;}
        const char *size=argv[i+1];unsigned long long expected=0;
        int size_checked=strcmp(size,"any")!=0;
        if (size_checked) {
            if (!*size) {ok=0;break;}
            for (;*size;size++) {
                if (*size<'0' || *size>'9' || expected>(~0ULL-(unsigned)(*size-'0'))/10) {ok=0;break;}
                expected=expected*10+(unsigned)(*size-'0');
            }
        }
        if (ok) ok=relative(argv[i+2]) && relative(argv[i+3]) &&
            copy_file(source,staged,argv[i+2],argv[i+3],mode,size_checked,expected,1);
    }
    close(source);close(staged);
    return ok?0:1;
}
static int stage_asset(int source,int staged,char *name,size_t length) {
    /* The shell already copied and compared the bootstrap executable and
     * the manifest. Neither may be overwritten by the running verifier. */
    if (!strcmp(name,"bin/ram_asset_verify.arm")) return 1;
    if (!strcmp(name,"runtime-files.list")) {
        int fd=openat(staged,name,O_RDONLY|O_NOFOLLOW|O_NONBLOCK|O_CLOEXEC);
        int ok=regular(fd) && fchmod(fd,0400)==0;
        if (fd>=0) close(fd);
        return ok;
    }
    int dir=staged;
    char *leaf=name,*slash;
    mode_t mode=(!strncmp(name,"bin/",4) || !strncmp(name,"fn-panel/bin/",13) ||
                 (length>=3 && !strcmp(name+length-3,".sh")))?0500:0400;
    while ((slash=strchr(leaf,'/'))) {
        *slash=0;
        int child=openat(dir,leaf,O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC);
        if (child<0 && errno==ENOENT && mkdirat(dir,leaf,0700)==0)
            child=openat(dir,leaf,O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC);
        *slash='/';
        if (dir!=staged) close(dir);
        if (child<0) return 0;
        dir=child;
        leaf=slash+1;
    }
    int ok=copy_file(source,dir,name,leaf,mode,0,0,0);
    if (dir!=staged) close(dir);
    return ok;
}
static int service_shell(const char *pid,const char *source) {
    char path[PATH_MAX],targets[3][PATH_MAX];
    const char *names[]={"mfw-services.sh","start.sh","service.sh"};
    for (unsigned i=0;i<3;i++)
        if (snprintf(targets[i],sizeof targets[i],"%s/%s",source,names[i])>=(int)sizeof targets[i]) return -1;
    snprintf(path,sizeof path,"/proc/%s/cmdline",pid);
    FILE *stream=fopen(path,"r");
    if (!stream) return 0; /* A process may have exited during the scan. */
    char *arg=NULL;size_t capacity=0;int found=0;
    while (getdelim(&arg,&capacity,0,stream)>=0) {
        for (unsigned i=0;i<3;i++) if (!strcmp(arg,targets[i])) found=1;
        if (found) break;
    }
    free(arg);fclose(stream);
    return found;
}
static int parse_ull(const char *text,unsigned long long *value) {
    /* Manual parse: the stock libc headers redirect strtoull to an
     * __isoc23 symbol that libc-2.13 does not provide. */
    unsigned long long parsed=0;
    if (!text || !*text) return 0;
    for (;*text;text++) {
        unsigned digit;
        if (*text<'0' || *text>'9') return 0;
        digit=(unsigned)(*text-'0');
        if (parsed>(~0ULL-digit)/10) return 0;
        parsed=parsed*10+digit;
    }
    *value=parsed;
    return 1;
}
static int parse_dev_ino(const char *text,unsigned long long *dev,unsigned long long *ino) {
    const char *colon=strchr(text,':');
    char head[32];
    size_t length;
    if (!colon) return 0;
    length=(size_t)(colon-text);
    if (!length || length>=sizeof head) return 0;
    memcpy(head,text,length);
    head[length]=0;
    return parse_ull(head,dev) && parse_ull(colon+1,ino);
}
static int read_text(const char *path,char *buffer,size_t capacity) {
    int fd=open(path,O_RDONLY|O_NOFOLLOW|O_CLOEXEC);
    size_t used=0;
    if (fd<0) return -1;
    while (used+1<capacity) {
        ssize_t n=read(fd,buffer+used,capacity-1-used);
        if (n<0) { if (errno==EINTR) continue; close(fd); return -1; }
        if (!n) break;
        used+=(size_t)n;
    }
    close(fd);
    buffer[used]=0;
    return (int)used;
}
static void trim_eol(char *text) {
    size_t length=strlen(text);
    while (length && (text[length-1]=='\n' || text[length-1]=='\r')) text[--length]=0;
}
static int parse_stat_line(const char *text,unsigned long long *start,
                           unsigned long long *ppid,int *state) {
    /* Fields after comm start at state (field 3); starttime is field 22. */
    const char *rest=strrchr(text,')');
    char fields[1024],*save=NULL,*token;
    size_t length;
    int index;
    if (!rest || rest[1]!=' ') return 0;
    length=strlen(rest+2);
    if (length>=sizeof fields) return 0;
    memcpy(fields,rest+2,length+1);
    token=strtok_r(fields," ",&save);
    if (!token) return 0;
    *state=(unsigned char)token[0];
    token=strtok_r(NULL," ",&save);
    if (!token || !parse_ull(token,ppid)) return 0;
    for (index=2;index<20;index++) {
        token=strtok_r(NULL," ",&save);
        if (!token) return 0;
        if (index==19 && !parse_ull(token,start)) return 0;
    }
    return 1;
}
struct expected_process {
    unsigned long long pid,start,dev,ino;
    const char *exe;
    int active,boot_matches;
};
struct process_candidate {
    unsigned long long pid,ppid,start;
    char comm[64];
    int state,identity,verified;
};
static int probe_process(unsigned long long pid,const struct expected_process *expected,
                         struct process_candidate *candidate) {
    char path[PATH_MAX],buffer[1024],exe[PATH_MAX];
    struct stat64 info;
    unsigned long long start,ppid;
    ssize_t size;
    int fd,ok,state;
    memset(candidate,0,sizeof *candidate);
    candidate->pid=pid;
    snprintf(path,sizeof path,"/proc/%llu/comm",pid);
    if (read_text(path,candidate->comm,sizeof candidate->comm)<0) return 0;
    trim_eol(candidate->comm);
    snprintf(path,sizeof path,"/proc/%llu/stat",pid);
    if (read_text(path,buffer,sizeof buffer)<0 ||
        !parse_stat_line(buffer,&candidate->start,&candidate->ppid,&candidate->state)) return 0;
    if (!expected->active || !expected->boot_matches || candidate->state=='Z') return 1;
    snprintf(path,sizeof path,"/proc/%llu/exe",pid);
    size=readlink(path,exe,sizeof exe-1);
    if (size<0 || size==(ssize_t)sizeof exe-1) return 1;
    exe[size]=0;
    /* The shell gate required the live exe path to equal REMOTE exactly;
     * a deleted or renamed executable is not this generation. */
    if (strcmp(exe,expected->exe)) return 1;
    fd=open(path,O_RDONLY|O_CLOEXEC);
    ok=fd>=0 && !__fxstat64(3,fd,&info) && S_ISREG(info.st_mode);
    if (fd>=0) close(fd);
    if (!ok || (unsigned long long)info.st_dev!=expected->dev ||
        (unsigned long long)info.st_ino!=expected->ino) return 1;
    if (kill((pid_t)pid,0)) return 1;
    /* Re-read identity after the exe checks: a recycled pid or reparenting
     * during the probe must not inherit the earlier candidate's checks. */
    snprintf(path,sizeof path,"/proc/%llu/stat",pid);
    if (read_text(path,buffer,sizeof buffer)<0 || !parse_stat_line(buffer,&start,&ppid,&state) ||
        start!=candidate->start || ppid!=candidate->ppid || state=='Z') return 1;
    candidate->identity=1;
    return 1;
}
static int process_scan(int argc,char **argv) {
    /* --process-scan SOURCE REC_PID REC_START REC_BOOT REC_EXE REC_EXE_ID
     * REC_PID 0 means no recorded owner: every remote candidate is reported
     * unverified. Verified candidates print "owned", the rest "remote". */
    struct expected_process expected;
    struct process_candidate *candidates=NULL;
    char boot[128];
    size_t count=0,capacity=0,i;
    int ok=1;
    DIR *proc;
    if (argc!=8 || argv[2][0]!='/') return 64;
    memset(&expected,0,sizeof expected);
    if (!parse_ull(argv[3],&expected.pid)) return 64;
    if (expected.pid) {
        if (!parse_ull(argv[4],&expected.start) || !argv[5][0] || argv[6][0]!='/' ||
            !parse_dev_ino(argv[7],&expected.dev,&expected.ino)) return 64;
        expected.exe=argv[6];
        expected.active=1;
        if (read_text("/proc/sys/kernel/random/boot_id",boot,sizeof boot)>=0) {
            trim_eol(boot);
            expected.boot_matches=!strcmp(boot,argv[5]);
        }
    }
    proc=opendir("/proc");
    if (!proc) return 1;
    for (;;) {
        errno=0;
        struct dirent *entry=readdir(proc);
        if (!entry) {if (errno) ok=0;break;}
        const char *pid=entry->d_name,*p=pid;
        for (;*p>='0' && *p<='9';p++) {}
        if (!*pid || *p) continue;
        char path[PATH_MAX],exe[PATH_MAX];
        snprintf(path,sizeof path,"/proc/%s/exe",pid);
        ssize_t size=readlink(path,exe,sizeof exe-1);
        if (size<0 || size==(ssize_t)sizeof exe-1) continue;
        exe[size]=0;
        const char *base=strrchr(exe,'/');
        if (!base) continue;
        base++;
        /* Do not filter by comm: tasks may rename themselves. Keep the old
         * executable and NUL-separated argv matching. Ownership (boot,
         * starttime, exe path and dev:inode, parent chain) is decided once
         * in this process for every candidate, without per-helper forks. */
        if (!strcmp(base,"nx-remote-controller.arm") || !strcmp(base,"nx-remote-controller.arm (deleted)")) {
            unsigned long long numeric;
            struct process_candidate candidate;
            if (!parse_ull(pid,&numeric)) continue;
            /* The exe already matched a remote candidate. If comm/stat
             * cannot be probed, keep the pid as an unverified candidate
             * instead of silently dropping a process that may still run. */
            if (!probe_process(numeric,&expected,&candidate)) {
                memset(&candidate,0,sizeof candidate);
                candidate.pid=numeric;
            }
            if (count==capacity) {
                size_t grown=capacity?capacity*2:16;
                struct process_candidate *grown_candidates=realloc(candidates,grown*sizeof *grown_candidates);
                if (!grown_candidates) {ok=0;break;}
                candidates=grown_candidates;
                capacity=grown;
            }
            candidates[count++]=candidate;
        } else if (!strcmp(base,"sh") || !strcmp(base,"bash") || !strcmp(base,"busybox")) {
            int old=service_shell(pid,argv[2]);
            if (old<0) {ok=0;break;}
            if (old) printf("shell %s\n",pid);
        }
    }
    closedir(proc);
    if (expected.active) {
        int main_verified=0;
        const char *helper_names[]={"nx-x11-worker","nx-custom-key","nx-wifi-key",
            "nx-menu-key","nx-usb-worker","nx-fn-srw","nx-rec-key"};
        unsigned helper;
        for (i=0;i<count;i++)
            if (candidates[i].pid==expected.pid && candidates[i].start==expected.start &&
                candidates[i].identity) {
                candidates[i].verified=1;
                main_verified=1;
            }
        if (main_verified) {
            /* Final recheck of the recorded main process, mirroring the
             * shell's last record_alive before helpers were accepted. */
            struct process_candidate again;
            if (!probe_process(expected.pid,&expected,&again) || !again.identity ||
                again.start!=expected.start)
                for (i=0;i<count;i++) candidates[i].verified=0;
        }
        main_verified=0;
        for (i=0;i<count;i++)
            if (candidates[i].pid==expected.pid && candidates[i].verified) main_verified=1;
        if (main_verified) {
            for (i=0;i<count;i++) {
                if (candidates[i].verified || !candidates[i].identity ||
                    candidates[i].ppid!=expected.pid) continue;
                for (helper=0;helper<sizeof helper_names/sizeof helper_names[0];helper++)
                    if (!strcmp(candidates[i].comm,helper_names[helper]))
                        candidates[i].verified=1;
            }
            for (i=0;i<count;i++) {
                struct process_candidate *parent=NULL;
                size_t j;
                if (candidates[i].verified || !candidates[i].identity ||
                    strcmp(candidates[i].comm,"nx-rec-bf")) continue;
                for (j=0;j<count;j++)
                    if (candidates[j].pid==candidates[i].ppid) parent=&candidates[j];
                if (parent && parent->pid!=expected.pid && parent->verified &&
                    parent->ppid==expected.pid && !strcmp(parent->comm,"nx-rec-key"))
                    candidates[i].verified=1;
            }
        }
    }
    for (i=0;i<count;i++)
        printf("%s %llu\n",candidates[i].verified?"owned":"remote",candidates[i].pid);
    free(candidates);
    return ok && !fflush(stdout) && !ferror(stdout)?0:1;
}
int main(int argc, char **argv) {
    if (argc>1 && !strcmp(argv[1],"--process-scan")) return process_scan(argc,argv);
    if (argc>1 && !strcmp(argv[1],"--copy")) return copy_files(argc,argv);
    int stage=argc>1 && !strcmp(argv[1],"--stage");
    if (stage) {argc--;argv++;}
    if (argc != 4 || argv[1][0] != '/' || argv[2][0] != '/' || argv[3][0] != '/') return 64;
    int source = open(argv[1], O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    int staged = open(argv[2], O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    int fd = open(argv[3], O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (source < 0 || staged < 0 || !regular(fd)) return 1;
    FILE *list = fdopen(fd, "r");
    if (!list) return 1;
    struct statfs fs;
    if (stage && (fstatfs(staged,&fs) ||
        ((unsigned long)fs.f_type!=0x01021994UL && (unsigned long)fs.f_type!=0x858458f6UL))) return 1;
    char name[PATH_MAX]; int ok = 1;
    for (int copying=stage;ok && copying>=0;copying--) {
        unsigned count=0;
        while (fgets(name, sizeof name, list)) {
            size_t length = strlen(name);
            if (!length || name[length-1] != '\n') { ok = 0; break; }
            name[--length] = 0;
            if (!relative(name) || !(copying ? stage_asset(source,staged,name,length)
                                             : same(source,staged,name))) { ok=0; break; }
            count++;
        }
        if (ferror(list) || !count || (copying && fseek(list,0,SEEK_SET))) ok=0;
    }
    fclose(list);
    if (ok) ok = same(source, staged, "runtime-files.list");
    close(source); close(staged);
    return ok ? 0 : 1;
}
