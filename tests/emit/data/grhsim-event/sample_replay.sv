module top (
    input bit clk,
    input bit enable,
    input bit [1:0] addr,
    input bit [7:0] data,
    output bit [7:0] first,
    output bit [7:0] second,
    output bit [7:0] stored
);
    bit [7:0] memory [0:3];

    always @(posedge clk) begin
        if (enable) begin
            first <= data + 8'd1;
            second <= first;
            memory[addr] <= second ^ data;
        end
    end

    assign stored = memory[addr];
endmodule
