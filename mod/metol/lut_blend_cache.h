#ifndef NX_LUT_BLEND_CACHE_H
#define NX_LUT_BLEND_CACHE_H
#include <stdlib.h>
#include "lut_choice_store.h"
#include "lut_table_cache.h"
#include "factory_lut.h"
/* In-camera one-shot A/B blend (night task 2026-11-19, B-9³). Control events
 * only; the per-frame hot path in lut_ram_blob.c is unchanged and still mixes
 * exactly one table against the stock source with the existing strength
 * formula.
 *
 *   M(x) = (1 - t)·A(x) + t·B(x)      over the two direct 9³ 10-bit tables
 *   C(x) = M(factory(x))              factory first, then the blended look
 *
 * The composed variant published by the compiler is L(factory(x)); blending
 * the two composed tables equals blending the direct tables and composing,
 * so this cache only moves quantization to the final composed step. Output
 * directory: looks/nx-blend-<16 hex FNV>/ with table.d4lut (M),
 * table-stock3d.d4lut (C) and blend.txt (recipe + provenance hashes).
 *
 * Contract, mirroring nx_tune_cache:
 *  - Endpoints 0%/100% copy the source tables byte for byte; a source
 *    without a composed variant gets one generated from the embedded
 *    factory table instead of copying nothing.
 *  - A cache hit is compared byte for byte (both tables and blend.txt)
 *    against the deterministic expected content; a mismatch is an error,
 *    never a silent reuse.
 *  - All writes finish in a private .nx-blend-<pid> directory (0700, files
 *    0600, O_NOFOLLOW, fsync) before a single rename publishes the path.
 *  - Eviction scans only nx-blend- directories, never follows symlinks,
 *    only unlinks generator-owned files, and protects the runtime RAM
 *    selection, both valid saved choice slots, the legacy records and the
 *    directory just composed. */
#define NX_BLEND_CACHE_MAX 24
#define NX_BLEND_SCAN_LIMIT 4096
#define NX_BLEND_ALGORITHM "camera-direct-blend-v1"

#define NX_BLEND_FNV_BASIS 1469598103934665603ULL
#define NX_BLEND_FNV_PRIME 1099511628211ULL

/* lstat into a 64-bit stat, mirroring lut_choice_store.h on the ARM target
 * (glibc 2.13 versioned entry) and the plain call on the host, where
 * __lxstat64's version-3 ABI does not exist. */
#if defined(__arm__)
extern int __lxstat64(int,const char *,struct stat64 *);
static inline int nx_blend_lstat(const char *path,struct stat64 *st) {
    return __lxstat64(3,path,st)==0;
}
#else
static inline int nx_blend_lstat(const char *path,struct stat64 *st) {
    return lstat(path,(struct stat *)st)==0;
}
#endif

/* Non-cryptographic provenance hashing, the same FNV-1a family the tune
 * cache uses for its directory names. Correctness never rests on these:
 * cache hits are validated byte for byte. */
static unsigned long long nx_blend_hash_update(unsigned long long hash,const void *data,size_t size) {
    const unsigned char *p=data;
    while(size--){hash^=*p++;hash*=NX_BLEND_FNV_PRIME;}
    return hash;
}

/* Trilinear sample of the blended direct table M at one factory output, for
 * each of the 729 D4 grid points. Grid order is blue fastest:
 * index=(r*9+g)*9+b. Evaluation order matches tools/probe_lut_blend.py so
 * the host reference stays byte-comparable. */
