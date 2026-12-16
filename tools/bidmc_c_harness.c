/*
 * bidmc_c_harness.c — Host C Harness for Real-Waveform BIDMC Validation
 *
 * Consumes:
 *   argv[1]: path to 100 Hz raw IR signal file (one uint32_t per line, representing
 *            scaled optical IR ADC readings in MAX30102 range ~100,000 +/- AC)
 *   argv[2]: path to RTL beat output file from tools/tb_bidmc_ppg_replay.v
 *            ("<sample_idx> <ibi_cycles>" per line, 10 cycles = 1 sample = 10 ms)
 *   argv[3]: path to output per-window CSV (10 s stride, 30 s lookback after settle)
 *
 * Runs VALOR's actual embedded C DSP modules:
 *   - hrv_analysis.c (causal median reference + ratio gate + hrv_add_ibi/hrv_compute)
 *   - ppg_sqi.c (Karlen/Elgendi SQI over 100-sample IR window + recent IBIs)
 *   - ppg_respiratory_rate.c (RSA FM + AM autocorrelation + hysteresis tracker)
 *   - ppg_baseline_rr.c (100 Hz -> 5 Hz baseline DC respiratory modulation)
 */

#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "hrv_analysis.h"
#include "ppg_baseline_rr.h"
#include "ppg_respiratory_rate.h"
#include "ppg_sqi.h"

#define MAX_SAMPLES   65536
#define MAX_BEATS     4096
#define SQI_RAW_WIN   100
#define RR_IBI_WIN    60

#define IBI_MIN_MS    285.0f   /* ~210 BPM ceiling */
#define IBI_MAX_MS    2000.0f  /* 30 BPM floor */
#define IBI_RATIO_LO  0.75f
#define IBI_RATIO_HI  1.30f

static uint32_t g_ir[MAX_SAMPLES];
static int      g_beat_idx[MAX_BEATS];
static float    g_beat_ibi_ms[MAX_BEATS];

