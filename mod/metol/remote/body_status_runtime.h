/* Body-status runtime (H04): cached shutter counters sampled by one
 * background prefman child at a time, plus manual-only temperature.
 *
 * Extracted from remote.c so the sampling state machine can be exercised
 * by a host fixture (see tools/probe_body_status.py for body_status.h
 * itself). The including translation unit must provide now_ms() before
 * this header (remote.c does; the host fixture defines its own).
 *
 * Rules that keep status polling cheap and honest:
 *  - Polls only ever serve the cache; a sample round starts at most once
 *    per NX_BODY_COUNTER_TTL_MS and runs fully asynchronously (fork +
 *    nonblocking pipe + waitpid in nx_body_poll), never blocking the
 *    caller's loop.
 *  - Starting a round first clears the previous counters to unknown:
 *    expired values are never served while a refresh is running, and a
 *    failed, partial or timed-out round leaves them unknown instead of
 *    resurrecting last round's numbers. A counter becomes valid only
 *    when the current round actually produced it.
 *  - Temperature is sampled only by nx_body_sample_temperature_bounded
 *    (explicit manual refresh), one bounded nonblocking read.
 * Nothing here writes device state. */
#ifndef NX_BODY_STATUS_RUNTIME_H
#define NX_BODY_STATUS_RUNTIME_H

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#include "body_status.h"

#ifndef NX_BODY_COUNTER_TTL_MS
#define NX_BODY_COUNTER_TTL_MS 120000LL
#endif
#ifndef NX_BODY_PREF_TASK_TIMEOUT_MS
#define NX_BODY_PREF_TASK_TIMEOUT_MS 10000LL
#endif

static const char *nx_body_prefman_binary = "/usr/bin/prefman";

static struct nx_body_status nx_body_cache;
static int nx_body_cache_ready;
static long long nx_body_counters_sampled_at;
static pid_t nx_body_pref_pid;
static int nx_body_pref_fd = -1;
static int nx_body_pref_fd_blocked;
static int nx_body_pref_killed;
static char nx_body_pref_out[4096];
static size_t nx_body_pref_used;
static long long nx_body_pref_started_at;

static void nx_body_cache_init(void) {
    if (!nx_body_cache_ready) { nx_body_status_init(&nx_body_cache);nx_body_cache_ready=1; }
}
static void nx_body_clear_counters(void) {
    nx_body_cache.shutter_count = -1;
    nx_body_cache.capture_release_count = -1;
    nx_body_cache.valid_mask &= ~(NX_BODY_VALID_SHUTTER_COUNT |
                                  NX_BODY_VALID_CAPTURE_RELEASE_COUNT);
}
/* True while a counter round is running in the background. */
static int nx_body_counters_pending(void) { return nx_body_pref_pid != 0; }

static int nx_body_pref_output_failed(const char *output) {
    return strcasestr(output,"failed") || strstr(output,"Semaphore open Fail") ||
        strstr(output,"pref_get_shm");
}
/* Runs one stock prefman lookup inside the sampler child and returns its
 * value, or -1 when the lookup failed for any reason (same rejection
 * rule as body_status_probe.c: failure text, missing value line, or a
 * nonzero exit keeps the counter unknown instead of trusting a 0). */
static long nx_body_prefman_once(int group,unsigned int offset) {
    char group_text[16],offset_text[32];
    snprintf(group_text,sizeof group_text,"%d",group);
    snprintf(offset_text,sizeof offset_text,"0x%x",offset);
    int pipefd[2];
    if (pipe(pipefd)) return -1;
    pid_t child=fork();
    if (child<0) { close(pipefd[0]);close(pipefd[1]);return -1; }
    if (!child) {
        signal(SIGINT,SIG_DFL);signal(SIGTERM,SIG_DFL);signal(SIGPIPE,SIG_DFL);
        close(pipefd[0]);
        dup2(pipefd[1],STDOUT_FILENO);dup2(pipefd[1],STDERR_FILENO);
        close(pipefd[1]);
        execl(nx_body_prefman_binary,"prefman","get",group_text,offset_text,"l",(char *)NULL);
        _exit(127);
    }
    close(pipefd[1]);
    char output[2048];size_t used=0;ssize_t got;
    while ((got=read(pipefd[0],output+used,sizeof output-1-used))>0) {
        used+=(size_t)got;
        if (used>=sizeof output-1) break;
    }
    close(pipefd[0]);output[used]=0;
    int status=0;
    while (waitpid(child,&status,0)<0 && errno==EINTR) {}
    if (!WIFEXITED(status) || WEXITSTATUS(status)!=0) return -1;
    if (nx_body_pref_output_failed(output)) return -1;
    const char *line=strstr(output,"value = ");
    if (!line) return -1;
    char *end=NULL;errno=0;
    long value=strtol(line+strlen("value = "),&end,10);
    if (errno || end==line+strlen("value = ")) return -1;
    return value;
}
/* Sampler child: closes inherited descriptors (keeping only the result
 * pipe), reads both counters, writes canonical "<group> <value>" lines
 * (-1 = unknown), then exits without returning into caller code. */
