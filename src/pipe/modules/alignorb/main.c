/*
 * Image alignment module with ORB features.
 * This module aligns an image to a reference image.
 * It detects ORB features in the two feature images on the GPU: oriented FAST
 * keypoints and rotated BRIEF descriptors. The method follows OpenCV and the
 * paper of Rublee, Rabaud, Konolige and Bradski (ICCV 2011).
 * It matches the features, and fits an affine matrix or a homography with RANSAC.
 * Then it warps the input image with the matrix.
 */

#include "modules/api.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

#define ORB_LEVELS  8
#define ORB_BORDER  31
#define ORB_FACTOR  1.2f
#define CAND_MAX    32768
#define CAND_STRIDE 4
#define SEL_STRIDE  8
#define DESC_WORDS  8
#define FEAT_STRIDE (SEL_STRIDE + DESC_WORDS)
#define MAX_FEAT    1024
#define XFORM_SIZE  13 // valid, inliers, matches, pad and 9 floats of the matrix

// Connectors of the module.
#define C_INPUT  0 // the image that the module warps
#define C_OUTPUT 1 // the warped image
#define C_SRC    2 // the image that the module aligns. The features come from this image.
#define C_DST    3 // the reference image. The features come from this image.

// The number of threads for a one dimensional shader with 'ls' threads in each work group.
#define WG(n, ls) ((((n) + (ls) - 1) / (ls)) * DT_LOCAL_SIZE_X)

// Uniform parameters. The layout must match params_t in orb.glsl.
typedef struct shader_params_t
{
  int   fast;
  float ratio;
  float rthresh;
  int   maxfeat;
  int   model;
  int   pad[3];
  int   dim[2][4];               // size of the images: x, y
  int   lvl[2][ORB_LEVELS][4];   // for each level: x size, y size, offset in the pyramid buffer
  int   quota[2][4];             // number of features for each level
} shader_params_t;

// Push constants of the feature shaders. The layout must match push_t in the shaders.
typedef struct img_pc_t
{
  int img; // 0 for the reference image, 1 for the image that the module aligns
} img_pc_t;

// Push constants of the warp. The layout must match push_t in align.comp.
typedef struct align_pc_t
{
  int dst[2]; // size of the reference image
  int src[2]; // size of the image that the shader warps
} align_pc_t;

static int
param_int(
    dt_module_t *module,
    const char  *name)
{
  return dt_module_param_int(module, dt_module_get_param(module->so, dt_token(name)))[0];
}

static float
param_float(
    dt_module_t *module,
    const char  *name)
{
  return dt_module_param_float(module, dt_module_get_param(module->so, dt_token(name)))[0];
}

// Compute the sizes of the levels of the pyramid for one image.
// The pyramid starts at the size of the image, reduced so that the longer side is not larger than maxdim.
// Each level is smaller by the factor 1.2. This is the default of OpenCV.
// A level that is too small for the border does not have features. It gets the size zero.
// Return the number of levels that are in use, and the number of floats in the pyramid buffer.
static int
compute_levels(
    const dt_roi_t *roi,
    const int       maxdim,
    int             lvl[ORB_LEVELS][4],
    int            *total)
{
  const int   m = roi->wd > roi->ht ? roi->wd : roi->ht;
  const float r = m > maxdim ? (float)maxdim / m : 1.0f;
  int nl = 0, sum = 0;
  memset(lvl, 0, sizeof(int) * 4 * ORB_LEVELS);
  for(int l = 0; l < ORB_LEVELS; l++)
  {
    const float k  = r / powf(ORB_FACTOR, (float)l);
    const int   wd = (int)(roi->wd * k + 0.5f);
    const int   ht = (int)(roi->ht * k + 0.5f);
    if(wd < 2 * ORB_BORDER + 8 || ht < 2 * ORB_BORDER + 8) continue;
    lvl[l][0] = wd;
    lvl[l][1] = ht;
    lvl[l][2] = sum;
    sum += wd * ht;
    nl = l + 1;
  }
  *total = sum;
  return nl;
}

// Distribute the features to the levels. The quotas decrease with a geometric series.
// This gives the same density of features on all levels. The sum of the quotas is maxfeat.
static void
compute_quota(
    const int nl,
    const int maxfeat,
    int       quota[2][4])
{
  memset(quota, 0, sizeof(int) * 8);
  if(nl < 1) return;
  const float f = 1.0f / ORB_FACTOR;
  const float first = maxfeat * (1.0f - f) / (1.0f - powf(f, (float)nl));
  int sum = 0;
  for(int l = 0; l < nl; l++)
  {
    int q = (l == nl - 1) ? maxfeat - sum : (int)(first * powf(f, (float)l) + 0.5f);
    q = CLAMP(q, 0, maxfeat - sum);
    quota[l >> 2][l & 3] = q;
    sum += q;
  }
}

