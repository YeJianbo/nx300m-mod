/* NV12 -> JPEG for the NX300M remote liveview stream.
 *
 * The stock camera ships libjpeg.so.8.3.0 (LIBJPEG_8.0, GLIBC_2.7).  The
 * declarations under jpeg8/ are the matching IJG headers; raw_data_in feeds
 * the camera's existing Y/Cb/Cr planes directly, without a software RGB pass.
 */
#ifndef NX300M_NV12_JPEG_H
#define NX300M_NV12_JPEG_H
#include <setjmp.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "jpeg8/jpeglib.h"
/* jpeglib.h only pulls jerror.h under JPEG_INTERNALS, but the destination
 * manager needs ERREXIT and JERR_OUT_OF_MEMORY. */
#include "jpeg8/jerror.h"

typedef char nv12_jpeg_version[JPEG_LIB_VERSION==80?1:-1];
typedef char nv12_jpeg_compress_size[sizeof(struct jpeg_compress_struct)==432?1:-1];
typedef char nv12_jpeg_raw_offset[offsetof(struct jpeg_compress_struct,raw_data_in)==0xd0?1:-1];

struct nv12_jpeg_error {
    struct jpeg_error_mgr pub;
    jmp_buf jump;
};
struct nv12_jpeg_output {
    struct jpeg_destination_mgr pub;
    unsigned char *data;
    size_t capacity;
    size_t size;
    int failed;
};
struct nv12_jpeg_context {
    struct jpeg_compress_struct cinfo;
    struct nv12_jpeg_error error;
    struct nv12_jpeg_output output;
    int created;
};

static void nv12_jpeg_error_exit(j_common_ptr cinfo) {
    struct nv12_jpeg_error *error=(struct nv12_jpeg_error *)cinfo->err;
    char message[JMSG_LENGTH_MAX];
    (*cinfo->err->format_message)(cinfo,message);
    fprintf(stderr,"NV12_JPEG_ERROR %s\n",message);
    longjmp(error->jump,1);
}
static void nv12_jpeg_silent(j_common_ptr cinfo) {
    (void)cinfo;
}
static void nv12_jpeg_init_destination(j_compress_ptr cinfo) {
    struct nv12_jpeg_output *output=(struct nv12_jpeg_output *)cinfo->dest;
    if (!output->data) {
        output->capacity=65536;
        output->data=malloc(output->capacity);
    }
    output->size=0;output->failed=0;
    if (!output->data) {
        /* Returning a NULL next_output_byte lets libjpeg's ERREXIT-on-full
         * macro write through the null pointer. Fail through the normal error
         * path so setjmp unwinds and the caller frees the context. */
        output->failed=1;
        ERREXIT(cinfo,JERR_OUT_OF_MEMORY);
        return;
    }
    output->pub.next_output_byte=output->data;
    output->pub.free_in_buffer=output->capacity;
}
static boolean nv12_jpeg_empty_output(j_compress_ptr cinfo) {
    struct nv12_jpeg_output *output=(struct nv12_jpeg_output *)cinfo->dest;
    if (output->failed||!output->data||output->capacity>((size_t)-1)/2) return FALSE;
    size_t used=output->capacity,next=output->capacity*2;
    unsigned char *grown=realloc(output->data,next);
    if (!grown) {
        output->failed=1;
        ERREXIT(cinfo,JERR_OUT_OF_MEMORY);
        return FALSE;
    }
    output->data=grown;output->capacity=next;
    output->pub.next_output_byte=output->data+used;
    output->pub.free_in_buffer=next-used;
    return TRUE;
}
static void nv12_jpeg_term_destination(j_compress_ptr cinfo) {
    struct nv12_jpeg_output *output=(struct nv12_jpeg_output *)cinfo->dest;
    output->size=output->capacity-output->pub.free_in_buffer;
}

/* Persistent compression state and scratch planes reused across liveview frames
 * so steady-state streaming pays zero heap churn and skips rebuilding DQT/DHT
 * tables when dimensions and quality stay unchanged. */
struct nv12_jpeg_encoder {
    struct jpeg_compress_struct cinfo;
    struct nv12_jpeg_error error;
    struct nv12_jpeg_output output;
    unsigned char *scaled;
    size_t scaled_cap;
    unsigned char *cb;
    unsigned char *cr;
    size_t chroma_cap;
    unsigned char *yrow;
    size_t yrow_cap;
    int created;
    int configured;
    unsigned last_w;
    unsigned last_h;
    int last_quality;
};

static int nv12_jpeg_ensure(unsigned char **buf,size_t *cap,size_t need) {
    if (need<=*cap) return 1;
    unsigned char *grown=realloc(*buf,need);
    if (!grown) return 0;
    *buf=grown;*cap=need;return 1;
}

