#pragma once
// Renderer-owned shaders, ported line by line from the Metal nativeShaders
// library. All passes run with a negative-height viewport, so clip space has
// Metal's orientation (+y up, z in [0,1]) and the math below is unchanged.
// Descriptor set 0 for every native pipeline:
//   binding 0, 1: combined image samplers (fragment); binding 2: gamma ramp SSBO.
// Push constants (64 bytes, vertex+fragment) replace setVertexBytes/
// setFragmentBytes at buffer index 0.
namespace DarkRecomp::Vulkan::NativeGlsl {
inline constexpr char simpleVertex[] = R"GLSL(#version 450
layout(location=0) in vec3 position;
layout(location=1) in vec2 uvIn;
layout(location=2) in vec4 colorIn;
layout(push_constant) uniform Projection {vec4 projection[4];};
layout(location=0) out vec2 uv;
layout(location=1) out vec4 color;
void main() {
    vec4 p=vec4(position,1);
    gl_Position=p.x*projection[0]+p.y*projection[1]+p.z*projection[2]+p.w*projection[3];
    uv=uvIn;color=colorIn;
}
)GLSL";
inline constexpr char alphaFragment[] = R"GLSL(#version 450
layout(set=0,binding=0) uniform sampler2D image;
layout(location=0) in vec2 uv;
layout(location=1) in vec4 color;
layout(location=0) out vec4 result;
void main() {result=vec4(color.rgb,color.a*texture(image,uv).r);}
)GLSL";
inline constexpr char colorFragment[] = R"GLSL(#version 450
layout(set=0,binding=0) uniform sampler2D image;
layout(location=0) in vec2 uv;
layout(location=1) in vec4 color;
layout(location=0) out vec4 result;
void main() {result=texture(image,uv)*color;}
)GLSL";
inline constexpr char videoFragment[] = R"GLSL(#version 450
layout(set=0,binding=0) uniform sampler2D yImage;
layout(set=0,binding=1) uniform sampler2D uvImage;
layout(location=0) in vec2 uv;
layout(location=1) in vec4 color;
layout(location=0) out vec4 result;
void main() {
    float y=texture(yImage,uv).r;vec2 c=texture(uvImage,uv).gr-0.5;
    vec3 rgb=vec3(y*1.164-0.07303529411764706);
    rgb+=vec3(1.596*c.y,-0.391*c.x-0.813*c.y,2.018*c.x);
    result=vec4(clamp(rgb*color.rgb,0.0,1.0),0);
}
)GLSL";
inline constexpr char screenVertex[] = R"GLSL(#version 450
layout(location=0) out vec2 uv;
void main() {
    uint id=uint(gl_VertexIndex);
    uv=vec2((id<<1)&2u,id&2u);
    gl_Position=vec4(uv*vec2(2,-2)+vec2(-1,1),0,1);
}
)GLSL";
// Transfer {float4 region; float4 originScale;}
inline constexpr char transferColor[] = R"GLSL(#version 450
layout(set=0,binding=0) uniform sampler2D source;
layout(push_constant) uniform Transfer {vec4 region;vec4 originScale;};
layout(location=0) out vec4 result;
void main() {result=texelFetch(source,ivec2(uvec2(gl_FragCoord.xy-originScale.xy+region.xy)),0)*originScale.z;}
)GLSL";
// The depth aspect view samples as a float red channel, as Metal depth2d.
inline constexpr char transferDepth[] = R"GLSL(#version 450
layout(set=0,binding=0) uniform sampler2D source;
layout(push_constant) uniform Transfer {vec4 region;vec4 originScale;};
layout(location=0) out vec4 result;
void main() {result=vec4(texelFetch(source,ivec2(uvec2(gl_FragCoord.xy-originScale.xy+region.xy)),0).r*originScale.z);}
)GLSL";
// Fragment stage for a depth-only draw inside a color pass (writes masked off).
inline constexpr char maskedColor[] = R"GLSL(#version 450
layout(location=0) out vec4 result;
void main() {result=vec4(1);}
)GLSL";
// Same, with the depth written by the shader: the driver must then run every
// fragment through the full depth/stencil test, never a coarse early reject.
inline constexpr char maskedColorDepth[] = R"GLSL(#version 450
layout(location=0) out vec4 result;
void main() {result=vec4(1);gl_FragDepth=gl_FragCoord.z;}
)GLSL";
inline constexpr char logicalBloomFragment[] = R"GLSL(#version 450
layout(set=0,binding=0) uniform sampler2D source;
layout(push_constant) uniform Control {uvec4 control;};
layout(location=0) out vec4 result;
void main() {
    uint scale=control.x;uvec2 base=uvec2(gl_FragCoord.xy)*scale;vec4 total=vec4(0);
    for(uint y=0u;y<scale;++y)for(uint x=0u;x<scale;++x)total+=texelFetch(source,ivec2(base+uvec2(x,y)),0);
    result=total/float(scale*scale);
}
)GLSL";
// Clear {float4 color; float4 depth;}
inline constexpr char clearVertex[] = R"GLSL(#version 450
layout(push_constant) uniform Clear {vec4 color;vec4 depth;};
void main() {
    int id=gl_VertexIndex;
    gl_Position=vec4(id==2?3.0:-1.0,id==1?3.0:-1.0,depth.x,1);
}
)GLSL";
inline constexpr char clearFragment[] = R"GLSL(#version 450
layout(push_constant) uniform Clear {vec4 color;vec4 depth;};
layout(location=0) out vec4 result;
void main() {result=color;}
)GLSL";
// Display {uint gamma; uint piecewise; float gain; uint padding;}, ramp uint2[768].
#define DARK_VULKAN_GAMMA_CHANNEL R"GLSL(
layout(push_constant) uniform Display {uint gamma;uint piecewise;float gain;uint padding;};
layout(std430,set=0,binding=2) readonly buffer Ramp {uvec2 ramp[];};
float gammaChannel(float value,uint channel,bool pw) {
    uint q=uint(clamp(value,0.0,1.0)*(pw?1023.0:255.0)+0.5);
    uvec2 r=ramp[(pw?q>>3:q)*3u+channel];
    return clamp((float(r.x)+(pw?float((q&7u)*r.y)/8.0:0.0))/(64.0*1023.0),0.0,1.0);
}
)GLSL"
inline constexpr char displayFragment[] = R"GLSL(#version 450
layout(set=0,binding=0) uniform sampler2D source;
layout(location=0) in vec2 uv;
layout(location=0) out vec4 result;
)GLSL" DARK_VULKAN_GAMMA_CHANNEL R"GLSL(
void main() {
    vec4 c=texture(source,uv);
    if(gamma!=0u)c.rgb=vec3(gammaChannel(c.r,0u,piecewise!=0u),gammaChannel(c.g,1u,piecewise!=0u),gammaChannel(c.b,2u,piecewise!=0u));
    result=vec4(clamp(c.rgb*gain,0.0,1.0),1);
}
)GLSL";
inline constexpr char displayTexelFragment[] = R"GLSL(#version 450
layout(set=0,binding=0) uniform sampler2D source;
layout(location=0) out vec4 result;
)GLSL" DARK_VULKAN_GAMMA_CHANNEL R"GLSL(
void main() {
    vec4 c=texelFetch(source,ivec2(uvec2(gl_FragCoord.xy)),0);
    if(gamma!=0u)c.rgb=vec3(gammaChannel(c.r,0u,piecewise!=0u),gammaChannel(c.g,1u,piecewise!=0u),gammaChannel(c.b,2u,piecewise!=0u));
    result=vec4(clamp(c.rgb*gain,0.0,1.0),1);
}
)GLSL";
#undef DARK_VULKAN_GAMMA_CHANNEL
inline constexpr char fxaaFragment[] = R"GLSL(#version 450
layout(set=0,binding=0) uniform sampler2D source;
layout(push_constant) uniform Display {uint gamma;uint piecewise;float gain;uint padding;};
layout(location=0) in vec2 uv;
layout(location=0) out vec4 result;
void main() {
    vec2 texel=1.0/vec2(textureSize(source,0));
    vec4 center=texture(source,uv);
    vec3 nw=texture(source,uv+texel*vec2(-1,-1)).rgb;
    vec3 ne=texture(source,uv+texel*vec2(1,-1)).rgb;
    vec3 sw=texture(source,uv+texel*vec2(-1,1)).rgb;
    vec3 se=texture(source,uv+texel*vec2(1,1)).rgb;
    const vec3 luma=vec3(0.299,0.587,0.114);
    float m=dot(center.rgb,luma),a=dot(nw,luma),b=dot(ne,luma),c=dot(sw,luma),e=dot(se,luma);
    float low=min(m,min(min(a,b),min(c,e))),high=max(m,max(max(a,b),max(c,e)));
    if(high-low<max(1.0/32.0,high/8.0)){result=vec4(clamp(center.rgb*gain,0.0,1.0),1);return;}
    vec2 direction=vec2((c+e)-(a+b),(a+c)-(b+e));
    float reduction=max((a+b+c+e)/32.0,1.0/128.0);
    direction=clamp(direction/(min(abs(direction.x),abs(direction.y))+reduction),-8.0,8.0)*texel;
    vec3 inner=0.5*(texture(source,uv-direction/6.0).rgb+texture(source,uv+direction/6.0).rgb);
    vec3 outer=inner*0.5+0.25*(texture(source,uv-direction*0.5).rgb+texture(source,uv+direction*0.5).rgb);
    float value=dot(outer,luma);result=vec4(clamp((value<low||value>high?inner:outer)*gain,0.0,1.0),1);
}
)GLSL";
} // namespace DarkRecomp::Vulkan::NativeGlsl
