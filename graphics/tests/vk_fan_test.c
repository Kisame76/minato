/* vk-fan-test: VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN inside a render pass whose attachments other draws use before and
   after it, the way 2D engines draw a filled convex path into a clip (Flutter's Impeller among them), on the Vulkan
   front over MoltenVK (graphics.vk_fan), with Android 15's answers from the emulator, where it runs as a shell
   program. Metal has no fans: MoltenVK draws each one as indexed triangles that a compute pass writes, and that pass
   ends the render pass and begins it again, so attachments whose contents live only in the tile (lazily allocated
   memory, Metal's memoryless storage) lose what the draws before the fan put there.

   Each scene is one render pass on a 64 x 64 target with 4 samples: a colour attachment resolved into a single
   sample image, and a depth/stencil attachment. Its draws: a blue square over everything; a clip, the column
   x = 16 .. 48, that writes stencil 1 and no colour; the shape, a red octagon of radius 24 around the middle with the
   stencil test "equal 1"; and a green square with the test "equal 0". Four pixels away from every edge are read back:
   the middle (red), the clip's column above the octagon (blue), and two outside the column (green). The shape is
   drawn as a fan by vkCmdDraw, by vkCmdDrawIndexed, by vkCmdDrawIndirect, as two fans of one vkCmdDrawIndexed with
   primitive restart between them, and as a triangle list, which needs no conversion. Every scene runs with transient
   attachments in lazily allocated memory where the device has it ("memoryless", as Impeller allocates its
   multisample and stencil attachments), and with attachments in device local memory that are stored ("stored").
   Last, a convex path as Impeller draws it into memoryless attachments: two fans with a restart, or two triangle
   strips with a restart where the device lists VK_KHR_portability_subset, which it then enables (Impeller's
   CapabilitiesVK::SupportsTriangleFan).

   No value of a driver alone is printed on stdout: what the device is, which memory the attachments got and the
   memoryless fans, which MoltenVK loses (a limit in docs/COMPATIBILITY.md), go to stderr, which
   VK_FAN_NO_DEVICE_LINES leaves empty. VK_FAN_MAIN and SAY let an app run the same test. */
/* VK_KHR_portability_subset's name and features, which vulkan_beta.h has. */
#define VK_ENABLE_BETA_EXTENSIONS
#include <vulkan/vulkan.h>

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Where the lines go: stdout, or the app's log; the device's own lines: stderr, or the app's device log. */
#ifndef SAY
#define SAY printf
#endif
#ifndef DEVICE_SAY
#ifdef VK_FAN_NO_DEVICE_LINES
#define DEVICE_SAY(...) ((void)0)
#else
#define DEVICE_SAY(...) fprintf(stderr, __VA_ARGS__)
#endif
#endif
#ifndef VK_FAN_MAIN
#define VK_FAN_MAIN main
#endif

enum { SIDE = 64, SAMPLES = VK_SAMPLE_COUNT_4_BIT, RESTART = 0xffff };

static const uint32_t vertex_code[] =
#include "vk_fan_test.vert.inc"
    ;
static const uint32_t fragment_code[] =
#include "vk_fan_test.frag.inc"
    ;

static VkInstance instance;
static VkPhysicalDevice physical;
static VkDevice device;
static VkQueue queue;
static uint32_t family;
static VkCommandPool pool;
static VkFormat depth_format;
static int portability;

static void check(const char *what, VkResult result) {
    if (result != VK_SUCCESS) {
        SAY("%s: %d\n", what, result);
        exit(1);
    }
}

/* The lowest memory type of `bits` with all of `flags`, or UINT32_MAX. */
static uint32_t memory_type(uint32_t bits, VkMemoryPropertyFlags flags) {
    VkPhysicalDeviceMemoryProperties memory;
    vkGetPhysicalDeviceMemoryProperties(physical, &memory);
    for (uint32_t index = 0; index < memory.memoryTypeCount; index++) {
        if ((bits & (1u << index)) != 0 && (memory.memoryTypes[index].propertyFlags & flags) == flags) {
            return index;
        }
    }
    return UINT32_MAX;
}

