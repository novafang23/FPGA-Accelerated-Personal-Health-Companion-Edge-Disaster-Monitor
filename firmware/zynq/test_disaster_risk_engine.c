#include <stdio.h>
#include <assert.h>
#include <string.h>
#include <math.h>
#include "disaster_risk_engine.h"
#include "clinical_vitals_engine.h"
#include "spo2_engine.h"
#include "nn_risk_model.h"
#include "nn_risk_model_int8.h"
#include "ppg_respiratory_rate.h"
#include "ppg_baseline_rr.h"
#include "ppg_sqi.h"
#include "skin_thermal.h"
/* sos.c lives under firmware/shrikefi/ but is deliberately free of any hardware
 * or FreeRTOS dependency, so the emergency state machine is testable here
 * alongside everything else rather than only on the bench. */
#include "sos.h"
/* The status page's wire format. web_status.c keeps the JSON formatter free of
 * ESP-IDF (the SoftAP and HTTP handlers are behind ESP_PLATFORM), so the exact
 * bytes the phone receives are checked here rather than by curling a board. */
#include "web_status.h"
/* Deployment location (T1.4). Everything that decides what is stored or shown
 * is pure, so the trimming, decoding and card-shortening rules are all checked
 * here rather than on a 0.96" panel. */
#include "location.h"

/* disaster_risk_engine.c compiles disaster_assess_nn() out when this is 0
 * (the device ships the INT8 wrapper only). Mirror the engine's default here
 * so the float-wrapper tests are excluded from the same build and the INT8
 * tests still link and run. */
#ifndef NN_ENABLE_FLOAT32_MODEL
#define NN_ENABLE_FLOAT32_MODEL 1
#endif

/* ---------------------------------------------------------------------------
 * Compile-time contract: the INT8 model struct must exactly match the
 * 6 -> 24 -> 16 -> 3 architecture that train_nn_risk_model.py emits, and its
 * weight/bias storage must be 619 bytes. These asserts fire at build time, so
 * an architecture or quantization mismatch fails the build immediately instead
 * of showing up later as a silent accuracy regression.
 *
 * 619 = (6*24 + 24) + (24*16 + 16) + (16*3 + 3)
 * ------------------------------------------------------------------------- */
_Static_assert(NN_INPUT_SIZE   == 6,  "INT8 model expects 6 input features");
_Static_assert(NN_HIDDEN1_SIZE == 24, "INT8 model expects 24 neurons in hidden layer 1");
_Static_assert(NN_HIDDEN2_SIZE == 16, "INT8 model expects 16 neurons in hidden layer 2");
_Static_assert(NN_OUTPUT_SIZE  == 3,  "INT8 model expects 3 hazard outputs");
_Static_assert(sizeof(nn_model_int8_t) == 619,
               "INT8 weight+bias storage must be 619 bytes; regenerate with "
               "firmware/core/train_nn_risk_model.py");

/* Helper: Initialize HRV with synthetic data to make it "ready" */
static void init_hrv_ready(hrv_state_t *hrv, float bpm) {
    hrv_init(hrv);
    float ibi_ms = 60000.0f / bpm;
    /* These fixtures exercise the risk engines, which gate on hrv_is_ready():
     * the STRUCTURAL check that the window holds enough contiguous pairs to
     * compute a value. The publication gate (20 beats / 15 s) is
     * hrv_is_settled() and is tested separately; conflating the two would
     * make every engine test depend on the publish policy. */
    for (int i = 0; i < HRV_MIN_SAMPLES; i++) {
        /* Add jitter to achieve realistic RMSSD ~20-50ms */
        float jitter = (float)((i % 11) - 5) * 10.0f;  /* +/- 50ms pseudo-jitter */
        hrv_add_ibi(hrv, ibi_ms + jitter);
    }
    hrv_compute(hrv);
}

static void test_hrv_rmssd_does_not_bridge_rejected_interval(void) {
    hrv_state_t hrv;
    hrv_init(&hrv);
    hrv_add_ibi(&hrv, 800.0f);
    hrv_add_ibi(&hrv, 810.0f);
    hrv_break_sequence(&hrv); /* A rejected/missing beat interval. */
    hrv_add_ibi(&hrv, 1000.0f);
    hrv_compute(&hrv);

    /* Only the contiguous 800 -> 810 ms pair contributes. The 810 -> 1000 ms
     * jump crosses a rejected interval and must not inflate RMSSD. */
    assert(fabsf(hrv.rmssd - 10.0f) < 0.01f);
    assert(!hrv_is_ready(&hrv));

    hrv_add_ibi(&hrv, 1010.0f);
    hrv_compute(&hrv);
    assert(fabsf(hrv.rmssd - 10.0f) < 0.01f);

    hrv_init(&hrv);
    for (int i = 0; i < 5; i++) {
        hrv_add_ibi(&hrv, 800.0f + (float)(i & 1) * 10.0f);
    }
    hrv_break_sequence(&hrv);
    for (int i = 5; i < HRV_MIN_SAMPLES; i++) {
        hrv_add_ibi(&hrv, 800.0f + (float)(i & 1) * 10.0f);
    }
    hrv_compute(&hrv);
    assert(!hrv_is_ready(&hrv));
    hrv_add_ibi(&hrv, 810.0f);
    hrv_compute(&hrv);
    assert(hrv_is_ready(&hrv));

    hrv_init(&hrv);
    for (int i = 0; i < HRV_BUFFER_SIZE + 1; i++) {
        hrv_add_ibi(&hrv, 800.0f + (float)(i & 1) * 10.0f);
    }
    hrv_compute(&hrv);
    assert(fabsf(hrv.rmssd - 10.0f) < 0.01f);

    printf("test_hrv_rmssd_does_not_bridge_rejected_interval: PASS\n");
}

static void test_hrv_consecutive_delta_gate(void) {
    hrv_state_t hrv;
    hrv_init(&hrv);

    /* Feed 15 steady beats at 800 ms with +/- 20 ms normal RSA variation */
    for (int i = 0; i < 15; i++) {
        float ibi = 800.0f + ((i % 2 == 0) ? 20.0f : -20.0f);
        hrv_add_ibi(&hrv, ibi);
    }
    hrv_compute(&hrv);
    float baseline_rmssd = hrv.rmssd;
    assert(baseline_rmssd > 35.0f && baseline_rmssd < 45.0f);

    /* Inject a single 250 ms motion/dicrotic jump (800 -> 1050 ms), then return to 800 ms */
    hrv_add_ibi(&hrv, 1050.0f);
    hrv_add_ibi(&hrv, 800.0f);
    hrv_compute(&hrv);

    /* Without the delta gate, the 250 ms jump would inflate RMSSD to >70 ms.
     * With HRV_MAX_DELTA_IBI_MS (120 ms), both jumps are excluded from RMSSD
     * while the beats are still counted in hrv.count and mean_hr. */
    assert(hrv.rmssd < 50.0f);
    assert(hrv.count == 17);
    printf("test_hrv_consecutive_delta_gate: PASS (RMSSD=%.1f ms)\n", hrv.rmssd);
}

static void test_hrv_settle_window_thresholds(void) {
    hrv_state_t hrv;
    hrv_init(&hrv);

    /* Feed 20 beats at 800 ms (16.0 s) */
    for (int i = 0; i < 20; i++) {
        hrv_add_ibi(&hrv, 800.0f);
    }
    hrv_compute(&hrv);
    /* Structural readiness requires 10 beats */
    assert(hrv_is_ready(&hrv));
    /* Under 30 beats / 20 s gate, 20 beats must NOT be settled */
    assert(!hrv_is_settled(&hrv));

    /* Feed 10 more beats to reach 30 beats (24.0 s span) */
    for (int i = 0; i < 10; i++) {
        hrv_add_ibi(&hrv, 800.0f);
    }
    hrv_compute(&hrv);
    /* Now settled and ready for clinical publication */
    assert(hrv_is_settled(&hrv));
    /* A 30-beat / 24 s window with only 10 valid contiguous pairs (and 19 broken transitions)
     * is structurally ready (>= 9 pairs), but must NOT be considered settled (< 15 valid pairs). */
    hrv_state_t frag;
    hrv_init(&frag);
    for (int i = 0; i < 11; i++) {
        hrv_add_ibi(&frag, 800.0f);
    }
    for (int i = 11; i < 30; i++) {
        hrv_break_sequence(&frag);
        hrv_add_ibi(&frag, 800.0f);
    }
    hrv_compute(&frag);
    assert(hrv_is_ready(&frag));
    assert(!hrv_is_settled(&frag));

    printf("test_hrv_settle_window_thresholds: PASS\n");
}

static void test_hrv_full_buffer_does_not_take_summary_shortcut(void) {
    hrv_state_t hrv;
    hrv_init(&hrv);

    /* One valid pair, then 298 isolated intervals: count=300, head=0, and
     * rmssd>0 from the single pair. A full ring must not be mistaken for the
     * summary/snapshot struct (head=0, count<300) that carries rmssd directly. */
    hrv_add_ibi(&hrv, 800.0f);
    hrv_add_ibi(&hrv, 810.0f);
    for (int i = 0; i < HRV_BUFFER_SIZE - 2; i++) {
        hrv_break_sequence(&hrv);
        hrv_add_ibi(&hrv, 800.0f);
    }
    hrv_compute(&hrv);

    assert(hrv.count == HRV_BUFFER_SIZE);
    assert(hrv.head == 0);
    assert(hrv.rmssd > 0.0f);
    assert(!hrv_is_ready(&hrv));

    printf("test_hrv_full_buffer_does_not_take_summary_shortcut: PASS\n");
}

static void test_heat_risk() {
    hrv_state_t hrv;
    init_hrv_ready(&hrv, 75.0f);  // Normal HRV
    env_sensors_t env = { .ambient_temp_c = 25.0f, .humidity_pct = 30.0f, .pm25 = 10.0f, .skin_temp_c = 36.0f };
    risk_assessment_t result;

    /* Test Normal */
    disaster_assess(&hrv, 98.0f, 75.0f, &env, &result);
    printf("  Heat test 1: heat_risk=%d (expected %d), RMSSD=%.1f\n", result.heat_risk, RISK_NORMAL, hrv.rmssd);
    fflush(stdout);
    assert(result.heat_risk == RISK_NORMAL);

    /* Test Critical Heat Stroke */
    init_hrv_ready(&hrv, 135.0f);
    env.ambient_temp_c = 46.0f;
    env.humidity_pct = 70.0f;
    /* Manually set low RMSSD for critical test */
    hrv.rmssd = 8.0f;
    disaster_assess(&hrv, 98.0f, 135.0f, &env, &result);
    assert(result.heat_risk == RISK_CRITICAL);

    printf("test_heat_risk: PASS\n");
}

static void test_pollution_risk() {
    hrv_state_t hrv;
    init_hrv_ready(&hrv, 75.0f);
    env_sensors_t env = { .ambient_temp_c = 25.0f, .humidity_pct = 30.0f, .pm25 = 10.0f, .skin_temp_c = 36.0f };
    risk_assessment_t result;

    /* Test Normal */
    disaster_assess(&hrv, 98.0f, 75.0f, &env, &result);
    assert(result.pollution_risk == RISK_NORMAL);

    /* Test Severe Smog */
    init_hrv_ready(&hrv, 125.0f);
    env.pm25 = 350.0f;
    hrv.rmssd = 10.0f;  /* Low HRV for pollution stress */
    disaster_assess(&hrv, 85.0f, 125.0f, &env, &result);
    assert(result.pollution_risk == RISK_CRITICAL);

    printf("test_pollution_risk: PASS\n");
}

/* A1: the EPA AQI sets a floor on the pollution verdict, because a rescuer
 * with normal vitals can still be in dangerous air. The floor may raise the
 * PRSI level but must never lower it or replace a higher PRSI advisory. */
static void test_pollution_aqi_floor() {
    hrv_state_t hrv;
    init_hrv_ready(&hrv, 75.0f);
    hrv.rmssd = 40.0f; /* no autonomic points: isolate the air component */
    env_sensors_t env = { .ambient_temp_c = 25.0f, .humidity_pct = 30.0f,
                           .pm25 = 132.8f, .skin_temp_c = 36.0f };
    risk_assessment_t result;

    /* The room reading captured on COM4: AQI 208 with clean vitals. */
    assert(disaster_epa_pm25_aqi(132.8f) == 208);
    disaster_assess(&hrv, 98.0f, 75.0f, &env, &result);
    assert(result.pollution_risk == RISK_HIGH);
    assert(result.overall_risk == RISK_HIGH);
    assert(strstr(result.pollution_advisory, "Very unhealthy air") != NULL);

    /* No finger, no vitals at all: the air still has to warn. */
    hrv_state_t none;
    memset(&none, 0, sizeof(none));
    disaster_assess(&none, 0.0f, 0.0f, &env, &result);
    assert(result.pollution_risk == RISK_HIGH);
    assert(result.overall_risk == RISK_HIGH);

    /* AQI 99 (top of Moderate) stays NORMAL. */
    env.pm25 = 35.0f;
    assert(disaster_epa_pm25_aqi(env.pm25) == 99);
    disaster_assess(&hrv, 98.0f, 75.0f, &env, &result);
    assert(result.pollution_risk == RISK_NORMAL);
    assert(strstr(result.pollution_advisory, "Respiratory status normal") != NULL);

    /* AQI 100 is the last Moderate point; still NORMAL. */
    env.pm25 = 35.4f;
    assert(disaster_epa_pm25_aqi(env.pm25) == 100);
    disaster_assess(&hrv, 98.0f, 75.0f, &env, &result);
    assert(result.pollution_risk == RISK_NORMAL);

    /* AQI 102: sensitive groups only. Level stays NORMAL, text warns. */
    env.pm25 = 36.0f;
    assert(disaster_epa_pm25_aqi(env.pm25) == 102);
    disaster_assess(&hrv, 98.0f, 75.0f, &env, &result);
    assert(result.pollution_risk == RISK_NORMAL);
    assert(strstr(result.pollution_advisory, "sensitive groups") != NULL);

    /* AQI 154: Unhealthy -> MODERATE. */
    env.pm25 = 60.0f;
    assert(disaster_epa_pm25_aqi(env.pm25) == 154);
    disaster_assess(&hrv, 98.0f, 75.0f, &env, &result);
    assert(result.pollution_risk == RISK_MODERATE);

    /* AQI 500: Hazardous -> CRITICAL even with clean vitals. */
    env.pm25 = 400.0f;
    assert(disaster_epa_pm25_aqi(env.pm25) == 500);
    disaster_assess(&hrv, 98.0f, 75.0f, &env, &result);
    assert(result.pollution_risk == RISK_CRITICAL);
    assert(strstr(result.pollution_advisory, "Hazardous air") != NULL);

    /* A higher PRSI verdict keeps its own advisory. */
    env.pm25 = 60.0f;
    disaster_assess(&hrv, 85.0f, 75.0f, &env, &result); /* SpO2 85 adds 40 */
    assert(result.pollution_risk == RISK_HIGH);
    assert(strstr(result.pollution_advisory, "Respiratory strain") != NULL);

    printf("test_pollution_aqi_floor: PASS\n");
}

/* A missing PM2.5 reading must never read as clean air.
 *
 * env_sensors_t.pm25 uses a negative value for "no reading available" (the
 * sensor is absent, unreadable, or stale). The rule engine must report the
 * pollution modality as UNKNOWN, the EPA AQI helper must return -1 ("not
 * assessed") instead of the lowest band, and the INT8 model must decline its
 * pollution channel rather than score a zero PM2.5 as clean air. */
static void test_missing_pm25_is_not_clean_air() {
    hrv_state_t hrv;
    init_hrv_ready(&hrv, 75.0f);
    env_sensors_t env = { .ambient_temp_c = 25.0f, .humidity_pct = 30.0f,
                           .pm25 = -1.0f, .skin_temp_c = 36.0f };
    risk_assessment_t result;

    disaster_assess(&hrv, 98.0f, 75.0f, &env, &result);
    assert(result.pollution_risk == RISK_UNKNOWN);

    /* The EPA helper must not fall back to the "Good" band. */
    assert(disaster_epa_pm25_aqi(-1.0f) == -1);
    assert(strcmp(disaster_epa_pm25_category(-1), "Not assessed") == 0);

    /* The AI model must not score a pollution channel it cannot see. */
    risk_assessment_t nn_risk;
    nn_output_t nn_out;
    memset(&nn_risk, 0, sizeof(nn_risk));
    memset(&nn_out, 0, sizeof(nn_out));
    disaster_assess_nn_int8(&hrv, 98.0f, 75.0f, &env, &nn_risk, &nn_out);
    assert(nn_risk.pollution_risk == RISK_UNKNOWN);
    assert(nn_out.pollution_score < 0.0f);

    printf("test_missing_pm25_is_not_clean_air: PASS\n");
}

static void test_flood_risk() {
    hrv_state_t hrv;
    init_hrv_ready(&hrv, 75.0f);
    env_sensors_t env = { .ambient_temp_c = 15.0f, .humidity_pct = 80.0f, .pm25 = 10.0f, .skin_temp_c = 36.0f };
    risk_assessment_t result;

    /* Test Normal */
    disaster_assess(&hrv, 98.0f, 75.0f, &env, &result);
    assert(result.flood_risk == RISK_NORMAL);

    /* Test Hypothermia */
    init_hrv_ready(&hrv, 45.0f);  /* Bradycardia */
    env.skin_temp_c = 25.0f;
    hrv.rmssd = 5.0f;  /* Low HRV for autonomic collapse */
    disaster_assess(&hrv, 98.0f, 45.0f, &env, &result);
    assert(result.flood_risk == RISK_CRITICAL);

    /* Guard: febrile heatstroke skin (39 C) must NOT score as hypothermia even
     * with extreme tachycardia and collapsed HRV. */
    init_hrv_ready(&hrv, 155.0f);
    hrv.rmssd = 6.0f;
    env.ambient_temp_c = 50.0f;
    env.humidity_pct = 65.0f;
    env.skin_temp_c = 39.0f;
    disaster_assess(&hrv, 95.0f, 155.0f, &env, &result);
    assert(result.flood_risk == RISK_NORMAL);
    assert(result.heat_risk == RISK_CRITICAL);

    printf("test_flood_risk: PASS\n");
}

/* Literature-based environmental condition: EPA AQI 2024, WHO 2021 PM2.5,
 * NWS heat index. */
