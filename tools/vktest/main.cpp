#include <rw.h>
#include <skeleton.h>
#include <assert.h>
#include <string.h>
#include <stdlib.h>

// draws a bit of everything the driver does: im2d, im3d, an atomic,
// a camera texture and text. with -shot file.png it saves the frame and quits.

using namespace rw;

rw::EngineOpenParams engineOpenParams;

RGBA ForegroundColor = { 200, 200, 200, 255 };
RGBA BackgroundColor = { 64, 64, 64, 0 };

Camera *MainCamera;
Camera *TexCamera;
Charset *Font;
World *TheWorld;
Light *Ambient, *Direct;
Atomic *Cube, *EnvCube;
Texture *Checker, *Gradient;
Texture *RenderTex;

int NumFrames;
const char *ShotFile;
int ShotFrame = 10;
float Angle;

static Texture*
makeChecker(void)
{
	Image *img = Image::create(64, 64, 32);
	img->allocate();
	for(int y = 0; y < 64; y++)
		for(int x = 0; x < 64; x++){
			uint8 *p = &img->pixels[y*img->stride + x*4];
			bool on = ((x>>3) ^ (y>>3)) & 1;
			p[0] = on ? 255 : 40;
			p[1] = on ? 200 : 40;
			p[2] = on ? 0 : 160;
			p[3] = 255;
		}
	Raster *ras = Raster::createFromImage(img);
	img->destroy();
	Texture *tex = Texture::create(ras);
	tex->setFilter(Texture::LINEAR);
	return tex;
}

static Texture*
makeGradient(void)
{
	Image *img = Image::create(64, 64, 32);
	img->allocate();
	for(int y = 0; y < 64; y++)
		for(int x = 0; x < 64; x++){
			uint8 *p = &img->pixels[y*img->stride + x*4];
			p[0] = x*4;
			p[1] = 128;
			p[2] = y*4;
			p[3] = 255;
		}
	Raster *ras = Raster::createFromImage(img);
	img->destroy();
	Texture *tex = Texture::create(ras);
	tex->setFilter(Texture::LINEAR);
	return tex;
}

static Atomic*
makeCube(Texture *tex)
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
			verts[f*4+i] = add(n, add(scale(a, s), scale(b, t)));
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
	mat->color = makeRGBA(255, 255, 255, 255);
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
	sk::globals.windowtitle = "librw vulkan test";
	sk::globals.width = 1280;
	sk::globals.height = 800;
	sk::globals.quit = 0;
	for(int i = 1; i < sk::args.argc; i++){
		if(strcmp(sk::args.argv[i], "-shot") == 0 && i+1 < sk::args.argc)
			ShotFile = sk::args.argv[++i];
		else if(strcmp(sk::args.argv[i], "-frames") == 0 && i+1 < sk::args.argc)
			ShotFrame = atoi(sk::args.argv[++i]);
	}
}

bool
Initialize3D(void)
{
	if(!sk::InitRW())
		return false;

	Font = Charset::create(&ForegroundColor, &BackgroundColor);

	MainCamera = sk::CameraCreate(sk::globals.width, sk::globals.height, 1);
	MainCamera->setNearPlane(0.1f);
	MainCamera->setFarPlane(100.0f);
	MainCamera->fogPlane = 5.0f;

	// render target with its own z buffer
	TexCamera = Camera::create();
	TexCamera->frameBuffer = Raster::create(256, 256, 32, Raster::CAMERATEXTURE);
	TexCamera->zBuffer = Raster::create(256, 256, 0, Raster::ZBUFFER);
	TexCamera->setFrame(Frame::create());
	TexCamera->setNearPlane(0.1f);
	TexCamera->setFarPlane(100.0f);
	RenderTex = Texture::create(TexCamera->frameBuffer);
	RenderTex->setFilter(Texture::LINEAR);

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
	TheWorld->addCamera(TexCamera);

	Checker = makeChecker();
	Cube = makeCube(Checker);

	// matfx environment map
	Gradient = makeGradient();
	EnvCube = makeCube(Checker);
	Material *mat = EnvCube->geometry->matList.materials[0];
	MatFX::setEffects(mat, MatFX::ENVMAP);
	MatFX *fx = MatFX::get(mat);
	fx->setEnvTexture(Gradient);
	fx->setEnvCoefficient(0.8f);
	MatFX::enableEffects(EnvCube);

	V3d pos = { 0.0f, 0.0f, -6.0f };
	MainCamera->getFrame()->translate(&pos, COMBINEREPLACE);
	TexCamera->getFrame()->translate(&pos, COMBINEREPLACE);
	return true;
}

