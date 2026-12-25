module top(input logic clk, reset, input logic [1:0] enable,
           output logic [7:0] parent, child, edges, falling, held);
    logic [1:0] select;
    logic a, b;
    wire g1 = clk & a;
    wire g2 = g1 & b;

    always_ff @(posedge clk) select <= enable;
    always_latch if (!clk) a <= select[0];
    always_latch if (!g1) b <= select[1];
    always_ff @(posedge g1) parent <= parent + 1'b1;
    always_ff @(posedge g2) child <= child + 1'b1;
    always_ff @(posedge g2 or posedge reset)
        if (reset) held <= 8'h27;
        else if (enable[0]) held <= held + 1'b1;
    always_ff @(posedge reset) edges <= edges + 1'b1;
    always_ff @(negedge clk) falling <= falling + 1'b1;
endmodule
