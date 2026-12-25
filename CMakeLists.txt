cmake_minimum_required(VERSION 3.15)
project(VisionOfNightreign)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

add_library(VisionOfNightreign SHARED
    src/dllmain.cpp
    src/game_handler.cpp
    src/memory.cpp
    src/overlay.cpp
)

file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/VisionOfNightreign_default.ini"
    "[Settings]
    Opacity=0.68
    UIScale=0.72
    FontScale=0.90
    PosX=40.0
    PosY=141.0
    AlwaysShowStagger=1
    AlwaysShowEffects=0
    ShowNumericalValues=1
    MenuKeyCode=192"
)

add_custom_command(TARGET ${PROJECT_NAME} POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${CMAKE_CURRENT_BINARY_DIR}/VisionOfNightreign_default.ini"
        "$<TARGET_FILE_DIR:${PROJECT_NAME}>/VisionOfNightreign.ini"
    COMMENT "Copying default INI to output directory"
)

target_include_directories(VisionOfNightreign PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${CMAKE_CURRENT_SOURCE_DIR}/src/structs
)

target_link_libraries(VisionOfNightreign PRIVATE
    gdiplus.lib
)

if(MSVC)
    target_compile_options(VisionOfNightreign PRIVATE
        /W4 /MP /permissive- /utf-8
    )

    target_compile_definitions(VisionOfNightreign PRIVATE
        _CRT_SECURE_NO_WARNINGS
        NOMINMAX
        WIN32_LEAN_AND_MEAN
    )
endif()

set_target_properties(VisionOfNightreign PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY_DEBUG   ${CMAKE_BINARY_DIR}/bin/Debug
    RUNTIME_OUTPUT_DIRECTORY_RELEASE ${CMAKE_BINARY_DIR}/bin/Release
)
