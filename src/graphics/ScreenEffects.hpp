#pragma once
// Appended to the depth/AO shader. No DXR resources or instructions.
inline constexpr const char* s_ScreenEffects = R"(
Texture2D<float4> scene_color : register(t3);
// AO and shadow maps use t1 in separate entry points; no pass reads both.
Texture2DArray<float> shadow_image : register(t1);
float3 ShadowCoord(float3 p, uint cascade) {
    float4 position=float4(p,1);uint first=cascade*3;
    return float3(dot(shadowrows[first],position),dot(shadowrows[first+1],position),dot(shadowrows[first+2],position));
}
float ShadowCascade(float3 coord,uint cascade,bool filtered,float2 slope) {
    if(any(abs(coord.xy)>=.999) || coord.z<=0 || coord.z>=1) return 1;
    float2 texel=(coord.xy*float2(.5,-.5)+.5)*shadowconfig.y-.5;
    int2 base=int2(floor(texel));
    float lit=0;
    if(!filtered || shadowtuning.x==0) {
        float depth=shadow_image.Load(int4(clamp(int2(texel+.5),0,int(shadowconfig.y)-1),cascade,0));
        return coord.z-.00008<=depth?1:0;
    }
    [loop] for(int y=-int(shadowtuning.x);y<=int(shadowtuning.x);++y) [loop] for(int x=-int(shadowtuning.x);x<=int(shadowtuning.x);++x) {
        int2 sample=clamp(base+int2(x,y),0,int(shadowconfig.y)-1);
        float depth=shadow_image.Load(int4(sample,cascade,0));
        float receiver=coord.z+dot(slope,float2(sample)-texel);
        lit+=receiver-.00008<=depth?1:0;
    }
    return lit/pow(2*shadowtuning.x+1,2);
}
// Evaluate derivatives before any per-pixel early return or cascade selection.
// Only the unoffset receiver position contributes to its plane gradient.
float2 ShadowReceiverSlope(float3 p,uint cascade) {
    float3 coord=ShadowCoord(p,cascade);
    float3 screen=float3(coord.xy*float2(.5,-.5)*shadowconfig.y,coord.z);
    float3 dx=ddx(screen),dy=ddy(screen);
    float determinant=dx.x*dy.y-dx.y*dy.x;
    float2 slope=abs(determinant)>1e-8 ?
        float2(dx.z*dy.y-dy.z*dx.y,dx.x*dy.z-dy.x*dx.z)/determinant : 0;
    return all((asuint(slope)&0x7f800000u)!=0x7f800000u) ? clamp(slope,-.002,.002) : 0;
}
float ShadowVisibility(float3 p,bool filtered,float2 near_slope,float2 far_slope) {
    float3 near=ShadowCoord(p,0);
    float edge=max(abs(near.x),abs(near.y));
    if(edge<.85 && near.z>0 && near.z<1) return ShadowCascade(near,0,filtered,near_slope);
    float far=ShadowCascade(ShadowCoord(p,1),1,filtered,far_slope);
    if(edge>=.98 || near.z<=0 || near.z>=1) return far;
    return lerp(ShadowCascade(near,0,filtered,near_slope),far,saturate((edge-.85)/.13));
}

// Average visibility over a march segment instead of switching a whole segment
// on/off at its midpoint. Bilinear weights remove shadow-texel stair steps.
float VolumeCascade(float3 p,float3 segment,uint cascade) {
    float3 coord=ShadowCoord(p,cascade);
    if(any(abs(coord.xy)>=.999) || coord.z<=0 || coord.z>=1) return 0;
    float2 texel=(coord.xy*float2(.5,-.5)+.5)*shadowconfig.y-.5;
    int2 base=int2(floor(texel));float2 fraction=frac(texel);
    float span=max(abs(dot(shadowrows[cascade*3+2].xyz,segment)),1e-7);
    float visibility=0;
    [unroll] for(int y=0;y<2;++y) [unroll] for(int x=0;x<2;++x) {
        float blocker=shadow_image.Load(int4(clamp(base+int2(x,y),0,int(shadowconfig.y)-1),cascade,0));
        float coverage=saturate((blocker-coord.z+.00008)/span+.5);
        float2 weight=lerp(1-fraction,fraction,float2(x,y));
        visibility+=coverage*weight.x*weight.y;
    }
    // Missing coverage is not evidence of an unobstructed sun ray.
    float coverage=cascade==1 ? 1-smoothstep(.85,.999,max(abs(coord.x),abs(coord.y))) : 1;
    return visibility*coverage;
}
float VolumeVisibility(float3 p,float3 segment) {

    float3 near=ShadowCoord(p,0);float edge=max(abs(near.x),abs(near.y));
    if(edge<.85 && near.z>0 && near.z<1) return VolumeCascade(p,segment,0);
    float far=VolumeCascade(p,segment,1);
    if(edge>=.98 || near.z<=0 || near.z>=1) return far;
    return lerp(VolumeCascade(p,segment,0),far,saturate((edge-.85)/.13));
}

