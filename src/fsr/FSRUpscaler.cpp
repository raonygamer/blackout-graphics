#include "d3d/FSRUpscaler.hpp"
#ifdef BLACK_ENABLE_FSR
#include <windows.h>
#include <d3dcompiler.h>
#include <array>
#include <wrl/client.h>
#include <ffx_api_loader.h>
#include <ffx_upscale.h>
#include <dx12/ffx_api_dx12.h>
#include <algorithm>
#include <cmath>

namespace gpu {
struct FSRUpscaler::Impl {
    HMODULE DLL = nullptr;
    Microsoft::WRL::ComPtr<ID3D12Device> Device;
    ffxFunctions API{};
    Microsoft::WRL::ComPtr<ID3D12RootSignature> ReactiveRoot;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> ReactivePipeline;
    std::array<Microsoft::WRL::ComPtr<ID3D12DescriptorHeap>,3> ReactiveHeaps;
    bool prepareReactive(uint32_t slot) {
        if (!ReactivePipeline) {
            static constexpr char shader[] = R"(
Texture2D<float4> opaque : register(t0);
Texture2D<float4> transparent : register(t1);
RWTexture2D<float> reactive : register(u0);
cbuffer Params : register(b0) { uint2 size; };
[numthreads(8,8,1)] void main(uint3 id : SV_DispatchThreadID) {
    if(any(id.xy>=size)) return;
    float3 delta=abs(transparent.Load(int3(id.xy,0)).rgb-opaque.Load(int3(id.xy,0)).rgb);
    reactive[id.xy]=all(isfinite(delta))?saturate(max(delta.r,max(delta.g,delta.b))):1;
})";
            Microsoft::WRL::ComPtr<ID3DBlob> code, error, signature;
            auto hr=D3DCompile(shader,sizeof(shader)-1,"reactive mask",nullptr,nullptr,"main","cs_5_0",
                               D3DCOMPILE_OPTIMIZATION_LEVEL3,0,&code,&error);
            if(FAILED(hr)) return fail("Reactive shader",hr);
            D3D12_DESCRIPTOR_RANGE ranges[2]={{D3D12_DESCRIPTOR_RANGE_TYPE_SRV,2,0,0,0},
                                             {D3D12_DESCRIPTOR_RANGE_TYPE_UAV,1,0,0,0}};
            D3D12_ROOT_PARAMETER params[3]{};
            params[0].ParameterType=D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;params[0].Constants={0,0,2};
            for(unsigned i=0;i<2;++i){params[i+1].ParameterType=D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;params[i+1].DescriptorTable={1,&ranges[i]};}
            D3D12_ROOT_SIGNATURE_DESC root{};root.NumParameters=3;root.pParameters=params;
            hr=D3D12SerializeRootSignature(&root,D3D_ROOT_SIGNATURE_VERSION_1,&signature,&error);
            if(FAILED(hr)) return fail("Reactive signature",hr);
            hr=Device->CreateRootSignature(0,signature->GetBufferPointer(),signature->GetBufferSize(),IID_PPV_ARGS(&ReactiveRoot));
            if(FAILED(hr)) return fail("Reactive root",hr);
            D3D12_COMPUTE_PIPELINE_STATE_DESC pipeline{};pipeline.pRootSignature=ReactiveRoot.Get();
            pipeline.CS={code->GetBufferPointer(),code->GetBufferSize()};
            hr=Device->CreateComputePipelineState(&pipeline,IID_PPV_ARGS(&ReactivePipeline));
            if(FAILED(hr)) return fail("Reactive pipeline",hr);
        }
        if(!ReactiveHeaps[slot]) {
            D3D12_DESCRIPTOR_HEAP_DESC heap{};heap.Type=D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
            heap.NumDescriptors=3;heap.Flags=D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
            auto hr=Device->CreateDescriptorHeap(&heap,IID_PPV_ARGS(&ReactiveHeaps[slot]));
            if(FAILED(hr)) return fail("Reactive descriptors",hr);
        }
        return true;
    }
    ffxContext Context = nullptr;
    std::vector<FSRVersion> Versions;
    std::string Error;
    uint32_t Width = 0, Height = 0, OutputWidth = 0, OutputHeight = 0;
    bool First = true;
    bool fail(const char* operation, uint32_t code) {
        Error = std::string(operation) + " failed (" + std::to_string(code) + ")";
        return false;
    }
    void reset() {
        if (Context) API.DestroyContext(&Context, nullptr);
        Context = nullptr;
        First = true;
    }
    ~Impl() { reset(); if (DLL) FreeLibrary(DLL); }
};
FSRUpscaler::FSRUpscaler() : m_Impl(std::make_unique<Impl>()) {}
FSRUpscaler::~FSRUpscaler() = default;
const std::vector<FSRVersion>& FSRUpscaler::versions() const { return m_Impl->Versions; }
const std::string& FSRUpscaler::error() const { return m_Impl->Error; }
void FSRUpscaler::resetContext() { m_Impl->reset(); }
bool FSRUpscaler::load(ID3D12Device* device, const wchar_t* path) {
    auto& p = *m_Impl;
    if (p.DLL || !device || !path || !*path) return p.fail("FSR load arguments", ERROR_INVALID_PARAMETER);
    p.DLL = LoadLibraryExW(path, nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!p.DLL) return p.fail("FSR DLL load", GetLastError());
    ffxLoadFunctions(&p.API, p.DLL);
    if (!p.API.Query || !p.API.CreateContext || !p.API.DestroyContext || !p.API.Dispatch)
        return p.fail("FSR entry points", ERROR_PROC_NOT_FOUND);
    p.Device = device;
    ffxQueryDescGetVersions query{};
    query.header.type = FFX_API_QUERY_DESC_TYPE_GET_VERSIONS;
    query.createDescType = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
    query.device = device;
    uint64_t count = 0;
    query.outputCount = &count;
    auto rc = p.API.Query(nullptr, &query.header);
    if (rc || !count || count > 128) return p.fail("FSR version query", uint32_t(rc));
    std::vector<uint64_t> ids(count);
    std::vector<const char*> names(count);
    query.versionIds = ids.data(); query.versionNames = names.data();
    rc = p.API.Query(nullptr, &query.header);
    if (rc || count > ids.size()) return p.fail("FSR version enumeration", uint32_t(rc));
    for (size_t i = 0; i < count; ++i) p.Versions.push_back({ids[i], names[i] ? names[i] : "unnamed"});
    p.Error.clear();
    return true;
}
bool FSRUpscaler::configure(uint64_t version, uint32_t width, uint32_t height,
                           uint32_t output_width, uint32_t output_height) {
    auto& p = *m_Impl;
    if (!width || !height || width > output_width || height > output_height ||
        std::none_of(p.Versions.begin(), p.Versions.end(), [&](const auto& v) { return v.ID == version; }))
        return p.fail("FSR context arguments", ERROR_INVALID_PARAMETER);
    p.reset();
    ffxCreateBackendDX12Desc backend{};
    backend.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12; backend.device = p.Device.Get();
    ffxOverrideVersion provider{};
    provider.header.type = FFX_API_DESC_TYPE_OVERRIDE_VERSION; provider.header.pNext = &backend.header; provider.versionId = version;
    ffxCreateContextDescUpscale create{};
    create.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE; create.header.pNext = &provider.header;
    create.maxRenderSize = {width, height}; create.maxUpscaleSize = {output_width, output_height};
    auto rc = p.API.CreateContext(&p.Context, &create.header, nullptr);
    if (rc || !p.Context) { p.reset(); return p.fail("FSR context creation", uint32_t(rc)); }
    p.Width = width; p.Height = height; p.OutputWidth = output_width; p.OutputHeight = output_height;
    p.Error.clear();
    return true;
}
bool FSRUpscaler::jitter(uint64_t frame, FSRJitter& offset) {
    auto& p = *m_Impl;
    offset = {};
    if (!p.Context) return p.fail("FSR jitter context", ERROR_INVALID_PARAMETER);
    int32_t phases = 0;
    ffxQueryDescUpscaleGetJitterPhaseCount phase{};
    phase.header.type = FFX_API_QUERY_DESC_TYPE_UPSCALE_GETJITTERPHASECOUNT;
    phase.renderWidth = p.Width; phase.displayWidth = p.OutputWidth; phase.pOutPhaseCount = &phases;
    auto rc = p.API.Query(&p.Context, &phase.header);
    if (rc || phases <= 0 || phases > 65536) return p.fail("FSR jitter phases", uint32_t(rc));
    FSRJitter result;
    ffxQueryDescUpscaleGetJitterOffset jitter{};
    jitter.header.type = FFX_API_QUERY_DESC_TYPE_UPSCALE_GETJITTEROFFSET;
    jitter.index = int32_t(frame % uint64_t(phases)); jitter.phaseCount = phases;
    jitter.pOutX = &result.X; jitter.pOutY = &result.Y;
    rc = p.API.Query(&p.Context, &jitter.header);
    if (rc || !std::isfinite(result.X) || !std::isfinite(result.Y) ||
        std::abs(result.X) > .5f || std::abs(result.Y) > .5f) return p.fail("FSR jitter offset", uint32_t(rc));
    result.Phases = uint32_t(phases); offset = result; p.Error.clear();
    return true;
}

