#ifndef EPAPER_UI_DASHBOARD_PAGE_H_
#define EPAPER_UI_DASHBOARD_PAGE_H_

#include <cstdint>
#include <string>
#include <vector>

#include "epaper_ui/completion_banner.h"
#include "epaper_ui/global_footer.h"
#include "epaper_ui/menu_item.h"
#include "epaper_ui/progress_bar.h"
#include "epaper_ui/status_bar.h"
#include "epaper_ui/welcome_message.h"

namespace epaper_ui {

struct DashboardMenuEntry {
    std::string label_text = {};
    std::string badge_text = {};  // Empty for no badge.

    bool operator==(const DashboardMenuEntry& other) const = default;
};

struct DashboardPageMenuState {
    std::vector<DashboardMenuEntry> items = {};
    int selected_index = -1;
    // Keeps this item in view, also while focus is on the footer.
    int anchor_index = 0;

    bool operator==(const DashboardPageMenuState& other) const = default;
};

struct DashboardPageState {
    int navigation_focus_index = -1;
    WelcomeMessageState welcome_message = {};
    bool shows_completion_banner = false;
    CompletionBannerState completion_banner = {};
    ProgressBarState current_progress = {};
    DashboardPageMenuState menu = {};

    bool operator==(const DashboardPageState& other) const = default;
};

void DrawDashboardPage(uint8_t* framebuffer,
                       int raw_width,
                       int raw_height,
                       int portrait_width,
                       int portrait_height,
                       const DashboardPageState& state,
                       const StatusBarState& status_bar_state,
                       const GlobalFooterState& footer_state);

}  // namespace epaper_ui

#endif  // EPAPER_UI_DASHBOARD_PAGE_H_
