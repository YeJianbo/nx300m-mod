/* File-backed libjpeg sink for srw_develop (see header).
 *
 * The library is loaded by name at runtime (dlopen on POSIX,
 * LoadLibrary on Windows) and the compress entry points are
 * resolved with dlsym/GetProcAddress, mirroring
 * runtime/jpeg_cpu_adapter.c's stock-library handling. One binary
 * therefore serves the camera (factory libjpeg.so.8, IJG 8 headers
 * from mod/metol/remote/jpeg8) and host verification (the host's
 * jpeg8-compatible library with its matching jpeglib.h). Raw-data
 * input feeds our own 4:2:0 planes: no colour conversion inside
 * libjpeg, JDCT_IFAST like the liveview encoder.
 */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE 1
#endif
#include "srw_jpeg_libjpeg.h"

#include <errno.h>
#include <fcntl.h>
#include <setjmp.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#if defined(_WIN32)
#include <windows.h>
#include <io.h>
#else
#include <dlfcn.h>
#endif

#include <stdio.h>
#include <jpeglib.h>
#include <jerror.h>

#if defined(__arm__) && JPEG_LIB_VERSION == 80
/* Factory libjpeg.so.8.3.0 ABI anchors (as in nv12_jpeg.h). */
typedef char srw_jpeg_abi_size[sizeof(struct jpeg_compress_struct) == 432 ? 1 : -1];
typedef char srw_jpeg_abi_raw[offsetof(struct jpeg_compress_struct, raw_data_in) == 0xd0 ? 1 : -1];
#endif

typedef struct {
    struct jpeg_error_mgr pub;
    jmp_buf jump;
} srw_jpeg_error;

typedef struct srw_jpeg_dest {
    struct jpeg_destination_mgr pub;
    struct srw_jpeg_file_sink *owner;
    unsigned char *buffer;
    size_t capacity;
} srw_jpeg_dest;

struct srw_jpeg_file_sink {
    srw_jpeg_sink iface;
    srw_jpeg_dest dest;
    FILE *fp;
    void *lib;
    struct jpeg_compress_struct cinfo;
    srw_jpeg_error error;
    int created;
    int started;
    int finished;
    /* resolved entry points */
    struct jpeg_error_mgr *(*p_std_error)(struct jpeg_error_mgr *);
    void (*p_create)(j_compress_ptr, int, size_t);
    void (*p_destroy)(j_compress_ptr);
    void (*p_abort)(j_compress_ptr);
    void (*p_defaults)(j_compress_ptr);
    void (*p_quality)(j_compress_ptr, int, boolean);
    void (*p_start)(j_compress_ptr, boolean);
    JDIMENSION (*p_write_raw)(j_compress_ptr, JSAMPIMAGE, JDIMENSION);
    void (*p_write_marker)(j_compress_ptr, int, const JOCTET *,
                            unsigned int);
    void (*p_finish)(j_compress_ptr);
};

/* Custom destination manager: the compressed bytes are handed to
 * this process's fwrite, never to a FILE* inside the JPEG library
 * (whose CRT may differ from the caller's on the host). */
static void srw_jpeg_dest_init(j_compress_ptr cinfo) {
    srw_jpeg_dest *dest = (srw_jpeg_dest *)cinfo->dest;
    dest->pub.next_output_byte = dest->buffer;
    dest->pub.free_in_buffer = (unsigned int)dest->capacity;
}
static boolean srw_jpeg_dest_empty(j_compress_ptr cinfo) {
    srw_jpeg_dest *dest = (srw_jpeg_dest *)cinfo->dest;
    srw_jpeg_file_sink *s = dest->owner;
    /* The buffer is full by definition when this fires: the
     * entropy encoder works from local state and may not have
     * published free_in_buffer == 0 yet, so flush the entire
     * capacity (nv12_jpeg.h does the same). Only term uses
     * capacity - free_in_buffer. */
    if (fwrite(dest->buffer, 1, dest->capacity, s->fp) != dest->capacity)
        longjmp(s->error.jump, 1);
    dest->pub.next_output_byte = dest->buffer;
    dest->pub.free_in_buffer = (unsigned int)dest->capacity;
    return TRUE;
}
static void srw_jpeg_dest_term(j_compress_ptr cinfo) {
    srw_jpeg_dest *dest = (srw_jpeg_dest *)cinfo->dest;
    srw_jpeg_file_sink *s = dest->owner;
    size_t used = dest->capacity - dest->pub.free_in_buffer;
    if (used && fwrite(dest->buffer, 1, used, s->fp) != used)
        longjmp(s->error.jump, 1);
    dest->pub.free_in_buffer = 0;
}

static void srw_jpeg_error_exit(j_common_ptr cinfo) {
    srw_jpeg_error *err = (srw_jpeg_error *)cinfo->err;
    longjmp(err->jump, 1);
}
static void srw_jpeg_silent(j_common_ptr cinfo) { (void)cinfo; }

