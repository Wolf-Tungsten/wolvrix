#ifndef WOLVRIX_EMIT_GRHSIM_EMIT_SNAPSHOT_RUNTIME_TEXT_HPP
#define WOLVRIX_EMIT_GRHSIM_EMIT_SNAPSHOT_RUNTIME_TEXT_HPP

#include <string_view>

namespace wolvrix::lib::transform::emit {

inline constexpr std::string_view snapshotRuntimeMethod = R"GRHSIM(
    template<class Archive>
    void snapshot(Archive& archive) {
        if (!files_.empty() || monitor_ || !strobes_.empty())
            throw std::logic_error("GRHSIM snapshot requires closed files and no pending task callbacks");
        archive.field(evaluationCount_);
        archive.field(rng_);
        archive.field(monitorEnabled_);
        archive.field(monitorPending_);
    }

)GRHSIM";

inline constexpr std::string_view snapshotArchiveSource = R"GRHSIM(
namespace {
// Only value fields participate. References, external handles and host observer
// resources always remain attached to the live model. Validate before commit.
class GrhSnapshotArchive {
    using Transfer = std::function<void(void*, std::size_t)>;
    const Transfer& transfer_;
    const bool loading_;
    std::uint64_t checksum_ = UINT64_C(14695981039346656037);
    struct Pending {
        void* destination;
        std::size_t size;
        std::size_t offset;
    };
    std::vector<Pending> fields_;
    std::vector<unsigned char> bytes_;
    std::vector<std::function<void()>> objects_;

    void exchange(void* data, std::size_t size) {
        if (loading_) transfer_(data, size);
        const auto* p = static_cast<const unsigned char*>(data);
        for (std::size_t i = 0; i < size; ++i)
            checksum_ = (checksum_ ^ p[i]) * UINT64_C(1099511628211);
        if (!loading_) transfer_(data, size);
    }

    [[gnu::noinline]] void value(void* data, std::size_t size) {
        if (loading_) {
            const auto offset = bytes_.size();
            fields_.push_back({data, size, offset});
            bytes_.resize(offset + size);
            data = bytes_.data() + offset;
        }
        exchange(data, size);
    }

    void text(std::string& str) {
        std::uint64_t length = str.size();
        exchange(&length, sizeof(length));
        if (length > (UINT64_C(1) << 30))
            throw std::runtime_error("GRHSIM snapshot string exceeds 1 GiB");
        if (loading_) str.resize(length);
        if (length) exchange(str.data(), length);
    }

public:
    GrhSnapshotArchive(const Transfer& transfer, bool loading, std::uint64_t model, std::size_t implSize)
        : transfer_(transfer), loading_(loading) {
        const std::array<std::uint64_t, 4> expected{UINT64_C(0x47524853494d5350), 1, model, implSize};
        auto header = expected;
        exchange(header.data(), sizeof(header));
        if (header != expected) throw std::runtime_error("GRHSIM incompatible snapshot header or model");
    }

    template<class T>
    void field(T& item) {
        static_assert(!std::is_pointer_v<T>);
        if constexpr (std::is_trivially_copyable_v<T>) {
            value(&item, sizeof(item));
        } else if constexpr (std::is_same_v<T, std::string>) {
            if (loading_) {
                std::string str;
                text(str);
                objects_.emplace_back([&item, str = std::move(str)]() mutable { item.swap(str); });
            } else {
                text(item);
            }
        } else if constexpr (requires { item.str(); }) {
            // Heap-backed very wide values use their exact signed decimal form.
            std::string str;
            if (!loading_) str = item.str();
            text(str);
            if (loading_)
                objects_.emplace_back([&item, next = T(str)]() mutable { item.swap(next); });
        } else {
            for (auto& part : item) field(part);
        }
    }

    void finish() {
        auto sum = checksum_;
        transfer_(&sum, sizeof(sum));
        if (sum != checksum_) throw std::runtime_error("GRHSIM snapshot checksum mismatch");
        for (const auto& field : fields_)
            std::memcpy(field.destination, bytes_.data() + field.offset, field.size);
        for (auto& commit : objects_) commit();
    }
};
} // namespace
)GRHSIM";

} // namespace wolvrix::lib::transform::emit

#endif
