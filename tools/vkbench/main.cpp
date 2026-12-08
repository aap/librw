#include <rw.h>
#include <skeleton.h>
#include <assert.h>
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <chrono>

// CPU benchmark modelled on gta sa: thousands of small atomics per frame,
// each with its own texture and world matrix, some alpha blended,
// plus a few im2d quads. vsync is off.
// -stream n creates, draws and destroys n mipmapped textures and boxes every frame
//	vkbench [-objects n] [-frames n] [-warmup n] [-alpha percent] [-stream n] [-o file]

using namespace rw;

rw::EngineOpenParams engineOpenParams;

RGBA BackgroundColor = { 64, 64, 64, 0 };

Camera *MainCamera;
World *TheWorld;
Light *Ambient, *Direct;

int NumObjects = 2000;
int NumBenchFrames = 500;
int NumWarmup = 20;
int AlphaPercent = 10;
int NumStream;
const char *OutFile;

Atomic **Objects;
bool *IsAlpha;
Texture **Textures;
Texture *QuadTex;
float Angle;

// timing, all in microseconds
enum {
	SECT_FRAME,	// whole frame
	SECT_UPDATE,	// frame matrix updates
	SECT_OPAQUE,	// opaque atomics
	SECT_ALPHA,	// alpha atomics
	SECT_IM2D,
	SECT_STREAM,	// streamed textures and boxes
	SECT_END,	// endUpdate
	SECT_SHOW,	// showRaster
	NUMSECTS
};
const char *sectNames[NUMSECTS] = {
	"frame", "update", "opaque", "alpha", "im2d", "stream", "endUpdate", "showRaster"
};
struct Stat
{
	double sum, min, max;
};
Stat Stats[NUMSECTS];
int NumFrames;
int NumMeasured;

static double
now(void)
{
	using namespace std::chrono;
	return duration<double, std::micro>(steady_clock::now().time_since_epoch()).count();
}

static void
addStat(int s, double t)
{
	Stat *st = &Stats[s];
	if(NumMeasured == 0){
		st->min = t;
		st->max = t;
	}else{
		if(t < st->min) st->min = t;
		if(t > st->max) st->max = t;
	}
	st->sum += t;
}

static Texture*
makeTexture(int n)
{
	Image *img = Image::create(16, 16, 32);
	img->allocate();
	uint8 r = (n*67)&0xFF, g = (n*131)&0xFF, b = (n*29)&0xFF;
	for(int y = 0; y < 16; y++)
		for(int x = 0; x < 16; x++){
			uint8 *p = &img->pixels[y*img->stride + x*4];
			bool on = ((x>>2) ^ (y>>2)) & 1;
			p[0] = on ? r : 255-r;
			p[1] = on ? g : 255-g;
			p[2] = on ? b : 255-b;
			p[3] = 255;
		}
	Raster *ras = Raster::createFromImage(img);
	img->destroy();
	Texture *tex = Texture::create(ras);
	tex->setFilter(Texture::LINEAR);
	return tex;
}

// 64x64 with all levels, odd ones written level by level, even ones mipmapped by the driver
static Texture*
makeStreamTexture(int n)
{
	int32 format = Raster::C8888 | Raster::MIPMAP;
	if(n & 1)
		format |= Raster::AUTOMIPMAP;
	Raster *ras = Raster::create(64, 64, 32, format | Raster::TEXTURE);
	int32 numLevels = ras->getNumLevels();
	// level 0 is written again at the end, both writes go out in one upload
	for(int32 i = 0; i <= numLevels; i++){
		int32 l = i % numLevels;
		uint8 *px = ras->lock(l, Raster::LOCKWRITE|Raster::LOCKNOFETCH);
		for(int32 y = 0; y < ras->height; y++)
			for(int32 x = 0; x < ras->width; x++){
				uint8 *p = &px[y*ras->stride + x*4];
				p[0] = (x*4 + n)&0xFF;
				p[1] = (y*4 + l*32)&0xFF;
				p[2] = (n*29)&0xFF;
				p[3] = 255;
			}
		ras->unlock(l);
	}
	Texture *tex = Texture::create(ras);
	tex->setFilter(Texture::LINEARMIPLINEAR);
	return tex;
}

