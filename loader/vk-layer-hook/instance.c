/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Ethan Alexander
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 * SOFTWARE.
 */

#include "wp_layer.h"

#include "logging.h"
#include "process.h"

#include <inttypes.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <vulkan/vk_layer.h>

#ifndef VK_EXT_physical_device_drm
#define VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRM_PROPERTIES_EXT                   \
  ((VkStructureType)1000353000)
typedef struct VkPhysicalDeviceDrmPropertiesEXT {
  VkStructureType sType;
  void *pNext;
  VkBool32 hasPrimary;
  VkBool32 hasRender;
  int64_t primaryMajor;
  int64_t primaryMinor;
  int64_t renderMajor;
  int64_t renderMinor;
} VkPhysicalDeviceDrmPropertiesEXT;
#endif

typedef struct {
  VkStructureType sType;
  const void *pNext;
  uint32_t flags;
  void *dpy;
  unsigned long window;
} wp_xlib_surface_create_info_t;

#ifndef VK_STRUCTURE_TYPE_XLIB_SURFACE_CREATE_INFO_KHR
#define VK_STRUCTURE_TYPE_XLIB_SURFACE_CREATE_INFO_KHR 1000004000
#endif

typedef VkResult(VKAPI_PTR *PFN_wp_vkCreateXlibSurfaceKHR)(
    VkInstance instance, const wp_xlib_surface_create_info_t *pCreateInfo,
    const VkAllocationCallbacks *pAllocator, VkSurfaceKHR *pSurface);

#define WP_MAX_TRACKED_SURFACES 16

typedef struct {
  bool in_use;
  VkSurfaceKHR surface;
  unsigned long xid;
} wp_surface_xid_entry_t;

static pthread_mutex_t g_surface_xid_mutex = PTHREAD_MUTEX_INITIALIZER;
static wp_surface_xid_entry_t g_surface_xids[WP_MAX_TRACKED_SURFACES];

void wp_surface_xid_register(VkSurfaceKHR surface, unsigned long xid) {
  pthread_mutex_lock(&g_surface_xid_mutex);
  for (size_t i = 0; i < WP_MAX_TRACKED_SURFACES; i++) {
    if (!g_surface_xids[i].in_use) {
      g_surface_xids[i].in_use = true;
      g_surface_xids[i].surface = surface;
      g_surface_xids[i].xid = xid;
      break;
    }
  }
  pthread_mutex_unlock(&g_surface_xid_mutex);
}

bool wp_surface_xid_lookup(VkSurfaceKHR surface, unsigned long *out_xid) {
  bool found = false;
  pthread_mutex_lock(&g_surface_xid_mutex);
  for (size_t i = 0; i < WP_MAX_TRACKED_SURFACES; i++) {
    if (g_surface_xids[i].in_use && g_surface_xids[i].surface == surface) {
      *out_xid = g_surface_xids[i].xid;
      found = true;
      break;
    }
  }
  pthread_mutex_unlock(&g_surface_xid_mutex);
  return found;
}

static const char *const REQUIRED_DEVICE_EXTENSIONS[] = {
    "VK_EXT_image_drm_format_modifier",
    "VK_KHR_image_format_list",
    "VK_KHR_external_semaphore",
    "VK_KHR_external_semaphore_fd",
    /* capture slots are exported as dma-bufs (vkGetMemoryFdKHR) */
    "VK_KHR_external_memory",
    "VK_KHR_external_memory_fd",
    "VK_EXT_external_memory_dma_buf",
};
#define REQUIRED_DEVICE_EXTENSION_COUNT                                        \
  (sizeof(REQUIRED_DEVICE_EXTENSIONS) / sizeof(REQUIRED_DEVICE_EXTENSIONS[0]))

static const char *const REQUIRED_INSTANCE_EXTENSIONS[] = {
    "VK_EXT_physical_device_drm",
};
#define REQUIRED_INSTANCE_EXTENSION_COUNT                                      \
  (sizeof(REQUIRED_INSTANCE_EXTENSIONS) /                                      \
   sizeof(REQUIRED_INSTANCE_EXTENSIONS[0]))

