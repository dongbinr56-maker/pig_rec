// 인수인계: DirectShow 장치 식별·모드 협상·수동 촬영 옵션·프레임 전달 구현.
// 수집/저장 작업 스레드가 CameraDevice를 직렬 호출한다. DirectShow 콜백은
// MJPG를 한 번 소유 복사한 뒤 녹화 FIFO와 독립 미리보기 슬롯에 참조를 공유한다.
// JPEG 디코딩은 수신 콜백 밖에서, 느린 옵션 조회는 별도 MTA 스레드에서 수행한다.
// 시각은 호스트 수신 기준이며 센서 노출 시간·센서 내부 프레임 누락은 이 모듈에서 모른다.
#include "camera.h"
#include <windows.h>
#include <dshow.h>
#include <dvdmedia.h>
#include <wrl/client.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <deque>
#include <limits>
#include <mutex>
#include <set>
#include <sstream>
#include <thread>

using Microsoft::WRL::ComPtr;
namespace {
// qedit.h is absent from current SDKs. These are the published Sample Grabber COM ABIs.
MIDL_INTERFACE("0579154A-2B53-4994-B0D0-E773148EFF85") GrabberCallback : IUnknown {
    virtual HRESULT STDMETHODCALLTYPE SampleCB(double, IMediaSample*) = 0;
    virtual HRESULT STDMETHODCALLTYPE BufferCB(double, BYTE*, long) = 0;
};
MIDL_INTERFACE("6B652FFF-11FE-4FCE-92AD-0266B5D7C78F") Grabber : IUnknown {
    virtual HRESULT STDMETHODCALLTYPE SetOneShot(BOOL) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetMediaType(const AM_MEDIA_TYPE*) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetConnectedMediaType(AM_MEDIA_TYPE*) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetBufferSamples(BOOL) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetCurrentBuffer(long*, long*) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetCurrentSample(IMediaSample**) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetCallback(GrabberCallback*, long) = 0;
};
const CLSID null_renderer_class = {0xC1F400A4,0x3F08,0x11D3,{0x9F,0x0B,0x00,0x60,0x08,0x03,0x9E,0x37}};
const CLSID grabber_class = {0xC1F400A0,0x3F08,0x11D3,{0x9F,0x0B,0x00,0x60,0x08,0x03,0x9E,0x37}};
// COM 초기화와 해제는 같은 스레드에서 균형을 맞춘다. Native의 첫 멤버이므로
// 그래프의 COM 포인터가 모두 해제된 뒤 아파트먼트를 해제하게 된다.
struct ComScope {
    HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    ~ComScope() { if (SUCCEEDED(hr)) CoUninitialize(); }
};
std::string narrow(const wchar_t* value) {
    if (!value) return {};
    const int count = WideCharToMultiByte(CP_UTF8,0,value,-1,nullptr,0,nullptr,nullptr);
    if (count <= 1) return {};
    std::string out(static_cast<size_t>(count), '\0');
    WideCharToMultiByte(CP_UTF8,0,value,-1,out.data(),count,nullptr,nullptr);
    out.pop_back(); return out;
}
void free_media(AM_MEDIA_TYPE& mt) {
    CoTaskMemFree(mt.pbFormat); mt.pbFormat = nullptr;
    if (mt.pUnk) { mt.pUnk->Release(); mt.pUnk = nullptr; }
}
struct Media {
    AM_MEDIA_TYPE* value = nullptr;
    ~Media() { if (value) { free_media(*value); CoTaskMemFree(value); } }
};
bool video_fields(AM_MEDIA_TYPE& mt, BITMAPINFOHEADER*& bitmap, REFERENCE_TIME*& interval) {
    if (!mt.pbFormat) return false;
    if (mt.formattype == FORMAT_VideoInfo && mt.cbFormat >= sizeof(VIDEOINFOHEADER)) {
        auto* v = reinterpret_cast<VIDEOINFOHEADER*>(mt.pbFormat); bitmap=&v->bmiHeader; interval=&v->AvgTimePerFrame; return true;
    }
    if (mt.formattype == FORMAT_VideoInfo2 && mt.cbFormat >= sizeof(VIDEOINFOHEADER2)) {
        auto* v = reinterpret_cast<VIDEOINFOHEADER2*>(mt.pbFormat); bitmap=&v->bmiHeader; interval=&v->AvgTimePerFrame; return true;
    }
    return false;
}
// 지원하는 비압축 입력의 메모리 배치이다. 색 변환 뒤의 BGR24를 보존하는 것은
// YUV 변환 전 센서/색차 데이터까지 보존한다는 뜻이 아니다.
enum class RawLayout { Bgr24, Bgra32, Nv12, Yuy2, Uyvy };
RawLayout raw_layout(const GUID& subtype) {
    if (subtype==MEDIASUBTYPE_NV12) return RawLayout::Nv12;
    if (subtype==MEDIASUBTYPE_YUY2) return RawLayout::Yuy2;
    if (subtype==MEDIASUBTYPE_UYVY) return RawLayout::Uyvy;
    if (subtype==MEDIASUBTYPE_RGB32) return RawLayout::Bgra32;
    return RawLayout::Bgr24;
}
bool native_delivery(const GUID& subtype) {
    return subtype==MEDIASUBTYPE_MJPG || subtype==MEDIASUBTYPE_NV12 || subtype==MEDIASUBTYPE_YUY2 ||
           subtype==MEDIASUBTYPE_UYVY || subtype==MEDIASUBTYPE_RGB24 || subtype==MEDIASUBTYPE_RGB32;
}
// 드라이버가 알려준 크기/stride를 먼저 검증한다. NV12는 Y 뒤에 UV 반높이
// 평면이 이어지므로 총 행 수와 짝수 크기 제약을 일반 RGB처럼 처리하면 안 된다.
bool raw_geometry(RawLayout layout,int width,int height,int stride,int& rows,int& type) {
    if (width<=0 || height<=0 || stride<=0) return false;
    const int channels=layout==RawLayout::Bgr24 ? 3 : layout==RawLayout::Bgra32 ? 4 : layout==RawLayout::Nv12 ? 1 : 2;
    if (static_cast<std::int64_t>(width)*channels>stride) return false;
    if ((layout==RawLayout::Nv12 || layout==RawLayout::Yuy2 || layout==RawLayout::Uyvy) && width%2) return false;
    if (layout==RawLayout::Nv12 && (height%2 || height>std::numeric_limits<int>::max()/3*2)) return false;
    rows=layout==RawLayout::Nv12 ? height+height/2 : height;
    type=CV_MAKETYPE(CV_8U,channels); return true;
}
// RGB의 DWORD 행 정렬과 biSizeImage에 포함된 패딩을 고려한다. NV12의
// Y/UV pitch가 같다는 현재 수신 계약을 사용하며 잘못된 배치는 연결 단계에서 거부한다.
bool delivery_stride(const BITMAPINFOHEADER& bitmap,RawLayout layout,int& stride) {
    if (bitmap.biWidth<=0 || bitmap.biHeight==0 || bitmap.biHeight==std::numeric_limits<LONG>::lowest()) return false;
    const int height=std::abs(bitmap.biHeight);
    const int channels=layout==RawLayout::Bgr24 ? 3 : layout==RawLayout::Bgra32 ? 4 : layout==RawLayout::Nv12 ? 1 : 2;
    std::int64_t pitch=static_cast<std::int64_t>(bitmap.biWidth)*channels;
    if (layout==RawLayout::Bgr24 || layout==RawLayout::Bgra32) pitch=(pitch+3)/4*4;
    const std::int64_t rows=layout==RawLayout::Nv12 ? static_cast<std::int64_t>(height)+height/2 : height;
    // biSizeImage에는 행 패딩이 포함될 수 있다. NV12의 Y/UV는 같은 pitch를 사용한다.
    if (bitmap.biSizeImage && bitmap.biSizeImage%rows==0) {
        const auto reported=static_cast<std::int64_t>(bitmap.biSizeImage)/rows;
        if (reported>=pitch) pitch=reported;
    }
    if (pitch>std::numeric_limits<int>::max()) return false;
    stride=static_cast<int>(pitch); int checked_rows=0,type=0;
    return raw_geometry(layout,bitmap.biWidth,height,stride,checked_rows,type);
}
// JPEG 수신 경계의 SOI/SOF/SOS/EOI와 원본 해상도 검사다. 전체 디코딩 성공이나
// 픽셀 무손실을 증명하지 않는다. native H.264 직접 저장에서는 FFmpeg가 JPEG를
// 디코딩하며, 이 함수는 별도의 영상 품질(QC) 디코딩을 수행하지 않는다.
bool jpeg_packet_valid(const cv::Mat& packet,const cv::Size& expected) {
    if (packet.empty() || packet.type()!=CV_8UC1 || !packet.isContinuous() || packet.total()<4) return false;
    const auto* p=packet.ptr<BYTE>(); const size_t size=packet.total();
    if (p[0]!=0xff || p[1]!=0xd8) return false;
    bool dimensions=false,scan=false,ended=false;
    size_t pos=2;
    while (pos<size) {
        if (p[pos++]!=0xff) { if (scan) continue; return false; }
        while (pos<size && p[pos]==0xff) ++pos;
        if (pos==size) return false;
        const BYTE marker=p[pos++];
        if (scan && (marker==0 || (marker>=0xd0 && marker<=0xd7))) continue;
        if (marker==0xd9) { ended=true; break; }
        if (marker==0xd8 || marker==0 || (marker>=0xd0 && marker<=0xd7)) return false;
        if (pos+2>size) return false;
        const size_t length=(static_cast<size_t>(p[pos])<<8)|p[pos+1];
        if (length<2 || length>size-pos) return false;
        const bool sof=(marker>=0xc0 && marker<=0xcf && marker!=0xc4 && marker!=0xc8 && marker!=0xcc);
        if (sof) {
            if (length<8 || p[pos+2]!=8) return false;
            const int height=(static_cast<int>(p[pos+3])<<8)|p[pos+4];
            const int width=(static_cast<int>(p[pos+5])<<8)|p[pos+6];
            if (cv::Size(width,height)!=expected) return false;
            dimensions=true;
        }
        if (marker==0xda) { if (!dimensions) return false; scan=true; }
        pos+=length;
    }
    return dimensions && scan && ended;
}
std::string subtype_name(const GUID& subtype) {
    if (subtype == MEDIASUBTYPE_RGB24) return "RGB24";
    if (subtype == MEDIASUBTYPE_RGB32) return "RGB32";
    const auto code = subtype.Data1;
    std::string tag;
    for (unsigned i=0;i<4;++i) { const char c=static_cast<char>((code>>(i*8))&255); if (c<32 || c>126) { tag.clear(); break; } tag+=c; }
    if (!tag.empty()) return tag;
    wchar_t text[64]{}; StringFromGUID2(subtype,text,64); return narrow(text);
}
ComPtr<IEnumMoniker> device_monikers() {
    ComPtr<ICreateDevEnum> devices; ComPtr<IEnumMoniker> result;
    if (SUCCEEDED(CoCreateInstance(CLSID_SystemDeviceEnum,nullptr,CLSCTX_INPROC_SERVER,IID_PPV_ARGS(&devices))))
        devices->CreateClassEnumerator(CLSID_VideoInputDeviceCategory,&result,0);
    return result;
}
std::string moniker_id(IMoniker* moniker) {
    LPOLESTR value=nullptr; std::string id;
    if (SUCCEEDED(moniker->GetDisplayName(nullptr,nullptr,&value))) id=narrow(value);
    CoTaskMemFree(value); return id;
}
// 재열거한 모니커 문자열이 선택 ID와 같은 장치만 연결한다. 제품명이 같거나
// USB 연결 순서가 바뀌어도 OpenCV 인덱스와 대응시켜 다른 장치를 열지 않는다.
ComPtr<IBaseFilter> bind_device(const std::string& id) {
    auto list=device_monikers(); if (!list) return {};
    ComPtr<IMoniker> moniker;
    while (list->Next(1,&moniker,nullptr)==S_OK) {
        if (moniker_id(moniker.Get())==id) {
            ComPtr<IBaseFilter> filter;
            moniker->BindToObject(nullptr,nullptr,IID_PPV_ARGS(&filter)); return filter;
        }
        moniker.Reset();
    }
    return {};
}
ComPtr<IPin> capture_pin(IBaseFilter* filter) {
    ComPtr<ICaptureGraphBuilder2> builder; ComPtr<IPin> pin;
    if (SUCCEEDED(CoCreateInstance(CLSID_CaptureGraphBuilder2,nullptr,CLSCTX_INPROC_SERVER,IID_PPV_ARGS(&builder))))
        builder->FindPin(filter,PINDIR_OUTPUT,&PIN_CATEGORY_CAPTURE,&MEDIATYPE_Video,FALSE,0,&pin);
    return pin;
}
// 드라이버 모드의 기본 간격, 제공된 FPS 목록, 간격 범위 양 끝을 수집한다.
// 연속 범위 내부의 모든 크기/FPS 조합을 합성하지 않는다. 선택한 항목조차
// 실제 연결은 실패할 수 있어 open()에서 SetFormat 및 협상 결과를 다시 검사한다.
std::vector<CameraMode> device_modes(IBaseFilter* filter) {
    std::vector<CameraMode> modes;
    auto pin=capture_pin(filter); if (!pin) return modes;
    ComPtr<IAMStreamConfig> config; if (FAILED(pin.As(&config))) return modes;
    ComPtr<IAMVideoControl> video; filter->QueryInterface(IID_PPV_ARGS(&video));
    int count=0, bytes=0;
    if (FAILED(config->GetNumberOfCapabilities(&count,&bytes)) || bytes < static_cast<int>(sizeof(VIDEO_STREAM_CONFIG_CAPS))) return modes;
    std::vector<BYTE> caps(static_cast<size_t>(bytes));
    for (int i=0;i<count;++i) {
        Media mt; if (FAILED(config->GetStreamCaps(i,&mt.value,caps.data())) || !mt.value) continue;
        BITMAPINFOHEADER* bitmap=nullptr; REFERENCE_TIME* period=nullptr;
        if (!video_fields(*mt.value,bitmap,period) || bitmap->biWidth<=0 || bitmap->biHeight==0 || bitmap->biHeight==std::numeric_limits<LONG>::lowest()) continue;
        const int width=bitmap->biWidth, height=std::abs(bitmap->biHeight);
        std::set<LONGLONG> periods;
        if (*period>0) periods.insert(*period);
        if (video) {
            LONG length=0; LONGLONG* list=nullptr;
            if (SUCCEEDED(video->GetFrameRateList(pin.Get(),i,SIZE{width,height},&length,&list)) && list) {
                for (LONG j=0;j<length;++j) if (list[j]>0) periods.insert(list[j]);
            }
            CoTaskMemFree(list);
        }
        const auto* range=reinterpret_cast<const VIDEO_STREAM_CONFIG_CAPS*>(caps.data());
        if (range->MinFrameInterval>0) periods.insert(range->MinFrameInterval);
        if (range->MaxFrameInterval>0) periods.insert(range->MaxFrameInterval);
        for (auto interval:periods) {
            CameraMode mode{width,height,10000000.0/static_cast<double>(interval),subtype_name(mt.value->subtype),i,interval};
            mode.min_frame_interval=range->MinFrameInterval; mode.max_frame_interval=range->MaxFrameInterval;
            mode.min_width=range->MinOutputSize.cx; mode.max_width=range->MaxOutputSize.cx; mode.width_step=range->OutputGranularityX;
            mode.min_height=range->MinOutputSize.cy; mode.max_height=range->MaxOutputSize.cy; mode.height_step=range->OutputGranularityY;
            if (std::none_of(modes.begin(),modes.end(),[&](const CameraMode& x) { return x.width==width && x.height==height && x.format==mode.format && x.frame_interval==interval; })) modes.push_back(mode);
        }
    }
    std::sort(modes.begin(),modes.end(),[](const CameraMode& a,const CameraMode& b) {
        if (a.width!=b.width) return a.width>b.width;
        if (a.height!=b.height) return a.height>b.height;
        if (a.fps!=b.fps) return a.fps>b.fps;
        return a.format<b.format;
    });
    return modes;
}
// 표준 IAMCameraControl 7개와 IAMVideoProcAmp 10개만 다룬다. 제조사 전용
// 확장 옵션을 검색하는 테이블이 아니며 드라이버가 GetRange를 제공한 항목만 노출한다.
struct ControlSpec { const char* key; const char* name; long property; bool camera; };
const ControlSpec specs[] = {
    {"exposure",u8"노출",CameraControl_Exposure,true},{"focus",u8"포커스",CameraControl_Focus,true},
    {"zoom",u8"줌",CameraControl_Zoom,true},{"iris",u8"조리개",CameraControl_Iris,true},
    {"pan",u8"팬",CameraControl_Pan,true},{"tilt",u8"틸트",CameraControl_Tilt,true},{"roll",u8"회전",CameraControl_Roll,true},
    {"brightness",u8"밝기",VideoProcAmp_Brightness,false},{"contrast",u8"대비",VideoProcAmp_Contrast,false},
    {"hue",u8"색조",VideoProcAmp_Hue,false},{"saturation",u8"채도",VideoProcAmp_Saturation,false},
    {"sharpness",u8"선명도",VideoProcAmp_Sharpness,false},{"gamma",u8"감마",VideoProcAmp_Gamma,false},
    {"color_enable",u8"컬러",VideoProcAmp_ColorEnable,false},{"white_balance",u8"화이트밸런스",VideoProcAmp_WhiteBalance,false},
    {"backlight",u8"역광 보정",VideoProcAmp_BacklightCompensation,false},{"gain",u8"게인",VideoProcAmp_Gain,false}
};
std::int64_t wall_us() { return std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::system_clock::now().time_since_epoch()).count(); }
} // namespace

