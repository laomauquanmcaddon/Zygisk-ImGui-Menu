
//
// Vulkan overlay (added for Android 13 devices such as Redmi 12 5G, where
// many games render with Vulkan and eglSwapBuffers is never called).
//
// Strategy: intercept vkGetInstanceProcAddr/vkGetDeviceProcAddr and wrap the
// driver function pointers the game actually calls (vkQueuePresentKHR etc.),
// plus hook the libvulkan.so exports for apps that call through the loader
// PLT. On present we record a tiny command buffer that transitions the
// swapchain image, draws the ImGui menu with LOAD_OP, and transitions back
// to PRESENT_SRC_KHR, then forwards to the real present. Any failure falls
// back to the original present untouched (menu just won't draw).
//

#ifndef ZYGISK_MENU_VULKAN_H
#define ZYGISK_MENU_VULKAN_H

#include <pthread.h>
#include <vector>
#include <cstring>
#include <vulkan/vulkan.h>
#include "backends/imgui_impl_vulkan.h"

static pthread_mutex_t g_vkMutex = PTHREAD_MUTEX_INITIALIZER;
static bool g_vkHooksInstalled = false;
static bool g_vkFailed = false;
static bool g_vkReady = false;
static bool g_vkLogged = false;

static VkInstance g_vkInstance = VK_NULL_HANDLE;
static VkPhysicalDevice g_vkPhysical = VK_NULL_HANDLE;
static VkDevice g_vkDevice = VK_NULL_HANDLE;
static VkQueue g_vkQueue = VK_NULL_HANDLE;          // captured graphics queue
static uint32_t g_vkQueueFamily = UINT32_MAX;
static VkSwapchainKHR g_vkSwapchain = VK_NULL_HANDLE;
static VkSurfaceKHR g_vkSurface = VK_NULL_HANDLE;
static VkFormat g_vkFormat = VK_FORMAT_UNDEFINED;
static VkExtent2D g_vkExtent = {0, 0};
static uint32_t g_vkMinImageCount = 2;
static uint32_t g_vkSwapchainFamily = UINT32_MAX;   // from create-info, if concurrent
static VkRenderPass g_vkRenderPass = VK_NULL_HANDLE;
static VkDescriptorPool g_vkDescPool = VK_NULL_HANDLE;
static VkCommandPool g_vkCmdPool = VK_NULL_HANDLE;

// Originals: loader exports (PLT path) and driver pointers (wrapped path).
static PFN_vkCreateInstance g_origVkCreateInstance = nullptr;
static PFN_vkCreateDevice g_origVkCreateDeviceExp = nullptr;
static PFN_vkCreateDevice g_origVkCreateDeviceDrv = nullptr;
static PFN_vkGetDeviceQueue g_origVkGetDeviceQueueExp = nullptr;
static PFN_vkGetDeviceQueue g_origVkGetDeviceQueueDrv = nullptr;
static PFN_vkCreateSwapchainKHR g_origVkCreateSwapchainExp = nullptr;
static PFN_vkCreateSwapchainKHR g_origVkCreateSwapchainDrv = nullptr;
static PFN_vkDestroySwapchainKHR g_origVkDestroySwapchainExp = nullptr;
static PFN_vkDestroySwapchainKHR g_origVkDestroySwapchainDrv = nullptr;
static PFN_vkQueuePresentKHR g_origVkPresentExp = nullptr;
static PFN_vkQueuePresentKHR g_origVkPresentDrv = nullptr;
static PFN_vkGetInstanceProcAddr g_origVkGetInstanceProcAddr = nullptr;
static PFN_vkGetDeviceProcAddr g_origVkGetDeviceProcAddr = nullptr;

static void VulkanCheckResult(VkResult err) {
    if (err != VK_SUCCESS)
        LOGW("ImGui Vulkan: VkResult %d", (int)err);
}

static void CaptureDevice(VkPhysicalDevice phys, VkDevice dev) {
    if (phys != VK_NULL_HANDLE && g_vkPhysical == VK_NULL_HANDLE)
        g_vkPhysical = phys;
    if (dev != VK_NULL_HANDLE && g_vkDevice == VK_NULL_HANDLE) {
        g_vkDevice = dev;
        LOGI("Vulkan: device captured phys=%p dev=%p", (void *)phys, (void *)dev);
    }
}

