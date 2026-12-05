#ifndef PIGREC_APP_H
#define PIGREC_APP_H

#include <string>
#include <windows.h>

// PigRec 전역 설정 (Windows INI 파일로 영구 저장, 외부 의존성 없음)
struct AppConfig {
    // 카메라
    int camera_index = 0;
    int width = 3840;
    int height = 2160;
    int fps = 30;
    int exposure = -6;        // 수동 고정 값 (자동 모드 해제)
    int gain = 32;
    int white_balance = 4600; // 색온도 K (자동 모드 해제)
    bool auto_exposure = false;
    bool auto_wb = false;
    bool auto_focus = false;

    // 저장
    std::string save_dir;
    int segment_seconds = 3600;   // 1시간 세그먼트
    std::string codec = "MJPG";   // H.264 대신 MJPEG 기본 (프레임 간 압축 없음)
    int estimated_bitrate_mbps = 50;

    // ROSC 기준
    std::string rosc_time;        // "YYYY-MM-DD HH:MM:SS"

    // 저장소
    int auto_stop_threshold_percent = 95;
    int min_free_gb = 50;

    // UI
    std::string preview_title = "Camera Preview";
    int preview_max_fps = 15;

    bool recording = false;
};

// 전역 설정 인스턴스 (메인 윈도우와 모듈 간 공유)
extern AppConfig g_config;

// INI 파일 경로 (exe와 동일 디렉터리)
extern std::string g_ini_path;

// 설정 로드 (Windows 네이티브 INI API, 의존성 없음)
bool load_config(const std::string& path);

// 설정 저장
bool save_config(const std::string& path);

#endif // PIGREC_APP_H