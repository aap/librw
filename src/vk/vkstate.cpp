#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <assert.h>
#include <thread>
#include <atomic>
#include <system_error>
#ifdef _WIN32
#include <windows.h>
#endif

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
#include "vkraster.h"
#include "vkshader.h"
#include "vkstate.h"
#include "vktarget.h"

#define PLUGIN_ID 0

namespace rw {
namespace vk {

int32   alphaFunc;
float32 alphaRef;

#define PIPELINE_CACHE_FILE "vkpipeline.cache"
#define PIPELINE_CACHE_TMP "vkpipeline.cache.tmp"
#define PIPELINE_KEYS_FILE "vkpipeline.keys"
#define PIPELINE_KEYS_TMP "vkpipeline.keys.tmp"
#define PIPELINE_KEYS_MAGIC 0x53504B56	// "VKPS"
#define PIPELINE_KEYS_VERSION 3
#define PIPELINE_SAVE_FRAMES 600	// save a changed cache at most this often
#define UNIFORM_RING_SIZE (16*1024*1024)	// initial size per frame, grows
#define SETS_PER_POOL 4096
#define PIPELINE_MAP_SIZE 8192	// 4096 pipelines before it grows

VkPipelineLayout pipelineLayout;
uint32 recordSerial = 1;
static VkDescriptorSetLayout uniformSetLayout, textureSetLayout;
static VkPipelineCache pipelineCache;

static UniformState uniformState;
static UniformScene uniformScene;
static UniformObject uniformObject;
static UniformObject lastObject;	// as last written to the ring
static UniformPush uniformPush;
static UniformUser uniformUser;

static bool32 stateDirty = 1;
static bool32 sceneDirty = 1;
static bool32 objectDirty = 1;
static bool32 lastObjectValid;
static bool32 pushDirty = 1;
static bool32 userDirty = 1;

// members of the User block, ids NUM_UNIFORMS+i
struct UserUniform
{
	char name[32];
	UniformType type;
	int32 num;
	uint32 offset;
	uint32 size;
};
#define MAX_USER_UNIFORMS 32
static UserUniform userUniforms[MAX_USER_UNIFORMS];
static int32 numUserUniforms;
static uint32 userUniformSize;

/*
 * uniform ring buffers, one per frame
 * a full ring is replaced by a bigger one, the old one dies with the frame
 */

struct UniformRing {
	VkBuffer buf;
	VmaAllocation alloc;
	uint8 *data;
	uint32 size;
	VkDescriptorPool pool;	// holds just the set
	VkDescriptorSet set;
};
static UniformRing rings[VK_MAX_FRAMES];
static uint32 ringAlign;
static uint32 ringPos;
static uint32 ringHighWater;	// of the last frame
static uint32 dynOffsets[NUM_UNIFORM_BINDINGS];

/*
 * texture descriptor sets, cached per (view, sampler) of both stages
 * dropped when a raster's image is replaced or destroyed, the set is
 * reused once the frames that may use it have finished
 */

struct TexSetEntry {
	Raster *rasters[NUM_TEXTURE_BINDINGS];
	VkImageView views[NUM_TEXTURE_BINDINGS];
	VkSampler samplers[NUM_TEXTURE_BINDINGS];
	VkDescriptorSet set;
	int32 next;	// in bucket or free entry list
};
static TexSetEntry *texSets;
static int32 numTexSets, maxTexSets;
static int32 freeTexSetEntry = -1;
static int32 *texSetBuckets;
static uint32 numTexSetBuckets;	// power of two
// bumped when all sets go away, invalidates the sets cached in rasters
static uint32 texSetEpoch = 1;
// how many entries reference rasters with this hash, to skip the scan on eviction
#define RASTER_COUNT_SIZE 4096
static uint16 rasterCounts[RASTER_COUNT_SIZE];
static VkDescriptorPool *texPools;
static int32 numTexPools;
static int32 texPoolUsed;	// sets allocated from the last pool
static VkDescriptorPool spareTexPool;	// made in beginFrameState before the last one runs out
static VkDescriptorSet *freeSets;	// dropped sets that are safe to rewrite
static int32 numFreeSets, maxFreeSets;
static VkDescriptorSet boundTexSet;
static bool32 texCheckDirty = 1;

struct RwRasterStateCache {
	Raster *raster;
	Texture::Addressing addressingU;
	Texture::Addressing addressingV;
	Texture::FilterMode filter;
	int32 maxAniso;
};

// cached RW render states
struct RwStateCache {
	bool32 vertexAlpha;
	uint32 alphaTestEnable;
	uint32 alphaFunc;
	bool32 textureAlpha;
	bool32 blendEnable;
	uint32 srcblend, destblend;
	uint32 zwrite;
	uint32 ztest;
	uint32 cullmode;
	uint32 stencilenable;
	uint32 stencilpass;
	uint32 stencilfail;
	uint32 stencilzfail;
	uint32 stencilfunc;
	uint32 stencilref;
	uint32 stencilmask;
	uint32 stencilwritemask;
	uint32 fogEnable;
	float32 fogStart;
	float32 fogEnd;

	// emulation of PS2 GS
	bool32 gsalpha;
	uint32 gsalpharef;

