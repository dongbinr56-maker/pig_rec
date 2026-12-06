// 실제 UI/Recorder에 합성 카메라를 연결한다. 별도 Windows 데스크톱에서 물리 장비 없이 실행한다.
// Runs production UI/recorder with a deterministic camera on a private desktop.
#include "ui.h"
#include "camera.h"
#include "recorder.h"
#include <commctrl.h>
#include <UIAutomation.h>
#include <opencv2/imgcodecs.hpp>
#include <filesystem>
#include <cstdio>
#include <atomic>
#include <thread>
#include <algorithm>
#include <fstream>
#include <cmath>
#pragma comment(lib,"oleaut32.lib")
static std::atomic<bool> connected{false};
static CameraReceipt receipt;
static std::uint64_t received_frames=0;
static std::chrono::steady_clock::time_point next_fixture_frame{};
static std::atomic<std::uint64_t> preview_captures{0}, full_captures{0};
static std::atomic<unsigned> telemetry_starts{0};
static bool preview_rate_ok=false;
static bool scrolling_ok=false;
static std::atomic<unsigned> controls_queries{0};
static unsigned refresh_query_before=0;
static int expected_scroll=0;
static HWND focused_slider_before_refresh=nullptr;
static std::chrono::steady_clock::time_point refresh_requested;
static constexpr long saved_gain=57;
static std::atomic<long> gain{32};
static std::atomic<int> selected_native_mode{-1};
static std::atomic<int> selected_device{-1};
static std::atomic<bool> manual_unknown{false},slow_preflight{false};
static std::atomic<bool> telemetry_active{false};
static std::atomic<bool> stale_capture_pending{true};
static bool unknown_start=false,unknown_during=false,rapid_switch=false,close_preflight=false,low_fps=false;
static bool low_fps_prompt=false,slow_preview=false,preflight_drop=false;
static bool low_headroom=false,preflight_slow=false,preflight_backlog=false,headroom_prompt=false,diagnostics_ok=false;
static HWND diagnostics_window=nullptr;
static unsigned diagnostics_capture_attempts=0;
static std::thread headroom_reader;
static std::atomic<bool> headroom_text_ready{false};
static std::wstring headroom_accessible_text;
static std::atomic<bool> delay_preview{false},drop_injected{false};
static std::atomic<int> preflight_phase{0};
static std::atomic<std::uint64_t> fixture_dropped{0},fixture_overflows{0},collect_begin_count{0},collected_count{0};
static unsigned unexpected_preflight_dialogs=0;
static bool preflight_preview_ok=false,mode_profile_ok=false,preview_hooked=false;
static unsigned preflight_notices=0;
static double preflight_gap_ms=0;
static std::chrono::steady_clock::time_point preflight_notice_time;
static int outcome=1,stage=0;
static HWND main_window=nullptr;
static std::chrono::steady_clock::time_point started;
static std::filesystem::path destination;
static bool power_failure=false,help_hover_ok=false,help_click_ok=false,expanded_ok=false,summary_ok=false;
static bool power_alert_seen=false,power_ack_ok=false,power_restored=false,unknown_stopped_ok=false;
static std::atomic<bool> fake_battery{false};
static std::atomic<unsigned> power_queries{0},awake_begins{0},awake_ends{0};
static HWND summary_window=nullptr;
static std::wstring expected_help_word;
static std::string help_image;
static bool help_dialog_seen=false,help_dialog_ok=false;
static unsigned help_dismiss_attempts=0,help_capture_attempts=0;
static bool minimum_layout_checked=false;
static bool save_window(HWND target,const std::string& filename);
// TaskDialog의 DirectUI 설명은 WM_GETTEXT가 비어 있을 수 있다. 실제 접근성 트리의
// Name을 별도 COM 스레드에서 읽고, UI 스레드는 메시지 처리를 계속한다.
static void read_headroom_text(HWND target,HDESK desktop){
    headroom_reader=std::thread([target,desktop]{
        SetThreadDesktop(desktop);const auto initialized=CoInitializeEx(nullptr,COINIT_MULTITHREADED);
        IUIAutomation* automation=nullptr;IUIAutomationElement* element=nullptr;
        IUIAutomationCondition* condition=nullptr;IUIAutomationElementArray* elements=nullptr;
        if(SUCCEEDED(initialized)&&SUCCEEDED(CoCreateInstance(__uuidof(CUIAutomation),nullptr,CLSCTX_INPROC_SERVER,__uuidof(IUIAutomation),reinterpret_cast<void**>(&automation)))&&
            SUCCEEDED(automation->ElementFromHandle(target,&element))&&SUCCEEDED(automation->CreateTrueCondition(&condition))&&SUCCEEDED(element->FindAll(TreeScope_Subtree,condition,&elements))){
            int length=0;elements->get_Length(&length);
            for(int i=0;i<std::min(length,200);++i){IUIAutomationElement* child=nullptr;BSTR name=nullptr;
                if(SUCCEEDED(elements->GetElement(i,&child))&&child){if(SUCCEEDED(child->get_CurrentName(&name))&&name)headroom_accessible_text+=std::wstring(name)+L"\n";SysFreeString(name);child->Release();}}
        }
        if(elements)elements->Release();if(condition)condition->Release();if(element)element->Release();if(automation)automation->Release();
        if(SUCCEEDED(initialized))CoUninitialize();headroom_text_ready=true;
    });
}
static std::wstring window_text(HWND window){const int length=GetWindowTextLengthW(window);std::wstring value(static_cast<size_t>(length)+1,L'\0');GetWindowTextW(window,value.data(),length+1);value.resize(static_cast<size_t>(length));return value;}
static std::string utf8_text(const std::wstring& value){const int size=WideCharToMultiByte(CP_UTF8,0,value.data(),static_cast<int>(value.size()),nullptr,0,nullptr,nullptr);std::string result(static_cast<size_t>(size),'\0');if(size)WideCharToMultiByte(CP_UTF8,0,value.data(),static_cast<int>(value.size()),result.data(),size,nullptr,nullptr);return result;}
static bool preflight_failure_case(){return preflight_drop||preflight_slow||preflight_backlog;}
static bool baseline(){return !unknown_start&&!unknown_during&&!rapid_switch&&!close_preflight&&!power_failure&&!low_fps&&!slow_preview&&!preflight_failure_case()&&!low_headroom;}
static auto fixture_period(){return std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::duration<double>(low_fps?1.:(preflight_slow&&preflight_phase==3?1./20.:1./30.)));}
static void reset_fixture_clock(){next_fixture_frame=std::chrono::steady_clock::now()+fixture_period();}
std::vector<CameraInfo> enumerate_cameras(){return {
    {0,"Synthetic Microscope",640,480,low_fps?1.:30.,"fixture:stable",{{640,480,low_fps?1.:30.,"RGB24",0,low_fps?10000000:333333},{640,480,low_fps?1.:30.,"MJPG",1,low_fps?10000000:333333}},"Synthetic standard controls; two pixel formats share dimensions and FPS"},
    {1,"Synthetic Secondary",640,480,30.,"fixture:secondary",{{640,480,30.,"RGB24",0,333333},{640,480,30.,"MJPG",1,333333}},"Synthetic second device has independent manual values"}};}
