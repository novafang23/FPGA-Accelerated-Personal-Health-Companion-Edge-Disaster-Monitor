#include <assert.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

#include "skin_thermal.h"

/* t=0..22s at 1 Hz: before settle (12s) and while ring_n < 12 (!valid),
 * state must never report SKIN_THERM_STABLE; it must stay SKIN_THERM_UNKNOWN. */
static void test_unsettled_ring_is_unknown_not_stable(void)
{
    skin_thermal_t st;
    skin_thermal_init(&st);

    for (uint32_t s = 0; s <= 22u; s++) {
        skin_thermal_update(&st, 33.0f, 24.0f, true, s * 1000u);
        assert(!st.valid);
        assert(st.state == SKIN_THERM_UNKNOWN);
    }
}

/* Rising skin temp at +2.0 C/min from 31.0 C starting at contact must transition
 * from UNKNOWN directly to REWARMING and never emit SKIN_THERM_STABLE along the way. */
static void test_fast_rise_never_stable(void)
{
    skin_thermal_t st;
    skin_thermal_init(&st);

    bool saw_rewarming = false;
    for (uint32_t s = 0; s <= 60u; s++) {
        float skin_c = 31.0f + (2.0f / 60.0f) * (float)s;
        skin_thermal_update(&st, skin_c, 24.0f, true, s * 1000u);
        assert(st.state != SKIN_THERM_STABLE);
        if (st.state == SKIN_THERM_REWARMING) {
            saw_rewarming = true;
        }
    }
    assert(saw_rewarming);
}

/* Warm from 31.0 C -> 33.0 C at +2.0 C/min, then hold flat at 33.0 C.
 * Must settle into SKIN_THERM_STABLE within 20 s of plateau start and re-anchor
 * baseline_c near 33.0 C so trend_c resets near 0. */
static void test_plateau_after_rise_reports_stable_within_20s(void)
{
    skin_thermal_t st;
    skin_thermal_init(&st);

    uint32_t s = 0;
    for (; s <= 60u; s++) {
        float skin_c = 31.0f + (2.0f / 60.0f) * (float)s;
        skin_thermal_update(&st, skin_c, 24.0f, true, s * 1000u);
    }
    assert(st.state == SKIN_THERM_REWARMING);

    uint32_t plateau_start = s;
    uint32_t stable_at = 0xFFFFFFFFu;
    for (uint32_t k = 0; k < 25u; k++, s++) {
        skin_thermal_update(&st, 33.0f, 24.0f, true, s * 1000u);
        if (st.state == SKIN_THERM_STABLE && stable_at == 0xFFFFFFFFu) {
            stable_at = s - plateau_start;
        }
    }
    assert(stable_at <= 20u);
    assert(st.state == SKIN_THERM_STABLE);
    assert(fabsf(st.baseline_c - 33.0f) < 0.1f);
    assert(fabsf(st.trend_c) < 0.1f);
}

/* Settled at 33.5 C, then cool at -0.6 C/min at constant ambient: must enter COOLING. */
static void test_cooling_detected(void)
{
    skin_thermal_t st;
    skin_thermal_init(&st);

    uint32_t s = 0;
    for (; s < 35u; s++) {
        skin_thermal_update(&st, 33.5f, 24.0f, true, s * 1000u);
    }
    assert(st.state == SKIN_THERM_STABLE);

    bool saw_cooling = false;
    for (uint32_t k = 0; k < 60u; k++, s++) {
        float skin_c = 33.5f - (0.6f / 60.0f) * (float)k;
        skin_thermal_update(&st, skin_c, 24.0f, true, s * 1000u);
        if (st.state == SKIN_THERM_COOLING) {
            saw_cooling = true;
        }
    }
    assert(saw_cooling);
}

int main(void)
{
    test_unsettled_ring_is_unknown_not_stable();
    test_fast_rise_never_stable();
    test_plateau_after_rise_reports_stable_within_20s();
    test_cooling_detected();
    printf("[test_skin_thermal] 4/4 tests passed\n");
    return 0;
}
