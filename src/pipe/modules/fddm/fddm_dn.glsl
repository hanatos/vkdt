// shared parts of the denoising. colour is (L, S - 1, D) with S = (r/L + b/L)/2 and D = (r/L -
// b/L)/2
#include "fddm.glsl"

// tuned on real x-e5 photos at iso 125 to 12800 (x-trans), scored against their own 3x3 block
// averages. on bayer, halving or doubling the lambdas, the protection or the luminance edge moves
// less than 0.1 dB
#define DN_LAMBDA_L    1.0  // luminance, first estimate's wiener lambda. 2 wins 0.1 dB at
                            // lumadn 0.5 but loses 0.5 dB at lumadn 1
#define DN_LAMBDA_C    3.0  // colour, first estimate. best of 2, 3 and 4
#define DN_LAMBDA_C2   5.0  // colour, second pass. anything from 1 to 8 does the same
#define DN_PROTECT    32.0  // keep colour where luminance detail beats sqrt(DN_PROTECT) noise
                            // deviations. 16 is worse, up to 512 does the same, 32 looked
                            // best on a night shot
#define DN_PROTECT_MAX 0.5  // but at most halfway, or neutral detail gets false colour
#define DN_EDGE_L      6.0  // edge-avoiding blur: a luminance step this many noise deviations
                            // big is an edge (4 to 8 does the same)
#define DN_EDGE_L_MIN  0.2  // or this fraction of the luminance if that's larger, so clean
                            // images stay as they are
#define DN_EDGE_C      5.0  // same for colour steps

// mirror at the image edges. tiles at the edge of a small grid read further out than one reflection
// brings back, so clamp what's left
ivec2 dn_mirror(ivec2 q, ivec2 size)
{
  q = abs(q);
  return clamp(min(q, 2*(size - 1) - q), ivec2(0), size - 1);
}

// noise of the separation, read from its tables. dot these with the photosite variance of each
// colour to get the variance of L, S or D, at full resolution and on the colour pyramid at scale j
// > 0
vec3 dn_nl0(sampler2D tab, ivec2 p)
{
  return texelFetch(tab, ivec2(mod6(p.x) + 6*FDDM_TAB_NL0, mod6(p.y)), 0).rgb;
}
vec3 dn_nl1(sampler2D tab) { return texelFetch(tab, ivec2(6*FDDM_TAB_NL1, 0), 0).rgb; }
vec3 dn_nl(sampler2D tab, int j)
{
  return texelFetch(tab, ivec2(6*(FDDM_TAB_NLP + j-1), 0), 0).rgb;
}
vec3 dn_nlp(sampler2D tab, int j) { return texelFetch(tab, ivec2(6*(FDDM_TAB_NLLP + j-1), 0), 0).rgb; }
vec3 dn_nc(sampler2D tab, int j, bool d)
{
  return texelFetch(tab, ivec2(6*((d ? FDDM_TAB_NT : FDDM_TAB_NS) + j-1), 0), 0).rgb;
}

// variance of the colour ratio q (S - 1 or D) at scale j:
// (var(numerator) + q^2 var(Llp) - 2q cov) / floored L^2
float dn_ncol(sampler2D tab, int j, bool d, vec3 vc, vec3 c)
{
  const float q = d ? c.z : c.y, Lc = max(c.x, lum_floor());
  const vec3 ncl = texelFetch(tab, ivec2(6*((d ? FDDM_TAB_NCTL : FDDM_TAB_NCSL) + j-1), 0), 0).rgb;
  const vec3 nlp = dn_nlp(tab, j);
  const float n = dot(dn_nc(tab, j, d), vc) + q*q * dot(nlp, vc) - 2.0*q * dot(ncl, vc);
  return max(n, 0.0) / (Lc*Lc);
}

vec3 dn_ratios(vec2 sd)
{
  const float r = sd.x + 1.0 + sd.y, b = sd.x + 1.0 - sd.y;
  return vec3(r, (1.0 - W.r*r - W.b*b)/W.g, b);
}
// each colour's white balanced mean, inverting store_separated
vec3 dn_levels(float L, vec2 sd) { return max(L, 0.0) + max(L, lum_floor()) * (dn_ratios(sd) - 1.0); }
vec3 dn_var(vec3 c)
{
  const vec3 lvl = max(dn_levels(c.x, c.yz) / params.wb.rgb, vec3(0.0));
  return params.wb.rgb * params.wb.rgb * max(params.noise.x + params.noise.y * lvl, vec3(0.0));
}

