#ifndef WOLVRIX_GRH_BINARY_HPP
#define WOLVRIX_GRH_BINARY_HPP

#include "core/grh.hpp"

#include <span>
#include <string>
#include <string_view>

namespace wolvrix::lib::store
{

    bool isBinaryGrh(std::string_view data) noexcept;

    std::string serializeDesignBinary(const wolvrix::lib::grh::Design &design,
                                      std::span<const wolvrix::lib::grh::Graph *const> topGraphs);

    wolvrix::lib::grh::Design deserializeDesignBinary(std::string_view data);

} // namespace wolvrix::lib::store

#endif // WOLVRIX_GRH_BINARY_HPP
