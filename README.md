# Network Send

**Network Send** is a stereo LV2 audio effect that sends a copy of its input to
a remote output while leaving the local signal untouched. It is intended for
the master bus of a host such as Ardour: local playback continues normally,
and the same audio is streamed directly to a configured PulseAudio server
(default host `hisense`, TCP port 4713) as native-endian float32 stereo at the
project's sample rate. This bypasses the host PipeWire/PulseAudio graph, so a
48 kHz host sound device does not force a 96 kHz session through resampling.

- Plugin URI: `urn:whatamesss:lv2:network-send`
- License: MIT

## Screenshot

![Network Send UI](docs/screenshots/network-send.png)

## Signal flow

```
audio L/R in ──┬──────────────────────────────► audio L/R out (unmodified)
               │
               └─ gain / mute ─► lock-free ring ─► sender thread ─► libpulse
                                                     (configured server)
```

The audio callback only copies input to output and pushes samples into a
preallocated single-producer/single-consumer ring buffer. No network calls,
locks, allocation, or blocking operations happen on the audio thread. A
dedicated thread polls libpulse and writes interleaved stereo float32 frames
to a playback stream opened with `pa_stream_connect_playback()` and an
explicit sink name.

If the host connects the plugin on a mono channel (only the left input/output
ports, or one input side unconnected), the mono signal is used for both stereo
channels and pass-through still works.

Output gain and mute affect **only the network copy**; the pass-through output
is always identical to the input. The bundled X11 UI exposes the host and sink
fields together with gain and ring-buffer sliders, mute and auto-reconnect
toggles, connection status/warnings, and the dropout counter.

## Controls

| Control | Range | Default | Notes |
| --- | --- | --- | --- |
| `buffer_ms` | 20–2000 ms | 200 ms | Sender-side ring capacity between the audio callback and the network thread. It is not PulseMPD's remote queue buffer and not the host tunnel latency. The ring is allocated once for the maximum duration; changing this control only adjusts the usable capacity. |
| `gain_db` | -60 to +12 dB | 0 dB | Applied to the network copy before queueing. |
| `mute` | 0/1 | 0 | Mutes the network copy only. |
| `auto_reconnect` | 0/1 | 1 | Retry failed connections using backoff (500 ms doubling to 5 s). |
| `bypass` | 0/1 | 0 | Host bypass switch (`param:bypass`). When set, the network copy stops, the connection is closed, and the status becomes Disconnected; local pass-through is unaffected. |
| `connection_status` | 0–4 (output) | — | See status values below. |
| `dropout_count` | integer (output) | — | Ring overflow events since activation. |

### Connection status

| Value | Label | Meaning |
| --- | --- | --- |
| 0 | Disconnected | Sender is disabled, bypassed, or not running (before activation or after deactivation). |
| 1 | Connecting | Initial connection attempt in progress. |
| 2 | Connected | Stream is ready and receiving audio. |
| 3 | Reconnecting | Previous connection failed; waiting or retrying with backoff. |
| 4 | Error | Connection failed while automatic reconnection is disabled. |

When automatic reconnection is disabled, a failure leaves the status at
`Error` until `auto_reconnect` is enabled again or the configured sink name
changes. A sink change always triggers an immediate reconnect attempt.

### Buffer, overruns and dropout counter

The ring stores up to `buffer_ms` of stereo audio. If the sender thread falls
behind and the ring fills, the producer keeps the frames that fit and drops
the remainder of the incoming block. Each audio callback that drops at least
one frame increments `dropout_count` by one. The sender notices the overrun
and discards the stale backlog so the stream resumes at the live edge instead
of replaying old audio. When a fresh connection becomes ready, any audio
queued beforehand is also discarded so the stream starts live.

The dropout counter is reset on each activation.

## PulseAudio server and sink name

The sender connects directly to the PulseAudio server host selected in the
plugin UI. The host is stored under
`urn:whatamesss:lv2:network-send#serverAddress` in the same saved atom object
as the sink name (`urn:whatamesss:lv2:network-send#sinkName`), both keyed by
`urn:whatamesss:lv2:network-send`.

