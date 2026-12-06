# 인수인계: DirectShow 장치 열거·캡처·수동 제어 구현을 하나의 정적 라이브러리로 묶는다.
# OpenCV는 영상 처리/미리보기에, strmiids/ole 계열은 Windows 카메라 인터페이스에 사용한다.
add_library(pigrec_camera STATIC ../camera.cpp ../camera.h ../options.h)
target_include_directories(pigrec_camera PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/..)
target_include_directories(pigrec_camera SYSTEM PUBLIC ${OpenCV_INCLUDE_DIRS})
target_link_libraries(pigrec_camera PUBLIC ${OpenCV_LIBS} strmiids ole32 oleaut32)

# 장비 없는 회귀 검사에서만 내부 테스트 훅을 켠다. 이 옵션 변경 시 카메라 모듈이 다시 컴파일될 수 있다.
if(BUILD_TESTING)
    target_compile_definitions(pigrec_camera PRIVATE PIGREC_CAMERA_TESTING)
    add_executable(camera_options_test ../../tests/camera_options.cpp)
    target_link_libraries(camera_options_test PRIVATE pigrec_camera)
    add_test(NAME camera_options COMMAND camera_options_test)
    if(TARGET opencv_world)
        add_custom_command(TARGET camera_options_test POST_BUILD COMMAND ${CMAKE_COMMAND} -E
            copy_if_different "$<TARGET_FILE:opencv_world>" "$<TARGET_FILE_DIR:camera_options_test>" VERBATIM)
    endif()
endif()
