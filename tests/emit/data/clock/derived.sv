module top(input logic clk, input logic [79:0] data, output logic [7:0] q);
    logic divided;
    always_ff @(negedge clk) divided <= ~divided;
    always_ff @(posedge divided) q <= data[7:0];
endmodule
