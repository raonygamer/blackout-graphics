#include "Features.hpp"
#include <blackout/ModAPI.hpp>
#include "mods/services/Providers.hpp"
namespace {
constexpr mods::ShaderPolicy s_Policy{[](uint32_t preset) { return preset == 1 || preset == 2; },
                                      [](uint32_t preset) { return preset == 3; }};
}
bool RegisterRaster(const blackout::ModAPI* api, const char*) {
    return api->PublishService(api->Owner, "graphics.raster.1", &s_Policy);
}
