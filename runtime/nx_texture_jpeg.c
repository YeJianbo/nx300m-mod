/* Stock-JPEG decode -> nx_tex_yuv -> nx300m_jpeg_cpu_encode re-save.
 * See nx_texture_jpeg.h for the contract. All pixel buffers are allocated
 * and owned by this module; encode/routing addresses are opaque tokens
 * resolved only inside this file, never cast from host pointers and never
 * used on the charge of a camera physical address. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <setjmp.h>
#include <dlfcn.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <sys/stat.h>
#include <jpeglib.h>
#include "jpeg_cpu_adapter.h"
#include "nx_texture.h"
#include "nx_texture_jpeg.h"

typedef char nx_tex_dec_size[sizeof(struct jpeg_decompress_struct)==504?1:-1];
typedef char nx_tex_dec_abi[JPEG_LIB_VERSION==80 && sizeof(void *)==4?1:-1];
#define NX_TEX_OFFSET(field,value) \
    typedef char nx_tex_off_##field[offsetof(struct jpeg_decompress_struct,field)==value?1:-1]
NX_TEX_OFFSET(image_width,0x1c);
NX_TEX_OFFSET(image_height,0x20);
NX_TEX_OFFSET(num_components,0x24);
NX_TEX_OFFSET(jpeg_color_space,0x28);
NX_TEX_OFFSET(raw_data_out,0x54);
NX_TEX_OFFSET(do_fancy_upsampling,0x5c);
NX_TEX_OFFSET(output_width,0x80);
NX_TEX_OFFSET(output_height,0x84);
NX_TEX_OFFSET(comp_info,0xe8);
#undef NX_TEX_OFFSET

enum {
    NX_TEX_JPEG_MAX_INPUT = 64u*1024u*1024u,
    NX_TEX_JPEG_MAX_PIXELS = 8192u*8192u,
    NX_TEX_JPEG_MAX_SCRATCH = 128u*1024u*1024u,
    NX_TEX_JPEG_MAX_OUTPUT = 64u*1024u*1024u,
    NX_TEX_JPEG_MAX_DIM = 8192u,
    NX_TEX_JPEG_MAX_STRIDE = 131072u
};
enum {
    NX_TEX_TOK_Y = 0x10000000u,
    NX_TEX_TOK_UV = 0x20000000u,
    NX_TEX_TOK_OUT = 0x30000000u
};

int nx_texture_jpeg_apply_yuv(unsigned fx,
                              unsigned char *y, unsigned char *uv,
                              unsigned w, unsigned h, unsigned stride,
                              unsigned subsample_y, unsigned seed) {
    if (!nx_tex_valid(fx)) return -22;
    if (!nx_tex_active(fx)) return 0;
    if (!y || !uv || !w || !h || (w&1u) || (h&1u)) return -22;
    if (subsample_y!=1u && subsample_y!=2u) return -95;
    if (h % subsample_y) return -95;
    if (stride<w || stride>NX_TEX_JPEG_MAX_STRIDE) return -22;
    struct nx_tex_work *work=malloc(sizeof(*work));
    if (!work) return -12;
    memset(work,0,sizeof(*work));
    int result=nx_tex_yuv(fx,y,uv,w,h,stride,subsample_y,seed,work);
    free(work);
    return result;
}

/* Length words are not supplied by JpegDecode. Walk marker segments and
 * entropy escapes inside the mapped input span; an EXIF thumbnail's EOI is
 * not ours. (Same rule as runtime/jpeg_decode.c.) */
