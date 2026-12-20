/* NX300M SRW (Samsung RAW, compression 0x8002) streaming decoder.
 *
 * First verifiable implementation of roadmap R01-R02: a real Bayer
 * row-by-row decode of the camera-native compressed format, at low
 * memory, with a linear-light downsampled preview and a row-band
 * export API for later stages. This never uses the embedded JPEG.
 *
 * Format facts used here (NX300M sample SAM_4262.SRW, verified against
 * desktop LibRaw 0.22.1 raw_image output, 5546x3714, all values exact):
 *   - TIFF header/IFD are big-endian ("MM"); the raw data lives in the
 *     second SubIFD (tag 330): Width 5546, Height 3714, BitsPerSample
 *     12, Compression 0x8002 (32770), StripOffsets = data base,
 *     StripByteCounts = compressed size, tag 0xA010 = row-offset
 *     table offset, CFA repeat 2x2, CFA pattern bytes {0,1,1,2}.
 *   - The row-offset table (height entries, little-endian u32, the
 *     "order" LibRaw forces to 0x4949 before reading it) holds offsets
 *     relative to StripOffsets; row bytes are contiguous, row length
 *     is the difference to the next entry (last row: StripByteCounts
 *     minus its offset).
 *   - Per row the bit stream is read in 32-bit little-endian words,
 *     bits consumed MSB-first within each word (LibRaw ph1_bithuff).
 *     Blocks of 16 columns start with 1 direction bit and four 2-bit
 *     length ops for four length registers (op 3 loads a 4-bit length,
 *     op 2 decrements, op 1 increments, op 0 keeps). Pixel deltas are
 *     signed, sign-extended from the register length for their group,
 *     and are processed in LibRaw order: even offsets 0..14 first,
 *     then odd offsets 1..15. Group index is ((c&1)<<1)|(c>>3).
 *   - Prediction: direction 0 = horizontal (same row; per-block
 *     constant RAW(row, block_col + (c|-2)): pixel block_col-2 for
 *     even offsets, block_col-1 for odd offsets; fixed 128 for every
 *     pixel of the first block), direction 1 = vertical (previous
 *     row for even columns, row-2 for odd columns). Predictions use
 *     the pre-transpose rows; the 2x2 transpose (swap RAW(r,c+1) with
 *     RAW(r+1,c) for even c) is applied only to emitted output copies.
 *   - Initial length registers are 7 for rows 0-1 and 4 afterwards.
 *
 * Tail note (verified, important): the last block of a 5546-wide row
 * starts at column 5536, so only offsets 0..9 are valid pixels, but
 * the encoder still writes delta fields for all 16 offsets (5552
 * values). A decoder must consume all 16 fields' bits (discarding
 * the six out-of-width values without storing them, and never
 * writing into the next row); decoding only the 10 valid fields
 * desynchronises the odd tail columns from row 1 onward. This was
 * checked bit-exactly against LibRaw on SAM_4262.SRW.
 *
 * The algorithm follows LibRaw 0.22.3 samsung_load_raw()
 * (mod/nxconnect/.../third_party/libraw/src/decoders/
 * decoders_dcraw.cpp) reimplemented for streaming use: only three
 * pre-transpose rows plus two emit rows, one compressed row, and the
 * row-offset table are held in memory (~80 KiB for NX300M).
 *
 * This header is standalone: it does not include nxui/remote code.
 * A caller supplies a random-access reader (FILE* helper included),
 * opens a decoder, then either streams post-transpose rows for a
 * band [y0,y1) or streams the factor-2 linear RGB preview.
 *
 * Effective area and levels (for downstream preview/export):
 *   - Black level 0, white level (1<<bits)-1 (4095 for NX300M 12-bit),
 *     matching LibRaw for this file.
 *   - Effective (visible) area follows LibRaw's Samsung identify rule
 *     for raw_height == 3714 (identify.cpp): height 3696, width 5536;
 *     for the 5600-wide variant the area starts at (64,18), otherwise
 *     at (0,0) with the bottom 18 rows and right 10 columns excluded.
 *     Other sizes report the full frame. This is LibRaw's rule for
 *     this sensor readout, not a tag in the file.
 *   - White balance is NOT baked in: the preview API takes optional
 *     multipliers per output channel (wb[0]=R, wb[1]=G, wb[2]=B in
 *     the preview's RGB triplets; NULL means unity). Callers that
 *     want the desktop LibRaw camera white balance pass its camera
 *     multipliers in that order. Channel assignment uses the
 *     post-transpose CFA pattern: for Samsung's 3714-row readout
 *     that is GRBG {{G,R},{B,G}} (LibRaw filters 0x61616161, its
 *     raw_pattern [[1,0],[2,3]]), not the file CFAPattern bytes
 *     read at face value; other files transpose the file pattern
 *     with their samples.
 *
 * Bad data is rejected: unsupported compression/bit depth, broken
 * TIFF bounds, non-monotonic or out-of-file row offsets, a bit stream
 * that overruns its row, a length register outside [0,16], a vertical
 * prediction from a row that does not exist, or a decoded sample
 * outside [0, white_level] all fail the open/decode with a negative
 * status instead of producing pixels.
 */
#ifndef NX_SRW_H
#define NX_SRW_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

enum {
    SRW_OK = 0,          /* success */
    SRW_IO = -1,         /* reader I/O failure */
    SRW_INVALID = -2,    /* corrupt/truncated SRW data */
    SRW_UNSUPPORTED = -3,/* not a supported SRW (compression/bps/CFA) */
    SRW_NOMEM = -4,      /* allocation failure */
    SRW_LIMIT = -5,      /* sane-size bound exceeded */
    SRW_ABORTED = -6     /* row/preview callback asked to stop */
};