/*
 * Device extensions hidden from the layers/ICD client above us (winevulkan /
 * win32u) in webwallpaper64 processes.
 *
 * Chromium presents into HWNDs that live under wallpiper's hidden WorkerW.
 * GE-Proton's winewayland "child rendering" patches then replace the host
 * swapchain with a win32u-managed one that ships frames to the window owner
 * as dma-bufs, so vkCreateSwapchainKHR/vkQueuePresentKHR never reach this
 * layer and nothing is captured. win32u only takes that path when the
 * physical device advertises VK_EXT_external_memory_dma_buf; hiding it makes
 * win32u fall back to a regular host swapchain. The layer still enables the
 * extension itself (REQUIRED_DEVICE_EXTENSIONS) for its own capture slots.
 */
static const char *const WEB_HIDDEN_DEVICE_EXTENSIONS[] = {
    "VK_EXT_external_memory_dma_buf",
};
#define WEB_HIDDEN_DEVICE_EXTENSION_COUNT                                      \
  (sizeof(WEB_HIDDEN_DEVICE_EXTENSIONS) /                                      \
   sizeof(WEB_HIDDEN_DEVICE_EXTENSIONS[0]))

/*
 * Every live instance's next-in-chain functions. A process can have several
 * instances at once (Wallpaper Engine has one per graphics API in use, e.g.
 * D3D9 for videos and D3D11 for scenes, and destroys them independently), so
 * calls are routed by the dispatch key of the instance or physical device
 * they are made on. Physical devices share their instance's dispatch key.
 */
typedef struct {
  void *key;
  VkInstance instance;
  PFN_vkGetInstanceProcAddr next_gipa;
  PFN_vkDestroyInstance destroy_instance;
  PFN_vkGetPhysicalDeviceMemoryProperties get_physical_device_memory_properties;
  PFN_vkGetPhysicalDeviceFormatProperties2
      get_physical_device_format_properties2;
  PFN_vkGetPhysicalDeviceProperties2 get_physical_device_properties2;
  PFN_vkGetPhysicalDeviceProperties get_physical_device_properties;
  PFN_vkEnumeratePhysicalDevices enumerate_physical_devices;
  PFN_vkEnumeratePhysicalDeviceGroups enumerate_physical_device_groups;
  PFN_vkEnumerateDeviceExtensionProperties
      enumerate_device_extension_properties;
  PFN_wp_vkCreateXlibSurfaceKHR create_xlib_surface_khr;
} wp_instance_data_t;

#define WP_MAX_INSTANCES 16

static pthread_mutex_t g_instances_mutex = PTHREAD_MUTEX_INITIALIZER;
static wp_instance_data_t g_instances[WP_MAX_INSTANCES];

