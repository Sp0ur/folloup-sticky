#include "home_menu.h"

namespace home_menu {
namespace {

std::vector<App>& MutableApps()
{
    static std::vector<App> apps;
    return apps;
}

}  // namespace

void Register(const App& app)
{
    MutableApps().push_back(app);
}

const std::vector<App>& Apps()
{
    return MutableApps();
}

}  // namespace home_menu
