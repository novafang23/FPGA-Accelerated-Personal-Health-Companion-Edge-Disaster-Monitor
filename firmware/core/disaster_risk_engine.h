/*
 * disaster_risk_engine.h
 * Multi-Disaster Health Risk Assessment Module
 */
#ifndef DISASTER_RISK_ENGINE_H
#define DISASTER_RISK_ENGINE_H

#include <stddef.h>
#include <stdint.h>
#include "hrv_analysis.h"
#include "nn_risk_model.h"
#include "nn_risk_model_int8.h"
#include "pressure_trend.h"

/* --- Heat Risk Thresholds --- */
#define HEAT_TEMP_BASE_C        27.0f
#define HEAT_HUMIDITY_BASE_PCT  40.0f
/* NOTE: the HEAT_INDEX_* values below are the CTSI point thresholds for the
 * PATIENT-RESPONSE heat score. They are NOT the NWS heat-index categories
 * (26.7 / 32.2 / 39.4 / 51.7 C), which live in disaster_nws_heat_category()
 * and drive the environmental-condition card. The two scales are deliberately
 * separate (decision 2026-10-18): the card reports the published standard,
 * this engine scores the physiological response. */
#define HEAT_INDEX_CRITICAL     54.0f
#define HEAT_INDEX_HIGH         45.0f
#define HEAT_INDEX_MODERATE     40.0f
#define HEAT_INDEX_CAUTION      35.0f
/* The NOAA/NWS Rothfusz regression is fitted over a limited domain and diverges
 * badly outside it -- unclamped it returns 106 C for 46.5 C / 68 % RH and 180 C
 * for 50 C / 90 % RH. The published NWS heat-index table tops out around
 * 57.8 C (136 F), so clamp to that. This cannot change triage: every heat
 * branch only tests heat_index > 54/45/40/35, all of which stay true. */
#define HEAT_INDEX_MAX_C        58.0f
#define HEAT_BPM_CRITICAL       130.0f
#define HEAT_BPM_HIGH           110.0f
#define HEAT_BPM_MODERATE       95.0f
#define HEAT_RMSSD_CRITICAL     10.0f
#define HEAT_RMSSD_HIGH         20.0f
#define HEAT_RMSSD_MODERATE     35.0f
#define HEAT_CTSI_CRITICAL      70.0f
#define HEAT_CTSI_HIGH          50.0f
#define HEAT_CTSI_MODERATE      30.0f

/* --- Pollution Risk Thresholds --- */
/* NOTE: the POLLUTION_PM25_* values below are the PRSI point thresholds for
 * the PATIENT-RESPONSE pollution score. They are NOT the US EPA AQI breakpoints
 * (0-9.0, 9.1-35.4, 35.5-55.4, 55.5-125.4, 125.5-225.4, 225.5-325.4 ug/m3),
 * which live in disaster_epa_pm25_aqi() and drive the environmental-condition
 * card. */
#define POLLUTION_PM25_CRITICAL 300.0f
#define POLLUTION_PM25_HIGH     150.0f
#define POLLUTION_PM25_MODERATE 75.0f
#define POLLUTION_PM25_CAUTION  35.0f
#define POLLUTION_SPO2_CRITICAL 88.0f
#define POLLUTION_SPO2_HIGH     92.0f
#define POLLUTION_SPO2_MODERATE 94.0f
#define POLLUTION_SPO2_CAUTION  96.0f
#define POLLUTION_BPM_CRITICAL  120.0f
#define POLLUTION_BPM_HIGH      100.0f
#define POLLUTION_RMSSD_CRIT    15.0f
#define POLLUTION_RMSSD_HIGH    25.0f
#define POLLUTION_PRSI_CRITICAL 70.0f
#define POLLUTION_PRSI_HIGH     50.0f
#define POLLUTION_PRSI_MODERATE 30.0f

/* Environmental floor on the pollution verdict. The PRSI score measures how
 * the wearer is responding; a fit rescuer in heavy smoke can show no
 * desaturation yet and still be in danger. These are US EPA AQI band edges
 * (see disaster_epa_pm25_aqi()): 151-200 Unhealthy raises the verdict to at
 * least MODERATE, 201-300 Very Unhealthy to HIGH, 301+ Hazardous to CRITICAL.
 * AQI 101-150 (Unhealthy for Sensitive Groups) leaves the level alone and only
 * changes the advisory text. The floor never lowers a higher PRSI verdict. */
#define POLLUTION_AQI_SENSITIVE      101
#define POLLUTION_AQI_UNHEALTHY      151
#define POLLUTION_AQI_VERY_UNHEALTHY 201
#define POLLUTION_AQI_HAZARDOUS      301

