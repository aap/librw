#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <assert.h>

#include "../rwbase.h"
#include "../rwerror.h"
#include "../rwplg.h"
#include "../rwrender.h"
#include "../rwengine.h"
#include "../rwpipeline.h"
#include "../rwobjects.h"
#include "../rwanim.h"
#include "../rwplugins.h"

#include "rwvk.h"
#include "rwvkpipe.h"
#include "vkdevice.h"
#include "vkshader.h"
#include "vkstate.h"
#include "vkpipe.h"
#include "vkskin.h"
#include "vkmatfx.h"

namespace rw {
namespace vk {

#ifdef RW_VULKAN

// shader ids in gl3 order: [skinned][kind] -> { lit/AT, noAT, fullLight/AT, fullLight/noAT }
enum { FX_DEFAULT, FX_UV, FX_ENV, NUM_FX };
static const int fxShaders[2][NUM_FX][4] = {
	{
		{ SHADER_DEFAULT, SHADER_DEFAULT_NOAT, SHADER_DEFAULT_FULLLIGHT, SHADER_DEFAULT_FULLLIGHT_NOAT },
		{ SHADER_UV, SHADER_UV_NOAT, SHADER_UV_FULLLIGHT, SHADER_UV_FULLLIGHT_NOAT },
		{ SHADER_ENV, SHADER_ENV_NOAT, SHADER_ENV_FULLLIGHT, SHADER_ENV_FULLLIGHT_NOAT },
	},
	// gl3 has no skinned matfx shaders, these add the effects to skin.vert
	{
		{ SHADER_SKIN, SHADER_SKIN_NOAT, SHADER_SKIN_FULLLIGHT, SHADER_SKIN_FULLLIGHT_NOAT },
		{ SHADER_SKIN_UV, SHADER_SKIN_UV_NOAT, SHADER_SKIN_UV_FULLLIGHT, SHADER_SKIN_UV_FULLLIGHT_NOAT },
		{ SHADER_SKIN_ENV, SHADER_SKIN_ENV_NOAT, SHADER_SKIN_ENV_FULLLIGHT, SHADER_SKIN_ENV_FULLLIGHT_NOAT },
	}
};

static void
useShader(bool32 skinned, int fx, int32 vsBits)
{
	int i = ((vsBits & VSLIGHT_MASK) ? 2 : 0) + (getAlphaTest() ? 0 : 1);
	setCurrentShader(fxShaders[!!skinned][fx][i]);
	flushUniforms();
}

// as d3d9's ApplyAnimTextureMatrix: stage 0's D3DTTFF_COUNT2 transform of (u, v, 1),
// u' = right.x*u + up.x*v + pos.x and v' = right.y*u + up.y*v + pos.y
static void
uploadUVMatrix(Matrix *uv)
{
	RawMatrix texMat;
	texMat.right.set(uv->right.x, uv->right.y, 0.0f);
	texMat.rightw = 0.0f;
	texMat.up.set(uv->up.x, uv->up.y, 0.0f);
	texMat.upw = 0.0f;
	texMat.at.set(0.0f, 0.0f, 1.0f);
	texMat.atw = 0.0f;
	texMat.pos.set(uv->pos.x, uv->pos.y, 0.0f);
	texMat.posw = 1.0f;
	setUniform(U_TEXMATRIX0, &texMat);
}

// uv is the uv animation's base transform, nil for none
static void
matfxDefaultRender(InstanceDataHeader *header, InstanceData *inst, int32 vsBits, uint32 flags, bool32 skinned, Matrix *uv = nil)
{
	Material *m;
	m = inst->material;

	setMaterial(flags, m->color, m->surfaceProps);

	setTexture(0, m->texture);

	rw::SetRenderState(VERTEXALPHA, inst->vertexAlpha || m->color.alpha != 0xFF);

	// as d3d9, an identity transform is left off
	if(m->texture && uv && !(uv->flags & Matrix::IDENTITY)){
		uploadUVMatrix(uv);
		useShader(skinned, FX_UV, vsBits);
	}else
		useShader(skinned, FX_DEFAULT, vsBits);

	drawInst(header, inst);
}

static RawMatrix normal2texcoord = {
	{ 0.5f,  0.0f, 0.0f }, 0.0f,
	{ 0.0f, -0.5f, 0.0f }, 0.0f,
	{ 0.0f,  0.0f, 1.0f }, 0.0f,
	{ 0.5f,  0.5f, 0.0f }, 1.0f
};

void
uploadEnvMatrix(Frame *frame)
{
	Matrix invMat;
	bool32 flipU = MatFX::envMapFlipU;
	if(frame == nil){
		frame = engine->currentCamera->getFrame();
		// rw d3d9 view space is mirrored in x
		flipU = !flipU;
	}

	// not cached, the frame matrix may change between meshes
	RawMatrix envMtx, invMtx;
	Matrix::invert(&invMat, frame->getLTM());
	convMatrix(&invMtx, &invMat);
	invMtx.pos.set(0.0f, 0.0f, 0.0f);
	float uscale = fabs(normal2texcoord.right.x);
	normal2texcoord.right.x = flipU ? -uscale : uscale;
	RawMatrix::mult(&envMtx, &invMtx, &normal2texcoord);
	setUniform(U_TEXMATRIX, &envMtx);
}

static void
matfxEnvRender(InstanceDataHeader *header, InstanceData *inst, int32 vsBits, uint32 flags, bool32 skinned, MatFX::Env *env)
{
	Material *m;
	m = inst->material;

	if(env->tex == nil || env->coefficient == 0.0f){
		matfxDefaultRender(header, inst, vsBits, flags, skinned);
		return;
	}

	setTexture(0, m->texture);
	setTexture(1, env->tex);
	uploadEnvMatrix(env->frame);

	setMaterial(flags, m->color, m->surfaceProps);

	float fxparams[4];
	fxparams[0] = env->coefficient;
	fxparams[1] = env->fbAlpha ? 0.0f : 1.0f;
	fxparams[2] = fxparams[3] = 0.0f;

	setUniform(U_FXPARAMS, fxparams);
	static float zero[4];
	static float one[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
	// clamps the vertex color, gives both PC and PS2 style matfx
	if(MatFX::envMapApplyLight)
		setUniform(U_COLORCLAMP, zero);
	else
		setUniform(U_COLORCLAMP, one);
	RGBAf envcol[4];
	if(MatFX::envMapUseMatColor)
		convColor(envcol, &m->color);
	else
		convColor(envcol, &MatFX::envMapColor);
	setUniform(U_ENVCOLOR, envcol);

	rw::SetRenderState(VERTEXALPHA, 1);
	int32 savedSrcBlend = rw::GetRenderState(SRCBLEND);
	rw::SetRenderState(SRCBLEND, BLENDONE);

	useShader(skinned, FX_ENV, vsBits);

	drawInst(header, inst);

	rw::SetRenderState(SRCBLEND, savedSrcBlend);
}

static void
matfxRender(Atomic *atomic, InstanceDataHeader *header, bool32 skinned)
{
	uint32 flags = atomic->geometry->flags;
	setWorldMatrix(atomic->getFrame()->getLTM());
	int32 vsBits = lightingCB(atomic);

	setupVertexInput(header);

	if(skinned)
		uploadSkinMatrices(atomic);

	InstanceData *inst = header->inst;
	int32 n = header->numMeshes;

	while(n--){
		MatFX *matfx = MatFX::get(inst->material);

		if(matfx == nil)
			matfxDefaultRender(header, inst, vsBits, flags, skinned);
		else switch(matfx->type){
		case MatFX::ENVMAP:
			matfxEnvRender(header, inst, vsBits, flags, skinned, &matfx->fx[0].env);
			break;
		case MatFX::UVTRANSFORM:
		// deviation: no dual pass, a dual uv transform's base transform goes to stage 0 (as d3d9's dual pass does)
		case MatFX::DUALUVTRANSFORM:
			matfxDefaultRender(header, inst, vsBits, flags, skinned, matfx->fx[0].uvtransform.baseTransform);
			break;
		default:
			matfxDefaultRender(header, inst, vsBits, flags, skinned);
			break;
		}
		inst++;
	}
	teardownVertexInput(header);
}

void
matfxRenderCB(Atomic *atomic, InstanceDataHeader *header)
{
	matfxRender(atomic, header, false);
}

void
matfxSkinRenderCB(Atomic *atomic, InstanceDataHeader *header)
{
	matfxRender(atomic, header, true);
}

ObjPipeline*
makeMatFXPipeline(void)
{
	ObjPipeline *pipe = ObjPipeline::create();
	pipe->instanceCB = defaultInstanceCB;
	pipe->uninstanceCB = defaultUninstanceCB;
	pipe->renderCB = matfxRenderCB;
	pipe->pluginID = ID_MATFX;
	pipe->pluginData = 0;
	return pipe;
}

static void*
matfxOpen(void *o, int32, int32)
{
	// shader modules and pipelines are owned by vkshader/vkstate, nothing to compile here
	matFXGlobals.pipelines[PLATFORM_VULKAN] = makeMatFXPipeline();
	return o;
}

static void*
matfxClose(void *o, int32, int32)
{
	((ObjPipeline*)matFXGlobals.pipelines[PLATFORM_VULKAN])->destroy();
	matFXGlobals.pipelines[PLATFORM_VULKAN] = nil;
	return o;
}

void
initMatFX(void)
{

	Driver::registerPlugin(PLATFORM_VULKAN, 0, ID_MATFX,
	                       matfxOpen, matfxClose);
}

#else

void initMatFX(void) { }

#endif

}
}