static uint32_t nx_tex_jpeg_length(const unsigned char *p,uint32_t capacity) {
    if (capacity<4 || p[0]!=0xff || p[1]!=0xd8) return 0;
    uint32_t at=2;int entropy=0,frame=0,scan=0;
    while (at<capacity) {
        unsigned marker;
        if (entropy) {
            while (at<capacity && p[at]!=0xff) at++;
            if (at==capacity) return 0;
        } else if (p[at]!=0xff) return 0;
        while (at<capacity && p[at]==0xff) at++;
        if (at==capacity) return 0;
        marker=p[at++];
        if (entropy && (marker==0 || (marker>=0xd0 && marker<=0xd7))) continue;
        entropy=0;
        if (marker==0xd9) return frame && scan?at:0;
        if (marker<0xc0 || marker==0xd8 || (marker>=0xd0 && marker<=0xd7)) return 0;
        if (capacity-at<2) return 0;
        uint32_t length=((uint32_t)p[at]<<8)|p[at+1];
        if (length<2 || length>capacity-at) return 0;
        if (marker==0xc0 || marker==0xc1 || marker==0xc2) {
            if (frame || length<8 || p[at+2]!=8) return 0;
            frame=1;
        }
        if (marker==0xda) {
            if (!frame || length<6) return 0;
            scan=entropy=1;
        }
        at+=length;
    }
    return 0;
}

struct nx_tex_dec_api {
    void *library;
    struct jpeg_error_mgr *(*std_error)(struct jpeg_error_mgr *);
    void (*create)(j_decompress_ptr,int,size_t);
    void (*destroy)(j_decompress_ptr);
    void (*mem_src)(j_decompress_ptr,const unsigned char *,unsigned long);
    int (*read_header)(j_decompress_ptr,boolean);
    boolean (*start)(j_decompress_ptr);
    JDIMENSION (*read_raw)(j_decompress_ptr,JSAMPARRAY,JDIMENSION);
    boolean (*finish)(j_decompress_ptr);
};
struct nx_tex_dec_error { struct jpeg_error_mgr base;jmp_buf jump; };
struct nx_tex_dec_ctx {
    struct jpeg_decompress_struct jpeg;
    struct nx_tex_dec_error error;
    struct nx_tex_dec_api api;
    unsigned char *samples;
    int created;
};
static void nx_tex_dec_error_exit(j_common_ptr c) {
    struct nx_tex_dec_error *error=(struct nx_tex_dec_error *)c->err;
    longjmp(error->jump,1);
}
static void nx_tex_dec_message(j_common_ptr jpeg,int level) {
    /* IJG can recover corrupt entropy or synthesize an EOI. Such recovery
     * is not a completed decode, even if it produced some scanlines. */
    if (level<0) nx_tex_dec_error_exit(jpeg);
}
static int nx_tex_load_dec_api(struct nx_tex_dec_api *api) {
    /* A stock soname is required; never load a host decoder with another ABI. */
    void *library=dlopen("libjpeg.so.8",RTLD_NOW|RTLD_LOCAL);
    if(!library) return -2;
#define NX_TEX_LOAD(field,name) do { *(void **)(&api->field)=dlsym(library,name); \
    if(!api->field) { dlclose(library); memset(api,0,sizeof(*api)); return -2; } } while(0)
    NX_TEX_LOAD(std_error,"jpeg_std_error");
    NX_TEX_LOAD(create,"jpeg_CreateDecompress");
    NX_TEX_LOAD(destroy,"jpeg_destroy_decompress");
    NX_TEX_LOAD(mem_src,"jpeg_mem_src");
    NX_TEX_LOAD(read_header,"jpeg_read_header");
    NX_TEX_LOAD(start,"jpeg_start_decompress");
    NX_TEX_LOAD(read_raw,"jpeg_read_raw_data");
    NX_TEX_LOAD(finish,"jpeg_finish_decompress");
#undef NX_TEX_LOAD
    api->library=library;return 0;
}

struct nx_tex_planes {
    unsigned char *y,*uv;
    unsigned w,h,stride,subsample_y;
};

/* Decode into owned contiguous Y + interleaved CbCr planes. Padding bytes
 * beyond w on every row keep the 0xa5 fill they were allocated with. */
