// Copyright 2025-2026, NVIDIA CORPORATION.
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Auxiliary allocation collection helpers.
 * @author Jakob Bornecrantz <tbornecrantz@nvidia.com>
 * @ingroup aux_allocation
 */

#include "xrt/xrt_allocation_collection_native.h"
#include "xrt/xrt_allocation_collection_vk.h"

#include "util/u_handles.h"

#include "vk/vk_helpers.h"
#include "vk/vk_image_collection.h"

#include "a_allocator.h"


/*
 *
 * Exported functions.
 *
 */

xrt_result_t
a_allocator_allocate(struct vk_bundle *vk,
                     const struct xrt_swapchain_create_info *xscci,
                     uint32_t image_count,
                     struct xrt_allocation_collection **out_xac)
{
#if defined(XRT_OS_LINUX) || defined(XRT_OS_WINDOWS) || defined(XRT_OS_ANDROID) || defined(XRT_OS_OSX)
	// On Linux, Windows, Android, and macOS (VK_EXT_metal_objects), use Vulkan allocation collection.
	xrt_result_t xret = vk_xac_allocate(vk, xscci, image_count, out_xac);
	XVK_CHK_ALWAYS_RET(xret, "vk_xac_allocate");
#else
#error "Unsupported platform"
#endif
}

xrt_result_t
a_allocator_import_from_native_images(struct vk_bundle *vk,
                                      const struct xrt_swapchain_create_info *xscci,
                                      struct xrt_image_native *native_images,
                                      uint32_t image_count,
                                      struct xrt_allocation_collection **out_xac)
{
#if defined(XRT_OS_LINUX) || defined(XRT_OS_WINDOWS) || defined(XRT_OS_ANDROID) || defined(XRT_OS_OSX)
	// Import from native images using Vulkan.
	// This is platform-independent as it imports existing native handles.
	return vk_xac_from_native_images(vk, xscci, native_images, image_count, out_xac);
#else
#error "Unsupported platform"
#endif
}

xrt_result_t
a_allocator_ensure_vk_images(struct vk_bundle *vk,
                             struct xrt_allocation_collection *xac,
                             struct xrt_allocation_collection **out_xac)
{
	xrt_result_t xret = XRT_ERROR_ALLOCATION;

	// Check if the collection already supports VkImage.
	bool supports_swapchain_info = false;
	bool supports_vk_device = false;
	bool supports_metal_device = false;
	bool supports_vk_image = false;
	bool supports_native_images = false;
	bool supports_metal_texture = false;

	for (uint32_t i = 0; i < xac->supported_properties_count; i++) {
		switch (xac->supported_properties[i].property) {
		case XRT_ALLOCATION_PROPERTY_SWAPCHAIN_INFO: supports_swapchain_info = true; break;
		case XRT_ALLOCATION_PROPERTY_VK_DEVICE: supports_vk_device = true; break;
		case XRT_ALLOCATION_PROPERTY_METAL_DEVICE: supports_metal_device = true; break;
		}
	}

	for (uint32_t i = 0; i < xac->supported_types_count; i++) {
		switch (xac->supported_types[i].type) {
		case XRT_ALLOCATION_TYPE_VULKAN_IMAGE: supports_vk_image = true; break;
		case XRT_ALLOCATION_TYPE_NATIVE_IMAGE: supports_native_images = true; break;
		case XRT_ALLOCATION_TYPE_METAL_TEXTURE: supports_metal_texture = true; break;
		case XRT_ALLOCATION_TYPE_IOSURFACE: break; // Not used.
		}
	}

	// If it already supports VkImage, check if it uses the same VkDevice.
	if (supports_vk_image && supports_vk_device) {
		VkDevice xac_device = VK_NULL_HANDLE;
		xret = xrt_allocation_collection_get_vk_device(xac, &xac_device);
		XVK_CHK_AND_RET(xret, "xrt_allocation_collection_get_vk_device");
		if (xret == XRT_SUCCESS && xac_device == vk->device) {
			// Same VkDevice, just return it with a reference.
			xrt_allocation_collection_reference(out_xac, xac);
			return XRT_SUCCESS;
		}
		// Different VkDevice or couldn't get property, need to convert.
	}

	// Check if the collection supports native images.
	if (supports_native_images && supports_swapchain_info) {
		// Get the swapchain info.
		struct xrt_swapchain_create_info xscci;
		xret = xrt_allocation_collection_get_swapchain_info(xac, &xscci);
		XVK_CHK_AND_RET(xret, "xrt_allocation_collection_get_swapchain_info");

		// Allocate native images array.
		uint32_t image_count = xac->image_count;
		struct xrt_image_native *native_images = U_TYPED_ARRAY_CALLOC(struct xrt_image_native, image_count);
		if (native_images == NULL) {
			U_LOG_E("Failed to allocate native images array");
			return XRT_ERROR_ALLOCATION;
		}

		// Get the native images.
		xret = xrt_allocation_collection_get_native_images(xac, native_images);
		XVK_CHK_ONLY_PRINT(xret, "xrt_allocation_collection_get_native_images");
		if (xret != XRT_SUCCESS) {
			free(native_images);
			return xret;
		}

		// Import them into a new collection.
		xret = a_allocator_import_from_native_images( //
		    vk,                                       //
		    &xscci,                                   //
		    native_images,                            //
		    image_count,                              //
		    out_xac);                                 //
		XVK_CHK_ONLY_PRINT(xret, "a_allocator_import_from_native_images");

		// On failure, unref the native images.
		if (xret != XRT_SUCCESS) {
			for (uint32_t i = 0; i < image_count; i++) {
				u_graphics_buffer_unref(&native_images[i].handle);
			}
		}

		// Free the native images array (ownership transferred to new collection or freed on error).
		free(native_images);
		if (xret == XRT_SUCCESS) {
			return xret;
		}
	}

	VK_ERROR(vk,
	         "All methods to ensure VkImage failed!"
	         "\n\tsupports_swapchain_info: %s"
	         "\n\tsupports_vk_device: %s"
	         "\n\tsupports_metal_device: %s"
	         "\n\tsupports_vk_image: %s"
	         "\n\tsupports_native_images: %s"
	         "\n\tsupports_metal_texture: %s",
	         supports_swapchain_info ? "true" : "false", //
	         supports_vk_device ? "true" : "false",      //
	         supports_metal_device ? "true" : "false",   //
	         supports_vk_image ? "true" : "false",       //
	         supports_native_images ? "true" : "false",  //
	         supports_metal_texture ? "true" : "false"); //

	// No supported conversion path.
	return XRT_ERROR_ALLOCATION;
}
