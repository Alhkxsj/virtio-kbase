/*
 * Guest Vulkan end-to-end verification for virtio-kbase:
 *   1. Vulkan Compute: SSBO out[i] = in[i] * 3 + 7 (1024 uint32s)
 *   2. Vulkan Graphics: 256x256 offscreen renderpass clear + triangle draw + readback
 */
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <time.h>
#include <vulkan/vulkan.h>

#include "../scratch/shaders/add_comp.h"
#include "../scratch/shaders/tri_vert.h"
#include "../scratch/shaders/tri_frag.h"

#define VK_CHECK(x) do { \
    VkResult _r = (x); \
    if (_r != VK_SUCCESS) { \
        fprintf(stderr, "VK_CHECK failed at line %d: %s -> %d\n", __LINE__, #x, _r); \
        return 1; \
    } \
} while (0)

static uint32_t find_mem_type(VkPhysicalDevice phys, uint32_t type_bits,
                              VkMemoryPropertyFlags req)
{
    VkPhysicalDeviceMemoryProperties mp;
    vkGetPhysicalDeviceMemoryProperties(phys, &mp);
    for (uint32_t i = 0; i < mp.memoryTypeCount; i++) {
        if ((type_bits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & req) == req)
            return i;
    }
    return UINT32_MAX;
}

static VkShaderModule make_shader(VkDevice dev, const uint32_t *code, size_t size)
{
    VkShaderModuleCreateInfo ci = {
        .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
        .codeSize = size,
        .pCode = code,
    };
    VkShaderModule mod = VK_NULL_HANDLE;
    if (vkCreateShaderModule(dev, &ci, NULL, &mod) != VK_SUCCESS)
        return VK_NULL_HANDLE;
    return mod;
}

static uint64_t now_us(void);

