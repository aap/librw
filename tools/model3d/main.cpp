// model3d: load a .dff and some .txds and show them rotating
//
// usage: model3d [-skin] [-matfx] [-envtest] [-tint] [-msaa n] [-shot file.png] [-frames n] model.dff [tex.txd ...]
//   -skin    set up an HAnim hierarchy for skinned clumps and wobble a bone
//   -matfx   report matfx materials and use a neutral body colour for
//            GTA vehicle paint placeholders
//   -envtest force an env map (the material's own texture) on every material
//            of skinned atomics, to test skinned matfx
//   -tint    vulkan only: draw unskinned atomics with an application shader
//            pair and uniform (tint.frag), the example of vkshader.h
//   -msaa    multisampling level, samples of the window's camera
//   -shot    after -frames frames (default 60) write the frame and quit

#include <rw.h>
#include <skeleton.h>
#include <assert.h>
#include <string.h>
#include <stdlib.h>
#include <math.h>
#ifdef RW_VULKAN
#include <src/vk/rwvkpipe.h>
#endif

rw::EngineOpenParams engineOpenParams;
float FOV = 70.0f;

rw::RGBA BackgroundColor = { 64, 64, 96, 0 };

rw::World *World;
rw::Camera *Camera;
rw::Light *AmbientLight;
rw::Light *DirectLight;
rw::Clump *Clump;
rw::TexDictionary *Txd;
rw::HAnimHierarchy *Hierarchy;

rw::V3d Xaxis = { 1.0f, 0.0, 0.0f };
rw::V3d Yaxis = { 0.0f, 1.0, 0.0f };
rw::V3d Zaxis = { 0.0f, 0.0, 1.0f };

rw::Sphere ClumpSphere;
bool ZUp = true;
float Angle;
float Time;
int FrameCount;

// command line
const char *DffPath;
const char *TxdPaths[16];
int NumTxds;
bool UseSkin;
bool UseMatFX;
bool EnvTest;
bool UseTint;
const char *ShotPath;
int ShotFrames = 60;
int MsaaLevels = 0;

// GTA's frame names, just enough to read them
enum { ID_NODENAME = 0x0253F2FE };
static rw::int32 NodeNameOffset;
#define NODENAME(f) PLUGINOFFSET(char, f, NodeNameOffset)

static void*
createNodeName(void *object, rw::int32 offset, rw::int32)
{
	PLUGINOFFSET(char, object, offset)[0] = 0;
	return object;
}

static void*
copyNodeName(void *dst, void *src, rw::int32 offset, rw::int32)
{
	strncpy(PLUGINOFFSET(char, dst, offset), PLUGINOFFSET(char, src, offset), 24);
	return dst;
}

static rw::Stream*
readNodeName(rw::Stream *stream, rw::int32 len, void *object, rw::int32 offset, rw::int32)
{
	char *name = PLUGINOFFSET(char, object, offset);
	rw::int32 n = len < 23 ? len : 23;
	stream->read8(name, n);
	name[n] = 0;
	if(len > n)
		stream->seek(len - n);
	return stream;
}

static rw::Stream*
writeNodeName(rw::Stream *stream, rw::int32, void *, rw::int32, rw::int32)
{
	return stream;
}

static rw::int32
getSizeNodeName(void *, rw::int32, rw::int32)
{
	return 0;
}

void
registerNodeNamePlugin(void)
{
	NodeNameOffset = rw::Frame::registerPlugin(24, ID_NODENAME,
		createNodeName, nil, copyNodeName);
	rw::Frame::registerPluginStream(ID_NODENAME,
		readNodeName, writeNodeName, getSizeNodeName);
}

