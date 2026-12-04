`timescale 1ns / 1ps

// =============================================================================
// forgefpga_ppg_top.v — VALOR v2.0 3-in-1 Edge Coprocessor for SLG47910
//
// Ultra-compact architecture for the 140-CLB / 1,120-LUT5 Renesas ForgeFPGA:
//   1. Real-time PPG DSP (8-tap boxcar + prescaled crest-timestamp detector
//      with dynamic SPI threshold via CMD 0xD0).
//   2. Pure-Verilog INT8 TinyML Accelerator (6->24->16->3, 0 DSP, 0 FPU)
//      using 2 hard North BRAMs (BRAM0/BRAM1) + 64x8 inferred RAM64X1D LUTRAM.
//   3. CPU-Independent Hardware Watchdog (~2.68 s timeout on 50 MHz OSC_CLK)
//      driving an autonomous ~6 Hz fault strobe on blue LED D12 if MCU halts.
// =============================================================================

(* top *)
module forgefpga_ppg_top #(
    parameter integer CLK_FREQ_HZ    = 50_000_000,
    parameter integer REFRACTORY_CYC = 12_500_000, // 250 ms at 50 MHz
    parameter integer TICK_SHIFT     = 16,         // /65536 = 1.31 ms tick (2 in sim)
    parameter integer WDT_TICK_BIT   = 7           // 2^(16+7)/50M = 167.8 ms tick (6 in sim)
)(
    // System Clock (internal 50 MHz OSC_CLK)
    (* iopad_external_pin, clkbuf_inhibit *) input  wire        clk,
    (* iopad_external_pin *)                 output wire        clk_en,

    // 4-Wire SPI Target Interface to ESP32-S3
    (* iopad_external_pin *) input  wire        spi_sck,       // PIN_16 <- ESP32 GPIO12
    (* iopad_external_pin *) input  wire        spi_ss_n,      // PIN_17 <- ESP32 GPIO10
    (* iopad_external_pin *) input  wire        spi_mosi,      // PIN_18 <- ESP32 GPIO11
    (* iopad_external_pin *) output wire        spi_miso,      // PIN_19 -> ESP32 GPIO13
    (* iopad_external_pin *) output wire        spi_miso_oe,   // output enable for PIN_19

    // Observable Hardware Output (Blue User LED D12)
    (* iopad_external_pin *) output reg         led_user,      // PIN_7: beat / WDT fault
    (* iopad_external_pin *) output wire        led_user_oe,   // output enable for PIN_7

    // Hard BRAM0 (512x8): W1, b1/b2/b3 int16 LE, M1..M3, 256B Sigmoid LUT
    // Note: North BRAM clocks (CLK_t[0:0]_N_out0/1) bind directly to `clk` in
    // ForgeFPGA Workshop I/O Planner (matching Renesas AN-011 / AN-FG-015).
    (* iopad_external_pin *) input  wire [7:0]  bram0_rdata,
    (* iopad_external_pin *) output wire [7:0]  bram0_wdata,
    (* iopad_external_pin *) output wire [8:0]  bram0_raddr,
    (* iopad_external_pin *) output wire [8:0]  bram0_waddr,
    (* iopad_external_pin *) output wire [1:0]  bram0_ratio,
    (* iopad_external_pin *) output wire        bram0_nren,
    (* iopad_external_pin *) output wire        bram0_nrclken,
    (* iopad_external_pin *) output reg         bram0_nwen,
    (* iopad_external_pin *) output wire        bram0_nwclken,

    // Hard BRAM1 (512x8): W2, W3
    (* iopad_external_pin *) input  wire [7:0]  bram1_rdata,
    (* iopad_external_pin *) output wire [7:0]  bram1_wdata,
    (* iopad_external_pin *) output wire [8:0]  bram1_raddr,
    (* iopad_external_pin *) output wire [8:0]  bram1_waddr,
    (* iopad_external_pin *) output wire [1:0]  bram1_ratio,
    (* iopad_external_pin *) output wire        bram1_nren,
    (* iopad_external_pin *) output wire        bram1_nrclken,
    (* iopad_external_pin *) output reg         bram1_nwen,
    (* iopad_external_pin *) output wire        bram1_nwclken
);

    // -------------------------------------------------------------------------
    // Static enables & BRAM shared write bus
    // -------------------------------------------------------------------------
    assign clk_en                 = 1'b1;
    assign led_user_oe            = 1'b1;
    assign spi_miso_oe            = 1'b1;

    assign bram0_ratio            = 2'b00;
    assign bram0_nrclken          = bram0_nren;
    assign bram0_nwclken          = bram0_nwen;

    assign bram1_ratio            = 2'b00;
    assign bram1_nrclken          = bram1_nren;
    assign bram1_nwclken          = bram1_nwen;

    // -------------------------------------------------------------------------
    // Internal Power-On Reset (registered glitch-free rst_n, 8 cycles = 160 ns)
    // -------------------------------------------------------------------------
    reg [2:0] por_cnt = 3'd0;
    reg       rst_n   = 1'b0;

    always @(posedge clk) begin
        if (!(&por_cnt)) begin
            por_cnt <= por_cnt + 3'd1;
        end
        rst_n <= (&por_cnt);
    end

    // -------------------------------------------------------------------------
    // 1. SPI Target Submodule (Mode 0, Multi-Byte CS-Framed)
    // -------------------------------------------------------------------------
    wire [7:0] rx_data;
    wire       rx_valid;
    reg  [7:0] tx_data_mux;
    wire       spi_miso_oe_internal;
    wire       tx_data_hold_internal;
    wire       ss_n_sync;

    spi_target #(
        .WIDTH(8)
    ) u_spi_target (
        .i_clk           (clk),
        .i_rst_n         (rst_n),
        .i_enable        (1'b1),
        .i_ss_n          (spi_ss_n),
        .i_sck           (spi_sck),
        .i_mosi          (spi_mosi),
        .o_miso          (spi_miso),
        .o_miso_oe       (spi_miso_oe_internal),
        .o_rx_data       (rx_data),
        .o_rx_data_valid (rx_valid),
        .i_tx_data       (tx_data_mux),
        .o_tx_data_hold  (tx_data_hold_internal),
        .o_ss_n_sync     (ss_n_sync)
    );

    reg ss_n_prev;
    always @(posedge clk or negedge rst_n) begin
        if (!rst_n) ss_n_prev <= 1'b1;
        else        ss_n_prev <= ss_n_sync;
    end
    wire ss_rising  = (!ss_n_prev &&  ss_n_sync);
    wire ss_falling = ( ss_n_prev && !ss_n_sync);

    // -------------------------------------------------------------------------
    // 2. PPG DSP Pipeline (8-Tap Boxcar + Prescaled Crest-Timestamp Detector)
    // -------------------------------------------------------------------------
    reg        ppg_sample_valid;
    reg  [7:0] reg_threshold;
    wire [7:0] filt_sample;
    wire       filt_valid;
    wire       beat_raw;
    wire [31:0] ibi_val;
    wire       wdt_tick_pulse;
    wire       wdt_blink_sq;

    moving_average_8tap #(
        .DATA_WIDTH(8)
    ) u_ma_filter (
        .clk        (clk),
        .rst_n      (rst_n),
        .data_valid (ppg_sample_valid),
        .data_in    (rx_data),
        .data_out   (filt_sample),
        .out_valid  (filt_valid)
    );

    ppg_peak_detector #(
        .DATA_WIDTH     (8),
        .REFRACTORY_CYC (REFRACTORY_CYC),
        .DEFAULT_THRESH (8'd120),
        .TICK_SHIFT     (TICK_SHIFT),
        .WDT_TICK_BIT   (WDT_TICK_BIT)
    ) u_peak_det (
        .clk            (clk),
        .rst_n          (rst_n),
        .sample_valid   (filt_valid),
        .sample_in      (filt_sample),
        .dyn_threshold  (reg_threshold),
        .beat_detected  (beat_raw),
        .ibi_cycles     (ibi_val),
        .wdt_tick_pulse (wdt_tick_pulse),
        .wdt_blink_sq   (wdt_blink_sq)
    );

    // -------------------------------------------------------------------------
    // 3. Hardware INT8 TinyML Accelerator (6->24->16->3, 2x BRAM + LUTRAM)
    // -------------------------------------------------------------------------
    reg        nn_in_wr_en;
    reg  [2:0] cmd_idx;
    wire [2:0] nn_in_wr_addr = cmd_idx - 3'd2; // valid cycle after rx_valid
    reg        nn_start;
    reg        nn_start_pending;
    wire       nn_busy;
    wire       nn_done;
    wire [7:0] nn_out_heat;
    wire [7:0] nn_out_poll;
    wire [7:0] nn_out_flood;
    wire [15:0] nn_cycles;

    nn_int8_accelerator u_nn_accel (
        .clk         (clk),
        .rst_n       (rst_n),
        .in_wr_en    (nn_in_wr_en),
        .in_wr_addr  (nn_in_wr_addr),
        .in_wr_data  (rx_data),
        .start       (nn_start),
        .busy        (nn_busy),
        .done        (nn_done),
        .out_heat    (nn_out_heat),
        .out_poll    (nn_out_poll),
        .out_flood   (nn_out_flood),
        .cycle_count (nn_cycles),
        .bram0_raddr (bram0_raddr),
        .bram0_nren  (bram0_nren),
        .bram0_rdata (bram0_rdata),
        .bram1_raddr (bram1_raddr),
        .bram1_nren  (bram1_nren),
        .bram1_rdata (bram1_rdata)
    );

    // -------------------------------------------------------------------------
    // 4. Ultra-Compact CS-Framed SPI Router, IBI Burst & Hardware Watchdog
    // -------------------------------------------------------------------------
    localparam [7:0] MAGIC_ID   = 8'h56; // 'V'
    localparam [7:0] PROTO_VER  = 8'h20; // v2.0
    localparam [7:0] CMD_STATUS = 8'hA0;
    localparam [7:0] CMD_BRAM_W = 8'hB0;
    localparam [7:0] CMD_NN_RUN = 8'hC0;
    localparam [7:0] CMD_NN_RES = 8'hC1;
    localparam [7:0] CMD_THRESH = 8'hD0;

    localparam [2:0]
        CT_NONE   = 3'd0,
        CT_STATUS = 3'd1,
        CT_BRAM_W = 3'd2,
        CT_NN_RUN = 3'd3,
        CT_NN_RES = 3'd4,
        CT_THRESH = 3'd5;

    reg        beat_latched;
    reg        beat_sent_this_xfer;
    reg  [2:0] burst_cnt;

    reg  [2:0] cmd_type;
    reg        bram_wr_bank;
    reg  [8:0] bram_wr_addr;
    reg        weights_loaded;
    reg        nn_done_latched;
    reg  [7:0] res_crc;          // Serial XOR CRC accumulator

    assign bram0_waddr = bram_wr_addr;
    assign bram1_waddr = bram_wr_addr;
    assign bram0_wdata = rx_data;
    assign bram1_wdata = rx_data;

    // 4-bit XNOR LFSR watchdog (15 ticks * 167.8 ms = 2.52 s, 0 CARRY4, 1 LUT2!)
    reg        wdt_armed;
    reg        wdt_fault;
    reg        wdt_tripped_sticky;
    reg  [3:0] wdt_lfsr;
    reg  [1:0] led_beats;

    wire [7:0] status_byte = {
        4'b0101,
        wdt_tripped_sticky,
        weights_loaded,
        nn_busy,
        nn_done_latched
    };

    // Single flat combinational MISO byte mux (latched inside u_spi_target.tx_shift)
    reg [7:0] idle_tx_byte;
    always @(*) begin
        case (burst_cnt)
            3'd5:    idle_tx_byte = 8'hC3;
            3'd4:    idle_tx_byte = ibi_val[31:24];
            3'd3:    idle_tx_byte = ibi_val[23:16];
            3'd2:    idle_tx_byte = ibi_val[15:8];
            3'd1:    idle_tx_byte = ibi_val[7:0];
            default: idle_tx_byte = {beat_latched, filt_sample[6:0]};
        endcase
    end

    reg [7:0] nn_res_byte;
    always @(*) begin
        case (cmd_idx)
            3'd1:    nn_res_byte = status_byte;
            3'd2:    nn_res_byte = nn_out_heat;
            3'd3:    nn_res_byte = nn_out_poll;
            3'd4:    nn_res_byte = nn_out_flood;
            3'd5:    nn_res_byte = nn_cycles[15:8];
            3'd6:    nn_res_byte = nn_cycles[7:0];
            default: nn_res_byte = res_crc;
        endcase
    end

    always @(*) begin
        if (ss_n_sync) begin
            tx_data_mux = idle_tx_byte;
        end else begin
            case (cmd_type)
                CT_STATUS: tx_data_mux = (cmd_idx == 3'd1) ? MAGIC_ID    :
                                         (cmd_idx == 3'd2) ? status_byte : PROTO_VER;
                CT_NN_RES: tx_data_mux = nn_res_byte;
                CT_THRESH: tx_data_mux = reg_threshold;
                default:   tx_data_mux = idle_tx_byte;
            endcase
        end
    end

    always @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            beat_latched        <= 1'b0;
            beat_sent_this_xfer <= 1'b0;
            burst_cnt           <= 3'd0;
            ppg_sample_valid    <= 1'b0;
            reg_threshold       <= 8'd120;
            cmd_type            <= CT_NONE;
            cmd_idx             <= 3'd0;
            bram_wr_bank        <= 1'b0;
            bram_wr_addr        <= 9'd0;
            bram0_nwen          <= 1'b1;
            bram1_nwen          <= 1'b1;
            weights_loaded      <= 1'b0;
            nn_in_wr_en         <= 1'b0;
            nn_start            <= 1'b0;
            nn_start_pending    <= 1'b0;
            nn_done_latched     <= 1'b0;
            res_crc             <= 8'd0;
            wdt_armed           <= 1'b0;
            wdt_fault           <= 1'b0;
            wdt_tripped_sticky  <= 1'b0;
            wdt_lfsr            <= 4'b0000;
            led_beats           <= 2'd0;
            led_user            <= 1'b0;
        end else begin
            ppg_sample_valid <= 1'b0;
            bram0_nwen       <= 1'b1;
            bram1_nwen       <= 1'b1;
            nn_in_wr_en      <= 1'b0;
            nn_start         <= nn_start_pending;
            nn_start_pending <= 1'b0;

            if (!bram0_nwen || !bram1_nwen) begin
                bram_wr_addr <= bram_wr_addr + 9'd1;
            end

            if (nn_done) begin
                nn_done_latched <= 1'b1;
            end

            if (beat_raw) begin
                beat_latched <= 1'b1;
                led_beats    <= 2'd3;
            end else if (ppg_sample_valid && (|led_beats)) begin
                led_beats <= led_beats - 2'd1;
            end

            // Hardware watchdog (4-bit maximal XNOR LFSR: 15 states -> 2.52 s; 0x8 is terminal)
            if (rx_valid) begin
                wdt_armed <= 1'b1;
                wdt_lfsr  <= 4'b0000;
                wdt_fault <= 1'b0;
            end else if (wdt_armed && wdt_tick_pulse) begin
                if (wdt_lfsr == 4'b1000) begin
                    wdt_fault          <= 1'b1;
                    wdt_tripped_sticky <= 1'b1;
                end else begin
                    wdt_lfsr <= {wdt_lfsr[2:0], ~(wdt_lfsr[3] ^ wdt_lfsr[2])};
                end
            end

            led_user <= wdt_fault ? wdt_blink_sq : (|led_beats);

            if (ss_falling) begin
                cmd_idx             <= 3'd0;
                cmd_type            <= CT_NONE;
                beat_sent_this_xfer <= beat_latched;
            end

            if (rx_valid) begin
                if (cmd_idx == 3'd0) begin
                    cmd_idx <= 3'd1;
                    case (rx_data)
                        CMD_STATUS: cmd_type <= CT_STATUS;
                        CMD_BRAM_W: cmd_type <= CT_BRAM_W;
                        CMD_NN_RUN: cmd_type <= CT_NN_RUN;
                        CMD_NN_RES: begin
                            cmd_type <= CT_NN_RES;
                            res_crc  <= status_byte;
                        end
                        CMD_THRESH: cmd_type <= CT_THRESH;
                        default:    cmd_type <= CT_NONE;
                    endcase
                end else begin
                    case (cmd_type)
                        CT_BRAM_W: begin
                            if (cmd_idx == 3'd1) begin
                                bram_wr_bank    <= rx_data[0];
                                bram_wr_addr[8] <= rx_data[7];
                                cmd_idx         <= 3'd2;
                            end else if (cmd_idx == 3'd2) begin
                                bram_wr_addr[7:0] <= rx_data;
                                cmd_idx           <= 3'd3;
                            end else if (!nn_busy) begin
                                bram0_nwen <=  bram_wr_bank;
                                bram1_nwen <= !bram_wr_bank;
                                if (bram_wr_bank && (bram_wr_addr == 9'h1AF)) begin
                                    weights_loaded <= 1'b1;
                                end
                            end
                        end

                        CT_NN_RUN: begin
                            if (!nn_busy && (cmd_idx <= 3'd6)) begin
                                nn_in_wr_en <= 1'b1;
                                if (cmd_idx == 3'd6) begin
                                    nn_start_pending <= 1'b1;
                                    nn_done_latched  <= 1'b0;
                                end
                                cmd_idx <= cmd_idx + 3'd1;
                            end
                        end

                        CT_NN_RES: begin
                            // Reuse nn_res_byte mux (during cmd_idx==2..6 it equals
                            // heat, poll, flood, cyc_h, cyc_l -> zero duplicate mux!)
                            if ((cmd_idx >= 3'd2) && (cmd_idx <= 3'd6)) begin
                                res_crc <= res_crc ^ nn_res_byte;
                            end
                            if (cmd_idx != 3'd7) cmd_idx <= cmd_idx + 3'd1;
                        end

                        CT_STATUS: begin
                            if (cmd_idx == 3'd3) wdt_tripped_sticky <= 1'b0;
                            if (cmd_idx != 3'd7) cmd_idx <= cmd_idx + 3'd1;
                        end

                        CT_THRESH: begin
                            if (cmd_idx == 3'd1) reg_threshold <= rx_data;
                            if (cmd_idx != 3'd7) cmd_idx <= cmd_idx + 3'd1;
                        end

                        default: begin
                            if (cmd_idx != 3'd7) cmd_idx <= cmd_idx + 3'd1;
                        end
                    endcase
                end
            end

            // End of CS frame: legacy 1-byte PPG sample + 5-byte 0xC3 IBI burst
            if (ss_rising && (cmd_idx == 3'd1)) begin
                if (burst_cnt == 3'd0) begin
                    ppg_sample_valid <= 1'b1;
                    if (beat_sent_this_xfer) begin
                        beat_latched <= 1'b0;
                        burst_cnt    <= 3'd5;
                    end
                end else begin
                    burst_cnt <= burst_cnt - 3'd1;
                end
            end
        end
    end

endmodule
