#ifndef WOLVRIX_EMIT_GRHSIM_STAGE3_WRITER_HPP
#define WOLVRIX_EMIT_GRHSIM_STAGE3_WRITER_HPP

#include "transform/grhsim-stage3/skeleton.hpp"

#include <filesystem>

namespace wolvrix::lib::transform::stage3 {

void writeModel(const Skeleton& model, const std::filesystem::path& output, std::size_t threads);

} // namespace wolvrix::lib::transform::stage3

#endif
