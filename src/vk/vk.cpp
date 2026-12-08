#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <assert.h>

#include "../rwbase.h"
#include "../rwerror.h"
#include "../rwplg.h"
#include "../rwengine.h"
#include "../rwpipeline.h"
#include "../rwobjects.h"

#include "rwvk.h"
#include "rwvkpipe.h"
#ifdef RW_VULKAN
#include "vkdevice.h"
#include "vkraster.h"
#include "vkshader.h"
#include "vkstate.h"
#include "vkpipe.h"
#endif

namespace rw {
namespace vk {

static void*
driverOpen(void *o, int32, int32)
{
#ifdef RW_VULKAN
	engine->driver[PLATFORM_VULKAN]->defaultPipeline = makeDefaultPipeline();
	engine->driver[PLATFORM_VULKAN]->rasterNativeOffset = nativeRasterOffset;
	engine->driver[PLATFORM_VULKAN]->rasterCreate       = rasterCreate;
	engine->driver[PLATFORM_VULKAN]->rasterLock         = rasterLock;
	engine->driver[PLATFORM_VULKAN]->rasterUnlock       = rasterUnlock;
	engine->driver[PLATFORM_VULKAN]->rasterNumLevels    = rasterNumLevels;
	engine->driver[PLATFORM_VULKAN]->imageFindRasterFormat = imageFindRasterFormat;
	engine->driver[PLATFORM_VULKAN]->rasterFromImage    = rasterFromImage;
	engine->driver[PLATFORM_VULKAN]->rasterToImage      = rasterToImage;
#endif
	return o;
}

static void*
driverClose(void *o, int32, int32)
{
	return o;
}

void
registerPlatformPlugins(void)
{
	Driver::registerPlugin(PLATFORM_VULKAN, 0, PLATFORM_VULKAN,
	                       driverOpen, driverClose);
#ifdef RW_VULKAN
	registerNativeRaster();
#endif
}

}
}