bool
ParseArgs(void)
{
	int i;
	for(i = 1; i < sk::args.argc; i++){
		const char *a = sk::args.argv[i];
		if(strcmp(a, "-skin") == 0)
			UseSkin = true;
		else if(strcmp(a, "-matfx") == 0)
			UseMatFX = true;
		else if(strcmp(a, "-envtest") == 0)
			EnvTest = true;
		else if(strcmp(a, "-tint") == 0)
			UseTint = true;
		else if(strcmp(a, "-msaa") == 0 && i+1 < sk::args.argc)
			MsaaLevels = atoi(sk::args.argv[++i]);
		else if(strcmp(a, "-shot") == 0 && i+1 < sk::args.argc)
			ShotPath = sk::args.argv[++i];
		else if(strcmp(a, "-frames") == 0 && i+1 < sk::args.argc)
			ShotFrames = atoi(sk::args.argv[++i]);
		else if(DffPath == nil)
			DffPath = a;
		else if(NumTxds < 16)
			TxdPaths[NumTxds++] = a;
	}
	if(DffPath == nil){
		printf("usage: model3d [-skin] [-matfx] [-envtest] [-tint] [-msaa n] [-shot file.png] [-frames n] model.dff [tex.txd ...]\n");
		return false;
	}
	return true;
}

// read all txds into one dictionary so the clump finds everything
bool
LoadTextures(void)
{
	int i;
	rw::StreamFile in;

	Txd = rw::TexDictionary::create();
	rw::TexDictionary::setCurrent(Txd);
	for(i = 0; i < NumTxds; i++){
		if(in.open(TxdPaths[i], "rb") == nil){
			printf("couldn't open %s\n", TxdPaths[i]);
			return false;
		}
		rw::TexDictionary *txd = nil;
		if(rw::findChunk(&in, rw::ID_TEXDICTIONARY, nil, nil))
			txd = rw::TexDictionary::streamRead(&in);
		in.close();
		if(txd == nil){
			printf("couldn't read %s\n", TxdPaths[i]);
			return false;
		}
		int n = 0;
		FORLIST(lnk, txd->textures){
			rw::Texture *tex = rw::Texture::fromDict(lnk);
			txd->remove(tex);
			// PC txds hold d3d rasters, the device can only use its own
			tex->raster = rw::Raster::convertTexToCurrentPlatform(tex->raster);
			Txd->add(tex);
			n++;
		}
		txd->destroy();
		printf("%s: %d textures\n", TxdPaths[i], n);
	}
	rw::TexDictionary::setCurrent(Txd);
	return true;
}

rw::Clump*
LoadClump(const char *path)
{
	rw::StreamFile in;
	rw::Clump *clump;

	if(in.open(path, "rb") == nil){
		printf("couldn't open %s\n", path);
		return nil;
	}
	clump = nil;
	if(rw::findChunk(&in, rw::ID_CLUMP, nil, nil))
		clump = rw::Clump::streamRead(&in);
	in.close();
	if(clump == nil)
		printf("couldn't read %s\n", path);
	return clump;
}

void
ComputeSphere(rw::Clump *clump)
{
	rw::BBox box;
	bool first = true;

	FORLIST(lnk, clump->atomics){
		rw::Atomic *a = rw::Atomic::fromClump(lnk);
		rw::Geometry *geo = a->geometry;
		rw::V3d *verts = geo->morphTargets[0].vertices;
		if(verts == nil)
			continue;
		// vehicle parts sit at their frames, skinned verts are in model space
		rw::Matrix *ltm = a->getFrame()->getLTM();
		bool skinned = rw::Skin::get(geo) != nil;
		// GTA's skinned peds are modelled y up
		if(skinned)
			ZUp = false;
		rw::int32 i;
		for(i = 0; i < geo->numVertices; i++){
			rw::V3d p = verts[i];
			if(!skinned)
				rw::V3d::transformPoints(&p, &p, 1, ltm);
			if(first){
				box.initialize(&p);
				first = false;
			}else
				box.addPoint(&p);
		}
	}
	if(first){
		ClumpSphere.center.x = ClumpSphere.center.y = ClumpSphere.center.z = 0.0f;
		ClumpSphere.radius = 1.0f;
		return;
	}
	ClumpSphere.center = scale(add(box.inf, box.sup), 0.5f);
	ClumpSphere.radius = length(sub(box.sup, box.inf))*0.5f;
	if(ClumpSphere.radius < 0.01f)
		ClumpSphere.radius = 1.0f;
}

static rw::Frame*
findHierarchyCB(rw::Frame *f, void *data)
{
	rw::HAnimData *hd = rw::HAnimData::get(f);
	if(hd->hierarchy){
		*(rw::HAnimHierarchy**)data = hd->hierarchy;
		return nil;
	}
	f->forAllChildren(findHierarchyCB, data);
	return *(rw::HAnimHierarchy**)data ? nil : f;
}

