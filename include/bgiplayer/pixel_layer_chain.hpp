#pragma once
#include "bgiplayer/gpu_pixel_kernels.hpp"
namespace bgiplayer {
// Immutable native-alpha operations, evaluated together at the first observer.
// No VM command, resource install or visible presentation is deferred.
std::shared_ptr<GpuPixelStorage> deferred_host_layer(
    const LayerCompositePixels&,std::shared_ptr<GpuPixelStorage>);
std::shared_ptr<GpuPixelStorage> compose_host_resident_layer_immediate(
    const LayerCompositePixels&,std::shared_ptr<GpuPixelStorage>);
}
