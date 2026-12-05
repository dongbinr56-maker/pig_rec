#include <windows.h>
#include "main.h"
#include "app.h"
#include "ui.h"

// 진입점: 설정 로드 → 메인 윈도우 생성 → 메시지 루프
int WINAPI WinMain(HINSTANCE hInstance, HINSTANCE hPrevInstance,
                   LPSTR lpCmdLine, int nCmdShow) {
    UNREFERENCED_PARAMETER(hPrevInstance);
    UNREFERENCED_PARAMETER(lpCmdLine);

    // 설정 로드 (없으면 기본값 사용)
    load_config("config.ini");

    // 메인 윈도우 생성 및 실행
    MainWindow window(hInstance, nCmdShow, g_config);
    return window.run();
}