/* The shapes' vertices, in normalized device coordinates (x right, y down, -1 .. 1 across the 64 pixels). */
enum { COVER = 0, CLIP = 6, FAN = 12, HALVES = 22, LIST = 32, VERTICES = 56 };
static float vertices[VERTICES][2];

static void rectangle(int first, float left, float top, float right, float bottom) {
    const float corners[6][2] = {{left, top}, {right, top}, {right, bottom}, {left, top}, {right, bottom},
                                 {left, bottom}};
    memcpy(vertices[first], corners, sizeof corners);
}

static void shapes(void) {
    rectangle(COVER, -1, -1, 1, 1);
    rectangle(CLIP, -0.5f, -1, 0.5f, 1);
    /* The octagon: its middle, then its eight corners and the first again (a fan of eight triangles). */
    static const float corner[8][2] = {{0.75f, 0}, {0.53033f, 0.53033f}, {0, 0.75f}, {-0.53033f, 0.53033f},
                                       {-0.75f, 0}, {-0.53033f, -0.53033f}, {0, -0.75f}, {0.53033f, -0.53033f}};
    vertices[FAN][0] = vertices[FAN][1] = 0;
    for (int index = 0; index <= 8; index++) {
        memcpy(vertices[FAN + 1 + index], corner[index % 8], sizeof corner[0]);
    }
    /* The same octagon as two fans of four triangles each, for the indexed draw with restart: their vertices are
       the fan's, so HALVES is only the list's place. */
    for (int index = 0; index < 10; index++) {
        memcpy(vertices[HALVES + index], vertices[FAN + index], sizeof vertices[0]);
    }
    for (int index = 0; index < 8; index++) {
        memcpy(vertices[LIST + index * 3], vertices[FAN], sizeof vertices[0]);
        memcpy(vertices[LIST + index * 3 + 1], corner[index], sizeof corner[0]);
        memcpy(vertices[LIST + index * 3 + 2], corner[(index + 1) % 8], sizeof corner[0]);
    }
}

/* The indexed fan's indices, then the two halves with a restart between them, as fans and as strips that zigzag
   across each half (both from HALVES). */
static const uint16_t indices[] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 0, 1, 2, 3, 4, 5, RESTART, 0, 5, 6, 7, 8, 9,
                                   0, 1, 5, 2, 4, 3, RESTART, 0, 5, 9, 6, 8, 7};
enum { FAN_INDICES = 10, HALVES_FIRST = 10, HALVES_INDICES = 13, STRIPS_FIRST = 23, STRIPS_INDICES = 13 };

typedef struct {
    VkBuffer buffer;
    VkDeviceMemory memory;
    void *mapped;
} Buffer;

static Buffer buffer(VkDeviceSize size, VkBufferUsageFlags usage) {
    Buffer made;
    VkBufferCreateInfo info = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size, .usage = usage,
                               .sharingMode = VK_SHARING_MODE_EXCLUSIVE};
    check("vkCreateBuffer", vkCreateBuffer(device, &info, NULL, &made.buffer));
    VkMemoryRequirements needs;
    vkGetBufferMemoryRequirements(device, made.buffer, &needs);
    VkMemoryAllocateInfo allocate = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = needs.size,
        .memoryTypeIndex = memory_type(needs.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                                                 VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)};
    check("vkAllocateMemory (buffer)", vkAllocateMemory(device, &allocate, NULL, &made.memory));
    check("vkBindBufferMemory", vkBindBufferMemory(device, made.buffer, made.memory, 0));
    check("vkMapMemory", vkMapMemory(device, made.memory, 0, VK_WHOLE_SIZE, 0, &made.mapped));
    return made;
}

static void free_buffer(Buffer *made) {
    vkDestroyBuffer(device, made->buffer, NULL);
    vkFreeMemory(device, made->memory, NULL);
}

