#include <blackout/ModAPI.hpp>
#include "fsr/FSR.hpp"
#include "hdtextures/HDTextures.hpp"
#include "graphics/Raster.hpp"
#include "raytracing/RayTracing.hpp"

BLACKOUT_EXPORT bool BlackoutLoad(const blackout::ModAPI* api, const char* directory) {
    if (!api || api->Version != blackout::APIVersion || api->Size < sizeof(*api)) return false;
    if (!graphics::Raster::publish(*api, directory)) return false;
    if (!graphics::HDTextures::publish(*api, directory)) return false;
#ifdef BLACK_ENABLE_DXR
    if (!graphics::RayTracing::publish(*api, directory)) return false;
#endif
#ifdef BLACK_ENABLE_FSR
    if (!graphics::FSR::publish(*api, directory)) return false;
#endif
    return true;
}
