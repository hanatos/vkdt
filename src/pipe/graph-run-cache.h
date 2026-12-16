#pragma once
// edits rerun the modules whose params changed since the last run and what reads from them. what they read from the
// rest is kept: in images or buffers of their own, which the producers write in full runs, so the rest can be skipped.

static VkResult graph_wait_gpu(dt_graph_t *g, const char *caller);

// destroy released objects once the runs that may use them are done, or all of them once the caller waited for the gpu
static void
cache_sweep(dt_graph_t *graph, int all)
{
  if(!graph->cache_released_cnt) return;
  uint64_t done = UINT64_MAX;
  if(!all && vkGetSemaphoreCounterValue(qvk.device, graph->semaphore_process, &done) != VK_SUCCESS) return;
  int n = 0;
  for(int i=0;i<graph->cache_released_cnt;i++)
  {
    const dt_graph_released_t *r = graph->cache_released + i;
    if(r->value > done) { graph->cache_released[n++] = *r; continue; }
    if(r->view)   vkDestroyImageView(qvk.device, r->view, 0);
    if(r->image)  vkDestroyImage(qvk.device, r->image, 0);
    if(r->buffer) vkDestroyBuffer(qvk.device, r->buffer, 0);
    if(r->mem)   vkFreeMemory(qvk.device, r->mem, 0);
  }
  graph->cache_released_cnt = n;
}

// release objects the submitted runs may still use
static void
cache_release(dt_graph_t *graph, VkImage image, VkImageView view, VkBuffer buffer, VkDeviceMemory mem)
{
  if(graph->cache_released_cnt == LENGTH(graph->cache_released))
  {
    graph_wait_gpu(graph, "cache_release");
    cache_sweep(graph, 1);
  }
  graph->cache_released[graph->cache_released_cnt++] = (dt_graph_released_t){
    .image = image, .view = view, .buffer = buffer, .mem = mem, .value = graph->timeline_value };
}

// give the kept outputs their aliased images and buffers back, and with free_memory release the memory they used
static void
cache_unkeep(dt_graph_t *graph, int free_memory)
{
  for(int k=0;k<graph->cache_cnt;k++)
  {
    dt_connector_image_t *img = dt_graph_connector_image(graph, graph->cache_cid[k].i, graph->cache_cid[k].c, 0, 0);
    cache_release(graph, img->image, img->image_view, img->buffer, 0);
    *img = graph->cache_orig[k];
  }
  if(graph->cache_cnt) graph->cache_dirty = 3;
  graph->cache_cnt = 0;
  if(free_memory && graph->cache_memory.vkmem)
  {
    cache_release(graph, 0, 0, 0, graph->cache_memory.vkmem);
    graph->cache_memory.vkmem = 0;
    graph->cache_memory.vkmem_size = 0;
  }
}

// once the gpu is idle: drop the kept images and their memory
static void
cache_cleanup(dt_graph_t *graph)
{
  cache_unkeep(graph, 1);
  cache_sweep(graph, 1);
  graph->cache_valid = 0;
  graph->cache_dirty = 0;
  graph->cache_mod_cnt = 0;
}

// keep these outputs in images or buffers of their own, in the graph's cache memory
static VkResult
cache_keep(dt_graph_t *graph, const dt_cid_t *cid, int n)
{
  cache_unkeep(graph, 0);
  VkMemoryRequirements req[DT_GRAPH_CACHE_MAX];
  uint64_t size = 0;
  uint32_t bits = ~0u;
  for(int k=0;k<n;k++)
  {
    dt_node_t *node = graph->node + cid[k].i;
    dt_connector_image_t *img = dt_graph_connector_image(graph, cid[k].i, cid[k].c, 0, 0);
    graph->cache_cid[k]  = cid[k];
    graph->cache_orig[k] = *img;
    graph->cache_cnt = k+1;
    img->image = 0;      // create and bind would destroy the aliased objects
    img->image_view = 0;
    img->buffer = 0;
    if(dt_connector_ssbo(node->connector + cid[k].c))
    {
      QVKR(create_buffer(graph, node, node->connector + cid[k].c, 0, 0));
      vkGetBufferMemoryRequirements(qvk.device, img->buffer, req+k);
    }
    else
    {
      QVKR(create_image(graph, node, node->connector + cid[k].c, 0, 0));
      vkGetImageMemoryRequirements(qvk.device, img->image, req+k);
    }
    // 128k: no buffer and image share a page, whatever the device's buffer image granularity
    const uint64_t align = MAX(req[k].alignment, 1<<17);
    size = (size + align-1) / align * align;
    graph->cache_vkmem[k] = (dt_vkmem_t){ .offset = size, .size = req[k].size, .memory = &graph->cache_memory };
    size += req[k].size;
    bits &= req[k].memoryTypeBits;
  }
  if(size > graph->cache_memory.vkmem_size || !(bits & (1u << graph->cache_memory.memory_type)))
  {
    if(graph->cache_memory.vkmem) cache_release(graph, 0, 0, 0, graph->cache_memory.vkmem);
    graph->cache_memory.vkmem = 0;
    graph->cache_memory.vkmem_size = 0;
    const dt_graph_memory_request_t request = memory_request_device(1, 0);
    const uint32_t type = memory_type_select(bits, &request);
    if(type == UINT32_MAX) return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    QVKR(dt_check_device_allocation(size,
        (qvk.mem_properties.memoryTypes[type].propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) != 0));
    VkMemoryAllocateFlagsInfo flags = { // storage buffers are passed by address
      .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO,
      .flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT,
    };
    VkMemoryAllocateInfo info = {
      .sType           = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
      .pNext           = &flags,
      .allocationSize  = size,
      .memoryTypeIndex = type,
    };
    QVKR(vkAllocateMemory(qvk.device, &info, 0, &graph->cache_memory.vkmem));
    graph->cache_memory.vkmem_size  = size;
    graph->cache_memory.memory_type = type;
  }
  for(int k=0;k<n;k++)
  {
    dt_node_t *node = graph->node + cid[k].i;
    dt_connector_image_t *img = dt_graph_connector_image(graph, cid[k].i, cid[k].c, 0, 0);
    img->mem    = graph->cache_vkmem + k;
    img->offset = graph->cache_vkmem[k].offset;
    img->size   = graph->cache_orig[k].size;
    QVKR(bind_buffers_to_memory(graph, node, node->connector + cid[k].c, 0, 0));
  }
  graph->cache_dirty = 3;
  return VK_SUCCESS;
}