static void nx_blend_compose(const uint16_t *m,const uint16_t *factory,uint16_t *out) {
    for(unsigned i=0;i<729;i++) {
        double rgb[3]={factory[i]/1023.0,factory[730+i]/1023.0,factory[1460+i]/1023.0};
        unsigned idx[3];double frac[3];
        for(int axis=0;axis<3;axis++) {
            double coord=rgb[axis]*8.0;
            if(coord<0)coord=0;
            if(coord>8)coord=8;
            unsigned cell=(unsigned)coord;
            if(cell>7)cell=7;
            idx[axis]=cell;frac[axis]=coord-cell;
        }
        for(int ch=0;ch<3;ch++) {
            double acc=0;
            for(int db=0;db<2;db++)
                for(int dg=0;dg<2;dg++)
                    for(int dr=0;dr<2;dr++) {
                        unsigned index=((idx[0]+dr)*9+(idx[1]+dg))*9+(idx[2]+db);
                        double weight=(dr?frac[0]:1-frac[0])*(dg?frac[1]:1-frac[1])*(db?frac[2]:1-frac[2]);
                        acc+=m[ch*730+index]*weight;
                    }
            out[ch*730+i]=(uint16_t)(acc<0?0:acc>1023?1023:(unsigned)(acc+.5));
        }
    }
    out[729]=out[1459]=out[2189]=0;
}

static int nx_blend_read_full(int fd,void *buffer,size_t size) {
    unsigned char *out=buffer;size_t got=0;
    while(got<size) {
        ssize_t n=read(fd,out+got,size-got);
        if(n>0)got+=(size_t)n;
        else if(n<0&&errno==EINTR)continue;
        else return 0;
    }
    unsigned char extra;
    for(;;) {
        ssize_t n=read(fd,&extra,1);
        if(n==0)return 1;
        if(n<0&&errno==EINTR)continue;
        return 0;
    }
}
static int nx_blend_write_full(int fd,const void *data,size_t size) {
    const unsigned char *p=data;size_t put=0;
    while(put<size) {
        ssize_t n=write(fd,p+put,size-put);
        if(n>0)put+=(size_t)n;
        else if(n<0&&errno==EINTR)continue;
        else return 0;
    }
    return 1;
}
/* Remove only generator-owned files from a corrupt cache directory, then the
 * directory itself. Foreign content is preserved and reported as failure. */
static int nx_blend_remove_corrupt(const char *directory) {
    static const char *const owned[]={"blend.txt","table.d4lut","table-stock3d.d4lut"};
    int fd=open(directory,O_RDONLY|O_DIRECTORY|O_NOFOLLOW);if(fd<0)return 0;
    DIR *inside=fdopendir(fd);
    if(!inside){close(fd);return 0;}
    int ok=1;
    struct dirent *file;
    while((file=readdir(inside))) {
        if(!strcmp(file->d_name,".")||!strcmp(file->d_name,".."))continue;
        int known=0;
        for(unsigned k=0;k<sizeof owned/sizeof *owned;k++)if(!strcmp(file->d_name,owned[k]))known=1;
        if(!known){ok=0;break;}
    }
    if(ok) {
        rewinddir(inside);
        while((file=readdir(inside))) {
            if(!strcmp(file->d_name,".")||!strcmp(file->d_name,".."))continue;
            if(unlinkat(dirfd(inside),file->d_name,0)&&errno!=ENOENT){ok=0;break;}
        }
    }
    closedir(inside);
    return ok&&!rmdir(directory);
}
static int nx_blend_cache_name_valid(const char *name) {
    if(strlen(name)!=25||strncmp(name,"nx-blend-",9))return 0;
    for(int i=9;i<25;i++)if(!((name[i]>='0'&&name[i]<='9')||(name[i]>='a'&&name[i]<='f')))return 0;
    return 1;
}

static void nx_blend_evict_extract(const char *body,char *out,size_t size) {
    const char *mark=strstr(body,"/looks/nx-blend-");
    if(!mark)return;
    mark+=strlen("/looks/");
    size_t n=0;
    while(mark[n]&&mark[n]!='/'&&n+1<size){out[n]=mark[n];n++;}
    out[n]=0;
}

struct nx_blend_candidate { char name[32]; long long age; int fresh,protected_entry,anomalous,failed; };
static int nx_blend_candidate_compare(const void *a,const void *b) {
    long long delta=((const struct nx_blend_candidate*)a)->age-((const struct nx_blend_candidate*)b)->age;
    return delta<0?-1:delta>0?1:0;
}

