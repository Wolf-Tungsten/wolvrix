module BackdoorBank (
    input bit clk, wr, row,
    input bit [1:0] col,
    input bit [129:0] data,
    output bit [129:0] selected,
    output bit [7:0] narrow
);
    bit [129:0] mem [0:1][0:2];
    bit [7:0] bytes [0:1][0:2];
    always @(posedge clk) begin
        if (wr) begin
            mem[row][col] <= data;
            bytes[row][col] <= data[7:0];
        end
    end
    assign selected = mem[row][col];
    assign narrow = bytes[row][col];
endmodule

module BackdoorTop (
    input bit clk, wr, row,
    input bit [1:0] col,
    input bit [129:0] data,
    input real gain,
    input string label_in,
    output bit [129:0] selected,
    output bit [7:0] narrow,
    output bit [4:0] plus_one,
    output bit [7:0] edges,
    output bit [7:0] held, first, second,
    output bit flag,
    output bit [8:0] bits9,
    output bit [15:0] bits16,
    output bit [16:0] bits17,
    output bit [31:0] bits32,
    output bit [32:0] bits33,
    output bit [62:0] bits63,
    output bit [63:0] word_out,
    output bit signed [64:0] signed_out,
    output bit [127:0] pair_out,
    output real stored_gain,
    output string label_out
);
    BackdoorBank bank (.*);
    bit [4:0] counter;
    bit [7:0] lanes [0:1];
    always_latch if (clk) held <= data[7:0];
    assign first = lanes[0];
    assign second = lanes[1];
    always @(posedge clk) begin
        counter <= counter + 1'b1;
        lanes[0] <= data[7:0];
        lanes[1] <= data[15:8];
        flag <= data[0];
        bits9 <= data[8:0];
        bits16 <= data[15:0];
        bits17 <= data[16:0];
        bits32 <= data[31:0];
        bits33 <= data[32:0];
        bits63 <= data[62:0];
        word_out <= data[63:0];
        signed_out <= $signed(data[64:0]);
        pair_out <= data[127:0];
        stored_gain <= gain;
        label_out <= label_in;
    end
    always @(posedge counter[0]) edges <= edges + 1'b1;
    assign plus_one = counter + 1'b1;
endmodule
