/**
 * @file shrikefi_link_driver.c
 * @brief Implementation of full-duplex SPI link for ESP32-S3 <-> ForgeFPGA SLG47910
 * @project SIH26181 Personal Health Companion & Edge Disaster Monitor
 */

#include "shrikefi_link_driver.h"
#include "shrikefi_pinmap.h"
#include "forgefpga_bitstream.h"
#include "nn_risk_model_int8.h"
#include "nn_fpga_bram_image.h"

#ifdef ESP_PLATFORM
#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "esp_attr.h"
#include "esp_rom_sys.h"
#include "esp_timer.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include <string.h>
#define DELAY_NS() esp_rom_delay_us(1)
#else
#include <stdio.h>
#include <string.h>
#define DELAY_NS() ((void)0)
#define ESP_LOGI(tag, ...) do {} while(0)
#define ESP_LOGE(tag, ...) do {} while(0)
#define ESP_LOGW(tag, ...) do {} while(0)
#endif

#include "esp32_i2c_hal.h"

static const char* LINK_TAG __attribute__((unused)) = "SHRIKEFI_LINK";

#ifdef ESP_PLATFORM
static spi_device_handle_t s_spi_runtime = NULL;
static SemaphoreHandle_t   s_fpga_spi_mutex = NULL;
static DMA_ATTR uint8_t    s_spi_tx_buf[72];
static DMA_ATTR uint8_t    s_spi_rx_buf[72];
static volatile bool       s_fpga_v2_ready = false;
static volatile bool       s_fpga_weights_loaded = false;
static uint8_t  s_last_filtered_ir = 0;
static uint8_t  s_last_filtered_red = 0;
static bool     s_beat_detected_latched = false;
static bool     s_last_beat = false;
static uint64_t s_last_beat_time_us = 0;
static uint32_t s_sim_ibi = 0;
static uint8_t  s_sim_reg_th = 120;

static bool shrikefi_spi_lock(uint32_t timeout_ms) {
    if (s_fpga_spi_mutex == NULL) {
        return false;
    }
    return xSemaphoreTake(s_fpga_spi_mutex, pdMS_TO_TICKS(timeout_ms)) == pdTRUE;
}

static void shrikefi_spi_unlock(void) {
    if (s_fpga_spi_mutex != NULL) {
        xSemaphoreGive(s_fpga_spi_mutex);
    }
}

/* Multi-byte CS-held full-duplex SPI transaction. Caller MUST hold s_fpga_spi_mutex. */
static esp_err_t shrikefi_spi_frame_locked(const uint8_t *tx, uint8_t *rx, size_t len) {
    if (s_spi_runtime == NULL || tx == NULL || len == 0u || len > sizeof(s_spi_tx_buf)) {
        return ESP_ERR_INVALID_ARG;
    }
    memcpy(s_spi_tx_buf, tx, len);
    memset(s_spi_rx_buf, 0, len);

    spi_transaction_t t;
    memset(&t, 0, sizeof(t));
    t.length    = len * 8u;
    t.tx_buffer = s_spi_tx_buf;
    t.rx_buffer = (rx != NULL) ? s_spi_rx_buf : NULL;

    gpio_set_level((gpio_num_t)PIN_FPGA_SS, 0);
    esp_err_t ret = spi_device_transmit(s_spi_runtime, &t);
    gpio_set_level((gpio_num_t)PIN_FPGA_SS, 1);

    if (ret == ESP_OK && rx != NULL) {
        memcpy(rx, s_spi_rx_buf, len);
    }
    return ret;
}
#else
static uint8_t  s_sim_reg_th = 120;
static uint8_t  s_sim_reg_red = 0;
static uint8_t  s_sim_reg_ir = 0;
static uint32_t s_sim_ibi = 0;
static bool     s_sim_irq = false;
#endif

static bool s_initialized = false;

#ifdef ESP_PLATFORM
/* Leave the FPGA unpowered after a failed configuration attempt. Without this
 * the PWR/EN lines stay asserted and a retry or a later bus probe talks to a
 * half-programmed device. */
static void shrikefi_fpga_power_down(void) {
    gpio_set_level((gpio_num_t)PIN_FPGA_PWR, 0);
    gpio_set_level((gpio_num_t)PIN_FPGA_EN, 0);
    gpio_set_level((gpio_num_t)PIN_FPGA_SS, 1);
}
#endif

