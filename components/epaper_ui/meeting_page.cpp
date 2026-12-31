#include "epaper_ui/meeting_page.h"

#include "epaper_ui/button.h"
#include "epaper_ui/menu_toggle.h"
#include "render_utils.h"

namespace epaper_ui {
namespace {

constexpr int kMargin = design::spacing::k16;
constexpr auto kHeadingRole = design::TypographyRole::kHeadingH1;
constexpr auto kStatusRole = design::TypographyRole::kLabelXL;
constexpr auto kElapsedRole = design::TypographyRole::kDisplay;
constexpr auto kDetailRole = design::TypographyRole::kBody;

}  // namespace

void DrawMeetingPage(uint8_t* framebuffer,
                     int raw_width,
                     int raw_height,
                     int portrait_width,
                     int portrait_height,
                     const MeetingPageState& state,
                     const StatusBarState& status_bar_state,
                     const GlobalFooterState& footer_state)
{
    if (framebuffer == nullptr) {
        return;
    }
    const int page_width = portrait_width - (2 * kMargin);
    int y = StatusBarHeight() + design::spacing::k16;
    const auto draw_line = [&](const std::string& text, design::TypographyRole role) {
        DrawTypographyText(framebuffer, raw_width, raw_height, portrait_width, portrait_height,
                           kMargin, y, text, role, design::color::kBlack);
        y += LineHeight(role);
    };

    FillPortraitRect(framebuffer, raw_width, raw_height, portrait_width, portrait_height,
                     {0, 0, portrait_width, portrait_height}, design::color::kWhite);
    DrawStatusBar(framebuffer, raw_width, raw_height, portrait_width, portrait_height,
                  status_bar_state);

    draw_line("Meeting", kHeadingRole);
    y += design::spacing::k48;
    draw_line(state.status_text, kStatusRole);
    y += design::spacing::k8;
    draw_line(state.elapsed_text, kElapsedRole);
    y += design::spacing::k16;
    for (const std::string& line : WrapTextToWidth(kDetailRole, state.detail_text, page_width)) {
        draw_line(line, kDetailRole);
    }

    // The controls hang from the footer, so changing text above never moves them.
    const int footer_top = portrait_height - design::global_footer::kBottomPadding -
                           design::global_footer::kButtonSize;
    MenuToggleStyle toggle_style = {};
    toggle_style.width = page_width;
    const int toggle_y = footer_top - design::spacing::k16 - toggle_style.height;
    ButtonStyle button_style = {};
    button_style.width = page_width;
    button_style.variant = ButtonVariant::kPrimary;
    const int button_y = toggle_y - design::spacing::k16 - button_style.height;

    DrawButton(framebuffer, raw_width, raw_height, portrait_width, portrait_height, kMargin,
               button_y, {state.button_text, state.button_selected}, button_style);
    const ToggleVisualState toggle =
        state.transcribe_selected
            ? (state.transcribe ? ToggleVisualState::kFocusOn : ToggleVisualState::kFocusOff)
            : (state.transcribe ? ToggleVisualState::kOn : ToggleVisualState::kOff);
    DrawMenuToggle(framebuffer, raw_width, raw_height, portrait_width, portrait_height, kMargin,
                   toggle_y, {"Transcribe", toggle}, toggle_style);
    DrawGlobalFooter(framebuffer, raw_width, raw_height, portrait_width, portrait_height,
                     footer_state);
}

}  // namespace epaper_ui