void
Terminate3D(void)
{
	Cube->getFrame()->destroy();
	Cube->destroy();
	EnvCube->getFrame()->destroy();
	EnvCube->destroy();
	Checker->destroy();
	Gradient->destroy();
	TheWorld->removeCamera(TexCamera);
	TheWorld->removeCamera(MainCamera);
	TheWorld->removeLight(Direct);
	TheWorld->removeLight(Ambient);
	Direct->getFrame()->destroy();
	Direct->destroy();
	Ambient->destroy();
	TheWorld->destroy();
	RenderTex->raster = nil;
	RenderTex->destroy();
	TexCamera->frameBuffer->destroy();
	TexCamera->zBuffer->destroy();
	TexCamera->getFrame()->destroy();
	TexCamera->destroy();
	sk::CameraDestroy(MainCamera);
	Font->destroy();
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
drawIm3D(void)
{
	RWDEVICE::Im3DVertex v[3];
	static uint16 indices[3] = { 0, 1, 2 };
	RGBA cols[3] = { { 255, 0, 0, 255 }, { 0, 255, 0, 255 }, { 0, 0, 255, 128 } };
	float pos[3][2] = { { -3.5f, -1.0f }, { -1.5f, -1.0f }, { -2.5f, 1.0f } };
	for(int i = 0; i < 3; i++){
		v[i].setX(pos[i][0]);
		v[i].setY(pos[i][1]);
		v[i].setZ(0.0f);
		v[i].setColor(cols[i].red, cols[i].green, cols[i].blue, cols[i].alpha);
		v[i].setU(0.0f);
		v[i].setV(0.0f);
	}
	SetRenderStatePtr(TEXTURERASTER, nil);
	SetRenderState(VERTEXALPHA, 1);
	im3d::Transform(v, 3, nil, im3d::VERTEXXYZ | im3d::VERTEXRGBA);
	im3d::RenderIndexedPrimitive(PRIMTYPETRILIST, indices, 3);
	im3d::End();
}

static void
renderCube(Atomic *cube, float x, float y)
{
	V3d axis = { 1.0f, 1.0f, 0.0f };
	V3d pos = { x, y, 0.0f };
	Frame *f = cube->getFrame();
	f->rotate(&axis, Angle, COMBINEREPLACE);
	f->translate(&pos, COMBINEPOSTCONCAT);
	cube->render();
}

void
Render(float timeDelta)
{
	static RGBA texBg = { 30, 90, 30, 255 };
	static RGBA white = { 255, 255, 255, 255 };
	static RGBA half = { 255, 255, 255, 160 };

	Angle += timeDelta*40.0f + 2.0f;

	// into the camera texture first
	TexCamera->clear(&texBg, Camera::CLEARIMAGE|Camera::CLEARZ);
	TexCamera->beginUpdate();
	renderCube(Cube, 0.0f, 0.0f);
	TexCamera->endUpdate();

	MainCamera->clear(&BackgroundColor, Camera::CLEARIMAGE|Camera::CLEARZ);
	MainCamera->beginUpdate();

	SetRenderState(FOGENABLE, 0);
	renderCube(Cube, 1.5f, 0.0f);
	renderCube(EnvCube, 0.0f, -2.0f);
	drawIm3D();

	drawQuad2D(MainCamera, 20.0f, 20.0f, 128.0f, 128.0f, Checker, white);
	drawQuad2D(MainCamera, 170.0f, 20.0f, 128.0f, 128.0f, RenderTex, white);
	drawQuad2D(MainCamera, 320.0f, 20.0f, 128.0f, 128.0f, nil, half);

	Font->print("librw vulkan", 20, 170, 0);

	MainCamera->endUpdate();

	NumFrames++;
	if(ShotFile && NumFrames == ShotFrame){
		Image *img = MainCamera->frameBuffer->toImage();
		if(img){
			writePNG(img, ShotFile);
			img->destroy();
		}
		sk::globals.quit = 1;
	}

	MainCamera->showRaster(0);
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