static void instance_register(VkInstance instance,
                              PFN_vkGetInstanceProcAddr next_gipa) {
  wp_instance_data_t data = {
      .key = wp_dispatch_key(instance),
      .instance = instance,
      .next_gipa = next_gipa,
  };
  data.destroy_instance =
      (PFN_vkDestroyInstance)next_gipa(instance, "vkDestroyInstance");
  data.get_physical_device_memory_properties =
      (PFN_vkGetPhysicalDeviceMemoryProperties)next_gipa(
          instance, "vkGetPhysicalDeviceMemoryProperties");
  data.get_physical_device_format_properties2 =
      (PFN_vkGetPhysicalDeviceFormatProperties2)next_gipa(
          instance, "vkGetPhysicalDeviceFormatProperties2");
  data.get_physical_device_properties2 =
      (PFN_vkGetPhysicalDeviceProperties2)next_gipa(
          instance, "vkGetPhysicalDeviceProperties2");
  data.get_physical_device_properties =
      (PFN_vkGetPhysicalDeviceProperties)next_gipa(
          instance, "vkGetPhysicalDeviceProperties");
  data.enumerate_physical_devices = (PFN_vkEnumeratePhysicalDevices)next_gipa(
      instance, "vkEnumeratePhysicalDevices");
  data.enumerate_physical_device_groups =
      (PFN_vkEnumeratePhysicalDeviceGroups)next_gipa(
          instance, "vkEnumeratePhysicalDeviceGroups");
  if (!data.enumerate_physical_device_groups) {
    /* pre-1.1 instances that only enabled VK_KHR_device_group_creation */
    data.enumerate_physical_device_groups =
        (PFN_vkEnumeratePhysicalDeviceGroups)next_gipa(
            instance, "vkEnumeratePhysicalDeviceGroupsKHR");
  }
  data.enumerate_device_extension_properties =
      (PFN_vkEnumerateDeviceExtensionProperties)next_gipa(
          instance, "vkEnumerateDeviceExtensionProperties");
  data.create_xlib_surface_khr = (PFN_wp_vkCreateXlibSurfaceKHR)next_gipa(
      instance, "vkCreateXlibSurfaceKHR");

  pthread_mutex_lock(&g_instances_mutex);
  wp_instance_data_t *slot = NULL;
  for (size_t i = 0; i < WP_MAX_INSTANCES && !slot; i++) {
    if (g_instances[i].key == data.key || !g_instances[i].key) {
      slot = &g_instances[i];
    }
  }
  if (slot) {
    *slot = data;
  }
  pthread_mutex_unlock(&g_instances_mutex);
  if (!slot) {
    WP_LOG("create_instance: more than %d live instances, not tracking %p",
           WP_MAX_INSTANCES, (void *)instance);
  }
}

static void instance_unregister(void *key) {
  pthread_mutex_lock(&g_instances_mutex);
  for (size_t i = 0; i < WP_MAX_INSTANCES; i++) {
    if (g_instances[i].key == key) {
      memset(&g_instances[i], 0, sizeof(g_instances[i]));
    }
  }
  pthread_mutex_unlock(&g_instances_mutex);
}

/* the instance a dispatchable handle (instance or physical device) belongs
 * to; NULL handle: any live instance */
static bool instance_lookup(const void *handle, wp_instance_data_t *out) {
  void *key = handle ? wp_dispatch_key(handle) : NULL;
  bool found = false;
  pthread_mutex_lock(&g_instances_mutex);
  for (size_t i = 0; i < WP_MAX_INSTANCES && !found; i++) {
    if (g_instances[i].key && (!key || g_instances[i].key == key)) {
      *out = g_instances[i];
      found = true;
    }
  }
  pthread_mutex_unlock(&g_instances_mutex);
  return found;
}

/* Parses "major:minor" (e.g. "226:1") */
static bool parse_preferred_render_node(int64_t *out_major,
                                        int64_t *out_minor) {
  const char *env = getenv("WALLPIPER_CAPTURE_RENDER_NODE");
  if (!env || !env[0]) {
    return false;
  }
  long long major = 0, minor = 0;
  if (sscanf(env, "%lld:%lld", &major, &minor) != 2) {
    return false;
  }
  *out_major = (int64_t)major;
  *out_minor = (int64_t)minor;
  return true;
}

/* best effort */
static bool query_render_node(VkPhysicalDevice pd,
                              VkPhysicalDeviceDrmPropertiesEXT *out) {
  wp_instance_data_t inst;
  if (!instance_lookup(pd, &inst) || !inst.get_physical_device_properties2) {
    return false;
  }
  memset(out, 0, sizeof(*out));
  out->sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRM_PROPERTIES_EXT;
  VkPhysicalDeviceProperties2 props2 = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2,
      .pNext = out,
  };
  inst.get_physical_device_properties2(pd, &props2);
  return out->hasRender;
}

