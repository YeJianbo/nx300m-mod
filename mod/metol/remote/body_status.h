/* NX300M read-only body status sampling (H01-H03): shutter counters,
 * battery level/charging, and a raw battery-capacity integer.
 *
 * This header is deliberately standalone: it does not include remote.c,
 * nxui, mongoose or X11. The remote backend may include it later and
 * expose nx_body_status_json(); nothing here writes factory state.
 *
 * Confirmed 1.15 sources (offline firmware evidence, VM-verified):
 *   - SYSRWPREF_SHUTTER_COUNT: pref group 3 (system_rw), offset 0x08,
 *     4 bytes. libcapture-fw-slpcam-nx300 CShutterCompensation::
 *     getCaptureReleaseCount() reads pref_get_long(3, 8).
 *   - APPPREF_UI_CAPTURE_RELEASE_COUNT: pref group 1 (application),
 *     offset 0x318, 4 bytes (prefman info 1 table).
 *     The two counters are reported separately; whether they count the
 *     same events on real hardware is not established here.
 *   - Battery level digit: /var/run/memory/Battery/Capacity, the KDB
 *     file the stock battery service maintains. Production remote code
 *     (status_values.h) accepts exactly 17 bytes and takes the digit
 *     at byte 16. That is a level digit, never a percentage.
 *   - Charging: /sys/devices/platform/jack/charger1_online, one digit
 *     (production status_values.h).
 *   - /sys/class/power_supply/battery/capacity is read with atoi by
 *     di-camera-app-nx300 readBatteryVoltage() (verified in the 1.15
 *     disassembly: open that exact path, read up to 4096 bytes,
 *     atoi, -1 on any failure). Its unit is NOT established: in the
 *     stock kernel the battery power_supply driver's get_property
 *     computes capacity (enum 32) and capacity_level (33) as
 *     coefficient x ADC raw, and charge_full (21) the same way from
 *     another ADC channel. It is exposed only as an opaque raw
 *     integer: never millivolts, never percent.
 *   - Battery voltage in mV: the stock kernel driver does NOT
 *     support POWER_SUPPLY_PROP_VOLTAGE_NOW (enum 11). Its
 *     registered property list is {32, 33, 21} and get_property
 *     returns -EINVAL for every other enum, so the stock kernel
 *     creates no voltage_now sysfs file and there is no confirmed
 *     millivolt source on 1.15. nx_body_sample_voltage_now() below
 *     still probes the standard voltage_now path for kernels that
 *     do implement it: the Linux power_supply ABI defines that
 *     file in microvolts, and the value is accepted only inside a
 *     strict 1.0-6.0 V microvolt window (converted to mV by
 *     integer division); anything outside, missing or unparsable
 *     stays unknown. On stock 1.15 this therefore always reports
 *     unknown, which is the honest result.
 *   - Temperature: libdi-sensor.so csensor_thermometer::
 *     update_value() (affine formula verified in the 1.15 disassembly)
 *     reads 80 bytes once from /dev/drime4-thermister: twenty
 *     little-endian uint32 values, the first ten for the sensor, the
 *     last ten for the DSP. Each group is averaged over its nonzero
 *     entries and converted with the stock integer formula
 *     (157450 - 273 * (mean >> 2)) / 1000, yielding whole degrees C.
 *     The stock code ignores the read() result and substitutes 157
 *     for an all-zero group; this module instead reports unknown
 *     for a short read, an all-zero group, or a mean outside the
 *     formula domain (numerator would go negative). The DSP value
 *     is reported separately and is NOT a body-shell temperature.
 *     Temperature is sampled only when nx_body_sample_temperature()
 *     is called explicitly (the diagnostic probe's --temperature);
 *     it is not part of the default sample, because the stock
 *     sensor task's exclusive-use/consumption impact on the device
 *     is not yet confirmed. Calibration constants are not touched.
 *   - A true battery voltage in mV has no confirmed source (the
 *     capacity file above is unitless). It stays unknown here;
 *     unknown is null, never 0.
 *
 * Pref counters are read through a caller-supplied reader so this
 * module stays testable and low-overhead (one short file read per
 * battery field, no directory traversal, no subprocess):
 *
 *     static long pref_reader(int group, unsigned offset, int *ok, void *ctx) {
 *         extern long pref_get_long(int, unsigned);  // libprefman.so
 *         (void)ctx; *ok = 1; return pref_get_long(group, offset);
 *     }
 *     struct nx_body_status st;
 *     nx_body_sample(&st, pref_reader, NULL, NULL, NULL, NULL);
 *
 * WARNING: stock pref_get_long() returns 0 both for a real zero and
 * for several failure paths (missing shared memory only prints a
 * diagnostic). An in-process reader must therefore set *ok = 0 when
 * the preference shared memory is not known to be present. The
 * diagnostic probe (body_status_probe.c) instead runs the stock
 * prefman binary and rejects any output carrying a failure string,
 * which keeps a failed read distinct from a genuine zero.
 */
