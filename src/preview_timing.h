// 인수인계: 입력 프레임의 수신 시각으로 미리보기 처리 빈도를 결정하는 순수 스케줄러.
// 원본 녹화의 프레임 선택/FPS를 제한하는 용도로 사용하지 않는다.
// UI나 카메라를 호출하지 않으며 실제 출력 FPS는 별도 화면 표시 계층에서 집계한다.
#pragma once

#include <algorithm>
#include <chrono>
#include <cmath>
#include <optional>

// One lightweight decision per newly received frame. Deadlines retain phase instead
// of restarting after each (possibly late) frame. This class does not sleep or queue.
// 한 소비 스레드에서 사용한다. 기준 시각은 steady_clock이며 UTC를 넣지 않는다.
// 오래 멈춘 뒤 지난 표시 횟수를 따라잡는 반복 작업을 만들지 않는 것이 핵심 계약이다.
class PreviewCadence {
public:
    using Clock = std::chrono::steady_clock;
    using TimePoint = Clock::time_point;
    using Duration = Clock::duration;

    explicit PreviewCadence(double fps = 15.0) { set_fps(fps); }

    // 동일한 주기의 반복 지정은 위상을 유지한다. 실제 FPS 변경 시에만 다음
    // 입력을 새 기준으로 삼는다. 1~60 FPS 범위와 비정상 값 보정은 표시 경로 정책이다.
    void set_fps(double fps) {
        if (!std::isfinite(fps)) fps = 15.0;
        fps = std::clamp(fps, 1.0, 60.0);
        const auto period = std::chrono::duration_cast<Duration>(std::chrono::duration<double>(1.0 / fps));
        if (period == period_) return;
        period_ = period;
        // A bounded allowance prevents nearly-on-time source frames from being
        // dropped merely because they precede a deadline by clock/scheduling jitter.
        tolerance_ = std::min(std::chrono::duration_cast<Duration>(std::chrono::milliseconds(2)), period_ / 20);
        reset();
    }

    void reset() { last_.reset(); next_ = {}; }

    // 수신 시각마다 한 번 판단한다. 허용 오차 때문에 순간 간격은 명목 주기보다
    // 짧을 수 있으므로 이 클래스를 엄밀한 전송 속도 제한기로 사용하지 않는다.
    bool due(TimePoint now) {
        if (!last_) {
            last_ = now;
            next_ = now + period_;
            return true;
        }
        // Never publish duplicate timestamps or burst through overdue slots after
        // a stall. A small timing allowance is intentionally not a strict FPS cap.
        if (now <= *last_ || now - *last_ < period_ - tolerance_ * 2) return false;
        if (now + tolerance_ < next_) return false;

        // 현재 시각이 지나친 슬롯을 한 번에 건너뛰되 기존 위상을 유지한다.
        // 매번 now+period로 재설정하면 소폭 지터가 입력 한 프레임의 추가 손실로 커진다.
        const auto slots = (now + tolerance_ - next_) / period_ + 1;
        next_ += period_ * slots;
        last_ = now;
        return true;
    }

    bool due(TimePoint now, double fps) { set_fps(fps); return due(now); }

    Duration period() const { return period_; }
    Duration tolerance() const { return tolerance_; }

private:
    Duration period_{}, tolerance_{};
    TimePoint next_{};
    std::optional<TimePoint> last_;
};

using PreviewTiming = PreviewCadence;
