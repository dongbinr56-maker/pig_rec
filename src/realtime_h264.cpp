// 비동기 쓰기 파이프로 자기 FFmpeg 프로세스에만 역압/취소를 적용한다.
// 새 MKV는 완성 Cluster, 기존 MP4는 완성 fragment를 센다. 마지막 미완성 조각/전원 장애까지 보장하지 않는다.
#include "realtime_h264.h"
#include "mjpeg_mkv.h"
#include <windows.h>
#include <psapi.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cwctype>
#include <fstream>
#include <limits>
#include <set>
#include <stdexcept>
#include <vector>

namespace {
namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;
using namespace std::chrono;
struct Handle {
    HANDLE value = nullptr;
    ~Handle() { reset(); }
    Handle() = default;
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
    bool valid() const { return value && value != INVALID_HANDLE_VALUE; }
    void reset(HANDLE replacement = nullptr) { if (valid()) CloseHandle(value); value = replacement; }
};
void require(bool valid, const std::string& message) { if (!valid) throw std::runtime_error(message); }
void wincheck(bool valid, const char* operation) {
    if (!valid) throw std::runtime_error(std::string(operation) + " (Windows error " + std::to_string(GetLastError()) + ")");
}
std::uint64_t add_size(std::uint64_t a, std::uint64_t b) {
    require(a <= (std::numeric_limits<std::uint64_t>::max)() - b, "Container size/count overflow"); return a + b;
}
std::uint32_t be32(const unsigned char* p) {
    return (std::uint32_t(p[0]) << 24) | (std::uint32_t(p[1]) << 16) | (std::uint32_t(p[2]) << 8) | p[3];
}
std::uint64_t be64(const unsigned char* p) { return (std::uint64_t(be32(p)) << 32) | be32(p + 4); }
constexpr std::uint32_t box_type(char a, char b, char c, char d) {
    return (std::uint32_t(a) << 24) | (std::uint32_t(b) << 16) | (std::uint32_t(c) << 8) | std::uint32_t(d);
}
std::uint64_t handle_length(HANDLE file) {
    LARGE_INTEGER size{}; wincheck(GetFileSizeEx(file, &size) != FALSE, "Read live recording handle length");
    require(size.QuadPart >= 0, "Invalid recording file length"); return static_cast<std::uint64_t>(size.QuadPart);
}
void read_at(HANDLE file, std::uint64_t offset, unsigned char* bytes, std::size_t count) {
    require(offset <= static_cast<std::uint64_t>((std::numeric_limits<LONGLONG>::max)()) && count <= 4 * 1024 * 1024,
            "Container metadata read limit exceeded");
    LARGE_INTEGER position{}; position.QuadPart = static_cast<LONGLONG>(offset);
    wincheck(SetFilePointerEx(file, position, nullptr, FILE_BEGIN) != FALSE, "Seek container metadata");
    DWORD read = 0; wincheck(ReadFile(file, bytes, static_cast<DWORD>(count), &read, nullptr) != FALSE, "Read container metadata");
    require(read == count, "Container metadata changed/truncated while reading");
}
struct Box { std::uint64_t offset = 0, size = 0, header = 0; std::uint32_t type = 0; };
bool file_box(HANDLE file, std::uint64_t offset, std::uint64_t length, Box& box) {
    require(offset <= length, "MP4 offset exceeds file length");
    if (length - offset < 8) return false;
    std::array<unsigned char, 16> bytes{}; read_at(file, offset, bytes.data(), 8);
    box = {offset, be32(bytes.data()), 8, be32(bytes.data() + 4)};
    if (box.size == 1) {
        if (length - offset < 16) return false;
        read_at(file, offset + 8, bytes.data() + 8, 8); box.size = be64(bytes.data() + 8); box.header = 16;
    }
    require(box.size >= box.header, "MP4 box has zero/invalid declared size");
    return box.size <= length - offset;
}
std::vector<Box> child_boxes(const std::vector<unsigned char>& bytes, std::size_t begin, std::size_t end) {
    std::vector<Box> boxes;
    while (begin < end) {
        require(end - begin >= 8, "Truncated MP4 child header");
        Box box{begin, be32(bytes.data() + begin), 8, be32(bytes.data() + begin + 4)};
        if (box.size == 1) {
            require(end - begin >= 16, "Truncated extended MP4 child header");
            box.size = be64(bytes.data() + begin + 8); box.header = 16;
        }
        require(box.size >= box.header && box.size <= end - begin, "MP4 child exceeds parent bounds");
        boxes.push_back(box); begin += static_cast<std::size_t>(box.size);
    }
    return boxes;
}
// 메타데이터만 작게 읽고 mdat payload는 seek로 건너뛴다. 완료된 fragment까지만 offset을 전진한다.
// 이 판독기는 우리가 생성하는 단일 영상 트랙/default_base_moof MP4 계약을 엄격히 검사한다.
struct FragmentScanner {
    std::uint64_t offset = 0, frames = 0, fragments = 0;
    std::uint32_t track = 0, default_size = 0, sequence = 0;
    bool ftyp = false, moov = false;
    static std::vector<unsigned char> metadata(HANDLE file, const Box& box) {
        require(box.size <= 4 * 1024 * 1024, "MP4 metadata box exceeds bounded reader limit");
        std::vector<unsigned char> bytes(static_cast<std::size_t>(box.size));
        read_at(file, box.offset, bytes.data(), bytes.size()); return bytes;
    }
    void movie(HANDLE file, const Box& box) {
        require(ftyp && !moov && fragments == 0, "Unexpected/duplicate MP4 moov");
        const auto bytes = metadata(file, box); unsigned tracks = 0, defaults = 0;
        for (const auto& child : child_boxes(bytes, static_cast<std::size_t>(box.header), bytes.size())) {
            if (child.type == box_type('t','r','a','k')) ++tracks;
            if (child.type != box_type('m','v','e','x')) continue;
            for (const auto& item : child_boxes(bytes, static_cast<std::size_t>(child.offset + child.header), static_cast<std::size_t>(child.offset + child.size))) {
                if (item.type != box_type('t','r','e','x')) continue;
                require(item.size == item.header + 24, "Invalid MP4 trex size");
                const auto* p = bytes.data() + item.offset + item.header;
                require(be32(p) == 0, "Unsupported MP4 trex version/flags");
                track = be32(p + 4); default_size = be32(p + 16); ++defaults;
            }
        }
        require(tracks == 1 && defaults == 1 && track != 0, "MP4 requires one declared fragmented video track"); moov = true;
    }
    struct Run { std::uint64_t offset = 0, bytes = 0, count = 0; };
    std::vector<Run> fragment(HANDLE file, const Box& box, std::uint32_t& next_sequence) const {
        const auto bytes = metadata(file, box); std::vector<Run> runs;
        bool mfhd = false; unsigned trafs = 0;
        for (const auto& child : child_boxes(bytes, static_cast<std::size_t>(box.header), bytes.size())) {
            const auto* p = bytes.data() + child.offset + child.header;
            if (child.type == box_type('m','f','h','d')) {
                require(!mfhd && child.size == child.header + 8 && be32(p) == 0, "Invalid MP4 mfhd");
                next_sequence = be32(p + 4); require(next_sequence > sequence, "MP4 fragment sequence did not increase"); mfhd = true;
            }
            if (child.type != box_type('t','r','a','f')) continue;
            require(++trafs == 1, "Multiple MP4 fragment tracks are unsupported");
            bool tfhd = false, tfdt = false; std::uint64_t base = box.offset, next_data = 0; std::uint32_t sample_size = default_size;
            for (const auto& item : child_boxes(bytes, static_cast<std::size_t>(child.offset + child.header), static_cast<std::size_t>(child.offset + child.size))) {
                p = bytes.data() + item.offset + item.header; const auto length = item.size - item.header;
                if (item.type == box_type('t','f','h','d')) {
                    require(!tfhd && runs.empty() && length >= 8, "Invalid MP4 tfhd ordering/length");
                    const auto flags = be32(p); require((flags & ~0x02003bU) == 0 && be32(p + 4) == track, "Unsupported MP4 tfhd flags/track");
                    std::size_t at = 8;
                    const auto skip = [&](std::size_t count) { require(count <= length - at, "Truncated MP4 tfhd"); at += count; };
                    if (flags & 1) { skip(8); base = be64(p + at - 8); }
                    else require((flags & 0x020000) != 0, "MP4 fragment lacks an explicit data base");
                    if (flags & 2) skip(4);
                    if (flags & 8) skip(4);
                    if (flags & 16) { skip(4); sample_size = be32(p + at - 4); }
                    if (flags & 32) skip(4);
                    require(at == length && base == box.offset, "MP4 tfhd base/length mismatch"); tfhd = true;
                } else if (item.type == box_type('t','f','d','t')) {
                    require(!tfdt && length >= 4 && (be32(p) == 0 || be32(p) == 0x01000000), "Invalid MP4 tfdt");
                    require(length == (p[0] == 1 ? 12 : 8), "Invalid MP4 tfdt size"); tfdt = true;
                } else if (item.type == box_type('t','r','u','n')) {
                    require(tfhd && length >= 8, "MP4 trun precedes tfhd or is truncated");
                    const auto version_flags = be32(p), flags = version_flags & 0xffffff;
                    require((version_flags >> 24) <= 1 && (flags & ~0x000f05U) == 0, "Unsupported MP4 trun flags");
                    const auto count = be32(p + 4); require(count > 0 && count <= 1000000, "Invalid MP4 sample count");
                    std::size_t at = 8;
                    const auto word = [&]() { require(at <= length && length - at >= 4, "Truncated MP4 trun"); const auto value = be32(p + at); at += 4; return value; };
                    if (flags & 1) { const auto displacement = word(); require(displacement <= INT_MAX, "Negative MP4 trun data offset"); next_data = add_size(base, displacement); }
                    else require(!runs.empty(), "First MP4 trun lacks data offset");
                    if (flags & 4) word();
                    Run run{next_data, 0, count};
                    for (std::uint32_t i = 0; i < count; ++i) {
                        if (flags & 0x100) word();
                        const auto size = (flags & 0x200) ? word() : sample_size;
                        require(size > 0, "Zero/unspecified MP4 sample size"); run.bytes = add_size(run.bytes, size);
                        if (flags & 0x400) word();
                        if (flags & 0x800) word();
                    }
                    require(at == length, "MP4 trun length/sample count mismatch"); next_data = add_size(run.offset, run.bytes); runs.push_back(run);
                }
            }
            require(tfhd && tfdt && !runs.empty(), "MP4 fragment metadata is incomplete");
        }
        require(mfhd && trafs == 1 && !runs.empty(), "MP4 moof has no valid samples"); return runs;
    }
    FragmentedMp4Inspection scan(HANDLE file, std::uint64_t length, bool final) {
        require(offset <= length, "MP4 file length regressed");
        while (offset < length) {
            Box box; if (!file_box(file, offset, length, box)) break;
            if (box.type == box_type('f','t','y','p')) {
                require(!ftyp && offset == 0 && box.size >= box.header + 8, "Invalid MP4 ftyp"); ftyp = true;
            } else if (box.type == box_type('m','o','o','v')) movie(file, box);
            else if (box.type == box_type('m','o','o','f')) {
                require(moov, "MP4 fragment precedes movie header");
                Box data; if (!file_box(file, add_size(offset, box.size), length, data)) break;
                require(data.type == box_type('m','d','a','t'), "MP4 moof is not followed by mdat");
                std::uint32_t next_sequence = 0; const auto runs = fragment(file, box, next_sequence);
                std::uint64_t cursor = add_size(data.offset, data.header), count = 0;
                for (const auto& run : runs) {
                    require(cursor <= add_size(data.offset, data.size) && run.offset == cursor &&
                        run.bytes <= add_size(data.offset, data.size) - cursor, "MP4 sample data lies outside its mdat");
                    cursor = add_size(cursor, run.bytes); count = add_size(count, run.count);
                }
                require(cursor == add_size(data.offset, data.size), "MP4 mdat size disagrees with fragment samples");
                frames = add_size(frames, count); ++fragments; sequence = next_sequence; offset = cursor; continue;
            } else {
                require(moov && (box.type == box_type('m','f','r','a') || box.type == box_type('f','r','e','e') ||
                    box.type == box_type('s','k','i','p') || box.type == box_type('s','i','d','x')), "Unexpected MP4 top-level box");
                // 알 수 없는 payload를 읽지 않는다. 허용 trailer도 실제 EOF 안의 완전한 박스만 통과한다.
            }
            offset = add_size(offset, box.size);
        }
        const bool complete = offset == length && moov && fragments > 0;
        if (final) require(complete, "MP4 incomplete/truncated box or missing complete media fragment");
        return {frames, fragments, length, offset, complete};
    }
};
// FFmpeg가 닫아 쓴 유한 길이 Cluster만 집계한다. 영상 payload는 읽거나 적재하지 않는다.
// Segment 크기는 녹화 중 unknown, 정상 마감 후 확정 크기로 바뀌므로 매번 헤더만 다시 읽는다.
struct MatroskaScanner {
    struct Element { std::uint64_t offset=0, data=0, end=0, size=0; std::uint32_t id=0; bool unknown=false; };
    std::uint64_t offset=0, segment_offset=0, segment_data=0, frames=0, clusters=0, track=0;
    std::int64_t last_timestamp=-1;
    bool ebml=false, segment=false, info=false, tracks=false;

