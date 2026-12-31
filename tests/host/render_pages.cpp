// Draws the home and Meeting pages with the firmware's own code, as PGM images to look at.
#include <cstdio>
#include <string>
#include <vector>

#include "epaper_ui/dashboard_page.h"
#include "epaper_ui/meeting_page.h"
#include "project_assets.h"

namespace {
constexpr int kRawWidth = 800, kRawHeight = 480, kWidth = 480, kHeight = 800;

epaper_ui::GlobalFooterState Footer(bool recording)
{
    epaper_ui::GlobalFooterState f = {};
    f.visible = true;
    f.mic.visible = true;
    f.mic.active = recording;
    f.mic.idle_icon = project_assets::GetIcon(EmbeddedIconId::kMicOff);
    f.mic.active_icon = project_assets::GetIcon(EmbeddedIconId::kMicOn);
    return f;
}

template <typename Draw>
void Save(const std::string& path, Draw draw)
{
    std::vector<uint8_t> raw(kRawWidth * kRawHeight / 8, 0xFF);
    draw(raw.data());
    std::FILE* out = std::fopen(path.c_str(), "wb");
    std::fprintf(out, "P5\n%d %d\n255\n", kRawWidth, kRawHeight);
    for (int i = 0; i < kRawWidth * kRawHeight; ++i) {
        std::fputc((raw[i / 8] >> (7 - i % 8)) & 1 ? 255 : 0, out);
    }
    std::fclose(out);
}

void Meeting(const std::string& path, const epaper_ui::MeetingPageState& state, bool recording)
{
    Save(path, [&](uint8_t* raw) {
        epaper_ui::DrawMeetingPage(raw, kRawWidth, kRawHeight, kWidth, kHeight, state, {}, Footer(recording));
    });
}

void Home(const std::string& path, int selected)
{
    epaper_ui::DashboardPageState state = {};
    state.welcome_message.title_text = epaper_ui::WelcomeMessageTitle(0);
    state.welcome_message.current_date = {"Tuesday", "Dec 29, 2026"};
    state.current_progress.label_text = "Task tracker";
    state.current_progress.status_text = "1/3 completed";
    state.current_progress.progress_percent = 33;
    state.menu.items = {{"Meeting", "REC"}, {"Follow up", "2"}, {"Summarize", ""},
                        {"Vibe check", ""}, {"Notes", "14"},    {"Todos", "3"}};
    state.menu.selected_index = selected;
    state.menu.anchor_index = selected;
    Save(path, [&](uint8_t* raw) {
        epaper_ui::DrawDashboardPage(raw, kRawWidth, kRawHeight, kWidth, kHeight, state, {}, Footer(true));
    });
}
}  // namespace

int main(int, char** argv)
{
    const std::string out = argv[1];
    Home(out + "/home_top.pgm", 0);
    Home(out + "/home_end.pgm", 5);
    Meeting(out + "/meeting_ready.pgm", {"Ready", "0:00:00", "", "Start recording", true, true, false}, false);
    Meeting(out + "/meeting_recording.pgm",
            {"Recording", "1:23:40", "Saved to the SD card as you go. You can leave this page.",
             "Stop recording", false, false, true}, true);
}
