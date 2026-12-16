module top_module(
    input wire enable,
    output wire result
);
    wire feedback;
    assign feedback = enable & result;
    assign result = enable | feedback;
endmodule