static void nx_body_pref_child(int out_fd) {
    /* Own process group so a timeout can retire this child together with
     * its prefman grandchildren instead of orphaning them. */
    setpgid(0,0);
    DIR *fds=opendir("/proc/self/fd");
    if (fds) {
        struct dirent *entry;int keep=dirfd(fds);
        while ((entry=readdir(fds))) {
            int fd=atoi(entry->d_name);
            if (fd>2 && fd!=keep && fd!=out_fd) close(fd);
        }
        closedir(fds);
    } else {
        long limit=sysconf(_SC_OPEN_MAX);
        for (int fd=3;fd<limit;fd++) if (fd!=out_fd) close(fd);
    }
    static const struct { int group;unsigned int offset; } targets[2]={
        {NX_BODY_PREF_GROUP_SYSTEM_RW,NX_BODY_SHUTTER_COUNT_OFFSET},
        {NX_BODY_PREF_GROUP_APPLICATION,NX_BODY_CAPTURE_RELEASE_OFFSET}};
    for (int i=0;i<2;i++) {
        long value=nx_body_prefman_once(targets[i].group,targets[i].offset);
        char line[64];
        int len=snprintf(line,sizeof line,"%d %ld\n",targets[i].group,value);
        if (len>0) { ssize_t ignored=write(out_fd,line,(size_t)len);(void)ignored; }
    }
    _exit(0);
}
/* Start a counter round when the cache is empty or expired. The previous
 * counters are cleared first, so neither a slow round nor a failed start
 * (pipe/fork) can serve expired numbers; the TTL stamp on failure only
 * throttles the next attempt. Never blocks. */
static void nx_body_pref_kick(void) {
    nx_body_cache_init();
    long long now=now_ms();
    if (nx_body_pref_pid) return;
    if (nx_body_counters_sampled_at &&
        now-nx_body_counters_sampled_at<NX_BODY_COUNTER_TTL_MS) return;
    nx_body_clear_counters();
    int pipefd[2];
    if (pipe(pipefd)) { nx_body_counters_sampled_at=now;return; }
    pid_t pid=fork();
    if (pid<0) { close(pipefd[0]);close(pipefd[1]);nx_body_counters_sampled_at=now;return; }
    if (!pid) { close(pipefd[0]);nx_body_pref_child(pipefd[1]);_exit(127); }
    close(pipefd[1]);
    nx_body_pref_pid=pid;nx_body_pref_fd=pipefd[0];nx_body_pref_killed=0;
    nx_body_pref_used=0;nx_body_pref_out[0]=0;nx_body_pref_started_at=now;
    /* A blocking result pipe must never be read from the event loop. If
     * O_NONBLOCK cannot be set, keep the task tracked (so poll can reap
     * and time it out) but never drain it; its partial output is dropped
     * and the counters stay unknown. */
    nx_body_pref_fd_blocked=fcntl(pipefd[0],F_SETFL,O_NONBLOCK)<0;
}
static void nx_body_pref_drain(void) {
    if (nx_body_pref_fd<0 || nx_body_pref_fd_blocked) return;
    for (;;) {
        ssize_t got=read(nx_body_pref_fd,nx_body_pref_out+nx_body_pref_used,
                         sizeof nx_body_pref_out-1-nx_body_pref_used);
        if (got>0) {
            nx_body_pref_used+=(size_t)got;nx_body_pref_out[nx_body_pref_used]=0;
            if (nx_body_pref_used>=sizeof nx_body_pref_out-1) break;
            continue;
        }
        if (got==0) { close(nx_body_pref_fd);nx_body_pref_fd=-1; }
        break;
    }
}
/* Finalize a reaped round: parse canonical lines, clear any counter this
 * round did not produce, and stamp the attempt so a broken prefman is
 * retried at TTL cadence rather than on every status poll. */
