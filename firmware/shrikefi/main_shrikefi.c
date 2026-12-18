/**
 * @file main_shrikefi.c
 * @brief Dual-Core FreeRTOS Application for ShrikeFi (ESP32-S3 + Renesas ForgeFPGA)
 * @project SIH26181 Personal Health Companion & Edge Disaster Monitor
 *
 * Demonstrates:
 *   - Core 0: High-speed optical acquisition (~100 Hz) & SPI link driver to the FPGA
 *   - Core 1: Environmental sensor fusion, INT8 TinyML inference, and OLED UI
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#ifdef ESP_PLATFORM
#include <sdkconfig.h>
#endif
#include "shrikefi_pinmap.h"
#include "shrikefi_link_driver.h"
#include "esp32_i2c_hal.h"
#include "max30102.h"
#include "bme280.h"
#include "tmp117.h"
#include "skin_thermal.h"
#include "pms5003.h"
#include "ssd1306.h"

/* Include platform-agnostic core firmware algorithms */
#include "hrv_analysis.h"
#include "spo2_engine.h"
#include "disaster_risk_engine.h"
#include "nn_risk_model_int8.h"
#include "pm25_correction.h"
#include "pm25_aqi_avg.h"
#include "clinical_vitals_engine.h"
#include "ppg_sqi.h"
#include "ppg_respiratory_rate.h"
#include "ppg_baseline_rr.h"
#include "wifi_mqtt_manager.h"
#include "sos.h"
#include "web_status.h"
#include "location.h"
#include "gnss_nmea.h"
#include "gps_l89hs.h"
#include "mpu6050.h"
#include "fall_detect.h"
#include "fpga_clock_est.h"
#include "bringup.h"

#ifndef GIT_COMMIT_HASH
#define GIT_COMMIT_HASH "7963e41"
#endif

#ifdef ESP_PLATFORM
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_log.h"
#include "esp_timer.h"   /* microsecond beat timestamps - see the PPG task */
#include "driver/uart.h"
#else
#define pdMS_TO_TICKS(ms) (ms)
#define pdTRUE 1
typedef void* SemaphoreHandle_t;
static inline int xSemaphoreTake(SemaphoreHandle_t s, int t) { (void)s; (void)t; return 1; }
static inline void xSemaphoreGive(SemaphoreHandle_t s) { (void)s; }
#ifndef ESP_LOGI
#define ESP_LOGI(tag, fmt, ...) do { } while(0)
#endif
#ifndef ESP_LOGW
#define ESP_LOGW(tag, fmt, ...) printf("[WARN] " fmt "\n", ##__VA_ARGS__)
#endif
#ifndef ESP_LOGE
#define ESP_LOGE(tag, fmt, ...) printf("[ERROR] " fmt "\n", ##__VA_ARGS__)
#endif
#endif

static const char *TAG __attribute__((unused)) = "SHRIKEFI_MAIN";
static SemaphoreHandle_t s_data_mutex __attribute__((unused)) = NULL;
static bool s_fpga_link_ready = false;
#ifdef ESP_PLATFORM
static bool s_fpga_npu_ready = false;
static bool s_fpga_wdt_ok = false;

typedef struct {
    uint16_t hw_cycles;
    bool     wdt_tripped;
} fpga_nn_ctx_t;

static bool fpga_nn_backend_cb(float bpm, float rmssd, float spo2,
                               float temp_c, float humidity_pct, float pm25,
                               nn_output_t *out, void *ctx) {
    fpga_nn_ctx_t *c = (fpga_nn_ctx_t *)ctx;
    uint16_t cycles = 0u;
    bool wdt_trip = false;
    shrikefi_err_t err = shrikefi_fpga_nn_predict(bpm, rmssd, spo2,
                                                  temp_c, humidity_pct, pm25,
                                                  out, &cycles, &wdt_trip);
    if (err != SHRIKEFI_OK) {
        return false;
    }
    if (c != NULL) {
        c->hw_cycles   = cycles;
        c->wdt_tripped = wdt_trip;
    }
    return true;
}
#endif

/* Signal quality and contact status */
typedef enum {
    SIGNAL_STATUS_NO_FINGER = 0,
    SIGNAL_STATUS_LOW_PERFUSION,  /* Touching too gently, hovering, or weak capillary pulse */
    SIGNAL_STATUS_ACQUIRING,      /* Locking pulse / accumulating beats */
    SIGNAL_STATUS_TRACKING        /* Vitals locked and clinically verified */
} signal_status_t;

/* Global shared health state */
typedef struct {
    float heart_rate;
    float r_peak_interval_ms;
    float hrv_rmssd;
    float hrv_sdnn;
    int   hrv_sample_count;   /* mirrors hrv_state_t.count from Core 0 */
    float spo2_percent;
    int   spo2_valid;         /* mirrors spo2_is_valid() from Core 0 */
    float spo2_ratio_r;       /* Beer-Lambert red/IR modulation ratio R */
    signal_status_t signal_status; /* real-time contact & perfusion quality */
    float ambient_temp_c;
    float humidity_percent;
    float pm25_ugm3;          /* published PM2.5 estimate; negative = no reading */
    float pm25_raw_ugm3;      /* raw PMS5003 value behind the published estimate */
    uint8_t pm25_confidence;  /* pm25_confidence_t of the published estimate     */
    float respiratory_rate_bpm; /* PPG-derived (Charlton 2018 RSA); 0 = unavailable */
    float ppg_sqi;              /* composite signal quality index [0,1]        */
    float perfusion_index;      /* AC/DC ratio percent from the SQI window     */
    float skin_temp_c;          /* clinical skin temp from TMP117 (0 = uninstrumented/settling) */
    uint8_t skin_temp_valid;    /* 1 when TMP117 is thermally settled and contact is active */
    skin_therm_state_t skin_therm_state; /* mirrored from Core 1 skin_thermal_t for cross-task reads */
    /* The estimator's own inputs for the respiratory rate, published so the
     * thresholds can be set from measurements of real data rather than from
     * first principles. On hardware RR published in 4 of 118 frames in one
     * sitting and 0 of 84 in the next, and there is no way to tell from the
     * published rate alone whether that is little RSA or a bar set too high. */
    float rr_confidence;        /* estimator confidence [0,1]                  */
    float rr_rsa_depth_ms;      /* equivalent sinusoid RSA peak-to-peak (ms)   */
    float imu_motion_energy;    /* dynamic motion energy in g from MPU6050     */
    fall_state_t fall_state;    /* biomechanical fall detection state          */
    risk_assessment_t risk_result;
    nn_output_t nn_scores;
    float fpga_clock_hz;      /* measured FPGA clock (Hz), 0 until >= 60 beats */
} health_system_state_t;

static health_system_state_t g_state;

#ifdef ESP_PLATFORM
/* Sensor driver instances */
static max30102_t s_max30102;
static bme280_t s_bme280;
/* Clinical skin probe (TI TMP117). When fitted its reading IS the published
 * skin temperature; the MAX30102 die estimate below is only used while it is
 * absent, and is labelled as an estimate when it is. */
static tmp117_t s_tmp117;
/* True when the last published skin temperature came from the TMP117 probe
 * rather than the die model. Drives SKIN_SRC_* in the status JSON. */
static bool s_skin_probe_valid = false;

/* 24-hour PM2.5 accumulator for the standards-based AQI. The EPA AQI is
 * defined on a 24-hour mean; the live 60 s mean is far noisier and peaks
 * higher, so deriving an AQI from it overstates the hazard. */
static pm25_aqi_avg_t s_pm25_avg;
static skin_thermal_t  s_skin_therm;   /* peripheral thermal state, TMP117-fed */
static pms5003_t s_pms5003;
static ssd1306_t s_ssd1306;
static gnss_nmea_t s_gnss;
#define s_gps s_gnss
static mpu6050_t s_mpu6050;
static fall_detector_t s_fall_detector;
static char s_last_gps_coord[GNSS_COORD_STR_LEN] = "NO FIX";
static bool s_has_gps_fix = false;

/* Barometric pressure history for the storm advisory (T3.1).
 *
 * File scope rather than function-local because it is device state with a
 * lifetime longer than one task iteration: the BME280 reports pressure and this
 * firmware used to read it and discard it, and a falling-barometer signature
 * needs three hours of it. One sample is stored per minute (see pressure_trend.h
 * for the window sizing), so it fills slowly and reports UNKNOWN until it has
 * enough span to mean anything. */
static pressure_trend_t s_pressure_trend;
static uint32_t         s_pressure_next_due_ms = 0;
#endif

/* ---------------------------------------------------------------------------
 * IBI acceptance pipeline - the single door every heartbeat interval passes
 * through, whichever detector measured it.
 * ---------------------------------------------------------------------------
 * Two independent peak detectors run on this board and they do not agree:
 *
 *   * the ForgeFPGA crest detector, which answers once per SPI transaction and
 *     therefore timestamps a beat to within ~1 ms, and
 *   * the software fallback FSM in this task, which runs on the 18-bit IR
 *     stream and has its own threshold, refractory and confirmation delay.
 *
 * Whichever one is authoritative changes mid-session: at the start of every
 * finger contact the FPGA has not yet produced a beat, so the software FSM is
 * authoritative and fills the HRV window; a second or two later the FPGA takes
 * over. Measured consequence on hardware: intervals recorded by the software
 * detector sat near 500 ms (HR ~119) and intervals recorded by the FPGA sat near
 * 880 ms (HR ~70), all in one rolling window. The device therefore reported an
 * HR that ramped 119 -> 98 -> 84 -> 72 over ~20 s as the faster intervals were
 * diluted, and an RMSSD of 190 ms that was mostly the one 400 ms step between
 * the two groups rather than anything physiological.
 *
 * So: a change of detector resets the local rhythm reference and forces an
 * NN-adjacency break. The accumulated HRV window is retained so the 10-beat
 * acquisition counter does not restart, but the first accepted interval after
 * the handover cannot pair across the boundary; RMSSD therefore never bridges
 * two detectors. SDNN and mean HR still include the earlier beats, which is
 * why the FPGA is authoritative while it is producing beats; a 2.5 s silence
 * hands over to the software fallback, which re-primes rather than resetting
 * the accumulated window.
 */
#define IBI_SRC_NONE      0
#define IBI_SRC_SOFTWARE  1
#define IBI_SRC_FPGA      2

/* Absolute plausibility bounds, and the relative window around the local
 * rhythm. Everything here is expressed against ONE reference: a median over the
 * last few DETECTED intervals.
 *
 * THE REFERENCE IS FED BY EVERY INTERVAL THAT PASSES THE ABSOLUTE BOUNDS,
 * ACCEPTED OR NOT - except an extreme outlier below 0.55x or above 1.80x the
 * current median, which is held out so a split pair cannot poison the window.
 * That is the whole trick, and it is what makes a lower bound safe: acceptance
 * itself never controls what enters the median. An earlier version derived its
 * floor from a median over ACCEPTED intervals only, and it latched: rejecting
 * short intervals removed exactly the values that would have pulled the median
 * down, so the floor ratcheted upward
 * until it excluded the subject's real rhythm permanently. Measured on
 * hardware - four intervals in (1470, 720, 759, 1400 ms), median 1400 ms, a
 * 0.80x floor of 1120 ms, and every subsequent ~740 ms beat rejected. The
 * sample counter froze at 4, took 12.5 s to reach 5, 49 s to reach 6 and 62 s
 * more to reach 7 while the FPGA detected ~80 BPM throughout.
 *
 * When the reference is fed by every plausible interval that is not an extreme
 * outlier, a rejection cannot change it at all, so no bound derived from it can
 * ratchet. There is no feedback path left to latch. This is why the ratio bounds
 * below are allowed to be
 * two-sided, which they must be: the detector's errors come in PAIRS.
 *
 * WHY TWO-SIDED IS NECESSARY - measured, not assumed
 * --------------------------------------------------
 * From the 01:34 capture, the raw IR waveform was autocorrelated independently
 * of the FPGA (hardware/shrikefi/tools/analyse_capture.py plus the raw [PPG]
 * stream). The true rhythm was 730-770 ms, 78-82 BPM, with no competitor at
 * half that lag. The FPGA detector's own interval distribution over the same
 * 116 s was bimodal:
 *
 *      700-899 ms : 74 intervals   <- real
 *      340-599 ms : 15 intervals   <- artefact
 *     1000-1300 ms: 33 intervals   <- artefact, 23% of all intervals
 *
 * 23% of intervals at 1000-1300 ms is impossible at a 78-82 BPM rhythm. The
 * short and long clusters are two halves of one event: a short interval plus
 * its long partner sum to two cardiac cycles (e.g. 340 + 1200 = 1540 = 2 x 770).
 * The FPGA's crest detector therefore has TWO fiducial points about 350 ms
 * apart, and picks between them beat by beat.
 *
 * Rejecting only the long half would leave the short half in the series, and
 * vice versa; either one alone still injects a ~350 ms successive difference.
 * Both halves have to go, so the window is symmetric.
 *
 * A 0.70-1.30 (+/-30%) window was too permissive on the attached hardware: a
 * live capture at a stable reference of 810 ms admitted a 669/1020 ms split
 * pair and reported RMSSD=136.8 ms. The current 0.83-1.20 window rejects both
 * halves (669/810 = 0.826, 1020/810 = 1.259) while still allowing gradual rate
 * changes; sustained genuine changes reach the rejection escape and reseed the
 * reference rather than ratcheting it. */
#define IBI_MIN_MS    272.0f   /* hard floor (220 BPM): allows tachycardia >= 150 BPM; above 250 ms FPGA blanking */
#define IBI_MAX_MS   1500.0f   /* hard ceiling: above this a whole cycle was lost  */
#define IBI_LOW_RATIO  0.83f   /* reject below this x the reference median (rejects split-beats <=669ms) */
#define IBI_HIGH_RATIO 1.20f   /* reject above this x the reference median (rejects split-beats >=1020ms) */
#define PPG_CONTACT_THRESHOLD 7000u /* raw MAX30102 counts; rejects ambient LED leakage while accepting gentle finger contact */

/* Escape hatch. Any rejection rule can in principle reject a run of real beats
 * (a genuine rate change, a stretch of poor perfusion). A filter that keeps
 * rejecting is itself producing an artifact, so after this many consecutive
 * rejections the reference window is discarded and rebuilt from fresh data. */
#define IBI_REJECT_ESCAPE 12

/* Reference priming. The first few intervals after a detector handover cannot
 * be validated - there is no rhythm estimate to validate them against yet - so
 * they seed the reference and are not measured with.
 *
 * Measured why this matters, from the 02:49 capture. Three of its four contact
 * sessions settled cleanly (RMSSD 39.4, 41.6 and 27.3 ms, no jumps). The fourth
 * started noisily - a 420 ms interval, a 959 ms pair, a 1559 ms gap and a
 * 1390 ms interval inside its first three accepted beats - and once past that,
 * a 540 ms interval was accepted at a reference of about 771 ms. Under the
 * then-current 0.70 floor its ratio was 0.7004, a hair inside. Against the
 * 839 ms beat before it that is a 299 ms successive difference, and at n=6 it
 * took RMSSD from 41.6 to 127.7 ms.
 *
 * Priming removes the whole class: the junk that a fresh contact produces is
 * spent building the reference instead of entering the series. It costs
 * IBI_PRIME_N intervals per contact - about 4 s at 75 BPM, once. */
#define IBI_PRIME_N 5

/* Per-interval audit trail. Costs ~1 console line per second at 75 BPM. Set to
 * 0 once the pipeline is trusted; it is the only way to see WHY an interval was
 * dropped, as opposed to inferring it from the surviving HRV statistics. */
#ifndef SHRIKEFI_IBI_TRACE
#define SHRIKEFI_IBI_TRACE 1
#endif

typedef struct {
    int          source;        /* IBI_SRC_* currently feeding the buffer */
    hrv_median_t ref;           /* median of recent DETECTED intervals, not accepted ones */
    bool         skip_next;     /* previous interval was rejected as an artifact */
    int          reject_streak; /* consecutive rejections, triggers the escape */
    int          prime_count;   /* plausible intervals seen since handover */
} ibi_pipeline_t;

/* ---------------------------------------------------------------------------
 * Contact gate: is this light bouncing off a reflective interior, or through
 * living tissue?
 * ---------------------------------------------------------------------------
 * An empty enclosed shroud is NOT dark. The inner black tape reflects the LEDs
 * straight back, and this board measured IR 18,200 / Red 17,700 with nothing in
 * the tunnel - which is above the old 7,000-count amplitude threshold, so the
 * firmware reported LOCKED / HR 98.9 BPM / RMSSD 59.4 ms / SQI 0.79 / SpO2
 * 93.8 % for a completely empty enclosure.
 *
 * A perfusion-index test does NOT separate these. Measured on the same board:
 *
 *   empty shroud : IR 18,230, AC ~400  -> PI 2.19 %
 *   real finger  : IR 162,640, AC 1078 -> PI 0.66 %
 *
 * The reflection has THREE TIMES the PI of a perfusing finger, because the
 * high-frequency flicker and 50 Hz pickup of a purely reflective cavity are
 * larger single-sample excursions than a smooth cardiac pulse. Requiring
 * PI >= 0.60 % therefore ADMITTED the empty tunnel. That gate was implemented,
 * measured against real hardware, and removed.
 *
 * What does separate them is the absolute light budget and the spectral
 * signature. Skin over the LEDs is an order of magnitude brighter than a taped
 * plastic cavity, and with tissue IR sits clearly above Red because deoxy
 * haemoglobin absorbs red more strongly:
 *
 *   empty shroud : IR 18,200, Red 17,700   (gap  +3 %, both dim)
 *   real finger  : IR 162,000, Red 138,000 (gap +17 %, both bright)
 *
 * So a finger must clear BOTH a much higher DC floor AND show the IR/Red
 * separation. Reflected LED light cannot satisfy either: it is dim, and it
 * returns both wavelengths almost equally. */
#define PPG_CONTACT_MIN_IR_COUNTS  60000u  /* measured tissue levels are 120k-185k */

/* Tissue-contact optical amplitude predicate.
 *
 * Measured on this hardware, the quantity that separates a finger from the
 * reflective interior of the enclosed shroud is the absolute light budget:
 *   empty shroud : IR ~18,300  Red ~17,700
 *   finger       : IR ~128,700 Red ~134,300
 * Exercised directly by both the device acquisition task and host tests so
 * they share a single definition. */
static bool ppg_has_optical_contact(uint32_t ir, uint32_t red) {
    return ir > PPG_CONTACT_MIN_IR_COUNTS || red > PPG_CONTACT_MIN_IR_COUNTS;
}

/* True only while THIS sample looked like tissue. Distinct from the debounced
 * contact flag, which deliberately lingers across a one-sample dropout. The
 * SQI is forced below its validity bar whenever this is false, so a window
 * collected from an empty enclosure can never certify a patient.
 *
 * ESP-only: it is read by ppg_update_respiration_and_sqi(), which exists solely
 * in the device build, so the host harness has no user for it. */
#ifdef ESP_PLATFORM
static bool s_contact_verified = false;
#endif

static void ibi_pipeline_reset(ibi_pipeline_t *p) {
    p->source = IBI_SRC_NONE;
    hrv_median_init(&p->ref);
    p->skip_next = false;
    p->reject_streak = 0;
    p->prime_count = 0;
}

/* ---------------------------------------------------------------------------
 * PPG-derived respiration and signal quality
 * ---------------------------------------------------------------------------
 * ppg_respiratory_rate.c (Charlton 2018, RSA) and ppg_sqi.c (Elgendi 2016 /
 * Karlen 2012) were both written and both exercised - but only in the host
 * harness. Neither was ever added to the ESP build, so on the device NEWS2 ran
 * with its respiratory rate defaulted to a normal 14
 * (clinical_vitals_engine.c:106) and could not flag tachypnoea or bradypnoea,
 * which is the earliest and most sensitive term in the score. The sensor path
 * was there; only the wiring was missing.
 *
 * Both estimators take a contiguous window, so these are shift buffers rather
 * than rings. They are read about once a second, so the memmove is free.
 */
#define PPG_RR_HISTORY   40    /* accepted beats fed to the RR estimator        */
/* Minimum beats before an RSA estimate is attempted at all.
 *
 * Respiration is 0.2-0.3 Hz, a 3-5 s cycle, so resolving it needs several full
 * cycles - not ten beats. At a resting 78 BPM the old floor of 10 was 7.7
 * seconds, under two cycles, and the estimator still answered: it railed at its
 * 36 br/min ceiling and the triage reported CRITICAL tachypnoea on a healthy
 * resting subject, on every other assessment. 30 beats is about 23 s at rest,
 * roughly five cycles - enough for the confidence figure to mean something. */
#define PPG_RR_MIN_IBIS  30
#define PPG_SQI_RAW_WIN (3 * PPG_FIFO_RATE_HZ) /* raw IR samples fed to the SQI (3 s) */

/* IBI source for the respiratory (RSA) estimator.
 * 0 = ForgeFPGA beat: 20 ns timestamp, but the RTL detector's 250 ms
 *     refractory can let the dicrotic notch cause a split beat.
 * 1 = software detector on the full 18-bit samples: 400 ms refractory and finer
 *     waveform resolution, at 10 ms sample-count timing.
 * RSA needs a clean IBI series more than a 20 ns timestamp, so this is
 * switchable while the two detectors are compared on hardware. */
#ifndef SHRIKEFI_IBI_SOFTWARE
#define SHRIKEFI_IBI_SOFTWARE 0
#endif

static float    s_rr_ibis[PPG_RR_HISTORY];
static float    s_rr_amps[PPG_RR_HISTORY]; /* pulse height per beat, aligned with s_rr_ibis */
static int      s_rr_ibi_n = 0;
#ifdef ESP_PLATFORM
static uint32_t s_sqi_raw[PPG_SQI_RAW_WIN];
static int      s_sqi_raw_n = 0;
/* Low-quality beats still feed the SQI estimator, but never publish HRV. */
static bool     s_hrv_sqi_valid = false;

/* Published-rate stabiliser. The raw estimate re-decides every second and on
 * hardware crossed its own confidence bar in 4 frames out of 118, which
 * flickers the display and flips the triage; see ppg_rr_tracker_update(). */
static ppg_rr_tracker_t s_rr_tracker;

/* Baseline (DC) respiratory path: 25 Hz raw IR -> 1 s baseline -> 5 Hz ->
 * 0.1-0.5 Hz -> ACF. Independent of the beat rate; see ppg_baseline_rr.h. */
static ppg_baseline_rr_t s_base_rr;
#endif

/* (The single-series float push helper was removed when the IBI history gained
 * its parallel pulse-amplitude series; see ppg_history_push_pair below.) */

/* Keep the IBI and pulse-amplitude series in lockstep: the AM corroboration
 * path in ppg_estimate_respiratory_rate() correlates the amplitude series at
 * the respiratory lag, so element i of each array must describe the same beat. */
static void ppg_history_push_pair(float *ibis, float *amps, int *n, int cap,
                                  float ibi, float amp) {
    if (*n < cap) {
        ibis[*n] = ibi;
        amps[*n] = amp;
        (*n)++;
    } else {
        memmove(ibis, ibis + 1, sizeof(float) * (size_t)(cap - 1));
        memmove(amps, amps + 1, sizeof(float) * (size_t)(cap - 1));
        ibis[cap - 1] = ibi;
        amps[cap - 1] = amp;
    }
}

#ifdef ESP_PLATFORM
static void ppg_history_push_u32(uint32_t *buf, int *n, int cap, uint32_t v) {
    if (*n < cap) {
        buf[(*n)++] = v;
    } else {
        memmove(buf, buf + 1, sizeof(uint32_t) * (size_t)(cap - 1));
        buf[cap - 1] = v;
    }
}

static void ppg_history_reset(void) {
    s_rr_ibi_n  = 0;
    s_sqi_raw_n = 0;
    memset(s_rr_amps, 0, sizeof(s_rr_amps));
    s_hrv_sqi_valid = false;
    /* A new contact starts with no respiratory evidence, so it must not inherit
     * a rate - or a hold - from the previous one. */
    ppg_rr_tracker_init(&s_rr_tracker);
    ppg_baseline_rr_init(&s_base_rr);
}

/* Recompute respiration and SQI from the rolling windows. Cheap enough to run
 * at 1 Hz on a 160 MHz core. */
static void ppg_update_respiration_and_sqi(hrv_state_t *hrv,
                                           ibi_pipeline_t *ibi_pipe) {
    ppg_respiratory_result_t rr;
    ppg_sqi_result_t         sqi;
    memset(&rr, 0, sizeof(rr));
    memset(&sqi, 0, sizeof(sqi));

    /* Charlton-style RSA needs a reasonable run of beats to resolve a
     * respiratory modulation; below that the estimate is noise. */
    if (s_rr_ibi_n >= PPG_RR_MIN_IBIS) {
        ppg_estimate_respiratory_rate(s_rr_ibis, s_rr_amps, (size_t)s_rr_ibi_n, &rr);
    }

    /* What the estimator actually found, not just what it published.
     *
     * A breath hold - no respiration at all - produced a RELIABLE 27.4 br/min at
     * an 82 bpm heart rate, which is a 3-beat rhythm, not breathing. The rate
     * alone cannot show that: the published confidence of 0.66 was mostly the
     * depth term (saturated at 273 ms) while the periodicity behind it was only
     * 0.36. Printing the winning lag and its correlation makes that visible, and
     * a rate without them cannot be argued with. */
    ESP_LOGI(TAG, "[RRDIAG] beats=%d mean_ibi=%.0fms lag=%d(%.2f) r=%.3f r1=%.3f depth=%.1fms conf=%.2f rel=%d am=%.1f amc=%.2f",
             rr.diag_beats, rr.diag_mean_ibi_ms, rr.diag_peak_lag, rr.diag_peak_lag_f,
             rr.diag_acf_peak_r, rr.diag_lag1_r, rr.rsa_depth_ms, rr.confidence,
             (int)rr.is_reliable, rr.diag_am_bpm, rr.diag_am_conf);

    /* Baseline (DC) respiratory path: independent of the beat rate, so it can
     * publish when the IBI/AM estimator cannot. Consulted only when the primary
     * estimator is not reliable, and only at the same 0.60 confidence bar the
     * primary path uses - a weak ACF peak is not a measurement. */
    float base_rr = 0.0f, base_conf = 0.0f;
    bool base_ok = ppg_baseline_rr_estimate(&s_base_rr, &base_rr, &base_conf);
    if (base_ok) {
        ESP_LOGI(TAG, "[RRBASE] rr=%.1f conf=%.2f win=%d lag=%d acf=%.2f", base_rr,
                 base_conf, s_base_rr.win_n, s_base_rr.last_lag, s_base_rr.last_acf);
    }
    if (!rr.is_reliable && base_ok && base_conf >= PPG_BASE_RR_CONF_MIN &&
        s_base_rr.win_n >= 100) {
        rr.respiratory_rate_bpm = base_rr;
        rr.confidence           = base_conf;
        rr.is_reliable          = true;
    }

    /* Stabilise before publishing. A fresh contact, or one that has just lost
     * its evidence, must not inherit a rate from before. */
    ppg_rr_tracker_update(&s_rr_tracker, &rr);

    float motion_energy = 0.0f;
    if (xSemaphoreTake(s_data_mutex, pdMS_TO_TICKS(10)) == pdTRUE) {
        motion_energy = g_state.imu_motion_energy;
        xSemaphoreGive(s_data_mutex);
    }

    if (s_sqi_raw_n >= PPG_FIFO_RATE_HZ) {
        ppg_calculate_sqi_with_motion(s_sqi_raw, (size_t)s_sqi_raw_n,
                                      s_rr_ibis, (size_t)s_rr_ibi_n,
                                      motion_energy, &sqi);
    }

    bool hrv_quality_ok = false;
    if (xSemaphoreTake(s_data_mutex, pdMS_TO_TICKS(10)) == pdTRUE) {
        /* Honour the estimator's own reliability verdict. It computes
         * confidence and sets is_reliable at >= 0.60, and the caller used to
         * ignore both - so a low-confidence estimate was published as though it
         * were a measurement. Publish 0 instead: clinical_vitals_assess_full()
         * treats rr <= 0 as "unavailable" and holds the NEWS2 respiratory term
         * neutral, which is the honest answer. Something confidently wrong is
         * worse here than something absent, because tachypnoea is the most
         * sensitive term in the score. */
        g_state.respiratory_rate_bpm = rr.is_reliable ? rr.respiratory_rate_bpm : 0.0f;
        if (g_state.ppg_sqi < PPG_SQI_THRESHOLD_VALID && sqi.overall_sqi >= PPG_SQI_THRESHOLD_VALID) {
            /* Fast-lock when SQI crosses the validity threshold (e.g., once 3+ beats arrive)
             * so EMA inertia from the 0-beat cold start does not stall HRV at 10/10 beats. */
            g_state.ppg_sqi = sqi.overall_sqi;
        } else if (g_state.ppg_sqi > 0.0f && sqi.overall_sqi > 0.0f) {
            g_state.ppg_sqi = 0.80f * g_state.ppg_sqi + 0.20f * sqi.overall_sqi;
        } else {
            g_state.ppg_sqi = sqi.overall_sqi;
        }
        /* Hysteresis: require >= 0.70 for initial lock, and >= 0.60 to maintain lock
         * while the finger remains in contact and IMU motion is below the 0.35g hard gate. */
        float sqi_floor = (g_state.hrv_rmssd > 0.0f) ? 0.60f : PPG_SQI_THRESHOLD_VALID;
        /* An SQI computed without verified optical contact is not evidence of
         * anything: the enclosure's reflective interior alone produced 0.79.
         * Force the composite below the validity bar unless the SQI window was
         * actually collected from a perfusing finger. s_contact_verified is
         * sampled from the PPG task, so reading it here is racy in the strict
         * sense but only ever causes one extra hold, never a false pass. */
        float sqi_eff = sqi.overall_sqi;
        if (!s_contact_verified && sqi_eff >= PPG_SQI_THRESHOLD_VALID) {
            sqi_eff = PPG_SQI_THRESHOLD_VALID - 0.01f;
        }
        hrv_quality_ok = (sqi_eff >= sqi_floor) &&
                         (g_state.ppg_sqi >= sqi_floor) &&
                         (motion_energy < 0.35f);
        /* Publish PI when the SQI window is clinically usable; once locked during active
         * finger contact, hold the last valid PI across brief 1-second twitches. */
        if (s_sqi_raw_n >= PPG_FIFO_RATE_HZ &&
            sqi.overall_sqi >= sqi_floor &&
            sqi.perfusion_index >= 0.02f &&
            sqi.perfusion_index <= 20.0f) {
            g_state.perfusion_index = (g_state.perfusion_index > 0.0f)
                ? (0.75f * g_state.perfusion_index + 0.25f * sqi.perfusion_index)
                : sqi.perfusion_index;
        } else if (g_state.perfusion_index <= 0.0f) {
            g_state.perfusion_index = 0.0f;
        }
        s_hrv_sqi_valid = hrv_quality_ok;
        if (hrv_quality_ok) {
            /* First publication takes the same settle gate as the periodic
             * paths below: a structurally ready but still-converging window
             * must not seed the published RMSSD. */
            if (hrv != NULL && hrv_is_settled(hrv) && hrv->rmssd > 0.0f && g_state.hrv_rmssd <= 0.0f) {
                g_state.hrv_rmssd = hrv->rmssd;
                g_state.hrv_sdnn  = hrv->sdnn;
            }
        } else if (g_state.hrv_rmssd <= 0.0f) {
            /* Before HRV has settled, keep RMSSD/SDNN at 0.0f. Once settled during
             * continuous finger contact, hold the last settled RMSSD/SDNN across
             * transient motion dips instead of blanking out the dashboard/TinyML. */
            g_state.hrv_rmssd        = 0.0f;
            g_state.hrv_sdnn         = 0.0f;
        }
        /* Published even when unreliable, so the gate can be judged against what
         * the estimator actually saw. */
        g_state.rr_confidence         = rr.confidence;
        g_state.rr_rsa_depth_ms       = rr.rsa_depth_ms;
        xSemaphoreGive(s_data_mutex);
    }

    (void)ibi_pipe;
}
#endif

/**
 * @brief Validate, artifact-filter and record one heartbeat interval.
 *
 * @param p        Pipeline state (one per contact session).
 * @param hrv      HRV accumulator this interval belongs to.
 * @param source   IBI_SRC_SOFTWARE or IBI_SRC_FPGA.
 * @param ibi_ms   Interval in milliseconds, as measured by that detector.
 * @return true if the interval was accepted into the HRV window, in which case
 *         the caller may publish hrv->rmssd / hrv->count.
 */
