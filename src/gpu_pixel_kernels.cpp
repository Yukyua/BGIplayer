#include "bgiplayer/gpu_pixel_kernels.hpp"
#include "bgiplayer/gpu_bg_decode.hpp"
#include "bgiplayer/gpu_exact_pixel_ops.hpp"
#include "bgiplayer/gpu_pixel_cache.hpp"
#include "bgiplayer/layer_composite.hpp"
#include "bgiplayer/pixel_layer_chain.hpp"
#include "bgiplayer/debug.hpp"
#include "bgiplayer/sprite_scaled_alpha.hpp"
#include "bgiplayer/sprite_crossfade.hpp"
#include "bgiplayer/sprite_rotated_alpha.hpp"
#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <iostream>
#if !defined(__APPLE__) && !defined(__ANDROID__)
namespace bgiplayer {
struct GpuPixelKernels::Impl {};
bool GpuPixelKernels::background_decode_available() const {return false;}
std::shared_ptr<GpuPixelStorage> GpuPixelKernels::decode_background(const BgDecodePixels&) {return {};}
std::shared_ptr<GpuPixelStorage> GpuPixelKernels::resident_affine(const AffinePixels&,std::shared_ptr<GpuPixelStorage>) { return {}; }
std::shared_ptr<GpuPixelStorage> GpuPixelKernels::resident_effector_blur(const EffectorBlurPixels&,std::shared_ptr<GpuPixelStorage>) { return {}; }
std::shared_ptr<GpuPixelStorage> GpuPixelKernels::resident_effector_displacement(const EffectorDisplacementPixels&,std::shared_ptr<GpuPixelStorage>) { return {}; }
std::shared_ptr<GpuPixelStorage> GpuPixelKernels::resident_effector_vector(const EffectorVectorPixels&,std::shared_ptr<GpuPixelStorage>) { return {}; }
std::shared_ptr<GpuPixelStorage> GpuPixelKernels::resident_effector_transform(const EffectorTransformPixels&,std::shared_ptr<GpuPixelStorage>) { return {}; }
ResidentTemporalResult GpuPixelKernels::resident_effector_temporal(const EffectorTemporalPixels&) { return {}; }
std::shared_ptr<GpuPixelStorage> GpuPixelKernels::store_pixels(std::span<const uint8_t>) { return {}; }
PixelKernelResult GpuPixelKernels::pixel_transfer(const PixelTransferPixels&) { return {}; }
PixelKernelResult GpuPixelKernels::effector_blur(const EffectorBlurPixels&) { return {}; }
PixelKernelResult GpuPixelKernels::effector_displacement(const EffectorDisplacementPixels&) { return {}; }
PixelKernelResult GpuPixelKernels::effector_vector(const EffectorVectorPixels&) { return {}; }
PixelKernelResult GpuPixelKernels::effector_transform(const EffectorTransformPixels&) { return {}; }
PixelKernelResult GpuPixelKernels::effector_temporal(const EffectorTemporalPixels&) { return {}; }
PixelKernelResult GpuPixelKernels::affine(const AffinePixels&) { return {}; }
PixelKernelResult GpuPixelKernels::layer_composite(const LayerCompositePixels&) { return {}; }
PixelKernelResult GpuPixelKernels::layer_composite_batch(std::span<const LayerCompositePixels>) { return {}; }
PixelKernelResult GpuPixelKernels::background_mask(const BackgroundMaskPixels&) { return {}; }
std::shared_ptr<GpuPixelStorage> GpuPixelKernels::resident_background_mask(const BackgroundMaskPixels&,std::shared_ptr<GpuPixelStorage>) { return {}; }
GpuPixelKernels::GpuPixelKernels(bool) : impl_(std::make_unique<Impl>()) {}
GpuPixelKernels::~GpuPixelKernels() = default;
bool GpuPixelKernels::available() const { return false; }
std::string GpuPixelKernels::device_name() const { return "CPU"; }
PixelKernelResult GpuPixelKernels::scaled_alpha(const ScaledAlphaPixels& p) {
    const auto start=debug_enabled()?std::chrono::steady_clock::now():std::chrono::steady_clock::time_point{};
    const bool success=compose_scaled_alpha_bgra(p.destination,p.destination_width,p.destination_height,
        p.destination_stride,p.source,p.source_width,p.source_height,p.source_stride,
        p.x_q16,p.y_q16,p.origin_x_q16,p.origin_y_q16,p.scale_x_q16,p.scale_y_q16,p.parameter,p.filtered);
    const auto elapsed=debug_enabled()?std::chrono::steady_clock::now()-start:std::chrono::steady_clock::duration{};
    return {success,false,static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed).count()),0,0,0};
}
PixelKernelResult GpuPixelKernels::crossfade(const CrossfadePixels& p) {
    const auto start=debug_enabled()?std::chrono::steady_clock::now():std::chrono::steady_clock::time_point{};
    const bool success=blend_original_sprite_crossfade(p.destination,p.first,p.second,p.mix,p.opacity);
    const auto elapsed=debug_enabled()?std::chrono::steady_clock::now()-start:std::chrono::steady_clock::duration{};
    return {success,false,static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed).count()),0,0,0};
}
}
#endif

