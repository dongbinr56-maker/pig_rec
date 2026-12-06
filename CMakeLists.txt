# 인수인계: 설치기는 SDK를 준비한 후 이 빌드 정의를 호출한다. CMake 자체가 네트워크로 의존성을 설치하지 않는다.
# Windows 11 x64 / MSVC C++17이 기본 경로이며 VS 2022 생성기를 위해 CMake 3.21 이상을 사용한다.
# BUILD_TESTING은 개발 검증용이다. 꺼진 일반 설치에는 Python 검사 도구가 필요하지 않다.
cmake_minimum_required(VERSION 3.21)
project(PigRec VERSION 1.0.0 LANGUAGES CXX)
if(NOT WIN32)
    message(FATAL_ERROR "Pig Rec requires Windows 11 x64")
endif()
option(BUILD_TESTING "Build camera-free regression tests" OFF)
if(BUILD_TESTING)
    enable_testing()
endif()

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
# OpenCV 버전은 설치기의 고정 아카이브와 일치해야 한다. 시스템에서 우연히 발견한 다른 버전으로 바꾸지 않는다.
find_package(OpenCV 4.12.0 EXACT REQUIRED)

# FFmpeg는 CLI 프로세스로 사용한다. 이 목록은 SDK 링크 라이브러리가 아니라 EXE 옆에 놓을 런타임 파일이다.
set(FFMPEG_ROOT "${CMAKE_SOURCE_DIR}/build/_deps/ffmpeg-9.1/ffmpeg-9.1-full_build-shared" CACHE PATH "Pinned FFmpeg 9.1 distribution")
set(PIGREC_FFMPEG_RUNTIME)
foreach(_ffmpeg_file ffmpeg.exe ffprobe.exe avcodec-63.dll avdevice-63.dll avfilter-12.dll avformat-63.dll avutil-61.dll swresample-7.dll swscale-10.dll)
    if(NOT EXISTS "${FFMPEG_ROOT}/bin/${_ffmpeg_file}")
        message(FATAL_ERROR "Missing pinned FFmpeg runtime: ${_ffmpeg_file}. Run install.cmd first.")
    endif()
    list(APPEND PIGREC_FFMPEG_RUNTIME "${FFMPEG_ROOT}/bin/${_ffmpeg_file}")
endforeach()

# 모듈별 소스 포함
add_library(pigrec_ui_support STATIC src/control_help.cpp src/control_help.h src/power_status.cpp src/power_status.h)
target_include_directories(pigrec_ui_support PUBLIC src)
# camera → recorder → ui 의존 관계로 조립한다.
add_subdirectory(src/camera)
add_subdirectory(src/recorder)
add_subdirectory(src/ui)

# 실행 파일
# GUI 서브시스템 EXE지만 --self-test/--archive/--restore 경로도 제공한다. 실제 CLI 분기는 src/main.cpp에 있다.
add_executable(PigRec WIN32
    src/main.cpp
    src/app.cpp include/app.h
    src/self_test.cpp src/self_test.h
)

target_link_libraries(PigRec PRIVATE pigrec_ui)

target_include_directories(PigRec PRIVATE include src)
add_custom_command(TARGET PigRec POST_BUILD COMMAND ${CMAKE_COMMAND} -E
    copy_if_different ${PIGREC_FFMPEG_RUNTIME} "$<TARGET_FILE_DIR:PigRec>" VERBATIM)
# Ship the SDK's DLL and its dynamic video backend beside the executable.
if(TARGET opencv_world)
    get_target_property(_release opencv_world IMPORTED_LOCATION_RELEASE)
    get_filename_component(_bin "${_release}" DIRECTORY)
    file(GLOB _videoio "${_bin}/opencv_videoio_ffmpeg*_64.dll")
    add_custom_command(TARGET PigRec POST_BUILD COMMAND ${CMAKE_COMMAND} -E
        copy_if_different "$<TARGET_FILE:opencv_world>" ${_videoio} "$<TARGET_FILE_DIR:PigRec>" VERBATIM)
endif()

