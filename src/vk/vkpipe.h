namespace rw {
namespace vk {

#ifdef RW_VULKAN

// the app facing part of the pipeline is in rwvkpipe.h

// device local, a range of a shared buffer or a buffer of its own
struct VkBuf
{
	VkBuffer      buffer;
	VmaAllocation alloc;	// own buffer
	VmaVirtualAllocation range;	// shared buffer
	int32         chunk;	// shared buffer index, -1 for an own buffer
	uint32        offset;	// in bytes, a multiple of the element size
	uint32        size;
};

// every InstanceDataHeader of the backend is one of these
struct InstanceDataHeaderVk : InstanceDataHeader
{
	VkBuf       ibo;
	VkBuf       vbo;
	VertexLayout layout;	// built from attribDesc by buildVertexLayout
};

inline InstanceDataHeaderVk *getVkHeader(InstanceDataHeader *header) { return (InstanceDataHeaderVk*)header; }

// buffers
void buildVertexLayout(InstanceDataHeader *header);
// stride is the size of an element, the start is aligned to it
void createBuffer(VkBuf *buf, uint32 size, uint32 stride, VkBufferUsageFlags usage);
void destroyBufferArena(void);
void uploadBuffer(VkBuf *buf, void *data, uint32 size);
void deleteBuffer(VkBuf *buf);	// deferred until the frame retires

#endif

void *destroyNativeData(void *object, int32, int32);

}
}
