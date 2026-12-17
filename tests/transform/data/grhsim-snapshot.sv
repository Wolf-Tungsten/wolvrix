module SnapshotTop (
    input logic clock,
    input logic reset,
    input logic [7:0] din,
    output logic [7:0] count,
    output logic [95:0] wide,
    output logic [7:0] last
);
    logic [7:0] accumulator;
    logic [95:0] total;
    logic [7:0] bank [0:3];
    always_ff @(posedge clock) begin
        accumulator <= reset ? 8'd0 : accumulator + din;
        total <= reset ? 96'h0123456789abcdef01234567 : total + {88'd0, din};
        bank[din[1:0]] <= din;
    end
    assign count = accumulator;
    assign wide = total;
    assign last = bank[din[1:0]];
endmodule
