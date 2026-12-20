/* Host fixture test for body_status.h. Exits nonzero on the first
 * failed check and prints one PASS line per group otherwise. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "body_status.h"

static int failures;
#define CHECK(name, condition)                                                     \
    do {                                                                           \
        if (!(condition)) {                                                        \
            printf("FAIL %s (line %d)\n", name, __LINE__);                         \
            failures++;                                                            \
        }                                                                          \
    } while (0)

/* Fake preference reader: group 3 succeeds, group 1 fails exactly the
 * way stock pref_get_long() can (returns 0, *ok stays 0). */
static long fake_pref_reader(int group, unsigned int offset, int *ok,
                             void *context) {
    (void)context;
    if (group == NX_BODY_PREF_GROUP_SYSTEM_RW &&
        offset == NX_BODY_SHUTTER_COUNT_OFFSET) {
        *ok = 1;
        return 12345;
    }
    return 0;
}

static long negative_pref_reader(int group, unsigned int offset, int *ok,
                                 void *context) {
    (void)group; (void)offset; (void)context;
    *ok = 1;
    return -7;
}

static void put_u32le(unsigned char *p, unsigned long value) {
    p[0] = (unsigned char)value;
    p[1] = (unsigned char)(value >> 8);
    p[2] = (unsigned char)(value >> 16);
    p[3] = (unsigned char)(value >> 24);
}

static void make_thermister(unsigned char buffer[80],
                            const unsigned long sensor[10],
                            const unsigned long dsp[10]) {
    memset(buffer, 0, 80);
    for (int i = 0; i < 10; i++) {
        put_u32le(buffer + i * 4, sensor[i]);
        put_u32le(buffer + 40 + i * 4, dsp[i]);
    }
}

static int write_file(const char *path, const void *data, size_t count) {
    FILE *file = fopen(path, "wb");
    if (!file) return 0;
    int ok = fwrite(data, 1, count, file) == count;
    return ok && !fclose(file);
}

