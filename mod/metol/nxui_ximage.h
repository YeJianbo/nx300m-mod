/* NX300M menu backend: Nuklear layout, FreeType CPU rasterization, core X11
 * upload. No server-side pixmap, glyph rendering, Render composite or readback.
 * Set the unused high byte explicitly too; every menu pixel is opaque without
 * a viewer repairing its alpha. The physical scanout format remains unverified.
 */
#ifndef NXUI_XIMAGE_H
#define NXUI_XIMAGE_H
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/keysym.h>
#include <ft2build.h>
#include FT_FREETYPE_H
#include FT_SIZES_H
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <limits.h>
#include <sys/mman.h>
#include <sys/shm.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

typedef unsigned long XShmSeg;
typedef struct {
    XShmSeg shmseg;
    int shmid;
    char *shmaddr;
    Bool readOnly;
} XShmSegmentInfo;
extern Bool XShmQueryExtension(Display *);
extern XImage *XShmCreateImage(Display *, Visual *, unsigned int, int, char *, XShmSegmentInfo *, unsigned int, unsigned int);
extern Bool XShmAttach(Display *, XShmSegmentInfo *);
extern Bool XShmDetach(Display *, XShmSegmentInfo *);
extern Bool XShmPutImage(Display *, Drawable, GC, XImage *, int, int, int, int, unsigned int, unsigned int, Bool);

static int nx_shm_error_seen;
static int nx_shm_err_handler(Display *dpy, XErrorEvent *ev) {
    (void)dpy; (void)ev;
    nx_shm_error_seen = 1;
    return 0;
}

/* Per-frame phase timing, off unless the panel runs with NX_PANEL_TRACE=1.
 * The counters separate damage detection, software rasterization and the
 * rotated XImage upload so a slow frame can be attributed instead of guessed. */
static int nx_cpu_timing;
/* Trace-only accounting for one whole UI rebuild: how many width() calls the
 * frame made and how much time they cost, next to the per-block timings the
 * panel emits in PANEL_UI. */
static unsigned long long nx_cpu_measure_calls, nx_cpu_measure_runes;
/* Trace-only: glyphs that had to be rasterized again, i.e. cache thrash. */
static unsigned long long nx_cpu_glyph_rasterized, nx_cpu_glyph_us;
static unsigned long long nx_cpu_us(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts)) return 0;
    return (unsigned long long)ts.tv_sec * 1000000ULL + (unsigned long long)ts.tv_nsec / 1000;
}

struct nx_cpu_glyph {
    nk_rune rune;
    unsigned used;
    int valid, advance, left, top;
    unsigned w, h;
    unsigned char *coverage;
};
typedef struct XFont {
    FT_Size ft, latin;
    unsigned serial;
    int ascent, height;
    struct nk_user_font handle;
    /* Four-way bounded cache plus direct O(1) ASCII slot table. */
    unsigned clock;
    struct nx_cpu_glyph *ascii[128];
    struct nx_cpu_glyph glyphs[256][4];
} XFont;
/* The panel is single-threaded. Share the parsed face and file mapping,
 * but keep a FreeType size and bitmap cache for each UI font. */
static FT_Library nx_cpu_library;
static struct nx_cpu_face {
    struct nx_cpu_face *next;
    FT_Face face;
    void *mapping;
    size_t bytes;
    unsigned users;
    char path[];
} *nx_cpu_faces;

static void nx_cpu_release_size(FT_Size size) {
    if (!size) return;
    struct nx_cpu_face **link = &nx_cpu_faces;
    while ((*link)->face != size->face) link = &(*link)->next;
    struct nx_cpu_face *file = *link;
    if (--file->users) {
        FT_Done_Size(size);
        return;
    }
    *link = file->next;
    FT_Done_Face(file->face);
    munmap(file->mapping, file->bytes);
    free(file);
    if (!nx_cpu_faces) {
        FT_Done_FreeType(nx_cpu_library);
        nx_cpu_library = NULL;
    }
}
static FT_Size nx_cpu_acquire_size(const char *path, unsigned pixels) {
    struct nx_cpu_face *file = nx_cpu_faces;
    while (file && strcmp(file->path, path)) file = file->next;
    FT_Size size;
    if (file) {
        if (FT_New_Size(file->face, &size)) return NULL;
    } else {
        int fd = open(path, O_RDONLY | O_CLOEXEC);
        if (fd < 0) return NULL;
        off_t bytes = lseek(fd, 0, SEEK_END);
        if (bytes <= 0 || bytes > LONG_MAX) { close(fd); return NULL; }
        void *addr = mmap(NULL, (size_t)bytes, PROT_READ, MAP_PRIVATE, fd, 0);
        close(fd);
        if (addr == MAP_FAILED) return NULL;
        size_t len = strlen(path) + 1;
        file = calloc(1, sizeof *file + len);
        if (!file || (!nx_cpu_library && FT_Init_FreeType(&nx_cpu_library)) ||
            FT_New_Memory_Face(nx_cpu_library, addr, (FT_Long)bytes, 0, &file->face)) {
            if (nx_cpu_library && !nx_cpu_faces) {
                FT_Done_FreeType(nx_cpu_library);
                nx_cpu_library = NULL;
            }
            munmap(addr, (size_t)bytes);
            free(file);
            return NULL;
        }
        memcpy(file->path, path, len);
        file->mapping = addr;
        file->bytes = (size_t)bytes;
        file->next = nx_cpu_faces;
        nx_cpu_faces = file;
        size = file->face->size;
    }
    ++file->users;
    if (FT_Activate_Size(size) || FT_Set_Pixel_Sizes(file->face, 0, pixels)) {
        nx_cpu_release_size(size);
        return NULL;
    }
    return size;
}
struct nx_cpu_box { int left,top,right,bottom; };
enum { NX_CPU_MAX_DAMAGE = 8 };
struct nx_cpu_frame { unsigned char *data; size_t size,capacity; };
struct nx_cpu_record {
    unsigned span,bytes,type,revision;
    struct nx_cpu_box clip,bounds;
};
typedef struct XSurface {
    Display *dpy;
    int screen, present_failed;
    GC gc;
    unsigned int w, h, alloc_w, alloc_h, alloc_bpl, presents;
    int rotated_ready, image_valid, force_full, skip_put;
    unsigned full_uploads, partial_uploads, skipped_uploads;
    unsigned long long uploaded_pixels;
    unsigned long long raster_pixels;
    unsigned long long last_damage_us, last_raster_us, last_upload_us;
    unsigned long long last_rotate_us, last_put_us, last_flush_us;
    unsigned long long last_raster_pixels, last_upload_pixels;
    unsigned long long last_changed_pixels, last_fill_rows;
    struct nx_cpu_frame previous,current;
    struct nx_cpu_box damage_rects[NX_CPU_MAX_DAMAGE];
    int damage_count;
    uint32_t clear_color;
    uint32_t *pixels;
    void *pixels_raw, *image_raw;
    XImage *image;
    XShmSegmentInfo shm_info;
    int shm_ready, shm_pending_sync;
    int left, top, right, bottom;
    /* Premultiplied ARGB32 output for the translucent HUD. The stock panel
     * surface is opaque (0xff alpha everywhere); only the floating LUT HUD
     * turns this on, so classic 800x480 and every IMAGE-copied menu keep their
     * exact previous pixel bytes. The high byte is consumed by the camera's
     * hardware OSD as alpha and composited over the liveview plane. */
    int translucent;
} XSurface;
static struct { Display *dpy; struct nk_context ctx; XSurface *surf; } xlib;
struct nx_cpu_image { unsigned w,h;const uint32_t *pixels; unsigned revision; };

