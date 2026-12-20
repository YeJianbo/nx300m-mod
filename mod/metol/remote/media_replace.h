#ifndef NX_MEDIA_REPLACE_H
#define NX_MEDIA_REPLACE_H
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/file.h>
#include <unistd.h>

/* Caller resolves an existing file inside media_root. A unique same-directory
 * temporary avoids following a predictable .tmp symlink and keeps rename atomic.
 * No failure before rename may change the original file. */
static int nx_media_replace(const char *path,const void *data,size_t length) {
    struct stat original;
    if (!length || length>120U*1024U*1024U) { errno=EINVAL;return -1; }
    if (stat(path,&original)) return -1;
    if (!S_ISREG(original.st_mode)) { errno=EINVAL;return -1; }
    char temporary[PATH_MAX];
    int n=snprintf(temporary,sizeof temporary,"%s.upload-XXXXXX",path);
    if (n<0 || n>=(int)sizeof temporary) { errno=ENAMETOOLONG;return -1; }
    int fd=mkstemp(temporary);
    if (fd<0) return -1;
    int error=0;
    if (fchmod(fd,original.st_mode&0777)) error=errno;
    const unsigned char *cursor=data;
    size_t remaining=length;
    while (!error && remaining) {
        ssize_t written=write(fd,cursor,remaining);
        if (written<0 && errno==EINTR) continue;
        if (written<=0) { error=written<0?errno:EIO;break; }
        cursor+=written;remaining-=(size_t)written;
    }
    if (!error && fsync(fd)) error=errno;
    if (close(fd) && !error) error=errno;
    if (!error && rename(temporary,path)) error=errno;
    if (error) { unlink(temporary);errno=error;return -1; }
    return 0;
}

/* Streaming copy for the original backup and restore: never truncate either
 * source or destination until a complete independent copy has been flushed.
 * may_proceed (when given) is consulted immediately before every path-based
 * operation -- temp creation, rename onto the destination, and unlink of the
 * temp on failure -- so a card swap mid-copy cannot make those operations
 * land on the new card. It cannot make the check and the syscall atomic:
 * a swap in the window between a passing check and the rename is the
 * caller's documented boundary. File-descriptor writes stay pinned to the
 * mount that was open at copy start either way. */
static int nx_media_copy_guarded(const char *source,const char *destination,
                                 int (*may_proceed)(void *),void *may_context) {
    int input=open(source,O_RDONLY|O_NOFOLLOW);
    if (input<0) return -1;
    struct stat before,after;
    if (fstat(input,&before) || !S_ISREG(before.st_mode) || before.st_size<=0 || before.st_size>120*1024*1024) {
        close(input);errno=EINVAL;return -1;
    }
    if (may_proceed && !may_proceed(may_context)) { close(input);errno=ESTALE;return -1; }
    char temporary[PATH_MAX];
    int n=snprintf(temporary,sizeof temporary,"%s.copy-XXXXXX",destination);
    if (n<0 || n>=(int)sizeof temporary) { close(input);errno=ENAMETOOLONG;return -1; }
    int output=mkstemp(temporary);
    if (output<0) { int error=errno;close(input);errno=error;return -1; }
    int error=0;off_t total=0;
    if (fchmod(output,before.st_mode&0777)) error=errno;
    unsigned char bytes[16384];
    while (!error) {
        ssize_t count=read(input,bytes,sizeof bytes);
        if (count<0 && errno==EINTR) continue;
        if (count<0) { error=errno;break; }
        if (!count) break;
        total+=count;
        if (total>before.st_size) { error=ESTALE;break; }
        ssize_t offset=0;
        while (offset<count) {
            ssize_t wrote=write(output,bytes+offset,(size_t)(count-offset));
            if (wrote<0 && errno==EINTR) continue;
            if (wrote<=0) { error=wrote<0?errno:EIO;break; }
            offset+=wrote;
        }
    }
    if (!error && (fstat(input,&after) || total!=before.st_size ||
            after.st_size!=before.st_size || after.st_mtime!=before.st_mtime || after.st_ctime!=before.st_ctime)) error=ESTALE;
    if (close(input) && !error) error=errno;
    if (!error && fsync(output)) error=errno;
    if (close(output) && !error) error=errno;
    if (!error && may_proceed && !may_proceed(may_context)) error=ESTALE;
    if (!error && rename(temporary,destination)) error=errno;
    if (error) {
        /* After a card swap the temp path resolves on the new card: never
         * unlink a same-named file there just because it shares the name. */
        if (!may_proceed || may_proceed(may_context)) unlink(temporary);
        errno=error;return -1;
    }
    return 0;
}
static int nx_media_copy(const char *source,const char *destination) {
    return nx_media_copy_guarded(source,destination,NULL,NULL);
}

