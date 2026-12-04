/* test_fpga_nn_bridge.c — Host unit tests for VALOR v2.0 ForgeFPGA NPU bridge
 *
 * Verifies:
 *   1. nn_quantize_inputs_u8() / nn_dequantize_outputs_u8() accuracy & NaN guards
 *   2. nn_fpga_bram_image.h binary layout (sizes, M1..M3, Sigmoid LUT monotonicity)
 *   3. shrikefi_fpga_parse_status_reply() & shrikefi_fpga_verify_nn_reply()
 *      against exact golden wire bytes captured from tb_forgefpga_system.v
 *   4. disaster_assess_nn_int8_with_backend() hardware execution, automatic
 *      MCU fallback on transport/CRC failure, and clinical input gating
 */
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "disaster_risk_engine.h"
#include "nn_fpga_bram_image.h"
#include "nn_risk_model_int8.h"
#include "shrikefi_link_driver.h"

static int g_fails = 0;

static void check(bool cond, const char *desc) {
    printf("  %s  %s\n", cond ? "PASS" : "FAIL", desc);
    if (!cond) {
        g_fails++;
    }
}

typedef struct {
    bool called;
    bool succeed;
    nn_output_t forced;
} mock_hw_ctx_t;

static bool mock_hw_backend(float bpm, float rmssd, float spo2,
                            float temp_c, float humidity_pct, float pm25,
                            nn_output_t *out, void *ctx) {
    (void)bpm; (void)rmssd; (void)spo2; (void)temp_c; (void)humidity_pct; (void)pm25;
    mock_hw_ctx_t *m = (mock_hw_ctx_t *)ctx;
    m->called = true;
    if (!m->succeed) {
        return false;
    }
    *out = m->forced;
    return true;
}

static void fill_valid_hrv(hrv_state_t *hrv, float rmssd_ms) {
    hrv_init(hrv);
    for (int i = 0; i < 15; i++) {
        hrv_add_ibi(hrv, (i % 2 == 0) ? 800.0f : 835.0f);
    }
    hrv->rmssd = rmssd_ms;
}

