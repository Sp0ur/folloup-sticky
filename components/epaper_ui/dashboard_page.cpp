#include "epaper_ui/dashboard_page.h"

#include <algorithm>

#include "epaper_ui/menu_container.h"
#include "render_utils.h"

namespace epaper_ui {
namespace {

constexpr int kMargin = design::spacing::k16;
constexpr int kContentTopGap = design::spacing::k32;
constexpr int kWelcomeMiddleGap = design::spacing::k48;
constexpr int kMiddleMenuGap = design::spacing::k8;
constexpr auto kProgressLabelRole = design::TypographyRole::kLabelSmallBlack;

constexpr int kScrollBarWidth = design::spacing::k4;

int PageWidth(int portrait_width)
{
    return std::max(0, portrait_width - (2 * kMargin));
}

WelcomeMessageStyle WelcomeStyle(int width)
{
    WelcomeMessageStyle style = {};
    style.title_max_width = width;
    return style;
}

CompletionBannerStyle BannerStyle(int width)
{
    CompletionBannerStyle style = {};
    style.width = width;
    return style;
}

ProgressBarStyle ProgressStyle(int width)
{
    ProgressBarStyle style = {};
    style.label_role = kProgressLabelRole;
    style.width = width;
    return style;
}

MenuContainerState MenuState(const DashboardPageState& state)
{
    return {state.menu.selected_index, static_cast<int>(state.menu.items.size())};
}

MenuContainerStyle MenuStyle(int width)
{
    MenuContainerStyle style = {};
    style.direction = MenuContainerDirection::kVertical;
    style.sizing = MenuContainerSizing::kFixedItemExtent;
    style.width = width;
    style.item_height = design::menu_item::kHeight;
    style.item_gap = 0;
    return style;
}

struct Layout {
    UiRect welcome = {};
    bool shows_banner = false;
    UiRect middle = {};
    int menu_y = 0;
    int menu_rows = 0;  // How many fit above the footer.
};

Layout BuildLayout(int portrait_width, int portrait_height, const DashboardPageState& state)
{
    const int page_width = PageWidth(portrait_width);
    const int content_top = StatusBarHeight() + kContentTopGap;

    Layout layout = {};
    layout.welcome =
        WelcomeMessageBounds(kMargin, content_top, state.welcome_message, WelcomeStyle(page_width));
    const int middle_y = layout.welcome.bottom() + kWelcomeMiddleGap;
    layout.shows_banner = state.shows_completion_banner;
    if (layout.shows_banner) {
        layout.middle = CompletionBannerBounds(kMargin, middle_y, state.completion_banner,
                                               BannerStyle(page_width));
    } else {
        layout.middle =
            ProgressBarBounds(kMargin, middle_y, state.current_progress, ProgressStyle(page_width));
    }
    layout.menu_y = layout.middle.bottom() + kMiddleMenuGap;
    const int footer_top = portrait_height - design::global_footer::kBottomPadding -
                           design::global_footer::kButtonSize;
    layout.menu_rows = std::max(1, (footer_top - layout.menu_y) / design::menu_item::kHeight);
    return layout;
}

}  // namespace

void DrawDashboardPage(uint8_t* framebuffer,
                       int raw_width,
                       int raw_height,
                       int portrait_width,
                       int portrait_height,
                       const DashboardPageState& state,
                       const StatusBarState& status_bar_state,
                       const GlobalFooterState& footer_state)
{
    if (framebuffer == nullptr) {
        return;
    }

    FillPortraitRect(framebuffer, raw_width, raw_height, portrait_width, portrait_height,
                     {0, 0, portrait_width, portrait_height}, design::color::kWhite);
    DrawStatusBar(framebuffer, raw_width, raw_height, portrait_width, portrait_height,
                  status_bar_state);

    const int page_width = PageWidth(portrait_width);
    const Layout layout = BuildLayout(portrait_width, portrait_height, state);

    DrawWelcomeMessage(framebuffer, raw_width, raw_height, portrait_width, portrait_height,
                       layout.welcome.x, layout.welcome.y, state.welcome_message,
                       WelcomeStyle(page_width));

    if (layout.shows_banner) {
        DrawCompletionBanner(framebuffer, raw_width, raw_height, portrait_width, portrait_height,
                             layout.middle.x, layout.middle.y, state.completion_banner,
                             BannerStyle(page_width));
    } else {
        DrawProgressBar(framebuffer, raw_width, raw_height, portrait_width, portrait_height,
                        layout.middle.x, layout.middle.y, state.current_progress,
                        ProgressStyle(page_width));
    }

    const int count = static_cast<int>(state.menu.items.size());
    const int first = MenuWindowStart(state.menu.anchor_index, count, layout.menu_rows);
    const int rows = std::min(count, layout.menu_rows);
    const bool scrolls = count > layout.menu_rows;
    const int menu_width = page_width - (scrolls ? kScrollBarWidth + design::spacing::k8 : 0);
    for (int row = 0; row < rows; ++row) {
        const int index = first + row;
        const DashboardMenuEntry& entry = state.menu.items[static_cast<size_t>(index)];
        const UiRect bounds = MenuContainerItemBounds(kMargin, layout.menu_y, MenuState(state),
                                                      MenuStyle(menu_width), row);
        MenuItemState item = {};
        item.label_text = entry.label_text;
        item.selected = index == state.menu.selected_index;
        item.shows_badge = !entry.badge_text.empty();
        item.badge = {entry.badge_text, false};

        MenuItemStyle item_style = {};
        item_style.width = bounds.width;
        item_style.height = bounds.height;
        if (row == rows - 1) {
            item_style.bottom_border_thickness = 0;  // no separator under the last row
        }
        DrawMenuItem(framebuffer, raw_width, raw_height, portrait_width, portrait_height, bounds.x,
                     bounds.y, item, item_style);
    }

    if (scrolls) {
        const int track_height = rows * design::menu_item::kHeight;
        const int track_x = portrait_width - kMargin - kScrollBarWidth;
        FillPortraitRect(framebuffer, raw_width, raw_height, portrait_width, portrait_height,
                         {track_x + kScrollBarWidth / 2, layout.menu_y, 1, track_height},
                         design::color::kBlack);
        FillPortraitRect(framebuffer, raw_width, raw_height, portrait_width, portrait_height,
                         {track_x, layout.menu_y + (track_height * first) / count, kScrollBarWidth,
                          (track_height * rows) / count},
                         design::color::kBlack);
    }

    DrawGlobalFooter(framebuffer, raw_width, raw_height, portrait_width, portrait_height,
                     footer_state);
}

}  // namespace epaper_ui
