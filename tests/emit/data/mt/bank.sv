module top(input logic clk, reset, clear, enable, show, input logic [63:0] step,
           output logic [31:0] hardware);
    logic [63:0] tally, ordered;
    always @(posedge clk) begin
        hardware <= hardware + 1;
        tally <= reset ? 64'b0 : (enable ? tally + step : tally);
        if (clear) ordered <= 64'b0;
        if (enable) ordered <= ordered + step;
        if (reset) ordered <= 64'b0;
        if (show) begin
            $display("count %0h %0h %0h", tally, tally + step, hardware);
            $display("ordered %0h", ordered);
            $display("table %h %h %h %h %h %h %h %h", tally, ordered, step, tally + step, ordered + step, tally, step, ordered);
        end
    end
    for (genvar n = 0; n < 256; n++) begin : lanes
        logic [63:0] total;
        always @(posedge clk) begin
            total <= clear ? 64'b0 : total + (step ^ n);
            if (show) $display("lane %0d %0h", n, total);
        end
    end
endmodule