/* Returns the number of blend cache directories remaining after this pass. */
static int nx_blend_cache_evict(const char *root,const char *just_composed_dir) {
    char looks[768];struct stat64 st;
    if(!root||snprintf(looks,sizeof looks,"%s/looks",root)>=(int)sizeof looks)return -1;
    char protect[6][32];
    memset(protect,0,sizeof protect);
    const char *base=strrchr(just_composed_dir,'/');
    snprintf(protect[0],sizeof protect[0],"%.31s",base?base+1:"");
    char body[512];
    FILE *in=fopen("/var/run/nx300m-lut-selection","r");
    if(in){size_t n=fread(body,1,sizeof body-1,in);fclose(in);body[n]=0;nx_blend_evict_extract(body,protect[1],sizeof protect[1]);}
    struct nx_lut_choice choice;char saved_path[PATH_MAX];
    for(int i=0;i<2;i++)
        if(nx_lut_choice_slot_path(saved_path,sizeof saved_path,root,i)&&
           nx_lut_choice_slot_read(saved_path,&choice)&&!choice.off)
            nx_blend_evict_extract(choice.table,protect[2+i],sizeof protect[2+i]);
    static const char *const legacy_names[]={"lut-choice","lut-selection"};
    for(int i=0;i<2;i++) {
        int n=snprintf(saved_path,sizeof saved_path,"%s/.state/%s",root,legacy_names[i]);
        if(n>0&&n<(int)sizeof saved_path&&nx_lut_choice_legacy_read(saved_path,&choice)&&!choice.off)
            nx_blend_evict_extract(choice.table,protect[4+i],sizeof protect[4+i]);
    }
    DIR *dir=opendir(looks);
    if(!dir)return -1;
    struct nx_blend_candidate *candidates=NULL;
    int count=0,links=0,truncated=0,invalid_names=0;
    long long now=(long long)time(0);
    struct dirent *entry;
    while((entry=readdir(dir))) {
        if(strncmp(entry->d_name,"nx-blend-",9))continue;
        if(!nx_blend_cache_name_valid(entry->d_name)){invalid_names++;continue;}
        char path[832];
        if(snprintf(path,sizeof path,"%.767s/%.31s",looks,entry->d_name)>=(int)sizeof path)continue;
        if(!nx_blend_lstat(path,&st))continue;                /* raced away: not ours to judge */
        if(S_ISLNK(st.st_mode)) {links++;continue;} /* never follow, never delete */
        if(!S_ISDIR(st.st_mode))continue;
        if(count==NX_BLEND_SCAN_LIMIT){truncated=1;break;}
        struct nx_blend_candidate *grown=realloc(candidates,(size_t)(count+1)*sizeof *candidates);
        if(!grown){truncated=1;break;}
        candidates=grown;
        snprintf(candidates[count].name,sizeof candidates[count].name,"%.31s",entry->d_name);
        candidates[count].age=(long long)st.st_mtime;
        candidates[count].fresh=now-(long long)st.st_mtime<60;
        candidates[count].protected_entry=0;
        for(unsigned p=0;p<sizeof protect/sizeof *protect;p++)if(protect[p][0]&&!strcmp(candidates[count].name,protect[p]))candidates[count].protected_entry=1;
        candidates[count].anomalous=0;
        candidates[count].failed=0;
        count++;
    }
    closedir(dir);
    qsort(candidates,(size_t)count,sizeof *candidates,nx_blend_candidate_compare);
    int deleted=0,remaining=count;
    static const char *const owned[]={"blend.txt","table.d4lut","table-stock3d.d4lut"};
    for(int i=0;i<count&&remaining>NX_BLEND_CACHE_MAX;i++) {
        struct nx_blend_candidate *victim=&candidates[i];
        if(victim->protected_entry||victim->fresh||victim->anomalous||victim->failed)continue;
        char directory[832];
        if(snprintf(directory,sizeof directory,"%.767s/%.31s",looks,victim->name)>=(int)sizeof directory){victim->failed=1;continue;}
        /* O_NOFOLLOW refuses a directory swapped for a symlink after lstat. */
        int fd=open(directory,O_RDONLY|O_DIRECTORY|O_NOFOLLOW);
        if(fd<0){victim->failed=1;continue;}
        DIR *inside=fdopendir(fd);
        if(!inside){close(fd);victim->failed=1;continue;}
        struct dirent *file;int unknown=0,unlink_failed=0;
        while((file=readdir(inside))) {
            if(!strcmp(file->d_name,".")||!strcmp(file->d_name,".."))continue;
            int known=0;
            for(unsigned k=0;k<sizeof owned/sizeof *owned;k++)if(!strcmp(file->d_name,owned[k]))known=1;
            if(!known)unknown=1;
        }
        rewinddir(inside);
        if(!unknown) {
            while((file=readdir(inside))) {
                int known=0;
                for(unsigned k=0;k<sizeof owned/sizeof *owned;k++)if(!strcmp(file->d_name,owned[k]))known=1;
                if(!known)continue;
                if(unlinkat(dirfd(inside),file->d_name,0)&&errno!=ENOENT)unlink_failed=1;
            }
        }
        closedir(inside);
        if(unknown) {victim->anomalous=1;continue;}   /* preserve non-generator content */
        if(unlink_failed) {victim->failed=1;continue;} /* removal did not happen */
        if(rmdir(directory)) {victim->failed=1;continue;} /* still referenced or busy */
        deleted++;remaining--;
    }
    int protected_count=0,fresh_count=0,anomalous_count=0,failed_count=0;
    for(int i=0;i<count;i++) {
        protected_count+=candidates[i].protected_entry!=0;
        fresh_count+=candidates[i].fresh&&!candidates[i].protected_entry;
        anomalous_count+=candidates[i].anomalous;
        failed_count+=candidates[i].failed&&!candidates[i].anomalous;
    }
    fprintf(stderr,"BLEND_CACHE_EVICT target=%d before=%d after=%d deleted=%d protected=%d fresh=%d anomalous=%d failed=%d links=%d truncated=%d invalid_names=%d\n",
            NX_BLEND_CACHE_MAX,count,remaining,deleted,protected_count,fresh_count,anomalous_count,failed_count,links,truncated,invalid_names);
    free(candidates);
    return remaining;
}