static int nx_tex_decode_planes(const unsigned char *jpeg,uint32_t jpeg_len,
                                struct nx_tex_planes *planes) {
    volatile int failure=-5;
    struct nx_tex_dec_ctx *ctx=calloc(1,sizeof(*ctx));
    if(!ctx) return -12;
    volatile int success=0;
    failure=nx_tex_load_dec_api(&ctx->api);
    if(failure) goto cleanup;
    ctx->jpeg.err=ctx->api.std_error(&ctx->error.base);
    ctx->error.base.error_exit=nx_tex_dec_error_exit;
    ctx->error.base.emit_message=nx_tex_dec_message;
    if(setjmp(ctx->error.jump)) goto cleanup;
    ctx->created=1;
    ctx->api.create(&ctx->jpeg,JPEG_LIB_VERSION,sizeof(ctx->jpeg));
    ctx->api.mem_src(&ctx->jpeg,jpeg,jpeg_len);
    if(ctx->api.read_header(&ctx->jpeg,TRUE)!=JPEG_HEADER_OK) goto cleanup;
    {
        uint32_t width=ctx->jpeg.image_width,height=ctx->jpeg.image_height;
        jpeg_component_info *component=ctx->jpeg.comp_info;
        if(!width || !height || width>NX_TEX_JPEG_MAX_DIM ||
                height>NX_TEX_JPEG_MAX_DIM ||
                (uint64_t)width*height>NX_TEX_JPEG_MAX_PIXELS ||
                ctx->jpeg.num_components!=3 ||
                ctx->jpeg.jpeg_color_space!=JCS_YCbCr) goto cleanup;
        if((width|height)&1u) { failure=-95; goto cleanup; }
        if(component[0].h_samp_factor!=2 ||
                component[1].h_samp_factor!=1 || component[1].v_samp_factor!=1 ||
                component[2].h_samp_factor!=1 || component[2].v_samp_factor!=1 ||
                (component[0].v_samp_factor!=1 && component[0].v_samp_factor!=2)) {
            failure=-95;goto cleanup;
        }
        uint32_t vertical=component[0].v_samp_factor;
        uint32_t stride=(width+15u)&~15u;
        uint32_t uv_rows=height/vertical;
        uint64_t y_bytes=(uint64_t)stride*height;
        uint64_t uv_bytes=(uint64_t)stride*uv_rows;
        planes->y=malloc((size_t)y_bytes);
        planes->uv=malloc((size_t)uv_bytes);
        if(!planes->y || !planes->uv) { failure=-12; goto cleanup; }
        memset(planes->y,0xa5,(size_t)y_bytes);
        memset(planes->uv,0xa5,(size_t)uv_bytes);
        planes->w=width;planes->h=height;planes->stride=stride;
        planes->subsample_y=vertical;
        ctx->jpeg.raw_data_out=TRUE;ctx->jpeg.out_color_space=JCS_YCbCr;
        ctx->jpeg.scale_num=ctx->jpeg.scale_denom=1;
        ctx->jpeg.dct_method=JDCT_ISLOW;
        ctx->jpeg.do_fancy_upsampling=FALSE;
        if(!ctx->api.start(&ctx->jpeg) ||
                ctx->jpeg.output_width!=width || ctx->jpeg.output_height!=height)
            goto cleanup;
        uint32_t mcu_height=8*vertical;
        uint32_t mcu_rows=(height+mcu_height-1)/mcu_height;
        uint32_t pitches[3],lines[3];size_t offsets[3],bytes=0;
        for(unsigned i=0;i<3;i++) {
            uint32_t want_w=i?width/2:width;
            uint32_t want_h=i?(height+vertical-1)/vertical:height;
            pitches[i]=component[i].width_in_blocks*DCTSIZE;
            lines[i]=component[i].v_samp_factor*DCTSIZE;
            if(component[i].DCT_h_scaled_size!=DCTSIZE ||
                    component[i].DCT_v_scaled_size!=DCTSIZE ||
                    component[i].downsampled_width!=want_w ||
                    component[i].downsampled_height!=want_h) goto cleanup;
            offsets[i]=bytes;
            uint64_t strip_bytes=(uint64_t)pitches[i]*lines[i];
            if(strip_bytes>NX_TEX_JPEG_MAX_SCRATCH-bytes) goto cleanup;
            bytes+=(size_t)strip_bytes;
        }
        /* One MCU strip of scratch only: rows are copied into the owned
         * planes strip by strip, so peak memory stays planes + one strip
         * instead of planes + a second full-frame scratch. Strip offsets
         * therefore exclude the mcu_rows factor used in the size check. */
        {
            size_t strip_bytes=0;
            for(unsigned i=0;i<3;i++) strip_bytes+=(size_t)pitches[i]*lines[i];
            ctx->samples=malloc(strip_bytes);
            if(!ctx->samples) { failure=-12; goto cleanup; }
            uint32_t cw=width/2;
            for(uint32_t mcu=0;mcu<mcu_rows;mcu++) {
                JSAMPROW rows[3][16];
                JSAMPARRAY image[3]={rows[0],rows[1],rows[2]};
                for(unsigned i=0;i<3;i++)
                    for(uint32_t row=0;row<lines[i];row++)
                        rows[i][row]=ctx->samples+offsets[i]+
                            (size_t)row*pitches[i];
                if(ctx->api.read_raw(&ctx->jpeg,(JSAMPARRAY)image,mcu_height)!=mcu_height)
                    goto cleanup;
                for(uint32_t local=0;local<lines[0];local++) {
                    uint32_t row=mcu*lines[0]+local;
                    if(row<height)
                        memcpy(planes->y+(size_t)row*stride,
                               ctx->samples+offsets[0]+(size_t)local*pitches[0],width);
                }
                for(uint32_t local=0;local<lines[1];local++) {
                    uint32_t row=mcu*lines[1]+local;
                    if(row>=uv_rows) continue;
                    unsigned char *dst=planes->uv+(size_t)row*stride;
                    const unsigned char *cb=ctx->samples+offsets[1]+(size_t)local*pitches[1];
                    const unsigned char *cr=ctx->samples+offsets[2]+(size_t)local*pitches[2];
                    for(uint32_t x=0;x<cw;x++) { dst[2*x]=cb[x]; dst[2*x+1]=cr[x]; }
                }
            }
        }
        if(!ctx->api.finish(&ctx->jpeg)) goto cleanup;
        success=1;
    }
cleanup:
    if(ctx->created && ctx->api.destroy) ctx->api.destroy(&ctx->jpeg);
    if(ctx->api.library) dlclose(ctx->api.library);
    free(ctx->samples);
    free(ctx);
    if(!success) failure=failure?failure:-5;
    return success?0:failure;
}

