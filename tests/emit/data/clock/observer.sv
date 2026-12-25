module top(input logic clk, input logic [79:0] data, output logic [7:0] q);
    always_ff @(posedge clk) q <= data[7:0];
    always @(negedge clk) $display("sample %h", data);
endmodule
