// No physical device or GUI: native contracts and the legacy OpenCV boundary use fixtures.
// 인수인계: 실제 장비/GUI 없이 수동 옵션 계약을 검증하는 현재 회귀 시험.
// 아래 OpenCV 모형은 호환 API를, camera.cpp의 native_contract_test는 실제 네이티브
// 큐·변환·관측 코드를 검사한다. 장비 드라이버 호환성이나 장시간 성능 시험은 아니다.
#include "camera.h"
#include <chrono>
#include <cstdio>
#include <limits>
#include <map>
#include <utility>

#define CHECK(...) do { if (!(__VA_ARGS__)) { std::printf("line %d: %s\n", __LINE__, #__VA_ARGS__); return false; } } while (false)

using Writes = std::vector<std::pair<int, double>>;
// 쓰기 호출과 조회 순서를 보관하고 실패값을 주입하는 모형이다. 기본 -1은
// 구 DSHOW getter의 실패 표식을 재현하며 실제 유효한 0과 구분하도록 설계했다.
struct Capture final : cv::VideoCapture {
    Writes writes;
    int rejected = -1;
    std::map<int, double> values;
    mutable std::vector<int> reads;
    mutable std::int64_t first_read_us = 0, last_read_us = 0;
    bool set(int id, double v) override {
        writes.emplace_back(id, v);
        return id != rejected;
    }
    double get(int id) const override {
        using namespace std::chrono;
        last_read_us = duration_cast<microseconds>(system_clock::now().time_since_epoch()).count();
        if (reads.empty()) first_read_us = last_read_us;
        reads.push_back(id);
        const auto it = values.find(id);
        return it == values.end() ? -1.0 : it->second;
    }
};

static bool unknown(const DriverValues& v) {
    return !v.exposure && !v.gain && !v.white_balance && !v.focus && !v.auto_exposure && !v.auto_wb && !v.auto_focus;
}
static bool unknown(const ApplyResult& r) { return !r.exposure && !r.gain && !r.white_balance && !r.focus; }

// 닫힌 장치에서도 사용자의 요청은 보관하지만 관측값/설정 성공을 만들어내지 않는지 확인한다.
static bool closed_requests() {
    CameraDevice camera;
    camera.apply_settings(-8, 0, 4200, true, true, true);
    const auto s = camera.snapshot();
    CHECK(camera.backend() == "none" && s.source == "none");
    CHECK(s.poll_begin_unix_us > 0 && s.poll_end_unix_us >= s.poll_begin_unix_us);
    CHECK(s.requested.exposure == -8 && s.requested.gain == 0 && s.requested.white_balance == 4200);
    CHECK(s.requested.auto_exposure && s.requested.auto_wb && s.requested.auto_focus);
    CHECK(unknown(s.observed) && unknown(s.set_ok));
    return true;
}

// 역사적 기본 범위가 드라이버 조회 범위로 잘못 표시되지 않는지 확인한다.
static bool profile_bounds() {
    const CameraDevice camera;
    const auto r = camera.ranges();
    CHECK(r[0].min == -11 && r[0].max == -2);
    CHECK(r[1].min == 0 && r[1].max == 255);
    CHECK(r[2].min == 2800 && r[2].max == 6500);
    for (const auto& range : r) CHECK(range.step == 1 && !range.driver_reported);
    return true;
}

