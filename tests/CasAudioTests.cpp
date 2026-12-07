#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include "casAudio.h"

#include <memory>

namespace
{
// Stereo PCM with an odd-length metadata chunk before the format and data.
constexpr uint8_t wave[] = {
    'R', 'I', 'F', 'F', 54, 0, 0, 0, 'W', 'A', 'V', 'E',
    'J', 'U', 'N', 'K', 1, 0, 0, 0, 0x99, 0,
    'f', 'm', 't', ' ', 16, 0, 0, 0, 1, 0, 2, 0, 0x22, 0x56, 0, 0,
    0x88, 0x58, 1, 0, 4, 0, 16, 0,
    'd', 'a', 't', 'a', 8, 0, 0, 0, 0, 0x80, 0xff, 0x7f, 0xff, 0x7f, 0, 0x80
};

struct CloseFile
{
    void operator()(FILE *file) const { std::fclose(file); }
};
using TestFile = std::unique_ptr<FILE, CloseFile>;
TestFile open_wave()
{
    TestFile file(std::tmpfile());
    REQUIRE(file != nullptr);
    REQUIRE(std::fwrite(wave, 1, sizeof(wave), file.get()) == sizeof(wave));
    return file;
}
}

TEST_CASE("CAS companion WAV accounts for RIFF padding and uses the left track")
{
    auto file = open_wave();
    CASAudioTrack track;
    REQUIRE(cas_read_audio_track(file.get(), sizeof(wave), track).is_success());
    CHECK(track.rate == 22050);
    CHECK(track.frames == 2);
    CHECK(track.frame_bytes == 4);
    CHECK(track.duration_us() == 91);
    CHECK(track.frame_at(90) == 1);
    CHECK(track.frame_at(91) == 2);
    REQUIRE(std::fseek(file.get(), track.data_offset, SEEK_SET) == 0);
    uint8_t frames[8];
    REQUIRE(std::fread(frames, 1, sizeof(frames), file.get()) == sizeof(frames));
    CHECK(track.sample(frames) == -32768);
    CHECK(track.sample(frames + track.frame_bytes) == 32767);
}

TEST_CASE("CAS companion WAV refuses data outside RIFF or a partial PCM frame")
{
    auto file = open_wave();
    CASAudioTrack track;
    CHECK(cas_read_audio_track(file.get(), sizeof(wave) - 1, track).is_error());
    REQUIRE(std::fseek(file.get(), 50, SEEK_SET) == 0);
    REQUIRE(std::fputc(7, file.get()) == 7);
    CHECK(cas_read_audio_track(file.get(), sizeof(wave), track).is_error());
}