// mark the nodes of modules whose params differ from the last run's, or with remembered of the modules the kept outputs
// were kept for, and all nodes reading from them. these modules go to changed, -1 for more than fit.
static int
cache_mark_changed(
    const dt_graph_t *graph,
    const uint32_t   *nodeid,
    int               cnt,
    int               remembered,
    uint8_t          *mark,
    int              *changed,
    int              *changed_cnt)
{
  memset(mark, 0, graph->num_nodes);
  *changed_cnt = 0;
  int num = 0;
  for(int i=0;i<cnt;i++)
  {
    const dt_node_t   *node = graph->node + nodeid[i];
    const dt_module_t *mod  = node->module;
    const int modid = mod - graph->module;
    const size_t off = mod->param - graph->params_pool;
    int m = 0;
    if(remembered) for(int k=0;k<graph->cache_mod_cnt;k++) m |= graph->cache_mod[k] == modid;
    else m = mod->param_size && (off + mod->param_size > graph->cache_param_size ||
        memcmp(mod->param, graph->cache_param + off, mod->param_size));
    if(m && *changed_cnt >= 0)
    {
      int have = 0;
      for(int k=0;k<*changed_cnt;k++) have |= changed[k] == modid;
      if(!have) { if(*changed_cnt == DT_GRAPH_CACHE_MAX) *changed_cnt = -1; else changed[(*changed_cnt)++] = modid; }
    }
    for(int c=0;c<node->num_connectors && !m;c++)
      if(dt_connector_input(node->connector+c) && !dt_cid_unset(node->connector[c].connected))
        m = mark[node->connector[c].connected.i];
    mark[nodeid[i]] = m;
    num += m;
  }
  return num;
}

// whether an unmarked output that marked nodes read keeps its content between runs without an image of its own
static int
cache_persists(const dt_connector_t *c)
{
  return (c->flags & s_conn_protected) && c->frames == 1;
}

// the outputs to keep for a run of the marked nodes alone, -1 if one can't be kept
static int
cache_boundary(
    dt_graph_t     *graph,
    const uint32_t *nodeid,
    int             cnt,
    const uint8_t  *mark,
    dt_cid_t       *cid)
{
  int n = 0;
  for(int i=0;i<cnt;i++)
  {
    if(!mark[nodeid[i]]) continue;
    const dt_node_t *node = graph->node + nodeid[i];
    for(int c=0;c<node->num_connectors;c++)
    {
      if(!dt_connector_input(node->connector+c)) continue;
      const dt_cid_t owner = dt_connector_find_owner(graph, node->connector[c].connected);
      if(dt_cid_unset(owner) || mark[owner.i]) continue;
      const dt_connector_t *oc = graph->node[owner.i].connector + owner.c;
      if(cache_persists(oc)) continue;
      int have = 0;
      for(int k=0;k<n;k++) have |= cid[k].i == owner.i && cid[k].c == owner.c;
      if(have) continue;
      if(n == DT_GRAPH_CACHE_MAX || oc->frames > 1 || oc->array_length > 1 ||
         (oc->flags & (s_conn_dynamic_array | s_conn_mipmap)) ||
         oc->format == dt_token("yuv") || oc->format == dt_token("bc1"))
      {
        dt_log(s_log_perf, "cache: can't keep %"PRItkn"_%"PRItkn":%"PRItkn" for %"PRItkn"_%"PRItkn,
            dt_token_str(graph->node[owner.i].name), dt_token_str(graph->node[owner.i].kernel), dt_token_str(oc->name),
            dt_token_str(node->name), dt_token_str(node->kernel));
        return -1;
      }
      cid[n++] = owner;
    }
  }
  return n;
}

