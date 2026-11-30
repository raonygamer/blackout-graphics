#include "d3d/fsr.h"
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
struct FsrUpscaler::Impl {
    HMODULE dll = nullptr;
    Microsoft::WRL::ComPtr<ID3D12Device> device;
    ffxFunctions api{};
    Microsoft::WRL::ComPtr<ID3D12RootSignature> reactive_root;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> reactive_pipeline;
    std::array<Microsoft::WRL::ComPtr<ID3D12DescriptorHeap>,3> reactive_heaps;
    bool PrepareReactive(uint32_t slot) {
        if (!reactive_pipeline) {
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
            if(FAILED(hr)) return Fail("Reactive shader",hr);
            D3D12_DESCRIPTOR_RANGE ranges[2]={{D3D12_DESCRIPTOR_RANGE_TYPE_SRV,2,0,0,0},
                                             {D3D12_DESCRIPTOR_RANGE_TYPE_UAV,1,0,0,0}};
            D3D12_ROOT_PARAMETER params[3]{};
            params[0].ParameterType=D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;params[0].Constants={0,0,2};
            for(unsigned i=0;i<2;++i){params[i+1].ParameterType=D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;params[i+1].DescriptorTable={1,&ranges[i]};}
            D3D12_ROOT_SIGNATURE_DESC root{};root.NumParameters=3;root.pParameters=params;
            hr=D3D12SerializeRootSignature(&root,D3D_ROOT_SIGNATURE_VERSION_1,&signature,&error);
            if(FAILED(hr)) return Fail("Reactive signature",hr);
            hr=device->CreateRootSignature(0,signature->GetBufferPointer(),signature->GetBufferSize(),IID_PPV_ARGS(&reactive_root));
            if(FAILED(hr)) return Fail("Reactive root",hr);
            D3D12_COMPUTE_PIPELINE_STATE_DESC pipeline{};pipeline.pRootSignature=reactive_root.Get();
            pipeline.CS={code->GetBufferPointer(),code->GetBufferSize()};
            hr=device->CreateComputePipelineState(&pipeline,IID_PPV_ARGS(&reactive_pipeline));
            if(FAILED(hr)) return Fail("Reactive pipeline",hr);
        }
        if(!reactive_heaps[slot]) {
            D3D12_DESCRIPTOR_HEAP_DESC heap{};heap.Type=D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
            heap.NumDescriptors=3;heap.Flags=D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
            auto hr=device->CreateDescriptorHeap(&heap,IID_PPV_ARGS(&reactive_heaps[slot]));
            if(FAILED(hr)) return Fail("Reactive descriptors",hr);
        }
        return true;
    }
    ffxContext context = nullptr;
    std::vector<FsrVersion> versions;
    std::string error;
    uint32_t width = 0, height = 0, output_width = 0, output_height = 0;
    bool first = true;
    bool Fail(const char* operation, uint32_t code) {
        error = std::string(operation) + " failed (" + std::to_string(code) + ")";
        return false;
    }
    void Reset() {
        if (context) api.DestroyContext(&context, nullptr);
        context = nullptr;
        first = true;
    }
    ~Impl() { Reset(); if (dll) FreeLibrary(dll); }
};
FsrUpscaler::FsrUpscaler() : impl_(std::make_unique<Impl>()) {}
FsrUpscaler::~FsrUpscaler() = default;
const std::vector<FsrVersion>& FsrUpscaler::Versions() const { return impl_->versions; }
const std::string& FsrUpscaler::Error() const { return impl_->error; }
void FsrUpscaler::ResetContext() { impl_->Reset(); }
bool FsrUpscaler::Load(ID3D12Device* device, const wchar_t* path) {
    auto& p = *impl_;
    if (p.dll || !device || !path || !*path) return p.Fail("FSR load arguments", ERROR_INVALID_PARAMETER);
    p.dll = LoadLibraryExW(path, nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!p.dll) return p.Fail("FSR DLL load", GetLastError());
    ffxLoadFunctions(&p.api, p.dll);
    if (!p.api.Query || !p.api.CreateContext || !p.api.DestroyContext || !p.api.Dispatch)
        return p.Fail("FSR entry points", ERROR_PROC_NOT_FOUND);
    p.device = device;
    ffxQueryDescGetVersions query{};
    query.header.type = FFX_API_QUERY_DESC_TYPE_GET_VERSIONS;
    query.createDescType = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
    query.device = device;
    uint64_t count = 0;
    query.outputCount = &count;
    auto rc = p.api.Query(nullptr, &query.header);
    if (rc || !count || count > 128) return p.Fail("FSR version query", uint32_t(rc));
    std::vector<uint64_t> ids(count);
    std::vector<const char*> names(count);
    query.versionIds = ids.data(); query.versionNames = names.data();
    rc = p.api.Query(nullptr, &query.header);
    if (rc || count > ids.size()) return p.Fail("FSR version enumeration", uint32_t(rc));
    for (size_t i = 0; i < count; ++i) p.versions.push_back({ids[i], names[i] ? names[i] : "unnamed"});
    p.error.clear();
    return true;
}
bool FsrUpscaler::Configure(uint64_t version, uint32_t width, uint32_t height,
                           uint32_t output_width, uint32_t output_height) {
    auto& p = *impl_;
    if (!width || !height || width > output_width || height > output_height ||
        std::none_of(p.versions.begin(), p.versions.end(), [&](const auto& v) { return v.id == version; }))
        return p.Fail("FSR context arguments", ERROR_INVALID_PARAMETER);
    p.Reset();
    ffxCreateBackendDX12Desc backend{};
    backend.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12; backend.device = p.device.Get();
    ffxOverrideVersion provider{};
    provider.header.type = FFX_API_DESC_TYPE_OVERRIDE_VERSION; provider.header.pNext = &backend.header; provider.versionId = version;
    ffxCreateContextDescUpscale create{};
    create.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE; create.header.pNext = &provider.header;
    create.maxRenderSize = {width, height}; create.maxUpscaleSize = {output_width, output_height};
    auto rc = p.api.CreateContext(&p.context, &create.header, nullptr);
    if (rc || !p.context) { p.Reset(); return p.Fail("FSR context creation", uint32_t(rc)); }
    p.width = width; p.height = height; p.output_width = output_width; p.output_height = output_height;
    p.error.clear();
    return true;
}
bool FsrUpscaler::Jitter(uint64_t frame, FsrJitter& offset) {
    auto& p = *impl_;
    offset = {};
    if (!p.context) return p.Fail("FSR jitter context", ERROR_INVALID_PARAMETER);
    int32_t phases = 0;
    ffxQueryDescUpscaleGetJitterPhaseCount phase{};
    phase.header.type = FFX_API_QUERY_DESC_TYPE_UPSCALE_GETJITTERPHASECOUNT;
    phase.renderWidth = p.width; phase.displayWidth = p.output_width; phase.pOutPhaseCount = &phases;
    auto rc = p.api.Query(&p.context, &phase.header);
    if (rc || phases <= 0 || phases > 65536) return p.Fail("FSR jitter phases", uint32_t(rc));
    FsrJitter result;
    ffxQueryDescUpscaleGetJitterOffset jitter{};
    jitter.header.type = FFX_API_QUERY_DESC_TYPE_UPSCALE_GETJITTEROFFSET;
    jitter.index = int32_t(frame % uint64_t(phases)); jitter.phaseCount = phases;
    jitter.pOutX = &result.x; jitter.pOutY = &result.y;
    rc = p.api.Query(&p.context, &jitter.header);
    if (rc || !std::isfinite(result.x) || !std::isfinite(result.y) ||
        std::abs(result.x) > .5f || std::abs(result.y) > .5f) return p.Fail("FSR jitter offset", uint32_t(rc));
    result.phases = uint32_t(phases); offset = result; p.error.clear();
    return true;
}