// 소유 작업 스레드에서 생성/파괴한다. 콜백은 큐 전용 mutex로 보호하고,
// controls/requests는 관측 스레드 실행 동안 변경하지 않는다. close/set_control은
// 관측을 먼저 join하므로 그 스레드가 아래 COM 포인터를 읽는 동안 해제되지 않는다.
struct CameraDevice::Native {
    ComScope com;
    ComPtr<IGraphBuilder> graph;
    ComPtr<ICaptureGraphBuilder2> builder;
    ComPtr<IBaseFilter> source, grab_filter, sink;
    ComPtr<Grabber> grab;
    ComPtr<IMediaControl> run;
    ComPtr<IMediaEvent> events;
    ComPtr<IAMCameraControl> cam;
    ComPtr<IAMVideoProcAmp> proc;
    std::vector<CameraControl> controls;
    std::vector<ControlObservation> requests;
    std::string id;
    CameraReceipt last_receipt{};
    // DirectShow 샘플 메모리는 콜백 반환 뒤 재사용될 수 있으므로 원시 버퍼를 먼저
    // 소유 복사한다. 그 복사본의 참조는 공유하며 frames와 진단 누계는 mutex로 보호한다.
    struct Callback final : GrabberCallback {
        std::atomic<ULONG> refs{1};
        std::mutex mutex;
        std::condition_variable ready;
        // FIFO 잠금과 분리한다. 수신 콜백은 preview sink 잠금을 기다리지 않고
        // 소유 JPEG 참조를 전달하며, 교체/해제는 소유 스레드가 직렬화한다.
        std::mutex preview_mutex;
        MjpgPreviewSink preview_sink;
        struct Received { cv::Mat pixels; CameraReceipt receipt; };
        std::deque<Received> frames;
        int width=0,height=0,stride=0;
        RawLayout layout=RawLayout::Bgr24;
        bool bottom_up=true, stopped=false, compressed_mjpg=false;
        std::chrono::steady_clock::time_point accept_after{};
        std::uint64_t dropped=0, received_count=0;
        double total_copy_ms=0, total_decode_ms=0;
        std::uint64_t decoded_frames=0, decode_failures=0, preview_skipped=0;
        std::uint64_t invalid_buffers=0, queue_overflows=0, copy_failures=0;
        CameraReceipt latest_receipt{};
        HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id,void** out) override {
            if (!out) return E_POINTER; *out=nullptr;
            if (id==IID_IUnknown || id==__uuidof(GrabberCallback)) { *out=static_cast<GrabberCallback*>(this); AddRef(); return S_OK; }
            return E_NOINTERFACE;
        }
        ULONG STDMETHODCALLTYPE AddRef() override { return ++refs; }
        ULONG STDMETHODCALLTYPE Release() override { const auto n=--refs; if (!n) delete this; return n; }
        HRESULT STDMETHODCALLTYPE SampleCB(double,IMediaSample*) override { return S_OK; }
        // 전달되는 double 스트림 시각 대신 콜백 진입 시 호스트의 두 시계를 읽는다.
        // 색 변환/디코딩은 소비자에 맡겨 장치 콜백 체류 시간을 줄인다.
        HRESULT STDMETHODCALLTYPE BufferCB(double,BYTE* bytes,long length) override {
            const CameraReceipt receipt{std::chrono::steady_clock::now(),wall_us()};
            int rows=0,type=0;
            const bool invalid=!bytes || width<=0 || height<=0 || length<=0 ||
                (!compressed_mjpg && (!raw_geometry(layout,width,height,stride,rows,type) || length < static_cast<std::int64_t>(stride)*rows));
            if (invalid) {
                std::lock_guard<std::mutex> lock(mutex);
                ++received_count; ++dropped; ++invalid_buffers; latest_receipt=receipt;
                return S_OK;
            }
            try {
                cv::Mat frame;
                if (compressed_mjpg) {
                    // Windows 전체 해상도 디코더를 거치지 않고 JPEG 바이트를 보존한다.
                    frame=cv::Mat(1,length,CV_8UC1,bytes).clone();
                } else {
                    cv::Mat view(rows,width,type,bytes,static_cast<size_t>(stride));
                    // YUV는 biHeight 부호와 무관하게 위에서 아래 순서다.
                    // 원시 평면을 보존하고 색 변환은 콜백 밖의 소비자에서 수행한다.
                    if (bottom_up && (layout==RawLayout::Bgr24 || layout==RawLayout::Bgra32)) cv::flip(view,frame,0);
                    else frame=view.clone();
                }
                const double copy_ms=std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-receipt.steady).count();
                {
                    std::lock_guard<std::mutex> lock(mutex);
                    ++received_count; total_copy_ms+=copy_ms; latest_receipt=receipt;
                    // 복사 중 녹화 경계가 바뀌어도 경계 이전 수신 프레임은 다시 넣지 않는다.
                    if (stopped || receipt.steady < accept_after) return S_OK;
                    // 메모리·대기 지연을 제한한다. 초과 시 가장 오래된 프레임을 버리고
                    // 실제 큐 손실로 집계하며, 미리보기용 의도적 생략과 구분한다.
                    if (frames.size()>=8) { frames.pop_front(); ++dropped; ++queue_overflows; }
                    // frame은 이미 콜백 버퍼를 복사한 소유 Mat이다. FIFO와 미리보기가
                    // 같은 불변 JPEG를 공유하므로 두 번째 바이트 복사를 만들지 않는다.
                    frames.push_back({frame,receipt}); ready.notify_one();
                }
                if (compressed_mjpg) {
                    std::unique_lock<std::mutex> preview_lock(preview_mutex,std::try_to_lock);
                    if (preview_lock.owns_lock() && preview_sink) {
                        // 화면 게시 실패가 정상 FIFO 프레임을 저장 손실로 오인하게 하지 않는다.
                        try { preview_sink(frame,receipt); } catch (...) {}
                    }
                }
            } catch (...) {
                const double copy_ms=std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-receipt.steady).count();
                std::lock_guard<std::mutex> lock(mutex); ++received_count; ++dropped; ++copy_failures;
                total_copy_ms+=copy_ms; latest_receipt=receipt;
            }
            return S_OK;
        }
    };
    ComPtr<Callback> callback;
    // 그래프를 정지하고 콜백 등록을 해제한 뒤 대기 소비자를 깨운다.
    // CameraDevice::close는 이 해제 전에 미리보기 sink와 관측 스레드를 종료한다.
    ~Native() {
        if (run) run->Stop();
        if (grab) grab->SetCallback(nullptr,1);
        if (callback) { std::lock_guard<std::mutex> lock(callback->mutex); callback->stopped=true; callback->ready.notify_all(); }
    }
    HRESULT get(const ControlSpec& s,long* value,long* flags) const {
        return s.camera ? (cam ? cam->Get(s.property,value,flags):E_NOINTERFACE) : (proc ? proc->Get(s.property,value,flags):E_NOINTERFACE);
    }
    HRESULT set(const ControlSpec& s,long value) const {
        return s.camera ? (cam ? cam->Set(s.property,value,CameraControl_Flags_Manual):E_NOINTERFACE) : (proc ? proc->Set(s.property,value,VideoProcAmp_Flags_Manual):E_NOINTERFACE);
    }
};