void
SetupSkin(rw::Clump *clump)
{
	rw::HAnimHierarchy *hier = nil;
	findHierarchyCB(clump->getFrame(), &hier);
	if(hier == nil){
		printf("-skin: no hierarchy in clump\n");
		return;
	}
	hier->attach();
	int n = 0;
	FORLIST(lnk, clump->atomics){
		rw::Atomic *a = rw::Atomic::fromClump(lnk);
		if(rw::Skin::get(a->geometry)){
			rw::Skin::setHierarchy(a, hier);
			n++;
		}
	}
	printf("-skin: %d nodes, %d skinned atomics\n", hier->numNodes, n);
	Hierarchy = hier;
}

// no animation, so take the bone matrices from the frames
void
UpdateSkin(void)
{
	rw::int32 i;
	if(Hierarchy == nil)
		return;
	// wobble one bone a bit so the skinning visibly does something
	rw::int32 bone = Hierarchy->numNodes > 4 ? 4 : Hierarchy->numNodes-1;
	rw::Frame *f = Hierarchy->nodeInfo[bone].frame;
	if(f){
		static float last;
		float a = sinf(Time*3.0f)*30.0f;
		f->rotate(&Zaxis, a - last, rw::COMBINEPRECONCAT);
		last = a;
	}
	for(i = 0; i < Hierarchy->numNodes; i++)
		if(Hierarchy->nodeInfo[i].frame)
			Hierarchy->matrices[i] = *Hierarchy->nodeInfo[i].frame->getLTM();
}

static rw::Material*
setupMaterialCB(rw::Material *m, void *data)
{
	int *numEnv = (int*)data;
	rw::uint32 fx = rw::MatFX::getEffects(m);
	if(fx == rw::MatFX::ENVMAP || fx == rw::MatFX::BUMPENVMAP)
		(*numEnv)++;
	// GTA paints these at runtime, make them look like a car
	rw::RGBA *c = &m->color;
	if((c->red == 60 && c->green == 255 && c->blue == 0) ||
	   (c->red == 255 && c->green == 0 && c->blue == 175)){
		c->red = 160; c->green = 30; c->blue = 30;
	}else if((c->red == 255 && c->green == 175 && c->blue == 0) ||
	   (c->red == 0 && c->green == 255 && c->blue == 255) ||
	   (c->red == 255 && c->green == 0 && c->blue == 255)){
		c->red = 200; c->green = 200; c->blue = 200;
	}
	return m;
}

void
SetupMatFX(rw::Clump *clump)
{
	int numEnv = 0;
	int numFx = 0;
	FORLIST(lnk, clump->atomics){
		rw::Atomic *a = rw::Atomic::fromClump(lnk);
		if(rw::MatFX::getEffects(a))
			numFx++;
		rw::Geometry *geo = a->geometry;
		for(rw::int32 i = 0; i < geo->matList.numMaterials; i++)
			setupMaterialCB(geo->matList.materials[i], &numEnv);
	}
	printf("-matfx: %d matfx atomics, %d env map materials\n", numFx, numEnv);
}

// force env mapping on skinned atomics
void
SetupEnvTest(rw::Clump *clump)
{
	int n = 0;
	FORLIST(lnk, clump->atomics){
		rw::Atomic *a = rw::Atomic::fromClump(lnk);
		rw::Geometry *geo = a->geometry;
		if(rw::Skin::get(geo) == nil)
			continue;
		for(rw::int32 i = 0; i < geo->matList.numMaterials; i++){
			rw::Material *m = geo->matList.materials[i];
			rw::MatFX::setEffects(m, rw::MatFX::ENVMAP);
			rw::MatFX *fx = rw::MatFX::get(m);
			fx->setEnvTexture(m->texture);
			fx->setEnvCoefficient(0.5f);
		}
		// enableEffects sets the matfx pipeline, the skin one has to stay
		rw::MatFX::enableEffects(a);
		rw::Skin::setPipeline(a, 1);
		n++;
	}
	printf("-envtest: env map on %d skinned atomics\n", n);
}

