/* NX300M SRW streaming decoder. See srw.h for format facts, the
 * tail-block consumption rule, and the error policy. */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#ifndef _FILE_OFFSET_BITS
#define _FILE_OFFSET_BITS 64
#endif
#include "srw.h"

#include <stdlib.h>
#include <string.h>
#include <sys/types.h>

/* ------------------------------------------------------------------ */
/* Small helpers                                                      */
/* ------------------------------------------------------------------ */

static uint16_t srw_rd16(const uint8_t *p, int little_endian) {
    return little_endian ? (uint16_t)(p[0] | ((uint16_t)p[1] << 8))
                         : (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}

static uint32_t srw_rd32(const uint8_t *p, int little_endian) {
    if (little_endian)
        return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
               ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static uint32_t srw_type_size(uint16_t type) {
    switch (type) {
    case 1: case 2: case 6: case 7: return 1;
    case 3: case 8: return 2;
    case 4: case 9: case 11: case 13: return 4;
    case 5: case 10: case 12: return 8;
    default: return 0;
    }
}

/* Case-insensitive "text starts with prefix" for the Make check. */
static int srw_starts_with_ci(const char *text, const char *prefix) {
    while (*prefix) {
        char a = *text, b = *prefix;
        if (!a) return 0;
        if (a >= 'a' && a <= 'z') a = (char)(a - 'a' + 'A');
        if (b >= 'a' && b <= 'z') b = (char)(b - 'a' + 'A');
        if (a != b) return 0;
        text++;
        prefix++;
    }
    return 1;
}

static int srw_read(srw_decoder *decoder, uint64_t offset, void *buffer,
                    size_t length) {
    if (offset > decoder->reader.size ||
        (uint64_t)length > decoder->reader.size - offset)
        return SRW_INVALID;
    if (decoder->reader.read_at(decoder->reader.ctx, offset, buffer,
                                length))
        return SRW_IO;
    decoder->stats.bytes_read += length;
    return SRW_OK;
}

/* ------------------------------------------------------------------ */
/* FILE* adapter                                                      */
/* ------------------------------------------------------------------ */

static int srw_file_read_at(void *ctx, uint64_t offset, void *buffer,
                            size_t length) {
    FILE *file = (FILE *)ctx;
    if (!file) return -1;
    if (fseeko(file, (off_t)offset, SEEK_SET)) return -1;
    return fread(buffer, 1, length, file) == length ? 0 : -1;
}

int srw_reader_from_file(srw_reader *reader, FILE *file) {
    off_t size;
    if (!reader || !file) return SRW_INVALID;
    if (fseeko(file, 0, SEEK_END)) return SRW_IO;
    size = ftello(file);
    if (size < 0) return SRW_IO;
    if ((uint64_t)size > (uint64_t)UINT32_MAX) return SRW_LIMIT;
    if (fseeko(file, 0, SEEK_SET)) return SRW_IO;
    reader->ctx = file;
    reader->read_at = srw_file_read_at;
    reader->size = (uint64_t)size;
    return SRW_OK;
}

/* ------------------------------------------------------------------ */
/* TIFF parsing                                                       */
/* ------------------------------------------------------------------ */

typedef struct {
    uint32_t width, height, bps, compression;
    uint32_t strip_offsets, strip_bytes, rows_per_strip;
    uint32_t row_table_offset;
    uint32_t cfa_repeat[2];
    uint8_t cfa_pattern[4];
    int has_width, has_height, has_bps, has_compression;
    int has_strip_offsets, has_strip_bytes, has_rows_per_strip;
    int has_row_table, has_cfa_repeat, has_cfa_pattern;
} srw_raw_ifd;

/* Decode up to max_out numeric values of one tag entry. entry points
 * at the 12-byte in-table record (value field at +8). */
static int srw_tag_u32s(srw_decoder *decoder, int little_endian,
                        const uint8_t *entry, uint32_t *dst,
                        uint32_t max_out) {
    uint16_t type = srw_rd16(entry + 2, little_endian);
    uint32_t count = srw_rd32(entry + 4, little_endian);
    uint32_t unit = srw_type_size(type);
    uint64_t total;
    const uint8_t *inline_bytes = entry + 8;
    uint8_t *heap_bytes = NULL;
    const uint8_t *bytes = inline_bytes;
    uint32_t i, todo;
    int status = SRW_OK;

    if (!unit) return SRW_INVALID;
    total = (uint64_t)unit * count;
    if (total > SRW_MAX_ROW_BYTES) return SRW_LIMIT;
    if (total > 4) {
        uint32_t pointer = srw_rd32(inline_bytes, little_endian);
        heap_bytes = (uint8_t *)malloc(total ? (size_t)total : 1);
        if (!heap_bytes) return SRW_NOMEM;
        status = srw_read(decoder, pointer, heap_bytes, (size_t)total);
        if (status) { free(heap_bytes); return status; }
        bytes = heap_bytes;
    }
    todo = count < max_out ? count : max_out;
    /* Report the real count through a negative trick is avoided: the
     * caller only needs the values below and checks counts itself. */
    for (i = 0; i < todo && !status; i++) {
        const uint8_t *p = bytes + (size_t)i * unit;
        switch (unit) {
        case 1: dst[i] = p[0]; break;
        case 2: dst[i] = srw_rd16(p, little_endian); break;
        case 4: dst[i] = srw_rd32(p, little_endian); break;
        default: dst[i] = 0; break; /* 8-byte types: not needed */
        }
    }
    free(heap_bytes);
    (void)todo;
    return status;
}

static uint32_t srw_tag_count(const uint8_t *entry, int little_endian) {
    return srw_rd32(entry + 4, little_endian);
}

static int srw_tag_ascii(srw_decoder *decoder, int little_endian,
                         const uint8_t *entry, char *dst, size_t dst_size) {
    uint32_t count = srw_tag_count(entry, little_endian);
    uint8_t stack_bytes[4];
    uint8_t *heap_bytes = NULL;
    const uint8_t *bytes = entry + 8;
    size_t copy;
    int status = SRW_OK;

    if (!dst_size) return SRW_INVALID;
    dst[0] = '\0';
    if (count > 4096) return SRW_LIMIT;
    if (count > 4) {
        uint32_t pointer = srw_rd32(entry + 8, little_endian);
        heap_bytes = (uint8_t *)malloc(count);
        if (!heap_bytes) return SRW_NOMEM;
        status = srw_read(decoder, pointer, heap_bytes, count);
        if (status) { free(heap_bytes); return status; }
        bytes = heap_bytes;
    } else {
        memcpy(stack_bytes, entry + 8, count);
        bytes = stack_bytes;
    }
    copy = count < dst_size - 1 ? count : dst_size - 1;
    /* Trim the trailing NUL/space padding TIFF writers add. */
    while (copy && (bytes[copy - 1] == '\0' || bytes[copy - 1] == ' ')) copy--;
    memcpy(dst, bytes, copy);
    dst[copy] = '\0';
    free(heap_bytes);
    return status;
}

static int srw_enqueue(uint32_t *queue, uint32_t *tail, uint32_t offset) {
    uint32_t i;
    if (!offset) return SRW_OK;
    for (i = 0; i < *tail; i++)
        if (queue[i] == offset) return SRW_OK;
    if (*tail >= SRW_MAX_IFDS) return SRW_LIMIT;
    queue[(*tail)++] = offset;
    return SRW_OK;
}

/* Walk IFDs from the main TIFF at file offset 0 and select the raw
 * IFD (the one carrying tag 0xA010). */
static int srw_parse_header(srw_decoder *decoder) {
    uint8_t header[8];
    uint32_t queue[SRW_MAX_IFDS];
    uint32_t head = 0, tail = 0;
    int little_endian;
    int have_orientation = 0, have_make = 0, have_model = 0;
    srw_raw_ifd candidate;
    int have_candidate = 0;
    int status;

    memset(&candidate, 0, sizeof(candidate));
    status = srw_read(decoder, 0, header, sizeof(header));
    if (status) return status;
    if (header[0] == 'I' && header[1] == 'I') little_endian = 1;
    else if (header[0] == 'M' && header[1] == 'M') little_endian = 0;
    else return SRW_UNSUPPORTED;
    if (srw_rd16(header + 2, little_endian) != 42) return SRW_UNSUPPORTED;

    status = srw_enqueue(queue, &tail, srw_rd32(header + 4, little_endian));
    if (status) return status;

    while (head < tail && !have_candidate) {
        uint32_t ifd_offset = queue[head++];
        uint8_t count_bytes[2];
        uint32_t count, i;
        uint64_t table_size;
        uint8_t *table;
        srw_raw_ifd raw;
        uint32_t next = 0;

        memset(&raw, 0, sizeof(raw));
        status = srw_read(decoder, ifd_offset, count_bytes, 2);
        if (status) return status;
        count = srw_rd16(count_bytes, little_endian);
        if (count > SRW_MAX_ENTRIES) return SRW_LIMIT;
        table_size = 2 + (uint64_t)count * 12 + 4;
        table = (uint8_t *)malloc((size_t)table_size);
        if (!table) return SRW_NOMEM;
        status = srw_read(decoder, ifd_offset, table, (size_t)table_size);
        if (status) { free(table); return status; }

        for (i = 0; i < count && !status; i++) {
            const uint8_t *entry = table + 2 + (size_t)i * 12;
            uint32_t tag = srw_rd16(entry, little_endian);
            uint32_t values[4];
            switch (tag) {
            case 271:
                if (!have_make) {
                    status = srw_tag_ascii(decoder, little_endian, entry,
                                           decoder->info.make,
                                           sizeof(decoder->info.make));
                    have_make = 1;
                }
                break;
            case 272:
                if (!have_model) {
                    status = srw_tag_ascii(decoder, little_endian, entry,
                                           decoder->info.model,
                                           sizeof(decoder->info.model));
                    have_model = 1;
                }
                break;
            case 274:
                if (!have_orientation &&
                    !srw_tag_u32s(decoder, little_endian, entry, values, 1)) {
                    decoder->info.orientation = values[0];
                    have_orientation = 1;
                }
                break;
            case 330: {
                uint32_t n = srw_tag_count(entry, little_endian);
                uint32_t j;
                uint32_t *offsets;
                if (n > SRW_MAX_IFDS) { status = SRW_LIMIT; break; }
                offsets = (uint32_t *)malloc((n ? n : 1) * sizeof(uint32_t));
                if (!offsets) { status = SRW_NOMEM; break; }
                status = srw_tag_u32s(decoder, little_endian, entry,
                                      offsets, n);
                if (!status)
                    for (j = 0; j < n && !status; j++)
                        status = srw_enqueue(queue, &tail, offsets[j]);
                free(offsets);
                break;
            }
            case 34665:
                if (!srw_tag_u32s(decoder, little_endian, entry, values, 1))
                    status = srw_enqueue(queue, &tail, values[0]);
                break;
            case 256:
                status = srw_tag_u32s(decoder, little_endian, entry,
                                      values, 1);
                raw.width = values[0]; raw.has_width = 1; break;
            case 257:
                status = srw_tag_u32s(decoder, little_endian, entry,
                                      values, 1);
                raw.height = values[0]; raw.has_height = 1; break;
            case 258:
                status = srw_tag_u32s(decoder, little_endian, entry,
                                      values, 1);
                raw.bps = values[0]; raw.has_bps = 1; break;
            case 259:
                status = srw_tag_u32s(decoder, little_endian, entry,
                                      values, 1);
                raw.compression = values[0]; raw.has_compression = 1; break;
            case 273:
                status = srw_tag_u32s(decoder, little_endian, entry,
                                      values, 1);
                raw.strip_offsets = values[0];
                raw.has_strip_offsets = 1; break;
            case 278:
                status = srw_tag_u32s(decoder, little_endian, entry,
                                      values, 1);
                raw.rows_per_strip = values[0];
                raw.has_rows_per_strip = 1; break;
            case 279:
                status = srw_tag_u32s(decoder, little_endian, entry,
                                      values, 1);
                raw.strip_bytes = values[0];
                raw.has_strip_bytes = 1; break;
            case 33421: {
                uint32_t n = srw_tag_count(entry, little_endian);
                status = srw_tag_u32s(decoder, little_endian, entry,
                                      values, 2);
                if (!status && n >= 2) {
                    raw.cfa_repeat[0] = values[0];
                    raw.cfa_repeat[1] = values[1];
                    raw.has_cfa_repeat = 1;
                }
                break;
            }
            case 33422: {
                uint32_t n = srw_tag_count(entry, little_endian);
                status = srw_tag_u32s(decoder, little_endian, entry,
                                      values, 4);
                if (!status && n >= 4) {
                    raw.cfa_pattern[0] = (uint8_t)values[0];
                    raw.cfa_pattern[1] = (uint8_t)values[1];
                    raw.cfa_pattern[2] = (uint8_t)values[2];
                    raw.cfa_pattern[3] = (uint8_t)values[3];
                    raw.has_cfa_pattern = 1;
                }
                break;
            }
            case 0xA010:
                status = srw_tag_u32s(decoder, little_endian, entry,
                                      values, 1);
                raw.row_table_offset = values[0];
                raw.has_row_table = 1; break;
            default:
                break;
            }
        }
        next = srw_rd32(table + 2 + (size_t)count * 12, little_endian);
        free(table);
        if (status) return status;
        if (raw.has_row_table && raw.has_width && raw.has_height &&
            raw.has_compression) {
            candidate = raw;
            have_candidate = 1;
            break;
        }
        status = srw_enqueue(queue, &tail, next);
        if (status) return status;
    }

    if (!have_candidate) return SRW_UNSUPPORTED;

    decoder->info.width = candidate.width;
    decoder->info.height = candidate.height;
    decoder->info.bits_per_sample = candidate.bps;
    decoder->info.compression = candidate.compression;
    decoder->info.row_table_offset = candidate.row_table_offset;
    decoder->info.data_base_offset = candidate.strip_offsets;
    decoder->info.strip_bytes = candidate.strip_bytes;
    decoder->info.rows_per_strip = candidate.rows_per_strip;
    if (candidate.has_cfa_repeat) {
        decoder->info.cfa_repeat_cols = candidate.cfa_repeat[0];
        decoder->info.cfa_repeat_rows = candidate.cfa_repeat[1];
    }
    if (candidate.has_cfa_pattern) {
        memcpy(decoder->info.cfa_pattern, candidate.cfa_pattern, 4);
        decoder->info.has_cfa = 1;
    }
    if (!have_orientation) decoder->info.orientation = 1;
    if (decoder->info.orientation < 1 || decoder->info.orientation > 8)
        decoder->info.orientation = 1;
    return SRW_OK;
}

static int srw_validate_and_load_table(srw_decoder *decoder) {
    const srw_info *info = &decoder->info;
    uint32_t i, max_row = 0;
    uint8_t *table;
    uint64_t table_bytes;

    if (!info->width || !info->height ||
        info->width > SRW_MAX_DIMENSION ||
        info->height > SRW_MAX_DIMENSION)
        return SRW_INVALID;
    if (info->compression != 0x8002u) return SRW_UNSUPPORTED;
    if (info->bits_per_sample != 12) return SRW_UNSUPPORTED;
    if (!info->strip_bytes) return SRW_INVALID;
    /* One strip carries the whole frame in NX300M SRW. A smaller
     * RowsPerStrip would mean multi-strip layout, not in v1 scope. */
    if (info->rows_per_strip && info->rows_per_strip < info->height)
        return SRW_UNSUPPORTED;
    if ((uint64_t)info->data_base_offset + info->strip_bytes >
        decoder->reader.size)
        return SRW_INVALID;

    table_bytes = (uint64_t)info->height * 4;
    if (table_bytes > SRW_MAX_ROW_BYTES) return SRW_LIMIT;
    table = (uint8_t *)malloc((size_t)table_bytes);
    if (!table) return SRW_NOMEM;
    {
        int status = srw_read(decoder, info->row_table_offset, table,
                              (size_t)table_bytes);
        if (status) { free(table); return status; }
    }
    decoder->row_offsets =
        (uint32_t *)malloc((size_t)(info->height * sizeof(uint32_t)));
    if (!decoder->row_offsets) { free(table); return SRW_NOMEM; }
    for (i = 0; i < info->height; i++) {
        uint32_t off = srw_rd32(table + (size_t)i * 4, 1); /* LE table */
        uint32_t len;
        if (i && off <= decoder->row_offsets[i - 1]) {
            free(table);
            return SRW_INVALID;
        }
        decoder->row_offsets[i] = off;
        len = (i + 1 < info->height)
                  ? srw_rd32(table + (size_t)(i + 1) * 4, 1) - off
                  : info->strip_bytes - off;
        if (!len || len > SRW_MAX_ROW_BYTES) {
            free(table);
            return SRW_INVALID;
        }
        if (len > max_row) max_row = len;
    }
    free(table);
    if (info->height && decoder->row_offsets[info->height - 1] >=
                             info->strip_bytes)
        return SRW_INVALID;

    decoder->row_buf_cap = (size_t)max_row + 8;
    decoder->row_buf = (uint8_t *)malloc(decoder->row_buf_cap);
    if (!decoder->row_buf) return SRW_NOMEM;
    for (i = 0; i < 3; i++) {
        decoder->rows[i] =
            (uint16_t *)malloc((size_t)info->width * sizeof(uint16_t));
        if (!decoder->rows[i]) return SRW_NOMEM;
    }
    for (i = 0; i < 2; i++) {
        decoder->emit[i] =
            (uint16_t *)malloc((size_t)info->width * sizeof(uint16_t));
        if (!decoder->emit[i]) return SRW_NOMEM;
    }
    decoder->stats.buffer_bytes =
        (uint32_t)(info->height * 4 + decoder->row_buf_cap +
                   5ull * info->width * sizeof(uint16_t));
    return SRW_OK;
}

/* ------------------------------------------------------------------ */
/* Lifecycle                                                          */
/* ------------------------------------------------------------------ */

int srw_decoder_open(srw_decoder *decoder, const srw_reader *reader) {
    int status;
    if (!decoder || !reader || !reader->read_at) return SRW_INVALID;
    memset(decoder, 0, sizeof(*decoder));
    decoder->reader = *reader;
    decoder->info.orientation = 1;
    status = srw_parse_header(decoder);
    if (!status) status = srw_validate_and_load_table(decoder);
    if (status) {
        srw_decoder_close(decoder);
        return status;
    }
    /* Effective area: LibRaw's Samsung identify rule for this sensor
     * readout (raw_height == 3714). See srw.h. */
    decoder->info.white_level = (1u << decoder->info.bits_per_sample) - 1;
    decoder->info.black_level = 0;
    if (srw_starts_with_ci(decoder->info.make, "SAMSUNG") &&
        decoder->info.height == 3714 &&
        decoder->info.width >= 5536) {
        decoder->info.effective_width = 5536;
        decoder->info.effective_height = decoder->info.height - 18;
        if (decoder->info.width == 5600) {
            decoder->info.effective_left = decoder->info.width - 5536;
            decoder->info.effective_top = 18;
        }
    } else {
        decoder->info.effective_left = 0;
        decoder->info.effective_top = 0;
        decoder->info.effective_width = decoder->info.width;
        decoder->info.effective_height = decoder->info.height;
    }
    return SRW_OK;
}

int srw_decoder_open_path(srw_decoder *decoder, const char *path) {
    FILE *file;
    srw_reader reader;
    int status;
    if (!decoder || !path) return SRW_INVALID;
    memset(decoder, 0, sizeof(*decoder));
    file = fopen(path, "rb");
    if (!file) return SRW_IO;
    status = srw_reader_from_file(&reader, file);
    if (!status) status = srw_decoder_open(decoder, &reader);
    if (status) {
        fclose(file);
        memset(decoder, 0, sizeof(*decoder));
        return status;
    }
    decoder->owned_file = file;
    return SRW_OK;
}

void srw_decoder_close(srw_decoder *decoder) {
    uint32_t i;
    if (!decoder) return;
    free(decoder->row_offsets);
    free(decoder->row_buf);
    for (i = 0; i < 3; i++) free(decoder->rows[i]);
    for (i = 0; i < 2; i++) free(decoder->emit[i]);
    if (decoder->owned_file) fclose(decoder->owned_file);
    memset(decoder, 0, sizeof(*decoder));
}

const srw_info *srw_decoder_info(const srw_decoder *decoder) {
    return decoder ? &decoder->info : NULL;
}

const srw_stats *srw_decoder_stats(const srw_decoder *decoder) {
    return decoder ? &decoder->stats : NULL;
}

/* ------------------------------------------------------------------ */
/* Bit reader (LibRaw ph1_bithuff word order, bounded by the row)     */
/* ------------------------------------------------------------------ */

typedef struct {
    const uint8_t *buffer;
    size_t length;          /* compressed row bytes */
    uint64_t total_bits;
    uint64_t bitpos;        /* bits consumed */
    uint64_t bitbuf;
    int vbits;
    size_t bytepos;         /* next 4-byte word to load */
    int error;
} srw_bits;

static uint32_t srw_get_bits(srw_bits *bits, int count) {
    uint32_t value;
    if (!count) return 0;
    if (bits->error) return 0;
    if (bits->bitpos + (uint64_t)count > bits->total_bits) {
        bits->error = 1;
        return 0;
    }
    if (bits->vbits < count) {
        uint32_t word = 0;
        int k;
        for (k = 0; k < 4; k++) {
            size_t at = bits->bytepos + (size_t)k;
            uint8_t byte = at < bits->length ? bits->buffer[at] : 0;
            word |= (uint32_t)byte << (8 * k);
        }
        bits->bytepos += 4;
        bits->bitbuf = (bits->bitbuf << 32) | word;
        bits->vbits += 32;
    }
    value = (uint32_t)((bits->bitbuf << (64 - bits->vbits)) >>
                       (64 - count));
    bits->vbits -= count;
    bits->bitpos += (uint64_t)count;
    return value;
}

static int32_t srw_sign_extend(uint32_t value, int count) {
    if (!count) return 0;
    if (value & (1u << (count - 1)))
        return (int32_t)value - (int32_t)(1u << count);
    return (int32_t)value;
}

/* Decode one row into rows[y % 3] (pre-transpose). */
static int srw_decode_row(srw_decoder *decoder, uint32_t y) {
    const srw_info *info = &decoder->info;
    uint32_t offset = decoder->row_offsets[y];
    uint32_t row_length =
        (y + 1 < info->height) ? decoder->row_offsets[y + 1] - offset
                               : info->strip_bytes - offset;
    uint16_t *curr = decoder->rows[y % 3];
    srw_bits bits;
    int length_reg[4];
    uint32_t col0;
    int status;

    status = srw_read(decoder,
                      (uint64_t)info->data_base_offset + offset,
                      decoder->row_buf, row_length);
    if (status) return status;
    memset(&bits, 0, sizeof(bits));
    bits.buffer = decoder->row_buf;
    bits.length = row_length;
    bits.total_bits = (uint64_t)row_length * 8;
    memset(curr, 0, (size_t)info->width * sizeof(uint16_t));
    length_reg[0] = length_reg[1] = length_reg[2] = length_reg[3] =
        (y < 2) ? 7 : 4;

    for (col0 = 0; col0 < info->width; col0 += 16) {
        uint32_t dir = srw_get_bits(&bits, 1);
        uint32_t op[4];
        uint32_t c;
        int pass;
        if (bits.error) return SRW_INVALID;
        for (c = 0; c < 4; c++) {
            op[c] = srw_get_bits(&bits, 2);
            if (bits.error) return SRW_INVALID;
        }
        /* Length updates (including the 4-bit loads for op 3) happen
         * only after all four ops are read, matching LibRaw. */
        for (c = 0; c < 4; c++) {
            switch (op[c]) {
            case 3:
                length_reg[c] = (int)srw_get_bits(&bits, 4);
                break;
            case 2:
                length_reg[c]--;
                break;
            case 1:
                length_reg[c]++;
                break;
            default:
                break;
            }
            if (bits.error) return SRW_INVALID;
            if (length_reg[c] < 0 || length_reg[c] > 16)
                return SRW_INVALID;
            if ((uint32_t)length_reg[c] > decoder->stats.max_length_seen)
                decoder->stats.max_length_seen = (uint32_t)length_reg[c];
        }
        decoder->stats.blocks_decoded++;

        /* LibRaw order: even offsets, then odd offsets. All 16 delta
         * fields are consumed even in the padded tail block; only
         * in-width values are stored (see srw.h tail note). */
        for (pass = 0; pass < 2; pass++) {
            uint32_t k;
            for (k = 0; k < 8; k++) {
                uint32_t c = pass ? (2 * k + 1) : (2 * k);
                uint32_t group = ((c & 1) << 1) | (c >> 3);
                int count = length_reg[group];
                uint32_t raw = srw_get_bits(&bits, count);
                int32_t delta, pred, value;
                uint32_t x;
                if (bits.error) return SRW_INVALID;
                delta = srw_sign_extend(raw, count);
                x = col0 + c;
                if (x >= info->width) {
                    decoder->stats.values_discarded++;
                    continue;
                }
                if (!dir) {
                    /* LibRaw: RAW(row, col + (c | -2)) with col the
                     * block start, i.e. a per-block constant predictor:
                     * pixel col0-2 for even offsets, col0-1 for odd. */
                    pred = (col0 == 0)
                               ? 128
                               : curr[col0 - ((c & 1) ? 1 : 2)];
                } else if (c & 1) {
                    if (y < 2) return SRW_INVALID;
                    pred = decoder->rows[(y - 2) % 3][x];
                } else {
                    if (y < 1) return SRW_INVALID;
                    pred = decoder->rows[(y - 1) % 3][x];
                }
                value = pred + delta;
                if (value < 0 || value > (int32_t)info->white_level)
                    return SRW_INVALID;
                curr[x] = (uint16_t)value;
            }
        }
    }
    decoder->stats.rows_decoded++;
    return SRW_OK;
}

/* Build the post-transpose emit pair from pre-transpose rows a (even)
 * and b (odd): swap a[x+1] with b[x] for even x. */
static void srw_emit_pair(srw_decoder *decoder, const uint16_t *a,
                          const uint16_t *b) {
    uint32_t width = decoder->info.width;
    uint32_t x;
    uint16_t *ea = decoder->emit[0];
    uint16_t *eb = decoder->emit[1];
    for (x = 0; x + 1 < width; x += 2) {
        ea[x] = a[x];
        ea[x + 1] = b[x];
        eb[x] = a[x + 1];
        eb[x + 1] = b[x + 1];
    }
    if (width & 1) {
        ea[width - 1] = a[width - 1];
        eb[width - 1] = b[width - 1];
    }
}

/* Shared streaming loop. sink receives each completed pair (or the
 * final unpaired row with second == NULL) and returns nonzero to
 * abort. */
typedef int (*srw_pair_sink)(void *ctx, uint32_t y, const uint16_t *first,
                             const uint16_t *second);

static int srw_decode_all(srw_decoder *decoder, srw_pair_sink sink,
                          void *ctx, uint32_t decode_end) {
    uint32_t y;
    int status = SRW_OK;
    if (!decoder->row_offsets || !decoder->rows[0] || !sink)
        return SRW_INVALID;
    if (decode_end > decoder->info.height)
        decode_end = decoder->info.height;
    for (y = 0; y < decode_end && !status; y++) {
        status = srw_decode_row(decoder, y);
        if (status) break;
        if (y & 1) {
            uint32_t pair_y = y - 1;
            srw_emit_pair(decoder, decoder->rows[pair_y % 3],
                          decoder->rows[y % 3]);
            if (sink(ctx, pair_y, decoder->emit[0], decoder->emit[1]))
                status = SRW_ABORTED;
        }
    }
    if (!status && decode_end == decoder->info.height &&
        (decoder->info.height & 1)) {
        uint32_t y_last = decoder->info.height - 1;
        memcpy(decoder->emit[0], decoder->rows[y_last % 3],
               (size_t)decoder->info.width * sizeof(uint16_t));
        if (sink(ctx, y_last, decoder->emit[0], NULL))
            status = SRW_ABORTED;
    }
    return status;
}

/* ------------------------------------------------------------------ */
/* Public streaming APIs                                              */
/* ------------------------------------------------------------------ */

typedef struct {
    uint32_t y0, y1, width;
    srw_row_fn callback;
    void *ctx;
} srw_rows_ctx2;

static int srw_rows_sink2(void *vctx, uint32_t y, const uint16_t *first,
                          const uint16_t *second) {
    srw_rows_ctx2 *ctx = (srw_rows_ctx2 *)vctx;
    if (y >= ctx->y0 && y < ctx->y1 &&
        ctx->callback(ctx->ctx, y, first, ctx->width))
        return 1;
    if (second && y + 1 >= ctx->y0 && y + 1 < ctx->y1 &&
        ctx->callback(ctx->ctx, y + 1, second, ctx->width))
        return 1;
    return 0;
}

int srw_decode_rows(srw_decoder *decoder, uint32_t y0, uint32_t y1,
                    srw_row_fn callback, void *ctx) {
    srw_rows_ctx2 sink;
    if (!decoder || !callback || !decoder->row_offsets)
        return SRW_INVALID;
    if (y0 > y1 || y1 > decoder->info.height) return SRW_INVALID;
    if (y0 == y1) return SRW_OK;
    sink.y0 = y0;
    sink.y1 = y1;
    sink.width = decoder->info.width;
    sink.callback = callback;
    sink.ctx = ctx;
    {
        /* Rows before y0 are decoded for predictors, but nothing past
         * the pair containing y1-1 is needed. */
        uint32_t decode_end = ((y1 - 1) & ~1u) + 2;
        if (decode_end > decoder->info.height)
            decode_end = decoder->info.height;
        return srw_decode_all(decoder, srw_rows_sink2, &sink, decode_end);
    }
}

typedef struct {
    const srw_info *info;
    const float *wb;             /* per output channel R,G,B; NULL = unity */
    uint8_t post_pattern[4];     /* CFA codes in post-transpose coords */
    uint16_t *preview_row;       /* (width/2) * 3 samples */
    uint32_t out_width;
    srw_preview_fn callback;
    void *ctx;
} srw_preview_sink_ctx;

static int srw_preview_sink(void *vctx, uint32_t y, const uint16_t *first,
                            const uint16_t *second) {
    srw_preview_sink_ctx *ctx = (srw_preview_sink_ctx *)vctx;
    static const uint32_t pos_code[4] = {0, 1, 2, 3}; /* raster slots */
    uint32_t cx;
    if (!second) return 0; /* odd trailing row: no complete cell row */
    for (cx = 0; cx < ctx->out_width; cx++) {
        uint32_t sum[3] = {0, 0, 0};
        uint32_t count[3] = {0, 0, 0};
        uint16_t samples[4];
        uint32_t s;
        samples[0] = first[2 * cx];
        samples[1] = first[2 * cx + 1];
        samples[2] = second[2 * cx];
        samples[3] = second[2 * cx + 1];
        for (s = 0; s < 4; s++) {
            uint32_t code = ctx->post_pattern[pos_code[s]];
            if (code < 3) {
                sum[code] += samples[s];
                count[code]++;
            }
        }
        {
            uint32_t code;
            for (code = 0; code < 3; code++) {
                uint32_t mean = count[code]
                                    ? (sum[code] + count[code] / 2) /
                                          count[code]
                                    : 0;
                uint32_t out = mean;
                if (ctx->wb) {
                    float scaled = (float)mean * ctx->wb[code] + 0.5f;
                    if (!(scaled >= 0.0f)) {
                        out = 0;
                    } else if (scaled >= (float)ctx->info->white_level) {
                        out = ctx->info->white_level;
                    } else {
                        out = (uint32_t)scaled;
                    }
                }
                ctx->preview_row[3 * cx + code] = (uint16_t)out;
            }
        }
    }
    return ctx->callback(ctx->ctx, y / 2, ctx->preview_row,
                         ctx->out_width)
               ? 1
               : 0;
}

int srw_decode_preview_rgb16(srw_decoder *decoder, const float *wb,
                             srw_preview_fn callback, void *ctx) {
    srw_preview_sink_ctx sink;
    uint32_t counts[4] = {0, 0, 0, 0};
    uint32_t i;
    int status;
    if (!decoder || !callback) return SRW_INVALID;
    memset(&sink, 0, sizeof(sink));
    /* Channel of each post-transpose position. For Samsung's
     * 3714-row readout LibRaw hardcodes the post-swap pattern
     * (filters 0x61616161, raw_pattern [[1,0],[2,3]] in LibRaw
     * colour indices), which in TIFF CFA codes (0=R,1=G,2=B) is
     * GRBG: {{G,R},{B,G}}. Using the file CFAPattern bytes directly
     * here would misassign channels (visible as a magenta cast).
     * Other files follow their samples through the transpose:
     * off-diagonal pattern entries swap places. */
    if (srw_starts_with_ci(decoder->info.make, "SAMSUNG") &&
        decoder->info.height == 3714) {
        sink.post_pattern[0] = 1;
        sink.post_pattern[1] = 0;
        sink.post_pattern[2] = 2;
        sink.post_pattern[3] = 1;
    } else {
        if (!decoder->info.has_cfa) return SRW_UNSUPPORTED;
        if (decoder->info.cfa_repeat_cols != 2 ||
            decoder->info.cfa_repeat_rows != 2)
            return SRW_UNSUPPORTED;
        sink.post_pattern[0] = decoder->info.cfa_pattern[0];
        sink.post_pattern[1] = decoder->info.cfa_pattern[2];
        sink.post_pattern[2] = decoder->info.cfa_pattern[1];
        sink.post_pattern[3] = decoder->info.cfa_pattern[3];
    }
    for (i = 0; i < 4; i++) {
        if (sink.post_pattern[i] > 3) return SRW_UNSUPPORTED;
        counts[sink.post_pattern[i]]++;
    }
    if (counts[0] != 1 || counts[1] != 2 || counts[2] != 1 ||
        counts[3] != 0)
        return SRW_UNSUPPORTED;
    if (wb) {
        for (i = 0; i < 3; i++)
            if (!(wb[i] >= 0.0f)) return SRW_INVALID; /* also rejects NaN */
    }
    sink.info = &decoder->info;
    sink.wb = wb;
    sink.out_width = decoder->info.width / 2;
    sink.callback = callback;
    sink.ctx = ctx;
    sink.preview_row =
        (uint16_t *)malloc((size_t)sink.out_width * 3 * sizeof(uint16_t));
    if (!sink.preview_row) return SRW_NOMEM;
    status = srw_decode_all(decoder, srw_preview_sink, &sink,
                            decoder->info.height);
    free(sink.preview_row);
    return status;
}
