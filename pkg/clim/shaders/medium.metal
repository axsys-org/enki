#include <metal_stdlib>
using namespace metal;
#include "hb_gpu_vertex.msl.inc"
#include "hb_gpu_fragment.msl.inc"
// All colors and output use premultiplied linear RGBA.
struct Item {
  float4 affine0, affine1;
  float4 bounds, color;
  uint location, mode, width, height;
};
struct Clip { float4 inverse0, inverse1, bounds; };
struct Root {
  const device uchar* base;
  uint atlas_offset, clip_count;
  uint4 reserved;
  float2 viewport, pad;
};
struct Scope { float4 affine0, affine1; uint clip_count; uint pad0, pad1, pad2; };
struct Varyings {
  float4 position [[position]];
  float2 uv;
  uint primitive_offset [[flat]];
  uint scope_offset [[flat]];
};
vertex Varyings medium_vertex(uint vid [[vertex_id]], uint instance [[instance_id]],
                              constant Root& root [[buffer(0)]]) {
  const bool scoped = root.reserved.y != 0;
  const uint2 entry = scoped
      ? reinterpret_cast<const device uint2*>(root.base + 48)[instance] : uint2(0);
  const uint offset = scoped ? entry.x : (root.reserved.x
      ? reinterpret_cast<const device uint*>(root.base + 48)[instance] : 0);
  const device uchar* base = root.base + offset;
  Item item = *reinterpret_cast<const device Item*>(base + 48);
  if (scoped) {
    const Scope scope = *reinterpret_cast<const device Scope*>(root.base + entry.y);
    float3 x = item.affine0.xyz, y = item.affine1.xyz;
    item.affine0.xyz = scope.affine0.x * x + scope.affine0.y * y
                      + float3(0, 0, scope.affine0.z);
    item.affine1.xyz = scope.affine1.x * x + scope.affine1.y * y
                      + float3(0, 0, scope.affine1.z);
  }
  const uint corners[6] = {0, 1, 2, 2, 1, 3};
  uint corner = corners[vid % 6];
  float2 uv = mix(item.bounds.xy, item.bounds.zw,
                 float2(float(corner & 1), float(corner >> 1)));
  float2 local = item.mode == 0 ? float2(uv.x, -uv.y) : uv;
  float2 pos = float2(dot(item.affine0.xyz, float3(local, 1)),
                      dot(item.affine1.xyz, float3(local, 1)));
  if (item.mode == 0) {
    float a = item.affine0.x, c = -item.affine0.y;
    float b = item.affine1.x, d = -item.affine1.y;
    float det = a*d-b*c;
    float4 inverse = float4(d, -c, -b, a) / det;
    // Grow in device coordinates and map the same displacement into the
    // coverage coordinates. This also works for reflection and shear.
    float2 center = float2(dot(item.affine0.xyz, float3((item.bounds.x+item.bounds.z)*.5,
                                                       -(item.bounds.y+item.bounds.w)*.5,1)),
                           dot(item.affine1.xyz, float3((item.bounds.x+item.bounds.z)*.5,
                                                       -(item.bounds.y+item.bounds.w)*.5,1)));
    float2 delta = sign(pos-center);
    pos += delta;
    uv += float2(dot(inverse.xy,delta),dot(inverse.zw,delta));
  }
  Varyings out;
  out.position = float4(pos * 2 / root.viewport - 1, 0, 1);
  out.uv = uv;
  out.primitive_offset = offset;
  out.scope_offset = scoped ? entry.y : 0;
  return out;
}
float4 image_pixel(const device short4* atlas, int2 p, uint width, uint height) {
  p = clamp(p,int2(0),int2(width-1,height-1));
  uint rgba = reinterpret_cast<const device uint*>(atlas)[p.y*width+p.x];
  return float4(rgba&255,(rgba>>8)&255,(rgba>>16)&255,(rgba>>24)&255)/255.0;
}
fragment float4 medium_fragment(Varyings in [[stage_in]], constant Root& root [[buffer(0)]]) {
  const device uchar* base = root.base + in.primitive_offset;
  uint2 info = *reinterpret_cast<const device uint2*>(base + 8);
  const uint atlas_offset = info.x, clip_count = info.y;
  for (uint i=0; i<clip_count; ++i) {
    Clip clip = reinterpret_cast<const device Clip*>(base + 128)[i];
    float2 p = float2(dot(clip.inverse0.xyz,float3(in.position.xy,1)),
                      dot(clip.inverse1.xyz,float3(in.position.xy,1)));
    if (any(p < clip.bounds.xy) || any(p >= clip.bounds.zw)) discard_fragment();
  }
  if (in.scope_offset) {
    const device uchar* scope_base = root.base + in.scope_offset;
    const Scope scope = *reinterpret_cast<const device Scope*>(scope_base);
    for (uint i = 0; i < scope.clip_count; ++i) {
      Clip clip = reinterpret_cast<const device Clip*>(scope_base + 48)[i];
      float2 p = float2(dot(clip.inverse0.xyz, float3(in.position.xy, 1)),
                        dot(clip.inverse1.xyz, float3(in.position.xy, 1)));
      if (any(p < clip.bounds.xy) || any(p >= clip.bounds.zw)) discard_fragment();
    }
  }
  Item item = *reinterpret_cast<const device Item*>(base + 48);
  // Mode 3 is an isolated layer copied into GPU-only storage. Its pointer is
  // relocated with the frame arena; it never travels through PLAN/CPU pixels.
  const device short4* atlas = item.mode == 3
      ? *reinterpret_cast<const device short4* const device*>(base + 16)
      : reinterpret_cast<const device short4*>(base + atlas_offset);
  if (item.mode == 0) {
    float alpha = item.color.a * hb_gpu_draw(in.uv, item.location, reinterpret_cast<const device short4*>(base + atlas_offset));
    return float4(item.color.rgb * alpha, alpha);
  }
  float2 uv = (in.uv-item.bounds.xy)/(item.bounds.zw-item.bounds.xy);
  if (item.mode == 2) {
    float2 p = uv*float2(item.width,item.height)-.5;
    int2 texel=int2(floor(p)); float2 weight=fract(p);
    float4 a=image_pixel(reinterpret_cast<const device short4*>(base + atlas_offset),texel,item.width,item.height);
    float4 b=image_pixel(reinterpret_cast<const device short4*>(base + atlas_offset),texel+int2(1,0),item.width,item.height);
    float4 c=image_pixel(reinterpret_cast<const device short4*>(base + atlas_offset),texel+int2(0,1),item.width,item.height);
    float4 d=image_pixel(reinterpret_cast<const device short4*>(base + atlas_offset),texel+int2(1,1),item.width,item.height);
    return mix(mix(a,b,weight.x),mix(c,d,weight.x),weight.y)*item.color.a;
  }
  return image_pixel(atlas,int2(uv*float2(item.width,item.height)),item.width,item.height)*item.color.a;
}
