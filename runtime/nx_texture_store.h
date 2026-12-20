#ifndef NX_TEXTURE_STORE_H
#define NX_TEXTURE_STORE_H
#include "nx_texture.h"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <unistd.h>
#include "../mod/metol/lut_tune.h"

/* A composed table gets a new directory name on every colour edit.
 * Texture settings belong to the underlying catalogue look. */
static inline int nx_tex_look(const char *root,const char *id,char key[64]) {
    if (!nx_tune_key_valid(id)) return 0;
    if (strncmp(id,"nx-tune-",8)) {
        strcpy(key,!strcmp(id,"off")?"identity":id);
        return 1;
    }
    char path[1024],body[256];
    int n=snprintf(path,sizeof path,"%s/looks/%s/tune.txt",root,id);
    if (n<0 || n>=(int)sizeof path) return 0;
    int fd=open(path,O_RDONLY|O_NOFOLLOW|O_NONBLOCK);
    if(fd<0)return 0;
    int got=(int)read(fd,body,sizeof body);
    close(fd);
    if(got<=0||got>=(int)sizeof body)return 0;
    body[got]=0;
    struct nx_lut_tune tune;
    return strlen(body)==(size_t)got && nx_tune_parse(body,key,&tune,NULL) &&
           nx_tune_key_valid(key) && strncmp(key,"nx-tune-",8);
}

/* One decimal word per look. A missing file is a look with no texture. */
static inline int nx_tex_read(const char *root,const char *look,unsigned *fx) {
    char path[1024],buf[8];
    *fx=0;
    if (!root || !*root || !look || !*look) return -1;
    if (!nx_tune_key_valid(look)) return -1;
    int n=snprintf(path,sizeof path,"%s/.state/texture-%s",root,look);
    if (n<0 || n>=(int)sizeof path) return -1;
    int fd=open(path,O_RDONLY|O_NOFOLLOW|O_NONBLOCK);
    if (fd<0) return errno==ENOENT?0:-1;
    int got=(int)read(fd,buf,sizeof buf);
    close(fd);
    if (got<2 || got>6 || buf[got-1]!='\n') return -1;
    unsigned v=0;
    for (int i=0;i<got-1;++i) {
        if (buf[i]<'0'||buf[i]>'9') return -1;
        v=v*10u+(unsigned)(buf[i]-'0');
    }
    if (!nx_tex_valid(v)) return -1;
    *fx=v;
    return 1;
}
#endif
