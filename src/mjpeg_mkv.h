// 현재 FFmpeg stdin 전달 형식과 구형 디스크 수집 원본에 쓰는 Matroska 작성기이다.
// native JPEG/무압축 BGR24와 µs PTS를 보존한다. 최종 H.264 MKV의 1ms 시간 단위와는 별개이다.
// 누락된 시간 구간에 프레임을 합성하지 않으며 H.264 인코딩은 담당하지 않는다.

#pragma once
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <opencv2/core.hpp>
#include <string>
#include <vector>

// 한 입력 프레임마다 크기가 확정된 Cluster를 쓰며 디코딩/재인코딩은 하지 않는다.
class MjpegMkvWriter {
  public:
    ~MjpegMkvWriter();
    void open(const std::filesystem::path &path, cv::Size size, double nominal_fps, bool raw_bgr = false);
    using ByteSink = std::function<void(const unsigned char*, std::size_t)>;
    // seek 없는 stdin 스트림용이다. callback 성공은 전송 완료이며 디스크 기록을 뜻하지 않는다.
    // 정상 close에도 파일 색인/Duration 패치를 하지 않는다. callback은 호출 스레드에서 실행된다.
    void open_stream(ByteSink sink, cv::Size size, double nominal_fps, bool raw_bgr = false);
    void write(const cv::Mat &jpeg, std::int64_t pts_us);
    void write_bgr(const cv::Mat &bgr, std::int64_t pts_us);
    void flush();
    void close();
    bool is_open() const { return output_.is_open() || bool(sink_); }
    std::uint64_t bytes_written() const { return bytes_; }
    std::int64_t duration_us() const { return count_ ? last_pts_ + default_duration_us_ : 0; }
    static cv::Size jpeg_size(const cv::Mat &jpeg);
    // 끝이 잘린 파일도 읽을 수 있었던 완전한 프레임 접두 구간의 PTS를 반환한다.
    // complete와 프레임 수를 따로 확인해야 하며 이 결과만으로 픽셀 무손실을 증명하지 않는다.
    struct Scan {
        bool native = false, complete = false, cancelled = false;
        std::vector<std::int64_t> pts_us;
        std::string issue;
        // 확인한 파일 접두 구간의 끝 위치이다. 점검 과정에서 원본을 자르거나 수정하지 않는다.
        std::uint64_t valid_prefix_bytes = 0;
    };
    static Scan inspect(const std::filesystem::path &path, bool verify_decode = true,
                        const std::function<bool()> &cancelled = {});

  private:
    struct Cue {
        std::int64_t pts;
        std::uint64_t position;
    };
    void put(const std::vector<unsigned char> &bytes);
    void put(const unsigned char* bytes, std::size_t size);
    void initialize(cv::Size size, double nominal_fps, bool raw_bgr);
    void write_payload(const unsigned char *bytes, std::size_t size, std::int64_t pts_us);
    std::ofstream output_;
    ByteSink sink_;
    cv::Size size_;
    bool raw_bgr_ = false;
    std::uint64_t bytes_ = 0, segment_data_ = 0, seek_head_pos_ = 0, duration_pos_ = 0;
    std::int64_t last_pts_ = 0, count_ = 0, default_duration_us_ = 0;
    std::vector<Cue> cues_;
};
