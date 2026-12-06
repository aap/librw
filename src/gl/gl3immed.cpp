#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <assert.h>

#include "../rwbase.h"
#include "../rwerror.h"
#include "../rwplg.h"
#include "../rwrender.h"
#include "../rwpipeline.h"
#include "../rwobjects.h"
#include "../rwengine.h"
#ifdef RW_OPENGL
#include "rwgl3.h"
#include "rwgl3impl.h"
#include "rwgl3shader.h"

namespace rw {
namespace gl3 {

uint32 im2DVbo, im2DIbo;
#ifdef RW_GL_USE_VAOS
uint32 im2DVao;
#endif

Shader *im2dOverrideShader;

static int32 u_xform;

// immediate geometry is appended to ring buffers instead of respecifying the store per primitive,
// a full ring is orphaned and writing starts over
static const uint32 IM_RING_VERTEX_SIZE = 4*1024*1024;
static const uint32 IM_RING_INDEX_SIZE = 1024*1024;

struct ImRing
{
	uint32 size;
	uint32 offset;
};
static ImRing im2DVertexRing, im2DIndexRing;
static ImRing im3DVertexRing, im3DIndexRing;

// the buffer must be bound to target, returns the byte offset the data went to
static uint32
imRingUpload(ImRing *ring, GLenum target, void *data, uint32 len, uint32 align)
{
	uint32 off = (ring->offset + align-1)/align*align;
	if(off + len > ring->size){
		if(len > ring->size)
			ring->size = len*2;
		glBufferData(target, ring->size, nil, GL_STREAM_DRAW);
		off = 0;
	}
	ring->offset = off + len;
	if(len == 0)
		return off;
	void *dst = nil;
	if(gl3Caps.glversion >= 30)
		dst = glMapBufferRange(target, off, len,
			GL_MAP_WRITE_BIT | GL_MAP_INVALIDATE_RANGE_BIT | GL_MAP_UNSYNCHRONIZED_BIT);
	if(dst){
		memcpy(dst, data, len);
		glUnmapBuffer(target);
	}else
		glBufferSubData(target, off, len, data);
	return off;
}

static void
imRingOpen(ImRing *ring, GLenum target, uint32 size)
{
	ring->size = size;
	ring->offset = 0;
	glBufferData(target, size, nil, GL_STREAM_DRAW);
}

// copy of a layout with the pointers moved to where the vertices were written
static void
imRebaseAttribs(AttribDesc *dst, AttribDesc *src, int32 n, uint32 base)
{
	for(int32 i = 0; i < n; i++){
		dst[i] = src[i];
		dst[i].offset += base;
	}
}

static Shader *im2dShader;
static AttribDesc im2dattribDesc[3] = {
	{ ATTRIB_POS,        GL_FLOAT,         GL_FALSE, 4,
		sizeof(Im2DVertex), 0 },
	{ ATTRIB_COLOR,      GL_UNSIGNED_BYTE, GL_TRUE,  4,
		sizeof(Im2DVertex), offsetof(Im2DVertex, r) },
	{ ATTRIB_TEXCOORDS0, GL_FLOAT,         GL_FALSE, 2,
		sizeof(Im2DVertex), offsetof(Im2DVertex, u) },
};

static int primTypeMap[] = {
	GL_POINTS,	// invalid
	GL_LINES,
	GL_LINE_STRIP,
	GL_TRIANGLES,
	GL_TRIANGLE_STRIP,
	GL_TRIANGLE_FAN,
	GL_POINTS
};

void
openIm2D(void)
{
	// must already be registered by device. we just need the value
	u_xform = registerUniform("u_xform", UNIFORM_VEC4);

#include "shaders/im2d_gl.inc"
#include "shaders/simple_fs_gl.inc"
	const char *vs[] = { shaderDecl, header_vert_src, im2d_vert_src, nil };
	const char *fs[] = { shaderDecl, header_frag_src, simple_frag_src, nil };
	im2dShader = Shader::create(vs, fs);
	assert(im2dShader);

#ifdef RW_GL_USE_VAOS
	glGenVertexArrays(1, &im2DVao);
	glBindVertexArray(im2DVao);
#endif

	glGenBuffers(1, &im2DIbo);
	bindElementBuffer(im2DIbo);
	imRingOpen(&im2DIndexRing, GL_ELEMENT_ARRAY_BUFFER, IM_RING_INDEX_SIZE);

	glGenBuffers(1, &im2DVbo);
	bindArrayBuffer(im2DVbo);
	imRingOpen(&im2DVertexRing, GL_ARRAY_BUFFER, IM_RING_VERTEX_SIZE);
}

void
closeIm2D(void)
{
	deleteBuffer(&im2DIbo);
	deleteBuffer(&im2DVbo);
#ifdef RW_GL_USE_VAOS
	glDeleteVertexArrays(1, &im2DVao);
#endif
	im2dShader->destroy();
	im2dShader = nil;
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

void
im2DSetXform(void)
{
	GLfloat xform[4];
	Camera *cam;
	cam = (Camera*)engine->currentCamera;
	xform[0] = 2.0f/cam->frameBuffer->width;
	xform[1] = -2.0f/cam->frameBuffer->height;
	xform[2] = -1.0f;
	xform[3] = 1.0f;
	setUniform(u_xform, xform);
//	glUniform4fv(currentShader->uniformLocations[u_xform], 1, xform);
}

void
im2DRenderPrimitive(PrimitiveType primType, void *vertices, int32 numVertices)
{
#ifdef RW_GL_USE_VAOS
	glBindVertexArray(im2DVao);
#endif

	bindArrayBuffer(im2DVbo);
	uint32 vbase = imRingUpload(&im2DVertexRing, GL_ARRAY_BUFFER, vertices,
		numVertices*sizeof(Im2DVertex), sizeof(Im2DVertex));

	if(im2dOverrideShader)
		im2dOverrideShader->use();
	else
		im2dShader->use();
	// vertices are stride aligned in the ring so the cached pointers stay valid
	setAttribPointers(im2dattribDesc, 3);

	im2DSetXform();

	flushCache();
	glDrawArrays(primTypeMap[primType], vbase/sizeof(Im2DVertex), numVertices);
	disableAttribPointers(im2dattribDesc, 3);
}

void
im2DRenderIndexedPrimitive(PrimitiveType primType,
	void *vertices, int32 numVertices,
	void *indices, int32 numIndices)
{
#ifdef RW_GL_USE_VAOS
	glBindVertexArray(im2DVao);
#endif

	bindElementBuffer(im2DIbo);
	uint32 ibase = imRingUpload(&im2DIndexRing, GL_ELEMENT_ARRAY_BUFFER, indices, numIndices*2, 4);

	bindArrayBuffer(im2DVbo);
	uint32 vbase = imRingUpload(&im2DVertexRing, GL_ARRAY_BUFFER, vertices,
		numVertices*sizeof(Im2DVertex), sizeof(Im2DVertex));

	if(im2dOverrideShader)
		im2dOverrideShader->use();
	else
		im2dShader->use();
	// indices are relative to the first vertex, so the pointers move instead
	AttribDesc attribs[3];
	imRebaseAttribs(attribs, im2dattribDesc, 3, vbase);
	setAttribPointers(attribs, 3);

	im2DSetXform();

	flushCache();
	glDrawElements(primTypeMap[primType], numIndices,
	               GL_UNSIGNED_SHORT, (void*)(uintptr)ibase);
	disableAttribPointers(attribs, 3);
}


// Im3D


static Shader *im3dShader;
static AttribDesc im3dattribDesc[4] = {
	{ ATTRIB_POS,        GL_FLOAT,         GL_FALSE, 3,
		sizeof(Im3DVertex), 0 },
	{ ATTRIB_NORMAL,     GL_FLOAT,         GL_FALSE, 3,
		sizeof(Im3DVertex), offsetof(Im3DVertex, normal) },
	{ ATTRIB_COLOR,      GL_UNSIGNED_BYTE, GL_TRUE,  4,
		sizeof(Im3DVertex), offsetof(Im3DVertex, r) },
	{ ATTRIB_TEXCOORDS0, GL_FLOAT,         GL_FALSE, 2,
		sizeof(Im3DVertex), offsetof(Im3DVertex, u) },
};
static uint32 im3DVbo, im3DIbo;
#ifdef RW_GL_USE_VAOS
static uint32 im3DVao;
#endif
static int32 num3DVertices;	// not actually needed here
static uint32 im3DFlags;	// flags of the last im3DTransform

void
openIm3D(void)
{
#include "shaders/im3d_gl.inc"
#include "shaders/simple_fs_gl.inc"
	const char *vs[] = { shaderDecl, header_vert_src, im3d_vert_src, nil };
	const char *fs[] = { shaderDecl, header_frag_src, simple_frag_src, nil };
	im3dShader = Shader::create(vs, fs);
	assert(im3dShader);

#ifdef RW_GL_USE_VAOS
	glGenVertexArrays(1, &im3DVao);
	glBindVertexArray(im3DVao);
#endif

	glGenBuffers(1, &im3DIbo);
	bindElementBuffer(im3DIbo);
	imRingOpen(&im3DIndexRing, GL_ELEMENT_ARRAY_BUFFER, IM_RING_INDEX_SIZE);

	glGenBuffers(1, &im3DVbo);
	bindArrayBuffer(im3DVbo);
	imRingOpen(&im3DVertexRing, GL_ARRAY_BUFFER, IM_RING_VERTEX_SIZE);
}

void
closeIm3D(void)
{
	deleteBuffer(&im3DIbo);
	deleteBuffer(&im3DVbo);
#ifdef RW_GL_USE_VAOS
	glDeleteVertexArrays(1, &im3DVao);
#endif
	im3dShader->destroy();
	im3dShader = nil;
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
		int32 vsBits = lightingCB();
		defaultShader_fullLight->use();
	}else
		im3dShader->use();

	if((flags & im3d::VERTEXUV) == 0)
		SetRenderStatePtr(TEXTURERASTER, nil);

#ifdef RW_GL_USE_VAOS
	glBindVertexArray(im3DVao);
#endif

	bindArrayBuffer(im3DVbo);
	uint32 vbase = imRingUpload(&im3DVertexRing, GL_ARRAY_BUFFER, vertices,
		numVertices*sizeof(Im3DVertex), sizeof(Im3DVertex));
	// pointers start at the vertices so plain and indexed draws both index from 0
	AttribDesc attribs[4];
	imRebaseAttribs(attribs, im3dattribDesc, 4, vbase);
	setAttribPointers(attribs, 4);
	num3DVertices = numVertices;
	im3DFlags = flags;
}

// rw's d3d9 im3d submit node: vertex alpha on unless allopaque, and it stays set
static void
im3DSetVertexAlpha(void)
{
	SetRenderState(VERTEXALPHA, !(im3DFlags & im3d::ALLOPAQUE));
}

void
im3DRenderPrimitive(PrimitiveType primType)
{
	im3DSetVertexAlpha();
	flushCache();
	glDrawArrays(primTypeMap[primType], 0, num3DVertices);
}

void
im3DRenderIndexedPrimitive(PrimitiveType primType, void *indices, int32 numIndices)
{
	bindElementBuffer(im3DIbo);
	uint32 ibase = imRingUpload(&im3DIndexRing, GL_ELEMENT_ARRAY_BUFFER, indices, numIndices*2, 4);

	im3DSetVertexAlpha();
	flushCache();
	glDrawElements(primTypeMap[primType], numIndices,
	               GL_UNSIGNED_SHORT, (void*)(uintptr)ibase);
}

void
im3DEnd(void)
{
#ifndef RW_GL_USE_VAOS
	disableAttribPointers(im3dattribDesc, 4);
#endif
}

}
}

#endif
