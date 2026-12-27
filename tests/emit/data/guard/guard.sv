module top(input logic clk, arm, suppress, stall, input logic [7:0] delta,
           input logic [7:0] arg0, arg1, arg2, arg3, arg4, arg5, arg6, arg7,
           arg8, arg9, arg10, arg11, arg12, arg13, arg14, arg15,
           arg16, arg17, arg18, arg19, arg20, arg21, arg22, arg23,
           arg24, arg25, arg26, arg27, arg28, arg29, arg30, arg31,
           arg32, arg33, arg34, arg35, arg36, arg37, arg38, arg39,
           arg40, arg41, arg42, arg43, arg44, arg45, arg46, arg47,
           arg48, arg49, arg50, arg51, arg52, arg53, arg54, arg55,
           arg56, arg57, arg58, arg59, arg60, arg61, arg62, arg63,
           output logic [7:0] value);
    logic [7:0] previous;
    always @(posedge clk) begin
        previous <= delta;
        value <= stall ? value : value + delta;
        if (arm && !suppress)
            $display("sample %0d %0d %0d %0d %0d %0d %0d %0d %0d %0d %0d %0d %0d %0d %0d %0d %0d %0d %0d %0d %0d %0d %0d %0d %0d %0d %0d %0d %0d %0d %0d %0d %0d %0d %0d %0d %0d %0d %0d %0d %0d %0d %0d %0d %0d %0d %0d %0d %0d %0d %0d %0d %0d %0d %0d %0d %0d %0d %0d %0d %0d %0d %0d %0d %0d %0d",
                value, previous,
                arg0 ^ delta, arg1 ^ delta, arg2 ^ delta, arg3 ^ delta, arg4 ^ delta, arg5 ^ delta, arg6 ^ delta, arg7 ^ delta,
                arg8 ^ delta, arg9 ^ delta, arg10 ^ delta, arg11 ^ delta, arg12 ^ delta, arg13 ^ delta, arg14 ^ delta, arg15 ^ delta,
                arg16 ^ delta, arg17 ^ delta, arg18 ^ delta, arg19 ^ delta, arg20 ^ delta, arg21 ^ delta, arg22 ^ delta, arg23 ^ delta,
                arg24 ^ delta, arg25 ^ delta, arg26 ^ delta, arg27 ^ delta, arg28 ^ delta, arg29 ^ delta, arg30 ^ delta, arg31 ^ delta,
                arg32 ^ delta, arg33 ^ delta, arg34 ^ delta, arg35 ^ delta, arg36 ^ delta, arg37 ^ delta, arg38 ^ delta, arg39 ^ delta,
                arg40 ^ delta, arg41 ^ delta, arg42 ^ delta, arg43 ^ delta, arg44 ^ delta, arg45 ^ delta, arg46 ^ delta, arg47 ^ delta,
                arg48 ^ delta, arg49 ^ delta, arg50 ^ delta, arg51 ^ delta, arg52 ^ delta, arg53 ^ delta, arg54 ^ delta, arg55 ^ delta,
                arg56 ^ delta, arg57 ^ delta, arg58 ^ delta, arg59 ^ delta, arg60 ^ delta, arg61 ^ delta, arg62 ^ delta, arg63 ^ delta);
    end
endmodule