// small box, 24 verts 12 tris
static Atomic*
makeBox(Texture *tex, uint8 alpha)
{
	static float faces[6][3] = {
		{ 1, 0, 0 }, { -1, 0, 0 }, { 0, 1, 0 }, { 0, -1, 0 }, { 0, 0, 1 }, { 0, 0, -1 }
	};
	Geometry *geo = Geometry::create(24, 12, Geometry::TRISTRIP | Geometry::POSITIONS |
		Geometry::NORMALS | Geometry::TEXTURED | Geometry::LIGHT | Geometry::MODULATE);
	V3d *verts = geo->morphTargets[0].vertices;
	V3d *norms = geo->morphTargets[0].normals;
	TexCoords *tc = geo->texCoords[0];
	for(int f = 0; f < 6; f++){
		V3d n = { faces[f][0], faces[f][1], faces[f][2] };
		V3d a = n.x != 0.0f ? V3d{0, 1, 0} : V3d{1, 0, 0};
		V3d b = cross(n, a);
		for(int i = 0; i < 4; i++){
			float s = (i & 1) ? 1.0f : -1.0f;
			float t = (i & 2) ? 1.0f : -1.0f;
			verts[f*4+i] = scale(add(n, add(scale(a, s), scale(b, t))), 0.4f);
			norms[f*4+i] = n;
			tc[f*4+i].u = (s+1.0f)/2.0f;
			tc[f*4+i].v = (t+1.0f)/2.0f;
		}
		Triangle *tri = &geo->triangles[f*2];
		tri[0].v[0] = f*4+0; tri[0].v[1] = f*4+1; tri[0].v[2] = f*4+2; tri[0].matId = 0;
		tri[1].v[0] = f*4+2; tri[1].v[1] = f*4+1; tri[1].v[2] = f*4+3; tri[1].matId = 0;
	}
	Material *mat = Material::create();
	mat->setTexture(tex);
	mat->color = makeRGBA(255, 255, 255, alpha);
	geo->matList.appendMaterial(mat);
	mat->destroy();
	geo->calculateBoundingSphere();
	geo->buildMeshes();

	Atomic *atomic = Atomic::create();
	atomic->setGeometry(geo, 0);
	geo->destroy();
	atomic->setFrame(Frame::create());
	return atomic;
}

void
Initialize(void)
{
	sk::globals.windowtitle = "librw bench";
	sk::globals.width = 1280;
	sk::globals.height = 720;
	sk::globals.quit = 0;
	for(int i = 1; i < sk::args.argc; i++){
		const char *a = sk::args.argv[i];
		bool more = i+1 < sk::args.argc;
		if(strcmp(a, "-objects") == 0 && more)
			NumObjects = atoi(sk::args.argv[++i]);
		else if(strcmp(a, "-frames") == 0 && more)
			NumBenchFrames = atoi(sk::args.argv[++i]);
		else if(strcmp(a, "-warmup") == 0 && more)
			NumWarmup = atoi(sk::args.argv[++i]);
		else if(strcmp(a, "-alpha") == 0 && more)
			AlphaPercent = atoi(sk::args.argv[++i]);
		else if(strcmp(a, "-stream") == 0 && more)
			NumStream = atoi(sk::args.argv[++i]);
		else if(strcmp(a, "-o") == 0 && more)
			OutFile = sk::args.argv[++i];
	}
	if(NumObjects < 1) NumObjects = 1;
	if(NumBenchFrames < 1) NumBenchFrames = 1;
}

