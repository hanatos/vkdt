#pragma once
/*
Copyright (C) 2018 Christoph Schied

This program is free software; you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation; either version 2 of the License, or
(at your option) any later version.

This program is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU General Public License for more details.

You should have received a copy of the GNU General Public License along
with this program; if not, write to the Free Software Foundation, Inc.,
51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA.
*/

#include "pipe/token.h"
#include "core/core.h"
#include "core/threads.h"
#include "qvk_util.h"

#include <vulkan/vulkan.h>


#define LENGTH(a) ((sizeof (a)) / (sizeof(*(a))))

#define QVK(...) \
  do { \
    VkResult _res = __VA_ARGS__; \
    if(_res != VK_SUCCESS) { \
      dt_log(s_log_qvk, "error %s executing %s!", qvk_result_to_string(_res), # __VA_ARGS__); \
    } \
  } while(0)

// check error and also return it if fail
#define QVKR(...) \
  do { \
    VkResult _res = __VA_ARGS__; \
    if(_res != VK_SUCCESS) { \
      dt_log(s_log_qvk, "error %s executing %s!", qvk_result_to_string(_res), # __VA_ARGS__); \
      return _res; \
    } \
  } while(0)

#define QVKL(mutex, ...) \
  do { \
    if(mutex) threads_mutex_lock(mutex);\
    VkResult _res = __VA_ARGS__; \
    if(mutex) threads_mutex_unlock(mutex);\
    if(_res != VK_SUCCESS) { \
      dt_log(s_log_qvk, "error %s executing %s!", qvk_result_to_string(_res), # __VA_ARGS__); \
    } \
  } while(0)

// lock mutex, check error, return if fail
#define QVKLR(mutex, ...) \
  do { \
    if(mutex) threads_mutex_lock(mutex);\
    VkResult _res = __VA_ARGS__; \
    if(mutex) threads_mutex_unlock(mutex);\
    if(_res != VK_SUCCESS) { \
      dt_log(s_log_qvk, "error %s executing %s!", qvk_result_to_string(_res), # __VA_ARGS__); \
      return _res; \
    } \
  } while(0)

#define QVK_MAX_SWAPCHAIN_IMAGES 4

#define QVK_LOAD(FUNCTION_NAME) PFN_##FUNCTION_NAME q##FUNCTION_NAME = (PFN_##FUNCTION_NAME) vkGetInstanceProcAddr(qvk.instance, #FUNCTION_NAME)

// forward declare
typedef struct GLFWwindow GLFWwindow;

typedef enum qvk_queue_name_t
{
  s_queue_graphics = 0,
  s_queue_compute  = 1,
  s_queue_work0    = 2,
  s_queue_work1    = 3,
  s_queue_vid_dec  = 4,
  s_queue_cnt      = 5,
}
qvk_queue_name_t;

typedef struct qvk_queue_t
{ // wraps all we need to identify and talk to a vulkan queue
  threads_mutex_t mutex;
  VkQueue         queue;
  int32_t         family;
  int32_t         idx;
  int32_t         num;
}
qvk_queue_t;

typedef enum qvk_vendorid_t
{
  s_qvk_vendorid_nvidia   = 0x10de,
  s_qvk_vendorid_intel    = 0x8086,
  s_qvk_vendorid_amd      = 0x1002,
  s_qvk_vendorid_imgtec   = 0x1010,
  s_qvk_vendorid_arm      = 0x13b5,
  s_qvk_vendorid_qualcomm = 0x5143,
}
qvk_vendorid_t;

typedef struct qvk_t
{
  VkInstance                  instance;
  VkPhysicalDevice            physical_device;
  VkPhysicalDeviceMemoryProperties mem_properties;
  VkDevice                    device;
  int                         qid[s_queue_cnt];   // map queue names to actual indices in the queue array (they may be the same)
  qvk_queue_t                 queue[s_queue_cnt];
  uint32_t                    queue_family_graphics;
  uint32_t                    queue_family_compute;
  uint32_t                    queue_family_vid_dec;

  VkSampler                   tex_sampler;
  VkSampler                   tex_sampler_dspy;
  VkSampler                   tex_sampler_nearest;
  VkSampler                   tex_sampler_yuv;
  VkSamplerYcbcrConversion    yuv_conversion;

  uint32_t                    num_extensions;
  VkExtensionProperties       *extensions;

  uint32_t                    num_layers;
  VkLayerProperties           *layers;

  VkDebugUtilsMessengerEXT    dbg_messenger;

  uint64_t                    frame_counter;

  uint32_t                    num_glfw_extensions;
  const char                  **glfw_extensions;

  float                       ticks_to_nanoseconds;
  uint64_t                    uniform_alignment;
  uint64_t                    raytracing_acc_min_align;
  uint64_t                    max_allocation_size;
  uint32_t                    subgroup_size;
  VkSubgroupFeatureFlags      subgroup_ops;

  uint32_t                    vendorID;
  char                        device_name[VK_MAX_PHYSICAL_DEVICE_NAME_SIZE];

  int                         raytracing_supported;
  int                         float_atomics_supported;
  int                         coopmat_supported;
  uint32_t                    coopmat_shape[8][3];        // f16 cooperative matrix shapes: m, n, k
  int                         coopmat_shape_cnt;
  int                         subgroup_size_control_supported;
  int                         shader64bit_indexing_supported;
  int                         unified_image_layouts_supported;
  int                         blit_supported;
  int                         hdr_supported;
  int                         video_supported;

  // we need these to share with other vk clients (ffmpeg):
  // VkPhysicalDeviceClusterAccelerationStructureFeaturesNV df_cluster_bvh;
  VkPhysicalDeviceInternallySynchronizedQueuesFeaturesKHR df_sync;
  VkPhysicalDeviceAccelerationStructureFeaturesKHR        df_accel;
  VkPhysicalDeviceRayQueryFeaturesKHR                     df_ray_query;
  VkPhysicalDeviceVulkan14Features                        df_v14;
  VkPhysicalDeviceVulkan13Features                        df_v13;
  VkPhysicalDeviceVulkan12Features                        df_v12;
  VkPhysicalDeviceShaderAtomicFloatFeaturesEXT            df_atomics;
  VkPhysicalDeviceVulkan11Features                        df_v11;
  VkPhysicalDeviceCooperativeMatrixFeaturesKHR            df_coopmat;
  VkPhysicalDeviceUnifiedImageLayoutsFeaturesKHR          df_layouts;
  VkPhysicalDeviceFeatures2                               device_features;
  const char                 *inst_extension[50];
  int                         inst_extension_cnt;
  const char                 *dev_extension[50];
  int                         dev_extension_cnt;
}
qvk_t;

#ifndef VKDT_DSO_BUILD
VKDT_API extern qvk_t qvk;
#endif

static inline int
qvk_has_coopmat(uint32_t m, uint32_t n, uint32_t k)
{
  for(int i=0;i<qvk.coopmat_shape_cnt;i++)
    if(qvk.coopmat_shape[i][0] == m && qvk.coopmat_shape[i][1] == n && qvk.coopmat_shape[i][2] == k) return 1;
  return 0;
}

#ifdef QVK_ENABLE_VALIDATION
#define _VK_EXTENSION_LIST \
  _VK_EXTENSION_DO(vkDebugMarkerSetObjectNameEXT) \
  _VK_EXTENSION_DO(vkCmdPushDescriptorSetKHR)
#else
#define _VK_EXTENSION_LIST \
  _VK_EXTENSION_DO(vkCmdPushDescriptorSetKHR)
#endif

#define _VK_EXTENSION_DO(a) extern PFN_##a q##a;
_VK_EXTENSION_LIST
#undef _VK_EXTENSION_DO

// global initialisation. pick device by that name if it is not null,
// same for the direct id if it is not negative (use for multiple identical devices)
VkResult qvk_init(
    const char *preferred_device_name,
    int preferred_device_id,
    int window,
    int enable_hdr_wsi,   // load the extra vk layer to support colour management/hdr (linux)
    int allow_hdr);       // allow the use of hdr extensions/framebuffers if available
VkResult qvk_cleanup();