/* Heuristic only: true when MISO reads the same level with weak pull-down and
 * pull-up enabled. This suggests the line is driven or otherwise held, but
 * cannot prove that the FPGA is the source or that its logic is executing. */
bool shrikefi_link_miso_stable_under_pulls(void) {
#ifdef ESP_PLATFORM
    bool locked = false;
    if (s_fpga_spi_mutex != NULL) {
        if (!shrikefi_spi_lock(20u)) {
            return true; /* SPI busy on other core -> line is actively driven */
        }
        locked = true;
    }

    gpio_set_pull_mode((gpio_num_t)PIN_FPGA_MISO, GPIO_PULLDOWN_ONLY);
    esp_rom_delay_us(100);
    int pd_val = gpio_get_level((gpio_num_t)PIN_FPGA_MISO);

    gpio_set_pull_mode((gpio_num_t)PIN_FPGA_MISO, GPIO_PULLUP_ONLY);
    esp_rom_delay_us(100);
    int pu_val = gpio_get_level((gpio_num_t)PIN_FPGA_MISO);

    gpio_set_pull_mode((gpio_num_t)PIN_FPGA_MISO, GPIO_FLOATING);
    if (locked) {
        shrikefi_spi_unlock();
    }
    return (pd_val == pu_val);
#else
    return true;   /* host build: no FPGA to lose */
#endif
}

shrikefi_err_t shrikefi_link_init(void) {
#ifdef ESP_PLATFORM
    if (s_initialized && s_spi_runtime != NULL) {
        return SHRIKEFI_OK;   /* idempotent: both app_main and tests may call it */
    }

    if (s_fpga_spi_mutex == NULL) {
        s_fpga_spi_mutex = xSemaphoreCreateMutex();
        if (s_fpga_spi_mutex == NULL) {
            ESP_LOGE(LINK_TAG, "Failed to create SPI2 runtime mutex");
            return SHRIKEFI_ERR_TIMEOUT;
        }
    }

    /* Keep SS de-asserted (HIGH) for runtime SPI communication */
    gpio_set_level((gpio_num_t)PIN_FPGA_SS, 1);

    /* Initialize runtime SPI device on SPI2_HOST (1 MHz, Manual CS on PIN_FPGA_SS) */
    spi_device_interface_config_t devcfg = {
        .clock_speed_hz = 1000000, /* 1 MHz full-duplex runtime link */
        .mode = 0,                  /* Mode 0 (CPOL=0, CPHA=0) */
        .spics_io_num = -1,         /* Manual CS control via gpio_set_level */
        .queue_size = 1,
    };

    esp_err_t ret = spi_bus_add_device(SPI2_HOST, &devcfg, &s_spi_runtime);
    if (ret != ESP_OK) {
        s_spi_runtime = NULL;
        s_initialized = false;
        ESP_LOGE(LINK_TAG, "Runtime SPI device add failed (err %d); FPGA link unavailable", ret);
        return SHRIKEFI_ERR_TIMEOUT;
    }

    ESP_LOGI(LINK_TAG, "ForgeFPGA runtime SPI link active on SPI2 (1 MHz, CS=GPIO%d, MISO=GPIO%d, MOSI=GPIO%d, SCK=GPIO%d)",
             PIN_FPGA_SS, PIN_FPGA_MISO, PIN_FPGA_MOSI, PIN_FPGA_SCK);

    /* Read the runtime byte format over MISO with active-low SS asserted.
     * The returned data is a sensor result, not a link handshake. */
    spi_transaction_t probe_t;
    memset(&probe_t, 0, sizeof(probe_t));
    probe_t.length = 8;
    probe_t.flags = SPI_TRANS_USE_TXDATA | SPI_TRANS_USE_RXDATA;
    probe_t.tx_data[0] = 0x55;

    gpio_set_level((gpio_num_t)PIN_FPGA_SS, 0);
    esp_err_t probe_ret = spi_device_transmit(s_spi_runtime, &probe_t);
    gpio_set_level((gpio_num_t)PIN_FPGA_SS, 1);

    if (probe_ret != ESP_OK) {
        ESP_LOGE(LINK_TAG, "Runtime SPI probe failed (err %d); FPGA link unavailable", probe_ret);
        spi_bus_remove_device(s_spi_runtime);
        s_spi_runtime = NULL;
        s_initialized = false;
        return SHRIKEFI_ERR_SPI_WRITE;
    }

    ESP_LOGI(LINK_TAG, "ForgeFPGA runtime link handshake: probe sent 0x55, received 0x%02X",
             probe_t.rx_data[0]);

    /* A stable level across pull settings is only a line-level heuristic;
     * a short, changing beat response is needed to prove the design runs. */
    bool miso_stable = shrikefi_link_miso_stable_under_pulls();
    ESP_LOGI(LINK_TAG, "MISO Pin %d weak-pull test: %s (does not prove FPGA liveness)",
             PIN_FPGA_MISO,
             miso_stable ? "level stable; driven or externally held"
                         : "level changed; likely floating or weakly held");

    s_initialized = true;
    return SHRIKEFI_OK;
#else
    s_initialized = true;
    return SHRIKEFI_OK;
#endif
}

