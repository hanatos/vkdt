// the separation, one tile per workgroup. the colour differences S and T show up as copies on a few
// carrier frequencies, which we demodulate and low-pass:
//   z_k = g * (m exp(-i 2pi (fx x + fy y))) / b_k
// the true colour is real, so whatever ends up in Im z_k is luminance that leaked into the copy
#include "fddm.glsl"
// pulls the colour-line slopes towards the plain ratio on flat areas. 1e-5 to 1e-2 change the mean
// error at colour edges on kodak and mcmaster by under 1%.
#define FDDM_SLOPE_FLOOR 0.0001

#define TX FDDM_TX
#define TY FDDM_TY
#define NT (TX*TY)
layout(local_size_x = TX, local_size_y = TY, local_size_z = 1) in;

layout(set = 1, binding = 0) uniform sampler2D img_in;
layout(set = 1, binding = 1) uniform sampler2D img_tab;
layout(set = 1, binding = 2) uniform writeonly restrict image2D img_out;
layout(set = 1, binding = 3) uniform writeonly restrict image2D img_half; // (L, S - 1, D), half res
layout(set = 1, binding = 4) uniform writeonly restrict image2D img_lum;  // L
layout(set = 1, binding = 5) uniform writeonly restrict image2D img_col;  // S - 1, D
layout(push_constant, std140) uniform push_t { int sep; } push;
#define TAB(ph, i) texelFetch(img_tab, (ph) + ivec2(6*(i), 0), 0)

// sizes around the tile: Z has the carriers (tile plus room for the leak smoothing), M the mosaic
// (Z plus room for the colour low-pass), G the guide (tile, slope window and the blocks
// past the tile)
#define ZX FDDM_Z(TX, RE)
#define ZY FDDM_Z(TY, RE)
#define MX FDDM_M(TX, RE)
#define MY FDDM_M(TY, RE)
#define MS FDDM_MS(TX, RE) // row stride of the mosaic
#define GX FDDM_G(TX)
#define GY FDDM_G(TY)
#define HNY (GY + 2*RG)                     // rows of the horizontal guide pass
// slope data for the blocks past the tile, in sE after the guide
#define XR (GX*GY)
#define XRR (XR + 12*GY)
#define XS (XRR + 12*TX)
#define NPAST (TY/2 + 1 + TX/2)             // the blocks past the tile, as fddm.h's FDDM_XR_WORDS counts them
#define NCL ((TX/2)*(TY/2))                 // slopes, one per 2x2 block

#define CH 2                    // columns per invocation in the leak smoothing
// columns per invocation in the row demodulation, the fastest of 1 to 6 on intel lunar lake. on
// x-trans 3 is the fewest that does every row in one round of the workgroup
#ifdef FDDM_XTRANS
#define CHD 3
#else
#define CHD 4
#endif
#if ZX % CHD != 0
#error the row demodulation must cover every column
#endif
#define NHU ((NHF + 1)/2)       // words of the horizontal pass, two half floats each
#define NLEAK (KREAL ? 2 : NK)  // carriers with a leak measure
#define NEU ((NLEAK + 1)/2)     // words of the leak

// leak smoothing: radius and gaussian, and a scale so the leak fits into half floats
#ifdef FDDM_XTRANS
#define RS 4
const float GS2[RS+1] = float[RS+1](0.15317, 0.14489, 0.12265, 0.09290, 0.06297); // sigma 3
#else
#define RS 2
const float GS2[RS+1] = float[RS+1](0.29208, 0.23388, 0.12008); // sigma 1.5
#endif
#if RS > RE
#error the leak smoothing must stay inside the apron, or the output depends on the tiles
#endif
#define ESCALE 4096.0
// bayer: weight of the image gradient in a copy's leak. best of 0.5 to 8 on kodak, mcmaster and
// real photos
#define FDDM_LEAK_GRADIENT 2.0