static int nx_cpu_rune(const char *text, int size, nk_rune *rune) {
    int length = nk_utf_decode(text, rune, size);
    if (length <= 0) { *rune = 0xfffd; return 1; }
    return length;
}
static struct nx_cpu_glyph *nx_cpu_get_glyph(XFont *font, nk_rune rune) {
    if (rune < 128u) {
        struct nx_cpu_glyph *fast = font->ascii[rune];
        if (fast && fast->valid && fast->rune == rune) {
            fast->used = ++font->clock;
            return fast;
        }
    }
    struct nx_cpu_glyph *set=font->glyphs[(unsigned)rune%256u],*slot=&set[0];
    for(unsigned i=0;i<4;i++) {
        if(set[i].valid&&set[i].rune==rune){
            set[i].used=++font->clock;
            if(rune<128u)font->ascii[rune]=&set[i];
            return &set[i];
        }
        if(!set[i].valid||(slot->valid&&set[i].used<slot->used))slot=&set[i];
    }
    if(slot->valid&&slot->rune<128u&&font->ascii[slot->rune]==slot)font->ascii[slot->rune]=NULL;
    free(slot->coverage);memset(slot,0,sizeof *slot);
    slot->rune=rune;slot->used=++font->clock;slot->valid=1;
    unsigned long long glyph_probe=nx_cpu_timing?nx_cpu_us():0;
    if(rune<128u)font->ascii[rune]=slot;
    const FT_Int32 flags=FT_LOAD_RENDER|FT_LOAD_TARGET_NORMAL;
    /* A cache hit needs no face switch. On a miss, activate the exact
     * size before loading either the Latin glyph or its SDIC fallback. */
    FT_Face face=font->ft->face;
    FT_Size latin=font->latin;
    FT_UInt latin_index=latin&&rune<0x0370?FT_Get_Char_Index(latin->face,rune):0;
    if(latin_index&&(latin->face->size==latin||!FT_Activate_Size(latin))&&
       !FT_Load_Glyph(latin->face,latin_index,flags))face=latin->face;
    else if((face->size!=font->ft&&FT_Activate_Size(font->ft))||FT_Load_Char(face,rune,flags))return slot;
    FT_GlyphSlot glyph=face->glyph;FT_Bitmap *bitmap=&glyph->bitmap;
    slot->advance=glyph->advance.x>>6;slot->left=glyph->bitmap_left;slot->top=glyph->bitmap_top;
    slot->w=bitmap->width;slot->h=bitmap->rows;
    if(nx_cpu_timing&&slot->w&&slot->h)nx_cpu_glyph_rasterized++;
    if(!slot->w||!slot->h)return slot;
    slot->coverage=malloc((size_t)slot->w*slot->h);
    if(!slot->coverage)return slot;
    for(unsigned y=0;y<slot->h;y++) {
        const unsigned char *row=bitmap->buffer+(bitmap->pitch>=0?y:slot->h-1-y)*abs(bitmap->pitch);
        for(unsigned x=0;x<slot->w;x++)
            slot->coverage[(size_t)y*slot->w+x]=bitmap->pixel_mode==FT_PIXEL_MODE_MONO?
                ((row[x>>3]&(0x80>>(x&7)))?255:0):row[x];
    }
    if(nx_cpu_timing)nx_cpu_glyph_us+=nx_cpu_us()-glyph_probe;
    return slot;
}
/* Counters for one UI rebuild: how many width() calls the frame made and how
 * many runes they walked, plus glyphs that had to be rasterized again. Counts
 * are deterministic; per-call wall time is not, because a shared host preempts
 * the measured region at random and inflates whichever call is in flight. */
static float nx_cpu_text_width(nk_handle handle, float height, const char *text, int length) {
    XFont *font = handle.ptr; int advance = 0, offset = 0; nk_rune rune;
    (void)height;
    while (text && offset < length) {
        unsigned char c = (unsigned char)text[offset];
        if (c < 0x80u) {
            offset++;
            struct nx_cpu_glyph *fast = font->ascii[c];
            if (fast && fast->valid && fast->rune == c) {
                fast->used = ++font->clock;
                advance += fast->advance;
            } else advance += nx_cpu_get_glyph(font, c)->advance;
        } else {
            offset += nx_cpu_rune(text + offset, length - offset, &rune);
            advance += nx_cpu_get_glyph(font, rune)->advance;
        }
    }
    if (nx_cpu_timing) {
        nx_cpu_measure_calls++;
        nx_cpu_measure_runes += (unsigned long long)offset;
    }
    return (float)advance;
}
static XFont *nx_cpu_font_sized(const char *path, unsigned pixels) {
    XFont *font = calloc(1, sizeof *font);
    if (!font) return NULL;
    font->ft = nx_cpu_acquire_size(path, pixels);
    if (!font->ft) { free(font); return NULL; }
    font->ascent = (font->ft->metrics.ascender + 63) >> 6;
    font->height = (font->ft->metrics.height + 63) >> 6;
    font->handle.userdata = nk_handle_ptr(font);
    font->handle.height = (float)font->height;
    font->handle.width = nx_cpu_text_width;
    return font;
}
static XFont *nx_cpu_font_with_latin(const char *path,unsigned pixels,const char *latin_path) {
    XFont *font=nx_cpu_font_sized(path,pixels);
    if(!font)return NULL;
    font->latin=nx_cpu_acquire_size(latin_path,pixels);
    return font;
}
static XFont *nx_cpu_font(const char *path) {return nx_cpu_font_sized(path,28);}
static XFont *nk_xfont_create(Display *dpy, const char *name) {
    (void)dpy; (void)name;
    return nx_cpu_font("/usr/share/fonts/SDIC_GP_US_20120720.ttf");
}
static void nk_xfont_del(Display *dpy, XFont *font) {
    (void)dpy;
    if (!font) return;
    for(unsigned i=0;i<256;i++)for(unsigned j=0;j<4;j++)free(font->glyphs[i][j].coverage);
    nx_cpu_release_size(font->latin);
    nx_cpu_release_size(font->ft);
    free(font);
}
static void nk_xsurf_free_image(XSurface *s) {
    if (s->shm_ready) {
        XShmDetach(s->dpy, &s->shm_info);
        XSync(s->dpy, False);
        if (s->shm_info.shmaddr && s->shm_info.shmaddr != (char *)-1) shmdt(s->shm_info.shmaddr);
        if (s->image) s->image->data = NULL;
        s->shm_ready = 0;
        s->shm_pending_sync = 0;
    }
    if (s->image) { s->image->data = NULL; XDestroyImage(s->image); s->image = NULL; }
    free(s->image_raw); s->image_raw = NULL;
    free(s->pixels_raw); s->pixels_raw = NULL;
    s->pixels = NULL;
    s->alloc_w = s->alloc_h = s->alloc_bpl = 0;
}
/* Samsung NX300M (X.Org 1.9.3) 实机在窗口映射后，局部 XShmPutImage 无法触发硬件屏幕刷新
 * （含单联合框，均复现"选择界面卡死、仅确认/返回有响应"）；仅走已实测稳定的 XPutImage。 */
