`timescale 1ns / 1ps

// =============================================================================
// sync_dpram_512x8.v — Portable 512x8 Synchronous Dual-Port SRAM Model
//
// Matches the Renesas ForgeFPGA SLG47910 hard 4k-bit BRAM active-LOW control
// polarity (nwen, nwclken, nren, nrclken, 1-cycle synchronous read latency)
// while remaining 100% vendor-agnostic for Icarus Verilog simulation and
// Vivado Zynq-7000 BRAM inference.
// =============================================================================

module sync_dpram_512x8 #(
    parameter INIT_FILE = ""
)(
    input  wire       clk,
    // Write port (active-LOW enables matching SLG47910 dual_port_hbram)
    input  wire       nwen,
    input  wire       nwclken,
    input  wire [8:0] waddr,
    input  wire [7:0] wdata,
    // Read port (active-LOW enables matching SLG47910 dual_port_hbram)
    input  wire       nren,
    input  wire       nrclken,
    input  wire [8:0] raddr,
    output reg  [7:0] rdata
);

    reg [7:0] mem [0:511];
    integer idx;

    initial begin
        for (idx = 0; idx < 512; idx = idx + 1) begin
            mem[idx] = 8'h00;
        end
        if (INIT_FILE != "") begin
            $readmemh(INIT_FILE, mem);
        end
        rdata = 8'h00;
    end

    always @(posedge clk) begin
        if (!nwen && !nwclken) begin
            mem[waddr] <= wdata;
        end
    end

    always @(posedge clk) begin
        if (!nren && !nrclken) begin
            rdata <= mem[raddr];
        end
    end

endmodule
