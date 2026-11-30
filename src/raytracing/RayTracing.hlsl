// Compile the compute entry points as cs_6_5. The raster shaders still use D3DCompile;
// this isolated DXIL path is needed for hardware RayQuery instructions.
cbuffer Constants : register(b0) {
    float4 projection;                 // inverse scale xy, projection center xy
    float4 depth_range;                // z numerator, denominator offset, min/max depth
    float4 viewport;                   // pixel x/y/width/height
    uint4 dimensions;                  // width, height, conservative vertex count, effect bits
    float4 tuning;                     // AO radius, shadow distance, reflection distance/strength
    float4 test_light;                 // world test light rotated into view space, shadow strength
    uint4 trace_options;               // AO samples, frame number, MSAA samples, debug view
    float4 misc;                       // surface bias, AO strength, trace resolution divisor, reserved
    float4 sun;                        // sunlight RGB, angular radius in radians
    float4 volume;                     // medium density, intensity, maximum march distance, anisotropy
    uint4 sample_options;              // shadow samples, volumetric steps, GI samples, reserved
    float4 gi;                         // diffuse bounce distance, strength, reserved
    float4 jitter;                     // raster pixel displacement XY, reserved
    float4 fog_color;                  // authored scene fog RGB
};
RaytracingAccelerationStructure scene : register(t0);
Texture2D<float> depth_image : register(t1);
Texture2DMS<float> depth_ms : register(t2);
Texture2D<float4> color_image : register(t3);
Texture2DMS<float4> color_ms : register(t4);
Texture2D<uint2> stencil_image : register(t5);
Texture2DMS<uint2> stencil_ms : register(t6);
StructuredBuffer<float4> clip_vertices : register(t7);
ByteAddressBuffer captured_bytes : register(t8);
Texture2D<float4> effect_factors : register(t9);
Texture2D<float4> effect_reflections : register(t10);
Texture2D<float4> effect_volume : register(t11);
Texture2D<float4> effect_gi : register(t12);
Texture2D<float4> alpha_textures[256] : register(t13);
SamplerState alpha_sampler : register(s0);
StructuredBuffer<uint> geometry_offsets : register(t269);
ByteAddressBuffer volume_work : register(t270);
Texture2DArray<float> volume_prefix : register(t271);
Texture2D<float> reactive_input : register(t272);
RWTexture2D<float4> result : register(u0);
RWStructuredBuffer<float4> vertices : register(u1);
RWTexture2D<float4> traced_factors : register(u2);
RWTexture2D<float4> traced_reflections : register(u3);
RWTexture2D<float4> traced_volume : register(u4);
RWByteAddressBuffer volume_queue : register(u6);
RWTexture2DArray<float> traced_prefix : register(u7);
RWTexture2D<float> reactive_output : register(u8);
RWTexture2D<float4> traced_gi : register(u5); // bounce RGB, reflection hit distance

float3 ClipToView(float4 clip) {
    float3 ndc = clip.xyz / clip.w;
    float z = depth_range.x / (ndc.z - depth_range.y);
    return float3((ndc.xy - projection.zw) * projection.xy * z, z);
}

[numthreads(64, 1, 1)]
void ConvertVertices(uint3 id : SV_DispatchThreadID) {
    uint base = id.x * 3;
    if (base + 2 >= dimensions.z) return;
    uint stride = (uint)misc.w;
    uint actual = min(captured_bytes.Load(0) / (16 * stride), dimensions.z);
    float3 av = 0, bv = 0, cv = 0;
    if (base + 2 < actual) {
        // Work once per triangle, rather than revalidating all three vertices in
        // each vertex thread. Invalid geometry becomes one degenerate primitive.
        float4 a = clip_vertices[base * stride], b = clip_vertices[(base + 1) * stride], c = clip_vertices[(base + 2) * stride];
        bool valid = all(isfinite(a)) && all(isfinite(b)) && all(isfinite(c));
        valid = valid && abs(a.w) > 1e-8 && abs(b.w) > 1e-8 && abs(c.w) > 1e-8;
        av = ClipToView(a); bv = ClipToView(b); cv = ClipToView(c);
        valid = valid && all(isfinite(av)) && all(isfinite(bv)) && all(isfinite(cv));
        valid = valid && all(abs(av) < 100000) && all(abs(bv) < 100000) && all(abs(cv) < 100000);
        if (!valid) av = bv = cv = 0;
    }
    vertices[base] = float4(av, 1);
    vertices[base + 1] = float4(bv, 1);
    vertices[base + 2] = float4(cv, 1);
}