// MSMF 호환 쓰기: 모드별 setter 차이, 중복 쓰기 방지, 거부 결과의 유지가 목적이다.
static bool msmf_writes() {
    Capture cap;
    camera_detail::Controls controls;
    CameraOptions o{-8, 32, 4600, true, true, false};
    controls.apply(cap, "MSMF", o);
    CHECK(cap.writes == Writes{{cv::CAP_PROP_AUTO_EXPOSURE, 1}, {cv::CAP_PROP_GAIN, 32}, {cv::CAP_PROP_AUTOFOCUS, 0}});
    auto ok = controls.poll(cap, "MSMF").set_ok;
    CHECK(ok.exposure == true && ok.gain == true && !ok.white_balance && ok.focus == true);

    cap.writes.clear();
    controls.apply(cap, "MSMF", o);
    CHECK(cap.writes.empty());
    o.gain = 0;
    cap.rejected = cv::CAP_PROP_GAIN;
    controls.apply(cap, "MSMF", o);
    CHECK(cap.writes == Writes{{cv::CAP_PROP_GAIN, 0}});
    ok = controls.poll(cap, "MSMF").set_ok;
    CHECK(ok.exposure == true && ok.gain == false && !ok.white_balance && ok.focus == true);

    cap.writes.clear();
    o.exposure = -10;
    o.white_balance = 5100;
    controls.apply(cap, "MSMF", o); // inactive manual values are not writes
    CHECK(cap.writes.empty());
    CHECK(!controls.poll(cap, "MSMF").set_ok.exposure);
    o.auto_exposure = o.auto_wb = false;
    controls.apply(cap, "MSMF", o);
    CHECK(cap.writes == Writes{{cv::CAP_PROP_EXPOSURE, -10}, {cv::CAP_PROP_TEMPERATURE, 5100}});
    ok = controls.poll(cap, "MSMF").set_ok;
    CHECK(ok.exposure == true && ok.white_balance == true && ok.gain == false);
    cap.writes.clear();
    o.auto_wb = true;
    controls.apply(cap, "MSMF", o);
    CHECK(cap.writes.empty() && !controls.poll(cap, "MSMF").set_ok.white_balance);
    return true;
}

// DSHOW 호환 쓰기: 수동 노출은 모드 전환 성공 후 값을 적용하고 재연결 시 상태를 비운다.
static bool dshow_writes() {
    Capture cap;
    camera_detail::Controls controls;
    CameraOptions o;
    cap.rejected = cv::CAP_PROP_AUTO_EXPOSURE;
    controls.apply(cap, "DSHOW", o);
    CHECK(cap.writes == Writes{{cv::CAP_PROP_AUTO_EXPOSURE, 0}, {cv::CAP_PROP_GAIN, 32},
                               {cv::CAP_PROP_WHITE_BALANCE_BLUE_U, 4600}, {cv::CAP_PROP_AUTOFOCUS, 0}});
    cap.values[cv::CAP_PROP_EXPOSURE] = -4;
    const auto s = controls.poll(cap, "DSHOW");
    CHECK(s.requested.exposure == -6 && s.set_ok.exposure == false && s.observed.exposure == -4);
    cap.writes.clear();
    cap.rejected = -1;
    o.exposure = -7;
    controls.apply(cap, "DSHOW", o);
    CHECK(cap.writes == Writes{{cv::CAP_PROP_AUTO_EXPOSURE, 0}, {cv::CAP_PROP_EXPOSURE, -7}});
    cap.writes.clear();
    o.auto_exposure = o.auto_wb = o.auto_focus = true;
    controls.apply(cap, "DSHOW", o);
    CHECK(cap.writes == Writes{{cv::CAP_PROP_AUTO_EXPOSURE, 1}, {cv::CAP_PROP_AUTO_WB, 1}, {cv::CAP_PROP_AUTOFOCUS, 1}});
    CHECK(controls.poll(cap, "DSHOW").set_ok.white_balance == true);
    cap.writes.clear();
    controls.reset(); // close/reopen: no set result or deduplication from the previous device
    CHECK(unknown(controls.poll(cap, "none").set_ok));
    controls.apply(cap, "DSHOW", o);
    CHECK(cap.writes == Writes{{cv::CAP_PROP_AUTO_EXPOSURE, 1}, {cv::CAP_PROP_GAIN, 32},
                               {cv::CAP_PROP_AUTO_WB, 1}, {cv::CAP_PROP_AUTOFOCUS, 1}});
    return true;
}

