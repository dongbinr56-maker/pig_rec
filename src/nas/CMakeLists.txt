# NAS 전송 모듈 (향후 확장, 현재는 EXCLUDE_FROM_ALL 로 빌드되지 않음)
add_library(pigrec_nas STATIC
    nas_uploader.cpp nas_uploader.h
    sync_manager.cpp sync_manager.h
)

target_include_directories(pigrec_nas PUBLIC ${CMAKE_CURRENT_SOURCE_DIR} ../../include)
# target_link_libraries(pigrec_nas PRIVATE ...)  # paramiko/SSH 라이브러리 필요 시 추가