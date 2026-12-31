#include "meeting_page_runtime.h"

#include <cstdio>
#include <mutex>

#include "meeting_service.h"
#include "page_navigation/navigation_model.h"
#include "page_navigation/roving_focus.h"
#include "ui_refresh_runtime.h"

namespace meeting_page_runtime {
namespace {

using footer_runtime::FooterFocusItem;
using page_navigation::NavigationItemRole;

std::mutex s_mutex;
const page_navigation::NavigationModel s_model =
    page_navigation::BuildMeetingPageNavigationModel();
page_navigation::RovingFocus s_focus{s_model.item_count, 0};

NavigationItemRole FocusedRoleLocked()
{
    const page_navigation::NavigationItemDescriptor* item = s_model.ItemAt(s_focus.index());
    return item != nullptr ? item->role : NavigationItemRole::kUnknown;
}

FooterFocusItem FooterItemForRole(NavigationItemRole role)
{
    switch (role) {
        case NavigationItemRole::kFooterHome:
            return FooterFocusItem::kHome;
        case NavigationItemRole::kFooterSettings:
            return FooterFocusItem::kSettings;
        case NavigationItemRole::kFooterWifi:
            return FooterFocusItem::kWifi;
        case NavigationItemRole::kFooterTime:
            return FooterFocusItem::kTime;
        case NavigationItemRole::kFooterSticky:
            return FooterFocusItem::kSticky;
        default:
            return FooterFocusItem::kNone;
    }
}

std::string FormatElapsed(uint32_t elapsed_ms)
{
    const unsigned seconds = elapsed_ms / 1000U;
    char text[24] = {};
    std::snprintf(text, sizeof(text), "%u:%02u:%02u", seconds / 3600U, (seconds / 60U) % 60U,
                  seconds % 60U);
    return text;
}

epaper_ui::MeetingPageState BuildState()
{
    const meeting_service::Snapshot meeting = meeting_service::GetSnapshot();
    epaper_ui::MeetingPageState state = {};
    state.elapsed_text = FormatElapsed(meeting.elapsed_ms);
    state.transcribe = meeting.transcribe;
    state.button_text = "Stop recording";
    switch (meeting.state) {
        case meeting_service::State::kStarting:
            state.status_text = "Starting...";
            break;
        case meeting_service::State::kRecording:
            state.status_text = "Recording";
            state.detail_text = "Saved to the SD card as you go. You can leave this page.";
            break;
        case meeting_service::State::kStopping:
            state.status_text = "Saving...";
            break;
        case meeting_service::State::kIdle:
        default:
            state.button_text = "Start recording";
            state.status_text = meeting.saved ? "Saved to Notes" : "Ready";
            break;
    }
    std::lock_guard<std::mutex> lock(s_mutex);
    state.button_selected = FocusedRoleLocked() == NavigationItemRole::kMeetingPageRecordButton;
    state.transcribe_selected =
        FocusedRoleLocked() == NavigationItemRole::kMeetingPageTranscribeToggle;
    return state;
}

}  // namespace

esp_err_t UpdateDisplayState()
{
    return display_service::SetMeetingPageState(BuildState());
}

esp_err_t UpdateDisplayStateAndRequestRefresh(
    const display_service::RefreshRequest& refresh_request)
{
    return ui_refresh_runtime::Schedule(ui_refresh_runtime::SurfaceKey::kMeetingPage,
                                        &UpdateDisplayState, refresh_request);
}

page_actions::FocusMoveOutcome MoveFocus(int delta)
{
    page_actions::FocusMoveOutcome result = {};
    std::lock_guard<std::mutex> lock(s_mutex);
    const FooterFocusItem before = FooterItemForRole(FocusedRoleLocked());
    if (delta == 0 || !s_focus.Move(delta)) {
        return result;
    }
    result.handled = true;
    result.play_navigation_cue = true;
    result.apply_page_state = true;
    result.sync_footer_projection = before != FooterItemForRole(FocusedRoleLocked());
    return result;
}

ActivateResult ActivateFocusedItem()
{
    NavigationItemRole role = NavigationItemRole::kUnknown;
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        role = FocusedRoleLocked();
    }
    switch (role) {
        case NavigationItemRole::kMeetingPageRecordButton:
            if (meeting_service::IsActive()) {
                meeting_service::Stop();
            } else {
                meeting_service::Start();
            }
            return {.handled = true};
        case NavigationItemRole::kMeetingPageTranscribeToggle:
            meeting_service::SetTranscribe(!meeting_service::GetSnapshot().transcribe);
            return {.handled = true};
        case NavigationItemRole::kFooterSticky:
            return {};  // page_input_runtime handles this one for every page.
        default: {
            const FooterFocusItem item = FooterItemForRole(role);
            return {.handled = item != FooterFocusItem::kNone, .footer_item = item};
        }
    }
}

footer_runtime::ProjectionState BuildFooterProjectionState()
{
    std::lock_guard<std::mutex> lock(s_mutex);
    return {.focused_item = FooterItemForRole(FocusedRoleLocked())};
}

void ResetFocus()
{
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        s_focus.Configure(s_model.item_count, 0);
    }
    footer_runtime::SetProjectionState(BuildFooterProjectionState());
}

}  // namespace meeting_page_runtime
