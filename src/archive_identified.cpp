#include "bgiplayer/archive.hpp"
#include "bgiplayer/common.hpp"
namespace bgiplayer {
ArchiveReadResult ArchiveSet::read_identified(std::string_view archive,std::string_view name) const {
    // Keep the same component/entry order and missing-resource diagnostic as
    // ArchiveSet::read. Loose-file fallback retains the ordinary reader.
    for(const auto* item:resolve_archives(archive)) {
        if(const auto* entry=item->find(name))return item->read_identified(*entry);
    }
    return {read(archive,name),{}};
}
}
