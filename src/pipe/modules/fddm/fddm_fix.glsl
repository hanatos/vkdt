// fix the colour of dark pixels next to lights. the colour low-pass is weighted by luminance, so
// these pixels take on the light's colour. we estimate their colour again from their own side of
// the edge and blend both estimates by their expected errors. a gate pass first marks the blocks
// that need this.
#include "fddm.glsl"
#define FT FDDM_FB // tile size
#if FDDM_FB != 2*DT_LOCAL_SIZE_X || FDDM_FB != 2*DT_LOCAL_SIZE_Y
#error "FDDM_FB must be twice the local size"
#endif
#ifdef FDDM_GATE
#define NI (FT*FT) // invocations
layout(local_size_x = FT, local_size_y = FT, local_size_z = 1) in;
layout(set = 1, binding = 0) uniform sampler2D img_rgbin; // without denoising: rgb / white balance
layout(set = 1, binding = 1) uniform sampler2D img_lumin; // with denoising: luminance
layout(set = 1, binding = 2) uniform writeonly restrict image2D img_flag;
#else
#define NI (DT_LOCAL_SIZE_X*DT_LOCAL_SIZE_Y)
layout(local_size_x = DT_LOCAL_SIZE_X, local_size_y = DT_LOCAL_SIZE_Y, local_size_z = 1) in;
layout(set = 1, binding = 0) uniform sampler2D img_in;
layout(set = 1, binding = 1) uniform sampler2D img_rgbin; // without denoising: rgb / white balance
layout(set = 1, binding = 2) uniform sampler2D img_lumin; // with denoising: luminance
layout(set = 1, binding = 3) uniform sampler2D img_colin; //                 and colour
layout(set = 1, binding = 4) uniform sampler2D img_halfin;
layout(set = 1, binding = 5) uniform sampler2D img_flag;
layout(set = 1, binding = 6) uniform writeonly restrict image2D img_out;
layout(set = 1, binding = 7) uniform writeonly restrict image2D img_lum;  // only in flagged blocks
layout(set = 1, binding = 8) uniform writeonly restrict image2D img_col;
layout(set = 1, binding = 9) uniform writeonly restrict image2D img_half; // in all blocks
#endif
layout(push_constant, std140) uniform push_t { int dn; } push;

// 4 sigma of the noise at level L, so noise alone flags one pixel in 30000
float nfloor(float L)
{
  const float s = dot(W, params.wb.rgb);
  return max(4.0 * s * sqrt(max(params.noise.x, 0.0) + max(params.noise.y, 0.0) * max(L, 0.0) / s), 4.0 * lum_floor());
}
bool brighter(float Lw, float L) { return Lw - L > nfloor(L); }

// the tile and its apron. luminance is -1 outside the image.
#define FA (RZ + 1)
#define FS (FT + 2*FA)
shared float sL[FS*FS];
shared float sH[FS*FT], sLw[FT*FT]; // window luminance
#define SI(q) (((q).y - (O).y + FA)*FS + (q).x - (O).x + FA)

// blur the luminance like the colour low-pass, without the negative dots and what lies outside the
// image
void window(ivec2 O, ivec2 size, int tid)
{
  const int NL = (FS*FS + NI - 1) / NI;
  float v[NL];
  if(push.dn != 0) [[unroll]] for(int k = 0; k < NL; k++)
    v[k] = texelFetch(img_lumin, clamp(O - FA + ivec2((tid + k*NI) % FS, (tid + k*NI) / FS), ivec2(0), size - 1), 0).r;
  else [[unroll]] for(int k = 0; k < NL; k++)
    v[k] = dot(W, texelFetch(img_rgbin, clamp(O - FA + ivec2((tid + k*NI) % FS, (tid + k*NI) / FS), ivec2(0), size - 1), 0).rgb * params.wb.rgb);
  [[unroll]] for(int k = 0; k < NL; k++)
  {
    const int i = tid + k*NI;
    const ivec2 t = O - FA + ivec2(i % FS, i / FS);
    const bool in_img = all(greaterThanEqual(t, ivec2(0))) && all(lessThan(t, size));
    if(i < FS*FS) sL[i] = in_img ? v[k] : -1.0;
  }
  barrier();
  for(int i = tid; i < FS*FT; i += NI)
  {
    const int r = i / FT, x = i % FT;
    float a = 0.0, w = 0.0;
    [[unroll]] for(int t = -RZ; t <= RZ; t++)
    {
      const float L = sL[r*FS + x + FA + t];
      if(L >= 0.0) { a += gz(abs(t)) * L; w += gz(abs(t)); }
    }
    sH[i] = w > 0.0 ? a / w : 0.0;
  }
  barrier();
  const bool inner = O.y >= RZ && O.y + FT + RZ <= size.y; // away from top and bottom
  for(int i = tid; i < FT*FT; i += NI)
  {
    const int y = i / FT, x = i % FT;
    float a = 0.0, w = 0.0;
    if(inner) [[unroll]] for(int t = -RZ; t <= RZ; t++) { a += gz(abs(t)) * sH[(y + FA + t)*FT + x]; w += gz(abs(t)); }
    else [[unroll]] for(int t = -RZ; t <= RZ; t++)
      if(O.y + y + t >= 0 && O.y + y + t < size.y) { a += gz(abs(t)) * sH[(y + FA + t)*FT + x]; w += gz(abs(t)); }
    sLw[i] = w > 0.0 ? a / w : 0.0;
  }
  barrier();
}

