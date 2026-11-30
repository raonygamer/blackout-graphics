#include "DXRResources.hpp"
#include "core/log.h"
#include <algorithm>
#include <cstdlib>

namespace gpu {
bool DXREffects::Impl::fail(const char* operation, HRESULT hr) {
    LOGE("DXR: %s failed (0x%08lX); keeping the rasterized scene", operation, static_cast<unsigned long>(hr));
    Failed = true;
    return false;
}

bool DXREffects::Impl::buffer(uint64_t bytes, D3D12_RESOURCE_STATES state, ComPtr<ID3D12Resource>& out,
                D3D12_HEAP_TYPE heap) {
    D3D12_HEAP_PROPERTIES hp{heap};
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    d.Width = std::max<uint64_t>(bytes, 256);
    d.Height = 1;
    d.DepthOrArraySize = d.MipLevels = 1;
    d.SampleDesc.Count = 1;
    d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    if (heap == D3D12_HEAP_TYPE_DEFAULT) d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    HRESULT hr = Device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, state, nullptr,
                                                 IID_PPV_ARGS(&out));
    return SUCCEEDED(hr) || fail("buffer allocation", hr);
}

D3D12_RAYTRACING_GEOMETRY_DESC DXREffects::Impl::geometry(Frame& f, uint32_t count) {
    D3D12_RAYTRACING_GEOMETRY_DESC g{};
    g.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
    g.Flags = D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE;
    g.Triangles.VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;
    g.Triangles.VertexCount = count;
    g.Triangles.VertexBuffer.StartAddress = f.Vertices->GetGPUVirtualAddress();
    g.Triangles.VertexBuffer.StrideInBytes = 4 * sizeof(float);
    return g;
}