bool
Initialize3D(void)
{
	if(!sk::InitRW())
		return false;

	MainCamera = sk::CameraCreate(sk::globals.width, sk::globals.height, 1);
	MainCamera->setNearPlane(0.1f);
	MainCamera->setFarPlane(500.0f);

	TheWorld = World::create();
	Ambient = Light::create(Light::AMBIENT);
	Ambient->setColor(0.3f, 0.3f, 0.3f);
	TheWorld->addLight(Ambient);
	Direct = Light::create(Light::DIRECTIONAL);
	Direct->setColor(0.9f, 0.9f, 0.9f);
	Direct->setFrame(Frame::create());
	V3d xaxis = { 1.0f, 0.0f, 0.0f };
	V3d yaxis = { 0.0f, 1.0f, 0.0f };
	Direct->getFrame()->rotate(&xaxis, 30.0f, COMBINEREPLACE);
	Direct->getFrame()->rotate(&yaxis, 40.0f, COMBINEPOSTCONCAT);
	TheWorld->addLight(Direct);
	TheWorld->addCamera(MainCamera);

	// lay the boxes out on a grid that fills the view
	Objects = rwNewT(Atomic*, NumObjects, 0);
	Textures = rwNewT(Texture*, NumObjects, 0);
	IsAlpha = rwNewT(bool, NumObjects, 0);
	int side = 1;
	while(side*side < NumObjects)
		side++;
	float dist = side*1.2f;
	for(int i = 0; i < NumObjects; i++){
		Textures[i] = makeTexture(i);
		IsAlpha[i] = (i*100/NumObjects) < AlphaPercent;
		Objects[i] = makeBox(Textures[i], IsAlpha[i] ? 128 : 255);
		V3d pos = { (i%side - side/2.0f)*1.0f, (i/side - side/2.0f)*1.0f, 0.0f };
		Objects[i]->getFrame()->translate(&pos, COMBINEREPLACE);
	}
	QuadTex = makeTexture(12345);

	V3d pos = { 0.0f, 0.0f, -dist };
	MainCamera->getFrame()->translate(&pos, COMBINEREPLACE);
	return true;
}

void
Terminate3D(void)
{
	for(int i = 0; i < NumObjects; i++){
		Objects[i]->getFrame()->destroy();
		Objects[i]->destroy();
		Textures[i]->destroy();
	}
	rwFree(Objects);
	rwFree(Textures);
	rwFree(IsAlpha);
	QuadTex->destroy();
	TheWorld->removeCamera(MainCamera);
	TheWorld->removeLight(Direct);
	TheWorld->removeLight(Ambient);
	Direct->getFrame()->destroy();
	Direct->destroy();
	Ambient->destroy();
	TheWorld->destroy();
	sk::CameraDestroy(MainCamera);
	sk::TerminateRW();
}

bool
attachPlugins(void)
{
	rw::registerMeshPlugin();
	rw::registerNativeDataPlugin();
	rw::registerAtomicRightsPlugin();
	rw::registerMaterialRightsPlugin();
	rw::registerSkinPlugin();
	rw::registerUserDataPlugin();
	rw::registerHAnimPlugin();
	rw::registerMatFXPlugin();
	rw::registerUVAnimPlugin();
	return true;
}

static void
drawQuad2D(Camera *cam, float x, float y, float w, float h, Texture *tex, RGBA col)
{
	static uint16 indices[6] = { 0, 1, 2, 2, 1, 3 };
	RWDEVICE::Im2DVertex v[4];
	float recipZ = 1.0f/cam->nearPlane;
	for(int i = 0; i < 4; i++){
		float u = (i & 1) ? 1.0f : 0.0f;
		float t = (i & 2) ? 1.0f : 0.0f;
		v[i].setScreenX(x + u*w);
		v[i].setScreenY(y + t*h);
		v[i].setScreenZ(im2d::GetNearZ());
		v[i].setCameraZ(cam->nearPlane);
		v[i].setRecipCameraZ(recipZ);
		v[i].setColor(col.red, col.green, col.blue, col.alpha);
		v[i].setU(u, recipZ);
		v[i].setV(t, recipZ);
	}
	SetRenderStatePtr(TEXTURERASTER, tex ? tex->raster : nil);
	SetRenderState(TEXTUREFILTER, Texture::LINEAR);
	SetRenderState(VERTEXALPHA, 1);
	im2d::RenderIndexedPrimitive(PRIMTYPETRILIST, v, 4, indices, 6);
}

static void
report(FILE *f)
{
	int n = NumMeasured;
	fprintf(f, "vkbench: %d objects (%d%% alpha), %d streamed, %d frames (+%d warmup)\n",
		NumObjects, AlphaPercent, NumStream, n, NumWarmup);
	fprintf(f, "%-12s %10s %10s %10s\n", "section", "avg us", "min us", "max us");
	for(int s = 0; s < NUMSECTS; s++)
		fprintf(f, "%-12s %10.1f %10.1f %10.1f\n", sectNames[s],
			Stats[s].sum/n, Stats[s].min, Stats[s].max);
	double objs = (Stats[SECT_OPAQUE].sum + Stats[SECT_ALPHA].sum)/n;
	fprintf(f, "per object: %.3f us render, %.3f us frame/object\n",
		objs/NumObjects, Stats[SECT_FRAME].sum/n/NumObjects);
	fprintf(f, "avg fps (cpu): %.1f\n", 1000000.0/(Stats[SECT_FRAME].sum/n));
}

