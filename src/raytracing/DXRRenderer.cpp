#include "d3d/raytracing.h"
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
constexpr uint32_t kSrvCount = 17 + kDxrAlphaTextures, kUavCount = 9;
constexpr DXGI_FORMAT kFactorFormat = DXGI_FORMAT_R16G16B16A16_FLOAT;
constexpr DXGI_FORMAT kOutputFormat = DXGI_FORMAT_R16G16B16A16_FLOAT;

struct Constants {
    float projection[4];
    float depth[4];
    float viewport[4];
    uint32_t dimensions[4];
    float tuning[4];
    float light[4];
    uint32_t trace[4];
    float misc[4];
    float sun[4];
    float volume[4];
    uint32_t sampling[4];
    float gi[4];
    float jitter[4];
    float fog[4];
};
static_assert(sizeof(Constants) == 56 * sizeof(uint32_t));

void UavBarrier(ID3D12GraphicsCommandList* cl) {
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

struct DxrEffects::Impl {
    struct Frame {
        ComPtr<ID3D12Resource> vertices, scratch, blas, alpha_blas, glass_blas, tlas, instances, output, factors, reflections, volumetric, gi, geometry_offsets, volume_queue, volume_prefix;
        uint32_t geometry_capacity = 0;
        ComPtr<ID3D12DescriptorHeap> heap;
        ComPtr<ID3D12QueryHeap> timestamps;
        ComPtr<ID3D12Resource> timing_readback;
        bool timing_pending = false, timing_volume_pending = false;
        bool timing_capture = false;
        uint64_t timing_frequency = 0, timing_frame = 0;
        uint32_t width = 0, height = 0, trace_width = 0, trace_height = 0, prefix_stride = 0;
        D3D12_RESOURCE_STATES vertex_state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        D3D12_RESOURCE_STATES output_state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        D3D12_RESOURCE_STATES effect_state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        D3D12_RESOURCE_STATES volume_queue_state = D3D12_RESOURCE_STATE_COPY_DEST;
        uint64_t used_frame = UINT64_MAX;
        std::array<std::vector<uint64_t>,3> blas_layout;
        std::array<uint32_t,3> blas_updates{};
    };
    ComPtr<ID3D12Device5> device;
    ComPtr<ID3D12RootSignature> root;
    ComPtr<ID3D12PipelineState> convert, trace, composite, resolve_volume, trace_volume;
    ComPtr<ID3D12CommandSignature> volume_dispatch;
    ComPtr<ID3D12Resource> volume_reset;
    std::array<Frame, kFrames> frames;
    const D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAGS build_flags =
        std::getenv("BLACK_DXR_FAST_BUILD") ? D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_BUILD :
                                            D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE;
    const bool allow_refit = [] {
        const char* setting = std::getenv("BLACK_DXR_REFIT");
        return !setting || std::strcmp(setting, "0") != 0;
    }();
    const D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAGS blas_flags = build_flags |
        (allow_refit ? D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_UPDATE : D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_NONE);
    UINT descriptor_size = 0;
    bool ready = false, failed = false, reported = false;
    double timing_sum[6] = {}, timing_max = 0, timing_work = 0;
    unsigned timing_count = 0;

    bool Fail(const char* operation, HRESULT hr) {
        LOGE("DXR: %s failed (0x%08lX); keeping the rasterized scene", operation, static_cast<unsigned long>(hr));
        failed = true;
        return false;
    }

    bool Buffer(uint64_t bytes, D3D12_RESOURCE_STATES state, ComPtr<ID3D12Resource>& out,
                D3D12_HEAP_TYPE heap = D3D12_HEAP_TYPE_DEFAULT) {
        D3D12_HEAP_PROPERTIES hp{heap};
        D3D12_RESOURCE_DESC d{};
        d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        d.Width = std::max<uint64_t>(bytes, 256);
        d.Height = 1;
        d.DepthOrArraySize = d.MipLevels = 1;
        d.SampleDesc.Count = 1;
        d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (heap == D3D12_HEAP_TYPE_DEFAULT) d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        HRESULT hr = device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, state, nullptr,
                                                     IID_PPV_ARGS(&out));
        return SUCCEEDED(hr) || Fail("buffer allocation", hr);
    }

    D3D12_RAYTRACING_GEOMETRY_DESC Geometry(Frame& f, uint32_t count) {
        D3D12_RAYTRACING_GEOMETRY_DESC g{};
        g.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
        g.Flags = D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE;
        g.Triangles.VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;
        g.Triangles.VertexCount = count;
        g.Triangles.VertexBuffer.StartAddress = f.vertices->GetGPUVirtualAddress();
        g.Triangles.VertexBuffer.StrideInBytes = 4 * sizeof(float);
        return g;
    }

    bool Prepare(Frame& f, uint32_t width, uint32_t height, uint32_t scale, uint32_t volume_stride, uint64_t frame_number, uint32_t geometry_count) {
        if (!f.vertices || f.geometry_capacity < geometry_count) {
            // Camera movement can introduce one more material range at a time.
            // Grow in buckets instead of reallocating the AS resources on each
            // new high-water mark, and retain the fixed-size vertex buffer.
            uint32_t capacity = 16;
            while (capacity < geometry_count) capacity *= 2;
            geometry_count = capacity;
            if (!f.vertices) {
                if (!Buffer(uint64_t(kMaxVertices) * 16, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, f.vertices)) return false;
                f.vertex_state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
            }
            for (auto& layout : f.blas_layout) layout.clear();
            f.blas_updates = {};
            std::vector<D3D12_RAYTRACING_GEOMETRY_DESC> sizing(geometry_count);
            uint32_t each = kMaxVertices / geometry_count / 3 * 3;
            for (uint32_t i = 0; i < geometry_count; ++i)
                sizing[i] = Geometry(f, i + 1 == geometry_count ? kMaxVertices - each * i : each);
            f.geometry_capacity = geometry_count;
            if (!Buffer(256 * sizeof(uint32_t), D3D12_RESOURCE_STATE_GENERIC_READ, f.geometry_offsets, D3D12_HEAP_TYPE_UPLOAD)) return false;
            D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS bottom{};
            bottom.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
            bottom.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
            bottom.NumDescs = geometry_count;
            bottom.pGeometryDescs = sizing.data();
            bottom.Flags = blas_flags;
            D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO bi{}, ti{};
            device->GetRaytracingAccelerationStructurePrebuildInfo(&bottom, &bi);
            D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS top{};
            top.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL;
            top.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
            top.NumDescs = 3;
            top.Flags = build_flags;
            device->GetRaytracingAccelerationStructurePrebuildInfo(&top, &ti);
            if (!bi.ResultDataMaxSizeInBytes || !ti.ResultDataMaxSizeInBytes)
                return Fail("acceleration structure sizing", E_FAIL);
            if (!Buffer(bi.ResultDataMaxSizeInBytes, D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE, f.blas) ||
                !Buffer(bi.ResultDataMaxSizeInBytes, D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE, f.alpha_blas) ||
                !Buffer(ti.ResultDataMaxSizeInBytes, D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE, f.tlas) ||
                !Buffer(std::max({bi.ScratchDataSizeInBytes, bi.UpdateScratchDataSizeInBytes, ti.ScratchDataSizeInBytes}), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, f.scratch) ||
                !Buffer(3 * sizeof(D3D12_RAYTRACING_INSTANCE_DESC), D3D12_RESOURCE_STATE_GENERIC_READ, f.instances, D3D12_HEAP_TYPE_UPLOAD))
                return false;
            D3D12_RAYTRACING_INSTANCE_DESC instance{};
            instance.Transform[0][0] = instance.Transform[1][1] = instance.Transform[2][2] = 1;
            instance.InstanceMask = 0xff;
            instance.Flags = D3D12_RAYTRACING_INSTANCE_FLAG_TRIANGLE_CULL_DISABLE;
            instance.AccelerationStructure = f.blas->GetGPUVirtualAddress();
            void* mapped = nullptr;
            D3D12_RANGE no_read{0, 0};
            HRESULT hr = f.instances->Map(0, &no_read, &mapped);
            if (FAILED(hr)) return Fail("instance map", hr);
            std::memcpy(mapped, &instance, sizeof(instance));
            f.instances->Unmap(0, nullptr);
            D3D12_DESCRIPTOR_HEAP_DESC hd{};
            hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
            hd.NumDescriptors = kSrvCount + kUavCount;
            hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
            hr = device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&f.heap));
            if (FAILED(hr)) return Fail("descriptor heap", hr);
        }
        if (!f.output || f.width != width || f.height != height) {
            // Resizing a slot in the same unfenced frame could release a resource
            // already referenced by recorded commands. Let the next frame retry.
            if (f.output && f.used_frame == frame_number) return false;
            D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
            D3D12_RESOURCE_DESC td{};
            td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            td.Width = width;
            td.Height = height;
            td.DepthOrArraySize = td.MipLevels = 1;
            td.Format = kOutputFormat;
            td.SampleDesc.Count = 1;
            td.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
            ComPtr<ID3D12Resource> output;
            HRESULT hr = device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td,
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&output));
            if (FAILED(hr)) return Fail("output texture", hr);
            ComPtr<ID3D12Resource> volume_queue;
            if (!Buffer(16 + uint64_t(width) * height * 4, D3D12_RESOURCE_STATE_COPY_DEST, volume_queue)) return false;
            f.volume_queue = std::move(volume_queue);
            f.volume_queue_state = D3D12_RESOURCE_STATE_COPY_DEST;
            f.output = std::move(output);
            f.width = width;
            f.height = height;
            f.output_state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        }
        const uint32_t tw = (width + scale - 1) / scale, th = (height + scale - 1) / scale;
        if (!f.factors || f.trace_width != tw || f.trace_height != th || f.prefix_stride != volume_stride) {
            if (f.factors && f.used_frame == frame_number) return false;
            D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
            D3D12_RESOURCE_DESC td{};
            td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            td.Width = tw;
            td.Height = th;
            td.DepthOrArraySize = td.MipLevels = 1;
            td.SampleDesc.Count = 1;
            td.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
            ComPtr<ID3D12Resource> factors, reflections, volumetric, gi;
            td.Format = kFactorFormat;
            HRESULT hr = device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td,
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&factors));
            if (FAILED(hr)) return Fail("effect factor texture", hr);
            td.Format = kOutputFormat;
            hr = device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td,
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&reflections));
            if (FAILED(hr)) return Fail("reflection texture", hr);
            hr = device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td,
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&volumetric));
            if (FAILED(hr)) return Fail("volumetric texture", hr);
            hr = device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td,
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&gi));
            if (FAILED(hr)) return Fail("diffuse bounce texture", hr);
            td.Width = scale * volume_stride > 1 ? (tw + volume_stride - 1) / volume_stride : 1;
            td.Height = scale * volume_stride > 1 ? (th + volume_stride - 1) / volume_stride : 1;
            td.DepthOrArraySize = 35;
            td.Format = DXGI_FORMAT_R32_FLOAT;
            ComPtr<ID3D12Resource> prefix;
            hr = device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td,
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&prefix));
            if (FAILED(hr)) return Fail("volume prefix texture", hr);
            f.volume_prefix = std::move(prefix);
            f.gi = std::move(gi);
            f.volumetric = std::move(volumetric);
            f.factors = std::move(factors);
            f.reflections = std::move(reflections);
            f.prefix_stride = volume_stride;
            f.trace_width = tw;
            f.trace_height = th;
            f.effect_state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        }
        return true;
    }

    D3D12_CPU_DESCRIPTOR_HANDLE Cpu(Frame& f, uint32_t index) {
        auto handle = f.heap->GetCPUDescriptorHandleForHeapStart();
        handle.ptr += SIZE_T(index) * descriptor_size;
        return handle;
    }
    void TextureView(Frame& f, uint32_t slot, ID3D12Resource* resource, DXGI_FORMAT format, bool ms, bool stencil = false) {
        D3D12_SHADER_RESOURCE_VIEW_DESC v{};
        v.Format = format;
        v.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        v.ViewDimension = ms ? D3D12_SRV_DIMENSION_TEXTURE2DMS : D3D12_SRV_DIMENSION_TEXTURE2D;
        if (!ms) {
            v.Texture2D.MipLevels = 1;
            v.Texture2D.PlaneSlice = stencil ? 1 : 0;
        }
        device->CreateShaderResourceView(resource, &v, Cpu(f, slot));
    }
    void Views(Frame& f, const DxrFrame& in) {
        D3D12_SHADER_RESOURCE_VIEW_DESC as{};
        as.ViewDimension = D3D12_SRV_DIMENSION_RAYTRACING_ACCELERATION_STRUCTURE;
        as.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        as.RaytracingAccelerationStructure.Location = f.tlas->GetGPUVirtualAddress();
        device->CreateShaderResourceView(nullptr, &as, Cpu(f, 0));
        bool ms = in.samples > 1;
        TextureView(f, 1, ms ? nullptr : in.depth, in.depth_format, false);
        TextureView(f, 2, ms ? in.depth : nullptr, in.depth_format, true);
        TextureView(f, 3, ms ? nullptr : in.color, in.color_format, false);
        TextureView(f, 4, ms ? in.color : nullptr, in.color_format, true);
        const bool float_depth = in.depth_format == DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
        const bool stencil = float_depth || in.depth_format == DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
        const auto stencil_format = float_depth ? DXGI_FORMAT_X32_TYPELESS_G8X24_UINT : DXGI_FORMAT_X24_TYPELESS_G8_UINT;
        TextureView(f, 5, !ms && stencil ? in.depth : nullptr, stencil_format, false, true);
        TextureView(f, 6, ms && stencil ? in.depth : nullptr, stencil_format, true, true);
        D3D12_SHADER_RESOURCE_VIEW_DESC buffer{};
        buffer.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        buffer.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        buffer.Buffer.NumElements = std::min(in.vertex_count, kMaxVertices) * (in.capture_stride / 16);
        buffer.Buffer.StructureByteStride = 16;
        device->CreateShaderResourceView(in.clip_vertices, &buffer, Cpu(f, 7));
        buffer.Format = DXGI_FORMAT_R32_TYPELESS;
        buffer.Buffer.NumElements = 2;
        buffer.Buffer.StructureByteStride = 0;
        buffer.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
        device->CreateShaderResourceView(in.capture_count, &buffer, Cpu(f, 8));
        TextureView(f, 9, f.factors.Get(), kFactorFormat, false);
        TextureView(f, 10, f.reflections.Get(), kOutputFormat, false);
        TextureView(f, 11, f.volumetric.Get(), kOutputFormat, false);
        TextureView(f, 12, f.gi.Get(), kOutputFormat, false);
        for (uint32_t i = 0; i < kDxrAlphaTextures; ++i) {
            if (i < in.alpha_count && in.alpha_textures[i].resource)
                device->CreateShaderResourceView(in.alpha_textures[i].resource, &in.alpha_textures[i].view, Cpu(f, 13 + i));
            else TextureView(f, 13 + i, nullptr, DXGI_FORMAT_R8G8B8A8_UNORM, false);
        }
        D3D12_SHADER_RESOURCE_VIEW_DESC offsets{};
        offsets.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        offsets.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        offsets.Buffer.NumElements = 256;
        offsets.Buffer.StructureByteStride = sizeof(uint32_t);
        device->CreateShaderResourceView(f.geometry_offsets.Get(), &offsets, Cpu(f, 13 + kDxrAlphaTextures));
        D3D12_SHADER_RESOURCE_VIEW_DESC work{};
        work.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        work.Format = DXGI_FORMAT_R32_TYPELESS;
        work.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        work.Buffer.NumElements = UINT(f.volume_queue->GetDesc().Width / 4);
        work.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
        device->CreateShaderResourceView(f.volume_queue.Get(), &work, Cpu(f, 14 + kDxrAlphaTextures));
        D3D12_UNORDERED_ACCESS_VIEW_DESC queue{};
        queue.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        queue.Format = DXGI_FORMAT_R32_TYPELESS;
        queue.Buffer.NumElements = work.Buffer.NumElements;
        queue.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
        device->CreateUnorderedAccessView(f.volume_queue.Get(), nullptr, &queue, Cpu(f, kSrvCount + 6));
        D3D12_SHADER_RESOURCE_VIEW_DESC prefix{};
        prefix.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
        prefix.Format = DXGI_FORMAT_R32_FLOAT;
        prefix.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        prefix.Texture2DArray.MipLevels = 1;
        prefix.Texture2DArray.ArraySize = 35;
        device->CreateShaderResourceView(f.volume_prefix.Get(), &prefix, Cpu(f, 15 + kDxrAlphaTextures));
        D3D12_UNORDERED_ACCESS_VIEW_DESC prefix_out{};
        prefix_out.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2DARRAY;
        prefix_out.Format = DXGI_FORMAT_R32_FLOAT;
        prefix_out.Texture2DArray.ArraySize = 35;
        device->CreateUnorderedAccessView(f.volume_prefix.Get(), nullptr, &prefix_out, Cpu(f, kSrvCount + 7));
        D3D12_SHADER_RESOURCE_VIEW_DESC reactive{};
        reactive.Format=DXGI_FORMAT_R8_UNORM;reactive.ViewDimension=D3D12_SRV_DIMENSION_TEXTURE2D;
        reactive.Shader4ComponentMapping=D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;reactive.Texture2D.MipLevels=1;
        device->CreateShaderResourceView(in.reactive,&reactive,Cpu(f,16+kDxrAlphaTextures));
        D3D12_UNORDERED_ACCESS_VIEW_DESC reactive_out{};
        reactive_out.Format=DXGI_FORMAT_R8_UNORM;reactive_out.ViewDimension=D3D12_UAV_DIMENSION_TEXTURE2D;
        device->CreateUnorderedAccessView(in.reactive_output,nullptr,&reactive_out,Cpu(f,kSrvCount+8));
        D3D12_UNORDERED_ACCESS_VIEW_DESC out{};
        out.Format = kOutputFormat;
        out.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        device->CreateUnorderedAccessView(f.output.Get(), nullptr, &out, Cpu(f, kSrvCount));
        D3D12_UNORDERED_ACCESS_VIEW_DESC verts{};
        verts.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        verts.Buffer.NumElements = kMaxVertices;
        verts.Buffer.StructureByteStride = 16;
        device->CreateUnorderedAccessView(f.vertices.Get(), nullptr, &verts, Cpu(f, kSrvCount + 1));
        out.Format = kFactorFormat;
        device->CreateUnorderedAccessView(f.factors.Get(), nullptr, &out, Cpu(f, kSrvCount + 2));
        out.Format = kOutputFormat;
        device->CreateUnorderedAccessView(f.reflections.Get(), nullptr, &out, Cpu(f, kSrvCount + 3));
        device->CreateUnorderedAccessView(f.volumetric.Get(), nullptr, &out, Cpu(f, kSrvCount + 4));
        device->CreateUnorderedAccessView(f.gi.Get(), nullptr, &out, Cpu(f, kSrvCount + 5));
    }
};