#ifdef FDDM_GATE
shared uint sFl;
void main()
{
  const ivec2 size = push.dn != 0 ? textureSize(img_lumin, 0) : textureSize(img_rgbin, 0);
  const ivec2 O = FT * ivec2(gl_WorkGroupID.xy), p = O + ivec2(gl_LocalInvocationID.xy);
  const int tid = int(gl_LocalInvocationIndex);
  if(tid == 0) sFl = 0u;
  window(O, size, tid);
  if(all(lessThan(p, size)) && brighter(sLw[tid], max(sL[SI(p)], 0.0))) atomicOr(sFl, 1u);
  barrier();
  if(tid == 0 && all(lessThan(ivec2(gl_WorkGroupID.xy), imageSize(img_flag))))
    imageStore(img_flag, ivec2(gl_WorkGroupID.xy), vec4(sFl != 0u ? 1.0 : 0.0));
}
#else
shared float sMo[FS*FS], sEnv[FS*FS], sEnvLn[FS*FS]; // mosaic, its 3x3 median as envelope, log

float med9(float v[9])
{
  [[unroll]] for(int a = 0; a < 5; a++) [[unroll]] for(int b = a + 1; b < 9; b++)
  { const float lo = min(v[a], v[b]), hi = max(v[a], v[b]); v[a] = lo; v[b] = hi; }
  return v[4];
}

// one photosite on the pixel's side of the edge, false if outside the image
bool tap(ivec2 p, ivec2 d, ivec2 O, ivec2 size, vec2 ac, float sc, float sa,
    out int ct, out float u, out float g, out float m, out float e, out float nv)
{
  const int si = SI(p + d);
  if(any(lessThan(p + d, ivec2(0))) || any(greaterThanEqual(p + d, size))) return false;
  u = dot(vec2(d), ac);
  const float v = dot(vec2(d), vec2(-ac.y, ac.x));
  if(u > 0.5) return false;
  ct = colour(mod6(p.x + d.x), mod6(p.y + d.y));
  g = exp(-0.5*(u*u/(sc*sc) + v*v/(sa*sa)));
  m = sMo[si]; e = sEnv[si];
  const float wc = wbc(ct), Lf = lum_floor();
  nv = max(wc*wc*params.noise.x + wc*params.noise.y*max(m, 0.0), Lf*Lf);
  return true;
}

