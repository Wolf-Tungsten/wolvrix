#pragma once

#include <string_view>

namespace wolvrix::lib::transform::emit {

// Included once in the model API source, never in the generated shared headers.
inline constexpr std::string_view backdoorRuntime = R"cpp(
using BackdoorRequest = std::variant<std::span<std::uint64_t>, std::span<const std::uint64_t>,
                                     double*, double, std::string*, std::string_view>;

// Dynamic extent shares the loop across arrays of different depths. The runtime
// array overloads pack across element boundaries, so use the scalar ones here.
template<class T>
BackdoorStatus backdoorLogic(std::span<T> cells, std::size_t width, const BackdoorRequest& request)
{
    const auto stride = (width + 63) / 64;
    const auto count = cells.size() * stride;
    if (const auto* out = std::get_if<std::span<std::uint64_t>>(&request)) {
        if (out->size() != count) return BackdoorStatus::wrong_word_count;
        std::size_t i = 0;
        for (const auto& cell : cells)
            for (std::size_t offset = 0; offset < width; offset += 64)
                (*out)[i++] = grh_runtime::getWord(cell, width, offset);
    } else if (const auto* in = std::get_if<std::span<const std::uint64_t>>(&request)) {
        if (in->size() != count) return BackdoorStatus::wrong_word_count;
        std::size_t i = 0;
        for (auto& cell : cells) {
            cell = 0; // putWord ORs the incoming bits into its destination.
            for (std::size_t offset = 0; offset < width; offset += 64)
                grh_runtime::putWord(cell, (*in)[i++], std::min<std::size_t>(64, width - offset), offset);
        }
    } else {
        return BackdoorStatus::wrong_type;
    }
    return BackdoorStatus::ok;
}

template<class T>
BackdoorStatus backdoorCell(T& cell, std::size_t width, const BackdoorRequest& request)
{
    if constexpr (std::is_same_v<T, double>) {
        if (const auto* out = std::get_if<double*>(&request)) **out = cell;
        else if (const auto* in = std::get_if<double>(&request)) cell = *in;
        else return BackdoorStatus::wrong_type;
    } else if constexpr (std::is_same_v<T, std::string>) {
        if (const auto* out = std::get_if<std::string*>(&request)) **out = cell;
        else if (const auto* in = std::get_if<std::string_view>(&request)) cell.assign(*in);
        else return BackdoorStatus::wrong_type;
    } else if constexpr (requires { cell.data(); }) {
        return backdoorLogic(std::span(cell.data(), cell.size()), width, request);
    } else {
        return backdoorLogic(std::span(&cell, 1), width, request);
    }
    return BackdoorStatus::ok;
}

template<class Impl>
BackdoorStatus backdoorAccess(Impl& model, std::uint32_t id, const BackdoorRequest& request)
{
    if (!model.grh_backdoor_ready_) return BackdoorStatus::wrong_phase;
)cpp";

} // namespace wolvrix::lib::transform::emit
