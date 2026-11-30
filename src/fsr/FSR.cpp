#include "FSR.hpp"
#include <blackout/ModAPI.hpp>
#include "d3d/FSRUpscaler.hpp"
namespace {
constexpr gpu::FSRProvider s_Provider{[]() -> gpu::UpscalePass* { return new gpu::FSRUpscaler; }};
}
bool graphics::FSR::publish(const blackout::ModAPI& api, const char*) {
    return api.publishService("graphics.upscaling.1", &s_Provider);
}