static void CaptureQueue_(VkDevice dev, uint32_t family, uint32_t index, VkQueue q) {
    if (dev != VK_NULL_HANDLE && dev == g_vkDevice && index == 0 && q != VK_NULL_HANDLE) {
        g_vkQueue = q;
        g_vkQueueFamily = family;
    }
}

// ---------------------------------------------------------------- Vulkan init
static void CleanupVulkanLocked() {
    if (g_vkReady) {
        ImGui_ImplVulkan_Shutdown();
        g_vkReady = false;
    }
    if (g_vkRenderPass != VK_NULL_HANDLE) {
        vkDestroyRenderPass(g_vkDevice, g_vkRenderPass, nullptr);
        g_vkRenderPass = VK_NULL_HANDLE;
    }
    if (g_vkCmdPool != VK_NULL_HANDLE) {
        vkDestroyCommandPool(g_vkDevice, g_vkCmdPool, nullptr);
        g_vkCmdPool = VK_NULL_HANDLE;
    }
    if (g_vkDescPool != VK_NULL_HANDLE) {
        vkDestroyDescriptorPool(g_vkDevice, g_vkDescPool, nullptr);
        g_vkDescPool = VK_NULL_HANDLE;
    }
    TeardownCommonImgui();
}

static uint32_t FindPresentQueueFamily() {
    if (g_vkSwapchainFamily != UINT32_MAX)
        return g_vkSwapchainFamily;
    if (g_vkPhysical == VK_NULL_HANDLE || g_vkSurface == VK_NULL_HANDLE)
        return g_vkQueueFamily;
    uint32_t count = 0;
    // vkGetPhysicalDeviceQueueFamilyProperties returns void (not VkResult).
    // The first call only queries the number of queue families.
    vkGetPhysicalDeviceQueueFamilyProperties(g_vkPhysical, &count, nullptr);
    if (count == 0)
        return g_vkQueueFamily;
    std::vector<VkQueueFamilyProperties> props(count);
    vkGetPhysicalDeviceQueueFamilyProperties(g_vkPhysical, &count, props.data());
    for (uint32_t i = 0; i < count; i++) {
        VkBool32 present = VK_FALSE;
        if (vkGetPhysicalDeviceSurfaceSupportKHR(g_vkPhysical, i, g_vkSurface, &present) == VK_SUCCESS
            && present && (props[i].queueFlags & VK_QUEUE_GRAPHICS_BIT))
            return i;
    }
    return 0;
}

