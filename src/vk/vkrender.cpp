#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <assert.h>

#include "../rwbase.h"
#include "../rwerror.h"
#include "../rwplg.h"
#include "../rwrender.h"
#include "../rwengine.h"
#include "../rwpipeline.h"
#include "../rwobjects.h"
#ifdef RW_VULKAN
#include "rwvk.h"
#include "rwvkpipe.h"
#include "vkdevice.h"
#include "vkshader.h"
#include "vkstate.h"
#include "vkpipe.h"

namespace rw {
namespace vk {

// shader picked by the render cb, rebound before every draw since
// the gs alpha emulation changes render states between draws
static int curShader;

void setCurrentShader(int shader) { curShader = shader; }

/*
 * buffers
 */

// small buffers are ranges of big shared ones, draws from the same one need no rebinding
#define ARENA_CHUNK_SIZE (16*1024*1024)

struct ArenaChunk
{
	VkBuffer buffer;
	VmaAllocation alloc;
	VmaVirtualBlock block;
};
static ArenaChunk *arenaChunks;
static int32 numArenaChunks;

static bool32
createOwnBuffer(VkBuffer *buffer, VmaAllocation *alloc, uint32 size, VkBufferUsageFlags usage)
{
	VkBufferCreateInfo info = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
	info.size = size ? size : 4;
	info.usage = usage | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
	info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
	VmaAllocationCreateInfo ainfo = {};
	ainfo.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
	return vmaCreateBuffer(vkGlobals.allocator, &info, &ainfo, buffer, alloc, nil) == VK_SUCCESS;
}

static bool32
allocArena(VkBuf *buf, uint32 size, uint32 stride)
{
	VmaVirtualAllocationCreateInfo info = {};
	// room to move the start to a multiple of the stride
	info.size = (size ? size : 4) + stride-1;
	info.alignment = 4;
	VkDeviceSize offset;
	int32 i;
	for(i = numArenaChunks-1; i >= 0; i--)
		if(vmaVirtualAllocate(arenaChunks[i].block, &info, &buf->range, &offset) == VK_SUCCESS)
			break;
	if(i < 0){
		ArenaChunk c;
		if(!createOwnBuffer(&c.buffer, &c.alloc, ARENA_CHUNK_SIZE,
		                    VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT))
			return 0;
		VmaVirtualBlockCreateInfo binfo = {};
		binfo.size = ARENA_CHUNK_SIZE;
		vmaCreateVirtualBlock(&binfo, &c.block);
		arenaChunks = rwResizeT(ArenaChunk, arenaChunks, numArenaChunks+1, MEMDUR_EVENT | ID_DRIVER);
		i = numArenaChunks++;
		arenaChunks[i] = c;
		if(vmaVirtualAllocate(c.block, &info, &buf->range, &offset) != VK_SUCCESS)
			return 0;
	}
	buf->buffer = arenaChunks[i].buffer;
	buf->chunk = i;
	buf->offset = (uint32)((offset + stride-1)/stride*stride);
	return 1;
}

// buffers still in a chunk are leaks, the device goes away with them
void
destroyBufferArena(void)
{
	int32 n = 0;
	for(int32 i = 0; i < numArenaChunks; i++){
		ArenaChunk *c = &arenaChunks[i];
		if(!vmaIsVirtualBlockEmpty(c->block)){
			vmaClearVirtualBlock(c->block);
			n++;
		}
		vmaDestroyVirtualBlock(c->block);
		vmaDestroyBuffer(vkGlobals.allocator, c->buffer, c->alloc);
	}
	if(n)
		fprintf(stderr, "vk: %d buffer chunks still in use at shutdown, geometry not destroyed\n", n);
	rwFree(arenaChunks);
	arenaChunks = nil;
	numArenaChunks = 0;
}

void
createBuffer(VkBuf *buf, uint32 size, uint32 stride, VkBufferUsageFlags usage)
{
	buf->alloc = nil;
	buf->range = VK_NULL_HANDLE;
	buf->chunk = -1;
	buf->offset = 0;
	buf->size = size;
	if(stride == 0)
		stride = 1;
	if(size <= ARENA_CHUNK_SIZE/4 && allocArena(buf, size, stride))
		return;
	buf->chunk = -1;
	if(!createOwnBuffer(&buf->buffer, &buf->alloc, size, usage)){
		buf->buffer = VK_NULL_HANDLE;
		buf->alloc = nil;
		buf->size = 0;
	}
}

// queued, the copy goes out before the frame's commands
void
uploadBuffer(VkBuf *buf, void *data, uint32 size)
{
	if(buf->buffer == VK_NULL_HANDLE || size == 0)
		return;
	assert(size <= buf->size);

	VkBuffer staging;
	VkDeviceSize offset;
	VmaAllocation alloc;
	uint8 *dst = allocStaging(size, 4, 0, &staging, &offset, &alloc);
	if(dst == nil)
		return;
	memcpy(dst, data, size);
	queueBufferUpload(buf->buffer, buf->offset, staging, alloc, offset, size);
}

static void
destroyBufferCB(void *arg)
{
	VkBuf *buf = (VkBuf*)arg;
	if(buf->chunk >= 0)
		vmaVirtualFree(arenaChunks[buf->chunk].block, buf->range);
	else
		vmaDestroyBuffer(vkGlobals.allocator, buf->buffer, buf->alloc);
	rwFree(buf);
}

void
deleteBuffer(VkBuf *buf)
{
	if(buf->buffer == VK_NULL_HANDLE)
		return;
	// device is gone after Engine::stop, it took the buffer with it
	if(vkGlobals.device == VK_NULL_HANDLE){
		buf->buffer = VK_NULL_HANDLE;
		buf->alloc = nil;
		buf->size = 0;
		return;
	}
	// between frames its upload would go out after the frame that frees it
	if(!vkGlobals.frameStarted)
		cancelBufferUploads(buf->buffer, buf->offset, buf->size);
	// the gpu may still read it this frame
	VkBuf *old = rwNewT(VkBuf, 1, MEMDUR_EVENT | ID_DRIVER);
	*old = *buf;
	deferDestroy(destroyBufferCB, old);
	buf->buffer = VK_NULL_HANDLE;
	buf->alloc = nil;
	buf->size = 0;
}

/*
 * vertex input
 */

// current bindings, rebound when the command buffer changes (e.g. after a submit)
static VkCommandBuffer bindCmd;
static VkBuffer bindBufs[2];
static VkDeviceSize bindOffsets[2];
static int bindNum;
static VkBuffer bindIbo;
// where the current header's buffers start, in elements
static int32 vertexBase;
static uint32 indexBase;

static void
bindVertexInput(void)
{
	VkCommandBuffer cmd = vkGlobals.cmd;
	bindCmd = cmd;
	vkCmdBindVertexBuffers(cmd, 0, bindNum, bindBufs, bindOffsets);
	vkCmdBindIndexBuffer(cmd, bindIbo, 0, VK_INDEX_TYPE_UINT16);
}

void
buildVertexLayout(InstanceDataHeader *header)
{
	VertexLayout *l = &getVkHeader(header)->layout;
	bool hasNormal = false;
	int n = 0;

	memset(l, 0, sizeof(*l));
	l->bindings[0].binding = 0;
	l->bindings[0].stride = header->numAttribs ? header->attribDesc[0].stride : 0;
	l->bindings[0].inputRate = VK_VERTEX_INPUT_RATE_VERTEX;
	l->numBindings = 1;
	AttribDesc *a;
	for(a = header->attribDesc; a != &header->attribDesc[header->numAttribs]; a++){
		l->attribs[n].location = a->index;
		l->attribs[n].binding = 0;
		l->attribs[n].format = (VkFormat)a->format;
		l->attribs[n].offset = a->offset;
		n++;
		if(a->index == ATTRIB_NORMAL)
			hasNormal = true;
	}
	// a missing normal stream reads zero as in d3d
	if(!hasNormal){
		l->bindings[1].binding = 1;
		l->bindings[1].stride = 0;
		l->bindings[1].inputRate = VK_VERTEX_INPUT_RATE_VERTEX;
		l->numBindings = 2;
		l->attribs[n].location = ATTRIB_NORMAL;
		l->attribs[n].binding = 1;
		l->attribs[n].format = VK_FORMAT_R32G32B32_SFLOAT;
		l->attribs[n].offset = 0;
		n++;
	}
	l->numAttribs = n;
	hashVertexLayout(l);
}

void
setupVertexInput(InstanceDataHeader *header)
{
	VertexLayout *l = &getVkHeader(header)->layout;
	if(l->hash == 0)
		buildVertexLayout(header);	// header not made by our instance callbacks
	// someone else (im2d/im3d) setting a layout also means they rebound buffers
	bool32 dirty = setVertexLayoutCached(l);
	setPrimitiveTopology((VkPrimitiveTopology)header->primType);
	assert(l->bindings[0].stride == 0 || getVkHeader(header)->vbo.offset % l->bindings[0].stride == 0);
	vertexBase = l->bindings[0].stride ? getVkHeader(header)->vbo.offset/l->bindings[0].stride : 0;
	indexBase = getVkHeader(header)->ibo.offset/2;

	VkBuffer vbo = getVkHeader(header)->vbo.buffer;
	VkBuffer nrm = l->numBindings > 1 ? getZeroBuffer() : VK_NULL_HANDLE;
	if(!dirty && bindCmd == vkGlobals.cmd && bindNum == l->numBindings &&
	   bindBufs[0] == vbo && bindBufs[1] == nrm && bindIbo == getVkHeader(header)->ibo.buffer)
		return;
	bindBufs[0] = vbo;
	bindBufs[1] = nrm;
	bindOffsets[0] = 0;
	bindOffsets[1] = 0;
	bindNum = l->numBindings;
	bindIbo = getVkHeader(header)->ibo.buffer;
	bindVertexInput();
}

void
teardownVertexInput(InstanceDataHeader *header)
{
	// nothing, bindings are replaced by the next setup
}

/*
 * drawing
 */

void
drawInst_simple(InstanceDataHeader *header, InstanceData *inst)
{
	bindPipeline(curShader);
	flushUniforms();
	if(bindCmd != vkGlobals.cmd)
		bindVertexInput();
	vkCmdDrawIndexed(vkGlobals.cmd, inst->numIndex, 1, indexBase + inst->offset/2, vertexBase, 0);
}

// emulate ps2 alpha test FB_ONLY: failed alpha writes to frame but not depth buffer
static void
drawInst_GSemu(InstanceDataHeader *header, InstanceData *inst)
{
	uint32 hasAlpha;
	int alphafunc, alpharef, gsalpharef;
	int zwrite;
	hasAlpha = getAlphaBlend();
	if(hasAlpha){
		zwrite = rw::GetRenderState(rw::ZWRITEENABLE);
		alphafunc = rw::GetRenderState(rw::ALPHATESTFUNC);
		if(zwrite){
			alpharef = rw::GetRenderState(rw::ALPHATESTREF);
			gsalpharef = rw::GetRenderState(rw::GSALPHATESTREF);

			SetRenderState(rw::ALPHATESTFUNC, rw::ALPHAGREATEREQUAL);
			SetRenderState(rw::ALPHATESTREF, gsalpharef);
			drawInst_simple(header, inst);
			SetRenderState(rw::ALPHATESTFUNC, rw::ALPHALESS);
			SetRenderState(rw::ZWRITEENABLE, 0);
			drawInst_simple(header, inst);
			SetRenderState(rw::ZWRITEENABLE, 1);
			SetRenderState(rw::ALPHATESTFUNC, alphafunc);
			SetRenderState(rw::ALPHATESTREF, alpharef);
		}else{
			SetRenderState(rw::ALPHATESTFUNC, rw::ALPHAALWAYS);
			drawInst_simple(header, inst);
			SetRenderState(rw::ALPHATESTFUNC, alphafunc);
		}
	}else
		drawInst_simple(header, inst);
}

void
drawInst(InstanceDataHeader *header, InstanceData *inst)
{
	if(rw::GetRenderState(rw::GSALPHATEST))
		drawInst_GSemu(header, inst);
	else
		drawInst_simple(header, inst);
}

/*
 * object uniforms
 */

int32
lightingCB(Atomic *atomic)
{
	WorldLights lightData;
	Light *directionals[8];
	Light *locals[8];
	lightData.directionals = directionals;
	lightData.numDirectionals = 8;
	lightData.locals = locals;
	lightData.numLocals = 8;

	if(atomic->geometry->flags & rw::Geometry::LIGHT)
		((World*)engine->currentWorld)->enumerateLights(atomic, &lightData);
	else
		memset(&lightData, 0, sizeof(lightData));
	return setLights(&lightData);
}

int32
lightingCB(void)
{
	WorldLights lightData;
	Light *directionals[8];
	Light *locals[8];
	lightData.directionals = directionals;
	lightData.numDirectionals = 8;
	lightData.locals = locals;
	lightData.numLocals = 8;

	((World*)engine->currentWorld)->enumerateLights(&lightData);
	return setLights(&lightData);
}

void
defaultRenderCB(Atomic *atomic, InstanceDataHeader *header)
{
	Material *m;

	uint32 flags = atomic->geometry->flags;
	setWorldMatrix(atomic->getFrame()->getLTM());
	int32 vsBits = lightingCB(atomic);

	setupVertexInput(header);

	InstanceData *inst = header->inst;
	int32 n = header->numMeshes;

	while(n--){
		m = inst->material;

		setMaterial(flags, m->color, m->surfaceProps);

		setTexture(0, m->texture);

		rw::SetRenderState(VERTEXALPHA, inst->vertexAlpha || m->color.alpha != 0xFF);

		// fog and alpha ref are state uniforms, flushUniforms picks them up
		if((vsBits & VSLIGHT_MASK) == 0){
			if(getAlphaTest())
				curShader = SHADER_DEFAULT;
			else
				curShader = SHADER_DEFAULT_NOAT;
		}else{
			if(getAlphaTest())
				curShader = SHADER_DEFAULT_FULLLIGHT;
			else
				curShader = SHADER_DEFAULT_FULLLIGHT_NOAT;
		}

		drawInst(header, inst);
		inst++;
	}
	teardownVertexInput(header);
}

}
}

#endif