static int nk_xsurf_shm_attach(XSurface *s, unsigned int w, unsigned int h) {
    (void)s; (void)w; (void)h;
    return 0;
}
static void nk_xsurf_resize(XSurface *s, unsigned int w, unsigned int h) {
    if (s->w == w && s->h == h && s->image) return;
    if (!w || !h || w > 800 || h > 800) { s->present_failed = 1; return; }
    /* Retain capacity for the drawer, but pack the visible rotated rows at
     * their own stride. A size change always invalidates the entire image. */
    int visible_bpl = (int)((h * 4u + 63u) & ~63u);
    if (s->image && w <= s->alloc_w && h <= s->alloc_h && !s->present_failed) {
        s->w = w; s->h = h;
        s->image->width = (int)h;
        s->image->height = (int)w;
        s->image->bytes_per_line = visible_bpl;
        s->rotated_ready = s->image_valid = 0;
        s->left = s->top = 0; s->right = (int)w; s->bottom = (int)h;
        return;
    }
    nk_xsurf_free_image(s);
    unsigned int alloc_w = w;
    unsigned int alloc_h = (s->translucent && w == 800u && h < 344u) ? 344u : h;
    unsigned int aligned_bpl = ((alloc_h * 4u) + 63u) & ~63u;
    size_t px_bytes = (size_t)alloc_w * alloc_h * sizeof *s->pixels;
    size_t img_bytes = (size_t)alloc_w * aligned_bpl;
    /* Keep the unused part of the drawer reserve demand-zero on first open. */
    s->pixels_raw = calloc(1, px_bytes + 63u);
    s->image_raw = calloc(1, img_bytes + 63u);
    if (!s->pixels_raw || !s->image_raw) { nk_xsurf_free_image(s); s->present_failed = 1; return; }
    s->pixels = (uint32_t *)(((uintptr_t)s->pixels_raw + 63u) & ~(uintptr_t)63u);
    if (!nk_xsurf_shm_attach(s, w, h)) {
        s->image = XCreateImage(s->dpy, DefaultVisual(s->dpy, s->screen),
            DefaultDepth(s->dpy, s->screen), ZPixmap, 0, NULL, h, w, 32, visible_bpl);
        if (!s->image) { nk_xsurf_free_image(s); s->present_failed = 1; return; }
        /* Verified camera layout; reject other storage instead of uploading a
         * misencoded frame. Xvfb also uses this format in the ARM checks. */
        if (s->image->bits_per_pixel != 32 || s->image->byte_order != LSBFirst ||
            s->image->red_mask != 0xff0000 || s->image->green_mask != 0xff00 || s->image->blue_mask != 0xff ||
            s->image->bytes_per_line < (int)h * 4) { nk_xsurf_free_image(s); s->present_failed = 1; return; }
        s->image->data = (char *)(((uintptr_t)s->image_raw + 63u) & ~(uintptr_t)63u);
    }
    s->w = w; s->h = h;
    s->alloc_w = alloc_w; s->alloc_h = alloc_h; s->alloc_bpl = aligned_bpl;
    s->rotated_ready = s->image_valid = 0;
    s->left = s->top = 0; s->right = (int)w; s->bottom = (int)h;
}
/* 在 [0, 65025] 区间与 (t + 127) / 255 逐值严格相等，避免 Cortex-A9 软件除法。 */
static inline unsigned nx_div255_round(unsigned t) {
    unsigned u = t + 128u;
    return (u + (u >> 8)) >> 8;
}
static void nx_cpu_pixel(XSurface *s, int x, int y, struct nk_color c, unsigned coverage) {
    if (x < s->left || y < s->top || x >= s->right || y >= s->bottom) return;
    uint32_t *pixel = s->pixels + (size_t)y * s->w + x;
    unsigned a = nx_div255_round(coverage * c.a), inv = 255u - a;
    if (!a) return;
    if (!s->translucent) {
        if (a == 255u) { *pixel = 0xff000000u | ((uint32_t)c.r<<16) | ((uint32_t)c.g<<8) | c.b; return; }
        uint32_t px = *pixel;
        unsigned r = nx_div255_round(c.r*a + ((px>>16)&255u)*inv);
        unsigned g = nx_div255_round(c.g*a + ((px>>8)&255u)*inv);
        unsigned b = nx_div255_round(c.b*a + (px&255u)*inv);
        *pixel = 0xff000000u | (r<<16) | (g<<8) | b;
        return;
    }
    /* Premultiplied ARGB32 SrcOver. The destination is already premultiplied,
     * so the blend is c*a + d*(1-a) on every channel including alpha. */
    if (a == 255u) {
        *pixel = 0xff000000u | ((uint32_t)c.r<<16) | ((uint32_t)c.g<<8) | c.b;
        return;
    }
    uint32_t px = *pixel;
    unsigned da = px >> 24, dr = (px>>16)&255u, dg = (px>>8)&255u, db = px&255u;
    unsigned out_a = a + nx_div255_round(da * inv);
    unsigned out_r = nx_div255_round((unsigned)c.r*a + dr*inv);
    unsigned out_g = nx_div255_round((unsigned)c.g*a + dg*inv);
    unsigned out_b = nx_div255_round((unsigned)c.b*a + db*inv);
    if (out_a > 255u) out_a = 255u;
    *pixel = (out_a << 24) | (out_r << 16) | (out_g << 8) | out_b;
}
static int nx_cpu_corner_inset(int radius,int row,int height) {
    int dy=row<radius?radius-1-row:(row>=height-radius?row-(height-radius):0);
    if(!dy)return 0;
    int dx=radius-1,dy_squared=dy*dy,rr=radius*radius;
    while(dx*dx+dy_squared>=rr)--dx;
    return radius-1-dx;
}
static uint32_t nx_cpu_blend_word(uint32_t dst,struct nk_color c,int translucent);
/* Whole clipped rect known to lie over one pure background word (freshly
 * cleared damage rows): blend once and store the same word in every row.
 * Other cases keep the exact per-pixel loop below. */
struct nx_cpu_solid_bg { int top; uint32_t word; };
static void nx_cpu_rect(XSurface *s, int x, int y, int w, int h, int round, struct nk_color c, const struct nx_cpu_solid_bg *solid) {
    int r = NK_MIN(round, NK_MIN(w/2, h/2));
    if (!c.a) return;
    int top = NK_MAX(y, s->top), bottom = NK_MIN(y+h, s->bottom);
    int left = NK_MAX(x, s->left), right = NK_MIN(x+w, s->right);
    if (left >= right || top >= bottom) return;
    unsigned a=c.a, inv=255u-a;
    unsigned src_r=c.r*a, src_g=c.g*a, src_b=c.b*a;
    uint32_t opaque_color = 0xff000000u|((uint32_t)c.r<<16)|((uint32_t)c.g<<8)|c.b;
    if (solid && a != 255u && top >= solid->top) {
        uint32_t word=nx_cpu_blend_word(solid->word,c,s->translucent);
        for (int j=top; j<bottom; j++) {
            int inset=nx_cpu_corner_inset(r,j-y,h);
            int first=NK_MAX(left,x+inset),last=NK_MIN(right,x+w-inset);
            uint32_t *row = s->pixels + (size_t)j*s->w;
            for (int i=first; i<last; i++) row[i]=word;
        }
        return;
    }
    unsigned src_a=s->translucent?a:255u;
    uint32_t empty_color=(src_a<<24)|(nx_div255_round(src_r)<<16)|
        (nx_div255_round(src_g)<<8)|nx_div255_round(src_b);
    for (int j=top; j<bottom; j++) {
        int inset=nx_cpu_corner_inset(r,j-y,h);
        int first=NK_MAX(left,x+inset),last=NK_MIN(right,x+w-inset);
        uint32_t *row = s->pixels + (size_t)j*s->w;
        /* Fully covered opaque pixels replace the destination on both surfaces. */
        if (a==255u) {
            for (int i=first; i<last; i++) row[i]=opaque_color;
            continue;
        }
        for (int i=first; i<last; i++) {
            uint32_t px=row[i];
            /* The fade is drawn over cleared damage. Source-over an empty
             * pixel is just the premultiplied tint shared by this row. */
            if (!px) { row[i]=empty_color; continue; }
            unsigned out_a=s->translucent ? a+nx_div255_round((px>>24)*inv) : 255u;
            unsigned out_r=nx_div255_round(src_r+((px>>16)&255u)*inv);
            unsigned out_g=nx_div255_round(src_g+((px>>8)&255u)*inv);
            unsigned out_b=nx_div255_round(src_b+(px&255u)*inv);
            row[i]=(out_a<<24)|(out_r<<16)|(out_g<<8)|out_b;
        }
    }
}
/* One source-over word over a constant destination. Exactly the arithmetic
 * nx_cpu_rect() applies per pixel, so a bulk row fill and the per-pixel blend
 * produce the same bytes including the premultiplied alpha byte. */
static uint32_t nx_cpu_blend_word(uint32_t dst,struct nk_color c,int translucent) {
    unsigned a=c.a, inv=255u-a, px=dst;
    unsigned out_a=translucent?a+nx_div255_round((px>>24)*inv):255u;
    unsigned out_r=nx_div255_round((unsigned)c.r*a+((px>>16)&255u)*inv);
    unsigned out_g=nx_div255_round((unsigned)c.g*a+((px>>8)&255u)*inv);
    unsigned out_b=nx_div255_round((unsigned)c.b*a+(px&255u)*inv);
    if(out_a>255u)out_a=255u;
    return (out_a<<24)|(out_r<<16)|(out_g<<8)|out_b;
}
/* The carousel backdrop is a full-width translucent ramp drawn over a damage
 * box that was just cleared, so every pixel in the row still holds the same
 * background word: compute the blend once per row and store it. */