/* Token-only routing for nx300m_jpeg_cpu_encode. The ops API carries no
 * user pointer, so the active context is thread-local for the duration of
 * this one call; addresses are never derived from host pointers. */
struct nx_tex_enc_entry { uint32_t token;unsigned char *data;uint32_t bytes;int writable; };
struct nx_tex_enc_ctx { struct nx_tex_enc_entry entries[3]; };
static __thread struct nx_tex_enc_ctx *nx_tex_enc_local;
static void *nx_tex_enc_map(uint32_t address,uint32_t length,int writable) {
    struct nx_tex_enc_ctx *ctx=nx_tex_enc_local;
    if(!ctx || !length) return NULL;
    for(unsigned i=0;i<3;i++) {
        struct nx_tex_enc_entry *e=ctx->entries+i;
        if(address>=e->token && address-e->token<=e->bytes &&
                length<=e->bytes-(address-e->token) &&
                (!writable || e->writable))
            return e->data+(address-e->token);
    }
    return NULL;
}
static int nx_tex_enc_ready(const struct nx300m_jpeg_task *task) {
    struct nx_tex_enc_ctx *ctx=nx_tex_enc_local;
    if(!ctx || !task) return 0;
    if(task->y_even==ctx->entries[0].token &&
            task->cb_even==ctx->entries[1].token &&
            !task->cr_even && !task->cr_odd &&
            task->pack_type==0)
        return NX_JPEG_INPUT_CBCR;
    return 0;
}
static int nx_tex_encode_planes(struct nx_tex_planes *planes,unsigned quality,
                                unsigned char **out_jpeg,uint32_t *out_len) {
    /* Start near typical stock-JPEG sizes instead of preallocating
     * 2 bytes/pixel: the adapter also malloc()s a second capacity-sized
     * buffer internally, so the start capacity is half the peak of the
     * encode stage. A -5 (libjpeg rejected, including output-full)
     * retries with twice the capacity; the planes are already textured
     * and are only re-encoded, never re-textured, so a retry cannot
     * apply the effect twice. */
    uint64_t capacity64=(uint64_t)planes->w*planes->h/2u+1024u*1024u;
    uint32_t capacity=capacity64>NX_TEX_JPEG_MAX_OUTPUT?
        NX_TEX_JPEG_MAX_OUTPUT:(uint32_t)capacity64;
    if(capacity<65536u) capacity=65536u;
    unsigned char *output=NULL;
    for(;;) {
    output=malloc(capacity);
    if(!output) return -12;
    struct nx_tex_enc_ctx ctx;
    uint32_t uv_bytes=planes->stride*(planes->h/planes->subsample_y);
    uint32_t y_bytes=planes->stride*planes->h;
    ctx.entries[0]=(struct nx_tex_enc_entry){NX_TEX_TOK_Y,planes->y,y_bytes,0};
    ctx.entries[1]=(struct nx_tex_enc_entry){NX_TEX_TOK_UV,planes->uv,uv_bytes,0};
    ctx.entries[2]=(struct nx_tex_enc_entry){NX_TEX_TOK_OUT,output,capacity,1};
    struct nx300m_jpeg_task task;
    memset(&task,0,sizeof(task));
    task.width=planes->w;task.height=planes->h;
    task.y_even=NX_TEX_TOK_Y;task.cb_even=NX_TEX_TOK_UV;
    task.stride_y=planes->stride;task.stride_c=planes->stride;
    task.output=NX_TEX_TOK_OUT;
    task.ycc_type=planes->subsample_y==2u?1u:0u;
    task.pack_type=0;
    task.quality=quality<=2u?quality:1u;
    task.timeout=2000;
    struct nx300m_jpeg_memory_ops ops;
    ops.map_address=nx_tex_enc_map;
    ops.input_ready=nx_tex_enc_ready;
    struct nx300m_jpeg_cpu_result result;
    nx_tex_enc_local=&ctx;
    int failure=nx300m_jpeg_cpu_encode(&task,capacity,&ops,
                                       quality<=2u?0u:quality,&result);
    nx_tex_enc_local=NULL;
    if(!failure) { *out_jpeg=output;*out_len=task.size; return 0; }
    free(output);output=NULL;
    if(failure!=-5 || capacity>=NX_TEX_JPEG_MAX_OUTPUT) return failure;
    capacity=capacity>NX_TEX_JPEG_MAX_OUTPUT/2u?
        NX_TEX_JPEG_MAX_OUTPUT:capacity*2u;
    }
}

