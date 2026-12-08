// colour: shrink scale j on the pyramid. mode 0 writes the pilot, 1 the change, 2 the finest value
// and the shadow brightness correction in w
#include "fddm_dn.glsl"
layout(local_size_x = FDDM_RTX, local_size_y = FDDM_RTY, local_size_z = 1) in;
layout(push_constant, std140) uniform push_t { int j; int crs; int mode; } push;
layout(set = 1, binding = 0) uniform sampler2D img_c0;
layout(set = 1, binding = 1) uniform sampler2D img_c1;
layout(set = 1, binding = 2) uniform sampler2D img_coarse;
layout(set = 1, binding = 3) uniform sampler2D img_pilot;
layout(set = 1, binding = 4) uniform writeonly restrict image2D img_out;
layout(set = 1, binding = 5) uniform sampler2D img_tab;

#define R  FDDM_DNRH
#define TX FDDM_RTX
#define TY FDDM_RTY
#define AX (TX + 2*R)
#define AY (TY + 2*R)
shared vec4 sD[AX*AY]; // signal energy (L, S, D), and the plain luminance detail squared
shared vec4 sH[AY*TX];

void main()
{
  const ivec2 size = textureSize(img_c1, 0);
  const ivec2 O = ivec2(gl_WorkGroupID.xy) * ivec2(TX, TY) - R;
  const int tid = int(gl_LocalInvocationIndex);
  const bool pilot = push.mode != 0;
  for(int i = tid; i < AX*AY; i += TX*TY)
  {
    const ivec2 q = dn_mirror(O + ivec2(i % AX, i / AX), size);
    const vec3 d = texelFetch(img_c0, q, 0).rgb - texelFetch(img_c1, q, 0).rgb;
    const vec3 e = pilot ? texelFetch(img_pilot, q, 0).xyz : d;
    sD[i] = vec4(e * e, d.x * d.x);
  }
  const bool up = push.mode != 0 && push.crs != 0 && textureSize(img_coarse, 0) != size;
  ivec2 cb = ivec2(0);
  if(up) cb = dn_coarse_load(img_coarse, O + R, 0.0, tid);
  barrier();
  for(int i = tid; i < AY*TX; i += TX*TY)
  {
    const int r = i / TX, x = i % TX;
    vec4 acc = vec4(0.0);
    [[unroll]] for(int t = 0; t <= 2*R; t++) acc += sD[r*AX + x + t];
    sH[i] = acc;
  }
  barrier();

  const ivec2 l = ivec2(gl_LocalInvocationID.xy);
  const ivec2 p = O + R + l;
  if(any(greaterThanEqual(p, size))) return;
  vec4 m2 = vec4(0.0);
  [[unroll]] for(int t = 0; t <= 2*R; t++) m2 += sH[(l.y + t)*TX + l.x];
  m2 /= float((2*R+1)*(2*R+1));

  const vec3 c0 = texelFetch(img_c0, p, 0).rgb, c1 = texelFetch(img_c1, p, 0).rgb;
  const vec3 d = c0 - c1;
  const int j = push.j;
  const float Lc = max(c1.x, 1e-4);
  const vec3 vc = dn_var(c1);
  const float n2L = dot(dn_nl(img_tab, j), vc);
  const float g0L = dn_gainl(m2.w, n2L, false);
  const float gL = pilot ? dn_gainl(m2.x, n2L, true) : g0L;
  const float yd = g0L * d.x / Lc, ny = n2L / (Lc*Lc);
  const float keep = exp(-yd*yd / max(DN_PROTECT * ny, 1e-20));
  vec2 g;
  [[unroll]] for(int c = 0; c < 2; c++)
  {
    const float n2 = dn_ncol(img_tab, j, c == 1, vc, c1);
    const float s2 = pilot ? m2[c+1] : max(m2[c+1] - n2, 0.0);
    const float lC = pilot ? DN_LAMBDA_C2 : DN_LAMBDA_C;
    const float gc = s2 / max(s2 + lC*lC * n2, 1e-20);
    g[c] = 1.0 - (1.0 - gc) * (1.0 - DN_PROTECT_MAX * (1.0 - keep));
  }
  if(push.mode == 0) { imageStore(img_out, p, vec4(vec3(gL, g) * d, 1)); return; }
  vec3 crs = vec3(0.0); // change from the coarser scale, on this grid or upsampled
  if(push.crs != 0) crs = up ? dn_coarse_tile(cb, p, 0.0).rgb : texelFetch(img_coarse, p, 0).rgb;
  vec3 dc = (vec3(gL, g) - 1.0) * d + crs;
  float dl = 0.0; // shadow correction on the finest scale: colour here, brightness in w
  if(push.mode == 2) { dc += c0; const vec3 u = dn_unclip(dc); dc.yz += u.yz; dl = u.x; dc.x = crs.x; }
  imageStore(img_out, p, vec4(dc, dl));
}
