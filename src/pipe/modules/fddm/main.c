#include "modules/api.h"
#include "fddm.h"

#include <math.h>
#include <string.h>

static float strength(dt_module_t *module, dt_token_t name)
{
  return CLAMP(dt_module_param_float(module, dt_module_get_param(module->so, name))[0], 0.0f, 1.0f);
}

typedef struct committed_t
{
  float   wb[4];
  float   gz[8];
  float   noise[4];
  float   dn[4];
}
committed_t;
_Static_assert(FDDM_RZ < 8, "the taps must hold the radius");
_Static_assert(
    FDDM_CL_WORDS(FDDM_TX, FDDM_TY) <=
      FDDM_SB_WORDS(FDDM_TX, FDDM_TY, FDDM_BAYER_NHF, FDDM_BAYER_NK, FDDM_RE_BAYER) &&
    FDDM_CL_WORDS(FDDM_TX, FDDM_TY) <=
      FDDM_SB_WORDS(FDDM_TX, FDDM_TY, FDDM_XTRANS_NHF, FDDM_XTRANS_NK, FDDM_RE_XTRANS),
    "the colour-line step must fit the leak buffer");
_Static_assert(FDDM_RW + FDDM_RG < FDDM_RE_BAYER + FDDM_RZ && FDDM_RW + FDDM_RG < FDDM_RE_XTRANS + FDDM_RZ,
    "the guide of the slope blocks past the tile must stay inside the mosaic's border");
_Static_assert(FDDM_TX % 2 == 0 && FDDM_TY % 2 == 0,
    "slopes on the even pixels, one invocation per 2x2 block");
_Static_assert(3*FDDM_TX*FDDM_TY <= FDDM_SE_WORDS(FDDM_TX, FDDM_TY, FDDM_BAYER_NK, FDDM_RE_BAYER),
    "the half resolution output must fit the guide buffer");
_Static_assert(
    FDDM_SEP_BYTES(FDDM_XTRANS_NHF, FDDM_XTRANS_NK, FDDM_RE_XTRANS) <= 32768 &&
    FDDM_SEP_BYTES(FDDM_BAYER_NHF, FDDM_BAYER_NK, FDDM_RE_BAYER) <= 32768,
    "the separation must fit in 32 KB of shared memory: "
    "some gpus have no more, and beyond it the x-trans separation "
    "takes 50% longer on intel lunar lake");

int init(dt_module_t *mod)
{
  mod->committed_param_size = sizeof(committed_t);
  return 0;
}

void commit_params(dt_graph_t *graph, dt_module_t *module)
{
  committed_t *c = (committed_t *)module->committed_param;
  memset(c, 0, sizeof(*c));
  const dt_image_params_t *img_param = dt_module_get_input_img_param(graph, module, dt_token("input"));
  if(img_param)
  {
    for(int k=0;k<4;k++) c->wb[k] = img_param->whitebalance[k];
    c->noise[0] = img_param->noise_a;
    c->noise[1] = img_param->noise_b;
  }

  // the colour low-pass: a gaussian whose bandwidth is chroma times the distance to the
  // nearest carrier
  const float carrier = img_param && img_param->filters == 9u ? 1.0f/3.0f : 0.5f;
  const float chroma = carrier *
    dt_module_param_float(module, dt_module_get_param(module->so, dt_token("chroma")))[0];
  const float sigma = 1.0f / (2.0f * (float)M_PI * fmaxf(chroma, 1e-6f));
  const int r = (int)fminf(ceilf(3.0f*sigma), (float)FDDM_RZ);
  float sum = 0.0f;
  for(int i=0;i<=r;i++)
  {
    c->gz[i] = expf(-(float)(i*i) / (2.0f*sigma*sigma));
    sum += (i ? 2.0f : 1.0f) * c->gz[i];
  }
  for(int i=0;i<=r;i++) c->gz[i] /= sum;
  c->dn[0] = strength(module, dt_token("lumadn"));
  c->dn[1] = strength(module, dt_token("coldn"));
}

void modify_roi_in(
    dt_graph_t  *graph,
    dt_module_t *module)
{
  dt_roi_t *ri = &module->connector[0].roi;
  ri->wd = ri->full_wd;
  ri->ht = ri->full_ht;
  ri->marker = s_roi_mark_hard_bck;
}

