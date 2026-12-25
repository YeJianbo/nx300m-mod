#ifndef NX_MEDIA_REPLACE_H
#define NX_MEDIA_REPLACE_H
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/file.h>
#include <unistd.h>

/* Publish without ever renaming over an existing directory entry. The card's
 * exFAT driver corrupts a directory when rename() replaces an existing name,
 * so an existing target is first moved to a dedicated recoverable
 * intermediate ".nxmod-txn-old.<leaf>"; the completed temp is then renamed
 * onto the now-absent target. The intermediate is kept until the caller has
 * confirmed the commit (token/durability) and removes it via finalize; if
 * interrupted, locked recovery moves it back when the target disappeared, or
 * removes it as a stale committed old copy when the target exists. */
static int nx_media_leaf_valid(const char *leaf) {
    return leaf && *leaf && !strchr(leaf,'/') && strcmp(leaf,".") && strcmp(leaf,"..");
}
#define NX_MEDIA_TXN_PREFIX ".nxmod-txn-old."
static int nx_media_leaf_is_jpeg(const char *leaf) {
    if (!nx_media_leaf_valid(leaf) || leaf[0]=='.') return 0;
    const char *dot=strrchr(leaf,'.');
    return dot && (!strcasecmp(dot,".jpg") || !strcasecmp(dot,".jpeg"));
}
static int nx_media_leaf_is_backup(const char *leaf) {
    if (!nx_media_leaf_valid(leaf) || leaf[0]!='.') return 0;
    const size_t suffix_len=sizeof ".nxoriginal"-1;
    size_t length=strlen(leaf);
    if (length<=suffix_len+1 || strcmp(leaf+length-suffix_len,".nxoriginal")) return 0;
    char inner[PATH_MAX];
    size_t inner_len=length-1-suffix_len;
    if (inner_len>=sizeof inner) return 0;
    memcpy(inner,leaf+1,inner_len);inner[inner_len]=0;
    return nx_media_leaf_is_jpeg(inner);
}
static int nx_media_owned_target_leaf(const char *leaf) {
    return nx_media_leaf_is_jpeg(leaf) || nx_media_leaf_is_backup(leaf);
}
static int nx_media_old_leaf_name(const char *destination_leaf,char *old_leaf,size_t capacity) {
    int n=snprintf(old_leaf,capacity,NX_MEDIA_TXN_PREFIX "%s",destination_leaf);
    if (n<0 || (size_t)n>=capacity) { errno=ENAMETOOLONG;return -1; }
    return 0;
}
static int nx_media_is_transaction_name(const char *name) {
    const size_t prefix_len=sizeof NX_MEDIA_TXN_PREFIX-1;
    return name && !strncmp(name,NX_MEDIA_TXN_PREFIX,prefix_len) &&
        nx_media_owned_target_leaf(name+prefix_len);
}
/* 1 regular leaf, 0 absent, -1 other/error (symlink, directory, I/O). */
static int nx_media_stat_leaf_at(int dir_fd,const char *leaf) {
    int fd=openat(dir_fd,leaf,O_RDONLY|O_NOFOLLOW|O_CLOEXEC|O_NONBLOCK);
    if (fd<0) return errno==ENOENT?0:-1;
    struct stat st;
    int failed=fstat(fd,&st)!=0;
    int error=errno;
    close(fd);
    if (failed) { errno=error;return -1; }
    if (!S_ISREG(st.st_mode)) { errno=EINVAL;return -1; }
    return 1;
}
static int nx_media_recover_leaf_at(int dir_fd,const char *destination_leaf) {
    if (dir_fd<0 || !nx_media_owned_target_leaf(destination_leaf)) { errno=EINVAL;return -1; }
    char old_leaf[PATH_MAX];
    if (nx_media_old_leaf_name(destination_leaf,old_leaf,sizeof old_leaf)) return -1;
    int old_state=nx_media_stat_leaf_at(dir_fd,old_leaf);
    if (old_state==0) return 0;
    if (old_state<0) return -1;
    int dest_state=nx_media_stat_leaf_at(dir_fd,destination_leaf);
    if (dest_state<0) return -1;
    if (dest_state==1) {
        /* Target committed already: the intermediate is a stale old copy. */
        if (unlinkat(dir_fd,old_leaf,0) && errno!=ENOENT) return -1;
        return 1;
    }
    if (nx_media_stat_leaf_at(dir_fd,destination_leaf)!=0) { errno=EEXIST;return -1; }
    if (renameat(dir_fd,old_leaf,dir_fd,destination_leaf)) return -1;
    return 2;
}
static int nx_media_finalize_dir(int dir_fd,const char *destination_leaf) {
    if (dir_fd<0 || !nx_media_leaf_valid(destination_leaf)) { errno=EINVAL;return -1; }
    char old_leaf[PATH_MAX];
    if (nx_media_old_leaf_name(destination_leaf,old_leaf,sizeof old_leaf)) return -1;
    if (unlinkat(dir_fd,old_leaf,0) && errno!=ENOENT) return -1;
    return 0;
}
/* Publish temp_leaf -> destination_leaf inside the (optionally pinned) dir.
 * may_proceed is consulted once before any mutation; the pinned caller has
 * already proved the card token and its dirfd keeps all operations on that
 * mount. On success the previous target, if any, stays as
 * ".nxmod-txn-old.<leaf>" until the caller finalizes it. Returns 0 committed, -1 not committed
 * (the original target is restored where possible). */