#ifndef NX_BODY_STATUS_H
#define NX_BODY_STATUS_H

#include <ctype.h>
#include <fcntl.h>
#include <limits.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define NX_BODY_PREF_GROUP_APPLICATION 1
#define NX_BODY_PREF_GROUP_SYSTEM_RW 3
#define NX_BODY_SHUTTER_COUNT_OFFSET 0x08u
#define NX_BODY_CAPTURE_RELEASE_OFFSET 0x318u

#define NX_BODY_DEFAULT_CAPACITY_PATH "/var/run/memory/Battery/Capacity"
#define NX_BODY_DEFAULT_CHARGER_PATH "/sys/devices/platform/jack/charger1_online"
#define NX_BODY_DEFAULT_CAPACITY_RAW_PATH "/sys/class/power_supply/battery/capacity"
#define NX_BODY_DEFAULT_VOLTAGE_NOW_PATH "/sys/class/power_supply/battery/voltage_now"

#define NX_BODY_VALID_SHUTTER_COUNT (1u << 0)
#define NX_BODY_VALID_CAPTURE_RELEASE_COUNT (1u << 1)
#define NX_BODY_VALID_BATTERY_LEVEL (1u << 2)
#define NX_BODY_VALID_BATTERY_CHARGING (1u << 3)
#define NX_BODY_VALID_BATTERY_CAPACITY_RAW (1u << 4)
#define NX_BODY_VALID_TEMPERATURE (1u << 5)
#define NX_BODY_VALID_VOLTAGE (1u << 6)
#define NX_BODY_VALID_DSP_TEMPERATURE (1u << 7)

#define NX_BODY_DEFAULT_THERMISTER_PATH "/dev/drime4-thermister"

/* Reads one 4-byte preference long. Must set *ok to 0 when the read
 * failed (including "value unknown"), regardless of the return value. */
typedef long (*nx_body_pref_long_reader)(int group, unsigned int offset,
                                         int *ok, void *context);

struct nx_body_status {
    long long shutter_count;          /* SYSRWPREF_SHUTTER_COUNT; -1 unknown */
    long long capture_release_count;  /* APPPREF_UI_CAPTURE_RELEASE_COUNT; -1 unknown */
    int battery_level;                /* Capacity digit; -1 unknown. Not percent */
    int battery_charging;             /* charger1_online 0/1; -1 unknown */
    long long battery_capacity_raw;   /* power_supply capacity atoi; -1 unknown */
    long temperature_c;               /* sensor, whole degC (stock formula); -1 unknown */
    long dsp_temperature_c;           /* DSP die, whole degC; -1 unknown. Not shell temp */
    long voltage_mv;                  /* millivolts; -1 unknown (see header) */
    unsigned int valid_mask;
};

/* The stock KDB Capacity payload is a fixed 17-byte record whose last
 * byte is the level digit (seed records hold "-1" and are unknown). */
static inline int nx_body_parse_capacity_digit(const unsigned char *data,
                                               size_t count) {
    if (!data || count != 17 || data[16] < '0' || data[16] > '9') return -1;
    return data[16] - '0';
}

/* One decimal digit, optionally surrounded by whitespace (sysfs style). */
static inline int nx_body_parse_single_digit(const unsigned char *data,
                                             size_t count) {
    size_t i = 0;
    if (!data) return -1;
    while (i < count && isspace(data[i])) i++;
    if (i >= count || data[i] < '0' || data[i] > '9') return -1;
    int digit = data[i++] - '0';
    while (i < count && isspace(data[i])) i++;
    return i == count ? digit : -1;
}

/* Strict signed decimal integer (atoi-compatible input, checked range). */
static inline int nx_body_parse_long_long(const unsigned char *data,
                                          size_t count, long long *value) {
    size_t i = 0;
    if (!data || !value) return 0;
    while (i < count && isspace(data[i])) i++;
    int negative = 0;
    if (i < count && (data[i] == '-' || data[i] == '+')) {
        negative = data[i] == '-';
        i++;
    }
    if (i >= count || !isdigit(data[i])) return 0;
    unsigned long long magnitude = 0;
    while (i < count && isdigit(data[i])) {
        unsigned digit = (unsigned)(data[i++] - '0');
        if (magnitude > (ULLONG_MAX - digit) / 10ull) return 0;
        magnitude = magnitude * 10ull + digit;
    }
    while (i < count && isspace(data[i])) i++;
    if (i != count) return 0;
    unsigned long long limit = negative ? (unsigned long long)LLONG_MAX + 1ull
                                        : (unsigned long long)LLONG_MAX;
    if (magnitude > limit) return 0;
    *value = negative ? (magnitude == (unsigned long long)LLONG_MAX + 1ull
                             ? LLONG_MIN : -(long long)magnitude)
                      : (long long)magnitude;
    return 1;
}