static int
cache_kept(const dt_graph_t *graph, dt_cid_t owner)
{
  for(int k=0;k<graph->cache_cnt;k++)
    if(graph->cache_cid[k].i == owner.i && graph->cache_cid[k].c == owner.c) return 1;
  return 0;
}

// whether it is enough to run the marked nodes on the kept outputs of the last full run
static int
cache_usable(
    const dt_graph_t *graph,
    dt_graph_run_t    run,
    const uint32_t   *nodeid,
    int               cnt,
    const uint8_t    *mark,
    int               num_marked)
{
  if(!(run & s_graph_run_record_cmd_buf) ||
     (run & (s_graph_run_roi | s_graph_run_create_nodes | s_graph_run_alloc |
             s_graph_run_upload_source | s_graph_run_before_active)))
    return 0;
  if(!graph->cache_valid || !num_marked || num_marked == cnt || graph->cache_frame != graph->frame)
    return 0;
  const dt_module_flags_t upload = s_module_request_read_source | s_module_request_build_bvh |
    s_module_request_dyn_array | s_module_request_copy_staging | s_module_request_all;
  for(int i=0;i<cnt;i++)
  {
    const dt_node_t *node = graph->node + nodeid[i];
    for(int c=0;c<node->num_connectors;c++)
    {
      const dt_connector_t *cn = node->connector+c;
      if(mark[nodeid[i]])
      {
        if(!dt_connector_input(cn)) continue;
        const dt_cid_t owner = dt_connector_find_owner(graph, cn->connected);
        if(dt_cid_unset(owner) || mark[owner.i]) continue;
        // read what the last full run left, not fed back from the last frame and not written in place
        if(!(cache_kept(graph, owner) || cache_persists(graph->node[owner.i].connector + owner.c)) ||
           (cn->flags & s_conn_feedback) || cn->type == dt_token("modify"))
          return 0;
      }
      else if(cn->flags & (s_conn_feedback | s_conn_dynamic_array)) return 0; // changes from run to run
    }
    // skipped nodes must not upload new source data
    if(!mark[nodeid[i]] && (node->force_upload || ((node->flags | node->module->flags) & upload))) return 0;
  }
  return 1;
}

// point this frame's descriptor sets and buffer addresses to the current images and buffers. the run before last
// used them and is done.
static VkResult
cache_apply(dt_graph_t *graph, const uint32_t *nodeid, int cnt)
{
  const int f = graph->double_buffer & 1;
  if(!(graph->cache_dirty & (1<<f))) return VK_SUCCESS;
  uint64_t *map = 0;
  QVKR(vkMapMemory(qvk.device, graph->vkmem_uniform, 0, VK_WHOLE_SIZE, 0, (void**)&map));
  VkResult res = VK_SUCCESS;
  for(int i=0;i<cnt;i++)
  {
    for(int c=0;c<graph->node[nodeid[i]].num_connectors && res == VK_SUCCESS;c++)
      res = write_descriptor_sets(graph, graph->node + nodeid[i], graph->node[nodeid[i]].connector + c, f);
    write_buffer_addresses(graph, nodeid[i], map, f);
  }
  vkUnmapMemory(qvk.device, graph->vkmem_uniform);
  if(res == VK_SUCCESS) graph->cache_dirty &= ~(1<<f);
  return res;
}

// remember the params this run computes with: all of them, or those of the marked modules
static void
cache_store_params(dt_graph_t *graph, const uint32_t *nodeid, int cnt, const uint8_t *mark)
{
  if(!mark)
  {
    if(graph->cache_param_size < graph->params_end)
    {
      free(graph->cache_param);
      graph->cache_param = malloc(graph->params_end);
      graph->cache_param_size = 0;
      if(!graph->cache_param) return;
    }
    graph->cache_param_size = graph->params_end;
    memcpy(graph->cache_param, graph->params_pool, graph->params_end);
    graph->cache_frame = graph->frame;
    return;
  }
  for(int i=0;i<cnt;i++)
  {
    const dt_module_t *mod = graph->node[nodeid[i]].module;
    const size_t off = mod->param - graph->params_pool;
    if(mark[nodeid[i]] && off + mod->param_size <= graph->cache_param_size)
      memcpy(graph->cache_param + off, mod->param, mod->param_size);
  }
}