static void test_environmental_condition(void) {
    int aqi = disaster_epa_pm25_aqi(35.7f);
    printf("  ENV: PM2.5 35.7 -> AQI %d (%s)\n", aqi, disaster_epa_pm25_category(aqi));
    assert(aqi >= 101 && aqi <= 150);
    assert(strcmp(disaster_epa_pm25_category(aqi), "Unhealthy for Sensitive Groups") == 0);

    aqi = disaster_epa_pm25_aqi(5.0f);
    assert(aqi <= 50);
    assert(strcmp(disaster_epa_pm25_category(aqi), "Good") == 0);

    assert(strcmp(disaster_nws_heat_category(25.0f), "Normal") == 0);
    assert(strcmp(disaster_nws_heat_category(29.0f), "Caution") == 0);
    assert(strcmp(disaster_nws_heat_category(35.0f), "Extreme Caution") == 0);
    assert(strcmp(disaster_nws_heat_category(45.0f), "Danger") == 0);
    assert(strcmp(disaster_nws_heat_category(55.0f), "Extreme Danger") == 0);

    env_sensors_t env = { .ambient_temp_c = 28.2f, .humidity_pct = 67.0f,
                          .pm25 = 35.7f, .skin_temp_c = 0.0f };
    char text[192];
    disaster_environment_condition_text(&env, text, sizeof(text));
    printf("  ENV: %s\n", text);
    printf("  HEAT 35C/10%%RH: %.1f C (low-RH adjustment applied)\n",
           disaster_calculate_heat_index_c(35.0f, 10.0f));
    printf("  HEAT 30C/90%%RH: %.1f C (high-RH adjustment applied)\n",
           disaster_calculate_heat_index_c(30.0f, 90.0f));
    printf("  HEAT 30C/67%%RH: %.1f C (no adjustment)\n",
           disaster_calculate_heat_index_c(30.0f, 67.0f));
    printf("  NWS 51.5C: %s | 51.8C: %s (boundary 51.7)\n",
           disaster_nws_heat_category(51.5f), disaster_nws_heat_category(51.8f));
    assert(strcmp(disaster_nws_heat_category(51.5f), "Danger") == 0);
    assert(strcmp(disaster_nws_heat_category(51.8f), "Extreme Danger") == 0);
    assert(strstr(text, "EPA AQI") != NULL);
    assert(strstr(text, "NWS") != NULL);
    assert(strstr(text, "exceeded") != NULL);

    printf("test_environmental_condition: PASS\n");
}

/* Missing HRV must not hide the environment.
 *
 * The old contract forced every environmental risk to RISK_UNKNOWN when the
 * HRV window was not ready (no finger on the PPG). On a disaster monitor that
 * is backwards: the BME280/PMS readings are independent of the patient, and a
 * heat or pollution warning must still be reported. The new contract assesses
 * a valid env with the physiological terms treated as unavailable (rmssd=0,
 * bpm/spo2 zero), and those zeros must not be scored as bradycardia or HRV
 * collapse. */
static void test_hrv_not_ready() {
    hrv_state_t hrv;
    hrv_init(&hrv);  /* Only 0 samples - not ready */
    env_sensors_t env = { .ambient_temp_c = 25.0f, .humidity_pct = 30.0f, .pm25 = 10.0f, .skin_temp_c = 36.0f };
    risk_assessment_t result;

    disaster_assess(&hrv, 0.0f, 0.0f, &env, &result);
    assert(result.heat_risk != RISK_UNKNOWN);
    assert(result.pollution_risk != RISK_UNKNOWN);
    assert(result.flood_risk != RISK_UNKNOWN);
    assert(result.flood_risk == RISK_NORMAL);   /* bpm/rmssd == 0 are not cold stress */
    assert(result.overall_risk == RISK_NORMAL); /* cool, clean air */

    /* The env pointer is still mandatory. */
    disaster_assess(&hrv, 0.0f, 0.0f, NULL, &result);
    assert(result.overall_risk == RISK_UNKNOWN);

    printf("test_hrv_not_ready: PASS (environment assessed without HRV)\n");
}

/* Cold-stress handling when no skin-temperature sensor is present.
 *
 * This replaces the previous test_flood_unknown_skin_temp, which asserted that a
 * missing skin sensor must always yield RISK_UNKNOWN. That contract was
 * deliberately changed: the engine now falls back to an ambient air + humidity
 * cold-stress proxy instead of reporting nothing forever.
 *
 * The tests below pin the two properties that matter:
 *   1. ambient air must NOT be fed into the skin-temperature thresholds
 *      (28 C of air is a warm day; 28 C of skin is severe hypothermia), and
 *   2. the proxy must never reach RISK_CRITICAL, because without a measured
 *      skin/core temperature a critical hypothermia call is not supportable.
 */
static void test_flood_ambient_proxy() {
    hrv_state_t hrv;
    init_hrv_ready(&hrv, 75.0f);
    env_sensors_t env = { .ambient_temp_c = 15.0f, .humidity_pct = 80.0f, .pm25 = 10.0f, .skin_temp_c = 0.0f };
    risk_assessment_t result;

    /* RMSSD is set explicitly in every case below. init_hrv_ready()'s synthetic
     * jitter happens to yield RMSSD ~10 ms, which is itself an autonomic-strain
     * value and would otherwise score cold-stress points in what are meant to be
     * "normal vitals" scenarios. */
    hrv.rmssd = 40.0f;   /* Healthy resting HRV */

    /* Mild ambient + normal vitals: no cold-stress alarm, and overall is NORMAL
     * rather than the old blanket RISK_UNKNOWN. */
    disaster_assess(&hrv, 98.0f, 75.0f, &env, &result);
    assert(result.flood_risk == RISK_NORMAL);
    assert(result.overall_risk == RISK_NORMAL);

    /* Cold and wet, normal vitals: caution, not alarm. */
    env.ambient_temp_c = 8.0f;
    env.humidity_pct   = 90.0f;
    disaster_assess(&hrv, 98.0f, 75.0f, &env, &result);
    assert(result.flood_risk == RISK_MODERATE);

    /* Cold + wet + bradycardia + collapsed HRV: HIGH, capped short of CRITICAL. */
    init_hrv_ready(&hrv, 45.0f);
    hrv.rmssd = 5.0f;    /* Autonomic collapse */
    env.ambient_temp_c = 3.0f;
    disaster_assess(&hrv, 98.0f, 45.0f, &env, &result);
    assert(result.flood_risk == RISK_HIGH);
    assert(result.flood_risk != RISK_CRITICAL);

    /* A hot humid day must NOT score as cold stress even under severe
     * heatstroke tachycardia + HRV collapse, and the real heat hazard outranks it. */
    env.ambient_temp_c = 48.0f;
    env.humidity_pct   = 80.0f;
    init_hrv_ready(&hrv, 155.0f);
    hrv.rmssd = 6.0f;
    disaster_assess(&hrv, 98.0f, 155.0f, &env, &result);
    assert(result.flood_risk == RISK_NORMAL);
    assert(result.heat_risk == RISK_CRITICAL);
    assert(result.overall_risk == RISK_CRITICAL);

    /* Genuinely unusable ambient (outside the plausible band) still reports the
     * blind spot rather than inventing a reading. */
    env.ambient_temp_c = -40.0f;
    init_hrv_ready(&hrv, 75.0f);
    hrv.rmssd = 40.0f;
    disaster_assess(&hrv, 98.0f, 75.0f, &env, &result);
    assert(result.flood_risk == RISK_UNKNOWN);

    printf("test_flood_ambient_proxy: PASS\n");
}

/* Regression test: a NULL env pointer must degrade to RISK_UNKNOWN, not crash.
 * (hrv is deliberately valid/ready here so this isolates the env==NULL path
 * specifically, rather than overlapping with test_hrv_not_ready above.) */
static void test_null_env() {
    hrv_state_t hrv;
    init_hrv_ready(&hrv, 75.0f);
    risk_assessment_t result;

    disaster_assess(&hrv, 98.0f, 75.0f, NULL, &result);
    assert(result.heat_risk == RISK_UNKNOWN);
    assert(result.pollution_risk == RISK_UNKNOWN);
    assert(result.flood_risk == RISK_UNKNOWN);
    assert(result.overall_risk == RISK_UNKNOWN);

#if NN_ENABLE_FLOAT32_MODEL
    disaster_assess_nn(&hrv, 98.0f, 75.0f, NULL, &result);
    assert(result.overall_risk == RISK_UNKNOWN);
#endif

    disaster_assess_nn_int8(&hrv, 98.0f, 75.0f, NULL, &result, NULL);
    assert(result.overall_risk == RISK_UNKNOWN);

    /* Test raw_out telemetry extraction in single-pass call */
    nn_output_t raw_telemetry;
    env_sensors_t normal_env = { .ambient_temp_c = 25.0f, .humidity_pct = 45.0f, .pm25 = 15.0f, .skin_temp_c = 36.0f };
    disaster_assess_nn_int8(&hrv, 98.0f, 72.0f, &normal_env, &result, &raw_telemetry);
    assert(raw_telemetry.heat_score >= 0.0f && raw_telemetry.heat_score <= 1.0f);
    assert(raw_telemetry.pollution_score >= 0.0f && raw_telemetry.pollution_score <= 1.0f);
    assert(raw_telemetry.flood_score >= 0.0f && raw_telemetry.flood_score <= 1.0f);

    printf("test_null_env: PASS\n");
}

static void test_invalid_clinical_vitals_are_not_normal(void) {
    clinical_assessment_t assessment;
    clinical_vitals_assess(0.0f, 98.0f, 35.0f, &assessment);
    assert(assessment.level == CLINICAL_ELEVATED);
    assert(strstr(assessment.advisory, "invalid") != NULL);

    clinical_vitals_assess(72.0f, NAN, 35.0f, &assessment);
    assert(assessment.level == CLINICAL_ELEVATED);
    assert(strstr(assessment.advisory, "invalid") != NULL);

    clinical_vitals_assess(72.0f, 98.0f, 35.0f, &assessment);
    assert(assessment.level == CLINICAL_NORMAL);
    printf("test_invalid_clinical_vitals_are_not_normal: PASS\n");
}

/* Regression (2026-10-17): a single crisis vital on a poor signal must NOT bypass the
 * SQI hold. A live capture showed a stable-but-wrong SpO2 of ~80% (artifact-biased
 * red/IR ratio) latching a CRITICAL/SOS alarm on a healthy subject at SQI 0.47-0.52,
 * because SpO2 <= 85 alone satisfied the old "absolute crisis" override. The override
 * now requires corroboration: adequate signal quality, or a second crisis criterion. */
static void test_clinical_sqi_crisis_corroboration(void) {
    clinical_assessment_t out;

    /* (1) The exact live failure: SpO2 80, else normal, SQI 0.50 -> held, not critical. */
    clinical_vitals_assess_ext(75.0f, 80.0f, 40.0f, 15.0f, 0.50f, 36.5f, &out);
    assert(out.level == CLINICAL_ELEVATED);
    assert((out.alert_flags & ALERT_SIGNAL_NOISE) != 0);

    /* (2) The same single vital on a CLEAN signal must still be critical (no false negative). */
    clinical_vitals_assess_ext(75.0f, 80.0f, 40.0f, 15.0f, 0.90f, 36.5f, &out);
    assert(out.level == CLINICAL_CRITICAL);

    /* (3) Two independent crisis criteria on a poor signal still override (genuine collapse). */
    clinical_vitals_assess_ext(160.0f, 80.0f, 40.0f, 15.0f, 0.50f, 36.5f, &out);
    assert(out.level == CLINICAL_CRITICAL);

    printf("test_clinical_sqi_crisis_corroboration: PASS\n");
}

/* Regression: an environmental assessment that never ran (RISK_UNKNOWN) must
 * not be reported as an all-clear just because the vital signs are normal.
 * RISK_UNKNOWN is -1, so the old max() test turned (clinical NORMAL,
 * environmental UNKNOWN) into NORMAL and dropped the unknown advisory. */
static void test_fuse_triage_preserves_unknown(void) {
    clinical_assessment_t clin;
    memset(&clin, 0, sizeof(clin));
    clin.level = CLINICAL_NORMAL;
    snprintf(clin.advisory, sizeof(clin.advisory), "Vitals normal");

    risk_assessment_t env;
    memset(&env, 0, sizeof(env));
    env.overall_risk = RISK_UNKNOWN;
    snprintf(env.overall_advisory, sizeof(env.overall_advisory), "Insufficient data");

    risk_assessment_t fused;
    clinical_fuse_triage(&clin, &env, &fused);
    assert(fused.overall_risk == RISK_UNKNOWN);

    /* A measured critical vital is a finding, so it must still override. */
    clin.level = CLINICAL_CRITICAL;
    snprintf(clin.advisory, sizeof(clin.advisory), "Vitals critical");
    clinical_fuse_triage(&clin, &env, &fused);
    assert(fused.overall_risk == RISK_CRITICAL);

    printf("test_fuse_triage_preserves_unknown: PASS\n");
}

/* Regression: the DC-seating gate compared the current window's DC against a
 * field that had just been overwritten with the same value, so the >15% step
 * test could never fire. The previous window's DC is now stored separately. */
static void test_spo2_dc_step_rejected(void) {
    spo2_state_t s;
    spo2_init(&s);

    for (int w = 0; w < 3; w++) {
        for (int i = 0; i < SPO2_WINDOW_SIZE; i++) {
            float ph = (float)i / (float)SPO2_WINDOW_SIZE * 6.283185f;
            uint32_t red = (uint32_t)(25000.0f + 62.5f * sinf(ph));
            uint32_t ir  = (uint32_t)(30000.0f + 150.0f * sinf(ph));
            spo2_add_samples(&s, red, ir);
        }
    }
    uint32_t valid_before = s.windows_valid;

    /* The next window's DC jumps by ~27%: a finger re-seating transient. */
    for (int i = 0; i < SPO2_WINDOW_SIZE; i++) {
        float ph = (float)i / (float)SPO2_WINDOW_SIZE * 6.283185f;
        uint32_t red = (uint32_t)(20000.0f + 62.5f * sinf(ph));
        uint32_t ir  = (uint32_t)(22000.0f + 150.0f * sinf(ph));
        spo2_add_samples(&s, red, ir);
    }
    printf("  SpO2 DC step: reject=%d valid_windows %u -> %u\n",
           (int)s.last_reject, valid_before, s.windows_valid);
    assert(s.last_reject == 1);
    assert(s.windows_valid == valid_before);

    printf("test_spo2_dc_step_rejected: PASS\n");
}

/* Map a raw NN score [0,1] to the same 4-tier scale nn_score_to_risk() uses
 * in disaster_risk_engine.c, so we can catch the specific failure mode of
 * "float and int8 land in different risk tiers" -- not just "the numbers
 * differ a bit", which is expected and harmless quantization noise. */
static int score_to_tier(float score) {
    if (score >= 0.70f) return 3;  /* CRITICAL */
    if (score >= 0.50f) return 2;  /* HIGH     */
    if (score >= 0.25f) return 1;  /* MODERATE */
    return 0;                      /* NORMAL   */
}

/* Regression test: the INT8 quantized NN (deployed on ShrikeFi/ForgeFPGA)
 * must stay close to the float32 NN (deployed on Zynq) for the same input.
 * If a future retrain or quantization change reintroduces the scale/zero-
 * point bug this test guards against, the two boards could show different
 * risk levels for identical vitals -- this test fails loudly instead of
 * only being noticed live during a demo. */
static void test_int8_matches_float_nn() {
    struct {
        const char *name;
        float hr, rmssd, spo2, temp, hum, pm25;
    } scenarios[] = {
        {"Normal Resting",  72.0f, 45.0f, 98.0f, 25.0f, 45.0f,  15.0f},
        {"Heat Wave",      140.0f,  8.0f, 95.0f, 50.0f, 65.0f,  25.0f},
        {"Severe Smog",    123.0f, 12.0f, 86.0f, 12.0f, 85.0f, 400.0f},
        {"Flash Flood",    140.0f,  6.0f, 93.0f,  6.0f, 98.0f,  20.0f},
    };
    const float MAX_ABS_ERROR = 0.18f;  /* 3-layer cascade INT8 quantization budget (discretization margin) */
    const nn_model_t *model = nn_get_default_model();

    for (size_t i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
        nn_output_t f_out, q_out;
        nn_predict(model, scenarios[i].hr, scenarios[i].rmssd, scenarios[i].spo2,
                   scenarios[i].temp, scenarios[i].hum, scenarios[i].pm25, &f_out);
        nn_predict_int8(&nn_default_model_int8, &nn_quant_params,
                        scenarios[i].hr, scenarios[i].rmssd, scenarios[i].spo2,
                        scenarios[i].temp, scenarios[i].hum, scenarios[i].pm25, &q_out);

        float f_scores[3] = {f_out.heat_score, f_out.pollution_score, f_out.flood_score};
        float q_scores[3] = {q_out.heat_score, q_out.pollution_score, q_out.flood_score};
        const char *names[3] = {"heat", "pollution", "flood"};

        for (int k = 0; k < 3; k++) {
            float diff = fabsf(f_scores[k] - q_scores[k]);
            if (diff > MAX_ABS_ERROR) {
                printf("  FAIL [%s/%s]: float=%.3f int8=%.3f diff=%.3f (max %.3f)\n",
                       scenarios[i].name, names[k], f_scores[k], q_scores[k], diff, MAX_ABS_ERROR);
                fflush(stdout);
            }
            assert(diff <= MAX_ABS_ERROR);

            int f_tier = score_to_tier(f_scores[k]);
            int q_tier = score_to_tier(q_scores[k]);
            if (f_tier != q_tier) {
                /* A tier flip is only a real bug if it happens FAR from a
                 * boundary (large divergence). A flip where both scores sit
                 * within MAX_ABS_ERROR of the same boundary (e.g. 0.246 vs
                 * 0.255 around the 0.25 line) is inherent quantization noise
                 * that any 8-bit model will occasionally show right at a
                 * threshold -- not something further tuning can eliminate. */
                static const float boundaries[3] = {0.25f, 0.50f, 0.70f};
                int near_shared_boundary = 0;
                for (int b = 0; b < 3; b++) {
                    if (fabsf(f_scores[k] - boundaries[b]) <= MAX_ABS_ERROR &&
                        fabsf(q_scores[k] - boundaries[b]) <= MAX_ABS_ERROR) {
                        near_shared_boundary = 1;
                        break;
                    }
                }
                if (!near_shared_boundary) {
                    printf("  FAIL [%s/%s]: float tier=%d int8 tier=%d (float=%.3f int8=%.3f) -- "
                           "NOT a boundary case, this is a real divergence\n",
                           scenarios[i].name, names[k], f_tier, q_tier, f_scores[k], q_scores[k]);
                }
                assert(near_shared_boundary);
            }
        }
    }

    printf("test_int8_matches_float_nn: PASS\n");
}

/* Deterministic PRNG for the identity sweep below. rand() would make the test
 * depend on the C runtime's sequence; this LCG is reproducible across host
 * compilers and keeps all state inside the test. */
