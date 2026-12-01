#pragma once
#include <blackout/GPointer.hpp>
#include <blackout/Padding.hpp>

namespace graphics
{
    struct Particle
    {
        blackout::Padding<0xC4> BeforeFarCut;
        float FarCut;
    };
    struct Camera
    {
        blackout::Padding<0x88> BeforeFarCut;
        float FarCut;
    };
    struct GroundPatch
    {
        std::uint32_t ID;
        float Distance, Scale;
        std::uint8_t Detail, Alternate;
        blackout::Padding<2> Tail;
    };
    struct GroundCover
    {
        blackout::Padding<0x28> BeforePatches;
        GroundPatch Patches[63];
    };
    struct PatchFrame
    {
        blackout::Padding<8> BeforeID;
        std::uint32_t ID;
    };
    struct DrawRecord
    {
        blackout::Padding<20> Data;
    };
    struct SortRecord
    {
        blackout::Padding<8> Data;
    };
    struct DrawList
    {
        blackout::GPointer<DrawRecord> Entries;
        blackout::GPointer<SortRecord> Order;
        std::uint32_t Count, Capacity;
        blackout::Padding<8> Tail;
    };
    struct Display
    {
        static constexpr blackout::GPointer<blackout::GPointer<Display>> Current{ 0x2D67F4 };
        blackout::Padding<0xCA6C> BeforeLists;
        DrawList Lists[4];
    };
    static_assert(sizeof(GroundPatch) == 16 && offsetof(GroundCover, Patches) == 0x28);
    static_assert(sizeof(DrawList) == 0x18 && offsetof(Display, Lists) == 0xCA6C);
}