bool FSRUpscaler::generateReactive(ID3D12GraphicsCommandList* commands, ID3D12Resource* opaque,
                                   ID3D12Resource* transparent, ID3D12Resource* output,
                                   uint32_t width, uint32_t height, uint32_t slot) {
    auto& p = *m_Impl;
    auto fits = [=](ID3D12Resource* resource) {
        if (!resource) return false;
        auto d = resource->GetDesc();
        return d.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && d.Width >= width && d.Height >= height &&
               d.DepthOrArraySize == 1 && d.SampleDesc.Count == 1;
    };
    if (!commands || !p.Device || slot >= p.ReactiveHeaps.size() || !width || !height ||
        !fits(opaque) || !fits(transparent) || !fits(output) || output == opaque || output == transparent ||
        output->GetDesc().Format != DXGI_FORMAT_R8_UNORM ||
        !(output->GetDesc().Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS))
        return p.fail("FSR reactive resources", ERROR_INVALID_PARAMETER);
    if(!p.prepareReactive(slot)) return false;
    auto* heap=p.ReactiveHeaps[slot].Get();
    UINT stride=p.Device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    auto cpu=heap->GetCPUDescriptorHandleForHeapStart();
    for(auto* resource:{opaque,transparent}) {
        D3D12_SHADER_RESOURCE_VIEW_DESC view{};view.Format=resource->GetDesc().Format;
        view.ViewDimension=D3D12_SRV_DIMENSION_TEXTURE2D;view.Texture2D.MipLevels=1;
        view.Shader4ComponentMapping=D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        p.Device->CreateShaderResourceView(resource,&view,cpu);cpu.ptr+=stride;
    }
    D3D12_UNORDERED_ACCESS_VIEW_DESC view{};view.Format=DXGI_FORMAT_R8_UNORM;view.ViewDimension=D3D12_UAV_DIMENSION_TEXTURE2D;
    p.Device->CreateUnorderedAccessView(output,nullptr,&view,cpu);
    commands->SetDescriptorHeaps(1,&heap);commands->SetComputeRootSignature(p.ReactiveRoot.Get());
    commands->SetPipelineState(p.ReactivePipeline.Get());
    const uint32_t size[]={width,height};commands->SetComputeRoot32BitConstants(0,2,size,0);
    auto gpu=heap->GetGPUDescriptorHandleForHeapStart();commands->SetComputeRootDescriptorTable(1,gpu);
    gpu.ptr+=2*stride;commands->SetComputeRootDescriptorTable(2,gpu);
    commands->Dispatch((width+7)/8,(height+7)/8,1);
    p.Error.clear();
    return true;
}

