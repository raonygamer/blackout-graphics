#include "Sampling.hpp"
#include <algorithm>
#include <array>
#include <blackout/Preferences.hpp>
#include <blackout/ServiceRef.hpp>
#include <cstdio>
#include <span>

namespace graphics
{
    namespace
    {
        constexpr std::array s_SampleCounts{ 0u, 2u, 4u, 8u };
        constexpr std::array s_FilterLevels{ 0u, 2u, 4u, 8u, 16u };
        constexpr blackout::Preference s_Defaults[]{
            { "msaa", blackout::PreferenceType::Integer, 0 },
            { "anisotropic_filtering", blackout::PreferenceType::Integer, 0 }
        };
        unsigned choose(std::span<const unsigned> choices, std::int64_t value, int step)
        {
            const auto clamped = static_cast<int>(std::clamp<std::int64_t>(value, choices.front(), choices.back()));
            auto i = std::ranges::min_element(choices, {}, [clamped](unsigned v)
            {
                return std::abs(static_cast<int>(v) - clamped);
            }) - choices.begin();
            const auto count = static_cast<int>(choices.size());
            return choices[(i + count + step % count) % count];
        }
    }
    const blackout::ModAPI* Sampling::s_API{};
    std::atomic<unsigned> Sampling::s_Samples{}, Sampling::s_Filtering{};

    std::uint32_t Sampling::anisotropy(const blackout::TextureSampling& stage, std::uint32_t original)
    {
        const auto level = s_Filtering.load(std::memory_order_relaxed);
        return level && stage.LinearMinification && stage.UsesMipmaps && stage.MipLevels > 1 && !stage.Comparison ? level : original;
    }

    void Sampling::value(int control, int step, char* text, std::size_t size)
    {
        if (control < 0 || control >= int(std::size(s_Defaults)))
            return;
        const bool samples = control == static_cast<int>(Control::Samples);
        auto& storage = samples ? s_Samples : s_Filtering;
        auto level = storage.load(std::memory_order_relaxed);
        if (step)
        {
            level = choose(samples ? std::span<const unsigned>(s_SampleCounts) : std::span<const unsigned>(s_FilterLevels), level, step);
            auto pref = s_Defaults[control];
            pref.Value = level;
            blackout::ServiceRef<blackout::Preferences> prefs(*s_API, blackout::PreferencesService);
            if (prefs)
                prefs->write(pref);
            storage.store(level, std::memory_order_relaxed);
        }
        if (level)
            std::snprintf(text, size, "%ux", level);
        else
            std::snprintf(text, size, "%s", samples ? "OFF" : "GAME DEFAULT");
    }

    void Sampling::reset()
    {
        s_Samples = s_Filtering = 0;
        blackout::ServiceRef<blackout::Preferences> prefs(*s_API, blackout::PreferencesService);
        if (prefs)
            prefs->write(s_Defaults);
    }

    bool Sampling::publish(const blackout::ModAPI& api)
    {
        blackout::ServiceRef<blackout::Preferences> prefs(api, blackout::PreferencesService);
        if (!prefs)
            return false;
        s_API = &api;
        auto values = std::to_array(s_Defaults);
        prefs->read(values);
        s_Samples = choose(s_SampleCounts, values[0].Value, 0);
        s_Filtering = choose(s_FilterLevels, values[1].Value, 0);
        static constexpr blackout::RasterSampling s_Policy{ []
        {
            return s_Samples.load(std::memory_order_relaxed);
        }, anisotropy };
        static constexpr blackout::SettingValues s_Controls{ value, reset };
        return api.publishService(blackout::RasterSamplingService, &s_Policy) && api.publishService(ValuesService, &s_Controls);
    }
}