static VKAPI_ATTR VkResult VKAPI_CALL
wp_EnumeratePhysicalDevices(VkInstance instance, uint32_t *pPhysicalDeviceCount,
                            VkPhysicalDevice *pPhysicalDevices) {
  wp_instance_data_t inst;
  if (!instance_lookup(instance, &inst) || !inst.enumerate_physical_devices) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  VkResult res = inst.enumerate_physical_devices(instance, pPhysicalDeviceCount,
                                                 pPhysicalDevices);
  if (res != VK_SUCCESS && res != VK_INCOMPLETE) {
    return res;
  }
  if (!pPhysicalDevices || !wp_capture_is_target_process()) {
    return res;
  }

  int64_t want_major = 0, want_minor = 0;
  if (!parse_preferred_render_node(&want_major, &want_minor)) {
    return res;
  }

  uint32_t count = *pPhysicalDeviceCount;
  bool found_preferred = false;
  for (uint32_t i = 0; i < count; i++) {
    VkPhysicalDeviceDrmPropertiesEXT drm;
    if (!query_render_node(pPhysicalDevices[i], &drm)) {
      continue;
    }
    if (drm.renderMajor != want_major || drm.renderMinor != want_minor) {
      continue;
    }
    pPhysicalDevices[0] = pPhysicalDevices[i];
    *pPhysicalDeviceCount = 1;
    found_preferred = true;
    WP_LOG("enumerate_physical_devices: restricting target process to "
           "render node %lld:%lld (was index %u)",
           (long long)want_major, (long long)want_minor, i);
    break;
  }

  if (!found_preferred) {
    WP_LOG("enumerate_physical_devices: no enumerated device matches "
           "WALLPIPER_CAPTURE_RENDER_NODE=%lld:%lld, leaving order unchanged",
           (long long)want_major, (long long)want_minor);
  }
  return res;
}

static VKAPI_ATTR VkResult VKAPI_CALL wp_EnumeratePhysicalDeviceGroups(
    VkInstance instance, uint32_t *pPhysicalDeviceGroupCount,
    VkPhysicalDeviceGroupProperties *pPhysicalDeviceGroupProperties) {
  wp_instance_data_t inst;
  if (!instance_lookup(instance, &inst) ||
      !inst.enumerate_physical_device_groups) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  VkResult res = inst.enumerate_physical_device_groups(
      instance, pPhysicalDeviceGroupCount, pPhysicalDeviceGroupProperties);
  if (res != VK_SUCCESS && res != VK_INCOMPLETE) {
    return res;
  }
  if (!pPhysicalDeviceGroupProperties || !wp_capture_is_target_process()) {
    return res;
  }

  int64_t want_major = 0, want_minor = 0;
  if (!parse_preferred_render_node(&want_major, &want_minor)) {
    return res;
  }

  uint32_t count = *pPhysicalDeviceGroupCount;
  bool found_preferred = false;
  for (uint32_t i = 0; i < count && !found_preferred; i++) {
    VkPhysicalDeviceGroupProperties *group = &pPhysicalDeviceGroupProperties[i];
    for (uint32_t d = 0; d < group->physicalDeviceCount; d++) {
      VkPhysicalDeviceDrmPropertiesEXT drm;
      if (!query_render_node(group->physicalDevices[d], &drm)) {
        continue;
      }
      if (drm.renderMajor != want_major || drm.renderMinor != want_minor) {
        continue;
      }
      VkPhysicalDevice matched = group->physicalDevices[d];
      pPhysicalDeviceGroupProperties[0] = *group;
      pPhysicalDeviceGroupProperties[0].physicalDeviceCount = 1;
      pPhysicalDeviceGroupProperties[0].physicalDevices[0] = matched;
      *pPhysicalDeviceGroupCount = 1;
      found_preferred = true;
      WP_LOG("enumerate_physical_device_groups: restricting target process "
             "to render node %lld:%lld (was group index %u)",
             (long long)want_major, (long long)want_minor, i);
      break;
    }
  }

  if (!found_preferred) {
    WP_LOG("enumerate_physical_device_groups: no group matches "
           "WALLPIPER_CAPTURE_RENDER_NODE=%lld:%lld, leaving order unchanged",
           (long long)want_major, (long long)want_minor);
  }
  return res;
}

