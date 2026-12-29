module top (
    input bit clk,
    input bit write_file,
    input bit stop_ok,
    input bit stop_error,
    input bit check_assert,
    input bit [1:0] addr,
    output bit [79:0] hex_value,
    output bit [7:0] binary_value
);
    bit [79:0] hex_memory [0:3];
    bit [7:0] binary_memory [0:3];
    initial begin
        $readmemh("runtime.hex", hex_memory);
        $readmemb("runtime.bin", binary_memory, 1, 2);
    end

    assign hex_value = hex_memory[addr];
    assign binary_value = binary_memory[addr];
    wire [31:0] fd = $fopen("written.log", "a");

    always @(posedge clk) begin
        if (check_assert) begin
            address_ok: assert (addr);
            assert (addr) $display("address passed"); else $warning("zero address");
            assert (1'b0) else ;
        end
        if (write_file) begin
            $fdisplay(fd, "%s", $sformatf("stored=%0h", hex_value));
            $fwrite(fd, "end");
            $fclose(fd);
            $fdisplay(32'h8000_0001, "wide=%0h", hex_value);
            $fwrite(32'h8000_0001, "byte=%0h\n", binary_value);
            $display("format=%m:%4h:%04h:%-4h:%b:%X", binary_value, binary_value,
                     binary_value, binary_value, binary_value);
        end
        if (stop_ok) $finish(0);
        if (stop_error) $fatal(1, $sformatf("requested failure at %0d", addr));
    end
endmodule