float RawDepth(int2 p) {
    p = clamp(p, int2(0, 0), int2(dimensions.xy) - 1);
    return trace_options.z > 1 ? depth_ms.Load(p, 0) : depth_image.Load(int3(p, 0));
}
uint Stencil(int2 p) {
    return trace_options.z > 1 ? stencil_ms.Load(p, 0).y : stencil_image.Load(int3(p, 0)).y;
}
float4 Color(int2 p) {
    p = clamp(p, int2(0, 0), int2(dimensions.xy) - 1);
    if (trace_options.z == 1) return color_image.Load(int3(p, 0));
    float4 c = 0;
    for (uint i = 0; i < trace_options.z; ++i) c += color_ms.Load(p, i);
    return c / trace_options.z;
}
float3 View(int2 p) {
    p = clamp(p, int2(viewport.xy), int2(viewport.xy + viewport.zw) - 1);
    float ndc_depth = (RawDepth(p) - depth_range.z) / (depth_range.w - depth_range.z);
    float z = depth_range.x / (ndc_depth - depth_range.y);
    float2 ndc = (float2(p) + 0.5 - viewport.xy - jitter.xy) / viewport.zw * float2(2, -2) + float2(-1, 1);
    return float3((ndc - projection.zw) * projection.xy * z, z);
}
float3 Normal(int2 px, float3 p) {
    float3 l = View(px + int2(-1, 0)), r = View(px + int2(1, 0));
    float3 u = View(px + int2(0, -1)), d = View(px + int2(0, 1));
    float3 dx = abs(r.z - p.z) < abs(p.z - l.z) ? r - p : p - l;
    float3 dy = abs(d.z - p.z) < abs(p.z - u.z) ? d - p : p - u;
    float3 n = normalize(cross(dx, dy));
    // The depth reconstruction does not know mesh winding. Face the camera.
    return dot(n, p) > 0 ? -n : n;
}
bool OpaqueCandidate(uint primitive, float2 bary) {
    if (sample_options.w == 0 || misc.w < 2) return true;
    uint stride = (uint)misc.w;
    uint base = primitive * 3 * stride;
    float4 a = clip_vertices[base + 1];
    if (a.z < 0) return true;
    uint material = (uint)(a.z + 0.5);
    if (material >= sample_options.w) return false;
    float4 b = clip_vertices[base + stride + 1], c = clip_vertices[base + 2 * stride + 1];
    float3 weights = float3(1 - bary.x - bary.y, bary.x, bary.y);
    float2 uv = a.xy * weights.x + b.xy * weights.y + c.xy * weights.z;
    float opacity = dot(float3(a.w, b.w, c.w), weights);
    uint width, height, levels;
    alpha_textures[NonUniformResourceIndex(material)].GetDimensions(0, width, height, levels);
    // Alpha coverage at distant ray hits needs neither 4K texels nor their cache cost.
    float lod = min(float(levels - 1), max(0.0, log2(float(max(width, height)) / 512.0)));
    return alpha_textures[NonUniformResourceIndex(material)].SampleLevel(alpha_sampler, uv, lod).a * opacity >= 0.5;
}
float HitDistance(float3 origin, float3 direction, float distance, bool foliage = false) {
    RayDesc ray;
    ray.Origin = origin;
    ray.Direction = direction;
    ray.TMin = max(misc.x * 0.25, 0.001);
    ray.TMax = distance;
    // Opaque blockers need no texture fetches. Check them first so a wall or
    // trunk can reject sunlight without visiting alpha-tested foliage.
    if (foliage) {
        RayQuery<RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH> opaque;
        opaque.TraceRayInline(scene, RAY_FLAG_NONE, 1, ray);
        while (opaque.Proceed()) {}
        if (opaque.CommittedStatus() == COMMITTED_TRIANGLE_HIT) return opaque.CommittedRayT();
    }
    RayQuery<RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH> query;
    query.TraceRayInline(scene, RAY_FLAG_NONE, foliage ? 2 : 1, ray);
    while (query.Proceed()) {
        if (query.CandidateType() == CANDIDATE_NON_OPAQUE_TRIANGLE &&
            OpaqueCandidate(geometry_offsets[query.CandidateInstanceID() + query.CandidateGeometryIndex()] + query.CandidatePrimitiveIndex(), query.CandidateTriangleBarycentrics()))
            query.CommitNonOpaqueTriangleHit();
    }
    return query.CommittedStatus() == COMMITTED_TRIANGLE_HIT ? query.CommittedRayT() : -1;
}
float ClosestDistance(float3 origin, float3 direction, float distance) {
    RayDesc ray;
    ray.Origin = origin;
    ray.Direction = direction;
    ray.TMin = max(misc.x * 0.25, 0.001);
    ray.TMax = distance;
    RayQuery<RAY_FLAG_CULL_NON_OPAQUE> query;
    query.TraceRayInline(scene, RAY_FLAG_NONE, 1, ray);
    while (query.Proceed()) {}
    return query.CommittedStatus() == COMMITTED_TRIANGLE_HIT ? query.CommittedRayT() : -1;
}
bool TriangleFootprint(float3 ray_origin, float3 dx, float3 dy, float3 position, float3 a, float3 b, float3 c,
                       out float3 normal, out float3 weights_dx, out float3 weights_dy) {
    normal=0; weights_dx=0; weights_dy=0;
    float3 ab=b-a, ac=c-a, n=cross(ab,ac);
    float area_squared=dot(n,n);
    if(!isfinite(area_squared) || area_squared<1e-20) return false;
    normal=n*rsqrt(area_squared);
    float denominator_x=dot(normal,dx), denominator_y=dot(normal,dy);
    if(abs(denominator_x)<1e-8 || abs(denominator_y)<1e-8) return false;
    float plane=dot(normal,a-ray_origin);
    float3 step_x=ray_origin+dx*(plane/denominator_x)-position;
    float3 step_y=ray_origin+dy*(plane/denominator_y)-position;
    float3 basis_b=cross(ac,n)/area_squared, basis_c=cross(n,ab)/area_squared;
    float2 bx=float2(dot(step_x,basis_b),dot(step_x,basis_c));
    float2 by=float2(dot(step_y,basis_b),dot(step_y,basis_c));
    weights_dx=float3(-bx.x-bx.y,bx);
    weights_dy=float3(-by.x-by.y,by);
    return all(isfinite(weights_dx)) && all(isfinite(weights_dy));
}