static bool InitVulkanLocked(VkQueue presentQueue) {
    if (g_vkDevice == VK_NULL_HANDLE || g_vkPhysical == VK_NULL_HANDLE ||
        g_vkFormat == VK_FORMAT_UNDEFINED || g_vkExtent.width == 0 || g_vkExtent.height == 0) {
        LOGE("Vulkan init aborted: dev=%p phys=%p format=%d extent=%ux%u",
             (void *)g_vkDevice, (void *)g_vkPhysical, (int)g_vkFormat,
             g_vkExtent.width, g_vkExtent.height);
        return false;
    }
    VkQueue drawQueue = presentQueue != VK_NULL_HANDLE ? presentQueue : g_vkQueue;
    uint32_t family = FindPresentQueueFamily();
    if (family == UINT32_MAX)
        family = 0;
    g_vkQueueFamily = family;
    g_vkQueue = drawQueue;

    uint32_t imageCount = g_vkMinImageCount;
    {
        uint32_t n = 0;
        if (vkGetSwapchainImagesKHR(g_vkDevice, g_vkSwapchain, &n, nullptr) == VK_SUCCESS && n > 0)
            imageCount = n;
        if (imageCount < g_vkMinImageCount)
            imageCount = g_vkMinImageCount;
        if (imageCount < 2)
            imageCount = 2;
    }

    // Render pass: keep the game's image (LOAD), transition to presentable.
    VkAttachmentDescription att{};
    att.format = g_vkFormat;
    att.samples = VK_SAMPLE_COUNT_1_BIT;
    att.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
    att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    att.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    att.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    att.initialLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    att.finalLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    VkAttachmentReference ref{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkSubpassDescription sub{};
    sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    sub.colorAttachmentCount = 1;
    sub.pColorAttachments = &ref;
    VkSubpassDependency dep{};
    dep.srcSubpass = VK_SUBPASS_EXTERNAL;
    dep.dstSubpass = 0;
    dep.srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    dep.dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    dep.srcAccessMask = 0;
    dep.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    VkRenderPassCreateInfo rp{};
    rp.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
    rp.attachmentCount = 1;
    rp.pAttachments = &att;
    rp.subpassCount = 1;
    rp.pSubpasses = &sub;
    rp.dependencyCount = 1;
    rp.pDependencies = &dep;
    if (vkCreateRenderPass(g_vkDevice, &rp, nullptr, &g_vkRenderPass) != VK_SUCCESS) {
        LOGE("Vulkan: vkCreateRenderPass failed");
        return false;
    }

    VkDescriptorPoolSize poolSize{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 16};
    VkDescriptorPoolCreateInfo poolInfo{};
    poolInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    poolInfo.flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
    poolInfo.maxSets = 16;
    poolInfo.poolSizeCount = 1;
    poolInfo.pPoolSizes = &poolSize;
    if (vkCreateDescriptorPool(g_vkDevice, &poolInfo, nullptr, &g_vkDescPool) != VK_SUCCESS) {
        LOGE("Vulkan: vkCreateDescriptorPool failed");
        CleanupVulkanLocked();
        return false;
    }

    VkCommandPoolCreateInfo cmdPool{};
    cmdPool.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    cmdPool.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    cmdPool.queueFamilyIndex = family;
    if (vkCreateCommandPool(g_vkDevice, &cmdPool, nullptr, &g_vkCmdPool) != VK_SUCCESS) {
        LOGE("Vulkan: vkCreateCommandPool failed");
        CleanupVulkanLocked();
        return false;
    }

    if (!SetupCommonImgui()) {
        CleanupVulkanLocked();
        return false;
    }
    ImGui_ImplVulkan_InitInfo ii{};
    ii.Instance = g_vkInstance;
    ii.PhysicalDevice = g_vkPhysical;
    ii.Device = g_vkDevice;
    ii.QueueFamily = family;
    ii.Queue = drawQueue;
    ii.DescriptorPool = g_vkDescPool;
    ii.Subpass = 0;
    ii.MinImageCount = g_vkMinImageCount >= 2 ? g_vkMinImageCount : 2;
    ii.ImageCount = imageCount;
    ii.MSAASamples = VK_SAMPLE_COUNT_1_BIT;
    ii.CheckVkResultFn = VulkanCheckResult;
    if (!ImGui_ImplVulkan_Init(&ii, g_vkRenderPass)) {
        LOGE("Vulkan: ImGui_ImplVulkan_Init failed");
        CleanupVulkanLocked();
        return false;
    }
    g_imguiReady = 1;
    g_vkReady = true;
    LOGI("ImGui (Vulkan) ready: %ux%u format=%d images=%u family=%u",
         g_vkExtent.width, g_vkExtent.height, (int)g_vkFormat, imageCount, family);
    return true;
}

// ------------------------------------------------------------ present common
static VkResult VulkanPresentCommon(VkQueue queue, const VkPresentInfoKHR *pInfo,
                                    PFN_vkQueuePresentKHR origPresent) {
    if (!origPresent || !pInfo || pInfo->swapchainCount == 0 || g_vkFailed) {
        return origPresent ? origPresent(queue, pInfo) : VK_ERROR_INITIALIZATION_FAILED;
    }
    // Find our tracked swapchain among the presented ones.
    uint32_t slot = UINT32_MAX;
    for (uint32_t i = 0; i < pInfo->swapchainCount; i++) {
        if (pInfo->pSwapchains[i] == g_vkSwapchain && g_vkSwapchain != VK_NULL_HANDLE) {
            slot = i;
            break;
        }
    }
    if (slot == UINT32_MAX || g_vkDevice == VK_NULL_HANDLE) {
        return origPresent(queue, pInfo);
    }
    // OpenGL already owns the context. If it only drew a few frames it was
    // probably a splash/HWUI surface before the engine's Vulkan started:
    // steal the context back (see hook_eglSwapBuffers for the mirror case).
    // After ~120 GL frames the game really is OpenGL — leave it alone.
    if (currentRenderMode() == 1) {
        if (g_glFramesDrawn > 120) {
            return origPresent(queue, pInfo);
        }
        LOGW("Vulkan: stealing render mode from early OpenGL claim "
             "(gl frames=%d), tearing GL overlay down", g_glFramesDrawn);
        pthread_mutex_lock(&g_renderMutex);
        pthread_mutex_lock(&g_vkMutex);
        if (g_imguiReady)
            ImGui_ImplOpenGL3_Shutdown();
        TeardownCommonImgui();
        g_glDisabled = 1;
        g_glFramesDrawn = 0;
        setRenderMode(0);
        pthread_mutex_unlock(&g_vkMutex);
        pthread_mutex_unlock(&g_renderMutex);
    }
    if (!claimRenderMode(2) && currentRenderMode() != 2) {
        return origPresent(queue, pInfo);
    }
    uint32_t imageIndex = pInfo->pImageIndices[slot];

    pthread_mutex_lock(&g_renderMutex);
    pthread_mutex_lock(&g_vkMutex);
    if (!g_vkReady && !InitVulkanLocked(queue)) {
        g_vkFailed = true;
        LOGE("Vulkan overlay disabled after init failure (game runs untouched). "
             "If the game is OpenGL-only this is expected; see README logcat guide.");
        pthread_mutex_unlock(&g_vkMutex);
        pthread_mutex_unlock(&g_renderMutex);
        return origPresent(queue, pInfo);
    }

    std::vector<VkImage> images;
    {
        uint32_t n = 0;
        if (vkGetSwapchainImagesKHR(g_vkDevice, g_vkSwapchain, &n, nullptr) != VK_SUCCESS || n == 0 || imageIndex >= n) {
            pthread_mutex_unlock(&g_vkMutex);
            pthread_mutex_unlock(&g_renderMutex);
            return origPresent(queue, pInfo);
        }
        images.resize(n);
        vkGetSwapchainImagesKHR(g_vkDevice, g_vkSwapchain, &n, images.data());
    }
    if (!g_vkLogged) {
        g_vkLogged = true;
        LOGI("Vulkan present seen (image %u of %zu) — drawing menu on Vulkan path",
             imageIndex, images.size());
    }

    // ImGui frame (font texture is uploaded by NewFrame on first frame,
    // outside any render pass, using the queue given to the backend).
    ImGui_ImplVulkan_NewFrame();
    NewFrameCommon((int)g_vkExtent.width, (int)g_vkExtent.height);
    NewFrame();
    DrawMenu();
    EndFrame();
    Render();
    ImDrawData *drawData = GetDrawData();

    VkImageView view = VK_NULL_HANDLE;
    VkFramebuffer fb = VK_NULL_HANDLE;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    bool ok = false;
    do {
        VkImageViewCreateInfo vci{};
        vci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        vci.image = images[imageIndex];
        vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vci.format = g_vkFormat;
        vci.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        vci.subresourceRange.baseMipLevel = 0;
        vci.subresourceRange.levelCount = 1;
        vci.subresourceRange.baseArrayLayer = 0;
        vci.subresourceRange.layerCount = 1;
        if (vkCreateImageView(g_vkDevice, &vci, nullptr, &view) != VK_SUCCESS)
            break;

        VkFramebufferCreateInfo fci{};
        fci.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
        fci.renderPass = g_vkRenderPass;
        fci.attachmentCount = 1;
        fci.pAttachments = &view;
        fci.width = g_vkExtent.width;
        fci.height = g_vkExtent.height;
        fci.layers = 1;
        if (vkCreateFramebuffer(g_vkDevice, &fci, nullptr, &fb) != VK_SUCCESS)
            break;

        VkCommandBufferAllocateInfo cai{};
        cai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        cai.commandPool = g_vkCmdPool;
        cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        cai.commandBufferCount = 1;
        if (vkAllocateCommandBuffers(g_vkDevice, &cai, &cmd) != VK_SUCCESS)
            break;

        VkCommandBufferBeginInfo begin{};
        begin.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        if (vkBeginCommandBuffer(cmd, &begin) != VK_SUCCESS)
            break;

        VkImageMemoryBarrier barrier{};
        barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        barrier.oldLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
        barrier.newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.image = images[imageIndex];
        barrier.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        barrier.subresourceRange.baseMipLevel = 0;
        barrier.subresourceRange.levelCount = 1;
        barrier.subresourceRange.baseArrayLayer = 0;
        barrier.subresourceRange.layerCount = 1;
        barrier.srcAccessMask = 0;
        barrier.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                             VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0, 0, nullptr, 0, nullptr, 1, &barrier);

        VkRenderPassBeginInfo rp{};
        rp.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
        rp.renderPass = g_vkRenderPass;
        rp.framebuffer = fb;
        rp.renderArea.offset = {0, 0};
        rp.renderArea.extent = g_vkExtent;
        rp.clearValueCount = 0;
        rp.pClearValues = nullptr;
        vkCmdBeginRenderPass(cmd, &rp, VK_SUBPASS_CONTENTS_INLINE);
        ImGui_ImplVulkan_RenderDrawData(drawData, cmd);
        vkCmdEndRenderPass(cmd); // finalLayout -> PRESENT_SRC_KHR

        if (vkEndCommandBuffer(cmd) != VK_SUCCESS)
            break;

        VkFenceCreateInfo fci2{};
        fci2.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
        if (vkCreateFence(g_vkDevice, &fci2, nullptr, &fence) != VK_SUCCESS)
            break;

        VkSubmitInfo submit{};
        submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        submit.commandBufferCount = 1;
        submit.pCommandBuffers = &cmd;
        if (vkQueueSubmit(queue, 1, &submit, fence) != VK_SUCCESS)
            break;
        // Wait for our own work only, so the image is back in PRESENT layout
        // (and view/framebuffer/cmd may be destroyed) before presenting.
        vkWaitForFences(g_vkDevice, 1, &fence, VK_TRUE, UINT64_MAX);
        ok = true;
    } while (false);

    if (!ok)
        LOGW("Vulkan overlay frame failed; presenting game frame untouched");
    else
        g_vkFramesDrawn++;
    if (fence != VK_NULL_HANDLE)
        vkDestroyFence(g_vkDevice, fence, nullptr);
    if (cmd != VK_NULL_HANDLE)
        vkFreeCommandBuffers(g_vkDevice, g_vkCmdPool, 1, &cmd);
    if (fb != VK_NULL_HANDLE)
        vkDestroyFramebuffer(g_vkDevice, fb, nullptr);
    if (view != VK_NULL_HANDLE)
        vkDestroyImageView(g_vkDevice, view, nullptr);
    pthread_mutex_unlock(&g_vkMutex);
    pthread_mutex_unlock(&g_renderMutex);
    return origPresent(queue, pInfo);
}

