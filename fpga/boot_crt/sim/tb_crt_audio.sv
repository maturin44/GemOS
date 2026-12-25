`timescale 1ns/1ps
`default_nettype none

module tb_crt_audio;
    // Use CLK_HZ=1200000 in sim (SAMPLE_DIV=25) so 21-cycle mul pipeline fits with margin & simulates in <1s!
    localparam integer SIM_CLK_HZ = 1200000;
    reg         clk = 1'b0;
    reg         reset = 1'b1;
    reg         reg_enable = 1'b0;
    reg         reg_write  = 1'b0;
    reg  [15:0] reg_addr   = 16'd0;
    reg  [31:0] reg_wdata  = 32'd0;
    wire [31:0] reg_rdata;
    wire        reg_done;
    wire signed [15:0] audio_left;
    wire signed [15:0] audio_right;

    CrtAudioSynth #(.CLK_HZ(SIM_CLK_HZ)) dut (
        .clk(clk),
        .reset(reset),
        .reg_enable(reg_enable),
        .reg_write(reg_write),
        .reg_addr(reg_addr),
        .reg_wdata(reg_wdata),
        .reg_rdata(reg_rdata),
        .reg_done(reg_done),
        .audio_left(audio_left),
        .audio_right(audio_right)
    );

    always #5 clk = ~clk;

    integer fd;
    integer total_samples = 0;

    // Models real SpiReceiverFifo 2-cycle handshake (reg_enable held until reg_done)
    task automatic bus_write(input [15:0] addr, input [31:0] data);
        begin
            @(negedge clk);
            reg_enable = 1'b1;
            reg_write  = 1'b1;
            reg_addr   = addr;
            reg_wdata  = data;
            @(posedge clk); // Cycle 0: reg_busy 0->1, reg_done 0->1
            @(posedge clk); // Cycle 1: reg_enable STILL 1 while reg_done==1 (must NOT double-execute!)
            @(negedge clk);
            reg_enable = 1'b0;
            reg_write  = 1'b0;
        end
    endtask

    task automatic bus_read(input [15:0] addr, output [31:0] data);
        begin
            @(negedge clk);
            reg_enable = 1'b1;
            reg_write  = 1'b0;
            reg_addr   = addr;
            @(posedge clk);
            #1;
            data = reg_rdata;
            @(posedge clk);
            @(negedge clk);
            reg_enable = 1'b0;
        end
    endtask

    task automatic run_samples(input integer n_samples);
        integer i;
        begin
            for (i = 0; i < n_samples; i = i + 1) begin
                while (!dut.sample_tick) @(posedge clk);
                while (dut.mul_step != 5'd21) @(posedge clk);
                @(posedge clk);
                #1;
                $fwrite(fd, "%0d %0d\n", audio_left, audio_right);
                total_samples = total_samples + 1;
            end
        end
    endtask

    reg [31:0] rval;

    initial begin
        fd = $fopen("crt_audio_sim.txt", "w");
        repeat (10) @(posedge clk);
        reset = 1'b0;
        repeat (10) @(posedge clk);

        // 1. Verify CRT1 & PCM1 MAGIC registers
        bus_read(16'h0000, rval);
        $display("CRT MAGIC = 0x%08x (expected 0x43525431)", rval);
        if (rval !== 32'h4352_5431) $fatal(1, "CRT MAGIC mismatch!");

        bus_read(16'h0020, rval);
        $display("PCM MAGIC = 0x%08x (expected 0x50434d31)", rval);
        if (rval !== 32'h5043_4D31) $fatal(1, "PCM MAGIC mismatch!");

        // 2. Verify boot-silent behavior (master_en=0, pcm_en=0)
        run_samples(480); // 10 ms silence
        if (audio_left !== 16'sd0 || audio_right !== 16'sd0)
            $fatal(1, "Expected silence while master_en=0 and pcm_en=0!");

        // 3. Test PCM1 24 kHz mono packed with 2-cycle SpiReceiverFifo burst write (verify NO double-push!)
        bus_write(16'h0024, 32'h0000_FF10); // clear FIFO, vol=0xFF, disabled
        bus_write(16'h1000, {16'sd2000, 16'sd1000}); // word 0: S0=1000, S1=2000
        bus_write(16'h1004, {16'sd4000, 16'sd3000}); // word 1: S2=3000, S3=4000
        bus_read(16'h0028, rval);
        $display("PCM STATUS after 2 writes: level=%0d free=%0d", rval[12:0], rval[28:16]);
        if (rval[12:0] !== 13'd2 || rval[28:16] !== 13'd4094)
            $fatal(1, "FIFO level/free mismatch (double-push bug?)!");

        // Enable PCM1 mono 24 kHz (rate=1 -> bits[3:2]=01, stereo=0, en=1, vol=0xFF)
        bus_write(16'h0024, 32'h0000_FF05);
        run_samples(1); if (audio_left !== 16'sd500)  $fatal(1, "24k interp[0] got %0d exp 500",  audio_left);
        run_samples(1); if (audio_left !== 16'sd1000) $fatal(1, "24k interp[1] got %0d exp 1000", audio_left);
        run_samples(1); if (audio_left !== 16'sd1500) $fatal(1, "24k interp[2] got %0d exp 1500", audio_left);
        run_samples(1); if (audio_left !== 16'sd2000) $fatal(1, "24k interp[3] got %0d exp 2000", audio_left);
        run_samples(1); if (audio_left !== 16'sd2500) $fatal(1, "24k interp[4] got %0d exp 2500", audio_left);
        run_samples(1); if (audio_left !== 16'sd3000) $fatal(1, "24k interp[5] got %0d exp 3000", audio_left);
        run_samples(1); if (audio_left !== 16'sd3500) $fatal(1, "24k interp[6] got %0d exp 3500", audio_left);
        run_samples(1); if (audio_left !== 16'sd4000) $fatal(1, "24k interp[7] got %0d exp 4000", audio_left);
        $display("PCM1 24 kHz mono linear interpolation VERIFIED!");

        // 4. Test PCM1 48 kHz stereo + negative sample zero-decay
        bus_write(16'h0024, 32'h0000_FF10); // clear
        bus_write(16'h1000, {-16'sd6000, 16'sd6000}); // L=+6000, R=-6000
        bus_write(16'h0024, 32'h0000_FF03); // en=1, stereo=1, rate=0 (48 kHz), vol=0xFF
        run_samples(1);
        if (audio_left !== 16'sd6000 || audio_right !== -16'sd6000)
            $fatal(1, "48k stereo got L=%0d R=%0d", audio_left, audio_right);
        // Drain into underrun and verify decay reaches exact 0 (both + and -)
        run_samples(24);
        if (audio_left !== 16'sd0 || audio_right !== 16'sd0)
            $fatal(1, "Expected exact 0 after underrun decay, got L=%0d R=%0d", audio_left, audio_right);
        bus_read(16'h0028, rval);
        if (rval[30] !== 1'b1) $fatal(1, "Expected underrun bit set!");
        bus_write(16'h0024, 32'h0000_FF10); // clear & disable PCM
        bus_read(16'h0028, rval);
        if (rval[30] !== 1'b0 || rval[12:0] !== 13'd0) $fatal(1, "Expected clear to reset underrun & level!");
        $display("PCM1 48 kHz stereo + zero-decay + clear VERIFIED!");

        // 5. Enable CRT1 master + hum + sfx, trigger CRT Power-On
        bus_write(16'h0004, 32'h0000_0007); // master_en | hum_en | sfx_en
        bus_write(16'h000C, 32'd1);         // TRIG = POWER_ON
        run_samples(28800);                 // 600 ms

        bus_read(16'h0010, rval);
        $display("STATUS after Power-On = 0x%08x (busy=%0d)", rval, rval[0]);
        if (rval[0] !== 1'b0) $fatal(1, "Expected sfx_busy=0 after Power-On!");

        // 6. Pip-Boy Nav Tick, Confirm, Back, Power-Off
        bus_write(16'h000C, 32'd3); run_samples(4800);
        bus_write(16'h000C, 32'd4); run_samples(7200);
        bus_write(16'h000C, 32'd5); run_samples(7200);
        bus_write(16'h000C, 32'd2); run_samples(24000);

        // 7. Disable master_en and verify smooth fade to silence
        bus_write(16'h0004, 32'h0000_0000);
        run_samples(2400);
        if (audio_left !== 16'sd0 || audio_right !== 16'sd0)
            $fatal(1, "Expected silence after master_en=0 fade!");

        $fclose(fd);
        $display("SIM PASS: wrote %0d stereo 48 kHz samples.", total_samples);
        $finish;
    end
endmodule

`default_nettype wire
