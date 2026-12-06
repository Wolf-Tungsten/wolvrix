module top (
    input logic clk,
    input logic enable,
    input logic enable_next,
    input logic test_enable,
    input logic reset,
    input logic sd_set,
    input logic sd_read_enable,
    input logic [31:0] sd_addr,
    output wire gated,
    output wire gated_next,
    output wire synchronized,
    output logic [7:0] root_count = '0,
    output logic [7:0] gated_count = '0,
    output logic [7:0] nested_count = '0,
    output wire [31:0] sd_data
);
    ClockGate first (.TE(test_enable), .E(enable), .CK(clk), .Q(gated));
    ClockGate second (.TE(test_enable), .E(enable_next), .CK(gated), .Q(gated_next));
    AsyncResetSynchronizerShiftReg_w1_d3_i0 reset_pipeline (
        .clock(gated_next), .reset(reset), .io_d(1'b1), .io_q(synchronized)
    );
    SDCardHelper sd (
        .clock(clk), .io_setAddr(sd_set), .io_addr(sd_addr),
        .io_ren(sd_read_enable), .io_data(sd_data)
    );
    always @(posedge clk) root_count <= root_count + 1'b1;
    always @(posedge gated) gated_count <= gated_count + 1'b1;
    always @(posedge gated_next) nested_count <= nested_count + 1'b1;
endmodule
