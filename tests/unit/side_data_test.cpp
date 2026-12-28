// How the console's mpv learns that a file's pictures are to be turned (platform/ps4/side_data_ps4.cpp).
#include <doctest/doctest.h>

extern "C" {
#include <libavcodec/packet.h>
#include <libavformat/avformat.h>
#include <libavutil/display.h>
}

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <string>

extern "C" std::uint8_t* __wrap_av_stream_get_side_data(const AVStream* stream, AVPacketSideDataType type,
                                                        std::size_t* size);

namespace {
std::uint8_t* gReal = nullptr;  // what FFmpeg's own function answers
std::size_t gRealSize = 0;
}

// the linker gives FFmpeg's under this name on the PS4
extern "C" std::uint8_t* __real_av_stream_get_side_data(const AVStream*, AVPacketSideDataType, std::size_t* size) {
    if (size != nullptr) {
        *size = gReal != nullptr ? gRealSize : 0;
    }
    return gReal;
}

namespace {

// a file as mpv opens an MP4: without avformat_find_stream_info
struct Opened {
    AVFormatContext* format = nullptr;
    explicit Opened(const char* name) {
        const std::string path = std::string(PLAYFIN_TEST_FIXTURES) + "/media/" + name;
        avformat_open_input(&format, path.c_str(), nullptr, nullptr);
    }
    ~Opened() { avformat_close_input(&format); }
    Opened(const Opened&) = delete;
    Opened& operator=(const Opened&) = delete;
};

}  // namespace

TEST_CASE("the turn a file asks for is found where FFmpeg keeps it, though its function for mpv answers nothing") {
    const Opened file("turned90.mp4");
    REQUIRE(file.format != nullptr);
    REQUIRE(file.format->nb_streams == 1);
    const AVStream* stream = file.format->streams[0];
    gReal = nullptr;
    std::size_t size = 0;
    const std::uint8_t* matrix = __wrap_av_stream_get_side_data(stream, AV_PKT_DATA_DISPLAYMATRIX, &size);
    REQUIRE(matrix != nullptr);
    CHECK(size == 9 * sizeof(std::int32_t));
    CHECK(av_display_rotation_get(reinterpret_cast<const std::int32_t*>(matrix)) == doctest::Approx(-90));
    CHECK(__wrap_av_stream_get_side_data(stream, AV_PKT_DATA_DISPLAYMATRIX, nullptr) == matrix);  // mpv's own call
    CHECK(__wrap_av_stream_get_side_data(stream, AV_PKT_DATA_DOVI_CONF, nullptr) == nullptr);
}

TEST_CASE("a file with no turn has none, and an answer of FFmpeg's function is kept") {
    const Opened file("clip.mp4");
    REQUIRE(file.format != nullptr);
    const AVStream* stream = file.format->streams[0];
    gReal = nullptr;
    std::size_t size = 7;
    CHECK(__wrap_av_stream_get_side_data(stream, AV_PKT_DATA_DISPLAYMATRIX, &size) == nullptr);
    std::int32_t answer[9];
    av_display_rotation_set(answer, -90);
    gReal = reinterpret_cast<std::uint8_t*>(answer);
    gRealSize = sizeof(answer);
    CHECK(__wrap_av_stream_get_side_data(stream, AV_PKT_DATA_DISPLAYMATRIX, &size) == gReal);
    CHECK(size == sizeof(answer));
    CHECK(__wrap_av_stream_get_side_data(stream, AV_PKT_DATA_DOVI_CONF, &size) == gReal);  // not looked into
    gReal = nullptr;
}

TEST_CASE("a file that asks for a mirror alone is not said to be turned; a turn is, mirrored too when a quarter") {
    AVFormatContext* format = avformat_alloc_context();
    REQUIRE(format != nullptr);
    AVStream* stream = avformat_new_stream(format, nullptr);
    REQUIRE(stream != nullptr);
    AVCodecParameters* parameters = stream->codecpar;
    AVPacketSideData* data = av_packet_side_data_new(&parameters->coded_side_data, &parameters->nb_coded_side_data,
                                                     AV_PKT_DATA_DISPLAYMATRIX, 9 * sizeof(std::int32_t), 0);
    REQUIRE(data != nullptr);
    auto* matrix = reinterpret_cast<std::int32_t*>(data->data);
    gReal = nullptr;
    const auto degrees = [&]() -> double {  // clockwise, as mpv reads them; -1: nothing said
        const std::uint8_t* said = __wrap_av_stream_get_side_data(stream, AV_PKT_DATA_DISPLAYMATRIX, nullptr);
        return said == nullptr ? -1 : -av_display_rotation_get(reinterpret_cast<const std::int32_t*>(said));
    };
    for (const int turn : {90, 180, 270}) {
        CAPTURE(turn);
        av_display_rotation_set(matrix, turn);
        const auto isTurn = [&] {
            const double said = degrees();
            return static_cast<int>(std::lround(said < -1 ? said + 360 : said)) == turn;
        };
        CHECK(isTurn());
        // a front camera held upright: turned by those degrees, the picture is the right way up, left and right swapped
        av_display_matrix_flip(matrix, 1, 0);
        CHECK((turn == 180 ? degrees() == -1 : isTurn()));
        // the same where FFmpeg's own function answers
        gReal = data->data;
        gRealSize = data->size;
        CHECK((turn == 180 ? degrees() == -1 : isTurn()));
        gReal = nullptr;
    }
    av_display_rotation_set(matrix, 0);
    av_display_matrix_flip(matrix, 1, 0);  // left and right alone: mpv would read 180 degrees
    CHECK(degrees() == -1);
    av_display_rotation_set(matrix, 0);
    av_display_matrix_flip(matrix, 0, 1);
    CHECK(degrees() == -1);
    av_display_rotation_set(matrix, 0);
    av_display_matrix_flip(matrix, 1, 1);  // both: a plain turn of 180 degrees
    CHECK(degrees() == doctest::Approx(180));
    avformat_free_context(format);
}