// Captured diffuse vertex lighting and base texture belong to the hit triangle,
// so this radiance does not move to another screen pixel when the camera turns.
// Supported subtractive lightmaps use the second captured UV set. Specular
// lobes and other multi-texture combiners are not reconstructed here yet.
float3 MaterialReflection(float3 origin, float3 direction, float distance, float3 footprint_origin,
                          float3 direction_x, float3 direction_y, out float hit_distance, out float valid) {
    hit_distance = -1;
    valid = 0;
    RayDesc ray;
    ray.Origin = origin; ray.Direction = direction;
    ray.TMin = max(misc.x * 0.25, 0.001); ray.TMax = distance;
    RayQuery<RAY_FLAG_NONE> query;
    query.TraceRayInline(scene, RAY_FLAG_NONE, 3, ray);
    while (query.Proceed()) {
        if (query.CandidateType() == CANDIDATE_NON_OPAQUE_TRIANGLE &&
            OpaqueCandidate(geometry_offsets[query.CandidateInstanceID() + query.CandidateGeometryIndex()] +
                query.CandidatePrimitiveIndex(), query.CandidateTriangleBarycentrics()))
            query.CommitNonOpaqueTriangleHit();
    }
    if (query.CommittedStatus() != COMMITTED_TRIANGLE_HIT) return 0;
    hit_distance = query.CommittedRayT();
    uint primitive = geometry_offsets[query.CommittedInstanceID() + query.CommittedGeometryIndex()] + query.CommittedPrimitiveIndex();
    uint stride = (uint)misc.w;
    uint base = primitive * 3 * stride;
    float2 bary = query.CommittedTriangleBarycentrics();
    float3 weights = float3(1-bary.x-bary.y, bary.x, bary.y);
    float4 a=clip_vertices[base+1], b=clip_vertices[base+stride+1], c=clip_vertices[base+2*stride+1];
    if (a.z < -1.5) return 0; // unsupported or exhausted material table
    float3 color = clip_vertices[base+2].rgb * weights.x + clip_vertices[base+stride+2].rgb * weights.y + clip_vertices[base+2*stride+2].rgb * weights.z;
    float3 weights_dx=0,weights_dy=0,hit_normal;
    bool footprint=false;
    if(any(direction_x != 0) && any(direction_y != 0))
        footprint=TriangleFootprint(footprint_origin,direction_x,direction_y,origin+direction*hit_distance,
            ClipToView(clip_vertices[base]),ClipToView(clip_vertices[base+stride]),ClipToView(clip_vertices[base+2*stride]),
            hit_normal,weights_dx,weights_dy);
    float4 base_texel = 1;
    if (a.z >= 0) {
        uint material = (uint)(a.z+0.5);
        if (material >= sample_options.w) return 0;
        float2 uv = a.xy * weights.x + b.xy * weights.y + c.xy * weights.z;
        uint width,height,levels;
        alpha_textures[NonUniformResourceIndex(material)].GetDimensions(0,width,height,levels);
        if (!width || !height || !levels) return 0;
        float lod = min(float(levels-1), max(0.0,log2(float(max(width,height))/512.0)));
        float2 uv_dx=a.xy*weights_dx.x+b.xy*weights_dx.y+c.xy*weights_dx.z;
        float2 uv_dy=a.xy*weights_dy.x+b.xy*weights_dy.y+c.xy*weights_dy.z;
        base_texel = footprint ? alpha_textures[NonUniformResourceIndex(material)].SampleGrad(alpha_sampler,uv,uv_dx,uv_dy) :
            alpha_textures[NonUniformResourceIndex(material)].SampleLevel(alpha_sampler,uv,lod);
        color *= base_texel.rgb;
    }
    if (stride >= 4) {
        float4 lm = clip_vertices[base+3];
        if (lm.w == 1 || lm.w == 2) {
            if (lm.z < 0 || lm.z >= sample_options.w) return 0;
            float2 uv = lm.xy*weights.x + clip_vertices[base+stride+3].xy*weights.y +
                        clip_vertices[base+2*stride+3].xy*weights.z;
            uint material = (uint)(lm.z+.5);
            uint width,height,levels;
            alpha_textures[NonUniformResourceIndex(material)].GetDimensions(0,width,height,levels);
            if (!width || !height || !levels) return 0;
            float lod = min(float(levels-1), max(0.0,log2(float(max(width,height))/512.0)));
            float2 uv_dx=lm.xy*weights_dx.x+clip_vertices[base+stride+3].xy*weights_dx.y+clip_vertices[base+2*stride+3].xy*weights_dx.z;
            float2 uv_dy=lm.xy*weights_dy.x+clip_vertices[base+stride+3].xy*weights_dy.y+clip_vertices[base+2*stride+3].xy*weights_dy.z;
            float4 lightmap = footprint ? alpha_textures[NonUniformResourceIndex(material)].SampleGrad(alpha_sampler,uv,uv_dx,uv_dy) :
                alpha_textures[NonUniformResourceIndex(material)].SampleLevel(alpha_sampler,uv,lod);
            color = saturate((base_texel.rgb-lightmap.rgb)*lightmap.a);
        }
    }
    valid = all(isfinite(color)) ? 1 : 0;
    return valid ? max(color,0) : 0;
}

float Noise(uint2 p) {
    uint x = p.x * 1973u + p.y * 9277u + 89173u;
    x = (x ^ (x >> 16)) * 0x7feb352du;
    return float(x & 0xffffu) / 65536.0;
}

uint2 TraceDimensions() {
    uint scale = (uint)misc.z;
    return (dimensions.xy + scale - 1) / scale;
}
uint2 TracePixel(uint2 low) {
    uint scale = (uint)misc.z;
    return min(low * scale + scale / 2, dimensions.xy - 1);
}
bool SurfacePixel(int2 px) {
    return all(float2(px) >= viewport.xy) && all(float2(px) < viewport.xy + viewport.zw) &&
           RawDepth(px) < depth_range.w - 1e-6 && (Stencil(px) & 0x80u) == 0;
}
float ViewZ(int2 px) {
    float ndc_depth = (RawDepth(px) - depth_range.z) / (depth_range.w - depth_range.z);
    return depth_range.x / (ndc_depth - depth_range.y);
}

float2 EncodeNormal(float3 n) {
    n /= abs(n.x) + abs(n.y) + abs(n.z);
    float2 e = n.xy;
    if (n.z < 0) e = (1 - abs(e.yx)) * float2(e.x >= 0 ? 1 : -1, e.y >= 0 ? 1 : -1);
    return e * 0.5 + 0.5;
}
float3 DecodeNormal(float2 e) {
    e = e * 2 - 1;
    float3 n = float3(e, 1 - abs(e.x) - abs(e.y));
    if (n.z < 0) n.xy = (1 - abs(n.yx)) * float2(n.x >= 0 ? 1 : -1, n.y >= 0 ? 1 : -1);
    return normalize(n);
}
float3 ViewDirection(uint2 px) {
    float2 ndc = (float2(px) + 0.5 - viewport.xy - jitter.xy) / viewport.zw * float2(2, -2) + float2(-1, 1);
    return normalize(float3((ndc - projection.zw) * projection.xy, 1));
}
float MarchDistance(uint2 px) {
    if (RawDepth(px) >= depth_range.w - 1e-6) return volume.z;
    float d = length(View(px));
    return isfinite(d) ? min(d, volume.z) : 0;
}
uint VolumeSteps(float distance) {
    uint budget = clamp(sample_options.y, 1u, 32u);
    float spacing = volume.z / budget;
    return clamp((uint)ceil(distance / max(spacing, 0.001)), min(2u, budget), budget);
}
float3 ScatterColor(uint2 px, float scatter) {
    float g = volume.w;
    float cosine = dot(ViewDirection(px), normalize(test_light.xyz));
    float phase = (1 - g * g) / (12.5663706 * pow(max(0.05, 1 + g * g - 2 * g * cosine), 1.5));
    return sun.rgb * (scatter * volume.y * phase);
}
float3 Scattering(uint2 px, float distance, bool save_prefix, uint2 cell, float cutoff) {
    if (save_prefix) traced_prefix[uint3(cell, 0)] = 0;
    if (distance <= 0 || volume.x <= 0) return 0;
    float3 view = ViewDirection(px), light = normalize(test_light.xyz);
    uint count = VolumeSteps(distance);
    if (save_prefix) {
        traced_prefix[uint3(cell, 33)] = float(count);
        traced_prefix[uint3(cell, 34)] = distance;
    }
    float step = distance / count;
    // Pure single-scattering medium: sigma_s = sigma_t = volume.x.
    // Integral over a cell is T(s0) * (1-exp(-sigma_t*ds)); visibility
    // supplies Li(s), evaluated once inside each cell.
    float step_transmittance = exp(-volume.x * step);
    float step_scattering = 1 - step_transmittance;
    // Decorrelate visibility samples along each ray. Reusing one offset makes
    // repeated foliage gaps brighten/darken whole rays together. Sample the full
    // cell: restricting offsets to its middle half misses thin edge intervals.
    // Keep the seed frame-independent until volume history is reprojected.
    float scatter = 0, clipped = 0;
    float transmittance = 1;
    for (uint i = 0; i < count; ++i) {
        float offset = Noise(px ^ uint2(83u + i * 1664525u, 719u + i * 1013904223u));
        float t = (i + offset) * step;
        float3 sample_position = view * t;
        float visible = HitDistance(sample_position, light, tuning.y, true) < 0 ? 1 : 0;
        // Integrate attenuation over the complete cell. Jitter only its
        // visibility sample, so unobstructed energy is independent of step count.
        float cell_light = transmittance * step_scattering * visible;
        scatter += cell_light;
        if ((i + 1) * step <= cutoff) clipped += cell_light;
        else if (i * step < cutoff)
            clipped += transmittance * (1 - exp(-volume.x * (cutoff - i * step))) * visible;
        transmittance *= step_transmittance;
        if (save_prefix) traced_prefix[uint3(cell, i + 1)] = scatter;
    }
    return ScatterColor(px, clipped);
}

