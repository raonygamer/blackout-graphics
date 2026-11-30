#pragma once
#include <blackout/ModAPI.hpp>

namespace graphics {
class FSR {
public:
    static bool publish(const blackout::ModAPI& api, const char* directory);
};
}
