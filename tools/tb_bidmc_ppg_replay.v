`timescale 1ns / 1ps

// =============================================================================
// tb_bidmc_ppg_replay.v — Real-Waveform RTL Replay Bench for BIDMC PPG Dataset
//
// Streams 100 Hz 8-bit quantized human PPG samples (from PhysioNet BIDMC)
// directly through VALOR's actual synthesizable RTL:
//   1. hardware/common/moving_average_8tap.v
//   2. hardware/common/ppg_peak_detector.v (REFRACTORY_CYC=250 -> exact 250 ms
//      at 10 cycles/sample @ 100 Hz)
//
// Plusargs:
//   +SAMPLES=<path>   Hex file of 8-bit PPG samples (1 byte per line, max 65536)
//   +NSAMP=<int>      Number of samples to replay
//   +THRESH=<int>     Dynamic threshold (default 120, matching ShrikeFi firmware)
//   +OUT=<path>       Output text file receiving "BEAT <sample_idx> <ibi_cycles>"
// =============================================================================

module tb_bidmc_ppg_replay;

    localparam integer MAX_SAMPLES    = 65536;
    localparam integer SIM_SAMPLE_CYC = 10;    // 10 clk ticks per 100 Hz sample (10 ms)
    localparam integer REFRACTORY_CYC = 250;   // 25 samples = 250 ms refractory

    reg clk = 1'b0;
    always #5 clk = ~clk;

    reg        rst_n        = 1'b0;
    reg        data_valid   = 1'b0;
    reg  [7:0] data_in      = 8'd0;
    reg  [7:0] dyn_thresh   = 8'd120;

    wire [7:0]  filt_sample;
    wire        filt_valid;
    wire        beat_detected;
    wire [31:0] ibi_cycles;
    wire        wdt_tick_pulse;
    wire        wdt_blink_sq;

    moving_average_8tap #(
        .DATA_WIDTH(8)
    ) u_ma (
        .clk        (clk),
        .rst_n      (rst_n),
        .data_valid (data_valid),
        .data_in    (data_in),
        .data_out   (filt_sample),
        .out_valid  (filt_valid)
    );

    ppg_peak_detector #(
        .DATA_WIDTH     (8),
        .REFRACTORY_CYC (REFRACTORY_CYC),
        .DEFAULT_THRESH (8'd120),
        .TICK_SHIFT     (0)
    ) u_peak (
        .clk            (clk),
        .rst_n          (rst_n),
        .sample_valid   (filt_valid),
        .sample_in      (filt_sample),
        .dyn_threshold  (dyn_thresh),
        .beat_detected  (beat_detected),
        .ibi_cycles     (ibi_cycles),
        .wdt_tick_pulse (wdt_tick_pulse),
        .wdt_blink_sq   (wdt_blink_sq)
    );

    reg [7:0] mem [0:MAX_SAMPLES-1];
    reg [8*256-1:0] samples_path;
    reg [8*256-1:0] out_path;
    integer n_samples;
    integer thr_arg;
    integer fd;
    integer i, c;
    integer beat_count;
    reg prev_beat;

    initial begin
        if (!$value$plusargs("SAMPLES=%s", samples_path)) begin
            $fatal(1, "Missing +SAMPLES=<path>");
        end
        if (!$value$plusargs("NSAMP=%d", n_samples)) begin
            $fatal(1, "Missing +NSAMP=<int>");
        end
        if (!$value$plusargs("OUT=%s", out_path)) begin
            $fatal(1, "Missing +OUT=<path>");
        end
        if ($value$plusargs("THRESH=%d", thr_arg)) begin
            dyn_thresh = thr_arg[7:0];
        end
        if (n_samples > MAX_SAMPLES) begin
            n_samples = MAX_SAMPLES;
        end

        $readmemh(samples_path, mem);
        fd = $fopen(out_path, "w");
        if (fd == 0) begin
            $fatal(1, "Failed to open +OUT file");
        end

        rst_n      = 1'b0;
        data_valid = 1'b0;
        data_in    = 8'd0;
        beat_count = 0;
        prev_beat  = 1'b0;

        repeat (5) @(posedge clk);
        rst_n = 1'b1;
        repeat (2) @(posedge clk);

        for (i = 0; i < n_samples; i = i + 1) begin
            @(negedge clk);
            data_in    = mem[i];
            data_valid = 1'b1;
            @(posedge clk);
            if (beat_detected && !prev_beat) begin
                $fwrite(fd, "%0d %0d\n", i, ibi_cycles);
                beat_count = beat_count + 1;
            end
            prev_beat = beat_detected;

            @(negedge clk);
            data_valid = 1'b0;

            for (c = 1; c < SIM_SAMPLE_CYC; c = c + 1) begin
                @(posedge clk);
                if (beat_detected && !prev_beat) begin
                    $fwrite(fd, "%0d %0d\n", i, ibi_cycles);
                    beat_count = beat_count + 1;
                end
                prev_beat = beat_detected;
            end
        end

        $fclose(fd);
        $finish;
    end

endmodule