shared float sM[FDDM_SM_WORDS(TX, TY, RE)];
// reused buffers. sB: horizontal pass, smoothed leak, guide, slopes. sE: leak, then guide
shared uint  sB[FDDM_SB_WORDS(TX, TY, NHF, NK, RE)];
shared uint  sE[FDDM_SE_WORDS(TX, TY, NK, RE)];

int clamp6(int i, int size)
{
  if(i < 0)     i += 6 * ((-i + 5) / 6);
  if(i >= size) i -= 6 * ((i - size + 6) / 6);
  return i;
}

// load the white balanced mosaic of the tile and its border into sM. past the image edge we repeat
// whole pattern periods, so the colours stay where they belong
void load_mosaic(ivec2 B, ivec2 size, int tid)
{
  const int bx = mod6(B.x), by = mod6(B.y);
  if(all(greaterThanEqual(B, ivec2(0))) && all(lessThanEqual(B + ivec2(MX, MY), size)))
  {
    const vec2 isz = 1.0/vec2(size);
    for(int i = tid; i < (MY/2)*(MX/2); i += NT)
    {
      ivec2 c = 2*ivec2(i % (MX/2), i / (MX/2));
      vec4 g = textureGather(img_in, vec2(B + c + 1)*isz, 0); // (0,1) (1,1) (1,0) (0,0)
      int xp0 = mod6(bx + c.x), xp1 = mod6(bx + c.x + 1);
      int yp0 = mod6(by + c.y), yp1 = mod6(by + c.y + 1);
      sM[ c.y   *MS + c.x  ] = g.w * wbc(colour(xp0, yp0));
      sM[ c.y   *MS + c.x+1] = g.z * wbc(colour(xp1, yp0));
      sM[(c.y+1)*MS + c.x  ] = g.x * wbc(colour(xp0, yp1));
      sM[(c.y+1)*MS + c.x+1] = g.y * wbc(colour(xp1, yp1));
    }
  }
  else for(int i = tid; i < MY*MX; i += NT)
  {
    ivec2 c = ivec2(i % MX, i / MX);
    ivec2 v = B + c;
    sM[c.y*MS + c.x] = texelFetch(img_in, ivec2(clamp6(v.x, size.x), clamp6(v.y, size.y)), 0).r
                     * wbc(colour(mod6(bx + c.x), mod6(by + c.y)));
  }
}

// rgb from L and the colour offsets, scaled by L over its low-pass. unfloored, because the shadow
// correction reads them back as clipped means. 1e-4 guards the division.
vec3 shade(float L, float Llp, vec3 D) { return Llp > 1e-4 ? L * (Llp + D) / Llp : L + D; }

// where border pixel a sits in the carrier grid
ivec2 apron(int a)
{
  const int band = RE*ZX;
  if(a < band)     return ivec2(a % ZX, a / ZX);
  a -= band;
  if(a < band)     return ivec2(a % ZX, ZY - RE + a / ZX);
  a -= band;
  int row = a / (2*RE), c = a % (2*RE);
  return ivec2(c < RE ? c : c + TX, RE + row);
}