static VKAPI_ATTR VkResult VKAPI_CALL wp_CreateXlibSurfaceKHR(
    VkInstance instance, const wp_xlib_surface_create_info_t *pCreateInfo,
    const VkAllocationCallbacks *pAllocator, VkSurfaceKHR *pSurface) {
  wp_instance_data_t inst;
  if (!instance_lookup(instance, &inst) || !inst.create_xlib_surface_khr) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  VkResult res =
      inst.create_xlib_surface_khr(instance, pCreateInfo, pAllocator, pSurface);
  if (res == VK_SUCCESS && wp_capture_is_target_process()) {
    wp_surface_xid_register(*pSurface, pCreateInfo->window);
  }
  return res;
}

bool wp_instance_get_memory_properties(VkPhysicalDevice pd,
                                       VkPhysicalDeviceMemoryProperties *out) {
  wp_instance_data_t inst;
  if (!instance_lookup(pd, &inst) ||
      !inst.get_physical_device_memory_properties) {
    return false;
  }
  inst.get_physical_device_memory_properties(pd, out);
  return true;
}

bool wp_instance_get_format_properties2(VkPhysicalDevice pd, VkFormat format,
                                        VkFormatProperties2 *out) {
  wp_instance_data_t inst;
  if (!instance_lookup(pd, &inst) ||
      !inst.get_physical_device_format_properties2) {
    return false;
  }
  VkFormatProperties2 props = {.sType = VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2};
  props.pNext = out->pNext;
  inst.get_physical_device_format_properties2(pd, format, &props);
  *out = props;
  return true;
}

VKAPI_ATTR VkResult VKAPI_CALL wp_CreateInstance(
    const VkInstanceCreateInfo *pCreateInfo,
    const VkAllocationCallbacks *pAllocator, VkInstance *pInstance) {
  VkLayerInstanceCreateInfo *layer_info =
      (VkLayerInstanceCreateInfo *)pCreateInfo->pNext;
  while (layer_info &&
         !(layer_info->sType == VK_STRUCTURE_TYPE_LOADER_INSTANCE_CREATE_INFO &&
           layer_info->function == VK_LAYER_LINK_INFO)) {
    layer_info = (VkLayerInstanceCreateInfo *)layer_info->pNext;
  }
  if (!layer_info) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }

  PFN_vkGetInstanceProcAddr next_gipa =
      layer_info->u.pLayerInfo->pfnNextGetInstanceProcAddr;
  layer_info->u.pLayerInfo = layer_info->u.pLayerInfo->pNext;

  PFN_vkCreateInstance next_create_instance =
      (PFN_vkCreateInstance)next_gipa(NULL, "vkCreateInstance");
  if (!next_create_instance) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }

  VkInstanceCreateInfo modified_info = *pCreateInfo;
  const char **extension_ptrs = NULL;
  VkExtensionProperties *available_extensions = NULL;

  if (wp_capture_is_target_process()) {
    PFN_vkEnumerateInstanceExtensionProperties enumerate_instance_extensions =
        (PFN_vkEnumerateInstanceExtensionProperties)next_gipa(
            NULL, "vkEnumerateInstanceExtensionProperties");
    uint32_t available_count = 0;
    if (enumerate_instance_extensions &&
        enumerate_instance_extensions(NULL, &available_count, NULL) ==
            VK_SUCCESS &&
        available_count > 0) {
      available_extensions =
          malloc(available_count * sizeof(*available_extensions));
      if (available_extensions &&
          enumerate_instance_extensions(NULL, &available_count,
                                        available_extensions) != VK_SUCCESS) {
        free(available_extensions);
        available_extensions = NULL;
        available_count = 0;
      }
    }

    if (available_extensions) {
      size_t base_count = pCreateInfo->enabledExtensionCount;
      size_t max_count = base_count + REQUIRED_INSTANCE_EXTENSION_COUNT;
      extension_ptrs = malloc(max_count * sizeof(const char *));
      if (extension_ptrs) {
        size_t n = 0;
        for (size_t i = 0; i < base_count; i++) {
          extension_ptrs[n++] = pCreateInfo->ppEnabledExtensionNames[i];
        }
        for (size_t r = 0; r < REQUIRED_INSTANCE_EXTENSION_COUNT; r++) {
          bool present = false;
          for (size_t i = 0; i < base_count; i++) {
            if (strcmp(pCreateInfo->ppEnabledExtensionNames[i],
                       REQUIRED_INSTANCE_EXTENSIONS[r]) == 0) {
              present = true;
              break;
            }
          }
          if (present) {
            continue;
          }
          bool supported = false;
          for (uint32_t a = 0; a < available_count; a++) {
            if (strcmp(available_extensions[a].extensionName,
                       REQUIRED_INSTANCE_EXTENSIONS[r]) == 0) {
              supported = true;
              break;
            }
          }
          if (supported) {
            extension_ptrs[n++] = REQUIRED_INSTANCE_EXTENSIONS[r];
          }
        }
        modified_info.enabledExtensionCount = (uint32_t)n;
        modified_info.ppEnabledExtensionNames = extension_ptrs;
      }
    }
  }

  VkResult res = next_create_instance(&modified_info, pAllocator, pInstance);
  free(extension_ptrs);
  free(available_extensions);
  if (res != VK_SUCCESS) {
    return res;
  }

  instance_register(*pInstance, next_gipa);
  return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL wp_DestroyInstance(
    VkInstance instance, const VkAllocationCallbacks *pAllocator) {
  if (!instance) {
    return;
  }
  wp_instance_data_t inst;
  bool found = instance_lookup(instance, &inst);
  instance_unregister(wp_dispatch_key(instance));
  if (found && inst.destroy_instance) {
    inst.destroy_instance(instance, pAllocator);
  }
}

