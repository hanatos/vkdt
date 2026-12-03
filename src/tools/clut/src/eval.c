#include "core/half.h"
#include "core/lut.h"
#include "core/core.h"
#include "core/clip.h"
#include "core/fs.h"
#include "cc24.h"
#include "dngproc.h"
#include "matrices.h"
#include "cie1931.h"
#include "spectrum.h"
#include "cfa.h"
#include "upsample.h"

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <float.h>

static inline int
find_whitest(
    const float *ref,
    const float *res,
    const int    cnt)
{
  float min_sat = FLT_MAX;
  int min_i = -1;
  for(int i=0;i<cnt;i++)
  {
    const float s = MAX(ref[3*i+0], MAX(ref[3*i+1], ref[3*i+2]));
    const float b = ref[3*i+0] + ref[3*i+1] + ref[3*i+2];
    float sat = s/b;
    if(sat < min_sat)
    {
      min_sat = sat;
      min_i   = i;
    }
  }
  // fprintf(stderr, "whitest patch is %d - %g %g %g\n", min_i, ref[3*min_i+0], ref[3*min_i+1], ref[3*min_i+2]);
  return min_i;
}

static inline uint16_t*
load_clut(
    const char      *filename,
    dt_lut_header_t *header)
{
  uint16_t *clut = 0;
  FILE *f = fopen(filename, "rb");
  if(!f) goto error;
  if(fread(header, sizeof(dt_lut_header_t), 1, f) != 1) goto error;
  if(header->channels != 2) goto error;
  if(header->magic    != dt_lut_header_magic)   goto error;
  if(header->version  != dt_lut_header_version) goto error;
  if(header->datatype != dt_lut_header_f16)     goto error;
  clut = calloc(2*sizeof(uint16_t), header->wd * (uint64_t)header->ht);
  fread(clut, header->wd*(uint64_t)header->ht, 2*sizeof(uint16_t), f);
  fclose(f);
  if(0)
  {
error:
    if(f) fclose(f);
    fprintf(stderr, "[vkdt-eval] could not read %s!\n", filename);
  }
  return clut;
}

// bilinear lookup
static inline void
texture(
    const double   *tc,     // texture coordinates
    const uint16_t *tex,    // texture data
    const int       wd,     // width of texture
    const int       ht,     // height of texture
    double         *out)    // bilinear lookup will end up here
{
  out[0] = out[1] = 0.0;
  double xf = tc[0]*wd - 0.5, yf = tc[1]*ht - 0.5;
  int x0 = (int)CLAMP(xf,   0, wd-1), y0 = (int)CLAMP(yf,   0, ht-1);
  int x1 = (int)CLAMP(x0+1, 0, wd-1), y1 = (int)CLAMP(y0+1, 0, ht-1);
  int dx = x1 - x0, dy = y1 - y0;
  double u = xf - x0, v = yf - y0;
  const uint16_t *c = tex + 2*(y0*wd + x0);
  for(int k=0;k<2;k++) out[k] += (1.0-u)*(1.0-v)*half_to_float(c[k]);
  for(int k=0;k<2;k++) out[k] += (    u)*(1.0-v)*half_to_float(c[k + 2*dx]);
  for(int k=0;k<2;k++) out[k] += (1.0-u)*(    v)*half_to_float(c[k + 2*wd*dy]);
  for(int k=0;k<2;k++) out[k] += (    u)*(    v)*half_to_float(c[k + 2*(wd*dy+dx)]);
}

static inline int
clut_nanchor(int nbands)
{
  return (nbands * 2) / 3;
}

static inline void
clut_chroma(const double *tc, const int idx, const int nbands,
    const uint16_t *tex, const int wd, const int ht, double *out)
{
  int band = (nbands == 3) ? 2*idx : idx;
  double tc2[2] = { (tc[0]+band)/nbands, tc[1] };
  return texture(tc2, tex, wd, ht, out);
}

