#include "Features.hpp"
#include <blackout/ModAPI.hpp>
#include "d3d/fsr.h"
namespace {
constexpr gpu::FsrProvider s_Provider{[]() -> gpu::UpscalePass* { return new gpu::FsrUpscaler; }};
}
bool RegisterFSR(const blackout::ModAPI* api, const char*) {
    return api->PublishService(api->Owner, "graphics.upscaling.1", &s_Provider);
}
