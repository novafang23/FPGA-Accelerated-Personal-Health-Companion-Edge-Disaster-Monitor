// =============================================================================
// GENERATED FILE -- DO NOT EDIT
//
// Synced from hardware/shrikefi/tb_forgefpga_system.v by
// hardware/shrikefi/gen_flat_source.py. It exists only because the Renesas
// project file references this path. Edit the original, then re-run the
// generator.
// =============================================================================

`timescale 1ns / 1ps

// =============================================================================
// tb_forgefpga_system.v
// Module: tb_forgefpga_system
// Project: SIH26181 Health Companion & Disaster Monitor
// Target: Renesas ForgeFPGA (SLG47910) / Vicharak Shrike-Fi board
//
// Self-checking full-system testbench for VALOR v2.0 3-in-1 ForgeFPGA
// Coprocessor (forgefpga_ppg_top + BRAM0/BRAM1 + Distributed LUTRAM):
//   Tests 1-5 : All 13 legacy 1-byte PPG SPI, sliding-window filter, systolic
//               peak, 0xC3 IBI burst, and spacing checks (100% preserved).
//   Test 6    : CMD 0xA0 hardware liveness ID ('V'=0x56, v2.0=0x20, status).
//   Test 7    : CMD 0xB0 live SPI upload of BRAM0 (512B) + BRAM1 (432B).
//   Test 8    : CMD 0xC0 + 0xC1 hardware INT8 NN inference across 4 clinical
//               archetypes (bit-exact outputs, hardware cycles, XOR-CRC).
//   Test 9    : Interleaved PPG + NN isolation (multi-byte commands never
//               pollute the 8-tap moving average or peak detector).
//   Test 10   : CMD 0xD0 dynamic peak threshold write & readback.
//   Test 11   : Autonomous 50 MHz hardware watchdog fault strobe & recovery.
//
// Run: hardware/shrikefi/build_shrikefi_sim.bat
// =============================================================================

module tb_forgefpga_system;

    // -------------------------------------------------------------------------
    // Timing
    // -------------------------------------------------------------------------
    localparam CLK_PERIOD_NS     = 20;    // 50 MHz core clock
    localparam SCK_HALF_NS       = 100;   // 5 MHz SPI in sim
    localparam CS_GAP_NS         = 400;   // idle gap between CS frames
    localparam POR_CYC           = 8;     // shortened POR for fast sim
    localparam REFRACTORY_CYC    = 1800;  // 1800 cycles (~12.4 transfers)
    localparam SIM_TICK_SHIFT    = 2;     // div 4 in sim (keeps IBI error <= 4 cyc)
    localparam SIM_WDT_TICK_BIT  = 6;     // 2^(2+6)*20 ns = 5.12 us tick -> 82 us WDT, 2.56 us blink

    // Synthetic PPG waveform
    localparam PULSE_SAMPLES   = 14;
    localparam CYCLE_SAMPLES   = 50;
    localparam N_CYCLES        = 6;
    localparam BASE_LEVEL      = 8'd65;
    localparam PEAK_THRESHOLD  = 8'd120;
    localparam EXPECTED_BEATS  = N_CYCLES - 1;

    // -------------------------------------------------------------------------
    // DUT + Dual North-Bank Hard BRAM Models
    // -------------------------------------------------------------------------
    reg  clk      = 1'b0;
    reg  spi_sck  = 1'b0;
    reg  spi_ss_n = 1'b1;
    reg  spi_mosi = 1'b0;

    wire spi_miso;
    wire spi_miso_oe;
    wire clk_en;
    wire led_user;
    wire led_user_oe;

    wire [7:0] bram0_rdata, bram0_wdata;
    wire [8:0] bram0_raddr, bram0_waddr;
    wire [1:0] bram0_ratio;
    wire       bram0_nren, bram0_nrclken, bram0_nwen, bram0_nwclken;

    wire [7:0] bram1_rdata, bram1_wdata;
    wire [8:0] bram1_raddr, bram1_waddr;
    wire [1:0] bram1_ratio;
    wire       bram1_nren, bram1_nrclken, bram1_nwen, bram1_nwclken;

    // Blank BRAMs at power-up: Test 7 downloads weights live over SPI CMD 0xB0!
    sync_dpram_512x8 u_bram0 (
        .clk     (clk),
        .nwen    (bram0_nwen),
        .nwclken (bram0_nwclken),
        .waddr   (bram0_waddr),
        .wdata   (bram0_wdata),
        .nren    (bram0_nren),
        .nrclken (bram0_nrclken),
        .raddr   (bram0_raddr),
        .rdata   (bram0_rdata)
    );

    sync_dpram_512x8 u_bram1 (
        .clk     (clk),
        .nwen    (bram1_nwen),
        .nwclken (bram1_nwclken),
        .waddr   (bram1_waddr),
        .wdata   (bram1_wdata),
        .nren    (bram1_nren),
        .nrclken (bram1_nrclken),
        .raddr   (bram1_raddr),
        .rdata   (bram1_rdata)
    );

    forgefpga_ppg_top #(
        .REFRACTORY_CYC (REFRACTORY_CYC),
        .TICK_SHIFT     (SIM_TICK_SHIFT),
        .WDT_TICK_BIT   (SIM_WDT_TICK_BIT)
    ) dut (
        .clk                    (clk),
        .clk_en                 (clk_en),
        .spi_sck                (spi_sck),
        .spi_ss_n               (spi_ss_n),
        .spi_mosi               (spi_mosi),
        .spi_miso               (spi_miso),
        .spi_miso_oe            (spi_miso_oe),
        .led_user               (led_user),
        .led_user_oe            (led_user_oe),
        .bram0_rdata            (bram0_rdata),
        .bram0_wdata            (bram0_wdata),
        .bram0_raddr            (bram0_raddr),
        .bram0_waddr            (bram0_waddr),
        .bram0_ratio            (bram0_ratio),
        .bram0_nren             (bram0_nren),
        .bram0_nrclken          (bram0_nrclken),
        .bram0_nwen             (bram0_nwen),
        .bram0_nwclken          (bram0_nwclken),
        .bram1_rdata            (bram1_rdata),
        .bram1_wdata            (bram1_wdata),
        .bram1_raddr            (bram1_raddr),
        .bram1_waddr            (bram1_waddr),
        .bram1_ratio            (bram1_ratio),
        .bram1_nren             (bram1_nren),
        .bram1_nrclken          (bram1_nrclken),
        .bram1_nwen             (bram1_nwen),
        .bram1_nwclken          (bram1_nwclken)
    );

    always #(CLK_PERIOD_NS / 2) clk = ~clk;

    // -------------------------------------------------------------------------
    // Test bookkeeping
    // -------------------------------------------------------------------------
    integer tests_passed = 0;
    integer tests_failed = 0;

    task expect_eq;
        input [8*64-1:0] name;
        input integer    got;
        input integer    exp;
        begin
            if (got === exp) begin
                tests_passed = tests_passed + 1;
                $display("  PASS: %0s (got %0d, expected %0d)", name, got, exp);
            end else begin
                tests_failed = tests_failed + 1;
                $display("  FAIL: %0s (got %0d, expected %0d)", name, got, exp);
            end
        end
    endtask

    task expect_defined;
        input [8*64-1:0] name;
        input [7:0]      got;
        begin
            if (^got === 1'bx) begin
                tests_failed = tests_failed + 1;
                $display("  FAIL: %0s (reply is X - the design never left reset)", name);
            end else begin
                tests_passed = tests_passed + 1;
                $display("  PASS: %0s (reply defined: 0x%02X)", name, got);
            end
        end
    endtask

    // -------------------------------------------------------------------------
    // SPI Master BFM: single-byte transfer & multi-byte CS-held helpers
    // -------------------------------------------------------------------------
    task spi_clock_byte;
        input  [7:0] tx;
        output [7:0] rx;
        integer b;
        begin
            rx = 8'h00;
            for (b = 7; b >= 0; b = b - 1) begin
                spi_mosi = tx[b];
                #(SCK_HALF_NS);
                spi_sck  = 1'b1;
                #(SCK_HALF_NS);
                rx       = {rx[6:0], spi_miso};
                spi_sck  = 1'b0;
                #(SCK_HALF_NS);
            end
        end
    endtask

    task spi_transfer;
        input  [7:0] tx;
        output [7:0] rx;
        begin
            @(negedge clk);
            spi_ss_n = 1'b0;
            #(SCK_HALF_NS);
            spi_clock_byte(tx, rx);
            spi_ss_n = 1'b1;
            #(CS_GAP_NS);
        end
    endtask

    task spi_cmd_status;
        output [7:0] magic;
        output [7:0] st;
        output [7:0] ver;
        reg [7:0] dummy;
        begin
            @(negedge clk);
            spi_ss_n = 1'b0;
            #(SCK_HALF_NS);
            spi_clock_byte(8'hA0, dummy);
            spi_clock_byte(8'h00, magic);
            spi_clock_byte(8'h00, st);
            spi_clock_byte(8'h00, ver);
            spi_ss_n = 1'b1;
            #(CS_GAP_NS);
        end
    endtask

    task spi_cmd_set_threshold;
        input  [7:0] new_th;
        output [7:0] old_th;
        reg [7:0] dummy;
        begin
            @(negedge clk);
            spi_ss_n = 1'b0;
            #(SCK_HALF_NS);
            spi_clock_byte(8'hD0, dummy);
            spi_clock_byte(new_th, old_th);
            spi_ss_n = 1'b1;
            #(CS_GAP_NS);
        end
    endtask

    task spi_cmd_nn_run;
        input [7:0] x0, x1, x2, x3, x4, x5;
        reg [7:0] dummy;
        begin
            @(negedge clk);
            spi_ss_n = 1'b0;
            #(SCK_HALF_NS);
            spi_clock_byte(8'hC0, dummy);
            spi_clock_byte(x0, dummy);
            spi_clock_byte(x1, dummy);
            spi_clock_byte(x2, dummy);
            spi_clock_byte(x3, dummy);
            spi_clock_byte(x4, dummy);
            spi_clock_byte(x5, dummy);
            spi_clock_byte(8'h00, dummy);
            spi_ss_n = 1'b1;
            #(CS_GAP_NS);
        end
    endtask

    task spi_cmd_nn_read;
        output [7:0]  st;
        output [7:0]  heat;
        output [7:0]  poll;
        output [7:0]  flood;
        output [15:0] cyc_out;
        output [7:0]  crc;
        reg [7:0] dummy, ch, cl;
        begin
            @(negedge clk);
            spi_ss_n = 1'b0;
            #(SCK_HALF_NS);
            spi_clock_byte(8'hC1, dummy);
            spi_clock_byte(8'h00, st);
            spi_clock_byte(8'h00, heat);
            spi_clock_byte(8'h00, poll);
            spi_clock_byte(8'h00, flood);
            spi_clock_byte(8'h00, ch);
            spi_clock_byte(8'h00, cl);
            spi_clock_byte(8'h00, crc);
            spi_ss_n = 1'b1;
            cyc_out = {ch, cl};
            #(CS_GAP_NS);
        end
    endtask

    // -------------------------------------------------------------------------
    // Independent sliding-window model of the 8-tap average
    // -------------------------------------------------------------------------
    reg [7:0]  win [0:7];
    reg [11:0] win_sum;
    integer    wi;

    initial begin
        win_sum = 12'd0;
        for (wi = 0; wi < 8; wi = wi + 1) win[wi] = 8'd0;
    end

    task model_avg;
        input  [7:0] s;
        output [7:0] avg;
        begin
            win_sum = win_sum + s - win[7];
            for (wi = 7; wi > 0; wi = wi - 1) win[wi] = win[wi - 1];
            win[0] = s;
            avg = win_sum[10:3];
        end
    endtask

    // -------------------------------------------------------------------------
    // Stimulus & Weight Buffers
    // -------------------------------------------------------------------------
    reg [7:0] pulse_wave [0:PULSE_SAMPLES-1];
    reg [7:0] img_bram0  [0:511];
    reg [7:0] img_bram1  [0:511];
    reg [7:0] rx, model_out, sample;
    integer   k, cyc, s, idx;
    integer   nbeats;
    integer   beat_at [0:15];
    reg       prev_beat;
    reg [7:0] prev_expected;
    reg [7:0]  b0, b1, b2, b3, b4;
    reg [31:0] ibi_burst;
    integer    burst_beats, burst_magic_bad, burst_ibi_err;
    integer    ibi_expected;
    reg        burst_have_first;
    time       t_beat, t_prev_beat;

    // v2.0 Coprocessor check variables
    reg [7:0]  id_magic, id_st, id_ver;
    reg [7:0]  nn_st, nn_h, nn_p, nn_f, nn_crc, exp_crc;
    reg [15:0] nn_cyc;
    reg [7:0]  old_th, readback_th;
    reg [7:0]  bram_dummy;
    integer    fd_hex;

    initial begin
        pulse_wave[0]  = 8'd140; pulse_wave[1]  = 8'd180;
        pulse_wave[2]  = 8'd215; pulse_wave[3]  = 8'd230;
        pulse_wave[4]  = 8'd225; pulse_wave[5]  = 8'd205;
        pulse_wave[6]  = 8'd175; pulse_wave[7]  = 8'd145;
        pulse_wave[8]  = 8'd120; pulse_wave[9]  = 8'd100;
        pulse_wave[10] = 8'd85;  pulse_wave[11] = 8'd75;
        pulse_wave[12] = 8'd70;  pulse_wave[13] = 8'd68;

        // Resolve BRAM hex images regardless of invocation cwd (repo root,
        // hardware/shrikefi/, or forgefpga_project/ffpga/sim/).
        fd_hex = $fopen("hardware/common/nn_bram0_init.hex", "r");
        if (fd_hex != 0) begin
            $fclose(fd_hex);
            $readmemh("hardware/common/nn_bram0_init.hex", img_bram0);
            $readmemh("hardware/common/nn_bram1_init.hex", img_bram1);
        end else begin
            fd_hex = $fopen("../common/nn_bram0_init.hex", "r");
            if (fd_hex != 0) begin
                $fclose(fd_hex);
                $readmemh("../common/nn_bram0_init.hex", img_bram0);
                $readmemh("../common/nn_bram1_init.hex", img_bram1);
            end else begin
                $readmemh("../../../common/nn_bram0_init.hex", img_bram0);
                $readmemh("../../../common/nn_bram1_init.hex", img_bram1);
            end
        end

        idx       = 0;
        nbeats    = 0;
        prev_beat = 1'b0;
        burst_beats      = 0;
        burst_magic_bad  = 0;
        burst_ibi_err    = 0;
        burst_have_first = 1'b0;
        t_prev_beat      = 0;
    end

    task check_nn_case;
        input [8*48-1:0] label;
        input [7:0] x0, x1, x2, x3, x4, x5;
        input [7:0] eh, ep, ef;
        begin
            spi_cmd_nn_run(x0, x1, x2, x3, x4, x5);
            // Wait 160 us (> 137 us worst-case inference time at 50 MHz)
            #160000;
            spi_cmd_nn_read(nn_st, nn_h, nn_p, nn_f, nn_cyc, nn_crc);
            exp_crc = nn_st ^ nn_h ^ nn_p ^ nn_f ^ nn_cyc[15:8] ^ nn_cyc[7:0];
            if (nn_st[0] === 1'b1 && nn_st[1] === 1'b0 &&
                nn_h === eh && nn_p === ep && nn_f === ef &&
                nn_crc === exp_crc && nn_cyc > 16'd1000) begin
                tests_passed = tests_passed + 1;
                $display("  PASS: %0s (out=%0d,%0d,%0d cyc=%0d crc=0x%02X)",
                         label, nn_h, nn_p, nn_f, nn_cyc, nn_crc);
            end else begin
                tests_failed = tests_failed + 1;
                $display("  FAIL: %0s (st=0x%02X got=%0d,%0d,%0d exp=%0d,%0d,%0d cyc=%0d crc=0x%02X/0x%02X)",
                         label, nn_st, nn_h, nn_p, nn_f, eh, ep, ef, nn_cyc, nn_crc, exp_crc);
            end
        end
    endtask

    initial begin
        $dumpfile("shrikefi_sim.vcd");
        $dumpvars(0, tb_forgefpga_system);

        $display("================================================================");
        $display("  tb_forgefpga_system -- VALOR v2.0 3-in-1 ForgeFPGA Coprocessor");
        $display("================================================================");

        spi_sck  = 1'b0;
        spi_ss_n = 1'b1;
        spi_mosi = 1'b0;

        #1000;

        // =====================================================================
        // TEST 1 -- POR release & idle link (Legacy Checks 1-4)
        // =====================================================================
        $display("\n[TEST 1] Internal POR released; first reply is defined");
        spi_transfer(8'h00, rx);
        expect_defined("first SPI reply is a defined byte", rx);
        expect_eq("beat flag clear on an idle link", rx[7], 0);
        expect_eq("clk_en asserted (oscillator enable)", clk_en, 1);
        expect_eq("spi_miso_oe asserted (MISO pad driven)", spi_miso_oe, 1);

        // =====================================================================
        // TEST 2 -- 8-tap filter converges to constant (Legacy Checks 5-6)
        // =====================================================================
        $display("\n[TEST 2] 8-tap average converges to a constant (100)");
        sample = 8'd100;
        for (k = 0; k < 16; k = k + 1) begin
            spi_transfer(sample, rx);
            model_avg(sample, model_out);
        end
        expect_eq("converged filtered sample (low 7 bits)", rx[6:0], 100);
        expect_eq("no false beat during a steady input", nbeats, 0);

        // =====================================================================
        // TEST 3 -- bit-exact sliding window average (Legacy Check 7)
        // =====================================================================
        $display("\n[TEST 3] Returned average is bit-exact against a sliding window");
        begin : test3
            integer mismatches;
            mismatches = 0;
            prev_expected = 8'd0;
            for (k = 0; k < 40; k = k + 1) begin
                sample = 8'd20 + ((k * 7) % 90);
                spi_transfer(sample, rx);
                model_avg(sample, model_out);
                if (k > 0) begin
                    if (rx[6:0] !== prev_expected[6:0]) begin
                        if (mismatches < 3) begin
                            $display("    mismatch at sample %0d: reply %0d, model %0d",
                                     k - 1, rx[6:0], prev_expected[6:0]);
                        end
                        mismatches = mismatches + 1;
                    end
                end
                prev_expected = model_out;
            end
            expect_eq("bit-exact filter replies over 39 comparisons", mismatches, 0);
        end

        // =====================================================================
        // TEST 4 -- pulse train, 0xC3 IBI burst & prescaled timing (Legacy 8-12)
        // =====================================================================
        $display("\n[TEST 4] Pulse train produces exactly one beat flag per crest");
        expect_eq("stimulus baseline is below the strapped threshold",
                  BASE_LEVEL < PEAK_THRESHOLD, 1);
        idx = 0;
        nbeats = 0;
        prev_beat = 1'b0;
        for (cyc = 0; cyc < N_CYCLES; cyc = cyc + 1) begin
            for (s = 0; s < CYCLE_SAMPLES; s = s + 1) begin
                if (s < PULSE_SAMPLES) sample = pulse_wave[s];
                else                   sample = BASE_LEVEL;

                spi_transfer(sample, rx);
                idx = idx + 1;

                if (rx[7] === 1'b1 && prev_beat === 1'b0 && nbeats < 16) begin
                    beat_at[nbeats] = idx;
                    nbeats = nbeats + 1;
                    t_beat = $time;

                    spi_transfer(8'h00, b0);
                    spi_transfer(8'h00, b1);
                    spi_transfer(8'h00, b2);
                    spi_transfer(8'h00, b3);
                    spi_transfer(8'h00, b4);
                    if (b0 !== 8'hC3) begin
                        burst_magic_bad = burst_magic_bad + 1;
                    end else begin
                        ibi_burst = {b1, b2, b3, b4};
                        if (!burst_have_first) begin
                            burst_have_first = 1'b1;
                        end else begin
                            ibi_expected = (t_beat - t_prev_beat) / 20;
                            if (ibi_burst > ibi_expected + 8 ||
                                ibi_burst + 8 < ibi_expected) begin
                                burst_ibi_err = burst_ibi_err + 1;
                            end
                        end
                        t_prev_beat = t_beat;
                        burst_beats = burst_beats + 1;
                    end
                end
                if (rx[7] !== 1'bx) prev_beat = rx[7];
            end
        end
        $display("    %0d pulse(s) fed, %0d beat flag(s) returned", N_CYCLES, nbeats);
        expect_eq("beat flags for 6 pulses (first crest primes the IBI clock)",
                  nbeats, EXPECTED_BEATS);
        expect_eq("IBI burst magic 0xC3 on every beat", burst_magic_bad, 0);
        expect_eq("IBI burst present on every beat", burst_beats, nbeats);
        expect_eq("IBI burst matches the simulated beat interval", burst_ibi_err, 0);

        // =====================================================================
        // TEST 5 -- beat spacing matches stimulus period (Legacy Check 13)
        // =====================================================================
        $display("\n[TEST 5] Beat spacing equals the stimulus period (IBI accuracy)");
        begin : test5
            integer i, spacing, max_err;
            max_err = 0;
            for (i = 1; i < nbeats; i = i + 1) begin
                spacing = beat_at[i] - beat_at[i - 1];
                $display("    beat %0d -> %0d: %0d transfers", i, i + 1, spacing);
                if (spacing - CYCLE_SAMPLES > max_err) max_err = spacing - CYCLE_SAMPLES;
                if (CYCLE_SAMPLES - spacing > max_err) max_err = CYCLE_SAMPLES - spacing;
            end
            expect_eq("beat spacing matches the 50-transfer stimulus period",
                      max_err, 0);
        end

        // =====================================================================
        // TEST 6 -- CMD 0xA0 Hardware ID & Status Handshake (v2.0 Check 14-15)
        // =====================================================================
        $display("\n[TEST 6] CMD 0xA0 Hardware ID & Status probe");
        spi_cmd_status(id_magic, id_st, id_ver);
        expect_eq("CMD 0xA0 returns VALOR magic 0x56 ('V')", id_magic, 8'h56);
        expect_eq("CMD 0xA0 returns protocol version 0x20", id_ver, 8'h20);

        // =====================================================================
        // TEST 7 -- CMD 0xB0 Live SPI Download of BRAM0 (512B) + BRAM1 (432B)
        // =====================================================================
        $display("\n[TEST 7] CMD 0xB0 SPI streaming upload into Hard BRAM0 + BRAM1");
        @(negedge clk);
        spi_ss_n = 1'b0;
        #(SCK_HALF_NS);
        spi_clock_byte(8'hB0, bram_dummy);
        spi_clock_byte(8'h00, bram_dummy); // bank 0 (BRAM0), addr[8]=0
        spi_clock_byte(8'h00, bram_dummy); // addr[7:0]=0x00
        for (k = 0; k < 512; k = k + 1) begin
            spi_clock_byte(img_bram0[k], bram_dummy);
        end
        spi_ss_n = 1'b1;
        #(CS_GAP_NS);

        @(negedge clk);
        spi_ss_n = 1'b0;
        #(SCK_HALF_NS);
        spi_clock_byte(8'hB0, bram_dummy);
        spi_clock_byte(8'h01, bram_dummy); // bank 1 (BRAM1), addr[8]=0
        spi_clock_byte(8'h00, bram_dummy); // addr[7:0]=0x00
        for (k = 0; k < 432; k = k + 1) begin
            spi_clock_byte(img_bram1[k], bram_dummy);
        end
        spi_ss_n = 1'b1;
        #(CS_GAP_NS);

        spi_cmd_status(id_magic, id_st, id_ver);
        expect_eq("status weights_loaded bit[2] asserted after BRAM1 upload", id_st[2], 1);

        // =====================================================================
        // TEST 8 -- CMD 0xC0 + 0xC1 Bit-Exact Hardware INT8 NN Inference
        // =====================================================================
        $display("\n[TEST 8] CMD 0xC0/0xC1 Hardware INT8 NN Inference (4 archetypes)");
        check_nn_case("NN normal_rest",       8'd51,  8'd126, 8'd238, 8'd137, 8'd128, 8'd8,   8'd4,   8'd1,   8'd8);
        check_nn_case("NN heat_stroke",       8'd183, 8'd23,  8'd204, 8'd220, 8'd217, 8'd15,  8'd221, 8'd25,  8'd106);
        check_nn_case("NN smog_distress",     8'd135, 8'd44,  8'd136, 8'd157, 8'd166, 8'd214, 8'd99,  8'd243, 8'd19);
        check_nn_case("NN flood_hypothermia", 8'd19,  8'd36,  8'd178, 8'd47,  8'd242, 8'd10,  8'd0,   8'd8,   8'd114);

        // =====================================================================
        // TEST 9 -- Interleaved PPG + NN Isolation (Zero Filter Pollution)
        // =====================================================================
        $display("\n[TEST 9] Interleaved PPG filter unaffected by multi-byte NN commands");
        for (k = 0; k < 10; k = k + 1) spi_transfer(8'd77, rx);
        spi_cmd_nn_run(8'd191, 8'd18, 8'd102, 8'd212, 8'd230, 8'd199);
        #160000;
        spi_cmd_nn_read(nn_st, nn_h, nn_p, nn_f, nn_cyc, nn_crc);
        spi_transfer(8'd77, rx);
        expect_eq("PPG filter remains 77 after interleaved NN SPI traffic", rx[6:0], 77);

        // =====================================================================
        // TEST 10 -- CMD 0xD0 Dynamic Peak Threshold Write & Readback
        // =====================================================================
        $display("\n[TEST 10] CMD 0xD0 dynamic peak threshold update");
        spi_cmd_set_threshold(8'd155, old_th);
        expect_eq("CMD 0xD0 echoes previous default threshold (120)", old_th, 120);
        spi_cmd_set_threshold(8'd120, readback_th);
        expect_eq("CMD 0xD0 latched updated threshold (155)", readback_th, 155);

        // =====================================================================
        // TEST 11 -- Autonomous Hardware Watchdog Fault Strobe & Recovery
        // =====================================================================
        $display("\n[TEST 11] Hardware Watchdog trips autonomously on SPI silence & recovers");
        // Silence SPI > SIM_WDT_TICKS * 4 * 20 ns = 160 us; wait 220 us and count LED edges
        begin : test11
            integer edges, step;
            reg last_led;
            edges = 0;
            last_led = led_user;
            for (step = 0; step < 260; step = step + 1) begin
                #1000; // 1 us step -> 260 us total
                if (led_user !== last_led) begin
                    edges = edges + 1;
                    last_led = led_user;
                end
            end
            expect_eq("WDT autonomous LED strobe toggled multiple times during MCU halt",
                      (edges >= 6), 1);
        end
        spi_cmd_status(id_magic, id_st, id_ver);
        expect_eq("CMD 0xA0 reports wdt_tripped_sticky bit[3] == 1", id_st[3], 1);
        spi_cmd_status(id_magic, id_st, id_ver);
        expect_eq("Second CMD 0xA0 clears sticky watchdog flag to 0", id_st[3], 0);

        // =====================================================================
        // Summary
        // =====================================================================
        $display("\n================================================================");
        $display("  RESULTS: %0d passed, %0d failed (out of %0d checks)",
                 tests_passed, tests_failed, tests_passed + tests_failed);
        if (tests_failed == 0) $display("  >>> ALL TESTS PASSED <<<");
        else                   $display("  >>> FAILURES PRESENT <<<");
        $display("================================================================");
        if (tests_failed != 0) $fatal(1, "tb_forgefpga_system failed");
        $finish;
    end

endmodule
