module top (
    input wire [63:0] data,
    input wire [6:0] offset,
    input wire [23:0] index,
    output wire [95:0] static_slice,
    output wire [31:0] dynamic_slice
);
    localparam int Width = 79263;
    localparam logic [Width-65:0] High = 'h1005;
    wire [Width-1:0] source = {High, data};
    wire [Width-1:0] sum = source + source;
    wire [Width-1:0] shifted = sum << offset;
    assign static_slice = shifted[127:32];
    assign dynamic_slice = shifted[index +: 32];
endmodule
