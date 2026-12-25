/* Shared mailbox layout for the opt-in LCD reader lease. */
#ifndef NX_LCD_READERS_H
#define NX_LCD_READERS_H

#define NX_LCD_READERS_PATH "/var/run/nx300m-lcd-readers"
#define NX_LCD_READERS_MAGIC 0x5244434cU /* "LCDR" little-endian */
#define NX_LCD_READERS_VERSION 1U
#define NX_LCD_READERS_SLOTS 8U
#define NX_LCD_READER_TTL_MS 1000U

struct nx_lcd_reader_slot {
    unsigned owner;      /* pid, 0 free */
    unsigned heartbeat;  /* CLOCK_MONOTONIC milliseconds, 32-bit wrap-safe */
};
struct nx_lcd_readers {
    unsigned magic, version, slots, reserved;
    struct nx_lcd_reader_slot slot[NX_LCD_READERS_SLOTS];
};
#endif