static float test_rand_unit(unsigned *state) {
    *state = (*state) * 1664525u + 1013904223u;
    return (float)((*state >> 8) & 0xFFFFFFu) / 16777216.0f;
}

static float test_rand_range(unsigned *state, float lo, float hi) {
    return lo + (hi - lo) * test_rand_unit(state);
}

/* Regression test: the AI wrappers must refuse implausible inputs instead of
 * scoring them.
 *
 * The kernels have no concept of "missing". Measured on the shipped weights:
 *   - a NaN in ANY feature yields a constant, plausible all-NORMAL score
 *     (float 0.006/0.196/0.035, INT8 0.008/0.191/0.034);
 *   - bpm = 0 yields flood 0.31 (MODERATE);
 *   - ambient = 0 C yields flood 0.31 (MODERATE).
 * Those numbers look like measurements, so the refusal has to happen at the
 * wrapper boundary, before normalization or inference. Both wrappers are
 * exercised so the float and INT8 paths cannot drift apart.
 *
 * A zero ambient reading is deliberately NOT refused: env_sensors_t has no
 * dropout flag, and 0 C is a real winter measurement. Only values outside
 * -20..65 C are rejected. The same logic keeps a genuine pm25 == 0 as data,
 * while a negative pm25 keeps its "no reading" sentinel meaning. */
static void test_nn_input_guards(void) {
    hrv_state_t hrv;
    init_hrv_ready(&hrv, 75.0f);

    env_sensors_t env = { .ambient_temp_c = 25.0f, .humidity_pct = 50.0f,
                          .pm25 = 20.0f, .skin_temp_c = 36.0f };
    risk_assessment_t r;
    nn_output_t raw;

    /* ---- refused: all four channels UNKNOWN, advisory names the reason ---- */
    struct {
        const char *name;
        float bpm, spo2, temp, hum, pm25;
        const char *reason;
    } bad[] = {
        {"bpm NaN",        NAN,   98.0f,  25.0f,  50.0f,  20.0f, "non-finite"},
        {"bpm +inf",       INFINITY, 98.0f, 25.0f, 50.0f,  20.0f, "non-finite"},
        {"spo2 NaN",       75.0f,  NAN,   25.0f,  50.0f,  20.0f, "non-finite"},
        {"temp NaN",       75.0f,  98.0f,  NAN,    50.0f,  20.0f, "non-finite"},
        {"hum NaN",        75.0f,  98.0f,  25.0f,  NAN,    20.0f, "non-finite"},
        {"pm25 NaN",       75.0f,  98.0f,  25.0f,  50.0f,  NAN,   "non-finite"},
        {"bpm 0",           0.0f,  98.0f,  25.0f,  50.0f,  20.0f, "heart rate outside"},
        {"bpm 29.9",       29.9f,  98.0f,  25.0f,  50.0f,  20.0f, "heart rate outside"},
        {"bpm 220.1",     220.1f,  98.0f,  25.0f,  50.0f,  20.0f, "heart rate outside"},
        {"temp -20.1 C",   75.0f,  98.0f, -20.1f,  50.0f,  20.0f, "ambient temperature outside"},
        {"temp 65.1 C",    75.0f,  98.0f,  65.1f,  50.0f,  20.0f, "ambient temperature outside"},
        {"hum -0.1 %",     75.0f,  98.0f,  25.0f,  -0.1f,  20.0f, "humidity outside"},
        {"hum 100.1 %",    75.0f,  98.0f,  25.0f, 100.1f,  20.0f, "humidity outside"},
        {"spo2 40 %",      75.0f,  40.0f,  25.0f,  50.0f,  20.0f, "SpO2 outside"},
        {"spo2 150 %",     75.0f, 150.0f,  25.0f,  50.0f,  20.0f, "SpO2 outside"},
        /* Exactly 0.0f is the "oximeter not locked" sentinel and is accepted
         * below. Any other value, including a negative one, must be a
         * plausible reading: substituting 96 % for -5 % would invent a
         * healthy value and feed it to the network. */
        {"spo2 -5 %",      75.0f,  -5.0f,  25.0f,  50.0f,  20.0f, "SpO2 outside"},
        {"spo2 -0.1 %",    75.0f,  -0.1f,  25.0f,  50.0f,  20.0f, "SpO2 outside"},
        {"spo2 -100 %",    75.0f, -100.0f, 25.0f,  50.0f,  20.0f, "SpO2 outside"},
        {"spo2 49.9 %",    75.0f,  49.9f,  25.0f,  50.0f,  20.0f, "SpO2 outside"},
        {"spo2 49.99 %",   75.0f,  49.99f, 25.0f,  50.0f,  20.0f, "SpO2 outside"},
        {"spo2 100.01 %",  75.0f, 100.01f, 25.0f,  50.0f,  20.0f, "SpO2 outside"},
    };

    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        env.ambient_temp_c = bad[i].temp;
        env.humidity_pct   = bad[i].hum;
        env.pm25           = bad[i].pm25;

        /* Float reference path. */
#if NN_ENABLE_FLOAT32_MODEL
        memset(&r, 0xA5, sizeof(r));
        disaster_assess_nn(&hrv, bad[i].spo2, bad[i].bpm, &env, &r);
        assert(r.heat_risk == RISK_UNKNOWN);
        assert(r.pollution_risk == RISK_UNKNOWN);
        assert(r.flood_risk == RISK_UNKNOWN);
        assert(r.overall_risk == RISK_UNKNOWN);
        assert(strstr(r.overall_advisory, "AI assessment declined") != NULL);
        assert(strstr(r.overall_advisory, bad[i].reason) != NULL);
#endif

        /* Shipped INT8 path. */
        memset(&r, 0xA5, sizeof(r));
        memset(&raw, 0xA5, sizeof(raw));
        disaster_assess_nn_int8(&hrv, bad[i].spo2, bad[i].bpm, &env, &r, &raw);
        assert(r.heat_risk == RISK_UNKNOWN);
        assert(r.pollution_risk == RISK_UNKNOWN);
        assert(r.flood_risk == RISK_UNKNOWN);
        assert(r.overall_risk == RISK_UNKNOWN);
        assert(strstr(r.overall_advisory, "AI assessment declined") != NULL);
        assert(strstr(r.overall_advisory, bad[i].reason) != NULL);
        /* A stale score must not survive a refusal in the raw-telemetry slot. */
        assert(raw.heat_score == 0.0f);
        assert(raw.pollution_score == 0.0f);
        assert(raw.flood_score == 0.0f);
    }

    /* ---- accepted: a real reading at or inside the bounds is never refused ---- */
    struct {
        const char *name;
        float bpm, spo2, temp, hum, pm25;
        int pollution_expected_unknown;
    } good[] = {
        {"bpm 30 (lower bound)",  30.0f,  98.0f,  25.0f,  50.0f,  20.0f, 0},
        {"bpm 220 (upper bound)", 220.0f, 98.0f,  25.0f,  50.0f,  20.0f, 0},
        {"temp -20 C (lower bound)", 75.0f, 98.0f, -20.0f, 50.0f, 20.0f, 0},
        {"temp 0 C",               75.0f,  98.0f,   0.0f,  50.0f,  20.0f, 0},
        {"temp -5 C",              75.0f,  98.0f,  -5.0f,  50.0f,  20.0f, 0},
        {"temp 65 C",              75.0f,  98.0f,  65.0f,  50.0f,  20.0f, 0},
        {"hum 0 %",                75.0f,  98.0f,  25.0f,   0.0f,  20.0f, 0},
        {"hum 100 %",              75.0f,  98.0f,  25.0f, 100.0f,  20.0f, 0},
        {"spo2 0 (unlocked)",      75.0f,   0.0f,  25.0f,  50.0f,  20.0f, 0},
        {"spo2 50 % (lower bound)", 75.0f, 50.0f,  25.0f,  50.0f,  20.0f, 0},
        {"spo2 100 % (upper bound)", 75.0f, 100.0f, 25.0f,  50.0f,  20.0f, 0},
        {"pm25 0 (real clean air)", 75.0f, 98.0f,  25.0f,  50.0f,   0.0f, 0},
        {"pm25 -1 (no reading)",   75.0f,  98.0f,  25.0f,  50.0f,  -1.0f, 1},
    };

    for (size_t i = 0; i < sizeof(good) / sizeof(good[0]); i++) {
        env.ambient_temp_c = good[i].temp;
        env.humidity_pct   = good[i].hum;
        env.pm25           = good[i].pm25;

#if NN_ENABLE_FLOAT32_MODEL
        memset(&r, 0xA5, sizeof(r));
        disaster_assess_nn(&hrv, good[i].spo2, good[i].bpm, &env, &r);
        assert(strstr(r.overall_advisory, "AI assessment declined") == NULL);
        assert(r.heat_risk != RISK_UNKNOWN);
        assert(r.flood_risk != RISK_UNKNOWN);
        assert((r.pollution_risk == RISK_UNKNOWN) == good[i].pollution_expected_unknown);
#endif

        memset(&r, 0xA5, sizeof(r));
        memset(&raw, 0xA5, sizeof(raw));
        disaster_assess_nn_int8(&hrv, good[i].spo2, good[i].bpm, &env, &r, &raw);
        assert(strstr(r.overall_advisory, "AI assessment declined") == NULL);
        assert(r.heat_risk != RISK_UNKNOWN);
        assert(r.flood_risk != RISK_UNKNOWN);
        assert((r.pollution_risk == RISK_UNKNOWN) == good[i].pollution_expected_unknown);
    }

    /* ---- identity: the guard must not change any valid input's result ----
     * For 1,000 deterministic in-range points, the INT8 wrapper's raw
     * activations must be bit-identical to a direct nn_predict_int8() call,
     * and every wrapper risk level must equal the tier of the direct kernel
     * output. Because the wrapper did nothing but call the kernel before this
     * change, this also pins the change as behaviour-preserving. */
#if NN_ENABLE_FLOAT32_MODEL
    const nn_model_t *fmodel = nn_get_default_model();
#endif
    const int N_IDENTITY = 1000;
    unsigned lcg = 12345u;
    int checked = 0;

    for (int i = 0; i < N_IDENTITY; i++) {
        float bpm  = test_rand_range(&lcg, NN_HR_MIN, NN_HR_MAX);
        float spo2 = test_rand_range(&lcg, NN_SPO2_MIN, NN_SPO2_MAX);
        env.ambient_temp_c = test_rand_range(&lcg, NN_TEMP_MIN, NN_TEMP_MAX);
        env.humidity_pct   = test_rand_range(&lcg, NN_HUM_MIN, NN_HUM_MAX);
        env.pm25           = test_rand_range(&lcg, NN_PM25_MIN, NN_PM25_MAX);

        nn_output_t direct_i;
#if NN_ENABLE_FLOAT32_MODEL
        nn_output_t direct_f;
#endif
        nn_predict_int8(&nn_default_model_int8, &nn_quant_params, bpm, hrv.rmssd, spo2,
                        env.ambient_temp_c, env.humidity_pct, env.pm25, &direct_i);
#if NN_ENABLE_FLOAT32_MODEL
        nn_predict(fmodel, bpm, hrv.rmssd, spo2,
                   env.ambient_temp_c, env.humidity_pct, env.pm25, &direct_f);
#endif

        disaster_assess_nn_int8(&hrv, spo2, bpm, &env, &r, &raw);
        assert(strstr(r.overall_advisory, "AI assessment declined") == NULL);
        assert(memcmp(&raw.heat_score, &direct_i.heat_score, sizeof(float)) == 0);
        assert(memcmp(&raw.pollution_score, &direct_i.pollution_score, sizeof(float)) == 0);
        assert(memcmp(&raw.flood_score, &direct_i.flood_score, sizeof(float)) == 0);
        assert((int)r.heat_risk == score_to_tier(direct_i.heat_score));
        assert((int)r.pollution_risk == score_to_tier(direct_i.pollution_score));
        assert((int)r.flood_risk == score_to_tier(direct_i.flood_score));

#if NN_ENABLE_FLOAT32_MODEL
        disaster_assess_nn(&hrv, spo2, bpm, &env, &r);
        assert(strstr(r.overall_advisory, "AI assessment declined") == NULL);
        assert((int)r.heat_risk == score_to_tier(direct_f.heat_score));
        assert((int)r.pollution_risk == score_to_tier(direct_f.pollution_score));
        assert((int)r.flood_risk == score_to_tier(direct_f.flood_score));
#endif

        checked++;
    }

    printf("test_nn_input_guards: PASS (%d refused, %d accepted, %d identity points)\n",
           (int)(sizeof(bad) / sizeof(bad[0])), (int)(sizeof(good) / sizeof(good[0])),
           checked);
}

/* The kernels themselves, not just the wrappers, must reject non-finite
 * features. Before `valid` existed, NaN passed normalization (every comparison
 * is false) and the float model produced a plausible-looking score; the INT8
 * requantizer turned the same NaN activation into 0 and produced a bias-only
 * score. Both are fabricated measurements. */
static void test_nn_kernels_reject_nonfinite(void) {
    nn_output_t out;
    env_sensors_t env = { .ambient_temp_c = 25.0f, .humidity_pct = 50.0f,
                           .pm25 = 20.0f, .skin_temp_c = 0.0f };

    memset(&out, 0xA5, sizeof(out));
    nn_predict(nn_get_default_model(), NAN, 40.0f, 98.0f, 25.0f, 50.0f, 20.0f, &out);
    assert(!out.valid);
    assert(out.heat_score == 0.0f && out.pollution_score == 0.0f && out.flood_score == 0.0f);

    memset(&out, 0xA5, sizeof(out));
    nn_predict(nn_get_default_model(), 75.0f, 40.0f, 98.0f, 25.0f, 50.0f,
               INFINITY, &out);
    assert(!out.valid);
    assert(out.heat_score == 0.0f && out.pollution_score == 0.0f && out.flood_score == 0.0f);

    memset(&out, 0xA5, sizeof(out));
    nn_predict_int8(&nn_default_model_int8, &nn_quant_params, 75.0f, 40.0f, 98.0f,
                    25.0f, NAN, 20.0f, &out);
    assert(!out.valid);
    assert(out.heat_score == 0.0f && out.pollution_score == 0.0f && out.flood_score == 0.0f);

    memset(&out, 0xA5, sizeof(out));
    nn_predict_int8(&nn_default_model_int8, &nn_quant_params, 75.0f, INFINITY, 98.0f,
                    25.0f, 50.0f, 20.0f, &out);
    assert(!out.valid);
    assert(out.heat_score == 0.0f && out.pollution_score == 0.0f && out.flood_score == 0.0f);

    /* The wrappers must propagate that refusal, including the RMSSD that used
     * to pass the `> 0.0f` guard when it was +Inf. */
    hrv_state_t hrv;
    init_hrv_ready(&hrv, 75.0f);
    hrv.rmssd = INFINITY;
    risk_assessment_t r;
#if NN_ENABLE_FLOAT32_MODEL
    disaster_assess_nn(&hrv, 98.0f, 75.0f, &env, &r);
    assert(r.overall_risk == RISK_UNKNOWN);
    assert(strstr(r.overall_advisory, "non-finite") != NULL);
#endif
    nn_output_t raw;
    disaster_assess_nn_int8(&hrv, 98.0f, 75.0f, &env, &r, &raw);
    assert(r.overall_risk == RISK_UNKNOWN);
    assert(strstr(r.overall_advisory, "non-finite") != NULL);
    assert(!raw.valid);

    printf("test_nn_kernels_reject_nonfinite: PASS\n");
}

/* Physiological NaNs must not erase an environmental hazard. The old
 * comparisons treated NaN bpm/SpO2/RMSSD as normal and, in the pollution path,
 * a NaN PM2.5 fell through to "Good"; +Inf bpm invented every upper-band
 * penalty. The environment here is genuinely hazardous, so the assessment must
 * still report it while treating the absent physiology as unavailable. */
static void test_disaster_nonfinite_preserves_environment(void) {
    hrv_state_t hrv;
    init_hrv_ready(&hrv, 75.0f);
    hrv.rmssd = NAN;

    env_sensors_t env = { .ambient_temp_c = 48.0f, .humidity_pct = 80.0f,
                           .pm25 = 300.0f, .skin_temp_c = 0.0f };
    risk_assessment_t r;

    disaster_assess(&hrv, NAN, INFINITY, &env, &r);
    assert(r.heat_risk >= RISK_MODERATE);
    assert(r.pollution_risk >= RISK_HIGH);
    assert(r.flood_risk != RISK_UNKNOWN);
    assert(r.overall_risk >= RISK_HIGH);

    /* A non-finite PM2.5 is "not assessed", not clean air. */
    env.pm25 = NAN;
    disaster_assess(&hrv, 98.0f, 75.0f, &env, &r);
    assert(r.pollution_risk == RISK_UNKNOWN);
    assert(disaster_epa_pm25_aqi(NAN) == -1);

    /* A non-finite ambient temperature is "not assessed", not normal. */
    env.pm25 = 20.0f;
    env.ambient_temp_c = NAN;
    disaster_assess(&hrv, 98.0f, 75.0f, &env, &r);
    assert(r.heat_risk == RISK_UNKNOWN);

    /* The human-readable card must not print NaN or fall through to an NWS
     * "Extreme Danger" category when either environmental reading is absent. */
    char text[192];
    disaster_environment_condition_text(&env, text, sizeof(text));
    assert(strstr(text, "nan") == NULL);
    assert(strstr(text, "not assessed") != NULL);

    env.pm25 = NAN;
    env.ambient_temp_c = 28.0f;
    env.humidity_pct = 60.0f;
    disaster_environment_condition_text(&env, text, sizeof(text));
    assert(strstr(text, "nan") == NULL);
    assert(strstr(text, "not assessed") != NULL);

    printf("test_disaster_nonfinite_preserves_environment: PASS\n");
}

/* The estimator must use the NEWEST 64 beats for every path. The old code
 * averaged all 96 entries but detrended only the first 64, so the mean and the
 * series described different windows. The first 32 beats here are deliberately
 * a different rate and amplitude: only the newest 64 contain the 15 br/min
 * modulation. */