// colour of p from its own side of the edge. false keeps the separation's colour.
bool fix_pixel(ivec2 p, ivec2 O, ivec2 size, inout vec3 rgb)
{
  const float Lf = lum_floor();
  const ivec2 lt = p - O;
  const float Lw = sLw[lt.y*FT + lt.x];
  if(!brighter(Lw, max(sL[SI(p)], 0.0))) return false;
  // follow the edge: sigma RZ/2 along it, down to 1 px across
  float jxx = 0.0, jyy = 0.0, jxy = 0.0;
  vec2 gs = vec2(0.0); // towards the bright side
  for(int dy = -2; dy <= 2; dy++) for(int dx = -2; dx <= 2; dx++)
  {
    const ivec2 t = p + ivec2(dx, dy);
    const float gx = sEnvLn[SI(t + ivec2(1, 0))] - sEnvLn[SI(t - ivec2(1, 0))];
    const float gy = sEnvLn[SI(t + ivec2(0, 1))] - sEnvLn[SI(t - ivec2(0, 1))];
    jxx += gx*gx; jyy += gy*gy; jxy += gx*gy; gs += vec2(gx, gy);
  }
  const float tr = jxx + jyy, dt = jxx*jyy - jxy*jxy, l1 = 0.5*tr + sqrt(max(0.25*tr*tr - dt, 0.0));
  vec2 ac = abs(jxy) > 1e-12 ? normalize(vec2(l1 - jyy, jxy)) : (jxx >= jyy ? vec2(1, 0) : vec2(0, 1));
  const float an = tr > 1e-12 ? (2.0*l1 - tr) / tr : 0.0;
  const float sa = 0.5*float(RZ), sc = mix(sa, 1.0, an);
  // point ac to the bright side, where tap() stops
  if(dot(gs, ac) < 0.0) ac = -ac;
  // fit each colour as a share K of the envelope, m = K e. the first pass also gets the colour's
  // own variance tau^2.
  vec3 s0 = vec3(0.0), sm = vec3(0.0), se = vec3(0.0), smm = vec3(0.0), sme = vec3(0.0), see = vec3(0.0), snz = vec3(0.0);
  for(int dy = -RZ; dy <= RZ; dy++) for(int dx = -RZ; dx <= RZ; dx++)
  {
    int ct; float u, g, m, e, nv;
    if(!tap(p, ivec2(dx, dy), O, size, ac, sc, sa, ct, u, g, m, e, nv)) continue;
    s0[ct] += g; sm[ct] += g*m; se[ct] += g*e; smm[ct] += g*m*m; sme[ct] += g*m*e; see[ct] += g*e*e;
    snz[ct] += g * nv;
  }
  if(any(lessThanEqual(s0, vec3(0.0))) || any(lessThanEqual(se, vec3(0.0)))) return false;
  const vec3 K0 = sm / se;
  const vec3 tau2 = max(smm - 2.0*K0*sme + K0*K0*see - snz, vec3(0.0)) / max(see, vec3(1e-30));
  // second pass: least squares, weighted by noise plus colour variance
  vec3 a1 = vec3(0.0), a2 = vec3(0.0), a4 = vec3(0.0), a5 = vec3(0.0), a6 = vec3(0.0);
  vec3 bu = vec3(0.0), buu = vec3(0.0), bmu = vec3(0.0);
  vec3 nt = vec3(0.0); // photosites per colour
  for(int dy = -RZ; dy <= RZ; dy++) for(int dx = -RZ; dx <= RZ; dx++)
  {
    int ct; float u, g, m, e, nv;
    if(!tap(p, ivec2(dx, dy), O, size, ac, sc, sa, ct, u, g, m, e, nv)) continue;
    const float w = g / (nv + chan(tau2, ct)*e*e);
    a1[ct] += w*m*e; a2[ct] += w*e*e; a4[ct] += w*m*m; a5[ct] += w*nv; a6[ct] += w*w*e*e*e*e;
    bu[ct] += w*e*e*u; buu[ct] += w*e*e*u*u; bmu[ct] += w*m*e*u; nt[ct] += 1.0;
  }
  // a spread needs two photosites per colour
  if(any(lessThanEqual(a2, vec3(0.0))) || any(lessThan(nt, vec3(2.0)))) return false;
  const vec3 Kr = a1 / a2;
  const float nK = dot(W, Kr);
  if(nK <= 0.0) return false;
  const vec3 K = Kr / nK;
  const int c = colour(mod6(p.x), mod6(p.y));
  if(chan(K, c) <= 0.0) return false;
  // scale K to the pixel's photosite
  const vec3 rgb2 = (sMo[SI(p)] / chan(K, c)) * K;
  // expected error: colour variance and fit variance at their 95% bound (wilson-hilferty), and bias
  const vec3 sp = max(a4 - 2.0*Kr*a1 + Kr*Kr*a2, vec3(0.0)) / a2;
  const vec3 ne = a2*a2 / max(a6, vec3(1e-30));
  const vec3 dof = max(ne - 1.0, vec3(1e-3));
  const vec3 whf = 1.0 - 2.0/(9.0*dof) - 1.6449*sqrt(2.0/(9.0*dof));
  const vec3 chi = dof * max(whf*whf*whf, vec3(1e-6));
  const vec3 de = a2*buu - bu*bu;
  // select rather than blend, so an inf can't turn into nan
  const vec3 bias = mix(vec3(0.0), (a2*bmu - bu*a1) / max(de, vec3(1e-30)) * bu/a2, greaterThan(de, 1e-6*a2*buu));
  const vec3 ec = ((max(sp - a5/a2, vec3(0.0)) * ne + sp) / chi + bias*bias) / (nK*nK);
  // error in rgb plus in L
  const float eo = dot(ec, vec3(1.0)) + dot(K, K) * chan(ec, c) / (chan(K, c)*chan(K, c));
  // expected error of the separation's colour. q is the pixel's share of the window luminance.
  float l9[9];
  [[unroll]] for(int i = 0; i < 9; i++) l9[i] = max(sL[SI(clamp(p + ivec2(i % 3 - 1, i / 3 - 1), ivec2(0), size - 1))], 0.0);
  const float q = min((med9(l9) + 4.0*Lf) / (Lw + 4.0*Lf), 1.0);
  const vec3 dlt = clamp(K, vec3(0.0), 1.0/W) - clamp(rgb / max(dot(W, rgb), Lf), vec3(0.0), 1.0/W);
  const float ef = min((1.0 - q)*(1.0 - q)/(q*q) * dot(dlt, dlt), dot(1.0/W, 1.0/W));
  rgb = mix(rgb, rgb2, ef / max(ef + eo, 1e-30));
  return true;
}

