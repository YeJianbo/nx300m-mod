/* Atomic text persistence for card-side small state files.
 * Same-directory temp -> full write -> fsync/close -> rename -> fsync dir.
 * Returns 1 saved, 0 failed with the old file untouched, -1 published but
 * directory durability unconfirmed (the old content is NOT restored). */
#ifndef NX_ATOMIC_WRITE_H
#define NX_ATOMIC_WRITE_H
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/types.h>
static inline int nx_atomic_text_write(const char *directory,const char *name,const char *text,size_t length) {
    char final_file[768],temp[768];
    int final_n=snprintf(final_file,sizeof final_file,"%s/%s",directory,name);
    if(final_n<0||final_n>=(int)sizeof final_file)return 0;
    int fd=-1,attempt;
    for(attempt=0;attempt<4&&fd<0;attempt++) {
        int temp_n=snprintf(temp,sizeof temp,"%s/.%s.nx-new-%ld-%d",directory,name,(long)getpid(),attempt);
        if(temp_n<0||temp_n>=(int)sizeof temp)return 0;
        fd=open(temp,O_WRONLY|O_CREAT|O_EXCL|O_NOFOLLOW|O_CLOEXEC,0600);
        if(fd<0&&(errno!=EEXIST&&errno!=EINTR))return 0;
    }
    if(fd<0)return 0;
    int ok=1;size_t written=0;
    while(ok&&written<length) {
        ssize_t n=write(fd,text+written,length-written);
        if(n>0)written+=(size_t)n;
        else if(n<0&&errno==EINTR)continue;
        else ok=0;
    }
    if(ok&&fsync(fd))ok=0;
    if(close(fd)&&ok)ok=0;
    if(!ok){unlink(temp);return 0;}
    if(rename(temp,final_file)){unlink(temp);return 0;}
    /* After rename the new content is live. A failed directory sync leaves it
     * published but not durable; report that instead of claiming a rollback. */
    int dir=open(directory,O_RDONLY|O_DIRECTORY|O_CLOEXEC);
    if(dir<0)return -1;
    int confirmed=!fsync(dir);
    if(close(dir)&&confirmed)return -1;
    return confirmed?1:-1;
}
/* Card filesystem variant: the camera's exFAT driver corrupts a directory
 * when rename() replaces an existing name, so an existing regular target is
 * unlinked before the fully written temp file is renamed into its place. */
static inline int nx_atomic_text_write_card(const char *directory,const char *name,const char *text,size_t length) {
    char final_file[768],temp[768];
    int final_n=snprintf(final_file,sizeof final_file,"%s/%s",directory,name);
    if(final_n<0||final_n>=(int)sizeof final_file)return 0;
    struct stat target;
    if(!lstat(final_file,&target)&&!S_ISREG(target.st_mode))return 0;
    int fd=-1,attempt;
    for(attempt=0;attempt<4&&fd<0;attempt++) {
        int temp_n=snprintf(temp,sizeof temp,"%s/.%s.nx-new-%ld-%d",directory,name,(long)getpid(),attempt);
        if(temp_n<0||temp_n>=(int)sizeof temp)return 0;
        fd=open(temp,O_WRONLY|O_CREAT|O_EXCL|O_NOFOLLOW|O_CLOEXEC,0600);
        if(fd<0&&(errno!=EEXIST&&errno!=EINTR))return 0;
    }
    if(fd<0)return 0;
    int ok=1;size_t written=0;
    while(ok&&written<length) {
        ssize_t n=write(fd,text+written,length-written);
        if(n>0)written+=(size_t)n;
        else if(n<0&&errno==EINTR)continue;
        else ok=0;
    }
    if(ok&&fsync(fd))ok=0;
    if(close(fd)&&ok)ok=0;
    if(!ok){unlink(temp);return 0;}
    if(unlink(final_file)&&errno!=ENOENT){unlink(temp);return 0;}
    if(rename(temp,final_file)){unlink(temp);return 0;}
    int dir=open(directory,O_RDONLY|O_DIRECTORY|O_CLOEXEC);
    if(dir<0)return -1;
    int confirmed=!fsync(dir);
    if(close(dir)&&confirmed)return -1;
    return confirmed?1:-1;
}
/* Rewrite an already-existing regular card file in place: no unlink, no
 * rename, so this path creates, removes and replaces no directory entry.
 * A missing target stays with nx_atomic_text_write_card, whose rename
 * lands on an absent name. The fresh fd starts at offset 0; bytes go in
 * before the shrink-to-fit truncate, so after a power cut the new text's
 * first newline-terminated line is already complete when the new value
 * is shorter, and a cut during the write leaves content the caller's
 * strict reader rejects. Only for values whose readers fail safe on
 * torn content. Returns 1 saved, -1 written but fsync unconfirmed,
 * 0 failed or absent. */
static inline int nx_text_write_card_existing(const char *directory,const char *name,const char *text,size_t length) {
    char final_file[768];
    int final_n=snprintf(final_file,sizeof final_file,"%s/%s",directory,name);
    if(final_n<0||final_n>=(int)sizeof final_file)return 0;
    struct stat target;
    if(lstat(final_file,&target)||!S_ISREG(target.st_mode))return 0;
    int fd=open(final_file,O_WRONLY|O_NOFOLLOW|O_NONBLOCK|O_CLOEXEC);
    if(fd<0)return 0;
    struct stat st;
    if(fstat(fd,&st)||!S_ISREG(st.st_mode)){close(fd);return 0;}
    int ok=1;size_t written=0;
    while(ok&&written<length) {
        ssize_t n=write(fd,text+written,length-written);
        if(n>0)written+=(size_t)n;
        else if(n<0&&errno==EINTR)continue;
        else ok=0;
    }
    if(ok&&st.st_size>(off_t)length&&ftruncate(fd,(off_t)length))ok=0;
    int durable=ok&&!fsync(fd);
    if(close(fd))ok=0;
    return ok?(durable?1:-1):0;
}
#endif