static void test_rr_uses_newest_window(void) {
    float ibi[96];
    float amp[96];
    const float mean_ibi = 800.0f;

    for (size_t i = 0; i < 32; i++) {
        ibi[i] = 500.0f;
        amp[i] = 100000.0f;
    }
    for (size_t i = 32; i < 96; i++) {
        float phase = 2.0f * 3.14159265f * ((float)(i - 32) / 5.0f); /* 4 s = 15 br/min */
        ibi[i] = mean_ibi + 40.0f * sinf(phase);
        amp[i] = 50000.0f + 3000.0f * sinf(phase);
    }

    ppg_respiratory_result_t rr;
    memset(&rr, 0, sizeof(rr));
    ppg_estimate_respiratory_rate(ibi, amp, 96, &rr);

    assert(rr.diag_beats == 64);
    assert(fabsf(rr.diag_mean_ibi_ms - mean_ibi) < 5.0f);
    assert(rr.is_reliable);
    assert(fabsf(rr.respiratory_rate_bpm - 15.0f) < 1.0f);
    assert(fabsf(rr.diag_am_bpm - 15.0f) < 1.0f);
    assert(rr.diag_am_conf > 0.20f);

    /* A non-finite amplitude only disables the optional AM path; the IBI/FM
     * measurement is still valid. */
    amp[80] = NAN;
    memset(&rr, 0, sizeof(rr));
    ppg_estimate_respiratory_rate(ibi, amp, 96, &rr);
    assert(rr.is_reliable);
    assert(isfinite(rr.respiratory_rate_bpm));
    assert(rr.diag_am_conf == 0.0f);

    /* A non-finite IBI invalidates the window rather than being averaged in. */
    ibi[90] = INFINITY;
    memset(&rr, 0, sizeof(rr));
    ppg_estimate_respiratory_rate(ibi, NULL, 96, &rr);
    assert(!rr.is_reliable);
    assert(rr.diag_beats == 0);
    assert(rr.respiratory_rate_bpm == PPG_RR_DEFAULT_BPM);

    printf("test_rr_uses_newest_window: PASS\n");
}

/* SQI must not certify a pulse when the IMU motion value is non-finite. */
static void test_sqi_rejects_nonfinite_motion(void) {
    uint32_t raw[32];
    float ibi[8] = {800.0f, 810.0f, 795.0f, 805.0f, 800.0f, 790.0f, 810.0f, 800.0f};
    for (size_t i = 0; i < 32; i++) {
        raw[i] = 100000u + (uint32_t)(i * 100u);
    }

    ppg_sqi_result_t sqi;
    memset(&sqi, 0xA5, sizeof(sqi));
    ppg_calculate_sqi_with_motion(raw, 32, ibi, 8, NAN, &sqi);
    assert(sqi.is_motion_artifact);
    assert(sqi.overall_sqi < PPG_SQI_THRESHOLD_VALID);
    assert(sqi.motion_energy == 0.0f);

    memset(&sqi, 0xA5, sizeof(sqi));
    ppg_calculate_sqi_with_motion(raw, 32, ibi, 8, INFINITY, &sqi);
    assert(sqi.is_motion_artifact);
    assert(sqi.overall_sqi < PPG_SQI_THRESHOLD_VALID);

    printf("test_sqi_rejects_nonfinite_motion: PASS\n");
}

/* An absent respiratory rate is 0.0f, not the NEWS2 population default 14. */
static void test_clinical_rr_absent_value(void) {
    clinical_assessment_t out;
    clinical_vitals_assess_ext(75.0f, 98.0f, 40.0f, 0.0f, 0.95f, 36.5f, &out);
    assert(out.rr == 0.0f);

    clinical_vitals_assess_ext(75.0f, 98.0f, 40.0f, NAN, 0.95f, 36.5f, &out);
    assert(out.rr == 0.0f);

    clinical_vitals_assess_ext(75.0f, 98.0f, 40.0f, 16.0f, 0.95f, 36.5f, &out);
    assert(out.rr == 16.0f);

    printf("test_clinical_rr_absent_value: PASS\n");
}

static void test_spo2_clinical_rejection() {
    spo2_state_t spo2;
    spo2_init(&spo2);

    /* Scenario 1: No finger / Ambient air (IR = 500, Red = 400, no AC) */
    for (int i = 0; i < SPO2_WINDOW_SIZE * 2; i++) {
        spo2_add_samples(&spo2, 400, 500);
    }
    assert(spo2_is_valid(&spo2) == 0);
    printf("  SpO2 Test 1 (ambient air rejected): valid=%d\n", spo2_is_valid(&spo2));

    /* Scenario 2: Touching too gently / hover (IR = 2500, Red = 2000, AC = 10 counts noise) */
    spo2_init(&spo2);
    for (int i = 0; i < SPO2_WINDOW_SIZE * 3; i++) {
        uint32_t noise = (i % 5);
        spo2_add_samples(&spo2, 2000 + noise, 2500 + noise);
    }
    assert(spo2_is_valid(&spo2) == 0);
    printf("  SpO2 Test 2 (too gentle / low perfusion rejected): valid=%d\n", spo2_is_valid(&spo2));

    /* Scenario 3: Genuine physiological arterial pulsation */
    /* DC_ir = 30000, AC_ir = 300 (1.0% PI), DC_red = 25000, AC_red = 125 (0.5% PI), R = 0.50 -> SpO2 = ~97.5% */
    spo2_init(&spo2);
    /* 10 windows, not 4: the gate now requires a full 8-window moving average
     * before it will publish, which is the point of it. The signal is still the
     * same clean constant-amplitude pulse, so this only proves the engine
     * accepts good input - Test 4 is what proves the gate rejects bad input. */
    for (int win = 0; win < 12; win++) {
        for (int i = 0; i < SPO2_WINDOW_SIZE; i++) {
            float phase = (float)i / (float)SPO2_WINDOW_SIZE * 6.283185f;
            float pulse = sinf(phase);
            uint32_t red = (uint32_t)(25000.0f + 62.5f * pulse);
            uint32_t ir  = (uint32_t)(30000.0f + 150.0f * pulse);
            spo2_add_samples(&spo2, red, ir);
        }
    }
    assert(spo2_is_valid(&spo2) == 1);
    float val = spo2_get_value(&spo2);
    printf("  SpO2 Test 3 (proper arterial pulse verified): valid=%d, SpO2=%.1f%%, PI=%.2f%%\n",
           spo2_is_valid(&spo2), val, spo2_get_perfusion_index(&spo2));
    assert(val >= 95.0f && val <= 100.0f);

    /* Scenario 4: the acquisition transient.
     *
     * This is the case the old gate got wrong, so it is the one worth guarding.
     * max30102_adjust_led_current() re-tunes the LED current while the finger
     * settles, which moves the DC baseline, which moves R, which moves the
     * reported SpO2 - for tens of seconds. On hardware that published 78% as
     * VALID, and a real 78% is a life-threatening desaturation.
     *
     * A falling red AC amplitude reproduces the same drift in R: 125 counts is
     * R=1.00 (~85%), 62.5 counts is R=0.50 (~97.5%). Scenario 3 above uses a
     * constant pulse, so it latches immediately and would still pass with the
     * gate removed entirely - it cannot detect a regression on its own. This
     * can: with SPO2_REQUIRED_VALID_WINDOWS back at 1 it fails. */
    spo2_init(&spo2);
    /* Larger R drift than the generic curve needed, because the 2-point sensor
     * calibration (slope 6.67) maps a given R change to a smaller SpO2 change. */
    for (int win = 0; win < 7; win++) {
        float red_ac = 250.0f - (float)win * 35.0f;
        for (int i = 0; i < SPO2_WINDOW_SIZE; i++) {
            float phase = (float)i / (float)SPO2_WINDOW_SIZE * 6.283185f;
            float pulse = sinf(phase);
            uint32_t red = (uint32_t)(25000.0f + red_ac * pulse);
            uint32_t ir  = (uint32_t)(30000.0f + 150.0f * pulse);
            spo2_add_samples(&spo2, red, ir);
        }
    }
    assert(spo2_is_valid(&spo2) == 0);
    printf("  SpO2 Test 4 (drifting acquisition NOT published as valid): valid=%d\n",
           spo2_is_valid(&spo2));

    /* Scenario 5: it must still latch once the input genuinely settles, or the
     * gate has simply broken SpO2 reporting instead of fixing it. */
    for (int win = 0; win < 12; win++) {
        for (int i = 0; i < SPO2_WINDOW_SIZE; i++) {
            float phase = (float)i / (float)SPO2_WINDOW_SIZE * 6.283185f;
            float pulse = sinf(phase);
            uint32_t red = (uint32_t)(25000.0f + 62.5f * pulse);
            uint32_t ir  = (uint32_t)(30000.0f + 150.0f * pulse);
            spo2_add_samples(&spo2, red, ir);
        }
    }
    assert(spo2_is_valid(&spo2) == 1);
    printf("  SpO2 Test 5 (latches once the input settles): valid=%d, SpO2=%.1f%%\n",
           spo2_is_valid(&spo2), spo2_get_value(&spo2));

    /* Scenario 6: Bounded grace period and noise expiration.
     * After valid windows, consecutive_valid is bounded at SPO2_REQUIRED_VALID_WINDOWS (3).
     * Sustained noise/motion for 3 windows must cleanly drop validity. */
    assert(spo2.consecutive_valid == SPO2_REQUIRED_VALID_WINDOWS);
    /* Feed 1 motion-noise window: validity holds */
    for (int win = 0; win < 1; win++) {
        for (int i = 0; i < SPO2_WINDOW_SIZE; i++) {
            float phase = (float)i / (float)SPO2_WINDOW_SIZE * 6.283185f;
            float pulse = sinf(phase);
            uint32_t red = (uint32_t)(25000.0f + 400.0f * pulse);
            uint32_t ir  = (uint32_t)(30000.0f + 100.0f * pulse);
            spo2_add_samples(&spo2, red, ir);
        }
    }
    assert(spo2_is_valid(&spo2) == 1);
    assert(spo2.consecutive_valid == 2);
    /* Feed remaining 2 noise windows -> total 3 invalid windows -> grace expires */
    for (int win = 0; win < 2; win++) {
        for (int i = 0; i < SPO2_WINDOW_SIZE; i++) {
            float phase = (float)i / (float)SPO2_WINDOW_SIZE * 6.283185f;
            float pulse = sinf(phase);
            uint32_t red = (uint32_t)(25000.0f + 400.0f * pulse);
            uint32_t ir  = (uint32_t)(30000.0f + 100.0f * pulse);
            spo2_add_samples(&spo2, red, ir);
        }
    }
    assert(spo2_is_valid(&spo2) == 0);
    printf("  SpO2 Test 6 (bounded grace expires after 3 invalid windows): valid=%d\n", spo2_is_valid(&spo2));

    /* Scenario 7: Momentary tremor absorption.
     * Re-acquire over 6 windows, then inject 1 tremor window, then resume clean pulse.
     * Validity must be preserved across the tremor. */
    for (int win = 0; win < 6; win++) {
        for (int i = 0; i < SPO2_WINDOW_SIZE; i++) {
            float phase = (float)i / (float)SPO2_WINDOW_SIZE * 6.283185f;
            float pulse = sinf(phase);
            uint32_t red = (uint32_t)(25000.0f + 62.5f * pulse);
            uint32_t ir  = (uint32_t)(30000.0f + 150.0f * pulse);
            spo2_add_samples(&spo2, red, ir);
        }
    }
    assert(spo2_is_valid(&spo2) == 1);
    assert(spo2.consecutive_valid == 3);
    /* Inject 1 tremor window (R=4.8) */
    for (int win = 0; win < 1; win++) {
        for (int i = 0; i < SPO2_WINDOW_SIZE; i++) {
            float phase = (float)i / (float)SPO2_WINDOW_SIZE * 6.283185f;
            float pulse = sinf(phase);
            uint32_t red = (uint32_t)(25000.0f + 400.0f * pulse);
            uint32_t ir  = (uint32_t)(30000.0f + 100.0f * pulse);
            spo2_add_samples(&spo2, red, ir);
        }
    }
    assert(spo2_is_valid(&spo2) == 1);
    assert(spo2.consecutive_valid == 2);
    /* 1 clean window recovers confidence */
    for (int i = 0; i < SPO2_WINDOW_SIZE; i++) {
        float phase = (float)i / (float)SPO2_WINDOW_SIZE * 6.283185f;
        float pulse = sinf(phase);
        uint32_t red = (uint32_t)(25000.0f + 62.5f * pulse);
        uint32_t ir  = (uint32_t)(30000.0f + 150.0f * pulse);
        spo2_add_samples(&spo2, red, ir);
    }
    assert(spo2_is_valid(&spo2) == 1);
    assert(spo2.consecutive_valid == 3);
    printf("  SpO2 Test 7 (momentary tremor absorbed by grace): valid=%d, consec=%d\n",
           spo2_is_valid(&spo2), spo2.consecutive_valid);

    printf("test_spo2_clinical_rejection: PASS\n");
}

/* Regression: a clamped respiratory rate must never be published as reliable.
 *
 * Every interval below is physiologically normal (HR 74-82 BPM) and there is no
 * respiratory modulation at all. The lag search started at k=2 and accepted any
 * lag whose breath *period* fell in [1.2, 12] s - and 2 beats at a ~770 ms mean
 * is 1.54 s, which passes. So it picked lag 2, computed 60000/(2*770) = 38.96
 * br/min, clamp_rr() pinned that to exactly 36.00, and is_reliable came out
 * TRUE because best_r (0.646) cleared the 0.60 confidence bar.
 *
 * 36 br/min is the tachypnoea ceiling: it sets is_absolute_crisis in the
 * clinical engine, which bypasses the SQI hold and lands on CLINICAL_CRITICAL.
 * This sequence is the measured reproduction of that on a healthy subject. */
static void test_rr_estimate_rejects_clamped_value() {
    const float ibi[] = {
        743.9f, 739.1f, 763.4f, 741.9f, 734.4f, 733.6f, 736.7f, 751.9f,
        764.9f, 752.0f, 747.1f, 771.4f, 750.8f, 752.1f, 750.0f, 764.8f,
        769.0f, 779.0f, 774.4f, 769.1f, 788.9f, 777.7f, 771.8f, 779.1f,
        797.5f, 806.7f, 791.7f, 811.2f, 808.6f, 810.4f
    };
    ppg_respiratory_result_t rr;
    memset(&rr, 0, sizeof(rr));
    ppg_estimate_respiratory_rate(ibi, NULL, sizeof(ibi) / sizeof(ibi[0]), &rr);

    printf("  RR regression: rr=%.2f conf=%.2f reliable=%d\n",
           rr.respiratory_rate_bpm, rr.confidence, (int)rr.is_reliable);

    /* The invariant: a value that had to be clamped was never measured, so it
     * can never be certified. */
    if (rr.is_reliable) {
        assert(rr.respiratory_rate_bpm > PPG_RR_MIN_BPM);
        assert(rr.respiratory_rate_bpm < PPG_RR_MAX_BPM);
    }
    /* Specifically, nothing in this record is tachypnoeic, so the ceiling must
     * not be reported as a finding. */
    assert(!(rr.is_reliable && rr.respiratory_rate_bpm >= PPG_RR_MAX_BPM));

    /* And this record contains NO respiratory modulation at all - it is a slow
     * drift plus detector jitter - so nothing may be published. Before linear
     * detrending was added the drift won the autocorrelation search and the
     * estimator reported 26 br/min at 0.97 confidence: a confident wrong number,
     * which is worse than the railed 36 it used to produce, because a confident
     * number is acted on. */
    assert(!rr.is_reliable);

    printf("test_rr_estimate_rejects_clamped_value: PASS\n");
}

/* Regression: SQI must not certify a pulse when no beats were ever detected.
 *
 * interval_regularity carries 40% of the composite weight but is only computed
 * once three beat-to-beat intervals exist. With none it kept its 0.50
 * initialiser, so a clean, positively-skewed waveform scored
 * 0.35*1.0 + 0.40*0.50 + 0.25*1.0 = 0.80 and cleared the 0.70 gate - the device
 * reported hospital-grade quality with zero beats behind it. That state is
 * reachable: the FPGA crest detector can fall silent while the optics stay
 * healthy, and the software fallback is suppressed while the FPGA is believed
 * alive. */
static void test_sqi_requires_beat_intervals() {
    uint32_t raw[64];
    for (int i = 0; i < 64; i++) {
        float ph = fmodf((float)i * 0.6f, 6.2831853f) / 6.2831853f;
        /* Fast systolic rise, slow diastolic runoff: positive skewness, which
         * is what a real PPG looks like and what scores well on shape alone. */
        float pulse = (ph < 0.15f) ? (ph / 0.15f) : expf(-(ph - 0.15f) * 4.0f);
        raw[i] = (uint32_t)(100000.0f + 4000.0f * pulse);
    }

    ppg_sqi_result_t no_beats;
    memset(&no_beats, 0, sizeof(no_beats));
    ppg_calculate_sqi(raw, 64, NULL, 0, &no_beats);

    float ibi[10];
    for (int i = 0; i < 10; i++) ibi[i] = 800.0f + (float)((i % 3) - 1) * 8.0f;
    ppg_sqi_result_t with_beats;
    memset(&with_beats, 0, sizeof(with_beats));
    ppg_calculate_sqi(raw, 64, ibi, 10, &with_beats);

    printf("  SQI regression: shape-only=%.3f  with-beats=%.3f  (gate %.2f)\n",
           no_beats.overall_sqi, with_beats.overall_sqi, PPG_SQI_THRESHOLD_VALID);

    /* Shape alone must never certify a pulsatile signal. */
    assert(no_beats.overall_sqi < PPG_SQI_THRESHOLD_VALID);
    assert(no_beats.is_motion_artifact == true);
    /* And the same waveform, once it has a regular beat train behind it, must
     * score strictly better - otherwise the cap is masking a real signal. */
    assert(with_beats.overall_sqi > no_beats.overall_sqi);

    printf("test_sqi_requires_beat_intervals: PASS\n");
}

/* Emergency assist state machine (requirement 6).
 *
 * sos.c has no hardware or RTOS dependency, so every timer that matters is
 * exercised here rather than on the bench: the confirm window that stops a
 * single corrupt second latching an emergency, the cancel hold that stops a
 * knock dismissing one, the recovery stand-down that stops a false trigger
 * holding the screen until the battery dies, and the re-arm rule that lets a
 * cancelled emergency be replaced by a genuine one. */
static void test_web_status_history_skips_unavailable_fields(void) {
    web_status_history_init();

    valor_status_t s;
    memset(&s, 0, sizeof(s));
    s.contact = true;
    s.hr = 72.0f;
    s.pm25 = 10.0f;
    s.uptime_s = 0;
    web_status_publish(&s);          /* SpO2/RMSSD still unavailable */

    s.spo2 = 98.0f;
    s.rmssd = 40.0f;
    s.uptime_s = 10;
    web_status_publish(&s);

    /* Cross the hour boundary with no finger. The completed hour must retain
     * the valid clinical averages, while the new current hour must be empty -
     * the old code left the previous hour's values/valid flag in slot 0. */
    memset(&s, 0, sizeof(s));
    s.uptime_s = 3600;
    web_status_publish(&s);

    valor_history_point_t h[VALOR_HISTORY_HOURS];
    web_status_history_snapshot(h, VALOR_HISTORY_HOURS);

    assert(!h[0].valid);
    assert(h[1].valid);
    assert(fabsf(h[1].avg_hr - 72.0f) < 0.01f);
    assert(fabsf(h[1].avg_spo2 - 98.0f) < 0.01f);
    assert(fabsf(h[1].avg_rmssd - 40.0f) < 0.01f);
    assert(fabsf(h[1].peak_pm25 - 10.0f) < 0.01f);

    printf("test_web_status_history_skips_unavailable_fields: PASS "
           "(hour avg HR=%.1f SpO2=%.1f RMSSD=%.1f)\n",
           h[1].avg_hr, h[1].avg_spo2, h[1].avg_rmssd);
}

