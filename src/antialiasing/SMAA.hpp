#pragma once
#include <blackout/ModAPI.hpp>
namespace graphics
{
    class SMAA
    {
    public:
        static constexpr char ValuesService[] = "graphics.smaa.settings.1";
        static bool publish(const blackout::ModAPI& api);
    };
}
