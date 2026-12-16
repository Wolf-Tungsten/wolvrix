#ifndef WOLVRIX_EMIT_GRHSIM_READABLE_STORE_HPP
#define WOLVRIX_EMIT_GRHSIM_READABLE_STORE_HPP

#include "core/store.hpp"
#include "core/transform.hpp"

#include <iosfwd>

namespace wolvrix::lib::emit {

class GrhsimReadableStore final : public core::Store {
public:
    explicit GrhsimReadableStore(core::StoreDiagnostics* diagnostics = nullptr,
                                 const core::SessionStore* session = nullptr);
    std::optional<std::string> storeToString(const core::Design& design,
                                             const core::StoreOptions& options = {});

private:
    core::StoreResult storeImpl(const core::Design& design, std::span<const core::Graph* const> tops,
                                 const core::StoreOptions& options) override;
    void writeDesign(std::ostream& out, const core::Design& design,
                     std::span<const core::Graph* const> tops) const;
    void writeGraph(std::ostream& out, const core::Graph& graph) const;
    static void writePrelude(std::ostream& out);
    void writeGraphDetails(std::ostream& out, const core::Graph& graph) const;
    static void writeOperationDetails(std::ostream& out, const core::Graph& graph, core::OperationId op);
    static std::string operandRole(const core::Graph& graph, core::OperationId op, std::size_t index);

    static void writeQuoted(std::ostream& out, std::string_view value);
    static void writeOpRef(std::ostream& out, const core::Graph& graph, core::OperationId op);
    static void writeValueRef(std::ostream& out, const core::Graph& graph, core::ValueId value);
    static void writePath(std::ostream& out, std::span<const std::string> path);
    static void writePartitions(std::ostream& out, const core::Graph& graph);
    void writeSchedule(std::ostream& out, const core::Graph& graph) const;

    const core::SessionStore* session_;
};

} // namespace wolvrix::lib::emit

#endif
