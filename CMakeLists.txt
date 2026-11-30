blackout_add_package(blackout-graphics
    src/Mod.cpp
    src/graphics/Raster.cpp
    src/hdtextures/HDTextures.cpp
)
if(BLACK_ENABLE_DXR)
    find_program(BLACK_DXC NAMES dxc REQUIRED)
    foreach(entry ConvertVertices TraceEffects TraceVolume CompositeEffects ResolveVolume)
        set(header "${CMAKE_CURRENT_BINARY_DIR}/dxr/${entry}.h")
        add_custom_command(OUTPUT "${header}"
            COMMAND ${CMAKE_COMMAND} -E make_directory "${CMAKE_CURRENT_BINARY_DIR}/dxr"
            COMMAND "${BLACK_DXC}" -T cs_6_5 -E ${entry} -HV 2021 -O3
                -Fh "${header}" -Vn kDxr${entry} "${CMAKE_CURRENT_SOURCE_DIR}/src/raytracing/RayTracing.hlsl"
            DEPENDS src/raytracing/RayTracing.hlsl VERBATIM)
        target_sources(blackout-graphics-module PRIVATE "${header}")
    endforeach()
    target_sources(blackout-graphics-module PRIVATE src/raytracing/RayTracing.cpp src/raytracing/DXRRenderer.cpp src/raytracing/DXRResources.cpp)
    target_include_directories(blackout-graphics-module PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/dxr")
    target_compile_definitions(blackout-graphics-module PRIVATE BLACK_ENABLE_DXR=1)
    target_link_libraries(blackout-graphics-module PRIVATE d3d12 dxguid)
endif()
if(BLACK_ENABLE_FSR)
    target_sources(blackout-graphics-module PRIVATE src/fsr/FSR.cpp src/fsr/FSRUpscaler.cpp)
    target_compile_definitions(blackout-graphics-module PRIVATE BLACK_ENABLE_FSR=1 _WINDOWS NOMINMAX)
    target_include_directories(blackout-graphics-module PRIVATE "${BLACK_FSR_SDK}/Kits/FidelityFX/api/include"
        "${BLACK_FSR_SDK}/Kits/FidelityFX/upscalers/include")
    target_link_libraries(blackout-graphics-module PRIVATE d3d12 d3dcompiler dxguid)
endif()