// Compute the pyramid layout and the quotas of both images.
// Return 0 if one of the images is too small.
static int
compute_geo(
    dt_module_t     *module,
    shader_params_t *p,
    int              total[2])
{
  const int maxfeat = CLAMP(param_int(module, "maxfeat"), 8, MAX_FEAT);
  const int maxdim  = CLAMP(param_int(module, "maxdim"), 128, 8192);
  const dt_roi_t roi[2] = {module->connector[C_DST].roi, module->connector[C_SRC].roi};
  int nl[2];
  for(int i = 0; i < 2; i++)
  {
    p->dim[i][0] = roi[i].wd;
    p->dim[i][1] = roi[i].ht;
    nl[i] = compute_levels(roi + i, maxdim, p->lvl[i], total + i);
  }
  compute_quota(nl[0] < nl[1] ? nl[0] : nl[1], maxfeat, p->quota);
  return nl[0] > 0 && nl[1] > 0;
}

void
modify_roi_out(
    dt_graph_t  *graph,
    dt_module_t *module)
{
  module->connector[C_OUTPUT].roi = module->connector[C_INPUT].roi;
}

void
modify_roi_in(
    dt_graph_t  *graph,
    dt_module_t *module)
{
  // the image that the module warps has the size of the output
  const dt_roi_t out = module->connector[C_OUTPUT].roi;
  module->connector[C_INPUT].roi = out;
  // the images for the features keep their own size. they get the same scale as the output.
  const float sx = out.full_wd ? (float)out.wd / out.full_wd : 1.0f;
  const float sy = out.full_ht ? (float)out.ht / out.full_ht : 1.0f;
  for(int c = C_SRC; c <= C_DST; c++)
  {
    dt_roi_t *r = &module->connector[c].roi;
    if(r->full_wd == 0 || r->full_ht == 0) continue; // this input is not connected
    r->wd     = (uint32_t)(r->full_wd * sx + 0.5f);
    r->ht     = (uint32_t)(r->full_ht * sy + 0.5f);
    r->marker = s_roi_mark_soft_bck;
  }
}

dt_graph_run_t
check_params(
    dt_module_t *module,
    uint32_t     parid,
    uint32_t     num,
    void        *oldval)
{
  const dt_token_t name = module->so->param[parid]->name;
  // these parameters change the size of the buffers
  if(name == dt_token("maxfeat") || name == dt_token("maxdim"))
    return s_graph_run_all;
  return s_graph_run_record_cmd_buf; // minimal parameter upload to uniforms
}

void
commit_params(
    dt_graph_t  *graph,
    dt_module_t *module)
{
  shader_params_t *p = (shader_params_t *)module->committed_param;
  memset(p, 0, sizeof(*p));
  int total[2];
  compute_geo(module, p, total);
  p->fast    = CLAMP(param_int(module, "fast"), 1, 100);
  p->ratio   = param_float(module, "ratio");
  p->rthresh = param_float(module, "rthresh");
  p->maxfeat = CLAMP(param_int(module, "maxfeat"), 8, MAX_FEAT);
  p->model   = param_int(module, "model");
}

int
init(dt_module_t *mod)
{
  mod->committed_param_size = sizeof(shader_params_t);
  return 0;
}

// Add the nodes that compute the ORB features of one input image.
// Return the id of the last node. Its connector 2 is the feature buffer.
// The feature buffer has one uint count, followed by the records of the features.
// Each record has the keypoint (x, y, size, response, angle, level, x and y on the level)
// and the descriptor with 8 words of 32 bits.
static int
add_orb_nodes(
    dt_graph_t            *graph,
    dt_module_t           *module,
    const int              cid,   // connector of the module that has the image
    const int              img,   // 0 for the reference image, 1 for the image that the module aligns
    const shader_params_t *p,
    const int              total, // number of values in the pyramid buffer
    const int              maxfeat)
{
  const img_pc_t pc = {.img = img};
  const int *pcd = (const int *)&pc;
  const int wd = p->lvl[img][0][0];
  const int ht = p->lvl[img][0][1];
  const dt_roi_t pyr_roi  = {.wd = total, .ht = 1};
  const dt_roi_t cand_roi = {.wd = 1 + CAND_MAX * CAND_STRIDE, .ht = 1};
  const dt_roi_t sel_roi  = {.wd = 1 + maxfeat * SEL_STRIDE, .ht = 1};
  const dt_roi_t feat_roi = {.wd = 1 + maxfeat * FEAT_STRIDE, .ht = 1};

  const int id_pyr = dt_node_add(graph, module, "alignorb", "pyramid",
      wd, ht, ORB_LEVELS, sizeof(pc), pcd, 2,
      "input", "read",  "rgba", "*",   dt_no_roi,
      "pyr",   "write", "ssbo", "f32", &pyr_roi);
  const int id_nms = dt_node_add(graph, module, "alignorb", "nms",
      wd, ht, ORB_LEVELS, sizeof(pc), pcd, 2,
      "pyr",  "read",  "ssbo", "f32", dt_no_roi,
      "cand", "write", "ssbo", "u32", &cand_roi);
  const int id_sel = dt_node_add(graph, module, "alignorb", "select",
      128, 256, 1, sizeof(pc), pcd, 2,
      "cand", "read",  "ssbo", "u32", dt_no_roi,
      "sel",  "write", "ssbo", "u32", &sel_roi);
  const int id_desc = dt_node_add(graph, module, "alignorb", "describe",
      maxfeat * DT_LOCAL_SIZE_X, DT_LOCAL_SIZE_Y, 1, sizeof(pc), pcd, 3,
      "pyr",  "read",  "ssbo", "f32", dt_no_roi,
      "sel",  "read",  "ssbo", "u32", dt_no_roi,
      "feat", "write", "ssbo", "u32", &feat_roi);

  dt_connector_copy(graph, module, cid, id_pyr, 0);
  CONN(dt_node_connect(graph, id_pyr, 1, id_nms,  0));
  CONN(dt_node_connect(graph, id_pyr, 1, id_desc, 0));
  CONN(dt_node_connect(graph, id_nms, 1, id_sel,  0));
  CONN(dt_node_connect(graph, id_sel, 1, id_desc, 1));
  graph->node[id_nms].connector[1].flags |= s_conn_clear; // the candidate counter starts at zero
  return id_desc;
}