// ------------------------------------------------------- hook entry points
static VkResult VKAPI_CALL myVkQueuePresentDrv(VkQueue queue, const VkPresentInfoKHR *pInfo) {
    return VulkanPresentCommon(queue, pInfo, g_origVkPresentDrv);
}
static VkResult VKAPI_CALL myVkQueuePresentExp(VkQueue queue, const VkPresentInfoKHR *pInfo) {
    return VulkanPresentCommon(queue, pInfo, g_origVkPresentExp);
}

static VkResult CaptureSwapchainResult(VkResult result, VkDevice device,
                                       const VkSwapchainCreateInfoKHR *pCreateInfo,
                                       const VkSwapchainKHR *pSwapchain) {
    if (result != VK_SUCCESS || !pCreateInfo || !pSwapchain)
        return result;
    CaptureDevice(g_vkPhysical, device);
    pthread_mutex_lock(&g_vkMutex);
    bool changed = (g_vkSwapchain != *pSwapchain) || (g_vkFormat != pCreateInfo->imageFormat) ||
                   (g_vkExtent.width != pCreateInfo->imageExtent.width) ||
                   (g_vkExtent.height != pCreateInfo->imageExtent.height);
    g_vkSwapchain = *pSwapchain;
    g_vkSurface = pCreateInfo->surface;
    if (pCreateInfo->imageFormat != VK_FORMAT_UNDEFINED)
        g_vkFormat = pCreateInfo->imageFormat;
    g_vkExtent = pCreateInfo->imageExtent;
    if (pCreateInfo->minImageCount > 0)
        g_vkMinImageCount = pCreateInfo->minImageCount;
    if (pCreateInfo->imageSharingMode == VK_SHARING_MODE_CONCURRENT && pCreateInfo->queueFamilyIndexCount > 0
        && pCreateInfo->pQueueFamilyIndices)
        g_vkSwapchainFamily = pCreateInfo->pQueueFamilyIndices[0];
    if (changed && g_vkReady) {
        LOGW("Vulkan swapchain (re)created: %ux%u format=%d — reinitialising overlay",
             g_vkExtent.width, g_vkExtent.height, (int)g_vkFormat);
        CleanupVulkanLocked();
        g_vkFailed = false; // allow one retry with the new swapchain
    }
    pthread_mutex_unlock(&g_vkMutex);
    return result;
}