// horizontal pass: demodulate each mosaic row at the carrier frequencies and low-pass it. every
// invocation does CHD columns and writes half floats to sB
void demodulate_rows(ivec2 B, int tid)
{
  for(int i = tid; i < MY*(ZX/CHD); i += NT)
  {
    const int row = i / (ZX/CHD), c0 = CHD*(i % (ZX/CHD));
    const int x0 = mod6(B.x + c0);
    vec2 ox[NH], rx[NH];
    [[unroll]] for(int h = 0; h < NH; h++) { ox[h] = osc6(mod6(HF[h] * x0)); rx[h] = osc6(HF[h]); }
    float acc[CHD][NHF];
    [[unroll]] for(int j = 0; j < CHD; j++) [[unroll]] for(int f = 0; f < NHF; f++) acc[j][f] = 0.0;
    [[unroll]] for(int cx = 0; cx < CHD + 2*RZ; cx++)
    {
      float m = sM[row*MS + c0 + cx];
      float v[NHF];
      [[unroll]] for(int h = 0; h < NH; h++)
      {
        v[HOFF[h]] = m * ox[h].x;
        if(!HREAL[h]) v[HOFF[h]+1] = m * ox[h].y;
        ox[h] = cmul(ox[h], rx[h]);
      }
      [[unroll]] for(int j = 0; j < CHD; j++)
      {
        const int t = cx - j - RZ;
        if(t >= -RZ && t <= RZ)
        {
          float g = gz(abs(t));
          [[unroll]] for(int f = 0; f < NHF; f++) acc[j][f] += g * v[f];
        }
      }
    }
    [[unroll]] for(int j = 0; j < CHD; j++) [[unroll]] for(int u = 0; u < NHU; u++)
      sB[(row*ZX + c0 + j)*NHU + u] =
        packHalf2x16(vec2(acc[j][2*u], 2*u+1 < NHF ? acc[j][2*u+1] : 0.0));
  }
}

// vertical pass at q: the carriers R without their flat-field error, the low-passed mosaic Lm, and
// each copy's leak, which goes to sE
void carriers(ivec2 q, ivec2 B, const bool own, out float R[NK], out float Lm)
{
  const int y0 = mod6(B.y + q.y);
  vec2 oy[NK], ry[NK];
  [[unroll]] for(int k = 0; k < NK; k++) { oy[k] = osc6(mod6(KFY[k] * y0)); ry[k] = osc6(KFY[k]); }
  vec2 z[NK];
  [[unroll]] for(int k = 0; k < NK; k++) z[k] = vec2(0.0);
  Lm = 0.0;
  [[unroll]] for(int t = -RZ; t <= RZ; t++)
  {
    int r = q.y + RZ + t;
    float g = gz(abs(t));
    float hv[2*NHU];
    [[unroll]] for(int u = 0; u < NHU; u++)
    {
      vec2 h = unpackHalf2x16(sB[(r*ZX + q.x)*NHU + u]);
      hv[2*u] = g * h.x; hv[2*u+1] = g * h.y;
    }
    Lm += hv[0];
    [[unroll]] for(int k = 0; k < NK; k++)
    {
      int h = KH[k];
      if(KREAL)
      {
        z[k].x += hv[HOFF[h]] * oy[k].x;
        oy[k].x *= ry[k].x;
      }
      else
      {
        vec2 hk = HREAL[h] ? vec2(hv[HOFF[h]], 0.0)
                           : vec2(hv[HOFF[h]], KCONJ[k] ? -hv[HOFF[h]+1] : hv[HOFF[h]+1]);
        z[k] += cmul(hk, oy[k]);
        oy[k] = cmul(oy[k], ry[k]);
      }
    }
  }
  [[unroll]] for(int k = 0; k < NK; k++)
    z[k] = KREAL ? vec2(z[k].x * KBINV[k].x, 0.0) : cmul(z[k], KBINV[k]);

  { // take out the flat-field error, read from the tables
    float x[NK];
    [[unroll]] for(int k = 0; k < NK; k++) x[k] = z[k].x;
    vec3 D = offsets(x, KGAIN);
    ivec2 v = B + q + ivec2(RZ);
    ivec2 ph = ivec2(mod6(v.x), mod6(v.y));
    int c = colour(ph.x, ph.y);
    vec3 col = (sM[(q.y + RZ)*MS + q.x + RZ] - chan(D, c)) + D;
    const bool re = own || KREAL;
    [[unroll]] for(int i = 0; i < (3*NK + 3)/4; i++)
    {
      vec4 ti = KREAL ? vec4(0.0) : TAB(ph, FDDM_TAB_IM + i);
      vec4 tr = re ? TAB(ph, FDDM_TAB_RE + i) : vec4(0.0);
      [[unroll]] for(int j = 0; j < 4; j++)
      {
        int kc = 4*i + j;
        if(kc < 3*NK) z[kc/3] -= col[kc%3] * vec2(tr[j], ti[j]);
      }
    }
  }
  [[unroll]] for(int k = 0; k < NK; k++) R[k] = z[k].x;

  float e[2*NEU];
  [[unroll]] for(int k = 0; k < 2*NEU; k++) e[k] = 0.0;
  [[unroll]] for(int k = 0; k < NLEAK; k++)
    e[k] = min(ESCALE * (KREAL ? z[k].x * z[k].x : z[k].y * z[k].y), 65000.0);
#ifndef FDDM_XTRANS
  { // the copies at (pi, 0) and (0, pi) leak along vertical and horizontal edges: add the gradients
    const int ci = (q.y + RZ)*MS + q.x + RZ;
    const float dh = abs(sM[ci-1] - sM[ci+1]) + abs(2.0*sM[ci] - sM[ci-2] - sM[ci+2]);
    const float dv = abs(sM[ci-MS] - sM[ci+MS]) + abs(2.0*sM[ci] - sM[ci-2*MS] - sM[ci+2*MS]);
    e[0] = min(e[0] + ESCALE * FDDM_LEAK_GRADIENT * dh*dh, 65000.0);
    e[1] = min(e[1] + ESCALE * FDDM_LEAK_GRADIENT * dv*dv, 65000.0);
  }
#endif
  int i = q.y*ZX + q.x;
  [[unroll]] for(int u = 0; u < NEU; u++) sE[i*NEU + u] = packHalf2x16(vec2(e[2*u], e[2*u+1]));
}