#ifdef RW_VULKAN
// an application pipeline: the default render cb with its own shaders and a
// tint uniform, like the game's gl3 custom pipelines
namespace tint {
using namespace rw;

#include "tint_vert.spv.inc"
#include "tint_fullLight_vert.spv.inc"
#include "tint_frag.spv.inc"
#include "tint_noAT_frag.spv.inc"

vk::Shader *shader, *shaderNoAT, *shaderFullLight, *shaderFullLightNoAT;
int32 u_tint;
vk::ObjPipeline *pipe;

void
renderCB(Atomic *atomic, vk::InstanceDataHeader *header)
{
	uint32 flags = atomic->geometry->flags;
	vk::setWorldMatrix(atomic->getFrame()->getLTM());
	int32 vsBits = vk::lightingCB(atomic);

	vk::setupVertexInput(header);

	vk::InstanceData *inst = header->inst;
	for(uint32 i = 0; i < header->numMeshes; i++, inst++){
		Material *m = inst->material;
		vk::setMaterial(flags, m->color, m->surfaceProps);
		vk::setTexture(0, m->texture);
		SetRenderState(VERTEXALPHA, inst->vertexAlpha || m->color.alpha != 0xFF);

		// a different tint per mesh
		static float tints[3][4] = {
			{ 1.0f, 0.4f, 0.4f, 1.0f },
			{ 0.4f, 1.0f, 0.4f, 1.0f },
			{ 0.4f, 0.4f, 1.0f, 1.0f },
		};
		vk::setUniform(u_tint, tints[i%3]);

		if((vsBits & vk::VSLIGHT_MASK) == 0){
			if(vk::getAlphaTest())
				shader->use();
			else
				shaderNoAT->use();
		}else{
			if(vk::getAlphaTest())
				shaderFullLight->use();
			else
				shaderFullLightNoAT->use();
		}
		vk::drawInst(header, inst);
	}
	vk::teardownVertexInput(header);
}

bool
open(void)
{
	u_tint = vk::registerUniform("u_tint", vk::UNIFORM_VEC4);
	shader = vk::Shader::create(tint_vert_spv, sizeof(tint_vert_spv), tint_frag_spv, sizeof(tint_frag_spv));
	shaderNoAT = vk::Shader::create(tint_vert_spv, sizeof(tint_vert_spv), tint_noAT_frag_spv, sizeof(tint_noAT_frag_spv));
	shaderFullLight = vk::Shader::create(tint_fullLight_vert_spv, sizeof(tint_fullLight_vert_spv),
		tint_frag_spv, sizeof(tint_frag_spv));
	shaderFullLightNoAT = vk::Shader::create(tint_fullLight_vert_spv, sizeof(tint_fullLight_vert_spv),
		tint_noAT_frag_spv, sizeof(tint_noAT_frag_spv));
	if(u_tint < 0 || shader == nil || shaderNoAT == nil || shaderFullLight == nil || shaderFullLightNoAT == nil)
		return false;
	pipe = vk::ObjPipeline::create();
	pipe->instanceCB = vk::defaultInstanceCB;
	pipe->uninstanceCB = vk::defaultUninstanceCB;
	pipe->renderCB = renderCB;
	return true;
}

void
close(void)
{
	vk::Shader **shaders[] = { &shader, &shaderNoAT, &shaderFullLight, &shaderFullLightNoAT };
	for(vk::Shader **s : shaders)
		if(*s){
			(*s)->destroy();
			*s = nil;
		}
	if(pipe){
		pipe->destroy();
		pipe = nil;
	}
}
}

void
SetupTint(rw::Clump *clump)
{
	if(!tint::open()){
		printf("-tint: couldn't make the shaders\n");
		return;
	}
	int n = 0;
	FORLIST(lnk, clump->atomics){
		rw::Atomic *a = rw::Atomic::fromClump(lnk);
		if(rw::Skin::get(a->geometry))
			continue;
		a->pipeline = tint::pipe;
		n++;
	}
	printf("-tint: %d atomics\n", n);
}
#endif