- The default host is `hisense` and TCP port 4713 is used when no port is
  given. `hisense` appears as grey placeholder text when the host field uses
  the default.
- Any host name or IP address is accepted. A plain hostname/IPv4 address uses
  TCP port 4713; `host:port`, bracketed IPv6, and full libpulse addresses such
  as `tcp:host:port` or `unix:/path` are also accepted.
- Press Enter in the UI to apply changes; the sender reconnects.
- The UI displays connection status and a warning when the host cannot be
  reached or an established connection drops and is being retried. The sender
  also logs a warning through the LV2 log feature on failed attempts.

The stream also targets a named sink. The default is empty, which selects the
configured server's default sink (`AndroidSink` on PulseMPD). Leave it empty
when connecting directly to PulseMPD; its remote server ignores the sink name
and plays through its default output at the project sample rate.
For a local PulseAudio/PipeWire tunnel, create a sink and enter its name in
the UI, for example with `module-tunnel-sink`:

```
pactl load-module module-tunnel-sink server=tcp:<host>:<port> sink_name=pulsempd_tunnel
```

Set the UI sink name to `pulsempd_tunnel` (or the name you created above).

When a host restores an empty state, both the sink name and server host reset
to their defaults.

PulseMPD currently accepts only one client at a time. Before using the direct
plugin connection, unload the host `module-tunnel-sink` (for example with
`./scripts/pulsempd-tunnel.sh --disable` on the host) so the plugin is the only
PulseMPD client.

## Building and installing

Requirements: a C11 compiler, Meson, pkg-config, and system `libpulse` and
`libX11` development files. The LV2, PulseAudio, and X11 headers needed at
build time are vendored under `vendor/` for environments without system
headers; linking still uses the system `libpulse`, `libX11`, pthreads and libm.

```sh
meson setup build
meson compile -C build
meson test -C build
```

A system-wide `meson install -C build` installs under `$prefix/$libdir/lv2/`
(`/usr/local/lib64/lv2/` by default) and usually requires root privileges.
For a normal per-user Ardour install, use the user install below instead.

### Installing for Ardour

All commands below are run from the project root and use relative paths. No
root privileges are needed for a user-local install.

After building, install the bundle into `$HOME/.lv2`, which Ardour scans
automatically:

```sh
./install-user.sh
```

The script builds the plugin first if either shared library is missing, then
copies the shared libraries and TTL files into
`$HOME/.lv2/network-send.lv2/`. The equivalent manual commands are:

```sh
mkdir -p "$HOME/.lv2/network-send.lv2"
cp network-send.lv2/manifest.ttl \
   network-send.lv2/network-send.ttl \
   network-send.lv2/network-send-ui.ttl \
   build/network-send.so \
   build/network-send-ui.so \
   "$HOME/.lv2/network-send.lv2/"
ls -l "$HOME/.lv2/network-send.lv2"
```

Alternatively, have Meson install the bundle directly into the same
directory:

```sh
meson setup build-user -Dlv2dir="$HOME/.lv2"
meson compile -C build-user
meson test -C build-user
meson install -C build-user
```

A custom compiler can be selected in the usual Meson way, e.g.
`CC=clang meson setup build`.

## Using in Ardour

1. For direct PulseMPD output, unload any host tunnel client so PulseMPD's
   single-client slot is free. For local tunnel output, create the target sink
   (default `tunnel.remote_output`) and enter its PulseAudio host/address in
   the plugin UI.
2. Install the bundle into a directory Ardour scans (for example
   `$HOME/.lv2` or the system LV2 directory) and restart Ardour.
3. Insert **Network Send** as a stereo effect on the master bus.
4. Leave the pass-through outputs routed as Ardour set them; adjust
   `gain_db`, `mute` or `buffer_ms` as needed and monitor `connection_status`
   and `dropout_count`.

