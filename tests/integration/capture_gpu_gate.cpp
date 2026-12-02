#include "capture_gpu_gate.hpp"

#include "wlr_compat.hpp"
#include <atomic>
#include <chrono>
#include <thread>
#include <unistd.h>

#if SEASIDE_TEST_VULKAN && __has_include(<vulkan/vulkan.h>)
extern "C" {
#include <wlr/render/vulkan.h>
}

struct CaptureGpuGate::State {
    wlr_renderer *renderer = nullptr;
    VkDevice device{};
    VkEvent event{};
    VkCommandPool pool{};
    VkSemaphore semaphore{};
    int fd = -1;
    bool submitted = false;
    std::atomic_bool signaled{false};
    std::jthread watchdog;
    void signal() {
        if (!signaled.exchange(true)) {
            vkSetEvent(device, event);
        }
    }
    ~State() {
        watchdog.request_stop();
        if (watchdog.joinable()) {
            watchdog.join();
        }
        if (fd >= 0) {
            close(fd);
        }
        if (!device) {
            return;
        }
        if (submitted) {
            signal();
            vkDeviceWaitIdle(device);
        }
        vkDestroySemaphore(device, semaphore, nullptr);
        vkDestroyCommandPool(device, pool, nullptr);
        vkDestroyEvent(device, event, nullptr);
        wlr_renderer_destroy(renderer);
    }
};

std::unique_ptr<CaptureGpuGate> CaptureGpuGate::create(int drm_fd) {
    auto gate = std::make_unique<CaptureGpuGate>();
    gate->state = std::make_unique<State>();
    auto &s = *gate->state;
    s.renderer = wlr_vk_renderer_create_with_drm_fd(drm_fd);
    if (!s.renderer) {
        return {};
    }
    s.device = wlr_vk_renderer_get_device(s.renderer);
    VkEventCreateInfo event{};
    event.sType = VK_STRUCTURE_TYPE_EVENT_CREATE_INFO;
    VkCommandPoolCreateInfo pool{};
    pool.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    pool.queueFamilyIndex = wlr_vk_renderer_get_queue_family(s.renderer);
    if (vkCreateEvent(s.device, &event, nullptr, &s.event) != VK_SUCCESS ||
        vkCreateCommandPool(s.device, &pool, nullptr, &s.pool) != VK_SUCCESS) {
        return {};
    }
    VkCommandBufferAllocateInfo alloc{};
    alloc.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    alloc.commandPool = s.pool;
    alloc.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    alloc.commandBufferCount = 1;
    VkCommandBuffer cmd;
    VkCommandBufferBeginInfo begin{};
    begin.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    if (vkAllocateCommandBuffers(s.device, &alloc, &cmd) != VK_SUCCESS ||
        vkBeginCommandBuffer(cmd, &begin) != VK_SUCCESS) {
        return {};
    }
    vkCmdWaitEvents(cmd, 1, &s.event, VK_PIPELINE_STAGE_HOST_BIT,
                    VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, nullptr, 0, nullptr, 0, nullptr);
    if (vkEndCommandBuffer(cmd) != VK_SUCCESS) {
        return {};
    }
    VkExportSemaphoreCreateInfo external{};
    external.sType = VK_STRUCTURE_TYPE_EXPORT_SEMAPHORE_CREATE_INFO;
    external.handleTypes = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT;
    VkSemaphoreCreateInfo semaphore{};
    semaphore.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
    semaphore.pNext = &external;
    if (vkCreateSemaphore(s.device, &semaphore, nullptr, &s.semaphore) != VK_SUCCESS) {
        return {};
    }
    VkSubmitInfo submit{};
    submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    submit.commandBufferCount = 1;
    submit.pCommandBuffers = &cmd;
    submit.signalSemaphoreCount = 1;
    submit.pSignalSemaphores = &s.semaphore;
    VkQueue queue;
    vkGetDeviceQueue(s.device, pool.queueFamilyIndex, 0, &queue);
    if (vkQueueSubmit(queue, 1, &submit, VK_NULL_HANDLE) != VK_SUCCESS) {
        return {};
    }
    s.submitted = true;
    // A driver which unexpectedly blocks a test ioctl cannot strand a busy
    // hardware queue. Tests still require an observed *unsignalled* sync_file.
    s.watchdog = std::jthread([&s](std::stop_token stop) {
        auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        while (!stop.stop_requested() && !s.signaled &&
               std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        s.signal();
    });
    VkSemaphoreGetFdInfoKHR info{};
    info.sType = VK_STRUCTURE_TYPE_SEMAPHORE_GET_FD_INFO_KHR;
    info.semaphore = s.semaphore;
    info.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT;
    auto get_fd = reinterpret_cast<PFN_vkGetSemaphoreFdKHR>(
        vkGetDeviceProcAddr(s.device, "vkGetSemaphoreFdKHR"));
    if (!get_fd || get_fd(s.device, &info, &s.fd) != VK_SUCCESS) {
        return {};
    }
    return gate;
}
void CaptureGpuGate::signal() {
    state->signal();
}
int CaptureGpuGate::fence_fd() const {
    return state->fd;
}
#else
struct CaptureGpuGate::State {};
std::unique_ptr<CaptureGpuGate> CaptureGpuGate::create(int) {
    return {};
}
void CaptureGpuGate::signal() {}
int CaptureGpuGate::fence_fd() const {
    return -1;
}
#endif
CaptureGpuGate::~CaptureGpuGate() = default;
