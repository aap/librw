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
#ifdef RW_OPENGL
#include "rwgl3.h"
#include "rwgl3shader.h"

#include "rwgl3impl.h"

namespace rw {
namespace gl3 {

#define MAX_LIGHTS 

void
drawInst_simple(InstanceDataHeader *header, InstanceData *inst)
{
	flushCache();
	glDrawElements(header->primType, inst->numIndex,
	               GL_UNSIGNED_SHORT, (void*)(uintptr)inst->offset);
}

// Emulate PS2 GS alpha test FB_ONLY case: failed alpha writes to frame- but not to depth buffer
void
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


// mirror of the gl vertex input state so redundant binds and pointer calls can be skipped
enum { MAX_CACHED_ATTRIBS = 32 };
static uint32 curArrayBuffer;
static uint32 curElementBuffer;
#ifndef RW_GL_USE_VAOS
static uint32 enabledAttribs;
static AttribDesc curAttribs[MAX_CACHED_ATTRIBS];
static uint32 curAttribBuffers[MAX_CACHED_ATTRIBS];
#endif

void
bindArrayBuffer(uint32 buf)
{
	if(curArrayBuffer != buf){
		glBindBuffer(GL_ARRAY_BUFFER, buf);
		curArrayBuffer = buf;
	}
}

void
bindElementBuffer(uint32 buf)
{
#ifdef RW_GL_USE_VAOS
	// element binding is vao state
	glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, buf);
#else
	if(curElementBuffer != buf){
		glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, buf);
		curElementBuffer = buf;
	}
#endif
}

void
deleteBuffer(uint32 *buf)
{
	// gl unbinds a deleted buffer, and the name may be handed out again
	if(curArrayBuffer == *buf)
		curArrayBuffer = 0;
	if(curElementBuffer == *buf)
		curElementBuffer = 0;
#ifndef RW_GL_USE_VAOS
	for(int i = 0; i < MAX_CACHED_ATTRIBS; i++)
		if(curAttribBuffers[i] == *buf)
			curAttribBuffers[i] = ~0u;
#endif
	glDeleteBuffers(1, buf);
}

void
setAttribPointers(AttribDesc *attribDescs, int32 numAttribs)
{
	AttribDesc *a;
#ifdef RW_GL_USE_VAOS
	for(a = attribDescs; a != &attribDescs[numAttribs]; a++){
		glEnableVertexAttribArray(a->index);
		glVertexAttribPointer(a->index, a->size, a->type, a->normalized,
		                      a->stride, (void*)(uint64)a->offset);
	}
#else
	uint32 wanted = 0;
	for(a = attribDescs; a != &attribDescs[numAttribs]; a++){
		assert(a->index < MAX_CACHED_ATTRIBS);
		uint32 bit = 1u << a->index;
		wanted |= bit;
		if((enabledAttribs & bit) == 0)
			glEnableVertexAttribArray(a->index);
		AttribDesc *c = &curAttribs[a->index];
		if(curAttribBuffers[a->index] != curArrayBuffer ||
		   c->type != a->type || c->normalized != a->normalized || c->size != a->size ||
		   c->stride != a->stride || c->offset != a->offset){
			glVertexAttribPointer(a->index, a->size, a->type, a->normalized,
			                      a->stride, (void*)(uint64)a->offset);
			*c = *a;
			curAttribBuffers[a->index] = curArrayBuffer;
		}
	}
	// arrays the new layout doesn't use get disabled here instead of after every draw
	uint32 unused = enabledAttribs & ~wanted;
	for(uint32 i = 0; unused; i++, unused >>= 1)
		if(unused & 1)
			glDisableVertexAttribArray(i);
	enabledAttribs = wanted;
#endif
}

void
disableAttribPointers(AttribDesc *attribDescs, int32 numAttribs)
{
#ifdef RW_GL_USE_VAOS
	AttribDesc *a;
	for(a = attribDescs; a != &attribDescs[numAttribs]; a++)
		glDisableVertexAttribArray(a->index);
#endif
	// otherwise left enabled, the next setAttribPointers disables what it doesn't use
}

void
setupVertexInput(InstanceDataHeader *header)
{
#ifdef RW_GL_USE_VAOS
	glBindVertexArray(header->vao);
#else
	bindElementBuffer(header->ibo);
	bindArrayBuffer(header->vbo);
	setAttribPointers(header->attribDesc, header->numAttribs);
#endif
	// deviation: without a normal stream the shader would read whatever the last enabled array left behind, d3d gives zero
	AttribDesc *a;
	for(a = header->attribDesc; a != &header->attribDesc[header->numAttribs]; a++)
		if(a->index == ATTRIB_NORMAL)
			return;
	glVertexAttrib4f(ATTRIB_NORMAL, 0.0f, 0.0f, 0.0f, 0.0f);
}

void
teardownVertexInput(InstanceDataHeader *header)
{
#ifndef RW_GL_USE_VAOS
	disableAttribPointers(header->attribDesc, header->numAttribs);
#endif
}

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

		if((vsBits & VSLIGHT_MASK) == 0){
			if(getAlphaTest())
				defaultShader->use();
			else
				defaultShader_noAT->use();
		}else{
			if(getAlphaTest())
				defaultShader_fullLight->use();
			else
				defaultShader_fullLight_noAT->use();
		}

		drawInst(header, inst);
		inst++;
	}
	teardownVertexInput(header);
}


}
}

#endif