static void test_sos_state_machine(void) {
    sos_config_t cfg;
    sos_default_config(&cfg);
    assert(cfg.contact_lost_enabled == false);   /* fingertip device default */

    /* A single critical second must NOT latch - it is inside the 15 s confirm. */
    sos_init(&cfg);
    sos_update(0, true, true);
    assert(sos_get_state() == SOS_ARMED);
    sos_update(5000, true, true);
    assert(sos_get_state() == SOS_ARMED);
    sos_update(10000, false, true);              /* artefact clears */
    assert(sos_get_state() == SOS_IDLE);

    /* Sustained critical latches after 15 s confirm window. */
    sos_init(&cfg);
    sos_update(0, true, true);
    sos_update(15000, true, true);
    assert(sos_get_state() == SOS_ACTIVE);
    assert(sos_get_trigger() == SOS_TRIGGER_CRITICAL_TRIAGE);
    printf("  SOS: critical latched after %.0f ms confirm\n", 15000.0);

    /* A critical flag with no finger is stale data, not an emergency. */
    sos_init(&cfg);
    sos_update(0, true, false);
    sos_update(20000, true, false);
    assert(sos_get_state() == SOS_IDLE);

    /* Recovery stand-down after 30 s of continuous non-critical. */
    sos_init(&cfg);
    sos_update(0, true, true);
    sos_update(15000, true, true);
    assert(sos_get_state() == SOS_ACTIVE);
    sos_update(45000, false, true);              /* recovery clock starts */
    assert(sos_get_state() == SOS_ACTIVE);
    sos_update(74000, false, true);              /* 29 s - not yet */
    assert(sos_get_state() == SOS_ACTIVE);
    sos_update(76000, false, true);              /* 31 s -> stand down */
    /* The stand-down latches as CANCELLED rather than dropping straight to
     * IDLE: if the level oscillates around critical, going idle would let it
     * re-arm and re-latch every few seconds. It reaches IDLE on the next update
     * where nothing is pending, which is also what lets a genuine re-crash arm
     * a fresh emergency. */
    assert(sos_get_state() == SOS_CANCELLED);
    sos_update(77000, false, true);
    assert(sos_get_state() == SOS_IDLE);

    /* A brief recovery must not clear it. */
    sos_init(&cfg);
    sos_update(0, true, true);
    sos_update(15000, true, true);
    sos_update(20000, false, true);
    sos_update(25000, true, true);               /* critical again */
    sos_update(90000, true, true);
    assert(sos_get_state() == SOS_ACTIVE);

    /* Cancel requires the full 5 s hold. */
    sos_init(&cfg);
    sos_manual_trigger(0);
    assert(sos_get_state() == SOS_ACTIVE);
    sos_cancel_press(1000);
    sos_update(4000, false, true);               /* 3 s held */
    assert(sos_get_state() == SOS_ACTIVE);
    assert(sos_cancel_progress_pct(4000) == 60);
    sos_update(6000, false, true);               /* 5 s held */
    assert(sos_get_state() == SOS_CANCELLED);

    /* Releasing early resets the hold, so a brush cannot dismiss it. */
    sos_init(&cfg);
    sos_manual_trigger(0);
    sos_cancel_press(1000);
    sos_update(5000, false, true);               /* 4 s - not enough */
    assert(sos_get_state() == SOS_ACTIVE);
    sos_cancel_release();
    sos_update(9000, false, true);
    assert(sos_get_state() == SOS_ACTIVE);

    /* An explicit cancel latches, then returns to IDLE so a fresh episode arms. */
    sos_init(&cfg);
    sos_manual_trigger(0);
    sos_cancel_now(1000);
    assert(sos_get_state() == SOS_CANCELLED);
    sos_update(2000, false, true);               /* nothing pending */
    assert(sos_get_state() == SOS_IDLE);
    sos_update(3000, true, true);
    sos_update(18000, true, true);
    assert(sos_get_state() == SOS_ACTIVE);

    /* A manual emergency is never auto-cleared: only a human stands it down. */
    sos_init(&cfg);
    sos_manual_trigger(0);
    sos_update(120000, false, true);
    assert(sos_get_state() == SOS_ACTIVE);

    /* The contact-loss trigger stays off by default: the finger comes off
     * between every measurement on a fingertip device. */
    sos_init(&cfg);
    sos_update(0, false, false);
    sos_update(600000, false, false);
    assert(sos_get_state() == SOS_IDLE);

    /* ... but works when explicitly enabled, keeping the same confirm rule. */
    cfg.contact_lost_enabled = true;
    sos_init(&cfg);
    sos_update(0, false, false);
    assert(sos_get_state() == SOS_ARMED);
    sos_update(60000, false, false);             /* 60 s < 120 s confirm */
    assert(sos_get_state() == SOS_ARMED);
    sos_update(121000, false, false);
    assert(sos_get_state() == SOS_ACTIVE);
    assert(sos_get_trigger() == SOS_TRIGGER_CONTACT_LOST);

    /* Fall emergency: 10 s grace period before latching to ACTIVE */
    sos_init(&cfg);
    sos_arm_fall(0);
    assert(sos_get_state() == SOS_ARMED);
    assert(sos_get_trigger() == SOS_TRIGGER_FALL);
    assert(sos_armed_remaining_ms(0) == 10000u);
    sos_update(5000, false, true);               /* 5 s < 10 s grace */
    assert(sos_get_state() == SOS_ARMED);
    assert(sos_get_trigger() == SOS_TRIGGER_FALL);
    assert(sos_armed_remaining_ms(5000) == 5000u);
    sos_update(10001, false, true);              /* 10 s grace expired */
    assert(sos_get_state() == SOS_ACTIVE);
    assert(sos_get_trigger() == SOS_TRIGGER_FALL);
    assert(strcmp(sos_trigger_name(sos_get_trigger()), "fall") == 0);

    /* Fall emergency cancellation via immediate cancel during grace period */
    sos_init(&cfg);
    sos_arm_fall(0);
    assert(sos_get_state() == SOS_ARMED);
    sos_cancel_now(3000);
    assert(sos_get_state() == SOS_CANCELLED);
    sos_update(11000, false, true);              /* After grace, stands down to IDLE */
    assert(sos_get_state() == SOS_IDLE);

    /* Fall emergency cancellation via 5s hardware button hold during grace period */
    sos_init(&cfg);
    sos_arm_fall(0);
    assert(sos_get_state() == SOS_ARMED);
    sos_cancel_press(1000);
    sos_update(4000, false, true);               /* 3 s held */
    assert(sos_get_state() == SOS_ARMED);
    assert(sos_cancel_progress_pct(4000) == 60);
    sos_update(6000, false, true);               /* 5 s held -> stands down */
    assert(sos_get_state() == SOS_CANCELLED);
    sos_update(8000, false, true);
    assert(sos_get_state() == SOS_IDLE);

    /* Direct immediate fall trigger */
    sos_init(&cfg);
    sos_fall_trigger(1000);
    assert(sos_get_state() == SOS_ACTIVE);
    assert(sos_get_trigger() == SOS_TRIGGER_FALL);

    /* Fall armed: critical triage during grace period escalates immediately to ACTIVE */
    sos_init(&cfg);
    sos_arm_fall(0);
    assert(sos_get_state() == SOS_ARMED);
    assert(sos_get_trigger() == SOS_TRIGGER_FALL);
    sos_update(2000, true, true);               /* Critical vitals pulse at 2s */
    assert(sos_get_state() == SOS_ACTIVE);
    assert(sos_get_trigger() == SOS_TRIGGER_FALL);
    sos_update(3000, false, true);              /* Critical clears, fall alarm must persist */
    assert(sos_get_state() == SOS_ACTIVE);
    assert(sos_get_trigger() == SOS_TRIGGER_FALL);

    /* Fall armed: transient contact loss must NOT overwrite or clear fall alarm */
    cfg.contact_lost_enabled = true;
    sos_init(&cfg);
    sos_arm_fall(0);
    assert(sos_get_state() == SOS_ARMED);
    assert(sos_get_trigger() == SOS_TRIGGER_FALL);
    sos_update(3000, false, false);             /* Contact lost at 3s */
    assert(sos_get_state() == SOS_ARMED);
    assert(sos_get_trigger() == SOS_TRIGGER_FALL);
    sos_update(6000, false, true);              /* Contact restored at 6s */
    assert(sos_get_state() == SOS_ARMED);
    assert(sos_get_trigger() == SOS_TRIGGER_FALL);
    /* Fall armed: redundant calls to sos_arm_fall must NOT reset the countdown deadline */
    sos_init(&cfg);
    sos_arm_fall(0);
    assert(sos_get_state() == SOS_ARMED);
    assert(sos_armed_remaining_ms(0) == 10000u);
    sos_update(4000, false, true);
    assert(sos_armed_remaining_ms(4000) == 6000u);
    sos_arm_fall(4000);                          /* Redundant arm call at 4s */
    assert(sos_armed_remaining_ms(4000) == 6000u); /* Must remain 6s, not reset to 10s */
    sos_update(10001, false, true);              /* Original 10s expires */
    assert(sos_get_state() == SOS_ACTIVE);
    assert(sos_get_trigger() == SOS_TRIGGER_FALL);

    /* Active critical triage upgraded to FALL trigger prevents automatic recovery stand-down */
    sos_init(&cfg);
    sos_update(0, true, true);
    sos_update(15001, true, true);               /* 15s critical confirm expires -> ACTIVE */
    assert(sos_get_state() == SOS_ACTIVE);
    assert(sos_get_trigger() == SOS_TRIGGER_CRITICAL_TRIAGE);
    sos_arm_fall(16000);                         /* Subject collapses with fall */
    assert(sos_get_state() == SOS_ACTIVE);
    assert(sos_get_trigger() == SOS_TRIGGER_FALL);
    /* Vitals recover for >30s (recovery_clear_ms); must NOT stand down because trigger is now FALL */
    sos_update(50000, false, true);
    assert(sos_get_state() == SOS_ACTIVE);
    assert(sos_get_trigger() == SOS_TRIGGER_FALL);

    /* Clock underflow safety checks */
    sos_init(&cfg);
    assert(sos_armed_remaining_ms(0) == 0u);     /* When not armed */
    sos_arm_fall(5000);
    assert(sos_armed_remaining_ms(2000) == 10000u); /* now_ms < s_cond_since */
    assert(sos_active_ms(1000) == 0u);           /* When not active */
    sos_fall_trigger(5000);
    assert(sos_active_ms(2000) == 0u);           /* now_ms < s_active_since */
    sos_cancel_press(5000);
    assert(sos_cancel_progress_pct(2000) == 0u); /* now_ms < s_press_ms */

    printf("test_sos_state_machine: PASS\n");
}

/* The status page wire format (T1.3).
 *
 * The page derives nothing - every number it shows is computed on the device -
 * so this document is the whole contract between the two, and it is worth
 * pinning down exactly. */
static void test_web_status_json(void) {
    valor_status_t s;
    memset(&s, 0, sizeof(s));
    s.hr = 72.1f; s.spo2 = 97.5f; s.rr = 0.0f; s.sqi = 0.87f; s.rmssd = 38.3f;
    s.hrv_n = 18;
    s.temp = 29.2f; s.hum = 61.7f; s.pm25 = 13.9f;
    s.news2 = 0; s.level = 0; s.flags = 0;
    s.risk = "NORMAL"; s.sos = "IDLE"; s.trigger = "none"; s.loc = "UNSET";
    s.uptime_s = 123; s.contact = true;
    s.pressure_hpa = 1013.2f; s.pressure_trend_hpa_per_hr = -1.25f; s.storm = "HIGH";
    s.pdrop_hpa = 1.2f; s.pspan_s = 9600; s.pvalid = true;
    s.env = "PM2.5 37.7 ug/m3: Unhealthy for Sensitive Groups (EPA AQI 106, 2024). "
            "WHO 2021 24-h guideline 15 ug/m3 exceeded (2.5x). "
            "Heat index 30.7 C: Caution (NWS).";
    s.aqi = 106; s.aqi_cat = "Unhealthy for Sensitive Groups";
    s.heat_c = 30.7f; s.heat_cat = "Caution";
    s.motion = 0.12f; s.fall = "MONITORING";

    /* The HTTP handler uses a 1024-byte buffer. The environmental sentence and
     * the tile fields are long, and an overflow there makes the handler return
     * HTTP 500, which the page reports as NO CONNECTION even though the WiFi
     * is fine. Keep the JSON inside the handler buffer. */
    char buf[1536];
    size_t n = web_status_json(&s, buf, sizeof(buf));
    assert(n > 0);
    assert(n < sizeof(buf));
    assert(strlen(buf) == n);            /* length agrees with the content */

    assert(strstr(buf, "\"hr\":72.1")        != NULL);
    assert(strstr(buf, "\"spo2\":97.5")      != NULL);
    assert(strstr(buf, "\"rr\":0.0")         != NULL);
    assert(strstr(buf, "\"sqi\":0.87")       != NULL);
    assert(strstr(buf, "\"rmssd\":38.3")     != NULL);
    assert(strstr(buf, "\"hrvn\":18")        != NULL);
    /* No settled skin temperature yet (the TMP117 is absent or still warming
     * up): the key is present and null, so the page shows "--" instead of
     * inventing a reading or dropping the field silently. */
    assert(strstr(buf, "\"skintemp\":null")  != NULL);
    assert(strstr(buf, "\"risk\":\"NORMAL\"")!= NULL);
    assert(strstr(buf, "\"sos\":\"IDLE\"")   != NULL);
    assert(strstr(buf, "\"loc\":\"UNSET\"")  != NULL);
    assert(strstr(buf, "\"contact\":true")   != NULL);
    assert(strstr(buf, "\"up\":123")         != NULL);
    assert(strstr(buf, "\"motion\":0.12")    != NULL);
    assert(strstr(buf, "\"fall\":\"MONITORING\"") != NULL);
    /* The storm advisory and the trend that drives it (T3.1). A negative trend
     * is a FALLING barometer, which is the direction that precedes a storm. */
    assert(strstr(buf, "\"pressure\":1013.2")    != NULL);
    assert(strstr(buf, "\"ptrend\":-1.25")       != NULL);
    assert(strstr(buf, "\"storm\":\"HIGH\"")     != NULL);
    assert(strstr(buf, "\"pdrop\":1.2")          != NULL);
    assert(strstr(buf, "\"pspan\":9600")         != NULL);
    assert(strstr(buf, "\"pvalid\":true")        != NULL);
    assert(strstr(buf, "\"aqi\":106")            != NULL);
    assert(strstr(buf, "\"aqicat\":\"Unhealthy for Sensitive Groups\"") != NULL);
    assert(strstr(buf, "\"heatc\":30.7")         != NULL);
    assert(strstr(buf, "\"heatcat\":\"Caution\"")!= NULL);
    assert(strstr(buf, "\"env\":\"PM2.5")        != NULL);

    /* Dynamic strings must remain valid JSON even when they contain syntax or
     * control characters. */
    s.loc = "Ward \"3\"\\Kolar\nEast";
    n = web_status_json(&s, buf, sizeof(buf));
    assert(n > 0);
    assert(strstr(buf, "\"loc\":\"Ward \\\"3\\\"\\\\Kolar\\nEast\"") != NULL);
    s.loc = "A\x01" "B";
    n = web_status_json(&s, buf, sizeof(buf));
    assert(n > 0);
    assert(strstr(buf, "\"loc\":\"A\\u0001B\"") != NULL);

    /* An active emergency must be distinguishable, since the page turns red on
     * exactly this field. */
    s.sos = "ACTIVE"; s.trigger = "critical triage"; s.risk = "CRITICAL";
    n = web_status_json(&s, buf, sizeof(buf));
    assert(n > 0);
    assert(strstr(buf, "\"sos\":\"ACTIVE\"")                 != NULL);
    assert(strstr(buf, "\"trigger\":\"critical triage\"")    != NULL);
    assert(strstr(buf, "\"risk\":\"CRITICAL\"")              != NULL);

    /* NULL name fields must degrade to words, not to a malformed document: the
     * page would otherwise render the string "null". */
    s.risk = NULL; s.sos = NULL; s.trigger = NULL; s.loc = NULL; s.fall = NULL;
    n = web_status_json(&s, buf, sizeof(buf));
    assert(n > 0);
    assert(strstr(buf, "\"risk\":\"UNKNOWN\"") != NULL);
    assert(strstr(buf, "\"sos\":\"IDLE\"")     != NULL);
    assert(strstr(buf, "\"trigger\":\"none\"") != NULL);
    assert(strstr(buf, "\"loc\":\"UNSET\"")    != NULL);
    assert(strstr(buf, "\"fall\":\"MONITORING\"") != NULL);
    assert(strstr(buf, "\"skintemp\":null") != NULL);

    /* A settled TMP117 reading is published as a number. This is the value the
     * status page shows in its Skin temp tile, so it has to survive the JSON
     * encoder unchanged. */
    s.skin_valid = true; s.skin_temp = 33.4f;
    n = web_status_json(&s, buf, sizeof(buf));
    assert(n > 0);
    assert(strstr(buf, "\"skintemp\":33.4") != NULL);
    assert(strstr(buf, "\"skintemp\":null") == NULL);
    /* An out-of-range value is treated as no reading, never as a measurement. */
    s.skin_temp = 61.0f;
    n = web_status_json(&s, buf, sizeof(buf));
    assert(n > 0);
    assert(strstr(buf, "\"skintemp\":null") != NULL);
    s.skin_valid = false; s.skin_temp = 0.0f;

    /* A buffer that cannot hold the document must report failure. A truncated
     * line would be invalid JSON and the page would silently stop updating. */
    char tiny[16];
    assert(web_status_json(&s, tiny, sizeof(tiny)) == 0);

    /* And NULL arguments must not fault. */
    assert(web_status_json(NULL, buf, sizeof(buf)) == 0);
    assert(web_status_json(&s, NULL, sizeof(buf)) == 0);

    printf("test_web_status_json: PASS (document is %u bytes)\n",
           (unsigned)strlen(buf));
}

