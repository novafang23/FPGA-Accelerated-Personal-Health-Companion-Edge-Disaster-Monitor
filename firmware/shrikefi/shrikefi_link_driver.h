/**
 * @file shrikefi_link_driver.h
 * @brief Full-duplex SPI2 link driver for ESP32-S3 <-> Renesas ForgeFPGA
 * @project SIH26181 Personal Health Companion & Edge Disaster Monitor
 *
 * Drives the 4-wire SPI link (mode 0, SPI2_HOST) between the ESP32-S3 and the
 * on-board Renesas ForgeFPGA, and delivers the FPGA bitstream over that same bus
 * at boot.
 *
 * One 8-bit full-duplex transaction per optical sample (~100 Hz): the MCU sends
 * the raw IR sample on MOSI and receives {beat_latched, filt_sample[6:0]} on
 * MISO. There is no command map, no strobe, no direction line, no address and no
 * interrupt pin - the beat is bit 7 of the returned byte. On a beat the FPGA
 * queues a five-byte IBI burst (0xC3 + 32-bit 50 MHz cycle count, MSB first),
 * which the driver reads; the esp_timer_get_time() delta is only a fallback for
 * older bitstreams without the burst. Full specification:
 * docs/PROJECT_CONTEXT.md.
 *
 * Earlier revisions of this header declared a "4-bit parallel GPIO bus" with a
 * SHRIKEFI_CMD_* nibble codebook and a shrikefi_pins_t carrying a strobe, a
 * direction line and an irq pin. That design was retired before it was built,
 * and no constant in it was ever referenced by the driver. It has been removed
 * rather than left to describe a bus that does not exist.
 *
 * ELECTRICAL NOTICE:
 * All GPIOs operate at 3.3V LVCMOS.
 */

#ifndef SHRIKEFI_LINK_DRIVER_H
#define SHRIKEFI_LINK_DRIVER_H

#include <stdint.h>
#include <stdbool.h>
#include "nn_risk_model.h"