// 요청/관측 차이, 조회 시각 범위, 잘못된 숫자와 자동 플래그의 null 처리를 검증한다.
static bool dshow_polls() {
    Capture cap;
    camera_detail::Controls controls;
    cap.values = {{cv::CAP_PROP_EXPOSURE, -9}, {cv::CAP_PROP_GAIN, 0}, {cv::CAP_PROP_WHITE_BALANCE_BLUE_U, 4300},
                  {cv::CAP_PROP_FOCUS, 0}, {cv::CAP_PROP_AUTO_WB, 0}, {cv::CAP_PROP_AUTOFOCUS, 2},
                  {cv::CAP_PROP_AUTO_EXPOSURE, 1}}; // not a supported DSHOW getter, even if this stub has an answer
    auto s = controls.poll(cap, "DSHOW");
    CHECK(s.source == "opencv:DSHOW" && unknown(s.set_ok));
    CHECK(!cap.reads.empty() && s.poll_begin_unix_us <= cap.first_read_us && s.poll_end_unix_us >= cap.last_read_us);
    CHECK(s.requested.exposure == -6 && s.observed.exposure == -9 && s.observed.gain == 0);
    CHECK(s.observed.white_balance == 4300 && s.observed.focus == 0);
    CHECK(!s.observed.auto_exposure && s.observed.auto_wb == false && s.observed.auto_focus == false);

    cap.reads.clear();
    cap.values = {{cv::CAP_PROP_GAIN, 19}, {cv::CAP_PROP_AUTO_WB, 1}, {cv::CAP_PROP_AUTOFOCUS, 1}};
    s = controls.poll(cap, "DSHOW"); // missing numeric getters now return -1, never the prior sample or request
    CHECK(!cap.reads.empty() && !s.observed.exposure && !s.observed.white_balance && !s.observed.focus);
    CHECK(s.observed.gain == 19 && s.observed.auto_wb == true && s.observed.auto_focus == true);
    cap.values = {{cv::CAP_PROP_EXPOSURE, -1}, {cv::CAP_PROP_GAIN, std::numeric_limits<double>::quiet_NaN()},
                  {cv::CAP_PROP_WHITE_BALANCE_BLUE_U, 1.5}, {cv::CAP_PROP_FOCUS, 1e20},
                  {cv::CAP_PROP_AUTO_WB, -1}, {cv::CAP_PROP_AUTOFOCUS, 3}};
    CHECK(unknown(controls.poll(cap, "DSHOW").observed));
    CHECK(cap.writes.empty());
    return true;
}

// 현재값을 신뢰할 수 없는 백엔드가 기본값을 실제 촬영 조건으로 기록하지 못하게 한다.
static bool unavailable_polls() {
    Capture cap;
    camera_detail::Controls controls;
    cap.values = {{cv::CAP_PROP_GAIN, 32}, {cv::CAP_PROP_TEMPERATURE, 4600}, {cv::CAP_PROP_AUTO_EXPOSURE, 0}};
    for (const std::string backend : {"MSMF", "FFMPEG"}) {
        const auto s = controls.poll(cap, backend);
        CHECK(unknown(s.observed) && s.source == "opencv:" + backend + ":readback-unavailable");
        CHECK(cap.reads.empty()); // default-only MSMF and unaudited backends cannot supply current values
    }
    controls.apply(cap, "FFMPEG", CameraOptions{});
    CHECK(cap.writes.empty() && unknown(controls.poll(cap, "FFMPEG").set_ok));
    return true;
}

// 네이티브 계약과 과거 OpenCV 경계를 함께 유지하되 결과는 각각 독립적으로 출력한다.
int main() {
    bool ok = true;
    const auto run = [&](const char* name, bool success) {
        std::printf("%s: %s\n", name, success ? "PASS" : "FAIL");
        if (!success) ok = false;
    };
    run("native_buffer_and_manual_contract", camera_detail::native_contract_test());
    run("closed_requests", closed_requests());
    run("profile_bounds", profile_bounds());
    run("msmf_writes", msmf_writes());
    run("dshow_writes", dshow_writes());
    run("dshow_polls", dshow_polls());
    run("unavailable_polls", unavailable_polls());
    return ok ? 0 : 1;
}
