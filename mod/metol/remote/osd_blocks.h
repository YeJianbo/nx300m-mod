/* OSD block compositor: XImage -> 120 blocks of premultiplied RGBA.
 *
 * Lives in its own header so the exact loop the daemon runs can be compiled
 * into an ARM fixture and compared with the previous version, pixel for pixel,
 * without starting X or the worker.
 *
 * Source and mask are walked with a per-row base plus a per-pixel step instead
 * of recomputing `sy*stride + sx*4` and `sy*width + sx` for every pixel: the
 * portrait capture rotates 480x800, so along a row the source moves down a
 * column (step = stride) and the opaque mask moves with it (step = width);
 * landscape is the same shape with steps 4 and 1. The hash term for a pixel is
 * r+g+b+a+4*(x+y); the 4*(x+y) part is constant per block, so it is added once
 * after the loop. Both rewrites are reassociations of uint32 adds, so the hash
 * bits cannot change. */
#ifndef OSD_BLOCKS_H
#define OSD_BLOCKS_H

#include <stdint.h>
#include <string.h>
#include <arpa/inet.h>

enum { OSD_WIDTH=800, OSD_HEIGHT=480, OSD_BW=80, OSD_BH=40,
       OSD_BLOCKS=OSD_WIDTH*OSD_HEIGHT/OSD_BW/OSD_BH };
/* Wire block: coordinates and hash are network order on the wire. */
struct block {
    uint16_t x,y;
    uint32_t hash;
    unsigned char pixels[OSD_BW*OSD_BH*4];
};

static int osd_clamp(int value) { return value<0?0:value>255?255:value; }

/* data/stride describe the XImage (stride = bytes_per_line, may exceed
 * width*4); opaque is a width*height byte mask (non-zero = opaque window);
 * video is packed RGB24 width*height and is only read when overlay is 0. */
static void osd_compose_blocks(const unsigned char *data,int stride,int width,int height,int overlay,
                               const unsigned char *opaque,const unsigned char *video,
                               struct block *frame,uint32_t *hashes) {
    (void)height;
    const int rotated = width==480;
    const int columns = OSD_WIDTH/OSD_BW;
    /* Per-pixel steps along a block row, and the row index multiplier that
     * turns a display row into the source row (portrait capture rotates). */
    const size_t src_step = rotated ? (size_t)stride : 4u;
    const size_t mask_step = rotated ? (size_t)width : 1u;
    const size_t video_step = rotated ? (size_t)width*3u : 3u;
    const size_t src_base = rotated ? 4u : (size_t)stride;
    const size_t mask_base = rotated ? 1u : (size_t)width;
    const size_t video_base = rotated ? 3u : (size_t)width*3u;
    /* sum of 4*(x+y) over one block: 4*(BW*BH*(bx+by) + BH*sum(lx) + BW*sum(ly)) */
    const uint32_t corner = 4u*(uint32_t)(OSD_BH*(OSD_BW*(OSD_BW-1)/2) + OSD_BW*(OSD_BH*(OSD_BH-1)/2));
    for (int bi=0;bi<OSD_BLOCKS;bi++) {
        const int bx=(bi%columns)*OSD_BW, by=(bi/columns)*OSD_BH;
        uint32_t hash=0;
        frame[bi].x=htons((uint16_t)bx); frame[bi].y=htons((uint16_t)by);
        if (overlay) {
            for (int ly=0;ly<OSD_BH;ly++) {
                const int y=by+ly;
                const int color_row=rotated?width-1-y:y;
                const unsigned char *row=data+(size_t)color_row*src_base+(size_t)bx*src_step;
                const unsigned char *row_mask=opaque+(size_t)color_row*mask_base+(size_t)bx*mask_step;
                unsigned char *out=frame[bi].pixels+(size_t)ly*OSD_BW*4;
                /* Addresses are formed from the row base with a bounded index:
                 * the last column of a block row is `row + 79*step`, still inside
                 * the source. The runner form (`src += step` after the body) would
                 * step past the end of the buffer on the portrait path for every
                 * row of the last block column, which C forbids even unused. The
                 * compiler still strength-reduces these to pointer induction. */
                for (int lx=0;lx<OSD_BW;lx++,out+=4) {
                    const unsigned char *src=row+(size_t)lx*src_step;
                    const unsigned char *mask=row_mask+(size_t)lx*mask_step;
                    const int alpha=*mask?255:src[3];
                    unsigned char r=src[2],g=src[1],b=src[0],a=(unsigned char)alpha;
                    /* Fully transparent pixels are premultiplied zero: their hash
                     * is stable and a block that leaves content becomes a zero
                     * block, clearing the client's previous pixels. */
                    if (!a) r=g=b=0;
                    out[0]=r; out[1]=g; out[2]=b; out[3]=a;
                    hash+=r+g+b+a;
                }
            }
        } else {
            for (int ly=0;ly<OSD_BH;ly++) {
                const int y=by+ly;
                const int color_row=rotated?width-1-y:y;
                const unsigned char *row=data+(size_t)color_row*src_base+(size_t)bx*src_step;
                const unsigned char *row_mask=opaque+(size_t)color_row*mask_base+(size_t)bx*mask_step;
                const unsigned char *row_video=video+(size_t)color_row*video_base+(size_t)bx*video_step;
                unsigned char *out=frame[bi].pixels+(size_t)ly*OSD_BW*4;
                for (int lx=0;lx<OSD_BW;lx++,out+=4) {
                    const unsigned char *src=row+(size_t)lx*src_step;
                    const unsigned char *mask=row_mask+(size_t)lx*mask_step;
                    const unsigned char *v=row_video+(size_t)lx*video_step;
                    const int alpha=*mask?255:src[3];
                    const int inv=255-alpha;
                    out[0]=(unsigned char)osd_clamp(src[2]+(v[0]*inv+127)/255);
                    out[1]=(unsigned char)osd_clamp(src[1]+(v[1]*inv+127)/255);
                    out[2]=(unsigned char)osd_clamp(src[0]+(v[2]*inv+127)/255);
                    out[3]=255;
                    hash+=out[0]+out[1]+out[2]+255;
                }
            }
        }
        hash+=corner+4u*(uint32_t)(bx+by)*(uint32_t)(OSD_BW*OSD_BH);
        hashes[bi]=hash;
        frame[bi].hash=htonl(hash);
    }
}

#endif