static inline float
clut_luminance(const double *tc, const int idx, const int n, const int nbands,
    const uint16_t *tex, const int wd, const int ht)
{
  double out[2];
  if(nbands == 3)
  {
    double tc2[2] = { (tc[0]+1.0)/3.0, tc[1] };
    texture(tc2, tex, wd, ht, out);
    return out[idx];
  }
  double tc2[2] = { (tc[0]+n+idx/2.0)/nbands, tc[1] };
  texture(tc2, tex, wd, ht, out);
  return (idx % 2 == 0) ? out[0] : out[1];
}

void
process_clut(
    const dt_lut_header_t *clut_header,
    const uint16_t        *clut,
    const float           *rgb,  // camera rgb
    float                 *out,  // rec2020 rgb
    float                  T)    // normalised 0-1 meaning 2000--15000K
{
  float b = rgb[0]+rgb[1]+rgb[2];
  double tc[] = {rgb[0]/b, rgb[2]/b};
  tri2quad(tc, tc+1);
  const int wd = clut_header->wd, ht = clut_header->ht;
  const int nbands = wd / ht;
  const int n = clut_nanchor(nbands);

  float bp = CLAMP(T, 0.0f, 1.0f) * (n-1.0f);
  int k0 = (int)bp;
  int k1 = MIN(k0+1, n-1);
  float frac = bp - k0;

  double rb0[2], rb1[2];
  clut_chroma(tc, k0, nbands, clut, wd, ht, rb0);
  clut_chroma(tc, k1, nbands, clut, wd, ht, rb1);
  double rb[2] = {
    mix(rb0[0], rb1[0], frac),
    mix(rb0[1], rb1[1], frac),
  };
  double L = mix(
      clut_luminance(tc, k0, n, nbands, clut, wd, ht),
      clut_luminance(tc, k1, n, nbands, clut, wd, ht), frac);
  out[0] =  rb[0]            * L * b;
  out[1] = (1.0-rb[0]-rb[1]) * L * b;
  out[2] =  rb[1]            * L * b;
}

void
eval_clut(
    const char  *filename,
    const double T,
    const int    num,
    const float *cam_rgb,
    float       *xyz)
{
  dt_lut_header_t header;
  uint16_t *clut = load_clut(filename, &header);
  if(!clut) return;

  for(int k=0;k<num;k++)
  {
    float rec2020[3];
    process_clut(&header, clut, cam_rgb+3*k, rec2020, T);
    xyz[3*k+0] = xyz[3*k+1] = xyz[3*k+2] = 0.0f;
    for(int j=0;j<3;j++)
      for(int i=0;i<3;i++)
        xyz[3*k+j] += rec2020_to_xyz[j][i] * rec2020[i];
    // fprintf(stderr, "out xyz %g %g %g\n", xyz[3*k+0], xyz[3*k+1], xyz[3*k+2]);
    // fprintf(stderr, "cam rgb vs xyz %g %g %g -- %g %g %g\n",
    //     cam_rgb[3*k+0], cam_rgb[3*k+1], cam_rgb[3*k+2],
    //     xyz[3*k+0], xyz[3*k+1], xyz[3*k+2]);
    // fprintf(stderr, "rec 2020: %g %g %g\n", rec2020[0], rec2020[1], rec2020[2]);
  }
  free(clut);
}

void
eval_dcp(
    char        *filename,
    const double Ta,  // first illuminant, usually StdA, 2856.0
    const double Tb,  // second illuminant, usually D65, 6504.0
    const double T,
    const int    num,
    const float *cam_rgb,
    float       *xyz)
{
  dng_profile_t pa, pb, p;
  dng_profile_fill(&pa, filename, 1); // illuminant 1:A  2:D65
  dng_profile_fill(&pb, filename, 2);
  dng_profile_interpolate(&pa, Ta, &pb, Tb, &p, T);
  // p.hsm = 0; // XXX
  for(int i=0;i<num;i++)
  {
    double co[3] = {0}, ci[3] = { cam_rgb[3*i+0], cam_rgb[3*i+1], cam_rgb[3*i+2]};
    dng_process(&p, ci, co);
    xyz[3*i+0] = co[0]; xyz[3*i+1] = co[1]; xyz[3*i+2] = co[2];
    // fprintf(stderr, "out xyz %g %g %g\n", co[0], co[1], co[2]);
  }
  dng_cleanup(&pa);
  dng_cleanup(&pb);
  dng_cleanup(&p);
}

