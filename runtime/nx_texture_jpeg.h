#ifndef NX_TEXTURE_JPEG_H
#define NX_TEXTURE_JPEG_H
#include <stddef.h>

/* Callable stock-JPEG re-save entry for the in-camera texture effect.
 *
 * Scope and ownership: every buffer touched here is owned by this module or
 * by the caller. No Pixel buffer owned by the stock capture producer, no
 * physical address, and no memory that this module cannot prove to own is
 * ever written. The stock libsif encode boundary (DscJfif::JpegEncode with
 * an sJpegOp task of u32 camera addresses, possibly even/odd split planes)
 * is deliberately not written to in place: the production process has no
 * authorized writable mapping or producer-ready provider for it (see
 * docs/JPEG_ENCODE.md, "nx300m_jpeg_map_address" gap), so a pixel-safe
 * pre-encode hook cannot be claimed from this module. Parent/UI code that
 * later provides such a provider may add its own hook separately.
 *
 * Processing is: decode the given JFIF/JPEG bytes to subsampled YCbCr with
 * the stock libjpeg.so.8 raw-data path, apply nx_tex_yuv() from
 * nx_texture.h to caller-owned contiguous plane copies (stride padding is
 * allocated by this module and never part of the image), then re-encode
 * through nx300m_jpeg_cpu_encode() with token-only memory callbacks that
 * resolve to those same owned allocations. Only 4:2:2 (subsample_y=1) and
 * 4:2:0 (subsample_y=2) with even width/height are supported; anything else
 * is rejected instead of being silently resampled.
 *
 * Return codes: 0 success; -22 invalid argument or invalid fx
 * (nx_tex_valid() is false); -95 unsupported sampling/dimensions;
 * -5 libjpeg rejected the input or the encode; -12 allocation failure.
 * On failure *out_jpeg is NULL and *out_len is 0 (when those pointers are
 * themselves valid). On success *out_jpeg is malloc()ed and the caller
 * owns it (free() it). */

enum { NX_TEXTURE_JPEG_COPY_APP = 1U };

/* Re-encode one complete JPEG stream with the texture effect applied.
 *   quality: 0..2 selects the stock quantization table of that index
 *            (software_quality=0 in nx300m_jpeg_cpu_encode); 3..100 selects
 *            explicit IJG software quality of that value.
 *   flags:   NX_TEXTURE_JPEG_COPY_APP copies the source APPn segments
 *            (except APP0, which the encoder already emits) and COM
 *            segments found before SOS to just after the output SOI. APP1
 *            EXIF is copied verbatim, including any embedded thumbnail, so
 *            the stale thumbnail still shows the untextured image.
 *   fx:      packed texture bits per nx_texture.h. When fx is valid but
 *            inactive (nx_tex_active() is false), the input bytes are
 *            returned as an unchanged copy (no quality loss); only the SOI
 *            signature is checked on that path.
 *   seed:    forwarded to nx_tex_yuv(); the caller chooses its meaning
 *            (e.g. a per-file hash) so repeated saves stay deterministic. */
int nx_texture_jpeg_recode(const unsigned char *jpeg, size_t jpeg_len,
                           unsigned fx, unsigned seed, unsigned quality,
                           unsigned flags,
                           unsigned char **out_jpeg, size_t *out_len);

/* File form for UI integration (the intended nxui entry): read all of
 * input_path, recode it, and store the result by exclusively creating
 * output_path itself with O_CREAT|O_EXCL|O_NOFOLLOW and writing it
 * there. No temporary sibling and no rename/link are involved, so no
 * other caller's file can be truncated or replaced, and nothing depends
 * on hard links or renameat2 (unavailable/unreliable on the camera
 * exFAT/Linux 3.5 stack). The input file is never modified. Source
 * APPn/COM segments (EXIF) are always retained in this form regardless
 * of flags. output_path must not already exist: an early access() check
 * rejects the common case, and the O_EXCL create is authoritative
 * (-17 on EEXIST, both races and symlink final names covered). On a
 * write/close failure after creation, the file is unlinked only if
 * __xstat64(3) shows the same device+inode captured from our own fd
 * via __fxstat64(3), so a replacement by another process is never
 * deleted. input_path ==
 * output_path is rejected (-22). Return codes as above, plus -22 for
 * file open/read/write/close failures. Size limit is 64 MiB.
 *
 * Peak memory (20 MP, 5472x3648 4:2:0 example): input buffer (~12 MiB
 * stock JPEG) + Y/UV planes (~30 MiB at 1.5 bytes/pixel) + one MCU-strip
 * decode scratch (~0.2 MiB) + nx_tex_work (~152 KiB) + encode output
 * starting at pixels/2+1 MiB (~10.5 MiB, doubled only on libjpeg
 * output-full, cap 64 MiB) plus the adapter's equal internal copy.
 * Starting capacity therefore keeps the encode stage at about half the
 * previous 2 bytes/pixel allocation; APP/COM insertion grows the output
 * in place (realloc) when possible. The input buffer is freed before
 * the output is written. */
int nx_texture_jpeg_recode_file(const char *input_path,
                                const char *output_path,
                                unsigned fx, unsigned seed,
                                unsigned quality, unsigned flags);

/* Plane-level entry for callers that already hold contiguous, owned
 * Y / interleaved-CbCr planes: validates dimensions and sampling, allocates
 * the nx_tex_work block on the heap (never on a small stack), and calls
 * nx_tex_yuv(). Padding between width and stride is not image data.
 * Returns 0 on success (including the valid-but-inactive no-op), -22 on
 * invalid argument/fx without touching either plane, -95 on unsupported
 * sampling, and the nx_tex_yuv() rejection code otherwise. */
int nx_texture_jpeg_apply_yuv(unsigned fx,
                              unsigned char *y, unsigned char *uv,
                              unsigned w, unsigned h, unsigned stride,
                              unsigned subsample_y, unsigned seed);

#endif