DxrEffects::DxrEffects() : impl_(std::make_unique<Impl>()) {}
DxrEffects::~DxrEffects() = default;
bool DxrEffects::Available() const { return impl_->ready && !impl_->failed; }

bool DxrEffects::Initialize(ID3D12Device* device, D3D12_SHADER_BYTECODE convert, D3D12_SHADER_BYTECODE trace,
                            D3D12_SHADER_BYTECODE composite, D3D12_SHADER_BYTECODE resolve_volume, D3D12_SHADER_BYTECODE trace_volume) {
    auto& p = *impl_;
    if (p.ready) return Available();
    if (!device || !convert.pShaderBytecode || !trace.pShaderBytecode || !composite.pShaderBytecode || !resolve_volume.pShaderBytecode || !trace_volume.pShaderBytecode) return false;
    D3D12_FEATURE_DATA_D3D12_OPTIONS5 options{};
    D3D12_FEATURE_DATA_SHADER_MODEL model{D3D_SHADER_MODEL_6_5};
    if (FAILED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS5, &options, sizeof(options))) ||
        options.RaytracingTier < D3D12_RAYTRACING_TIER_1_1 ||
        FAILED(device->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &model, sizeof(model))) ||
        model.HighestShaderModel < D3D_SHADER_MODEL_6_5 ||
        FAILED(device->QueryInterface(IID_PPV_ARGS(&p.device)))) {
        LOGR("DXR: hardware/driver does not expose DXR 1.1 and Shader Model 6.5; effects disabled");
        return false;
    }
    D3D12_DESCRIPTOR_RANGE ranges[2]{};
    ranges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    ranges[0].NumDescriptors = kSrvCount;
    ranges[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
    ranges[1].NumDescriptors = kUavCount;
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
    if (FAILED(hr)) return p.Fail("root signature serialization", hr);
    hr = device->CreateRootSignature(0, signature->GetBufferPointer(), signature->GetBufferSize(), IID_PPV_ARGS(&p.root));
    if (FAILED(hr)) return p.Fail("root signature", hr);
    D3D12_COMPUTE_PIPELINE_STATE_DESC cs{};
    cs.pRootSignature = p.root.Get();
    cs.CS = convert;
    hr = device->CreateComputePipelineState(&cs, IID_PPV_ARGS(&p.convert));
    if (FAILED(hr)) return p.Fail("vertex conversion pipeline", hr);
    cs.CS = trace;
    hr = device->CreateComputePipelineState(&cs, IID_PPV_ARGS(&p.trace));
    if (FAILED(hr)) return p.Fail("ray query pipeline", hr);
    cs.CS = composite;
    hr = device->CreateComputePipelineState(&cs, IID_PPV_ARGS(&p.composite));
    if (FAILED(hr)) return p.Fail("effect composite pipeline", hr);
    cs.CS = resolve_volume;
    hr = device->CreateComputePipelineState(&cs, IID_PPV_ARGS(&p.resolve_volume));
    if (FAILED(hr)) return p.Fail("volume resolve pipeline", hr);
    cs.CS = trace_volume;
    hr = device->CreateComputePipelineState(&cs, IID_PPV_ARGS(&p.trace_volume));
    if (FAILED(hr)) return p.Fail("volume trace pipeline", hr);
    D3D12_INDIRECT_ARGUMENT_DESC argument{};
    argument.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH;
    D3D12_COMMAND_SIGNATURE_DESC dispatch{};
    dispatch.ByteStride = sizeof(D3D12_DISPATCH_ARGUMENTS);
    dispatch.NumArgumentDescs = 1;
    dispatch.pArgumentDescs = &argument;
    hr = device->CreateCommandSignature(&dispatch, nullptr, IID_PPV_ARGS(&p.volume_dispatch));
    if (FAILED(hr)) return p.Fail("volume dispatch signature", hr);
    if (!p.Buffer(16, D3D12_RESOURCE_STATE_GENERIC_READ, p.volume_reset, D3D12_HEAP_TYPE_UPLOAD)) return false;
    void* reset = nullptr;
    D3D12_RANGE no_read{0, 0};
    hr = p.volume_reset->Map(0, &no_read, &reset);
    if (FAILED(hr)) return p.Fail("volume queue reset map", hr);
    const uint32_t initial[] = {0, 1, 1, 0}; // dispatch XYZ, pixel count
    std::memcpy(reset, initial, sizeof(initial));
    p.volume_reset->Unmap(0, nullptr);
    p.descriptor_size = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    p.ready = true;
    LOGR("DXR: DXR 1.1 ray queries ready (submitted opaque geometry, fixed world test light, screen-color reflection/GI radiance)");
    return true;
}

