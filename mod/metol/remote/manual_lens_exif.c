#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "manual_lens_exif.h"
#include "../mod_paths.h"
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/file.h>
#include <sys/inotify.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define MLE_LABEL_MAX 24u
#define MLE_HEAD_LIMIT (128u * 1024u)
#define MLE_FILE_MAX (128u * 1024u * 1024u)
#define MLE_TIFF_OFFSET 12u
#define MLE_PATCH_MIN 18u
#define MLE_PATCH_MAX 700u
#define MLE_PENDING_SLOTS 64u
#define MLE_MEDIA_MAX_DIRS 64u
#define MLE_PROBE_OUTPUT_MAX 8192u
#define MLE_PROBE_TIMEOUT_MS 2500
#define MLE_CONFIG_MAX_FILE 65536u

/* ------------------------------------------------------------------ */
/* Small byte/stat helpers                                             */
/* ------------------------------------------------------------------ */

static uint16_t mle_be16(const unsigned char *p) {
    return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}

static uint32_t mle_be32(const unsigned char *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static void mle_put_be16(unsigned char *p, uint32_t value) {
    p[0] = (unsigned char)(value >> 8);
    p[1] = (unsigned char)value;
}

static void mle_put_be32(unsigned char *p, uint32_t value) {
    p[0] = (unsigned char)(value >> 24);
    p[1] = (unsigned char)(value >> 16);
    p[2] = (unsigned char)(value >> 8);
    p[3] = (unsigned char)value;
}

static int mle_same_stat(const struct stat *a, const struct stat *b) {
    return a->st_dev == b->st_dev && a->st_ino == b->st_ino &&
           a->st_size == b->st_size &&
           a->st_mtim.tv_sec == b->st_mtim.tv_sec &&
           a->st_mtim.tv_nsec == b->st_mtim.tv_nsec &&
           a->st_ctim.tv_sec == b->st_ctim.tv_sec &&
           a->st_ctim.tv_nsec == b->st_ctim.tv_nsec;
}

static int mle_range(uint64_t offset, uint64_t length, size_t bound) {
    return offset <= (uint64_t)bound && length <= (uint64_t)bound - offset;
}

static long long mle_now_ms(void) {
    struct timespec value;
    if (!clock_gettime(CLOCK_MONOTONIC, &value) && value.tv_sec >= 0 &&
        value.tv_nsec >= 0 && value.tv_nsec < 1000000000L)
        return (long long)value.tv_sec * 1000 + value.tv_nsec / 1000000;
    return 0;
}

static int mle_seek_at(int fd, off_t offset) {
    off_t result;
    do {
        result = lseek(fd, offset, SEEK_SET);
    } while (result < 0 && errno == EINTR);
    return result == offset;
}

static int mle_read_at(int fd, void *buffer, size_t length, off_t offset) {
    if (!mle_seek_at(fd, offset)) return 0;
    unsigned char *out = (unsigned char *)buffer;
    size_t used = 0;
    while (used < length) {
        ssize_t count = read(fd, out + used, length - used);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) return 0;
        used += (size_t)count;
    }
    return 1;
}

/* Writes length bytes at offset, retrying EINTR. progress_out (when present)
 * reports how many bytes were accepted before failure so callers can tell a
 * zero-progress failure from a partial modification. */
static int mle_write_range(int fd, const void *buffer, size_t length,
                           off_t offset, size_t *progress_out) {
    if (progress_out) *progress_out = 0;
    if (!mle_seek_at(fd, offset)) return 0;
    const unsigned char *in = (const unsigned char *)buffer;
    size_t used = 0;
    while (used < length) {
        ssize_t count = write(fd, in + used, length - used);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) return 0;
        used += (size_t)count;
        if (progress_out) *progress_out = used;
    }
    return 1;
}

static int mle_sync_fd(int fd) {
    int result;
    do {
        result = fsync(fd);
    } while (result < 0 && errno == EINTR);
    return result == 0;
}

/* ------------------------------------------------------------------ */
/* Reviewed stock NX300M JPEG/EXIF structure                           */
/* ------------------------------------------------------------------ */

struct mle_ifd0_out {
    uint16_t tag;
    uint32_t entry_off;
    uint32_t orig_off;
    uint32_t bytes;
};

struct mle_layout {
    uint32_t tiff_len;
    uint32_t orientation;
    uint32_t width, height;
    uint32_t exif_ptr_field_off;
    uint32_t maker_off, maker_len;
    uint32_t interop_off;
    uint32_t ifd1_off;
    uint32_t thumb_off, thumb_len;
    struct mle_ifd0_out out[7];
    unsigned out_count;
};

struct mle_expect {
    uint16_t tag, type;
    uint32_t count;
    uint32_t off; /* 0 = inline, for ExifIFD out-of-line fixed offsets */
};

static const struct mle_expect mle_ifd0_expect[11] = {
    {0x010e, 2, 12, 0}, {0x010f, 2, 8, 0}, {0x0110, 2, 8, 0},
    {0x0112, 3, 1, 0}, {0x011a, 5, 1, 0}, {0x011b, 5, 1, 0},
    {0x0128, 3, 1, 0}, {0x0131, 2, 6, 0}, {0x0132, 2, 20, 0},
    {0x0213, 3, 1, 0}, {0x8769, 4, 1, 0}
};

static const struct mle_expect mle_exif_expect[30] = {
    {0x829a, 5, 1, 620}, {0x829d, 5, 1, 628},
    {0x8822, 3, 1, 0}, {0x8827, 3, 1, 0},
    {0x9000, 7, 4, 0}, {0x9003, 2, 20, 636}, {0x9004, 2, 20, 656},
    {0x9101, 7, 4, 0}, {0x9204, 10, 1, 676}, {0x9205, 5, 1, 684},
    {0x9207, 3, 1, 0}, {0x9208, 3, 1, 0}, {0x9209, 3, 1, 0},
    {0x920a, 5, 1, 692}, {0x927c, 7, 0, 716},
    {0xa000, 7, 4, 0}, {0xa001, 3, 1, 0}, {0xa002, 4, 1, 0},
    {0xa003, 4, 1, 0}, {0xa005, 4, 1, 0}, {0xa217, 3, 1, 0},
    {0xa402, 3, 1, 0}, {0xa403, 3, 1, 0}, {0xa404, 5, 1, 700},
    {0xa405, 3, 1, 0}, {0xa406, 3, 1, 0}, {0xa408, 3, 1, 0},
    {0xa409, 3, 1, 0}, {0xa40a, 3, 1, 0}, {0xa500, 5, 1, 708}
};

static uint32_t mle_type_size(uint16_t type) {
    switch (type) {
    case 1: case 2: case 6: case 7: return 1;
    case 3: case 8: return 2;
    case 4: case 9: case 11: return 4;
    case 5: case 10: case 12: return 8;
    default: return 0;
    }
}

static int mle_ifd_bounds(const unsigned char *tiff, size_t len, uint32_t offset,
                          unsigned *count_out, uint32_t *next_out,
                          uint32_t *end_out) {
    if ((offset & 1u) || (uint64_t)offset + 2 > (uint64_t)len) return 0;
    unsigned count = mle_be16(tiff + offset);
    if (!count || count > 128) return 0;
    uint64_t end = (uint64_t)offset + 2 + (uint64_t)count * 12 + 4;
    if (end > (uint64_t)len) return 0;
    *count_out = count;
    *next_out = mle_be32(tiff + offset + 2 + count * 12);
    *end_out = (uint32_t)end;
    return 1;
}

static int mle_datetime20(const unsigned char *p) {
    static const char shape[] = "dddd:dd:dd dd:dd:dd";
    for (unsigned i = 0; i < 19; i++) {
        unsigned char c = p[i];
        if (shape[i] == 'd') {
            if (c < '0' || c > '9') return 0;
        } else if (c != (unsigned char)shape[i]) return 0;
    }
    return p[19] == 0;
}