typedef struct {
    VkImage image;
    VkImageView view;
    VkDeviceMemory memory;
    int lazy;
} Image;

/* A 64 x 64 image; transient ones go into lazily allocated memory where the device has it. */
static Image image(VkFormat format, VkSampleCountFlagBits samples, VkImageUsageFlags usage, VkImageAspectFlags aspect) {
    Image made = {0};
    VkImageCreateInfo info = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D,
                              .format = format, .extent = {SIDE, SIDE, 1}, .mipLevels = 1, .arrayLayers = 1,
                              .samples = samples, .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = usage,
                              .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
                              .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED};
    check("vkCreateImage", vkCreateImage(device, &info, NULL, &made.image));
    VkMemoryRequirements needs;
    vkGetImageMemoryRequirements(device, made.image, &needs);
    uint32_t type = UINT32_MAX;
    if ((usage & VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT) != 0) {
        type = memory_type(needs.memoryTypeBits, VK_MEMORY_PROPERTY_LAZILY_ALLOCATED_BIT);
        made.lazy = type != UINT32_MAX;
    }
    if (type == UINT32_MAX) {
        type = memory_type(needs.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    }
    VkMemoryAllocateInfo allocate = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                                     .allocationSize = needs.size, .memoryTypeIndex = type};
    check("vkAllocateMemory (image)", vkAllocateMemory(device, &allocate, NULL, &made.memory));
    check("vkBindImageMemory", vkBindImageMemory(device, made.image, made.memory, 0));
    VkImageViewCreateInfo view = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = made.image,
                                  .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = format,
                                  .subresourceRange = {aspect, 0, 1, 0, 1}};
    check("vkCreateImageView", vkCreateImageView(device, &view, NULL, &made.view));
    return made;
}

static void free_image(Image *made) {
    vkDestroyImageView(device, made->view, NULL);
    vkDestroyImage(device, made->image, NULL);
    vkFreeMemory(device, made->memory, NULL);
}

static VkShaderModule module(const uint32_t *code, size_t size) {
    VkShaderModuleCreateInfo info = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = size,
                                     .pCode = code};
    VkShaderModule made;
    check("vkCreateShaderModule", vkCreateShaderModule(device, &info, NULL, &made));
    return made;
}

/* What a draw does with the stencil: nothing, write 1 everywhere it covers, or test "equal" against its value. */
enum Stencil { STENCIL_NONE, STENCIL_WRITE, STENCIL_EQUAL };

