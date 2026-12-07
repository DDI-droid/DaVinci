// #2b: Vulkan render target exported (opaque fd) -> cuImportExternalMemory + timeline semaphore -> NVENC.
#include <vulkan/vulkan.h>

#include "nvenc_util.h"
#include "scene.cuh"
#include "shaders/frag_spv.h"
#include "shaders/vert_spv.h"

#include <thread>

#define VKCK(x) do { VkResult v_ = (x); if (v_ != VK_SUCCESS) { std::fprintf(stderr, "%s:%d %s -> %d\n", __FILE__, __LINE__, #x, (int)v_); std::exit(10); } } while (0)

static uint32_t memType(VkPhysicalDevice pd, uint32_t bits, VkMemoryPropertyFlags want) {
    VkPhysicalDeviceMemoryProperties mp;
    vkGetPhysicalDeviceMemoryProperties(pd, &mp);
    for (uint32_t i = 0; i < mp.memoryTypeCount; ++i)
        if ((bits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & want) == want) return i;
    std::exit(11);
}

static VkShaderModule shader(VkDevice d, const uint32_t* code, size_t bytes) {
    VkShaderModuleCreateInfo ci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    ci.codeSize = bytes; ci.pCode = code;
    VkShaderModule m;
    VKCK(vkCreateShaderModule(d, &ci, nullptr, &m));
    return m;
}

