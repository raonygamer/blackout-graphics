#include "ReloadBlur.hpp"
#include <atomic>
#include <blackout/GuestProbe.hpp>
#include <blackout/Preferences.hpp>
#include <blackout/ServiceRef.hpp>
#include <blackout/SettingValues.hpp>
#include <cstdio>

namespace graphics
{
    namespace
    {
        std::atomic<bool> s_Enabled{ true };
        const blackout::ModAPI* s_API{};
        void store(bool enabled)
        {
            if (blackout::ServiceRef<blackout::Preferences> prefs(*s_API, blackout::PreferencesService); prefs)
                prefs->write({ "reload_blur", blackout::PreferenceType::Boolean, enabled });
            s_Enabled = enabled;
        }
    }
    bool ReloadBlur::publish(const blackout::ModAPI& api)
    {
        blackout::ServiceRef<blackout::Preferences> prefs(api, blackout::PreferencesService);
        if (!prefs)
            return false;
        s_API = &api;
        blackout::Preference value[]{ { "reload_blur", blackout::PreferenceType::Boolean, 1 } };
        prefs->read(value);
        s_Enabled = value[0].Value != 0;
        static constexpr blackout::GuestProbe s_Hook{ [](X86Context&)
        {
            return s_Enabled.load(std::memory_order_relaxed);
        } };
        static constexpr blackout::SettingValues s_Values{ [](int, int step, char* text, std::size_t size)
        {
            if (step)
                store(!s_Enabled);
            std::snprintf(text, size, "%s", s_Enabled ? "ON" : "OFF");
        }, []
        {
            store(true);
        } };
        return s_Hook.publish(api, "ReloadBlur") && api.publishService(ValuesService, &s_Values);
    }
}