// latest는 완전히 끝난 조회 묶음만 교체한다. 느린 드라이버를 기다리는 동안
// 영상 저장은 직전 묶음을 사용할 수 있으며, 신선도 한계 판단은 호출부의 책임이다.
struct CameraDevice::Telemetry {
    std::mutex mutex;
    std::condition_variable wake;
    bool stopping=false;
    SettingsSnapshot latest;
    std::thread monitor;
};

// FriendlyName은 표시용이고 id는 연결용이다. 모드 확인을 위해 소스 필터를
// 바인딩하지만 여기서는 스트리밍 그래프를 Run하지 않는다.
std::vector<CameraInfo> enumerate_cameras() {
    ComScope com;
    std::vector<CameraInfo> result;
    auto list=device_monikers(); if (!list) return result;
    ComPtr<IMoniker> moniker;
    while (list->Next(1,&moniker,nullptr)==S_OK) {
        CameraInfo info{}; info.index=static_cast<int>(result.size()); info.id=moniker_id(moniker.Get());
        info.capability_notes=u8"드라이버가 나열한 해상도·FPS와 표준 DirectShow 촬영 옵션을 지원합니다. 선택한 모드는 연결 후 재검증합니다. 연속 범위의 임의 조합과 제조사 전용 확장 옵션은 지원하지 않습니다.";
        ComPtr<IPropertyBag> bag;
        if (SUCCEEDED(moniker->BindToStorage(nullptr,nullptr,IID_PPV_ARGS(&bag)))) {
            VARIANT name; VariantInit(&name);
            if (SUCCEEDED(bag->Read(L"FriendlyName",&name,nullptr)) && name.vt==VT_BSTR) info.name=narrow(name.bstrVal);
            VariantClear(&name);
        }
        if (info.name.empty()) info.name="Windows video device";
        ComPtr<IBaseFilter> filter;
        if (SUCCEEDED(moniker->BindToObject(nullptr,nullptr,IID_PPV_ARGS(&filter)))) info.modes=device_modes(filter.Get());
        if (!info.modes.empty()) { const auto& m=info.modes.front(); info.width=m.width; info.height=m.height; info.fps=m.fps; }
        result.push_back(std::move(info)); moniker.Reset();
    }
    return result;
}
CameraDevice::CameraDevice() = default;
CameraDevice::~CameraDevice() { close(); }
// 호환 오버로드는 현재 열거 목록을 기준으로 선택한다. 새 호출부에서 영구적인
// 장치/모드 식별에 이 index와 정수 FPS만 저장하면 형식 구분을 잃을 수 있다.
bool CameraDevice::open(int index,int width,int height,int fps) {
    const auto devices=enumerate_cameras();
    if (index<0 || static_cast<size_t>(index)>=devices.size()) { error_="Selected camera is disconnected"; return false; }
    const auto& device=devices[static_cast<size_t>(index)];
    const auto it=std::find_if(device.modes.begin(),device.modes.end(),[&](const CameraMode& m) { return m.width==width && m.height==height && std::abs(m.fps-fps)<0.1; });
    if (it==device.modes.end()) { error_="Requested camera mode is not advertised by the driver"; return false; }
    return open(device,*it);
}
// 장치 ID, GetStreamCaps 내용, SetFormat 후 실제 소스 모드까지 순서대로 검증한다.
// 지역 Native가 실패 경로의 그래프를 정리하고 성공한 경우에만 native_로 넘긴다.
bool CameraDevice::open(const CameraInfo& device,const CameraMode& mode) {
    close(); error_.clear();
    auto n=std::make_shared<Native>(); n->id=device.id;
    const auto fail=[&](const char* message) { error_=message; return false; };
    n->source=bind_device(device.id); if (!n->source) return fail("Cannot open the selected device identity; check connection and camera permissions");
    if (FAILED(CoCreateInstance(CLSID_FilterGraph,nullptr,CLSCTX_INPROC_SERVER,IID_PPV_ARGS(&n->graph))) ||
        FAILED(CoCreateInstance(CLSID_CaptureGraphBuilder2,nullptr,CLSCTX_INPROC_SERVER,IID_PPV_ARGS(&n->builder)))) return fail("Cannot create DirectShow capture graph");
    n->builder->SetFiltergraph(n->graph.Get());
    if (FAILED(n->graph->AddFilter(n->source.Get(),L"Selected camera"))) return fail("Cannot add camera source");
    auto pin=capture_pin(n->source.Get()); ComPtr<IAMStreamConfig> config;
    if (!pin || FAILED(pin.As(&config))) return fail("Camera has no configurable capture stream");
    int count=0,bytes=0;
    if (FAILED(config->GetNumberOfCapabilities(&count,&bytes)) || bytes<=0 || mode.native_index<0 || mode.native_index>=count) return fail("Camera mode list changed; select the camera again");
    std::vector<BYTE> caps(static_cast<size_t>(bytes)); Media mt;
    if (FAILED(config->GetStreamCaps(mode.native_index,&mt.value,caps.data())) || !mt.value) return fail("Cannot read selected camera mode");
    BITMAPINFOHEADER* bitmap=nullptr; REFERENCE_TIME* interval=nullptr;
    if (!video_fields(*mt.value,bitmap,interval) || mode.frame_interval<=0 || bitmap->biWidth!=mode.width || bitmap->biHeight==std::numeric_limits<LONG>::lowest() || std::abs(bitmap->biHeight)!=mode.height || subtype_name(mt.value->subtype)!=mode.format) return fail("Selected mode no longer matches the device");
    *interval=mode.frame_interval;
    if (FAILED(config->SetFormat(mt.value))) return fail("Camera rejected the selected resolution/frame rate");
    if (FAILED(CoCreateInstance(grabber_class,nullptr,CLSCTX_INPROC_SERVER,IID_PPV_ARGS(&n->grab_filter))) || FAILED(n->grab_filter.As(&n->grab))) return fail("Windows Sample Grabber is unavailable");
    const bool compressed_mjpg=mt.value->subtype==MEDIASUBTYPE_MJPG;
    AM_MEDIA_TYPE delivery{}; delivery.majortype=MEDIATYPE_Video;
    // MJPG를 RGB로 요구하면 Windows 디코더가 병목이 될 수 있다. 지원 형식은
    // 네이티브로 받고, 나머지는 DirectShow의 RGB24 연결 가능 여부에 맡긴다.
    delivery.subtype=native_delivery(mt.value->subtype)?mt.value->subtype:MEDIASUBTYPE_RGB24;
    delivery.formattype=GUID_NULL;
    if (FAILED(n->grab->SetMediaType(&delivery))) return fail("Cannot request the selected camera delivery format");
    n->grab->SetOneShot(FALSE); n->grab->SetBufferSamples(FALSE);
    if (FAILED(n->graph->AddFilter(n->grab_filter.Get(),L"Frame receiver")) ||
        FAILED(CoCreateInstance(null_renderer_class,nullptr,CLSCTX_INPROC_SERVER,IID_PPV_ARGS(&n->sink))) ||
        FAILED(n->graph->AddFilter(n->sink.Get(),L"Null renderer")) ||
        FAILED(n->builder->RenderStream(&PIN_CATEGORY_CAPTURE,&MEDIATYPE_Video,n->source.Get(),n->grab_filter.Get(),n->sink.Get()))) return fail("Cannot connect the selected camera format; choose another advertised format");
    AM_MEDIA_TYPE connected{};
    if (FAILED(n->grab->GetConnectedMediaType(&connected))) return fail("Cannot inspect the connected camera stream");
    BITMAPINFOHEADER* actual=nullptr; REFERENCE_TIME* actual_interval=nullptr;
    const bool valid=video_fields(connected,actual,actual_interval) && actual->biWidth==mode.width &&
        actual->biHeight!=std::numeric_limits<LONG>::lowest() && std::abs(actual->biHeight)==mode.height && connected.subtype==delivery.subtype;
    if (!valid) { free_media(connected); return fail("Camera negotiated a different resolution or pixel format"); }
    // 수신 필터의 크기 확인과 별도로 소스 FPS/형식을 검증한다. 중간 변환
    // 필터의 메타데이터만 믿으면 드라이버가 바꾼 촬영 모드를 놓칠 수 있다.
    Media verified;
    BITMAPINFOHEADER* verified_bitmap=nullptr; REFERENCE_TIME* verified_interval=nullptr;
    if (FAILED(config->GetFormat(&verified.value)) || !verified.value || !video_fields(*verified.value,verified_bitmap,verified_interval) ||
        verified_bitmap->biWidth!=mode.width || verified_bitmap->biHeight==std::numeric_limits<LONG>::lowest() || std::abs(verified_bitmap->biHeight)!=mode.height ||
        verified.value->subtype!=mt.value->subtype ||
        std::llabs(*verified_interval-mode.frame_interval)>1) {
        free_media(connected); return fail("Camera negotiated a different source mode/frame rate");
    }
    n->callback.Attach(new Native::Callback());
    n->callback->width=actual->biWidth; n->callback->height=std::abs(actual->biHeight);
    n->callback->compressed_mjpg=compressed_mjpg;
    n->callback->layout=raw_layout(connected.subtype);
    if (!compressed_mjpg && !delivery_stride(*actual,n->callback->layout,n->callback->stride)) {
        free_media(connected); return fail("Camera negotiated an invalid raw pixel layout or row pitch");
    }
    n->callback->bottom_up=!compressed_mjpg && actual->biHeight>0;
    free_media(connected);
    n->source.As(&n->cam); n->source.As(&n->proc);
    // 수동 지원 항목은 현재값(조회 실패 시 기본값)을 범위/단계에 맞춰 직접 쓴다.
    // open 성공은 수동 검증 성공과 다르다. 이후 snapshot의 실제 readback까지
    // 일치해야 manual_ready()가 true가 되며 미지원 옵션도 검증 정책에 남긴다.
    for (const auto& s:specs) {
        long min=0,max=0,step=0,def=0,flags=0;
        const HRESULT hr=s.camera ? (n->cam ? n->cam->GetRange(s.property,&min,&max,&step,&def,&flags):E_NOINTERFACE) : (n->proc ? n->proc->GetRange(s.property,&min,&max,&step,&def,&flags):E_NOINTERFACE);
        if (FAILED(hr) || max<min) continue;
        long value=def,current_flags=0; n->get(s,&value,&current_flags);
        CameraControl control{s.key,s.name,min,max,std::max(1L,step),std::clamp(value,min,max),(flags&2)!=0,{}};
        ControlObservation request; request.key=s.key; request.name=s.name; request.manual_supported=control.manual_supported;
        if (control.manual_supported) {
            control.value=min+((control.value-min)/control.step)*control.step;
            control.set_ok=SUCCEEDED(n->set(s,control.value)); request.requested=control.value; request.set_ok=control.set_ok;
        }
        n->controls.push_back(control); n->requests.push_back(request);
    }
    if (FAILED(n->grab->SetCallback(n->callback.Get(),1)) || FAILED(n->graph.As(&n->run)) || FAILED(n->run->Run())) return fail("Camera stream could not start (device busy or disconnected)");
    n->graph.As(&n->events);
    native_=std::move(n); opened_=true; return true;
}
void CameraDevice::close() { set_mjpg_preview_sink({}); stop_telemetry(); native_.reset(); opened_=false; controls_.reset(); }
bool CameraDevice::is_open() const { return opened_; }
bool CameraDevice::capture(cv::Mat& frame) { return capture_impl(frame,false,0); }
bool CameraDevice::capture_recording(cv::Mat& bgr,cv::Mat& jpeg) { return capture_impl(bgr,false,0,&jpeg); }
bool CameraDevice::capture_latest(cv::Mat& bgr,cv::Mat& jpeg) { return capture_impl(bgr,true,std::numeric_limits<int>::max(),&jpeg); }
bool CameraDevice::set_mjpg_preview_sink(MjpgPreviewSink sink) {
    if (!native_ || !native_->callback || !native_->callback->compressed_mjpg) return false;
    auto& callback=*native_->callback.Get();
    std::lock_guard<std::mutex> lock(callback.preview_mutex);
    callback.preview_sink=std::move(sink);
    return true;
}
bool CameraDevice::capture_preview(cv::Mat& frame,int max_width) { return capture_impl(frame,true,std::max(1,max_width)); }
cv::Size CameraDevice::source_size() const {
    if (!native_ || !native_->callback) return {};
    return {native_->callback->width,native_->callback->height};
}
// 단일 소비자 경로. 입력 대기(false)와 그래프 오류(false+오류 상태)를 구분해
// 호출부가 저장 공간 검사와 종료 명령을 계속 처리할 수 있게 한다.
bool CameraDevice::capture_impl(cv::Mat& frame,bool preview,int max_width,cv::Mat* jpeg) {
    if (jpeg) jpeg->release();
    frame.release(); if (!native_ || !native_->callback) return false;
    if (native_->events) {
        long code=0; LONG_PTR first=0,second=0;
        while (native_->events->GetEvent(&code,&first,&second,0)==S_OK) {
            native_->events->FreeEventParams(code,first,second);
            if (code==EC_ERRORABORT || code==EC_DEVICE_LOST) {
                error_="Camera stream failed or device disconnected"; opened_=false; return false;
            }
        }
    }
    auto& cb=*native_->callback.Get(); std::unique_lock<std::mutex> lock(cb.mutex);
    cb.ready.wait_for(lock,std::chrono::milliseconds(100),[&] { return cb.stopped || !cb.frames.empty(); });
    if (cb.frames.empty()) return false;
    // 대기/호환 소비자는 최신 장면을 우선한다. 본 녹화/준비 수집은 preview=false로
    // FIFO 순서와 원래 수신 시각을 보존한다. native MJPG 화면의 sink와는 별도 경로다.
    if (preview && cb.frames.size()>1) {
        cb.preview_skipped+=cb.frames.size()-1;
        auto latest=std::move(cb.frames.back()); cb.frames.clear(); cb.frames.push_back(std::move(latest));
    }
    native_->last_receipt=cb.frames.front().receipt;
    cv::Mat payload=std::move(cb.frames.front().pixels); cb.frames.pop_front();
    const bool compressed_mjpg=cb.compressed_mjpg;
    const RawLayout layout=cb.layout;
    const cv::Size source(cb.width,cb.height);
    // 이후 payload는 소비자 소유다. 무거운 변환 동안 큐 잠금을 유지하지 않는다.
    lock.unlock();
    const auto fit_preview=[&](cv::Mat& image) {
        if (preview && image.cols>max_width) {
            const double scale=static_cast<double>(max_width)/image.cols;
            cv::Mat resized;
            cv::resize(image,resized,cv::Size(max_width,std::max(1,cvRound(image.rows*scale))),0,0,cv::INTER_AREA);
            image=std::move(resized);
        }
    };
    // 녹화 입력은 JPEG 소유 참조만 이동하며 이곳에서 디코딩/재인코딩하지 않는다.
    // 미리보기와 공유할 수 있으므로 반환 바이트는 불변으로 취급한다.
    if (compressed_mjpg && jpeg) {
        if (jpeg_packet_valid(payload,source)) { *jpeg=std::move(payload); return true; }
        error_="Native MJPEG packet has invalid framing or dimensions";
        std::lock_guard<std::mutex> guard(cb.mutex); ++cb.dropped; ++cb.invalid_buffers;
        return false;
    }
    // 표시 경로만 JPEG 1/2·1/4·1/8 디코딩을 선택한다. 작은 입력을 확대하지
    // 않으며 source_size는 그대로 유지한다. 비압축 입력은 BGR 변환 후 표시 크기를 줄인다.
    int factor=1;
    if (preview) while (factor<8 && (source.width+factor-1)/factor>max_width) factor*=2;
    const cv::Size expected((source.width+factor-1)/factor,(source.height+factor-1)/factor);
    const int color_mode=factor==8 ? cv::IMREAD_REDUCED_COLOR_8 : factor==4 ? cv::IMREAD_REDUCED_COLOR_4 : factor==2 ? cv::IMREAD_REDUCED_COLOR_2 : cv::IMREAD_COLOR;
    const auto decode_begin=std::chrono::steady_clock::now();
    try {
        if (compressed_mjpg) frame=cv::imdecode(payload,color_mode|cv::IMREAD_IGNORE_ORIENTATION);
        else if (layout==RawLayout::Nv12) cv::cvtColor(payload,frame,cv::COLOR_YUV2BGR_NV12);
        else if (layout==RawLayout::Yuy2) cv::cvtColor(payload,frame,cv::COLOR_YUV2BGR_YUY2);
        else if (layout==RawLayout::Uyvy) cv::cvtColor(payload,frame,cv::COLOR_YUV2BGR_UYVY);
        else if (layout==RawLayout::Bgra32) cv::cvtColor(payload,frame,cv::COLOR_BGRA2BGR);
        else frame=std::move(payload);
        if (!frame.empty() && frame.size()==(compressed_mjpg ? expected : source) && frame.type()==CV_8UC3) {
            fit_preview(frame);
            const double decode_ms=std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-decode_begin).count();
            if (compressed_mjpg || layout!=RawLayout::Bgr24) {
                std::lock_guard<std::mutex> guard(cb.mutex); ++cb.decoded_frames; cb.total_decode_ms+=decode_ms;
            }
            return true;
        }
        error_="Camera pixel conversion returned an invalid frame or changed dimensions";
    } catch (const cv::Exception& e) { error_=std::string("Camera pixel conversion failed: ")+e.what(); }
    frame.release();
    const double decode_ms=std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-decode_begin).count();
    { std::lock_guard<std::mutex> guard(cb.mutex); ++cb.dropped; ++cb.decode_failures; cb.total_decode_ms+=decode_ms; }
    return false;
}
std::vector<CameraControl> CameraDevice::controls() const { return native_ ? native_->controls:std::vector<CameraControl>{}; }
// 요청 배열과 드라이버를 바꾸기 전에 비동기 조회를 종료한다. 범위 안으로
// 제한한 뒤 min 기준 단계에 내림 정렬하며, 성공 결과와 실제 조회는 별도로 남긴다.
bool CameraDevice::set_control(const std::string& key,long value) {
    stop_telemetry();
    if (!native_) return false;
    auto& n=*native_;
    for (size_t i=0;i<n.controls.size();++i) {
        auto& c=n.controls[i]; if (c.key!=key || !c.manual_supported) continue;
        value=c.min+((std::clamp(value,c.min,c.max)-c.min)/c.step)*c.step;
        for (const auto& s:specs) if (key==s.key) {
            c.value=value; c.set_ok=SUCCEEDED(n.set(s,value));
            n.requests[i].requested=value; n.requests[i].set_ok=c.set_ok;
            if (!*c.set_ok) error_="Camera rejected manual control: "+key;
            return *c.set_ok;
        }
    }
    return false;
}
bool CameraDevice::manual_ready() const {
    return native_ && settings_manual_verified(snapshot_current());
}
std::string CameraDevice::manual_error() const {
    return native_ ? manual_verification_error(snapshot_current()) : "Camera is not open";
}
// 첫 동기 조회부터 검증해야 오래된 성공 상태로 녹화를 시작하지 않는다.
// 이후 조회는 약 100 ms 목표 간격이다. 드라이버 Get 지연이 길면 이 주기를
// 지키지 못하므로 호출부에서 poll_end_steady의 나이를 확인해야 한다.
bool CameraDevice::start_telemetry() {
    if (telemetry_) return manual_ready();
    if (!native_) { error_="Camera is not open"; return false; }
    if (FAILED(native_->com.hr)) { error_="Camera telemetry requires the capture device to be opened on an MTA thread"; return false; }
    auto state=std::make_shared<Telemetry>();
    try { state->latest=snapshot_native(); }
    catch (const std::exception& e) { error_=std::string("Initial camera telemetry poll failed: ")+e.what(); return false; }
    if (!settings_manual_verified(state->latest)) { error_="Cannot start camera telemetry: "+manual_verification_error(state->latest); return false; }
    state->latest.observation_policy="async_latest_completed_driver_poll";
    telemetry_=state;
    try {
        state->monitor=std::thread([this,state] {
            // The graph and these driver interfaces were created in the worker's
            // MTA. All MTA threads share that COM apartment; no STA proxy is reused.
            ComScope com;
            auto next=std::chrono::steady_clock::now()+std::chrono::milliseconds(100);
            for (;;) {
                { std::unique_lock<std::mutex> lock(state->mutex);
                  if (state->wake.wait_until(lock,next,[&] { return state->stopping; })) break; }
                next=std::chrono::steady_clock::now()+std::chrono::milliseconds(100);
                SettingsSnapshot fresh;
                try {
                    if (FAILED(com.hr)) throw std::runtime_error("Cannot initialize camera telemetry COM apartment");
                    fresh=snapshot_native();
                // 실패 때 마지막 정상값을 계속 내보내면 장애가 숨겨진다. 새 오류
                // 묶음을 게시하여 공통 수동 검증이 실패하도록 한다.
                } catch (const std::exception& e) {
                    fresh.uses_native_controls=true; fresh.observation_error=std::string("Camera telemetry poll failed: ")+e.what();
                    fresh.poll_begin_unix_us=fresh.poll_end_unix_us=wall_us(); fresh.poll_end_steady=std::chrono::steady_clock::now();
                } catch (...) {
                    fresh.uses_native_controls=true; fresh.observation_error="Camera telemetry poll failed with an unknown error";
                    fresh.poll_begin_unix_us=fresh.poll_end_unix_us=wall_us(); fresh.poll_end_steady=std::chrono::steady_clock::now();
                }
                fresh.observation_policy="async_latest_completed_driver_poll";
                { std::lock_guard<std::mutex> lock(state->mutex); state->latest=std::move(fresh); }
            }
        });
    } catch (const std::exception& e) { telemetry_.reset(); error_=std::string("Cannot start camera telemetry thread: ")+e.what(); return false; }
    return true;
}
// 진행 중인 드라이버 호출을 강제 취소하지 않고 완료를 기다린다. 종료 중에는
// 큐/관측 mutex를 잡은 채 join하지 않는다. 드라이버 무한 대기는 별도 운영 한계다.
void CameraDevice::stop_telemetry() {
    auto state=std::move(telemetry_); if (!state) return;
    { std::lock_guard<std::mutex> lock(state->mutex); state->stopping=true; }
    state->wake.notify_all();
    // 진행 중 조회가 끝날 때까지 드라이버 인터페이스와 불변 요청값의 수명을 유지한다.
    if (state->monitor.joinable()) state->monitor.join();
}
SettingsSnapshot CameraDevice::snapshot_current() const {
    if (telemetry_) { std::lock_guard<std::mutex> lock(telemetry_->mutex); return telemetry_->latest; }
    return snapshot_native();
}
std::uint64_t CameraDevice::dropped_frames() const {
    if (!native_ || !native_->callback) return 0;
    std::lock_guard<std::mutex> lock(native_->callback->mutex); return native_->callback->dropped;
}
// Recorder::start 이후 시험/본 촬영 직전에 호출하여 시작 이전 수신 시각이
// 새 세션으로 유입되지 않게 한다. 누계 진단은 보존하고 구간 dropped만 초기화한다.
void CameraDevice::discard_pending() {
    if (!native_ || !native_->callback) return;
    std::lock_guard<std::mutex> lock(native_->callback->mutex);
    native_->callback->accept_after=std::chrono::steady_clock::now();
    native_->callback->frames.clear(); native_->callback->dropped=0;
}
CameraReceipt CameraDevice::last_capture_time() const { return native_ ? native_->last_receipt:CameraReceipt{}; }
// 각 누계의 초기화 범위가 다르므로 FPS 계산은 전후 차이를 사용한다.
// preview_skipped를 queue_overflows/decode_failures와 동일한 저장 손실로 해석하지 않는다.
CameraDiagnostics CameraDevice::diagnostics() const {
    if (!native_ || !native_->callback) return {};
    auto& callback=*native_->callback.Get();
    std::lock_guard<std::mutex> lock(callback.mutex);
    return {callback.received_count,callback.dropped,callback.frames.size(),callback.total_copy_ms,callback.latest_receipt,
            callback.decoded_frames,callback.decode_failures,callback.total_decode_ms,callback.compressed_mjpg,callback.preview_skipped,
            callback.invalid_buffers,callback.queue_overflows,callback.copy_failures};
}
// 과거 여섯 인자 API를 유지한다. 네이티브 경로에서는 자동 요청을 적용하지
// 않으며 새 UI는 동적 key 기반 set_control을 사용해 더 많은 표준 옵션을 다룬다.
void CameraDevice::apply_settings(int exposure,int gain,int wb,bool ae,bool aw,bool af) {
    stop_telemetry();
    requested_={exposure,gain,wb,ae,aw,af};
    if (!native_) { controls_.apply(cap_,"none",requested_); return; }
    // Legacy caller compatibility: automatic requests are deliberately never applied.
    set_control("exposure",exposure); set_control("gain",gain); set_control("white_balance",wb);
}
std::string CameraDevice::backend() const {
    if (!native_ || !native_->callback) return "none";
    if (native_->callback->compressed_mjpg) return "DIRECTSHOW_NATIVE_MJPG";
    switch (native_->callback->layout) {
        case RawLayout::Nv12: return "DIRECTSHOW_NATIVE_NV12";
        case RawLayout::Yuy2: return "DIRECTSHOW_NATIVE_YUY2";
        case RawLayout::Uyvy: return "DIRECTSHOW_NATIVE_UYVY";
        case RawLayout::Bgra32: return "DIRECTSHOW_NATIVE_RGB32";
        default: return "DIRECTSHOW_NATIVE_RGB24";
    }
}
ControlRanges CameraDevice::ranges() const {
    auto ranges=profile_ranges; const char* keys[]={"exposure","gain","white_balance"};
    if (native_) for (size_t i=0;i<ranges.size();++i) for (const auto& c:native_->controls) if (c.key==keys[i]) ranges[i]={static_cast<int>(c.min),static_cast<int>(c.max),static_cast<int>(c.step),true};
    return ranges;
}
SettingsSnapshot CameraDevice::snapshot() {
    if (!native_) return controls_.poll(cap_,"none");
    return snapshot_current();
}
// requested 배열을 복사한 뒤 매번 새 관측값을 채운다. 실패한 Get을 이전 값이나
// 기본 요청값으로 보충하지 않는다. 자동/수동 비트가 둘 다 있거나 둘 다 없으면
// observed_auto는 nullopt로 남아 공통 검증을 통과하지 못한다.
SettingsSnapshot CameraDevice::snapshot_native() const {
    SettingsSnapshot snapshot; snapshot.requested=requested_; snapshot.requested.auto_exposure=snapshot.requested.auto_wb=snapshot.requested.auto_focus=false;
    snapshot.uses_native_controls=true;
    if (!native_) return snapshot;
    snapshot.source="directshow:"+native_->id; snapshot.poll_begin_unix_us=wall_us(); snapshot.controls=native_->requests;
    for (auto& c:snapshot.controls) for (const auto& s:specs) if (c.key==s.key) {
        long value=0,flags=0;
        if (SUCCEEDED(native_->get(s,&value,&flags))) {
            c.observed=value;
            const long mode=flags&(CameraControl_Flags_Auto|CameraControl_Flags_Manual);
            if (mode==CameraControl_Flags_Auto) c.observed_auto=true;
            else if (mode==CameraControl_Flags_Manual) c.observed_auto=false;
        }
        const std::optional<bool> requested_auto=c.requested ? std::optional<bool>{false} : std::nullopt;
        if (c.key=="exposure") { if (c.requested) snapshot.requested.exposure=static_cast<int>(*c.requested); snapshot.requested_native.exposure=c.requested; snapshot.requested_native.auto_exposure=requested_auto; snapshot.observed.exposure=c.observed; snapshot.observed.auto_exposure=c.observed_auto; snapshot.set_ok.exposure=c.set_ok; }
        if (c.key=="gain") { if (c.requested) snapshot.requested.gain=static_cast<int>(*c.requested); snapshot.requested_native.gain=c.requested; snapshot.observed.gain=c.observed; snapshot.set_ok.gain=c.set_ok; }
        if (c.key=="white_balance") { if (c.requested) snapshot.requested.white_balance=static_cast<int>(*c.requested); snapshot.requested_native.white_balance=c.requested; snapshot.requested_native.auto_wb=requested_auto; snapshot.observed.white_balance=c.observed; snapshot.observed.auto_wb=c.observed_auto; snapshot.set_ok.white_balance=c.set_ok; }
        if (c.key=="focus") { snapshot.requested_native.focus=c.requested; snapshot.requested_native.auto_focus=requested_auto; snapshot.observed.focus=c.observed; snapshot.observed.auto_focus=c.observed_auto; snapshot.set_ok.focus=c.set_ok; }
    }
    snapshot.poll_end_unix_us=wall_us(); snapshot.poll_end_steady=std::chrono::steady_clock::now(); return snapshot;
}
void camera_detail::Controls::reset() {
    applied_ = false;
    set_ok_ = {};
}