/* Collect APPn (except APP0) and COM segment byte ranges before SOS. */
struct nx_tex_segment { uint32_t offset,length; };
static int nx_tex_collect_segments(const unsigned char *jpeg,uint32_t jpeg_len,
                                   struct nx_tex_segment **segments,
                                   uint32_t *count) {
    *segments=NULL;*count=0;
    uint32_t at=2,capacity=32;
    struct nx_tex_segment *list=malloc(capacity*sizeof(*list));
    if(!list) return -12;
    while(at+2<=jpeg_len) {
        if(jpeg[at]!=0xff) break;
        uint32_t marker_at=at;
        while(marker_at+1<jpeg_len && jpeg[marker_at+1]==0xff) marker_at++;
        if(marker_at+2>jpeg_len) break;
        unsigned marker=jpeg[marker_at+1];
        if(marker==0xda || marker==0xd9) break;
        if(marker_at+4>jpeg_len) break;
        uint32_t length=((uint32_t)jpeg[marker_at+2]<<8)|jpeg[marker_at+3];
        if(length<2 || (uint64_t)marker_at+2+length>jpeg_len) break;
        int copy=(marker>=0xe1 && marker<=0xef) || marker==0xfe;
        if(copy) {
            if(*count==capacity) {
                capacity*=2;
                struct nx_tex_segment *grown=realloc(list,capacity*sizeof(*list));
                if(!grown) { free(list); return -12; }
                list=grown;
            }
            list[*count]=(struct nx_tex_segment){marker_at,2+length};
            (*count)++;
        }
        at=marker_at+2+length;
    }
    *segments=list;
    return 0;
}
static int nx_tex_insert_segments(const unsigned char *jpeg,uint32_t jpeg_len,
                                  unsigned char *encoded,uint32_t encoded_len,
                                  unsigned char **out_jpeg,size_t *out_len) {
    struct nx_tex_segment *segments=NULL;uint32_t count=0;
    int failure=nx_tex_collect_segments(jpeg,jpeg_len,&segments,&count);
    if(failure) { free(encoded); return failure; }
    uint64_t extra=0;
    for(uint32_t i=0;i<count;i++) extra+=segments[i].length;
    uint64_t total=(uint64_t)encoded_len+extra;
    /* Grow the encoded buffer in place when possible so peak stays at
     * one output buffer rather than output + a second combined copy. */
    unsigned char *grown=realloc(encoded,(size_t)total);
    if(grown) {
        memmove(grown+2+extra,grown+2,encoded_len-2);
        size_t used=2;
        for(uint32_t i=0;i<count;i++) {
            memcpy(grown+used,jpeg+segments[i].offset,segments[i].length);
            used+=segments[i].length;
        }
        free(segments);
        *out_jpeg=grown;
        *out_len=(size_t)total;
        return 0;
    }
    unsigned char *combined=malloc((size_t)total);
    if(!combined) { free(segments); free(encoded); return -12; }
    memcpy(combined,encoded,2);
    size_t used=2;
    for(uint32_t i=0;i<count;i++) {
        memcpy(combined+used,jpeg+segments[i].offset,segments[i].length);
        used+=segments[i].length;
    }
    memcpy(combined+used,encoded+2,encoded_len-2);
    free(segments);
    free(encoded);
    *out_jpeg=combined;
    *out_len=(size_t)total;
    return 0;
}

