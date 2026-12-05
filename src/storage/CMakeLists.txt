# 저장소 모듈: 디렉토리 생성/선택, 디스크 용량 모니터링, 95% 자동 종료
add_library(pigrec_storage STATIC
    storage_monitor.cpp storage_monitor.h
    path_manager.cpp path_manager.h
)

target_include_directories(pigrec_storage PUBLIC ${CMAKE_CURRENT_SOURCE_DIR} ../../include)
target_link_libraries(pigrec_storage PRIVATE)