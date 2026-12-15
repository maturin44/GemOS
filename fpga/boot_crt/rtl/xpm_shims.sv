// Open-source behavioral replacements for Xilinx XPM CDC and FIFO macros
// instantiated by gamebub/framework when synthesizing via Yosys + openXC7.
//
// NOTE: This file is ONLY passed to the openXC7 synthesis/simulation flow
// (not placed in rtl/ so Vivado continues to use its built-in XPM library).
`default_nettype none

// -----------------------------------------------------------------------------
// xpm_cdc_single: Single-bit clock domain crossing synchronizer
// -----------------------------------------------------------------------------
module xpm_cdc_single #(
    parameter integer DEST_SYNC_FF  = 4,
    parameter integer INIT_SYNC_FF  = 0,
    parameter integer SIM_ASSERT_CHK = 0,
    parameter integer SRC_INPUT_REG = 1
) (
    input  wire src_clk,
    input  wire src_in,
    input  wire dest_clk,
    output wire dest_out
);
    wire src_val;
    generate
        if (SRC_INPUT_REG != 0) begin : gen_src_reg
            reg src_ff = 1'b0;
            always @(posedge src_clk) src_ff <= src_in;
            assign src_val = src_ff;
        end else begin : gen_no_src_reg
            assign src_val = src_in;
        end
    endgenerate

    localparam integer STAGES = (DEST_SYNC_FF < 2) ? 2 : DEST_SYNC_FF;
    (* ASYNC_REG = "TRUE" *) reg [STAGES-1:0] sync_ff = {STAGES{1'b0}};

    always @(posedge dest_clk) begin
        sync_ff <= {sync_ff[STAGES-2:0], src_val};
    end

    assign dest_out = sync_ff[STAGES-1];
endmodule

// -----------------------------------------------------------------------------
// xpm_cdc_sync_rst: Synchronous reset synchronizer
// -----------------------------------------------------------------------------
module xpm_cdc_sync_rst #(
    parameter integer DEST_SYNC_FF   = 4,
    parameter integer INIT           = 1,
    parameter integer INIT_SYNC_FF   = 0,
    parameter integer SIM_ASSERT_CHK = 0
) (
    input  wire dest_clk,
    input  wire src_rst,
    output wire dest_rst
);
    localparam integer STAGES = (DEST_SYNC_FF < 2) ? 2 : DEST_SYNC_FF;
    localparam [STAGES-1:0] INIT_VAL = INIT ? {STAGES{1'b1}} : {STAGES{1'b0}};

    (* ASYNC_REG = "TRUE" *) reg [STAGES-1:0] sync_ff = INIT_VAL;

    always @(posedge dest_clk) begin
        sync_ff <= {sync_ff[STAGES-2:0], src_rst};
    end

    assign dest_rst = sync_ff[STAGES-1];
endmodule

// -----------------------------------------------------------------------------
// xpm_cdc_handshake: Multi-bit 4-phase handshake CDC
// Matches Xilinx UG974 semantics for both DEST_EXT_HSK=0 (internal auto-ack,
// used by HandheldTop XpmCdcHandshake.continuous) and DEST_EXT_HSK=1.
// -----------------------------------------------------------------------------
module xpm_cdc_handshake #(
    parameter integer DEST_EXT_HSK   = 0,
    parameter integer DEST_SYNC_FF   = 2,
    parameter integer INIT_SYNC_FF   = 1,
    parameter integer SIM_ASSERT_CHK = 0,
    parameter integer SRC_SYNC_FF    = 2,
    parameter integer WIDTH          = 1
) (
    input  wire             src_clk,
    input  wire [WIDTH-1:0] src_in,
    input  wire             src_send,
    output wire             src_rcv,

    input  wire             dest_clk,
    output reg  [WIDTH-1:0] dest_out = {WIDTH{1'b0}},
    output reg              dest_req = 1'b0,
    input  wire             dest_ack
);
    localparam integer D_STAGES = (DEST_SYNC_FF < 2) ? 2 : DEST_SYNC_FF;
    localparam integer S_STAGES = (SRC_SYNC_FF  < 2) ? 2 : SRC_SYNC_FF;

    // Source domain: capture data when src_send rises while idle (src_rcv==0)
    reg             src_send_d = 1'b0;
    reg             src_hsdata_ff = 1'b0;
    reg [WIDTH-1:0] src_data_reg = {WIDTH{1'b0}};
    (* ASYNC_REG = "TRUE" *) reg [S_STAGES-1:0] ack_sync = {S_STAGES{1'b0}};

    wire dest_ack_synced = ack_sync[S_STAGES-1];

    // Latch payload on rising edge of src_send when previous handshake finished
    always @(posedge src_clk) begin
        src_send_d <= src_send;
        if (src_send && !src_hsdata_ff && !dest_ack_synced) begin
            src_data_reg  <= src_in;
            src_hsdata_ff <= 1'b1;
        end else if (dest_ack_synced) begin
            src_hsdata_ff <= 1'b0;
        end
    end

    assign src_rcv = dest_ack_synced;

    // Destination domain: sync req, capture src_data_reg, pulse dest_req, return ack
    (* ASYNC_REG = "TRUE" *) reg [D_STAGES-1:0] req_sync = {D_STAGES{1'b0}};
    reg dest_req_prev = 1'b0;
    reg dest_ack_int  = 1'b0;

    wire req_in_dest = req_sync[D_STAGES-1];

    always @(posedge dest_clk) begin
        req_sync      <= {req_sync[D_STAGES-2:0], src_hsdata_ff};
        dest_req_prev <= req_in_dest;

        if (req_in_dest && !dest_req_prev) begin
            dest_out <= src_data_reg;
            if (DEST_EXT_HSK == 0) begin
                dest_req     <= 1'b1;
                dest_ack_int <= 1'b1;
            end else begin
                dest_req <= 1'b1;
            end
        end else begin
            if (DEST_EXT_HSK == 0) begin
                dest_req <= 1'b0;
                if (!req_in_dest)
                    dest_ack_int <= 1'b0;
            end else begin
                if (dest_req && dest_ack) begin
                    dest_req     <= 1'b0;
                    dest_ack_int <= 1'b1;
                end else if (!req_in_dest) begin
                    dest_ack_int <= 1'b0;
                end
            end
        end
    end

    always @(posedge src_clk) begin
        ack_sync <= {ack_sync[S_STAGES-2:0], dest_ack_int};
    end
endmodule

// -----------------------------------------------------------------------------
// xpm_fifo_async: Asynchronous dual-clock FIFO with First-Word Fall-Through
// (FWFT) support and reset-busy handshaking matching Xilinx XPM_FIFO_ASYNC.
// -----------------------------------------------------------------------------
module xpm_fifo_async #(
    parameter integer CASCADE_HEIGHT      = 0,
    parameter integer CDC_SYNC_STAGES     = 2,
    parameter         DOUT_RESET_VALUE    = "0",
    parameter         ECC_MODE            = "no_ecc",
    parameter         FIFO_MEMORY_TYPE    = "auto",
    parameter integer FIFO_READ_LATENCY   = 1,
    parameter integer FIFO_WRITE_DEPTH    = 2048,
    parameter integer FULL_RESET_VALUE    = 0,
    parameter integer PROG_EMPTY_THRESH   = 10,
    parameter integer PROG_FULL_THRESH    = 10,
    parameter integer RD_DATA_COUNT_WIDTH = 12,
    parameter integer READ_DATA_WIDTH     = 32,
    parameter         READ_MODE           = "fwft",
    parameter integer RELATED_CLOCKS      = 0,
    parameter integer SIM_ASSERT_CHK      = 0,
    parameter         USE_ADV_FEATURES    = "0707",
    parameter integer WAKEUP_TIME         = 0,
    parameter integer WRITE_DATA_WIDTH    = 32,
    parameter integer WR_DATA_COUNT_WIDTH = 12
) (
    input  wire                            rst,
    input  wire                            sleep,
    input  wire                            injectdbiterr,
    input  wire                            injectsbiterr,

    input  wire                            wr_clk,
    input  wire                            wr_en,
    input  wire [WRITE_DATA_WIDTH-1:0]     din,
    output wire                            full,
    output wire                            almost_full,
    output wire                            prog_full,
    output wire                            wr_ack,
    output wire                            overflow,
    output wire [WR_DATA_COUNT_WIDTH-1:0]  wr_data_count,
    output wire                            wr_rst_busy,

    input  wire                            rd_clk,
    input  wire                            rd_en,
    output wire [READ_DATA_WIDTH-1:0]      dout,
    output wire                            empty,
    output wire                            almost_empty,
    output wire                            prog_empty,
    output wire                            data_valid,
    output wire                            underflow,
    output wire [RD_DATA_COUNT_WIDTH-1:0]  rd_data_count,
    output wire                            rd_rst_busy,
    output wire                            sbiterr,
    output wire                            dbiterr
);
    localparam integer AW     = $clog2(FIFO_WRITE_DEPTH);
    localparam integer DEPTH  = (1 << AW);
    localparam integer STAGES = (CDC_SYNC_STAGES < 2) ? 2 : CDC_SYNC_STAGES;

    // -------------------------------------------------------------------------
    // Clock-ratio-independent reset handshake & wr_rst_busy / rd_rst_busy
    // -------------------------------------------------------------------------
    reg wr_rst_req = 1'b0;
    reg [2:0] wr_rst_cnt = 3'd0;
    (* ASYNC_REG = "TRUE" *) reg [STAGES-1:0] rd_rst_sync = {STAGES{1'b0}};
    (* ASYNC_REG = "TRUE" *) reg [STAGES-1:0] wr_rd_rst_ack_sync = {STAGES{1'b0}};

    wire wr_rd_rst_ack = wr_rd_rst_ack_sync[STAGES-1];
    wire wr_rst_busy_r = wr_rst_req || (wr_rst_cnt != 3'd0) || wr_rd_rst_ack;

    always @(posedge wr_clk) begin
        if (rst) begin
            wr_rst_req <= 1'b1;
            wr_rst_cnt <= 3'd4;
        end else begin
            if (wr_rst_req && wr_rd_rst_ack)
                wr_rst_req <= 1'b0;
            if (wr_rst_cnt != 3'd0)
                wr_rst_cnt <= wr_rst_cnt - 3'd1;
        end
    end

    reg [2:0] rd_rst_cnt = 3'd0;
    reg       rd_rst_ack = 1'b0;

    always @(posedge rd_clk) begin
        rd_rst_sync <= {rd_rst_sync[STAGES-2:0], wr_rst_req};
        if (rd_rst_sync[STAGES-1]) begin
            rd_rst_cnt <= 3'd4;
            rd_rst_ack <= 1'b1;
        end else begin
            if (rd_rst_cnt != 3'd0)
                rd_rst_cnt <= rd_rst_cnt - 3'd1;
            else
                rd_rst_ack <= 1'b0;
        end
    end

    // rd_rst_ack is already registered in rd_clk, stays high for 5+ rd_clk cycles
    // after rd_rst_sync asserts, and is acknowledged back to wr_clk before wr_rst_busy
    // deasserts. Using it directly avoids adding combinational LUT levels to empty/rd_pop.
    wire rd_rst_active = rd_rst_ack;

    always @(posedge wr_clk) begin
        wr_rd_rst_ack_sync <= {wr_rd_rst_ack_sync[STAGES-2:0], rd_rst_ack};
    end

    assign wr_rst_busy = wr_rst_busy_r;
    assign rd_rst_busy = rd_rst_active;

    // -------------------------------------------------------------------------
    // Gray-code helpers
    // -------------------------------------------------------------------------
    function automatic [AW:0] bin2gray(input [AW:0] b);
        bin2gray = b ^ (b >> 1);
    endfunction

    // -------------------------------------------------------------------------
    // Dual-clock BRAM storage (reset-free read/write blocks for clean BRAM inference)
    // -------------------------------------------------------------------------
    (* ram_style = "block" *) reg [WRITE_DATA_WIDTH-1:0] mem [0:DEPTH-1];

    // Write clock domain pointers
    reg [AW:0] wr_bin  = {(AW+1){1'b0}};
    reg [AW:0] wr_gray = {(AW+1){1'b0}};
    (* ASYNC_REG = "TRUE" *) reg [AW:0] rd_gray_sync [0:STAGES-1];

    integer si;
    initial begin
        for (si = 0; si < STAGES; si = si + 1)
            rd_gray_sync[si] = {(AW+1){1'b0}};
    end

    // Read clock domain pointers (rd_bin advances when BRAM is popped into FWFT stage)
    reg [AW:0] rd_bin  = {(AW+1){1'b0}};
    reg [AW:0] rd_gray = {(AW+1){1'b0}};
    (* ASYNC_REG = "TRUE" *) reg [AW:0] wr_gray_sync [0:STAGES-1];

    initial begin
        for (si = 0; si < STAGES; si = si + 1)
            wr_gray_sync[si] = {(AW+1){1'b0}};
    end

    wire [AW:0] wr_bin_next  = wr_bin + {{AW{1'b0}}, 1'b1};
    wire [AW:0] wr_gray_next = bin2gray(wr_bin_next);
    wire [AW:0] rd_gray_w    = rd_gray_sync[STAGES-1];
    wire        full_int     = (wr_gray == {~rd_gray_w[AW:AW-1], rd_gray_w[AW-2:0]});
    wire        wr_fire      = wr_en && !full_int && !wr_rst_busy;

    always @(posedge wr_clk) begin
        if (wr_fire)
            mem[wr_bin[AW-1:0]] <= din;
    end

    always @(posedge wr_clk) begin
        if (wr_rst_busy) begin
            wr_bin  <= {(AW+1){1'b0}};
            wr_gray <= {(AW+1){1'b0}};
            for (si = 0; si < STAGES; si = si + 1)
                rd_gray_sync[si] <= {(AW+1){1'b0}};
        end else begin
            rd_gray_sync[0] <= rd_gray;
            for (si = 1; si < STAGES; si = si + 1)
                rd_gray_sync[si] <= rd_gray_sync[si-1];

            if (wr_fire) begin
                wr_bin  <= wr_bin_next;
                wr_gray <= wr_gray_next;
            end
        end
    end

    assign full = wr_rst_busy ? (FULL_RESET_VALUE != 0) : full_int;

    // -------------------------------------------------------------------------
    // Read domain + 2-slot FWFT skid/prefetch stage so synchronous BRAM latency
    // is completely hidden and back-to-back rd_en every cycle yields 1 word/cycle!
    // -------------------------------------------------------------------------
    wire [AW:0] wr_gray_r = wr_gray_sync[STAGES-1];
    wire        mem_empty = (rd_gray == wr_gray_r);

    reg [READ_DATA_WIDTH-1:0] mem_dout;
    reg                       mem_dout_valid = 1'b0;
    reg [READ_DATA_WIDTH-1:0] out_reg        = {READ_DATA_WIDTH{1'b0}};
    reg                       out_valid      = 1'b0;
    reg [READ_DATA_WIDTH-1:0] skid_reg       = {READ_DATA_WIDTH{1'b0}};
    reg                       skid_valid     = 1'b0;

    wire rd_pop = rd_en && out_valid && !rd_rst_active;

    // Free capacity in (out_reg + skid_reg + in-flight mem_dout) guarantees
    // the arriving word next cycle always has a slot (either out_reg or skid_reg):
    //   occ_now = out_valid + skid_valid + mem_dout_valid <= 1
    // Decoupling mem_rd_en from combinational rd_pop cuts ~5 LUT levels from
    // SpiReceiverFifo's clockOutSpi -> BRAM ENARDEN critical path while still
    // sustaining 2-slot FWFT buffering and preventing overflow (4'b0111 remains impossible).
    wire [1:0] occ_now   = {1'b0, out_valid} + {1'b0, skid_valid} + {1'b0, mem_dout_valid};
    wire       mem_rd_en = !mem_empty && !rd_rst_active && (occ_now <= 2'd1);

    wire [AW:0] rd_bin_next  = rd_bin + {{AW{1'b0}}, 1'b1};
    wire [AW:0] rd_gray_next = bin2gray(rd_bin_next);

    always @(posedge rd_clk) begin
        if (mem_rd_en)
            mem_dout <= mem[rd_bin[AW-1:0]];
    end

    always @(posedge rd_clk) begin
        if (rd_rst_active) begin
            rd_bin         <= {(AW+1){1'b0}};
            rd_gray        <= {(AW+1){1'b0}};
            for (si = 0; si < STAGES; si = si + 1)
                wr_gray_sync[si] <= {(AW+1){1'b0}};
            mem_dout_valid <= 1'b0;
            out_reg        <= {READ_DATA_WIDTH{1'b0}};
            out_valid      <= 1'b0;
            skid_reg       <= {READ_DATA_WIDTH{1'b0}};
            skid_valid     <= 1'b0;
        end else begin
            wr_gray_sync[0] <= wr_gray;
            for (si = 1; si < STAGES; si = si + 1)
                wr_gray_sync[si] <= wr_gray_sync[si-1];

            // Stage 1: Track BRAM read pipeline validity
            if (mem_rd_en) begin
                rd_bin         <= rd_bin_next;
                rd_gray        <= rd_gray_next;
                mem_dout_valid <= 1'b1;
            end else begin
                mem_dout_valid <= 1'b0;
            end

            // Stage 2: FWFT output register + 1-deep skid register
            case ({rd_pop, out_valid, skid_valid, mem_dout_valid})
                // Output empty (cannot pop)
                4'b0000: begin end
                4'b0001: begin out_reg <= mem_dout; out_valid <= 1'b1; end
                4'b0010: begin out_reg <= skid_reg; out_valid <= 1'b1; skid_valid <= 1'b0; end
                4'b0011: begin out_reg <= skid_reg; out_valid <= 1'b1; skid_reg <= mem_dout; skid_valid <= 1'b1; end
                // Output valid, NOT popped
                4'b0100: begin end
                4'b0101: begin skid_reg <= mem_dout; skid_valid <= 1'b1; end
                4'b0110: begin end
                // 4'b0111 is impossible because occ_after==2 blocks mem_rd_en
                // Output valid, POPPED this cycle
                4'b1100: begin out_valid <= 1'b0; end
                4'b1101: begin out_reg <= mem_dout; out_valid <= 1'b1; end
                4'b1110: begin out_reg <= skid_reg; out_valid <= 1'b1; skid_valid <= 1'b0; end
                4'b1111: begin out_reg <= skid_reg; out_valid <= 1'b1; skid_reg <= mem_dout; skid_valid <= 1'b1; end
                default: begin end
            endcase
        end
    end

    assign dout          = out_reg;
    assign empty         = rd_rst_active ? 1'b1 : !out_valid;
    assign data_valid    = out_valid && !rd_rst_active;
    assign almost_full   = full;
    assign prog_full     = full;
    assign almost_empty  = empty;
    assign prog_empty    = empty;
    assign wr_ack        = 1'b0;
    assign overflow      = 1'b0;
    assign underflow     = 1'b0;
    assign sbiterr       = 1'b0;
    assign dbiterr       = 1'b0;
    assign wr_data_count = {WR_DATA_COUNT_WIDTH{1'b0}};
    assign rd_data_count = {RD_DATA_COUNT_WIDTH{1'b0}};
endmodule

`default_nettype wire
