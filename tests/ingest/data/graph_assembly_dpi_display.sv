import "DPI-C" function void dpi_capture(input logic [7:0] in_val, output logic [7:0] out_val);
import "DPI-C" function int dpi_add(input int lhs, input int rhs);
import "DPI-C" function byte unsigned dpi_update(input byte unsigned prior,
                                                 output bit [63:0] enables, output bit [1:0] addr);

module graph_assembly_dpi_display(
    input logic clk,
    input logic [7:0] a,
    input logic [7:0] b,
    output logic [7:0] y
);
    byte unsigned cells [0:3];
    bit [63:0] enables;
    bit [1:0] addr;
    byte unsigned next_data;
    always @(posedge clk) begin
        $display("a=%0d", a);
        $error("oops");
        dpi_capture(a, y);
        dpi_add(a, b);
        next_data = dpi_update(cells[b[1:0]], enables, addr);
        if (enables[0]) cells[addr] <= next_data;
    end
endmodule