/* --- Flood/Cold Risk Thresholds ---
 *
 * `FLOOD_SKIN_TEMP_*` are SKIN-temperature thresholds and must only ever be fed
 * a measured skin temperature. Skin and air temperature are not interchangeable:
 * normal skin is ~33-35 C while normal air is ~25 C. Feeding ambient air into
 * these would classify a pleasant 28 C afternoon as severe hypothermia.
 *
 * These bands are EMPIRICAL skin-temperature bands, not the clinical
 * hypothermia stages (which are core-temperature values: 35 / 32 / 28 C). A
 * skin reading is not a core reading.
 */
#define FLOOD_SKIN_TEMP_CRIT    28.0f
#define FLOOD_SKIN_TEMP_HIGH    32.0f
#define FLOOD_SKIN_TEMP_MOD     34.0f
#define FLOOD_BPM_BRADYCARDIA   50.0f
#define FLOOD_BPM_TACHY_EXTREME 150.0f
#define FLOOD_BPM_TACHY_MOD     130.0f
#define FLOOD_RMSSD_CRITICAL    8.0f
#define FLOOD_RMSSD_HIGH        15.0f
#define FLOOD_SCORE_CRITICAL    60.0f
#define FLOOD_SCORE_HIGH        40.0f
#define FLOOD_SCORE_MODERATE    20.0f

/* --- Cold-Stress Proxy (used only when no skin-temperature sensor exists) ---
 *
 * The ShrikeFi build carries a BME280, which measures AMBIENT AIR. When
 * `env->skin_temp_c` is 0 (no skin sensor) the engine falls back to this
 * ambient-air cold-stress estimate rather than reporting RISK_UNKNOWN forever.
 *
 * The proxy scores three things: air temperature, relative humidity (wet cold
 * removes heat far faster than dry cold, which is the dominant mechanism in
 * flooding), and the same cardiac / autonomic terms the clinical path uses.
 * It is deliberately CAPPED AT RISK_HIGH: without a measured skin or core
 * temperature a CRITICAL hypothermia call cannot be justified.
 *
 * NOTE this is an exposure-risk estimate, not a hypothermia diagnosis. Ambient
 * air temperature is a weak proxy for core temperature - wind, immersion,
 * clothing and wetness dominate - so the advisory text says "cold-stress
 * exposure" and never claims a measured clinical state.
 *
 * Framework and cold physiology:
 *   Moran DS, Castellani JW, O'Brien C, Young AJ, Pandolf KB. "Evaluating
 *   physiological strain during cold exposure using a new cold strain index."
 *   Am J Physiol. 1999;277(2):R556-64. doi:10.1152/ajpregu.1999.277.2.R556
 *   (the cold analogue of the Moran PSI already used for heat stress)
 *   Castellani JW, Young AJ. "Human physiological responses to cold exposure."
 *   Auton Neurosci. 2016;196:63-74.
 *
 * The scoring below is a HEURISTIC exposure estimate (air temperature,
 * humidity, BPM, RMSSD). It is not the Moran Cold Strain Index formula, which
 * needs core and skin temperatures.
 */
#define COLD_AMBIENT_VALID_MIN_C (-20.0f) /* outside this band the reading is  */
#define COLD_AMBIENT_VALID_MAX_C ( 65.0f) /* treated as unusable -> RISK_UNKNOWN */
#define COLD_AMBIENT_SEVERE_C      0.0f
#define COLD_AMBIENT_HIGH_C        5.0f
#define COLD_AMBIENT_MOD_C        10.0f
#define COLD_AMBIENT_MILD_C       15.0f
#define COLD_AMBIENT_COOL_C       20.0f
#define COLD_HUMIDITY_VHIGH_PCT   85.0f
#define COLD_HUMIDITY_HIGH_PCT    70.0f
#define COLD_HUMIDITY_MOD_PCT     55.0f

/* --- Cyclone / storm thresholds, from the barometric pressure TREND (T3.1) ---
 *
 * Absolute pressure is not usable here: sea-level pressure varies by tens of hPa
 * with altitude and season, so a fixed threshold would fire in the hills and stay
 * silent on the coast. The RATE OF FALL over hours is what carries the signal.
 *
 * Thresholds follow the standard reading of a barograph:
 *   ~1 hPa/hr    a developing low; wind and rain likely
 *   ~3 hPa/3h    a storm warning in the shipping forecasts
 *   >=5 hPa/3h   a rapidly deepening system, i.e. a cyclone precursor
 *
 * Expressed below as a rate, which is what the fit actually measures, and paired
 * with a minimum absolute drop so that noise over a short window cannot reach a
 * threshold on its own. The BME280 resolves about 0.01 hPa, but its absolute
 * accuracy drifts with temperature, so the drop floor sits well above that.
 *
 * A RISE is deliberately not scored: falling pressure precedes a storm, but
 * rising pressure does not precede a hazard a wearable can act on.
 *
 * These are barograph rule-of-thumb values, not a formal IMD/NOAA table. The
 * critical -2.0 hPa/hr is 6 hPa/3h, slightly above the 5 hPa/3h quoted above;
 * the high -1.0 hPa/hr is 3 hPa/3h and the moderate -0.5 is 1.5 hPa/3h. */
