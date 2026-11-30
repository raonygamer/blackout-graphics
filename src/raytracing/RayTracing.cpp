#include "RayTracing.hpp"
#include <blackout/ModAPI.hpp>
#include "d3d/providers/RayProvider.hpp"
#include "ConvertVertices.h"
#include "TraceEffects.h"
#include "TraceVolume.h"
#include "CompositeEffects.h"
#include "ResolveVolume.h"
#include "core/log.h"
#include <cstdio>

namespace {
const blackout::ModAPI* s_API;
class RayPass final : public gpu::RayPass {
    gpu::DXREffects m_Effects;
public:
    explicit RayPass(ID3D12Device* device) {
        m_Effects.initialize(device, {kDxrConvertVertices, sizeof(kDxrConvertVertices)},
            {kDxrTraceEffects, sizeof(kDxrTraceEffects)}, {kDxrCompositeEffects, sizeof(kDxrCompositeEffects)},
            {kDxrResolveVolume, sizeof(kDxrResolveVolume)}, {kDxrTraceVolume, sizeof(kDxrTraceVolume)});
    }
    bool available() const override { return m_Effects.available(); }
    ID3D12Resource* render(ID3D12GraphicsCommandList* commands, const gpu::DXRFrame& frame) override {
        return m_Effects.render(commands, frame);
    }
};
const gpu::RayProvider s_Provider{[](ID3D12Device* device) -> gpu::RayPass* { return new RayPass(device); }};
}
void logx::Write(Level, const char* format, ...) {
    char text[1024];
    va_list args;
    va_start(args, format);
    std::vsnprintf(text, sizeof(text), format, args);
    va_end(args);
    s_API->log(text);
}
bool graphics::RayTracing::publish(const blackout::ModAPI& api, const char*) {
    s_API = &api;
    return api.publishService("graphics.raytracing.1", &s_Provider);
}
