// Headless Vulkan smoke test for Android arm64: create a device, render a red
// triangle into an offscreen RGBA8 image, read the centre pixel back. Exit 0
// when the pixel is red. Also prints the device name, API version and the
// format/feature facts the renderer cares about. No window, no APK: run it from
// /data/local/tmp over adb.
#include <vulkan/vulkan.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
#include "smoke_shaders.h" // smoke_vert_spv / smoke_frag_spv, generated from smoke.vert / smoke.frag

#define CHECK(x) do { VkResult r_ = (x); if (r_ != VK_SUCCESS) { std::fprintf(stderr, "%s failed: %d\n", #x, int(r_)); return 2; } } while (0)

static uint32_t findMemory(VkPhysicalDevice gpu, uint32_t bits, VkMemoryPropertyFlags want) {
    VkPhysicalDeviceMemoryProperties props; vkGetPhysicalDeviceMemoryProperties(gpu, &props);
    for (uint32_t i = 0; i < props.memoryTypeCount; ++i)
        if ((bits & (1u << i)) && (props.memoryTypes[i].propertyFlags & want) == want) return i;
    return UINT32_MAX;
}

int main() {
    const uint32_t W = 64, H = 64;
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO}; app.pApplicationName = "DarkRecompSmoke"; app.apiVersion = VK_API_VERSION_1_1;
    VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO}; ici.pApplicationInfo = &app;
    VkInstance instance; CHECK(vkCreateInstance(&ici, nullptr, &instance));
    uint32_t count = 0; vkEnumeratePhysicalDevices(instance, &count, nullptr);
    if (!count) { std::fprintf(stderr, "no Vulkan devices\n"); return 2; }
    std::vector<VkPhysicalDevice> gpus(count); vkEnumeratePhysicalDevices(instance, &count, gpus.data());
    VkPhysicalDevice gpu = gpus[0];
    VkPhysicalDeviceProperties props; vkGetPhysicalDeviceProperties(gpu, &props);
    VkPhysicalDeviceFeatures features; vkGetPhysicalDeviceFeatures(gpu, &features);
    std::printf("[Vulkan] device=%s api=%u.%u.%u driver=0x%x\n", props.deviceName, VK_VERSION_MAJOR(props.apiVersion),
                VK_VERSION_MINOR(props.apiVersion), VK_VERSION_PATCH(props.apiVersion), props.driverVersion);
    std::printf("[Vulkan] textureCompressionBC=%u ETC2=%u ASTC=%u depthClamp=%u fillModeNonSolid=%u independentBlend=%u\n",
                features.textureCompressionBC, features.textureCompressionETC2, features.textureCompressionASTC_LDR,
                features.depthClamp, features.fillModeNonSolid, features.independentBlend);
    for (VkFormat f : {VK_FORMAT_D24_UNORM_S8_UINT, VK_FORMAT_D32_SFLOAT_S8_UINT, VK_FORMAT_D16_UNORM_S8_UINT,
                       VK_FORMAT_A2B10G10R10_UNORM_PACK32, VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_B8G8R8A8_UNORM}) {
        VkFormatProperties fp; vkGetPhysicalDeviceFormatProperties(gpu, f, &fp);
        std::printf("[Vulkan] format %d optimal=0x%x\n", int(f), fp.optimalTilingFeatures);
    }
    uint32_t extCount = 0; vkEnumerateDeviceExtensionProperties(gpu, nullptr, &extCount, nullptr);
    std::vector<VkExtensionProperties> exts(extCount); vkEnumerateDeviceExtensionProperties(gpu, nullptr, &extCount, exts.data());
    for (const char* want : {"VK_KHR_dynamic_rendering", "VK_KHR_android_surface", "VK_EXT_descriptor_indexing", "VK_KHR_timeline_semaphore"}) {
        bool has = false; for (auto& e : exts) if (!std::strcmp(e.extensionName, want)) has = true;
        std::printf("[Vulkan] %s=%d\n", want, has);
    }
    uint32_t qfCount = 0; vkGetPhysicalDeviceQueueFamilyProperties(gpu, &qfCount, nullptr);
    std::vector<VkQueueFamilyProperties> qf(qfCount); vkGetPhysicalDeviceQueueFamilyProperties(gpu, &qfCount, qf.data());
    uint32_t family = UINT32_MAX; for (uint32_t i = 0; i < qfCount; ++i) if (qf[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) { family = i; break; }
    if (family == UINT32_MAX) { std::fprintf(stderr, "no graphics queue\n"); return 2; }
    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO}; qci.queueFamilyIndex = family; qci.queueCount = 1; qci.pQueuePriorities = &prio;
    VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO}; dci.queueCreateInfoCount = 1; dci.pQueueCreateInfos = &qci;
    VkDevice device; CHECK(vkCreateDevice(gpu, &dci, nullptr, &device));
    VkQueue queue; vkGetDeviceQueue(device, family, 0, &queue);

    // Offscreen colour target + readback buffer.
    VkImageCreateInfo imi{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO}; imi.imageType = VK_IMAGE_TYPE_2D; imi.format = VK_FORMAT_R8G8B8A8_UNORM;
    imi.extent = {W, H, 1}; imi.mipLevels = 1; imi.arrayLayers = 1; imi.samples = VK_SAMPLE_COUNT_1_BIT; imi.tiling = VK_IMAGE_TILING_OPTIMAL;
    imi.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT; imi.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    VkImage image; CHECK(vkCreateImage(device, &imi, nullptr, &image));
    VkMemoryRequirements mr; vkGetImageMemoryRequirements(device, image, &mr);
    VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO}; mai.allocationSize = mr.size; mai.memoryTypeIndex = findMemory(gpu, mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    VkDeviceMemory imageMemory; CHECK(vkAllocateMemory(device, &mai, nullptr, &imageMemory)); CHECK(vkBindImageMemory(device, image, imageMemory, 0));
    VkImageViewCreateInfo ivi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO}; ivi.image = image; ivi.viewType = VK_IMAGE_VIEW_TYPE_2D; ivi.format = imi.format;
    ivi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    VkImageView view; CHECK(vkCreateImageView(device, &ivi, nullptr, &view));
    VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO}; bci.size = W * H * 4; bci.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    VkBuffer readback; CHECK(vkCreateBuffer(device, &bci, nullptr, &readback));
    vkGetBufferMemoryRequirements(device, readback, &mr);
    mai.allocationSize = mr.size; mai.memoryTypeIndex = findMemory(gpu, mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    VkDeviceMemory readbackMemory; CHECK(vkAllocateMemory(device, &mai, nullptr, &readbackMemory)); CHECK(vkBindBufferMemory(device, readback, readbackMemory, 0));

    // Render pass + framebuffer + pipeline.
    VkAttachmentDescription att{}; att.format = imi.format; att.samples = VK_SAMPLE_COUNT_1_BIT; att.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR; att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    att.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED; att.finalLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    VkAttachmentReference ref{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkSubpassDescription sub{}; sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS; sub.colorAttachmentCount = 1; sub.pColorAttachments = &ref;
    VkRenderPassCreateInfo rpi{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO}; rpi.attachmentCount = 1; rpi.pAttachments = &att; rpi.subpassCount = 1; rpi.pSubpasses = &sub;
    VkRenderPass pass; CHECK(vkCreateRenderPass(device, &rpi, nullptr, &pass));
    VkFramebufferCreateInfo fbi{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO}; fbi.renderPass = pass; fbi.attachmentCount = 1; fbi.pAttachments = &view; fbi.width = W; fbi.height = H; fbi.layers = 1;
    VkFramebuffer fb; CHECK(vkCreateFramebuffer(device, &fbi, nullptr, &fb));
    VkShaderModuleCreateInfo smi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    smi.codeSize = sizeof(smoke_vert_spv); smi.pCode = smoke_vert_spv; VkShaderModule vs; CHECK(vkCreateShaderModule(device, &smi, nullptr, &vs));
    smi.codeSize = sizeof(smoke_frag_spv); smi.pCode = smoke_frag_spv; VkShaderModule fs; CHECK(vkCreateShaderModule(device, &smi, nullptr, &fs));
    VkPipelineShaderStageCreateInfo stages[2]{{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO}, {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO}};
    stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT; stages[0].module = vs; stages[0].pName = "main";
    stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT; stages[1].module = fs; stages[1].pName = "main";
    VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO}; ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    VkViewport vp{0, 0, float(W), float(H), 0, 1}; VkRect2D sc{{0, 0}, {W, H}};
    VkPipelineViewportStateCreateInfo vps{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO}; vps.viewportCount = 1; vps.pViewports = &vp; vps.scissorCount = 1; vps.pScissors = &sc;
    VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO}; rs.polygonMode = VK_POLYGON_MODE_FILL; rs.cullMode = VK_CULL_MODE_NONE; rs.lineWidth = 1;
    VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO}; ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineColorBlendAttachmentState cba{}; cba.colorWriteMask = 0xf;
    VkPipelineColorBlendStateCreateInfo cb{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO}; cb.attachmentCount = 1; cb.pAttachments = &cba;
    VkPipelineLayoutCreateInfo pli{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO}; VkPipelineLayout layout; CHECK(vkCreatePipelineLayout(device, &pli, nullptr, &layout));
    VkGraphicsPipelineCreateInfo gpi{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO}; gpi.stageCount = 2; gpi.pStages = stages; gpi.pVertexInputState = &vi; gpi.pInputAssemblyState = &ia;
    gpi.pViewportState = &vps; gpi.pRasterizationState = &rs; gpi.pMultisampleState = &ms; gpi.pColorBlendState = &cb; gpi.layout = layout; gpi.renderPass = pass;
    VkPipeline pipeline; CHECK(vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &gpi, nullptr, &pipeline));

    // Record, submit, wait, read back.
    VkCommandPoolCreateInfo cpi{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO}; cpi.queueFamilyIndex = family;
    VkCommandPool pool; CHECK(vkCreateCommandPool(device, &cpi, nullptr, &pool));
    VkCommandBufferAllocateInfo cbai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO}; cbai.commandPool = pool; cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY; cbai.commandBufferCount = 1;
    VkCommandBuffer cmd; CHECK(vkAllocateCommandBuffers(device, &cbai, &cmd));
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO}; CHECK(vkBeginCommandBuffer(cmd, &bi));
    VkClearValue clear{}; clear.color = {{0, 0, 1, 1}};
    VkRenderPassBeginInfo rbi{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO}; rbi.renderPass = pass; rbi.framebuffer = fb; rbi.renderArea = sc; rbi.clearValueCount = 1; rbi.pClearValues = &clear;
    vkCmdBeginRenderPass(cmd, &rbi, VK_SUBPASS_CONTENTS_INLINE);
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
    vkCmdDraw(cmd, 3, 1, 0, 0);
    vkCmdEndRenderPass(cmd);
    VkBufferImageCopy region{}; region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}; region.imageExtent = {W, H, 1};
    vkCmdCopyImageToBuffer(cmd, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, readback, 1, &region);
    CHECK(vkEndCommandBuffer(cmd));
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO}; si.commandBufferCount = 1; si.pCommandBuffers = &cmd;
    VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO}; VkFence fence; CHECK(vkCreateFence(device, &fci, nullptr, &fence));
    CHECK(vkQueueSubmit(queue, 1, &si, fence));
    CHECK(vkWaitForFences(device, 1, &fence, VK_TRUE, 5000000000ull));
    void* mapped; CHECK(vkMapMemory(device, readbackMemory, 0, VK_WHOLE_SIZE, 0, &mapped));
    const uint8_t* px = static_cast<const uint8_t*>(mapped) + ((H / 2) * W + W / 2) * 4;
    const uint8_t* corner = static_cast<const uint8_t*>(mapped);
    std::printf("[VulkanSmoke] centerPixel=%02x%02x%02x%02x cornerPixel=%02x%02x%02x%02x\n", px[0], px[1], px[2], px[3], corner[0], corner[1], corner[2], corner[3]);
    const bool ok = px[0] > 200 && px[1] < 40 && px[2] < 40 && corner[2] > 200 && corner[0] < 40;
    std::puts(ok ? "[VulkanSmoke] PASS: red triangle over blue clear rendered and read back." : "[VulkanSmoke] FAIL");
    vkDeviceWaitIdle(device);
    return ok ? 0 : 1;
}