static VkResult VKAPI_CALL myVkCreateSwapchainDrv(VkDevice device, const VkSwapchainCreateInfoKHR *pCreateInfo,
                                                  const VkAllocationCallbacks *pAllocator, VkSwapchainKHR *pSwapchain) {
    VkResult r = g_origVkCreateSwapchainDrv(device, pCreateInfo, pAllocator, pSwapchain);
    return CaptureSwapchainResult(r, device, pCreateInfo, pSwapchain);
}
static VkResult VKAPI_CALL myVkCreateSwapchainExp(VkDevice device, const VkSwapchainCreateInfoKHR *pCreateInfo,
                                                  const VkAllocationCallbacks *pAllocator, VkSwapchainKHR *pSwapchain) {
    VkResult r = g_origVkCreateSwapchainExp(device, pCreateInfo, pAllocator, pSwapchain);
    return CaptureSwapchainResult(r, device, pCreateInfo, pSwapchain);
}

static void VKAPI_CALL myVkDestroySwapchainDrv(VkDevice device, VkSwapchainKHR swapchain,
                                               const VkAllocationCallbacks *pAllocator) {
    pthread_mutex_lock(&g_vkMutex);
    if (swapchain == g_vkSwapchain) {
        if (g_vkReady) CleanupVulkanLocked();
        g_vkSwapchain = VK_NULL_HANDLE;
    }
    pthread_mutex_unlock(&g_vkMutex);
    if (g_origVkDestroySwapchainDrv) g_origVkDestroySwapchainDrv(device, swapchain, pAllocator);
}
static void VKAPI_CALL myVkDestroySwapchainExp(VkDevice device, VkSwapchainKHR swapchain,
                                               const VkAllocationCallbacks *pAllocator) {
    pthread_mutex_lock(&g_vkMutex);
    if (swapchain == g_vkSwapchain) {
        if (g_vkReady) CleanupVulkanLocked();
        g_vkSwapchain = VK_NULL_HANDLE;
    }
    pthread_mutex_unlock(&g_vkMutex);
    if (g_origVkDestroySwapchainExp) g_origVkDestroySwapchainExp(device, swapchain, pAllocator);
}