// BVH intersection determines the hit. The current scene image supplies radiance
// only when that hit is visible to the camera; no hidden material is fabricated.
float3 ScreenRadiance(float3 hit, out float valid) {
    valid = 0;
    if (hit.z <= 0) return 0;
    float2 ndc = hit.xy / (projection.xy * hit.z) + projection.zw;
    float2 hit_px = (ndc * float2(0.5, -0.5) + 0.5) * viewport.zw + viewport.xy + jitter.xy;
    if (any(hit_px < viewport.xy) || any(hit_px >= viewport.xy + viewport.zw)) return 0;
    int2 px = int2(hit_px);
    if (!SurfacePixel(px)) return 0;
    float tolerance = max(misc.x * 8, abs(hit.z) * 0.015);
    if (abs(ViewZ(px) - hit.z) >= tolerance) return 0;
    valid = 1;
    return Color(px).rgb;
}

[numthreads(8, 8, 1)]
void TraceVolume(uint3 id : SV_DispatchThreadID) {
    uint2 low = id.xy * (uint)gi.z;
    if (any(low >= TraceDimensions())) return;
    uint2 px = TracePixel(low);
    traced_volume[low] = 0;
    if (any(float2(px) < viewport.xy) || any(float2(px) >= viewport.xy + viewport.zw)) return;
    float distance = MarchDistance(px);
    uint block = (uint)misc.z * (uint)gi.z;
    uint2 first = low * (uint)misc.z;
    float extent = distance;
    [loop] for (uint y = 0; y < block; ++y)
        [loop] for (uint x = 0; x < block; ++x) {
            uint2 q = first + uint2(x, y);
            if (all(q < dimensions.xy) && all(float2(q) >= viewport.xy) &&
                all(float2(q) < viewport.xy + viewport.zw)) extent = max(extent, MarchDistance(q));
        }
    traced_volume[low] = float4(Scattering(px, extent, (misc.z * gi.z) > 1, low / (uint)gi.z, distance), distance);
}

