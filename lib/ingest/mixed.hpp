#ifndef WOLVRIX_INGEST_MIXED_HPP
#define WOLVRIX_INGEST_MIXED_HPP

#include "ingest/ingest.hpp"

namespace wolvrix::lib::ingest {
namespace detail {
struct InterfaceCache;
InterfaceScanResult scanFirrtlForLink(const IngestRequest& request, InterfaceCache* cache,
                                      std::vector<std::string>* identities);
bool equivalentInlineSources(const IngestRequest& request, const std::filesystem::path& path,
                             std::string_view first, std::string_view second);
inline constexpr std::string_view skippedAssertionTag = "ingest-sv-skipped-assertion";
IngestResult completePipeline(IngestResult result, const IngestRequest& request);
}
IngestResult readMixedSources(const IngestRequest& request);
IngestResult readSpecializedSources(const IngestRequest& request, const ModuleSpecialization& specialization);
std::string parameterLiteral(const ParameterValue& value);
bool verifyLinkedDesign(core::Design& design, std::vector<IngestDiagnostic>& diagnostics, std::size_t threads = 1);
std::string sourceIdentity(std::string_view text);
} // namespace wolvrix::lib::ingest
#endif
