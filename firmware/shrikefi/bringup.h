#ifndef SHRIKEFI_BRINGUP_H
#define SHRIKEFI_BRINGUP_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    bool     i2c_present[128];
    uint32_t pms_frames;
    uint32_t nmea_sentences;
    bool     sos_seen_low;
    bool     sos_idle_high;
} bringup_inputs_t;

typedef struct {
    bool pass;
    char report[512];
} bringup_result_t;

/* Evaluate hardware bring-up readiness across I2C, UARTs, and SOS button.
 * Pure host-testable function; writes overall status and a bounded report. */
void bringup_evaluate(const bringup_inputs_t *in, bringup_result_t *out);

#ifdef __cplusplus
}
#endif

#endif /* SHRIKEFI_BRINGUP_H */
