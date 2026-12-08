#ifndef CASSETTE_AUDIO_H
#define CASSETTE_AUDIO_H

#include <condition_variable>
#include <memory>
#include <mutex>

#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include "../../media/atari/casAudio.h"

class fujiHost;

class CassetteAudio
{
public:
    ~CassetteAudio();
    void mount(fujiHost &host, const char *path);
    void mount_wav_tape(fnFile *file, const CASAudioTrack &track, bool on_tnfs);
    void unmount();
    uint64_t duration_us();
    void play(uint64_t tape_us, uint64_t duration_us, bool follow_motor);
    void pause();
    void rewind();

private:
    enum class Playback { companion, wav_tape };
    void mount_track(fnFile *file, const CASAudioTrack &track, bool on_tnfs, Playback playback);
    static void run(void *context);
    void stream();

    struct CloseFile
    {
        void operator()(fnFile *file) const { fnio::fclose(file); }
    };
    std::unique_ptr<fnFile, CloseFile> _companion;
    fnFile *_file = nullptr;
    CASAudioTrack _track;
    Playback _playback = Playback::companion;
    std::mutex _mutex;
    std::condition_variable _stopped;
    TaskHandle_t _task = nullptr;
    bool _stopping = false;
    bool _follow_motor = false;
    bool _audio_on_tnfs = false;
    uint32_t _seek_generation = 0;
    uint64_t _tape_us = 0;
    int64_t _start_us = 0;
    int64_t _end_us = 0;
};

#endif