int main(void) {
    /* Capacity digit: exactly the 17-byte KDB record shape. */
    unsigned char capacity[17];
    memcpy(capacity, "RG002\n41\n<DATA>\n", 16);
    capacity[16] = '4';
    CHECK("capacity_digit_ok", nx_body_parse_capacity_digit(capacity, 17) == 4);
    capacity[16] = 'x';
    CHECK("capacity_digit_bad_byte",
          nx_body_parse_capacity_digit(capacity, 17) == -1);
    unsigned char seed[18];
    memcpy(seed, "RG002\n41\n<DATA>\n-1", 18);
    CHECK("capacity_seed_unknown",
          nx_body_parse_capacity_digit(seed, 18) == -1);
    CHECK("capacity_short_unknown",
          nx_body_parse_capacity_digit(capacity, 16) == -1);

    /* Sysfs single digit (charger). */
    CHECK("charger_one",
          nx_body_parse_single_digit((const unsigned char *)"1\n", 2) == 1);
    CHECK("charger_zero",
          nx_body_parse_single_digit((const unsigned char *)"0\n", 2) == 0);
    CHECK("charger_two_digits",
          nx_body_parse_single_digit((const unsigned char *)"10\n", 3) == -1);
    CHECK("charger_empty",
          nx_body_parse_single_digit((const unsigned char *)"", 0) == -1);

    /* Raw capacity integer (unitless power_supply value). */
    long long raw = -1;
    CHECK("raw_ok", nx_body_parse_long_long((const unsigned char *)"1330\n", 5, &raw) && raw == 1330);
    CHECK("raw_junk", !nx_body_parse_long_long((const unsigned char *)"1330x", 5, &raw));
    CHECK("raw_empty", !nx_body_parse_long_long((const unsigned char *)" \n", 2, &raw));
    CHECK("raw_overflow",
          !nx_body_parse_long_long((const unsigned char *)"99999999999999999999999", 23, &raw));

    /* Thermister formula: mean 1940 -> >>2 485 -> (157450-132405)/1000 = 25.
     * DSP mean 1800 -> >>2 450 -> (157450-122850)/1000 = 34. */
    unsigned char therm[80];
    unsigned long sensor[10], dsp[10];
    for (int i = 0; i < 10; i++) { sensor[i] = 1940; dsp[i] = 1800; }
    make_thermister(therm, sensor, dsp);
    long sensor_c = -1, dsp_c = -1;
    unsigned int valid = nx_body_parse_thermister(therm, 80, &sensor_c, &dsp_c);
    CHECK("therm_sensor_25c", (valid & NX_BODY_VALID_TEMPERATURE) && sensor_c == 25);
    CHECK("therm_dsp_34c", (valid & NX_BODY_VALID_DSP_TEMPERATURE) && dsp_c == 34);
    /* A zero entry is skipped; all-zero group is unknown, never 157. */
    memset(sensor, 0, sizeof sensor);
    sensor[3] = 1940;
    make_thermister(therm, sensor, dsp);
    valid = nx_body_parse_thermister(therm, 80, &sensor_c, &dsp_c);
    CHECK("therm_sparse_same_mean",
          (valid & NX_BODY_VALID_TEMPERATURE) && sensor_c == 25);
    memset(sensor, 0, sizeof sensor);
    make_thermister(therm, sensor, dsp);
    valid = nx_body_parse_thermister(therm, 80, &sensor_c, &dsp_c);
    CHECK("therm_all_zero_unknown",
          !(valid & NX_BODY_VALID_TEMPERATURE) &&
          (valid & NX_BODY_VALID_DSP_TEMPERATURE));
    CHECK("therm_short_read",
          nx_body_parse_thermister(therm, 79, &sensor_c, &dsp_c) == 0);
    for (int i = 0; i < 10; i++) sensor[i] = 4000; /* >>2 1000 -> numerator < 0 */
    make_thermister(therm, sensor, dsp);
    valid = nx_body_parse_thermister(therm, 80, &sensor_c, &dsp_c);
    CHECK("therm_out_of_domain_unknown",
          !(valid & NX_BODY_VALID_TEMPERATURE) &&
          (valid & NX_BODY_VALID_DSP_TEMPERATURE));

    /* Full sample against fixture files plus the fake pref reader. */
    char capacity_path[] = "/tmp/nx-body-capacity-XXXXXX";
    char charger_path[] = "/tmp/nx-body-charger-XXXXXX";
    char raw_path[] = "/tmp/nx-body-raw-XXXXXX";
    char therm_path[] = "/tmp/nx-body-therm-XXXXXX";
    char voltage_path[] = "/tmp/nx-body-voltage-XXXXXX";
    int fds[5];
    fds[0] = mkstemp(capacity_path); fds[1] = mkstemp(charger_path);
    fds[2] = mkstemp(raw_path); fds[3] = mkstemp(therm_path);
    fds[4] = mkstemp(voltage_path);
    for (int i = 0; i < 5; i++) if (fds[i] >= 0) close(fds[i]);
    memcpy(capacity, "RG002\n41\n<DATA>\n", 16);
    capacity[16] = '4';
    for (int i = 0; i < 10; i++) { sensor[i] = 1940; dsp[i] = 1800; }
    make_thermister(therm, sensor, dsp);
    int fixture_ok = write_file(capacity_path, capacity, 17) &&
                     write_file(charger_path, "1\n", 2) &&
                     write_file(raw_path, "1330\n", 5) &&
                     write_file(therm_path, therm, 80) &&
                     write_file(voltage_path, "3700000\n", 8);
    CHECK("fixture_files", fixture_ok);

    struct nx_body_status status;
    nx_body_sample(&status, fake_pref_reader, NULL,
                   capacity_path, charger_path, raw_path);
    CHECK("sample_shutter_sysrw", status.shutter_count == 12345 &&
          (status.valid_mask & NX_BODY_VALID_SHUTTER_COUNT));
    /* The failing reader returned 0: that must stay unknown, not 0. */
    CHECK("sample_release_unknown_not_zero",
          status.capture_release_count == -1 &&
          !(status.valid_mask & NX_BODY_VALID_CAPTURE_RELEASE_COUNT));
    CHECK("sample_level_digit", status.battery_level == 4 &&
          (status.valid_mask & NX_BODY_VALID_BATTERY_LEVEL));
    CHECK("sample_charging", status.battery_charging == 1 &&
          (status.valid_mask & NX_BODY_VALID_BATTERY_CHARGING));
    CHECK("sample_capacity_raw", status.battery_capacity_raw == 1330 &&
          (status.valid_mask & NX_BODY_VALID_BATTERY_CAPACITY_RAW));
    /* Default sample never touches temperature/voltage. */
    CHECK("sample_temp_voltage_unknown",
          status.temperature_c == -1 && status.voltage_mv == -1 &&
          !(status.valid_mask & (NX_BODY_VALID_TEMPERATURE |
                                 NX_BODY_VALID_VOLTAGE |
                                 NX_BODY_VALID_DSP_TEMPERATURE)));

    nx_body_sample_temperature(&status, therm_path);
    CHECK("sample_temperature_explicit",
          status.temperature_c == 25 && status.dsp_temperature_c == 34 &&
          (status.valid_mask & NX_BODY_VALID_TEMPERATURE) &&
          (status.valid_mask & NX_BODY_VALID_DSP_TEMPERATURE));
    /* Other fields survive the temperature call. */
    CHECK("sample_temperature_keeps_battery",
          status.battery_level == 4 && status.shutter_count == 12345);

    /* voltage_now: ABI microvolts, accepted only in 1.0-6.0 V. */
    nx_body_sample_voltage_now(&status, voltage_path);
    CHECK("voltage_uv_to_mv",
          status.voltage_mv == 3700 &&
          (status.valid_mask & NX_BODY_VALID_VOLTAGE));
    CHECK("voltage_keeps_battery",
          status.battery_level == 4 && status.shutter_count == 12345 &&
          status.temperature_c == 25);
    CHECK("voltage_truncates_sub_mv",
          write_file(voltage_path, "3700400\n", 8) &&
          (nx_body_sample_voltage_now(&status, voltage_path), 1) &&
          status.voltage_mv == 3700);
    /* Millivolt-scale or absurd values are not microvolts: unknown. */
    CHECK("voltage_mv_scale_unknown",
          write_file(voltage_path, "3700\n", 5) &&
          (nx_body_sample_voltage_now(&status, voltage_path), 1) &&
          status.voltage_mv == -1 &&
          !(status.valid_mask & NX_BODY_VALID_VOLTAGE));
    CHECK("voltage_absurd_unknown",
          write_file(voltage_path, "999999999\n", 10) &&
          (nx_body_sample_voltage_now(&status, voltage_path), 1) &&
          status.voltage_mv == -1 &&
          !(status.valid_mask & NX_BODY_VALID_VOLTAGE));
    CHECK("voltage_junk_unknown",
          write_file(voltage_path, "junk\n", 5) &&
          (nx_body_sample_voltage_now(&status, voltage_path), 1) &&
          status.voltage_mv == -1);
    nx_body_sample_voltage_now(&status, "/nonexistent/nx-voltage");
    CHECK("voltage_missing_unknown", status.voltage_mv == -1 &&
          !(status.valid_mask & NX_BODY_VALID_VOLTAGE));
    CHECK("voltage_fixture_restore",
          write_file(voltage_path, "3700000\n", 8));

    /* Missing sources and a NULL reader stay unknown. */
    nx_body_sample(&status, NULL, NULL,
                   "/nonexistent/nx-capacity", "/nonexistent/nx-charger",
                   "/nonexistent/nx-raw");
    CHECK("sample_missing_all_unknown", status.valid_mask == 0 &&
          status.shutter_count == -1 && status.battery_level == -1);

    /* A reader claiming success with a negative count is unknown. */
    nx_body_sample(&status, negative_pref_reader, NULL,
                   capacity_path, charger_path, raw_path);
    CHECK("sample_negative_counter_unknown",
          !(status.valid_mask & NX_BODY_VALID_SHUTTER_COUNT) &&
          !(status.valid_mask & NX_BODY_VALID_CAPTURE_RELEASE_COUNT) &&
          (status.valid_mask & NX_BODY_VALID_BATTERY_LEVEL));

    /* JSON: known values numeric, unknown null, level never percent. */
    nx_body_sample(&status, fake_pref_reader, NULL,
                   capacity_path, charger_path, raw_path);
    nx_body_sample_temperature(&status, therm_path);
    char json[512];
    int length = nx_body_status_json(&status, json, sizeof json);
    CHECK("json_ok", length > 0 && (size_t)length == strlen(json));
    CHECK("json_shutter", strstr(json, "\"shutter_count\":12345") != NULL);
    CHECK("json_release_null",
          strstr(json, "\"capture_release_count\":null") != NULL);
    CHECK("json_level_not_percent",
          strstr(json, "\"battery_level\":4") != NULL &&
          strstr(json, "\"battery_percent\":null") != NULL);
    CHECK("json_charging_true",
          strstr(json, "\"battery_charging\":true") != NULL);
    CHECK("json_capacity_raw_unit_unknown",
          strstr(json, "\"battery_capacity_raw\":1330") != NULL &&
          strstr(json, "\"battery_capacity_raw_unit\":\"unknown\"") != NULL);
    CHECK("json_temperatures",
          strstr(json, "\"temperature_c\":25") != NULL &&
          strstr(json, "\"dsp_temperature_c\":34") != NULL);
    CHECK("json_voltage_null_before_sample",
          strstr(json, "\"voltage_mv\":null") != NULL);
    nx_body_sample_voltage_now(&status, voltage_path);
    length = nx_body_status_json(&status, json, sizeof json);
    CHECK("json_voltage_mv",
          length > 0 && strstr(json, "\"voltage_mv\":3700") != NULL);
    char tiny[8];
    CHECK("json_truncation", nx_body_status_json(&status, tiny, sizeof tiny) == -1);

    unlink(capacity_path); unlink(charger_path);
    unlink(raw_path); unlink(therm_path); unlink(voltage_path);
    if (failures) {
        printf("RESULT FAIL failures=%d\n", failures);
        return 1;
    }
    printf("RESULT PASS\n");
    return 0;
}