    static bool element(HANDLE file, std::uint64_t at, std::uint64_t bound, Element& out) {
        require(at<=bound,"Matroska element offset exceeds its parent");
        if(at==bound)return false;
        unsigned char first=0;read_at(file,at,&first,1);require(first!=0,"Invalid Matroska element ID");
        unsigned id_length=1;while(id_length<=4&&!(first&(0x80U>>(id_length-1))))++id_length;
        require(id_length<=4,"Oversize Matroska element ID");
        if(bound-at<id_length+1)return false;
        std::array<unsigned char,12> header{};read_at(file,at,header.data(),id_length+1);
        std::uint32_t id=0;for(unsigned i=0;i<id_length;++i)id=(id<<8)|header[i];
        first=header[id_length];require(first!=0,"Invalid Matroska element size");
        unsigned size_length=1;while(size_length<=8&&!(first&(0x80U>>(size_length-1))))++size_length;
        require(size_length<=8,"Oversize Matroska element size");
        if(bound-at<id_length+size_length)return false;
        read_at(file,at+id_length,header.data(),size_length);
        std::uint64_t size=header[0]&(0xffU>>size_length);
        for(unsigned i=1;i<size_length;++i)size=(size<<8)|header[i];
        const bool unknown=size==((std::uint64_t{1}<<(7*size_length))-1);
        const auto data=add_size(at,id_length+size_length);
        out={at,data,unknown?bound:add_size(data,size),size,id,unknown};return true;
    }
    static Element child(HANDLE file,std::uint64_t at,std::uint64_t bound) {
        Element result;require(element(file,at,bound,result)&&!result.unknown&&result.end<=bound,"Truncated/unknown Matroska child");return result;
    }
    static std::uint64_t integer(HANDLE file,const Element& value) {
        require(value.size>=1&&value.size<=8,"Invalid Matroska integer length");
        std::array<unsigned char,8> bytes{};read_at(file,value.data,bytes.data(),static_cast<std::size_t>(value.size));
        std::uint64_t result=0;for(std::uint64_t i=0;i<value.size;++i)result=(result<<8)|bytes[static_cast<std::size_t>(i)];return result;
    }
    static std::string string(HANDLE file,const Element& value) {
        require(value.size>0&&value.size<=64,"Invalid Matroska identifier length");
        std::string result(static_cast<std::size_t>(value.size),'\0');
        read_at(file,value.data,reinterpret_cast<unsigned char*>(result.data()),result.size());return result;
    }
    static void bounded_metadata(const Element& value) {require(value.size<=4*1024*1024,"Matroska metadata exceeds bounded reader limit");}
    void header(HANDLE file,const Element& value) {
        bounded_metadata(value);bool doctype=false;
        for(auto at=value.data;at<value.end;){const auto item=child(file,at,value.end);at=item.end;
            if(item.id==0x4282){require(!doctype&&string(file,item)=="matroska","Expected Matroska document type");doctype=true;}
            else if(item.id==0x42f2)require(integer(file,item)<=4,"Unsupported Matroska ID width");
            else if(item.id==0x42f3)require(integer(file,item)<=8,"Unsupported Matroska size width");
        }
        require(doctype,"Matroska document type is missing");ebml=true;
    }
    void information(HANDLE file,const Element& value) {
        require(!info&&!clusters,"Duplicate/late Matroska Info");bounded_metadata(value);bool scale=false;
        for(auto at=value.data;at<value.end;){const auto item=child(file,at,value.end);at=item.end;
            if(item.id==0x2ad7b1){require(!scale&&integer(file,item)==1000000,"Expected Matroska 1ms timestamp scale");scale=true;}
        }
        require(scale,"Matroska timestamp scale is missing");info=true;
    }
    void track_list(HANDLE file,const Element& value) {
        require(!tracks&&!clusters,"Duplicate/late Matroska Tracks");bounded_metadata(value);unsigned entries=0;
        for(auto at=value.data;at<value.end;){const auto item=child(file,at,value.end);at=item.end;
            if(item.id==0xec||item.id==0xbf)continue;
            require(item.id==0xae&&++entries==1,"Matroska requires one video track");
            bool number_seen=false,type_seen=false,codec_seen=false,lacing_seen=false,private_seen=false,video_seen=false;
            for(auto pos=item.data;pos<item.end;){const auto field=child(file,pos,item.end);pos=field.end;
                if(field.id==0xd7){require(!number_seen,"Duplicate Matroska track number");track=integer(file,field);require(track>0,"Invalid Matroska track number");number_seen=true;}
                else if(field.id==0x83){require(!type_seen&&integer(file,field)==1,"Matroska track is not video");type_seen=true;}
                else if(field.id==0x86){require(!codec_seen&&string(file,field)=="V_MPEG4/ISO/AVC","Matroska track is not H264");codec_seen=true;}
                else if(field.id==0x9c){require(!lacing_seen&&integer(file,field)==0,"Laced Matroska track is unsupported");lacing_seen=true;}
                else if(field.id==0x63a2){require(!private_seen&&field.size>=7,"Missing/invalid H264 AVC configuration");unsigned char first=0;read_at(file,field.data,&first,1);require(first==1,"Expected H264 AVC configuration record");private_seen=true;}
                else if(field.id==0xe0){require(!video_seen,"Duplicate Matroska video description");video_seen=true;bool width=false,height=false;
                    for(auto p=field.data;p<field.end;){const auto dimension=child(file,p,field.end);p=dimension.end;
                        if(dimension.id==0xb0){require(!width&&integer(file,dimension)>0,"Invalid Matroska width");width=true;}
                        else if(dimension.id==0xba){require(!height&&integer(file,dimension)>0,"Invalid Matroska height");height=true;}}
                    require(width&&height,"Missing Matroska video dimensions");}
            }
            require(number_seen&&type_seen&&codec_seen&&lacing_seen&&private_seen&&video_seen,"Incomplete Matroska H264 track declaration");
        }
        require(entries==1,"Missing Matroska video track");tracks=true;
    }
    std::int64_t block(HANDLE file,const Element& value,std::uint64_t cluster_time,bool simple) const {
        require(value.size>=5,"Matroska block has no complete header/payload");
        std::array<unsigned char,11> bytes{};read_at(file,value.data,bytes.data(),1);require(bytes[0]!=0,"Invalid Matroska block track");
        unsigned n=1;while(n<=8&&!(bytes[0]&(0x80U>>(n-1))))++n;
        require(n<=8&&value.size>n+3,"Truncated Matroska block");read_at(file,value.data,bytes.data(),n+3);
        std::uint64_t number=bytes[0]&(0xffU>>n);for(unsigned i=1;i<n;++i)number=(number<<8)|bytes[i];
        require(number==track,"Matroska block belongs to an undeclared track");
        const unsigned flags=bytes[n+2];require((flags&~(simple?0x89U:0x08U))==0,"Laced/reserved Matroska block flags are unsupported");
        const int encoded=(int(bytes[n])<<8)|bytes[n+1];const int relative=encoded>=32768?encoded-65536:encoded;
        require(cluster_time<=static_cast<std::uint64_t>((std::numeric_limits<std::int64_t>::max)())-32767,"Matroska timestamp overflow");
        const auto stamp=static_cast<std::int64_t>(cluster_time)+relative;require(stamp>=0,"Negative Matroska timestamp");return stamp;
    }
    void cluster(HANDLE file,const Element& value) {
        require(info&&tracks,"Matroska cluster precedes track/timebase declarations");
        bool time_seen=false;std::uint64_t time=0,count=0;auto previous=last_timestamp;
        for(auto at=value.data;at<value.end;){const auto item=child(file,at,value.end);at=item.end;
            if(item.id==0xe7){require(!time_seen&&count==0,"Duplicate/late Matroska cluster timestamp");time=integer(file,item);time_seen=true;continue;}
            if(item.id==0xbf||item.id==0xec||item.id==0xa7||item.id==0xab)continue;
            require(time_seen,"Matroska block precedes cluster timestamp");std::int64_t stamp=-1;
            if(item.id==0xa3)stamp=block(file,item,time,true);
            else if(item.id==0xa0){bool seen=false;
                for(auto pos=item.data;pos<item.end;){const auto field=child(file,pos,item.end);pos=field.end;
                    if(field.id==0xa1){require(!seen,"Multiple blocks in one Matroska BlockGroup");stamp=block(file,field,time,false);seen=true;}
                    else require(field.id==0x9b||field.id==0xfb||field.id==0x75a1||field.id==0xbf||field.id==0xec,"Unsupported Matroska BlockGroup element");}
                require(seen,"Empty Matroska BlockGroup");
            }else throw std::runtime_error("Unexpected Matroska Cluster element");
            require(frames||count||stamp==0,"Matroska H264 timeline does not start at zero");
            require(stamp>previous,"Matroska H264 block timestamp did not increase");previous=stamp;count=add_size(count,1);
        }
        require(time_seen&&count>0,"Matroska Cluster has no video blocks");
        frames=add_size(frames,count);clusters=add_size(clusters,1);last_timestamp=previous;
    }
    DirectH264Inspection scan(HANDLE file,std::uint64_t length,bool final) {
        require(offset<=length,"Matroska file length regressed");
        while(!segment&&offset<length){Element value;if(!element(file,offset,length,value))break;
            if(!ebml){require(value.id==0x1a45dfa3&&!value.unknown,"Missing Matroska EBML header");if(value.end>length)break;header(file,value);offset=value.end;}
            else {require(value.id==0x18538067,"Missing Matroska Segment");segment_offset=offset;segment_data=value.data;offset=value.data;segment=true;}}
        bool known=false;std::uint64_t segment_end=length;
        if(segment){Element value;require(element(file,segment_offset,length,value)&&value.id==0x18538067&&value.data==segment_data,"Matroska Segment header changed");
            known=!value.unknown;segment_end=value.end;const auto limit=(std::min)(length,segment_end);
            require(offset<=limit,"Matroska Segment size regressed");
            while(offset<limit){Element item;if(!element(file,offset,limit,item))break;
                require(!item.unknown,"Unknown-length Matroska child is unsupported");if(item.end>limit)break;
                if(item.id==0x1549a966)information(file,item);
                else if(item.id==0x1654ae6b)track_list(file,item);
                else if(item.id==0x1f43b675)cluster(file,item);
                else require(item.id==0x114d9b74||item.id==0x1254c367||item.id==0x1c53bb6b||item.id==0xec||item.id==0xbf,"Unexpected Matroska Segment element");
                offset=item.end;}
        }
        const bool complete=segment&&known&&segment_end==length&&offset==length&&info&&tracks&&clusters>0;
        if(final)require(complete,"Matroska incomplete/truncated element or unfinalized Segment");
        return {frames,clusters,length,offset,complete};
    }
};
bool matroska_output(const fs::path& path) {
    auto extension=path.extension().wstring();std::transform(extension.begin(),extension.end(),extension.begin(),[](wchar_t c){return static_cast<wchar_t>(std::towlower(c));});
    require(extension==L".mkv"||extension==L".mp4","Direct H264 output must use .mkv or legacy .mp4");return extension==L".mkv";
}
std::wstring wide_ascii(const std::string& value) { return {value.begin(), value.end()}; }
// 명령 셸을 사용하지 않는다. 공백/따옴표/후행 역슬래시는 CRT argv 규칙으로 전달한다.
std::wstring quote(const std::wstring& value) {
    std::wstring out = L"\""; size_t slashes = 0;
    for (const auto c : value) {
        if (c == L'\\') { ++slashes; continue; }
        out.append(c == L'"' ? slashes * 2 + 1 : slashes, L'\\');
        out += c; slashes = 0;
    }
    out.append(slashes * 2, L'\\'); return out + L'"';
}
std::string tail(const fs::path& path) {
    std::ifstream file(path, std::ios::binary); if (!file) return {};
    file.seekg(0, std::ios::end); const auto size = file.tellg(); if (size <= 0) return {};
    const auto length = std::min<std::streamoff>(size, 4096);
    file.seekg(-length, std::ios::end); std::string text(static_cast<size_t>(length), '\0');
    file.read(text.data(), length); text.resize(static_cast<size_t>(file.gcount())); return text;
}
std::uint64_t number(const std::string& value) {
    std::uint64_t result = 0; const auto parsed = std::from_chars(value.data(), value.data() + value.size(), result);
    require(!value.empty() && parsed.ec == std::errc{} && parsed.ptr == value.data() + value.size(), "Invalid FFmpeg frame progress");
    return result;
}
void validate(const RealtimeH264Options& options) {
    require(options.size.width > 0 && options.size.height > 0 && options.size.width % 2 == 0 && options.size.height % 2 == 0,
            "Real-time H.264 requires positive even dimensions");
    require(std::isfinite(options.nominal_fps) && options.nominal_fps > 0 && options.nominal_fps <= 1000, "Invalid real-time nominal FPS");
    require(options.target_bitrate_mbps > 0 && options.target_bitrate_mbps <= 1000, "Real-time H.264 bitrate must be between 1 and 1000 Mbps");
    require(options.write_timeout_ms > 0 && options.write_timeout_ms <= 60000 && options.finish_timeout_ms > 0 && options.finish_timeout_ms <= 60000,
            "Invalid real-time encoder timeout");
    const std::set<std::string> software{"ultrafast", "superfast", "veryfast", "faster", "fast", "medium", "slow", "slower", "veryslow"};
    const std::set<std::string> qsv{"veryfast", "faster", "fast", "medium", "slow", "slower", "veryslow"};
    const std::set<std::string> nvenc{"p1", "p2", "p3", "p4", "p5", "p6", "p7"};
    const std::set<std::string> amf{"speed", "balanced", "quality"};
    require((options.encoder == "libx264" && software.count(options.preset)) ||
            (options.encoder == "h264_qsv" && qsv.count(options.preset)) ||
            (options.encoder == "h264_nvenc" && nvenc.count(options.preset)) ||
            (options.encoder == "h264_amf" && amf.count(options.preset)), "Unsupported real-time encoder/preset combination");
    require(!options.output_path.empty() && !options.diagnostic_log.empty(), "Output and diagnostic paths are required");
    (void)matroska_output(options.output_path);
    require(fs::absolute(options.output_path).lexically_normal() != fs::absolute(options.diagnostic_log).lexically_normal(),
            "Output and diagnostic paths must differ");
    require(fs::is_regular_file(options.ffmpeg_exe), "FFmpeg executable is missing");
    require(!fs::exists(options.output_path) && !fs::exists(options.diagnostic_log), "Real-time output/diagnostic file already exists");
}
std::vector<std::wstring> arguments(const RealtimeH264Options& options) {
    const auto bitrate = std::to_wstring(options.target_bitrate_mbps) + L"M";
    const auto buffer_size = std::to_wstring(options.target_bitrate_mbps * 2) + L"M";
    const auto gop = std::to_wstring(std::max(1, static_cast<int>(std::llround(options.nominal_fps))));
    // 명시한 입력 형식과 작은 probe로 프레임을 기다리는 시작 교착을 피한다. nobuffer는 첫 프레임 누락 위험 때문에 쓰지 않는다.
    std::vector<std::wstring> args{L"-hide_banner", L"-loglevel", L"warning", L"-nostdin", L"-n", L"-xerror",
        L"-stats_period", L"0.2", L"-progress", L"pipe:1", L"-nostats", L"-filter_threads", L"4", L"-filter_buffered_frames", L"4", L"-err_detect", L"explode",
        L"-f", L"matroska", L"-probesize", L"32", L"-analyzeduration", L"1", L"-fpsprobesize", L"0",
        L"-i", L"pipe:0", L"-map", L"0:v:0", L"-an", L"-sn", L"-dn", L"-thread_queue_size", L"2",
        L"-vf", L"scale=iw:ih:in_range=auto:out_range=tv:out_color_matrix=bt601",
        L"-c:v", wide_ascii(options.encoder), L"-profile:v", L"high", L"-bf", L"0", L"-g", gop,
        L"-force_key_frames", L"expr:if(isnan(prev_forced_t),1,gte(t,prev_forced_t+1))",
        L"-b:v", bitrate, L"-maxrate", bitrate, L"-bufsize", buffer_size};
    const auto append = [&](std::initializer_list<std::wstring> values) { args.insert(args.end(), values); };
    if (options.encoder == "libx264")
        append({L"-preset", wide_ascii(options.preset), L"-tune", L"zerolatency", L"-x264-params", L"scenecut=0:force-cfr=0", L"-pix_fmt", L"yuv420p"});
    else if (options.encoder == "h264_nvenc")
        append({L"-preset", wide_ascii(options.preset), L"-tune", L"ll", L"-rc", L"vbr", L"-rc-lookahead", L"0", L"-zerolatency", L"1", L"-delay", L"0", L"-pix_fmt", L"yuv420p"});
    else if (options.encoder == "h264_qsv")
        append({L"-preset", wide_ascii(options.preset), L"-async_depth", L"1", L"-look_ahead", L"0", L"-low_delay_brc", L"1", L"-pix_fmt", L"nv12"});
    else
        append({L"-usage", L"lowlatency", L"-quality", wide_ascii(options.preset), L"-rc", L"vbr_peak", L"-async_depth", L"4", L"-preanalysis", L"0", L"-frame_skipping", L"0", L"-enforce_hrd", L"1", L"-forced_idr", L"1", L"-pix_fmt", L"nv12"});
    // 일부 AMF 드라이버는 avctx의 matrix tag를 SPS에 쓰지 않는다. 실제 scale 변환과 같은 두 필드만 명시한다.
    // 카메라의 원색 좌표/전달함수는 추정하지 않으며 픽셀을 다시 변환하는 필터가 아니다.
    append({L"-fps_mode", L"passthrough", L"-enc_time_base", L"1:1000000",
        L"-color_range", L"tv", L"-colorspace", L"smpte170m", L"-bsf:v", L"h264_metadata=video_full_range_flag=0:matrix_coefficients=6"});
    if (matroska_output(options.output_path)) {
        // FFmpeg 9.1의 Matroska는 1ms time base이다. 인코더 입력은 µs를 유지하고 mux 단계에서 반올림한다.
        // 분할 기준은 1초/16MiB이며 한 대형 프레임 자체를 쪼개는 절대 메모리 상한은 아니다.
        append({L"-cluster_time_limit", L"1000", L"-cluster_size_limit", L"16777216", L"-flush_packets", L"1",
            L"-f", L"matroska", fs::absolute(options.output_path).wstring()});
    } else append({L"-video_track_timescale", L"1000000",
        // IDR의 실제 생성 여부와 별개로 muxer 메모리는 1초 또는 16MiB payload에서 조각을 닫는다.
        L"-movflags", L"+frag_keyframe+empty_moov+default_base_moof", L"-frag_duration", L"1000000", L"-frag_size", L"16777216", L"-flush_packets", L"1",
        L"-f", L"mp4", fs::absolute(options.output_path).wstring()});
    return args;
}
} // namespace

