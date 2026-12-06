// 구형 schema 4 H264 세션의 수집 원본을 지정 비트레이트의 손실 H.264 MP4로 변환한다.
// 검증 대상은 출력 디코딩의 프레임 수·해상도·PTS 및 파일 무결성이다.
// 원본 픽셀과의 동일성을 주장하지 않으며 기존 RGB 무손실 API는 별도로 유지한다.
#pragma once
#include "lossless_archive.h"

struct H264ArchiveOptions {
    // 0은 recording-start.json에 기록된 값을 사용한다. 명시 값은 기록값과 같아야 한다.
    double target_bitrate_mbps = 0;
    // 최종 출력·메타데이터 검증과 완료 문서 공개 후 해당 수집 MKV만 삭제한다.
    // true는 진단용 보존 정책이며 recording-start의 정책과 일치해야 한다.
    bool retain_sources = false;
};
using H264ArchiveProgress = LosslessArchiveProgress;
using H264ArchiveResult = LosslessArchiveResult;

// 정상 종료된 schema 4 H264 세션만 처리한다. 콜백은 호출 스레드에서 실행된다.
// 짝수 해상도를 요구하며 크기 변경이나 무음 프레임 보간을 수행하지 않는다.
H264ArchiveResult h264_archive_session(
    const std::filesystem::path& session, const std::filesystem::path& ffmpeg_exe,
    const H264ArchiveOptions& options = {}, const std::function<bool()>& cancelled = {},
    const std::function<void(const H264ArchiveProgress&)>& progress = {});

// 완료된 짧은 샘플의 출력 바이트/프레임과 변환 속도이다. 임시 원본 용량은 포함하지 않는다.
LosslessEstimate estimate_h264(
    const std::filesystem::path& sample_session, const std::filesystem::path& ffmpeg_exe,
    const H264ArchiveOptions& options = {}, const std::function<bool()>& cancelled = {},
    const std::function<void(const H264ArchiveProgress&)>& progress = {});
