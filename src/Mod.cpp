#include <blackout/ModAPI.hpp>
#include "Features.hpp"

BLACKOUT_EXPORT bool BlackoutLoad(const blackout::ModAPI* api, const char* directory) {
    if (!api || api->Version != blackout::APIVersion || api->Size < sizeof(*api)) return false;
    if (!RegisterRaster(api, directory)) return false;
    if (!RegisterHDTextures(api, directory)) return false;
#ifdef BLACK_ENABLE_DXR
    if (!RegisterRayTracing(api, directory)) return false;
#endif
#ifdef BLACK_ENABLE_FSR
    if (!RegisterFSR(api, directory)) return false;
#endif
    return true;
}
