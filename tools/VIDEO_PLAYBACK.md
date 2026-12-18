# Native movie playback

## Projector test

Select **Bunker 6 Video Test** on the title screen, or launch with `--demo-video`.
Confirm **Play the film**. Start/Escape returns to title; confirm at the projector
after the authored post-film wait reopens its prompt for another playback.
This is a disposable fixture: it does not load or write a save.

The supplied data locates the projector in **Map050 (`tunnels_5`), event174**,
at (56,46). The fixture stands at (56,47), with a reel already inserted.
It executes the original prompt, choice, sound effects, self-switch B autorun,
130-frame lead-in, `Play Movie: exposure1_3`, 90-frame tail and reset. Switch1540
(`Video files`) is on. Unrelated map autoruns are not started in this fixture.
The supplied Map104 (`tunnels_6`) has no Play Movie/projector command.

## Preparing user-owned movies

The supplied clips are VP9/Opus WebM. Vita's native hardware player requires
H.264/AAC MP4; Windows uses Media Foundation for the same cached files.
Transcode **on the host**, not during gameplay, into a separate writable cache:

```bash
bash tools/prepare-movies.sh 'termina data' movie-cache /path/to/ffmpeg
# Optional final arguments select clips, e.g. exposure1_3
```

The script refuses an output directory inside the original game root. Original
WebMs, JSON and scripts remain unmodified. It retains 720x480/60 for the projector,
caps larger movies to this hardware budget without stretching, and produces
baseline H.264 L3.1, no B frames, fast-start MP4 and 44100Hz stereo AAC. Source
SHA256 sidecars allow unchanged conversions to be skipped; output is replaced
only after FFmpeg succeeds. FFmpeg is a host tool, not a runtime dependency.

Default cache locations:

- Windows: `movie-cache` alongside the supplied game root.
- Vita: `ux0:/data/termina/movie-cache` (created outside `www` on startup).
- `--movie-cache DIR` overrides either. Existing `movies/<name>.mp4` files in
  the supplied asset root are also accepted, read-only.

Copy the prepared MP4s into the Vita cache separately; no game media is bundled
in the application VPK. A missing/corrupt movie emits a diagnostic and releases
the event wait instead of hanging the interpreter.

## Runtime and performance checks

- Command261 owns a serial-numbered movie request and waits for actual EOF.
  Empty filenames are no-ops; stale completion cannot end a newer request.
- Windows: Media Foundation source reader on a decoder thread, DXVA/D3D11 device
  manager when available, multithread-protected device, bounded four-frame NV12
  queue. Timestamp scheduling discards stale frames instead of accumulating lag.
- Vita: SceAvPlayer hardware decoder, mapped CDRAM output buffers with a
  physically-contiguous uncached main-memory fallback when CDRAM is reserved by
  the map/SDL. Independent audio/video workers keep packet delivery off the
  render thread. The video worker retains one hardware frame until upload ends.
- Vita uploads use GXM's transfer engine into three rotating SDL NV12 textures,
  then the GPU performs YUV conversion/scaling. Only the first SDL upload
  initializes the YUV profile; subsequent frames have no CPU pixel copy or RGB
  staging. Map textures remain resident for a prompt return after the movie.
- SDL NV12 textures provide GPU color conversion and aspect-correct scaling.
  Windows' older D3D9 backend instead uses supported IYUV textures with a small
  UV-plane split; the YUV-to-RGB conversion remains on the GPU, which the test
  explicitly verifies rather than accepting a hidden SDL software RGB fallback.
  There is no per-pixel CPU RGB conversion and no map/lighting/sprite rendering
  beneath the fullscreen movie. Audio shares the existing SDL callback via a
  bounded SPSC PCM ring; no callback allocation, codec work or mutex.
- EOF, errors and leaving the test release the decoder, queues, texture and audio
  stream. Map visuals, interpreter continuation and replay resume afterward.
- YSP `loadVideo`/`releaseVideo` hints are accepted without retaining decoded
  movies. Arbitrary YSP PIXI sprite-video APIs are not implemented.

No in-game performance overlay or timing tracker is added; measure Vita playback
with external capture tools.
