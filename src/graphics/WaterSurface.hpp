#pragma once
inline constexpr const char* s_WaterSurface = R"(
float3 world_position=float3(dot(ssr_world[0],float4(pane,1)),dot(ssr_world[1],float4(pane,1)),dot(ssr_world[2],float4(pane,1)));
float2 water_coord=world_position.xz/max(water_params.z,.25);
float water_time=water_params.x;
// Multiple directions and slow phase variation break up parallel wave crests.
// Fade unresolved frequencies instead of letting distant ripples alias.
float2 gradient=0;
float2 water_dx=ddx(water_coord),water_dy=ddy(water_coord);
[unroll] for(uint wave=0;wave<8;++wave) {
    float angle=wave*2.39996323+.31;
    float2 heading=float2(cos(angle),sin(angle));
    float frequency=.65*pow(1.65,float(wave));
    float phase=dot(water_coord,heading)*frequency;
    float warp=sin(dot(water_coord,float2(-heading.y,heading.x))*.19+water_time*.13+wave*1.7);
    float footprint=frequency*max(abs(dot(water_dx,heading)),abs(dot(water_dy,heading)));
    float resolved=1-smoothstep(.7,2.5,footprint);
    float amplitude=.022*pow(.79,float(wave));
    gradient+=heading*cos(phase+warp*.9+water_time*sqrt(frequency)*.65+wave*2.1)*amplitude*resolved;
}
gradient*=water_params.y;
float3 world_normal=normalize(float3(-gradient.x,1,-gradient.y));
pane_normal=normalize(float3(
    dot(float3(ssr_world[0].x,ssr_world[1].x,ssr_world[2].x),world_normal),
    dot(float3(ssr_world[0].y,ssr_world[1].y,ssr_world[2].y),world_normal),
    dot(float3(ssr_world[0].z,ssr_world[1].z,ssr_world[2].z),world_normal)));
if(dot(pane_normal,pane)>0) pane_normal=-pane_normal;
// Procedural surface radiance; no sampled native water pattern.
float water_fresnel=.02+.98*pow(1-saturate(dot(-normalize(pane),pane_normal)),5);
float sky_luminance=dot(fogin.rgb,float3(.2126,.7152,.0722));
float3 deep_water=float3(.012,.028,.032)*(.35+sky_luminance*2)+fogin.rgb*.08;
float3 sky_fallback=fogin.rgb*(.7+.3*world_normal.y);
float3 water_radiance=lerp(deep_water,sky_fallback,water_fresnel);
if(water_light.w>0) {
    float3 half_vector=normalize(normalize(water_light.xyz)-normalize(pane));
    float highlight=pow(saturate(dot(pane_normal,half_vector)),128);
    water_radiance+=water_light_color.rgb*highlight*water_light_color.w*water_fresnel;
}
outc.rgb=water_radiance;
)";
