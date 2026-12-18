/**
 * @file shrikefi_dashboard.c
 * @brief Standalone Native Windows Graphical Dashboard (GUI) for ShrikeFi / VALOR (Vital and Atmospheric Logic for Offline Rescue)
 * 
 * SIH26181: VALOR — FPGA-Accelerated Edge Health Companion & Disaster Triage System
 * 
 * Features:
 *  - High-precision 60 FPS double-buffered GDI rendering (0% flicker)
 *  - DUAL MODE OPERATION:
 *      1. LIVE HARDWARE MODE: Connects to real physical ESP32-S3 over USB UART (COM port)
 *         and displays actual live optical PPG, real HR, real SpO2, real Temp, Humidity, and PM2.5.
 *      2. INTERACTIVE CLINICAL SIMULATION: Evaluates 6 extreme disaster & medical profiles.
 *  - Real-time animated medical Photoplethysmogram (PPG) oscilloscope with cardiac grid
 *  - Live digital displays for HR, SpO2, HRV (RMSSD), derived RR (Charlton 2018), and SQI (Karlen 2012)
 *  - Environmental telemetry: Temp, Humidity, and EPA/Barkjohn-Corrected PM2.5
 *  - Peer-reviewed clinical indices: Moran's Physiological Strain Index (PSI) & AHA PM2.5 Autonomic Strain
 *  - Royal College of Physicians mNEWS2 Clinical Triage scoring with automated alert banner
 *  - INT8 Micro-Engine TinyML 3-Axis Risk Gauges (Heat, Pollution, Flood) on the shared 6->24->16->3 engine
 *  - Interactive Scenario Switcher buttons (6 clinical/disaster profiles)
 */

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <windowsx.h>
#include <commctrl.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "clinical_vitals_engine.h"
#include "disaster_risk_engine.h"
#include "nn_risk_model.h"
#include "nn_risk_model_int8.h"
#include "pm25_correction.h"
#include "ppg_sqi.h"
#include "ppg_respiratory_rate.h"
#include "hrv_analysis.h"
#include "spo2_engine.h"

/* TextOutA with the length measured from the string itself.
 *
 * Every call in this file used to pass a hand-counted character count. Several
 * were wrong, and a wrong count does not fail to compile - it draws the wrong
 * number of glyphs, so stray characters from neighbouring rodata appear on
 * screen. Examples found and fixed by measuring rather than counting:
 *
 *   "Live MAX30100 Optical"        passed as 22, actually 21  (1 garbage glyph)
 *   "Red/IR Ratio R: 0.62"         passed as 24, actually 22  (2 garbage glyphs)
 *   "Comfort Zone: 40-60%"         passed as 25, actually 20  (5 garbage glyphs)
 */
#define TEXTOUT(hdc, x, y, s) TextOutA((hdc), (x), (y), (s), (int)strlen(s))

/* Window Dimensions */
#define WINDOW_WIDTH  1260
#define WINDOW_HEIGHT 820

/* -------------------------------------------------------------------------- */
/* Layout grid                                                                 */
/* -------------------------------------------------------------------------- */
/* One source of truth for spacing. Before this existed the margins were 18 on
 * the left and 20 on the right, and gutters were 12 inside row 1 but 10
 * everywhere else, so nothing quite lined up. Every card position below is
 * derived from these four numbers rather than typed in by hand. */
#define UI_MARGIN     20                       /* page margin, both sides */
#define UI_GUTTER     12                       /* gap between cards and rows */
#define UI_HEADER_H   60                       /* top header band */
#define UI_FOOTER_H   34                       /* bottom status band */
#define UI_CARD_PAD   16                       /* inner padding of a card */
#define UI_RAIL_W     3                        /* status rail on a card's left edge */
#define UI_CONTENT_W  (WINDOW_WIDTH - 2 * UI_MARGIN)

/* -------------------------------------------------------------------------- */
/* Premium Dark Theme Color Palette (Modern Medical / Cyberpunk Aesthetic)    */
/* -------------------------------------------------------------------------- */
/* Only three page-level surfaces, deliberately close together. The previous
 * palette drifted across five near-black values (0x081018, 0x000810, 0x001008,
 * 0x080818, 0x080810), which reads as muddy rather than deep. */
#define COL_BG              RGB(9, 12, 20)        /* Page background */
#define COL_BG_GRAD_TOP     RGB(11, 15, 25)
#define COL_BG_GRAD_BOT     RGB(7, 10, 17)
#define COL_CARD_BG         RGB(17, 22, 34)       /* Card surface */
#define COL_CARD_BG_HI      RGB(24, 31, 46)       /* Inset / raised surface */
#define COL_CARD_BORDER     RGB(38, 48, 68)       /* Card border */
#define COL_CARD_EDGE_HI    RGB(58, 72, 98)       /* 1px top highlight */
#define COL_HEADER_BG       RGB(11, 15, 25)       /* Top header */
#define COL_FOOTER_BG       RGB(11, 15, 25)       /* Bottom status band */
#define COL_TEXT_MAIN       RGB(238, 244, 255)    /* Bright white */
#define COL_TEXT_MUTED      RGB(150, 163, 188)    /* Soft gray - 6.9:1 on card */
#define COL_GREEN           RGB(46, 180, 90)      /* Normal status green */
#define COL_GREEN_BRT       RGB(0, 235, 160)      /* Glowing neon green */
#define COL_AMBER           RGB(255, 176, 48)     /* Warning amber */
#define COL_RED             RGB(255, 96, 96)      /* Alarm red */
#define COL_CYAN            RGB(56, 200, 235)     /* Accent cyan */
#define COL_PURPLE          RGB(178, 132, 245)    /* AI accent purple */
#define COL_PINK            RGB(255, 92, 168)     /* Secondary accent pink */
#define COL_BLUE            RGB(64, 140, 255)     /* Secondary accent blue */
#define COL_GRID            RGB(28, 46, 58)       /* Oscilloscope grid */
#define COL_GRID_SUB        RGB(18, 32, 42)       /* Oscilloscope sub-grid */
#define COL_SCOPE_BG        RGB(9, 14, 20)        /* Oscilloscope screen */
#define COL_SCOPE_EDGE      RGB(24, 40, 34)       /* Oscilloscope screen border */

/* Control IDs */
#define IDC_BTN_SCENARIO_1  101
#define IDC_BTN_SCENARIO_2  102
#define IDC_BTN_SCENARIO_3  103
#define IDC_BTN_SCENARIO_4  104
#define IDC_BTN_SCENARIO_5  105
#define IDC_BTN_SCENARIO_6  106
#define IDC_BTN_PAUSE       107
#define IDC_BTN_CONNECT     108
#define IDC_EDIT_COM        109

/* Simulation Profile Definition */
typedef struct {
    const char *name;
    const char *description;
    float target_hr;
    float target_spo2;
    float target_rmssd;
    float target_rr;
    float target_temp;
    float target_humidity;
    float target_pm25;
    float target_sqi;
    int is_motion;
} scenario_profile_t;

static const scenario_profile_t g_scenarios[6] = {
    {
        "Normal Baseline",
        "Stable resting physiology; optimal air quality; room temperature.",
        72.0f, 98.5f, 38.0f, 15.0f, 24.5f, 48.0f, 12.0f, 0.96f, 0
    },
    {
        "Heat Wave & Dehydration",
        "Hyperthermic strain (43.5 C); compensatory tachycardia; high heat index.",
        138.0f, 96.0f, 12.0f, 24.0f, 43.5f, 65.0f, 45.0f, 0.94f, 0
    },
    {
        "Severe Smog / PM2.5 Crisis",
        "Industrial smoke/wildfire; acute PM2.5 surge; autonomic depression.",
        108.0f, 92.5f, 14.0f, 22.0f, 29.0f, 82.0f, 340.0f, 0.91f, 0
    },
    {
        "Flash Flood / Hypothermia",
        "Cold water submersion (11 C); bradycardia; hypoventilation cold shock.",
        42.0f, 93.0f, 65.0f, 9.0f, 11.2f, 98.0f, 8.0f, 0.90f, 0
    },
    {
        "Cardiopulmonary ICU Emergency",
        "Acute respiratory decompensation / sepsis; severe hypoxia (83%); tachypnea.",
        146.0f, 83.0f, 7.0f, 32.0f, 38.8f, 50.0f, 20.0f, 0.88f, 0
    },
    {
        "Motion Artifact / Noise Test",
        "Evacuation sprint; optical sensor displacement; Karlen SQI artifact rejection.",
        95.0f, 96.0f, 25.0f, 18.0f, 26.0f, 55.0f, 25.0f, 0.32f, 1
    }
};

/* Oscilloscope Buffer */
#define OSC_POINTS 600
static float s_osc_buffer[OSC_POINTS];
static int   s_osc_head = 0;
static float s_cardiac_phase = 0.0f;

/* System State */
typedef struct {
    // Current live values
    float hr;
    float spo2;
    float rmssd;
    float sdnn;
    float derived_rr;
    float sqi;
    float temp_c;
    float humidity_pct;
    float pm25_raw;
    float pm25_calibrated;
    char  pm25_conf[12];    /* confidence code of the published estimate */
    float moran_psi;
    float aha_autonomic_strain;
    
    // Live Hardware Detection Flags
    int is_finger_present;
    int has_live_ppg_stream;
    uint32_t last_packet_time_ms;
    uint32_t raw_ir_min;
    uint32_t raw_ir_max;
    
    // mNEWS2 Triage
    uint32_t news2_score;
    risk_level_t news2_level;
    char news2_advisory[128];
    int alert_flags;
    unsigned news2_hr_pts;
    unsigned news2_spo2_pts;
    unsigned news2_rr_pts;
    unsigned news2_temp_pts;
    
    // TinyML INT8 Inference
    float heat_risk_pct;
    float pollution_risk_pct;
    float flood_risk_pct;
    risk_level_t overall_ai_risk;
    int ai_valid;

    // Authoritative Device [TRIAGE] Metadata
    int has_device_triage;
    char nn_source[12];
    float nn_latency_us;
    int fpga_wdt_ok;
    risk_level_t device_overall_risk;
    
    // UI State
    int active_scenario;
    int is_paused;
    int is_serial_connected;
    HANDLE h_serial_port;
    HANDLE h_serial_thread;
    volatile LONG stop_serial_thread;
    char com_port_str[16];
    char status_bar_text[128];
    uint32_t frame_count;
    float pulse_anim;
} dashboard_state_t;

static dashboard_state_t g_state;
static CRITICAL_SECTION g_state_cs;
static HWND g_hwnd_main = NULL;
static HWND g_hwnd_edit_com = NULL;
static HWND g_hwnd_btn_connect = NULL;
static HWND g_hwnd_btn_pause = NULL;
static HWND g_hwnd_scenario_btns[6];

/* Fonts */
static HFONT g_font_header = NULL;     /* App title - 24pt bold */
static HFONT g_font_title = NULL;      /* Section titles - 18pt bold */
static HFONT g_font_large_val = NULL;  /* Primary vitals - 46pt bold */
static HFONT g_font_med_val = NULL;    /* Secondary vitals - 32pt bold */
static HFONT g_font_label = NULL;      /* Card labels - 14pt semibold */
static HFONT g_font_small = NULL;      /* Footnotes - 12pt normal */
static HFONT g_font_tiny = NULL;       /* Tiny captions - 10pt normal */
static HFONT g_font_value_small = NULL; /* Value sub-labels - 11pt bold */

/* NOTE: the NOAA Steadman heat index used to be computed here purely to be
 * displayed. It was removed because the Rothfusz regression is only valid inside
 * its fitted domain: on the simulated heat-wave profile (46.5 C / 68 % RH) it
 * returned 106 C, and clamping it to the top of the published table (58 C) just
 * replaced a wrong number with a pinned one that invited the question "why
 * exactly 58?". The rule engine still uses the real heat index for CTSI in
 * disaster_risk_engine.c, where it is compared against thresholds and cannot be
 * displayed out of context. */