static int run_compute_test(VkPhysicalDevice phys, VkDevice dev, VkQueue queue,
                            VkCommandPool pool)
{
    const uint32_t N = 1024;
    const VkDeviceSize sz = N * sizeof(uint32_t);
    VkBuffer bufs[2];
    VkDeviceMemory mems[2];

    for (int i = 0; i < 2; i++) {
        VkBufferCreateInfo bci = {
            .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
            .size = sz,
            .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
            .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        };
        VK_CHECK(vkCreateBuffer(dev, &bci, NULL, &bufs[i]));
        VkMemoryRequirements mr;
        vkGetBufferMemoryRequirements(dev, bufs[i], &mr);
        uint32_t mt = find_mem_type(phys, mr.memoryTypeBits,
                                    VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                    VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        if (mt == UINT32_MAX) {
            mt = find_mem_type(phys, mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
        }
        VkMemoryAllocateInfo mai = {
            .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
            .allocationSize = mr.size,
            .memoryTypeIndex = mt,
        };
        VK_CHECK(vkAllocateMemory(dev, &mai, NULL, &mems[i]));
        VK_CHECK(vkBindBufferMemory(dev, bufs[i], mems[i], 0));
    }

    uint32_t *p_in = NULL, *p_out = NULL;
    VK_CHECK(vkMapMemory(dev, mems[0], 0, sz, 0, (void **)&p_in));
    VK_CHECK(vkMapMemory(dev, mems[1], 0, sz, 0, (void **)&p_out));
    for (uint32_t i = 0; i < N; i++) {
        p_in[i] = i + 100u;
        p_out[i] = 0xdeadbeefu;
    }
    VkMappedMemoryRange fl[2] = {
        { .sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE, .memory = mems[0], .size = VK_WHOLE_SIZE },
        { .sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE, .memory = mems[1], .size = VK_WHOLE_SIZE },
    };
    VK_CHECK(vkFlushMappedMemoryRanges(dev, 2, fl));

    VkDescriptorSetLayoutBinding bnd[2] = {
        { .binding = 0, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .descriptorCount = 1, .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT },
        { .binding = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .descriptorCount = 1, .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT },
    };
    VkDescriptorSetLayout dsl;
    VK_CHECK(vkCreateDescriptorSetLayout(dev, &(VkDescriptorSetLayoutCreateInfo){
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .bindingCount = 2, .pBindings = bnd,
    }, NULL, &dsl));

    VkPipelineLayout pl;
    VK_CHECK(vkCreatePipelineLayout(dev, &(VkPipelineLayoutCreateInfo){
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = 1, .pSetLayouts = &dsl,
    }, NULL, &pl));

    VkShaderModule sm = make_shader(dev, spv_add_comp, sizeof(spv_add_comp));
    VkPipeline pipe;
    VK_CHECK(vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1, &(VkComputePipelineCreateInfo){
        .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
        .stage = {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
            .stage = VK_SHADER_STAGE_COMPUTE_BIT,
            .module = sm,
            .pName = "main",
        },
        .layout = pl,
    }, NULL, &pipe));

    VkDescriptorPool dp;
    VK_CHECK(vkCreateDescriptorPool(dev, &(VkDescriptorPoolCreateInfo){
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .maxSets = 1,
        .poolSizeCount = 1,
        .pPoolSizes = &(VkDescriptorPoolSize){ VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 2 },
    }, NULL, &dp));

    VkDescriptorSet ds;
    VK_CHECK(vkAllocateDescriptorSets(dev, &(VkDescriptorSetAllocateInfo){
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .descriptorPool = dp, .descriptorSetCount = 1, .pSetLayouts = &dsl,
    }, &ds));

    VkDescriptorBufferInfo dbi[2] = {
        { .buffer = bufs[0], .offset = 0, .range = sz },
        { .buffer = bufs[1], .offset = 0, .range = sz },
    };
    VkWriteDescriptorSet wds[2] = {
        { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = ds, .dstBinding = 0, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &dbi[0] },
        { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = ds, .dstBinding = 1, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &dbi[1] },
    };
    vkUpdateDescriptorSets(dev, 2, wds, 0, NULL);

    VkCommandBuffer cb;
    VK_CHECK(vkAllocateCommandBuffers(dev, &(VkCommandBufferAllocateInfo){
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1,
    }, &cb));

    VK_CHECK(vkBeginCommandBuffer(cb, &(VkCommandBufferBeginInfo){
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = 0,
    }));
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pl, 0, 1, &ds, 0, NULL);
    vkCmdDispatch(cb, N / 64, 1, 1);
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                         VK_PIPELINE_STAGE_HOST_BIT, 0, 1,
                         &(VkMemoryBarrier){
                             .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                             .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
                             .dstAccessMask = VK_ACCESS_HOST_READ_BIT,
                         }, 0, NULL, 0, NULL);
    VK_CHECK(vkEndCommandBuffer(cb));

    VkFence fence;
    VK_CHECK(vkCreateFence(dev, &(VkFenceCreateInfo){ .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO }, NULL, &fence));
    VK_CHECK(vkQueueSubmit(queue, 1, &(VkSubmitInfo){
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .commandBufferCount = 1, .pCommandBuffers = &cb,
    }, fence));
    VK_CHECK(vkWaitForFences(dev, 1, &fence, VK_TRUE, 5000000000ULL));

    VK_CHECK(vkInvalidateMappedMemoryRanges(dev, 1, &fl[1]));
    uint32_t ok = 0;
    for (uint32_t i = 0; i < N; i++) {
        uint32_t exp = (i + 100u) * 3u + 7u;
        if (p_out[i] == exp) ok++;
        else if (ok == 0 && i < 4)
            fprintf(stderr, "  mismatch[%u]: got=0x%x exp=0x%x\n", i, p_out[i], exp);
    }
    printf("[COMPUTE] %u/%u exact matches (out[0]=%u, out[1023]=%u) -> %s\n",
           ok, N, p_out[0], p_out[N - 1], ok == N ? "PASS" : "FAIL");
    if (ok == N && getenv("VKBASE_BENCH_TIMELINE")) {
        VkSemaphore semaphore;
        VK_CHECK(vkCreateSemaphore(dev, &(VkSemaphoreCreateInfo){
            .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO,
            .pNext = &(VkSemaphoreTypeCreateInfo){
                .sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO,
                .semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE,
            },
        }, NULL, &semaphore));
        uint64_t target = 0;
        VkSemaphoreWaitInfo wait_info = {
            .sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO,
            .semaphoreCount = 1, .pSemaphores = &semaphore, .pValues = &target,
        };
        VK_CHECK(vkWaitSemaphores(dev, &wait_info, 0));
        uint64_t start = now_us();
        enum { RUNS = 512 };
        for (unsigned r = 0; r < RUNS; ++r) {
            target++;
            if (vkWaitSemaphores(dev, &wait_info, 0) != VK_TIMEOUT)
                return 1;
            for (unsigned j = 0; j < N; ++j)
                p_in[j] = 31 * r + j;
            VK_CHECK(vkFlushMappedMemoryRanges(dev, 1, fl));
            VK_CHECK(vkQueueSubmit(queue, 1, &(VkSubmitInfo){
                .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
                .pNext = &(VkTimelineSemaphoreSubmitInfo){
                    .sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO,
                    .signalSemaphoreValueCount = 1, .pSignalSemaphoreValues = &target,
                },
                .commandBufferCount = 1, .pCommandBuffers = &cb,
                .signalSemaphoreCount = 1, .pSignalSemaphores = &semaphore,
            }, VK_NULL_HANDLE));
            VK_CHECK(vkWaitSemaphores(dev, &wait_info, 5000000000ULL));
            uint64_t value;
            VK_CHECK(vkGetSemaphoreCounterValue(dev, semaphore, &value));
            if (value != target)
                return 1;
            VK_CHECK(vkInvalidateMappedMemoryRanges(dev, 1, &fl[1]));
            for (unsigned j = 0; j < N; ++j) {
                if (p_out[j] != (31 * r + j) * 3u + 7u) {
                    fprintf(stderr, "Timeline mismatch run=%u index=%u\n", r, j);
                    return 1;
                }
            }
        }
        printf("[TIMELINE] count=%u checked=%u elapsed_us=%llu\n",
               RUNS, RUNS * N, (unsigned long long)(now_us() - start));
        VK_CHECK(vkQueueWaitIdle(queue));
        vkDestroySemaphore(dev, semaphore, NULL);
    }
    if (ok == N && getenv("VKBASE_BENCH_DISPATCH")) {
        enum { RUNS = 512 };
        uint64_t submit = 0, wait = 0;
        unsigned slow = 0;
        for (unsigned r = 0; r < RUNS; r++) {
            const uint32_t salt = 1000 + 13 * r;
            for (unsigned j = 0; j < N; j++)
                p_in[j] = j + salt;
            VK_CHECK(vkFlushMappedMemoryRanges(dev, 1, fl));
            VK_CHECK(vkResetFences(dev, 1, &fence));
            uint64_t start = now_us();
            VK_CHECK(vkQueueSubmit(queue, 1, &(VkSubmitInfo){
                .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
                .commandBufferCount = 1, .pCommandBuffers = &cb,
            }, fence));
            uint64_t issued = now_us();
            VK_CHECK(vkWaitForFences(dev, 1, &fence, VK_TRUE, 5000000000ULL));
            uint64_t end = now_us();
            submit += issued - start;
            wait += end - issued;
            slow += end - issued >= 750;
            VK_CHECK(vkInvalidateMappedMemoryRanges(dev, 1, &fl[1]));
            for (unsigned j = 0; j < N; j++) {
                if (p_out[j] != (j + salt) * 3u + 7u) {
                    fprintf(stderr, "Dispatch mismatch run=%u index=%u expected=%u got=%u in=%u last=%u\n",
                            r, j, (j + salt) * 3u + 7u, p_out[j], p_in[j], p_out[N - 1]);
                    return 1;
                }
            }
        }
        printf("[DISPATCH] count=%u checked=%u submit_us=%.2f wait_us=%.2f wait_ge750=%u\n",
               RUNS, RUNS * N, (double)submit / RUNS, (double)wait / RUNS, slow);
    }
    return ok == N ? 0 : 1;
}

