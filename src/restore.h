// H.264 영상에서 PNG와 프레임 대응 정보를 내보낸다. 원본을 읽기 전용 점검하는 recovery와 구분한다.
// 기존 보관본은 독립 기준 해시와 비교한다. 직접 저장은 현재 MKV/기존 MP4의 디코딩·PTS·로그 및 출력 PNG를
// 대조하며 촬영 당시 원본 픽셀/과거 해시가 복원되었다고 주장하지 않는다.
// 출력은 원본 밖의 새 폴더 또는 빈 폴더만 허용한다. 원본 파일은 변경하지 않는다.

#pragma once
#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>

// verify_only는 PNG 생성을 생략하지만 해당 세션 방식의 디코딩/PTS/메타데이터 검증은 수행한다.
struct RestoreOptions {
    std::filesystem::path session, output, ffmpeg;
    bool verify_only = false;
    // Optional deterministic storage query for regression tests; normal callers
    // query the destination volume and quota with GetDiskFreeSpaceExW.
    std::function<bool(const std::filesystem::path&, std::uint64_t&, std::uint64_t&, std::uint64_t&)> storage_query;
};
// frames는 검증 진행량이다. 일부 프레임이 성공해도 verified가 false이면 전체 복원 성공이 아니다.
struct RestoreReport {
    bool verified = false, cancelled = false;
    // 손실 세션의 검증은 저장된 H.264의 디코딩 결과에 대한 검증이며 압축 전 픽셀 복원이 아니다.
    bool pixel_lossless = true;
    std::int64_t frames = 0;
    std::filesystem::path report_path;
    std::string error;
};
// Requires a new/empty output directory. Legacy archives also require their independent reference hashes.
// Originals are read only. PNGs, copied metadata and a verification report are new.
RestoreReport restore_session(const RestoreOptions& options,
    const std::function<bool()>& cancelled = {},
    const std::function<void(std::int64_t)>& progress = {});
int run_restore(const std::filesystem::path& session,const std::filesystem::path& output,
    const std::filesystem::path& ffmpeg = {},
    const std::function<bool()>& cancelled = {}) noexcept;