[numthreads(8, 8, 1)]
void TraceEffects(uint3 id : SV_DispatchThreadID) {
    uint2 low = id.xy;
    if (any(low >= TraceDimensions())) return;
    uint2 px = TracePixel(low);
    traced_factors[low] = float4(1, 1, 0.5, 0.5);
    traced_reflections[low] = 0;
    traced_gi[low] = float4(0, 0, 0, -1);
    if (any(float2(px) < viewport.xy) || any(float2(px) >= viewport.xy + viewport.zw)) return;
    if ((Stencil(px) & 0x80u) != 0) return;
    if (RawDepth(px) >= depth_range.w - 1e-6) return;
    float3 p = View(px);
    float3 n = Normal(px, p);
    if (!all(isfinite(p)) || !all(isfinite(n)) || length(n) < 0.5) return;
    float3 origin = p + n * misc.x;
    float ao = 1, shadow = 1;
    float3 reflected = 0;
    float reflection_valid = 0;
    float3 bounce = 0;
    uint ao_count = clamp(trace_options.x, 1u, 16u);
    uint gi_count = clamp(sample_options.z, 1u, 8u);
    // Both estimators use cosine-weighted hemisphere rays and the same origin.
    // Take one AO stratum from each GI band; extend only those rays to the
    // larger radius and reuse their nearest intersection for both effects.
    bool shared_bounce = (dimensions.w & 17u) == 17u && ao_count % gi_count == 0;
    uint band = shared_bounce ? ao_count / gi_count : 1;
    if ((dimensions.w & 1u) != 0) {
        float3 tangent = normalize(cross(abs(n.z) < 0.9 ? float3(0, 0, 1) : float3(0, 1, 0), n));
        float3 bitangent = cross(n, tangent);
        float blocked = 0;
        uint count = ao_count;
        float angle = Noise(px) * 6.2831853;
        for (uint i = 0; i < count; ++i) {
            float z = sqrt(1 - (i + 0.5) / count);
            float r = sqrt(max(0, 1 - z * z));
            float a = angle + i * 2.39996323;
            float3 dir = tangent * (cos(a) * r) + bitangent * (sin(a) * r) + n * z;
            uint group = i / band;
            uint choice = min(band - 1, (uint)(Noise(px ^ uint2(961u + group * 1664525u, 227u)) * band));
            bool gather_bounce = shared_bounce && i % band == choice;
            float radius = gather_bounce ? max(tuning.x, gi.x) : tuning.x;
            float t = ClosestDistance(origin, dir, radius);
            blocked += t >= 0 ? saturate(1 - t / tuning.x) : 0;
            if (gather_bounce && t > 0 && t <= gi.x) {
                float valid;
                bounce += ScreenRadiance(origin + dir * t, valid);
            }
        }
        ao = 1 - misc.y * blocked / count;
    }
    if ((dimensions.w & 2u) != 0) {
        float3 light = normalize(test_light.xyz);
        // Sample the finite angular size of the sun to create a geometric
        // penumbra, rather than blurring a binary shadow across object edges.
        if (dot(n, light) > 0) {
            float3 tangent = normalize(cross(abs(light.z) < 0.9 ? float3(0, 0, 1) : float3(0, 1, 0), light));
            float3 bitangent = cross(light, tangent);
            uint count = sun.w > 0 ? clamp(sample_options.x, 1u, 32u) : 1;
            float blocked = 0;
            float turn = Noise(px ^ uint2(417, 137)) * 6.2831853;
            for (uint i = 0; i < count; ++i) {
                float radius = tan(sun.w) * sqrt((i + 0.5) / count);
                float angle = turn + i * 2.39996323;
                float3 dir = normalize(light + radius * (cos(angle) * tangent + sin(angle) * bitangent));
                blocked += HitDistance(origin, dir, tuning.y, true) >= 0 ? 1 : 0;
            }
            shadow = 1 - test_light.w * blocked / count;
        }
    }
    float reflection_distance = -1;
    if (((dimensions.w & 4u) != 0 || trace_options.w == 8) && (Stencil(px) & 0x50u) == 0x40u) {
        float3 dir = reflect(normalize(p), n);
        if (misc.w >= 3)
            reflected = MaterialReflection(origin, dir, tuning.z, 0, 0, 0, reflection_distance, reflection_valid);
        else {
            reflection_distance = ClosestDistance(origin, dir, tuning.z);
            if (reflection_distance > 0)
                reflected = ScreenRadiance(origin + dir * reflection_distance, reflection_valid);
        }
    }
    if ((dimensions.w & 16u) != 0 && !shared_bounce) {
        float3 tangent = normalize(cross(abs(n.z) < 0.9 ? float3(0, 0, 1) : float3(0, 1, 0), n));
        float3 bitangent = cross(n, tangent);
        uint count = clamp(sample_options.z, 1u, 8u);
        float angle = Noise(px ^ uint2(961, 227)) * 6.2831853;
        for (uint i = 0; i < count; ++i) {
            float r = sqrt((i + 0.5) / count), z = sqrt(1 - r * r);
            float a = angle + i * 2.39996323;
            float3 dir = tangent * (cos(a) * r) + bitangent * (sin(a) * r) + n * z;
            float t = ClosestDistance(origin, dir, gi.x);
            if (t > 0) {
                float valid;
                bounce += ScreenRadiance(origin + dir * t, valid);
            }
        }
    }
    // Normalize by the GI sample count, including shared rays that missed.
    // Scene color remains the reflectance approximation at composite.
    bounce *= gi.y / gi_count;
    traced_gi[low] = float4(bounce, reflection_distance);
    float fresnel = 0.15 + 0.85 * pow(1 - saturate(dot(-normalize(p), n)), 5);
    float blend = saturate(tuning.w * fresnel * reflection_valid);
    traced_factors[low] = float4(ao, shadow, EncodeNormal(n));
    // Premultiplication prevents missing ray hits from adding black during upsampling.
    traced_reflections[low] = float4(reflected * blend, blend);
}

// Intersect adjacent pixel rays with the receiver plane, then express their
// displacement in barycentric coordinates. Each UV set gets its own gradients.
// This also works across triangle edges without sampling a different material.
bool ReceiverFootprint(uint2 px, float3 position, float3 a, float3 b, float3 c,
                       out float3 normal, out float3 weights_dx, out float3 weights_dy) {
    return TriangleFootprint(0,ViewDirection(px+uint2(1,0)),ViewDirection(px+uint2(0,1)),
                             position,a,b,c,normal,weights_dx,weights_dy);
}

// The verified metal combiner has diffuse lightmap shading plus an environment
// term weighted by base alpha and vertex alpha. Rebuild that term at the actual
// triangle, leaving unsupported receivers and uncaptured reflection rays native.
bool MetalReflection(uint2 px, out float3 shaded, out float3 radiance, out float3 reflected, out float hit) {
    shaded=0; radiance=0; reflected=0; hit=-1;
    if (misc.w < 4) return false;
    float3 direction=ViewDirection(px);
    float distance=length(View(px));
    RayDesc ray; ray.Origin=0; ray.Direction=direction; ray.TMin=.001; ray.TMax=distance+max(misc.x*4,distance*.001);
    RayQuery<RAY_FLAG_CULL_NON_OPAQUE> query;
    query.TraceRayInline(scene,RAY_FLAG_NONE,1,ray);
    while(query.Proceed()) {}
    if(query.CommittedStatus()!=COMMITTED_TRIANGLE_HIT || abs(query.CommittedRayT()-distance)>max(misc.x*4,distance*.001)) return false;
    uint stride=(uint)misc.w;
    uint primitive=geometry_offsets[query.CommittedInstanceID()+query.CommittedGeometryIndex()]+query.CommittedPrimitiveIndex();
    uint base=primitive*3*stride;
    float4 lm=clip_vertices[base+3];
    if(lm.w!=2 || lm.z<0 || lm.z>=sample_options.w) return false;
    float2 bary=query.CommittedTriangleBarycentrics();
    float3 weights=float3(1-bary.x-bary.y,bary.x,bary.y);
    float4 vertex=clip_vertices[base+2]*weights.x+clip_vertices[base+stride+2]*weights.y+clip_vertices[base+2*stride+2]*weights.z;
    if(vertex.a<=1e-5 && trace_options.w!=7 && trace_options.w!=8) return false;
    float4 a=clip_vertices[base+1], b=clip_vertices[base+stride+1], c=clip_vertices[base+2*stride+1];
    if(a.z < -1.5 || a.z>=sample_options.w) return false;
    float3 pa=ClipToView(clip_vertices[base]), pb=ClipToView(clip_vertices[base+stride]), pc=ClipToView(clip_vertices[base+2*stride]);
    float3 normal, weights_dx, weights_dy;
    if(!ReceiverFootprint(px,direction*query.CommittedRayT(),pa,pb,pc,normal,weights_dx,weights_dy)) return false;
    float4 texel=1;
    if(a.z>=0) {
        float2 uv=a.xy*weights.x+b.xy*weights.y+c.xy*weights.z;
        float2 uv_dx=a.xy*weights_dx.x+b.xy*weights_dx.y+c.xy*weights_dx.z;
        float2 uv_dy=a.xy*weights_dy.x+b.xy*weights_dy.y+c.xy*weights_dy.z;
        texel=alpha_textures[NonUniformResourceIndex((uint)(a.z+.5))].SampleGrad(alpha_sampler,uv,uv_dx,uv_dy);
    }
    if(vertex.a*texel.a<=1e-5 && trace_options.w!=7 && trace_options.w!=8) return false;
    float2 light_uv=lm.xy*weights.x+clip_vertices[base+stride+3].xy*weights.y+clip_vertices[base+2*stride+3].xy*weights.z;
    float2 light_dx=lm.xy*weights_dx.x+clip_vertices[base+stride+3].xy*weights_dx.y+clip_vertices[base+2*stride+3].xy*weights_dx.z;
    float2 light_dy=lm.xy*weights_dy.x+clip_vertices[base+stride+3].xy*weights_dy.y+clip_vertices[base+2*stride+3].xy*weights_dy.z;
    float4 lightmap=alpha_textures[NonUniformResourceIndex((uint)(lm.z+.5))].SampleGrad(alpha_sampler,light_uv,light_dx,light_dy);
    if(dot(normal,direction)>0) normal=-normal;
    reflected=reflect(direction,normal);
    if(trace_options.w==7) return true;
    float valid;
    // Mirror the camera across the receiver plane to propagate pixel footprints.
    radiance=MaterialReflection(direction*query.CommittedRayT()+normal*misc.x,reflected,tuning.z,
        2*dot(direction*query.CommittedRayT(),normal)*normal,
        reflect(ViewDirection(px+uint2(1,0)),normal),reflect(ViewDirection(px+uint2(0,1)),normal),hit,valid);
    if(hit<0) return false; // Preserve native shading when the captured scene has no reflection geometry.
    float3 diffuse=(texel.rgb-lightmap.rgb)*lightmap.a;
    float3 material=saturate(diffuse+saturate(radiance*saturate(vertex.a))*texel.a);
    shaded=saturate(lerp(fog_color.rgb,material,saturate(vertex.b)));
    return all(isfinite(shaded));
}

