#ifndef WOLVRIX_FIRRTL_ANNOTATIONS_HPP
#define WOLVRIX_FIRRTL_ANNOTATIONS_HPP

#include "internal.hpp"

#include <functional>
#include <map>
#include <optional>
#include <vector>

namespace wolvrix::lib::ingest::firrtl::detail {
struct Annotation {
    std::string kind;
    std::string target;
    std::string module;
    std::map<std::string, std::string> fields;
    std::string raw;
    Range range;
    std::optional<SourcePosition> sidecarPosition;
};
struct AnnotationIndex {
    std::map<std::string, uint64_t> counts;
    std::vector<Annotation> records;
    // Record indices grouped by module, retaining source order within each
    // group. This avoids rescanning the circuit annotation payload per graph.
    std::map<std::string, std::vector<std::size_t>> byModule;
};
struct FullResetModuleEntry {
    std::shared_ptr<const Source> source;
    std::size_t index = 0;
};
AnnotationIndex readAnnotations(const Source& source);
AnnotationIndex parseAnnotations(std::string_view text);
void validateAnnotations(const Source& source, const AnnotationIndex& annotations, bool embedded = false);
bool isFullResetAnnotation(std::string_view kind) noexcept;
bool isExcludeFullResetAnnotation(std::string_view kind) noexcept;
void planFullReset(const std::map<std::string, FullResetModuleEntry>& modules,
                   const std::map<const Source*, AnnotationIndex>& annotations,
                   const std::vector<std::string>& tops,
                   const FirrtlOptions& options,
                   const std::function<void(const std::string&)>& onPortAdded,
                   std::vector<IngestDiagnostic>& diagnostics);
std::span<const std::size_t> moduleAnnotations(const Source& source, std::string_view module,
                                               const AnnotationIndex& annotations);
void applyAnnotations(const Source& source, const Module& module, const AnnotationIndex& annotations, core::Graph& graph);
} // namespace wolvrix::lib::ingest::firrtl::detail
#endif