void modify_roi_out(
    dt_graph_t  *graph,
    dt_module_t *module)
{
  dt_roi_t *ri = &module->connector[0].roi;
  dt_roi_t *ro = &module->connector[1].roi;
  const int block  = module->img_param.filters == 9u ? 3 : 2;
  const float scale = ro->full_wd > 0 ? (float)ri->full_wd/(float)ro->full_wd : 1.0f;
  ro->marker = ri->marker;
  if(scale >= 1.5*block)
  { // half size
    ro->full_wd = (ri->full_wd+1)/2;
    ro->full_ht = (ri->full_ht+1)/2;
    ro->marker = s_roi_mark_soft_fwd; // this might be overwritten
  }
  else
  {
    ro->full_wd = ri->full_wd;
    ro->full_ht = ri->full_ht;
  }
  module->img_param.filters = 0u; // after we're done there won't be any more mosaic
}

dt_graph_run_t
check_params(
    dt_module_t *module,
    uint32_t     parid,
    uint32_t     num,
    void        *oldval)
{
  if(parid == dt_module_get_param(module->so, dt_token("lumadn")) ||
     parid == dt_module_get_param(module->so, dt_token("coldn")))
  {
    const float oldv = *(float*)oldval, newv = dt_module_param_float(module, parid)[0];
    if((oldv > 0.0f) != (newv > 0.0f)) return s_graph_run_all;
  }
  return s_graph_run_record_cmd_buf; // just upload the new parameters
}

static const dt_roi_t roi_1 = { .wd = 1, .ht = 1, .full_wd = 1, .full_ht = 1 };

// one pixel per n x n block
static dt_roi_t div_roi(dt_roi_t r, int n)
{
  r.wd = (r.wd + n - 1)/n; r.ht = (r.ht + n - 1)/n;
  r.full_wd = (r.full_wd + n - 1)/n; r.full_ht = (r.full_ht + n - 1)/n;
  return r;
}

// a node's output connector
typedef struct dn_img_t { int id; const char *c; } dn_img_t;

// what the graph looks like for this input and these parameters
typedef struct fddm_plan_t
{
  dt_graph_t  *graph;
  dt_module_t *module;
  int xtrans;    // else bayer
  int noise;     // noise values available
  int dn;        // denoising and the clipped-shadow correction
  int lumadn;    // luminance denoising on
  dt_roi_t roi;  // full resolution
  dt_roi_t roi2; // half resolution
  dt_roi_t roif; // one pixel per block of the colour repair
  dn_img_t tab;   // the per-frame tables
  dn_img_t flag;
}
fddm_plan_t;

static fddm_plan_t
fddm_make_plan(dt_graph_t *graph, dt_module_t *module, const dt_image_params_t *img_param)
{
  const float sl = strength(module, dt_token("lumadn"));
  const float sc = strength(module, dt_token("coldn"));
  fddm_plan_t plan = { graph, module };
  plan.xtrans = img_param->filters == 9u;
  plan.noise  = img_param->noise_a > 0.0f || img_param->noise_b > 0.0f;
  plan.dn     = plan.noise && (sl > 0.0f || sc > 0.0f);
  plan.lumadn = sl > 0.0f;
  plan.roi    = module->connector[0].roi;
  plan.roi2   = div_roi(plan.roi, 2);
  plan.roif   = div_roi(plan.roi, FDDM_FB);
  return plan;
}

static void
node_connect(const fddm_plan_t *g, dn_img_t from, int id, const char *c)
{
  CONN(dt_node_connect_named(g->graph, from.id, from.c, id, c));
}

#define DN_TILES(roi) \
    DT_LOCAL_SIZE_X*(((roi)->wd + FDDM_RTX - 1)/FDDM_RTX), \
    DT_LOCAL_SIZE_Y*(((roi)->ht + FDDM_RTY - 1)/FDDM_RTY), 1

// edge-avoiding blur of colour scale j, also written at half resolution if roi_half is set
static dn_img_t
dn_blur(
    const fddm_plan_t *g, dn_img_t in, int step, int j,
    const dt_roi_t *roi, const dt_roi_t *roi_half)
{
  const int pc[] = { step, j, roi_half != 0 };
  const int id = dt_node_add(g->graph, g->module, "fddm", g->xtrans ? "fddm_xdb" : "fddm_bdb",
      roi->wd, roi->ht, 1, sizeof(pc), pc, 4,
      "input",  "read",  "rgba", "f16", dt_no_roi,
      "output", "write", "rgba", "f16", roi,
      "half",   "write", "rgba", "f16", roi_half ? roi_half : &roi_1,
      "tab",    "read",  "rgba", "f32", dt_no_roi);
  node_connect(g, in, id, "input");
  node_connect(g, g->tab, id, "tab");
  return (dn_img_t){ id, "output" };
}

