/* Offscreen Vulkan triangle for exercising Turnip's native context. */
#include <stdbool.h>
#include <stdint.h>
#include <errno.h>
#ifdef __APPLE__
#include <dlfcn.h>
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vulkan/vulkan.h>

enum { WIDTH = 320, HEIGHT = 240, PIXELS = WIDTH * HEIGHT };
static const VkFormat color_format = VK_FORMAT_R8G8B8A8_UNORM;
static const VkImageSubresourceRange color_range = {
	.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT, .levelCount = 1, .layerCount = 1
};

static void
fail(const char *message)
{
	fprintf(stderr, "%s\n", message);
	exit(1);
}

#define VK_CHECK(call) do { \
	VkResult result = (call); \
	if (result != VK_SUCCESS) { \
		fprintf(stderr, "%s: %d\n", #call, result); \
		exit(1); \
	} \
} while (0)

static VkDeviceMemory
allocate(VkPhysicalDevice physical, VkDevice device, VkMemoryRequirements req,
    VkMemoryPropertyFlags flags)
{
	VkPhysicalDeviceMemoryProperties props;

	vkGetPhysicalDeviceMemoryProperties(physical, &props);
	for (uint32_t i = 0; i < props.memoryTypeCount; i++) {
		if (!(req.memoryTypeBits & (1u << i)) ||
		    (props.memoryTypes[i].propertyFlags & flags) != flags)
			continue;
		VkMemoryAllocateInfo info = {
			.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
			.allocationSize = req.size,
			.memoryTypeIndex = i
		};
		VkDeviceMemory memory;

		VK_CHECK(vkAllocateMemory(device, &info, NULL, &memory));
		return memory;
	}
	fail("No compatible Vulkan memory type");
	return VK_NULL_HANDLE;
}

static VkShaderModule
read_shader(VkDevice device, const char *path)
{
	FILE *file = fopen(path, "rb");
	if (!file || fseek(file, 0, SEEK_END))
		fail(path);
	long size = ftell(file);
	if (size <= 0 || size % 4 || fseek(file, 0, SEEK_SET))
		fail("Invalid SPIR-V file size");
	uint32_t *code = malloc((size_t)size);
	if (!code || fread(code, 1, (size_t)size, file) != (size_t)size)
		fail("Could not read SPIR-V");
	fclose(file);
	VkShaderModuleCreateInfo info = {
		.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
		.codeSize = (size_t)size, .pCode = code
	};
	VkShaderModule shader;

	VK_CHECK(vkCreateShaderModule(device, &info, NULL, &shader));
	free(code);
	return shader;
}

static VkPipeline
make_pipeline(VkDevice device, VkPipelineLayout layout, VkShaderModule vertex, VkShaderModule fragment)
{
	VkPipelineShaderStageCreateInfo stages[] = {
		{ .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
		  .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = vertex, .pName = "main" },
		{ .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
		  .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = fragment, .pName = "main" }
	};
	VkPipelineVertexInputStateCreateInfo vertices = {
		.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO
	};
	VkPipelineInputAssemblyStateCreateInfo assembly = {
		.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
		.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST
	};
	VkViewport viewport = { .width = WIDTH, .height = HEIGHT, .maxDepth = 1.0f };
	VkRect2D scissor = { .extent = { WIDTH, HEIGHT } };
	VkPipelineViewportStateCreateInfo view = {
		.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
		.viewportCount = 1, .pViewports = &viewport, .scissorCount = 1, .pScissors = &scissor
	};
	VkPipelineRasterizationStateCreateInfo raster = {
		.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
		.polygonMode = VK_POLYGON_MODE_FILL, .lineWidth = 1.0f
	};
	VkPipelineMultisampleStateCreateInfo samples = {
		.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
		.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT
	};
	VkPipelineColorBlendAttachmentState attachment = {
		.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
		    VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT
	};
	VkPipelineColorBlendStateCreateInfo blend = {
		.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
		.attachmentCount = 1, .pAttachments = &attachment
	};
	VkPipelineRenderingCreateInfo rendering = {
		.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO,
		.colorAttachmentCount = 1, .pColorAttachmentFormats = &color_format
	};
	VkGraphicsPipelineCreateInfo info = {
		.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &rendering,
		.stageCount = 2, .pStages = stages, .layout = layout,
		.pVertexInputState = &vertices, .pInputAssemblyState = &assembly, .pViewportState = &view,
		.pRasterizationState = &raster, .pMultisampleState = &samples, .pColorBlendState = &blend
	};
	VkPipeline pipeline;

	VK_CHECK(vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &info, NULL, &pipeline));
	return pipeline;
}