// These mappings and error sentinels were checked against this SDK's cap_msmf.cpp / cap_dshow.cpp.
// 아래는 OpenCV 4.12.0 구현을 확인한 호환 경계이다. 네이티브 경로의 설정값과
// 혼용하지 않는다. OpenCV 업그레이드 시 setter/getter 의미를 다시 확인해야 한다.
static constexpr bool audited_videoio = CV_VERSION_MAJOR == 4 && CV_VERSION_MINOR == 12 && CV_VERSION_REVISION == 0;

void camera_detail::Controls::apply(cv::VideoCapture& cap, const std::string& backend, const CameraOptions& next) {
    const CameraOptions old = requested_;
    requested_ = next;
    const bool dshow = backend == "DSHOW";
    if (!audited_videoio || (!dshow && backend != "MSMF")) { reset(); return; }

    const bool exposure_mode = !applied_ || old.auto_exposure != next.auto_exposure;
    if (exposure_mode || old.exposure != next.exposure) {
        set_ok_.exposure.reset();
        if (!next.auto_exposure) {
            // MSMF's value setter selects Manual. DSHOW needs an explicit mode change first.
            set_ok_.exposure = (!dshow || cap.set(cv::CAP_PROP_AUTO_EXPOSURE, 0)) &&
                               cap.set(cv::CAP_PROP_EXPOSURE, next.exposure);
        } else if (exposure_mode) {
            set_ok_.exposure = cap.set(cv::CAP_PROP_AUTO_EXPOSURE, 1);
        }
    }
    if (!applied_ || old.gain != next.gain)
        set_ok_.gain = cap.set(cv::CAP_PROP_GAIN, next.gain);

    const bool wb_mode = !applied_ || old.auto_wb != next.auto_wb;
    if (wb_mode || old.white_balance != next.white_balance) {
        set_ok_.white_balance.reset();
        if (!next.auto_wb) {
            // Both Kelvin setters also select Manual. MSMF has no Auto WB setter.
            const int kelvin = dshow ? cv::CAP_PROP_WHITE_BALANCE_BLUE_U : cv::CAP_PROP_TEMPERATURE;
            set_ok_.white_balance = cap.set(kelvin, next.white_balance);
        } else if (dshow && wb_mode) {
            set_ok_.white_balance = cap.set(cv::CAP_PROP_AUTO_WB, 1);
        }
    }
    if (!applied_ || old.auto_focus != next.auto_focus)
        set_ok_.focus = cap.set(cv::CAP_PROP_AUTOFOCUS, next.auto_focus ? 1 : 0);
    applied_ = true;
}

