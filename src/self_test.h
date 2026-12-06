// 카메라를 열지 않고 합성 프레임으로 수집/보관/복원을 점검하는 설치 진단 진입점이다.
// 지정 폴더에 진단 산출물을 쓰며 성공 0, 실패 1을 반환하고 예외를 호출자에게 넘기지 않는다.

#pragma once
#include <filesystem>
int run_self_test(const std::filesystem::path& directory) noexcept;