static void
record_draw(VkCommandBuffer commands, VkPipeline pipeline, VkImage image, VkImageView view,
    VkBuffer readback, unsigned background)
{
	VkCommandBufferBeginInfo begin = {
		.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
		.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT
	};
	VkImageMemoryBarrier layout = {
		.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
		.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
		.newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
		.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
		.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
		.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
		.image = image, .subresourceRange = color_range
	};
	VkRenderingAttachmentInfo color = {
		.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
		.imageView = view, .imageLayout = layout.newLayout,
		.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
		.clearValue.color.float32 = { 0.0f, background == 1, background == 2, 1.0f }
	};
	VkRenderingInfo rendering = {
		.sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea.extent = { WIDTH, HEIGHT },
		.layerCount = 1, .colorAttachmentCount = 1, .pColorAttachments = &color
	};
	VkBufferImageCopy region = {
		.imageSubresource = { .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT, .layerCount = 1 },
		.imageExtent = { WIDTH, HEIGHT, 1 }
	};
	VkMemoryBarrier host = {
		.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
		.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_HOST_READ_BIT
	};

	VK_CHECK(vkBeginCommandBuffer(commands, &begin));
	vkCmdPipelineBarrier(commands, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
	    VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0, 0, NULL, 0, NULL, 1, &layout);
	vkCmdBeginRendering(commands, &rendering);
	vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
	vkCmdDraw(commands, 3, 1, 0, 0);
	vkCmdEndRendering(commands);

	layout.oldLayout = layout.newLayout;
	layout.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
	layout.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
	layout.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
	vkCmdPipelineBarrier(commands, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
	    VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &layout);
	vkCmdCopyImageToBuffer(commands, image, layout.newLayout, readback, 1, &region);
	vkCmdPipelineBarrier(commands, VK_PIPELINE_STAGE_TRANSFER_BIT,
	    VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &host, 0, NULL, 0, NULL);
	VK_CHECK(vkEndCommandBuffer(commands));
}

static void
check_triangle(const uint8_t *pixels, const char *path, unsigned color)
{
	const uint8_t background[] = { 0, color == 1 ? 255 : 0, color == 2 ? 255 : 0, 255 };
	const uint8_t magenta[] = { 255, 0, 255, 255 };
	unsigned colored = 0;

	for (unsigned i = 0; i < PIXELS; i++) {
		const uint8_t *pixel = pixels + 4 * i;
		if (!memcmp(pixel, magenta, sizeof(magenta)))
			colored++;
		else if (memcmp(pixel, background, sizeof(background)))
			fail("Unexpected triangle pixel");
	}
	if (memcmp(pixels, background, sizeof(background)) ||
	    memcmp(pixels + 4 * (WIDTH * (HEIGHT / 2) + WIDTH / 2), magenta, sizeof(magenta)) ||
	    colored < 21000 || colored > 22200)
		fail("Triangle geometry did not match");
	if (path) {
		FILE *file = fopen(path, "wb");
		if (!file || fprintf(file, "P6\n%d %d\n255\n", WIDTH, HEIGHT) < 0)
			fail(path);
		for (unsigned i = 0; i < PIXELS; i++)
			if (fwrite(pixels + i * 4, 1, 3, file) != 3)
				fail("Failed writing triangle PPM");
		if (fclose(file))
			fail("Failed closing triangle PPM");
	}
	printf("vk-triangle: passed (%u magenta pixels)\n", colored);
}

struct readback {
	VkBuffer buffer;
	VkDeviceMemory memory;
	void *pixels;
};

