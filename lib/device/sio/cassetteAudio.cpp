#ifdef BUILD_ATARI
#ifdef ESP_PLATFORM

#include "cassetteAudio.h"

#include <algorithm>
#include <string_view>
#include <strings.h>

#include <esp_timer.h>
#include <esp_heap_caps.h>
#include <soc/soc_caps.h>
#if SOC_DAC_SUPPORTED
#include <driver/dac_continuous.h>
#include <freertos/queue.h>
#else
#include <driver/i2s_pdm.h>
#endif

#include <optional>

#include "debug.h"
#include "bus.h"
#include "fujiHost.h"
#include "pinmap.h"

namespace
{
constexpr size_t AUDIO_FRAMES = 512;
constexpr size_t AUDIO_DMA_BUFFERS = 6;
constexpr size_t WAV_TAPE_DMA_BUFFERS = 8;
constexpr size_t PCM_CACHE_BYTES = 16384;
constexpr size_t TNFS_PCM_CACHE_BYTES = 4096;
constexpr int64_t AUDIO_IDLE_US = 100000;
constexpr int64_t AUDIO_CLOCK_SLOP_US = 4000;

class AudioOutput
{
public:
#if SOC_DAC_SUPPORTED && CONFIG_DAC_DMA_AUTO_16BIT_ALIGN
    using Sample = uint8_t;
    static constexpr Sample pcm(int16_t value) { return (static_cast<int>(value) + 32768) / 256; }
#elif SOC_DAC_SUPPORTED
    using Sample = uint16_t;
    static constexpr Sample pcm(int16_t value) { return static_cast<int>(value) + 32768; }
#else
    using Sample = int16_t;
    static constexpr Sample pcm(int16_t value) { return value; }
#endif

    ~AudioOutput() { close(); }
    success_is_true open(uint32_t rate, size_t buffer_count);
    void close();
    success_is_true wait_for_buffer();
    int64_t sample_time_us() const;
    success_is_true write(Sample *samples);
    bool is_open() const { return _handle != nullptr; }

private:
#if SOC_DAC_SUPPORTED
    struct DmaBuffer
    {
        uint8_t *data;
        size_t size;
        int64_t completed_us;
    };
    static bool IRAM_ATTR buffer_done(dac_continuous_handle_t handle,
                                     const dac_event_data_t *event, void *context);
    dac_continuous_handle_t _handle = nullptr;
    QueueHandle_t _completed = nullptr;
    DmaBuffer _buffer{};
    int64_t _dma_lead_us = 0;
    unsigned _late_buffers = 0;
#else
    i2s_chan_handle_t _handle = nullptr;
#endif
};

success_is_true AudioOutput::open(uint32_t rate, size_t buffer_count)
{
#if SOC_DAC_SUPPORTED
    _completed = xQueueCreate(buffer_count, sizeof(DmaBuffer));
    if (!_completed)
        RETURN_ERROR_AS_FALSE();
    _dma_lead_us = (buffer_count - 1) * AUDIO_FRAMES * 1000000ULL / rate;
    dac_continuous_config_t config{};
    config.chan_mask = DAC_CHANNEL_MASK_CH0;
    config.freq_hz = rate;
    config.desc_num = buffer_count;
    config.buf_size = AUDIO_FRAMES * sizeof(int16_t);
    config.clk_src = DAC_DIGI_CLK_SRC_APLL;
    if (dac_continuous_new_channels(&config, &_handle) == ESP_OK)
    {
        dac_event_callbacks_t callbacks{};
        callbacks.on_convert_done = buffer_done;
        if (dac_continuous_register_event_callback(_handle, &callbacks, _completed) == ESP_OK &&
            dac_continuous_enable(_handle) == ESP_OK)
        {
            if (dac_continuous_start_async_writing(_handle) == ESP_OK)
                RETURN_SUCCESS_AS_TRUE();
            dac_continuous_disable(_handle);
        }
        dac_continuous_del_channels(_handle);
    }
    vQueueDelete(_completed);
    _completed = nullptr;
#else
    i2s_chan_config_t channel = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
    channel.dma_desc_num = buffer_count;
    channel.dma_frame_num = AUDIO_FRAMES;
    channel.auto_clear_after_cb = true;
    if (i2s_new_channel(&channel, &_handle, nullptr) != ESP_OK)
        RETURN_ERROR_AS_FALSE();
    i2s_pdm_tx_config_t config{};
    config.clk_cfg = I2S_PDM_TX_CLK_DEFAULT_CONFIG(rate);
    config.slot_cfg = I2S_PDM_TX_SLOT_DAC_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_MONO);
    config.gpio_cfg.clk = GPIO_NUM_NC;
    config.gpio_cfg.dout = PIN_DAC1;
#if SOC_I2S_PDM_MAX_TX_LINES > 1
    config.gpio_cfg.dout2 = GPIO_NUM_NC;
#endif
    if (i2s_channel_init_pdm_tx_mode(_handle, &config) == ESP_OK && i2s_channel_enable(_handle) == ESP_OK)
        RETURN_SUCCESS_AS_TRUE();
    i2s_del_channel(_handle);
#endif
    _handle = nullptr;
    RETURN_ERROR_AS_FALSE();
}

