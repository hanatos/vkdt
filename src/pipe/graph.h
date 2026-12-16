#pragma once
#include "node.h"
#include "module.h"
#include "alloc.h"
#include "raytrace.h"
#include "db/stringpool-fwd.h"

// create nodes requires roi requires alloc requires upload source
typedef uint32_t dt_graph_run_t;
typedef struct dt_graph_display_images_t dt_graph_display_images_t;

typedef struct dt_connector_image_t
{
  uint64_t             offset, size;   // actual memory position during the time it is valid
  uint64_t             plane1_offset;  // yuv buffers need the offset to the chroma plane
  uint32_t             wd, ht;         // if non zero, these are the varying dimensions of image arrays
  uint32_t             mip_levels;     // number of mip map levels, if any (mostly zero)
  int                  nid_last_ref;   // nodeid in topological sort that uses this buffer last (can be freed/aliased after this)
  dt_vkmem_t          *mem;            // used for alloc/free during graph traversal
  VkImage              image;          // vulkan image object
  VkImageView          image_view;
  VkImageView          mipmap_views[14];
  VkImageLayout        layout;
  VkBuffer             buffer;         // in case this is a storage buffer
}
dt_connector_image_t;

typedef struct dt_graph_query_t
{
  uint32_t     max;
  uint32_t     cnt;
  VkQueryPool  pool;
  uint64_t    *pool_results;
  dt_token_t  *name;
  dt_token_t  *kernel;
  float        last_frame_duration; // for convenience the last frame time in milliseconds
}
dt_graph_query_t;

typedef struct dt_graph_memory_t
{
  dt_vkalloc_t    heap;
  VkDeviceMemory  vkmem;
  VkDeviceSize    vkmem_size;
  uint32_t        memory_type;
  uint8_t         persistent;
  uint8_t         low_32bit_offsets;
}
dt_graph_memory_t;

typedef struct dt_graph_memory_request_t
{
  VkMemoryPropertyFlags required_flags;
  VkMemoryPropertyFlags preferred_flags;
  VkMemoryPropertyFlags avoid_flags;
  uint8_t               persistent;
  uint8_t               low_32bit_offsets;
}
dt_graph_memory_request_t;

typedef struct dt_graph_released_t
{ // vulkan objects the runs submitted until value may still use
  VkImage        image;
  VkImageView    view;
  VkBuffer       buffer;
  VkDeviceMemory mem;
  uint64_t       value;
}
dt_graph_released_t;

#define DT_GRAPH_MAX_MEMORY_ARENAS (VK_MAX_MEMORY_TYPES * 5)
#define DT_GRAPH_CACHE_MAX 16

