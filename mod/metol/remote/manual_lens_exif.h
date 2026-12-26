/* Manual-lens EXIF annotation for newly captured stock JPEGs.
 *
 * The remote service watches the existing DCIM directories with inotify only
 * while a valid manual-lens choice is configured.  A newly created JPEG binds
 * the lens snapshot at IN_CREATE; after IN_CLOSE_WRITE the file is checked
 * against the reviewed stock NX300M EXIF layout and the external read-only
 * manual-lens-probe is run.  Only a confirmed manual-lens (no electronic
 * lens, no IQ shading) candidate is patched, in place, inside the first EXIF
 * APP1 segment, with one contiguous write.  No image pixels, MakerNote, MPF,
 * thumbnail, orientation, or file length are rewritten.
 */
#ifndef NX_MANUAL_LENS_EXIF_H
#define NX_MANUAL_LENS_EXIF_H
#include <stddef.h>

/* Service wiring: call init once before the main loop, poll from the remote
 * housekeeping slice, and shut down before process exit.  current_mount_id
 * may be NULL; a missing/unknown mount id causes all media work to be
 * skipped, never guessed. */
void nx_manual_lens_exif_init(void);
void nx_manual_lens_exif_poll(const char *media_root, int media_paused,
                              int (*current_mount_id)(void));
void nx_manual_lens_exif_shutdown(void);

/* Standalone helpers for fixtures and offline validation (no watcher/probe).
 * read_config: 1 when a valid, registered manual lens is selected; 0 otherwise.
 * patch_file: 1 applied+readback verified+fsync succeeded; -1 rejected before
 *             write (unchanged); -4 write failed with zero progress (unchanged);
 *             -2 failure after mutation but original range restored, synced and
 *             read back verified; -3 recovery unconfirmed (do not treat as
 *             success). */
int nx_manual_lens_exif_read_config(const char *data_root,
                                    char *id, size_t id_size,
                                    char *label, size_t label_size,
                                    unsigned *focal);
int nx_manual_lens_exif_patch_file(const char *path, const char *label,
                                   unsigned focal);
/* 1 only for the reviewed probe output fields and accepted exit status. */
int nx_manual_lens_exif_probe_accepts(const char *json, size_t length,
                                      int exit_code);
#endif
