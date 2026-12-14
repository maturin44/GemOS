`timescale 1ns/1ps
`default_nettype none

module tb_crt_audio;
    // Use CLK_HZ=960000 in sim (SAMPLE_DIV=20) so 4 seconds of 48 kHz audio simulates in <1 second!
    localparam integer SIM_CLK_HZ = 960000;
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

    task automatic bus_write(input [15:0] addr, input [31:0] data);
        begin
            @(negedge clk);
            reg_enable = 1'b1;
            reg_write  = 1'b1;
            reg_addr   = addr;
            reg_wdata  = data;
            @(posedge clk);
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
            @(negedge clk);
            reg_enable = 1'b0;
        end
    endtask

    task automatic run_samples(input integer n_samples);
        integer i, cyc;
        begin
            for (i = 0; i < n_samples; i = i + 1) begin
                for (cyc = 0; cyc < 20; cyc = cyc + 1) @(posedge clk);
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

        // 1. Verify MAGIC register
        bus_read(16'h0000, rval);
        $display("MAGIC = 0x%08x (expected 0x43525431)", rval);
        if (rval !== 32'h4352_5431) $fatal(1, "MAGIC mismatch!");

        // 2. Verify boot-silent behavior (master_en=0)
        run_samples(480); // 10 ms silence
        if (audio_left !== 16'sd0 || audio_right !== 16'sd0)
            $fatal(1, "Expected silence while master_en=0!");

        // 3. Enable master + hum + sfx, trigger CRT Power-On (0.01s .. 0.61s)
        bus_write(16'h0004, 32'h0000_0007); // master_en | hum_en | sfx_en
        bus_write(16'h000C, 32'd1);         // TRIG = POWER_ON
        run_samples(28800);                 // 600 ms (covers 420 ms Power-On + 180 ms hum settle)

        // 4. Verify status cleared after Power-On
        bus_read(16'h0010, rval);
        $display("STATUS after Power-On = 0x%08x (busy=%0d)", rval, rval[0]);
        if (rval[0] !== 1'b0) $fatal(1, "Expected sfx_busy=0 after Power-On!");

        // 5. Pure ambient CRT hum + subtle static/crackle (1.5 seconds)
        run_samples(72000);

        // 6. Pip-Boy Nav Tick, Confirm, Back
        bus_write(16'h000C, 32'd3); // NAV_TICK
        run_samples(4800);          // 100 ms
        bus_write(16'h000C, 32'd4); // CONFIRM
        run_samples(7200);          // 150 ms
        bus_write(16'h000C, 32'd5); // BACK
        run_samples(7200);          // 150 ms

        // 7. CRT Power-Off collapse + hum duck (500 ms)
        bus_write(16'h000C, 32'd2); // POWER_OFF
        run_samples(24000);         // 500 ms

        // 8. Disable master_en and verify smooth fade to silence
        bus_write(16'h0004, 32'h0000_0000);
        run_samples(2400);          // 50 ms
        if (audio_left !== 16'sd0 || audio_right !== 16'sd0)
            $fatal(1, "Expected silence after master_en=0 fade!");

        $fclose(fd);
        $display("SIM PASS: wrote %0d stereo 48 kHz samples.", total_samples);
        $finish;
    end
endmodule

`default_nettype wire
