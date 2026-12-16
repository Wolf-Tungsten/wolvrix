#ifndef WOLVRIX_EMIT_GRHSIM_EMIT_WRITER_HPP
#define WOLVRIX_EMIT_GRHSIM_EMIT_WRITER_HPP

#include "transform/grhsim-emit/skeleton.hpp"

#include <filesystem>

namespace wolvrix::lib::transform::emit {

void writeModel(const Skeleton& model, const std::filesystem::path& output, std::size_t threads);

} // namespace wolvrix::lib::transform::emit

#endif