static inline int
test_dataset_cc24(
    const char   *ssf_filename,
    const double *ill,          // for instance cie_d65 or cie_a
    float       **cam_rgb,      // illuminant * cc24 * camera ssf
    float       **xyz)          // d65 * cc24 * cie cmf (since the built-in wb is meant for rec2020 which is d65)
{
  *xyz     = malloc(sizeof(float)*3*24);
  *cam_rgb = malloc(sizeof(float)*3*24);
  float (*res)[3] = (float (*)[3])*cam_rgb;
  float (*ref)[3] = (float (*)[3])*xyz;

  double *dat = malloc(sizeof(double)*1000*4);
  double (*cfa_spec)[4] = (double (*)[4])dat;
  int cfa_spec_cnt = spectrum_load(ssf_filename, cfa_spec);
  if(!cfa_spec_cnt)
  {
    fprintf(stderr, "[eval-profile] could not open %s.txt!\n", ssf_filename);
    exit(2);
  }
  const double *ref_ill = cie_d65; // dcp goes d50, our lut goes d65/rec2020
  for(int s=0;s<24;s++) res[s][0] = res[s][1] = res[s][2] = 0.0;
  for(int s=0;s<24;s++) ref[s][0] = ref[s][1] = ref[s][2] = 0.0;
  const int cnt = CIE2_SAMPLES;
  for(int i=0;i<cnt;i++)
  {
    double wavelength = CIE2_LAMBDA_MIN + ((CIE2_LAMBDA_MAX-CIE2_LAMBDA_MIN) * i)/cnt;
    for(int s=0;s<24;s++)
    {
       ref[s][0] += cc24_interp(cc24_spectra[s], wavelength)
         * cie_interp(ref_ill, wavelength)
         * cie_interp(cie_x,   wavelength);
       ref[s][1] += cc24_interp(cc24_spectra[s], wavelength)
         * cie_interp(ref_ill, wavelength)
         * cie_interp(cie_y,   wavelength);
       ref[s][2] += cc24_interp(cc24_spectra[s], wavelength)
         * cie_interp(ref_ill, wavelength)
         * cie_interp(cie_z,   wavelength);
       res[s][0] += cc24_interp(cc24_spectra[s], wavelength)
         * cie_interp(ill, wavelength)
         * spectrum_interp(cfa_spec, cfa_spec_cnt, 0, wavelength);
       res[s][1] += cc24_interp(cc24_spectra[s], wavelength)
         * cie_interp(ill, wavelength)
         * spectrum_interp(cfa_spec, cfa_spec_cnt, 1, wavelength);
       res[s][2] += cc24_interp(cc24_spectra[s], wavelength)
         * cie_interp(ill, wavelength)
         * spectrum_interp(cfa_spec, cfa_spec_cnt, 2, wavelength);
    }
  }
  free(dat);
  for(int s=0;s<24;s++) for(int k=0;k<3;k++)
    res[s][k] *= (cc24_wavelengths[cc24_nwavelengths-1] - cc24_wavelengths[0]) /
      (double)cnt;
  for(int s=0;s<24;s++) for(int k=0;k<3;k++)
    ref[s][k] *= (cc24_wavelengths[cc24_nwavelengths-1] - cc24_wavelengths[0]) /
      (double)cnt;
  return 24;
}

