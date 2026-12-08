#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include "casAudio.h"
#include "wavTape.h"

#include <array>
#include <cmath>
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
    CHECK(track.sample(frames, 1) == 32767);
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

namespace
{
constexpr uint32_t tape_rate = 48000;
constexpr uint32_t frames_per_bit = tape_rate / 600;
using TestRecord = std::array<uint8_t, 132>;

TestRecord test_record(uint8_t kind)
{
    TestRecord record{};
    record[0] = record[1] = 0x55;
    record[2] = kind;
    for (unsigned i = 3; i < record.size() - 1; ++i)
        record[i] = i * 31;
    unsigned checksum = 0;
    for (uint8_t byte : record)
    {
        checksum += byte;
        checksum = (checksum & 0xff) + (checksum >> 8);
    }
    record.back() = checksum;
    return record;
}

class StereoTape
{
public:
    TestFile file{std::tmpfile()};
    CASAudioTrack track{tape_rate, 0, 0, 4, 16};

    void mark(unsigned bits)
    {
        for (unsigned i = 0; i < bits; ++i)
            tone(5327);
    }

    void record(const TestRecord &record)
    {
        for (uint8_t byte : record)
        {
            tone(3995);
            for (unsigned bit = 0; bit < 8; ++bit)
                tone((byte & (1U << bit)) ? 5327 : 3995);
            tone(5327);
        }
    }

private:
    void tone(unsigned frequency)
    {
        u16le_t samples[frames_per_bit][2]{};
        for (auto &sample : samples)
        {
            sample[0] = 10123;
            sample[1] = static_cast<uint16_t>(static_cast<int16_t>(std::sin(_phase) * 10000));
            _phase += 6.283185307179586 * frequency / tape_rate;
        }
        REQUIRE(std::fwrite(samples, 1, sizeof(samples), file.get()) == sizeof(samples));
        track.frames += frames_per_bit;
    }

    double _phase = 0;
};

success_is_true read_next(void *)
{
    RETURN_SUCCESS_AS_TRUE();
}
}

TEST_CASE("Stereo WAV recovers standard Atari records from the right track")
{
    StereoTape tape;
    REQUIRE(tape.file != nullptr);
    const auto full = test_record(0xfc);
    const auto end = test_record(0xfe);
    tape.mark(120);
    tape.record(full);
    tape.mark(180);
    tape.record(end);
    tape.mark(12);

    TestFile cas(std::tmpfile());
    REQUIRE(cas != nullptr);
    REQUIRE(wav_build_cas(tape.file.get(), tape.track, cas.get(), read_next, nullptr).is_success());
    REQUIRE(std::fseek(cas.get(), 0, SEEK_SET) == 0);
    struct Header
    {
        char kind[4];
        u16le_t length;
        u16le_t value;
    } chunk{};
    REQUIRE(std::fread(&chunk, sizeof(chunk), 1, cas.get()) == 1);
    CHECK(std::string_view(chunk.kind, 4) == "FUJI");
    for (const auto &expected : {full, end})
    {
        REQUIRE(std::fread(&chunk, sizeof(chunk), 1, cas.get()) == 1);
        if (std::string_view(chunk.kind, 4) == "baud")
        {
            CHECK(chunk.value >= 599);
            CHECK(chunk.value <= 601);
            REQUIRE(std::fread(&chunk, sizeof(chunk), 1, cas.get()) == 1);
        }
        REQUIRE(std::string_view(chunk.kind, 4) == "data");
        REQUIRE(chunk.length == expected.size());
        const int expected_gap = expected[2] == 0xfc ? 200 : 300;
        CHECK(std::abs(static_cast<int>(chunk.value) - expected_gap) <= 2);
        TestRecord result{};
        REQUIRE(std::fread(result.data(), 1, result.size(), cas.get()) == result.size());
        CHECK(result == expected);
    }
    CHECK(std::fgetc(cas.get()) == EOF);
}

TEST_CASE("Stereo WAV rejects records with a bad checksum")
{
    StereoTape tape;
    REQUIRE(tape.file != nullptr);
    auto record = test_record(0xfc);
    ++record.back();
    tape.mark(120);
    tape.record(record);
    tape.mark(12);
    TestFile cas(std::tmpfile());
    REQUIRE(cas != nullptr);
    CHECK(wav_build_cas(tape.file.get(), tape.track, cas.get(), read_next, nullptr).is_error());
}

TEST_CASE("Stereo WAV exposes the first CAS block before the rest of the tape is read")
{
    StereoTape tape;
    REQUIRE(tape.file != nullptr);
    const auto first = test_record(0xfc);
    const auto second = test_record(0xfe);
    tape.mark(120);
    tape.record(first);
    tape.mark(600);
    const long second_record_pos = std::ftell(tape.file.get());
    tape.record(second);
    tape.mark(12);

    TestFile cas(std::tmpfile());
    REQUIRE(cas != nullptr);
    WAVCasWriter writer(cas.get());
    REQUIRE(writer.start().is_success());
    struct Capture
    {
        FILE *source;
        FILE *output;
        WAVCasWriter &writer;
        const TestRecord &first;
        const TestRecord &second;
        long second_record_pos;
        long end;
        unsigned records = 0;
    } capture{tape.file.get(), cas.get(), writer, first, second, second_record_pos,
              std::ftell(cas.get())};

    REQUIRE(wav_decode_tape(tape.file.get(), tape.track, {&capture,
        [](void *context, const WAVTapeRecord &record) -> success_is_true {
            auto &state = *static_cast<Capture *>(context);
            const auto &expected = state.records == 0 ? state.first : state.second;
            CHECK(record.bytes == expected);
            if (state.records == 0)
                CHECK(std::ftell(state.source) < state.second_record_pos);
            REQUIRE(std::fseek(state.output, state.end, SEEK_SET) == 0);
            REQUIRE(state.writer.append(record).is_success());
            state.end = std::ftell(state.output);
            ++state.records;
            // Consume the committed data, leaving the shared file cursor behind the append point.
            REQUIRE(std::fseek(state.output, state.end - expected.size(), SEEK_SET) == 0);
            TestRecord output{};
            REQUIRE(std::fread(output.data(), 1, output.size(), state.output) == output.size());
            CHECK(output == expected);
            REQUIRE(std::fseek(state.output, 0, SEEK_SET) == 0);
            RETURN_SUCCESS_AS_TRUE();
        }, read_next}).is_success());
    CHECK(capture.records == 2);
}

TEST_CASE("Stereo tape filter suppresses cassette tones and preserves speech frequencies")
{
    for (const uint32_t rate : {16000U, 44100U, 48000U})
    {
        const auto level = [rate](float frequency) {
            WAVTapeAudioFilter filter(rate);
            double squares = 0;
            for (uint32_t frame = 0; frame < rate / 4; ++frame)
            {
                const auto input = static_cast<int16_t>(
                    12000 * std::sin(6.283185307179586 * frequency * frame / rate));
                const double output = filter.sample(input);
                if (frame >= rate / 20)
                    squares += output * output;
            }
            return std::sqrt(squares / (rate / 4 - rate / 20));
        };
        CHECK(level(900) > 8000);
        CHECK(level(3924) < level(900) * 0.1);
        CHECK(level(5213) < level(900) * 0.1);
    }
    CHECK(WAVTapeAudioFilter::input_stride(16000) == 1);
    CHECK(WAVTapeAudioFilter::input_stride(44100) == 2);
    CHECK(WAVTapeAudioFilter::input_stride(48000) == 3);
}
