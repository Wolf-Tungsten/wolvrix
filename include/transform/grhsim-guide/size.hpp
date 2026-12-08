#ifndef WOLVRIX_TRANSFORM_GRHSIM_GUIDE_SIZE_HPP
#define WOLVRIX_TRANSFORM_GRHSIM_GUIDE_SIZE_HPP

#include "core/wolvrix.hpp"

#include <cstddef>
#include <optional>

namespace wolvrix::lib::transform::guide {

// A zero width means the operation does not match a supported emission shape.
std::size_t emissionSizeWidth(const core::Graph& graph, core::OperationId operation);
std::optional<std::size_t> estimateEmissionSize(core::OperationKind kind, std::size_t width) noexcept;

} // namespace wolvrix::lib::transform::guide

#endif
