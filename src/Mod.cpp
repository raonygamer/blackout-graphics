#include "settings/SettingsMenu.hpp"
#include <blackout/LocalizationAssets.hpp>
#include <blackout/ModAPI.hpp>

BLACKOUT_EXPORT bool BlackoutLoad(const blackout::ModAPI* api, const char*)
{
    if (!api || api->Version != blackout::APIVersion || api->Size < sizeof(*api))
        return false;
    return blackout::LocalizationAssets::publish(*api, "assets/translations/menu.json") && graphics::SettingsMenu::publish(*api);
}