if(BUILD_TESTING)
    # VS가 제공하는 CMake/CTest가 x86일 수 있다. 테스트에서는 Windows 리디렉션을 피한 64비트 PowerShell을 선택한다.
    set(PIGREC_POWERSHELL "$ENV{SystemRoot}/System32/WindowsPowerShell/v1.0/powershell.exe")
    if(EXISTS "$ENV{SystemRoot}/Sysnative/WindowsPowerShell/v1.0/powershell.exe")
        set(PIGREC_POWERSHELL "$ENV{SystemRoot}/Sysnative/WindowsPowerShell/v1.0/powershell.exe")
    endif()
    add_executable(preview_timing_test tests/preview_timing.cpp)
    target_include_directories(preview_timing_test PRIVATE src)
    add_test(NAME preview_timing COMMAND preview_timing_test)
    add_executable(config_roundtrip_test tests/config_roundtrip.cpp src/app.cpp)
    target_include_directories(config_roundtrip_test PRIVATE include)
    add_test(NAME config_roundtrip COMMAND config_roundtrip_test)
    find_package(Python3 REQUIRED COMPONENTS Interpreter)
    add_executable(preflight_diagnostics_test tests/preflight_diagnostics.cpp)
    target_include_directories(preflight_diagnostics_test PRIVATE src)
    add_test(NAME preflight_diagnostics COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/preflight_diagnostics.py" "$<TARGET_FILE:preflight_diagnostics_test>")
    set_tests_properties(preflight_diagnostics PROPERTIES TIMEOUT 30)
    # 실제 장비 없이 합성 프레임의 복원·변조 검출 계약을 확인한다. 운영 장비의 24시간 수집 검증을 대신하지 않는다.
    add_executable(restore_session_test tests/restore_session.cpp)
    target_link_libraries(restore_session_test PRIVATE pigrec_recorder)
    add_dependencies(restore_session_test PigRec)
    add_test(NAME restore_session COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/restore_session.py" "$<TARGET_FILE:restore_session_test>" "$<TARGET_FILE_DIR:PigRec>/ffmpeg.exe")
    set_tests_properties(restore_session PROPERTIES TIMEOUT 90)
    add_executable(ui_workflow_test tests/ui_workflow.cpp src/ui.cpp src/app.cpp)
    target_include_directories(ui_workflow_test PRIVATE include src)
    target_link_libraries(ui_workflow_test PRIVATE pigrec_recorder pigrec_ui_support)
    add_dependencies(ui_workflow_test PigRec)
    add_test(NAME ui_workflow COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/ui_workflow.py" "$<TARGET_FILE:ui_workflow_test>")
    set_tests_properties(ui_workflow PROPERTIES TIMEOUT 210)
    add_executable(power_status_test tests/power_status.cpp)
    target_link_libraries(power_status_test PRIVATE pigrec_ui_support)
    add_test(NAME power_status COMMAND power_status_test)
    add_executable(control_help_test tests/control_help.cpp)
    target_link_libraries(control_help_test PRIVATE pigrec_ui_support)
    add_test(NAME control_help COMMAND control_help_test "${CMAKE_CURRENT_SOURCE_DIR}/src/camera.cpp")
    add_executable(session_summary_test tests/session_summary.cpp)
    target_link_libraries(session_summary_test PRIVATE pigrec_recorder)
    add_dependencies(session_summary_test PigRec)
    add_test(NAME session_summary COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/session_summary.py" "$<TARGET_FILE:session_summary_test>" "$<TARGET_FILE_DIR:PigRec>/ffmpeg.exe")
    set_tests_properties(session_summary PROPERTIES TIMEOUT 60)
    add_executable(realtime_h264_test tests/realtime_h264.cpp)
    target_link_libraries(realtime_h264_test PRIVATE pigrec_recorder)
    add_dependencies(realtime_h264_test PigRec)
    add_test(NAME realtime_h264 COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/realtime_h264.py" "$<TARGET_FILE:realtime_h264_test>" "$<TARGET_FILE_DIR:PigRec>/ffmpeg.exe")
    set_tests_properties(realtime_h264 PROPERTIES TIMEOUT 180)
    add_executable(direct_recording_test tests/direct_recording.cpp)
    target_link_libraries(direct_recording_test PRIVATE pigrec_recorder)
    add_dependencies(direct_recording_test PigRec)
    add_test(NAME direct_recording COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/direct_recording.py" "$<TARGET_FILE:direct_recording_test>" "$<TARGET_FILE_DIR:PigRec>/ffmpeg.exe")
    set_tests_properties(direct_recording PROPERTIES TIMEOUT 180)
    add_executable(direct_recording_compat_test tests/direct_recording_compat.cpp)
    target_link_libraries(direct_recording_compat_test PRIVATE pigrec_recorder)
    add_dependencies(direct_recording_compat_test PigRec)
    add_test(NAME direct_recording_compat COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/direct_recording_compat.py" "$<TARGET_FILE:direct_recording_compat_test>" "$<TARGET_FILE_DIR:PigRec>/ffmpeg.exe")
    set_tests_properties(direct_recording_compat PROPERTIES TIMEOUT 120)
    add_test(NAME h264_hourly_integration COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/h264_hourly_integration.py" "$<TARGET_FILE:PigRec>"
        "$<TARGET_FILE:hourly_recording_test>" "$<TARGET_FILE_DIR:PigRec>/ffprobe.exe")
    set_tests_properties(h264_hourly_integration PROPERTIES TIMEOUT 150)
    add_test(NAME recorder_options COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/recorder_options.py" "$<TARGET_FILE:recorder_options_test>")
    set_tests_properties(recorder_options PROPERTIES TIMEOUT 60)
    # 아래 PowerShell 검사는 파서/배포/설치 경계를 검사한다. 실제 누락 시스템 패키지 설치는 fixture로 분리해 호스트를 바꾸지 않는다.
    add_test(NAME setup_parse COMMAND "${PIGREC_POWERSHELL}" -NoProfile -ExecutionPolicy Bypass -File
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/setup-parse.ps1")
    add_test(NAME online_delivery COMMAND "${PIGREC_POWERSHELL}" -NoProfile -ExecutionPolicy Bypass -File
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/online-delivery.ps1")
    set_tests_properties(online_delivery PROPERTIES TIMEOUT 60)
    add_test(NAME setup_environment COMMAND "${PIGREC_POWERSHELL}" -NoProfile -ExecutionPolicy Bypass -File
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/setup-environment.ps1" -SelfTestExecutable "$<TARGET_FILE:PigRec>")
    add_test(NAME bootstrap_environment COMMAND "${PIGREC_POWERSHELL}" -NoProfile -ExecutionPolicy Bypass -File
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/bootstrap-environment.ps1")
endif()
