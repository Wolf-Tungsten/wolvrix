#ifndef WOLVRIX_LOAD_HPP
#define WOLVRIX_LOAD_HPP

#include "core/wolvrix.hpp"

#include <filesystem>
#include <string_view>

namespace wolvrix::lib::core
{

    class Load
    {
    public:
        virtual ~Load() = default;

        virtual Design load(std::string_view data) = 0;
    };

    class LoadJson final : public Load
    {
    public:
        Design load(std::string_view data) override;
        Design loadFile(const std::filesystem::path &path);
    };

} // namespace wolvrix::lib::core

#endif // WOLVRIX_LOAD_HPP
