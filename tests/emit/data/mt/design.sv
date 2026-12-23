(* grhsim_stateless *) import "DPI-C" function void mix(input int unsigned x, output int unsigned y);
import "DPI-C" function void observe_a(input int unsigned x);
import "DPI-C" function void observe_b(input int unsigned x);

module top(input logic clk, aux, reset, input logic [31:0] data,
           output logic [95:0] wide, output logic [31:0] hash, readback, priority_q, feedback, peeled, derived, swap_a, swap_b, masked, step_q, top_check);
    always_comb mix(step_q ^ masked, top_check);
    always @(posedge clk) begin
        swap_a <= reset ? 32'hfeed : swap_b;
        swap_b <= reset ? 32'h1234 : swap_a;
        step_q <= reset ? 0 : step_q + 1;
        if (data[2]) masked[15:0] <= swap_a[15:0];
        if (data[3]) masked[23:8] <= data[31:16];
    end
    always @(posedge aux) if (data[4]) masked[15:8] <= step_q[7:0];
    logic [31:0] mem [0:7];
    logic [31:0] a, b;
    always @(posedge clk) begin
        a <= reset ? 0 : b + data;
        b <= reset ? 1 : a ^ data;
        wide <= reset ? 0 : {wide[62:0],wide[95:63]} + {a,b,data};
        if (data[3]) mem[data[2:0]] <= a ^ b;
        priority_q <= data;
        if (data[7]) peeled <= data;
        if (data[4]) priority_q <= b;
        observe_a(a);
    end
    always @(posedge aux) begin
        if (data[5]) priority_q <= a;
        if (data[7]) peeled <= ~peeled;
        observe_b(b);
    end
    assign readback = mem[data[2:0]];
    assign feedback = a + b;
    always @(posedge a[0]) derived <= derived + 1;
    wire shared_clock = clk & (a[1] ^ data[0]);
    for (genvar k = 0; k < 12; k++) begin : gates
        wire gated_clock = shared_clock & (b[k] | data[k + 1]);
        always @(posedge gated_clock) $display("gate %0d %0h", k, data);
    end
    logic [31:0] q0, q1, q2, q3, q4, q5, q6, q7, q8, q9, q10, q11;
    `define LANE(i,prev) \
        logic [31:0] mixed``i; \
        always_comb mix(q``i ^ (data + i), mixed``i); \
        always @(posedge clk) begin \
            q``i <= reset ? i : mixed``i + q``prev + i; \
            if (data[i]) begin \
                $fwrite(32'd1, "lane %0d %0h\n", i, mixed``i); \
                $display("step %0d %0h", i, q``i); \
            end \
        end
    `LANE(0, 11)
    `LANE(1, 0)
    `LANE(2, 1)
    `LANE(3, 2)
    `LANE(4, 3)
    `LANE(5, 4)
    `LANE(6, 5)
    `LANE(7, 6)
    `LANE(8, 7)
    `LANE(9, 8)
    `LANE(10, 9)
    `LANE(11, 10)
    assign hash = mixed0 ^ mixed1 ^ mixed2 ^ mixed3 ^ mixed4 ^ mixed5 ^
                  mixed6 ^ mixed7 ^ mixed8 ^ mixed9 ^ mixed10 ^ mixed11;
    for (genvar n = 0; n < 256; n++) begin : replicas
        logic [31:0] x;
        logic [31:0] paired;
        if (n < 16) begin
            always_comb mix((swap_a ^ n) + swap_b + priority_q, paired);
        end else begin
            assign paired = 0;
        end
        always @(posedge clk) if (data[n % 32]) x <= (x + data + n + masked + step_q) ^ paired;
        always @(posedge aux) if (reset || data[7:0] == n) $display("replica %0d %0h", n, x);
    end
    `define ARGS8 a, b, data, q0, q1, q2, q3, q4
    `define ARGS32 `ARGS8, `ARGS8, `ARGS8, `ARGS8
    always @(posedge clk) if (reset) $display("table ", `ARGS32, `ARGS32, `ARGS32, `ARGS32);
endmodule