bool DXREffects::Impl::prepare(Frame& f, uint32_t width, uint32_t height, uint32_t scale, uint32_t volume_stride, uint64_t frame_number, uint32_t geometry_count) {
    if (!f.Vertices || f.GeometryCapacity < geometry_count) {
        // Camera movement can introduce one more material range at a time.
        // Grow in buckets instead of reallocating the AS resources on each
        // new high-water mark, and retain the fixed-size vertex buffer.
        uint32_t capacity = 16;
        while (capacity < geometry_count) capacity *= 2;
        geometry_count = capacity;
        if (!f.Vertices) {
            if (!buffer(uint64_t(MaxVertices) * 16, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, f.Vertices)) return false;
            f.VertexState = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        }
        for (auto& layout : f.BLASLayout) layout.clear();
        f.BLASUpdates = {};
        std::vector<D3D12_RAYTRACING_GEOMETRY_DESC> sizing(geometry_count);
        uint32_t each = MaxVertices / geometry_count / 3 * 3;
        for (uint32_t i = 0; i < geometry_count; ++i)
            sizing[i] = geometry(f, i + 1 == geometry_count ? MaxVertices - each * i : each);
        f.GeometryCapacity = geometry_count;
        if (!buffer(256 * sizeof(uint32_t), D3D12_RESOURCE_STATE_GENERIC_READ, f.GeometryOffsets, D3D12_HEAP_TYPE_UPLOAD)) return false;
        D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS bottom{};
        bottom.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
        bottom.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
        bottom.NumDescs = geometry_count;
        bottom.pGeometryDescs = sizing.data();
        bottom.Flags = BLASFlags;
        D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO bi{}, ti{};
        Device->GetRaytracingAccelerationStructurePrebuildInfo(&bottom, &bi);
        D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS top{};
        top.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL;
        top.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
        top.NumDescs = 3;
        top.Flags = BuildFlags;
        Device->GetRaytracingAccelerationStructurePrebuildInfo(&top, &ti);
        if (!bi.ResultDataMaxSizeInBytes || !ti.ResultDataMaxSizeInBytes)
            return fail("acceleration structure sizing", E_FAIL);
        if (!buffer(bi.ResultDataMaxSizeInBytes, D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE, f.BLAS) ||
            !buffer(bi.ResultDataMaxSizeInBytes, D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE, f.AlphaBLAS) ||
            !buffer(ti.ResultDataMaxSizeInBytes, D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE, f.TLAS) ||
            !buffer(std::max({bi.ScratchDataSizeInBytes, bi.UpdateScratchDataSizeInBytes, ti.ScratchDataSizeInBytes}), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, f.Scratch) ||
            !buffer(3 * sizeof(D3D12_RAYTRACING_INSTANCE_DESC), D3D12_RESOURCE_STATE_GENERIC_READ, f.Instances, D3D12_HEAP_TYPE_UPLOAD))
            return false;
        D3D12_RAYTRACING_INSTANCE_DESC instance{};
        instance.Transform[0][0] = instance.Transform[1][1] = instance.Transform[2][2] = 1;
        instance.InstanceMask = 0xff;
        instance.Flags = D3D12_RAYTRACING_INSTANCE_FLAG_TRIANGLE_CULL_DISABLE;
        instance.AccelerationStructure = f.BLAS->GetGPUVirtualAddress();
        void* mapped = nullptr;
        D3D12_RANGE no_read{0, 0};
        HRESULT hr = f.Instances->Map(0, &no_read, &mapped);
        if (FAILED(hr)) return fail("instance map", hr);
        std::memcpy(mapped, &instance, sizeof(instance));
        f.Instances->Unmap(0, nullptr);
        D3D12_DESCRIPTOR_HEAP_DESC hd{};
        hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        hd.NumDescriptors = s_SRVCount + s_UAVCount;
        hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        hr = Device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&f.Heap));
        if (FAILED(hr)) return fail("descriptor heap", hr);
    }
    if (!f.Output || f.Width != width || f.Height != height) {
        // Resizing a slot in the same unfenced frame could release a resource
        // already referenced by recorded commands. Let the next frame retry.
        if (f.Output && f.UsedFrame == frame_number) return false;
        D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
        D3D12_RESOURCE_DESC td{};
        td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        td.Width = width;
        td.Height = height;
        td.DepthOrArraySize = td.MipLevels = 1;
        td.Format = s_OutputFormat;
        td.SampleDesc.Count = 1;
        td.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        ComPtr<ID3D12Resource> output;
        HRESULT hr = Device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td,
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&output));
        if (FAILED(hr)) return fail("output texture", hr);
        ComPtr<ID3D12Resource> volume_queue;
        if (!buffer(16 + uint64_t(width) * height * 4, D3D12_RESOURCE_STATE_COPY_DEST, volume_queue)) return false;
        f.VolumeQueue = std::move(volume_queue);
        f.VolumeQueueState = D3D12_RESOURCE_STATE_COPY_DEST;
        f.Output = std::move(output);
        f.Width = width;
        f.Height = height;
        f.OutputState = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    }
    const uint32_t tw = (width + scale - 1) / scale, th = (height + scale - 1) / scale;
    if (!f.Factors || f.TraceWidth != tw || f.TraceHeight != th || f.PrefixStride != volume_stride) {
        if (f.Factors && f.UsedFrame == frame_number) return false;
        D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
        D3D12_RESOURCE_DESC td{};
        td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        td.Width = tw;
        td.Height = th;
        td.DepthOrArraySize = td.MipLevels = 1;
        td.SampleDesc.Count = 1;
        td.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        ComPtr<ID3D12Resource> factors, reflections, volumetric, gi;
        td.Format = s_FactorFormat;
        HRESULT hr = Device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td,
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&factors));
        if (FAILED(hr)) return fail("effect factor texture", hr);
        td.Format = s_OutputFormat;
        hr = Device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td,
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&reflections));
        if (FAILED(hr)) return fail("reflection texture", hr);
        hr = Device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td,
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&volumetric));
        if (FAILED(hr)) return fail("volumetric texture", hr);
        hr = Device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td,
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&gi));
        if (FAILED(hr)) return fail("diffuse bounce texture", hr);
        td.Width = scale * volume_stride > 1 ? (tw + volume_stride - 1) / volume_stride : 1;
        td.Height = scale * volume_stride > 1 ? (th + volume_stride - 1) / volume_stride : 1;
        td.DepthOrArraySize = 35;
        td.Format = DXGI_FORMAT_R32_FLOAT;
        ComPtr<ID3D12Resource> prefix;
        hr = Device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td,
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&prefix));
        if (FAILED(hr)) return fail("volume prefix texture", hr);
        f.VolumePrefix = std::move(prefix);
        f.GI = std::move(gi);
        f.Volumetric = std::move(volumetric);
        f.Factors = std::move(factors);
        f.Reflections = std::move(reflections);
        f.PrefixStride = volume_stride;
        f.TraceWidth = tw;
        f.TraceHeight = th;
        f.EffectState = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    }
    return true;
}