// Glass has its own instance mask and never acts as an opaque shadow blocker.
// Trace receivers at output resolution so a window cannot bleed onto its frame.
bool GlassReflection(uint2 px, out float3 color, out float opacity, out float3 reflected, out float hit) {
    color = 0; opacity = 0; reflected = 0; hit = -1;
    if (gi.w == 0 || misc.w < 3) return false;
    float3 direction = ViewDirection(px);
    float distance = RawDepth(px) >= depth_range.w - 1e-6 ? 10000 : length(View(px));
    RayDesc ray; ray.Origin = 0; ray.Direction = direction; ray.TMin = 0.001; ray.TMax = distance;
    RayQuery<RAY_FLAG_CULL_NON_OPAQUE> query;
    query.TraceRayInline(scene, RAY_FLAG_NONE, 4, ray);
    while (query.Proceed()) {}
    if (query.CommittedStatus() != COMMITTED_TRIANGLE_HIT) return false;
    uint primitive = geometry_offsets[query.CommittedInstanceID()+query.CommittedGeometryIndex()]+query.CommittedPrimitiveIndex();
    uint stride = (uint)misc.w;
    uint base = primitive*3*stride;
    float2 bary=query.CommittedTriangleBarycentrics();
    float3 weights=float3(1-bary.x-bary.y,bary.x,bary.y);
    float3 a=ClipToView(clip_vertices[base]), b=ClipToView(clip_vertices[base+stride]), c=ClipToView(clip_vertices[base+2*stride]);
    float3 normal=normalize(cross(b-a,c-a));
    if (!all(isfinite(normal))) return false;
    if (dot(normal,direction)>0) normal=-normal;
    float4 spec=clip_vertices[base+2]*weights.x+clip_vertices[base+stride+2]*weights.y+clip_vertices[base+2*stride+2]*weights.z;
    opacity=saturate(spec.a);
    reflected = reflect(direction,normal);
    if (trace_options.w == 7 || trace_options.w == 9) return true;
    float valid;
    float3 p=direction*query.CommittedRayT();
    float3 radiance=MaterialReflection(p+normal*misc.x,reflected,tuning.z,2*dot(p,normal)*normal,
        reflect(ViewDirection(px+uint2(1,0)),normal),reflect(ViewDirection(px+uint2(0,1)),normal),hit,valid);
    if (trace_options.w == 11) {
        // Green: shaded geometry, yellow: environment fallback, magenta: unshaded hit.
        color = valid != 0 ? float3(0, 1, 0) : hit < 0 ? float3(1, 1, 0) : float3(1, 0, 1);
        return true;
    }
    // A hit with missing material data still blocks the environment. Only a
    // geometric miss can use the authored fallback until scene coverage grows.
    if (valid == 0 && hit < 0) {
        // Preserve the authored environment only where the captured scene has no
        // shaded hit. Full scene coverage is required to eliminate this fallback.
        float4 ma=clip_vertices[base+1], mb=clip_vertices[base+stride+1], mc=clip_vertices[base+2*stride+1];
        if (ma.z<0 || ma.z>=sample_options.w) return false;
        float2 uv=ma.xy*weights.x+mb.xy*weights.y+mc.xy*weights.z;
        radiance=alpha_textures[NonUniformResourceIndex((uint)(ma.z+0.5))].SampleLevel(alpha_sampler,uv,0).rgb;
    }
    color=saturate(radiance+spec.rgb*(1-saturate(radiance)));
    return true;
}

