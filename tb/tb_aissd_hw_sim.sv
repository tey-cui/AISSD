// SPDX-License-Identifier: Apache-2.0
// Self-checking HW-sim TB: KV/checkpoint mix + multi-queue WRR + VCD dump.
`timescale 1ns/1ps

module tb_aissd_hw_sim;
  logic clk;
  logic rst_n;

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
  logic        gc_resume;
  logic        wrr_grant_pulse;
  logic [2:0]  wrr_grant_tc;
  logic [31:0] wrr_g0, wrr_g1, wrr_g2, wrr_g3, wrr_g4;

  int unsigned issued;
  int unsigned completed;
  int unsigned errors;
  int unsigned ckpt_region2;
  int unsigned hot_region1;
  int unsigned ns_home_region1;
  int unsigned ns_home_region2;
  int unsigned kv_reads;
  int unsigned wrr_phase_grants;
  bit [31:0]   exp_data [0:255];
  bit          exp_valid [0:255];
  bit [1:0]    pending_tag_op [0:255];
  bit [15:0]   pending_tag_lba [0:255];
  bit [7:0]    pending_tag_nsid [0:255];
  bit [7:0]    pending_tag_ruh [0:255];
  bit          pending_tag_is_wr [0:255];
  bit          tag_inflight [0:255];

  aissd_ctrl_top #(
    .READ_CYC(3),
    .PROG_CYC(5),
    .PAGES(256)
  ) dut (
    .clk(clk), .rst_n(rst_n),
    .cmd_valid(cmd_valid), .cmd_ready(cmd_ready),
    .cmd_op(cmd_op), .cmd_lba(cmd_lba), .cmd_nsid(cmd_nsid),
    .cmd_ruh(cmd_ruh), .cmd_tc(cmd_tc), .cmd_tag(cmd_tag),
    .cmd_wdata(cmd_wdata),
    .use_default_wrr(1'b0),
    // Custom weights: TC0=2, TC2=1, others 0 — expect ~2:1 grant ratio
    .wrr_weights_flat({8'd0, 8'd0, 8'd1, 8'd0, 8'd2}),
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

  initial clk = 1'b0;
  always #5 clk = ~clk;

  initial begin
    $dumpfile("aissd_hw_sim.vcd");
    $dumpvars(0, tb_aissd_hw_sim);
  end

  task automatic issue_cmd(
    input [1:0]  op,
    input [15:0] lba,
    input [7:0]  nsid,
    input [7:0]  ruh,
    input [2:0]  tc,
    input [7:0]  tag,
    input [31:0] wdata
  );
    begin
      @(posedge clk);
      while (!cmd_ready) @(posedge clk);
      cmd_op    = op;
      cmd_lba   = lba;
      cmd_nsid  = nsid;
      cmd_ruh   = ruh;
      cmd_tc    = tc;
      cmd_tag   = tag;
      cmd_wdata = wdata;
      cmd_valid = 1'b1;
      @(posedge clk);
      cmd_valid = 1'b0;
      tag_inflight[tag]      = 1'b1;
      pending_tag_op[tag]    = op;
      pending_tag_lba[tag]   = lba;
      pending_tag_nsid[tag]  = nsid;
      pending_tag_ruh[tag]   = ruh;
      pending_tag_is_wr[tag] = (op == 2'd1);
      if (op == 2'd1) begin
        exp_data[lba[7:0]]  = wdata;
        exp_valid[lba[7:0]] = 1'b1;
      end
      issued = issued + 1;
      if (op == 2'd0 && tc == 3'd0) kv_reads = kv_reads + 1;
    end
  endtask

  always @(posedge clk) begin
    if (rst_n && cpl_valid && cpl_ready) begin
      completed = completed + 1;
      if (cpl_status != 2'd0) begin
        $display("ERROR: cpl status=%0d tag=%0d", cpl_status, cpl_tag);
        errors = errors + 1;
      end else if (!tag_inflight[cpl_tag]) begin
        $display("ERROR: unexpected tag %0d", cpl_tag);
        errors = errors + 1;
      end else begin
        if (pending_tag_is_wr[cpl_tag]) begin
          if (pending_tag_ruh[cpl_tag] == 8'd1 && cpl_region == 3'd1) begin
            hot_region1 = hot_region1 + 1;
          end
          if (pending_tag_ruh[cpl_tag] == 8'd2 && cpl_region == 3'd2) begin
            ckpt_region2 = ckpt_region2 + 1;
          end
          if (pending_tag_ruh[cpl_tag] == 8'd0 &&
              pending_tag_nsid[cpl_tag] == 8'd1 && cpl_region == 3'd1) begin
            ns_home_region1 = ns_home_region1 + 1;
          end
          if (pending_tag_ruh[cpl_tag] == 8'd0 &&
              pending_tag_nsid[cpl_tag] == 8'd2 && cpl_region == 3'd2) begin
            ns_home_region2 = ns_home_region2 + 1;
          end
          // Placement self-check: RUH/NS must not cross into the other region.
          if (pending_tag_ruh[cpl_tag] == 8'd1 && cpl_region != 3'd1) begin
            $display("ERROR: RUH1 write not in region1 (got %0d)", cpl_region);
            errors = errors + 1;
          end
          if (pending_tag_ruh[cpl_tag] == 8'd2 && cpl_region != 3'd2) begin
            $display("ERROR: RUH2 write not in region2 (got %0d)", cpl_region);
            errors = errors + 1;
          end
          if (pending_tag_nsid[cpl_tag] == 8'd1 &&
              pending_tag_ruh[cpl_tag] == 8'd2) begin
            $display("ERROR: NS1 must not issue RUH2 in this TB stimulus");
            errors = errors + 1;
          end
          if (pending_tag_nsid[cpl_tag] == 8'd2 &&
              pending_tag_ruh[cpl_tag] == 8'd1) begin
            $display("ERROR: NS2 must not issue RUH1 in this TB stimulus");
            errors = errors + 1;
          end
        end else if (exp_valid[pending_tag_lba[cpl_tag][7:0]] &&
                     cpl_rdata !== exp_data[pending_tag_lba[cpl_tag][7:0]]) begin
          $display("ERROR: data mismatch tag=%0d lba=%0d got=%h exp=%h",
                   cpl_tag, pending_tag_lba[cpl_tag], cpl_rdata,
                   exp_data[pending_tag_lba[cpl_tag][7:0]]);
          errors = errors + 1;
        end
        tag_inflight[cpl_tag] = 1'b0;
      end
    end
  end

  integer t;
  integer seed_i;
  integer g0_before, g2_before;
  initial begin
    cmd_valid = 0;
    cmd_op = 0; cmd_lba = 0; cmd_nsid = 0; cmd_ruh = 0;
    cmd_tc = 0; cmd_tag = 0; cmd_wdata = 0;
    cpl_ready = 1;
    gc_resume = 0;
    issued = 0; completed = 0; errors = 0;
    ckpt_region2 = 0; hot_region1 = 0;
    ns_home_region1 = 0; ns_home_region2 = 0;
    kv_reads = 0; wrr_phase_grants = 0;
    for (t = 0; t < 256; t = t + 1) begin
      exp_valid[t] = 0;
      tag_inflight[t] = 0;
    end

    rst_n = 0;
    repeat (5) @(posedge clk);
    rst_n = 1;
    repeat (2) @(posedge clk);

    // ---- Phase A: seed writes via NS home (ruh=0, nsid=1 → region1) ----
    for (seed_i = 0; seed_i < 8; seed_i = seed_i + 1) begin
      issue_cmd(2'd1, seed_i[15:0], 8'd1, 8'd0, 3'd2, seed_i[7:0],
                32'hA000_0000 + seed_i[31:0]);
    end

    while (completed < issued) @(posedge clk);

    if (!gc_may_run) begin
      $display("ERROR: GC should be runnable before LAT_READ");
      errors = errors + 1;
    end
    if (ns_home_region1 < 4) begin
      $display("ERROR: NS1 home placement expected region1, got %0d",
               ns_home_region1);
      errors = errors + 1;
    end

    // ---- Phase A2: NS2 home writes (ruh=0) must land in region2 ----
    for (t = 0; t < 4; t = t + 1) begin
      issue_cmd(2'd1, 16'(120 + t), 8'd2, 8'd0, 3'd2, 8'(200 + t),
                32'hD000_0000 + t[31:0]);
    end
    while (completed < issued) @(posedge clk);
    if (ns_home_region2 < 2) begin
      $display("ERROR: NS2 home placement expected region2, got %0d",
               ns_home_region2);
      errors = errors + 1;
    end

    // ---- Phase B: WRR stress — fill TC0 and TC2 queues while pipeline busy ----
    cpl_ready = 0; // backpressure completions so SQs stay occupied
    g0_before = wrr_g0;
    g2_before = wrr_g2;

    for (t = 0; t < 6; t = t + 1) begin
      issue_cmd(2'd0, t[15:0], 8'd1, 8'd1, 3'd0, 8'(64 + t), 32'h0);
    end
    for (t = 0; t < 6; t = t + 1) begin
      issue_cmd(2'd1, 16'(80 + t), 8'd2, 8'd2, 3'd2, 8'(80 + t),
                32'hB000_0000 + t[31:0]);
    end

    // Drain a bounded number of grants under backpressure
    cpl_ready = 1;
    while ((wrr_g0 + wrr_g2) < (g0_before + g2_before + 9)) begin
      @(posedge clk);
      wrr_phase_grants = wrr_phase_grants + 1;
      if (wrr_phase_grants > 5000) begin
        $display("ERROR: WRR drain timeout");
        errors = errors + 1;
        break;
      end
    end

    // Expect TC0 grants >= TC2 over the window (weights 2:1)
    begin : wrr_check
      automatic int unsigned d0 = wrr_g0 - g0_before;
      automatic int unsigned d2 = wrr_g2 - g2_before;
      $display("WRR window grants TC0=%0d TC2=%0d", d0, d2);
      if (d0 < d2) begin
        $display("ERROR: expected TC0 grants >= TC2 under weights 2:1");
        errors = errors + 1;
      end
      if (d0 + d2 < 6) begin
        $display("ERROR: too few WRR grants in window");
        errors = errors + 1;
      end
      if (d2 == 0 && d0 > 4) begin
        $display("ERROR: TC2 starved despite weight>0");
        errors = errors + 1;
      end
    end

    // Under mixed LAT_READ + BW_WRITE, GC must already be suspended.
    if (gc_may_run) begin
      $display("ERROR: expected GC suspended during mixed WRR phase");
      errors = errors + 1;
    end

    // ---- Phase C: LAT_READ + RUH-mapped hot/checkpoint mix ----
    for (t = 0; t < 8; t = t + 1) begin
      issue_cmd(2'd0, t[15:0], 8'd1, 8'd1, 3'd0, 8'(16 + t), 32'h0);
    end

    for (t = 0; t < 4; t = t + 1) begin
      issue_cmd(2'd1, 16'(96 + t), 8'd1, 8'd1, 3'd2, 8'(96 + t),
                32'hE000_0000 + t[31:0]);
    end

    for (t = 0; t < 8; t = t + 1) begin
      issue_cmd(2'd1, 16'(40 + t), 8'd2, 8'd2, 3'd2, 8'(32 + t),
                32'hC000_0000 + t[31:0]);
    end

    for (t = 0; t < 4; t = t + 1) begin
      issue_cmd(2'd0, 16'(t & 7), 8'd1, 8'd1, 3'd0, 8'(48 + t), 32'h0);
    end

    while (completed < issued) @(posedge clk);
    repeat (10) @(posedge clk);

    if (gc_may_run) begin
      $display("ERROR: expected GC suspended after LAT_READ");
      errors = errors + 1;
    end
    if (gc_suspend_count == 0) begin
      $display("ERROR: gc_suspend_count == 0");
      errors = errors + 1;
    end
    if (ckpt_region2 < 4) begin
      $display("ERROR: expected checkpoint writes in region 2, got %0d",
               ckpt_region2);
      errors = errors + 1;
    end
    if (hot_region1 < 2) begin
      $display("ERROR: expected NS1/RUH1 writes in region 1, got %0d",
               hot_region1);
      errors = errors + 1;
    end
    if (nand_reads == 0 || nand_writes == 0) begin
      $display("ERROR: NAND stats missing R=%0d W=%0d", nand_reads, nand_writes);
      errors = errors + 1;
    end
    if (wrr_g0 == 0) begin
      $display("ERROR: WRR never granted TC0");
      errors = errors + 1;
    end

    @(posedge clk);
    gc_resume = 1'b1;
    @(posedge clk);
    gc_resume = 1'b0;
    @(posedge clk);
    if (!gc_may_run) begin
      $display("ERROR: GC did not resume");
      errors = errors + 1;
    end

    $display("========== AISSD hw-sim report ==========");
    $display("issued/completed : %0d / %0d", issued, completed);
    $display("errors           : %0d", errors);
    $display("kv_reads         : %0d", kv_reads);
    $display("hot_region1      : %0d", hot_region1);
    $display("ckpt_region2     : %0d", ckpt_region2);
    $display("ns_home r1/r2    : %0d / %0d", ns_home_region1, ns_home_region2);
    $display("gc_suspend_count : %0d", gc_suspend_count);
    $display("nand reads/writes: %0d / %0d", nand_reads, nand_writes);
    $display("nand busy_cycles : %0d", nand_busy_cycles);
    $display("wrr grants 0..4  : %0d %0d %0d %0d %0d",
             wrr_g0, wrr_g1, wrr_g2, wrr_g3, wrr_g4);
    $display("VCD              : aissd_hw_sim.vcd (under build/hw_sim/)");
    $display("=========================================");

    if (errors == 0 && completed == issued && issued > 0) begin
      $display("hw_sim: PASS");
      $finish;
    end else begin
      $display("hw_sim: FAIL");
      $fatal(1);
    end
  end

  initial begin
    #500_000;
    $display("ERROR: timeout");
    $display("hw_sim: FAIL");
    $fatal(1);
  end
endmodule