namespace bgiplayer {
#if !defined(__APPLE__)
std::vector<std::shared_ptr<GpuPixelStorage>> GpuPixelKernels::store_pixels_batch(std::span<const std::span<const uint8_t>> pixels) {
    std::vector<std::shared_ptr<GpuPixelStorage>> result;result.reserve(pixels.size());
    for(const auto bytes:pixels)result.push_back(store_pixels(bytes));
    return result;
}
#endif
namespace {
struct HostState {
    GpuPixelKernels cpu;
    std::unique_ptr<GpuPixelKernels> gpu;
    HostPixelKernelStatistics statistics;
};
HostState& state() { static thread_local HostState value; return value; }
bool choose_gpu(uint64_t pixels,uint64_t threshold) {
    const char* mode=std::getenv("BGI_GPU");
    if(mode && std::strcmp(mode,"0")==0)return false;
    return (mode && std::strcmp(mode,"1")==0) || pixels>=threshold;
}
GpuPixelKernels& backend(bool use_gpu) {
    auto& host=state();
    if(!use_gpu)return host.cpu;
    if(!host.gpu)host.gpu=std::make_unique<GpuPixelKernels>(true);
    return *host.gpu;
}
PixelKernelResult record(const char* kernel,PixelKernelResult result,uint64_t pixels) {
    if(!debug_enabled())return result;
    auto& stats=state().statistics;
    ++stats.calls;
    if(result.used_gpu)++stats.gpu_dispatches;else ++stats.cpu_calls;
    if(result.approximate)++stats.approximate_dispatches;
    if(debug_trace(DebugTrace::Gpu) && (stats.calls<=16 || stats.calls%256==0 ||
            (result.used_gpu && stats.gpu_dispatches<=16)))
        std::cout<<"GPU_KERNEL kind="<<kernel<<" pixels="<<pixels<<" used_gpu="<<result.used_gpu
                 <<" success="<<result.success<<" total_ns="<<result.total_ns
                 <<" approximate="<<result.approximate
                 <<" upload_ns="<<result.upload_ns<<" wait_ns="<<result.wait_ns
                 <<" download_ns="<<result.download_ns<<" calls="<<stats.calls
                 <<" gpu_dispatches="<<stats.gpu_dispatches<<" cpu_calls="<<stats.cpu_calls<<'\n';
    return result;
}
}
PixelKernelResult compose_host_scaled_alpha(const ScaledAlphaPixels& p) {
    if(fast_rendering_enabled() && p.scale_x_q16>32768U && p.scale_y_q16>32768U &&
            p.source_stride<=32764U && p.destination_stride<=2147483647U) {
        const auto matrix=inverse_sprite_affine_q16(p.x_q16,p.y_q16,p.origin_x_q16,p.origin_y_q16,
            0,p.scale_x_q16,p.scale_y_q16);
        if(matrix) {
            auto result=compose_host_fast_affine({p.destination,p.destination_width,p.destination_height,
                p.destination_stride,p.source,p.source_width,p.source_height,p.source_stride,
                *matrix,p.parameter,p.filtered,true});
            if(result.success)return result;
        }
    }
    const uint64_t pixels=uint64_t(p.destination_width)*p.destination_height;
    return record("scaled_alpha",backend(choose_gpu(pixels,p.filtered?512U*512U:1920U*1080U)).scaled_alpha(p),pixels);
}
PixelKernelResult compose_host_sprite_crossfade(const CrossfadePixels& p) {
    const uint64_t pixels=uint64_t(std::min(p.first.width,p.second.width))*std::min(p.first.height,p.second.height);
    return record("crossfade",backend(choose_gpu(pixels,512U*512U)).crossfade(p),pixels);
}
NativePixelContext host_native_pixel_context() {
#if defined(__ANDROID__)
    return backend(true).native_context();
#else
    return {};
#endif
}
bool host_background_decode_available() {
    try {return backend(true).background_decode_available();}
    catch(const std::exception&) {return false;}
}
std::shared_ptr<GpuPixelStorage> decode_host_background(const BgDecodePixels& pixels) {
    if(!gpu_bg_decode_enabled(uint64_t(pixels.width)*pixels.height) || !valid_gpu_bg_decode(pixels))return {};
    const bool trace=debug_trace(DebugTrace::GpuFrames);
    const auto start=trace?std::chrono::steady_clock::now():std::chrono::steady_clock::time_point{};
    std::shared_ptr<GpuPixelStorage> result;
    try {result=backend(true).decode_background(pixels);}
    catch(const std::exception&) {}
    if(result && result->size()!=uint64_t(pixels.width)*pixels.height*4)result.reset();
    if(!result) {
        static thread_local bool warned=false;
        if(!warned){warned=true;std::cerr<<"warning: GPU_BG_DECODE_FALLBACK GPU transform unavailable or rejected; original CPU decoder selected\n";}
    }
    if(trace)std::cerr<<"GPU_BG_DECODE width="<<pixels.width<<" height="<<pixels.height
        <<" success="<<bool(result)<<" resident_bytes="<<(result?result->size():0)
        <<" total_ns="<<std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now()-start).count()<<'\n';
    return result;
}
HostPixelKernelStatistics host_pixel_kernel_statistics() { return state().statistics; }
PixelKernelResult compose_host_fast_affine(const AffinePixels& p) {
    if(!fast_rendering_enabled() || !choose_gpu(uint64_t(p.destination_width)*p.destination_height,
            p.filtered?256U*256U:512U*512U))return {};
    auto result=backend(true).affine(p);
    return result.success?record("affine_fast",result,uint64_t(p.destination_width)*p.destination_height):result;
}
PixelKernelResult compose_host_fast_background_mask(const BackgroundMaskPixels& p) {
    if(p.left>=p.right || p.top>=p.bottom)return {};
    const uint64_t pixels=uint64_t(p.right-p.left)*(p.bottom-p.top);
    if(!fast_rendering_enabled() || !choose_gpu(pixels,1024U*768U))return {};
    auto result=backend(true).background_mask(p);
    return result.success?record("background_mask",result,pixels):result;
}
std::shared_ptr<GpuPixelStorage> compose_host_resident_background_mask(const BackgroundMaskPixels& p,
        std::shared_ptr<GpuPixelStorage> destination) {
    if(p.left>=p.right || p.top>=p.bottom || !destination || !p.source_storage || !p.mask_storage)return {};
    const uint64_t pixels=uint64_t(p.right-p.left)*(p.bottom-p.top);
    if(!choose_gpu(pixels,16384U))return {};
    const auto start=debug_enabled()?std::chrono::steady_clock::now():std::chrono::steady_clock::time_point{};
    auto result=backend(true).resident_background_mask(p,std::move(destination));
    if(result)record("resident_background_mask",{true,true,debug_enabled()?static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now()-start).count()):0},pixels);
    return result;
}

