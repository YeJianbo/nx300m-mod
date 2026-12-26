#ifndef NX_PERF_TUNING_H
#define NX_PERF_TUNING_H
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/* Only loaders and process startup read this file. Never include in a RAM blob. */
struct nx_perf_tuning {
    unsigned lut_steady_poll, lut_throttle_ms, lut_sd_check_sec, lut_status_periodic;
    unsigned capture_settle_ms, va_static_ms, va_dynamic_ms;
    unsigned ondemand_poll_ms, remote_housekeeping_ms;
};

static inline void nx_perf_load(struct nx_perf_tuning *t,const char *root) {
    *t=(struct nx_perf_tuning){0,500,5,0,120,300,400,500,250};
    if(!root || root[0]!='/') return;
    char path[1024],buf[4097];
    int len=snprintf(path,sizeof path,"%s/.state/perf-tuning.conf",root);
    if(len<0 || (size_t)len>=sizeof path) return;
    int fd=open(path,O_RDONLY|O_NONBLOCK|O_NOFOLLOW|O_CLOEXEC);
    if(fd<0) return;
#ifdef __arm__
    extern int __fxstat64(int,int,struct stat64 *);
    struct stat64 st;
    int valid=!__fxstat64(3,fd,&st)&&S_ISREG(st.st_mode);
#else
    struct stat st;
    int valid=!fstat(fd,&st)&&S_ISREG(st.st_mode);
#endif
    size_t used=0;
    while(valid && used<sizeof buf) {
        ssize_t n=read(fd,buf+used,sizeof buf-used);
        if(n<0) valid=0;
        if(n<=0) break;
        used+=(size_t)n;
    }
    close(fd);
    if(!valid || used==sizeof buf || memchr(buf,0,used)) return;
    buf[used]=0;
    struct option_range {const char *name; unsigned *value,lo,hi;} opts[]={
#define NX_PERF_KEY(k,l,h) {#k,&t->k,l,h}
        NX_PERF_KEY(lut_steady_poll,0,1),NX_PERF_KEY(lut_throttle_ms,100,5000),
        NX_PERF_KEY(lut_sd_check_sec,0,60),NX_PERF_KEY(lut_status_periodic,0,1),
        NX_PERF_KEY(capture_settle_ms,20,1000),NX_PERF_KEY(va_static_ms,150,2000),
        NX_PERF_KEY(va_dynamic_ms,150,1000),NX_PERF_KEY(ondemand_poll_ms,200,2000),
        NX_PERF_KEY(remote_housekeeping_ms,100,1000)
#undef NX_PERF_KEY
    };
    char *next=buf;
    while(next) {
        char *line=next;
        next=strchr(line,'\n');
        if(next) *next++=0;
        char *p=strchr(line,'#');
        if(p) *p=0;
        line+=strspn(line," \t");
        p=line+strcspn(line," \t=");
        size_t key=(size_t)(p-line);
        p+=strspn(p," \t");
        if(*p!='=') continue;
        ++p;
        p+=strspn(p," \t");
        int neg=*p=='-';
        if(neg || *p=='+') ++p;
        if(*p<'0'||*p>'9') continue;
        unsigned v=0;
        while(*p>='0'&&*p<='9') {
            if(v<10000) v=v*10+(unsigned)(*p-'0');
            ++p;
        }
        if(p[strspn(p," \t\r")]) continue;
        for(unsigned i=0;i<sizeof opts/sizeof opts[0];++i) {
            struct option_range *o=&opts[i];
            if(strlen(o->name)!=key || memcmp(o->name,line,key)) continue;
            if(o->value==&t->capture_settle_ms && !v) v=120;
            *o->value=neg||v<o->lo?o->lo:v>o->hi?o->hi:v;
            break;
        }
    }
}
#endif