static VkPipeline pipeline(VkRenderPass pass, VkPipelineLayout layout, VkShaderModule vertex, VkShaderModule fragment,
                           VkPrimitiveTopology topology, VkBool32 restart, enum Stencil stencil, uint32_t reference) {
    const VkPipelineShaderStageCreateInfo stages[2] = {
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT,
         .module = vertex, .pName = "main"},
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
         .module = fragment, .pName = "main"}};
    const VkVertexInputBindingDescription binding = {0, sizeof vertices[0], VK_VERTEX_INPUT_RATE_VERTEX};
    const VkVertexInputAttributeDescription attribute = {0, 0, VK_FORMAT_R32G32_SFLOAT, 0};
    const VkPipelineVertexInputStateCreateInfo input = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO, .vertexBindingDescriptionCount = 1,
        .pVertexBindingDescriptions = &binding, .vertexAttributeDescriptionCount = 1,
        .pVertexAttributeDescriptions = &attribute};
    const VkPipelineInputAssemblyStateCreateInfo assembly = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, .topology = topology,
        .primitiveRestartEnable = restart};
    const VkViewport viewport = {0, 0, SIDE, SIDE, 0, 1};
    const VkRect2D scissor = {{0, 0}, {SIDE, SIDE}};
    const VkPipelineViewportStateCreateInfo view = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
                                                    .viewportCount = 1, .pViewports = &viewport,
                                                    .scissorCount = 1, .pScissors = &scissor};
    const VkPipelineRasterizationStateCreateInfo raster = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO, .polygonMode = VK_POLYGON_MODE_FILL,
        .cullMode = VK_CULL_MODE_NONE, .frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE, .lineWidth = 1};
    const VkPipelineMultisampleStateCreateInfo samples = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO, .rasterizationSamples = SAMPLES};
    const VkStencilOpState op = {
        .failOp = VK_STENCIL_OP_KEEP,
        .passOp = stencil == STENCIL_WRITE ? VK_STENCIL_OP_REPLACE : VK_STENCIL_OP_KEEP,
        .depthFailOp = VK_STENCIL_OP_KEEP,
        .compareOp = stencil == STENCIL_EQUAL ? VK_COMPARE_OP_EQUAL : VK_COMPARE_OP_ALWAYS,
        .compareMask = 0xff, .writeMask = 0xff, .reference = reference};
    const VkPipelineDepthStencilStateCreateInfo depth = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO,
        .stencilTestEnable = stencil != STENCIL_NONE, .front = op, .back = op};
    const VkPipelineColorBlendAttachmentState blend = {
        .colorWriteMask = stencil == STENCIL_WRITE ? 0 : VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                                                             VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT};
    const VkPipelineColorBlendStateCreateInfo colors = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, .attachmentCount = 1,
        .pAttachments = &blend};
    const VkGraphicsPipelineCreateInfo info = {
        .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .stageCount = 2, .pStages = stages,
        .pVertexInputState = &input, .pInputAssemblyState = &assembly, .pViewportState = &view,
        .pRasterizationState = &raster, .pMultisampleState = &samples, .pDepthStencilState = &depth,
        .pColorBlendState = &colors, .layout = layout, .renderPass = pass};
    VkPipeline made;
    check("vkCreateGraphicsPipelines", vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &info, NULL, &made));
    return made;
}

/* How the shape is drawn. */
enum Draw { DRAW_FAN, DRAW_INDEXED, DRAW_INDIRECT, DRAW_RESTART, DRAW_LIST, DRAW_STRIPS, DRAWS };
static const char *const draw_names[DRAWS] = {"a fan (vkCmdDraw)", "a fan (vkCmdDrawIndexed)",
                                              "a fan (vkCmdDrawIndirect)", "two fans with a restart",
                                              "a triangle list", "two strips with a restart"};

static const char *color_name(const uint8_t *pixel) {
    static char other[32];
    const uint32_t value = (uint32_t)pixel[0] << 24 | (uint32_t)pixel[1] << 16 | (uint32_t)pixel[2] << 8 | pixel[3];
    switch (value) {
        case 0xff0000ffu: return "red";
        case 0x00ff00ffu: return "green";
        case 0x0000ffffu: return "blue";
        case 0x000000ffu: return "black";
        default:
            snprintf(other, sizeof other, "other %08x", value);
            return other;
    }
}

/* One scene: the render pass of `stored` attachments or memoryless ones, the shape drawn as `draw`, its line named
   `name` (the draw's own if NULL), on stderr for a device line. */
