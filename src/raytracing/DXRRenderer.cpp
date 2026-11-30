#include "DXRResources.hpp"
#include "core/log.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <cstdlib>
#include <wrl/client.h>

using Microsoft::WRL::ComPtr;

namespace gpu {
namespace {
struct Constants {
    float Projection[4];
    float Depth[4];
    float Viewport[4];
    uint32_t Dimensions[4];
    float Tuning[4];
    float Light[4];
    uint32_t Trace[4];
    float Misc[4];
    float Sun[4];
    float Volume[4];
    uint32_t Sampling[4];
    float GI[4];
    float Jitter[4];
    float Fog[4];
};
static_assert(sizeof(Constants) == 56 * sizeof(uint32_t));

void UAVBarrier(ID3D12GraphicsCommandList* cl) {
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    cl->ResourceBarrier(1, &b);
}
void Transition(ID3D12GraphicsCommandList* cl, ID3D12Resource* resource,
                D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) {
    if (before == after) return;
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = resource;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = before;
    b.Transition.StateAfter = after;
    cl->ResourceBarrier(1, &b);
}
float FiniteClamp(float v, float fallback, float low, float high) {
    return std::isfinite(v) ? std::clamp(v, low, high) : fallback;
}
}  // namespace

DXREffects::DXREffects() : m_Impl(std::make_unique<Impl>()) {}
DXREffects::~DXREffects() = default;
bool DXREffects::available() const { return m_Impl->Ready && !m_Impl->Failed; }

bool DXREffects::initialize(ID3D12Device* device, D3D12_SHADER_BYTECODE convert, D3D12_SHADER_BYTECODE trace,
                            D3D12_SHADER_BYTECODE composite, D3D12_SHADER_BYTECODE resolve_volume, D3D12_SHADER_BYTECODE trace_volume) {
    auto& p = *m_Impl;
    if (p.Ready) return available();
    if (!device || !convert.pShaderBytecode || !trace.pShaderBytecode || !composite.pShaderBytecode || !resolve_volume.pShaderBytecode || !trace_volume.pShaderBytecode) return false;
    D3D12_FEATURE_DATA_D3D12_OPTIONS5 options{};
    D3D12_FEATURE_DATA_SHADER_MODEL model{D3D_SHADER_MODEL_6_5};
    if (FAILED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS5, &options, sizeof(options))) ||
        options.RaytracingTier < D3D12_RAYTRACING_TIER_1_1 ||
        FAILED(device->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &model, sizeof(model))) ||
        model.HighestShaderModel < D3D_SHADER_MODEL_6_5 ||
        FAILED(device->QueryInterface(IID_PPV_ARGS(&p.Device)))) {
        LOGR("DXR: hardware/driver does not expose DXR 1.1 and Shader Model 6.5; effects disabled");
        return false;
    }
    D3D12_DESCRIPTOR_RANGE ranges[2]{};
    ranges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    ranges[0].NumDescriptors = s_SRVCount;
    ranges[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
    ranges[1].NumDescriptors = s_UAVCount;
    D3D12_ROOT_PARAMETER params[3]{};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[0].Constants.Num32BitValues = sizeof(Constants) / 4;
    for (uint32_t i = 0; i < 2; ++i) {
        params[i + 1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[i + 1].DescriptorTable.NumDescriptorRanges = 1;
        params[i + 1].DescriptorTable.pDescriptorRanges = &ranges[i];
    }
    D3D12_ROOT_SIGNATURE_DESC desc{};
    desc.NumParameters = 3;
    desc.pParameters = params;
    D3D12_STATIC_SAMPLER_DESC alpha_sampler{};
    alpha_sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
    alpha_sampler.AddressU = alpha_sampler.AddressV = alpha_sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
    alpha_sampler.MaxLOD = D3D12_FLOAT32_MAX;
    alpha_sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    desc.NumStaticSamplers = 1;
    desc.pStaticSamplers = &alpha_sampler;
    ComPtr<ID3DBlob> signature, errors;
    HRESULT hr = D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &signature, &errors);
    if (FAILED(hr)) return p.fail("root signature serialization", hr);
    hr = device->CreateRootSignature(0, signature->GetBufferPointer(), signature->GetBufferSize(), IID_PPV_ARGS(&p.Root));
    if (FAILED(hr)) return p.fail("root signature", hr);
    D3D12_COMPUTE_PIPELINE_STATE_DESC cs{};
    cs.pRootSignature = p.Root.Get();
    cs.CS = convert;
    hr = device->CreateComputePipelineState(&cs, IID_PPV_ARGS(&p.Convert));
    if (FAILED(hr)) return p.fail("vertex conversion pipeline", hr);
    cs.CS = trace;
    hr = device->CreateComputePipelineState(&cs, IID_PPV_ARGS(&p.Trace));
    if (FAILED(hr)) return p.fail("ray query pipeline", hr);
    cs.CS = composite;
    hr = device->CreateComputePipelineState(&cs, IID_PPV_ARGS(&p.Composite));
    if (FAILED(hr)) return p.fail("effect composite pipeline", hr);
    cs.CS = resolve_volume;
    hr = device->CreateComputePipelineState(&cs, IID_PPV_ARGS(&p.ResolveVolume));
    if (FAILED(hr)) return p.fail("volume resolve pipeline", hr);
    cs.CS = trace_volume;
    hr = device->CreateComputePipelineState(&cs, IID_PPV_ARGS(&p.TraceVolume));
    if (FAILED(hr)) return p.fail("volume trace pipeline", hr);
    D3D12_INDIRECT_ARGUMENT_DESC argument{};
    argument.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH;
    D3D12_COMMAND_SIGNATURE_DESC dispatch{};
    dispatch.ByteStride = sizeof(D3D12_DISPATCH_ARGUMENTS);
    dispatch.NumArgumentDescs = 1;
    dispatch.pArgumentDescs = &argument;
    hr = device->CreateCommandSignature(&dispatch, nullptr, IID_PPV_ARGS(&p.VolumeDispatch));
    if (FAILED(hr)) return p.fail("volume dispatch signature", hr);
    if (!p.buffer(16, D3D12_RESOURCE_STATE_GENERIC_READ, p.VolumeReset, D3D12_HEAP_TYPE_UPLOAD)) return false;
    void* reset = nullptr;
    D3D12_RANGE no_read{0, 0};
    hr = p.VolumeReset->Map(0, &no_read, &reset);
    if (FAILED(hr)) return p.fail("volume queue reset map", hr);
    const uint32_t initial[] = {0, 1, 1, 0}; // dispatch XYZ, pixel count
    std::memcpy(reset, initial, sizeof(initial));
    p.VolumeReset->Unmap(0, nullptr);
    p.DescriptorSize = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    p.Ready = true;
    LOGR("DXR: DXR 1.1 ray queries ready (submitted opaque geometry, fixed world test light, screen-color reflection/GI radiance)");
    return true;
}