static std::int64_t unix_us() {
    using namespace std::chrono;
    return duration_cast<microseconds>(system_clock::now().time_since_epoch()).count();
}

// 구 OpenCV DSHOW 경계에서는 -1이 실패와 구별되지 않아 nullopt로 처리한다.
// 네이티브 IAMCameraControl Get은 HRESULT를 별도로 받아 이 제약을 적용하지 않는다.
static std::optional<long> dshow_value(const cv::VideoCapture& cap, int property) {
    const double v = cap.get(property);
    // cap_dshow returns a Windows LONG, or -1 on failure. Zero is a real value.
    if (!std::isfinite(v) || v == -1 || v != std::trunc(v) ||
        v < std::numeric_limits<long>::lowest() || v > (std::numeric_limits<long>::max)()) return {};
    return static_cast<long>(v);
}

// 호환 관측은 검증한 getter만 사용한다. MSMF의 기본값 반환을 실제 현재값으로
// 기록하지 않으며, 조회를 위해 다른 장치를 인덱스로 새로 열지도 않는다.
SettingsSnapshot camera_detail::Controls::poll(const cv::VideoCapture& cap, const std::string& backend) const {
    SettingsSnapshot s;
    s.requested = requested_;
    if (backend != "none") s.set_ok = set_ok_;
    s.source = backend == "none" ? backend : "opencv:" + backend;
    s.poll_begin_unix_us = unix_us();
    if (audited_videoio && backend == "DSHOW") {
        auto& v = s.observed;
        v.exposure = dshow_value(cap, cv::CAP_PROP_EXPOSURE);
        v.gain = dshow_value(cap, cv::CAP_PROP_GAIN);
        v.white_balance = dshow_value(cap, cv::CAP_PROP_WHITE_BALANCE_BLUE_U);
        v.focus = dshow_value(cap, cv::CAP_PROP_FOCUS);
        // No DSHOW AE getter. AWB returns a boolean, AF returns IAMCameraControl mode flags.
        const double wb = cap.get(cv::CAP_PROP_AUTO_WB), focus = cap.get(cv::CAP_PROP_AUTOFOCUS);
        if (wb == 0 || wb == 1) v.auto_wb = wb == 1;
        if (focus == 1 || focus == 2) v.auto_focus = focus == 1; // 1 = Auto, 2 = Manual
    } else if (backend != "none") {
        // 4.12.0 cap_msmf.cpp::readComplexPropery unconditionally overwrites Get's value
        // with GetRange's DEFAULT. AE/AF getters also compare that value, not the mode flags.
        // No stable native handle is exposed. Never log these defaults or reopen by index.
        s.source += ":readback-unavailable";
    }
    s.poll_end_unix_us = unix_us(); s.poll_end_steady=std::chrono::steady_clock::now();
    return s;
}



