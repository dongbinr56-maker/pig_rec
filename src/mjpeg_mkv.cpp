// FFmpeg stdin 전달 및 구형 수집 원본을 위한 최소 Matroska 구현이다. native JPEG는 재압축하지 않는다.
// 원시 영상은 행 패딩을 제외한 top-down BGR24로 저장하고 픽셀 값을 바꾸지 않는다.
// 각 프레임을 크기가 확정된 완전한 Cluster로 기록하여 프로세스 중단 후 앞부분을 검사할 수 있게 한다.
// 전원 장애에 대한 내구성 보장과 정상 종료 색인 발행은 구분해야 한다.

#include "mjpeg_mkv.h"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <opencv2/imgcodecs.hpp>
#include <stdexcept>

namespace {
using Bytes = std::vector<unsigned char>;
void id(Bytes &b, std::uint32_t value) {
    int n = value > 0xffffff ? 4 : value > 0xffff ? 3 : value > 0xff ? 2 : 1;
    for (int i = n - 1; i >= 0; --i)
        b.push_back(static_cast<unsigned char>(value >> (i * 8)));
}
// EBML 크기의 가변 길이 정수를 작성한다. 전부 1인 예약 값은 일반 크기로 사용하지 않는다.
void vint(Bytes &b, std::uint64_t value) {
    int n = 1;
    while (n < 8 && value >= ((std::uint64_t{1} << (n * 7)) - 1))
        ++n;
    if (value >= ((std::uint64_t{1} << 56) - 1))
        throw std::runtime_error("Matroska element is too large");
    value |= std::uint64_t{1} << (n * 7);
    for (int i = n - 1; i >= 0; --i)
        b.push_back(static_cast<unsigned char>(value >> (i * 8)));
}
void elem(Bytes &b, std::uint32_t tag, const Bytes &value) {
    id(b, tag);
    vint(b, value.size());
    b.insert(b.end(), value.begin(), value.end());
}
void integer(Bytes &b, std::uint32_t tag, std::uint64_t value) {
    Bytes v;
    int n = 1;
    while (n < 8 && value >> (n * 8))
        ++n;
    for (int i = n - 1; i >= 0; --i)
        v.push_back(static_cast<unsigned char>(value >> (i * 8)));
    elem(b, tag, v);
}
void text(Bytes &b, std::uint32_t tag, const std::string &s) {
    elem(b, tag, Bytes(s.begin(), s.end()));
}
Bytes real(double v) {
    std::uint64_t u;
    std::memcpy(&u, &v, 8);
    Bytes b;
    for (int i = 7; i >= 0; --i)
        b.push_back(static_cast<unsigned char>(u >> (i * 8)));
    return b;
}
Bytes void_bytes(size_t total) {
    if (total < 2 || total > 128)
        throw std::runtime_error("Invalid reserved header size");
    Bytes b;
    id(b, 0xec);
    vint(b, total - 2);
    b.resize(total, 0);
    return b;
}
struct Element {
    std::uint32_t tag = 0;
    std::uint64_t size = 0, data = 0;
    bool unknown = false;
};
// 요소 헤더만 읽는다. payload와 부모 경계를 넘는지는 상위 순회자가 별도로 확인한다.
bool read_element(std::istream &in, Element &e) {
    const int first = in.get();
    if (first == EOF)
        return false;
    int n = 1;
    unsigned mask = 0x80;
    while (n <= 4 && !(static_cast<unsigned>(first) & mask)) {
        mask >>= 1;
        ++n;
    }
    if (n > 4)
        return false;
    e.tag = static_cast<std::uint32_t>(first);
    for (int i = 1; i < n; ++i) {
        const int v = in.get();
        if (v == EOF)
            return false;
        e.tag = (e.tag << 8) | static_cast<unsigned>(v);
    }
    const int lead = in.get();
    if (lead == EOF)
        return false;
    n = 1;
    mask = 0x80;
    while (n <= 8 && !(static_cast<unsigned>(lead) & mask)) {
        mask >>= 1;
        ++n;
    }
    if (n > 8)
        return false;
    e.size = static_cast<unsigned>(lead) & (mask - 1);
    for (int i = 1; i < n; ++i) {
        const int v = in.get();
        if (v == EOF)
            return false;
        e.size = (e.size << 8) | static_cast<unsigned>(v);
    }
    e.unknown = e.size == ((std::uint64_t{1} << (n * 7)) - 1);
    e.data = static_cast<std::uint64_t>(in.tellg());
    return true;
}
std::uint64_t unsigned_value(std::istream &in, const Element &element) {
    if (!element.size || element.size > 8)
        throw std::runtime_error("Invalid Matroska integer size");
    std::uint64_t value = 0;
    for (std::uint64_t n = 0; n < element.size; ++n) {
        const int byte = in.get();
        if (byte == EOF)
            throw std::runtime_error("Truncated Matroska integer");
        value = (value << 8) | static_cast<unsigned>(byte);
    }
    return value;
}
template <typename Visitor> void children(std::istream &in, std::uint64_t end, Visitor visitor) {
    while (static_cast<std::uint64_t>(in.tellg()) < end) {
        Element child;
        if (!read_element(in, child) || child.unknown || child.data > end || child.size > end - child.data)
            throw std::runtime_error("Invalid nested Matroska element");
        visitor(child);
        in.seekg(static_cast<std::streamoff>(child.data + child.size));
    }
}
} // namespace