// the graph is stored as list of modules and list of nodes.
// these have connectors with detailed buffer information which
// also hold the id to the other connected module or node. thus,
// there is no need for an explicit list of connections.
//
// one graph is run by one thread, so it encapsulates all necessary
// multithreading things for the vulkan backend (has it's own command pool for
// instance)
typedef struct dt_graph_t
{
  dt_module_t *module;
  uint32_t num_modules, max_modules;

  dt_node_t *node;
  uint32_t num_nodes, max_nodes;

  // memory pool for node params. this is a simple allocator that increments
  // the end pointer until it is flushed completely.
  uint8_t              *params_pool;
  uint32_t              params_end, params_max;

  // store full history in this block:
  char                 *history_pool;
  uint32_t              history_max;
  char                **history_item;
  double               *history_time; // timestamp
  uint32_t              history_item_cur, history_item_end, history_item_max;

  // memory pool for connector allocations
  dt_connector_image_t *conn_image_pool;
  uint32_t              conn_image_end, conn_image_max;

  // Arenas are created lazily for the actual Vulkan memory type requested by a resource.
  dt_graph_memory_t     memory[DT_GRAPH_MAX_MEMORY_ARENAS];
  uint32_t              memory_cnt;

  VkPipeline                  mipmap_pipeline;
  VkPipelineLayout            mipmap_pipeline_layout;
  VkDescriptorSetLayout       mipmap_dset_layout;
  VkPipeline                  mipmap_down_pipeline;
  VkPipelineLayout            mipmap_down_pipeline_layout;
  VkDescriptorSetLayout       mipmap_down_dset_layout;
  VkDescriptorSetLayout       mipmap_empty_dset_layout;
  int                         mipmap_use_down;

  VkDescriptorPool      dset_pool;
  VkCommandBuffer       command_buffer[2];     // compute-queue command buffers (or graphics-queue when no separate compute family)
  VkCommandPool         command_pool;
  VkCommandBuffer       command_buffer_gfx[2]; // graphics-queue fallback when s_node_graphics nodes are present
  VkCommandPool         command_pool_gfx;
  int                   use_graphics_queue;    // set each run: 1 when s_node_graphics nodes exist and a separate compute family is in use
  VkSemaphore           semaphore_process;   // timeline semaphore indicating that graph processing/double buffer write access is done
  VkSemaphore           semaphore_extra;     // external sync (wait for video decoder)
  uint64_t              semaphore_extra_val; // value to wait for
  qvk_queue_name_t      queue_name;
  dt_graph_display_images_t *dspy;           // used for ui synchronisation, if set. owned by the ui.
  uint64_t (*dspy_acquire)(dt_graph_t *g);   // callback to get new frame id/semaphore value
  uint64_t              timeline_value;      // value of last submitted timeval semaphore (have to wait for this to finish before cleanup)
  VkCommandBuffer       tmp_cmd;             // "temporary" command buffer for occasional cpu synced buffer uploads
  VkCommandPool         tmp_cmd_pool;
  VkSemaphore           tmp_sem;

  VkBuffer              uniform_buffer;      // uniform buffer shared between all nodes
  VkDeviceMemory        vkmem_uniform;
  VkDeviceSize          uniform_size;        // size of the total uniform buffer
  VkDeviceSize          uniform_global_size; // size of the global section
  VkDescriptorSetLayout uniform_dset_layout; // same layout for all nodes

  dt_raytrace_graph_t   rt;

  // allocation sizes to tell whether we need to re-alloc
  VkDeviceSize          vkmem_uniform_size;

  dt_graph_query_t      query[2];            // for odd and even command buffers, starting at half query_max

  uint32_t              dset_cnt_image_read,  dset_cnt_image_read_alloc;
  uint32_t              dset_cnt_image_write, dset_cnt_image_write_alloc;
  uint32_t              dset_cnt_buffer,      dset_cnt_buffer_alloc;
  uint32_t              dset_cnt_uniform,     dset_cnt_uniform_alloc;

  dt_graph_run_t        runflags;      // used to trigger next runflags/invalidate things
  int                   lod_scale;     // scale output down by this factor. default = 1.
  int                   active_module; // currently active module, relevant for runflags

  int                   frame;
  int                   frame_cnt;     // number of frames to compute
  double                frame_rate;    // frame rate (frames per second)

  // index of the currently written double buffer channel for s_conn_double_buffer connectors.
  // graph_run will pick this value up and use the dsets for writing.
  // this also selects the command buffer/fence for interleaved processing.
  int                   double_buffer;

  // scale output resolution to fit and copy the main display to the given buffer:
  VkImage               thumbnail_image;

  int                   gui_attached;  // can't free the output images while still used etc.
  const char           *gui_msg;       // will result in a dt_gui_notification call if not zero
  char                  gui_msg_buf[100];
  float                 gui_colour[8]; // rgba of accent and accent hover colours, for some dspy modules
  char                  searchpath[PATH_MAX];

  uint32_t              main_img_hash;
  dt_image_params_t     main_img_param;// will be copied over from the i-*:main module after modify_roi_out

  dt_stringpool_t      *ext_files;     // track external file usage: point this to a stringpool

#ifdef DEBUG_MARKERS
  dt_stringpool_t       debug_markers; // store string names of vk objects here
#endif

  int                   cache_edits;   // edits rerun only the modules whose params changed and what reads from them
  int                   cache_valid;   // the kept outputs hold the result of the last full run
  int                   cache_frame;   // frame of the last full run
  uint8_t              *cache_param;   // params of the modules as last run
  uint32_t              cache_param_size;
  int                   cache_mod[DT_GRAPH_CACHE_MAX]; // modules the outputs are kept for, to keep again after a rebuild
  int                   cache_mod_cnt;
  int                   cache_cnt;     // outputs kept in images of their own, which the producers write in full runs
  dt_cid_t              cache_cid[DT_GRAPH_CACHE_MAX];
  dt_connector_image_t  cache_orig[DT_GRAPH_CACHE_MAX];  // their aliased images
  dt_vkmem_t            cache_vkmem[DT_GRAPH_CACHE_MAX];  // their place in cache_memory
  dt_graph_memory_t     cache_memory;  // backs the kept images
  int                   cache_dirty;   // bit per double buffer frame: descriptor sets and buffer addresses to rewrite
  int                   cache_released_cnt; // two sets of kept objects and two memories in flight fit
  dt_graph_released_t   cache_released[2*DT_GRAPH_CACHE_MAX+2];
}
dt_graph_t;

void dt_graph_generate_mipmaps(
    dt_graph_t           *graph,
    int                   rwd,
    int                   rht,
    dt_connector_image_t *img);

void dt_graph_init(dt_graph_t *g, qvk_queue_name_t qname); // init

// return the command buffer to record into for the current run.
// uses the graphics-family fallback when s_node_graphics nodes are present.
static inline VkCommandBuffer
dt_graph_cmd_buf(const dt_graph_t *g)
{
  return g->use_graphics_queue
    ? g->command_buffer_gfx[g->double_buffer]
    : g->command_buffer    [g->double_buffer];
}
VkResult dt_graph_cleanup(dt_graph_t *g);   // cleanup, free memory
VkResult dt_graph_repurpose(dt_graph_t *g); // reset logical state, keep Vulkan objects

dt_node_t *dt_graph_get_display(dt_graph_t *g, dt_token_t  which);

VkResult dt_graph_run(
    dt_graph_t     *graph,
    dt_graph_run_t  run);

void dt_token_print(dt_token_t t);

#ifndef VKDT_DSO_BUILD
VKDT_API VkResult
dt_graph_create_shader_module(
    dt_graph_t     *graph,  // only needed for debugging purposes
    dt_token_t      node,
    dt_token_t      kernel,
    const char     *type,   // "comp" "vert" "tesc" "tese" "geom" "frag"
    VkShaderModule *shader_module);

// return the memory allocation and VkImage etc corresponding to a node's connector
VKDT_API dt_connector_image_t*
dt_graph_connector_image(
    dt_graph_t *graph,
    int         nid,    // node id
    int         cid,    // connector id
    int         array,  // array index
    int         dbuf);  // double buffer index
#endif

// apply all keyframes found in the module list and write to the modules parameters according to
// the current frame in the graph (g->frame). floating point parameters will be interpolated.
void dt_graph_apply_keyframes(
    dt_graph_t *g);

static inline dt_token_t
dt_node_get_instance(
    dt_node_t *node)
{
  return node->module->inst;
}

static inline dt_token_t
dt_module_get_instance(
    dt_module_t *module)
{
  return module->inst;
}