static void scene(int stored, enum Draw draw, const char *name, int device_line) {
    const VkImageUsageFlags transient = stored ? 0 : VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT;
    Image color = image(VK_FORMAT_R8G8B8A8_UNORM, SAMPLES, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | transient,
                        VK_IMAGE_ASPECT_COLOR_BIT);
    Image stencil = image(depth_format, SAMPLES, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | transient,
                          VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT);
    Image resolve = image(VK_FORMAT_R8G8B8A8_UNORM, VK_SAMPLE_COUNT_1_BIT,
                          VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                          VK_IMAGE_ASPECT_COLOR_BIT);
    if (draw == DRAW_FAN) {
        DEVICE_SAY("%s: colour %s, depth/stencil %s\n", stored ? "stored" : "memoryless",
                   color.lazy ? "lazily allocated" : "device local",
                   stencil.lazy ? "lazily allocated" : "device local");
    }
    const VkAttachmentStoreOp keep = stored ? VK_ATTACHMENT_STORE_OP_STORE : VK_ATTACHMENT_STORE_OP_DONT_CARE;
    const VkAttachmentDescription attachments[3] = {
        {0, VK_FORMAT_R8G8B8A8_UNORM, SAMPLES, VK_ATTACHMENT_LOAD_OP_CLEAR, keep, VK_ATTACHMENT_LOAD_OP_DONT_CARE,
         VK_ATTACHMENT_STORE_OP_DONT_CARE, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL},
        {0, VK_FORMAT_R8G8B8A8_UNORM, VK_SAMPLE_COUNT_1_BIT, VK_ATTACHMENT_LOAD_OP_DONT_CARE,
         VK_ATTACHMENT_STORE_OP_STORE, VK_ATTACHMENT_LOAD_OP_DONT_CARE, VK_ATTACHMENT_STORE_OP_DONT_CARE,
         VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL},
        {0, depth_format, SAMPLES, VK_ATTACHMENT_LOAD_OP_CLEAR, keep, VK_ATTACHMENT_LOAD_OP_CLEAR, keep,
         VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL}};
    const VkAttachmentReference color_ref = {0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    const VkAttachmentReference resolve_ref = {1, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    const VkAttachmentReference stencil_ref = {2, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};
    const VkSubpassDescription subpass = {.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
                                          .colorAttachmentCount = 1, .pColorAttachments = &color_ref,
                                          .pResolveAttachments = &resolve_ref,
                                          .pDepthStencilAttachment = &stencil_ref};
    const VkSubpassDependency after = {0, VK_SUBPASS_EXTERNAL, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                                       VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                                       VK_ACCESS_TRANSFER_READ_BIT, 0};
    const VkRenderPassCreateInfo pass_info = {.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
                                              .attachmentCount = 3, .pAttachments = attachments,
                                              .subpassCount = 1, .pSubpasses = &subpass,
                                              .dependencyCount = 1, .pDependencies = &after};
    VkRenderPass pass;
    check("vkCreateRenderPass", vkCreateRenderPass(device, &pass_info, NULL, &pass));
    const VkImageView views[3] = {color.view, resolve.view, stencil.view};
    const VkFramebufferCreateInfo frame_info = {.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
                                                .renderPass = pass, .attachmentCount = 3, .pAttachments = views,
                                                .width = SIDE, .height = SIDE, .layers = 1};
    VkFramebuffer frame;
    check("vkCreateFramebuffer", vkCreateFramebuffer(device, &frame_info, NULL, &frame));

    const VkPushConstantRange range = {VK_SHADER_STAGE_FRAGMENT_BIT, 0, 16};
    const VkPipelineLayoutCreateInfo layout_info = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
                                                    .pushConstantRangeCount = 1, .pPushConstantRanges = &range};
    VkPipelineLayout layout;
    check("vkCreatePipelineLayout", vkCreatePipelineLayout(device, &layout_info, NULL, &layout));
    VkShaderModule vertex = module(vertex_code, sizeof vertex_code);
    VkShaderModule fragment = module(fragment_code, sizeof fragment_code);
    const VkPrimitiveTopology shape_topology = draw == DRAW_LIST     ? VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST
                                               : draw == DRAW_STRIPS ? VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP
                                                                     : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN;
    VkPipeline cover = pipeline(pass, layout, vertex, fragment, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, VK_FALSE,
                                STENCIL_NONE, 0);
    VkPipeline clip = pipeline(pass, layout, vertex, fragment, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, VK_FALSE,
                               STENCIL_WRITE, 1);
    VkPipeline shape = pipeline(pass, layout, vertex, fragment, shape_topology,
                                draw == DRAW_RESTART || draw == DRAW_STRIPS, STENCIL_EQUAL, 1);
    VkPipeline outside = pipeline(pass, layout, vertex, fragment, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, VK_FALSE,
                                  STENCIL_EQUAL, 0);

    Buffer vertex_buffer = buffer(sizeof vertices, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT);
    memcpy(vertex_buffer.mapped, vertices, sizeof vertices);
    Buffer index_buffer = buffer(sizeof indices, VK_BUFFER_USAGE_INDEX_BUFFER_BIT);
    memcpy(index_buffer.mapped, indices, sizeof indices);
    Buffer indirect = buffer(sizeof(VkDrawIndirectCommand), VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT);
    const VkDrawIndirectCommand command = {10, 1, FAN, 0};
    memcpy(indirect.mapped, &command, sizeof command);
    Buffer pixels = buffer((VkDeviceSize)SIDE * SIDE * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT);

    VkCommandBufferAllocateInfo allocate = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
                                            .commandPool = pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
                                            .commandBufferCount = 1};
    VkCommandBuffer commands;
    check("vkAllocateCommandBuffers", vkAllocateCommandBuffers(device, &allocate, &commands));
    VkCommandBufferBeginInfo begin = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                      .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    check("vkBeginCommandBuffer", vkBeginCommandBuffer(commands, &begin));
    const VkClearValue clears[3] = {{.color = {{0, 0, 0, 1}}}, {.color = {{0, 0, 0, 1}}},
                                    {.depthStencil = {1, 0}}};
    VkRenderPassBeginInfo pass_begin = {.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, .renderPass = pass,
                                        .framebuffer = frame, .renderArea = {{0, 0}, {SIDE, SIDE}},
                                        .clearValueCount = 3, .pClearValues = clears};
    vkCmdBeginRenderPass(commands, &pass_begin, VK_SUBPASS_CONTENTS_INLINE);
    const VkDeviceSize zero = 0;
    vkCmdBindVertexBuffers(commands, 0, 1, &vertex_buffer.buffer, &zero);
    static const float blue[4] = {0, 0, 1, 1}, red[4] = {1, 0, 0, 1}, green[4] = {0, 1, 0, 1};
    vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, cover);
    vkCmdPushConstants(commands, layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, 16, blue);
    vkCmdDraw(commands, 6, 1, COVER, 0);
    vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, clip);
    vkCmdDraw(commands, 6, 1, CLIP, 0);
    vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, shape);
    vkCmdPushConstants(commands, layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, 16, red);
    switch (draw) {
        case DRAW_FAN:
            vkCmdDraw(commands, 10, 1, FAN, 0);
            break;
        case DRAW_INDEXED:
            vkCmdBindIndexBuffer(commands, index_buffer.buffer, 0, VK_INDEX_TYPE_UINT16);
            vkCmdDrawIndexed(commands, FAN_INDICES, 1, 0, FAN, 0);
            break;
        case DRAW_INDIRECT:
            vkCmdDrawIndirect(commands, indirect.buffer, 0, 1, sizeof command);
            break;
        case DRAW_RESTART:
            vkCmdBindIndexBuffer(commands, index_buffer.buffer, 0, VK_INDEX_TYPE_UINT16);
            vkCmdDrawIndexed(commands, HALVES_INDICES, 1, HALVES_FIRST, HALVES, 0);
            break;
        case DRAW_STRIPS:
            vkCmdBindIndexBuffer(commands, index_buffer.buffer, 0, VK_INDEX_TYPE_UINT16);
            vkCmdDrawIndexed(commands, STRIPS_INDICES, 1, STRIPS_FIRST, HALVES, 0);
            break;
        default:
            vkCmdDraw(commands, 24, 1, LIST, 0);
            break;
    }
    vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, outside);
    vkCmdPushConstants(commands, layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, 16, green);
    vkCmdDraw(commands, 6, 1, COVER, 0);
    vkCmdEndRenderPass(commands);
    const VkBufferImageCopy region = {.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                                      .imageExtent = {SIDE, SIDE, 1}};
    vkCmdCopyImageToBuffer(commands, resolve.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, pixels.buffer, 1, &region);
    const VkMemoryBarrier host = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                                  .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                                  .dstAccessMask = VK_ACCESS_HOST_READ_BIT};
    vkCmdPipelineBarrier(commands, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &host, 0, NULL,
                         0, NULL);
    check("vkEndCommandBuffer", vkEndCommandBuffer(commands));
    VkFenceCreateInfo fence_info = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VkFence fence;
    check("vkCreateFence", vkCreateFence(device, &fence_info, NULL, &fence));
    VkSubmitInfo submit = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1,
                           .pCommandBuffers = &commands};
    check("vkQueueSubmit", vkQueueSubmit(queue, 1, &submit, fence));
    check("vkWaitForFences", vkWaitForFences(device, 1, &fence, VK_TRUE, 5000000000ull));

    /* The middle, the clip's column above the octagon, and two pixels left and right of the column. */
    static const int at[4][2] = {{32, 32}, {32, 3}, {4, 32}, {60, 60}};
    const uint8_t *read = pixels.mapped;
    char middle[32], column[32], left[32];
    snprintf(middle, sizeof middle, "%s", color_name(read + (at[0][1] * SIDE + at[0][0]) * 4));
    snprintf(column, sizeof column, "%s", color_name(read + (at[1][1] * SIDE + at[1][0]) * 4));
    snprintf(left, sizeof left, "%s", color_name(read + (at[2][1] * SIDE + at[2][0]) * 4));
    const char *right = color_name(read + (at[3][1] * SIDE + at[3][0]) * 4);
    if (device_line) {
        DEVICE_SAY("%s, %s: middle %s, column %s, outside %s and %s\n", stored ? "stored" : "memoryless",
                   name != NULL ? name : draw_names[draw], middle, column, left, right);
    } else {
        SAY("%s, %s: middle %s, column %s, outside %s and %s\n", stored ? "stored" : "memoryless",
            name != NULL ? name : draw_names[draw], middle, column, left, right);
    }

    vkDestroyFence(device, fence, NULL);
    vkFreeCommandBuffers(device, pool, 1, &commands);
    free_buffer(&pixels);
    free_buffer(&indirect);
    free_buffer(&index_buffer);
    free_buffer(&vertex_buffer);
    vkDestroyPipeline(device, outside, NULL);
    vkDestroyPipeline(device, shape, NULL);
    vkDestroyPipeline(device, clip, NULL);
    vkDestroyPipeline(device, cover, NULL);
    vkDestroyShaderModule(device, fragment, NULL);
    vkDestroyShaderModule(device, vertex, NULL);
    vkDestroyPipelineLayout(device, layout, NULL);
    vkDestroyFramebuffer(device, frame, NULL);
    vkDestroyRenderPass(device, pass, NULL);
    free_image(&resolve);
    free_image(&stencil);
    free_image(&color);
}