static VkResult VKAPI_CALL myVkCreateDeviceDrv(VkPhysicalDevice physicalDevice, const VkDeviceCreateInfo *pCreateInfo,
                                               const VkAllocationCallbacks *pAllocator, VkDevice *pDevice) {
    VkResult r = g_origVkCreateDeviceDrv(physicalDevice, pCreateInfo, pAllocator, pDevice);
    if (r == VK_SUCCESS && pDevice) CaptureDevice(physicalDevice, *pDevice);
    return r;
}
static VkResult VKAPI_CALL myVkCreateDeviceExp(VkPhysicalDevice physicalDevice, const VkDeviceCreateInfo *pCreateInfo,
                                               const VkAllocationCallbacks *pAllocator, VkDevice *pDevice) {
    VkResult r = g_origVkCreateDeviceExp(physicalDevice, pCreateInfo, pAllocator, pDevice);
    if (r == VK_SUCCESS && pDevice) CaptureDevice(physicalDevice, *pDevice);
    return r;
}

static void VKAPI_CALL myVkGetDeviceQueueDrv(VkDevice device, uint32_t queueFamilyIndex, uint32_t queueIndex, VkQueue *pQueue) {
    g_origVkGetDeviceQueueDrv(device, queueFamilyIndex, queueIndex, pQueue);
    if (pQueue) CaptureQueue_(device, queueFamilyIndex, queueIndex, *pQueue);
}
static void VKAPI_CALL myVkGetDeviceQueueExp(VkDevice device, uint32_t queueFamilyIndex, uint32_t queueIndex, VkQueue *pQueue) {
    g_origVkGetDeviceQueueExp(device, queueFamilyIndex, queueIndex, pQueue);
    if (pQueue) CaptureQueue_(device, queueFamilyIndex, queueIndex, *pQueue);
}

