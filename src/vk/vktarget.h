namespace rw {
namespace vk {

#ifdef RW_VULKAN

// camera, set by beginUpdate/clearCamera
void beginUpdate(Camera *cam);
void endUpdate(Camera *cam);
void clearCamera(Camera *cam, RGBA *col, uint32 mode);
bool32 rasterRenderFast(Raster *raster, int32 x, int32 y);

// dynamic rendering into the current target, begun lazily before a draw
void beginRendering(void);
void endRendering(void);
bool inRendering(void);

void layoutMasks(VkImageLayout layout, VkPipelineStageFlags2 *stage, VkAccessFlags2 *access);
// image layout transition with synchronization2, coarse stage/access masks derived from the layouts
void transitionImage(VkCommandBuffer cmd, VkImage image, VkImageAspectFlags aspect,
	VkImageLayout oldLayout, VkImageLayout newLayout);

// read a camera raster (the swapchain for Raster::CAMERA) back as RGBA8888 rows, top row first,
// out is width*height*4 bytes. flushes and waits for the frame's work
bool32 readbackRaster(Raster *raster, uint8 *out);

#endif

}
}