// colour: shrink c0 - c1 at scale j and add the coarser change crs. runs a pilot pass first
static dn_img_t
dn_shrink(
    const fddm_plan_t *g, dn_img_t c0, dn_img_t c1, dn_img_t crs,
    int j, int mode, const dt_roi_t *roi)
{
  dn_img_t out = { -1, 0 };
  for(int pass=0;pass<2;pass++)
  {
    const int pc[] = { j, crs.id >= 0, pass ? mode : 0 };
    const int id = dt_node_add(g->graph, g->module, "fddm", g->xtrans ? "fddm_xds" : "fddm_bds",
        DN_TILES(roi), sizeof(pc), pc, 6,
        "c0",     "read",  "rgba", "f16", dt_no_roi,
        "c1",     "read",  "rgba", "f16", dt_no_roi,
        "coarse", "read",  "rgba", "f16", dt_no_roi,
        "pilot",  "read",  "rgba", "f16", dt_no_roi,
        "output", "write", "rgba", "f16", roi,
        "tab",    "read",  "rgba", "f32", dt_no_roi);
    node_connect(g, c0, id, "c0");
    node_connect(g, g->tab, id, "tab");
    node_connect(g, c1, id, "c1");
    node_connect(g, pass && crs.id >= 0 ? crs : c1, id, "coarse"); // stand-ins for unused inputs
    node_connect(g, pass ? out : c1, id, "pilot");
    out = (dn_img_t){ id, "output" };
  }
  return out;
}

// colour scales 1..np. scale j runs on grid lv[j], where its blur is still exact, and we go
// down as long as the grids are at least FDDM_DN_MIN
static dn_img_t
dn_pyramid(const fddm_plan_t *g, dn_img_t n)
{
  int lv[FDDM_DN_NP+2];
  dt_roi_t r[FDDM_DN_NP] = { g->roi2 };
  for(int j=0;j<=FDDM_DN_NP+1;j++) lv[j] = j < 3 ? 0 : j - 2;
  for(int i=1;i<FDDM_DN_NP;i++) r[i] = div_roi(r[i-1], 2);
  int np = 1;
  while(np < FDDM_DN_NP && MIN(r[lv[np+1]].wd, r[lv[np+1]].ht) >= FDDM_DN_MIN) np++;
  dn_img_t c0[FDDM_DN_NP+1], b[FDDM_DN_NP+1];
  for(int j=1;j<=np;j++)
  {
    c0[j] = j == 1 ? n : (dn_img_t){ b[j-1].id, lv[j] > lv[j-1] ? "half" : "output" };
    const dt_roi_t *half = j < np && lv[j+1] > lv[j] ? &r[lv[j+1]] : 0;
    b[j] = dn_blur(g, c0[j], j == 1 ? 1 : 2, j, &r[lv[j]], half);
  }
  dn_img_t crs = { -1, 0 };
  for(int j=np;j>0;j--)
    crs = dn_shrink(g, c0[j], b[j], crs, j, j == 1 ? 2 : 1, &r[lv[j]]);
  return crs;
}

// no mosaic: pass it through, or resize to the output
static void
build_rgb(dt_graph_t *graph, dt_module_t *module)
{
  if(module->connector[0].roi.wd == module->connector[1].roi.wd &&
     module->connector[0].roi.ht == module->connector[1].roi.ht)
  {
    dt_connector_bypass(graph, module, 0, 1);
    return;
  }
  const int nodeid = dt_node_add(graph, module, "resize", "main",
      module->connector[1].roi.wd, module->connector[1].roi.ht, 1, 0, 0, 2,
      "input",  "read",  "rgba", "*",    dt_no_roi,
      "output", "write", "rgba", "f16", &module->connector[1].roi);
  dt_connector_copy(graph, module, 0, nodeid, 0);
  dt_connector_copy(graph, module, 1, nodeid, 1);
}

