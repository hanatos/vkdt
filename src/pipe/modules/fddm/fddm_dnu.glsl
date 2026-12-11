// colour denoising only: write the output
#include "fddm_dn.glsl"
layout(local_size_x = FDDM_RTX, local_size_y = FDDM_RTY, local_size_z = 1) in;
layout(set = 1, binding = 0) uniform sampler2D img_lum;
layout(set = 1, binding = 1) uniform sampler2D img_col;
layout(set = 1, binding = 2) uniform sampler2D img_coarse;
layout(set = 1, binding = 3) uniform writeonly restrict image2D img_out;
layout(set = 1, binding = 4) uniform sampler2D img_flag;
layout(set = 1, binding = 5) uniform sampler2D img_lump;
layout(set = 1, binding = 6) uniform sampler2D img_colp;
void main()
{
  const ivec2 O = ivec2(gl_WorkGroupID.xy) * ivec2(FDDM_RTX, FDDM_RTY);
  const ivec2 cb = dn_coarse_load(img_coarse, O, 0.5, int(gl_LocalInvocationIndex));
  barrier();
  const ivec2 p = O + ivec2(gl_LocalInvocationID.xy);
  if(any(greaterThanEqual(p, imageSize(img_out)))) return;
  const vec4 crs = dn_coarse_tile(cb, p, 0.5);
  const vec2 so = mix(FDDM_PATCHED(img_flag, img_col, img_colp, p).xy, crs.yz, params.dn.y);
  const float L = max(FDDM_PATCHED(img_flag, img_lum, img_lump, p).x, 0.0);
  imageStore(img_out, p, vec4(L * dn_ratios(so) / params.wb.rgb, 1));
}