void
Render(float timeDelta)
{
	static RGBA white = { 255, 255, 255, 255 };
	static RGBA half = { 255, 255, 255, 160 };
	double t[NUMSECTS+1];
	int i;

	Angle += 1.0f;

	t[0] = now();
	// spin every 8th object so some matrices change each frame
	V3d axis = { 1.0f, 1.0f, 0.0f };
	for(i = 0; i < NumObjects; i += 8){
		Frame *f = Objects[i]->getFrame();
		V3d pos = f->matrix.pos;
		f->rotate(&axis, Angle, COMBINEREPLACE);
		f->translate(&pos, COMBINEPOSTCONCAT);
	}
	t[1] = now();

	MainCamera->clear(&BackgroundColor, Camera::CLEARIMAGE|Camera::CLEARZ);
	MainCamera->beginUpdate();
	SetRenderState(FOGENABLE, 0);

	double t2 = now();
	for(i = 0; i < NumObjects; i++)
		if(!IsAlpha[i])
			Objects[i]->render();
	t[2] = now();
	SetRenderState(ZWRITEENABLE, 0);
	for(i = 0; i < NumObjects; i++)
		if(IsAlpha[i])
			Objects[i]->render();
	SetRenderState(ZWRITEENABLE, 1);
	t[3] = now();

	for(i = 0; i < 4; i++)
		drawQuad2D(MainCamera, 20.0f + i*80.0f, 20.0f, 64.0f, 64.0f,
			i & 1 ? nil : QuadTex, i & 2 ? half : white);
	t[4] = now();
	// textures and geometry that live for one frame
	for(i = 0; i < NumStream; i++){
		Texture *tex = makeStreamTexture(NumFrames*NumStream + i);
		Atomic *a = makeBox(tex, 255);
		V3d pos = { (i%8 - 4.0f)*1.0f, (i/8%8 - 4.0f)*1.0f, -2.0f };
		a->getFrame()->translate(&pos, COMBINEREPLACE);
		a->render();
		a->getFrame()->destroy();
		a->destroy();
		tex->destroy();
	}
	t[5] = now();
	MainCamera->endUpdate();
	t[6] = now();
	MainCamera->showRaster(0);	// no vsync
	t[7] = now();

	NumFrames++;
	if(NumFrames > NumWarmup){
		addStat(SECT_FRAME, t[7] - t[0]);
		addStat(SECT_UPDATE, t[1] - t[0]);
		addStat(SECT_OPAQUE, t[2] - t2);
		addStat(SECT_ALPHA, t[3] - t[2]);
		addStat(SECT_IM2D, t[4] - t[3]);
		addStat(SECT_STREAM, t[5] - t[4]);
		addStat(SECT_END, t[6] - t[5]);
		addStat(SECT_SHOW, t[7] - t[6]);
		NumMeasured++;
	}
	if(NumMeasured >= NumBenchFrames){
		report(stdout);
		fflush(stdout);
		if(OutFile){
			FILE *f = fopen(OutFile, "w");
			if(f){
				report(f);
				fclose(f);
			}
		}
		sk::globals.quit = 1;
	}
}

void
KeyDown(int key)
{
	if(key == sk::KEY_ESC)
		sk::globals.quit = 1;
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
		KeyDown(*(int*)param);
		return EVENTPROCESSED;
	case RESIZE:
		r = (Rect*)param;
		if(r->w == 0) r->w = 1;
		if(r->h == 0) r->h = 1;
		sk::globals.width = r->w;
		sk::globals.height = r->h;
		if(MainCamera)
			sk::CameraSize(MainCamera, r, 0.5f, 4.0f/3.0f);
		break;
	case IDLE:
		Render(*(float*)param);
		return EVENTPROCESSED;
	}
	return sk::EVENTNOTPROCESSED;
}
