import "DPI-C" function void dpi_capture(input logic [7:0] in_val, output logic [7:0] out_val);
import "DPI-C" function int dpi_add(input int lhs, input int rhs);
import "DPI-C" function byte dpi_exchange(output byte next_val, input byte prior);
import "DPI-C" function void dpi_wide(output bit [15:0] value);
import "DPI-C" function byte unsigned dpi_update(input byte unsigned prior,
                                                 output bit [63:0] enables, output bit [1:0] addr);

module graph_assembly_dpi_display(
    input logic clk,
    input logic [7:0] a,
    input logic [7:0] b,
    output logic [7:0] y,
    output logic [7:0] sampled_y,
    output byte exchange_result,
    output byte sampled_temp,
    output bit [15:0] zero_extended
);
    byte temp;
    bit [7:0] narrow;
    byte unsigned cells [0:3];
    bit [63:0] enables;
    bit [1:0] addr;
    byte unsigned next_data;
    always @(posedge clk) begin
        $display("a=%0d", a);
        $error("oops");
        dpi_capture(a, y);
        sampled_y <= y;
        exchange_result <= dpi_exchange(temp, temp);
        sampled_temp <= temp;
        dpi_wide(narrow);
        zero_extended <= {8'h0, narrow};
        dpi_add(a, b);
        next_data = dpi_update(cells[b[1:0]], enables, addr);
        if (enables[0]) cells[addr] <= next_data;
    end
endmodule

import "DPI-C" function void dpi_signed_wide(output shortint value);
import "DPI-C" function void dpi_observe(input logic value);

module graph_assembly_dpi_sample_context(
    input logic clk, addr, event_value, guard_value, input_value,
    output logic negative
);
    logic events [0:1];
    logic guards [0:1];
    logic inputs [0:1];
    always @(posedge clk) begin
        events[addr] <= event_value;
        guards[addr] <= guard_value;
        inputs[addr] <= input_value;
        begin
            automatic byte narrow_signed;
            dpi_signed_wide(narrow_signed);
            negative <= narrow_signed < 8'sd0;
        end
    end

    always @(posedge events[addr]) begin
        if (guards[addr]) dpi_observe(inputs[addr]);
    end
endmodule
