// Windows GUI 진입점 선언. src/main.cpp에서 CLI 작업과 일반 창 실행을 분기한다.
#ifndef PIGREC_MAIN_H
#define PIGREC_MAIN_H

#include <windows.h>

int WINAPI WinMain(HINSTANCE hInstance, HINSTANCE hPrevInstance,
                   LPSTR lpCmdLine, int nCmdShow);

#endif // PIGREC_MAIN_H
