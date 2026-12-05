# 녹화 모듈: 녹화 시작/종료, 비디오 라이터, 세그먼트 관리
add_library(pigrec_recorder STATIC ../recorder.cpp ../recorder.h)
target_include_directories(pigrec_recorder PUBLIC .. ../../include)
target_include_directories(pigrec_recorder SYSTEM PUBLIC ${OpenCV_INCLUDE_DIRS})
target_link_libraries(pigrec_recorder PUBLIC ${OpenCV_LIBS})