void AudioOutput::close()
{
    if (!_handle)
        return;
#if SOC_DAC_SUPPORTED
    dac_continuous_disable(_handle);
    dac_continuous_del_channels(_handle);
    vQueueDelete(_completed);
    _completed = nullptr;
    if (_late_buffers)
        Debug_printf("Cassette audio: %u DMA refill deadlines missed\n", _late_buffers);
    _late_buffers = 0;
#else
    i2s_channel_disable(_handle);
    i2s_del_channel(_handle);
#endif
    _handle = nullptr;
}

#if SOC_DAC_SUPPORTED
bool IRAM_ATTR AudioOutput::buffer_done(dac_continuous_handle_t, const dac_event_data_t *event,
                                       void *context)
{
    // Silence a recycled descriptor if the task misses its next turn.
    auto *samples = static_cast<volatile uint16_t *>(event->buf);
    for (size_t idx = 0; idx < event->buf_size / sizeof(uint16_t); ++idx)
        samples[idx] = 0x8000;
    const DmaBuffer buffer{static_cast<uint8_t *>(event->buf), event->buf_size, esp_timer_get_time()};
    auto queue = static_cast<QueueHandle_t>(context);
    BaseType_t woken = pdFALSE;
    if (xQueueIsQueueFullFromISR(queue))
    {
        DmaBuffer stale;
        xQueueReceiveFromISR(queue, &stale, &woken);
    }
    xQueueSendFromISR(queue, &buffer, &woken);
    return woken == pdTRUE;
}
#endif

success_is_true AudioOutput::wait_for_buffer()
{
#if SOC_DAC_SUPPORTED
    RETURN_SUCCESS_IF(xQueueReceive(_completed, &_buffer, pdMS_TO_TICKS(150)) == pdTRUE);
#else
    RETURN_SUCCESS_AS_TRUE();
#endif
}

int64_t AudioOutput::sample_time_us() const
{
#if SOC_DAC_SUPPORTED
    return _buffer.completed_us + _dma_lead_us;
#else
    return esp_timer_get_time();
#endif
}

success_is_true AudioOutput::write(Sample *samples)
{
    constexpr size_t bytes = sizeof(Sample) * AUDIO_FRAMES;
#if SOC_DAC_SUPPORTED
    // The descriptor may already be back in use after a slow file read.
    if (esp_timer_get_time() + 2000 >= sample_time_us())
    {
        ++_late_buffers;
        RETURN_SUCCESS_AS_TRUE();
    }
    RETURN_SUCCESS_IF(dac_continuous_write_asynchronously(
        _handle, _buffer.data, _buffer.size, reinterpret_cast<const uint8_t *>(samples),
        bytes, nullptr) == ESP_OK);
#else
    RETURN_SUCCESS_IF(i2s_channel_write(_handle, samples, bytes, nullptr, 100) == ESP_OK);
#endif
}
}

CassetteAudio::~CassetteAudio()
{
    unmount();
}

void CassetteAudio::mount(fujiHost &host, const char *path)
{
    if (PIN_DAC1 == GPIO_NUM_NC)
        return;
#if SOC_DAC_SUPPORTED
    if (PIN_DAC1 != GPIO_NUM_25)
        return;
#endif
    std::string wav_path(path);
    if (wav_path.size() < 4)
        return;
    wav_path.resize(wav_path.size() - 4); // .cas
    if (wav_path.size() >= 5 && strcasecmp(wav_path.c_str() + wav_path.size() - 5, ".data") == 0)
        wav_path.replace(wav_path.size() - 5, 5, ".audio");
    wav_path += ".wav";

    // fujiDevice has already expanded path against the host prefix.
    const std::string_view prefix = host.get_prefix();
    const size_t prefix_size = wav_path.starts_with(prefix) ? prefix.size() : 0;
    std::unique_ptr<fnFile, CloseFile> file(
        host.fnfile_open(wav_path.c_str() + prefix_size, nullptr, 0, FILE_READ));
    uint32_t size = 0;
    CASAudioTrack track;
    if (!file)
        return;
    if (host.file_size(file.get()).to(&size).is_error() || cas_read_audio_track(file.get(), size, track).is_error())
    {
        Debug_println("Ignoring malformed or unsupported cassette audio WAV");
        return;
    }
    mount_track(file.get(), track, host.get_type() == HOSTTYPE_TNFS, Playback::companion);
    _companion = std::move(file);
}