bool FsrUpscaler::GenerateReactive(ID3D12GraphicsCommandList* commands, ID3D12Resource* opaque,
                                   ID3D12Resource* transparent, ID3D12Resource* output,
                                   uint32_t width, uint32_t height, uint32_t slot) {
    auto& p = *impl_;
    auto fits = [=](ID3D12Resource* resource) {
        if (!resource) return false;
        auto d = resource->GetDesc();
        return d.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && d.Width >= width && d.Height >= height &&
               d.DepthOrArraySize == 1 && d.SampleDesc.Count == 1;
    };
    if (!commands || !p.device || slot >= p.reactive_heaps.size() || !width || !height ||
        !fits(opaque) || !fits(transparent) || !fits(output) || output == opaque || output == transparent ||
        output->GetDesc().Format != DXGI_FORMAT_R8_UNORM ||
        !(output->GetDesc().Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS))
        return p.Fail("FSR reactive resources", ERROR_INVALID_PARAMETER);
    if(!p.PrepareReactive(slot)) return false;
    auto* heap=p.reactive_heaps[slot].Get();
    UINT stride=p.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    auto cpu=heap->GetCPUDescriptorHandleForHeapStart();
    for(auto* resource:{opaque,transparent}) {
        D3D12_SHADER_RESOURCE_VIEW_DESC view{};view.Format=resource->GetDesc().Format;
        view.ViewDimension=D3D12_SRV_DIMENSION_TEXTURE2D;view.Texture2D.MipLevels=1;
        view.Shader4ComponentMapping=D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        p.device->CreateShaderResourceView(resource,&view,cpu);cpu.ptr+=stride;
    }
    D3D12_UNORDERED_ACCESS_VIEW_DESC view{};view.Format=DXGI_FORMAT_R8_UNORM;view.ViewDimension=D3D12_UAV_DIMENSION_TEXTURE2D;
    p.device->CreateUnorderedAccessView(output,nullptr,&view,cpu);
    commands->SetDescriptorHeaps(1,&heap);commands->SetComputeRootSignature(p.reactive_root.Get());
    commands->SetPipelineState(p.reactive_pipeline.Get());
    const uint32_t size[]={width,height};commands->SetComputeRoot32BitConstants(0,2,size,0);
    auto gpu=heap->GetGPUDescriptorHandleForHeapStart();commands->SetComputeRootDescriptorTable(1,gpu);
    gpu.ptr+=2*stride;commands->SetComputeRootDescriptorTable(2,gpu);
    commands->Dispatch((width+7)/8,(height+7)/8,1);
    p.error.clear();
    return true;
}

