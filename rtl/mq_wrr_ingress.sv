// SPDX-License-Identifier: Apache-2.0
// Per-TC submission queues + credit-based WRR egress (mirrors C qos_fdp WRR).
`timescale 1ns/1ps

module mq_wrr_ingress #(
  parameter int NUM_TC = 5,
  parameter int DEPTH  = 8,
  parameter int DATA_W = 80,
  parameter int WGT_W  = 8
) (
  input  logic              clk,
  input  logic              rst_n,
  input  logic              in_valid,
  output logic              in_ready,
  input  logic [DATA_W-1:0] in_data,
  input  logic [2:0]        in_tc,
  input  logic [NUM_TC*WGT_W-1:0] weights_flat,
  output logic              out_valid,
  input  logic              out_ready,
  output logic [DATA_W-1:0] out_data,
  output logic [2:0]        out_tc,
  output logic              grant_pulse,
  output logic [2:0]        grant_tc,
  output logic [31:0]       grant_count0,
  output logic [31:0]       grant_count1,
  output logic [31:0]       grant_count2,
  output logic [31:0]       grant_count3,
  output logic [31:0]       grant_count4,
  output logic [15:0]       q_occ_pack
);
  logic [WGT_W-1:0] weight_i [0:NUM_TC-1];
  logic [WGT_W-1:0] remain   [0:NUM_TC-1];
  logic [2:0]       cursor;
  logic [2:0]       pick_tc;
  logic             pick_valid;
  logic             need_refill;
  logic             any_weight;
  logic             take;

  logic                  q_in_valid  [0:NUM_TC-1];
  logic                  q_in_ready  [0:NUM_TC-1];
  logic                  q_out_valid [0:NUM_TC-1];
  logic                  q_out_ready [0:NUM_TC-1];
  logic [DATA_W-1:0]     q_out_data  [0:NUM_TC-1];
  logic [$clog2(DEPTH):0] q_count_i  [0:NUM_TC-1];
  logic [31:0] grant_count [0:NUM_TC-1];

  always_comb begin
    for (int wi = 0; wi < NUM_TC; wi++) begin
      weight_i[wi] = weights_flat[wi*WGT_W +: WGT_W];
    end
  end

  always_comb begin
    in_ready = 1'b0;
    for (int qi = 0; qi < NUM_TC; qi++) begin
      q_in_valid[qi] = 1'b0;
    end
    if (in_tc < NUM_TC[2:0]) begin
      q_in_valid[in_tc] = in_valid;
      in_ready          = q_in_ready[in_tc];
    end
  end

  genvar gi;
  generate
    for (gi = 0; gi < NUM_TC; gi++) begin : g_q
      host_cmd_queue #(.DEPTH(DEPTH), .DATA_W(DATA_W)) u_q (
        .clk(clk), .rst_n(rst_n),
        .in_valid(q_in_valid[gi]), .in_ready(q_in_ready[gi]), .in_data(in_data),
        .out_valid(q_out_valid[gi]), .out_ready(q_out_ready[gi]),
        .out_data(q_out_data[gi]), .count_o(q_count_i[gi])
      );
    end
  endgenerate

  always_comb begin
    any_weight  = 1'b0;
    need_refill = 1'b1;
    for (int ri = 0; ri < NUM_TC; ri++) begin
      if (weight_i[ri] != {WGT_W{1'b0}} && q_out_valid[ri]) any_weight = 1'b1;
      if (remain[ri] != {WGT_W{1'b0}} && q_out_valid[ri]) need_refill = 1'b0;
    end
  end

  always_comb begin
    pick_valid = 1'b0;
    pick_tc    = 3'd0;
    for (int k = 0; k < NUM_TC; k++) begin
      if (!pick_valid &&
          remain[(cursor + k) % NUM_TC] != {WGT_W{1'b0}} &&
          q_out_valid[(cursor + k) % NUM_TC]) begin
        pick_valid = 1'b1;
        pick_tc    = 3'((cursor + k) % NUM_TC);
      end
    end
    if (!pick_valid) begin
      for (int k2 = 0; k2 < NUM_TC; k2++) begin
        if (!pick_valid &&
            weight_i[(cursor + k2) % NUM_TC] != {WGT_W{1'b0}} &&
            q_out_valid[(cursor + k2) % NUM_TC]) begin
          pick_valid = 1'b1;
          pick_tc    = 3'((cursor + k2) % NUM_TC);
        end
      end
    end
  end

  assign out_valid = pick_valid;
  assign out_data  = q_out_data[pick_tc];
  assign out_tc    = pick_tc;
  assign take      = pick_valid && out_ready;

  always_comb begin
    for (int oi = 0; oi < NUM_TC; oi++) begin
      q_out_ready[oi] = take && (pick_tc == oi[2:0]);
    end
  end

  assign grant_pulse  = take;
  assign grant_tc     = pick_tc;
  assign grant_count0 = grant_count[0];
  assign grant_count1 = grant_count[1];
  assign grant_count2 = grant_count[2];
  assign grant_count3 = grant_count[3];
  assign grant_count4 = grant_count[4];
  assign q_occ_pack = {1'b0, q_count_i[4][2:0], q_count_i[3][2:0],
                       q_count_i[2][2:0], q_count_i[1][2:0], q_count_i[0][2:0]};

  always_ff @(posedge clk or negedge rst_n) begin
    if (!rst_n) begin
      cursor <= 3'd0;
      for (int fi = 0; fi < NUM_TC; fi++) begin
        remain[fi]      <= {WGT_W{1'b0}};
        grant_count[fi] <= 32'd0;
      end
    end else if (take) begin
      grant_count[pick_tc] <= grant_count[pick_tc] + 32'd1;
      cursor <= pick_tc + 3'd1;
      if (need_refill) begin
        for (int fi = 0; fi < NUM_TC; fi++) begin
          if (fi[2:0] == pick_tc) begin
            remain[fi] <= (weight_i[fi] == {WGT_W{1'b0}}) ? {WGT_W{1'b0}}
                                                       : (weight_i[fi] - 1'b1);
          end else begin
            remain[fi] <= weight_i[fi];
          end
        end
      end else begin
        remain[pick_tc] <= remain[pick_tc] - 1'b1;
      end
    end
  end
endmodule