// half size and below: use demosaic's kernel and resample the rest of the way
static void
build_halfsize(
    dt_graph_t *graph, dt_module_t *module, const dt_image_params_t *img_param, int block)
{
  dt_roi_t roi_half = module->connector[0].roi;
  roi_half.full_wd /= block;
  roi_half.full_ht /= block;
  roi_half.wd /= block;
  roi_half.ht /= block;
  int *wbi = (int *)img_param->whitebalance;
  const int pc[] = { wbi[0], wbi[1], wbi[2], wbi[3], img_param->filters };
  const int id_half = dt_node_add(graph, module, "demosaic", "halfsize",
      roi_half.wd, roi_half.ht, 1, sizeof(pc), pc, 2,
      "input",  "read",  "rggb", "*",   dt_no_roi,
      "output", "write", "rgba", "f16", &roi_half);
  dt_connector_copy(graph, module, 0, id_half, 0);
  const int id_resample = dt_node_add(graph, module, "shared", "resample",
      module->connector[1].roi.wd, module->connector[1].roi.ht, 1, 0, 0, 2,
      "input",  "read",  "rgba", "f16", dt_no_roi,
      "output", "write", "rgba", "f16", &module->connector[1].roi);
  CONN(dt_node_connect(graph, id_half, 1, id_resample, 0));
  dt_connector_copy(graph, module, 1, id_resample, 1);
}

// the per-frame tables for the separation and its noise
static int
build_tables(const fddm_plan_t *g)
{
  dt_roi_t roi_tab = { .full_wd = 6*FDDM_TAB_N, .full_ht = 6, .wd = 6*FDDM_TAB_N, .ht = 6 };
  const int pc[] = { g->dn };
  return dt_node_add(g->graph, g->module, "fddm", g->xtrans ? "fddm_xt" : "fddm_bt",
      6, 6, 1, sizeof(pc), pc, 1,
      "output", "write", "rgba", "f32", &roi_tab);
}

// the separation: writes rgb, or L and the colour for the denoising
static int
build_separation(const fddm_plan_t *g)
{
  const int pc[] = { g->dn };
  const int id_sep = dt_node_add(g->graph, g->module, "fddm", g->xtrans ? "fddm_x" : "fddm_b",
      DT_LOCAL_SIZE_X*((g->roi.wd + FDDM_TX - 1)/FDDM_TX),
      DT_LOCAL_SIZE_Y*((g->roi.ht + FDDM_TY - 1)/FDDM_TY), 1, sizeof(pc), pc, 6,
      "input",  "read",  "rggb", "*",   dt_no_roi,
      "tab",    "read",  "rgba", "f32", dt_no_roi,
      "output", "write", "rgba", "f16", g->dn ? &roi_1 : &g->roi,
      "half",   "write", "rgba", "f16", g->dn ? &g->roi2 : &roi_1,
      "lum",    "write", "r",    "f16", g->dn ? &g->roi : &roi_1,
      "col",    "write", "rg",   "f16", g->dn ? &g->roi : &roi_1);
  dt_connector_copy(g->graph, g->module, 0, id_sep, 0);
  node_connect(g, g->tab, id_sep, "tab");
  return id_sep;
}

// gate: mark the blocks where the window is brighter than one of their pixels
static int
build_gate(const fddm_plan_t *g, int id_sep)
{
  const int pc[] = { g->dn };
  const int id = dt_node_add(g->graph, g->module, "fddm", g->xtrans ? "fddm_xg" : "fddm_bg",
      g->roi2.wd, g->roi2.ht, 1, sizeof(pc), pc, 3,
      "rgbin",  "read",  "rgba", "f16", dt_no_roi,
      "lumin",  "read",  "r",    "f16", dt_no_roi,
      "flag",   "write", "r",    "f16", &g->roif);
  node_connect(g, (dn_img_t){ id_sep, "output" }, id, "rgbin");
  node_connect(g, (dn_img_t){ id_sep, "lum" }, id, "lumin");
  return id;
}

