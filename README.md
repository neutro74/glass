# Glass

Remote access to this PC from a browser tab, with sound and as little delay as the network allows. The page is
static files on a CDN; `glassd` runs on the PC, captures the screen and sound, and takes mouse and keyboard input.

## How it works

```
screen ──ext-image-copy-capture──▶ system RAM (udmabuf) ──▶ NVENC (zero-copy, pinned) ──▶ H.264 ─┐
speakers ──PipeWire monitor──▶ Opus (10 ms, low-delay) ─────────────────────────────────────────┤
                                                                                                 ▼
browser ◀── WebRTC over UDP (direct, playout delay 0) or WebSocket over HTTPS (WebCodecs) ◀── glassd
browser ──▶ mouse / keys over a data channel ──▶ Wayland virtual pointer + virtual keyboard
```

- **Capture.** Wayfire copies each new frame into a buffer that lives in ordinary RAM (a udmabuf). Nothing is sent
  while the screen is still, and the first frame comes right away.
- **Encode.** The display runs on the AMD iGPU, the encoder on the RTX 3050. NVENC reads the frame straight out of
  that RAM over PCIe (the pages are pinned with CUDA), so there is no copy and no colour conversion pass. Measured on
  this laptop at 1080p: about 3 ms to encode a frame and about 6 ms from capture to a finished packet, at 120 fps.
  Scaled resolutions go through the AMD GPU's video processor first.
- **Transport.** WebRTC is tried first: UDP, NACK retransmission, keyframes only when the browser reports loss, and the
  playout-delay extension set to zero so frames are shown the moment they decode. The audio is in its own stream so
  the browser never holds video back for lip sync. If UDP is blocked, the page switches to a WebSocket through the
  HTTPS address and decodes with WebCodecs.
- **Input.** Absolute pointer moves go over an unreliable channel (a lost move is replaced by the next one); clicks,
  keys and relative movement go over a reliable one. Keys are physical key codes, so the PC's keyboard layout applies.

`glass-bench` captures the screen for a few seconds with each encoder path and prints the timings.

## Run it

Needs Fedora's `libdatachannel-devel ffmpeg-devel libva-devel nlohmann-json-devel pipewire-devel opus-devel
wayland-devel libxkbcommon-devel mesa-libgbm-devel libdrm-devel`, an NVIDIA driver for NVENC, and a compositor with
`ext-image-copy-capture-v1`, `wlr-virtual-pointer` and `virtual-keyboard` (Wayfire, Sway, Hyprland, niri...).

```
tools/install.sh
```

That builds `glassd`, installs it to `~/.local/bin`, and runs it as a user service tied to the desktop session. It
listens on `127.0.0.1:8723`. The key is in `~/.config/glass/key` (`glassd --key` prints it).

To reach it from outside, give it a public HTTPS address. With Tailscale Funnel:

```
tailscale funnel --bg --set-path /<some-path> http://127.0.0.1:8723
```

Then open the page, enter `<machine>.<tailnet>.ts.net/<some-path>` and the key. A link of the form
`…/index.html#a=<address>&k=<key>` fills both and connects; the part after `#` never leaves the browser.

| Variable | Default | |
| --- | --- | --- |
| `GLASS_PORT` | `8723` | Port to listen on. |
| `GLASS_BIND` | `127.0.0.1` | Address to listen on. `0.0.0.0` allows `ws://` from the local network. |
| `GLASS_KEY` | from the key file | Overrides the key. |
| `GLASS_DEBUG` | unset | Logs every input event. |

Ten wrong keys within a minute lock out everyone for the rest of that minute. One device streams at a time; a new one
takes over.

## The page

`web/` is plain ES modules with no build step. `npm run serve` serves it on `http://127.0.0.1:8724/`.

- **Stream:** display, resolution, frame rate up to the panel's refresh, bitrate, encoder, transport (Auto, Direct,
  HTTPS), scaling (Fit, Fill, 1:1), stats overlay.
- **Input:** desktop or games mode (pointer lock with raw movement), local or PC-drawn cursor, scroll speed and
  direction, system keys in full screen (Keyboard Lock), clipboard on Ctrl+V.
- **Audio:** on or off, volume, Opus bitrate, buffer.
- **Info:** latency split into encode, capture-to-received and decode-to-shown; transport and path (local network,
  direct over the internet, or HTTPS); codec and decoder; this PC's hardware, load, memory, GPU temperature and
  encoder use, battery.

Hover the top edge for the bar. Shortcuts: Ctrl+Alt+Shift with M (settings), F (full screen), L (lock mouse),
S (stats), Q (disconnect).

End-to-end latency is measured, not estimated: the server stamps each frame with its capture time, the page keeps
its clock in step with the server's through pings, and compares when the frame is shown.

## Tests

`npm test` (`tools/e2e.mjs`) connects headless Chromium to a running `glassd`, checks frames and stats arrive, sends
input, and saves screenshots. Point `glassd` at a headless Wayfire (`WLR_BACKENDS=headless`) so the input lands
there and not on the desktop.
