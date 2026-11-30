#include "Features.hpp"
#include <blackout/ModAPI.hpp>
#include "mods/services/Providers.hpp"
#include "d3d/texture_pack_map.h"
#include <filesystem>
#include <fstream>
namespace {
gpu::HdTextureMap s_Map;
const mods::TextureProvider s_Provider{[](const uint8_t* data, size_t size, uint32_t w, uint32_t h, uint32_t format) {
    return s_Map.Find(data, size, w, h, format);
}};
}
bool RegisterHDTextures(const blackout::ModAPI* api, const char* directory) {
    auto root = std::filesystem::u8path(directory).parent_path().parent_path();
    std::ifstream map(root / "textures/replacement/black-hd-reimagined.map");
    s_Map.Load(map);
    return api->PublishService(api->Owner, "graphics.hdtextures.1", &s_Provider);
}