// GTA vehicles have damaged and lod parts as well, hide them
void
HideExtraAtomics(rw::Clump *clump)
{
	FORLIST(lnk, clump->atomics){
		rw::Atomic *a = rw::Atomic::fromClump(lnk);
		const char *name = NODENAME(a->getFrame());
		if(name[0] && (strstr(name, "_dam") || strstr(name, "_vlo") || strstr(name, "_lo")))
			a->setFlags(0);
	}
}

void
UpdateClumpFrame(void)
{
	rw::Frame *f = Clump->getFrame();
	rw::V3d pos = scale(ClumpSphere.center, -1.0f);
	f->translate(&pos, rw::COMBINEREPLACE);
	// GTA is z up, the camera is y up
	if(ZUp)
		f->rotate(&Xaxis, -90.0f, rw::COMBINEPOSTCONCAT);
	f->rotate(&Yaxis, Angle, rw::COMBINEPOSTCONCAT);
}

rw::Camera*
CreateCamera(rw::World *world)
{
	rw::Camera *camera;
	camera = sk::CameraCreate(sk::globals.width, sk::globals.height, 1);
	assert(camera);
	camera->setNearPlane(0.05f);
	camera->setFarPlane(1000.0f);
	camera->setFOV(FOV, (float)sk::globals.width/sk::globals.height);
	world->addCamera(camera);
	return camera;
}

void
PlaceCamera(void)
{
	float dist = ClumpSphere.radius / tanf(FOV*0.5f*M_PI/180.0f) * 1.5f;
	rw::V3d pos = { 0.0f, ClumpSphere.radius*0.3f, -dist };
	rw::Frame *f = Camera->getFrame();
	f->rotate(&Xaxis, 10.0f, rw::COMBINEREPLACE);
	f->translate(&pos, rw::COMBINEPOSTCONCAT);
	Camera->setFarPlane(dist + ClumpSphere.radius*4.0f);
}

void
CreateLights(rw::World *world)
{
	AmbientLight = rw::Light::create(rw::Light::AMBIENT);
	AmbientLight->setColor(0.3f, 0.3f, 0.3f);
	world->addLight(AmbientLight);

	DirectLight = rw::Light::create(rw::Light::DIRECTIONAL);
	DirectLight->setColor(1.0f, 1.0f, 0.9f);
	rw::Frame *f = rw::Frame::create();
	DirectLight->setFrame(f);
	f->rotate(&Xaxis, 40.0f, rw::COMBINEREPLACE);
	f->rotate(&Yaxis, 30.0f, rw::COMBINEPOSTCONCAT);
	world->addLight(DirectLight);
}

void
Initialize(void)
{
	// output goes to a pipe most of the time
	setvbuf(stdout, nil, _IONBF, 0);
#ifdef _WIN32
	// asserts to stderr instead of a message box nobody sees
	_set_error_mode(_OUT_TO_STDERR);
#endif
	sk::globals.windowtitle = "model3d";
	sk::globals.width = 1280;
	sk::globals.height = 800;
	sk::globals.quit = 0;
}

bool
Initialize3D(void)
{
	if(!ParseArgs())
		return false;
	if(!sk::InitRW())
		return false;
	if(MsaaLevels){
		rw::Engine::setMultiSamplingLevels(MsaaLevels);
		printf("msaa: %d of max %d\n", rw::Engine::getMultiSamplingLevels(),
			rw::Engine::getMaxMultiSamplingLevels());
	}

	rw::BBox bb;
	bb.inf.x = bb.inf.y = bb.inf.z = -1000.0f;
	bb.sup.x = bb.sup.y = bb.sup.z = 1000.0f;
	World = rw::World::create(&bb);

	CreateLights(World);
	Camera = CreateCamera(World);

	if(!LoadTextures())
		return false;
	Clump = LoadClump(DffPath);
	if(Clump == nil)
		return false;
	printf("%s: %d atomics\n", DffPath, Clump->countAtomics());

	if(UseSkin)
		SetupSkin(Clump);
	if(UseMatFX)
		SetupMatFX(Clump);
	if(EnvTest)
		SetupEnvTest(Clump);
#ifdef RW_VULKAN
	if(UseTint)
		SetupTint(Clump);
#endif
	HideExtraAtomics(Clump);

	ComputeSphere(Clump);
	printf("sphere %g %g %g r %g\n", ClumpSphere.center.x, ClumpSphere.center.y,
		ClumpSphere.center.z, ClumpSphere.radius);
	UpdateClumpFrame();
	World->addClump(Clump);
	PlaceCamera();

	return true;
}