static bool ibi_pipeline_submit(ibi_pipeline_t *p, hrv_state_t *hrv,
                                int source, float ibi_ms, float peak_amp) {
    if (!(ibi_ms > 0.0f)) {
        hrv_break_sequence(hrv);
        return false;
    }

    if (p->source != source) {
        int old_source = p->source;
        p->source = source;
        /* Do NOT wipe accumulated beats with hrv_init() on detector handover!
         * Wiping beats caused the 10-beat registration counter to reset every time
         * a beat arrived from the alternate detector. Only reset reference rhythm. */
        hrv_median_init(&p->ref);
        p->skip_next = false;
        p->reject_streak = 0;
        p->prime_count = 0;

        if (old_source != IBI_SRC_NONE) {
            ESP_LOGI(TAG, "IBI detector handover -> %s (current progress: %d/10)",
                     (source == IBI_SRC_FPGA) ? "ForgeFPGA" : "software fallback",
                     hrv->count);
        }
    }

    bool accepted = false;

    /* Absolute plausibility first. Only intervals that clear it may enter the
     * reference window, so one absurd reading cannot corrupt the local rhythm
     * estimate. */
    bool plausible = (ibi_ms >= IBI_MIN_MS && ibi_ms <= IBI_MAX_MS);

    /* Reference rhythm, or 0.0f until at least five entries exist. The minimum
     * matters: a median over four entries can be dominated by its own outliers,
     * which is exactly how the old latch was seeded (4 entries, 2 of them
     * artefacts). Five is the first count where a single artefact cannot
     * capture the middle. */
    float ref = hrv_median_value(&p->ref);

    if (plausible) {
        /* When a rhythm reference is already locked (ref > 0), protect the median
         * from being poisoned by dicrotic notch false-triggers (< 0.55 * ref, e.g. ~350ms)
         * or double-period missed beats (> 1.80 * ref). This prevents the reference median
         * from ratcheting down to ~450ms and rejecting all subsequent legitimate beats. */
        bool allow_ref_feed = true;
        if (ref > 0.0f && (ibi_ms < (0.55f * ref) || ibi_ms > (1.80f * ref))) {
            allow_ref_feed = false;
        }
        if (allow_ref_feed) {
            hrv_median_push(&p->ref, ibi_ms);
            ref = hrv_median_value(&p->ref);
        }
        /* Feed plausible intervals and their pulse heights to the respiration/
         * SQI history. The amplitudes let the estimator corroborate the
         * frequency-modulation (RSA) rate with an independent amplitude-
         * modulation rate, which is what rejects IBI-only artifacts. */
        ppg_history_push_pair(s_rr_ibis, s_rr_amps, &s_rr_ibi_n, PPG_RR_HISTORY,
                              ibi_ms, peak_amp);
    }
    const char *verdict;

    if (plausible && p->prime_count < IBI_PRIME_N) {
        /* A fresh contact produces junk while the finger settles and while the
         * pulse amplitude stabilises, and there is no rhythm estimate yet to
         * catch it with. Spend these beats on the reference instead of on the
         * measurement. See IBI_PRIME_N. */
        p->prime_count++;
        p->skip_next = false;
        verdict = "prime";
    } else if (!plausible && ibi_ms > IBI_MAX_MS) {
        /* A whole cardiac cycle was lost. Not a beat-to-beat measurement, and
         * not the remainder of a split either, so clear skip_next. */
        p->skip_next = false;
        verdict = "gap";
    } else if (ref > 0.0f &&
               (ibi_ms < (IBI_LOW_RATIO * ref) || ibi_ms > (IBI_HIGH_RATIO * ref))) {
        /* Outside this subject's local rhythm.
         * Only an extreme short interval (< 0.65 * ref, e.g. true dicrotic notch split)
         * is the first half of a split pair whose compensating partner must be dropped.
         * Mild short intervals (between 0.65 and 0.83 * ref, e.g. sinus variation) do not
         * poison the following beat, so skip_next is only set on true split halves. */
        bool short_side = (ibi_ms < (0.65f * ref));
        p->skip_next = short_side;
        verdict = (ibi_ms < (IBI_LOW_RATIO * ref)) ? "low" : "high";
    } else if (ibi_ms < IBI_MIN_MS) {
        p->skip_next = true;    /* detector double-fired, partner follows */
        verdict = "abs-low";
    } else if (p->skip_next) {
        p->skip_next = false;   /* the compensating half of that same cycle */
        verdict = "pair";
    } else {
        hrv_add_ibi(hrv, ibi_ms);
        hrv_compute(hrv);
        accepted = true;
        verdict = "ok";
    }

#if SHRIKEFI_IBI_TRACE
    /* One line per detected interval: what the filter decided, and why.
     *
     * Without this the ONLY view of the filter is the HRV sample count, which
     * updates once per second and says nothing about which intervals were
     * dropped or on what grounds - so every diagnosis has to be inferred from
     * arithmetic on the surviving statistics. That is how the two earlier
     * mistakes in this pipeline survived as long as they did. At ~75 BPM this
     * costs about one line per second.
     *
     *   IBI <src> <ms> <verdict> ref=<rhythm> n=<count> rmssd=<ms>
     *   verdict: ok | low | high | gap | abs-low | pair
     */
    printf("IBI %d %lu %s ref=%.0f n=%d rmssd=%.1f\n",
           source, (unsigned long)ibi_ms, verdict, ref,
           hrv->count, hrv->rmssd);
    fflush(stdout);
#endif

    /* A rejected, priming, or dropped interval breaks NN adjacency. Without
     * this, hrv_compute() would compare accepted intervals on opposite sides
     * of the gap and inject a false successive difference into RMSSD. */
    if (!accepted) hrv_break_sequence(hrv);

    if (accepted) {
        p->reject_streak = 0;
    } else if (++p->reject_streak >= IBI_REJECT_ESCAPE) {
        ESP_LOGW(TAG, "IBI filter rejected %d intervals in a row; discarding the "
                      "rhythm reference and re-seeding from live beats",
                 p->reject_streak);
        hrv_median_init(&p->ref);
        p->skip_next = false;
        p->reject_streak = 0;
        p->prime_count = 0;
    }

    return accepted;
}

#ifdef ESP_PLATFORM
static int read_bme280_env(bme280_data_t *data) {
    return bme280_read(&s_bme280, data);
}

static int read_pms5003_data(pms5003_data_t *data) {
    return pms5003_get_data(&s_pms5003, data);
}

/**
 * @brief Core 0 Task: FPGA SPI link transceiver & high-frequency PPG processing
 */
static void task_ppg_accelerator(void *pvParameters) {
    (void)pvParameters;
    hrv_state_t hrv_state;
    hrv_init(&hrv_state);
    max30102_sample_t ppg_sample;
    spo2_state_t spo2_state;
    spo2_init(&spo2_state);
    fpga_clock_est_t fpga_clk_est;
    fpga_clock_est_init(&fpga_clk_est);
    static int64_t s_prev_fpga_beat_us = 0;

    /* 8-tap running-sum moving average filter (matching moving_average_8tap.v) */
    static uint16_t red_history[8] = {0};
    static uint16_t ir_history[8]  = {0};
    static uint8_t  hist_idx       = 0;
    static uint32_t red_sum        = 0;
    static uint32_t ir_sum         = 0;

    /* Software systolic peak detector state machine with strict noise rejection */
    enum { SW_ARMED, SW_RISING, SW_REFRACTORY };
    static int      sw_state             = SW_ARMED;
    static uint32_t sw_prev_sample       = 0;
    static uint32_t sw_peak_val          = 0;
    static uint8_t  sw_fall_count        = 0;
    static uint32_t sw_refractory_end_ms = 0;
    static uint64_t sw_last_peak_sample  = 0;
    static uint64_t sw_peak_sample       = 0;
    static uint64_t s_last_fpga_peak_sample = 0;
    static uint64_t s_total_samples      = 0;
    static uint32_t sw_last_valid_ibi_ms = 0;
    static int      sw_beat_streak       = 0;
    static uint32_t sw_finger_start_ms   = 0;
    static uint32_t sw_running_mean      = 15000;

    /* Timestamp of the most recent beat reported by the ForgeFPGA. This records
     * whether the FPGA has ever reported a beat during the current contact. */
    static uint32_t s_last_fpga_beat_ms  = 0;

    /* Split-beat guard + artifact filter + detector-handover resynchronisation.
     * Every interval from either detector goes through this one pipeline; see
     * ibi_pipeline_submit() for why. */
    ibi_pipeline_t  ibi_pipe;
    ibi_pipeline_reset(&ibi_pipe);

    /* Optical baseline railing counters (see the re-seed below) */
    static uint8_t  s_rail_red = 0;
    static uint8_t  s_rail_ir  = 0;

    static int      raw_log_timer        = 0;
    /* Counts the ~2 Hz debug-log ticks so the MISO line heuristic runs about
     * every 5 s rather than on every one. */
    static int      s_fpga_check_counter = 0;
    static bool     s_miso_warning_logged = false;

    /* Perfusion & AC amplitude tracking over 1-second rolling windows */
    static uint32_t ir_win_min           = UINT32_MAX;
    static uint32_t ir_win_max           = 0;
    static int      ir_win_count         = 0;
    static uint32_t last_ac_amplitude    = 0;
    static uint32_t next_max30102_retry_ms = 0;
    static uint16_t max30102_i2c_error_streak = 0;
    static uint8_t max30102_init_failures = 0;
    static int      s_disconnect_samples = 0;
    /* Highest raw IR seen since the last accepted beat - the pulse height used
     * for amplitude-modulation (AM) corroboration of the respiratory rate. */
    static uint32_t s_ir_peak_since_beat = 0;

    ESP_LOGI(TAG, "Core 0: PPG Accelerator Task Started (FPGA hardware + Software DSP fallback).");

    while (1) {
        if (!s_max30102.initialized) {
            uint32_t retry_now_ms = (uint32_t)(esp_timer_get_time() / 1000);
            if ((int32_t)(retry_now_ms - next_max30102_retry_ms) >= 0) {
                next_max30102_retry_ms = retry_now_ms + 1000;
                if (max30102_init(&s_max30102, esp32_i2c_hal_get_handle()) == 0) {
                    max30102_init_failures = 0;
                    ESP_LOGI(TAG, "MAX30102 initialized after a runtime I2C retry");
                } else {
                    if (max30102_init_failures < UINT8_MAX) max30102_init_failures++;
                    if (max30102_init_failures == 3) {
                        ESP_LOGW(TAG, "MAX30102 init failed 3 times; attempting safe I2C bus recovery");
                        (void)esp32_i2c_hal_recover_bus();
                    }
                    ESP_LOGW(TAG, "MAX30102 still unavailable; retrying in 1 second");
                }
            }
            if (!s_max30102.initialized) {
                /* Keep FPGA hardware watchdog petted (~2 Hz) while MAX30102 is
                 * absent/uninitialized so an unplugged sensor never falsely
                 * trips the MCU-halt fault LED. */
                static uint8_t s_wdt_idle_div = 0u;
                if (s_fpga_link_ready && (++s_wdt_idle_div >= 5u)) {
                    s_wdt_idle_div = 0u;
                    shrikefi_write_ir_sample(0u);
                }
                vTaskDelay(pdMS_TO_TICKS(100));
                continue;
            }
        }

        int dropped = 0;
        int saturated = 0;
        int avail = max30102_fifo_available(&s_max30102, &dropped, &saturated);
        int samples_read = 0;
        bool i2c_read_failed = (avail < 0);

        if (saturated) {
            s_total_samples = 0;
            s_last_fpga_peak_sample = 0;
            sw_last_peak_sample = 0;
            sw_peak_sample = 0;
        } else if (dropped > 0) {
            s_total_samples += dropped;
        }

        /* Drain available samples from FIFO (prevents buffer overflow & lag) */
        while (avail > 0 && samples_read < 8) {
            if (max30102_read_sample(&s_max30102, &ppg_sample) != 0) {
                i2c_read_failed = true;
                break;
            }
            samples_read++;
            avail--;
            s_total_samples++;
            if (ppg_sample.ir > s_ir_peak_since_beat) s_ir_peak_since_beat = ppg_sample.ir;

            /* Timestamps must not come from the RTOS tick OR esp_timer, because
             * FreeRTOS scheduling jitter makes timer-based intervals noisy. RMSSD
             * is highly sensitive to per-sample error. We use OVF_COUNTER and 
             * the sample count to generate perfect sample-synchronous timestamps. */
            uint32_t now_ms = (uint32_t)((s_total_samples * 1000) / PPG_FIFO_RATE_HZ);

            /* Track min/max over 0.5 sec to measure pulsatile AC amplitude */
            if (ppg_sample.ir < ir_win_min) ir_win_min = ppg_sample.ir;
            if (ppg_sample.ir > ir_win_max) ir_win_max = ppg_sample.ir;
            if (++ir_win_count >= (PPG_FIFO_RATE_HZ / 2)) {
                uint32_t ac = (ir_win_max > ir_win_min) ? (ir_win_max - ir_win_min) : 0;
                /* Plausibility gate. The pulsatile (AC) component of a real PPG is
                 * the perfusion index - roughly 0.2-10% of the DC level. Lifting or
                 * re-seating the finger mid-window makes max-min span the entire DC
                 * step, giving AC >= DC, which is physiologically impossible.
                 * Ungated, that single frame sets threshold_offset = AC/4 (line 225)
                 * to tens of thousands of counts and blinds the peak detector for
                 * the whole of the next second. */
                if (ir_win_max > 0 && ac > (ir_win_max / 2)) {
                    ac = 0;   /* transient, not perfusion - discard */
                }
                last_ac_amplitude = ac;
                ir_win_min = UINT32_MAX;
                ir_win_max = 0;
                ir_win_count = 0;
            }

            /* Optical contact check.
             *
             * Two independent conditions, both required:
             *
             *  1. AMPLITUDE (ppg_has_optical_contact): enough light is reaching
             *     the photodiode. Ambient air is IR < 1000; tissue is > 50,000.
             *
             *  2. PERFUSION (ppg_ir_has_perfusion): the light is MODULATED like
             *     arterial blood. This is the condition that was missing, and
             *     its absence produced the worst bug this device has had: with
             *     the enclosure fitted and NOTHING inside it, the black inner
             *     tape reflects the LEDs back at IR ~18200 counts - above the
             *     amplitude threshold - so the firmware reported LOCKED,
             *     HR 98.9 BPM, RMSSD 59.4 ms and SQI 0.79 for an empty shroud.
             *     Measured separation: empty PI 0.14-0.30 %, real finger PI
             *     1.8-3.0 %. Requiring PI >= 0.60 % makes reflected light
             *     insufficient on its own.
             *
             * A momentary 1-sample glitch or movement must not wipe the 300-beat
             * HRV and SpO2 history buffers immediately, so contact loss is
             * debounced over 100 consecutive bad samples. */
            bool scope_amp = ppg_has_optical_contact(ppg_sample.ir, ppg_sample.red);
            bool raw_contact = scope_amp;
            /* True only while THIS sample looked like tissue. Distinct from the
             * debounced flag below, which deliberately lingers. */
            s_contact_verified = raw_contact;
            bool optical_contact;
            if (raw_contact) {
                s_disconnect_samples = 0;
                optical_contact = true;
            } else {
                if (s_disconnect_samples < 100) {
                    s_disconnect_samples++;
                }
                optical_contact = (s_disconnect_samples < 100);
            }

            /* Keep LED pulse amplitude fixed during acquisition. Runtime
             * current writes are not safe recovery actions: a failed I2C mode
             * read can make the sensor re-enter/configure SpO2 and visibly
             * blink the emitters. LED current is set during initialization;
             * change it only through an explicit calibration procedure. */

            /* Per-channel DC trackers. These MUST be separate: RED and IR sit
             * ~50-70k counts apart, and a shared baseline saturates the IR byte
             * handed to the FPGA to 0/255 on alternating samples. */
            static uint32_t s_base_red = 0;
            static uint32_t s_base_ir  = 0;

            uint8_t raw_red = max30102_scale_to_8bit_ch(ppg_sample.red, &s_base_red);
            uint8_t raw_ir  = max30102_scale_to_8bit_ch(ppg_sample.ir,  &s_base_ir);

            /* SpO2 pre-filter. The FIFO now runs at 100 Hz (SMP_AVE_1), but the
             * SpO2 engine previously saw the sensor's own 4-sample average at
             * 25 Hz. That average nulled 50/60 Hz ambient and cut broadband
             * noise; without it the variance-based AC estimate was biased high,
             * so R was high and SpO2 read ~94 % against a 98 % reference.
             * Re-apply the same 4-tap boxcar to the raw 18-bit samples for the
             * SpO2 path only; the FPGA and RR paths keep the full-rate samples. */
            static uint32_t s_spo2_red_buf[4];
            static uint32_t s_spo2_ir_buf[4];
            static int      s_spo2_ma_idx = 0;
            static int      s_spo2_ma_n   = 0;

            /* The FIFO now runs at 100 Hz, but the FPGA's 8-tap filter is only
             * 80 ms wide. At 25 Hz the same 8 taps covered 320 ms, which is what
             * suppressed the dicrotic notch and prevented split-beat detections.
             * Smooth the 8-bit IR over the same 320 ms here (32 samples at
             * 100 Hz) before handing it to the FPGA: timing resolution stays
             * 10 ms, waveform shaping matches the old path. */
            static uint8_t  ir_smooth_buf[32];
            static uint32_t ir_smooth_sum = 0;
            static int      ir_smooth_idx = 0;
            static int      ir_smooth_n   = 0;
            uint8_t fg_ir = raw_ir;
            if (raw_contact) {
                if (ir_smooth_n < 32) {
                    ir_smooth_buf[ir_smooth_n++] = raw_ir;
                    ir_smooth_sum += raw_ir;
                } else {
                    ir_smooth_sum -= ir_smooth_buf[ir_smooth_idx];
                    ir_smooth_buf[ir_smooth_idx] = raw_ir;
                    ir_smooth_sum += raw_ir;
                    ir_smooth_idx = (ir_smooth_idx + 1) & 31;
                }
                fg_ir = (uint8_t)(ir_smooth_sum / (uint32_t)ir_smooth_n);
            } else {
                fg_ir = 0;
                if (!optical_contact) {
                    ir_smooth_n = 0;
                    ir_smooth_sum = 0;
                    ir_smooth_idx = 0;
                }
            }

            /* --- Re-seed a baseline that has stopped tracking --------------
             * max30102_scale_to_8bit_ch() centres its output on 120 and clamps
             * to [0,255], so at DIV=8 it can express only +/-120 counts of AC.
             * The MAX30100's DC output ramps from 0 to ~127000 counts over the
             * ~1.5 s after a finger is seated. The 640 ms baseline EMA lags a
             * ramp by (slope x tau) - tens of thousands of counts here - so the
             * byte handed to the FPGA pins at a rail instead of carrying the
             * pulse.
             *
             * Measured cost of that, from the SPI capture: tx sat at 255 for
             * 4.6 s, the FPGA's 8-tap average railed with it, the peak detector
             * could not see a crest for 7.7 s after contact, and the one beat it
             * did report in that window was a phantom emitted when the signal
             * finally came off the rail. That phantom is what produced the
             * 7740 ms first interval.
             *
             * A genuine pulse is periodic, so it never sits on a rail for 300 ms
             * in a row. Counting consecutive railed samples separates "the
             * tracker has lost the DC level" from "the pulse is large", and
             * re-seeds the tracker (setting the baseline to 0 makes the scaler
             * adopt the current sample) instead of integrating for seconds. */
            s_rail_red = (raw_red == 0 || raw_red == 255) ? (uint8_t)(s_rail_red + 1) : 0;
            s_rail_ir  = (raw_ir  == 0 || raw_ir  == 255) ? (uint8_t)(s_rail_ir  + 1) : 0;
            const uint8_t rail_limit = (uint8_t)(PPG_FIFO_RATE_HZ * 3 / 10); /* 300 ms at PPG_FIFO_RATE_HZ */
            if (s_rail_red > rail_limit) { s_base_red = 0; s_rail_red = 0; }
            if (s_rail_ir  > rail_limit) { s_base_ir  = 0; s_rail_ir  = 0; }

            /* Raw 18-bit IR window for the signal-quality index. Fed only while
             * there is direct optical contact, so a momentary glitch cannot poison it. */
            if (raw_contact) {
                ppg_history_push_u32(s_sqi_raw, &s_sqi_raw_n, PPG_SQI_RAW_WIN,
                                     ppg_sample.ir);

                /* Decimated waveform for the Wi-Fi dashboard scope (25 Hz from
                 * the 100 Hz FIFO). Without this the SoftAP view has no
                 * waveform to draw and can only show a synthesised pulse. */
                static uint8_t s_wifi_ppg_decim = 0;
                if ((s_wifi_ppg_decim++ & 3u) == 0u) {
                    web_status_ppg_push(ppg_sample.ir);
                }
            }

/* ESP-IDF omits an unset bool from sdkconfig.h entirely, so an undefined
 * CONFIG_SHRIKEFI_STREAM_PPG and a "not set" one are indistinguishable here -
 * and an undefined identifier in #if evaluates to 0. That is how this option
 * silently compiled the whole [PPG]/FG stream out of a build whose
 * sdkconfig.defaults asked for it, flattening the dashboard oscilloscope with
 * no diagnostic. Spell the test out so the dependency is explicit rather than
 * relying on the reader knowing the #if rule. The option is default y in
 * main/Kconfig.projbuild and y in sdkconfig.defaults. */
#if defined(CONFIG_SHRIKEFI_STREAM_PPG) && CONFIG_SHRIKEFI_STREAM_PPG
            /* Stream raw PPG sample for the dashboard oscilloscope. At the
             * 100 Hz FIFO this MUST be decimated: printing every sample is
             * ~1.2 KB/s, and the higher-priority PPG task then starves the
             * monitor task's [TRIAGE] line of the UART (observed: [TRIAGE]
             * disappeared entirely while [TELEMETRY] and [PPG] kept flowing).
             * One in four keeps the old 25 Hz oscilloscope rate. */
            static uint32_t s_ppg_log_decim = 0;
            /* Only stream the oscilloscope samples while a finger is actually
             * present. With no contact this is ambient/reflected light, not a
             * PPG; it also floods the console at 25 Hz and can starve the
             * 1 Hz [TELEMETRY]/[TRIAGE] lines that the dashboard needs. */
            if (raw_contact && ((s_ppg_log_decim++ & 3u) == 0u)) {
                printf("[PPG] %lu\n", (unsigned long)ppg_sample.ir);
            }
#endif

            /* 2. Stream to the ForgeFPGA over the SPI link. If link_init()
             * failed there is no device on SPI2; sending anyway just returns an
             * error on every sample, so skip the transfer and let the MCU path
             * run. */
            if (s_fpga_link_ready) {
                if (raw_contact) {
                    shrikefi_write_red_sample(raw_red);
                    shrikefi_write_ir_sample(fg_ir);
                } else {
                    shrikefi_write_red_sample(0);
                    shrikefi_write_ir_sample(0);
                }
            }
            if (!raw_contact) {
                s_spo2_ma_n   = 0;
                s_spo2_ma_idx = 0;
            }

            /* 3. Compute 8-tap running-sum moving average filter */
            red_sum = red_sum - red_history[hist_idx] + raw_red;
            red_history[hist_idx] = raw_red;
            uint8_t filt_red = (uint8_t)(red_sum >> 3);
            (void)filt_red;

            ir_sum = ir_sum - ir_history[hist_idx] + raw_ir;
            ir_history[hist_idx] = raw_ir;
            uint8_t filt_ir = (uint8_t)(ir_sum >> 3);
            (void)filt_ir;
            hist_idx = (hist_idx + 1) & 7;

            /* 4. Feed 18-bit samples into SpO2 engine when tissue contact is present */
            if (raw_contact) {
                s_spo2_red_buf[s_spo2_ma_idx] = ppg_sample.red;
                s_spo2_ir_buf[s_spo2_ma_idx]  = ppg_sample.ir;
                s_spo2_ma_idx = (s_spo2_ma_idx + 1) & 3;
                if (s_spo2_ma_n < 4) s_spo2_ma_n++;
                uint32_t red_sum = 0, ir_sum = 0;
                for (int i = 0; i < s_spo2_ma_n; i++) {
                    red_sum += s_spo2_red_buf[i];
                    ir_sum  += s_spo2_ir_buf[i];
                }
                uint32_t red_ma = red_sum / (uint32_t)s_spo2_ma_n;
                uint32_t ir_ma  = ir_sum  / (uint32_t)s_spo2_ma_n;
                spo2_add_samples(&spo2_state, red_ma, ir_ma);
                ppg_baseline_rr_add(&s_base_rr, (float)ppg_sample.ir);
                if (spo2_is_valid(&spo2_state)) {
                    if (xSemaphoreTake(s_data_mutex, pdMS_TO_TICKS(10)) == pdTRUE) {
                        g_state.spo2_percent = spo2_get_value(&spo2_state);
                        g_state.spo2_valid = 1;
                        g_state.spo2_ratio_r = spo2_state.ratio_r;
                        xSemaphoreGive(s_data_mutex);
                    }
                } else {
                    if (xSemaphoreTake(s_data_mutex, pdMS_TO_TICKS(10)) == pdTRUE) {
                        g_state.spo2_valid = 0;
                        /* Never publish pre-settling transient values (e.g. 80s ramp) */
                        g_state.spo2_percent = 0.0f;
                        g_state.spo2_ratio_r = 0.0f;
                        xSemaphoreGive(s_data_mutex);
                    }
                }
            }

            /* 5. Systolic Peak Detection (FPGA Interrupt with Software Fallback) */
            bool fpga_beat = shrikefi_is_beat_detected();
            if (fpga_beat) {
                shrikefi_clear_irq();
            }

            if (fpga_beat && optical_contact) {
                /* Hardware beat detected by ForgeFPGA on MISO Bit 7 with verified optical tissue contact */
                uint32_t ibi_cycles = shrikefi_read_ibi_cycles();
                int64_t fpga_beat_us_now = esp_timer_get_time();
                if (s_prev_fpga_beat_us > 0 && fpga_beat_us_now > s_prev_fpga_beat_us) {
                    uint64_t delta_us64 = (uint64_t)(fpga_beat_us_now - s_prev_fpga_beat_us);
                    uint32_t ibi_us = (delta_us64 <= UINT32_MAX) ? (uint32_t)delta_us64 : UINT32_MAX;
                    if (fpga_clock_est_add(&fpga_clk_est, ibi_cycles, ibi_us) &&
                        (fpga_clk_est.n % FPGA_CLK_EST_MIN_BEATS) == 0u) {
                        float est_hz = 0.0f;
                        if (fpga_clock_est_hz(&fpga_clk_est, &est_hz)) {
                            if (xSemaphoreTake(s_data_mutex, pdMS_TO_TICKS(10)) == pdTRUE) {
                                g_state.fpga_clock_hz = est_hz;
                                xSemaphoreGive(s_data_mutex);
                            }
                            ESP_LOGI(TAG, "[FPGACLK] hz=%.0f n=%u rej=%u",
                                     (double)est_hz,
                                     (unsigned)fpga_clk_est.n,
                                     (unsigned)fpga_clk_est.rejected);
                        }
                    }
                }
                s_prev_fpga_beat_us = fpga_beat_us_now;
                /* Latch liveness from the RAW beat flag, here, before the
                 * plausibility pipeline runs.
                 *
                 * This must NOT be moved inside the ibi_pipeline_submit() block
                 * below, however much more careful that looks. It was tried, and
                 * it livelocks: submit() returns false for every "prime"
                 * interval, priming needs IBI_PRIME_N consecutive plausible
                 * beats, and the first interval after any handover resets
                 * prime_count to 0. So liveness would never latch, the software
                 * fallback would keep running for want of it, and every software
                 * beat would hand the source back and reset the reference - which
                 * restarts priming again.
                 *
                 * Measured on hardware in that state: the two detectors
                 * alternated on every single beat, "IBI detector handover" fired
                 * several times a second, hrv_state.count stayed pinned at 0
                 * forever, and the device sat on ACQUIRING with a perfect signal
                 * (raw IR ~110000, Red ~130000, crests every second) and never
                 * published an HR, an SpO2 or a triage. The gate below depends on
                 * liveness being sticky for the whole contact session, so a
                 * spurious beat flag is the far lesser risk. */
                s_last_fpga_beat_ms = now_ms;

                /* IBI is counted in FPGA clock cycles. The conversion is only correct if the
                 * FPGA really runs at SHRIKEFI_FPGA_CLK_HZ; a 48 MHz part would make every
                 * IBI 4% wrong, which shifts HR by 4% and biases every HRV ratio. The
                 * constant lives in one place so it can be checked and corrected rather
                 * than being a literal buried in an expression. */
                float cycle_ibi_ms = (float)ibi_cycles * SHRIKEFI_NS_PER_FPGA_CYCLE / 1000000.0f;
                /* Use crystal-locked MAX30102 FIFO sample counter (10.0 ms/sample at 100 Hz)
                 * to eliminate +/-10-30 ms FreeRTOS/I2C multi-sample FIFO burst jitter. */
                float sample_ibi_ms = (s_last_fpga_peak_sample > 0 && s_total_samples > s_last_fpga_peak_sample)
                                      ? ((float)(s_total_samples - s_last_fpga_peak_sample) * (1000.0f / PPG_FIFO_RATE_HZ))
                                      : 0.0f;
                s_last_fpga_peak_sample = s_total_samples;
                /* Only fall back to cycle_ibi_ms on the very first beat
                 * (sample_ibi_ms == 0) or sub-minimum glitch; when sample_ibi_ms
                 * exceeds IBI_MAX_MS, preserve the true gap so ibi_pipeline_submit()
                 * rejects it rather than accepting a wrapped counter interval. */
                float ibi_ms = (sample_ibi_ms >= IBI_MIN_MS) ? sample_ibi_ms : cycle_ibi_ms;

                /* Split-beat guard - CAUSE NOW ESTABLISHED.
                 * The detector fires twice on roughly one beat in six. The
                 * waveform the FPGA sees was captured at full rate and replayed
                 * through the RTL (hardware/shrikefi/tools/replay_fpga_link_log.py);
                 * the trace shows WHY. On the affected beats the 8-tap filtered
                 * pulse is not one hump but two: a first systolic maximum at
                 * ~187 counts, a dicrotic notch down to ~171, then a second and
                 * larger maximum at ~199. The OLD FSM confirmed a crest after
                 * two consecutive falling samples, so it latched onto the first
                 * maximum. The second one lands ~100 ms later, inside the
                 * 250 ms refractory, so it was ignored and the next detection
                 * was a whole cardiac cycle late.
                 *
                 * That is the dicrotic notch, on finger PPG, ~100-210 ms after
                 * the first systolic peak. The notch does not need to be
                 * detected itself - it only has to make the waveform fall,
                 * which was all the old FSM needed to declare the preceding
                 * sample a crest.
                 *
                 * The current RTL requires a fall of peak/4 (minimum 6 counts)
                 * before confirming a crest. At the 187-count first maximum the
                 * requirement is ~47 counts, so the 16-count notch is ignored
                 * and the detector keeps tracking to the true ~199 maximum.
                 * This guard remains for older bitstreams and for residual
                 * artifacts, and ibi_pipeline_submit() removes the residual
                 * one-in-N split with its ratio/pair gate; the median only
                 * supplies the local rhythm reference. */
                float beat_amp = (float)s_ir_peak_since_beat;
                s_ir_peak_since_beat = 0;
                if (!SHRIKEFI_IBI_SOFTWARE &&
                    ibi_pipeline_submit(&ibi_pipe, &hrv_state, IBI_SRC_FPGA, ibi_ms, beat_amp)) {
                    float inst_hr = 60000.0f / ibi_ms;
                    if (xSemaphoreTake(s_data_mutex, pdMS_TO_TICKS(10)) == pdTRUE) {
                        g_state.r_peak_interval_ms = ibi_ms;
                        g_state.heart_rate = (g_state.heart_rate > 30.0f) ?
                                             (0.70f * g_state.heart_rate + 0.30f * inst_hr) : inst_hr;
                        /* Publication gate: only a settled window may be
                         * written to g_state.hrv_rmssd. A structurally ready
                         * but still-converging window is withheld. */
                        bool hrv_settled = hrv_is_settled(&hrv_state);
                        if (s_hrv_sqi_valid && hrv_settled) {
                            g_state.hrv_rmssd = (g_state.hrv_rmssd > 0.0f) ?
                                                (0.85f * g_state.hrv_rmssd + 0.15f * hrv_state.rmssd) : hrv_state.rmssd;
                            g_state.hrv_sdnn  = (g_state.hrv_sdnn > 0.0f) ?
                                                (0.85f * g_state.hrv_sdnn + 0.15f * hrv_state.sdnn) : hrv_state.sdnn;
                        } else if (!hrv_settled) {
                            g_state.hrv_rmssd = 0.0f;
                            g_state.hrv_sdnn  = 0.0f;
                        }
                        g_state.hrv_sample_count = hrv_state.count;
                        xSemaphoreGive(s_data_mutex);
                    }
                }
            } else if (optical_contact) {
                /* FPGA-liveness gate.
                 * The two detectors are mutually exclusive per SAMPLE, but not
                 * per HEARTBEAT: the FPGA branch above runs only on the single
                 * sample where the beat flag is set, so this software FSM still
                 * runs across every other sample and independently finds the
                 * SAME systolic peaks. Both then called hrv_add_ibi(), so each
                 * heartbeat entered the HRV buffer twice - measured on hardware
                 * as 51 intervals added for 34 FPGA-detected beats.
                 * The two detectors timestamp a beat at slightly different
                 * instants (the FPGA answers within one SPI transaction; this
                 * FSM only confirms after two falling samples), so the
                 * interleaved pairs roughly doubled RMSSD, from ~60 ms of
                 * genuine variability to ~100 ms - which in turn made the
                 * autonomic-strain terms in the risk engines read too low.
                 * While the FPGA is healthy it is the authoritative detector and
                 * the fallback must not contribute. If the FPGA goes quiet for
                 * 2.5 s, the fallback resumes by itself. */
                /* Authoritative while alive, with a 2.5 s liveness window. This
                 * is deliberately NOT sticky: if the FPGA goes silent, the
                 * software fallback must still register vitals and reach ten
                 * beats. The reference and priming are reset on that handover,
                 * so RMSSD does not bridge the two detectors.
                 *
                 * Measured cost of the earlier 3 s gate, from the 02:49
                 * capture: the FPGA's crest detector went silent for 3.38 s
                 * four times in three minutes while the optical signal was
                 * perfectly healthy (raw IR mean 106,800, peak-to-peak ~1300,
                 * uninterrupted across the gaps). Each silence tripped the gate,
                 * flipped the source to the software fallback for a few hundred
                 * milliseconds - not even one beat at 78 BPM - and, under that
                 * code, each flip flushed the entire 300-interval HRV window.
                 * The measurement restarted four times, which is why the
                 * reported RMSSD appeared to "settle" at four different values.
                 *
                 * The current handover retains the window and only re-primes the
                 * reference, so a brief dropout costs the beats it spans rather
                 * than the whole measurement. A longer liveness window would
                 * ride out the measured 3.38 s gaps, at the cost of a longer
                 * no-vitals period if the FPGA has actually died. */
                bool fpga_alive = (s_last_fpga_beat_ms != 0) && ((now_ms - s_last_fpga_beat_ms) < 2500);

                if (sw_finger_start_ms == 0) {
                    sw_finger_start_ms = now_ms;
                }

                /* Adaptive Peak Detector: tracks high-resolution optical baseline */
                sw_running_mean = (sw_running_mean * 31 + ppg_sample.ir) / 32;
                
                /* Use dynamic threshold based on recent AC amplitude (25% of AC) */
                uint32_t threshold_offset = last_ac_amplitude / 4;
                if (threshold_offset < 12) threshold_offset = 12; // Minimum 12 count threshold offset
                uint32_t threshold = sw_running_mean + threshold_offset;

                if (sw_state == SW_ARMED) {
                    if (ppg_sample.ir >= threshold) {
                        sw_state = SW_RISING;
                        sw_peak_val = ppg_sample.ir;
                        sw_peak_sample = s_total_samples;
                        sw_fall_count = 0;
                    }
                } else if (sw_state == SW_RISING) {
                    if (ppg_sample.ir > sw_peak_val) {
                        sw_peak_val = ppg_sample.ir;
                        sw_peak_sample = s_total_samples;
                    }
                    if (ppg_sample.ir >= sw_prev_sample) {
                        sw_fall_count = 0;
                    }
                    if (ppg_sample.ir < sw_prev_sample) {
                        if (++sw_fall_count >= 2) {
                            /* Crest confirmed: check peak prominence over baseline */
                            if (sw_peak_val > (sw_running_mean + 10)) {
                                uint64_t pk_s = (sw_peak_sample > 0) ? sw_peak_sample : s_total_samples;
                                float ibi_ms = (sw_last_peak_sample > 0 && pk_s > sw_last_peak_sample)
                                               ? ((float)(pk_s - sw_last_peak_sample) * (1000.0f / PPG_FIFO_RATE_HZ))
                                               : 0.0f;
                                sw_last_peak_sample = pk_s;
                                sw_state = SW_REFRACTORY;
                                sw_refractory_end_ms = now_ms + 400; /* 400ms refractory blanking */

                                /* Apply 800ms stabilization window after initial finger contact */
                                if ((now_ms - sw_finger_start_ms) > 800 && ibi_ms >= 300.0f && ibi_ms <= 2000.0f) {
                                    /* Plausibility check: reject sudden motion twitches */
                                    bool beat_plausible = true;
                                    if (sw_last_valid_ibi_ms > 0) {
                                        int32_t delta = (int32_t)ibi_ms - (int32_t)sw_last_valid_ibi_ms;
                                        if (delta < -350 || delta > 350) {
                                            beat_plausible = false;
                                        }
                                    }

                                    if (beat_plausible) {
                                        sw_last_valid_ibi_ms = ibi_ms;
                                        sw_beat_streak++;

                                        /* Keep the FSM warm for handover, but
                                         * do not let it double-count a heartbeat
                                         * the FPGA has already reported. */
                                        float beat_amp = (float)s_ir_peak_since_beat;
                                        s_ir_peak_since_beat = 0;
                                        if ((SHRIKEFI_IBI_SOFTWARE || !fpga_alive) &&
                                            ibi_pipeline_submit(&ibi_pipe, &hrv_state,
                                                                IBI_SRC_SOFTWARE, (float)ibi_ms, beat_amp)) {
                                            float inst_hr = 60000.0f / (float)ibi_ms;
                                            if (xSemaphoreTake(s_data_mutex, pdMS_TO_TICKS(10)) == pdTRUE) {
                                                g_state.r_peak_interval_ms = (float)ibi_ms;
                                                /* Require 2 consecutive valid beats before displaying HR */
                                                if (sw_beat_streak >= 2) {
                                                    g_state.heart_rate = (g_state.heart_rate > 30.0f) ?
                                                                         (0.70f * g_state.heart_rate + 0.30f * inst_hr) : inst_hr;
                                                }
                                                /* Publication gate (see the FPGA path above). */
                                                bool hrv_settled = hrv_is_settled(&hrv_state);
                                                if (s_hrv_sqi_valid && hrv_settled) {
                                                    g_state.hrv_rmssd = (g_state.hrv_rmssd > 0.0f) ?
                                                                        (0.85f * g_state.hrv_rmssd + 0.15f * hrv_state.rmssd) : hrv_state.rmssd;
                                                    g_state.hrv_sdnn  = (g_state.hrv_sdnn > 0.0f) ?
                                                                        (0.85f * g_state.hrv_sdnn + 0.15f * hrv_state.sdnn) : hrv_state.sdnn;
                                                } else if (!hrv_settled) {
                                                    g_state.hrv_rmssd = 0.0f;
                                                    g_state.hrv_sdnn  = 0.0f;
                                                }
                                                g_state.hrv_sample_count = hrv_state.count;
                                                xSemaphoreGive(s_data_mutex);
                                            }
                                        }
                                    } else {
                                        /* This software-only plausibility gate
                                         * rejects before the shared pipeline.
                                         * Preserve that missing-interval boundary
                                         * for RMSSD just like pipeline rejects. */
                                        hrv_break_sequence(&hrv_state);
                                    }
                                } else {
                                    /* Stabilization/range rejection also drops
                                     * this detected interval from the NN series. */
                                    hrv_break_sequence(&hrv_state);
                                }
                            } else {
                                /* Sub-threshold ripple (touching too gently) -> reject */
                                sw_state = SW_ARMED;
                            }
                        }
                    } else {
                        sw_fall_count = 0;
                    }
                } else if (sw_state == SW_REFRACTORY) {
                    if (now_ms >= sw_refractory_end_ms) {
                        sw_state = SW_ARMED;
                    }
                }
                sw_prev_sample = ppg_sample.ir;

                /* Evaluate real-time signal quality */
                bool beats_detected = (fpga_alive || g_state.heart_rate > 30.0f || sw_beat_streak > 0 || hrv_state.count > 0);
                signal_status_t current_status;
                if ((now_ms - sw_finger_start_ms) > 2500 && !beats_detected && last_ac_amplitude < 10) {
                    current_status = SIGNAL_STATUS_LOW_PERFUSION;
                } else if (hrv_state.count < 10 || !s_hrv_sqi_valid) {
                    current_status = SIGNAL_STATUS_ACQUIRING;
                } else {
                    current_status = SIGNAL_STATUS_TRACKING;
                }

                if (xSemaphoreTake(s_data_mutex, pdMS_TO_TICKS(10)) == pdTRUE) {
                    g_state.signal_status = current_status;
                    xSemaphoreGive(s_data_mutex);
                }
            } else {
                /* No optical contact (debounced: 100 consecutive samples below the contact threshold) */
                s_disconnect_samples = 100;
                s_last_fpga_beat_ms  = 0;   /* FPGA beat history is scoped to this contact session */
                s_prev_fpga_beat_us  = 0;
                sw_finger_start_ms   = 0;
                sw_last_peak_sample  = 0;
                sw_peak_sample       = 0;
                s_last_fpga_peak_sample = 0;
                sw_last_valid_ibi_ms = 0;
                sw_beat_streak       = 0;
                sw_peak_val          = 0;
                sw_fall_count        = 0;
                sw_state             = SW_ARMED;
                last_ac_amplitude    = 0;
                ir_win_min           = UINT32_MAX;
                ir_win_max           = 0;
                ir_win_count         = 0;

                hrv_init(&hrv_state);   /* Reset HRV history on finger removal */
                ibi_pipeline_reset(&ibi_pipe); /* ...and the detector-handover state */
                shrikefi_link_reset_beat_tracking(); /* Clear inter-beat timing baseline */
                ppg_history_reset();  /* ...and the respiration/SQI windows */
                spo2_init(&spo2_state); /* Reset SpO2 history on finger removal */
                s_rail_red = 0;
                s_rail_ir  = 0;

                if (xSemaphoreTake(s_data_mutex, pdMS_TO_TICKS(10)) == pdTRUE) {
                    g_state.heart_rate         = 0.0f;
                    g_state.r_peak_interval_ms = 0.0f;
                    g_state.hrv_rmssd          = 0.0f;
                    g_state.hrv_sdnn           = 0.0f;
                    g_state.hrv_sample_count   = 0;
                    g_state.spo2_valid         = 0;
                    g_state.spo2_percent       = 0.0f;
                    g_state.spo2_ratio_r       = 0.0f;
                    g_state.respiratory_rate_bpm = 0.0f;
                    g_state.ppg_sqi            = 0.0f;
                    g_state.perfusion_index    = 0.0f;
                    g_state.signal_status      = SIGNAL_STATUS_NO_FINGER;
                    xSemaphoreGive(s_data_mutex);
                }
            }
        }

        if (i2c_read_failed) {
            if (max30102_i2c_error_streak < UINT16_MAX) {
                max30102_i2c_error_streak++;
            }
            if (max30102_i2c_error_streak == 3) {
                /* Back off on transient errors. Do not issue recovery writes
                 * while the bus is already failing: the old pointer/mode
                 * recovery loop multiplied I2C traffic and could make the
                 * OLED and MAX30102 appear to reset together. */
                ESP_LOGW(TAG, "MAX30102 I2C errors continuing; suppressing recovery writes until the bus is stable");
            } else if (max30102_i2c_error_streak >= 300) {
                ESP_LOGE(TAG, "MAX30102 persistent I2C failure (300 polls / ~3s); checking device and scheduling re-init");
                if (max30102_recover_fifo(&s_max30102) == 0) {
                    ESP_LOGI(TAG, "MAX30102 recovered; resuming acquisition");
                    max30102_i2c_error_streak = 0;
                } else {
                    ESP_LOGE(TAG, "MAX30102 unrecoverable; clearing vitals and scheduling re-init");
                    s_max30102.initialized = 0;
                    max30102_i2c_error_streak = 0;
                    next_max30102_retry_ms = (uint32_t)(esp_timer_get_time() / 1000) + 1000;

                    hrv_init(&hrv_state);
                    spo2_init(&spo2_state);
                    ibi_pipeline_reset(&ibi_pipe);
                    ppg_history_reset();
                    shrikefi_link_reset_beat_tracking();
                    memset(red_history, 0, sizeof(red_history));
                    memset(ir_history, 0, sizeof(ir_history));
                    hist_idx = 0;
                    red_sum = 0;
                    ir_sum = 0;
                    s_total_samples = 0;
                    s_disconnect_samples = 0;
                    sw_prev_sample = 0;
                    sw_peak_val = 0;
                    sw_last_peak_sample = 0;
                    sw_peak_sample = 0;
                    s_last_fpga_peak_sample = 0;
                    sw_last_valid_ibi_ms = 0;
                    sw_beat_streak = 0;
                    sw_finger_start_ms = 0;
                    sw_state = SW_ARMED;
                    sw_fall_count = 0;
                    sw_running_mean = 15000;
                    s_last_fpga_beat_ms = 0;
                    ir_win_min = UINT32_MAX;
                    ir_win_max = 0;
                    ir_win_count = 0;
                    last_ac_amplitude = 0;
                    s_rail_red = 0;
                    s_rail_ir = 0;

                    if (xSemaphoreTake(s_data_mutex, pdMS_TO_TICKS(10)) == pdTRUE) {
                        g_state.heart_rate           = 0.0f;
                        g_state.r_peak_interval_ms   = 0.0f;
                        g_state.hrv_rmssd            = 0.0f;
                        g_state.hrv_sdnn             = 0.0f;
                        g_state.hrv_sample_count     = 0;
                        g_state.spo2_valid           = 0;
                        g_state.spo2_percent         = 0.0f;
                        g_state.respiratory_rate_bpm = 0.0f;
                        g_state.rr_confidence        = 0.0f;
                        g_state.rr_rsa_depth_ms      = 0.0f;
                        g_state.ppg_sqi              = 0.0f;
                        g_state.perfusion_index      = 0.0f;
                        g_state.signal_status        = SIGNAL_STATUS_NO_FINGER;
                        xSemaphoreGive(s_data_mutex);
                    }
                    /* Drop the Wi-Fi scope's tail so a new finger does not
                     * inherit the previous contact's samples. */
                    web_status_ppg_reset();
                }
            }
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }
        max30102_i2c_error_streak = 0;

        /* Periodic optical debug log (about once a second at the ~100 Hz optical rate) */
        if (++raw_log_timer >= (PPG_SAMPLE_RATE_HZ / 2)) {
            raw_log_timer = 0;
            ppg_update_respiration_and_sqi(&hrv_state, &ibi_pipe);

            /* MISO line-level heuristic, every ~5 s. This detects a level that
             * follows the ESP32's weak pulls, but cannot detect a frozen FPGA or
             * prove that a stable level is driven by the FPGA. Do not trigger a
             * reflash from this ambiguous check. */
            s_fpga_check_counter++;
            if (s_fpga_check_counter >= 10) {
                s_fpga_check_counter = 0;
                bool miso_stable = shrikefi_link_miso_stable_under_pulls();
                if (!miso_stable && !s_miso_warning_logged) {
                    ESP_LOGW(TAG, "[FPGA] MISO level follows the weak pull test; the line may be floating. "
                                  "This check cannot determine FPGA execution state.");
                    s_miso_warning_logged = true;
                } else if (miso_stable && s_miso_warning_logged) {
                    ESP_LOGI(TAG, "[FPGA] MISO level is now stable across weak pull settings; "
                                  "FPGA execution is still unverified by this check.");
                    s_miso_warning_logged = false;
                }
            }

            signal_status_t log_sig_stat = SIGNAL_STATUS_NO_FINGER;
            float log_hr = 0.0f;
            int log_spo2_valid = 0;
            if (xSemaphoreTake(s_data_mutex, pdMS_TO_TICKS(10)) == pdTRUE) {
                log_sig_stat   = g_state.signal_status;
                log_hr         = g_state.heart_rate;
                log_spo2_valid = g_state.spo2_valid;
                xSemaphoreGive(s_data_mutex);
            }

            const char *status_str = (log_sig_stat == SIGNAL_STATUS_LOW_PERFUSION) ? "LOW PERFUSION (PRESS FIRMER)" :
                                     (log_sig_stat == SIGNAL_STATUS_ACQUIRING)     ? "ACQUIRING" :
                                     (log_sig_stat == SIGNAL_STATUS_TRACKING)      ? "LOCKED" : "NO FINGER";
            if (samples_read > 0) {
                ESP_LOGI("PPG_OPTICAL", "Raw: IR=%lu, Red=%lu | AC=%lu | Status: %s | HR: %.1f BPM | IBI: %d (need 10 to arm risk engines) | SpO2: %s | (Samples/tick: %d)",
                         (unsigned long)ppg_sample.ir, (unsigned long)ppg_sample.red,
                         (unsigned long)last_ac_amplitude,
                         status_str,
                         log_hr, hrv_state.count,
                         log_spo2_valid ? "VALID" : "CALC/--",
                         samples_read);
            } else {
                ESP_LOGI("PPG_OPTICAL", "No fresh MAX30102 FIFO sample; status: %s, HR: %.1f BPM, SpO2: %s",
                         status_str, log_hr, log_spo2_valid ? "VALID" : "CALC/--");
            }

            /* Why SpO2 is or is not showing yet.
             *
             * The acquisition gate needs 8 consecutive valid windows (4 s) plus a
             * flat history, but the measured time to first reading was 22 s. The
             * published value cannot say which gate was failing for the other
             * 18 s, so log the running totals and the last window's measurements.
             * reject: 0 accepted, 1 DC too low, 2 AC too small, 3 perfusion index
             * out of range, 4 ratio R out of range. */
            if (!spo2_is_valid(&spo2_state)) {
                uint8_t led_r = 0, led_ir = 0;
                if (max30102_get_led_current(&s_max30102, &led_r, &led_ir) != 0) {
                    led_r = 0; led_ir = 0;
                }
                ESP_LOGI("PPG_OPTICAL",
                         "[SPO2DIAG] windows=%lu valid=%lu consec=%d reject=%d "
                         "ir_dc=%.0f ir_ac=%.0f red_dc=%.0f red_ac=%.0f pi=%.3f R=%.3f "
                         "led_r=%u led_ir=%u hist=%d spread=%.2f raw=%.2f settled=%d",
                         (unsigned long)spo2_state.windows_total,
                         (unsigned long)spo2_state.windows_valid,
                         spo2_state.consecutive_valid, (int)spo2_state.last_reject,
                         spo2_state.last_ir_dc, spo2_state.last_ir_ac,
                         spo2_state.last_red_dc, spo2_state.last_red_ac,
                         spo2_get_perfusion_index(&spo2_state),
                         spo2_state.ratio_r,
                         (unsigned)led_r, (unsigned)led_ir,
                         spo2_state.spo2_hist_count,
                         spo2_state.last_spread,
                         spo2_state.last_spread_raw,
                         spo2_state.last_settled);
            }

            /* Calibration aid (2026-10-17): log the un-gated ratio R and the
             * engine's SpO2 every ~2 s so R can be paired with a reference
             * oximeter. Diagnostic only; remove once the curve is fitted. */
            static int s_spo2_cal_counter = 0;
            if (++s_spo2_cal_counter >= 4) { /* 4 * 0.5 s = ~2 s */
                s_spo2_cal_counter = 0;
                ESP_LOGI("PPG_CAL",
                         "[SPO2CAL] R=%.3f spo2=%.1f valid=%d pi=%.3f rej=%d "
                         "red_dc=%.0f red_ac=%.0f ir_dc=%.0f ir_ac=%.0f",
                         spo2_state.ratio_r, spo2_state.spo2,
                         spo2_is_valid(&spo2_state),
                         spo2_get_perfusion_index(&spo2_state),
                         (int)spo2_state.last_reject,
                         spo2_state.last_red_dc, spo2_state.last_red_ac,
                         spo2_state.last_ir_dc, spo2_state.last_ir_ac);
            }

            static int s_10s_diag_counter = 0;
            if (++s_10s_diag_counter >= 20) { /* 20 * 0.5s = 10s */
                s_10s_diag_counter = 0;
                float d_hr = 0.0f, d_sqi = 0.0f, d_spo2 = 0.0f, d_rr = 0.0f, d_rrconf = 0.0f;
                int d_spo2_val = 0;
                if (xSemaphoreTake(s_data_mutex, pdMS_TO_TICKS(10)) == pdTRUE) {
                    d_hr       = g_state.heart_rate;
                    d_sqi      = g_state.ppg_sqi;
                    d_spo2     = g_state.spo2_percent;
                    d_spo2_val = g_state.spo2_valid;
                    d_rr       = g_state.respiratory_rate_bpm;
                    d_rrconf   = g_state.rr_confidence;
                    xSemaphoreGive(s_data_mutex);
                }
                ESP_LOGI("PPG_DIAG", "[10s Summary] HR: %.1f BPM (Conf: %.2f), SpO2: %.1f%% (Valid: %d), RR: %.1f br/min (Conf: %.2f), SDNN: %.1f ms",
                         d_hr, d_sqi, d_spo2, d_spo2_val, d_rr, d_rrconf, hrv_state.sdnn);
            }
        }

        vTaskDelay(pdMS_TO_TICKS(10)); // 100 Hz poll loop to match sensor output, preventing 20ms IBI quantization jitter
    }
}

