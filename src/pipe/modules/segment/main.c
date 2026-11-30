#include "modules/api.h"
#include "denox_nseg.h"
#include "denox_gseg.h"
#include "denox_iseg.h"
#include "denox_aseg.h"

#define NET_WD 384
#define NET_HT 384
#define NET_OUT 192 // logits grid
#define NET_CH 10   // people, sky, vegetation, water, mountain, ground, building, subject,
                    // artificial ground, clothing

typedef enum arch_t
{
  s_arch_auto    = 0,
  s_arch_generic = 1,
  s_arch_nvidia  = 2,
  s_arch_intel   = 3,
  s_arch_amd     = 4,
  s_arch_cnt     = 5,
} arch_t;

static inline arch_t
get_model(dt_module_t *mod)
{
  int pid_arch  = dt_module_get_param(mod->so, dt_token("arch"));
  int par_arch  = dt_module_param_int(mod, pid_arch)[0];
  if(par_arch < s_arch_auto || par_arch >= s_arch_cnt) par_arch = s_arch_generic;
  if(par_arch == s_arch_auto)
  {
    if     (qvk.vendorID == s_qvk_vendorid_nvidia) par_arch = s_arch_nvidia; // nvidia
    else if(qvk.vendorID == s_qvk_vendorid_amd)    par_arch = s_arch_amd;    // amd
    else if(qvk.vendorID == s_qvk_vendorid_intel)  par_arch = s_arch_intel;  // intel
    else par_arch = s_arch_generic; // uhm, sorry.
  }
  // intel network: 8x16x16 coopmat, fixed subgroup sizes
  if(par_arch == s_arch_intel && !(qvk_has_coopmat(8, 16, 16) && qvk.subgroup_size_control_supported))
    par_arch = s_arch_generic;
  if(par_arch != s_arch_intel && !qvk.coopmat_supported) par_arch = s_arch_generic;
  return par_arch;
}

dt_graph_run_t
check_params(
    dt_module_t *mod,
    uint32_t     parid,
    uint32_t     num,
    void        *oldval)
{
  const int pid = dt_module_get_param(mod->so, dt_token("arch"));
  const int val = dt_module_param_int(mod, pid)[0];
  if(parid == pid) // arch changed
    if(*(int*)oldval != val) 
      return s_graph_run_all;
  return 0;
}

int read_source(dt_module_t *mod, void *mapped, dt_read_source_params_t *p)
{
  const arch_t arch = get_model(mod);
  switch(arch)
  {
    case s_arch_generic: return denox_read_source_gseg(mod, mapped, p);
    case s_arch_intel:   return denox_read_source_iseg(mod, mapped, p);
    case s_arch_amd:     return denox_read_source_aseg(mod, mapped, p);
    case s_arch_nvidia : return denox_read_source_nseg(mod, mapped, p);
    default: return 1;
  }
}

void create_nodes(dt_graph_t *graph, dt_module_t *module)
{
  const dt_roi_t input_roi = module->connector[0].roi;
  const dt_roi_t input_ssbo_roi = { .wd = NET_WD * NET_HT * 3, .ht = 1 };
  if(read_source(module, 0, 0)) // check weights file
    return dt_connector_bypass(graph, module, 0, 1);

  // resample to the network resolution, write a contiguous hwc ssbo
  const int pc_in[] = { NET_WD, NET_HT }, pc_out[] = { NET_OUT, NET_OUT, NET_CH };
  const int input = dt_node_add(
      graph, module, "segment", "input", NET_WD, NET_HT, 1, sizeof(pc_in), pc_in, 2,
      "input",  "read",  "rgba", "*",   dt_no_roi,
      "output", "write", "ssbo", "f16", &input_ssbo_roi);

  // convert the logits of the chosen channel to a mask at input resolution
  const int output = dt_node_add(
      graph, module, "segment", "output", input_roi.wd, input_roi.ht, 1, sizeof(pc_out), pc_out, 2,
      "input",  "read",  "ssbo", "f16", dt_no_roi,
      "output", "write", "y",    "f16", &input_roi);

  const int beg = graph->num_nodes;
  const arch_t arch = get_model(module);
  switch(arch)
  {
    case s_arch_generic:
      denox_create_nodes_gseg(graph, module, input, "output", output, "input");
      for(int i=beg;i<graph->num_nodes;i++) graph->node[i].required_subgroup_size = 32;
      break;
    case s_arch_intel:
      denox_create_nodes_iseg(graph, module, input, "output", output, "input");
      break;
    case s_arch_amd:
      denox_create_nodes_aseg(graph, module, input, "output", output, "input");
      break;
    case s_arch_nvidia:
      denox_create_nodes_nseg(graph, module, input, "output", output, "input");
      break;
    default:
      return dt_connector_bypass(graph, module, 0, 1);
  }

  dt_connector_copy(graph, module, 0, input,  0);
  dt_connector_copy(graph, module, 1, output, 1);
}
