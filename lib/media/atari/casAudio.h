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
    uint16_t channels() const { return sample_bits >= 8 ? frame_bytes / (sample_bits / 8) : 0; }
    int16_t sample(const uint8_t *frame, unsigned channel = 0) const;
};

class WAVTapeAudioFilter
{
public:
    explicit WAVTapeAudioFilter(uint32_t source_rate);
    void reset();
    int16_t sample(int16_t input);
    static unsigned input_stride(uint32_t source_rate);

private:
    struct Section
    {
        float b0 = 0;
        float b1 = 0;
        float b2 = 0;
        float a1 = 0;
        float a2 = 0;
        float z1 = 0;
        float z2 = 0;
        float sample(float input);
    };
    Section _sections[4];
};

success_is_true cas_read_audio_track(fnFile *file, uint32_t filesize, CASAudioTrack &track);

#endif
