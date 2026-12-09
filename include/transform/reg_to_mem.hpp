#ifndef WOLVRIX_TRANSFORM_REG_TO_MEM_HPP
#define WOLVRIX_TRANSFORM_REG_TO_MEM_HPP

#include "core/transform.hpp"

namespace wolvrix::lib::transform {

struct RegToMemOptions {
    std::size_t minElementCount = 4;
    bool analyzeOnly = false;
    std::string reportSessionKey;
};

struct RegToMemGraphReport {
    struct Group {
        std::string firstRow;
        std::string lastRow;
        std::size_t rows = 0;
        int32_t rowWidth = 0;
    };

    std::string graph;
    std::size_t arrayAnchors = 0;
    std::size_t concatAnchors = 0;
    std::size_t indexedAnchors = 0;
    std::size_t repeatedOrPaddedAnchors = 0;
    std::size_t unsupportedGroups = 0;
    std::size_t overlappingGroups = 0;
    std::size_t selectedGroups = 0;
    std::size_t selectedRows = 0;
    std::size_t indexedLookups = 0;
    std::vector<Group> examples;
};

class RegToMemPass : public core::Pass {
public:
    explicit RegToMemPass(RegToMemOptions options = {});
    core::PassResult run() override;

private:
    RegToMemOptions options_;
};

} // namespace wolvrix::lib::transform

#endif
