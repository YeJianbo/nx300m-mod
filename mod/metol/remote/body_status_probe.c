/* Standalone NX300M body-status diagnostic (read-only).
 *
 * Samples the same sources as body_status.h. Battery fields are plain
 * bounded file reads. The two preference counters are read by running
 * the stock prefman binary (`prefman get <group> <offset> l`) and
 * parsing its `value = <n> (0x...)` line; stock prefman can print a
 * value of 0 while reporting a shared-memory failure and still exit
 * 0, so any failure string in the combined output, a missing value
 * line, or a nonzero exit makes that counter unknown. This binary
 * never sets or saves preferences.
 *
 * Usage:
 *   body_status_probe [--json] [--panel] [--no-prefman] [--prefman PATH]
 *                     [--capacity PATH] [--charger PATH]
 *                     [--capacity-raw PATH] [--voltage-now PATH]
 *                     [--temperature] [--thermister PATH]
 * --panel is the in-camera panel contract (panel-actions.sh body-status):
 * one `key=value` line per field, the literal `unknown` for an unread
 * field (never 0, never a fabricated percent or millivolt), and
 * temperature fields stay unknown unless --temperature was given, so
 * merely opening the panel never touches the thermister device.
 * Defaults are the stock camera paths (/usr/bin/prefman and the
 * paths in body_status.h). Unknown values print as "unknown" (text)
 * or null (JSON); battery_level is the Capacity digit, not percent.
 * Temperature is read from /dev/drime4-thermister only with the
 * explicit --temperature flag (one 80-byte read, stock formula);
 * without it the temperature fields stay unknown. Voltage is read
 * from the standard voltage_now path (microvolts per the Linux
 * power_supply ABI, accepted only in a strict 1.0-6.0 V window);
 * the stock 1.15 kernel creates no such file, so voltage prints
 * unknown there (see body_status.h).
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include "body_status.h"

static const char *body_prefman_path(void) {
    return getenv("NX_PREFMAN") && *getenv("NX_PREFMAN")
               ? getenv("NX_PREFMAN") : "/usr/bin/prefman";
}

static int body_output_failed(const char *output) {
    /* Same rejection rule as runtime/bootstrap_preferences.sh. */
    return strcasestr(output, "failed") || strstr(output, "Semaphore open Fail") ||
           strstr(output, "pref_get_shm");
}

static long body_prefman_reader(int group, unsigned int offset, int *ok,
                                void *context) {
    char group_text[16], offset_text[32];
    const char *prefman = (const char *)context;
    snprintf(group_text, sizeof group_text, "%d", group);
    snprintf(offset_text, sizeof offset_text, "0x%x", offset);
    int pipefd[2];
    if (pipe(pipefd)) return 0;
    pid_t child = fork();
    if (child < 0) { close(pipefd[0]); close(pipefd[1]); return 0; }
    if (!child) {
        close(pipefd[0]);
        dup2(pipefd[1], STDOUT_FILENO);
        dup2(pipefd[1], STDERR_FILENO);
        close(pipefd[1]);
        execl(prefman, prefman, "get", group_text, offset_text, "l",
              (char *)NULL);
        _exit(127);
    }
    close(pipefd[1]);
    char output[4096];
    size_t used = 0;
    ssize_t got;
    while ((got = read(pipefd[0], output + used,
                       sizeof output - 1 - used)) > 0) {
        used += (size_t)got;
        if (used >= sizeof output - 1) break;
    }
    close(pipefd[0]);
    output[used] = '\0';
    int status = 0;
    while (waitpid(child, &status, 0) < 0 && errno == EINTR) {}
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) return 0;
    if (body_output_failed(output)) return 0;
    const char *line = strstr(output, "value = ");
    if (!line) return 0;
    char *end = NULL;
    errno = 0;
    long value = strtol(line + strlen("value = "), &end, 10);
    if (errno || end == line + strlen("value = ")) return 0;
    *ok = 1;
    return value;
}

