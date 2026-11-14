#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "bringup.h"

static bringup_inputs_t make_good_inputs(void)
{
    bringup_inputs_t in;
    memset(&in, 0, sizeof(in));
    in.i2c_present[0x3C] = true; /* SSD1306 (J5) */
    in.i2c_present[0x48] = true; /* TMP117 optional (J2) */
    in.i2c_present[0x57] = true; /* MAX30102 (J2) */
    in.i2c_present[0x68] = true; /* MPU6050 (J7) */
    in.i2c_present[0x76] = true; /* BME280 (J6) */
    in.pms_frames        = 3u;
    in.nmea_sentences    = 5u;
    in.sos_idle_high     = true;
    in.sos_seen_low      = true;
    return in;
}

static void test_all_present_passes(void)
{
    bringup_inputs_t in = make_good_inputs();
    bringup_result_t res;
    bringup_evaluate(&in, &res);

    assert(res.pass);
    assert(strstr(res.report, "PASS") != NULL);
    assert(strstr(res.report, "ABSENT") == NULL);
}

static void test_missing_device_fails(void)
{
    const uint8_t required[] = { 0x3C, 0x57, 0x68, 0x76 };
    for (size_t i = 0; i < sizeof(required); i++) {
        bringup_inputs_t in = make_good_inputs();
        in.i2c_present[required[i]] = false;

        bringup_result_t res;
        bringup_evaluate(&in, &res);
        assert(!res.pass);
        assert(strstr(res.report, "FAIL") != NULL);
    }

    /* Missing PMS5003 frames or SOS transition must also fail. */
    bringup_inputs_t no_pms = make_good_inputs();
    no_pms.pms_frames = 0u;
    bringup_result_t res_pms;
    bringup_evaluate(&no_pms, &res_pms);
    assert(!res_pms.pass);

    bringup_inputs_t no_sos = make_good_inputs();
    no_sos.sos_seen_low = false;
    bringup_result_t res_sos;
    bringup_evaluate(&no_sos, &res_sos);
    assert(!res_sos.pass);
}

static void test_tmp117_absent_is_reported_not_failed(void)
{
    bringup_inputs_t in = make_good_inputs();
    in.i2c_present[0x48] = false;

    bringup_result_t res;
    bringup_evaluate(&in, &res);
    assert(res.pass);
    assert(strstr(res.report, "TMP117") != NULL);
    assert(strstr(res.report, "ABSENT") != NULL);
}

static void test_no_gps_fails(void)
{
    bringup_inputs_t in = make_good_inputs();
    in.nmea_sentences = 0u;

    bringup_result_t res;
    bringup_evaluate(&in, &res);
    assert(!res.pass);
    assert(strstr(res.report, "FAIL") != NULL);
}

int main(void)
{
    test_all_present_passes();
    test_missing_device_fails();
    test_tmp117_absent_is_reported_not_failed();
    test_no_gps_fails();
    printf("[test_bringup] 4/4 tests passed\n");
    return 0;
}
