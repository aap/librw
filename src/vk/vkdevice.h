#include <volk.h>
#include <vk_mem_alloc.h>

namespace rw {
namespace vk {

#define VK_MAX_FRAMES 3

struct DisplayMode
{
#ifdef LIBRW_SDL2
	SDL_DisplayMode mode;
#elif defined(LIBRW_SDL3)
	SDL_DisplayMode mode;
#elif defined(LIBRW_GLFW)
	GLFWvidmode mode;
#endif
	int32 depth;
	uint32 flags;
};

struct DeferredDestroy
{
	void (*fn)(void*);
	void *arg;
};

struct VkFrame
{
	VkCommandPool pool;
	VkCommandBuffer cmd;
	VkCommandBuffer uploadCmd;	// submitted before cmd when there are uploads
	VkFence fence;
	uint64 stagingEnd;	// staging ring position the frame's submits used up to
	VkSemaphore acquireSem;
	DeferredDestroy *deferred;
	int32 numDeferred;
	int32 maxDeferred;
};

struct VkGlobals
{
	VkInstance instance;
	VkDebugUtilsMessengerEXT messenger;
	VkPhysicalDevice physDevice;
	VkDevice device;
	VmaAllocator allocator;
	VkQueue queue;
	uint32 queueFamily;
	VkSurfaceKHR surface;

	VkFormat colorFormat;
	VkFormat depthFormat;

	// swapchain
	VkSwapchainKHR swapchain;
	uint32 numImages;
	VkImage *images;
	VkImageView *imageViews;
	VkImageLayout *imageLayouts;	// tracked by the targets
	VkSemaphore *renderSems;	// per image, signalled by the submit, waited on by present
	VkExtent2D extent;
	bool32 vsync;
	uint32 imageIndex;
	// window has no pixels, frames render into a stand-in and aren't presented
	bool32 minimized;
	VkImage standinImage;
	VmaAllocation standinAlloc;
	VkImageView standinView;
	VkImageLayout standinLayout;
	// multisampled attachments of the camera, resolved into the swapchain image
	uint32 msaaSamples;	// of the attachments, 1 for none
	VkExtent2D msaaExtent;
	VkImage msaaColor;
	VmaAllocation msaaColorAlloc;
	VkImageView msaaColorView;
	VkImage msaaDepth;
	VmaAllocation msaaDepthAlloc;
	VkImageView msaaDepthView;

	VkFrame frames[VK_MAX_FRAMES];
	int numFrames;
	int frame;
	VkCommandBuffer cmd;	// current frame, nil outside a frame
	bool32 frameStarted;
	bool32 acquireWaited;	// a submit of this frame waited on the acquire already

	VkCommandPool uploadPool;
	VkCommandBuffer oneTimeCmd;
	VkFence oneTimeFence;

	// staging ring, positions grow forever and wrap around in the buffer
	VkBuffer stagingBuf;
	VmaAllocation stagingAlloc;
	uint8 *stagingData;
	uint64 stagingSize;
	uint64 stagingHead;	// next free position
	uint64 stagingTail;	// everything before is retired
	int32 numStagingHolds;	// locked rasters writing into the ring
	uint64 stagingHoldPos;	// where the oldest hold starts
	VkFilter mipFilter;

	VkPhysicalDeviceProperties props;
	bool32 vertexInputDynamic;	// VK_EXT_vertex_input_dynamic_state

	// window
#ifdef LIBRW_GLFW
	GLFWwindow **pWindow;
	GLFWwindow *window;
	GLFWmonitor *monitor;
#else
	SDL_Window **pWindow;
	SDL_Window *window;
#endif
	bool32 externalWindow;
	int numDisplays;
	int currentDisplay;

	DisplayMode *modes;
	int numModes;
	int currentMode;
	int presentWidth, presentHeight;
	int presentOffX, presentOffY;

	// for opening the window
	int winWidth, winHeight;
	const char *winTitle;
	uint32 numSamples;
};

extern VkGlobals vkGlobals;

// runs when the current frame is retired
void deferDestroy(void (*fn)(void*), void *arg);
// blocking commands, for readbacks. queued uploads go first
VkCommandBuffer beginOneTimeCmd(void);
void endOneTimeCmd(VkCommandBuffer cmd);

// staging memory, written by the cpu and copied by the next submit.
// alloc is nil for the ring, else a buffer of its own that the upload frees.
// a hold keeps the ring memory across submits until releaseStaging
uint8 *allocStaging(uint32 size, uint32 align, bool32 hold,
	VkBuffer *buf, VkDeviceSize *offset, VmaAllocation *alloc);
void releaseStaging(void);
// queued uploads, recorded into the command buffer that goes before the frame's.
// layouts of the destination are those after all queued uploads
void queueImageUpload(VkImage image, VkImageAspectFlags aspect, int32 numMips, VkImageLayout oldLayout,
	VkBuffer src, VmaAllocation srcAlloc, const VkBufferImageCopy *region);
void queueImageMips(VkImage image, int32 width, int32 height);
void queueImageKeep(VkImage image, VkImage from, VkImageLayout fromLayout, int32 width, int32 height);
void queueBufferUpload(VkBuffer dst, VkDeviceSize dstOffset, VkBuffer src, VmaAllocation srcAlloc,
	VkDeviceSize srcOffset, VkDeviceSize size);
// the destination dies before the uploads were submitted
void cancelImageUploads(VkImage image);
void cancelBufferUploads(VkBuffer buffer, VkDeviceSize offset, VkDeviceSize size);

VkImage getSwapchainImage(void);
VkImageView getSwapchainView(void);
VkImageLayout *getSwapchainLayout(void);
uint32 getMaxSamples(void);
void submitAndWait(void);
// waits for the present thread and the gpu
void deviceWaitIdle(void);

// starts the frame's command buffer and gets a swapchain image if not done yet
void beginFrame(void);

}
}
