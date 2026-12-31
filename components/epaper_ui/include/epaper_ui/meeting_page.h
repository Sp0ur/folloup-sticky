#ifndef EPAPER_UI_MEETING_PAGE_H_
#define EPAPER_UI_MEETING_PAGE_H_

#include <cstdint>
#include <string>

#include "epaper_ui/global_footer.h"
#include "epaper_ui/status_bar.h"

namespace epaper_ui {

struct MeetingPageState {
    std::string status_text = {};
    std::string elapsed_text = {};
    std::string detail_text = {};
    std::string button_text = {};
    bool button_selected = false;
    bool transcribe = true;
    bool transcribe_selected = false;

    bool operator==(const MeetingPageState& other) const = default;
};

void DrawMeetingPage(uint8_t* framebuffer,
                     int raw_width,
                     int raw_height,
                     int portrait_width,
                     int portrait_height,
                     const MeetingPageState& state,
                     const StatusBarState& status_bar_state,
                     const GlobalFooterState& footer_state);

}  // namespace epaper_ui

#endif  // EPAPER_UI_MEETING_PAGE_H_
