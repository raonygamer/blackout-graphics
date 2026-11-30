#pragma once
#include "d3d/DXREffects.hpp"
#include <wrl/client.h>

namespace gpu {
using Microsoft::WRL::ComPtr;
constexpr uint32_t s_SRVCount = 17 + kDxrAlphaTextures, s_UAVCount = 9;
constexpr DXGI_FORMAT s_FactorFormat = DXGI_FORMAT_R16G16B16A16_FLOAT;
constexpr DXGI_FORMAT s_OutputFormat = DXGI_FORMAT_R16G16B16A16_FLOAT;

struct DXREffects::Impl {
    struct Frame {
        ComPtr<ID3D12Resource> Vertices, Scratch, BLAS, AlphaBLAS, GlassBLAS, TLAS, Instances, Output, Factors, Reflections, Volumetric, GI, GeometryOffsets, VolumeQueue, VolumePrefix;
        uint32_t GeometryCapacity = 0;
        ComPtr<ID3D12DescriptorHeap> Heap;
        ComPtr<ID3D12QueryHeap> Timestamps;
        ComPtr<ID3D12Resource> TimingReadback;
        bool TimingPending = false, TimingVolumePending = false;
        bool TimingCapture = false;
        uint64_t TimingFrequency = 0, TimingFrame = 0;
        uint32_t Width = 0, Height = 0, TraceWidth = 0, TraceHeight = 0, PrefixStride = 0;
        D3D12_RESOURCE_STATES VertexState = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        D3D12_RESOURCE_STATES OutputState = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        D3D12_RESOURCE_STATES EffectState = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        D3D12_RESOURCE_STATES VolumeQueueState = D3D12_RESOURCE_STATE_COPY_DEST;
        uint64_t UsedFrame = UINT64_MAX;
        std::array<std::vector<uint64_t>,3> BLASLayout;
        std::array<uint32_t,3> BLASUpdates{};
    };
    ComPtr<ID3D12Device5> Device;
    ComPtr<ID3D12RootSignature> Root;
    ComPtr<ID3D12PipelineState> Convert, Trace, Composite, ResolveVolume, TraceVolume;
    ComPtr<ID3D12CommandSignature> VolumeDispatch;
    ComPtr<ID3D12Resource> VolumeReset;
    std::array<Frame, DXREffects::Frames> Frames;
    const D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAGS BuildFlags =
        std::getenv("BLACK_DXR_FAST_BUILD") ? D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_BUILD :
                                            D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE;
    const bool AllowRefit = [] {
        const char* setting = std::getenv("BLACK_DXR_REFIT");
        return !setting || std::strcmp(setting, "0") != 0;
    }();
    const D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAGS BLASFlags = BuildFlags |
        (AllowRefit ? D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_UPDATE : D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_NONE);
    UINT DescriptorSize = 0;
    bool Ready = false, Failed = false, Reported = false;
    double TimingSum[6] = {}, TimingMax = 0, TimingWork = 0;
    unsigned TimingCount = 0;

    bool fail(const char* operation, HRESULT hr);
    bool buffer(uint64_t bytes, D3D12_RESOURCE_STATES state, ComPtr<ID3D12Resource>& out,
                D3D12_HEAP_TYPE heap = D3D12_HEAP_TYPE_DEFAULT);
    D3D12_RAYTRACING_GEOMETRY_DESC geometry(Frame& f, uint32_t count);
    bool prepare(Frame& f, uint32_t width, uint32_t height, uint32_t scale, uint32_t volume_stride, uint64_t frame_number, uint32_t geometry_count);
    D3D12_CPU_DESCRIPTOR_HANDLE cpu(Frame& f, uint32_t index);
    void textureView(Frame& f, uint32_t slot, ID3D12Resource* resource, DXGI_FORMAT format, bool ms, bool stencil = false);
    void views(Frame& f, const DXRFrame& in);
};
}
