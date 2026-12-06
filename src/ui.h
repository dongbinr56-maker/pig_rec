// Win32 창과 비동기 수집 작업의 진입점. config는 MainWindow보다 오래 살아야 한다.
// run()이 호출 스레드에서 창/메시지 루프를 열고, Impl 소멸 시 작업 스레드를 합류시킨다.
#pragma once
#include <windows.h>
#include <memory>
#include <filesystem>
#include "app.h"
#include "power_status.h"
// 모의 장비 회귀의 의존성·관측 지점. 일반 실행은 기본 Windows API와 빈 훅을 사용한다.
struct UiServices {
    pigrec_power::Query power_query;
    pigrec_power::ExecutionRequest execution_request;
    std::string realtime_encoder; // 모의 UI 시험은 CPU 인코더를 명시하여 GPU 구성에 의존하지 않는다.
    std::function<void(const std::string&)> preflight_phase_hook; // 격리 회귀의 단계 관측/지연 주입. 일반 실행에서는 비어 있다.
    std::function<void()> preview_work_hook; // 시험에서만 미리보기 작업 지연을 주입한다. 카메라/녹화 API 호출 금지.
    double preflight_duration_seconds = 10.0; // 실제 입력을 받으며 저장 환경을 확인한다. 성능·누락 수치는 참고값이다.
    std::filesystem::path preflight_diagnostics_directory; // 비어 있으면 사용자 LocalAppData, 회귀는 격리 출력 폴더.
};
class MainWindow {
public:
    MainWindow(HINSTANCE instance, int show, AppConfig& config, UiServices services = {});
    ~MainWindow();
    int run();
private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
