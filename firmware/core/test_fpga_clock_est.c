#include <assert.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

#include "fpga_clock_est.h"

static void test_recovers_48mhz(void)
{
    fpga_clock_est_t est;
    fpga_clock_est_init(&est);

    for (uint16_t i = 0; i < 60u; i++) {
        uint32_t ibi_us = 750000u + (uint32_t)(i % 10u) * 10000u;
        uint32_t cycles = (uint32_t)((uint64_t)ibi_us * 48u);
        assert(fpga_clock_est_add(&est, cycles, ibi_us));
    }

    float hz = 0.0f;
    assert(fpga_clock_est_hz(&est, &hz));
    assert(fabsf(hz - 48000000.0f) < 5000.0f);
    assert(est.n == 60u);
    assert(est.rejected == 0u);
}

static void test_not_valid_before_60(void)
{
    fpga_clock_est_t est;
    fpga_clock_est_init(&est);

    float hz = -1.0f;
    for (uint16_t i = 0; i < 59u; i++) {
        assert(fpga_clock_est_add(&est, 40000000u, 800000u));
        assert(!fpga_clock_est_hz(&est, &hz));
    }

    assert(fpga_clock_est_add(&est, 40000000u, 800000u));
    assert(fpga_clock_est_hz(&est, &hz));
    assert(fabsf(hz - 50000000.0f) < 1000.0f);
}

static void test_outlier_pair_rejected(void)
{
    fpga_clock_est_t est;
    fpga_clock_est_init(&est);

    for (uint16_t i = 0; i < 60u; i++) {
        assert(fpga_clock_est_add(&est, 40000000u, 800000u));
    }

    /* Below 300 ms IBI floor */
    assert(!fpga_clock_est_add(&est, 10000000u, 200000u));
    /* Above 2000 ms IBI ceiling */
    assert(!fpga_clock_est_add(&est, 125000000u, 2500000u));
    /* Implied clock below 45 MHz */
    assert(!fpga_clock_est_add(&est, 30000000u, 1000000u));
    /* Implied clock above 55 MHz */
    assert(!fpga_clock_est_add(&est, 70000000u, 1000000u));

    assert(est.n == 60u);
    assert(est.rejected == 4u);

    float hz = 0.0f;
    assert(fpga_clock_est_hz(&est, &hz));
    assert(fabsf(hz - 50000000.0f) < 1000.0f);
}

int main(void)
{
    test_recovers_48mhz();
    test_not_valid_before_60();
    test_outlier_pair_rejected();
    printf("[test_fpga_clock_est] 3/3 tests passed\n");
    return 0;
}