static VkResult VKAPI_CALL myVkCreateInstanceExp(const VkInstanceCreateInfo *pCreateInfo,
                                                 const VkAllocationCallbacks *pAllocator, VkInstance *pInstance) {
    VkResult r = g_origVkCreateInstance(pCreateInfo, pAllocator, pInstance);
    if (r == VK_SUCCESS && pInstance && *pInstance)
        g_vkInstance = *pInstance;
    return r;
}

static PFN_vkVoidFunction VKAPI_CALL myVkGetInstanceProcAddr(VkInstance instance, const char *pName) {
    if (!g_origVkGetInstanceProcAddr || !pName)
        return nullptr;
    PFN_vkVoidFunction fn = g_origVkGetInstanceProcAddr(instance, pName);
    if (!fn)
        return fn;
    if (strcmp(pName, "vkCreateDevice") == 0) {
        g_origVkCreateDeviceDrv = (PFN_vkCreateDevice)fn;
        return (PFN_vkVoidFunction)myVkCreateDeviceDrv;
    }
    if (strcmp(pName, "vkQueuePresentKHR") == 0) {
        g_origVkPresentDrv = (PFN_vkQueuePresentKHR)fn;
        return (PFN_vkVoidFunction)myVkQueuePresentDrv;
    }
    if (strcmp(pName, "vkCreateSwapchainKHR") == 0) {
        g_origVkCreateSwapchainDrv = (PFN_vkCreateSwapchainKHR)fn;
        return (PFN_vkVoidFunction)myVkCreateSwapchainDrv;
    }
    if (strcmp(pName, "vkDestroySwapchainKHR") == 0) {
        g_origVkDestroySwapchainDrv = (PFN_vkDestroySwapchainKHR)fn;
        return (PFN_vkVoidFunction)myVkDestroySwapchainDrv;
    }
    if (strcmp(pName, "vkGetDeviceQueue") == 0) {
        g_origVkGetDeviceQueueDrv = (PFN_vkGetDeviceQueue)fn;
        return (PFN_vkVoidFunction)myVkGetDeviceQueueDrv;
    }
    if (strcmp(pName, "vkCreateInstance") == 0) {
        // Rare (usually direct import) — treat like the export path.
        g_origVkCreateInstance = (PFN_vkCreateInstance)fn;
        return (PFN_vkVoidFunction)myVkCreateInstanceExp;
    }
    return fn;
}

static PFN_vkVoidFunction VKAPI_CALL myVkGetDeviceProcAddr(VkDevice device, const char *pName) {
    if (!g_origVkGetDeviceProcAddr || !pName)
        return nullptr;
    PFN_vkVoidFunction fn = g_origVkGetDeviceProcAddr(device, pName);
    if (!fn)
        return fn;
    if (strcmp(pName, "vkCreateDevice") == 0) {
        g_origVkCreateDeviceDrv = (PFN_vkCreateDevice)fn;
        return (PFN_vkVoidFunction)myVkCreateDeviceDrv;
    }
    if (strcmp(pName, "vkQueuePresentKHR") == 0) {
        g_origVkPresentDrv = (PFN_vkQueuePresentKHR)fn;
        return (PFN_vkVoidFunction)myVkQueuePresentDrv;
    }
    if (strcmp(pName, "vkCreateSwapchainKHR") == 0) {
        g_origVkCreateSwapchainDrv = (PFN_vkCreateSwapchainKHR)fn;
        return (PFN_vkVoidFunction)myVkCreateSwapchainDrv;
    }
    if (strcmp(pName, "vkDestroySwapchainKHR") == 0) {
        g_origVkDestroySwapchainDrv = (PFN_vkDestroySwapchainKHR)fn;
        return (PFN_vkVoidFunction)myVkDestroySwapchainDrv;
    }
    if (strcmp(pName, "vkGetDeviceQueue") == 0) {
        g_origVkGetDeviceQueueDrv = (PFN_vkGetDeviceQueue)fn;
        return (PFN_vkVoidFunction)myVkGetDeviceQueueDrv;
    }
    return fn;
}