/* Updates systolic peak threshold on FPGA via CMD 0xD0 when v2.0 is active. */
shrikefi_err_t shrikefi_set_threshold(uint8_t threshold) {
    s_sim_reg_th = threshold;
#ifdef ESP_PLATFORM
    if (s_initialized && s_spi_runtime != NULL) {
        if (!shrikefi_spi_lock(50u)) {
            return SHRIKEFI_ERR_TIMEOUT;
        }
        esp_err_t ret = ESP_OK;
        if (s_fpga_v2_ready) {
            uint8_t tx[2] = { SHRIKEFI_CMD_SET_THRESHOLD, threshold };
            uint8_t rx[2] = { 0u, 0u };
            ret = shrikefi_spi_frame_locked(tx, rx, sizeof(tx));
        }
        shrikefi_spi_unlock();
        if (ret != ESP_OK) {
            return SHRIKEFI_ERR_SPI_WRITE;
        }
    }
#endif
    return SHRIKEFI_OK;
}

/* Note: Red optical samples are currently software-buffered on the MCU host.
 * The ForgeFPGA hardware SPI link processes the IR optical stream on MOSI. */
shrikefi_err_t shrikefi_write_red_sample(uint8_t sample) {
#ifdef ESP_PLATFORM
    s_last_filtered_red = sample;
#else
    s_sim_reg_red = sample;
#endif
    return SHRIKEFI_OK;
}

#ifdef ESP_PLATFORM
/* One 8-bit full-duplex transfer with manual CS. Used for the post-beat IBI
 * burst; the RTL gates these dummy MOSI bytes out of the filter. */
static uint8_t shrikefi_spi_xfer_raw(uint8_t tx) {
    if (s_spi_runtime == NULL) return 0;
    spi_transaction_t t;
    memset(&t, 0, sizeof(t));
    t.length = 8;
    t.flags = SPI_TRANS_USE_TXDATA | SPI_TRANS_USE_RXDATA;
    t.tx_data[0] = tx;
    gpio_set_level((gpio_num_t)PIN_FPGA_SS, 0);
    esp_err_t ret = spi_device_transmit(s_spi_runtime, &t);
    gpio_set_level((gpio_num_t)PIN_FPGA_SS, 1);
    return (ret == ESP_OK) ? t.rx_data[0] : 0;
}
#endif

