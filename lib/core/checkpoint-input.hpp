#pragma once

#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>

#if defined(__unix__)
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace wolvrix::lib::core::detail {

class CheckpointInput {
public:
    explicit CheckpointInput(const std::filesystem::path& path) {
#if defined(__unix__)
        const int descriptor = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
        if (descriptor < 0) return;
        struct stat status{};
        if (::fstat(descriptor, &status) == 0 && S_ISREG(status.st_mode) && status.st_size > 0) {
            const auto size = static_cast<std::size_t>(status.st_size);
            mapping_ = ::mmap(nullptr, size, PROT_READ, MAP_PRIVATE, descriptor, 0);
            if (mapping_ != MAP_FAILED) bytes_ = {static_cast<const char*>(mapping_), size};
        }
        ::close(descriptor);
#else
        std::ifstream stream(path, std::ios::binary | std::ios::ate);
        if (!stream || stream.tellg() <= 0) return;
        storage_.resize(stream.tellg());
        if (stream.seekg(0).read(storage_.data(), storage_.size())) bytes_ = storage_;
#endif
    }

    CheckpointInput(const CheckpointInput&) = delete;
    CheckpointInput& operator=(const CheckpointInput&) = delete;

    ~CheckpointInput() {
#if defined(__unix__)
        if (mapping_ != MAP_FAILED) ::munmap(mapping_, bytes_.size());
#endif
    }

    std::string_view bytes() const { return bytes_; }

private:
    std::string_view bytes_;
#if defined(__unix__)
    void* mapping_ = MAP_FAILED;
#else
    std::string storage_;
#endif
};

}
