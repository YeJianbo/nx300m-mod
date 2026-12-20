/* File-backed JPEG encoder sink for srw_develop_export_jpeg.
 *
 * The backend dlopen()s the JPEG library at open time and resolves
 * the compress API by name, so one object serves both targets:
 *   - camera (ARM): library "libjpeg.so.8" (factory, JPEG_LIB_VERSION
 *     80) with headers from mod/metol/remote/jpeg8 (the same pair
 *     nv12_jpeg.h uses; struct size/raw_data_in offset are asserted
 *     for ARM there and re-checked here).
 *   - host tests: library "jpeg8.dll"/"libjpeg.so.62" with that
 *     host's jpeglib.h. Compile with the matching -I and pass the
 *     library path (or rely on the search order below).
 * No direct link against libjpeg is required; link -ldl on POSIX.
 */
#ifndef NX_SRW_JPEG_LIBJPEG_H
#define NX_SRW_JPEG_LIBJPEG_H

#include "srw_develop.h"

int bake_decode(const char *path, unsigned denom,
                int (*row)(void *, unsigned, unsigned, unsigned, unsigned, unsigned char *),
                void *user, int (*header)(void *, unsigned, unsigned, unsigned,
                                          const unsigned char *, size_t));

typedef struct srw_jpeg_file_sink srw_jpeg_file_sink;

/* Open/create the output file (truncated) and load the encoder
 * library. lib_path may be NULL (search: "libjpeg.so.8",
 * "jpeg8.dll", "libjpeg.so.62", "libjpeg.dll") or a path/name.
 * Returns NULL on failure. */
/* On failure returns NULL and, when error_out is non-NULL, stores
 * 1 = target path already exists (EEXIST), 2 = other file I/O,
 * 3 = JPEG library load/resolve failure. */
srw_jpeg_file_sink *srw_jpeg_file_sink_open(const char *path,
                                            const char *lib_path,
                                            int *error_out);

int srw_jpeg_thumbnail(const srw_jpeg_sink *iface, const uint8_t *rgb,
                       uint8_t **bytes, unsigned long *length);

/* Sink interface view (ctx == the sink itself). */
const srw_jpeg_sink *srw_jpeg_file_sink_iface(srw_jpeg_file_sink *sink);

/* Flush + fsync + close the underlying file (after a successful
 * finish through the sink). 0 on success. The sink must not be
 * used for encoding afterwards; still call destroy. */
int srw_jpeg_file_sink_finalize(srw_jpeg_file_sink *sink);

/* Abort compression if needed, close any open file and library,
 * free the sink. Safe on NULL. */
void srw_jpeg_file_sink_destroy(srw_jpeg_file_sink *sink);

#endif