/* -------------------------------------------------------------------------- */
/* High-Speed Robust Line-Buffered Serial Reader Thread                       */
/* -------------------------------------------------------------------------- */

/* The device publishes the raw PMS5003 value (PMRAW) and the confidence code
 * of the published PM2.5 estimate (PMCONF) as trailing fields of the
 * telemetry frame. They are parsed by searching for the key instead of by
 * extending the sscanf format, so a frame that carries other trailing fields
 * - now or later - still parses. Returns 1 if either field was found. */
static int parse_pm_extras(const char *line, float *raw, char *conf, size_t conf_cap) {
    const char *p;
    int found = 0;

    if (raw) *raw = -1.0f;
    if (conf && conf_cap > 0) conf[0] = '\0';

    p = strstr(line, "PMRAW=");
    if (p && raw && sscanf(p, "PMRAW=%f", raw) == 1) found = 1;
    p = strstr(line, "PMCONF=");
    if (p && conf && conf_cap > 0 && sscanf(p, "PMCONF=%11[^,\r\n ]", conf) == 1) found = 1;
    return found;
}

static risk_level_t parse_risk_level_str(const char *s) {
    if (!s) return RISK_UNKNOWN;
    if (strcmp(s, "CRITICAL") == 0) return RISK_CRITICAL;
    if (strcmp(s, "HIGH") == 0)     return RISK_HIGH;
    if (strcmp(s, "MODERATE") == 0) return RISK_MODERATE;
    if (strcmp(s, "NORMAL") == 0)   return RISK_NORMAL;
    return RISK_UNKNOWN;
}

/* Parse authoritative [TRIAGE] telemetry emitted by the ESP32-S3 so the native
 * desktop GUI renders the exact on-device NEWS2/TinyML/NPU verdicts instead of
 * overwriting them with divergent local PC recomputation. */
static int parse_triage_line(const char *line, dashboard_state_t *st) {
    if (!line || !st || strncmp(line, "[TRIAGE] ", 9) != 0) return 0;

    unsigned uval = 0;
    float fval = 0.0f;
    char tok[16];
    const char *p;

    p = strstr(line, "NEWS2=");
    if (p && sscanf(p, "NEWS2=%u", &uval) == 1) st->news2_score = uval;

    p = strstr(line, "LEVEL=");
    if (p && sscanf(p, "LEVEL=%u", &uval) == 1 && uval <= (unsigned)RISK_CRITICAL) {
        st->news2_level = (risk_level_t)uval;
    }

    p = strstr(line, "FLAGS=0x");
    if (p && sscanf(p, "FLAGS=0x%x", &uval) == 1) st->alert_flags = (int)uval;

    p = strstr(line, "RISK=");
    if (p && sscanf(p, "RISK=%15[^,\r\n ]", tok) == 1) {
        st->device_overall_risk = parse_risk_level_str(tok);
        st->overall_ai_risk = st->device_overall_risk;
    }

    p = strstr(line, "NNHEAT=");
    if (p && sscanf(p, "NNHEAT=%f", &fval) == 1) {
        st->heat_risk_pct = (fval < 0.0f) ? -1.0f : (fval * 100.0f);
    }
    p = strstr(line, "NNPOLL=");
    if (p && sscanf(p, "NNPOLL=%f", &fval) == 1) {
        st->pollution_risk_pct = (fval < 0.0f) ? -1.0f : (fval * 100.0f);
    }
    p = strstr(line, "NNFLOOD=");
    if (p && sscanf(p, "NNFLOOD=%f", &fval) == 1) {
        st->flood_risk_pct = (fval < 0.0f) ? -1.0f : (fval * 100.0f);
    }

    p = strstr(line, "PSI=");
    if (p && sscanf(p, "PSI=%f", &fval) == 1) st->moran_psi = fval;

    p = strstr(line, "AHA=");
    if (p && sscanf(p, "AHA=%f", &fval) == 1) st->aha_autonomic_strain = fval;

    p = strstr(line, "HRPTS=");
    if (p && sscanf(p, "HRPTS=%u", &uval) == 1) st->news2_hr_pts = uval;
    p = strstr(line, "SPO2PTS=");
    if (p && sscanf(p, "SPO2PTS=%u", &uval) == 1) st->news2_spo2_pts = uval;
    p = strstr(line, "RRPTS=");
    if (p && sscanf(p, "RRPTS=%u", &uval) == 1) st->news2_rr_pts = uval;
    p = strstr(line, "TEMPPTS=");
    if (p && sscanf(p, "TEMPPTS=%u", &uval) == 1) st->news2_temp_pts = uval;

    p = strstr(line, "AIVALID=");
    if (p && sscanf(p, "AIVALID=%u", &uval) == 1) {
        st->ai_valid = (uval != 0u) ? 1 : 0;
    }

    p = strstr(line, "NNSRC=");
    if (p) {
        if (sscanf(p, "NNSRC=%11[^,\r\n ]", st->nn_source) != 1) {
            st->nn_source[0] = '\0';
        }
    }

    p = strstr(line, "NNUS=");
    if (p && sscanf(p, "NNUS=%f", &fval) == 1) st->nn_latency_us = fval;

    p = strstr(line, "WDTOK=");
    if (p && sscanf(p, "WDTOK=%u", &uval) == 1) {
        st->fpga_wdt_ok = (uval != 0u) ? 1 : 0;
    }

    if (st->alert_flags & ALERT_SIGNAL_NOISE) {
        snprintf(st->news2_advisory, sizeof(st->news2_advisory),
                 "Device signal hold (FLAGS=0x%02X): waiting for steady contact / clean PPG.",
                 (unsigned)st->alert_flags);
    } else {
        snprintf(st->news2_advisory, sizeof(st->news2_advisory),
                 "Authoritative device triage: %s (NEWS2=%u | NPU=%s %.0fus | WDT=%s).",
                 risk_level_to_string(st->device_overall_risk),
                 (unsigned)st->news2_score,
                 st->nn_source[0] ? st->nn_source : "NONE",
                 (double)st->nn_latency_us,
                 st->fpga_wdt_ok ? "OK" : "OFF");
    }

    st->has_device_triage = 1;
    st->last_packet_time_ms = GetTickCount();
    return 1;
}

/* Apply the PM2.5 fields of a telemetry frame.
 *
 * The device owns the correction: it publishes PM25 (the estimate) and PMRAW
 * (the uncorrected PMS5003 value behind it) plus PMCONF (the confidence code).
 * This process does not re-derive the number - it renders the device's. A
 * negative PM25 means "no reading" and stays negative here, so the cards show
 * "not assessed" instead of a clean atmosphere. */
static void apply_pm_telemetry(const char *line, float published) {
    float raw_pm = -1.0f;
    if (parse_pm_extras(line, &raw_pm, g_state.pm25_conf, sizeof(g_state.pm25_conf))) {
        g_state.pm25_raw       = raw_pm;
        g_state.pm25_calibrated = (published >= 0.0f) ? published : -1.0f;
    } else {
        /* Older firmware: PM25 is the only PM2.5 field on the wire. */
        g_state.pm25_raw        = published;
        g_state.pm25_calibrated = published;
    }
}

static DWORD WINAPI SerialReaderThread(LPVOID lpParam) {
    HANDLE h_port = (HANDLE)lpParam;
    char chunk[256];
    char line_buf[512];
    int line_len = 0;
    DWORD bytesRead;
    
    while (InterlockedCompareExchange(&g_state.stop_serial_thread, 0, 0) == 0 &&
           h_port != INVALID_HANDLE_VALUE) {
        if (ReadFile(h_port, chunk, sizeof(chunk) - 1, &bytesRead, NULL) && bytesRead > 0) {
            for (DWORD i = 0; i < bytesRead; i++) {
                char c = chunk[i];
                if (c == '\n' || c == '\r') {
                    if (line_len > 0) {
                        line_buf[line_len] = '\0';
                        
                        float r_hr = 0.0f, r_spo2 = 0.0f, r_rmssd = 0.0f;
                        float r_temp = 0.0f, r_hum = 0.0f, r_pm = -1.0f;
                        float r_rr = 0.0f, r_sqi = 0.95f;
                        int parsed = 0;
                        unsigned long r_ir = 0;
                        
                        EnterCriticalSection(&g_state_cs);
                        // Packet 0: Authoritative [TRIAGE] verdict from ESP32-S3
                        if (strncmp(line_buf, "[TRIAGE] ", 9) == 0) {
                            (void)parse_triage_line(line_buf, &g_state);
                        }
                        // Packet 1: [TELEMETRY] HR=...
                        else if ((parsed = sscanf(line_buf, "[TELEMETRY] HR=%f,SPO2=%f,RMSSD=%f,TEMP=%f,HUM=%f,PM25=%f,RR=%f,SQI=%f",
                                   &r_hr, &r_spo2, &r_rmssd, &r_temp, &r_hum, &r_pm, &r_rr, &r_sqi)) >= 6) {
                            if (r_hr > 20.0f) g_state.hr = r_hr;
                            if (r_spo2 > 50.0f) g_state.spo2 = r_spo2;
                            if (r_rmssd > 0.0f) g_state.rmssd = r_rmssd;
                            g_state.temp_c = r_temp;
                            g_state.humidity_pct = r_hum;
                            apply_pm_telemetry(line_buf, r_pm);
                            if (parsed >= 8) {
                                g_state.derived_rr = r_rr;
                                g_state.sqi = r_sqi;
                            } else {
                                g_state.sqi = 0.95f;
                            }
                            g_state.is_finger_present = 1;
                            g_state.last_packet_time_ms = GetTickCount();
                        }
                        // Packet 2: [TELEMETRY] NO_FINGER...
                        else if (sscanf(line_buf, "[TELEMETRY] NO_FINGER,TEMP=%f,HUM=%f,PM25=%f",
                                        &r_temp, &r_hum, &r_pm) == 3) {
                            g_state.temp_c = r_temp;
                            g_state.humidity_pct = r_hum;
                            apply_pm_telemetry(line_buf, r_pm);
                            g_state.is_finger_present = 0;
                            g_state.has_device_triage = 0;
                            g_state.ai_valid = 0;
                            g_state.heat_risk_pct = -1.0f;
                            g_state.pollution_risk_pct = -1.0f;
                            g_state.flood_risk_pct = -1.0f;
                            g_state.last_packet_time_ms = GetTickCount();
                        }
                        // Packet 2b: [TELEMETRY] ACQUIRING... - finger IS present
                        // and vitals are live, the HRV window simply has not
                        // filled yet. Parse RR/SQI when present and clear stale AI scores.
                        else if ((parsed = sscanf(line_buf, "[TELEMETRY] ACQUIRING,HR=%f,SPO2=%f,RMSSD=%f,TEMP=%f,HUM=%f,PM25=%f,RR=%f,SQI=%f",
                                        &r_hr, &r_spo2, &r_rmssd, &r_temp, &r_hum, &r_pm, &r_rr, &r_sqi)) >= 6) {
                            if (r_hr > 20.0f) g_state.hr = r_hr;
                            if (r_spo2 > 50.0f) g_state.spo2 = r_spo2;
                            if (r_rmssd > 0.0f) g_state.rmssd = r_rmssd;
                            g_state.temp_c = r_temp;
                            g_state.humidity_pct = r_hum;
                            apply_pm_telemetry(line_buf, r_pm);
                            if (parsed >= 8) {
                                g_state.derived_rr = r_rr;
                                g_state.sqi = r_sqi;
                            } else {
                                g_state.sqi = 0.60f;   /* older firmware without RR/SQI */
                            }
                            g_state.is_finger_present = 1;
                            g_state.has_device_triage = 0;
                            g_state.ai_valid = 0;
                            g_state.heat_risk_pct = -1.0f;
                            g_state.pollution_risk_pct = -1.0f;
                            g_state.flood_risk_pct = -1.0f;
                            g_state.last_packet_time_ms = GetTickCount();
                        }
                        // Packet 3: Real Optical Waveform Sample: [PPG] %lu
                        else if (sscanf(line_buf, "[PPG] %lu", &r_ir) == 1 ||
                                 strstr(line_buf, "Raw: IR=") != NULL) {
                            char *p = strstr(line_buf, "IR=");
                            if (p) r_ir = strtoul(p + 3, NULL, 10);
                            
                            if (r_ir > 1500) {
                                g_state.has_live_ppg_stream = 1;
                                g_state.is_finger_present = 1;
                                
                                if (r_ir < g_state.raw_ir_min || g_state.raw_ir_min == 0) g_state.raw_ir_min = r_ir;
                                if (r_ir > g_state.raw_ir_max) g_state.raw_ir_max = r_ir;
                                
                                float span = (float)(g_state.raw_ir_max - g_state.raw_ir_min);
                                if (span < 50.0f) span = 50.0f;
                                float norm = (float)(r_ir - g_state.raw_ir_min) / span;
                                if (norm < 0.0f) norm = 0.0f;
                                if (norm > 1.0f) norm = 1.0f;
                                
                                s_osc_buffer[s_osc_head] = norm;
                                s_osc_head = (s_osc_head + 1) % OSC_POINTS;
                                
                                // Auto-adaptive baseline tracker
                                g_state.raw_ir_min += 1;
                                if (g_state.raw_ir_max > 1) g_state.raw_ir_max -= 1;
                            }
                        }
                        // Packet 4: Standard ESP-IDF log format
                        else if (strstr(line_buf, "[ShrikeFi] HR:") != NULL) {
                            char *phr = strstr(line_buf, "HR:");
                            char *prm = strstr(line_buf, "RMSSD:");
                            char *pt = strstr(line_buf, "Temp:");
                            char *ppm = strstr(line_buf, "PM2.5:");
                            if (phr && prm && pt && ppm) {
                                sscanf(phr, "HR: %f", &r_hr);
                                sscanf(prm, "RMSSD: %f", &r_rmssd);
                                sscanf(pt, "Temp: %f", &r_temp);
                                sscanf(ppm, "PM2.5: %f", &r_pm);
                                if (r_hr > 20.0f) {
                                    g_state.hr = r_hr;
                                    g_state.is_finger_present = 1;
                                }
                                if (r_rmssd > 0.0f) g_state.rmssd = r_rmssd;
                                g_state.temp_c = r_temp;
                                g_state.pm25_raw = r_pm;
                                g_state.last_packet_time_ms = GetTickCount();
                            }
                        }
                        LeaveCriticalSection(&g_state_cs);
                        line_len = 0;
                    }
                } else if (line_len < (int)sizeof(line_buf) - 2) {
                    line_buf[line_len++] = c;
                }
            }
        }
        Sleep(10);
    }
    return 0;
}

