#pragma once
#include <atomic>
#include <blackout/ModAPI.hpp>

namespace graphics
{
    class Visibility
    {
    public:
        static constexpr char ValuesService[] = "graphics.visibility.settings.1";
        static bool publish(const blackout::ModAPI& api);

    private:
        static bool particleFade(X86Context& cpu);
        static bool groundCover(X86Context& cpu);
        static bool drawLists(X86Context& cpu);
        static std::atomic<unsigned> s_Reach;
    };
}
