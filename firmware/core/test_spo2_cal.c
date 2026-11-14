#include <assert.h>
#include <math.h>
#include <stdio.h>

#include "spo2_engine.h"

/* With 110 - 25*R, arterial desaturation at R = 0.85 yields ~88.75% (< 90%).
 * The withdrawn 101.8 - 6.67*R curve returned 96.1% and masked hypoxia. */
static void test_spo2_cal_does_not_mask_hypoxia(void)
{
    float s = spo2_from_ratio(0.85f);
    assert(s < 90.0f);
    assert(fabsf(s - 88.75f) < 0.05f);
}

/* Normal resting ratio R = 0.50 yields 97.5% on 110 - 25*R. */
static void test_spo2_cal_rest_point(void)
{
    float s = spo2_from_ratio(0.50f);
    assert(fabsf(s - 97.5f) < 0.05f);
}

/* Direct ratio-to-SpO2 helper must clamp output strictly to [0.0f, 100.0f]. */
static void test_spo2_clamped(void)
{
    assert(spo2_from_ratio(0.10f) == 100.0f);
    assert(spo2_from_ratio(0.00f) == 100.0f);
    assert(spo2_from_ratio(5.00f) == 0.0f);
}

int main(void)
{
    test_spo2_cal_does_not_mask_hypoxia();
    test_spo2_cal_rest_point();
    test_spo2_clamped();
    printf("[test_spo2_cal] 3/3 tests passed\n");
    return 0;
}