/* Hard bounds. NX300M rows are <= ~9.5 KiB compressed; the row cap is
 * far above that yet keeps one row buffer small. */
#define SRW_MAX_DIMENSION 32768u
#define SRW_MAX_ROW_BYTES (1024u * 1024u)
#define SRW_MAX_IFDS 16u
#define SRW_MAX_ENTRIES 1024u

typedef struct {
    uint32_t width;
    uint32_t height;
    uint32_t bits_per_sample;   /* 12 for NX300M */
    uint32_t compression;       /* must be 0x8002 */
    uint32_t row_table_offset;  /* tag 0xA010 */
    uint32_t data_base_offset;  /* StripOffsets */
    uint32_t strip_bytes;       /* StripByteCounts */
    uint32_t rows_per_strip;    /* 0 when absent; NX300M stores height */
    uint32_t cfa_repeat_cols;
    uint32_t cfa_repeat_rows;
    uint8_t cfa_pattern[4];     /* CFAPattern codes, raster order */
    uint32_t has_cfa;           /* 1 when tags 33421/33422 were present */
    uint32_t orientation;       /* first Orientation tag seen, else 1 */
    uint32_t black_level;       /* 0 for NX300M */
    uint32_t white_level;       /* (1<<bits)-1, 4095 for NX300M */
    uint32_t effective_left;
    uint32_t effective_top;
    uint32_t effective_width;
    uint32_t effective_height;
    char make[32];              /* first-IFD Make, "" when absent */
    char model[32];             /* first-IFD Model, "" when absent */
} srw_info;

/* Random-access source. read_at must fill exactly len bytes at offset
 * or return nonzero. size is the total source size in bytes. */
typedef struct {
    void *ctx;
    int (*read_at)(void *ctx, uint64_t offset, void *buffer, size_t length);
    uint64_t size;
} srw_reader;

/* Cumulative decoder counters, useful for diagnostics and tests. */
typedef struct {
    uint64_t rows_decoded;
    uint64_t blocks_decoded;
    uint64_t values_discarded;   /* padded fields past the right edge */
    uint64_t bytes_read;         /* bytes pulled through the reader */
    uint32_t max_length_seen;    /* largest length register used */
    uint32_t buffer_bytes;       /* table + row buffer + 5 row buffers */
} srw_stats;

/* Post-transpose row callback. row points to width uint16 samples in
 * [0, white_level]; it stays valid only until the next callback.
 * Return nonzero to abort the decode (SRW_ABORTED is returned). */
typedef int (*srw_row_fn)(void *ctx, uint32_t y, const uint16_t *row,
                          uint32_t width);

/* Factor-2 linear RGB preview row callback: one RGB triplet per 2x2
 * Bayer cell, linear uint16 in [0, white_level] (after optional WB
 * multipliers and clamping), no gamma, no colour matrix. The row
 * pointer stays valid only until the next callback. Return nonzero
 * to abort. */
typedef int (*srw_preview_fn)(void *ctx, uint32_t y,
                              const uint16_t *rgb, uint32_t width);

typedef struct srw_decoder srw_decoder;

struct srw_decoder {
    srw_reader reader;
    srw_info info;
    srw_stats stats;
    FILE *owned_file;            /* closed by srw_decoder_close if set */
    uint32_t *row_offsets;       /* height entries, from the file */
    uint8_t *row_buf;            /* one compressed row */
    size_t row_buf_cap;
    uint16_t *rows[3];           /* pre-transpose ring, indexed by y%3 */
    uint16_t *emit[2];           /* post-transpose pair copies */
};

/* Attach a stdio FILE* (already open "rb") as a reader. The decoder
 * seeks within it, so one FILE* serves one decoder at a time. */
int srw_reader_from_file(srw_reader *reader, FILE *file);

/* Parse and validate the SRW header and row table, allocate buffers.
 * On failure the decoder is left zeroed and safe to close. */
int srw_decoder_open(srw_decoder *decoder, const srw_reader *reader);

/* Convenience: open path ("rb"), parse, and own the FILE*. */
int srw_decoder_open_path(srw_decoder *decoder, const char *path);

void srw_decoder_close(srw_decoder *decoder);

const srw_info *srw_decoder_info(const srw_decoder *decoder);
const srw_stats *srw_decoder_stats(const srw_decoder *decoder);

/* Stream post-transpose Bayer rows [y0, y1). Rows before y0 are still
 * decoded (predictors depend on them) but not emitted, so a band
 * starting mid-frame costs a prefix decode in this version. */
int srw_decode_rows(srw_decoder *decoder, uint32_t y0, uint32_t y1,
                    srw_row_fn callback, void *ctx);

/* Stream the whole frame as factor-2 linear RGB preview rows.
 * wb, when non-NULL, holds multipliers per output channel
 * (wb[0]=R, wb[1]=G, wb[2]=B); NULL means unity. Effective-area
 * cropping is
 * the caller's choice: this streams the full raw frame, so preview
 * rows are height/2 (an odd trailing row has no pair and is skipped).
 * Returns SRW_UNSUPPORTED when the CFA pattern is not the usual
 * one-each-R/B plus two greens arrangement. */
int srw_decode_preview_rgb16(srw_decoder *decoder, const float *wb,
                             srw_preview_fn callback, void *ctx);

#endif
