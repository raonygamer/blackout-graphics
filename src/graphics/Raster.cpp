#include <blackout/RasterShaders.hpp>
#include <string>
#include <string_view>
#include "ScreenEffects.hpp"
#include "RasterVolume.hpp"
#include "WindowSSR.hpp"
#include "WaterSurface.hpp"
#include "Features.hpp"
#include <blackout/ModAPI.hpp>
#include "mods/services/Providers.hpp"
namespace {
constexpr mods::ShaderPolicy s_Policy{[](uint32_t preset) { return preset == 1 || preset == 2; },
                                      [](uint32_t preset) { return preset == 3; }};
}
bool RegisterRaster(const blackout::ModAPI* api, const char*) {
    static const std::string s_WaterShader = [] {
        std::string body = s_WindowSSR;
        body.insert(body.find("float3 reflected="), s_WaterSurface);
        constexpr std::string_view weight = "fade*ssr_controls.x";
        body.replace(body.find(weight), weight.size(), "fade*ssr_controls.x*water_fresnel");
        body += "\noutc.rgb=lerp(fogin.rgb,outc.rgb,saturate(fogin.a));\n";
        return body;
    }();
    static const blackout::RasterShaders s_Shaders{s_ScreenEffects, s_RasterVolume, s_WindowSSR, s_WaterShader.c_str()};
    return api->PublishService(api->Owner, blackout::RasterShaderService, &s_Shaders) &&
           api->PublishService(api->Owner, "graphics.raster.1", &s_Policy);
}
