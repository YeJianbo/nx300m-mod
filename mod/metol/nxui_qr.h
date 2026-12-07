#ifndef NXUI_QR_H
#define NXUI_QR_H

#include <stdint.h>
#include <string.h>

/* Compact ISO/IEC 18004 Byte-mode ECC-L QR encoder (Versions 1..5, 21x21..37x37).
 * Version 1..5 ECC-L each use a single Reed-Solomon block and hold up to 106 bytes,
 * enough for standard Wi-Fi pairing payloads (WIFI:T:WPA;S:...;P:...;;).
 * Zero heap allocation, strict C99. */
#define NX_QR_MAX_SIZE 37

struct nx_qr {
    int size;
    unsigned char modules[NX_QR_MAX_SIZE * NX_QR_MAX_SIZE];
};

static inline void nx_qr_set(struct nx_qr *q, unsigned char *func, int x, int y, int black) {
    if (x < 0 || y < 0 || x >= q->size || y >= q->size) return;
    int idx = y * q->size + x;
    func[idx] = 1;
    q->modules[idx] = black ? 1u : 0u;
}

static inline void nx_qr_finder(struct nx_qr *q, unsigned char *func, int ox, int oy) {
    for (int dy = -1; dy <= 7; dy++) {
        for (int dx = -1; dx <= 7; dx++) {
            int x = ox + dx, y = oy + dy;
            if (x < 0 || y < 0 || x >= q->size || y >= q->size) continue;
            int adx = dx < 3 ? 3 - dx : dx - 3;
            int ady = dy < 3 ? 3 - dy : dy - 3;
            int dist = adx > ady ? adx : ady;
            int black = (dx >= 0 && dx <= 6 && dy >= 0 && dy <= 6) && (dist != 2);
            nx_qr_set(q, func, x, y, black);
        }
    }
}

static inline void nx_qr_align(struct nx_qr *q, unsigned char *func, int cx, int cy) {
    for (int dy = -2; dy <= 2; dy++) {
        for (int dx = -2; dx <= 2; dx++) {
            int dist = (dx < 0 ? -dx : dx);
            int dy_abs = (dy < 0 ? -dy : dy);
            if (dy_abs > dist) dist = dy_abs;
            nx_qr_set(q, func, cx + dx, cy + dy, dist != 1);
        }
    }
}

static inline unsigned char nx_qr_gf_mul(unsigned char a, unsigned char b) {
    unsigned char res = 0;
    for (int i = 0; i < 8; i++) {
        if (b & 1u) res ^= a;
        int hi = a & 0x80u;
        a <<= 1;
        if (hi) a ^= 0x1du; /* x^8 + x^4 + x^3 + x^2 + 1 */
        b >>= 1;
    }
    return res;
}

static inline int nx_qr_penalty(const struct nx_qr *q) {
    int n = q->size, pen = 0;
    /* Rule 1: runs of 5+ same color in rows and columns */
    for (int y = 0; y < n; y++) {
        int r_run = 0, r_col = -1, c_run = 0, c_col = -1;
        for (int x = 0; x < n; x++) {
            int rv = q->modules[y * n + x] & 1;
            if (rv == r_col) { r_run++; if (r_run == 5) pen += 3; else if (r_run > 5) pen++; }
            else { r_col = rv; r_run = 1; }
            int cv = q->modules[x * n + y] & 1;
            if (cv == c_col) { c_run++; if (c_run == 5) pen += 3; else if (c_run > 5) pen++; }
            else { c_col = cv; c_run = 1; }
        }
    }
    /* Rule 2: 2x2 blocks */
    for (int y = 0; y < n - 1; y++) {
        for (int x = 0; x < n - 1; x++) {
            int v = q->modules[y * n + x] & 1;
            if ((q->modules[y * n + x + 1] & 1) == v &&
                (q->modules[(y + 1) * n + x] & 1) == v &&
                (q->modules[(y + 1) * n + x + 1] & 1) == v)
                pen += 3;
        }
    }
    /* Rule 3: 1:1:3:1:1 finder-like patterns, in rows and columns. Without
     * this rule the mask choice is not ISO-compliant and can prefer a symbol
     * whose data area imitates a finder pattern; independent decoders then
     * mis-detect the symbol (measured: two byte payloads decoded under all
     * masks except the one this encoder picked). */
    static const unsigned char pat_light_first[11] = {1,0,1,1,1,0,1,0,0,0,0};
    static const unsigned char pat_dark_first[11] = {0,0,0,0,1,0,1,1,1,0,1};
    for (int y = 0; y < n; y++) {
        for (int x = 0; x + 11 <= n; x++) {
            int row_light = 1, row_dark = 1, col_light = 1, col_dark = 1;
            for (int k = 0; k < 11; k++) {
                int rv = q->modules[y * n + x + k] & 1;
                int cv = q->modules[(x + k) * n + y] & 1;
                if (rv != pat_light_first[k]) row_light = 0;
                if (rv != pat_dark_first[k]) row_dark = 0;
                if (cv != pat_light_first[k]) col_light = 0;
                if (cv != pat_dark_first[k]) col_dark = 0;
            }
            if (row_light) pen += 40;
            if (row_dark) pen += 40;
            if (col_light) pen += 40;
            if (col_dark) pen += 40;
        }
    }
    /* Rule 4: dark ratio deviation */
    int dark = 0;
    for (int i = 0; i < n * n; i++) dark += (q->modules[i] & 1);
    int pct = (dark * 100) / (n * n);
    int dev = pct > 50 ? pct - 50 : 50 - pct;
    pen += (dev / 5) * 10;
    return pen;
}