FragmentedMp4Inspection inspect_fragmented_mp4(const fs::path& path, bool final) {
    Handle file; file.value = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    wincheck(file.valid(), "Open MP4 structural inspection");
    FragmentScanner scanner; return scanner.scan(file.value, handle_length(file.value), final);
}
DirectH264Inspection inspect_direct_h264_file(const fs::path& path, bool final) {
    if(!matroska_output(path))return inspect_fragmented_mp4(path,final);
    Handle file;file.value=CreateFileW(path.c_str(),GENERIC_READ,FILE_SHARE_READ|FILE_SHARE_WRITE|FILE_SHARE_DELETE,
        nullptr,OPEN_EXISTING,FILE_ATTRIBUTE_NORMAL,nullptr);
    wincheck(file.valid(),"Open Matroska structural inspection");
    MatroskaScanner scanner;return scanner.scan(file.value,handle_length(file.value),final);
}
std::int64_t h264_mkv_pts_us(std::int64_t source_pts_us) {
    require(source_pts_us>=0,"Negative H264 timestamp");
    const auto milliseconds=source_pts_us/1000+(source_pts_us%1000>=500?1:0);
    require(milliseconds<=(std::numeric_limits<std::int64_t>::max)()/1000,"Rounded Matroska timestamp overflow");
    return milliseconds*1000;
}

