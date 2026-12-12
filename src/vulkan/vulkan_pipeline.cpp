#include "vulkan/vulkan_pipeline.hpp"

#include "vulkan/vulkan_result.hpp"

#include <utility>

namespace starforge::vulkan
{

std::expected<GraphicsPipeline, std::string>
GraphicsPipeline::create(const GraphicsPipelineConfig& config)
{
    // A null fragment shader is legal for depth-only pipelines (shadow pass).
    if (config.device == VK_NULL_HANDLE || config.vertexShader == VK_NULL_HANDLE ||
        config.pipelineLayout == VK_NULL_HANDLE)
    {
        return std::unexpected("Invalid graphics pipeline config");
    }

    GraphicsPipeline pipeline;
    pipeline.device_ = config.device;

    VkPipelineShaderStageCreateInfo vertStage{};
    vertStage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    vertStage.stage = VK_SHADER_STAGE_VERTEX_BIT;
    vertStage.module = config.vertexShader;
    vertStage.pName = "main";
    vertStage.pSpecializationInfo = config.specializationInfo;

    VkPipelineShaderStageCreateInfo fragStage{};
    fragStage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    fragStage.stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    fragStage.module = config.fragmentShader;
    fragStage.pName = "main";
    fragStage.pSpecializationInfo = config.specializationInfo;

    VkPipelineShaderStageCreateInfo stages[2] = {vertStage, fragStage};
    const bool hasFragment = config.fragmentShader != VK_NULL_HANDLE;
    const std::uint32_t stageCount = hasFragment ? 2u : 1u;

    // Dynamic rendering: no vertex input (BDA in shaders), no vertex binding.
    VkPipelineVertexInputStateCreateInfo vertexInput{};
    vertexInput.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;

    VkPipelineInputAssemblyStateCreateInfo inputAssembly{};
    inputAssembly.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
    inputAssembly.topology = config.topology;
    inputAssembly.primitiveRestartEnable = VK_FALSE;

    // Positive unsigned dimensions for the scissor; Vulkan Y-flip is the
    // negative viewport height. (Casting the negative height to uint32
    // would be undefined behavior.)
    const float vpWidth = config.viewportWidth > 0.0f ? config.viewportWidth : 1.0f;
    const float vpHeight = config.viewportHeight > 0.0f ? config.viewportHeight : 1.0f;

    VkViewport viewport{};
    viewport.x = 0.0f;
    viewport.y = vpHeight;
    viewport.width = vpWidth;
    viewport.height = -vpHeight; // Vulkan flipped-Y convention
    viewport.minDepth = 0.0f;
    viewport.maxDepth = 1.0f;

    VkRect2D scissor{};
    scissor.offset = {0, 0};
    scissor.extent = {static_cast<std::uint32_t>(vpWidth),
                      static_cast<std::uint32_t>(vpHeight)};

    VkPipelineViewportStateCreateInfo viewportState{};
    viewportState.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
    viewportState.viewportCount = 1;
    viewportState.pViewports = &viewport;
    viewportState.scissorCount = 1;
    viewportState.pScissors = &scissor;

    // Dynamic viewport and scissor (required for vkCmdSetViewport/Scissor).
    const VkDynamicState dynamicStates[] = {
        VK_DYNAMIC_STATE_VIEWPORT,
        VK_DYNAMIC_STATE_SCISSOR,
    };
    VkPipelineDynamicStateCreateInfo dynamicStateInfo{};
    dynamicStateInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
    dynamicStateInfo.dynamicStateCount = 2;
    dynamicStateInfo.pDynamicStates = dynamicStates;

    VkPipelineRasterizationStateCreateInfo rasterizer{};
    rasterizer.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
    rasterizer.depthClampEnable = VK_FALSE;
    rasterizer.rasterizerDiscardEnable = VK_FALSE;
    rasterizer.polygonMode = VK_POLYGON_MODE_FILL;
    rasterizer.lineWidth = 1.0f;
    rasterizer.cullMode = config.cullFrontFace ? VK_CULL_MODE_FRONT_BIT
                               : config.backfaceCulling ? VK_CULL_MODE_BACK_BIT
                                                        : VK_CULL_MODE_NONE;
    rasterizer.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;

    VkPipelineMultisampleStateCreateInfo multisampling{};
    multisampling.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
    multisampling.sampleShadingEnable = VK_FALSE;
    multisampling.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;

    const bool hasDepth = (config.depthFormat != VK_FORMAT_UNDEFINED);
    VkPipelineDepthStencilStateCreateInfo depthStencil{};
    depthStencil.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
    // Depth-only / color-only pipelines must not enable depth when the
    // depth attachment format is UNDEFINED (VUID-06540).
    depthStencil.depthTestEnable = (hasDepth && config.depthTest) ? VK_TRUE : VK_FALSE;
    depthStencil.depthWriteEnable = (hasDepth && config.depthWrite) ? VK_TRUE : VK_FALSE;
    depthStencil.depthCompareOp = config.depthCompare;
    depthStencil.depthBoundsTestEnable = VK_FALSE;
    depthStencil.stencilTestEnable = VK_FALSE;

    VkPipelineColorBlendAttachmentState colorBlendAttachment{};
    colorBlendAttachment.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                                         VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
    colorBlendAttachment.blendEnable = config.blendEnable ? VK_TRUE : VK_FALSE;
    colorBlendAttachment.srcColorBlendFactor = config.blendSrcFactor;
    colorBlendAttachment.dstColorBlendFactor = config.blendDstFactor;
    colorBlendAttachment.colorBlendOp = VK_BLEND_OP_ADD;
    colorBlendAttachment.srcAlphaBlendFactor = config.blendSrcAlphaFactor;
    colorBlendAttachment.dstAlphaBlendFactor = config.blendDstAlphaFactor;
    colorBlendAttachment.alphaBlendOp = VK_BLEND_OP_ADD;

    // Attachment count must match VkPipelineRenderingCreateInfo (06042).
    const bool hasColor = (config.colorFormat != VK_FORMAT_UNDEFINED);
    VkPipelineColorBlendStateCreateInfo colorBlending{};
    colorBlending.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
    colorBlending.logicOpEnable = VK_FALSE;
    colorBlending.attachmentCount = hasColor ? 1 : 0;
    colorBlending.pAttachments = hasColor ? &colorBlendAttachment : nullptr;

    // Dynamic rendering: specify color and depth formats at pipeline creation.
    VkFormat colorFormats[] = {config.colorFormat};
    VkPipelineRenderingCreateInfo renderingInfo{};
    renderingInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO;
    renderingInfo.colorAttachmentCount = hasColor ? 1 : 0;
    renderingInfo.pColorAttachmentFormats = hasColor ? colorFormats : nullptr;
    renderingInfo.depthAttachmentFormat = config.depthFormat;

    VkGraphicsPipelineCreateInfo pipelineInfo{};
    pipelineInfo.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
    pipelineInfo.pNext = &renderingInfo;
    pipelineInfo.stageCount = stageCount;
    pipelineInfo.pStages = stages;
    pipelineInfo.pVertexInputState = &vertexInput;
    pipelineInfo.pInputAssemblyState = &inputAssembly;
    pipelineInfo.pViewportState = &viewportState;
    pipelineInfo.pRasterizationState = &rasterizer;
    pipelineInfo.pMultisampleState = &multisampling;
    pipelineInfo.pDepthStencilState = &depthStencil;
    pipelineInfo.pColorBlendState = &colorBlending;
    pipelineInfo.pDynamicState = &dynamicStateInfo;
    pipelineInfo.layout = config.pipelineLayout;
    pipelineInfo.renderPass = VK_NULL_HANDLE; // dynamic rendering
    pipelineInfo.subpass = 0;

    if (const VkResult result = vkCreateGraphicsPipelines(config.device, VK_NULL_HANDLE, 1, &pipelineInfo, nullptr, &pipeline.pipeline_);
        result != VK_SUCCESS)
    {
        return std::unexpected(describeFailure("vkCreateGraphicsPipelines", result));
    }

    return pipeline;
}

GraphicsPipeline::~GraphicsPipeline()
{
    destroy();
}

GraphicsPipeline::GraphicsPipeline(GraphicsPipeline&& other) noexcept
    : device_(std::exchange(other.device_, VK_NULL_HANDLE)),
      pipeline_(std::exchange(other.pipeline_, VK_NULL_HANDLE))
{
}

GraphicsPipeline& GraphicsPipeline::operator=(GraphicsPipeline&& other) noexcept
{
    if (this != &other)
    {
        destroy();
        device_ = std::exchange(other.device_, VK_NULL_HANDLE);
        pipeline_ = std::exchange(other.pipeline_, VK_NULL_HANDLE);
    }
    return *this;
}

void GraphicsPipeline::destroy() noexcept
{
    if (device_ != VK_NULL_HANDLE && pipeline_ != VK_NULL_HANDLE)
    {
        vkDestroyPipeline(device_, pipeline_, nullptr);
    }
    device_ = VK_NULL_HANDLE;
    pipeline_ = VK_NULL_HANDLE;
}

void GraphicsPipeline::bindAndDraw(VkCommandBuffer cmd, std::uint32_t vertexCount,
                                  std::uint32_t indexCount, std::uint32_t instanceCount) const
{
    if (pipeline_ == VK_NULL_HANDLE)
    {
        return;
    }
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline_);
    if (indexCount > 0)
    {
        vkCmdDrawIndexed(cmd, indexCount, instanceCount, 0, 0, 0);
    }
    else
    {
        vkCmdDraw(cmd, vertexCount, instanceCount, 0, 0);
    }
}

std::expected<VkPipelineLayout, std::string>
createPushConstantPipelineLayout(VkDevice device, std::uint32_t pushConstantSize)
{
    if (device == VK_NULL_HANDLE)
    {
        return std::unexpected("Invalid device for pipeline layout");
    }

    VkPushConstantRange pushRange{};
    pushRange.stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
    pushRange.offset = 0;
    pushRange.size = (pushConstantSize + 3u) & ~3u; // Enforce 4-byte multiple

    VkPipelineLayoutCreateInfo layoutInfo{};
    layoutInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    layoutInfo.setLayoutCount = 0;
    layoutInfo.pSetLayouts = nullptr;
    layoutInfo.pushConstantRangeCount = (pushConstantSize > 0) ? 1 : 0;
    layoutInfo.pPushConstantRanges = (pushConstantSize > 0) ? &pushRange : nullptr;

    VkPipelineLayout layout = VK_NULL_HANDLE;
    if (const VkResult result = vkCreatePipelineLayout(device, &layoutInfo, nullptr, &layout);
        result != VK_SUCCESS)
    {
        return std::unexpected(describeFailure("vkCreatePipelineLayout", result));
    }
    return layout;
}

} // namespace starforge::vulkan
