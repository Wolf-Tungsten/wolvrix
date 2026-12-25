module top(input logic clk, input logic [79:0] data, output logic [7:0] q);
    logic [7:0] held, sample;
    always_ff @(negedge clk) held <= data[7:0];
    always_ff @(posedge clk) sample <= data[15:8];
    assign q = held ^ sample;
endmodule