PixelKernelResult compose_host_layer_composite(const LayerCompositePixels& p) {
    const uint64_t pixels=uint64_t(p.destination.width)*p.destination.height;
    if(!choose_gpu(pixels,p.source_storage?16384U:512U*512U))return {};
    auto result=backend(true).layer_composite(p);
    return result.success?record("layer_composite",result,pixels):result;
}
bool valid_layer_composite_batch(std::span<const LayerCompositePixels> layers) {
    if(layers.size()<2 || layers.size()>256)return false;
    const auto& first=layers.front();
    const auto valid=[](const GlyphBitmapView& v,size_t bytes) {
        return v.width && v.height && v.bytes_per_pixel==4 && bytes<=UINT32_MAX &&
            v.byte_offset%4==0 && v.stride%4==0 && v.stride>=uint64_t(v.width)*4 &&
            uint64_t(v.byte_offset)+uint64_t(v.height-1)*v.stride+uint64_t(v.width)*4<=bytes;
    };
    for(const auto& p:layers) {
        if(!p.source_storage || !p.source.pixels.empty() || p.source.format!=2 ||
                (p.destination.format!=1 && p.destination.format!=2) ||
                p.destination.format!=first.destination.format || p.destination.stride!=first.destination.stride ||
                p.destination.pixels.data()!=first.destination.pixels.data() ||
                p.destination.pixels.size()!=first.destination.pixels.size() ||
                p.reciprocal_corrections.size()!=65536 ||
                p.reciprocal_corrections.data()!=first.reciprocal_corrections.data() ||
                p.destination.width!=p.source.width || p.destination.height!=p.source.height ||
                !valid(p.destination,p.destination.pixels.size()) || !valid(p.source,p.source_storage->size()))return false;
    }
    return true;
}
PixelKernelResult compose_host_layer_composite_batch(std::span<const LayerCompositePixels> layers) {
    if(!choose_gpu(0,0) || !valid_layer_composite_batch(layers))return {};
    uint64_t pixels=0;for(const auto& p:layers)pixels+=uint64_t(p.destination.width)*p.destination.height;
    const auto result=backend(true).layer_composite_batch(layers);
    return result.success?record("layer_batch",result,pixels):result;
}

#if !defined(__APPLE__)
std::shared_ptr<GpuPixelStorage> GpuPixelKernels::resident_transfer(const PixelTransferPixels&,std::shared_ptr<GpuPixelStorage>) { return {}; }
std::shared_ptr<GpuPixelStorage> GpuPixelKernels::resident_layer(const LayerCompositePixels&,std::shared_ptr<GpuPixelStorage>) { return {}; }
std::shared_ptr<GpuPixelStorage> GpuPixelKernels::resident_layers(std::span<const LayerCompositePixels>,std::shared_ptr<GpuPixelStorage>) { return {}; }
std::shared_ptr<GpuPixelStorage> GpuPixelKernels::filled_pixels(size_t,uint32_t) { return {}; }
#endif
namespace {
std::array<uint64_t,12> resident_view_arguments(const GlyphBitmapView& d,const GlyphBitmapView& s) {
    return {d.byte_offset,d.stride,d.width,d.height,d.format,d.bytes_per_pixel,
        s.byte_offset,s.stride,s.width,s.height,s.format,s.bytes_per_pixel};
}
bool cacheable_resident_views(const GlyphBitmapView& d,const GlyphBitmapView& s,
        const std::shared_ptr<GpuPixelStorage>& destination,const std::shared_ptr<GpuPixelStorage>& source) {
    const auto valid=[](const GlyphBitmapView& v,size_t bytes) {
        return v.pixels.empty() && v.width && v.height && v.bytes_per_pixel==4 &&
            (v.format==1 || v.format==2) && bytes<=UINT32_MAX && v.stride>=uint64_t(v.width)*4 &&
            uint64_t(v.byte_offset)+uint64_t(v.height-1)*v.stride+uint64_t(v.width)*4<=bytes;
    };
    return destination && source && valid(d,destination->size()) && valid(s,source->size()) &&
        d.width==s.width && d.height==s.height;
}
bool original_corrections(std::span<const uint8_t> values) {
    const auto original=original_layer_reciprocal_corrections();
    return values.size()==original.size() && values.data()==original.data();
}
}
std::shared_ptr<GpuPixelStorage> compose_host_resident_transfer(const PixelTransferPixels& p,std::shared_ptr<GpuPixelStorage> destination) {
    if(!destination || !choose_gpu(destination->size()/4,65536))return {};
    const bool memo=cacheable_resident_views(p.destination,p.source,destination,p.source_storage) && p.parameter<=256;
    const std::array inputs{p.source_storage,destination};
    const auto views=resident_view_arguments(p.destination,p.source);
    std::array<uint64_t,15> arguments{};std::copy(views.begin(),views.end(),arguments.begin());
    arguments[12]=static_cast<uint32_t>(p.operation);arguments[13]=p.parameter;arguments[14]=p.color;
    if(memo)if(auto cached=find_gpu_pixel_cache("resident_transfer/v1",inputs,arguments))return cached;
    const auto start=debug_enabled()?std::chrono::steady_clock::now():std::chrono::steady_clock::time_point{};
    auto result=backend(true).resident_transfer(p,std::move(destination));
    if(result && result!=p.source_storage)record("resident_transfer",{true,true,debug_enabled()?static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now()-start).count()):0},
        uint64_t(p.destination.width)*p.destination.height);
    if(memo && result)store_gpu_pixel_cache("resident_transfer/v1",inputs,arguments,result);
    return result;
}
std::shared_ptr<GpuPixelStorage> compose_host_resident_layer(const LayerCompositePixels& p,std::shared_ptr<GpuPixelStorage> destination) {
    if(destination && choose_gpu(destination->size()/4,65536) &&
        cacheable_resident_views(p.destination,p.source,destination,p.source_storage) &&
        p.source.format==2 && original_corrections(p.reciprocal_corrections)) {
        const std::array inputs{p.source_storage,destination};
        const auto arguments=resident_view_arguments(p.destination,p.source);
        // Keep lazy values separate from their concrete evaluator's cache:
        // evaluating one node must never look itself up as its own result.
        if(auto cached=find_gpu_pixel_cache("resident_layer/deferred/v1",inputs,arguments))return cached;
        if(auto deferred=deferred_host_layer(p,destination)) {
            store_gpu_pixel_cache("resident_layer/deferred/v1",inputs,arguments,deferred);return deferred;
        }
    }
    return compose_host_resident_layer_immediate(p,std::move(destination));
}
std::shared_ptr<GpuPixelStorage> compose_host_resident_layer_immediate(const LayerCompositePixels& p,std::shared_ptr<GpuPixelStorage> destination) {
    if(!destination || !choose_gpu(destination->size()/4,65536))return {};
    const bool memo=cacheable_resident_views(p.destination,p.source,destination,p.source_storage) &&
        p.source.format==2 && original_corrections(p.reciprocal_corrections);
    const std::array inputs{p.source_storage,destination};
    const auto arguments=resident_view_arguments(p.destination,p.source);
    if(memo)if(auto cached=find_gpu_pixel_cache("resident_layer/original-rcp/v1",inputs,arguments))return cached;
    const auto start=debug_enabled()?std::chrono::steady_clock::now():std::chrono::steady_clock::time_point{};
    auto result=backend(true).resident_layer(p,std::move(destination));
    if(result)record("resident_layer",{true,true,debug_enabled()?static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now()-start).count()):0},
        uint64_t(p.destination.width)*p.destination.height);
    if(memo && result)store_gpu_pixel_cache("resident_layer/original-rcp/v1",inputs,arguments,result);
    return result;
}