// smooth the leak, horizontally from sE into sB
void smooth_leak_rows(int tid)
{
  for(int i = tid; i < ZY*(TX/CH); i += NT)
  {
    const int row = i / (TX/CH), c0 = CH*(i % (TX/CH));
    float acc[CH][NLEAK];
    [[unroll]] for(int j = 0; j < CH; j++)
      [[unroll]] for(int k = 0; k < NLEAK; k++) acc[j][k] = 0.0;
    [[unroll]] for(int cx = 0; cx < CH + 2*RS; cx++)
    {
      const int zx = clamp(c0 + RE - RS + cx, 0, ZX - 1);
      float e[2*NEU];
      [[unroll]] for(int u = 0; u < NEU; u++)
      {
        vec2 h = unpackHalf2x16(sE[(row*ZX + zx)*NEU + u]);
        e[2*u] = h.x; e[2*u+1] = h.y;
      }
      [[unroll]] for(int j = 0; j < CH; j++)
      {
        const int t = cx - j - RS;
        if(t >= -RS && t <= RS)
        {
          float g = GS2[abs(t)];
          [[unroll]] for(int k = 0; k < NLEAK; k++) acc[j][k] += g * e[k];
        }
      }
    }
    [[unroll]] for(int j = 0; j < CH; j++) [[unroll]] for(int u = 0; u < NEU; u++)
      sB[(row*TX + c0 + j)*NEU + u] =
        packHalf2x16(vec2(acc[j][2*u], 2*u+1 < NLEAK ? acc[j][2*u+1] : 0.0));
  }
}

// smooth the leak vertically and weight the copies: the more leak, the less weight
void carrier_weights(ivec2 l, out float wt[NK])
{
  float e[2*NEU];
  [[unroll]] for(int k = 0; k < 2*NEU; k++) e[k] = 0.0;
  [[unroll]] for(int t = -RS; t <= RS; t++)
  {
    float g = GS2[abs(t)];
    [[unroll]] for(int u = 0; u < NEU; u++)
    {
      const vec2 h = g * unpackHalf2x16(sB[(clamp(l.y + RE + t, 0, ZY - 1)*TX + l.x)*NEU + u]);
      e[2*u] += h.x; e[2*u+1] += h.y;
    }
  }
  [[unroll]] for(int k = 0; k < NLEAK; k++) wt[k] = KGAIN[k] / max(e[k], ESCALE*1e-10);
  if(KREAL) wt[2] = 1.0;
}