static inline int
test_dataset_sig(
    const char   *ssf_filename,
    const double *ill,          // for instance cie_d65 or cie_a
    float       **cam_rgb,      // illuminant * cc24 * camera ssf
    float       **xyz,          // d65 * cc24 * cie cmf (since the built-in wb is meant for rec2020 which is d65)
    int           num_s,        // will generate s*t sample points
    int           num_t)
{ // more saturated colours/LED
  dt_lut_header_t sp_header;
  char filename[300], basedir[256];
  fs_basedir(basedir, sizeof(basedir));
  snprintf(filename, sizeof(filename), "%s/data/spectra.lut", basedir);
  float *sp_buf = load_spectra_lut(filename, &sp_header);
  if(!sp_buf)
  {
    fprintf(stderr, "[eval-profile] can't load 'data/spectra.lut' upsampling table!\n");
    exit(1);
  }

  const int num = num_s * num_t;
  *xyz     = malloc(sizeof(float)*3*num);
  *cam_rgb = malloc(sizeof(float)*3*num);
  float (*res)[3] = (float (*)[3])*cam_rgb;
  float (*ref)[3] = (float (*)[3])*xyz;

  double *dat = malloc(sizeof(double)*1000*4);
  double (*cfa_spec)[4] = (double (*)[4])dat;
  int cfa_spec_cnt = spectrum_load(ssf_filename, cfa_spec);
  if(!cfa_spec_cnt)
  {
    fprintf(stderr, "[eval-profile] could not open %s.txt!\n", ssf_filename);
    exit(2);
  }
  const double *ref_ill = cie_d65; // dcp goes d50, our lut goes d65/rec2020
  for(int s=0;s<num;s++) res[s][0] = res[s][1] = res[s][2] = 0.0;
  for(int s=0;s<num;s++) ref[s][0] = ref[s][1] = ref[s][2] = 0.0;
  const int cnt = CIE2_SAMPLES;
  for(int i=0;i<cnt;i++)
  {
    double wavelength = CIE2_LAMBDA_MIN + ((CIE2_LAMBDA_MAX-CIE2_LAMBDA_MIN) * i)/cnt;
    for(int s=0;s<num_s;s++) for(int t=0;t<num_t;t++)
    {
      int idx = s*num_t + t;
      const float w[] = {1.0/3.0, 1.0/3.0}; // illuminant E white
      float alpha = 2.0*M_PI*(s+0.5)/num_s;
      float out[2] = { w[0] + cosf(alpha), w[1] + sinf(alpha) };
      const int cnt = sizeof(dt_spectrum_clip)/2/sizeof(dt_spectrum_clip[0]);
      dt_spectrum_clip_poly(dt_spectrum_clip, cnt, w, out);
      // now "out" is on the spectral locus
      double xy[2] = {out[0], out[1]};

      double tt = num_t == 1 ? 0.9 : (t+0.5)/num_t; // part of way to fall off the spectral locus
      xy[0] = tt * xy[0] + (1.0-tt) * 1.0/3.0;
      xy[1] = tt * xy[1] + (1.0-tt) * 1.0/3.0;
      double cf[3]; // look up the coeffs for the sampled colour spectrum
      fetch_coeffi(xy, sp_buf, sp_header.wd, sp_header.ht, cf); // nearest
      double refspec = sigmoid(poly(cf, wavelength, 3));
      // if(!s) refspec = 1.0; // some reference white to adjust exposure/wb
      ref[idx][0] += refspec
        * cie_interp(ref_ill, wavelength)
        * cie_interp(cie_x,   wavelength);
      ref[idx][1] += refspec
        * cie_interp(ref_ill, wavelength)
        * cie_interp(cie_y,   wavelength);
      ref[idx][2] += refspec
        * cie_interp(ref_ill, wavelength)
        * cie_interp(cie_z,   wavelength);
      res[idx][0] += refspec
        * cie_interp(ill, wavelength)
        * spectrum_interp(cfa_spec, cfa_spec_cnt, 0, wavelength);
      res[idx][1] += refspec
        * cie_interp(ill, wavelength)
        * spectrum_interp(cfa_spec, cfa_spec_cnt, 1, wavelength);
      res[idx][2] += refspec
        * cie_interp(ill, wavelength)
        * spectrum_interp(cfa_spec, cfa_spec_cnt, 2, wavelength);
    }
  }
  free(dat);
  for(int s=0;s<num;s++) for(int k=0;k<3;k++)
    res[s][k] *= (cc24_wavelengths[cc24_nwavelengths-1] - cc24_wavelengths[0]) /
      (double)cnt;
  for(int s=0;s<num;s++) for(int k=0;k<3;k++)
    ref[s][k] *= (cc24_wavelengths[cc24_nwavelengths-1] - cc24_wavelengths[0]) /
      (double)cnt;
  return num;
}