int nx_texture_jpeg_recode(const unsigned char *jpeg, size_t jpeg_len,
                           unsigned fx, unsigned seed, unsigned quality,
                           unsigned flags,
                           unsigned char **out_jpeg, size_t *out_len) {
    if(!out_jpeg || !out_len) return -22;
    *out_jpeg=NULL;*out_len=0;
    if(!jpeg || jpeg_len<4 || jpeg_len>NX_TEX_JPEG_MAX_INPUT) return -22;
    if(jpeg[0]!=0xff || jpeg[1]!=0xd8) return -5;
    if(!nx_tex_valid(fx)) return -22;
    if(quality>100u) return -22;
    if(!nx_tex_active(fx)) {
        unsigned char *copy=malloc(jpeg_len);
        if(!copy) return -12;
        memcpy(copy,jpeg,jpeg_len);
        *out_jpeg=copy;*out_len=jpeg_len;
        return 0;
    }
    uint32_t stream_len=nx_tex_jpeg_length(jpeg,(uint32_t)jpeg_len);
    if(!stream_len) return -5;
    struct nx_tex_planes planes;
    memset(&planes,0,sizeof(planes));
    int failure=nx_tex_decode_planes(jpeg,stream_len,&planes);
    if(failure) { free(planes.y); free(planes.uv); return failure; }
    failure=nx_texture_jpeg_apply_yuv(fx,planes.y,planes.uv,planes.w,
                                      planes.h,planes.stride,
                                      planes.subsample_y,seed);
    unsigned char *encoded=NULL;
    uint32_t encoded_len=0;
    if(!failure)
        failure=nx_tex_encode_planes(&planes,quality,&encoded,&encoded_len);
    free(planes.y);free(planes.uv);
    if(failure) return failure;
    if(flags & NX_TEXTURE_JPEG_COPY_APP) {
        failure=nx_tex_insert_segments(jpeg,stream_len,encoded,encoded_len,
                                       out_jpeg,out_len);
        if(failure) return failure;
    } else {
        *out_jpeg=encoded;*out_len=encoded_len;
    }
    return 0;
}