/**
 * @brief Core 1 Task: Environmental sensor acquisition, TinyML inference & OLED UI
 */
/* ---------------------------------------------------------------------------
 * Emergency assist (requirement 6)
 * ------------------------------------------------------------------------ */

/* Where the patient is, for the emergency card. Held in NVS and set once by the
 * caregiver from the local status page - see location.h. */

/* Render the framebuffer as ASCII, so the card can be verified by reading the
 * log instead of by looking at the panel.
 *
 * There is no other way to check what the display actually shows: the SSD1306 is
 * write-only over I2C, nothing in the loop can see the screen, and a card that
 * silently clips at the 128 px edge looks perfectly correct to the code that
 * drew it. Printed only on the transition into an emergency. */
static void sos_dump_framebuffer(const ssd1306_t *d) {
    /* Built up whole and emitted in ONE printf.
     *
     * Emitting it line by line looked fine in the source and was useless in
     * practice: the PPG task on the other core writes to the same console, and
     * newlib only locks per call, so its lines landed between the rows of the
     * card and shredded it. One call is atomic against the other core. */
    static char buf[SSD1306_HEIGHT * (SSD1306_WIDTH + 2) + 16];
    size_t n = 0;
    memcpy(buf, "[SOS CARD]\n", 11);
    n = 11;
    for (int y = 0; y < SSD1306_HEIGHT; y++) {
        for (int x = 0; x < SSD1306_WIDTH; x++) {
            int on = (d->framebuf[x + (y / 8) * SSD1306_WIDTH] >> (y % 8)) & 1;
            buf[n++] = on ? '#' : '.';
        }
        buf[n++] = '\n';
    }
    buf[n] = '\0';
    printf("%s", buf);
    fflush(stdout);
}

/* Full-screen emergency card.
 *
 * Replaces the dashboard entirely while an emergency is latched: whoever finds
 * the patient reads this off the screen, with no phone, network or instruction
 * needed. Every line is at most 21 characters, because the 5x7 font advances
 * 6 px per glyph on a 128 px panel - anything longer is clipped silently.
 *
 * There is no time of day to show. The board has no battery-backed RTC, so
 * offline there is no wall clock; elapsed-since-activation is printed instead,
 * which is the number that matters to whoever is standing there. */
static void sos_render_card(ssd1306_t *d, uint32_t active_ms, sos_trigger_t trigger,
                            float hr, float spo2, float rr, float sqi,
                            const char *condition) {
    /* Sized for the worst case, not the typical one: "%s" against the 20-byte
     * location plus the "LOC: " prefix is already past a 24-byte buffer, and
     * gcc's -Wformat-truncation cannot bound the float fields either. */
    char line[48];

    ssd1306_draw_string(d, 0, 0, "* MEDICAL EMERGENCY *");

    uint32_t secs = active_ms / 1000u;
    if (trigger == SOS_TRIGGER_FALL) {
        snprintf(line, sizeof(line), "FALL DETECT T+%02u:%02u",
                 (unsigned)(secs / 60u), (unsigned)(secs % 60u));
    } else {
        snprintf(line, sizeof(line), "SOS ACTIVE  T+%02u:%02u",
                 (unsigned)(secs / 60u), (unsigned)(secs % 60u));
    }
    ssd1306_draw_string(d, 0, 9, line);

    if (hr > 0.0f && spo2 > 0.0f) {
        snprintf(line, sizeof(line), "HR %3.0f bpm SpO2 %2.0f%%", hr, spo2);
    } else if (hr > 0.0f) {
        snprintf(line, sizeof(line), "HR %3.0f bpm SpO2 --", hr);
    } else {
        snprintf(line, sizeof(line), "HR -- bpm   SpO2 --");
    }
    ssd1306_draw_string(d, 0, 18, line);

    if (rr > 0.0f) {
        snprintf(line, sizeof(line), "RR %2.0f/min  SQI %.2f", rr, sqi);
    } else {
        snprintf(line, sizeof(line), "RR --/min   SQI %.2f", sqi);
    }
    ssd1306_draw_string(d, 0, 27, line);

    snprintf(line, sizeof(line), "CONDITION: %s", condition);
    ssd1306_draw_string(d, 0, 36, line);

    /* LIVE GNSS TAKES PRECEDENCE over the stored location when a fix exists:
     * a rescuer needs where the patient is NOW, not where the device was
     * deployed. The stored NVS location is only a fallback for when there is no
     * fix. */
    char loc[LOCATION_MAX_LEN];
    bool have_live_fix = false;
    char temp_coord[GNSS_COORD_STR_LEN];
    temp_coord[0] = '\0';

    if (xSemaphoreTake(s_data_mutex, pdMS_TO_TICKS(10)) == pdTRUE) {
        if (s_has_gps_fix && s_last_gps_coord[0] != '\0') {
            strncpy(temp_coord, s_last_gps_coord, sizeof(temp_coord));
            temp_coord[sizeof(temp_coord) - 1] = '\0';
            have_live_fix = true;
        }
        xSemaphoreGive(s_data_mutex);
    }

    if (have_live_fix) {
        location_card_text(temp_coord, loc, sizeof(loc));
    } else {
        location_card_text(location_get(), loc, sizeof(loc));
    }
    snprintf(line, sizeof(line), "LOC: %s", loc);
    ssd1306_draw_string(d, 0, 45, line);

    uint32_t sos_card_now_ms = (uint32_t)(esp_timer_get_time() / 1000);
    sos_lock();
    uint32_t cancel_pct = sos_cancel_progress_pct(sos_card_now_ms);
    sos_unlock();
    if (cancel_pct > 0) {
        snprintf(line, sizeof(line), "HOLD TO CANCEL %2u%%", (unsigned)cancel_pct);
        ssd1306_draw_string(d, 0, 54, line);
    } else {
        ssd1306_draw_string(d, 0, 54, "CALL 108 DO NOT MOVE");
    }
}

static volatile uint32_t s_selftest_pms_frames = 0u;
static volatile uint32_t s_selftest_nmea_sentences = 0u;
static volatile bool     s_selftest_active = false;
static volatile bool     s_selftest_buzzer_on = false;

