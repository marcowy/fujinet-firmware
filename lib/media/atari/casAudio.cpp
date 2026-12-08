#include "casAudio.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace
{
struct WAVChunk
{
    char id[4];
    u32le_t length;
};

struct WAVFormat
{
    u16le_t encoding;
    u16le_t channels;
    u32le_t rate;
    u32le_t bytes_per_second;
    u16le_t alignment;
    u16le_t bits;
};
static_assert(sizeof(WAVChunk) == 8);
static_assert(sizeof(WAVFormat) == 16);

success_is_true read_at(fnFile *file, uint32_t offset, void *dest, size_t count)
{
    RETURN_SUCCESS_IF(fnio::fseek(file, offset, SEEK_SET) == 0 &&
                      fnio::fread(dest, 1, count, file) == count);
}
}

success_is_true cas_read_audio_track(fnFile *file, uint32_t filesize, CASAudioTrack &track)
{
    WAVChunk riff;
    char type[4];
    if (filesize < 12 || filesize > INT32_MAX || read_at(file, 0, &riff, sizeof(riff)).is_error() ||
        std::memcmp(riff.id, "RIFF", 4) != 0 || riff.length < 4 || riff.length > filesize - 8 ||
        fnio::fread(type, 1, sizeof(type), file) != sizeof(type) || std::memcmp(type, "WAVE", 4) != 0)
        RETURN_ERROR_AS_FALSE();

    const uint32_t end = sizeof(riff) + riff.length;
    WAVFormat format{};
    for (uint32_t offset = 12; end - offset >= sizeof(WAVChunk);)
    {
        WAVChunk chunk;
        if (read_at(file, offset, &chunk, sizeof(chunk)).is_error())
            RETURN_ERROR_AS_FALSE();
        offset += sizeof(chunk);
        const uint32_t length = chunk.length;
        if (length > end - offset || (length & 1) > end - offset - length)
            RETURN_ERROR_AS_FALSE();

        if (std::memcmp(chunk.id, "fmt ", 4) == 0)
        {
            if (length < sizeof(format) || fnio::fread(&format, 1, sizeof(format), file) != sizeof(format))
                RETURN_ERROR_AS_FALSE();
        }
        else if (std::memcmp(chunk.id, "data", 4) == 0)
        {
            const uint16_t channels = format.channels;
            const uint16_t bits = format.bits;
            const uint16_t alignment = format.alignment;
            const uint32_t rate = format.rate;
            if (format.encoding != 1 || channels < 1 || channels > 2 || (bits != 8 && bits != 16) ||
                alignment != channels * (bits / 8) || rate < 8000 || rate > 48000 ||
                length == 0 || length % alignment != 0)
                RETURN_ERROR_AS_FALSE();
            track = {rate, length / alignment, offset, alignment, bits};
            RETURN_SUCCESS_AS_TRUE();
        }
        offset += length + (length & 1);
    }
    RETURN_ERROR_AS_FALSE();
}

int16_t CASAudioTrack::sample(const uint8_t *frame, unsigned channel) const
{
    frame += channel * (sample_bits / 8);
    if (sample_bits == 8)
        return (static_cast<int>(frame[0]) - 128) * 256;
    u16le_t pcm;
    std::memcpy(&pcm, frame, sizeof(pcm));
    return static_cast<int16_t>(static_cast<uint16_t>(pcm));
}

unsigned WAVTapeAudioFilter::input_stride(uint32_t source_rate)
{
    // Use an integer decimation ratio and keep the DAC clock in sync with the input.
    if (source_rate == 48000)
        return 3;
    if (source_rate > 24000 && source_rate % 2 == 0)
        return 2;
    return 1;
}

WAVTapeAudioFilter::WAVTapeAudioFilter(uint32_t source_rate)
{
    const auto section = [source_rate](float hz, float quality, bool notch) -> Section {
        constexpr float tau = 6.28318530718f;
        const float phase = tau * hz / source_rate;
        const float cosine = std::cos(phase);
        const float alpha = std::sin(phase) / (2 * quality);
        const float normalizer = 1 / (1 + alpha);
        const float outer = notch ? 1 : (1 - cosine) / 2;
        const float center = notch ? -2 * cosine : 1 - cosine;
        return {outer * normalizer, center * normalizer, outer * normalizer,
                -2 * cosine * normalizer, (1 - alpha) * normalizer};
    };
    // Two broad notches cover frequency drift in analogue dumps. Low-pass before decimation.
    _sections[0] = section(3995, 2, true);
    _sections[1] = section(5327, 2, true);
    _sections[2] = section(3200, 0.5411961f, false);
    _sections[3] = section(3200, 1.306563f, false);
}

void WAVTapeAudioFilter::reset()
{
    for (auto &section : _sections)
        section.z1 = section.z2 = 0;
}

float WAVTapeAudioFilter::Section::sample(float input)
{
    const float output = b0 * input + z1;
    z1 = b1 * input - a1 * output + z2;
    z2 = b2 * input - a2 * output;
    return output;
}

int16_t WAVTapeAudioFilter::sample(int16_t input)
{
    float value = input;
    for (auto &section : _sections)
        value = section.sample(value);
    return static_cast<int16_t>(std::clamp(value, -32768.0f, 32767.0f));
}
