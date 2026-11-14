# ==============================================================================
# Main Component for ShrikeFi Health Companion
# ==============================================================================

set(CORE_DIR "${CMAKE_CURRENT_LIST_DIR}/../../core")
set(SHRIKEFI_DIR "${CMAKE_CURRENT_LIST_DIR}/..")

# ── Optional local WiFi credentials ──────────────────────────────────────────
# wifi_credentials.h is gitignored, so a fresh clone does not have it. Resolve
# the WiFi mode HERE and report it, rather than probing in C source: an in-source
# __has_include() probe was found to evaluate false under this build's include
# flags even when the header existed, silently dropping the credentials and
# compiling the offline path with no error. Configure-time detection also means
# the mode is visible in the build log instead of being a silent surprise.
#
# NOTE: this is evaluated at configure time. After creating or deleting
# wifi_credentials.h, run `idf.py reconfigure` (or `idf.py fullclean`) so the
# mode is re-read. The firmware also logs the mode it actually booted with, so a
# stale configure can never be mistaken for a working WiFi setup.
# (file(GLOB ... CONFIGURE_DEPENDS) would re-check automatically but is rejected
#  in ESP-IDF's script-mode component pass.)
if(EXISTS "${SHRIKEFI_DIR}/wifi_credentials.h")
    set(SHRIKEFI_WIFI_MODE "WiFi + MQTT ENABLED (credentials from wifi_credentials.h)")
    set(SHRIKEFI_WIFI_MODE_DEF "SHRIKEFI_HAVE_WIFI_CREDENTIALS=1")
elseif(DEFINED CONFIG_SHRIKEFI_WIFI_SSID AND NOT CONFIG_SHRIKEFI_WIFI_SSID STREQUAL "")
    set(SHRIKEFI_WIFI_MODE "WiFi + MQTT ENABLED (credentials from menuconfig/sdkconfig)")
    set(SHRIKEFI_WIFI_MODE_DEF "SHRIKEFI_WIFI_FROM_KCONFIG=1")
else()
    set(SHRIKEFI_WIFI_MODE "OFFLINE edge mode - WiFi/MQTT disabled (no credentials configured)")
    set(SHRIKEFI_WIFI_MODE_DEF "SHRIKEFI_WIFI_OFFLINE=1")
endif()
message(STATUS "ShrikeFi: ${SHRIKEFI_WIFI_MODE}")

idf_component_register(
    SRCS 
        "${SHRIKEFI_DIR}/main_shrikefi.c"
        "${SHRIKEFI_DIR}/shrikefi_link_driver.c"
        "${SHRIKEFI_DIR}/esp32_i2c_hal.c"
        "${SHRIKEFI_DIR}/max30102.c"
        "${SHRIKEFI_DIR}/bme280.c"
        # Clinical skin-temperature probe (TI TMP117, +/-0.1 C). The driver was
        # missing entirely: the pads existed, the docs described the part, and
        # nothing ever read it.
        "${SHRIKEFI_DIR}/tmp117.c"
        # Per-session core-offset calibration against an oral reference. A
        # fingertip probe cannot report core temperature without one.
        "${SHRIKEFI_DIR}/skin_calib.c"
        "${CORE_DIR}/skin_thermal.c"
        "${SHRIKEFI_DIR}/pms5003.c"
        "${SHRIKEFI_DIR}/ssd1306.c"
        "${CORE_DIR}/hrv_analysis.c"
        "${CORE_DIR}/spo2_engine.c"
        "${CORE_DIR}/disaster_risk_engine.c"
        # The device runs the INT8 model only. nn_risk_model.c (the float32
        # reference and its 2.5 kB of weights) has no caller on the device:
        # disaster_assess_nn() is only used by the Zynq simulation, the host
        # test and the Win32 dashboard as the reference the INT8 output is
        # compared against. Leaving it out keeps the shipped image honest about
        # what it contains (619 bytes of INT8 weights, not 3 kB) and drops the
        # dead payload. NN_ENABLE_FLOAT32_MODEL=0 compiles out the matching
        # float32 entry point in disaster_risk_engine.c.
        "${CORE_DIR}/nn_risk_model_int8.c"
        "${CORE_DIR}/pm25_correction.c"
        # 24-hour PM2.5 averaging. The EPA AQI is defined on a 24-h mean, not on
        # the 60 s rolling mean the correction publishes, so the standards-based
        # number needs its own accumulator.
        "${CORE_DIR}/pm25_aqi_avg.c"
        "${CORE_DIR}/clinical_vitals_engine.c"
        # Both of these were written and unit-exercised in the host harness but
        # were never added here, so on the device NEWS2 ran with its respiratory
        # rate defaulted to 14 and signal quality ungated. See the comment above
        # ppg_update_respiration_and_sqi() in main_shrikefi.c.
        "${CORE_DIR}/ppg_respiratory_rate.c"
        "${CORE_DIR}/ppg_baseline_rr.c"
        "${CORE_DIR}/ppg_sqi.c"
        # Barometric pressure trend -> storm advisory (T3.1). Pure arithmetic, so
        # the windowing and the least-squares fit are host-testable.
        "${CORE_DIR}/pressure_trend.c"
        # FPGA crystal frequency estimator from (ibi_cycles, ibi_us) beat pairs.
        "${CORE_DIR}/fpga_clock_est.c"
        # Emergency assist state machine (requirement 6). Deliberately free of
        # hardware and FreeRTOS so firmware/zynq/test_disaster_risk_engine.c can
        # exercise its timers on the host.
        "${SHRIKEFI_DIR}/sos.c"
        # SoftAP + local status page (T1.3). The JSON formatter inside it is
        # ESP-free so the host test suite can check the wire format.
        "${SHRIKEFI_DIR}/web_status.c"
        # Hardware bring-up self-test evaluator (host-testable + console command).
        "${SHRIKEFI_DIR}/bringup.c"
        # Deployment location in NVS (T1.4). The sanitising and form decoding are
        # ESP-free so the host suite can check what actually gets stored.
        "${SHRIKEFI_DIR}/location.c"
        # Generic GNSS (u-blox NEO-M8N & Quectel L89HS) UART2 Driver & NMEA-0183 Parser
        "${SHRIKEFI_DIR}/gnss_nmea.c"
        "${SHRIKEFI_DIR}/gps_l89hs.c"
        # MPU6050 6-Axis IMU Driver (I2C) & 3-Stage Biomechanical Fall Detection Engine
        "${SHRIKEFI_DIR}/mpu6050.c"
        "${SHRIKEFI_DIR}/fall_detect.c"
    INCLUDE_DIRS 
        "${SHRIKEFI_DIR}"
        "${CORE_DIR}"
    REQUIRES 
        driver
        freertos
        log
        esp_wifi
        esp_netif
        nvs_flash
        mqtt
        esp_http_server
)