/* Use stock glibc 2.13 entry points for both the 32-bit-offset panel
 * and 64-bit-offset standalone build. Stat version 3 matches nxui_srw.h. */
extern int __lxstat64(int,const char *,struct stat64 *);
extern int __fxstat64(int,int,struct stat64 *);
extern int __open(const char *,int,...);
/* Compare the directory entry itself. A replacement symlink can point
 * to the original inode after the partial file has been moved. */
static void nx_tex_remove_owned(const char *path,const struct stat64 *created) {
    struct stat64 now;
    if(__lxstat64(3,path,&now)==0 && now.st_dev==created->st_dev &&
            now.st_ino==created->st_ino)
        unlink(path);
}

int nx_texture_jpeg_recode_file(const char *input_path,
                                const char *output_path,
                                unsigned fx, unsigned seed,
                                unsigned quality, unsigned flags) {
    if(!input_path || !output_path) return -22;
    if(!strcmp(input_path,output_path)) return -22;
    /* Fast pre-check only: the authoritative no-overwrite guarantee is
     * the O_CREAT|O_EXCL creation below, after the (expensive) recode.
     * The input file itself is only read, never modified. */
    if(access(output_path,0)==0) return -17;
    /* The file form always retains source APPn/COM segments (EXIF). */
    flags|=NX_TEXTURE_JPEG_COPY_APP;
    FILE *file=fopen(input_path,"rb");
    if(!file) return -22;
    if(fseek(file,0,SEEK_END)!=0) { fclose(file); return -22; }
    long length=ftell(file);
    if(length<4 || (unsigned long)length>NX_TEX_JPEG_MAX_INPUT ||
            fseek(file,0,SEEK_SET)!=0) { fclose(file); return -22; }
    unsigned char *input=malloc((size_t)length);
    if(!input) { fclose(file); return -12; }
    /* fclose must run even when fread falls short: capture both first. */
    size_t got=fread(input,1,(size_t)length,file);
    int read_closed=fclose(file);
    if(got!=(size_t)length || read_closed!=0) {
        free(input);return -22;
    }
    unsigned char *output=NULL;size_t output_len=0;
    int failure=nx_texture_jpeg_recode(input,(size_t)length,fx,seed,
                                       quality,flags,&output,&output_len);
    free(input);
    if(failure) return failure;
    /* Exclusive-create the final name directly. No temporary sibling
     * (which fopen wb could truncate for another caller) and no rename
     * (which would replace an existing target), and no hard link or
     * renameat2, neither of which the camera exFAT/Linux 3.5 stack can
     * be relied on for. O_NOFOLLOW also refuses a symlink final name. */
    int fd=__open(output_path,O_WRONLY|O_CREAT|O_EXCL|O_NOFOLLOW,0666);
    if(fd<0) {
        int saved_errno=errno;
        free(output);
        return saved_errno==EEXIST?-17:-22;
    }
    struct stat64 created;
    if(__fxstat64(3,fd,&created)!=0) {
        /* Cannot prove ownership afterwards; do not unlink by name. */
        close(fd);free(output);return -22;
    }
    size_t written=0;
    int ok=1;
    while(written<output_len) {
        ssize_t count=write(fd,output+written,output_len-written);
        if(count<0) {
            if(errno==EINTR) continue;
            ok=0;break;
        }
        if(count==0) { ok=0; break; }
        written+=(size_t)count;
    }
    free(output);
    if(close(fd)!=0) ok=0;
    if(!ok) {
        nx_tex_remove_owned(output_path,&created);
        return -22;
    }
    return 0;
}