float SceneDepth(int2 p) {
#ifdef MS
    return depth.Load(p, 0);
#else
    return depth.Load(int3(p, 0));
#endif
}
uint SceneMask(int2 p) {
#ifdef MS
    return stencil.Load(p, 0).g;
#else
    return stencil.Load(int3(p, 0)).g;
#endif
}
bool ScreenPoint(float3 p, out float2 pixel) {
    pixel = vp.xy + (((p.xy / max(p.z, .001) / proj.xy + proj.zw) * float2(.5,-.5) + .5) * vp.zw) + zp.zw;
    return p.z > .01 && all(pixel >= vp.xy) && all(pixel < vp.xy + vp.zw);
}
float SceneZ(int2 p) { return zp.x / (SceneDepth(p) - zp.y); }
float LocalVisibility(float3 position,float3 source) {
    float visibility=1;
    [unroll]for(uint tap=1;tap<=4;++tap) {
        float3 q=lerp(position,source,float(tap)/5);float2 at;
        if(!ScreenPoint(q,at))continue;
        float gap=q.z-SceneZ(int2(at));
        if(SceneDepth(int2(at))<fxsettings.z-1e-6 && gap>.06 && gap<.6)visibility=0;
    }
    return visibility;
}
float LocalCone(uint light,float3 position) {
    if(local_direction[light].w<0)return 1;
    float cosine=dot(normalize(position-local_position[light].xyz),local_direction[light].xyz);
    return pow(saturate((cosine-local_direction[light].w)/max(.001,local_shape[light].w-local_direction[light].w)),max(.01,local_color[light].w));
}
float4 screen_effects(float4 pos : SV_Position) : SV_Target {
    int2 pixel = int2(pos.xy);
    float4 original = scene_color.Load(int3(pixel,0));
    float3 receiver=View(pos.xy);
    receiver=all((asuint(receiver)&0x7f800000u)!=0x7f800000u)?receiver:float3(0,0,0);
    float2 near_slope=0,far_slope=0;
    if (fxstrength.x>0 && fxlight.w>0 && shadowconfig.x>0 && shadowtuning.x>0) {
        near_slope=ShadowReceiverSlope(receiver,0);
        far_slope=ShadowReceiverSlope(receiver,1);
    }
    uint mask = SceneMask(pixel);
    if ((mask & 0x20u) != 0) return original;
    bool surface = SceneDepth(pixel) < fxsettings.z - 1e-6 && (mask & 0x80u) == 0;
    float3 p = surface ? receiver : 0;
    float3 n = surface ? Normal(pos.xy,p) : 0;
    if (dot(n,p)>0) n=-n;
    surface = surface && all(isfinite(p)) && all(isfinite(n));
    float3 value = original.rgb;
    if (surface) {
        // The constant buffer holds eight lights. A statically bounded loop also compiles on legacy FXC.
        [unroll] for(uint light=0;light<8;++light) {
            if(light>=uint(local_settings.x)) break;
            float3 delta=local_position[light].xyz-p;
            float radius=local_position[light].w,distance2=dot(delta,delta);
            if(distance2>=radius*radius) continue;
            float distance=sqrt(max(distance2,.0001));
            float3 toward=delta/distance;
            float diffuse=saturate(dot(n,toward));
            if(diffuse<=0)continue;
            float visibility=LocalVisibility(p+n*.04,local_position[light].xyz);
            float falloff=saturate(1-distance2/(radius*radius));
            falloff=falloff*falloff/max(.01,local_shape[light].x+local_shape[light].y*distance+local_shape[light].z*distance2);
            value+=original.rgb*local_color[light].rgb*(local_settings.y*diffuse*falloff*visibility*LocalCone(light,p));
        }
        float3 origin=p+n*.025;
        // Short screen-space contact shadows. Off-screen occluders are unknown.
        if (fxstrength.x>0 && fxlight.w>0 && dot(n,fxlight.xyz)>0) {
            float blocked=shadowconfig.x>0 ? 1-ShadowVisibility(origin,true,near_slope,far_slope) : 0;
            if (shadowconfig.x==0) {
            [loop] for(uint i=1;i<=12;++i) {
                float3 q=origin+fxlight.xyz*(i*.18);
                float2 at;
                if(!ScreenPoint(q,at)) break;
                float z=SceneZ(int2(at));
                float gap=q.z-z;
                if(SceneDepth(int2(at))<fxsettings.z-1e-6 && gap>.025 && gap<.18) {blocked=1;break;}
            }
            }
            value *= 1-blocked*.35*fxstrength.x*fxcolor.rgb;
        }
        // Small, deterministic diffuse color bounce, filtered by receiver depth.
        if (fxstrength.z>0) {
        float3 bounce=0; float weight=0;
        [loop] for(uint i=0;i<uint(effectquality.z);++i) {
            float2 direction=(i&1u) ? bouncedirections[i/2].zw : bouncedirections[i/2].xy;
            int2 at=clamp(pixel+int2(direction*(14*effectquality.w/3)),int2(vp.xy),int2(vp.xy+vp.zw)-1);
            if ((SceneMask(at)&0xa0u)!=0 || SceneDepth(at)>=fxsettings.z-1e-6) continue;
            float3 q=View(float2(at)); float3 delta=q-p;
            float d=length(delta);
            float w=saturate(1-d/effectquality.w)*saturate(dot(n,delta/max(d,.001))+.2);
            bounce+=scene_color.Load(int3(at,0)).rgb*w;weight+=w;
        }
        value += original.rgb*bounce/max(1,weight)*(.08*fxstrength.z);
        }
        // Restrict SSR to environment-mapped materials; diffuse ground stays dry.
        if (fxstrength.y>0 && (mask&0x40u)!=0) {
            float3 direction=reflect(normalize(p),n);
            [loop] for(uint i=1;i<=uint(effectquality.x);++i) {
                float t=i*effectquality.y/effectquality.x; float3 q=origin+direction*t;float2 at;
                if(!ScreenPoint(q,at)) break;
                float gap=q.z-SceneZ(int2(at));
                if(SceneDepth(int2(at))<fxsettings.z-1e-6 && gap>.02 && gap<.25 && (SceneMask(int2(at))&0x20u)==0) {
                    float2 uv=(at-vp.xy)/vp.zw;
                    float fade=saturate(min(min(uv.x,uv.y),min(1-uv.x,1-uv.y))*12)*saturate(1-t/effectquality.y);
                    float fresnel=.08+.22*pow(1-saturate(dot(-normalize(p),n)),5);
                    value=lerp(value,scene_color.Load(int3(int2(at),0)).rgb,fade*fresnel*fxstrength.y);
                    break;
                }
            }
        }
    }
    if (fxstrength.w>0 && fxlight.w>0 && shadowconfig.x>0) {
        float2 ndc=(pos.xy-vp.xy-zp.zw)/vp.zw*float2(2,-2)+float2(-1,1);
        float3 direction=normalize(float3((ndc-proj.zw)*proj.xy,1));
        float distance=SceneDepth(pixel)<fxsettings.z-1e-6 ? min(max(SceneZ(pixel),0)/max(direction.z,.001),shadowtuning.z) : shadowtuning.z;
        float step=distance/shadowtuning.y;
        float attenuation=exp(-shadowconfig.z*step),transmittance=1,scatter=0;
        [loop] for(uint i=0;i<uint(shadowtuning.y);++i) {
            float3 sample=direction*((i+.5)*step);
            scatter+=transmittance*(1-attenuation)*VolumeVisibility(sample,direction*step);
            transmittance*=attenuation;
        }
        float cosine=dot(direction,fxlight.xyz),g=.4;
        float phase=(1-g*g)/pow(max(.05,1+g*g-2*g*cosine),1.5);
        value+=fxcolor.rgb*(scatter*phase*shadowconfig.w*fxstrength.w);
    }
    // Depth-masked radial shafts follow the map's celestial direction. This is
    // a screen-space approximation, not world-space shadow-map volumetrics.
    if(fxstrength.w>0 && fxlight.w>0 && shadowconfig.x==0 && fxlight.z>.05) {
        float2 sunpixel; ScreenPoint(fxlight.xyz*1000,sunpixel);
        float2 delta=(sunpixel-pos.xy)/20;
        float shafts=0;
        [loop] for(uint i=1;i<=16;++i) {
            float2 at=pos.xy+delta*i;
            if(any(at<vp.xy)||any(at>=vp.xy+vp.zw)) continue;
            float sky=SceneDepth(int2(at))>=fxsettings.z-1e-6 ? 1:0;
            shafts+=sky*(1-float(i)/20);
        }
        float3 view=normalize(float3((((pos.xy-vp.xy)/vp.zw*float2(2,-2)+float2(-1,1))-proj.zw)*proj.xy,1));
        float facing=pow(saturate(dot(view,fxlight.xyz)),8);
        float distance=surface?min(length(p),80):80;
        value+=fxcolor.rgb*(shafts/16)*facing*(1-exp(-distance*.018))*fxcolor.w*fxstrength.w;
    }
    float grey=dot(value,float3(.2126,.7152,.0722));
    value=lerp(grey.xxx,value,fxsettings.x);
    return float4(all(isfinite(value))?max(value,0):original.rgb,original.a);
}
)";