/* Bounded read of one known small file: regular file, no symlink
 * following, at most `buffer_size` bytes; a full buffer is treated as
 * an unparsable (unknown) value rather than a truncated prefix. */
static inline int nx_body_read_file(const char *path, unsigned char *buffer,
                                    size_t buffer_size, size_t *count) {
    if (!path || !buffer || !buffer_size || !count) return 0;
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return 0;
    struct stat info;
    if (fstat(fd, &info) || !S_ISREG(info.st_mode)) { close(fd); return 0; }
    size_t total = 0;
    while (total < buffer_size) {
        ssize_t got = read(fd, buffer + total, buffer_size - total);
        if (got < 0) { close(fd); return 0; }
        if (!got) break;
        total += (size_t)got;
    }
    int extra = 0;
    if (total == buffer_size) {
        char probe;
        extra = read(fd, &probe, 1) != 0;
    }
    if (close(fd) || extra) return 0;
    *count = total;
    return 1;
}

static inline void nx_body_status_init(struct nx_body_status *status) {
    if (!status) return;
    status->shutter_count = -1;
    status->capture_release_count = -1;
    status->battery_level = -1;
    status->battery_charging = -1;
    status->battery_capacity_raw = -1;
    status->temperature_c = -1;
    status->dsp_temperature_c = -1;
    status->voltage_mv = -1;
    status->valid_mask = 0;
}

/* Sample every confirmed source once. Any NULL path selects the stock
 * default path; a NULL reader leaves both counters unknown. Negative
 * counter values from a reader are treated as unknown (stored
 * counters are non-negative; stock failure paths return 0, so
 * readers must report failure through *ok instead). Voltage is not
 * sampled here (see nx_body_sample_voltage_now), and temperature is
 * never sampled here (see nx_body_sample_temperature). */
static inline void nx_body_sample(struct nx_body_status *status,
                                  nx_body_pref_long_reader reader,
                                  void *context,
                                  const char *capacity_path,
                                  const char *charger_path,
                                  const char *capacity_raw_path) {
    nx_body_status_init(status);
    if (!status) return;
    unsigned char buffer[64];
    size_t count = 0;

    if (nx_body_read_file(capacity_path ? capacity_path
                                        : NX_BODY_DEFAULT_CAPACITY_PATH,
                          buffer, sizeof buffer, &count)) {
        int level = nx_body_parse_capacity_digit(buffer, count);
        if (level >= 0) {
            status->battery_level = level;
            status->valid_mask |= NX_BODY_VALID_BATTERY_LEVEL;
        }
    }
    if (nx_body_read_file(charger_path ? charger_path
                                       : NX_BODY_DEFAULT_CHARGER_PATH,
                          buffer, sizeof buffer, &count)) {
        int charging = nx_body_parse_single_digit(buffer, count);
        if (charging == 0 || charging == 1) {
            status->battery_charging = charging;
            status->valid_mask |= NX_BODY_VALID_BATTERY_CHARGING;
        }
    }
    if (nx_body_read_file(capacity_raw_path ? capacity_raw_path
                                            : NX_BODY_DEFAULT_CAPACITY_RAW_PATH,
                          buffer, sizeof buffer, &count)) {
        long long raw = 0;
        if (nx_body_parse_long_long(buffer, count, &raw) && raw >= 0) {
            status->battery_capacity_raw = raw;
            status->valid_mask |= NX_BODY_VALID_BATTERY_CAPACITY_RAW;
        }
    }
    if (reader) {
        int ok = 0;
        long value = reader(NX_BODY_PREF_GROUP_SYSTEM_RW,
                            NX_BODY_SHUTTER_COUNT_OFFSET, &ok, context);
        if (ok && value >= 0) {
            status->shutter_count = value;
            status->valid_mask |= NX_BODY_VALID_SHUTTER_COUNT;
        }
        ok = 0;
        value = reader(NX_BODY_PREF_GROUP_APPLICATION,
                       NX_BODY_CAPTURE_RELEASE_OFFSET, &ok, context);
        if (ok && value >= 0) {
            status->capture_release_count = value;
            status->valid_mask |= NX_BODY_VALID_CAPTURE_RELEASE_COUNT;
        }
    }
}

