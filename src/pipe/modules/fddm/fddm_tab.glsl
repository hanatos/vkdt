// the per-frame tables for the separation, FDDM_TAB_N texels per pattern phase. with denoising also
// the noise of each a-trous scale: how much of each colour's photosite variance ends up in L, S, T,
// the low-passed L and its covariances, from the separation's weights on a flat field. the colour
// line is left out. on pure noise it lowers L's noise at scale 0 by about 6% (a third at some
// phases) and changes the rest by under 4%.
#include "fddm.glsl"

layout(local_size_x = 16, local_size_y = 32, local_size_z = 1) in; // one workgroup
layout(set = 1, binding = 0) uniform writeonly image2D img_out;
layout(push_constant, std140) uniform push_t { int dn; } push;

#define NI 512
#define NZ (2*RZ+1)              // taps of the separation per axis
#define NTAP (NZ*NZ)
#define RL (2*RZ)                // lags of the covariance
#define NL (2*RL+1)
#define NLAG (NL*NL)
#define NP 4                     // pyramid scales computed exactly, coarser ones extrapolated
#define KR 61                    // radius of the 1d kernels
#define KB 2                     // index of the pyramid's first kernel, the 2x2 box
#define NT ((3*NK + 3)/4)        // texels of the flat-field tables
// keeps shared memory below 32k: no subgroup ops, and sP holds the 1d kernels first, the sums later
shared vec4  sT[36*2*NT];        // flat-field tables of the 36 phases, real then imaginary
shared float sX[36*NTAP];        // weights of L, S or T per phase and tap (first: the leak energy)
shared float sW[NK];             // leak weights
shared float sCp[NP][4][2][NL];  // pyramid kernel correlations aa, ab, ba, bb, per tap parity
shared float sCf[3][NL];         // full resolution scale 1: aa, ab, bb
shared vec3  sF[6][NP+1];        // L, S, T, Llp, Llp + S, Llp + T at scales 1..NP, full res at [NP]
shared vec3  sDC[36];            // ripple of the low-passed mosaic per phase
// the 1d kernels: the full resolution blurs for scales 1 and 2 (b3 with holes 1 and 2), then the
// pyramid's (a 2x2 box down to half resolution, then b3 with holes 2, 4, ...)
#define NKER (KB + NP + 1)
shared float sP[max(NKER*(2*KR+1), 3*NI/2)];
#define sK(k, t) sP[(k)*(2*KR+1) + (t)]

// carrier k's oscillator at phase q, divided by b_k
vec2 carrier_osc(int k, ivec2 q)
{
  const int fx = KCONJ[k] ? -HF[KH[k]] : HF[KH[k]];
  return cmul(osc6(mod6(fx*q.x + KFY[k]*q.y)), KBINV[k]);
}