	RwRasterStateCache texstage[MAXNUMSTAGES];
};
static RwStateCache rwStateCache;

// vulkan state that is dynamic, set on the command buffer
struct VkDynState {
	VkCullModeFlags cullMode;
	VkFrontFace frontFace;
	VkBool32 depthTest;
	VkBool32 depthWrite;
	VkCompareOp depthCompare;
	VkBool32 stencilTest;
	VkStencilOp stencilFail, stencilPass, stencilZFail;
	VkCompareOp stencilCompare;
	uint32 stencilRef, stencilMask, stencilWriteMask;
	VkPrimitiveTopology topology;
};
static VkDynState curDynState, oldDynState;

// state that goes into the pipeline key
struct PipelineKey {
	uint64 layoutHash;
	int32 shader;
	uint32 blend;	// enable | src<<1 | dst<<5
	VkFormat colorFormat;
	VkFormat depthFormat;
	uint32 topologyClass;
	uint32 samples;
};

static VkFormat curColorFormat, curDepthFormat;
static uint32 curSamples;

// current vertex layout
#define MAX_VTX_BINDINGS 5
// shaders read all of pos..tex1, attributes a layout doesn't have come from a stride 0 buffer of zeroes
#define ZERO_BINDING 7
#define NUM_SHADER_INPUTS 7
#define MAX_VTX_ATTRIBS 16
static VkBuffer zeroBuffer;
static VmaAllocation zeroAlloc;
static VkVertexInputBindingDescription curBindings[MAX_VTX_BINDINGS];
static VkVertexInputAttributeDescription curAttribs[MAX_VTX_ATTRIBS];
static int curNumBindings, curNumAttribs;
static uint64 curLayoutHash;
static bool32 vertexInputDirty;	// for vkCmdSetVertexInputEXT

// a pipeline as it goes into the keys file, with the layout unless it's dynamic
struct PipelineRecord {
	PipelineKey key;	// shader is set from shaderHash when read
	uint64 shaderHash;
	int32 numBindings;
	int32 numAttribs;
	VkVertexInputBindingDescription bindings[MAX_VTX_BINDINGS];
	VkVertexInputAttributeDescription attribs[MAX_VTX_ATTRIBS];
};

struct PipelineKeysHeader {
	uint32 magic;
	uint32 version;
	uint32 vendorID;
	uint32 deviceID;
	uint32 vertexInputDynamic;
	uint32 recordSize;
};
static FILE *keysFile;	// new pipelines are appended
// records of application shaders that aren't created yet
static PipelineRecord *pendingRecs;
static int32 numPendingRecs;
static bool32 cacheDirty;
static uint32 framesSinceSave;

// what is bound on the current command buffer
static VkCommandBuffer lastCmd;
static VkPipeline boundPipeline;
static bool32 uniformSetDirty;
static bool32 textureSetDirty;
static void dropTexSets(Raster *raster);

static VkImage whiteImage;
static VmaAllocation whiteAlloc;
static VkImageView whiteView;

static float maxAnisotropy;

static VkBlendFactor blendMap[] = {
	VK_BLEND_FACTOR_ZERO,	// actually invalid
	VK_BLEND_FACTOR_ZERO,
	VK_BLEND_FACTOR_ONE,
	VK_BLEND_FACTOR_SRC_COLOR,
	VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR,
	VK_BLEND_FACTOR_SRC_ALPHA,
	VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
	VK_BLEND_FACTOR_DST_ALPHA,
	VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA,
	VK_BLEND_FACTOR_DST_COLOR,
	VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR,
	VK_BLEND_FACTOR_SRC_ALPHA_SATURATE,
};

static VkStencilOp stencilOpMap[] = {
	VK_STENCIL_OP_KEEP,	// actually invalid
	VK_STENCIL_OP_KEEP,
	VK_STENCIL_OP_ZERO,
	VK_STENCIL_OP_REPLACE,
	VK_STENCIL_OP_INCREMENT_AND_CLAMP,
	VK_STENCIL_OP_DECREMENT_AND_CLAMP,
	VK_STENCIL_OP_INVERT,
	VK_STENCIL_OP_INCREMENT_AND_WRAP,
	VK_STENCIL_OP_DECREMENT_AND_WRAP
};

static VkCompareOp stencilFuncMap[] = {
	VK_COMPARE_OP_NEVER,	// actually invalid
	VK_COMPARE_OP_NEVER,
	VK_COMPARE_OP_LESS,
	VK_COMPARE_OP_EQUAL,
	VK_COMPARE_OP_LESS_OR_EQUAL,
	VK_COMPARE_OP_GREATER,
	VK_COMPARE_OP_NOT_EQUAL,
	VK_COMPARE_OP_GREATER_OR_EQUAL,
	VK_COMPARE_OP_ALWAYS
};

/*
 * pipeline hash map, open addressing
 */

struct PipelineEntry {
	PipelineKey key;
	VkPipeline pipeline;
};
static PipelineEntry *pipelineMap;
static uint32 pipelineMapSize;	// power of two
static uint32 numPipelines;

static uint64
fnv1a(const void *data, size_t size, uint64 h = 0xcbf29ce484222325ULL)
{
	const uint8 *p = (const uint8*)data;
	while(size--){
		h ^= *p++;
		h *= 0x100000001b3ULL;
	}
	return h;
}

static PipelineEntry*
findPipelineEntry(const PipelineKey *key)
{
	uint32 i = (uint32)fnv1a(key, sizeof(*key)) & (pipelineMapSize-1);
	for(;;){
		PipelineEntry *e = &pipelineMap[i];
		if(e->pipeline == VK_NULL_HANDLE || memcmp(&e->key, key, sizeof(*key)) == 0)
			return e;
		i = (i+1) & (pipelineMapSize-1);
	}
}

static void
growPipelineMap(void)
{
	PipelineEntry *old = pipelineMap;
	uint32 oldSize = pipelineMapSize;
	pipelineMapSize = oldSize ? oldSize*2 : 256;
	pipelineMap = rwNewT(PipelineEntry, pipelineMapSize, MEMDUR_EVENT | ID_DRIVER);
	memset(pipelineMap, 0, pipelineMapSize*sizeof(PipelineEntry));
	for(uint32 i = 0; i < oldSize; i++)
		if(old[i].pipeline != VK_NULL_HANDLE)
			*findPipelineEntry(&old[i].key) = old[i];
	rwFree(old);
}

/*
 * pipeline creation
 */

static VkResult
createPipeline(const PipelineRecord *rec, VkPipelineCreateFlags flags, VkPipeline *pipeline)
{
	const PipelineKey *key = &rec->key;
	VkShaderModule vs, fs;
	if(!getShaderModules(key->shader, &vs, &fs))
		return VK_ERROR_INITIALIZATION_FAILED;

	VkPipelineShaderStageCreateInfo stages[2] = {};
	stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
	stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
	stages[0].module = vs;
	stages[0].pName = "main";
	stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
	stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
	stages[1].module = fs;
	stages[1].pName = "main";

	VkPipelineVertexInputStateCreateInfo vertexInput = {};
	vertexInput.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
	vertexInput.vertexBindingDescriptionCount = rec->numBindings;
	vertexInput.pVertexBindingDescriptions = rec->bindings;
	vertexInput.vertexAttributeDescriptionCount = rec->numAttribs;
	vertexInput.pVertexAttributeDescriptions = rec->attribs;

	// topology itself is dynamic, only the class matters
	static VkPrimitiveTopology classTopology[] = {
		VK_PRIMITIVE_TOPOLOGY_POINT_LIST,
		VK_PRIMITIVE_TOPOLOGY_LINE_LIST,
		VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST
	};
	VkPipelineInputAssemblyStateCreateInfo inputAssembly = {};
	inputAssembly.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
	inputAssembly.topology = classTopology[key->topologyClass];

	VkPipelineViewportStateCreateInfo viewport = {};
	viewport.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
	viewport.viewportCount = 1;
	viewport.scissorCount = 1;

	VkPipelineRasterizationStateCreateInfo raster = {};
	raster.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
	raster.polygonMode = VK_POLYGON_MODE_FILL;
	raster.lineWidth = 1.0f;

	VkPipelineMultisampleStateCreateInfo multisample = {};
	multisample.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
	multisample.rasterizationSamples = (VkSampleCountFlagBits)key->samples;

	VkPipelineDepthStencilStateCreateInfo depthStencil = {};
	depthStencil.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;

	VkPipelineColorBlendAttachmentState blendAttach = {};
	blendAttach.blendEnable = key->blend & 1;
	blendAttach.srcColorBlendFactor = blendMap[(key->blend>>1) & 0xF];
	blendAttach.dstColorBlendFactor = blendMap[(key->blend>>5) & 0xF];
	blendAttach.colorBlendOp = VK_BLEND_OP_ADD;
	blendAttach.srcAlphaBlendFactor = blendAttach.srcColorBlendFactor;
	blendAttach.dstAlphaBlendFactor = blendAttach.dstColorBlendFactor;
	blendAttach.alphaBlendOp = VK_BLEND_OP_ADD;
	blendAttach.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
		VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;

	VkPipelineColorBlendStateCreateInfo blend = {};
	blend.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
	blend.attachmentCount = key->colorFormat != VK_FORMAT_UNDEFINED ? 1 : 0;
	blend.pAttachments = &blendAttach;

	static VkDynamicState dynStates[] = {
		VK_DYNAMIC_STATE_VIEWPORT,
		VK_DYNAMIC_STATE_SCISSOR,
		VK_DYNAMIC_STATE_CULL_MODE,
		VK_DYNAMIC_STATE_FRONT_FACE,
		VK_DYNAMIC_STATE_PRIMITIVE_TOPOLOGY,
		VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE,
		VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE,
		VK_DYNAMIC_STATE_DEPTH_COMPARE_OP,
		VK_DYNAMIC_STATE_STENCIL_TEST_ENABLE,
		VK_DYNAMIC_STATE_STENCIL_OP,
		VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK,
		VK_DYNAMIC_STATE_STENCIL_WRITE_MASK,
		VK_DYNAMIC_STATE_STENCIL_REFERENCE,
		VK_DYNAMIC_STATE_VERTEX_INPUT_EXT,	// must stay last
	};
	VkPipelineDynamicStateCreateInfo dynamic = {};
	dynamic.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
	dynamic.dynamicStateCount = nelem(dynStates);
	if(!vkGlobals.vertexInputDynamic)
		dynamic.dynamicStateCount--;
	dynamic.pDynamicStates = dynStates;

	VkPipelineRenderingCreateInfo rendering = {};
	rendering.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO;
	rendering.colorAttachmentCount = blend.attachmentCount;
	rendering.pColorAttachmentFormats = &key->colorFormat;
	rendering.depthAttachmentFormat = key->depthFormat;
	if(hasStencil(key->depthFormat))
		rendering.stencilAttachmentFormat = key->depthFormat;

	VkGraphicsPipelineCreateInfo info = {};
	info.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
	info.pNext = &rendering;
	info.flags = flags;
	info.stageCount = 2;
	info.pStages = stages;
	info.pVertexInputState = vkGlobals.vertexInputDynamic ? nil : &vertexInput;
	info.pInputAssemblyState = &inputAssembly;
	info.pViewportState = &viewport;
	info.pRasterizationState = &raster;
	info.pMultisampleState = &multisample;
	info.pDepthStencilState = &depthStencil;
	info.pColorBlendState = &blend;
	info.pDynamicState = &dynamic;
	info.layout = pipelineLayout;

	*pipeline = VK_NULL_HANDLE;
	return vkCreateGraphicsPipelines(vkGlobals.device, pipelineCache, 1, &info, nil, pipeline);
}

static VkPipeline
getPipeline(const PipelineKey *key)
{
	if((numPipelines+1)*2 > pipelineMapSize)
		growPipelineMap();
	PipelineEntry *e = findPipelineEntry(key);
	if(e->pipeline == VK_NULL_HANDLE){
		static PipelineRecord rec;	// pad stays zero for the keys file
		rec.key = *key;
		rec.shaderHash = getShaderHash(key->shader);
		rec.numBindings = 0;
		rec.numAttribs = 0;
		if(!vkGlobals.vertexInputDynamic){
			rec.numBindings = curNumBindings;
			rec.numAttribs = curNumAttribs;
			memcpy(rec.bindings, curBindings, curNumBindings*sizeof(*curBindings));
			memcpy(rec.attribs, curAttribs, curNumAttribs*sizeof(*curAttribs));
		}
		VkPipeline p;
		if(createPipeline(&rec, 0, &p) != VK_SUCCESS){
			RWERROR((ERR_GENERAL, "vkCreateGraphicsPipelines failed"));
			return VK_NULL_HANDLE;
		}
		e->key = *key;
		e->pipeline = p;
		numPipelines++;
		cacheDirty = 1;
		if(keysFile){
			fwrite(&rec, sizeof(rec), 1, keysFile);
			fflush(keysFile);
		}
	}
	return e->pipeline;
}

static void
destroyPipelines(void)
{
	for(uint32 i = 0; i < pipelineMapSize; i++)
		if(pipelineMap[i].pipeline != VK_NULL_HANDLE)
			vkDestroyPipeline(vkGlobals.device, pipelineMap[i].pipeline, nil);
	rwFree(pipelineMap);
	pipelineMap = nil;
	pipelineMapSize = 0;
	numPipelines = 0;
}

/*
 * warm-up from the keys of earlier runs
 * pipelines the cache has are made right away, the rest compile on all cores
 */

// rename that replaces an existing file, windows' rename doesn't
static bool32
replaceFile(const char *from, const char *to)
{
#ifdef _WIN32
	wchar_t wfrom[MAX_PATH], wto[MAX_PATH];
	if(MultiByteToWideChar(CP_UTF8, 0, from, -1, wfrom, MAX_PATH) == 0 ||
	   MultiByteToWideChar(CP_UTF8, 0, to, -1, wto, MAX_PATH) == 0)
		return 0;
	return MoveFileExW(wfrom, wto, MOVEFILE_REPLACE_EXISTING) != 0;
#else
	return rename(from, to) == 0;
#endif
}

static bool32
validRecord(const PipelineRecord *rec)
{
	const PipelineKey *k = &rec->key;
	if(!isShaderValid(k->shader) || k->topologyClass > 2 ||
	   ((k->blend>>1) & 0xF) >= nelem(blendMap) || ((k->blend>>5) & 0xF) >= nelem(blendMap))
		return 0;
	if(vkGlobals.vertexInputDynamic)
		return rec->numBindings == 0 && rec->numAttribs == 0 && k->layoutHash == 0;
	if(rec->numBindings <= 0 || rec->numBindings > MAX_VTX_BINDINGS ||
	   rec->numAttribs <= 0 || rec->numAttribs > MAX_VTX_ATTRIBS)
		return 0;
	for(int32 i = 0; i < rec->numBindings; i++)
		if(rec->bindings[i].binding > ZERO_BINDING)
			return 0;
	for(int32 i = 0; i < rec->numAttribs; i++)
		if(rec->attribs[i].binding > ZERO_BINDING || rec->attribs[i].location >= MAX_VTX_ATTRIBS)
			return 0;
	return 1;
}

static void
compileRecords(PipelineRecord *recs, VkPipeline *pipelines, int32 *todo, int32 numTodo)
{
	std::atomic<int32> next(0);
	auto work = [&](){
		int32 i;
		while((i = next++) < numTodo)
			if(createPipeline(&recs[todo[i]], 0, &pipelines[todo[i]]) != VK_SUCCESS)
				pipelines[todo[i]] = VK_NULL_HANDLE;
	};
	int32 numThreads = (int32)std::thread::hardware_concurrency();
	if(numThreads > numTodo) numThreads = numTodo;
	if(numThreads < 1) numThreads = 1;
	std::thread *threads = new std::thread[numThreads-1];
	int32 numStarted = 0;
	// what doesn't get a thread is done by this one
	try{
		for(; numStarted < numThreads-1; numStarted++)
			threads[numStarted] = std::thread(work);
	}catch(const std::system_error &){
	}
	work();
	for(int32 i = 0; i < numStarted; i++)
		threads[i].join();
	delete[] threads;
}

// writeKeys is false for records that are already in the keys file
static void
warmUpPipelines(PipelineRecord *recs, int32 numRecs, bool32 writeKeys)
{
	VkPipeline *pipelines = rwNewT(VkPipeline, numRecs, MEMDUR_FUNCTION | ID_DRIVER);
	int32 *todo = rwNewT(int32, numRecs, MEMDUR_FUNCTION | ID_DRIVER);
	int32 numTodo = 0;
	for(int32 i = 0; i < numRecs; i++){
		pipelines[i] = VK_NULL_HANDLE;
		if(validRecord(&recs[i]))
			todo[numTodo++] = i;
	}
	// cache hits first, they don't need the threads
	int32 numMisses = 0;
	for(int32 i = 0; i < numTodo; i++){
		int32 r = todo[i];
		VkResult res = createPipeline(&recs[r], VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT, &pipelines[r]);
		if(res != VK_SUCCESS){
			pipelines[r] = VK_NULL_HANDLE;
			todo[numMisses++] = r;
		}
	}
	if(numMisses > 0){
		compileRecords(recs, pipelines, todo, numMisses);
		cacheDirty = 1;
	}
	for(int32 i = 0; i < numRecs; i++){
		if(pipelines[i] == VK_NULL_HANDLE)
			continue;
		if((numPipelines+1)*2 > pipelineMapSize)
			growPipelineMap();
		PipelineEntry *e = findPipelineEntry(&recs[i].key);
		if(e->pipeline != VK_NULL_HANDLE){
			// duplicate record
			vkDestroyPipeline(vkGlobals.device, pipelines[i], nil);
			continue;
		}
		e->key = recs[i].key;
		e->pipeline = pipelines[i];
		numPipelines++;
		if(keysFile && writeKeys)
			fwrite(&recs[i], sizeof(PipelineRecord), 1, keysFile);
	}
	rwFree(todo);
	rwFree(pipelines);
}

static void
openPipelineKeys(void)
{
	PipelineKeysHeader want = {};
	want.magic = PIPELINE_KEYS_MAGIC;
	want.version = PIPELINE_KEYS_VERSION;
	want.vendorID = vkGlobals.props.vendorID;
	want.deviceID = vkGlobals.props.deviceID;
	want.vertexInputDynamic = !!vkGlobals.vertexInputDynamic;
	want.recordSize = sizeof(PipelineRecord);

	PipelineRecord *recs = nil;
	int32 numRecs = 0;
	FILE *f = fopen(PIPELINE_KEYS_FILE, "rb");
	if(f){
		PipelineKeysHeader head;
		if(fread(&head, sizeof(head), 1, f) == 1 && memcmp(&head, &want, sizeof(head)) == 0){
			fseek(f, 0, SEEK_END);
			long len = ftell(f) - (long)sizeof(head);
			fseek(f, sizeof(head), SEEK_SET);
			int32 n = (int32)(len / (long)sizeof(PipelineRecord));
			if(n > 0){
				recs = rwNewT(PipelineRecord, n, MEMDUR_FUNCTION | ID_DRIVER);
				numRecs = (int32)fread(recs, sizeof(PipelineRecord), n, f);
			}
		}
		fclose(f);
	}
	// rewritten with what was made: drops other devices' records, duplicates and torn writes
	keysFile = fopen(PIPELINE_KEYS_TMP, "wb");
	if(keysFile)
		fwrite(&want, sizeof(want), 1, keysFile);
	// built-in shaders are made now, the application's when it creates them
	int32 numBuiltin = 0;
	for(int32 i = 0; i < numRecs; i++){
		if(recs[i].shaderHash < NUM_SHADERS){
			recs[i].key.shader = (int32)recs[i].shaderHash;
			recs[numBuiltin++] = recs[i];
		}else if(recs[i].shaderHash & 1ULL<<63){
			if(pendingRecs == nil)
				pendingRecs = rwNewT(PipelineRecord, numRecs, MEMDUR_EVENT | ID_DRIVER);
			pendingRecs[numPendingRecs] = recs[i];
			// kept in the file even when the shader doesn't come this run
			if(keysFile)
				fwrite(&pendingRecs[numPendingRecs], sizeof(PipelineRecord), 1, keysFile);
			numPendingRecs++;
		}
	}
	if(numBuiltin > 0)
		warmUpPipelines(recs, numBuiltin, 1);
	rwFree(recs);
	if(keysFile == nil)
		return;
	// a crash before this leaves the old file intact, new pipelines are appended after
	bool32 ok = fclose(keysFile) == 0;
	keysFile = nil;
	if(ok && replaceFile(PIPELINE_KEYS_TMP, PIPELINE_KEYS_FILE))
		keysFile = fopen(PIPELINE_KEYS_FILE, "ab");
	else
		remove(PIPELINE_KEYS_TMP);
}

void
warmUpShader(int shader, uint64 hash)
{
	int32 n = 0;
	for(int32 i = 0; i < numPendingRecs; i++)
		if(pendingRecs[i].shaderHash == hash)
			n++;
	if(n == 0)
		return;
	PipelineRecord *recs = rwNewT(PipelineRecord, n, MEMDUR_FUNCTION | ID_DRIVER);
	int32 j = 0, k = 0;
	for(int32 i = 0; i < numPendingRecs; i++)
		if(pendingRecs[i].shaderHash == hash){
			recs[j] = pendingRecs[i];
			recs[j++].key.shader = shader;
		}else
			pendingRecs[k++] = pendingRecs[i];
	numPendingRecs = k;
	warmUpPipelines(recs, n, 0);
	rwFree(recs);
}

/*
 * pipeline cache on disk
 */

static void
loadPipelineCache(void)
{
	void *data = nil;
	size_t size = 0;
	FILE *f = fopen(PIPELINE_CACHE_FILE, "rb");
	if(f){
		fseek(f, 0, SEEK_END);
		long len = ftell(f);
		fseek(f, 0, SEEK_SET);
		if(len > 0){
			data = rwMalloc(len, MEMDUR_FUNCTION | ID_DRIVER);
			size = fread(data, 1, len, f);
		}
		fclose(f);
	}
	// drivers should check this too, not all do
	VkPipelineCacheHeaderVersionOne *head = (VkPipelineCacheHeaderVersionOne*)data;
	if(size < sizeof(*head) || head->headerSize < sizeof(*head) ||
	   head->headerVersion != VK_PIPELINE_CACHE_HEADER_VERSION_ONE ||
	   head->vendorID != vkGlobals.props.vendorID || head->deviceID != vkGlobals.props.deviceID ||
	   memcmp(head->pipelineCacheUUID, vkGlobals.props.pipelineCacheUUID, VK_UUID_SIZE) != 0)
		size = 0;
	VkPipelineCacheCreateInfo info = {};
	info.sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO;
	info.initialDataSize = size;
	info.pInitialData = data;
	if(vkCreatePipelineCache(vkGlobals.device, &info, nil, &pipelineCache) != VK_SUCCESS){
		info.initialDataSize = 0;
		info.pInitialData = nil;
		vkCreatePipelineCache(vkGlobals.device, &info, nil, &pipelineCache);
	}
	rwFree(data);
}

static void
savePipelineCache(void)
{
	size_t size = 0;
	if(pipelineCache == VK_NULL_HANDLE ||
	   vkGetPipelineCacheData(vkGlobals.device, pipelineCache, &size, nil) != VK_SUCCESS || size == 0)
		return;
	void *data = rwMalloc(size, MEMDUR_FUNCTION | ID_DRIVER);
	if(vkGetPipelineCacheData(vkGlobals.device, pipelineCache, &size, data) == VK_SUCCESS){
		// a crash while writing leaves the old file intact
		FILE *f = fopen(PIPELINE_CACHE_TMP, "wb");
		if(f){
			bool32 ok = fwrite(data, 1, size, f) == size;
			ok = fclose(f) == 0 && ok;
			ok = ok && replaceFile(PIPELINE_CACHE_TMP, PIPELINE_CACHE_FILE);
			if(!ok)
				remove(PIPELINE_CACHE_TMP);
		}
	}
	rwFree(data);
	cacheDirty = 0;
	framesSinceSave = 0;
}

/*
 * sampler cache
 */

struct SamplerEntry {
	uint32 key;
	VkSampler sampler;
};
static SamplerEntry *samplers;
static int32 numSamplers, maxSamplers;

static VkSamplerAddressMode addressConvMap[] = {
	VK_SAMPLER_ADDRESS_MODE_REPEAT,	// actually invalid
	VK_SAMPLER_ADDRESS_MODE_REPEAT,
	VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT,
	VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
	VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER
};

VkSampler
getSampler(int32 filter, int32 addressU, int32 addressV, int32 maxAniso, bool32 mipmaps)
{
	if(filter < Texture::NEAREST || filter > Texture::LINEARMIPLINEAR) filter = Texture::NEAREST;
	if(addressU < Texture::WRAP || addressU > Texture::BORDER) addressU = Texture::WRAP;
	if(addressV < Texture::WRAP || addressV > Texture::BORDER) addressV = Texture::WRAP;
	if(maxAniso < 1) maxAniso = 1;
	if(maxAniso > (int32)maxAnisotropy) maxAniso = (int32)maxAnisotropy;
	if(maxAniso > 255) maxAniso = 255;
	uint32 key = filter | addressU<<4 | addressV<<8 | maxAniso<<12 | (mipmaps ? 1 : 0)<<20;

	for(int32 i = 0; i < numSamplers; i++)
		if(samplers[i].key == key)
			return samplers[i].sampler;

	VkSamplerCreateInfo info = {};
	info.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
	// odd filters are nearest, even ones linear: NEAREST LINEAR MIPNEAREST MIPLINEAR LINEARMIPNEAREST LINEARMIPLINEAR
	info.magFilter = (filter & 1) ? VK_FILTER_NEAREST : VK_FILTER_LINEAR;
	info.minFilter = info.magFilter;
	info.mipmapMode = filter >= Texture::LINEARMIPNEAREST ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
	info.addressModeU = addressConvMap[addressU];
	info.addressModeV = addressConvMap[addressV];
	info.addressModeW = VK_SAMPLER_ADDRESS_MODE_REPEAT;
	info.anisotropyEnable = maxAniso > 1;
	info.maxAnisotropy = (float)maxAniso;
	info.minLod = 0.0f;
	// like GL without a mipmap filter: only the base level
	info.maxLod = (mipmaps && filter >= Texture::MIPNEAREST) ? VK_LOD_CLAMP_NONE : 0.25f;
	info.borderColor = VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;

	VkSampler sampler = VK_NULL_HANDLE;
	vkCreateSampler(vkGlobals.device, &info, nil, &sampler);
	// cached texture sets use it, so it has to live until shutdown
	if(numSamplers >= maxSamplers){
		maxSamplers = maxSamplers ? maxSamplers*2 : 64;
		samplers = rwResizeT(SamplerEntry, samplers, maxSamplers, MEMDUR_EVENT | ID_DRIVER);
	}
	samplers[numSamplers].key = key;
	samplers[numSamplers].sampler = sampler;
	numSamplers++;
	return sampler;
}

/*
 * render states
 */

void
setAlphaBlend(bool32 enable)
{
	rwStateCache.blendEnable = enable;
}

bool32
getAlphaBlend(void)
{
	return rwStateCache.blendEnable;
}

bool32 getAlphaTest(void) { return rwStateCache.alphaTestEnable; }

static void
updateDepthState(void)
{
	if(rwStateCache.zwrite && !rwStateCache.ztest){
		// have to switch on ztest so writing can work
		curDynState.depthTest = VK_TRUE;
		curDynState.depthCompare = VK_COMPARE_OP_ALWAYS;
	}else{
		curDynState.depthTest = rwStateCache.ztest ? VK_TRUE : VK_FALSE;
		curDynState.depthCompare = VK_COMPARE_OP_LESS_OR_EQUAL;
	}
	curDynState.depthWrite = rwStateCache.zwrite ? VK_TRUE : VK_FALSE;
}

static void
setDepthTest(bool32 enable)
{
	enable = enable ? 1 : 0;
	if(rwStateCache.ztest != enable){
		rwStateCache.ztest = enable;
		updateDepthState();
	}
}

static void
setDepthWrite(bool32 enable)
{
	enable = enable ? 1 : 0;
	if(rwStateCache.zwrite != enable){
		rwStateCache.zwrite = enable;
		updateDepthState();
	}
}

static void
updateAlphaFunc(void)
{
	uint32 shaderfunc = rwStateCache.alphaTestEnable ? rwStateCache.alphaFunc : ALPHAALWAYS;
	if(alphaFunc != (int32)shaderfunc){
		alphaFunc = shaderfunc;
		stateDirty = 1;
	}
}

static void
setAlphaTest(bool32 enable)
{
	if(rwStateCache.alphaTestEnable != enable){
		rwStateCache.alphaTestEnable = enable;
		updateAlphaFunc();
	}
}

static void
setAlphaTestFunction(uint32 function)
{
	if(rwStateCache.alphaFunc != function){
		rwStateCache.alphaFunc = function;
		updateAlphaFunc();
	}
}

static void
setVertexAlpha(bool32 enable)
{
	if(rwStateCache.vertexAlpha != enable){
		if(!rwStateCache.textureAlpha){
			setAlphaBlend(enable);
			setAlphaTest(enable);
		}
		rwStateCache.vertexAlpha = enable;
	}
}

// filter and addressing only select a sampler in vulkan, nothing to do on the raster
static void
setFilterMode(uint32 stage, int32 filter, int32 maxAniso = 1)
{
	RwRasterStateCache *ts = &rwStateCache.texstage[stage];
	if(ts->filter != (Texture::FilterMode)filter || ts->maxAniso != maxAniso){
		ts->filter = (Texture::FilterMode)filter;
		ts->maxAniso = maxAniso;
		textureSetDirty = 1;
	}
}

static void
setAddressU(uint32 stage, int32 addressing)
{
	if(rwStateCache.texstage[stage].addressingU != (Texture::Addressing)addressing){
		rwStateCache.texstage[stage].addressingU = (Texture::Addressing)addressing;
		textureSetDirty = 1;
	}
}

static void
setAddressV(uint32 stage, int32 addressing)
{
	if(rwStateCache.texstage[stage].addressingV != (Texture::Addressing)addressing){
		rwStateCache.texstage[stage].addressingV = (Texture::Addressing)addressing;
		textureSetDirty = 1;
	}
}

static void
setRasterStage(uint32 stage, Raster *raster)
{
	bool32 alpha;
	if(raster != rwStateCache.texstage[stage].raster){
		rwStateCache.texstage[stage].raster = raster;
		textureSetDirty = 1;
		if(raster){
			VkRaster *natras = PLUGINOFFSET(VkRaster, raster, nativeRasterOffset);
			alpha = natras->hasAlpha;
		}else
			alpha = 0;

		if(stage == 0){
			if(alpha != rwStateCache.textureAlpha){
				rwStateCache.textureAlpha = alpha;
				if(!rwStateCache.vertexAlpha){
					setAlphaBlend(alpha);
					setAlphaTest(alpha);
				}
			}
		}
	}
}

void
evictRaster(Raster *raster)
{
	int i;
	for(i = 0; i < MAXNUMSTAGES; i++){
		if(rwStateCache.texstage[i].raster != raster)
			continue;
		setRasterStage(i, nil);
	}
	dropTexSets(raster);
}

void
rasterReplaced(Raster *raster)
{
	for(int i = 0; i < MAXNUMSTAGES; i++)
		if(rwStateCache.texstage[i].raster == raster)
			textureSetDirty = 1;
	dropTexSets(raster);
}

void
setTexture(int32 stage, Texture *tex)
{
	if(tex == nil || tex->raster == nil){
		setRasterStage(stage, nil);
		return;
	}
	setRasterStage(stage, tex->raster);
	setFilterMode(stage, tex->getFilter(), tex->getMaxAnisotropy());
	setAddressU(stage, tex->getAddressU());
	setAddressV(stage, tex->getAddressV());
}

void
setRenderState(int32 state, void *pvalue)
{
	uint32 value = (uint32)(uintptr)pvalue;
	switch(state){
	case TEXTURERASTER:
		setRasterStage(0, (Raster*)pvalue);
		break;
	case TEXTUREADDRESS:
		setAddressU(0, value);
		setAddressV(0, value);
		break;
	case TEXTUREADDRESSU:
		setAddressU(0, value);
		break;
	case TEXTUREADDRESSV:
		setAddressV(0, value);
		break;
	case TEXTUREFILTER:
		setFilterMode(0, value);
		break;
	case VERTEXALPHA:
		setVertexAlpha(value);
		break;
	case SRCBLEND:
		if(value < nelem(blendMap))
			rwStateCache.srcblend = value;
		break;
	case DESTBLEND:
		if(value < nelem(blendMap))
			rwStateCache.destblend = value;
		break;
	case ZTESTENABLE:
		setDepthTest(value);
		break;
	case ZWRITEENABLE:
		setDepthWrite(value);
		break;
	case FOGENABLE:
		if(rwStateCache.fogEnable != value){
			rwStateCache.fogEnable = value;
			stateDirty = 1;
		}
		break;
	case FOGCOLOR:
		RGBA c;
		c.red = value;
		c.green = value>>8;
		c.blue = value>>16;
		c.alpha = value>>24;
		convColor(&uniformState.fogColor, &c);
		stateDirty = 1;
		break;
	case CULLMODE:
		if(rwStateCache.cullmode != value){
			rwStateCache.cullmode = value;
			curDynState.cullMode = value == CULLNONE ? VK_CULL_MODE_NONE :
				value == CULLBACK ? VK_CULL_MODE_BACK_BIT : VK_CULL_MODE_FRONT_BIT;
		}
		break;

	case STENCILENABLE:
		rwStateCache.stencilenable = value;
		curDynState.stencilTest = !!value;
		break;
	case STENCILFAIL:
		rwStateCache.stencilfail = value;
		curDynState.stencilFail = stencilOpMap[value < nelem(stencilOpMap) ? value : 0];
		break;
	case STENCILZFAIL:
		rwStateCache.stencilzfail = value;
		curDynState.stencilZFail = stencilOpMap[value < nelem(stencilOpMap) ? value : 0];
		break;
	case STENCILPASS:
		rwStateCache.stencilpass = value;
		curDynState.stencilPass = stencilOpMap[value < nelem(stencilOpMap) ? value : 0];
		break;
	case STENCILFUNCTION:
		rwStateCache.stencilfunc = value;
		curDynState.stencilCompare = stencilFuncMap[value < nelem(stencilFuncMap) ? value : 0];
		break;
	case STENCILFUNCTIONREF:
		rwStateCache.stencilref = value;
		curDynState.stencilRef = value;
		break;
	case STENCILFUNCTIONMASK:
		rwStateCache.stencilmask = value;
		curDynState.stencilMask = value;
		break;
	case STENCILFUNCTIONWRITEMASK:
		rwStateCache.stencilwritemask = value;
		curDynState.stencilWriteMask = value;
		break;

	case ALPHATESTFUNC:
		setAlphaTestFunction(value);
		break;
	case ALPHATESTREF:
		if(alphaRef != value/255.0f){
			alphaRef = value/255.0f;
			stateDirty = 1;
		}
		break;
	case GSALPHATEST:
		rwStateCache.gsalpha = value;
		break;
	case GSALPHATESTREF:
		rwStateCache.gsalpharef = value;
	}
}

void*
getRenderState(int32 state)
{
	uint32 val;
	RGBA rgba;
	switch(state){
	case TEXTURERASTER:
		return rwStateCache.texstage[0].raster;
	case TEXTUREADDRESS:
		if(rwStateCache.texstage[0].addressingU == rwStateCache.texstage[0].addressingV)
			val = rwStateCache.texstage[0].addressingU;
		else
			val = 0;	// invalid
		break;
	case TEXTUREADDRESSU:
		val = rwStateCache.texstage[0].addressingU;
		break;
	case TEXTUREADDRESSV:
		val = rwStateCache.texstage[0].addressingV;
		break;
	case TEXTUREFILTER:
		val = rwStateCache.texstage[0].filter;
		break;

	case VERTEXALPHA:
		val = rwStateCache.vertexAlpha;
		break;
	case SRCBLEND:
		val = rwStateCache.srcblend;
		break;
	case DESTBLEND:
		val = rwStateCache.destblend;
		break;
	case ZTESTENABLE:
		val = rwStateCache.ztest;
		break;
	case ZWRITEENABLE:
		val = rwStateCache.zwrite;
		break;
	case FOGENABLE:
		val = rwStateCache.fogEnable;
		break;
	case FOGCOLOR:
		convColor(&rgba, &uniformState.fogColor);
		val = RWRGBAINT(rgba.red, rgba.green, rgba.blue, rgba.alpha);
		break;
	case CULLMODE:
		val = rwStateCache.cullmode;
		break;

	case STENCILENABLE:
		val = rwStateCache.stencilenable;
		break;
	case STENCILFAIL:
		val = rwStateCache.stencilfail;
		break;
	case STENCILZFAIL:
		val = rwStateCache.stencilzfail;
		break;
	case STENCILPASS:
		val = rwStateCache.stencilpass;
		break;
	case STENCILFUNCTION:
		val = rwStateCache.stencilfunc;
		break;
	case STENCILFUNCTIONREF:
		val = rwStateCache.stencilref;
		break;
	case STENCILFUNCTIONMASK:
		val = rwStateCache.stencilmask;
		break;
	case STENCILFUNCTIONWRITEMASK:
		val = rwStateCache.stencilwritemask;
		break;

	case ALPHATESTFUNC:
		val = rwStateCache.alphaFunc;
		break;
	case ALPHATESTREF:
		val = (uint32)(alphaRef*255.0f + 0.5f);
		break;
	case GSALPHATEST:
		val = rwStateCache.gsalpha;
		break;
	case GSALPHATESTREF:
		val = rwStateCache.gsalpharef;
		break;
	default:
		val = 0;
	}
	return (void*)(uintptr)val;
}

void
resetRenderState(void)
{
	rwStateCache.alphaFunc = ALPHAGREATEREQUAL;
	alphaFunc = 0;
	alphaRef = 10.0f/255.0f;
	uniformState.fogDisable = 1.0f;
	uniformState.fogStart = 0.0f;
	uniformState.fogEnd = 0.0f;
	uniformState.fogRange = 0.0f;
	uniformState.fogColor = { 1.0f, 1.0f, 1.0f, 1.0f };
	rwStateCache.gsalpha = 0;
	rwStateCache.gsalpharef = 128;
	stateDirty = 1;
	sceneDirty = 1;
	objectDirty = 1;

	rwStateCache.vertexAlpha = 0;
	rwStateCache.textureAlpha = 0;
	rwStateCache.alphaTestEnable = 0;

	rwStateCache.blendEnable = 0;
	rwStateCache.srcblend = BLENDSRCALPHA;
	rwStateCache.destblend = BLENDINVSRCALPHA;

	rwStateCache.zwrite = 1;
	rwStateCache.ztest = 1;
	updateDepthState();

	rwStateCache.cullmode = CULLNONE;
	curDynState.cullMode = VK_CULL_MODE_NONE;
	curDynState.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;

	rwStateCache.stencilenable = 0;
	curDynState.stencilTest = VK_FALSE;
	rwStateCache.stencilfail = STENCILKEEP;
	curDynState.stencilFail = VK_STENCIL_OP_KEEP;
	rwStateCache.stencilzfail = STENCILKEEP;
	curDynState.stencilZFail = VK_STENCIL_OP_KEEP;
	rwStateCache.stencilpass = STENCILKEEP;
	curDynState.stencilPass = VK_STENCIL_OP_KEEP;
	rwStateCache.stencilfunc = STENCILALWAYS;
	curDynState.stencilCompare = VK_COMPARE_OP_ALWAYS;
	rwStateCache.stencilref = 0;
	curDynState.stencilRef = 0;
	rwStateCache.stencilmask = 0xFFFFFFFF;
	curDynState.stencilMask = 0xFFFFFFFF;
	rwStateCache.stencilwritemask = 0xFFFFFFFF;
	curDynState.stencilWriteMask = 0xFFFFFFFF;

	curDynState.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;

	for(int i = 0; i < MAXNUMSTAGES; i++){
		rwStateCache.texstage[i].raster = nil;
		rwStateCache.texstage[i].filter = Texture::NEAREST;
		rwStateCache.texstage[i].addressingU = Texture::WRAP;
		rwStateCache.texstage[i].addressingV = Texture::WRAP;
		rwStateCache.texstage[i].maxAniso = 1;
	}
	textureSetDirty = 1;
	// force everything onto the command buffer again
	lastCmd = VK_NULL_HANDLE;
}

void
setRenderTargetFormats(VkFormat color, VkFormat depth, uint32 samples, bool bottomUp)
{
	curColorFormat = color;
	curDepthFormat = depth;
	curSamples = samples;
	// the shaders flip y so the picture is gl's and its winding stays counter clockwise,
	// targets stored bottom up like gl's flip it once more
	curDynState.frontFace = bottomUp ? VK_FRONT_FACE_CLOCKWISE : VK_FRONT_FACE_COUNTER_CLOCKWISE;
	// rendering (re)started, sampled rasters may have changed layout
	texCheckDirty = 1;
}

void
setFogPlanes(float32 start, float32 end)
{
	if(rwStateCache.fogStart != start || rwStateCache.fogEnd != end){
		rwStateCache.fogStart = start;
		rwStateCache.fogEnd = end;
		stateDirty = 1;
	}
}

/*
 * pipelines
 */

void
setVertexLayout(const VkVertexInputBindingDescription *bindings, int numBindings,
	const VkVertexInputAttributeDescription *attribs, int numAttribs)
{
	// room for the zero binding
	assert(numBindings < MAX_VTX_BINDINGS && numAttribs <= MAX_VTX_ATTRIBS);
	curNumBindings = numBindings;
	curNumAttribs = numAttribs;
	memcpy(curBindings, bindings, numBindings*sizeof(*bindings));
	memcpy(curAttribs, attribs, numAttribs*sizeof(*attribs));
	uint32 have = 0;
	for(int i = 0; i < numAttribs; i++)
		have |= 1<<attribs[i].location;
	if((have & ((1<<NUM_SHADER_INPUTS)-1)) != (1<<NUM_SHADER_INPUTS)-1){
		VkVertexInputBindingDescription *b = &curBindings[curNumBindings++];
		b->binding = ZERO_BINDING;
		b->stride = 0;
		b->inputRate = VK_VERTEX_INPUT_RATE_VERTEX;
		for(uint32 loc = 0; loc < NUM_SHADER_INPUTS; loc++){
			if(have & (1<<loc))
				continue;
			assert(curNumAttribs < MAX_VTX_ATTRIBS);
			VkVertexInputAttributeDescription *a = &curAttribs[curNumAttribs++];
			a->location = loc;
			a->binding = ZERO_BINDING;
			a->format = VK_FORMAT_R32G32B32A32_SFLOAT;
			a->offset = 0;
		}
	}
	uint64 h = fnv1a(&numBindings, sizeof(numBindings));
	h = fnv1a(bindings, numBindings*sizeof(*bindings), h);
	h = fnv1a(&numAttribs, sizeof(numAttribs), h);
	curLayoutHash = fnv1a(attribs, numAttribs*sizeof(*attribs), h);
	vertexInputDirty = 1;
}

void
hashVertexLayout(VertexLayout *l)
{
	uint64 h = fnv1a(&l->numBindings, sizeof(l->numBindings));
	h = fnv1a(l->bindings, l->numBindings*sizeof(*l->bindings), h);
	h = fnv1a(&l->numAttribs, sizeof(l->numAttribs), h);
	l->hash = fnv1a(l->attribs, l->numAttribs*sizeof(*l->attribs), h);
}

bool32
setVertexLayoutCached(const VertexLayout *l)
{
	if(l->hash == curLayoutHash)
		return 0;
	setVertexLayout(l->bindings, l->numBindings, l->attribs, l->numAttribs);
	return 1;
}

void
setPrimitiveTopology(VkPrimitiveTopology topology)
{
	curDynState.topology = topology;
}

static uint32
topologyClass(VkPrimitiveTopology t)
{
	switch(t){
	case VK_PRIMITIVE_TOPOLOGY_POINT_LIST: return 0;
	case VK_PRIMITIVE_TOPOLOGY_LINE_LIST:
	case VK_PRIMITIVE_TOPOLOGY_LINE_STRIP: return 1;
	default: return 2;
	}
}

// new command buffer: nothing is bound, all dynamic state is undefined
VkBuffer getZeroBuffer(void) { return zeroBuffer; }

static void
checkCommandBuffer(void)
{
	if(lastCmd == vkGlobals.cmd)
		return;
	lastCmd = vkGlobals.cmd;
	boundPipeline = VK_NULL_HANDLE;
	VkDeviceSize zeroOffset = 0;
	vkCmdBindVertexBuffers(lastCmd, ZERO_BINDING, 1, &zeroBuffer, &zeroOffset);
	memset(&oldDynState, 0xFE, sizeof(oldDynState));
	uniformSetDirty = 1;
	textureSetDirty = 1;
	texCheckDirty = 1;
	boundTexSet = VK_NULL_HANDLE;
	pushDirty = 1;
	vertexInputDirty = 1;
}

static void
flushVertexInput(VkCommandBuffer cmd)
{
	VkVertexInputBindingDescription2EXT bindings[MAX_VTX_BINDINGS] = {};
	VkVertexInputAttributeDescription2EXT attribs[MAX_VTX_ATTRIBS] = {};
	for(int i = 0; i < curNumBindings; i++){
		bindings[i].sType = VK_STRUCTURE_TYPE_VERTEX_INPUT_BINDING_DESCRIPTION_2_EXT;
		bindings[i].binding = curBindings[i].binding;
		bindings[i].stride = curBindings[i].stride;
		bindings[i].inputRate = curBindings[i].inputRate;
		bindings[i].divisor = 1;
	}
	for(int i = 0; i < curNumAttribs; i++){
		attribs[i].sType = VK_STRUCTURE_TYPE_VERTEX_INPUT_ATTRIBUTE_DESCRIPTION_2_EXT;
		attribs[i].location = curAttribs[i].location;
		attribs[i].binding = curAttribs[i].binding;
		attribs[i].format = curAttribs[i].format;
		attribs[i].offset = curAttribs[i].offset;
	}
	vkCmdSetVertexInputEXT(cmd, curNumBindings, bindings, curNumAttribs, attribs);
	vertexInputDirty = 0;
}

static void
flushDynamicState(VkCommandBuffer cmd)
{
	VkDynState *c = &curDynState, *o = &oldDynState;
	if(o->cullMode != c->cullMode){
		o->cullMode = c->cullMode;
		vkCmdSetCullMode(cmd, c->cullMode);
	}
	if(o->frontFace != c->frontFace){
		o->frontFace = c->frontFace;
		vkCmdSetFrontFace(cmd, c->frontFace);
	}
	if(o->topology != c->topology){
		o->topology = c->topology;
		vkCmdSetPrimitiveTopology(cmd, c->topology);
	}
	if(o->depthTest != c->depthTest){
		o->depthTest = c->depthTest;
		vkCmdSetDepthTestEnable(cmd, c->depthTest);
	}
	if(o->depthWrite != c->depthWrite){
		o->depthWrite = c->depthWrite;
		vkCmdSetDepthWriteEnable(cmd, c->depthWrite);
	}
	if(o->depthCompare != c->depthCompare){
		o->depthCompare = c->depthCompare;
		vkCmdSetDepthCompareOp(cmd, c->depthCompare);
	}
	if(o->stencilTest != c->stencilTest){
		o->stencilTest = c->stencilTest;
		vkCmdSetStencilTestEnable(cmd, c->stencilTest);
	}
	if(o->stencilFail != c->stencilFail || o->stencilPass != c->stencilPass ||
	   o->stencilZFail != c->stencilZFail || o->stencilCompare != c->stencilCompare){
		o->stencilFail = c->stencilFail;
		o->stencilPass = c->stencilPass;
		o->stencilZFail = c->stencilZFail;
		o->stencilCompare = c->stencilCompare;
		vkCmdSetStencilOp(cmd, VK_STENCIL_FACE_FRONT_AND_BACK,
			c->stencilFail, c->stencilPass, c->stencilZFail, c->stencilCompare);
	}
	if(o->stencilRef != c->stencilRef){
		o->stencilRef = c->stencilRef;
		vkCmdSetStencilReference(cmd, VK_STENCIL_FACE_FRONT_AND_BACK, c->stencilRef);
	}
	if(o->stencilMask != c->stencilMask){
		o->stencilMask = c->stencilMask;
		vkCmdSetStencilCompareMask(cmd, VK_STENCIL_FACE_FRONT_AND_BACK, c->stencilMask);
	}
	if(o->stencilWriteMask != c->stencilWriteMask){
		o->stencilWriteMask = c->stencilWriteMask;
		vkCmdSetStencilWriteMask(cmd, VK_STENCIL_FACE_FRONT_AND_BACK, c->stencilWriteMask);
	}
}

void
bindPipeline(int shader)
{
	checkCommandBuffer();
	if(!inRendering())
		beginRendering();
	VkCommandBuffer cmd = vkGlobals.cmd;

	// like gl3 a disabled blend keeps no factors, so they don't split the key
	uint32 blend = 0;
	if(rwStateCache.blendEnable)
		blend = 1 | rwStateCache.srcblend<<1 | rwStateCache.destblend<<5;
	uint32 topo = topologyClass(curDynState.topology);
	// a dynamic vertex layout is set on the command buffer, not part of the pipeline
	uint64 layoutHash = curLayoutHash;
	if(vkGlobals.vertexInputDynamic){
		layoutHash = 0;
		if(vertexInputDirty)
			flushVertexInput(cmd);
	}
	// usually nothing changed since the last draw
	static PipelineKey key;
	if(boundPipeline != VK_NULL_HANDLE &&
	   key.layoutHash == layoutHash && key.shader == shader && key.blend == blend &&
	   key.colorFormat == curColorFormat && key.depthFormat == curDepthFormat &&
	   key.samples == curSamples && key.topologyClass == topo){
		flushDynamicState(cmd);
		return;
	}
	key.layoutHash = layoutHash;
	key.shader = shader;
	key.blend = blend;
	key.colorFormat = curColorFormat;
	key.depthFormat = curDepthFormat;
	key.samples = curSamples;
	key.topologyClass = topo;

	VkPipeline p = getPipeline(&key);
	if(p == VK_NULL_HANDLE)
		key.shader = -1;	// look up again next time
	if(p != boundPipeline && p != VK_NULL_HANDLE){
		boundPipeline = p;
		vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
	}
	flushDynamicState(cmd);
}

/*
 * uniforms
 */

void
setWorldMatrix(Matrix *mat)
{
	convMatrix(&uniformPush.world, mat);
	pushDirty = 1;
}

static bool
lightsDiffer(int32 n)
{
	return !lastObjectValid ||
		memcmp(&uniformObject.ambLight, &lastObject.ambLight, sizeof(RGBAf)) != 0 ||
		memcmp(uniformObject.lightParams, lastObject.lightParams, n*sizeof(V4d)) != 0 ||
		memcmp(uniformObject.lightPosition, lastObject.lightPosition, n*sizeof(V4d)) != 0 ||
		memcmp(uniformObject.lightDirection, lastObject.lightDirection, n*sizeof(V4d)) != 0 ||
		memcmp(uniformObject.lightColor, lastObject.lightColor, n*sizeof(RGBAf)) != 0;
}

int32
setLights(WorldLights *lightData)
{
	int i, n;
	Light *l;
	int32 bits;

	uniformObject.ambLight = lightData->ambient;

	bits = 0;

	if(lightData->numAmbients)
		bits |= VSLIGHT_AMBIENT;

	n = 0;
	for(i = 0; i < lightData->numDirectionals && i < 8; i++){
		l = lightData->directionals[i];
		uniformObject.lightParams[n].x = 1.0f;
		uniformObject.lightColor[n] = l->color;
		memcpy(&uniformObject.lightDirection[n], &l->getFrame()->getLTM()->at, sizeof(V3d));
		bits |= VSLIGHT_DIRECT;
		n++;
		if(n >= MAX_LIGHTS)
			goto full;
	}

	for(i = 0; i < lightData->numLocals; i++){
		Light *l = lightData->locals[i];

		switch(l->getType()){
		case Light::POINT:
			uniformObject.lightParams[n].x = 2.0f;
			uniformObject.lightParams[n].y = l->radius;
			uniformObject.lightColor[n] = l->color;
			memcpy(&uniformObject.lightPosition[n], &l->getFrame()->getLTM()->pos, sizeof(V3d));
			bits |= VSLIGHT_POINT;
			n++;
			if(n >= MAX_LIGHTS)
				goto full;
			break;
		case Light::SPOT:
		case Light::SOFTSPOT:
			uniformObject.lightParams[n].x = 3.0f;
			uniformObject.lightParams[n].z = l->minusCosAngle;
			uniformObject.lightParams[n].y = l->radius;
			uniformObject.lightColor[n] = l->color;
			memcpy(&uniformObject.lightPosition[n], &l->getFrame()->getLTM()->pos, sizeof(V3d));
			memcpy(&uniformObject.lightDirection[n], &l->getFrame()->getLTM()->at, sizeof(V3d));
			// lower bound of falloff
			if(l->getType() == Light::SOFTSPOT)
				uniformObject.lightParams[n].w = 0.0f;
			else
				uniformObject.lightParams[n].w = 1.0f;
			bits |= VSLIGHT_SPOT;
			n++;
			if(n >= MAX_LIGHTS)
				goto full;
			break;
		}
	}

	// the list ends at the first type 0, a full list has none
	uniformObject.lightParams[n].x = 0.0f;
	n++;
full:
	// mostly the same lights as last time, only look at the ones in use
	if(!objectDirty && lightsDiffer(n))
		objectDirty = 1;
	return bits;
}

void
setProjectionMatrix(float32 *mat)
{
	memcpy(&uniformScene.proj, mat, 64);
	sceneDirty = 1;
}

void
setViewMatrix(float32 *mat)
{
	memcpy(&uniformScene.view, mat, 64);
	sceneDirty = 1;
}

static uint32 uniformSizes[NUM_UNIFORMS] = { 16, 16, 64, 64, 16, 16, 16, 16 };

void
setUniform(int32 id, const void *data)
{
	void *dst;
	switch(id){
	case U_MATCOLOR:
	case U_SURFPROPS:
		dst = id == U_MATCOLOR ? (void*)&uniformPush.matColor : (void*)uniformPush.surfProps;
		if(memcmp(dst, data, 16) != 0){
			memcpy(dst, data, 16);
			pushDirty = 1;
		}
		return;
	case U_TEXMATRIX0: dst = uniformObject.texMatrix0; break;
	case U_TEXMATRIX: dst = uniformObject.texMatrix; break;
	case U_COLORCLAMP: dst = &uniformObject.colorClamp; break;
	case U_ENVCOLOR: dst = &uniformObject.envColor; break;
	case U_FXPARAMS: dst = uniformObject.fxparams; break;
	case U_XFORM: dst = uniformObject.xform; break;
	default:
		id -= NUM_UNIFORMS;
		if(id >= 0 && id < numUserUniforms){
			UserUniform *u = &userUniforms[id];
			dst = (uint8*)uniformUser.data + u->offset;
			if(memcmp(dst, data, u->size) != 0){
				memcpy(dst, data, u->size);
				userDirty = 1;
			}
		}
		return;
	}
	if(memcmp(dst, data, uniformSizes[id]) != 0){
		memcpy(dst, data, uniformSizes[id]);
		objectDirty = 1;
	}
}

int32
findUniform(const char *name)
{
	for(int32 i = 0; i < numUserUniforms; i++)
		if(strcmp(userUniforms[i].name, name) == 0)
			return NUM_UNIFORMS + i;
	return -1;
}

// std140: vec4, ivec4 and mat4 (arrays too) are 16 byte aligned with no padding
int32
registerUniform(const char *name, UniformType type, int32 num)
{
	int32 id = findUniform(name);
	if(id >= 0){
		assert(userUniforms[id-NUM_UNIFORMS].type == type);
		assert(userUniforms[id-NUM_UNIFORMS].num == num);
		return id;
	}
	uint32 size = (type == UNIFORM_MAT4 ? 64 : 16)*num;
	if(type == UNIFORM_NA || num < 1 || strlen(name) >= sizeof(userUniforms[0].name) ||
	   numUserUniforms >= MAX_USER_UNIFORMS || userUniformSize + size > USER_UNIFORM_SIZE){
		RWERROR((ERR_GENERAL, "no space for uniform"));
		return -1;
	}
	UserUniform *u = &userUniforms[numUserUniforms];
	strcpy(u->name, name);
	u->type = type;
	u->num = num;
	u->offset = userUniformSize;
	u->size = size;
	userUniformSize += size;
	return NUM_UNIFORMS + numUserUniforms++;
}

void
setBoneMatrices(uint32 offset)
{
	if(dynOffsets[BINDING_BONES] != offset){
		dynOffsets[BINDING_BONES] = offset;
		uniformSetDirty = 1;
	}
}

void
setMaterial(const RGBA &color, const SurfaceProperties &surfaceprops, float extraSurfProp)
{
	RGBAf col;
	convColor(&col, &color);
	setUniform(U_MATCOLOR, &col);
	float surfProps[4];
	surfProps[0] = surfaceprops.ambient;
	surfProps[1] = surfaceprops.specular;
	surfProps[2] = surfaceprops.diffuse;
	surfProps[3] = extraSurfProp;
	setUniform(U_SURFPROPS, surfProps);
}

static void
createRing(UniformRing *ring, uint32 size)
{
	VkBufferCreateInfo binfo = {};
	binfo.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
	binfo.size = size;
	binfo.usage = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT;
	VmaAllocationCreateInfo ainfo = {};
	ainfo.usage = VMA_MEMORY_USAGE_AUTO;
	// random access, growing reads the old contents back
	ainfo.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
	VmaAllocationInfo allocInfo;
	vmaCreateBuffer(vkGlobals.allocator, &binfo, &ainfo, &ring->buf, &ring->alloc, &allocInfo);
	ring->data = (uint8*)allocInfo.pMappedData;
	ring->size = size;

	VkDescriptorPoolSize psize = { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, NUM_UNIFORM_BINDINGS };
	VkDescriptorPoolCreateInfo pinfo = {};
	pinfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
	pinfo.maxSets = 1;
	pinfo.poolSizeCount = 1;
	pinfo.pPoolSizes = &psize;
	vkCreateDescriptorPool(vkGlobals.device, &pinfo, nil, &ring->pool);

	VkDescriptorSetAllocateInfo sinfo = {};
	sinfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
	sinfo.descriptorPool = ring->pool;
	sinfo.descriptorSetCount = 1;
	sinfo.pSetLayouts = &uniformSetLayout;
	vkAllocateDescriptorSets(vkGlobals.device, &sinfo, &ring->set);

	VkDescriptorBufferInfo bufs[NUM_UNIFORM_BINDINGS] = {
		{ ring->buf, 0, sizeof(UniformState) },
		{ ring->buf, 0, sizeof(UniformScene) },
		{ ring->buf, 0, sizeof(UniformObject) },
		{ ring->buf, 0, sizeof(UniformBones) },
		{ ring->buf, 0, sizeof(UniformUser) },
	};
	VkWriteDescriptorSet writes[NUM_UNIFORM_BINDINGS] = {};
	for(int i = 0; i < NUM_UNIFORM_BINDINGS; i++){
		writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
		writes[i].dstSet = ring->set;
		writes[i].dstBinding = i;
		writes[i].descriptorCount = 1;
		writes[i].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
		writes[i].pBufferInfo = &bufs[i];
	}
	vkUpdateDescriptorSets(vkGlobals.device, NUM_UNIFORM_BINDINGS, writes, 0, nil);
}

static void
destroyRing(void *arg)
{
	UniformRing *ring = (UniformRing*)arg;
	vkDestroyDescriptorPool(vkGlobals.device, ring->pool, nil);
	vmaDestroyBuffer(vkGlobals.allocator, ring->buf, ring->alloc);
	rwFree(ring);
}

static void
growUniformRing(UniformRing *ring, uint32 need)
{
	uint32 size = ring->size;
	while(size < need)
		size *= 2;
	// draws recorded so far keep the old buffer and set
	UniformRing *old = rwNewT(UniformRing, 1, MEMDUR_EVENT | ID_DRIVER);
	*old = *ring;
	createRing(ring, size);
	// offsets handed out this frame (bones, bound blocks) stay valid in the new buffer
	memcpy(ring->data, old->data, ringPos);
	deferDestroy(destroyRing, old);
	uniformSetDirty = 1;
}

// before the frame uses it, so frames like the last one don't grow it midway
static void
sizeUniformRing(void)
{
	UniformRing *ring = &rings[vkGlobals.frame];
	uint32 need = ringHighWater + ringHighWater/4;
	if(ring->size >= need)
		return;
	ringPos = 0;
	growUniformRing(ring, need);
}

uint8*
allocUniform(uint32 size, uint32 *offset)
{
	UniformRing *ring = &rings[vkGlobals.frame];
	uint32 pos = (ringPos + ringAlign-1) & ~(ringAlign-1);
	if(pos + size > ring->size)
		growUniformRing(ring, pos + size);
	ringPos = pos + size;
	*offset = pos;
	return ring->data + pos;
}

static uint32
rasterSlot(Raster *r)
{
	return (uint32)(((uintptr)r >> 4) * 2654435761u) % RASTER_COUNT_SIZE;
}

static uint32
texSetHash(const VkImageView *views, const VkSampler *samplers)
{
	return (uint32)fnv1a(samplers, NUM_TEXTURE_BINDINGS*sizeof(VkSampler),
		fnv1a(views, NUM_TEXTURE_BINDINGS*sizeof(VkImageView)));
}

static void
freeSetCB(void *arg)
{
	if(numTexPools == 0)	// closed meanwhile
		return;
	if(numFreeSets >= maxFreeSets){
		maxFreeSets = maxFreeSets ? maxFreeSets*2 : 256;
		freeSets = (VkDescriptorSet*)rwRealloc(freeSets, maxFreeSets*sizeof(VkDescriptorSet),
			MEMDUR_EVENT | ID_DRIVER);
	}
	freeSets[numFreeSets++] = (VkDescriptorSet)(uintptr)arg;
}

static void
dropTexSets(Raster *raster)
{
	GETVKRASTEREXT(raster)->texSet = VK_NULL_HANDLE;
	if(rasterCounts[rasterSlot(raster)] == 0)
		return;
	for(uint32 b = 0; b < numTexSetBuckets; b++){
		int32 *link = &texSetBuckets[b];
		while(*link >= 0){
			TexSetEntry *e = &texSets[*link];
			int32 i;
			for(i = 0; i < NUM_TEXTURE_BINDINGS; i++)
				if(e->rasters[i] == raster)
					break;
			if(i == NUM_TEXTURE_BINDINGS){
				link = &e->next;
				continue;
			}
			int32 idx = *link;
			*link = e->next;
			for(i = 0; i < NUM_TEXTURE_BINDINGS; i++)
				if(e->rasters[i])
					rasterCounts[rasterSlot(e->rasters[i])]--;
			// frames in flight may still use it
			deferDestroy(freeSetCB, (void*)(uintptr)e->set);
			e->next = freeTexSetEntry;
			freeTexSetEntry = idx;
			numTexSets--;
		}
	}
}

static VkDescriptorPool
createTexPool(void)
{
	VkDescriptorPoolSize size = { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, SETS_PER_POOL*NUM_TEXTURE_BINDINGS };
	VkDescriptorPoolCreateInfo pinfo = {};
	pinfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
	pinfo.maxSets = SETS_PER_POOL;
	pinfo.poolSizeCount = 1;
	pinfo.pPoolSizes = &size;
	VkDescriptorPool pool;
	vkCreateDescriptorPool(vkGlobals.device, &pinfo, nil, &pool);
	return pool;
}

static VkDescriptorSet
allocTextureSet(void)
{
	if(numFreeSets > 0)
		return freeSets[--numFreeSets];
	VkDescriptorSet set = VK_NULL_HANDLE;
	VkDescriptorSetAllocateInfo info = {};
	info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
	info.descriptorSetCount = 1;
	info.pSetLayouts = &textureSetLayout;
	if(numTexPools && texPoolUsed < SETS_PER_POOL){
		info.descriptorPool = texPools[numTexPools-1];
		if(vkAllocateDescriptorSets(vkGlobals.device, &info, &set) == VK_SUCCESS){
			texPoolUsed++;
			return set;
		}
	}
	// pool full, take the spare or make a new one
	VkDescriptorPool pool = spareTexPool;
	spareTexPool = VK_NULL_HANDLE;
	if(pool == VK_NULL_HANDLE)
		pool = createTexPool();
	texPools = (VkDescriptorPool*)rwRealloc(texPools, (numTexPools+1)*sizeof(VkDescriptorPool),
		MEMDUR_EVENT | ID_DRIVER);
	texPools[numTexPools++] = pool;
	info.descriptorPool = pool;
	vkAllocateDescriptorSets(vkGlobals.device, &info, &set);
	texPoolUsed = 1;
	return set;
}

static void
growTexSetBuckets(void)
{
	uint32 n = numTexSetBuckets ? numTexSetBuckets*2 : 1024;
	rwFree(texSetBuckets);
	texSetBuckets = rwNewT(int32, n, MEMDUR_EVENT | ID_DRIVER);
	for(uint32 i = 0; i < n; i++)
		texSetBuckets[i] = -1;
	numTexSetBuckets = n;
	// rehash live entries, free ones are on the free list
	uint8 *dead = rwNewT(uint8, maxTexSets, MEMDUR_FUNCTION | ID_DRIVER);
	memset(dead, 0, maxTexSets);
	for(int32 i = freeTexSetEntry; i >= 0; i = texSets[i].next)
		dead[i] = 1;
	for(int32 i = 0; i < maxTexSets; i++){
		if(dead[i])
			continue;
		uint32 b = texSetHash(texSets[i].views, texSets[i].samplers) & (n-1);
		texSets[i].next = texSetBuckets[b];
		texSetBuckets[b] = i;
	}
	rwFree(dead);
}

static VkDescriptorSet
getTextureSet(Raster **rasters, VkImageView *views, VkSampler *samplers)
{
	uint32 h = texSetHash(views, samplers);
	if(numTexSetBuckets){
		for(int32 i = texSetBuckets[h & (numTexSetBuckets-1)]; i >= 0; i = texSets[i].next){
			TexSetEntry *e = &texSets[i];
			if(memcmp(e->views, views, sizeof(e->views)) == 0 &&
			   memcmp(e->samplers, samplers, sizeof(e->samplers)) == 0)
				return e->set;
		}
	}

	// new entry
	if((uint32)numTexSets+1 > numTexSetBuckets)
		growTexSetBuckets();
	if(freeTexSetEntry < 0){
		int32 n = maxTexSets ? maxTexSets*2 : 1024;
		texSets = (TexSetEntry*)rwRealloc(texSets, n*sizeof(TexSetEntry), MEMDUR_EVENT | ID_DRIVER);
		// the new ones go on the free list
		for(int32 i = n-1; i >= maxTexSets; i--){
			texSets[i].next = freeTexSetEntry;
			freeTexSetEntry = i;
		}
		maxTexSets = n;
	}
	int32 idx = freeTexSetEntry;
	freeTexSetEntry = texSets[idx].next;
	TexSetEntry *e = &texSets[idx];
	memcpy(e->rasters, rasters, sizeof(e->rasters));
	memcpy(e->views, views, sizeof(e->views));
	memcpy(e->samplers, samplers, sizeof(e->samplers));
	e->set = allocTextureSet();
	uint32 b = h & (numTexSetBuckets-1);
	e->next = texSetBuckets[b];
	texSetBuckets[b] = idx;
	numTexSets++;
	for(int i = 0; i < NUM_TEXTURE_BINDINGS; i++)
		if(rasters[i])
			rasterCounts[rasterSlot(rasters[i])]++;

	VkDescriptorImageInfo images[NUM_TEXTURE_BINDINGS];
	for(int i = 0; i < NUM_TEXTURE_BINDINGS; i++){
		images[i].imageView = views[i];
		images[i].sampler = samplers[i];
		images[i].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
	}
	VkWriteDescriptorSet write = {};
	write.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
	write.dstSet = e->set;
	write.dstBinding = 0;
	write.descriptorCount = NUM_TEXTURE_BINDINGS;
	write.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
	write.pImageInfo = images;
	vkUpdateDescriptorSets(vkGlobals.device, 1, &write, 0, nil);
	return e->set;
}

static void
bindTextureSet(VkCommandBuffer cmd, VkDescriptorSet set)
{
	if(set != boundTexSet){
		boundTexSet = set;
		vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipelineLayout,
			SET_TEXTURES, 1, &set, 0, nil);
	}
}

static void
flushTextures(VkCommandBuffer cmd)
{
	// mostly one texture, its raster remembers the set
	RwRasterStateCache *ts = &rwStateCache.texstage[0];
	VkRaster *natras = ts->raster ? GETVKRASTEREXT(ts->raster) : nil;
	bool single = natras != nil;
	for(int i = 1; i < NUM_TEXTURE_BINDINGS; i++)
		if(rwStateCache.texstage[i].raster)
			single = false;
	if(single && natras->texSet && natras->texSetEpoch == texSetEpoch &&
	   natras->texSetFilter == ts->filter && natras->texSetMaxAniso == ts->maxAniso &&
	   natras->texSetAddressU == ts->addressingU && natras->texSetAddressV == ts->addressingV){
		bindTextureSet(cmd, natras->texSet);
		return;
	}

	Raster *rasters[NUM_TEXTURE_BINDINGS];
	VkImageView views[NUM_TEXTURE_BINDINGS];
	VkSampler samplers[NUM_TEXTURE_BINDINGS];
	for(int i = 0; i < NUM_TEXTURE_BINDINGS; i++){
		RwRasterStateCache *ts = &rwStateCache.texstage[i];
		rasters[i] = ts->raster;
		if(ts->raster){
			VkRaster *natras = PLUGINOFFSET(VkRaster, ts->raster, nativeRasterOffset);
			views[i] = natras->view;
			samplers[i] = getSampler(ts->filter, ts->addressingU, ts->addressingV,
				ts->maxAniso, natras->numLevels > 1);
		}else{
			views[i] = whiteView;
			samplers[i] = getSampler(Texture::NEAREST, Texture::WRAP, Texture::WRAP, 1, 0);
		}
	}
	VkDescriptorSet set = getTextureSet(rasters, views, samplers);
	if(single){
		natras->texSet = set;
		natras->texSetEpoch = texSetEpoch;
		natras->texSetFilter = ts->filter;
		natras->texSetMaxAniso = ts->maxAniso;
		natras->texSetAddressU = ts->addressingU;
		natras->texSetAddressV = ts->addressingV;
	}
	bindTextureSet(cmd, set);
}

void
flushUniforms(void)
{
	checkCommandBuffer();
	VkCommandBuffer cmd = vkGlobals.cmd;
	uint8 *p;

	if(stateDirty){
		switch(alphaFunc){
		case ALPHAALWAYS:
		default:
			uniformState.alphaRefLow = -1000.0f;
			uniformState.alphaRefHigh = 1000.0f;
			break;
		case ALPHAGREATEREQUAL:
			uniformState.alphaRefLow = alphaRef;
			uniformState.alphaRefHigh = 1000.0f;
			break;
		case ALPHALESS:
			uniformState.alphaRefLow = -1000.0f;
			uniformState.alphaRefHigh = alphaRef;
			break;
		}
		uniformState.fogDisable = rwStateCache.fogEnable ? 0.0f : 1.0f;
		uniformState.fogStart = rwStateCache.fogStart;
		uniformState.fogEnd = rwStateCache.fogEnd;
		uniformState.fogRange = 1.0f/(rwStateCache.fogStart - rwStateCache.fogEnd);
		p = allocUniform(sizeof(UniformState), &dynOffsets[BINDING_STATE]);
		memcpy(p, &uniformState, sizeof(UniformState));
		stateDirty = 0;
		uniformSetDirty = 1;
	}
	if(sceneDirty){
		p = allocUniform(sizeof(UniformScene), &dynOffsets[BINDING_SCENE]);
		memcpy(p, &uniformScene, sizeof(UniformScene));
		sceneDirty = 0;
		uniformSetDirty = 1;
	}
	// setters only flag it when something changed
	if(objectDirty){
		p = allocUniform(sizeof(UniformObject), &dynOffsets[BINDING_OBJECT]);
		memcpy(p, &uniformObject, sizeof(UniformObject));
		lastObject = uniformObject;
		lastObjectValid = 1;
		uniformSetDirty = 1;
		objectDirty = 0;
	}
	if(userDirty){
		p = allocUniform(sizeof(UniformUser), &dynOffsets[BINDING_USER]);
		memcpy(p, &uniformUser, sizeof(UniformUser));
		userDirty = 0;
		uniformSetDirty = 1;
	}
	if(pushDirty){
		vkCmdPushConstants(cmd, pipelineLayout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
			0, sizeof(UniformPush), &uniformPush);
		pushDirty = 0;
	}
	if(uniformSetDirty){
		vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipelineLayout,
			SET_UNIFORMS, 1, &rings[vkGlobals.frame].set, NUM_UNIFORM_BINDINGS, dynOffsets);
		uniformSetDirty = 0;
	}
	// sampled rasters have to be shader readable, which can't change while rendering
	// layouts only change outside of rendering, so check when it restarted
	if(textureSetDirty || texCheckDirty){
		for(int i = 0; i < NUM_TEXTURE_BINDINGS; i++){
			Raster *r = rwStateCache.texstage[i].raster;
			if(r == nil)
				continue;
			GETVKRASTEREXT(r)->useSerial = recordSerial;
			if(GETVKRASTEREXT(r)->layout != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL){
				endRendering();
				transitionRaster(cmd, r, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
				beginRendering();
			}
		}
		texCheckDirty = 0;
	}
	if(textureSetDirty){
		flushTextures(cmd);
		textureSetDirty = 0;
	}
}

/*
 * lifetime
 */

static void
createLayouts(void)
{
	VkDescriptorSetLayoutBinding ubinds[NUM_UNIFORM_BINDINGS] = {};
	for(int i = 0; i < NUM_UNIFORM_BINDINGS; i++){
		ubinds[i].binding = i;
		ubinds[i].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
		ubinds[i].descriptorCount = 1;
		ubinds[i].stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
	}
	VkDescriptorSetLayoutCreateInfo linfo = {};
	linfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
	linfo.bindingCount = NUM_UNIFORM_BINDINGS;
	linfo.pBindings = ubinds;
	vkCreateDescriptorSetLayout(vkGlobals.device, &linfo, nil, &uniformSetLayout);

	VkDescriptorSetLayoutBinding tbinds[NUM_TEXTURE_BINDINGS] = {};
	for(int i = 0; i < NUM_TEXTURE_BINDINGS; i++){
		tbinds[i].binding = i;
		tbinds[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
		tbinds[i].descriptorCount = 1;
		tbinds[i].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
	}
	linfo.bindingCount = NUM_TEXTURE_BINDINGS;
	linfo.pBindings = tbinds;
	vkCreateDescriptorSetLayout(vkGlobals.device, &linfo, nil, &textureSetLayout);

	VkDescriptorSetLayout setLayouts[2] = { uniformSetLayout, textureSetLayout };
	VkPipelineLayoutCreateInfo pinfo = {};
	pinfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
	pinfo.setLayoutCount = 2;
	pinfo.pSetLayouts = setLayouts;
	VkPushConstantRange push = { VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(UniformPush) };
	pinfo.pushConstantRangeCount = 1;
	pinfo.pPushConstantRanges = &push;
	vkCreatePipelineLayout(vkGlobals.device, &pinfo, nil, &pipelineLayout);
}

static void
createUniformRing(void)
{
	VkPhysicalDeviceProperties props;
	vkGetPhysicalDeviceProperties(vkGlobals.physDevice, &props);
	ringAlign = (uint32)props.limits.minUniformBufferOffsetAlignment;
	if(ringAlign < 16) ringAlign = 16;
	maxAnisotropy = props.limits.maxSamplerAnisotropy;

	for(int i = 0; i < vkGlobals.numFrames; i++)
		createRing(&rings[i], UNIFORM_RING_SIZE);
	ringPos = 0;
}

static void
createZeroBuffer(void)
{
	VkBufferCreateInfo bi = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
	bi.size = 16;
	bi.usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT;
	VmaAllocationCreateInfo ai = {};
	ai.usage = VMA_MEMORY_USAGE_AUTO;
	ai.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
	VmaAllocationInfo info;
	vmaCreateBuffer(vkGlobals.allocator, &bi, &ai, &zeroBuffer, &zeroAlloc, &info);
	// what gl gives a disabled attribute
	float32 zero[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
	memcpy(info.pMappedData, zero, 16);
	vmaFlushAllocation(vkGlobals.allocator, zeroAlloc, 0, VK_WHOLE_SIZE);
}

// 1x1 white texture for unbound stages, cleared instead of uploaded
static void
createWhiteTexture(void)
{
	VkImageCreateInfo iinfo = {};
	iinfo.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
	iinfo.imageType = VK_IMAGE_TYPE_2D;
	iinfo.format = VK_FORMAT_R8G8B8A8_UNORM;
	iinfo.extent = { 1, 1, 1 };
	iinfo.mipLevels = 1;
	iinfo.arrayLayers = 1;
	iinfo.samples = VK_SAMPLE_COUNT_1_BIT;
	iinfo.tiling = VK_IMAGE_TILING_OPTIMAL;
	iinfo.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
	iinfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
	VmaAllocationCreateInfo ainfo = {};
	ainfo.usage = VMA_MEMORY_USAGE_AUTO;
	vmaCreateImage(vkGlobals.allocator, &iinfo, &ainfo, &whiteImage, &whiteAlloc, nil);

	VkImageViewCreateInfo vinfo = {};
	vinfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
	vinfo.image = whiteImage;
	vinfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
	vinfo.format = VK_FORMAT_R8G8B8A8_UNORM;
	vinfo.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
	vkCreateImageView(vkGlobals.device, &vinfo, nil, &whiteView);

	VkCommandBuffer cmd = beginOneTimeCmd();
	VkImageMemoryBarrier2 barrier = {};
	barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
	barrier.srcStageMask = VK_PIPELINE_STAGE_2_NONE;
	barrier.dstStageMask = VK_PIPELINE_STAGE_2_CLEAR_BIT;
	barrier.dstAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
	barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
	barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
	barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	barrier.image = whiteImage;
	barrier.subresourceRange = vinfo.subresourceRange;
	VkDependencyInfo dep = {};
	dep.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
	dep.imageMemoryBarrierCount = 1;
	dep.pImageMemoryBarriers = &barrier;
	vkCmdPipelineBarrier2(cmd, &dep);

	VkClearColorValue white = {{ 1.0f, 1.0f, 1.0f, 1.0f }};
	vkCmdClearColorImage(cmd, whiteImage, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &white, 1, &vinfo.subresourceRange);

	barrier.srcStageMask = VK_PIPELINE_STAGE_2_CLEAR_BIT;
	barrier.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
	barrier.dstStageMask = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
	barrier.dstAccessMask = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT;
	barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
	barrier.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
	vkCmdPipelineBarrier2(cmd, &dep);
	endOneTimeCmd(cmd);
}

void
openState(void)
{
	assert(vkGlobals.numFrames <= VK_MAX_FRAMES);
	createLayouts();
	createUniformRing();
	createWhiteTexture();
	createZeroBuffer();
	pipelineMapSize = PIPELINE_MAP_SIZE;
	pipelineMap = rwNewT(PipelineEntry, pipelineMapSize, MEMDUR_EVENT | ID_DRIVER);
	memset(pipelineMap, 0, pipelineMapSize*sizeof(PipelineEntry));
	loadPipelineCache();
	openPipelineKeys();
	if(cacheDirty)
		savePipelineCache();
	curColorFormat = vkGlobals.colorFormat;
	curDepthFormat = vkGlobals.depthFormat;
	curSamples = 1;
	resetRenderState();
}

void
invalidateCmdState(void)
{
	// everything recorded so far has finished
	recordSerial++;
	lastCmd = VK_NULL_HANDLE;
}

void
beginFrameState(void)
{
	recordSerial++;
	ringHighWater = ringPos;
	sizeUniformRing();
	ringPos = 0;
	// the next texture pool is ready before the last one runs out
	if(spareTexPool == VK_NULL_HANDLE && texPoolUsed > SETS_PER_POOL*3/4)
		spareTexPool = createTexPool();
	if(cacheDirty && ++framesSinceSave >= PIPELINE_SAVE_FRAMES)
		savePipelineCache();
	// the offsets point into the previous frame's region
	stateDirty = 1;
	sceneDirty = 1;
	objectDirty = 1;
	userDirty = 1;
	lastObjectValid = 0;
	// the bones binding must always be valid: a zero block for non-skin shaders
	memset(allocUniform(sizeof(UniformBones), &dynOffsets[BINDING_BONES]), 0, sizeof(UniformBones));
	lastCmd = VK_NULL_HANDLE;
}

void
closeState(void)
{
	VkDevice dev = vkGlobals.device;
	deviceWaitIdle();
	savePipelineCache();
	if(keysFile){
		fclose(keysFile);
		keysFile = nil;
	}
	rwFree(pendingRecs);
	pendingRecs = nil;
	numPendingRecs = 0;
	destroyPipelines();
	vkDestroyPipelineCache(dev, pipelineCache, nil);
	pipelineCache = VK_NULL_HANDLE;
	for(int32 i = 0; i < numSamplers; i++)
		vkDestroySampler(dev, samplers[i].sampler, nil);
	rwFree(samplers);
	samplers = nil;
	numSamplers = 0;
	maxSamplers = 0;
	for(int i = 0; i < numTexPools; i++)
		vkDestroyDescriptorPool(dev, texPools[i], nil);
	rwFree(texPools);
	texPools = nil;
	numTexPools = 0;
	texPoolUsed = 0;
	vkDestroyDescriptorPool(dev, spareTexPool, nil);
	spareTexPool = VK_NULL_HANDLE;
	rwFree(texSets);
	texSets = nil;
	texSetEpoch++;
	numTexSets = maxTexSets = 0;
	freeTexSetEntry = -1;
	rwFree(texSetBuckets);
	texSetBuckets = nil;
	numTexSetBuckets = 0;
	rwFree(freeSets);
	freeSets = nil;
	numFreeSets = maxFreeSets = 0;
	memset(rasterCounts, 0, sizeof(rasterCounts));
	boundTexSet = VK_NULL_HANDLE;
	for(int i = 0; i < vkGlobals.numFrames; i++){
		vkDestroyDescriptorPool(dev, rings[i].pool, nil);
		vmaDestroyBuffer(vkGlobals.allocator, rings[i].buf, rings[i].alloc);
		rings[i] = UniformRing{};
	}
	vmaDestroyBuffer(vkGlobals.allocator, zeroBuffer, zeroAlloc);
	vkDestroyImageView(dev, whiteView, nil);
	vmaDestroyImage(vkGlobals.allocator, whiteImage, whiteAlloc);
	vkDestroyPipelineLayout(dev, pipelineLayout, nil);
	vkDestroyDescriptorSetLayout(dev, uniformSetLayout, nil);
	vkDestroyDescriptorSetLayout(dev, textureSetLayout, nil);
	lastCmd = VK_NULL_HANDLE;
}

}
}

#endif
