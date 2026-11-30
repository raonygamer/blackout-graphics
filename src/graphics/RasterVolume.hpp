#pragma once
// Half-resolution scattering with spatial, depth-aware reconstruction. No history.
inline constexpr const char* s_RasterVolume = R"(
float VolumeSceneZ(int2 pixel) {
    if(SceneDepth(pixel)>=fxsettings.z-1e-6)return 60000;
    return clamp(SceneZ(pixel),0,60000);
}
float3 VolumeViewRay(float2 pixel) {
    float2 ndc=(pixel-vp.xy-zp.zw)/vp.zw*float2(2,-2)+float2(-1,1);
    return normalize(float3((ndc-proj.zw)*proj.xy,1));
}
float4 volume_integrate(float4 position:SV_Position):SV_Target {
    float2 pixel=position.xy*volume_size.zw;
    pixel=clamp(pixel,vp.xy+.5,vp.xy+vp.zw-.5);
    float z=VolumeSceneZ(int2(pixel));
    float3 direction=VolumeViewRay(pixel);
    float distance=min(z/max(direction.z,.001),shadowtuning.z);
    float3 radiance=0;
    if(fxstrength.w>0 && fxlight.w>0 && shadowconfig.x>0) {
        float transmittance=1,scatter=0;
        uint2 ip=uint2(position.xy);
        uint seed=ip.x*1973u+ip.y*9277u+89173u;
        seed=(seed^(seed>>16))*2246822519u;seed=(seed^(seed>>13))*3266489917u;seed^=seed>>16;
        float phase=(seed&65535u)/65536.0;
        [loop]for(uint i=0;i<uint(shadowtuning.y);++i) {
            // Keep strata independent of the surface depth. Otherwise moving the
            // camera moves every sample when the ray endpoint changes.
            float a=float(i)/max(shadowtuning.y,1);
            float b=float(i+1)/max(shadowtuning.y,1);
            float start=shadowtuning.z*a*a;
            if(start>=distance)break;
            float end=min(distance,shadowtuning.z*b*b);
            float step=end-start;
            float attenuation=exp(-shadowconfig.z*step);
            float offset=shadowtuning.w>0?frac(phase+float(i)*.61803398875):.5;
            float3 sample=direction*(start+offset*step);
            scatter+=transmittance*(1-attenuation)*VolumeVisibility(sample,direction*step);
            transmittance*=attenuation;
        }
        float cosine=dot(direction,fxlight.xyz),g=.4;
        // Normalize the phase over the sphere; the omitted 1/(4*pi) exaggerated forward scattering.
        float phase_function=.0795774715*(1-g*g)/pow(max(.05,1+g*g-2*g*cosine),1.5);
        radiance+=fxcolor.rgb*(scatter*phase_function*shadowconfig.w*fxstrength.w);
    }
    if(fxstrength.w>0 && fxlight.w>0 && shadowconfig.x==0 && fxlight.z>.05) {
        float2 sunpixel;ScreenPoint(fxlight.xyz*1000,sunpixel);
        float2 delta=(sunpixel-pixel)/20;float shafts=0;
        [unroll]for(uint i=1;i<=16;++i) {
            float2 at=pixel+delta*i;
            if(any(at<vp.xy)||any(at>=vp.xy+vp.zw))continue;
            shafts+=(SceneDepth(int2(at))>=fxsettings.z-1e-6?1:0)*(1-float(i)/20);
        }
        radiance+=fxcolor.rgb*(shafts/16)*pow(saturate(dot(direction,fxlight.xyz)),8)*
            (1-exp(-distance*.018))*fxcolor.w*fxstrength.w;
    }
    // Integrate each small light volume at four positions along its sphere chord.
    // Bounds eliminate lights that cannot intersect this camera ray.
    if(local_settings.z>0) [loop]for(uint light=0;light<uint(local_settings.x);++light) {
        float3 center=local_position[light].xyz;float radius=local_position[light].w;
        float closest=dot(center,direction),perpendicular=dot(center,center)-closest*closest;
        if(perpendicular>=radius*radius)continue;
        float half_chord=sqrt(max(0,radius*radius-perpendicular));
        float start=max(0,closest-half_chord),end=min(distance,closest+half_chord);
        if(end<=start)continue;
        float energy=0;
        [unroll]for(uint tap=0;tap<4;++tap) {
            float t=lerp(start,end,(tap+.5)/4),r2;
            float3 sample=direction*t,delta=sample-center;r2=dot(delta,delta);
            float window=saturate(1-r2/(radius*radius));
            float attenuation=1/max(.01,local_shape[light].x+local_shape[light].y*sqrt(r2)+local_shape[light].z*r2);
            energy+=window*window*attenuation*LocalCone(light,sample)*LocalVisibility(sample,center)*exp(-.015*t);
        }
        radiance+=local_color[light].rgb*(energy*(end-start)*shadowconfig.z*.2*local_settings.y*local_settings.z);
    }
    float luminance=dot(radiance,float3(.2126,.7152,.0722));
    radiance=lerp(luminance.xxx,radiance,fxsettings.x);
    return float4(max(radiance,0),z);
}
float4 volume_filter(float4 position:SV_Position):SV_Target {
    int2 pixel=int2(position.xy);float4 center=scene_color.Load(int3(pixel,0));
    float3 value=0;float total=0;
    [unroll]for(int tap=-4;tap<=4;++tap) {
        int2 at=clamp(pixel+int2(opt.zw)*tap,0,int2(volume_size.xy)-1);
        float4 sample=scene_color.Load(int3(at,0));
        float weight=exp(-float(tap*tap)/8)*exp(-abs(sample.a-center.a)/max(.15,center.a*.025));
        value+=sample.rgb*weight;total+=weight;
    }
    return float4(value/max(total,.0001),center.a);
}
float4 volume_composite(float4 position:SV_Position):SV_Target {
    if((SceneMask(int2(position.xy))&0x20u)!=0)return float4(0,0,0,1);
    float z=VolumeSceneZ(int2(position.xy));
    float2 uv=position.xy/volume_size.zw-.5;int2 base=int2(floor(uv));float2 fraction=frac(uv);
    float3 color=0;float total=0;
    [unroll]for(int y=0;y<2;++y)[unroll]for(int x=0;x<2;++x) {
        int2 at=clamp(base+int2(x,y),0,int2(volume_size.xy)-1);
        float4 sample=scene_color.Load(int3(at,0));
        float2 bilinear=lerp(1-fraction,fraction,float2(x,y));
        float weight=bilinear.x*bilinear.y*exp(-abs(sample.a-z)/max(.2,z*.03));
        color+=sample.rgb*weight;total+=weight;
    }
    // Avoid pulling distant fog onto foreground silhouettes when no depths match.
    color=total>.0001?color/total:float3(0,0,0);
    // Dither only the added light before an UNORM target rounds it. The FP16
    // fog buffer is smooth, but an 8-bit additive blend otherwise forms contours.
    uint2 pixel=uint2(position.xy);
    uint seed=pixel.x*1973u+pixel.y*9277u+89173u;
    seed=(seed^(seed>>16))*2246822519u;seed=(seed^(seed>>13))*3266489917u;seed^=seed>>16;
    float noise=float(seed&65535u)/65536.0-.5;
    float amplitude=min(local_settings.w,2*max(color.r,max(color.g,color.b)));
    return float4(color+noise*amplitude,1);
}
)";