int main(int argc, char** argv) {
    EncCfg c;
    c.w = argInt(argc, argv, "w", 1920);
    c.h = argInt(argc, argv, "h", 1080);
    c.fps = argInt(argc, argv, "fps", 60);
    c.ll = true;
    c.bitrate = defaultBitrate(c.w, c.fps);
    std::string v = argStr(argc, argv, "variant", "b0");
    c.nv12 = v == "bc";
    int frames = argInt(argc, argv, "frames", 5000), warm = argInt(argc, argv, "warm", 120), tbase = argInt(argc, argv, "tbase", 0);
    std::string out = argStr(argc, argv, "out", "");

    RTCK(cudaSetDevice(0));
    RTCK(cudaFree(0));
    CUcontext ctx;
    CUCK(cuCtxGetCurrent(&ctx));
    CUdevice cud;
    CUCK(cuCtxGetDevice(&cud));
    CUuuid cuuuid;
    CUCK(cuDeviceGetUuid(&cuuuid, cud));

    VkApplicationInfo ai{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    ai.apiVersion = VK_API_VERSION_1_3;
    VkInstanceCreateInfo ic{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ic.pApplicationInfo = &ai;
    VkInstance in;
    VKCK(vkCreateInstance(&ic, nullptr, &in));
    uint32_t n = 0;
    vkEnumeratePhysicalDevices(in, &n, nullptr);
    std::vector<VkPhysicalDevice> pds(n);
    vkEnumeratePhysicalDevices(in, &n, pds.data());
    VkPhysicalDevice pd = VK_NULL_HANDLE;
    VkPhysicalDeviceProperties props;
    for (auto p : pds) {
        VkPhysicalDeviceIDProperties idp{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES};
        VkPhysicalDeviceProperties2 p2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &idp};
        vkGetPhysicalDeviceProperties2(p, &p2);
        if (!std::memcmp(idp.deviceUUID, cuuuid.bytes, VK_UUID_SIZE)) { pd = p; props = p2.properties; }
    }
    if (!pd) { std::fprintf(stderr, "no Vulkan device matches the CUDA device UUID\n"); return 12; }

    float prio = 1.f;
    VkDeviceQueueCreateInfo qi{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    qi.queueFamilyIndex = 0; qi.queueCount = 1; qi.pQueuePriorities = &prio;
    VkPhysicalDeviceVulkan13Features f13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
    f13.dynamicRendering = VK_TRUE; f13.synchronization2 = VK_TRUE;
    VkPhysicalDeviceVulkan12Features f12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, &f13};
    f12.timelineSemaphore = VK_TRUE;
    const char* dext[] = {"VK_KHR_external_memory_fd", "VK_KHR_external_semaphore_fd"};
    VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &f12};
    dci.queueCreateInfoCount = 1; dci.pQueueCreateInfos = &qi;
    dci.enabledExtensionCount = 2; dci.ppEnabledExtensionNames = dext;
    VkDevice d;
    VKCK(vkCreateDevice(pd, &dci, nullptr, &d));
    VkQueue queue;
    vkGetDeviceQueue(d, 0, 0, &queue);
    auto getMemFd = (PFN_vkGetMemoryFdKHR)vkGetDeviceProcAddr(d, "vkGetMemoryFdKHR");
    auto getSemFd = (PFN_vkGetSemaphoreFdKHR)vkGetDeviceProcAddr(d, "vkGetSemaphoreFdKHR");

    // Exportable render target, dedicated allocation.
    VkExternalMemoryImageCreateInfo emi{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO};
    emi.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;
    VkImageCreateInfo ii{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, &emi};
    ii.imageType = VK_IMAGE_TYPE_2D; ii.format = VK_FORMAT_R8G8B8A8_UNORM;
    ii.extent = {(uint32_t)c.w, (uint32_t)c.h, 1}; ii.mipLevels = 1; ii.arrayLayers = 1;
    ii.samples = VK_SAMPLE_COUNT_1_BIT; ii.tiling = VK_IMAGE_TILING_OPTIMAL;
    ii.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    VkImage img;
    VKCK(vkCreateImage(d, &ii, nullptr, &img));
    VkMemoryRequirements mr;
    vkGetImageMemoryRequirements(d, img, &mr);
    VkMemoryDedicatedAllocateInfo ded{VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO};
    ded.image = img;
    VkExportMemoryAllocateInfo ema{VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO, &ded};
    ema.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;
    VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &ema};
    mai.allocationSize = mr.size;
    mai.memoryTypeIndex = memType(pd, mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    VkDeviceMemory mem;
    VKCK(vkAllocateMemory(d, &mai, nullptr, &mem));
    VKCK(vkBindImageMemory(d, img, mem, 0));
    VkMemoryGetFdInfoKHR mfi{VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR};
    mfi.memory = mem; mfi.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;
    int memFd;
    VKCK(getMemFd(d, &mfi, &memFd));

    CUDA_EXTERNAL_MEMORY_HANDLE_DESC emd{};
    emd.type = CU_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD;
    emd.handle.fd = memFd; emd.size = mr.size; emd.flags = CUDA_EXTERNAL_MEMORY_DEDICATED;
    CUexternalMemory extMem;
    CUCK(cuImportExternalMemory(&extMem, &emd));
    CUDA_EXTERNAL_MEMORY_MIPMAPPED_ARRAY_DESC mad{};
    mad.arrayDesc.Width = c.w; mad.arrayDesc.Height = c.h; mad.arrayDesc.Depth = 0;
    mad.arrayDesc.Format = CU_AD_FORMAT_UNSIGNED_INT8; mad.arrayDesc.NumChannels = 4;
    mad.arrayDesc.Flags = CUDA_ARRAY3D_SURFACE_LDST | CUDA_ARRAY3D_COLOR_ATTACHMENT;
    mad.numLevels = 1;
    CUmipmappedArray mip;
    CUCK(cuExternalMemoryGetMappedMipmappedArray(&mip, extMem, &mad));
    CUarray arr;
    CUCK(cuMipmappedArrayGetLevel(&arr, mip, 0));

    // Exportable timeline semaphore: Vulkan signals 2i+1 after render, CUDA signals 2i+2 after encode.
    VkSemaphoreTypeCreateInfo sti{VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO};
    sti.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
    VkExportSemaphoreCreateInfo esi{VK_STRUCTURE_TYPE_EXPORT_SEMAPHORE_CREATE_INFO, &sti};
    esi.handleTypes = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_FD_BIT;
    VkSemaphoreCreateInfo sci{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, &esi};
    VkSemaphore sem;
    VKCK(vkCreateSemaphore(d, &sci, nullptr, &sem));
    VkSemaphoreGetFdInfoKHR sfi{VK_STRUCTURE_TYPE_SEMAPHORE_GET_FD_INFO_KHR};
    sfi.semaphore = sem; sfi.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_FD_BIT;
    int semFd;
    VKCK(getSemFd(d, &sfi, &semFd));
    CUDA_EXTERNAL_SEMAPHORE_HANDLE_DESC esd{};
    esd.type = CU_EXTERNAL_SEMAPHORE_HANDLE_TYPE_TIMELINE_SEMAPHORE_FD;
    esd.handle.fd = semFd;
    CUexternalSemaphore extSem;
    CUCK(cuImportExternalSemaphore(&extSem, &esd));

    // Pipeline: dynamic rendering, full-screen triangle, push-constant time.
    VkImageViewCreateInfo vci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vci.image = img; vci.viewType = VK_IMAGE_VIEW_TYPE_2D; vci.format = ii.format;
    vci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    VkImageView view;
    VKCK(vkCreateImageView(d, &vci, nullptr, &view));
    VkPushConstantRange pcr{VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(float)};
    VkPipelineLayoutCreateInfo plci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    plci.pushConstantRangeCount = 1; plci.pPushConstantRanges = &pcr;
    VkPipelineLayout layout;
    VKCK(vkCreatePipelineLayout(d, &plci, nullptr, &layout));
    VkPipelineShaderStageCreateInfo stages[2] = {{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO}, {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO}};
    stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT; stages[0].module = shader(d, kVertSpv, sizeof kVertSpv); stages[0].pName = "main";
    stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT; stages[1].module = shader(d, kFragSpv, sizeof kFragSpv); stages[1].pName = "main";
    VkPipelineVertexInputStateCreateInfo vis{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ias{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    ias.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    VkViewport vp{0, 0, (float)c.w, (float)c.h, 0, 1};
    VkRect2D sc{{0, 0}, {(uint32_t)c.w, (uint32_t)c.h}};
    VkPipelineViewportStateCreateInfo vps{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    vps.viewportCount = 1; vps.pViewports = &vp; vps.scissorCount = 1; vps.pScissors = &sc;
    VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    rs.cullMode = VK_CULL_MODE_NONE; rs.lineWidth = 1.f;
    VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineColorBlendAttachmentState cba{};
    cba.colorWriteMask = 0xf;
    VkPipelineColorBlendStateCreateInfo cbs{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    cbs.attachmentCount = 1; cbs.pAttachments = &cba;
    VkPipelineRenderingCreateInfo prci{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
    prci.colorAttachmentCount = 1; prci.pColorAttachmentFormats = &ii.format;
    VkGraphicsPipelineCreateInfo gpci{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, &prci};
    gpci.stageCount = 2; gpci.pStages = stages; gpci.pVertexInputState = &vis; gpci.pInputAssemblyState = &ias;
    gpci.pViewportState = &vps; gpci.pRasterizationState = &rs; gpci.pMultisampleState = &ms; gpci.pColorBlendState = &cbs;
    gpci.layout = layout;
    VkPipeline pipe;
    VKCK(vkCreateGraphicsPipelines(d, VK_NULL_HANDLE, 1, &gpci, nullptr, &pipe));

    VkCommandPoolCreateInfo cpci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    cpci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT; cpci.queueFamilyIndex = 0;
    VkCommandPool pool;
    VKCK(vkCreateCommandPool(d, &cpci, nullptr, &pool));
    VkCommandBufferAllocateInfo cbai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    cbai.commandPool = pool; cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY; cbai.commandBufferCount = 1;
    VkCommandBuffer cb;
    VKCK(vkAllocateCommandBuffers(d, &cbai, &cb));
    VkQueryPoolCreateInfo qpci{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
    qpci.queryType = VK_QUERY_TYPE_TIMESTAMP; qpci.queryCount = 2;
    VkQueryPool qp;
    VKCK(vkCreateQueryPool(d, &qpci, nullptr, &qp));

    Nvenc e;
    e.open(ctx);
    e.init(c);
    uint8_t* lin = nullptr;
    size_t pitch = c.w * 4;
    NV_ENC_REGISTERED_PTR encReg;
    if (v == "b0") encReg = e.reg(arr, NV_ENC_INPUT_RESOURCE_TYPE_CUDAARRAY, c.w * 4);
    else {
        RTCK(cudaMallocPitch((void**)&lin, &pitch, c.nv12 ? c.w : c.w * 4, c.nv12 ? c.h * 3 / 2 : c.h));
        encReg = e.reg(lin, NV_ENC_INPUT_RESOURCE_TYPE_CUDADEVICEPTR, (uint32_t)pitch);
    }
    cudaSurfaceObject_t so = 0;
    if (v == "bc") { cudaResourceDesc rd{}; rd.resType = cudaResourceTypeArray; rd.res.array.array = (cudaArray_t)arr; RTCK(cudaCreateSurfaceObject(&so, &rd)); }
    cudaStream_t st;
    RTCK(cudaStreamCreate(&st));
    cudaEvent_t e0, e1;
    cudaEventCreate(&e0); cudaEventCreate(&e1);

    std::vector<double> e2e, vkms, cudams, encms, handoff;
    dim3 blk(32, 8);
    auto period = std::chrono::nanoseconds(1000000000LL / c.fps);
    auto start = std::chrono::steady_clock::now();
    for (int i = 0; i < warm + frames; ++i) {
        std::this_thread::sleep_until(start + i * period);
        double t0 = nowMs();
        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        VKCK(vkBeginCommandBuffer(cb, &bi));
        vkCmdResetQueryPool(cb, qp, 0, 2);
        VkImageMemoryBarrier2 acq{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
        acq.srcStageMask = VK_PIPELINE_STAGE_2_NONE; acq.dstStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
        acq.dstAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
        acq.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED; acq.newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        acq.srcQueueFamilyIndex = i ? VK_QUEUE_FAMILY_EXTERNAL : VK_QUEUE_FAMILY_IGNORED; acq.dstQueueFamilyIndex = i ? 0 : VK_QUEUE_FAMILY_IGNORED;
        acq.image = img; acq.subresourceRange = vci.subresourceRange;
        VkDependencyInfo di{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        di.imageMemoryBarrierCount = 1; di.pImageMemoryBarriers = &acq;
        vkCmdPipelineBarrier2(cb, &di);
        vkCmdWriteTimestamp2(cb, VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT, qp, 0);
        VkRenderingAttachmentInfo ra{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
        ra.imageView = view; ra.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        ra.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE; ra.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        VkRenderingInfo ri{VK_STRUCTURE_TYPE_RENDERING_INFO};
        ri.renderArea = sc; ri.layerCount = 1; ri.colorAttachmentCount = 1; ri.pColorAttachments = &ra;
        vkCmdBeginRendering(cb, &ri);
        vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
        float t = (float)(tbase + i);
        vkCmdPushConstants(cb, layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof t, &t);
        vkCmdDraw(cb, 3, 1, 0, 0);
        vkCmdEndRendering(cb);
        vkCmdWriteTimestamp2(cb, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, qp, 1);
        VkImageMemoryBarrier2 rel = acq;
        rel.srcStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT; rel.srcAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
        rel.dstStageMask = VK_PIPELINE_STAGE_2_NONE; rel.dstAccessMask = 0;
        rel.oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL; rel.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        rel.srcQueueFamilyIndex = 0; rel.dstQueueFamilyIndex = VK_QUEUE_FAMILY_EXTERNAL;
        di.pImageMemoryBarriers = &rel;
        vkCmdPipelineBarrier2(cb, &di);
        VKCK(vkEndCommandBuffer(cb));

        uint64_t waitV = 2ull * i, sigV = 2ull * i + 1;
        VkSemaphoreSubmitInfo wsi{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO};
        wsi.semaphore = sem; wsi.value = waitV; wsi.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        VkSemaphoreSubmitInfo ssi = wsi;
        ssi.value = sigV;
        VkCommandBufferSubmitInfo cbsi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO};
        cbsi.commandBuffer = cb;
        VkSubmitInfo2 si{VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
        si.waitSemaphoreInfoCount = i ? 1 : 0; si.pWaitSemaphoreInfos = &wsi;
        si.commandBufferInfoCount = 1; si.pCommandBufferInfos = &cbsi;
        si.signalSemaphoreInfoCount = 1; si.pSignalSemaphoreInfos = &ssi;
        VKCK(vkQueueSubmit2(queue, 1, &si, VK_NULL_HANDLE));

        CUDA_EXTERNAL_SEMAPHORE_WAIT_PARAMS wp{};
        wp.params.fence.value = sigV;
        CUCK(cuWaitExternalSemaphoresAsync(&extSem, &wp, 1, st));
        RTCK(cudaEventRecord(e0, st));
        if (v == "b1") {
            CUDA_MEMCPY2D cp{};
            cp.srcMemoryType = CU_MEMORYTYPE_ARRAY; cp.srcArray = arr;
            cp.dstMemoryType = CU_MEMORYTYPE_DEVICE; cp.dstDevice = (CUdeviceptr)lin; cp.dstPitch = pitch;
            cp.WidthInBytes = c.w * 4; cp.Height = c.h;
            CUCK(cuMemcpy2DAsync(&cp, st));
        } else if (v == "bc") {
            rgbaSurfToNV12<<<grid2(c.w / 2, c.h / 2, blk), blk, 0, st>>>(so, lin, pitch, c.w, c.h, false);
        }
        RTCK(cudaEventRecord(e1, st));
        RTCK(cudaStreamSynchronize(st));
        double tc = nowMs(), ready;
        e.encode(encReg, (uint32_t)pitch, &ready);
        CUDA_EXTERNAL_SEMAPHORE_SIGNAL_PARAMS sp{};
        sp.params.fence.value = 2ull * i + 2;
        CUCK(cuSignalExternalSemaphoresAsync(&extSem, &sp, 1, st));

        uint64_t ts[2];
        VKCK(vkGetQueryPoolResults(d, qp, 0, 2, sizeof ts, ts, sizeof(uint64_t), VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT));
        float cms = 0;
        cudaEventElapsedTime(&cms, e0, e1);
        if (i >= warm) {
            e2e.push_back(ready - t0); vkms.push_back((ts[1] - ts[0]) * props.limits.timestampPeriod / 1e6);
            cudams.push_back(cms); encms.push_back(ready - tc); handoff.push_back(tc - t0);
        }
    }
    RTCK(cudaStreamSynchronize(st));
    vkDeviceWaitIdle(d);
    writeCols(out, {&e2e, &vkms, &cudams, &handoff, &encms});
    Stats E = stats(e2e), V = stats(vkms), C = stats(cudams), N = stats(encms), H = stats(handoff);
    std::printf("RESULT vk-interop variant=%s %dx%d@%d frames=%d | e2e_wall p50=%.3f p99=%.3f max=%.3f | vk_gpu p50=%.3f p99=%.3f | cuda_gpu p50=%.3f p99=%.3f | submit->cuda_ready_wall p50=%.3f p99=%.3f | nvenc p50=%.3f p99=%.3f | dev=\"%s\"\n",
                v.c_str(), c.w, c.h, c.fps, frames, E.p50, E.p99, E.max, V.p50, V.p99, C.p50, C.p99, H.p50, H.p99, N.p50, N.p99, props.deviceName);
    return 0;
}
