#import <Metal/Metal.h>
#import <Foundation/Foundation.h>

#include "bgiplayer/metal_frame_bridge.hpp"

#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <mutex>
#include <utility>
#include <vector>

namespace bgiplayer {
namespace {
const char* const kBridgeShader = R"MSL(
#include <metal_stdlib>
using namespace metal;

struct PresentOut {
    float4 pos [[position]];
};

vertex PresentOut present_bgra_vertex(uint vid [[vertex_id]]) {
    constexpr float2 positions[4] = {
        float2(-1.0f, -1.0f),
        float2( 1.0f, -1.0f),
        float2(-1.0f,  1.0f),
        float2( 1.0f,  1.0f),
    };
    PresentOut out;
    out.pos = float4(positions[vid], 0.0f, 1.0f);
    return out;
}

struct PresentParams {
    uint width;
    uint height;
    int shake_x;
    int shake_y;
};

fragment float4 present_bgra_fragment(PresentOut in [[stage_in]],
    device const uchar4* pixels [[buffer(0)]],
    constant PresentParams& p [[buffer(1)]]) {
    int sx = int(in.pos.x) - p.shake_x;
    int sy = int(in.pos.y) - p.shake_y;
    if (sx < 0 || sy < 0 || sx >= int(p.width) || sy >= int(p.height)) {
        return float4(0.0f, 0.0f, 0.0f, 1.0f);
    }
    uchar4 bgra = pixels[uint(sy) * p.width + uint(sx)];
    return float4(float(bgra.z) / 255.0f,
                  float(bgra.y) / 255.0f,
                  float(bgra.x) / 255.0f,
                  1.0f);
}
)MSL";

class BridgePipelineCache {
    struct Entry {
        id<MTLDevice> device;
        MTLPixelFormat format;
        id<MTLRenderPipelineState> pipeline;
    };
    std::mutex mutex_;
    std::vector<Entry> entries_;
    id<MTLDevice> lib_device_ = nil;
    id<MTLLibrary> library_ = nil;

public:
    ~BridgePipelineCache() {
        std::lock_guard lock(mutex_);
        for (const auto& e : entries_) {
            [e.pipeline release];
            [e.device release];
        }
        [library_ release];
        [lib_device_ release];
    }

    id<MTLRenderPipelineState> get(id<MTLDevice> device, MTLPixelFormat format) {
        std::lock_guard lock(mutex_);
        for (const auto& e : entries_) {
            if (e.device == device && e.format == format) return e.pipeline;
        }
        if (lib_device_ != device || !library_) {
            [library_ release];
            [lib_device_ release];
            library_ = nil;
            lib_device_ = nil;
            NSError* error = nil;
            MTLCompileOptions* options = [MTLCompileOptions new];
#if defined(__MAC_15_0) && __MAC_OS_X_VERSION_MAX_ALLOWED >= __MAC_15_0
            if (@available(macOS 15.0, *)) {
                options.mathMode = MTLMathModeSafe;
            } else
#endif
            {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
                options.fastMathEnabled = NO;
#pragma clang diagnostic pop
            }
            library_ = [device newLibraryWithSource:[NSString stringWithUTF8String:kBridgeShader]
                                            options:options
                                              error:&error];
            [options release];
            if (!library_) {
                if (error) {
                    std::cerr << "warning: METAL_BRIDGE_SHADER_FAILED "
                              << [[error localizedDescription] UTF8String] << '\n';
                }
                return nil;
            }
            lib_device_ = [device retain];
        }
        id<MTLFunction> vert = [library_ newFunctionWithName:@"present_bgra_vertex"];
        id<MTLFunction> frag = [library_ newFunctionWithName:@"present_bgra_fragment"];
        if (!vert || !frag) {
            [vert release];
            [frag release];
            return nil;
        }
        MTLRenderPipelineDescriptor* desc = [MTLRenderPipelineDescriptor new];
        desc.vertexFunction = vert;
        desc.fragmentFunction = frag;
        desc.colorAttachments[0].pixelFormat = format;
        desc.colorAttachments[0].blendingEnabled = NO;
        NSError* error = nil;
        id<MTLRenderPipelineState> pipeline =
            [device newRenderPipelineStateWithDescriptor:desc error:&error];
        [desc release];
        [vert release];
        [frag release];
        if (!pipeline) {
            if (error) {
                std::cerr << "warning: METAL_BRIDGE_PIPELINE_FAILED "
                          << [[error localizedDescription] UTF8String] << '\n';
            }
            return nil;
        }
        entries_.push_back({[device retain], format, pipeline});
        return pipeline;
    }
};

BridgePipelineCache& pipeline_cache() {
    static BridgePipelineCache cache;
    return cache;
}

bool bridge_enabled() {
    const char* env = std::getenv("BGI_METAL_BRIDGE");
    return !(env && std::strcmp(env, "0") == 0);
}
} // namespace

