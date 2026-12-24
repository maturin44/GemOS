// Pip-Boy CRT Hardware Audio Synthesizer for Game Bub Rev 4 (boot_crt.bit.hs)
// Generates authentic 48 kHz 16-bit stereo CRT acoustics in pure fixed-point RTL:
//   - Multi-harmonic 60/120/240/360/480/720 Hz transformer/deflection hum
//   - Bandpass-filtered LFSR tube static + sparse soft electrostatic micro-crackles
//   - CRT Power-On: mechanical relay click + damped degauss thump + HV static bloom + rising flyback whine
//   - CRT Power-Off: descending flyback collapse sweep + static discharge + cathode center-dot thwup
//   - Pip-Boy UI SFX: subtle mechanical dial nav tick, confirm chirp, and back click
//
// Register Map (base 0x0700_0000 in HandheldBootCrt):
//   0x0000 REG_MAGIC  (RO) : 0x43525431 ("CRT1")
//   0x0004 REG_CTRL   (RW) : [0] master_en, [1] hum_en, [2] sfx_en
//   0x0008 REG_VOL    (RW) : [7:0] hum_vol, [15:8] sfx_vol, [23:16] static_vol
//   0x000C REG_TRIG   (WO) : 0=stop sfx, 1=power_on, 2=power_off, 3=nav_tick, 4=confirm, 5=back
//   0x0010 REG_STATUS (RO) : [0] sfx_busy, [3:1] active_sfx, [15:4] sample_tick_cnt
//   0x0020 PCM_MAGIC  (RO) : 0x50434D31 ("PCM1") - general-purpose PCM boot/menu audio FIFO
//   0x0024 PCM_CTRL   (RW) : [0] pcm_en, [1] stereo(1)/mono-packed(0), [3:2] rate(0=48k,1=24k,2=16k,3=12k),
//                            [4] clear_fifo(WO), [15:8] pcm_vol (0..255, 0xFF=unity)
//   0x0028 PCM_STATUS (RO) : [12:0] fifo_level (0..4096 words), [28:16] fifo_free, [29] playing, [30] underrun
//   0x1000..0x1FFF PCM_DATA (WO): 4 KiB burst-write window pushing 32-bit words into the 4096-word BRAM FIFO
`default_nettype none

module CrtAudioSynth #(
    parameter integer CLK_HZ = 16778274
) (
    input  wire        clk,
    input  wire        reset,

    // MemoryInterface (32-bit word-aligned host register access)
    input  wire        reg_enable,
    input  wire        reg_write,
    input  wire [15:0] reg_addr,
    input  wire [31:0] reg_wdata,
    output reg  [31:0] reg_rdata,
    output reg         reg_done,

    // 48 kHz Stereo PCM output (signed 16-bit, handed to HandheldTop AudioV0)
    output reg  signed [15:0] audio_left,
    output reg  signed [15:0] audio_right
);
    // -------------------------------------------------------------------------
    // Constants & 48 kHz sample clock divider
    // -------------------------------------------------------------------------
    localparam [31:0] MAGIC_ID     = 32'h4352_5431; // "CRT1"
    localparam [31:0] PCM_MAGIC_ID = 32'h5043_4D31; // "PCM1"
    localparam integer SAMPLE_DIV = (CLK_HZ + 24000) / 48000; // 350 @ 16.778 MHz -> 47,938 Hz

    localparam [2:0] SFX_NONE      = 3'd0;
    localparam [2:0] SFX_POWER_ON  = 3'd1;
    localparam [2:0] SFX_POWER_OFF = 3'd2;
    localparam [2:0] SFX_NAV_TICK  = 3'd3;
    localparam [2:0] SFX_CONFIRM   = 3'd4;
    localparam [2:0] SFX_BACK      = 3'd5;

    // 24-bit phase increments at fs = 47,938 Hz: round(f * 2^24 / 47938)
    localparam [23:0] INC_60HZ     = 24'd20_999;
    localparam [23:0] INC_LFO      = 24'd105;       // ~0.30 Hz subtle phosphor sweep breath
    localparam [23:0] INC_115HZ    = 24'd40_248;    // Degauss thump start
    localparam [23:0] INC_85HZ     = 24'd29_748;    // Degauss thump floor
    localparam [23:0] INC_195HZ    = 24'd68_247;    // Cathode pop start
    localparam [23:0] INC_65HZ     = 24'd22_749;    // Cathode pop floor
    localparam [23:0] INC_360HZ    = 24'd125_995;   // Power-on flyback sweep start
    localparam [23:0] INC_7800HZ   = 24'd2_729_896; // Power-on flyback sweep cap
    localparam [23:0] INC_7200HZ   = 24'd2_519_904; // Power-off flyback sweep start
    localparam [23:0] INC_140HZ    = 24'd48_998;    // Power-off flyback sweep floor
    localparam [23:0] INC_1380HZ   = 24'd482_981;   // Nav tick subtle ping
    localparam [23:0] INC_880HZ    = 24'd307_988;   // Confirm step 1
    localparam [23:0] INC_1320HZ   = 24'd461_982;   // Confirm step 2
    localparam [23:0] INC_660HZ    = 24'd230_991;   // Back step 1
    localparam [23:0] INC_440HZ    = 24'd153_994;   // Back step 2

    reg [9:0]  sample_div_cnt = 10'd0;
    reg        sample_tick    = 1'b0;
    reg [11:0] sample_tick_cnt = 12'd0;

    // -------------------------------------------------------------------------
    // Host-writable control registers
    // -------------------------------------------------------------------------
    reg        reg_busy       = 1'b0; // Guarantees strictly 1 execute per SpiReceiverFifo 2-cycle transfer
    reg        reg_master_en  = 1'b0;
    reg        reg_hum_en     = 1'b0;
    reg        reg_sfx_en     = 1'b1;
    reg [7:0]  reg_hum_vol    = 8'h68; // Cozy ambient CRT transformer buzz
    reg [7:0]  reg_sfx_vol    = 8'hC8; // Punchy CRT power on/off & UI SFX
    reg [7:0]  reg_static_vol = 8'h58; // Subtle electrostatic glass static/crackle

    // PCM1 FIFO control & state (4096 x 32-bit BRAM = 4 RAMB36E1)
    reg        reg_pcm_en     = 1'b0;
    reg        reg_pcm_stereo = 1'b0;
    reg [1:0]  reg_pcm_rate   = 2'd1; // Default 24 kHz
    reg [7:0]  reg_pcm_vol    = 8'hFF;

    (* ram_style = "block" *) reg [31:0] pcm_mem [0:4095];
    reg [31:0] pcm_bram_dout  = 32'd0;
    reg [12:0] pcm_wr_ptr     = 13'd0;
    reg [12:0] pcm_rd_ptr     = 13'd0;
    reg        pcm_rd_pending = 1'b0;
    reg        pcm_mono_hi_valid = 1'b0;
    reg signed [15:0] pcm_mono_hi = 16'sd0;
    reg [1:0]  pcm_rate_cnt   = 2'd0;
    reg        pcm_interp_mid = 1'b0;
    reg        pcm_underrun   = 1'b0;
    reg signed [15:0] pcm_prev_l = 16'sd0;
    reg signed [15:0] pcm_prev_r = 16'sd0;
    reg signed [15:0] pcm_cur_l  = 16'sd0;
    reg signed [15:0] pcm_cur_r  = 16'sd0;
    reg signed [15:0] r_crt_out_l = 16'sd0;
    reg signed [15:0] r_crt_out_r = 16'sd0;

    wire [12:0] pcm_level   = pcm_wr_ptr - pcm_rd_ptr;
    wire [12:0] pcm_free    = 13'd4096 - pcm_level;
    wire        pcm_full    = (pcm_level == 13'd4096);
    wire        pcm_empty   = (pcm_level == 13'd0);
    wire        pcm_playing = reg_pcm_en && (!pcm_empty || pcm_mono_hi_valid);

    wire        bus_fire       = reg_enable && !reg_busy;
    wire        pcm_clear_fire = bus_fire && reg_write && (reg_addr[15:8] == 8'h00) && (reg_addr[7:2] == 6'h09) && reg_wdata[4];
    wire        pcm_fifo_wr_en = bus_fire && reg_write && reg_addr[12] && !pcm_full && !pcm_clear_fire;
    wire        pcm_need_pop   = sample_tick && reg_pcm_en && (pcm_rate_cnt == 2'd0) && !(!reg_pcm_stereo && pcm_mono_hi_valid);
    wire        pcm_fifo_rd_en = pcm_need_pop && !pcm_empty && !pcm_clear_fire;

    always @(posedge clk) begin
        if (pcm_fifo_wr_en)
            pcm_mem[pcm_wr_ptr[11:0]] <= reg_wdata;
        if (pcm_fifo_rd_en)
            pcm_bram_dout <= pcm_mem[pcm_rd_ptr[11:0]];
    end

    // Trigger latch (captured on host write, consumed on next sample_tick)
    reg        trig_pending   = 1'b0;
    reg [2:0]  trig_cmd       = SFX_NONE;

    // Active SFX state
    reg [2:0]  sfx_active     = SFX_NONE;
    reg [15:0] sfx_sample_cnt = 16'd0;

    // -------------------------------------------------------------------------
    // Quarter-wave symmetric sine LUT: 256-entry full wave -> signed [-255..+255]
    // Strictly zero DC offset across all 256 phase indices.
    // -------------------------------------------------------------------------
    function automatic [7:0] sin_q64(input [5:0] idx);
        case (idx)
            6'd0:  sin_q64 = 8'd3;   6'd1:  sin_q64 = 8'd9;   6'd2:  sin_q64 = 8'd16;  6'd3:  sin_q64 = 8'd22;
            6'd4:  sin_q64 = 8'd28;  6'd5:  sin_q64 = 8'd34;  6'd6:  sin_q64 = 8'd40;  6'd7:  sin_q64 = 8'd47;
            6'd8:  sin_q64 = 8'd53;  6'd9:  sin_q64 = 8'd59;  6'd10: sin_q64 = 8'd65;  6'd11: sin_q64 = 8'd71;
            6'd12: sin_q64 = 8'd77;  6'd13: sin_q64 = 8'd83;  6'd14: sin_q64 = 8'd89;  6'd15: sin_q64 = 8'd95;
            6'd16: sin_q64 = 8'd100; 6'd17: sin_q64 = 8'd106; 6'd18: sin_q64 = 8'd112; 6'd19: sin_q64 = 8'd117;
            6'd20: sin_q64 = 8'd123; 6'd21: sin_q64 = 8'd128; 6'd22: sin_q64 = 8'd134; 6'd23: sin_q64 = 8'd139;
            6'd24: sin_q64 = 8'd144; 6'd25: sin_q64 = 8'd149; 6'd26: sin_q64 = 8'd154; 6'd27: sin_q64 = 8'd159;
            6'd28: sin_q64 = 8'd164; 6'd29: sin_q64 = 8'd169; 6'd30: sin_q64 = 8'd173; 6'd31: sin_q64 = 8'd178;
            6'd32: sin_q64 = 8'd182; 6'd33: sin_q64 = 8'd187; 6'd34: sin_q64 = 8'd191; 6'd35: sin_q64 = 8'd195;
            6'd36: sin_q64 = 8'd199; 6'd37: sin_q64 = 8'd203; 6'd38: sin_q64 = 8'd207; 6'd39: sin_q64 = 8'd210;
            6'd40: sin_q64 = 8'd214; 6'd41: sin_q64 = 8'd217; 6'd42: sin_q64 = 8'd220; 6'd43: sin_q64 = 8'd223;
            6'd44: sin_q64 = 8'd226; 6'd45: sin_q64 = 8'd229; 6'd46: sin_q64 = 8'd232; 6'd47: sin_q64 = 8'd234;
            6'd48: sin_q64 = 8'd237; 6'd49: sin_q64 = 8'd239; 6'd50: sin_q64 = 8'd241; 6'd51: sin_q64 = 8'd243;
            6'd52: sin_q64 = 8'd245; 6'd53: sin_q64 = 8'd247; 6'd54: sin_q64 = 8'd248; 6'd55: sin_q64 = 8'd249;
            6'd56: sin_q64 = 8'd251; 6'd57: sin_q64 = 8'd252; 6'd58: sin_q64 = 8'd253; 6'd59: sin_q64 = 8'd253;
            6'd60: sin_q64 = 8'd254; 6'd61: sin_q64 = 8'd254; 6'd62: sin_q64 = 8'd255; 6'd63: sin_q64 = 8'd255;
        endcase
    endfunction

    function automatic signed [13:0] sin_wave(input [7:0] ph);
        reg [5:0] q_idx;
        reg [7:0] mag;
        begin
            q_idx = ph[6] ? ~ph[5:0] : ph[5:0];
            mag   = sin_q64(q_idx);
            sin_wave = ph[7] ? -$signed({6'b000000, mag}) : $signed({6'b000000, mag});
        end
    endfunction

    function automatic signed [15:0] clamp16(input signed [23:0] val);
        begin
            if (val > 24'sd32767)
                clamp16 = 16'sd32767;
            else if (val < -24'sd32767)
                clamp16 = -16'sd32767;
            else
                clamp16 = val[15:0];
        end
    endfunction

    // -------------------------------------------------------------------------
    // Register bus read/write (strictly single-execute MemoryInterface handshake)
    // -------------------------------------------------------------------------
    always @(posedge clk) begin
        if (reset) begin
            reg_rdata      <= 32'd0;
            reg_done       <= 1'b0;
            reg_busy       <= 1'b0;
            reg_master_en  <= 1'b0;
            reg_hum_en     <= 1'b0;
            reg_sfx_en     <= 1'b1;
            reg_hum_vol    <= 8'h68;
            reg_sfx_vol    <= 8'hC8;
            reg_static_vol <= 8'h58;
            reg_pcm_en     <= 1'b0;
            reg_pcm_stereo <= 1'b0;
            reg_pcm_rate   <= 2'd1;
            reg_pcm_vol    <= 8'hFF;
            pcm_wr_ptr     <= 13'd0;
            trig_pending   <= 1'b0;
            trig_cmd       <= SFX_NONE;
        end else begin
            if (sample_tick && trig_pending) begin
                trig_pending <= 1'b0;
            end

            if (pcm_clear_fire) begin
                pcm_wr_ptr <= 13'd0;
            end else if (pcm_fifo_wr_en) begin
                pcm_wr_ptr <= pcm_wr_ptr + 13'd1;
            end

            if (reg_busy) begin
                reg_busy <= 1'b0;
                reg_done <= 1'b0;
            end else if (reg_enable) begin
                reg_busy <= 1'b1;
                reg_done <= 1'b1;
                if (reg_write) begin
                    if (reg_addr[15:8] == 8'h00) begin
                        case (reg_addr[7:2])
                            6'h01: begin // 0x04 REG_CTRL
                                reg_master_en <= reg_wdata[0];
                                reg_hum_en    <= reg_wdata[1];
                                reg_sfx_en    <= reg_wdata[2];
                            end
                            6'h02: begin // 0x08 REG_VOL
                                reg_hum_vol    <= reg_wdata[7:0];
                                reg_sfx_vol    <= reg_wdata[15:8];
                                reg_static_vol <= reg_wdata[23:16];
                            end
                            6'h03: begin // 0x0C REG_TRIG
                                trig_pending <= 1'b1;
                                trig_cmd     <= reg_wdata[2:0];
                            end
                            6'h09: begin // 0x24 PCM_CTRL
                                reg_pcm_en     <= reg_wdata[0];
                                reg_pcm_stereo <= reg_wdata[1];
                                reg_pcm_rate   <= reg_wdata[3:2];
                                reg_pcm_vol    <= reg_wdata[15:8];
                            end
                            default: begin end
                        endcase
                    end
                end else begin
                    if (reg_addr[15:8] == 8'h00) begin
                        case (reg_addr[7:2])
                            6'h00: reg_rdata <= MAGIC_ID;
                            6'h01: reg_rdata <= {29'd0, reg_sfx_en, reg_hum_en, reg_master_en};
                            6'h02: reg_rdata <= {8'd0, reg_static_vol, reg_sfx_vol, reg_hum_vol};
                            6'h04: reg_rdata <= {16'd0, sample_tick_cnt, sfx_active, (sfx_active != SFX_NONE)};
                            6'h08: reg_rdata <= PCM_MAGIC_ID;
                            6'h09: reg_rdata <= {16'd0, reg_pcm_vol, 4'd0, reg_pcm_rate, reg_pcm_stereo, reg_pcm_en};
                            6'h0A: reg_rdata <= {1'b0, pcm_underrun, pcm_playing, pcm_free, 3'd0, pcm_level};
                            default: reg_rdata <= 32'd0;
                        endcase
                    end else begin
                        reg_rdata <= 32'd0;
                    end
                end
            end else begin
                reg_done <= 1'b0;
            end
        end
    end

    // -------------------------------------------------------------------------
    // 48 kHz sample tick generator
    // -------------------------------------------------------------------------
    localparam [9:0] SAMPLE_DIV_LAST = SAMPLE_DIV[9:0] - 10'd1;

    always @(posedge clk) begin
        if (reset) begin
            sample_div_cnt  <= 10'd0;
            sample_tick     <= 1'b0;
            sample_tick_cnt <= 12'd0;
        end else begin
            if (sample_div_cnt == SAMPLE_DIV_LAST) begin
                sample_div_cnt  <= 10'd0;
                sample_tick     <= 1'b1;
                sample_tick_cnt <= sample_tick_cnt + 12'd1;
            end else begin
                sample_div_cnt <= sample_div_cnt + 10'd1;
                sample_tick    <= 1'b0;
            end
        end
    end

    // -------------------------------------------------------------------------
    // Oscillators, LFSR noise/filters, and envelope state (48 kHz domain)
    // -------------------------------------------------------------------------
    reg [23:0] ph_60       = 24'd0;
    reg [23:0] ph_lfo      = 24'd0;
    reg [23:0] ph_sweep    = 24'd0;
    reg [23:0] sweep_inc   = 24'd0;
    reg [23:0] ph_thump    = 24'd0;
    reg [23:0] thump_inc   = 24'd0;

    // 24-bit Galois LFSR + warm bandpass filter states
    reg [23:0] lfsr        = 24'hACE123;
    reg signed [11:0] lp_fast   = 12'sd0; // ~2.2 kHz low-pass
    reg signed [11:0] lp_slow   = 12'sd0; // ~450 Hz DC/low-cut reference
    reg signed [11:0] bp_prev   = 12'sd0; // 1-sample delay for subtle stereo decorrelation
    reg [7:0]  crackle_env      = 8'd0;
    reg [1:0]  crackle_div      = 2'd0;

    // Smooth click-free envelopes (0..255)
    reg [7:0]  master_env  = 8'd0;
    reg [1:0]  master_div  = 2'd0;
    reg [7:0]  hum_env     = 8'd0;
    reg [3:0]  hum_div     = 4'd0;

    // SFX sub-envelopes (0..255)
    reg [7:0]  env_sweep   = 8'd0;
    reg [7:0]  env_thump   = 8'd0;
    reg [7:0]  env_noise   = 8'd0;

    // Shared single 18x9 time-multiplexed multiplier pipeline (19 cycles out of 350 per 48 kHz sample)
    reg [4:0]         mul_step     = 5'd0;
    reg signed [13:0] r_hum_l      = 14'sd0;
    reg signed [13:0] r_hum_r      = 14'sd0;
    reg signed [13:0] r_bp_now     = 14'sd0;
    reg signed [13:0] r_bp_prev    = 14'sd0;
    reg signed [13:0] r_hp_now     = 14'sd0;
    reg signed [13:0] r_sweep_mix  = 14'sd0;
    reg signed [13:0] r_thump_mix  = 14'sd0;
    reg [8:0]         r_breath_q8  = 9'd240;

    reg signed [13:0] t_sfx_tone   = 14'sd0;
    reg signed [13:0] t_sfx_l      = 14'sd0;
    reg signed [13:0] t_sfx_r      = 14'sd0;
    reg signed [13:0] t_stat_l     = 14'sd0;
    reg signed [13:0] t_stat_r     = 14'sd0;
    reg signed [17:0] t_mix_l      = 18'sd0;
    reg signed [17:0] t_mix_r      = 18'sd0;

    // Combinational helpers evaluated on sample_tick (explicitly sign-extended to 14 bits)
    wire [7:0]  p60   = ph_60[23:16];
    wire [7:0]  p120  = ph_60[22:15];
    wire [7:0]  p240  = ph_60[21:14];
    wire [7:0]  p360  = ph_60[22:15] + ph_60[21:14];
    wire [7:0]  p480  = ph_60[20:13];
    wire [7:0]  p720  = ph_60[21:14] + ph_60[20:13];

    wire signed [13:0] w_s60   = sin_wave(p60);
    wire signed [13:0] w_s120  = sin_wave(p120);
    wire signed [13:0] w_s240  = sin_wave(p240);
    wire signed [13:0] w_s360  = sin_wave(p360);
    wire signed [13:0] w_s480  = sin_wave(p480);
    wire signed [13:0] w_s720  = sin_wave(p720);
    wire signed [13:0] w_lfo   = sin_wave(ph_lfo[23:16]);

    wire signed [13:0] w_swp1  = sin_wave(ph_sweep[23:16]);
    wire signed [13:0] w_swp2  = sin_wave(ph_sweep[22:15]);
    wire signed [13:0] w_thp1  = sin_wave(ph_thump[23:16]);
    wire signed [13:0] w_thp2  = sin_wave(ph_thump[22:15]);
    wire signed [13:0] w_thp3  = sin_wave(ph_thump[22:15] + ph_thump[23:16]);

    // Noise sample (-256..+255) and warm bandpass/highpass taps
    wire signed [11:0] w_noise_raw = {{3{lfsr[8]}}, lfsr[8:0]};
    wire signed [11:0] w_bp_now    = lp_fast - lp_slow;
    wire signed [11:0] w_hp_now    = w_noise_raw - lp_fast;
    wire signed [13:0] w_bp_now14  = {{2{w_bp_now[11]}}, w_bp_now};
    wire signed [13:0] w_bp_prev14 = {{2{bp_prev[11]}},  bp_prev};
    wire signed [13:0] w_hp_now14  = {{2{w_hp_now[11]}}, w_hp_now};

    // Harmonic CRT hum stack (zero DC, rich 120/240/360/480 Hz presence for small speakers + deep 60 Hz for HP/HDMI)
    wire signed [13:0] w_hum_base =
        (w_s60  >>> 2) +
        w_s120 +
        (w_s240 - (w_s240 >>> 2)) +
        (w_s360 >>> 1) +
        (w_s480 >>> 2) +
        (w_s720 >>> 3);

    // Subtle right-channel harmonic skew for warm stereo width without phase cancellation
    wire signed [13:0] w_hum_base_r =
        (w_s60  >>> 2) +
        w_s120 +
        (w_s240 - (w_s240 >>> 2)) +
        (w_s360 >>> 1) +
        (w_s480 >>> 2) -
        (w_s720 >>> 3);

    // Slow phosphor sweep breathing factor (~240 +/- 15 out of 256, always positive 9-bit)
    wire signed [13:0] w_breath_s = 14'sd240 + (w_lfo >>> 4);

    // SFX tone composite (depends on active SFX)
    wire signed [13:0] w_thump_mix = w_thp1 + (w_thp2 >>> 1) + (w_thp3 >>> 2);
    wire signed [13:0] w_sweep_mix = (sfx_active == SFX_POWER_OFF) ? (w_swp1 + (w_swp2 >>> 2)) : w_swp1;

    // PCM1 linear midpoint interpolation (24 kHz mode) and volume scaling (0xFF = exact 256/256 unity)
    wire signed [16:0] w_pcm_sum_l  = {pcm_prev_l[15], pcm_prev_l} + {pcm_cur_l[15], pcm_cur_l};
    wire signed [16:0] w_pcm_sum_r  = {pcm_prev_r[15], pcm_prev_r} + {pcm_cur_r[15], pcm_cur_r};
    wire signed [15:0] w_pcm_out_l  = pcm_interp_mid ? $signed(w_pcm_sum_l[16:1]) : pcm_cur_l;
    wire signed [15:0] w_pcm_out_r  = pcm_interp_mid ? $signed(w_pcm_sum_r[16:1]) : pcm_cur_r;
    wire        [8:0]  w_pcm_vol_q8 = (reg_pcm_vol == 8'hFF) ? 9'd256 : {1'b0, reg_pcm_vol};

    // Single shared signed 18-bit x unsigned 9-bit multiplier
    reg  signed [17:0] mul_a;
    reg         [8:0]  mul_b;
    always @(*) begin
        mul_a = 18'sd0;
        mul_b = 9'd0;
        case (mul_step)
            5'd1:  begin mul_a = {{4{r_hum_l[13]}},     r_hum_l};     mul_b = r_breath_q8;          end
            5'd2:  begin mul_a = {{4{r_hum_r[13]}},     r_hum_r};     mul_b = r_breath_q8;          end
            5'd3:  begin mul_a = {{4{r_hp_now[13]}},    r_hp_now};    mul_b = {1'b0, crackle_env};  end
            5'd4:  begin mul_a = {{4{r_sweep_mix[13]}}, r_sweep_mix}; mul_b = {1'b0, env_sweep};    end
            5'd5:  begin mul_a = {{4{r_thump_mix[13]}}, r_thump_mix}; mul_b = {1'b0, env_thump};    end
            5'd6:  begin mul_a = {{4{r_bp_now[13]}},    r_bp_now};    mul_b = {1'b0, env_noise};    end
            5'd7:  begin mul_a = {{4{r_bp_prev[13]}},   r_bp_prev};   mul_b = {1'b0, env_noise};    end
            5'd8:  begin mul_a = {{4{r_hum_l[13]}},     r_hum_l};     mul_b = {1'b0, hum_env};      end
            5'd9:  begin mul_a = {{4{r_hum_r[13]}},     r_hum_r};     mul_b = {1'b0, hum_env};      end
            5'd10: begin mul_a = {{4{t_stat_l[13]}},    t_stat_l};    mul_b = {1'b0, hum_env};      end
            5'd11: begin mul_a = {{4{t_stat_r[13]}},    t_stat_r};    mul_b = {1'b0, hum_env};      end
            5'd12: begin mul_a = {{4{r_hum_l[13]}},     r_hum_l};     mul_b = {1'b0, reg_hum_vol};  end
            5'd13: begin mul_a = {{4{r_hum_r[13]}},     r_hum_r};     mul_b = {1'b0, reg_hum_vol};  end
            5'd14: begin mul_a = {{4{t_stat_l[13]}},    t_stat_l};    mul_b = {1'b0, reg_static_vol}; end
            5'd15: begin mul_a = {{4{t_stat_r[13]}},    t_stat_r};    mul_b = {1'b0, reg_static_vol}; end
            5'd16: begin mul_a = {{4{t_sfx_l[13]}},     t_sfx_l};     mul_b = {1'b0, reg_sfx_vol};  end
            5'd17: begin mul_a = {{4{t_sfx_r[13]}},     t_sfx_r};     mul_b = {1'b0, reg_sfx_vol};  end
            5'd18: begin mul_a = t_mix_l;                              mul_b = {1'b0, master_env};   end
            5'd19: begin mul_a = t_mix_r;                              mul_b = {1'b0, master_env};   end
            5'd20: begin mul_a = {{2{w_pcm_out_l[15]}}, w_pcm_out_l};  mul_b = w_pcm_vol_q8;         end
            5'd21: begin mul_a = {{2{w_pcm_out_r[15]}}, w_pcm_out_r};  mul_b = w_pcm_vol_q8;         end
            default: begin mul_a = 18'sd0; mul_b = 9'd0; end
        endcase
    end

    wire signed [27:0] mul_p = {{10{mul_a[17]}}, mul_a} * $signed({19'd0, mul_b});
    wire signed [13:0] mul_shr8_14 = $signed(mul_p[21:8]);
    wire signed [13:0] mul_shr7_14 = $signed(mul_p[20:7]);
    wire signed [17:0] mul_shr5_18 = $signed(mul_p[22:5]);
    wire signed [17:0] mul_shr2_18 = $signed(mul_p[19:2]);
    wire signed [23:0] mul_shr8_24 = $signed({{4{mul_p[27]}}, mul_p[27:8]});

    always @(posedge clk) begin
        if (reset) begin
            ph_60             <= 24'd0;
            ph_lfo            <= 24'd0;
            ph_sweep          <= 24'd0;
            sweep_inc         <= 24'd0;
            ph_thump          <= 24'd0;
            thump_inc         <= 24'd0;
            lfsr              <= 24'hACE123;
            lp_fast           <= 12'sd0;
            lp_slow           <= 12'sd0;
            bp_prev           <= 12'sd0;
            crackle_env       <= 8'd0;
            crackle_div       <= 2'd0;
            master_env        <= 8'd0;
            master_div        <= 2'd0;
            hum_env           <= 8'd0;
            hum_div           <= 4'd0;
            sfx_active        <= SFX_NONE;
            sfx_sample_cnt    <= 16'd0;
            env_sweep         <= 8'd0;
            env_thump         <= 8'd0;
            env_noise         <= 8'd0;
            mul_step          <= 5'd0;
            r_hum_l           <= 14'sd0;
            r_hum_r           <= 14'sd0;
            r_bp_now          <= 14'sd0;
            r_bp_prev         <= 14'sd0;
            r_hp_now          <= 14'sd0;
            r_sweep_mix       <= 14'sd0;
            r_thump_mix       <= 14'sd0;
            r_breath_q8       <= 9'd240;
            t_sfx_tone        <= 14'sd0;
            t_sfx_l           <= 14'sd0;
            t_sfx_r           <= 14'sd0;
            t_stat_l          <= 14'sd0;
            t_stat_r          <= 14'sd0;
            t_mix_l           <= 18'sd0;
            t_mix_r           <= 18'sd0;
            r_crt_out_l       <= 16'sd0;
            r_crt_out_r       <= 16'sd0;
            pcm_rd_ptr        <= 13'd0;
            pcm_rd_pending    <= 1'b0;
            pcm_mono_hi_valid <= 1'b0;
            pcm_mono_hi       <= 16'sd0;
            pcm_rate_cnt      <= 2'd0;
            pcm_interp_mid    <= 1'b0;
            pcm_underrun      <= 1'b0;
            pcm_prev_l        <= 16'sd0;
            pcm_prev_r        <= 16'sd0;
            pcm_cur_l         <= 16'sd0;
            pcm_cur_r         <= 16'sd0;
            audio_left        <= 16'sd0;
            audio_right       <= 16'sd0;
        end else begin
            // PCM1 FIFO clear (synchronized with pcm_wr_ptr reset)
            if (pcm_clear_fire) begin
                pcm_rd_ptr        <= 13'd0;
                pcm_rd_pending    <= 1'b0;
                pcm_mono_hi_valid <= 1'b0;
                pcm_rate_cnt      <= 2'd0;
                pcm_interp_mid    <= 1'b0;
                pcm_underrun      <= 1'b0;
                pcm_prev_l        <= 16'sd0;
                pcm_prev_r        <= 16'sd0;
                pcm_cur_l         <= 16'sd0;
                pcm_cur_r         <= 16'sd0;
            end else if (pcm_rd_pending) begin
                // Capture 1-cycle BRAM read result (arrives well before mul_step 20/21)
                pcm_rd_pending <= 1'b0;
                if (reg_pcm_stereo) begin
                    pcm_cur_l <= $signed(pcm_bram_dout[15:0]);
                    pcm_cur_r <= $signed(pcm_bram_dout[31:16]);
                end else begin
                    pcm_cur_l         <= $signed(pcm_bram_dout[15:0]);
                    pcm_cur_r         <= $signed(pcm_bram_dout[15:0]);
                    pcm_mono_hi       <= $signed(pcm_bram_dout[31:16]);
                    pcm_mono_hi_valid <= 1'b1;
                end
            end

            // Execute 21-cycle shared-multiplier sequence per 48 kHz sample (CRT1 + PCM1 mix)
            if (mul_step != 5'd0) begin
                case (mul_step)
                    5'd1:  r_hum_l    <= mul_shr8_14;
                    5'd2:  r_hum_r    <= mul_shr8_14;
                    5'd3:  begin
                        t_stat_l  <= (r_bp_now  >>> 2) + mul_shr8_14;
                        t_stat_r  <= (r_bp_prev >>> 2) - mul_shr8_14;
                    end
                    5'd4:  t_sfx_tone <= mul_shr7_14;
                    5'd5:  t_sfx_tone <= t_sfx_tone + mul_shr7_14;
                    5'd6:  t_sfx_l    <= t_sfx_tone + mul_shr7_14;
                    5'd7:  t_sfx_r    <= t_sfx_tone + mul_shr7_14;
                    5'd8:  r_hum_l    <= mul_shr8_14;
                    5'd9:  r_hum_r    <= mul_shr8_14;
                    5'd10: t_stat_l   <= mul_shr8_14;
                    5'd11: t_stat_r   <= mul_shr8_14;
                    5'd12: t_mix_l    <= mul_shr5_18;
                    5'd13: t_mix_r    <= mul_shr5_18;
                    5'd14: t_mix_l    <= t_mix_l + mul_shr5_18;
                    5'd15: t_mix_r    <= t_mix_r + mul_shr5_18;
                    5'd16: t_mix_l    <= t_mix_l + mul_shr2_18;
                    5'd17: t_mix_r    <= t_mix_r + mul_shr2_18;
                    5'd18: r_crt_out_l <= clamp16(mul_shr8_24);
                    5'd19: r_crt_out_r <= clamp16(mul_shr8_24);
                    5'd20: audio_left  <= clamp16({{8{r_crt_out_l[15]}}, r_crt_out_l} + mul_shr8_24);
                    5'd21: audio_right <= clamp16({{8{r_crt_out_r[15]}}, r_crt_out_r} + mul_shr8_24);
                    default: begin end
                endcase
                if (mul_step == 5'd21)
                    mul_step <= 5'd0;
                else
                    mul_step <= mul_step + 5'd1;
            end

            if (sample_tick) begin
                // Capture current oscillator/noise snapshot and kick off 21-cycle shared-mul pipeline
                r_hum_l     <= w_hum_base;
                r_hum_r     <= w_hum_base_r;
                r_bp_now    <= w_bp_now14;
                r_bp_prev   <= w_bp_prev14;
                r_hp_now    <= w_hp_now14;
                r_sweep_mix <= w_sweep_mix;
                r_thump_mix <= w_thump_mix;
                r_breath_q8 <= w_breath_s[8:0];
                mul_step    <= 5'd1;

                // PCM1 FIFO sample advance (skipped on same cycle as explicit FIFO clear)
                if (!pcm_clear_fire) begin
                    if (reg_pcm_en) begin
                        if (pcm_rate_cnt == 2'd0) begin
                            pcm_prev_l     <= pcm_cur_l;
                            pcm_prev_r     <= pcm_cur_r;
                            pcm_interp_mid <= (reg_pcm_rate == 2'd1);
                            if (!reg_pcm_stereo && pcm_mono_hi_valid) begin
                                pcm_cur_l         <= pcm_mono_hi;
                                pcm_cur_r         <= pcm_mono_hi;
                                pcm_mono_hi_valid <= 1'b0;
                            end else if (!pcm_empty) begin
                                pcm_rd_ptr     <= pcm_rd_ptr + 13'd1;
                                pcm_rd_pending <= 1'b1;
                            end else begin
                                pcm_underrun   <= 1'b1;
                                pcm_interp_mid <= 1'b0;
                                pcm_cur_l      <= (pcm_cur_l == -16'sd1) ? 16'sd0 : (pcm_cur_l >>> 1);
                                pcm_cur_r      <= (pcm_cur_r == -16'sd1) ? 16'sd0 : (pcm_cur_r >>> 1);
                            end
                        end else begin
                            pcm_interp_mid <= 1'b0;
                        end
                        pcm_rate_cnt <= (pcm_rate_cnt == reg_pcm_rate) ? 2'd0 : (pcm_rate_cnt + 2'd1);
                    end else begin
                        pcm_rate_cnt   <= 2'd0;
                        pcm_interp_mid <= 1'b0;
                        pcm_prev_l     <= 16'sd0;
                        pcm_prev_r     <= 16'sd0;
                        pcm_cur_l      <= (pcm_cur_l == -16'sd1) ? 16'sd0 : (pcm_cur_l >>> 1);
                        pcm_cur_r      <= (pcm_cur_r == -16'sd1) ? 16'sd0 : (pcm_cur_r >>> 1);
                    end
                end

                // Advance continuous oscillators & LFSR
                ph_60  <= ph_60  + INC_60HZ;
                ph_lfo <= ph_lfo + INC_LFO;
                lfsr   <= lfsr[0] ? ((lfsr >> 1) ^ 24'hE10000) : (lfsr >> 1);

                // Update warm bandpass filter states
                lp_fast <= lp_fast + ((w_noise_raw - lp_fast) >>> 2);
                lp_slow <= lp_slow + ((lp_fast - lp_slow) >>> 4);
                bp_prev <= w_bp_now;

                // Sparse soft electrostatic tube micro-crackle (avg ~1 every 1.4 sec)
                crackle_div <= crackle_div + 2'd1;
                if (lfsr[23:8] == 16'h5A3C && crackle_env == 8'd0) begin
                    crackle_env <= 8'd112;
                end else if (crackle_env != 8'd0 && crackle_div == 2'd0) begin
                    crackle_env <= (crackle_env > 8'd2) ? (crackle_env - 8'd2) : 8'd0;
                end

                // Smooth click-free master envelope (~21 ms full ramp)
                master_div <= master_div + 2'd1;
                if (master_div == 2'd0) begin
                    if (reg_master_en && master_env < 8'd255)
                        master_env <= master_env + 8'd1;
                    else if (!reg_master_en && master_env > 8'd0)
                        master_env <= master_env - 8'd1;
                end

                // Smooth hum envelope (~65 ms fade-in; fast duck during Power-Off)
                hum_div <= hum_div + 4'd1;
                if (sfx_active == SFX_POWER_OFF) begin
                    if (hum_div[1:0] == 2'd0 && hum_env > 8'd0)
                        hum_env <= (hum_env > 8'd4) ? (hum_env - 8'd4) : 8'd0;
                end else if (hum_div == 4'd0) begin
                    if (reg_hum_en && hum_env < 8'd255)
                        hum_env <= (hum_env <= 8'd252) ? (hum_env + 8'd3) : 8'd255;
                    else if (!reg_hum_en && hum_env > 8'd0)
                        hum_env <= (hum_env >= 8'd3) ? (hum_env - 8'd3) : 8'd0;
                end

                // Handle new SFX triggers (takes priority immediately)
                if (trig_pending) begin
                    if (!reg_sfx_en || trig_cmd == SFX_NONE) begin
                        sfx_active <= SFX_NONE;
                        env_sweep  <= 8'd0;
                        env_thump  <= 8'd0;
                        env_noise  <= 8'd0;
                    end else begin
                        sfx_active     <= trig_cmd;
                        sfx_sample_cnt <= 16'd0;
                        ph_sweep       <= 24'd0;
                        ph_thump       <= 24'd0;
                        case (trig_cmd)
                            SFX_POWER_ON: begin
                                thump_inc <= INC_115HZ;
                                sweep_inc <= INC_360HZ;
                                env_thump <= 8'd172;
                                env_noise <= 8'd196;
                                env_sweep <= 8'd0;
                            end
                            SFX_POWER_OFF: begin
                                sweep_inc <= INC_7200HZ;
                                thump_inc <= INC_195HZ;
                                env_sweep <= 8'd16;
                                env_noise <= 8'd148;
                                env_thump <= 8'd0;
                            end
                            SFX_NAV_TICK: begin
                                sweep_inc <= INC_1380HZ;
                                env_sweep <= 8'd144;
                                env_noise <= 8'd204;
                                env_thump <= 8'd0;
                            end
                            SFX_CONFIRM: begin
                                sweep_inc <= INC_880HZ;
                                env_sweep <= 8'd16;
                                env_noise <= 8'd0;
                                env_thump <= 8'd0;
                            end
                            SFX_BACK: begin
                                sweep_inc <= INC_660HZ;
                                env_sweep <= 8'd16;
                                env_noise <= 8'd0;
                                env_thump <= 8'd0;
                            end
                            default: begin
                                sfx_active <= SFX_NONE;
                                env_sweep  <= 8'd0;
                                env_thump  <= 8'd0;
                                env_noise  <= 8'd0;
                            end
                        endcase
                    end
                end else if (sfx_active != SFX_NONE) begin
                    sfx_sample_cnt <= sfx_sample_cnt + 16'd1;
                    ph_sweep       <= ph_sweep + sweep_inc;
                    ph_thump       <= ph_thump + thump_inc;

                    case (sfx_active)
                        SFX_POWER_ON: begin
                            if (sfx_sample_cnt[4:0] == 5'd0) begin
                                if (thump_inc > INC_85HZ)
                                    thump_inc <= thump_inc - 24'd60;
                                if (env_thump > 8'd1)
                                    env_thump <= env_thump - ((env_thump >> 6) + 8'd1);
                                else
                                    env_thump <= 8'd0;
                            end

                            if (sfx_sample_cnt < 16'd288) begin
                                if (sfx_sample_cnt[2:0] == 3'd0 && env_noise > 8'd4)
                                    env_noise <= env_noise - 8'd4;
                            end else if (sfx_sample_cnt < 16'd1200) begin
                                if (sfx_sample_cnt[3:0] == 4'd0 && env_noise < 8'd192)
                                    env_noise <= env_noise + 8'd4;
                            end else if (sfx_sample_cnt[4:0] == 5'd0) begin
                                if (env_noise > 8'd1)
                                    env_noise <= env_noise - ((env_noise >> 5) + 8'd1);
                                else
                                    env_noise <= 8'd0;
                            end

                            if (sfx_sample_cnt >= 16'd960) begin
                                if (sfx_sample_cnt[1:0] == 2'd0 && sweep_inc < INC_7800HZ) begin
                                    sweep_inc <= sweep_inc + (sweep_inc >> 10) + 24'd45;
                                end
                                if (sfx_sample_cnt < 16'd5200) begin
                                    if (sfx_sample_cnt[4:0] == 5'd0 && env_sweep < 8'd168)
                                        env_sweep <= env_sweep + 8'd2;
                                end else if (sfx_sample_cnt >= 16'd8800 && sfx_sample_cnt[5:0] == 6'd0) begin
                                    if (env_sweep > 8'd1)
                                        env_sweep <= env_sweep - ((env_sweep >> 5) + 8'd1);
                                    else
                                        env_sweep <= 8'd0;
                                end
                            end

                            if (sfx_sample_cnt >= 16'd20160) begin
                                sfx_active <= SFX_NONE;
                                env_sweep  <= 8'd0;
                                env_thump  <= 8'd0;
                                env_noise  <= 8'd0;
                            end
                        end

                        SFX_POWER_OFF: begin
                            if (sfx_sample_cnt < 16'd240) begin
                                if (sfx_sample_cnt[2:0] == 3'd0 && env_sweep < 8'd168)
                                    env_sweep <= env_sweep + 8'd8;
                            end else if (sfx_sample_cnt < 16'd10500) begin
                                if (sfx_sample_cnt[1:0] == 2'd0 && sweep_inc > INC_140HZ) begin
                                    sweep_inc <= sweep_inc - (sweep_inc >> 9) - 24'd8;
                                end
                            end else if (sfx_sample_cnt[4:0] == 5'd0) begin
                                if (sweep_inc > INC_140HZ)
                                    sweep_inc <= sweep_inc - 24'd200;
                                if (env_sweep > 8'd2)
                                    env_sweep <= env_sweep - ((env_sweep >> 4) + 8'd2);
                                else
                                    env_sweep <= 8'd0;
                            end

                            if (sfx_sample_cnt < 16'd5200) begin
                                if (sfx_sample_cnt[4:0] == 5'd0 && env_noise > 8'd0)
                                    env_noise <= (env_noise > 8'd1) ? (env_noise - ((env_noise >> 5) + 8'd1)) : 8'd0;
                            end else if (sfx_sample_cnt == 16'd11280) begin
                                env_noise <= 8'd112;
                                env_thump <= 8'd172;
                                thump_inc <= INC_195HZ;
                                ph_thump  <= 24'd0;
                            end else if (sfx_sample_cnt > 16'd11280) begin
                                if (sfx_sample_cnt[2:0] == 3'd0 && env_noise > 8'd0)
                                    env_noise <= (env_noise > 8'd4) ? (env_noise - 8'd4) : 8'd0;
                                if (sfx_sample_cnt[4:0] == 5'd0) begin
                                    if (thump_inc > INC_65HZ)
                                        thump_inc <= thump_inc - 24'd420;
                                    if (env_thump > 8'd2)
                                        env_thump <= env_thump - ((env_thump >> 4) + 8'd2);
                                    else
                                        env_thump <= 8'd0;
                                end
                            end

                            if (sfx_sample_cnt >= 16'd17280) begin
                                sfx_active <= SFX_NONE;
                                env_sweep  <= 8'd0;
                                env_thump  <= 8'd0;
                                env_noise  <= 8'd0;
                            end
                        end

                        SFX_NAV_TICK: begin
                            if (sfx_sample_cnt[2:0] == 3'd0) begin
                                if (env_noise > 8'd5) env_noise <= env_noise - 8'd5;
                                else env_noise <= 8'd0;
                                if (env_sweep > 8'd2) env_sweep <= env_sweep - 8'd2;
                                else env_sweep <= 8'd0;
                            end
                            if (sfx_sample_cnt >= 16'd672) begin
                                sfx_active <= SFX_NONE;
                                env_sweep  <= 8'd0;
                                env_noise  <= 8'd0;
                            end
                        end

                        SFX_CONFIRM: begin
                            if (sfx_sample_cnt < 16'd144) begin
                                if (sfx_sample_cnt[1:0] == 2'd0 && env_sweep < 8'd144)
                                    env_sweep <= env_sweep + 8'd4;
                            end else if (sfx_sample_cnt == 16'd1152) begin
                                sweep_inc <= INC_1320HZ;
                                env_sweep <= 8'd156;
                            end else if (sfx_sample_cnt > 16'd1350 && sfx_sample_cnt[3:0] == 4'd0) begin
                                if (env_sweep > 8'd2)
                                    env_sweep <= env_sweep - ((env_sweep >> 5) + 8'd2);
                                else
                                    env_sweep <= 8'd0;
                            end
                            if (sfx_sample_cnt >= 16'd2688) begin
                                sfx_active <= SFX_NONE;
                                env_sweep  <= 8'd0;
                            end
                        end

                        SFX_BACK: begin
                            if (sfx_sample_cnt < 16'd128) begin
                                if (sfx_sample_cnt[1:0] == 2'd0 && env_sweep < 8'd136)
                                    env_sweep <= env_sweep + 8'd4;
                            end else if (sfx_sample_cnt == 16'd864) begin
                                sweep_inc <= INC_440HZ;
                                env_sweep <= 8'd132;
                            end else if (sfx_sample_cnt > 16'd1000 && sfx_sample_cnt[3:0] == 4'd0) begin
                                if (env_sweep > 8'd2)
                                    env_sweep <= env_sweep - ((env_sweep >> 5) + 8'd2);
                                else
                                    env_sweep <= 8'd0;
                            end
                            if (sfx_sample_cnt >= 16'd2016) begin
                                sfx_active <= SFX_NONE;
                                env_sweep  <= 8'd0;
                            end
                        end

                        default: begin
                            sfx_active <= SFX_NONE;
                            env_sweep  <= 8'd0;
                            env_thump  <= 8'd0;
                            env_noise  <= 8'd0;
                        end
                    endcase
                end
            end
        end
    end
endmodule

`default_nettype wire
