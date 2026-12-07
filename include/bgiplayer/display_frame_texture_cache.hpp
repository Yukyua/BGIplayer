#pragma once
#include <SDL.h>
#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>
#include "bgiplayer/metal_frame_bridge.hpp"
#include "bgiplayer/pixel_storage.hpp"

namespace bgiplayer {
// Host-only resources. The owner must outlive neither its SDL renderer nor
// the last-presented primary snapshot associated with it.
class DisplayFrameTextureCache {
public:
    struct CaptureKey {
        SDL_Renderer* renderer;
        SDL_Texture* target;
        int width, height, shake_x, shake_y;
        std::array<int,4> viewport;
        std::array<int,4> clip;
        bool clip_enabled;
        std::array<int,2> logical_size;
        std::array<float,2> scale;
        uint64_t generation;
        bool operator==(const CaptureKey&) const = default;
    };
    DisplayFrameTextureCache() = default;
    DisplayFrameTextureCache(const DisplayFrameTextureCache&) = delete;
    DisplayFrameTextureCache& operator=(const DisplayFrameTextureCache&) = delete;
    ~DisplayFrameTextureCache() {
        if (raw_texture_) SDL_DestroyTexture(raw_texture_);
        if (texture_) SDL_DestroyTexture(texture_);
    }