CameraDevice::CameraDevice()=default;
CameraDevice::~CameraDevice()=default;
bool CameraDevice::open(const CameraInfo& info,const CameraMode& mode){selected_device=info.id=="fixture:stable"?0:info.id=="fixture:secondary"?1:-1;selected_native_mode=mode.native_index;connected=true;gain=32;stale_capture_pending=true;reset_fixture_clock();return true;}
bool CameraDevice::open(int,int,int,int){connected=true;return true;}
void CameraDevice::close(){stop_telemetry();connected=false;}
bool CameraDevice::is_open() const{return connected;}
std::string CameraDevice::backend() const{return "fixture";}
std::vector<CameraControl> CameraDevice::controls() const{++controls_queries;std::vector<CameraControl> list{{"gain","게인",0,255,1,gain,true,true},{"focus","초점",0,100,1,50,true,true}};for(int i=0;i<15;++i)list.push_back({"option."+std::to_string(i),"Synthetic option "+std::to_string(i+1),0,100,1,50,true,true});return list;}
bool CameraDevice::set_control(const std::string& key,long value){if(key=="gain")gain=value;return true;}
static SettingsSnapshot fixture_settings(){SettingsSnapshot s;s.source="test_fixture";s.requested.gain=static_cast<int>(gain.load());s.observed.gain=gain.load();s.set_ok.gain=true;s.uses_native_controls=true;s.requested_native.gain=gain.load();s.controls.push_back({"gain","게인",gain.load(),gain.load(),true,true,manual_unknown?std::optional<bool>{}:std::optional<bool>{false}});s.poll_begin_unix_us=s.poll_end_unix_us=FrameTime::now().unix_us;s.poll_end_steady=std::chrono::steady_clock::now();if(telemetry_active)s.observation_policy="async_latest_completed_driver_poll";return s;}
bool CameraDevice::manual_ready() const{return settings_manual_verified(fixture_settings());}
std::string CameraDevice::manual_error() const{return manual_verification_error(fixture_settings());}
bool CameraDevice::start_telemetry(){++telemetry_starts;telemetry_active=manual_ready();return telemetry_active;}
void CameraDevice::stop_telemetry(){telemetry_active=false;}
std::uint64_t CameraDevice::dropped_frames() const{return fixture_dropped;}
CameraDiagnostics CameraDevice::diagnostics() const{CameraDiagnostics d;d.received_frames=received_frames;d.latest_receipt=receipt;d.dropped_frames=fixture_dropped;d.queue_overflows=fixture_overflows;return d;}
void CameraDevice::discard_pending(){stale_capture_pending=false;fixture_dropped=0;reset_fixture_clock();}
CameraReceipt CameraDevice::last_capture_time() const{return receipt;}
ControlRanges CameraDevice::ranges() const{return profile_ranges;}
void CameraDevice::apply_settings(int,int,int,bool,bool,bool){}
SettingsSnapshot CameraDevice::snapshot(){return fixture_settings();}
// 드라이버처럼 고정 명목 시계를 따른다. 처리시간 뒤 매번 sleep을 더해 입력FPS를 인위적으로 낮추지 않는다.
static bool capture_fixture(cv::Mat& f,cv::Size size){if(next_fixture_frame==std::chrono::steady_clock::time_point{})reset_fixture_clock();std::this_thread::sleep_until(next_fixture_frame);next_fixture_frame+=fixture_period();if(!connected)return false;f=cv::Mat(size,CV_8UC3,cv::Scalar(30,30,30));const double scale=size.width/640.;cv::rectangle(f,{int(80*scale),int(60*scale),int(480*scale),int(350*scale)},{220,220,220},2);cv::putText(f,"FOCUS / PREVIEW",{int(110*scale),int(230*scale)},cv::FONT_HERSHEY_SIMPLEX,scale,{240,240,240},1);const auto t=FrameTime::now();receipt={t.steady,t.unix_us};++received_frames;return true;}
bool CameraDevice::capture(cv::Mat& f){if(!capture_fixture(f,{640,480}))return false;++full_captures;return true;}
static bool fixture_payload(cv::Mat& bgr,cv::Mat& jpeg){
    jpeg.release();if(selected_native_mode==1){std::vector<unsigned char> encoded;if(!cv::imencode(".jpg",bgr,encoded,{cv::IMWRITE_JPEG_QUALITY,95}))return false;jpeg=cv::Mat(1,static_cast<int>(encoded.size()),CV_8UC1,encoded.data()).clone();bgr.release();}return true;
}
bool CameraDevice::capture_recording(cv::Mat& bgr,cv::Mat& jpeg){
    if(!capture(bgr))return false;if(stale_capture_pending){receipt.steady-=std::chrono::seconds(60);receipt.unix_us-=60000000;}
    if(preflight_drop&&preflight_phase==3&&!drop_injected.exchange(true)){++fixture_dropped;++fixture_overflows;}
    return fixture_payload(bgr,jpeg);
}
bool CameraDevice::capture_latest(cv::Mat& bgr,cv::Mat& jpeg){if(!capture_fixture(bgr,{640,480}))return false;++preview_captures;return fixture_payload(bgr,jpeg);}
bool CameraDevice::set_mjpg_preview_sink(MjpgPreviewSink){return false;} // 모의 카메라는 기존 수동 공급 경로를 유지한다.
bool CameraDevice::capture_preview(cv::Mat& f,int max_width){if(max_width<=0||!capture_fixture(f,{320,240}))return false;++preview_captures;return true;}
cv::Size CameraDevice::source_size() const{return connected?cv::Size(640,480):cv::Size{};}
static LRESULT CALLBACK observe_preview(HWND h,UINT message,WPARAM w,LPARAM l,UINT_PTR id,DWORD_PTR){if(message==WM_APP+1&&stage==2){const auto now=std::chrono::steady_clock::now();if(preflight_notices)preflight_gap_ms=std::max(preflight_gap_ms,std::chrono::duration<double,std::milli>(now-preflight_notice_time).count());preflight_notice_time=now;++preflight_notices;}if(message==WM_NCDESTROY)RemoveWindowSubclass(h,observe_preview,id);return DefSubclassProc(h,message,w,l);}
static BOOL CALLBACK find(HWND h,LPARAM){
    wchar_t c[80]{};GetClassNameW(h,c,80);
    if(wcscmp(c,L"PigRecModern")==0){main_window=h;if(!preview_hooked){SetWindowSubclass(h,observe_preview,80,0);preview_hooked=true;}}
    if(wcscmp(c,L"PigRecSummary")==0)summary_window=h;
    if(wcscmp(c,L"PigRecDiagnostics")==0)diagnostics_window=h;
    if(wcscmp(c,L"#32770")!=0)return TRUE;
    if(window_text(h)==L"촬영 도움말"&&!expected_help_word.empty()){
        // HWND/자식 텍스트가 생성된 시점과 첫 그리기 완료는 다르다. 최소 한 번의
        // 타이머 경계를 기다리고 실제 내용이 있는 캡처를 얻기 전에는 닫지 않는다.
        if(!help_dialog_seen){help_dialog_seen=true;return TRUE;}
        if(!help_dialog_ok){
            ++help_capture_attempts;std::wstring text;
            EnumChildWindows(h,[](HWND child,LPARAM value)->BOOL{*reinterpret_cast<std::wstring*>(value)+=window_text(child)+L"\n";return TRUE;},reinterpret_cast<LPARAM>(&text));
            if(IsWindowVisible(h)){
                RedrawWindow(h,nullptr,nullptr,RDW_INVALIDATE|RDW_ERASE|RDW_FRAME|RDW_ALLCHILDREN|RDW_UPDATENOW);GdiFlush();
                help_dialog_ok=text.find(expected_help_word)!=std::wstring::npos&&save_window(h,help_image);
            }
            std::ofstream(destination/(help_image+".txt"),std::ios::binary)<<utf8_text(text);
            if(!help_dialog_ok&&help_capture_attempts<10)return TRUE;
            if(!help_dialog_ok)std::puts("FAIL: help dialog never produced a painted, nonblank capture");
        }
        // MessageBox의 실제 확인 버튼으로 닫는다. HWND 없는 합성 WM_COMMAND는
        // 대화상자 구현에 따라 무시될 수 있으므로 정상 버튼 알림을 사용한다.
        if(help_dismiss_attempts++==0){const auto ok=GetDlgItem(h,IDOK);SendMessageW(h,WM_COMMAND,MAKEWPARAM(IDOK,BN_CLICKED),reinterpret_cast<LPARAM>(ok));}
        else if(help_dismiss_attempts==2)SendMessageW(h,WM_CLOSE,0,0);
        else if(help_dismiss_attempts==3)EndDialog(h,IDOK);
    }else if(low_headroom&&stage==50){
        if(!headroom_reader.joinable()){read_headroom_text(h,GetThreadDesktop(GetCurrentThreadId()));return TRUE;}
        if(!headroom_text_ready)return TRUE;
        headroom_reader.join();
        std::wstring text;EnumChildWindows(h,[](HWND child,LPARAM value)->BOOL{*reinterpret_cast<std::wstring*>(value)+=window_text(child)+L"\n";return TRUE;},reinterpret_cast<LPARAM>(&text));
        text+=headroom_accessible_text;
        RedrawWindow(h,nullptr,nullptr,RDW_INVALIDATE|RDW_ERASE|RDW_FRAME|RDW_ALLCHILDREN|RDW_UPDATENOW);GdiFlush();
        const bool captured=save_window(h,"headroom-warning.png");
        headroom_prompt=window_text(h)==L"녹화 전 저장 공간 확인"&&text.find(L"처리 여유 적음")!=std::wstring::npos&&captured;
        std::ofstream(destination/"headroom-prompt.txt",std::ios::binary)<<utf8_text(text);stage=51;SendMessageW(h,TDM_CLICK_BUTTON,IDCANCEL,0);
    }else if(low_fps&&stage==50){
        low_fps_prompt=window_text(h)==L"녹화 전 저장 공간 확인";stage=51;
        SendMessageW(h,TDM_CLICK_BUTTON,IDCANCEL,0);
    }else if(close_preflight){++unexpected_preflight_dialogs;outcome=1;std::puts("FAIL: recording prompt appeared after close during preflight");SendMessageW(h,TDM_CLICK_BUTTON,IDCANCEL,0);}
    else if(stage==2){preflight_preview_ok=preflight_notices>=15&&preflight_gap_ms<800.;std::printf("PREFLIGHT_NOTICES=%u MAX_GAP_MS=%.1f\n",preflight_notices,preflight_gap_ms);slow_preflight=false;if(slow_preview)delay_preview=true;stage=3;started=std::chrono::steady_clock::now();SendMessageW(h,TDM_CLICK_BUTTON,100,0);}
    return TRUE;
}
static bool save_window(HWND target,const std::string& filename){RECT r{};GetClientRect(target,&r);if(r.right<=0||r.bottom<=0)return false;HDC dc=CreateCompatibleDC(nullptr);BITMAPINFO bi{};bi.bmiHeader={sizeof(BITMAPINFOHEADER),r.right,-r.bottom,1,32,BI_RGB};void* pixels=nullptr;HBITMAP bitmap=CreateDIBSection(dc,&bi,DIB_RGB_COLORS,&pixels,nullptr,0);auto old=SelectObject(dc,bitmap);bool ok=PrintWindow(target,dc,PW_CLIENTONLY)!=FALSE;if(ok){cv::Mat bgra(r.bottom,r.right,CV_8UC4,pixels),bgr;cv::cvtColor(bgra,bgr,cv::COLOR_BGRA2BGR);cv::Scalar mean,deviation;cv::meanStdDev(bgr,mean,deviation);const bool nonblank=std::max({deviation[0],deviation[1],deviation[2]})>5.;ok=nonblank&&cv::imwrite((destination/filename).u8string(),bgr);}SelectObject(dc,old);DeleteObject(bitmap);DeleteDC(dc);return ok;}
static bool save_screen(const std::string& filename="ui-preview.png"){return save_window(main_window,filename);}
// 툴팁의 등록 대상 HWND와 실제 저장된 내용을 읽는다. 도움말 텍스트 모듈만 검사하는 시험과 구분한다.
static std::wstring tooltip_text(HWND target){
    struct Search{HWND target;std::wstring text;} search{target,{}};
    EnumThreadWindows(GetCurrentThreadId(),[](HWND window,LPARAM value)->BOOL{
        auto& data=*reinterpret_cast<Search*>(value);wchar_t cls[80]{};GetClassNameW(window,cls,80);
        if(wcscmp(cls,TOOLTIPS_CLASSW)!=0)return TRUE;
        wchar_t buffer[4096]{};TOOLINFOW tip{};tip.cbSize=sizeof(tip);tip.hwnd=GetParent(data.target);tip.uId=reinterpret_cast<UINT_PTR>(data.target);tip.lpszText=buffer;
        if(SendMessageW(window,TTM_GETTOOLINFOW,0,reinterpret_cast<LPARAM>(&tip))){tip.lpszText=buffer;SendMessageW(window,TTM_GETTEXTW,4096,reinterpret_cast<LPARAM>(&tip));data.text=buffer;return FALSE;}
        return TRUE;
    },reinterpret_cast<LPARAM>(&search));
    return search.text;
}
static bool help_controls(bool recording){
    const auto panel=GetDlgItem(main_window,24);
    for(int i=0;i<17;++i){const auto button=GetDlgItem(panel,4000+i);if(!button||!IsWindowEnabled(button)||tooltip_text(button).size()<40){std::printf("HELP FAIL: missing/disabled tooltip for control %d\n",i);return false;}}
    for(int id:{43,44,45}){const auto button=GetDlgItem(main_window,id);if(!button||!IsWindowEnabled(button)||tooltip_text(button).size()<40){std::printf("HELP FAIL: missing/disabled UI tooltip %d\n",id);return false;}}
    if(tooltip_text(GetDlgItem(panel,4000)).find(L"잡음")==std::wstring::npos||tooltip_text(GetDlgItem(panel,4002)).find(L"제조사 설명")==std::wstring::npos)return false;
    if(recording&&IsWindowEnabled(GetDlgItem(panel,3000)))return false;
    return true;
}
// MessageBox는 자체 메시지 루프에서 위 타이머가 읽고 닫는다. 스레드 sleep/무한 대기를 추가하지 않는다.
static bool click_help(HWND button,const wchar_t* expected,const char* screenshot){
    const int previous=stage;stage=40;expected_help_word=expected;help_image=screenshot;help_dialog_seen=false;help_dialog_ok=false;help_dismiss_attempts=0;help_capture_attempts=0;
    SendMessageW(button,BM_CLICK,0,0);expected_help_word.clear();stage=previous;
    std::printf("HELP_CAPTURE_ATTEMPTS=%u HELP_DISMISS_ATTEMPTS=%u\n",help_capture_attempts,help_dismiss_attempts);
    return help_dialog_seen&&help_dialog_ok&&IsWindow(main_window);
}
static bool expansion_check(bool recording){
    if(!minimum_layout_checked){
        minimum_layout_checked=true;RECT original{};GetWindowRect(main_window,&original);
        const int current_dpi=static_cast<int>(GetDpiForWindow(main_window));
        SetWindowPos(main_window,nullptr,original.left,original.top,MulDiv(1060,current_dpi,96),MulDiv(720,current_dpi,96),SWP_NOZORDER|SWP_NOACTIVATE);
        RECT client{};GetClientRect(main_window,&client);bool fits=true;
        for(int id:{10,11,13,15,16,20,24,30,31,32,33,35,38,41,42,43,44,45}){
            const auto control=GetDlgItem(main_window,id);RECT bounds{};GetWindowRect(control,&bounds);
            MapWindowPoints(nullptr,main_window,reinterpret_cast<POINT*>(&bounds),2);
            if(!IsWindowVisible(control)||bounds.left<0||bounds.top<0||bounds.right>client.right||bounds.bottom>client.bottom||bounds.right<=bounds.left||bounds.bottom<=bounds.top){std::printf("MINIMUM LAYOUT FAIL: control %d is clipped\n",id);fits=false;}
        }
        RedrawWindow(main_window,nullptr,nullptr,RDW_INVALIDATE|RDW_ALLCHILDREN|RDW_UPDATENOW);
        fits=save_screen("ui-minimum.png")&&fits;
        SetWindowPos(main_window,nullptr,original.left,original.top,original.right-original.left,original.bottom-original.top,SWP_NOZORDER|SWP_NOACTIVATE);
        if(!fits)return false;
        std::puts("MINIMUM_LAYOUT_OK=1");
    }
    RECT before{},after{},panel{};GetWindowRect(GetDlgItem(main_window,20),&before);GetWindowRect(GetDlgItem(main_window,24),&panel);
    const int dpi=static_cast<int>(GetDpiForWindow(main_window));
    if(std::abs((panel.right-panel.left)-MulDiv(280,dpi,96))>2){std::puts("LAYOUT FAIL: settings panel is not compact");return false;}
    RECT client{};GetClientRect(main_window,&client);POINT origin{before.left,before.top};ScreenToClient(main_window,&origin);
    const int expected_height=MulDiv(std::max(160,MulDiv(client.bottom,96,dpi)-234),dpi,96);
    if(std::abs(origin.x-MulDiv(316,dpi,96))>2||std::abs(origin.y-MulDiv(126,dpi,96))>2||std::abs((before.bottom-before.top)-expected_height)>2){std::puts("LAYOUT FAIL: preview did not receive the revised larger area");return false;}
    SendMessageW(main_window,WM_COMMAND,42,0);GetWindowRect(GetDlgItem(main_window,20),&after);
    bool ok=!IsWindowVisible(GetDlgItem(main_window,24))&&!IsWindowVisible(GetDlgItem(main_window,10))&&after.right-after.left>before.right-before.left+MulDiv(250,dpi,96);
    for(int id:{16,30,31,32,33})ok=ok&&IsWindowVisible(GetDlgItem(main_window,id))&&(!recording||IsWindowEnabled(GetDlgItem(main_window,id)));
    ok=ok&&save_screen(recording?"ui-expanded-recording.png":"ui-expanded.png");
    SendMessageW(main_window,WM_COMMAND,42,0);GetWindowRect(GetDlgItem(main_window,20),&after);
    ok=ok&&IsWindowVisible(GetDlgItem(main_window,24))&&after.right-after.left==before.right-before.left;
    return ok;
}
static bool summary_check(){
    SendMessageW(main_window,WM_COMMAND,41,0);summary_window=nullptr;EnumThreadWindows(GetCurrentThreadId(),find,0);
    if(!summary_window)return false;const auto edit=GetDlgItem(summary_window,1);const auto text=window_text(edit);
    const bool ok=IsWindowEnabled(main_window)&&(GetWindowLongPtrW(edit,GWL_STYLE)&ES_READONLY)&&
        GetDlgItem(summary_window,2)&&text.find(L"프레임")!=std::wstring::npos&&text.find(L".mp4")!=std::wstring::npos&&text.find(L"블랙박스")!=std::wstring::npos&&text.find(L"recording-summary.json")!=std::wstring::npos&&
        text.find(L"# generated_by=")==std::wstring::npos&&text.find(L"요약 생성 ID:")==std::wstring::npos&&save_window(summary_window,"ui-summary.png");
    std::ofstream(destination/"summary-ui.txt",std::ios::binary)<<utf8_text(text);
    const auto closed=summary_window;SendMessageW(closed,WM_COMMAND,2,0);
    return ok&&!IsWindow(closed)&&IsWindow(main_window);
}
static SCROLLINFO scroll_info(HWND panel){SCROLLINFO si{};si.cbSize=sizeof(si);si.fMask=SIF_ALL;GetScrollInfo(panel,SB_VERT,&si);return si;}
static void wheel(HWND receiver,HWND panel,int delta){POINT point{15,20};ClientToScreen(panel,&point);SendMessageW(receiver,WM_MOUSEWHEEL,MAKEWPARAM(0,static_cast<WORD>(delta)),MAKELPARAM(point.x,point.y));}
static bool scroll_check(bool ok,const char* why){if(!ok)std::printf("SCROLL FAIL: %s\n",why);return ok;}
static void change_gain(long next){const auto panel=GetDlgItem(main_window,24),slider=GetDlgItem(panel,3000);SendMessageW(slider,TBM_SETPOS,TRUE,next);SendMessageW(panel,WM_HSCROLL,TB_ENDTRACK,reinterpret_cast<LPARAM>(slider));}
static void select_combo(int id,int row){SendMessageW(GetDlgItem(main_window,id),CB_SETCURSEL,row,0);SendMessageW(main_window,WM_COMMAND,MAKEWPARAM(id,CBN_SELCHANGE),reinterpret_cast<LPARAM>(GetDlgItem(main_window,id)));}
// 패널/슬라이더/부모의 휠, 분수 델타, 스크롤바 히트 테스트, 마지막 옵션과 포커스를 검사한다.
static bool begin_scroll_test(){
    HWND panel=GetDlgItem(main_window,24),slider=GetDlgItem(panel,3000);
    auto si=scroll_info(panel);const int max_scroll=si.nMax-static_cast<int>(si.nPage)+1;
    if(!scroll_check(GetDlgItem(panel,3016)!=nullptr&&max_scroll>0,"17 controls must overflow the panel"))return false;
    RECT client{},bounds{};GetClientRect(panel,&client);GetWindowRect(panel,&bounds);
    POINT scrollbar_point{client.right,client.bottom/2};ClientToScreen(panel,&scrollbar_point);
    const int scrollbar_width=bounds.right-scrollbar_point.x;
    if(!scroll_check(scrollbar_width>0,"vertical scrollbar has no nonclient area"))return false;
    scrollbar_point.x+=scrollbar_width/2;
    const auto hit=SendMessageW(panel,WM_NCHITTEST,0,MAKELPARAM(scrollbar_point.x,scrollbar_point.y));
    if(!scroll_check(hit==HTVSCROLL,"scrollbar hit-test does not identify HTVSCROLL; native thumb/page interaction is broken"))return false;
    const auto original_gain=SendMessageW(slider,TBM_GETPOS,0,0);
    SendMessageW(panel,WM_VSCROLL,SB_TOP,0);wheel(panel,panel,-WHEEL_DELTA);const int notch=scroll_info(panel).nPos;
    if(!scroll_check(notch>0,"wheel on panel did not scroll"))return false;
    SendMessageW(panel,WM_VSCROLL,SB_TOP,0);
    if(!scroll_check(scroll_info(panel).nPos==0,"SB_TOP did not reach beginning"))return false;
    SetFocus(slider);wheel(slider,panel,-WHEEL_DELTA);
    if(!scroll_check(scroll_info(panel).nPos==notch,"focused slider must scroll its panel"))return false;
    if(!scroll_check(SendMessageW(slider,TBM_GETPOS,0,0)==original_gain,"wheel changed gain slider value"))return false;
    SendMessageW(panel,WM_VSCROLL,SB_TOP,0);
    for(int i=0;i<4;++i)wheel(slider,panel,-WHEEL_DELTA/4);
    if(!scroll_check(scroll_info(panel).nPos==notch,"high-resolution wheel deltas were lost or overcounted"))return false;
    if(!scroll_check(SendMessageW(slider,TBM_GETPOS,0,0)==original_gain,"high-resolution wheel changed gain"))return false;
    SendMessageW(panel,WM_VSCROLL,SB_BOTTOM,0);
    if(!scroll_check(scroll_info(panel).nPos==max_scroll,"SB_BOTTOM did not reach final control"))return false;
    RECT viewport{},last{};GetWindowRect(panel,&viewport);GetWindowRect(GetDlgItem(panel,3016),&last);
    if(!scroll_check(last.top>=viewport.top&&last.bottom<=viewport.bottom,"last slider remains outside viewport at bottom"))return false;
    SendMessageW(panel,WM_VSCROLL,SB_TOP,0);wheel(main_window,panel,-WHEEL_DELTA);
    if(!scroll_check(scroll_info(panel).nPos==notch,"parent wheel over options did not route to panel"))return false;
    expected_scroll=scroll_info(panel).nPos;
    focused_slider_before_refresh=slider;
    if(!scroll_check(GetFocus()==slider,"slider focus was lost before refresh"))return false;
    refresh_query_before=controls_queries.load();refresh_requested=std::chrono::steady_clock::now();
    HWND other=GetDlgItem(panel,3002);SendMessageW(other,TBM_SETPOS,TRUE,50);
    SendMessageW(panel,WM_HSCROLL,TB_ENDTRACK,reinterpret_cast<LPARAM>(other));
    return true;
}
// sleep으로 UI를 막지 않고 타이머 단계로 조작한다. stage는 시나리오 진행 위치다.
// 장비 전환·용량 시험 직후 종료처럼 작업 큐와 UI 갱신이 엇갈리는 경계도 재현한다.
static void CALLBACK check(HWND,UINT,UINT_PTR,DWORD){
    summary_window=nullptr;EnumThreadWindows(GetCurrentThreadId(),find,0);if(!main_window)return;
    const double elapsed=std::chrono::duration<double>(std::chrono::steady_clock::now()-started).count();
    if(stage==0&&elapsed>3.){
        wchar_t name[128]{};GetWindowTextW(GetDlgItem(main_window,10),name,128);if(!wcsstr(name,L"Synthetic Microscope"))return;
        mode_profile_ok=selected_native_mode==1&&gain==saved_gain&&SendMessageW(GetDlgItem(main_window,11),CB_GETCURSEL,0,0)==1;
        if(!mode_profile_ok){std::puts("FAIL: identical size/FPS must restore saved MJPG and gain profile");DestroyWindow(main_window);return;}
        std::puts("MODE_PROFILE_OK: restored MJPG instead of first RGB24 and saved gain 57");
        const auto power=window_text(GetDlgItem(main_window,38));
        if(power.find(L"AC 연결")==std::wstring::npos||power.find(L"80%")==std::wstring::npos){std::puts("FAIL: injected AC power state was not shown");DestroyWindow(main_window);return;}
        if(preflight_failure_case()){stage=60;SendMessageW(main_window,WM_COMMAND,15,0);return;}
        if(low_fps||low_headroom){
            // 실제 수집 경로만 1초/프레임으로 제한한다. 미리보기 대기는 이 수집 목표 회귀와 분리한다.
            stage=50;SendMessageW(main_window,WM_COMMAND,15,0);return;
        }
        if(close_preflight){
            // Hold the UI's state-consuming tick while the worker completes the
            // preflight; WM_APP preview messages continue to be processed.
            KillTimer(main_window,1);stage=30;SendMessageW(main_window,WM_COMMAND,15,0);return;
        }
        if(rapid_switch){change_gain(73);select_combo(11,0);stage=20;return;}
        if(unknown_start){
            if(IsWindowEnabled(GetDlgItem(main_window,15))){std::puts("FAIL: unknown manual state enables recording");DestroyWindow(main_window);return;}
            // Exercise the command boundary even if a stale UI event bypasses a disabled button.
            SendMessageW(main_window,WM_COMMAND,15,0);stage=10;started=std::chrono::steady_clock::now();return;
        }
        wchar_t rates[256]{};GetWindowTextW(GetDlgItem(main_window,22),rates,256);double preview=0;
        const auto marker=wcsstr(rates,L"미리보기 ");if(marker)swscanf_s(marker+5,L"%lf",&preview);
        preview_rate_ok=preview>=20.;std::printf("PREVIEW_FPS=%.1f\n",preview);
        if(!begin_scroll_test()){DestroyWindow(main_window);return;}stage=1;
    }else if(stage==51&&(low_fps||low_headroom)){
        const auto text=window_text(GetDlgItem(main_window,21));
        if(text.find(L"녹화 준비를 취소했습니다. 설정을 확인한 뒤 다시 준비하세요.")!=std::wstring::npos){
            std::ofstream(destination/"cancel-status.txt",std::ios::binary)<<utf8_text(text);
            std::puts("PREFLIGHT_CANCEL_STATUS_OK=1");
            outcome=(low_fps?(low_fps_prompt&&collected_count==2):headroom_prompt)?0:1;stage=52;
            SendMessageW(main_window,WM_CLOSE,0,0);
        }
    }else if(stage==60&&diagnostics_window&&IsWindow(diagnostics_window)&&!IsWindowEnabled(GetDlgItem(main_window,16))&&IsWindowEnabled(GetDlgItem(main_window,15))){
        const auto edit=GetDlgItem(diagnostics_window,1);const auto text=window_text(edit);const auto style=GetWindowLongPtrW(edit,GWL_STYLE);
        const auto expected=preflight_drop?L"프레임 누락":preflight_slow?L"실제 입력 FPS":L"처리 지연";
        RedrawWindow(diagnostics_window,nullptr,nullptr,RDW_INVALIDATE|RDW_ERASE|RDW_FRAME|RDW_ALLCHILDREN|RDW_UPDATENOW);GdiFlush();
        diagnostics_ok=(style&ES_READONLY)&&(style&ES_MULTILINE)&&(style&WS_VSCROLL)&&text.find(expected)!=std::wstring::npos&&text.find(L"libx264")!=std::wstring::npos&&text.find(L"진단 파일:")!=std::wstring::npos&&save_window(diagnostics_window,"preflight-error.png");
        if(!diagnostics_ok&&++diagnostics_capture_attempts<10)return;
        std::ofstream(destination/"preflight-error.txt",std::ios::binary)<<utf8_text(text);outcome=diagnostics_ok?0:1;
        std::printf("PREFLIGHT_%s_BLOCKED=%d DIAGNOSTICS_UI_OK=%d\n",preflight_drop?"DROP":preflight_slow?"SLOW":"BACKLOG",outcome==0,diagnostics_ok);stage=61;SendMessageW(main_window,WM_CLOSE,0,0);
    }else if(stage==30&&preflight_phase==4){
        bool temporary=false;for(const auto& entry:std::filesystem::directory_iterator(destination))if(entry.is_directory()&&entry.path().filename().u8string().rfind(".pigrec-estimate-",0)==0)temporary=true;
        if(!temporary){
            // The sample destructor ran after publishing the pending result.
            // Close before permitting a tick to consume that preflight result.
            outcome=0;stage=31;SendMessageW(main_window,WM_CLOSE,0,0);SetTimer(main_window,1,250,nullptr);SendMessageW(main_window,WM_TIMER,1,0);
        }
    }else if(stage==20&&selected_device==0&&selected_native_mode==0&&IsWindowEnabled(GetDlgItem(main_window,10))){
        if(gain!=73){std::puts("FAIL: immediate mode switch lost the queued slider value");DestroyWindow(main_window);return;}
        std::puts("RAPID_MODE_OK=1");change_gain(91);select_combo(10,1);stage=21;
    }else if(stage==21&&selected_device==1&&IsWindowEnabled(GetDlgItem(main_window,10))){
        if(gain!=104){std::puts("FAIL: old device slider contaminated new device profile");DestroyWindow(main_window);return;}
        std::puts("INDEPENDENT_PROFILE_OK=1");change_gain(126);select_combo(10,0);stage=22;
    }else if(stage==22&&selected_device==0&&IsWindowEnabled(GetDlgItem(main_window,10))){
        if(gain!=91){std::puts("FAIL: immediate device switch lost original device slider value");DestroyWindow(main_window);return;}
        std::puts("RAPID_DEVICE_OK=1");change_gain(137);outcome=0;stage=23;SendMessageW(main_window,WM_CLOSE,0,0);
    }else if(stage==10&&elapsed>1.){
        wchar_t status[1024]{};GetWindowTextW(GetDlgItem(main_window,21),status,1024);
        outcome=!IsWindowEnabled(GetDlgItem(main_window,16))&&wcsstr(status,L"수동 설정 확인")&&mode_profile_ok?0:1;
        std::printf("UNKNOWN_START_BLOCKED=%d\n",outcome==0);DestroyWindow(main_window);
    }else if(stage==1&&controls_queries.load()>refresh_query_before&&std::chrono::steady_clock::now()-refresh_requested>std::chrono::milliseconds(350)){
        HWND panel=GetDlgItem(main_window,24);
        scrolling_ok=scroll_check(scroll_info(panel).nPos==expected_scroll,"control refresh reset scroll position")&&
            scroll_check(SendMessageW(GetDlgItem(panel,3000),TBM_GETPOS,0,0)==saved_gain,"scrolling changed camera gain")&&
            scroll_check(IsWindow(focused_slider_before_refresh)&&GetDlgItem(panel,3000)==focused_slider_before_refresh&&GetFocus()==focused_slider_before_refresh,"control refresh destroyed the focused slider or moved focus");
        if(!scrolling_ok){DestroyWindow(main_window);return;}
        std::puts("SCROLL_OK: native scrollbar hit-test, wheel/fractional deltas, endpoints, focus and scroll preservation");
        if(!save_screen()){std::puts("screenshot failed");DestroyWindow(main_window);return;}
        help_hover_ok=help_controls(false);SendMessageW(panel,WM_VSCROLL,SB_TOP,0);
        help_click_ok=click_help(GetDlgItem(panel,4000),L"잡음","ui-help.png");
        expanded_ok=expansion_check(false);
        if(!help_hover_ok||!help_click_ok||!expanded_ok){std::printf("FAIL: help/layout (hover=%d click=%d expand=%d)\n",help_hover_ok,help_click_ok,expanded_ok);DestroyWindow(main_window);return;}
        std::puts("HELP_IDLE_OK=1 EXPAND_IDLE_OK=1");
        stage=2;slow_preflight=true;SendMessageW(main_window,WM_COMMAND,15,0);
    }else if(stage==3&&elapsed>1.){
        if(!IsWindowEnabled(GetDlgItem(main_window,16)))return;
        HWND slider=GetDlgItem(GetDlgItem(main_window,24),3000);
        if(IsWindowEnabled(slider)||IsWindowEnabled(GetDlgItem(main_window,10))){std::puts("settings not locked");DestroyWindow(main_window);return;}
        bool live_mp4=false,live_mkv=false;
        for(const auto& entry:std::filesystem::recursive_directory_iterator(destination)){
            if(entry.path().extension()==L".mp4")live_mp4=true;
            if(entry.path().extension()==L".mkv")live_mkv=true;
        }
        if(!live_mp4||live_mkv){std::puts("FAIL: capture still stages MKV or has not opened direct MP4");DestroyWindow(main_window);return;}
        std::puts("DIRECT_H264_DURING_CAPTURE=1");
        if(!help_controls(true)||!click_help(GetDlgItem(main_window,43),L"저장 영상에 들어가지 않습니다","ui-help-recording.png")||!expansion_check(true)){
            std::puts("FAIL: recording lock hid help or expanded preview blocked stop/event controls");DestroyWindow(main_window);return;}
        std::puts("HELP_RECORDING_OK=1 EXPAND_RECORDING_OK=1");
        if(power_failure){const auto power=window_text(GetDlgItem(main_window,38));const auto alert=window_text(GetDlgItem(main_window,39));
            power_alert_seen=power.find(L"실패")!=std::wstring::npos&&alert.find(L"절전")!=std::wstring::npos&&IsWindowVisible(GetDlgItem(main_window,40));
            if(!power_alert_seen){std::puts("FAIL: sleep prevention failure is hidden");DestroyWindow(main_window);return;}
            save_screen("ui-power-failure.png");std::puts("POWER_FAILURE_VISIBLE=1");}
        SendMessageW(slider,TBM_SETPOS,TRUE,99);SendMessageW(main_window,WM_HSCROLL,TB_ENDTRACK,reinterpret_cast<LPARAM>(slider));
        SetWindowTextW(GetDlgItem(main_window,30),L"ROCS1");SetWindowTextW(GetDlgItem(main_window,31),L"돼지 심정지 발생");SetWindowTextW(GetDlgItem(main_window,32),L"2");SendMessageW(main_window,WM_COMMAND,33,0);if(baseline())fake_battery=true;stage=4;
    }else if(stage==4&&baseline()&&!power_alert_seen){
        const auto power=window_text(GetDlgItem(main_window,38)),alert=window_text(GetDlgItem(main_window,39));
        if(power.find(L"AC 미연결")!=std::wstring::npos&&power.find(L"18%")!=std::wstring::npos&&alert.find(L"18%")!=std::wstring::npos&&IsWindowVisible(GetDlgItem(main_window,40))){
            power_alert_seen=IsWindowEnabled(GetDlgItem(main_window,16))&&IsWindowEnabled(GetDlgItem(main_window,33));
            if(!power_alert_seen||!save_screen("ui-power-alert.png")){std::puts("FAIL: power alert blocked recording controls");DestroyWindow(main_window);return;}
            SendMessageW(main_window,WM_COMMAND,40,0);fake_battery=false;std::puts("POWER_BATTERY_ALERT=1");
        }
    }else if(stage==4&&baseline()&&!power_restored){
        const auto power=window_text(GetDlgItem(main_window,38));
        power_ack_ok=!IsWindowVisible(GetDlgItem(main_window,39))&&!IsWindowVisible(GetDlgItem(main_window,40));
        if(power.find(L"AC 연결")!=std::wstring::npos&&power.find(L"80%")!=std::wstring::npos&&power_ack_ok){power_restored=true;std::puts("POWER_RESTORED_ACK_OK=1");}
    }else if(stage==4&&unknown_during&&elapsed>2.){
        manual_unknown=true;stage=11;
    }else if(stage==11&&elapsed>2.7){
        wchar_t status[1024]{};GetWindowTextW(GetDlgItem(main_window,21),status,1024);
        if(!IsWindowEnabled(GetDlgItem(main_window,16))&&wcsstr(status,L"수동 설정 확인")){
            unknown_stopped_ok=gain==saved_gain&&preview_rate_ok&&scrolling_ok&&preflight_preview_ok&&mode_profile_ok;
            std::printf("UNKNOWN_DURING_STOPPED=%d\n",unknown_stopped_ok);stage=5;
        }
    }else if(stage==4&&elapsed>4.){SendMessageW(main_window,WM_COMMAND,16,0);stage=5;
    }else if(stage==5&&IsWindowEnabled(GetDlgItem(main_window,10))&&IsWindowEnabled(GetDlgItem(main_window,41))){
        summary_ok=summary_check();std::printf("SUMMARY_UI_OK=%d\n",summary_ok);
        outcome=gain==saved_gain&&preview_rate_ok&&scrolling_ok&&preflight_preview_ok&&mode_profile_ok&&help_hover_ok&&help_click_ok&&expanded_ok&&summary_ok&&
            (!baseline()||(power_alert_seen&&power_ack_ok&&power_restored))&&(!power_failure||power_alert_seen)&&(!unknown_during||unknown_stopped_ok)?0:1;
        DestroyWindow(main_window);
    }
    if(elapsed>20.){wchar_t status[4096]{};GetWindowTextW(GetDlgItem(main_window,21),status,4096);const auto text=std::filesystem::path(status).u8string();std::printf("timeout stage=%d status=%s\n",stage,text.c_str());DestroyWindow(main_window);}
}
// 모든 출력/INI를 시험 폴더로 격리한다. 마지막 영상 재디코딩은 축소 저장·피킹 합성도 검출한다.
int wmain(int argc,wchar_t** argv){
    if(argc<2||argc>3)return 2;destination=std::filesystem::absolute(argv[1]);std::filesystem::create_directories(destination);
    if(argc==3){unknown_start=wcscmp(argv[2],L"unknown-start")==0;unknown_during=wcscmp(argv[2],L"unknown-during")==0;rapid_switch=wcscmp(argv[2],L"rapid-switch")==0;close_preflight=wcscmp(argv[2],L"close-preflight")==0;power_failure=wcscmp(argv[2],L"power-failure")==0;low_fps=wcscmp(argv[2],L"low-fps")==0;slow_preview=wcscmp(argv[2],L"slow-preview")==0;preflight_drop=wcscmp(argv[2],L"preflight-drop")==0;low_headroom=wcscmp(argv[2],L"low-headroom")==0;preflight_slow=wcscmp(argv[2],L"preflight-slow")==0;preflight_backlog=wcscmp(argv[2],L"preflight-backlog")==0;}
    manual_unknown=unknown_start;
    g_config.save_dir=destination.u8string();g_config.fps=low_fps?1:30;g_config.segment_seconds=1;g_config.width=640;g_config.height=480;
    g_config.camera_id="fixture:stable";g_config.input_format="MJPG";g_config.frame_interval=low_fps?10000000:333333;
    g_config.manual_profiles["fixture:stable"]["gain"]=saved_gain;g_ini_path=(destination/"preferences.ini").u8string();
    g_config.manual_profiles["fixture:secondary"]["gain"]=104;
    HDESK original=GetThreadDesktop(GetCurrentThreadId());auto name=L"PigRecWorkflow-"+std::to_wstring(GetCurrentProcessId());
    HDESK isolated=CreateDesktopW(name.c_str(),nullptr,nullptr,0,GENERIC_ALL,nullptr);if(!isolated||!SetThreadDesktop(isolated))return 3;
    CoInitializeEx(nullptr,COINIT_APARTMENTTHREADED);started=std::chrono::steady_clock::now();auto timer=SetTimer(nullptr,0,100,check);
    UiServices services;
    services.preflight_duration_seconds=2.0;
    services.preflight_diagnostics_directory=destination/"preflight-diagnostics";
    services.preview_work_hook=[]{if(delay_preview)std::this_thread::sleep_for(std::chrono::milliseconds(250));};
    services.preflight_phase_hook=[](const std::string& phase){
        if(phase=="collect"){preflight_phase=1;collect_begin_count=full_captures.load();}
        else if(phase=="throughput"){collected_count=full_captures.load()-collect_begin_count.load();preflight_phase=2;}
        else if(phase=="paced")preflight_phase=3;
        else if(phase=="complete")preflight_phase=4;
        else if(phase=="throughput_frame"&&low_headroom)std::this_thread::sleep_for(std::chrono::milliseconds(40));
        else if(phase=="paced_frame"&&preflight_backlog)std::this_thread::sleep_for(std::chrono::milliseconds(330));
    };
    services.realtime_encoder="libx264"; // 장비 없는 UI 회귀는 사용자의 GPU/드라이버 상태에 의존하지 않는다.
    services.power_query=[](SYSTEM_POWER_STATUS& status,DWORD& error){++power_queries;status={};error=0;const bool battery=fake_battery.load();status.ACLineStatus=static_cast<BYTE>(battery?0:1);status.BatteryFlag=static_cast<BYTE>(battery?2:8);status.BatteryLifePercent=static_cast<BYTE>(battery?18:80);status.SystemStatusFlag=0;status.BatteryLifeTime=battery?1800:0xffffffff;status.BatteryFullLifeTime=14400;return true;};
    services.execution_request=[](EXECUTION_STATE flags)->EXECUTION_STATE{if(flags&ES_SYSTEM_REQUIRED){++awake_begins;if(power_failure){SetLastError(ERROR_NOT_SUPPORTED);return 0;}}else ++awake_ends;return ES_CONTINUOUS;};
    {MainWindow window(GetModuleHandleW(nullptr),SW_SHOWNOACTIVATE,g_config,std::move(services));window.run();}KillTimer(nullptr,timer);
    if(headroom_reader.joinable())headroom_reader.join();
    int decoded=0;
    for(const auto& session:std::filesystem::directory_iterator(destination)){
        if(!session.is_directory())continue;
        // 실제로 촬영 중 생성된 MP4를 독립 재디코딩한다. 제품 종료의 count 확인보다 강한 QA 검사다.
        for(const auto& file:std::filesystem::recursive_directory_iterator(session.path())){
            if(file.path().extension()!=L".mp4")continue;
            cv::VideoCapture video(file.path().u8string(),cv::CAP_FFMPEG);if(!video.isOpened())outcome=1;cv::Mat frame;
            while(video.read(frame)){
                if(frame.size()!=cv::Size(640,480)){std::puts("FAIL: saved video uses preview dimensions");outcome=1;}
                std::vector<cv::Mat> channels;cv::split(frame,channels);cv::Mat delta;cv::absdiff(channels[0],channels[1],delta);double max=0;cv::minMaxLoc(delta,nullptr,&max);if(max>3)outcome=1;++decoded;
            }
        }
    }
    if(!preview_captures||(!unknown_start&&!rapid_switch&&!full_captures)){std::puts("FAIL: required capture paths were not exercised");outcome=1;}
    if(unknown_start&&(full_captures||decoded)){std::puts("FAIL: unknown manual state reached recording capture");outcome=1;}
    if(low_fps){if(!low_fps_prompt||telemetry_active||decoded||stage!=52||collected_count!=2){std::puts("FAIL: 1 FPS preflight did not reach a cancellable confirmation with two real samples");outcome=1;}std::printf("LOW_FPS_PREFLIGHT_OK=%d LOW_FPS_COLLECTED=%llu\n",outcome==0,static_cast<unsigned long long>(collected_count.load()));}
    if(low_headroom){if(!headroom_prompt||telemetry_active||decoded||stage!=52){std::puts("FAIL: low burst capacity did not reach paced confirmation with an explicit warning");outcome=1;}std::printf("LOW_HEADROOM_PACED_PASS=%d\n",outcome==0);}
    if(close_preflight){if(unexpected_preflight_dialogs||telemetry_active||decoded||stage!=31){std::puts("FAIL: closing preflight opened a prompt or began a recording");outcome=1;}std::printf("CLOSE_PREFLIGHT_OK=%d\n",outcome==0);}
    if(preflight_drop&&(!drop_injected||telemetry_active||decoded||stage!=61)){std::puts("FAIL: paced preflight drop did not block recording safely");outcome=1;}
    if(preflight_failure_case()&&(!diagnostics_ok||telemetry_active||decoded||stage!=61)){std::puts("FAIL: failed paced preflight did not expose diagnostics and block recording safely");outcome=1;}
    if(!load_config(g_ini_path)||g_config.input_format!=(rapid_switch?"RGB24":"MJPG")||g_config.frame_interval!=(low_fps?10000000:333333)||g_config.manual_profiles["fixture:stable"]["gain"]!=(rapid_switch?137:saved_gain)){
        std::printf("FAIL: preferences did not persist selected mode and gain (A=%ld format=%s)\n",g_config.manual_profiles["fixture:stable"]["gain"],g_config.input_format.c_str());outcome=1;
    }
    if(rapid_switch){if(g_config.manual_profiles["fixture:secondary"]["gain"]!=126){std::printf("FAIL: switched-away device profile was not persisted (B=%ld)\n",g_config.manual_profiles["fixture:secondary"]["gain"]);outcome=1;}std::printf("RAPID_CLOSE_PROFILES_OK=%d\n",outcome==0);}
    if(!power_queries){std::puts("FAIL: injected power query was never used");outcome=1;}
    if(!unknown_start&&!rapid_switch&&!close_preflight&&!low_fps&&!low_headroom&&!preflight_failure_case()&&(!awake_begins||(!power_failure&&!awake_ends))){std::puts("FAIL: injected sleep prevention lifecycle was not exercised");outcome=1;}
    std::printf("POWER_QUERIES=%u AWAKE_BEGIN=%u AWAKE_END=%u\n",power_queries.load(),awake_begins.load(),awake_ends.load());
    std::printf("PREVIEW_CAPTURES=%llu FULL_CAPTURES=%llu\n",static_cast<unsigned long long>(preview_captures),static_cast<unsigned long long>(full_captures));std::printf("DECODED=%d\n",decoded);
    if(slow_preview)std::printf("SLOW_PREVIEW_EXERCISED=%d\n",delay_preview?1:0);
    CoUninitialize();SetThreadDesktop(original);CloseDesktop(isolated);return outcome;
}