int main(void) {
    printf("ForgeFPGA v2.0 NPU Bridge Tests\n===============================\n");

    /* 1. BRAM image header invariants */
    check(NN_FPGA_BRAM0_BYTES == 512u, "BRAM0 image is exactly 512 bytes");
    check(NN_FPGA_BRAM1_ACTIVE_BYTES == 432u, "BRAM1 active weight image is 432 bytes");
    {
        const uint16_t m1 = (uint16_t)nn_fpga_bram0_image[0x0E6] |
                            ((uint16_t)nn_fpga_bram0_image[0x0E7] << 8);
        const uint16_t m2 = (uint16_t)nn_fpga_bram0_image[0x0E8] |
                            ((uint16_t)nn_fpga_bram0_image[0x0E9] << 8);
        const uint16_t m3 = (uint16_t)nn_fpga_bram0_image[0x0EA] |
                            ((uint16_t)nn_fpga_bram0_image[0x0EB] << 8);
        check(m1 > 0u && m1 < 1024u && m2 > 0u && m2 < 1024u && m3 > 0u && m3 < 1024u,
              "M1..M3 requantization multipliers fit 10-bit hardware datapath");

        bool mono = true;
        for (size_t i = 0x101u; i < 0x200u; i++) {
            if (nn_fpga_bram0_image[i] < nn_fpga_bram0_image[i - 1u]) {
                mono = false;
                break;
            }
        }
        const uint8_t mid_expected = (uint8_t)lroundf(0.5f / nn_quant_params.act3_scale);
        check(mono && nn_fpga_bram0_image[0x100] == 0u &&
              nn_fpga_bram0_image[0x180] >= (uint8_t)(mid_expected - 1u) &&
              nn_fpga_bram0_image[0x180] <= (uint8_t)(mid_expected + 1u) &&
              nn_fpga_bram0_image[0x1FF] == 255u,
              "BRAM0 Q4.4 Sigmoid LUT is monotonic and anchored at (0, sigmoid(0), 255)");
    }

    /* 2. Input quantization & NaN/Inf guards */
    {
        uint8_t q[6] = { 0 };
        /* Heat-stroke vector matching tb_forgefpga_system.v Test 8 */
        check(nn_quantize_inputs_u8(155.0f, 10.0f, 94.0f,
                                    46.0f, 85.0f, 30.0f, q),
              "nn_quantize_inputs_u8 accepts finite clinical inputs");
        check(q[0] == 183u && q[1] == 23u && q[2] == 204u &&
              q[3] == 220u && q[4] == 217u && q[5] == 15u,
              "quantized heat-stroke vector matches Verilog testbench bit-for-bit");

        check(!nn_quantize_inputs_u8(NAN, 45.0f, 98.0f,
                                     30.0f, 50.0f, 15.0f, q),
              "nn_quantize_inputs_u8 rejects NaN");
        check(!nn_quantize_inputs_u8(72.0f, 45.0f, 98.0f,
                                     INFINITY, 50.0f, 15.0f, q),
              "nn_quantize_inputs_u8 rejects Infinity");
    }

    /* 3. CMD 0xA0 status reply parser */
    {
        const uint8_t ok_rx[4] = { 0x00u, 0x56u, 0x55u, 0x20u };
        shrikefi_fpga_status_t st;
        check(shrikefi_fpga_parse_status_reply(ok_rx, &st) &&
              st.npu_present && st.weights_loaded && st.nn_done &&
              !st.nn_busy && !st.wdt_tripped,
              "CMD 0xA0 parser accepts valid v2.0 status frame");

        const uint8_t wdt_rx[4] = { 0x00u, 0x56u, 0x5Cu, 0x20u };
        check(shrikefi_fpga_parse_status_reply(wdt_rx, &st) && st.wdt_tripped && st.weights_loaded,
              "CMD 0xA0 parser extracts sticky watchdog trip flag");

        const uint8_t legacy_rx[4] = { 0x00u, 0x00u, 0x00u, 0x00u };
        check(!shrikefi_fpga_parse_status_reply(legacy_rx, &st) && !st.npu_present,
              "CMD 0xA0 parser rejects legacy PPG-only bitstream response");
    }

    /* 4. CMD 0xC1 NN reply parser + XOR CRC verifier (golden bytes from tb_forgefpga_system.v) */
    {
        /* Heat-stroke golden reply: st=0x55 (wdt clear), out=(221,25,106), cyc=6460 (0x193C), crc=0xDE */
        const uint8_t rx_ok[8] = { 0x00u, 0x55u, 221u, 25u, 106u, 0x19u, 0x3Cu, 0xDEu };
        uint8_t out_q[3] = { 0 };
        uint16_t cyc = 0u;
        bool wdt = true;
        check(shrikefi_fpga_verify_nn_reply(rx_ok, out_q, &cyc, &wdt) &&
              out_q[0] == 221u && out_q[1] == 25u && out_q[2] == 106u &&
              cyc == 6460u && !wdt,
              "CMD 0xC1 verifier passes golden heat-stroke frame (6460 cycles, CRC 0xDE)");

        /* Same frame with sticky watchdog bit set (st=0x5D, crc=0xD6 as in tb_forgefpga_system.v) */
        const uint8_t rx_wdt[8] = { 0x00u, 0x5Du, 221u, 25u, 106u, 0x19u, 0x3Cu, 0xD6u };
        check(shrikefi_fpga_verify_nn_reply(rx_wdt, out_q, &cyc, &wdt) && wdt,
              "CMD 0xC1 verifier reports sticky WDT flag (st=0x5D, CRC 0xD6)");

        nn_output_t deq;
        nn_dequantize_outputs_u8(out_q, &nn_quant_params, &deq);
        const float exp_h = (float)out_q[0] * nn_quant_params.act3_scale;
        const float exp_p = (float)out_q[1] * nn_quant_params.act3_scale;
        const float exp_f = (float)out_q[2] * nn_quant_params.act3_scale;
        check(deq.valid && fabsf(deq.heat_score - exp_h) < 1e-5f &&
              fabsf(deq.pollution_score - exp_p) < 1e-5f &&
              fabsf(deq.flood_score - exp_f) < 1e-5f,
              "nn_dequantize_outputs_u8 matches act3_scale dequantization");

        /* Corrupt 1 bit in payload -> CRC MUST reject */
        uint8_t rx_bad_crc[8];
        memcpy(rx_bad_crc, rx_ok, sizeof(rx_bad_crc));
        rx_bad_crc[2] ^= 0x01u;
        check(!shrikefi_fpga_verify_nn_reply(rx_bad_crc, out_q, &cyc, &wdt),
              "CMD 0xC1 verifier rejects single-bit CRC corruption");

        /* Busy flag set -> MUST reject even with matching CRC */
        uint8_t rx_busy[8] = { 0x00u, 0x57u, 221u, 25u, 106u, 0x19u, 0x3Cu, 0x00u };
        rx_busy[7] = (uint8_t)(rx_busy[1] ^ rx_busy[2] ^ rx_busy[3] ^ rx_busy[4] ^ rx_busy[5] ^ rx_busy[6]);
        check(!shrikefi_fpga_verify_nn_reply(rx_busy, out_q, &cyc, &wdt),
              "CMD 0xC1 verifier rejects nn_busy=1 reply");

        /* nn_done == 0 -> MUST reject */
        uint8_t rx_not_done[8] = { 0x00u, 0x54u, 221u, 25u, 106u, 0x19u, 0x3Cu, 0x00u };
        rx_not_done[7] = (uint8_t)(rx_not_done[1] ^ rx_not_done[2] ^ rx_not_done[3] ^ rx_not_done[4] ^ rx_not_done[5] ^ rx_not_done[6]);
        check(!shrikefi_fpga_verify_nn_reply(rx_not_done, out_q, &cyc, &wdt),
              "CMD 0xC1 verifier rejects nn_done=0 reply");
    }

    /* 5. disaster_assess_nn_int8_with_backend(): HW success, MCU fallback, and safety gate */
    {
        hrv_state_t hrv;
        fill_valid_hrv(&hrv, 15.0f);
        env_sensors_t env = { 44.0f, 85.0f, 30.0f, 0.0f };
        risk_assessment_t risk;
        nn_output_t raw;

        mock_hw_ctx_t hw_ok = { false, true, { 0.87f, 0.10f, 0.42f, true } };
        bool used_hw = false;
        disaster_assess_nn_int8_with_backend(&hrv, 94.0f, 155.0f, &env, &risk, &raw,
                                             mock_hw_backend, &hw_ok, &used_hw);
        check(hw_ok.called && used_hw && risk.heat_risk == RISK_CRITICAL,
              "disaster_assess_nn_int8_with_backend uses verified FPGA NPU output");

        mock_hw_ctx_t hw_fail = { false, false, { 0.0f, 0.0f, 0.0f, false } };
        used_hw = true;
        disaster_assess_nn_int8_with_backend(&hrv, 94.0f, 155.0f, &env, &risk, &raw,
                                             mock_hw_backend, &hw_fail, &used_hw);
        check(hw_fail.called && !used_hw && raw.valid && risk.heat_risk >= RISK_HIGH,
              "disaster_assess_nn_int8_with_backend transparently falls back to MCU INT8 on HW error");

        /* Safety gate: missing HRV must NOT invoke hardware NPU */
        hrv_state_t empty_hrv;
        hrv_init(&empty_hrv);
        mock_hw_ctx_t hw_gated = { false, true, { 0.99f, 0.99f, 0.99f, true } };
        disaster_assess_nn_int8_with_backend(&empty_hrv, 98.0f, 72.0f, &env, &risk, &raw,
                                             mock_hw_backend, &hw_gated, &used_hw);
        check(!hw_gated.called && !used_hw && risk.overall_risk == RISK_UNKNOWN,
              "clinical HRV gate blocks FPGA NPU invocation when HRV is unready");
    }

    printf("\n%s (%d failure%s)\n",
           g_fails ? "FAILED" : "ALL FPGA NPU BRIDGE TESTS PASSED",
           g_fails, g_fails == 1 ? "" : "s");
    return g_fails ? 1 : 0;
}