static int mle_parse_stock_tiff(const unsigned char *tiff, size_t len,
                                struct mle_layout *layout) {
    memset(layout, 0, sizeof *layout);
    if (len < 1000 || len > 65535u) return 0;
    layout->tiff_len = (uint32_t)len;
    if (tiff[0] != 'M' || tiff[1] != 'M') return 0;
    if (mle_be16(tiff + 2) != 42 || mle_be32(tiff + 4) != 8) return 0;

    unsigned count = 0;
    uint32_t next = 0, table_end = 0;
    if (!mle_ifd_bounds(tiff, len, 8, &count, &next, &table_end)) return 0;
    if (count != 11 || table_end != 146) return 0;
    uint32_t ifd1_off = next;
    unsigned char covered[108];
    memset(covered, 0, sizeof covered);

    for (unsigned i = 0; i < 11; i++) {
        const unsigned char *entry = tiff + 10 + i * 12;
        uint16_t tag = mle_be16(entry);
        uint16_t type = mle_be16(entry + 2);
        uint32_t number = mle_be32(entry + 4);
        if (tag != mle_ifd0_expect[i].tag || type != mle_ifd0_expect[i].type ||
            number != mle_ifd0_expect[i].count) return 0;
        const unsigned char *raw = entry + 8;
        uint32_t unit = mle_type_size(type);
        uint32_t bytes = unit * number;
        if (!unit || bytes <= 4) {
            if (tag == 0x0112) {
                if (raw[2] || raw[3]) return 0;
                unsigned orientation = mle_be16(raw);
                if (orientation < 1 || orientation > 8) return 0;
                layout->orientation = orientation;
            } else if (tag == 0x0128 || tag == 0x0213) {
                if (raw[2] || raw[3] || mle_be16(raw) != 2) return 0;
            } else if (tag == 0x8769) {
                if (mle_be32(raw) != 254) return 0;
                layout->exif_ptr_field_off = 10 + i * 12 + 8;
            } else return 0;
            continue;
        }
        uint32_t off = mle_be32(raw);
        if ((off & 1u) || off < 146 || !mle_range(off, bytes, 254)) return 0;
        for (uint32_t k = 0; k < bytes; k++) {
            if (covered[off - 146 + k]) return 0;
            covered[off - 146 + k] = 1;
        }
        const unsigned char *value = tiff + off;
        if (tag == 0x010e) {
            if (bytes != 12 || memcmp(value, "SAMSUNG CSC", 12)) return 0;
        } else if (tag == 0x010f) {
            if (bytes != 8 || memcmp(value, "SAMSUNG", 8)) return 0;
        } else if (tag == 0x0110) {
            if (bytes != 8 || memcmp(value, "NX300M ", 8)) return 0;
        } else if (tag == 0x0131) {
            if (bytes != 6 || memcmp(value, "1.15 ", 6)) return 0;
        } else if (tag == 0x0132) {
            if (bytes != 20 || !mle_datetime20(value)) return 0;
        } else if (tag == 0x011a || tag == 0x011b) {
            if (bytes != 8 || mle_be32(value + 4) == 0) return 0;
        } else return 0;
        if (layout->out_count >= 7) return 0;
        struct mle_ifd0_out *out = &layout->out[layout->out_count++];
        out->tag = tag;
        out->entry_off = 10 + i * 12;
        out->orig_off = off;
        out->bytes = bytes;
    }
    if (layout->out_count != 7 || !layout->exif_ptr_field_off) return 0;
    for (unsigned i = 0; i < 108; i++)
        if (!covered[i] && tiff[146 + i] != 0) return 0;

    /* Exif IFD, 30 reviewed entries, table at 254..620. */
    if (!mle_ifd_bounds(tiff, len, 254, &count, &next, &table_end)) return 0;
    if (count != 30 || next != 0 || table_end != 620) return 0;
    uint32_t maker_len = 0, interop_off = 0;
    for (unsigned i = 0; i < 30; i++) {
        const unsigned char *entry = tiff + 256 + i * 12;
        uint16_t tag = mle_be16(entry);
        uint16_t type = mle_be16(entry + 2);
        uint32_t number = mle_be32(entry + 4);
        const struct mle_expect *expect = &mle_exif_expect[i];
        if (tag != expect->tag || type != expect->type) return 0;
        if (tag != 0x927c && number != expect->count) return 0;
        if (tag == 0x927c && (!number || number > 60000u)) return 0;
        const unsigned char *raw = entry + 8;
        if (expect->off) {
            if (mle_be32(raw) != expect->off) return 0;
            uint32_t unit = mle_type_size(type);
            uint64_t bytes = (uint64_t)number * unit;
            if (!unit || !mle_range(expect->off, bytes, len)) return 0;
            if (tag == 0x927c) {
                maker_len = number;
                layout->maker_off = expect->off;
                layout->maker_len = number;
            }
            continue;
        }
        uint32_t unit = mle_type_size(type);
        uint32_t bytes = unit * number;
        if (!unit || bytes > 4) return 0;
        if (type == 3 && number == 1) {
            if (raw[2] || raw[3]) return 0;
            uint32_t value = mle_be16(raw);
            if (tag == 0x8827) {
                if (value < 1 || value > 65535) return 0;
            } else if (tag == 0xa001) {
                if (value != 1) return 0;
            }
        } else if (tag == 0x9000) {
            if (memcmp(raw, "0221", 4)) return 0;
        } else if (tag == 0x9101) {
            if (raw[0] != 1 || raw[1] != 2 || raw[2] != 3 || raw[3] != 0) return 0;
        } else if (tag == 0xa000) {
            if (memcmp(raw, "0100", 4)) return 0;
        } else if (tag == 0xa002) {
            layout->width = mle_be32(raw);
            if (!layout->width || layout->width > 65535u) return 0;
        } else if (tag == 0xa003) {
            layout->height = mle_be32(raw);
            if (!layout->height || layout->height > 65535u) return 0;
        } else if (tag == 0xa005) {
            interop_off = mle_be32(raw);
        } else if (tag != 0x9207 && tag != 0x9208 && tag != 0x9209 &&
                   tag != 0xa217 && tag != 0xa402 && tag != 0xa403 &&
                   tag != 0xa405 && tag != 0xa406 && tag != 0xa408 &&
                   tag != 0xa409 && tag != 0xa40a) return 0;
    }
    if (layout->width == 0 || layout->height == 0 || !maker_len) return 0;
    uint64_t maker_end = (uint64_t)layout->maker_off + maker_len;
    if (maker_end > len) return 0;

    /* Known Exif value area: 620..716 then MakerNote at 716. */
    if (layout->maker_off != 716) return 0;
    if (interop_off != (uint32_t)maker_end) return 0;
    layout->interop_off = interop_off;

    /* ExposureTime, FNumber, dates, exposure fields, focal and lens rationals. */
    if (!mle_datetime20(tiff + 636) || !mle_datetime20(tiff + 656)) return 0;
    {
        uint32_t focal_num = mle_be32(tiff + 692);
        uint32_t focal_den = mle_be32(tiff + 696);
        uint32_t fnum = mle_be32(tiff + 628);
        uint32_t fden = mle_be32(tiff + 632);
        if (focal_num != 0 || focal_den != 1) return 0;
        if (fnum != 0 || fden != 0) return 0;
    }

    /* Interop IFD exactly follows MakerNote; 2 fixed entries. */
    if (!mle_ifd_bounds(tiff, len, interop_off, &count, &next, &table_end)) return 0;
    if (count != 2 || next != 0 || table_end != interop_off + 30) return 0;
    {
        const unsigned char *e1 = tiff + interop_off + 2;
        const unsigned char *e2 = e1 + 12;
        if (mle_be16(e1) != 0x0001 || mle_be16(e1 + 2) != 2 || mle_be32(e1 + 4) != 4 ||
            memcmp(e1 + 8, "R98", 4)) return 0;
        if (mle_be16(e2) != 0x0002 || mle_be16(e2 + 2) != 7 || mle_be32(e2 + 4) != 4 ||
            memcmp(e2 + 8, "0100", 4)) return 0;
    }

    /* IFD1 exactly follows Interop; 6 reviewed entries. */
    if (ifd1_off != interop_off + 30) return 0;
    if (!mle_ifd_bounds(tiff, len, ifd1_off, &count, &next, &table_end)) return 0;
    if (count != 6 || next != 0 || table_end != ifd1_off + 78) return 0;
    layout->ifd1_off = ifd1_off;
    {
        static const struct mle_expect ifd1_expect[6] = {
            {0x0103, 3, 1, 0}, {0x011a, 5, 1, 0}, {0x011b, 5, 1, 0},
            {0x0128, 3, 1, 0}, {0x0201, 4, 1, 0}, {0x0202, 4, 1, 0}
        };
        uint32_t xres_off = 0, yres_off = 0, thumb_off = 0, thumb_len = 0;
        for (unsigned i = 0; i < 6; i++) {
            const unsigned char *entry = tiff + ifd1_off + 2 + i * 12;
            uint16_t tag = mle_be16(entry);
            if (tag != ifd1_expect[i].tag || mle_be16(entry + 2) != ifd1_expect[i].type ||
                mle_be32(entry + 4) != ifd1_expect[i].count) return 0;
            const unsigned char *raw = entry + 8;
            if (tag == 0x0103) {
                if (raw[2] || raw[3] || mle_be16(raw) != 6) return 0;
            } else if (tag == 0x0128) {
                if (raw[2] || raw[3] || mle_be16(raw) != 2) return 0;
            } else if (tag == 0x011a) {
                xres_off = mle_be32(raw);
                if (xres_off != table_end || !mle_range(xres_off, 8, len) ||
                    mle_be32(tiff + xres_off + 4) == 0) return 0;
            } else if (tag == 0x011b) {
                yres_off = mle_be32(raw);
                if (yres_off != table_end + 8 || !mle_range(yres_off, 8, len) ||
                    mle_be32(tiff + yres_off + 4) == 0) return 0;
            } else if (tag == 0x0201) {
                thumb_off = mle_be32(raw);
            } else if (tag == 0x0202) {
                thumb_len = mle_be32(raw);
            }
        }
        if (thumb_off != table_end + 16 || !thumb_len ||
            (uint64_t)thumb_off + thumb_len != (uint64_t)len) return 0;
        if (tiff[thumb_off] != 0xFF || tiff[thumb_off + 1] != 0xD8 ||
            tiff[thumb_off + thumb_len - 2] != 0xFF ||
            tiff[thumb_off + thumb_len - 1] != 0xD9) return 0;
        layout->thumb_off = thumb_off;
        layout->thumb_len = thumb_len;
    }
    return 1;
}

static int mle_parse_outer_jpeg(const unsigned char *prefix, size_t prefix_len,
                                uint64_t file_size, struct mle_layout *layout) {
    if (prefix_len < 12 || file_size < 1000) return 0;
    if (prefix[0] != 0xFF || prefix[1] != 0xD8) return 0;
    if (prefix[2] != 0xFF || prefix[3] != 0xE1) return 0;
    unsigned app1_len = mle_be16(prefix + 4);
    if (app1_len < 8) return 0;
    uint64_t app1_end = 2u + 2u + app1_len;
    if (app1_end > prefix_len || app1_end > file_size) return 0;
    if (memcmp(prefix + 6, "Exif\0\0", 6)) return 0;
    size_t tiff_len = (size_t)app1_len - 8u;
    if (!mle_parse_stock_tiff(prefix + MLE_TIFF_OFFSET, tiff_len, layout)) return 0;

    size_t pos = (size_t)app1_end;
    /* MPF APP2 follows the main Exif APP1. */
    if (pos + 4 > prefix_len || prefix[pos] != 0xFF || prefix[pos + 1] != 0xE2) return 0;
    unsigned mpf_len = mle_be16(prefix + pos + 2);
    if (mpf_len < 8 || (uint64_t)pos + 2u + mpf_len > prefix_len) return 0;
    if (memcmp(prefix + pos + 4, "MPF\0", 4)) return 0;
    pos += 2u + mpf_len;
    /* Stock JFIF APP0 follows MPF. */
    if (pos + 4 > prefix_len || prefix[pos] != 0xFF || prefix[pos + 1] != 0xE0) return 0;
    unsigned jfif_len = mle_be16(prefix + pos + 2);
    if (jfif_len < 14 || jfif_len > 32 || (uint64_t)pos + 2u + jfif_len > prefix_len) return 0;
    if (memcmp(prefix + pos + 4, "JFIF\0", 5)) return 0;
    pos += 2u + jfif_len;

    unsigned sof_w = 0, sof_h = 0;
    int saw_sos = 0;
    for (unsigned markers = 0; markers < 64 && pos + 2 <= prefix_len; markers++) {
        if (prefix[pos] != 0xFF) return 0;
        while (pos < prefix_len && prefix[pos] == 0xFF) pos++;
        if (pos >= prefix_len) return 0;
        unsigned marker = prefix[pos++];
        if (marker == 0x00 || marker == 0xD9) return 0;
        if (marker == 0x01 || (marker >= 0xD0 && marker <= 0xD7)) continue;
        if (pos + 2 > prefix_len) return 0;
        unsigned seg_len = mle_be16(prefix + pos);
        if (seg_len < 2 || (uint64_t)pos + seg_len > prefix_len) return 0;
        if (marker >= 0xC0 && marker <= 0xCF && marker != 0xC4 &&
            marker != 0xC8 && marker != 0xCC) {
            if (seg_len < 7) return 0;
            sof_h = mle_be16(prefix + pos + 3);
            sof_w = mle_be16(prefix + pos + 5);
        }
        if (marker == 0xDA) { saw_sos = 1; break; }
        pos += seg_len;
    }
    if (!saw_sos || !sof_w || !sof_h) return 0;
    if (sof_w != layout->width || sof_h != layout->height) return 0;
    return 1;
}

static int mle_analyze_fd(int fd, struct mle_layout *layout, struct stat *st_out,
                          unsigned char **prefix_out, size_t *prefix_len_out) {
    struct stat st;
    if (fstat(fd, &st) || !S_ISREG(st.st_mode)) return 0;
    if (st.st_size < 1000 || (uint64_t)st.st_size > MLE_FILE_MAX) return 0;
    size_t prefix_len = (uint64_t)st.st_size < MLE_HEAD_LIMIT ?
                        (size_t)st.st_size : MLE_HEAD_LIMIT;
    unsigned char *prefix = (unsigned char *)malloc(prefix_len);
    if (!prefix) return 0;
    if (!mle_read_at(fd, prefix, prefix_len, 0) ||
        !mle_parse_outer_jpeg(prefix, prefix_len, (uint64_t)st.st_size, layout)) {
        free(prefix);
        return 0;
    }
    if (st_out) *st_out = st;
    if (prefix_out) *prefix_out = prefix; else free(prefix);
    if (prefix_len_out) *prefix_len_out = prefix_len;
    return 1;
}

