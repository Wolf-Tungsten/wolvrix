module top (
    input bit clk, enable,
    input bit [7:0] data,
    output bit [7:0] value
);
    initial value = 0;
    always @(posedge clk) if (enable) value <= data;
endmodule