static void ConnectSerialPort(const char *port_name) {
    char full_path[32];
    snprintf(full_path, sizeof(full_path), "\\\\.\\%s", port_name);
    
    HANDLE h_port = CreateFileA(
        full_path, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL
    );
    
    if (h_port == INVALID_HANDLE_VALUE) {
        EnterCriticalSection(&g_state_cs);
        snprintf(g_state.status_bar_text, sizeof(g_state.status_bar_text),
                 "Could not open %s (device unplugged or busy). Reverting to Simulation Mode.", port_name);
        LeaveCriticalSection(&g_state_cs);
        return;
    }
    
    DCB dcbSerialParams = {0};
    dcbSerialParams.DCBlength = sizeof(dcbSerialParams);
    if (GetCommState(h_port, &dcbSerialParams)) {
        dcbSerialParams.BaudRate = CBR_115200;
        dcbSerialParams.ByteSize = 8;
        dcbSerialParams.StopBits = ONESTOPBIT;
        dcbSerialParams.Parity   = NOPARITY;
        SetCommState(h_port, &dcbSerialParams);
    }
    
    COMMTIMEOUTS timeouts = {0};
    timeouts.ReadIntervalTimeout = 20;
    timeouts.ReadTotalTimeoutConstant = 20;
    SetCommTimeouts(h_port, &timeouts);
    
    EnterCriticalSection(&g_state_cs);
    g_state.h_serial_port = h_port;
    InterlockedExchange(&g_state.stop_serial_thread, 0);
    g_state.has_live_ppg_stream = 0;
    g_state.has_device_triage = 0;
    g_state.ai_valid = 0;
    g_state.nn_source[0] = '\0';
    g_state.nn_latency_us = 0.0f;
    g_state.fpga_wdt_ok = 0;
    g_state.device_overall_risk = RISK_UNKNOWN;
    g_state.raw_ir_min = 0;
    g_state.raw_ir_max = 0;
    g_state.last_packet_time_ms = GetTickCount();
    g_state.is_serial_connected = 1;
    strncpy(g_state.com_port_str, port_name, sizeof(g_state.com_port_str) - 1);
    /* strncpy does not terminate when it truncates. These structs are
     * zero-initialised statics so it happened to work, but it stops working the
     * moment the field is written twice with a longer value. */
    g_state.com_port_str[sizeof(g_state.com_port_str) - 1] = '\0';
    snprintf(g_state.status_bar_text, sizeof(g_state.status_bar_text),
             "ONLINE: Streaming LIVE physical sensor data from %s @ 115200 baud.", port_name);
    g_state.h_serial_thread = CreateThread(NULL, 0, SerialReaderThread, (LPVOID)h_port, 0, NULL);
    LeaveCriticalSection(&g_state_cs);
    SetWindowTextA(g_hwnd_btn_connect, "Disconnect");
}

static void DisconnectSerialPort(void) {
    HANDLE h_thread = NULL;
    HANDLE h_port = INVALID_HANDLE_VALUE;
    int was_connected = 0;

    EnterCriticalSection(&g_state_cs);
    was_connected = g_state.is_serial_connected;
    if (was_connected) {
        InterlockedExchange(&g_state.stop_serial_thread, 1);
        h_thread = g_state.h_serial_thread;
        g_state.h_serial_thread = NULL;
        h_port = g_state.h_serial_port;
        g_state.h_serial_port = INVALID_HANDLE_VALUE;
    }
    LeaveCriticalSection(&g_state_cs);

    if (was_connected) {
        /* Join reader thread OUTSIDE g_state_cs to prevent deadlock. */
        if (h_thread) {
            WaitForSingleObject(h_thread, 500);
            CloseHandle(h_thread);
        }
        if (h_port != INVALID_HANDLE_VALUE) {
            CloseHandle(h_port);
        }
        EnterCriticalSection(&g_state_cs);
        g_state.is_serial_connected = 0;
        g_state.has_live_ppg_stream = 0;
        g_state.has_device_triage = 0;
        g_state.nn_source[0] = '\0';
        g_state.nn_latency_us = 0.0f;
        g_state.fpga_wdt_ok = 0;
        g_state.device_overall_risk = RISK_UNKNOWN;
        snprintf(g_state.status_bar_text, sizeof(g_state.status_bar_text),
                 "Hardware disconnected. Reverted to interactive clinical simulation.");
        LeaveCriticalSection(&g_state_cs);
        SetWindowTextA(g_hwnd_btn_connect, "Connect COM");
    }
}

/* -------------------------------------------------------------------------- */
/* Real-Time Simulation & Live Hardware AI/Clinical Assessment Engine         */
/* -------------------------------------------------------------------------- */
static void UpdateTelemetryStep(void) {
    EnterCriticalSection(&g_state_cs);
    if (g_state.is_paused) {
        LeaveCriticalSection(&g_state_cs);
        return;
    }
    
    const scenario_profile_t *target = &g_scenarios[g_state.active_scenario];
    
    /* If NOT connected to hardware, drive vitals using scenario target */
    if (!g_state.is_serial_connected) {
        float rate = 0.08f;
        g_state.hr += (target->target_hr - g_state.hr) * rate;
        g_state.spo2 += (target->target_spo2 - g_state.spo2) * rate;
        g_state.rmssd += (target->target_rmssd - g_state.rmssd) * rate;
        g_state.derived_rr += (target->target_rr - g_state.derived_rr) * rate;
        g_state.temp_c += (target->target_temp - g_state.temp_c) * rate;
        g_state.humidity_pct += (target->target_humidity - g_state.humidity_pct) * rate;
        g_state.pm25_raw += (target->target_pm25 - g_state.pm25_raw) * rate;
        g_state.sqi += (target->target_sqi - g_state.sqi) * rate;
        g_state.is_finger_present = 1;
    } else {
        // If connected, check for packet timeout (3 seconds)
        if (GetTickCount() - g_state.last_packet_time_ms > 3000) {
            snprintf(g_state.status_bar_text, sizeof(g_state.status_bar_text),
                     "WAITING FOR DATA: Check ESP32-S3 USB cable on %s...", g_state.com_port_str);
        }
    }
    
    float curr_hr = g_state.hr;
    if (!g_state.is_serial_connected) {
        float jitter = ((float)(rand() % 100) - 50.0f) / 100.0f;
        curr_hr += jitter * 0.5f;
    }
    
    /* 1. PM2.5. The device publishes the corrected estimate (PM25) and the
     *    raw PMS5003 value behind it (PMRAW); both arrive on the wire and
     *    were applied in the serial reader. Re-deriving the number here
     *    would put a second, divergent implementation of the correction on
     *    the screen, so the local computation is used only when no device is
     *    connected (simulation). A negative published value means "no
     *    reading" and is kept as such: it is not clean air. */
    if (!g_state.is_serial_connected) {
        pm25_confidence_t pm_conf;
        g_state.pm25_calibrated =
            pm25_correct(g_state.pm25_raw, g_state.humidity_pct, 0.0f, &pm_conf);
        strncpy(g_state.pm25_conf, pm25_confidence_str(pm_conf),
                sizeof(g_state.pm25_conf) - 1);
        g_state.pm25_conf[sizeof(g_state.pm25_conf) - 1] = '\0';
    }
    
    /* 2-4. Clinical biomarkers, mNEWS2, and TinyML INT8 inference.
     *    When connected to live hardware that emits [TRIAGE], the ESP32-S3 is
     *    the single source of truth — keep its authoritative verdicts intact.
     *    Only run local PC computation in simulation mode (or before the first
     *    [TRIAGE] arrives on legacy firmware when a finger is seated). */
    if (!(g_state.is_serial_connected && g_state.has_device_triage)) {
        g_state.moran_psi = disaster_calculate_moran_psi(curr_hr, g_state.temp_c, g_state.humidity_pct);
        g_state.aha_autonomic_strain = disaster_calculate_aha_autonomic_strain(g_state.pm25_calibrated, g_state.rmssd);
        
        clinical_assessment_t clin_out;
        clinical_vitals_assess_full(curr_hr, g_state.spo2, g_state.rmssd, g_state.derived_rr, g_state.sqi, &clin_out);
        g_state.news2_score = clin_out.news2_score;
        g_state.news2_level = (risk_level_t)clin_out.level;
        g_state.alert_flags = clin_out.alert_flags;
        g_state.news2_hr_pts   = clin_out.news2_hr_pts;
        g_state.news2_spo2_pts = clin_out.news2_spo2_pts;
        g_state.news2_rr_pts   = clin_out.news2_rr_pts;
        g_state.news2_temp_pts = clin_out.news2_temp_pts;
        strncpy(g_state.news2_advisory, clin_out.advisory, sizeof(g_state.news2_advisory) - 1);
        g_state.news2_advisory[sizeof(g_state.news2_advisory) - 1] = '\0';
        
        if (!g_state.is_serial_connected) {
            hrv_state_t hrv_snap;
            memset(&hrv_snap, 0, sizeof(hrv_snap));
            hrv_snap.rmssd = g_state.rmssd;
            hrv_snap.mean_hr = curr_hr;
            hrv_snap.count = HRV_MIN_SAMPLES;

            /* Leave skin_temp_c = 0.0f (uninstrumented) so the disaster engine
             * uses its documented BME280 cold-stress proxy instead of a fabricated
             * skin temperature offset. */
            env_sensors_t env_snap = {
                .ambient_temp_c = g_state.temp_c,
                .humidity_pct = g_state.humidity_pct,
                .pm25 = g_state.pm25_calibrated,
                .skin_temp_c = 0.0f
            };
            risk_assessment_t nn_risk;
            nn_output_t nn_out;
            disaster_assess_nn_int8(&hrv_snap, g_state.spo2, curr_hr, &env_snap, &nn_risk, &nn_out);
            
            g_state.heat_risk_pct = nn_out.heat_score * 100.0f;
            g_state.pollution_risk_pct = nn_out.pollution_score * 100.0f;
            g_state.flood_risk_pct = nn_out.flood_score * 100.0f;
            g_state.overall_ai_risk = nn_risk.overall_risk;
            g_state.ai_valid = nn_out.valid ? 1 : 0;
        }
    }
    
    /* 5. Oscilloscope Waveform Animation */
    // If not streaming raw optical samples from hardware, synthesize the realistic pulse wave:
    if (!g_state.has_live_ppg_stream) {
        float phase_step = (curr_hr > 20.0f ? curr_hr : 60.0f) / 60.0f * 0.0333f;
        s_cardiac_phase += phase_step;
        if (s_cardiac_phase >= 1.0f) {
            s_cardiac_phase -= 1.0f;
            g_state.pulse_anim = 1.0f;
        } else {
            g_state.pulse_anim *= 0.85f;
        }
        
        float t = s_cardiac_phase;
        float ppg_val = 0.0f;
        if (t < 0.25f) {
            float st = (t - 0.12f) / 0.06f;
            ppg_val = expf(-st * st * 2.0f);
        } else if (t < 0.45f) {
            float dn = (t - 0.32f) / 0.05f;
            ppg_val = 0.42f * expf(-dn * dn * 3.0f) + 0.15f;
        } else {
            float decay = 1.0f - (t - 0.45f) / 0.55f;
            ppg_val = 0.25f * decay * decay;
        }
        
        if (target->is_motion && !g_state.is_serial_connected) {
            float noise = ((float)(rand() % 100) - 50.0f) / 50.0f;
            ppg_val += noise * 0.45f + 0.2f * sinf(g_state.frame_count * 0.35f);
        }
        
        s_osc_buffer[s_osc_head] = ppg_val;
        s_osc_head = (s_osc_head + 1) % OSC_POINTS;
    }
    
    g_state.frame_count++;
    LeaveCriticalSection(&g_state_cs);
}

