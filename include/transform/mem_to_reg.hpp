#ifndef WOLVRIX_TRANSFORM_MEM_TO_REG_HPP
#define WOLVRIX_TRANSFORM_MEM_TO_REG_HPP

#include "core/transform.hpp"

#include <cstdint>
#include <string>
#include <vector>

namespace wolvrix::lib::transform {

struct MemToRegOptions {
    int64_t rowLimit = 32;
    bool strictInit = false;
    // An empty selection includes all eligible arrays.
    std::vector<std::string> memorySymbols;
};

class MemToRegPass : public core::Pass {
public:
    explicit MemToRegPass(MemToRegOptions options = {});
    core::PassResult run() override;

private:
    MemToRegOptions options_;
};

} // namespace wolvrix::lib::transform

#endif