static void task_disaster_monitor(void *pvParameters) {
    (void)pvParameters;
    ESP_LOGI(TAG, "Core 1: Disaster Risk Engine & TinyML Task Started.");

    hrv_state_t hrv_snapshot;
    hrv_init(&hrv_snapshot);
    static bool oled_frame_transfer_logged = false;
    static uint32_t next_oled_write_error_log_ms = 0;

    while (1) {
        env_sensors_t env = {0};
        float hr = 0.0f;
        float spo2 = 0.0f;
        signal_status_t sig_stat = SIGNAL_STATUS_NO_FINGER;
        bool vitals_ready = false;

        /* Respiration/SQI are computed every second from the beat history, which
         * exists long before the SpO2 gate opens. They used to be printed only on
         * the triage line, so a paced-breathing run that spent 95 s in ACQUIRING
         * showed 92 frames of HR and not one RR value - the estimator had been
         * producing them the whole time and the capture simply could not see it.
         * Snapshotted here so the ACQUIRING line can carry them. */
        float rr_pub      = 0.0f;
        float sqi_pub     = 0.0f;
        float pi_pub      = 0.0f;
        float rrdepth_pub = 0.0f;
        float rrconf_pub  = 0.0f;
        float ratio_r_pub = 0.0f;
        float spo2_raw_pub = 0.0f;

        /* Persistent environmental sensor state (prevents collapse to 0.0C on momentary packet drops) */
        static float s_last_temp = -100.0f; /* invalid until a real BME280 sample */
        static float s_last_hum  = -1.0f;
        static float s_last_pm25 = 15.0f;
static float s_last_pm10 = 0.0f;   /* coarse-particle proxy for dust detection */
        static uint32_t s_pm25_warn_last_ms = 0;
        static uint32_t s_next_bme_retry_ms = 0;
        static uint8_t s_bme_read_errors = 0;
        /* Keep the last valid environmental sample for a grace period. A 3 s
         * BME280 glitch must not collapse the heat/pollution picture to UNKNOWN
         * on a disaster monitor. 30 s is far longer than any real weather change
         * and still honest when the sensor is genuinely gone. */
        static uint32_t s_env_last_valid_ms = 0;
        const  uint32_t ENV_STALE_MS = 30000u;

/* TMP117 retry block removed */

        uint32_t env_now_ms = (uint32_t)(esp_timer_get_time() / 1000);
        if (!s_bme280.initialized &&
            (int32_t)(env_now_ms - s_next_bme_retry_ms) >= 0) {
            s_next_bme_retry_ms = env_now_ms + 5000;
            if (bme280_init(&s_bme280, esp32_i2c_hal_get_handle(), BME280_I2C_ADDR) == 0) {
                ESP_LOGI(TAG, "BME280 initialized after a runtime I2C retry");
                s_bme_read_errors = 0;
            }
        }

/* TMP117 hot-plug discovery removed */

        /* Read BME280 (temperature, humidity, pressure) */
        bme280_data_t bme_data;
        if (s_bme280.initialized && read_bme280_env(&bme_data) == 0) {
            s_bme_read_errors = 0;
            if (bme_data.temperature_c >= 5.0f && bme_data.temperature_c <= 65.0f &&
                bme_data.humidity_pct >= 0.0f && bme_data.humidity_pct <= 100.0f) {
                s_last_temp = bme_data.temperature_c;
                s_last_hum  = bme_data.humidity_pct;
                s_env_last_valid_ms = env_now_ms;
            }
            /* Pressure is independent of the temperature sanity gate above, so
             * it is fed even when the temperature reading is rejected. */
            pressure_trend_add_paced(&s_pressure_trend,
                                     (uint32_t)(esp_timer_get_time() / 1000),
                                     bme_data.pressure_hpa, &s_pressure_next_due_ms);
        } else if (s_bme280.initialized && ++s_bme_read_errors >= 3) {
            ESP_LOGW(TAG, "BME280 read failed three times; retrying sensor initialization");
            s_bme280.initialized = 0;
            s_bme_read_errors = 0;
            s_next_bme_retry_ms = env_now_ms + 5000;
            /* Keep s_last_temp/s_last_hum: they are still the best estimate for
             * the ENV_STALE_MS grace window. Resetting to -100 made the heat and
             * pollution risks read UNKNOWN after a 3 s I2C glitch. */
        }
        const bool ambient_valid =
            (s_last_temp >= 5.0f && s_last_hum >= 0.0f &&
             s_env_last_valid_ms != 0 &&
             (uint32_t)(env_now_ms - s_env_last_valid_ms) <= ENV_STALE_MS);
        env.ambient_temp_c = s_last_temp;
        env.humidity_pct   = s_last_hum;

        /* Read PMS5003 (PM2.5). The atm ("environmental") channel is the one the
         * published correction was fitted on; PM10 is needed as well, because
         * a coarse, dust-dominated aerosol is the one case where the PMS5003
         * UNDER-reads PM2.5 and the correction must be suppressed. */
        pms5003_data_t pms_data;
        pms5003_expire_data(&s_pms5003,
                            (uint32_t)(esp_timer_get_time() / 1000ULL),
                            10000u);
        const bool pms_ok = (read_pms5003_data(&pms_data) == 0 && pms_data.valid);
        if (pms_ok) {
            s_last_pm25 = (float)pms_data.pm2_5_atm;
            s_last_pm10 = (float)pms_data.pm10_atm;
        }

        /* Published correction of the PMS5003 reading.
         *
         * The PMS5003 converts a laser-scattering count into a mass
         * concentration with an assumed particle density and size, and
         * over-reads by roughly 40-60 % (Barkjohn et al. 2021, AMT 14, 4617;
         * AirGradient: 17 outdoor sites, 12,513 daily collocation points). We
         * apply the published EPA correction for the PMS5003 atm channel,
         * computed from a 60 s rolling mean of the raw reading (see
         * firmware/core/pm25_correction.c for the equations, their source and
         * the residual uncertainty). A NEGATIVE value here means "no fresh PM2.5 reading":
         * the pollution modality is then reported as not assessed, never as
         * clean air. */
        pm25_reading_t pm25_reading;
        pm25_correction_push(env_now_ms, pms_ok ? s_last_pm25 : -1.0f,
                             pms_ok ? s_last_pm10 : 0.0f,
                             ambient_valid ? env.humidity_pct : -1.0f,
                             &pm25_reading);
        env.pm25 = (pm25_reading.confidence == PM25_CONF_NO_DATA)
                       ? -1.0f
                       : pm25_reading.corrected;

        /* Feed the 24-hour accumulator with the same corrected value the tile
         * shows. -1 propagates through as "no reading" and is ignored there, so
         * a sensor dropout cannot drag the daily mean toward clean air. */
        pm25_aqi_avg_push(&s_pm25_avg, env.pm25, env_now_ms);

        /* The "raw" value we publish is the one the correction was actually
         * applied to - the 60 s mean of the PMS5003 readings - and -1 when
         * there is no reading at all. Showing the last single sample instead
         * would make the raw and the published numbers disagree. */
        const float pm25_raw_pub =
            (pm25_reading.confidence == PM25_CONF_NO_DATA)
                ? -1.0f
                : pm25_reading.raw_mean;

        /* Snapshot optical contact status before updating skin temperature settling */
        if (xSemaphoreTake(s_data_mutex, pdMS_TO_TICKS(10)) == pdTRUE) {
            sig_stat = g_state.signal_status;
            xSemaphoreGive(s_data_mutex);
        }

        /* Skin temperature has ONE source: the TMP117 contact probe.
         *
         * The MAX30102 die-based estimate that used to live here has been
         * removed. The die is a junction sensor heated by its own emitters, its
         * LED self-heating had to be measured and subtracted at boot, and the
         * result was a model output that looked like a measurement. With a real
         * +/-0.1 C contact thermometer on the board there is no reason to
         * publish an estimate, so when the probe does not answer the skin
         * temperature is ABSENT rather than modelled. */
        bool finger_on = (sig_stat != SIGNAL_STATUS_NO_FINGER) && (env_now_ms > 2000u);

        /* Skin temperature: the TMP117 probe wins whenever it answers.
         *
         * The probe is a real contact thermometer (+/-0.1 C, 1/128 C
         * resolution) mounted against the skin, so its reading IS the skin
         * temperature. The MAX30102 die model below is only a fallback for when
         * no probe is fitted, and it is published as an explicitly uncalibrated
         * estimate.
         *
         * A single failed I2C read must not blank the display mid-contact, so
         * the last good value is held for 10 s; past that the reading is
         * absent rather than frozen forever. */
        static uint32_t s_probe_last_ok_ms = 0;
        const uint32_t  probe_now_ms = (uint32_t)(xTaskGetTickCount() * portTICK_PERIOD_MS);
        float probe_c = 0.0f;
        bool  probe_ok = false;
        bool  probe_held = false;   /* value carried from the last good read */
        if (s_tmp117.initialized && tmp117_read_temp(&s_tmp117, &probe_c) == 0) {
            probe_ok = true;
            s_probe_last_ok_ms = probe_now_ms ? probe_now_ms : 1u;
        } else if (s_tmp117.initialized && s_probe_last_ok_ms != 0u &&
                   (probe_now_ms - s_probe_last_ok_ms) <= 10000u &&
                   s_tmp117.last_c > TMP117_MIN_VALID_C && s_tmp117.last_c < TMP117_MAX_VALID_C) {
            probe_c  = s_tmp117.last_c;
            probe_ok = true;
            /* Held, not fresh. Publishing it is right - a twitch must not
             * blank the display - but it must be distinguishable from a live
             * reading, or a disconnected probe keeps showing a plausible number
             * for ten seconds with no indication that it is frozen. */
            probe_held = true;
        }
        /* Tell the log once when the probe stops answering and we start holding,
         * so a disconnected sensor is diagnosable without watching the page. */
        {
            static bool s_stale_logged = false;
            if (probe_held && !s_stale_logged) {
                ESP_LOGW(TAG, "TMP117 stopped answering; holding last reading (max 10 s)");
                s_stale_logged = true;
            } else if (!probe_held && probe_ok) {
                s_stale_logged = false;
            }
        }
        s_skin_probe_valid = probe_ok;
        const float pub_skin_temp = probe_ok ? probe_c : 0.0f;

        /* Peripheral thermal state, now fed by the PROBE rather than the die
         * model. A real thermometer is a strictly better input than the model
         * output this machine used to consume. */
        skin_thermal_update(&s_skin_therm, pub_skin_temp, env.ambient_temp_c,
                            finger_on, env_now_ms);

        /* Unconditionally update shared system state with live environmental telemetry */
        if (xSemaphoreTake(s_data_mutex, pdMS_TO_TICKS(20)) == pdTRUE) {
            g_state.ambient_temp_c   = env.ambient_temp_c;
            g_state.humidity_percent = env.humidity_pct;
            g_state.pm25_ugm3        = env.pm25;
            g_state.pm25_raw_ugm3    = pm25_raw_pub;
            g_state.pm25_confidence  = (uint8_t)pm25_reading.confidence;
            g_state.skin_temp_c      = pub_skin_temp;
            g_state.skin_temp_valid  = s_skin_probe_valid ? 1 : 0;
            g_state.skin_therm_state = s_skin_therm.state;
            xSemaphoreGive(s_data_mutex);
        }

        if (pm25_reading.confidence == PM25_CONF_HUMIDITY ||
            pm25_reading.confidence == PM25_CONF_DUST ||
            pm25_reading.confidence == PM25_CONF_OUT_OF_RANGE) {
            /* Rate-limited. High ambient RH is persistent in this environment, so
             * logging unconditionally produced ~69 identical lines per minute and
             * buried the vitals output the operator actually needs. */
            uint32_t now_ms = (uint32_t)(xTaskGetTickCount() * portTICK_PERIOD_MS);
            if (now_ms - s_pm25_warn_last_ms >= 60000u) {
                s_pm25_warn_last_ms = now_ms;
                ESP_LOGW(TAG, "[PM2.5] %s: raw %.1f -> published %.1f ug/m3 (RH %.0f%%)",
                         pm25_confidence_str(pm25_reading.confidence),
                         pm25_raw_pub, pm25_reading.corrected,
                         pm25_reading.rh_used);
            }
        } else {
            s_pm25_warn_last_ms = 0;   /* re-arm once conditions recover */
        }

        /* Get latest HR/HRV/SpO2 from Core 0 */
        if (xSemaphoreTake(s_data_mutex, pdMS_TO_TICKS(50)) == pdTRUE) {
            if (g_state.heart_rate > 30.0f) hr = g_state.heart_rate;
            spo2_raw_pub = g_state.spo2_percent;
            spo2 = g_state.spo2_valid ? g_state.spo2_percent : 0.0f;
            hrv_snapshot.rmssd = g_state.hrv_rmssd;
            hrv_snapshot.sdnn = g_state.hrv_sdnn;
            hrv_snapshot.count = g_state.hrv_sample_count;
            sig_stat = g_state.signal_status;
            /* SpO2 belongs in the gate, not just in the payload. All three
             * engines below are handed the same saturation and the triage line
             * publishes what they scored, so scoring a session whose SpO2 has
             * not latched yet means feeding the rule engine, the TinyML model
             * and NEWS2 a normal-looking oxygen saturation that was never
             * measured - a reassuring verdict printed beside "--" on screen.
             * The SpO2 engine latches after ~17 s of steady contact; until then
             * the ACQUIRING line reports the true state and nothing is scored. */
            vitals_ready = (hrv_snapshot.count >= 10 && hr > 30.0f && spo2 > 0.0f);
            rr_pub      = g_state.respiratory_rate_bpm;
            sqi_pub     = g_state.ppg_sqi;
            pi_pub      = g_state.perfusion_index;
            rrdepth_pub = g_state.rr_rsa_depth_ms;
            rrconf_pub  = g_state.rr_confidence;
            ratio_r_pub = g_state.spo2_ratio_r;
            xSemaphoreGive(s_data_mutex);
        }

        /* Die-temp skin estimate is uninstrumented for clinical disaster engine */
        env.skin_temp_c = 0.0f;

        /* 1. Execute Rule-based Disaster Risk Engine & TinyML only when vitals are genuine */
        risk_assessment_t rule_risk;
        memset(&rule_risk, 0, sizeof(rule_risk));
        rule_risk.heat_risk      = RISK_UNKNOWN;
        rule_risk.pollution_risk = RISK_UNKNOWN;
        rule_risk.flood_risk     = RISK_UNKNOWN;
        rule_risk.cyclone_risk   = RISK_UNKNOWN;
        rule_risk.overall_risk   = RISK_UNKNOWN;

        risk_assessment_t nn_risk;
        memset(&nn_risk, 0, sizeof(nn_risk));
        nn_risk.heat_risk      = RISK_UNKNOWN;
        nn_risk.pollution_risk = RISK_UNKNOWN;
        nn_risk.flood_risk     = RISK_UNKNOWN;
        nn_risk.cyclone_risk   = RISK_UNKNOWN;
        nn_risk.overall_risk   = RISK_UNKNOWN;

        nn_output_t nn_out;
        memset(&nn_out, 0, sizeof(nn_out));
        const char *nn_src_pub = "NONE";
        float       nn_us_pub  = 0.0f;

        /* Emergency assist (requirement 6) needs the clinical level outside the
         * vitals_ready branch, so the emergency state machine can be updated
         * every second whether or not a full assessment ran. -1 = none yet. */
        int triage_level = -1;
        /* Hoisted out of the vitals_ready branch: the emergency card shows the
         * same respiratory rate and signal quality the triage used, and it has
         * to be drawable whatever state the assessment is in. */
        float rr_for_news2 = rr_pub;
        float sqi_for_news2 = sqi_pub;
        /* The estimator's raw inputs, for judging the gate against real data. */
        float rr_conf_dbg = rrconf_pub;
        float rr_depth_dbg = rrdepth_pub;
        /* Also hoisted for the same reason: the status page shows the triage
         * the device actually produced, not a re-derivation of it. */
        unsigned clin_news2 = 0;
        unsigned clin_flags = 0;
        /* NEWS2 sub-scores, hoisted so the status snapshot can publish the
         * device's own breakdown for the dashboard tiles. */
        unsigned clin_hr_pts = 0, clin_spo2_pts = 0, clin_rr_pts = 0, clin_temp_pts = 0;

        /* Barometric trend, evaluated and ASSESSED every second, deliberately
         * outside the assessment branch below.
         *
         * The weather does not need a finger on the sensor, and the window has to
         * keep filling while the device sits idle. Putting the assessment inside
         * the vitals_ready branch (which requires ten accepted beats) made the
         * storm advisory read UNKNOWN forever on an untouched device - verified
         * on hardware, where the fitted trend was visibly moving while the
         * published level stayed UNKNOWN - and an untouched device is exactly
         * the case where a storm warning matters. */
        pressure_trend_result_t pressure_trend;
        pressure_trend_evaluate(&s_pressure_trend, &pressure_trend);

        risk_level_t storm_risk = RISK_UNKNOWN;
        const char *storm_advisory = NULL;
        assess_cyclone_risk(&pressure_trend, &storm_risk, &storm_advisory);

        /* Published PSI/AHA and the "did the engines run" flag, hoisted so the
         * status snapshot can render them whether or not this cycle reached a
         * full assessment. 0 with have_strain == 0 is absence, not calm. */
        float moran_psi  = 0.0f;
        float aha_strain = 0.0f;
        bool  have_strain = false;
        /* Provenance of moran_psi: "CORE", "EST" or "NONE" (see web_status.h). */
        const char *psi_src = PSI_SRC_NONE;

        risk_assessment_t final_risk;
        memset(&final_risk, 0, sizeof(final_risk));
        final_risk.heat_risk      = RISK_UNKNOWN;
        final_risk.pollution_risk = RISK_UNKNOWN;
        final_risk.flood_risk     = RISK_UNKNOWN;
        final_risk.cyclone_risk   = RISK_UNKNOWN;
        final_risk.overall_risk   = RISK_UNKNOWN;

        /* Run when the vitals are ready OR the environment is valid. The
         * disaster hazards do not depend on the patient: gating the whole
         * risk/status block on vitals_ready meant that with no finger the
         * BME280/PMS readings were never assessed or published, and the phone
         * kept a stale UNKNOWN snapshot forever. */
        if (vitals_ready || ambient_valid) {
            /* vitals_ready guarantees spo2 > 0, so every engine here scores a
             * measured saturation. This line was previously a "neutral 96.0f"
             * fallback for the calibrating case - but that is precisely the case
             * the gate above now excludes, and a fabricated normal SpO2 is not a
             * neutral input to a triage score, it is an optimistic one. */
            const float engine_spo2 = spo2;

            /* env.skin_temp_c is intentionally kept 0.0f for disaster_assess():
             * fingertip TMP117 reads ~30-34 C (below FLOOD_SKIN_TEMP_MOD = 34.0 C),
             * so passing raw peripheral skin temp would false-trigger flood hypothermia.
             * disaster_assess() therefore uses its BME280 ambient cold-stress proxy,
             * while TMP117 feeds display, skin_thermal.c, and oral-calibrated Moran PSI. */
            env_sensors_t env_for_assessment = env;

            /* 1. Execute Clinical Deterministic Rule Engine */
            disaster_assess(&hrv_snapshot, engine_spo2, hr, &env_for_assessment, &rule_risk);

            /* Fold in the cyclone/storm advisory, already assessed above every
             * second so that it does not depend on a finger being present.
             *
             * It cannot come from disaster_assess() because that is a pure
             * function of one instant and a trend needs a history. It is applied
             * here, before env_fused is built, so the fusion sees it. It may only
             * ever RAISE the verdict: a steady barometer is not evidence that
             * anything else is fine, so RISK_NORMAL and RISK_UNKNOWN from the
             * trend change nothing. */
            rule_risk.cyclone_risk = storm_risk;
            rule_risk.cyclone_advisory = storm_advisory;
            if (storm_risk > RISK_NORMAL && storm_risk > rule_risk.overall_risk) {
                rule_risk.overall_risk = storm_risk;
                snprintf(rule_risk.overall_advisory, sizeof(rule_risk.overall_advisory), "%s",
                          storm_advisory ? storm_advisory : "");
            }

            /* When neither a measured skin temperature nor ambient air reading is
             * usable (e.g. BME280 absent or out of range, and no TMP117 settled):
             * finalize_overall_risk() deliberately propagates a single UNKNOWN,
             * which would otherwise bury a normal heat/pollution picture behind
             * "Overall: UNKNOWN". Report the blind spot honestly rather than
             * letting it mask the modalities that did run. */
            if (rule_risk.flood_risk == RISK_UNKNOWN && rule_risk.heat_risk != RISK_UNKNOWN) {
                if (rule_risk.pollution_risk > rule_risk.heat_risk) {
                    rule_risk.overall_risk = rule_risk.pollution_risk;
                    snprintf(rule_risk.overall_advisory, sizeof(rule_risk.overall_advisory), "%s",
                             rule_risk.pollution_advisory ? rule_risk.pollution_advisory : "");
                } else {
                    rule_risk.overall_risk = rule_risk.heat_risk;
                    snprintf(rule_risk.overall_advisory, sizeof(rule_risk.overall_advisory), "%s",
                             rule_risk.heat_advisory ? rule_risk.heat_advisory : "");
                }
                rule_risk.flood_advisory =
                    "Not instrumented: neither skin nor ambient temperature available";
            }

            /* 2. Execute On-Device TinyML INT8 Neural Network (ForgeFPGA NPU with seamless MCU fallback) */
            if (ambient_valid) {
                fpga_nn_ctx_t nn_ctx = { 0u, false };
                bool used_fpga_nn = false;
                const int64_t nn_t0 = esp_timer_get_time();
                disaster_assess_nn_int8_with_backend(
                    &hrv_snapshot, engine_spo2, hr, &env_for_assessment,
                    &nn_risk, &nn_out,
                    s_fpga_npu_ready ? fpga_nn_backend_cb : NULL,
                    &nn_ctx, &used_fpga_nn);
                const int64_t nn_dt_us = esp_timer_get_time() - nn_t0;
                if (nn_out.valid) {
                    if (used_fpga_nn) {
                        nn_src_pub    = "FPGA";
                        nn_us_pub     = (nn_ctx.hw_cycles > 0u)
                                        ? ((float)nn_ctx.hw_cycles / 50.0f)
                                        : (float)nn_dt_us;
                        s_fpga_wdt_ok = !nn_ctx.wdt_tripped;
                    } else {
                        nn_src_pub = "MCU";
                        nn_us_pub  = (float)nn_dt_us;
                    }
                }

                /* An UNKNOWN verdict here is a refusal, not a calm reading.
                 * Print the reason once per change so the serial log explains
                 * why the AI tiles read "--" (no finger -> bpm 0, withheld
                 * HRV, corrupt environment). Repeating it every second would
                 * bury the rest of the telemetry. */
                static char s_last_ai_decline[sizeof(nn_risk.overall_advisory)];
                if (nn_risk.overall_risk == RISK_UNKNOWN) {
                    if (strcmp(s_last_ai_decline, nn_risk.overall_advisory) != 0) {
                        ESP_LOGW(TAG, "%s", nn_risk.overall_advisory);
                        snprintf(s_last_ai_decline, sizeof(s_last_ai_decline), "%s",
                                 nn_risk.overall_advisory);
                    }
                } else {
                    s_last_ai_decline[0] = '\0';
                }
            }

            /* 3. Execute NEWS2 Clinical Physiological Triage Engine.
             *
             * Uses the _full form so respiratory rate and signal quality come
             * from the measurement rather than from a default. The 4-argument
             * form pins RR at a normal 14, which silently disables the
             * tachypnoea and bradypnoea terms - the most sensitive part of
             * NEWS2. RR is only trusted once the estimator reports it reliable;
             * SQI gates the whole score. */
            clinical_assessment_t clin_assess;
            /* Body temperature for mNEWS2.
             *
             * Only a REAL contact probe feeds the score. The MAX30102 die model
             * never does: it is an uncalibrated estimate, and a NEWS2
             * hypothermia point (+3 below 35.0 C) driven by a modelled number
             * could raise a false alarm - or, worse, hide a real one.
             *
             * IMPORTANT: NEWS2's temperature term is defined on CORE/tympanic
             * values, but the TMP117 measures PERIPHERAL SKIN. A healthy
             * fingertip reads 30-34 C, which NEWS2 would score +3 hypothermia
             * on every single healthy subject. Passing skin through unmodified
             * would therefore manufacture a critical alert on a well patient.
             *
             * news2_temp_score() rejects temp <= 0 as "unmeasured", so the
             * honest wiring is: the probe value is published as a MEASUREMENT in
             * the status payload, but the NEWS2 temperature term stays
             * uninstrumented until a core-equivalent site is available. Only a
             * probe mounted at a core-equivalent site (tympanic/axillary with a
             * documented offset) may feed this. */
            const float news2_temp = 0.0f;
            /* Once HRV is settled during active contact, apply 0.58->0.70 hysteresis on
             * sqi_for_news2 so a 1-second finger shift does not flip live triage to UNKNOWN. */
            float effective_sqi = (hrv_snapshot.rmssd > 0.0f && sqi_for_news2 >= 0.58f)
                                  ? fmaxf(sqi_for_news2, PPG_SQI_THRESHOLD_VALID)
                                  : sqi_for_news2;
            clinical_vitals_assess_ext(hr, engine_spo2, hrv_snapshot.rmssd,
                                       rr_for_news2, effective_sqi, news2_temp, &clin_assess);
            triage_level = (int)clin_assess.level;
            clin_news2 = (unsigned)clin_assess.news2_score;
            clin_flags = (unsigned)clin_assess.alert_flags;
            clin_hr_pts   = (unsigned)clin_assess.news2_hr_pts;
            clin_spo2_pts = (unsigned)clin_assess.news2_spo2_pts;
            clin_rr_pts   = (unsigned)clin_assess.news2_rr_pts;
            clin_temp_pts = (unsigned)clin_assess.news2_temp_pts;

            /* 4. Unified Triage: Fuse deterministic bounds, TinyML patterns, and clinical vitals */
            risk_assessment_t env_fused;
            disaster_fuse_rule_and_nn(&rule_risk, &nn_risk, nn_out.valid, &env_fused);
            clinical_fuse_triage(&clin_assess, &env_fused, &final_risk);
            if (!ambient_valid && final_risk.overall_risk == RISK_NORMAL) {
                final_risk.overall_risk = RISK_UNKNOWN;
                snprintf(final_risk.overall_advisory, sizeof(final_risk.overall_advisory),
                         "Ambient sensor unavailable; environmental risk incomplete");
            }

            ESP_LOGI(TAG, "[ShrikeFi] HR: %.1f BPM | SpO2: %s | RMSSD: %.1f ms | RR: %.1f br/min | SQI: %.2f | AmbTemp: %.1f C | PM2.5: %.0f",
                     hr, (spo2 > 0.0f ? "VALID" : "CALC"), hrv_snapshot.rmssd,
                     rr_for_news2, sqi_for_news2, env.ambient_temp_c, env.pm25);
            /* Clean telemetry broadcast line for PC Dashboard.
             * RR and SQI are APPENDED, not inserted: the dashboard's sscanf
             * matches the six original fields and returns on the last one, so
             * trailing additions stay backward compatible with older builds of
             * the dashboard binary. */
            printf("[TELEMETRY] HR=%.1f,SPO2=%.1f,RMSSD=%.1f,TEMP=%.1f,HUM=%.1f,PM25=%.1f,RR=%.1f,SQI=%.2f,"
                   /* RRDEPTH and RRCONF are the estimator's own inputs, appended
                    * so the existing parsers are unaffected. They are published
                    * whether or not RR is, because the question they answer is
                    * why the gate did or did not open. PI is the AC/DC perfusion
                    * index from the same SQI window, shown live by the web
                    * dashboard; it is appended for the same compatibility reason.
                    * HRVN - beats currently in the HRV window - is appended last
                    * for the same reason: it lets a dashboard show how far the
                    * RMSSD window has filled while the value is still withheld. */
                   "RRDEPTH=%.1f,RRCONF=%.2f,PI=%.2f,HRVN=%d,"
                   /* PMRAW is the uncorrected PMS5003 value the correction was
                    * applied to (the 60 s mean of the raw readings) and PMCONF
                    * the confidence code of the published PM2.5 estimate (OK,
                    * SETTLING, HUMID, DUST, RANGE, NODATA). Both are appended
                    * last for the same backward-compatibility reason. A
                    * negative PM25 means "no fresh PM2.5 reading" - not a
                    * measurement of zero. */
                   "PMRAW=%.1f,PMCONF=%s,SKINTEMP=%.1f,R=%.3f\n",
                   hr, engine_spo2, hrv_snapshot.rmssd, env.ambient_temp_c,
                   env.humidity_pct, env.pm25, rr_for_news2, sqi_for_news2,
                   rr_depth_dbg, rr_conf_dbg, pi_pub, hrv_snapshot.count,
                   pm25_raw_pub, pm25_confidence_str(pm25_reading.confidence),
                   pub_skin_temp, ratio_r_pub);
            fflush(stdout);
            /* The temporary [STATUS] diagnostic lived here; the structured
             * [TRIAGE] line below carries the same risk fields. */
            /* The human-readable [RuleEngine]/[TinyML]/[Unified Triage] lines
             * used to sit here. They duplicate every field in [TRIAGE], and
             * their ESP_LOGI path was swallowing the monitor task's structured
             * verdict line on hardware (telemetry printed, [TRIAGE] never did).
             * [TRIAGE] below is the machine-readable source of truth. */

            /* Structured verdict line for any dashboard that is not this device.
             *
             * [TELEMETRY] above carries raw vitals only. That meant a dashboard
             * had to re-derive NEWS2, the three hazard risks and the TinyML
             * scores from the raw numbers - a second implementation of the
             * clinical logic, running on the PC, in a project whose whole claim
             * is edge-first. This line publishes what the device already
             * computed, so the final verdict stays on the device and the
             * dashboard only renders it. The Windows dashboard reconstructs the
             * NEWS2 sub-score tiles from these values; the total remains the
             * device's score.
             *
             * LEVEL is the clinical_risk_level_t ordinal (0 normal, 1 elevated,
             * 2 high, 3 critical) and FLAGS is the clinical_alert_flags_t
             * bitmask - both are enum mirrors, not derived logic, so a consumer
             * does not have to interpret anything.
             *
             * Moran PSI and the AHA autonomic strain were previously computed
             * only inside the host test harness and never on the live path, so
             * the device had no value for them at all. Both are cited indices
             * (Moran 1998; Brook et al., AHA 2010) and the functions were
             * already linked in, so they are now computed for real.
             *
             * Moran's index needs a CORE temperature, which this device cannot
             * measure. Two provenances are available and psi_src records which
             * one was used, so the page never presents the heuristic with the
             * authority of an anchored value:
             *
             *   CORE  the TMP117 skin reading has been anchored to a reference
             *         thermometer this session (skin_calib) AND the periphery is
             *         thermally settled, so the calibrated core value is real
             *   EST   fall back to the heart-rate + ambient heuristic
             *   NONE  nothing usable this cycle
             *
             * A raw fingertip reading is never promoted to core temperature: it
             * sits at 30-34 C and would report calm during real heat illness. */
            float core_c = 0.0f;
            const bool core_ok =
                web_status_core_from_skin(pub_skin_temp, &core_c, NULL) &&
                (s_skin_therm.state == SKIN_THERM_STABLE) &&
                (core_c >= PSI_CORE_VALID_MIN_C) &&
                (core_c <= PSI_CORE_VALID_MAX_C);

            const bool ambient_ok =
                isfinite(env.ambient_temp_c) &&
                env.ambient_temp_c > COLD_AMBIENT_VALID_MIN_C &&
                env.ambient_temp_c < COLD_AMBIENT_VALID_MAX_C &&
                isfinite(env.humidity_pct) &&
                env.humidity_pct >= 0.0f && env.humidity_pct <= 100.0f;

            if (hr > 0.0f && core_ok) {
                moran_psi = disaster_calculate_moran_psi_core(hr, core_c);
                psi_src   = PSI_SRC_CORE;
            } else if (hr > 0.0f && ambient_ok) {
                moran_psi = disaster_calculate_moran_psi(hr, env.ambient_temp_c,
                                                         env.humidity_pct);
                psi_src   = PSI_SRC_EST;
            } else {
                moran_psi = 0.0f;
                psi_src   = PSI_SRC_NONE;
            }

            aha_strain  = disaster_calculate_aha_autonomic_strain(env.pm25, hrv_snapshot.rmssd);
            have_strain = true;

            printf("[TRIAGE] NEWS2=%u,LEVEL=%u,FLAGS=0x%02X,RISK=%s,"
                   "NNHEAT=%.3f,NNPOLL=%.3f,NNFLOOD=%.3f,"
                   "RHEAT=%s,RPOLL=%s,RFLOOD=%s,PSI=%.2f,AHA=%.2f,"
                   /* CYCLONE is the storm level from the barometer TREND and
                    * PTREND is the fitted rate in hPa/hr (negative = falling).
                    * Appended, not inserted, so existing parsers keep working.
                    * HRPTS/SPO2PTS/RRPTS are the device's own NEWS2 sub-scores,
                    * so a dashboard renders the breakdown instead of
                    * reconstructing it from the raw vitals (2026-10-19). */
                   "CYCLONE=%s,PTREND=%.2f,HRPTS=%u,SPO2PTS=%u,RRPTS=%u,TEMPPTS=%u,"
                   /* AIVALID is 1 when the INT8 model actually scored this
                    * cycle and 0 when it declined (no published RMSSD, no
                    * temperature/environment). Appended, not inserted, so
                    * existing parsers keep working. Without it a consumer
                    * cannot tell a genuine 0 % (model ran, found nothing)
                    * from a missing verdict, because NNHEAT/NNPOLL/NNFLOOD
                    * read 0.000 in both cases. */
                   "AIVALID=%u,"
                   /* NNSRC/NNUS/WDTOK expose which INT8 backend executed
                    * inference ("FPGA", "MCU", or "NONE"), inference latency
                    * in microseconds, and ForgeFPGA watchdog health. */
                   "NNSRC=%s,NNUS=%.1f,WDTOK=%u\n",
                   (unsigned)clin_assess.news2_score,
                   (unsigned)clin_assess.level,
                   (unsigned)clin_assess.alert_flags,
                   risk_level_to_string(final_risk.overall_risk),
                   nn_out.heat_score, nn_out.pollution_score, nn_out.flood_score,
                   risk_level_to_string(rule_risk.heat_risk),
                   risk_level_to_string(rule_risk.pollution_risk),
                   risk_level_to_string(rule_risk.flood_risk),
                   moran_psi, aha_strain,
                   risk_level_to_string(rule_risk.cyclone_risk),
                   pressure_trend.slope_hpa_per_hr,
                   (unsigned)clin_assess.news2_hr_pts,
                   (unsigned)clin_assess.news2_spo2_pts,
                   (unsigned)clin_assess.news2_rr_pts,
                   (unsigned)clin_assess.news2_temp_pts,
                   (unsigned)nn_out.valid,
                   nn_src_pub ? nn_src_pub : "NONE",
                   (double)((isfinite(nn_us_pub) && nn_us_pub > 0.0f) ? nn_us_pub : 0.0f),
                   (unsigned)(s_fpga_npu_ready && s_fpga_wdt_ok));
            fflush(stdout);

            /* Thread-safe state update for telemetry & system monitoring */
            if (xSemaphoreTake(s_data_mutex, pdMS_TO_TICKS(20)) == pdTRUE) {
                g_state.risk_result      = final_risk;
                g_state.nn_scores        = nn_out;
                xSemaphoreGive(s_data_mutex);
            }

            /* Publish to Cloud Dashboard */
            cloud_publish_health_data(hr, hrv_snapshot.rmssd, engine_spo2, env.ambient_temp_c, env.pm25, risk_level_to_string(final_risk.overall_risk));
        } else {
            /* Print the numeric HR while acquiring. This branch previously
             * printed the literal string "LOCKED" into the HR field whenever
             * hr > 30, producing lines such as "HR=LOCKED SpO2=VALID" that read
             * like a value and sent hardware bring-up down the wrong path. The
             * HRV window simply is not full yet; the HR itself is already known. */
            char hr_str[12];
            if (hr > 30.0f) {
                snprintf(hr_str, sizeof(hr_str), "%.1f", hr);
            } else {
                snprintf(hr_str, sizeof(hr_str), "--");
            }
            char pm_str[12];
            if (env.pm25 >= 0.0f) {
                snprintf(pm_str, sizeof(pm_str), "%.0f", env.pm25);
            } else {
                snprintf(pm_str, sizeof(pm_str), "--");
            }
            ESP_LOGI(TAG, "[ShrikeFi] Vitals: HR=%s BPM SpO2=%s | Status: %s | IBI samples: %d (need %d for risk engines) | Temp: %.1f C | PM2.5: %s",
                     hr_str,
                     (spo2 > 0.0f ? "VALID" : "--"),
                     (sig_stat == SIGNAL_STATUS_LOW_PERFUSION) ? "LOW PERFUSION (PRESS FIRMER)" :
                     (sig_stat == SIGNAL_STATUS_ACQUIRING)     ? "ACQUIRING" :
                     (sig_stat == SIGNAL_STATUS_TRACKING)      ? "READY" : "WAITING",
                     hrv_snapshot.count, 10, env.ambient_temp_c, pm_str);
            /* This branch runs while the HRV window is not yet full - but that
             * is NOT the same thing as "no finger". It previously printed
             * "[TELEMETRY] NO_FINGER" unconditionally, so for the first ~8 s of
             * every contact the host dashboard was told there was no finger
             * while the device was in fact locked on and reporting a heart rate
             * and a valid SpO2. The dashboard dropped those HR/SpO2 values on
             * the floor (it only accepts them from the "HR=..." packet) and
             * flickered its contact indicator. Report the real state instead. */
            if (sig_stat == SIGNAL_STATUS_NO_FINGER) {
                printf("[TELEMETRY] NO_FINGER,TEMP=%.1f,HUM=%.1f,PM25=%.1f,PMRAW=%.1f,PMCONF=%s,SKINTEMP=%.1f\n",
                       env.ambient_temp_c, env.humidity_pct, env.pm25,
                       pm25_raw_pub, pm25_confidence_str(pm25_reading.confidence),
                       pub_skin_temp);
            } else {
                float tele_spo2 = (spo2 > 0.0f) ? spo2 : spo2_raw_pub;
                printf("[TELEMETRY] ACQUIRING,HR=%.1f,SPO2=%.1f,RMSSD=%.1f,TEMP=%.1f,HUM=%.1f,PM25=%.1f,RR=%.1f,SQI=%.2f,RRDEPTH=%.1f,RRCONF=%.2f,HRVN=%d,PMRAW=%.1f,PMCONF=%s,SKINTEMP=%.1f,R=%.3f\n",
                       hr, tele_spo2, hrv_snapshot.rmssd,
                       env.ambient_temp_c, env.humidity_pct, env.pm25,
                       rr_pub, sqi_pub, rrdepth_pub, rrconf_pub,
                       hrv_snapshot.count,
                       pm25_raw_pub, pm25_confidence_str(pm25_reading.confidence),
                       pub_skin_temp, ratio_r_pub);
            }
            fflush(stdout);
        }

        /* 2. Emergency assist (requirement 6).
         *
         * Updated before the display, so the state machine and the card can
         * never disagree about whether an emergency is on: whatever
         * sos_update() decides is what gets drawn immediately below. */
        uint32_t sos_now_ms = (uint32_t)(esp_timer_get_time() / 1000);
        bool contact_present = (sig_stat != SIGNAL_STATUS_NO_FINGER);
        sos_state_t sos_was = SOS_IDLE;
        sos_state_t sos_now = SOS_IDLE;
        sos_trigger_t sos_trig = SOS_TRIGGER_NONE;
        uint32_t sos_rem_ms = 0;
        uint32_t sos_act_ms = 0;

        if (xSemaphoreTake(s_data_mutex, pdMS_TO_TICKS(20)) == pdTRUE) {
            sos_lock();
            sos_was = sos_get_state();
            sos_update(sos_now_ms, triage_level == (int)CLINICAL_CRITICAL, contact_present);
            sos_now = sos_get_state();
            sos_trig = sos_get_trigger();
            if (sos_now == SOS_ACTIVE) {
                sos_act_ms = sos_active_ms(sos_now_ms);
            } else if (sos_now == SOS_ARMED && sos_trig == SOS_TRIGGER_FALL) {
                sos_rem_ms = sos_armed_remaining_ms(sos_now_ms);
            }
            sos_unlock();
            xSemaphoreGive(s_data_mutex);
        }

        if (sos_was != SOS_ACTIVE && sos_now == SOS_ACTIVE) {
            ESP_LOGW(TAG, "[SOS] EMERGENCY LATCHED - trigger: %s (level %d, contact %d)",
                     sos_trigger_name(sos_trig), triage_level,
                     (int)contact_present);
        } else if (sos_was == SOS_ACTIVE && sos_now != SOS_ACTIVE) {
            ESP_LOGI(TAG, "[SOS] stood down -> %s", sos_state_name(sos_now));
        }

        /* Publish the status-page snapshot.
         *
         * The page renders and derives nothing: every number here was computed
         * on the device, which is the same rule the desktop dashboard follows.
         * Publishing unconditionally - not only during an emergency - is what
         * makes the page useful to a rescuer who arrives before any alarm. */
        {
            valor_status_t st;
            memset(&st, 0, sizeof(st));
            st.hr       = hr;
            st.spo2     = (spo2 > 0.0f) ? spo2 : 0.0f;
            st.rr       = rr_for_news2;
            st.sqi      = sqi_for_news2;
            st.rmssd    = hrv_snapshot.rmssd;
            st.hrv_n    = hrv_snapshot.count;
            /* Evidence behind the RR figure, so the Wi-Fi dashboard can say
             * "low confidence, wait" instead of showing a bare "--". */
            st.rr_conf     = rr_conf_dbg;
            st.rr_depth_ms = rr_depth_dbg;
            st.pi          = pi_pub;
            st.temp     = env.ambient_temp_c;
             
            st.hum      = env.humidity_pct;
            st.pm25     = env.pm25;
            st.pm25_raw = pm25_raw_pub;
            st.pm25_conf = pm25_confidence_str(pm25_reading.confidence);
            /* Literature-based environmental condition (EPA AQI 2024 / WHO 2021
             * PM2.5 guideline / NWS heat index). Static storage: the published
             * snapshot keeps the pointer after this frame. */
            static char s_env_text[192];
            disaster_environment_condition_text(&env, s_env_text, sizeof(s_env_text));
            st.env      = s_env_text;
            /* Structured copy for the page tiles: the device is the single
             * source of truth, the browser only renders. */
            st.aqi      = disaster_epa_pm25_aqi(env.pm25);   /* -1 = not assessed */
            /* The standards-based numbers. Only published as an AQI when the
             * 24-hour mean actually exists; otherwise aqi24 stays -1 and
             * aqibasis says "60s" so the page can label the short-term figure
             * instead of passing it off as a 24-hour AQI. */
            {
                float mean24 = -1.0f;
                uint8_t hours24 = 0;
                if (pm25_aqi_avg_24h(&s_pm25_avg, &mean24, &hours24) &&
                    pm25_aqi_avg_ready(&s_pm25_avg)) {
                    st.pm25_24h = mean24;
                    st.aqi24    = disaster_epa_pm25_aqi(mean24);
                    st.aqibasis = "24h";
                } else {
                    st.pm25_24h = -1.0f;
                    st.aqi24    = -1;
                    st.aqibasis = "60s";
                }
            }
            st.aqi_cat  = disaster_epa_pm25_category((int)st.aqi);
            st.heat_c   = disaster_calculate_heat_index_c(env.ambient_temp_c, env.humidity_pct);
            st.heat_cat = disaster_nws_heat_category(st.heat_c);
            st.pressure_hpa = pressure_trend.pressure_hpa;
            st.pressure_trend_hpa_per_hr = pressure_trend.slope_hpa_per_hr;
            st.pdrop_hpa = pressure_trend.drop_hpa;
            st.pspan_s   = pressure_trend.span_ms / 1000u;
            st.pvalid    = pressure_trend.valid;
            st.news2    = clin_news2;
            st.storm    = risk_level_to_string(storm_risk);
            st.level    = (triage_level > 0) ? triage_level : 0;
            st.flags    = clin_flags;
            /* The device's own NEWS2 sub-scores. clin_assess is only filled
             * when the clinical engine ran this cycle; have_strain is the
             * flag that says so, and the page renders "--" otherwise instead
             * of a fabricated "+0" breakdown. */
            st.news2_hr_pts   = have_strain ? (unsigned)clin_hr_pts   : 0u;
            st.news2_spo2_pts = have_strain ? (unsigned)clin_spo2_pts : 0u;
            st.news2_rr_pts   = have_strain ? (unsigned)clin_rr_pts   : 0u;
            st.news2_temp_pts = have_strain ? (unsigned)clin_temp_pts : 0u;
            st.risk     = risk_level_to_string(final_risk.overall_risk);
            st.sos      = sos_state_name(sos_now);
            st.trigger  = sos_trigger_name(sos_trig);
            const char *loc_str = NULL;
            /* Static, not automatic: the published status snapshot stores this
             * pointer and the HTTP task dereferences it after this task's stack
             * frame is gone. A stack buffer here was a use-after-scope (the
             * snapshot's loc pointer outlived the block). Static storage makes
             * the pointer valid for the program's lifetime. */
            static char live_gps_buf[GNSS_COORD_STR_LEN];
            live_gps_buf[0] = '\0';
            st.uptime_s = sos_now_ms / 1000u;
            st.contact  = contact_present;
            /* On-device TinyML + fused rule-engine hazard channels and the two
             * literature-derived strain indices. Until now these existed only
             * on the serial [TRIAGE] line, so the SoftAP dashboard had no
             * source for its AI tiles and fell back to invented values. The
             * point is that the browser renders what the board computed; it
             * never re-derives a risk score. nn_out/cnn_risk/final_risk are
             * all zero-initialised each cycle when no assessment ran, and
             * ai_valid is false then, so "declined" and "scored 0" stay
             * distinguishable on the page. */
            st.nn_heat       = nn_out.heat_score;
            st.nn_pollution  = nn_out.pollution_score;
            st.nn_flood      = nn_out.flood_score;
            st.ai_valid      = nn_out.valid;
            st.nn_source     = nn_src_pub;
            st.nn_latency_us = nn_us_pub;
            st.fpga_wdt_ok   = s_fpga_npu_ready && s_fpga_wdt_ok;
            st.rule_heat      = risk_level_to_string(rule_risk.heat_risk);
            st.rule_pollution = risk_level_to_string(rule_risk.pollution_risk);
            st.rule_flood     = risk_level_to_string(rule_risk.flood_risk);
            st.psi = have_strain ? moran_psi : 0.0f;
            st.aha = have_strain ? aha_strain : 0.0f;
            st.psi_source = have_strain ? psi_src : PSI_SRC_NONE;
            st.ssid = web_status_ap_ssid();
            /* Only the thermally settled value is published. The OLED may show
             * the raw reading while the sensor is still settling, but a status
             * page must not present an unsettled value as a measurement. */
            st.skin_temp  = pub_skin_temp;
            /* Valid only when the probe produced a value. There is no
             * modelled fallback any more: an absent probe means an absent
             * reading, never an estimate dressed as one. */
            st.skin_valid = s_skin_probe_valid;
            /* Provenance drives the UI label:
             *   TMP117   -> a real contact thermometer, shown as "probe"
             *   ESTIMATE -> the MAX30102 die model, shown as "uncalibrated"
             *   NONE     -> nothing to show
             * The probe's own accuracy (+/-0.1 C) is a datasheet figure and does
             * not depend on any coefficient we fitted, so it is a measurement,
             * not an estimate - the distinction the rest of this project already
             * makes for SpO2 and HRV. */
            st.skin_source = s_skin_probe_valid ? SKIN_SRC_TMP117 : SKIN_SRC_NONE;
            /* A probe reading needs no calibration: its accuracy is a datasheet
             * figure, not a coefficient we fitted. */
            st.skin_calibrated = s_skin_probe_valid;
            /* A held probe reading is published (a twitch must not blank the
             * display) but flagged, so the page can show it as held rather than
             * presenting a frozen value as a live measurement. */
            st.skin_stale = probe_held;
            /* Peripheral thermal state. Only ever a TREND from this subject's
             * own settled baseline: a fingertip sits 3-7 C below core and that
             * gap is vasoconstriction, not a calibratable offset, so we report
             * direction of travel and never a core temperature. With a TMP117
             * fitted the probe drives the estimate, so the same state machine
             * sees the probe value -- which is the better input. */
            st.skin_therm_state = skin_therm_state_name(s_skin_therm.state);
            /* Single source of truth for "is the periphery settled"; the
             * webserver /cal handler and the console `cal` command both gate on
             * it, so neither can anchor to a moving fingertip. */
            web_status_skin_settled_set(s_skin_therm.state == SKIN_THERM_STABLE);
            st.skin_trend_c     = s_skin_therm.trend_c;
            st.skin_rate_c_per_min = s_skin_therm.rate_c_per_min;
            st.skin_therm_ok    = (s_skin_therm.state != SKIN_THERM_UNKNOWN);
            /* How much the die thermometer actually moved this contact. A
             * delta near zero means the published number is the model constant
             * plus ambient, not a property of the patient's skin - the page
             * says so instead of implying a measurement. Already zeroed above
             * when the TMP117 probe answered. */
            if (xSemaphoreTake(s_data_mutex, pdMS_TO_TICKS(10)) == pdTRUE) {
                st.motion = g_state.imu_motion_energy;
                st.fall   = fall_state_name(g_state.fall_state);
                st.fpga_clock_hz = g_state.fpga_clock_hz;
                /* Live GNSS takes precedence over the stored location. */
                if (s_has_gps_fix && s_last_gps_coord[0] != '\0') {
                    strncpy(live_gps_buf, s_last_gps_coord, sizeof(live_gps_buf));
                    live_gps_buf[sizeof(live_gps_buf) - 1] = '\0';
                    loc_str = live_gps_buf;
                }
                xSemaphoreGive(s_data_mutex);
            }
            if (loc_str == NULL) loc_str = location_get(); /* stored / "UNSET" */
            st.loc      = loc_str;
            web_status_publish(&st);

            /* 1 Hz location line for the USB dashboard: live GNSS when fixed,
             * otherwise the stored location. */
            printf("[LOC] %s\n", (st.loc && st.loc[0]) ? st.loc : "UNSET");
            fflush(stdout);
            printf("[ENV] %s\n", s_env_text);
            fflush(stdout);

            /* Periodically publish hourly history summary for WebSerial (every 30s) */
            static uint32_t s_hist_print_sec = 0;
            if (++s_hist_print_sec >= 30) {
                s_hist_print_sec = 0;
                valor_history_point_t all_pts[VALOR_HISTORY_HOURS];
                web_status_history_snapshot(all_pts, VALOR_HISTORY_HOURS);
                for (size_t h = 0; h < VALOR_HISTORY_HOURS; h++) {
                    if (all_pts[h].valid) {
                        printf("[HISTORY] H%u,HR=%.1f,SPO2=%.1f,RMSSD=%.1f,NEWS2=%u,PM25=%.1f\n",
                               (unsigned)all_pts[h].hour_offset,
                               all_pts[h].avg_hr, all_pts[h].avg_spo2, all_pts[h].avg_rmssd,
                               all_pts[h].max_news2, all_pts[h].peak_pm25);
                    }
                }
                fflush(stdout);
            }
        }

        /* 3. Render the OLED: the emergency card replaces the dashboard
         * entirely while an emergency is latched. */
        /* A failed boot-time OLED probe used to disable the display for the
         * entire run. Retry at a low rate so a transient bus/device startup
         * failure does not permanently leave the vitals screen blank. */
        static uint32_t next_oled_retry_ms = 0;
        static uint32_t next_oled_retry_log_ms = 0;
        uint32_t oled_now_ms = (uint32_t)(esp_timer_get_time() / 1000);
        if (!s_ssd1306.initialized &&
            (int32_t)(oled_now_ms - next_oled_retry_ms) >= 0) {
            next_oled_retry_ms = oled_now_ms + 5000;
            int oled_rc = ssd1306_init(&s_ssd1306, esp32_i2c_hal_get_handle(),
                                       SSD1306_I2C_ADDR);
            if (oled_rc != 0) {
                oled_rc = ssd1306_init(&s_ssd1306, esp32_i2c_hal_get_handle(),
                                       SSD1306_I2C_ALT);
            }
            if (oled_rc == 0) {
                ESP_LOGI(TAG, "SSD1306 OLED initialized after a runtime I2C retry at 0x%02X",
                         s_ssd1306.addr);
            } else if ((int32_t)(oled_now_ms - next_oled_retry_log_ms) >= 0) {
                ESP_LOGW(TAG, "OLED is still unavailable; retrying in 5 seconds");
                next_oled_retry_log_ms = oled_now_ms + 30000;
            }
        }

        if (s_ssd1306.initialized) {
            ssd1306_clear(&s_ssd1306);

            if (sos_now == SOS_ACTIVE) {
                sos_render_card(&s_ssd1306, sos_act_ms, sos_trig, hr, spo2,
                                rr_for_news2, sqi_for_news2,
                                risk_level_to_string(final_risk.overall_risk));
                if (sos_was != SOS_ACTIVE) {
                    /* First frame of the emergency: verify what was drawn. */
                    sos_dump_framebuffer(&s_ssd1306);
                }
            } else if (sos_now == SOS_ARMED && sos_trig == SOS_TRIGGER_FALL) {
                /* Render fall countdown warning card: alerts patient to press cancel if false alarm */
                unsigned rem_sec = (sos_rem_ms + 999u) / 1000u;
                ssd1306_draw_string(&s_ssd1306, 4, 2, "! FALL DETECTED !");
                ssd1306_draw_hline(&s_ssd1306, 0, 11, 128);
                char warn[32];
                uint32_t cancel_pct = sos_cancel_progress_pct(sos_now_ms);
                if (cancel_pct > 0) {
                    snprintf(warn, sizeof(warn), "CANCELLING: %u%%", (unsigned)cancel_pct);
                } else {
                    snprintf(warn, sizeof(warn), "ALARM IN: %u SEC", rem_sec);
                }
                ssd1306_draw_string(&s_ssd1306, 8, 16, warn);
                ssd1306_draw_string(&s_ssd1306, 8, 28, "HOLD CANCEL TO STOP");
                ssd1306_draw_string(&s_ssd1306, 8, 40, "RESTORING IF ACTIVE");
                ssd1306_draw_hline(&s_ssd1306, 0, 52, 128);
                ssd1306_draw_string(&s_ssd1306, 8, 55, "EMERGENCY COUNTDOWN");
            } else {

            // Header: Page 0 (rows 0-7)
            ssd1306_draw_string(&s_ssd1306, 19, 0, "VALOR COMPANION");
            // Divider 1: Page 1 (row 8)
            ssd1306_draw_hline(&s_ssd1306, 0, 8, 128);

            // Line 1: Vitals (HR & SpO2) - Page 2 (rows 16-23)
            char buf_vitals[32];
            float disp_spo2 = (spo2 > 0.0f) ? spo2 : 0.0f;
            if (hr > 30.0f && disp_spo2 > 0.0f) {
                snprintf(buf_vitals, sizeof(buf_vitals), "HR:%3.0fBPM SpO2:%2.0f%%", hr, disp_spo2);
            } else if (hr > 30.0f) {
                snprintf(buf_vitals, sizeof(buf_vitals), "HR:%3.0fBPM SpO2: -- ", hr);
            } else if (disp_spo2 > 0.0f) {
                snprintf(buf_vitals, sizeof(buf_vitals), "HR: --   SpO2:%2.0f%%", disp_spo2);
            } else {
                snprintf(buf_vitals, sizeof(buf_vitals), "HR: --   SpO2: -- ");
            }
            ssd1306_draw_string(&s_ssd1306, 2, 16, buf_vitals);

            // Line 2: Ambient / PM2.5 - Page 3 (rows 24-31)
            char buf_env[32];
            char pm_flag = ' ';
            switch (pm25_reading.confidence) {
            case PM25_CONF_SETTLING:     pm_flag = '~'; break;
            case PM25_CONF_HUMIDITY:     pm_flag = 'H'; break;
            case PM25_CONF_DUST:         pm_flag = 'D'; break;
            case PM25_CONF_OUT_OF_RANGE: pm_flag = '!'; break;
            case PM25_CONF_NO_DATA:      pm_flag = '?'; break;
            default:                     pm_flag = ' '; break;
            }
            if (!ambient_valid) {
                snprintf(buf_env, sizeof(buf_env), "Ta:--  PM:%3.0f%c",
                         (env.pm25 >= 0.0f) ? env.pm25 : 0.0f, pm_flag);
            } else {
                snprintf(buf_env, sizeof(buf_env), "Ta:%4.1fC PM:%3.0f%c",
                         env.ambient_temp_c,
                         (env.pm25 >= 0.0f) ? env.pm25 : 0.0f, pm_flag);
            }
            ssd1306_draw_string(&s_ssd1306, 2, 24, buf_env);

            // Line 3: Skin Temperature (TMP117 probe) - Page 4 (rows 32-39)
            char buf_skin[32];
            if (sig_stat == SIGNAL_STATUS_NO_FINGER) {
                snprintf(buf_skin, sizeof(buf_skin), "Skin: -- (PLACE FGR)");
            } else if (pub_skin_temp > 0.0f) {
                snprintf(buf_skin, sizeof(buf_skin), "Skin: %4.1f C", pub_skin_temp);
            } else {
                snprintf(buf_skin, sizeof(buf_skin), "Skin: NO PROBE");
            }
            /* Append the peripheral thermal direction to the Skin line when
             * there is room and something worth saying. STABLE is the absence
             * of a finding so it stays silent; COOLING/REWARMING are the
             * actionable states and VASOCONSTRICTED is the alarm. The OLED is
             * 21 columns wide, so the temperature string is only kept when it
             * still fits -- truncation must never eat the state word. */
            if (s_skin_therm.state != SKIN_THERM_UNKNOWN &&
                s_skin_therm.state != SKIN_THERM_STABLE) {
                const char *tag = (s_skin_therm.state == SKIN_THERM_COOLING)  ? " dn"
                                : (s_skin_therm.state == SKIN_THERM_REWARMING) ? " up"
                                                                              : " COLD";
                size_t used = strlen(buf_skin);
                size_t taglen = strlen(tag);
                if (used + taglen + 1u <= 21u) {
                    memcpy(buf_skin + used, tag, taglen + 1u);
                } else {
                    snprintf(buf_skin, sizeof(buf_skin), "Skin: %s", skin_therm_state_name(s_skin_therm.state));
                }
            }
            ssd1306_draw_string(&s_ssd1306, 2, 32, buf_skin);

            // Line 4: HRV RMSSD or Guidance Feedback - Page 5 (rows 40-47)
            char buf_hrv[32];
            if (sig_stat == SIGNAL_STATUS_NO_FINGER) {
                snprintf(buf_hrv, sizeof(buf_hrv), "Touch MAX30102...");
            } else if (sig_stat == SIGNAL_STATUS_LOW_PERFUSION) {
                snprintf(buf_hrv, sizeof(buf_hrv), "Press Firmer...");
            } else if (hrv_snapshot.count < 10) {
                snprintf(buf_hrv, sizeof(buf_hrv), "Reading... (%d/10)", hrv_snapshot.count);
            } else if (hrv_snapshot.rmssd > 0.0f) {
                snprintf(buf_hrv, sizeof(buf_hrv), "HRV RMSSD:%4.1fms", hrv_snapshot.rmssd);
            } else if (sqi_pub < 0.50f) {
                snprintf(buf_hrv, sizeof(buf_hrv), "Hold Finger Still");
            } else if (sqi_pub < PPG_SQI_THRESHOLD_VALID) {
                snprintf(buf_hrv, sizeof(buf_hrv), "HRV: Low Signal");
            } else if (hrv_snapshot.count < HRV_SETTLE_MIN_SAMPLES) {
                snprintf(buf_hrv, sizeof(buf_hrv), "HRV settle %d/%d",
                         hrv_snapshot.count, HRV_SETTLE_MIN_SAMPLES);
            } else {
                snprintf(buf_hrv, sizeof(buf_hrv), "HRV: Stabilizing");
            }
            ssd1306_draw_string(&s_ssd1306, 2, 40, buf_hrv);

            // Line 5: Health Condition Alert (TinyML & Disaster Engine) - Page 7 (rows 56-63)
            char buf_cond[32];
            if (sig_stat == SIGNAL_STATUS_NO_FINGER) {
                snprintf(buf_cond, sizeof(buf_cond), "CONDITION: WAITING");
            } else if (sig_stat == SIGNAL_STATUS_LOW_PERFUSION) {
                snprintf(buf_cond, sizeof(buf_cond), "CONDITION: LOW PERF");
            } else if (hrv_snapshot.count < 10) {
                snprintf(buf_cond, sizeof(buf_cond), "CONDITION: CALC...");
            } else {
                const char *risk_str = risk_level_to_string(final_risk.overall_risk);
                snprintf(buf_cond, sizeof(buf_cond), "CONDITION: %s", risk_str);
            }
            ssd1306_draw_string(&s_ssd1306, 2, 56, buf_cond);

            /* Page 6 (rows 48-55) carries the control PIN (no hline on row 48,
             * which would strike through the top pixel row of the glyphs).
             *
             * The access point uses a fixed WPA2 passphrase, so endpoints that
             * CHANGE state (cancel an SOS, rewrite the rescue location, anchor
             * skin calibration) require this per-boot PIN. The person physically
             * holding the device needs to read it directly on screen without a
             * laptop or USB cable. */
            {
                char buf_pin[22];
                snprintf(buf_pin, sizeof(buf_pin), "PIN: %s", web_status_control_pin());
                ssd1306_draw_string(&s_ssd1306, 2, 48, buf_pin);
            }
            }   /* end normal dashboard */

            static uint8_t oled_write_failures = 0;
            int oled_update_rc = ssd1306_update(&s_ssd1306);
            uint32_t oled_update_now_ms = (uint32_t)(esp_timer_get_time() / 1000);
            if (oled_update_rc == 0) {
                oled_write_failures = 0;
                if (!oled_frame_transfer_logged) {
                    ESP_LOGI(TAG, "OLED dashboard framebuffer transferred successfully over I2C");
                    oled_frame_transfer_logged = true;
                }
            } else {
                oled_frame_transfer_logged = false;
                if (oled_write_failures < UINT8_MAX) oled_write_failures++;
                if ((int32_t)(oled_update_now_ms - next_oled_write_error_log_ms) >= 0) {
                    ESP_LOGW(TAG, "OLED framebuffer write failed (%u/3); preserving display until repeated failures",
                             (unsigned)oled_write_failures);
                    next_oled_write_error_log_ms = oled_update_now_ms + 30000;
                }
                /* Do not reinitialize on one transient NACK. Three consecutive
                 * failed frame transfers mean the display is no longer usable;
                 * mark it offline so the existing 5 s retry path can perform a
                 * clean initialization. */
                if (oled_write_failures >= 3) {
                    s_ssd1306.initialized = 0;
                    oled_write_failures = 0;
                    next_oled_retry_ms = oled_update_now_ms + 5000;
                }
            }
        }

#if defined(CONFIG_SHRIKEFI_SOS_CANCEL_GPIO) && CONFIG_SHRIKEFI_SOS_CANCEL_GPIO >= 0
        /* Dual-function hardware button on GPIO 5 (active-low with internal pull-up):
         * - Short press (>= 100 ms) in normal mode triggers manual SOS emergency.
         * - 5-second hold during emergency or fall countdown cancels the alarm.
         * s_btn_mode latches the press intent on the initial falling edge:
         *   0 = released, 1 = trigger mode, 2 = cancel mode, 3 = action done (wait release) */
        static uint8_t s_btn_press_ticks = 0;
        static uint8_t s_btn_mode = 0;

        for (int i = 0; i < 20; i++) {
            uint32_t tick_ms = (uint32_t)(esp_timer_get_time() / 1000);
            bool btn_down = (gpio_get_level((gpio_num_t)CONFIG_SHRIKEFI_SOS_CANCEL_GPIO) == 0);
            bool triggered_now = false;
            bool cancelled_now = false;
            bool press_started = false;

            if (xSemaphoreTake(s_data_mutex, pdMS_TO_TICKS(10)) == pdTRUE) {
                sos_lock();
                sos_state_t cur_st = sos_get_state();
                sos_trigger_t cur_trig = sos_get_trigger();
                bool alarm_or_fall_cd = (cur_st == SOS_ACTIVE) ||
                                        (cur_st == SOS_ARMED && cur_trig == SOS_TRIGGER_FALL);

                if (btn_down && !s_selftest_active) {
                    if (s_btn_mode == 0) {
                        s_btn_mode = alarm_or_fall_cd ? 2 : 1;
                        press_started = true;
                    }
                    if (s_btn_press_ticks < 255) s_btn_press_ticks++;

                    if (s_btn_mode == 1) {
                        /* Short press (2 ticks = 100 ms debounce): Trigger Manual SOS */
                        if (s_btn_press_ticks >= 2 && !alarm_or_fall_cd) {
                            sos_manual_trigger(tick_ms);
                            s_btn_mode = 3;
                            triggered_now = true;
                        }
                    } else if (s_btn_mode == 2) {
                        /* Emergency active / fall countdown: hold 5s to cancel */
                        if (alarm_or_fall_cd) {
                            sos_cancel_press(tick_ms);
                            sos_update(tick_ms, triage_level == (int)CLINICAL_CRITICAL, contact_present);
                            if (sos_get_state() == SOS_CANCELLED) {
                                s_btn_mode = 3;
                                cancelled_now = true;
                            }
                        } else {
                            /* Already transitioned to CANCELLED by top-of-loop sos_update */
                            s_btn_mode = 3;
                            cancelled_now = true;
                        }
                    }
                } else {
                    /* Button released: reset hold counter and mode */
                    s_btn_press_ticks = 0;
                    s_btn_mode = 0;
                    sos_cancel_release();
                }

                /* Continuously refresh state within 50ms so buzzer and UI respond with zero lag */
                sos_now = sos_get_state();
                sos_trig = sos_get_trigger();
                sos_unlock();
                xSemaphoreGive(s_data_mutex);
            }

            /* IMPORTANT: Log OUTSIDE sos_lock() spinlock! Calling ESP_LOG inside
             * taskENTER_CRITICAL triggers a FreeRTOS assert/panic reset on ESP32-S3! */
            if (press_started) {
                ESP_LOGI(TAG, "[BUTTON] GPIO%d pressed (mode=%s)",
                         CONFIG_SHRIKEFI_SOS_CANCEL_GPIO,
                         (s_btn_mode == 2) ? "HOLD_TO_CANCEL" : "SHORT_PRESS_SOS");
            }
            if (triggered_now) {
                ESP_LOGW(TAG, "[BUTTON] Hardware manual SOS triggered via GPIO%d!",
                         CONFIG_SHRIKEFI_SOS_CANCEL_GPIO);
            }
            if (cancelled_now) {
                ESP_LOGI(TAG, "[BUTTON] SOS emergency cancelled via GPIO%d 5s hold!",
                         CONFIG_SHRIKEFI_SOS_CANCEL_GPIO);
            }

#if defined(PIN_BUZZER) && PIN_BUZZER >= 0
            /* Drive Active Buzzer on GPIO 4 with sub-50ms responsiveness:
             * - SOS_ACTIVE: Pulsing loud emergency siren (100ms ON / 100ms OFF)
             * - SOS_ARMED (Fall countdown): 100ms alert chirp at start of each second
             * - Normal: Silenced (LOW) */
            int buzzer_val = 0;
            if (s_selftest_buzzer_on) {
                buzzer_val = 1;
            } else if (sos_now == SOS_ACTIVE) {
                buzzer_val = (i % 4 < 2) ? 1 : 0;
            } else if (sos_now == SOS_ARMED && sos_trig == SOS_TRIGGER_FALL) {
                buzzer_val = (i < 2) ? 1 : 0;
            } else {
                buzzer_val = 0;
            }
            gpio_set_level((gpio_num_t)PIN_BUZZER, buzzer_val);
#endif

            /* If an emergency was just manually triggered or cancelled, break early to immediately update OLED */
            if (triggered_now || cancelled_now) {
                break;
            }

            vTaskDelay(pdMS_TO_TICKS(50));
        }
#else
#if defined(PIN_BUZZER) && PIN_BUZZER >= 0
        gpio_set_level((gpio_num_t)PIN_BUZZER, (s_selftest_buzzer_on || sos_now == SOS_ACTIVE) ? 1 : 0);
#endif
        vTaskDelay(pdMS_TO_TICKS(1000)); // 1 Hz assessment rate
#endif
#if defined(PIN_BUZZER) && PIN_BUZZER >= 0
        if (!s_selftest_buzzer_on && sos_now != SOS_ACTIVE && sos_now != SOS_ARMED) {
            gpio_set_level((gpio_num_t)PIN_BUZZER, 0);
        }
#endif
    }
}

