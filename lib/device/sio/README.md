# lib/device/sio

The Atari device set for `BUILD_ATARI`: every SIO device the firmware presents to the Atari,
built on the shared bases in [lib/device/](../).

## How it fits
- Each SIO device derives the `virtualDevice` of [lib/bus/sio/](../../bus/sio/) and implements
  `sio_status()` and `sio_process()`. Disk images come from [lib/media/atari/](../../media/atari/);
  printers use [lib/printer-emulator/](../../printer-emulator/).
- `src/main.cpp` adds the Fuji, clock, PCLink, printer, modem and voice devices;
  `sioFuji::setup()` adds the rest.

## Build
ESP: globbed by `src/CMakeLists.txt`; compiled only under `BUILD_ATARI`, except `cassetteTrail.cpp`
and `cassetteFSKRead.cpp`, which have no guard; `cassetteFSK.cpp` and `cassetteFSKLoader.cpp` also need
`ESP_PLATFORM`. PC: `FUJINET_TARGET=ATARI` lists every file; the cassette trail, rewind request, FSK
read recovery and DSTATS logic have tests under [tests/](../../../tests/).

## Cassette audio

On Atari FujiNet boards with an SIO audio output, put `Tape.cas` and `Tape.wav` in the same SD or
TNFS directory, then mount the CAS and load it as usual. The WAV starts at tape time zero and plays
through SIO AUDIO IN. The firmware accepts mono PCM and the left channel of stereo PCM, at 8 or
16 bits and 8–48 kHz. Keep leading silence when preparing the audio track.

For an Altirra pair named `Tape.data.cas` and `Tape.audio.ogg`, convert the audio and keep the CAS
filename. For a stereo dump of an original tape, use the same command with the dump as the input.

```sh
ffmpeg -i Tape.audio.ogg -af 'pan=mono|c0=c0' -ar 22050 -c:a pcm_u8 Tape.audio.wav
```

This works with FUJI CAS images that contain standard UART data or FSK. If the companion is missing
or unsupported, the CAS loads without narration. The audio follows MOTOR in pulldown mode and
seeks to the same record boundary as the CAS when rewound.

### Stereo WAV tape images

Mount a stereo PCM WAV in the cassette slot (slot 8) to play a standard 600-baud Atari tape
directly. The right channel carries the tape tones and the left channel carries audio. Use
8-bit or 16-bit PCM at 16–48 kHz. A FujiNet with a wired SIO audio output is required for
narration. The firmware decodes data into RAM while the WAV is mounted. Playback can begin when the
first data record is ready. The serial log reports the first record and the end of the scan.
If the host allows only one file handle, playback waits for the full scan. The standalone WAV audio
path attenuates leaked FSK tones and reduces the DAC sample rate where possible to give DMA
more time between refills.

Use a WAV with the full tape leader and all data blocks present. The decoder accepts standard
Atari records with valid checksums. Turbo tape formats and arbitrary nonstandard FSK data do
not use this WAV path.
