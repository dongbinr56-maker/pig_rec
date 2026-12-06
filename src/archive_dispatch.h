// 직접 저장 세션은 재인코딩 없이 검증하고 구형 세션만 시작 기록의 코덱에 맞는 후처리로 보낸다.
// 현재 UI 설정으로 과거 세션의 저장 계약을 바꾸지 않는다.
#pragma once
#include "lossless_archive.h"

LosslessArchiveResult archive_recording_session(const std::filesystem::path& session,
    const std::filesystem::path& ffmpeg,
    const std::function<bool()>& cancelled = {},
    const std::function<void(const LosslessArchiveProgress&)>& progress = {});