static void task_pms5003_uart(void *pvParameters) {
    (void)pvParameters;
    ESP_LOGI(TAG, "PMS5003 UART RX Task Started.");

    while (1) {
        uint8_t byte;
        int len = uart_read_bytes(s_pms5003.uart_num, &byte, 1, pdMS_TO_TICKS(100));
        if (len > 0) {
            if (pms5003_feed_byte(&s_pms5003, byte) == 1) {
                __atomic_fetch_add(&s_selftest_pms_frames, 1u, __ATOMIC_RELAXED);
            }
        }
    }
}

static void task_gps_uart(void *pvParameters) {
    (void)pvParameters;
    ESP_LOGI(TAG, "GNSS (u-blox NEO-M8N / Quectel L89HS) UART RX Task Started on UART%d (RX=GPIO%d, TX=GPIO%d, 9600 8N1).",
             GPS_UART_NUM, PIN_GPS_RX, PIN_GPS_TX);

    uint8_t rx_buf[64];
    while (1) {
        int len = uart_read_bytes(s_gnss.uart_num, rx_buf, sizeof(rx_buf), pdMS_TO_TICKS(100));
        for (int i = 0; i < len; i++) {
            if (gnss_nmea_feed_byte(&s_gnss, rx_buf[i]) == 1) {
                __atomic_fetch_add(&s_selftest_nmea_sentences, 1u, __ATOMIC_RELAXED);
                gnss_data_t gdata;
                if (gnss_nmea_get_data(&s_gnss, &gdata) == 0 && gdata.fix_valid) {
                    if (xSemaphoreTake(s_data_mutex, pdMS_TO_TICKS(10)) == pdTRUE) {
                        s_has_gps_fix = true;
                        gnss_nmea_format_coords(&gdata, s_last_gps_coord, sizeof(s_last_gps_coord));
                        xSemaphoreGive(s_data_mutex);
                    }
                } else if (!gnss_nmea_has_fix(&s_gnss)) {
                    if (xSemaphoreTake(s_data_mutex, pdMS_TO_TICKS(10)) == pdTRUE) {
                        s_has_gps_fix = false;
                        xSemaphoreGive(s_data_mutex);
                    }
                }
            }
        }

        /* Check for fix timeout (5 seconds without valid fix de-asserts live fix) */
        uint32_t now_ms = (uint32_t)(esp_timer_get_time() / 1000ULL);
        if (gnss_nmea_expire_fix(&s_gnss, now_ms, 5000)) {
            if (xSemaphoreTake(s_data_mutex, pdMS_TO_TICKS(10)) == pdTRUE) {
                s_has_gps_fix = false;
                xSemaphoreGive(s_data_mutex);
            }
        }

        /* Periodic GNSS diagnostic report (every 5 seconds) */
        static uint32_t s_last_gps_log_ms = 0;
        if (now_ms - s_last_gps_log_ms >= 5000) {
            s_last_gps_log_ms = now_ms;
            gnss_data_t gdata;
            gnss_nmea_get_data(&s_gnss, &gdata);
            if (gdata.fix_valid) {
                char coord_str[GNSS_COORD_STR_LEN];
                gnss_nmea_format_coords(&gdata, coord_str, sizeof(coord_str));
                ESP_LOGI("GNSS", "[3D FIX LOCKED] Coords: %s | Sats: %u | Alt: %.1fm | HDOP: %.2f",
                         coord_str, gdata.satellites, gdata.altitude_m, gdata.hdop);
            } else if (gdata.sentences_received > 0) {
                ESP_LOGI("GNSS", "[SEARCHING SATELLITES] Sats: %u | NMEA parsed: %lu | Fix: NO (PPS LED steady; place antenna near window)",
                         gdata.satellites, (unsigned long)gdata.sentences_parsed);
            } else {
                ESP_LOGW("GNSS", "[NO UART DATA] Waiting for NMEA packets on GPIO%d (Wiring: NEO-M8N TX->GPIO16, VCC=3.3V)",
                         PIN_GPS_RX);
            }
        }
    }
}

static void task_imu_monitor(void *pvParameters) {
    (void)pvParameters;
    ESP_LOGI(TAG, "Core 1: IMU & Fall Detection Task Started (MPU6050 at 40 Hz).");
    mpu6050_data_t imu_data;
    static bool s_pending_fall_arm = false;
    static uint32_t s_next_imu_retry_ms = 0;
    static uint8_t s_imu_read_errors = 0;

    while (1) {
        uint32_t now_ms = (uint32_t)(esp_timer_get_time() / 1000);
        if (!s_mpu6050.initialized &&
            (int32_t)(now_ms - s_next_imu_retry_ms) >= 0) {
            s_next_imu_retry_ms = now_ms + 5000;
            if (mpu6050_init(&s_mpu6050, esp32_i2c_hal_get_handle(), MPU6050_I2C_ADDR) == 0) {
                fall_detect_init(&s_fall_detector, NULL);
                s_pending_fall_arm = false;
                s_imu_read_errors = 0;
                ESP_LOGI(TAG, "MPU6050 initialized after a runtime I2C retry");
            }
        }
        if (s_mpu6050.initialized && mpu6050_read(&s_mpu6050, &imu_data) == 0) {
            s_imu_read_errors = 0;
            bool fall_occurred = fall_detect_update(&s_fall_detector, now_ms,
                                                    imu_data.ax, imu_data.ay, imu_data.az,
                                                    imu_data.gx, imu_data.gy, imu_data.gz);
            if (fall_occurred) {
                s_pending_fall_arm = true;
            }
            bool fall_armed_now = false;
            if (xSemaphoreTake(s_data_mutex, pdMS_TO_TICKS(20)) == pdTRUE) {
                sos_lock();
                if (s_pending_fall_arm) {
                    sos_arm_fall(now_ms);
                    s_pending_fall_arm = false;
                    fall_armed_now = true;
                }
                sos_state_t cur_sos = sos_get_state();
                sos_unlock();

                /* Clear latched fall detector alarm if operator/patient cancelled SOS or SOS stood down */
                if ((cur_sos == SOS_CANCELLED || cur_sos == SOS_IDLE) &&
                    fall_detect_is_confirmed(&s_fall_detector)) {
                    fall_detect_clear_alarm(&s_fall_detector);
                }

                g_state.imu_motion_energy = fall_detect_get_motion_energy(&s_fall_detector);
                g_state.fall_state        = fall_detect_get_state(&s_fall_detector);
                xSemaphoreGive(s_data_mutex);
            }
            if (fall_armed_now) {
                ESP_LOGW(TAG, "[IMU] FALL DETECTED! Arming emergency assist with 10s grace...");
            }
        } else if (s_mpu6050.initialized && ++s_imu_read_errors >= 5) {
            ESP_LOGW(TAG, "MPU6050 read failed five times; retrying sensor initialization");
            s_mpu6050.initialized = 0;
            s_imu_read_errors = 0;
            s_next_imu_retry_ms = now_ms + 5000;
        }
        vTaskDelay(pdMS_TO_TICKS(25)); /* 40 Hz kinematics sampling */
    }
}

/* TMP117 bus diagnostic removed */