/* -------------------------------------------------------------------------- */
/* Drawing Helpers                                                        */
/* -------------------------------------------------------------------------- */

/* Draw a vertical gradient background rect */
static void DrawGradientRect(HDC hdc, int x, int y, int w, int h, COLORREF top, COLORREF bot) {
    int r0 = GetRValue(top), g0 = GetGValue(top), b0 = GetBValue(top);
    int r1 = GetRValue(bot), g1 = GetGValue(bot), b1 = GetBValue(bot);
    
    for (int i = 0; i < h; i++) {
        float t = (float)i / (float)(h - 1);
        BYTE r = (BYTE)(r0 + (r1 - r0) * t);
        BYTE g = (BYTE)(g0 + (g1 - g0) * t);
        BYTE b = (BYTE)(b0 + (b1 - b0) * t);
        HPEN hPen = CreatePen(PS_SOLID, 1, RGB(r, g, b));
        SelectObject(hdc, hPen);
        MoveToEx(hdc, x, y + i, NULL);
        LineTo(hdc, x + w, y + i);
        DeleteObject(hPen);
    }
}

/* DrawCardShadow() was removed. It drew six identical solid-black rounded
 * rectangles behind every card onto a near-black page, so it was invisible
 * while costing 12 GDI pens per card per frame. Card/page separation is now
 * carried by the border and the surface colours instead. */

/* Draw a glowing line effect (for waveforms) */
static void DrawGlowLine(HDC hdc, int x1, int y1, int x2, int y2, COLORREF col, int thickness) {
    for (int t = thickness; t > 0; t -= 2) {
        int r = GetRValue(col);
        int g = GetGValue(col);
        int b = GetBValue(col);
        HPEN hPen = CreatePen(PS_SOLID, t, RGB(r, g, b));
        SelectObject(hdc, hPen);
        MoveToEx(hdc, x1, y1, NULL);
        LineTo(hdc, x2, y2);
        DeleteObject(hPen);
    }
}

/* Draw a subtle horizontal scan line across the oscilloscope area */
static void DrawScanLine(HDC hdc, int x, int y, int w, int frame_count) {
    float scan_pos = (float)(frame_count % 600) / 600.0f;
    int sy = y + (int)(scan_pos * (w));
    if (sy > x && sy < x + w) {
        HPEN hScanPen = CreatePen(PS_SOLID, 1, COL_GREEN_BRT);
        SelectObject(hdc, hScanPen);
        SetROP2(hdc, R2_XORPEN);
        MoveToEx(hdc, x, sy, NULL);
        LineTo(hdc, x + w, sy);
        SetROP2(hdc, R2_COPYPEN);
        DeleteObject(hScanPen);
    }
}

/* Card: flat surface, hairline border, status rail on the left edge.
 *
 * This replaced a two-stop gradient fill, a two-pass top accent line, an inner
 * highlight and the shadow above. The accent now sits on one left rail, which
 * leaves the card surface neutral so a card's readout is the only saturated
 * thing in it. That is the single biggest change to how busy the layout reads. */
static void DrawDarkCard(HDC hdc, int x, int y, int w, int h, const char *title, COLORREF accent_col) {
    /* Flat surface + hairline border */
    HBRUSH hCard = CreateSolidBrush(COL_CARD_BG);
    HPEN   hEdge = CreatePen(PS_SOLID, 1, COL_CARD_BORDER);
    HBRUSH oldB  = (HBRUSH)SelectObject(hdc, hCard);
    HPEN   oldP  = (HPEN)SelectObject(hdc, hEdge);
    RoundRect(hdc, x, y, x + w, y + h, 8, 8);
    SelectObject(hdc, oldB);
    SelectObject(hdc, oldP);
    DeleteObject(hCard);
    DeleteObject(hEdge);
    
    /* 1px inner top highlight - a lit edge without a gradient */
    HPEN hHiPen = CreatePen(PS_SOLID, 1, COL_CARD_EDGE_HI);
    SelectObject(hdc, hHiPen);
    MoveToEx(hdc, x + 10, y + 1, NULL);
    LineTo(hdc, x + w - 10, y + 1);
    DeleteObject(hHiPen);

    /* Status rail down the left edge, inset so it reads as an accent rather
     * than as a thicker piece of border. */
    HBRUSH hRail    = CreateSolidBrush(accent_col);
    HPEN   hRailPen = CreatePen(PS_SOLID, 1, accent_col);
    SelectObject(hdc, hRail);
    SelectObject(hdc, hRailPen);
    RoundRect(hdc, x + 1, y + 10, x + 1 + UI_RAIL_W, y + h - 10, 3, 3);
    DeleteObject(hRail);
    DeleteObject(hRailPen);
    
    if (title && title[0]) {
        SelectObject(hdc, g_font_label);
        SetTextColor(hdc, COL_TEXT_MUTED);
        SetBkMode(hdc, TRANSPARENT);
        /* DT_END_ELLIPSIS: several titles are wider than their card at 14pt
         * ("PM2.5 AIR QUALITY (NEURAL CALIBRATED)" in 320px). Without it they
         * simply ran past the card edge. */
        RECT r = { x + UI_CARD_PAD, y + 10, x + w - UI_CARD_PAD, y + 28 };
        DrawTextA(hdc, title, -1, &r, DT_LEFT | DT_SINGLELINE | DT_END_ELLIPSIS);
    }
}

/* Gradient-filled progress bar */
static void DrawProgressBar(HDC hdc, int x, int y, int w, int h, float pct, COLORREF col) {
    if (pct < 0.0f) pct = 0.0f;
    if (pct > 100.0f) pct = 100.0f;
    
    /* Background */
    HBRUSH hbg = CreateSolidBrush(RGB(24, 30, 42));
    HPEN hpen = CreatePen(PS_SOLID, 1, RGB(50, 62, 78));
    HBRUSH oldBrush = (HBRUSH)SelectObject(hdc, hbg);
    HPEN oldPen = (HPEN)SelectObject(hdc, hpen);
    RoundRect(hdc, x, y, x + w, y + h, 4, 4);
    
    int fill_w = (int)((float)(w - 2) * (pct / 100.0f));
    if (fill_w > 2) {
        int r = GetRValue(col);
        int g = GetGValue(col);
        int b = GetBValue(col);
        
        /* Gradient fill bar */
        for (int i = 0; i < fill_w - 2; i++) {
            float t = (float)i / (float)(fill_w - 2);
            BYTE fr = (BYTE)(r * (1.0f - t * 0.3f));
            BYTE fg = (BYTE)(g * (1.0f - t * 0.3f));
            BYTE fb = (BYTE)(b * (1.0f - t * 0.3f));
            HPEN hFillPen = CreatePen(PS_SOLID, 1, RGB(fr, fg, fb));
            SelectObject(hdc, hFillPen);
            MoveToEx(hdc, x + 1 + i, y + 1, NULL);
            LineTo(hdc, x + 1 + i, y + h - 1);
            DeleteObject(hFillPen);
        }
        
        /* Top shine */
        HPEN hShinePen = CreatePen(PS_SOLID, 1, RGB(255, 255, 255));
        SelectObject(hdc, hShinePen);
        MoveToEx(hdc, x + 1, y + 1, NULL);
        LineTo(hdc, x + 1 + fill_w - 2, y + 1);
        DeleteObject(hShinePen);
    }
    
    SelectObject(hdc, oldBrush);
    SelectObject(hdc, oldPen);
    DeleteObject(hbg);
    DeleteObject(hpen);
}

/* Draw a pulsing status dot */
static void DrawPulseDot(HDC hdc, int cx, int cy, int radius, COLORREF col, float pulse_phase) {
    float pulse = (sinf(pulse_phase * 3.0f) + 1.0f) * 0.5f;
    int r = radius + (int)(pulse * 3);
    if (r < 2) r = 2;
    
    HBRUSH hFill = CreateSolidBrush(col);
    HPEN hPen = CreatePen(PS_SOLID, 1, RGB(255, 255, 255));
    SelectObject(hdc, hFill);
    SelectObject(hdc, hPen);
    Ellipse(hdc, cx - r, cy - r, cx + r, cy + r);
    DeleteObject(hFill);
    DeleteObject(hPen);
    
    /* Outer glow ring */
    if (pulse > 0.3f) {
        int gr = r + 4 + (int)(pulse * 6);
        HPEN hGlowPen = CreatePen(PS_SOLID, 1, RGB(GetRValue(col), GetGValue(col), GetBValue(col)));
        SelectObject(hdc, hGlowPen);
        SetROP2(hdc, R2_XORPEN);
        Ellipse(hdc, cx - gr, cy - gr, cx + gr, cy + gr);
        SetROP2(hdc, R2_COPYPEN);
        DeleteObject(hGlowPen);
    }
}

