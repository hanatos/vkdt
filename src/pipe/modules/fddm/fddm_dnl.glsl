// luminance: shrink scale 0 (L - n0) and scale 1 (n0 - n1) using the pilots' gains, and write the
// output
#include "fddm_dn.glsl"
layout(local_size_x = FDDM_RTX, local_size_y = FDDM_RTY, local_size_z = 1) in;
layout(set = 1, binding = 0) uniform sampler2D img_lum;
layout(set = 1, binding = 1) uniform sampler2D img_n0;
layout(set = 1, binding = 2) uniform sampler2D img_n1;
layout(set = 1, binding = 3) uniform sampler2D img_half;
layout(set = 1, binding = 4) uniform sampler2D img_col;
layout(set = 1, binding = 5) uniform sampler2D img_coarse;
layout(set = 1, binding = 6) uniform writeonly restrict image2D img_out;
layout(set = 1, binding = 7) uniform sampler2D img_tab;
layout(set = 1, binding = 8) uniform sampler2D img_flag;
layout(set = 1, binding = 9) uniform sampler2D img_lump;
layout(set = 1, binding = 10) uniform sampler2D img_colp;

#define R  FDDM_DNR
#define TX FDDM_RTX
#define TY FDDM_RTY
#define PX (TX + 2*R) // the pilots, plus the output's window
#define PY (TY + 2*R)
#define AX (PX + 2*R) // the details, plus the pilots' window
#define AY (PY + 2*R)
shared vec2 sD[AX*AY]; // squared details of scale 0 and 1, later squared pilots
shared vec2 sH[AY*PX];

// sum sD over 2R+1 in x, for ny rows of width nx
void box_rows(int nx, int ny, int stride, int tid)
{
  for(int i = tid; i < ny*nx; i += TX*TY)
  {
    const int r = i / nx, x = i % nx;
    vec2 acc = vec2(0.0);
    [[unroll]] for(int t = 0; t <= 2*R; t++) acc += sD[r*stride + x + t];
    sH[i] = acc;
  }
}

// L's noise at scale 0 per phase and at scale 1, and the half resolution colour under the tile
#define HX ((TX + 2*R)/2 + 2)
#define HY ((TY + 2*R)/2 + 2)
shared vec3 sNL[37]; // L's noise times wb
shared float sNA[37]; // the share that comes from the photosites' noise floor
shared vec2 sHC[HX*HY];
ivec2 noise_load(ivec2 O, int tid)
{
  if(tid < 37)
  {
    const vec3 nl = tid < 36 ? dn_nl0(img_tab, ivec2(tid % 6, tid / 6)) : dn_nl1(img_tab);
    sNL[tid] = nl * params.wb.rgb;
    sNA[tid] = params.noise.x * dot(nl, params.wb.rgb * params.wb.rgb);
  }
  const ivec2 sz = textureSize(img_half, 0), h0 = ivec2(floor(vec2(O - R) * 0.5));
  for(int i = tid; i < HX*HY; i += TX*TY)
    sHC[i] = texelFetch(img_half, clamp(h0 + ivec2(i % HX, i / HX), ivec2(0), sz - 1), 0).yz;
  return h0;
}

// noise of the scale 0 and 1 details at q, from n0 and n1 there
vec2 noise_at(ivec2 h0, ivec2 q, float n0, float n1)
{
  // pilots far past the image edge mirror back outside this block. they aren't used, but mustn't
  // read past it
  const ivec2 h = clamp(q/2 - h0, ivec2(0), ivec2(HX - 1, HY - 1));
  const vec2 sd = sHC[h.y*HX + h.x];
  const int ph = mod6(q.y)*6 + mod6(q.x);
  // dn_var with the read noise part precomputed
  if(params.noise.x >= 0.0 && params.noise.y >= 0.0)
    return vec2(sNA[ph], sNA[36]) + params.noise.y *
           vec2(dot(sNL[ph], max(dn_levels(n0, sd), vec3(0.0))), dot(sNL[36], max(dn_levels(n1, sd), vec3(0.0))));
  return vec2(dot(sNL[ph] / params.wb.rgb, dn_var(vec3(n0, sd))), dot(sNL[36] / params.wb.rgb, dn_var(vec3(n1, sd))));
}

vec2 gains(vec2 m2, vec2 n2, bool pilot)
{
  return vec2(dn_gainl(m2.x, n2.x, pilot), dn_gainl(m2.y, n2.y, pilot));
}

void main()
{
  const ivec2 size = textureSize(img_n1, 0);
  const ivec2 O = ivec2(gl_WorkGroupID.xy) * ivec2(TX, TY);
  const int tid = int(gl_LocalInvocationIndex);
  for(int i = tid; i < AX*AY; i += TX*TY)
  {
    const ivec2 q = dn_mirror(O - 2*R + ivec2(i % AX, i / AX), size);
    const float n0 = texelFetch(img_n0, q, 0).x;
    const vec2 d = vec2(FDDM_PATCHED(img_flag, img_lum, img_lump, q).x - n0, n0 - texelFetch(img_n1, q, 0).x);
    sD[i] = d * d;
  }
  const ivec2 cb = dn_coarse_load(img_coarse, O, 0.5, tid);
  const ivec2 h0 = noise_load(O, tid);
  barrier();
  box_rows(PX, AY, AX, tid);
  barrier();
  for(int i = tid; i < PX*PY; i += TX*TY)
  {
    const ivec2 a = ivec2(i % PX, i / PX);
    vec2 m2 = vec2(0.0);
    [[unroll]] for(int t = 0; t <= 2*R; t++) m2 += sH[(a.y + t)*PX + a.x];
    m2 /= float((2*R+1)*(2*R+1));
    const ivec2 q = dn_mirror(O - R + a, size);
    const float n0 = texelFetch(img_n0, q, 0).x, n1 = texelFetch(img_n1, q, 0).x;
    const vec2 d = vec2(FDDM_PATCHED(img_flag, img_lum, img_lump, q).x - n0, n0 - n1);
    const vec2 g = gains(m2, noise_at(h0, q, n0, n1), false) * d;
    sD[i] = g * g;
  }
  barrier();
  box_rows(TX, PY, PX, tid);
  barrier();

  const ivec2 l = ivec2(gl_LocalInvocationID.xy);
  const ivec2 p = O + l;
  if(any(greaterThanEqual(p, size))) return;
  vec2 m2 = vec2(0.0);
  [[unroll]] for(int t = 0; t <= 2*R; t++) m2 += sH[(l.y + t)*TX + l.x];
  m2 /= float((2*R+1)*(2*R+1));

  const float L  = FDDM_PATCHED(img_flag, img_lum, img_lump, p).x;
  const float n0 = texelFetch(img_n0, p, 0).x, n1 = texelFetch(img_n1, p, 0).x;
  const vec2 gd = gains(m2, noise_at(h0, p, n0, n1), true) * vec2(L - n0, n0 - n1);
  const vec4 crs = dn_coarse_tile(cb, p, 0.5);
  // the shadow brightness correction follows the denoising blend
  const float Lo = max(mix(L, gd.x + gd.y + n1 + crs.x + crs.w, params.dn.x), 0.0);
  const vec2 sd = mix(FDDM_PATCHED(img_flag, img_col, img_colp, p).xy, crs.yz, params.dn.y);
  imageStore(img_out, p, vec4(Lo * dn_ratios(sd) / params.wb.rgb, 1));
}