// colour repair next to bright areas
static int
build_fix(const fddm_plan_t *g, int id_sep)
{
  const int pc[] = { g->dn };
  const int id = dt_node_add(g->graph, g->module, "fddm", g->xtrans ? "fddm_xf" : "fddm_bf",
      g->roi2.wd, g->roi2.ht, 1, sizeof(pc), pc, 10,
      "input",  "read",  "rggb", "*",   dt_no_roi,
      "rgbin",  "read",  "rgba", "f16", dt_no_roi,
      "lumin",  "read",  "r",    "f16", dt_no_roi,
      "colin",  "read",  "rg",   "f16", dt_no_roi,
      "halfin", "read",  "rgba", "f16", dt_no_roi,
      "flag",   "read",  "r",    "f16", dt_no_roi,
      "output", "write", "rgba", "f16", g->dn ? &roi_1 : &g->roi,
      "lum",    "write", "r",    "f16", g->dn ? &g->roi : &roi_1,
      "col",    "write", "rg",   "f16", g->dn ? &g->roi : &roi_1,
      "half",   "write", "rgba", "f16", g->dn ? &g->roi2 : &roi_1);
  dt_connector_copy(g->graph, g->module, 0, id, 0);
  node_connect(g, (dn_img_t){ id_sep, "output" }, id, "rgbin");
  node_connect(g, (dn_img_t){ id_sep, "lum" }, id, "lumin");
  node_connect(g, (dn_img_t){ id_sep, "col" }, id, "colin");
  node_connect(g, (dn_img_t){ id_sep, "half" }, id, "halfin");
  node_connect(g, g->flag, id, "flag");
  return id;
}

// colour denoising only: L with the denoised colour
static dn_img_t
build_colour_output(const fddm_plan_t *g, int id_sep, int id_fix, dn_img_t pyr)
{
  const int id = dt_node_add(g->graph, g->module, "fddm", g->xtrans ? "fddm_xdu" : "fddm_bdu",
      DN_TILES(&g->roi), 0, 0, 7,
      "lum",    "read",  "r",    "f16", dt_no_roi,
      "col",    "read",  "rg",   "f16", dt_no_roi,
      "coarse", "read",  "rgba", "f16", dt_no_roi,
      "output", "write", "rgba", "f16", &g->roi,
      "flag",   "read",  "r",    "f16", dt_no_roi,
      "lump",   "read",  "r",    "f16", dt_no_roi,
      "colp",   "read",  "rg",   "f16", dt_no_roi);
  node_connect(g, (dn_img_t){ id_sep, "lum" }, id, "lum");
  node_connect(g, (dn_img_t){ id_sep, "col" }, id, "col");
  node_connect(g, pyr, id, "coarse");
  node_connect(g, g->flag, id, "flag");
  node_connect(g, (dn_img_t){ id_fix, "lum" }, id, "lump");
  node_connect(g, (dn_img_t){ id_fix, "col" }, id, "colp");
  return (dn_img_t){ id, "output" };
}

// luminance denoising: scale 0 is L - n0 and scale 1 is n0 - n1. the kernel that writes
// the output shrinks both using their pilots' gains
static dn_img_t
build_luminance(const fddm_plan_t *g, int id_sep, int id_fix, dn_img_t pyr)
{
  const int id_n = dt_node_add(g->graph, g->module, "fddm", g->xtrans ? "fddm_xdh" : "fddm_bdh",
      DN_TILES(&g->roi), 0, 0, 7,
      "input",  "read",  "r",    "f16", dt_no_roi,
      "half",   "read",  "rgba", "f16", dt_no_roi,
      "n0",     "write", "r",    "f16", &g->roi,
      "n1",     "write", "r",    "f16", &g->roi,
      "tab",    "read",  "rgba", "f32", dt_no_roi,
      "flag",   "read",  "r",    "f16", dt_no_roi,
      "lump",   "read",  "r",    "f16", dt_no_roi);
  node_connect(g, (dn_img_t){ id_sep, "lum" }, id_n, "input");
  node_connect(g, (dn_img_t){ id_fix, "half" }, id_n, "half");
  node_connect(g, g->tab, id_n, "tab");
  node_connect(g, g->flag, id_n, "flag");
  node_connect(g, (dn_img_t){ id_fix, "lum" }, id_n, "lump");
  const int id = dt_node_add(g->graph, g->module, "fddm", g->xtrans ? "fddm_xdl" : "fddm_bdl",
      DN_TILES(&g->roi), 0, 0, 11,
      "lum",    "read",  "r",    "f16", dt_no_roi,
      "n0",     "read",  "r",    "f16", dt_no_roi,
      "n1",     "read",  "r",    "f16", dt_no_roi,
      "half",   "read",  "rgba", "f16", dt_no_roi,
      "col",    "read",  "rg",   "f16", dt_no_roi,
      "coarse", "read",  "rgba", "f16", dt_no_roi,
      "output", "write", "rgba", "f16", &g->roi,
      "tab",    "read",  "rgba", "f32", dt_no_roi,
      "flag",   "read",  "r",    "f16", dt_no_roi,
      "lump",   "read",  "r",    "f16", dt_no_roi,
      "colp",   "read",  "rg",   "f16", dt_no_roi);
  node_connect(g, (dn_img_t){ id_sep, "lum" }, id, "lum");
  node_connect(g, (dn_img_t){ id_n, "n0" }, id, "n0");
  node_connect(g, (dn_img_t){ id_n, "n1" }, id, "n1");
  node_connect(g, (dn_img_t){ id_fix, "half" }, id, "half");
  node_connect(g, (dn_img_t){ id_sep, "col" }, id, "col");
  node_connect(g, pyr, id, "coarse");
  node_connect(g, g->tab, id, "tab");
  node_connect(g, g->flag, id, "flag");
  node_connect(g, (dn_img_t){ id_fix, "lum" }, id, "lump");
  node_connect(g, (dn_img_t){ id_fix, "col" }, id, "colp");
  return (dn_img_t){ id, "output" };
}