ID3D12Resource* DxrEffects::Render(ID3D12GraphicsCommandList* commands, const DxrFrame& in) {
    auto& p = *impl_;
    if (!Available() || !commands || in.slot >= kFrames || !in.clip_vertices || !in.capture_count ||
        !in.depth || !in.color || in.vertex_count < 3 || !in.width || !in.height ||
        in.viewport[2] <= 0 || in.viewport[3] <= 0 || in.max_depth <= in.min_depth ||
        in.geometry_ranges.size() > 256 ||
        (in.capture_stride != 16 && in.capture_stride != 32 && in.capture_stride != 48 && in.capture_stride != 64))
        return nullptr;
    if (in.reactive || in.reactive_output) {
        if (!in.reactive || !in.reactive_output || in.reactive == in.reactive_output) return nullptr;
        for (auto* mask : {in.reactive,in.reactive_output}) {
            auto desc=mask->GetDesc();
            if(desc.Dimension!=D3D12_RESOURCE_DIMENSION_TEXTURE2D || desc.Width!=in.width || desc.Height!=in.height ||
               desc.Format!=DXGI_FORMAT_R8_UNORM || desc.SampleDesc.Count!=1 || desc.DepthOrArraySize!=1 || desc.MipLevels!=1)
                return nullptr;
        }
        if(!(in.reactive_output->GetDesc().Flags&D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)) return nullptr;
    }
    ComPtr<ID3D12GraphicsCommandList4> cl;
    if (FAILED(commands->QueryInterface(IID_PPV_ARGS(&cl)))) return nullptr;
    auto& f = p.frames[in.slot];
    const uint32_t scale = std::clamp(in.settings.downsample, 1u, 4u);
    const uint32_t volume_stride = in.settings.volume_downsample ?
        std::max(1u, (std::clamp(in.settings.volume_downsample, 1u, 4u) + scale - 1) / scale) : (scale > 1 ? 2u : 1u);
    if (!p.Prepare(f, in.width, in.height, scale, volume_stride, in.frame_number, uint32_t(std::max<size_t>(1, in.geometry_ranges.size())))) return nullptr;
    // A slot's descriptor heap is rewritten here, after waiting for its frame fence.
    // The renderer calls once after depth-writing foliage has been captured.
    if (f.used_frame == in.frame_number) return nullptr;
    {
        if (f.timing_pending) {
            uint64_t* ticks = nullptr;
            D3D12_RANGE read{0, 7 * sizeof(uint64_t) + 16};
            if (SUCCEEDED(f.timing_readback->Map(0, &read, reinterpret_cast<void**>(&ticks)))) {
                const double ms = 1000.0 / double(f.timing_frequency);
                for (unsigned i = 0; i < 6; ++i) p.timing_sum[i] += double(ticks[i + 1] - ticks[i]) * ms;
                p.timing_max = std::max(p.timing_max, double(ticks[6] - ticks[0]) * ms);
                if (f.timing_volume_pending)
                    p.timing_work += reinterpret_cast<const uint32_t*>(ticks + 7)[3];
                if (f.timing_capture) {
                    LOGR("DXR capture frame %llu GPU ms: convert=%.3f build=%.3f surface=%.3f volume=%.3f composite=%.3f resolve=%.3f total=%.3f volume-pixels=%u",
                        (unsigned long long)f.timing_frame,
                        double(ticks[1]-ticks[0])*ms, double(ticks[2]-ticks[1])*ms,
                        double(ticks[3]-ticks[2])*ms, double(ticks[4]-ticks[3])*ms,
                        double(ticks[5]-ticks[4])*ms, double(ticks[6]-ticks[5])*ms,
                        double(ticks[6]-ticks[0])*ms,
                        f.timing_volume_pending ? reinterpret_cast<const uint32_t*>(ticks+7)[3] : 0);
                }
                f.timing_pending = false;
                D3D12_RANGE written{0, 0};
                f.timing_readback->Unmap(0, &written);
                if (++p.timing_count == 120) {
                    LOGR("DXR GPU ms: convert=%.3f build=%.3f trace=%.3f volume=%.3f composite=%.3f resolve=%.3f volume-pixels=%.0f peak-total=%.3f",
                         p.timing_sum[0] / 120, p.timing_sum[1] / 120, p.timing_sum[2] / 120,
                         p.timing_sum[3] / 120, p.timing_sum[4] / 120, p.timing_sum[5] / 120, p.timing_work / 120, p.timing_max);
                    std::fill_n(p.timing_sum, 6, 0.0);
                    p.timing_work = 0;
                    p.timing_count = 0;
                    p.timing_max = 0;
                }
            }
        }
        if (in.timestamp_frequency && !f.timestamps) {
            D3D12_QUERY_HEAP_DESC desc{D3D12_QUERY_HEAP_TYPE_TIMESTAMP, 7, 0};
            if (FAILED(p.device->CreateQueryHeap(&desc, IID_PPV_ARGS(&f.timestamps))) ||
                !p.Buffer(7 * sizeof(uint64_t) + 16, D3D12_RESOURCE_STATE_COPY_DEST, f.timing_readback, D3D12_HEAP_TYPE_READBACK))
                return nullptr;
        }
    }
    auto stamp = [&](UINT index) {
        if (in.timestamp_frequency) cl->EndQuery(f.timestamps.Get(), D3D12_QUERY_TYPE_TIMESTAMP, index);
    };
    f.used_frame = in.frame_number;
    p.Views(f, in);
    Constants c{};
    std::copy_n(in.projection, 4, c.projection);
    c.depth[0] = in.projection[4]; c.depth[1] = in.projection[5];
    c.depth[2] = in.min_depth; c.depth[3] = in.max_depth;
    std::copy_n(in.viewport, 4, c.viewport);
    std::copy_n(in.jitter, 2, c.jitter);
    c.dimensions[0] = in.width; c.dimensions[1] = in.height;
    c.dimensions[2] = std::min(in.vertex_count, kMaxVertices) / 3 * 3;
    c.dimensions[3] = uint32_t(in.settings.ambient_occlusion) | (uint32_t(in.settings.shadows) << 1) |
                      (uint32_t(in.settings.reflections) << 2) | (uint32_t(in.settings.volumetrics) << 3) |
                      (uint32_t(in.settings.global_illumination) << 4);
    c.tuning[0] = FiniteClamp(in.settings.ao_radius, 0.8f, 0.05f, 100);
    c.tuning[1] = FiniteClamp(in.settings.shadow_distance, 100, 0.1f, 10000);
    c.tuning[2] = FiniteClamp(in.settings.reflection_distance, 60, 0.1f, 10000);
    c.tuning[3] = FiniteClamp(in.settings.reflection_strength, 0.15f, 0, 1);
    std::copy_n(in.settings.light_direction, 3, c.light);
    float light_length = c.light[0] * c.light[0] + c.light[1] * c.light[1] + c.light[2] * c.light[2];
    if (!std::isfinite(light_length) || light_length < 1e-8f) { c.light[0] = 0; c.light[1] = 1; c.light[2] = 0; }
    c.light[3] = FiniteClamp(in.settings.shadow_strength, 0.35f, 0, 1);
    c.trace[0] = std::clamp(in.settings.samples, 1u, 16u);
    c.trace[1] = uint32_t(in.frame_number);
    c.trace[2] = std::max(in.samples, 1u);
    c.trace[3] = std::min(in.settings.debug_view, 11u);
    // Diagnostics request their own rays even when the corresponding effect is off.
    if (c.trace[3] >= 1 && c.trace[3] <= 5) c.dimensions[3] = 1u << (c.trace[3] - 1);
    else if (c.trace[3] == 10) c.dimensions[3] = 8u;
    else if (c.trace[3] != 0) c.dimensions[3] = 0;
    for (uint32_t i = 0; i < 3; ++i) c.fog[i] = FiniteClamp(in.fog_color[i], 0, 0, 1);
    c.fog[3] = in.reactive_output ? 1.0f : 0.0f;
    c.misc[0] = FiniteClamp(in.settings.surface_bias, 0.015f, 0.0001f, 1);
    c.misc[1] = FiniteClamp(in.settings.ao_strength, 0.65f, 0, 1);
    c.misc[2] = float(scale);
    c.misc[3] = float(in.capture_stride / 16);
    for (uint32_t i = 0; i < 3; ++i) c.sun[i] = FiniteClamp(in.settings.sun_color[i], 1, 0, 16);
    c.sun[3] = FiniteClamp(in.settings.sun_angular_radius, 0.035f, 0, 0.35f);
    c.volume[0] = FiniteClamp(in.settings.volume_density, 0.012f, 0, 2);
    c.volume[1] = FiniteClamp(in.settings.volume_intensity, 3.0f, 0, 16);
    c.volume[2] = FiniteClamp(in.settings.volume_distance, 80, 0.1f, 200);
    c.volume[3] = 0.4f;
    c.sampling[0] = std::clamp(in.settings.shadow_samples, 1u, 32u);
    c.sampling[1] = std::clamp(in.settings.volume_steps, 1u, 32u);
    c.sampling[2] = std::clamp(in.settings.gi_samples, 1u, 8u);
    c.sampling[3] = std::min(in.alpha_count, kDxrAlphaTextures);
    c.gi[0] = FiniteClamp(in.settings.gi_distance, 20, 0.1f, 200);
    c.gi[1] = FiniteClamp(in.settings.gi_strength, 0.2f, 0, 2);
    c.gi[2] = float(volume_stride);  // fog is smoother than surface lighting
    c.gi[3] = std::any_of(in.geometry_ranges.begin(), in.geometry_ranges.end(), [](const auto& r) { return r.glass; }) ? 1.f : 0.f;
    ID3D12DescriptorHeap* heaps[] = {f.heap.Get()};
    cl->SetDescriptorHeaps(1, heaps);
    cl->SetComputeRootSignature(p.root.Get());
    cl->SetComputeRoot32BitConstants(0, sizeof(Constants) / 4, &c, 0);
    auto srv = f.heap->GetGPUDescriptorHandleForHeapStart(), uav = srv;
    uav.ptr += UINT64(kSrvCount) * p.descriptor_size;
    cl->SetComputeRootDescriptorTable(1, srv);
    cl->SetComputeRootDescriptorTable(2, uav);
    Transition(cl.Get(), f.vertices.Get(), f.vertex_state, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    f.vertex_state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    stamp(0);
    cl->SetPipelineState(p.convert.Get());
    cl->Dispatch((c.dimensions[2] / 3 + 63) / 64, 1, 1);
    UavBarrier(cl.Get());
    Transition(cl.Get(), f.vertices.Get(), f.vertex_state, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    f.vertex_state = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    stamp(1);
    std::vector<DxrGeometryRange> ranges = in.geometry_ranges;
    if (ranges.empty()) ranges.push_back({0, c.dimensions[2], in.alpha_count != 0});
    auto kind = [](const auto& r) { return r.glass ? 2 : (r.alpha ? 1 : 0); };
    std::stable_sort(ranges.begin(), ranges.end(), [&](const auto& a, const auto& b) { return kind(a) < kind(b); });
    uint32_t counts[3]{};
    for (const auto& range : ranges) ++counts[kind(range)];
    std::vector<D3D12_RAYTRACING_GEOMETRY_DESC> geometries;
    uint32_t* offsets = nullptr;
    D3D12_RANGE no_read{0, 0};
    if (FAILED(f.geometry_offsets->Map(0, &no_read, reinterpret_cast<void**>(&offsets)))) return nullptr;
    for (const auto& range : ranges) {
        auto g = p.Geometry(f, range.count);
        g.Triangles.VertexBuffer.StartAddress += uint64_t(range.first) * 16;
        if (range.alpha && !range.glass) g.Flags = D3D12_RAYTRACING_GEOMETRY_FLAG_NONE;
        offsets[geometries.size()] = range.first / 3;
        geometries.push_back(g);
    }
    f.geometry_offsets->Unmap(0, nullptr);
    D3D12_RAYTRACING_INSTANCE_DESC instances[3]{};
    uint32_t first_geometry = 0;
    uint32_t instance_count = 0;
    uint32_t updated_blas = 0;
    for (uint32_t kind = 0; kind < 3; ++kind) {
        uint32_t count = counts[kind];
        if (!count) continue;
        auto* blas = kind == 2 ? f.glass_blas.Get() : (kind == 1 ? f.alpha_blas.Get() : f.blas.Get());
        D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC bottom{};
        bottom.Inputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
        bottom.Inputs.Flags = p.blas_flags;
        bottom.Inputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
        bottom.Inputs.NumDescs = count;
        bottom.Inputs.pGeometryDescs = geometries.data() + first_geometry;
        if (kind == 2) {
            D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO glass_size{};
            p.device->GetRaytracingAccelerationStructurePrebuildInfo(&bottom.Inputs, &glass_size);
            if (!glass_size.ResultDataMaxSizeInBytes) return nullptr;
            if (!f.glass_blas || f.glass_blas->GetDesc().Width < glass_size.ResultDataMaxSizeInBytes) {
                f.glass_blas.Reset();
                f.blas_layout[2].clear(); f.blas_updates[2] = 0;
                if (!p.Buffer(glass_size.ResultDataMaxSizeInBytes,
                    D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE, f.glass_blas)) return nullptr;
            }
            blas = f.glass_blas.Get();
        }
        bottom.DestAccelerationStructureData = blas->GetGPUVirtualAddress();
        bottom.ScratchAccelerationStructureData = f.scratch->GetGPUVirtualAddress();
        std::vector<uint64_t> layout;
        if (p.allow_refit) {
            layout.reserve(count);
            for (uint32_t i=0;i<count;++i) {
                const auto& range = ranges[first_geometry+i];
                layout.push_back((uint64_t(range.first)<<32) | range.count);
            }
        }
        // Counts, order, geometry flags and formats must remain unchanged for a refit.
        // Converted invalid vertices are finite degenerate triangles, never inactive NaNs.
        // Rebuild periodically to limit degradation as the camera/geometry move.
        bool update = p.allow_refit && layout == f.blas_layout[kind] && f.blas_updates[kind] < 30;
        if (update) {
            bottom.Inputs.Flags |= D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PERFORM_UPDATE;
            bottom.SourceAccelerationStructureData = bottom.DestAccelerationStructureData;
            ++f.blas_updates[kind]; ++updated_blas;
        } else f.blas_updates[kind] = 0;
        cl->BuildRaytracingAccelerationStructure(&bottom, 0, nullptr);
        if (p.allow_refit) f.blas_layout[kind] = std::move(layout);
        UavBarrier(cl.Get());
        auto& instance = instances[instance_count++];
        instance.Transform[0][0] = instance.Transform[1][1] = instance.Transform[2][2] = 1;
        instance.InstanceMask = 1u << kind;
        instance.InstanceID = first_geometry;
        first_geometry += count;
        instance.Flags = D3D12_RAYTRACING_INSTANCE_FLAG_TRIANGLE_CULL_DISABLE;
        instance.AccelerationStructure = blas->GetGPUVirtualAddress();
    }
    if (p.allow_refit && in.frame_number % 120 == 0)
        LOGR("DXR BLAS: %u refits, %u rebuilds", updated_blas, instance_count-updated_blas);
    void* instance_data = nullptr;
    if (FAILED(f.instances->Map(0, &no_read, &instance_data))) return nullptr;
    std::memcpy(instance_data, instances, sizeof(instances));
    f.instances->Unmap(0, nullptr);
    D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC top{};
    top.Inputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL;
    top.Inputs.Flags = p.build_flags;
    top.Inputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
    top.Inputs.NumDescs = instance_count;
    top.Inputs.InstanceDescs = f.instances->GetGPUVirtualAddress();
    top.DestAccelerationStructureData = f.tlas->GetGPUVirtualAddress();
    top.ScratchAccelerationStructureData = f.scratch->GetGPUVirtualAddress();
    cl->BuildRaytracingAccelerationStructure(&top, 0, nullptr);
    UavBarrier(cl.Get());
    Transition(cl.Get(), f.factors.Get(), f.effect_state, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    Transition(cl.Get(), f.reflections.Get(), f.effect_state, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    Transition(cl.Get(), f.volumetric.Get(), f.effect_state, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    Transition(cl.Get(), f.gi.Get(), f.effect_state, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    Transition(cl.Get(), f.volume_prefix.Get(), f.effect_state, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    stamp(2);
    if (c.dimensions[3] != 8u) {
        cl->SetPipelineState(p.trace.Get());
        cl->Dispatch((f.trace_width + 7) / 8, (f.trace_height + 7) / 8, 1);
    }
    stamp(3); // Separate surface tracing from the volumetric march.
    if ((c.dimensions[3] & 8u) != 0) {
        cl->SetPipelineState(p.trace_volume.Get());
        // Launch one thread per volume cell. Sparse dispatch on the surface
        // grid left most lanes idle throughout the expensive ray march.
        const uint32_t vw = (f.trace_width + volume_stride - 1) / volume_stride;
        const uint32_t vh = (f.trace_height + volume_stride - 1) / volume_stride;
        cl->Dispatch((vw + 7) / 8, (vh + 7) / 8, 1);
    }
    UavBarrier(cl.Get());
    Transition(cl.Get(), f.factors.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    Transition(cl.Get(), f.reflections.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    Transition(cl.Get(), f.volumetric.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    Transition(cl.Get(), f.gi.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    Transition(cl.Get(), f.volume_prefix.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    f.effect_state = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    Transition(cl.Get(), f.output.Get(), f.output_state, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    stamp(4);
    const bool resolve_volume = scale * volume_stride > 1 && (c.dimensions[3] & 8u) != 0 && (c.trace[3] == 0 || c.trace[3] == 4);
    if (resolve_volume) {
        Transition(cl.Get(), f.volume_queue.Get(), f.volume_queue_state, D3D12_RESOURCE_STATE_COPY_DEST);
        cl->CopyBufferRegion(f.volume_queue.Get(), 0, p.volume_reset.Get(), 0, 16);
        Transition(cl.Get(), f.volume_queue.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        f.volume_queue_state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    }
    cl->SetPipelineState(p.composite.Get());
    cl->Dispatch((in.width + 7) / 8, (in.height + 7) / 8, 1);
    UavBarrier(cl.Get());
    stamp(5);
    if (resolve_volume) {
        auto state = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT;
        Transition(cl.Get(), f.volume_queue.Get(), f.volume_queue_state, state);
        f.volume_queue_state = state;
        cl->SetPipelineState(p.resolve_volume.Get());
        cl->ExecuteIndirect(p.volume_dispatch.Get(), 1, f.volume_queue.Get(), 0, nullptr, 0);
        UavBarrier(cl.Get());
    }
    Transition(cl.Get(), f.output.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    f.output_state = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    stamp(6);
    if (in.timestamp_frequency) {
        cl->ResolveQueryData(f.timestamps.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0, 7, f.timing_readback.Get(), 0);
        f.timing_volume_pending = resolve_volume;
        if (resolve_volume) {
            Transition(cl.Get(), f.volume_queue.Get(), f.volume_queue_state, D3D12_RESOURCE_STATE_COPY_SOURCE);
            f.volume_queue_state = D3D12_RESOURCE_STATE_COPY_SOURCE;
            cl->CopyBufferRegion(f.timing_readback.Get(), 7 * sizeof(uint64_t), f.volume_queue.Get(), 0, 16);
        }
        f.timing_pending = true;
        f.timing_frequency = in.timestamp_frequency;
        f.timing_frame = in.frame_number;
        f.timing_capture = in.capture_timing;
    }
    if (!p.reported) {
        LOGR("DXR: traced %ux%u, composited %ux%u, up to %u triangles, AO=%u shadows=%u reflections=%u volume=%u GI=%u debug=%u, %u AO/%u sun/%u volume/%u GI rays per trace pixel",
             f.trace_width, f.trace_height, in.width, in.height, c.dimensions[2] / 3, unsigned(in.settings.ambient_occlusion),
             unsigned(in.settings.shadows), unsigned(in.settings.reflections), unsigned(in.settings.volumetrics),
             unsigned(in.settings.global_illumination), c.trace[3],
             c.trace[0], c.sampling[0], c.sampling[1], c.sampling[2]);
        LOGR("DXR acceleration structures: %s", p.build_flags == D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_BUILD ? "prefer fast build" : "prefer fast trace");
        LOGR("DXR BLAS updates: %s", p.allow_refit ? "enabled" : "disabled");
        p.reported = true;
    }
    return f.output.Get();
}

}  // namespace gpu
