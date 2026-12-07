#ifndef CAS_AUDIO_H
#define CAS_AUDIO_H

#include "fnio.h"
#include "global_types.h"

struct CASAudioTrack
{
    uint32_t rate = 0;
    uint32_t frames = 0;
    uint32_t data_offset = 0;
    uint16_t frame_bytes = 0;
    uint16_t sample_bits = 0;

    uint64_t frame_at(uint64_t tape_us) const { return tape_us * rate / 1000000; }
    uint64_t duration_us() const { return (uint64_t{frames} * 1000000 + rate - 1) / rate; }
    int16_t sample(const uint8_t *frame) const;
};

success_is_true cas_read_audio_track(fnFile *file, uint32_t filesize, CASAudioTrack &track);

#endif
