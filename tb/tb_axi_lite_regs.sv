// SPDX-License-Identifier: Apache-2.0
// AXI-Lite register-map self-check (WRR weights + doorbell + status).
`timescale 1ns/1ps

module tb_axi_lite_regs;
  logic clk;
  logic rst_n;

  logic [7:0]  awaddr;
  logic        awvalid, awready;
  logic [31:0] wdata;
  logic [3:0]  wstrb;
  logic        wvalid, wready;
  logic [1:0]  bresp;
  logic        bvalid, bready;
  logic [7:0]  araddr;
  logic        arvalid, arready;
  logic [31:0] rdata;
  logic [1:0]  rresp;
  logic        rvalid, rready;

  logic        cmd_valid, cmd_ready;
  logic [1:0]  cmd_op;
  logic [15:0] cmd_lba;
  logic [7:0]  cmd_nsid, cmd_ruh, cmd_tag;
  logic [2:0]  cmd_tc;
  logic [31:0] cmd_wdata;
  logic        cpl_valid, cpl_ready;
  logic [7:0]  cpl_tag;
  logic [1:0]  cpl_status;
  logic [31:0] cpl_rdata;
  logic [2:0]  cpl_region;
  logic        gc_may_run;
  logic [31:0] gc_suspend_count;
  logic [31:0] nand_reads, nand_writes, nand_busy_cycles;
  logic        gc_resume, tg_enable;
  logic        use_default_wrr;
  logic [39:0] wrr_weights_flat;
  logic        wrr_grant_pulse;
  logic [2:0]  wrr_grant_tc;
  logic [31:0] wrr_g0, wrr_g1, wrr_g2, wrr_g3, wrr_g4;

  int unsigned errors;
  int unsigned step;

  axi_lite_mmio u_mmio (
    .clk(clk), .rst_n(rst_n),
    .s_axi_awaddr(awaddr), .s_axi_awvalid(awvalid), .s_axi_awready(awready),
    .s_axi_wdata(wdata), .s_axi_wstrb(wstrb), .s_axi_wvalid(wvalid),
    .s_axi_wready(wready), .s_axi_bresp(bresp), .s_axi_bvalid(bvalid),
    .s_axi_bready(bready),
    .s_axi_araddr(araddr), .s_axi_arvalid(arvalid), .s_axi_arready(arready),
    .s_axi_rdata(rdata), .s_axi_rresp(rresp), .s_axi_rvalid(rvalid),
    .s_axi_rready(rready),
    .cmd_valid(cmd_valid), .cmd_ready(cmd_ready),
    .cmd_op(cmd_op), .cmd_lba(cmd_lba), .cmd_nsid(cmd_nsid),
    .cmd_ruh(cmd_ruh), .cmd_tc(cmd_tc), .cmd_tag(cmd_tag), .cmd_wdata(cmd_wdata),
    .cpl_valid(cpl_valid), .cpl_ready(cpl_ready),
    .cpl_tag(cpl_tag), .cpl_status(cpl_status), .cpl_rdata(cpl_rdata),
    .cpl_region(cpl_region),
    .gc_may_run(gc_may_run), .gc_suspend_count(gc_suspend_count),
    .nand_reads(nand_reads), .nand_writes(nand_writes),
    .nand_busy_cycles(nand_busy_cycles),
    .gc_resume(gc_resume), .tg_enable(tg_enable),
    .tg_issued(32'd0), .tg_completed(32'd0),
    .use_default_wrr(use_default_wrr), .wrr_weights_flat(wrr_weights_flat),
    .wrr_last_grant_tc(wrr_grant_tc),
    .wrr_grant_count0(wrr_g0), .wrr_grant_count1(wrr_g1),
    .wrr_grant_count2(wrr_g2), .wrr_grant_count3(wrr_g3),
    .wrr_grant_count4(wrr_g4)
  );

  aissd_ctrl_top #(
    .READ_CYC(2), .PROG_CYC(3), .PAGES(64)
  ) u_ctrl (
    .clk(clk), .rst_n(rst_n),
    .cmd_valid(cmd_valid), .cmd_ready(cmd_ready),
    .cmd_op(cmd_op), .cmd_lba(cmd_lba), .cmd_nsid(cmd_nsid),
    .cmd_ruh(cmd_ruh), .cmd_tc(cmd_tc), .cmd_tag(cmd_tag),
    .cmd_wdata(cmd_wdata),
    .use_default_wrr(use_default_wrr), .wrr_weights_flat(wrr_weights_flat),
    .cpl_valid(cpl_valid), .cpl_ready(cpl_ready),
    .cpl_tag(cpl_tag), .cpl_status(cpl_status),
    .cpl_rdata(cpl_rdata), .cpl_region(cpl_region),
    .gc_may_run(gc_may_run), .gc_suspend_count(gc_suspend_count),
    .nand_reads(nand_reads), .nand_writes(nand_writes),
    .nand_busy_cycles(nand_busy_cycles),
    .wrr_grant_pulse(wrr_grant_pulse), .wrr_grant_tc(wrr_grant_tc),
    .wrr_grant_count0(wrr_g0), .wrr_grant_count1(wrr_g1),
    .wrr_grant_count2(wrr_g2), .wrr_grant_count3(wrr_g3),
    .wrr_grant_count4(wrr_g4),
    .gc_resume(gc_resume)
  );

  initial clk = 0;
  always #5 clk = ~clk;

  task automatic axi_write(input [7:0] addr, input [31:0] data);
    begin
      // Drive on negedge so DUT posedge samples stable valids (slave is ready-high).
      @(negedge clk);
      awaddr  = addr;
      awvalid = 1'b1;
      wdata   = data;
      wstrb   = 4'hF;
      wvalid  = 1'b1;
      bready  = 1'b1;
      @(posedge clk); // AW/W handshake
      @(negedge clk);
      awvalid = 1'b0;
      wvalid  = 1'b0;
      while (!bvalid) @(posedge clk);
      @(negedge clk);
      bready = 1'b0;
    end
  endtask

  task automatic axi_read(input [7:0] addr, output [31:0] data);
    begin
      @(negedge clk);
      araddr  = addr;
      arvalid = 1'b1;
      rready  = 1'b1;
      @(posedge clk); // AR handshake
      @(negedge clk);
      arvalid = 1'b0;
      while (!rvalid) @(posedge clk);
      data = rdata;
      @(negedge clk);
      rready = 1'b0;
    end
  endtask

  logic [31:0] got;
  integer i;

  initial begin
    errors = 0;
    step = 0;
    awaddr = 0; awvalid = 0; wdata = 0; wstrb = 0; wvalid = 0; bready = 0;
    araddr = 0; arvalid = 0; rready = 0;
    rst_n = 0;
    repeat (4) @(posedge clk);
    rst_n = 1;
    repeat (2) @(posedge clk);

    step = 1;
    axi_read(8'h3C, got);
    if (got[0] !== 1'b1) begin
      $display("ERROR: expected use_default_wrr=1 after reset got=%h", got);
      errors = errors + 1;
    end

    step = 2;
    axi_write(8'h40, {8'd0, 8'd1, 8'd0, 8'd3});
    step = 3;
    axi_read(8'h40, got);
    if (got[7:0] !== 8'd3 || got[23:16] !== 8'd1) begin
      $display("ERROR: WRR_W01 readback got=%h", got);
      errors = errors + 1;
    end
    axi_read(8'h3C, got);
    if (got[0] !== 1'b0) begin
      $display("ERROR: use_default should clear on weight write");
      errors = errors + 1;
    end
    if (wrr_weights_flat[7:0] !== 8'd3 || wrr_weights_flat[15:8] !== 8'd1) begin
      $display("ERROR: weights_flat mismatch %h", wrr_weights_flat);
      errors = errors + 1;
    end

    step = 4;
    axi_write(8'h04, 32'd5);
    axi_write(8'h08, {8'd0, 8'd9, 8'd0, 8'd1});
    axi_write(8'h0C, 32'h1111_2222);
    axi_write(8'h00, 32'h8000_0101);

    step = 5;
    got = 0;
    for (i = 0; i < 200; i = i + 1) begin
      axi_read(8'h10, got);
      if (got[1]) break;
      @(posedge clk);
    end
    if (!got[1]) begin
      $display("ERROR: cpl_valid never asserted status=%h", got);
      errors = errors + 1;
    end else begin
      axi_read(8'h14, got);
      if (got[7:0] !== 8'd9) begin
        $display("ERROR: cpl tag mismatch %h", got);
        errors = errors + 1;
      end
      axi_write(8'h38, 32'd1);
    end

    step = 6;
    axi_read(8'h7C, got);
    if (got !== 32'hDEAD_A15D) begin
      $display("ERROR: expected DEAD_A15D for hole, got %h", got);
      errors = errors + 1;
    end

    if (errors == 0) begin
      $display("axi_lite_regs: PASS");
      $finish;
    end else begin
      $display("axi_lite_regs: FAIL errors=%0d step=%0d", errors, step);
      $fatal(1);
    end
  end

  initial begin
    #200_000;
    $display("ERROR: axi tb timeout at step=%0d", step);
    $fatal(1);
  end
endmodule
