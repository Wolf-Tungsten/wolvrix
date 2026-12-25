module top(input logic clk, input logic [31:0] data,
           output logic [31:0] slice_lo, slice_hi, limb_lo, limb_hi, bitmap, sum_lo, sum_hi,
           output logic [31:0] first, last, output logic [7:0] tag, upper, from_sum, from_sum_high, from_a, from_b, from_c, from_d);
    logic [63:0] fields;
    logic [31:0] tag_q;
    logic [127:0] upper_q;
    wire [31:0] word_sum = data + 32'h7fffffff;
    logic [127:0] packet;
    wire [127:0] total = packet + {96'd0, data};
    wire [31:0] flags = data + fields[31:0];
    logic [31:0] bank [0:15];
    always @(posedge clk) begin
        tag_q <= data;
        upper_q <= {data, 64'd0, data};
        tag <= tag_q[23:16];
        upper <= upper_q[103:96];
        from_sum <= word_sum[12:5];
        from_sum_high <= word_sum[28:21];
        from_a <= word_sum[9:2];
        from_b <= word_sum[13:6];
        from_c <= word_sum[19:12];
        from_d <= word_sum[26:19];
        fields <= {data & 32'hff000000, data};
        packet <= {data & 32'hf0000000, 32'd0, 32'd0, data};
        slice_lo <= fields[31:0];
        slice_hi <= fields[63:32];
        limb_lo <= packet[31:0];
        limb_hi <= packet[127:96];
        sum_lo <= total[31:0];
        sum_hi <= total[127:96];
        bitmap <= (flags & 32'h10002000) | {24'b0, flags[7:0]};
        if (data[0]) bank[0] <= data;
        if (data[1]) bank[1] <= ~data;
        first <= bank[0];
        last <= bank[1];
    end
    for (genvar n = 2; n < 16; n++) begin : updates
        always @(posedge clk) if (data[n]) bank[n] <= data + n;
    end
    for (genvar i = 0; i < 560; i++) begin : observers
        wire [31:0] index = data * (i*2 + 1);
        logic [31:0] value;
        always @(posedge clk) value <= bank[index[17:14]] + i;
    end
    for (genvar i = 0; i < 16; i++) begin : fixed
        logic [31:0] value;
        always @(posedge clk) value <= bank[i] + i;
    end
endmodule
