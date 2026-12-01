#include "SettingsMenu.hpp"
#include "../antialiasing/SMAA.hpp"
#include "../effects/ReloadBlur.hpp"
#include "../sampling/Sampling.hpp"
#include "../visibility/Visibility.hpp"
#include <blackout/MenuItem.hpp>
#include <blackout/SharedOptions.hpp>
namespace graphics
{
    bool SettingsMenu::publish(const blackout::ModAPI& api)
    {
        static constexpr blackout::MenuItem items[]{
            { 0, 1, 47, "GRAPHICS", "blackout-graphics/msaa", blackout::ControlKind::Value, Sampling::Control::Samples, Sampling::ValuesService },
            { 0, 1, 48, "GRAPHICS", "blackout-graphics/smaa", blackout::ControlKind::Value, 0, SMAA::ValuesService },
            { 0, 1, 49, "GRAPHICS", "blackout-graphics/anisotropic_filtering", blackout::ControlKind::Value, Sampling::Control::Filtering, Sampling::ValuesService },
            { 0, 1, 50, "GRAPHICS", "blackout-graphics/draw_distance", blackout::ControlKind::Value, 0, Visibility::ValuesService },
            { 0, 1, 51, "GRAPHICS", "blackout-graphics/reload_blur", blackout::ControlKind::Value, 0, ReloadBlur::ValuesService },
        };

        static constexpr blackout::SharedOptions category{ "graphics", "GRAPHICS", 1, items, std::size(items) };
        return category.publish(api, "blackout-graphics") && Visibility::publish(api) && ReloadBlur::publish(api) && SMAA::publish(api) && Sampling::publish(api);
    }
}