static inline void
xyz_to_lab(
    const float *xyz0,
    float       *Lab)
{
  float xyz[] = {xyz0[0], xyz0[1], xyz0[2]};
  const float epsilon = 216.0f / 24389.0f;
  const float kappa = 24389.0f / 27.0f;
#define labf(x) ((x > epsilon) ? cbrtf(x) : (kappa * x + 16.0f) / 116.0f)
  float f[3] = { 0.0f };
  for(int i = 0; i < 3; i++) f[i] = labf(xyz[i]);
  Lab[0] = 116.0f * f[1] - 16.0f;
  Lab[1] = 500.0f * (f[0] - f[1]);
  Lab[2] = 200.0f * (f[1] - f[2]);
#undef labf
}

static inline float
cie_de76(
    float *xyz0,
    float *xyz1)
{
  float Lab0[3], Lab1[3];
  xyz_to_lab(xyz0, Lab0);
  xyz_to_lab(xyz1, Lab1);
  return sqrtf(
      (Lab0[0] - Lab1[0])*(Lab0[0] - Lab1[0])+
      (Lab0[1] - Lab1[1])*(Lab0[1] - Lab1[1])+
      (Lab0[2] - Lab1[2])*(Lab0[2] - Lab1[2]));
}

// TODO: arguments:
// - dcp or lut profile
// - if dcp, what are the two illuminants in the file (Calibration Illuminant 1        : Other)??
// - evaluate at which illuminant/temperature
int main(int argc, char *argv[])
{
  char *model = 0;
  if(argc < 2)
  {
    fprintf(stderr, "[eval-profile] evaluate the accuracy of a colour lookup table profile\n");
    fprintf(stderr, "usage: vkdt-eval-profile <model> [-e]\n");
    fprintf(stderr, "       -e    print extended diagnostic information for plotting\n");
    exit(1);
  }
  model = argv[1];
  int print_extra = 0;
  if(argc > 2 && !strcmp(argv[2], "-e")) print_extra = 1;
  const char *ssf_filename = model;
  char profile_name[256];
  char lut_name[256];
  snprintf(profile_name, sizeof(profile_name), "%s.dcp", model);
  snprintf(lut_name, sizeof(lut_name), "%s.lut", model);
  const double *illuminant = cie_d65;
  double T  = 6504.0;
  { // convert to normalised [0,1] temperature:
    const double T_lo = 2000.0, T_hi = 15000.0;
    const double m_lo = 1e6/T_hi, m_hi = 1e6/T_lo;
    const double m = 1e6/CLAMP(T, T_lo, T_hi);
    T = CLAMP((m - m_lo)/(m_hi - m_lo), 0.0, 1.0);
  }
  // double illbb[CIE2_SAMPLES];
  // if(temp0 > 0) init_blackbody(illbb, temp0); // XXX TODO: init from blackbody
  // XXX parse!

  const int num_sets = print_extra ? 3 : 2;
  for(int set=0;set<num_sets;set++)
  { // create ground truth datasets:
    float *cam_rgb, *xyz, *xyz_p;
    int num = 0;
    switch(set)
    {
    case 0: num = test_dataset_cc24(ssf_filename, illuminant, &cam_rgb, &xyz); break;
    case 1: num = test_dataset_sig (ssf_filename, illuminant, &cam_rgb, &xyz, 24, 1); break;
    case 2: num = test_dataset_sig (ssf_filename, illuminant, &cam_rgb, &xyz, 1000, 50); break;
    default: continue;
    }

    // evaluate test set on profile
    xyz_p = malloc(sizeof(float)*3*num);
    // TODO: command line switch or only evaluate if the lut/dcp files are found:
#if 0
    double Ta = 2856.0, Tb = 6504.0;
    // if(profile_name)
    eval_dcp (profile_name, Ta, Tb, T, num, cam_rgb, xyz_p);
#else
    // if(lut_name)
    eval_clut(lut_name, T, num, cam_rgb, xyz_p);
#endif

#if 1 // correct brightness and wb at whitest patch we find in the first set
    float wb[3];
    if(set == 0)
    {
      int whitest = find_whitest(xyz, xyz_p, num);
      wb[0] = xyz[3*whitest+0]/xyz_p[3*whitest+0];
      wb[1] = xyz[3*whitest+1]/xyz_p[3*whitest+1];
      wb[2] = xyz[3*whitest+2]/xyz_p[3*whitest+2];
    }
    // all else going well this is just to match exposure:
    // fprintf(stderr, "corrective wb %g %g %g\n", wb[0], wb[1], wb[2]);
    for(int i=0;i<num;i++)
      for(int k=0;k<3;k++)
        xyz_p[3*i+k] *= wb[k];
#endif

    // output report
    if(set == 2)
    {
      char filename[256];
      snprintf(filename, sizeof(filename), "%s-gamut.dat", model);
      FILE *f = fopen(filename, "wb");
      if(f)
      {
        for(int i=0;i<num;i++)
        { // output a few samples to show gamut
          double b = cam_rgb[3*i+0] + cam_rgb[3*i+1] + cam_rgb[3*i+2];
          double xy[] = {cam_rgb[3*i+0] / b, cam_rgb[3*i+2] / b};
          double rec2020[3], ref[3] = {xyz[3*i+0], xyz[3*i+1], xyz[3*i+2]};
          mat3_mulv(xyz_to_rec2020, ref, rec2020);
          b = rec2020[0] + rec2020[1] + rec2020[2];
          tri2quad(xy, xy+1);
          fprintf(f, "%g %g %g %g %g\n", xy[0], xy[1], rec2020[0]/b, rec2020[1]/b, rec2020[2]/b);
        }
        fclose(f);
      }
    }
    else if(print_extra) for(int i=0;i<num;i++)
    { // output something suitable for gnuplot
      float err = cie_de76(xyz+3*i, xyz_p+3*i);
      const double b = cam_rgb[3*i+0] + cam_rgb[3*i+1] + cam_rgb[3*i+2];
      double xy[] = {cam_rgb[3*i+0] / b, cam_rgb[3*i+2] / b};
      tri2quad(xy, xy+1);
      if(set == 0)
        fprintf(stdout, "%c%02d %g %g %g\n", 'A'+(i/6), 1+(i%6), err, xy[0], xy[1]);
      else
        fprintf(stdout, "X%02d %g %g %g\n", i, err, xy[0], xy[1]);
    }
    else for(int i=0;i<num;i++)
    {
      float err = cie_de76(xyz+3*i, xyz_p+3*i);
      if(set == 0)
        fprintf(stdout, "patch %c%02d %g\n", 'A'+(i/6), 1+(i%6), err);
      else
        fprintf(stdout, "patch X%02d %g\n", i, err);
      // TODO: nicer html/sort values/output max
    }
    free(xyz_p);
    free(cam_rgb);
    free(xyz);
  }

  exit(0);
}
