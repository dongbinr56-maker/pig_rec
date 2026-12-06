// 외부 FFmpeg 프로세스 한 개의 실행/출력 수집/취소 수명을 관리하는 공통 API이다.
// 인수는 셸 명령 문자열이 아닌 Windows argv 값이며 실행 파일을 명시하여 직접 실행한다.
// 콜백은 호출 스레드에서 동작한다. stdout 조각은 줄이나 프레임 경계와 일치하지 않을 수 있다.
// 정상 프로세스 종료만으로 무손실이 증명되지는 않는다. 상위 모듈이 해시와 PTS를 검증한다.

#pragma once
#include <cstddef>
#include <filesystem>
#include <functional>
#include <string>
#include <vector>

struct ProcessResult {
    int exit_code = -1;
    bool cancelled = false;
    std::string error;
};
// Runs one owned, hidden process. No shell parsing; args are Windows argv values.
// Stdout is streamed in bounded chunks; stderr is retained at diagnostic_log.
ProcessResult run_ffmpeg(const std::filesystem::path& exe,
    const std::vector<std::wstring>& args, const std::filesystem::path& diagnostic_log,
    const std::function<bool()>& cancel = {},
    const std::function<void(const unsigned char*, std::size_t)>& stdout_consumer = {},
    const std::function<void()>& pulse = {});
