/* SPDX-License-Identifier: BSD-2-Clause-Patent
 * Optional offscreen test for Test-WSAExternalMemory.c (/DWSA_LINEAR_BENCH).
 * Identical render passes and destinations. Timings include one submit and
 * fence wait, but exclude recording, validation readback, Android and DWM.
 */
static unsigned timestamp_bits;
static double timestamp_ns;
static int poll_us;
enum { STAGED, LINEAR, OPTIMAL, PATH_COUNT };
enum { WARMUP = 16, SAMPLES = 96 };
static const char *path_name[] = {"staged", "linear", "optimal"};
static const VkImageSubresourceRange rgba_range = {VK_IMAGE_ASPECT_COLOR_BIT,0,1,0,1};
static const VkImageSubresourceLayers rgba_layers = {VK_IMAGE_ASPECT_COLOR_BIT,0,0,1};
typedef struct TestImage {
    VkImage handle;
    VkDeviceMemory memory;
    VkSubresourceLayout layout;
    unsigned char *ptr;
} TestImage;

static int test_image(VkDevice device, PFN_vkGetDeviceProcAddr vkGetDeviceProcAddr,
                      const VkPhysicalDeviceMemoryProperties *mem, uint32_t w, uint32_t h,
                      int linear, int attachment, int lazy, TestImage *out)
{
    DEVICE(vkCreateImage); DEVICE(vkGetImageMemoryRequirements); DEVICE(vkAllocateMemory);
    DEVICE(vkBindImageMemory); DEVICE(vkGetImageSubresourceLayout); DEVICE(vkMapMemory);
    VkImageCreateInfo ci = {.sType=VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .imageType=VK_IMAGE_TYPE_2D, .extent={w,h,1}, .format=VK_FORMAT_R8G8B8A8_UNORM,
        .mipLevels=1, .arrayLayers=1, .samples=VK_SAMPLE_COUNT_1_BIT,
        .tiling=linear ? VK_IMAGE_TILING_LINEAR : VK_IMAGE_TILING_OPTIMAL,
        .usage=attachment ? access : VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT};
    if (lazy) ci.usage |= VK_IMAGE_USAGE_HOST_TRANSFER_BIT_EXT;
    OUTCOME("create image", vkCreateImage(device,&ci,NULL,&out->handle));
    VkMemoryRequirements req;
    vkGetImageMemoryRequirements(device,out->handle,&req);
    uint32_t index = memory_type(mem,req.memoryTypeBits,linear ?
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT :
        VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (index == UINT32_MAX) { log("No compatible image memory\n"); return 1; }
    VkMemoryAllocateInfo ai = {.sType=VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize=req.size, .memoryTypeIndex=index};
    OUTCOME("allocate image", vkAllocateMemory(device,&ai,NULL,&out->memory));
    OUTCOME("bind image", vkBindImageMemory(device,out->handle,out->memory,0));
    if (linear) {
        VkImageSubresource sub = {VK_IMAGE_ASPECT_COLOR_BIT,0,0};
        vkGetImageSubresourceLayout(device,out->handle,&sub,&out->layout);
        if (out->layout.rowPitch < (uint64_t)w*4 ||
            out->layout.offset+(h-1)*out->layout.rowPitch+(uint64_t)w*4 > req.size) return 1;
        OUTCOME("map image", vkMapMemory(device,out->memory,0,VK_WHOLE_SIZE,0,(void**)&out->ptr));
    }
    return 0;
}

static void test_transition(PFN_vkCmdPipelineBarrier fn, VkCommandBuffer cmd, VkImage img,
                            VkImageLayout before, VkImageLayout after, VkAccessFlags src,
                            VkAccessFlags dst)
{
    VkImageMemoryBarrier b = {.sType=VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask=src, .dstAccessMask=dst, .oldLayout=before, .newLayout=after,
        .srcQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED,
        .image=img, .subresourceRange=rgba_range};
    fn(cmd,VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,VK_PIPELINE_STAGE_ALL_COMMANDS_BIT |
        ((dst & VK_ACCESS_HOST_READ_BIT) ? VK_PIPELINE_STAGE_HOST_BIT : 0),0,0,NULL,0,NULL,1,&b);
}

static int compare_ticks(const void *a, const void *b) {
    int64_t x = *(const int64_t*)a, y = *(const int64_t*)b;
    return (x>y) - (x<y);
}

static uint64_t test_pixels(const uint8_t *base, size_t pitch, uint32_t w, uint32_t h,
                            VkRect2D rect, uint32_t scale, int phase) {
    uint64_t bad = 0;
    for (uint32_t y=0; y<h; y++) {
        const uint8_t *p = base+y*pitch;
        for (uint32_t x=0; x<w; x++,p+=4) {
            uint32_t u=x*scale, v=y*scale;
            int in = u >= (uint32_t)rect.offset.x && u < (uint32_t)rect.offset.x+rect.extent.width &&
                     v >= (uint32_t)rect.offset.y && v < (uint32_t)rect.offset.y+rect.extent.height;
            /* Magenta background and alternating green/cyan interior. */
            if (p[0]!=(in?0:255) || p[1]!=(in?255:0) || p[2]!=(in&&!phase?0:255) || p[3]!=255) bad++;
        }
    }
    return bad;
}

static int bench_path(VkDevice device, PFN_vkGetDeviceProcAddr vkGetDeviceProcAddr,
                      const VkPhysicalDeviceMemoryProperties *mem, uint32_t family,
                      uint32_t w, uint32_t h, uint32_t scale, int mode, int round)
{
    DEVICE(vkGetFenceStatus); DEVICE(vkCreateQueryPool); DEVICE(vkCmdResetQueryPool);
    DEVICE(vkGetQueryPoolResults); DEVICE(vkDestroyQueryPool); DEVICE(vkCmdWriteTimestamp);
    DEVICE(vkGetDeviceQueue); DEVICE(vkCreateImageView); DEVICE(vkCreateRenderPass);
    DEVICE(vkCreateFramebuffer); DEVICE(vkCreateCommandPool); DEVICE(vkAllocateCommandBuffers);
    DEVICE(vkBeginCommandBuffer); DEVICE(vkCmdBeginRenderPass); DEVICE(vkCmdClearAttachments);
    DEVICE(vkCmdEndRenderPass); DEVICE(vkCmdCopyImage); DEVICE(vkCmdBlitImage);
    DEVICE(vkCmdPipelineBarrier); DEVICE(vkCmdCopyImageToBuffer); DEVICE(vkEndCommandBuffer);
    DEVICE(vkCreateFence); DEVICE(vkResetFences); DEVICE(vkWaitForFences); DEVICE(vkQueueSubmit);
    DEVICE(vkCreateBuffer); DEVICE(vkGetBufferMemoryRequirements); DEVICE(vkAllocateMemory);
    DEVICE(vkBindBufferMemory); DEVICE(vkMapMemory); DEVICE(vkUnmapMemory); DEVICE(vkFreeMemory);
    DEVICE(vkDestroyImage); DEVICE(vkDestroyBuffer); DEVICE(vkDestroyImageView);
    DEVICE(vkDestroyCommandPool); DEVICE(vkDestroyFence); DEVICE(vkDestroyRenderPass);
    DEVICE(vkDestroyFramebuffer);
    const uint32_t dw=w/scale, dh=h/scale;
    VkQueue queue;
    vkGetDeviceQueue(device,family,0,&queue);
    TestImage images[3]={0}, *target=&images[0], *present=&images[1];
    TestImage *source=mode==STAGED ? &images[2] : target;
    if (test_image(device,vkGetDeviceProcAddr,mem,w,h,mode==LINEAR,1,mode==OPTIMAL,target) ||
        test_image(device,vkGetDeviceProcAddr,mem,dw,dh,0,0,0,present) ||
        (mode==STAGED && test_image(device,vkGetDeviceProcAddr,mem,w,h,1,0,0,source))) return 1;
    VkImageViewCreateInfo vi={.sType=VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
        .image=target->handle,.viewType=VK_IMAGE_VIEW_TYPE_2D,.format=VK_FORMAT_R8G8B8A8_UNORM,
        .subresourceRange=rgba_range};
    VkImageView view;
    OUTCOME("view",vkCreateImageView(device,&vi,NULL,&view));
    VkAttachmentDescription att={.format=vi.format,.samples=VK_SAMPLE_COUNT_1_BIT,
        .loadOp=VK_ATTACHMENT_LOAD_OP_CLEAR,.storeOp=VK_ATTACHMENT_STORE_OP_STORE,
        .stencilLoadOp=VK_ATTACHMENT_LOAD_OP_DONT_CARE,.stencilStoreOp=VK_ATTACHMENT_STORE_OP_DONT_CARE,
        .initialLayout=VK_IMAGE_LAYOUT_UNDEFINED,.finalLayout=VK_IMAGE_LAYOUT_GENERAL};
    VkAttachmentReference ref={0,VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkSubpassDescription sub={.pipelineBindPoint=VK_PIPELINE_BIND_POINT_GRAPHICS,
        .colorAttachmentCount=1,.pColorAttachments=&ref};
    VkRenderPassCreateInfo ri={.sType=VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
        .attachmentCount=1,.pAttachments=&att,.subpassCount=1,.pSubpasses=&sub};
    VkRenderPass pass;
    OUTCOME("pass",vkCreateRenderPass(device,&ri,NULL,&pass));
    VkFramebufferCreateInfo fi={.sType=VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
        .renderPass=pass,.attachmentCount=1,.pAttachments=&view,.width=w,.height=h,.layers=1};
    VkFramebuffer fb;
    OUTCOME("fb",vkCreateFramebuffer(device,&fi,NULL,&fb));
    VkCommandPoolCreateInfo pci={.sType=VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,.queueFamilyIndex=family};
    VkCommandPool pool;
    OUTCOME("pool",vkCreateCommandPool(device,&pci,NULL,&pool));
    VkQueryPool times = VK_NULL_HANDLE;
    if (timestamp_bits) {
        VkQueryPoolCreateInfo qi = {.sType=VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO,
            .queryType=VK_QUERY_TYPE_TIMESTAMP,.queryCount=2};
        OUTCOME("timestamps",vkCreateQueryPool(device,&qi,NULL,&times));
    }
    VkCommandBuffer cmds[3];
    VkCommandBufferAllocateInfo cai={.sType=VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool=pool,.commandBufferCount=ARRAYSIZE(cmds)};
    OUTCOME("cmds",vkAllocateCommandBuffers(device,&cai,cmds));
    VkCommandBufferBeginInfo begin={.sType=VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    VkRect2D rect={{(int32_t)(w/7/scale*scale),(int32_t)(h/5/scale*scale)},
                   {w/2/scale*scale,h/3/scale*scale}};
    VkClearValue bg={.color.float32={1,0,1,1}};
    VkRenderPassBeginInfo rp={.sType=VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,.renderPass=pass,
        .framebuffer=fb,.renderArea={{0,0},{w,h}},.clearValueCount=1,.pClearValues=&bg};
    VkImageCopy region={.srcSubresource=rgba_layers,.dstSubresource=rgba_layers,.extent={w,h,1}};
    const VkImageLayout general=VK_IMAGE_LAYOUT_GENERAL, undef=VK_IMAGE_LAYOUT_UNDEFINED;
    const VkImageLayout src=VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,dst=VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    const VkAccessFlags write=VK_ACCESS_TRANSFER_WRITE_BIT,read=VK_ACCESS_TRANSFER_READ_BIT;
    for (int phase=0;phase<2;phase++) {
        VkCommandBuffer cmd=cmds[phase];
        OUTCOME("begin",vkBeginCommandBuffer(cmd,&begin));
        if (times) {
            vkCmdResetQueryPool(cmd,times,0,2);
            vkCmdWriteTimestamp(cmd,VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,times,0);
        }
        vkCmdBeginRenderPass(cmd,&rp,VK_SUBPASS_CONTENTS_INLINE);
        VkClearAttachment patch={.aspectMask=VK_IMAGE_ASPECT_COLOR_BIT,
            .clearValue.color.float32={0,1,(float)phase,1}};
        VkClearRect area={rect,0,1};
        vkCmdClearAttachments(cmd,1,&patch,1,&area);
        vkCmdEndRenderPass(cmd);
        test_transition(vkCmdPipelineBarrier,cmd,target->handle,general,src,
            VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,read);
        if (mode==STAGED) {
            test_transition(vkCmdPipelineBarrier,cmd,source->handle,undef,dst,0,write);
            vkCmdCopyImage(cmd,target->handle,src,source->handle,dst,1,&region);
            test_transition(vkCmdPipelineBarrier,cmd,source->handle,dst,src,write,read);
        }
        test_transition(vkCmdPipelineBarrier,cmd,present->handle,undef,dst,0,write);
        if (scale==1) vkCmdCopyImage(cmd,source->handle,src,present->handle,dst,1,&region);
        else {
            VkImageBlit blit={.srcSubresource=rgba_layers,.srcOffsets={{0,0,0},{(int)w,(int)h,1}},
                .dstSubresource=rgba_layers,.dstOffsets={{0,0,0},{(int)dw,(int)dh,1}}};
            vkCmdBlitImage(cmd,source->handle,src,present->handle,dst,1,&blit,VK_FILTER_NEAREST);
        }
        test_transition(vkCmdPipelineBarrier,cmd,source->handle,src,general,
            read|VK_ACCESS_MEMORY_WRITE_BIT,VK_ACCESS_HOST_READ_BIT);
        test_transition(vkCmdPipelineBarrier,cmd,present->handle,dst,src,write,read);
        if (times) vkCmdWriteTimestamp(cmd,VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,times,1);
        OUTCOME("end",vkEndCommandBuffer(cmd));
    }
    VkBufferCreateInfo bi={.sType=VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size=(VkDeviceSize)dw*dh*4,.usage=VK_BUFFER_USAGE_TRANSFER_DST_BIT};
    VkBuffer check;
    OUTCOME("check",vkCreateBuffer(device,&bi,NULL,&check));
    VkMemoryRequirements req;
    vkGetBufferMemoryRequirements(device,check,&req);
    uint32_t mt=memory_type(mem,req.memoryTypeBits,VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
        VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    if(mt==UINT32_MAX) return 1;
    VkMemoryAllocateInfo ma={.sType=VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize=req.size,.memoryTypeIndex=mt};
    VkDeviceMemory bufmem;
    OUTCOME("check memory",vkAllocateMemory(device,&ma,NULL,&bufmem));
    OUTCOME("check bind",vkBindBufferMemory(device,check,bufmem,0));
    void *pixels=NULL;
    OUTCOME("check map",vkMapMemory(device,bufmem,0,VK_WHOLE_SIZE,0,&pixels));
    OUTCOME("begin validation",vkBeginCommandBuffer(cmds[2],&begin));
    VkBufferImageCopy copy={.imageSubresource=rgba_layers,.imageExtent={dw,dh,1}};
    vkCmdCopyImageToBuffer(cmds[2],present->handle,src,check,1,&copy);
    VkMemoryBarrier hostBarrier={.sType=VK_STRUCTURE_TYPE_MEMORY_BARRIER,.srcAccessMask=write,
        .dstAccessMask=VK_ACCESS_HOST_READ_BIT};
    vkCmdPipelineBarrier(cmds[2],VK_PIPELINE_STAGE_TRANSFER_BIT,VK_PIPELINE_STAGE_HOST_BIT,
        0,1,&hostBarrier,0,NULL,0,NULL);
    OUTCOME("end validation",vkEndCommandBuffer(cmds[2]));
    VkFenceCreateInfo fci={.sType=VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VkFence fence;
    OUTCOME("fence",vkCreateFence(device,&fci,NULL,&fence));
    LARGE_INTEGER freq,a,b;
    QueryPerformanceFrequency(&freq);
    int64_t ticks[SAMPLES],gpu[SAMPLES]={0};
    unsigned polled=0;
    uint64_t src_bad=0,dst_bad=0;
    DEVICE(vkCopyImageToMemoryEXT);
    const size_t stride=((size_t)w+15)/16*64;
    uint8_t *host=mode==OPTIMAL ? malloc(stride*h+64) : NULL;
    if(mode==OPTIMAL && (!host || !vkCopyImageToMemoryEXT)) return 1;
    for(int n=0;n<WARMUP+SAMPLES+2;n++) {
        int phase=n&1, validate=n>=WARMUP+SAMPLES;
        VkCommandBuffer batch[]={cmds[phase],cmds[2]};
        VkSubmitInfo submit={.sType=VK_STRUCTURE_TYPE_SUBMIT_INFO,
            .commandBufferCount=validate ? 2 : 1,.pCommandBuffers=batch};
        OUTCOME("reset",vkResetFences(device,1,&fence));
        QueryPerformanceCounter(&a);
        OUTCOME("submit",vkQueueSubmit(queue,1,&submit,fence));
        VkResult done=VK_NOT_READY;
        if (poll_us>0) {
            const int64_t until=a.QuadPart+freq.QuadPart*poll_us/1000000;
            do {
                done=vkGetFenceStatus(device,fence);
                if(done!=VK_NOT_READY) break;
                YieldProcessor();
                QueryPerformanceCounter(&b);
            } while(b.QuadPart<until);
        }
        if(done==VK_NOT_READY) {
            OUTCOME("wait",vkWaitForFences(device,1,&fence,VK_TRUE,5000000000ULL));
        } else if(done!=VK_SUCCESS) return 1;
        else if(n>=WARMUP && !validate) polled++;
        QueryPerformanceCounter(&b);
        if (validate) {
            if (host) {
                memset(host,0xa5,stride*h+64);
                VkImageToMemoryCopyEXT r={.sType=VK_STRUCTURE_TYPE_IMAGE_TO_MEMORY_COPY_EXT,
                    .pHostPointer=host,.memoryRowLength=(uint32_t)(stride/4),.memoryImageHeight=h,
                    .imageSubresource=rgba_layers,.imageExtent={w,h,1}};
                VkCopyImageToMemoryInfoEXT ci={.sType=VK_STRUCTURE_TYPE_COPY_IMAGE_TO_MEMORY_INFO_EXT,
                    .srcImage=source->handle,.srcImageLayout=general,.regionCount=1,.pRegions=&r};
                OUTCOME("lazy read",vkCopyImageToMemoryEXT(device,&ci));
                src_bad+=test_pixels(host,stride,w,h,rect,1,phase);
                for(uint32_t y=0;y<h;y++) for(size_t i=w*4;i<stride;i++)
                    src_bad+=host[y*stride+i]!=0xa5;
                for(size_t i=0;i<64;i++) src_bad+=host[h*stride+i]!=0xa5;
            }
            if (source->ptr) src_bad+=test_pixels(source->ptr+source->layout.offset,
                source->layout.rowPitch,w,h,rect,1,phase);
            dst_bad+=test_pixels((const uint8_t*)pixels,dw*4,dw,dh,rect,scale,phase);
        } else if (n>=WARMUP) {
            ticks[n-WARMUP]=b.QuadPart-a.QuadPart;
            if(times) {
                uint64_t t[2];
                OUTCOME("results",vkGetQueryPoolResults(device,times,0,2,sizeof(t),t,sizeof(t[0]),
                        VK_QUERY_RESULT_64_BIT|VK_QUERY_RESULT_WAIT_BIT));
                gpu[n-WARMUP]=(int64_t)((t[1]-t[0]) & (UINT64_MAX >> (64-timestamp_bits)));
            }
        }
    }
    free(host);
    qsort(ticks,SAMPLES,sizeof(*ticks),compare_ticks);
    qsort(gpu,SAMPLES,sizeof(*gpu),compare_ticks);
    if (times) vkDestroyQueryPool(device,times,NULL);
    double ms=1000.0/freq.QuadPart;
    log("bench round=%d path=%s input=%ux%u output=%ux%u pitch=%llu samples=%u p50=%.4f p95=%.4f gpu50=%.4f gpu95=%.4f polled=%u srcBad=%llu dstBad=%llu %s\n",
        round,path_name[mode],w,h,dw,dh,(unsigned long long)source->layout.rowPitch,SAMPLES,
        ticks[(SAMPLES-1)/2]*ms,ticks[(SAMPLES*95+99)/100-1]*ms,
        gpu[(SAMPLES-1)/2]*timestamp_ns/1e6,gpu[(SAMPLES*95+99)/100-1]*timestamp_ns/1e6,polled,
        (unsigned long long)src_bad,(unsigned long long)dst_bad,(src_bad||dst_bad)?"FAIL":"PASS");
    vkDestroyFence(device,fence,NULL);
    vkDestroyCommandPool(device,pool,NULL);
    vkUnmapMemory(device,bufmem);
    vkDestroyBuffer(device,check,NULL);
    vkFreeMemory(device,bufmem,NULL);
    vkDestroyFramebuffer(device,fb,NULL);
    vkDestroyRenderPass(device,pass,NULL);
    vkDestroyImageView(device,view,NULL);
    for(unsigned i=0;i<ARRAYSIZE(images);i++) {
        if(images[i].ptr) vkUnmapMemory(device,images[i].memory);
        if(images[i].handle) vkDestroyImage(device,images[i].handle,NULL);
        if(images[i].memory) vkFreeMemory(device,images[i].memory,NULL);
    }
    return (src_bad||dst_bad) ? 1 : 0;
}
static int run_linear_bench(VkDevice device,PFN_vkGetDeviceProcAddr proc,
                            const VkPhysicalDeviceMemoryProperties *mem,uint32_t family,
                            uint32_t bits,float period)
{
    timestamp_bits=bits; timestamp_ns=period;
    char value[16]={0};
    if(GetEnvironmentVariableA("WSA_BENCH_POLL_US",value,sizeof(value))<sizeof(value))
        poll_us=atoi(value);
    if(poll_us<0 || poll_us>4000) return 1;
    HMODULE mm=LoadLibraryExW(L"winmm.dll",NULL,LOAD_LIBRARY_SEARCH_SYSTEM32);
    typedef UINT (WINAPI *Timer)(UINT);
    Timer begin=mm ? (Timer)GetProcAddress(mm,"timeBeginPeriod") : NULL;
    Timer end=mm ? (Timer)GetProcAddress(mm,"timeEndPeriod") : NULL;
    int active=begin && end && !begin(1);
    log("timer1ms=%d timestampBits=%u nsPerTick=%.6f pollUs=%d\n",active,bits,period,poll_us);
    const uint32_t sizes[][3]={{875,617,1},{1295,989,1},{1920,1080,1},{4096,2160,2}};
    for(int round=0;round<3;round++) {
        for(unsigned i=0;i<ARRAYSIZE(sizes);i++) {
            const uint32_t *s=sizes[i];
            for(int j=0;j<PATH_COUNT;j++) {
                if(bench_path(device,proc,mem,family,s[0],s[1],s[2],(round+j)%PATH_COUNT,round)) return 1;
            }
        }
    }
    if(active) end(1);
    if(mm) FreeLibrary(mm);
    return 0;
}
