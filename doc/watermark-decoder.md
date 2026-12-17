# External watermark decoder interface

EDIScope can show the audio watermark (audience measurement tag) carried by the service being played.
It does not decode the watermark itself: it runs an **external decoder program**, which is not part of
EDIScope and is not distributed with it. This document is the contract between the two.

## Enabling it

Settings > Settings... > **Watermark** tab, **Decoder program**: the path of the decoder executable.
When the path is empty (the default), EDIScope never starts anything and shows no watermark
information at all: no status bar indicator, no Watermark window.

When a path is set, EDIScope first checks it, at startup and when the settings are saved (again if
the check failed): it starts the program as for a 48 kHz stereo stream and expects a `hello` of a
supported protocol as its first line within 5 seconds, then closes its input. Until the check
passed - and not at all if it failed (no such file, not a program, no `hello`, another protocol) -
EDIScope behaves as with no path: nothing is shown, the program is never started for a service.
The Watermark tab tells why, and checks a path as it is typed. A decoder that passed the check and
fails later, while a service plays, is shown as failed (see below).

With a decoder set, EDIScope shows what it reports:

- in the status bar, while a service plays: `WM:` and the ID, with the state as a shape and a
  colour - a check mark (watermark present), a triangle (present, but weak, inverted polarity,
  phase rotated by more than 45° or audio clock drift above 100 ppm), a cross in an octagon (no
  watermark found, or the decoder failed), a pause sign (starting, searching). A click on it opens
  (and it is the only way to open it, as for the EDI margin):
- the **Watermark** window: the ID, the time it carries and the offset to the PC
  clock, the level, polarity, phase and drift, the level over the last 5 minutes, every message
  decoded, and the decoder's own messages (standard error).

## Process lifecycle

- EDIScope starts the decoder when a service starts playing, with the audio format as arguments:

  ```
  <decoder> --rate <samples per second> --channels <channels>
  ```

- When the service, the sample rate or the number of channels changes, EDIScope stops the decoder
  and starts a new one. A decoder therefore handles one continuous audio stream, from start to end.
- To stop the decoder, EDIScope closes its standard input. The decoder exits within 2 seconds,
  otherwise it is killed.
- If the decoder exits on its own or crashes, EDIScope shows it as stopped and starts it again after
  a growing delay (1 s, 2 s, 4 s... up to 60 s).

## Standard input: audio

Raw PCM: signed 16-bit little-endian samples, channels interleaved, at the rate given on the command
line. Nothing else is ever sent.

The stream has no gaps: EDIScope never drops samples silently. If the decoder cannot keep up (more
than 10 seconds of audio waiting), EDIScope restarts it rather than drop audio.

## Standard output: events

One JSON object per line (UTF-8, `\n` terminated), flushed after each line. Unknown fields must be
ignored by EDIScope, so that a decoder can add fields without breaking older versions.

Every event related to the audio carries `sample`: the position in the input stream, as a number of
sample frames (one sample per channel) since the decoder started. EDIScope uses it to know when the
event happened: it notes the PC time at which it wrote each part of the stream.

### `hello`: once, first line, within 5 seconds of the start

```json
{"type":"hello","name":"ediscope-wm","version":"1.0.0","protocol":1}
```

`protocol` is the version of this interface. EDIScope stops a decoder whose protocol it does not
support, and shows why.

### `status`: at least once per second

```json
{"type":"status","sample":1234567,"state":"ok","level":0.31,"polarity":1,"phase_deg":12,"drift_ppm":2.8}
```

| Field | Meaning |
|---|---|
| `state` | `searching`: not enough audio yet; `ok`: watermark present; `weak`: present but too weak for every frame to decode; `none`: no watermark found |
| `level` | watermark strength, 0 to 1 (correlation); `null` while `searching` |
| `polarity` | `1` normal, `-1` inverted audio polarity; `null` if unknown |
| `phase_deg` | phase of the watermark, -180 to 180: about 0 as embedded, about ±180 inverted polarity, anything else a phase rotation in the chain (e.g. a broadcast processor's phase rotator); `null` if unknown |
| `drift_ppm` | audio clock drift measured from the watermark, in ppm; `null` if unknown |

### `frame`: each time a watermark message is decoded and passes its checks

```json
{"type":"frame","sample":1200000,"id":34435,"id_text":"34435 (0x8683)","counter":333001,"time":"2026-12-16T13:45:44.192Z","frames":1}
```

A message carries two independently protected fields: the **ID** (with its own parity) and the **timestamp** (with its own parity). They are decoded separately, so a chain that degrades one sub-band (e.g. a notch) can leave the ID readable while the timestamp is not. A `frame` is emitted whenever the ID is decoded; `counter` and `time` are then `null` if the timestamp could not be read.

| Field | Meaning |
|---|---|
| `sample` | where the message starts in the input stream |
| `id` | the identifier carried by the watermark (integer) |
| `id_text` | how to show it |
| `counter` | the raw timestamp carried by the watermark (diagnosis); `null` if the ID was decoded but the timestamp could not be |
| `time` | the time carried by the watermark at `sample`, ISO 8601 UTC; `null` if the timestamp was not decoded, or the decoder cannot turn it into a time |
| `frames` | how many messages were combined to decode the ID (1: a single message; more for a weak watermark) |

EDIScope shows the **offset** between the PC clock and `time`: the PC time at `sample` minus `time`.
It only makes sense if the PC clock is synchronised (NTP).

### `error`: something the user should know, the decoder keeps running

```json
{"type":"error","message":"sample rate 22050 not supported"}
```

## Standard error

Free text, for diagnosis. EDIScope keeps the last lines and shows them when the decoder fails.