static void nx_cpu_row_fill(XSurface *s,int y,int first,int last,struct nk_color c,
    uint32_t background) {
    if(first>=last)return;
    uint32_t word=nx_cpu_blend_word(background,c,s->translucent);
    uint32_t *row=s->pixels+(size_t)y*s->w;
    s->last_fill_rows++;
    for(int i=first;i<last;i++)row[i]=word;
}
/* A command whose colour is fully transparent draws nothing, so it must not
 * disqualify the untouched-damage fast path. */
static int nx_cpu_invisible(const struct nk_command *cmd) {
    switch(cmd->type) {
    case NK_COMMAND_RECT_FILLED:
        return ((const struct nk_command_rect_filled *)cmd)->color.a==0;
    case NK_COMMAND_RECT_MULTI_COLOR: {
        const struct nk_command_rect_multi_color *c=(const void *)cmd;
        return c->left.a==0&&c->right.a==0&&c->top.a==0&&c->bottom.a==0;
    }
    case NK_COMMAND_RECT: return ((const struct nk_command_rect *)cmd)->color.a==0;
    case NK_COMMAND_LINE: return ((const struct nk_command_line *)cmd)->color.a==0;
    case NK_COMMAND_TRIANGLE_FILLED: return ((const struct nk_command_triangle_filled *)cmd)->color.a==0;
    case NK_COMMAND_CIRCLE_FILLED: return ((const struct nk_command_circle_filled *)cmd)->color.a==0;
    case NK_COMMAND_TEXT: return ((const struct nk_command_text *)cmd)->foreground.a==0;
    default: return 0;
    }
}
static void nx_cpu_rounded_stroke(XSurface *s,const struct nk_command_rect *c,const struct nx_cpu_solid_bg *solid) {
    int n=c->line_thickness;
    int radius=NK_MIN(c->rounding,NK_MIN(c->w/2,c->h/2));
    for(int y=NK_MAX(c->y,s->top);y<NK_MIN(c->y+c->h,s->bottom);y++){
        int row=y-c->y;
        int outer=nx_cpu_corner_inset(radius,row,c->h);
        if(row<n||row>=c->h-n||c->w<=2*n){
            nx_cpu_rect(s,c->x+outer,y,c->w-2*outer,1,0,c->color,solid);
        }else{
            int inner=n+nx_cpu_corner_inset(NK_MAX(radius-n,0),row-n,c->h-2*n);
            nx_cpu_rect(s,c->x+outer,y,inner-outer,1,0,c->color,solid);
            nx_cpu_rect(s,c->x+c->w-inner,y,inner-outer,1,0,c->color,solid);
        }
    }
}
static void nx_cpu_line(XSurface *s, int x, int y, int ex, int ey, int thickness, struct nk_color c) {
    int dx=abs(ex-x), sx=x<ex?1:-1, dy=-abs(ey-y), sy=y<ey?1:-1, err=dx+dy;
    int size=NK_MAX(thickness,1);
    for (;;) {
        nx_cpu_rect(s,x-size/2,y-size/2,size,size,0,c,NULL);
        if (x==ex && y==ey) break;
        int e=2*err;
        if (e>=dy) {err+=dy;x+=sx;} if (e<=dx) {err+=dx;y+=sy;}
    }
}
static long nx_cpu_edge(struct nk_vec2i a, struct nk_vec2i b, int x, int y) {
    return (long)(x-a.x)*(b.y-a.y)-(long)(y-a.y)*(b.x-a.x);
}
static void nx_cpu_triangle(XSurface *s, const struct nk_command_triangle_filled *t) {
    for (int y=NK_MAX(s->top,NK_MIN(t->a.y,NK_MIN(t->b.y,t->c.y))); y<NK_MIN(s->bottom,NK_MAX(t->a.y,NK_MAX(t->b.y,t->c.y))+1); y++)
        for (int x=NK_MAX(s->left,NK_MIN(t->a.x,NK_MIN(t->b.x,t->c.x))); x<NK_MIN(s->right,NK_MAX(t->a.x,NK_MAX(t->b.x,t->c.x))+1); x++) {
            long a=nx_cpu_edge(t->a,t->b,x,y),b=nx_cpu_edge(t->b,t->c,x,y),c=nx_cpu_edge(t->c,t->a,x,y);
            if ((a>=0 && b>=0 && c>=0) || (a<=0 && b<=0 && c<=0)) nx_cpu_pixel(s,x,y,t->color,255);
        }
}
static void nx_cpu_text(XSurface *s, const struct nk_command_text *t) {
    XFont *font=t->font->userdata.ptr; int pen=t->x, offset=0; nk_rune rune;
    struct nk_color c=t->foreground;
    if (!c.a) return;
    uint32_t fg=0xff000000u|((uint32_t)c.r<<16)|((uint32_t)c.g<<8)|c.b;
    int opaque=(c.a==255);
    while (offset<t->length) {
        unsigned char ch=(unsigned char)t->string[offset];
        struct nx_cpu_glyph *glyph=NULL;
        if(ch<0x80u){offset++;if(font->ascii[ch]&&font->ascii[ch]->valid&&font->ascii[ch]->rune==ch){font->ascii[ch]->used=++font->clock;glyph=font->ascii[ch];}else glyph=nx_cpu_get_glyph(font,ch);}
        else{offset+=nx_cpu_rune(t->string+offset,t->length-offset,&rune);glyph=nx_cpu_get_glyph(font,rune);}
        int gx=pen+glyph->left,gy=t->y+font->ascent-glyph->top;
        if(glyph->coverage) {
            int y0=NK_MAX(s->top-gy,0), y1=NK_MIN(s->bottom-gy,(int)glyph->h);
            int x0=NK_MAX(s->left-gx,0), x1=NK_MIN(s->right-gx,(int)glyph->w);
            if(x0<x1&&y0<y1) {
                for(int y=y0;y<y1;y++) {
                    const unsigned char *crow=glyph->coverage+(size_t)y*glyph->w;
                    uint32_t *prow=s->pixels+(size_t)(gy+y)*s->w+gx;
                    if(opaque && !s->translucent) {
                        for(int x=x0;x<x1;x++) {
                            unsigned a=crow[x];
                            if(!a)continue;
                            if(a==255){prow[x]=fg;continue;}
                            unsigned inv=255u-a; uint32_t px=prow[x];
                            unsigned r=nx_div255_round(c.r*a+((px>>16)&255u)*inv);
                            unsigned g=nx_div255_round(c.g*a+((px>>8)&255u)*inv);
                            unsigned b=nx_div255_round(c.b*a+(px&255u)*inv);
                            prow[x]=0xff000000u|(r<<16)|(g<<8)|b;
                        }
                    } else if (opaque) {
                        /* Full coverage replaces the destination. Blend only
                         * the antialiased edge into the premultiplied surface. */
                        for(int x=x0;x<x1;x++) {
                            unsigned cover=crow[x];
                            if(!cover)continue;
                            if(cover==255){prow[x]=fg;continue;}
                            uint32_t px=prow[x];
                            unsigned inv=255u-cover;
                            unsigned da=px>>24, dr=(px>>16)&255u, dg=(px>>8)&255u, db=px&255u;
                            unsigned out_a=cover+nx_div255_round(da*inv);
                            unsigned out_r=nx_div255_round((unsigned)c.r*cover+dr*inv);
                            unsigned out_g=nx_div255_round((unsigned)c.g*cover+dg*inv);
                            unsigned out_b=nx_div255_round((unsigned)c.b*cover+db*inv);
                            if(out_a>255u)out_a=255u;
                            prow[x]=(out_a<<24)|(out_r<<16)|(out_g<<8)|out_b;
                        }
                    } else {
                        for(int x=x0;x<x1;x++) {
                            unsigned cover=crow[x];
                            if(!cover)continue;
                            unsigned a=nx_div255_round(cover*c.a), inv=255u-a;
                            if(!a)continue;
                            if(a==255){prow[x]=fg;continue;}
                            uint32_t px=prow[x];
                            if(!s->translucent) {
                                unsigned r=nx_div255_round(c.r*a+((px>>16)&255u)*inv);
                                unsigned g=nx_div255_round(c.g*a+((px>>8)&255u)*inv);
                                unsigned b=nx_div255_round(c.b*a+(px&255u)*inv);
                                prow[x]=0xff000000u|(r<<16)|(g<<8)|b;
                            } else {
                                unsigned da=px>>24, dr=(px>>16)&255u, dg=(px>>8)&255u, db=px&255u;
                                unsigned out_a=a+nx_div255_round(da*inv);
                                unsigned out_r=nx_div255_round((unsigned)c.r*a+dr*inv);
                                unsigned out_g=nx_div255_round((unsigned)c.g*a+dg*inv);
                                unsigned out_b=nx_div255_round((unsigned)c.b*a+db*inv);
                                if(out_a>255u)out_a=255u;
                                prow[x]=(out_a<<24)|(out_r<<16)|(out_g<<8)|out_b;
                            }
                        }
                    }
                }
            }
        }
        pen+=glyph->advance;
    }
}
static struct nx_cpu_box nx_cpu_intersect(struct nx_cpu_box a,struct nx_cpu_box b) {
    return (struct nx_cpu_box){NK_MAX(a.left,b.left),NK_MAX(a.top,b.top),
                              NK_MIN(a.right,b.right),NK_MIN(a.bottom,b.bottom)};
}
static void nx_cpu_damage_add(struct nx_cpu_box *a,struct nx_cpu_box b) {
    if(b.right<=b.left||b.bottom<=b.top)return;
    a->left=NK_MIN(a->left,b.left);a->top=NK_MIN(a->top,b.top);
    a->right=NK_MAX(a->right,b.right);a->bottom=NK_MAX(a->bottom,b.bottom);
}
static void nx_cpu_damage_push(struct nx_cpu_box *rects,int *count,struct nx_cpu_box b) {
    if(b.right<=b.left||b.bottom<=b.top)return;
    for(;;) {
        int merged=0;
        for(int i=0;i<*count;i++) {
            struct nx_cpu_box r=rects[i];
            if(b.left>=r.left&&b.top>=r.top&&b.right<=r.right&&b.bottom<=r.bottom)return;
            if(r.left>=b.left&&r.top>=b.top&&r.right<=b.right&&r.bottom<=b.bottom) {
                rects[i]=rects[--(*count)];merged=1;break;
            }
            int overlap=!(b.right<=r.left||b.left>=r.right||b.bottom<=r.top||b.top>=r.bottom);
            struct nx_cpu_box u={NK_MIN(r.left,b.left),NK_MIN(r.top,b.top),NK_MAX(r.right,b.right),NK_MAX(r.bottom,b.bottom)};
            long long waste=(long long)(u.right-u.left)*(u.bottom-u.top)-(long long)(r.right-r.left)*(r.bottom-r.top)-(long long)(b.right-b.left)*(b.bottom-b.top);
            if(overlap||waste<=2048){b=u;rects[i]=rects[--(*count)];merged=1;break;}
        }
        if(merged)continue;
        if(*count<NX_CPU_MAX_DAMAGE){rects[(*count)++]=b;return;}
        /* Full: merge the least-wasteful pair (with b or existing) and re-normalize. */
        int best_i=0;long long best_waste=LLONG_MAX;
        for(int i=0;i<*count;i++) {
            struct nx_cpu_box r=rects[i];
            struct nx_cpu_box u={NK_MIN(r.left,b.left),NK_MIN(r.top,b.top),NK_MAX(r.right,b.right),NK_MAX(r.bottom,b.bottom)};
            long long w=(long long)(u.right-u.left)*(u.bottom-u.top)-(long long)(r.right-r.left)*(r.bottom-r.top)-(long long)(b.right-b.left)*(b.bottom-b.top);
            if(w<best_waste){best_waste=w;best_i=i;}
        }
        struct nx_cpu_box r=rects[best_i];
        b=(struct nx_cpu_box){NK_MIN(r.left,b.left),NK_MIN(r.top,b.top),NK_MAX(r.right,b.right),NK_MAX(r.bottom,b.bottom)};
        rects[best_i]=rects[--(*count)];
    }
}
static inline uint32_t nx_cpu_bg_word(int translucent, struct nk_color clear) {
    if (!translucent)
        return 0xff000000u | ((uint32_t)clear.r << 16) | ((uint32_t)clear.g << 8) | clear.b;
    if (clear.a == 0) return 0u;
    if (clear.a == 255u)
        return 0xff000000u | ((uint32_t)clear.r << 16) | ((uint32_t)clear.g << 8) | clear.b;
    unsigned a = clear.a;
    unsigned r = nx_div255_round((unsigned)clear.r * a);
    unsigned g = nx_div255_round((unsigned)clear.g * a);
    unsigned b = nx_div255_round((unsigned)clear.b * a);
    return (a << 24) | (r << 16) | (g << 8) | b;
}
static int nx_cpu_record_equal(const struct nx_cpu_record *a,const struct nx_cpu_record *b) {
    return a->bytes==b->bytes && !memcmp(a,b,sizeof *a+a->bytes);
}
/* A slider leaving zero inserts a fill before the thumb. Match one record
 * ahead on either side so a local edit doesn't invalidate the whole footer.
 * Changed or unmatched records still contribute all their visible bounds. */
