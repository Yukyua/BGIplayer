#include "bgiplayer/pixel_layer_chain.hpp"
#include "bgiplayer/layer_composite.hpp"
#include <mutex>
#include <cstdlib>
#include <cstring>
namespace bgiplayer {
namespace {
constexpr size_t maximum_chain_bytes=128U*1024U*1024U;
// Same 0040C090/0040C210 pair and odd-tail arithmetic as the native scalar
// fallback. This also makes a deferred value readable after a device failure.
bool scalar_layer(const LayerCompositePixels& p,std::span<uint8_t> destination) {
    std::vector<uint8_t> source(p.source_storage->size());
    if(!p.source_storage->read(source))return false;
    for(uint32_t y=0;y<p.destination.height;++y)for(uint32_t x=0;x<p.destination.width;x+=2) {
        const uint32_t count=x+1<p.destination.width?2:1;
        const size_t s=p.source.byte_offset+size_t(y)*p.source.stride+size_t(x)*4;
        const size_t d=p.destination.byte_offset+size_t(y)*p.destination.stride+size_t(x)*4;
        const uint32_t a=source[s+3],b=count==2?source[s+7]:0;
        if(count==2 && !a && !b)continue;
        if(count==2 && (p.destination.format==1 ? a>=254 && b>=254 : a==255 && b==255)) {
            std::copy_n(source.data()+s,8,destination.data()+d);continue;
        }
        for(uint32_t n=0;n<count;++n) {
            const size_t si=s+n*4,di=d+n*4;const uint32_t alpha=source[si+3];
            if(p.destination.format==1) {
                const uint32_t factor=alpha>>1;
                if(factor==127) {
                    std::copy_n(source.data()+si,3,destination.data()+di);
                    if(count==1)destination[di+3]=0;
                } else if(factor)for(unsigned c=0;c<3;++c) {
                    const int32_t old=destination[di+c],delta=int32_t(source[si+c])-old;
                    destination[di+c]=uint8_t(old+((delta*int32_t(factor))>>7));
                }
            } else {
                if(count==1 && !alpha)continue;
                if(count==1 && alpha==255){std::copy_n(source.data()+si,4,destination.data()+di);continue;}
                const uint32_t da=destination[di+3],component=da*(256-alpha),total=alpha*256+component;
                int32_t sw=total?static_cast<int32_t>((alpha<<16)/total):0;
                int32_t dw=total?static_cast<int32_t>((component<<8)/total):0;
                if(count==2)switch(p.reciprocal_corrections[alpha*256+da]) {
                    case 1:--sw;break;case 2:++sw;break;case 3:--dw;break;case 4:++dw;break;default:break;
                }
                for(unsigned c=0;c<3;++c) {
                    const uint32_t value=source[si+c]*static_cast<uint32_t>(sw)+destination[di+c]*static_cast<uint32_t>(dw);
                    destination[di+c]=uint8_t((value&65535)>>8);
                }
                destination[di+3]=uint8_t(total>>8);
            }
        }
    }
    return true;
}
class LayerChain final:public GpuPixelStorage {
    mutable std::mutex mutex_;
    mutable std::shared_ptr<GpuPixelStorage> base_,concrete_;
    mutable LayerCompositePixels layer_;
    size_t bytes_;
    size_t depth_;
    size_t retained_bytes_;
    // Capture ordered immutable values. A retained earlier result stays valid
    // when later commands replace a VM surface with a new chain node.
    void collect(std::shared_ptr<GpuPixelStorage>& base,std::vector<LayerCompositePixels>& layers) const {
        {std::lock_guard lock(mutex_);base=concrete_?concrete_:base_;if(!concrete_)layers.push_back(layer_);}
        while(layers.size()<256) {
            auto node=std::dynamic_pointer_cast<LayerChain>(base);if(!node)break;
            std::lock_guard lock(node->mutex_);
            if(node->concrete_){base=node->concrete_;break;}
            layers.push_back(node->layer_);base=node->base_;
        }
        std::reverse(layers.begin(),layers.end());
    }
public:
    LayerChain(LayerCompositePixels p,std::shared_ptr<GpuPixelStorage> base)
        :base_(std::move(base)),layer_(std::move(p)),bytes_(base_->size()),depth_(1),
         retained_bytes_(bytes_+layer_.source_storage->size()) {
        if(auto prior=std::dynamic_pointer_cast<LayerChain>(base_)) {
            depth_+=prior->depth_;retained_bytes_+=prior->retained_bytes_-bytes_;
        }
    }
    size_t size() const override{return bytes_;}
    bool compatible(const LayerCompositePixels& p) const {
        std::lock_guard lock(mutex_);
        return depth_<64 && retained_bytes_<=maximum_chain_bytes &&
            p.source_storage->size()<=maximum_chain_bytes-retained_bytes_ &&
            (concrete_ || (p.destination.stride==layer_.destination.stride && p.destination.format==layer_.destination.format));
    }
    bool read(std::span<uint8_t> out) const override {
        if(out.size()!=bytes_)return false;
        if(auto result=concrete_storage())return result->read(out);
        std::shared_ptr<GpuPixelStorage> base;std::vector<LayerCompositePixels> layers;
        collect(base,layers);
        if(!base->read(out))return false;
        for(const auto& p:layers)if(!scalar_layer(p,out))return false;
        return true;
    }
    std::shared_ptr<GpuPixelStorage> concrete_storage() const override {
        {std::lock_guard lock(mutex_);if(concrete_)return concrete_;}
        std::shared_ptr<GpuPixelStorage> base;std::vector<LayerCompositePixels> layers;
        collect(base,layers);
        auto result=layers.size()>1?compose_host_resident_layers(layers,base):
            layers.empty()?base:compose_host_resident_layer_immediate(layers.front(),base);
        if(!result)return {};
        std::lock_guard lock(mutex_);
        if(!concrete_){concrete_=std::move(result);base_.reset();layer_.source_storage.reset();}
        return concrete_;
    }
};
}
std::shared_ptr<GpuPixelStorage> deferred_host_layer(const LayerCompositePixels& p,std::shared_ptr<GpuPixelStorage> base) {
#if defined(__APPLE__)
    if(!base || !p.source_storage || base->size()>maximum_chain_bytes ||
        p.source_storage->size()>maximum_chain_bytes-base->size())return {};
    const char* forced=std::getenv("BGI_GPU");
    if(retain_cpu_pixel_copies() || (forced && (!std::strcmp(forced,"0") || !std::strcmp(forced,"1"))))return {};
    // Native buffers have already completed their uploads/decodes. Do not
    // eagerly materialize another pending source, or change non-Metal paths.
    if(!p.source_storage->native_handle("metal-buffer"))return {};
    if(auto chain=std::dynamic_pointer_cast<LayerChain>(base)) {
        if(!chain->compatible(p))return {};
    } else if(!base->native_handle("metal-buffer"))return {};
    return std::make_shared<LayerChain>(p,std::move(base));
#else
    (void)p;(void)base;return {};
#endif
}
}