/* --- dirfd-pinned variants (card-bound writes) -----------------------------
 * The caller pins the photo's parent directory with an fd proved against
 * its card token (see remote.c). Every entry operation below resolves its
 * leaf inside that pinned directory (openat/renameat/unlinkat, plus
 * openat+fstat where a stat is needed -- the stock libc exports no public
 * fstatat64), so a card swap after the last token check can only ever act
 * on the pinned -- old -- directory: it cannot rename onto, unlink, or
 * create a same-named entry on the new card. The stock ARM libc (2.13)
 * provides openat/renameat/unlinkat; where a syscall is unavailable the
 * operation simply fails and the caller refuses the bound request.
 * A rename that commits inside the pinned old directory in the
 * check-to-rename window is reported by the caller, which re-proves the
 * token after the copy and fails honestly instead of confirming a commit
 * on a card it can no longer see. */
/* Create a uniquely named temp leaf inside dir_fd: prefix+suffix+12 random
 * chars, O_EXCL so a collision retries instead of following a leaf.
 * Randomness comes from /dev/urandom; without it the helper refuses
 * rather than weakening to a predictable name. Mode is applied with
 * fchmod before the fd is handed out. */
static int nx_media_temp_open_at(int dir_fd,const char *prefix_leaf,const char *suffix,
                                 int mode,char *leaf_out,size_t leaf_capacity) {
    static const char alphabet[]="abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789";
    if (dir_fd<0 || !prefix_leaf || !*prefix_leaf || !suffix || !leaf_out) { errno=EINVAL;return -1; }
    size_t prefix_len=strlen(prefix_leaf),suffix_len=strlen(suffix);
    if (prefix_len+suffix_len+12+1>leaf_capacity) { errno=ENAMETOOLONG;return -1; }
    int random_fd=open("/dev/urandom",O_RDONLY|O_NOFOLLOW|O_CLOEXEC);
    if (random_fd<0) return -1;
    memcpy(leaf_out,prefix_leaf,prefix_len);
    memcpy(leaf_out+prefix_len,suffix,suffix_len);
    int result=-1;
    for (int attempt=0;attempt<128 && result<0;attempt++) {
        unsigned char bytes[12];size_t got=0;
        while (got<sizeof bytes) {
            ssize_t count=read(random_fd,bytes+got,sizeof bytes-got);
            if (count<0 && errno==EINTR) continue;
            if (count<=0) { if (!attempt && got==0) errno=EIO; break; }
            got+=(size_t)count;
        }
        if (got<sizeof bytes) break;
        for (size_t i=0;i<sizeof bytes;i++)
            leaf_out[prefix_len+suffix_len+i]=alphabet[bytes[i]%(sizeof alphabet-1)];
        leaf_out[prefix_len+suffix_len+sizeof bytes]=0;
        int fd=openat(dir_fd,leaf_out,O_RDWR|O_CREAT|O_EXCL|O_NOFOLLOW|O_CLOEXEC,0600);
        if (fd>=0) {
            if (fchmod(fd,mode&0777)) {
                int error=errno;close(fd);unlinkat(dir_fd,leaf_out,0);errno=error;
            } else result=fd;
        } else if (errno!=EEXIST) break;
    }
    int error=errno;
    close(random_fd);
    if (result<0) { errno=error?error:EEXIST;return -1; }
    return result;
}
/* Dirfd streaming copy, mirroring nx_media_copy_guarded (same callback
 * points: before temp creation, before rename, before error unlink),
 * but with every path-based operation pinned to dir_fd. */
