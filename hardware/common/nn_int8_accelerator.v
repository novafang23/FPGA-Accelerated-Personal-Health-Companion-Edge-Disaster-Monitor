`timescale 1ns / 1ps

// =============================================================================
// nn_int8_accelerator.v — Ultra-Compact Constant-Time 6->24->16->3 TinyML NPU
//
// Vendor-agnostic RTL (0 DSP, 0 FPU, 0 latches) tuned for the 140-CLB
// Renesas ForgeFPGA SLG47910:
//   * 11-state (4-bit) constant-time FSM: ALWAYS executes in exactly 6,460
//     cycles (129.20 us @ 50 MHz) with zero input-dependent timing jitter.
//   * Single shared 20-bit adder + right-shifting shift-and-add datapath
//     handles BOTH 8x8 MACs and 19x10 >>15 fixed-point requantization.
//   * Rounding (+16384 = 2^14) is preloaded into rq_hi at S_REQ_SETUP, and
//     Layer-3 Sigmoid indexing (+128) is a 1-bit MSB flip after clamping to
//     [-128,+127] — eliminating BOTH 15-bit post-requant adders (-8 CARRY4).
//   * Combinational BRAM read ports drive the hard BRAM internal input
//     registers directly (eliminates mem_raddr FFs and 3 wait states).
//   * Zero-adder LUTRAM addressing (infers 8x RAM64X1D):
//       in_q[0..5]   -> act_ram[0..5]   ({2'b00, idx[3:0]})
//       h2_q[0..15]  -> act_ram[16..31] ({2'b01, idx[3:0]})
//       h1_q[0..23]  -> act_ram[32..55] ({1'b1,  idx[4:0]})
// =============================================================================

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