static int mle_label_length(const char *label) {
    if (!label) return 0;
    size_t length = strlen(label);
    if (!length || length > MLE_LABEL_MAX) return 0;
    for (size_t i = 0; i < length; i++) {
        unsigned char c = (unsigned char)label[i];
        if (c < 0x20 || c > 0x7E) return 0;
    }
    return (int)length;
}

/* Pack the seven original IFD0 out-of-line values into [146,242).  The 6-byte
 * Software value goes first so the cursor reaches a 4-byte boundary with no
 * padding; every following value size is a multiple of 4, so the two
 * RATIONAL values stay 4-byte aligned and the LensModel string starts at 216
 * with 26 bytes available (24 ASCII + NUL + one zero pad). */
static const uint16_t mle_pack_order[7] = {
    0x0131, 0x010e, 0x010f, 0x0110, 0x011a, 0x011b, 0x0132
};

static int mle_build_patched_tiff(const unsigned char *tiff, size_t tiff_len,
                                  const struct mle_layout *layout,
                                  const char *label, unsigned focal,
                                  unsigned char *new_tiff, uint32_t *start_out,
                                  uint32_t *end_out, uint32_t *string_off_out) {
    if (tiff_len != layout->tiff_len || tiff_len < MLE_PATCH_MAX) return 0;
    memcpy(new_tiff, tiff, tiff_len);
    memset(new_tiff + 146, 0, 242 - 146);
    uint32_t cursor = 146;
    for (unsigned order = 0; order < 7; order++) {
        const struct mle_ifd0_out *out = NULL;
        for (unsigned i = 0; i < layout->out_count; i++)
            if (layout->out[i].tag == mle_pack_order[order]) out = &layout->out[i];
        if (!out || !out->bytes) return 0;
        if (out->tag == 0x011a || out->tag == 0x011b) {
            if (cursor & 3u) return 0;
        } else if (cursor & 1u) return 0;
        if ((uint64_t)cursor + out->bytes > 242) return 0;
        memcpy(new_tiff + cursor, tiff + out->orig_off, out->bytes);
        mle_put_be32(new_tiff + out->entry_off + 8, cursor);
        cursor += out->bytes;
    }
    if (cursor != 216) return 0;
    size_t label_len = strlen(label);
    if (label_len < 1 || label_len > MLE_LABEL_MAX) return 0;
    uint32_t string_off = cursor;
    if (string_off + label_len + 1 > 242) return 0;
    memcpy(new_tiff + string_off, label, label_len);
    new_tiff[string_off + label_len] = 0;
    cursor = string_off + (uint32_t)label_len + 1;
    if (cursor < 242) memset(new_tiff + cursor, 0, 242 - cursor);

    mle_put_be32(new_tiff + layout->exif_ptr_field_off, 242);

    unsigned char *dst = new_tiff + 242;
    mle_put_be16(dst, 31);
    dst += 2;
    int inserted = 0;
    for (unsigned i = 0; i < 30; i++) {
        const unsigned char *entry = tiff + 256 + i * 12;
        if (!inserted && mle_be16(entry) > 0xa434) {
            mle_put_be16(dst, 0xa434);
            mle_put_be16(dst + 2, 2);
            mle_put_be32(dst + 4, (uint32_t)(label_len + 1));
            mle_put_be32(dst + 8, string_off);
            dst += 12;
            inserted = 1;
        }
        memcpy(dst, entry, 12);
        dst += 12;
    }
    if (!inserted) return 0;
    mle_put_be32(dst, 0);
    dst += 4;
    if (dst != new_tiff + 620) return 0;

    mle_put_be32(new_tiff + 692, focal);
    mle_put_be32(new_tiff + 696, 1);

    uint32_t first = UINT32_MAX, last = 0;
    for (uint32_t i = 0; i < tiff_len; i++) {
        if (new_tiff[i] != tiff[i]) {
            if (i < first) first = i;
            last = i + 1;
        }
    }
    if (first == UINT32_MAX || first < MLE_PATCH_MIN || last > MLE_PATCH_MAX) return 0;
    *start_out = first;
    *end_out = last;
    if (string_off_out) *string_off_out = string_off;
    return 1;
}

static int mle_verify_patched_tiff(const unsigned char *new_tiff,
                                   const unsigned char *tiff, size_t tiff_len,
                                   const struct mle_layout *layout,
                                   const char *label, unsigned focal) {
    if (tiff_len != layout->tiff_len || tiff_len < MLE_PATCH_MAX) return 0;
    size_t label_len = strlen(label);
    if (new_tiff[0] != 'M' || new_tiff[1] != 'M' ||
        mle_be16(new_tiff + 2) != 42 || mle_be32(new_tiff + 4) != 8) return 0;
    /* Bytes before the first touched IFD0 pointer and from focal end onward
     * (including a404/a500 values, MakerNote, Interop, IFD1, thumbnail) must
     * be byte-identical to the original. */
    if (memcmp(new_tiff, tiff, MLE_PATCH_MIN)) return 0;
    if (tiff_len > MLE_PATCH_MAX &&
        memcmp(new_tiff + MLE_PATCH_MAX, tiff + MLE_PATCH_MAX,
               tiff_len - MLE_PATCH_MAX)) return 0;

    /* Verify every IFD0 entry kept its tag/type/count and the seven moved
     * values are present unchanged at their new non-overlapping offsets. */
    unsigned char used[96];
    memset(used, 0, sizeof used);
    for (unsigned i = 0; i < 11; i++) {
        const unsigned char *old_entry = tiff + 10 + i * 12;
        const unsigned char *new_entry = new_tiff + 10 + i * 12;
        if (memcmp(old_entry, new_entry, 8)) return 0;
        uint16_t tag = mle_be16(new_entry);
        if (tag == 0x0112 || tag == 0x0128 || tag == 0x0213 || tag == 0x8769) {
            if (tag == 0x8769) {
                if (mle_be32(new_entry + 8) != 242) return 0;
            } else if (memcmp(old_entry + 8, new_entry + 8, 4)) return 0;
        }
    }
    for (unsigned i = 0; i < layout->out_count; i++) {
        const struct mle_ifd0_out *out = &layout->out[i];
        uint32_t newoff = mle_be32(new_tiff + out->entry_off + 8);
        if ((newoff & 1u) || newoff < 146 ||
            (uint64_t)newoff + out->bytes > 242) return 0;
        if (memcmp(new_tiff + newoff, tiff + out->orig_off, out->bytes)) return 0;
        for (uint32_t k = 0; k < out->bytes; k++) {
            uint32_t at = newoff - 146 + k;
            if (used[at]) return 0;
            used[at] = 1;
        }
    }
    /* Remaining bytes in [146,242) are zero, apart from exactly one
     * NUL-terminated LensModel string. */
    int label_found = 0;
    for (unsigned off = 146; off + label_len + 1 <= 242; off++) {
        if (memcmp(new_tiff + off, label, label_len) ||
            new_tiff[off + label_len] != 0) continue;
        int overlap = 0;
        for (size_t k = 0; k < label_len + 1; k++) {
            unsigned at = (unsigned)(off - 146) + (unsigned)k;
            if (at >= 96 || used[at]) { overlap = 1; break; }
        }
        if (overlap) continue;
        for (size_t k = 0; k < label_len + 1; k++)
            used[(unsigned)(off - 146) + (unsigned)k] = 1;
        label_found = 1;
        break;
    }
    if (!label_found) return 0;
    for (unsigned i = 0; i < 96; i++)
        if (!used[i] && new_tiff[146 + i] != 0) return 0;

    /* ExifIFD at 242: 31 entries, sorted, original 30 preserved verbatim plus
     * the inserted LensModel tag A434. */
    if (mle_be16(new_tiff + 242) != 31) return 0;
    const unsigned char *exif_entries = new_tiff + 244;
    if (mle_be32(new_tiff + 244 + 31 * 12) != 0) return 0;
    uint16_t previous = 0;
    int inserted = 0;
    unsigned orig_index = 0;
    uint32_t lens_offset = 0, lens_count = 0;
    for (unsigned i = 0; i < 31; i++) {
        const unsigned char *entry = exif_entries + i * 12;
        uint16_t tag = mle_be16(entry);
        if (i && tag <= previous) return 0;
        previous = tag;
        if (tag == 0xa434) {
            if (inserted) return 0;
            inserted = 1;
            if (mle_be16(entry + 2) != 2) return 0;
            lens_count = mle_be32(entry + 4);
            lens_offset = mle_be32(entry + 8);
            if (lens_count != label_len + 1 || lens_offset < 146 ||
                lens_offset + lens_count > 242) return 0;
            if (memcmp(new_tiff + lens_offset, label, label_len) ||
                new_tiff[lens_offset + label_len] != 0) return 0;
            continue;
        }
        if (orig_index >= 30) return 0;
        const unsigned char *orig = tiff + 256 + orig_index * 12;
        if (mle_be16(orig) != tag || memcmp(entry, orig, 12)) return 0;
        orig_index++;
    }
    if (!inserted || orig_index != 30) return 0;

    /* FocalLength rational now equals focal/1; everything else in 620..716
     * (and the denominator) is unchanged. */
    if (mle_be32(new_tiff + 692) != focal || mle_be32(new_tiff + 696) != 1) return 0;
    if (memcmp(new_tiff + 620, tiff + 620, 692 - 620)) return 0;
    if (memcmp(new_tiff + 700, tiff + 700, 716 - 700)) return 0;
    if (memcmp(new_tiff + 696, tiff + 696, 4)) return 0;
    return 1;
}

static int mle_same_file_size(const struct stat *a, const struct stat *b) {
    return a->st_dev == b->st_dev && a->st_ino == b->st_ino &&
           a->st_size == b->st_size;
}

/* Restore only the byte range this operation was allowed to touch. This is
 * used after a partial/failed write, failed sync, or readback mismatch. It
 * refuses to write unless the pinned file still has the original device,
 * inode and size, and every byte outside the candidate range is unchanged;
 * it then syncs and reads back the complete original prefix. */
static int mle_restore_original(int fd, const unsigned char *prefix,
                                size_t prefix_len, size_t file_start,
                                size_t write_len, const struct stat *initial,
                                const char **why_out) {
    struct stat before;
    if (fstat(fd, &before) || !S_ISREG(before.st_mode) ||
        !mle_same_file_size(&before, initial)) {
        if (why_out) *why_out = "restore_identity_or_size_changed";
        return 0;
    }
    unsigned char *current = (unsigned char *)malloc(prefix_len);
    if (!current) {
        if (why_out) *why_out = "restore_alloc_failed";
        return 0;
    }
    if (!mle_read_at(fd, current, prefix_len, 0)) {
        free(current);
        if (why_out) *why_out = "restore_readback_unavailable";
        return 0;
    }
    int outside_same =
        !memcmp(current, prefix, file_start) &&
        !memcmp(current + file_start + write_len,
                prefix + file_start + write_len,
                prefix_len - file_start - write_len);
    if (!outside_same) {
        free(current);
        if (why_out) *why_out = "restore_other_bytes_changed";
        return 0;
    }
    size_t progress = 0;
    if (!mle_write_range(fd, prefix + file_start, write_len,
                         (off_t)file_start, &progress) ||
        progress != write_len) {
        free(current);
        if (why_out) *why_out = "restore_write_failed";
        return 0;
    }
    if (!mle_sync_fd(fd)) {
        free(current);
        if (why_out) *why_out = "restore_sync_failed";
        return 0;
    }
    struct stat after;
    if (fstat(fd, &after) || !S_ISREG(after.st_mode) ||
        !mle_same_file_size(&after, initial)) {
        free(current);
        if (why_out) *why_out = "restore_identity_changed";
        return 0;
    }
    if (!mle_read_at(fd, current, prefix_len, 0) ||
        memcmp(current, prefix, prefix_len)) {
        free(current);
        if (why_out) *why_out = "restore_readback_mismatch";
        return 0;
    }
    free(current);
    return 1;
}