static inline int nx_blend_cache(const char *id_a,const char *id_b,unsigned percent,char path[256]) {
    if(!id_a||!id_b||percent>100||!nx_lut_id_valid(id_a)||!nx_lut_id_valid(id_b))return 2;
    /* Cache/tune outputs are not catalogue sources: an a= chain would be
     * rejected by nx_lut_selection_id on restore, so refuse them at entry. */
    if(!strncmp(id_a,"nx-blend-",9)||!strncmp(id_b,"nx-blend-",9)||
       !strncmp(id_a,"nx-tune-",8)||!strncmp(id_b,"nx-tune-",8))return 2;
    const char *root=nx_lut_data_root();if(!root)return 4;
    char src_a[256],src_b[256];int composed_a,composed_b;
    if(!nx_lut_validate_look(id_a,src_a,&composed_a)||!nx_lut_validate_look(id_b,src_b,&composed_b))return 5;
    uint16_t a[2190],b[2190];
    if(nx_table_cache_load(src_a,a,4380)<0)return 4;
    if(nx_table_cache_load(src_b,b,4380)<0)return 4;
    /* Endpoint source composed tables: copied byte for byte when present. */
    uint16_t a_stock[2190],b_stock[2190];
    int have_a_stock=0,have_b_stock=0;
    if(composed_a) {
        char file[512];snprintf(file,sizeof file,"%s/looks/%s/table-stock3d.d4lut",root,id_a);
        if(nx_table_cache_load(file,a_stock,4380)<0)return 4;
        have_a_stock=1;
    }
    if(composed_b) {
        char file[512];snprintf(file,sizeof file,"%s/looks/%s/table-stock3d.d4lut",root,id_b);
        if(nx_table_cache_load(file,b_stock,4380)<0)return 4;
        have_b_stock=1;
    }
    unsigned long long hash=NX_BLEND_FNV_BASIS;
    hash=nx_blend_hash_update(hash,NX_BLEND_ALGORITHM,sizeof NX_BLEND_ALGORITHM-1);
    hash=nx_blend_hash_update(hash,id_a,strlen(id_a));
    hash=nx_blend_hash_update(hash,"|",1);
    hash=nx_blend_hash_update(hash,id_b,strlen(id_b));
    hash=nx_blend_hash_update(hash,"|",1);
    char percent_text[16];
    snprintf(percent_text,sizeof percent_text,"%u",percent);
    hash=nx_blend_hash_update(hash,percent_text,strlen(percent_text));
    hash=nx_blend_hash_update(hash,a,4380);
    hash=nx_blend_hash_update(hash,b,4380);
    /* Endpoint outputs copy the source composed tables byte for byte, so
     * those bytes are inputs: if a source stock3d is regenerated, the blend
     * must land in a fresh directory instead of colliding with a cache that
     * can then never match again. */
    if(have_a_stock)hash=nx_blend_hash_update(hash,a_stock,4380);
    if(have_b_stock)hash=nx_blend_hash_update(hash,b_stock,4380);
    hash=nx_blend_hash_update(hash,nx_factory_lut,4380);
    hash=nx_blend_hash_update(hash,"|",1);
    hash=nx_blend_hash_update(hash,composed_a?"1":"0",1);
    hash=nx_blend_hash_update(hash,composed_b?"1":"0",1);
    hash^=1;hash*=NX_BLEND_FNV_PRIME; /* composed output format tag */
    uint16_t m[2190],c[2190];
    int endpoint=percent==0||percent==100;
    const uint16_t *endpoint_table=percent==0?a:b;
    int endpoint_have_stock=percent==0?have_a_stock:have_b_stock;
    const uint16_t *endpoint_stock=percent==0?a_stock:b_stock;
    if(endpoint) {
        memcpy(m,endpoint_table,4380);           /* byte-equal endpoint tables */
        if(endpoint_have_stock)memcpy(c,endpoint_stock,4380);
        else nx_blend_compose(m,nx_factory_lut,c);
    } else {
        for(int i=0;i<2190;i++)
            m[i]=(uint16_t)(((unsigned)a[i]*(100-percent)+(unsigned)b[i]*percent+50)/100);
        nx_blend_compose(m,nx_factory_lut,c);
    }
    unsigned long long a_hash=nx_blend_hash_update(NX_BLEND_FNV_BASIS,a,4380);
    unsigned long long b_hash=nx_blend_hash_update(NX_BLEND_FNV_BASIS,b,4380);
    unsigned long long factory_hash=nx_blend_hash_update(NX_BLEND_FNV_BASIS,nx_factory_lut,4380);
    unsigned long long m_hash=nx_blend_hash_update(NX_BLEND_FNV_BASIS,m,4380);
    unsigned long long c_hash=nx_blend_hash_update(NX_BLEND_FNV_BASIS,c,4380);
    char a_stock_text[32]="-",b_stock_text[32]="-";
    if(have_a_stock)snprintf(a_stock_text,sizeof a_stock_text,"%016llx",
        nx_blend_hash_update(NX_BLEND_FNV_BASIS,a_stock,4380));
    if(have_b_stock)snprintf(b_stock_text,sizeof b_stock_text,"%016llx",
        nx_blend_hash_update(NX_BLEND_FNV_BASIS,b_stock,4380));
    char recipe[1024];
    snprintf(recipe,sizeof recipe,
        "algorithm=%s\na=%s\nb=%s\npercent_b=%u\n"
        "a_table_fnv1a=%016llx\nb_table_fnv1a=%016llx\nfactory_fnv1a=%016llx\n"
        "table_fnv1a=%016llx\nstock3d_fnv1a=%016llx\n"
        "a_stock3d_fnv1a=%s\nb_stock3d_fnv1a=%s\n"
        "table_source=%s\nstock3d_source=%s\nendpoint=%d\n",
        NX_BLEND_ALGORITHM,id_a,id_b,percent,
        a_hash,b_hash,factory_hash,m_hash,c_hash,
        a_stock_text,b_stock_text,
        endpoint?"copied":"blended",
        endpoint?(endpoint_have_stock?"copied":"composed"):"composed",
        endpoint);
    size_t recipe_size=strlen(recipe);
    char directory[512],temp[512],file[600];
    snprintf(directory,sizeof directory,"%s/looks/nx-blend-%016llx",root,(unsigned long long)hash);
    struct stat64 st;
    if(nx_blend_lstat(directory,&st)) {
        if(!S_ISDIR(st.st_mode))return 5;
        /* Byte-exact cache validation against the deterministic expected
         * content: a hash collision, a truncated write or foreign content
         * fails instead of aliasing another recipe. */
        const uint16_t *expected[2]={m,c};
        int hit=1;
        for(int k=0;k<2&&hit;k++) {
            snprintf(file,sizeof file,"%s/%s",directory,k?"table-stock3d.d4lut":"table.d4lut");
            int fd=open(file,O_RDONLY|O_NOFOLLOW);if(fd<0){hit=0;break;}
            uint16_t check[2190];
            hit=nx_blend_read_full(fd,check,4380)&&!memcmp(check,expected[k],4380);
            close(fd);
        }
        if(hit) {
            snprintf(file,sizeof file,"%s/blend.txt",directory);
            int fd=open(file,O_RDONLY|O_NOFOLLOW);if(fd<0)hit=0;
            else {
                char check[sizeof recipe];
                hit=nx_blend_read_full(fd,check,recipe_size)&&!memcmp(check,recipe,recipe_size);
                close(fd);
            }
        }
        if(!hit) {
            /* A truncated or colliding cache directory used to fail this
             * recipe forever. Remove only our own files and recompose. */
            if(!nx_blend_remove_corrupt(directory))return 5;
            goto compose;
        }
    } else {
compose:
        if(nx_blend_lstat(directory,&st)||errno!=ENOENT)return 4;
        snprintf(temp,sizeof temp,"%s/looks/.nx-blend-%ld",root,(long)getpid());
        if(mkdir(temp,0700))return 4;
        int ok=1;
        for(int k=0;k<2&&ok;k++) {
            snprintf(file,sizeof file,"%s/%s",temp,k?"table-stock3d.d4lut":"table.d4lut");
            int fd=open(file,O_WRONLY|O_CREAT|O_EXCL|O_NOFOLLOW,0600);
            if(fd<0){ok=0;break;}
            if(!nx_blend_write_full(fd,k?(void *)c:(void *)m,4380)||fsync(fd))ok=0;
            if(close(fd))ok=0;
        }
        if(ok) {
            snprintf(file,sizeof file,"%s/blend.txt",temp);
            int fd=open(file,O_WRONLY|O_CREAT|O_EXCL|O_NOFOLLOW,0600);
            if(fd<0)ok=0;
            else {
                if(!nx_blend_write_full(fd,recipe,recipe_size)||fsync(fd))ok=0;
                if(close(fd))ok=0;
            }
        }
        if(ok && rename(temp,directory))ok=0;
        if(!ok) {
            snprintf(file,sizeof file,"%s/table.d4lut",temp);unlink(file);
            snprintf(file,sizeof file,"%s/table-stock3d.d4lut",temp);unlink(file);
            snprintf(file,sizeof file,"%s/blend.txt",temp);unlink(file);
            rmdir(temp);return 4;
        }
        int fd=open(directory,O_RDONLY|O_DIRECTORY);if(fd<0)return 4;ok=!fsync(fd);close(fd);if(!ok)return 4;
        snprintf(file,sizeof file,"%s/looks",root);fd=open(file,O_RDONLY|O_DIRECTORY);
        if(fd<0)return 4;
        ok=!fsync(fd);close(fd);if(!ok)return 4;
        nx_blend_cache_evict(root,directory);
    }
    int n=snprintf(path,256,"%s/table.d4lut",directory);
    return n>0&&n<256?0:4;
}
#endif