void main()
{
  const ivec2 h = ivec2(gl_GlobalInvocationID);
  const ivec2 size = textureSize(img_in, 0);
  const ivec2 O = FT * ivec2(gl_WorkGroupID.xy);
  const int tid = int(gl_LocalInvocationIndex);
  const float Lf = lum_floor();
  const ivec2 hs = textureSize(img_halfin, 0);
  const vec4 hv = texelFetch(img_halfin, min(h, hs - 1), 0);
  vec4 rv[4];
  if(push.dn == 0) [[unroll]] for(int i = 0; i < 4; i++)
    rv[i] = texelFetch(img_rgbin, min(2*h + ivec2(i & 1, i >> 1), size - 1), 0);
  if(texelFetch(img_flag, ivec2(gl_WorkGroupID.xy), 0).x < 0.5)
  {
    if(push.dn != 0)
    {
      if(all(lessThan(h, hs))) imageStore(img_half, h, hv);
    }
    else [[unroll]] for(int i = 0; i < 4; i++)
    {
      const ivec2 p = 2*h + ivec2(i & 1, i >> 1);
      if(all(lessThan(p, size))) imageStore(img_out, p, rv[i]);
    }
    return;
  }
  window(O, size, tid);
  for(int i = tid; i < FS*FS; i += NI)
  {
    const ivec2 tm = dn_mirror(O - FA + ivec2(i % FS, i / FS), size);
    sMo[i] = texelFetch(img_in, tm, 0).r * wbc(colour(mod6(tm.x), mod6(tm.y)));
  }
  barrier();
  for(int i = tid; i < (FS - 2)*(FS - 2); i += NI)
  { // envelope, and its log offset by the noise floor
    const int x = i % (FS - 2) + 1, y = i / (FS - 2) + 1;
    float v[9];
    [[unroll]] for(int j = 0; j < 9; j++) v[j] = sMo[(y + j/3 - 1)*FS + x + j%3 - 1];
    sEnv[y*FS + x] = med9(v); sEnvLn[y*FS + x] = log(sEnv[y*FS + x] + 4.0*Lf);
  }
  barrier();
  if(any(greaterThanEqual(2*h, size))) return;
  vec3 acc = vec3(0.0);
  float n = 0.0;
  bool any_done = false;
  for(int i = 0; i < 4; i++)
  {
    const ivec2 p = 2*h + ivec2(i & 1, i >> 1);
    if(any(greaterThanEqual(p, size))) continue;
    if(push.dn == 0)
    {
      vec3 rgb = texelFetch(img_rgbin, p, 0).rgb * params.wb.rgb;
      const bool done = fix_pixel(p, O, size, rgb);
      imageStore(img_out, p, done ? vec4(rgb / params.wb.rgb, 1) : texelFetch(img_rgbin, p, 0));
      continue;
    }
    const float Lo = sL[SI(p)];
    const vec2 co = texelFetch(img_colin, p, 0).xy, cd = co * max(Lo, Lf);
    const float r = Lo + cd.x + cd.y, b = Lo + cd.x - cd.y;
    vec3 rgb = vec3(r, (Lo - W.r*r - W.b*b)/W.g, b);
    const bool done = fix_pixel(p, O, size, rgb);
    const float L2 = done ? dot(W, rgb) : Lo;
    const vec2 cd2 = done ? vec2(rgb.r + rgb.b - 2.0*L2, rgb.r - rgb.b) * 0.5 : cd;
    imageStore(img_lum, p, vec4(L2));
    imageStore(img_col, p, vec4(done ? cd2 / max(L2, Lf) : co, 0, 0));
    acc += vec3(L2, cd2); n += 1.0;
    any_done = any_done || done;
  }
  // half size image, unchanged where no pixel was fixed
  if(push.dn != 0)
  {
    acc /= n;
    imageStore(img_half, h, any_done ? vec4(acc.x, acc.yz / max(acc.x, Lf), 1) : hv);
  }
}
#endif
