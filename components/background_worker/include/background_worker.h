#ifndef BACKGROUND_WORKER_H_
#define BACKGROUND_WORKER_H_

#include <functional>

namespace background_worker {

// Queues a job on the shared worker for slow, stack-heavy work (Gemini requests, loading
// clips from SD). Jobs run one at a time, in order. Returns false if the job was not queued.
//
// One permanent task with a PSRAM stack, because an 8 KB internal-RAM stack usually cannot
// be allocated once the app is up. The cost: a job must never touch flash, NVS reads
// included, since the PSRAM stack is unreachable while the flash cache is off. Hand such
// work to storage_service::RunOnWorker().
//
// `name` must be a string literal; it is only used for logging.
bool Post(const char* name, std::function<void()> job);

}  // namespace background_worker

#endif  // BACKGROUND_WORKER_H_