/* Convert one 10-value thermister group with the stock formula.
 * Returns 1 and stores whole degrees C, or 0 when the group has no
 * nonzero entry or its mean leaves the formula domain. */
static inline int nx_body_thermister_group(const unsigned char *data,
                                           long *temperature_c) {
    unsigned long long sum = 0;
    unsigned int nonzero = 0;
    for (unsigned int i = 0; i < 10; i++) {
        const unsigned char *p = data + i * 4;
        unsigned long long value = (unsigned long long)p[0] |
            ((unsigned long long)p[1] << 8) | ((unsigned long long)p[2] << 16) |
            ((unsigned long long)p[3] << 24);
        if (value) { sum += value; nonzero++; }
    }
    if (!nonzero) return 0;
    long long mean = (long long)(sum / nonzero);
    long long numerator = 157450ll - 273ll * (mean >> 2);
    if (numerator < 0) return 0;
    *temperature_c = (long)(numerator / 1000);
    return 1;
}

/* Parse one full 80-byte thermister record. The sensor and DSP
 * groups are judged independently; returns their valid_mask bits
 * (NX_BODY_VALID_TEMPERATURE / NX_BODY_VALID_DSP_TEMPERATURE). */
static inline unsigned int nx_body_parse_thermister(const unsigned char *data,
                                                    size_t count,
                                                    long *sensor_c,
                                                    long *dsp_c) {
    unsigned int valid = 0;
    if (!data || count != 80 || !sensor_c || !dsp_c) return 0;
    if (nx_body_thermister_group(data, sensor_c))
        valid |= NX_BODY_VALID_TEMPERATURE;
    if (nx_body_thermister_group(data + 40, dsp_c))
        valid |= NX_BODY_VALID_DSP_TEMPERATURE;
    return valid;
}

/* Optional voltage_now sampling: reads one small sysfs file and
 * accepts it only as Linux power_supply ABI microvolts inside the
 * strict window [1000000, 6000000] uV (1.0-6.0 V; a single Li-ion
 * cell sits far inside it, while a percent-scale or millivolt-scale
 * value a nonstandard driver might store there falls outside and
 * stays unknown). Accepted values convert to mV by integer
 * division (sub-mV remainder dropped). Any failure clears
 * voltage_mv to unknown without touching other fields. The stock
 * 1.15 kernel does not create this file (see header), so this is
 * normally a cheap missing-file read that leaves voltage unknown;
 * the runtime integrator may call it after nx_body_sample(). */
static inline void nx_body_sample_voltage_now(struct nx_body_status *status,
                                              const char *voltage_now_path) {
    if (!status) return;
    status->voltage_mv = -1;
    status->valid_mask &= ~NX_BODY_VALID_VOLTAGE;
    unsigned char buffer[64];
    size_t count = 0;
    if (!nx_body_read_file(voltage_now_path ? voltage_now_path
                                           : NX_BODY_DEFAULT_VOLTAGE_NOW_PATH,
                           buffer, sizeof buffer, &count))
        return;
    long long microvolts = 0;
    if (!nx_body_parse_long_long(buffer, count, &microvolts)) return;
    if (microvolts < 1000000ll || microvolts > 6000000ll) return;
    status->voltage_mv = (long)(microvolts / 1000ll);
    status->valid_mask |= NX_BODY_VALID_VOLTAGE;
}

/* Explicit, manual temperature sampling only: opens the thermister
 * device (default /dev/drime4-thermister), performs exactly one
 * 80-byte read, and closes it. A short or failed read leaves both
 * temperatures unknown. This never runs as part of nx_body_sample()
 * and must not be called on a polling/resident basis until the
 * stock sensor task's device-sharing impact is confirmed. */
static inline void nx_body_sample_temperature(struct nx_body_status *status,
                                              const char *thermister_path) {
    if (!status) return;
    status->temperature_c = -1;
    status->dsp_temperature_c = -1;
    status->valid_mask &= ~(NX_BODY_VALID_TEMPERATURE |
                            NX_BODY_VALID_DSP_TEMPERATURE);
    const char *path = thermister_path ? thermister_path
                                       : NX_BODY_DEFAULT_THERMISTER_PATH;
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return;
    unsigned char buffer[80];
    ssize_t got = read(fd, buffer, sizeof buffer);
    close(fd);
    if (got != (ssize_t)sizeof buffer) return;
    long sensor_c = -1, dsp_c = -1;
    unsigned int valid = nx_body_parse_thermister(buffer, sizeof buffer,
                                                  &sensor_c, &dsp_c);
    if (valid & NX_BODY_VALID_TEMPERATURE) {
        status->temperature_c = sensor_c;
        status->valid_mask |= NX_BODY_VALID_TEMPERATURE;
    }
    if (valid & NX_BODY_VALID_DSP_TEMPERATURE) {
        status->dsp_temperature_c = dsp_c;
        status->valid_mask |= NX_BODY_VALID_DSP_TEMPERATURE;
    }
}