static void nx_cpu_diff_frames(XSurface *s,const struct nx_cpu_frame *old,
                               const struct nx_cpu_frame *frame) {
    size_t i=0,j=0;
    while(i<old->size || j<frame->size) {
        const struct nx_cpu_record *a=i<old->size?(const void *)(old->data+i):NULL;
        const struct nx_cpu_record *b=j<frame->size?(const void *)(frame->data+j):NULL;
        if(a && b && nx_cpu_record_equal(a,b)) {
            i+=a->span;j+=b->span;
            continue;
        }
        if(a && b && i+a->span<old->size &&
           nx_cpu_record_equal((const void *)(old->data+i+a->span),b)) {
            nx_cpu_damage_push(s->damage_rects,&s->damage_count,a->bounds);
            i+=a->span;
            continue;
        }
        if(a && b && j+b->span<frame->size &&
           nx_cpu_record_equal(a,(const void *)(frame->data+j+b->span))) {
            nx_cpu_damage_push(s->damage_rects,&s->damage_count,b->bounds);
            j+=b->span;
            continue;
        }
        if(b){nx_cpu_damage_push(s->damage_rects,&s->damage_count,b->bounds);j+=b->span;}
        if(a){nx_cpu_damage_push(s->damage_rects,&s->damage_count,a->bounds);i+=a->span;}
    }
}
/* Keep owned copies: Nuklear reuses its command storage after nk_clear().
 * Compare command payloads and effective clips exactly, without pixel hashes.
 * Repainting non-overlapping damage boxes through intersecting commands preserves
 * overlaps, removed objects and translucent edges in painter order. */