/* The first of the depth/stencil formats every Android and Apple GPU offers one of, with 4 samples. */
static VkFormat stencil_format(void) {
    static const VkFormat formats[] = {VK_FORMAT_D32_SFLOAT_S8_UINT, VK_FORMAT_D24_UNORM_S8_UINT};
    for (size_t index = 0; index < sizeof formats / sizeof *formats; index++) {
        VkImageFormatProperties properties;
        if (vkGetPhysicalDeviceImageFormatProperties(physical, formats[index], VK_IMAGE_TYPE_2D,
                                                     VK_IMAGE_TILING_OPTIMAL,
                                                     VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT, 0,
                                                     &properties) == VK_SUCCESS &&
            (properties.sampleCounts & SAMPLES) != 0) {
            return formats[index];
        }
    }
    return VK_FORMAT_UNDEFINED;
}

int VK_FAN_MAIN(void) {
    const VkApplicationInfo application = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
                                           .pApplicationName = "vk-fan-test", .apiVersion = VK_API_VERSION_1_1};
    const VkInstanceCreateInfo instance_info = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
                                                .pApplicationInfo = &application};
    check("vkCreateInstance", vkCreateInstance(&instance_info, NULL, &instance));
    uint32_t count = 1;
    VkResult listed = vkEnumeratePhysicalDevices(instance, &count, &physical);
    if ((listed != VK_SUCCESS && listed != VK_INCOMPLETE) || count == 0) {
        SAY("no physical device: %d\n", listed);
        return 1;
    }
    VkPhysicalDeviceProperties properties;
    vkGetPhysicalDeviceProperties(physical, &properties);
    VkQueueFamilyProperties families[8];
    uint32_t family_count = 8;
    vkGetPhysicalDeviceQueueFamilyProperties(physical, &family_count, families);
    for (family = 0; family < family_count; family++) {
        if ((families[family].queueFlags & VK_QUEUE_GRAPHICS_BIT) != 0) break;
    }
    const float priority = 1;
    const VkDeviceQueueCreateInfo queue_info = {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
                                                .queueFamilyIndex = family, .queueCount = 1,
                                                .pQueuePriorities = &priority};
    /* VK_KHR_portability_subset where the device lists it, enabled as the specification asks. */
    uint32_t listed_count = 0;
    check("vkEnumerateDeviceExtensionProperties",
          vkEnumerateDeviceExtensionProperties(physical, NULL, &listed_count, NULL));
    VkExtensionProperties *extensions = calloc(listed_count + 1, sizeof *extensions);
    check("vkEnumerateDeviceExtensionProperties",
          vkEnumerateDeviceExtensionProperties(physical, NULL, &listed_count, extensions));
    for (uint32_t index = 0; index < listed_count; index++) {
        portability |= strcmp(extensions[index].extensionName, VK_KHR_PORTABILITY_SUBSET_EXTENSION_NAME) == 0;
    }
    free(extensions);
    const char *const enabled[] = {VK_KHR_PORTABILITY_SUBSET_EXTENSION_NAME};
    const VkDeviceCreateInfo device_info = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .queueCreateInfoCount = 1,
                                            .pQueueCreateInfos = &queue_info,
                                            .enabledExtensionCount = (uint32_t)portability,
                                            .ppEnabledExtensionNames = enabled};
    check("vkCreateDevice", vkCreateDevice(physical, &device_info, NULL, &device));
    vkGetDeviceQueue(device, family, 0, &queue);
    const VkCommandPoolCreateInfo pool_info = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
                                               .queueFamilyIndex = family};
    check("vkCreateCommandPool", vkCreateCommandPool(device, &pool_info, NULL, &pool));
    depth_format = stencil_format();
    DEVICE_SAY("device: %s, depth/stencil %s\n", properties.deviceName,
               depth_format == VK_FORMAT_D32_SFLOAT_S8_UINT ? "D32_SFLOAT_S8_UINT" : "D24_UNORM_S8_UINT");
    if (portability) {
        VkPhysicalDevicePortabilitySubsetFeaturesKHR subset = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PORTABILITY_SUBSET_FEATURES_KHR};
        VkPhysicalDeviceFeatures2 features = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &subset};
        vkGetPhysicalDeviceFeatures2(physical, &features);
        DEVICE_SAY("VK_KHR_portability_subset listed and enabled, triangle fans: %s\n",
                   subset.triangleFans ? "yes" : "no");
    }
    SAY("a depth/stencil format with 4 samples: %s\n", depth_format != VK_FORMAT_UNDEFINED ? "yes" : "no");
    if (depth_format == VK_FORMAT_UNDEFINED) return 1;
    shapes();
    for (int stored = 0; stored <= 1; stored++) {
        for (int draw = 0; draw <= DRAW_LIST; draw++) {
            scene(stored, (enum Draw)draw, NULL, !stored && draw != DRAW_LIST);
        }
    }
    scene(0, portability ? DRAW_STRIPS : DRAW_RESTART, "a convex path as Impeller draws it", 0);
    vkDestroyCommandPool(device, pool, NULL);
    vkDestroyDevice(device, NULL);
    vkDestroyInstance(instance, NULL);
    SAY("done\n");
    return 0;
}