static int nx_media_publish_dir_guarded(int dir_fd,const char *temp_leaf,const char *destination_leaf,
                                        int (*may_proceed)(void *),void *may_context) {
    if (dir_fd<0 || !nx_media_leaf_valid(temp_leaf) || !nx_media_leaf_valid(destination_leaf)) {
        errno=EINVAL;return -1;
    }
    char old_leaf[PATH_MAX];
    if (nx_media_old_leaf_name(destination_leaf,old_leaf,sizeof old_leaf)) return -1;
    if (may_proceed && !may_proceed(may_context)) { errno=ESTALE;return -1; }
    if (nx_media_recover_leaf_at(dir_fd,destination_leaf)<0) return -1;
    int dest_state=nx_media_stat_leaf_at(dir_fd,destination_leaf);
    if (dest_state<0) return -1;
    int moved=0;
    if (dest_state==1) {
        if (nx_media_stat_leaf_at(dir_fd,old_leaf)!=0) { errno=EEXIST;return -1; }
        /* Non-overwriting move: old_leaf was verified absent above. */
        if (renameat(dir_fd,destination_leaf,dir_fd,old_leaf)) return -1;
        moved=1;
    }
    /* Never rename the new temp onto an existing name. */
    int dest_check=nx_media_stat_leaf_at(dir_fd,destination_leaf);
    if (dest_check!=0) {
        int error=dest_check==1?EEXIST:(errno?errno:EEXIST);
        errno=error;return -1;
    }
    if (renameat(dir_fd,temp_leaf,dir_fd,destination_leaf)) {
        int error=errno;
        if (moved && nx_media_stat_leaf_at(dir_fd,destination_leaf)==0 &&
            renameat(dir_fd,old_leaf,dir_fd,destination_leaf)==0) fsync(dir_fd);
        errno=error;return -1;
    }
    return 0;
}
static int nx_media_publish_path_guarded(const char *temp_path,const char *destination_path,
                                         int (*may_proceed)(void *),void *may_context) {
    const char *temp_leaf=strrchr(temp_path,'/');
    const char *dest_leaf=strrchr(destination_path,'/');
    if (!temp_leaf || !dest_leaf || !temp_leaf[1] || !dest_leaf[1]) { errno=EINVAL;return -1; }
    size_t parent_len=(size_t)(dest_leaf-destination_path);
    if ((size_t)(temp_leaf-temp_path)!=parent_len ||
        memcmp(temp_path,destination_path,parent_len)) { errno=EINVAL;return -1; }
    char parent[PATH_MAX];
    if (!parent_len || parent_len>=sizeof parent) { errno=EINVAL;return -1; }
    memcpy(parent,destination_path,parent_len);parent[parent_len]=0;
    int dir_fd=open(parent,O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC);
    if (dir_fd<0) return -1;
    int result=nx_media_publish_dir_guarded(dir_fd,temp_leaf+1,dest_leaf+1,may_proceed,may_context);
    int error=errno;
    close(dir_fd);
    errno=error;
    return result;
}
static int nx_media_fsync_parent_path(const char *path) {
    const char *leaf=strrchr(path,'/');
    if (!leaf) { errno=EINVAL;return -1; }
    size_t parent_len=(size_t)(leaf-path);
    char parent[PATH_MAX];
    if (!parent_len || parent_len>=sizeof parent) { errno=EINVAL;return -1; }
    memcpy(parent,path,parent_len);parent[parent_len]=0;
    int dir_fd=open(parent,O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC);
    if (dir_fd<0) return -1;
    int failed=fsync(dir_fd)!=0;
    int error=errno;
    if (close(dir_fd)&&!failed) { failed=1;error=errno; }
    if (failed) errno=error;
    return failed?-1:0;
}
static int nx_media_finalize_path(const char *destination_path) {
    const char *leaf=strrchr(destination_path,'/');
    if (!leaf || !leaf[1]) { errno=EINVAL;return -1; }
    size_t parent_len=(size_t)(leaf-destination_path);
    char parent[PATH_MAX];
    if (!parent_len || parent_len>=sizeof parent) { errno=EINVAL;return -1; }
    memcpy(parent,destination_path,parent_len);parent[parent_len]=0;
    int dir_fd=open(parent,O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC);
    if (dir_fd<0) return -1;
    int result=nx_media_finalize_dir(dir_fd,leaf+1);
    int error=errno;
    close(dir_fd);
    errno=error;
    return result;
}
/* Recover only dedicated publish transactions found in the pinned directory
 * while the caller holds the album edit lock. Names are our exact marker
 * prefix plus a JPEG photo leaf or its existing .nxoriginal backup leaf;
 * any other entry is left untouched. Returns how many markers were processed. */
