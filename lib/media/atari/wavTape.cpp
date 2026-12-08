#include "wavTape.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace
{
constexpr int nominal_baud = 600;
constexpr int ticks_per_bit = 8;
constexpr int ticks_per_second = nominal_baud * ticks_per_bit;
constexpr size_t max_window = 40;
constexpr int record_separation_ticks = ticks_per_bit * 12;

enum class Tone { silence, mark, space };

class Demodulator
{
public:
    explicit Demodulator(uint32_t rate) : _window((rate + 599) / 1200)
    {
        constexpr double tau = 6.283185307179586;
        constexpr double frequencies[] = {5327, 3995};
        for (size_t tone = 0; tone < 2; ++tone)
        {
            for (size_t i = 0; i < _window; ++i)
            {
                const double phase = tau * frequencies[tone] * i / rate;
                _weights[tone][i] = {static_cast<int16_t>(std::lround(64 * std::cos(phase))),
                                     static_cast<int16_t>(std::lround(64 * std::sin(phase)))};
            }
        }
    }

    void push(int16_t sample)
    {
        _samples[_position] = sample / 16;
        _samples[_position + _window] = _samples[_position];
        if (++_position == _window)
            _position = 0;
    }

    Tone tone() const
    {
        const auto mark = power(0);
        const auto space = power(1);
        if (std::max(mark, space) < static_cast<uint64_t>(_window * _window) * 4096)
            return Tone::silence;
        return mark > space ? Tone::mark : Tone::space;
    }

private:
    uint64_t power(size_t tone) const
    {
        int32_t i = 0;
        int32_t q = 0;
        for (size_t n = 0; n < _window; ++n)
        {
            i += _samples[_position + n] * _weights[tone][n][0];
            q += _samples[_position + n] * _weights[tone][n][1];
        }
        return static_cast<int64_t>(i) * i + static_cast<int64_t>(q) * q;
    }

    const size_t _window;
    size_t _position = 0;
    int16_t _samples[max_window * 2]{};
    std::array<int16_t, 2> _weights[2][max_window]{};
};

class RecordDecoder
{
public:
    RecordDecoder(const WAVTapeSink &sink, int sample_phase) : _sink(sink), _sample_phase(sample_phase) {}

    success_is_true tick(Tone tone, uint32_t tick)
    {
        const bool start = tone == Tone::space && _previous == Tone::mark;
        _previous = tone;
        if (_bit < 0 && start)
        {
            _byte_start = tick;
            _next_sample = tick + _sample_phase;
            _bit = 0;
            _byte = 0;
        }
        if (_bit < 0 || tick != _next_sample)
            RETURN_SUCCESS_AS_TRUE();

        if (tone == Tone::silence || (_bit == 0 && tone != Tone::space) ||
            (_bit == 9 && tone != Tone::mark))
        {
            _bit = -1;
            _length = 0;
            RETURN_SUCCESS_AS_TRUE();
        }
        if (_bit == 9)
        {
            _bit = -1;
            return byte(_byte, _byte_start);
        }
        if (_bit > 0 && tone == Tone::mark)
            _byte |= 1U << (_bit - 1);
        ++_bit;
        _next_sample += ticks_per_bit;
        RETURN_SUCCESS_AS_TRUE();
    }

private:
    success_is_true byte(uint8_t value, uint32_t start)
    {
        if (_length && start - _last_byte > record_separation_ticks)
            _length = 0;
        _last_byte = start;

        // A standard Atari record starts with two sync bytes and one of three record types.
        if (_length < 2 && value != 0x55)
            _length = 0;
        else if (_length == 2 && value != 0xfc && value != 0xfa && value != 0xfe)
        {
            _length = value == 0x55 ? 1 : 0;
            _first_byte = start;
        }
        else
        {
            if (_length == 0)
                _first_byte = start;
            _record.bytes[_length++] = value;
        }
        if (_length != _record.bytes.size())
            RETURN_SUCCESS_AS_TRUE();

        _length = 0;
        unsigned checksum = 0;
        for (size_t i = 0; i + 1 < _record.bytes.size(); ++i)
        {
            checksum += _record.bytes[i];
            checksum = (checksum & 0xff) + (checksum >> 8);
        }
        if (checksum != value)
            RETURN_SUCCESS_AS_TRUE();

        const uint32_t elapsed = start - _first_byte;
        const uint32_t bits = (_record.bytes.size() - 1) * 10;
        _record.start_us = uint64_t{_first_byte} * 1000000 / ticks_per_second;
        _record.baud = (bits * ticks_per_second + elapsed / 2) / elapsed;
        if (_record.baud < 540 || _record.baud > 660)
            RETURN_SUCCESS_AS_TRUE();
        return _sink.record(_sink.context, _record);
    }

    const WAVTapeSink &_sink;
    const int _sample_phase;
    WAVTapeRecord _record{};
    size_t _length = 0;
    uint32_t _first_byte = 0;
    uint32_t _last_byte = 0;
    uint32_t _byte_start = 0;
    uint32_t _next_sample = 0;
    uint8_t _byte = 0;
    int8_t _bit = -1;
    Tone _previous = Tone::silence;
};
}