void CassetteAudio::mount_wav_tape(fnFile *file, const CASAudioTrack &track, bool on_tnfs)
{
    mount_track(file, track, on_tnfs, Playback::wav_tape);
}

void CassetteAudio::mount_track(fnFile *file, const CASAudioTrack &track, bool on_tnfs,
                                Playback playback)
{
    if (PIN_DAC1 == GPIO_NUM_NC)
        return;
#if SOC_DAC_SUPPORTED
    if (PIN_DAC1 != GPIO_NUM_25)
        return;
#endif
    std::lock_guard lock(_mutex);
    _track = track;
    _playback = playback;
    _audio_on_tnfs = on_tnfs;
    _file = file;
}

void CassetteAudio::unmount()
{
    std::unique_lock lock(_mutex);
    if (_task)
    {
        _stopping = true;
        xTaskNotifyGive(_task);
        _stopped.wait(lock, [this] { return _task == nullptr; });
        _stopping = false;
    }
    _start_us = 0;
    _file = nullptr;
    _companion.reset();
}

uint64_t CassetteAudio::duration_us()
{
    std::lock_guard lock(_mutex);
    return _file ? _track.duration_us() : 0;
}

void CassetteAudio::play(uint64_t tape_us, uint64_t duration_us, bool follow_motor)
{
    std::lock_guard lock(_mutex);
    if (_stopping || !_file || tape_us >= _track.duration_us())
        return;
    if (!_task && xTaskCreatePinnedToCore(run, "casAudio", 4096, this, 8, &_task, 0) != pdPASS)
    {
        Debug_println("Could not start cassette audio task");
        _file = nullptr;
        return;
    }
    const int64_t now = esp_timer_get_time();
    int64_t span_start = _start_us + static_cast<int64_t>(tape_us) -
        static_cast<int64_t>(_tape_us);
    // Consecutive records share an audio clock across small bus scheduling delays.
    if (!_start_us || now - span_start > AUDIO_CLOCK_SLOP_US ||
        span_start - now > AUDIO_CLOCK_SLOP_US)
    {
        _start_us = now;
        _tape_us = tape_us;
        span_start = now;
    }
    _follow_motor = follow_motor;
    _end_us = span_start + std::min(duration_us, _track.duration_us() - tape_us);
    xTaskNotifyGive(_task);
}

void CassetteAudio::pause()
{
    std::lock_guard lock(_mutex);
    _start_us = 0;
}

void CassetteAudio::rewind()
{
    std::lock_guard lock(_mutex);
    _start_us = 0;
    ++_seek_generation;
}

void CassetteAudio::run(void *context)
{
    auto &audio = *static_cast<CassetteAudio *>(context);
    audio.stream();
    {
        std::lock_guard lock(audio._mutex);
        audio._file = nullptr;
        audio._task = nullptr;
        audio._stopped.notify_all();
    }
    vTaskDelete(nullptr);
}

