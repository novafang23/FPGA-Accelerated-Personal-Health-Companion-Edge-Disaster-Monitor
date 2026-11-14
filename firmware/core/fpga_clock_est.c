#include "fpga_clock_est.h"
#include <stddef.h>

void fpga_clock_est_init(fpga_clock_est_t *est)
{
    if (!est) return;
    est->sum_cycles = 0.0f;
    est->sum_us     = 0.0f;
    est->n          = 0u;
    est->rejected   = 0u;
}

bool fpga_clock_est_add(fpga_clock_est_t *est, uint32_t ibi_cycles, uint32_t ibi_us)
{
    if (!est) return false;
    if (ibi_us < FPGA_CLK_EST_MIN_IBI_US || ibi_us > FPGA_CLK_EST_MAX_IBI_US) {
        if (est->rejected < UINT16_MAX) est->rejected++;
        return false;
    }

    const float cycles_f = (float)ibi_cycles;
    const float us_f     = (float)ibi_us;
    const float implied_hz = (cycles_f / us_f) * 1.0e6f;
    if (implied_hz < FPGA_CLK_EST_MIN_HZ || implied_hz > FPGA_CLK_EST_MAX_HZ) {
        if (est->rejected < UINT16_MAX) est->rejected++;
        return false;
    }

    est->sum_cycles += cycles_f;
    est->sum_us     += us_f;
    if (est->n < UINT16_MAX) est->n++;
    return true;
}

bool fpga_clock_est_hz(const fpga_clock_est_t *est, float *hz_out)
{
    if (!est || est->n < FPGA_CLK_EST_MIN_BEATS || est->sum_us <= 0.0f) {
        return false;
    }
    const float hz = (est->sum_cycles / est->sum_us) * 1.0e6f;
    if (hz_out) *hz_out = hz;
    return true;
}
