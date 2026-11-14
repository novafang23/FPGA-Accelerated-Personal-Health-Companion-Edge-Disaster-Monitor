#ifndef FPGA_CLOCK_EST_H
#define FPGA_CLOCK_EST_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define FPGA_CLK_EST_MIN_BEATS       60u
#define FPGA_CLK_EST_MIN_IBI_US      300000u
#define FPGA_CLK_EST_MAX_IBI_US      2000000u
#define FPGA_CLK_EST_MIN_HZ          45.0e6f
#define FPGA_CLK_EST_MAX_HZ          55.0e6f

typedef struct {
    float    sum_cycles;
    float    sum_us;
    uint16_t n;
    uint16_t rejected;
} fpga_clock_est_t;

/* Zero the estimator accumulators and beat counters. */
void fpga_clock_est_init(fpga_clock_est_t *est);

/* Add one (ibi_cycles, ibi_us) beat measurement pair.
 * Rejects pairs with ibi_us outside [300000, 2000000] us or implied clock
 * outside [45 MHz, 55 MHz]. Returns true if accepted, false if rejected. */
bool fpga_clock_est_add(fpga_clock_est_t *est, uint32_t ibi_cycles, uint32_t ibi_us);

/* Compute the least-squares ratio estimate of the FPGA clock in Hz.
 * Returns false until at least FPGA_CLK_EST_MIN_BEATS (60) accepted beats. */
bool fpga_clock_est_hz(const fpga_clock_est_t *est, float *hz_out);

#ifdef __cplusplus
}
#endif

#endif /* FPGA_CLOCK_EST_H */
