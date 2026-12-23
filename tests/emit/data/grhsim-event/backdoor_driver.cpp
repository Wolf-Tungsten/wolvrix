#include "grhsim_BackdoorTop.hpp"

#include <array>
#include <cassert>
#include <cstdint>
#include <fstream>
#include <map>
#include <sstream>
#include <string>

using Model = GrhSIM_BackdoorTop;
using Status = Model::BackdoorStatus;
using Word = std::uint64_t;

int main(int argc, char** argv) {
    assert(argc == 2);
    std::ifstream index(argv[1]);
    std::string line;
    std::getline(index, line);
    assert(line == "state_id\tgraph\tpath\toperation_id\tvalue_kind\tlogic_domain\tvalue_width\t"
                   "leaf_width\tsigned\tshape\telement_count\twords_per_leaf\ttotal_words");
    std::map<std::string, std::uint32_t> ids;
    std::string previous;
    while (std::getline(index, line)) {
        std::istringstream row(line);
        std::array<std::string, 13> col;
        for (auto& field : col) {
            std::getline(row, field, '\t');
            assert(!field.empty());
        }
        assert(row.eof() && std::stoul(col[0]) == ids.size());
        assert(col[1] == "BackdoorTop" && col[2].starts_with("BackdoorTop.") && col[2] > previous);
        previous = col[2];
        const auto name = col[2].substr(col[1].size() + 1);
        ids.emplace(name, std::stoul(col[0]));
        if (name == "stored_gain" || name == "label_out") {
            assert(col[4] == (name == "stored_gain" ? "real" : "string"));
            assert(col[9] == "[]" && col[11] == "na" && col[12] == "na");
        } else {
            const bool bank = name.starts_with("bank.");
            assert(col[4] == "logic" && col[5] == "2state");
            assert(col[8] == (name == "signed_out" ? "1" : "0"));
            assert(col[9] == (bank ? "[2,3]" : "[]") && col[10] == (bank ? "6" : "1"));
            const auto width = std::stoul(col[7]);
            assert(std::stoul(col[6]) == width * std::stoul(col[10]));
            assert(std::stoul(col[11]) == (width + 63) / 64);
            assert(std::stoul(col[12]) == std::stoul(col[11]) * std::stoul(col[10]));
            if (name == "bank.mem") assert(width == 130 && col[12] == "18");
            if (name.starts_with("bits")) assert(width == std::stoul(name.substr(4)));
        }
    }
    assert(ids.size() == 19);
    const auto counter = ids.at("counter"), mem = ids.at("bank.mem"), bytes = ids.at("bank.bytes");
    const auto gain = ids.at("stored_gain"), label = ids.at("label_out");
    Model model;
    Word word[]{UINT64_MAX};
    assert(model.backdoor_read_logic(counter, word) == Status::wrong_phase);
    model.init();
    assert(model.backdoor_write_logic(counter, word) == Status::wrong_phase);
    model.row = true;
    model.col = 2;
    model.eval();
    assert(model.plus_one == 1 && model.edges == 0);

    double real = 123;
    std::string text = "unchanged";
    assert(model.backdoor_read_logic(UINT32_MAX, word) == Status::invalid_state_id);
    assert(model.backdoor_read_logic(gain, word) == Status::wrong_type && word[0] == UINT64_MAX);
    assert(model.backdoor_read_string(counter, text) == Status::wrong_type && text == "unchanged");
    assert(model.backdoor_read_real(label, real) == Status::wrong_type && real == 123);
    assert(model.backdoor_write_logic(label, word) == Status::wrong_type);
    assert(model.backdoor_write_real(counter, real) == Status::wrong_type);
    assert(model.backdoor_write_string(gain, text) == Status::wrong_type);
    assert(model.backdoor_read_logic(mem, word) == Status::wrong_word_count && word[0] == UINT64_MAX);
    assert(model.backdoor_write_logic(mem, word) == Status::wrong_word_count);
    assert(model.backdoor_read_logic(counter, word) == Status::ok && word[0] == 0);
    word[0] = 11;
    assert(model.backdoor_write_logic(ids.at("held"), word) == Status::ok);
    word[0] = 22;
    assert(model.backdoor_write_logic(ids.at("lanes[0]"), word) == Status::ok);
    word[0] = 33;
    assert(model.backdoor_write_logic(ids.at("lanes[1]"), word) == Status::ok);

    std::array<Word, 18> data{}, result{};
    std::array<Word, 6> small{};
    for (unsigned i = 0; i < 6; ++i) {
        data[i * 3] = UINT64_MAX - i;
        data[i * 3 + 1] = (Word{1} << 63) + i;
        data[i * 3 + 2] = UINT64_MAX - i;
        small[i] = 0x120 + i;
    }
    assert(model.backdoor_write_logic(mem, data) == Status::ok);
    assert(model.backdoor_write_logic(bytes, small) == Status::ok);
    assert(model.backdoor_write_logic(bytes, data) == Status::wrong_word_count);
    assert(model.backdoor_read_logic(mem, result) == Status::ok);
    for (unsigned i = 0; i < 6; ++i) data[3 * i + 2] &= 3;
    assert(result == data);
    assert(model.backdoor_read_logic(bytes, small) == Status::ok);
    for (unsigned i = 0; i < 6; ++i) assert(small[i] == 0x20 + i);
    assert(model.selected == 0 && model.narrow == 0);
    model.eval(); // No input changes.
    assert(model.held == 11 && model.first == 22 && model.second == 33);
    assert(model.narrow == 0x25);
    for (unsigned k = 0; k < 3; ++k) assert(Word(model.selected >> (64 * k)) == data[15 + k]);
    data.fill(0);
    assert(model.backdoor_write_logic(mem, data) == Status::ok);
    assert(model.backdoor_read_logic(mem, result) == Status::ok && result == data);

    Word ones[]{UINT64_MAX, UINT64_MAX};
    Word pair[2]{};
    assert(model.backdoor_write_logic(ids.at("pair_out"), ones) == Status::ok);
    assert(model.backdoor_read_logic(ids.at("pair_out"), pair) == Status::ok);
    assert(pair[0] == UINT64_MAX && pair[1] == UINT64_MAX);
    assert(model.backdoor_write_logic(ids.at("signed_out"), ones) == Status::ok);
    assert(model.backdoor_read_logic(ids.at("signed_out"), pair) == Status::ok && pair[1] == 1);
    for (const auto width : {9, 16, 17, 32, 33, 63}) {
        const auto id = ids.at("bits" + std::to_string(width));
        word[0] = UINT64_MAX;
        assert(model.backdoor_write_logic(id, word) == Status::ok);
        assert(model.backdoor_read_logic(id, word) == Status::ok && word[0] == (Word{1} << width) - 1);
    }
    word[0] = UINT64_MAX;
    assert(model.backdoor_write_logic(ids.at("flag"), word) == Status::ok);
    assert(model.backdoor_write_logic(ids.at("word_out"), word) == Status::ok);
    assert(model.backdoor_write_logic(counter, word) == Status::ok);
    assert(model.backdoor_read_logic(counter, word) == Status::ok && word[0] == 31);
    model.eval();
    assert(model.flag && model.word_out == UINT64_MAX && model.selected == 0);
    assert(model.bits9 == 511 && model.bits16 == UINT16_MAX && model.bits17 == 131071);
    assert(model.bits32 == UINT32_MAX && model.bits33 == (Word{1} << 33) - 1 && model.bits63 == INT64_MAX);
    assert(model.edges == 1 && model.plus_one == 0);
    assert(model.backdoor_write_logic(counter, word) == Status::ok);
    model.eval();
    assert(model.edges == 1); // A same-value write must not replay the edge.
    word[0] = 0;
    assert(model.backdoor_write_logic(counter, word) == Status::ok);
    word[0] = 3;
    assert(model.backdoor_write_logic(counter, word) == Status::ok);
    model.eval();
    assert(model.edges == 1 && model.plus_one == 4);

    assert(model.backdoor_write_real(gain, -3.125) == Status::ok);
    assert(model.backdoor_read_real(gain, real) == Status::ok && real == -3.125);
    model.eval();
    assert(model.stored_gain == real);
    const std::string embedded("a\0b", 3);
    assert(model.backdoor_write_string(label, std::string(embedded)) == Status::ok);
    assert(model.backdoor_read_string(label, text) == Status::ok && text == embedded);
    model.eval();
    assert(model.label_out == embedded);
    assert(model.backdoor_write_string(label, {}) == Status::ok);
    assert(model.backdoor_read_string(label, text) == Status::ok && text.empty());

    model.wr = model.clk = true;
    model.gain = 2.5;
    model.label_in = "rtl";
    model.data = 7;
    model.eval();
    assert(model.stored_gain == 2.5 && model.label_out == "rtl");
    assert(model.held == 7 && model.first == 7 && model.second == 0);
    assert(model.selected == 7 && model.narrow == 7 && model.plus_one == 5 && model.edges == 1);
    model.clk = false;
    model.eval();
    model.clk = true;
    model.eval();
    assert(model.plus_one == 6 && model.edges == 2);
    model.init();
    assert(model.backdoor_read_logic(counter, word) == Status::wrong_phase);
}