bool FsrUpscaler::Dispatch(ID3D12GraphicsCommandList* commands, const FsrFrame& f) {
    auto& p = *impl_;
    auto fits = [](ID3D12Resource* resource, uint32_t width, uint32_t height) {
        if (!resource) return false;
        auto desc = resource->GetDesc();
        return desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && desc.Width >= width && desc.Height >= height &&
            desc.DepthOrArraySize == 1 && desc.SampleDesc.Count == 1;
    };
    if (!commands || !p.context || !f.width || !f.height || f.width > p.width || f.height > p.height ||
        f.output_width != p.output_width || f.output_height != p.output_height ||
        !fits(f.color, f.width, f.height) || !fits(f.depth, f.width, f.height) || !fits(f.motion, f.width, f.height) ||
        !fits(f.output, f.output_width, f.output_height) || f.output == f.color || f.output == f.depth || f.output == f.motion ||
        !(f.output->GetDesc().Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) ||
        (f.reactive && !fits(f.reactive, f.width, f.height)) || (f.composition && !fits(f.composition, f.width, f.height)))
        return p.Fail("FSR dispatch resources", ERROR_INVALID_PARAMETER);
    const float values[] = {f.jitter_x, f.jitter_y, f.motion_scale_x, f.motion_scale_y, f.milliseconds,
        f.near_plane, f.far_plane, f.vertical_fov, f.meters_per_unit, f.exposure, f.sharpness};
    if (!std::all_of(std::begin(values), std::end(values), [](float v) { return std::isfinite(v); }) ||
        f.milliseconds <= 0 || f.near_plane <= 0 || f.far_plane <= f.near_plane ||
        f.vertical_fov <= 0 || f.vertical_fov >= 3.14159265f || f.meters_per_unit <= 0 || f.exposure <= 0)
        return p.Fail("FSR camera data", ERROR_INVALID_PARAMETER);
    ffxDispatchDescUpscale dispatch{};
    dispatch.header.type = FFX_API_DISPATCH_DESC_TYPE_UPSCALE;
    dispatch.commandList = commands;
    dispatch.color = ffxApiGetResourceDX12(f.color); dispatch.depth = ffxApiGetResourceDX12(f.depth);
    dispatch.motionVectors = ffxApiGetResourceDX12(f.motion);
    dispatch.output = ffxApiGetResourceDX12(f.output, FFX_API_RESOURCE_STATE_UNORDERED_ACCESS);
    if (f.reactive) dispatch.reactive = ffxApiGetResourceDX12(f.reactive);
    if (f.composition) dispatch.transparencyAndComposition = ffxApiGetResourceDX12(f.composition);
    dispatch.sharpness = std::clamp(f.sharpness, 0.f, 1.f);
    dispatch.enableSharpening = dispatch.sharpness > 0;
    dispatch.renderSize = {f.width, f.height}; dispatch.upscaleSize = {f.output_width, f.output_height};
    dispatch.jitterOffset = {f.jitter_x, f.jitter_y}; dispatch.motionVectorScale = {f.motion_scale_x, f.motion_scale_y};
    dispatch.frameTimeDelta = f.milliseconds; dispatch.preExposure = f.exposure; dispatch.reset = p.first || f.reset;
    dispatch.cameraNear = f.near_plane; dispatch.cameraFar = f.far_plane;
    dispatch.cameraFovAngleVertical = f.vertical_fov; dispatch.viewSpaceToMetersFactor = f.meters_per_unit;
    auto rc = p.api.Dispatch(&p.context, &dispatch.header);
    if (rc) { p.first = true; return p.Fail("FSR dispatch", uint32_t(rc)); }
    p.first = false; p.error.clear();
    return true;
}
}
#endif