/* Return values:
 *   1  applied, readback verified and fsync succeeded
 *  -1  rejected before write; file unchanged
 *  -2  write/sync/readback failed after modification; original range restored,
 *      synced and read back verified
 *  -3  recovery unconfirmed; do not claim success and do not blindly rewrite
 *  -4  write failed with zero bytes accepted; file unchanged
 */
static int mle_patch_fd(int fd, const char *label, unsigned focal,
                        const char **reason_out) {
    const char *why = NULL;
    int result = -1;
    if (reason_out) *reason_out = NULL;
    int label_len = mle_label_length(label);
    if (label_len <= 0 || focal < 1 || focal > 2000) {
        why = "invalid_lens_configuration";
        goto finish;
    }
    struct mle_layout layout;
    struct stat initial;
    unsigned char *prefix = NULL;
    size_t prefix_len = 0;
    if (!mle_analyze_fd(fd, &layout, &initial, &prefix, &prefix_len)) {
        why = "not_stock_manual_candidate";
        goto finish;
    }
    if (layout.tiff_len + MLE_TIFF_OFFSET > prefix_len) {
        free(prefix);
        why = "truncated_tiff";
        goto finish;
    }

    unsigned char *new_tiff = (unsigned char *)malloc(layout.tiff_len);
    if (!new_tiff) {
        free(prefix);
        why = "allocation_failed";
        goto finish;
    }
    uint32_t patch_start = 0, patch_end = 0;
    if (!mle_build_patched_tiff(prefix + MLE_TIFF_OFFSET, layout.tiff_len,
                                &layout, label, focal, new_tiff,
                                &patch_start, &patch_end, NULL) ||
        !mle_verify_patched_tiff(new_tiff, prefix + MLE_TIFF_OFFSET,
                                 layout.tiff_len, &layout, label, focal)) {
        free(new_tiff); free(prefix);
        why = "patch_construction_failed";
        goto finish;
    }
    unsigned char *expected = (unsigned char *)malloc(prefix_len);
    if (!expected) {
        free(new_tiff); free(prefix);
        why = "allocation_failed";
        goto finish;
    }
    memcpy(expected, prefix, prefix_len);
    memcpy(expected + MLE_TIFF_OFFSET, new_tiff, layout.tiff_len);
    /* In-memory expectation may differ only in the one contiguous TIFF span. */
    if (patch_start < MLE_PATCH_MIN || patch_end > MLE_PATCH_MAX ||
        patch_end <= patch_start) {
        free(expected); free(new_tiff); free(prefix);
        why = "unexpected_patch_span";
        goto finish;
    }

    struct stat before_write;
    if (fstat(fd, &before_write) || !mle_same_stat(&initial, &before_write)) {
        free(expected); free(new_tiff); free(prefix);
        why = "file_identity_changed";
        goto finish;
    }
    unsigned char *current = (unsigned char *)malloc(prefix_len);
    if (!current) {
        free(expected); free(new_tiff); free(prefix);
        why = "allocation_failed";
        goto finish;
    }
    if (!mle_read_at(fd, current, prefix_len, 0) ||
        memcmp(current, prefix, prefix_len) ||
        fstat(fd, &before_write) || !mle_same_stat(&initial, &before_write)) {
        free(current); free(expected); free(new_tiff); free(prefix);
        why = "file_content_changed_before_write";
        goto finish;
    }
    free(current);

    size_t file_start = MLE_TIFF_OFFSET + patch_start;
    size_t write_len = patch_end - patch_start;
    size_t progress = 0;
    int wrote = mle_write_range(fd, expected + file_start, write_len,
                                (off_t)file_start, &progress);
    if (!wrote && progress == 0) {
        result = -4;
        why = "write_failed_zero_progress";
        free(expected); free(new_tiff); free(prefix);
        goto finish;
    }

    int needs_restore = 0;
    int sync_ok = 0;
    if (wrote) {
        sync_ok = mle_sync_fd(fd);
        struct stat after;
        if (fstat(fd, &after) || !S_ISREG(after.st_mode) ||
            after.st_dev != initial.st_dev || after.st_ino != initial.st_ino ||
            after.st_size != initial.st_size) {
            result = -3;
            why = "post_write_identity_or_size_changed";
            free(expected); free(new_tiff); free(prefix);
            goto finish;
        }
        unsigned char *readback = (unsigned char *)malloc(prefix_len);
        if (!readback) {
            result = -3;
            why = "readback_allocation_failed";
            free(expected); free(new_tiff); free(prefix);
            goto finish;
        }
        int read_ok = mle_read_at(fd, readback, prefix_len, 0);
        int matches = read_ok && !memcmp(readback, expected, prefix_len);
        int outside_same = 0;
        if (read_ok) {
            outside_same =
                !memcmp(readback, prefix, file_start) &&
                !memcmp(readback + file_start + write_len,
                        prefix + file_start + write_len,
                        prefix_len - file_start - write_len);
        }
        free(readback);
        if (!read_ok) {
            result = -3;
            why = "readback_unavailable";
            free(expected); free(new_tiff); free(prefix);
            goto finish;
        }
        if (!matches) {
            if (!outside_same) {
                result = -3;
                why = "readback_mismatch_other_bytes_changed";
                free(expected); free(new_tiff); free(prefix);
                goto finish;
            }
            needs_restore = 1;
            why = "readback_mismatch";
        } else if (!sync_ok) {
            needs_restore = 1;
            why = "sync_failed";
        }
    } else {
        /* Partial write failure: mle_restore_original revalidates identity,
         * size and all bytes outside our range before writing anything. */
        needs_restore = 1;
        why = "write_failed_partial";
    }

    if (!needs_restore) {
        result = 1;
        free(expected); free(new_tiff); free(prefix);
        goto finish;
    }

    const char *restore_why = NULL;
    int restored = mle_restore_original(fd, prefix, prefix_len, file_start,
                                        write_len, &initial, &restore_why);
    if (restored) {
        result = -2;
        why = "failure_restored";
    } else {
        result = -3;
        why = restore_why ? restore_why : "recovery_unconfirmed";
    }
    free(expected); free(new_tiff); free(prefix);
finish:
    if (reason_out) *reason_out = why;
    return result;
}

int nx_manual_lens_exif_patch_file(const char *path, const char *label,
                                   unsigned focal) {
    if (!path || !*path) return -1;
    int fd = open(path, O_RDWR | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) return -1;
    struct stat st;
    if (fstat(fd, &st) || !S_ISREG(st.st_mode)) { close(fd); return -1; }
    int result = mle_patch_fd(fd, label, focal, NULL);
    close(fd);
    return result;
}

/* ------------------------------------------------------------------ */
/* Config root, lenses.txt and .state/lens-choice                     */
/* ------------------------------------------------------------------ */

struct mle_snapshot {
    int valid;
    char id[64];
    char label[128];
    unsigned focal;
    struct stat choice_st;
    struct stat lenses_st;
};

static int mle_resolve_data_root(char *out, size_t capacity) {
    const char *source = getenv("NX300M_MOD_SOURCE_ROOT");
    const char *identity = getenv("NX300M_MOD_SOURCE_ID");
    const char *root = NULL;
    if (!source && !identity) {
        root = nx_mod_root();
        if (!root || !*root) return 0;
    } else {
        if (!source || !identity || !*identity || !nx_mod_root_valid(source))
            return 0;
        char canonical[PATH_MAX], actual[64];
        if (!realpath(source, canonical) || strcmp(source, canonical)) return 0;
        struct stat st;
        if (stat(source, &st) || !S_ISDIR(st.st_mode)) return 0;
        int n = snprintf(actual, sizeof actual, "%llu:%llu",
                         (unsigned long long)st.st_dev,
                         (unsigned long long)st.st_ino);
        if (n <= 0 || (size_t)n >= sizeof actual || strcmp(actual, identity))
            return 0;
        root = source;
    }
    int n = snprintf(out, capacity, "%s", root);
    return n > 0 && (size_t)n < capacity;
}

static int mle_read_regular(const char *path, unsigned char *buffer,
                            size_t capacity, size_t *length_out,
                            struct stat *st_out) {
    int fd = open(path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) return 0;
    struct stat before, after;
    int ok = !fstat(fd, &before) && S_ISREG(before.st_mode) &&
             before.st_size > 0 && (uint64_t)before.st_size < (uint64_t)capacity;
    size_t want = ok ? (size_t)before.st_size : 0;
    unsigned char *out = buffer;
    size_t used = 0;
    while (ok && used < want) {
        ssize_t n = read(fd, out + used, want - used);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) { ok = 0; break; }
        used += (size_t)n;
    }
    if (ok) {
        unsigned char extra;
        ssize_t n = read(fd, &extra, 1);
        if (n != 0) ok = 0;
    }
    if (ok && (fstat(fd, &after) || !mle_same_stat(&before, &after))) ok = 0;
    if (ok) {
        buffer[used] = 0;
        if (length_out) *length_out = used;
        if (st_out) *st_out = after;
    }
    close(fd);
    return ok;
}

static int mle_parse_choice(const char *text, size_t len, char *id,
                            size_t id_capacity, unsigned *focal) {
    size_t begin = 0, end = len;
    while (begin < end && isspace((unsigned char)text[begin])) begin++;
    while (end > begin && isspace((unsigned char)text[end - 1])) end--;
    if (begin >= end) return 0;
    size_t start = begin;
    while (begin < end && !isspace((unsigned char)text[begin])) begin++;
    size_t id_len = begin - start;
    if (!id_len || id_len >= id_capacity) return 0;
    memcpy(id, text + start, id_len);
    id[id_len] = 0;
    while (begin < end && isspace((unsigned char)text[begin])) begin++;
    if (begin >= end) return 0;
    unsigned value = 0;
    unsigned digits = 0;
    while (begin < end && isdigit((unsigned char)text[begin])) {
        value = value * 10u + (unsigned)(text[begin] - '0');
        if (value > 2000u) return 0;
        digits++;
        begin++;
    }
    if (!digits) return 0;
    while (begin < end && isspace((unsigned char)text[begin])) begin++;
    if (begin != end) return 0;
    if (!strcmp(id, "none") || value < 1 || value > 2000) return 0;
    *focal = value;
    return 1;
}