/* -------------------------------------------------------------------------- */
/* Main UI Rendering Routine (Double Buffered)                                */
/* -------------------------------------------------------------------------- */
static void RenderDashboard(HDC hdcMem, int width, int height) {
    dashboard_state_t snap;
    float osc_snap[OSC_POINTS];
    int osc_head_snap;
    EnterCriticalSection(&g_state_cs);
    snap = g_state;
    memcpy(osc_snap, s_osc_buffer, sizeof(osc_snap));
    osc_head_snap = s_osc_head;
    LeaveCriticalSection(&g_state_cs);
    
    /* Premium gradient background with subtle vignette */
    DrawGradientRect(hdcMem, 0, 0, width, height, COL_BG_GRAD_TOP, COL_BG_GRAD_BOT);
    
    /* Decorative header with gradient and accent line */
    RECT rcHeader = { 0, 0, width, UI_HEADER_H };
    HBRUSH hhdrBrush = CreateSolidBrush(COL_HEADER_BG);
    FillRect(hdcMem, &rcHeader, hhdrBrush);
    DeleteObject(hhdrBrush);
    
    /* Header accent line */
    HPEN hHeaderLine = CreatePen(PS_SOLID, 1, COL_CYAN);
    SelectObject(hdcMem, hHeaderLine);
    MoveToEx(hdcMem, 0, UI_HEADER_H, NULL);
    LineTo(hdcMem, width, UI_HEADER_H);
    DeleteObject(hHeaderLine);
    
    COLORREF pulseCol = (snap.pulse_anim > 0.3f) ? COL_GREEN_BRT : COL_GREEN;
        DrawPulseDot(hdcMem, UI_MARGIN + 8, 30, 8, pulseCol, (float)(snap.frame_count % 200) / 100.0f);
    
    SelectObject(hdcMem, g_font_header);
    SetBkMode(hdcMem, TRANSPARENT);
    SetTextColor(hdcMem, COL_CYAN);
    TEXTOUT(hdcMem, UI_MARGIN + 24, 12, "VALOR");
    
    SelectObject(hdcMem, g_font_label);
    SetTextColor(hdcMem, COL_TEXT_MUTED);
    {
        const char *szSub = "FPGA-Accelerated Edge Health Companion & Disaster Triage System (SIH26181)";
        TextOutA(hdcMem, UI_MARGIN + 24, 34, szSub, (int)strlen(szSub));
    }
    
    /* Header status badges, right-aligned by measured text width.
     * These used to sit at fixed offsets (width-580, width-420) tuned to one
     * particular string, so any change to the badge text silently shifted them
     * off the edge or into the middle of the header. */
    char badgeBuf[160];
    SelectObject(hdcMem, g_font_small);
    if (snap.is_serial_connected) {
        SetTextColor(hdcMem, COL_GREEN_BRT);
        snprintf(badgeBuf, sizeof(badgeBuf), "[MODE: LIVE HARDWARE ON %s]  [SENSORS: ACTIVE]  [TinyML: %s]",
                 snap.com_port_str,
                 (snap.has_device_triage && snap.nn_source[0]) ? snap.nn_source : "INT8");
    } else {
        SetTextColor(hdcMem, COL_AMBER);
        snprintf(badgeBuf, sizeof(badgeBuf), "[MODE: SIMULATION DEMO]  [FPGA: Renesas Forge]  [TinyML: INT8 6->24->16->3]");
    }
    {
        SIZE szB;
        GetTextExtentPoint32A(hdcMem, badgeBuf, (int)strlen(badgeBuf), &szB);
        TextOutA(hdcMem, width - UI_MARGIN - szB.cx, 14, badgeBuf, (int)strlen(badgeBuf));
    }
    
    SetTextColor(hdcMem, COL_TEXT_MUTED);
    snprintf(badgeBuf, sizeof(badgeBuf), "%s | FPS: ~30 | TICK: %u",
             snap.is_serial_connected ? (snap.is_finger_present ? "FINGER DETECTED (LOCKED)" : "TOUCH MAX30102 SENSOR...") : "SCENARIO SIMULATOR",
             snap.frame_count);
    {
        SIZE szB;
        GetTextExtentPoint32A(hdcMem, badgeBuf, (int)strlen(badgeBuf), &szB);
        TextOutA(hdcMem, width - UI_MARGIN - szB.cx, 34, badgeBuf, (int)strlen(badgeBuf));
    }

// ROW 1: Oscilloscope & NEWS2 Triage
    int osc_y = UI_HEADER_H + UI_GUTTER, osc_h = 220;
    int news_w = 380, news_h = osc_h;
    int osc_w = UI_CONTENT_W - UI_GUTTER - news_w;
    int osc_x = UI_MARGIN;
    int news_x = osc_x + osc_w + UI_GUTTER, news_y = osc_y;
    const char *oscHeader = snap.is_serial_connected ? 
        "REAL-TIME OPTICAL PPG OSCILLOSCOPE (PHYSICAL MAX30100/MAX30102 AC WAVEFORM)" :
        "REAL-TIME PPG OPTICAL OSCILLOSCOPE (MAX30102 AC/DC SIMULATION EXTRACTION)";
    DrawDarkCard(hdcMem, osc_x, osc_y, osc_w, osc_h, oscHeader, COL_CYAN);
    
    int scr_x = osc_x + 14, scr_y = osc_y + 30, scr_w = osc_w - 28, scr_h = osc_h - 42;
    HBRUSH hScrBg = CreateSolidBrush(COL_SCOPE_BG);
    HPEN hScrBorder = CreatePen(PS_SOLID, 1, COL_SCOPE_EDGE);
    SelectObject(hdcMem, hScrBg);
    SelectObject(hdcMem, hScrBorder);
    Rectangle(hdcMem, scr_x, scr_y, scr_x + scr_w, scr_y + scr_h);
    DeleteObject(hScrBg);
    DeleteObject(hScrBorder);
    
    HPEN hGridPen = CreatePen(PS_DOT, 1, COL_GRID);
    SelectObject(hdcMem, hGridPen);
    for (int gx = scr_x + 25; gx < scr_x + scr_w; gx += 25) {
        MoveToEx(hdcMem, gx, scr_y, NULL);
        LineTo(hdcMem, gx, scr_y + scr_h);
    }
    for (int gy = scr_y + 20; gy < scr_y + scr_h; gy += 20) {
        MoveToEx(hdcMem, scr_x, gy, NULL);
        LineTo(hdcMem, scr_x + scr_w, gy);
    }
    DeleteObject(hGridPen);
    
    /* Main waveform line */
    HPEN hWavePen = CreatePen(PS_SOLID, 2, COL_GREEN_BRT);
    SelectObject(hdcMem, hWavePen);
    
    float baseline_y = (float)(scr_y + scr_h - 22);
    float scale_amp  = (float)(scr_h - 40);
    /* Draw glowing waveform with glow effect */
    for (int i = 1; i < scr_w && i < OSC_POINTS; i++) {
        int prev_idx = (osc_head_snap - scr_w + i - 1 + OSC_POINTS * 2) % OSC_POINTS;
        int curr_idx = (osc_head_snap - scr_w + i + OSC_POINTS * 2) % OSC_POINTS;
        int pp1 = scr_x + i - 1;
        int pp2 = scr_x + i;
        float vp1 = osc_snap[prev_idx];
        float vp2 = osc_snap[curr_idx];
        int ppy1 = (int)(baseline_y - vp1 * scale_amp);
        int ppy2 = (int)(baseline_y - vp2 * scale_amp);
        if (pp1 >= scr_x && pp1 < scr_x + scr_w) {
            ppy1 = (ppy1 < scr_y + 4) ? scr_y + 4 : (ppy1 > scr_y + scr_h - 4) ? scr_y + scr_h - 4 : ppy1;
            ppy2 = (ppy2 < scr_y + 4) ? scr_y + 4 : (ppy2 > scr_y + scr_h - 4) ? scr_y + scr_h - 4 : ppy2;
            DrawGlowLine(hdcMem, pp1, ppy1, pp2, ppy2, COL_GREEN_BRT, 3);
        }
    }
    
    int prev_px = 0, prev_py = 0;
    
    for (int i = 0; i < scr_w && i < OSC_POINTS; i++) {
        int buf_idx = (osc_head_snap - scr_w + i + OSC_POINTS * 2) % OSC_POINTS;
        float val = osc_snap[buf_idx];
        int px = scr_x + i;
        int py = (int)(baseline_y - val * scale_amp);
        
        if (py < scr_y + 4) py = scr_y + 4;
        if (py > scr_y + scr_h - 4) py = scr_y + scr_h - 4;
        
        if (i == 0) {
            MoveToEx(hdcMem, px, py, NULL);
        } else {
            LineTo(hdcMem, px, py);
        }
        prev_px = px;
        prev_py = py;
    }
    
    /* Animated scan line over the waveform */
    DrawScanLine(hdcMem, scr_x, scr_y, scr_w, snap.frame_count);
    
    DeleteObject(hWavePen);
    
    HBRUSH hHead = CreateSolidBrush(RGB(255, 255, 255));
    SelectObject(hdcMem, hHead);
    Ellipse(hdcMem, prev_px - 3, prev_py - 3, prev_px + 3, prev_py + 3);
    DeleteObject(hHead);
    
    SelectObject(hdcMem, g_font_small);
    SetBkMode(hdcMem, TRANSPARENT);
    SetTextColor(hdcMem, (snap.sqi >= 0.70f) ? COL_GREEN_BRT : COL_AMBER);
    char oscInfo[96];
    if (snap.is_serial_connected && !snap.is_finger_present) {
        snprintf(oscInfo, sizeof(oscInfo), "TOUCH SENSOR: PLACE FINGER ON MAX30100/MAX30102 LED...");
    } else {
        snprintf(oscInfo, sizeof(oscInfo), "SQI: %.1f%% (%s) | %s | RATE: 100 Hz",
                 snap.sqi * 100.0f, (snap.sqi >= 0.70f) ? "HOSPITAL GRADE" : "ARTIFACT DETECTED",
                 snap.is_serial_connected ? "REAL OPTICAL INPUT" : "SYNTHETIC AC");
    }
    TextOutA(hdcMem, scr_x + 10, scr_y + 8, oscInfo, (int)strlen(oscInfo));
    
    /* news_x / news_y / news_w / news_h are derived with the rest of row 1 above */
    COLORREF triageCol = (snap.news2_level == RISK_CRITICAL || snap.news2_score >= 7) ? COL_RED :
                         (snap.news2_level == RISK_HIGH || snap.news2_score >= 5) ? COL_AMBER : COL_GREEN;
    DrawDarkCard(hdcMem, news_x, news_y, news_w, news_h, "ROYAL COLLEGE OF PHYSICIANS mNEWS2 TRIAGE", triageCol);
    
    RECT rcNewsBox = { news_x + 18, news_y + 36, news_x + 140, news_y + 115 };
    HBRUSH hTriageBg = CreateSolidBrush(triageCol);
    FillRect(hdcMem, &rcNewsBox, hTriageBg);
    DeleteObject(hTriageBg);
    
    SelectObject(hdcMem, g_font_large_val);
    SetTextColor(hdcMem, RGB(0, 0, 0));
    char szScore[16];
    snprintf(szScore, sizeof(szScore), "%u", snap.news2_score);
    DrawTextA(hdcMem, szScore, -1, &rcNewsBox, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    
    SelectObject(hdcMem, g_font_title);
    SetTextColor(hdcMem, triageCol);
    const char *szRiskTitle = (snap.news2_score >= 7 || snap.news2_level == RISK_CRITICAL) ? "CRITICAL EMERGENCY" :
                              (snap.news2_score >= 5 || snap.news2_level == RISK_HIGH) ? "HIGH ALERT / URGENT" :
                              (snap.news2_score >= 1) ? "LOW RISK / MONITOR" : "STABLE / NORMAL";
    TextOutA(hdcMem, news_x + 150, news_y + 40, szRiskTitle, (int)strlen(szRiskTitle));
    
    SelectObject(hdcMem, g_font_small);
    SetTextColor(hdcMem, COL_TEXT_MUTED);
    TEXTOUT(hdcMem, news_x + 150, news_y + 66, "National Early Warning Score (mNEWS2)");
    
    char subBreakdown[96];
    snprintf(subBreakdown, sizeof(subBreakdown), "HR +%u | SpO2 +%u | RR +%u | Temp +%u",
             snap.news2_hr_pts, snap.news2_spo2_pts,
             snap.news2_rr_pts, snap.news2_temp_pts);
    TextOutA(hdcMem, news_x + 150, news_y + 88, subBreakdown, (int)strlen(subBreakdown));
    
    RECT rcAdv = { news_x + 18, news_y + 128, news_x + news_w - 18, news_y + 205 };
    HBRUSH hAdvBg = CreateSolidBrush(RGB(30, 36, 46));
    HPEN hAdvPen = CreatePen(PS_SOLID, 1, COL_CARD_BORDER);
    SelectObject(hdcMem, hAdvBg);
    SelectObject(hdcMem, hAdvPen);
    RoundRect(hdcMem, rcAdv.left, rcAdv.top, rcAdv.right, rcAdv.bottom, 6, 6);
    DeleteObject(hAdvBg);
    DeleteObject(hAdvPen);
    
    SelectObject(hdcMem, g_font_small);
    SetTextColor(hdcMem, COL_TEXT_MAIN);
    RECT rcText = { rcAdv.left + 10, rcAdv.top + 8, rcAdv.right - 10, rcAdv.bottom - 8 };
    DrawTextA(hdcMem, snap.news2_advisory, -1, &rcText, DT_WORDBREAK);
    
    // ROW 2: Primary Vitals
    /* Five cards fill UI_CONTENT_W exactly: 4 x 234 + 236 + 4 gutters = 1220. */
    int r2_y = osc_y + osc_h + UI_GUTTER, r2_h = 130;
    
    // Card 1: Heart Rate
    int c1_x = UI_MARGIN, c1_w = 234;
    COLORREF hrCol = (snap.hr > 120.0f || snap.hr < 45.0f) ? COL_RED :
                     (snap.hr > 100.0f || snap.hr < 55.0f) ? COL_AMBER : COL_GREEN_BRT;
    DrawDarkCard(hdcMem, c1_x, r2_y, c1_w, r2_h, "HEART RATE", hrCol);
    
    char szVal[32];
    if (snap.is_serial_connected && !snap.is_finger_present) {
        snprintf(szVal, sizeof(szVal), "--");
    } else {
        snprintf(szVal, sizeof(szVal), "%.0f", snap.hr);
    }
    SelectObject(hdcMem, g_font_large_val);
    SetTextColor(hdcMem, hrCol);
    TextOutA(hdcMem, c1_x + 18, r2_y + 36, szVal, (int)strlen(szVal));
    
    SelectObject(hdcMem, g_font_title);
    SetTextColor(hdcMem, COL_TEXT_MUTED);
    TEXTOUT(hdcMem, c1_x + 115, r2_y + 48, "BPM");
    
    SelectObject(hdcMem, g_font_small);
    SetTextColor(hdcMem, COL_TEXT_MUTED);
    TEXTOUT(hdcMem, c1_x + 18, r2_y + 96, snap.is_serial_connected ? "Live MAX30102 Optical" : "Resting Target: 60-100");
    
    // Card 2: SpO2
    int c2_x = 266, c2_w = 234;
    COLORREF spo2Col = (snap.spo2 < 90.0f) ? COL_RED : (snap.spo2 < 95.0f) ? COL_AMBER : COL_CYAN;
    DrawDarkCard(hdcMem, c2_x, r2_y, c2_w, r2_h, "BLOOD OXYGEN (SpO2)", spo2Col);
    
    if (snap.is_serial_connected && !snap.is_finger_present) {
        snprintf(szVal, sizeof(szVal), "--");
    } else {
        snprintf(szVal, sizeof(szVal), "%.1f", snap.spo2);
    }
    SelectObject(hdcMem, g_font_large_val);
    SetTextColor(hdcMem, spo2Col);
    TextOutA(hdcMem, c2_x + 18, r2_y + 36, szVal, (int)strlen(szVal));
    
    SelectObject(hdcMem, g_font_title);
    SetTextColor(hdcMem, COL_TEXT_MUTED);
    TEXTOUT(hdcMem, c2_x + 130, r2_y + 48, "%");
    
    SelectObject(hdcMem, g_font_small);
    SetTextColor(hdcMem, COL_TEXT_MUTED);
    TEXTOUT(hdcMem, c2_x + 18, r2_y + 96, snap.is_serial_connected ? "Red/IR Ratio Calibration" : "Red/IR Ratio R: 0.62");
    
    // Card 3: HRV RMSSD
    int c3_x = 512, c3_w = 234;
    COLORREF hrvCol = (snap.rmssd < 15.0f) ? COL_RED : (snap.rmssd < 25.0f) ? COL_AMBER : COL_GREEN_BRT;
    DrawDarkCard(hdcMem, c3_x, r2_y, c3_w, r2_h, "HRV (RMSSD)", hrvCol);
    
    if (snap.is_serial_connected && !snap.is_finger_present) {
        snprintf(szVal, sizeof(szVal), "--");
    } else {
        snprintf(szVal, sizeof(szVal), "%.1f", snap.rmssd);
    }
    SelectObject(hdcMem, g_font_large_val);
    SetTextColor(hdcMem, hrvCol);
    TextOutA(hdcMem, c3_x + 18, r2_y + 36, szVal, (int)strlen(szVal));
    
    SelectObject(hdcMem, g_font_title);
    SetTextColor(hdcMem, COL_TEXT_MUTED);
    TEXTOUT(hdcMem, c3_x + 125, r2_y + 48, "ms");
    
    SelectObject(hdcMem, g_font_small);
    SetTextColor(hdcMem, COL_TEXT_MUTED);
    TEXTOUT(hdcMem, c3_x + 18, r2_y + 96, "Vagal Autonomic Reserve");
    
    // Card 4: Derived Resp Rate
    int c4_x = 758, c4_w = 234;
    COLORREF rrCol = (snap.derived_rr > 26.0f || snap.derived_rr < 9.0f) ? COL_RED :
                    (snap.derived_rr > 21.0f || snap.derived_rr < 11.0f) ? COL_AMBER : COL_CYAN;
    DrawDarkCard(hdcMem, c4_x, r2_y, c4_w, r2_h, "RESPIRATORY RATE (PPG-RR)", rrCol);
    
    snprintf(szVal, sizeof(szVal), "%.0f", snap.derived_rr);
    SelectObject(hdcMem, g_font_large_val);
    SetTextColor(hdcMem, rrCol);
    TextOutA(hdcMem, c4_x + 18, r2_y + 36, szVal, (int)strlen(szVal));
    
    SelectObject(hdcMem, g_font_title);
    SetTextColor(hdcMem, COL_TEXT_MUTED);
    TEXTOUT(hdcMem, c4_x + 105, r2_y + 48, "Br/m");
    
    SelectObject(hdcMem, g_font_small);
    SetTextColor(hdcMem, COL_TEXT_MUTED);
    TEXTOUT(hdcMem, c4_x + 18, r2_y + 96, "RSA Modulated Extraction");
    
    // Card 5: SQI
    int c5_x = 1004, c5_w = 236;
    COLORREF sqiCol = (snap.sqi < 0.50f) ? COL_RED : (snap.sqi < 0.75f) ? COL_AMBER : COL_GREEN_BRT;
    DrawDarkCard(hdcMem, c5_x, r2_y, c5_w, r2_h, "SIGNAL QUALITY (SQI)", sqiCol);
    
    snprintf(szVal, sizeof(szVal), "%.0f%%", snap.sqi * 100.0f);
    SelectObject(hdcMem, g_font_large_val);
    SetTextColor(hdcMem, sqiCol);
    TextOutA(hdcMem, c5_x + 18, r2_y + 36, szVal, (int)strlen(szVal));
    
    DrawProgressBar(hdcMem, c5_x + 18, r2_y + 86, c5_w - 36, 12, snap.sqi * 100.0f, sqiCol);
    
    SelectObject(hdcMem, g_font_small);
    SetTextColor(hdcMem, COL_TEXT_MUTED);
    TEXTOUT(hdcMem, c5_x + 18, r2_y + 104, (snap.sqi >= 0.65f) ? "Artifact Filter: PASSED" : "ARTIFACT DETECTED (GATED)");
    
    // ROW 3: Environment & Stress Indices
    /* Four cards fill UI_CONTENT_W: 298 + 258 + 318 + 310 + 3 gutters = 1220. */
    int r3_y = r2_y + r2_h + UI_GUTTER, r3_h = 135;
    
    int e1_x = UI_MARGIN, e1_w = 298;
    COLORREF tempCol = (snap.temp_c > 40.0f || snap.temp_c < 12.0f) ? COL_RED :
                       (snap.temp_c > 35.0f || snap.temp_c < 18.0f) ? COL_AMBER : COL_GREEN_BRT;
    DrawDarkCard(hdcMem, e1_x, r3_y, e1_w, r3_h, "AMBIENT TEMPERATURE", tempCol);
    
    snprintf(szVal, sizeof(szVal), "%.1f C", snap.temp_c);
    SelectObject(hdcMem, g_font_med_val);
    SetTextColor(hdcMem, tempCol);
    TextOutA(hdcMem, e1_x + 18, r3_y + 34, szVal, (int)strlen(szVal));
    
    /* Bar spans 0-50 C so the reading has a visual position, matching the
     * progress bars on the humidity and PM2.5 cards in this row. */
    float temp_pct = (snap.temp_c / 50.0f) * 100.0f;
    if (temp_pct < 0.0f) temp_pct = 0.0f;
    if (temp_pct > 100.0f) temp_pct = 100.0f;
    DrawProgressBar(hdcMem, e1_x + 18, r3_y + 76, e1_w - 36, 12, temp_pct, tempCol);
    
    SelectObject(hdcMem, g_font_small);
    SetTextColor(hdcMem, tempCol);
    const char *szTempBand = (snap.temp_c > 40.0f) ? "EXTREME HEAT - DANGER" :
                             (snap.temp_c > 35.0f) ? "HIGH HEAT" :
                             (snap.temp_c < 12.0f) ? "COLD EXPOSURE RISK" :
                             (snap.temp_c < 18.0f) ? "COOL" : "NOMINAL RANGE";
    TextOutA(hdcMem, e1_x + 18, r3_y + 98, szTempBand, (int)strlen(szTempBand));
    
    int e2_x = 330, e2_w = 258;
    DrawDarkCard(hdcMem, e2_x, r3_y, e2_w, r3_h, "RELATIVE HUMIDITY (SHT31/BME280)", COL_CYAN);
    
    snprintf(szVal, sizeof(szVal), "%.1f %%", snap.humidity_pct);
    SelectObject(hdcMem, g_font_med_val);
    SetTextColor(hdcMem, COL_CYAN);
    TextOutA(hdcMem, e2_x + 18, r3_y + 34, szVal, (int)strlen(szVal));
    
    DrawProgressBar(hdcMem, e2_x + 18, r3_y + 76, e2_w - 36, 12, snap.humidity_pct, COL_CYAN);
    
    SelectObject(hdcMem, g_font_small);
    SetTextColor(hdcMem, COL_TEXT_MUTED);
    TEXTOUT(hdcMem, e2_x + 18, r3_y + 98, (snap.humidity_pct > 80.0f) ? "Hygroscopic Growth Active" : "Comfort Zone: 40-60%");
    
    int e3_x = 600, e3_w = 318;
    const int pm_aqi = disaster_epa_pm25_aqi(snap.pm25_calibrated);
    const char *pm_cat = disaster_epa_pm25_category(pm_aqi);
    COLORREF pmCol = (pm_aqi < 0)      ? COL_TEXT_MUTED :
                     (pm_aqi <= 50)    ? COL_GREEN_BRT :
                     (pm_aqi <= 100)   ? COL_AMBER :
                     (pm_aqi <= 150)   ? COL_AMBER : COL_RED;
    DrawDarkCard(hdcMem, e3_x, r3_y, e3_w, r3_h, "PM2.5 AIR QUALITY (EPA-CORRECTED)", pmCol);

    if (snap.pm25_calibrated < 0.0f) {
        snprintf(szVal, sizeof(szVal), "-- (not assessed)");
    } else {
        snprintf(szVal, sizeof(szVal), "%.0f ug/m3", snap.pm25_calibrated);
    }
    SelectObject(hdcMem, g_font_med_val);
    SetTextColor(hdcMem, pmCol);
    TextOutA(hdcMem, e3_x + 18, r3_y + 34, szVal, (int)strlen(szVal));

    SelectObject(hdcMem, g_font_small);
    SetTextColor(hdcMem, COL_TEXT_MUTED);
    char szRawPm[80];
    if (snap.pm25_calibrated < 0.0f) {
        snprintf(szRawPm, sizeof(szRawPm), "No PM2.5 reading - not a clean-air report");
    } else {
        snprintf(szRawPm, sizeof(szRawPm), "Raw PMS5003: %.0f ug/m3  (%s)",
                 snap.pm25_raw, snap.pm25_conf[0] ? snap.pm25_conf : "OK");
    }
    TextOutA(hdcMem, e3_x + 18, r3_y + 76, szRawPm, (int)strlen(szRawPm));

    char szAqi[80];
    if (pm_aqi < 0) {
        snprintf(szAqi, sizeof(szAqi), "AQI: NOT ASSESSED");
    } else {
        snprintf(szAqi, sizeof(szAqi), "AQI %d: %s", pm_aqi, pm_cat);
    }
    SetTextColor(hdcMem, pmCol);
    TextOutA(hdcMem, e3_x + 18, r3_y + 98, szAqi, (int)strlen(szAqi));
    
    int e4_x = 930, e4_w = 310;
    DrawDarkCard(hdcMem, e4_x, r3_y, e4_w, r3_h, "PEER-REVIEWED PHYSIOLOGICAL STRESS", COL_PURPLE);
    
    SelectObject(hdcMem, g_font_small);
    SetTextColor(hdcMem, COL_TEXT_MUTED);
    TEXTOUT(hdcMem, e4_x + 18, r3_y + 30, "Moran's Physiological Strain (PSI 0-10):");
    
    char szPsi[48];
    COLORREF psiCol = (snap.moran_psi >= 7.0f) ? COL_RED : (snap.moran_psi >= 4.0f) ? COL_AMBER : COL_GREEN_BRT;
    snprintf(szPsi, sizeof(szPsi), "%.2f / 10.0 (%s)", snap.moran_psi,
             (snap.moran_psi >= 7.0f) ? "HIGH HEAT STRAIN" : (snap.moran_psi >= 4.0f) ? "MODERATE" : "LOW");
    SetTextColor(hdcMem, psiCol);
    TextOutA(hdcMem, e4_x + 18, r3_y + 48, szPsi, (int)strlen(szPsi));
    DrawProgressBar(hdcMem, e4_x + 18, r3_y + 68, e4_w - 36, 8, snap.moran_psi * 10.0f, psiCol);
    
    SetTextColor(hdcMem, COL_TEXT_MUTED);
    TEXTOUT(hdcMem, e4_x + 18, r3_y + 82, "AHA (Brook 2010) PM2.5-HRV Autonomic Strain:");
    
    char szAha[48];
    COLORREF ahaCol = (snap.aha_autonomic_strain >= 0.70f) ? COL_RED : (snap.aha_autonomic_strain >= 0.40f) ? COL_AMBER : COL_CYAN;
    snprintf(szAha, sizeof(szAha), "%.2f / 1.0 (%s)", snap.aha_autonomic_strain,
             (snap.aha_autonomic_strain >= 0.70f) ? "SEVERE VAGAL SUPPRESSION" : (snap.aha_autonomic_strain >= 0.40f) ? "ELEVATED" : "OPTIMAL");
    SetTextColor(hdcMem, ahaCol);
    TextOutA(hdcMem, e4_x + 18, r3_y + 98, szAha, (int)strlen(szAha));
    DrawProgressBar(hdcMem, e4_x + 18, r3_y + 116, e4_w - 36, 8, snap.aha_autonomic_strain * 100.0f, ahaCol);
    
    // ROW 4: TinyML INT8 Inference
    int r4_y = r3_y + r3_h + UI_GUTTER, r4_h = 110, r4_w = UI_CONTENT_W;
    DrawDarkCard(hdcMem, UI_MARGIN, r4_y, r4_w, r4_h, "ON-DEVICE TinyML INT8 MULTI-HAZARD INFERENCE (6 -> 24 -> 16 -> 3 | 619 PARAMS)", COL_PURPLE);
    
    /* Three meters evenly fill the card: 3 x 356 + 2 x 60 gaps = 1188 inner. */
    int meter_w = 356, meter_h = 14;
    
    int ax1_x = UI_MARGIN + UI_CARD_PAD, ax1_y = r4_y + 36;
    SelectObject(hdcMem, g_font_small);
    char szRisk1[64];
    /* A zero is only meaningful when the INT8 model actually ran. If it
     * declined (no published RMSSD, no environment) nn_out.valid is false and
     * the scores stay 0, so "0.0% (NORMAL)" would be an all-clear for a
     * hazard nobody assessed. Gating on !ai_valid (not overall_ai_risk ==
     * RISK_UNKNOWN) keeps scored Heat & Flood visible when only PM2.5 is absent. */
    int ai_declined = !snap.ai_valid;
    int heat_unassessed = (!ai_declined && snap.heat_risk_pct < 0.0f);
    COLORREF cR1 = (ai_declined || heat_unassessed) ? COL_TEXT_MUTED :
                   (snap.heat_risk_pct >= 70.0f) ? COL_RED :
                   (snap.heat_risk_pct >= 50.0f) ? COL_AMBER :
                   (snap.heat_risk_pct >= 25.0f) ? COL_AMBER : COL_GREEN_BRT;
    const char *lblR1 = (snap.heat_risk_pct >= 70.0f) ? "CRITICAL" :
                        (snap.heat_risk_pct >= 50.0f) ? "HIGH" :
                        (snap.heat_risk_pct >= 25.0f) ? "MODERATE" : "NORMAL";
    SetTextColor(hdcMem, (ai_declined || heat_unassessed) ? COL_TEXT_MUTED : COL_TEXT_MAIN);
    if (ai_declined) {
        snprintf(szRisk1, sizeof(szRisk1), "HEAT STROKE RISK: -- (AI declined: no HRV)");
    } else if (heat_unassessed) {
        snprintf(szRisk1, sizeof(szRisk1), "HEAT STROKE RISK: -- (not assessed)");
    } else {
        snprintf(szRisk1, sizeof(szRisk1), "HEAT STROKE RISK: %.1f%% (%s)", snap.heat_risk_pct, lblR1);
    }
    TextOutA(hdcMem, ax1_x, ax1_y, szRisk1, (int)strlen(szRisk1));
    DrawProgressBar(hdcMem, ax1_x, ax1_y + 20, meter_w, meter_h, (ai_declined || heat_unassessed) ? 0.0f : snap.heat_risk_pct, cR1);
    
    int ax2_x = 452, ax2_y = r4_y + 36;
    int poll_unassessed = (!ai_declined && snap.pollution_risk_pct < 0.0f);
    COLORREF cR2 = (ai_declined || poll_unassessed) ? COL_TEXT_MUTED :
                   (snap.pollution_risk_pct >= 70.0f) ? COL_RED :
                   (snap.pollution_risk_pct >= 50.0f) ? COL_AMBER :
                   (snap.pollution_risk_pct >= 25.0f) ? COL_AMBER : COL_GREEN_BRT;
    const char *lblR2 = (snap.pollution_risk_pct >= 70.0f) ? "CRITICAL" :
                        (snap.pollution_risk_pct >= 50.0f) ? "HIGH" :
                        (snap.pollution_risk_pct >= 25.0f) ? "MODERATE" : "NORMAL";
    char szRisk2[64];
    SetTextColor(hdcMem, (ai_declined || poll_unassessed) ? COL_TEXT_MUTED : COL_TEXT_MAIN);
    if (ai_declined) {
        snprintf(szRisk2, sizeof(szRisk2), "POLLUTION / SMOG RISK: -- (AI declined)");
    } else if (poll_unassessed) {
        snprintf(szRisk2, sizeof(szRisk2), "POLLUTION / SMOG RISK: -- (no PM2.5 sensor)");
    } else {
        snprintf(szRisk2, sizeof(szRisk2), "POLLUTION / SMOG RISK: %.1f%% (%s)", snap.pollution_risk_pct, lblR2);
    }
    TextOutA(hdcMem, ax2_x, ax2_y, szRisk2, (int)strlen(szRisk2));
    DrawProgressBar(hdcMem, ax2_x, ax2_y + 20, meter_w, meter_h, (ai_declined || poll_unassessed) ? 0.0f : snap.pollution_risk_pct, cR2);
    
    int ax3_x = 868, ax3_y = r4_y + 36;
    int flood_unassessed = (!ai_declined && snap.flood_risk_pct < 0.0f);
    COLORREF cR3 = (ai_declined || flood_unassessed) ? COL_TEXT_MUTED :
                   (snap.flood_risk_pct >= 70.0f) ? COL_RED :
                   (snap.flood_risk_pct >= 50.0f) ? COL_AMBER :
                   (snap.flood_risk_pct >= 25.0f) ? COL_AMBER : COL_GREEN_BRT;
    const char *lblR3 = (snap.flood_risk_pct >= 70.0f) ? "CRITICAL" :
                        (snap.flood_risk_pct >= 50.0f) ? "HIGH" :
                        (snap.flood_risk_pct >= 25.0f) ? "MODERATE" : "NORMAL";
    char szRisk3[64];
    SetTextColor(hdcMem, (ai_declined || flood_unassessed) ? COL_TEXT_MUTED : COL_TEXT_MAIN);
    if (ai_declined) {
        snprintf(szRisk3, sizeof(szRisk3), "FLOOD / COLD SHOCK: -- (AI declined)");
    } else if (flood_unassessed) {
        snprintf(szRisk3, sizeof(szRisk3), "FLOOD / COLD SHOCK: -- (not assessed)");
    } else {
        snprintf(szRisk3, sizeof(szRisk3), "FLOOD / COLD SHOCK: %.1f%% (%s)", snap.flood_risk_pct, lblR3);
    }
    TextOutA(hdcMem, ax3_x, ax3_y, szRisk3, (int)strlen(szRisk3));
    DrawProgressBar(hdcMem, ax3_x, ax3_y + 20, meter_w, meter_h, (ai_declined || flood_unassessed) ? 0.0f : snap.flood_risk_pct, cR3);
    
    SelectObject(hdcMem, g_font_small);
    SetTextColor(hdcMem, COL_TEXT_MUTED);
    if (snap.is_serial_connected && snap.has_device_triage) {
        char aiFooter[160];
        snprintf(aiFooter, sizeof(aiFooter),
                 "LIVE DEVICE NPU | Backend: %s | Latency: %.1f us | FPGA WDT: %s | Overall Risk: %s | INT8 weights 619 B",
                 snap.nn_source[0] ? snap.nn_source : "NONE",
                 snap.nn_latency_us,
                 snap.fpga_wdt_ok ? "OK" : "OFF/TRIP",
                 risk_level_to_string(snap.device_overall_risk));
        TEXTOUT(hdcMem, 36, r4_y + 78, aiFooter);
    } else {
        TEXTOUT(hdcMem, 36, r4_y + 78, "MIMIC-III triage 94.11% (16,387 recs) | Teacher agreement 91.79% INT8 QAT | INT8 weights 619 B | FPGA/MCU parity 99.09%");
    }
    
    /* ROW 5: bottom status band.
     *
     * This used to be one line of text floating at height-26 with roughly 100px
     * of empty page above it, which read as the layout having run out rather
     * than having finished. It is now an anchored footer strip that closes the
     * composition. */
    int ft_y = height - UI_FOOTER_H;
    RECT rcFooter = { 0, ft_y, width, height };
    HBRUSH hFtBrush = CreateSolidBrush(COL_FOOTER_BG);
    FillRect(hdcMem, &rcFooter, hFtBrush);
    DeleteObject(hFtBrush);

    HPEN hFtLine = CreatePen(PS_SOLID, 1, COL_CARD_BORDER);
    SelectObject(hdcMem, hFtLine);
    MoveToEx(hdcMem, 0, ft_y, NULL);
    LineTo(hdcMem, width, ft_y);
    DeleteObject(hFtLine);

    int st_y = ft_y + 10;
    SelectObject(hdcMem, g_font_small);
    SetTextColor(hdcMem, COL_CYAN);
    TEXTOUT(hdcMem, UI_MARGIN, st_y, "SYSTEM STATUS:");
    SetTextColor(hdcMem, COL_TEXT_MUTED);
    TextOutA(hdcMem, UI_MARGIN + 102, st_y, snap.status_bar_text, (int)strlen(snap.status_bar_text));
}

/* -------------------------------------------------------------------------- */
/* Window Message Handler (WndProc)                                           */
/* -------------------------------------------------------------------------- */
static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
        case WM_CREATE: {
            g_hwnd_main = hwnd;
            
            g_font_header = CreateFontA(24, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE, ANSI_CHARSET,
                                        OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                                        DEFAULT_PITCH | FF_DONTCARE, "Segoe UI");
            g_font_title = CreateFontA(18, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE, ANSI_CHARSET,
                                       OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                                       DEFAULT_PITCH | FF_DONTCARE, "Segoe UI");
            g_font_large_val = CreateFontA(46, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE, ANSI_CHARSET,
                                           OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                                           DEFAULT_PITCH | FF_DONTCARE, "Segoe UI");
            g_font_med_val = CreateFontA(32, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE, ANSI_CHARSET,
                                         OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                                         DEFAULT_PITCH | FF_DONTCARE, "Segoe UI");
            g_font_label = CreateFontA(14, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE, ANSI_CHARSET,
                                       OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                                       DEFAULT_PITCH | FF_DONTCARE, "Segoe UI");
            g_font_small = CreateFontA(12, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, ANSI_CHARSET,
                                       OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                                       DEFAULT_PITCH | FF_DONTCARE, "Segoe UI");
            g_font_tiny = CreateFontA(10, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, ANSI_CHARSET,
                                      OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                                      DEFAULT_PITCH | FF_DONTCARE, "Segoe UI");
            g_font_value_small = CreateFontA(11, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE, ANSI_CHARSET,
                                            OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                                            DEFAULT_PITCH | FF_DONTCARE, "Segoe UI");
            
            int btn_y = 696;
            int btn_w = 145, btn_h = 32;
            const char *btn_labels[6] = {
                "[1] Baseline",
                "[2] Heat Wave",
                "[3] Smog Crisis",
                "[4] Flash Flood",
                "[5] ICU Crisis",
                "[6] Motion Test"
            };
            
            for (int i = 0; i < 6; i++) {
                g_hwnd_scenario_btns[i] = CreateWindowA(
                    "BUTTON", btn_labels[i],
                    WS_TABSTOP | WS_VISIBLE | WS_CHILD | BS_PUSHBUTTON,
                    18 + i * (btn_w + 8), btn_y, btn_w, btn_h,
                    hwnd, (HMENU)(INT_PTR)(IDC_BTN_SCENARIO_1 + i),
                    (HINSTANCE)GetWindowLongPtr(hwnd, GWLP_HINSTANCE), NULL
                );
            }
            
            g_hwnd_btn_pause = CreateWindowA(
                "BUTTON", "|| Pause",
                WS_TABSTOP | WS_VISIBLE | WS_CHILD | BS_PUSHBUTTON,
                940, btn_y, 75, btn_h,
                hwnd, (HMENU)IDC_BTN_PAUSE,
                (HINSTANCE)GetWindowLongPtr(hwnd, GWLP_HINSTANCE), NULL
            );
            
            g_hwnd_edit_com = CreateWindowA(
                "EDIT", "COM3",
                WS_TABSTOP | WS_VISIBLE | WS_CHILD | WS_BORDER | ES_AUTOHSCROLL,
                1024, btn_y + 2, 60, btn_h - 4,
                hwnd, (HMENU)IDC_EDIT_COM,
                (HINSTANCE)GetWindowLongPtr(hwnd, GWLP_HINSTANCE), NULL
            );
            
            g_hwnd_btn_connect = CreateWindowA(
                "BUTTON", "Connect COM",
                WS_TABSTOP | WS_VISIBLE | WS_CHILD | BS_PUSHBUTTON,
                1092, btn_y, 148, btn_h,
                hwnd, (HMENU)IDC_BTN_CONNECT,
                (HINSTANCE)GetWindowLongPtr(hwnd, GWLP_HINSTANCE), NULL
            );
            
            SetTimer(hwnd, 1, 33, NULL);
            break;
        }
        
        case WM_TIMER: {
            UpdateTelemetryStep();
            InvalidateRect(hwnd, NULL, FALSE);
            break;
        }
        
        case WM_COMMAND: {
            int wmId = LOWORD(wParam);
            if (wmId >= IDC_BTN_SCENARIO_1 && wmId <= IDC_BTN_SCENARIO_6) {
                if (g_state.is_serial_connected) {
                    DisconnectSerialPort();
                }
                EnterCriticalSection(&g_state_cs);
                g_state.active_scenario = wmId - IDC_BTN_SCENARIO_1;
                snprintf(g_state.status_bar_text, sizeof(g_state.status_bar_text),
                         "Switched to scenario [%d]: %s (%s)",
                         g_state.active_scenario + 1,
                         g_scenarios[g_state.active_scenario].name,
                         g_scenarios[g_state.active_scenario].description);
                LeaveCriticalSection(&g_state_cs);
            } else if (wmId == IDC_BTN_PAUSE) {
                int paused_now;
                EnterCriticalSection(&g_state_cs);
                g_state.is_paused = !g_state.is_paused;
                paused_now = g_state.is_paused;
                snprintf(g_state.status_bar_text, sizeof(g_state.status_bar_text),
                         paused_now ? "Simulation paused." : "Simulation resumed.");
                LeaveCriticalSection(&g_state_cs);
                SetWindowTextA(g_hwnd_btn_pause, paused_now ? "> Run" : "|| Pause");
            } else if (wmId == IDC_BTN_CONNECT) {
                if (g_state.is_serial_connected) {
                    DisconnectSerialPort();
                } else {
                    char port[16];
                    GetWindowTextA(g_hwnd_edit_com, port, sizeof(port) - 1);
                    port[sizeof(port) - 1] = '\0';
                    ConnectSerialPort(port);
                }
            }
            break;
        }
        
        case WM_CTLCOLORBTN: {
            /* Custom button styling for scenario selector buttons */
            HWND hBtn = (HWND)lParam;
            int id = GetWindowLong(hBtn, GWL_ID);
            HDC hdc = (HDC)wParam;
            
            if (id >= IDC_BTN_SCENARIO_1 && id <= IDC_BTN_SCENARIO_6) {
                SetBkColor(hdc, COL_CARD_BG);
                SetTextColor(hdc, COL_TEXT_MAIN);
            } else if (id == IDC_BTN_PAUSE) {
                SetBkColor(hdc, COL_CARD_BG);
                SetTextColor(hdc, COL_TEXT_MAIN);
            } else if (id == IDC_BTN_CONNECT) {
                if (g_state.is_serial_connected) {
                    SetBkColor(hdc, COL_RED);
                    SetTextColor(hdc, RGB(255, 255, 255));
                } else {
                    SetBkColor(hdc, COL_AMBER);
                    SetTextColor(hdc, RGB(0, 0, 0));
                }
            }
            
            return (LRESULT)GetStockObject(WHITE_BRUSH);
        }
        
        case WM_PAINT: {
            PAINTSTRUCT ps;
            HDC hdc = BeginPaint(hwnd, &ps);
            RECT rcClient;
            GetClientRect(hwnd, &rcClient);
            int width = rcClient.right - rcClient.left;
            int height = rcClient.bottom - rcClient.top;
            
            HDC hdcMem = CreateCompatibleDC(hdc);
            HBITMAP hbmMem = CreateCompatibleBitmap(hdc, width, height);
            HBITMAP hbmOld = (HBITMAP)SelectObject(hdcMem, hbmMem);
            
            RenderDashboard(hdcMem, width, height);
            
            BitBlt(hdc, 0, 0, width, height, hdcMem, 0, 0, SRCCOPY);
            SelectObject(hdcMem, hbmOld);
            DeleteObject(hbmMem);
            DeleteDC(hdcMem);
            EndPaint(hwnd, &ps);
            break;
        }
        
        case WM_ERASEBKGND:
            return 1;
            
        case WM_DESTROY: {
            DisconnectSerialPort();
            KillTimer(hwnd, 1);
            if (g_font_header) DeleteObject(g_font_header);
            if (g_font_title) DeleteObject(g_font_title);
            if (g_font_large_val) DeleteObject(g_font_large_val);
            if (g_font_med_val) DeleteObject(g_font_med_val);
            if (g_font_label) DeleteObject(g_font_label);
            if (g_font_small) DeleteObject(g_font_small);
            if (g_font_tiny) DeleteObject(g_font_tiny);
            if (g_font_value_small) DeleteObject(g_font_value_small);
            PostQuitMessage(0);
            break;
        }
        
        default:
            return DefWindowProcA(hwnd, msg, wParam, lParam);
    }
    return 0;
}

