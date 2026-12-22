# Network Send

**Network Send** is a stereo LV2 audio effect that sends a copy of its input to
a remote output while leaving the local signal untouched. It is intended for
the master bus of a host such as Ardour: local playback continues normally,
and the same audio is streamed to a PipeWire/PulseAudio ready sink (by default
`tunnel.remote_output`, such as a `module-tunnel-sink` pointing at a remote
speaker or MPD/PulseMPD endpoint).

- Plugin URI: `urn:whatamesss:lv2:network-send`
- License: MIT

## Signal flow

```
audio L/R in ──┬──────────────────────────────► audio L/R out (unmodified)
               │
               └─ gain / mute ─► lock-free ring ─► sender thread ─► libpulse
                                                     (PipeWire/PulseAudio)
```

The audio callback only copies input to output and pushes samples into a
preallocated single-producer/single-consumer ring buffer. No network calls,
locks, allocation, or blocking operations happen on the audio thread. A
dedicated thread polls libpulse and writes interleaved stereo float32 frames
to a playback stream opened with `pa_stream_connect_playback()` and an
explicit sink name.

Output gain and mute affect **only the network copy**; the pass-through output
is always identical to the input.

## Controls

| Control | Range | Default | Notes |
| --- | --- | --- | --- |
| `buffer_ms` | 20–2000 ms | 200 ms | Effective ring capacity. The ring is allocated once for the maximum duration; changing this control only adjusts the usable capacity. |
| `gain_db` | -60 to +12 dB | 0 dB | Applied to the network copy before queueing. |
| `mute` | 0/1 | 0 | Mutes the network copy only. |
| `auto_reconnect` | 0/1 | 1 | Retry failed connections using backoff (500 ms doubling to 5 s). |
| `connection_status` | 0–4 (output) | — | See status values below. |
| `dropout_count` | integer (output) | — | Ring overflow events since activation. |

### Connection status

| Value | Label | Meaning |
| --- | --- | --- |
| 0 | Disconnected | Sender thread is not running (before activation or after deactivation). |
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

## Sink name

The stream targets a named sink; the default is `tunnel.remote_output`. The
name is plugin state (LV2 State interface), stored under the key
`urn:whatamesss:lv2:network-send#sinkName` in a saved atom object keyed by
`urn:whatamesss:lv2:network-send`. When a host restores an empty state, the
sink name resets to the default. The plugin has no dedicated UI or sink-name
control port.

Create the sink before enabling the plugin, for example with
`module-tunnel-sink` on PulseAudio or PipeWire's pulse compatibility layer:

```
pactl load-module module-tunnel-sink server=tcp:<host>:<port> sink_name=tunnel.remote_output
```

(For PulseMPD, `<host>:<port>` is the TCP PulseAudio endpoint, default port
4713.)

## Building and installing

Requirements: a C11 compiler, Meson, pkg-config, and system `libpulse`
development files. The LV2 and PulseAudio headers needed at build time are
vendored under `vendor/` for environments without system headers; linking
still uses the system `libpulse`, pthreads and libm.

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

The script builds the plugin first if `build/network-send.so` is missing, then
copies the shared library and both TTL files into
`$HOME/.lv2/network-send.lv2/`. The equivalent manual commands are:

```sh
mkdir -p "$HOME/.lv2/network-send.lv2"
cp network-send.lv2/manifest.ttl \
   network-send.lv2/network-send.ttl \
   build/network-send.so \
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

1. Create the target sink (default `tunnel.remote_output`) on the local
   PipeWire/PulseAudio server.
2. Install the bundle into a directory Ardour scans (for example
   `$HOME/.lv2` or the system LV2 directory) and restart Ardour.
3. Insert **Network Send** as a stereo effect on the master bus.
4. Leave the pass-through outputs routed as Ardour set them; adjust
   `gain_db`, `mute` or `buffer_ms` as needed and monitor `connection_status`
   and `dropout_count`.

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
  `network-send.ttl` and `network-send.so`. Without `network-send.ttl` the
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

- The sender talks to an already running local PipeWire/PulseAudio server
  (`PA_CONTEXT_NOAUTOSPAWN`); it will not start a plain PulseAudio daemon.
- The audio callback assumes 64-bit atomic operations are lock-free (true on
  the usual 64-bit x86/ARM targets) to honor the hard real-time claim.
- The ring buffers the configured maximum duration in memory at instantiate
  time; 2000 ms at very high sample rates uses correspondingly more memory.
- Stream format is fixed to native-endian float32 stereo at the plugin's
  sample rate; the server converts if its sink uses another format.
- The plugin has no graphical UI; hosts expose the control ports generically.
