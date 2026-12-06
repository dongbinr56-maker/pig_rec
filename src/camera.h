// 인수인계: Windows DirectShow 장치 선택, 수동 제어, 프레임 수신의 공개 계약.
// UI는 제품명을 표시하지만 실제 연결에는 CameraInfo::id(모니커)를 사용한다.
// 캡처/설정 API의 호출자는 한 작업 스레드에서 생명주기를 직렬화해야 한다.
// 내부 콜백·관측 스레드의 잠금이 CameraDevice 전체를 범용 thread-safe 객체로 만들지는 않는다.
#ifndef PIGREC_CAMERA_H
#define PIGREC_CAMERA_H

#include "options.h"
#include <opencv2/opencv.hpp>
#include <vector>
#include <string>
#include <memory>
#include <chrono>
#include <functional>

// 동일한 호스트 수신 사건을 두 시계로 기록한다. steady는 순서·경과시간 계산,
// unix_us는 외부 이벤트와 대조하는 UTC이다. 센서 노출 시각은 알 수 없다.
struct CameraReceipt {
    std::chrono::steady_clock::time_point steady;
    std::int64_t unix_us = 0;
};
// 수신 FPS, 저장 FPS, 화면 표시 FPS는 서로 다른 단계의 지표이다. received_frames와
// total_copy_ms는 장치 연결 이후 누계이며 수신 수에는 잘못된 버퍼와 큐 초과도 포함한다.
// 센서 노출 시각과 장비 내부 누락은 이 카운터로 알 수 없다.
struct CameraDiagnostics {
    std::uint64_t received_frames = 0, dropped_frames = 0;
    std::size_t queued_frames = 0;
    double total_copy_ms = 0;
    CameraReceipt latest_receipt{};
    std::uint64_t decoded_frames = 0, decode_failures = 0;
    double total_decode_ms = 0;
    bool native_mjpg = false;
    // capture_latest/preview가 FIFO에서 생략한 수. 독립 미리보기 슬롯의 교체 수와 다르다.
    // 저장 손실과 합산하지 않는다.
    std::uint64_t preview_skipped = 0;
    // 원인별 장치 연결 이후 누계. dropped_frames만 discard_pending()에서 초기화된다.
    std::uint64_t invalid_buffers = 0, queue_overflows = 0, copy_failures = 0;
};
// mode의 식별에는 해상도뿐 아니라 픽셀 형식과 원래 프레임 간격도 필요하다.
// frame_interval 및 범위 값의 단위는 DirectShow REFERENCE_TIME의 100 ns이다.
// native_index는 해당 장치의 GetStreamCaps 인덱스이며 재연결 때 내용을 다시 확인한다.
struct CameraMode {
    int width = 0, height = 0;
    double fps = 0;
    std::string format;
    int native_index = 0;
    std::int64_t frame_interval = 0;
    // 드라이버가 알린 연속 범위이며 내부의 모든 조합을 지원한다는 뜻은 아니다.
    // open()은 실제 선택한 모드의 협상 결과를 확인한다.
    std::int64_t min_frame_interval = 0, max_frame_interval = 0;
    int min_width = 0, max_width = 0, width_step = 0;
    int min_height = 0, max_height = 0, height_step = 0;
};
// 슬라이더 구성용 드라이버 범위와 마지막 요청값. value는 실시간 관측값이 아니다.
// 실제 적용 여부는 set_ok와 SettingsSnapshot의 readback을 함께 확인해야 한다.
struct CameraControl {
    std::string key, name;
    long min = 0, max = 0, step = 1, value = 0;
    bool manual_supported = false;
    std::optional<bool> set_ok;
};

// 제품명은 표시용, id는 DirectShow 모니커 기반 연결용이다.
struct CameraInfo {
    int index;
    std::string name;
    int width;
    int height;
    double fps;
    std::string id;
    std::vector<CameraMode> modes;
    std::string capability_notes;
};

// 장치 없음/드라이버 열거 실패는 빈 목록으로 나타날 수 있다. 모드 목록도
// 연결 성공을 보장하지 않으며 open(device, mode)가 협상 결과를 재검증한다.
std::vector<CameraInfo> enumerate_cameras();

namespace camera_detail {
// 실제 장비를 열지 않는 콜백·수동 제어 계약 회귀의 진입점.
bool native_contract_test();
// 아래 Controls는 구 OpenCV 호출자의 호환 경계와 회귀 시험용이다.
// 현재 제품의 장치 연결·수동 검증은 네이티브 DirectShow 경로를 사용한다.
// 이미 열린 capture에만 적용하며 이 클래스가 장치를 열지는 않는다.
class Controls {
public:
    void apply(cv::VideoCapture& cap, const std::string& backend, const CameraOptions& next);
    SettingsSnapshot poll(const cv::VideoCapture& cap, const std::string& backend) const;
    void reset();
private:
    CameraOptions requested_;
    ApplyResult set_ok_;
    bool applied_ = false;
};
}

// 카메라 핸들: 수동 설정 적용 및 프레임 캡처
class CameraDevice {
public:
    CameraDevice();
    ~CameraDevice();