static int compare_u64(const void *a, const void *b)
{
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return (x > y) - (x < y);
}

static int triangle_pixels_ok(const uint8_t *corner, const uint8_t *center)
{
    int corner_ok = (corner[0] == 0 && corner[1] >= 127 && corner[1] <= 128 && corner[2] == 255 && corner[3] == 255);
    int center_ok = (center[0] == 255 && center[1] == 0 && center[2] >= 203 && center[2] <= 205 && center[3] == 255);
    return corner_ok && center_ok;
}

static int run_triangle_test(VkPhysicalDevice phys, VkDevice dev, VkQueue queue,
                             VkCommandPool pool)
{
    const char *frame = getenv("VKBASE_BENCH_FRAME");
    const int full = frame && !strcmp(frame, "full");
    const uint32_t W = full ? 1200 : 256, H = full ? 2600 : 256;
    VkQueryPool queries = VK_NULL_HANDLE;
    VkPhysicalDeviceProperties props;
    if (frame) {
        uint32_t count = 1;
        VkQueueFamilyProperties family;
        vkGetPhysicalDeviceQueueFamilyProperties(phys, &count, &family);
        if (!count || family.timestampValidBits != 64)
            return 1;
        vkGetPhysicalDeviceProperties(phys, &props);
        VK_CHECK(vkCreateQueryPool(dev, &(VkQueryPoolCreateInfo){
            .sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO,
            .queryType = VK_QUERY_TYPE_TIMESTAMP, .queryCount = 2,
        }, NULL, &queries));
    }
    VkImage img;
    VK_CHECK(vkCreateImage(dev, &(VkImageCreateInfo){
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = VK_FORMAT_R8G8B8A8_UNORM,
        .extent = { W, H, 1 },
        .mipLevels = 1, .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
    }, NULL, &img));

    VkMemoryRequirements imr;
    vkGetImageMemoryRequirements(dev, img, &imr);
    uint32_t imt = find_mem_type(phys, imr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    VkDeviceMemory imem;
    VK_CHECK(vkAllocateMemory(dev, &(VkMemoryAllocateInfo){
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = imr.size, .memoryTypeIndex = imt,
    }, NULL, &imem));
    VK_CHECK(vkBindImageMemory(dev, img, imem, 0));

    VkImageView iv;
    VK_CHECK(vkCreateImageView(dev, &(VkImageViewCreateInfo){
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
        .image = img, .viewType = VK_IMAGE_VIEW_TYPE_2D,
        .format = VK_FORMAT_R8G8B8A8_UNORM,
        .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 },
    }, NULL, &iv));

    VkDeviceSize rbsz = frame ? 8 : (VkDeviceSize)W * H * 4;
    VkBuffer rb;
    VK_CHECK(vkCreateBuffer(dev, &(VkBufferCreateInfo){
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = rbsz, .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT,
    }, NULL, &rb));
    VkMemoryRequirements bmr;
    vkGetBufferMemoryRequirements(dev, rb, &bmr);
    uint32_t bmt = find_mem_type(phys, bmr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
    VkDeviceMemory bmem;
    VK_CHECK(vkAllocateMemory(dev, &(VkMemoryAllocateInfo){
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = bmr.size, .memoryTypeIndex = bmt,
    }, NULL, &bmem));
    VK_CHECK(vkBindBufferMemory(dev, rb, bmem, 0));

    VkAttachmentDescription att = {
        .format = VK_FORMAT_R8G8B8A8_UNORM,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
        .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        .finalLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
    };
    VkAttachmentReference aref = { .attachment = 0, .layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL };
    VkSubpassDescription sub = {
        .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
        .colorAttachmentCount = 1, .pColorAttachments = &aref,
    };
    VkRenderPass rp;
    VK_CHECK(vkCreateRenderPass(dev, &(VkRenderPassCreateInfo){
        .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
        .attachmentCount = 1, .pAttachments = &att,
        .subpassCount = 1, .pSubpasses = &sub,
    }, NULL, &rp));

    VkFramebuffer fb;
    VK_CHECK(vkCreateFramebuffer(dev, &(VkFramebufferCreateInfo){
        .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
        .renderPass = rp, .attachmentCount = 1, .pAttachments = &iv,
        .width = W, .height = H, .layers = 1,
    }, NULL, &fb));

    VkPipelineLayout pl;
    VK_CHECK(vkCreatePipelineLayout(dev, &(VkPipelineLayoutCreateInfo){
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
    }, NULL, &pl));

    VkShaderModule vs = make_shader(dev, spv_tri_vert, sizeof(spv_tri_vert));
    VkShaderModule fs = make_shader(dev, spv_tri_frag, sizeof(spv_tri_frag));
    VkPipelineShaderStageCreateInfo stages[2] = {
        { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = vs, .pName = "main" },
        { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = fs, .pName = "main" },
    };
    VkViewport vp = { 0, 0, (float)W, (float)H, 0.0f, 1.0f };
    VkRect2D sc = { {0, 0}, {W, H} };
    VkPipelineColorBlendAttachmentState cba = { .colorWriteMask = 0xF };
    VkPipeline pipe;
    VK_CHECK(vkCreateGraphicsPipelines(dev, VK_NULL_HANDLE, 1, &(VkGraphicsPipelineCreateInfo){
        .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
        .stageCount = 2, .pStages = stages,
        .pVertexInputState = &(VkPipelineVertexInputStateCreateInfo){ .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO },
        .pInputAssemblyState = &(VkPipelineInputAssemblyStateCreateInfo){ .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST },
        .pViewportState = &(VkPipelineViewportStateCreateInfo){ .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .pViewports = &vp, .scissorCount = 1, .pScissors = &sc },
        .pRasterizationState = &(VkPipelineRasterizationStateCreateInfo){ .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO, .polygonMode = VK_POLYGON_MODE_FILL, .cullMode = VK_CULL_MODE_NONE, .lineWidth = 1.0f },
        .pMultisampleState = &(VkPipelineMultisampleStateCreateInfo){ .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO, .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT },
        .pColorBlendState = &(VkPipelineColorBlendStateCreateInfo){ .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, .attachmentCount = 1, .pAttachments = &cba },
        .layout = pl, .renderPass = rp, .subpass = 0,
    }, NULL, &pipe));

    VkCommandBuffer cb;
    VK_CHECK(vkAllocateCommandBuffers(dev, &(VkCommandBufferAllocateInfo){
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1,
    }, &cb));

    VK_CHECK(vkBeginCommandBuffer(cb, &(VkCommandBufferBeginInfo){
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = frame ? 0 : VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
    }));
    if (frame) {
        vkCmdResetQueryPool(cb, queries, 0, 2);
        vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, queries, 0);
    }
    VkClearValue cv = { .color = { .float32 = { 0.0f, 0.5f, 1.0f, 1.0f } } };
    vkCmdBeginRenderPass(cb, &(VkRenderPassBeginInfo){
        .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
        .renderPass = rp, .framebuffer = fb,
        .renderArea = { {0, 0}, {W, H} },
        .clearValueCount = 1, .pClearValues = &cv,
    }, VK_SUBPASS_CONTENTS_INLINE);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
    vkCmdDraw(cb, 3, 1, 0, 0);
    vkCmdEndRenderPass(cb);
    if (frame)
        vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, queries, 1);

    VkImageMemoryBarrier bar = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
        .newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = img,
        .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 },
    };
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                         VK_PIPELINE_STAGE_TRANSFER_BIT, 0,
                         0, NULL, 0, NULL, 1, &bar);

    VkBufferImageCopy bic = {
        .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
        .imageExtent = { W, H, 1 },
    };
    if (frame) {
        bic.imageExtent = (VkExtent3D){ 1, 1, 1 };
        VkBufferImageCopy regions[] = { bic, bic };
        regions[1].bufferOffset = 4;
        regions[1].imageOffset = (VkOffset3D){ W / 2, H / 2, 0 };
        vkCmdCopyImageToBuffer(cb, img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, rb, 2, regions);
    } else {
        vkCmdCopyImageToBuffer(cb, img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, rb, 1, &bic);
    }
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                         0, 1, &(VkMemoryBarrier){
                             .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                             .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                             .dstAccessMask = VK_ACCESS_HOST_READ_BIT,
                         }, 0, NULL, 0, NULL);
    VK_CHECK(vkEndCommandBuffer(cb));

    VkFence fence;
    VK_CHECK(vkCreateFence(dev, &(VkFenceCreateInfo){ .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO }, NULL, &fence));
    VK_CHECK(vkQueueSubmit(queue, 1, &(VkSubmitInfo){
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .commandBufferCount = 1, .pCommandBuffers = &cb,
    }, fence));
    VK_CHECK(vkWaitForFences(dev, 1, &fence, VK_TRUE, 5000000000ULL));

    uint8_t *px = NULL;
    VK_CHECK(vkMapMemory(dev, bmem, 0, VK_WHOLE_SIZE, 0, (void **)&px));
    if (frame) {
        enum { RUNS = 256, WARMUP = 32 };
        uint64_t gpu[RUNS], wall[RUNS];
        for (int i = -WARMUP; i < RUNS; i++) {
            VK_CHECK(vkResetFences(dev, 1, &fence));
            uint64_t start = now_us();
            VK_CHECK(vkQueueSubmit(queue, 1, &(VkSubmitInfo){
                .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
                .commandBufferCount = 1, .pCommandBuffers = &cb,
            }, fence));
            VK_CHECK(vkWaitForFences(dev, 1, &fence, VK_TRUE, 5000000000ULL));
            uint64_t end = now_us();
            uint64_t ts[2];
            VK_CHECK(vkGetQueryPoolResults(dev, queries, 0, 2, sizeof(ts), ts,
                                           sizeof(ts[0]), VK_QUERY_RESULT_64_BIT |
                                           VK_QUERY_RESULT_WAIT_BIT));
            if (ts[1] <= ts[0]) {
                fprintf(stderr, "Invalid GPU timestamps at frame %d\n", i);
                return 1;
            }
            VK_CHECK(vkInvalidateMappedMemoryRanges(dev, 1, &(VkMappedMemoryRange){
                .sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE, .memory = bmem, .size = VK_WHOLE_SIZE,
            }));
            if (!triangle_pixels_ok(px, px + 4)) {
                fprintf(stderr, "Frame %d pixel mismatch\n", i);
                return 1;
            }
            if (i >= 0) {
                gpu[i] = (uint64_t)((ts[1] - ts[0]) * (double)props.limits.timestampPeriod);
                wall[i] = end - start;
            }
        }
        qsort(gpu, RUNS, sizeof(gpu[0]), compare_u64);
        qsort(wall, RUNS, sizeof(wall[0]), compare_u64);
        printf("[FRAME] width=%u height=%u count=%d gpu_p50_us=%.3f gpu_p95_us=%.3f "
               "wall_p50_us=%llu wall_p95_us=%llu\n", W, H, RUNS,
               gpu[RUNS / 2 - 1] / 1000.0, gpu[(RUNS * 95 + 99) / 100 - 1] / 1000.0,
               (unsigned long long)wall[RUNS / 2 - 1],
               (unsigned long long)wall[(RUNS * 95 + 99) / 100 - 1]);
        vkDestroyQueryPool(dev, queries, NULL);
    }
    VK_CHECK(vkInvalidateMappedMemoryRanges(dev, 1, &(VkMappedMemoryRange){
        .sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE, .memory = bmem, .size = VK_WHOLE_SIZE,
    }));
    uint8_t *corner = px;
    uint8_t *center = px + (frame ? 4 : (H / 2 * W + W / 2) * 4);
    int valid = triangle_pixels_ok(corner, center);
    printf("[GRAPHICS] corner(0,0)=RGBA(%u,%u,%u,%u) center(%u,%u)=RGBA(%u,%u,%u,%u) -> %s\n",
           corner[0], corner[1], corner[2], corner[3], W / 2, H / 2,
           center[0], center[1], center[2], center[3],
           valid ? "PASS" : "FAIL");
    return valid ? 0 : 1;
}

