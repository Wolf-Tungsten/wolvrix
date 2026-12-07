import "DPI-C" function void r05_packed_bit(input bit [96:0] data, output bit [96:0] result);
import "DPI-C" function void r05_packed_logic(input logic [95:0] data, output logic [95:0] result);

module SimTop (
    input logic clock,
    input logic reset,
    input logic difftest__DOT__perfCtrl__DOT__clean,
    input logic difftest__DOT__perfCtrl__DOT__dump,
    input logic [63:0] difftest__DOT__logCtrl__DOT__begin,
    input logic [63:0] difftest__DOT__logCtrl__DOT__end,
    input logic [63:0] difftest__DOT__logCtrl__DOT__level,
    input logic [7:0] difftest__DOT__uart__DOT__in__DOT__ch,
    output logic [63:0] difftest__DOT__exit,
    output logic [63:0] difftest__DOT__step,
    output logic difftest__DOT__uart__DOT__out__DOT__valid,
    output logic [7:0] difftest__DOT__uart__DOT__out__DOT__ch,
    output logic difftest__DOT__uart__DOT__in__DOT__valid,
    output logic [31:0] sd_data,
    output logic [63:0] flash_data,
    output logic [63:0] ram_data,
    output logic [96:0] packed_bit,
    output logic [95:0] packed_logic,
    output logic [3:0] jtag_pins
);
    bit jtag_clock, jtag_mode, jtag_input, jtag_reset;
    int jtag_status;

    SDCardHelper sd (
        .clock(clock), .io_setAddr(difftest__DOT__perfCtrl__DOT__clean),
        .io_addr(difftest__DOT__logCtrl__DOT__begin[31:0]),
        .io_ren(difftest__DOT__perfCtrl__DOT__dump), .io_data(sd_data)
    );

    assign difftest__DOT__exit = {32'b0, jtag_status};
    assign difftest__DOT__step = reset ? 64'd0 : difftest__DOT__logCtrl__DOT__end;
    assign difftest__DOT__uart__DOT__out__DOT__valid = difftest__DOT__perfCtrl__DOT__dump;
    assign difftest__DOT__uart__DOT__out__DOT__ch = difftest__DOT__uart__DOT__in__DOT__ch;
    assign difftest__DOT__uart__DOT__in__DOT__valid = difftest__DOT__perfCtrl__DOT__clean;
    assign jtag_pins = {jtag_clock, jtag_mode, jtag_input, jtag_reset};

    always @(posedge clock) begin
        if (!reset && difftest__DOT__perfCtrl__DOT__dump) begin
    /* DIFFTEST_CALLS */
        end
    end

    always @(posedge clock) begin
        if (!reset) begin
            if (difftest__DOT__perfCtrl__DOT__clean)
                difftest_ram_write(64'd0, 64'hfeed_beef_0123_4567, 64'hff00_ffff_00ff_00ff);
            if (difftest__DOT__perfCtrl__DOT__dump) begin
                ram_data <= difftest_ram_read(64'd0);
                flash_read(32'd8, flash_data);
                jtag_status = jtag_tick(jtag_clock, jtag_mode, jtag_input, jtag_reset, 1'b1);
                r05_packed_bit(97'h1_FEDCBA98_76543210_F0E1D2C3, packed_bit);
                r05_packed_logic(96'h98ABCDEF_24681357_8F7E6D5C, packed_logic);
            end
        end
    end
endmodule