static inline void nx_qr_write_format(struct nx_qr *q, int mask) {
    /* ISO/IEC 18004 precomputed 15-bit format words for ECC-L (01) + mask 0..7.
     * Bit 14 (MSB) goes at (0,8) & (8,n-1); bit 0 (LSB) at (8,0) & (n-1,8). */
    static const uint16_t fmt_l[8] = {
        0x77c4u, 0x72f3u, 0x7daau, 0x789du, 0x662fu, 0x6318u, 0x6c41u, 0x6976u
    };
    uint16_t bits = fmt_l[mask & 7];
    int n = q->size;
    for (int i = 0; i < 6; i++) {
        unsigned char hi = (bits >> (14 - i)) & 1u;
        q->modules[8 * n + i] = hi;
        q->modules[(n - 1 - i) * n + 8] = hi;
        unsigned char lo = (bits >> i) & 1u;
        q->modules[i * n + 8] = lo;
        q->modules[8 * n + (n - 1 - i)] = lo;
    }
    q->modules[8 * n + 7] = (bits >> 8) & 1u;
    q->modules[(n - 7) * n + 8] = (bits >> 8) & 1u;
    q->modules[8 * n + 8] = (bits >> 7) & 1u;
    q->modules[7 * n + 8] = (bits >> 6) & 1u;
    q->modules[8 * n + (n - 8)] = (bits >> 7) & 1u;
    q->modules[8 * n + (n - 7)] = (bits >> 6) & 1u;
}