[numthreads(8, 8, 1)]
void CompositeEffects(uint3 id : SV_DispatchThreadID) {
    uint2 px = id.xy;
    if (any(px >= dimensions.xy)) return;
    float reactive = fog_color.w != 0 ? reactive_input.Load(int3(px,0)) : 0;
    if(fog_color.w != 0) reactive_output[px]=reactive;
    float4 original = Color(px);
    result[px] = (trace_options.w == 5 || trace_options.w == 7 || trace_options.w == 8 || trace_options.w == 11) ?
        float4(0, 0, 0, original.a) : original;
    if (any(float2(px) < viewport.xy) || any(float2(px) >= viewport.xy + viewport.zw)) return;
    uint material = Stencil(px);
    bool glass_enabled = gi.w != 0 && ((dimensions.w & 4u) != 0 || trace_options.w == 3 || (trace_options.w >= 7 && trace_options.w <= 9) || trace_options.w == 11);
    float3 glass_color = 0, glass_direction = 0;
    float glass_opacity = 0, glass_distance = -1;
    bool glass_hit = false;
    if (glass_enabled) glass_hit = GlassReflection(px, glass_color, glass_opacity, glass_direction, glass_distance);
    if(glass_hit && fog_color.w != 0 && trace_options.w == 0) {
        float3 delta=abs(glass_color-original.rgb)*glass_opacity;
        float contrast=all(isfinite(delta)) ? saturate(max(delta.r,max(delta.g,delta.b))) : 1;
        reactive_output[px]=max(reactive,contrast);
    }
    if (trace_options.w == 11) {
        result[px] = float4(glass_hit ? glass_color : float3(0, 0, 0), original.a);
        return;
    }
    if (trace_options.w == 9) {
        // Cyan glass; magenta excluded/first-person; green opaque reflective.
        result[px] = float4(glass_hit ? float3(0, 1, 1) : (material & 0x80u) != 0 ? float3(1, 0, 1) :
                           (material & 0x40u) != 0 ? float3(0, 1, 0) : float3(0.1, 0.1, 0.1), original.a);
        return;
    }
    if ((material & 0x80u) != 0 && (dimensions.w & 8u) == 0) {
        // The exclusion belongs to the opaque depth. A pane in front of that
        // depth still reflects; a weapon in front of the pane blocks its ray.
        if (glass_hit) {
            float3 value = lerp(original.rgb, glass_color, glass_opacity);
            if (trace_options.w == 3) value = glass_color;
            if (trace_options.w == 7) value = glass_direction * 0.5 + 0.5;
            if (trace_options.w == 8) value = max(0, saturate(glass_distance / tuning.z)).xxx;
            result[px] = float4(value, original.a);
        }
        return;
    }
    bool surface = SurfacePixel(px);
    bool volumetric = (dimensions.w & 8u) != 0;
    if (!surface && !volumetric && !glass_enabled) return;
    uint scale = (uint)misc.z;
    float3 center = surface ? View(px) : 0;
    float3 normal = surface ? Normal(px, center) : 0;
    surface = surface && all(isfinite(center)) && all(isfinite(normal));
    float center_distance = volumetric ? MarchDistance(px) : 0;
    float2 coord = (float2(px) - scale / 2) / scale;
    int2 base = int2(floor(coord + 0.5));
    float2 factors = 0;
    float4 reflection = 0;
    float3 scattering = 0;
    float3 bounce = 0;
    float factor_weight = 0, reflection_weight = 0, volume_weight = 0;
    float ao_sum = 0, ao_weight = 0, gi_weight = 0;
    float plane_tolerance = max(misc.x * 4, abs(center.z) * 0.005);
    // Spatial denoising only touches lighting. Plane distance plus normal agreement
    // prevents AO/shadows bleeding over silhouettes or between perpendicular walls.
    // AO and indirect light use a wider footprint; reflections keep their smaller support.
    // Volumetrics are filtered on their own sparse sampling grid below.
    [loop] for (int y = -2; y <= 2; ++y) {
        [loop] for (int x = -2; x <= 2; ++x) {
            bool inner = abs(x) <= 1 && abs(y) <= 1;
            if (!inner && (dimensions.w & 17u) == 0 && !volumetric) continue;
            int2 sample = clamp(base + int2(x, y), int2(0, 0), int2(TraceDimensions()) - 1);
            int2 full = TracePixel(sample);
            float2 delta = float2(sample) - coord;
            float spatial = exp2(-dot(delta, delta) * 0.8);
            if (surface && (inner || (dimensions.w & 17u) != 0) && (dimensions.w & 23u) != 0 && SurfacePixel(full)) {
                float4 terms = effect_factors.Load(int3(sample, 0));
                float3 sample_position = View(full);
                float3 sample_normal = DecodeNormal(terms.zw);
                float separation = abs(dot(normal, sample_position - center));
                float agreement = saturate(dot(normal, sample_normal));
                if (all(isfinite(sample_position)) && separation < plane_tolerance * 4 && agreement > 0.6) {
                    float edge = exp2(-separation / plane_tolerance) * pow(agreement, 16);
                    float aw = exp2(-dot(delta, delta) * 0.3) * edge;
                    ao_sum += terms.x * aw;
                    ao_weight += aw;
                    if ((dimensions.w & 16u) != 0) {
                        bounce += effect_gi.Load(int3(sample, 0)).rgb * aw;
                        gi_weight += aw;
                    }
                    if (inner) {
                        float w = spatial * edge;
                        factors += terms.xy * w;
                        factor_weight += w;
                        // Keep reflections on the smaller bilinear footprint.
                        float2 bilinear = saturate(1 - abs(delta));
                        float rw = bilinear.x * bilinear.y * edge;
                        if ((dimensions.w & 4u) != 0)
                            reflection += effect_reflections.Load(int3(sample, 0)) * rw;
                        reflection_weight += rw;
                    }
                }
            }
            if (volumetric) {
                // Address populated volume cells directly. Filtering on the surface
                // grid mostly reads empty cells when volume tracing skips every
                // other row/column, leaving too few samples to suppress grain.
                int volume_stride = max(1, (int)gi.z);
                float2 volume_coord = coord / volume_stride;
                int2 volume_base = int2(floor(volume_coord + 0.5));
                int2 volume_max = (int2(TraceDimensions()) - 1) / volume_stride;
                int2 volume_cell = clamp(volume_base + int2(x, y), int2(0, 0), volume_max);
                float2 volume_delta = float2(volume_cell) - volume_coord;
                float4 v = effect_volume.Load(int3(volume_cell * volume_stride, 0));
                float tolerance = max(0.1, center_distance * 0.03);
                float separation = abs(v.a - center_distance);
                if (v.a > 0 && separation < tolerance * 4) {
                    float w = exp2(-dot(volume_delta, volume_delta) * 0.35) * exp2(-separation / tolerance);
                    scattering += v.rgb * w;
                    volume_weight += w;
                }
            }
        }
    }
    factors = factor_weight > 1e-5 ? factors / factor_weight : 1;
    factors.x = ao_weight > 1e-5 ? ao_sum / ao_weight : 1;
    reflection = reflection_weight > 1e-5 ? reflection / reflection_weight : 0;
    // Enforce eligibility again at full resolution: half-resolution samples must
    // never spread a neighboring metal's reflection onto a matte floor.
    if ((material & 0x40u) == 0) reflection = 0;
    bounce = gi_weight > 1e-5 ? bounce / gi_weight : 0;
    bool resolve_volume = volumetric && (misc.z * gi.z) > 1 && center_distance > 0 && volume_weight <= 1e-5 &&
                          (trace_options.w == 0 || trace_options.w == 4);
    scattering = volume_weight > 1e-5 ? scattering / volume_weight : 0;
    // Removing warm direct light leaves a cooler ambient-lit shadow. This keeps
    // the existing material color instead of painting an arbitrary dark overlay.
    float3 sun_tint = sun.rgb / max(max(sun.r, max(sun.g, sun.b)), 0.001);
    float3 shadow_tint = 1 - (1 - factors.y) * sun_tint;
    float3 metal_color=0, metal_radiance=0, metal_direction=0;
    float metal_distance=-1;
    bool metal_hit=false;
    if ((material & 0x90u)==0x10u && ((dimensions.w & 4u)!=0 || trace_options.w==3 || trace_options.w==7 || trace_options.w==8))
        metal_hit=MetalReflection(px,metal_color,metal_radiance,metal_direction,metal_distance);
    if(metal_hit) { original.rgb=metal_color; reflection=0; }
    float3 final = original.rgb * factors.x * shadow_tint * (1 - reflection.a) + reflection.rgb + scattering + original.rgb * bounce;
    if (trace_options.w == 1 && surface) final = factors.xxx;
    if (trace_options.w == 2 && surface) final = factors.yyy;
    if (trace_options.w == 3 && surface) final = reflection.a > 1e-5 ? reflection.rgb / reflection.a : 0;
    if (metal_hit && trace_options.w == 3) final = metal_radiance;
    if (glass_hit)
        final = trace_options.w == 3 ? glass_color : lerp(final, glass_color, glass_opacity);
    if (trace_options.w == 4) final = scattering;
    if (trace_options.w == 5) final = original.rgb * bounce;
    if (trace_options.w == 6 && surface) final = normal * 0.5 + 0.5;
    if (trace_options.w == 7)
        final = surface && (material & 0x40u) != 0 ? reflect(normalize(center), normal) * 0.5 + 0.5 : 0;
    if (trace_options.w == 8) {
        int2 nearest = clamp(base, int2(0, 0), int2(TraceDimensions()) - 1);
        float t = effect_gi.Load(int3(nearest, 0)).a;
        // Black is a miss or an ineligible material; brighter means farther away.
        final = (material & 0x40u) != 0 && t > 0 ? saturate(t / tuning.z).xxx : 0;
    }
    if (metal_hit && trace_options.w == 7) final = metal_direction * 0.5 + 0.5;
    if (metal_hit && trace_options.w == 8) final = saturate(metal_distance / tuning.z).xxx;
    if (glass_hit && trace_options.w == 7) final = glass_direction * 0.5 + 0.5;
    if (glass_hit && trace_options.w == 8) final = saturate(glass_distance / tuning.z).xxx;
    // Green: compatible coarse endpoint. Red: needs depth reconstruction.
    if (trace_options.w == 10) final = volume_weight > 1e-5 ? float3(0, 1, 0) : float3(1, 0, 0);
    // Negative alpha is an internal pending-volume marker. The resolve pass
    // restores the source alpha before this resource becomes a graphics SRV.
    float volume_blend = glass_hit && trace_options.w == 0 ? 1 - glass_opacity : 1;
    result[px] = float4(final, resolve_volume ? -2 - volume_blend : original.a);
    if (resolve_volume) {
        uint index, ignored;
        volume_queue.InterlockedAdd(12, 1, index);
        volume_queue.Store(16 + index * 4, px.y * dimensions.x + px.x);
        uint group = index / 32;
        volume_queue.InterlockedMax(0, min(group + 1, 65535u), ignored);
        volume_queue.InterlockedMax(4, group / 65535u + 1, ignored);
    }
}