static void nx_body_pref_finish(void) {
    nx_body_pref_drain();
    if (nx_body_pref_fd>=0) { close(nx_body_pref_fd);nx_body_pref_fd=-1; }
    nx_body_pref_pid=0;nx_body_pref_fd_blocked=0;
    nx_body_cache_init();
    int seen3=0,seen1=0;
    char *save=NULL;
    for (char *line=strtok_r(nx_body_pref_out,"\n",&save);line;
         line=strtok_r(NULL,"\n",&save)) {
        int group=0;long value=-1;char extra=0;
        if (sscanf(line,"%d %ld %c",&group,&value,&extra)!=2) continue;
        if (group==NX_BODY_PREF_GROUP_SYSTEM_RW) {
            seen3=1;
            if (value>=0) { nx_body_cache.shutter_count=value;nx_body_cache.valid_mask|=NX_BODY_VALID_SHUTTER_COUNT; }
            else nx_body_cache.valid_mask&=~NX_BODY_VALID_SHUTTER_COUNT;
        } else if (group==NX_BODY_PREF_GROUP_APPLICATION) {
            seen1=1;
            if (value>=0) { nx_body_cache.capture_release_count=value;nx_body_cache.valid_mask|=NX_BODY_VALID_CAPTURE_RELEASE_COUNT; }
            else nx_body_cache.valid_mask&=~NX_BODY_VALID_CAPTURE_RELEASE_COUNT;
        }
    }
    if (!seen3) {
        nx_body_cache.shutter_count=-1;
        nx_body_cache.valid_mask&=~NX_BODY_VALID_SHUTTER_COUNT;
    }
    if (!seen1) {
        nx_body_cache.capture_release_count=-1;
        nx_body_cache.valid_mask&=~NX_BODY_VALID_CAPTURE_RELEASE_COUNT;
    }
    nx_body_counters_sampled_at=now_ms();
}
static void nx_body_poll(void) {
    if (!nx_body_pref_pid) return;
    nx_body_pref_drain();
    int status;pid_t result=waitpid(nx_body_pref_pid,&status,WNOHANG);
    if (result==nx_body_pref_pid) { nx_body_pref_finish();return; }
    if (result<0 && errno==ECHILD) {
        /* The child was already reaped elsewhere: its result can no
         * longer be trusted complete. Drop the pipe, keep the counters
         * unknown (cleared at kick), and stamp the attempt. */
        if (nx_body_pref_fd>=0) { close(nx_body_pref_fd);nx_body_pref_fd=-1; }
        nx_body_pref_pid=0;nx_body_pref_fd_blocked=0;
        nx_body_clear_counters();
        nx_body_counters_sampled_at=now_ms();
        return;
    }
    if (!nx_body_pref_killed &&
        now_ms()-nx_body_pref_started_at>NX_BODY_PREF_TASK_TIMEOUT_MS) {
        /* Retire the whole sampler group (child + prefman grandchildren)
         * once; the reap above then finalizes state through the same
         * completion path, keeping the loop nonblocking throughout. */
        nx_body_pref_killed=1;
        if (killpg(nx_body_pref_pid,SIGKILL)<0) kill(nx_body_pref_pid,SIGKILL);
    }
}
/* Manual temperature sampling only: one bounded, nonblocking thermister
 * read (poll caps any wait at 200 ms). A short or absent answer simply
 * leaves both temperatures unknown. */
static void nx_body_sample_temperature_bounded(void) {
    nx_body_cache_init();
    nx_body_cache.temperature_c=-1;nx_body_cache.dsp_temperature_c=-1;
    nx_body_cache.valid_mask&=~(NX_BODY_VALID_TEMPERATURE|NX_BODY_VALID_DSP_TEMPERATURE);
    int fd=open(NX_BODY_DEFAULT_THERMISTER_PATH,O_RDONLY|O_NONBLOCK|O_CLOEXEC);
    if (fd<0) return;
    struct pollfd pending={fd,POLLIN,0};
    if (poll(&pending,1,200)>0 && (pending.revents&POLLIN)) {
        unsigned char buffer[80];
        ssize_t got=read(fd,buffer,sizeof buffer);
        if (got==(ssize_t)sizeof buffer) {
            long sensor_c=-1,dsp_c=-1;
            unsigned int valid=nx_body_parse_thermister(buffer,sizeof buffer,&sensor_c,&dsp_c);
            if (valid&NX_BODY_VALID_TEMPERATURE) {
                nx_body_cache.temperature_c=sensor_c;
                nx_body_cache.valid_mask|=NX_BODY_VALID_TEMPERATURE;
            }
            if (valid&NX_BODY_VALID_DSP_TEMPERATURE) {
                nx_body_cache.dsp_temperature_c=dsp_c;
                nx_body_cache.valid_mask|=NX_BODY_VALID_DSP_TEMPERATURE;
            }
        }
    }
    close(fd);
}
static void nx_body_append_cached_number(char *dst,size_t cap,long long value,int valid) {
    if (valid) snprintf(dst,cap,"%lld",value);
    else snprintf(dst,cap,"null");
}

#endif
