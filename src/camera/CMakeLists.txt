# 카메라 모듈: 장치 열거, 선택, 해상도·프레임 목록, 프리뷰
add_library(pigrec_camera STATIC ../camera.cpp ../camera.h ../options.h)
target_include_directories(pigrec_camera PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/..)
target_include_directories(pigrec_camera SYSTEM PUBLIC ${OpenCV_INCLUDE_DIRS})
target_link_libraries(pigrec_camera PUBLIC ${OpenCV_LIBS})

if(BUILD_TESTING)
    add_executable(camera_options_test ../../tests/camera_options.cpp)
    target_link_libraries(camera_options_test PRIVATE pigrec_camera)
    if(TARGET opencv_world)
        add_custom_command(TARGET camera_options_test POST_BUILD COMMAND ${CMAKE_COMMAND} -E
            copy_if_different "$<TARGET_FILE:opencv_world>" "$<TARGET_FILE_DIR:camera_options_test>" VERBATIM)
    endif()
endif()