/* Unfiltered device extension list from the next layer/ICD; caller frees. */
static VkExtensionProperties *
query_device_extensions(VkPhysicalDevice physical_device, uint32_t *out_count) {
  *out_count = 0;
  wp_instance_data_t inst;
  if (!instance_lookup(physical_device, &inst) ||
      !inst.enumerate_device_extension_properties) {
    return NULL;
  }
  uint32_t count = 0;
  if (inst.enumerate_device_extension_properties(physical_device, NULL, &count,
                                                 NULL) != VK_SUCCESS ||
      count == 0) {
    return NULL;
  }
  VkExtensionProperties *props = malloc(count * sizeof(*props));
  if (!props) {
    return NULL;
  }
  VkResult res = inst.enumerate_device_extension_properties(
      physical_device, NULL, &count, props);
  if (res != VK_SUCCESS && res != VK_INCOMPLETE) {
    free(props);
    return NULL;
  }
  *out_count = count;
  return props;
}

static bool extension_listed(const VkExtensionProperties *props, uint32_t count,
                             const char *name) {
  for (uint32_t i = 0; i < count; i++) {
    if (strcmp(props[i].extensionName, name) == 0) {
      return true;
    }
  }
  return false;
}

static bool is_web_hidden_device_extension(const char *name) {
  for (size_t i = 0; i < WEB_HIDDEN_DEVICE_EXTENSION_COUNT; i++) {
    if (strcmp(name, WEB_HIDDEN_DEVICE_EXTENSIONS[i]) == 0) {
      return true;
    }
  }
  return false;
}

