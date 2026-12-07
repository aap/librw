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
#include "vkimmed.h"
#include "vkpipe.h"

namespace rw {
namespace vk {

int32 im2dOverrideShader = -1;

// immediate geometry is appended to per frame host visible ring buffers
// a full ring is replaced by a bigger one, the old one dies with the frame
static const uint32 IM_RING_VERTEX_SIZE = 4*1024*1024;
static const uint32 IM_RING_INDEX_SIZE = 1024*1024;

struct ImBuffer
{
	VkBuffer buffer;
	VmaAllocation alloc;
	uint8 *data;
};

struct ImRing
{
	VkBufferUsageFlags usage;
	uint32 size;
	uint32 offset;
	int32 frame;	// frame the offset belongs to
	ImBuffer bufs[VK_MAX_FRAMES];
};
static ImRing im2DVertexRing, im2DIndexRing;
static ImRing im3DVertexRing, im3DIndexRing;

static void
imBufferCreate(ImBuffer *b, uint32 size, VkBufferUsageFlags usage)
{
	VkBufferCreateInfo bi = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
	bi.size = size;
	bi.usage = usage;
	bi.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
	VmaAllocationCreateInfo ai = {};
	ai.usage = VMA_MEMORY_USAGE_AUTO;
	ai.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT |
		VMA_ALLOCATION_CREATE_MAPPED_BIT;
	VmaAllocationInfo info;
	VkResult res = vmaCreateBuffer(vkGlobals.allocator, &bi, &ai, &b->buffer, &b->alloc, &info);
	assert(res == VK_SUCCESS);
	(void)res;
	b->data = (uint8*)info.pMappedData;
}

static void
imBufferDestroy(ImBuffer *b)
{
	if(b->buffer)
		vmaDestroyBuffer(vkGlobals.allocator, b->buffer, b->alloc);
	b->buffer = VK_NULL_HANDLE;
	b->alloc = nil;
	b->data = nil;
}

static void
imBufferDestroyDeferred(void *arg)
{
	imBufferDestroy((ImBuffer*)arg);
	rwFree(arg);
}

static void
imRingOpen(ImRing *ring, VkBufferUsageFlags usage, uint32 size)
{
	assert(vkGlobals.numFrames <= VK_MAX_FRAMES);
	ring->usage = usage;
	ring->size = size;
	ring->offset = 0;
	ring->frame = -1;
	for(int i = 0; i < vkGlobals.numFrames; i++)
		imBufferCreate(&ring->bufs[i], size, usage);
}

static void
imRingClose(ImRing *ring)
{
	for(int i = 0; i < VK_MAX_FRAMES; i++)
		imBufferDestroy(&ring->bufs[i]);
}

// returns the buffer of the current frame and the byte offset the data went to
static VkBuffer
imRingUpload(ImRing *ring, void *data, uint32 len, uint32 align, uint32 *offset)
{
	int f = vkGlobals.frame;
	if(ring->frame != f){
		ring->frame = f;
		ring->offset = 0;
	}
	ImBuffer *b = &ring->bufs[f];
	uint32 off = (ring->offset + align-1)/align*align;
	if(off + len > ring->size){
		// the gpu may still read the old buffer this frame
		ImBuffer *old = rwNewT(ImBuffer, 1, MEMDUR_EVENT);
		*old = *b;
		deferDestroy(imBufferDestroyDeferred, old);
		if(len > ring->size)
			ring->size = len*2;
		imBufferCreate(b, ring->size, ring->usage);
		off = 0;
	}
	ring->offset = off + len;
	if(len)
		memcpy(b->data + off, data, len);
	*offset = off;
	return b->buffer;
}

static VkPrimitiveTopology primTypeMap[] = {
	VK_PRIMITIVE_TOPOLOGY_POINT_LIST,	// invalid
	VK_PRIMITIVE_TOPOLOGY_LINE_LIST,
	VK_PRIMITIVE_TOPOLOGY_LINE_STRIP,
	VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST,
	VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP,
	VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN,
	VK_PRIMITIVE_TOPOLOGY_POINT_LIST
};

static VkVertexInputBindingDescription im2dBinding = {
	0, sizeof(Im2DVertex), VK_VERTEX_INPUT_RATE_VERTEX
};
static VkVertexInputAttributeDescription im2dAttribs[3] = {
	{ ATTRIB_POS,        0, VK_FORMAT_R32G32B32A32_SFLOAT, 0 },
	{ ATTRIB_COLOR,      0, VK_FORMAT_R8G8B8A8_UNORM,      offsetof(Im2DVertex, r) },
	{ ATTRIB_TEXCOORDS0, 0, VK_FORMAT_R32G32_SFLOAT,       offsetof(Im2DVertex, u) },
};

void
openIm2D(void)
{
	imRingOpen(&im2DIndexRing, VK_BUFFER_USAGE_INDEX_BUFFER_BIT, IM_RING_INDEX_SIZE);
	imRingOpen(&im2DVertexRing, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, IM_RING_VERTEX_SIZE);
}

void
closeIm2D(void)
{
	imRingClose(&im2DIndexRing);
	imRingClose(&im2DVertexRing);
}

static Im2DVertex tmpprimbuf[3];

void
im2DRenderLine(void *vertices, int32 numVertices, int32 vert1, int32 vert2)
{
	Im2DVertex *verts = (Im2DVertex*)vertices;
	tmpprimbuf[0] = verts[vert1];
	tmpprimbuf[1] = verts[vert2];
	im2DRenderPrimitive(PRIMTYPELINELIST, tmpprimbuf, 2);
}

void
im2DRenderTriangle(void *vertices, int32 numVertices, int32 vert1, int32 vert2, int32 vert3)
{
	Im2DVertex *verts = (Im2DVertex*)vertices;
	tmpprimbuf[0] = verts[vert1];
	tmpprimbuf[1] = verts[vert2];
	tmpprimbuf[2] = verts[vert3];
	im2DRenderPrimitive(PRIMTYPETRILIST, tmpprimbuf, 3);
}

static void
im2DSetXform(void)
{
	float32 xform[4];
	Camera *cam;
	cam = (Camera*)engine->currentCamera;
	// gl clip space as gl3, the shader converts to vulkan's
	xform[0] = 2.0f/cam->frameBuffer->width;
	xform[1] = -2.0f/cam->frameBuffer->height;
	xform[2] = -1.0f;
	xform[3] = 1.0f;
	setUniform(U_XFORM, xform);
}

static void
im2DSetup(PrimitiveType primType)
{
	setVertexLayout(&im2dBinding, 1, im2dAttribs, 3);
	setPrimitiveTopology(primTypeMap[primType]);
	bindPipeline(im2dOverrideShader >= 0 ? im2dOverrideShader : SHADER_IM2D);
	im2DSetXform();
	flushUniforms();
}

void
im2DRenderPrimitive(PrimitiveType primType, void *vertices, int32 numVertices)
{
	VkCommandBuffer cmd = vkGlobals.cmd;
	uint32 vbase;
	VkBuffer vb = imRingUpload(&im2DVertexRing, vertices,
		numVertices*sizeof(Im2DVertex), sizeof(Im2DVertex), &vbase);

	im2DSetup(primType);

	VkDeviceSize off = 0;
	vkCmdBindVertexBuffers(cmd, 0, 1, &vb, &off);
	vkCmdDraw(cmd, numVertices, 1, vbase/sizeof(Im2DVertex), 0);
}

void
im2DRenderIndexedPrimitive(PrimitiveType primType,
	void *vertices, int32 numVertices,
	void *indices, int32 numIndices)
{
	VkCommandBuffer cmd = vkGlobals.cmd;
	uint32 ibase, vbase;
	VkBuffer ib = imRingUpload(&im2DIndexRing, indices, numIndices*2, 4, &ibase);
	VkBuffer vb = imRingUpload(&im2DVertexRing, vertices,
		numVertices*sizeof(Im2DVertex), sizeof(Im2DVertex), &vbase);

	im2DSetup(primType);

	// indices are relative to the first vertex
	VkDeviceSize off = 0;
	vkCmdBindVertexBuffers(cmd, 0, 1, &vb, &off);
	vkCmdBindIndexBuffer(cmd, ib, ibase, VK_INDEX_TYPE_UINT16);
	vkCmdDrawIndexed(cmd, numIndices, 1, 0, vbase/sizeof(Im2DVertex), 0);
}

// Im3D

static VkVertexInputBindingDescription im3dBinding = {
	0, sizeof(Im3DVertex), VK_VERTEX_INPUT_RATE_VERTEX
};
static VkVertexInputAttributeDescription im3dAttribs[4] = {
	{ ATTRIB_POS,        0, VK_FORMAT_R32G32B32_SFLOAT, 0 },
	{ ATTRIB_NORMAL,     0, VK_FORMAT_R32G32B32_SFLOAT, offsetof(Im3DVertex, normal) },
	{ ATTRIB_COLOR,      0, VK_FORMAT_R8G8B8A8_UNORM,   offsetof(Im3DVertex, r) },
	{ ATTRIB_TEXCOORDS0, 0, VK_FORMAT_R32G32_SFLOAT,    offsetof(Im3DVertex, u) },
};
static int32 num3DVertices;
static uint32 im3DFlags;	// flags of the last im3DTransform
static int32 im3DShader;
static VkBuffer im3DVb;
static uint32 im3DVbase;

void
openIm3D(void)
{
	imRingOpen(&im3DIndexRing, VK_BUFFER_USAGE_INDEX_BUFFER_BIT, IM_RING_INDEX_SIZE);
	imRingOpen(&im3DVertexRing, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, IM_RING_VERTEX_SIZE);
}

void
closeIm3D(void)
{
	imRingClose(&im3DIndexRing);
	imRingClose(&im3DVertexRing);
}

// settable by user - TOOD: make this less shit
RGBA im3dMaterialColor = { 255, 255, 255, 255 };
SurfaceProperties im3dSurfaceProps = { 1.0f, 1.0f, 1.0f };

void
im3DTransform(void *vertices, int32 numVertices, Matrix *world, uint32 flags)
{
	if(world == nil){
		static Matrix ident;
		ident.setIdentity();
		world = &ident;
	}
	setWorldMatrix(world);
	if(flags & im3d::LIGHTING){
		setMaterial(im3dMaterialColor, im3dSurfaceProps);
		lightingCB();
		im3DShader = SHADER_DEFAULT_FULLLIGHT;
	}else
		im3DShader = SHADER_IM3D;

	if((flags & im3d::VERTEXUV) == 0)
		SetRenderStatePtr(TEXTURERASTER, nil);

	im3DVb = imRingUpload(&im3DVertexRing, vertices,
		numVertices*sizeof(Im3DVertex), sizeof(Im3DVertex), &im3DVbase);
	num3DVertices = numVertices;
	im3DFlags = flags;
}

// rw's d3d9 im3d submit node: vertex alpha on unless allopaque, and it stays set
static void
im3DSetup(PrimitiveType primType)
{
	SetRenderState(VERTEXALPHA, !(im3DFlags & im3d::ALLOPAQUE));
	setVertexLayout(&im3dBinding, 1, im3dAttribs, 4);
	setPrimitiveTopology(primTypeMap[primType]);
	bindPipeline(im3DShader);
	flushUniforms();
	// buffer starts at the vertices so plain and indexed draws both index from 0
	VkDeviceSize off = im3DVbase;
	vkCmdBindVertexBuffers(vkGlobals.cmd, 0, 1, &im3DVb, &off);
}

void
im3DRenderPrimitive(PrimitiveType primType)
{
	im3DSetup(primType);
	vkCmdDraw(vkGlobals.cmd, num3DVertices, 1, 0, 0);
}

void
im3DRenderIndexedPrimitive(PrimitiveType primType, void *indices, int32 numIndices)
{
	uint32 ibase;
	VkBuffer ib = imRingUpload(&im3DIndexRing, indices, numIndices*2, 4, &ibase);

	im3DSetup(primType);
	vkCmdBindIndexBuffer(vkGlobals.cmd, ib, ibase, VK_INDEX_TYPE_UINT16);
	vkCmdDrawIndexed(vkGlobals.cmd, numIndices, 1, 0, 0, 0);
}

void
im3DEnd(void)
{
}

}
}

#endif