MjpegMkvWriter::~MjpegMkvWriter() {
    try {
        close();
    } catch (...) {
    }
}
// JPEG 마커/크기/종료 형식을 확인하는 빠른 검사이다. 엔트로피 전체 디코딩 검증은 아니다.
cv::Size MjpegMkvWriter::jpeg_size(const cv::Mat &jpeg) {
    if (jpeg.empty() || jpeg.type() != CV_8UC1 || !jpeg.isContinuous() || jpeg.total() < 6 ||
        jpeg.total() > 128ULL * 1024 * 1024)
        throw std::runtime_error("Invalid JPEG packet buffer");
    const auto *p = jpeg.ptr<unsigned char>();
    const size_t n = jpeg.total();
    if (p[0] != 0xff || p[1] != 0xd8 || p[n - 2] != 0xff || p[n - 1] != 0xd9)
        throw std::runtime_error("Incomplete JPEG packet");
    size_t pos = 2;
    while (pos + 3 < n) {
        if (p[pos++] != 0xff)
            throw std::runtime_error("Malformed JPEG marker");
        while (pos < n && p[pos] == 0xff)
            ++pos;
        if (pos >= n)
            break;
        const unsigned marker = p[pos++];
        if (marker == 0xda || marker == 0xd9)
            break;
        if (marker == 1 || (marker >= 0xd0 && marker <= 0xd8))
            continue;
        if (pos + 2 > n)
            break;
        const size_t length = static_cast<size_t>(p[pos]) * 256 + p[pos + 1];
        if (length < 2 || length > n - pos)
            throw std::runtime_error("Truncated JPEG header");
        const bool sof =
            marker >= 0xc0 && marker <= 0xcf && marker != 0xc4 && marker != 0xc8 && marker != 0xcc;
        if (sof) {
            if (length < 8)
                break;
            const int height = p[pos + 3] * 256 + p[pos + 4], width = p[pos + 5] * 256 + p[pos + 6];
            if (width <= 0 || height <= 0)
                break;
            return {width, height};
        }
        pos += length;
    }
    throw std::runtime_error("JPEG dimensions unavailable");
}
void MjpegMkvWriter::put(const Bytes &bytes) {
    put(bytes.data(), bytes.size());
}
void MjpegMkvWriter::put(const unsigned char* bytes, std::size_t size) {
    if (sink_) sink_(bytes, size);
    else {
        output_.write(reinterpret_cast<const char *>(bytes), static_cast<std::streamsize>(size));
        if (!output_) throw std::runtime_error("Matroska write failed");
    }
    bytes_ += size;
}
// 마이크로초 단위 TimestampScale과 마지막 프레임의 명목 길이를 설정한다.
// 정상 종료 시 채울 Duration/SeekHead 공간을 미리 예약하고 원시 BGR은 음수 높이로 위아래 방향을 명시한다.
void MjpegMkvWriter::open(const std::filesystem::path &path, cv::Size size, double nominal_fps,
                          bool raw_bgr) {
    close();
    output_.clear();
    if (size.width <= 0 || size.height <= 0 || !std::isfinite(nominal_fps) || nominal_fps <= 0 || nominal_fps > 1000)
        throw std::runtime_error("Invalid Matroska video parameters");
    output_.open(path, std::ios::binary | std::ios::out | std::ios::trunc);
    if (!output_) throw std::runtime_error("Cannot open Matroska file: " + path.u8string());
    initialize(size, nominal_fps, raw_bgr);
}
void MjpegMkvWriter::open_stream(ByteSink sink, cv::Size size, double nominal_fps, bool raw_bgr) {
    close();
    if (!sink) throw std::runtime_error("Matroska stream sink is missing");
    sink_ = std::move(sink);
    try { initialize(size, nominal_fps, raw_bgr); }
    catch (...) { sink_ = {}; throw; }
}
void MjpegMkvWriter::initialize(cv::Size size, double nominal_fps, bool raw_bgr) {
    if (size.width <= 0 || size.height <= 0 || !std::isfinite(nominal_fps) || nominal_fps <= 0 ||
        nominal_fps > 1000)
        throw std::runtime_error("Invalid Matroska video parameters");
    size_ = size;
    raw_bgr_ = raw_bgr;
    bytes_ = 0;
    count_ = 0;
    last_pts_ = 0;
    cues_.clear();
    default_duration_us_ =
        std::max<std::int64_t>(1, static_cast<std::int64_t>(std::llround(1000000.0 / nominal_fps)));
    Bytes header, ebml;
    integer(ebml, 0x4286, 1);
    integer(ebml, 0x42f7, 1);
    integer(ebml, 0x42f2, 4);
    integer(ebml, 0x42f3, 8);
    text(ebml, 0x4282, "matroska");
    integer(ebml, 0x4287, 4);
    integer(ebml, 0x4285, 2);
    elem(header, 0x1a45dfa3, ebml);
    id(header, 0x18538067);
    header.insert(header.end(), {0x01, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff});
    put(header);
    segment_data_ = bytes_;
    seek_head_pos_ = bytes_;
    put(void_bytes(64));
    Bytes info;
    integer(info, 0x2ad7b1, 1000);
    text(info, 0x4d80, "PigRec timestamp mux v1");
    text(info, 0x5741, "PigRec");
    id(info, 0x4489);
    vint(info, 8);
    const auto offset = info.size();
    auto duration = real(0);
    info.insert(info.end(), duration.begin(), duration.end());
    Bytes wrapped;
    id(wrapped, 0x1549a966);
    vint(wrapped, info.size());
    duration_pos_ = bytes_ + wrapped.size() + offset;
    wrapped.insert(wrapped.end(), info.begin(), info.end());
    put(wrapped);
    Bytes track, video, tracks;
    integer(track, 0xd7, 1);
    integer(track, 0x73c5, 1);
    integer(track, 0x83, 1);
    integer(track, 0x9c, 0);
    text(track, 0x86, raw_bgr ? "V_MS/VFW/FOURCC" : "V_MJPEG");
    if (raw_bgr) {
        // BITMAPINFOHEADER, top-down tightly packed BGR24, BI_RGB.
        Bytes bitmap(40, 0);
        const auto le32 = [&](size_t offset, std::uint32_t value) {
            for (unsigned n = 0; n < 4; ++n)
                bitmap[offset + n] = static_cast<unsigned char>(value >> (n * 8));
        };
        le32(0, 40);
        le32(4, static_cast<std::uint32_t>(size.width));
        le32(8, static_cast<std::uint32_t>(-size.height));
        bitmap[12] = 1;
        bitmap[14] = 24;
        le32(20, static_cast<std::uint32_t>(static_cast<std::uint64_t>(size.width) * size.height * 3));
        elem(track, 0x63a2, bitmap);
    }
    integer(track, 0x23e383, static_cast<std::uint64_t>(default_duration_us_) * 1000);
    integer(video, 0xb0, static_cast<unsigned>(size.width));
    integer(video, 0xba, static_cast<unsigned>(size.height));
    elem(track, 0xe0, video);
    elem(tracks, 0xae, track);
    wrapped.clear();
    elem(wrapped, 0x1654ae6b, tracks);
    put(wrapped);
    flush();
}
void MjpegMkvWriter::write(const cv::Mat &jpeg, std::int64_t pts_us) {
    if (raw_bgr_)
        throw std::runtime_error("JPEG packet sent to raw BGR staging");
    if (jpeg_size(jpeg) != size_)
        throw std::runtime_error("JPEG dimensions changed while recording");
    write_payload(jpeg.data, jpeg.total(), pts_us);
}
// ROI처럼 행 간 패딩이 있는 Mat도 연속 버퍼로 모아 유효 BGR 픽셀만 저장한다.
void MjpegMkvWriter::write_bgr(const cv::Mat &bgr, std::int64_t pts_us) {
    if (!raw_bgr_ || bgr.type() != CV_8UC3 || bgr.size() != size_)
        throw std::runtime_error("Invalid raw BGR staging frame");
    const cv::Mat packed = bgr.isContinuous() ? bgr : bgr.clone();
    write_payload(packed.data, packed.total() * packed.elemSize(), pts_us);
}
// 수신 PTS를 그대로 넣고 완전한 Cluster를 flush한 뒤 내부 성공 프레임 수를 늘린다.
// 입력 시간 간격이 커도 중간 프레임을 복제하거나 고정 FPS 시간으로 치환하지 않는다.
void MjpegMkvWriter::write_payload(const unsigned char *data, std::size_t payload_size, std::int64_t pts_us) {
    if (!is_open())
        throw std::runtime_error("Matroska writer is not open");
    if (pts_us < 0 || (count_ && pts_us < last_pts_))
        throw std::runtime_error("Nonmonotonic Matroska timestamp");
    Bytes timestamp;
    integer(timestamp, 0xe7, static_cast<std::uint64_t>(pts_us));
    Bytes block;
    id(block, 0xa3);
    vint(block, payload_size + 4);
    block.insert(block.end(), {0x81, 0, 0, 0x80});
    Bytes header;
    id(header, 0x1f43b675);
    vint(header, timestamp.size() + block.size() + payload_size);
    header.insert(header.end(), timestamp.begin(), timestamp.end());
    header.insert(header.end(), block.begin(), block.end());
    const auto position = bytes_ - segment_data_;
    put(header);
    put(data, payload_size);
    // Flush the complete cluster before its corresponding log record is accepted.
    // This confirms stream/OS write completion, not power-loss durability.
    flush();
    if (!sink_ && (cues_.empty() || pts_us - cues_.back().pts >= 1000000))
        cues_.push_back({pts_us, position});
    last_pts_ = pts_us;
    ++count_;
}
void MjpegMkvWriter::flush() {
    if (output_.is_open()) {
        output_.flush();
        if (!output_)
            throw std::runtime_error("Matroska flush failed");
    }
}
// 정상 종료 때 Cues와 재생 길이를 완성한다. 마지막 프레임에는 명목 프레임 길이만 부여한다.
// 중간 쓰기/패치가 실패해도 스트림 닫기를 시도하여 다음 세션에서 이전 핸들이 남지 않게 한다.
void MjpegMkvWriter::close() {
    if (sink_) { sink_ = {}; return; }
    if (!output_.is_open())
        return;
    std::string error;
    try {
        Bytes cues;
        for (const auto &c : cues_) {
            Bytes point, positions;
            integer(point, 0xb3, static_cast<std::uint64_t>(c.pts));
            integer(positions, 0xf7, 1);
            integer(positions, 0xf1, c.position);
            elem(point, 0xb7, positions);
            elem(cues, 0xbb, point);
        }
        const auto cue_position = bytes_ - segment_data_;
        Bytes wrapped;
        elem(wrapped, 0x1c53bb6b, cues);
        put(wrapped);
        Bytes seek, entry, seekid;
        id(seekid, 0x1c53bb6b);
        elem(entry, 0x53ab, seekid);
        integer(entry, 0x53ac, cue_position);
        elem(seek, 0x4dbb, entry);
        wrapped.clear();
        elem(wrapped, 0x114d9b74, seek);
        const auto padding = void_bytes(64 - wrapped.size());
        wrapped.insert(wrapped.end(), padding.begin(), padding.end());
        output_.seekp(static_cast<std::streamoff>(seek_head_pos_));
        output_.write(reinterpret_cast<const char *>(wrapped.data()),
                      static_cast<std::streamsize>(wrapped.size()));
        const auto duration = real(static_cast<double>(duration_us()));
        output_.seekp(static_cast<std::streamoff>(duration_pos_));
        output_.write(reinterpret_cast<const char *>(duration.data()),
                      static_cast<std::streamsize>(duration.size()));
        flush();
    } catch (const std::exception &e) {
        error = e.what();
    }
    output_.close();
    if (!output_ && error.empty())
        error = "Matroska close failed";
    if (!error.empty())
        throw std::runtime_error(error);
}
// 원본을 수정하지 않고 완전한 패킷 접두 구간과 PTS를 읽는다. 취소는 패킷 순회 중 확인한다.
// JPEG는 선택적으로 축소 디코딩, 원시 BGR은 예상 바이트 수를 검사하며 H.264 복원 검증을 대신하지 않는다.
MjpegMkvWriter::Scan MjpegMkvWriter::inspect(const std::filesystem::path &path, bool verify_decode,
                                             const std::function<bool()> &cancelled) {
    Scan result;
    const auto check_cancelled = [&] {
        if (cancelled && cancelled()) {
            result.cancelled = true;
            throw std::runtime_error("Inspection cancelled");
        }
    };
    try {
        check_cancelled();
        std::ifstream in(path, std::ios::binary);
        const auto file_size = std::filesystem::file_size(path);
        Element e;
        if (!in || !read_element(in, e) || e.tag != 0x1a45dfa3 || e.size > file_size - e.data)
            throw std::runtime_error("Invalid EBML header");
        in.seekg(static_cast<std::streamoff>(e.data + e.size));
        if (!read_element(in, e) || e.tag != 0x18538067)
            throw std::runtime_error("Missing Matroska segment");
        bool native = false, track_verified = false, raw_bgr = false;
        cv::Size track_size;
        while (static_cast<std::uint64_t>(in.tellg()) < file_size) {
            check_cancelled();
            if (!read_element(in, e) || e.unknown || e.data > file_size || e.size > file_size - e.data)
                throw std::runtime_error("Incomplete Matroska element at end of file");
            const auto end = e.data + e.size;
            if (e.tag == 0x1549a966) {
                if (e.size > 1024 * 1024)
                    throw std::runtime_error("Invalid Matroska info size");
                std::uint64_t scale = 0;
                children(in, end, [&](const Element &child) {
                    if (child.tag == 0x2ad7b1)
                        scale = unsigned_value(in, child);
                    if (child.tag == 0x4d80 && child.size < 256) {
                        std::string mux(static_cast<size_t>(child.size), '\0');
                        in.read(mux.data(), static_cast<std::streamsize>(mux.size()));
                        native = mux == "PigRec timestamp mux v1";
                    }
                });
                result.native = native;
                if (native && scale != 1000)
                    throw std::runtime_error("Native Matroska timestamp scale changed");
            } else if (e.tag == 0x1654ae6b && native) {
                unsigned entries = 0;
                children(in, end, [&](const Element &entry) {
                    if (entry.tag != 0xae)
                        return;
                    ++entries;
                    std::uint64_t number = 0, type = 0, width = 0, height = 0;
                    std::string codec;
                    Bytes codec_private;
                    children(in, entry.data + entry.size, [&](const Element &child) {
                        if (child.tag == 0xd7)
                            number = unsigned_value(in, child);
                        if (child.tag == 0x83)
                            type = unsigned_value(in, child);
                        if (child.tag == 0x86 && child.size < 256) {
                            codec.resize(static_cast<size_t>(child.size));
                            in.read(codec.data(), static_cast<std::streamsize>(codec.size()));
                        }
                        if (child.tag == 0x63a2 && child.size <= 256) {
                            codec_private.resize(static_cast<size_t>(child.size));
                            in.read(reinterpret_cast<char *>(codec_private.data()),
                                    static_cast<std::streamsize>(codec_private.size()));
                        }
                        if (child.tag == 0xe0)
                            children(in, child.data + child.size, [&](const Element &video) {
                                if (video.tag == 0xb0)
                                    width = unsigned_value(in, video);
                                if (video.tag == 0xba)
                                    height = unsigned_value(in, video);
                            });
                    });
                    if (number != 1 || type != 1 || (codec != "V_MJPEG" && codec != "V_MS/VFW/FOURCC") ||
                        !width || !height || width > 65535 || height > 65535)
                        throw std::runtime_error("Invalid native MJPEG track");
                    track_size = {static_cast<int>(width), static_cast<int>(height)};
                    raw_bgr = codec == "V_MS/VFW/FOURCC";
                    if (raw_bgr) {
                        if (codec_private.size() != 40)
                            throw std::runtime_error("Invalid raw BGR codec header");
                        const auto le32 = [&](size_t at) {
                            std::uint32_t v = 0;
                            for (unsigned n = 0; n < 4; ++n)
                                v |= static_cast<std::uint32_t>(codec_private[at + n]) << (n * 8);
                            return v;
                        };
                        if (le32(0) != 40 || le32(4) != width ||
                            static_cast<std::int32_t>(le32(8)) != -track_size.height ||
                            codec_private[12] != 1 || codec_private[13] != 0 || codec_private[14] != 24 ||
                            codec_private[15] != 0 || le32(16) != 0)
                            throw std::runtime_error("Unsupported raw BGR bitmap layout");
                    }
                });
                if (entries != 1)
                    throw std::runtime_error("Expected exactly one native MJPEG track");
                track_verified = true;
            } else if (e.tag == 0x1f43b675) {
                if (!native)
                    throw std::runtime_error("Legacy/external Matroska requires decoder validation");
                if (!track_verified)
                    throw std::runtime_error("Native video track is missing");
                std::int64_t timestamp = -1;
                Element sub;
                while (static_cast<std::uint64_t>(in.tellg()) < end) {
                    if (!read_element(in, sub) || sub.unknown || sub.data > end || sub.size > end - sub.data)
                        throw std::runtime_error("Incomplete Matroska cluster");
                    if (sub.tag == 0xe7) {
                        if (sub.size == 0 || sub.size > 8)
                            throw std::runtime_error("Invalid cluster timestamp");
                        std::uint64_t v = 0;
                        for (std::uint64_t n = 0; n < sub.size; ++n)
                            v = (v << 8) | static_cast<unsigned char>(in.get());
                        if (v > static_cast<std::uint64_t>(INT64_MAX))
                            throw std::runtime_error("Timestamp overflow");
                        timestamp = static_cast<std::int64_t>(v);
                    } else if (sub.tag == 0xa3) {
                        check_cancelled();
                        if (timestamp < 0 || sub.size < 10 || sub.size > 128ULL * 1024 * 1024)
                            throw std::runtime_error("Invalid JPEG block");
                        unsigned char block[4]{};
                        in.read(reinterpret_cast<char *>(block), 4);
                        if (block[0] != 0x81 || block[1] || block[2] || block[3] != 0x80)
                            throw std::runtime_error("Unsupported block header");
                        cv::Mat jpeg(1, static_cast<int>(sub.size - 4), CV_8UC1);
                        in.read(reinterpret_cast<char *>(jpeg.data),
                                static_cast<std::streamsize>(jpeg.total()));
                        if (!in)
                            throw std::runtime_error("Truncated JPEG payload");
                        if (raw_bgr &&
                            jpeg.total() != static_cast<size_t>(track_size.width) * track_size.height * 3)
                            throw std::runtime_error("Raw BGR payload size differs from dimensions");
                        if (!raw_bgr && jpeg_size(jpeg) != track_size)
                            throw std::runtime_error("JPEG/Matroska dimensions differ");
                        if (verify_decode && !raw_bgr &&
                            cv::imdecode(jpeg, cv::IMREAD_REDUCED_COLOR_8).empty())
                            throw std::runtime_error("JPEG packet cannot be decoded");
                        if (!result.pts_us.empty() && timestamp < result.pts_us.back())
                            throw std::runtime_error("Nonmonotonic cluster timestamp");
                        result.pts_us.push_back(timestamp);
                    } else
                        in.seekg(static_cast<std::streamoff>(sub.data + sub.size));
                }
            } else
                in.seekg(static_cast<std::streamoff>(end));
            result.valid_prefix_bytes = end;
        }
        if (native && !track_verified)
            throw std::runtime_error("Native video track is missing");
        result.complete = true;
    } catch (const std::exception &e) {
        result.issue = e.what();
    }
    return result;
}
