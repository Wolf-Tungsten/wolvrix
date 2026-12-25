(* grhsim_stateless *) import "DPI-C" function void mix(input int unsigned x, output int unsigned y);
module top(input logic clk, gate, reset, done, input logic [31:0] data,
           output logic [31:0] sum, falling, divided, sampled, counter, left, right,
           output logic [255:0] taps, output logic [11:0] selected);
    logic hold;
    always_latch if (!clk) hold <= gate;
    always @(posedge clk) counter <= reset ? 0 : counter + 1;
    always @(posedge clk) if (done) $finish;
    wire [11:0] payload = data[23:12];
    wire [11:0] choice = (data[0] ? payload : 12'b0)
                       | (data[1] ? payload ^ 12'd1 : 12'b0)
                       | (data[2] ? payload ^ 12'd2 : 12'b0)
                       | (data[3] ? payload ^ 12'd3 : 12'b0)
                       | (data[4] ? payload ^ 12'd4 : 12'b0)
                       | (data[5] ? payload ^ 12'd5 : 12'b0)
                       | (data[6] ? payload ^ 12'd6 : 12'b0)
                       | (data[7] ? payload ^ 12'd7 : 12'b0);
    always @(posedge clk) selected <= choice;
    always @(negedge clk) begin
        left <= reset ? 17 : right;
        right <= reset ? 29 : left;
    end
    for (genvar j = 0; j < 256; ++j) begin : tap
        logic [31:0] q;
        always @(posedge clk)
            q <= data[j%32] ? (q + counter + j) ^ ((j % 2) != 0 ? left : right) : q + 1;
        assign taps[j] = ^q;
    end
    always @(posedge counter[1]) divided <= divided + counter;
    always @(posedge (clk & hold)) sampled <= counter;
    logic [31:0] bank [0:15];
    logic [31:0] pipe [0:63];
    wire [31:0] common = ((pipe[5] ^ counter) + data) ^ (pipe[13] * 3);
    always @(posedge clk) begin
        if (data[0]) bank[data[4:1]] <= common;
        if (data[1]) bank[2] <= pipe[17];
        if (data[2]) $write("first %h ", counter);
    end
    always @(negedge clk) falling <= pipe[31] + bank[2];
    for (genvar i = 0; i < 64; i++) begin : lanes
        logic [31:0] mixed;
        always_comb mix(pipe[(i+63)%64] + i, mixed);
        always @(posedge clk) begin
            if (data[i%32]) pipe[i] <= mixed ^ common ^ bank[(data[3:0]+i)%16] ^ bank[2];
            if (data[2] && i < 4) $display("lane %d %h", i, pipe[i]);
        end
    end
    assign sum = pipe[0] ^ pipe[1] ^ pipe[2] ^ pipe[3] ^ pipe[4] ^ pipe[5] ^ pipe[6] ^ pipe[7] ^ pipe[8] ^ pipe[9] ^ pipe[10] ^ pipe[11] ^ pipe[12] ^ pipe[13] ^ pipe[14] ^ pipe[15] ^ pipe[16] ^ pipe[17] ^ pipe[18] ^ pipe[19] ^ pipe[20] ^ pipe[21] ^ pipe[22] ^ pipe[23] ^ pipe[24] ^ pipe[25] ^ pipe[26] ^ pipe[27] ^ pipe[28] ^ pipe[29] ^ pipe[30] ^ pipe[31] ^ pipe[32] ^ pipe[33] ^ pipe[34] ^ pipe[35] ^ pipe[36] ^ pipe[37] ^ pipe[38] ^ pipe[39] ^ pipe[40] ^ pipe[41] ^ pipe[42] ^ pipe[43] ^ pipe[44] ^ pipe[45] ^ pipe[46] ^ pipe[47] ^ pipe[48] ^ pipe[49] ^ pipe[50] ^ pipe[51] ^ pipe[52] ^ pipe[53] ^ pipe[54] ^ pipe[55] ^ pipe[56] ^ pipe[57] ^ pipe[58] ^ pipe[59] ^ pipe[60] ^ pipe[61] ^ pipe[62] ^ pipe[63];
endmodule
