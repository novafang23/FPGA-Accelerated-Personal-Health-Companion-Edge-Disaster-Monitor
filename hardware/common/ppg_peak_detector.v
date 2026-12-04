`timescale 1ns / 1ps

// =============================================================================
// ppg_peak_detector.v — systolic crest detector + IBI timer
//
// Vendor-agnostic: no bus protocol, no vendor primitives. Instantiated by both
// the Zynq AXI accelerator (hardware/zynq/axi_ppg_accelerator.v) and the
// ShrikeFi ForgeFPGA top (hardware/shrikefi/forgefpga_ppg_top.v). This file is
// the single source for the detector on both platforms — do not fork it into a
// consuming top level, or the two copies will drift (they did once: the Zynq
// path kept an older crest rule for months without anyone noticing).
//
// Crest rule
// ----------
// A beat is committed when the sample falls far enough below the running peak
// (peak_val) to be a real systolic downstroke rather than filter ripple. The
// required drop is proportional for strong signals (peak/4) and a fixed floor
// for weak ones. It is deliberately NOT "two consecutive decreasing samples":
// that rule truncates the peak at the first pair of noisy decreasing samples on
// the rising edge. Hardware measurements on the ShrikeFi link drove both
// changes -- see reports/FPGA_PPG_WAVEFORM_ANALYSIS.md.
// =============================================================================

/* ============================================================================
 * !! THIS FILE IS ONE OF TWO COPIES OF ppg_peak_detector.v !!
 *
 * A byte-for-byte equivalent FSM also lives in:
 *     hardware/shrikefi/forgefpga_project/ffpga/src/forgefpga_ppg_top.v
 *     (module ppg_peak_detector, inlined inside forgefpga_ppg_top)
 *
 * The Zynq/AXI design instantiates hardware/common/ppg_peak_detector.v.
 * The ShrikeFi ForgeFPGA project does NOT reference that file - ForgeFPGA
 * Designer compiles forgefpga_project/ffpga/src/forgefpga_ppg_top.v, which
 * INLINES the same modules (forgefpga_ppg_top, spi_target,
 * moving_average_8tap, ppg_peak_detector).
 *
 * Consequence, learned the hard way on 2026-11-02: a change made only to the
 * common file regenerates a bitstream with an IDENTICAL SHA-256. convert_bitstream.py
 * cannot catch that, because it compares the .bin to the C header, not the RTL
 * to the .bin. The board then runs logic that does not match the source tree.
 *
 * ANY BEHAVIOURAL CHANGE MUST BE APPLIED TO BOTH FILES, and then:
 *     1. re-synthesise in ForgeFPGA Designer
 *     2. python hardware/shrikefi/convert_bitstream.py      (header)
 *     3. idf.py build && idf.py flash                       (firmware)
 * Check step 2 actually changed the Source-SHA256 in forgefpga_bitstream.h.
 * ========================================================================= */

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
