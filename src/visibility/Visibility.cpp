#include "Visibility.hpp"
#include "VisibilityLayouts.hpp"
#include "cpu/x86_context.h"
#include <algorithm>
#include <array>
#include <blackout/GAllocator.hpp>
#include <blackout/GuestProbe.hpp>
#include <blackout/Preferences.hpp>
#include <blackout/ServiceRef.hpp>
#include <blackout/SettingValues.hpp>
#include <cstdio>

namespace graphics
{
    namespace
    {
        constexpr std::array s_Distances{ 1u, 2u, 4u, 8u, 12u, 16u };
        const blackout::ModAPI* s_API{};
        void persist(unsigned value)
        {
            if (blackout::ServiceRef<blackout::Preferences> prefs(*s_API, blackout::PreferencesService); prefs)
                prefs->write({ "draw_distance", blackout::PreferenceType::Integer, value });
        }
    }
    std::atomic<unsigned> Visibility::s_Reach{ 1 };

    bool Visibility::particleFade(X86Context& cpu)
    {
        if (s_Reach <= 1)
            return true;
        blackout::GPointer<const Particle> particle(cpu.edi);
        blackout::GPointer<const Camera> camera(cpu.edx);
        const auto cut = std::min(particle->FarCut * cpu.xmm[1].f[0], camera->FarCut);
        if (cut > 0)
            cpu.xmm[3].f[0] *= cpu.xmm[2].f[0] / cut;
        return true;
    }
    bool Visibility::groundCover(X86Context& cpu)
    {
        if (cpu.eax < std::extent_v<decltype(GroundCover::Patches)> || s_Reach <= 1)
            return true;
        auto& patches = blackout::GPointer<GroundCover>(cpu.ebx)->Patches;
        auto last = std::ranges::max_element(patches, {}, &GroundPatch::Distance);
        if (cpu.xmm[2].f[0] < last->Distance)
        {
            last->ID = blackout::GPointer<const PatchFrame>(cpu.ebp)->ID;
            last->Distance = cpu.xmm[2].f[0];
            last->Scale = cpu.xmm[1].f[0];
            last->Detail = static_cast<std::uint8_t>(cpu.ecx);
            last->Alternate = cpu.edx == 2;
        }
        return true;
    }
    bool Visibility::drawLists(X86Context&)
    {
        if (s_Reach <= 1)
            return true;
        auto display = *Display::Current;
        if (!display)
            return true;
        constexpr std::array<unsigned, 4> capacity{ 4096, 0, 2048, 512 };
        // Draw storage is retained by the guest across scene resets. The restart-only
        // module reuses one allocation for the lifetime of the loaded image.
        static blackout::GPointer<std::byte> s_Storage;
        if (!s_Storage)
            s_Storage = blackout::GAllocator::allocate<std::byte>((4096 + 2048 + 512) * (sizeof(DrawRecord) + sizeof(SortRecord)));
        if (!s_Storage)
            return true;
        auto cursor = s_Storage;
        for (std::size_t i = 0; i < capacity.size(); ++i)
        {
            if (!capacity[i])
                continue;
            auto& list = display->Lists[i];
            list.Entries = blackout::GPointer<DrawRecord>(cursor.address());
            cursor += capacity[i] * sizeof(DrawRecord);
            if (list.Order)
                list.Order = blackout::GPointer<SortRecord>(cursor.address());
            cursor += capacity[i] * sizeof(SortRecord);
            list.Capacity = capacity[i];
        }
        return true;
    }
    bool Visibility::publish(const blackout::ModAPI& api)
    {
        if (!blackout::bindGuestMemory(api))
            return false;
        blackout::ServiceRef<blackout::Preferences> prefs(api, blackout::PreferencesService);
        if (!prefs)
            return false;
        s_API = &api;
        blackout::Preference saved[]{ { "draw_distance", blackout::PreferenceType::Integer, 1 } };
        prefs->read(saved);
        auto distance = static_cast<int>(std::clamp<std::int64_t>(saved[0].Value, 1, 16));
        s_Reach = *std::ranges::min_element(s_Distances, {}, [distance](int v)
        {
            return std::abs(v - distance);
        });
        struct Site
        {
            const char* Name;
            blackout::GuestProbe Probe;
        };
        static constexpr Site s_Sites[]{
            { "DistanceShorter", { [](X86Context& cpu)
        {
            cpu.xmm[0].f[0] /= s_Reach.load();
            return true;
        } } },
            { "DistanceShorterSquared", { [](X86Context& cpu)
        {
            auto r = s_Reach.load();
            cpu.xmm[0].f[0] /= r * r;
            return true;
        } } },
            { "LimitLonger", { [](X86Context& cpu)
        {
            cpu.xmm[0].f[0] *= s_Reach.load();
            return true;
        } } },
            { "CharacterDetail", { [](X86Context& cpu)
        {
            cpu.xmm[1].f[0] /= s_Reach.load();
            return true;
        } } },
            { "PropLimit", { [](X86Context& cpu)
        {
            auto r = s_Reach.load();
            cpu.xmm[2].f[0] *= r * r;
            return true;
        } } },
            { "ParticleFade", { particleFade } },
            { "GroundCoverFull", { groundCover } },
            { "DrawListRoom", { drawLists } }
        };
        for (const auto& site : s_Sites)
            if (!site.Probe.publish(api, site.Name))
                return false;
        static constexpr blackout::SettingValues s_Values{ [](int, int step, char* text, std::size_t size)
        {
            auto reach = s_Reach.load();
            if (step)
            {
                const auto index = std::ranges::find(s_Distances, reach) - s_Distances.begin();
                const auto count = int(s_Distances.size());
                s_Reach = reach = s_Distances[(index + count + step % count) % count];
                persist(reach);
            }
            if (reach == 1)
                std::snprintf(text, size, "GAME DEFAULT");
            else
                std::snprintf(text, size, "%ux", reach);
        }, []
        {
            s_Reach = 1;
            persist(1);
        } };
        return api.publishService(ValuesService, &s_Values);
    }
}