static int mle_parse_lens_line(char *line, char *id, size_t id_capacity,
                               char *label, size_t label_capacity,
                               int *min_focal, int *max_focal) {
    char *p1 = strchr(line, '|');
    if (!p1) return 0;
    char *p2 = strchr(p1 + 1, '|');
    if (!p2) return 0;
    char *p3 = strchr(p2 + 1, '|');
    if (!p3 || strchr(p3 + 1, '|')) return 0;
    size_t id_len = (size_t)(p1 - line);
    size_t label_len = (size_t)(p2 - (p1 + 1));
    if (!id_len || id_len >= id_capacity || !label_len ||
        label_len >= label_capacity) return 0;
    memcpy(id, line, id_len);
    id[id_len] = 0;
    memcpy(label, p1 + 1, label_len);
    label[label_len] = 0;
    for (size_t i = 0; i < label_len; i++) {
        unsigned char c = (unsigned char)label[i];
        if (c < 0x20 || c == 0x7F) return 0;
    }
    const char *numbers[2] = {p2 + 1, p3 + 1};
    int values[2] = {0, 0};
    for (unsigned n = 0; n < 2; n++) {
        const char *p = numbers[n];
        while (*p == ' ' || *p == '\t') p++;
        if (*p < '0' || *p > '9') return 0;
        int v = 0;
        while (*p >= '0' && *p <= '9') {
            v = v * 10 + (*p - '0');
            if (v > 2000) return 0;
            p++;
        }
        if (n == 1 && *p && *p != '\r' && *p != '\n' && *p != ' ' && *p != '\t')
            return 0;
        if (n == 0 && *p != '|') return 0;
        values[n] = v;
    }
    if (values[0] < 1 || values[1] < values[0] || values[1] > 2000) return 0;
    *min_focal = values[0];
    *max_focal = values[1];
    return 1;
}

static int mle_read_snapshot_from_root(const char *root, struct mle_snapshot *out) {
    memset(out, 0, sizeof *out);
    char path[PATH_MAX];
    if (!root || !*root) return 0;
    if (snprintf(path, sizeof path, "%s/lenses.txt", root) >= (int)sizeof path)
        return 0;
    unsigned char *lenses = (unsigned char *)malloc(MLE_CONFIG_MAX_FILE);
    if (!lenses) return 0;
    size_t lenses_len = 0;
    struct stat lenses_st;
    int have_lenses = mle_read_regular(path, lenses, MLE_CONFIG_MAX_FILE,
                                       &lenses_len, &lenses_st);
    if (!have_lenses || memchr(lenses, 0, lenses_len)) {
        free(lenses);
        return 0;
    }
    if (snprintf(path, sizeof path, "%s/.state/lens-choice", root) >=
        (int)sizeof path) { free(lenses); return 0; }
    unsigned char choice[256];
    size_t choice_len = 0;
    struct stat choice_st;
    if (!mle_read_regular(path, choice, sizeof choice, &choice_len, &choice_st) ||
        memchr(choice, 0, choice_len)) {
        free(lenses);
        return 0;
    }
    char id[64];
    unsigned focal = 0;
    if (!mle_parse_choice((const char *)choice, choice_len, id, sizeof id,
                          &focal)) {
        free(lenses);
        return 0;
    }
    int found = 0;
    char line[256];
    size_t pos = 0;
    while (pos < lenses_len) {
        size_t start = pos;
        while (pos < lenses_len && lenses[pos] != '\n') pos++;
        size_t length = pos - start;
        if (pos < lenses_len) pos++;
        if (!length) continue;
        if (length >= sizeof line) {
            /* Overlong line: cannot be a matching valid entry. */
            if (!strncmp((const char *)lenses + start, id, strlen(id)) &&
                start + strlen(id) < lenses_len &&
                lenses[start + strlen(id)] == '|') { free(lenses); return 0; }
            continue;
        }
        memcpy(line, lenses + start, length);
        line[length] = 0;
        if (length && line[length - 1] == '\r') line[--length] = 0;
        char *trim = line;
        while (*trim == ' ' || *trim == '\t') trim++;
        if (!*trim || *trim == '#') continue;
        char line_id[64], line_label[128];
        int lo = 0, hi = 0;
        if (!mle_parse_lens_line(trim, line_id, sizeof line_id,
                                 line_label, sizeof line_label, &lo, &hi)) {
            if (!strncmp(trim, id, strlen(id)) &&
                trim[strlen(id)] == '|') { free(lenses); return 0; }
            continue;
        }
        if (strcmp(line_id, id)) continue;
        if (found) { free(lenses); return 0; }
        if ((int)focal < lo || (int)focal > hi) { free(lenses); return 0; }
        memcpy(out->label, line_label, strlen(line_label) + 1);
        found = 1;
    }
    free(lenses);
    if (!found) return 0;
    out->valid = 1;
    memcpy(out->id, id, strlen(id) + 1);
    out->focal = focal;
    out->lenses_st = lenses_st;
    out->choice_st = choice_st;
    return 1;
}

int nx_manual_lens_exif_read_config(const char *data_root, char *id,
                                    size_t id_size, char *label,
                                    size_t label_size, unsigned *focal) {
    if (!data_root || !*data_root) return 0;
    struct mle_snapshot snap;
    if (!mle_read_snapshot_from_root(data_root, &snap) || !snap.valid) return 0;
    if (id && id_size) {
        if (strlen(snap.id) >= id_size) return 0;
        memcpy(id, snap.id, strlen(snap.id) + 1);
    }
    if (label && label_size) {
        if (strlen(snap.label) >= label_size) return 0;
        memcpy(label, snap.label, strlen(snap.label) + 1);
    }
    if (focal) *focal = snap.focal;
    return 1;
}

static int mle_snapshot_equal(const struct mle_snapshot *a,
                              const struct mle_snapshot *b) {
    if (a->valid != b->valid) return 0;
    if (!a->valid) return 1;
    return !strcmp(a->id, b->id) && !strcmp(a->label, b->label) &&
           a->focal == b->focal &&
           mle_same_stat(&a->choice_st, &b->choice_st) &&
           mle_same_stat(&a->lenses_st, &b->lenses_st);
}

static int mle_snapshot_applicable(const struct mle_snapshot *snap) {
    return snap->valid && mle_label_length(snap->label) > 0;
}

/* ------------------------------------------------------------------ */
/* Probe JSON acceptance                                              */
/* ------------------------------------------------------------------ */

static int mle_json_find_member(const char *json, size_t len, const char *key,
                                size_t *value_pos) {
    size_t key_len = strlen(key);
    size_t found = 0, pos = 0;
    int in_string = 0;
    for (size_t i = 0; i < len; i++) {
        char c = json[i];
        if (in_string) {
            if (c == '\\') { if (i + 1 < len) i++; continue; }
            if (c == '"') in_string = 0;
            continue;
        }
        if (c == '"') {
            size_t start = i + 1;
            size_t j = start;
            int escaped = 0;
            while (j < len) {
                if (json[j] == '\\') { j += 2; escaped = 1; continue; }
                if (json[j] == '"') break;
                j++;
            }
            if (j >= len) return 0;
            if (!escaped && j - start == key_len &&
                !memcmp(json + start, key, key_len)) {
                size_t k = j + 1;
                while (k < len && isspace((unsigned char)json[k])) k++;
                if (k < len && json[k] == ':') {
                    if (found) return 0;
                    found = 1;
                    pos = k + 1;
                }
            }
            i = j;
            continue;
        }
        if (c == '"') in_string = 1;
    }
    if (!found) return 0;
    while (pos < len && isspace((unsigned char)json[pos])) pos++;
    *value_pos = pos;
    return 1;
}

static int mle_json_object(const char *json, size_t len, const char *key,
                           const char **inner, size_t *inner_len) {
    size_t pos = 0;
    if (!mle_json_find_member(json, len, key, &pos)) return 0;
    if (pos >= len || json[pos] != '{') return 0;
    int depth = 0, in_string = 0;
    for (size_t i = pos; i < len; i++) {
        char c = json[i];
        if (in_string) {
            if (c == '\\') { if (i + 1 < len) i++; continue; }
            if (c == '"') in_string = 0;
            continue;
        }
        if (c == '"') { in_string = 1; continue; }
        if (c == '{') depth++;
        else if (c == '}') {
            depth--;
            if (depth == 0) {
                *inner = json + pos + 1;
                *inner_len = i - pos - 1;
                return 1;
            }
            if (depth < 0) return 0;
        }
    }
    return 0;
}

static int mle_json_scalar_slice(const char *json, size_t len, const char *key,
                                 const char **value, size_t *value_len) {
    size_t pos = 0;
    if (!mle_json_find_member(json, len, key, &pos) || pos >= len) return 0;
    if (json[pos] == '"') {
        size_t start = pos + 1, j = start;
        while (j < len) {
            if (json[j] == '\\') return 0;
            if (json[j] == '"') break;
            j++;
        }
        if (j >= len) return 0;
        size_t after = j + 1;
        while (after < len && isspace((unsigned char)json[after])) after++;
        if (after < len && json[after] != ',' && json[after] != '}') return 0;
        *value = json + start;
        *value_len = j - start;
        return 1;
    }
    size_t end = pos;
    while (end < len && json[end] != ',' && json[end] != '}' &&
           !isspace((unsigned char)json[end])) end++;
    if (end == pos) return 0;
    size_t after = end;
    while (after < len && isspace((unsigned char)json[after])) after++;
    if (after < len && json[after] != ',' && json[after] != '}') return 0;
    *value = json + pos;
    *value_len = end - pos;
    return 1;
}

static int mle_json_bool(const char *json, size_t len, const char *key,
                         int *out) {
    const char *v = NULL;
    size_t vlen = 0;
    if (!mle_json_scalar_slice(json, len, key, &v, &vlen)) return 0;
    if (vlen == 4 && !memcmp(v, "true", 4)) { *out = 1; return 1; }
    if (vlen == 5 && !memcmp(v, "false", 5)) { *out = 0; return 1; }
    return 0;
}

static int mle_json_int(const char *json, size_t len, const char *key,
                        int *out) {
    const char *v = NULL;
    size_t vlen = 0;
    if (!mle_json_scalar_slice(json, len, key, &v, &vlen) || !vlen || vlen > 12)
        return 0;
    size_t i = 0;
    int negative = 0;
    if (v[0] == '-') { negative = 1; i = 1; }
    if (i >= vlen) return 0;
    long value = 0;
    for (; i < vlen; i++) {
        if (v[i] < '0' || v[i] > '9') return 0;
        value = value * 10 + (v[i] - '0');
        if (value > 2147483647L) return 0;
    }
    *out = (int)(negative ? -value : value);
    return 1;
}

static int mle_json_string_equals(const char *json, size_t len, const char *key,
                                  const char *expected) {
    const char *v = NULL;
    size_t vlen = 0;
    if (!mle_json_scalar_slice(json, len, key, &v, &vlen)) return 0;
    size_t expected_len = strlen(expected);
    return vlen == expected_len && !memcmp(v, expected, vlen);
}