void CassetteAudio::stream()
{
    const auto release_cache = [](uint8_t *data) { heap_caps_free(data); };
    size_t cache_bytes = _audio_on_tnfs ? TNFS_PCM_CACHE_BYTES : PCM_CACHE_BYTES;
    std::unique_ptr<uint8_t, decltype(release_cache)> cache(static_cast<uint8_t *>(
        heap_caps_malloc(cache_bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)), release_cache);
    if (!cache)
    {
        cache_bytes = TNFS_PCM_CACHE_BYTES;
        cache.reset(static_cast<uint8_t *>(heap_caps_malloc(cache_bytes, MALLOC_CAP_8BIT)));
    }
    if (!cache)
        return;
    std::optional<WAVTapeAudioFilter> filter;
    if (_playback == Playback::wav_tape)
        filter.emplace(_track.rate);
    const unsigned stride = filter ? WAVTapeAudioFilter::input_stride(_track.rate) : 1;
    const size_t buffers = filter ? WAV_TAPE_DMA_BUFFERS : AUDIO_DMA_BUFFERS;
    const size_t input_frames_per_buffer = AUDIO_FRAMES * stride;
    const auto output_rate = _track.rate / stride;
    if (filter)
        Debug_printf("Cassette audio: filtering stereo WAV, %u Hz input, %u Hz DAC\n",
                     static_cast<unsigned>(_track.rate), static_cast<unsigned>(output_rate));

    AudioOutput out;
    AudioOutput::Sample samples[AUDIO_FRAMES];
    uint64_t next_frame = 0;
    uint32_t cache_begin = 0;
    uint32_t cache_end = 0;
    uint32_t output_generation = 0;
    bool motor_was_low = false;
    for (;;)
    {
        bool playing, keep_output;
        uint32_t seek_generation;
        {
            std::lock_guard lock(_mutex);
            if (_stopping)
                return;
            const int64_t now = esp_timer_get_time();
            seek_generation = _seek_generation;
            const bool motor_low = _follow_motor && !SYSTEM_BUS.motor_asserted();
            const bool motor_stopped = motor_low && motor_was_low;
            motor_was_low = motor_low;
            playing = _start_us && !motor_stopped && now < _end_us;
            keep_output = _start_us && !motor_stopped && now < _end_us + AUDIO_IDLE_US;
        }
        if (output_generation != seek_generation)
        {
            out.close();
            output_generation = seek_generation;
            next_frame = 0;
        }
        if (!keep_output || (!playing && !out.is_open()))
        {
            out.close();
            ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
            continue;
        }
        if (!out.is_open())
        {
            if (out.open(output_rate, buffers).is_error())
            {
                Debug_println("Could not enable cassette audio output");
                return;
            }
            next_frame = 0;
            if (filter)
                filter->reset();
        }
        if (out.wait_for_buffer().is_error())
        {
            Debug_println("Cassette audio DMA stopped");
            return;
        }
        uint64_t frame = _track.frames;
        {
            std::lock_guard lock(_mutex);
            if (_stopping || _seek_generation != seek_generation)
                continue;
            // A record boundary is not a stop: the next call can extend this span.
            if (_start_us && esp_timer_get_time() < _end_us + AUDIO_IDLE_US)
            {
                const int64_t elapsed = std::max<int64_t>(0, out.sample_time_us() - _start_us);
                frame = _track.frame_at(_tape_us + elapsed);
            }
        }
        if (frame >= _track.frames)
            next_frame = _track.frames;
        else if (next_frame >= _track.frames || frame > next_frame + input_frames_per_buffer ||
                 next_frame > frame + input_frames_per_buffer * buffers)
        {
            next_frame = frame;
            if (filter)
                filter->reset();
        }

        for (auto &sample : samples)
        {
            int16_t value = 0;
            for (unsigned input = 0; input < stride && next_frame < _track.frames; ++input, ++next_frame)
            {
                if (next_frame < cache_begin || next_frame >= cache_end)
                {
                    const uint32_t count = std::min<uint32_t>(_track.frames - next_frame,
                                                              cache_bytes / _track.frame_bytes);
                    if ((next_frame != cache_end || cache_end == 0) &&
                        fnio::fseek(_file, _track.data_offset + next_frame * _track.frame_bytes, SEEK_SET) != 0)
                    {
                        Debug_printf("Cassette audio: PCM seek failed at frame %llu\n",
                                     static_cast<unsigned long long>(next_frame));
                        return;
                    }
                    const size_t read_frames = _audio_on_tnfs ? 512 / _track.frame_bytes : count;
                    for (size_t read = 0; read < count;)
                    {
                        const size_t batch = std::min<size_t>(count - read, read_frames);
                        if (fnio::fread(cache.get() + read * _track.frame_bytes,
                                        _track.frame_bytes, batch, _file) != batch)
                        {
                            Debug_printf("Cassette audio: PCM read failed at frame %llu\n",
                                         static_cast<unsigned long long>(next_frame + read));
                            return;
                        }
                        read += batch;
                    }
                    cache_begin = next_frame;
                    cache_end = cache_begin + count;
                }
                value = _track.sample(cache.get() + (next_frame - cache_begin) * _track.frame_bytes);
                if (filter)
                    value = filter->sample(value);
            }
            sample = AudioOutput::pcm(value);
        }
        {
            std::lock_guard lock(_mutex);
            if (_stopping || _seek_generation != seek_generation || !_start_us)
                continue;
        }
        if (out.write(samples).is_error())
            return;
    }
}

#endif // ESP_PLATFORM
#endif // BUILD_ATARI