float ncdf(float t)
{ // abramowitz and stegun 7.1.26
  const float x = abs(t) * 0.7071067812, k = 1.0 / (1.0 + 0.3275911 * x);
  const float e = ((((1.061405429*k - 1.453152027)*k + 1.421413741)*k - 0.284496736)*k
                   + 0.254829592)*k * exp(-x*x);
  return t >= 0.0 ? 1.0 - 0.5*e : 0.5*e;
}
// the true mean mu of a photosite whose mean after clipping at black is m: m = mu P(mu/s) + s
// p(mu/s)
float dn_unclip1(float m)
{
  float mu = m;
  for(int i = 0; i < 6; i++)
  {
    const float s = sqrt(max(params.noise.x + params.noise.y * max(mu, 0.0), 1e-12)), t = mu / s;
    const float P = ncdf(t);
    mu = max(mu - (mu*P + s*0.3989422804*exp(-0.5*t*t) - m) / max(P, 0.02), -4.0*s);
  }
  return mu;
}
// how much to change (S - 1, D) so a local mean colour, clipped at black, becomes the unclipped
// one. grey within the noise, zero well above it
vec2 dn_unclip(vec3 c)
{
  const vec3 m = max(c.x, 0.0) * dn_ratios(c.yz) / params.wb.rgb;
  if(params.noise.x <= 0.0 && params.noise.y <= 0.0) return vec2(0.0);
  if(all(greaterThan(m, vec3(0.0))) &&
     all(greaterThan(m*m, 16.0*(params.noise.x + params.noise.y * m)))) return vec2(0.0);
  const vec3 rgb = params.wb.rgb *
    vec3(dn_unclip1(max(m.r, 0.0)), dn_unclip1(max(m.g, 0.0)), dn_unclip1(max(m.b, 0.0)));
  const float L = dot(W, rgb), f = sqrt(max(params.noise.x, 0.0)) * dot(W, params.wb.rgb);
  const vec2 rb = L > 1e-6 ? rgb.rb / L : vec2(1.0);
  // fade to grey below the read noise; a profile without read noise has no such band
  const float fade = f > 0.0 ? smoothstep(0.0, f, L) : (L > 0.0 ? 1.0 : 0.0);
  return fade * vec2(0.5*(rb.x + rb.y) - 1.0, 0.5*(rb.x - rb.y)) - c.yz;
}

// catmull-rom weights of the four taps around t
vec4 dn_cubic(float t)
{
  return vec4(((-0.5*t + 1.0)*t - 0.5)*t, (1.5*t - 2.5)*t*t + 1.0,
              ((-1.5*t + 2.0)*t + 0.5)*t, (0.5*t - 0.5)*t*t);
}

// bicubic upsampling from the half resolution image. load the block under the FDDM_RTX x FDDM_RTY
// tile at O into shared memory once; its pixel i sits at 2i + o
#define DN_CX (FDDM_RTX/2 + 4)
#define DN_CY (FDDM_RTY/2 + 4)
shared vec4 sC[DN_CX*DN_CY];
ivec2 dn_coarse_load(sampler2D img, ivec2 O, float o, int tid)
{
  const ivec2 sz = textureSize(img, 0), c0 = ivec2(floor((vec2(O) - o) * 0.5)) - 1;
  for(int i = tid; i < DN_CX*DN_CY; i += FDDM_RTX*FDDM_RTY)
    sC[i] = texelFetch(img, clamp(c0 + ivec2(i % DN_CX, i / DN_CX), ivec2(0), sz - 1), 0);
  return c0;
}
vec3 dn_coarse_tile(ivec2 c0, ivec2 p, float o)
{
  const vec2 x = (vec2(p) - o) * 0.5;
  const ivec2 i = ivec2(floor(x));
  const vec2 t = x - vec2(i);
  const vec4 wx = dn_cubic(t.x), wy = dn_cubic(t.y);
  const ivec2 b = i - 1 - c0;
  vec3 acc = vec3(0.0);
  [[unroll]] for(int dy = 0; dy < 4; dy++) [[unroll]] for(int dx = 0; dx < 4; dx++)
    acc += wx[dx] * wy[dy] * sC[(b.y + dy)*DN_CX + b.x + dx].rgb;
  return acc;
}

// colour of pixel p from half resolution
vec2 dn_halfcol(sampler2D img, ivec2 p)
{
  return texelFetch(img, min(p/2, textureSize(img, 0) - 1), 0).yz;
}

// wiener gain
float dn_gainl(float m2, float n2L, bool pilot)
{
  // second pass: lambda 1, the grain looked more even than at 0.5
  if(pilot) return m2 / max(m2 + n2L, 1e-20);
  const float s0 = max(m2 - n2L, 0.0);
  return s0 / max(s0 + DN_LAMBDA_L*DN_LAMBDA_L * n2L, 1e-20);
}

// where the edge-avoiding blur stops, from L's noise nl at this scale
float dn_edge(vec3 nl, vec3 c)
{
  return max(DN_EDGE_L * sqrt(dot(nl, dn_var(c))), DN_EDGE_L_MIN * max(c.x, 1e-4));
}
