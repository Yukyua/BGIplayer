#pragma once
#include "bgiplayer/bitmap_resource_memo.hpp"
#include <filesystem>
#include <functional>
namespace bgiplayer {
struct ArchiveReadResult {
    std::vector<uint8_t> bytes;
    std::optional<BitmapResourceMemoKey> identity;
};
// Identity belongs to this immutable read, not an arbitrary mutable buffer.
ArchiveReadResult read_archive_memo(const std::filesystem::path& path,uint64_t offset,uint32_t size,
    const std::function<std::vector<uint8_t>(bool)>& read);
void clear_archive_read_memo();
}