// all tables for phase p
void tables(ivec2 p, out vec4 tab[FDDM_TAB_NL0])
{
  [[unroll]] for(int i = 0; i < FDDM_TAB_NL0; i++) tab[i] = vec4(0.0);
  vec3 zr[NK], zi[NK];
  [[unroll]] for(int k = 0; k < NK; k++) { zr[k] = vec3(0.0); zi[k] = vec3(0.0); }
  for(int dy = -RZ; dy <= RZ; dy++) for(int dx = -RZ; dx <= RZ; dx++)
  {
    const ivec2 q = ivec2(mod6(p.x + dx), mod6(p.y + dy));
    const vec3 c = onehot(colour(q.x, q.y));
    const float g = gz(abs(dx)) * gz(abs(dy));
    tab[FDDM_TAB_DC].rgb += g * c;
    [[unroll]] for(int k = 0; k < NK; k++)
    {
      const vec2 z = g * carrier_osc(k, q);
      zr[k] += z.x * c;
      zi[k] += z.y * c;
    }
  }
  tab[FDDM_TAB_DC].rgb -= W;

  vec3 sn = vec3(0.0), tn = vec3(0.0);
  vec2 den = vec2(0.0);
  [[unroll]] for(int k = 0; k < NK; k++)
  {
    if(KG[k] == 0) sn += KGAIN[k] * zr[k];
    else           tn += KGAIN[k] * zr[k];
    den[KG[k]] += KGAIN[k];
  }
  const vec3 s = sn / den.x, t = tn / den.y;
  const vec3 dr = 0.5 * (s + t), db = 0.5 * (s - t);
  const vec3 dg = -(W.r * dr + W.b * db) / W.g;
  const vec3 own = onehot(colour(p.x, p.y));
  mat3 A;
  [[unroll]] for(int c = 0; c < 3; c++)
  {
    const vec3 d = vec3(dr[c], dg[c], db[c]);
    A[c] = own[c] - dot(d, own) + d;
  }
  const mat3 Ai = abs(determinant(A)) > 1e-6 ? inverse(A) : mat3(1.0);
  const vec3 ideal_s = vec3(1.0, 0.0, 1.0) - 2.0 * W;
  const vec3 ideal_t = vec3(1.0, 0.0, -1.0);
  [[unroll]] for(int k = 0; k < NK; k++)
  {
    const vec3 re = (zr[k] - (KG[k] == 0 ? ideal_s : ideal_t)) * Ai;
    const vec3 im = zi[k] * Ai;
    [[unroll]] for(int c = 0; c < 3; c++)
    {
      const int i = 3*k + c;
      tab[FDDM_TAB_RE + i/4][i%4] = re[c];
      tab[FDDM_TAB_IM + i/4][i%4] = im[c];
    }
  }

  [[unroll]] for(int dy = -RG; dy <= RG; dy++) [[unroll]] for(int dx = -RG; dx <= RG; dx++)
    tab[FDDM_TAB_GN].rgb +=
      GG[abs(dx)] * GG[abs(dy)] * onehot(colour(mod6(p.x + dx), mod6(p.y + dy)));
  [[unroll]] for(int dy = -RW; dy <= RW; dy++) [[unroll]] for(int dx = -RW; dx <= RW; dx++)
    tab[FDDM_TAB_CL].gba +=
      GW[abs(dx)] * GW[abs(dy)] * onehot(colour(mod6(p.x + dx), mod6(p.y + dy)));
  tab[FDDM_TAB_GN].rgb = 1.0 / tab[FDDM_TAB_GN].rgb;
}

// what each carrier sees of the photosite at offset d from phase p, after the same flat-field
// correction as carriers() in fddm_sep.glsl. x is the real part, y the imaginary
void carrier_taps(ivec2 p, ivec2 d, out vec2 z[NK])
{
  const int ph = p.y*6 + p.x;
  const ivec2 q = ivec2(mod6(p.x + d.x), mod6(p.y + d.y));
  const float g = gz(abs(d.x)) * gz(abs(d.y));
  float x[NK];
  [[unroll]] for(int k = 0; k < NK; k++)
  {
    z[k] = g * carrier_osc(k, q);
    x[k] = z[k].x;
  }
  const vec3 D = offsets(x, KGAIN);
  vec3 col = D - dot(D, onehot(colour(p.x, p.y)));
  if(d == ivec2(0)) col += 1.0;
  [[unroll]] for(int k = 0; k < NK; k++) [[unroll]] for(int c = 0; c < 3; c++)
  {
    const int i = 3*k + c;
    z[k] -= col[c] * vec2(sT[ph*2*NT + i/4][i%4], KREAL ? 0.0 : sT[ph*2*NT + NT + i/4][i%4]);
  }
}

int tap(ivec2 d) { return (d.y + RZ)*NZ + d.x + RZ; }
ivec2 phase(int ph) { return ivec2(ph % 6, ph / 6); }

