# Network Send

**Network Send** is a stereo LV2 effect that sends a copy of its audio to a
remote PulseAudio server while leaving the local signal unchanged. It is
designed for a host such as Ardour: local playback continues normally, and the
same audio is sent directly to the configured server (default `hisense`, port
`4713`) as float32 stereo at the project sample rate. This bypasses the host's
PipeWire/PulseAudio graph, so a 48 kHz local device does not force resampling
of a 96 kHz session.

- Plugin URI: `urn:whatamesss:lv2:network-send`
- License: MIT

## Screenshot

![Network Send UI](docs/screenshots/network-send.png)

## How it works

```
audio L/R in ──┬──────────────────────────────► audio L/R out (unchanged)
               │
               └─ gain / mute ─► ring buffer ─► sender thread ─► libpulse
                                                 (configured server)
```

The audio thread copies input to output and queues the network copy in a
preallocated lock-free ring buffer. A background thread owns the libpulse
playback stream; no network calls or allocation happen on the audio thread.

Gain and mute affect only the network copy. On a mono host connection, the
mono signal is used for both stereo channels and pass-through still works.

## Controls

| Control | Range | Default | Notes |
| --- | --- | --- | --- |
| `buffer_ms` | 20–2000 ms | 200 ms | Ring capacity between audio callback and sender thread. |
| `gain_db` | -60 to +12 dB | 0 dB | Applied to the network copy only. |
| `mute` | 0/1 | 0 | Mutes the network copy only. |
| `auto_reconnect` | 0/1 | 1 | Retry failed connections with 500 ms to 5 s backoff. |
| `bypass` | 0/1 | 0 | Stops network copy, closes the connection, reports Disconnected. |
| `connection_status` | 0–4 (output) | — | See below. |
| `dropout_count` | integer (output) | — | Ring overflow events since activation. |

### Connection status

| Value | Label | Meaning |
| --- | --- | --- |
| 0 | Disconnected | Disabled, bypassed, or not running. |
| 1 | Connecting | Initial connection in progress. |
| 2 | Connected | Stream ready and receiving audio. |
| 3 | Reconnecting | Connection failed or dropped; retrying with backoff. |
| 4 | Error | Failed while `auto_reconnect` is disabled. |

With `auto_reconnect` off, a failure stays at `Error` until reconnection is
re-enabled or the sink name changes. A sink change triggers an immediate
reconnect.

### Buffer and dropouts

If the sender thread falls behind and the ring fills, the newest block is
partially dropped and `dropout_count` increments once per callback that lost
frames. The sender discards the stale backlog and resumes at the live edge.
Audio queued before a new connection is also discarded so playback starts
live. `dropout_count` resets on activation.

## PulseAudio server and sink

The UI fields configure the server host and sink name. Press **Enter** to
apply changes; the sender reconnects.

- Default host: `hisense` on TCP port `4713` (shown as a grey placeholder).
- Accepted values: hostname, IPv4 address, `host:port`, IPv6 literal (for
  example `[::1]:4714`, `[::1]`, or `::1`; these are connected with `tcp6:`
  because libpulse's `tcp:` is IPv4-only), or a full libpulse address such as
  `tcp:host:port`, `tcp6:[::1]:4714`, or `unix:/path`.
- Default sink is empty, selecting the server's default sink (`AndroidSink` on
  PulseMPD). Leave it empty when connecting directly to PulseMPD.
- For a local PulseAudio/PipeWire tunnel, create a sink first, e.g.:

  ```sh
  pactl load-module module-tunnel-sink server=tcp:<host>:<port> sink_name=pulsempd_tunnel
  ```

  Then enter `pulsempd_tunnel` as the sink name in the UI.

Server and sink are saved with the plugin state; empty state resets them to
their defaults.

PulseMPD accepts only one client at a time. When connecting directly, unload
the host `module-tunnel-sink` first (for example
`./scripts/pulsempd-tunnel.sh --disable` on the host).

## Building and installing

Requirements: C11 compiler, Meson, pkg-config, and system `libpulse` and
`libX11` development files. Required headers are vendored under `vendor/`.

```sh
meson setup build
meson compile -C build
meson test -C build
```

System-wide `meson install -C build` installs under `$prefix/$libdir/lv2/` and
usually needs root. For a normal user install, run:

```sh
./install-user.sh
```

This builds the plugin if needed, refuses to overwrite files while Ardour is
running, and installs the bundle to `$HOME/.lv2/network-send.lv2/`.

Manual/alternate installs copy `manifest.ttl`, `network-send.ttl`,
`network-send-ui.ttl`, `build/network-send.so`, and
`build/network-send-ui.so` into `$HOME/.lv2/network-send.lv2/`, or use:

```sh
meson setup build-user -Dlv2dir="$HOME/.lv2"
meson compile -C build-user && meson test -C build-user
meson install -C build-user
```

## Using in Ardour

1. For direct PulseMPD output, unload any host tunnel client. For a local
   tunnel, create the sink and enter its server/sink in the plugin UI.
2. Install the bundle and restart Ardour.
3. Insert **Network Send** on the master bus or a channel; leave the
   pass-through routing unchanged.
4. Adjust `gain_db`, `mute`, or `buffer_ms` and monitor `connection_status`
   and `dropout_count`.

Use Network Send on one channel at a time, or enable/bypass individual
channel instances going to the master in Ardour to send selected channels for
remote multitracking.
Bypassing or disabling an instance closes its connection and shows Disconnected.
PulseMPD allows one client at a time; servers that allow multiple clients can
accept multiple instances, each with its own stereo stream.

### Plugin not appearing in Ardour

Run:

```sh
./check-ardour.sh
```

It checks the installed bundle, `LV2_PATH`, Ardour scan logs and running
processes, and verifies lilv discovery.

Common fixes:

- Ensure the five bundle files are inside `$HOME/.lv2/network-send.lv2/`, not
  directly in `~/.lv2/`. Re-run `./install-user.sh` if anything is missing.
- Restart Ardour or use **Discover New/Updated** in the Plugin Manager.
- If `LV2_PATH` is set for the Ardour process, it must include `$HOME/.lv2`.
  Desktop-launched Ardour may not share your shell environment. Check with
  `./check-ardour.sh`, or launch with:

  ```sh
  LV2_PATH="$HOME/.lv2:/usr/local/lib64/lv2:/usr/lib64/lv2" ardour9
  ```

- On Gentoo, `/etc/env.d/60lv2` sets `LV2_PATH=/usr/lib64/lv2`. For KDE Plasma,
  create `~/.config/plasma-workspace/env/lv2.sh` with
  `export LV2_PATH="$HOME/.lv2:/usr/lib64/lv2"` and log out/in.

## Limitations

- Connects to an already running PulseAudio server (`PA_CONTEXT_NOAUTOSPAWN`);
  it will not start a daemon.
- Assumes 64-bit atomic operations are lock-free (typical on 64-bit x86/ARM).
- The full maximum ring size is allocated at instantiate time.
- Stream format is native-endian float32 stereo at project sample rate;
  PulseMPD converts it to USB DAC format. Other servers may resample or
  convert.
- The custom UI is X11 (embedded by Ardour via suil). Hosts without X11 UI
  support still expose the control ports generically.
