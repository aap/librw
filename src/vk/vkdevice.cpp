#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <assert.h>
#include <thread>
#include <chrono>
#include <mutex>
#include <condition_variable>

#include "../rwbase.h"
#include "../rwerror.h"
#include "../rwplg.h"
#include "../rwrender.h"
#include "../rwengine.h"
#include "../rwpipeline.h"
#include "../rwobjects.h"
#ifdef RW_VULKAN

// before glfw so it declares its vulkan functions
#include <volk.h>
#include "rwvk.h"
#include "rwvkpipe.h"
#include "vkdevice.h"
#include "vkraster.h"
#include "vkshader.h"
#include "vkstate.h"
#include "vktarget.h"
#include "vkimmed.h"
#include "vkpipe.h"
#ifdef LIBRW_SDL2
#include <SDL_vulkan.h>
#elif defined(LIBRW_SDL3)
#include <SDL3/SDL_vulkan.h>
#endif
#include <VkBootstrap.h>

#define PLUGIN_ID 0

namespace rw {
namespace vk {

VkGlobals vkGlobals;
VkCaps vkCaps;

static void getWindowSize(int *w, int *h);

#define VKCHECK(x) checkResult(x, #x)

static bool32
checkResult(VkResult res, const char *what)
{
	if(res == VK_SUCCESS)
		return 1;
	char msg[256];
	snprintf(msg, sizeof(msg), "%s: VkResult %d", what, res);
	RWERROR((ERR_GENERAL, msg));
	return 0;
}

/*
 * Frames and deferred destruction
 */

void
deferDestroy(void (*fn)(void*), void *arg)
{
	// between frames the last submitted frame is the one that may still use it
	int i = vkGlobals.frameStarted ? vkGlobals.frame : (vkGlobals.frame+vkGlobals.numFrames-1) % vkGlobals.numFrames;
	VkFrame *f = &vkGlobals.frames[i];
	if(f->numDeferred >= f->maxDeferred){
		f->maxDeferred = f->maxDeferred ? f->maxDeferred*2 : 64;
		f->deferred = (DeferredDestroy*)rwRealloc(f->deferred, f->maxDeferred*sizeof(DeferredDestroy),
			MEMDUR_EVENT | ID_DRIVER);
	}
	f->deferred[f->numDeferred].fn = fn;
	f->deferred[f->numDeferred].arg = arg;
	f->numDeferred++;
}

static const int32 allDeferred = 0x7FFFFFFF;

static void
runDeferred(VkFrame *f, int32 max)
{
	int32 i;
	// a callback may defer again, that goes to the end of the list
	for(i = 0; i < f->numDeferred && i < max; i++)
		f->deferred[i].fn(f->deferred[i].arg);
	f->numDeferred -= i;
	if(f->numDeferred)
		memmove(f->deferred, f->deferred+i, f->numDeferred*sizeof(DeferredDestroy));
}

/*
 * Uploads
 */

static const uint32 stagingRingSize = 32*1024*1024;

struct ImageUpload
{
	VkImage image;	// nil when cancelled
	VkImageAspectFlags aspect;
	VkImageLayout oldLayout;
	int32 numMips;
	VkBuffer src;
	bool32 genMips;
	int32 width, height;	// of level 0, for mips and kept levels
	// levels not written are copied from here, the image it replaces
	VkImage keepFrom;
	VkImageLayout keepLayout;
	uint32 givenLevels;	// levels written explicitly, not generated
	int32 numRegions;
	VkBufferImageCopy regions[16];
};

struct BufferUpload
{
	VkBuffer dst;	// nil when cancelled
	VkBuffer src;
	VkBufferCopy region;
};

struct OwnStaging
{
	VkBuffer buf;
	VmaAllocation alloc;
};

static ImageUpload *imageUploads;
static int32 numImageUploads, maxImageUploads;
static BufferUpload *bufferUploads;
static int32 numBufferUploads, maxBufferUploads;
// staging buffers that didn't fit the ring, freed once their uploads are recorded
static OwnStaging *ownStaging;
static int32 numOwnStaging, maxOwnStaging;
static VkImageMemoryBarrier2 *barriers;
static int32 maxBarriers;

static bool32
createStagingRing(void)
{
	VkBufferCreateInfo bci = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
	bci.size = stagingRingSize;
	bci.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
	bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
	VmaAllocationCreateInfo aci = {};
	aci.usage = VMA_MEMORY_USAGE_AUTO;
	aci.flags = VMA_ALLOCATION_CREATE_MAPPED_BIT | VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT;
	VmaAllocationInfo info;
	if(!VKCHECK(vmaCreateBuffer(vkGlobals.allocator, &bci, &aci,
	                            &vkGlobals.stagingBuf, &vkGlobals.stagingAlloc, &info)))
		return 0;
	vkGlobals.stagingData = (uint8*)info.pMappedData;
	vkGlobals.stagingSize = stagingRingSize;
	vkGlobals.stagingHead = 0;
	vkGlobals.stagingTail = 0;
	vkGlobals.numStagingHolds = 0;
	return 1;
}

static void
destroyOwnStagingCB(void *arg)
{
	OwnStaging *s = (OwnStaging*)arg;
	vmaDestroyBuffer(vkGlobals.allocator, s->buf, s->alloc);
	rwFree(s);
}

uint8*
allocStaging(uint32 size, uint32 align, bool32 hold,
	VkBuffer *buf, VkDeviceSize *offset, VmaAllocation *alloc)
{
	uint64 ringSize = vkGlobals.stagingSize;
	uint64 a = vkGlobals.props.limits.optimalBufferCopyOffsetAlignment;
	if(a < align)
		a = align;
	uint64 pos = (vkGlobals.stagingHead + a-1)/a*a;
	// no wrapping inside an allocation
	if(pos%ringSize + size > ringSize)
		pos = (pos/ringSize + 1)*ringSize;
	if(size <= ringSize/4 && pos+size - vkGlobals.stagingTail <= ringSize){
		if(hold && vkGlobals.numStagingHolds++ == 0)
			vkGlobals.stagingHoldPos = pos;
		vkGlobals.stagingHead = pos+size;
		*buf = vkGlobals.stagingBuf;
		*offset = pos%ringSize;
		*alloc = nil;
		return vkGlobals.stagingData + *offset;
	}

	// ring is full or this is too big, never wait for the gpu
	VkBufferCreateInfo bci = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
	bci.size = size ? size : 4;
	bci.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
	bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
	VmaAllocationCreateInfo aci = {};
	aci.usage = VMA_MEMORY_USAGE_AUTO;
	aci.flags = VMA_ALLOCATION_CREATE_MAPPED_BIT | VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT;
	VmaAllocationInfo info;
	if(!VKCHECK(vmaCreateBuffer(vkGlobals.allocator, &bci, &aci, buf, alloc, &info)))
		return nil;
	if(hold && vkGlobals.numStagingHolds++ == 0)
		vkGlobals.stagingHoldPos = vkGlobals.stagingHead;
	*offset = 0;
	return (uint8*)info.pMappedData;
}

void
releaseStaging(void)
{
	assert(vkGlobals.numStagingHolds > 0);
	vkGlobals.numStagingHolds--;
}

// ring memory up to here is used by what is submitted now
static uint64
stagingLimit(void)
{
	return vkGlobals.numStagingHolds ? vkGlobals.stagingHoldPos : vkGlobals.stagingHead;
}

static void
retireStaging(uint64 end)
{
	if(end > vkGlobals.stagingTail)
		vkGlobals.stagingTail = end;
}

static void
addOwnStaging(VkBuffer buf, VmaAllocation alloc)
{
	if(alloc == nil)
		return;
	if(numOwnStaging >= maxOwnStaging){
		maxOwnStaging = maxOwnStaging ? maxOwnStaging*2 : 16;
		ownStaging = rwResizeT(OwnStaging, ownStaging, maxOwnStaging, MEMDUR_EVENT | ID_DRIVER);
	}
	ownStaging[numOwnStaging].buf = buf;
	ownStaging[numOwnStaging].alloc = alloc;
	numOwnStaging++;
}

static ImageUpload*
findImageUpload(VkImage image)
{
	// usually the last one, levels come one after another
	for(int32 i = numImageUploads-1; i >= 0; i--)
		if(imageUploads[i].image == image)
			return &imageUploads[i];
	return nil;
}

void
queueImageUpload(VkImage image, VkImageAspectFlags aspect, int32 numMips, VkImageLayout oldLayout,
	VkBuffer src, VmaAllocation srcAlloc, const VkBufferImageCopy *region)
{
	addOwnStaging(src, srcAlloc);
	ImageUpload *u = findImageUpload(image);
	uint32 level = region->imageSubresource.mipLevel;
	if(u && u->src == src){
		// one copy can't have two regions for the same level, the newer one wins
		for(int32 i = 0; i < u->numRegions; i++)
			if(u->regions[i].imageSubresource.mipLevel == level){
				u->regions[i] = *region;
				u->givenLevels |= 1u<<level;
				return;
			}
		if(u->numRegions < nelem(u->regions)){
			u->regions[u->numRegions++] = *region;
			u->givenLevels |= 1u<<level;
			return;
		}
	}
	if(numImageUploads >= maxImageUploads){
		maxImageUploads = maxImageUploads ? maxImageUploads*2 : 64;
		imageUploads = rwResizeT(ImageUpload, imageUploads, maxImageUploads, MEMDUR_EVENT | ID_DRIVER);
	}
	u = &imageUploads[numImageUploads++];
	memset(u, 0, sizeof(ImageUpload));
	u->image = image;
	u->aspect = aspect;
	u->oldLayout = oldLayout;
	u->numMips = numMips;
	u->src = src;
	u->regions[0] = *region;
	u->numRegions = 1;
	u->givenLevels = 1u<<level;
}

void
queueImageMips(VkImage image, int32 width, int32 height)
{
	ImageUpload *u = findImageUpload(image);
	if(u == nil)
		return;
	u->genMips = 1;
	u->width = width;
	u->height = height;
}

void
queueImageKeep(VkImage image, VkImage from, VkImageLayout fromLayout, int32 width, int32 height)
{
	ImageUpload *u = findImageUpload(image);
	if(u == nil)
		return;
	u->keepFrom = from;
	u->keepLayout = fromLayout;
	u->width = width;
	u->height = height;
}

void
queueBufferUpload(VkBuffer dst, VkDeviceSize dstOffset, VkBuffer src, VmaAllocation srcAlloc,
	VkDeviceSize srcOffset, VkDeviceSize size)
{
	addOwnStaging(src, srcAlloc);
	if(numBufferUploads >= maxBufferUploads){
		maxBufferUploads = maxBufferUploads ? maxBufferUploads*2 : 64;
		bufferUploads = rwResizeT(BufferUpload, bufferUploads, maxBufferUploads, MEMDUR_EVENT | ID_DRIVER);
	}
	BufferUpload *u = &bufferUploads[numBufferUploads++];
	u->dst = dst;
	u->src = src;
	u->region.srcOffset = srcOffset;
	u->region.dstOffset = dstOffset;
	u->region.size = size;
}

void
cancelImageUploads(VkImage image)
{
	for(int32 i = 0; i < numImageUploads; i++){
		if(imageUploads[i].image == image)
			imageUploads[i].image = VK_NULL_HANDLE;
		if(imageUploads[i].keepFrom == image)
			imageUploads[i].keepFrom = VK_NULL_HANDLE;
	}
}

void
cancelBufferUploads(VkBuffer buffer, VkDeviceSize offset, VkDeviceSize size)
{
	// buffers can share a vulkan buffer, only cancel the range
	for(int32 i = 0; i < numBufferUploads; i++){
		BufferUpload *u = &bufferUploads[i];
		if(u->dst == buffer && u->region.dstOffset < offset+size &&
		   offset < u->region.dstOffset+u->region.size)
			u->dst = VK_NULL_HANDLE;
	}
}

static bool32
haveUploads(void)
{
	return numImageUploads || numBufferUploads;
}

static VkImageMemoryBarrier2*
addBarrier(int32 *n, VkImage image, VkImageAspectFlags aspect, int32 base, int32 count,
	VkImageLayout from, VkImageLayout to)
{
	if(*n >= maxBarriers){
		maxBarriers = maxBarriers ? maxBarriers*2 : 64;
		barriers = rwResizeT(VkImageMemoryBarrier2, barriers, maxBarriers, MEMDUR_EVENT | ID_DRIVER);
	}
	VkImageMemoryBarrier2 *b = &barriers[(*n)++];
	memset(b, 0, sizeof(*b));
	b->sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
	layoutMasks(from, &b->srcStageMask, &b->srcAccessMask);
	layoutMasks(to, &b->dstStageMask, &b->dstAccessMask);
	// textures may also be sampled in the vertex stage
	if(from == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL)
		b->srcStageMask |= VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT;
	if(to == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL)
		b->dstStageMask |= VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT;
	b->oldLayout = from;
	b->newLayout = to;
	b->srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	b->dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	b->image = image;
	b->subresourceRange.aspectMask = aspect;
	b->subresourceRange.baseMipLevel = base;
	b->subresourceRange.levelCount = count;
	b->subresourceRange.layerCount = 1;
	return b;
}

static void
barrierBatch(VkCommandBuffer cmd, int32 n, VkMemoryBarrier2 *mem)
{
	if(n == 0 && mem == nil)
		return;
	VkDependencyInfo dep = { VK_STRUCTURE_TYPE_DEPENDENCY_INFO };
	dep.imageMemoryBarrierCount = n;
	dep.pImageMemoryBarriers = barriers;
	if(mem){
		dep.memoryBarrierCount = 1;
		dep.pMemoryBarriers = mem;
	}
	vkCmdPipelineBarrier2(cmd, &dep);
}

// an image is in a batch only once, as destination or as source of kept levels
static bool32
inBatch(int32 start, int32 end, VkImage image)
{
	for(int32 i = start; i < end; i++)
		if(imageUploads[i].image == image || imageUploads[i].keepFrom == image)
			return 1;
	return 0;
}

static int32
batchEnd(int32 start)
{
	int32 i;
	for(i = start+1; i < numImageUploads; i++){
		ImageUpload *u = &imageUploads[i];
		if(u->image == VK_NULL_HANDLE)
			continue;
		if(inBatch(start, i, u->image) || u->keepFrom && inBatch(start, i, u->keepFrom))
			break;
	}
	return i;
}

static void
keepLevels(VkCommandBuffer cmd, ImageUpload *u)
{
	VkImageCopy copies[16];
	int32 i, j, n;
	n = 0;
	for(i = 0; i < u->numMips; i++){
		for(j = 0; j < u->numRegions; j++)
			if(u->regions[j].imageSubresource.mipLevel == (uint32)i)
				break;
		if(j < u->numRegions)
			continue;
		VkImageCopy *c = &copies[n++];
		memset(c, 0, sizeof(*c));
		c->srcSubresource.aspectMask = u->aspect;
		c->srcSubresource.mipLevel = i;
		c->srcSubresource.layerCount = 1;
		c->dstSubresource = c->srcSubresource;
		c->extent.width = u->width>>i ? u->width>>i : 1;
		c->extent.height = u->height>>i ? u->height>>i : 1;
		c->extent.depth = 1;
	}
	if(n)
		vkCmdCopyImage(cmd, u->keepFrom, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
			u->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, n, copies);
}

// blit down the mip chains from level 0, one barrier per level for all images
static void
generateMips(VkCommandBuffer cmd, int32 start, int32 end)
{
	int32 i, level, n, maxMips;
	maxMips = 0;
	for(i = start; i < end; i++)
		if(imageUploads[i].image && imageUploads[i].genMips && imageUploads[i].numMips > maxMips)
			maxMips = imageUploads[i].numMips;
	for(level = 1; level < maxMips; level++){
		n = 0;
		for(i = start; i < end; i++){
			ImageUpload *u = &imageUploads[i];
			if(u->image && u->genMips && level < u->numMips)
				addBarrier(&n, u->image, u->aspect, level-1, 1,
					VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
		}
		barrierBatch(cmd, n, nil);
		for(i = start; i < end; i++){
			ImageUpload *u = &imageUploads[i];
			if(u->image == VK_NULL_HANDLE || !u->genMips || level >= u->numMips)
				continue;
			if(u->givenLevels & 1u<<level)
				continue;
			int32 w = u->width>>(level-1) ? u->width>>(level-1) : 1;
			int32 h = u->height>>(level-1) ? u->height>>(level-1) : 1;
			VkImageBlit blit = {};
			blit.srcSubresource.aspectMask = u->aspect;
			blit.srcSubresource.mipLevel = level-1;
			blit.srcSubresource.layerCount = 1;
			blit.srcOffsets[1].x = w;
			blit.srcOffsets[1].y = h;
			blit.srcOffsets[1].z = 1;
			blit.dstSubresource.aspectMask = u->aspect;
			blit.dstSubresource.mipLevel = level;
			blit.dstSubresource.layerCount = 1;
			blit.dstOffsets[1].x = w > 1 ? w/2 : 1;
			blit.dstOffsets[1].y = h > 1 ? h/2 : 1;
			blit.dstOffsets[1].z = 1;
			vkCmdBlitImage(cmd, u->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
				u->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
				1, &blit, vkGlobals.mipFilter);
		}
	}
}

static void
recordImageBatch(VkCommandBuffer cmd, int32 start, int32 end, VkMemoryBarrier2 *mem)
{
	int32 i, n;
	ImageUpload *u;

	n = 0;
	for(i = start; i < end; i++){
		u = &imageUploads[i];
		if(u->image == VK_NULL_HANDLE)
			continue;
		addBarrier(&n, u->image, u->aspect, 0, u->numMips,
			u->oldLayout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
		if(u->keepFrom)
			addBarrier(&n, u->keepFrom, u->aspect, 0, u->numMips,
				u->keepLayout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
	}
	barrierBatch(cmd, n, nil);

	for(i = start; i < end; i++){
		u = &imageUploads[i];
		if(u->image == VK_NULL_HANDLE)
			continue;
		if(u->keepFrom)
			keepLevels(cmd, u);
		vkCmdCopyBufferToImage(cmd, u->src, u->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
			u->numRegions, u->regions);
	}

	generateMips(cmd, start, end);

	n = 0;
	for(i = start; i < end; i++){
		u = &imageUploads[i];
		if(u->image == VK_NULL_HANDLE)
			continue;
		if(u->genMips && u->numMips > 1){
			addBarrier(&n, u->image, u->aspect, 0, u->numMips-1,
				VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
			addBarrier(&n, u->image, u->aspect, u->numMips-1, 1,
				VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
		}else
			addBarrier(&n, u->image, u->aspect, 0, u->numMips,
				VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
		if(u->keepFrom)
			addBarrier(&n, u->keepFrom, u->aspect, 0, u->numMips,
				VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, u->keepLayout);
	}
	barrierBatch(cmd, n, mem);
}

// records everything queued, buffers first, then images in batches
static void
flushUploads(VkCommandBuffer cmd)
{
	int32 i, start, end;

	vmaFlushAllocation(vkGlobals.allocator, vkGlobals.stagingAlloc, 0, VK_WHOLE_SIZE);
	for(i = 0; i < numOwnStaging; i++)
		vmaFlushAllocation(vkGlobals.allocator, ownStaging[i].alloc, 0, VK_WHOLE_SIZE);

	// buffers are always new, nothing to wait for before the copies
	bool32 haveBuffers = 0;
	for(i = 0; i < numBufferUploads; i++){
		BufferUpload *u = &bufferUploads[i];
		if(u->dst == VK_NULL_HANDLE)
			continue;
		vkCmdCopyBuffer(cmd, u->src, u->dst, 1, &u->region);
		haveBuffers = 1;
	}
	VkMemoryBarrier2 mem = { VK_STRUCTURE_TYPE_MEMORY_BARRIER_2 };
	mem.srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT;
	mem.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
	mem.dstStageMask = VK_PIPELINE_STAGE_2_VERTEX_INPUT_BIT;
	mem.dstAccessMask = VK_ACCESS_2_VERTEX_ATTRIBUTE_READ_BIT | VK_ACCESS_2_INDEX_READ_BIT;

	// the buffer barrier goes with the first batch's last one
	start = 0;
	while(start < numImageUploads){
		end = batchEnd(start);
		recordImageBatch(cmd, start, end, haveBuffers ? &mem : nil);
		haveBuffers = 0;
		start = end;
	}
	if(haveBuffers)
		barrierBatch(cmd, 0, &mem);

	for(i = 0; i < numOwnStaging; i++){
		OwnStaging *s = rwNewT(OwnStaging, 1, MEMDUR_EVENT | ID_DRIVER);
		*s = ownStaging[i];
		deferDestroy(destroyOwnStagingCB, s);
	}
	numOwnStaging = 0;
	numImageUploads = 0;
	numBufferUploads = 0;
}

static void
destroyUploads(void)
{
	for(int32 i = 0; i < numOwnStaging; i++)
		vmaDestroyBuffer(vkGlobals.allocator, ownStaging[i].buf, ownStaging[i].alloc);
	numOwnStaging = 0;
	numImageUploads = 0;
	numBufferUploads = 0;
	rwFree(imageUploads);
	rwFree(bufferUploads);
	rwFree(ownStaging);
	rwFree(barriers);
	imageUploads = nil;
	bufferUploads = nil;
	ownStaging = nil;
	barriers = nil;
	maxImageUploads = 0;
	maxBufferUploads = 0;
	maxOwnStaging = 0;
	maxBarriers = 0;
	if(vkGlobals.stagingBuf)
		vmaDestroyBuffer(vkGlobals.allocator, vkGlobals.stagingBuf, vkGlobals.stagingAlloc);
	vkGlobals.stagingBuf = VK_NULL_HANDLE;
	vkGlobals.stagingAlloc = nil;
	vkGlobals.stagingData = nil;
}

/*
 * Present thread
 */

// submit and present of a frame run on their own thread, which also acquires the image for the next frame.
// queue access of both threads goes through queueLock

struct PresentJob
{
	VkCommandBufferSubmitInfo cbi[2];
	uint32 numCmds;
	VkSemaphore waitSem;	// null if the frame waited on its acquire already
	VkSemaphore renderSem;
	VkFence fence;
	uint32 imageIndex;
	// image for the next frame
	bool32 acquire;
	VkFence nextFence;
	VkSemaphore nextSem;
};

static std::mutex queueLock;
static std::mutex presentLock;
static std::condition_variable presentCond;
static std::thread presentThread;
static PresentJob presentJob;
static bool32 presentQuit;
static bool32 presentBusy;	// a job is queued or running
static bool32 presentSubmitted;	// the job's submit is on the queue
static bool32 presentAcquired;	// the job's acquire is done
static bool32 presentStale;	// swapchain has to be made again
static VkResult acquireResult;
static VkResult presentResult;
static uint32 acquiredIndex;

static VkResult
queueSubmit(const VkSubmitInfo2 *si, VkFence fence)
{
	std::lock_guard<std::mutex> l(queueLock);
	return vkQueueSubmit2(vkGlobals.queue, 1, si, fence);
}

static void
presentMain(void)
{
	std::unique_lock<std::mutex> l(presentLock);
	for(;;){
		presentCond.wait(l, []{ return presentBusy || presentQuit; });
		if(!presentBusy)
			return;
		PresentJob job = presentJob;
		l.unlock();

		VkSemaphoreSubmitInfo wait = { VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO };
		wait.semaphore = job.waitSem;
		wait.stageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_2_TRANSFER_BIT;
		VkSemaphoreSubmitInfo signal = { VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO };
		signal.semaphore = job.renderSem;
		signal.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
		VkSubmitInfo2 si = { VK_STRUCTURE_TYPE_SUBMIT_INFO_2 };
		si.waitSemaphoreInfoCount = job.waitSem ? 1 : 0;
		si.pWaitSemaphoreInfos = &wait;
		si.commandBufferInfoCount = job.numCmds;
		si.pCommandBufferInfos = job.cbi;
		si.signalSemaphoreInfoCount = 1;
		si.pSignalSemaphoreInfos = &signal;
		VKCHECK(queueSubmit(&si, job.fence));
		l.lock();
		presentSubmitted = 1;
		l.unlock();
		presentCond.notify_all();

		// before the present, so the next frame can start recording while it runs
		if(job.acquire){
			uint32 index = 0;
			vkWaitForFences(vkGlobals.device, 1, &job.nextFence, VK_TRUE, UINT64_MAX);
			VkResult res = vkAcquireNextImageKHR(vkGlobals.device, vkGlobals.swapchain, UINT64_MAX,
				job.nextSem, VK_NULL_HANDLE, &index);
			l.lock();
			acquireResult = res;
			acquiredIndex = index;
			presentAcquired = 1;
			l.unlock();
			presentCond.notify_all();
		}

		VkPresentInfoKHR pi = { VK_STRUCTURE_TYPE_PRESENT_INFO_KHR };
		pi.waitSemaphoreCount = 1;
		pi.pWaitSemaphores = &job.renderSem;
		pi.swapchainCount = 1;
		pi.pSwapchains = &vkGlobals.swapchain;
		pi.pImageIndices = &job.imageIndex;
		VkResult res;
		{
			std::lock_guard<std::mutex> q(queueLock);
			res = vkQueuePresentKHR(vkGlobals.queue, &pi);
		}

		l.lock();
		if(res == VK_ERROR_OUT_OF_DATE_KHR || res == VK_SUBOPTIMAL_KHR)
			presentStale = 1;
		else if(res != VK_SUCCESS)
			presentResult = res;
		presentBusy = 0;
		presentCond.notify_all();
	}
}

static void
waitPresent(void)
{
	std::unique_lock<std::mutex> l(presentLock);
	presentCond.wait(l, []{ return !presentBusy; });
}

static void
waitPresentSubmit(void)
{
	std::unique_lock<std::mutex> l(presentLock);
	presentCond.wait(l, []{ return !presentBusy || presentSubmitted; });
}

// waits for the image the last job acquired, 0 if there is none
static bool32
takeAcquired(void)
{
	std::unique_lock<std::mutex> l(presentLock);
	presentCond.wait(l, []{ return !presentBusy || presentAcquired; });
	if(!presentAcquired)
		return 0;
	presentAcquired = 0;
	VkResult res = acquireResult;
	if(res == VK_SUCCESS || res == VK_SUBOPTIMAL_KHR){
		vkGlobals.imageIndex = acquiredIndex;
		return 1;
	}
	if(res != VK_ERROR_OUT_OF_DATE_KHR)
		checkResult(res, "vkAcquireNextImageKHR");
	return 0;
}

static void
startPresentThread(void)
{
	presentQuit = 0;
	presentBusy = 0;
	presentAcquired = 0;
	presentStale = 0;
	presentResult = VK_SUCCESS;
	presentThread = std::thread(presentMain);
}

static void
stopPresentThread(void)
{
	if(!presentThread.joinable())
		return;
	{
		std::lock_guard<std::mutex> l(presentLock);
		presentQuit = 1;
	}
	presentCond.notify_all();
	presentThread.join();
}

void
deviceWaitIdle(void)
{
	waitPresent();
	std::lock_guard<std::mutex> q(queueLock);
	vkDeviceWaitIdle(vkGlobals.device);
}

// the command buffer that goes before the frame's in its submit, if anything was queued
static uint32
recordUploads(VkFrame *f, VkCommandBufferSubmitInfo *cbi)
{
	f->stagingEnd = stagingLimit();
	if(!haveUploads())
		return 0;
	VkCommandBufferBeginInfo bi = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
	bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
	vkBeginCommandBuffer(f->uploadCmd, &bi);
	flushUploads(f->uploadCmd);
	vkEndCommandBuffer(f->uploadCmd);
	cbi->sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO;
	cbi->pNext = nil;
	cbi->commandBuffer = f->uploadCmd;
	cbi->deviceMask = 0;
	return 1;
}

VkCommandBuffer
beginOneTimeCmd(void)
{
	VkCommandBuffer cmd = vkGlobals.oneTimeCmd;
	vkResetCommandBuffer(cmd, 0);
	VkCommandBufferBeginInfo bi = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
	bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
	vkBeginCommandBuffer(cmd, &bi);
	// whatever reads or draws after this expects them done
	if(haveUploads())
		flushUploads(cmd);
	return cmd;
}

void
endOneTimeCmd(VkCommandBuffer cmd)
{
	uint64 end = stagingLimit();
	vkEndCommandBuffer(cmd);
	VkCommandBufferSubmitInfo cbi = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO };
	cbi.commandBuffer = cmd;
	VkSubmitInfo2 si = { VK_STRUCTURE_TYPE_SUBMIT_INFO_2 };
	si.commandBufferInfoCount = 1;
	si.pCommandBufferInfos = &cbi;
	// the last frame has to be on the queue before this
	waitPresentSubmit();
	VKCHECK(queueSubmit(&si, vkGlobals.oneTimeFence));
	// the fence also covers everything submitted before
	vkWaitForFences(vkGlobals.device, 1, &vkGlobals.oneTimeFence, VK_TRUE, UINT64_MAX);
	vkResetFences(vkGlobals.device, 1, &vkGlobals.oneTimeFence);
	retireStaging(end);
}

/*
 * Swapchain
 */

static void
destroySemaphoreCB(void *arg)
{
	vkDestroySemaphore(vkGlobals.device, (VkSemaphore)arg, nil);
}

static void
destroySwapchainResources(void)
{
	uint32 i;
	for(i = 0; i < vkGlobals.numImages; i++){
		vkDestroyImageView(vkGlobals.device, vkGlobals.imageViews[i], nil);
		// a present may still wait on it, idle devices don't tell
		deferDestroy(destroySemaphoreCB, (void*)vkGlobals.renderSems[i]);
	}
	rwFree(vkGlobals.images);
	rwFree(vkGlobals.imageViews);
	rwFree(vkGlobals.renderSems);
	rwFree(vkGlobals.imageLayouts);
	vkGlobals.imageLayouts = nil;
	vkGlobals.images = nil;
	vkGlobals.imageViews = nil;
	vkGlobals.renderSems = nil;
	vkGlobals.numImages = 0;
}

static bool32
createSwapchain(void)
{
	int w, h;
	getWindowSize(&w, &h);

	vkb::SwapchainBuilder builder(vkGlobals.physDevice, vkGlobals.device, vkGlobals.surface,
		vkGlobals.queueFamily, vkGlobals.queueFamily);
	VkSurfaceFormatKHR fmt;
	fmt.format = VK_FORMAT_B8G8R8A8_UNORM;
	fmt.colorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
	builder.set_desired_format(fmt)
	       .add_fallback_format({ VK_FORMAT_R8G8B8A8_UNORM, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR })
	       .set_desired_extent(w, h)
	       .set_desired_min_image_count(3)
	       .set_image_usage_flags(VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
	                              VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT)
	       .set_old_swapchain(vkGlobals.swapchain);
	if(vkGlobals.vsync)
		builder.set_desired_present_mode(VK_PRESENT_MODE_FIFO_KHR);
	else{
		// as gl's swap interval 0: mailbox is capped at the refresh rate in fullscreen on some drivers
		builder.set_desired_present_mode(VK_PRESENT_MODE_IMMEDIATE_KHR);
		builder.add_fallback_present_mode(VK_PRESENT_MODE_MAILBOX_KHR);
		builder.add_fallback_present_mode(VK_PRESENT_MODE_FIFO_KHR);
	}
	auto ret = builder.build();
	if(!ret){
		RWERROR((ERR_GENERAL, ret.error().message().c_str()));
		return 0;
	}
	vkb::Swapchain sc = ret.value();

	destroySwapchainResources();
	if(vkGlobals.swapchain)
		vkDestroySwapchainKHR(vkGlobals.device, vkGlobals.swapchain, nil);

	vkGlobals.swapchain = sc.swapchain;
	vkGlobals.colorFormat = sc.image_format;
	vkGlobals.extent = sc.extent;

	auto images = sc.get_images().value();
	auto views = sc.get_image_views().value();
	vkGlobals.numImages = (uint32)images.size();
	vkGlobals.images = rwNewT(VkImage, vkGlobals.numImages, MEMDUR_EVENT | ID_DRIVER);
	vkGlobals.imageViews = rwNewT(VkImageView, vkGlobals.numImages, MEMDUR_EVENT | ID_DRIVER);
	vkGlobals.renderSems = rwNewT(VkSemaphore, vkGlobals.numImages, MEMDUR_EVENT | ID_DRIVER);
	vkGlobals.imageLayouts = rwNewT(VkImageLayout, vkGlobals.numImages, MEMDUR_EVENT | ID_DRIVER);
	VkSemaphoreCreateInfo sci = { VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
	for(uint32 i = 0; i < vkGlobals.numImages; i++){
		vkGlobals.images[i] = images[i];
		vkGlobals.imageViews[i] = views[i];
		vkGlobals.imageLayouts[i] = VK_IMAGE_LAYOUT_UNDEFINED;
		vkCreateSemaphore(vkGlobals.device, &sci, nil, &vkGlobals.renderSems[i]);
	}

	return 1;
}

static void
destroyStandin(void)
{
	if(vkGlobals.standinView)
		vkDestroyImageView(vkGlobals.device, vkGlobals.standinView, nil);
	if(vkGlobals.standinImage)
		vmaDestroyImage(vkGlobals.allocator, vkGlobals.standinImage, vkGlobals.standinAlloc);
	vkGlobals.standinView = VK_NULL_HANDLE;
	vkGlobals.standinImage = VK_NULL_HANDLE;
	vkGlobals.standinAlloc = nil;
}

// the rest of the driver keeps rendering to the camera, give it an image of the old size
static bool32
createStandin(void)
{
	VkImageCreateInfo ici = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
	ici.imageType = VK_IMAGE_TYPE_2D;
	ici.format = vkGlobals.colorFormat;
	ici.extent.width = vkGlobals.extent.width;
	ici.extent.height = vkGlobals.extent.height;
	ici.extent.depth = 1;
	ici.mipLevels = 1;
	ici.arrayLayers = 1;
	ici.samples = VK_SAMPLE_COUNT_1_BIT;
	ici.tiling = VK_IMAGE_TILING_OPTIMAL;
	ici.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
		VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
	VmaAllocationCreateInfo aci = {};
	aci.usage = VMA_MEMORY_USAGE_AUTO;
	if(!VKCHECK(vmaCreateImage(vkGlobals.allocator, &ici, &aci,
	                           &vkGlobals.standinImage, &vkGlobals.standinAlloc, nil)))
		return 0;
	VkImageViewCreateInfo vci = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
	vci.image = vkGlobals.standinImage;
	vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
	vci.format = vkGlobals.colorFormat;
	vci.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
	vci.subresourceRange.levelCount = 1;
	vci.subresourceRange.layerCount = 1;
	if(!VKCHECK(vkCreateImageView(vkGlobals.device, &vci, nil, &vkGlobals.standinView))){
		destroyStandin();
		return 0;
	}
	vkGlobals.standinLayout = VK_IMAGE_LAYOUT_UNDEFINED;
	return 1;
}

/*
 * Multisampling
 */

uint32
getMaxSamples(void)
{
	if(vkGlobals.physDevice == VK_NULL_HANDLE)
		return 1;
	VkPhysicalDeviceLimits *l = &vkGlobals.props.limits;
	VkSampleCountFlags counts = l->framebufferColorSampleCounts &
		l->framebufferDepthSampleCounts & l->framebufferStencilSampleCounts;
	uint32 n = 1;
	while(n < 64 && counts & (n<<1))
		n <<= 1;
	return n;
}

static void
destroyMsaa(void)
{
	if(vkGlobals.msaaColorView)
		vkDestroyImageView(vkGlobals.device, vkGlobals.msaaColorView, nil);
	if(vkGlobals.msaaColor)
		vmaDestroyImage(vkGlobals.allocator, vkGlobals.msaaColor, vkGlobals.msaaColorAlloc);
	if(vkGlobals.msaaDepthView)
		vkDestroyImageView(vkGlobals.device, vkGlobals.msaaDepthView, nil);
	if(vkGlobals.msaaDepth)
		vmaDestroyImage(vkGlobals.allocator, vkGlobals.msaaDepth, vkGlobals.msaaDepthAlloc);
	vkGlobals.msaaColorView = VK_NULL_HANDLE;
	vkGlobals.msaaColor = VK_NULL_HANDLE;
	vkGlobals.msaaColorAlloc = nil;
	vkGlobals.msaaDepthView = VK_NULL_HANDLE;
	vkGlobals.msaaDepth = VK_NULL_HANDLE;
	vkGlobals.msaaDepthAlloc = nil;
	vkGlobals.msaaSamples = 1;
}

static bool32
createMsaaImage(VkFormat format, VkImageUsageFlags usage, VkImageAspectFlags aspect,
	VkImage *image, VmaAllocation *alloc, VkImageView *view)
{
	VkImageCreateInfo ici = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
	ici.imageType = VK_IMAGE_TYPE_2D;
	ici.format = format;
	ici.extent.width = vkGlobals.extent.width;
	ici.extent.height = vkGlobals.extent.height;
	ici.extent.depth = 1;
	ici.mipLevels = 1;
	ici.arrayLayers = 1;
	ici.samples = (VkSampleCountFlagBits)vkGlobals.msaaSamples;
	ici.tiling = VK_IMAGE_TILING_OPTIMAL;
	ici.usage = usage;
	VmaAllocationCreateInfo aci = {};
	aci.usage = VMA_MEMORY_USAGE_AUTO;
	aci.flags = VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT;
	if(!VKCHECK(vmaCreateImage(vkGlobals.allocator, &ici, &aci, image, alloc, nil)))
		return 0;
	VkImageViewCreateInfo vci = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
	vci.image = *image;
	vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
	vci.format = format;
	vci.subresourceRange.aspectMask = aspect;
	vci.subresourceRange.levelCount = 1;
	vci.subresourceRange.layerCount = 1;
	return VKCHECK(vkCreateImageView(vkGlobals.device, &vci, nil, view));
}

// (re)makes the attachments for the requested level and the swapchain size, outside a frame
static void
updateMsaa(void)
{
	uint32 n = vkGlobals.numSamples;
	uint32 max = getMaxSamples();
	if(n > max)
		n = max;
	// only powers of two
	uint32 samples = 1;
	while(samples*2 <= n)
		samples *= 2;
	if(samples == vkGlobals.msaaSamples &&
	   (samples == 1 || vkGlobals.msaaExtent.width == vkGlobals.extent.width &&
	                    vkGlobals.msaaExtent.height == vkGlobals.extent.height))
		return;

	deviceWaitIdle();
	destroyMsaa();
	if(samples == 1)
		return;
	vkGlobals.msaaSamples = samples;
	vkGlobals.msaaExtent = vkGlobals.extent;
	if(!createMsaaImage(vkGlobals.colorFormat, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT,
	                    VK_IMAGE_ASPECT_COLOR_BIT, &vkGlobals.msaaColor, &vkGlobals.msaaColorAlloc,
	                    &vkGlobals.msaaColorView) ||
	   !createMsaaImage(vkGlobals.depthFormat, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT,
	                    VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT, &vkGlobals.msaaDepth,
	                    &vkGlobals.msaaDepthAlloc, &vkGlobals.msaaDepthView)){
		destroyMsaa();
		return;
	}
	// they stay in their attachment layouts
	VkCommandBuffer cmd = beginOneTimeCmd();
	transitionImage(cmd, vkGlobals.msaaColor, VK_IMAGE_ASPECT_COLOR_BIT,
		VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
	transitionImage(cmd, vkGlobals.msaaDepth, VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT,
		VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
	endOneTimeCmd(cmd);
}

// the surface knows before the window system does that the window went away
static void
getSurfaceSize(int *w, int *h)
{
	VkSurfaceCapabilitiesKHR caps;
	if(vkGetPhysicalDeviceSurfaceCapabilitiesKHR(vkGlobals.physDevice, vkGlobals.surface, &caps) == VK_SUCCESS &&
	   caps.currentExtent.width != 0xFFFFFFFF){
		*w = caps.currentExtent.width;
		*h = caps.currentExtent.height;
		return;
	}
	getWindowSize(w, h);
}

static bool32
windowHasPixels(void)
{
	int w, h;
	getSurfaceSize(&w, &h);
	return w > 0 && h > 0;
}

static void
setMinimized(bool32 minimized)
{
	if(minimized == vkGlobals.minimized)
		return;
	if(minimized){
		if(vkGlobals.standinImage == VK_NULL_HANDLE && !createStandin())
			return;
		vkGlobals.minimized = 1;
	}else{
		deviceWaitIdle();
		destroyStandin();
		vkGlobals.minimized = 0;
	}
}

// returns 0 if the window has no pixels, nothing to present to then
static bool32
recreateSwapchain(void)
{
	if(!windowHasPixels())
		return 0;
	deviceWaitIdle();
	return createSwapchain();
}

void
beginFrame(void)
{
	if(vkGlobals.frameStarted)
		return;

	VkFrame *f = &vkGlobals.frames[vkGlobals.frame];
	// the present thread usually got the image already
	bool32 acquired = takeAcquired();
	bool32 stale;
	VkResult presentRes;
	{
		std::lock_guard<std::mutex> l(presentLock);
		stale = presentStale;
		presentRes = presentResult;
		presentResult = VK_SUCCESS;
	}
	if(presentRes != VK_SUCCESS)
		checkResult(presentRes, "vkQueuePresentKHR");

	int w, h;
	getSurfaceSize(&w, &h);
	if(w == 0 || h == 0 || vkGlobals.minimized || stale ||
	   (uint32)w != vkGlobals.extent.width || (uint32)h != vkGlobals.extent.height){
		waitPresent();
		if(acquired){
			// the image goes with the old swapchain, its semaphore still has to be waited on
			VkSemaphoreSubmitInfo wait = { VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO };
			wait.semaphore = f->acquireSem;
			wait.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
			VkSubmitInfo2 si = { VK_STRUCTURE_TYPE_SUBMIT_INFO_2 };
			si.waitSemaphoreInfoCount = 1;
			si.pWaitSemaphoreInfos = &wait;
			VKCHECK(queueSubmit(&si, VK_NULL_HANDLE));
			deviceWaitIdle();
			acquired = 0;
		}
		presentStale = 0;
		if(w == 0 || h == 0)
			setMinimized(1);
		else{
			if(vkGlobals.minimized)
				setMinimized(0);
			recreateSwapchain();
		}
	}
	updateMsaa();

	vkWaitForFences(vkGlobals.device, 1, &f->fence, VK_TRUE, UINT64_MAX);
	retireStaging(f->stagingEnd);
	// all that was deferred while the frame was in flight, new ones wait
	runDeferred(f, f->numDeferred);

	if(!acquired)
		waitPresent();
	while(!acquired && !vkGlobals.minimized){
		VkResult res = vkAcquireNextImageKHR(vkGlobals.device, vkGlobals.swapchain, UINT64_MAX,
			f->acquireSem, VK_NULL_HANDLE, &vkGlobals.imageIndex);
		if(res == VK_SUCCESS || res == VK_SUBOPTIMAL_KHR)
			break;
		if(res == VK_ERROR_OUT_OF_DATE_KHR){
			if(!recreateSwapchain()){
				setMinimized(1);
				// no stand-in either, skip the frame
				if(!vkGlobals.minimized)
					return;
			}
			continue;
		}
		checkResult(res, "vkAcquireNextImageKHR");
		return;
	}

	vkResetFences(vkGlobals.device, 1, &f->fence);
	vkResetCommandPool(vkGlobals.device, f->pool, 0);
	VkCommandBufferBeginInfo bi = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
	bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
	vkBeginCommandBuffer(f->cmd, &bi);
	vkGlobals.cmd = f->cmd;
	vkGlobals.frameStarted = 1;

	// contents of the last frame are not kept, as with a flip swap effect
	*getSwapchainLayout() = VK_IMAGE_LAYOUT_UNDEFINED;
	// nothing was acquired while minimized
	vkGlobals.acquireWaited = vkGlobals.minimized;
	beginFrameState();
}

VkImage
getSwapchainImage(void)
{
	return vkGlobals.minimized ? vkGlobals.standinImage : vkGlobals.images[vkGlobals.imageIndex];
}

VkImageView
getSwapchainView(void)
{
	return vkGlobals.minimized ? vkGlobals.standinView : vkGlobals.imageViews[vkGlobals.imageIndex];
}

VkImageLayout*
getSwapchainLayout(void)
{
	return vkGlobals.minimized ? &vkGlobals.standinLayout : &vkGlobals.imageLayouts[vkGlobals.imageIndex];
}

// submit what the frame has so far, wait for it and go on recording in the same frame
void
submitAndWait(void)
{
	if(!vkGlobals.frameStarted)
		return;
	endRendering();

	VkFrame *f = &vkGlobals.frames[vkGlobals.frame];
	vkEndCommandBuffer(f->cmd);
	VkSemaphoreSubmitInfo wait = { VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO };
	wait.semaphore = f->acquireSem;
	wait.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
	VkCommandBufferSubmitInfo cbi[2];
	uint32 n = recordUploads(f, &cbi[0]);
	cbi[n] = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO };
	cbi[n].commandBuffer = f->cmd;
	VkSubmitInfo2 si = { VK_STRUCTURE_TYPE_SUBMIT_INFO_2 };
	si.waitSemaphoreInfoCount = vkGlobals.acquireWaited ? 0 : 1;
	si.pWaitSemaphoreInfos = &wait;
	si.commandBufferInfoCount = n+1;
	si.pCommandBufferInfos = cbi;
	// the last frame has to be on the queue before this
	waitPresentSubmit();
	VKCHECK(queueSubmit(&si, f->fence));
	vkGlobals.acquireWaited = 1;
	vkWaitForFences(vkGlobals.device, 1, &f->fence, VK_TRUE, UINT64_MAX);
	vkResetFences(vkGlobals.device, 1, &f->fence);
	retireStaging(f->stagingEnd);

	vkResetCommandPool(vkGlobals.device, f->pool, 0);
	VkCommandBufferBeginInfo bi = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
	bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
	vkBeginCommandBuffer(f->cmd, &bi);
	// nothing is bound in the new recording
	invalidateCmdState();
}

static void
showRaster(Raster *raster, uint32 flags)
{
	bool32 vsync = !!(flags & Raster::FLIPWAITVSYNCH);

	beginFrame();
	if(!vkGlobals.frameStarted)
		return;
	endRendering();

	VkFrame *f = &vkGlobals.frames[vkGlobals.frame];
	if(vkGlobals.minimized){
		// finish the frame so its resources retire, but don't present
		vkEndCommandBuffer(f->cmd);
		VkCommandBufferSubmitInfo cbi[2];
		uint32 n = recordUploads(f, &cbi[0]);
		cbi[n] = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO };
		cbi[n].commandBuffer = f->cmd;
		VkSubmitInfo2 si = { VK_STRUCTURE_TYPE_SUBMIT_INFO_2 };
		si.commandBufferInfoCount = n+1;
		si.pCommandBufferInfos = cbi;
		VKCHECK(queueSubmit(&si, f->fence));
		vkGlobals.cmd = VK_NULL_HANDLE;
		vkGlobals.frameStarted = 0;
		vkGlobals.frame = (vkGlobals.frame+1) % vkGlobals.numFrames;
		// swapchain is made again when the window comes back
		vkGlobals.vsync = vsync;
		// no vblank to pace us, don't burn a core
		if(vsync)
			std::this_thread::sleep_for(std::chrono::milliseconds(16));
		return;
	}
	transitionImage(f->cmd, vkGlobals.images[vkGlobals.imageIndex], VK_IMAGE_ASPECT_COLOR_BIT,
		vkGlobals.imageLayouts[vkGlobals.imageIndex], VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
	vkGlobals.imageLayouts[vkGlobals.imageIndex] = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
	vkEndCommandBuffer(f->cmd);

	// one job at a time, the last present is normally done by now
	waitPresent();
	int next = (vkGlobals.frame+1) % vkGlobals.numFrames;
	PresentJob *j = &presentJob;
	j->numCmds = recordUploads(f, &j->cbi[0]);
	j->cbi[j->numCmds] = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO };
	j->cbi[j->numCmds].commandBuffer = f->cmd;
	j->numCmds++;
	j->waitSem = vkGlobals.acquireWaited ? VK_NULL_HANDLE : f->acquireSem;
	j->renderSem = vkGlobals.renderSems[vkGlobals.imageIndex];
	j->fence = f->fence;
	j->imageIndex = vkGlobals.imageIndex;
	// a new present mode needs a new swapchain, nothing to acquire from the old one
	j->acquire = vsync == vkGlobals.vsync;
	j->nextFence = vkGlobals.frames[next].fence;
	j->nextSem = vkGlobals.frames[next].acquireSem;
	{
		std::lock_guard<std::mutex> l(presentLock);
		presentBusy = 1;
		presentSubmitted = 0;
		presentAcquired = 0;
		if(!j->acquire)
			presentStale = 1;
	}
	presentCond.notify_all();
	vkGlobals.vsync = vsync;

	vkGlobals.cmd = VK_NULL_HANDLE;
	vkGlobals.frameStarted = 0;
	vkGlobals.frame = next;
}

/*
 * Window
 */

#ifdef LIBRW_SDL2

static void
addVideoMode(int displayIndex, int modeIndex)
{
	int i;
	SDL_DisplayMode mode;

	SDL_GetDisplayMode(displayIndex, modeIndex, &mode);

	for(i = 1; i < vkGlobals.numModes; i++){
		if(vkGlobals.modes[i].mode.w == mode.w &&
		   vkGlobals.modes[i].mode.h == mode.h &&
		   vkGlobals.modes[i].mode.format == mode.format){
			// had this mode already, remember highest refresh rate
			if(mode.refresh_rate > vkGlobals.modes[i].mode.refresh_rate)
				vkGlobals.modes[i].mode.refresh_rate = mode.refresh_rate;
			return;
		}
	}

	// none found, add
	vkGlobals.modes[vkGlobals.numModes].mode = mode;
	vkGlobals.modes[vkGlobals.numModes].flags = VIDEOMODEEXCLUSIVE;
	vkGlobals.numModes++;
}

static void
makeVideoModeList(int displayIndex)
{
	int i, num, depth;

	num = SDL_GetNumDisplayModes(displayIndex);
	if(num < 0)
		num = 0;
	rwFree(vkGlobals.modes);
	vkGlobals.modes = rwNewT(DisplayMode, num+1, ID_DRIVER | MEMDUR_EVENT);

	SDL_GetCurrentDisplayMode(displayIndex, &vkGlobals.modes[0].mode);
	vkGlobals.modes[0].flags = 0;
	vkGlobals.numModes = 1;

	for(i = 0; i < num; i++)
		addVideoMode(displayIndex, i);

	for(i = 0; i < vkGlobals.numModes; i++){
		depth = SDL_BITSPERPIXEL(vkGlobals.modes[i].mode.format);
		// set depth to power of two
		for(vkGlobals.modes[i].depth = 1; vkGlobals.modes[i].depth < depth; vkGlobals.modes[i].depth <<= 1);
	}
}

static int
openWindowSystem(EngineOpenParams *openparams)
{
	if(SDL_InitSubSystem(SDL_INIT_VIDEO) != 0){
		RWERROR((ERR_GENERAL, SDL_GetError()));
		return 0;
	}

	vkGlobals.currentDisplay = 0;
	vkGlobals.numDisplays = SDL_GetNumVideoDisplays();
	if(vkGlobals.currentDisplay >= vkGlobals.numDisplays){
		RWERROR((ERR_GENERAL, SDL_GetError()));
		SDL_QuitSubSystem(SDL_INIT_VIDEO);
		return 0;
	}

	makeVideoModeList(vkGlobals.currentDisplay);
	return 1;
}

static int
closeWindowSystem(void)
{
	rwFree(vkGlobals.modes);
	vkGlobals.modes = nil;
	SDL_QuitSubSystem(SDL_INIT_VIDEO);
	return 1;
}

static int
startWindow(void)
{
	SDL_Window *win;
	DisplayMode *mode;

	// the application owns the window, its size and fullscreen
	if(vkGlobals.externalWindow){
		vkGlobals.window = *vkGlobals.pWindow;
		return 1;
	}

	mode = &vkGlobals.modes[vkGlobals.currentMode];
	if(mode->flags & VIDEOMODEEXCLUSIVE){
		win = SDL_CreateWindow(vkGlobals.winTitle, SDL_WINDOWPOS_UNDEFINED, SDL_WINDOWPOS_UNDEFINED,
			mode->mode.w, mode->mode.h, SDL_WINDOW_RESIZABLE | SDL_WINDOW_VULKAN | SDL_WINDOW_FULLSCREEN);
		if(win)
			SDL_SetWindowDisplayMode(win, &mode->mode);
	}else{
		win = SDL_CreateWindow(vkGlobals.winTitle, SDL_WINDOWPOS_UNDEFINED, SDL_WINDOWPOS_UNDEFINED,
			vkGlobals.winWidth, vkGlobals.winHeight, SDL_WINDOW_RESIZABLE | SDL_WINDOW_VULKAN);
		if(win)
			SDL_SetWindowDisplayMode(win, nil);
	}
	if(win == nil){
		RWERROR((ERR_GENERAL, SDL_GetError()));
		return 0;
	}
	vkGlobals.window = win;
	*vkGlobals.pWindow = win;
	return 1;
}

static int
stopWindow(void)
{
	if(!vkGlobals.externalWindow)
		SDL_DestroyWindow(vkGlobals.window);
	vkGlobals.window = nil;
	return 1;
}

static void
getWindowSize(int *w, int *h)
{
	SDL_Vulkan_GetDrawableSize(vkGlobals.window, w, h);
}

static int
getInstanceExtensions(const char **names, uint32 *num)
{
	unsigned int n = *num;
	if(!SDL_Vulkan_GetInstanceExtensions(vkGlobals.window, &n, names)){
		RWERROR((ERR_GENERAL, SDL_GetError()));
		return 0;
	}
	*num = n;
	return 1;
}

static int
createSurface(void)
{
	if(!SDL_Vulkan_CreateSurface(vkGlobals.window, vkGlobals.instance, &vkGlobals.surface)){
		RWERROR((ERR_GENERAL, SDL_GetError()));
		return 0;
	}
	return 1;
}

static int
getNumDisplays(void)
{
	return SDL_GetNumVideoDisplays();
}

static const char*
getDisplayName(int n)
{
	return SDL_GetDisplayName(n);
}

#elif defined(LIBRW_SDL3)

static void
addVideoMode(const SDL_DisplayMode *mode)
{
	int i;

	for(i = 1; i < vkGlobals.numModes; i++){
		if(vkGlobals.modes[i].mode.w == mode->w &&
		   vkGlobals.modes[i].mode.h == mode->h &&
		   vkGlobals.modes[i].mode.format == mode->format){
			// had this mode already, remember highest refresh rate
			if(mode->refresh_rate > vkGlobals.modes[i].mode.refresh_rate)
				vkGlobals.modes[i].mode.refresh_rate = mode->refresh_rate;
			return;
		}
	}

	// none found, add
	vkGlobals.modes[vkGlobals.numModes].mode = *mode;
	vkGlobals.modes[vkGlobals.numModes].flags = VIDEOMODEEXCLUSIVE;
	vkGlobals.numModes++;
}

static void
makeVideoModeList(SDL_DisplayID display)
{
	int i, num, depth;
	const SDL_DisplayMode *currentMode;
	SDL_DisplayMode **modes;

	currentMode = SDL_GetCurrentDisplayMode(display);
	modes = SDL_GetFullscreenDisplayModes(display, &num);
	if(modes == nil)
		num = 0;

	rwFree(vkGlobals.modes);
	vkGlobals.modes = rwNewT(DisplayMode, num+1, ID_DRIVER | MEMDUR_EVENT);
	vkGlobals.numModes = 0;

	if(currentMode){
		vkGlobals.modes[0].mode = *currentMode;
		vkGlobals.modes[0].flags = 0;
		vkGlobals.numModes = 1;
	}

	for(i = 0; i < num; i++)
		addVideoMode(modes[i]);

	for(i = 0; i < vkGlobals.numModes; i++){
		depth = SDL_BITSPERPIXEL(vkGlobals.modes[i].mode.format);
		// set depth to power of two
		for(vkGlobals.modes[i].depth = 1; vkGlobals.modes[i].depth < depth; vkGlobals.modes[i].depth <<= 1);
	}

	SDL_free(modes);
}

static int
openWindowSystem(EngineOpenParams *openparams)
{
	SDL_DisplayID *displays;

	if(!SDL_InitSubSystem(SDL_INIT_VIDEO)){
		RWERROR((ERR_GENERAL, SDL_GetError()));
		return 0;
	}

	vkGlobals.currentDisplay = 0;
	displays = SDL_GetDisplays(&vkGlobals.numDisplays);
	if(displays == nil || vkGlobals.currentDisplay >= vkGlobals.numDisplays){
		RWERROR((ERR_GENERAL, SDL_GetError()));
		SDL_free(displays);
		SDL_QuitSubSystem(SDL_INIT_VIDEO);
		return 0;
	}

	makeVideoModeList(displays[vkGlobals.currentDisplay]);
	SDL_free(displays);
	return 1;
}

static int
closeWindowSystem(void)
{
	rwFree(vkGlobals.modes);
	vkGlobals.modes = nil;
	SDL_QuitSubSystem(SDL_INIT_VIDEO);
	return 1;
}

static int
startWindow(void)
{
	SDL_Window *win;
	DisplayMode *mode;

	// the application owns the window, its size and fullscreen
	if(vkGlobals.externalWindow){
		vkGlobals.window = *vkGlobals.pWindow;
		return 1;
	}

	mode = &vkGlobals.modes[vkGlobals.currentMode];
	if(mode->flags & VIDEOMODEEXCLUSIVE){
		win = SDL_CreateWindow(vkGlobals.winTitle, mode->mode.w, mode->mode.h, SDL_WINDOW_RESIZABLE | SDL_WINDOW_VULKAN);
		if(win){
			SDL_SetWindowFullscreenMode(win, &mode->mode);
			SDL_SetWindowFullscreen(win, true);
		}
	}else{
		win = SDL_CreateWindow(vkGlobals.winTitle, vkGlobals.winWidth, vkGlobals.winHeight, SDL_WINDOW_RESIZABLE | SDL_WINDOW_VULKAN);
		if(win)
			SDL_SetWindowFullscreenMode(win, nil);
	}
	if(win == nil){
		RWERROR((ERR_GENERAL, SDL_GetError()));
		return 0;
	}
	vkGlobals.window = win;
	*vkGlobals.pWindow = win;
	return 1;
}

static int
stopWindow(void)
{
	if(!vkGlobals.externalWindow)
		SDL_DestroyWindow(vkGlobals.window);
	vkGlobals.window = nil;
	return 1;
}

static void
getWindowSize(int *w, int *h)
{
	SDL_GetWindowSizeInPixels(vkGlobals.window, w, h);
}

static int
getInstanceExtensions(const char **names, uint32 *num)
{
	Uint32 n;
	const char *const *exts = SDL_Vulkan_GetInstanceExtensions(&n);
	if(exts == nil || n > *num){
		RWERROR((ERR_GENERAL, SDL_GetError()));
		return 0;
	}
	for(uint32 i = 0; i < n; i++)
		names[i] = exts[i];
	*num = n;
	return 1;
}

static int
createSurface(void)
{
	if(!SDL_Vulkan_CreateSurface(vkGlobals.window, vkGlobals.instance, nil, &vkGlobals.surface)){
		RWERROR((ERR_GENERAL, SDL_GetError()));
		return 0;
	}
	return 1;
}

static int
getNumDisplays(void)
{
	int count;
	SDL_free(SDL_GetDisplays(&count));
	return count;
}

// sdl3 names a display by its id, not its index
static const char*
getDisplayName(int n)
{
	int count;
	const char *name;
	SDL_DisplayID *displays = SDL_GetDisplays(&count);
	name = displays && n >= 0 && n < count ? SDL_GetDisplayName(displays[n]) : nil;
	SDL_free(displays);
	return name;
}

#elif defined(LIBRW_GLFW)

static void
addVideoMode(const GLFWvidmode *mode)
{
	int i;

	for(i = 1; i < vkGlobals.numModes; i++){
		if(vkGlobals.modes[i].mode.width == mode->width &&
		   vkGlobals.modes[i].mode.height == mode->height &&
		   vkGlobals.modes[i].mode.redBits == mode->redBits &&
		   vkGlobals.modes[i].mode.greenBits == mode->greenBits &&
		   vkGlobals.modes[i].mode.blueBits == mode->blueBits){
			// had this mode already, remember highest refresh rate
			if(mode->refreshRate > vkGlobals.modes[i].mode.refreshRate)
				vkGlobals.modes[i].mode.refreshRate = mode->refreshRate;
			return;
		}
	}

	// none found, add
	vkGlobals.modes[vkGlobals.numModes].mode = *mode;
	vkGlobals.modes[vkGlobals.numModes].flags = VIDEOMODEEXCLUSIVE;
	vkGlobals.numModes++;
}

static void
makeVideoModeList(GLFWmonitor *monitor)
{
	int i, num, depth;
	const GLFWvidmode *modes;

	modes = glfwGetVideoModes(monitor, &num);
	if(modes == nil)
		num = 0;
	rwFree(vkGlobals.modes);
	vkGlobals.modes = rwNewT(DisplayMode, num+1, ID_DRIVER | MEMDUR_EVENT);

	vkGlobals.modes[0].mode = *glfwGetVideoMode(monitor);
	vkGlobals.modes[0].flags = 0;
	vkGlobals.numModes = 1;

	for(i = 0; i < num; i++)
		addVideoMode(&modes[i]);

	for(i = 0; i < vkGlobals.numModes; i++){
		depth = vkGlobals.modes[i].mode.redBits +
			vkGlobals.modes[i].mode.greenBits +
			vkGlobals.modes[i].mode.blueBits;
		// set depth to power of two
		for(vkGlobals.modes[i].depth = 1; vkGlobals.modes[i].depth < depth; vkGlobals.modes[i].depth <<= 1);
	}
}

static void
glfwerr(int error, const char *desc)
{
	fprintf(stderr, "GLFW Error: %s\n", desc);
}

static int
openWindowSystem(EngineOpenParams *openparams)
{
	GLFWmonitor **monitors;

	glfwSetErrorCallback(glfwerr);
	if(!glfwInit()){
		RWERROR((ERR_GENERAL, "glfwInit() failed"));
		return 0;
	}
	if(!glfwVulkanSupported()){
		RWERROR((ERR_GENERAL, "glfwVulkanSupported() failed"));
		glfwTerminate();
		return 0;
	}

	vkGlobals.currentDisplay = 0;
	monitors = glfwGetMonitors(&vkGlobals.numDisplays);
	if(monitors == nil){
		RWERROR((ERR_GENERAL, "glfwGetMonitors() failed"));
		glfwTerminate();
		return 0;
	}
	vkGlobals.monitor = monitors[vkGlobals.currentDisplay];

	makeVideoModeList(vkGlobals.monitor);
	return 1;
}

static int
closeWindowSystem(void)
{
	rwFree(vkGlobals.modes);
	vkGlobals.modes = nil;
	glfwTerminate();
	return 1;
}

static int
startWindow(void)
{
	GLFWwindow *win;
	DisplayMode *mode;

	// the application owns the window, its size and fullscreen
	if(vkGlobals.externalWindow){
		vkGlobals.window = *vkGlobals.pWindow;
		return 1;
	}

	mode = &vkGlobals.modes[vkGlobals.currentMode];
	glfwWindowHint(GLFW_CLIENT_API, GLFW_NO_API);
	glfwWindowHint(GLFW_REFRESH_RATE, mode->mode.refreshRate);
	if(mode->flags & VIDEOMODEEXCLUSIVE)
		win = glfwCreateWindow(mode->mode.width, mode->mode.height, vkGlobals.winTitle, vkGlobals.monitor, nil);
	else
		win = glfwCreateWindow(vkGlobals.winWidth, vkGlobals.winHeight, vkGlobals.winTitle, nil, nil);
	if(win == nil){
		RWERROR((ERR_GENERAL, "glfwCreateWindow() failed"));
		return 0;
	}
	vkGlobals.window = win;
	*vkGlobals.pWindow = win;
	return 1;
}

static int
stopWindow(void)
{
	if(!vkGlobals.externalWindow)
		glfwDestroyWindow(vkGlobals.window);
	vkGlobals.window = nil;
	return 1;
}

static void
getWindowSize(int *w, int *h)
{
	glfwGetFramebufferSize(vkGlobals.window, w, h);
}

static int
getInstanceExtensions(const char **names, uint32 *num)
{
	uint32 n;
	const char **exts = glfwGetRequiredInstanceExtensions(&n);
	if(exts == nil || n > *num){
		RWERROR((ERR_GENERAL, "glfwGetRequiredInstanceExtensions() failed"));
		return 0;
	}
	for(uint32 i = 0; i < n; i++)
		names[i] = exts[i];
	*num = n;
	return 1;
}

static int
createSurface(void)
{
	return VKCHECK(glfwCreateWindowSurface(vkGlobals.instance, vkGlobals.window, nil, &vkGlobals.surface));
}

static int
getNumDisplays(void)
{
	int count;
	glfwGetMonitors(&count);
	return count;
}

static const char*
getDisplayName(int n)
{
	int count;
	GLFWmonitor **monitors = glfwGetMonitors(&count);
	if(monitors == nil || n < 0 || n >= count)
		return nil;
	return glfwGetMonitorName(monitors[n]);
}

#endif

/*
 * Vulkan
 */

static VkFormat
findDepthFormat(void)
{
	static VkFormat formats[] = { VK_FORMAT_D24_UNORM_S8_UINT, VK_FORMAT_D32_SFLOAT_S8_UINT };
	for(int i = 0; i < nelem(formats); i++){
		VkFormatProperties fp;
		vkGetPhysicalDeviceFormatProperties(vkGlobals.physDevice, formats[i], &fp);
		if(fp.optimalTilingFeatures & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT)
			return formats[i];
	}
	return VK_FORMAT_UNDEFINED;
}

static int
startVulkan(void)
{
	if(!VKCHECK(volkInitialize()))
		return 0;

	// instance
	vkb::InstanceBuilder ib(vkGetInstanceProcAddr);
	ib.set_app_name(vkGlobals.winTitle ? vkGlobals.winTitle : "librw")
	  .set_engine_name("librw")
	  .require_api_version(1, 3, 0);
#ifdef DEBUG
	// only if the layers are installed
	ib.request_validation_layers(true)
	  .use_default_debug_messenger();
#endif
	const char *exts[16];
	uint32 numExt = nelem(exts);
	if(!getInstanceExtensions(exts, &numExt))
		return 0;
	for(uint32 i = 0; i < numExt; i++)
		ib.enable_extension(exts[i]);
	auto instRet = ib.build();
	if(!instRet){
		RWERROR((ERR_GENERAL, instRet.error().message().c_str()));
		return 0;
	}
	vkb::Instance inst = instRet.value();
	vkGlobals.instance = inst.instance;
	vkGlobals.messenger = inst.debug_messenger;
	volkLoadInstance(vkGlobals.instance);

	if(!createSurface())
		return 0;

	// physical device and device
	VkPhysicalDeviceVulkan13Features f13 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES };
	f13.dynamicRendering = VK_TRUE;
	f13.synchronization2 = VK_TRUE;
	f13.shaderDemoteToHelperInvocation = VK_TRUE;
	f13.pipelineCreationCacheControl = VK_TRUE;
	VkPhysicalDeviceFeatures f10 = {};
	f10.samplerAnisotropy = VK_TRUE;
	vkb::PhysicalDeviceSelector sel(inst);
	auto physRet = sel.set_surface(vkGlobals.surface)
	                  .set_minimum_version(1, 3)
	                  .set_required_features_13(f13)
	                  .set_required_features(f10)
	                  .prefer_gpu_device_type(vkb::PreferredDeviceType::discrete)
	                  .select();
	if(!physRet){
		RWERROR((ERR_GENERAL, physRet.error().message().c_str()));
		return 0;
	}
	vkb::PhysicalDevice phys = physRet.value();
	// dxt where we have it, it isn't required
	VkPhysicalDeviceFeatures avail;
	vkGetPhysicalDeviceFeatures(phys.physical_device, &avail);
	if(avail.textureCompressionBC){
		f10.textureCompressionBC = VK_TRUE;
		phys.enable_features_if_present(f10);
	}
	vkCaps.dxtSupported = avail.textureCompressionBC;
	// vertex layouts out of the pipeline key where we have it
	VkPhysicalDeviceVertexInputDynamicStateFeaturesEXT vi = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_INPUT_DYNAMIC_STATE_FEATURES_EXT };
	vi.vertexInputDynamicState = VK_TRUE;
	vkGlobals.vertexInputDynamic = phys.enable_extension_if_present(VK_EXT_VERTEX_INPUT_DYNAMIC_STATE_EXTENSION_NAME) &&
		phys.enable_extension_features_if_present(vi);

	vkb::DeviceBuilder db(phys);
	auto devRet = db.build();
	if(!devRet){
		RWERROR((ERR_GENERAL, devRet.error().message().c_str()));
		return 0;
	}
	vkb::Device dev = devRet.value();
	vkGlobals.physDevice = phys.physical_device;
	vkGlobals.device = dev.device;
	volkLoadDevice(vkGlobals.device);
	vkGlobals.queue = dev.get_queue(vkb::QueueType::graphics).value();
	vkGlobals.queueFamily = dev.get_queue_index(vkb::QueueType::graphics).value();
	vkGetPhysicalDeviceProperties(vkGlobals.physDevice, &vkGlobals.props);
	vkCaps.maxAnisotropy = vkGlobals.props.limits.maxSamplerAnisotropy;

	// memory
	VmaVulkanFunctions vf = {};
	vf.vkGetInstanceProcAddr = vkGetInstanceProcAddr;
	vf.vkGetDeviceProcAddr = vkGetDeviceProcAddr;
	VmaAllocatorCreateInfo aci = {};
	aci.vulkanApiVersion = VK_API_VERSION_1_3;
	aci.physicalDevice = vkGlobals.physDevice;
	aci.device = vkGlobals.device;
	aci.instance = vkGlobals.instance;
	aci.pVulkanFunctions = &vf;
	// fewer, bigger blocks, so streaming rarely allocates device memory
	aci.preferredLargeHeapBlockSize = 64*1024*1024;
	if(!VKCHECK(vmaCreateAllocator(&aci, &vkGlobals.allocator)))
		return 0;

	vkGlobals.depthFormat = findDepthFormat();

	// frames
	VkCommandPoolCreateInfo pci = { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO };
	pci.queueFamilyIndex = vkGlobals.queueFamily;
	pci.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
	VkFenceCreateInfo fci = { VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
	fci.flags = VK_FENCE_CREATE_SIGNALED_BIT;
	VkSemaphoreCreateInfo sci = { VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
	for(int i = 0; i < vkGlobals.numFrames; i++){
		VkFrame *f = &vkGlobals.frames[i];
		vkCreateCommandPool(vkGlobals.device, &pci, nil, &f->pool);
		VkCommandBufferAllocateInfo ai = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO };
		ai.commandPool = f->pool;
		ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
		ai.commandBufferCount = 1;
		vkAllocateCommandBuffers(vkGlobals.device, &ai, &f->cmd);
		vkAllocateCommandBuffers(vkGlobals.device, &ai, &f->uploadCmd);
		vkCreateFence(vkGlobals.device, &fci, nil, &f->fence);
		vkCreateSemaphore(vkGlobals.device, &sci, nil, &f->acquireSem);
		f->stagingEnd = 0;
	}
	pci.flags |= VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
	vkCreateCommandPool(vkGlobals.device, &pci, nil, &vkGlobals.uploadPool);
	VkCommandBufferAllocateInfo ai = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO };
	ai.commandPool = vkGlobals.uploadPool;
	ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
	ai.commandBufferCount = 1;
	vkAllocateCommandBuffers(vkGlobals.device, &ai, &vkGlobals.oneTimeCmd);
	fci.flags = 0;
	vkCreateFence(vkGlobals.device, &fci, nil, &vkGlobals.oneTimeFence);
	if(!createStagingRing())
		return 0;
	// mips are blitted from the level above
	VkFormatProperties fp;
	vkGetPhysicalDeviceFormatProperties(vkGlobals.physDevice, VK_FORMAT_R8G8B8A8_UNORM, &fp);
	vkGlobals.mipFilter = fp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT ?
		VK_FILTER_LINEAR : VK_FILTER_NEAREST;
	vkGlobals.frame = 0;
	vkGlobals.frameStarted = 0;
	vkGlobals.cmd = VK_NULL_HANDLE;

	vkGlobals.vsync = 1;
	if(!createSwapchain())
		return 0;
	startPresentThread();
	vkGlobals.presentWidth = 0;
	vkGlobals.presentHeight = 0;
	vkGlobals.presentOffX = 0;
	vkGlobals.presentOffY = 0;
	return 1;
}

static int
stopVulkan(void)
{
	int i;
	stopPresentThread();
	deviceWaitIdle();
	// defers its semaphores, the loop below runs them
	destroySwapchainResources();
	destroyStandin();
	destroyMsaa();
	vkGlobals.minimized = 0;
	destroyUploads();
	for(i = 0; i < vkGlobals.numFrames; i++){
		VkFrame *f = &vkGlobals.frames[i];
		runDeferred(f, allDeferred);
		rwFree(f->deferred);
		f->deferred = nil;
		f->maxDeferred = 0;
		vkDestroySemaphore(vkGlobals.device, f->acquireSem, nil);
		vkDestroyFence(vkGlobals.device, f->fence, nil);
		vkDestroyCommandPool(vkGlobals.device, f->pool, nil);
	}
	destroyBufferArena();
	vkDestroyFence(vkGlobals.device, vkGlobals.oneTimeFence, nil);
	vkDestroyCommandPool(vkGlobals.device, vkGlobals.uploadPool, nil);
	vkDestroySwapchainKHR(vkGlobals.device, vkGlobals.swapchain, nil);
	vkGlobals.swapchain = VK_NULL_HANDLE;
	// vma asserts on leaks, leave them to the validation layer
	VmaTotalStatistics stats;
	vmaCalculateStatistics(vkGlobals.allocator, &stats);
	if(stats.total.statistics.allocationCount == 0)
		vmaDestroyAllocator(vkGlobals.allocator);
	else
		fprintf(stderr, "vk: %u allocations still alive at shutdown, rasters or geometry not destroyed\n",
			stats.total.statistics.allocationCount);
	vkGlobals.allocator = nil;
	vkDestroyDevice(vkGlobals.device, nil);
	vkDestroySurfaceKHR(vkGlobals.instance, vkGlobals.surface, nil);
	if(vkGlobals.messenger)
		vkb::destroy_debug_utils_messenger(vkGlobals.instance, vkGlobals.messenger);
	vkDestroyInstance(vkGlobals.instance, nil);
	vkGlobals.device = VK_NULL_HANDLE;
	vkGlobals.instance = VK_NULL_HANDLE;
	return 1;
}

static int
initVulkan(void)
{
	if(!openShaders())
		return 0;
	openState();
	openIm2D();
	openIm3D();
	return 1;
}

static int
termVulkan(void)
{
	// everything is destroyed through the deferred lists
	deviceWaitIdle();
	for(int i = 0; i < vkGlobals.numFrames; i++)
		runDeferred(&vkGlobals.frames[i], allDeferred);
	closeIm3D();
	closeIm2D();
	closeState();
	closeShaders();
	deviceWaitIdle();
	for(int i = 0; i < vkGlobals.numFrames; i++)
		runDeferred(&vkGlobals.frames[i], allDeferred);
	return 1;
}

static int
deviceSystem(DeviceReq req, void *arg, int32 n)
{
	EngineOpenParams *openparams;
	VideoMode *rwmode;
	const char *name;

	switch(req){
	case DEVICEOPEN:
		openparams = (EngineOpenParams*)arg;
		vkGlobals.winWidth = openparams->width;
		vkGlobals.winHeight = openparams->height;
		vkGlobals.winTitle = openparams->windowtitle;
		vkGlobals.pWindow = openparams->window;
		vkGlobals.externalWindow = *openparams->window != nil;
		vkGlobals.numFrames = VK_MAX_FRAMES;
		return openWindowSystem(openparams);
	case DEVICECLOSE:
		return closeWindowSystem();

	case DEVICEINIT:
		return startWindow() && startVulkan() && initVulkan();
	case DEVICETERM:
		return termVulkan() && stopVulkan() && stopWindow();

	case DEVICEFINALIZE:
		return 1;

	case DEVICEGETNUMSUBSYSTEMS:
		return vkGlobals.numDisplays;

	case DEVICEGETCURRENTSUBSYSTEM:
		return vkGlobals.currentDisplay;

	case DEVICESETSUBSYSTEM:
		vkGlobals.numDisplays = getNumDisplays();
		if(n < 0 || n >= vkGlobals.numDisplays)
			return 0;
		vkGlobals.currentDisplay = n;
#ifdef LIBRW_GLFW
		vkGlobals.monitor = glfwGetMonitors(&vkGlobals.numDisplays)[n];
#endif
		return 1;

	case DEVICEGETSUBSSYSTEMINFO:
		name = getDisplayName(n);
		if(name == nil)
			return 0;
		strncpy(((SubSystemInfo*)arg)->name, name, sizeof(SubSystemInfo::name));
		return 1;

	case DEVICEGETNUMVIDEOMODES:
		return vkGlobals.numModes;

	case DEVICEGETCURRENTVIDEOMODE:
		return vkGlobals.currentMode;

	case DEVICESETVIDEOMODE:
		if(n >= vkGlobals.numModes)
			return 0;
		vkGlobals.currentMode = n;
		return 1;

	case DEVICEGETVIDEOMODEINFO:
		if(n < 0)
			return 0;
		rwmode = (VideoMode*)arg;
#ifdef LIBRW_GLFW
		rwmode->width = vkGlobals.modes[n].mode.width;
		rwmode->height = vkGlobals.modes[n].mode.height;
#else
		rwmode->width = vkGlobals.modes[n].mode.w;
		rwmode->height = vkGlobals.modes[n].mode.h;
#endif
		rwmode->depth = vkGlobals.modes[n].depth;
		rwmode->flags = vkGlobals.modes[n].flags;
		return 1;

	// levels are sample counts, a new one is applied at the next frame
	case DEVICEGETMAXMULTISAMPLINGLEVELS:
		return getMaxSamples();
	case DEVICEGETMULTISAMPLINGLEVELS:
		if(vkGlobals.numSamples == 0)
			return 1;
		return vkGlobals.numSamples;
	case DEVICESETMULTISAMPLINGLEVELS:
		vkGlobals.numSamples = (uint32)n;
		return 1;
	default:
		assert(0 && "not implemented");
		return 0;
	}
	return 1;
}

Device renderdevice = {
	0.0f, 1.0f,
	vk::beginUpdate,
	vk::endUpdate,
	vk::clearCamera,
	vk::showRaster,
	vk::rasterRenderFast,
	vk::setRenderState,
	vk::getRenderState,
	vk::im2DRenderLine,
	vk::im2DRenderTriangle,
	vk::im2DRenderPrimitive,
	vk::im2DRenderIndexedPrimitive,
	vk::im3DTransform,
	vk::im3DRenderPrimitive,
	vk::im3DRenderIndexedPrimitive,
	vk::im3DEnd,
	vk::deviceSystem
};

}
}

#endif