static void body_print_panel_value(const char *key, long long value,
                                   int known) {
    if (known) printf("%s=%lld\n", key, value);
    else printf("%s=unknown\n", key);
}
static void body_print_panel(const struct nx_body_status *status) {
    body_print_panel_value("shutter_count", status->shutter_count,
                           (status->valid_mask & NX_BODY_VALID_SHUTTER_COUNT) != 0);
    body_print_panel_value("capture_release_count",
                           status->capture_release_count,
                           (status->valid_mask & NX_BODY_VALID_CAPTURE_RELEASE_COUNT) != 0);
    body_print_panel_value("battery_level", status->battery_level,
                           (status->valid_mask & NX_BODY_VALID_BATTERY_LEVEL) != 0);
    if (status->valid_mask & NX_BODY_VALID_BATTERY_CHARGING)
        printf("battery_charging=%s\n", status->battery_charging ? "true" : "false");
    else printf("battery_charging=unknown\n");
    body_print_panel_value("battery_capacity_raw",
                           status->battery_capacity_raw,
                           (status->valid_mask & NX_BODY_VALID_BATTERY_CAPACITY_RAW) != 0);
    body_print_panel_value("temperature_c", status->temperature_c,
                           (status->valid_mask & NX_BODY_VALID_TEMPERATURE) != 0);
    body_print_panel_value("dsp_temperature_c", status->dsp_temperature_c,
                           (status->valid_mask & NX_BODY_VALID_DSP_TEMPERATURE) != 0);
    body_print_panel_value("voltage_mv", status->voltage_mv,
                           (status->valid_mask & NX_BODY_VALID_VOLTAGE) != 0);
}
static void body_print_text(const struct nx_body_status *status) {
    printf("shutter_count (SYSRWPREF_SHUTTER_COUNT, system_rw 0x08): ");
    if (status->valid_mask & NX_BODY_VALID_SHUTTER_COUNT)
        printf("%lld\n", status->shutter_count);
    else printf("unknown\n");
    printf("capture_release_count (APPPREF_UI_CAPTURE_RELEASE_COUNT, "
           "application 0x318): ");
    if (status->valid_mask & NX_BODY_VALID_CAPTURE_RELEASE_COUNT)
        printf("%lld\n", status->capture_release_count);
    else printf("unknown\n");
    printf("battery_level (Capacity digit, not percent): ");
    if (status->valid_mask & NX_BODY_VALID_BATTERY_LEVEL)
        printf("%d\n", status->battery_level);
    else printf("unknown\n");
    printf("battery_charging: ");
    if (status->valid_mask & NX_BODY_VALID_BATTERY_CHARGING)
        printf("%s\n", status->battery_charging ? "true" : "false");
    else printf("unknown\n");
    printf("battery_capacity_raw (power_supply capacity, unit unknown): ");
    if (status->valid_mask & NX_BODY_VALID_BATTERY_CAPACITY_RAW)
        printf("%lld\n", status->battery_capacity_raw);
    else printf("unknown\n");
    printf("temperature_c (sensor, whole degC, stock formula): ");
    if (status->valid_mask & NX_BODY_VALID_TEMPERATURE)
        printf("%ld\n", status->temperature_c);
    else printf("unknown\n");
    printf("dsp_temperature_c (DSP die, not shell temperature): ");
    if (status->valid_mask & NX_BODY_VALID_DSP_TEMPERATURE)
        printf("%ld\n", status->dsp_temperature_c);
    else printf("unknown\n");
    printf("voltage_mv (voltage_now uV/1000, strict window): ");
    if (status->valid_mask & NX_BODY_VALID_VOLTAGE)
        printf("%ld\n", status->voltage_mv);
    else printf("unknown\n");
}

int main(int argc, char **argv) {
    const char *capacity_path = NULL, *charger_path = NULL,
               *capacity_raw_path = NULL, *voltage_now_path = NULL,
               *prefman = NULL, *thermister_path = NULL;
    int use_json = 0, use_panel = 0, use_prefman = 1, use_temperature = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--json")) use_json = 1;
        else if (!strcmp(argv[i], "--panel")) use_panel = 1;
        else if (!strcmp(argv[i], "--no-prefman")) use_prefman = 0;
        else if (!strcmp(argv[i], "--temperature")) use_temperature = 1;
        else if (!strcmp(argv[i], "--help") || !strcmp(argv[i], "-h")) {
            printf("usage: %s [--json] [--panel] [--no-prefman] [--prefman PATH] "
                   "[--capacity PATH] [--charger PATH] "
                   "[--capacity-raw PATH] [--voltage-now PATH] "
                   "[--temperature] "
                   "[--thermister PATH]\n", argv[0]);
            return 0;
        } else if (!strcmp(argv[i], "--prefman") && i + 1 < argc)
            prefman = argv[++i];
        else if (!strcmp(argv[i], "--capacity") && i + 1 < argc)
            capacity_path = argv[++i];
        else if (!strcmp(argv[i], "--charger") && i + 1 < argc)
            charger_path = argv[++i];
        else if (!strcmp(argv[i], "--capacity-raw") && i + 1 < argc)
            capacity_raw_path = argv[++i];
        else if (!strcmp(argv[i], "--voltage-now") && i + 1 < argc)
            voltage_now_path = argv[++i];
        else if (!strcmp(argv[i], "--thermister") && i + 1 < argc)
            thermister_path = argv[++i];
        else {
            fprintf(stderr, "unknown or incomplete argument: %s\n", argv[i]);
            return 2;
        }
    }
    struct nx_body_status status;
    nx_body_sample(&status,
                   use_prefman ? body_prefman_reader : NULL,
                   (void *)(prefman ? prefman : body_prefman_path()),
                   capacity_path, charger_path, capacity_raw_path);
    nx_body_sample_voltage_now(&status, voltage_now_path);
    if (use_temperature)
        nx_body_sample_temperature(&status, thermister_path);
    if (use_json) {
        char json[512];
        int length = nx_body_status_json(&status, json, sizeof json);
        if (length < 0) { fprintf(stderr, "json buffer too small\n"); return 1; }
        printf("%s\n", json);
    } else if (use_panel) {
        body_print_panel(&status);
    } else {
        body_print_text(&status);
    }
    return 0;
}