#ifdef __cplusplus
extern "C" {
#endif

/* VALOR v2.0 CS-framed SPI coprocessor protocol constants (forgefpga_ppg_top.v) */
#define SHRIKEFI_FPGA_MAGIC_ID      0x56u /* 'V' */
#define SHRIKEFI_FPGA_PROTO_V2      0x20u /* v2.0 */
#define SHRIKEFI_CMD_STATUS         0xA0u
#define SHRIKEFI_CMD_BRAM_WRITE     0xB0u
#define SHRIKEFI_CMD_NN_RUN         0xC0u
#define SHRIKEFI_CMD_NN_READ        0xC1u
#define SHRIKEFI_CMD_SET_THRESHOLD  0xD0u

#define SHRIKEFI_STATUS_FAMILY_MASK 0xF0u
#define SHRIKEFI_STATUS_FAMILY_VAL  0x50u
#define SHRIKEFI_STATUS_WDT_TRIPPED 0x08u
#define SHRIKEFI_STATUS_WEIGHTS_OK  0x04u
#define SHRIKEFI_STATUS_NN_BUSY     0x02u
#define SHRIKEFI_STATUS_NN_DONE     0x01u

typedef struct {
    uint8_t magic;
    uint8_t version;
    uint8_t status_raw;
    bool    npu_present;
    bool    weights_loaded;
    bool    nn_busy;
    bool    nn_done;
    bool    wdt_tripped;
} shrikefi_fpga_status_t;

typedef enum {
    SHRIKEFI_OK = 0,
    SHRIKEFI_ERR_INVALID_ARG = -1,
    SHRIKEFI_ERR_TIMEOUT = -2,
    SHRIKEFI_ERR_FPGA_NOT_DETECTED = -3, /**< Reserved. Was returned by the retired
                                          *   I2C probe path; the SPI2 programming
                                          *   sequence is open-loop and cannot
                                          *   detect an absent device.            */
    SHRIKEFI_ERR_SPI_WRITE = -4,         /**< SPI2 came up but the bitstream
                                          *   transfer failed part-way            */
    SHRIKEFI_ERR_BITSTREAM_DISABLED = -5 /**< Reserved. Returned by the retired
                                          *   build-time bitstream switch; the
                                          *   image is now always embedded.      */
} shrikefi_err_t;

/**
 * @brief Deliver the ForgeFPGA bitstream over SPI2 at boot.
 *
 * The image (46,408 bytes) is always embedded and always sent. The boot log
 * reaches "configuration COMPLETE! (46408 bytes loaded)". The 0x55 probe that
 * follows is NOT proof of anything: the RTL overwrites its response register
 * with {beat_latched, filt_sample[6:0]} on the clock after reset, so the reply
 * is 0x00 and the probe byte is never echoed. The weak-pull MISO check is only a
 * line-level heuristic. A reported systolic crest after real sensor contact is
 * evidence that the configured design is processing samples.
 *
 * The image is streamed in 256-byte chunks after the Vicharak
 * Web_FPGA_programmer.ino reset sequence (PWR=0/EN=0/SS=1 -> PWR=1/EN=1/SS=0,
 * SS toggled per chunk at 16 MHz, SPI mode 0).
 *
 * The sequence is OPEN-LOOP: SPI writes cannot tell us whether a ForgeFPGA is
 * actually listening, so SHRIKEFI_OK means "the bytes were clocked out", not
 * "the device confirmed receipt".
 *
 * Return values:
 *   SHRIKEFI_OK            - the image was clocked out over SPI2
 *   SHRIKEFI_ERR_TIMEOUT   - SPI2 bus/device setup or DMA alloc failed
 *   SHRIKEFI_ERR_SPI_WRITE - a chunk failed mid-transfer
 *
 * CALLERS MUST NOT TREAT A NON-OK RESULT AS FATAL. The SPI link is the runtime
 * bus between the ESP32-S3 and the FPGA and does not depend on this call.
 *
 * The ForgeFPGA pin constraints (hardware/shrikefi/forgefpga_pins.pcf) declare
 * the SPI link on PIN_16-19 but no I2C configuration port, so if the FPGA is
 * instead self-configuring from OTP/NVM or the onboard W25Q32JV QSPI flash, this
 * transfer is redundant rather than harmful.
 */
shrikefi_err_t shrikefi_fpga_flash_init(void);

/**
 * @brief Bring up the runtime SPI link on SPI2_HOST
 *
 * Takes no pin argument: the link pins are compile-time constants in
 * shrikefi_pinmap.h, and the bus is configured by shrikefi_fpga_flash_init().
 * (This used to accept a shrikefi_pins_t describing the retired parallel bus.
 * The argument was ignored by the implementation and the type is gone.)
 */
shrikefi_err_t shrikefi_link_init(void);

/**
 * @brief Set systolic peak detection threshold on FPGA
 * @param threshold Threshold value (e.g. 120)
 *
 * Updates the software driver shadow register and, when VALOR v2.0 FPGA RTL
 * is active, writes the dynamic threshold register on the FPGA via CMD 0xD0.
 */
shrikefi_err_t shrikefi_set_threshold(uint8_t threshold);

/**
 * @brief Write raw 8-bit Red PPG optical sample to FPGA filter
 * @param sample 8-bit raw sample
 *
 * NOTE: Red optical samples are currently software-buffered on the MCU host.
 * The ForgeFPGA hardware SPI link processes the IR optical stream on MOSI.
 */
shrikefi_err_t shrikefi_write_red_sample(uint8_t sample);

/**
 * @brief Write raw 8-bit IR PPG optical sample to FPGA filter
 * @param sample 8-bit raw sample
 */
shrikefi_err_t shrikefi_write_ir_sample(uint8_t sample);

/**
 * @brief Read filtered 8-bit Red PPG sample from FPGA
 * @return Filtered 8-bit sample
 */
uint8_t shrikefi_read_filtered_red(void);

/**
 * @brief Read filtered 8-bit IR PPG sample from FPGA
 * @return Filtered 8-bit sample
 */
uint8_t shrikefi_read_filtered_ir(void);

/**
 * @brief Inter-beat interval, in 50 MHz cycles, since the previous beat
 *
 * On a beat the driver reads the RTL's five-byte burst (0xC3 followed by the
 * 32-bit 50 MHz cycle count, MSB first). If the bitstream has no burst, it
 * falls back to esp_timer_get_time() deltas converted to 50 MHz-equivalent
 * cycles. The fallback's resolution is the SPI poll cadence - about 10 ms at
 * ~100 Hz - not the FPGA's 20 ns tick.
 */
uint32_t shrikefi_read_ibi_cycles(void);

/**
 * @brief Clear the latched beat flag
 *
 * There is no interrupt line and no write-1-to-clear register: the beat is bit 7
 * of the MISO byte and this clears the driver's latched copy of it.
 */
void shrikefi_clear_irq(void);

/**
 * @brief Has a beat been latched since the last shrikefi_clear_irq()?
 * @return true if a systolic crest has been reported
 *
 * Polled, not interrupt-driven - there is no beat interrupt pin on this board.
 */
bool shrikefi_is_beat_detected(void);

/* Heuristic only: true if MISO reads the same level with weak pull-down and
 * pull-up enabled. This cannot prove the FPGA is the source or that its logic
 * is executing. */
bool shrikefi_link_miso_stable_under_pulls(void);

/**
 * @brief Reset beat tracking state on finger disconnect or optical contact loss
 *
 * Clears s_last_beat_time_us = 0, s_last_beat = false, s_beat_detected_latched = false,
 * and s_sim_ibi = 0. Prevents spurious multi-second IBI deltas when optical contact
 * is re-established after finger removal.
 */
void shrikefi_link_reset_beat_tracking(void);

/* -------------------------------------------------------------------------
 * VALOR v2.0 3-in-1 Coprocessor API (Hardware INT8 NPU, BRAM loader, WDT)
 * All runtime SPI2 transfers are serialized internally via s_fpga_spi_mutex.
 * ------------------------------------------------------------------------- */

/**
 * @brief Pure parser for a 4-byte CMD 0xA0 status reply (host unit-testable).
 */
bool shrikefi_fpga_parse_status_reply(const uint8_t rx[4], shrikefi_fpga_status_t *out);

/**
 * @brief Pure parser & XOR-CRC verifier for an 8-byte CMD 0xC1 NN reply.
 */
bool shrikefi_fpga_verify_nn_reply(const uint8_t rx[8], uint8_t out_q[3],
                                   uint16_t *hw_cycles, bool *wdt_tripped);

/**
 * @brief Probe FPGA v2.0 hardware ID, NPU readiness, and watchdog sticky flag.
 *        Clears the FPGA's sticky watchdog flag upon successful read.
 */
shrikefi_err_t shrikefi_fpga_probe_status(shrikefi_fpga_status_t *out);

/**
 * @brief Stream the 944-byte quantized TinyML model (BRAM0=512B, BRAM1=432B)
 *        into the ForgeFPGA's North-bank hard BRAMs via CMD 0xB0 and verify
 *        weights_loaded via CMD 0xA0.
 */
shrikefi_err_t shrikefi_fpga_load_nn_weights(void);

/**
 * @brief Run one quantized 6-input -> 3-output inference on the ForgeFPGA NPU
 *        (CMD 0xC0 -> 200 us wait -> CMD 0xC1 + XOR-CRC verification).
 */
shrikefi_err_t shrikefi_fpga_nn_predict_u8(const uint8_t in_q[6], uint8_t out_q[3],
                                           uint16_t *hw_cycles, bool *wdt_tripped);

/**
 * @brief End-to-end hardware INT8 prediction wrapper: quantizes float inputs,
 *        executes on ForgeFPGA NPU with CRC check, and dequantizes outputs.
 */
shrikefi_err_t shrikefi_fpga_nn_predict(float bpm, float rmssd, float spo2,
                                        float temp_c, float humidity_pct, float pm25,
                                        nn_output_t *out, uint16_t *hw_cycles,
                                        bool *wdt_tripped);

#ifdef __cplusplus
}
#endif

#endif /* SHRIKEFI_LINK_DRIVER_H */
