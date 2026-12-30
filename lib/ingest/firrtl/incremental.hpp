#ifndef WOLVRIX_INGEST_FIRRTL_INCREMENTAL_HPP
#define WOLVRIX_INGEST_FIRRTL_INCREMENTAL_HPP

#include "ingest/firrtl_syntax.hpp"
#include "../../core/checkpoint-input.hpp"

namespace wolvrix::lib::ingest::detail {
class ModulePack {
public:
    void open(const std::filesystem::path& path, std::size_t slots);
    bool restore(std::size_t slot, std::size_t previous, std::string_view context, uint64_t line,
                 core::Graph& graph, std::vector<SourcePosition>& covers, const firrtl::Source& source);
    void store(std::size_t slot, std::string_view context, uint64_t line, const core::Graph& graph,
               const std::vector<SourcePosition>& covers);
    void save(const std::filesystem::path& path);

private:
    struct Entry {
        uint64_t offset, length, context, checksum;
    };
    struct Record {
        std::string encoded;
        std::string_view borrowed;
        Entry entry{};
    };
    std::optional<core::detail::CheckpointInput> input_;
    std::vector<Entry> directory_;
    std::vector<Record> records_;
};

struct InterfaceCache {
    struct Reset {
        uint32_t group;
        unsigned flags;
        firrtl::Range range;
        std::vector<std::string> path;
        std::string target;
        std::vector<std::string> fields;
    };
    struct WidthStep {
        // Unspecified ports in header order, first this module, then its
        // instance targets. Outputs are local widths and child drive maxima.
        std::vector<int32_t> inputs, outputs;
    };
    struct Record {
        std::size_t previousSlot = 0;
        std::vector<std::string> dependencies;
        std::vector<Reset> resets;
        std::vector<WidthStep> widths;
    };
    std::filesystem::path directory;
    bool bulkRestore = false;
    ModulePack graphs;
    std::vector<std::optional<Record>> reused;
    std::vector<std::optional<Record>> verified;
    void initialize(const firrtl::Source& source);
    void save(const firrtl::Source& source);
};
InterfaceScanResult scanInterfacesWithCache(const IngestRequest& request, InterfaceCache* cache);
}

#endif