    // 구 호출자용: 현재 목록에서 조건에 맞는 첫 모드를 선택한다. 새 UI는
    // 같은 크기/FPS의 다른 픽셀 형식을 구분하는 device+mode 오버로드를 사용한다.
    bool open(int index, int width, int height, int fps);
    bool open(const CameraInfo& device, const CameraMode& mode);
    std::vector<CameraControl> controls() const;
    bool set_control(const std::string& key, long value);
    // 모든 광고된 표준 옵션의 수동 적용과 일치하는 조회값이 확인돼야 true.
    // 관측값의 오래됨 여부는 별도 age helper로 판단하므로 호출부의 검사도 유지한다.
    bool manual_ready() const;
    std::string manual_error() const;
    // MTA에서 연 장치를 최초 동기 검증한 뒤 별도 MTA 스레드가 약 100 ms 목표
    // 간격으로 조회한다. 활성 중 snapshot()은 최근 완료된 묶음을 반환한다.
    // 드라이버 Get 자체의 실행 시간에는 상한을 강제하지 못한다.
    bool start_telemetry();
    void stop_telemetry();
    std::uint64_t dropped_frames() const;
    // 시험 수집/본 녹화 시작 경계에서 호출한다. 대기 프레임과 구간 dropped 수를
    // 비우고, 경계 전에 시작된 복사도 나중에 큐로 들어오지 못하게 한다.
    void discard_pending();
    // 마지막으로 큐에서 꺼낸 샘플의 시각. capture 성공 때 반환 데이터와 함께 사용한다.
    // diagnostics.latest_receipt는 소비되지 않은 더 최신 콜백의 시각일 수도 있다.
    CameraReceipt last_capture_time() const;
    CameraDiagnostics diagnostics() const;
    const std::string& error() const { return error_; }
    // 미리보기 sink를 해제한 뒤 관측 스레드를 join하고 그래프/콜백을 해제한다.
    // 진행 중인 드라이버 조회를 강제 종료하지 않으므로 종료가 지연될 수 있다.
    void close();
    bool is_open() const;

    // 요청한 설정값과 실제 드라이버 관측값은 구분하여 기록한다.
    void apply_settings(int exposure, int gain, int white_balance,
                        bool auto_exposure, bool auto_wb, bool auto_focus);
    SettingsSnapshot snapshot();
    ControlRanges ranges() const;
    std::string backend() const;

    // 출력 Mat은 드라이버 버퍼와 독립된 소유 데이터다. MJPG 바이트는 미리보기와
    // 소유 참조를 공유할 수 있으므로 호출부에서 수정하지 않는다. 큐 대기는 최대
    // 100 ms이지만 뒤따르는 디코딩 시간까지 포함한 전체 호출 상한은 아니다.
    // false에는 정상적인 입력 대기도 포함된다. 이것만으로 연결 해제로 판단하지
    // 말고 is_open(), 진단 카운터, 오류 상태를 함께 확인한다.
    bool capture(cv::Mat& frame);
    // FIFO 순서로 MJPG는 소유 JPEG 바이트만, 비압축 입력은 BGR만 반환한다.
    // 이 함수에서 MJPG를 디코딩/재인코딩하지 않는다. 제품의 H.264 변환은 FFmpeg가 맡는다.
    bool capture_recording(cv::Mat& bgr, cv::Mat& jpeg);
    // 대기/호환 소비자용 최신 payload. 제품의 native MJPG 화면은 아래 sink에서 독립 분기한다.
    bool capture_latest(cv::Mat& bgr, cv::Mat& jpeg);
    // native MJPG 콜백의 소유 JPEG를 별도 최신 미리보기 슬롯에 공유한다.
    // open/close와 같은 소유 스레드에서 설치/해제한다. native MJPG가 아니면 false.
    // sink는 수신 스레드에서 호출되므로 픽셀 수정·디코딩·저장·대기 없이 try_lock으로
    // 유한 슬롯만 치환해야 한다. 콜백은 FIFO와 같은 PC 수신 시각을 전달한다.
    // 빈 sink 설정/close 반환 후에는 이전 sink가 실행 중이지 않다.
    using MjpgPreviewSink = std::function<void(const cv::Mat&, CameraReceipt)>;
    bool set_mjpg_preview_sink(MjpgPreviewSink sink);
    // 호환용 최신 축소 미리보기. 녹화/준비 수집은 capture_recording()의 FIFO를 사용한다.
    bool capture_preview(cv::Mat& frame, int max_width = 1280);
    // 축소 미리보기 크기가 아니라 연결 후 확인한 원본 스트림 크기를 반환한다.
    cv::Size source_size() const;

private:
    bool capture_impl(cv::Mat& frame, bool preview, int max_width, cv::Mat* jpeg = nullptr);
    SettingsSnapshot snapshot_native() const;
    SettingsSnapshot snapshot_current() const;
    friend bool camera_detail::native_contract_test();
    struct Native;
    std::shared_ptr<Native> native_;
    struct Telemetry;
    std::shared_ptr<Telemetry> telemetry_;
    std::string error_;
    CameraOptions requested_;
    cv::VideoCapture cap_;
    bool opened_ = false;
    camera_detail::Controls controls_;
};

#endif // PIGREC_CAMERA_H