static inline int nx_body_append(char *buffer, size_t size, size_t *used,
                                 const char *text) {
    size_t length = strlen(text);
    if (*used + length >= size) return 0;
    memcpy(buffer + *used, text, length);
    *used += length;
    buffer[*used] = '\0';
    return 1;
}

static inline int nx_body_append_long_long(char *buffer, size_t size,
                                           size_t *used, long long value) {
    char number[32];
    snprintf(number, sizeof number, "%lld", value);
    return nx_body_append(buffer, size, used, number);
}

/* Serialize as one JSON object. Unknown numbers are null; the level
 * digit is never converted to a percentage (battery_percent is null),
 * and the raw capacity integer carries no unit claim. Returns the
 * string length, or -1 when the buffer is too small. */
static inline int nx_body_status_json(const struct nx_body_status *status,
                                      char *buffer, size_t size) {
    if (!status || !buffer || !size) return -1;
    size_t used = 0;
    buffer[0] = '\0';
    int ok = nx_body_append(buffer, size, &used, "{\"shutter_count\":");
    ok = ok && ((status->valid_mask & NX_BODY_VALID_SHUTTER_COUNT)
                    ? nx_body_append_long_long(buffer, size, &used,
                                               status->shutter_count)
                    : nx_body_append(buffer, size, &used, "null"));
    ok = ok && nx_body_append(buffer, size, &used,
                              ",\"capture_release_count\":");
    ok = ok && ((status->valid_mask & NX_BODY_VALID_CAPTURE_RELEASE_COUNT)
                    ? nx_body_append_long_long(
                          buffer, size, &used, status->capture_release_count)
                    : nx_body_append(buffer, size, &used, "null"));
    ok = ok && nx_body_append(buffer, size, &used, ",\"battery_level\":");
    ok = ok && ((status->valid_mask & NX_BODY_VALID_BATTERY_LEVEL)
                    ? nx_body_append_long_long(buffer, size, &used,
                                               status->battery_level)
                    : nx_body_append(buffer, size, &used, "null"));
    ok = ok && nx_body_append(buffer, size, &used,
                              ",\"battery_percent\":null");
    ok = ok && nx_body_append(buffer, size, &used, ",\"battery_charging\":");
    if (status->valid_mask & NX_BODY_VALID_BATTERY_CHARGING) {
        ok = ok && nx_body_append(buffer, size, &used,
                                  status->battery_charging ? "true" : "false");
    } else {
        ok = ok && nx_body_append(buffer, size, &used, "null");
    }
    ok = ok && nx_body_append(buffer, size, &used,
                              ",\"battery_capacity_raw\":");
    ok = ok && ((status->valid_mask & NX_BODY_VALID_BATTERY_CAPACITY_RAW)
                    ? nx_body_append_long_long(
                          buffer, size, &used, status->battery_capacity_raw)
                    : nx_body_append(buffer, size, &used, "null"));
    ok = ok && nx_body_append(buffer, size, &used,
                              ",\"battery_capacity_raw_unit\":\"unknown\""
                              ",\"temperature_c\":");
    ok = ok && ((status->valid_mask & NX_BODY_VALID_TEMPERATURE)
                    ? nx_body_append_long_long(buffer, size, &used,
                                               status->temperature_c)
                    : nx_body_append(buffer, size, &used, "null"));
    ok = ok && nx_body_append(buffer, size, &used, ",\"dsp_temperature_c\":");
    ok = ok && ((status->valid_mask & NX_BODY_VALID_DSP_TEMPERATURE)
                    ? nx_body_append_long_long(buffer, size, &used,
                                               status->dsp_temperature_c)
                    : nx_body_append(buffer, size, &used, "null"));
    ok = ok && nx_body_append(buffer, size, &used, ",\"voltage_mv\":");
    ok = ok && ((status->valid_mask & NX_BODY_VALID_VOLTAGE)
                    ? nx_body_append_long_long(buffer, size, &used,
                                               status->voltage_mv)
                    : nx_body_append(buffer, size, &used, "null"));
    ok = ok && nx_body_append(buffer, size, &used, "}");
    return ok ? (int)used : -1;
}

#endif