struct RealtimeH264Writer::Impl {
    RealtimeH264Options options;
    MjpegMkvWriter mux;
    RealtimeH264Stats state;
    Handle process, thread, job, input, progress, diagnostic, write_event, output_observer;
    FragmentScanner output_scanner;
    MatroskaScanner matroska_scanner;
    bool matroska=false;
    bool active = false, closing = false, launched = false, exited = false;
    DWORD exit_code = STILL_ACTIVE;
    std::string failure, progress_line;
    Clock::time_point deadline{}, next_pulse{}, next_size{}, last_muxed_growth{}, last_input{};
    std::int64_t last_pts = 0, nominal_duration = 0;

    ~Impl() { terminate(); }
    void pulse() {
        if (options.pulse && Clock::now() >= next_pulse) { options.pulse(); next_pulse = Clock::now() + milliseconds(100); }
    }
    void output_size(bool force = false) {
        if (!force && Clock::now() < next_size) return;
        next_size = Clock::now() + milliseconds(100);
        if (process.valid()) {
            PROCESS_MEMORY_COUNTERS memory{}; memory.cb = sizeof(memory);
            if (K32GetProcessMemoryInfo(process.value, &memory, sizeof(memory))) {
                state.encoder_working_set_bytes = memory.WorkingSetSize;
                state.encoder_peak_working_set_bytes = memory.PeakWorkingSetSize;
            }
        }
        if (!output_observer.valid()) {
            output_observer.value = CreateFileW(options.output_path.c_str(), GENERIC_READ,
                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (!output_observer.valid()) {
                const auto code = GetLastError();
                if (code == ERROR_FILE_NOT_FOUND || code == ERROR_PATH_NOT_FOUND) return;
                wincheck(false, "Open live recording observer");
            }
        }
        // 디렉터리 엔트리의 cached size 대신 열린 파일 객체의 현재 EOF를 조회한다.
        const auto result = scan_output(false);
        state.output_bytes = result.bytes;
        if (result.muxed_frames > state.muxed_frames) last_muxed_growth = Clock::now();
        state.muxed_frames = result.muxed_frames; state.fragments = result.fragments;
    }
    DirectH264Inspection scan_output(bool final) {
        const auto length=handle_length(output_observer.value);
        return matroska?matroska_scanner.scan(output_observer.value,length,final):output_scanner.scan(output_observer.value,length,final);
    }
    void parse_progress(const char* bytes, size_t size) {
        for (size_t i = 0; i < size; ++i) {
            const char c = bytes[i];
            if (c == '\r') continue;
            if (c != '\n') { require(progress_line.size() < 4096, "Oversize FFmpeg progress line"); progress_line += c; continue; }
            if (progress_line.rfind("frame=", 0) == 0) {
                const auto frames = number(progress_line.substr(6));
                require(frames >= state.encoded_frames, "FFmpeg encoded frame count regressed");
                if (!state.encoded_frames && frames) last_muxed_growth = Clock::now();
                state.encoded_frames = frames;
            } else if (progress_line == "progress=end") state.progress_complete = true;
            progress_line.clear();
        }
    }
    void drain_progress() {
        if (!progress.valid()) return;
        std::array<char, 8192> bytes{};
        for (;;) {
            DWORD available = 0;
            if (!PeekNamedPipe(progress.value, nullptr, 0, nullptr, &available, nullptr)) {
                if (GetLastError() == ERROR_BROKEN_PIPE) break;
                wincheck(false, "Read real-time encoder progress availability");
            }
            if (!available) break;
            DWORD count = 0;
            wincheck(ReadFile(progress.value, bytes.data(), std::min<DWORD>(available, static_cast<DWORD>(bytes.size())), &count, nullptr) != FALSE,
                     "Read real-time encoder progress");
            parse_progress(bytes.data(), count);
        }
    }
    void poll() {
        drain_progress(); output_size(); pulse();
        // 인코더가 진행 보고만 하고 완성 Cluster/mdat를 쓰지 않는 경우를 EOF 이전에 제한한다.
        // 저 FPS/단발 촬영은 3개 이상 미저장 프레임과 3초 이상의 입력 PTS가 있어야 판정한다.
        if (!closing && state.encoded_frames >= state.muxed_frames + 3 && last_pts >= 3000000 &&
            last_muxed_growth != Clock::time_point{} && Clock::now() - last_input < seconds(2))
            require(Clock::now() - last_muxed_growth < seconds(5), matroska?"Real-time MKV has no complete on-disk cluster for 5 seconds":"Real-time MP4 has no complete on-disk fragment for 5 seconds");
        if (!process.valid()) return;
        const auto wait = WaitForSingleObject(process.value, 0); wincheck(wait != WAIT_FAILED, "Poll real-time encoder");
        if (wait == WAIT_OBJECT_0) {
            exited = true; wincheck(GetExitCodeProcess(process.value, &exit_code) != FALSE, "Read real-time encoder exit code");
            drain_progress(); output_size(true);
            require(closing, "Real-time encoder exited before input was closed (code " + std::to_string(exit_code) + ")");
        }
    }
    void terminate() noexcept {
        try { mux.close(); } catch (...) {}
        if (input.valid()) { CancelIoEx(input.value, nullptr); input.reset(); }
        if (launched && !exited && process.valid()) {
            if (job.valid()) TerminateJobObject(job.value, ERROR_CANCELLED);
            // Job 할당 실패 경로도 오직 이 객체가 방금 생성한 자식만 정리한다.
            TerminateProcess(process.value, ERROR_CANCELLED); WaitForSingleObject(process.value, 2000);
        }
        active = false;
        // 오류 처리/소멸자에서 불완전 영상을 재검사하며 예외를 전파하면 원래 실패를 잃는다.
        try { output_size(true); } catch (...) {}
        process.reset(); thread.reset(); job.reset(); progress.reset(); diagnostic.reset(); write_event.reset(); output_observer.reset();
    }
    void failed(const std::string& message) {
        if (failure.empty()) failure = message;
        terminate(); const auto details = tail(options.diagnostic_log);
        if (!details.empty()) failure += "\n" + details;
    }
    void resume_input() {
        // 긴 카메라 입력 공백은 출력 정체 시간에 포함하지 않는다. 재개된 인코더에 새 fragment를 닫을 여유를 준다.
        if (last_input != Clock::time_point{} && Clock::now() - last_input >= seconds(2)) last_muxed_growth = Clock::now();
    }
    // OVERLAPPED와 호출자 프레임은 완료/취소 확인 전까지 살아 있다. 덩어리는 최대 64KiB이다.
    void send(const unsigned char* bytes, size_t size) {
        while (size) {
            poll(); require(Clock::now() < deadline, "Real-time encoder input write timed out");
            const auto amount = static_cast<DWORD>(std::min<size_t>(65536, size));
            wincheck(ResetEvent(write_event.value) != FALSE, "Reset encoder write event");
            OVERLAPPED operation{}; operation.hEvent = write_event.value;
            DWORD count = 0;
            bool pending = false;
            try {
                const auto written = WriteFile(input.value, bytes, amount, &count, &operation);
                if (!written) {
                    wincheck(GetLastError() == ERROR_IO_PENDING, "Write real-time encoder input"); pending = true;
                    HANDLE waiting[]{write_event.value, process.value};
                    for (;;) {
                        const auto status = WaitForMultipleObjects(2, waiting, FALSE, 25);
                        wincheck(status != WAIT_FAILED, "Wait for encoder input write");
                        if (status == WAIT_OBJECT_0) break;
                        poll(); require(Clock::now() < deadline, "Real-time encoder input write timed out");
                    }
                    wincheck(GetOverlappedResult(input.value, &operation, &count, FALSE) != FALSE, "Complete encoder input write"); pending = false;
                }
                require(count > 0 && count <= amount, "Real-time encoder input write made no progress");
            } catch (...) {
                if (pending) { CancelIoEx(input.value, &operation); DWORD ignored = 0; GetOverlappedResult(input.value, &operation, &ignored, TRUE); }
                throw;
            }
            state.input_bytes += count; bytes += count; size -= count;
        }
    }
    void start(const RealtimeH264Options& value, bool raw_bgr) {
        options = value; validate(options);matroska=matroska_output(options.output_path);
        options.ffmpeg_exe = fs::absolute(options.ffmpeg_exe);
        options.output_path = fs::absolute(options.output_path);
        options.diagnostic_log = fs::absolute(options.diagnostic_log);
        SECURITY_ATTRIBUTES security{sizeof(security), nullptr, TRUE};
        static std::atomic<std::uint64_t> sequence{0};
        const auto name = L"\\\\.\\pipe\\PigRec-H264-" + std::to_wstring(GetCurrentProcessId()) + L"-" +
            std::to_wstring(Clock::now().time_since_epoch().count()) + L"-" + std::to_wstring(++sequence);
        input.value = CreateNamedPipeW(name.c_str(), PIPE_ACCESS_OUTBOUND | FILE_FLAG_OVERLAPPED | FILE_FLAG_FIRST_PIPE_INSTANCE,
            PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS, 1, 65536, 65536, 0, nullptr);
        wincheck(input.valid(), "Create real-time encoder input pipe");
        write_event.value = CreateEventW(nullptr, TRUE, FALSE, nullptr); wincheck(write_event.valid(), "Create encoder write event");
        Handle child_input, progress_write;
        child_input.value = CreateFileW(name.c_str(), GENERIC_READ, 0, &security, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        wincheck(child_input.valid(), "Connect real-time encoder input pipe");
        Handle connection_event; connection_event.value = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        wincheck(connection_event.valid(), "Create encoder pipe connection event");
        OVERLAPPED connection{}; connection.hEvent = connection_event.value;
        if (!ConnectNamedPipe(input.value, &connection)) wincheck(GetLastError() == ERROR_PIPE_CONNECTED, "Finish encoder pipe connection");
        wincheck(CreatePipe(&progress.value, &progress_write.value, &security, 65536) != FALSE, "Create real-time progress pipe");
        wincheck(SetHandleInformation(progress.value, HANDLE_FLAG_INHERIT, 0) != FALSE, "Protect real-time progress handle");
        diagnostic.value = CreateFileW(options.diagnostic_log.c_str(), GENERIC_WRITE, FILE_SHARE_READ, &security, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        wincheck(diagnostic.valid(), "Create real-time encoder diagnostic file");
        job.value = CreateJobObjectW(nullptr, nullptr); wincheck(job.valid(), "Create real-time encoder job");
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{}; limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        wincheck(SetInformationJobObject(job.value, JobObjectExtendedLimitInformation, &limits, sizeof(limits)) != FALSE, "Configure real-time encoder job");
        SIZE_T size = 0; InitializeProcThreadAttributeList(nullptr, 1, 0, &size);
        std::vector<unsigned char> storage(size);
        auto attributes = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(storage.data());
        wincheck(InitializeProcThreadAttributeList(attributes, 1, 0, &size) != FALSE, "Create real-time handle list");
        struct Cleanup { LPPROC_THREAD_ATTRIBUTE_LIST value; ~Cleanup() { DeleteProcThreadAttributeList(value); } } cleanup{attributes};
        HANDLE inherited[]{child_input.value, progress_write.value, diagnostic.value};
        wincheck(UpdateProcThreadAttribute(attributes, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherited, sizeof(inherited), nullptr, nullptr) != FALSE,
                 "Limit real-time encoder inherited handles");
        STARTUPINFOEXW start{}; start.StartupInfo.cb = sizeof(start);
        start.StartupInfo.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW; start.StartupInfo.wShowWindow = SW_HIDE;
        start.StartupInfo.hStdInput = child_input.value; start.StartupInfo.hStdOutput = progress_write.value; start.StartupInfo.hStdError = diagnostic.value;
        start.lpAttributeList = attributes;
        std::wstring command = quote(options.ffmpeg_exe.wstring());
        for (const auto& argument : arguments(options)) command += L" " + quote(argument);
        PROCESS_INFORMATION info{};
        wincheck(CreateProcessW(options.ffmpeg_exe.c_str(), command.data(), nullptr, nullptr, TRUE,
            CREATE_NO_WINDOW | CREATE_SUSPENDED | EXTENDED_STARTUPINFO_PRESENT, nullptr, options.ffmpeg_exe.parent_path().c_str(),
            &start.StartupInfo, &info) != FALSE, "Launch real-time encoder");
        process.value = info.hProcess; thread.value = info.hThread; launched = true;
        wincheck(AssignProcessToJobObject(job.value, process.value) != FALSE, "Own real-time encoder process");
        wincheck(ResumeThread(thread.value) != static_cast<DWORD>(-1), "Resume real-time encoder");
        child_input.reset(); progress_write.reset(); thread.reset();
        active = true; nominal_duration = std::max<std::int64_t>(1, static_cast<std::int64_t>(std::llround(1000000.0 / options.nominal_fps)));
        deadline = Clock::now() + milliseconds(options.write_timeout_ms);
        mux.open_stream([this](const unsigned char* bytes, size_t count) { send(bytes, count); }, options.size, options.nominal_fps, raw_bgr);
    }
};

RealtimeH264Writer::RealtimeH264Writer() : impl_(std::make_unique<Impl>()) {}
RealtimeH264Writer::~RealtimeH264Writer() = default;
void RealtimeH264Writer::open(const RealtimeH264Options& options, bool raw_bgr) {
    require(!is_open(), "Real-time encoder is already open");
    impl_ = std::make_unique<Impl>();
    try { impl_->start(options, raw_bgr); }
    catch (const std::exception& error) { impl_->failed(error.what()); throw std::runtime_error(impl_->failure); }
}
void RealtimeH264Writer::write(const cv::Mat& jpeg, std::int64_t pts_us) {
    require(is_open(), "Real-time encoder is not open");
    try {
        require((!impl_->state.submitted_frames && pts_us == 0) || (impl_->state.submitted_frames && pts_us > impl_->last_pts), "Real-time H.264 PTS must start at zero and strictly increase");
        if(impl_->matroska)require(!impl_->state.submitted_frames||h264_mkv_pts_us(pts_us)>h264_mkv_pts_us(impl_->last_pts),"Matroska timestamps collide after 1ms rounding");
        impl_->resume_input();
        impl_->deadline = Clock::now() + milliseconds(impl_->options.write_timeout_ms);
        impl_->mux.write(jpeg, pts_us); ++impl_->state.submitted_frames; impl_->last_pts = pts_us; impl_->last_input = Clock::now();
    } catch (const std::exception& error) { impl_->failed(error.what()); throw std::runtime_error(impl_->failure); }
}
void RealtimeH264Writer::write_bgr(const cv::Mat& bgr, std::int64_t pts_us) {
    require(is_open(), "Real-time encoder is not open");
    try {
        require((!impl_->state.submitted_frames && pts_us == 0) || (impl_->state.submitted_frames && pts_us > impl_->last_pts), "Real-time H.264 PTS must start at zero and strictly increase");
        if(impl_->matroska)require(!impl_->state.submitted_frames||h264_mkv_pts_us(pts_us)>h264_mkv_pts_us(impl_->last_pts),"Matroska timestamps collide after 1ms rounding");
        impl_->resume_input();
        impl_->deadline = Clock::now() + milliseconds(impl_->options.write_timeout_ms);
        impl_->mux.write_bgr(bgr, pts_us); ++impl_->state.submitted_frames; impl_->last_pts = pts_us; impl_->last_input = Clock::now();
    } catch (const std::exception& error) { impl_->failed(error.what()); throw std::runtime_error(impl_->failure); }
}
void RealtimeH264Writer::poll() {
    require(is_open(), "Real-time encoder is not open");
    try { impl_->poll(); } catch (const std::exception& error) { impl_->failed(error.what()); throw std::runtime_error(impl_->failure); }
}
void RealtimeH264Writer::close(const std::function<bool()>& cancel) {
    if (!is_open()) { require(impl_->failure.empty(), impl_->failure); return; }
    try {
        impl_->closing = true; impl_->mux.close(); impl_->input.reset();
        const auto until = Clock::now() + milliseconds(impl_->options.finish_timeout_ms);
        for (;;) {
            require(!(cancel && cancel()), "Real-time encoder finalization cancelled");
            impl_->poll(); if (impl_->exited) break;
            require(Clock::now() < until, "Real-time encoder finalization timed out");
            wincheck(WaitForSingleObject(impl_->process.value, 25) != WAIT_FAILED, "Wait for real-time encoder finalization");
        }
        require(impl_->exit_code == 0, "Real-time encoder failed with code " + std::to_string(impl_->exit_code));
        require(impl_->state.progress_complete && impl_->state.encoded_frames == impl_->state.submitted_frames,
                "Real-time encoder completion/frame count mismatch");
        require(impl_->state.submitted_frames > 0, "Real-time encoder produced no video");
        require(impl_->state.output_bytes > 0, "Real-time encoder produced no video");
        require(impl_->output_observer.valid(), "Real-time recording output handle is unavailable");
        const auto disk = impl_->scan_output(true);
        impl_->state.muxed_frames = disk.muxed_frames; impl_->state.fragments = disk.fragments; impl_->state.output_bytes = disk.bytes;
        require(disk.muxed_frames == impl_->state.submitted_frames, "Real-time container sample count mismatch");
        if(impl_->matroska)require(impl_->matroska_scanner.last_timestamp==h264_mkv_pts_us(impl_->last_pts)/1000,
            "Matroska final timestamp disagrees with submitted frame time");
        impl_->terminate();
    } catch (const std::exception& error) { impl_->failed(error.what()); throw std::runtime_error(impl_->failure); }
}
void RealtimeH264Writer::abort() noexcept {
    if (impl_->active && impl_->failure.empty()) impl_->failure = "Real-time encoder aborted";
    impl_->terminate();
}
bool RealtimeH264Writer::is_open() const noexcept { return impl_->active; }
RealtimeH264Stats RealtimeH264Writer::stats() const { return impl_->state; }
std::int64_t RealtimeH264Writer::duration_us() const noexcept { return impl_->state.submitted_frames ? impl_->last_pts + impl_->nominal_duration : 0; }
