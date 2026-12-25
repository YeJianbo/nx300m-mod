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
 *            EXIF keeps its metadata, but the IFD1 thumbnail chain and
 *            embedded preview references are removed so album previews
 *            fall back to the re-encoded main image instead of showing
 *            the untextured source thumbnail.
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
 * input_path, recode it, write the result to an exclusive same-directory
 * temporary sibling (output_path + ".tmp<pid>[.n]", no photo suffix),
 * fsync it, then publish it under output_path without replacing any
 * existing entry. Publish tries renameat2(RENAME_NOREPLACE), then
 * link+unlink where hard links exist, and a verified-absent rename only
 * where the camera exFAT/Linux 3.5 stack lacks both. An interrupted or
 * ENOSPC write can leave the non-photo temp name, never a partial
 * official JPEG; completion removes the temp on failure when the process
 * is still running. The input file is never modified. Source APPn/COM
 * segments are always retained in this form regardless of flags, with
 * EXIF thumbnails detached as described above. output_path must not
 * already exist (-17 for an existing file, directory, or symlink,
 * including dangling symlinks). Ownership for cleanup is checked via
 * __fxstat64(3)/__lxstat64(3) device+inode so a replacement by another
 * process is never deleted. input_path == output_path is rejected (-22).
 * Return codes as above, plus -22 for file open/read/write/fsync/close/
 * publish failures or when the combined encoded+APP/COM output would exceed
 * 64 MiB. Anonymous input limit is 64 MiB. Same-directory publishers share
 * the .nxd-publish.lock protocol with srw_develop (flock lock file may stay
 * for reuse on filesystems that support it).
 *
 * Peak memory (20 MP, 5472x3648 4:2:2 example): input buffer + Y/UV
 * planes (~38 MiB) + one MCU-strip decode scratch (~0.2 MiB) +
 * nx_tex_work (~152 KiB) + one encode output starting at pixels/2+1 MiB
 * (~10.5 MiB). libjpeg continues the same pass after expanding the
 * private destination, up to 64 MiB. APP/COM insertion grows it in
 * place (realloc) when possible. The input buffer is freed before the
 * output is written. */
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