// per colour sums of g, m, g^2 and g m along one row of a slope window
void row_sums(ivec2 O, int x0, int y, out vec3 sg, out vec3 sm, out vec3 sgg, out vec3 sgm)
{
  const uint row = colrow(mod6(O.y + y));
  sg = vec3(0.0); sm = vec3(0.0); sgg = vec3(0.0); sgm = vec3(0.0);
  [[unroll]] for(int dx = -RW; dx <= RW; dx++)
  {
    const float g = uintBitsToFloat(sE[(y + RW)*GX + x0 + RW + dx]);
    const float m = sM[(y + RE + RZ)*MS + x0 + RE + RZ + dx];
    const vec3 wc = GW[abs(dx)] * onehot(int((row >> (2*mod6(O.x + x0 + dx))) & 3u));
    sg += wc * g; sm += wc * m; sgg += wc * (g * g); sgm += wc * (g * m);
  }
}
void put_sums(uint i, vec3 sg, vec3 sm, vec3 sgg, vec3 sgm, bool inE)
{
  [[unroll]] for(int c = 0; c < 3; c++)
  {
    const uint v0 = floatBitsToUint(sg[c]), v1 = floatBitsToUint(sm[c]), v2 = floatBitsToUint(sgg[c]), v3 = floatBitsToUint(sgm[c]);
    if(inE) { sE[i + c] = v0; sE[i + 3 + c] = v1; sE[i + 6 + c] = v2; sE[i + 9 + c] = v3; }
    else    { sB[i + c] = v0; sB[i + 3 + c] = v1; sB[i + 6 + c] = v2; sB[i + 9 + c] = v3; }
  }
}
// row sums for each row of the slope window and each 2x2 block column of the tile into sB, and with
// the invocations left over, those of the blocks past the tile into sE
#define NSR (TY + 2*RW - 1)
#define sS(i) uintBitsToFloat(sB[i])
#define sX(i) uintBitsToFloat(sE[i])
#define sS3(i) vec3(sS(i), sS((i) + 1), sS((i) + 2))
#define sX3(i) vec3(sX(i), sX((i) + 1), sX((i) + 2))
void slope_rows(ivec2 O, int tid)
{
  for(int i = tid; i < NSR*(TX/2) + GY + TX; i += NT)
  { // the tile's row sums, the column past the tile, or the two rows below the tile's row sums
    const int j = i - NSR*(TX/2), k = j - GY;
    const bool tile = j < 0, col = !tile && k < 0;
    const int x0 = col ? TX : 2*((tile ? i : k) % (TX/2));
    const int y = tile ? i / (TX/2) - RW : col ? j - RW : NSR - RW + k / (TX/2);
    vec3 sg, sm, sgg, sgm;
    row_sums(O, x0, y, sg, sm, sgg, sgm);
    put_sums(tile ? 12*i : col ? XR + 12*j : XRR + 12*k, sg, sm, sgg, sgm, !tile);
  }
}

// least squares slope of each colour against the guide, pulled towards the plain ratio
vec3 slope(vec3 sg, vec3 sm, vec3 sgg, vec3 sgm, ivec2 P)
{
  const vec3 n = TAB(ivec2(mod6(P.x), mod6(P.y)), FDDM_TAB_CL).gba;
  const vec3 mg = sg / n, mm = sm / n;
  return (sgm / n - mg * mm + FDDM_SLOPE_FLOOR * mg * mm)
       / (sgg / n - (1.0 - FDDM_SLOPE_FLOOR) * mg * mg + 1e-12);
}

