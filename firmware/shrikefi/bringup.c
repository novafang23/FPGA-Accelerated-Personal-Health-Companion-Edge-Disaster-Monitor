#include "bringup.h"
#include <stdarg.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

typedef struct {
    uint8_t     addr;
    const char *name;
    const char *conn;
} i2c_req_t;

static void append_fmt(char *buf, size_t cap, size_t *used, const char *fmt, ...)
    __attribute__((format(printf, 4, 5)));

static void append_fmt(char *buf, size_t cap, size_t *used, const char *fmt, ...)
{
    if (*used >= cap) return;
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf + *used, cap - *used, fmt, ap);
    va_end(ap);
    if (n > 0) {
        size_t adv = (size_t)n;
        *used += (adv < cap - *used) ? adv : (cap - *used - 1u);
    }
}

void bringup_evaluate(const bringup_inputs_t *in, bringup_result_t *out)
{
    static const i2c_req_t required_i2c[] = {
        { 0x3Cu, "SSD1306",  "J5" },
        { 0x57u, "MAX30102", "J2" },
        { 0x68u, "MPU6050",  "J7" },
        { 0x76u, "BME280",   "J6" },
    };

    if (!out) return;
    memset(out, 0, sizeof(*out));

    if (!in) {
        snprintf(out->report, sizeof(out->report), "SELFTEST FAIL null inputs");
        return;
    }

    bool ok = true;
    for (size_t i = 0; i < sizeof(required_i2c) / sizeof(required_i2c[0]); i++) {
        if (!in->i2c_present[required_i2c[i].addr]) {
            ok = false;
        }
    }
    const bool pms_ok  = (in->pms_frames >= 1u);
    const bool gnss_ok = (in->nmea_sentences >= 1u);
    const bool sos_ok  = (in->sos_idle_high && in->sos_seen_low);
    if (!pms_ok || !gnss_ok || !sos_ok) {
        ok = false;
    }

    out->pass = ok;
    size_t used = 0u;
    const size_t cap = sizeof(out->report);

    append_fmt(out->report, cap, &used, "SELFTEST %s |", ok ? "PASS" : "FAIL");
    for (size_t i = 0; i < sizeof(required_i2c) / sizeof(required_i2c[0]); i++) {
        const i2c_req_t *d = &required_i2c[i];
        append_fmt(out->report, cap, &used, " %s(0x%02X/%s)=%s",
                   d->name, (unsigned)d->addr, d->conn,
                   in->i2c_present[d->addr] ? "OK" : "FAIL");
    }
    append_fmt(out->report, cap, &used, " TMP117(0x48/J2)=%s",
               in->i2c_present[0x48u] ? "OK" : "ABSENT");
    append_fmt(out->report, cap, &used, " PMS5003(J3)=%s(%lu)",
               pms_ok ? "OK" : "FAIL", (unsigned long)in->pms_frames);
    append_fmt(out->report, cap, &used, " GNSS(J4)=%s(%lu)",
               gnss_ok ? "OK" : "FAIL", (unsigned long)in->nmea_sentences);
    append_fmt(out->report, cap, &used, " SOS(SW1)=%s",
               sos_ok ? "OK" : "FAIL");
}
