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

A decoder looks for one **profile** at a time: a watermark is only found by a decoder set to the
profile it was made with. The `hello` lists the profiles the program offers, and the Watermark tab
offers them in a **Profile** list, which EDIScope passes back on the command line. The choice is
deliberate: EDIScope never tries them in turn, as searching for a profile that is not there costs as
much as finding the one that is. Until a profile is chosen, the check still passes - that is how
EDIScope learns the list - but no service is decoded.

With a decoder set, EDIScope shows what it reports:

- in the status bar, while a service plays: `WM:` and the ID, with the state as a shape and a
  colour - a check mark (watermark present), a triangle (present, but too weak to read every
  message, or audio clock drift above 100 ppm), a cross in an octagon (no watermark found, or the
  decoder failed), a pause sign (starting, searching). A click on it opens (and it is the only way
  to open it, as for the EDI margin):
- the **Watermark** window: the ID, the time it carries and the offset to the PC clock, the level
  and its history over the last 5 minutes, the drift, every message decoded, and the decoder's own
  messages (standard error).

## Process lifecycle

- EDIScope starts the decoder when a service starts playing, with the chosen profile and the audio
  format as arguments:

  ```
  <decoder> --profile <name> --rate <samples per second> --channels <channels>
  ```

- When the service, the profile, the sample rate or the number of channels changes, EDIScope stops
  the decoder and starts a new one. A decoder therefore handles one continuous audio stream, from
  start to end.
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
event happened: it notes the PC time at which it wrote each part of the stream. A decoder needs the
whole of a message before it can report one, and may need a little more audio after it, so an event
usually arrives a few seconds after the `sample` it carries. Dating events by `sample` rather than
by their arrival makes that delay harmless.

### `hello`: once, first line, within 5 seconds of the start

```json
{"type":"hello","name":"ediscope-wm","version":"2.0.0","protocol":2,"engine":"...",
 "profiles":[{"name":"first","key":1000},{"name":"second","key":1001}]}
```

`protocol` is the version of this interface. EDIScope stops a decoder whose protocol it does not
support, and shows why.

`profiles` lists what the decoder can look for, in the order it offers them: `name` is what EDIScope
passes back to `--profile`, `key` is the number identifying the profile, shown to help an operator
recognise it. The list may be empty, and two profiles may share a key. `engine` names the decoding
engine, for diagnosis; EDIScope only displays it.

A decoder prints `hello` before anything else, even when the command line is wrong - a missing or
unknown `--profile` is reported as an `error` just after it. That way EDIScope can always read the
profile list, including the first time, when it has none to ask for yet.

### `status`: at least once per second

```json
{"type":"status","sample":1234567,"state":"ok","level":0.42,"score":14.3,"drift_ppm":-1240.2}
```

| Field | Meaning |
|---|---|
| `state` | `searching`: not enough audio examined yet to say anything; `ok`: watermark present and being read; `weak`: present, but messages are being missed or only half read; `none`: no watermark found |
| `level` | watermark strength, 0 to 1; `null` when nothing has been read. 0 means "only just detectable", not "absent": a decoder reports no message at all below its own threshold |
| `score` | the decoder's own strength measure behind `level`, on whatever scale it uses, for diagnosis; `null` when unknown |
| `drift_ppm` | audio clock drift measured from the watermark, in ppm; `null` if unknown |

`state` describes the audio the decoder has finished examining, which stops short of the audio it
has received. Expect `searching` for several seconds at the start, and a `none` to take about as
long to appear as the first `ok` would have.

### `frame`: each time a watermark message is decoded and passes its checks

```json
{"type":"frame","sample":1200000,"id":34435,"id_text":"34435 (0x8683)","counter":333001,
 "time":"2026-12-16T13:45:44.192Z","frames":1,"score":14.3,"symbol_ppm":0}
```

A message carries two independently protected fields: the **ID** (with its own parity) and the
**timestamp** (with its own parity). They are decoded separately, so a chain that degrades one
sub-band (e.g. a notch) can leave the ID readable while the timestamp is not. A `frame` is emitted
whenever the ID is decoded; `counter` and `time` are then `null` if the timestamp could not be read.
A message whose ID could not be read is not reported as a `frame`: it shows in `state` as `weak`.

| Field | Meaning |
|---|---|
| `sample` | where the message starts in the input stream |
| `id` | the identifier carried by the watermark (integer) |
| `id_text` | how to show it |
| `counter` | the raw timestamp carried by the watermark (diagnosis); `null` if the ID was decoded but the timestamp could not be |
| `time` | the time carried by the watermark at `sample`, ISO 8601 UTC; `null` if the timestamp was not decoded, or the decoder cannot turn it into a time |
| `frames` | how many messages were combined to decode the ID (1: a single message; more for a decoder that combines them) |
| `score` | the decoder's strength measure for this message, same scale as `status.score`; optional |
| `symbol_ppm` | the symbol rate this message was read at, against nominal, in ppm; optional, and coarser than `status.drift_ppm` |

EDIScope shows the **offset** between the PC clock and `time`: the PC time at `sample` minus `time`.
It only makes sense if the PC clock is synchronised (NTP).

### `error`: something the user should know, the decoder keeps running

```json
{"type":"error","message":"sample rate 22050 not supported"}
```

An `error` sent before any audio has been decoded - a missing profile, an unsupported sample rate -
is usually followed by the decoder exiting.

## Standard error

Free text, for diagnosis. EDIScope keeps the last lines and shows them when the decoder fails.

## Changes from protocol 1

- `hello` gains `profiles` and `engine`; the decoder is started with `--profile <name>`.
- `status` loses `polarity` and `phase_deg`, and gains `score`. `level` is no longer required to be
  a correlation coefficient, only a 0-to-1 strength.
- `frame` gains the optional `score` and `symbol_ppm`.
- `state` now describes the audio examined rather than the audio received, so `searching` lasts
  longer at the start.