static VKAPI_ATTR VkResult VKAPI_CALL wp_EnumerateDeviceExtensionProperties(
    VkPhysicalDevice physicalDevice, const char *pLayerName,
    uint32_t *pPropertyCount, VkExtensionProperties *pProperties) {
  wp_instance_data_t inst;
  if (!instance_lookup(physicalDevice, &inst) ||
      !inst.enumerate_device_extension_properties) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  if (pLayerName || !wp_capture_is_web_process()) {
    return inst.enumerate_device_extension_properties(
        physicalDevice, pLayerName, pPropertyCount, pProperties);
  }

  uint32_t all_count = 0;
  VkExtensionProperties *all =
      query_device_extensions(physicalDevice, &all_count);
  if (!all) {
    return inst.enumerate_device_extension_properties(
        physicalDevice, pLayerName, pPropertyCount, pProperties);
  }

  uint32_t kept = 0;
  for (uint32_t i = 0; i < all_count; i++) {
    if (!is_web_hidden_device_extension(all[i].extensionName)) {
      all[kept++] = all[i];
    }
  }

  VkResult res = VK_SUCCESS;
  if (!pProperties) {
    *pPropertyCount = kept;
  } else {
    uint32_t n = *pPropertyCount < kept ? *pPropertyCount : kept;
    memcpy(pProperties, all, n * sizeof(*all));
    *pPropertyCount = n;
    if (n < kept) {
      res = VK_INCOMPLETE;
    }
  }
  free(all);
  return res;
}

VKAPI_ATTR VkResult VKAPI_CALL wp_CreateDevice(
    VkPhysicalDevice physicalDevice, const VkDeviceCreateInfo *pCreateInfo,
    const VkAllocationCallbacks *pAllocator, VkDevice *pDevice) {
  VkLayerDeviceCreateInfo *layer_info =
      (VkLayerDeviceCreateInfo *)pCreateInfo->pNext;
  while (layer_info &&
         !(layer_info->sType == VK_STRUCTURE_TYPE_LOADER_DEVICE_CREATE_INFO &&
           layer_info->function == VK_LAYER_LINK_INFO)) {
    layer_info = (VkLayerDeviceCreateInfo *)layer_info->pNext;
  }
  if (!layer_info) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }

  PFN_vkGetInstanceProcAddr next_gipa =
      layer_info->u.pLayerInfo->pfnNextGetInstanceProcAddr;
  PFN_vkGetDeviceProcAddr next_gdpa =
      layer_info->u.pLayerInfo->pfnNextGetDeviceProcAddr;
  layer_info->u.pLayerInfo = layer_info->u.pLayerInfo->pNext;

  wp_instance_data_t inst;
  bool have_instance = instance_lookup(physicalDevice, &inst);
  PFN_vkCreateDevice next_create_device = (PFN_vkCreateDevice)next_gipa(
      have_instance ? inst.instance : VK_NULL_HANDLE, "vkCreateDevice");
  if (!next_create_device) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }

  VkDeviceCreateInfo modified_info = *pCreateInfo;
  const char **extension_ptrs = NULL;

  if (wp_capture_is_target_process()) {
    uint32_t supported_count = 0;
    VkExtensionProperties *supported =
        query_device_extensions(physicalDevice, &supported_count);
    size_t base_count = pCreateInfo->enabledExtensionCount;
    size_t max_count = base_count + REQUIRED_DEVICE_EXTENSION_COUNT;
    extension_ptrs = malloc(max_count * sizeof(const char *));
    if (extension_ptrs) {
      size_t n = 0;
      for (size_t i = 0; i < base_count; i++) {
        extension_ptrs[n++] = pCreateInfo->ppEnabledExtensionNames[i];
      }
      for (size_t r = 0; r < REQUIRED_DEVICE_EXTENSION_COUNT; r++) {
        bool present = false;
        for (size_t i = 0; i < base_count; i++) {
          if (strcmp(pCreateInfo->ppEnabledExtensionNames[i],
                     REQUIRED_DEVICE_EXTENSIONS[r]) == 0) {
            present = true;
            break;
          }
        }
        /* if the support query failed, keep the old inject-unconditionally
         * behaviour rather than silently dropping capture support */
        if (!present &&
            (!supported || extension_listed(supported, supported_count,
                                            REQUIRED_DEVICE_EXTENSIONS[r]))) {
          extension_ptrs[n++] = REQUIRED_DEVICE_EXTENSIONS[r];
        }
      }
      modified_info.enabledExtensionCount = (uint32_t)n;
      modified_info.ppEnabledExtensionNames = extension_ptrs;
    }
    free(supported);
  }

  VkResult res =
      next_create_device(physicalDevice, &modified_info, pAllocator, pDevice);
  free(extension_ptrs);

  WP_LOG(
      "create_device: injected required extensions, next-in-chain returned %d",
      (int)res);

  if (res != VK_SUCCESS) {
    return res;
  }

  if (wp_capture_is_target_process() && have_instance &&
      inst.get_physical_device_properties) {
    VkPhysicalDeviceDrmPropertiesEXT drm;
    bool has_render_node = query_render_node(physicalDevice, &drm);
    VkPhysicalDeviceProperties props;
    inst.get_physical_device_properties(physicalDevice, &props);
    if (has_render_node) {
      WP_LOG("create_device: physical device \"%s\" (vendor=0x%04x "
             "device=0x%04x) render node=%" PRId64 ":%" PRId64,
             props.deviceName, props.vendorID, props.deviceID, drm.renderMajor,
             drm.renderMinor);
    } else {
      WP_LOG("create_device: physical device \"%s\" (vendor=0x%04x "
             "device=0x%04x) render node unavailable "
             "(no VK_EXT_physical_device_drm)",
             props.deviceName, props.vendorID, props.deviceID);
    }
  }

  wp_device_data_t *data =
      wp_device_data_create(*pDevice, physicalDevice, next_gdpa);
  if (!data) {
    return VK_ERROR_OUT_OF_HOST_MEMORY;
  }

  return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL
