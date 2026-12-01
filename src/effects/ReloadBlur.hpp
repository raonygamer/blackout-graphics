#pragma once
#include <blackout/ModAPI.hpp>
namespace graphics
{
    class ReloadBlur
    {
    public:
        static constexpr char ValuesService[] = "graphics.reload.settings.1";
        static bool publish(const blackout::ModAPI& api);
    };
}