    uint64_t generation() const { return generation_; }
    bool matches(SDL_Renderer* renderer, int width, int height) const {
        return valid_ && renderer_ == renderer && width_ == width && height_ == height;
    }
    bool upload(SDL_Renderer* renderer, int width, int height,
                std::span<const uint8_t> rgba, std::span<const uint8_t> raw_bgra = {}) {
        if (width <= 0 || height <= 0 || rgba.size() != uint64_t(width)*uint64_t(height)*4U)
            return false;
        if (native_display_ || renderer_ != renderer || width_ != width || height_ != height) {
            native_display_=false;
            SDL_DestroyTexture(texture_);SDL_DestroyTexture(raw_texture_);
            texture_ = nullptr;raw_texture_=nullptr;
        }
        renderer_ = renderer; width_ = width; height_ = height;
        invalidate();
        if (!texture_) {
            texture_ = SDL_CreateTexture(renderer, SDL_PIXELFORMAT_RGBA32,
                SDL_TEXTUREACCESS_STATIC, width, height);
            if (!texture_) return false;
            SDL_SetTextureBlendMode(texture_, SDL_BLENDMODE_NONE);
        }
        if (SDL_UpdateTexture(texture_, nullptr, rgba.data(), width*4) != 0) return false;
        if(!raw_bgra.empty()) {
            if(raw_bgra.size()!=rgba.size())return false;
            if(!raw_texture_)raw_texture_=SDL_CreateTexture(renderer,SDL_PIXELFORMAT_BGRA32,
                SDL_TEXTUREACCESS_TARGET,width,height);
            if(raw_texture_ && SDL_UpdateTexture(raw_texture_,nullptr,raw_bgra.data(),width*4)==0)raw_valid_=true;
        }
        ++generation_;
        valid_ = true;
        return true;
    }
    // The caller clears the logical primary to opaque before draw(). Keep
    // that alpha while copying native BGRA colors, avoiding a second swizzled
    // upload. Retain the immutable native owner for on-demand raw captures.
    // Backends without custom alpha blending use the ordinary RGBA route.
    bool upload_native(SDL_Renderer* renderer,int width,int height,std::shared_ptr<GpuPixelStorage> native) {
        if(width<=0 || height<=0 || !native || native->size()!=uint64_t(width)*uint64_t(height)*4U)return false;
        auto concrete=native->concrete_storage();
        auto readable=concrete?std::move(concrete):std::move(native);
        if(metal_frame_bridge_available(renderer) && readable->native_handle("metal-buffer")!=nullptr) {
            if(renderer_!=renderer || width_!=width || height_!=height || !native_display_) {
                SDL_DestroyTexture(texture_);texture_=nullptr;
            }
            SDL_DestroyTexture(raw_texture_);raw_texture_=nullptr;
            renderer_=renderer;width_=width;height_=height;invalidate();
            native_display_=true;metal_bridged_=true;raw_owner_=std::move(readable);valid_=true;++generation_;
            return true;
        }
        const bool reuse=native_display_ && !metal_bridged_ && texture_!=nullptr &&
            renderer_==renderer && width_==width && height_==height;
        auto* candidate=reuse?texture_:SDL_CreateTexture(renderer,SDL_PIXELFORMAT_BGRA32,SDL_TEXTUREACCESS_STATIC,width,height);
        if(!candidate)return false;
        if(!reuse) {
            const auto opaque=SDL_ComposeCustomBlendMode(SDL_BLENDFACTOR_ONE,SDL_BLENDFACTOR_ZERO,SDL_BLENDOPERATION_ADD,
                SDL_BLENDFACTOR_ZERO,SDL_BLENDFACTOR_ONE,SDL_BLENDOPERATION_ADD);
            if(SDL_SetTextureBlendMode(candidate,opaque)!=0) {SDL_DestroyTexture(candidate);return false;}
        }
        const uint8_t* pixels=readable->mapped_bytes();
        if(!pixels) {
            if(upload_scratch_.size()!=readable->size())upload_scratch_.resize(readable->size());
            if(!readable->read(upload_scratch_)) {if(!reuse)SDL_DestroyTexture(candidate);return false;}
            pixels=upload_scratch_.data();
        }
        invalidate();
        if(SDL_UpdateTexture(candidate,nullptr,pixels,width*4)!=0) {
            if(!reuse)SDL_DestroyTexture(candidate);return false;
        }
        if(!reuse) {SDL_DestroyTexture(texture_);texture_=candidate;}
        SDL_DestroyTexture(raw_texture_);raw_texture_=nullptr;
        renderer_=renderer;width_=width;height_=height;invalidate();
        native_display_=true;metal_bridged_=false;raw_owner_=std::move(readable);valid_=true;++generation_;return true;
    }
    bool has_raw_pixels() const { return valid_ && (raw_owner_ || (raw_valid_ && raw_texture_)); }
    bool read_raw_storage(std::shared_ptr<GpuPixelStorage>& storage,int& width,int& height) const {
        if(!valid_ || !raw_owner_)return false;
        storage=raw_owner_;width=width_;height=height_;return true;
    }
    bool read_raw_pixels(std::vector<uint8_t>& pixels,int& width,int& height) const {
        if(!has_raw_pixels())return false;
        if(raw_owner_) {
            std::vector<uint8_t> result(raw_owner_->size());
            if(!raw_owner_->read(result))return false;
            pixels=std::move(result);width=width_;height=height_;return true;
        }
        auto* previous=SDL_GetRenderTarget(renderer_);
        if(SDL_SetRenderTarget(renderer_,raw_texture_)!=0)return false;
        std::vector<uint8_t> result(static_cast<size_t>(width_)*static_cast<size_t>(height_)*4U);
        const int status=SDL_RenderReadPixels(renderer_,nullptr,SDL_PIXELFORMAT_BGRA32,result.data(),width_*4);
        const int restored=SDL_SetRenderTarget(renderer_,previous);
        if(status!=0 || restored!=0)return false;
        pixels=std::move(result);width=width_;height=height_;return true;
    }
    bool draw(int shake_x, int shake_y) const {
        if (!valid_) return false;
        if (metal_bridged_ && raw_owner_) {
            if (metal_frame_bridge_draw(renderer_, *raw_owner_, width_, height_, shake_x, shake_y)) {
                in_flight_[in_flight_next_] = raw_owner_;
                in_flight_next_ = (in_flight_next_ + 1U) % in_flight_.size();
                return true;
            }
            if (!ensure_fallback_texture()) return false;
        }
        const SDL_Rect destination{shake_x, shake_y, width_, height_};
        return texture_ && SDL_RenderCopy(renderer_, texture_, nullptr, &destination) == 0;
    }
    std::optional<CaptureKey> capture_key(int shake_x, int shake_y) const {
        if (!valid_) return std::nullopt;
        int width=0, height=0;
        auto* target = SDL_GetRenderTarget(renderer_);
        const int result = target ? SDL_QueryTexture(target,nullptr,nullptr,&width,&height)
                                  : SDL_GetRendererOutputSize(renderer_,&width,&height);
        if (result != 0 || width <= 0 || height <= 0) return std::nullopt;
        SDL_Rect viewport{};
        SDL_RenderGetViewport(renderer_,&viewport);
        SDL_Rect clip{};
        SDL_RenderGetClipRect(renderer_,&clip);
        int logical_width=0,logical_height=0;
        SDL_RenderGetLogicalSize(renderer_,&logical_width,&logical_height);
        float sx=0,sy=0;
        SDL_RenderGetScale(renderer_,&sx,&sy);
        return CaptureKey{renderer_,target,width,height,shake_x,shake_y,
            {viewport.x,viewport.y,viewport.w,viewport.h},
            {clip.x,clip.y,clip.w,clip.h},SDL_RenderIsClipEnabled(renderer_)==SDL_TRUE,
            {logical_width,logical_height},{sx,sy},generation_};
    }
    bool can_reuse_capture(const CaptureKey& key) const {
        return presented_ && *presented_ == key;
    }
    void mark_presented(const CaptureKey& key) { presented_ = key; }
    void record_capture_reuse() { ++capture_reuses_; }
    uint64_t capture_reuses() const { return capture_reuses_; }
    void invalidate() { valid_ = false; raw_valid_=false; metal_bridged_=false; raw_owner_.reset(); presented_.reset(); }
    void reset() { invalidate(); in_flight_.fill({}); SDL_DestroyTexture(texture_);SDL_DestroyTexture(raw_texture_); texture_ = nullptr;raw_texture_=nullptr;native_display_=false; }
private:
    bool ensure_fallback_texture() const {
        if (!raw_owner_ || !renderer_ || width_ <= 0 || height_ <= 0) return false;
        if (!texture_) {
            texture_ = SDL_CreateTexture(renderer_, SDL_PIXELFORMAT_BGRA32,
                SDL_TEXTUREACCESS_STATIC, width_, height_);
            if (!texture_) return false;
            const auto opaque = SDL_ComposeCustomBlendMode(
                SDL_BLENDFACTOR_ONE, SDL_BLENDFACTOR_ZERO, SDL_BLENDOPERATION_ADD,
                SDL_BLENDFACTOR_ZERO, SDL_BLENDFACTOR_ONE, SDL_BLENDOPERATION_ADD);
            if (SDL_SetTextureBlendMode(texture_, opaque) != 0) {
                SDL_DestroyTexture(texture_);
                texture_ = nullptr;
                return false;
            }
        }
        const uint8_t* pixels = raw_owner_->mapped_bytes();
        if (!pixels) {
            if (upload_scratch_.size() != raw_owner_->size()) upload_scratch_.resize(raw_owner_->size());
            if (!raw_owner_->read(upload_scratch_)) return false;
            pixels = upload_scratch_.data();
        }
        return SDL_UpdateTexture(texture_, nullptr, pixels, width_ * 4) == 0;
    }
    mutable SDL_Texture* texture_ = nullptr;
    SDL_Texture* raw_texture_ = nullptr;
    SDL_Renderer* renderer_ = nullptr;
    int width_=0,height_=0;
    bool valid_=false,raw_valid_=false,native_display_=false,metal_bridged_=false;
    std::shared_ptr<GpuPixelStorage> raw_owner_;
    mutable std::array<std::shared_ptr<GpuPixelStorage>,3> in_flight_{};
    mutable size_t in_flight_next_=0;
    mutable std::vector<uint8_t> upload_scratch_;
    uint64_t generation_=0;
    uint64_t capture_reuses_=0;
    std::optional<CaptureKey> presented_;
};
}