#ifdef PIGREC_CAMERA_TESTING
// No physical device is opened here. Exercise the same callback queue and control methods
// used by the live graph, including DWORD row padding, orientation, timestamps and flags.
// 네이티브 테스트를 같은 번역 단위에 두어 비공개 콜백/변환 구현을 그대로 검증한다.
// COM 모형은 성공/거부/플래그 충돌/지연/예외를 주입하지만 실제 장치는 열지 않는다.
bool camera_detail::native_contract_test() {
    struct FakeControls final : IAMCameraControl {
        std::atomic<ULONG> refs{1};
        std::atomic<long> value{-6}, flags{CameraControl_Flags_Manual}, last_set_flags{0};
        std::atomic<bool> fail_get{false}, reject{false}, throw_get{false};
        std::atomic<int> delay_ms{0}, active_gets{0};
        std::atomic<unsigned> total_gets{0};
        HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id,void** out) override {
            if (!out) return E_POINTER; *out=nullptr;
            if (id==IID_IUnknown || id==IID_IAMCameraControl) { *out=static_cast<IAMCameraControl*>(this); AddRef(); return S_OK; }
            return E_NOINTERFACE;
        }
        ULONG STDMETHODCALLTYPE AddRef() override { return ++refs; }
        ULONG STDMETHODCALLTYPE Release() override { const ULONG n=--refs; if (!n) delete this; return n; }
        HRESULT STDMETHODCALLTYPE GetRange(long,long* min,long* max,long* step,long* def,long* caps) override {
            *min=-10; *max=-2; *step=2; *def=-6; *caps=CameraControl_Flags_Manual|CameraControl_Flags_Auto; return S_OK;
        }
        HRESULT STDMETHODCALLTYPE Set(long,long next,long mode) override {
            last_set_flags=mode;
            if (reject) return E_FAIL;
            value=next; flags=mode; return S_OK;
        }
        HRESULT STDMETHODCALLTYPE Get(long,long* out,long* mode) override {
            ++active_gets; ++total_gets;
            std::this_thread::sleep_for(std::chrono::milliseconds(delay_ms.load()));
            --active_gets;
            if (throw_get) throw std::runtime_error("Synthetic driver telemetry exception");
            if (fail_get) return E_FAIL;
            *out=value; *mode=flags; return S_OK;
        }
    };
    const auto check=[](bool ok,const char* why) { if (!ok) std::fprintf(stderr,"native camera: %s\n",why); return ok; };
    CameraDevice camera;
    camera.native_=std::make_shared<CameraDevice::Native>();
    auto& native=*camera.native_;
    native.callback.Attach(new CameraDevice::Native::Callback());
    auto& callback=*native.callback.Get(); callback.width=3; callback.height=2; callback.stride=12; callback.bottom_up=true;
    // 폭 3 RGB24의 실제 픽셀 9바이트와 stride 12의 패딩을 구분한다.
    // 서로 다른 위/아래 색은 bottom-up 반전 오류를 검출하기 위한 표식이다.
    BYTE pixels[24]={0,0,255,0,0,255,0,0,255,99,99,99,255,0,0,255,0,0,255,0,0,88,88,88};
    const auto before=std::chrono::steady_clock::now();
    callback.BufferCB(0,pixels,24);
    cv::Mat frame;
    if (!check(camera.capture(frame) && frame.cols==3 && frame.rows==2,"callback capture dimensions")) return false;
    if (!check(frame.at<cv::Vec3b>(0,2)==cv::Vec3b(255,0,0) && frame.at<cv::Vec3b>(1,2)==cv::Vec3b(0,0,255),"bottom-up/padded RGB24 conversion")) return false;
    if (!check(camera.last_capture_time().steady>=before && camera.last_capture_time().unix_us>0,"original callback timestamp retained")) return false;
    const auto first_diagnostic=camera.diagnostics();
    if (!check(first_diagnostic.received_frames==1 && first_diagnostic.queued_frames==0 &&
               first_diagnostic.dropped_frames==0 && first_diagnostic.total_copy_ms>=0 &&
               std::isfinite(first_diagnostic.total_copy_ms) && first_diagnostic.latest_receipt.unix_us==camera.last_capture_time().unix_us,
               "callback diagnostics preserve original receipt and count consumed frames")) return false;
    callback.bottom_up=false; callback.BufferCB(0,pixels,24);
    if (!check(camera.capture(frame) && frame.at<cv::Vec3b>(0,0)==cv::Vec3b(0,0,255),"top-down RGB24 conversion")) return false;
    callback.BufferCB(0,pixels,23);
    if (!check(!camera.capture(frame) && camera.diagnostics().invalid_buffers==1 && camera.diagnostics().received_frames==3 && camera.dropped_frames()==1,
               "short driver buffer rejected and counted separately from queue overflow")) return false;
    // 8칸보다 많은 입력을 넣어 오래된 샘플 손실, FIFO, 누계/구간 카운터를 함께 확인한다.
    for (int i=0;i<10;++i) { pixels[0]=static_cast<BYTE>(i); callback.BufferCB(0,pixels,24); }
    if (!check(camera.dropped_frames()==3 && camera.capture(frame) && frame.at<cv::Vec3b>(0,0)[0]==2,"bounded queue counts discarded frames and preserves FIFO")) return false;
    const auto queued_diagnostic=camera.diagnostics();
    if (!check(queued_diagnostic.received_frames==13 && queued_diagnostic.queued_frames==7 && queued_diagnostic.dropped_frames==3 && queued_diagnostic.queue_overflows==2 &&
               queued_diagnostic.total_copy_ms>=first_diagnostic.total_copy_ms,
               "source diagnostics include queue-overflow samples")) return false;
    camera.discard_pending();
    if (!check(camera.diagnostics().received_frames==13 && camera.diagnostics().queued_frames==0 && camera.diagnostics().invalid_buffers==1 && camera.diagnostics().queue_overflows==2,
               "discard keeps lifetime callback counter while clearing pending frames")) return false;
    if (!check(camera.dropped_frames()==0 && !camera.capture(frame),"recording boundary clears pre-record frames")) return false;
    // 원본 버퍼를 덮어쓴 뒤에도 복사본이 살아 있어야 한다. 허용 픽셀 오차는
    // fixture JPEG 압축에 대한 값이며 H.264 무손실 검증의 오차 허용치가 아니다.
    // Native MJPG arrives compressed: copy ownership in callback, decode in consumer.
    callback.compressed_mjpg=true; callback.width=32; callback.height=24; callback.stride=0;
    cv::Mat jpeg_source(24,32,CV_8UC3,cv::Scalar(12,34,220));
    std::vector<BYTE> jpeg;
    if (!check(cv::imencode(".jpg",jpeg_source,jpeg,{cv::IMWRITE_JPEG_QUALITY,95}),"encode JPEG fixture")) return false;
    const auto encoded_before=camera.diagnostics().received_frames;
    callback.BufferCB(0,jpeg.data(),static_cast<long>(jpeg.size()));
    const auto encoded_receipt=camera.diagnostics().latest_receipt;
    std::fill(jpeg.begin(),jpeg.end(),BYTE{0}); // callback owns its independent copy.
    if (!check(camera.capture(frame) && frame.size()==jpeg_source.size() && frame.type()==CV_8UC3 &&
               cv::norm(frame,jpeg_source,cv::NORM_INF)<=3,
               "native MJPG payload decodes into correctly oriented BGR pixels")) return false;
    if (!check(camera.last_capture_time().unix_us==encoded_receipt.unix_us && camera.diagnostics().received_frames==encoded_before+1,
               "JPEG decode retains callback receipt and source count")) return false;
    BYTE corrupt[]={0,1,2,3,4}; callback.BufferCB(0,corrupt,static_cast<long>(sizeof(corrupt)));
    if (!check(!camera.capture(frame) && frame.empty() && camera.dropped_frames()==1,
               "corrupt JPEG is rejected and counted as a lost frame")) return false;
    const auto jpeg_diagnostic=camera.diagnostics();
    if (!check(jpeg_diagnostic.native_mjpg && jpeg_diagnostic.decoded_frames==1 && jpeg_diagnostic.decode_failures==1 &&
               jpeg_diagnostic.total_decode_ms>=0 && std::isfinite(jpeg_diagnostic.total_decode_ms) && camera.backend()=="DIRECTSHOW_NATIVE_MJPG",
               "native JPEG diagnostics distinguish copy, decode and invalid payloads")) return false;
    camera.discard_pending();
    // 최신 프레임 선택과 축소 표시 후에도 원본 크기/FIFO 저장 계약이 변하지 않는지 확인한다.
    // Latest preview skips stale frames but never changes the source mode or FIFO capture contract.
    cv::Mat older(24,32,CV_8UC3,cv::Scalar(180,30,10));
    std::vector<BYTE> old_jpeg,new_jpeg;
    cv::imencode(".jpg",older,old_jpeg,{cv::IMWRITE_JPEG_QUALITY,95});
    cv::imencode(".jpg",jpeg_source,new_jpeg,{cv::IMWRITE_JPEG_QUALITY,95});
    callback.BufferCB(0,old_jpeg.data(),static_cast<long>(old_jpeg.size()));
    callback.BufferCB(0,new_jpeg.data(),static_cast<long>(new_jpeg.size()));
    const auto newest_receipt=camera.diagnostics().latest_receipt;
    if (!check(camera.capture_preview(frame,8) && frame.size()==cv::Size(8,6) && cv::mean(frame)[2]>200 &&
               camera.source_size()==cv::Size(32,24) && camera.last_capture_time().unix_us==newest_receipt.unix_us &&
               camera.diagnostics().preview_skipped==1 && camera.dropped_frames()==0,
               "reduced JPEG preview selects newest receipt and separates intentional skips from loss")) return false;
    callback.BufferCB(0,old_jpeg.data(),static_cast<long>(old_jpeg.size()));
    const auto first_full_receipt=camera.diagnostics().latest_receipt;
    callback.BufferCB(0,new_jpeg.data(),static_cast<long>(new_jpeg.size()));
    if (!check(camera.capture(frame) && frame.size()==cv::Size(32,24) && cv::mean(frame)[0]>170 &&
               camera.last_capture_time().unix_us==first_full_receipt.unix_us && camera.diagnostics().queued_frames==1,
               "full capture after reduced preview retains original resolution and FIFO ordering")) return false;
    if (!check(camera.capture(frame) && frame.size()==cv::Size(32,24) && cv::mean(frame)[2]>200 &&
               camera.diagnostics().preview_skipped==1,
               "full capture never applies preview-only skips")) return false;
    callback.BufferCB(0,new_jpeg.data(),static_cast<long>(new_jpeg.size()));
    if (!check(camera.capture_preview(frame,1280) && frame.size()==cv::Size(32,24),
               "preview does not upscale a small native frame")) return false;
    camera.discard_pending();
    cv::Mat packet;
    // 저장 경로의 JPEG 바이트 완전 일치와 디코딩 횟수 불변을 함께 확인한다.
    const auto decoded_before_packet=camera.diagnostics().decoded_frames;
    callback.BufferCB(0,old_jpeg.data(),static_cast<long>(old_jpeg.size()));
    const auto packet_receipt=camera.diagnostics().latest_receipt;
    callback.BufferCB(0,new_jpeg.data(),static_cast<long>(new_jpeg.size()));
    if (!check(camera.capture_recording(frame,packet) && frame.empty() && packet.total()==old_jpeg.size() &&
               std::equal(old_jpeg.begin(),old_jpeg.end(),packet.ptr<BYTE>()) &&
               camera.last_capture_time().unix_us==packet_receipt.unix_us && camera.diagnostics().queued_frames==1 &&
               camera.diagnostics().decoded_frames==decoded_before_packet,
               "recording preserves original JPEG bytes, FIFO receipt and avoids full-resolution decode")) return false;
    if (!check(camera.capture_recording(frame,packet) && frame.empty() && packet.total()==new_jpeg.size() &&
               std::equal(new_jpeg.begin(),new_jpeg.end(),packet.ptr<BYTE>()),"second native JPEG packet remains intact")) return false;
    callback.BufferCB(0,new_jpeg.data(),static_cast<long>(new_jpeg.size()-2));
    const auto invalid_before_packet=camera.diagnostics().invalid_buffers;
    if (!check(!camera.capture_recording(frame,packet) && frame.empty() && packet.empty() &&
               camera.diagnostics().invalid_buffers==invalid_before_packet+1 && camera.diagnostics().decode_failures==1,
               "truncated JPEG packet is rejected separately from decoder failures")) return false;
    callback.width=64;
    callback.BufferCB(0,new_jpeg.data(),static_cast<long>(new_jpeg.size()));
    if (!check(!camera.capture_recording(frame,packet) && packet.empty(),"JPEG packet dimensions must match the configured source")) return false;
    // 색차 평면과 행 패딩에 표식을 넣어 NV12/YUY2의 pitch·방향 혼동을 검출한다.
    // Native YUV plane copies strip row padding before conversion, and never use
    // bottom-up RGB orientation semantics. White/black fixtures catch UV/pitch swaps.
    camera.discard_pending(); callback.compressed_mjpg=false; callback.width=4; callback.height=2;
    callback.layout=RawLayout::Nv12; callback.stride=8; callback.bottom_up=true;
    BYTE nv12[]={16,16,16,16,255,255,255,255,235,235,235,235,0,0,0,0,128,128,128,128,0,0,0,0};
    callback.BufferCB(0,nv12,static_cast<long>(sizeof(nv12)));
    if (!check(camera.capture_recording(frame,packet) && packet.empty() && frame.size()==cv::Size(4,2) &&
               frame.at<cv::Vec3b>(0,0)==cv::Vec3b(0,0,0) && frame.at<cv::Vec3b>(1,3)==cv::Vec3b(255,255,255) &&
               camera.backend()=="DIRECTSHOW_NATIVE_NV12","padded NV12 uses native Y and UV planes with correct top-down conversion")) return false;
    callback.layout=RawLayout::Yuy2; callback.stride=12;
    BYTE yuy2[]={16,128,16,128,16,128,16,128,255,255,255,255,235,128,235,128,235,128,235,128,0,0,0,0};
    callback.BufferCB(0,yuy2,static_cast<long>(sizeof(yuy2)));
    if (!check(camera.capture_recording(frame,packet) && packet.empty() && frame.size()==cv::Size(4,2) &&
               frame.at<cv::Vec3b>(0,3)==cv::Vec3b(0,0,0) && frame.at<cv::Vec3b>(1,0)==cv::Vec3b(255,255,255) &&
               camera.backend()=="DIRECTSHOW_NATIVE_YUY2","padded YUY2 converts off callback without a DirectShow RGB filter")) return false;
    callback.BufferCB(0,yuy2,static_cast<long>(sizeof(yuy2)-1));
    if (!check(!camera.capture_recording(frame,packet) && frame.empty() && packet.empty(),"truncated native YUV buffer never reaches recorder")) return false;
    BITMAPINFOHEADER pitch{}; pitch.biWidth=4; pitch.biHeight=2; pitch.biSizeImage=24;
    int stride=0,rows=0,type=0;
    if (!check(delivery_stride(pitch,RawLayout::Nv12,stride) && stride==8 &&
               raw_geometry(RawLayout::Nv12,4,2,stride,rows,type) && rows==3 && type==CV_8UC1 &&
               !raw_geometry(RawLayout::Nv12,3,2,stride,rows,type) && !raw_geometry(RawLayout::Nv12,4,3,stride,rows,type),
               "native NV12 layout validates stride and even chroma dimensions")) return false;
    if (!check(!camera.manual_ready() && !settings_manual_verified(camera.snapshot()) && !camera.manual_error().empty() &&
               camera.snapshot().uses_native_controls && !camera.snapshot().requested_native.exposure &&
               !camera.snapshot().requested_native.white_balance && !camera.snapshot().requested_native.auto_focus,
               "empty native controls cannot verify manual operation and never fabricate requested settings")) return false;
    // 빈 옵션 목록부터 시작해 미확인/충돌/자동/값 변경을 각각 차단하는지 확인한다.
    ComPtr<FakeControls> fake; fake.Attach(new FakeControls()); native.cam=fake;
    native.controls.push_back({"exposure","Exposure",-10,-2,2,-6,true,true});
    ControlObservation request; request.key="exposure"; request.requested=-6; request.set_ok=true; request.manual_supported=true;
    native.requests.push_back(request);
    if (!check(camera.manual_ready(),"manual control accepted")) return false;
    fake->flags=CameraControl_Flags_Auto;
    if (!check(!camera.manual_ready(),"automatic control blocks recording")) return false;
    fake->flags=0;
    if (!check(!camera.manual_ready() && !settings_manual_verified(camera.snapshot()) && !camera.snapshot().controls[0].observed_auto,
               "unknown manual mode remains null and blocks both start and recording")) return false;
    fake->flags=CameraControl_Flags_Manual|CameraControl_Flags_Auto;
    if (!check(!camera.manual_ready() && !settings_manual_verified(camera.snapshot()) && !camera.snapshot().controls[0].observed_auto,
               "conflicting automatic/manual flags remain unknown")) return false;
    fake->flags=CameraControl_Flags_Manual; fake->fail_get=true;
    if (!check(!camera.manual_ready(),"failed readback blocks recording")) return false;
    fake->fail_get=false; fake->value=-4;
    if (!check(!camera.manual_ready(),"value drift blocks recording")) return false;
    if (!check(camera.set_control("exposure",-7) && fake->value==-8 && fake->last_set_flags==CameraControl_Flags_Manual && camera.manual_ready(),"slider value is clamped to native step and applied manually")) return false;
    const auto observed=camera.snapshot();
    if (!check(observed.controls.size()==1 && observed.controls[0].observed==-8 && observed.controls[0].requested==-8 && observed.controls[0].observed_auto==false &&
               settings_manual_verified(observed) && observed.requested_native.exposure==-8 && observed.requested_native.auto_exposure==false && !observed.requested_native.white_balance,
               "native readback accompanies real generic requests while unsupported legacy requests remain null")) return false;
    fake->reject=true;
    if (!check(!camera.set_control("exposure",-2) && !camera.manual_ready(),"rejected manual write blocks recording")) return false;
    native.controls[0].manual_supported=false;
    if (!check(!camera.set_control("exposure",-6),"unsupported manual setting cannot be applied")) return false;
    native.requests[0].manual_supported=false;
    if (!check(!settings_manual_verified(camera.snapshot()),"unsupported manual mode never passes common verification")) return false;
    // 지연된 Get을 가진 모형으로 조회 비용이 프레임마다 반복되지 않는지 검증한다.
    // 마지막 정상 캐시 유지로 실패를 숨기거나, 설정 변경/종료가 조회와 경합하면 실패한다.
    // Simulate the measured slow hardware Get path without touching a device.
    // Polling must leave packet capture and per-frame snapshots responsive.
    native.controls[0].manual_supported=native.requests[0].manual_supported=true;
    fake->reject=false;
    if (!check(camera.set_control("exposure",-6),"restore manual state for asynchronous telemetry")) return false;
    fake->delay_ms=85;
    const auto sync_begin=std::chrono::steady_clock::now();
    if (!check(camera.start_telemetry() && std::chrono::steady_clock::now()-sync_begin>=std::chrono::milliseconds(80),
               "telemetry starts only after synchronous slow-driver verification")) return false;
    const auto fast_begin=std::chrono::steady_clock::now();
    for (int i=0;i<20;++i) {
        const auto cached=camera.snapshot();
        if (!check(settings_manual_verified(cached) && camera.manual_ready() && settings_observation_age_us(cached).has_value() &&
                   cached.observation_policy=="async_latest_completed_driver_poll","recording reads latest completed monotonic telemetry cache")) return false;
    }
    if (!check(std::chrono::steady_clock::now()-fast_begin<std::chrono::milliseconds(75),
               "twenty cached snapshots do not repeat the 85ms driver poll")) return false;
    const auto wait_until=[&](auto condition) {
        const auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(2);
        while (std::chrono::steady_clock::now()<deadline) {
            if (condition()) return true;
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        return false;
    };
    fake->flags=0;
    if (!check(wait_until([&] { return !camera.manual_ready(); }) && !camera.snapshot().controls[0].observed_auto,
               "asynchronous unknown driver mode propagates as an unverifiable cached observation")) return false;
    if (!check(camera.set_control("exposure",-8) && !camera.telemetry_ && fake->active_gets==0 && camera.manual_ready(),
               "manual mutation joins telemetry before changing requests and driver state")) return false;
    if (!check(camera.start_telemetry(),"telemetry can restart after a manual mutation")) return false;
    fake->throw_get=true;
    if (!check(wait_until([&] { return !camera.snapshot().observation_error.empty(); }) && !camera.manual_ready(),
               "monitor exceptions publish an explicit unverifiable error instead of retaining a good cache")) return false;
    camera.stop_telemetry(); fake->throw_get=false;
    if (!check(camera.start_telemetry() && wait_until([&] { return fake->active_gets.load()>0; }),"start a controlled in-progress driver poll")) return false;
    camera.stop_telemetry();
    if (!check(!camera.telemetry_ && fake->active_gets==0,"telemetry teardown joins an in-flight poll before releasing native state")) return false;
    fake->delay_ms=0;
    auto stale=camera.snapshot();stale.poll_end_steady=std::chrono::steady_clock::now()-std::chrono::seconds(2);
    const auto stale_age=settings_observation_age_us(stale);
    if (!check(stale_age && *stale_age>=2000000,"monotonic observation age exposes stale cache independently of UTC")) return false;
    stale.poll_end_steady={};
    if (!check(!settings_observation_age_us(stale),"unknown monotonic observation completion is not reported as fresh")) return false;
    // 소수 FPS를 정수로 반올림하지 않고 100 ns 간격 그대로 보존하는 파싱 계약이다.
    VIDEOINFOHEADER2 v{}; v.bmiHeader.biWidth=640; v.bmiHeader.biHeight=-480; v.AvgTimePerFrame=333667;
    AM_MEDIA_TYPE mt{}; mt.formattype=FORMAT_VideoInfo2; mt.cbFormat=sizeof(v); mt.pbFormat=reinterpret_cast<BYTE*>(&v);
    BITMAPINFOHEADER* bitmap=nullptr; REFERENCE_TIME* interval=nullptr;
    if (!check(video_fields(mt,bitmap,interval) && bitmap->biWidth==640 && bitmap->biHeight==-480 && *interval==333667,"native VideoInfo2 preserves fractional frame interval")) return false;
    mt.cbFormat=1;
    if (!check(!video_fields(mt,bitmap,interval),"truncated media format rejected")) return false;
    mt.cbFormat=sizeof(v); mt.pbFormat=nullptr;
    return check(!video_fields(mt,bitmap,interval),"null media format rejected");
}

#endif // PIGREC_CAMERA_TESTING