wp_DestroyDevice(VkDevice device, const VkAllocationCallbacks *pAllocator) {
  wp_device_data_t *data = wp_device_data_find(wp_dispatch_key(device));
  PFN_vkDestroyDevice real_destroy = NULL;
  if (data && data->next_gdpa) {
    real_destroy =
        (PFN_vkDestroyDevice)data->next_gdpa(device, "vkDestroyDevice");
  }
  wp_device_data_remove(wp_dispatch_key(device));
  if (real_destroy) {
    real_destroy(device, pAllocator);
  }
}

typedef struct {
  const char *name;
  PFN_vkVoidFunction fn;
} wp_instance_fn_entry_t;

WP_VK_EXPORT VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL
vkGetInstanceProcAddr(VkInstance instance, const char *pName) {
  static const wp_instance_fn_entry_t table[] = {
      {"vkGetInstanceProcAddr", (PFN_vkVoidFunction)vkGetInstanceProcAddr},
      {"vkCreateInstance", (PFN_vkVoidFunction)wp_CreateInstance},
      {"vkDestroyInstance", (PFN_vkVoidFunction)wp_DestroyInstance},
      {"vkCreateDevice", (PFN_vkVoidFunction)wp_CreateDevice},
      {"vkEnumerateDeviceExtensionProperties",
       (PFN_vkVoidFunction)wp_EnumerateDeviceExtensionProperties},
      {"vkEnumeratePhysicalDevices",
       (PFN_vkVoidFunction)wp_EnumeratePhysicalDevices},
      {"vkEnumeratePhysicalDeviceGroups",
       (PFN_vkVoidFunction)wp_EnumeratePhysicalDeviceGroups},
      {"vkEnumeratePhysicalDeviceGroupsKHR",
       (PFN_vkVoidFunction)wp_EnumeratePhysicalDeviceGroups},
      {"vkGetDeviceProcAddr", (PFN_vkVoidFunction)vkGetDeviceProcAddr},
      {"vkCreateXlibSurfaceKHR", (PFN_vkVoidFunction)wp_CreateXlibSurfaceKHR},
  };
  for (size_t i = 0; i < sizeof(table) / sizeof(table[0]); i++) {
    if (strcmp(pName, table[i].name) == 0) {
      return table[i].fn;
    }
  }

  wp_instance_data_t inst;
  if (!instance_lookup(instance, &inst) || !inst.next_gipa) {
    return NULL;
  }
  return inst.next_gipa(instance, pName);
}
