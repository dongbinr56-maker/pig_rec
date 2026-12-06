// Win32 화면 및 수집 상태 전환 조정자. 카메라/녹화의 세부 구현은 각 모듈에 위임한다.
// MJPG 수신 콜백에서 최신 미리보기와 녹화 FIFO로 분기한다. 화면은 최대 15 FPS의
// JPEG 디코딩/비트맵 표시, 저장은 원본 해상도의 FFmpeg H.264 1회 인코딩/MKV 경로다.
// 스레드 책임과 데이터 계약은 docs/note/architecture.md도 함께 참고한다.
#include "ui.h"
#include "camera.h"
#include "recorder.h"
#include "archive_dispatch.h"
#include "h264_archive.h"
#include "preview_timing.h"
#include "control_help.h"
#include "power_status.h"
#include "session_summary.h"
#include "preflight_diagnostics.h"
#include <commctrl.h>
#include <shlobj.h>
#include <dwmapi.h>
#include <uxtheme.h>
#include <windowsx.h>
#include <opencv2/imgproc.hpp>
#include <opencv2/imgcodecs.hpp>
#include <fstream>
#include <ctime>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cmath>
#include <deque>
#include <filesystem>
#include <functional>
#include <iomanip>
#include <map>
#include <mutex>
#include <optional>
#include <sstream>
#include <thread>
#pragma comment(lib,"comctl32.lib")
#pragma comment(lib,"shell32.lib")
#pragma comment(lib,"ole32.lib")
#pragma comment(lib,"dwmapi.lib")
#pragma comment(lib,"uxtheme.lib")
#pragma comment(linker,"/manifestdependency:\"type='win32' name='Microsoft.Windows.Common-Controls' version='6.0.0.0' processorArchitecture='*' publicKeyToken='6595b64144ccf1df' language='*'\"")

namespace {
using Clock = std::chrono::steady_clock;
namespace fs = std::filesystem;
std::wstring wide(const std::string& s) { return fs::u8path(s).wstring(); }
std::string utf8(const std::wstring& s) { return fs::path(s).u8string(); }
std::wstring field(HWND h) {
    std::wstring s(static_cast<size_t>(GetWindowTextLengthW(h))+1,L'\0');
    s.resize(GetWindowTextW(h,s.data(),static_cast<int>(s.size()))); return s;
}
std::wstring number(double n, int digits=1) { std::wostringstream s; s<<std::fixed<<std::setprecision(digits)<<n; return s.str(); }
std::wstring bytes(double n) { return n>=1e12 ? number(n/1e12,2)+L" TB" : number(n/1e9,2)+L" GB"; }
std::string archive_phase(const std::string& phase) {
    if(phase=="checking_encoder")return "변환 환경 확인";
    if(phase=="checking_source")return "원본 확인";
    if(phase=="encoding_reference"||phase=="encoding_h264")return "영상 인코딩";
    if(phase=="verifying_archive"||phase=="verifying_h264")return "디코딩·시간 검증";
    if(phase=="cleaning_verified_source")return "검증된 임시 원본 정리";
    if(phase=="comparing_hashes")return "프레임 일치 확인";
    if(phase=="complete")return "완료";return "변환 준비";
}
constexpr int CAM=10, MODE=11, REFRESH=12, PATH=13, BROWSE=14, START=15, STOP=16,
    PREVIEW=20, STATUS=21, RATES=22, TITLE=23, OPTIONS=24, EVENT_NAME=30, EVENT_DESC=31, DURATION=32, EVENT_ADD=33, PEAK=34, HISTORY=35, INSPECT=36, ARCHIVE=37,
    POWER=38, POWER_ALERT=39, POWER_ACK=40, SUMMARY=41, EXPAND=42, PEAK_HELP=43, MODE_HELP=44, POWER_HELP=45;
fs::path ffmpeg_path() {
    std::wstring path(32768,L'\0');const auto length=GetModuleFileNameW(nullptr,path.data(),static_cast<DWORD>(path.size()));
    if(!length||length>=path.size())throw std::runtime_error("Cannot locate the application FFmpeg runtime");
    path.resize(length);const auto exe=fs::path(path).parent_path()/"ffmpeg.exe";
    if(!fs::exists(exe))throw std::runtime_error("FFmpeg가 없습니다. Start-PigRec.cmd로 환경을 준비하세요.");return exe;
}
// UI는 AMD 장치가 있으면 AMF quality를 먼저 확인하고 CPU veryfast를 다음 후보로 둔다.
// 장치 식별만으로 지원을 확정하지 않는다. preferred는 모의 회귀의 명시적 주입값이다.
std::vector<std::pair<std::string,std::string>> encoder_candidates(const std::string& preferred) {
    if(!preferred.empty())return {{preferred,preferred=="h264_amf"?"quality":preferred=="h264_nvenc"?"p4":"veryfast"}};
    bool amd=false;DISPLAY_DEVICEW device{};device.cb=sizeof(device);
    for(DWORD i=0;EnumDisplayDevicesW(nullptr,i,&device,0);++i){
        const std::wstring id=device.DeviceID;amd=amd||id.find(L"VEN_1002")!=std::wstring::npos;
        device={};device.cb=sizeof(device);
    }
    std::vector<std::pair<std::string,std::string>> result;
    if(amd)result.push_back({"h264_amf","quality"});
    result.push_back({"libx264","veryfast"});return result;
}
struct Volume { double total=0, free=0, available=0; };
Volume volume(const std::string& path) {
    ULARGE_INTEGER available{},total{},free{};
    if(!GetDiskFreeSpaceExW(fs::u8path(path).c_str(),&available,&total,&free)) throw std::runtime_error("Cannot inspect destination volume");
    return {static_cast<double>(total.QuadPart),static_cast<double>(free.QuadPart),static_cast<double>(available.QuadPart)};
}
}