static void nx_cpu_damage(XSurface *s,struct nk_color clear) {
    const struct nk_command *cmd;
    struct nx_cpu_frame *frame=&s->current,*old=&s->previous;
    struct nx_cpu_box full={0,0,(int)s->w,(int)s->h},clip=full;
    size_t previous=0;frame->size=0;s->damage_count=0;
    /* The background word participates in the damage comparison. On a
     * translucent surface it is premultiplied (typically 0x00000000), so a
     * cleared damage box reveals the liveview beneath. */
    uint32_t color=nx_cpu_bg_word(s->translucent,clear);
    int complete=!s->image_valid||s->force_full||s->clear_color!=color;
    s->clear_color=color;
    nk_foreach(cmd,&xlib.ctx) {
        struct nx_cpu_record record;memset(&record,0,sizeof record);
        record.type=cmd->type;record.clip=clip;
        size_t bytes=0;struct nx_cpu_box bounds=full;
        const struct nx_cpu_record *before=previous<old->size?(const void *)(old->data+previous):NULL;
        switch(cmd->type) {
        case NK_COMMAND_NOP:continue;
        case NK_COMMAND_SCISSOR: {
            const struct nk_command_scissor *c=(const void *)cmd;
            clip=nx_cpu_intersect(full,(struct nx_cpu_box){c->x,c->y,c->x+c->w,c->y+c->h});continue;
        }
        case NK_COMMAND_RECT_FILLED: {
            const struct nk_command_rect_filled *c=(const void *)cmd;
            bytes=offsetof(struct nk_command_rect_filled,color)+sizeof c->color;
            bounds=(struct nx_cpu_box){c->x,c->y,c->x+c->w,c->y+c->h};
        } break;
        case NK_COMMAND_RECT_MULTI_COLOR: {
            const struct nk_command_rect_multi_color *c=(const void *)cmd;
            bytes=offsetof(struct nk_command_rect_multi_color,right)+sizeof c->right;
            bounds=(struct nx_cpu_box){c->x,c->y,c->x+c->w,c->y+c->h};
        } break;
        case NK_COMMAND_CIRCLE_FILLED: {
            const struct nk_command_circle_filled *c=(const void *)cmd;
            bytes=offsetof(struct nk_command_circle_filled,color)+sizeof c->color;
            bounds=(struct nx_cpu_box){c->x,c->y,c->x+c->w,c->y+c->h};
        } break;
        case NK_COMMAND_RECT: {
            const struct nk_command_rect *c=(const void *)cmd;
            bytes=offsetof(struct nk_command_rect,color)+sizeof c->color;
            bounds=(struct nx_cpu_box){c->x,c->y,c->x+c->w,c->y+c->h};
        } break;
        case NK_COMMAND_LINE: {
            const struct nk_command_line *c=(const void *)cmd;
            bytes=offsetof(struct nk_command_line,color)+sizeof c->color;
            int pad=NK_MAX(c->line_thickness,1);
            bounds=(struct nx_cpu_box){NK_MIN(c->begin.x,c->end.x)-pad,NK_MIN(c->begin.y,c->end.y)-pad,
                                      NK_MAX(c->begin.x,c->end.x)+pad+1,NK_MAX(c->begin.y,c->end.y)+pad+1};
        } break;
        case NK_COMMAND_TRIANGLE_FILLED: {
            const struct nk_command_triangle_filled *c=(const void *)cmd;
            bytes=offsetof(struct nk_command_triangle_filled,color)+sizeof c->color;
            bounds=(struct nx_cpu_box){NK_MIN(c->a.x,NK_MIN(c->b.x,c->c.x)),NK_MIN(c->a.y,NK_MIN(c->b.y,c->c.y)),
                                      NK_MAX(c->a.x,NK_MAX(c->b.x,c->c.x))+1,NK_MAX(c->a.y,NK_MAX(c->b.y,c->c.y))+1};
        } break;
        case NK_COMMAND_TEXT: {
            const struct nk_command_text *c=(const void *)cmd;
            bytes=offsetof(struct nk_command_text,string)+(size_t)c->length;
            unsigned payload=(unsigned)(bytes-sizeof *cmd);
            if(before&&before->type==NK_COMMAND_TEXT&&before->bytes==payload&&
               !memcmp(&before->clip,&clip,sizeof clip)&&
               !memcmp((const unsigned char *)before+sizeof record,cmd+1,payload)) {
                record.bounds=before->bounds;
                goto text_cached;
            }
            XFont *font=c->font->userdata.ptr;int pen=c->x,offset=0;nk_rune rune;
            bounds=(struct nx_cpu_box){(int)s->w,(int)s->h,0,0};
            while(offset<c->length) {
                offset+=nx_cpu_rune(c->string+offset,c->length-offset,&rune);
                struct nx_cpu_glyph *g=nx_cpu_get_glyph(font,rune);
                if(g->coverage)nx_cpu_damage_add(&bounds,(struct nx_cpu_box){pen+g->left,c->y+font->ascent-g->top,
                    pen+g->left+(int)g->w,c->y+font->ascent-g->top+(int)g->h});
                pen+=g->advance;
            }
        } break;
        case NK_COMMAND_IMAGE: {
            const struct nk_command_image *c=(const void *)cmd;
            bytes=offsetof(struct nk_command_image,col)+sizeof c->col;
            const struct nx_cpu_image *image=c->img.handle.ptr;
            bounds=(struct nx_cpu_box){c->x,c->y,c->x+c->w,c->y+c->h};
            if(image)record.revision=image->revision;
        } break;
        default:complete=1;continue;
        }
        record.bounds=nx_cpu_intersect(bounds,clip);
text_cached:
        record.bytes=(unsigned)(bytes-sizeof *cmd);
        record.span=(unsigned)((sizeof record+record.bytes+7)&~(size_t)7);
        if(frame->size+record.span>frame->capacity) {
            size_t capacity=(frame->size+record.span+16383)&~(size_t)16383;
            unsigned char *data=realloc(frame->data,capacity);
            if(!data){old->size=0;frame->size=0;s->damage_rects[0]=full;s->damage_count=1;return;}
            frame->data=data;frame->capacity=capacity;
        }
        unsigned char *data=frame->data+frame->size;
        memcpy(data,&record,sizeof record);memcpy(data+sizeof record,cmd+1,record.bytes);
        if(before)previous+=before->span;
        frame->size+=record.span;
    }
    if(!complete)nx_cpu_diff_frames(s,old,frame);
    struct nx_cpu_frame swap=*old;*old=*frame;*frame=swap;
    if(complete){s->damage_rects[0]=full;s->damage_count=1;}
}
static void nx_cpu_put_box(Drawable target, XSurface *s, int x, int y, unsigned w, unsigned h) {
    if (s->shm_ready) XShmPutImage(s->dpy, target, s->gc, s->image, x, y, x, y, w, h, False);
    else XPutImage(s->dpy, target, s->gc, s->image, x, y, x, y, w, h);
}
static void nx_cpu_upload(Drawable target, XSurface *s, unsigned int w, unsigned int h, int changes_only) {
    unsigned long long started=nx_cpu_timing?nx_cpu_us():0,rotated=0;
    s->last_rotate_us=s->last_put_us=0;
    if (s->present_failed) return;
    if (w!=s->w || h!=s->h) {s->present_failed=1;return;}
    int partial=changes_only&&s->image_valid&&!s->force_full;
    s->last_changed_pixels=0;
    if (!partial) {
        if (!s->rotated_ready) {
            if (s->shm_ready && s->shm_pending_sync) { XSync(s->dpy, False); s->shm_pending_sync = 0; }
            int stride=s->image->bytes_per_line;
            char *base=s->image->data;
            /* Walk eight source rows together and write a complete 32-byte
             * span directly to the rotated XImage, including padded strides. */
            unsigned by=0;
            for (;by+8<=h;by+=8) {
                const uint32_t *src=s->pixels+(size_t)by*w;
                for (unsigned x=0;x<w;x++,src++) {
                    uint32_t *dst=(uint32_t *)(base+(size_t)x*stride)+(h-by-8);
                    dst[0]=src[7*w];dst[1]=src[6*w];
                    dst[2]=src[5*w];dst[3]=src[4*w];
                    dst[4]=src[3*w];dst[5]=src[2*w];
                    dst[6]=src[w];  dst[7]=src[0];
                }
            }
            for (;by<h;by++)
                for (unsigned x=0;x<w;x++)
                    ((uint32_t *)(base+(size_t)x*stride))[h-by-1]=s->pixels[(size_t)by*w+x];
            s->rotated_ready=1;
        }
        rotated=nx_cpu_timing?nx_cpu_us():0;
        if(nx_cpu_timing)s->last_rotate_us=rotated-started;
        s->image_valid=1;s->force_full=0;
        if (s->skip_put) return;
        s->last_upload_pixels=(unsigned long long)h*(unsigned long long)w;
        s->full_uploads++;
        s->uploaded_pixels+=s->last_upload_pixels;
        nx_cpu_put_box(target,s,0,0,h,w);
        if(s->shm_ready)s->shm_pending_sync=1;
        if(nx_cpu_timing)s->last_put_us=nx_cpu_us()-rotated;
        if (!s->presents++) fprintf(stderr,"PANEL_PRESENT mode=cpu-ximage raw=%ux%u alpha=%s shm=%d\n",h,w,s->translucent?"premultiplied":"255",s->shm_ready);
        return;
    }
    struct nx_cpu_box puts[NX_CPU_MAX_DAMAGE]; int put_count=0;
    unsigned long long upload_px=0,changed_px=0;
    int stride=s->image->bytes_per_line;
    char *base=s->image->data;
    if (s->shm_ready && s->shm_pending_sync) { XSync(s->dpy, False); s->shm_pending_sync = 0; }
    for (int k=0;k<s->damage_count;k++) {
        int left=(int)h,top=(int)w,right=0,bottom=0;
        unsigned x0=(unsigned)s->damage_rects[k].left,y0=(unsigned)s->damage_rects[k].top;
        unsigned x1=(unsigned)s->damage_rects[k].right,y1=(unsigned)s->damage_rects[k].bottom;
        for (unsigned by=y0;by<y1;by+=16) {
            unsigned by_end=NK_MIN(by+16,y1);
            unsigned rx0=h-by_end, rx1=h-by;
            for (unsigned bx=x0;bx<x1;bx+=16) {
                unsigned bx_end=NK_MIN(bx+16,x1);
                for (unsigned x=bx;x<bx_end;x++) {
                    const uint32_t *src=s->pixels+(size_t)(by_end-1)*w+x;
                    uint32_t *dst=(uint32_t *)(base+(size_t)x*stride)+rx0;
                    int first_rx=-1, last_rx=-1;
                    for (unsigned rx=rx0;rx<rx1;rx++,src-=w,dst++) {
                        uint32_t value=*src;
                        if(*dst==value)continue;
                        *dst=value;changed_px++;
                        if(first_rx<0)first_rx=(int)rx;
                        last_rx=(int)rx;
                    }
                    if(first_rx>=0) {
                        if(first_rx<left)left=first_rx;
                        if(last_rx+1>right)right=last_rx+1;
                        if((int)x<top)top=(int)x;
                        if((int)x+1>bottom)bottom=(int)x+1;
                    }
                }
            }
        }
        if(right>left&&bottom>top) {
            puts[put_count++]=(struct nx_cpu_box){left,top,right,bottom};
            upload_px+=(unsigned long long)(right-left)*(unsigned long long)(bottom-top);
        }
    }
    s->rotated_ready=1;
    rotated=nx_cpu_timing?nx_cpu_us():0;
    if(nx_cpu_timing)s->last_rotate_us=rotated-started;
    s->image_valid=1;s->force_full=0;
    s->last_upload_pixels=upload_px;
    s->last_changed_pixels=changed_px;
    if(!put_count){s->skipped_uploads++;return;}
    s->partial_uploads++;
    s->uploaded_pixels+=upload_px;
    for (int k = 0; k < put_count; k++)
        nx_cpu_put_box(target, s, puts[k].left, puts[k].top,
                       (unsigned)(puts[k].right - puts[k].left), (unsigned)(puts[k].bottom - puts[k].top));
    if (nx_cpu_timing) s->last_put_us = nx_cpu_us() - rotated;
    /* No per-frame XSync here. The caller already flushes once at the end of
     * draw(); a synchronous round trip after every partial upload was what
     * turned the panel into a slideshow on the device. */
    if(s->shm_ready)s->shm_pending_sync=1;
    if (!s->presents++) fprintf(stderr,"PANEL_PRESENT mode=cpu-ximage raw=%ux%u alpha=%s shm=%d\n",h,w,s->translucent?"premultiplied":"255",s->shm_ready);
}
static void nx_cpu_flush(Display *dpy) {
    unsigned long long started=nx_cpu_timing?nx_cpu_us():0;
    XFlush(dpy);
    if(nx_cpu_timing)xlib.surf->last_flush_us=nx_cpu_us()-started;
}
static void nk_xsurf_blit(Drawable target, XSurface *s, unsigned int w, unsigned int h) {
    /* Expose/map must repaint even unchanged pixels of the retained image. */
    nx_cpu_upload(target,s,w,h,0);
}
static struct nk_context *nk_xlib_init(XFont *font, Display *dpy, int screen, Window window,
    Visual *visual, Colormap colormap, unsigned w, unsigned h, int translucent) {
    (void)visual;(void)colormap;
    xlib.dpy=dpy; xlib.surf=calloc(1,sizeof *xlib.surf);
    if (!xlib.surf) return NULL;
    xlib.surf->dpy=dpy; xlib.surf->screen=screen;
    xlib.surf->translucent=translucent;
    xlib.surf->gc=XCreateGC(dpy,window,0,NULL);
    nk_xsurf_resize(xlib.surf,w,h);
    if (xlib.surf->present_failed) return NULL;
    nk_init_default(&xlib.ctx,&font->handle); return &xlib.ctx;
}
static void nx_cpu_render(Drawable target,struct nk_color clear,int rounded_strokes) {
    XSurface *s=xlib.surf; const struct nk_command *cmd;
    unsigned long long t_start=nx_cpu_timing?nx_cpu_us():0,t_damage=0,t_raster=0;
    if (s->present_failed) {nk_clear(&xlib.ctx);return;}
    nx_cpu_damage(s,clear);
    t_damage=nx_cpu_timing?nx_cpu_us():0;
    if(s->damage_count<=0) {
        s->skipped_uploads++;
        if(nx_cpu_timing){s->last_damage_us=t_damage-t_start;s->last_raster_us=0;
            s->last_upload_us=0;s->last_raster_pixels=0;s->last_upload_pixels=0;
            s->last_rotate_us=s->last_put_us=0;}
        nk_clear(&xlib.ctx);return;
    }
    s->rotated_ready=0;
    /* Trace only: the boxes the command diff produced decide how much raster
     * and upload work one paint really costs. */
    if(nx_cpu_timing){
        fprintf(stderr,"PANEL_DAMAGE count=%d",s->damage_count);
        for(int k=0;k<s->damage_count;k++)
            fprintf(stderr," %d,%d,%dx%d",s->damage_rects[k].left,s->damage_rects[k].top,
                s->damage_rects[k].right-s->damage_rects[k].left,
                s->damage_rects[k].bottom-s->damage_rects[k].top);
        fputc('\n',stderr);
    }
    /* Translucent surfaces clear damage boxes to fully transparent so the
     * hardware OSD shows liveview through them. The opaque path keeps the
     * exact previous background word. */
    uint32_t background=nx_cpu_bg_word(s->translucent,clear);
    int covered_by_first=0;
    nk_foreach(cmd,&xlib.ctx) {
        if(cmd->type==NK_COMMAND_NOP)continue;
        if(cmd->type==NK_COMMAND_SCISSOR){
            const struct nk_command_scissor *sc=(const void *)cmd;
            if(sc->x<=0&&sc->y<=0&&sc->x+sc->w>=(int)s->w&&sc->y+sc->h>=(int)s->h)continue;
            break;
        }
        if(cmd->type==NK_COMMAND_RECT_FILLED){
            const struct nk_command_rect_filled *rc=(const void *)cmd;
            /* Only an opaque full-surface rect may skip the clear. A
             * translucent background must never take this path: the clear is
             * what removes the previous frame from the damage box. */
            if(rc->color.a==255&&rc->rounding==0&&rc->x<=0&&rc->y<=0&&
               rc->x+rc->w>=(int)s->w&&rc->y+rc->h>=(int)s->h)covered_by_first=1;
        }
        break;
    }
    s->last_raster_pixels=0;
    s->last_fill_rows=0;
    for(int k=0;k<s->damage_count;k++) {
        struct nx_cpu_box dmg=s->damage_rects[k];
        if(!covered_by_first) {
            if(!background) {
                if(dmg.left==0&&dmg.right==(int)s->w) {
                    memset(s->pixels+(size_t)dmg.top*s->w,0,(size_t)(dmg.bottom-dmg.top)*s->w*sizeof *s->pixels);
                } else {
                    size_t span_bytes=(size_t)(dmg.right-dmg.left)*sizeof *s->pixels;
                    for(int y=dmg.top;y<dmg.bottom;y++)
                        memset(s->pixels+(size_t)y*s->w+dmg.left,0,span_bytes);
                }
            } else {
                for(int y=dmg.top;y<dmg.bottom;y++) {
                    uint32_t *row=s->pixels+(size_t)y*s->w;
                    for(int x=dmg.left;x<dmg.right;x++) row[x]=background;
                }
            }
        }
        s->last_raster_pixels+=(unsigned long long)(dmg.right-dmg.left)*(unsigned long long)(dmg.bottom-dmg.top);
    }
    s->raster_pixels+=s->last_raster_pixels;
    for(int k=0;k<s->damage_count;k++) {
        struct nx_cpu_box dmg=s->damage_rects[k];
        /* Consecutive backdrop ramps can share the row-fill path below
         * the last painted row. Overlaps still need destination blending. */
        int fresh_top=dmg.top;
        struct nx_cpu_solid_bg solid={fresh_top,background};
        /* A multi-box diff has a complete retained list in drawing order.
         * Use the measured ink bounds to avoid decoding off-box text again. */
        size_t record_offset=0;
        s->left=dmg.left;s->top=dmg.top;s->right=dmg.right;s->bottom=dmg.bottom;
        nk_foreach(cmd,&xlib.ctx) {
        if(s->damage_count>1 && cmd->type!=NK_COMMAND_NOP && cmd->type!=NK_COMMAND_SCISSOR) {
            const struct nx_cpu_record *rec=(const void *)(s->previous.data+record_offset);
            record_offset+=rec->span;
            if(cmd->type==NK_COMMAND_TEXT && (rec->bounds.right<=dmg.left||rec->bounds.left>=dmg.right||
               rec->bounds.bottom<=dmg.top||rec->bounds.top>=dmg.bottom))continue;
        }
        switch(cmd->type) {
        case NK_COMMAND_NOP: break;
        case NK_COMMAND_SCISSOR: {
            const struct nk_command_scissor *c=(const void *)cmd;
            s->left=NK_MAX(c->x,dmg.left);s->top=NK_MAX(c->y,dmg.top);
            s->right=NK_MIN(c->x+c->w,dmg.right);s->bottom=NK_MIN(c->y+c->h,dmg.bottom);
        } break;
        case NK_COMMAND_RECT_FILLED: {
            const struct nk_command_rect_filled *c=(const void *)cmd;
            if(c->x>=s->right||c->x+c->w<=s->left||c->y>=s->bottom||c->y+c->h<=s->top) break;
            nx_cpu_rect(s,c->x,c->y,c->w,c->h,c->rounding,c->color,&solid);
        } break;
        case NK_COMMAND_RECT_MULTI_COLOR: {
            const struct nk_command_rect_multi_color *c=(const void *)cmd;
            /* The carousel uses a vertical alpha ramp over a single tint. */
            int span=NK_MAX(1,c->h-1),delta=(int)c->bottom.a-c->left.a;
            struct nk_color tint=c->left;
            int top=NK_MAX(s->top,c->y),bottom=NK_MIN(s->bottom,c->y+c->h);
            int first=NK_MAX(s->left,c->x),last=NK_MIN(s->right,c->x+c->w);
            if(first>=last||top>=bottom)break;
            for(int j=top;j<bottom;j++){
                tint.a=(nk_byte)(c->left.a+delta*(j-c->y)/span);
                if(j>=fresh_top)nx_cpu_row_fill(s,j,first,last,tint,background);
                else nx_cpu_rect(s,c->x,j,c->w,1,0,tint,NULL);
            }
            fresh_top=NK_MAX(fresh_top,bottom);
            solid.top=fresh_top;
        } break;
        case NK_COMMAND_RECT: {
            const struct nk_command_rect *c=(const void *)cmd;
            if(c->x>=s->right||c->x+c->w<=s->left||c->y>=s->bottom||c->y+c->h<=s->top) break;
            if(rounded_strokes&&c->rounding){nx_cpu_rounded_stroke(s,c,&solid);break;}
            int n=c->line_thickness;
            nx_cpu_rect(s,c->x,c->y,c->w,n,0,c->color,NULL);nx_cpu_rect(s,c->x,c->y+c->h-n,c->w,n,0,c->color,NULL);
            nx_cpu_rect(s,c->x,c->y,n,c->h,0,c->color,NULL);nx_cpu_rect(s,c->x+c->w-n,c->y,n,c->h,0,c->color,NULL);
        } break;
        case NK_COMMAND_LINE: {
            const struct nk_command_line *c=(const void *)cmd;
            nx_cpu_line(s,c->begin.x,c->begin.y,c->end.x,c->end.y,c->line_thickness,c->color);
        } break;
        case NK_COMMAND_TRIANGLE_FILLED: nx_cpu_triangle(s,(const void *)cmd);break;
        case NK_COMMAND_TEXT: nx_cpu_text(s,(const void *)cmd);break;
        case NK_COMMAND_IMAGE: {
            const struct nk_command_image *c=(const void *)cmd;
            const struct nx_cpu_image *im=c->img.handle.ptr;
            if(!im||!im->pixels||!im->w||!im->h||im->w>800||im->h>800)break;
            int left=NK_MAX(c->x,s->left),right=NK_MIN(c->x+c->w,s->right);
            int top=NK_MAX(c->y,s->top),bottom=NK_MIN(c->y+c->h,s->bottom);
            if(left>=right||top>=bottom)break;
            /* Keep the same nearest-neighbour pixels. Divide once per column and
             * row, rather than twice for every output pixel on the ARM CPU. */
            unsigned source_x[800];
            for(int x=left;x<right;x++)source_x[x-left]=(unsigned)(x-c->x)*im->w/c->w;
            for(int y=top;y<bottom;y++) {
                const uint32_t *row=im->pixels+(size_t)((unsigned)(y-c->y)*im->h/c->h)*im->w;
                uint32_t *out=s->pixels+(size_t)y*s->w+left;
                for(int x=0;x<right-left;x++)out[x]=row[source_x[x]];
            }
        } break;
        case NK_COMMAND_CIRCLE_FILLED: {
            /* The status dot is the only circle in the UI. A square bounding
             * box rounded by half its side is the same disc and reuses the
             * tested clipping/translucent blend path. */
            const struct nk_command_circle_filled *c=(const void *)cmd;
            nx_cpu_rect(s,c->x,c->y,c->w,c->h,NK_MIN(c->w,c->h)/2,c->color,&solid);
        } break;
        default:
            fprintf(stderr,"PANEL_PRESENT unsupported_command=%d\n",cmd->type);s->present_failed=1;break;
        }
        if(cmd->type!=NK_COMMAND_NOP&&cmd->type!=NK_COMMAND_SCISSOR&&
           cmd->type!=NK_COMMAND_RECT_MULTI_COLOR&&!nx_cpu_invisible(cmd))fresh_top=dmg.bottom;
        solid.top=fresh_top;
        }
    }
    nk_clear(&xlib.ctx);
    t_raster=nx_cpu_timing?nx_cpu_us():0;
    nx_cpu_upload(target,s,s->w,s->h,1);
    if(nx_cpu_timing){
        s->last_damage_us=t_damage-t_start;s->last_raster_us=t_raster-t_damage;
        s->last_upload_us=nx_cpu_us()-t_raster;
    }
}
static void nk_xlib_render(Drawable target,struct nk_color clear) {
    nx_cpu_render(target,clear,0);
}
static void nk_xlib_handle_event(Display *dpy, int screen, Window window, XEvent *event) {
    struct nk_context *ctx=&xlib.ctx;(void)dpy;(void)screen;(void)window;
    if (event->type==MappingNotify) XRefreshKeyboardMapping(&event->xmapping);
    if (event->type==ButtonPress || event->type==ButtonRelease) {
        int down=event->type==ButtonPress;
        if (event->xbutton.button==1) nk_input_button(ctx,NK_BUTTON_LEFT,event->xbutton.x,event->xbutton.y,down);
        else if (down && (event->xbutton.button==4 || event->xbutton.button==5))
            nk_input_scroll(ctx,nk_vec2(0,event->xbutton.button==4?1:-1));
    }
}
static void nk_xlib_shutdown(void) {
    XSurface *s=xlib.surf;
    if (s) {nk_xsurf_free_image(s);free(s->previous.data);free(s->current.data);XFreeGC(s->dpy,s->gc);free(s);}
    nk_free(&xlib.ctx);memset(&xlib,0,sizeof xlib);
}
#endif
