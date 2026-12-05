# UI 모듈: 메인 윈도우, 다이얼로그(팝업), 프리뷰 영역 (Win32 API)
add_library(pigrec_ui STATIC ../ui.cpp ../ui.h)
target_include_directories(pigrec_ui PRIVATE ../../include)
target_link_libraries(pigrec_ui PUBLIC pigrec_camera pigrec_recorder PRIVATE user32 gdi32 comdlg32 comctl32)