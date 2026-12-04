`timescale 1ns / 1ps

// =============================================================================
// tb_nn_int8_accelerator.v — Self-Checking Testbench for nn_int8_accelerator
//
// Verifies bit-exact agreement across 20 clinical/disaster test scenarios
// against the fixed-point golden reference (export_fpga_nn_weights.py) using
// two sync_dpram_512x8 models preloaded from nn_bram0_init.hex and
// nn_bram1_init.hex.
// =============================================================================

module tb_nn_int8_accelerator;

    localparam CLK_PERIOD_NS = 20; // 50 MHz

    reg clk = 1'b0;
    always #(CLK_PERIOD_NS / 2) clk = ~clk;

    reg        rst_n      = 1'b0;
    reg        in_wr_en   = 1'b0;
    reg  [2:0] in_wr_addr = 3'd0;
    reg  [7:0] in_wr_data = 8'd0;
    reg        start      = 1'b0;

    wire        busy;
    wire        done;
    wire [7:0]  out_heat;
    wire [7:0]  out_poll;
    wire [7:0]  out_flood;
    wire [15:0] cycle_count;

    wire [8:0]  bram0_raddr;
    wire        bram0_nren;
    wire [7:0]  bram0_rdata;

    wire [8:0]  bram1_raddr;
    wire        bram1_nren;
    wire [7:0]  bram1_rdata;

    sync_dpram_512x8 #(
        .INIT_FILE("hardware/common/nn_bram0_init.hex")
    ) u_bram0 (
        .clk     (clk),
        .nwen    (1'b1),
        .nwclken (1'b1),
        .waddr   (9'd0),
        .wdata   (8'd0),
        .nren    (bram0_nren),
        .nrclken (bram0_nren),
        .raddr   (bram0_raddr),
        .rdata   (bram0_rdata)
    );

    sync_dpram_512x8 #(
        .INIT_FILE("hardware/common/nn_bram1_init.hex")
    ) u_bram1 (
        .clk     (clk),
        .nwen    (1'b1),
        .nwclken (1'b1),
        .waddr   (9'd0),
        .wdata   (8'd0),
        .nren    (bram1_nren),
        .nrclken (bram1_nren),
        .raddr   (bram1_raddr),
        .rdata   (bram1_rdata)
    );

    nn_int8_accelerator dut (
        .clk         (clk),
        .rst_n       (rst_n),
        .in_wr_en    (in_wr_en),
        .in_wr_addr  (in_wr_addr),
        .in_wr_data  (in_wr_data),
        .start       (start),
        .busy        (busy),
        .done        (done),
        .out_heat    (out_heat),
        .out_poll    (out_poll),
        .out_flood   (out_flood),
        .cycle_count (cycle_count),
        .bram0_raddr (bram0_raddr),
        .bram0_nren  (bram0_nren),
        .bram0_rdata (bram0_rdata),
        .bram1_raddr (bram1_raddr),
        .bram1_nren  (bram1_nren),
        .bram1_rdata (bram1_rdata)
    );

    integer passed = 0;
    integer failed = 0;

    task write_in;
        input [2:0] idx;
        input [7:0] val;
        begin
            @(negedge clk);
            in_wr_en   = 1'b1;
            in_wr_addr = idx;
            in_wr_data = val;
            @(posedge clk);
            @(negedge clk);
            in_wr_en   = 1'b0;
        end
    endtask

    task run_case;
        input [8*32-1:0] label;
        input [7:0] x0, x1, x2, x3, x4, x5;
        input [7:0] exp_heat, exp_poll, exp_flood;
        integer timeout;
        begin
            write_in(3'd0, x0);
            write_in(3'd1, x1);
            write_in(3'd2, x2);
            write_in(3'd3, x3);
            write_in(3'd4, x4);
            write_in(3'd5, x5);

            @(negedge clk);
            start = 1'b1;
            @(posedge clk);
            @(negedge clk);
            start = 1'b0;

            timeout = 0;
            while (!done && timeout < 12000) begin
                @(posedge clk);
                timeout = timeout + 1;
            end

            if (!done) begin
                failed = failed + 1;
                $display("  FAIL [%0s]: timeout waiting for done!", label);
            end else if (out_heat === exp_heat && out_poll === exp_poll &&
                         out_flood === exp_flood && cycle_count > 16'd1000 &&
                         cycle_count < 16'd10000) begin
                passed = passed + 1;
                $display("  PASS [%0s]: out=(%0d, %0d, %0d) cycles=%0d",
                         label, out_heat, out_poll, out_flood, cycle_count);
            end else begin
                failed = failed + 1;
                $display("  FAIL [%0s]: got=(%0d, %0d, %0d) exp=(%0d, %0d, %0d) cycles=%0d",
                         label, out_heat, out_poll, out_flood,
                         exp_heat, exp_poll, exp_flood, cycle_count);
            end
            @(posedge clk);
        end
    endtask

    initial begin
        $display("=== tb_nn_int8_accelerator: 20-Case Bit-Exact Fixed-Point Test ===");
        rst_n = 1'b0;
        repeat (5) @(posedge clk);
        rst_n = 1'b1;
        repeat (2) @(posedge clk);

        run_case("normal_rest",        8'd51,  8'd126, 8'd238, 8'd137, 8'd128, 8'd8,   8'd4,   8'd1,   8'd8);
        run_case("heat_stroke",        8'd183, 8'd23,  8'd204, 8'd220, 8'd217, 8'd15,  8'd221, 8'd25,  8'd106);
        run_case("smog_distress",      8'd135, 8'd44,  8'd136, 8'd157, 8'd166, 8'd214, 8'd99,  8'd243, 8'd19);
        run_case("flood_hypothermia",  8'd19,  8'd36,  8'd178, 8'd47,  8'd242, 8'd10,  8'd0,   8'd8,   8'd114);
        run_case("mild_heat_strain",   8'd104, 8'd75,  8'd230, 8'd184, 8'd178, 8'd18,  8'd87,  8'd25,  8'd8);
        run_case("severe_hypoxemia",   8'd151, 8'd28,  8'd68,  8'd149, 8'd153, 8'd143, 8'd87,  8'd240, 8'd53);
        run_case("cold_dry",           8'd32,  8'd113, 8'd238, 8'd20,  8'd51,  8'd5,   8'd0,   8'd1,   8'd106);
        run_case("extreme_all_high",   8'd255, 8'd255, 8'd255, 8'd255, 8'd255, 8'd255, 8'd191, 8'd127, 8'd84);
        run_case("extreme_all_zero",   8'd0,   8'd0,   8'd0,   8'd0,   8'd0,   8'd0,   8'd0,   8'd1,   8'd223);
        run_case("mid_point",          8'd128, 8'd128, 8'd128, 8'd128, 8'd128, 8'd128, 8'd4,   8'd221, 8'd12);
        run_case("tachy_only",         8'd215, 8'd49,  8'd238, 8'd133, 8'd115, 8'd6,   8'd19,  8'd1,   8'd84);
        run_case("low_hrv_hot",        8'd159, 8'd10,  8'd221, 8'd204, 8'd191, 8'd20,  8'd214, 8'd67,  8'd91);
        run_case("pm25_moderate",      8'd76,  8'd88,  8'd212, 8'd153, 8'd140, 8'd82,  8'd26,  8'd95,  8'd7);
        run_case("pm25_severe",        8'd124, 8'd54,  8'd162, 8'd161, 8'd204, 8'd245, 8'd87,  8'd227, 8'd10);
        run_case("storm_wet_cold",     8'd29,  8'd49,  8'd196, 8'd63,  8'd250, 8'd9,   8'd0,   8'd4,   8'd55);
        run_case("brady_warm",         8'd8,   8'd152, 8'd230, 8'd173, 8'd153, 8'd13,  8'd28,  8'd7,   8'd50);
        run_case("edge_alternating_a", 8'd255, 8'd0,   8'd255, 8'd0,   8'd255, 8'd0,   8'd0,   8'd0,   8'd228);
        run_case("edge_alternating_b", 8'd0,   8'd255, 8'd0,   8'd255, 8'd0,   8'd255, 8'd99,  8'd218, 8'd91);
        run_case("bench_default",      8'd61,  8'd113, 8'd238, 8'd165, 8'd140, 8'd13,  8'd26,  8'd5,   8'd7);
        run_case("triple_hazard",      8'd191, 8'd18,  8'd102, 8'd212, 8'd230, 8'd199, 8'd216, 8'd250, 8'd114);

        $display("=== Summary: %0d passed, %0d failed ===", passed, failed);
        if (failed != 0) $fatal(1, "tb_nn_int8_accelerator failed");
        $finish;
    end

endmodule
