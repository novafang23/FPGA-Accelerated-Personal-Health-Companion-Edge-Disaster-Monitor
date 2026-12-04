// =============================================================================
// GENERATED FILE -- DO NOT EDIT
//
// Produced by hardware/shrikefi/gen_flat_source.py by combining
//   hardware/shrikefi/forgefpga_ppg_top.v        (the top level)
// with the shared DSP modules in hardware/common/.
//
// The Renesas ForgeFPGA Workshop needs one flat source set, which is the only
// reason this duplication exists. Edit the sources above, then re-run the
// generator. Hand-editing this file reintroduces the drift it was created to
// eliminate.
// =============================================================================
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
// ============================================================================
// From hardware/shrikefi/spi_target.v -- generated, do not edit here
// ============================================================================
`timescale 1ns / 1ps

// ---------------------------------------------------------------------------
// Submodule: Vicharak SPI Target (Slave) for Renesas ForgeFPGA
// Upgraded for multi-byte CS-framed transactions while keeping single-byte
// legacy transfers 100% cycle-for-cycle backward compatible.
// ---------------------------------------------------------------------------
module spi_target #(
    parameter CPOL = 1'b0,
    parameter CPHA = 1'b0,
    parameter WIDTH = 8,
    parameter LSB = 1'b0
)(
    input  wire             i_clk,
    input  wire             i_rst_n,
    input  wire             i_enable,
    input  wire             i_ss_n,
    input  wire             i_sck,
    input  wire             i_mosi,
    output reg              o_miso,
    output reg              o_miso_oe,
    output reg  [WIDTH-1:0] o_rx_data,
    output reg              o_rx_data_valid,
    input  wire [WIDTH-1:0] i_tx_data,
    output reg              o_tx_data_hold,
    output wire             o_ss_n_sync
);
    localparam [2:0] BIT_MAX = WIDTH[2:0] - 3'd1;

    reg [2:0] sck_sync;
    reg [1:0] ss_sync;
    reg [1:0] mosi_sync;
    reg [2:0] bit_cnt;
    reg [WIDTH-1:0] rx_shift;
    reg [WIDTH-1:0] tx_shift;

    // Edge-detect strictly on post-2-stage synchronized bits (AGENTS.md CDC rule)
    wire sck_r = (sck_sync[2:1] == 2'b01);
    wire sck_f = (sck_sync[2:1] == 2'b10);
    wire ss_n  = ss_sync[1];

    assign o_ss_n_sync = ss_n;

    always @(posedge i_clk or negedge i_rst_n) begin
        if (!i_rst_n) begin
            sck_sync  <= 3'b000;
            ss_sync   <= 2'b11;
            mosi_sync <= 2'b00;
        end else begin
            sck_sync  <= {sck_sync[1:0], i_sck};
            ss_sync   <= {ss_sync[0], i_ss_n};
            mosi_sync <= {mosi_sync[0], i_mosi};
        end
    end

    always @(posedge i_clk or negedge i_rst_n) begin
        if (!i_rst_n) begin
            bit_cnt         <= 3'd0;
            rx_shift        <= {WIDTH{1'b0}};
            tx_shift        <= {WIDTH{1'b0}};
            o_rx_data       <= {WIDTH{1'b0}};
            o_rx_data_valid <= 1'b0;
            o_miso          <= 1'b0;
            o_miso_oe       <= 1'b0;
            o_tx_data_hold  <= 1'b0;
        end else begin
            o_rx_data_valid <= 1'b0;
            if (ss_n) begin
                bit_cnt   <= 3'd0;
                tx_shift  <= i_tx_data;
                o_miso    <= (LSB) ? i_tx_data[0] : i_tx_data[WIDTH-1];
                o_miso_oe <= 1'b0;
            end else if (i_enable) begin
                o_miso_oe <= 1'b1;
                if (sck_r) begin
                    if (LSB)
                        rx_shift <= {mosi_sync[1], rx_shift[WIDTH-1:1]};
                    else
                        rx_shift <= {rx_shift[WIDTH-2:0], mosi_sync[1]};

                    bit_cnt <= bit_cnt + 3'd1;

                    if (bit_cnt == BIT_MAX) begin
                        if (LSB)
                            o_rx_data <= {mosi_sync[1], rx_shift[WIDTH-1:1]};
                        else
                            o_rx_data <= {rx_shift[WIDTH-2:0], mosi_sync[1]};
                        o_rx_data_valid <= 1'b1;
                    end
                end

                if (sck_f) begin
                    if (bit_cnt == 3'd0) begin
                        // End of byte k while SS_n remains LOW: reload i_tx_data
                        // for byte k+1 (updated >=1 cycle after o_rx_data_valid).
                        tx_shift <= i_tx_data;
                        o_miso   <= (LSB) ? i_tx_data[0] : i_tx_data[WIDTH-1];
                    end else if (LSB) begin
                        o_miso   <= tx_shift[1];
                        tx_shift <= {1'b0, tx_shift[WIDTH-1:1]};
                    end else begin
                        o_miso   <= tx_shift[WIDTH-2];
                        tx_shift <= {tx_shift[WIDTH-2:0], 1'b0};
                    end
                end
            end
        end
    end

endmodule

// ============================================================================
// From hardware/common/moving_average_8tap.v -- generated, do not edit here
// ============================================================================
module moving_average_8tap #(
    parameter DATA_WIDTH = 8
)(
    input  wire                   clk,
    input  wire                   rst_n,
    input  wire                   data_valid,
    input  wire [DATA_WIDTH-1:0]  data_in,
    output reg  [DATA_WIDTH-1:0]  data_out,
    output reg                    out_valid
);

    reg [DATA_WIDTH-1:0] shift_reg [0:7];
    reg [DATA_WIDTH+2:0] running_sum; // +3 bits prevents overflow for 8 samples
    integer i;

    wire [DATA_WIDTH+2:0] next_sum = running_sum + {3'b000, data_in} - {3'b000, shift_reg[7]};

    always @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            running_sum <= {(DATA_WIDTH+3){1'b0}};
            data_out    <= {DATA_WIDTH{1'b0}};
            out_valid   <= 1'b0;
            for (i = 0; i < 8; i = i + 1) begin
                shift_reg[i] <= {DATA_WIDTH{1'b0}};
            end
        end else if (data_valid) begin
            // Shift pipeline
            shift_reg[0] <= data_in;
            for (i = 1; i < 8; i = i + 1) begin
                shift_reg[i] <= shift_reg[i-1];
            end

            // Update sum: (Old Sum + New Sample - Oldest Sample)
            running_sum <= next_sum;
            
            // Division by 8 via 3-bit right shift
            data_out    <= next_sum[DATA_WIDTH+2:3];
            out_valid   <= 1'b1;
        end else begin
            out_valid   <= 1'b0;
        end
    end

endmodule

// ============================================================================
// From hardware/common/ppg_peak_detector.v -- generated, do not edit here
// ============================================================================
module ppg_peak_detector #(
    parameter DATA_WIDTH      = 8,
    parameter REFRACTORY_CYC  = 12_500_000, // 250 ms at 50 MHz clock
    parameter DEFAULT_THRESH  = 8'd120,     // arm level if caller ties dyn_threshold
    parameter integer TICK_SHIFT   = 0,     // 0 = exact 50 MHz cycles (Zynq); 16 = /65536 (1.31 ms, ForgeFPGA)
    parameter integer WDT_TICK_BIT = 7      // 2^(16+7)/50M = 167.8 ms WDT tick; bit 22 = ~6 Hz blink (6 in sim)
)(
    input  wire                   clk,
    input  wire                   rst_n,
    input  wire                   sample_valid,
    input  wire [DATA_WIDTH-1:0]  sample_in,
    input  wire [DATA_WIDTH-1:0]  dyn_threshold, // dynamically programmable (AXI reg / SPI cmd)
    output reg                    beat_detected,
    output reg  [31:0]            ibi_cycles,
    output wire                   wdt_tick_pulse, // shared slow tick (saves duplicate WDT counter!)
    output wire                   wdt_blink_sq    // shared ~6 Hz square wave for WDT fault LED
);

    localparam STATE_ARMED      = 2'b00;
    localparam STATE_RISING     = 2'b01;
    localparam STATE_PEAK_FOUND = 2'b10;
    localparam STATE_REFRACTORY = 2'b11;

    reg [1:0]  current_state, next_state;
    reg [DATA_WIDTH-1:0] prev_sample;
    reg [DATA_WIDTH-1:0] peak_val;         // running maximum of the current rise
    reg        first_beat_seen;            // guard: IBI is only valid from the 2nd beat
    reg        peak_cycle_valid;           // a crest has been timestamped before
    reg        prev_peak_valid;            // prev_peak_cycle holds a real crest

    // Required drop from peak_val to confirm a crest.
    //   peak > 48 : peak/4 -- 25 % (rejects dicrotic notch ripple)
    //   peak <= 48: fixed floor of 6 (weak-contact pulse)
    wire [DATA_WIDTH-1:0] crest_fall_min =
        (peak_val > 8'd48) ? (peak_val >> 2) : 8'd6;

    // Single shared subtractor + shared >= comparator across ARMED and RISING.
    //   STATE_ARMED  : diff_lhs = prev_sample -> peak_diff[DATA_WIDTH] == (sample_in > prev_sample)
    //   STATE_RISING : diff_lhs = peak_val    -> peak_diff[DATA_WIDTH] == (sample_in > peak_val)
    //                                            !peak_diff[DATA_WIDTH] && cmp_ge == crest fell
    wire [DATA_WIDTH-1:0] diff_lhs       = (current_state == STATE_ARMED) ? prev_sample : peak_val;
    wire [DATA_WIDTH:0]   peak_diff      = {1'b0, diff_lhs} - {1'b0, sample_in};
    wire                  sample_gt_lhs  = peak_diff[DATA_WIDTH];
    wire [DATA_WIDTH-1:0] cmp_lhs = (current_state == STATE_RISING) ? peak_diff[DATA_WIDTH-1:0] : sample_in;
    wire [DATA_WIDTH-1:0] cmp_rhs = (current_state == STATE_RISING) ? crest_fall_min            : dyn_threshold;
    wire                  cmp_ge  = (cmp_lhs >= cmp_rhs);
    wire                  crest_fell     = (!peak_diff[DATA_WIDTH]) && cmp_ge;
    wire                  sample_ge_thr  = cmp_ge;

    // -------------------------------------------------------------------------
    // Timebase generation:
    //   TICK_SHIFT == 0 : exact 32-bit 50 MHz cycle counters (preserves Zynq
    //                     axi_ppg_accelerator and tb_ppg_system bit-for-bit).
    //   TICK_SHIFT >  0 : unified prescaler + 12-bit tick counters + zero-LUT
    //                     bit-shift reconstruction + wrap saturation guard.
    //                     At TICK_SHIFT = 16 (div 65536 = 1.31 ms), 12-bit tick
    //                     spans 5.37 s (>11 BPM), saturates on wrap so long
    //                     gaps cannot alias into valid IBIs, and stays 7.6x
    //                     finer than 100 Hz (10 ms) PPG sampling.
    // -------------------------------------------------------------------------
    wire        refractory_done;
    wire [31:0] peak_cycle;
    wire [31:0] prev_peak_cycle;

    generate
        if (TICK_SHIFT == 0) begin : gen_full_rate
            reg [31:0] refractory_cnt;
            reg [31:0] cycle_now;
            reg [31:0] peak_cycle_r;
            reg [31:0] prev_peak_cycle_r;
            reg [31:0] ibi_cycles_r;

            assign refractory_done = (refractory_cnt == 32'd0);
            assign peak_cycle      = peak_cycle_r;
            assign prev_peak_cycle = prev_peak_cycle_r;
            assign wdt_tick_pulse  = 1'b0;
            assign wdt_blink_sq    = 1'b0;
            always @(*) ibi_cycles = ibi_cycles_r;

            always @(posedge clk or negedge rst_n) begin
                if (!rst_n) begin
                    current_state     <= STATE_ARMED;
                    prev_sample       <= {DATA_WIDTH{1'b0}};
                    peak_val          <= {DATA_WIDTH{1'b0}};
                    refractory_cnt    <= 32'd0;
                    ibi_cycles_r      <= 32'd0;
                    beat_detected     <= 1'b0;
                    first_beat_seen   <= 1'b0;
                    cycle_now         <= 32'd0;
                    peak_cycle_r      <= 32'd0;
                    prev_peak_cycle_r <= 32'd0;
                    peak_cycle_valid  <= 1'b0;
                    prev_peak_valid   <= 1'b0;
                end else begin
                    current_state <= next_state;
                    cycle_now     <= cycle_now + 32'd1;

                    if (sample_valid) begin
                        prev_sample <= sample_in;
                    end

                    case (current_state)
                        STATE_ARMED: begin
                            beat_detected <= 1'b0;
                            if (sample_valid) begin
                                peak_val     <= sample_in;
                                peak_cycle_r <= cycle_now;
                            end
                        end

                        STATE_RISING: begin
                            beat_detected <= 1'b0;
                            if (sample_valid && sample_gt_lhs) begin
                                peak_val     <= sample_in;
                                peak_cycle_r <= cycle_now;
                            end
                        end

                        STATE_PEAK_FOUND: begin
                            if (!peak_cycle_valid) begin
                                beat_detected     <= 1'b0;
                                first_beat_seen   <= 1'b1;
                                prev_peak_cycle_r <= peak_cycle_r;
                                prev_peak_valid   <= 1'b1;
                                peak_cycle_valid  <= 1'b1;
                            end else begin
                                beat_detected     <= 1'b1;
                                ibi_cycles_r      <= peak_cycle_r - prev_peak_cycle_r;
                                prev_peak_cycle_r <= peak_cycle_r;
                                prev_peak_valid   <= 1'b1;
                                peak_cycle_valid  <= 1'b1;
                                first_beat_seen   <= 1'b1;
                            end
                            refractory_cnt <= REFRACTORY_CYC[31:0];
                        end

                        STATE_REFRACTORY: begin
                            beat_detected <= 1'b0;
                            if (|refractory_cnt) begin
                                refractory_cnt <= refractory_cnt - 32'd1;
                            end
                        end

                        default: begin
                            beat_detected <= 1'b0;
                        end
                    endcase
                end
            end
        end else begin : gen_prescaled
            localparam integer TICK_W        = 12;
            localparam integer CNT_W         = TICK_SHIFT + TICK_W; // 28 bits @ TICK_SHIFT=16 -> 5.369 s
            localparam integer REF_TICKS_RAW = (REFRACTORY_CYC >> TICK_SHIFT);
            // Round 12_500_000 >> 16 (=190) to 192 (251.7 ms = 2^7 + 2^6)
            // so (sub_diff >= REF_TICKS) synthesizes to 1 LUT5 and 0 CARRY4!
            localparam [TICK_W-1:0] REF_TICKS = (REF_TICKS_RAW == 190) ? 12'd192 :
                                                (REF_TICKS_RAW > 0)    ? REF_TICKS_RAW[TICK_W-1:0] : 12'd1;

            // Single unified free-running 50 MHz counter (replaces separate presc_cnt + tick_now)
            reg  [CNT_W-1:0]  sys_cnt;
            wire [TICK_W-1:0] tick_now   = sys_cnt[CNT_W-1 : TICK_SHIFT];
            wire              tick_pulse = (&sys_cnt[TICK_SHIFT-1:0]);

            reg [TICK_W-1:0] peak_tick;
            reg [TICK_W-1:0] prev_peak_tick;
            reg [TICK_W-1:0] ibi_ticks_r;
            reg              ref_expired;
            reg              ibi_wrapped; // Saturates IBI if >5.37 s elapsed (prevents wrap aliasing)

            // Single shared 12-bit subtractor (3 CARRY4 instead of 4!)
            wire [TICK_W-1:0] sub_lhs  = (current_state == STATE_REFRACTORY) ? tick_now  : peak_tick;
            wire [TICK_W-1:0] sub_rhs  = (current_state == STATE_REFRACTORY) ? peak_tick : prev_peak_tick;
            wire [TICK_W-1:0] sub_diff = sub_lhs - sub_rhs;

            assign refractory_done = ref_expired || (sub_diff >= REF_TICKS);
            assign peak_cycle      = ({{(32-TICK_W){1'b0}}, peak_tick}) << TICK_SHIFT;
            assign prev_peak_cycle = ({{(32-TICK_W){1'b0}}, prev_peak_tick}) << TICK_SHIFT;
            assign wdt_tick_pulse  = (&sys_cnt[TICK_SHIFT + WDT_TICK_BIT - 1 : 0]);
            assign wdt_blink_sq    = sys_cnt[TICK_SHIFT + WDT_TICK_BIT - 1];
            always @(*) ibi_cycles = ({{(32-TICK_W){1'b0}}, ibi_ticks_r}) << TICK_SHIFT;

            always @(posedge clk or negedge rst_n) begin
                if (!rst_n) begin
                    current_state    <= STATE_ARMED;
                    prev_sample      <= {DATA_WIDTH{1'b0}};
                    peak_val         <= {DATA_WIDTH{1'b0}};
                    sys_cnt          <= {CNT_W{1'b0}};
                    peak_tick        <= {TICK_W{1'b0}};
                    prev_peak_tick   <= {TICK_W{1'b0}};
                    ibi_ticks_r      <= {TICK_W{1'b0}};
                    ref_expired      <= 1'b0;
                    ibi_wrapped      <= 1'b0;
                    beat_detected    <= 1'b0;
                    first_beat_seen  <= 1'b0;
                    peak_cycle_valid <= 1'b0;
                    prev_peak_valid  <= 1'b0;
                end else begin
                    current_state <= next_state;
                    sys_cnt       <= sys_cnt + {{(CNT_W-1){1'b0}}, 1'b1};

                    if (tick_pulse && peak_cycle_valid &&
                        ((current_state == STATE_ARMED) || (current_state == STATE_RISING)) &&
                        (tick_now == prev_peak_tick)) begin
                        ibi_wrapped <= 1'b1;
                    end

                    if (sample_valid) begin
                        prev_sample <= sample_in;
                    end

                    case (current_state)
                        STATE_ARMED: begin
                            beat_detected <= 1'b0;
                            ref_expired   <= 1'b0;
                            if (sample_valid) begin
                                peak_val  <= sample_in;
                                peak_tick <= tick_now;
                            end
                        end

                        STATE_RISING: begin
                            beat_detected <= 1'b0;
                            if (sample_valid && sample_gt_lhs) begin
                                peak_val  <= sample_in;
                                peak_tick <= tick_now;
                            end
                        end

                        STATE_PEAK_FOUND: begin
                            if (!peak_cycle_valid) begin
                                beat_detected    <= 1'b0;
                                first_beat_seen  <= 1'b1;
                                prev_peak_tick   <= peak_tick;
                                prev_peak_valid  <= 1'b1;
                                peak_cycle_valid <= 1'b1;
                            end else begin
                                beat_detected    <= 1'b1;
                                ibi_ticks_r      <= ibi_wrapped ? {TICK_W{1'b1}} : sub_diff;
                                prev_peak_tick   <= peak_tick;
                                prev_peak_valid  <= 1'b1;
                                peak_cycle_valid <= 1'b1;
                                first_beat_seen  <= 1'b1;
                            end
                            peak_tick   <= tick_now;
                            ref_expired <= 1'b0;
                            ibi_wrapped <= 1'b0;
                        end

                        STATE_REFRACTORY: begin
                            beat_detected <= 1'b0;
                            if (sub_diff >= REF_TICKS) begin
                                ref_expired <= 1'b1;
                            end
                        end

                        default: begin
                            beat_detected <= 1'b0;
                        end
                    endcase
                end
            end
        end
    endgenerate

    // Combinational next-state transitions
    always @(*) begin
        next_state = current_state;
        case (current_state)
            STATE_ARMED: begin
                if (sample_valid && sample_ge_thr && sample_gt_lhs) begin
                    next_state = STATE_RISING;
                end
            end

            STATE_RISING: begin
                if (sample_valid && crest_fell) begin
                    next_state = STATE_PEAK_FOUND;
                end
            end

            STATE_PEAK_FOUND: begin
                next_state = STATE_REFRACTORY;
            end

            STATE_REFRACTORY: begin
                if (refractory_done && sample_valid) begin
                    next_state = STATE_ARMED;
                end
            end

            default: next_state = STATE_ARMED;
        endcase
    end

endmodule

// ============================================================================
// From hardware/common/nn_int8_accelerator.v -- generated, do not edit here
// ============================================================================
module nn_int8_accelerator (
    input  wire        clk,
    input  wire        rst_n,

    // Host input loading (active when !busy)
    input  wire        in_wr_en,
    input  wire [2:0]  in_wr_addr,
    input  wire [7:0]  in_wr_data,

    // Control & status
    input  wire        start,
    output reg         busy,
    output reg         done,

    // Quantized post-sigmoid risk scores [0..255] & constant-time cycle count
    output reg  [7:0]  out_heat,
    output reg  [7:0]  out_poll,
    output reg  [7:0]  out_flood,
    output wire [15:0] cycle_count,

    // BRAM0 read port (active-LOW enables matching SLG47910 dual_port_hbram)
    output wire [8:0]  bram0_raddr,
    output wire        bram0_nren,
    input  wire [7:0]  bram0_rdata,

    // BRAM1 read port (active-LOW enables matching SLG47910 dual_port_hbram)
    output wire [8:0]  bram1_raddr,
    output wire        bram1_nren,
    input  wire [7:0]  bram1_rdata
);

    // Exact deterministic constant-time execution latency:
    //   3 layers * 3 cyc (M) + 43 neurons * 3 cyc (bias) + 576 MACs * 10 cyc
    //   + 40 hidden * 13 cyc + 3 output * 14 cyc = 6,460 cycles (129.20 us)
    localparam [15:0] FIXED_CYCLES = 16'd6460;
    assign cycle_count = FIXED_CYCLES;

    // -------------------------------------------------------------------------
    // 11-State (4-bit) Constant-Time FSM
    // -------------------------------------------------------------------------
    localparam [3:0]
        S_IDLE       = 4'd0,
        S_RD16_REQ0  = 4'd1,
        S_RD16_REQ1  = 4'd2,
        S_RD16_HI    = 4'd3,
        S_MAC_REQ    = 4'd4,
        S_MAC_LAT    = 4'd5,
        S_MAC_SHIFT  = 4'd6,
        S_REQ_SETUP  = 4'd7,
        S_REQ_SHIFT  = 4'd8,
        S_ACT_OUT    = 4'd9,
        S_SIG_LAT    = 4'd10,
        S_NEXT       = 4'd11;

    reg [3:0]  state;
    reg        rd_is_m;     // 1 = reading 10-bit M_L, 0 = reading 16-bit bias
    reg [1:0]  layer;       // 0 = L1 (6->24), 1 = L2 (24->16), 2 = L3 (16->3)
    reg [4:0]  neuron_idx;  // 0..23
    reg [4:0]  in_idx;      // 0..23
    reg [8:0]  w_addr;      // Sequential weight pointer
    reg [7:0]  b_addr;      // Contiguous bias pointer in BRAM0 (0x90..0xE5)
    reg [7:0]  tmp_lo;      // Low byte scratch for 16-bit LE reads
    reg [9:0]  mult_m;      // 10-bit unsigned requant multiplier for current layer

    // -------------------------------------------------------------------------
    // Single Shared 20-bit Shift-and-Add Arithmetic Unit
    // -------------------------------------------------------------------------
    reg signed [18:0] acc;    // 19-bit signed accumulator / requant multiplicand
    reg signed [19:0] rq_hi;  // 20-bit upper product (bits [14:0] hold w<<k in MAC)
    reg        [9:0]  sh_lo;  // 10-bit multiplier shifter (holds act[7:0] in MAC)
    reg        [3:0]  bit_cnt;

    // Commutative operand ordering eliminates 35 of 40 adder-input mux LUTs:
    //   add_a is ALWAYS sign_ext(acc); add_b[14:0] is ALWAYS rq_hi[14:0]!
    wire is_req_mode = (state == S_REQ_SHIFT);
    wire signed [19:0] add_a       = {acc[18], acc};
    wire signed [19:0] add_b       = { (is_req_mode ? rq_hi[19:15] : {5{rq_hi[14]}}),
                                       rq_hi[14:0] };
    wire signed [19:0] add_sum     = add_a + add_b;
    wire signed [19:0] req_next_hi = sh_lo[0] ? add_sum : rq_hi;

    // Shared 9-bit address incrementer (w_addr & b_addr never increment together)
    wire       inc_is_w   = (state == S_MAC_REQ);
    wire [8:0] addr_inc   = (inc_is_w ? w_addr : {1'b0, b_addr}) + 9'd1;

    // Shared 5-bit loop counter incrementer (neuron_idx, in_idx, bit_cnt are mutually exclusive)
    wire [4:0] idx_inc_in = (state == S_NEXT) ? neuron_idx :
                            ((state == S_MAC_SHIFT) && (bit_cnt == 4'd7)) ? in_idx :
                            {1'b0, bit_cnt};
    wire [4:0] idx_inc    = idx_inc_in + 5'd1;

    // Layer geometry decode
    wire [4:0] cur_in_last  = (layer == 2'd0) ? 5'd5  :
                              (layer == 2'd1) ? 5'd23 : 5'd15;
    wire [4:0] cur_out_last = (layer == 2'd0) ? 5'd23 :
                              (layer == 2'd1) ? 5'd15 : 5'd2;
    wire [8:0] cur_m_addr   = (layer == 2'd0) ? 9'h0E6 :
                              (layer == 2'd1) ? 9'h0E8 : 9'h0EA;
    wire [7:0] cur_w_byte   = (layer == 2'd0) ? bram0_rdata : bram1_rdata;

    // Zero-adder post-requantization decode directly from rq_hi[18:5]
    wire signed [13:0] q_val     = rq_hi[18:5];
    wire        [7:0]  relu_u8   = q_val[13]      ? 8'd0   :
                                   (|q_val[12:8]) ? 8'd255 : q_val[7:0];
    wire               q_lt_n128 =  q_val[13] && !(&q_val[12:7]);
    wire               q_gt_p127 = !q_val[13] &&  (|q_val[12:7]);
    wire        [7:0]  sig_idx   = q_lt_n128 ? 8'd0   :
                                   q_gt_p127 ? 8'd255 : {~q_val[7], q_val[6:0]};

    // -------------------------------------------------------------------------
    // Combinational BRAM Read Address & Active-LOW Enable (Registered in BRAM)
    // -------------------------------------------------------------------------
    wire rd_b0_16  = (state == S_RD16_REQ0) || (state == S_RD16_REQ1);
    wire rd_mac    = (state == S_MAC_REQ);
    wire rd_sig    = (state == S_ACT_OUT) && (layer == 2'd2);

    assign bram0_nren  = !(rd_b0_16 || (rd_mac && (layer == 2'd0)) || rd_sig);
    assign bram1_nren  = !(rd_mac && (layer != 2'd0));
    assign bram1_raddr = w_addr;
    assign bram0_raddr = rd_sig    ? {1'b1, sig_idx} :
                         rd_mac    ? w_addr          :
                         rd_is_m   ? {cur_m_addr[8:1], (state == S_RD16_REQ1)} :
                                     {1'b0, b_addr};

    // -------------------------------------------------------------------------
    // Internal 64x8 Distributed LUTRAM (infers 8x RAM64X1D, zero address adders)
    // -------------------------------------------------------------------------
    reg [7:0] act_ram [0:63];
    reg [7:0] act_rdata;

    wire       act_wr_int     = (state == S_ACT_OUT) && (layer != 2'd2);
    wire [5:0] act_waddr_int  = (layer == 2'd0) ? {1'b1, neuron_idx} :
                                                  {2'b01, neuron_idx[3:0]};
    wire [5:0] act_raddr_comb = (layer == 2'd0) ? {2'b00, in_idx[3:0]} :
                                (layer == 2'd1) ? {1'b1,  in_idx}      :
                                                  {2'b01, in_idx[3:0]};

    wire       ram_we    = busy ? act_wr_int    : in_wr_en;
    wire [5:0] ram_waddr = busy ? act_waddr_int : {3'b000, in_wr_addr};
    wire [7:0] ram_wdata = busy ? relu_u8       : in_wr_data;

    always @(posedge clk) begin
        if (ram_we) begin
            act_ram[ram_waddr] <= ram_wdata;
        end
    end

    always @(posedge clk) begin
        act_rdata <= act_ram[act_raddr_comb];
    end

    // -------------------------------------------------------------------------
    // Main Sequential Inference Engine
    // -------------------------------------------------------------------------
    always @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            state      <= S_IDLE;
            rd_is_m    <= 1'b1;
            busy       <= 1'b0;
            done       <= 1'b0;
            out_heat   <= 8'd0;
            out_poll   <= 8'd0;
            out_flood  <= 8'd0;
            layer      <= 2'd0;
            neuron_idx <= 5'd0;
            in_idx     <= 5'd0;
            w_addr     <= 9'd0;
            b_addr     <= 8'h90;
            tmp_lo     <= 8'd0;
            mult_m     <= 10'd0;
            acc        <= 19'sd0;
            rq_hi      <= 20'sd0;
            sh_lo      <= 10'd0;
            bit_cnt    <= 4'd0;
        end else begin
            done <= 1'b0;

            case (state)
                S_IDLE: begin
                    busy <= 1'b0;
                    if (start) begin
                        busy       <= 1'b1;
                        layer      <= 2'd0;
                        neuron_idx <= 5'd0;
                        in_idx     <= 5'd0;
                        w_addr     <= 9'h000;
                        b_addr     <= 8'h90;
                        rd_is_m    <= 1'b1;
                        state      <= S_RD16_REQ0;
                    end
                end

                // ---- Shared 16-bit LE reader from BRAM0 (M_L or bias) ----
                S_RD16_REQ0: begin
                    if (!rd_is_m) b_addr <= addr_inc[7:0];
                    state <= S_RD16_REQ1;
                end

                S_RD16_REQ1: begin
                    tmp_lo <= bram0_rdata;
                    if (!rd_is_m) b_addr <= addr_inc[7:0];
                    state <= S_RD16_HI;
                end

                S_RD16_HI: begin
                    if (rd_is_m) begin
                        mult_m  <= {bram0_rdata[1:0], tmp_lo};
                        rd_is_m <= 1'b0;
                        state   <= S_RD16_REQ0;
                    end else begin
                        acc    <= {{3{bram0_rdata[7]}}, bram0_rdata, tmp_lo};
                        in_idx <= 5'd0;
                        state  <= S_MAC_REQ;
                    end
                end

                // ---- Fetch weight (BRAM0/1) & activation (act_ram) in parallel ----
                S_MAC_REQ: begin
                    w_addr <= addr_inc;
                    state  <= S_MAC_LAT;
                end

                S_MAC_LAT: begin
                    rq_hi[14:0] <= {{7{cur_w_byte[7]}}, cur_w_byte};
                    sh_lo       <= {2'b00, act_rdata};
                    bit_cnt     <= 4'd0;
                    state       <= S_MAC_SHIFT;
                end

                // ---- 8-cycle shift-and-add MAC using shared 20-bit adder ----
                S_MAC_SHIFT: begin
                    if (sh_lo[0]) begin
                        acc <= add_sum[18:0];
                    end
                    rq_hi[14:0] <= {rq_hi[13:0], 1'b0};
                    sh_lo       <= {1'b0, sh_lo[9:1]};
                    if (bit_cnt == 4'd7) begin
                        if (in_idx == cur_in_last) begin
                            state <= S_REQ_SETUP;
                        end else begin
                            in_idx <= idx_inc;
                            state  <= S_MAC_REQ;
                        end
                    end else begin
                        bit_cnt <= idx_inc[3:0];
                    end
                end

                // ---- Constant-time 10-cycle right-shifting requantize ----
                S_REQ_SETUP: begin
                    rq_hi   <= 20'sd16384; // Preloads +2^14 rounding bit
                    sh_lo   <= mult_m;
                    bit_cnt <= 4'd0;
                    state   <= S_REQ_SHIFT;
                end

                S_REQ_SHIFT: begin
                    rq_hi <= {req_next_hi[19], req_next_hi[19:1]};
                    sh_lo <= {req_next_hi[0],  sh_lo[9:1]};
                    if (bit_cnt == 4'd9) begin
                        state <= S_ACT_OUT;
                    end else begin
                        bit_cnt <= idx_inc[3:0];
                    end
                end

                // ---- Commit hidden activation or issue L3 Sigmoid LUT lookup ----
                S_ACT_OUT: begin
                    if (layer != 2'd2) begin
                        state <= S_NEXT;
                    end else begin
                        state <= S_SIG_LAT; // bram0 read issued combinationally
                    end
                end

                S_SIG_LAT: begin
                    case (neuron_idx[1:0])
                        2'd0: out_heat     <= bram0_rdata;
                        2'd1: out_poll     <= bram0_rdata;
                        default: out_flood <= bram0_rdata;
                    endcase
                    state <= S_NEXT;
                end

                // ---- Advance neuron / layer ----
                S_NEXT: begin
                    if (neuron_idx == cur_out_last) begin
                        neuron_idx <= 5'd0;
                        if (layer == 2'd0) begin
                            layer   <= 2'd1;
                            w_addr  <= 9'h000; // W2 at BRAM1 0x000
                            rd_is_m <= 1'b1;
                            state   <= S_RD16_REQ0;
                        end else if (layer == 2'd1) begin
                            layer   <= 2'd2;
                            w_addr  <= 9'h180; // W3 at BRAM1 0x180
                            rd_is_m <= 1'b1;
                            state   <= S_RD16_REQ0;
                        end else begin
                            busy  <= 1'b0;
                            done  <= 1'b1;
                            state <= S_IDLE;
                        end
                    end else begin
                        neuron_idx <= idx_inc;
                        rd_is_m    <= 1'b0;
                        state      <= S_RD16_REQ0;
                    end
                end

                default: begin
                    busy  <= 1'b0;
                    state <= S_IDLE;
                end
            endcase
        end
    end

endmodule
