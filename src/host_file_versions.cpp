#include "bgiplayer/host_files.hpp"
#if defined(__APPLE__)
#include <sys/event.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <unistd.h>
#include <cstring>
#include <memory>
#include <unordered_map>
namespace bgiplayer::host_files {
namespace {
struct Watch {
    int fd=-1;dev_t device=0;ino_t inode=0;
    ReadVersion version;bool revoked=false;
    ~Watch(){if(fd>=0)::close(fd);}
};
struct Versions {
    int queue=::kqueue();uint64_t next=1;
    bool healthy=queue>=0;
    std::unordered_map<std::string,std::unique_ptr<Watch>> paths;
    std::unordered_map<int,Watch*> descriptors;
    ~Versions(){paths.clear();if(queue>=0)::close(queue);}
    bool drain() {
        struct kevent events[64];const timespec poll{0,0};
        for(;;) {
            const int count=::kevent(queue,nullptr,0,events,64,&poll);
            if(count<0){healthy=false;return false;}
            for(int i=0;i<count;++i) {
                const auto found=descriptors.find(static_cast<int>(events[i].ident));
                if(found==descriptors.end() || reinterpret_cast<uintptr_t>(events[i].udata)!=found->second->version.identity)continue;
                if((events[i].flags&(EV_ERROR|EV_EOF)) || (events[i].fflags&NOTE_REVOKE))found->second->revoked=true;
                ++found->second->version.generation;
            }
            if(count<64)return true;
        }
    }
    std::optional<ReadVersion> get(const std::filesystem::path& path) {
        if(!healthy || !drain())return {};
        struct stat current{};
        if(::stat(path.c_str(),&current)!=0 || !S_ISREG(current.st_mode))return {};
        const auto key=path.lexically_normal().string();
        auto found=paths.find(key);
        if(found!=paths.end() && (found->second->revoked || found->second->device!=current.st_dev || found->second->inode!=current.st_ino)) {
            descriptors.erase(found->second->fd);paths.erase(found);found=paths.end();
        }
        if(found==paths.end()) {
            if(paths.size()>=128)return {};
            auto watch=std::make_unique<Watch>();
            watch->fd=::open(path.c_str(),O_EVTONLY|O_CLOEXEC);
            struct stat actual{};struct statfs filesystem{};
            if(watch->fd<0 || ::fstat(watch->fd,&actual)!=0 ||
                actual.st_dev!=current.st_dev || actual.st_ino!=current.st_ino ||
                ::fstatfs(watch->fd,&filesystem)!=0 ||
                (std::strcmp(filesystem.f_fstypename,"apfs") && std::strcmp(filesystem.f_fstypename,"hfs")))return {};
            watch->device=actual.st_dev;watch->inode=actual.st_ino;watch->version={next++,0};
            struct kevent event;
            EV_SET(&event,watch->fd,EVFILT_VNODE,EV_ADD|EV_CLEAR,
                NOTE_WRITE|NOTE_EXTEND|NOTE_ATTRIB|NOTE_LINK|NOTE_RENAME|NOTE_DELETE|NOTE_REVOKE,
                0,reinterpret_cast<void*>(static_cast<uintptr_t>(watch->version.identity)));
            if(::kevent(queue,&event,1,nullptr,0,nullptr)!=0)return {};
            descriptors[watch->fd]=watch.get();found=paths.emplace(key,std::move(watch)).first;
        }
        if(!drain() || found->second->revoked)return {};
        return found->second->version;
    }
};
}
std::optional<ReadVersion> read_version(const std::filesystem::path& path) {
    static thread_local Versions versions;
    try {return versions.get(path);}
    catch(const std::exception&){versions.healthy=false;return {};}
}
}
#else
namespace bgiplayer::host_files {
std::optional<ReadVersion> read_version(const std::filesystem::path&){return {};}
}
#endif
