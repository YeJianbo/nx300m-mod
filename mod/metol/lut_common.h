/* Table and look-ID grammar shared by the LUT engine, the cache protection
 * and the panel. These were inline members of lut_engine_shared.h; they only
 * depend on libc and the 730-word d4lut layout, so they live on their own and
 * keep the same inline linkage for every caller. */
#ifndef NX300M_LUT_COMMON_H
#define NX300M_LUT_COMMON_H
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
/* One d4lut: three channels of 730 words, last word of each channel zero. */
enum { NX_LUT_CHANNEL_WORDS=730, NX_LUT_TABLE_WORDS=2190, NX_LUT_TABLE_BYTES=4380 };
/* A look or blend id: lowercase alnum, underscore, hyphen, 1..63 bytes,
 * must start alnum. Rejects empty strings, traversal and uppercase. */
static inline int nx_lut_id_valid(const char *key) {
    size_t length=strlen(key);
    if (!length || length>63 || !((key[0]>='a' && key[0]<='z') || (key[0]>='0' && key[0]<='9'))) return 0;
    for (size_t i=0;i<length;i++) if (!((key[i]>='a' && key[i]<='z') || (key[i]>='0' && key[i]<='9') || key[i]=='_' || key[i]=='-')) return 0;
    return 1;
}
/* Exactly 4380 bytes, every sample within 10 bits, and each channel's pad
 * word zero. A partial file or a wrong pad fails here, never downstream. */
static inline int nx_lut_table_valid(const char *path) {
    FILE *in=fopen(path,"rb");if (!in) return 0;
    uint16_t values[NX_LUT_TABLE_WORDS];size_t count=fread(values,sizeof(uint16_t),NX_LUT_TABLE_WORDS,in);
    int extra=fgetc(in),failed=ferror(in);fclose(in);
    if (count!=NX_LUT_TABLE_WORDS || extra!=EOF || failed) return 0;
    for (unsigned int i=0;i<NX_LUT_TABLE_WORDS;i++)
        if (values[i]>1023 || (i%NX_LUT_CHANNEL_WORDS==NX_LUT_CHANNEL_WORDS-1 && values[i])) return 0;
    return 1;
}
#endif