shrikefi_err_t shrikefi_write_ir_sample(uint8_t sample) {
#ifdef ESP_PLATFORM
    if (!s_initialized || s_spi_runtime == NULL) {
        return SHRIKEFI_ERR_TIMEOUT;
    }
    if (!shrikefi_spi_lock(20u)) {
        return SHRIKEFI_ERR_TIMEOUT;
    }

    spi_transaction_t t;
    memset(&t, 0, sizeof(t));
    t.length = 8;
    t.flags = SPI_TRANS_USE_TXDATA | SPI_TRANS_USE_RXDATA;
    t.tx_data[0] = sample;

    gpio_set_level((gpio_num_t)PIN_FPGA_SS, 0);
    esp_err_t ret = spi_device_transmit(s_spi_runtime, &t);
    gpio_set_level((gpio_num_t)PIN_FPGA_SS, 1);

    if (ret != ESP_OK) {
        shrikefi_spi_unlock();
        return SHRIKEFI_ERR_SPI_WRITE;
    }

    uint8_t rx = t.rx_data[0];
    uint8_t tx = sample;
    s_last_filtered_ir = rx & 0x7F;
    bool beat = ((rx >> 7) & 1) != 0;
    bool beat_edge = (beat && !s_last_beat);
    uint32_t fpga_ibi = 0u;
    bool fpga_ibi_valid = false;

    if (beat_edge) {
        /* Keep SPI2 mutex held across the 5-byte 0xC3 IBI burst so Core 1 NPU
         * commands cannot interleave mid-burst. */
        uint8_t m0 = shrikefi_spi_xfer_raw(0x00);
        if (m0 == 0xC3u) {
            uint8_t b1 = shrikefi_spi_xfer_raw(0x00);
            uint8_t b2 = shrikefi_spi_xfer_raw(0x00);
            uint8_t b3 = shrikefi_spi_xfer_raw(0x00);
            uint8_t b4 = shrikefi_spi_xfer_raw(0x00);
            fpga_ibi = ((uint32_t)b1 << 24) | ((uint32_t)b2 << 16) |
                       ((uint32_t)b3 << 8)  | (uint32_t)b4;
            /* 30-250 bpm -> 0.24-2.0 s -> 12M-100M cycles at 50 MHz. */
            fpga_ibi_valid = (fpga_ibi >= 12000000u && fpga_ibi <= 100000000u);
        }
    }
    shrikefi_spi_unlock();

    /* Logging and beat bookkeeping happen outside the SPI2 mutex. */
#ifndef SHRIKEFI_LINK_FULL_RATE_LOG
#define SHRIKEFI_LINK_FULL_RATE_LOG 0
#endif
#if defined(CONFIG_SHRIKEFI_STREAM_PPG) && CONFIG_SHRIKEFI_STREAM_PPG
    static int s_dbg_cnt = 0;
#if SHRIKEFI_LINK_FULL_RATE_LOG
    printf("FG %d %u %u %u\n", s_dbg_cnt, tx, rx & 0x7F, (rx >> 7) & 1);
    fflush(stdout);
#else
    if ((s_dbg_cnt % 25) == 0) {
        printf("FG %d %u %u %u\n", s_dbg_cnt, tx, rx & 0x7F, (rx >> 7) & 1);
        fflush(stdout);
    }
#endif
    s_dbg_cnt++;
#else
    (void)tx;
#endif /* CONFIG_SHRIKEFI_STREAM_PPG */

    if (beat_edge) {
        uint64_t now_us = esp_timer_get_time();
        if (fpga_ibi_valid) {
            s_sim_ibi = fpga_ibi;              /* cycle-accurate */
            s_beat_detected_latched = true;
        } else if (s_last_beat_time_us > 0 && now_us > s_last_beat_time_us) {
            uint32_t delta_us = (uint32_t)(now_us - s_last_beat_time_us);
            s_sim_ibi = delta_us * 50u;        /* 50 MHz cycles */
            s_beat_detected_latched = true;
        }
        s_last_beat_time_us = now_us;
        ESP_LOGI(LINK_TAG,
                 "[FPGA ACCEL] Systolic crest detected! Filtered=%d | IBI %s=%lu cycles",
                 s_last_filtered_ir, fpga_ibi_valid ? "FPGA" : "timer",
                 (unsigned long)s_sim_ibi);
    }
    s_last_beat = beat;
#else
    s_sim_reg_ir = sample;
#endif
    return SHRIKEFI_OK;
}

uint8_t shrikefi_read_filtered_red(void) {
#ifdef ESP_PLATFORM
    return s_last_filtered_red;
#else
    return s_sim_reg_red;
#endif
}

uint8_t shrikefi_read_filtered_ir(void) {
#ifdef ESP_PLATFORM
    return s_last_filtered_ir;
#else
    return s_sim_reg_ir;
#endif
}

uint32_t shrikefi_read_ibi_cycles(void) {
#ifdef ESP_PLATFORM
    return s_sim_ibi;
#else
    return s_sim_ibi;
#endif
}

void shrikefi_clear_irq(void) {
#ifdef ESP_PLATFORM
    s_beat_detected_latched = false;
#else
    s_sim_irq = false;
#endif
}

bool shrikefi_is_beat_detected(void) {
#ifdef ESP_PLATFORM
    return s_beat_detected_latched;
#else
    return s_sim_irq;
#endif
}

void shrikefi_link_reset_beat_tracking(void) {
#ifdef ESP_PLATFORM
    s_last_beat_time_us = 0;
    s_last_beat = false;
    s_beat_detected_latched = false;
    s_sim_ibi = 0;
#else
    s_sim_ibi = 0;
    s_sim_irq = false;
#endif
}