static void nv12_jpeg_encoder_free(struct nv12_jpeg_encoder *enc) {
    if (!enc) return;
    if (enc->created) jpeg_destroy_compress(&enc->cinfo);
    free(enc->output.data);
    free(enc->scaled);
    free(enc->cb);
    free(enc->yrow);
    memset(enc,0,sizeof *enc);
}

/* 2x2 average: one output Y per four input Y, one output CbCr per four input
 * chroma samples.  Output is still tightly packed NV12 in a reusable buffer. */
static int nv12_downsample_2x2_into(const unsigned char *source,unsigned width,unsigned height,
                                    unsigned char **buf,size_t *cap,unsigned *out_width,unsigned *out_height) {
    if ((width&1U)||(height&1U)||width<2||height<2) return 0;
    unsigned w=width/2,h=height/2;
    if ((w&1U)||(h&1U)) return 0;
    size_t luma=(size_t)w*h,chroma=(size_t)w*(h/2);
    if (!nv12_jpeg_ensure(buf,cap,luma+chroma)) return 0;
    unsigned char *out=*buf;
    const unsigned char *y0=source,*y1=source+width;
    unsigned char *dy=out;
    for (unsigned oy=0;oy<h;oy++) {
        for (unsigned ox=0;ox<w;ox++,y0+=2,y1+=2) {
            unsigned sum=(unsigned)y0[0]+y0[1]+y1[0]+y1[1];
            *dy++=(unsigned char)((sum+2)>>2);
        }
        y0+=width;y1+=width;
    }
    unsigned cw=width/2;
    size_t c_stride=(size_t)cw*2;
    const unsigned char *c0=source+(size_t)width*height,*c1=c0+c_stride;
    unsigned char *dc=out+luma;
    for (unsigned oy=0;oy<h/2;oy++) {
        for (unsigned ox=0;ox<w/2;ox++,c0+=4,c1+=4) {
            unsigned cb=(unsigned)c0[0]+c0[2]+c1[0]+c1[2];
            unsigned cr=(unsigned)c0[1]+c0[3]+c1[1]+c1[3];
            *dc++=(unsigned char)((cb+2)>>2);
            *dc++=(unsigned char)((cr+2)>>2);
        }
        c0+=c_stride;c1+=c_stride;
    }
    *out_width=w;*out_height=h;return 1;
}

/* Encode NV12 reusing encoder tables and buffers. On success, *data points to
 * enc->output.data (valid until the next call or nv12_jpeg_encoder_free). */
static int nv12_jpeg_run_cinfo(struct nv12_jpeg_encoder *enc,const unsigned char *y,
                               unsigned w,unsigned h,int clamped_quality) {
    unsigned cw=w/2,ch=h/2;
    struct jpeg_compress_struct *cinfo=&enc->cinfo;
    if (setjmp(enc->error.jump)) {
        enc->configured=0;
        if (enc->created) jpeg_abort_compress(cinfo);
        return 0;
    }
    int need_setup=!enc->created||!enc->configured||enc->last_w!=w||enc->last_h!=h||
                   enc->last_quality!=clamped_quality;
    if (need_setup) {
        if (enc->created) {
            jpeg_destroy_compress(cinfo);
            memset(cinfo,0,sizeof *cinfo);
            enc->created=0;
            enc->configured=0;
        }
        cinfo->err=jpeg_std_error(&enc->error.pub);
        enc->error.pub.error_exit=nv12_jpeg_error_exit;
        enc->error.pub.output_message=nv12_jpeg_silent;
        enc->output.pub.init_destination=nv12_jpeg_init_destination;
        enc->output.pub.empty_output_buffer=nv12_jpeg_empty_output;
        enc->output.pub.term_destination=nv12_jpeg_term_destination;
        jpeg_create_compress(cinfo);
        enc->created=1;
        cinfo->dest=&enc->output.pub;
        cinfo->image_width=w;cinfo->image_height=h;cinfo->input_components=3;
        cinfo->in_color_space=JCS_YCbCr;
        jpeg_set_defaults(cinfo);
        jpeg_set_quality(cinfo,clamped_quality,TRUE);
        cinfo->raw_data_in=TRUE;
        /* Chroma is already subsampled; fancy downsampling would make JPEG8
         * request 16x16 chroma DCT blocks from raw_data_in. */
        cinfo->do_fancy_downsampling=FALSE;
        /* Live view is the only consumer: integer DCT is visually identical at
         * these sizes and markedly cheaper on ARMv7 soft float. */
        cinfo->dct_method=JDCT_IFAST;
        enc->last_w=w;enc->last_h=h;enc->last_quality=clamped_quality;
        enc->configured=1;
    } else {
        cinfo->dest=&enc->output.pub;
    }
    jpeg_start_compress(cinfo,TRUE);
    {
        /* libjpeg 8 requires one complete iMCU row per jpeg_write_raw_data
         * call: max_v_samp_factor * DCTSIZE scanlines (16 for 4:2:0). */
        JSAMPROW y_rows[MAX_SAMP_FACTOR*DCTSIZE],cb_rows[MAX_SAMP_FACTOR*DCTSIZE],
                 cr_rows[MAX_SAMP_FACTOR*DCTSIZE];
        JSAMPARRAY planes[3]={y_rows,cb_rows,cr_rows};
        unsigned v=cinfo->max_v_samp_factor;
        if (v<1||v>MAX_SAMP_FACTOR) { jpeg_abort_compress(cinfo); enc->configured=0; return 0; }
        unsigned lines=v*DCTSIZE,chroma_lines=lines/2;
        unsigned y_stride=(w+15)&~15U,c_stride=(cw+7)&~7U;
        if(!nv12_jpeg_ensure(&enc->yrow,&enc->yrow_cap,(size_t)lines*y_stride)) {
            jpeg_abort_compress(cinfo);enc->configured=0;return 0;
        }
        for (unsigned row=0;row<h;row+=lines) {
            for (unsigned j=0;j<lines;j++) {
                unsigned source_row=row+j<h?row+j:h-1;
                unsigned char *dst=enc->yrow+(size_t)j*y_stride;
                const unsigned char *src=y+(size_t)source_row*w;
                memcpy(dst,src,w);
                if(y_stride>w) memset(dst+w,src[w-1],y_stride-w);
                y_rows[j]=dst;
            }
            for (unsigned j=0;j<chroma_lines;j++) {
                unsigned source_row=row/2+j<ch?row/2+j:ch-1;
                cb_rows[j]=(JSAMPROW)(enc->cb+(size_t)source_row*c_stride);
                cr_rows[j]=(JSAMPROW)(enc->cr+(size_t)source_row*c_stride);
            }
            if (jpeg_write_raw_data(cinfo,planes,lines)!=lines) {
                jpeg_abort_compress(cinfo);enc->configured=0;return 0;
            }
        }
    }
    jpeg_finish_compress(cinfo);
    return !enc->output.failed&&enc->output.data!=NULL;
}

