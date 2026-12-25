module top(input logic clk, input logic [79:0] data, output logic [7:0] q);
    logic [7:0] held;
    always_ff @(negedge clk) held <= data[7:0] ^ {8{data[79]}};
    always_ff @(posedge clk) q <= held;
endmodule