D3D12_CPU_DESCRIPTOR_HANDLE DXREffects::Impl::cpu(Frame& f, uint32_t index) {
    auto handle = f.Heap->GetCPUDescriptorHandleForHeapStart();
    handle.ptr += SIZE_T(index) * DescriptorSize;
    return handle;
}

void DXREffects::Impl::textureView(Frame& f, uint32_t slot, ID3D12Resource* resource, DXGI_FORMAT format, bool ms, bool stencil) {
    D3D12_SHADER_RESOURCE_VIEW_DESC v{};
    v.Format = format;
    v.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    v.ViewDimension = ms ? D3D12_SRV_DIMENSION_TEXTURE2DMS : D3D12_SRV_DIMENSION_TEXTURE2D;
    if (!ms) {
        v.Texture2D.MipLevels = 1;
        v.Texture2D.PlaneSlice = stencil ? 1 : 0;
    }
    Device->CreateShaderResourceView(resource, &v, cpu(f, slot));
}

void DXREffects::Impl::views(Frame& f, const DXRFrame& in) {
    D3D12_SHADER_RESOURCE_VIEW_DESC as{};
    as.ViewDimension = D3D12_SRV_DIMENSION_RAYTRACING_ACCELERATION_STRUCTURE;
    as.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    as.RaytracingAccelerationStructure.Location = f.TLAS->GetGPUVirtualAddress();
    Device->CreateShaderResourceView(nullptr, &as, cpu(f, 0));
    bool ms = in.Samples > 1;
    textureView(f, 1, ms ? nullptr : in.Depth, in.DepthFormat, false);
    textureView(f, 2, ms ? in.Depth : nullptr, in.DepthFormat, true);
    textureView(f, 3, ms ? nullptr : in.Color, in.ColorFormat, false);
    textureView(f, 4, ms ? in.Color : nullptr, in.ColorFormat, true);
    const bool float_depth = in.DepthFormat == DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
    const bool stencil = float_depth || in.DepthFormat == DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
    const auto stencil_format = float_depth ? DXGI_FORMAT_X32_TYPELESS_G8X24_UINT : DXGI_FORMAT_X24_TYPELESS_G8_UINT;
    textureView(f, 5, !ms && stencil ? in.Depth : nullptr, stencil_format, false, true);
    textureView(f, 6, ms && stencil ? in.Depth : nullptr, stencil_format, true, true);
    D3D12_SHADER_RESOURCE_VIEW_DESC buffer{};
    buffer.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    buffer.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    buffer.Buffer.NumElements = std::min(in.VertexCount, MaxVertices) * (in.CaptureStride / 16);
    buffer.Buffer.StructureByteStride = 16;
    Device->CreateShaderResourceView(in.ClipVertices, &buffer, cpu(f, 7));
    buffer.Format = DXGI_FORMAT_R32_TYPELESS;
    buffer.Buffer.NumElements = 2;
    buffer.Buffer.StructureByteStride = 0;
    buffer.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
    Device->CreateShaderResourceView(in.CaptureCount, &buffer, cpu(f, 8));
    textureView(f, 9, f.Factors.Get(), s_FactorFormat, false);
    textureView(f, 10, f.Reflections.Get(), s_OutputFormat, false);
    textureView(f, 11, f.Volumetric.Get(), s_OutputFormat, false);
    textureView(f, 12, f.GI.Get(), s_OutputFormat, false);
    for (uint32_t i = 0; i < kDxrAlphaTextures; ++i) {
        if (i < in.AlphaCount && in.AlphaTextures[i].Resource)
            Device->CreateShaderResourceView(in.AlphaTextures[i].Resource, &in.AlphaTextures[i].View, cpu(f, 13 + i));
        else textureView(f, 13 + i, nullptr, DXGI_FORMAT_R8G8B8A8_UNORM, false);
    }
    D3D12_SHADER_RESOURCE_VIEW_DESC offsets{};
    offsets.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    offsets.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    offsets.Buffer.NumElements = 256;
    offsets.Buffer.StructureByteStride = sizeof(uint32_t);
    Device->CreateShaderResourceView(f.GeometryOffsets.Get(), &offsets, cpu(f, 13 + kDxrAlphaTextures));
    D3D12_SHADER_RESOURCE_VIEW_DESC work{};
    work.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    work.Format = DXGI_FORMAT_R32_TYPELESS;
    work.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    work.Buffer.NumElements = UINT(f.VolumeQueue->GetDesc().Width / 4);
    work.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
    Device->CreateShaderResourceView(f.VolumeQueue.Get(), &work, cpu(f, 14 + kDxrAlphaTextures));
    D3D12_UNORDERED_ACCESS_VIEW_DESC queue{};
    queue.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
    queue.Format = DXGI_FORMAT_R32_TYPELESS;
    queue.Buffer.NumElements = work.Buffer.NumElements;
    queue.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
    Device->CreateUnorderedAccessView(f.VolumeQueue.Get(), nullptr, &queue, cpu(f, s_SRVCount + 6));
    D3D12_SHADER_RESOURCE_VIEW_DESC prefix{};
    prefix.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
    prefix.Format = DXGI_FORMAT_R32_FLOAT;
    prefix.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    prefix.Texture2DArray.MipLevels = 1;
    prefix.Texture2DArray.ArraySize = 35;
    Device->CreateShaderResourceView(f.VolumePrefix.Get(), &prefix, cpu(f, 15 + kDxrAlphaTextures));
    D3D12_UNORDERED_ACCESS_VIEW_DESC prefix_out{};
    prefix_out.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2DARRAY;
    prefix_out.Format = DXGI_FORMAT_R32_FLOAT;
    prefix_out.Texture2DArray.ArraySize = 35;
    Device->CreateUnorderedAccessView(f.VolumePrefix.Get(), nullptr, &prefix_out, cpu(f, s_SRVCount + 7));
    D3D12_SHADER_RESOURCE_VIEW_DESC reactive{};
    reactive.Format=DXGI_FORMAT_R8_UNORM;reactive.ViewDimension=D3D12_SRV_DIMENSION_TEXTURE2D;
    reactive.Shader4ComponentMapping=D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;reactive.Texture2D.MipLevels=1;
    Device->CreateShaderResourceView(in.Reactive,&reactive,cpu(f,16+kDxrAlphaTextures));
    D3D12_UNORDERED_ACCESS_VIEW_DESC reactive_out{};
    reactive_out.Format=DXGI_FORMAT_R8_UNORM;reactive_out.ViewDimension=D3D12_UAV_DIMENSION_TEXTURE2D;
    Device->CreateUnorderedAccessView(in.ReactiveOutput,nullptr,&reactive_out,cpu(f,s_SRVCount+8));
    D3D12_UNORDERED_ACCESS_VIEW_DESC out{};
    out.Format = s_OutputFormat;
    out.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    Device->CreateUnorderedAccessView(f.Output.Get(), nullptr, &out, cpu(f, s_SRVCount));
    D3D12_UNORDERED_ACCESS_VIEW_DESC verts{};
    verts.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
    verts.Buffer.NumElements = MaxVertices;
    verts.Buffer.StructureByteStride = 16;
    Device->CreateUnorderedAccessView(f.Vertices.Get(), nullptr, &verts, cpu(f, s_SRVCount + 1));
    out.Format = s_FactorFormat;
    Device->CreateUnorderedAccessView(f.Factors.Get(), nullptr, &out, cpu(f, s_SRVCount + 2));
    out.Format = s_OutputFormat;
    Device->CreateUnorderedAccessView(f.Reflections.Get(), nullptr, &out, cpu(f, s_SRVCount + 3));
    Device->CreateUnorderedAccessView(f.Volumetric.Get(), nullptr, &out, cpu(f, s_SRVCount + 4));
    Device->CreateUnorderedAccessView(f.GI.Get(), nullptr, &out, cpu(f, s_SRVCount + 5));
}

}