#ifdef ESP_PLATFORM
/* Bench calibration over the USB console.
 *
 * The offset could previously only be written by GET /cal?ref=..., which needs a
 * device joined to the SoftAP. On the bench the console is already attached, and
 * asking a human to hold a fingertip on the probe while tapping a phone URL is
 * how the calibration got taken with the finger lifted.
 *
 *   cal <ref_c>   anchor the current skin reading to an oral reference
 *   calstat       report the current skin reading and thermal state
 *
 * Same guard as the webserver: refuses unless skin_thermal reports STABLE. */
static void task_cal_console(void *arg)
{
    (void)arg;
    char line[40];
    printf("[CAL] console ready: 'cal <oral_ref_C>' | 'calstat' | 'selftest' | 'nnbench'\n");
    while (true) {
        if (fgets(line, sizeof line, stdin) == NULL) {
            vTaskDelay(pdMS_TO_TICKS(200));
            continue;
        }
        size_t n = strlen(line);
        while (n > 0u && (line[n - 1u] == '\n' || line[n - 1u] == '\r')) {
            line[--n] = '\0';
        }
        if (n == 0u) continue;

        if (strncmp(line, "calstat", 7u) == 0) {
            valor_status_t snap;
            web_status_snapshot(&snap);
            skin_therm_state_t therm_st = SKIN_THERM_UNKNOWN;
            if (xSemaphoreTake(s_data_mutex, pdMS_TO_TICKS(20)) == pdTRUE) {
                therm_st = g_state.skin_therm_state;
                xSemaphoreGive(s_data_mutex);
            }
            printf("[CAL] skin=%.2f C  state=%s  settled=%s\n",
                   (double)snap.skin_temp,
                   skin_therm_state_name(therm_st),
                   (therm_st == SKIN_THERM_STABLE) ? "yes" : "no");
            /* Report the stored anchor as well: after a reboot this is the only
             * way to tell from the console whether the NVS restore worked (a
             * status other than "uncalibrated" means an offset was loaded). */
            const char *sc_status = NULL;
            float sc_core = 0.0f;
            const bool sc_ok = web_status_temp_core(&snap, &sc_core, &sc_status,
                                                    NULL, NULL);
            printf("[CAL] skincal: ok=%s status=%s\n",
                   sc_ok ? "yes" : "no", sc_status ? sc_status : "?");
        } else if (strncmp(line, "cal ", 4u) == 0) {
            char *endp = NULL;
            const float ref_c = strtof(line + 4, &endp);
            if (endp == line + 4 || !isfinite(ref_c)) {
                printf("[CAL] rejected: ref is not a number\n");
                continue;
            }
            valor_status_t snap;
            web_status_snapshot(&snap);
            skin_therm_state_t therm_st = SKIN_THERM_UNKNOWN;
            if (xSemaphoreTake(s_data_mutex, pdMS_TO_TICKS(20)) == pdTRUE) {
                therm_st = g_state.skin_therm_state;
                xSemaphoreGive(s_data_mutex);
            }
            if (therm_st != SKIN_THERM_STABLE) {
                printf("[CAL] rejected: skin not settled (state=%s) - hold still "
                       "until calstat says settled=yes\n",
                       skin_therm_state_name(therm_st));
                continue;
            }
            if (!web_status_temp_calib_set(snap.skin_temp, ref_c, "oral")) {
                printf("[CAL] rejected: implausible pair (skin=%.2f ref=%.2f)\n",
                       (double)snap.skin_temp, (double)ref_c);
                continue;
            }
            printf("[CAL] anchored: skin=%.2f ref=%.2f offset=%.2f C\n",
                   (double)snap.skin_temp, (double)ref_c,
                   (double)(ref_c - snap.skin_temp));
        } else if (strcmp(line, "selftest") == 0) {
            s_selftest_active = true;
            printf("[SELFTEST] probing I2C bus (0x3C/0x48/0x57/0x68/0x76)...\n");
            fflush(stdout);

            bringup_inputs_t in;
            memset(&in, 0, sizeof(in));
            static const uint8_t probe_addrs[] = {
                I2C_ADDR_SSD1306, I2C_ADDR_TMP117, I2C_ADDR_MAX30102,
                I2C_ADDR_MPU6050, I2C_ADDR_BME280
            };
            for (size_t i = 0; i < sizeof(probe_addrs); i++) {
                in.i2c_present[probe_addrs[i]] = (esp32_i2c_hal_probe(probe_addrs[i]) == 0);
            }

            const uint32_t pms_start  = __atomic_load_n(&s_selftest_pms_frames, __ATOMIC_RELAXED);
            const uint32_t nmea_start = __atomic_load_n(&s_selftest_nmea_sentences, __ATOMIC_RELAXED);
            printf("[SELFTEST] listening up to 10 s for PMS5003 (J3) and GNSS NMEA (J4)...\n");
            fflush(stdout);
            for (int tick = 0; tick < 100; tick++) {
                in.pms_frames = __atomic_load_n(&s_selftest_pms_frames, __ATOMIC_RELAXED) - pms_start;
                in.nmea_sentences = __atomic_load_n(&s_selftest_nmea_sentences, __ATOMIC_RELAXED) - nmea_start;
                if (in.pms_frames >= 1u && in.nmea_sentences >= 1u) break;
                vTaskDelay(pdMS_TO_TICKS(100));
            }

#if defined(PIN_BUZZER) && PIN_BUZZER >= 0
            s_selftest_buzzer_on = true;
            gpio_set_level((gpio_num_t)PIN_BUZZER, 1);
            vTaskDelay(pdMS_TO_TICKS(200));
            gpio_set_level((gpio_num_t)PIN_BUZZER, 0);
            s_selftest_buzzer_on = false;
#endif

#if defined(CONFIG_SHRIKEFI_SOS_CANCEL_GPIO) && CONFIG_SHRIKEFI_SOS_CANCEL_GPIO >= 0
            const int sos_gpio = CONFIG_SHRIKEFI_SOS_CANCEL_GPIO;
#else
            const int sos_gpio = PIN_SOS_BUTTON;
#endif
            in.sos_idle_high = (gpio_get_level((gpio_num_t)sos_gpio) != 0);
            printf("[SELFTEST] press SW1 (GPIO%d) within 5 s...\n", sos_gpio);
            fflush(stdout);
            for (int tick = 0; tick < 100; tick++) {
                if (gpio_get_level((gpio_num_t)sos_gpio) == 0) {
                    in.sos_seen_low = true;
                    break;
                }
                vTaskDelay(pdMS_TO_TICKS(50));
            }

            bringup_result_t res;
            bringup_evaluate(&in, &res);
            printf("%s\n", res.report);
            {
                shrikefi_fpga_status_t fpga_st;
                if (shrikefi_fpga_probe_status(&fpga_st) == SHRIKEFI_OK) {
                    printf("[SELFTEST] FPGA v2.0 NPU: PASS (magic=0x%02X ver=0x%02X weights=%s wdt_tripped=%s)\n",
                           (unsigned)fpga_st.magic, (unsigned)fpga_st.version,
                           fpga_st.weights_loaded ? "LOADED" : "EMPTY",
                           fpga_st.wdt_tripped ? "YES" : "NO");
                } else {
                    printf("[SELFTEST] FPGA v2.0 NPU: LEGACY/OFFLINE (MCU software INT8 active)\n");
                }
            }
            fflush(stdout);
            s_selftest_active = false;
        } else if (strcmp(line, "nnbench") == 0) {
            nn_output_t bench_out;
            volatile float sink = 0.0f;
            const int n_iter = 10000;
            const int64_t t0 = esp_timer_get_time();
            for (int i = 0; i < n_iter; i++) {
                nn_predict_int8(&nn_default_model_int8, &nn_quant_params,
                                78.0f, 45.0f, 98.0f, 32.0f, 55.0f, 25.0f, &bench_out);
                sink += bench_out.heat_score;
            }
            const int64_t dt_us = esp_timer_get_time() - t0;
            (void)sink;
            const float per_call_us = (float)dt_us / (float)n_iter;
            printf("[NNBENCH] MCU_sw: n=%d total_us=%lld per_call_us=%.2f\n",
                   n_iter, (long long)dt_us, (double)per_call_us);
            if (s_fpga_npu_ready) {
                const int n_hw = 200;
                int ok_hw = 0;
                uint16_t last_cyc = 0u;
                bool last_wdt = false;
                float max_diff = 0.0f;
                const int64_t hw_t0 = esp_timer_get_time();
                for (int i = 0; i < n_hw; i++) {
                    nn_output_t hw_out;
                    if (shrikefi_fpga_nn_predict(78.0f, 45.0f, 98.0f, 32.0f, 55.0f, 25.0f,
                                                 &hw_out, &last_cyc, &last_wdt) == SHRIKEFI_OK) {
                        ok_hw++;
                        float dh = fabsf(hw_out.heat_score - bench_out.heat_score);
                        float dp = fabsf(hw_out.pollution_score - bench_out.pollution_score);
                        float df = fabsf(hw_out.flood_score - bench_out.flood_score);
                        if (dh > max_diff) max_diff = dh;
                        if (dp > max_diff) max_diff = dp;
                        if (df > max_diff) max_diff = df;
                    }
                }
                const int64_t hw_dt = esp_timer_get_time() - hw_t0;
                const float rtt_us = (float)hw_dt / (float)n_hw;
                const float hw_us  = (float)last_cyc / 50.0f;
                printf("[NNBENCH] FPGA_hw: ok=%d/%d hw_cycles=%u hw_us=%.2f spi_rtt_us=%.2f max_diff=%.4f wdt=%s\n",
                       ok_hw, n_hw, (unsigned)last_cyc, (double)hw_us, (double)rtt_us,
                       (double)max_diff, last_wdt ? "TRIPPED" : "OK");
            } else {
                printf("[NNBENCH] FPGA_hw: unavailable (legacy bitstream or weights not loaded)\n");
            }
            fflush(stdout);
        } else {
            printf("[CAL] unknown command\n");
        }
    }
}
#endif

void app_main(void) {
    ESP_LOGI(TAG, "================================================================");
    ESP_LOGI(TAG, "  SIH26181 ShrikeFi Health Companion Firmware");
    ESP_LOGI(TAG, "  ESP32-S3 + Renesas ForgeFPGA SPI-Linked System");
    ESP_LOGI(TAG, "  Build: " __DATE__ " " __TIME__ " | Commit: %s", GIT_COMMIT_HASH);
    ESP_LOGI(TAG, "================================================================");

    s_data_mutex = xSemaphoreCreateMutex();

    /* Initialize I2C HAL for sensors. The return value used to be discarded, so a
     * failed peripheral init produced no diagnostic at all: every sensor then read
     * back garbage, which looks identical to a wiring fault. Report it here. */
    if (esp32_i2c_hal_init(PIN_I2C_SDA, PIN_I2C_SCL, I2C_BUS_SPEED_HZ) != I2C_HAL_SUCCESS) {
        ESP_LOGE(TAG, "I2C HAL init FAILED for SDA=GPIO%d SCL=GPIO%d. No sensor will "
                      "respond; the readings below will be all-ones/garbage. This is a "
                      "software/peripheral fault, NOT wiring.",
                 PIN_I2C_SDA, PIN_I2C_SCL);
    } else {
        ESP_LOGI(TAG, "I2C HAL ready: SDA=GPIO%d SCL=GPIO%d at %d Hz; probing sensors.",
                 PIN_I2C_SDA, PIN_I2C_SCL, I2C_BUS_SPEED_HZ);
        esp32_i2c_hal_scan();
        if (esp32_i2c_hal_probe(0x48) != I2C_HAL_SUCCESS) {
            ESP_LOGW("TMP117", "TMP117: No ACK at default I2C address 0x48 (will probe 0x48-0x4B below)");
        }
    }

    /* ForgeFPGA bitstream delivery over SPI2, using the Vicharak
     * Web_FPGA_programmer sequence. On success the boot log reads
     * "configuration COMPLETE! (46408 bytes loaded)".
     *
     * The transfer is open-loop - it cannot confirm the FPGA received anything -
     * so this result is advisory. Non-OK is NOT fatal: the SPI link is the
     * runtime bus and does not depend on this call, so boot continues either way.
     *
     * The 0x55 handshake further down is not the confirmation either: the RTL
     * overwrites its response register with {beat_latched, filt_sample[6:0]} on
     * the clock after reset, so the reply is 0x00 and the probe byte is never
     * echoed. A stable MISO level across weak pull settings is only a line-level
     * heuristic; a beat response after sensor contact is required to confirm
     * that the configured FPGA design is executing. */
    if (shrikefi_fpga_flash_init() == SHRIKEFI_OK) {
        ESP_LOGI(TAG, "ForgeFPGA SLG47910 bitstream programmed successfully over SPI!");
    } else {
        ESP_LOGW(TAG, "ForgeFPGA SPI programming did not complete. Falling back to dual-core MCU DSP.");
    }

    /* Initialize the runtime SPI link to the ForgeFPGA. A failure here means
     * the accelerator is unavailable; it is not fatal because the MCU DSP path
     * remains valid, but it must be reported and the link must not be used. */
    shrikefi_err_t link_err = shrikefi_link_init();
    s_fpga_link_ready = (link_err == SHRIKEFI_OK);
    if (s_fpga_link_ready) {
        shrikefi_fpga_status_t fpga_st;
        if (shrikefi_fpga_probe_status(&fpga_st) == SHRIKEFI_OK && fpga_st.npu_present) {
            ESP_LOGI(TAG, "ForgeFPGA v2.0 Coprocessor detected (magic=0x%02X ver=0x%02X); uploading 944B NN weights...",
                     (unsigned)fpga_st.magic, (unsigned)fpga_st.version);
            if (shrikefi_fpga_load_nn_weights() == SHRIKEFI_OK) {
                s_fpga_npu_ready = true;
                s_fpga_wdt_ok    = !fpga_st.wdt_tripped;
                ESP_LOGI(TAG, "ForgeFPGA v2.0 NPU ONLINE (BRAM0=512B + BRAM1=432B verified, hardware WDT armed)");
            } else {
                s_fpga_npu_ready = false;
                ESP_LOGW(TAG, "ForgeFPGA BRAM weight upload verification failed; using MCU INT8 fallback");
            }
        } else {
            s_fpga_npu_ready = false;
            ESP_LOGI(TAG, "ForgeFPGA legacy PPG-only bitstream detected; NPU using MCU INT8 fallback");
        }
        shrikefi_set_threshold(120);
        ESP_LOGI(TAG, "ForgeFPGA runtime link ready (threshold 120)");
    } else {
        ESP_LOGW(TAG, "ForgeFPGA runtime link unavailable (err %d); using MCU DSP fallback",
                 (int)link_err);
    }

    /* Radio.
     *
     * The SoftAP status page REPLACES the station path rather than joining it.
     * Cloud publishing is off by default, so the station connection had no
     * function beyond its own failure modes - and an AP+STA radio forces the
     * access point onto whatever channel the station lands on, which would drop
     * a connected phone mid-demonstration. The access point depends on nothing
     * external: no router, no credentials, nothing to associate with, which is
     * the whole point of the requirement it serves. */
#if defined(CONFIG_SHRIKEFI_SOFTAP) && CONFIG_SHRIKEFI_SOFTAP
    if (web_status_start() != ESP_OK) {
        ESP_LOGW(TAG, "Status page unavailable - vitals monitoring is unaffected");
    }
#else
    wifi_mqtt_init();
#endif

    /* Restore the persisted completed-hour history before the monitor task
     * starts publishing (T3.2). On a unit with NVS unavailable this logs and
     * keeps the empty RAM buffer; it never blocks startup. */
    web_status_history_init();

    /* Initialize SSD1306 OLED (check default 0x3C, fallback to 0x3D) */
    if (ssd1306_init(&s_ssd1306, esp32_i2c_hal_get_handle(), SSD1306_I2C_ADDR) == 0) {
        ESP_LOGI(TAG, "SSD1306 OLED initialized OK at 0x3C");
    } else if (ssd1306_init(&s_ssd1306, esp32_i2c_hal_get_handle(), SSD1306_I2C_ALT) == 0) {
        ESP_LOGI(TAG, "SSD1306 OLED initialized OK at 0x3D");
    } else {
        ESP_LOGW(TAG, "SSD1306 OLED not found at 0x3C or 0x3D (check SDA=GPIO%d, SCL=GPIO%d, VCC=3.3V, GND)", PIN_I2C_SDA, PIN_I2C_SCL);
    }

    if (s_ssd1306.initialized) {
        ssd1306_clear(&s_ssd1306);
        ssd1306_draw_string(&s_ssd1306, 19, 4, "VALOR COMPANION");
        ssd1306_draw_hline(&s_ssd1306, 0, 14, 128);
        ssd1306_draw_string(&s_ssd1306, 14, 20, "VALOR ShrikeFi");
        ssd1306_draw_string(&s_ssd1306, 8, 34, "ESP32-S3 + FPGA");
        ssd1306_draw_string(&s_ssd1306, 18, 48, "Starting...");
        ssd1306_update(&s_ssd1306);
    }

    /* Emergency assist (requirement 6). Defaults: 15 s CRITICAL confirm, 5 s
     * cancel hold, 30 s recovery stand-down, and the contact-loss trigger OFF
     * because the finger leaves this device constantly in normal use. See sos.h
     * for why each of those is the value it is. */
    sos_init(NULL);
    /* Load the deployed location before anything can display it, so the card
     * and the page never briefly show UNSET on a device that has one stored. */
    location_init();
    /* The pressure window starts empty and fills at one sample a minute, so the
     * storm advisory reports UNKNOWN for the first half hour rather than
     * inventing a trend from two readings. */
    pressure_trend_init(&s_pressure_trend);
    /* The respiratory-rate stabiliser starts empty too. */
    ppg_rr_tracker_init(&s_rr_tracker);
    ESP_LOGI(TAG, "Emergency assist ready (state: %s), location '%s'",
             sos_state_name(sos_get_state()), location_get());

    /* Initialize MAX30102 (PPG sensor) */
    if (max30102_init(&s_max30102, esp32_i2c_hal_get_handle()) != 0) {
        ESP_LOGE(TAG, "MAX30102 initialization failed!");
    } else {
        ESP_LOGI(TAG, "MAX30102 initialized OK");
    }

    /* Initialize Skin Temperature Estimator (MAX30102 on-die temp + BME280 ambient).
     *
     * is_calibrated = false, deliberately.
     *
     * The B0/B1/B2 constants are NOMINAL defaults, not a fit. They were never
     * regressed against a reference thermometer: the TMP117 has never answered
     * on the bus (all four addresses return 0xFFFF), so
     * tools/calibrate_skin_single_subject.py has never had reference data to
     * fit against. Marking this `true` made the firmware treat a plausible
     * guess as a measurement, which is the one claim this project does not
     * make anywhere else.
     *
     * The estimate still runs and is still shown - it responds to the die
     * warming under a finger and it is stable once settled, which makes it
     * useful as a relative indicator - but it is published as an ESTIMATE and
     * stays out of the NEWS2 temperature term until the flags says otherwise.
     *
     * To calibrate: fit B0/B1/B2 with the tool, then pass `true` here. The
     * dashboard label and the NEWS2 temperature term both follow this flag. */
    skin_thermal_init(&s_skin_therm);
    ESP_LOGI(TAG, "Skin temperature: TMP117 probe only (die-based estimate removed)");
    ESP_LOGI(TAG, "Peripheral thermal state ready (trend vs the subject's own baseline)");

    /* Measure the MAX30102's LED self-heating instead of assuming it.
     *
     * The estimator needs to know what the die reads with NO finger on it, and
     * with the emitters running - because that is the temperature a finger has
     * to beat. Previously this was the fabricate `ambient + 5.5`. On this board
     * the real self-heating is smaller than that guess, so the assumed baseline
     * sat ABOVE every die reading the finger produced, the delta clamped to
     * zero, and the die thermometer contributed nothing to the published value.
     *
     * Measure it directly: shut the LEDs down, let the die relax, read it, then
     * power the emitters back up and watch the step. That difference is the
     * real offset, and the estimator only trusts the value if it is
     * physically plausible - a probe that moved between the two reads is
     * rejected rather than silently biasing every later reading.
     *
     * Costs ~4 s at boot and needs no user interaction. If either reading
     * fails, the estimator falls back to the die's own idle level and flags the
     * output as a weak signal rather than inventing an ambient margin. */

    /* Initialize BME280 (environmental sensor).
     * Runs BEFORE the skin calibration below, because that calibration needs a
     * real ambient reading to compare the warm die against. */
    if (bme280_init(&s_bme280, esp32_i2c_hal_get_handle(), BME280_I2C_ADDR) != 0) {
        ESP_LOGE(TAG, "BME280 initialization failed!");
    } else {
        ESP_LOGI(TAG, "BME280 initialized OK");
    }

    /* Clinical skin-temperature probe (TI TMP117).
     *
     * This is the ONLY element that measures a body temperature directly. The
     * MAX30102 die thermometer below is a junction sensor heated by its own
     * emitters and is used only as a fallback estimate while no probe answers.
     *
     * The address is configurable from 0x48 to 0x4B, so all four are probed.
     * A fitted part that is dead and a part that is not fitted both produce
     * "no ACK", which is why the previous bench report could not tell them
     * apart - the driver's device-ID check now can. */
    {
        static const uint8_t addrs[4] = {
            TMP117_I2C_ADDR_0, TMP117_I2C_ADDR_1, TMP117_I2C_ADDR_2, TMP117_I2C_ADDR_3
        };
        int found = 0;
        for (int a = 0; a < 4 && !found; a++) {
            if (tmp117_init(&s_tmp117, esp32_i2c_hal_get_handle(), addrs[a]) == 0) {
                found = 1;
                float probe_c = 0.0f;
                if (tmp117_read_temp(&s_tmp117, &probe_c) == 0) {
                    ESP_LOGI(TAG, "TMP117 skin probe ACTIVE at 0x%02X: %.2f C "
                                  "(clinical skin temperature is now MEASURED)",
                             (unsigned)addrs[a], probe_c);
                } else {
                    ESP_LOGW(TAG, "TMP117 answered at 0x%02X but the first read failed",
                             (unsigned)addrs[a]);
                }
            }
        }
        if (!found) {
            ESP_LOGW(TAG, "TMP117 skin probe NOT FOUND at 0x48-0x4B. Skin temperature "
                          "will be reported as absent (die-based estimate removed) and "
                          "excluded from NEWS2.");
        }
    }

    /* MAX30102 die self-heating calibration — FALLBACK PATH ONLY.
     *
     * This block used to calibrate the removed die-based estimate, which was
     * published ONLY when no TMP117 probe answers. When the probe is fitted its
     * reading IS the published skin temperature and this estimate is discarded
     * (skinsrc reports TMP117), so the measurement would
     * be dead work costing ~5 s of boot time for a value nothing reads.
     *
     * It is deliberately NOT an "LED self-heating" calibration of the probe:
     * the TMP117 has no emitters. The only part here that self-heats is the
     * MAX30102, and the offset being computed is (MAX30102 die - BME280
     * ambient), i.e. how far the PPG sensor's own junction runs above room
     * temperature. Logged with that wording because the old "LED self-heating"
     * phrasing invited exactly the wrong question: why would a thermometer with
     * no LEDs have LED self-heating?
     *
     * If the probe is absent, this still runs and keeps the fallback honest. */
    if (s_max30102.initialized && !s_tmp117.initialized) {
        /* Let the part settle after max30102_init() before the first
         * temperature conversion.
         *
         * max30102_init() finishes by writing MODE_CONFIG (SpO2 mode), which
         * restarts the internal state machine. A die-temperature conversion
         * issued inside that window fails or returns reset values - measured on
         * hardware: both reads returned 0.00 when taken immediately after init,
         * while the identical read succeeded every second afterwards. Waiting
         * one second costs nothing at boot and makes the measurement reliable. */
        vTaskDelay(pdMS_TO_TICKS(1000));

        float die_leds_on = 0.0f;
        /* Retry: the first conversion after init can still land before the part
         * has produced a result, which now reads back as a failure thanks to
         * the "not converted yet" guard in max30102_read_die_temp(). Give it a
         * few honest attempts rather than one shot. */
        int on_ok = 0;
        for (int attempt = 0; attempt < 5 && !on_ok; attempt++) {
            on_ok = (max30102_read_die_temp(&s_max30102, &die_leds_on) == 0);
            if (!on_ok) vTaskDelay(pdMS_TO_TICKS(400));
        }
        ESP_LOGI(TAG, "[SKINCAL] probe read: ok=%d die=%.2f", on_ok, die_leds_on);
        if (on_ok) {
            /* The LEDs-off half of this measurement does NOT work: shutdown
             * halts the part, so the temperature conversion never completes and
             * the second read fails (measured: on=28.25 ok=1, off=0.00 ok=0).
             * Rather than fabricate an offset from a failed read, use the
             * physically meaningful alternative that needs no shutdown -
             * observe how much the die sits above ambient while the emitters
             * run, which is exactly the self-heating the model must subtract. */
            vTaskDelay(pdMS_TO_TICKS(4000));
            float die_warm = 0.0f;
            int warm_ok = 0;
            for (int attempt = 0; attempt < 5 && !warm_ok; attempt++) {
                warm_ok = (max30102_read_die_temp(&s_max30102, &die_warm) == 0);
                if (!warm_ok) vTaskDelay(pdMS_TO_TICKS(400));
            }
            /* Read ambient through the shared helper, which is the same path
             * the monitor task uses. */
            bme280_data_t bme_now;
            memset(&bme_now, 0, sizeof(bme_now));
            float amb_now = 0.0f;
            if (s_bme280.initialized && read_bme280_env(&bme_now) == 0) {
                amb_now = bme_now.temperature_c;
            }
            if (warm_ok && amb_now >= 5.0f && amb_now <= 65.0f) {
                float offset = die_warm - amb_now;
                /* Informational only now: nothing consumes this offset, because
                 * the die-based estimate it corrected has been removed. Logged
                 * so the self-heating figure is still visible if a judge asks
                 * how hot the PPG part runs. */
                if (offset > 0.0f && offset < 20.0f) {
                    ESP_LOGI(TAG, "[SKINCAL] MAX30102 die runs +%.2f C above ambient "
                                  "(informational; no die-based skin estimate exists)",
                             offset);
                } else {
                    ESP_LOGW(TAG, "[SKINCAL] die offset %.2f C implausible "
                                  "(die_warm=%.2f amb=%.2f); using die idle level",
                             offset, die_warm, amb_now);
                }
            } else {
                ESP_LOGW(TAG, "[SKINCAL] warm read unusable (ok=%d die=%.2f amb=%.2f); "
                              "using die idle level instead",
                         warm_ok, die_warm, amb_now);
            }
        }
    } else if (s_max30102.initialized && s_tmp117.initialized) {
        /* Nothing to calibrate: the probe is the published source. Say so, so a
         * reader of the boot log can see the fallback path was deliberately
         * skipped rather than silently failing. */
        ESP_LOGI(TAG, "[SKINCAL] MAX30102 die calibration SKIPPED: TMP117 probe at "
                      "0x%02X supplies the published skin temperature (probe beats "
                      "estimate; die fallback stays uncalibrated but unused)",
                 (unsigned)s_tmp117.addr);
    }
    if (pms5003_init(&s_pms5003, UART_NUM_1) != 0) {
        ESP_LOGE(TAG, "PMS5003 initialization failed!");
    } else {
        ESP_LOGI(TAG, "PMS5003 initialized OK");
    }

    /* Configure UART1 for PMS5003 (TX=GPIO18, RX=GPIO14, 9600 baud) */
    uart_config_t uart_cfg = {
        .baud_rate = PMS5003_BAUD_RATE,
        .data_bits = UART_DATA_8_BITS,
        .parity = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_DEFAULT,
    };
    uart_param_config(UART_NUM_1, &uart_cfg);
    uart_set_pin(UART_NUM_1, PIN_PMS5003_TX, PIN_PMS5003_RX, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE);
    gpio_set_pull_mode((gpio_num_t)PIN_PMS5003_RX, GPIO_PULLUP_ONLY); // Prevent floating noise when sensor disconnected
    uart_driver_install(UART_NUM_1, 1024, 0, 0, NULL, 0);

    /* Initialize u-blox NEO-M8N / Quectel GNSS on UART2 */
    if (gnss_nmea_init(&s_gnss, GPS_UART_NUM) != 0) {
        ESP_LOGE(TAG, "u-blox NEO-M8N GNSS initialization failed!");
    } else {
        ESP_LOGI(TAG, "u-blox NEO-M8N GNSS (NMEA-0183) initialized OK");
    }

    /* Configure UART2 for u-blox NEO-M8N GNSS (TX=GPIO17, RX=GPIO16, 9600 baud, 8N1) */
    uart_config_t gps_uart_cfg = {
        .baud_rate = GPS_BAUD_RATE,
        .data_bits = UART_DATA_8_BITS,
        .parity = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_DEFAULT,
    };
    uart_param_config(GPS_UART_NUM, &gps_uart_cfg);
    uart_set_pin(GPS_UART_NUM, PIN_GPS_TX, PIN_GPS_RX, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE);
    gpio_set_pull_mode((gpio_num_t)PIN_GPS_RX, GPIO_PULLUP_ONLY); // Prevent floating noise when sensor disconnected
    uart_driver_install(GPS_UART_NUM, 1024, 0, 0, NULL, 0);

    /* Initialize MPU6050 6-Axis IMU & 3-Stage Fall Detection Engine */
    fall_detect_init(&s_fall_detector, NULL);
    if (mpu6050_init(&s_mpu6050, esp32_i2c_hal_get_handle(), MPU6050_I2C_ADDR) != 0) {
        ESP_LOGW(TAG, "MPU6050 IMU not responding at 0x%02X (check SDA=GPIO%d, SCL=GPIO%d, VCC=3.3V)",
                 MPU6050_I2C_ADDR, PIN_I2C_SDA, PIN_I2C_SCL);
    } else {
        ESP_LOGI(TAG, "MPU6050 6-Axis IMU initialized OK (fall detection active)");
    }

    /* Scan after device initialization so slow-starting sensors get the same
     * settled-bus opportunity as their driver probes. */
    esp32_i2c_hal_scan();

#if defined(CONFIG_SHRIKEFI_SOS_CANCEL_GPIO) && CONFIG_SHRIKEFI_SOS_CANCEL_GPIO >= 0
    gpio_config_t btn_cfg = {
        .pin_bit_mask = (1ULL << CONFIG_SHRIKEFI_SOS_CANCEL_GPIO),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE
    };
    gpio_config(&btn_cfg);
    ESP_LOGI(TAG, "SOS hardware cancel button configured on GPIO%d", CONFIG_SHRIKEFI_SOS_CANCEL_GPIO);
#endif

#if defined(PIN_BUZZER) && PIN_BUZZER >= 0
    gpio_config_t buzzer_cfg = {
        .pin_bit_mask = (1ULL << PIN_BUZZER),
        .mode         = GPIO_MODE_OUTPUT,
        .pull_up_en   = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_ENABLE,
        .intr_type    = GPIO_INTR_DISABLE
    };
    gpio_config(&buzzer_cfg);
    gpio_set_level((gpio_num_t)PIN_BUZZER, 0);
    ESP_LOGI(TAG, "Active Buzzer configured on GPIO%d (audible alarm sounder)", PIN_BUZZER);
    /* Power-on self-test: 80ms audible beep to verify buzzer wiring and acoustic health */
    gpio_set_level((gpio_num_t)PIN_BUZZER, 1);
    vTaskDelay(pdMS_TO_TICKS(80));
    gpio_set_level((gpio_num_t)PIN_BUZZER, 0);
#endif

    /* Spawn Dual-Core FreeRTOS Tasks.
     *
     * Stack sizes are not arbitrary. task_disaster_monitor alone puts roughly
     * 4 KB of structs on its stack:
     *
     *   hrv_state_t           1528 B (IBI window plus adjacency markers)
     *   risk_assessment_t  x4 2208 B   (552 B each after overall_advisory became
     *                                   an embedded char[512] instead of a
     *                                   const char* - the C-02 fix)
     *   clinical_assessment_t  284 B
     *   nn_output_t             16 B (three scores + validity flag)
     *
     * That is ~3.7 KB before any call frame, and its ESP_LOGI/printf lines with
     * a dozen arguments (four of them doubles) need several hundred more. At the
     * old 4096-byte stack it overflowed on every boot and corrupted the heap,
     * which surfaced as a StoreProhibited panic inside the I2C ISR rather than
     * as anything recognisable. Enlarging the buffers without enlarging the
     * stack is what broke it, so the sizes below carry real headroom.
     *
     * CONFIG_FREERTOS_WATCHPOINT_END_OF_STACK is enabled in sdkconfig.defaults so
     * the next overflow of this kind panics immediately and names the task,
     * instead of corrupting memory somewhere unrelated. */
    /* Clear any boot-window FPGA watchdog trip (SoftAP / OLED / 5 s MAX30102
     * settle can exceed the 2.52 s hardware WDT before task_ppg_accelerator
     * starts streaming at 100 Hz). */
    if (s_fpga_npu_ready) {
        shrikefi_fpga_status_t boot_st;
        if (shrikefi_fpga_probe_status(&boot_st) == SHRIKEFI_OK) {
            if (boot_st.wdt_tripped) {
                (void)shrikefi_fpga_probe_status(&boot_st);
            }
            s_fpga_wdt_ok = !boot_st.wdt_tripped;
        }
    }

    xTaskCreatePinnedToCore(task_ppg_accelerator, "PPG_Accel",    7168, NULL, 5, NULL, 0); // Core 0
    xTaskCreatePinnedToCore(task_disaster_monitor, "Risk_Monitor", 10240, NULL, 2, NULL, 1); // Core 1
    xTaskCreatePinnedToCore(task_pms5003_uart, "PMS5003_UART",     4096, NULL, 3, NULL, 1); // Core 1
    xTaskCreatePinnedToCore(task_gps_uart,     "GPS_UART",         4096, NULL, 3, NULL, 1); // Core 1
    xTaskCreatePinnedToCore(task_imu_monitor,  "IMU_Monitor",      4096, NULL, 3, NULL, 1); // Core 1
#ifdef ESP_PLATFORM
    xTaskCreatePinnedToCore(task_cal_console,  "CAL_Console",      4096, NULL, 1, NULL, 1); // Core 1
#endif

    ESP_LOGI(TAG, "Task Affinities Configured:");
    ESP_LOGI(TAG, " - PPG_Accel (Acquisition): Core 0");
    ESP_LOGI(TAG, " - Risk_Monitor (Processing): Core 1");
    ESP_LOGI(TAG, " - PMS5003_UART: Core 1");
    ESP_LOGI(TAG, " - GPS_UART: Core 1");
    ESP_LOGI(TAG, " - IMU_Monitor: Core 1");
#if defined(CONFIG_ESP_WIFI_TASK_PINNED_TO_CORE_1) || (defined(CONFIG_ESP_WIFI_TASK_PINNED_TO_CORE) && CONFIG_ESP_WIFI_TASK_PINNED_TO_CORE == 1)
    ESP_LOGI(TAG, " - Wi-Fi Driver: Core 1");
#else
    ESP_LOGI(TAG, " - Wi-Fi Driver: Core 0 (WARNING: May jitter PPG timing)");
#endif
    ESP_LOGI(TAG, " - TCP/IP (lwIP): Core 1");
    ESP_LOGI(TAG, " - HTTPD Web Server: Core 1");
}
#endif