std::shared_ptr<GpuPixelStorage> compose_host_resident_layers(std::span<const LayerCompositePixels> layers,std::shared_ptr<GpuPixelStorage> destination) {
    // The ordinary ordered-layer batch is already admitted at any area.
    // Keep its resident equivalent on GPU rather than read back small windows.
    if(!destination || !choose_gpu(0,0))return {};
    if(layers.empty())return destination;
    bool memo=layers.size()>=2 && layers.size()<=256;
    std::vector<std::shared_ptr<GpuPixelStorage>> inputs;
    std::vector<uint64_t> arguments;
    if(memo) {
        inputs.reserve(layers.size()+1);inputs.push_back(destination);
        arguments.reserve(layers.size()*12+1);arguments.push_back(layers.size());
        for(const auto& layer:layers) {
            if(!cacheable_resident_views(layer.destination,layer.source,destination,layer.source_storage) ||
                    layer.source.format!=2 || !original_corrections(layer.reciprocal_corrections)){memo=false;break;}
            inputs.push_back(layer.source_storage);
            const auto views=resident_view_arguments(layer.destination,layer.source);
            arguments.insert(arguments.end(),views.begin(),views.end());
        }
    }
    if(memo)if(auto cached=find_gpu_pixel_cache("resident_layers/original-rcp/v1",inputs,arguments))return cached;
    const auto start=debug_enabled()?std::chrono::steady_clock::now():std::chrono::steady_clock::time_point{};
    auto result=backend(true).resident_layers(layers,std::move(destination));
    if(result) {
        uint64_t pixels=0;for(const auto& layer:layers)pixels+=uint64_t(layer.destination.width)*layer.destination.height;
        record("resident_layers",{true,true,debug_enabled()?static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now()-start).count()):0},pixels);
    }
    if(memo && result)store_gpu_pixel_cache("resident_layers/original-rcp/v1",inputs,arguments,result);
    return result;
}
std::shared_ptr<GpuPixelStorage> store_host_filled_pixels(size_t bytes,uint32_t value) {
    if(retain_cpu_pixel_copies() || !choose_gpu(bytes/4,65536))return {};
    const std::array<uint64_t,2> arguments{bytes,value};
    if(auto cached=find_gpu_pixel_cache("filled_pixels/v1",{},arguments))return cached;
    auto result=backend(true).filled_pixels(bytes,value);
    if(result)store_gpu_pixel_cache("filled_pixels/v1",{},arguments,result);
    return result;
}

bool valid_pixel_transfer(const PixelTransferPixels& p) {
    const auto valid=[](const GlyphBitmapView& v,size_t size) {
        return v.width && v.height && v.bytes_per_pixel==4 && (v.format==1 || v.format==2) &&
            size<=UINT32_MAX && v.stride>=uint64_t(v.width)*4 &&
            uint64_t(v.byte_offset)+uint64_t(v.height-1)*v.stride+uint64_t(v.width)*4<=size;
    };
    if(!valid(p.destination,p.destination.pixels.size()) || p.parameter>256)return false;
    if(p.operation==PixelTransferOperation::Clear)return true;
    if(p.operation==PixelTransferOperation::ColorFilter)return p.destination.format==1;
    if(!valid(p.source,p.source_storage?p.source_storage->size():p.source.pixels.size()) || p.source.width!=p.destination.width || p.source.height!=p.destination.height)return false;
    const uintptr_t a=reinterpret_cast<uintptr_t>(p.destination.pixels.data()),
                    b=reinterpret_cast<uintptr_t>(p.source.pixels.data());
    if(!p.source_storage && (a<=b?b-a<p.destination.pixels.size():a-b<p.source.pixels.size()))return false;
    if(p.source_storage && !p.source.pixels.empty())return false;
    switch(p.operation) {
        case PixelTransferOperation::Copy:return true;
        case PixelTransferOperation::FadeSource:
        case PixelTransferOperation::BlendOpaque:return p.destination.format==1 && p.source.format==1;
        case PixelTransferOperation::BlendAlpha:return p.destination.format==1 && p.source.format==2 && p.parameter>0 && p.parameter<256;
        default:return false;
    }
}
PixelKernelResult compose_host_pixel_transfer(const PixelTransferPixels& p) {
    const uint64_t pixels=uint64_t(p.destination.width)*p.destination.height;
    if(!choose_gpu(pixels,p.source_storage?65536U:512U*512U))return {};
    const auto result=backend(true).pixel_transfer(p);
    constexpr const char* names[]={"copy","source_fade","opaque_opacity","color_filter","alpha_opacity","clear"};
    return result.success?record(names[static_cast<uint32_t>(p.operation)],result,pixels):result;
}

