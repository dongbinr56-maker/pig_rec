// 인수인계: 실제 대기 없이 합성 단조 시각을 공급하는 미리보기 주기 회귀 시험.
// 이전 스케줄러의 30→15 FPS 지터 손실을 재현하고 위상 유지, 중복 방지, 정지 후
// 복귀를 확인한다. CPU 처리 속도나 카메라 하드웨어 FPS를 측정하는 벤치마크는 아니다.
#include "preview_timing.h"
#include <cstdint>
#include <iostream>
#include <stdexcept>
#include <vector>

using namespace std::chrono;
using Time = PreviewCadence::TimePoint;
// 나노초 단위의 고정 시간축을 써서 실행 머신 부하가 테스트의 입력 간격을 바꾸지 않게 한다.
static Time at(std::int64_t ns) { return Time{} + duration_cast<PreviewCadence::Duration>(nanoseconds(ns)); }
static void require(bool ok, const char* message) { if (!ok) throw std::runtime_error(message); }

// 처리된 개수만 보지 않고 연속 표시 간격과 동일 프레임의 재수락도 함께 검사한다.
static int sample(PreviewCadence& cadence, const std::vector<Time>& input) {
    int count = 0;
    std::optional<Time> previous;
    for (const auto time : input) {
        if (!cadence.due(time)) continue;
        if (previous) require(time - *previous >= cadence.period() - cadence.tolerance() * 2, "preview burst after delay");
        previous = time;
        ++count;
        require(!cadence.due(time), "same frame timestamp accepted twice");
    }
    return count;
}

int main() {
    try {
        // Pairwise arrivals around a 30fps clock. A deadline restarted at each
        // selected frame loses a whole source period whenever the next pair is early.
        std::vector<Time> thirty;
        for (int n = 0; n < 600; ++n) {
            const std::int64_t jitter = n % 3 == 0 ? 0 : (n % 3 == 1 ? -500000 : 500000);
            thirty.push_back(at(static_cast<std::int64_t>(n) * 33333333 + jitter));
        }
        PreviewCadence cadence(15);
        const int fixed_count = sample(cadence, thirty);
        Time old_next{};
        int old_count = 0;
        for (const auto t : thirty) if (t >= old_next) { ++old_count; old_next = t + cadence.period(); }
        require(fixed_count >= 299 && fixed_count <= 301, "30fps input did not yield approximately15fps");
        require(old_count < fixed_count - 30, "jitter scenario did not expose old scheduler quantization");

        // At the target input rate, arrivals up to1.5ms early must remain visible.
        std::vector<Time> fifteen;
        for (int n = 0; n < 300; ++n) {
            const std::int64_t jitter = n == 0 ? 0 : (n % 2 ? 1500000 : -1500000);
            fifteen.push_back(at(static_cast<std::int64_t>(n) * 66666667 + jitter));
        }
        cadence.reset();
        require(sample(cadence, fifteen) == 300, "near-deadline15fps frames were systematically skipped");

        // 실제 기본 미리보기 상한인 30 FPS에서도 경계 지터와 반복 FPS 지정이
        // 불필요한 누락이나 스케줄 초기화를 만들지 않는지 확인한다.
        PreviewTiming thirty_target(30);
        std::vector<Time> thirty_near;
        for (int n = 0; n < 300; ++n) {
            const std::int64_t jitter = n == 0 ? 0 : (n % 2 ? 1500000 : -1500000);
            thirty_near.push_back(at(static_cast<std::int64_t>(n) * 33333334 + jitter));
        }
        require(sample(thirty_target, thirty_near) == 300, "30fps source/target loses near-deadline frames");
        thirty_target.reset();
        int repeated_rate_count = 0;
        for (const auto t : thirty_near) if (thirty_target.due(t, 30)) ++repeated_rate_count;
        require(repeated_rate_count == 300, "passing unchanged FPS resets the cadence");

        cadence.reset();
        require(cadence.due(at(0)), "first frame missing");
        // 10초 정지 뒤에는 새 프레임 하나만 표시하고 밀린 표시를 폭주시키지 않는다.
        require(cadence.due(at(10000000000LL)), "first frame after stall missing");
        for (int n = 1; n <= 60; ++n) require(!cadence.due(at(10000000000LL + n * 1000000LL)), "catch-up burst after stall");
        require(cadence.due(at(10066666667LL)), "phase did not recover after stall");
        cadence.set_fps(30);
        require(cadence.due(at(20000000000LL)), "rate change did not reset cadence");
        require(!cadence.due(at(20001000000LL)), "rate change allows immediate duplicate publication");
        cadence.reset();
        // 입력이 목표보다 느리면 모든 새 프레임을 보여주고 가상의 프레임을 만들지 않는다.
        std::vector<Time> slow;
        for (int n = 0; n < 50; ++n) slow.push_back(at(static_cast<std::int64_t>(n) * 100000000));
        require(sample(cadence, slow) == 50, "slower source frames were unnecessarily discarded");

        std::cout << "PASS: 30fps jitter: previous=" << old_count << ", phase-locked=" << fixed_count
                  << ";15/30fps near-deadline input, stall, duplicate, rate change and slow-source cases\n";
        return 0;
    } catch (const std::exception& e) { std::cerr << e.what() << '\n'; return 1; }
}
