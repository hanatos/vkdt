// denoising: edge-avoiding a-trous blur, scale j > 0
#include "fddm_dn.glsl"
layout(local_size_x = DT_LOCAL_SIZE_X, local_size_y = DT_LOCAL_SIZE_Y, local_size_z = 1) in;
layout(push_constant, std140) uniform push_t { int step; int j; int halve; } push;
layout(set = 1, binding = 0) uniform sampler2D img_in;
layout(set = 1, binding = 1) uniform writeonly restrict image2D img_out;
layout(set = 1, binding = 2) uniform writeonly restrict image2D img_half;
layout(set = 1, binding = 3) uniform sampler2D img_tab;
// the colour edge, as the factor in the exponent of its gaussian weight
float dn_kc(float n2) { return 0.5 * 1.442695 / max(DN_EDGE_C*DN_EDGE_C * n2, 1e-12); }

void main()
{
  const ivec2 p = ivec2(gl_GlobalInvocationID);
  const ivec2 size = imageSize(img_out);
  if(any(greaterThanEqual(p, size))) return;
  const vec3 c = texelFetch(img_in, p, 0).rgb;
  const float e = dn_edge(dn_nl(img_tab, push.j), c);
  const float k = 0.5 * 1.442695 / (e * e);
  const vec3 vc = dn_var(c);
  const float kS = dn_kc(dn_ncol(img_tab, push.j, false, vc, c));
  const float kD = dn_kc(dn_ncol(img_tab, push.j, true,  vc, c));
  // ratio of means: a mean of ratios goes grey at low signal
  const float Lf = lum_floor();
  vec3 acc = vec3(0.0);
  float wsum = 0.0;
  [[unroll]] for(int ky = -2; ky <= 2; ky++) [[unroll]] for(int kx = -2; kx <= 2; kx++)
  {
    const vec3 v = texelFetch(img_in, dn_mirror(p + push.step * ivec2(kx, ky), size), 0).rgb;
    const vec3 d = v - c;
    const float wt = B3[kx + 2] * B3[ky + 2] *
                     exp2(-k * d.x * d.x - kS * d.y * d.y - kD * d.z * d.z);
    acc += vec3(wt * v.x, wt * max(v.x, Lf) * v.yz); wsum += wt;
  }
  const vec4 res = vec4(acc.x / wsum, acc.yz / max(acc.x, Lf * wsum), 1);
  imageStore(img_out, p, res);
  if(push.halve != 0 && all(equal(p & 1, ivec2(0)))) imageStore(img_half, p / 2, res);
}