static inline int nx_qr_encode(const char *text, struct nx_qr *out) {
    static const int cap_bytes[5] = { 17, 32, 53, 78, 106 };
    static const int data_cw[5]   = { 19, 34, 55, 80, 108 };
    static const int ec_cw[5]     = {  7, 10, 15, 20,  26 };
    static const int align_pos[5] = {  0, 18, 22, 26,  30 };
    if (!text || !out) return 0;
    size_t len = strlen(text);
    if (len == 0 || len > 106) return 0;
    int ver = 0;
    while (ver < 5 && (int)len > cap_bytes[ver]) ver++;
    if (ver >= 5) return 0;

    int size = 21 + ver * 4;
    int dc = data_cw[ver], ec = ec_cw[ver];
    unsigned char cw[134];
    memset(cw, 0, sizeof cw);

    /* Bitstream: 4-bit mode (0100 = Byte), 8-bit char count, payload bytes, 4-bit terminator */
    int bit_pos = 0;
    #define NX_QR_PUSH(val, nbits) do { \
        for (int _b = (nbits) - 1; _b >= 0; _b--) { \
            if (((val) >> _b) & 1) cw[bit_pos >> 3] |= (unsigned char)(1u << (7 - (bit_pos & 7))); \
            bit_pos++; \
        } \
    } while (0)
    NX_QR_PUSH(0x4u, 4);
    NX_QR_PUSH((unsigned)len, 8);
    for (size_t i = 0; i < len; i++) NX_QR_PUSH((unsigned char)text[i], 8);
    int max_bits = dc * 8;
    int term = max_bits - bit_pos;
    if (term > 4) term = 4;
    if (term > 0) NX_QR_PUSH(0u, term);
    while (bit_pos & 7) bit_pos++;
    #undef NX_QR_PUSH

    int pad_idx = bit_pos >> 3;
    for (int i = 0; pad_idx < dc; pad_idx++, i++) cw[pad_idx] = (i & 1) ? 0x11u : 0xecu;

    /* Compute RS generator polynomial for degree `ec` over GF(256) */
    unsigned char gen[32];
    memset(gen, 0, sizeof gen);
    gen[0] = 1;
    unsigned char root = 1;
    for (int i = 0; i < ec; i++) {
        for (int j = ec; j >= 1; j--) gen[j] = gen[j - 1] ^ nx_qr_gf_mul(gen[j], root);
        gen[0] = nx_qr_gf_mul(gen[0], root);
        root = nx_qr_gf_mul(root, 2);
    }
    /* Remainder into cw[dc .. dc+ec-1] */
    unsigned char rem[32];
    memset(rem, 0, sizeof rem);
    for (int i = 0; i < dc; i++) {
        unsigned char factor = cw[i] ^ rem[0];
        memmove(rem, rem + 1, (size_t)(ec - 1));
        rem[ec - 1] = 0;
        for (int j = 0; j < ec; j++) {
            rem[j] ^= nx_qr_gf_mul(gen[ec - 1 - j], factor);
        }
    }
    memcpy(cw + dc, rem, (size_t)ec);

    struct nx_qr base;
    base.size = size;
    memset(base.modules, 0, sizeof base.modules);
    unsigned char func[NX_QR_MAX_SIZE * NX_QR_MAX_SIZE];
    memset(func, 0, sizeof func);

    nx_qr_finder(&base, func, 0, 0);
    nx_qr_finder(&base, func, size - 7, 0);
    nx_qr_finder(&base, func, 0, size - 7);
    if (align_pos[ver]) nx_qr_align(&base, func, align_pos[ver], align_pos[ver]);
    for (int i = 8; i < size - 8; i++) {
        nx_qr_set(&base, func, i, 6, (i & 1) == 0);
        nx_qr_set(&base, func, 6, i, (i & 1) == 0);
    }
    for (int i = 0; i < 9; i++) {
        if (!func[8 * size + i]) nx_qr_set(&base, func, i, 8, 0);
        if (!func[i * size + 8]) nx_qr_set(&base, func, 8, i, 0);
    }
    for (int i = size - 8; i < size; i++) {
        nx_qr_set(&base, func, i, 8, 0);
        nx_qr_set(&base, func, 8, i, 0);
    }
    /* ISO/IEC 18004 fixes one dark module at row size-8, column 8, inside the
     * second format strip. The clear loop above sweeps that row/column, so the
     * module must be re-asserted afterwards: setting it earlier left it light
     * for every version. func=1 keeps it out of the data mask. */
    nx_qr_set(&base, func, 8, size - 8, 1);

    /* Zig-zag data placement */
    int total_bits = (dc + ec) * 8;
    int bi = 0;
    for (int right = size - 1; right >= 1; right -= 2) {
        if (right == 6) right = 5;
        for (int vert = 0; vert < size; vert++) {
            for (int j = 0; j < 2; j++) {
                int x = right - j;
                int upward = ((right + 1) & 2) == 0;
                int y = upward ? size - 1 - vert : vert;
                if (!func[y * size + x] && bi < total_bits) {
                    int bit = (cw[bi >> 3] >> (7 - (bi & 7))) & 1;
                    base.modules[y * size + x] = (unsigned char)bit;
                    bi++;
                }
            }
        }
    }

    int best_mask = 0, best_pen = 1 << 30;
    for (int m = 0; m < 8; m++) {
        struct nx_qr cand = base;
        for (int y = 0; y < size; y++) {
            for (int x = 0; x < size; x++) {
                if (func[y * size + x]) continue;
                int inv = 0;
                switch (m) {
                    case 0: inv = ((x + y) % 2) == 0; break;
                    case 1: inv = (y % 2) == 0; break;
                    case 2: inv = (x % 3) == 0; break;
                    case 3: inv = ((x + y) % 3) == 0; break;
                    case 4: inv = (((y / 2) + (x / 3)) % 2) == 0; break;
                    case 5: inv = ((x * y) % 2 + (x * y) % 3) == 0; break;
                    case 6: inv = ((((x * y) % 2) + ((x * y) % 3)) % 2) == 0; break;
                    case 7: inv = ((((x + y) % 2) + ((x * y) % 3)) % 2) == 0; break;
                }
                if (inv) cand.modules[y * size + x] ^= 1u;
            }
        }
        nx_qr_write_format(&cand, m);
        int pen = nx_qr_penalty(&cand);
        if (pen < best_pen) {
            best_pen = pen;
            *out = cand;
            best_mask = m;
        }
    }
    (void)best_mask;
    return 1;
}

#endif