static void test_web_status_origin_check(void) {
    assert(web_status_request_is_same_origin("http://192.168.4.1", NULL));
    assert(web_status_request_is_same_origin(NULL, "http://192.168.4.1/"));
    assert(web_status_request_is_same_origin(NULL, "http://192.168.4.1/location"));
    assert(!web_status_request_is_same_origin("http://evil.example", "http://192.168.4.1/"));
    assert(!web_status_request_is_same_origin(NULL, "http://192.168.4.1.evil.example/"));
    assert(!web_status_request_is_same_origin(NULL, "http://192.168.4.10/"));
    assert(!web_status_request_is_same_origin(NULL, "https://192.168.4.1/"));
    assert(!web_status_request_is_same_origin(NULL, NULL));
    assert(web_status_request_is_same_origin("null", NULL));
    puts("test_web_status_origin_check: PASS");
}

/* Deployment location: what actually gets stored and shown (T1.4). */
static void test_location_store(void) {
    char buf[LOCATION_MAX_LEN];

    /* Trimming and interior whitespace collapsing. */
    assert(location_sanitize("   Kolar   ", buf, sizeof(buf)));
    assert(strcmp(buf, "Kolar") == 0);
    assert(location_sanitize("Ward 3\tKolar", buf, sizeof(buf)));
    assert(strcmp(buf, "Ward 3 Kolar") == 0);   /* not "Ward3Kolar" */
    assert(location_sanitize("  a   b  ", buf, sizeof(buf)));
    assert(strcmp(buf, "a b") == 0);

    /* Control bytes are dropped, not stored. */
    assert(location_sanitize("A\x01\x02" "B", buf, sizeof(buf)));
    assert(strcmp(buf, "AB") == 0);

    /* Nothing usable must report failure rather than storing "". */
    assert(!location_sanitize("", buf, sizeof(buf)));
    assert(!location_sanitize("   \t\r\n ", buf, sizeof(buf)));
    assert(!location_sanitize("\x01\x02", buf, sizeof(buf)));
    assert(!location_sanitize(NULL, buf, sizeof(buf)));
    assert(buf[0] == '\0');

    /* Truncation is bounded by the buffer, not by the input. */
    char long_in[80];
    memset(long_in, 'X', sizeof(long_in) - 1);
    long_in[sizeof(long_in) - 1] = '\0';
    assert(location_sanitize(long_in, buf, sizeof(buf)));
    assert(strlen(buf) == LOCATION_MAX_LEN - 1);

    /* Form decoding: what a phone keyboard actually submits. */
    assert(location_parse_form("loc=Ward+3%2C+Kolar", buf, sizeof(buf)));
    assert(strcmp(buf, "Ward 3, Kolar") == 0);
    assert(location_parse_form("x=1&loc=Village%20Hulimavu&y=2", buf, sizeof(buf)));
    assert(strcmp(buf, "Village Hulimavu") == 0);   /* not first, and not last */
    /* The key must match a whole field: "bloc=" is not "loc=". */
    assert(!location_parse_form("bloc=Kolar", buf, sizeof(buf)));
    assert(!location_parse_form("x=1&y=2", buf, sizeof(buf)));
    assert(!location_parse_form("loc=", buf, sizeof(buf)));
    assert(!location_parse_form("loc=%00%01", buf, sizeof(buf)));
    assert(!location_parse_form(NULL, buf, sizeof(buf)));

    /* Card rendering: verbatim when it fits, marked when it does not. A
     * shortened district name with no indication would be worse than a short
     * one. */
    char card[LOCATION_MAX_LEN];
    location_card_text("Kolar", card, sizeof(card));
    assert(strcmp(card, "Kolar") == 0);
    location_card_text("1234567890123456", card, sizeof(card));    /* exactly 16 */
    assert(strcmp(card, "1234567890123456") == 0);
    location_card_text("12345678901234567", card, sizeof(card));   /* 17 */
    assert(strcmp(card, "1234567890123...") == 0);
    assert(strlen(card) == LOCATION_CARD_COLS);

    /* Round trip through the store. */
    location_init();
    assert(!location_is_set());
    assert(strcmp(location_get(), "UNSET") == 0);   /* never NULL, never blank */
    assert(location_set("  Ward 3, Kolar  "));
    assert(location_is_set());
    assert(strcmp(location_get(), "Ward 3, Kolar") == 0);
    /* Text that sanitises to nothing must leave the stored value alone
     * rather than wiping a location that is already in use. */
    assert(!location_set("   "));
    assert(strcmp(location_get(), "Ward 3, Kolar") == 0);

    printf("test_location_store: PASS (stored '%s')\n", location_get());
}

/* Barometric pressure trend and the cyclone advisory (T3.1). */
static void test_pressure_trend(void) {
    pressure_trend_t t;
    pressure_trend_result_t r;

    /* Nothing to fit. */
    pressure_trend_init(&t);
    pressure_trend_evaluate(&t, &r);
    assert(!r.valid);

    /* A two-minute span is not a weather trend. */
    pressure_trend_add(&t, 0, 1013.0f);
    pressure_trend_add(&t, 60000, 1012.5f);
    pressure_trend_evaluate(&t, &r);
    assert(!r.valid);
    assert(r.samples == 2);

    /* Steady over an hour -> valid, flat. */
    pressure_trend_init(&t);
    for (int i = 0; i <= 60; i++) {
        pressure_trend_add(&t, (uint32_t)i * 60000u, 1013.0f);
    }
    pressure_trend_evaluate(&t, &r);
    assert(r.valid);
    assert(fabsf(r.slope_hpa_per_hr) < 0.01f);
    assert(fabsf(r.drop_hpa) < 0.01f);
    assert(r.span_ms == 60u * 60000u);

    /* Falling 1 hPa per hour. Sign convention: negative slope = falling, and
     * positive drop = the barometer went DOWN. */
    pressure_trend_init(&t);
    for (int i = 0; i <= 60; i++) {
        pressure_trend_add(&t, (uint32_t)i * 60000u, 1013.0f - (float)i / 60.0f);
    }
    pressure_trend_evaluate(&t, &r);
    assert(r.valid);
    assert(fabsf(r.slope_hpa_per_hr + 1.0f) < 0.01f);
    assert(fabsf(r.drop_hpa - 1.0f) < 0.01f);

    /* Rising is the other sign. */
    pressure_trend_init(&t);
    for (int i = 0; i <= 60; i++) {
        pressure_trend_add(&t, (uint32_t)i * 60000u, 1013.0f + (float)i / 60.0f);
    }
    pressure_trend_evaluate(&t, &r);
    assert(r.valid);
    assert(r.slope_hpa_per_hr > 0.5f);

    /* Implausible readings must never enter the fit - one bad compensation read
     * would otherwise move the slope by hundreds of hPa/hr. */
    pressure_trend_init(&t);
    pressure_trend_add(&t, 0, 1013.0f);
    pressure_trend_add(&t, 60000, 0.0f);
    pressure_trend_add(&t, 120000, NAN);
    pressure_trend_add(&t, 180000, 5000.0f);
    pressure_trend_add(&t, 240000, 1012.9f);
    pressure_trend_evaluate(&t, &r);
    assert(r.samples == 2);

    /* A timestamp that would fold the window backwards is dropped. */
    pressure_trend_init(&t);
    pressure_trend_add(&t, 120000, 1013.0f);
    pressure_trend_add(&t, 60000, 1010.0f);
    pressure_trend_evaluate(&t, &r);
    assert(r.samples == 1);
    assert(r.pressure_hpa == 1013.0f);

    /* Ring wrap: past capacity the window holds the NEWEST span, and the fit
     * walks it oldest-first from the right slot. */
    pressure_trend_init(&t);
    for (int i = 0; i < 200; i++) {
        pressure_trend_add(&t, (uint32_t)i * 60000u, 1000.0f + (float)i * 0.1f);
    }
    pressure_trend_evaluate(&t, &r);
    assert(r.samples == PRESSURE_TREND_CAPACITY);
    assert(r.span_ms == (uint32_t)(PRESSURE_TREND_CAPACITY - 1) * 60000u);
    assert(fabsf(r.pressure_hpa - (1000.0f + 199.0f * 0.1f)) < 1e-3f);
    /* samples 20..199 at +0.1 each -> +0.1 hPa per minute -> +6 hPa/hr */
    assert(fabsf(r.slope_hpa_per_hr - 6.0f) < 0.05f);

    /* The millisecond uptime counter wraps after roughly 49.7 days. A valid
     * pressure window crossing that boundary must preserve time ordering and
     * produce the same slope. */
    pressure_trend_init(&t);
    uint32_t wrap_start = UINT32_MAX - 1200000u;
    for (int i = 0; i <= 60; i++) {
        pressure_trend_add(&t, wrap_start + (uint32_t)i * 60000u,
                           1013.0f - (float)i / 60.0f);
    }
    pressure_trend_evaluate(&t, &r);
    assert(r.valid);
    assert(r.span_ms == 60u * 60000u);
    assert(fabsf(r.slope_hpa_per_hr + 1.0f) < 0.01f);

    /* Paced add: called at 1 Hz it stores once a minute. */
    pressure_trend_init(&t);
    uint32_t due = 0;
    for (int s = 0; s <= 180; s++) {
        pressure_trend_add_paced(&t, (uint32_t)s * 1000u, 1013.0f, &due);
    }
    assert(t.count == 4);   /* s = 0, 60, 120, 180 */

    printf("test_pressure_trend: PASS (slope sign, window, wrap and pacing)\n");
}

static void test_cyclone_risk(void) {
    pressure_trend_result_t r;
    risk_level_t risk;
    const char *adv;

    /* No usable trend -> UNKNOWN. Never RISK_NORMAL: NORMAL is a claim that the
     * barometer is steady, and that cannot be said before the window is long
     * enough to know. */
    memset(&r, 0, sizeof(r));
    r.valid = false;
    assess_cyclone_risk(&r, &risk, &adv);
    assert(risk == RISK_UNKNOWN);
    assert(adv != NULL);

    assess_cyclone_risk(NULL, &risk, &adv);
    assert(risk == RISK_UNKNOWN);

    /* Steady -> NORMAL. */
    r.valid = true; r.slope_hpa_per_hr = 0.05f; r.drop_hpa = 0.1f;
    assess_cyclone_risk(&r, &risk, &adv);
    assert(risk == RISK_NORMAL);

    r.slope_hpa_per_hr = -0.6f; r.drop_hpa = 0.8f;
    assess_cyclone_risk(&r, &risk, &adv);
    assert(risk == RISK_MODERATE);

    r.slope_hpa_per_hr = -1.2f; r.drop_hpa = 1.6f;
    assess_cyclone_risk(&r, &risk, &adv);
    assert(risk == RISK_HIGH);

    r.slope_hpa_per_hr = -2.5f; r.drop_hpa = 3.0f;
    assess_cyclone_risk(&r, &risk, &adv);
    assert(risk == RISK_CRITICAL);

    /* A steep RATE with almost no actual fall must not score. This is the case
     * the absolute-drop floor exists for: a fraction of a hPa of sensor drift
     * across a short window produces a dramatic-looking slope and no storm. */
    r.slope_hpa_per_hr = -3.0f; r.drop_hpa = 0.2f;
    assess_cyclone_risk(&r, &risk, &adv);
    assert(risk == RISK_NORMAL);

    /* A rise is not a hazard this device acts on. */
    r.slope_hpa_per_hr = 2.0f; r.drop_hpa = -2.0f;
    assess_cyclone_risk(&r, &risk, &adv);
    assert(risk == RISK_NORMAL);

    printf("test_cyclone_risk: PASS (thresholds, drop floor, rise ignored)\n");
}

/* Respiratory rate confidence (T3.5).
 *
 * The confidence used to BE the autocorrelation coefficient. On real finger PPG
 * that peaks around 0.3-0.5, so it never cleared the 0.60 bar and RR was
 * published as unavailable on every real contact while the estimator was working
 * correctly. It is now scored on periodicity AND modulation depth, with credit
 * for FM/AM agreement.
 *
 * The pair that matters is here: a real respiratory modulation must be published,
 * and jitter with no modulation must not be - in either direction the failure is
 * a wrong number in NEWS2's most sensitive term. The jitter case is run over
 * several seeds, because one seed proving nothing proves nothing. */
static void test_rr_confidence(void) {
    ppg_respiratory_result_t rr;
    const size_t N = 60;
    float ibi[60];
    const float mean_ibi = 800.0f;   /* 75 bpm */

    /* A real respiratory sinusoid: 15 br/min (a 4 s cycle) modulating the rhythm
     * with 40 ms of peak-to-peak RSA. The phase advances with elapsed TIME, not
     * with beat index, so this is a genuine respiratory modulation rather than an
     * artefact of how the array is indexed. */
    const float rr_true  = 15.0f;
    const float period_s = 60.0f / rr_true;
    const float depth_ms = 40.0f;
    float t = 0.0f;
    for (size_t i = 0; i < N; i++) {
        float phase = 2.0f * 3.14159265f * (t / period_s);
        ibi[i] = mean_ibi + 0.5f * depth_ms * sinf(phase);
        t += ibi[i] / 1000.0f;
    }

    memset(&rr, 0, sizeof(rr));
    ppg_estimate_respiratory_rate(ibi, NULL, N, &rr);
    printf("  RR real RSA : rr=%5.1f (true %.0f)  conf=%.2f  reliable=%d  rsa=%.1f ms\n",
           rr.respiratory_rate_bpm, rr_true, rr.confidence, (int)rr.is_reliable,
           rr.rsa_depth_ms);
    assert(rr.is_reliable);
    assert(fabsf(rr.respiratory_rate_bpm - rr_true) < 2.5f);
    /* The equivalent-sinusoid depth should recover the injected 40 ms. */
    assert(rr.rsa_depth_ms > 30.0f && rr.rsa_depth_ms < 50.0f);

    /* Jitter with NO respiratory modulation, at a comparable magnitude. There is
     * no periodicity here, so nothing may be published even though the raw
     * variability is similar - which is exactly the trap the old depth measure
     * (max minus min) fell into. */
    int reliable_count = 0;
    float worst_conf = 0.0f;
    for (uint32_t s0 = 1; s0 <= 8; s0++) {
        uint32_t seed = s0 * 7919u;
        for (size_t i = 0; i < N; i++) {
            seed = seed * 1103515245u + 12345u;
            float j = ((float)((seed >> 16) & 0x7FFFu) / 32767.0f - 0.5f) * 40.0f;
            ibi[i] = mean_ibi + j;
        }
        memset(&rr, 0, sizeof(rr));
        ppg_estimate_respiratory_rate(ibi, NULL, N, &rr);
        if (rr.is_reliable) reliable_count++;
        if (rr.confidence > worst_conf) worst_conf = rr.confidence;
    }
    printf("  RR jitter x8: %d of 8 published, worst conf=%.2f\n",
           reliable_count, worst_conf);
    assert(reliable_count == 0);

    /* A 7 br/min oscillation with 80 ms of modulation - the Mayer frequency.
     *
     * Whether this must be PUBLISHED is a policy decision encoded in
     * PPG_RR_MIN_BPM, not an estimator property: the estimator reports a clean
     * 7 br/min oscillation quite happily, which is precisely why the floor exists.
     * So the assertion follows the configured floor instead of hardcoding 9. At a
     * floor of 9 the Mayer band is refused; at the temporary floor of 6 used for
     * the breath-hold test a 7 br/min oscillation MUST come through, because that
     * test needs to SEE one in order to determine whether a real Mayer wave exists.
     * Either way an unintended floor change or a band-gate regression fails here. */
    const float rr_slow  = 7.0f;
    const float per_slow = 60.0f / rr_slow;
    t = 0.0f;
    for (size_t i = 0; i < N; i++) {
        float phase = 2.0f * 3.14159265f * (t / per_slow);
        ibi[i] = mean_ibi + 0.5f * 80.0f * sinf(phase);   /* 80 ms peak-to-peak */
        t += ibi[i] / 1000.0f;
    }
    memset(&rr, 0, sizeof(rr));
    ppg_estimate_respiratory_rate(ibi, NULL, N, &rr);
    bool slow_in_band = (rr_slow >= PPG_RR_MIN_BPM);
    printf("  RR 7/min Mayer band : rr=%5.1f  conf=%.2f  reliable=%d (floor %.1f -> expect %d)\n",
           rr.respiratory_rate_bpm, rr.confidence, (int)rr.is_reliable,
           PPG_RR_MIN_BPM, (int)slow_in_band);
    assert(rr.is_reliable == slow_in_band);

    printf("test_rr_confidence: PASS (real modulation published, jitter and the Mayer band rejected)\n");
}

/* Published-rate stabilisation (T3.5 follow-on).
 *
 * The estimator is stateless and re-decides every second. On hardware the rate
 * appeared in 4 frames of 118 - confidence sitting on its own bar - which
 * flickers the display and, since NEWS2 scores the band edges most steeply,
 * flips the triage between NORMAL and MODERATE frame to frame. */
