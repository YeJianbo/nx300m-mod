/* Host/ARM fixture for manual-lens EXIF helpers.
 * Operates only on the path named on the command line; tests must use private
 * copies, never the original sample photos or a mounted camera card. */
#include "manual_lens_exif.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int read_bounded(const char *path, char *buffer, size_t capacity,
                        size_t *length_out) {
    FILE *file = fopen(path, "rb");
    if (!file) return 0;
    size_t used = fread(buffer, 1, capacity - 1, file);
    int extra = fgetc(file);
    int failed = ferror(file);
    fclose(file);
    if (failed || extra != EOF) return 0;
    buffer[used] = 0;
    *length_out = used;
    return 1;
}

int main(int argc, char **argv) {
    if (argc >= 5 && !strcmp(argv[1], "patch")) {
        unsigned long focal = strtoul(argv[4], NULL, 10);
        int result = nx_manual_lens_exif_patch_file(argv[2], argv[3],
                                                   (unsigned)focal);
        printf("PATCH rc=%d path=%s label=%s focal=%lu\n",
               result, argv[2], argv[3], focal);
        return result == 1 ? 0 : 1;
    }
    if (argc >= 3 && !strcmp(argv[1], "config")) {
        char id[64] = "", label[128] = "";
        unsigned focal = 0;
        int valid = nx_manual_lens_exif_read_config(argv[2], id, sizeof id,
                                                   label, sizeof label,
                                                   &focal);
        printf("CONFIG valid=%d id=%s focal=%u label=%s\n",
               valid, id, focal, label);
        return valid ? 0 : 1;
    }
    if (argc >= 4 && !strcmp(argv[1], "probe")) {
        char *buffer = (char *)malloc(16385);
        if (!buffer) return 2;
        size_t length = 0;
        int read_ok = read_bounded(argv[3], buffer, 16385, &length);
        int exit_code = atoi(argv[2]);
        int accepted = read_ok &&
            nx_manual_lens_exif_probe_accepts(buffer, length, exit_code);
        printf("PROBE accepted=%d exit=%d bytes=%zu\n",
               accepted, exit_code, length);
        free(buffer);
        return accepted ? 0 : 1;
    }
    fprintf(stderr,
            "usage: %s patch <private-copy.jpg> <ascii-label<=24> <focal>\n"
            "       %s config <data-root>\n"
            "       %s probe <exit-code> <json-file>\n",
            argv[0], argv[0], argv[0]);
    return 2;
}