static int nx_media_copy_dir_guarded(int dir_fd,const char *source_leaf,const char *destination_leaf,
                                     int (*may_proceed)(void *),void *may_context) {
    if (dir_fd<0 || !source_leaf || !destination_leaf) { errno=EINVAL;return -1; }
    int input=openat(dir_fd,source_leaf,O_RDONLY|O_NOFOLLOW|O_CLOEXEC);
    if (input<0) return -1;
    struct stat before,after;
    if (fstat(input,&before) || !S_ISREG(before.st_mode) || before.st_size<=0 || before.st_size>120*1024*1024) {
        close(input);errno=EINVAL;return -1;
    }
    if (may_proceed && !may_proceed(may_context)) { close(input);errno=ESTALE;return -1; }
    char temp_leaf[PATH_MAX];
    int output=nx_media_temp_open_at(dir_fd,destination_leaf,".copy-",before.st_mode&0777,
                                     temp_leaf,sizeof temp_leaf);
    if (output<0) { int error=errno;close(input);errno=error;return -1; }
    int error=0;off_t total=0;
    unsigned char bytes[16384];
    while (!error) {
        ssize_t count=read(input,bytes,sizeof bytes);
        if (count<0 && errno==EINTR) continue;
        if (count<0) { error=errno;break; }
        if (!count) break;
        total+=count;
        if (total>before.st_size) { error=ESTALE;break; }
        ssize_t offset=0;
        while (offset<count) {
            ssize_t wrote=write(output,bytes+offset,(size_t)(count-offset));
            if (wrote<0 && errno==EINTR) continue;
            if (wrote<=0) { error=wrote<0?errno:EIO;break; }
            offset+=wrote;
        }
    }
    if (!error && (fstat(input,&after) || total!=before.st_size ||
            after.st_size!=before.st_size || after.st_mtime!=before.st_mtime || after.st_ctime!=before.st_ctime)) error=ESTALE;
    if (close(input) && !error) error=errno;
    if (!error && fsync(output)) error=errno;
    if (close(output) && !error) error=errno;
    if (!error && may_proceed && !may_proceed(may_context)) error=ESTALE;
    if (!error && renameat(dir_fd,temp_leaf,dir_fd,destination_leaf)) error=errno;
    if (error) {
        /* Gated by the same callback as the path variant: a refused temp is
         * left on the pinned old directory rather than unlinked blindly.
         * unlinkat could never reach the new card's entry either way. */
        if (!may_proceed || may_proceed(may_context)) unlinkat(dir_fd,temp_leaf,0);
        errno=error;return -1;
    }
    return 0;
}
static int nx_media_backup_available_at(int dir_fd,const char *backup_leaf) {
    struct stat state;
    if (dir_fd<0 || !backup_leaf) { errno=EINVAL;return -1; }
    int fd=openat(dir_fd,backup_leaf,O_RDONLY|O_NOFOLLOW|O_CLOEXEC);
    if (fd<0) return errno==ENOENT?0:-1;
    int failed=fstat(fd,&state)!=0;
    int error=errno;
    close(fd);
    if (failed) { errno=error;return -1; }
    if (!S_ISREG(state.st_mode) || state.st_size<=0) { errno=EINVAL;return -1; }
    return 1;
}

static int nx_media_backup_path(const char *path,char *backup,size_t capacity) {
    const char *leaf=strrchr(path,'/');
    if (!leaf || !leaf[1]) { errno=EINVAL;return -1; }
    int n=snprintf(backup,capacity,"%.*s/.%s.nxoriginal",(int)(leaf-path),path,leaf+1);
    if (n<0 || (size_t)n>=capacity) { errno=ENAMETOOLONG;return -1; }
    return 0;
}
static int nx_media_backup_available(const char *backup) {
    struct stat state;
    if (lstat(backup,&state)) return errno==ENOENT?0:-1;
    if (!S_ISREG(state.st_mode) || state.st_size<=0) { errno=EINVAL;return -1; }
    return 1;
}
/* Called while holding the upload lock. Existing completed backups are kept. */
static int nx_media_preserve_original(const char *path,const char *backup) {
    int available=nx_media_backup_available(backup);
    if (available<0 || (!available && nx_media_copy(path,backup))) return -1;
    char parent[PATH_MAX];
    const char *slash=strrchr(backup,'/');
    if (!slash || (size_t)(slash-backup)>=sizeof parent) { errno=EINVAL;return -1; }
    memcpy(parent,backup,(size_t)(slash-backup));parent[slash-backup]=0;
    int fd=open(parent,O_RDONLY|O_DIRECTORY);
    if (fd<0) return -1;
    int error=fsync(fd)?errno:0;
    if (close(fd) && !error) error=errno;
    if (error) { errno=error;return -1; }
    return 0;
}
static int nx_media_edit_lock(const char *root) {
    char path[PATH_MAX];
    int n=snprintf(path,sizeof path,"%s/.nx300m-edit.lock",root);
    if (n<0 || n>=(int)sizeof path) { errno=ENAMETOOLONG;return -1; }
    int fd=open(path,O_RDWR|O_CREAT|O_NOFOLLOW,0600);
    if (fd<0) return -1;
    if (flock(fd,LOCK_EX|LOCK_NB)) { int error=errno;close(fd);errno=error;return -1; }
    return fd;
}
/* Same lock, opened relative to a pinned media-root directory fd so the
 * lock file itself can neither be created nor opened on a swapped card. */
static int nx_media_edit_lock_at(int root_fd) {
    if (root_fd<0) { errno=EINVAL;return -1; }
    int fd=openat(root_fd,".nx300m-edit.lock",O_RDWR|O_CREAT|O_NOFOLLOW|O_CLOEXEC,0600);
    if (fd<0) return -1;
    if (flock(fd,LOCK_EX|LOCK_NB)) { int error=errno;close(fd);errno=error;return -1; }
    return fd;
}
#endif