// the 2x2 block at q of the tile: each invocation of the quad sums one of the four window moments
vec3 slopes(ivec2 q, ivec2 P, int k)
{
  vec3 mk = vec3(0.0);
  [[unroll]] for(int dy = -RW; dy <= RW; dy++)
  {
    const int i = 12*((q.y + dy + RW)*(TX/2) + q.x/2) + 3*k;
    mk += GW[abs(dy)] * vec3(sS(i), sS(i+1), sS(i+2));
  }
  const vec3 sg = subgroupQuadBroadcast(mk, 0), sm = subgroupQuadBroadcast(mk, 1);
  const vec3 sgg = subgroupQuadBroadcast(mk, 2), sgm = subgroupQuadBroadcast(mk, 3);
  return slope(sg, sm, sgg, sgm, P);
}

// block j past the tile: the column (j <= TY/2) or the row below, and back. one invocation sums its rows
ivec2 past_block(int j) { return j <= TY/2 ? ivec2(TX/2, j) : ivec2(j - TY/2 - 1, TY/2); }
int past_index(ivec2 q) { return q.x == TX/2 ? q.y : TY/2 + 1 + q.x; }
vec3 slopes_past(int j, ivec2 O)
{
  const ivec2 q = 2*past_block(j);
  vec3 sg = vec3(0.0), sm = vec3(0.0), sgg = vec3(0.0), sgm = vec3(0.0);
  const bool col = q.x == TX;
  [[unroll]] for(int dy = -RW; dy <= RW; dy++)
  {
    const int y = q.y + dy;
    // the column's own sums, the tile's row sums, or the two rows below them
    const bool below = y >= NSR - RW;
    const int i = col ? XR + 12*(y + RW) : below ? XRR + 12*((y - (NSR - RW))*(TX/2) + q.x/2)
                                               : 12*((y + RW)*(TX/2) + q.x/2);
    vec3 v[4];
    if(col || below) [[unroll]] for(int k = 0; k < 4; k++) v[k] = sX3(i + 3*k);
    else             [[unroll]] for(int k = 0; k < 4; k++) v[k] = sS3(i + 3*k);
    sg += GW[abs(dy)] * v[0]; sm += GW[abs(dy)] * v[1]; sgg += GW[abs(dy)] * v[2]; sgm += GW[abs(dy)] * v[3];
  }
  return slope(sg, sm, sgg, sgm, O + q);
}