#define CYCLONE_FALL_CRITICAL_HPA_PER_HR (-2.0f)
#define CYCLONE_FALL_HIGH_HPA_PER_HR     (-1.0f)
#define CYCLONE_FALL_MODERATE_HPA_PER_HR (-0.5f)
#define CYCLONE_MIN_DROP_HPA              ( 0.5f)

#ifdef __cplusplus
extern "C" {
#endif

/* Risk Levels */
typedef enum {
    RISK_UNKNOWN   = -1, /* Sensor unavailable / insufficient data            */
    RISK_NORMAL    = 0,  /* Green  -- all parameters within safe range       */
    RISK_MODERATE  = 1,  /* Yellow -- early signs, take precautionary action  */
    RISK_HIGH      = 2,  /* Orange -- significant strain, intervene now       */
    RISK_CRITICAL  = 3   /* Red    -- imminent danger, emergency response     */
} risk_level_t;

/* Environmental Sensor Inputs */
typedef struct {
    float ambient_temp_c;   /* Ambient temperature (degrees Celsius)          */
    float humidity_pct;     /* Relative humidity (0-100%)                     */
    /* PM2.5 concentration (micrograms per m^3), corrected for the documented
     * PMS5003 bias (see firmware/core/pm25_correction.c).
     * A NEGATIVE value means "no PM2.5 reading available" (the sensor is
     * absent, unreadable, or has produced no fresh sample inside the
     * rolling window). It is deliberately not 0: zero is a real reading
     * ("no particles detected") and must not be used to say "the air is
     * clean" when nothing was measured. A missing reading is reported as
     * RISK_UNKNOWN ("not assessed"), never as RISK_NORMAL. */
    float pm25;
    float skin_temp_c;      /* Skin temperature (degrees C), 0 if unavailable */
} env_sensors_t;

/* Risk Assessment Output */
typedef struct {
    risk_level_t heat_risk;
    risk_level_t pollution_risk;
    risk_level_t flood_risk;
    risk_level_t cyclone_risk;   /* from the pressure TREND, not a reading */
    risk_level_t overall_risk;

    const char *heat_advisory;
    const char *pollution_advisory;
    const char *flood_advisory;
    const char *cyclone_advisory;
    char overall_advisory[512];
} risk_assessment_t;

/* Convert risk level enum to human-readable string */
const char* risk_level_to_string(risk_level_t level);

/* Get ANSI color escape code for the risk level */
const char* risk_level_to_color(risk_level_t level);

/* --- Literature-based environmental condition -----------------------------
 * These classify the environment the way the published standards do, rather
 * than as a patient-response score:
 *   - PM2.5 -> US EPA AQI breakpoints (2024 revision) and the WHO 2021 24-h
 *     guideline (15 ug/m3).
 *   - Temperature/humidity -> NWS heat-index categories.
 * Host-testable and stateless. */
float       disaster_calculate_heat_index_c(float temp_c, float humidity_pct);
int         disaster_epa_pm25_aqi(float pm25_ugm3);
const char *disaster_epa_pm25_category(int aqi);
const char *disaster_nws_heat_category(float heat_index_c);
/* Combined human-readable sentence for the status page / logs. */
void        disaster_environment_condition_text(const env_sensors_t *env,
                                                char *out, size_t cap);

/*
 * Run multi-disaster health risk assessment (rule-based).
 */
void disaster_assess(
    const hrv_state_t   *hrv,
    float                spo2,
    float                bpm,
    const env_sensors_t *env,
    risk_assessment_t   *result
);

/* Run AI-powered neural network disaster risk assessment (float32). */
void disaster_assess_nn(
    const hrv_state_t   *hrv,
    float                spo2,
    float                bpm,
    const env_sensors_t *env,
    risk_assessment_t   *result
);

/*
 * Barometric pressure trend -> cyclone / storm risk (T3.1).
 *
 * Kept out of disaster_assess() because it is STATEFUL: a trend needs a history,
 * and disaster_assess() is a pure function of one instant. The caller owns a
 * pressure_trend_t and feeds this the evaluated result.
 *
 * A trend that is not yet `valid` (too short a span) yields RISK_UNKNOWN, never a
 * guess - the same rule the other hazards follow for missing inputs.
 */
void assess_cyclone_risk(const pressure_trend_result_t *trend,
                         risk_level_t *risk, const char **advisory);

/* Run AI-powered neural network disaster risk assessment (INT8 quantized).
 * raw_out: optional pointer to receive raw model activations (pass NULL if unneeded). */
void disaster_assess_nn_int8(
    const hrv_state_t   *hrv,
    float                spo2,
    float                bpm,
    const env_sensors_t *env,
    risk_assessment_t   *result,
    nn_output_t         *raw_out
);

/* Optional hardware-accelerator callback for INT8 inference (e.g. ForgeFPGA
 * NPU over SPI). Must return true ONLY when *out is valid and CRC-verified;
 * returning false triggers a transparent fallback to MCU nn_predict_int8(). */
typedef bool (*disaster_nn_backend_fn)(
    float        bpm,
    float        rmssd,
    float        spo2,
    float        temp_c,
    float        humidity_pct,
    float        pm25,
    nn_output_t *out,
    void        *ctx
);

void disaster_assess_nn_int8_with_backend(
    const hrv_state_t      *hrv,
    float                   spo2,
    float                   bpm,
    const env_sensors_t    *env,
    risk_assessment_t      *result,
    nn_output_t            *raw_out,
    disaster_nn_backend_fn  hw_backend,
    void                   *hw_ctx,
    bool                   *used_hw_backend
);

/* Fuse rule-based and neural-network risk assessments without corrupting
 * unassessed (RISK_UNKNOWN) modalities or downgrading higher rule verdicts. */
void disaster_fuse_rule_and_nn(
    const risk_assessment_t *rule,
    const risk_assessment_t *nn,
    bool                     nn_valid,
    risk_assessment_t       *out
);

/* Clinical biomarker models.
 *
 * 1. Moran et al. (1998) Physiological Strain Index (PSI), scale [0.0, 10.0].
 *    The formula is Moran's. The core temperature it requires is NOT measured by
 *    this device - only skin temperature and ambient air are - so it is
 *    estimated from heart rate and ambient conditions. PSI_T_CORE_REST_C is the
 *    subject's resting core temperature and MUST stay equal to the resting value
 *    the estimator starts from; when these two disagreed, the index carried a
 *    constant +0.83 on a rested subject.
 *
 * 2. PM2.5 autonomic strain, scale [0.0, 1.0], MOTIVATED by the American Heart
 *    Association statement (Brook et al., Circulation 2010) that particulate
 *    exposure is associated with acute autonomic dysfunction. The AHA statement
 *    does not define an index or its weights; those below are the project's, so
 *    this must be described as a heuristic, never as an AHA formula.
 *
 * Both functions return 0 for "not computable" (no heart rate, no plausible
 * ambient reading, no particulate reading, no usable RMSSD). 0 is also a real
 * score, so a caller that needs to tell the two apart must check its inputs.
 */
#define PSI_T_CORE_REST_C    37.0f  /* resting core temperature (deg C)       */
#define PSI_T_CORE_LIMIT_C   39.5f  /* Moran's heat-tolerance limit (deg C)   */
#define PSI_T_CORE_MAX_C     41.5f  /* clamp on the heuristic estimate        */
#define PSI_HR_REST_BPM      70.0f  /* resting heart rate (bpm)               */
#define PSI_HR_LIMIT_BPM    180.0f  /* Moran's effort limit (bpm)             */

/* Plausible range for an anchored core temperature. Outside this the value is
 * treated as uncomputable rather than scored, because it means the calibration
 * or the probe is wrong, not that the subject is unusual. */
#define PSI_CORE_VALID_MIN_C  30.0f
#define PSI_CORE_VALID_MAX_C  45.0f

#define AHA_PM25_CLEAN_UGM3      15.0f /* WHO 24-h guideline: no strain      */
#define AHA_PM25_ACUTE_UGM3      35.0f /* EPA 24-h standard: acute band      */
#define AHA_PM25_SATURATED_UGM3 150.0f /* particulate factor saturates here  */
#define AHA_RMSSD_HEALTHY_MS     35.0f /* below this, autonomic suppression  */
#define AHA_RMSSD_FLOOR_MS        5.0f /* suppression saturates here         */
#define AHA_RMSSD_MAX_MS        500.0f /* implausible above this -> unusable */

float disaster_calculate_moran_psi(float bpm, float ambient_temp_c, float humidity_pct);

/* Moran's PSI against an anchor-calibrated core temperature. Prefer this when a
 * core value of known provenance exists; keep disaster_calculate_moran_psi() for
 * when it does not. Never pass a raw fingertip reading as core temperature. */
float disaster_calculate_moran_psi_core(float bpm, float core_temp_c);

float disaster_calculate_aha_autonomic_strain(float pm25, float rmssd);

#ifdef __cplusplus
}
#endif

#endif /* DISASTER_RISK_ENGINE_H */