// build the 1d kernels and their correlations at every lag (on the pyramid, per tap parity)
void kernels(int tid)
{
  for(int i = tid; i < NKER*(2*KR+1); i += NI) sP[i] = 0.0;
  barrier();
  [[unroll]] for(int i = 0; i < 5; i++) if(i == tid) sK(0, KR + i - 2) = B3[i];
  if(tid < 2) sK(KB, KR + tid) = 0.5;
  for(int k = 1; k < NKER; k++)
  { // blur the previous kernel with b3, holes 2, 4, ..., one tap per invocation
    barrier();
    if(k == KB) continue;
    const int prev = k == 1 ? 0 : k - 1, holes = k == 1 ? 2 : 1 << (k - KB);
    for(int t = tid - KR; t <= KR; t += NI)
    {
      float a = 0.0;
      [[unroll]] for(int i = -2; i <= 2; i++)
        if(abs(t - i*holes) <= KR) a += B3[i+2] * sK(prev, KR + t - i*holes);
      sK(k, KR + t) = a;
    }
  }
  barrier();
  for(int i = tid; i < NP*4*2*NL + 3*NL; i += NI)
  {
    float c = 0.0;
    if(i < NP*4*2*NL)
    {
      const int j = i / (4*2*NL), pr = i / (2*NL) % 4, par = i / NL % 2, dl = i % NL - RL;
      // scale j+1: a is the blur of j, b the blur of j+1
      const int u = KB + j + (pr >= 2 ? 1 : 0), v = KB + j + pr % 2;
      const int lo = max(-KR, -KR - dl);
      for(int t = lo + ((par - lo) & 1); t <= min(KR, KR - dl); t += 2)
        c += sK(u, KR + t) * sK(v, KR + t + dl);
      sCp[j][pr][par][dl + RL] = c;
    }
    else
    {
      const int pr = (i - NP*4*2*NL) / NL, dl = i % NL - RL;
      const int u = pr == 2 ? 1 : 0, v = pr == 0 ? 0 : 1;
      for(int t = max(-KR, -KR - dl); t <= min(KR, KR - dl); t++)
        c += sK(u, KR + t) * sK(v, KR + t + dl);
      sCf[pr][dl + RL] = c;
    }
  }
}

// weights of the copies on a flat field: their gain over the leak energy that noise causes at mid
// grey
void leak_weights(int tid)
{
  const vec3 vm = params.wb.rgb * params.wb.rgb *
                  max(params.noise.x + params.noise.y * 0.1 / params.wb.rgb, vec3(1e-12));
  for(int i = tid; i < 36*NZ; i += NI)
  { // a row of taps of one phase
    const ivec2 a = phase(i / NZ);
    const int dy = i % NZ - RZ;
    float e[NK];
    [[unroll]] for(int k = 0; k < NK; k++) e[k] = 0.0;
    for(int dx = -RZ; dx <= RZ; dx++)
    {
      vec2 z[NK];
      carrier_taps(a, ivec2(dx, dy), z);
      const float v = dot(vm, onehot(colour(mod6(a.x + dx), mod6(a.y + dy))));
      [[unroll]] for(int k = 0; k < NK; k++)
        e[k] += v * (KREAL ? (k < 2 ? z[k].x * z[k].x : 0.0) : z[k].y * z[k].y);
    }
    [[unroll]] for(int k = 0; k < NK; k++) sX[i*NK + k] = e[k];
  }
  barrier();
  if(tid < NK)
  {
    float E = 0.0;
    for(int i = 0; i < 36*NZ; i++) E += sX[i*NK + tid];
    float g = 0.0;
    // unrolled, so KGAIN is only indexed by constants
    [[unroll]] for(int k = 0; k < NK; k++) if(k == tid) g = KGAIN[k];
    sW[tid] = g / max(E, 1e-30);
  }
}

// how much each photosite of the window counts towards L, S or T, per phase and tap
void channel_weights(int tid, int ch)
{
  float wt[NK];
  [[unroll]] for(int k = 0; k < NK; k++) wt[k] = sW[k];
  for(int i = tid; i < 36*NTAP; i += NI)
  {
    const ivec2 a = phase(i / NTAP), d = ivec2(i % NZ, i % NTAP / NZ) - RZ;
    vec2 z[NK];
    carrier_taps(a, d, z);
    float x[NK];
    [[unroll]] for(int k = 0; k < NK; k++) x[k] = z[k].x;
    // L, S, T, then Llp, Llp + S and Llp + T for the covariances
    const vec2 st = carriers_st(x, wt);
    const vec3 vd = offs(st.x, st.y);
    const float vl = (d == ivec2(0) ? 1.0 : 0.0) - dot(vd, onehot(colour(a.x, a.y)));
    // low-passed L: the low-passed mosaic minus its ripple times L + D, as in the separation
    const float vlp = gz(abs(d.x)) * gz(abs(d.y)) - dot(sDC[a.y*6 + a.x], vl + vd);
    sX[i] = ch == 0 ? vl : ch == 1 ? st.x : ch == 2 ? st.y : vlp + (ch == 4 ? st.x : ch == 5 ? st.y : 0.0);
  }
}