static struct readback
make_readback(VkPhysicalDevice physical, VkDevice device)
{
	VkBufferCreateInfo info = {
		.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
		.size = PIXELS * 4, .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT
	};
	struct readback readback;
	VkMemoryRequirements requirements;

	VK_CHECK(vkCreateBuffer(device, &info, NULL, &readback.buffer));
	vkGetBufferMemoryRequirements(device, readback.buffer, &requirements);
	readback.memory = allocate(physical, device, requirements,
	    VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
	VK_CHECK(vkBindBufferMemory(device, readback.buffer, readback.memory, 0));
	VK_CHECK(vkMapMemory(device, readback.memory, 0, PIXELS * 4, 0, &readback.pixels));
	return readback;
}

static void
free_readback(VkDevice device, struct readback readback)
{
	vkUnmapMemory(device, readback.memory);
	vkDestroyBuffer(device, readback.buffer, NULL);
	vkFreeMemory(device, readback.memory, NULL);
}

int
main(int argc, char **argv)
{
	if (argc != 4)
		fail("usage: vk-triangle triangle.vert.spv triangle.frag.spv triangle.ppm|--present|--present-alternating");
	bool alternating = strcmp(argv[3], "--present-alternating") == 0;
	bool present = alternating || strcmp(argv[3], "--present") == 0;
	int (*present_memory)(VkDeviceMemory, uint32_t, uint32_t) = NULL;
	int (*unpresent_memory)(VkDeviceMemory) = NULL;
#ifdef __APPLE__
	void *icd = NULL;
#endif
	VkApplicationInfo app = {
		.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_3
	};
	VkInstanceCreateInfo instance_info = {
		.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app
	};
	VkInstance instance;
	VkPhysicalDevice physical;
	uint32_t count = 1;

	VK_CHECK(vkCreateInstance(&instance_info, NULL, &instance));
	VkResult result = vkEnumeratePhysicalDevices(instance, &count, &physical);
	if (!count || (result != VK_SUCCESS && result != VK_INCOMPLETE))
		fail("No Vulkan physical device");
	VkPhysicalDeviceProperties props;
	vkGetPhysicalDeviceProperties(physical, &props);
	printf("device: %s\n", props.deviceName);
	if (present) {
		if (strncmp(props.deviceName, "Turnip Adreno", 13))
			fail("expected a Turnip Adreno device");
#ifdef __APPLE__
		icd = dlopen("/hakios/lib/libvulkan_freedreno.dylib", RTLD_NOW | RTLD_NOLOAD);
		if (icd) {
			present_memory = (int (*)(VkDeviceMemory, uint32_t, uint32_t))
			    dlsym(icd, "hakios_turnip_present");
			unpresent_memory = (int (*)(VkDeviceMemory))dlsym(icd, "hakios_turnip_unpresent");
		}
#endif
		if (!present_memory || (alternating && !unpresent_memory))
			fail("the XNU Turnip presentation hook is unavailable");
	}

	vkGetPhysicalDeviceQueueFamilyProperties(physical, &count, NULL);
	VkQueueFamilyProperties *families = calloc(count, sizeof(*families));
	if (!families)
		fail("No Vulkan queue families");
	vkGetPhysicalDeviceQueueFamilyProperties(physical, &count, families);
	uint32_t family = 0;
	while (family < count && !(families[family].queueFlags & VK_QUEUE_GRAPHICS_BIT))
		family++;
	free(families);
	if (family == count)
		fail("No graphics queue");

	float priority = 1.0f;
	VkDeviceQueueCreateInfo queue_info = {
		.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
		.queueFamilyIndex = family, .queueCount = 1, .pQueuePriorities = &priority
	};
	VkPhysicalDeviceDynamicRenderingFeatures dynamic = {
		.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_FEATURES,
		.dynamicRendering = VK_TRUE
	};
	VkDeviceCreateInfo device_info = {
		.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .pNext = &dynamic,
		.queueCreateInfoCount = 1, .pQueueCreateInfos = &queue_info
	};
	VkDevice device;
	VkQueue queue;

	VK_CHECK(vkCreateDevice(physical, &device_info, NULL, &device));
	vkGetDeviceQueue(device, family, 0, &queue);

	VkImageCreateInfo image_info = {
		.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D,
		.format = color_format, .extent = { WIDTH, HEIGHT, 1 },
		.mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
		.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT
	};
	VkImage image;
	VkMemoryRequirements requirements;
	VK_CHECK(vkCreateImage(device, &image_info, NULL, &image));
	vkGetImageMemoryRequirements(device, image, &requirements);
	VkDeviceMemory image_memory = allocate(physical, device, requirements, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
	VK_CHECK(vkBindImageMemory(device, image, image_memory, 0));
	VkImageViewCreateInfo view_info = {
		.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
		.image = image, .viewType = VK_IMAGE_VIEW_TYPE_2D,
		.format = color_format, .subresourceRange = color_range
	};
	VkImageView view;
	VK_CHECK(vkCreateImageView(device, &view_info, NULL, &view));

	struct readback frames[2];
	unsigned buffer_count = alternating ? 2 : 1;
	unsigned frame_count = alternating ? 3 : present ? 2 : 1;
	for (unsigned i = 0; i < buffer_count; i++)
		frames[i] = make_readback(physical, device);

	VkPipelineLayoutCreateInfo layout_info = { .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
	VkPipelineLayout layout;
	VK_CHECK(vkCreatePipelineLayout(device, &layout_info, NULL, &layout));
	VkShaderModule vertex = read_shader(device, argv[1]), fragment = read_shader(device, argv[2]);
	VkPipeline pipeline = make_pipeline(device, layout, vertex, fragment);
	vkDestroyShaderModule(device, fragment, NULL);
	vkDestroyShaderModule(device, vertex, NULL);

	VkCommandPoolCreateInfo pool_info = {
		.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .queueFamilyIndex = family
	};
	VkCommandPool pool;
	VK_CHECK(vkCreateCommandPool(device, &pool_info, NULL, &pool));
	VkCommandBufferAllocateInfo command_info = {
		.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = pool,
		.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1
	};
	VkCommandBuffer commands;
	VK_CHECK(vkAllocateCommandBuffers(device, &command_info, &commands));
	VkSubmitInfo submit = {
		.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &commands
	};
	VkFenceCreateInfo fence_info = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
	VkFence fence;
	VK_CHECK(vkCreateFence(device, &fence_info, NULL, &fence));
	for (unsigned i = 0; i < frame_count; i++) {
		struct readback frame = frames[i % buffer_count];
		if (i) {
			VK_CHECK(vkResetCommandPool(device, pool, 0));
			VK_CHECK(vkResetFences(device, 1, &fence));
		}
		record_draw(commands, pipeline, image, view, frame.buffer, i);
		VK_CHECK(vkQueueSubmit(queue, 1, &submit, fence));
		VK_CHECK(vkWaitForFences(device, 1, &fence, VK_TRUE, 5000000000ull));
		check_triangle(frame.pixels, present ? NULL : argv[3], i);
		if (present && present_memory(frame.memory, WIDTH, HEIGHT))
			fail("finished Vulkan buffer could not be presented");
	}
	if (alternating) {
		if (unpresent_memory(frames[1].memory) != EBUSY)
			fail("a retired buffer could release another buffer's scanout");
		if (unpresent_memory(frames[0].memory))
			fail("could not restore the console scanout");
	}

	vkDestroyFence(device, fence, NULL);
	vkDestroyCommandPool(device, pool, NULL);
	vkDestroyPipeline(device, pipeline, NULL);
	vkDestroyPipelineLayout(device, layout, NULL);
	for (unsigned i = 0; i < buffer_count; i++)
		free_readback(device, frames[i]);
	if (alternating) {
		/* A new BO allocation makes Turnip retire the completed buffers. */
		struct readback replacement = make_readback(physical, device);
		free_readback(device, replacement);
		puts("vk-triangle: alternating scanout released and replacement allocated");
	}
	vkDestroyImageView(device, view, NULL);
	vkDestroyImage(device, image, NULL);
	vkFreeMemory(device, image_memory, NULL);
	vkDestroyDevice(device, NULL);
	vkDestroyInstance(instance, NULL);
#ifdef __APPLE__
	if (icd)
		dlclose(icd);
#endif
	return 0;
}