/* -------------------------------------------------------------------------- */
/* WinMain Application Entry Point                                            */
/* -------------------------------------------------------------------------- */
int WINAPI WinMain(HINSTANCE hInstance, HINSTANCE hPrevInstance, LPSTR lpCmdLine, int nCmdShow) {
    (void)hPrevInstance;
    (void)lpCmdLine;
    InitCommonControls();
    srand((unsigned int)time(NULL));
    
    memset(&g_state, 0, sizeof(g_state));
    InitializeCriticalSection(&g_state_cs);
    g_state.hr = 72.0f;
    g_state.spo2 = 98.5f;
    g_state.rmssd = 38.0f;
    g_state.derived_rr = 15.0f;
    g_state.sqi = 0.96f;
    g_state.temp_c = 24.5f;
    g_state.humidity_pct = 48.0f;
    g_state.pm25_raw = 12.0f;
    g_state.pm25_calibrated = 12.0f;
    g_state.active_scenario = 0;
    g_state.h_serial_port = INVALID_HANDLE_VALUE;
    g_state.device_overall_risk = RISK_UNKNOWN;
    strncpy(g_state.com_port_str, "COM4", sizeof(g_state.com_port_str) - 1);
    strncpy(g_state.status_bar_text, "Ready. Enter COM port and click 'Connect COM' for live hardware, or select a scenario below.",
            sizeof(g_state.status_bar_text) - 1);
    
    WNDCLASSEXA wc = {0};
    wc.cbSize        = sizeof(WNDCLASSEXA);
    wc.style         = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc   = WndProc;
    wc.hInstance     = hInstance;
    wc.hCursor       = LoadCursor(NULL, IDC_ARROW);
    wc.hbrBackground = (HBRUSH)GetStockObject(BLACK_BRUSH);
    wc.lpszClassName = "ShrikeFiDashboardClass";
    wc.hIcon         = LoadIcon(NULL, IDI_APPLICATION);
    wc.hIconSm       = LoadIcon(NULL, IDI_APPLICATION);
    
    if (!RegisterClassExA(&wc)) {
        DeleteCriticalSection(&g_state_cs);
        MessageBoxA(NULL, "Failed to register window class!", "Error", MB_ICONERROR);
        return 1;
    }
    
    RECT rc = { 0, 0, WINDOW_WIDTH, WINDOW_HEIGHT };
    AdjustWindowRect(&rc, WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX, FALSE);
    
    HWND hwnd = CreateWindowExA(
        0,
        "ShrikeFiDashboardClass",
        "VALOR / ShrikeFi - FPGA & AI Clinical Companion Dashboard (SIH26181)",
        WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX,
        CW_USEDEFAULT, CW_USEDEFAULT,
        rc.right - rc.left, rc.bottom - rc.top,
        NULL, NULL, hInstance, NULL
    );
    
    if (!hwnd) {
        DeleteCriticalSection(&g_state_cs);
        MessageBoxA(NULL, "Failed to create main dashboard window!", "Error", MB_ICONERROR);
        return 1;
    }
    
    ShowWindow(hwnd, nCmdShow ? nCmdShow : SW_SHOWNORMAL);
    UpdateWindow(hwnd);
    
    MSG msg;
    while (GetMessageA(&msg, NULL, 0, 0)) {
        TranslateMessage(&msg);
        DispatchMessageA(&msg);
    }
    
    DeleteCriticalSection(&g_state_cs);
    return (int)msg.wParam;
}
