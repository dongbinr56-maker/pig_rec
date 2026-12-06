# 인수인계: Win32 화면 모듈이며 카메라/녹화 라이브러리를 상위 실행 파일로 연결한다.
# 작업 스레드 상태와 UI 메시지 처리의 실제 수명 관리는 ui.cpp에 있다. 이 파일은 링크 구성만 담당한다.
add_library(pigrec_ui STATIC ../ui.cpp ../ui.h)
target_include_directories(pigrec_ui PRIVATE ../../include)
target_link_libraries(pigrec_ui PUBLIC pigrec_camera pigrec_recorder pigrec_ui_support PRIVATE user32 gdi32 comdlg32 comctl32)