Network Send can be used individually on a single channel at a time, or
inserted on multiple tracks/channels and selectively enabled (or bypassed) in
Ardour to send only the desired channels to the remote side for remote
multitracking. Bypassing/disabling an instance closes its connection and
reports Disconnected. Note that PulseMPD accepts only one client at a time, so
only one instance can be connected to it simultaneously; a PulseAudio/PipeWire
server that allows multiple clients can accept multiple instances at once,
with each instance carrying its own stereo stream.

### If Network Send does not appear in Ardour

Run the diagnostic script from the project root on the same machine and
account that runs Ardour:

```sh
./check-ardour.sh
```

It checks the installed bundle contents, `LV2_PATH`, the Ardour scan log,
hidden/favorite plugin status entries, any running Ardour process, and asks
lilv to discover `urn:whatamesss:lv2:network-send` in the current environment.

Common causes:

- Verify the installed bundle on the same machine and account that runs
  Ardour: `ls -l "$HOME/.lv2/network-send.lv2"` must show `manifest.ttl`,
  `network-send.ttl`, `network-send-ui.ttl`, `network-send.so` and
  `network-send-ui.so`. Without `network-send.ttl` the
  plugin has no name or ports and Ardour rejects it as invalid; without the
  `.so` it is listed but cannot be loaded. Re-run `./install-user.sh` if any
  file is missing. The files must be inside the `network-send.lv2/`
  subdirectory, not directly in `$HOME/.lv2/`.
- Restart Ardour, or open the Plugin Manager and use **Discover New/Updated**
  (LV2 plugins are re-scanned during plugin discovery). Searching for
  `Network Send` or `urn:whatamesss:lv2:network-send` in the Plugin Manager
  scan log should show the bundle URI.
- If `LV2_PATH` is set in the environment that launches Ardour, lilv scans
  only those paths and skips the default `$HOME/.lv2` location. This can differ
  from your interactive shell's environment when Ardour is started from a
  desktop launcher. Check the running process's environment with
  `./check-ardour.sh` (or look for `LV2_PATH` in `/proc/<pid>/environ`), not
  just `echo "$LV2_PATH"` in a terminal. Include `$HOME/.lv2` in `LV2_PATH`,
  unset `LV2_PATH`, or launch Ardour from a terminal with:

  ```sh
  LV2_PATH="$HOME/.lv2:/usr/local/lib64/lv2:/usr/lib64/lv2" ardour9
  ```

  A typical complete value is `$HOME/.lv2:/usr/local/lib64/lv2:/usr/lib64/lv2`.
- On Gentoo, the LV2 package installs `/etc/env.d/60lv2` (and therefore
  `/etc/environment.d/10-gentoo-env.conf`) with `LV2_PATH=/usr/lib64/lv2`,
  which overrides lilv's default `~/.lv2`. Adding `~/.lv2` in `~/.bashrc` only
  fixes shells, not processes started from the desktop session. For KDE
  Plasma, create `~/.config/plasma-workspace/env/lv2.sh` containing
  `export LV2_PATH="$HOME/.lv2:/usr/lib64/lv2"` and log out/in, or set it in
  the desktop launcher's `Exec=` line.

## Limitations

- The sender talks to an already running PulseAudio server at the configured
  address (`PA_CONTEXT_NOAUTOSPAWN`); it will not start a plain PulseAudio
  daemon. Enter a hostname/IP or full libpulse address in the UI.
- The audio callback assumes 64-bit atomic operations are lock-free (true on
  the usual 64-bit x86/ARM targets) to honor the hard real-time claim.
- The ring buffers the configured maximum duration in memory at instantiate
  time; 2000 ms at very high sample rates uses correspondingly more memory.
- Stream format is native-endian float32 stereo at the plugin's project
  sample rate, matching LV2 audio buffers. PulseMPD accepts it directly and
  converts to the USB DAC format; a regular PulseAudio sink may resample or
  convert it if its format differs.
- The bundled custom UI is an X11 UI (embedded by Ardour through suil). A host
  without X11 UI support still exposes the numeric control ports generically.
