# 인수인계: 원본 세션 기록, 타임스탬프 컨테이너, 점검, 무손실 변환과 복원을 묶는 모듈이다.
# bcrypt는 해시 검증에 사용한다. FFmpeg는 별도 프로세스이므로 libavcodec 등을 직접 링크하지 않는다.
# 현재 H.264 직접 저장과 과거 MP4/무손실 세션 호환 경로를 함께 포함한다.
add_library(pigrec_recorder STATIC ../recorder.cpp ../recorder.h ../mjpeg_mkv.cpp ../mjpeg_mkv.h ../recovery.cpp
    ../json_record.h ../lossless_archive.cpp ../lossless_archive.h
    ../h264_archive.cpp ../h264_archive.h ../archive_dispatch.cpp ../archive_dispatch.h
    ../session_summary.cpp ../session_summary.h
    ../realtime_h264.cpp ../realtime_h264.h ../direct_verify.cpp ../direct_verify.h
    ../ffmpeg_process.cpp ../ffmpeg_process.h ../restore.cpp ../restore.h)
target_include_directories(pigrec_recorder PUBLIC .. ../../include)
target_include_directories(pigrec_recorder SYSTEM PUBLIC ${OpenCV_INCLUDE_DIRS})
target_link_libraries(pigrec_recorder PUBLIC ${OpenCV_LIBS} bcrypt)

# 합성 입력으로 기록 옵션·중단 내성·무손실 복원 계약을 나눠 검사한다. Python은 결과 파일을 독립적으로 점검한다.
if(BUILD_TESTING)
    add_executable(recorder_options_test ../../tests/recorder_options.cpp)
    target_link_libraries(recorder_options_test PRIVATE pigrec_recorder)
    add_executable(recorder_resilience_test ../../tests/recorder_resilience.cpp)
    target_link_libraries(recorder_resilience_test PRIVATE pigrec_recorder)
    add_executable(lossless_archive_test ../../tests/lossless_archive.cpp)
    target_link_libraries(lossless_archive_test PRIVATE pigrec_recorder)
    add_executable(hourly_recording_test ../../tests/hourly_recording.cpp)
    target_link_libraries(hourly_recording_test PRIVATE pigrec_recorder)
    add_executable(h264_archive_test ../../tests/h264_archive.cpp)
    target_link_libraries(h264_archive_test PRIVATE pigrec_recorder)
    find_package(Python3 REQUIRED COMPONENTS Interpreter)
    add_test(NAME recorder_resilience COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/../../tests/recorder_resilience.py" "$<TARGET_FILE:recorder_resilience_test>")
    set_tests_properties(recorder_resilience PROPERTIES TIMEOUT 90)
    add_test(NAME hourly_recording COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/../../tests/hourly_recording.py" "$<TARGET_FILE:hourly_recording_test>")
    set_tests_properties(hourly_recording PROPERTIES TIMEOUT 90)
    if(EXISTS "${FFMPEG_ROOT}/bin/ffmpeg.exe")
        add_test(NAME lossless_archive COMMAND "${Python3_EXECUTABLE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/../../tests/lossless_archive.py" "$<TARGET_FILE:lossless_archive_test>"
            "${FFMPEG_ROOT}/bin/ffmpeg.exe")
        set_tests_properties(lossless_archive PROPERTIES TIMEOUT 150)
        add_test(NAME h264_archive COMMAND "${Python3_EXECUTABLE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/../../tests/h264_archive.py" "$<TARGET_FILE:h264_archive_test>"
            "${FFMPEG_ROOT}/bin/ffmpeg.exe")
        set_tests_properties(h264_archive PROPERTIES TIMEOUT 240)
    endif()
    # 각 테스트 EXE도 OpenCV 런타임을 로드해야 한다. 개발 PC의 PATH에 의존하지 않도록 결과 폴더에 복사한다.
    if(TARGET opencv_world)
        get_target_property(_recorder_runtime opencv_world IMPORTED_LOCATION_RELEASE)
        get_filename_component(_recorder_bin "${_recorder_runtime}" DIRECTORY)
        file(GLOB _recorder_videoio "${_recorder_bin}/opencv_videoio_ffmpeg*_64.dll")
        add_custom_command(TARGET recorder_options_test POST_BUILD COMMAND ${CMAKE_COMMAND} -E
            copy_if_different "$<TARGET_FILE:opencv_world>" ${_recorder_videoio} "$<TARGET_FILE_DIR:recorder_options_test>" VERBATIM)
        add_custom_command(TARGET recorder_resilience_test POST_BUILD COMMAND ${CMAKE_COMMAND} -E
            copy_if_different "$<TARGET_FILE:opencv_world>" ${_recorder_videoio} "$<TARGET_FILE_DIR:recorder_resilience_test>" VERBATIM)
        add_custom_command(TARGET lossless_archive_test POST_BUILD COMMAND ${CMAKE_COMMAND} -E
            copy_if_different "$<TARGET_FILE:opencv_world>" ${_recorder_videoio} "$<TARGET_FILE_DIR:lossless_archive_test>" VERBATIM)
        foreach(_hourly_test hourly_recording_test h264_archive_test)
            add_custom_command(TARGET ${_hourly_test} POST_BUILD COMMAND ${CMAKE_COMMAND} -E
                copy_if_different "$<TARGET_FILE:opencv_world>" ${_recorder_videoio} "$<TARGET_FILE_DIR:${_hourly_test}>" VERBATIM)
        endforeach()
    endif()
endif()
