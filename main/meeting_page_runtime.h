#ifndef MEETING_PAGE_RUNTIME_H_
#define MEETING_PAGE_RUNTIME_H_

#include "display_service.h"
#include "esp_err.h"
#include "footer_runtime.h"
#include "page_action_result.h"

// The Meeting page: one start/stop button and the transcription choice. The recording itself
// belongs to meeting_service and carries on when the user leaves the page.
namespace meeting_page_runtime {

struct ActivateResult {
    bool handled = false;
    footer_runtime::FooterFocusItem footer_item = footer_runtime::FooterFocusItem::kNone;
};

esp_err_t UpdateDisplayState();
esp_err_t UpdateDisplayStateAndRequestRefresh(
    const display_service::RefreshRequest& refresh_request);
page_actions::FocusMoveOutcome MoveFocus(int delta);
ActivateResult ActivateFocusedItem();
footer_runtime::ProjectionState BuildFooterProjectionState();
void ResetFocus();

}  // namespace meeting_page_runtime

#endif  // MEETING_PAGE_RUNTIME_H_