int main(int argc, char **argv) {
    if (argc < 4) {
        fprintf(stderr, "Usage: %s <ir_u32.txt> <rtl_beats.txt> <out_windows.csv>\n", argv[0]);
        return 1;
    }

    FILE *f_ir = fopen(argv[1], "r");
    if (!f_ir) {
        fprintf(stderr, "Failed to open IR file: %s\n", argv[1]);
        return 1;
    }
    int n_samp = 0;
    unsigned long v = 0;
    while (n_samp < MAX_SAMPLES && fscanf(f_ir, "%lu", &v) == 1) {
        g_ir[n_samp++] = (uint32_t)v;
    }
    fclose(f_ir);

    FILE *f_bt = fopen(argv[2], "r");
    if (!f_bt) {
        fprintf(stderr, "Failed to open beat file: %s\n", argv[2]);
        return 1;
    }
    int n_beats = 0;
    int sidx = 0;
    unsigned long cyc = 0;
    while (n_beats < MAX_BEATS && fscanf(f_bt, "%d %lu", &sidx, &cyc) == 2) {
        g_beat_idx[n_beats]    = sidx;
        /* 10 clk ticks = 1 sample = 10.0 ms -> 1.0 ms per clk tick */
        g_beat_ibi_ms[n_beats] = (float)cyc;
        n_beats++;
    }
    fclose(f_bt);

    FILE *f_out = fopen(argv[3], "w");
    if (!f_out) {
        fprintf(stderr, "Failed to open output CSV: %s\n", argv[3]);
        return 1;
    }
    fprintf(f_out, "time_s,hr_bpm,rmssd_ms,sdnn_ms,sqi,rr_rsa_bpm,rr_rsa_rel,rr_base_bpm,rr_base_rel,rr_fused_bpm,rr_fused_rel,hrv_settled\n");

    hrv_state_t hrv;
    hrv_init(&hrv);
    hrv_median_t med;
    hrv_median_init(&med);
    ppg_baseline_rr_t base_rr;
    ppg_baseline_rr_init(&base_rr);
    ppg_rr_tracker_t rr_trk;
    ppg_rr_tracker_init(&rr_trk);

    float rr_ibis[RR_IBI_WIN];
    float rr_amps[RR_IBI_WIN];
    int   rr_cnt = 0;

    int accepted = 0;
    int rejected = 0;
    int bt_ptr   = 0;

    for (int i = 0; i < n_samp; i++) {
        ppg_baseline_rr_add(&base_rr, (float)g_ir[i]);

        while (bt_ptr < n_beats && g_beat_idx[bt_ptr] <= i) {
            float ibi = g_beat_ibi_ms[bt_ptr];
            float ref = hrv_median_value(&med);
            bool plausible = (ibi >= IBI_MIN_MS && ibi <= IBI_MAX_MS);
            if (plausible) {
                hrv_median_push(&med, ibi);
            }
            bool ok = plausible;
            if (ok && ref > 0.0f) {
                float ratio = ibi / ref;
                if (ratio < IBI_RATIO_LO || ratio > IBI_RATIO_HI) {
                    ok = false;
                }
            }

            if (ok) {
                hrv_add_ibi(&hrv, ibi);
                hrv_compute(&hrv);
                accepted++;

                /* Peak-to-trough amplitude around the beat for AM-RR */
                int lo = (i >= 40) ? (i - 40) : 0;
                uint32_t mn = g_ir[lo], mx = g_ir[lo];
                for (int k = lo + 1; k <= i; k++) {
                    if (g_ir[k] < mn) mn = g_ir[k];
                    if (g_ir[k] > mx) mx = g_ir[k];
                }
                float amp = (float)(mx - mn);
                if (rr_cnt < RR_IBI_WIN) {
                    rr_ibis[rr_cnt] = ibi;
                    rr_amps[rr_cnt] = amp;
                    rr_cnt++;
                } else {
                    memmove(&rr_ibis[0], &rr_ibis[1], (size_t)(RR_IBI_WIN - 1) * sizeof(float));
                    memmove(&rr_amps[0], &rr_amps[1], (size_t)(RR_IBI_WIN - 1) * sizeof(float));
                    rr_ibis[RR_IBI_WIN - 1] = ibi;
                    rr_amps[RR_IBI_WIN - 1] = amp;
                }
            } else {
                hrv_break_sequence(&hrv);
                rejected++;
            }
            bt_ptr++;
        }

        /* Emit every 5 seconds once >= 20 s elapsed */
        if (i >= 2000 && (i % 500) == 0) {
            ppg_sqi_result_t sqi_res;
            int sqi_n_ibi = (rr_cnt > 15) ? 15 : rr_cnt;
            ppg_calculate_sqi(&g_ir[i - SQI_RAW_WIN], SQI_RAW_WIN,
                              (sqi_n_ibi > 0) ? &rr_ibis[rr_cnt - sqi_n_ibi] : NULL,
                              (size_t)sqi_n_ibi, &sqi_res);

            ppg_respiratory_result_t rsa_res;
            memset(&rsa_res, 0, sizeof(rsa_res));
            if (rr_cnt >= 10) {
                ppg_estimate_respiratory_rate(rr_ibis, rr_amps, (size_t)rr_cnt, &rsa_res);
                ppg_rr_tracker_update(&rr_trk, &rsa_res);
            }

            float base_bpm = 0.0f, base_conf = 0.0f;
            bool base_rel = ppg_baseline_rr_estimate(&base_rr, &base_bpm, &base_conf);

            float fused_bpm = 0.0f;
            bool  fused_rel = false;
            if (rsa_res.is_reliable) {
                fused_bpm = rsa_res.respiratory_rate_bpm;
                fused_rel = true;
            } else if (base_rel) {
                fused_bpm = base_bpm;
                fused_rel = true;
            }

            fprintf(f_out, "%.1f,%.2f,%.2f,%.2f,%.3f,%.2f,%d,%.2f,%d,%.2f,%d,%d\n",
                    (double)i / 100.0,
                    (double)hrv_get_mean_hr(&hrv),
                    (double)hrv_get_rmssd(&hrv),
                    (double)hrv_get_sdnn(&hrv),
                    (double)sqi_res.overall_sqi,
                    (double)rsa_res.respiratory_rate_bpm,
                    rsa_res.is_reliable ? 1 : 0,
                    (double)base_bpm,
                    base_rel ? 1 : 0,
                    (double)fused_bpm,
                    fused_rel ? 1 : 0,
                    hrv_is_settled(&hrv) ? 1 : 0);
        }
    }

    fclose(f_out);
    printf("SUMMARY_JSON:{\"samples\":%d,\"raw_beats\":%d,\"accepted\":%d,\"rejected\":%d,"
           "\"mean_hr\":%.2f,\"rmssd\":%.2f,\"sdnn\":%.2f,\"settled\":%d}\n",
           n_samp, n_beats, accepted, rejected,
           (double)hrv_get_mean_hr(&hrv),
           (double)hrv_get_rmssd(&hrv),
           (double)hrv_get_sdnn(&hrv),
           hrv_is_settled(&hrv) ? 1 : 0);
    return 0;
}
