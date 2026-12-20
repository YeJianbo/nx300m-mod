/* Wireless system clock setting (T04), pure helpers only.
 *
 * The phone sends an absolute UTC instant plus its own UTC offset:
 *   {"epochSeconds":<integer UTC seconds>,"utcOffsetMinutes":<integer>}
 * The camera must end up *displaying* the phone's wall time. The camera's
 * configured zone (stock /etc/localtime) is not assumed here -- NX500
 * evidence says KST, NX300M stock evidence says UTC -- so the conversion is:
 *   wall fields = gmtime(epochSeconds + utcOffsetMinutes*60)
 *   target      = mktime(wall fields with tm_isdst=-1)   (camera zone reads it)
 *   verify      = localtime(target) fields == wall fields
 * The HTTP handler in remote.c applies target with settimeofday() (no shell)
 * and reads the clock back. Nothing here calls a setter, so host tests can
 * exercise parse+compute under any TZ without touching a real clock.
 *
 * Ranges are bounded by the camera's 32-bit time_t: epochSeconds must lie in
 * 2000-01-01T00:00:00Z .. 2038-01-19T03:14:07Z and the offset within the
 * real-world -12:00..+14:00 span. A wall time that does not exist in the
 * camera zone (a DST gap) fails verification instead of being normalised. */
#ifndef NX300M_SYSTEM_TIME_H
#define NX300M_SYSTEM_TIME_H
#include <limits.h>
#include <time.h>
#include "wire_json.h"

#define NX_SYSTEM_TIME_EPOCH_MIN 946684800LL
#define NX_SYSTEM_TIME_EPOCH_MAX 2147483647LL
#define NX_SYSTEM_TIME_OFFSET_MIN (-720LL)
#define NX_SYSTEM_TIME_OFFSET_MAX 840LL
enum nx_system_time_parse_code {
    NX_SYSTEM_TIME_PARSE_OK=0,NX_SYSTEM_TIME_PARSE_BODY,NX_SYSTEM_TIME_PARSE_RANGE
};
struct nx_system_time_request { long long epoch_seconds,utc_offset_minutes; };

static int nx_system_time_parse(const char *body,size_t len,struct nx_system_time_request *out) {
    memset(out,0,sizeof *out);
    if (!body || len<2 || len>4096) return NX_SYSTEM_TIME_PARSE_BODY;
    struct jw_cursor c={body,body+len};
    unsigned seen=0;int code=NX_SYSTEM_TIME_PARSE_BODY;
    if (!jw_expect(&c,'{')) return code;
    jw_space(&c);
    if (c.p<c.end && *c.p=='}') return NX_SYSTEM_TIME_PARSE_BODY;
    for (;;) {
        char *key=NULL;size_t key_len=0;
        if (!jw_string(&c,&key,&key_len)) goto done;
        int field=!strcmp(key,"epochSeconds")?0:!strcmp(key,"utcOffsetMinutes")?1:-1;
        if (field<0 || !jw_expect(&c,':')) { free(key);goto done; }
        free(key);
        long long value=0;
        unsigned bit=field==0?1U:2U;
        if ((seen&bit) || !jw_integer(&c,&value)) goto done;
        if (field==0) out->epoch_seconds=value;else out->utc_offset_minutes=value;
        seen|=bit;
        jw_space(&c);
        if (c.p<c.end && *c.p=='}') { c.p++;break; }
        if (!jw_expect(&c,',')) goto done;
    }
    if (seen!=3U || !jw_at_end(&c)) goto done;
    if (out->epoch_seconds<NX_SYSTEM_TIME_EPOCH_MIN || out->epoch_seconds>NX_SYSTEM_TIME_EPOCH_MAX ||
        out->utc_offset_minutes<NX_SYSTEM_TIME_OFFSET_MIN || out->utc_offset_minutes>NX_SYSTEM_TIME_OFFSET_MAX)
        return NX_SYSTEM_TIME_PARSE_RANGE;
    return NX_SYSTEM_TIME_PARSE_OK;
done:
    return code;
}
static int nx_system_time_fields_equal(const struct tm *a,const struct tm *b) {
    return a->tm_year==b->tm_year && a->tm_mon==b->tm_mon && a->tm_mday==b->tm_mday &&
        a->tm_hour==b->tm_hour && a->tm_min==b->tm_min && a->tm_sec==b->tm_sec;
}
/* Returns 0 and fills wall/target on success. */
static int nx_system_time_compute(long long epoch_seconds,long long utc_offset_minutes,
                                  struct tm *wall,time_t *target) {
    long long wall_epoch=epoch_seconds+utc_offset_minutes*60LL;
    if (wall_epoch<0) return -1;
    time_t wt=(time_t)wall_epoch;
    if ((long long)wt!=wall_epoch) return -1;   /* wraps a 32-bit time_t */
    struct tm fields;
    if (!gmtime_r(&wt,&fields)) return -1;
    /* mktime rewrites the struct in place (normalising a DST gap to the
     * next valid wall time); keep the requested fields aside and compare
     * the read-back against those, never against the normalised copy. */
    struct tm as_local=fields;as_local.tm_isdst=-1;
    tzset();
    time_t converted=mktime(&as_local);
    if (converted==(time_t)-1) return -1;
    struct tm local;
    if (!localtime_r(&converted,&local)) return -1;
    if (!nx_system_time_fields_equal(&fields,&local)) return -1;
    *wall=fields;*target=converted;return 0;
}
static void nx_system_time_format_wall(const struct tm *fields,char *out,size_t cap) {
    snprintf(out,cap,"%04d-%02d-%02d %02d:%02d:%02d",fields->tm_year+1900,fields->tm_mon+1,
             fields->tm_mday,fields->tm_hour,fields->tm_min,fields->tm_sec);
}
#endif