static void *srw_lib_open(const char *name) {
#if defined(_WIN32)
    return (void *)LoadLibraryA(name);
#else
    return dlopen(name, RTLD_NOW | RTLD_LOCAL);
#endif
}
static void *srw_lib_sym(void *lib, const char *name) {
#if defined(_WIN32)
    return (void *)GetProcAddress((HMODULE)lib, name);
#else
    return dlsym(lib, name);
#endif
}
static void srw_lib_close(void *lib) {
#if defined(_WIN32)
    if (lib) FreeLibrary((HMODULE)lib);
#else
    if (lib) dlclose(lib);
#endif
}

static int srw_jpeg_begin(void *vctx, uint32_t width, uint32_t height,
                          uint32_t quality, const uint8_t *exif,
                          size_t exif_len);
static int srw_jpeg_write_imcu(void *vctx, const uint8_t *const *planes[],
                               uint32_t lines);
static int srw_jpeg_finish(void *vctx);
static void srw_jpeg_abort(void *vctx);

#define LOAD_SYM(field, name) do { \
    *(void **)(&s->field) = srw_lib_sym(s->lib, name); \
    if (!s->field) goto load_fail; \
} while (0)

srw_jpeg_file_sink *srw_jpeg_file_sink_open(const char *path,
                                            const char *lib_path,
                                            int *error_out) {
    srw_jpeg_file_sink *s;
    static const char *names[] = {"libjpeg.so.8", "jpeg8.dll",
                                  "libjpeg.so.62", "libjpeg.dll"};
    uint32_t i;
    if (error_out) *error_out = 0;
    if (!path) { if (error_out) *error_out = 2; return NULL; }
    s = (srw_jpeg_file_sink *)calloc(1, sizeof(*s));
    if (!s) { if (error_out) *error_out = 2; return NULL; }
    /* Exclusive creation: never truncate an existing file (a stale
     * temp from a crashed export is retried under a new suffix by
     * the caller instead). */
    {
        int fd = open(path, O_WRONLY | O_CREAT | O_EXCL
#ifdef _O_BINARY
                            | _O_BINARY
#endif
                                ,
                      0644);
        if (fd < 0) {
            int err = errno;
            free(s);
            if (error_out) *error_out = err == EEXIST ? 1 : 2;
            return NULL;
        }
        s->fp = fdopen(fd, "wb");
        if (!s->fp) {
            close(fd);
            unlink(path);
            free(s);
            if (error_out) *error_out = 2;
            return NULL;
        }
    }
    if (lib_path) {
        s->lib = srw_lib_open(lib_path);
    } else {
        for (i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
            s->lib = srw_lib_open(names[i]);
            if (s->lib) break;
        }
    }
    if (!s->lib) goto load_fail;
    LOAD_SYM(p_std_error, "jpeg_std_error");
    LOAD_SYM(p_create, "jpeg_CreateCompress");
    LOAD_SYM(p_destroy, "jpeg_destroy_compress");
    LOAD_SYM(p_abort, "jpeg_abort_compress");
    LOAD_SYM(p_defaults, "jpeg_set_defaults");
    LOAD_SYM(p_quality, "jpeg_set_quality");
    LOAD_SYM(p_start, "jpeg_start_compress");
    LOAD_SYM(p_write_raw, "jpeg_write_raw_data");
    LOAD_SYM(p_write_marker, "jpeg_write_marker");
    LOAD_SYM(p_finish, "jpeg_finish_compress");
    s->dest.owner = s;
    s->dest.capacity = 65536;
    s->dest.buffer = (unsigned char *)malloc(s->dest.capacity);
    if (!s->dest.buffer) {
        if (error_out) *error_out = 2;
        srw_jpeg_file_sink_destroy(s);
        unlink(path);
        return NULL;
    }
    s->dest.pub.init_destination = srw_jpeg_dest_init;
    s->dest.pub.empty_output_buffer = srw_jpeg_dest_empty;
    s->dest.pub.term_destination = srw_jpeg_dest_term;
    s->iface.ctx = s;
    s->iface.begin = srw_jpeg_begin;
    s->iface.write_imcu = srw_jpeg_write_imcu;
    s->iface.finish = srw_jpeg_finish;
    s->iface.abort = srw_jpeg_abort;
    return s;

load_fail:
    if (error_out) *error_out = 3;
    srw_jpeg_file_sink_destroy(s);
    unlink(path);
    return NULL;
}
#undef LOAD_SYM