// --------------------------------------------------------------- installer
static void *ResolveVkSymbol(void *libHandle, const char *sym) {
    void *p = nullptr;
    if (libHandle)
        p = dlsym(libHandle, sym);
    if (!p)
        p = (void *)DobbySymbolResolver("/system/lib64/libvulkan.so", sym);
    if (!p)
        p = dlsym(RTLD_DEFAULT, sym);
    return p;
}

static bool InstallVulkanHooks() {
    if (g_vkHooksInstalled)
        return true;
    void *handle = dlopen("libvulkan.so", RTLD_NOW | RTLD_GLOBAL);
    if (!handle) {
        LOGD("Vulkan: dlopen(libvulkan.so) failed (yet): %s", dlerror());
        return false;
    }
    auto *getInst = (PFN_vkGetInstanceProcAddr)ResolveVkSymbol(handle, "vkGetInstanceProcAddr");
    auto *getDev = (PFN_vkGetDeviceProcAddr)ResolveVkSymbol(handle, "vkGetDeviceProcAddr");
    if (!getInst || !getDev) {
        LOGW("Vulkan: proc-addr exports missing getInst=%p getDev=%p", (void *)getInst, (void *)getDev);
        return false;
    }
    int hooked = 0;
    if (DobbyHook((void *)getInst, (void *)myVkGetInstanceProcAddr,
                  (void **)&g_origVkGetInstanceProcAddr) == 0)
        hooked++;
    if (DobbyHook((void *)getDev, (void *)myVkGetDeviceProcAddr,
                  (void **)&g_origVkGetDeviceProcAddr) == 0)
        hooked++;

    // Direct loader exports (apps calling via PLT instead of proc-addr).
    void *p;
    if ((p = ResolveVkSymbol(handle, "vkCreateInstance")) != nullptr &&
        DobbyHook(p, (void *)myVkCreateInstanceExp, (void **)&g_origVkCreateInstance) == 0)
        hooked++;
    if ((p = ResolveVkSymbol(handle, "vkCreateDevice")) != nullptr &&
        DobbyHook(p, (void *)myVkCreateDeviceExp, (void **)&g_origVkCreateDeviceExp) == 0)
        hooked++;
    if ((p = ResolveVkSymbol(handle, "vkGetDeviceQueue")) != nullptr &&
        DobbyHook(p, (void *)myVkGetDeviceQueueExp, (void **)&g_origVkGetDeviceQueueExp) == 0)
        hooked++;
    if ((p = ResolveVkSymbol(handle, "vkCreateSwapchainKHR")) != nullptr &&
        DobbyHook(p, (void *)myVkCreateSwapchainExp, (void **)&g_origVkCreateSwapchainExp) == 0)
        hooked++;
    if ((p = ResolveVkSymbol(handle, "vkDestroySwapchainKHR")) != nullptr &&
        DobbyHook(p, (void *)myVkDestroySwapchainExp, (void **)&g_origVkDestroySwapchainExp) == 0)
        hooked++;
    if ((p = ResolveVkSymbol(handle, "vkQueuePresentKHR")) != nullptr &&
        DobbyHook(p, (void *)myVkQueuePresentExp, (void **)&g_origVkPresentExp) == 0)
        hooked++;

    if (hooked > 0) {
        g_vkHooksInstalled = true;
        LOGI("Vulkan hooks installed (%d entry points)", hooked);
        return true;
    }
    LOGW("Vulkan: DobbyHook failed for all entry points");
    return false;
}

#endif // ZYGISK_MENU_VULKAN_H