void
create_nodes(
    dt_graph_t  *graph,
    dt_module_t *module)
{
  if(!dt_connected(module->connector + C_SRC) || !dt_connected(module->connector + C_DST))
  { // there is nothing to align
    dt_connector_bypass(graph, module, C_INPUT, C_OUTPUT);
    return;
  }
  shader_params_t p;
  int total[2];
  if(!compute_geo(module, &p, total))
  { // the image is too small for the largest filter
    snprintf(module->graph->gui_msg_buf, sizeof(module->graph->gui_msg_buf),
        "alignorb: the images are too small");
    module->graph->gui_msg = module->graph->gui_msg_buf;
    dt_connector_bypass(graph, module, C_INPUT, C_OUTPUT);
    return;
  }
  const int maxfeat = CLAMP(param_int(module, "maxfeat"), 8, MAX_FEAT);
  const dt_roi_t roi_ref = module->connector[C_DST].roi;
  const dt_roi_t roi_tgt = module->connector[C_SRC].roi;
  const dt_roi_t roi_out = module->connector[C_OUTPUT].roi;

  const dt_roi_t mt_roi = {.wd = maxfeat, .ht = 1};
  const dt_roi_t h_roi  = {.wd = XFORM_SIZE, .ht = 1};

  const int id_ref = add_orb_nodes(graph, module, C_DST, 0, &p, total[0], maxfeat);
  const int id_tgt = add_orb_nodes(graph, module, C_SRC, 1, &p, total[1], maxfeat);

  const int id_match = dt_node_add(graph, module, "alignorb", "match",
      WG(maxfeat, 64), DT_LOCAL_SIZE_Y, 1, 0, 0, 3,
      "ref",   "read",  "ssbo", "u32", dt_no_roi,
      "tgt",   "read",  "ssbo", "u32", dt_no_roi,
      "match", "write", "ssbo", "u32", &mt_roi);
  const int id_solve = dt_node_add(graph, module, "alignorb", "solve",
      DT_LOCAL_SIZE_X, DT_LOCAL_SIZE_Y, 1, 0, 0, 4,
      "ref",   "read",  "ssbo", "u32", dt_no_roi,
      "tgt",   "read",  "ssbo", "u32", dt_no_roi,
      "match", "read",  "ssbo", "u32", dt_no_roi,
      "h",     "write", "ssbo", "u32", &h_roi);

  CONN(dt_node_connect(graph, id_ref,   2, id_match, 0));
  CONN(dt_node_connect(graph, id_tgt,   2, id_match, 1));
  CONN(dt_node_connect(graph, id_ref,   2, id_solve, 0));
  CONN(dt_node_connect(graph, id_tgt,   2, id_solve, 1));
  CONN(dt_node_connect(graph, id_match, 2, id_solve, 2));

  const align_pc_t apc = {
    .dst = {roi_ref.wd, roi_ref.ht},
    .src = {roi_tgt.wd, roi_tgt.ht},
  };
  const int id_align = dt_node_add(graph, module, "alignorb", "align",
      roi_out.wd, roi_out.ht, 1, sizeof(apc), (const int *)&apc, 3,
      "input",  "read",  "rgba", "*",   dt_no_roi,
      "output", "write", "rgba", "*",   &roi_out,
      "h",      "read",  "ssbo", "u32", dt_no_roi);

  CONN(dt_node_connect(graph, id_solve, 3, id_align, 2));
  dt_connector_copy(graph, module, C_INPUT,  id_align, 0);
  dt_connector_copy(graph, module, C_OUTPUT, id_align, 1);
  graph->node[id_align].connector[0].flags |= s_conn_smooth; // sample the input with bilinear filtering
}
