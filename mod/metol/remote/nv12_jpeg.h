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
        output->failed=1;
        output->pub.next_output_byte=NULL;
        output->pub.free_in_buffer=0;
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
    if (!grown) {output->failed=1;return FALSE;}
    output->data=grown;output->capacity=next;
    output->pub.next_output_byte=output->data+used;
    output->pub.free_in_buffer=next-used;
    return TRUE;
}
static void nv12_jpeg_term_destination(j_compress_ptr cinfo) {
    struct nv12_jpeg_output *output=(struct nv12_jpeg_output *)cinfo->dest;
    output->size=output->capacity-output->pub.free_in_buffer;
}

/* 2x2 average: one output Y per four input Y, one output CbCr per four input
 * chroma samples.  Output is still tightly packed NV12. */
static int nv12_downsample_2x2(const unsigned char *source,unsigned width,unsigned height,
                               unsigned char **result,unsigned *out_width,unsigned *out_height) {
    if ((width&1U)||(height&1U)||width<2||height<2) return 0;
    unsigned w=width/2,h=height/2;
    if ((w&1U)||(h&1U)) return 0;
    size_t luma=(size_t)w*h,chroma=(size_t)w*(h/2);
    unsigned char *out=malloc(luma+chroma);
    if (!out) return 0;
    const unsigned char *y=source,*c=source+(size_t)width*height;
    for (unsigned oy=0;oy<h;oy++) for (unsigned ox=0;ox<w;ox++) {
        size_t at=(size_t)(oy*2)*width+ox*2;
        unsigned sum=(unsigned)y[at]+y[at+1]+y[at+width]+y[at+width+1];
        out[(size_t)oy*w+ox]=(unsigned char)((sum+2)/4);
    }
    unsigned cw=width/2;
    for (unsigned oy=0;oy<h/2;oy++) for (unsigned ox=0;ox<w/2;ox++) {
        size_t at=((size_t)(oy*2)*cw+ox*2)*2;
        unsigned cb=(unsigned)c[at]+c[at+2]+c[at+cw*2]+c[at+cw*2+2];
        unsigned cr=(unsigned)c[at+1]+c[at+3]+c[at+cw*2+1]+c[at+cw*2+3];
        size_t target=luma+(size_t)oy*w+ox*2;
        out[target]=(unsigned char)((cb+2)/4);
        out[target+1]=(unsigned char)((cr+2)/4);
    }
    *result=out;*out_width=w;*out_height=h;return 1;
}

/* Encode NV12 to a malloc'd JPEG.  Returns 1 on success; caller frees *data. */
static int nv12_jpeg_encode(const unsigned char *source,unsigned width,unsigned height,
                            int quality,int downsample,unsigned char **data,unsigned long *size) {
    unsigned char *scaled=NULL;
    const unsigned char *y=source;
    unsigned w=width,h=height;
    if (!data||!size) return 0;
    *data=NULL;*size=0;
    if (downsample) {
        if (!nv12_downsample_2x2(source,width,height,&scaled,&w,&h)) return 0;
        y=scaled;
    }
    if (!w||!h||(w&1U)||(h&1U)) {free(scaled);return 0;}
    unsigned cw=w/2,ch=h/2;
    const unsigned char *c=y+(size_t)w*h;
    unsigned char *cb=malloc((size_t)cw*ch),*cr=malloc((size_t)cw*ch);
    if (!cb||!cr) {free(scaled);free(cb);free(cr);return 0;}
    for (unsigned row=0;row<ch;row++) for (unsigned column=0;column<cw;column++) {
        size_t at=((size_t)row*cw+column)*2;
        cb[(size_t)row*cw+column]=c[at];
        cr[(size_t)row*cw+column]=c[at+1];
    }
    struct nv12_jpeg_context *context=calloc(1,sizeof *context);
    if (!context) {free(scaled);free(cb);free(cr);return 0;}
    struct jpeg_compress_struct *cinfo=&context->cinfo;
    cinfo->err=jpeg_std_error(&context->error.pub);
    context->error.pub.error_exit=nv12_jpeg_error_exit;
    context->error.pub.output_message=nv12_jpeg_silent;
    context->output.pub.init_destination=nv12_jpeg_init_destination;
    context->output.pub.empty_output_buffer=nv12_jpeg_empty_output;
    context->output.pub.term_destination=nv12_jpeg_term_destination;
    int ok=0;
    if (setjmp(context->error.jump)) goto done;
    jpeg_create_compress(cinfo);
    context->created=1;
    cinfo->dest=&context->output.pub;
    cinfo->image_width=w;cinfo->image_height=h;cinfo->input_components=3;
    cinfo->in_color_space=JCS_YCbCr;
    jpeg_set_defaults(cinfo);
    jpeg_set_quality(cinfo,quality<1?1:quality>100?100:quality,TRUE);
    cinfo->raw_data_in=TRUE;
    /* Chroma is already subsampled; fancy downsampling would make JPEG8
     * request 16x16 chroma DCT blocks from raw_data_in. */
    cinfo->do_fancy_downsampling=FALSE;
    cinfo->dct_method=JDCT_ISLOW;
    jpeg_start_compress(cinfo,TRUE);
    {
        /* libjpeg 8 requires one complete iMCU row per jpeg_write_raw_data
         * call: max_v_samp_factor * DCTSIZE scanlines (16 for 4:2:0). */
        JSAMPROW y_rows[MAX_SAMP_FACTOR*DCTSIZE],cb_rows[MAX_SAMP_FACTOR*DCTSIZE],
                 cr_rows[MAX_SAMP_FACTOR*DCTSIZE];
        JSAMPARRAY planes[3]={y_rows,cb_rows,cr_rows};
        unsigned v=cinfo->max_v_samp_factor;
        if (v<1||v>MAX_SAMP_FACTOR) goto done;
        unsigned lines=v*DCTSIZE,chroma_lines=lines/2;
        for (unsigned row=0;row<h;row+=lines) {
            for (unsigned j=0;j<lines;j++) {
                unsigned source_row=row+j<h?row+j:h-1;
                y_rows[j]=(JSAMPROW)(y+(size_t)source_row*w);
            }
            for (unsigned j=0;j<chroma_lines;j++) {
                unsigned source_row=row/2+j<ch?row/2+j:ch-1;
                cb_rows[j]=(JSAMPROW)(cb+(size_t)source_row*cw);
                cr_rows[j]=(JSAMPROW)(cr+(size_t)source_row*cw);
            }
            if (jpeg_write_raw_data(cinfo,planes,lines)!=lines) goto done;
        }
    }
    jpeg_finish_compress(cinfo);
    ok=1;
done:
    if (context->created) jpeg_destroy_compress(cinfo);
    if (ok&&!context->output.failed) {
        *data=context->output.data;*size=context->output.size;context->output.data=NULL;
    }
    free(context->output.data);
    free(context);
    free(cb);free(cr);free(scaled);
    return ok&&*data!=NULL;
}
#endif