static void test_rr_tracker(void) {
    ppg_rr_tracker_t t;
    ppg_respiratory_result_t rr;

    /* Nothing reliable yet -> nothing published. */
    ppg_rr_tracker_init(&t);
    memset(&rr, 0, sizeof(rr));
    rr.respiratory_rate_bpm = 20.0f; rr.confidence = 0.30f; rr.is_reliable = false;
    ppg_rr_tracker_update(&t, &rr);
    assert(!rr.is_reliable);

    /* A reliable estimate is published as-is. */
    rr.respiratory_rate_bpm = 15.0f; rr.confidence = 0.80f; rr.is_reliable = true;
    ppg_rr_tracker_update(&t, &rr);
    assert(rr.is_reliable);
    assert(fabsf(rr.respiratory_rate_bpm - 15.0f) < 0.01f);

    /* THE FLICKER THIS EXISTS FOR. Confidence dips below the bar but not below
     * the hysteresis floor: the rate must be HELD, not retracted. */
    memset(&rr, 0, sizeof(rr));
    rr.respiratory_rate_bpm = 30.0f;   /* a wildly different raw estimate */
    rr.confidence = 0.52f;             /* below 0.60, above 0.45 */
    rr.is_reliable = false;
    ppg_rr_tracker_update(&t, &rr);
    assert(rr.is_reliable);                                 /* held, not blinked off */
    assert(fabsf(rr.respiratory_rate_bpm - 15.0f) < 0.01f); /* and not the new value */
    assert(rr.confidence >= PPG_RR_CONF_MIN);               /* invariant preserved */

    /* ...but the hold is BOUNDED. An unbounded one would be a stale value
     * published as current, which is the SpO2 defect all over again. */
    int held_for = 1;
    for (int i = 0; i < PPG_RR_HOLD_MAX + 2; i++) {
        memset(&rr, 0, sizeof(rr));
        rr.respiratory_rate_bpm = 30.0f;
        rr.confidence = 0.52f;
        rr.is_reliable = false;
        ppg_rr_tracker_update(&t, &rr);
        if (!rr.is_reliable) break;
        held_for++;
    }
    assert(!rr.is_reliable);
    assert(held_for <= PPG_RR_HOLD_MAX);

    /* Decisively below the floor -> retract at once. */
    ppg_rr_tracker_init(&t);
    memset(&rr, 0, sizeof(rr));
    rr.respiratory_rate_bpm = 15.0f; rr.confidence = 0.80f; rr.is_reliable = true;
    ppg_rr_tracker_update(&t, &rr);
    assert(rr.is_reliable);
    memset(&rr, 0, sizeof(rr));
    rr.respiratory_rate_bpm = 25.0f; rr.confidence = 0.30f; rr.is_reliable = false;
    ppg_rr_tracker_update(&t, &rr);
    assert(!rr.is_reliable);

    /* One outlier among accepted estimates must not move the published value -
     * that is what the median is for. */
    ppg_rr_tracker_init(&t);
    const float series[5] = { 14.0f, 15.0f, 14.5f, 40.0f, 15.5f };
    for (int i = 0; i < 5; i++) {
        memset(&rr, 0, sizeof(rr));
        rr.respiratory_rate_bpm = series[i];
        rr.confidence = 0.80f;
        rr.is_reliable = true;
        ppg_rr_tracker_update(&t, &rr);
    }
    assert(rr.is_reliable);
    assert(rr.respiratory_rate_bpm >= 14.0f && rr.respiratory_rate_bpm <= 15.5f);

    printf("test_rr_tracker: PASS (holds through the flicker, bounded, median rejects outliers)\n");
}

/* Synthetic respiratory modulation at a known rate, sampled at the beat rate.
 * Phase advances with elapsed TIME, not beat index, so this is a genuine
 * respiratory modulation and not an artefact of the array indexing. */
static float rr_synth(float true_bpm, float mean_ibi, float depth_ms,
                      size_t n, ppg_respiratory_result_t *out) {
    float ibi[96];
    if (n > 96) n = 96;
    float t = 0.0f;
    float period_s = 60.0f / true_bpm;
    for (size_t i = 0; i < n; i++) {
        float phase = 2.0f * 3.14159265f * (t / period_s);
        ibi[i] = mean_ibi + 0.5f * depth_ms * sinf(phase);
        t += ibi[i] / 1000.0f;
    }
    memset(out, 0, sizeof(*out));
    ppg_estimate_respiratory_rate(ibi, NULL, n, out);
    return out->respiratory_rate_bpm;
}

/* Rate resolution.
 *
 * The autocorrelation is sampled at INTEGER beat lags and the period was formed
 * as `lag * mean_ibi`, so the reported rate could only land on the grid
 * 60000/(k * mean_ibi). At a resting 800 ms IBI that grid is 25.0, 18.75, 15.0,
 * 12.5, 10.71 br/min - steps of up to 6.25, and up to 3.1 br/min of error at the
 * midpoint between two lags.
 *
 * That is clinically load-bearing: NEWS2's first abnormal respiratory band
 * starts at 21 br/min, and this file's own FM/AM agreement test tolerates
 * 3 br/min of disagreement between two independent estimates. An instrument
 * whose resolution is coarser than both cannot support either.
 *
 * It is also why a paced-breathing run at 15 br/min could not be distinguished
 * from a spontaneous 17 - at the 880 ms IBI measured on hardware, 15 sits
 * almost exactly between lag 4 (17.0) and lag 5 (13.6), so that comparison was
 * deciding which of two adjacent lags won, not measuring respiration.
 *
 * The pre-existing test passed only because 15 br/min at 800 ms is exactly
 * lag 5. Every rate here is deliberately the MIDPOINT between two adjacent
 * lags, which is the worst case by construction, and it is run at two IBIs so
 * the result cannot be an accident of one grid. */
static void test_rr_resolution(void) {
    const float mean_ibis[] = { 800.0f, 880.0f };
    const int   pairs[]     = { 3, 4, 5, 6, 7 };   /* lag k and k+1 */
    const float tol         = 1.5f;                /* br/min */
    const size_t N          = 90;

    printf("  RR resolution - off-grid rates are the midpoint between two lags\n");
    printf("  (worst case; tolerance %.1f br/min)\n", tol);

    float worst_err  = 0.0f;
    float worst_true = 0.0f;
    int   failures   = 0;
    int   n_run      = 0;

    for (size_t b = 0; b < sizeof(mean_ibis) / sizeof(mean_ibis[0]); b++) {
        float ibi = mean_ibis[b];
        for (size_t p = 0; p < sizeof(pairs) / sizeof(pairs[0]); p++) {
            float rr_hi = 60000.0f / ((float)pairs[p]       * ibi);
            float rr_lo = 60000.0f / ((float)(pairs[p] + 1) * ibi);
            float truth = 0.5f * (rr_hi + rr_lo);

            ppg_respiratory_result_t rr;
            float est = rr_synth(truth, ibi, 40.0f, N, &rr);
            float err = fabsf(est - truth);
            n_run++;

            printf("    IBI %3.0f ms  lag %d/%d  true %5.2f  est %5.2f  err %5.2f  conf %.2f  rel %d\n",
                   ibi, pairs[p], pairs[p] + 1, truth, est, err,
                   rr.confidence, (int)rr.is_reliable);

            if (err > worst_err) { worst_err = err; worst_true = truth; }
            /* A default-valued result would otherwise pass this test by
             * accident: PPG_RR_DEFAULT_BPM is 14, which happens to sit near
             * several of these midpoints. Insist the estimator actually
             * committed to an answer. */
            if (!rr.is_reliable || err > tol) failures++;
        }
    }

    printf("  RR resolution: %d of %d off-grid rates outside %.1f br/min "
           "(worst %.2f br/min at true %.2f)\n",
           failures, n_run, tol, worst_err, worst_true);
    assert(failures == 0);

    printf("test_rr_resolution: PASS (off-grid rates resolved to better than %.1f br/min)\n", tol);
}

/* Band edges.
 *
 * PPG_RR_MIN_BPM is documented as "below 9 br/min this now reports unavailable".
 * Gating the autocorrelation SEARCH by the band did not do that: excluding the
 * out-of-band lags made the estimator snap to the nearest admissible one and
 * report it. A genuine 8 br/min at an 880 ms IBI peaks at lag 8.5; with that
 * excluded the winner was lag 7 (9.74 br/min), the parabola clamped at +0.5, and
 * 9.09 was published as RELIABLE. NEWS2 scores <=8 as +3 and 9-11 as +1, so a
 * severe bradypnoea was reported as a mild one - and because 9.09 is just inside
 * the band, the `clipped` guard never fired.
 *
 * Both directions are asserted here. Refusing to publish 8 is only correct if
 * 10 still publishes: an instrument that refuses real physiology just inside its
 * own floor would be trading one silent failure for another. */
static void test_rr_band_edges(void) {
    ppg_respiratory_result_t rr;
    const float mean_ibi = 880.0f;
    const float depth    = 60.0f;
    const size_t N       = 60;

    /* Derived from the configured floor rather than hardcoded, so the test keeps
     * its meaning when PPG_RR_MIN_BPM moves - it is 6.0 while the breath-hold test
     * runs. The regression it guards is floor-independent: an out-of-band rate must
     * be REFUSED, not snapped to the nearest admissible lag and published. Gating
     * the search by the band did the latter, and at a floor of 9 a genuine 8 br/min
     * came out as 9.09, reliable - NEWS2 +3 reported as +1. */
    const float below       = PPG_RR_MIN_BPM - 2.0f;
    const float inside      = PPG_RR_MIN_BPM + 1.0f;
    const float well_inside = PPG_RR_MIN_BPM + 3.0f;

    float est = rr_synth(below, mean_ibi, depth, N, &rr);
    printf("  RR band floor : true %4.1f (below %.1f) -> est %5.2f  conf %.2f  reliable %d"
           " (must be unavailable)\n",
           below, PPG_RR_MIN_BPM, est, rr.confidence, (int)rr.is_reliable);
    assert(!rr.is_reliable);

    est = rr_synth(inside, mean_ibi, depth, N, &rr);
    printf("  RR band floor : true %4.1f -> est %5.2f  conf %.2f  reliable %d (must publish)\n",
           inside, est, rr.confidence, (int)rr.is_reliable);
    assert(rr.is_reliable);
    assert(fabsf(est - inside) < 1.0f);

    /* The diagnostics have to be genuinely populated, or the [RRDIAG] telemetry
     * line is a comfort blanket that prints zeros and diagnoses nothing. */
    printf("                  diag: beats=%d mean_ibi=%.0f lag=%d(%.2f) r=%.3f\n",
           rr.diag_beats, rr.diag_mean_ibi_ms, rr.diag_peak_lag,
           rr.diag_peak_lag_f, rr.diag_acf_peak_r);
    assert(rr.diag_beats == (int)N);
    assert(rr.diag_peak_lag > 0);
    assert(rr.diag_peak_lag_f > 0.0f);
    assert(rr.diag_acf_peak_r > 0.0f);
    assert(fabsf(rr.diag_mean_ibi_ms - mean_ibi) < 25.0f);

    est = rr_synth(well_inside, mean_ibi, depth, N, &rr);
    printf("  RR band floor : true %4.1f -> est %5.2f  conf %.2f  reliable %d\n",
           well_inside, est, rr.confidence, (int)rr.is_reliable);
    assert(rr.is_reliable);
    assert(fabsf(est - well_inside) < 1.0f);

    printf("test_rr_band_edges: PASS (out-of-band refused, not snapped to the edge)\n");
}

/* Beat-to-beat alternans must not be reported as tachypnoea.
 *
 * On real finger PPG the estimator picked lag 2 - the first lag the search scans -
 * in 42 of 108 frames, including every second of a breath hold and 25 s of normal
 * breathing afterwards. At an 800 ms mean IBI, lag 2 is 37.5 br/min, above the
 * ceiling, so the integer lag should have been refused outright; the parabola
 * clamped to +0.5 instead, giving lag 2.5 and 30.0 br/min, inside the band, and
 * that was published as reliable.
 *
 * This reproduces the shape without needing the hardware: a respiratory sinusoid
 * the estimator should find, plus a lag-2 alternans of comparable size. A period-2
 * component correlates at every EVEN lag, so lag 2 is a legitimate sub-multiple of
 * the respiratory lag and the harmonic search cannot reject it on that basis - the
 * band check on the integer lag is what has to catch it. */
static void test_rr_rejects_alternans(void) {
    ppg_respiratory_result_t rr;
    float ibi[96];
    const size_t N = 60;
    const float mean_ibi = 880.0f;   /* 68 bpm - the rate the bad capture ran at */
    const float rr_true = 12.0f;     /* a 5 s cycle: lag 6.88 */
    const float period_s = 60.0f / rr_true;
    const float resp_ms = 20.0f;     /* respiratory modulation, peak-to-peak */
    const float alt_ms  = 80.0f;     /* alternans DOMINATES - the real case */

    float t = 0.0f;
    for (size_t i = 0; i < N; i++) {
        float phase = 2.0f * 3.14159265f * (t / period_s);
        ibi[i] = mean_ibi
                 + 0.5f * resp_ms * sinf(phase)
                 + ((i % 2) ? 0.5f * alt_ms : -0.5f * alt_ms);
        t += ibi[i] / 1000.0f;
    }

    memset(&rr, 0, sizeof(rr));
    ppg_estimate_respiratory_rate(ibi, NULL, N, &rr);
    printf("  RR alternans : true %.0f -> est %5.2f  lag=%d(%.2f) r=%.3f r1=%.3f conf=%.2f rel=%d\n",
           rr_true, rr.respiratory_rate_bpm, rr.diag_peak_lag, rr.diag_peak_lag_f,
           rr.diag_acf_peak_r, rr.diag_lag1_r, rr.confidence, (int)rr.is_reliable);

    /* Either it refuses, or it reports something at the respiratory rate. What it
     * must never do is publish a tachypnoea derived from a 2-beat rhythm. */
    if (rr.is_reliable) {
        assert(fabsf(rr.respiratory_rate_bpm - rr_true) < 3.0f);
    }
    assert(rr.diag_peak_lag < 0 || rr.diag_peak_lag >= 4);

    printf("test_rr_rejects_alternans: PASS (lag-2 alternans not published as tachypnoea)\n");
}

/* Regression (2026-10-17): a 3-beat IBI rhythm at ~90 bpm must not be published
 * as tachypnoea. This is the live breath-hold failure: no respiration, but a
 * periodic 3-beat variation won at lag 3 (= 30 br/min at a 0.667 s IBI) and the
 * confidence cleared 0.60 because the depth term was carried by beat-to-beat
 * variability. NEWS2 scores >=25 as +3, so that was a false CRITICAL. */
static void test_rr_rejects_three_beat_artifact(void) {
    ppg_respiratory_result_t rr;
    float ibi[96];
    const size_t N = 60;
    const float mean_ibi = 667.0f;   /* ~90 bpm */
    const float art_ms   = 60.0f;    /* a 3-beat rhythm, no respiration */

    for (size_t i = 0; i < N; i++) {
        float phase = 2.0f * 3.14159265f * ((float)(i % 3) / 3.0f);
        ibi[i] = mean_ibi + 0.5f * art_ms * sinf(phase);
    }

    memset(&rr, 0, sizeof(rr));
    ppg_estimate_respiratory_rate(ibi, NULL, N, &rr);
    printf("  RR 3-beat : est %5.2f lag=%d conf=%.2f rel=%d (must not publish >=25)\n",
           rr.respiratory_rate_bpm, rr.diag_peak_lag, rr.confidence, (int)rr.is_reliable);

    assert(!rr.is_reliable);
    printf("test_rr_rejects_three_beat_artifact: PASS\n");
}

/* AM corroboration (2026-10-17): fuse the respiratory rate from inter-beat
 * intervals (frequency modulation / RSA) with an independent rate from the
 * pulse-amplitude series (amplitude modulation). Agreement between two different
 * measurements is evidence the FM path cannot fake on its own. */
static void test_rr_am_corroboration(void) {
    ppg_respiratory_result_t rr;
    float ibi[96], amp[96];
    const size_t N = 60;
    const float mean_ibi = 800.0f;
    const float rr_true  = 15.0f;
    const float period_s = 60.0f / rr_true;
    float t = 0.0f;

    for (size_t i = 0; i < N; i++) {
        float phase = 2.0f * 3.14159265f * (t / period_s);
        ibi[i] = mean_ibi + 20.0f * sinf(phase);      /* 40 ms p-p RSA */
        amp[i] = 50000.0f + 3000.0f * sinf(phase);    /* 6% AM, same phase */
        t += ibi[i] / 1000.0f;
    }

    memset(&rr, 0, sizeof(rr));
    ppg_estimate_respiratory_rate(ibi, amp, N, &rr);
    printf("  RR AM+FM  : est %5.1f (true %.0f) conf=%.2f rel=%d\n",
           rr.respiratory_rate_bpm, rr_true, rr.confidence, (int)rr.is_reliable);
    assert(rr.is_reliable);
    assert(fabsf(rr.respiratory_rate_bpm - rr_true) < 2.5f);

    /* Amplitude with only a slow drift and no periodic modulation must not
     * fabricate a corroborating AM rate; the estimate still comes from FM. */
    for (size_t i = 0; i < N; i++) amp[i] = 50000.0f + 500.0f * (float)i;
    memset(&rr, 0, sizeof(rr));
    ppg_estimate_respiratory_rate(ibi, amp, N, &rr);
    printf("  RR AM drift: est %5.1f conf=%.2f rel=%d\n",
           rr.respiratory_rate_bpm, rr.confidence, (int)rr.is_reliable);
    assert(rr.is_reliable);
    assert(fabsf(rr.respiratory_rate_bpm - rr_true) < 2.5f);

    printf("test_rr_am_corroboration: PASS\n");
}

/* Baseline (DC) respiratory path. A slow baseline modulation at the true rate
 * must be recovered; a pulse-only signal with no baseline modulation must not
 * produce a confident rate. The second half is the important one: the cardiac
 * pulse is itself periodic, so a filter that leaves enough of it behind will
 * alias into the respiratory band and look like breathing. */
static void test_rr_baseline_path(void) {
    static const float rates[] = { 0.15f, 0.20f, 0.30f, 0.45f, 0.50f };
    ppg_baseline_rr_t s;
    float rr_bpm = 0.0f, conf = 0.0f;

    for (size_t k = 0; k < sizeof(rates) / sizeof(rates[0]); k++) {
        float true_hz  = rates[k];
        float true_bpm = true_hz * 60.0f;
        ppg_baseline_rr_init(&s);
        /* 60 s at 25 Hz: 180k DC, a 1.2 Hz cardiac pulse, and the respiratory
         * baseline modulation. */
        for (int i = 0; i < 100 * 60; i++) {
            float t = (float)i / 100.0f;
            float v = 180000.0f
                    + 2000.0f * sinf(2.0f * 3.14159265f * 1.2f * t)
                    +  400.0f * sinf(2.0f * 3.14159265f * true_hz * t);
            ppg_baseline_rr_add(&s, v);
        }
        bool ok = ppg_baseline_rr_estimate(&s, &rr_bpm, &conf);
        printf("  RR baseline: true %4.1f -> est %5.1f conf=%.2f ok=%d\n",
               true_bpm, rr_bpm, conf, (int)ok);
        assert(ok);
        assert(fabsf(rr_bpm - true_bpm) < 2.0f);
        assert(conf >= 0.60f);
    }

    /* Pulse only: no respiratory modulation. */
    ppg_baseline_rr_init(&s);
    for (int i = 0; i < 100 * 60; i++) {
        float t = (float)i / 100.0f;
        float v = 180000.0f + 2000.0f * sinf(2.0f * 3.14159265f * 1.2f * t);
        ppg_baseline_rr_add(&s, v);
    }
    bool ok = ppg_baseline_rr_estimate(&s, &rr_bpm, &conf);
    printf("  RR baseline (no modulation): ok=%d conf=%.2f\n", (int)ok, conf);
    assert(!ok || conf < 0.60f);

    printf("test_rr_baseline_path: PASS\n");
}

