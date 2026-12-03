module top (
    input bit clk, rst, gate_enable, call_enable, write_enable,
    input bit [1:0] addr, array_mode,
    input bit [7:0] data,
    output bit [7:0] pending, pipe_mid, pipe_tail, counter, gated_count,
    output bit [7:0] derived, falling, async_value, swap_a, swap_b, shared,
    output bit [7:0] segmented, interleaved,
    output bit gate_latch, interleaved_seen,
    output bit [7:0] mem [0:3],
    output int unsigned held
);
    import "DPI-C" function int unsigned f50_value(input int unsigned arg);
    import "DPI-C" function void f50_effect(input int unsigned arg);

    bit [7:0] storage [0:3];
    for (genvar i = 0; i < 4; i++) begin : observe_memory
        assign mem[i] = storage[i];
    end

    assign shared = data ^ counter;
    wire gated_clock = clk & gate_latch;

    initial begin
        pending = 0;
        pipe_mid = 0;
        pipe_tail = 0;
        counter = 0;
        gated_count = 0;
        derived = 0;
        falling = 0;
        async_value = 0;
        segmented = 0;
        interleaved = 5;
        interleaved_seen = 0;
        swap_a = 8'd5;
        swap_b = 8'd9;
        held = 0;
        for (int i = 0; i < 4; i++) storage[i] = 0;
        $monitor("monitor=%0d", async_value);
    end

    always_latch if (!clk) gate_latch <= gate_enable;

    always @(posedge clk) begin
        if (write_enable) pending <= data;
        pipe_mid <= pending;
        pipe_tail <= pipe_mid;
        counter <= counter + 1'b1;
        swap_a <= swap_b;
        swap_b <= swap_a;
        if (array_mode[0]) storage <= '{data, data, data, data};
        if (array_mode[1]) storage[addr][3:0] <= shared[3:0];
        if (call_enable) begin
            held <= f50_value({24'b0, data});
            f50_effect({24'b0, data});
            $display("display=%0d", data);
            $strobe("strobe=%0d", async_value);
            $monitor("monitor=%0d", async_value);
        end
    end

    always @(posedge clk or posedge rst) begin
        if (rst) async_value <= 0;
        else if (write_enable) async_value <= shared;
    end

    always @(posedge gated_clock) gated_count <= gated_count + 1'b1;
    always @(posedge counter[0]) derived <= counter;
    always @(negedge clk) falling <= data;

    always @(posedge clk) segmented <= data;
    always @(posedge rst) segmented <= 0;

    // The lowering preserves writerOrder across these three write ports.
    always @(posedge clk) if (write_enable) interleaved <= 9;
    always @(posedge rst) interleaved <= 31;
    always @(posedge clk) if (write_enable) interleaved <= 5;
    always @(posedge interleaved[3]) interleaved_seen <= 1;
endmodule