bool metal_frame_bridge_available(SDL_Renderer* renderer) {
    return renderer != nullptr && bridge_enabled() &&
           SDL_RenderGetMetalLayer(renderer) != nullptr;
}

bool metal_frame_bridge_draw(SDL_Renderer* renderer,
                             const GpuPixelStorage& storage,
                             int width, int height,
                             int shake_x, int shake_y) {
    if (!renderer || width <= 0 || height <= 0 || !bridge_enabled()) return false;
    if (storage.size() != uint64_t(width) * uint64_t(height) * 4U) return false;
    const void* native = storage.native_handle("metal-buffer");
    if (!native) return false;
    id<MTLBuffer> buffer = (id<MTLBuffer>)native;
    if ([buffer length] < storage.size()) return false;

    SDL_Texture* target = SDL_GetRenderTarget(renderer);
    if (!target) return false;
    Uint32 target_format = 0;
    int target_w = 0, target_h = 0;
    if (SDL_QueryTexture(target, &target_format, nullptr, &target_w, &target_h) != 0)
        return false;
    if (target_w != width || target_h != height) return false;

    MTLPixelFormat mtl_format = MTLPixelFormatInvalid;
    if (target_format == SDL_PIXELFORMAT_RGBA32) {
        mtl_format = MTLPixelFormatRGBA8Unorm;
    } else if (target_format == SDL_PIXELFORMAT_BGRA32) {
        mtl_format = MTLPixelFormatBGRA8Unorm;
    } else {
        return false;
    }

    if (SDL_RenderIsClipEnabled(renderer) == SDL_TRUE) return false;
    SDL_Rect viewport{};
    SDL_RenderGetViewport(renderer, &viewport);
    if (viewport.x != 0 || viewport.y != 0 || viewport.w != width || viewport.h != height)
        return false;
    float sx = 0.0f, sy = 0.0f;
    SDL_RenderGetScale(renderer, &sx, &sy);
    if (std::fabs(sx - 1.0f) > 1e-5f || std::fabs(sy - 1.0f) > 1e-5f) return false;

    if (SDL_RenderFlush(renderer) != 0) return false;
    @autoreleasepool {
        void* raw_encoder = SDL_RenderGetMetalCommandEncoder(renderer);
        if (!raw_encoder) return false;
        id<MTLRenderCommandEncoder> encoder = (__bridge id<MTLRenderCommandEncoder>)raw_encoder;
        id<MTLDevice> device = [encoder device];
        if (!device || device != [buffer device]) return false;
        id<MTLRenderPipelineState> pipeline = pipeline_cache().get(device, mtl_format);
        if (!pipeline) return false;

        struct PresentParams {
            uint32_t width;
            uint32_t height;
            int32_t shake_x;
            int32_t shake_y;
        };
        const PresentParams params{
            static_cast<uint32_t>(width),
            static_cast<uint32_t>(height),
            static_cast<int32_t>(shake_x),
            static_cast<int32_t>(shake_y),
        };
        const MTLViewport vp{0.0, 0.0, static_cast<double>(width), static_cast<double>(height), 0.0, 1.0};
        [encoder setRenderPipelineState:pipeline];
        [encoder setViewport:vp];
        [encoder setFragmentBuffer:buffer offset:0 atIndex:0];
        [encoder setFragmentBytes:&params length:sizeof(params) atIndex:1];
        [encoder drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
        return true;
    }
}
} // namespace bgiplayer
