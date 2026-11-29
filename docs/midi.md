# MIDI in and out (2026-11-29)

**Status: written and bench-tested in a cloud container (shim pipe logic, dashboard, root helper). Not yet run
on real MIDI hardware: the ALSA sequencer side of the bridge is untested so far.**

## How it fits together

```
 M4 5-pin MIDI / USB keyboard          host (Ubuntu)                   chroot (2002 system)
 ───────────────────────────    ─────────────────────────────    ───────────────────────────────
  ALSA sequencer ports  <───>   neuron-midi  (ALSA client     <── /var/tmp/neuron_midi_out <── shim
                                "Neuron")                     ──> /var/tmp/neuron_midi_in  ──> shim ──> engine
```

- The engine already speaks MIDI: it opens ALSA 0.9 rawmidi (`hw:0,0`), runs a thread that reads one byte at a
  time and writes MIDI out one byte at a time. It echoes the keybed's notes on
  MIDI out.
- Before this change the shim wrote MIDI out to a plain file (`neuron_midi_out.bin`, read by nothing, growing
  in the 16 MB `/var/tmp` tmpfs) and read MIDI in from a pipe that nothing created. So no MIDI either way.
- Now the shim (`shim/fakeasound_live32.c`) uses two named pipes, which `launcher/run_neuron.sh` creates at each
  start, and `launcher/neuron-midi.c` is the host end of both.

## Design choices

- **Never stall the engine.** MIDI out is opened non-blocking. No bridge, a full pipe, or a bridge that quit
  means the bytes are dropped, with a retry a second later. SIGPIPE is ignored (unless the engine set its own
  handler). Reading blocks, but only in the engine's dedicated MIDI-in thread.
- **No stale notes.** The bridge drops incoming MIDI while the engine isn't reading instead of queueing it, so a
  restarted engine doesn't get a burst of old notes.
- **ALSA sequencer, not a raw device.** Any number of interfaces and keyboards can connect, unplug and replug
  while the engine runs. An unplugged M4 already stopped the engine once (2026-11-24) because its *audio* went
  away; with the sequencer, losing a MIDI device costs nothing.
- **Auto-connect.** By default the bridge connects every hardware MIDI port both ways, at start and whenever one
  appears later. `Midi Through` is skipped.

## Settings (environment for run_neuron.sh)

| Variable | Effect |
|---|---|
| `MIDI=0` | no bridge |
| `MIDI_CONNECT=M4` | connect only ports whose `client:port` name contains `M4` (any case) |
| `MIDI_CONNECT=none` | connect nothing; patch by hand with `aconnect -l` / `aconnect` |
| `MIDI_CONF=FILE` | per-direction choice (the dashboard menus write `/etc/neuron/midi.conf`); overrides `MIDI_CONNECT` |

In PERF and DEDICATED modes the bridge runs at real-time priority (FIFO 10), the same as the audio player.

## Dashboard (the volume page, http://HOST:8080/)

The **MIDI** card, under Audio output:

- **In / Out lights** flash on each MIDI message each way, with the latest one in words ("Note C4 vel 100 ·
  ch 1", "CC 21 = 64 · ch 1"). Clock and active sensing are passed on but not shown, since they never stop.
  Source: the bridge writes counts to `/var/tmp/neuron_midi_activity` in the chroot (tmpfs), at most every
  20 ms; the relay streams them on `/ws/levels` next to the output meters. No file means the bridge isn't
  running, and the card says so.
- **MIDI in / MIDI out menus**, like the audio one: *All MIDI devices (automatic)*, *None*, or one port.
  The list comes from `/proc/asound/seq/clients` and refreshes every 3 s, so hot-plugged devices show up. The
  note under the menus shows what is actually connected right now.
- Changing a menu takes effect **at once, with no engine restart**: relay → `sudo neuron-engine set-midi in|out
  VALUE` → `/etc/neuron/midi.conf` (`in=…` / `out=…`, its own file because port names have spaces and
  `neuron.conf` is sourced as shell) → SIGHUP to the bridge (pid in `/run/neuron-midi.pid`, checked by process
  name) → it drops hardware connections it no longer wants and makes the new ones. Hand-made connections to
  software clients are left alone.
- The menus need the installed setup (the root helper), the same as the audio picker. The stick shows only the
  lights.

Tested in a cloud container: the real relay against a fake `/proc/asound/seq/clients` and a simulated activity
file, the real `neuron-engine set-midi` (conf written, bridge signalled, bad names and stale pids refused) and
the page in Chromium (lights flash, messages decode, menus and connection note, bridge-off state, no console
errors).

## Install

`sudo bash desktop/update-engine.sh` builds the bridge (installs `libasound2-dev` if needed), rebuilds the
shim, and installs both into `/opt/neuron`. Then restart the engine. The stick recipe (`stick/build-stick.sh`)
builds it too.

## Test checklist (on hardware)

1. `aconnect -l` shows client `Neuron` and that it's connected to the M4 (and any USB keyboard).
2. **MIDI in:** play an external keyboard into the M4's MIDI In → the Neuron sounds.
3. **MIDI out:** M4 MIDI Out → another synth; play the Neuron's keybed → the synth sounds.
4. Panel controls: check whether the engine sends its stick/wheel CCs out (the manual's CC table, p. 25)
   and whether it responds to incoming CCs.
5. Unplug and replug the MIDI keyboard while playing → it reconnects; the engine keeps running.
6. `MIDI_CONNECT=none`, then patch by hand with `aconnect`.
7. Dashboard: lights flash while playing; switch MIDI in to one device and back, check with `aconnect -l`
   that the connections follow without an engine restart.

## Things to watch

- **Loops / doubled notes:** the engine echoes keybed notes on MIDI out. If a connected device sends those
  notes back (a synth with MIDI thru on, or a keyboard with local control echoing), notes can double or
  loop. Fix with `MIDI_CONNECT` or by turning thru off on that device.
- **Soft thru:** not yet known whether the engine also echoes *incoming* MIDI to MIDI out.
- **SysEx:** the original system's supervisor program, not the engine, handles SysEx maintenance updates. Large SysEx through the
  bridge is passed whole, but a message over 4 KB may arrive split if the pipe is momentarily full.
- **Latency:** one extra hop (sequencer → bridge → pipe → shim). Expect well under 1 ms. Measure with
  a `tools/latency-test.py`-style loopback if it ever feels slow.
