#ifndef HOME_MENU_H_
#define HOME_MENU_H_

#include <string>
#include <vector>

#include "recording_archive_service.h"

// The apps on the home menu, in the order they are registered. To add one, give it a page and
// call Register from app_shell's RegisterHomeApps; the menu, focus and scrolling follow.
namespace home_menu {

struct App {
    const char* label = "";
    // Opens the app. Runs on the input task, so it must not block.
    void (*open)() = nullptr;
    // Optional text for the badge beside the label; empty hides it.
    std::string (*badge)(const recording_archive_service::Snapshot& archive) = nullptr;
};

// Startup only: the list is read without a lock once events and input are running.
void Register(const App& app);
const std::vector<App>& Apps();

}  // namespace home_menu

#endif  // HOME_MENU_H_