static uint64_t now_us(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ull + (uint64_t)ts.tv_nsec / 1000ull;
}

static int run_perf_bench(VkPhysicalDevice phys, VkDevice dev, VkQueue queue, VkCommandPool pool)
{
    /* 1. Host-Visible 64KB BO alloc/map/write/free x 200 (exercises 14-bucket BO Cache) */
    uint32_t mtype = find_mem_type(phys, ~0u,
                                   VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                   VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    if (mtype == UINT32_MAX)
        mtype = find_mem_type(phys, ~0u, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
    if (mtype == UINT32_MAX)
        return 1;

    const int N_BO = 200;
    const VkDeviceSize bo_sz = 65536;
    uint64_t t0 = now_us();
    for (int i = 0; i < N_BO; i++) {
        VkDeviceMemory mem;
        VK_CHECK(vkAllocateMemory(dev, &(VkMemoryAllocateInfo){
            .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
            .allocationSize = bo_sz,
            .memoryTypeIndex = mtype,
        }, NULL, &mem));
        uint32_t *p = NULL;
        VK_CHECK(vkMapMemory(dev, mem, 0, bo_sz, 0, (void **)&p));
        p[0] = (uint32_t)i;
        vkUnmapMemory(dev, mem);
        vkFreeMemory(dev, mem, NULL);
    }
    uint64_t bo_us = now_us() - t0;
    printf("[BENCH-BO] %d x 64KB alloc+map+free = %.2f ms (%.1f us/op)\n",
           N_BO, bo_us / 1000.0, (double)bo_us / N_BO);

    /* 2. Empty command buffer submit + fence wait x 100 (exercises KCPU poll + shmem seqno) */
    VkCommandBuffer cb;
    VK_CHECK(vkAllocateCommandBuffers(dev, &(VkCommandBufferAllocateInfo){
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = pool,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
        .commandBufferCount = 1,
    }, &cb));
    VK_CHECK(vkBeginCommandBuffer(cb, &(VkCommandBufferBeginInfo){
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
    }));
    VK_CHECK(vkEndCommandBuffer(cb));

    VkFence fence;
    VK_CHECK(vkCreateFence(dev, &(VkFenceCreateInfo){
        .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO,
    }, NULL, &fence));

    const int N_SUB = 100;
    uint64_t wait_us = 0;
    t0 = now_us();
    for (int i = 0; i < N_SUB; i++) {
        VK_CHECK(vkResetFences(dev, 1, &fence));
        VK_CHECK(vkQueueSubmit(queue, 1, &(VkSubmitInfo){
            .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
            .commandBufferCount = 1,
            .pCommandBuffers = &cb,
        }, fence));
        uint64_t wait_start = now_us();
        VK_CHECK(vkWaitForFences(dev, 1, &fence, VK_TRUE, 5000000000ULL));
        wait_us += now_us() - wait_start;
    }
    uint64_t sub_us = now_us() - t0;
    printf("[BENCH-SUBMIT] %d x submit+wait = %.2f ms (%.1f us/submit)\n",
           N_SUB, sub_us / 1000.0, (double)sub_us / N_SUB);

    printf("[SPLIT] depth=1 reset_submit_us=%.2f wait_us=%.2f\n",
           (double)(sub_us - wait_us) / N_SUB, (double)wait_us / N_SUB);

    /* Give each in-flight submission a distinct command buffer. Fence the
     * last submit in each burst before reusing the buffers. */
    enum { MAX_DEPTH = 64, RUNS = 64 };
    VkCommandBuffer cmds[MAX_DEPTH];
    VK_CHECK(vkAllocateCommandBuffers(dev, &(VkCommandBufferAllocateInfo){
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = pool,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
        .commandBufferCount = MAX_DEPTH,
    }, cmds));
    for (unsigned i = 0; i < MAX_DEPTH; i++) {
        VK_CHECK(vkBeginCommandBuffer(cmds[i], &(VkCommandBufferBeginInfo){
            .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        }));
        VK_CHECK(vkEndCommandBuffer(cmds[i]));
    }
    for (unsigned depth = 16; depth <= MAX_DEPTH; depth *= 4) {
        uint64_t elapsed[RUNS], submit_total = 0, wait_total = 0;
        unsigned slow_submit = 0, slow_wait = 0;
        for (int run = -4; run < RUNS; run++) {
            VK_CHECK(vkResetFences(dev, 1, &fence));
            t0 = now_us();
            for (unsigned i = 0; i < depth; i++) {
                VK_CHECK(vkQueueSubmit(queue, 1, &(VkSubmitInfo){
                    .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
                    .commandBufferCount = 1,
                    .pCommandBuffers = &cmds[i],
                }, i + 1 == depth ? fence : VK_NULL_HANDLE));
            }
            uint64_t wait_start = now_us();
            VK_CHECK(vkWaitForFences(dev, 1, &fence, VK_TRUE, 5000000000ULL));
            if (run >= 0) {
                uint64_t end = now_us();
                uint64_t us = end - t0;
                submit_total += wait_start - t0;
                wait_total += end - wait_start;
                slow_submit += wait_start - t0 >= 750;
                slow_wait += end - wait_start >= 750;
                int j = run;
                while (j && elapsed[j - 1] > us) {
                    elapsed[j] = elapsed[j - 1];
                    j--;
                }
                elapsed[j] = us;
            }
        }
        printf("[SPLIT] depth=%u submit_us=%.2f wait_us=%.2f submit_ge750=%u wait_ge750=%u runs=%u\n",
               depth, (double)submit_total / RUNS, (double)wait_total / RUNS,
               slow_submit, slow_wait, RUNS);
        printf("[BENCH-BURST] depth=%u batch_us p50=%llu p95=%llu\n", depth,
               (unsigned long long)elapsed[RUNS / 2 - 1],
               (unsigned long long)elapsed[(RUNS * 95 + 99) / 100 - 1]);
    }
    vkFreeCommandBuffers(dev, pool, MAX_DEPTH, cmds);

    vkDestroyFence(dev, fence, NULL);
    vkFreeCommandBuffers(dev, pool, 1, &cb);
    return 0;
}

int main(void)
{
    VkInstance inst;
    VK_CHECK(vkCreateInstance(&(VkInstanceCreateInfo){
        .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
        .pApplicationInfo = &(VkApplicationInfo){
            .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
            .apiVersion = VK_API_VERSION_1_3,
        },
    }, NULL, &inst));

    uint32_t count = 1;
    VkPhysicalDevice phys = VK_NULL_HANDLE;
    VK_CHECK(vkEnumeratePhysicalDevices(inst, &count, &phys));
    VkPhysicalDeviceProperties props;
    vkGetPhysicalDeviceProperties(phys, &props);
    printf("[DEVICE] %s (API %u.%u.%u)\n", props.deviceName,
           VK_VERSION_MAJOR(props.apiVersion),
           VK_VERSION_MINOR(props.apiVersion),
           VK_VERSION_PATCH(props.apiVersion));

    float prio = 1.0f;
    VkDevice dev;
    VK_CHECK(vkCreateDevice(phys, &(VkDeviceCreateInfo){
        .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .pNext = getenv("VKBASE_BENCH_TIMELINE") ? &(VkPhysicalDeviceTimelineSemaphoreFeatures){
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES,
            .timelineSemaphore = VK_TRUE,
        } : NULL,
        .queueCreateInfoCount = 1,
        .pQueueCreateInfos = &(VkDeviceQueueCreateInfo){
            .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
            .queueFamilyIndex = 0, .queueCount = 1, .pQueuePriorities = &prio,
        },
    }, NULL, &dev));

    VkQueue queue;
    vkGetDeviceQueue(dev, 0, 0, &queue);
    VkCommandPool pool;
    VK_CHECK(vkCreateCommandPool(dev, &(VkCommandPoolCreateInfo){
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .queueFamilyIndex = 0,
    }, NULL, &pool));

    int r1 = run_compute_test(phys, dev, queue, pool);
    int r2 = run_triangle_test(phys, dev, queue, pool);
    int r3 = (r1 == 0 && r2 == 0) ? run_perf_bench(phys, dev, queue, pool) : 1;
    return (r1 == 0 && r2 == 0 && r3 == 0) ? 0 : 1;
}