bool FSRUpscaler::dispatch(ID3D12GraphicsCommandList* commands, const FSRFrame& f) {
    auto& p = *m_Impl;
    auto fits = [](ID3D12Resource* resource, uint32_t width, uint32_t height) {
        if (!resource) return false;
        auto desc = resource->GetDesc();
        return desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && desc.Width >= width && desc.Height >= height &&
            desc.DepthOrArraySize == 1 && desc.SampleDesc.Count == 1;
    };
    if (!commands || !p.Context || !f.Width || !f.Height || f.Width > p.Width || f.Height > p.Height ||
        f.OutputWidth != p.OutputWidth || f.OutputHeight != p.OutputHeight ||
        !fits(f.Color, f.Width, f.Height) || !fits(f.Depth, f.Width, f.Height) || !fits(f.Motion, f.Width, f.Height) ||
        !fits(f.Output, f.OutputWidth, f.OutputHeight) || f.Output == f.Color || f.Output == f.Depth || f.Output == f.Motion ||
        !(f.Output->GetDesc().Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) ||
        (f.Reactive && !fits(f.Reactive, f.Width, f.Height)) || (f.Composition && !fits(f.Composition, f.Width, f.Height)))
        return p.fail("FSR dispatch resources", ERROR_INVALID_PARAMETER);
    const float values[] = {f.JitterX, f.JitterY, f.MotionScaleX, f.MotionScaleY, f.Milliseconds,
        f.NearPlane, f.FarPlane, f.VerticalFOV, f.MetersPerUnit, f.Exposure, f.Sharpness};
    if (!std::all_of(std::begin(values), std::end(values), [](float v) { return std::isfinite(v); }) ||
        f.Milliseconds <= 0 || f.NearPlane <= 0 || f.FarPlane <= f.NearPlane ||
        f.VerticalFOV <= 0 || f.VerticalFOV >= 3.14159265f || f.MetersPerUnit <= 0 || f.Exposure <= 0)
        return p.fail("FSR camera data", ERROR_INVALID_PARAMETER);
    ffxDispatchDescUpscale dispatch{};
    dispatch.header.type = FFX_API_DISPATCH_DESC_TYPE_UPSCALE;
    dispatch.commandList = commands;
    dispatch.color = ffxApiGetResourceDX12(f.Color); dispatch.depth = ffxApiGetResourceDX12(f.Depth);
    dispatch.motionVectors = ffxApiGetResourceDX12(f.Motion);
    dispatch.output = ffxApiGetResourceDX12(f.Output, FFX_API_RESOURCE_STATE_UNORDERED_ACCESS);
    if (f.Reactive) dispatch.reactive = ffxApiGetResourceDX12(f.Reactive);
    if (f.Composition) dispatch.transparencyAndComposition = ffxApiGetResourceDX12(f.Composition);
    dispatch.sharpness = std::clamp(f.Sharpness, 0.f, 1.f);
    dispatch.enableSharpening = dispatch.sharpness > 0;
    dispatch.renderSize = {f.Width, f.Height}; dispatch.upscaleSize = {f.OutputWidth, f.OutputHeight};
    dispatch.jitterOffset = {f.JitterX, f.JitterY}; dispatch.motionVectorScale = {f.MotionScaleX, f.MotionScaleY};
    dispatch.frameTimeDelta = f.Milliseconds; dispatch.preExposure = f.Exposure; dispatch.reset = p.First || f.Reset;
    dispatch.cameraNear = f.NearPlane; dispatch.cameraFar = f.FarPlane;
    dispatch.cameraFovAngleVertical = f.VerticalFOV; dispatch.viewSpaceToMetersFactor = f.MetersPerUnit;
    auto rc = p.API.Dispatch(&p.Context, &dispatch.header);
    if (rc) { p.First = true; return p.fail("FSR dispatch", uint32_t(rc)); }
    p.First = false; p.Error.clear();
    return true;
}
}
#endif