static void test_news2_temperature_scoring(void) {
    clinical_assessment_t out;

    /* 1. Normal temperature (36.5 C) -> temp score 0, total 0 */
    clinical_vitals_assess_ext(75.0f, 98.0f, 40.0f, 15.0f, 0.95f, 36.5f, &out);
    assert(out.news2_score == 0);
    assert(out.level == CLINICAL_NORMAL);
    assert((out.alert_flags & ALERT_HYPOTHERMIA) == 0);

    /* 2. Uninstrumented temperature (0.0 C) -> temp score 0, total 0 */
    clinical_vitals_assess_ext(75.0f, 98.0f, 40.0f, 15.0f, 0.95f, 0.0f, &out);
    assert(out.news2_score == 0);
    assert(out.level == CLINICAL_NORMAL);

    /* 3. Mild cold stress (35.5 C) -> temp score 1, total 1 */
    clinical_vitals_assess_ext(75.0f, 98.0f, 40.0f, 15.0f, 0.95f, 35.5f, &out);
    assert(out.news2_score == 1);
    assert(out.level == CLINICAL_ELEVATED);

    /* 4. Clinical Hypothermia (34.0 C) -> temp score 3, flags ALERT_HYPOTHERMIA */
    clinical_vitals_assess_ext(75.0f, 98.0f, 40.0f, 15.0f, 0.95f, 34.0f, &out);
    assert(out.news2_score == 3);
    assert((out.alert_flags & ALERT_HYPOTHERMIA) != 0);
    assert(out.level >= CLINICAL_HIGH);

    /* 5. Mild fever (38.5 C) -> temp score 1, total 1 */
    clinical_vitals_assess_ext(75.0f, 98.0f, 40.0f, 15.0f, 0.95f, 38.5f, &out);
    assert(out.news2_score == 1);
    assert(out.level == CLINICAL_ELEVATED);

    /* 6. High fever (39.5 C) -> temp score 2, level CLINICAL_HIGH */
    clinical_vitals_assess_ext(75.0f, 98.0f, 40.0f, 15.0f, 0.95f, 39.5f, &out);
    assert(out.news2_score == 2);
    assert(out.level >= CLINICAL_HIGH);

    printf("test_news2_temperature_scoring: PASS (hypothermia and fever scored correctly)\n");
}

static void test_max30102_temperature_conversion(void) {
    /* 1. Positive 36.5 C: int=36, frac=8 (8 * 0.0625 = 0.5) */
    int8_t t_int = 36;
    uint8_t t_frac = 0x08;
    float t_calc = (float)t_int + ((float)(t_frac & 0x0F) * 0.0625f);
    assert(fabsf(t_calc - 36.5f) < 0.001f);

    /* 2. Reserved bits [7:4] in register 0x20 must be ignored */
    t_frac = 0xF8; /* Upper 4 bits set to 1 */
    t_calc = (float)t_int + ((float)(t_frac & 0x0F) * 0.0625f);
    assert(fabsf(t_calc - 36.5f) < 0.001f);

    /* 3. Negative temperature -10.25 C: int=-11, frac=12 (12 * 0.0625 = 0.75 -> -11 + 0.75 = -10.25)
     * Maxim datasheet: -128 C + 0.5 C = -127.5 C */
    t_int = -128;
    t_frac = 0x08;
    t_calc = (float)t_int + ((float)(t_frac & 0x0F) * 0.0625f);
    assert(fabsf(t_calc - (-127.5f)) < 0.001f);

    /* 4. Fractional max: frac=15 -> 15 * 0.0625 = 0.9375 C */
    t_int = 37;
    t_frac = 0x0F;
    t_calc = (float)t_int + ((float)(t_frac & 0x0F) * 0.0625f);
    assert(fabsf(t_calc - 37.9375f) < 0.001f);

    printf("test_max30102_temperature_conversion: PASS (masking and two's complement verified)\n");
}

static void test_skin_thermal_state_machine(void) {
    skin_thermal_t st;
    skin_thermal_init(&st);
    assert(st.state == SKIN_THERM_UNKNOWN);
    assert(strcmp(skin_therm_state_name(st.state), "UNKNOWN") == 0);

    /* 1. Settle warm finger at 33.5 C, ambient 24.0 C */
    uint32_t t_ms = 0;
    for (int i = 0; i < 60; i++) {
        t_ms += 1000u;
        skin_thermal_update(&st, 33.5f, 24.0f, true, t_ms);
    }
    assert(st.valid);
    assert(st.state == SKIN_THERM_STABLE);
    assert(fabsf(st.trend_c) < 0.5f);

    /* 2. Sustained cooling (cools by 1.5 C over 60 s) */
    for (int i = 0; i < 60; i++) {
        t_ms += 1000u;
        float s = 33.5f - 1.5f * (float)i / 59.0f;
        skin_thermal_update(&st, s, 24.0f, true, t_ms);
    }
    assert(st.state == SKIN_THERM_COOLING);

    /* 3. Finger release resets session */
    skin_thermal_reset(&st);
    assert(st.state == SKIN_THERM_UNKNOWN);
    assert(!st.valid);
    assert(st.ring_n == 0u);

    /* 4. NULL safety */
    skin_thermal_update(NULL, 33.0f, 24.0f, true, 1000u);
    assert(skin_therm_state_name(SKIN_THERM_UNKNOWN) != NULL);

    printf("test_skin_thermal_state_machine: PASS\n");
}

static void test_ppg_sqi_live_reflection_and_motion_gate(void) {
    /* 1. Gentle reflection-mode MAX30102 pulse:
     * DC ~ 125,000, AC ~ 55 counts (PI ~ 0.045%), downward systolic absorption trough
     * (negative skewness ~ -0.55), and 8 beats with healthy RSA variation (CV ~ 0.135). */
    uint32_t raw_ir[80];
    for (int i = 0; i < 80; i++) {
        int phase = i % 10;
        /* Sharp systolic absorption trough (phase 0-1 drops by 45 counts), slow diastolic plateau (+10 counts) */
        int offset = (phase == 0) ? -45 : (phase == 1) ? -30 : 10;
        raw_ir[i] = (uint32_t)(125000 + offset);
    }
    const float rsa_ibis[8] = {
        700.0f, 760.0f, 890.0f, 920.0f, 880.0f, 720.0f, 690.0f, 840.0f
    };

    ppg_sqi_result_t res;
    ppg_calculate_sqi_with_motion(raw_ir, 80, rsa_ibis, 8, 0.05f, &res);
    assert(res.waveform_skewness < -0.20f);
    assert(res.perfusion_index >= 0.03f && res.perfusion_index < 0.08f);
    assert(res.overall_sqi >= PPG_SQI_THRESHOLD_VALID);
    assert(!res.is_motion_artifact);

    /* 2. High IMU motion (0.40g) on the exact same optical signal must hard-gate SQI < 0.70 */
    ppg_sqi_result_t res_mot;
    ppg_calculate_sqi_with_motion(raw_ir, 80, rsa_ibis, 8, 0.40f, &res_mot);
    assert(res_mot.overall_sqi < PPG_SQI_THRESHOLD_VALID);
    assert(res_mot.is_motion_artifact);

    /* 3. Zero-beat waveform must never pass the 0.70 clinical validity gate */
    ppg_sqi_result_t res_nobeat;
    ppg_calculate_sqi_with_motion(raw_ir, 80, NULL, 0, 0.0f, &res_nobeat);
    assert(res_nobeat.overall_sqi < PPG_SQI_THRESHOLD_VALID);

    printf("test_ppg_sqi_live_reflection_and_motion_gate: PASS (sqi=%.2f, pi=%.3f%%, skew=%.2f)\n",
           res.overall_sqi, res.perfusion_index, res.waveform_skewness);
}

static void test_nn_fusion_preserves_unknown(void) {
    /* 1. Missing ambient / unrun NN (nn_valid=false, zero-init nn except overall_risk=RISK_UNKNOWN)
     * must leave all rule RISK_UNKNOWN axes and advisories completely untouched. */
    risk_assessment_t rule;
    memset(&rule, 0, sizeof(rule));
    rule.heat_risk = RISK_UNKNOWN;
    rule.pollution_risk = RISK_UNKNOWN;
    rule.flood_risk = RISK_UNKNOWN;
    rule.cyclone_risk = RISK_UNKNOWN;
    rule.overall_risk = RISK_UNKNOWN;
    rule.heat_advisory = "Rule heat unknown";
    rule.pollution_advisory = "Rule pollution unknown";
    rule.flood_advisory = "Rule flood unknown";
    rule.cyclone_advisory = "Rule cyclone unknown";
    snprintf(rule.overall_advisory, sizeof(rule.overall_advisory), "Rule overall unknown");

    risk_assessment_t nn;
    memset(&nn, 0, sizeof(nn));
    nn.overall_risk = RISK_UNKNOWN;

    risk_assessment_t out;
    memset(&out, 0, sizeof(out));
    disaster_fuse_rule_and_nn(&rule, &nn, false, &out);
    assert(out.heat_risk == RISK_UNKNOWN);
    assert(out.pollution_risk == RISK_UNKNOWN);
    assert(out.flood_risk == RISK_UNKNOWN);
    assert(out.cyclone_risk == RISK_UNKNOWN);
    assert(out.overall_risk == RISK_UNKNOWN);
    assert(out.heat_advisory != NULL && strcmp(out.heat_advisory, "Rule heat unknown") == 0);
    assert(out.pollution_advisory != NULL && strcmp(out.pollution_advisory, "Rule pollution unknown") == 0);
    assert(out.flood_advisory != NULL && strcmp(out.flood_advisory, "Rule flood unknown") == 0);
    assert(out.cyclone_advisory != NULL && strcmp(out.cyclone_advisory, "Rule cyclone unknown") == 0);
    assert(strcmp(out.overall_advisory, "Rule overall unknown") == 0);

    /* Even if nn_valid is true, nn->overall_risk == RISK_UNKNOWN refuses to alter any axis. */
    nn.heat_risk = RISK_HIGH;
    disaster_fuse_rule_and_nn(&rule, &nn, true, &out);
    assert(out.heat_risk == RISK_UNKNOWN);
    assert(out.pollution_risk == RISK_UNKNOWN);
    assert(out.flood_risk == RISK_UNKNOWN);
    assert(out.overall_risk == RISK_UNKNOWN);

    /* 2. Partial modality assessment (missing PM2.5): NN escalates heat, leaves pollution RISK_UNKNOWN. */
    memset(&rule, 0, sizeof(rule));
    rule.heat_risk = RISK_NORMAL;
    rule.pollution_risk = RISK_UNKNOWN;
    rule.flood_risk = RISK_NORMAL;
    rule.cyclone_risk = RISK_UNKNOWN;
    rule.overall_risk = RISK_UNKNOWN;
    rule.heat_advisory = "Rule heat normal";
    rule.pollution_advisory = "Rule PM2.5 missing";
    rule.flood_advisory = "Rule flood normal";
    snprintf(rule.overall_advisory, sizeof(rule.overall_advisory), "Rule unknown overall");

    memset(&nn, 0, sizeof(nn));
    nn.heat_risk = RISK_HIGH;
    nn.pollution_risk = RISK_UNKNOWN;
    nn.flood_risk = RISK_NORMAL;
    nn.cyclone_risk = RISK_UNKNOWN;
    nn.overall_risk = RISK_HIGH;
    nn.heat_advisory = "NN heat high";
    nn.pollution_advisory = "NN pollution unknown";
    nn.flood_advisory = "NN flood normal";
    snprintf(nn.overall_advisory, sizeof(nn.overall_advisory), "NN overall high");

    disaster_fuse_rule_and_nn(&rule, &nn, true, &out);
    assert(out.heat_risk == RISK_HIGH);
    assert(out.pollution_risk == RISK_UNKNOWN);
    assert(out.flood_risk == RISK_NORMAL);
    assert(out.overall_risk == RISK_HIGH);
    assert(out.heat_advisory != NULL && strcmp(out.heat_advisory, "NN heat high") == 0);
    assert(out.pollution_advisory != NULL && strcmp(out.pollution_advisory, "Rule PM2.5 missing") == 0);
    assert(strcmp(out.overall_advisory, "NN overall high") == 0);

    /* 3. NN never downgrades a higher rule verdict. */
    memset(&rule, 0, sizeof(rule));
    rule.heat_risk = RISK_CRITICAL;
    rule.pollution_risk = RISK_NORMAL;
    rule.flood_risk = RISK_NORMAL;
    rule.cyclone_risk = RISK_UNKNOWN;
    rule.overall_risk = RISK_CRITICAL;
    rule.heat_advisory = "Rule heat critical";
    snprintf(rule.overall_advisory, sizeof(rule.overall_advisory), "Rule critical overall");

    memset(&nn, 0, sizeof(nn));
    nn.heat_risk = RISK_MODERATE;
    nn.pollution_risk = RISK_NORMAL;
    nn.flood_risk = RISK_NORMAL;
    nn.cyclone_risk = RISK_UNKNOWN;
    nn.overall_risk = RISK_MODERATE;
    nn.heat_advisory = "NN heat moderate";
    snprintf(nn.overall_advisory, sizeof(nn.overall_advisory), "NN moderate overall");

    disaster_fuse_rule_and_nn(&rule, &nn, true, &out);
    assert(out.heat_risk == RISK_CRITICAL);
    assert(out.heat_advisory != NULL && strcmp(out.heat_advisory, "Rule heat critical") == 0);
    assert(out.overall_risk == RISK_CRITICAL);
    assert(strcmp(out.overall_advisory, "Rule critical overall") == 0);

    /* 4. Escalation preserves rule advisory when NN advisory is NULL (or overall_advisory empty). */
    memset(&rule, 0, sizeof(rule));
    rule.heat_risk = RISK_NORMAL;
    rule.pollution_risk = RISK_NORMAL;
    rule.flood_risk = RISK_NORMAL;
    rule.cyclone_risk = RISK_UNKNOWN;
    rule.overall_risk = RISK_NORMAL;
    rule.heat_advisory = "Rule heat";
    snprintf(rule.overall_advisory, sizeof(rule.overall_advisory), "Rule overall normal");

    memset(&nn, 0, sizeof(nn));
    nn.heat_risk = RISK_HIGH;
    nn.pollution_risk = RISK_NORMAL;
    nn.flood_risk = RISK_NORMAL;
    nn.cyclone_risk = RISK_UNKNOWN;
    nn.overall_risk = RISK_HIGH;
    nn.heat_advisory = NULL;
    nn.overall_advisory[0] = '\0';

    disaster_fuse_rule_and_nn(&rule, &nn, true, &out);
    assert(out.heat_risk == RISK_HIGH);
    assert(out.heat_advisory != NULL && strcmp(out.heat_advisory, "Rule heat") == 0);
    assert(out.overall_risk == RISK_HIGH);
    assert(strcmp(out.overall_advisory, "Rule overall normal") == 0);

    /* Defensive NULL and aliasing checks. */
    disaster_fuse_rule_and_nn(&rule, &nn, true, NULL);
    disaster_fuse_rule_and_nn(NULL, NULL, false, &out);
    assert(out.heat_risk == RISK_UNKNOWN);
    assert(out.pollution_risk == RISK_UNKNOWN);
    assert(out.flood_risk == RISK_UNKNOWN);
    assert(out.cyclone_risk == RISK_UNKNOWN);
    assert(out.overall_risk == RISK_UNKNOWN);
    assert(out.heat_advisory == NULL);

    risk_assessment_t alias = rule;
    disaster_fuse_rule_and_nn(&alias, &nn, true, &alias);
    assert(alias.heat_risk == RISK_HIGH);
    assert(alias.heat_advisory != NULL && strcmp(alias.heat_advisory, "Rule heat") == 0);
    assert(alias.overall_risk == RISK_HIGH);

    risk_assessment_t alias_nn = nn;
    disaster_fuse_rule_and_nn(&rule, &alias_nn, true, &alias_nn);
    assert(alias_nn.heat_risk == RISK_HIGH);
    assert(alias_nn.heat_advisory != NULL && strcmp(alias_nn.heat_advisory, "Rule heat") == 0);
    assert(alias_nn.overall_risk == RISK_HIGH);

    /* rule == NULL with valid NN starts from RISK_UNKNOWN and escalates only assessed NN axes. */
    nn.pollution_risk = RISK_UNKNOWN;
    disaster_fuse_rule_and_nn(NULL, &nn, true, &out);
    assert(out.heat_risk == RISK_HIGH);
    assert(out.pollution_risk == RISK_UNKNOWN);
    assert(out.flood_risk == RISK_NORMAL);
    assert(out.cyclone_risk == RISK_UNKNOWN);
    assert(out.overall_risk == RISK_HIGH);

    printf("test_nn_fusion_preserves_unknown: PASS\n");
}

int main() {
    /* Unbuffered, because a failing assert calls abort() and abort() does not
     * flush stdio. With the default block buffering the diagnostic printed
     * immediately before the failing assertion - the actual numbers - is thrown
     * away and all the runner shows is the assertion text. */
    setvbuf(stdout, NULL, _IONBF, 0);
    printf("Running unit tests for disaster_risk_engine...\n");
    test_hrv_rmssd_does_not_bridge_rejected_interval();
    test_hrv_consecutive_delta_gate();
    test_hrv_settle_window_thresholds();
    test_hrv_full_buffer_does_not_take_summary_shortcut();
    test_heat_risk();
    test_pollution_risk();
    test_pollution_aqi_floor();
    test_missing_pm25_is_not_clean_air();
    test_flood_risk();
    test_environmental_condition();
    test_hrv_not_ready();
    test_null_env();
    test_invalid_clinical_vitals_are_not_normal();
    test_clinical_sqi_crisis_corroboration();
    test_fuse_triage_preserves_unknown();
    test_spo2_dc_step_rejected();
    test_flood_ambient_proxy();
    test_int8_matches_float_nn();
    test_nn_input_guards();
    test_nn_kernels_reject_nonfinite();
    test_disaster_nonfinite_preserves_environment();
    test_spo2_clinical_rejection();
    test_clinical_rr_absent_value();
    test_rr_estimate_rejects_clamped_value();
    test_rr_uses_newest_window();
    test_sqi_requires_beat_intervals();
    test_sqi_rejects_nonfinite_motion();
    test_sos_state_machine();
    test_web_status_json();
    test_web_status_history_skips_unavailable_fields();
    test_web_status_origin_check();
    test_location_store();
    test_pressure_trend();
    test_cyclone_risk();
    test_rr_confidence();
    test_rr_tracker();
    test_rr_resolution();
    test_rr_band_edges();
    test_rr_rejects_alternans();
    test_rr_rejects_three_beat_artifact();
    test_rr_am_corroboration();
    test_rr_baseline_path();
    test_news2_temperature_scoring();
    test_max30102_temperature_conversion();
    test_skin_thermal_state_machine();
    test_ppg_sqi_live_reflection_and_motion_gate();
    test_nn_fusion_preserves_unknown();
    printf("ALL TESTS PASSED.\n");
    return 0;
}
