#ifndef NX_LUT_RAM_BLOB_H
#define NX_LUT_RAM_BLOB_H
/* All addresses are ARM32 target addresses, never host pointers. */
struct nx_lut_ram_header {
    unsigned magic, abi, blob_size, code_size, data_offset, data_size;
    unsigned update_entry, ipcs_entry, config_offset, config_size, reserved[6];
};
struct nx_lut_ram_config {
    unsigned abi, size, original_update, original_reset, original_ipcs;
    unsigned lut_vptr, factory_red, enabled;
    char root[164];
    /* Tail extension (212-byte config): per-installation LUT cadence.  The
     * first 196 bytes remain the V1 prefix; restore-known additionally keeps
     * accepting the historical 200-byte config prefix.  New apply accepts
     * only sizeof(struct nx_lut_ram_config). */
    unsigned lut_steady_poll, lut_throttle_ms, lut_sd_check_sec, lut_status_periodic;
};
#define NX_LUT_RAM_MAGIC 0x4e584c42U
#define NX_LUT_RAM_ABI 1U
#define NX_LUT_RAM_CONTEXT_STRIDE_V1 4660U
#define NX_LUT_RAM_CONTEXT_STRIDE_DIAGNOSTIC_V1 4720U
/* V3 adds per-context R4 frequency counters (stats_updates/ipcs_completes/
 * publishes). The loader header carries the stride; readers accept V1,
 * diagnostic and this stride. */
#define NX_LUT_RAM_CONTEXT_STRIDE_STATS_V3 4732U
/* V4 duplicates the table cache per source branch (tables[2][TOTAL] +
 * loaded_slot, stat_reads): a branch flip on one thread must never trigger a
 * synchronous SD read inside the IPCS callback. Readers accept every earlier
 * stride; recovery is header-driven, so older resident images stay
 * recoverable. */
#define NX_LUT_RAM_CONTEXT_STRIDE_DUAL_V4 9120U

/* Optional tmpfs mirror of the currently staged card LUTs written by control
 * operations (boot/apply/restore-selection/blend). The capture callback still
 * checks the live card file's stat64 identity, 2190-word bounds and FNV-1a
 * checksum before accepting these bytes, falling back to direct card read on
 * any mismatch. */
#define NX_LUT_RAM_STAGE_PATH "/var/run/nx300m-lut-ram-table.bin"
#define NX_LUT_RAM_STAGE_MAGIC 0x4d52544cU
#define NX_LUT_RAM_STAGE_ABI 1U
struct nx_lut_ram_stage_entry {
    unsigned present, mode, mtime, mtime_ns, ctime, ctime_ns, checksum, pad;
    unsigned long long device, inode, size;
    char path[272];
    unsigned short words[2190];
    unsigned pad_tail;
};
struct nx_lut_ram_stage {
    unsigned magic, abi, reserved0, reserved1;
    struct nx_lut_ram_stage_entry entries[2];
};
#endif