int nx_manual_lens_exif_probe_accepts(const char *json, size_t length,
                                      int exit_code) {
    if (!json || length < 64 || length > MLE_PROBE_OUTPUT_MAX) return 0;
    if (memchr(json, 0, length)) return 0;
    char *copy = (char *)malloc(length + 1);
    if (!copy) return 0;
    memcpy(copy, json, length);
    copy[length] = 0;
    size_t begin = 0, end = length;
    while (begin < end && isspace((unsigned char)copy[begin])) begin++;
    while (end > begin && isspace((unsigned char)copy[end - 1])) end--;
    int accepted = 0;
    if (end - begin < 2 || copy[begin] != '{' || copy[end - 1] != '}') goto done;
    const char *top = copy + begin;
    size_t top_len = end - begin;

    int ok = 0, status_code = 0;
    if (!mle_json_bool(top, top_len, "ok", &ok) ||
        !mle_json_int(top, top_len, "exit_code", &status_code) ||
        status_code != exit_code) goto done;
    if (exit_code == 0) {
        if (!ok) goto done;
    } else if (exit_code == 4) {
        if (ok) goto done;
        if (!mle_json_string_equals(top, top_len, "stage", "cs") ||
            !mle_json_string_equals(top, top_len, "reason",
                                    "device_cs_buffer_not_observed"))
            goto done;
    } else goto done;

    int matching = 0, identity = 0, singletons = 0;
    if (!mle_json_int(top, top_len, "matching_processes", &matching) ||
        matching != 1 ||
        !mle_json_bool(top, top_len, "identity_rechecked", &identity) ||
        !identity ||
        !mle_json_bool(top, top_len, "singleton_pointers_rechecked", &singletons) ||
        !singletons) goto done;

    const char *verification = NULL, *lens = NULL, *iq = NULL;
    size_t verification_len = 0, lens_len = 0, iq_len = 0;
    if (!mle_json_object(top, top_len, "verification", &verification,
                         &verification_len) ||
        !mle_json_object(top, top_len, "lens_operation", &lens, &lens_len) ||
        !mle_json_object(top, top_len, "iq", &iq, &iq_len)) goto done;

    int readiness = 0, state_read = 0, state_signed = 0, electronic = 1;
    int iq_read = 0, iq_ready = -1;
    if (!mle_json_bool(verification, verification_len,
                       "readiness_table_verified", &readiness) || !readiness ||
        !mle_json_bool(lens, lens_len, "state_read", &state_read) || !state_read ||
        !mle_json_int(lens, lens_len, "state_signed", &state_signed) ||
        state_signed != -1 ||
        !mle_json_bool(lens, lens_len, "electronic_ready", &electronic) ||
        electronic ||
        !mle_json_bool(iq, iq_len, "read", &iq_read) || !iq_read ||
        !mle_json_int(iq, iq_len, "ready", &iq_ready) || iq_ready != 0 ||
        !mle_json_string_equals(iq, iq_len, "shading", "0x00000000"))
        goto done;
    accepted = 1;
done:
    free(copy);
    return accepted;
}

/* ------------------------------------------------------------------ */
/* Runtime watcher, probe task and file selection                     */
/* ------------------------------------------------------------------ */

struct mle_pending {
    int used;
    int closed;
    struct stat identity;
    char folder[256];
    char name[256];
    struct mle_snapshot snap;
    int mount_id;
    unsigned long long sequence;
};

struct mle_probe_task {
    int active;
    int pid;
    int pipe_fd;
    int overflow;
    long long deadline;
    unsigned char output[MLE_PROBE_OUTPUT_MAX];
    size_t output_len;
    char folder[256];
    char name[256];
    struct mle_snapshot snap;
    struct stat identity;
    int mount_id;
};

static struct mle_snapshot mle_current;
static int mle_cfg_fd = -1;
static int mle_cfg_root_wd = -1;
static int mle_cfg_state_wd = -1;
static char mle_cfg_root[PATH_MAX];
static char mle_cfg_state[PATH_MAX];
static int mle_cfg_ready;

static int mle_media_fd = -1;
static char mle_media_base[PATH_MAX];
static int mle_media_mount;
static struct {
    int wd;
    char name[256];
} mle_media_dirs[MLE_MEDIA_MAX_DIRS];
static int mle_media_dir_count;

static struct mle_pending mle_pending[MLE_PENDING_SLOTS];
static unsigned long long mle_pending_sequence;
static struct mle_probe_task mle_probe = {.pipe_fd = -1};
static int mle_reap_pid;
static int mle_writer_pid;

static void mle_clear_pending(void) {
    memset(mle_pending, 0, sizeof mle_pending);
    mle_pending_sequence = 0;
}

static void mle_clear_media_only(void) {
    if (mle_media_fd >= 0) close(mle_media_fd);
    mle_media_fd = -1;
    mle_media_dir_count = 0;
    mle_media_base[0] = 0;
    mle_media_mount = 0;
}

static void mle_reap_poll(void) {
    if (mle_reap_pid <= 0) return;
    int status = 0;
    pid_t result = waitpid(mle_reap_pid, &status, WNOHANG);
    if (result == mle_reap_pid || (result < 0 && errno == ECHILD))
        mle_reap_pid = 0;
}

/* The writer daemon child holds the shared media-io lock and directory edit
 * lock until its write/fsync/readback/rollback completes. It is never killed
 * by pause, timeout cancellation or shutdown; only nonblocking reaping is
 * done here so a slow card cannot stall the remote event loop. */
static void mle_writer_reap(void) {
    if (mle_writer_pid <= 0) return;
    int status = 0;
    pid_t result = waitpid(mle_writer_pid, &status, WNOHANG);
    if (result == mle_writer_pid || (result < 0 && errno == ECHILD))
        mle_writer_pid = 0;
}

static void mle_cancel_probe(void) {
    if (!mle_probe.active) return;
    if (mle_probe.pipe_fd >= 0) {
        close(mle_probe.pipe_fd);
        mle_probe.pipe_fd = -1;
    }
    if (mle_probe.pid > 0) {
        kill(mle_probe.pid, SIGKILL);
        if (mle_reap_pid <= 0) mle_reap_pid = mle_probe.pid;
    }
    mle_probe.active = 0;
    mle_probe.pid = 0;
    mle_probe.pipe_fd = -1;
    mle_probe.overflow = 0;
    mle_probe.output_len = 0;
    mle_probe.folder[0] = 0;
    mle_probe.name[0] = 0;
    memset(&mle_probe.snap, 0, sizeof mle_probe.snap);
    memset(&mle_probe.identity, 0, sizeof mle_probe.identity);
    mle_probe.mount_id = 0;
}

static void mle_drop_media_state(void) {
    mle_cancel_probe();
    mle_clear_pending();
    mle_clear_media_only();
}

static void mle_cfg_add_watches(void) {
    if (!mle_cfg_ready || mle_cfg_fd < 0) return;
    uint32_t mask = IN_CREATE | IN_MOVED_TO | IN_CLOSE_WRITE | IN_DELETE |
                    IN_MOVED_FROM | IN_MOVE_SELF | IN_DELETE_SELF | IN_ATTRIB;
    struct stat st;
    if (mle_cfg_root_wd < 0 && lstat(mle_cfg_root, &st) == 0 &&
        S_ISDIR(st.st_mode))
        mle_cfg_root_wd = inotify_add_watch(mle_cfg_fd, mle_cfg_root, mask);
    if (mle_cfg_state_wd < 0 && lstat(mle_cfg_state, &st) == 0 &&
        S_ISDIR(st.st_mode))
        mle_cfg_state_wd = inotify_add_watch(mle_cfg_fd, mle_cfg_state, mask);
}

static void mle_apply_snapshot(const struct mle_snapshot *snap) {
    int changed = !mle_snapshot_equal(&mle_current, snap);
    if (!changed) return;
    mle_cancel_probe();
    mle_clear_pending();
    mle_current = *snap;
    if (!mle_snapshot_applicable(&mle_current)) mle_clear_media_only();
}

static void mle_reload_snapshot(void) {
    struct mle_snapshot fresh;
    int valid = mle_read_snapshot_from_root(mle_cfg_root, &fresh);
    if (!valid) memset(&fresh, 0, sizeof fresh);
    mle_apply_snapshot(&fresh);
}

