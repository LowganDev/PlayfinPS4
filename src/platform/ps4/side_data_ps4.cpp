// The turn a video file asks for its pictures (a phone held upright), told to mpv on the PS4.
//
// mpv 0.36 asks FFmpeg for it with av_stream_get_side_data, which reads AVStream.side_data. FFmpeg 7's demuxers write it
// in codecpar->coded_side_data; the older place is only filled by avformat_find_stream_info, which mpv does not call for
// an MP4 (it would read megabytes before the first picture). The file seemed to ask for nothing, so the player had
// nothing to turn, and the video showed lying down. The executable is linked with --wrap=av_stream_get_side_data (mpv is
// its only caller): the turn is looked for in the new place too. Any other question keeps FFmpeg's answer.
extern "C" {
#include <libavcodec/packet.h>
#include <libavformat/avformat.h>
}

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace {

// A matrix that mirrors the picture without a quarter turn. mpv reads only degrees out of a matrix: a left-right mirror
// would pass for a turn of 180 and show upside down. Nothing is said of it: the picture shows as it is stored. With a
// quarter turn (a front camera held upright) the degrees are right: the right way up, only left and right swapped.
bool mirrorsOnly(const std::uint8_t* data) {
    std::int32_t m[9];
    std::memcpy(m, data, sizeof(m));
    return m[1] == 0 && m[3] == 0 && std::int64_t{m[0]} * m[4] < 0;
}

}  // namespace

extern "C" std::uint8_t* __real_av_stream_get_side_data(const AVStream* stream, AVPacketSideDataType type,
                                                        std::size_t* size);

extern "C" std::uint8_t* __wrap_av_stream_get_side_data(const AVStream* stream, AVPacketSideDataType type,
                                                        std::size_t* size) {
    std::uint8_t* answer = __real_av_stream_get_side_data(stream, type, size);
    if (type != AV_PKT_DATA_DISPLAYMATRIX) {
        return answer;
    }
    if (answer == nullptr) {
        const AVPacketSideData* const turn = av_packet_side_data_get(stream->codecpar->coded_side_data,
                                                                     stream->codecpar->nb_coded_side_data, type);
        if (turn == nullptr) {
            return nullptr;
        }
        answer = turn->data;
        if (size != nullptr) {
            *size = turn->size;
        }
    }
    if (mirrorsOnly(answer)) {
        if (size != nullptr) {
            *size = 0;
        }
        return nullptr;
    }
    return answer;
}