// noise of L's finest scale at phase p: apply (1 - b3) to the photosite weights
vec3 scale0(ivec2 p)
{
  vec3 f = vec3(0.0);
  for(int iy = -RZ-2; iy <= RZ+2; iy++) for(int ix = -RZ-2; ix <= RZ+2; ix++)
  {
    float k = 0.0;
    [[unroll]] for(int ty = -2; ty <= 2; ty++) [[unroll]] for(int tx = -2; tx <= 2; tx++)
    {
      const ivec2 q = ivec2(ix - tx, iy - ty);
      if(abs(q.x) > RZ || abs(q.y) > RZ) continue;
      const float h = (tx == 0 && ty == 0 ? 1.0 : 0.0) - B3[tx+2] * B3[ty+2];
      k += h * sX[(mod6(p.y + ty)*6 + mod6(p.x + tx))*NTAP + tap(q)];
    }
    f += k * k * onehot(colour(mod6(p.x + ix), mod6(p.y + iy)));
  }
  return f;
}

// correlation of the detail kernels, for pyramid scale j+1 (given the first tap's parity) and for
// full resolution scale 1
float cp(int j, int pr, ivec2 par, ivec2 d)
{
  return sCp[j][pr][par.x][d.x] * sCp[j][pr][par.y][d.y];
}
float cf(int pr, ivec2 d) { return sCf[pr][d.x] * sCf[pr][d.y]; }

// variance of every scale of channel ch, into sF: add up the photosite covariance at each lag,
// weighted by the correlation of that scale's detail kernel. the pyramid sits on even pixels and
// its box makes the kernels lopsided, so this goes per parity of the first tap. lag -l is lag l
// with the parities of l's odd axes swapped, so half the lags will do
void covariance(int tid, int ch)
{
  vec3 acc[NP+1];
  [[unroll]] for(int j = 0; j <= NP; j++) acc[j] = vec3(0.0);
  for(int i = tid; i < 4*(NLAG/2 + 1); i += NI)
  {
    const int pi = i % 4;
    const ivec2 l = ivec2(i/4 % NL, i/4 / NL) - RL;
    vec3 r = vec3(0.0);
    for(int k = 0; k < 9; k++) // the phases of this parity
    {
      const ivec2 a = ivec2(2*(k % 3) + (pi & 1), 2*(k / 3) + (pi >> 1));
      const int ph = a.y*6 + a.x, pb = mod6(a.y + l.y)*6 + mod6(a.x + l.x);
      const int x0 = max(-RZ, l.x - RZ), x1 = min(RZ, l.x + RZ);
      for(int qy = max(-RZ, l.y - RZ); qy <= min(RZ, l.y + RZ); qy++)
      {
        const uint row = colrow(mod6(a.y + qy));
        int xp = mod6(a.x + x0);
        const int ia = ph*NTAP + tap(ivec2(x0, qy)), ib = pb*NTAP + tap(ivec2(x0, qy) - l);
        for(int qx = 0; qx <= x1 - x0; qx++)
        {
          r += sX[ia + qx] * sX[ib + qx] * onehot(int((row >> (2*xp)) & 3u));
          xp = xp == 5 ? 0 : xp + 1;
        }
      }
    }
    r /= 9.0;
    for(int m = 0; m < (l == ivec2(0) ? 1 : 2); m++)
    { // lag l, then -l
      const ivec2 d = m == 0 ? l + RL : RL - l;
      const int pm = m == 0 ? pi : pi ^ ((l.x & 1) + 2*(l.y & 1));
      const ivec2 par = ivec2(pm & 1, pm >> 1);
      [[unroll]] for(int j = 0; j < NP; j++)
        acc[j] += r * (cp(j, 0, par, d) - cp(j, 1, par, d) - cp(j, 2, par, d) + cp(j, 3, par, d));
      // at full res only L's scale 1 is used
      if(ch == 0) acc[NP] += r * 0.25 * (cf(0, d) - 2.0 * cf(1, d) + cf(2, d));
    }
  }
  [[unroll]] for(int j = 0; j <= NP; j++)
  { // add up over all invocations
    if(j == NP && ch != 0) continue;
    barrier();
    if(tid >= NI/2) [[unroll]] for(int c = 0; c < 3; c++) sP[3*(tid - NI/2) + c] = acc[j][c];
    barrier();
    if(tid < NI/2) [[unroll]] for(int c = 0; c < 3; c++) sP[3*tid + c] += acc[j][c];
    for(int n = NI/4; n > 0; n /= 2)
    {
      barrier();
      if(tid < n) for(int c = 0; c < 3; c++) sP[3*tid + c] += sP[3*(tid + n) + c];
    }
    barrier();
    if(tid == 0) sF[ch][j] = vec3(sP[0], sP[1], sP[2]);
  }
}

