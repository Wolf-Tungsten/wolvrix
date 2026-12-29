#include "svvm/edge_vm.hpp"

#include <array>
#include <iostream>
#include <stdexcept>

using namespace wolvrix::svvm;

namespace {
const Port ports[] = {{"clk", Direction::Clock, 1}, {"q", Direction::Sample, 8},
                      {"d", Direction::Drive, 8}};
const std::string header = "module tb(input var bit clk, input var bit [7:0] q, output bit [7:0] d);\n";
using Values = std::array<std::uint64_t, 3>;

void require(bool result, const char* message) {
    if (!result)
        throw std::runtime_error(message);
}

template<typename F>
void rejects(std::string_view expected, F run) {
    try {
        run();
    } catch (const std::runtime_error& e) {
        if (std::string_view(e.what()).find(expected) != std::string_view::npos)
            return;
        throw;
    }
    throw std::runtime_error("expected diagnostic: " + std::string(expected));
}

void virtualTasks() {
    EdgeVm vm(header + R"(
        class base;
            bit [7:0] count;
            virtual task step(input bit [7:0] amount);
                count = 0;
            endtask
        endclass
        class derived extends base;
            function new(input bit [7:0] start);
                count = start;
            endfunction
            virtual task step(input bit [7:0] amount);
                bit [7:0] saved = count;
                @(posedge clk);
                @(negedge clk);
                count = saved + amount;
            endtask
        endclass
        task automatic run(input base obj);
            obj.step(5);
            d = obj.count;
        endtask
        initial begin
            automatic derived first = new(7);
            automatic derived second = new(20);
            automatic base alias_obj = first;
            run(alias_obj);
            run(second);
            run(first);
        end
    endmodule)", "dispatch.sv", ports);
    Values slots{};
    require(!vm.resume(Event::Start, slots), "missing virtual wait");
    for (unsigned expected : {12, 25, 17}) {
        slots[0] = 1;
        require(!vm.resume(Event::Rising, slots), "lost suspended frame");
        slots[0] = 0;
        const bool done = vm.resume(Event::Falling, slots);
        require(slots[2] == expected && done == (expected == 17), "dispatch or alias mismatch");
    }
}

void repeatedEdges() {
    EdgeVm vm(header + R"(
        task automatic tick();
            bit [7:0] sample;
            @(posedge clk) sample = q;
            @(negedge clk) d = sample + 8'd1;
        endtask
        initial forever tick();
    endmodule)", "repeat.sv", ports);
    Values values{};
    require(!vm.resume(Event::Start, values), "expected a waiting process");
    for (unsigned i = 0; i < 4096; ++i) {
        values[0] = 1;
        values[1] = i & 255;
        require(!vm.resume(Event::Rising, values), "unexpected completion on rising edge");
        values[0] = 0;
        values[1] ^= 255;
        require(!vm.resume(Event::Falling, values) && values[2] == ((i + 1) & 255),
                "stale sample or lost edge");
    }
}

void runTests() {
    virtualTasks();
    repeatedEdges();
    EdgeVm vm(header + R"(
        task automatic drive(input bit [7:0] delta);
            bit [7:0] saved;
            @(posedge clk) saved = q;
            @(negedge clk)
                if (saved != 0) d = saved + delta;
                else d = 8'd42;
        endtask
        initial begin
            d = 8'd1;
            drive(8'd7);
            drive(8'd3);
        end
        initial begin
            @(posedge clk);
            @(posedge clk);
            @(posedge clk);
        end
    endmodule)", "valid.sv", ports);
    Values values{};
    require(!vm.resume(Event::Start, values) && values[2] == 1, "start");
    rejects("unexpected host event", [&] { vm.resume(Event::Falling, values); });
    rejects("clock does not match", [&] { vm.resume(Event::Rising, values); });
    values = {1, 250, 1};
    require(!vm.resume(Event::Rising, values), "first wait");
    values = {0, 6, 1};
    require(!vm.resume(Event::Falling, values) && values[2] == 1, "8-bit wrap");
    values = {1, 0, 1};
    require(!vm.resume(Event::Rising, values), "second wait");
    values = {0, 8, 1};
    require(!vm.resume(Event::Falling, values) && values[2] == 42, "else branch");
    values[0] = 1;
    require(vm.resume(Event::Rising, values), "last waiter");
    rejects("unexpected host event", [&] { vm.resume(Event::Falling, values); });

    auto bad = [](const std::string& body) {
        EdgeVm invalid(header + body + "\nendmodule", "bad.sv", ports);
        Values slots{};
        if (!invalid.resume(Event::Start, slots, 16)) {
            slots[0] = 1;
            invalid.resume(Event::Rising, slots, 16);
        }
    };
    rejects("bad.sv:2: zero-time", [&] { bad("initial forever d = 0;"); });
    rejects("host clock edge", [&] { bad("initial #1 d = 1;"); });
    rejects("host clock edge", [&] { bad("initial @(posedge q) d = 1;"); });
    rejects("blocking assignment", [&] { bad("initial d <= 1;"); });
    rejects("multiple drivers", [&] { bad("initial d = 1; initial d = 2;"); });
    rejects("drive on sampling edge", [&] { bad("initial @(posedge clk) d = q;"); });
    rejects("X/Z", [&] { bad("initial d = 8'bx;"); });
    rejects("null object handle", [&] {
        bad("class c; task t(); endtask endclass initial begin automatic c obj; obj.t(); end");
    });
    rejects("cyclic object graph", [&] {
        bad("class node; node link; endclass initial begin automatic node obj = new(); obj.link = obj; end");
    });
    rejects("cross-process read", [&] {
        bad("initial d = 1; initial if (d == 1) @(posedge clk);");
    });
    rejects("port mismatch", [&] {
        const Port wrong[] = {ports[0], ports[1], {"d", Direction::Drive, 4}};
        EdgeVm invalid(header + "initial d = 0; endmodule", "bad.sv", wrong);
    });
}
} // namespace

int main() {
    try {
        runTests();
        return 0;
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
