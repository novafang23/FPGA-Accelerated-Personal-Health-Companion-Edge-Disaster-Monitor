@echo off
title "ShrikeFi Host Test (AI & Multi-Sensor Simulation)"
cd /d "%~dp0"
echo ================================================================
echo   Compiling ShrikeFi Host Test with GCC...
echo ================================================================
gcc -Wall -Wextra -Werror -pedantic -std=c11 -I. -I../../firmware/core -o "%TEMP%\shrikefi_host.exe" main_shrikefi.c shrikefi_link_driver.c esp32_i2c_hal.c max30102.c bme280.c tmp117.c skin_calib.c bringup.c pms5003.c gnss_nmea.c gps_l89hs.c mpu6050.c fall_detect.c ssd1306.c ../../firmware/core/hrv_analysis.c ../../firmware/core/spo2_engine.c ../../firmware/core/disaster_risk_engine.c ../../firmware/core/nn_risk_model.c ../../firmware/core/nn_risk_model_int8.c ../../firmware/core/pm25_correction.c ../../firmware/core/pm25_aqi_avg.c ../../firmware/core/clinical_vitals_engine.c ../../firmware/core/ppg_sqi.c ../../firmware/core/ppg_respiratory_rate.c ../../firmware/core/ppg_baseline_rr.c ../../firmware/core/pressure_trend.c ../../firmware/core/skin_thermal.c ../../firmware/core/fpga_clock_est.c location.c sos.c web_status.c -lm
if %errorlevel% neq 0 (
    echo [ERROR] Compilation failed!
    if not "%1"=="--no-pause" if "%CI%"=="" pause
    exit /b 1
)
echo [OK] Compilation successful. Running test...
echo.
"%TEMP%\shrikefi_host.exe"
echo.
if not "%1"=="--no-pause" if "%CI%"=="" pause

echo ================================================================
echo   STATUS-JSON VALIDITY (the dashboard does JSON.parse on this)
echo ================================================================
gcc -Wall -Wextra -Werror -pedantic -std=c11 -I. -I../../firmware/core -o "%TEMP%\valor_json_test.exe" test_status_json.c web_status.c location.c sos.c skin_calib.c -lm
if %errorlevel% neq 0 (
    echo [ERROR] JSON validity test failed to compile!
    exit /b 1
)
"%TEMP%\valor_json_test.exe"
if %errorlevel% neq 0 (
    echo [ERROR] status.json is not valid JSON - the dashboard will show RECONNECTING
    exit /b 1
)

echo ================================================================
echo   CLINICAL BIOMARKER INDICES (Moran PSI ^& PM2.5 autonomic strain)
echo ================================================================
gcc -Wall -Wextra -Werror -pedantic -std=c11 -I../../firmware/core -o "%TEMP%\test_moran_aha.exe" ^
  ../../firmware/core/test_moran_aha.c ../../firmware/core/disaster_risk_engine.c ^
  ../../firmware/core/nn_risk_model.c ../../firmware/core/nn_risk_model_int8.c ^
  ../../firmware/core/hrv_analysis.c ../../firmware/core/pm25_correction.c ^
  ../../firmware/core/clinical_vitals_engine.c ../../firmware/core/spo2_engine.c ^
  ../../firmware/core/ppg_sqi.c ../../firmware/core/ppg_respiratory_rate.c ^
  ../../firmware/core/ppg_baseline_rr.c ../../firmware/core/pressure_trend.c ^
  ../../firmware/core/skin_thermal.c -lm
if %errorlevel% neq 0 (
    echo [ERROR] Clinical biomarker test failed to compile!
    exit /b 1
)
"%TEMP%\test_moran_aha.exe"
if %errorlevel% neq 0 (
    echo [ERROR] Moran PSI / AHA strain regression - see failures above
    exit /b 1
)

echo ================================================================
echo   POST-TAPEOUT CORE ^& BRING-UP UNIT TESTS
echo ================================================================
gcc -Wall -Wextra -Wdouble-promotion -Werror -pedantic -std=c11 -I../../firmware/core -o "%TEMP%\test_skin_thermal.exe" ../../firmware/core/test_skin_thermal.c ../../firmware/core/skin_thermal.c -lm
if %errorlevel% neq 0 (
    echo [ERROR] test_skin_thermal failed to compile!
    exit /b 1
)
"%TEMP%\test_skin_thermal.exe"
if %errorlevel% neq 0 (
    echo [ERROR] test_skin_thermal regression - see failures above
    exit /b 1
)

gcc -Wall -Wextra -Wdouble-promotion -Werror -pedantic -std=c11 -I../../firmware/core -o "%TEMP%\test_spo2_cal.exe" ../../firmware/core/test_spo2_cal.c ../../firmware/core/spo2_engine.c -lm
if %errorlevel% neq 0 (
    echo [ERROR] test_spo2_cal failed to compile!
    exit /b 1
)
"%TEMP%\test_spo2_cal.exe"
if %errorlevel% neq 0 (
    echo [ERROR] test_spo2_cal regression - see failures above
    exit /b 1
)

gcc -Wall -Wextra -Wdouble-promotion -Werror -pedantic -std=c11 -I../../firmware/core -o "%TEMP%\test_fpga_clock_est.exe" ../../firmware/core/test_fpga_clock_est.c ../../firmware/core/fpga_clock_est.c -lm
if %errorlevel% neq 0 (
    echo [ERROR] test_fpga_clock_est failed to compile!
    exit /b 1
)
"%TEMP%\test_fpga_clock_est.exe"
if %errorlevel% neq 0 (
    echo [ERROR] test_fpga_clock_est regression - see failures above
    exit /b 1
)

gcc -Wall -Wextra -Wdouble-promotion -Werror -pedantic -std=c11 -I. -o "%TEMP%\test_bringup.exe" test_bringup.c bringup.c
if %errorlevel% neq 0 (
    echo [ERROR] test_bringup failed to compile!
    exit /b 1
)
"%TEMP%\test_bringup.exe"
if %errorlevel% neq 0 (
    echo [ERROR] test_bringup regression - see failures above
    exit /b 1
)

echo ================================================================
echo   FORGEFPGA v2.0 NPU BRIDGE ^& CRC PROTOCOL TESTS
echo ================================================================
gcc -Wall -Wextra -Wdouble-promotion -Werror -pedantic -std=c11 -I. -I../../firmware/core -o "%TEMP%\test_fpga_nn_bridge.exe" ^
  test_fpga_nn_bridge.c shrikefi_link_driver.c esp32_i2c_hal.c ^
  ../../firmware/core/disaster_risk_engine.c ../../firmware/core/nn_risk_model.c ^
  ../../firmware/core/nn_risk_model_int8.c ../../firmware/core/hrv_analysis.c ^
  ../../firmware/core/pm25_correction.c ../../firmware/core/pressure_trend.c -lm
if %errorlevel% neq 0 (
    echo [ERROR] test_fpga_nn_bridge failed to compile!
    exit /b 1
)
"%TEMP%\test_fpga_nn_bridge.exe"
if %errorlevel% neq 0 (
    echo [ERROR] test_fpga_nn_bridge regression - see failures above
    exit /b 1
)