success_is_true wav_decode_tape(fnFile *file, const CASAudioTrack &track, const WAVTapeSink &sink)
{
    if (!wav_tape_supported(track) ||
        fnio::fseek(file, track.data_offset, SEEK_SET) != 0)
        RETURN_ERROR_AS_FALSE();
    Demodulator demodulator(track.rate);
    struct Records
    {
        const WAVTapeSink &sink;
        uint64_t last = 0;
        unsigned written = 0;
    } records{sink};
    const WAVTapeSink deduplicated{&records, [](void *ctx, const WAVTapeRecord &record) -> success_is_true {
        auto &state = *static_cast<Records *>(ctx);
        if (state.written && record.start_us <= state.last + 50000)
            RETURN_SUCCESS_AS_TRUE();
        state.last = record.start_us;
        ++state.written;
        return state.sink.record(state.sink.context, record);
    }, nullptr};
    // The sample nearest the bit centre can vary with the phase of a tape recording.
    RecordDecoder decoders[] = {{deduplicated, 4}, {deduplicated, 3}, {deduplicated, 5}};
    uint8_t buffer[4096];
    uint32_t phase = 0;
    uint32_t tick = 0;
    for (uint32_t remaining = track.frames; remaining;)
    {
        const auto count = std::min<size_t>(remaining, sizeof(buffer) / track.frame_bytes);
        if (sink.read_next(sink.context).is_error() ||
            fnio::fread(buffer, track.frame_bytes, count, file) != count)
            RETURN_ERROR_AS_FALSE();
        for (size_t frame = 0; frame < count; ++frame)
        {
            demodulator.push(track.sample(buffer + frame * track.frame_bytes, 1));
            phase += ticks_per_second;
            if (phase >= track.rate)
            {
                phase -= track.rate;
                const Tone tone = demodulator.tone();
                ++tick;
                for (auto &decoder : decoders)
                    if (decoder.tick(tone, tick).is_error())
                        RETURN_ERROR_AS_FALSE();
            }
        }
        remaining -= count;
    }
    RETURN_SUCCESS_IF(records.written != 0);
}

namespace
{
struct CASChunk
{
    char id[4];
    u16le_t length;
    u16le_t value;
};
static_assert(sizeof(CASChunk) == 8);

} // namespace

success_is_true WAVCasWriter::header(const char (&id)[5], uint16_t length, uint16_t value)
{
    CASChunk chunk{};
    std::memcpy(chunk.id, id, sizeof(chunk.id));
    chunk.length = length;
    chunk.value = value;
    RETURN_SUCCESS_IF(fnio::fwrite(&chunk, 1, sizeof(chunk), _file) == sizeof(chunk));
}

success_is_true WAVCasWriter::start()
{
    return header("FUJI");
}

success_is_true WAVCasWriter::append(const WAVTapeRecord &record)
{
    const uint64_t delta = record.start_us > _position_us ? record.start_us - _position_us : 0;
    uint64_t gap_ms = (delta + 500) / 1000;
    _position_us += gap_ms * 1000 + record.bytes.size() * 10000000ULL / record.baud;
    while (gap_ms > UINT16_MAX)
    {
        if (header("data", 0, UINT16_MAX).is_error())
            RETURN_ERROR_AS_FALSE();
        gap_ms -= UINT16_MAX;
    }

    if (_baud != record.baud)
    {
        _baud = record.baud;
        if (header("baud", 0, _baud).is_error())
            RETURN_ERROR_AS_FALSE();
    }

    const auto size = static_cast<uint16_t>(record.bytes.size());
    RETURN_SUCCESS_IF(header("data", size, static_cast<uint16_t>(gap_ms)).is_success() &&
                      fnio::fwrite(record.bytes.data(), 1, size, _file) == size);
}

success_is_true wav_build_cas(fnFile *source, const CASAudioTrack &track, fnFile *cas,
                              success_is_true (*read_next)(void *), void *context)
{
    WAVCasWriter writer(cas);
    if (writer.start().is_error())
        RETURN_ERROR_AS_FALSE();

    struct Build
    {
        WAVCasWriter &writer;
        success_is_true (*read_next)(void *);
        void *context;
    } build{writer, read_next, context};
    return wav_decode_tape(source, track, {&build,
        [](void *ctx, const WAVTapeRecord &record) {
            return static_cast<Build *>(ctx)->writer.append(record);
        },
        [](void *ctx) {
            auto &state = *static_cast<Build *>(ctx);
            return state.read_next(state.context);
        }});
}
