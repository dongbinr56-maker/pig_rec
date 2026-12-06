// 사용자 설정 계약. 객체 자체는 스레드 안전하지 않으므로 UI와 작업 스레드가 복사본을 사용한다.
#ifndef PIGREC_APP_H
#define PIGREC_APP_H

#include <string>
#include <map>
#include <cstdint>
#include <windows.h>

// Windows INI에 저장하는 사용자 설정과 세션 실행 옵션.
struct AppConfig {
    // 카메라
    int camera_index = 0;
    int width = 3840;
    int height = 2160;
    double fps = 30.0;
    // 순번은 재연결 때 달라질 수 있다. 장비 식별자·픽셀 형식·프레임 간격까지 함께 복원한다.
    std::string camera_id;
    std::string camera_name;
    std::string input_format;
    std::int64_t frame_interval = 0; // DirectShow 100ns 단위. 0은 저장된 값 없음.
    // 장비 식별자 → 옵션 키 → 드라이버 단위의 수동 값. 서로 다른 장비의 설정을 섞지 않는다.
    std::map<std::string, std::map<std::string, long>> manual_profiles;
    // 고정 필드는 이전 설정/로그와의 호환용이며 실제 지원 옵션은 동적 controls로 검증한다.
    int exposure = -6;        // 호환 기본값. 실제 수동 요청/관측은 동적 옵션에서 확인한다.
    int gain = 32;
    int white_balance = 4600; // 호환 기본값. 단위와 적용 범위는 장비 드라이버에 따른다.
    bool auto_exposure = false;
    bool auto_wb = false;
    bool auto_focus = false;

    // 저장
    std::string save_dir;
    int segment_seconds = 1800;   // 새 H264 녹화: 1시간 폴더마다 30분 분할 2개.
    std::string codec = "H264"; // 손실 H.264. 구형 세션의 H264_LOSSLESS 처리는 별도 호환 경로로 유지한다.
    // UI는 H.264 MKV 직접 저장을 사용한다. false는 기존 수집 세션 호환/회귀 전용이다.
    bool realtime_h264 = false;
    std::string h264_encoder = "libx264", h264_preset = "veryfast";
    std::string ffmpeg_executable; // 비어 있으면 실행 파일 옆의 고정 런타임을 사용한다.
    // 실제 인코더에 전달할 목표 비트레이트이며 단위는 십진 Mbps이다. 추정용 구형 값과 구분한다.
    static constexpr int default_target_bitrate_mbps = 100;
    static constexpr int min_target_bitrate_mbps = 1;
    static constexpr int max_target_bitrate_mbps = 1000;
    int target_bitrate_mbps = default_target_bitrate_mbps;
    int estimated_bitrate_mbps = 50; // 이전 INI 왕복용. 새 인코더나 용량 예측의 입력으로 사용하지 않는다.

    // 이전 INI/호환 로그용 ROSC 기준. 새 전방 이벤트는 Recorder::add_event로 등록한다.
    std::string rosc_time;        // "YYYY-MM-DD HH:MM:SS"

    // 폴더가 속한 볼륨 사용률과 마감 여유 공간. 폴더 자체의 크기 제한이 아니다.
    int auto_stop_threshold_percent = 95;
    int min_free_gb = 50;

    // JPEG 미리보기의 상한. 녹화 입력 FPS나 해상도를 낮추는 설정이 아니다.
    std::string preview_title = "Camera Preview";
    int preview_max_fps = 15;

    bool recording = false;
};

// 전역 설정 인스턴스 (메인 윈도우와 모듈 간 공유)
extern AppConfig g_config;

// INI 파일 경로 (기본: 사용자 LocalAppData/PigRec)
extern std::string g_ini_path;

// 상대 경로는 LocalAppData/PigRec, 절대 경로는 그대로 사용한다. 없는 키는 기본값으로 읽는다.
// 구형 자동 촬영/코덱/분할 설정은 현재 수동·H264·30분 정책으로 정규화한다.
bool load_config(const std::string& path);

// UTF-16 임시 INI 작성 후 교체한다. 검사된 쓰기/교체 실패는 false이며 이전 파일을 보존한다.
// 마지막 INI 캐시 flush 호출의 성공 여부까지 검증하는 계약은 아니다.
bool save_config(const std::string& path);

#endif // PIGREC_APP_H