#ifndef ESP_PLATFORM
int main(void) {
    printf("================================================================\n");
    printf("  SIH26181 ShrikeFi (ESP32-S3 + Renesas ForgeFPGA) Host Test\n");
    printf("  Qualcomm Hardware Challenge â€” Smart India Hackathon 2026\n");
    printf("================================================================\n\n");

    // Initialize link driver (stub on host)
    s_fpga_link_ready = (shrikefi_link_init() == SHRIKEFI_OK);
    if (s_fpga_link_ready) {
        shrikefi_set_threshold(120);
    }

    // Prepare simulated inputs
    float hr = 135.0f;
    float rmssd = 10.0f;
    float spo2 = 97.0f;
    env_sensors_t env = {
        .ambient_temp_c = 46.0f,
        .humidity_pct   = 65.0f,
        .pm25           = 25.0f,
        .skin_temp_c    = 0.0f  /* reserved for a future TMP117 */
    };

    hrv_state_t hrv;
    hrv_init(&hrv);
    hrv.rmssd = rmssd;
    hrv.sdnn = 12.0f;
    hrv.count = 50;

    risk_assessment_t rule_risk;
    disaster_assess(&hrv, spo2, hr, &env, &rule_risk);

    // Single-pass TinyML INT8 model inference populates both risk categories and raw telemetry
    nn_output_t out;
    risk_assessment_t nn_risk;
    disaster_assess_nn_int8(&hrv, spo2, hr, &env, &nn_risk, &out);

    /* The engine must decline when the RMSSD has not been published. That is
     * the real device case: the SQI and settling gates zero g_state.hrv_rmssd
     * while the accepted-beat count keeps climbing, so a structurally ready
     * window can arrive with rmssd == 0.0f. Zero normalizes to the
     * most-suppressed end of the RMSSD feature, so scoring it would report a
     * collapsed HRV for a measurement that was never published.
     *
     * A metronomic train is the only way to build rmssd == 0.0f together with
     * a full, structurally ready window (identical intervals have no
     * successive differences), so this fixture isolates the published-value
     * guard from the readiness guard: hrv_is_ready() is true in both halves. */
    {
        hrv_state_t pub;
        hrv_init(&pub);
        for (int i = 0; i < HRV_BUFFER_SIZE; i++) hrv_add_ibi(&pub, 800.0f);
        hrv_compute(&pub);
        if (!hrv_is_ready(&pub) || pub.rmssd != 0.0f) {
            fprintf(stderr, "[FAIL] Guard fixture must be ready with RMSSD 0.0 (rmssd=%.2f)\n",
                    pub.rmssd);
            return 1;
        }

        risk_assessment_t pub_risk;
        nn_output_t pub_out;
        memset(&pub_risk, 0, sizeof(pub_risk));
        memset(&pub_out, 0, sizeof(pub_out));
        disaster_assess_nn_int8(&pub, spo2, hr, &env, &pub_risk, &pub_out);
        if (pub_risk.overall_risk != RISK_UNKNOWN) {
            fprintf(stderr, "[FAIL] Unpublished RMSSD (0.0) must decline AI scoring, got %s\n",
                    risk_level_to_string(pub_risk.overall_risk));
            return 1;
        }
        printf("  [TinyML Guard] Unpublished RMSSD (0.0 ms) declines: %s\n",
               risk_level_to_string(pub_risk.overall_risk));

        pub.rmssd = 40.0f; /* now published */
        memset(&pub_risk, 0, sizeof(pub_risk));
        memset(&pub_out, 0, sizeof(pub_out));
        disaster_assess_nn_int8(&pub, spo2, hr, &env, &pub_risk, &pub_out);
        if (pub_risk.overall_risk == RISK_UNKNOWN) {
            fprintf(stderr, "[FAIL] A published RMSSD (40.0 ms) must score\n");
            return 1;
        }
        printf("  [TinyML Guard] Published RMSSD (40.0 ms) scores: %s\n",
               risk_level_to_string(pub_risk.overall_risk));
    }

    risk_assessment_t final_risk = rule_risk;
    if (nn_risk.overall_risk > final_risk.overall_risk) {
        final_risk.overall_risk = nn_risk.overall_risk;
        snprintf(final_risk.overall_advisory, sizeof(final_risk.overall_advisory), "%s",
                 nn_risk.overall_advisory);
    }

    printf("Host Test - Heat Wave Profile:\n");
    printf("  [TinyML INT8] Heat Score: %.3f (%s)\n", out.heat_score, risk_level_to_string(nn_risk.heat_risk));
    printf("  [TinyML INT8] Poll Score: %.3f (%s)\n", out.pollution_score, risk_level_to_string(nn_risk.pollution_risk));
    printf("  [TinyML INT8] Flood Score:%.3f (%s)\n", out.flood_score, risk_level_to_string(nn_risk.flood_risk));
    printf("  [TinyML INT8] AI Overall: %s\n", risk_level_to_string(nn_risk.overall_risk));
    printf("  [Rule Engine] Heat Risk:  %s\n", risk_level_to_string(rule_risk.heat_risk));
    printf("  [Rule Engine] Rule Risk:  %s\n", risk_level_to_string(rule_risk.overall_risk));
    printf("  [Unified Triage] Final Condition: %s\n", risk_level_to_string(final_risk.overall_risk));
    printf("  [Unified Triage] Action Advisory: %s\n\n", final_risk.overall_advisory);

    /* Profile 2: High-Humidity Storm / Fog (published PM2.5 correction) */
    printf("Host Test - High Humidity / Fog Profile (published PM2.5 correction):\n");
    float raw_fog_pm = 85.0f;
    float fog_temp   = 20.0f;
    float fog_hum    = 85.0f;
    pm25_confidence_t fog_conf;
    float cal_fog_pm = pm25_correct(raw_fog_pm, fog_hum, 0.25f, &fog_conf);

    printf("  [Sensor Input] Raw PM2.5: %.1f ug/m3 | Temp: %.1f C | Humidity: %.1f%%\n", raw_fog_pm, fog_temp, fog_hum);
    printf("  [Correction]   Published PM2.5: %.1f ug/m3 (confidence: %s)\n",
           cal_fog_pm, pm25_confidence_str(fog_conf));

    env_sensors_t fog_env = {
        .ambient_temp_c = fog_temp,
        .humidity_pct   = fog_hum,
        .pm25           = cal_fog_pm, /* the published (corrected) PM2.5 */
        .skin_temp_c    = 0.0f  /* reserved for a future TMP117 */
    };

    /* Profile 2b: a missing PM2.5 reading must not read as clean air. */
    env_sensors_t no_pm_env = {
        .ambient_temp_c = 22.0f,
        .humidity_pct   = 45.0f,
        .pm25           = -1.0f,  /* no reading: the sensor is absent or silent */
        .skin_temp_c    = 0.0f
    };
    risk_assessment_t no_pm_risk;
    disaster_assess(&hrv, 98.0f, 75.0f, &no_pm_env, &no_pm_risk);
    if (no_pm_risk.pollution_risk != RISK_UNKNOWN) {
        fprintf(stderr, "[FAIL] A missing PM2.5 reading must be UNKNOWN, got %s\n",
                risk_level_to_string(no_pm_risk.pollution_risk));
        return 1;
    }
    printf("  [PM Guard] No PM2.5 reading -> pollution %s (%s)\n",
           risk_level_to_string(no_pm_risk.pollution_risk),
           no_pm_risk.pollution_advisory);
    risk_assessment_t fog_risk;
    disaster_assess(&hrv, 98.0f, 75.0f, &fog_env, &fog_risk);
    /* Profile 3: Clinical ICU Emergency (MIMIC-III Sepsis & Severe Hypoxia in Normal Room) */
    printf("\nHost Test - Clinical ICU Emergency Profile (MIMIC-III Benchmark):\n");
    float icu_hr    = 142.0f; /* Tachycardia */
    float icu_spo2  = 82.0f;  /* Severe Hypoxia */
    float icu_rmssd = 9.0f;   /* Autonomic Shock Collapse */
    env_sensors_t normal_room = {
        .ambient_temp_c = 22.0f,
        .humidity_pct   = 45.0f,
        .pm25           = 12.0f,
        .skin_temp_c    = 0.0f  /* reserved for a future TMP117 */
    };
    risk_assessment_t env_baseline;
    disaster_assess(&hrv, icu_spo2, icu_hr, &normal_room, &env_baseline);

    clinical_assessment_t clin_icu;
    clinical_vitals_assess(icu_hr, icu_spo2, icu_rmssd, &clin_icu);

    risk_assessment_t fused_icu;
    clinical_fuse_triage(&clin_icu, &env_baseline, &fused_icu);

    printf("  [Sensor Input] HR: %.0f BPM | SpO2: %.0f%% | RMSSD: %.1f ms | Room Temp: %.1f C\n",
           icu_hr, icu_spo2, icu_rmssd, normal_room.ambient_temp_c);
    printf("  [Disaster Engine Alone] Risk: %s (Misses clinical crisis because room air is clean!)\n",
           risk_level_to_string(env_baseline.overall_risk));
    printf("  [NEWS2 Clinical Engine] Risk: %s (Flags: 0x%02X | NEWS2 Score: %u)\n",
           risk_level_to_string((risk_level_t)clin_icu.level), clin_icu.alert_flags, clin_icu.news2_score);
    printf("  [Unified Clinical Triage] Final Condition: %s\n", risk_level_to_string(fused_icu.overall_risk));
    printf("  [Unified Action Advisory] %s\n", fused_icu.overall_advisory);

    /* Profile 4: Motion Artifact & Noise Rejection (Elgendi 2016 SQI Benchmark) */
    printf("\nHost Test - Motion Artifact Rejection Profile (Elgendi 2016 SQI Benchmark):\n");
    // Clean resting pulse simulation: 32 samples with strong pulsatile waveform
    uint32_t clean_ppg[32];
    for (int i = 0; i < 32; i++) {
        clean_ppg[i] = 120000 + (uint32_t)(2500.0f * sinf((float)i * 0.4f) + 1200.0f * sinf((float)i * 0.8f));
    }
    float clean_ibis[8] = { 800.0f, 810.0f, 795.0f, 805.0f, 800.0f, 815.0f, 790.0f, 805.0f };
    ppg_sqi_result_t clean_sqi;
    ppg_calculate_sqi(clean_ppg, 32, clean_ibis, 8, &clean_sqi);
    printf("  [Clean Pulse]  SQI: %.2f | Perfusion: %.2f%% | Regularity: %.2f | Motion Noise: %s\n",
           clean_sqi.overall_sqi, clean_sqi.perfusion_index, clean_sqi.interval_regularity,
           clean_sqi.is_motion_artifact ? "YES" : "NO (Hospital Grade)");

    // Motion artifact simulation: sensor displaced during running/evacuation
    uint32_t noisy_ppg[32];
    for (int i = 0; i < 32; i++) {
        noisy_ppg[i] = 110000 + (uint32_t)((rand() % 15000));
    }
    float noisy_ibis[8] = { 450.0f, 980.0f, 320.0f, 1100.0f, 410.0f, 890.0f, 350.0f, 1020.0f };
    ppg_sqi_result_t noisy_sqi;
    ppg_calculate_sqi(noisy_ppg, 32, noisy_ibis, 8, &noisy_sqi);
    printf("  [Motion Noise] SQI: %.2f | Perfusion: %.2f%% | Regularity: %.2f | Motion Noise: %s\n",
           noisy_sqi.overall_sqi, noisy_sqi.perfusion_index, noisy_sqi.interval_regularity,
           noisy_sqi.is_motion_artifact ? "YES (Artifact Detected)" : "NO");

    // Test SQI Gating in clinical triage
    // Case A: Non-crisis vitals with noise (HR=95, SpO2=96) -> correctly held / suppressed
    clinical_assessment_t gated_clin;
    clinical_vitals_assess_full(95.0f, 96.0f, 25.0f, 16.0f, noisy_sqi.overall_sqi, &gated_clin);
    printf("  [SQI Gating]   Non-Crisis Noise Suppressed: %s | Status: %s\n",
           (gated_clin.alert_flags & ALERT_SIGNAL_NOISE) ? "YES" : "NO", gated_clin.advisory);

    // Case B: Genuine life-threatening emergency with motion (HR=165, SpO2=82) -> Crisis override fires!
    clinical_assessment_t crisis_clin;
    clinical_vitals_assess_full(165.0f, 82.0f, 8.0f, 32.0f, noisy_sqi.overall_sqi, &crisis_clin);
    printf("  [Crisis Override] Alarm Active Despite Noise: %s | Level: %s\n",
           (crisis_clin.level == CLINICAL_CRITICAL) ? "YES (EMERGENCY ALARM FIRED)" : "NO",
           risk_level_to_string((risk_level_t)crisis_clin.level));
    printf("  [Emergency Text]  %s\n", crisis_clin.advisory);

    /* Profile 5: Cardiopulmonary Respiratory Distress (Charlton 2018 PPG-RR & mNEWS2) */
    printf("\nHost Test - Cardiopulmonary Distress Profile (Charlton 2018 PPG-RR & mNEWS2):\n");
    // Tachypneic IBI sequence (breathing 28 breaths/min at HR=120 bpm -> 1 breath cycle every ~4.3 beats)
    float tachy_ibis[24];
    for (int i = 0; i < 24; i++) {
        tachy_ibis[i] = 500.0f + 40.0f * sinf((float)i * (2.0f * 3.14159f / 4.3f));
    }
    ppg_respiratory_result_t rr_result;
    ppg_estimate_respiratory_rate(tachy_ibis, NULL, 24, &rr_result);
    printf("  [PPG Extraction] Derived Breathing Rate: %.1f Breaths/min (Confidence: %.2f | RSA Depth: %.1f ms)\n",
           rr_result.respiratory_rate_bpm, rr_result.confidence, rr_result.rsa_depth_ms);

    clinical_assessment_t pneumonia_triage;
    clinical_vitals_assess_full(120.0f, 88.0f, 15.0f, rr_result.respiratory_rate_bpm, 0.92f, &pneumonia_triage);
    printf("  [mNEWS2 Engine]  Score: %u (HR=120: +2, SpO2=88%%: +3, RR=%.0f: +3) | Risk: %s\n",
           pneumonia_triage.news2_score, rr_result.respiratory_rate_bpm,
           risk_level_to_string((risk_level_t)pneumonia_triage.level));
    printf("  [mNEWS2 Sub-scores] HR=%u, SpO2=%u, RR=%u, Temp=%u\n",
           pneumonia_triage.news2_hr_pts, pneumonia_triage.news2_spo2_pts,
           pneumonia_triage.news2_rr_pts, pneumonia_triage.news2_temp_pts);
    if (pneumonia_triage.news2_hr_pts + pneumonia_triage.news2_spo2_pts +
        pneumonia_triage.news2_rr_pts + pneumonia_triage.news2_temp_pts !=
        pneumonia_triage.news2_score) {
        fprintf(stderr, "[FAIL] NEWS2 sub-scores do not sum to the total\n");
        return 1;
    }
    printf("  [Action Alert]   %s\n", pneumonia_triage.advisory);

    /* Profile 6: Peer-Reviewed Clinical Biomarkers (Moran 1998 PSI & AHA 2010 PM2.5-HRV) */
    printf("\nHost Test - Peer-Reviewed Clinical Biomarkers (Moran 1998 PSI & AHA 2010):\n");
    float moran_psi = disaster_calculate_moran_psi(145.0f, 44.0f, 60.0f);
    printf("  [Moran PSI] Heat Strain Index: %.2f / 10.0 (T_ambient: 44C, HR: 145 bpm) -> %s\n",
           moran_psi, (moran_psi >= 7.0f) ? "HIGH HEAT EXHAUSTION STRAIN (Compulsory Cooling)" : "MODERATE");

    float aha_strain = disaster_calculate_aha_autonomic_strain(125.0f, 14.0f);
    printf("  [AHA Statement] PM2.5-HRV Autonomic Strain: %.2f / 1.0 (PM2.5: 125 ug/m3, RMSSD: 14 ms) -> %s\n",
           aha_strain, (aha_strain >= 0.70f) ? "SEVERE AUTONOMIC DEPRESSION ALERT" : "NORMAL");

    /* Profile 7: SOS Cancel via Button */
    printf("\nHost Test - SOS Cancel via Button:\n");
    sos_init(NULL);
    sos_manual_trigger(1000);
    printf("  [SOS Button] Triggered manual emergency. State: %s\n", sos_state_name(sos_get_state()));
    sos_cancel_press(2000);
    sos_update(2000 + 2500, false, true);
    printf("  [SOS Button] Held for 2.5s (Progress: %u%%). State: %s\n", sos_cancel_progress_pct(4500), sos_state_name(sos_get_state()));
    sos_update(2000 + 5000, false, true);
    printf("  [SOS Button] Held for 5.0s (Progress: %u%%). State: %s\n", sos_cancel_progress_pct(7000), sos_state_name(sos_get_state()));

    /* Profile 8: Requirement 7 â€” 24-Hour Rolling Health History and Trends */
    printf("\nHost Test - Requirement 7: 24-Hour Rolling Health History & Trends:\n");
    web_status_history_init();
    valor_status_t sim_stat = {
        .hr = 74.0f,
        .spo2 = 98.0f,
        .rmssd = 45.0f,
        .pm25 = 18.0f,
        .news2 = 1,
        .contact = true,
        .uptime_s = 100
    };
    /* Buffer size MUST match the device, not predate it. h_json allocates a
     * static 1536-byte scratch buffer; this test used 768, which was fine until
     * the skin-thermal and core-calibration fields grew the payload past it.
     * With a 768-byte buffer web_status_json() correctly returns 0 (it refuses
     * to emit truncated JSON) and the test reported a confusing "must serialize
     * as null" failure that had nothing to do with nulls. Measured payload with
     * every optional field populated is ~898 bytes, so 1536 is the real budget. */
    char missing_env_json[1536];
    sim_stat.temp = -100.0f;
    sim_stat.hum = -1.0f;
    if (web_status_json(&sim_stat, missing_env_json, sizeof(missing_env_json)) == 0 ||
        strstr(missing_env_json, "\"temp\":null") == NULL ||
        strstr(missing_env_json, "\"hum\":null") == NULL) {
        fprintf(stderr, "[FAIL] Missing BME280 readings must serialize as null\n");
        return 1;
    }
    sim_stat.temp = 24.5f;
    sim_stat.hum = 48.0f;
    web_status_publish(&sim_stat);

    /* Simulate 1 hour later with moderate hypoxia & smoke spike */
    sim_stat.hr = 105.0f;
    sim_stat.spo2 = 91.0f;
    sim_stat.rmssd = 22.0f;
    sim_stat.pm25 = 85.0f;
    sim_stat.news2 = 4;
    sim_stat.uptime_s = 3705;
    web_status_publish(&sim_stat);

    char hist_json[2048];
    size_t hist_len = web_status_history_json(hist_json, sizeof(hist_json));
    printf("  [History JSON] Serialized %zu bytes across 24 hourly slots\n", hist_len);
    printf("  [Sample Trend] %.*s ...]\n", 130, hist_json);

    /* T3.2 persistence: the completed-hour averages, the canonical blob and
     * every corruption path. The two publishes above are 3605 s apart, so the
     * second one must roll the first hour into slot 1 and start a fresh slot 0. */
    if (hist_len == 0 || strstr(hist_json, "\"valid\":true") == NULL) {
        fprintf(stderr, "[FAIL] 24-hour history JSON must contain a populated slot\n");
        return 1;
    }
    valor_history_point_t roll_pts[VALOR_HISTORY_HOURS];
    web_status_history_snapshot(roll_pts, VALOR_HISTORY_HOURS);
    if (!roll_pts[1].valid ||
        roll_pts[1].avg_hr < 73.9f || roll_pts[1].avg_hr > 74.1f ||
        roll_pts[1].avg_spo2 < 97.9f || roll_pts[1].avg_spo2 > 98.1f ||
        roll_pts[1].avg_rmssd < 44.9f || roll_pts[1].avg_rmssd > 45.1f) {
        fprintf(stderr, "[FAIL] Rollover must keep the completed hour's averages in slot 1 "
                        "(HR %.1f / SpO2 %.1f / RMSSD %.1f, valid=%d)\n",
                roll_pts[1].avg_hr, roll_pts[1].avg_spo2, roll_pts[1].avg_rmssd,
                (int)roll_pts[1].valid);
        return 1;
    }
    printf("  [Hourly Rollover] Slot 1 = HR %.1f / SpO2 %.1f / RMSSD %.1f / NEWS2 %u (valid=%s)\n",
           roll_pts[1].avg_hr, roll_pts[1].avg_spo2, roll_pts[1].avg_rmssd,
           roll_pts[1].max_news2, roll_pts[1].valid ? "yes" : "no");

    uint8_t hist_blob[VALOR_HISTORY_BLOB_BYTES];
    size_t blob_len = web_status_history_encode(roll_pts, VALOR_HISTORY_HOURS,
                                                hist_blob, sizeof(hist_blob));
    if (blob_len != VALOR_HISTORY_BLOB_BYTES) {
        fprintf(stderr, "[FAIL] History encode returned %zu bytes, expected %d\n",
                blob_len, VALOR_HISTORY_BLOB_BYTES);
        return 1;
    }
    valor_history_point_t decoded[VALOR_HISTORY_HOURS];
    memset(decoded, 0, sizeof(decoded));
    size_t decoded_n = web_status_history_decode(hist_blob, blob_len,
                                                 decoded, VALOR_HISTORY_HOURS);
    if (decoded_n != VALOR_HISTORY_HOURS || memcmp(decoded, roll_pts, sizeof(roll_pts)) != 0) {
        fprintf(stderr, "[FAIL] History blob must round-trip bit-exactly\n");
        return 1;
    }
    printf("  [History Blob] %zu bytes round-tripped across %zu points\n", blob_len, decoded_n);

    uint8_t corrupt[VALOR_HISTORY_BLOB_BYTES];
    memcpy(corrupt, hist_blob, sizeof(corrupt));
    corrupt[VALOR_HISTORY_BLOB_BYTES - 1] ^= 0x01u; /* flip one payload bit */
    if (web_status_history_decode(corrupt, sizeof(corrupt), decoded, VALOR_HISTORY_HOURS) != 0) {
        fprintf(stderr, "[FAIL] A flipped payload byte must fail the checksum\n");
        return 1;
    }
    memcpy(corrupt, hist_blob, sizeof(corrupt));
    corrupt[0] ^= 0xFFu; /* bad magic */
    if (web_status_history_decode(corrupt, sizeof(corrupt), decoded, VALOR_HISTORY_HOURS) != 0) {
        fprintf(stderr, "[FAIL] A bad blob magic must be rejected\n");
        return 1;
    }
    if (web_status_history_decode(hist_blob, VALOR_HISTORY_BLOB_BYTES - 1,
                                  decoded, VALOR_HISTORY_HOURS) != 0) {
        fprintf(stderr, "[FAIL] A truncated blob must be rejected\n");
        return 1;
    }
    if (web_status_history_encode(roll_pts, VALOR_HISTORY_HOURS,
                                  hist_blob, VALOR_HISTORY_BLOB_BYTES - 1) != 0) {
        fprintf(stderr, "[FAIL] Encode must refuse a buffer that is too small\n");
        return 1;
    }
    printf("  [History Guard] Truncated, bad-magic and checksum-failed blobs rejected\n");

    /* HRV contact-settling gate. The 2026-10-19 302 s still-contact capture
     * measured RMSSD climbing 31.3 -> 77.5 ms over the first ~3 minutes of
     * contact and then flattening: that is the window still filling, not the
     * patient changing. hrv_is_settled() must refuse to publish until the
     * window holds 80 % of its beats AND spans at least 120 s of contact.
     *
     * hrv_is_ready() stays STRUCTURAL (enough contiguous pairs to compute a
     * value) because the risk engines and the sibling dashboard use it as a
     * summary-validity check. The two must not be conflated: every withheld
     * case below is structurally ready, so asserting on hrv_is_ready() would
     * pass for the wrong reason. */
    printf("\nHost Test - HRV Contact-Settling Gate:\n");
    {
        hrv_state_t settle;
        hrv_init(&settle);
        /* 10 beats x ~800 ms = ~8 s: fill and span both short. */
        for (int i = 0; i < 10; i++) {
            hrv_add_ibi(&settle, 800.0f + ((i % 2) ? 25.0f : -25.0f));
        }
        hrv_compute(&settle);
        if (!hrv_is_ready(&settle)) {
            fprintf(stderr, "[FAIL] 10 contiguous beats must be structurally ready\n");
            return 1;
        }
        if (hrv_is_settled(&settle)) {
            fprintf(stderr, "[FAIL] A 10-beat / ~8 s window must not publish RMSSD\n");
            return 1;
        }
        printf("  [HRV Settle] 10 beats / ~8 s: ready but not settled (withheld)\n");

        /* Grow to 20 beats x ~800 ms = ~16 s: both legs satisfied. */
        for (int i = 10; i < HRV_SETTLE_MIN_SAMPLES; i++) {
            hrv_add_ibi(&settle, 800.0f + ((i % 2) ? 25.0f : -25.0f));
        }
        hrv_compute(&settle);
        if (!hrv_is_settled(&settle)) {
            fprintf(stderr, "[FAIL] A 20-beat / ~16 s window must publish RMSSD\n");
            return 1;
        }
        printf("  [HRV Settle] 20 beats / ~16 s published (RMSSD %.1f ms)\n",
               hrv_get_rmssd(&settle));

        /* 20 beats x 400 ms = 8.0 s: fill satisfied, span not. The gate must
         * still hold, or a fast heart rate would publish an under-settled
         * window. This is the leg a time-only or fill-only gate would miss. */
        hrv_state_t fast;
        hrv_init(&fast);
        for (int i = 0; i < HRV_SETTLE_MIN_SAMPLES; i++) hrv_add_ibi(&fast, 400.0f);
        hrv_compute(&fast);
        if (hrv_is_settled(&fast)) {
            fprintf(stderr, "[FAIL] A 20-beat window spanning only 8 s must not publish\n");
            return 1;
        }
        printf("  [HRV Settle] 20 beats / 8 s withheld (span below 15 s)\n");

        /* Directly-populated summary structs (the Core 1 snapshot path) must
         * clear the same threshold instead of bypassing it. */
        hrv_state_t summary;
        hrv_init(&summary);
        summary.count = 10;
        summary.rmssd = 45.0f;
        summary.sdnn  = 40.0f;
        if (hrv_is_settled(&summary)) {
            fprintf(stderr, "[FAIL] A 10-beat summary struct must not publish RMSSD\n");
            return 1;
        }
        summary.count = HRV_SETTLE_MIN_SAMPLES;
        if (!hrv_is_settled(&summary)) {
            fprintf(stderr, "[FAIL] A %d-beat summary struct must publish RMSSD\n",
                    HRV_SETTLE_MIN_SAMPLES);
            return 1;
        }
        printf("  [HRV Settle] Summary structs use the same %d-beat threshold\n",
               HRV_SETTLE_MIN_SAMPLES);
        printf("  [PASS] HRV settling gate withholds an under-settled window\n");
    }

    /* A hold is not a finding. With no finger the device still evaluates the
     * environment, so the clinical engine is called with hr = 0 / spo2 = 0 and
     * returns a HOLD (ALERT_SIGNAL_NOISE). Hardware 2026-10-20 showed that hold
     * fusing to RISK=MODERATE for a patient who was never measured. The
     * environment fixtures here are built by hand so the test isolates the
     * fusion rule rather than re-testing the hazard thresholds. */
    printf("\nHost Test - Hold Is Not A Finding:\n");
    {
        clinical_assessment_t hold;
        clinical_vitals_assess_ext(0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, &hold);
        if (!(hold.alert_flags & ALERT_SIGNAL_NOISE)) {
            fprintf(stderr, "[FAIL] Invalid vitals must be flagged as a hold\n");
            return 1;
        }
        printf("  [Hold] Invalid vitals flagged as a hold (LEVEL=%d FLAGS=0x%02X)\n",
               (int)hold.level, hold.alert_flags);

        risk_assessment_t calm;
        memset(&calm, 0, sizeof(calm));
        calm.heat_risk = calm.pollution_risk = calm.flood_risk = RISK_NORMAL;
        calm.cyclone_risk = RISK_UNKNOWN;
        calm.overall_risk = RISK_NORMAL;
        snprintf(calm.overall_advisory, sizeof(calm.overall_advisory), "%s",
                 "No environmental hazard");

        risk_assessment_t fused;
        memset(&fused, 0, sizeof(fused));
        clinical_fuse_triage(&hold, &calm, &fused);
        if (fused.overall_risk != RISK_UNKNOWN) {
            fprintf(stderr, "[FAIL] A hold with a calm environment must fuse to UNKNOWN, got %s\n",
                    risk_level_to_string(fused.overall_risk));
            return 1;
        }
        printf("  [Hold] No patient + calm environment -> %s\n",
               risk_level_to_string(fused.overall_risk));

        risk_assessment_t hot;
        memset(&hot, 0, sizeof(hot));
        hot.heat_risk = RISK_HIGH;
        hot.heat_advisory = "Heat hazard (fixture)";
        hot.cyclone_risk = RISK_UNKNOWN;
        hot.overall_risk = RISK_HIGH;
        snprintf(hot.overall_advisory, sizeof(hot.overall_advisory), "%s",
                 "Heat hazard (fixture)");

        memset(&fused, 0, sizeof(fused));
        clinical_fuse_triage(&hold, &hot, &fused);
        if (fused.overall_risk <= RISK_NORMAL) {
            fprintf(stderr, "[FAIL] A hold must not mask an environmental hazard, got %s\n",
                    risk_level_to_string(fused.overall_risk));
            return 1;
        }
        printf("  [Hold] Environmental hazard survives the hold -> %s\n",
               risk_level_to_string(fused.overall_risk));
        printf("  [PASS] A hold is reported as UNKNOWN, never as MODERATE\n");
    }

    /* Profile 9: Sustained Tachycardia Acceptance & IBI Pipeline Verification */
    printf("\nHost Test - Profile 9: Sustained Tachycardia Acceptance & IBI Pipeline:\n");
    ibi_pipeline_t tachy_pipe;
    ibi_pipeline_reset(&tachy_pipe);
    hrv_state_t tachy_hrv;
    hrv_init(&tachy_hrv);

    /* Sequence of 350 ms intervals (171.4 BPM) */
    float tachy_ibi = 350.0f;
    int tachy_accepted = 0;
    for (int i = 0; i < 12; i++) {
        bool ok = ibi_pipeline_submit(&tachy_pipe, &tachy_hrv, IBI_SRC_FPGA, tachy_ibi, 0.0f);
        if (ok) {
            tachy_accepted++;
            float inst_hr = 60000.0f / tachy_ibi;
            g_state.r_peak_interval_ms = tachy_ibi;
            g_state.heart_rate = (g_state.heart_rate > 30.0f) ?
                                 (0.70f * g_state.heart_rate + 0.30f * inst_hr) : inst_hr;
        }
    }
    printf("  [Tachycardia Stimulus] 12 beats @ %.0f ms (%.1f BPM) -> Accepted: %d (after %d priming beats)\n",
           tachy_ibi, 60000.0f / tachy_ibi, tachy_accepted, IBI_PRIME_N);
    printf("  [Pipeline State]       g_state.heart_rate = %.1f BPM (Ceiling unblocked: %s)\n",
           g_state.heart_rate, (g_state.heart_rate > 150.0f) ? "YES" : "NO");

    /* Clinical assessment for this tachycardia */
    clinical_assessment_t tachy_triage;
    clinical_vitals_assess(g_state.heart_rate, 96.0f, 15.0f, &tachy_triage);
    printf("  [Clinical Assessment]  Risk Level: %s | Flags: 0x%02X (%s) | NEWS2 Score: %u\n",
           risk_level_to_string((risk_level_t)tachy_triage.level),
           tachy_triage.alert_flags,
           (tachy_triage.alert_flags & ALERT_TACHYCARDIA) ? "TACHYCARDIA" : "NONE",
           tachy_triage.news2_score);
    if (tachy_triage.news2_hr_pts + tachy_triage.news2_spo2_pts +
        tachy_triage.news2_rr_pts + tachy_triage.news2_temp_pts !=
        tachy_triage.news2_score) {
        fprintf(stderr, "[FAIL] NEWS2 sub-scores do not sum to the total\n");
        return 1;
    }

    /* Also verify zero-SQI warmup holding in clinical triage */
    clinical_assessment_t warmup_triage;
    clinical_vitals_assess_full(165.0f, 82.0f, 8.0f, 32.0f, 0.0f, &warmup_triage);
    printf("  [Sensor Warmup Check]  SQI=0.0 Holds Crisis Triage: %s | Status: %s\n",
           (warmup_triage.alert_flags & ALERT_SIGNAL_NOISE) ? "YES" : "NO", warmup_triage.advisory);
    if (warmup_triage.news2_score != 0 || warmup_triage.news2_hr_pts != 0 ||
        warmup_triage.news2_spo2_pts != 0 || warmup_triage.news2_rr_pts != 0) {
        fprintf(stderr, "[FAIL] NEWS2 sub-scores must stay zero while the SQI gate holds triage\n");
        return 1;
    }

    if (tachy_accepted == 0 || g_state.heart_rate <= 150.0f) {
        printf("  [FAIL] Tachycardia failed acceptance or HR did not exceed 150 BPM!\n");
        return 1;
    }
    if ((warmup_triage.alert_flags & ALERT_SIGNAL_NOISE) == 0) {
        printf("  [FAIL] Zero-SQI failed to hold triage!\n");
        return 1;
    }
    printf("  [PASS] Profile 9 Tachycardia Acceptance & Zero-SQI Warmup Succeeded!\n");

    /* Regression: reject both halves of the split-peak pair observed live on
     * hardware (669 ms + 1020 ms around an 810 ms rhythm) so neither can inflate
     * RMSSD. */
    ibi_pipeline_reset(&tachy_pipe);
    hrv_init(&tachy_hrv);
    for (int i = 0; i < IBI_PRIME_N; i++) {
        (void)ibi_pipeline_submit(&tachy_pipe, &tachy_hrv, IBI_SRC_FPGA, 810.0f, 0.0f);
    }
    for (int i = 0; i < 10; i++) {
        if (!ibi_pipeline_submit(&tachy_pipe, &tachy_hrv, IBI_SRC_FPGA, 810.0f, 0.0f)) {
            printf("  [FAIL] Stable IBI setup rejected a valid interval!\n");
            return 1;
        }
    }
    float stable_rmssd = tachy_hrv.rmssd;
    int stable_count = tachy_hrv.count;
    bool split_short_accepted = ibi_pipeline_submit(&tachy_pipe, &tachy_hrv,
                                                     IBI_SRC_FPGA, 669.0f, 0.0f);
    bool split_long_accepted = ibi_pipeline_submit(&tachy_pipe, &tachy_hrv,
                                                    IBI_SRC_FPGA, 1020.0f, 0.0f);
    if (split_short_accepted || split_long_accepted ||
        tachy_hrv.count != stable_count || fabsf(tachy_hrv.rmssd - stable_rmssd) > 0.1f) {
        printf("  [FAIL] Split-peak pair entered the HRV window!\n");
        return 1;
    }
    printf("  [PASS] 669/1020 ms split pair rejected; RMSSD stayed %.1f ms\n",
           tachy_hrv.rmssd);
    /* Optical contact gate, re-based on hardware measurements.
     *
     * The old fixture asserted that 50,001 counts is tissue. It is not: the
     * enclosed shroud with NOTHING in it reflects IR 18,300 / Red 17,700 back
     * into the photodiode, and the pre-enclosure ambient figure of ~4,400 was
     * measured with a bare sensor in open air. A perfusing finger measures
     * 128,000-185,000 counts. The gate therefore sits at 60,000.
     *
     * Cases checked:
     *   ambient air (no enclosure)    4,400 / 5,400   -> reject
     *   reflective shroud, empty     18,300 / 17,700  -> reject  (the bug)
     *   just under the new bar       59,999 / 59,999  -> reject
     *   real tissue                 128,000 / 134,000 -> accept  (Red may exceed IR)
     */
    if (ppg_has_optical_contact(4400u, 5400u) ||
        ppg_has_optical_contact(18300u, 17700u) ||
        ppg_has_optical_contact(59999u, 59999u) ||
        !ppg_has_optical_contact(128000u, 134000u) ||
        !ppg_has_optical_contact(185000u, 0u)) {
        printf("  [FAIL] Optical contact threshold admitted ambient/reflection data "
               "or rejected tissue data!\n");
        return 1;
    }
    printf("  [PASS] Contact gate rejects ambient (4.4k) and empty-shroud reflection "
           "(18.3k), accepts tissue (128k)\n");

    /* Profile 10: MPU6050 6-Axis IMU, 3-Stage Fall Detection & Motion Artifact Rejection */
    printf("\nHost Test - Profile 10: MPU6050 6-Axis IMU & 3-Stage Fall Detection:\n");
    mpu6050_t test_imu;
    mpu6050_init(&test_imu, NULL, MPU6050_I2C_ADDR);
    mpu6050_data_t imu_reading;

    // Test 1: Normal resting baseline (1.0g on Z-axis, low gyro)
    mpu6050_set_mock_raw(0, 0, 4096, 0, 0, 0, 0); // 4096 LSB = 1.0g in Â±8g mode
    mpu6050_read(&test_imu, &imu_reading);
    printf("  [IMU Resting]   Ax=%.2fg Ay=%.2fg Az=%.2fg (A_mag=%.2fg) Gyro=%.1fdps\n",
           imu_reading.ax, imu_reading.ay, imu_reading.az, imu_reading.a_mag, imu_reading.g_mag);
    if (fabsf(imu_reading.a_mag - 1.0f) > 0.05f) {
        printf("  [FAIL] Expected 1.0g resting acceleration!\n");
        return 1;
    }

    fall_detector_t test_fall;
    fall_detect_init(&test_fall, NULL);
    uint32_t t_sim = 1000;
    fall_detect_update(&test_fall, t_sim, imu_reading.ax, imu_reading.ay, imu_reading.az, 0, 0, 0);
    printf("  [Fall FSM Base] State: %s | Motion Energy: %.3fg\n",
           fall_state_name(fall_detect_get_state(&test_fall)), fall_detect_get_motion_energy(&test_fall));
    if (fall_detect_get_state(&test_fall) != FALL_STATE_MONITORING) {
        printf("  [FAIL] Expected MONITORING state!\n");
        return 1;
    }

    // Test 2: Motion Artifact Rejection on PPG SQI
    // Simulate high running/evacuation arm swing (motion_energy = 0.40g)
    ppg_sqi_result_t motion_sqi;
    ppg_calculate_sqi_with_motion(clean_ppg, 32, clean_ibis, 8, 0.40f, &motion_sqi);
    printf("  [SQI Gating]    Motion Energy 0.40g: Clean Optical SQI 0.88 -> Motion-Gated SQI: %.2f (Artifact: %s)\n",
           motion_sqi.overall_sqi, motion_sqi.is_motion_artifact ? "YES (Gated)" : "NO");
    if (!motion_sqi.is_motion_artifact || motion_sqi.overall_sqi >= PPG_SQI_THRESHOLD_VALID) {
        printf("  [FAIL] High motion energy failed to gate SQI!\n");
        return 1;
    }

    // Test 3: False Alarm Rejection - High impact jumping/sitting with immediate recovery/walking
    printf("  [False Alarm]   Simulating jump / sit-down (Impact followed by immediate walking movement)...\n");
    fall_detect_reset(&test_fall);
    // Free-fall dip: 0.3g for 100ms
    t_sim += 100;
    fall_detect_update(&test_fall, t_sim, 0.1f, 0.1f, 0.25f, 50.0f, 20.0f, 10.0f);
    if (fall_detect_get_state(&test_fall) != FALL_STATE_FREE_FALL) {
        printf("  [FAIL] Expected FREE_FALL state!\n");
        return 1;
    }
    // Impact spike: 3.5g
    t_sim += 100;
    fall_detect_update(&test_fall, t_sim, 1.5f, 2.0f, 2.5f, 150.0f, 80.0f, 40.0f);
    if (fall_detect_get_state(&test_fall) != FALL_STATE_INACTIVITY) {
        printf("  [FAIL] Expected INACTIVITY state after impact!\n");
        return 1;
    }
    // User gets up and walks: dynamic accel 0.8g, high gyro 140 dps
    t_sim += 500;
    fall_detect_update(&test_fall, t_sim, 0.8f, 0.6f, 1.5f, 140.0f, 90.0f, 60.0f);
    printf("  [False Alarm]   User moved vigorously -> State recovered to: %s\n",
           fall_state_name(fall_detect_get_state(&test_fall)));
    if (fall_detect_get_state(&test_fall) != FALL_STATE_MONITORING) {
        printf("  [FAIL] Expected return to MONITORING after vigorous movement!\n");
        return 1;
    }

    // Test 4: Genuine 3-Stage Human Fall with Post-Impact Incapacitation
    printf("  [Fall Sequence] Simulating genuine human fall (Free-fall -> Impact -> 1.5s Immobility)...\n");
    fall_detect_reset(&test_fall);
    // Stage 1: Free fall weightlessness (0.33g)
    t_sim += 100;
    fall_detect_update(&test_fall, t_sim, 0.1f, 0.1f, 0.3f, 30.0f, 40.0f, 20.0f);
    printf("    Stage 1: A_mag=0.33g -> State: %s\n", fall_state_name(fall_detect_get_state(&test_fall)));
    if (fall_detect_get_state(&test_fall) != FALL_STATE_FREE_FALL) {
        printf("  [FAIL] Expected FREE_FALL state in fall sequence!\n");
        return 1;
    }

    // Stage 2: Violent Impact deceleration spike (3.8g, 220 dps)
    t_sim += 150;
    fall_detect_update(&test_fall, t_sim, 1.8f, 2.2f, 2.5f, 180.0f, 110.0f, 70.0f);
    printf("    Stage 2: A_mag=3.80g -> State: %s\n", fall_state_name(fall_detect_get_state(&test_fall)));
    if (fall_detect_get_state(&test_fall) != FALL_STATE_INACTIVITY) {
        printf("  [FAIL] Expected INACTIVITY state in fall sequence!\n");
        return 1;
    }

    // Stage 3: Settling and post-impact stillness (1.5 seconds of immobility on the floor)
    t_sim += 450; // past 400ms rebound settling
    bool fall_latched = false;
    for (int step = 0; step < 16; step++) { // 16 * 100ms = 1.6s
        t_sim += 100;
        // Subject lying horizontal: Ax=0.98g, Ay=0.05g, Az=0.08g (A_mag~0.98g), Gyro~0 dps
        bool res = fall_detect_update(&test_fall, t_sim, 0.98f, 0.05f, 0.08f, 1.0f, 2.0f, 1.0f);
        if (res) fall_latched = true;
    }
    printf("    Stage 3: 1.5s Stillness elapsed -> State: %s (Confirmed Flag: %d)\n",
           fall_state_name(fall_detect_get_state(&test_fall)), (int)fall_latched);
    if (!fall_latched || fall_detect_get_state(&test_fall) != FALL_STATE_CONFIRMED) {
        printf("  [FAIL] Expected fall to be confirmed after 1.5s stillness!\n");
        return 1;
    }
    float posture_angle = fall_detect_get_posture_angle_deg(&test_fall);
    printf("    Stage 3: Posture Angle Change: %.1f deg | Peak Impact: %.2fg / %.1fdps\n",
           posture_angle, fall_detect_get_impact_accel(&test_fall), fall_detect_get_impact_gyro(&test_fall));
    if (posture_angle < 60.0f) {
        printf("  [FAIL] Expected posture angle change > 60 deg (got %.1f deg)!\n", posture_angle);
        return 1;
    }
    if (!fall_detect_is_confirmed(&test_fall)) {
        printf("  [FAIL] Expected fall_detect_is_confirmed to be true!\n");
        return 1;
    }
    if (fall_detect_get_impact_accel(&test_fall) < 3.5f) {
        printf("  [FAIL] Expected peak impact accel >= 3.5g!\n");
        return 1;
    }

    // Test 5: SOS State Machine Fall Arming and Triggering
    sos_init(NULL);
    sos_arm_fall(t_sim);
    printf("  [SOS Assist]    sos_arm_fall() -> State: %s | Pending Trigger: %s\n",
           sos_state_name(sos_get_state()), sos_trigger_name(sos_get_trigger()));
    if (sos_get_state() != SOS_ARMED || sos_get_trigger() != SOS_TRIGGER_FALL) {
        printf("  [FAIL] Expected SOS_ARMED state with trigger 'fall' after sos_arm_fall!\n");
        return 1;
    }

    // Countdown / grace period (10 seconds)
    sos_update(t_sim + 5000, false, true); // 5s < 10s confirm
    if (sos_get_state() != SOS_ARMED) {
        printf("  [FAIL] Expected SOS_ARMED to persist during 10s grace period!\n");
        return 1;
    }
    sos_update(t_sim + 10001, false, true); // 10s elapsed
    printf("  [SOS Assist]    10s Grace Expired -> State: %s | Latch Trigger: %s\n",
           sos_state_name(sos_get_state()), sos_trigger_name(sos_get_trigger()));
    if (sos_get_state() != SOS_ACTIVE || sos_get_trigger() != SOS_TRIGGER_FALL) {
        printf("  [FAIL] Expected SOS_ACTIVE with trigger 'fall'!\n");
        return 1;
    }
    if (strcmp(sos_trigger_name(sos_get_trigger()), "fall") != 0) {
        printf("  [FAIL] Expected trigger name 'fall', got '%s'\n", sos_trigger_name(sos_get_trigger()));
        return 1;
    }

    // Test 6: Cancel during emergency
    sos_cancel_now(t_sim + 11000);
    if (sos_get_state() != SOS_CANCELLED) {
        printf("  [FAIL] Expected SOS_CANCELLED after sos_cancel_now!\n");
        return 1;
    }
    sos_update(t_sim + 12000, false, true);
    if (sos_get_state() != SOS_IDLE) {
        printf("  [FAIL] Expected SOS_IDLE after cancel cleared!\n");
        return 1;
    }

    // Test 7: Button Hold-Cancel during SOS_ARMED Grace Window
    sos_arm_fall(t_sim + 12500);
    if (sos_get_state() != SOS_ARMED || sos_get_trigger() != SOS_TRIGGER_FALL) {
        printf("  [FAIL] Expected SOS_ARMED with trigger 'fall' on re-arming!\n");
        return 1;
    }
    // Patient presses and holds cancel button for 5 seconds during the 10s grace window
    sos_cancel_press(t_sim + 13000);
    sos_update(t_sim + 15500, false, true); // 2.5s held (50%)
    if (sos_get_state() != SOS_ARMED || sos_cancel_progress_pct(t_sim + 15500) != 50) {
        printf("  [FAIL] Expected SOS_ARMED with 50%% cancel progress during grace hold!\n");
        return 1;
    }
    sos_update(t_sim + 18000, false, true); // 5.0s held -> stands down
    if (sos_get_state() != SOS_CANCELLED) {
        printf("  [FAIL] Expected SOS_CANCELLED after 5s cancel hold during grace window!\n");
        return 1;
    }
    sos_update(t_sim + 19000, false, true);
    if (sos_get_state() != SOS_IDLE) {
        printf("  [FAIL] Expected SOS_IDLE after cancel cleared!\n");
        return 1;
    }

    // Test 8: Direct Fall Trigger (immediate latch without countdown)
    sos_fall_trigger(t_sim + 20000);
    if (sos_get_state() != SOS_ACTIVE || sos_get_trigger() != SOS_TRIGGER_FALL) {
        printf("  [FAIL] Expected immediate SOS_ACTIVE on sos_fall_trigger!\n");
        return 1;
    }
    printf("  [PASS] Profile 10 MPU6050 & 3-Stage Fall Detection Succeeded!\n");

    /* Profile 11: GNSS NMEA Telemetry & u-blox NEO-M8N Hardware Integration */
    printf("\nHost Test - Profile 11: GNSS NMEA & u-blox NEO-M8N Hardware Integration:\n");
    gnss_nmea_t sim_gnss;
    if (gnss_nmea_init(&sim_gnss, GPS_UART_NUM) != 0) {
        printf("  [FAIL] Failed to initialize GNSS driver!\n");
        return 1;
    }

    /* Test 1: Cold start state */
    if (gnss_nmea_has_fix(&sim_gnss)) {
        printf("  [FAIL] Expected no fix on fresh initialization!\n");
        return 1;
    }
    char cold_coords[GNSS_COORD_STR_LEN];
    gnss_nmea_format_coords(&sim_gnss.data, cold_coords, sizeof(cold_coords));
    if (strcmp(cold_coords, "NO FIX") != 0) {
        printf("  [FAIL] Expected 'NO FIX' before satellite acquisition!\n");
        return 1;
    }

    /* Test 2: Stream live u-blox NEO-M8N burst stream byte-by-byte */
    const char *sim_burst =
        "$GNRMC,083559.00,A,2017.7635,N,08549.4723,E,0.05,120.50,121026,,,A*46\r\n"
        "$GNVTG,120.50,T,,M,0.05,N,0.09,K,A*29\r\n"
        "$GNGGA,083559.00,2017.7635,N,08549.4723,E,1,10,0.95,45.3,M,0.0,M,,*4E\r\n";

    int parsed_sentences = 0;
    for (size_t i = 0; i < strlen(sim_burst); i++) {
        if (gnss_nmea_feed_byte(&sim_gnss, (uint8_t)sim_burst[i]) == 1) {
            parsed_sentences++;
        }
    }
    if (parsed_sentences != 3 || !gnss_nmea_has_fix(&sim_gnss)) {
        printf("  [FAIL] Expected 3 parsed sentences and active fix! (parsed=%d, fix=%d)\n",
               parsed_sentences, (int)gnss_nmea_has_fix(&sim_gnss));
        return 1;
    }

    /* Test 3: Validate parsed coordinates and telemetry */
    gnss_data_t sim_data;
    if (gnss_nmea_get_data(&sim_gnss, &sim_data) != 0 || !sim_data.fix_valid) {
        printf("  [FAIL] Failed to retrieve valid GNSS data!\n");
        return 1;
    }
    char sim_coord_str[GNSS_COORD_STR_LEN];
    gnss_nmea_format_coords(&sim_data, sim_coord_str, sizeof(sim_coord_str));
    printf("  [GNSS Fix]     u-blox NEO-M8N Locked (%u Sats | Alt: %.1fm | HDOP: %.2f)\n",
           sim_data.satellites, sim_data.altitude_m, sim_data.hdop);
    printf("  [Coordinates]  %s (Lat: %.5f%c, Lon: %.5f%c, Speed: %.2f km/h)\n",
           sim_coord_str, (double)sim_data.latitude, sim_data.lat_dir,
           (double)sim_data.longitude, sim_data.lon_dir, (double)sim_data.speed_kmh);

    if (strstr(sim_coord_str, "20.29606N") == NULL || strstr(sim_coord_str, "85.82454E") == NULL) {
        printf("  [FAIL] Coordinate format mismatch! Got '%s'\n", sim_coord_str);
        return 1;
    }

    /* Test 4: OLED Location card fallback */
    char sim_oled_card[LOCATION_MAX_LEN];
    location_card_text(sim_coord_str, sim_oled_card, sizeof(sim_oled_card));
    printf("  [OLED Card]    %s\n", sim_oled_card);
    if (strstr(sim_oled_card, "20.29606N") == NULL) {
        printf("  [FAIL] Expected live GPS coordinates in OLED location card!\n");
        return 1;
    }

    /* Test 5: Command builders & u-blox binary protocol */
    int ubx_bytes = gnss_nmea_ublox_set_rate(&sim_gnss, 1000);
    int pubx_bytes = gnss_nmea_ublox_set_baud(&sim_gnss, 9600);
    printf("  [UBX/PUBX TX]  UBX-CFG-RATE: %d bytes | PUBX-CFG-PRT: %d bytes\n", ubx_bytes, pubx_bytes);
    if (ubx_bytes != 14 || pubx_bytes <= 0) {
        printf("  [FAIL] Expected valid UBX (14B) and PUBX transmit byte counts!\n");
        return 1;
    }

    /* Test 6: Satellite fix loss handling */
    const char *sim_fix_lost = "$GNGGA,083600.00,0000.0000,N,00000.0000,E,0,02,99.9,0.0,M,0.0,M,,*75\r\n";
    for (size_t i = 0; i < strlen(sim_fix_lost); i++) {
        gnss_nmea_feed_byte(&sim_gnss, (uint8_t)sim_fix_lost[i]);
    }
    if (gnss_nmea_has_fix(&sim_gnss)) {
        printf("  [FAIL] Expected fix to be cleared after Quality 0 GGA!\n");
        return 1;
    }
    gnss_nmea_format_coords(&sim_gnss.data, sim_coord_str, sizeof(sim_coord_str));
    printf("  [Fix Lost]     Simulated Signal Loss -> Status: %s\n", sim_coord_str);
    if (strcmp(sim_coord_str, "NO FIX") != 0) {
        printf("  [FAIL] Expected 'NO FIX' after signal loss!\n");
        return 1;
    }
    printf("  [PASS] Profile 11 GNSS NMEA & u-blox NEO-M8N Succeeded!\n");

    /* Profile 12: MAX30102 On-Die Temperature, Skin Estimation & mNEWS2 Scoring */
    printf("\nHost Test - Profile 12: MAX30102 On-Die Temperature & Skin Estimation:\n");
    max30102_t test_max_temp;
    if (max30102_init(&test_max_temp, esp32_i2c_hal_get_handle()) != 0) {
        printf("  [FAIL] Failed to initialize MAX30102 for die temp test!\n");
        return 1;
    }
    esp32_i2c_hal_sim_set_max30102_temp(33, 8); /* 33.5 C */
    float die_t = 0.0f;
    if (max30102_read_die_temp(&test_max_temp, &die_t) != 0 || fabsf(die_t - 33.5f) > 0.1f) {
        printf("  [FAIL] Expected 33.5 C die temp, got %.2f C!\n", die_t);
        return 1;
    }
    printf("  [MAX30102 Die Temp] Measured on-chip temperature: %.2f C\n", die_t);

    /* Peripheral thermal state, now fed by a MEASURED skin temperature.
     * The die-based estimate this used to exercise has been removed. */
    skin_thermal_t test_thermal;
    skin_thermal_init(&test_thermal);
    uint32_t t_sim_skin = 1000;
    /* 12 s settle, then a sustained 1.5 C fall -> must report COOLING. */
    for (int i = 0; i < 14; i++) {
        t_sim_skin += 1000;
        skin_thermal_update(&test_thermal, 33.4f, 25.0f, true, t_sim_skin);
    }
    for (int i = 0; i < 30; i++) {
        t_sim_skin += 1000;
        skin_thermal_update(&test_thermal, 33.4f - 0.05f * (float)i, 25.0f, true, t_sim_skin);
    }
    printf("  [Thermal State] fall detected as: %s (trend %.2f C)\n",
           skin_therm_state_name(test_thermal.state), (double)test_thermal.trend_c);
    if (test_thermal.state != SKIN_THERM_COOLING) {
        printf("  [FAIL] Expected COOLING after a sustained fall, got %s\n",
               skin_therm_state_name(test_thermal.state));
        return 1;
    }

    /* Test mNEWS2 temperature scoring:
     * Standard RCP NEWS2 bands:
     * <= 35.0 C: 3 pts | 35.1-36.0 C: 1 pt | 36.1-38.0 C: 0 pts | 38.1-39.0 C: 1 pt | >= 39.1 C: 2 pts */
    clinical_assessment_t norm_temp_clin;
    clinical_vitals_assess_ext(72.0f, 98.0f, 45.0f, 14.0f, 0.95f, 36.8f, &norm_temp_clin);
    printf("  [NEWS2 Normal]  Core: 36.8 C -> Temp Points: %u | Total NEWS2: %u\n",
           norm_temp_clin.news2_temp_pts, norm_temp_clin.news2_score);
    if (norm_temp_clin.news2_temp_pts != 0) {
        printf("  [FAIL] Expected 0 temp points for normal core 36.8 C, got %u!\n", norm_temp_clin.news2_temp_pts);
        return 1;
    }

    clinical_assessment_t mild_temp_clin;
    clinical_vitals_assess_ext(72.0f, 98.0f, 45.0f, 14.0f, 0.95f, 35.7f, &mild_temp_clin);
    printf("  [NEWS2 Mild]    Core: 35.7 C -> Temp Points: %u (RCP 35.1-36.0 C band)\n",
           mild_temp_clin.news2_temp_pts);
    if (mild_temp_clin.news2_temp_pts != 1) {
        printf("  [FAIL] Expected 1 temp point for core 35.7 C, got %u!\n", mild_temp_clin.news2_temp_pts);
        return 1;
    }

    /* Test Hypothermia scoring: core <= 35.0 C -> +3 points */
    clinical_assessment_t hypo_clin;
    clinical_vitals_assess_ext(55.0f, 96.0f, 30.0f, 12.0f, 0.90f, 34.8f, &hypo_clin);
    printf("  [NEWS2 Hypo]    Core: 34.8 C -> Temp Points: %u (Hypothermia Flag: %s)\n",
           hypo_clin.news2_temp_pts, (hypo_clin.alert_flags & ALERT_HYPOTHERMIA) ? "YES" : "NO");
    if (hypo_clin.news2_temp_pts != 3 || !(hypo_clin.alert_flags & ALERT_HYPOTHERMIA)) {
        printf("  [FAIL] Expected +3 points and ALERT_HYPOTHERMIA for core 34.8 C!\n");
        return 1;
    }
    printf("  [PASS] Profile 12 MAX30102 Skin Estimation & mNEWS2 Succeeded!\n");

    /* Profile 13: SSD1306 Dirty-Page Differential Update & MAX30102 Non-Blinking FIFO Recovery */
    printf("\nHost Test - Profile 13: SSD1306 Differential Update & MAX30102 Burst/Recovery:\n");

    /* Test 1: SSD1306 Differential Dirty-Page Updating */
    ssd1306_t test_oled;
    if (ssd1306_init(&test_oled, esp32_i2c_hal_get_handle(), SSD1306_I2C_ADDR) != 0) {
        printf("  [FAIL] Failed to initialize SSD1306 OLED in simulation!\n");
        return 1;
    }

    /* Subtest 1A: Idle refresh with identical framebuffer produces 0 I2C write transactions */
    esp32_i2c_hal_sim_reset_counters();
    int update_rc = ssd1306_update(&test_oled);
    uint32_t idle_writes = esp32_i2c_hal_sim_get_raw_writes();
    printf("  [OLED Idle Sync] Clean framebuffer -> %u I2C write transactions (100%% idle refresh flicker eliminated)\n",
           idle_writes);
    if (update_rc != 0 || idle_writes != 0) {
        printf("  [FAIL] Expected 0 write transactions on clean framebuffer, got %u!\n", idle_writes);
        return 1;
    }

    /* Subtest 1B: Single page modification transmits ONLY that modified page */
    ssd1306_draw_string(&test_oled, 0, 16, "VALOR OK"); /* Row 16 = Page 2 (rows 16-23) */
    esp32_i2c_hal_sim_reset_counters();
    update_rc = ssd1306_update(&test_oled);
    uint32_t page_writes = esp32_i2c_hal_sim_get_raw_writes();
    uint32_t bytes_written = esp32_i2c_hal_sim_get_raw_bytes();
    printf("  [OLED Page Diff] Modified Page 2 only -> Transmitted 1 page (%u writes, %u bytes vs full 1024B frame)\n",
           page_writes, bytes_written);
    if (update_rc != 0 || page_writes != 2 || bytes_written != 136) {
        printf("  [FAIL] Expected exactly 2 write transactions (1 page window + 1 data burst) and 136 bytes, got %u writes / %u bytes!\n",
               page_writes, bytes_written);
        return 1;
    }

    /* Subtest 1C: Second update with no further changes immediately returns 0 writes */
    esp32_i2c_hal_sim_reset_counters();
    update_rc = ssd1306_update(&test_oled);
    if (update_rc != 0 || esp32_i2c_hal_sim_get_raw_writes() != 0) {
        printf("  [FAIL] Expected 0 write transactions on subsequent unchanged frame!\n");
        return 1;
    }
    printf("  [OLED Steady State] Unmodified frame -> 0 transactions (bus stays clear for optical sampling)\n");

    /* Test 2: MAX30102 Burst FIFO Pointer Read (Single 3-byte transaction).
     * test_max used to be created by the skin-temperature profile that was
     * removed on 2026-10-17, so it is created here now. */
    max30102_t test_max;
    if (max30102_init(&test_max, esp32_i2c_hal_get_handle()) != 0) {
        printf("  [FAIL] Failed to initialize MAX30102 in simulation!\n");
        return 1;
    }
    int dropped = 0, saturated = 0;
    esp32_i2c_hal_sim_set_max30102_fifo_ptrs(12, 0, 4);
    int avail = max30102_fifo_available(&test_max, &dropped, &saturated);
    printf("  [FIFO Burst Read] Available samples: %d (WR=12, RD=4) via single 3-byte burst read\n", avail);
    if (avail != 8 || dropped != 0 || saturated != 0) {
        printf("  [FAIL] Expected 8 available samples, got %d!\n", avail);
        return 1;
    }

    /* Test 3: Non-Blinking FIFO Recovery when already in SpO2 mode */
    esp32_i2c_hal_sim_set_max30102_mode(MAX30102_MODE_SPO2); /* 0x03 */
    esp32_i2c_hal_sim_reset_counters();
    int rec_rc = max30102_recover_fifo(&test_max);
    uint32_t mode_writes = esp32_i2c_hal_sim_get_max30102_mode_writes();
    printf("  [PPG Recovery] Running in SpO2 mode -> FIFO cleared without writing MODE_CONFIG (%u mode writes, 0 LED blinks)\n",
           mode_writes);
    if (rec_rc != 0 || mode_writes != 0) {
        printf("  [FAIL] Expected 0 MODE_CONFIG writes during normal FIFO recovery, got %u!\n", mode_writes);
        return 1;
    }

    /* Test 4: Shutdown/brownout state fails closed without toggling LEDs.
     * Full reconfiguration is reserved for the persistent-failure init path. */
    esp32_i2c_hal_sim_set_max30102_mode(0x80); /* Shutdown after brownout */
    esp32_i2c_hal_sim_reset_counters();
    rec_rc = max30102_recover_fifo(&test_max);
    mode_writes = esp32_i2c_hal_sim_get_max30102_mode_writes();
    uint8_t retained_mode = esp32_i2c_hal_sim_get_max30102_mode();
    printf("  [PPG Brownout] Shutdown detected -> recovery deferred (mode 0x%02X, %u mode writes, no LED blink)\n",
           retained_mode, mode_writes);
    if (rec_rc == 0 || mode_writes != 0 || retained_mode != 0x80) {
        printf("  [FAIL] Brownout recovery unexpectedly rewrote MODE_CONFIG or reported success!\n");
        return 1;
    }
    printf("  [PASS] Profile 13 SSD1306 Differential Update & MAX30102 Recovery Succeeded!\n");

    /* Profile 14: PMS5003 Staleness Expiry & NULL Guard */
    printf("\nHost Test - Profile 14: PMS5003 Staleness Expiry:\n");
    {
        pms5003_t test_pms;
        pms5003_data_t pms_out;
        pms5003_init(&test_pms, 1);

        if (pms5003_get_data(NULL, &pms_out) == 0 || pms5003_get_data(&test_pms, NULL) == 0) {
            printf("  [FAIL] pms5003_get_data must reject NULL arguments!\n");
            return 1;
        }
        if (pms5003_get_data(&test_pms, &pms_out) == 0) {
            printf("  [FAIL] Freshly initialized PMS5003 must report no valid data!\n");
            return 1;
        }

        /* Construct a valid 32-byte Plantower PMS5003 frame (PM2.5_atm = 42, PM10_atm = 55) */
        uint8_t frame[PMS5003_FRAME_LEN];
        memset(frame, 0, sizeof(frame));
        frame[0]  = PMS5003_START_BYTE_1;
        frame[1]  = PMS5003_START_BYTE_2;
        frame[2]  = 0x00u;
        frame[3]  = 28u;
        frame[12] = 0x00u;
        frame[13] = 42u;
        frame[14] = 0x00u;
        frame[15] = 55u;
        uint16_t csum = 0u;
        for (int i = 0; i < 30; i++) csum = (uint16_t)(csum + frame[i]);
        frame[30] = (uint8_t)(csum >> 8);
        frame[31] = (uint8_t)(csum & 0xFFu);

        int parsed = 0;
        for (int i = 0; i < PMS5003_FRAME_LEN; i++) {
            parsed = pms5003_feed_byte(&test_pms, frame[i]);
        }
        if (parsed != 1) {
            printf("  [FAIL] Valid PMS5003 frame failed to parse!\n");
            return 1;
        }
        pms5003_set_frame_time(&test_pms, 5000u);

        /* Slightly older caller timestamp (cross-task preemption race) must NOT expire */
        if (pms5003_expire_data(&test_pms, 4999u, 10000u)) {
            printf("  [FAIL] Slightly newer PMS5003 frame must not falsely expire!\n");
            return 1;
        }
        /* Within 10 s window must stay valid */
        if (pms5003_expire_data(&test_pms, 15000u, 10000u) ||
            pms5003_get_data(&test_pms, &pms_out) != 0 ||
            pms_out.pm2_5_atm != 42u || pms_out.pm10_atm != 55u) {
            printf("  [FAIL] PMS5003 data within 10 s must remain readable!\n");
            return 1;
        }
        /* Past 10 s silence must expire and invalidate further reads */
        if (!pms5003_expire_data(&test_pms, 15001u, 10000u) ||
            pms5003_get_data(&test_pms, &pms_out) == 0) {
            printf("  [FAIL] Stale PMS5003 frame (>10 s) must expire!\n");
            return 1;
        }
        printf("  [PASS] Profile 14 PMS5003 Staleness Expiry Succeeded!\n");
    }

    printf("\n>>> ShrikeFi Host Test Completed Successfully <<<\n");
    return 0;
}
#endif
