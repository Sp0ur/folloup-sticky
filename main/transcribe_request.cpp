#include "transcribe_request.h"

#include "background_worker.h"
#include "esp_log.h"
#include "overlay_runtime.h"
#include "transcription_service.h"

namespace transcribe_request {

void RequestAsync(const std::string& recording_id)
{
    if (recording_id.empty()) {
        return;
    }
    const bool posted = background_worker::Post("retranscribe", [recording_id]() {
        if (!transcription_service::Request(recording_id)) {
            ESP_LOGW("TranscribeRequest", "Could not queue %s", recording_id.c_str());
        }
    });
    epaper_ui::ToastState toast = {};
    toast.visible = true;
    toast.body_text = !posted                              ? "Busy, try again"
                      : transcription_service::CanRunNow() ? "Transcribing recording..."
                                                           : "Will transcribe later";
    (void)overlay_runtime::ShowToastForDuration(toast, 2500);
}

}  // namespace transcribe_request
