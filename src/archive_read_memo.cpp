#include "bgiplayer/archive_read_memo.hpp"
#include "bgiplayer/host_files.hpp"
#include "bgiplayer/debug.hpp"
#include "bgiplayer/validation.hpp"
#include <list>
#include <cstdlib>
#include <cstring>
namespace bgiplayer {
namespace {
constexpr size_t capacity=64U*1024U*1024U,maximum_entries=256;
struct Entry {
    host_files::ReadVersion version;uint64_t offset;uint32_t size;bool strict;
    BitmapResourceMemoKey identity;std::shared_ptr<GpuPixelStorage> storage;size_t bytes;
};
struct Memo {std::list<Entry> entries;size_t bytes=0;};
Memo& memo(){static thread_local Memo value;return value;}
}
void clear_archive_read_memo(){memo()=Memo{};}
ArchiveReadResult read_archive_memo(const std::filesystem::path& path,uint64_t offset,uint32_t size,
        const std::function<std::vector<uint8_t>(bool)>& read) {
    const char* mode=std::getenv("BGI_ARCHIVE_READ_CACHE");
    if(!bitmap_resource_memo_enabled() || (mode && std::strcmp(mode,"0")==0)) {
        clear_archive_read_memo();return {read(false),{}};
    }
    const auto version=host_files::read_version(path);
    if(!version)return {read(false),{}};
    const bool strict=content_check_level()==CheckLevel::Strict;
    auto& state=memo();
    for(auto it=state.entries.begin();it!=state.entries.end();++it) {
        if(it->version!=*version || it->offset!=offset || it->size!=size || it->strict!=strict)continue;
        try {
            ArchiveReadResult result;result.bytes.resize(it->storage->size());
            if(it->storage->read(result.bytes) && host_files::read_version(path)==version) {
                result.identity=it->identity;
                state.entries.splice(state.entries.begin(),state.entries,it);return result;
            }
        } catch(const std::exception&) {}
        state.bytes-=it->bytes;state.entries.erase(it);break;
    }
    // Read/decoder errors are engine errors and must not be swallowed by the
    // optional cache. Notifications are armed before the actual read.
    ArchiveReadResult result{read(true),{}};
    try {
        if(!result.bytes.empty() && result.bytes.size()<=capacity && host_files::read_version(path)==version) {
            const auto identity=bitmap_resource_memo_key(result.bytes,false);
            auto storage=store_host_pixel_storage(result.bytes);
            if(storage && host_files::read_version(path)==version) {
                const size_t bytes=std::max(storage->size(),storage->resident_bytes());
                if(bytes<=capacity) {
                    while(!state.entries.empty() && (state.entries.size()>=maximum_entries || state.bytes>capacity-bytes)) {
                        state.bytes-=state.entries.back().bytes;state.entries.pop_back();
                    }
                    state.entries.push_front({*version,offset,size,strict,identity,std::move(storage),bytes});state.bytes+=bytes;
                    result.identity=identity;
                }
            }
        }
    } catch(const std::exception&) {} // Successful original read remains valid.
    return result;
}
}
