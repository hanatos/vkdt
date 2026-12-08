#extension GL_EXT_control_flow_attributes : enable
#extension GL_KHR_shader_subgroup_basic : enable
#extension GL_KHR_shader_subgroup_quad : enable
#include "fddm.h"

layout(std140, set = 0, binding = 1) uniform params_t
{
  ivec4 flags;     // x: colour line
  vec4  wb;
  vec4  gz0, gz1;
  vec4  noise;
  vec4  dn;        // x: luminance, y: colour denoising
} params;

// carrier k holds b_k S (group 0) or b_k T (group 1). frequencies are in sixths
#ifdef FDDM_XTRANS
// two bits per x phase: 0 red, 1 green, 2 blue. rows 3..5 are rows 0..2 with red and blue swapped
uint colrow(int y)
{
  const bool far = y >= 3;
  const uint m = (far ? y - 3 : y) == 1 ? 0x126u : 0x651u;
  return far ? m ^ ((~m & 0x555u) << 1) : m;
}
const vec3 W = vec3(2.0, 5.0, 2.0)/9.0;
#define NH  4
#define NHF FDDM_XTRANS_NHF
const int  HF[NH]    = int[NH](0, 1, 2, 3);
const bool HREAL[NH] = bool[NH](true, false, false, true);
const int  HOFF[NH]  = int[NH](0, 1, 3, 5);
// per carrier: HF index, conjugate, fy, 1/b_k, |b_k|^2 and group. a copy's noise goes as
// 1/|b_k|^2.
#define NK FDDM_XTRANS_NK
const int  KH[NK]    = int[NK](2, 3, 0, 2, 2, 1);
const bool KCONJ[NK] = bool[NK](false, false, false, false, true, false);
const int  KFY[NK]   = int[NK](0, 1, 2, 2, 2, 3);
const vec2 KBINV[NK] = vec2[NK](
  vec2(-5.0, 8.660254038), vec2(-3.0, -5.196152423), vec2(-5.0, 8.660254038),
  vec2( 2.5, 4.330127019), vec2(-5.0, 0.0),          vec2( 3.0,  5.196152423));
const float KGAIN[NK] = float[NK](0.01, 0.0277777778, 0.01, 0.04, 0.04, 0.0277777778);
const int  KG[NK]    = int[NK](0, 1, 0, 0, 0, 1);
const bool KREAL = false;
#else // bayer, rggb
uint colrow(int y) { return (y & 1) == 0 ? 0x444u : 0x999u; }
const vec3 W = vec3(0.25, 0.5, 0.25);
#define NH  2
#define NHF FDDM_BAYER_NHF
const int  HF[NH]    = int[NH](0, 3);
const bool HREAL[NH] = bool[NH](true, true);
const int  HOFF[NH]  = int[NH](0, 1);
#define NK FDDM_BAYER_NK
const int  KH[NK]    = int[NK](1, 0, 1);
const bool KCONJ[NK] = bool[NK](false, false, false);
const int  KFY[NK]   = int[NK](0, 3, 3);
const vec2 KBINV[NK] = vec2[NK](vec2(4.0, 0.0), vec2(4.0, 0.0), vec2(2.0, 0.0));
const float KGAIN[NK] = float[NK](0.0625, 0.0625, 0.25);
const int  KG[NK]    = int[NK](1, 1, 0);
const bool KREAL = true;
#endif
// colour is a ratio to L floored at the read noise, so it fades to grey in the dark. 1e-4 for
// profiles without read noise, the x-e5's read noise at iso 250
float lum_floor() { return max(sqrt(max(params.noise.x, 0.0)) * dot(W, params.wb.rgb), 1e-4); }

// mirror at the image edges, and clamp what small images still read outside
ivec2 dn_mirror(ivec2 q, ivec2 size)
{
  q = abs(q);
  return clamp(min(q, 2*(size - 1) - q), ivec2(0), size - 1);
}

int colour(int xp, int yp) { return int((colrow(yp) >> (2*xp)) & 3u); }
vec3 onehot(int c) { return vec3(equal(ivec3(c), ivec3(0, 1, 2))); }
float chan(vec3 v, int c) { return c == 0 ? v.r : c == 2 ? v.b : v.g; }
float wbc(int c) { return chan(params.wb.rgb, c); }

#define RZ FDDM_RZ
#ifdef FDDM_XTRANS
#define RE FDDM_RE_XTRANS
#else
#define RE FDDM_RE_BAYER
#endif
float gz(int a) { return a < 4 ? params.gz0[a] : params.gz1[a-4]; }

#define RG FDDM_RG
#define RW FDDM_RW
const float GG[RG+1] = float[RG+1](1.0, 0.6065306597, 0.1353352832, 0.0111089965); // sigma 1
const float GW[RW+1] = float[RW+1](1.0, 0.8824969026, 0.6065306597, 0.3246524674); // sigma 2

// i mod 6 for i in [-36, 32000)
int mod6(int i) { uint u = uint(i + 36); return int(u - 6u*((u*10923u) >> 16)); }

// exp(-i pi j/3)
vec2 osc6(int j)
{
  const bool ax = j == 0 || j == 3;
  const float c = ax ? 1.0 : 0.5, s = ax ? 0.0 : 0.8660254038;
  return vec2(j >= 2 && j <= 4 ? -c : c, j >= 4 ? s : -s);
}

vec2 cmul(vec2 a, vec2 b) { return vec2(a.x*b.x - a.y*b.y, a.x*b.y + a.y*b.x); }

const float B3[5] = float[5](1.0/16.0, 4.0/16.0, 6.0/16.0, 4.0/16.0, 1.0/16.0);

// S and T as the weighted mean of their copies x on the carriers
vec2 carriers_st(const float x[NK], const float w[NK])
{
  if(KREAL) return vec2(x[2], (w[0]*x[0] + w[1]*x[1])/(w[0] + w[1]));
  vec2 num = vec2(0.0), den = vec2(0.0);
  [[unroll]] for(int k = 0; k < NK; k++) { num[KG[k]] += w[k] * x[k]; den[KG[k]] += w[k]; }
  return num / den;
}

// colour offsets (r, g, b) - L from S and T
vec3 offs(float S, float T)
{
  float dr = 0.5*(S + T), db = 0.5*(S - T);
  return vec3(dr, -(W.r*dr + W.b*db)/W.g, db);
}

vec3 offsets(const float x[NK], const float w[NK])
{
  const vec2 st = carriers_st(x, w);
  return offs(st.x, st.y);
}