void main()
{
  const int tid = int(gl_LocalInvocationIndex);
  const bool own = tid < 36;
  const ivec2 p = phase(tid);
  if(own)
  { // write the separation's tables now, so they don't take up registers during the noise part
    vec4 tab[FDDM_TAB_NL0];
    tables(p, tab);
    [[unroll]] for(int i = 0; i < NT; i++)
    {
      sT[tid*2*NT + i]      = tab[FDDM_TAB_RE + i];
      sT[tid*2*NT + NT + i] = tab[FDDM_TAB_IM + i];
    }
    sDC[tid] = tab[FDDM_TAB_DC].rgb;
    [[unroll]] for(int i = 0; i < FDDM_TAB_NL0; i++) imageStore(img_out, p + ivec2(6*i, 0), tab[i]);
  }
  vec3 nl0 = vec3(0.0);
  if(push.dn != 0)
  {
    kernels(tid);
    leak_weights(tid);
    for(int ch = 0; ch < 6; ch++)
    {
      barrier();
      channel_weights(tid, ch);
      barrier();
      if(ch == 0 && own) nl0 = scale0(p);
      covariance(tid, ch);
    }
    barrier();
  }
  if(own)
  { // noise per scale, zero without denoising. the denoising's S - 1 and D are half of S and T
    const bool dn = push.dn != 0;
    imageStore(img_out, p + ivec2(6*FDDM_TAB_NL0, 0), vec4(nl0, 0));
    imageStore(img_out, p + ivec2(6*FDDM_TAB_NL1, 0), vec4(dn ? sF[0][NP] : vec3(0.0), 0));
    [[unroll]] for(int j = 0; j < FDDM_DN_NP; j++)
    { // past NP, a quarter per scale: within 2% of white noise there
      const float f = j < NP ? 1.0 : exp2(-2.0*float(j - NP + 1));
      const int k = min(j, NP - 1);
      const vec3 nl = dn ? f * sF[0][k] : vec3(0.0);
      const vec3 ns = dn ? f * 0.25 * sF[1][k] : vec3(0.0);
      const vec3 nt = dn ? f * 0.25 * sF[2][k] : vec3(0.0);
      imageStore(img_out, p + ivec2(6*(FDDM_TAB_NLP + j), 0), vec4(nl, 0));
      imageStore(img_out, p + ivec2(6*(FDDM_TAB_NS  + j), 0), vec4(ns, 0));
      imageStore(img_out, p + ivec2(6*(FDDM_TAB_NT  + j), 0), vec4(nt, 0));
      // low-passed L and its covariance with S/2: (var(Llp + S) - var(Llp) - var(S)) / 4
      const vec3 nlp = dn ? f * sF[3][k] : vec3(0.0);
      const vec3 csl = dn ? f * 0.25 * (sF[4][k] - sF[3][k] - sF[1][k]) : vec3(0.0);
      const vec3 ctl = dn ? f * 0.25 * (sF[5][k] - sF[3][k] - sF[2][k]) : vec3(0.0);
      imageStore(img_out, p + ivec2(6*(FDDM_TAB_NLLP + j), 0), vec4(nlp, 0));
      imageStore(img_out, p + ivec2(6*(FDDM_TAB_NCSL + j), 0), vec4(csl, 0));
      imageStore(img_out, p + ivec2(6*(FDDM_TAB_NCTL + j), 0), vec4(ctl, 0));
    }
  }
}