static void mle_cfg_drain(void) {
    if (!mle_cfg_ready || mle_cfg_fd < 0) return;
    mle_cfg_add_watches();
    char buffer[4096];
    int dirty = 0;
    for (;;) {
        ssize_t got = read(mle_cfg_fd, buffer, sizeof buffer);
        if (got < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (got == 0) break;
        size_t off = 0;
        while (off + sizeof(struct inotify_event) <= (size_t)got) {
            const struct inotify_event *event =
                (const struct inotify_event *)(buffer + off);
            off += sizeof(struct inotify_event) + event->len;
            if (event->mask & IN_Q_OVERFLOW) { dirty = 1; continue; }
            if (event->wd == mle_cfg_root_wd) {
                if (event->mask & IN_IGNORED) {
                    mle_cfg_root_wd = -1;
                    dirty = 1;
                } else if (!event->len ||
                           !strcmp(event->name, "lenses.txt") ||
                           !strcmp(event->name, ".state")) {
                    dirty = 1;
                    if (event->len && !strcmp(event->name, ".state"))
                        mle_cfg_state_wd = -1;
                }
            } else if (event->wd == mle_cfg_state_wd) {
                if (event->mask & IN_IGNORED) {
                    mle_cfg_state_wd = -1;
                    dirty = 1;
                } else if (!event->len ||
                           !strcmp(event->name, "lens-choice")) {
                    dirty = 1;
                }
            }
        }
    }
    if (dirty) {
        mle_cfg_add_watches();
        mle_reload_snapshot();
    }
}

static int mle_stock_jpeg_name(const char *name) {
    if (!name || strlen(name) != 12) return 0;
    if (name[8] != '.') return 0;
    if (name[4] < '0' || name[4] > '9' || name[5] < '0' || name[5] > '9' ||
        name[6] < '0' || name[6] > '9' || name[7] < '0' || name[7] > '9')
        return 0;
    for (unsigned i = 0; i < 4; i++) {
        unsigned char c = (unsigned char)name[i];
        if (!((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_'))
            return 0;
    }
    if (!strncasecmp(name, "NXD_", 4)) return 0;
    return (name[9] == 'J' || name[9] == 'j') &&
           (name[10] == 'P' || name[10] == 'p') &&
           (name[11] == 'G' || name[11] == 'g');
}

static int mle_folder_valid(const char *folder) {
    if (!folder || !*folder) return 1;
    if (folder[0] == '.' || strchr(folder, '/') || strchr(folder, '\\'))
        return 0;
    return strlen(folder) < 256;
}

static int mle_media_find(int wd) {
    for (int i = 0; i < mle_media_dir_count; i++)
        if (mle_media_dirs[i].wd == wd) return i;
    return -1;
}

static int mle_media_add_dir(const char *base, const char *name) {
    if (mle_media_fd < 0 || (unsigned)mle_media_dir_count >= MLE_MEDIA_MAX_DIRS)
        return 0;
    if (!mle_folder_valid(name)) return 0;
    for (int i = 0; i < mle_media_dir_count; i++)
        if (!strcmp(mle_media_dirs[i].name, name)) return 1;
    char full[PATH_MAX];
    int n = name[0] ? snprintf(full, sizeof full, "%s/%s", base, name) :
                      snprintf(full, sizeof full, "%s", base);
    if (n <= 0 || (size_t)n >= sizeof full) return 0;
    uint32_t mask = IN_CREATE | IN_MOVED_TO | IN_CLOSE_WRITE | IN_DELETE |
                    IN_MOVED_FROM | IN_MOVE_SELF | IN_DELETE_SELF | IN_ONLYDIR;
    int wd = inotify_add_watch(mle_media_fd, full, mask);
    if (wd < 0) return 0;
    mle_media_dirs[mle_media_dir_count].wd = wd;
    snprintf(mle_media_dirs[mle_media_dir_count].name,
             sizeof mle_media_dirs[0].name, "%s", name);
    mle_media_dir_count++;
    return 1;
}

static int mle_arm_media_watch(const char *media_root, int mount_id) {
    char base[PATH_MAX];
    if (!media_root || !*media_root || !realpath(media_root, base)) return 0;
    int fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (fd < 0) return 0;
    mle_media_fd = fd;
    mle_media_mount = mount_id;
    snprintf(mle_media_base, sizeof mle_media_base, "%s", base);
    if (!mle_media_add_dir(base, "")) {
        mle_clear_media_only();
        return 0;
    }
    struct dirent **entries = NULL;
    int count = scandir(base, &entries, NULL, alphasort);
    if (count > 0) {
        for (int i = 0; i < count; i++) {
            if (entries[i]->d_name[0] != '.' &&
                !strchr(entries[i]->d_name, '\\')) {
                char full[PATH_MAX];
                struct stat st;
                if (snprintf(full, sizeof full, "%s/%s", base,
                             entries[i]->d_name) < (int)sizeof full &&
                    !lstat(full, &st) && S_ISDIR(st.st_mode))
                    (void)mle_media_add_dir(base, entries[i]->d_name);
            }
            free(entries[i]);
        }
        free(entries);
    }
    return 1;
}

static struct mle_pending *mle_pending_find(const char *folder,
                                            const char *name) {
    for (unsigned i = 0; i < MLE_PENDING_SLOTS; i++)
        if (mle_pending[i].used &&
            !strcmp(mle_pending[i].folder, folder) &&
            !strcmp(mle_pending[i].name, name))
            return &mle_pending[i];
    return NULL;
}

static void mle_pending_remove(const char *folder, const char *name) {
    struct mle_pending *entry = mle_pending_find(folder, name);
    if (entry) memset(entry, 0, sizeof *entry);
}

static void mle_pending_add(const char *folder, const char *name,
                            const struct mle_snapshot *snap, int mount_id) {
    struct mle_pending *slot = NULL;
    struct mle_pending *existing = mle_pending_find(folder, name);
    if (existing) slot = existing;
    else {
        for (unsigned i = 0; i < MLE_PENDING_SLOTS; i++)
            if (!mle_pending[i].used) { slot = &mle_pending[i]; break; }
    }
    if (!slot) return;
    memset(slot, 0, sizeof *slot);
    slot->used = 1;
    snprintf(slot->folder, sizeof slot->folder, "%s", folder);
    snprintf(slot->name, sizeof slot->name, "%s", name);
    slot->snap = *snap;
    slot->mount_id = mount_id;
    slot->sequence = ++mle_pending_sequence;
}

static int mle_probe_path(char *out, size_t capacity) {
    const char *runtime = nx_mod_root();
    if (!runtime || !*runtime) return 0;
    int n = snprintf(out, capacity, "%s/bin/manual-lens-probe.arm", runtime);
    if (n <= 0 || (size_t)n >= capacity) return 0;
    struct stat st;
    if (lstat(out, &st) || !S_ISREG(st.st_mode) || !(st.st_mode & 0111))
        return 0;
    return 1;
}

static int mle_start_probe(const char *folder, const char *name,
                           const struct mle_snapshot *snap,
                           const struct stat *identity, int mount_id) {
    if (mle_probe.active || mle_reap_pid > 0 || mle_writer_pid > 0) return 0;
    char probe_path[PATH_MAX];
    if (!mle_probe_path(probe_path, sizeof probe_path)) return 0;
    int pipefd[2];
    if (pipe(pipefd)) return 0;
    pid_t pid = fork();
    if (pid < 0) {
        close(pipefd[0]);
        close(pipefd[1]);
        return 0;
    }
    if (pid == 0) {
        close(pipefd[0]);
        int devnull = open("/dev/null", O_WRONLY);
        if (devnull >= 0) {
            (void)dup2(devnull, 2);
            if (devnull != 2) close(devnull);
        }
        if (pipefd[1] != 1) {
            if (dup2(pipefd[1], 1) < 0) _exit(127);
            close(pipefd[1]);
        }
        for (int fd = 3; fd < 256; fd++) close(fd);
        char *argv[2] = {probe_path, NULL};
        execv(probe_path, argv);
        _exit(127);
    }
    close(pipefd[1]);
    int flags = fcntl(pipefd[0], F_GETFL, 0);
    if (flags >= 0) (void)fcntl(pipefd[0], F_SETFL, flags | O_NONBLOCK);
    int fdflags = fcntl(pipefd[0], F_GETFD, 0);
    if (fdflags >= 0) (void)fcntl(pipefd[0], F_SETFD, fdflags | FD_CLOEXEC);
    memset(&mle_probe, 0, sizeof mle_probe);
    mle_probe.active = 1;
    mle_probe.pid = (int)pid;
    mle_probe.pipe_fd = pipefd[0];
    mle_probe.deadline = mle_now_ms() + MLE_PROBE_TIMEOUT_MS;
    snprintf(mle_probe.folder, sizeof mle_probe.folder, "%s", folder);
    snprintf(mle_probe.name, sizeof mle_probe.name, "%s", name);
    mle_probe.snap = *snap;
    mle_probe.identity = *identity;
    mle_probe.mount_id = mount_id;
    return 1;
}

static int mle_lock_root(int root_fd) {
    int fd = openat(root_fd, ".nx300m-edit.lock",
                    O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0) return -1;
    struct stat st;
    if (fstat(fd, &st) || !S_ISREG(st.st_mode) || flock(fd, LOCK_EX | LOCK_NB)) {
        close(fd);
        return -1;
    }
    return fd;
}

static int mle_open_pinned(const char *media_root, const char *folder,
                           const char *name, int writable,
                           int *root_fd_out, int *folder_fd_out,
                           int *file_fd_out) {
    *root_fd_out = -1;
    *folder_fd_out = -1;
    *file_fd_out = -1;
    if (!mle_folder_valid(folder)) return 0;
    int root_fd = open(media_root, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (root_fd < 0) return 0;
    int folder_fd = openat(root_fd, folder[0] ? folder : ".",
                           O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (folder_fd < 0) { close(root_fd); return 0; }
    int file_fd = openat(folder_fd, name,
                         (writable ? O_RDWR : O_RDONLY) |
                         O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (file_fd < 0) {
        close(folder_fd);
        close(root_fd);
        return 0;
    }
    *root_fd_out = root_fd;
    *folder_fd_out = folder_fd;
    *file_fd_out = file_fd;
    return 1;
}

/* Open an independent file description for the shared media-io lock. Never
 * reuse the parent's already-open media_io.lock_fd: flock ownership belongs
 * to the open file description. Pause holds LOCK_EX on its own description,
 * so a nonblocking LOCK_SH here fails while paused and we skip the patch. */
static int mle_media_io_shared_lock(void) {
    const char *state = getenv("NX_STATE_DIR");
    if (!state || !*state) return -1;
    char path[PATH_MAX];
    int n = snprintf(path, sizeof path, "%s/media-io.lock", state);
    if (n <= 0 || (size_t)n >= sizeof path) return -1;
    int fd = open(path, O_RDWR | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) return -1;
    struct stat st;
    if (fstat(fd, &st) || !S_ISREG(st.st_mode) ||
        flock(fd, LOCK_SH | LOCK_NB)) {
        close(fd);
        return -1;
    }
    return fd;
}

static int mle_writer_child(const char *media_root,
                            const struct mle_probe_task *task,
                            int (*mount_fn)(void)) {
    /* Drop every inherited remote descriptor (including the parent's
     * media_io lock fd); this writer must own fresh locks and use only
     * stderr for failure reports. */
    for (int fd = 3; fd < 1024; fd++) close(fd);

    int io_lock_fd = mle_media_io_shared_lock();
    if (io_lock_fd < 0) return 0; /* paused or lock unavailable: skip */
    int root_fd = -1, folder_fd = -1, file_fd = -1, lock_fd = -1;
    int result_code = 0;
    const char *why = NULL;

    if (!mount_fn || mount_fn() <= 0 || mount_fn() != task->mount_id) {
        why = "mount_changed";
        goto done;
    }
    struct mle_snapshot fresh;
    if (!mle_read_snapshot_from_root(mle_cfg_root, &fresh) ||
        !mle_snapshot_applicable(&fresh) ||
        !mle_snapshot_equal(&fresh, &task->snap)) {
        why = "configuration_changed";
        goto done;
    }
    if (!mle_open_pinned(media_root, task->folder, task->name, 1,
                         &root_fd, &folder_fd, &file_fd)) {
        why = "candidate_unavailable";
        goto done;
    }
    if (!mount_fn || mount_fn() <= 0 || mount_fn() != task->mount_id) {
        why = "mount_changed";
        goto done;
    }
    lock_fd = mle_lock_root(root_fd);
    if (lock_fd < 0) {
        why = "directory_lock_busy";
        goto done;
    }
    if (!mount_fn || mount_fn() <= 0 || mount_fn() != task->mount_id) {
        why = "mount_changed";
        goto done;
    }
    if (!mle_read_snapshot_from_root(mle_cfg_root, &fresh) ||
        !mle_snapshot_applicable(&fresh) ||
        !mle_snapshot_equal(&fresh, &task->snap)) {
        why = "configuration_changed";
        goto done;
    }
    struct stat st;
    if (fstat(file_fd, &st) || !S_ISREG(st.st_mode) ||
        !mle_same_stat(&st, &task->identity)) {
        why = "file_identity_changed";
        goto done;
    }
    int patch_result = mle_patch_fd(file_fd, task->snap.label,
                                    task->snap.focal, &why);
    if (patch_result == 1) {
        result_code = 0;
    } else if (patch_result <= -2 || patch_result == -4) {
        const char *code = patch_result == -2 ? "restored" :
                           patch_result == -3 ? "recovery_unconfirmed" :
                                                "failure_unchanged";
        fprintf(stderr,
                "NX_LENS_EXIF failure code=%s rc=%d reason=%s file=%s/%s\n",
                code, patch_result, why ? why : "unknown",
                task->folder, task->name);
        result_code = 1;
    } else {
        /* Pre-write rejection/identity/config skip: file was not modified. */
        result_code = 0;
    }

done:
    /* Keep all locks through the entire patch/rollback and readback. */
    if (lock_fd >= 0) close(lock_fd);
    if (file_fd >= 0) close(file_fd);
    if (folder_fd >= 0) close(folder_fd);
    if (root_fd >= 0) close(root_fd);
    if (io_lock_fd >= 0) close(io_lock_fd);
    return result_code;
}

static int mle_start_writer(const char *media_root,
                            const struct mle_probe_task *task,
                            int (*mount_fn)(void)) {
    if (mle_writer_pid > 0) return 0;
    pid_t pid = fork();
    if (pid < 0) return 0;
    if (pid == 0) {
        int rc = mle_writer_child(media_root, task, mount_fn);
        fflush(stderr);
        _exit(rc);
    }
    mle_writer_pid = (int)pid;
    return 1;
}

static void mle_create_event(const char *folder, const char *name,
                             int mount_id, int (*mount_fn)(void)) {
    if (!mle_stock_jpeg_name(name)) return;
    struct mle_snapshot fresh;
    if (!mle_read_snapshot_from_root(mle_cfg_root, &fresh)) {
        struct mle_snapshot invalid;
        memset(&invalid, 0, sizeof invalid);
        mle_apply_snapshot(&invalid);
        return;
    }
    mle_apply_snapshot(&fresh);
    if (!mle_snapshot_applicable(&mle_current)) return;
    if (!mount_fn || mount_fn() != mount_id) return;
    mle_pending_add(folder, name, &mle_current, mount_id);
}

static void mle_probe_poll(const char *media_root, int media_paused,
                           int (*mount_fn)(void));

static void mle_close_event(const char *folder, const char *name,
                            const char *media_root, int media_paused,
                            int mount_id, int (*mount_fn)(void)) {
    if (media_paused || !mount_fn || mount_fn() != mount_id) return;
    if (!mle_stock_jpeg_name(name)) return;
    struct mle_pending *entry = mle_pending_find(folder, name);
    if (!entry) return;
    if (entry->closed) { memset(entry, 0, sizeof *entry); return; }
    struct mle_pending pending = *entry;
    memset(entry, 0, sizeof *entry);
    if (!pending.snap.valid || !mle_snapshot_applicable(&pending.snap)) return;
    struct mle_snapshot fresh;
    if (!mle_read_snapshot_from_root(mle_cfg_root, &fresh) ||
        !mle_snapshot_equal(&fresh, &pending.snap)) return;
    int root_fd = -1, folder_fd = -1, file_fd = -1;
    if (!mle_open_pinned(media_root, folder, name, 0,
                         &root_fd, &folder_fd, &file_fd)) return;
    if (!mount_fn || mount_fn() != mount_id) {
        close(file_fd); close(folder_fd); close(root_fd); return;
    }
    struct stat st;
    int ok = !fstat(file_fd, &st) && S_ISREG(st.st_mode);
    close(file_fd);
    close(folder_fd);
    close(root_fd);
    if (!ok) return;
    /* The writer checks the full JPEG layout after rechecking this identity. */
    pending.identity = st;
    pending.closed = 1;
    *entry = pending;
}

static void mle_dispatch_closed(int mount_id) {
    if (mle_probe.active || mle_reap_pid > 0 || mle_writer_pid > 0) return;
    struct mle_pending *next = NULL;
    for (unsigned i = 0; i < MLE_PENDING_SLOTS; ++i) {
        struct mle_pending *p = &mle_pending[i];
        if (p->closed && (!next || p->sequence < next->sequence)) next = p;
    }
    if (!next) return;
    if (next->mount_id == mount_id && mle_snapshot_equal(&next->snap, &mle_current))
        mle_start_probe(next->folder, next->name, &next->snap, &next->identity, mount_id);
    memset(next, 0, sizeof *next);
}

static void mle_media_drain(const char *media_root, int media_paused,
                            int mount_id, int (*mount_fn)(void)) {
    if (mle_media_fd < 0) return;
    char buffer[8192];
    for (;;) {
        ssize_t got = read(mle_media_fd, buffer, sizeof buffer);
        if (got < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (got == 0) break;
        size_t off = 0;
        while (off + sizeof(struct inotify_event) <= (size_t)got) {
            const struct inotify_event *event =
                (const struct inotify_event *)(buffer + off);
            off += sizeof(struct inotify_event) + event->len;
            if (event->mask & IN_Q_OVERFLOW) {
                mle_clear_pending();
                continue;
            }
            int index = mle_media_find(event->wd);
            if (index < 0) continue;
            char folder[256];
            snprintf(folder, sizeof folder, "%s", mle_media_dirs[index].name);
            if (event->mask & IN_IGNORED) {
                int was_root = !folder[0];
                for (int i = index + 1; i < mle_media_dir_count; i++)
                    mle_media_dirs[i - 1] = mle_media_dirs[i];
                if (mle_media_dir_count > 0) mle_media_dir_count--;
                if (was_root) {
                    mle_clear_pending();
                    mle_clear_media_only();
                    return;
                }
                continue;
            }
            if ((event->mask & IN_ISDIR) &&
                (event->mask & (IN_CREATE | IN_MOVED_TO)) &&
                !folder[0] && event->len &&
                mle_folder_valid(event->name)) {
                (void)mle_media_add_dir(mle_media_base, event->name);
                continue;
            }
            if ((event->mask & IN_ISDIR) || !event->len) continue;
            if (event->mask & (IN_DELETE | IN_MOVED_FROM | IN_MOVED_TO))
                mle_pending_remove(folder, event->name);
            if (event->mask & IN_CREATE)
                mle_create_event(folder, event->name, mount_id, mount_fn);
            if (event->mask & IN_CLOSE_WRITE)
                mle_close_event(folder, event->name, media_root, media_paused,
                                mount_id, mount_fn);
        }
    }
}

static void mle_apply_probe_result(const char *media_root, int media_paused,
                                   int (*mount_fn)(void),
                                   const struct mle_probe_task *task,
                                   int exit_code) {
    if (media_paused || !mount_fn) return;
    if (!nx_manual_lens_exif_probe_accepts((const char *)task->output,
                                           task->output_len, exit_code))
        return;
    int current = mount_fn();
    if (current <= 0 || current != task->mount_id) return;
    if (mle_writer_pid > 0) return;
    struct mle_snapshot fresh;
    if (!mle_read_snapshot_from_root(mle_cfg_root, &fresh) ||
        !mle_snapshot_equal(&fresh, &task->snap) ||
        !mle_snapshot_applicable(&fresh)) return;
    /* All filesystem mutation, locking, fsync and readback happen in the
     * single nonblocking-reaped writer child, never on this event loop. */
    (void)mle_start_writer(media_root, task, mount_fn);
}

static void mle_probe_poll(const char *media_root, int media_paused,
                           int (*mount_fn)(void)) {
    mle_reap_poll();
    if (!mle_probe.active) return;
    if (media_paused) {
        mle_cancel_probe();
        return;
    }
    for (;;) {
        if (mle_probe.pipe_fd < 0) break;
        if (mle_probe.output_len >= sizeof mle_probe.output) {
            unsigned char junk[256];
            ssize_t n = read(mle_probe.pipe_fd, junk, sizeof junk);
            if (n > 0) { mle_probe.overflow = 1; continue; }
            if (n < 0 && errno == EINTR) continue;
            if (n == 0) { close(mle_probe.pipe_fd); mle_probe.pipe_fd = -1; }
            else if (errno != EAGAIN && errno != EWOULDBLOCK) {
                close(mle_probe.pipe_fd); mle_probe.pipe_fd = -1;
            }
            break;
        }
        ssize_t n = read(mle_probe.pipe_fd,
                         mle_probe.output + mle_probe.output_len,
                         sizeof mle_probe.output - mle_probe.output_len);
        if (n > 0) { mle_probe.output_len += (size_t)n; continue; }
        if (n < 0 && errno == EINTR) continue;
        if (n == 0) { close(mle_probe.pipe_fd); mle_probe.pipe_fd = -1; break; }
        if (errno == EAGAIN || errno == EWOULDBLOCK) break;
        mle_probe.overflow = 1;
        close(mle_probe.pipe_fd); mle_probe.pipe_fd = -1;
        break;
    }
    int exited = 0, exit_code = -1;
    if (mle_probe.pid > 0) {
        int status = 0;
        pid_t result = waitpid(mle_probe.pid, &status, WNOHANG);
        if (result == mle_probe.pid) {
            exited = 1;
            if (WIFEXITED(status)) exit_code = WEXITSTATUS(status);
            mle_probe.pid = 0;
        } else if (result < 0 && errno == ECHILD) {
            exited = 1;
            mle_probe.pid = 0;
        }
    } else {
        exited = 1;
    }
    long long now = mle_now_ms();
    if (!exited && now > mle_probe.deadline) {
        mle_cancel_probe();
        return;
    }
    if (!exited || mle_probe.pipe_fd >= 0) return;
    if (!mle_probe.overflow && mle_probe.output_len) {
        struct mle_probe_task finished = mle_probe;
        mle_probe.active = 0;
        mle_probe.output_len = 0;
        mle_probe.overflow = 0;
        mle_apply_probe_result(media_root, media_paused, mount_fn,
                               &finished, exit_code);
    } else {
        mle_probe.active = 0;
        mle_probe.output_len = 0;
        mle_probe.overflow = 0;
    }
}

static int mle_ensure_media_watch(const char *media_root, int media_paused,
                                  int mount_id) {
    if (media_paused || mount_id <= 0 ||
        !mle_snapshot_applicable(&mle_current)) {
        if (mle_media_fd >= 0 || mle_media_dir_count ||
            mle_probe.active || mle_reap_pid > 0)
            mle_drop_media_state();
        return 0;
    }
    if (mle_media_fd >= 0) {
        if (mle_media_mount != mount_id) {
            mle_drop_media_state();
        } else return 1;
    }
    return mle_arm_media_watch(media_root, mount_id);
}

void nx_manual_lens_exif_init(void) {
    memset(&mle_current, 0, sizeof mle_current);
    memset(mle_pending, 0, sizeof mle_pending);
    memset(&mle_probe, 0, sizeof mle_probe);
    mle_probe.pipe_fd = -1;
    mle_reap_pid = 0;
    mle_writer_pid = 0;
    mle_clear_media_only();
    if (mle_cfg_fd >= 0) close(mle_cfg_fd);
    mle_cfg_fd = -1;
    mle_cfg_root_wd = -1;
    mle_cfg_state_wd = -1;
    mle_cfg_ready = 0;
    mle_cfg_root[0] = 0;
    mle_cfg_state[0] = 0;
    if (!mle_resolve_data_root(mle_cfg_root, sizeof mle_cfg_root)) return;
    if (snprintf(mle_cfg_state, sizeof mle_cfg_state, "%s/.state",
                 mle_cfg_root) >= (int)sizeof mle_cfg_state) return;
    mle_cfg_fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (mle_cfg_fd < 0) return;
    mle_cfg_ready = 1;
    mle_cfg_add_watches();
    /* Startup only reads the small config files: no DCIM inspection here. */
    mle_reload_snapshot();
}

void nx_manual_lens_exif_poll(const char *media_root, int media_paused,
                              int (*current_mount_id)(void)) {
    if (!mle_cfg_ready) return;
    mle_writer_reap();
    if (media_paused) {
        if (mle_media_fd >= 0 || mle_media_dir_count ||
            mle_probe.active || mle_reap_pid > 0)
            mle_drop_media_state();
        return;
    }
    mle_cfg_drain();
    if (!mle_snapshot_applicable(&mle_current)) {
        if (mle_media_fd >= 0 || mle_media_dir_count ||
            mle_probe.active || mle_reap_pid > 0)
            mle_drop_media_state();
        return;
    }
    int mount_id = current_mount_id ? current_mount_id() : 0;
    if (mount_id <= 0) {
        if (mle_media_fd >= 0 || mle_media_dir_count ||
            mle_probe.active || mle_reap_pid > 0)
            mle_drop_media_state();
        return;
    }
    if (!mle_ensure_media_watch(media_root, media_paused, mount_id)) return;
    mle_probe_poll(media_root, media_paused, current_mount_id);
    if (mle_media_fd >= 0)
        mle_media_drain(media_root, media_paused, mount_id, current_mount_id);
    if (mle_media_fd >= 0) mle_dispatch_closed(mount_id);
}

void nx_manual_lens_exif_shutdown(void) {
    /* Never kill an in-flight writer: it owns the card locks and may be in
     * the middle of a write/rollback. Just reap nonblockingly if already
     * finished and release only parent-side watchers/probe state. */
    mle_writer_reap();
    mle_cancel_probe();
    mle_clear_pending();
    mle_clear_media_only();
    if (mle_cfg_fd >= 0) close(mle_cfg_fd);
    mle_cfg_fd = -1;
    mle_cfg_root_wd = -1;
    mle_cfg_state_wd = -1;
    mle_cfg_ready = 0;
}