ID3D12Resource* DXREffects::render(ID3D12GraphicsCommandList* commands, const DXRFrame& in) {
    auto& p = *m_Impl;
    if (!available() || !commands || in.Slot >= Frames || !in.ClipVertices || !in.CaptureCount ||
        !in.Depth || !in.Color || in.VertexCount < 3 || !in.Width || !in.Height ||
        in.Viewport[2] <= 0 || in.Viewport[3] <= 0 || in.MaxDepth <= in.MinDepth ||
        in.GeometryRanges.size() > 256 ||
        (in.CaptureStride != 16 && in.CaptureStride != 32 && in.CaptureStride != 48 && in.CaptureStride != 64))
        return nullptr;
    if (in.Reactive || in.ReactiveOutput) {
        if (!in.Reactive || !in.ReactiveOutput || in.Reactive == in.ReactiveOutput) return nullptr;
        for (auto* mask : {in.Reactive,in.ReactiveOutput}) {
            auto desc=mask->GetDesc();
            if(desc.Dimension!=D3D12_RESOURCE_DIMENSION_TEXTURE2D || desc.Width!=in.Width || desc.Height!=in.Height ||
               desc.Format!=DXGI_FORMAT_R8_UNORM || desc.SampleDesc.Count!=1 || desc.DepthOrArraySize!=1 || desc.MipLevels!=1)
                return nullptr;
        }
        if(!(in.ReactiveOutput->GetDesc().Flags&D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)) return nullptr;
    }
    ComPtr<ID3D12GraphicsCommandList4> cl;
    if (FAILED(commands->QueryInterface(IID_PPV_ARGS(&cl)))) return nullptr;
    auto& f = p.Frames[in.Slot];
    const uint32_t scale = std::clamp(in.Settings.Downsample, 1u, 4u);
    const uint32_t volume_stride = in.Settings.VolumeDownsample ?
        std::max(1u, (std::clamp(in.Settings.VolumeDownsample, 1u, 4u) + scale - 1) / scale) : (scale > 1 ? 2u : 1u);
    if (!p.prepare(f, in.Width, in.Height, scale, volume_stride, in.FrameNumber, uint32_t(std::max<size_t>(1, in.GeometryRanges.size())))) return nullptr;
    // A slot's descriptor heap is rewritten here, after waiting for its frame fence.
    // The renderer calls once after depth-writing foliage has been captured.
    if (f.UsedFrame == in.FrameNumber) return nullptr;
    {
        if (f.TimingPending) {
            uint64_t* ticks = nullptr;
            D3D12_RANGE read{0, 7 * sizeof(uint64_t) + 16};
            if (SUCCEEDED(f.TimingReadback->Map(0, &read, reinterpret_cast<void**>(&ticks)))) {
                const double ms = 1000.0 / double(f.TimingFrequency);
                for (unsigned i = 0; i < 6; ++i) p.TimingSum[i] += double(ticks[i + 1] - ticks[i]) * ms;
                p.TimingMax = std::max(p.TimingMax, double(ticks[6] - ticks[0]) * ms);
                if (f.TimingVolumePending)
                    p.TimingWork += reinterpret_cast<const uint32_t*>(ticks + 7)[3];
                if (f.TimingCapture) {
                    LOGR("DXR capture frame %llu GPU ms: convert=%.3f build=%.3f surface=%.3f volume=%.3f composite=%.3f resolve=%.3f total=%.3f volume-pixels=%u",
                        (unsigned long long)f.TimingFrame,
                        double(ticks[1]-ticks[0])*ms, double(ticks[2]-ticks[1])*ms,
                        double(ticks[3]-ticks[2])*ms, double(ticks[4]-ticks[3])*ms,
                        double(ticks[5]-ticks[4])*ms, double(ticks[6]-ticks[5])*ms,
                        double(ticks[6]-ticks[0])*ms,
                        f.TimingVolumePending ? reinterpret_cast<const uint32_t*>(ticks+7)[3] : 0);
                }
                f.TimingPending = false;
                D3D12_RANGE written{0, 0};
                f.TimingReadback->Unmap(0, &written);
                if (++p.TimingCount == 120) {
                    LOGR("DXR GPU ms: convert=%.3f build=%.3f trace=%.3f volume=%.3f composite=%.3f resolve=%.3f volume-pixels=%.0f peak-total=%.3f",
                         p.TimingSum[0] / 120, p.TimingSum[1] / 120, p.TimingSum[2] / 120,
                         p.TimingSum[3] / 120, p.TimingSum[4] / 120, p.TimingSum[5] / 120, p.TimingWork / 120, p.TimingMax);
                    std::fill_n(p.TimingSum, 6, 0.0);
                    p.TimingWork = 0;
                    p.TimingCount = 0;
                    p.TimingMax = 0;
                }
            }
        }
        if (in.TimestampFrequency && !f.Timestamps) {
            D3D12_QUERY_HEAP_DESC desc{D3D12_QUERY_HEAP_TYPE_TIMESTAMP, 7, 0};
            if (FAILED(p.Device->CreateQueryHeap(&desc, IID_PPV_ARGS(&f.Timestamps))) ||
                !p.buffer(7 * sizeof(uint64_t) + 16, D3D12_RESOURCE_STATE_COPY_DEST, f.TimingReadback, D3D12_HEAP_TYPE_READBACK))
                return nullptr;
        }
    }
    auto stamp = [&](UINT index) {
        if (in.TimestampFrequency) cl->EndQuery(f.Timestamps.Get(), D3D12_QUERY_TYPE_TIMESTAMP, index);
    };
    f.UsedFrame = in.FrameNumber;
    p.views(f, in);
    Constants c{};
    std::copy_n(in.Projection, 4, c.Projection);
    c.Depth[0] = in.Projection[4]; c.Depth[1] = in.Projection[5];
    c.Depth[2] = in.MinDepth; c.Depth[3] = in.MaxDepth;
    std::copy_n(in.Viewport, 4, c.Viewport);
    std::copy_n(in.Jitter, 2, c.Jitter);
    c.Dimensions[0] = in.Width; c.Dimensions[1] = in.Height;
    c.Dimensions[2] = std::min(in.VertexCount, MaxVertices) / 3 * 3;
    c.Dimensions[3] = uint32_t(in.Settings.AmbientOcclusion) | (uint32_t(in.Settings.Shadows) << 1) |
                      (uint32_t(in.Settings.Reflections) << 2) | (uint32_t(in.Settings.Volumetrics) << 3) |
                      (uint32_t(in.Settings.GlobalIllumination) << 4);
    c.Tuning[0] = FiniteClamp(in.Settings.AoRadius, 0.8f, 0.05f, 100);
    c.Tuning[1] = FiniteClamp(in.Settings.ShadowDistance, 100, 0.1f, 10000);
    c.Tuning[2] = FiniteClamp(in.Settings.ReflectionDistance, 60, 0.1f, 10000);
    c.Tuning[3] = FiniteClamp(in.Settings.ReflectionStrength, 0.15f, 0, 1);
    std::copy_n(in.Settings.LightDirection, 3, c.Light);
    float light_length = c.Light[0] * c.Light[0] + c.Light[1] * c.Light[1] + c.Light[2] * c.Light[2];
    if (!std::isfinite(light_length) || light_length < 1e-8f) { c.Light[0] = 0; c.Light[1] = 1; c.Light[2] = 0; }
    c.Light[3] = FiniteClamp(in.Settings.ShadowStrength, 0.35f, 0, 1);
    c.Trace[0] = std::clamp(in.Settings.Samples, 1u, 16u);
    c.Trace[1] = uint32_t(in.FrameNumber);
    c.Trace[2] = std::max(in.Samples, 1u);
    c.Trace[3] = std::min(in.Settings.DebugView, 11u);
    // Diagnostics request their own rays even when the corresponding effect is off.
    if (c.Trace[3] >= 1 && c.Trace[3] <= 5) c.Dimensions[3] = 1u << (c.Trace[3] - 1);
    else if (c.Trace[3] == 10) c.Dimensions[3] = 8u;
    else if (c.Trace[3] != 0) c.Dimensions[3] = 0;
    for (uint32_t i = 0; i < 3; ++i) c.Fog[i] = FiniteClamp(in.FogColor[i], 0, 0, 1);
    c.Fog[3] = in.ReactiveOutput ? 1.0f : 0.0f;
    c.Misc[0] = FiniteClamp(in.Settings.SurfaceBias, 0.015f, 0.0001f, 1);
    c.Misc[1] = FiniteClamp(in.Settings.AoStrength, 0.65f, 0, 1);
    c.Misc[2] = float(scale);
    c.Misc[3] = float(in.CaptureStride / 16);
    for (uint32_t i = 0; i < 3; ++i) c.Sun[i] = FiniteClamp(in.Settings.SunColor[i], 1, 0, 16);
    c.Sun[3] = FiniteClamp(in.Settings.SunAngularRadius, 0.035f, 0, 0.35f);
    c.Volume[0] = FiniteClamp(in.Settings.VolumeDensity, 0.012f, 0, 2);
    c.Volume[1] = FiniteClamp(in.Settings.VolumeIntensity, 3.0f, 0, 16);
    c.Volume[2] = FiniteClamp(in.Settings.VolumeDistance, 80, 0.1f, 200);
    c.Volume[3] = 0.4f;
    c.Sampling[0] = std::clamp(in.Settings.ShadowSamples, 1u, 32u);
    c.Sampling[1] = std::clamp(in.Settings.VolumeSteps, 1u, 32u);
    c.Sampling[2] = std::clamp(in.Settings.GISamples, 1u, 8u);
    c.Sampling[3] = std::min(in.AlphaCount, kDxrAlphaTextures);
    c.GI[0] = FiniteClamp(in.Settings.GIDistance, 20, 0.1f, 200);
    c.GI[1] = FiniteClamp(in.Settings.GIStrength, 0.2f, 0, 2);
    c.GI[2] = float(volume_stride);  // fog is smoother than surface lighting
    c.GI[3] = std::any_of(in.GeometryRanges.begin(), in.GeometryRanges.end(), [](const auto& r) { return r.Glass; }) ? 1.f : 0.f;
    ID3D12DescriptorHeap* heaps[] = {f.Heap.Get()};
    cl->SetDescriptorHeaps(1, heaps);
    cl->SetComputeRootSignature(p.Root.Get());
    cl->SetComputeRoot32BitConstants(0, sizeof(Constants) / 4, &c, 0);
    auto srv = f.Heap->GetGPUDescriptorHandleForHeapStart(), uav = srv;
    uav.ptr += UINT64(s_SRVCount) * p.DescriptorSize;
    cl->SetComputeRootDescriptorTable(1, srv);
    cl->SetComputeRootDescriptorTable(2, uav);
    Transition(cl.Get(), f.Vertices.Get(), f.VertexState, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    f.VertexState = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    stamp(0);
    cl->SetPipelineState(p.Convert.Get());
    cl->Dispatch((c.Dimensions[2] / 3 + 63) / 64, 1, 1);
    UAVBarrier(cl.Get());
    Transition(cl.Get(), f.Vertices.Get(), f.VertexState, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    f.VertexState = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    stamp(1);
    std::vector<DXRGeometryRange> ranges = in.GeometryRanges;
    if (ranges.empty()) ranges.push_back({0, c.Dimensions[2], in.AlphaCount != 0});
    auto kind = [](const auto& r) { return r.Glass ? 2 : (r.Alpha ? 1 : 0); };
    std::stable_sort(ranges.begin(), ranges.end(), [&](const auto& a, const auto& b) { return kind(a) < kind(b); });
    uint32_t counts[3]{};
    for (const auto& range : ranges) ++counts[kind(range)];
    std::vector<D3D12_RAYTRACING_GEOMETRY_DESC> geometries;
    uint32_t* offsets = nullptr;
    D3D12_RANGE no_read{0, 0};
    if (FAILED(f.GeometryOffsets->Map(0, &no_read, reinterpret_cast<void**>(&offsets)))) return nullptr;
    for (const auto& range : ranges) {
        auto g = p.geometry(f, range.Count);
        g.Triangles.VertexBuffer.StartAddress += uint64_t(range.First) * 16;
        if (range.Alpha && !range.Glass) g.Flags = D3D12_RAYTRACING_GEOMETRY_FLAG_NONE;
        offsets[geometries.size()] = range.First / 3;
        geometries.push_back(g);
    }
    f.GeometryOffsets->Unmap(0, nullptr);
    D3D12_RAYTRACING_INSTANCE_DESC instances[3]{};
    uint32_t first_geometry = 0;
    uint32_t instance_count = 0;
    uint32_t updated_blas = 0;
    for (uint32_t kind = 0; kind < 3; ++kind) {
        uint32_t count = counts[kind];
        if (!count) continue;
        auto* blas = kind == 2 ? f.GlassBLAS.Get() : (kind == 1 ? f.AlphaBLAS.Get() : f.BLAS.Get());
        D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC bottom{};
        bottom.Inputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
        bottom.Inputs.Flags = p.BLASFlags;
        bottom.Inputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
        bottom.Inputs.NumDescs = count;
        bottom.Inputs.pGeometryDescs = geometries.data() + first_geometry;
        if (kind == 2) {
            D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO glass_size{};
            p.Device->GetRaytracingAccelerationStructurePrebuildInfo(&bottom.Inputs, &glass_size);
            if (!glass_size.ResultDataMaxSizeInBytes) return nullptr;
            if (!f.GlassBLAS || f.GlassBLAS->GetDesc().Width < glass_size.ResultDataMaxSizeInBytes) {
                f.GlassBLAS.Reset();
                f.BLASLayout[2].clear(); f.BLASUpdates[2] = 0;
                if (!p.buffer(glass_size.ResultDataMaxSizeInBytes,
                    D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE, f.GlassBLAS)) return nullptr;
            }
            blas = f.GlassBLAS.Get();
        }
        bottom.DestAccelerationStructureData = blas->GetGPUVirtualAddress();
        bottom.ScratchAccelerationStructureData = f.Scratch->GetGPUVirtualAddress();
        std::vector<uint64_t> layout;
        if (p.AllowRefit) {
            layout.reserve(count);
            for (uint32_t i=0;i<count;++i) {
                const auto& range = ranges[first_geometry+i];
                layout.push_back((uint64_t(range.First)<<32) | range.Count);
            }
        }
        // Counts, order, geometry flags and formats must remain unchanged for a refit.
        // Converted invalid vertices are finite degenerate triangles, never inactive NaNs.
        // Rebuild periodically to limit degradation as the camera/geometry move.
        bool update = p.AllowRefit && layout == f.BLASLayout[kind] && f.BLASUpdates[kind] < 30;
        if (update) {
            bottom.Inputs.Flags |= D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PERFORM_UPDATE;
            bottom.SourceAccelerationStructureData = bottom.DestAccelerationStructureData;
            ++f.BLASUpdates[kind]; ++updated_blas;
        } else f.BLASUpdates[kind] = 0;
        cl->BuildRaytracingAccelerationStructure(&bottom, 0, nullptr);
        if (p.AllowRefit) f.BLASLayout[kind] = std::move(layout);
        UAVBarrier(cl.Get());
        auto& instance = instances[instance_count++];
        instance.Transform[0][0] = instance.Transform[1][1] = instance.Transform[2][2] = 1;
        instance.InstanceMask = 1u << kind;
        instance.InstanceID = first_geometry;
        first_geometry += count;
        instance.Flags = D3D12_RAYTRACING_INSTANCE_FLAG_TRIANGLE_CULL_DISABLE;
        instance.AccelerationStructure = blas->GetGPUVirtualAddress();
    }
    if (p.AllowRefit && in.FrameNumber % 120 == 0)
        LOGR("DXR BLAS: %u refits, %u rebuilds", updated_blas, instance_count-updated_blas);
    void* instance_data = nullptr;
    if (FAILED(f.Instances->Map(0, &no_read, &instance_data))) return nullptr;
    std::memcpy(instance_data, instances, sizeof(instances));
    f.Instances->Unmap(0, nullptr);
    D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC top{};
    top.Inputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL;
    top.Inputs.Flags = p.BuildFlags;
    top.Inputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
    top.Inputs.NumDescs = instance_count;
    top.Inputs.InstanceDescs = f.Instances->GetGPUVirtualAddress();
    top.DestAccelerationStructureData = f.TLAS->GetGPUVirtualAddress();
    top.ScratchAccelerationStructureData = f.Scratch->GetGPUVirtualAddress();
    cl->BuildRaytracingAccelerationStructure(&top, 0, nullptr);
    UAVBarrier(cl.Get());
    Transition(cl.Get(), f.Factors.Get(), f.EffectState, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    Transition(cl.Get(), f.Reflections.Get(), f.EffectState, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    Transition(cl.Get(), f.Volumetric.Get(), f.EffectState, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    Transition(cl.Get(), f.GI.Get(), f.EffectState, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    Transition(cl.Get(), f.VolumePrefix.Get(), f.EffectState, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    stamp(2);
    if (c.Dimensions[3] != 8u) {
        cl->SetPipelineState(p.Trace.Get());
        cl->Dispatch((f.TraceWidth + 7) / 8, (f.TraceHeight + 7) / 8, 1);
    }
    stamp(3); // Separate surface tracing from the volumetric march.
    if ((c.Dimensions[3] & 8u) != 0) {
        cl->SetPipelineState(p.TraceVolume.Get());
        // Launch one thread per volume cell. Sparse dispatch on the surface
        // grid left most lanes idle throughout the expensive ray march.
        const uint32_t vw = (f.TraceWidth + volume_stride - 1) / volume_stride;
        const uint32_t vh = (f.TraceHeight + volume_stride - 1) / volume_stride;
        cl->Dispatch((vw + 7) / 8, (vh + 7) / 8, 1);
    }
    UAVBarrier(cl.Get());
    Transition(cl.Get(), f.Factors.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    Transition(cl.Get(), f.Reflections.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    Transition(cl.Get(), f.Volumetric.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    Transition(cl.Get(), f.GI.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    Transition(cl.Get(), f.VolumePrefix.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    f.EffectState = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    Transition(cl.Get(), f.Output.Get(), f.OutputState, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    stamp(4);
    const bool resolve_volume = scale * volume_stride > 1 && (c.Dimensions[3] & 8u) != 0 && (c.Trace[3] == 0 || c.Trace[3] == 4);
    if (resolve_volume) {
        Transition(cl.Get(), f.VolumeQueue.Get(), f.VolumeQueueState, D3D12_RESOURCE_STATE_COPY_DEST);
        cl->CopyBufferRegion(f.VolumeQueue.Get(), 0, p.VolumeReset.Get(), 0, 16);
        Transition(cl.Get(), f.VolumeQueue.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        f.VolumeQueueState = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    }
    cl->SetPipelineState(p.Composite.Get());
    cl->Dispatch((in.Width + 7) / 8, (in.Height + 7) / 8, 1);
    UAVBarrier(cl.Get());
    stamp(5);
    if (resolve_volume) {
        auto state = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT;
        Transition(cl.Get(), f.VolumeQueue.Get(), f.VolumeQueueState, state);
        f.VolumeQueueState = state;
        cl->SetPipelineState(p.ResolveVolume.Get());
        cl->ExecuteIndirect(p.VolumeDispatch.Get(), 1, f.VolumeQueue.Get(), 0, nullptr, 0);
        UAVBarrier(cl.Get());
    }
    Transition(cl.Get(), f.Output.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    f.OutputState = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    stamp(6);
    if (in.TimestampFrequency) {
        cl->ResolveQueryData(f.Timestamps.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0, 7, f.TimingReadback.Get(), 0);
        f.TimingVolumePending = resolve_volume;
        if (resolve_volume) {
            Transition(cl.Get(), f.VolumeQueue.Get(), f.VolumeQueueState, D3D12_RESOURCE_STATE_COPY_SOURCE);
            f.VolumeQueueState = D3D12_RESOURCE_STATE_COPY_SOURCE;
            cl->CopyBufferRegion(f.TimingReadback.Get(), 7 * sizeof(uint64_t), f.VolumeQueue.Get(), 0, 16);
        }
        f.TimingPending = true;
        f.TimingFrequency = in.TimestampFrequency;
        f.TimingFrame = in.FrameNumber;
        f.TimingCapture = in.CaptureTiming;
    }
    if (!p.Reported) {
        LOGR("DXR: traced %ux%u, composited %ux%u, up to %u triangles, AO=%u shadows=%u reflections=%u volume=%u GI=%u debug=%u, %u AO/%u sun/%u volume/%u GI rays per trace pixel",
             f.TraceWidth, f.TraceHeight, in.Width, in.Height, c.Dimensions[2] / 3, unsigned(in.Settings.AmbientOcclusion),
             unsigned(in.Settings.Shadows), unsigned(in.Settings.Reflections), unsigned(in.Settings.Volumetrics),
             unsigned(in.Settings.GlobalIllumination), c.Trace[3],
             c.Trace[0], c.Sampling[0], c.Sampling[1], c.Sampling[2]);
        LOGR("DXR acceleration structures: %s", p.BuildFlags == D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_BUILD ? "prefer fast build" : "prefer fast trace");
        LOGR("DXR BLAS updates: %s", p.AllowRefit ? "enabled" : "disabled");
        p.Reported = true;
    }
    return f.Output.Get();
}

}  // namespace gpu
