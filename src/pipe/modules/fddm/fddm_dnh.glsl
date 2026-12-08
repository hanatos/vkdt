// luminance: n0 is L blurred with b3, n1 is n0 blurred edge-avoiding with step 2
#include "fddm_dn.glsl"
layout(local_size_x = FDDM_RTX, local_size_y = FDDM_RTY, local_size_z = 1) in;
layout(set = 1, binding = 0) uniform sampler2D img_in;
layout(set = 1, binding = 1) uniform sampler2D img_half;
layout(set = 1, binding = 2) uniform writeonly restrict image2D img_n0;
layout(set = 1, binding = 3) uniform writeonly restrict image2D img_n1;
layout(set = 1, binding = 4) uniform sampler2D img_tab;
layout(set = 1, binding = 5) uniform sampler2D img_flag;
layout(set = 1, binding = 6) uniform sampler2D img_lump;

#define TX FDDM_RTX
#define TY FDDM_RTY
#define NX (TX + 8) // n0, plus n1's window
#define NY (TY + 8)
#define LX (NX + 4) // L, plus n0's window
#define LY (NY + 4)
shared float sL[LY*LX];
shared float sH[LY*NX];
shared float sN[NY*NX];

void main()
{
  const ivec2 size = textureSize(img_in, 0);
  const ivec2 O = ivec2(gl_WorkGroupID.xy) * ivec2(TX, TY);
  const int tid = int(gl_LocalInvocationIndex);
  for(int i = tid; i < LX*LY; i += TX*TY)
  {
    const ivec2 q = dn_mirror(O - 6 + ivec2(i % LX, i / LX), size);
    sL[i] = FDDM_PATCHED(img_flag, img_in, img_lump, q).x;
  }
  barrier();
  for(int i = tid; i < LY*NX; i += TX*TY)
  {
    const int r = i / NX, x = i % NX;
    float acc = 0.0;
    [[unroll]] for(int t = 0; t < 5; t++) acc += B3[t] * sL[r*LX + x + t];
    sH[i] = acc;
  }
  barrier();
  for(int i = tid; i < NX*NY; i += TX*TY)
  {
    const int r = i / NX, x = i % NX;
    float acc = 0.0;
    [[unroll]] for(int t = 0; t < 5; t++) acc += B3[t] * sH[(r + t)*NX + x];
    sN[i] = acc;
  }
  barrier();

  const ivec2 l = ivec2(gl_LocalInvocationID.xy);
  const ivec2 p = O + l;
  if(any(greaterThanEqual(p, size))) return;
  const float c = sN[(l.y + 4)*NX + l.x + 4];
  const float e = dn_edge(dn_nl1(img_tab), vec3(c, dn_halfcol(img_half, p)));
  const float k = 0.5 * 1.442695 / (e * e);
  float acc = 0.0, wsum = 0.0;
  [[unroll]] for(int ky = -2; ky <= 2; ky++) [[unroll]] for(int kx = -2; kx <= 2; kx++)
  {
    const float v = sN[(l.y + 4 + 2*ky)*NX + l.x + 4 + 2*kx];
    const float wt = B3[kx + 2] * B3[ky + 2] * exp2(-k * (v - c) * (v - c));
    acc += wt * v; wsum += wt;
  }
  imageStore(img_n0, p, vec4(c));
  imageStore(img_n1, p, vec4(acc / wsum));
}
