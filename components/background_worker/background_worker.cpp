#include "background_worker.h"

#include <deque>
#include <mutex>
#include <utility>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "followup_task_config.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/task.h"

namespace background_worker {
namespace {

constexpr const char* kTag = "BackgroundWorker";
constexpr uint32_t kStackBytes = 12288;
constexpr size_t kMaxQueuedJobs = 8;

struct Job {
    const char* name = "";
    std::function<void()> run;
};

std::mutex s_mutex;
std::deque<Job> s_jobs;
TaskHandle_t s_task = nullptr;

void WorkerTask(void*)
{
    while (true) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        while (true) {
            Job job;
            {
                std::lock_guard<std::mutex> lock(s_mutex);
                if (s_jobs.empty()) {
                    break;
                }
                job = std::move(s_jobs.front());
                s_jobs.pop_front();
            }
            // TLS still needs internal RAM, so record what was available.
            ESP_LOGI(kTag, "Job '%s' started: internal free=%u largest=%u", job.name,
                     static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)),
                     static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL)));
            job.run();
            ESP_LOGI(kTag, "Job '%s' finished: unused stack=%u", job.name,
                     static_cast<unsigned>(uxTaskGetStackHighWaterMark(nullptr)));
        }
    }
}

}  // namespace

bool Post(const char* name, std::function<void()> job)
{
    if (!job) {
        return false;
    }

    std::lock_guard<std::mutex> lock(s_mutex);
    if (s_jobs.size() >= kMaxQueuedJobs) {
        ESP_LOGW(kTag, "Queue full; dropping '%s'", name);
        return false;
    }
    if (s_task == nullptr) {
        const BaseType_t created = xTaskCreatePinnedToCoreWithCaps(
            WorkerTask, "background", kStackBytes, nullptr,
            followup_task_config::kPriorityGemini, &s_task, followup_task_config::kSystemCore,
            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (created != pdPASS) {
            s_task = nullptr;
            ESP_LOGE(kTag, "Failed to create worker for '%s'", name);
            return false;
        }
    }
    s_jobs.push_back({.name = name, .run = std::move(job)});
    xTaskNotifyGive(s_task);
    return true;
}

}  // namespace background_worker