// colour-line correction. the colour offset is smooth, so at colour edges it misses detail, and
// that detail ends up in the luminance. we estimate it from how the colours vary against a guide
// and take it back out. on x-trans, where the copies agree, we also rebuild rgb from that relation
// directly
vec3 colour_line(
    ivec2 O, ivec2 B, ivec2 l, int tid, const float R[NK], float L, vec3 D, float Llp, int c)
{
#ifdef FDDM_XTRANS
  vec2 mu = vec2(0.0), m2 = vec2(0.0), den = vec2(0.0);
  [[unroll]] for(int k = 0; k < NK; k++)
  {
    mu[KG[k]] += KGAIN[k] * R[k];
    m2[KG[k]] += KGAIN[k] * R[k]*R[k];
    den[KG[k]] += KGAIN[k];
  }
  mu /= den;
  const vec2 variance = max(m2/den - mu*mu, vec2(0.0));
  const vec2 signal = max(mu*mu - variance, vec2(0.0));
  const float consensus = (signal.x + signal.y) / max(dot(mu,mu) + variance.x + variance.y, 1e-12);
  const float carrier_guard = clamp(2.0*consensus - 1.0, 0.0, 1.0);
#endif

  // the guide is the mosaic blurred per colour, horizontally into sB, then vertically into sE
  barrier();
  const int o = RE + RZ - RW - RG;
  for(int i = tid; i < HNY*GX; i += NT)
  {
    const int r = i / GX, cg = i % GX;
    const uint row = colrow(mod6(B.y + o + r));
    vec3 acc = vec3(0.0);
    [[unroll]] for(int t = -RG; t <= RG; t++)
    {
      const int mx = o + RG + cg + t;
      const int cc = int((row >> (2*mod6(B.x + mx))) & 3u);
      acc += (GG[abs(t)] * sM[(o + r)*MS + mx]) * onehot(cc);
    }
    sB[2*i] = packHalf2x16(acc.rg);
    sB[2*i+1] = packHalf2x16(vec2(acc.b, 0.0));
  }
  barrier();
  for(int i = tid; i < GY*GX; i += NT)
  {
    const int r = i / GX, cg = i % GX;
    vec3 acc = vec3(0.0);
    [[unroll]] for(int t = -RG; t <= RG; t++)
    {
      const int ih = (r + RG + t)*GX + cg;
      acc += GG[abs(t)] * vec3(unpackHalf2x16(sB[2*ih]), unpackHalf2x16(sB[2*ih+1]).x);
    }
    const ivec2 ph = ivec2(mod6(B.x + o + RG + cg), mod6(B.y + o + RG + r));
    const vec3 rgbg = acc * TAB(ph, FDDM_TAB_GN).rgb;
    sE[i] = floatBitsToUint((rgbg.r + rgbg.g + rgbg.b)/3.0);
  }
  barrier();

  slope_rows(O, tid);
  barrier();
  { // slopes into sB. the four invocations of a block are one subgroup quad. the blocks past the tile
    // are read from the tile's row sums too, so before they're overwritten, into sE
    if(tid < NPAST)
    {
      const vec3 e = slopes_past(tid, O);
      [[unroll]] for(int k = 0; k < 3; k++) sE[XS + 3*tid + k] = floatBitsToUint(e[k]);
    }
    const int s = int(gl_SubgroupID * gl_SubgroupSize + gl_SubgroupInvocationID), i = s / 4;
    const ivec2 q = 2*ivec2(i % (TX/2), i / (TX/2));
    const vec3 a = slopes(q, O + q, s % 4);
    barrier();
    if(s % 4 == 0) [[unroll]] for(int k = 0; k < 3; k++) sB[3*i + k] = floatBitsToUint(a[k]);
  }
  // then the guide, low-passed horizontally. the colour low-pass is cut to radius RW here, the full
  // one scored worse
  for(int i = tid; i < (GY - 1)*TX; i += NT) // its last row isn't read
  {
    const int r = i / TX, x = i % TX;
    float acc = 0.0;
    [[unroll]] for(int t = -RW; t <= RW; t++)
      acc += gz(abs(t)) * uintBitsToFloat(sE[r*GX + x + RW + t]);
    sB[3*NCL + i] = floatBitsToUint(acc);
  }
  barrier();

  // average the slopes of the pixel's block and the next one on odd coordinates, and take the
  // guide's high pass h
  const ivec2 qa = l / 2, qb = qa + (l & ivec2(1));
  const int ia = 3*(qa.y*(TX/2) + qa.x);
  const bool pb = qb.x == TX/2 || qb.y == TY/2;
  const int ib = pb ? XS + 3*past_index(qb) : 3*(qb.y*(TX/2) + qb.x);
  const vec3 a = 0.5 * (sS3(ia) + (pb ? sX3(ib) : sS3(ib)));
  float lp = 0.0, ls = 0.0;
  [[unroll]] for(int t = -RW; t <= RW; t++)
  {
    lp += gz(abs(t)) * uintBitsToFloat(sB[3*NCL + (l.y + RW + t)*TX + l.x]);
    ls += gz(abs(t));
  }
  const float h = uintBitsToFloat(sE[(l.y + RW)*GX + l.x + RW]) - lp / (ls*ls);
  const vec3 sel = onehot(c);
  const float Ln = L - (dot(a, sel) - dot(W, a)) * h;
  vec3 rgb = shade(L, Llp, D);
  rgb = L > 1e-4 ? rgb * (Ln / L) : rgb + (Ln - L);
#ifdef FDDM_XTRANS
  if(carrier_guard > 0.0 && Llp > 1e-4)
  {
    const vec3 prior = Llp + D;
    const vec3 estimate = prior + a*h;
    const float own = dot(a, sel);
    const float residual = L + dot(D, sel) - dot(estimate, sel);
    const float A2 = dot(a, a)/3.0;
    const float den = own*own + 0.5*A2 + 1e-12;
    const vec3 k0 = prior/Llp;
    const vec3 newrgb = estimate + residual*(a*own + 0.5*A2*k0)/den;
    rgb = mix(rgb, newrgb, carrier_guard);
  }
#endif
  return rgb;
}

