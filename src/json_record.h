// 프로젝트 JSONL 한 줄을 엄격히 검사하는 소형 판독기이며 범용 JSON 편집기는 아니다.
// 중첩 값은 문법을 검사하고 최상위 필드만 보관한다. 필드별 업무 규칙은 호출자가 검사한다.
// 입력 문자열을 참조하므로 JsonRecord를 사용하는 동안 원본 문자열의 수명을 유지해야 한다.
// get은 스칼라 텍스트를, raw는 배열/객체를 포함한 원래 JSON 값 구간을 반환한다.

#pragma once
#include <cctype>
#include <charconv>
#include <cstdint>
#include <map>
#include <set>
#include <stdexcept>
#include <string>
namespace pigrec_json {
// JSON 문자열의 제어 문자와 따옴표를 이스케이프한다. std::quoted와 용도가 다르다.
inline std::string quoted(const std::string &value) {
    std::string s = "\"";
    const char *hex = "0123456789abcdef";
    for (unsigned char c : value) {
        if (c == '"' || c == '\\')
            s += '\\';
        if (c < 32) {
            s += "\\u00";
            s += hex[c >> 4];
            s += hex[c & 15];
        } else
            s += static_cast<char>(c);
    }
    return s + '"';
}
// Small strict JSON validator for our append-only records. Only top-level scalar
// fields are retained; nested camera metadata is validated without materializing it.
class JsonRecord {
    const std::string &text_;
    size_t pos_ = 0;
    void whitespace() {
        while (pos_ < text_.size() &&
               (text_[pos_] == ' ' || text_[pos_] == '\t' || text_[pos_] == '\r' || text_[pos_] == '\n'))
            ++pos_;
    }
    char take() {
        if (pos_ >= text_.size())
            throw std::runtime_error("truncated JSON");
        return text_[pos_++];
    }
    void expect(char c) {
        if (take() != c)
            throw std::runtime_error("invalid JSON delimiter");
    }
    unsigned hex4() {
        unsigned v = 0;
        for (int i = 0; i < 4; ++i) {
            char c = take();
            v <<= 4;
            if (c >= '0' && c <= '9')
                v += c - '0';
            else if (c >= 'a' && c <= 'f')
                v += c - 'a' + 10;
            else if (c >= 'A' && c <= 'F')
                v += c - 'A' + 10;
            else
                throw std::runtime_error("invalid JSON escape");
        }
        return v;
    }
    std::string string() {
        expect('"');
        std::string out;
        while (true) {
            unsigned char c = static_cast<unsigned char>(take());
            if (c == '"')
                return out;
            if (c < 32)
                throw std::runtime_error("JSON control character");
            if (c != '\\') {
                out += static_cast<char>(c);
                continue;
            }
            char esc = take();
            switch (esc) {
            case '"':
            case '\\':
            case '/':
                out += esc;
                break;
            case 'b':
                out += '\b';
                break;
            case 'f':
                out += '\f';
                break;
            case 'n':
                out += '\n';
                break;
            case 'r':
                out += '\r';
                break;
            case 't':
                out += '\t';
                break;
            case 'u': {
                unsigned u = hex4();
                if (u >= 0xd800 && u <= 0xdbff) {
                    expect('\\');
                    expect('u');
                    unsigned low = hex4();
                    if (low < 0xdc00 || low > 0xdfff)
                        throw std::runtime_error("JSON surrogate mismatch");
                    u = 0x10000 + ((u - 0xd800) << 10) + (low - 0xdc00);
                } else if (u >= 0xdc00 && u <= 0xdfff)
                    throw std::runtime_error("JSON isolated surrogate");
                if (u < 128)
                    out += static_cast<char>(u);
                else if (u < 2048) {
                    out += static_cast<char>(0xc0 | (u >> 6));
                    out += static_cast<char>(0x80 | (u & 63));
                } else if (u < 65536) {
                    out += static_cast<char>(0xe0 | (u >> 12));
                    out += static_cast<char>(0x80 | ((u >> 6) & 63));
                    out += static_cast<char>(0x80 | (u & 63));
                } else {
                    out += static_cast<char>(0xf0 | (u >> 18));
                    out += static_cast<char>(0x80 | ((u >> 12) & 63));
                    out += static_cast<char>(0x80 | ((u >> 6) & 63));
                    out += static_cast<char>(0x80 | (u & 63));
                }
                break;
            }
            default:
                throw std::runtime_error("invalid JSON escape");
            }
        }
    }
    // 값 전체를 소비하면서 문법과 재귀 깊이를 검사한다. 숫자/배열 일부만 읽고 성공하지 않는다.
    std::string value(int depth) {
        if (depth > 64)
            throw std::runtime_error("JSON too deeply nested");
        whitespace();
        if (pos_ == text_.size())
            throw std::runtime_error("missing JSON value");
        const char c = text_[pos_];
        if (c == '"')
            return string();
        if (c == '{') {
            object(depth + 1, false);
            return {};
        }
        if (c == '[') {
            ++pos_;
            whitespace();
            if (pos_ < text_.size() && text_[pos_] == ']') {
                ++pos_;
                return {};
            }
            while (true) {
                value(depth + 1);
                whitespace();
                char end = take();
                if (end == ']')
                    break;
                if (end != ',')
                    throw std::runtime_error("invalid JSON array");
            }
            return {};
        }
        const auto begin = pos_;
        if (c == 't' || c == 'f' || c == 'n') {
            const std::string literal = c == 't' ? "true" : c == 'f' ? "false" : "null";
            for (char v : literal)
                expect(v);
            return literal;
        }
        if (c == '-')
            ++pos_;
        if (pos_ >= text_.size())
            throw std::runtime_error("invalid JSON number");
        if (text_[pos_] == '0')
            ++pos_;
        else {
            if (text_[pos_] < '1' || text_[pos_] > '9')
                throw std::runtime_error("invalid JSON number");
            while (pos_ < text_.size() && std::isdigit(static_cast<unsigned char>(text_[pos_])))
                ++pos_;
        }
        if (pos_ < text_.size() && text_[pos_] == '.') {
            ++pos_;
            auto first = pos_;
            while (pos_ < text_.size() && std::isdigit(static_cast<unsigned char>(text_[pos_])))
                ++pos_;
            if (first == pos_)
                throw std::runtime_error("invalid JSON fraction");
        }
        if (pos_ < text_.size() && (text_[pos_] == 'e' || text_[pos_] == 'E')) {
            ++pos_;
            if (pos_ < text_.size() && (text_[pos_] == '+' || text_[pos_] == '-'))
                ++pos_;
            auto first = pos_;
            while (pos_ < text_.size() && std::isdigit(static_cast<unsigned char>(text_[pos_])))
                ++pos_;
            if (first == pos_)
                throw std::runtime_error("invalid JSON exponent");
        }
        return text_.substr(begin, pos_ - begin);
    }
    // 같은 객체의 중복 키는 거부한다. 최상위 raw_fields에는 재직렬화하지 않은 값 구간을 남긴다.
    void object(int depth, bool collect) {
        expect('{');
        whitespace();
        std::set<std::string> keys;
        if (pos_ < text_.size() && text_[pos_] == '}') {
            ++pos_;
            return;
        }
        while (true) {
            whitespace();
            auto key = string();
            if (!keys.insert(key).second)
                throw std::runtime_error("duplicate JSON key");
            whitespace();
            expect(':');
            const auto value_begin = pos_;
            auto data = value(depth + 1);
            if (collect) {
                raw_fields.emplace(key, text_.substr(value_begin, pos_ - value_begin));
                fields.emplace(std::move(key), std::move(data));
            }
            whitespace();
            char end = take();
            if (end == '}')
                break;
            if (end != ',')
                throw std::runtime_error("invalid JSON object");
        }
    }

  public:
    std::map<std::string, std::string> fields;
    std::map<std::string, std::string> raw_fields;
    explicit JsonRecord(const std::string &text) : text_(text) {
        if (text.size() > 1024 * 1024)
            throw std::runtime_error("oversize JSON record");
        whitespace();
        object(0, true);
        whitespace();
        if (pos_ != text_.size())
            throw std::runtime_error("trailing JSON data");
    }
    std::string get(const std::string &key) const {
        auto it = fields.find(key);
        return it == fields.end() ? std::string{} : it->second;
    }
    std::string raw(const std::string &key) const {
        const auto it = raw_fields.find(key);
        return it == raw_fields.end() ? std::string{} : it->second;
    }
    // 정수 변환은 문자열 전체와 범위를 검사한다. 접두 숫자만 맞는 잘못된 값을 허용하지 않는다.
    std::int64_t integer(const std::string &key) const {
        const auto text = get(key);
        std::int64_t v = 0;
        auto result = std::from_chars(text.data(), text.data() + text.size(), v);
        if (result.ec != std::errc{} || result.ptr != text.data() + text.size())
            throw std::runtime_error("invalid/missing integer " + key);
        return v;
    }
};

} // namespace pigrec_json