// UI 스레드: HWND/config/shown. 수집 작업 스레드: camera/recorder/active와 파일 I/O.
// 미리보기 작업 스레드는 소유 참조 프레임만 읽으며 CameraDevice/COM/Recorder를 호출하지 않는다.
// Shared·commands는 mutex로 교환하며 취소/종료는 원자 플래그로 긴 작업에도 전달한다.
struct MainWindow::Impl {
    HINSTANCE instance; int show; AppConfig& config;
    HWND window=nullptr, panel=nullptr; HFONT font=nullptr, title_font=nullptr;
    HBRUSH background=CreateSolidBrush(RGB(246,248,251)), white=CreateSolidBrush(RGB(255,255,255));
    int scroll=0, content_height=0, wheel_delta=0; bool busy=false, ui_recording=false, peak=true, closing=false;
    std::vector<CameraInfo> devices;
    std::vector<CameraControl> shown_controls;
    bool ui_connected=false, ui_manual=false;
    std::string preference_error, mode_notice;
    HWND mode_tooltip=nullptr;
    HWND help_tooltip=nullptr;
    // Tooltip은 문자열 주소를 보관하므로 HWND별 std::map 노드가 수명과 주소를 유지한다.
    std::map<HWND,std::wstring> help_text;
    bool expanded_preview=false;
    std::string current_summary, current_power_alert;
    fs::path latest_session;
    fs::path power_session;
    bool recording_session_open=false; // 로그 오류로 Recorder가 먼저 닫혀도 UI 마감/요약/전원 해제를 수행한다.
    std::wstring capability_text;
    std::vector<std::string> event_history;
    cv::Mat shown;
    uint64_t shown_serial=0, painted_serial=0; unsigned painted_count=0;
    Clock::time_point paint_since=Clock::now(); double preview_fps=0;
    // 작업 결과의 화면용 스냅샷. cv::Mat은 게시 후 픽셀을 수정하지 않고 새 프레임으로 교체한다.
    // revision/serial은 장비·옵션 재구성과 실제 새 미리보기 프레임을 구분한다.
    struct Shared {
        cv::Mat preview; uint64_t serial=0; std::vector<CameraInfo> devices;
        std::vector<CameraControl> controls; uint64_t devices_rev=0, controls_rev=0;
        std::map<std::string,std::vector<CameraControl>> control_updates;
        std::string status="카메라를 검색하고 있습니다.";
        bool connected=false, recording=false, busy=false, preflight=false, manual=false, capacity_headroom=false;
        cv::Size size; double capture_fps=0, consumed_fps=0, preview_ms=0; std::uint64_t dropped=0; double recording_fps=0, elapsed=0, estimate=0; int64_t frames=0;
        Volume disk; std::string directory, encoder; double processing_fps=0, archive_estimate=0, source_estimate=0, archive_fps=0;
        std::uint64_t preflight_dropped=0;
        std::vector<std::string> events;
        std::string inspection, recovery_notice, controls_device_id;
        std::string power_text="전원 상태 확인 중", power_alert, summary_text, summary_error;
        bool summary_notice=false;
        std::string preflight_error; bool preflight_error_notice=false;
        bool close_ready=false;
        unsigned event_ack=0;
    } shared;
    // post()는 명령을 큐에 넣기만 한다. 긴 작업은 공유 상태 잠금 밖에 두는 것이 원칙이다.
    // 현재 예외: select_mode의 수동 확인 실패 문구 생성은 잠금 안에서 드라이버를 다시 조회한다.
    std::mutex mutex; std::condition_variable wake; std::deque<std::function<void()>> commands;
    std::thread worker; std::atomic<bool> quit{false};
    std::atomic<bool> inspecting{false},inspection_cancel{false};
    std::atomic<bool> archiving{false},archive_cancel{false},close_requested{false};
    // 카메라와 Recorder는 작업 스레드에서 조작한다. 프로필의 장비 ID를 함께 보존해야 빠른 전환에도 안전하다.
    CameraDevice camera; Recorder recorder; AppConfig active; std::string worker_device_id;
    std::map<std::string,std::map<std::string,long>> worker_profiles;
    double estimated_bytes=0; bool worker_peak=true,callback_preview=false; cv::Size received; uint64_t dropped=0; bool waiting=false;
    Clock::time_point record_since{},rate_since=Clock::now(),next_disk{},last_frame=Clock::now();
    std::atomic<bool> preview_notice{false};
    std::uint64_t received_baseline=0; unsigned consumed_count=0;
    struct PreviewJob {
        cv::Mat bgr,jpeg; FrameTime time; cv::Size source_size;
        bool peaking=false; int fps=15; std::uint64_t generation=0;
    };
    struct PreviewStats {
        std::uint64_t processed=0,replaced=0,schedule_skipped=0,errors=0;
        double work_ms=0;
    };
    std::mutex preview_mutex; std::condition_variable preview_wake;
    std::optional<PreviewJob> preview_pending;
    std::thread preview_worker; bool preview_quit=false; std::uint64_t preview_generation=0;
    std::uint64_t preview_source_generation=0;
    bool preview_peaking=true; int preview_limit=15;
    Clock::time_point preview_accept_after{};
    PreviewStats preview_stats,preview_rate_baseline,preview_record_baseline;
    std::function<void()> preview_work_hook;
    std::function<void(const std::string&)> preflight_phase_hook;
    Recorder::PerformanceStats recorder_cost_baseline{};
    CameraDiagnostics cost_camera_baseline{};
    double capture_wait_ms=0,settings_snapshot_ms=0,write_total_ms=0;
    std::uint64_t encoded_cost_baseline=0,muxed_cost_baseline=0;
    std::string preflight_result_json;
    double preflight_duration_seconds=10.0;
    fs::path preflight_diagnostics_directory;
    int64_t rate_frames=0;
    uint64_t devices_rev=0,controls_rev=0;
    Clock::time_point next_power{};
    CameraDiagnostics previous_loss{};
    std::string preferred_encoder;
    pigrec_power::Monitor power_monitor;
    pigrec_power::KeepAwakeGuard awake;
    pigrec_power::Snapshot power_snapshot;
    HWND summary_window=nullptr,diagnostics_window=nullptr;
    unsigned event_ack=0;
    Impl(HINSTANCE i,int s,AppConfig& c,UiServices services):instance(i),show(s),config(c),active(c),worker_profiles(c.manual_profiles),preview_work_hook(std::move(services.preview_work_hook)),preflight_phase_hook(std::move(services.preflight_phase_hook)),preflight_duration_seconds(std::isfinite(services.preflight_duration_seconds)?std::clamp(services.preflight_duration_seconds,2.0,30.0):10.0),preflight_diagnostics_directory(std::move(services.preflight_diagnostics_directory)),preferred_encoder(std::move(services.realtime_encoder)),power_monitor(std::move(services.power_query)),awake(std::move(services.execution_request)) {}
    ~Impl() { quit=true; wake.notify_all(); if(worker.joinable())worker.join();stop_preview_worker();DeleteObject(font);DeleteObject(title_font);DeleteObject(background);DeleteObject(white); }
    int px(int value) const {return MulDiv(value,static_cast<int>(GetDpiForWindow(window)),96);}
    HWND get(int id) const {return GetDlgItem(window,id);}
    void status(const std::string& s) { std::lock_guard<std::mutex> lock(mutex); shared.status=s; }
    void post(std::function<void()> f) { {std::lock_guard<std::mutex> lock(mutex);commands.push_back(std::move(f));} wake.notify_one(); }
    void save_preferences() {
        if(g_ini_path.empty())return;
        preference_error=save_config(g_ini_path)?"":"설정 저장 실패 · 저장 권한을 확인하세요. 현재 세션의 변경은 유지됩니다.";
    }
    // Set 명령이 성공한 요청값을 장비별 INI에 반영한다. 실제 관측값의 수동 검증은 별도다.
    // 현재 장비와 다른 결과도 원래 장비 프로필에 저장한다.
    void remember_controls(const std::string& device_id,const std::vector<CameraControl>& controls) {
        if(device_id.empty()||controls.empty())return;
        auto& profile=config.manual_profiles[device_id];bool changed=false;
        for(const auto& c:controls)if(c.manual_supported&&c.set_ok==true){const auto old=profile.find(c.key);if(old==profile.end()||old->second!=c.value){profile[c.key]=c.value;changed=true;}
            if(device_id==config.camera_id){if(c.key=="gain")config.gain=c.value;if(c.key=="exposure")config.exposure=c.value;if(c.key=="white_balance")config.white_balance=c.value;}}
        if(changed)save_preferences();
    }
    // 전환 직전 Set이 성공한 마지막 요청값을 보관해 UI tick 전에 전환해도 슬라이더 조작을 살린다.
    void remember_worker_controls() {
        if(!camera.is_open()||worker_device_id.empty())return;
        const auto controls=camera.controls();for(const auto& c:controls)if(c.manual_supported&&c.set_ok==true)worker_profiles[worker_device_id][c.key]=c.value;
        std::lock_guard<std::mutex> lock(mutex);shared.control_updates[worker_device_id]=controls;
    }
    HWND control(const wchar_t* cls,const wchar_t* text,int id,DWORD style=0,HWND parent=nullptr) {
        HWND h=CreateWindowExW((wcscmp(cls,L"EDIT")==0)?WS_EX_CLIENTEDGE:0,cls,text,WS_CHILD|WS_VISIBLE|style,
            0,0,1,1,parent?parent:window,reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)),instance,nullptr);
        SendMessageW(h,WM_SETFONT,reinterpret_cast<WPARAM>(font),TRUE); SetWindowTheme(h,L"Explorer",nullptr);
        SetWindowSubclass(h,wheel_proc,2,reinterpret_cast<DWORD_PTR>(this));return h;
    }
    void attach_help(HWND target,const std::string& key,const std::string& name={},bool manual=true) {
        const auto help=control_help(key,name);
        auto content=wide(help.title+"\n\n"+help.body);
        if(!manual)content+=L"\n\n이 장비는 이 항목의 수동 조절을 지원하지 않습니다.";
        const bool exists=help_text.find(target)!=help_text.end();
        auto& stored=help_text[target];stored=std::move(content);
        TOOLINFOW tip{};tip.cbSize=sizeof(tip);tip.uFlags=TTF_IDISHWND|TTF_SUBCLASS;
        tip.hwnd=GetParent(target);tip.uId=reinterpret_cast<UINT_PTR>(target);tip.lpszText=stored.data();
        SendMessageW(help_tooltip,exists?TTM_UPDATETIPTEXTW:TTM_ADDTOOLW,0,reinterpret_cast<LPARAM>(&tip));
    }
    void remove_panel_help() {
        for(auto it=help_text.begin();it!=help_text.end();){
            if(GetParent(it->first)!=panel){++it;continue;}
            TOOLINFOW tip{};tip.cbSize=sizeof(tip);tip.hwnd=panel;tip.uId=reinterpret_cast<UINT_PTR>(it->first);
            SendMessageW(help_tooltip,TTM_DELTOOLW,0,reinterpret_cast<LPARAM>(&tip));it=help_text.erase(it);
        }
    }
    // 마우스 호버 외에 Tab으로 이동하여 Enter/클릭해도 같은 설명을 읽을 수 있다.
    void show_help(HWND target) {
        const auto found=help_text.find(target);if(found==help_text.end())return;
        MessageBoxW(window,found->second.c_str(),L"촬영 도움말",MB_OK|MB_ICONINFORMATION);
    }
    // 수집 중에는 블랙박스에도 남기고, 마감 후 변환 중 변화는 별도 전원 이력에 이어 쓴다.
    void record_power(const std::string& type,const std::string& payload) {
        try{
            if(recorder.is_recording()&&!recorder.log_event(type,payload))throw std::runtime_error("블랙박스에 전원 상태를 기록하지 못했습니다.");
            if(power_session.empty())return;
            const auto path=power_session/"power-events.jsonl";
            const auto attributes=GetFileAttributesW(path.c_str());
            if(attributes!=INVALID_FILE_ATTRIBUTES&&(attributes&FILE_ATTRIBUTE_REPARSE_POINT))throw std::runtime_error("전원 기록 경로가 안전한 일반 파일이 아닙니다.");
            std::ofstream output(path,std::ios::binary|std::ios::app);
            output<<"{\"event\":\""<<type<<"\",\"observed_unix_us\":"<<FrameTime::now().unix_us<<",\"data\":"<<payload<<"}\n";
            output.close();if(!output)throw std::runtime_error("전원 상태 기록을 저장하지 못했습니다.");
        }catch(const std::exception& error){std::lock_guard<std::mutex> lock(mutex);shared.power_alert=error.what();}
    }
    void poll_power(bool force=false) {
        const auto now=Clock::now();if(!force&&now<next_power)return;next_power=now+std::chrono::seconds(1);
        const auto update=power_monitor.poll();power_snapshot=update.snapshot;
        std::string alert;
        for(const auto& event:update.events){record_power(event.type,pigrec_power::event_json(event));if(event.alert)alert=event.message_ko;}
        std::lock_guard<std::mutex> lock(mutex);
        shared.power_text=pigrec_power::format_status_ko(power_snapshot)+"  |  "+pigrec_power::format_keep_awake_ko(awake.status());
        if(!alert.empty())shared.power_alert=alert;
    }
    void keep_awake(bool begin) {
        const bool ok=begin?awake.begin():awake.end();
        record_power(begin?"power_sleep_prevention_requested":"power_sleep_prevention_released",pigrec_power::keep_awake_json(awake.status()));
        if(!ok){std::lock_guard<std::mutex> lock(mutex);shared.power_alert="절전 방지 요청을 적용하거나 해제하지 못했습니다. 전원 설정을 확인하세요.";}
        poll_power(true);
    }
    // 요약은 스크롤 가능한 읽기 전용 창이다. 긴 파일 목록도 미리보기/녹화 작업을 막는 모달 창으로 만들지 않는다.
    static LRESULT CALLBACK summary_proc(HWND h,UINT message,WPARAM w,LPARAM l) {
        auto self=reinterpret_cast<Impl*>(GetWindowLongPtrW(h,GWLP_USERDATA));
        if(message==WM_NCCREATE){self=reinterpret_cast<Impl*>(reinterpret_cast<CREATESTRUCTW*>(l)->lpCreateParams);SetWindowLongPtrW(h,GWLP_USERDATA,reinterpret_cast<LONG_PTR>(self));}
        if(!self)return DefWindowProcW(h,message,w,l);
        switch(message){
        case WM_CREATE:{
            auto edit=CreateWindowExW(WS_EX_CLIENTEDGE,L"EDIT",L"",WS_CHILD|WS_VISIBLE|WS_TABSTOP|WS_VSCROLL|ES_MULTILINE|ES_READONLY|ES_AUTOVSCROLL,0,0,1,1,h,reinterpret_cast<HMENU>(1),self->instance,nullptr);
            auto close=CreateWindowExW(0,L"BUTTON",L"닫기",WS_CHILD|WS_VISIBLE|WS_TABSTOP|BS_PUSHBUTTON,0,0,1,1,h,reinterpret_cast<HMENU>(2),self->instance,nullptr);
            SendMessageW(edit,EM_SETLIMITTEXT,0x7ffffffe,0);SendMessageW(edit,WM_SETFONT,reinterpret_cast<WPARAM>(self->font),TRUE);SendMessageW(close,WM_SETFONT,reinterpret_cast<WPARAM>(self->font),TRUE);return 0;}
        case WM_SIZE:{RECT r{};GetClientRect(h,&r);const int pad=self->px(12),button=self->px(36);MoveWindow(GetDlgItem(h,1),pad,pad,std::max(1,static_cast<int>(r.right)-2*pad),std::max(1,static_cast<int>(r.bottom)-3*pad-button),TRUE);MoveWindow(GetDlgItem(h,2),std::max(pad,static_cast<int>(r.right)-self->px(112)),r.bottom-pad-button,self->px(100),button,TRUE);return 0;}
        case WM_COMMAND:if(LOWORD(w)==2||LOWORD(w)==IDCANCEL){DestroyWindow(h);return 0;}break;
        case WM_CLOSE:DestroyWindow(h);return 0;
        case WM_NCDESTROY:if(h==self->summary_window)self->summary_window=nullptr;if(h==self->diagnostics_window)self->diagnostics_window=nullptr;break;
        default:break;
        }
        return DefWindowProcW(h,message,w,l);
    }
    void show_preflight_error(const std::string& error) {
        if(!diagnostics_window){
            WNDCLASSEXW wc{};wc.cbSize=sizeof(wc);wc.lpfnWndProc=summary_proc;wc.hInstance=instance;wc.hCursor=LoadCursor(nullptr,IDC_ARROW);wc.hbrBackground=background;wc.lpszClassName=L"PigRecDiagnostics";RegisterClassExW(&wc);
            RECT area{};SystemParametersInfoW(SPI_GETWORKAREA,0,&area,0);
            diagnostics_window=CreateWindowExW(WS_EX_TOOLWINDOW|WS_EX_CONTROLPARENT,wc.lpszClassName,L"녹화 준비 진단",WS_OVERLAPPEDWINDOW,CW_USEDEFAULT,CW_USEDEFAULT,std::min(px(880),static_cast<int>(area.right-area.left)),std::min(px(660),static_cast<int>(area.bottom-area.top)),window,nullptr,instance,this);
        }
        std::wstring lines;for(const auto character:wide(error)){if(character==L'\n')lines+=L'\r';lines+=character;}
        SetWindowTextW(GetDlgItem(diagnostics_window,1),lines.c_str());ShowWindow(diagnostics_window,SW_SHOW);SetForegroundWindow(diagnostics_window);
    }
    void show_summary(bool activate=true) {
        if(current_summary.empty())return;
        if(!summary_window){
            WNDCLASSEXW wc{};wc.cbSize=sizeof(wc);wc.lpfnWndProc=summary_proc;wc.hInstance=instance;wc.hCursor=LoadCursor(nullptr,IDC_ARROW);wc.hbrBackground=background;wc.lpszClassName=L"PigRecSummary";RegisterClassExW(&wc);
            RECT area{};SystemParametersInfoW(SPI_GETWORKAREA,0,&area,0);const int width=std::min(px(880),static_cast<int>(area.right-area.left)),height=std::min(px(660),static_cast<int>(area.bottom-area.top));
            summary_window=CreateWindowExW(WS_EX_TOOLWINDOW|WS_EX_CONTROLPARENT,wc.lpszClassName,L"촬영 종료 요약",WS_OVERLAPPEDWINDOW,CW_USEDEFAULT,CW_USEDEFAULT,width,height,window,nullptr,instance,this);
        }
        // 파일 소유/갱신 확인용 표식은 TXT에 남기고 교수님이 읽는 화면에서는 숨긴다.
        std::istringstream source(current_summary);std::string line,human;
        while(std::getline(source,line))if(line.rfind("# generated_by=",0)!=0&&line.rfind("요약 생성 ID:",0)!=0)human+=line+'\n';
        auto display=wide(human);std::wstring lines;lines.reserve(display.size());
        for(size_t i=0;i<display.size();++i){if(display[i]==L'\n'&&(i==0||display[i-1]!=L'\r'))lines+=L'\r';lines+=display[i];}
        SetWindowTextW(GetDlgItem(summary_window,1),lines.c_str());
        ShowWindow(summary_window,activate?SW_SHOW:SW_SHOWNOACTIVATE);
        if(activate)SetForegroundWindow(summary_window);
    }
    void update_summary(const fs::path& session,bool notify) {
        if(session.empty())return;
        const auto result=write_session_summary(session,[this]{poll_power();return quit.load();});
        std::lock_guard<std::mutex> lock(mutex);
        shared.summary_error=result.success?"":"촬영 요약 저장 실패: "+result.error;
        shared.summary_text=result.success?result.text+"\n\n요약 파일: "+result.text_path.u8string()+"\n분석용 JSON: "+result.json_path.u8string():shared.summary_error;
        shared.summary_notice=notify;
    }
    void load_latest_summary() {
        const auto directory=utf8(field(get(PATH)));if(directory.empty())return;set_busy();
        post([this,directory]{
            const auto root=fs::u8path(directory);std::vector<fs::path> sessions;
            if(fs::is_regular_file(root/"blackbox.jsonl"))sessions.push_back(root);
            else for(const auto& item:fs::directory_iterator(root))if(item.is_directory()&&fs::is_regular_file(item.path()/"blackbox.jsonl"))sessions.push_back(item.path());
            if(sessions.empty())throw std::runtime_error("종료 요약을 볼 recording 세션 폴더가 없습니다.");
            std::sort(sessions.begin(),sessions.end(),std::greater<fs::path>());
            update_summary(sessions.front(),true);std::lock_guard<std::mutex> lock(mutex);shared.busy=false;
        });
    }
    void record_capture_losses() {
        if(!recorder.is_recording())return;
        const auto now=camera.diagnostics();
        const auto delta=[](std::uint64_t a,std::uint64_t b){return a>=b?a-b:0;};
        const auto count=delta(now.dropped_frames,previous_loss.dropped_frames);
        if(count){std::ostringstream out;out<<"{\"dropped_frames_delta\":"<<count
            <<",\"queue_overflows_delta\":"<<delta(now.queue_overflows,previous_loss.queue_overflows)
            <<",\"invalid_buffers_delta\":"<<delta(now.invalid_buffers,previous_loss.invalid_buffers)
            <<",\"decode_failures_delta\":"<<delta(now.decode_failures,previous_loss.decode_failures)
            <<",\"copy_failures_delta\":"<<delta(now.copy_failures,previous_loss.copy_failures)<<'}';
            recorder.log_event("capture_dropped_v2",out.str());}
        previous_loss=now;dropped=now.dropped_frames;
    }
    static LRESULT CALLBACK proc(HWND h,UINT msg,WPARAM w,LPARAM l) {
        auto self=reinterpret_cast<Impl*>(GetWindowLongPtrW(h,GWLP_USERDATA));
        if(msg==WM_NCCREATE) { self=static_cast<Impl*>(reinterpret_cast<CREATESTRUCTW*>(l)->lpCreateParams);self->window=h;SetWindowLongPtrW(h,GWLP_USERDATA,reinterpret_cast<LONG_PTR>(self)); }
        return self?self->message(msg,w,l):DefWindowProcW(h,msg,w,l);
    }
    void scroll_to(int next) {
        RECT rc{};GetClientRect(panel,&rc);next=std::clamp(next,0,std::max(0,content_height-static_cast<int>(rc.bottom)));
        if(next!=scroll){scroll=next;layout_controls();RedrawWindow(panel,nullptr,nullptr,RDW_INVALIDATE|RDW_ALLCHILDREN);}
    }
    // 포인터가 옵션 패널 위에 있을 때 자식 컨트롤의 휠까지 스크롤로 소비한다.
    // WHEEL_DELTA 미만의 고해상도 입력은 누적해 유실하지 않는다.
    bool options_wheel(WPARAM w,LPARAM l) {
        if(!panel||!IsWindowVisible(panel))return false;
        RECT bounds{};GetWindowRect(panel,&bounds);const POINT pointer{GET_X_LPARAM(l),GET_Y_LPARAM(l)};
        if(!PtInRect(&bounds,pointer))return false;
        UINT lines=3;SystemParametersInfoW(SPI_GETWHEELSCROLLLINES,0,&lines,0);
        if(!lines){wheel_delta=0;return true;}
        wheel_delta+=GET_WHEEL_DELTA_WPARAM(w);const int notches=wheel_delta/WHEEL_DELTA;wheel_delta%=WHEEL_DELTA;
        RECT client{};GetClientRect(panel,&client);
        const auto step=lines==WHEEL_PAGESCROLL?static_cast<int64_t>(client.bottom):static_cast<int64_t>(px(24))*lines;
        const auto next=std::clamp(static_cast<int64_t>(scroll)-notches*step,int64_t{0},static_cast<int64_t>(content_height));
        scroll_to(static_cast<int>(next));return true;
    }
    static LRESULT CALLBACK wheel_proc(HWND h,UINT msg,WPARAM w,LPARAM l,UINT_PTR id,DWORD_PTR data) {
        auto self=reinterpret_cast<Impl*>(data);
        if(msg==WM_MOUSEWHEEL){
            if(self->options_wheel(w,l))return 0;
            // 다른 위치로 향한 휠 입력이 포커스를 가진 슬라이더 값을 바꾸지 않게 한다.
            if(GetParent(h)==self->panel&&GetDlgCtrlID(h)>=3000)return 0;
        }
        if(msg==WM_NCDESTROY)RemoveWindowSubclass(h,wheel_proc,id);
        return DefSubclassProc(h,msg,w,l);
    }
    // DefSubclassProc를 유지해야 네이티브 스크롤바의 비클라이언트 히트 테스트/드래그가 동작한다.
    static LRESULT CALLBACK panel_proc(HWND h,UINT msg,WPARAM w,LPARAM l,UINT_PTR,DWORD_PTR data) {
        auto self=reinterpret_cast<Impl*>(data);
        if(msg==WM_HSCROLL) return self->message(msg,w,l);
        if(msg==WM_COMMAND&&LOWORD(w)>=4000&&HIWORD(w)==BN_CLICKED){self->show_help(reinterpret_cast<HWND>(l));return 0;}
        if(msg==WM_CTLCOLORSTATIC) { SetBkColor(reinterpret_cast<HDC>(w),RGB(255,255,255));return reinterpret_cast<LRESULT>(self->white); }
        if(msg==WM_VSCROLL) {
            RECT rc{};GetClientRect(h,&rc); int next=self->scroll;
            SCROLLINFO si{};si.cbSize=sizeof(si);si.fMask=SIF_TRACKPOS;GetScrollInfo(h,SB_VERT,&si);
            switch(LOWORD(w)) {case SB_LINEUP:next-=self->px(24);break;case SB_LINEDOWN:next+=self->px(24);break;case SB_PAGEUP:next-=rc.bottom;break;case SB_PAGEDOWN:next+=rc.bottom;break;case SB_TOP:next=0;break;case SB_BOTTOM:next=self->content_height;break;case SB_THUMBTRACK:case SB_THUMBPOSITION:next=si.nTrackPos;break;}
            self->scroll_to(next);return 0;
        }
        return DefSubclassProc(h,msg,w,l);
    }
    // HWND와 GDI 자원은 UI 스레드에서 만든다. 생성이 끝난 뒤 작업 스레드에 장비 검색을 요청한다.
    void create() {
        font=CreateFontW(-px(16),0,0,0,FW_NORMAL,FALSE,FALSE,FALSE,DEFAULT_CHARSET,0,0,CLEARTYPE_QUALITY,0,L"Segoe UI");
        title_font=CreateFontW(-px(26),0,0,0,FW_SEMIBOLD,FALSE,FALSE,FALSE,DEFAULT_CHARSET,0,0,CLEARTYPE_QUALITY,0,L"Segoe UI");
        auto title=control(L"STATIC",L"Pig Rec",TITLE);SendMessageW(title,WM_SETFONT,reinterpret_cast<WPARAM>(title_font),TRUE);
        control(L"STATIC",L"준비 중",STATUS);control(L"STATIC",L"",RATES);
        help_tooltip=CreateWindowExW(WS_EX_TOPMOST,TOOLTIPS_CLASSW,nullptr,WS_POPUP|TTS_ALWAYSTIP|TTS_NOPREFIX,0,0,0,0,window,nullptr,instance,nullptr);
        SendMessageW(help_tooltip,TTM_SETMAXTIPWIDTH,0,px(460));
        SendMessageW(help_tooltip,TTM_SETDELAYTIME,TTDT_INITIAL,400);
        SendMessageW(help_tooltip,TTM_SETDELAYTIME,TTDT_AUTOPOP,30000);
        control(L"STATIC",L"전원 상태 확인 중",POWER);control(L"STATIC",L"",POWER_ALERT);
        control(L"BUTTON",L"알림 확인",POWER_ACK,BS_PUSHBUTTON|WS_TABSTOP);
        control(L"BUTTON",L"촬영 종료 요약",SUMMARY,BS_PUSHBUTTON|WS_TABSTOP);
        control(L"BUTTON",L"미리보기 확대",EXPAND,BS_PUSHBUTTON|WS_TABSTOP);
        attach_help(control(L"BUTTON",L"?",POWER_HELP,BS_PUSHBUTTON|WS_TABSTOP),"power_state");
        control(L"STATIC",L"카메라",101);control(L"COMBOBOX",L"",CAM,CBS_DROPDOWNLIST|WS_VSCROLL|WS_TABSTOP);
        control(L"BUTTON",L"새로고침",REFRESH,BS_PUSHBUTTON|WS_TABSTOP);
        control(L"STATIC",L"촬영 모드 · 해상도 / FPS / 형식",102);control(L"COMBOBOX",L"",MODE,CBS_DROPDOWNLIST|WS_VSCROLL|WS_TABSTOP);
        mode_tooltip=CreateWindowExW(WS_EX_TOPMOST,TOOLTIPS_CLASSW,nullptr,WS_POPUP|TTS_ALWAYSTIP,0,0,0,0,window,nullptr,instance,nullptr);
        attach_help(control(L"BUTTON",L"?",MODE_HELP,BS_PUSHBUTTON|WS_TABSTOP),"capture_mode");
        TOOLINFOW tip{};tip.cbSize=sizeof(tip);tip.uFlags=TTF_IDISHWND|TTF_SUBCLASS;tip.hwnd=window;tip.uId=reinterpret_cast<UINT_PTR>(get(MODE));tip.lpszText=const_cast<wchar_t*>(L"Windows 드라이버가 제공하는 촬영 모드를 표시합니다.");SendMessageW(mode_tooltip,TTM_ADDTOOLW,0,reinterpret_cast<LPARAM>(&tip));SendMessageW(mode_tooltip,TTM_SETMAXTIPWIDTH,0,460);
        control(L"STATIC",L"저장 폴더",103);control(L"EDIT",wide(config.save_dir).c_str(),PATH,ES_AUTOHSCROLL|WS_TABSTOP);
        control(L"BUTTON",L"선택",BROWSE,BS_PUSHBUTTON|WS_TABSTOP);
        control(L"STATIC",L"수동 촬영 옵션",104);
        control(L"BUTTON",L"기록 점검",INSPECT,BS_PUSHBUTTON|WS_TABSTOP);
        panel=control(L"PigRecOptions",L"",OPTIONS,WS_VSCROLL|WS_CLIPCHILDREN);
        SetWindowSubclass(panel,panel_proc,1,reinterpret_cast<DWORD_PTR>(this));
        control(L"BUTTON",L"초록 포커스 피킹",PEAK,BS_AUTOCHECKBOX|WS_TABSTOP);SendMessageW(get(PEAK),BM_SETCHECK,BST_CHECKED,0);
        attach_help(control(L"BUTTON",L"?",PEAK_HELP,BS_PUSHBUTTON|WS_TABSTOP),"focus_peaking");
        control(L"BUTTON",L"녹화 준비",START,BS_OWNERDRAW|WS_TABSTOP);
        control(L"BUTTON",L"녹화 중지",STOP,BS_OWNERDRAW|WS_TABSTOP);
        control(L"STATIC",L"",PREVIEW,SS_OWNERDRAW|WS_CLIPCHILDREN);
        control(L"STATIC",L"이벤트 기록 · 등록 시점부터 지정 시간 동안",105);
        control(L"EDIT",L"",EVENT_NAME,ES_AUTOHSCROLL|WS_TABSTOP);SendMessageW(get(EVENT_NAME),EM_SETCUEBANNER,TRUE,reinterpret_cast<LPARAM>(L"이벤트명"));
        control(L"EDIT",L"",EVENT_DESC,ES_AUTOHSCROLL|WS_TABSTOP);SendMessageW(get(EVENT_DESC),EM_SETCUEBANNER,TRUE,reinterpret_cast<LPARAM>(L"이벤트 설명"));
        control(L"EDIT",L"30",DURATION,ES_NUMBER|WS_TABSTOP);control(L"STATIC",L"초",106);
        control(L"BUTTON",L"이벤트 등록",EVENT_ADD,BS_PUSHBUTTON|WS_TABSTOP);
        control(L"BUTTON",L"이벤트 기록",HISTORY,BS_PUSHBUTTON|WS_TABSTOP);
        control(L"BUTTON",L"H.264 변환 재개",ARCHIVE,BS_PUSHBUTTON|WS_TABSTOP);
        int corners=2;DwmSetWindowAttribute(window,33,&corners,sizeof(corners));
        layout();SetTimer(window,1,250,nullptr);
        preview_worker=std::thread([this]{preview_work();});
        worker=std::thread([this]{work();});
        const auto directory=config.save_dir;
        post([this,directory]{refresh();check_incomplete(directory);});
    }
    // 96DPI 논리 좌표를 현재 DPI로 변환한다. 왼쪽 설정 영역을 두고 나머지 큰 영역을 미리보기에 배정한다.
    void layout() {
        RECT rc{};GetClientRect(window,&rc); const int w=MulDiv(rc.right,96,static_cast<int>(GetDpiForWindow(window))),h=MulDiv(rc.bottom,96,static_cast<int>(GetDpiForWindow(window))),left=280,x=expanded_preview?16:316,right=std::max(200,w-x-16);
        auto place=[&](int id,int px,int py,int width,int height){MoveWindow(get(id),this->px(px),this->px(py),this->px(width),this->px(height),TRUE);};
        place(TITLE,16,8,120,34);place(STATUS,148,14,w-430,24);
        place(EXPAND,w-270,10,122,30);place(SUMMARY,w-140,10,124,30);
        place(POWER,16,46,w-80,24);place(POWER_HELP,w-44,44,28,26);
        place(POWER_ALERT,16,72,w-146,22);place(POWER_ACK,w-122,70,106,26);
        ShowWindow(get(POWER_ALERT),current_power_alert.empty()?SW_HIDE:SW_SHOW);
        ShowWindow(get(POWER_ACK),current_power_alert.empty()?SW_HIDE:SW_SHOW);
        place(101,16,98,left,22);place(CAM,16,122,left-86,400);place(REFRESH,218,122,78,30);
        place(102,16,158,left-34,22);place(MODE_HELP,270,154,26,26);place(MODE,16,184,left,400);
        place(103,16,220,left,22);place(PATH,16,246,left-62,30);place(BROWSE,242,246,54,30);
        place(104,16,286,110,22);place(INSPECT,130,282,76,30);place(ARCHIVE,212,282,84,30);
        SetWindowTextW(get(ARCHIVE),L"변환 재개");
        place(OPTIONS,16,318,left,std::max(60,h-428));
        place(PEAK,16,h-98,250,26);place(PEAK_HELP,270,h-98,26,26);
        place(START,16,h-60,136,44);place(STOP,160,h-60,136,44);
        for(int id:{101,CAM,REFRESH,102,MODE,MODE_HELP,103,PATH,BROWSE,104,INSPECT,ARCHIVE,OPTIONS})ShowWindow(get(id),expanded_preview?SW_HIDE:SW_SHOW);
        SetWindowTextW(get(EXPAND),expanded_preview?L"설정 패널 열기":L"미리보기 확대");
        place(RATES,x,98,right,24);place(PREVIEW,x,126,right,std::max(160,h-234));
        // 설정을 접어도 녹화 중지·이벤트 입력은 항상 같은 위치에서 사용할 수 있다.
        const int ex=316,er=std::max(650,w-ex-16),desc=er-450;
        place(105,ex,h-98,er,22);place(EVENT_NAME,ex,h-66,136,32);
        place(EVENT_DESC,ex+144,h-66,desc,32);place(DURATION,ex+152+desc,h-66,50,32);
        place(106,ex+208+desc,h-62,18,24);place(EVENT_ADD,ex+234+desc,h-66,100,32);
        place(HISTORY,ex+342+desc,h-66,108,32);
        layout_controls();
    }
    void layout_controls() {
        if(!panel)return;RECT r{};GetClientRect(panel,&r);content_height=static_cast<int>(shown_controls.size())*px(76);
        scroll=std::clamp(scroll,0,std::max(0,content_height-static_cast<int>(r.bottom)));
        SCROLLINFO si{sizeof(si),SIF_RANGE|SIF_PAGE|SIF_POS,0,std::max(0,content_height-1),static_cast<UINT>(r.bottom),scroll,0};SetScrollInfo(panel,SB_VERT,&si,TRUE);
        GetClientRect(panel,&r);
        for(size_t i=0;i<shown_controls.size();++i){const int n=static_cast<int>(i),y=n*px(76)-scroll;
            MoveWindow(GetDlgItem(panel,2000+n),px(8),y+px(5),r.right-px(46),px(24),TRUE);
            MoveWindow(GetDlgItem(panel,4000+n),r.right-px(34),y+px(3),px(26),px(26),TRUE);
            MoveWindow(GetDlgItem(panel,3000+n),px(6),y+px(31),r.right-px(12),px(35),TRUE);}
    }
    // 옵션 키 구성이 같으면 HWND를 재사용하여 스크롤 위치/키보드 포커스를 유지한다.
    // 슬라이더 위치는 원래 값이 아니라 (값-min)/step이며 드라이버의 허용 간격으로 변환한다.
    void rebuild_controls(const std::vector<CameraControl>& controls) {
        const bool same=controls.size()==shown_controls.size()&&std::equal(controls.begin(),controls.end(),shown_controls.begin(),[](const auto& a,const auto& b){return a.key==b.key;});
        if(!same){remove_panel_help();while(HWND child=GetWindow(panel,GW_CHILD))DestroyWindow(child);scroll=0;wheel_delta=0;}shown_controls=controls;
        for(size_t i=0;i<controls.size();++i){const auto& c=controls[i];int n=static_cast<int>(i);
            const auto label=wide(c.name)+L"  "+std::to_wstring(c.value)+(c.manual_supported?L"":L" · 수동 미지원");
            HWND bar=nullptr;
            if(same){SetWindowTextW(GetDlgItem(panel,2000+n),label.c_str());bar=GetDlgItem(panel,3000+n);}
            else{control(L"STATIC",label.c_str(),2000+n,0,panel);control(L"BUTTON",L"?",4000+n,BS_PUSHBUTTON|WS_TABSTOP,panel);bar=control(TRACKBAR_CLASSW,L"",3000+n,TBS_NOTICKS|WS_TABSTOP,panel);}
            attach_help(GetDlgItem(panel,4000+n),c.key,c.name,c.manual_supported);
            const auto steps=std::max(0L,(c.max-c.min)/std::max(1L,c.step));SendMessageW(bar,TBM_SETRANGEMIN,FALSE,0);SendMessageW(bar,TBM_SETRANGEMAX,FALSE,steps);SendMessageW(bar,TBM_SETPOS,TRUE,(c.value-c.min)/std::max(1L,c.step));EnableWindow(bar,c.manual_supported&&!ui_recording&&!busy);
        }layout_controls();
    }
    void set_busy() { busy=true; {std::lock_guard<std::mutex> lock(mutex);shared.busy=true;} lock_controls(); }
    // 화면 잠금은 편의 장치다. 실제 명령/녹화 경계에서도 수동 상태와 녹화 여부를 다시 검증한다.
    void lock_controls() {
        const bool edit=!busy&&!ui_recording;
        for(int id:{CAM,MODE,REFRESH,PATH,BROWSE,PEAK})EnableWindow(get(id),edit);
        for(size_t i=0;i<shown_controls.size();++i)EnableWindow(GetDlgItem(panel,3000+static_cast<int>(i)),edit&&shown_controls[i].manual_supported);
        EnableWindow(get(START),edit&&ui_connected&&ui_manual);EnableWindow(get(STOP),(ui_recording&&!busy)||archiving.load());
        SetWindowTextW(get(STOP),archiving?L"변환 취소":L"녹화 중지");EnableWindow(get(ARCHIVE),edit);
        EnableWindow(get(SUMMARY),edit||!current_summary.empty());
        EnableWindow(get(INSPECT),edit||inspecting.load());SetWindowTextW(get(INSPECT),inspecting?L"점검 취소":L"기록 점검");
        for(int id:{EVENT_NAME,EVENT_DESC,DURATION,EVENT_ADD})EnableWindow(get(id),ui_recording&&!busy);
    }
    // 작업 스레드 전용: 이전 장비의 성공 설정을 보관하고 그래프를 닫은 뒤 새 목록을 게시한다.
    void refresh() {
        if(recorder.is_recording())return;remember_worker_controls();camera.close();received={};
        reset_preview();auto found=enumerate_cameras();std::lock_guard<std::mutex> lock(mutex);shared.devices=std::move(found);++shared.devices_rev;shared.connected=false;shared.controls.clear();++shared.controls_rev;shared.preview.release();++shared.serial;notify_preview();shared.status=shared.devices.empty()?"연결된 카메라가 없습니다. 연결 후 새로고침하세요.":"카메라와 촬영 모드를 선택하세요.";shared.busy=false;
    }
    // 같은 해상도/FPS라도 입력 형식과 100ns 간격이 다르면 다른 모드다. 저장 모드 소실은 화면에 알린다.
    void select_device() {
        const auto row=SendMessageW(get(CAM),CB_GETCURSEL,0,0);if(row<0||static_cast<size_t>(row)>=devices.size())return;
        auto& d=devices[static_cast<size_t>(row)];SendMessageW(get(MODE),CB_RESETCONTENT,0,0);int selected=0;
        bool matched=false;
        for(size_t i=0;i<d.modes.size();++i){const auto& m=d.modes[i];const auto label=std::to_wstring(m.width)+L" × "+std::to_wstring(m.height)+L"  @ "+number(m.fps,2)+L" FPS · "+wide(m.format);SendMessageW(get(MODE),CB_ADDSTRING,0,reinterpret_cast<LPARAM>(label.c_str()));if(!matched&&m.width==config.width&&m.height==config.height&&std::abs(m.fps-config.fps)<.01&&(config.input_format.empty()||m.format==config.input_format)&&(!config.frame_interval||m.frame_interval==config.frame_interval)){selected=static_cast<int>(i);matched=true;}}
        mode_notice=!matched&&d.id==config.camera_id?"저장된 촬영 모드가 없어 첫 지원 모드를 선택했습니다. ":"";
        capability_text=wide(d.capability_notes);TOOLINFOW tip{};tip.cbSize=sizeof(tip);tip.hwnd=window;tip.uId=reinterpret_cast<UINT_PTR>(get(MODE));tip.lpszText=capability_text.data();SendMessageW(mode_tooltip,TTM_UPDATETIPTEXTW,0,reinterpret_cast<LPARAM>(&tip));
        if(!d.modes.empty()){SendMessageW(get(MODE),CB_SETCURSEL,selected,0);select_mode();}else{post([this]{camera.close();status("장비가 지원 촬영 모드를 제공하지 않습니다. 전용 드라이버/SDK가 필요할 수 있습니다.");});}
    }
    // UI 선택값을 값으로 캡처해 작업 큐에 전달한다. 이전 장비의 미반영 설정을 먼저 저장한 후 연다.
    void select_mode() {
        auto d=SendMessageW(get(CAM),CB_GETCURSEL,0,0),m=SendMessageW(get(MODE),CB_GETCURSEL,0,0);
        if(d<0||m<0||static_cast<size_t>(d)>=devices.size()||static_cast<size_t>(m)>=devices[static_cast<size_t>(d)].modes.size())return;
        const auto device=devices[static_cast<size_t>(d)];const auto mode=device.modes[static_cast<size_t>(m)];
        config.camera_index=device.index;config.camera_id=device.id;config.camera_name=device.name;config.input_format=mode.format;config.frame_interval=mode.frame_interval;config.width=mode.width;config.height=mode.height;config.fps=mode.fps;set_busy();
        const auto notice=mode_notice;mode_notice.clear();save_preferences();
        post([this,device,mode,notice]{remember_worker_controls();const auto profile=worker_profiles[device.id];camera.close();worker_device_id=device.id;received={};active.fps=mode.fps;reset_preview();received_baseline=0;consumed_count=0;rate_since=Clock::now();last_frame=Clock::now();const bool ok=camera.open(device,mode);
            std::string failed;for(const auto& c:camera.controls()){const auto value=profile.find(c.key);if(value!=profile.end()&&c.manual_supported&&!camera.set_control(c.key,value->second))failed+=c.name+" ";}
            attach_preview_source();
            auto controls=camera.controls();const bool manual=ok&&camera.manual_ready();std::lock_guard<std::mutex> lock(mutex);shared.preview.release();++shared.serial;notify_preview();shared.connected=ok;shared.controls_device_id=device.id;shared.controls=controls;shared.control_updates[device.id]=controls;++shared.controls_rev;shared.status=notice+(ok?(manual?"카메라 연결됨 · 수동 옵션과 렌즈 초점을 조정하세요.":"수동 설정 확인 불가 · "+camera.manual_error()):camera.error());if(!failed.empty())shared.status="저장된 옵션 복원 실패: "+failed;shared.busy=false;shared.manual=manual;});
    }
    // 호출 UI 스레드는 main.cpp에서 COM STA로 초기화되어 있어야 한다.
    void choose_folder() {
        IFileDialog* dialog=nullptr;if(FAILED(CoCreateInstance(CLSID_FileOpenDialog,nullptr,CLSCTX_INPROC_SERVER,IID_PPV_ARGS(&dialog))))return;
        DWORD flags=0;dialog->GetOptions(&flags);dialog->SetOptions(flags|FOS_PICKFOLDERS|FOS_FORCEFILESYSTEM);dialog->SetTitle(L"녹화 저장 폴더 선택");
        if(SUCCEEDED(dialog->Show(window))){IShellItem* item=nullptr;if(SUCCEEDED(dialog->GetResult(&item))){PWSTR path=nullptr;if(SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH,&path))){SetWindowTextW(get(PATH),path);config.save_dir=utf8(path);save_preferences();CoTaskMemFree(path);}item->Release();}}dialog->Release();
    }
    // 마커는 원본 수집 미완료와 후처리 변환 대기를 구분한다. 검색/안내만 하며 자동 삭제하지 않는다.
    void check_incomplete(const std::string& directory) {
        if(directory.empty())return;std::error_code ec;unsigned count=0,pending=0;
        const auto root=fs::u8path(directory);
        if(fs::exists(root/"incomplete.marker",ec))++count;
        if(fs::exists(root/"archive-pending.marker",ec))++pending;
        for(fs::directory_iterator i(root,ec),end;!ec&&i!=end;i.increment(ec))if(i->is_directory(ec)){if(fs::exists(i->path()/"incomplete.marker",ec))++count;if(fs::exists(i->path()/"archive-pending.marker",ec))++pending;}
        std::lock_guard<std::mutex> lock(mutex);shared.recovery_notice=count?"미완료 녹화 "+std::to_string(count)+"개 · 기록 점검 필요":"";
        if(pending)shared.recovery_notice+=(count?" | ":"")+std::string("이전 녹화 변환 대기 ")+std::to_string(pending)+"개";
    }
    // 선택한 세션 또는 바로 아래 최신 세션 한 개를 읽기 전용 점검한다. 결과는 별도 보고서에 저장한다.
    void inspect_recordings() {
        const auto directory=utf8(field(get(PATH)));if(directory.empty())return;inspection_cancel=false;inspecting=true;set_busy();
        post([this,directory]{
            struct Finish { std::atomic<bool>& state; ~Finish(){state=false;} } finish{inspecting};
            status("녹화 파일과 로그를 점검하고 있습니다. 데이터 양에 따라 시간이 걸립니다.");
            const auto root=fs::u8path(directory);std::vector<fs::path> sessions;
            if(fs::exists(root/"blackbox.jsonl")||fs::exists(root/"incomplete.marker"))sessions.push_back(root);
            else for(const auto& item:fs::directory_iterator(root))if(item.is_directory()&&(fs::exists(item.path()/"blackbox.jsonl")||fs::exists(item.path()/"incomplete.marker")))sessions.push_back(item.path());
            std::sort(sessions.begin(),sessions.end(),std::greater<fs::path>());
            if(sessions.size()>1)sessions.resize(1);
            std::string result="선택한 세션 또는 폴더 안의 최신 세션을 점검했습니다. 원본 영상과 로그는 변경하지 않습니다.\n다른 세션은 해당 recording 폴더를 직접 선택하세요.\n";
            for(const auto& session:sessions){const auto r=Recorder::inspect_session(session,true,[this]{return inspection_cancel.load()||quit.load();});result+="\n"+session.filename().u8string()+"\n"+r.summary+"\n로그 프레임 "+std::to_string(r.logged_frames)+" / 확인된 영상 프레임 "+std::to_string(r.recovered_frames)+"\n보고서: "+r.report_path.u8string()+"\n";}
            if(sessions.empty())result+="\n선택한 폴더에 녹화 세션이 없습니다.";
            std::lock_guard<std::mutex> lock(mutex);if(!inspection_cancel)shared.inspection=std::move(result);shared.status=inspection_cancel?"기록 점검을 취소했습니다.":"기록 점검 완료";shared.busy=false;
        });
    }
    // native MJPG는 수신 콜백에서 바로 분기한다. FFmpeg 쓰기/로그가 늦어져도
    // 미리보기 공급은 계속되며, 카메라·Recorder API를 콜백에서 호출하지 않는다.
    void attach_preview_source() {
        const auto size=camera.source_size();std::uint64_t source_generation=0;
        {std::lock_guard<std::mutex> lock(preview_mutex);source_generation=++preview_source_generation;}
        callback_preview=camera.set_mjpg_preview_sink([this,size,source_generation](const cv::Mat& jpeg,CameraReceipt receipt){
            std::unique_lock<std::mutex> lock(preview_mutex,std::try_to_lock);
            if(!lock.owns_lock()||preview_quit||quit||source_generation!=preview_source_generation||receipt.steady<preview_accept_after)return;
            if(preview_pending)++preview_stats.replaced;
            preview_pending=PreviewJob{{},jpeg,{receipt.steady,receipt.unix_us},size,preview_peaking,preview_limit,preview_generation};
            preview_wake.notify_one();
        });
    }
    // 비-MJPG 입력/모의 카메라의 호환 경로. native MJPG는 이미 콜백이 게시했으므로
    // 저장 worker에서 중복 게시하지 않는다. 디코딩/피킹은 preview worker만 수행한다.
    // 처리 중 프레임 외에 최신 1개만 대기시킨다. 15 FPS 제한은 녹화 FIFO에 적용하지 않는다.
    void publish_preview(const cv::Mat& bgr,const cv::Mat& jpeg,FrameTime time,bool peaking) {
        if(callback_preview&&!jpeg.empty())return;
        std::lock_guard<std::mutex> lock(preview_mutex);
        if(preview_quit||quit)return;
        if(preview_pending)++preview_stats.replaced;
        preview_pending=PreviewJob{bgr,jpeg,time,received,peaking,std::clamp(active.preview_max_fps,1,15),preview_generation};
        preview_wake.notify_one();
    }
    std::uint64_t preview_generation_snapshot(){std::lock_guard<std::mutex> lock(preview_mutex);return preview_generation;}
    PreviewStats preview_statistics() {std::lock_guard<std::mutex> lock(preview_mutex);return preview_stats;}
    // 잠금 순서는 preview_mutex→mutex이다. 이전 모드/피킹의 처리 중 작업도 게시할 수 없게 한다.
    void reset_preview(bool allow_peaking=true) {
        std::lock_guard<std::mutex> lock(preview_mutex);++preview_generation;preview_pending.reset();
        preview_accept_after=Clock::now();preview_peaking=allow_peaking&&worker_peak&&!recorder.is_recording();preview_limit=std::clamp(active.preview_max_fps,1,15);
        std::lock_guard<std::mutex> state(mutex);shared.preview.release();++shared.serial;notify_preview();
    }
    void stop_preview_worker() {
        {std::lock_guard<std::mutex> lock(preview_mutex);preview_quit=true;preview_pending.reset();++preview_generation;}
        preview_wake.notify_all();if(preview_worker.joinable())preview_worker.join();
    }
    void preview_work() {
        PreviewTiming cadence;std::uint64_t generation=~std::uint64_t{};Clock::time_point next_work{};
        for(;;){
            PreviewJob job;
            {std::unique_lock<std::mutex> lock(preview_mutex);preview_wake.wait(lock,[this]{return preview_quit||preview_pending.has_value();});
             if(preview_quit)return;
             // 실제 작업 시작 간격에도 상한을 적용한다. 수신 시각 cadence의 허용오차나
             // 모드 세대 초기화가 짧은 15 FPS 초과 디코딩 burst를 만들지 않게 한다.
             preview_wake.wait_until(lock,next_work,[this]{return preview_quit;});
             if(preview_quit)return;if(!preview_pending)continue;job=std::move(*preview_pending);preview_pending.reset();}
            if(generation!=job.generation){generation=job.generation;cadence.reset();}
            if(!cadence.due(job.time.steady,job.fps)){std::lock_guard<std::mutex> lock(preview_mutex);++preview_stats.schedule_skipped;continue;}
            const auto began=Clock::now();next_work=began+std::chrono::ceil<Clock::duration>(std::chrono::duration<double>(1./job.fps));cv::Mat bgra;bool valid=false;
            try{
                if(preview_work_hook)preview_work_hook();
                cv::Mat source=job.bgr;
                if(!job.jpeg.empty()){int flags=cv::IMREAD_COLOR;if(job.source_size.width>2560)flags=cv::IMREAD_REDUCED_COLOR_4;else if(job.source_size.width>1280)flags=cv::IMREAD_REDUCED_COLOR_2;source=cv::imdecode(job.jpeg,flags|cv::IMREAD_IGNORE_ORIENTATION);}
                if(!source.empty()){
                    cv::Mat display;const double scale=std::min(1.,1280./source.cols);cv::resize(source,display,{},scale,scale,cv::INTER_AREA);
                    if(job.peaking){cv::Mat gray,edge;cv::cvtColor(display,gray,cv::COLOR_BGR2GRAY);cv::Canny(gray,edge,70,140);display.setTo(cv::Scalar(60,230,70),edge);}
                    cv::cvtColor(display,bgra,cv::COLOR_BGR2BGRA);valid=true;
                }
            }catch(const std::exception&){valid=false;}
            const double cost=std::chrono::duration<double,std::milli>(Clock::now()-began).count();
            std::lock_guard<std::mutex> lock(preview_mutex);preview_stats.work_ms+=cost;
            if(!valid){++preview_stats.errors;continue;}
            if(preview_quit||quit||job.generation!=preview_generation)continue;
            ++preview_stats.processed;
            std::lock_guard<std::mutex> state(mutex);shared.preview=std::move(bgra);++shared.serial;shared.size=job.source_size;notify_preview();
        }
    }
    static std::uint64_t counter_delta(std::uint64_t now,std::uint64_t before){return now>=before?now-before:0;}
    void reset_pipeline_costs(){
        capture_wait_ms=settings_snapshot_ms=write_total_ms=0;recorder_cost_baseline=recorder.performance_stats();
        preview_record_baseline=preview_statistics();cost_camera_baseline=camera.diagnostics();
        encoded_cost_baseline=recorder.frames_encoded();muxed_cost_baseline=recorder.frames_muxed();
    }
    void log_pipeline_costs(double seconds,const CameraDiagnostics& diagnostics){
        if(!recorder.is_recording())return;
        const auto cost=recorder.performance_stats();const auto preview=preview_statistics();
        const auto encoded=recorder.frames_encoded(),muxed=recorder.frames_muxed();
        std::ostringstream out;out<<"{\"timing_scope\":\"wall_clock_calls_not_gpu_time\",\"interval_seconds\":"<<seconds
            <<",\"preview_transport\":\"native_bitmap\",\"preview_max_fps\":"<<std::clamp(active.preview_max_fps,1,15)
            <<",\"capture_received\":"<<counter_delta(diagnostics.received_frames,cost_camera_baseline.received_frames)
            <<",\"queue_depth\":"<<diagnostics.queued_frames<<",\"capture_dropped\":"<<counter_delta(diagnostics.dropped_frames,cost_camera_baseline.dropped_frames)
            <<",\"queue_overflows\":"<<counter_delta(diagnostics.queue_overflows,cost_camera_baseline.queue_overflows)
            <<",\"frames_written\":"<<counter_delta(cost.frames,recorder_cost_baseline.frames)
            <<",\"encoder_reported_frames\":"<<counter_delta(encoded,encoded_cost_baseline)<<",\"muxed_frames\":"<<counter_delta(muxed,muxed_cost_baseline)
            <<",\"capture_wait_ms\":"<<capture_wait_ms<<",\"settings_snapshot_ms\":"<<settings_snapshot_ms<<",\"write_total_ms\":"<<write_total_ms
            <<",\"video_write_ms\":"<<std::max(0.,cost.video_write_ms-recorder_cost_baseline.video_write_ms)
            <<",\"qc_ms\":"<<std::max(0.,cost.qc_ms-recorder_cost_baseline.qc_ms)<<",\"log_write_ms\":"<<std::max(0.,cost.log_write_ms-recorder_cost_baseline.log_write_ms)
            <<",\"preview_processed\":"<<counter_delta(preview.processed,preview_record_baseline.processed)
            <<",\"preview_replaced\":"<<counter_delta(preview.replaced,preview_record_baseline.replaced)
            <<",\"preview_schedule_skipped\":"<<counter_delta(preview.schedule_skipped,preview_record_baseline.schedule_skipped)
            <<",\"preview_errors\":"<<counter_delta(preview.errors,preview_record_baseline.errors)
            <<",\"preview_work_ms\":"<<std::max(0.,preview.work_ms-preview_record_baseline.work_ms)<<",\"preview_pending_limit\":1}";
        recorder.log_event("pipeline_cost",out.str());recorder_cost_baseline=cost;preview_record_baseline=preview;cost_camera_baseline=diagnostics;
        encoded_cost_baseline=encoded;muxed_cost_baseline=muxed;capture_wait_ms=settings_snapshot_ms=write_total_ms=0;
    }
    // 지원 목록만 믿지 않고 선택 해상도의 실제 프레임으로 인코더를 열고 마감까지 시험한다.
    // AMF 후보가 실패하면 CPU 후보를 확인한다. 녹화 시작 뒤에는 인코더를 바꾸지 않는다.
    void preflight() {
        if(diagnostics_window)DestroyWindow(diagnostics_window);
        config.save_dir=utf8(field(get(PATH)));config.codec="H264";config.realtime_h264=true;config.segment_seconds=1800;config.auto_stop_threshold_percent=95;config.auto_exposure=config.auto_wb=config.auto_focus=false;
        if(config.save_dir.empty()){MessageBoxW(window,L"저장 폴더를 선택하세요.",L"녹화 준비",MB_OK|MB_ICONINFORMATION);return;}
        const auto settings=config;set_busy();
        post([this,settings]{
            pigrec_preflight::Report diagnostic_report;diagnostic_report.width=received.width;diagnostic_report.height=received.height;
            diagnostic_report.required_fps=settings.fps;diagnostic_report.target_bitrate_mbps=settings.target_bitrate_mbps;
            // 어떤 단계에서 종료되어도 임시 시험 자료를 지우기 전에 수집한 진단은 별도 위치에 남긴다.
            struct FinishDiagnostic {std::function<void()> finish;~FinishDiagnostic(){try{finish();}catch(...){}}};
            FinishDiagnostic finish_diagnostic{[this,&diagnostic_report]{
                reset_preview();
                if(!diagnostic_report.success&&diagnostic_report.error.empty())diagnostic_report.error="녹화 준비 시험이 취소되었습니다.";
                const auto saved=pigrec_preflight::save_report(diagnostic_report,preflight_diagnostics_directory);
                if((!diagnostic_report.success||!saved.success)&&!quit&&!close_requested){
                    const auto heading=diagnostic_report.success?"녹화 준비 시험은 통과했지만 진단 파일을 저장하지 못했습니다. 촬영 판정은 유지됩니다.":diagnostic_report.error;
                    const auto details=heading+"\n\n"+(saved.success?"진단 파일: "+saved.path.u8string():"진단 파일 저장 실패: "+saved.error);
                    std::lock_guard<std::mutex> lock(mutex);shared.preflight_error=details;shared.preflight_error_notice=true;
                }
            }};
            try {
            poll_power(true);
            if(!camera.is_open()||received.empty())throw std::runtime_error("카메라에서 영상이 수신되지 않았습니다.");
            if(!camera.manual_ready())throw std::runtime_error("수동 설정 확인 실패: "+camera.manual_error());
            preflight_result_json.clear();
            if(!camera.start_telemetry())throw std::runtime_error("수동 설정 감시를 시작하지 못했습니다: "+camera.error());
            struct TelemetryScope {CameraDevice& camera;~TelemetryScope(){camera.stop_telemetry();}} telemetry{camera};
            active=settings;if(!std::isfinite(active.fps)||active.fps<=0||active.fps>1000)throw std::runtime_error("Invalid frame rate");
            active.ffmpeg_executable=ffmpeg_path().u8string();fs::create_directories(fs::u8path(active.save_dir));const auto disk=volume(active.save_dir);
            if(disk.total<=0||disk.free/disk.total<=.05)throw std::runtime_error("선택한 저장 장치가 이미 95% 이상 사용 중입니다.");
            if(received.width%2||received.height%2)throw std::runtime_error("H.264 저장은 가로·세로가 짝수인 촬영 모드가 필요합니다.");
            check_incomplete(active.save_dir);
            const auto tmp=fs::u8path(active.save_dir)/(".pigrec-estimate-"+std::to_string(GetCurrentProcessId())+"-"+std::to_string(FrameTime::now().unix_us));
            if(!fs::create_directory(tmp))throw std::runtime_error("Cannot create a unique recording test directory");
            struct Temporary {fs::path path;~Temporary(){std::error_code ec;fs::remove_all(path,ec);}} temporary{tmp};
            const auto candidates=encoder_candidates(preferred_encoder);
            // 카메라 대기 시간을 뺀 write 시간만 재면 비동기 인코더 성능을 과대평가한다.
            // 실제 장면을 최대 128MiB 보관한 뒤 대기 없이 공급하여 open→마감 전체 시간을 잰다.
            struct Sample {cv::Mat frame,jpeg;};std::vector<Sample> samples;std::uint64_t sample_bytes=0;
            // 저속 모드도 10초 안에 24장을 요구하지 않도록 수집과 부하 시험 개수를 분리한다.
            const int target=std::clamp(static_cast<int>(std::ceil(active.fps*2)),24,90);
            const int collect_target=std::clamp(static_cast<int>(std::ceil(active.fps*2)),2,90);int captured=0;
            if(preflight_phase_hook)preflight_phase_hook("collect");
            status("실시간 H.264 시험용 장면 수집 중 · 미리보기를 유지합니다.");camera.discard_pending();
            const auto collect_until=Clock::now()+std::chrono::duration<double>(std::max(10.,(collect_target+2)/active.fps));
            while(captured<collect_target&&Clock::now()<collect_until&&!quit&&!close_requested){poll_power();cv::Mat frame,jpeg;
                if(camera.capture_recording(frame,jpeg)&&(!frame.empty()||!jpeg.empty())){
                    const auto receipt=camera.last_capture_time();received=camera.source_size();publish_preview(frame,jpeg,{receipt.steady,receipt.unix_us},worker_peak);
                    const auto bytes=frame.total()*frame.elemSize()+jpeg.total()*jpeg.elemSize();
                    if(sample_bytes+bytes<=128ULL*1024*1024){samples.push_back({frame.clone(),jpeg.clone()});sample_bytes+=bytes;}
                    ++captured;
                }
            }
            if(close_requested||quit)return;
            if(samples.empty())throw std::runtime_error("저장 환경 확인에 사용할 카메라 프레임을 받지 못했습니다.");
            std::string failures;double capacity=0;bool ready=false,capacity_headroom=false;std::uint64_t preflight_dropped=0;
            for(const auto& candidate:candidates){
                if(quit||close_requested)return;
                active.h264_encoder=candidate.first;active.h264_preset=candidate.second;
                status("실시간 H.264 저장 시험 중 · "+candidate.first);
                diagnostic_report.candidates.emplace_back();auto& candidate_report=diagnostic_report.candidates.back();
                candidate_report.encoder=candidate.first;candidate_report.preset=candidate.second;candidate_report.stage="throughput";candidate_report.state="cancelled";
                FinishDiagnostic candidate_diagnostic{[&]{candidate_report.logs=pigrec_preflight::collect_encoder_logs(tmp/fs::u8path(candidate.first));}};
                try{
                    if(preflight_phase_hook)preflight_phase_hook("throughput");
                    AppConfig sample_config=active;sample_config.save_dir=(tmp/fs::u8path(candidate.first)/"throughput").u8string();
                    Recorder sample;sample.set_progress_pulse([this]{preview_while_archiving();if(quit||close_requested)throw std::runtime_error("Recording test cancelled");});
                    const auto snapshot=camera.snapshot();const auto started=FrameTime::now();const auto begin=Clock::now();
                    if(!sample.start(sample_config,received,camera.backend(),camera.ranges(),snapshot,started))throw std::runtime_error(sample.error());
                    candidate_report.metrics["burst_start_ms"]=std::chrono::duration<double,std::milli>(Clock::now()-begin).count();
                    for(int n=0;n<target;++n){
                        if(close_requested||quit)return;const auto& item=samples[static_cast<size_t>(n)%samples.size()];
                        if(preflight_phase_hook)preflight_phase_hook("throughput_frame");
                        const auto us=static_cast<int64_t>(std::llround(n*1000000.0/active.fps));const FrameTime time{started.steady+std::chrono::microseconds(us),started.unix_us+us};
                        const auto write_begin=Clock::now();
                        if(!(item.jpeg.empty()?sample.write_frame(item.frame,time,snapshot):sample.write_jpeg(item.jpeg,time,snapshot)))throw std::runtime_error(sample.error());
                        if(n==0)candidate_report.metrics["burst_first_write_ms"]=std::chrono::duration<double,std::milli>(Clock::now()-write_begin).count();
                    }
                    const auto finish_begin=Clock::now();
                    if(!sample.stop())throw std::runtime_error(sample.error());
                    candidate_report.metrics["burst_finish_ms"]=std::chrono::duration<double,std::milli>(Clock::now()-finish_begin).count();
                    const auto seconds=std::chrono::duration<double>(Clock::now()-begin).count();capacity=seconds>0?target/seconds:0;
                    capacity_headroom=capacity>=active.fps*1.05;
                    candidate_report.metrics["capacity_fps"]=capacity;candidate_report.metrics["capacity_headroom"]=capacity_headroom?1.:0.;
                    candidate_report.metrics["burst_seconds"]=seconds;candidate_report.metrics["burst_frames"]=target;
                    if(close_requested||quit)return;
                    // 누락/FPS/대기열/지연은 참고 수치다. 수동 상태 확인, 입력 수신,
                    // 파일 쓰기·마감의 실패는 계속 녹화 시작을 막는다.
                    candidate_report.stage="paced";
                    if(preflight_phase_hook)preflight_phase_hook("paced");
                    status("실제 촬영 속도로 저장·미리보기·프레임 누락을 확인하고 있습니다.");
                    Recorder paced;sample_config.save_dir=(tmp/fs::u8path(candidate.first)/"paced").u8string();
                    paced.set_progress_pulse([this]{poll_power();if(quit||close_requested)throw std::runtime_error("Recording test cancelled");});
                    auto observed=camera.snapshot();if(!settings_manual_verified(observed))throw std::runtime_error("수동 설정 확인 실패: "+manual_verification_error(observed));
                    if(!paced.start(sample_config,received,camera.backend(),camera.ranges(),observed))throw std::runtime_error(paced.error());
                    camera.discard_pending();reset_preview(false);const auto before=camera.diagnostics();const auto preview_before=preview_statistics();
                    const auto paced_begin=Clock::now();
                    const auto deadline=paced_begin+std::chrono::duration<double>(preflight_duration_seconds+std::max(3.,3./active.fps));
                    int paced_frames=0;double maximum_age_ms=0,last_age_ms=0,late_maximum_age_ms=0;
                    const double receipt_age_limit_ms=std::max(250.,3000./active.fps);
                    const auto queue_limit=static_cast<std::uint64_t>(std::clamp(static_cast<int>(std::ceil(active.fps*.1)),2,6));
                    const auto pending_limit=static_cast<std::uint64_t>(std::ceil(active.fps*1.5))+1;
                    const double muxed_stall_limit=std::max(2.,3./active.fps);
                    auto last_muxed_growth=paced_begin;std::uint64_t previous_muxed=0,maximum_queue=before.queued_frames;
                    candidate_report.metrics["paced_target_seconds"]=preflight_duration_seconds;
                    candidate_report.metrics["capture_loss_blocks_start"]=0;candidate_report.metrics["performance_blocks_start"]=0;
                    candidate_report.metrics["receipt_age_limit_ms"]=receipt_age_limit_ms;candidate_report.metrics["queue_limit"]=static_cast<double>(queue_limit);
                    candidate_report.metrics["pending_muxed_limit"]=static_cast<double>(pending_limit);candidate_report.metrics["muxed_stall_limit_seconds"]=muxed_stall_limit;
                    candidate_report.metrics["starting_queue_depth"]=static_cast<double>(before.queued_frames);
                    while(Clock::now()<deadline&&!quit&&!close_requested){
                        poll_power();cv::Mat frame,jpeg;
                        if(camera.capture_recording(frame,jpeg)&&(!frame.empty()||!jpeg.empty())){
                            const auto receipt=camera.last_capture_time();const FrameTime frame_time{receipt.steady,receipt.unix_us};
                            observed=camera.snapshot();const auto age=settings_observation_age_us(observed);
                            if(!settings_manual_verified(observed)||!age||*age>1000000)throw std::runtime_error("실시간 시험 중 수동 설정 관측이 유효하지 않습니다.");
                            if(preflight_phase_hook)preflight_phase_hook("paced_frame");
                            if(!(jpeg.empty()?paced.write_frame(frame,frame_time,observed):paced.write_jpeg(jpeg,frame_time,observed)))throw std::runtime_error(paced.error());
                            ++paced_frames;publish_preview(frame,jpeg,frame_time,false);
                            last_age_ms=std::max(0.,std::chrono::duration<double,std::milli>(Clock::now()-receipt.steady).count());maximum_age_ms=std::max(maximum_age_ms,last_age_ms);
                            if(std::chrono::duration<double>(Clock::now()-paced_begin).count()>=preflight_duration_seconds/2)late_maximum_age_ms=std::max(late_maximum_age_ms,last_age_ms);
                        }
                        if(!paced.poll_encoder())throw std::runtime_error(paced.error());
                        const auto diagnostic=camera.diagnostics();
                        maximum_queue=std::max(maximum_queue,static_cast<std::uint64_t>(diagnostic.queued_frames));
                        const auto now=Clock::now();const auto muxed=static_cast<std::uint64_t>(paced.frames_muxed());if(muxed>previous_muxed){previous_muxed=muxed;last_muxed_growth=now;}
                        candidate_report.metrics["paced_frames"]=paced_frames;candidate_report.metrics["capture_dropped"]=static_cast<double>(counter_delta(diagnostic.dropped_frames,before.dropped_frames));
                        candidate_report.metrics["queue_overflows"]=static_cast<double>(counter_delta(diagnostic.queue_overflows,before.queue_overflows));
                        candidate_report.metrics["invalid_buffers"]=static_cast<double>(counter_delta(diagnostic.invalid_buffers,before.invalid_buffers));
                        candidate_report.metrics["copy_failures"]=static_cast<double>(counter_delta(diagnostic.copy_failures,before.copy_failures));
                        candidate_report.metrics["decode_failures"]=static_cast<double>(counter_delta(diagnostic.decode_failures,before.decode_failures));
                        candidate_report.metrics["ending_queue_depth"]=static_cast<double>(diagnostic.queued_frames);candidate_report.metrics["maximum_queue_depth"]=static_cast<double>(maximum_queue);
                        candidate_report.metrics["max_receipt_age_ms"]=maximum_age_ms;candidate_report.metrics["ending_receipt_age_ms"]=last_age_ms;
                        candidate_report.metrics["late_max_receipt_age_ms"]=late_maximum_age_ms;candidate_report.metrics["live_muxed_frames_before_stop"]=static_cast<double>(muxed);
                        // 수신 누락·큐 초과를 기록하되 예외로 바꾸지 않는다. 목표 FPS에 따른
                        // 필수 프레임 수도 두지 않아 낮은 처리율이 같은 시작 차단으로 재등장하지 않는다.
                        const double elapsed=std::chrono::duration<double>(Clock::now()-paced_begin).count();
                        if(paced_frames>0&&elapsed>=preflight_duration_seconds)break;
                    }
                    if(quit||close_requested)return;
                    const auto after=camera.diagnostics();const double paced_seconds=std::chrono::duration<double>(Clock::now()-paced_begin).count();
                    const auto input_count=counter_delta(after.received_frames,before.received_frames);
                    const auto live_muxed=paced.frames_muxed();const auto pending_muxed=counter_delta(static_cast<std::uint64_t>(paced_frames),live_muxed);
                    const auto muxed_growth_age=std::chrono::duration<double>(Clock::now()-last_muxed_growth).count();
                    candidate_report.metrics["paced_seconds"]=paced_seconds;candidate_report.metrics["camera_received"]=static_cast<double>(input_count);
                    candidate_report.metrics["input_fps"]=paced_seconds>0?input_count/paced_seconds:0;candidate_report.metrics["write_fps"]=paced_seconds>0?paced_frames/paced_seconds:0;
                    candidate_report.metrics["pending_muxed_frames"]=static_cast<double>(pending_muxed);candidate_report.metrics["last_muxed_growth_age_seconds"]=muxed_growth_age;
                    if(paced_frames==0)throw std::runtime_error("저장 환경 확인 중 기록할 카메라 프레임을 받지 못했습니다.");
                    const auto capture_dropped=counter_delta(after.dropped_frames,before.dropped_frames);
                    const auto queue_overflows=counter_delta(after.queue_overflows,before.queue_overflows);
                    const auto invalid_buffers=counter_delta(after.invalid_buffers,before.invalid_buffers);
                    const auto copy_failures=counter_delta(after.copy_failures,before.copy_failures);
                    const auto decode_failures=counter_delta(after.decode_failures,before.decode_failures);
                    candidate_report.metrics["capture_dropped"]=static_cast<double>(capture_dropped);
                    candidate_report.metrics["queue_overflows"]=static_cast<double>(queue_overflows);
                    candidate_report.metrics["invalid_buffers"]=static_cast<double>(invalid_buffers);
                    candidate_report.metrics["copy_failures"]=static_cast<double>(copy_failures);
                    candidate_report.metrics["decode_failures"]=static_cast<double>(decode_failures);
                    candidate_report.metrics["ending_queue_depth"]=static_cast<double>(after.queued_frames);
                    const auto costs=paced.performance_stats();const auto preview_after=preview_statistics();candidate_report.stage="finalizing";
                    candidate_report.metrics["preview_processed"]=static_cast<double>(counter_delta(preview_after.processed,preview_before.processed));
                    candidate_report.metrics["preview_replaced"]=static_cast<double>(counter_delta(preview_after.replaced,preview_before.replaced));
                    candidate_report.metrics["preview_work_ms"]=std::max(0.,preview_after.work_ms-preview_before.work_ms);
                    candidate_report.metrics["video_write_ms"]=costs.video_write_ms;candidate_report.metrics["qc_ms"]=costs.qc_ms;candidate_report.metrics["log_write_ms"]=costs.log_write_ms;
                    if(!paced.stop())throw std::runtime_error(paced.error());
                    candidate_report.metrics["frames_encoded_after_stop"]=static_cast<double>(paced.frames_encoded());candidate_report.metrics["frames_muxed_after_stop"]=static_cast<double>(paced.frames_muxed());
                    if(paced.frames_encoded()!=paced_frames||paced.frames_muxed()!=paced_frames)throw std::runtime_error("시험 마감 후 입력·인코더·MKV 프레임 수가 일치하지 않습니다.");
                    std::ostringstream report;report<<"{\"schema_version\":3,\"capacity_fps\":"<<capacity<<",\"required_fps\":"<<active.fps
                        <<",\"capacity_headroom\":"<<(capacity_headroom?"true":"false")<<",\"capacity_gate\":\"advisory\",\"performance_gate\":\"advisory\",\"capture_loss_blocks_start\":false,\"decision_basis\":\"file_finalization_and_manual_settings\""
                        <<",\"paced_seconds\":"<<paced_seconds<<",\"paced_frames\":"<<paced_frames<<",\"camera_received\":"<<input_count
                        <<",\"capture_dropped\":"<<capture_dropped<<",\"queue_overflows\":"<<queue_overflows
                        <<",\"invalid_buffers\":"<<invalid_buffers<<",\"copy_failures\":"<<copy_failures<<",\"decode_failures\":"<<decode_failures
                        <<",\"ending_queue_depth\":"<<after.queued_frames
                        <<",\"live_muxed_frames_before_stop\":"<<live_muxed<<",\"manual_telemetry\":true,\"preview_parallel\":true"
                        <<",\"preview_transport\":\"native_bitmap\",\"preview_uses_recording_h264\":false"
                        <<",\"preview_max_fps\":"<<std::clamp(active.preview_max_fps,1,15)
                        <<",\"max_receipt_age_ms\":"<<maximum_age_ms<<",\"video_write_ms\":"<<costs.video_write_ms<<",\"qc_ms\":"<<costs.qc_ms<<",\"log_write_ms\":"<<costs.log_write_ms
                        <<",\"starting_queue_depth\":"<<before.queued_frames<<",\"maximum_queue_depth\":"<<maximum_queue<<",\"queue_limit\":"<<queue_limit
                        <<",\"receipt_age_limit_ms\":"<<receipt_age_limit_ms<<",\"ending_receipt_age_ms\":"<<last_age_ms<<",\"late_max_receipt_age_ms\":"<<late_maximum_age_ms
                        <<",\"pending_muxed_frames\":"<<pending_muxed<<",\"pending_muxed_limit\":"<<pending_limit<<",\"last_muxed_growth_age_seconds\":"<<muxed_growth_age
                        <<",\"frames_encoded_after_stop\":"<<paced.frames_encoded()<<",\"frames_muxed_after_stop\":"<<paced.frames_muxed()
                        <<",\"preview_processed\":"<<counter_delta(preview_after.processed,preview_before.processed)<<",\"preview_replaced\":"<<counter_delta(preview_after.replaced,preview_before.replaced)
                        <<",\"preview_work_ms\":"<<std::max(0.,preview_after.work_ms-preview_before.work_ms)<<",\"timing_scope\":\"wall_clock_calls_not_gpu_time\"}";
                    preflight_result_json=report.str();preflight_dropped=capture_dropped;candidate_report.state="passed";candidate_report.stage="complete";if(preflight_phase_hook)preflight_phase_hook("complete");ready=true;break;
                }catch(const std::exception& error){candidate_report.state="failed";candidate_report.error=error.what();failures+=candidate.first+": "+error.what()+"\n";}
            }
            if(close_requested||quit)return;if(!ready)throw std::runtime_error("현재 촬영 모드의 실시간 H.264 저장 시험을 통과하지 못했습니다.\n"+failures);
            // 짧은 장면의 실제 압축량은 하루 영상량을 과소 추정할 수 있어 목표 비트레이트로 안내한다.
            const double archive_day=active.target_bitrate_mbps*1000000.0/8*86400.;
            diagnostic_report.success=true;
            std::lock_guard<std::mutex> lock(mutex);estimated_bytes=archive_day;shared.disk=volume(active.save_dir);shared.estimate=archive_day;shared.source_estimate=0;shared.archive_estimate=archive_day;shared.archive_fps=capacity;shared.processing_fps=capacity;shared.capacity_headroom=capacity_headroom;shared.preflight_dropped=preflight_dropped;shared.encoder=active.h264_encoder;shared.directory=active.save_dir;shared.preflight=true;shared.busy=false;
            }catch(const std::exception& error){diagnostic_report.success=false;diagnostic_report.error=error.what();throw;}
        });
    }
    // 용량 확인은 UI 스레드의 모달 창이다. 확인 후 작업 스레드에서 수동 상태·감시·시작 경계를 재검증한다.
    // 종료 요청과 용량 계산 완료가 겹쳐도 새 녹화를 시작하지 않는다.
    void confirm(const Shared& s) {
        if(closing||close_requested)return;
        auto text=L"현재 선택된 저장 폴더\n"+wide(s.directory)+L"\n\n전체 용량: "+bytes(s.disk.total)+L"\n남은 용량: "+bytes(s.disk.free)+L"\n사용 가능한 용량: "+bytes(s.disk.available)+L"\n\n저장: 촬영 중 H.264 직접 압축 · 목표 "+std::to_wstring(config.target_bitrate_mbps)+L" Mbps\n인코더: "+wide(s.encoder)+L"\n분할: 녹화 시작 기준 1시간 폴더 / 30분 영상\n24시간 영상 예상: "+bytes(s.archive_estimate)+L" + 촬영 기록\n실제 용량은 장면과 인코더에 따라 달라집니다.\n\n녹화 중 최종 MKV를 직접 작성합니다.\n종료 후 전체 영상을 다시 인코딩하지 않고 파일을 마감합니다.\n마감 시 인코더 출력과 MKV 구조의 프레임 수를 확인합니다.\n전체 디코딩·프레임 시간 검사는 '기록 점검'에서 별도로 실행합니다.\n손실 압축으로 사라진 픽셀 정보는 복원할 수 없습니다.\n\n저장 장치 사용률 95% 또는 마감 여유 부족 시 자동 중지합니다.\n촬영 중 옵션 변경은 불가능합니다.";
        if(s.estimate>s.disk.available)text+=L"\n\n주의: 24시간 예상 용량이 사용 가능한 공간보다 큽니다.";
        text+=L"\n초기화·마감을 포함한 짧은 시험: "+number(s.processing_fps)+L" FPS (참고값)\n저장 환경 확인: 수동 설정 · MKV 파일 생성 및 마감 확인\n준비 검사에서 관측한 수신 누락: "+std::to_wstring(s.preflight_dropped)+L"프레임\n누락·낮은 FPS·처리 지연 수치는 참고값이며 녹화 시작을 차단하지 않습니다.";
        if(!s.capacity_headroom)text+=L"\n\n처리 여유 참고: 짧은 시험에서 목표 FPS 대비 5% 여유를 확인하지 못했습니다.\n녹화는 시작할 수 있으며 촬영 해상도·FPS·옵션은 사용자가 선택한 값을 유지합니다.";
        TASKDIALOG_BUTTON buttons[]={{100,L"녹화 시작"}};TASKDIALOGCONFIG td{};td.cbSize=sizeof(td);td.hwndParent=window;td.dwFlags=TDF_SIZE_TO_CONTENT;td.dwCommonButtons=TDCBF_CANCEL_BUTTON;td.pszWindowTitle=L"녹화 전 저장 공간 확인";td.pszMainInstruction=L"녹화를 시작할 준비가 되었습니다";td.pszContent=text.c_str();td.cButtons=1;td.pButtons=buttons;td.nDefaultButton=100;int selected=0;TaskDialogIndirect(&td,&selected,nullptr,nullptr);
        busy=false;
        if(selected==100){if(summary_window)DestroyWindow(summary_window);current_summary.clear();set_busy();post([this]{
            if(close_requested||quit)return;
            if(!camera.manual_ready())throw std::runtime_error("Manual settings are not confirmed");
            if(!camera.start_telemetry())throw std::runtime_error("수동 설정 감시를 시작하지 못했습니다: "+camera.error());
            if(!recorder.start(active,received,camera.backend(),camera.ranges(),camera.snapshot()))throw std::runtime_error(recorder.error());
            recording_session_open=true;
            latest_session=power_session=recorder.session_directory();
            camera.discard_pending();reset_preview();received_baseline=camera.diagnostics().received_frames;consumed_count=0;
            previous_loss=camera.diagnostics();reset_pipeline_costs();keep_awake(true);
            record_power("power_status_at_start",pigrec_power::status_json(power_snapshot));
            record_since=rate_since=Clock::now();rate_frames=0;dropped=camera.dropped_frames();waiting=false;
            recorder.log_event("preflight_result",preflight_result_json);
            recorder.log_event("preview_pipeline","{\"transport\":\"native_bitmap\",\"preview_decode_thread\":true,\"preview_uses_recording_h264\":false,\"preview_max_fps\":"+std::to_string(std::clamp(active.preview_max_fps,1,15))+",\"preview_failure_stops_recording\":false,\"event_clock\":\"host_receipt\"}");
            recorder.log_event("storage_estimate","estimated_24h_bytes="+std::to_string(estimated_bytes)+"; target-bitrate estimate; actual size is scene-dependent; excludes recording logs");
            std::lock_guard<std::mutex> lock(mutex);shared.summary_text.clear();shared.summary_error.clear();shared.recording=true;shared.recording_fps=0;shared.status="H.264 직접 녹화 중 · "+active.h264_encoder+" · 1시간 폴더 / 30분 영상 · 촬영 옵션 잠금";shared.busy=false;
        });save_preferences();}else status("녹화 준비를 취소했습니다. 설정을 확인한 뒤 다시 준비하세요.");lock_controls();
    }
    // 등록 버튼을 누른 UI 시각을 캡처한다. 큐 처리 지연만큼 이벤트 시작이 뒤로 밀리면 안 된다.
    // 유효 구간은 등록 이후이며 실제 저장 프레임/분할 파일 매핑은 Recorder가 담당한다.
    void add_event() {
        auto title=utf8(field(get(EVENT_NAME))),desc=utf8(field(get(EVENT_DESC)));double duration=0;
        try{size_t used=0;const auto text=field(get(DURATION));duration=std::stod(text,&used);if(used!=text.size())duration=0;}catch(...){}
        if(title.empty()||!std::isfinite(duration)||duration<1||duration>86400){MessageBoxW(window,L"이벤트명과 1~86400초의 유효 시간을 입력하세요.",L"이벤트",MB_OK);return;}
        const auto registered=FrameTime::now();post([this,title,desc,duration,registered]{if(!recorder.add_event(title,desc,duration,registered)){status("이벤트를 등록하지 못했습니다. 입력값 또는 활성 이벤트 수를 확인하세요.");return;}
            const auto epoch=static_cast<time_t>(registered.unix_us/1000000);tm local{};localtime_s(&local,&epoch);char stamp[40]{};std::strftime(stamp,sizeof(stamp),"%Y-%m-%d %H:%M:%S",&local);
            std::lock_guard<std::mutex> lock(mutex);shared.status="이벤트 등록됨: "+title+" · 저장 프레임 구간을 기록합니다.";++shared.event_ack;shared.events.push_back(std::string(stamp)+" · "+title+" · "+std::to_string(static_cast<int>(duration))+"초\n"+desc);if(shared.events.size()>100)shared.events.erase(shared.events.begin());});
    }
    // native MJPG 화면은 장치 콜백이 독립 공급한다. 이 호출은 대기 FIFO를 비우고
    // 비-MJPG 호환 경로의 화면을 갱신하며, 후자는 변환 진행 콜백 주기에 영향을 받는다.
    void preview_while_archiving() {
        poll_power();
        if(!camera.is_open()||quit||close_requested)return;
        cv::Mat frame,jpeg;if(camera.capture_latest(frame,jpeg)&&(!frame.empty()||!jpeg.empty())){
            const auto receipt=camera.last_capture_time();received=camera.source_size();publish_preview(frame,jpeg,{receipt.steady,receipt.unix_us},worker_peak);last_frame=Clock::now();}
    }
    // 원본 수집이 끝난 세션의 후처리. 취소/공간 부족이면 원본과 대기 마커를 남겨 재개할 수 있게 한다.
    void archive_session(const fs::path& session) {
        archive_cancel=false;archiving=true;
        struct Finished {std::atomic<bool>& flag;~Finished(){flag=false;}} finished{archiving};
        {std::lock_guard<std::mutex> lock(mutex);shared.busy=true;shared.recording=false;shared.recording_fps=0;shared.status="촬영 완료 · H.264 변환 준비 중";}
        latest_session=power_session=session;keep_awake(true);
        // 런타임 파일이 사라진 경우에도 요약과 전원 요청 해제를 건너뛰지 않는다.
        LosslessArchiveResult result;
        try{result=archive_recording_session(session,ffmpeg_path(),[this]{poll_power();return archive_cancel.load()||quit.load()||close_requested.load();},[this](const LosslessArchiveProgress& progress){
            preview_while_archiving();status("H.264 변환·검증 중 · "+std::to_string(progress.segment_index)+"/"+std::to_string(progress.segment_count)+" 파일 · "+archive_phase(progress.phase)+" · "+std::to_string(progress.frames_done)+"프레임 처리");});}
        catch(const std::exception& error){result.error=error.what();}
        update_summary(session,true);keep_awake(false);power_session.clear();
        check_incomplete(session.parent_path().u8string());
        std::lock_guard<std::mutex> lock(mutex);shared.busy=false;shared.status=result.success?"H.264 완료 · "+std::to_string(result.frames_verified)+"프레임·시간 검증 완료":"원본 보존 · H.264 변환 "+std::string(result.cancelled?"취소":"보류")+" · 공간·오류 확인 후 재개: "+result.error;
    }
    // 정상 마감된 변환 대기 세션 중 최신 것을 선택한다. 대기가 없으면 최신 세션을 재검증한다.
    void resume_archive() {
        const auto directory=utf8(field(get(PATH)));if(directory.empty())return;set_busy();
        post([this,directory]{const auto root=fs::u8path(directory);std::vector<fs::path> sessions;
            if(fs::exists(root/"blackbox.jsonl"))sessions.push_back(root);
            else for(const auto& item:fs::directory_iterator(root))if(item.is_directory()&&fs::exists(item.path()/"blackbox.jsonl"))sessions.push_back(item.path());
            if(sessions.empty())throw std::runtime_error("변환할 recording 세션 폴더가 없습니다.");
            std::sort(sessions.begin(),sessions.end(),std::greater<fs::path>());const auto pending=std::find_if(sessions.begin(),sessions.end(),[](const auto& session){return fs::exists(session/"archive-pending.marker")&&!fs::exists(session/"incomplete.marker");});archive_session(pending==sessions.end()?sessions.front():*pending);});
    }
    // 직접 H.264/로그 마감 → 옵션 감시 종료 → 경량 요약. 구형 staging 경로만 후처리를 유지한다.
    void stop_recording(const std::string& reason) {
        recording_session_open=false;
        log_pipeline_costs(std::max(0.001,std::chrono::duration<double>(Clock::now()-rate_since).count()),camera.diagnostics());
        record_capture_losses();recorder.log_event("stop_requested",reason);const bool ok=recorder.stop();camera.stop_telemetry();reset_preview();
        update_summary(recorder.session_directory(),false);
        {std::lock_guard<std::mutex> lock(mutex);shared.recording=false;shared.busy=false;shared.recording_fps=0;shared.status=ok?(recorder.direct_h264()?"H.264 파일 마감 완료 · ":"원본 수집 종료 · ")+reason:"녹화 종료 오류: "+recorder.error();}
        if(ok&&!recorder.direct_h264()&&recorder.frames_written()>0&&(active.codec=="H264"||active.codec=="H264_LOSSLESS")&&!close_requested&&!quit){archive_session(recorder.session_directory());std::lock_guard<std::mutex> lock(mutex);shared.status=reason+" | "+shared.status;}
        else{keep_awake(false);power_session.clear();std::lock_guard<std::mutex> lock(mutex);shared.summary_notice=true;}
    }
    // 단일 MTA 작업 루프가 명령 처리·캡처·저장·후처리를 소유한다.
    // DirectShow 콜백과 옵션 감시 스레드는 camera.cpp 내부에 별도로 존재한다.
    void work() {
        CoInitializeEx(nullptr,COINIT_MULTITHREADED);
        while(!quit){
            try{
                poll_power();
                std::function<void()> command;
                {std::lock_guard<std::mutex> lock(mutex);if(!commands.empty()){command=std::move(commands.front());commands.pop_front();}}
                if(command)command();
                if(quit)break;
                if(recording_session_open&&!recorder.is_recording())stop_recording(recorder.error().empty()?"수집 기록이 종료되었습니다.":recorder.error());
                if(!camera.is_open()&&recorder.is_recording())stop_recording("카메라 연결 종료: "+camera.error());
                if(!camera.is_open()){if(!received.empty()){received={};reset_preview();}std::unique_lock<std::mutex> lock(mutex);shared.connected=false;if(!shared.preview.empty()){shared.preview.release();++shared.serial;notify_preview();}wake.wait_for(lock,std::chrono::milliseconds(100),[this]{return quit||!commands.empty();});continue;}
                if(recorder.is_recording()&&Clock::now()>=next_disk){next_disk=Clock::now()+std::chrono::milliseconds(500);if(!recorder.check_storage()){stop_recording(recorder.error());continue;}}
                const bool was_recording=recorder.is_recording();const auto capture_begin=Clock::now();const auto frame_generation=preview_generation_snapshot();cv::Mat frame,jpeg;
                const bool got=(was_recording?camera.capture_recording(frame,jpeg):camera.capture_latest(frame,jpeg))&&(!frame.empty()||!jpeg.empty());
                if(was_recording)capture_wait_ms+=std::chrono::duration<double,std::milli>(Clock::now()-capture_begin).count();
                const auto receipt=camera.last_capture_time();FrameTime time{receipt.steady,receipt.unix_us};
                if(was_recording){while(true){std::function<void()> pending;{std::lock_guard<std::mutex> lock(mutex);if(commands.empty())break;pending=std::move(commands.front());commands.pop_front();}pending();}}
                if(got){++consumed_count;last_frame=Clock::now();received=camera.source_size();if(waiting&&!recorder.is_recording()){waiting=false;status("카메라 영상 수신 중");}
                    if(recorder.is_recording()){
                        if(waiting){recorder.log_event("capture_resumed","Frames resumed after an input gap");waiting=false;}
                        record_capture_losses();
                        // 최근 완료된 비동기 조회를 기록한다. 값 불명/변경 또는 단조 시계 기준 1초 초과면 저장 전에 중지한다.
                        const auto settings_begin=Clock::now();const auto settings=camera.snapshot();
                        settings_snapshot_ms+=std::chrono::duration<double,std::milli>(Clock::now()-settings_begin).count();
                        const auto age=settings_observation_age_us(settings);
                        if(!settings_manual_verified(settings)||!age||*age>1000000){stop_recording(!age||*age>1000000?"촬영 옵션 조회가 1초 이상 갱신되지 않아 녹화를 중지했습니다.":"수동 설정 확인 실패: "+manual_verification_error(settings));std::lock_guard<std::mutex> lock(mutex);shared.manual=false;}
                        else{const auto write_begin=Clock::now();const bool written=jpeg.empty()?recorder.write_frame(frame,time,settings):recorder.write_jpeg(jpeg,time,settings);
                            write_total_ms+=std::chrono::duration<double,std::milli>(Clock::now()-write_begin).count();if(!written)stop_recording(recorder.error());}
                    }
                    // 캡처 직후 처리한 중지/모드 명령이 세대를 바꾸면 이전 입력도 새 세대에 게시하지 않는다.
                    if(frame_generation==preview_generation_snapshot())publish_preview(frame,jpeg,time,worker_peak&&!recorder.is_recording());
                }else if(!waiting&&std::chrono::duration<double>(Clock::now()-last_frame).count()>std::max(1.,3./std::max(0.1,active.fps))){waiting=true;reset_preview();if(recorder.is_recording())recorder.log_event("capture_gap","No frame received within expected interval");std::lock_guard<std::mutex> lock(mutex);shared.preview.release();++shared.serial;notify_preview();shared.status="영상 수신 대기 · 이 구간은 녹화되지 않습니다.";}
                if(recorder.is_recording()&&!recorder.poll_encoder())stop_recording(recorder.error());
                const auto now=Clock::now();const double dt=std::chrono::duration<double>(now-rate_since).count();
                if(dt>=1.){
                    const auto n=recorder.frames_muxed();const auto diagnostics=camera.diagnostics();const auto preview=preview_statistics();
                    log_pipeline_costs(dt,diagnostics);
                    const auto preview_count=counter_delta(preview.processed,preview_rate_baseline.processed);
                    std::lock_guard<std::mutex> lock(mutex);shared.capture_fps=(diagnostics.received_frames-received_baseline)/dt;shared.consumed_fps=consumed_count/dt;
                    shared.preview_ms=preview_count?(preview.work_ms-preview_rate_baseline.work_ms)/preview_count:0;shared.dropped=diagnostics.dropped_frames;
                    received_baseline=diagnostics.received_frames;consumed_count=0;preview_rate_baseline=preview;shared.recording=recorder.is_recording();
                    shared.recording_fps=shared.recording?counter_delta(n,rate_frames)/dt:0;shared.frames=n;
                    shared.elapsed=shared.recording?std::chrono::duration<double>(now-record_since).count():shared.elapsed;rate_frames=n;rate_since=now;
                }
            }catch(const std::exception& e){if(recording_session_open||recorder.is_recording())stop_recording(e.what());else{camera.stop_telemetry();if(awake.status().requested||awake.status().active)keep_awake(false);if(!power_session.empty())update_summary(power_session,true);power_session.clear();}std::lock_guard<std::mutex> lock(mutex);shared.status="오류: "+std::string(e.what());shared.busy=false;shared.recording=recorder.is_recording();}
        }
        if(recording_session_open||recorder.is_recording())stop_recording("프로그램 종료");awake.end();camera.close();CoUninitialize();
    }
    // 화면 갱신 알림도 하나만 대기시켜 250ms 상태 타이머와 별개로 최신 화면을 그린다.
    void notify_preview() { if(!preview_notice.exchange(true))PostMessageW(window,WM_APP+1,0,0); }
    // 알림은 한 개만 대기시키고 최신 프레임을 가져온다. 느린 UI 때문에 오래된 화면 메시지가 쌓이지 않게 한다.
    void present_preview() {
        {std::lock_guard<std::mutex> lock(mutex);shown_serial=shared.serial;shown=shared.preview;preview_notice=false;}
        InvalidateRect(get(PREVIEW),nullptr,FALSE);UpdateWindow(get(PREVIEW));
    }
    // 250ms 주기의 상태/설정 반영. 미리보기 자체는 WM_APP 알림으로 즉시 갱신하여 이 주기에 묶지 않는다.
    void tick() {
        Shared s;{std::lock_guard<std::mutex> lock(mutex);s=shared;shared.preflight=false;shared.inspection.clear();shared.control_updates.clear();shared.summary_notice=false;shared.preflight_error_notice=false;}
        const bool alert_changed=current_power_alert!=s.power_alert;
        current_power_alert=s.power_alert;current_summary=s.summary_text;
        SetWindowTextW(get(POWER),wide(s.power_text).c_str());SetWindowTextW(get(POWER_ALERT),wide(current_power_alert).c_str());
        if(alert_changed)layout();
        for(const auto& update:s.control_updates)remember_controls(update.first,update.second);
        if(s.devices_rev!=devices_rev){devices_rev=s.devices_rev;devices=s.devices;SendMessageW(get(CAM),CB_RESETCONTENT,0,0);int selected=0;
            for(size_t i=0;i<devices.size();++i){auto label=wide(devices[i].name);const auto duplicates=std::count_if(devices.begin(),devices.end(),[&](const auto& d){return d.name==devices[i].name;});if(duplicates>1)label+=L" · "+std::to_wstring(i+1);SendMessageW(get(CAM),CB_ADDSTRING,0,reinterpret_cast<LPARAM>(label.c_str()));if(devices[i].id==config.camera_id)selected=static_cast<int>(i);}
            if(!devices.empty()){SendMessageW(get(CAM),CB_SETCURSEL,selected,0);select_device();return;}
        }
        if(s.controls_rev!=controls_rev){controls_rev=s.controls_rev;rebuild_controls(s.controls);}
        ui_recording=s.recording;ui_connected=s.connected;ui_manual=s.manual;busy=s.busy;lock_controls();
        event_history=s.events;if(event_ack!=s.event_ack){event_ack=s.event_ack;SetWindowTextW(get(EVENT_NAME),L"");SetWindowTextW(get(EVENT_DESC),L"");}
        auto message=preference_error.empty()?(s.recovery_notice.empty()?s.status:s.recovery_notice+" | "+s.status):preference_error;
        if(s.serial!=shown_serial){shown_serial=s.serial;shown=s.preview;InvalidateRect(get(PREVIEW),nullptr,FALSE);}
        const double dt=std::chrono::duration<double>(Clock::now()-paint_since).count();if(dt>=1.){preview_fps=painted_count/dt;painted_count=0;paint_since=Clock::now();}
        SetWindowTextW(get(STATUS),wide(message).c_str());
        const auto rate=L"입력 "+number(s.capture_fps)+L" FPS  |  미리보기 "+number(preview_fps)+L" FPS     |     녹화 "+(s.recording?number(s.recording_fps)+L" FPS":L"대기")+L"  |  "+std::to_wstring(s.size.width)+L" × "+std::to_wstring(s.size.height)+(s.recording?L"     "+number(s.elapsed,0)+L"초":L"")+(s.recording&&s.dropped?L"  |  누락 "+std::to_wstring(s.dropped):L"");SetWindowTextW(get(RATES),rate.c_str());
        if(s.preflight&&!closing&&!close_requested)confirm(s);
        if(s.preflight_error_notice&&!closing&&!close_requested)show_preflight_error(s.preflight_error);
        if(!s.inspection.empty())MessageBoxW(window,wide(s.inspection).c_str(),L"녹화 기록 점검 결과",MB_OK|MB_ICONINFORMATION);
        if(s.summary_notice&&!closing&&!close_requested)show_summary(false);
        if(closing&&s.close_ready&&!s.recording){save_preferences();if(!preference_error.empty())MessageBoxW(window,wide(preference_error+"\n기존에 저장한 설정은 보존되어 있습니다.").c_str(),L"설정 저장 실패",MB_OK|MB_ICONWARNING);DestroyWindow(window);}
    }
    // 실제 새 serial의 프레임을 화면에 그린 경우만 표시 FPS에 센다. 창 재도색 횟수를 프레임으로 부풀리지 않는다.
    void draw(const DRAWITEMSTRUCT& d) {
        if(d.CtlID==PREVIEW){
            if(shown.empty()){FillRect(d.hDC,&d.rcItem,static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH)));SetBkMode(d.hDC,TRANSPARENT);SetTextColor(d.hDC,RGB(180,190,205));RECT r=d.rcItem;DrawTextW(d.hDC,L"카메라를 연결하고 촬영 모드를 선택하세요.",-1,&r,DT_CENTER|DT_VCENTER|DT_SINGLELINE);return;}
            const int w=d.rcItem.right,h=d.rcItem.bottom;double scale=std::min(double(w)/shown.cols,double(h)/shown.rows);int dw=std::max(1,int(shown.cols*scale)),dh=std::max(1,int(shown.rows*scale));
            BITMAPINFO bi{};bi.bmiHeader={sizeof(BITMAPINFOHEADER),shown.cols,-shown.rows,1,32,BI_RGB};SetStretchBltMode(d.hDC,COLORONCOLOR);
            const int lines=StretchDIBits(d.hDC,(w-dw)/2,(h-dh)/2,dw,dh,0,0,shown.cols,shown.rows,shown.data,&bi,DIB_RGB_COLORS,SRCCOPY);
            const int saved=SaveDC(d.hDC);if(saved){ExcludeClipRect(d.hDC,(w-dw)/2,(h-dh)/2,(w-dw)/2+dw,(h-dh)/2+dh);FillRect(d.hDC,&d.rcItem,static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH)));RestoreDC(d.hDC,saved);}
            if(lines>0&&painted_serial!=shown_serial&&!IsIconic(window)&&WindowFromDC(d.hDC)==get(PREVIEW)){painted_serial=shown_serial;++painted_count;}return;
        }
        bool disabled=(d.itemState&ODS_DISABLED)!=0;COLORREF color=disabled?RGB(217,224,233):(d.CtlID==START?RGB(35,99,220):RGB(190,55,65));HBRUSH brush=CreateSolidBrush(color);FillRect(d.hDC,&d.rcItem,brush);DeleteObject(brush);SetBkMode(d.hDC,TRANSPARENT);SetTextColor(d.hDC,disabled?RGB(110,122,140):RGB(255,255,255));SelectObject(d.hDC,font);RECT r=d.rcItem;auto text=field(d.hwndItem);DrawTextW(d.hDC,text.c_str(),-1,&r,DT_CENTER|DT_VCENTER|DT_SINGLELINE);if(d.itemState&ODS_FOCUS){InflateRect(&r,-4,-4);DrawFocusRect(d.hDC,&r);}
    }
    // UI 메시지는 검증 후 작업 명령으로 바꾼다. 종료는 즉시 창 파괴가 아니라 원본 마감/설정 반영을 기다린다.
    LRESULT message(UINT msg,WPARAM w,LPARAM l) {
        switch(msg){
        case WM_CREATE:create();return 0;
        case WM_SIZE:layout();return 0;
        case WM_GETMINMAXINFO:reinterpret_cast<MINMAXINFO*>(l)->ptMinTrackSize={px(1060),px(720)};return 0;
        case WM_DPICHANGED:{HFONT old=font,old_title=title_font;font=CreateFontW(-px(16),0,0,0,FW_NORMAL,FALSE,FALSE,FALSE,DEFAULT_CHARSET,0,0,CLEARTYPE_QUALITY,0,L"Segoe UI");title_font=CreateFontW(-px(26),0,0,0,FW_SEMIBOLD,FALSE,FALSE,FALSE,DEFAULT_CHARSET,0,0,CLEARTYPE_QUALITY,0,L"Segoe UI");EnumChildWindows(window,[](HWND child,LPARAM data)->BOOL{SendMessageW(child,WM_SETFONT,static_cast<WPARAM>(data),TRUE);return TRUE;},reinterpret_cast<LPARAM>(font));SendMessageW(get(TITLE),WM_SETFONT,reinterpret_cast<WPARAM>(title_font),TRUE);for(const auto child_window:{summary_window,diagnostics_window})if(child_window)EnumChildWindows(child_window,[](HWND child,LPARAM data)->BOOL{SendMessageW(child,WM_SETFONT,static_cast<WPARAM>(data),TRUE);return TRUE;},reinterpret_cast<LPARAM>(font));DeleteObject(old);DeleteObject(old_title);auto r=reinterpret_cast<RECT*>(l);SetWindowPos(window,nullptr,r->left,r->top,r->right-r->left,r->bottom-r->top,SWP_NOZORDER);return 0;}
        case WM_APP+1:present_preview();return 0;
        case WM_TIMER:tick();return 0;
        case WM_MOUSEWHEEL:if(options_wheel(w,l))return 0;return DefWindowProcW(window,msg,w,l);
        case WM_DRAWITEM:draw(*reinterpret_cast<DRAWITEMSTRUCT*>(l));return TRUE;
        case WM_CTLCOLORSTATIC:SetBkMode(reinterpret_cast<HDC>(w),TRANSPARENT);SetTextColor(reinterpret_cast<HDC>(w),reinterpret_cast<HWND>(l)==get(POWER_ALERT)?RGB(165,65,10):RGB(40,52,72));return reinterpret_cast<LRESULT>(background);
        case WM_ERASEBKGND:{RECT r{};GetClientRect(window,&r);FillRect(reinterpret_cast<HDC>(w),&r,background);return 1;}
        case WM_HSCROLL:{if(ui_recording||busy)return 0;const int index=GetDlgCtrlID(reinterpret_cast<HWND>(l))-3000;if(index<0||static_cast<size_t>(index)>=shown_controls.size())return 0;auto& c=shown_controls[static_cast<size_t>(index)];const long value=c.min+static_cast<long>(SendMessageW(reinterpret_cast<HWND>(l),TBM_GETPOS,0,0))*c.step;SetWindowTextW(GetDlgItem(panel,2000+index),(wide(c.name)+L"  "+std::to_wstring(value)).c_str());if(LOWORD(w)!=TB_THUMBTRACK){c.value=value;const auto key=c.key;post([this,key,value]{if(!recorder.is_recording()){if(!camera.set_control(key,value))status("장비가 옵션 적용을 거부했습니다: "+key);auto list=camera.controls();const bool manual=camera.manual_ready();std::lock_guard<std::mutex> lock(mutex);shared.controls=list;shared.control_updates[worker_device_id]=list;shared.controls_device_id=worker_device_id;++shared.controls_rev;shared.manual=manual;}});}return 0;}
        case WM_COMMAND:{const int id=LOWORD(w);if(id==STOP){if(archiving){archive_cancel=true;return 0;}if(ui_recording&&!busy){set_busy();post([this]{stop_recording("사용자가 중지했습니다.");});}return 0;}if(id==EVENT_ADD){if(ui_recording&&!busy)add_event();return 0;}
            if(id==PEAK_HELP||id==MODE_HELP||id==POWER_HELP){show_help(get(id));return 0;}
            if(id==EXPAND){expanded_preview=!expanded_preview;layout();InvalidateRect(window,nullptr,TRUE);return 0;}
            if(id==POWER_ACK){std::lock_guard<std::mutex> lock(mutex);shared.power_alert.clear();return 0;}
            if(id==SUMMARY){if(!current_summary.empty())show_summary();else if(!busy&&!ui_recording)load_latest_summary();return 0;}
            if(id==HISTORY){std::string text="등록 완료된 최근 이벤트 (최대 100개)\n정확한 파일/프레임 구간은 각 세션의 blackbox.jsonl에서 확인합니다.\n";for(const auto& e:event_history)text+="\n"+e+"\n";MessageBoxW(window,wide(text).c_str(),L"이벤트 기록",MB_OK);}
            if(id==INSPECT&&inspecting){inspection_cancel=true;return 0;}
            if(busy||ui_recording)return 0;
            if(id==INSPECT)inspect_recordings();
            if(id==ARCHIVE)resume_archive();
            if(id==PATH&&HIWORD(w)==EN_KILLFOCUS){config.save_dir=utf8(field(get(PATH)));save_preferences();const auto dir=config.save_dir;post([this,dir]{check_incomplete(dir);});}
            if(id==CAM&&HIWORD(w)==CBN_SELCHANGE)select_device();if(id==MODE&&HIWORD(w)==CBN_SELCHANGE)select_mode();
            if(id==REFRESH){set_busy();post([this]{refresh();});}if(id==BROWSE)choose_folder();if(id==START)preflight();if(id==PEAK){peak=SendMessageW(get(PEAK),BM_GETCHECK,0,0)==BST_CHECKED;const bool value=peak;post([this,value]{worker_peak=value;reset_preview();});}return 0;}
        case WM_CLOSE:inspection_cancel=true;if(closing)return 0;if(ui_recording&&MessageBoxW(window,L"현재 H.264 파일과 촬영 기록을 마감하고 종료하시겠습니까?",L"녹화 중",MB_YESNO|MB_ICONQUESTION)!=IDYES)return 0;close_requested=true;archive_cancel=true;config.save_dir=utf8(field(get(PATH)));closing=true;set_busy();post([this]{if(recorder.is_recording())stop_recording("프로그램 종료 요청");std::lock_guard<std::mutex> lock(mutex);shared.close_ready=true;shared.busy=false;});return 0;
        case WM_DESTROY:KillTimer(window,1);quit=true;wake.notify_all();PostQuitMessage(0);return 0;
        default:return DefWindowProcW(window,msg,w,l);
        }
    }
    // 이 스레드의 메시지 루프. 휠을 먼저 패널에 라우팅하고 Tab/키보드 탐색은 IsDialogMessage에 맡긴다.
    int run() {
        INITCOMMONCONTROLSEX cc{sizeof(cc),ICC_STANDARD_CLASSES|ICC_BAR_CLASSES};InitCommonControlsEx(&cc);
        WNDCLASSEXW options{};options.cbSize=sizeof(options);options.hInstance=instance;options.lpfnWndProc=DefWindowProcW;options.hCursor=LoadCursor(nullptr,IDC_ARROW);options.hbrBackground=static_cast<HBRUSH>(GetStockObject(WHITE_BRUSH));options.lpszClassName=L"PigRecOptions";RegisterClassExW(&options);
        WNDCLASSEXW wc{};wc.cbSize=sizeof(wc);wc.hInstance=instance;wc.lpfnWndProc=proc;wc.hCursor=LoadCursor(nullptr,IDC_ARROW);wc.lpszClassName=L"PigRecModern";RegisterClassExW(&wc);
        window=CreateWindowExW(0,wc.lpszClassName,L"Pig Rec · 실험 영상 수집",WS_OVERLAPPEDWINDOW,CW_USEDEFAULT,CW_USEDEFAULT,1440,900,nullptr,nullptr,instance,this);if(!window)return 1;ShowWindow(window,(show==SW_SHOWNORMAL||show==SW_SHOWDEFAULT)?SW_SHOWMAXIMIZED:show);UpdateWindow(window);
        MSG msg{};while(GetMessageW(&msg,nullptr,0,0)>0){if(summary_window&&IsDialogMessageW(summary_window,&msg))continue;if(diagnostics_window&&IsDialogMessageW(diagnostics_window,&msg))continue;if(msg.message==WM_MOUSEWHEEL&&options_wheel(msg.wParam,msg.lParam))continue;if(!IsDialogMessageW(window,&msg)){TranslateMessage(&msg);DispatchMessageW(&msg);}}return static_cast<int>(msg.wParam);
    }
};
MainWindow::MainWindow(HINSTANCE instance,int show,AppConfig& config,UiServices services):impl_(std::make_unique<Impl>(instance,show,config,std::move(services))){}
MainWindow::~MainWindow()=default;
int MainWindow::run(){return impl_->run();}