void
Terminate3D(void)
{
	if(Clump){
		World->removeClump(Clump);
		Clump->destroy();
		Clump = nil;
	}
#ifdef RW_VULKAN
	tint::close();
#endif
	if(Camera){
		World->removeCamera(Camera);
		sk::CameraDestroy(Camera);
		Camera = nil;
	}
	if(DirectLight){
		World->removeLight(DirectLight);
		rw::Frame *f = DirectLight->getFrame();
		DirectLight->destroy();
		f->destroy();
		DirectLight = nil;
	}
	if(AmbientLight){
		World->removeLight(AmbientLight);
		AmbientLight->destroy();
		AmbientLight = nil;
	}
	if(Txd){
		rw::TexDictionary::setCurrent(nil);
		Txd->destroy();
		Txd = nil;
	}
	if(World){
		World->destroy();
		World = nil;
	}
	sk::TerminateRW();
}

bool
attachPlugins(void)
{
	rw::ps2::registerPDSPlugin(40);
	rw::ps2::registerPluginPDSPipes();

	rw::registerMeshPlugin();
	rw::registerNativeDataPlugin();
	rw::registerAtomicRightsPlugin();
	rw::registerMaterialRightsPlugin();
	rw::xbox::registerVertexFormatPlugin();
	rw::registerSkinPlugin();
	rw::registerUserDataPlugin();
	rw::registerHAnimPlugin();
	registerNodeNamePlugin();
	rw::registerMatFXPlugin();
	rw::registerUVAnimPlugin();
	rw::ps2::registerADCPlugin();
	return true;
}

void
TakeScreenshot(void)
{
	rw::Raster *ras = Camera->frameBuffer;
	rw::Image *img = ras->toImage();
	if(img == nil){
		printf("screenshot failed\n");
		return;
	}
	rw::writePNG(img, ShotPath);
	img->destroy();
	printf("wrote %s\n", ShotPath);
}

void
Render(void)
{
	Camera->clear(&BackgroundColor, rw::Camera::CLEARIMAGE|rw::Camera::CLEARZ);
	Camera->beginUpdate();
	World->render();
	Camera->endUpdate();

	FrameCount++;
	if(ShotPath && FrameCount == ShotFrames){
		TakeScreenshot();
		sk::globals.quit = 1;
	}

	Camera->showRaster(0);
}

void
Idle(float timeDelta)
{
	// fixed step when shooting so the picture is reproducible
	if(ShotPath)
		timeDelta = 1.0f/60.0f;
	Time += timeDelta;
	Angle += timeDelta*30.0f;
	UpdateClumpFrame();
	UpdateSkin();
	Render();
}

sk::EventStatus
AppEventHandler(sk::Event e, void *param)
{
	using namespace sk;
	Rect *r;

	switch(e){
	case INITIALIZE:
		Initialize();
		return EVENTPROCESSED;
	case RWINITIALIZE:
		return Initialize3D() ? EVENTPROCESSED : EVENTERROR;
	case RWTERMINATE:
		Terminate3D();
		return EVENTPROCESSED;
	case PLUGINATTACH:
		return attachPlugins() ? EVENTPROCESSED : EVENTERROR;
	case KEYDOWN:
		if(*(int*)param == KEY_ESC)
			sk::globals.quit = 1;
		return EVENTPROCESSED;
	case RESIZE:
		r = (Rect*)param;
		if(r->w == 0) r->w = 1;
		if(r->h == 0) r->h = 1;

		sk::globals.width = r->w;
		sk::globals.height = r->h;
		if(::Camera){
			sk::CameraSize(::Camera, r);
			::Camera->setFOV(FOV, (float)sk::globals.width/sk::globals.height);
		}
		break;
	case IDLE:
		Idle(*(float*)param);
		return EVENTPROCESSED;
	}
	return sk::EVENTNOTPROCESSED;
}
