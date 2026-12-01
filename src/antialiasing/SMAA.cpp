#include "SMAA.hpp"
#include "SMAAShader.hpp"
#include "SMAATextures.hpp"
#include <atomic>
#include <blackout/FrameEffect.hpp>
#include <blackout/Preferences.hpp>
#include <blackout/ServiceRef.hpp>
#include <blackout/SettingValues.hpp>
#include <cstdio>
#include <string>
namespace graphics
{
    namespace
    {
        constexpr char s_Config[] = R"(
cbuffer P : register(b1) { float4 metrics; };
#define SMAA_RT_METRICS metrics
#define SMAA_CUSTOM_SL
#define SMAA_THRESHOLD 0.05
#define SMAA_MAX_SEARCH_STEPS 16
#define SMAA_MAX_SEARCH_STEPS_DIAG 8
#define SMAA_CORNER_ROUNDING 25
SamplerState LinearSampler : register(s0);
SamplerState PointSampler : register(s1);
#define SMAATexture2D(tex) Texture2D tex
#define SMAATexturePass2D(tex) tex
#define SMAASampleLevelZero(tex, coord) tex.SampleLevel(LinearSampler, coord, 0)
#define SMAASampleLevelZeroPoint(tex, coord) tex.SampleLevel(PointSampler, coord, 0)
#define SMAASampleLevelZeroOffset(tex, coord, offset) tex.SampleLevel(LinearSampler, coord, 0, offset)
#define SMAASample(tex, coord) tex.Sample(LinearSampler, coord)
#define SMAASamplePoint(tex, coord) tex.Sample(PointSampler, coord)
#define SMAASampleOffset(tex, coord, offset) tex.Sample(LinearSampler, coord, offset)
#define SMAAGather(tex, coord) tex.Gather(LinearSampler, coord, 0)
#define SMAA_FLATTEN [flatten]
#define SMAA_BRANCH [branch]
)";

        // after kSmaaHlsl: edges from the frame's luma, blend weights from edges, area and search, then the frame blended
        constexpr char s_Passes[] = R"(
Texture2D tex0 : register(t0);
Texture2D tex1 : register(t1);
Texture2D tex2 : register(t2);
struct SmaaEdgeV { float4 p : SV_Position; float2 uv : TEXCOORD0; float4 o[3] : TEXCOORD1; };
struct SmaaWeightV { float4 p : SV_Position; float2 uv : TEXCOORD0; float2 pix : TEXCOORD1; float4 o[3] : TEXCOORD2; };
struct SmaaBlendV { float4 p : SV_Position; float2 uv : TEXCOORD0; float4 o : TEXCOORD1; };
float4 corner(uint id, out float2 uv) {
    uv = float2((id << 1) & 2, id & 2);
    return float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
}
SmaaEdgeV vs_edges(uint id : SV_VertexID) {
    SmaaEdgeV o;
    o.p = corner(id, o.uv);
    SMAAEdgeDetectionVS(o.uv, o.o);
    return o;
}
SmaaWeightV vs_weights(uint id : SV_VertexID) {
    SmaaWeightV o;
    o.p = corner(id, o.uv);
    SMAABlendingWeightCalculationVS(o.uv, o.pix, o.o);
    return o;
}
SmaaBlendV vs_blend(uint id : SV_VertexID) {
    SmaaBlendV o;
    o.p = corner(id, o.uv);
    SMAANeighborhoodBlendingVS(o.uv, o.o);
    return o;
}
float4 smaa_edges(SmaaEdgeV i) : SV_Target { return float4(SMAALumaEdgeDetectionPS(i.uv, i.o, tex0), 0, 0); }
float4 smaa_weights(SmaaWeightV i) : SV_Target { return SMAABlendingWeightCalculationPS(i.uv, i.pix, i.o, tex0, tex1, tex2, 0); }
float4 smaa_blend(SmaaBlendV i) : SV_Target { return SMAANeighborhoodBlendingPS(i.uv, i.o, tex0, tex1); }
)";

        static_assert(sizeof(SMAAArea) == 160 * 560 * 2 && sizeof(SMAASearch) == 64 * 16);
        constexpr blackout::FrameImage s_Images[]{
            { DXGI_FORMAT_R8G8_UNORM, 160, 560, 320, SMAAArea },
            { DXGI_FORMAT_R8_UNORM, 64, 16, 64, SMAASearch }
        };
        using enum blackout::FrameSource;
        constexpr blackout::FramePass s_Stages[]{
            { "vs_edges", "smaa_edges", DXGI_FORMAT_R8G8_UNORM, { { Input } }, true },
            { "vs_weights", "smaa_weights", DXGI_FORMAT_R8G8B8A8_UNORM, { { Pass, 0 }, { Image, 0 }, { Image, 1 } }, true },
            { "vs_blend", "smaa_blend", DXGI_FORMAT_UNKNOWN, { { Input }, { Pass, 1 } }, false }
        };
        std::atomic<bool> s_Enabled{};
        const blackout::ModAPI* s_API{};
        void store(bool enabled)
        {
            if (blackout::ServiceRef<blackout::Preferences> prefs(*s_API, blackout::PreferencesService); prefs)
                prefs->write({ "smaa", blackout::PreferenceType::Boolean, enabled });
            s_Enabled = enabled;
        }
    }
    bool SMAA::publish(const blackout::ModAPI& api)
    {
        blackout::ServiceRef<blackout::Preferences> prefs(api, blackout::PreferencesService);
        if (!prefs)
            return false;
        s_API = &api;
        blackout::Preference saved[]{ { "smaa", blackout::PreferenceType::Boolean, 0 } };
        prefs->read(saved);
        s_Enabled = saved[0].Value != 0;
        static const std::string s_Source = std::string(s_Config) + SMAAHLSL + s_Passes;
        static const blackout::FrameProgram s_Program{ s_Source.c_str(), s_Stages, std::size(s_Stages), s_Images, std::size(s_Images) };
        static constexpr blackout::FrameEffect s_Effect{ []
        {
            return s_Enabled.load(std::memory_order_relaxed) ? &s_Program : nullptr;
        } };
        static constexpr blackout::SettingValues s_Values{ [](int, int step, char* text, std::size_t size)
        {
            if (step)
                store(!s_Enabled);
            std::snprintf(text, size, "%s", s_Enabled ? "ON" : "OFF");
        }, []
        {
            store(false);
        } };
        return api.publishService(blackout::FrameEffectService, &s_Effect) && api.publishService(ValuesService, &s_Values);
    }
}