static int nx_media_recover_dir_transactions(int dir_fd) {
    if (dir_fd<0) { errno=EINVAL;return -1; }
    int scan=openat(dir_fd,".",O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC);
    if (scan<0) return -1;
    DIR *directory=fdopendir(scan);
    if (!directory) { close(scan);return -1; }
    char **targets=NULL;size_t count=0,capacity=0;
    struct dirent *entry;
    const size_t prefix_len=sizeof NX_MEDIA_TXN_PREFIX-1;
    while ((entry=readdir(directory))) {
        if (strncmp(entry->d_name,NX_MEDIA_TXN_PREFIX,prefix_len)) continue;
        const char *target=entry->d_name+prefix_len;
        if (!nx_media_owned_target_leaf(target)) continue;
        if (count==capacity) {
            size_t next=capacity?capacity*2:4;
            char **grown=(char **)realloc(targets,next*sizeof *targets);
            if (!grown) break;
            targets=grown;capacity=next;
        }
        size_t length=strlen(target);
        char *copy=(char *)malloc(length+1);
        if (!copy) break;
        memcpy(copy,target,length+1);
        targets[count++]=copy;
    }
    closedir(directory);
    int recovered=0;
    for (size_t i=0;i<count;i++) {
        if (nx_media_recover_leaf_at(dir_fd,targets[i])>=0) recovered++;
        free(targets[i]);
    }
    free(targets);
    if (recovered) fsync(dir_fd);
    return recovered;
}

/* Caller resolves an existing file inside media_root. A unique same-directory
 * temporary avoids following a predictable .tmp symlink and keeps rename atomic.
 * No failure before publish may change the original file. */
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
    if (!error && nx_media_publish_path_guarded(temporary,path,NULL,NULL)) error=errno;
    if (error) { unlink(temporary);errno=error;return -1; }
    if (!nx_media_fsync_parent_path(path)) nx_media_finalize_path(path);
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
    int input=open(source,O_RDONLY|O_NOFOLLOW|O_NONBLOCK);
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
    if (!error && nx_media_publish_path_guarded(temporary,destination,may_proceed,may_context))
        error=errno;
    if (error) {
        if (!may_proceed || may_proceed(may_context)) unlink(temporary);
        errno=error;return -1;
    }
    if (!nx_media_fsync_parent_path(destination)) nx_media_finalize_path(destination);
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
 * points: before temp creation and before publish; error-path unlink is
 * gated the same way), but with every path-based operation pinned to dir_fd. */
static int nx_media_copy_dir_guarded(int dir_fd,const char *source_leaf,const char *destination_leaf,
                                     int (*may_proceed)(void *),void *may_context) {
    if (dir_fd<0 || !source_leaf || !destination_leaf) { errno=EINVAL;return -1; }
    int input=openat(dir_fd,source_leaf,O_RDONLY|O_NOFOLLOW|O_CLOEXEC|O_NONBLOCK);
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
    if (!error && nx_media_publish_dir_guarded(dir_fd,temp_leaf,destination_leaf,may_proceed,may_context))
        error=errno;
    if (error) {
        /* Gated by the same callback as the path variant: a refused temp is
         * left on the pinned old directory rather than unlinked blindly.
         * unlinkat could never reach the new card's entry either way. */
        if (!may_proceed || may_proceed(may_context)) unlinkat(dir_fd,temp_leaf,0);
        errno=error;return -1;
    }
    if (!fsync(dir_fd)) nx_media_finalize_dir(dir_fd,destination_leaf);
    return 0;
}
static int nx_media_backup_available_at(int dir_fd,const char *backup_leaf) {
    struct stat state;
    if (dir_fd<0 || !backup_leaf) { errno=EINVAL;return -1; }
    int fd=openat(dir_fd,backup_leaf,O_RDONLY|O_NOFOLLOW|O_CLOEXEC|O_NONBLOCK);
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