static int nv12_jpeg_encoder_encode(struct nv12_jpeg_encoder *enc,const unsigned char *source,
                                    unsigned width,unsigned height,int quality,int downsample,
                                    const unsigned char **data,unsigned long *size) {
    const unsigned char *y=source;
    unsigned w=width,h=height;
    if (!enc||!source||!data||!size) return 0;
    *data=NULL;*size=0;
    if (downsample) {
        if (!nv12_downsample_2x2_into(source,width,height,&enc->scaled,&enc->scaled_cap,&w,&h)) return 0;
        y=enc->scaled;
    }
    if (!w||!h||(w&1U)||(h&1U)) return 0;
    unsigned cw=w/2,ch=h/2;
    unsigned c_stride=(cw+7)&~7U;
    size_t chroma_plane=(size_t)c_stride*ch;
    if (!nv12_jpeg_ensure(&enc->cb,&enc->chroma_cap,chroma_plane*2)) return 0;
    enc->cr=enc->cb+chroma_plane;
    {
        const unsigned char *c=y+(size_t)w*h;
        unsigned char *pb=enc->cb,*pr=enc->cr;
        for (unsigned row=0;row<ch;row++) {
            for (unsigned x=0;x<cw;x++,c+=2) {
                pb[x]=c[0];
                pr[x]=c[1];
            }
            if (c_stride>cw) {
                memset(pb+cw,pb[cw-1],c_stride-cw);
                memset(pr+cw,pr[cw-1],c_stride-cw);
            }
            pb+=c_stride;pr+=c_stride;
        }
    }
    int clamped_quality=quality<1?1:quality>100?100:quality;
    if (!nv12_jpeg_run_cinfo(enc,y,w,h,clamped_quality)) return 0;
    *data=enc->output.data; *size=enc->output.size;
    return 1;
}

/* One-shot NV12 -> malloc'd JPEG compatibility entry. Caller frees *data. */
static __attribute__((unused)) int nv12_jpeg_encode(
    const unsigned char *source,unsigned width,unsigned height,
    int quality,int downsample,unsigned char **data,unsigned long *size) {
    struct nv12_jpeg_encoder enc={0};
    const unsigned char *out=NULL;unsigned long out_size=0;
    if (!data||!size) return 0;
    *data=NULL;*size=0;
    if (nv12_jpeg_encoder_encode(&enc,source,width,height,quality,downsample,&out,&out_size)) {
        *data=enc.output.data;*size=out_size;
        enc.output.data=NULL;enc.output.capacity=0;
    }
    nv12_jpeg_encoder_free(&enc);
    return *data!=NULL;
}
#endif
