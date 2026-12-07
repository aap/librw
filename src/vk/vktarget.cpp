#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <assert.h>

#include "../rwbase.h"
#include "../rwerror.h"
#include "../rwplg.h"
#include "../rwengine.h"
#include "../rwpipeline.h"
#include "../rwobjects.h"

#include "rwvk.h"
#include "rwvkpipe.h"
#include "vkdevice.h"
#include "vkraster.h"
#include "vkstate.h"
#include "vktarget.h"

#define PLUGIN_ID ID_DRIVER

namespace rw {
namespace vk {

#ifdef RW_VULKAN

struct Target
{
	Raster *fb;		// camera's frame buffer, maybe a subraster
	Raster *zb;
	VkImage colorImage;
	VkImageView colorView;
	VkImageView resolveView;	// swapchain image when multisampled
	VkImageView depthView;
	uint32 samples;
	VkFormat colorFormat;
	VkFormat depthFormat;
	VkExtent2D extent;
	Rect rect;		// viewport in the image's rows
	bool bottomUp;	// camera textures keep gl's row order, row 0 is the bottom
};

static Target target;
static bool rendering;

void
layoutMasks(VkImageLayout layout, VkPipelineStageFlags2 *stage, VkAccessFlags2 *access)
{
	switch(layout){
	case VK_IMAGE_LAYOUT_UNDEFINED:
		*stage = VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT;
		*access = 0;
		break;
	case VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL:
		*stage = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
		*access = VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
		break;
	case VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL:
	case VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL:
		*stage = VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT;
		*access = VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
		break;
	case VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL:
		*stage = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
		*access = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT;
		break;
	case VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL:
		*stage = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT;
		*access = VK_ACCESS_2_TRANSFER_READ_BIT;
		break;
	case VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL:
		*stage = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT;
		*access = VK_ACCESS_2_TRANSFER_WRITE_BIT;
		break;
	case VK_IMAGE_LAYOUT_PRESENT_SRC_KHR:
		// the semaphore orders presentation, nothing to wait on
		*stage = VK_PIPELINE_STAGE_2_NONE;
		*access = 0;
		break;
	default:
		*stage = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
		*access = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
		break;
	}
}

void
transitionImage(VkCommandBuffer cmd, VkImage image, VkImageAspectFlags aspect,
	VkImageLayout oldLayout, VkImageLayout newLayout)
{
	if(oldLayout == newLayout)
		return;
	VkImageMemoryBarrier2 b = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2 };
	layoutMasks(oldLayout, &b.srcStageMask, &b.srcAccessMask);
	layoutMasks(newLayout, &b.dstStageMask, &b.dstAccessMask);
	// the swapchain's acquire semaphore waits at color output, start the transition there too
	if(oldLayout == VK_IMAGE_LAYOUT_UNDEFINED || oldLayout == VK_IMAGE_LAYOUT_PRESENT_SRC_KHR)
		b.srcStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
	b.oldLayout = oldLayout;
	b.newLayout = newLayout;
	b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	b.image = image;
	b.subresourceRange.aspectMask = aspect;
	b.subresourceRange.levelCount = VK_REMAINING_MIP_LEVELS;
	b.subresourceRange.layerCount = VK_REMAINING_ARRAY_LAYERS;
	VkDependencyInfo dep = { VK_STRUCTURE_TYPE_DEPENDENCY_INFO };
	dep.imageMemoryBarrierCount = 1;
	dep.pImageMemoryBarriers = &b;
	vkCmdPipelineBarrier2(cmd, &dep);
}

// color image of a camera raster, the swapchain for Raster::CAMERA
static void
transitionColor(VkCommandBuffer cmd, Raster *fb, VkImageLayout layout)
{
	if(fb->type == Raster::CAMERA){
		VkImageLayout *l = getSwapchainLayout();
		transitionImage(cmd, getSwapchainImage(), VK_IMAGE_ASPECT_COLOR_BIT, *l, layout);
		*l = layout;
	}else
		transitionRaster(cmd, fb, layout);
}

static Rect
getFramebufferRect(Raster *frameBuffer, VkExtent2D extent)
{
	Rect r;
	r.x = 0;
	r.y = 0;
	r.w = extent.width;
	r.h = extent.height;
	// Got a subraster, vulkan's y is from the top
	if(frameBuffer != frameBuffer->parent){
		r.x = frameBuffer->offsetX;
		r.y = frameBuffer->offsetY;
		r.w = frameBuffer->width;
		r.h = frameBuffer->height;
	}
	// gl's rows count from the bottom
	if(frameBuffer->parent->type == Raster::CAMERATEXTURE)
		r.y = frameBuffer->parent->height - r.y - r.h;
	return r;
}

static void
setFrameBuffer(Camera *cam)
{
	Raster *fb = cam->frameBuffer->parent;
	Raster *zb = cam->zBuffer ? cam->zBuffer->parent : nil;
	assert(fb);
	assert(fb->type == Raster::CAMERA || fb->type == Raster::CAMERATEXTURE);

	if(rendering && (target.fb == nil || target.fb->parent != fb || target.zb != zb))
		endRendering();

	target.fb = cam->frameBuffer;
	target.zb = zb;
	if(fb->type == Raster::CAMERA){
		target.colorImage = getSwapchainImage();
		target.colorView = getSwapchainView();
		target.colorFormat = vkGlobals.colorFormat;
		target.extent = vkGlobals.extent;
		target.samples = vkGlobals.msaaSamples > 1 ? vkGlobals.msaaSamples : 1;
	}else{
		VkRaster *natfb = GETVKRASTEREXT(fb);
		target.colorImage = natfb->image;
		target.colorView = natfb->view;
		target.colorFormat = natfb->format;
		target.extent.width = fb->width;
		target.extent.height = fb->height;
		target.samples = 1;
	}
	target.resolveView = VK_NULL_HANDLE;
	if(target.samples > 1){
		target.resolveView = target.colorView;
		target.colorView = vkGlobals.msaaColorView;
	}
	if(zb){
		VkRaster *natzb = GETVKRASTEREXT(zb);
		// the z raster isn't read back, multisampled depth takes its place as gl's default framebuffer does
		target.depthView = target.samples > 1 ? vkGlobals.msaaDepthView : natzb->view;
		target.depthFormat = natzb->format;
		// a z-buffer smaller than the color target limits the render area
		if((uint32)zb->width < target.extent.width) target.extent.width = zb->width;
		if((uint32)zb->height < target.extent.height) target.extent.height = zb->height;
	}else{
		target.depthView = VK_NULL_HANDLE;
		target.depthFormat = VK_FORMAT_UNDEFINED;
	}
	target.rect = getFramebufferRect(cam->frameBuffer, target.extent);
	target.bottomUp = fb->type == Raster::CAMERATEXTURE;
}

static void
setViewport(VkCommandBuffer cmd)
{
	Rect r = target.rect;
	// the shaders turn gl's clip space into vulkan's,
	// a negative height flips it back for bottom up images
	VkViewport vp;
	vp.x = (float)r.x;
	vp.y = (float)(target.bottomUp ? r.y + r.h : r.y);
	vp.width = (float)r.w;
	vp.height = (float)(target.bottomUp ? -r.h : r.h);
	vp.minDepth = 0.0f;
	vp.maxDepth = 1.0f;
	vkCmdSetViewport(cmd, 0, 1, &vp);
	VkRect2D sc;
	sc.offset.x = r.x;
	sc.offset.y = r.y;
	sc.extent.width = r.w;
	sc.extent.height = r.h;
	vkCmdSetScissor(cmd, 0, 1, &sc);
}

void
beginRendering(void)
{
	if(rendering)
		return;
	assert(target.fb);
	beginFrame();
	VkCommandBuffer cmd = vkGlobals.cmd;
	Raster *fb = target.fb->parent;

	transitionColor(cmd, fb, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
	if(target.zb && target.samples == 1)
		transitionRaster(cmd, target.zb, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);

	VkRenderingAttachmentInfo color = { VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO };
	color.imageView = target.colorView;
	color.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
	color.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
	color.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
	if(target.resolveView){
		color.resolveMode = VK_RESOLVE_MODE_AVERAGE_BIT;
		color.resolveImageView = target.resolveView;
		color.resolveImageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
	}

	VkRenderingAttachmentInfo depth = { VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO };
	depth.imageView = target.depthView;
	depth.imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
	depth.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
	depth.storeOp = VK_ATTACHMENT_STORE_OP_STORE;

	VkRenderingInfo info = { VK_STRUCTURE_TYPE_RENDERING_INFO };
	info.renderArea.extent = target.extent;
	info.layerCount = 1;
	info.colorAttachmentCount = 1;
	setRenderTargetFormats(target.colorFormat, target.depthFormat, target.samples, target.bottomUp);
	info.pColorAttachments = &color;
	if(target.zb){
		info.pDepthAttachment = &depth;
		if(hasStencil(target.depthFormat))
			info.pStencilAttachment = &depth;
	}
	vkCmdBeginRendering(cmd, &info);
	rendering = true;
	setViewport(cmd);
}

void
endRendering(void)
{
	if(!rendering)
		return;
	vkCmdEndRendering(vkGlobals.cmd);
	rendering = false;
}

bool inRendering(void) { return rendering; }

void
beginUpdate(Camera *cam)
{
	float view[16], proj[16];
	beginFrame();
	// View Matrix
	Matrix inv;
	Matrix::invert(&inv, cam->getFrame()->getLTM());
	// Since we're looking into positive Z,
	// flip x to get a left handed view space
	view[0]  = -inv.right.x;
	view[1]  =  inv.right.y;
	view[2]  =  inv.right.z;
	view[3]  =  0.0f;
	view[4]  = -inv.up.x;
	view[5]  =  inv.up.y;
	view[6]  =  inv.up.z;
	view[7]  =  0.0f;
	view[8]  =  -inv.at.x;
	view[9]  =   inv.at.y;
	view[10] =  inv.at.z;
	view[11] =  0.0f;
	view[12] = -inv.pos.x;
	view[13] =  inv.pos.y;
	view[14] =  inv.pos.z;
	view[15] =  1.0f;
	memcpy(&cam->devView, &view, sizeof(RawMatrix));
	setViewMatrix(view);

	// Projection Matrix
	float32 invwx = 1.0f/cam->viewWindow.x;
	float32 invwy = 1.0f/cam->viewWindow.y;
	float32 invz = 1.0f/(cam->farPlane-cam->nearPlane);

	proj[0] = invwx;
	proj[1] = 0.0f;
	proj[2] = 0.0f;
	proj[3] = 0.0f;

	proj[4] = 0.0f;
	proj[5] = invwy;
	proj[6] = 0.0f;
	proj[7] = 0.0f;

	proj[8] = cam->viewOffset.x*invwx;
	proj[9] = cam->viewOffset.y*invwy;
	proj[12] = -proj[8];
	proj[13] = -proj[9];
	if(cam->projection == Camera::PERSPECTIVE){
		proj[10] = (cam->farPlane+cam->nearPlane)*invz;
		proj[11] = 1.0f;

		proj[14] = -2.0f*cam->nearPlane*cam->farPlane*invz;
		proj[15] = 0.0f;
	}else{
		proj[10] = 2.0f*invz;
		proj[11] = 0.0f;

		proj[14] = -(cam->farPlane+cam->nearPlane)*invz;
		proj[15] = 1.0f;
	}
	memcpy(&cam->devProj, &proj, sizeof(RawMatrix));
	setProjectionMatrix(proj);

	setFogPlanes(cam->fogPlane, cam->farPlane);

	setFrameBuffer(cam);
	if(rendering)
		setViewport(vkGlobals.cmd);
}

void
endUpdate(Camera *cam)
{
	endRendering();
}

void
clearCamera(Camera *cam, RGBA *col, uint32 mode)
{
	RGBAf colf;

	beginFrame();
	setFrameBuffer(cam);
	beginRendering();

	convColor(&colf, col);
	VkClearAttachment att[2];
	int n = 0;
	if(mode & Camera::CLEARIMAGE){
		att[n].aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
		att[n].colorAttachment = 0;
		att[n].clearValue.color.float32[0] = colf.red;
		att[n].clearValue.color.float32[1] = colf.green;
		att[n].clearValue.color.float32[2] = colf.blue;
		att[n].clearValue.color.float32[3] = colf.alpha;
		n++;
	}
	if(target.zb && mode & (Camera::CLEARZ|Camera::CLEARSTENCIL)){
		VkImageAspectFlags aspect = 0;
		if(mode & Camera::CLEARZ)
			aspect |= VK_IMAGE_ASPECT_DEPTH_BIT;
		if(mode & Camera::CLEARSTENCIL && hasStencil(target.depthFormat))
			aspect |= VK_IMAGE_ASPECT_STENCIL_BIT;
		if(aspect){
			att[n].aspectMask = aspect;
			att[n].colorAttachment = 0;
			att[n].clearValue.depthStencil.depth = 1.0f;
			att[n].clearValue.depthStencil.stencil = 0;
			n++;
		}
	}
	if(n == 0)
		return;

	// only the part of the framebuffer that is subrastered
	VkClearRect rect;
	rect.rect.offset.x = target.rect.x;
	rect.rect.offset.y = target.rect.y;
	rect.rect.extent.width = target.rect.w;
	rect.rect.extent.height = target.rect.h;
	rect.baseArrayLayer = 0;
	rect.layerCount = 1;
	vkCmdClearAttachments(vkGlobals.cmd, n, att, 1, &rect);
}

bool32
rasterRenderFast(Raster *raster, int32 x, int32 y)
{
	beginFrame();
	Raster *src = raster;
	Raster *dst = Raster::getCurrentContext();

	switch(dst->type){
	case Raster::NORMAL:
	case Raster::TEXTURE:
	case Raster::CAMERATEXTURE:
		switch(src->type){
		case Raster::CAMERA:
			{
			// copies can't happen inside a render pass, the next draw begins it again
			bool wasRendering = rendering;
			endRendering();
			VkCommandBuffer cmd = vkGlobals.cmd;
			VkRaster *natdst = GETVKRASTEREXT(dst);
			VkImageLayout dstLayout = natdst->layout;

			transitionColor(cmd, src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
			transitionRaster(cmd, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);

			// blit converts the swapchain's bgra, copy sizes are 1:1
			// camera size can be ahead of the swapchain after a resize
			int32 w = src->width;
			int32 h = src->height;
			if(w > (int32)vkGlobals.extent.width) w = vkGlobals.extent.width;
			if(h > (int32)vkGlobals.extent.height) h = vkGlobals.extent.height;
			VkImageBlit blit = {};
			blit.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
			blit.srcSubresource.layerCount = 1;
			blit.srcOffsets[1].x = w;
			blit.srcOffsets[1].y = h;
			blit.srcOffsets[1].z = 1;
			blit.dstSubresource = blit.srcSubresource;
			// the swapchain is top down, the texture has gl's rows: flip into rows from the bottom
			blit.dstOffsets[0].x = x;
			blit.dstOffsets[0].y = dst->height - y;
			blit.dstOffsets[1].x = x + w;
			blit.dstOffsets[1].y = dst->height - y - h;
			blit.dstOffsets[1].z = 1;
			VkImage srcImage = getSwapchainImage();
			vkCmdBlitImage(cmd, srcImage, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
				natdst->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit, VK_FILTER_NEAREST);

			transitionColor(cmd, src, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
			transitionRaster(cmd, dst, dstLayout == VK_IMAGE_LAYOUT_UNDEFINED ?
				VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : dstLayout);
			if(wasRendering)
				beginRendering();
			}
			return 1;
		}
		break;
	}
	return 0;
}

bool32
readbackRaster(Raster *raster, uint8 *out)
{
	beginFrame();
	Raster *fb = raster->parent;
	if(fb->type != Raster::CAMERA && fb->type != Raster::CAMERATEXTURE){
		RWERROR((ERR_INVRASTER));
		return 0;
	}
	VkImage image;
	VkFormat format;
	uint32 w, h;
	if(fb->type == Raster::CAMERA){
		image = getSwapchainImage();
		format = vkGlobals.colorFormat;
		w = vkGlobals.extent.width;
		h = vkGlobals.extent.height;
	}else{
		VkRaster *nat = GETVKRASTEREXT(fb);
		image = nat->image;
		format = nat->format;
		w = fb->width;
		h = fb->height;
	}
	bool bgra = format == VK_FORMAT_B8G8R8A8_UNORM || format == VK_FORMAT_B8G8R8A8_SRGB;
	if(!bgra && format != VK_FORMAT_R8G8B8A8_UNORM && format != VK_FORMAT_R8G8B8A8_SRGB){
		RWERROR((ERR_INVRASTER));
		return 0;
	}
	// a subraster reads its own rect
	int32 ox = 0, oy = 0;
	if(raster != fb){
		ox = raster->offsetX;
		oy = raster->offsetY;
		w = raster->width;
		h = raster->height;
		if(fb->type == Raster::CAMERATEXTURE)
			oy = fb->height - oy - h;
	}

	VkBufferCreateInfo bi = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
	bi.size = (VkDeviceSize)w*h*4;
	bi.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
	VmaAllocationCreateInfo ai = {};
	ai.usage = VMA_MEMORY_USAGE_AUTO;
	ai.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
	VkBuffer buf;
	VmaAllocation alloc;
	VmaAllocationInfo allocInfo;
	if(vmaCreateBuffer(vkGlobals.allocator, &bi, &ai, &buf, &alloc, &allocInfo) != VK_SUCCESS){
		RWERROR((ERR_ALLOC, (uint32)bi.size));
		return 0;
	}

	// what the frame drew so far has to be finished first
	bool wasRendering = rendering;
	endRendering();
	submitAndWait();

	VkCommandBuffer cmd = beginOneTimeCmd();
	VkImageLayout old;
	if(fb->type == Raster::CAMERA)
		old = *getSwapchainLayout();
	else
		old = GETVKRASTEREXT(fb)->layout;
	transitionImage(cmd, image, VK_IMAGE_ASPECT_COLOR_BIT, old, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
	VkBufferImageCopy copy = {};
	copy.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
	copy.imageSubresource.layerCount = 1;
	copy.imageOffset.x = ox;
	copy.imageOffset.y = oy;
	copy.imageExtent.width = w;
	copy.imageExtent.height = h;
	copy.imageExtent.depth = 1;
	vkCmdCopyImageToBuffer(cmd, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buf, 1, &copy);
	// back to where it was, the tracked layout stays right
	transitionImage(cmd, image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
		old == VK_IMAGE_LAYOUT_UNDEFINED ? VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL : old);
	endOneTimeCmd(cmd);
	if(old == VK_IMAGE_LAYOUT_UNDEFINED){
		if(fb->type == Raster::CAMERA)
			*getSwapchainLayout() = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
		else
			GETVKRASTEREXT(fb)->layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
	}

	vmaInvalidateAllocation(vkGlobals.allocator, alloc, 0, VK_WHOLE_SIZE);
	uint8 *in = (uint8*)allocInfo.pMappedData;
	uint32 n = w*h;
	for(uint32 i = 0; i < n; i++){
		out[0] = in[bgra ? 2 : 0];
		out[1] = in[1];
		out[2] = in[bgra ? 0 : 2];
		// the swapchain's alpha means nothing
		out[3] = fb->type == Raster::CAMERA ? 0xFF : in[3];
		in += 4;
		out += 4;
	}
	vmaDestroyBuffer(vkGlobals.allocator, buf, alloc);

	if(wasRendering)
		beginRendering();
	return 1;
}

#endif

}
}
