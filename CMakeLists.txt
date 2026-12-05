cmake_minimum_required(VERSION 3.16)
project(PigRec VERSION 1.0.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)
endif()

# Windows 데스크톱 애플리케이션 (콘솔 창 숨김)
if(MSVC)
    add_compile_options(/W4 /WX /permissive- /utf-8)
    add_compile_definitions(UNICODE _UNICODE NOMINMAX)
endif()

# 외부 라이브러리 탐지
find_package(OpenCV REQUIRED)

# 모듈별 소스 포함
add_subdirectory(src/camera)
add_subdirectory(src/recorder)
add_subdirectory(src/ui)
# storage and nas currently have no source files.

# 실행 파일
add_executable(PigRec WIN32
    src/main.cpp
    src/app.cpp include/app.h
)

target_link_libraries(PigRec PRIVATE pigrec_ui)

target_include_directories(PigRec PRIVATE include src)

# Ship the SDK's DLL and its dynamic video backend beside the executable.
if(TARGET opencv_world)
    get_target_property(_release opencv_world IMPORTED_LOCATION_RELEASE)
    get_filename_component(_bin "${_release}" DIRECTORY)
    file(GLOB _videoio "${_bin}/opencv_videoio_ffmpeg*_64.dll")
    add_custom_command(TARGET PigRec POST_BUILD COMMAND ${CMAKE_COMMAND} -E
        copy_if_different "$<TARGET_FILE:opencv_world>" ${_videoio} "$<TARGET_FILE_DIR:PigRec>" VERBATIM)
endif()

option(BUILD_TESTING "Build camera-free regression tests" OFF)
if(BUILD_TESTING)
    enable_testing()
    add_executable(config_roundtrip_test tests/config_roundtrip.cpp src/app.cpp)
    target_include_directories(config_roundtrip_test PRIVATE include)
    add_test(NAME config_roundtrip COMMAND config_roundtrip_test)
    add_executable(preview_render_test tests/preview_render.cpp src/ui.cpp src/app.cpp)
    target_include_directories(preview_render_test PRIVATE include src)
    target_link_libraries(preview_render_test PRIVATE pigrec_recorder)
    add_dependencies(preview_render_test PigRec) # OpenCV runtime deployed next to both executables
    add_test(NAME preview_render COMMAND preview_render_test)
    set_tests_properties(preview_render PROPERTIES TIMEOUT 15)
    find_package(Python3 REQUIRED COMPONENTS Interpreter)
    add_test(NAME recording_ui_json COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/check_recording.py" "$<TARGET_FILE:preview_render_test>")
    set_tests_properties(recording_ui_json PROPERTIES TIMEOUT 35)
endif()