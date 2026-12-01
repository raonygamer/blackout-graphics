blackout_add_package(blackout-graphics
    src/Mod.cpp
    src/effects/ReloadBlur.cpp
    src/visibility/Visibility.cpp
    src/antialiasing/SMAA.cpp
    src/sampling/Sampling.cpp
    src/settings/SettingsMenu.cpp
    FILES assets/translations/menu.json
)
target_include_directories(blackout-graphics-module PRIVATE "${BLACKOUT_PACKAGES_DIR}/blackout-i18n/include" "${BLACKOUT_PACKAGES_DIR}/blackout-ui/include")