// index of a node's connector, by name
static int
conn_id(const fddm_plan_t *g, int id, const char *c)
{
  const dt_token_t t = dt_token(c);
  for(int k=0;k<g->graph->node[id].num_connectors;k++)
    if(g->graph->node[id].connector[k].name == t) return k;
  assert(0 && "no such connector");
  return -1;
}

// connect to the module output, resampling if its size is fixed
static void
build_output(const fddm_plan_t *g, dn_img_t out)
{
  dt_roi_t *roi = &g->module->connector[1].roi;
  if(!(roi->marker & s_roi_mark_hard) || (roi->wd == g->roi.wd && roi->ht == g->roi.ht))
  {
    dt_connector_copy(g->graph, g->module, 1, out.id, conn_id(g, out.id, out.c));
    return;
  }
  const int id_resample = dt_node_add(g->graph, g->module, "shared", "resample",
      roi->wd, roi->ht, 1, 0, 0, 2,
      "input",  "read",  "rgba", "f16", dt_no_roi,
      "output", "write", "rgba", "f16", roi);
  node_connect(g, out, id_resample, "input");
  dt_connector_copy(g->graph, g->module, 1, id_resample, 1);
}

void
create_nodes(
    dt_graph_t  *graph,
    dt_module_t *module)
{
  const dt_image_params_t *img_param = dt_module_get_input_img_param(graph, module, dt_token("input"));
  if(!img_param) return; // must have disconnected input somewhere
  if(!img_param->filters)
  {
    build_rgb(graph, module);
    return;
  }

  const int block = img_param->filters == 9u ? 3 : 2;
  module->img_param.filters = 0u; // after we're done there won't be any more mosaic
  const float scale = (float)module->connector[0].roi.wd/(float)module->connector[1].roi.wd;
  if(scale >= 1.5*block)
  {
    build_halfsize(graph, module, img_param, block);
    return;
  }

  fddm_plan_t plan = fddm_make_plan(graph, module, img_param);
  plan.tab = (dn_img_t){ build_tables(&plan), "output" };
  const int id_sep = build_separation(&plan);
  if(!plan.noise)
  { // without noise values the repair can't tell a dark pixel from noise
    build_output(&plan, (dn_img_t){ id_sep, "output" });
    return;
  }
  plan.flag = (dn_img_t){ build_gate(&plan, id_sep), "flag" };
  const int id_fix = build_fix(&plan, id_sep);
  dn_img_t out = { id_fix, "output" };
  if(plan.dn)
  { // colour on a pyramid. luminance denoising works on scales 0 and 1 at full res and adds the
    // pyramid's coarser luminance and the shadow brightness.
    const dn_img_t pyr = dn_pyramid(&plan, (dn_img_t){ id_fix, "half" });
    out = plan.lumadn ? build_luminance(&plan, id_sep, id_fix, pyr)
                      : build_colour_output(&plan, id_sep, id_fix, pyr);
  }
  build_output(&plan, out);
}