shrikefi_err_t shrikefi_fpga_flash_init(void) {
#ifdef ESP_PLATFORM
    ESP_LOGI(LINK_TAG, "=========================================================");
    ESP_LOGI(LINK_TAG, "  Programming Renesas ForgeFPGA SLG47910 via SPI2        ");
    ESP_LOGI(LINK_TAG, "  Bitstream: FPGA_bitstream_MCU.bin (%lu bytes)          ",
             (unsigned long)forgefpga_bitstream_length);
    ESP_LOGI(LINK_TAG, "  Internal Shrike-Fi Pins: PWR=%d EN=%d SS=%d MOSI=%d SCK=%d MISO=%d",
             PIN_FPGA_PWR, PIN_FPGA_EN, PIN_FPGA_SS, PIN_FPGA_MOSI, PIN_FPGA_SCK, PIN_FPGA_MISO);
    ESP_LOGI(LINK_TAG, "=========================================================");

    /* 1. Configure PWR, EN, SS as outputs */
    gpio_config_t out_conf = {
        .intr_type = GPIO_INTR_DISABLE,
        .mode = GPIO_MODE_OUTPUT,
        .pin_bit_mask = (1ULL << PIN_FPGA_PWR) | (1ULL << PIN_FPGA_EN) | (1ULL << PIN_FPGA_SS),
        .pull_down_en = 0,
        .pull_up_en = 0
    };
    esp_err_t gpio_ret = gpio_config(&out_conf);
    if (gpio_ret != ESP_OK) {
        ESP_LOGE(LINK_TAG, "FPGA control GPIO configuration failed (err %d)", gpio_ret);
        return SHRIKEFI_ERR_TIMEOUT;
    }

    /* 2. Initialize SPI bus on SPI2_HOST */
    spi_bus_config_t buscfg = {
        .miso_io_num = PIN_FPGA_MISO,
        .mosi_io_num = PIN_FPGA_MOSI,
        .sclk_io_num = PIN_FPGA_SCK,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .max_transfer_sz = 4096,
    };

    spi_device_interface_config_t devcfg = {
        .clock_speed_hz = 16000000, /* 16 MHz flashing (Official Web_FPGA_programmer.ino SPI_CLOCK) */
        .mode = 0,                  /* SPI Mode 0 */
        .spics_io_num = -1,         /* Manual CS control during bitstream boot */
        .queue_size = 1,
    };

    spi_device_handle_t spi;
    esp_err_t ret = spi_bus_initialize(SPI2_HOST, &buscfg, SPI_DMA_CH_AUTO);
    if (ret != ESP_OK && ret != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(LINK_TAG, "SPI bus initialize failed (err %d)", ret);
        shrikefi_fpga_power_down();
        return SHRIKEFI_ERR_TIMEOUT;
    }

    ret = spi_bus_add_device(SPI2_HOST, &devcfg, &spi);
    if (ret != ESP_OK) {
        ESP_LOGE(LINK_TAG, "SPI bus add device failed (err %d)", ret);
        shrikefi_fpga_power_down();
        return SHRIKEFI_ERR_TIMEOUT;
    }

    /* 3. Reset FPGA per Vicharak official Web_FPGA_programmer.ino reference:
     *    PWR=0, EN=0, SS=1 -> delay 3ms
     *    PWR=1, EN=1, SS=0 -> delay 10ms (boot mode latch)
     *    SS=1              -> delay 1ms
     *
     * These use esp_rom_delay_us, NOT vTaskDelay(pdMS_TO_TICKS(..)). At
     * CONFIG_FREERTOS_HZ=200 a tick is 5 ms, so pdMS_TO_TICKS is integer
     * division: pdMS_TO_TICKS(2) is ZERO ticks and vTaskDelay(0) is only a
     * yield. The boot-mode latch window was therefore
     * not being held on any boot, deterministically, which is exactly the kind
     * of intermittent FPGA-programming failure that is worst to debug. Same
     * reasoning as bme280.c's sub-tick waits. */
    gpio_set_level((gpio_num_t)PIN_FPGA_PWR, 0);
    gpio_set_level((gpio_num_t)PIN_FPGA_EN, 0);
    gpio_set_level((gpio_num_t)PIN_FPGA_SS, 1);
    esp_rom_delay_us(3000);

    gpio_set_level((gpio_num_t)PIN_FPGA_PWR, 1);
    gpio_set_level((gpio_num_t)PIN_FPGA_EN, 1);
    gpio_set_level((gpio_num_t)PIN_FPGA_SS, 0);
    esp_rom_delay_us(10000);

    gpio_set_level((gpio_num_t)PIN_FPGA_SS, 1);
    esp_rom_delay_us(1000);

    /* 4. Stream bitstream in 256-byte chunks with SS toggling LOW/HIGH per chunk */
    uint8_t *dma_chunk = (uint8_t *)heap_caps_malloc(256, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
    if (!dma_chunk) {
        ESP_LOGE(LINK_TAG, "Failed to allocate 256B DMA chunk buffer!");
        spi_bus_remove_device(spi);
        shrikefi_fpga_power_down();
        return SHRIKEFI_ERR_TIMEOUT;
    }

    uint32_t offset = 0;
    while (offset < forgefpga_bitstream_length) {
        uint32_t chunk_len = forgefpga_bitstream_length - offset;
        if (chunk_len > 256) chunk_len = 256;

        memcpy(dma_chunk, &forgefpga_bitstream[offset], chunk_len);

        spi_transaction_t t;
        memset(&t, 0, sizeof(t));
        t.length = chunk_len * 8; /* in bits */
        t.tx_buffer = dma_chunk;
        t.rx_buffer = NULL;

        gpio_set_level((gpio_num_t)PIN_FPGA_SS, 0);
        ret = spi_device_transmit(spi, &t);
        gpio_set_level((gpio_num_t)PIN_FPGA_SS, 1);

        if (ret != ESP_OK) {
            ESP_LOGE(LINK_TAG, "Bitstream transmission failed at offset %lu (err %d)",
                     (unsigned long)offset, ret);
            heap_caps_free(dma_chunk);
            spi_bus_remove_device(spi);
            shrikefi_fpga_power_down();
            return SHRIKEFI_ERR_SPI_WRITE;
        }

        offset += chunk_len;
    }

    /* 5. Allow FPGA to start User Mode */
    heap_caps_free(dma_chunk);
    vTaskDelay(pdMS_TO_TICKS(50));

    ESP_LOGI(LINK_TAG, "ForgeFPGA SLG47910 configuration COMPLETE! (%lu bytes loaded)",
             (unsigned long)forgefpga_bitstream_length);

    /* Release bitstream flasher device from bus, preserving SPI2_HOST for runtime communication */
    spi_bus_remove_device(spi);

    return SHRIKEFI_OK;
#else
    /* Host / simulation build: no FPGA to configure. */
    return SHRIKEFI_OK;
#endif
}

/* =========================================================================
 * VALOR v2.0 Coprocessor Protocol (CMD 0xA0 / 0xB0 / 0xC0 / 0xC1)
 * ========================================================================= */

bool shrikefi_fpga_parse_status_reply(const uint8_t rx[4], shrikefi_fpga_status_t *out) {
    if (rx == NULL || out == NULL) {
        return false;
    }
    memset(out, 0, sizeof(*out));
    out->magic      = rx[1];
    out->status_raw = rx[2];
    out->version    = rx[3];

    if (out->magic != SHRIKEFI_FPGA_MAGIC_ID) {
        return false;
    }
    if ((out->status_raw & SHRIKEFI_STATUS_FAMILY_MASK) != SHRIKEFI_STATUS_FAMILY_VAL) {
        return false;
    }
    if (out->version < SHRIKEFI_FPGA_PROTO_V2) {
        return false;
    }

    out->npu_present    = true;
    out->wdt_tripped    = ((out->status_raw & SHRIKEFI_STATUS_WDT_TRIPPED) != 0u);
    out->weights_loaded = ((out->status_raw & SHRIKEFI_STATUS_WEIGHTS_OK)  != 0u);
    out->nn_busy        = ((out->status_raw & SHRIKEFI_STATUS_NN_BUSY)     != 0u);
    out->nn_done        = ((out->status_raw & SHRIKEFI_STATUS_NN_DONE)     != 0u);
    return true;
}

bool shrikefi_fpga_verify_nn_reply(const uint8_t rx[8], uint8_t out_q[3],
                                   uint16_t *hw_cycles, bool *wdt_tripped) {
    if (rx == NULL || out_q == NULL) {
        return false;
    }
    const uint8_t st = rx[1];
    if ((st & SHRIKEFI_STATUS_FAMILY_MASK) != SHRIKEFI_STATUS_FAMILY_VAL) {
        return false;
    }
    /* Must report nn_done == 1 and nn_busy == 0 */
    if (((st & SHRIKEFI_STATUS_NN_DONE) == 0u) ||
        ((st & SHRIKEFI_STATUS_NN_BUSY) != 0u)) {
        return false;
    }
    const uint8_t expected_crc = (uint8_t)(rx[1] ^ rx[2] ^ rx[3] ^ rx[4] ^ rx[5] ^ rx[6]);
    if (expected_crc != rx[7]) {
        return false;
    }
    out_q[0] = rx[2];
    out_q[1] = rx[3];
    out_q[2] = rx[4];
    if (hw_cycles != NULL) {
        *hw_cycles = (uint16_t)(((uint16_t)rx[5] << 8) | (uint16_t)rx[6]);
    }
    if (wdt_tripped != NULL) {
        *wdt_tripped = ((st & SHRIKEFI_STATUS_WDT_TRIPPED) != 0u);
    }
    return true;
}

shrikefi_err_t shrikefi_fpga_probe_status(shrikefi_fpga_status_t *out) {
    if (out == NULL) {
        return SHRIKEFI_ERR_INVALID_ARG;
    }
    memset(out, 0, sizeof(*out));
#ifdef ESP_PLATFORM
    if (!s_initialized || s_spi_runtime == NULL) {
        return SHRIKEFI_ERR_TIMEOUT;
    }
    if (!shrikefi_spi_lock(50u)) {
        return SHRIKEFI_ERR_TIMEOUT;
    }
    const uint8_t tx[4] = { SHRIKEFI_CMD_STATUS, 0u, 0u, 0u };
    uint8_t rx[4]       = { 0u, 0u, 0u, 0u };
    esp_err_t ret = shrikefi_spi_frame_locked(tx, rx, sizeof(tx));
    bool valid = false;
    if (ret == ESP_OK) {
        valid = shrikefi_fpga_parse_status_reply(rx, out);
        /* Only latch readiness upward on valid replies so a single transient
         * runtime probe glitch cannot permanently disable the NPU. */
        if (valid && out->npu_present) {
            s_fpga_v2_ready = true;
            if (out->weights_loaded) {
                s_fpga_weights_loaded = true;
            }
        }
    }
    shrikefi_spi_unlock();

    if (ret != ESP_OK) {
        return SHRIKEFI_ERR_SPI_WRITE;
    }
    return valid ? SHRIKEFI_OK : SHRIKEFI_ERR_FPGA_NOT_DETECTED;
#else
    return SHRIKEFI_ERR_FPGA_NOT_DETECTED;
#endif
}

#ifdef ESP_PLATFORM
static shrikefi_err_t shrikefi_fpga_stream_bram_bank(uint8_t bank, const uint8_t *data, size_t len) {
    const size_t chunk_max = 64u;
    uint8_t frame[3u + 64u];

    for (size_t off = 0u; off < len; off += chunk_max) {
        size_t n = len - off;
        if (n > chunk_max) {
            n = chunk_max;
        }
        frame[0] = SHRIKEFI_CMD_BRAM_WRITE;
        frame[1] = (uint8_t)((((off >> 8) & 1u) << 7) | (bank & 1u));
        frame[2] = (uint8_t)(off & 0xFFu);
        memcpy(&frame[3], &data[off], n);

        if (!shrikefi_spi_lock(50u)) {
            return SHRIKEFI_ERR_TIMEOUT;
        }
        esp_err_t ret = shrikefi_spi_frame_locked(frame, NULL, 3u + n);
        shrikefi_spi_unlock();
        if (ret != ESP_OK) {
            return SHRIKEFI_ERR_SPI_WRITE;
        }
    }
    return SHRIKEFI_OK;
}
#endif

shrikefi_err_t shrikefi_fpga_load_nn_weights(void) {
#ifdef ESP_PLATFORM
    if (!s_initialized || s_spi_runtime == NULL) {
        return SHRIKEFI_ERR_TIMEOUT;
    }
    shrikefi_err_t err = shrikefi_fpga_stream_bram_bank(0u, nn_fpga_bram0_image, NN_FPGA_BRAM0_BYTES);
    if (err != SHRIKEFI_OK) {
        return err;
    }
    err = shrikefi_fpga_stream_bram_bank(1u, nn_fpga_bram1_image, NN_FPGA_BRAM1_ACTIVE_BYTES);
    if (err != SHRIKEFI_OK) {
        return err;
    }
    shrikefi_fpga_status_t st;
    err = shrikefi_fpga_probe_status(&st);
    if (err != SHRIKEFI_OK || !st.weights_loaded) {
        if (shrikefi_spi_lock(50u)) {
            s_fpga_weights_loaded = false;
            shrikefi_spi_unlock();
        }
        return SHRIKEFI_ERR_SPI_WRITE;
    }
    return SHRIKEFI_OK;
#else
    return SHRIKEFI_ERR_FPGA_NOT_DETECTED;
#endif
}

shrikefi_err_t shrikefi_fpga_nn_predict_u8(const uint8_t in_q[6], uint8_t out_q[3],
                                           uint16_t *hw_cycles, bool *wdt_tripped) {
    if (in_q == NULL || out_q == NULL) {
        return SHRIKEFI_ERR_INVALID_ARG;
    }
#ifdef ESP_PLATFORM
    if (!s_initialized || s_spi_runtime == NULL) {
        return SHRIKEFI_ERR_FPGA_NOT_DETECTED;
    }
    if (!shrikefi_spi_lock(50u)) {
        return SHRIKEFI_ERR_TIMEOUT;
    }
    if (!s_fpga_v2_ready || !s_fpga_weights_loaded) {
        shrikefi_spi_unlock();
        return SHRIKEFI_ERR_FPGA_NOT_DETECTED;
    }

    uint8_t run_tx[8];
    run_tx[0] = SHRIKEFI_CMD_NN_RUN;
    memcpy(&run_tx[1], in_q, 6u);
    run_tx[7] = 0x00u;

    esp_err_t ret = shrikefi_spi_frame_locked(run_tx, NULL, sizeof(run_tx));
    if (ret != ESP_OK) {
        shrikefi_spi_unlock();
        return SHRIKEFI_ERR_SPI_WRITE;
    }

    /* Hardware NPU executes constant-time 6,460 cycles (129.20 us @ 50 MHz). */
    esp_rom_delay_us(200);

    const uint8_t rd_tx[8] = { SHRIKEFI_CMD_NN_READ, 0u, 0u, 0u, 0u, 0u, 0u, 0u };
    uint8_t rd_rx[8]       = { 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u };
    ret = shrikefi_spi_frame_locked(rd_tx, rd_rx, sizeof(rd_tx));
    shrikefi_spi_unlock();

    if (ret != ESP_OK) {
        return SHRIKEFI_ERR_SPI_WRITE;
    }
    if (!shrikefi_fpga_verify_nn_reply(rd_rx, out_q, hw_cycles, wdt_tripped)) {
        return SHRIKEFI_ERR_SPI_WRITE;
    }
    return SHRIKEFI_OK;
#else
    (void)hw_cycles;
    (void)wdt_tripped;
    return SHRIKEFI_ERR_FPGA_NOT_DETECTED;
#endif
}

shrikefi_err_t shrikefi_fpga_nn_predict(float bpm, float rmssd, float spo2,
                                        float temp_c, float humidity_pct, float pm25,
                                        nn_output_t *out, uint16_t *hw_cycles,
                                        bool *wdt_tripped) {
    if (out == NULL) {
        return SHRIKEFI_ERR_INVALID_ARG;
    }
    memset(out, 0, sizeof(*out));

    uint8_t in_q[6];
    if (!nn_quantize_inputs_u8(bpm, rmssd, spo2,
                               temp_c, humidity_pct, pm25, in_q)) {
        return SHRIKEFI_ERR_INVALID_ARG;
    }

    uint8_t out_q[3] = { 0u, 0u, 0u };
    shrikefi_err_t err = shrikefi_fpga_nn_predict_u8(in_q, out_q, hw_cycles, wdt_tripped);
    if (err != SHRIKEFI_OK) {
        return err;
    }
    nn_dequantize_outputs_u8(out_q, &nn_quant_params, out);
    return out->valid ? SHRIKEFI_OK : SHRIKEFI_ERR_INVALID_ARG;
}