std::shared_ptr<GpuPixelStorage> store_host_pixel_storage(std::span<const uint8_t> pixels) {
    if(retain_cpu_pixel_copies() || pixels.empty())return {};
    return backend(true).store_pixels(pixels);
}
std::vector<std::shared_ptr<GpuPixelStorage>> store_host_pixel_storage_batch(std::span<const std::span<const uint8_t>> pixels) {
    if(retain_cpu_pixel_copies())return {};
    return backend(true).store_pixels_batch(pixels);
}

bool valid_resident_affine(const AffinePixels& p,const std::shared_ptr<GpuPixelStorage>& destination) {
    const auto valid=[](size_t bytes,uint32_t byte_offset,uint32_t width,uint32_t height,uint32_t stride) {
        return width && height && width<=32767 && height<=32767 && stride%4==0 && byte_offset%4==0 &&
            stride>=uint64_t(width)*4 && bytes<=UINT32_MAX &&
            uint64_t(byte_offset)+uint64_t(height-1)*stride+uint64_t(width)*4<=bytes;
    };
    return destination && p.source_storage && p.destination.empty() && p.source.empty() && p.parameter<=256 &&
        valid(destination->size(),p.destination_byte_offset,p.destination_width,p.destination_height,p.destination_stride) &&
        valid(p.source_storage->size(),0,p.source_width,p.source_height,p.source_stride);
}
bool valid_resident_effector_blur(const EffectorBlurPixels& p,const std::shared_ptr<GpuPixelStorage>& destination) {
    const auto valid=[](const GlyphBitmapView& v,size_t bytes) {
        return v.pixels.empty() && (v.format==1 || v.format==2) && v.bytes_per_pixel==4 &&
            v.width && v.height && bytes<=UINT32_MAX && v.stride>=uint64_t(v.width)*4 &&
            uint64_t(v.byte_offset)+uint64_t(v.height-1)*v.stride+uint64_t(v.width)*4<=bytes;
    };
    return destination && p.source_storage && p.radius<=256 && p.selector<=5 &&
        p.destination.width==p.source.width && p.destination.height==p.source.height &&
        p.destination.format==p.source.format && valid(p.destination,destination->size()) &&
        valid(p.source,p.source_storage->size());
}
std::shared_ptr<GpuPixelStorage> compose_host_resident_affine(const AffinePixels& p,std::shared_ptr<GpuPixelStorage> destination) {
    const uint64_t pixels=uint64_t(p.destination_width)*p.destination_height;
    if(!fast_rendering_enabled() || !choose_gpu(pixels,p.filtered?256U*256U:512U*512U) ||
            !valid_resident_affine(p,destination))return {};
    const std::array inputs{p.source_storage,destination};
    const std::array<uint64_t,16> arguments{p.destination_width,p.destination_height,p.destination_stride,
        p.source_width,p.source_height,p.source_stride,uint32_t(p.matrix[0]),uint32_t(p.matrix[1]),
        uint32_t(p.matrix[2]),uint32_t(p.matrix[3]),uint32_t(p.matrix[4]),uint32_t(p.matrix[5]),
        p.parameter,p.filtered,p.blend_alpha,p.destination_byte_offset};
    if(auto cached=find_gpu_pixel_cache("resident_affine/v1",inputs,arguments))return cached;
    const auto start=debug_enabled()?std::chrono::steady_clock::now():std::chrono::steady_clock::time_point{};
    auto result=backend(true).resident_affine(p,std::move(destination));
    if(result)record("resident_affine",{true,true,debug_enabled()?static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now()-start).count()):0,0,0,0,true},pixels);
    if(result)store_gpu_pixel_cache("resident_affine/v1",inputs,arguments,result);
    return result;
}
std::shared_ptr<GpuPixelStorage> compose_host_resident_effector_blur(const EffectorBlurPixels& p,std::shared_ptr<GpuPixelStorage> destination) {
    const uint64_t pixels=uint64_t(p.destination.width)*p.destination.height;
    if(!choose_gpu(pixels,256U*256U) || !valid_resident_effector_blur(p,destination))return {};
    const bool complete=p.destination.byte_offset==0 &&
        p.destination.stride==uint64_t(p.destination.width)*4 &&
        destination->size()==uint64_t(p.destination.stride)*p.destination.height;
    const std::array owners{p.source_storage,destination};
    // In the complete same-owner case the source key also validates the
    // destination owner. Other views retain destination identity, including
    // complete views with an unrelated (potentially unsupported) owner.
    const auto inputs=std::span<const std::shared_ptr<GpuPixelStorage>>(owners).first(
        complete && destination==p.source_storage?1U:2U);
    const std::array<uint64_t,14> arguments{p.destination.byte_offset,p.destination.stride,
        p.destination.width,p.destination.height,p.destination.format,p.destination.bytes_per_pixel,
        p.source.byte_offset,p.source.stride,p.source.width,p.source.height,p.source.format,p.source.bytes_per_pixel,
        p.radius,p.selector};
    if(auto cached=find_gpu_pixel_cache("resident_effector_blur/v1",inputs,arguments))return cached;
    const auto previous=destination;
    const auto start=debug_enabled()?std::chrono::steady_clock::now():std::chrono::steady_clock::time_point{};
    auto result=backend(true).resident_effector_blur(p,std::move(destination));
    if(result && result!=previous)record("resident_effector_blur",{true,true,debug_enabled()?static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now()-start).count()):0},pixels);
    if(result && result!=previous)store_gpu_pixel_cache("resident_effector_blur/v1",inputs,arguments,result);
    return result;
}
bool valid_effector_blur(const EffectorBlurPixels& p) {
    const auto valid=[](const GlyphBitmapView& v) {
        return (v.format==1 || v.format==2) && v.bytes_per_pixel==4 && v.width && v.height &&
            v.pixels.size()<=UINT32_MAX && v.stride>=uint64_t(v.width)*4 &&
            uint64_t(v.byte_offset)+uint64_t(v.height-1)*v.stride+uint64_t(v.width)*4<=v.pixels.size();
    };
    return !p.source_storage && valid(p.destination) && valid(p.source) && p.destination.format==p.source.format &&
        p.destination.width==p.source.width && p.destination.height==p.source.height && p.radius<=256 && p.selector<=5;
}
PixelKernelResult compose_host_effector_blur(const EffectorBlurPixels& p) {
    const uint64_t pixels=uint64_t(p.destination.width)*p.destination.height;
    if(!choose_gpu(pixels,256U*256U))return {};
    const auto result=backend(true).effector_blur(p);
    return result.success?record("effector_blur",result,pixels):result;
}
bool valid_effector_displacement(const EffectorDisplacementPixels& p) {
    const auto valid=[](const GlyphBitmapView& v) {
        return v.bytes_per_pixel==4 && v.width && v.height && v.pixels.size()<=UINT32_MAX &&
            v.stride>=uint64_t(v.width)*4 && uint64_t(v.byte_offset)+uint64_t(v.height-1)*v.stride+uint64_t(v.width)*4<=v.pixels.size();
    };
    if(!valid(p.destination) || !valid(p.source) || !valid(p.first) || p.strength>256 ||
            p.source.format!=p.destination.format || (p.source.format!=1 && p.source.format!=2) || p.first.format!=4 ||
            p.first.width<p.destination.width || p.first.height<p.destination.height)return false;
    if(!p.second && p.strength==0 && (p.source.width!=p.destination.width || p.source.height!=p.destination.height))return false;
    if(p.second && (!valid(*p.second) || p.second->format!=4 || p.second->width!=p.first.width || p.second->height!=p.first.height))return false;
    const auto overlap=[](auto a,auto b) {
        const auto x=reinterpret_cast<uintptr_t>(a.data()),y=reinterpret_cast<uintptr_t>(b.data());
        return x<=y?y-x<a.size():x-y<b.size();
    };
    return !overlap(p.destination.pixels,p.source.pixels) && !overlap(p.destination.pixels,p.first.pixels) &&
        (!p.second || !overlap(p.destination.pixels,p.second->pixels));
}
PixelKernelResult compose_host_effector_displacement(const EffectorDisplacementPixels& p) {
    const uint64_t pixels=uint64_t(p.destination.width)*p.destination.height;
    if(!choose_gpu(pixels,256U*256U))return {};
    const auto result=backend(true).effector_displacement(p);
    return result.success?record("effector_displacement",result,pixels):result;
}
bool valid_effector_vector(const EffectorVectorPixels& p) {
    const auto valid=[](const GlyphBitmapView& v,uint32_t bpp) {
        return v.bytes_per_pixel==bpp && v.width && v.height && v.pixels.size()<=UINT32_MAX &&
            v.stride>=uint64_t(v.width)*bpp && uint64_t(v.byte_offset)+uint64_t(v.height-1)*v.stride+uint64_t(v.width)*bpp<=v.pixels.size();
    };
    if(!valid(p.destination,4) || !valid(p.source,4) || !valid(p.normal,6) || p.coefficients.empty() ||
            p.coefficients.size()>UINT32_MAX/4 || p.source.format!=p.destination.format || (p.source.format!=1 && p.source.format!=2) ||
            p.normal.format!=6 || p.destination.width!=p.source.width || p.destination.height!=p.source.height ||
            p.normal.width!=p.source.width || p.normal.height!=p.source.height)return false;
    if(!p.rectangular_bounds && (p.source.stride%4 || p.source.stride/4>65535 ||
            uint64_t(p.source.byte_offset)+uint64_t(p.source.stride)*p.source.height>p.source.pixels.size()))return false;
    const auto overlap=[](auto a,auto b) {
        const auto x=reinterpret_cast<uintptr_t>(a.data()),y=reinterpret_cast<uintptr_t>(b.data());
        return x<=y?y-x<a.size():x-y<b.size();
    };
    if(overlap(p.destination.pixels,p.source.pixels) || overlap(p.destination.pixels,p.normal.pixels) ||
            overlap(p.destination.pixels,std::as_bytes(p.coefficients)))return false;
    if(p.coefficients.size()<65536)for(uint32_t y=0;y<p.normal.height;++y)for(uint32_t x=0;x<p.normal.width;++x) {
        const auto at=p.normal.byte_offset+uint64_t(y)*p.normal.stride+uint64_t(x)*6+4;
        if((uint32_t(p.normal.pixels[at])|(uint32_t(p.normal.pixels[at+1])<<8))>=p.coefficients.size())return false;
    }
    return true;
}
PixelKernelResult compose_host_effector_vector(const EffectorVectorPixels& p) {
    const uint64_t pixels=uint64_t(p.destination.width)*p.destination.height;
    if(!choose_gpu(pixels,256U*256U))return {};
    const auto result=backend(true).effector_vector(p);
    return result.success?record("effector_vector",result,pixels):result;
}
bool valid_effector_transform(const EffectorTransformPixels& p) {
    if(!p.bilinear && (p.source.width>32767 || p.source.height>32767 || p.source.stride>131068 ||
            p.source.stride%4 || p.destination.stride%4))return false;
    const auto valid=[](const GlyphBitmapView& v) {
        return v.bytes_per_pixel==4 && v.width && v.height && v.pixels.size()<=UINT32_MAX &&
            v.stride>=uint64_t(v.width)*4 && uint64_t(v.byte_offset)+uint64_t(v.height-1)*v.stride+uint64_t(v.width)*4<=v.pixels.size();
    };
    const auto d=reinterpret_cast<uintptr_t>(p.destination.pixels.data()),s=reinterpret_cast<uintptr_t>(p.source.pixels.data());
    return valid(p.destination) && valid(p.source) && p.destination.format==p.source.format &&
        (p.source.format==1 || p.source.format==2) && !(d<=s?s-d<p.destination.pixels.size():d-s<p.source.pixels.size());
}
PixelKernelResult compose_host_effector_transform(const EffectorTransformPixels& p) {
    const uint64_t pixels=uint64_t(p.destination.width)*p.destination.height;
    if(!choose_gpu(pixels,256U*256U))return {};
    const auto result=backend(true).effector_transform(p);
    return result.success?record("effector_transform",result,pixels):result;
}
bool valid_effector_temporal(const EffectorTemporalPixels& p) {
    const auto valid=[](const GlyphBitmapView& v) {
        return v.bytes_per_pixel==4 && v.width && v.height && v.pixels.size()<=UINT32_MAX &&
            v.stride>=uint64_t(v.width)*4 && uint64_t(v.byte_offset)+uint64_t(v.height-1)*v.stride+uint64_t(v.width)*4<=v.pixels.size();
    };
    const auto s=reinterpret_cast<uintptr_t>(p.scene.pixels.data()),h=reinterpret_cast<uintptr_t>(p.history.pixels.data());
    return valid(p.scene) && valid(p.history) && p.scene.format==p.history.format && (p.scene.format==1 || p.scene.format==2) &&
        p.history.width<=p.scene.width && p.history.height<=p.scene.height &&
        p.history.stride>=uint64_t(p.scene.width)*4 &&
        uint64_t(p.history.byte_offset)+uint64_t(p.scene.height-1)*p.history.stride+uint64_t(p.scene.width)*4<=p.history.pixels.size() &&
        !(s<=h?h-s<p.scene.pixels.size():s-h<p.history.pixels.size());
}
PixelKernelResult compose_host_effector_temporal(const EffectorTemporalPixels& p) {
    const uint64_t pixels=uint64_t(p.scene.width)*p.scene.height;
    if(!choose_gpu(pixels,256U*256U))return {};
    const auto result=backend(true).effector_temporal(p);
    return result.success?record("effector_temporal",result,pixels):result;
}
bool valid_resident_effector_displacement(const EffectorDisplacementPixels& p,const std::shared_ptr<GpuPixelStorage>& destination) {
    const auto valid=[](const GlyphBitmapView& v,size_t bytes) {
        return v.pixels.empty() && v.bytes_per_pixel==4 && v.width && v.height && bytes<=UINT32_MAX &&
            v.stride>=uint64_t(v.width)*4 && uint64_t(v.byte_offset)+uint64_t(v.height-1)*v.stride+uint64_t(v.width)*4<=bytes;
    };
    if(!destination || !p.source_storage || !p.first_storage ||
            !valid(p.destination,destination->size()) || !valid(p.source,p.source_storage->size()) ||
            !valid(p.first,p.first_storage->size()) || p.strength>256 ||
            p.source.format!=p.destination.format || (p.source.format!=1 && p.source.format!=2) || p.first.format!=4 ||
            p.first.width<p.destination.width || p.first.height<p.destination.height)return false;
    if(!p.second && p.strength==0 && (p.source.width!=p.destination.width || p.source.height!=p.destination.height))return false;
    if(p.second && (!p.second_storage || !valid(*p.second,p.second_storage->size()) ||
            p.second->format!=4 || p.second->width!=p.first.width || p.second->height!=p.first.height))return false;
    return true;
}
std::shared_ptr<GpuPixelStorage> compose_host_resident_effector_displacement(const EffectorDisplacementPixels& p,std::shared_ptr<GpuPixelStorage> destination) {
    const uint64_t pixels=uint64_t(p.destination.width)*p.destination.height;
    if(!choose_gpu(pixels,256U*256U) || !valid_resident_effector_displacement(p,destination))return {};
    const auto start=debug_enabled()?std::chrono::steady_clock::now():std::chrono::steady_clock::time_point{};
    auto result=backend(true).resident_effector_displacement(p,std::move(destination));
    if(result)record("resident_effector_displacement",{true,true,debug_enabled()?static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now()-start).count()):0},pixels);
    return result;
}
bool valid_resident_effector_vector(const EffectorVectorPixels& p,const std::shared_ptr<GpuPixelStorage>& destination) {
    const auto valid=[](const GlyphBitmapView& v,size_t bytes,uint32_t bpp) {
        return v.pixels.empty() && v.bytes_per_pixel==bpp && v.width && v.height && bytes<=UINT32_MAX &&
            v.stride>=uint64_t(v.width)*bpp && uint64_t(v.byte_offset)+uint64_t(v.height-1)*v.stride+uint64_t(v.width)*bpp<=bytes;
    };
    if(!destination || !p.source_storage || !p.normal_storage ||
            !valid(p.destination,destination->size(),4) || !valid(p.source,p.source_storage->size(),4) ||
            !valid(p.normal,p.normal_storage->size(),6) || p.coefficients.empty() ||
            p.coefficients.size()>UINT32_MAX/4 || p.source.format!=p.destination.format ||
            (p.source.format!=1 && p.source.format!=2) || p.normal.format!=6 ||
            p.destination.width!=p.source.width || p.destination.height!=p.source.height ||
            p.normal.width!=p.source.width || p.normal.height!=p.source.height)return false;
    if(!p.rectangular_bounds && (p.source.stride%4 || p.source.stride/4>65535 ||
            uint64_t(p.source.byte_offset)+uint64_t(p.source.stride)*p.source.height>p.source_storage->size()))return false;
    if(p.coefficients.size()<65536) {
        // Cache max normal-map index per immutable GpuPixelStorage (weak_ptr prevents ABA).
        struct NormalMaxCache {
            std::weak_ptr<GpuPixelStorage> storage;
            uint32_t byte_offset=0,stride=0,width=0,height=0,max_index=0;
        };
        static thread_local std::array<NormalMaxCache,4> cache{};
        static thread_local size_t next_slot=0;
        std::optional<uint32_t> max_index;
        for(const auto& entry:cache) {
            if(auto locked=entry.storage.lock(); locked==p.normal_storage &&
                    entry.byte_offset==p.normal.byte_offset && entry.stride==p.normal.stride &&
                    entry.width==p.normal.width && entry.height==p.normal.height) {
                max_index=entry.max_index;break;
            }
        }
        if(!max_index) {
            const uint8_t* mapped=p.normal_storage->mapped_bytes();
            if(!mapped)return false;
            uint32_t found=0;
            for(uint32_t y=0;y<p.normal.height;++y) {
                const uint8_t* row=mapped+p.normal.byte_offset+uint64_t(y)*p.normal.stride;
                for(uint32_t x=0;x<p.normal.width;++x) {
                    const uint32_t idx=uint32_t(row[uint64_t(x)*6+4])|(uint32_t(row[uint64_t(x)*6+5])<<8);
                    if(idx>found)found=idx;
                }
            }
            cache[next_slot]={p.normal_storage,p.normal.byte_offset,p.normal.stride,p.normal.width,p.normal.height,found};
            next_slot=(next_slot+1)%cache.size();
            max_index=found;
        }
        if(*max_index>=p.coefficients.size())return false;
    }
    return true;
}
std::shared_ptr<GpuPixelStorage> compose_host_resident_effector_vector(const EffectorVectorPixels& p,std::shared_ptr<GpuPixelStorage> destination) {
    const uint64_t pixels=uint64_t(p.destination.width)*p.destination.height;
    if(!choose_gpu(pixels,256U*256U) || !valid_resident_effector_vector(p,destination))return {};
    const auto start=debug_enabled()?std::chrono::steady_clock::now():std::chrono::steady_clock::time_point{};
    auto result=backend(true).resident_effector_vector(p,std::move(destination));
    if(result)record("resident_effector_vector",{true,true,debug_enabled()?static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now()-start).count()):0},pixels);
    return result;
}
bool valid_resident_effector_transform(const EffectorTransformPixels& p,const std::shared_ptr<GpuPixelStorage>& destination) {
    if(!p.bilinear && (p.source.width>32767 || p.source.height>32767 || p.source.stride>131068 ||
            p.source.stride%4 || p.destination.stride%4))return false;
    const auto valid=[](const GlyphBitmapView& v,size_t bytes) {
        return v.pixels.empty() && v.bytes_per_pixel==4 && v.width && v.height && bytes<=UINT32_MAX &&
            v.stride>=uint64_t(v.width)*4 && uint64_t(v.byte_offset)+uint64_t(v.height-1)*v.stride+uint64_t(v.width)*4<=bytes;
    };
    return destination && p.source_storage && valid(p.destination,destination->size()) &&
        valid(p.source,p.source_storage->size()) && p.destination.format==p.source.format &&
        (p.source.format==1 || p.source.format==2);
}
std::shared_ptr<GpuPixelStorage> compose_host_resident_effector_transform(const EffectorTransformPixels& p,std::shared_ptr<GpuPixelStorage> destination) {
    const uint64_t pixels=uint64_t(p.destination.width)*p.destination.height;
    if(!choose_gpu(pixels,256U*256U) || !valid_resident_effector_transform(p,destination))return {};
    const auto start=debug_enabled()?std::chrono::steady_clock::now():std::chrono::steady_clock::time_point{};
    auto result=backend(true).resident_effector_transform(p,std::move(destination));
    if(result)record("resident_effector_transform",{true,true,debug_enabled()?static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now()-start).count()):0},pixels);
    return result;
}
bool valid_resident_effector_temporal(const EffectorTemporalPixels& p) {
    const auto valid=[](const GlyphBitmapView& v,size_t bytes) {
        return v.pixels.empty() && v.bytes_per_pixel==4 && v.width && v.height && bytes<=UINT32_MAX &&
            v.stride>=uint64_t(v.width)*4 && uint64_t(v.byte_offset)+uint64_t(v.height-1)*v.stride+uint64_t(v.width)*4<=bytes;
    };
    return p.scene_storage && p.history_storage &&
        valid(p.scene,p.scene_storage->size()) && valid(p.history,p.history_storage->size()) &&
        p.scene.format==p.history.format && (p.scene.format==1 || p.scene.format==2) &&
        p.history.width<=p.scene.width && p.history.height<=p.scene.height &&
        p.history.stride>=uint64_t(p.scene.width)*4 &&
        uint64_t(p.history.byte_offset)+uint64_t(p.scene.height-1)*p.history.stride+uint64_t(p.scene.width)*4<=p.history_storage->size();
}
ResidentTemporalResult compose_host_resident_effector_temporal(const EffectorTemporalPixels& p) {
    const uint64_t pixels=uint64_t(p.scene.width)*p.scene.height;
    if(!choose_gpu(pixels,256U*256U) || !valid_resident_effector_temporal(p))return {};
    const auto start=debug_enabled()?std::chrono::steady_clock::now():std::chrono::steady_clock::time_point{};
    auto result=backend(true).resident_effector_temporal(p);
    if(result.scene && result.history)record("resident_effector_temporal",{true,true,debug_enabled()?static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now()-start).count()):0},pixels);
    return result;
}

}