// write what the denoising needs: L, the colour relative to L, and both at half resolution
void store_separated(ivec2 P, ivec2 l, int tid, vec3 rgb)
{
  const float Lo = dot(W, rgb);
  const float Lf = lum_floor();
  const vec2 cd = vec2(rgb.r + rgb.b - 2.0*Lo, rgb.r - rgb.b) * 0.5;
  const vec2 sd = cd / max(Lo, Lf);
  const vec3 o = vec3(Lo, cd);
  barrier();
  [[unroll]] for(int k = 0; k < 3; k++) sE[3*tid + k] = floatBitsToUint(o[k]);
  barrier();
  if(all(equal(l & 1, ivec2(0))) && all(lessThan(P/2, imageSize(img_half))))
  {
    // average, then take the ratio. at an odd edge only pixels inside the image count.
    vec3 h = vec3(0.0);
    float n = 0.0;
    [[unroll]] for(int t = 0; t < 4; t++)
    {
      const int i = tid + (t & 1) + (t >> 1) * TX;
      if(any(greaterThanEqual(P + ivec2(t & 1, t >> 1), imageSize(img_lum)))) continue;
      h += vec3(uintBitsToFloat(sE[3*i]), uintBitsToFloat(sE[3*i+1]), uintBitsToFloat(sE[3*i+2]));
      n += 1.0;
    }
    h /= n;
    imageStore(img_half, P/2, vec4(h.x, h.yz / max(h.x, Lf), 1));
  }
  if(any(greaterThanEqual(P, imageSize(img_lum)))) return;
  imageStore(img_lum, P, vec4(Lo));
  imageStore(img_col, P, vec4(sd, 0, 0));
}

void main()
{
  const ivec2 size = textureSize(img_in, 0);
  const ivec2 O = ivec2(gl_WorkGroupID.xy) * ivec2(TX, TY); // the tile
  const ivec2 B = O - ivec2(RE + RZ);                        // and its mosaic with the border
  const ivec2 l = ivec2(gl_LocalInvocationID.xy);
  const ivec2 P = O + l;
  const int tid = int(gl_LocalInvocationIndex);

  load_mosaic(B, size, tid);
  barrier();
  demodulate_rows(B, tid);
  barrier();

  // carriers for the border first, then each invocation's own pixel
  for(int a = tid; a < ZX*ZY - TX*TY; a += NT)
  {
    float Ra[NK], La;
    carriers(apron(a), B, false, Ra, La);
  }
  float R[NK], Lm;
  carriers(l + ivec2(RE), B, true, R, Lm);
  barrier();
  smooth_leak_rows(tid);
  barrier();

  // colour offsets from the leak-weighted copies, and L as the photosite minus its own colour's
  // offset
  float wt[NK];
  carrier_weights(l, wt);
  const vec3 D = offsets(R, wt);
  const ivec2 ph = ivec2(mod6(P.x), mod6(P.y));
  const int c = colour(ph.x, ph.y);
  const float L = sM[(l.y + RE + RZ)*MS + l.x + RE + RZ] - D[c];
  const float Llp = Lm - dot(TAB(ph, FDDM_TAB_DC).rgb, L + D);
  vec3 rgb;
  [[branch]] if(params.flags.x == 1) rgb = colour_line(O, B, l, tid, R, L, D, Llp, c);
  else rgb = shade(L, Llp, D);

  if(push.sep != 0) store_separated(P, l, tid, rgb);
  else if(all(lessThan(P, imageSize(img_out))))
    imageStore(img_out, P, vec4(rgb / params.wb.rgb, 1));
}
