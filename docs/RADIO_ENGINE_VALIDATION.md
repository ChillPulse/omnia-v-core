# Radio engine: dual-slope playback and mobile playlist

## Pipeline invariants

- `omnia_wifi_start()` sets `WIFI_PS_NONE` once at driver startup. This is a
  mains-powered streamer: power saving stays disabled during idle, STOP, errors,
  reconnects and AP/STA transitions, including for WebSocket/control traffic.
  Radio commands never change that policy.
- Every radio HTTP client (initial URL, redirect, playlist hop and reconnect)
  sends `User-Agent: VLC/3.0.21 LibVLC/3.0.21` and
  `Accept-Encoding: identity;q=1,*;q=0` before opening the connection, requesting
  uncompressed transport instead of gzip or other content encodings.
- A fresh stream/Fs reset starts at **600 ms** of stereo PCM. Underrun preserves
  the queued short tail and waits for **2750 ms**; stable recovery may decay to
  **2500 ms**, never to the quick-start threshold. Decode continues past either
  threshold until the 2.5 MiB PCM ring fills. With 32-bit L/R this ring holds
  approximately 6.83 s at 48 kHz (not 13 s).
- PCM writes accept only whole frames in free space. The decoder retries the
  exact suffix before decoding another frame. I2S similarly retries partially
  accepted DMA blocks; stream/Fs resets invalidate pending old blocks. The
  AT32 remains the I2S clock master: no software rate chasing was introduced.
- The compressed FIFO is peeked into an 8 KiB window. Only confirmed frame
  bytes advance its read cursor. Failed minimp3 sync must **not** consume its
  reported `frame_bytes`: that can include a valid incomplete frame. Retain
  4 KiB of sync lookahead when skipping garbage; wait for at least 2304 bytes
  before probing live input to avoid resetting minimp3's bit reservoir on a
  partial frame. EOF is final only when the peek includes the entire FIFO tail.

Reference reviewed: `ChillPulse/Youradio_Omnia_ESP32S3`, revision
`e2318e4f91f78de05f6841beb94ea6046dff39cc`, `yoRadio/src/audioI2S/Audio.cpp`
(`writeSpace`, `bytesWritten`, `bytesWasRead`, `getReadPtr` and decoder handoff),
plus its `audioI2S/mp3_decoder` and `third_party` layout. The same invariant is
used here: account only actually written/read bytes and never copy unwritten
ring contents as a wrapped tail. No reference source or additional codecs were
vendored. This firmware's radio decoder remains **MP3 Layer III only**; AAC/FLAC
playback from the reference repository is not claimed for OMNIA by this change.

## Playlist and favorites

The existing `/api/radio/favorites` URL remains backward compatible and now
represents **playlist membership**. `add`, `remove`, `rename`, `clear`, import and
export retain their previous roles. New items are unstarred. A separate request
`{"action":"star","url":"https://…","starred":true}` sets a favorite mark
only on an existing playlist station (404 if absent). Repeating this request is
idempotent. JSON responses/exports include `starred`; JSON import preserves it.
Standard M3U exports carry names/URLs only, not favorite marks.

Binary storage version 2 checksums and persists each star bit. Both legacy v1
and v2 slots can be read; legacy favorites migrate as starred playlist entries.
A new save writes only the inactive slot. Corrupt/truncated slots are rejected
without erasing the previous valid list. Downgrading to firmware that only reads
v1 is not guaranteed to retain changes saved in v2.

The two accessible tabs preserve their contents/scroll positions. Lists have
bounded, touch-scrollable viewports. Row/name activation plays a station;
`+`/`✓`, `★`/`☆`, `✎`, `✕` are separate actions and do not bubble into playback.
Active playback and selected/paused stations have distinct borders. Station
names/URLs shrink and ellipsize instead of pushing controls off-screen.

## Automated validation

Run `bash tests/run_host_tests.sh` (GCC, Python 3, Node.js required) and
`python3 scripts/gen_web_assets.py --check`.

Added coverage exercises:

- 128/192/224/256/320 kbps at 44.1/48 kHz with generated reservoir-free silent
  MP3 frames, 1–8192-byte network chunks, wrapped FIFO and split frame/header;
- 200000 ordered stereo PCM frames through partial/full/wrapped writes;
- exact quick-start/recovery boundaries at both sample rates;
- strict star request parsing, JSON star round trip, v1 migration, v2 reload,
  star-bit corruption and truncated-slot fallback;
- production radio JavaScript using a dependency-free DOM interaction harness:
  tabs/keyboard, add/checkmark, now-playing add, star filter, rename/remove click
  isolation and playing/paused highlighting. This is not a browser layout test;
- generated UTF-8 asset integrity, source SHA-256 and project contracts.

PCM/MP3 tests also run under AddressSanitizer/UndefinedBehaviorSanitizer. CI
builds the real ESP32 firmware with ESP-IDF and PlatformIO and the AT32 firmware.

## Hardware acceptance still required

A **600 ms PCM threshold is not an end-to-end latency guarantee**. DNS, TCP/TLS,
redirects/playlists, server pacing, AT32 acknowledgments and network lookahead
also contribute. No physical board or real Wi-Fi stream was available in this
coding session. To accept the <0.8 s objective, record Play request, first HTTP
audio, first decoded frame and first nonzero I2S output under the same clock.

Test direct MP3 URLs at 128/192/256/320 kbps on both rates, cold and warm TLS,
then soak for at least 30 minutes each. Record underruns, reconnects, PCM/FIFO
watermarks and output sample counts against AT32 LRCK. Induce 1–2 s network
stalls and a full PCM ring; check that ordered samples resume without loss or
rate modulation. Verify STOP, rapid station changes, failed URLs and that Wi-Fi PS
remains disabled even while idle. On 320/360/390 px phones, test long names/URLs, 512 entries, both
tabs, all themes and touch scrolling without icon overlap or page-wide overflow.
