#include "Features.hpp"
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
const blackout::ModAPI* s_Api;
class RayPass final : public gpu::RayPass {
    gpu::DxrEffects m_Effects;
public:
    explicit RayPass(ID3D12Device* device) {
        m_Effects.Initialize(device, {kDxrConvertVertices, sizeof(kDxrConvertVertices)},
            {kDxrTraceEffects, sizeof(kDxrTraceEffects)}, {kDxrCompositeEffects, sizeof(kDxrCompositeEffects)},
            {kDxrResolveVolume, sizeof(kDxrResolveVolume)}, {kDxrTraceVolume, sizeof(kDxrTraceVolume)});
    }
    bool available() const override { return m_Effects.Available(); }
    ID3D12Resource* render(ID3D12GraphicsCommandList* commands, const gpu::DxrFrame& frame) override {
        return m_Effects.Render(commands, frame);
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
    s_Api->Log(text);
}
bool RegisterRayTracing(const blackout::ModAPI* api, const char*) {
    s_Api = api;
    return api->PublishService(api->Owner, "graphics.raytracing.1", &s_Provider);
}