target_sources(${COMPONENT_LIB} PRIVATE "${SHRIKEFI_DIR}/wifi_mqtt_manager.c")

target_compile_definitions(${COMPONENT_LIB} PRIVATE ${SHRIKEFI_WIFI_MODE_DEF})

# INT8-only model on the device (see the SRCS comment above).
target_compile_definitions(${COMPONENT_LIB} PRIVATE NN_ENABLE_FLOAT32_MODEL=0)

execute_process(
    COMMAND git rev-parse --short HEAD
    WORKING_DIRECTORY "${CMAKE_CURRENT_LIST_DIR}"
    OUTPUT_VARIABLE GIT_COMMIT_HASH
    OUTPUT_STRIP_TRAILING_WHITESPACE
    ERROR_QUIET
)
if(NOT GIT_COMMIT_HASH)
    set(GIT_COMMIT_HASH "7963e41")
endif()
target_compile_definitions(${COMPONENT_LIB} PRIVATE GIT_COMMIT_HASH="${GIT_COMMIT_HASH}")

# ── On -Wundef ───────────────────────────────────────────────────────────────
# This component has been bitten three times by a configuration decision that
# failed silently: an in-source __has_include() probe that evaluated false with
# the header present, a bitstream Kconfig option that quietly turned the FPGA
# path off on any checkout whose sdkconfig predated it, and
# " #if CONFIG_SHRIKEFI_STREAM_PPG " - where an option absent from sdkconfig.h
# makes the identifier 0, compiling the whole PPG/FG stream out silently.
#
# -Wundef is the obvious guard against that third class, and it was tried here.
# It is NOT enabled, deliberately: ESP-IDF's own headers trip it 24 times
# (esp_log_config.h, esp_log_color.h, esp_log_timestamp.h, esp_timer.h,
# hal/uart_types.h, driver/uart.h - mostly BOOTLOADER_BUILD, NON_OS_BUILD and
# SOC_UART_LP_NUM), all reported through this component because IDF passes its
# includes with -I rather than -isystem. A genuine finding would be buried in
# that noise, and the build would no longer be warning-clean.
#
# The actual fix is to never test a bare CONFIG_* in #if. Both sites now read
#   #if defined(CONFIG_SHRIKEFI_STREAM_PPG) && CONFIG_SHRIKEFI_STREAM_PPG
# and silently-absent options must not be the mechanism a feature depends on.
