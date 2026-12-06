// 실행 진입점: 화면 없는 진단/변환/복원을 먼저 분기하고 일반 실행만 Win32 UI를 연다.
// 실행 파일 옆의 고정 FFmpeg를 사용해야 저장·복원 픽셀 기준이 달라지지 않는다.
#include <windows.h>
#include "main.h"
#include "app.h"
#include "ui.h"
#include <exception>
#include <shellapi.h>
#include "self_test.h"
#include "archive_dispatch.h"
#include "restore.h"
#include "session_summary.h"
#include <atomic>
#include <iostream>

namespace {
// 콘솔 콜백은 취소 의사만 전달한다. 파일 마감과 자식 프로세스 정리는 작업 코드가 맡는다.
std::atomic<bool> cancelled{false};
BOOL WINAPI cancel_operation(DWORD event) {
    if(event==CTRL_C_EVENT||event==CTRL_BREAK_EVENT||event==CTRL_CLOSE_EVENT){cancelled=true;return TRUE;}return FALSE;
}
std::filesystem::path ffmpeg_executable() {
    std::wstring executable(32768,L'\0');const auto count=GetModuleFileNameW(nullptr,executable.data(),static_cast<DWORD>(executable.size()));
    if(!count||count>=executable.size())throw std::runtime_error("Cannot locate executable directory");executable.resize(count);
    return std::filesystem::path(executable).parent_path()/"ffmpeg.exe";
}
}

// CLI 요청을 먼저 처리하고, 일반 실행에서는 설정 로드 후 UI 메시지 루프를 시작한다.
int WINAPI WinMain(HINSTANCE hInstance, HINSTANCE hPrevInstance,
                   LPSTR lpCmdLine, int nCmdShow) {
    UNREFERENCED_PARAMETER(hPrevInstance);
    UNREFERENCED_PARAMETER(lpCmdLine);

    // UTF-16 인자로 한글 경로를 보존한다. 설치 진단은 카메라/설정/메인 창 없이 종료한다.
    int argc=0;auto argv=CommandLineToArgvW(GetCommandLineW(),&argc);
    if(argv&&argc>1&&wcscmp(argv[1],L"--self-test")==0){const int result=argc==3?run_self_test(argv[2]):2;LocalFree(argv);return result;}
    if(argv&&argc>1&&(wcscmp(argv[1],L"--restore")==0||wcscmp(argv[1],L"--archive")==0)){
        AttachConsole(ATTACH_PARENT_PROCESS);SetConsoleCtrlHandler(cancel_operation,TRUE);int result=2;
        try {
            if(wcscmp(argv[1],L"--restore")==0&&argc==4)result=run_restore(argv[2],argv[3],ffmpeg_executable(),[]{return cancelled.load();});
            else if(wcscmp(argv[1],L"--archive")==0&&argc==3){
                std::string phase;const auto archive=archive_recording_session(argv[2],ffmpeg_executable(),[]{return cancelled.load();},[&phase](const auto& progress){if(phase!=progress.phase){phase=progress.phase;std::cout<<phase<<'\n'<<std::flush;}});
                result=archive.success?0:archive.cancelled?3:1;if(!archive.success)std::cerr<<archive.error<<'\n';else std::cout<<"Verified frames: "<<archive.frames_verified<<"\nReport: "<<archive.manifest_path.u8string()<<'\n';
                const auto summary=write_session_summary(argv[2]);
                if(summary.success)std::cout<<"Recording summary: "<<summary.text_path.u8string()<<'\n';
                else{std::cerr<<"Summary was not saved: "<<summary.error<<'\n';if(result==0)result=1;}
            }else std::cerr<<"Usage: PigRec --archive SESSION | --restore SESSION EMPTY_OUTPUT\n";
        }catch(const std::exception& e){std::cerr<<e.what()<<'\n';result=1;}
        SetConsoleCtrlHandler(cancel_operation,FALSE);LocalFree(argv);return result;
    }
    if(argv)LocalFree(argv);

    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    try {
        // 폴더 선택 창을 위한 UI STA. 카메라 작업 스레드의 MTA 초기화와 별개다.
        const auto initialized=CoInitializeEx(nullptr,COINIT_APARTMENTTHREADED);
        if(FAILED(initialized))throw std::runtime_error("저장 폴더 선택 창을 초기화할 수 없습니다.");
        struct Apartment { ~Apartment(){CoUninitialize();} } apartment;
        load_config("config.ini");
        MainWindow window(hInstance, nCmdShow, g_config);
        return window.run();
    } catch (const std::exception& e) {
        MessageBoxA(nullptr, e.what(), "Pig Rec - startup error", MB_OK | MB_ICONERROR);
        return 1;
    }
}
