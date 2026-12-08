#ifndef ATARI_WAV_TAPE_H
#define ATARI_WAV_TAPE_H

#include <array>

#include "casAudio.h"

struct WAVTapeRecord
{
    uint64_t start_us;
    uint16_t baud;
    std::array<uint8_t, 132> bytes;
};

struct WAVTapeSink
{
    void *context;
    success_is_true (*record)(void *, const WAVTapeRecord &);
    success_is_true (*read_next)(void *);
};

inline bool wav_tape_supported(const CASAudioTrack &track)
{
    return track.rate >= 16000 && track.rate <= 48000 && track.channels() == 2;
}

class WAVCasWriter
{
public:
    explicit WAVCasWriter(fnFile *file) : _file(file) {}
    success_is_true start();
    success_is_true append(const WAVTapeRecord &record);

private:
    success_is_true header(const char (&id)[5], uint16_t length = 0, uint16_t value = 0);
    fnFile *_file;
    uint64_t _position_us = 0;
    uint16_t _baud = 600;
};

success_is_true wav_build_cas(fnFile *source, const CASAudioTrack &track, fnFile *cas,
                              success_is_true (*read_next)(void *), void *context);
success_is_true wav_decode_tape(fnFile *file, const CASAudioTrack &track, const WAVTapeSink &sink);

#endif
