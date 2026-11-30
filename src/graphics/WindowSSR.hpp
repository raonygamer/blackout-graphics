#pragma once
// Injected into the verified alpha-blended environment-map shader. Position and
// derivatives belong to the pane, not to opaque geometry behind it.
inline constexpr const char* s_WindowSSR = R"(
float pane_z=ssr_depth.x/(i.pos.z-ssr_depth.y);
float2 pane_ndc=(i.pos.xy-ssr_jitter.xy)/ssr_depth.zw*float2(2,-2)+float2(-1,1);
float3 pane=float3((pane_ndc-ssr_projection.zw)*ssr_projection.xy*pane_z,pane_z);
float3 pane_normal=normalize(cross(ddx(pane),ddy(pane)));
if(dot(pane_normal,pane)>0) pane_normal=-pane_normal;
float3 reflected=reflect(normalize(pane),pane_normal);
float3 ray_start=pane+pane_normal*.025;
if(all(isfinite(pane_normal)) && pane_z>0) {
    float previous_t=0;
    [loop] for(uint ssr_i=1;ssr_i<=uint(ssr_controls.y);++ssr_i) {
        float t=ssr_controls.z*float(ssr_i)/ssr_controls.y;
        float3 q=ray_start+reflected*t;
        if(q.z<=.01) break;
        float2 ndc=q.xy/(ssr_projection.xy*q.z)+ssr_projection.zw;
        float2 uv=ndc*float2(.5,-.5)+.5;
        if(any(uv<=0)||any(uv>=1)) break;
        int2 pixel=int2(uv*ssr_depth.zw+ssr_jitter.xy);
        pixel=clamp(pixel,0,int2(ssr_depth.zw)-1);
        float raw=tex3.Load(int3(pixel,0)).r;
        float z=ssr_depth.x/(raw-ssr_depth.y);
        float gap=q.z-z;
        if(raw<.999999 && gap>0 && gap<max(.15,abs(reflected.z)*(t-previous_t)*1.5)) {
            float fade=saturate(min(min(uv.x,uv.y),min(1-uv.x,1-uv.y))*16);
            fade*=saturate(1-t/ssr_controls.z);
            float3 reflection=tex2.Load(int3(pixel,0)).rgb;
            outc.rgb=lerp(outc.rgb,reflection,saturate(fade*ssr_controls.x));
            break;
        }
        previous_t=t;
    }
}
)";