// Keep rare depth-discontinuity ray marches out of the composite's register
// footprint. Each pixel reads/writes only itself, after a UAV barrier.
[numthreads(32, 1, 1)]
void ResolveVolume(uint3 group : SV_GroupID, uint lane : SV_GroupIndex) {
    uint index = (group.x + group.y * 65535u) * 32 + lane;
    if (index >= volume_work.Load(12)) return;
    uint pixel = volume_work.Load(16 + index * 4);
    uint2 px = uint2(pixel % dimensions.x, pixel / dimensions.x);
    float4 value = result[px];
    float blend = -value.a - 2;
    float distance = MarchDistance(px);
    float scatter = 0, weight = 0;
    if (volume.x > 0 && distance > 0) {
        uint stride = max(1u, (uint)gi.z);
        float2 coord = (float2(px) - (uint)misc.z / 2) / ((uint)misc.z * stride);
        int2 base = int2(floor(coord + 0.5));
        int2 limit = (int2(TraceDimensions()) - 1) / stride;
        [loop] for (int y = -2; y <= 2; ++y) {
            [loop] for (int x = -2; x <= 2; ++x) {
                int2 cell = clamp(base + int2(x, y), int2(0, 0), limit);
                if (effect_volume.Load(int3(cell * stride, 0)).a <= 0) continue;
                float end = volume_prefix.Load(int4(cell, 34, 0));
                // Never extrapolate a ray beyond the surface where it stopped.
                if (end < distance || end <= 0) continue;
                // Reuse the exact integration grid recorded by the trace.
                uint count = (uint)volume_prefix.Load(int4(cell, 33, 0));
                float step = end / count;
                float at = min(distance / step, float(count));
                uint segment = min((uint)at, count - 1);
                float begin = volume_prefix.Load(int4(cell, segment, 0));
                float finish = volume_prefix.Load(int4(cell, segment + 1, 0));
                // The visibility is constant inside each sampled cell, but
                // attenuation is integrated analytically up to this depth.
                float fraction = (1 - exp(-volume.x * (distance - segment * step))) /
                                 max(1e-7, 1 - exp(-volume.x * step));
                float2 delta = float2(cell) - coord;
                float w = exp2(-dot(delta, delta) * 0.35);
                scatter += lerp(begin, finish, saturate(fraction)) * w;
                weight += w;
            }
        }
    }
    float3 light;
    [branch] if (weight > 1e-5) light = ScatterColor(px, scatter / weight);
    else light = Scattering(px, distance, false, 0, distance);
    value.rgb += light * blend;
    value.a = Color(px).a;
    result[px] = value;
}