/* Reuse the file sink's loaded JPEG ABI before starting its main stream. */
int srw_jpeg_thumbnail(const srw_jpeg_sink *iface, const uint8_t *rgb,
                       uint8_t **bytes, unsigned long *length) {
    if (iface->begin!=srw_jpeg_begin) return -1;
    srw_jpeg_file_sink *s=iface->ctx;
    void (*mem_dest)(j_compress_ptr,unsigned char **,unsigned long *);
    JDIMENSION (*write_rows)(j_compress_ptr,JSAMPARRAY,JDIMENSION);
    *(void **)(&mem_dest)=srw_lib_sym(s->lib,"jpeg_mem_dest");
    *(void **)(&write_rows)=srw_lib_sym(s->lib,"jpeg_write_scanlines");
    if (!mem_dest || !write_rows || setjmp(s->error.jump)) return -1;
    struct jpeg_compress_struct *c=&s->cinfo;
    c->err=s->p_std_error(&s->error.pub);
    s->error.pub.error_exit=srw_jpeg_error_exit;
    s->error.pub.output_message=srw_jpeg_silent;
    s->p_create(c,JPEG_LIB_VERSION,sizeof(*c));
    s->created=1;
    mem_dest(c,bytes,length);
    c->image_width=160; c->image_height=120;
    c->input_components=3; c->in_color_space=JCS_RGB;
    s->p_defaults(c);
    s->p_quality(c,85,TRUE);
    s->p_start(c,TRUE);
    while (c->next_scanline<120) {
        JSAMPROW row=(JSAMPROW)(rgb+480*c->next_scanline);
        if(write_rows(c,&row,1)!=1) return -1;
    }
    s->p_finish(c);
    s->p_destroy(c);
    s->created=0;
    memset(c,0,sizeof(*c));
    return 0;
}

static int srw_jpeg_begin(void *vctx, uint32_t width, uint32_t height,
                          uint32_t quality, const uint8_t *exif,
                          size_t exif_len) {
    srw_jpeg_file_sink *s = (srw_jpeg_file_sink *)vctx;
    struct jpeg_compress_struct *cinfo = &s->cinfo;
    if (!s || !s->fp || s->started) return -1;
    if (quality < 1) quality = 1;
    if (quality > 100) quality = 100;
    if (exif_len > 65533) return -1;
    if (setjmp(s->error.jump)) return -1;
    cinfo->err = s->p_std_error(&s->error.pub);
    s->error.pub.error_exit = srw_jpeg_error_exit;
    s->error.pub.output_message = srw_jpeg_silent;
    s->p_create(cinfo, JPEG_LIB_VERSION, sizeof(*cinfo));
    s->created = 1;
    cinfo->dest = &s->dest.pub;
    cinfo->image_width = width;
    cinfo->image_height = height;
    cinfo->input_components = 3;
    cinfo->in_color_space = JCS_YCbCr;
    s->p_defaults(cinfo);
    s->p_quality(cinfo, (int)quality, TRUE);
    if (exif_len) cinfo->write_JFIF_header = FALSE;
    cinfo->raw_data_in = TRUE;
    cinfo->do_fancy_downsampling = FALSE;
    cinfo->dct_method = JDCT_IFAST;
    s->p_start(cinfo, TRUE);
    s->started = 1;
    if (exif && exif_len) {
        if (setjmp(s->error.jump)) return -1;
        s->p_write_marker(cinfo, JPEG_APP0 + 1,
                          (const JOCTET *)exif, (unsigned int)exif_len);
    }
    return 0;
}

static int srw_jpeg_write_imcu(void *vctx, const uint8_t *const *planes[],
                               uint32_t lines) {
    srw_jpeg_file_sink *s = (srw_jpeg_file_sink *)vctx;
    if (!s || !s->started || s->finished || !planes) return -1;
    if (setjmp(s->error.jump)) return -1;
    if (s->p_write_raw(&s->cinfo, (JSAMPIMAGE)(void *)planes, lines) != lines)
        return -1;
    return 0;
}

static int srw_jpeg_finish(void *vctx) {
    srw_jpeg_file_sink *s = (srw_jpeg_file_sink *)vctx;
    if (!s || !s->started || s->finished) return -1;
    if (setjmp(s->error.jump)) return -1;
    s->p_finish(&s->cinfo);
    s->finished = 1;
    return fflush(s->fp) ? -1 : 0;
}

static void srw_jpeg_abort(void *vctx) {
    srw_jpeg_file_sink *s = (srw_jpeg_file_sink *)vctx;
    if (!s || !s->started || s->finished) return;
    if (setjmp(s->error.jump)) return;
    s->p_abort(&s->cinfo);
    s->started = 0;
}

const srw_jpeg_sink *srw_jpeg_file_sink_iface(srw_jpeg_file_sink *sink) {
    return sink ? &sink->iface : NULL;
}

int srw_jpeg_file_sink_finalize(srw_jpeg_file_sink *sink) {
    if (!sink || !sink->fp) return -1;
    if (fflush(sink->fp)) return -1;
#if defined(_WIN32)
    if (_commit(_fileno(sink->fp))) return -1;
#else
    if (fsync(fileno(sink->fp))) return -1;
#endif
    if (fclose(sink->fp)) { sink->fp = NULL; return -1; }
    sink->fp = NULL;
    return 0;
}

void srw_jpeg_file_sink_destroy(srw_jpeg_file_sink *sink) {
    if (!sink) return;
    if (sink->created && sink->lib) {
        if (sink->started && !sink->finished) {
            if (!setjmp(sink->error.jump)) sink->p_abort(&sink->cinfo);
        }
        if (!setjmp(sink->error.jump)) sink->p_destroy(&sink->cinfo);
    }
    if (sink->fp) fclose(sink->fp);
    free(sink->dest.buffer);
    srw_lib_close(sink->lib);
    free(sink);
}

#include "bake_decode.inc"
