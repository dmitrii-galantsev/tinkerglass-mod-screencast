# Screen Cast

The drone's video on a PC, over USB or the network (Wi-Fi, through the Network mod), from one of two sources:

- **liveview** (default): the stream the goggles already encode for the phone app: the drone's
  video composited with the OSD, H.264 1920x1080, taken from DJI's media data service and
  forwarded unchanged. Nothing is captured or encoded by us. If it cannot start (other firmware,
  no frames within 4 s), the PC shows why.
- **drone**: the camera picture alone, without OSD, menus or picture-in-picture, as raw NV12
  frames (1440x1080 from the O3 and O4 air units; the size is whatever the decoder produces). The goggles
  decode the radio stream for the display; the bridge takes the decoded frames from that
  decoder's media data channel (`zv900_liveview_pigeon_chn`; `liveview_wlvdec_chn` gave no
  frames). There is no encoder in this path, so it is raw: the source runs at about 50 fps, which
  USB 2.0 cannot carry at full size (about 10 fps, 170 to 190 Mbit/s); the default 720x540 at 30 fps
  is about 125 Mbit/s and arrives with about 30 ms of delay. The bridge keeps only the newest
  frame when the PC is behind.

## Use

```sh
tg screencast                       # the liveview in an ffplay window (needs ffmpeg)
tg screencast --source=drone        # the camera picture, no OSD, raw NV12 in ffplay
tg screencast --source=drone --scale=1 --fps=10   # 1440x1080, what USB 2.0 carries of it
tg screencast --source=drone --out=cam.nv12       # record; play with: ffplay -f rawvideo -pixel_format nv12 -video_size 720x540 cam.nv12
tg screencast --tcp=7878            # serve 127.0.0.1:7878 to players (OBS, ffplay)
tg screencast --out=lv.h264         # record; play with: ffplay -f h264 lv.h264
tg screencast --stdout | ffmpeg -f h264 -i - -c copy lv.mp4
```

Or the Screen Cast panel in the web app (format "H.264 liveview", the default; "Drone camera"
is shown with a canvas conversion of the NV12 frames). The liveview decodes with WebCodecs, so
it needs a browser that has them, e.g. Chrome or Edge, and says so when it does not. Both start
the bridge through the control link (control 0), so the goggles must be in the tinkerglass USB
mode with the mods running; ADB is not needed. On the goggles, More → tinkerglass → Mods → Screen Cast
opens its page; OK on its **Screen Cast** switch starts the bridge too: a PC then has 30 s to connect.

`--tcp` listens on 127.0.0.1 only, but every program and every user account on this computer
that connects to the port gets the video; on a shared computer use ffplay, `--out` or `--stdout`.

`--source=drone` takes `--scale` (1: 1440x1080, 2: 720x540, the default, 4: 360x270) and `--fps`
(default 30, 1 to `limits.screencast_fps_max`, at most the source's rate). `--fps` is an average:
any N/fps seconds carry at most N+1 frames, and from the source's 20 ms grid the gaps between
frames vary (at 30 fps about 20 or 40 ms). The bridge answers
INFO only after the first frame is in, so it carries the real size, and ends the session with
"no video within 3 s" when neither channel delivers (drone off, no link).

`--source=liveview` takes neither: the stream has the size and rate the goggles encode it at,
and `tg screencast` refuses `--scale` and `--fps` with it. It is a
plain H.264 stream (High profile, IDR every 30 frames, SPS/PPS in front of every IDR), so any
player takes it; the first frame the PC gets is an IDR frame. The PC sees no gap inside a GOP:
when it reads too slowly the bridge drops what is queued and resumes at the next IDR frame
(under a second) instead of sending broken pictures.

The PC sends its source and frame settings in HELO. The goggles store only the network listener settings below.

## Stream health

Every second the bridge sends a `STAT` record (frames the source made, sent and dropped, queue
depth, bytes, smallest and largest frame, key frames, mean delay from a frame's stamp to the end
of its socket write, longest such write). On USB this is the pump's socket, before its buffered
endpoint write; on TCP it is the client socket, not delivery to the PC. The PC adds frames received
and shown, Mbit/s of video and of all reads, frame sizes, key-frame interval, frames its decoder
skipped, the decoder queue, and a latency estimate (the bridge's stamp to the picture on the
page; the offset between the two clocks comes from PING/PONG round trips, the shortest one
wins; the encoder's own delay and the display's are not included). The panel shows it with two
sparklines and one of five states: connecting, waiting (for a key frame), live, stalled (no
frame for 1 s), ended (with the reason). `tg screencast` prints the same as one line every 5 s.
The logic is [web/health.ts](web/health.ts), tested in `test/health.test.ts`; `test/cast.test.ts`
runs a whole session against a recorded stream (`web/replay.ts`), which is also what the web
app's `?demo=cast` plays (docs/dev.md).

## Encoder settings

None. The liveview's bitrate (20 Mbit/s cap), key-frame interval (30), frame rate and size are
DJI's encoder's (VC8000E in `dji_media_server`), configured when its pipeline starts. The
encoder component can change its bitrate and IDR period while running, but only its owner, inside
`dji_media_server`, can ask it: no binder, DUML or property interface reaches it from another
process, and changing the pipeline file is a write to `/system`. This mod offers no control for
them rather than a fake one.

## How it works

- **The bridge** connects only once a PC has said HELO and disconnects when the PC goes. It
  takes the USB video interface through `device/lib/usbvideo` (shared with PC Display), which
  holds `run/video.lock`: one program at a time. A newer Screen Cast bridge replaces an older
  one: it signals the holder through a pidfd, only after checking that the pid and start time
  written in the lock name a live process running the Screen Cast bridge binary, so a stale or
  reused pid is never signalled. On a kernel without pidfds (before 5.3) it signals nothing and
  exits with "close it first". A holder that has not written its name yet (or whose text in the
  lock is still a dead holder's) gets a second to write it. While PC Display has the interface the
  bridge exits with "the USB video interface is in use by pcdisplay (pid N, start T): close it
  first", and the PC shows that line. A bridge that cannot write its `ready` marker gives the
  interface back and exits at once.
- **The liveview source** (`bridge/liveview.c`) subscribes to the media data channel of the phone
  app's liveview (`zv900_app_liveview_chn`, registration values under `liveview` in
  `contract/device.json`) through DJI's own client libraries, loaded at run time from
  `/system/lib64`. `dji_media_server` already encodes that stream whenever the liveview runs, so
  there is no toggle and no cost to it when nobody listens; the bridge subscribes only once a PC
  has said HELO and unsubscribes when it leaves. It reads, never writes: no file of DJI's is
  touched, the pipeline is not restarted, and the phone-app share is not switched. The library
  may refuse or change on another firmware: the session then ends with the reason (library or
  symbol missing, channel unavailable, service died).
- **The drone source** (`bridge/drone.c`, registration under `liveview_clean`; the shared client loading is
  `bridge/mdc.c`) subscribes like the liveview source but to a channel of `duss_frame_buffer`s. It
  maps each frame, copies the planes out (every `--scale`th pixel, at `--fps` on average) and
  unmaps inside the callback, because the library releases the buffer when the callback returns.
  It tries `liveview_wlvdec_chn` and then `zv900_liveview_pigeon_chn`, 3 s each, and logs the first
  frame's format, size, strides and plane count to the bridge log. The session ends with the
  reason on a missing library or symbol, an unavailable channel, no frame (no link), a changed
  frame size, or the service dying.
- **Home**: the bridge writes `status` in its run directory ([docs/mods.md](https://github.com/tinkerglass-org/tinkerglass/blob/main/docs/mods.md),
  Home) while it runs: starting (amber), waiting for a PC on USB or a viewer on the network's
  address and port (blue), casting (green, with the stream format beside each viewer). It removes the file when it exits; the switch
  on its page is on while the file's `pid` lives.

## Several viewers

A network bridge serves its viewers from one process and one subscription: each TCP connection
gets a thread from `client_slots` (8) and reads the frames from a shared ring of reference-counted
frames (`bridge/fanout.c`). `viewers_max` network viewers (4) watch at once, and a USB PC is one
more. A slow viewer jumps to the next key frame alone, counted in its own `dropped`; the source
stays open `linger_ms` (2 s) after the last viewer leaves, so a reconnecting page does not
resubscribe, and a new viewer starts at the next key frame. Every bridge, also one that serves only
USB, watches its run directory for request files (`run/screencast/req-<writer>-<pid>-<n>`, one line
`usb` or `net`, taken by renaming it away; one older than a minute is ignored). `usb` takes the
video interface (never from PC Display: the log names the holder), waits `first_client_s` for a
HELO, serves that PC as one more viewer without ending the others, and gives the interface back
when it leaves; `net` starts serving the network link (the log says why when it is not up). A
bridge with no network ends with its USB PC; one that serves the network stays. `bridge.lock` says
`usb`, `net` or `usb+net`. A stop, or the link going, gives every viewer a `DONE` within `stop_ms`
(2 s), after which no thread or descriptor of the bridge is left. Listeners for other transports
(the HTTP viewer page) come from `bridge_listen` (`bridge/bridge.h`): bound on the link's address
by the same loop, moved on a config change, closed with the link, their connections served from the
same `client_slots`. The `status` file lists every viewer (`viewer=<address>\t<format> <USB|TCP|web>`)
and its `value` is `USB`, `LAN` or `USB + LAN`. One source at a time: a drone (NV12) viewer is
refused while the liveview runs and the other way round. NV12 viewers share one shape (the first
fixes scale and fps, `nv12_viewers_max` 2). A new viewer is refused below `mem_floor_mb` (32 MB)
of `MemAvailable`.

## Over the network

The link is the [Network mod](../network/README.md)'s (Screen Cast requires it: a build or install
of Screen Cast carries it), and the Network switch is the only thing that turns it on: switch Network
on first (More → tinkerglass → Mods → Network, then OK on the switch at the top of its page; its Mode
setting picks hotspot or join), then the Screen Cast switch on its own page.
Screen Cast never starts a link and has no setting for one. When the link is up or coming up, the
menu entry reads `network status` (waiting while the link is starting) and serves the same
protocol as over USB (the wire format below, no new records) on TCP port `port` (47800) of the
link's address instead of the USB interface. With the Network switch off, the menu entry streams over
USB. Choosing the menu entry again stops the bridge (a watching PC gets DONE); the link stays up for
you to switch off. When the Network mod no longer holds that link (taken down, replaced, or
given up to DJI's own Wi-Fi, which may keep the address), the bridge closes its listeners and
ends the session. After 30 minutes without a casting PC or a discovery request on the link the
bridge exits. A tap in the menu serves the network; a launch request (`tg screencast` without
`--host` or `--discover`, the panel, `tg dev open`) starts the bridge for USB, unless it carries an
argument: `--network` serves the network link and fails, without falling back to USB, when the link
is not up; `--stop` only stops a running bridge. The panel and `tg screencast` launch without
replacing: when a bridge already runs they write a `usb` request file for it instead, and `tg
screencast --serve` writes `net` to a running bridge (its USB viewer stays). A launch that does
replace (an older host) still takes over a running bridge, as before, and ends its viewers.
`tg screencast --serve` and `--stop` send those requests over ADB, so a cast can be started and
ended from a script:

```sh
tg network --mode=hotspot --ap_psk='a long passphrase'  # or --mode=join --ssid=home --psk='…'
# on the goggles: More → tinkerglass → Mods → Network on, then Mods → Screen Cast on; on the PC:
tg screencast --host=192.168.4.1                    # hotspot, once the PC has joined the hotspot
tg screencast --discover                            # hotspot or join: finds the goggles
tg screencast --serve                               # start the network cast from the PC (ADB), instead of the switch on its page
tg screencast --stop                                # end it (a watching PC gets DONE; the link stays up)
```

A web page cannot play the TCP stream (a browser opens no raw TCP or UDP connections):
`tg screencast` receives it (ffplay, `--tcp` for OBS, `--out` to record). The standalone
Screen Cast panel watches over USB or the bridge's HTTP stream, and browsers use the HTTP stream
("Phones in the browser" below).

- **In a browser** (`bridge/http.c`, port `http_port`, 47802, on the link's address): the bridge
  answers read-only HTTP, one request per connection. `GET /` is the viewer page
  (`assets/viewer.html`), `GET /api/cast` and `GET /api/ping?t=` are JSON, `GET
  /cast/stream?nonce=` is the wire stream above and `GET /cast/live.h264` is the stream as raw
  Annex B for ffplay, VLC or OBS, from the next key frame. HTTP viewers count toward
  `viewers_max` and appear in the status file as `web`. Every answer requires `Host` to be the
  link's address (else `421`), accepts only `GET` (`405`) but for the audience pick below, answers `404` for other paths, and
  drops a head over `http_head_bytes` (2048) or slower than `http_head_ms` (2 s). CORS is echoed
  only for `https://` origins and `http://localhost` / `http://127.0.0.1`. While the listener is
  bound the bridge writes `run/screencast/portal` (the port it really is bound to) for the captive
  portal and removes it when the listener closes. Home's waiting line is `http://<address> or tg
  screencast --discover`, with `:<http_port>` unless the Network mod reports `portal=`.

Changing `port`, `discovery`, `discovery_port` or `http_port` while serving updates the listeners without
restarting the session or interrupting a connected viewer; `run/screencast/portal` follows the HTTP port.
The panel saves a port only when it is
one (1 to 65535); an empty value is the default, and any other value set with `tg config` that is not a
port is logged and the default is used. A stopped bridge stays stopped. If a requested port cannot bind, the old listener stays
active and the bridge logs the reason; choose a free port instead.

- **Discovery**: while `discovery` is on the bridge answers a UDP datagram `TGD?` on `discovery_port`
  (47801) with `TGD! <ipv4> <port>\n`, the address and port of its TCP listener. Only requests on the
  Network link's interface and address get a reply. If that address disappears, restart Screen Cast
  on the new link. The PC sends its request to the directed broadcast of each interface and to the
  hotspot address (192.168.4.1) every 250 ms. In `join` mode the goggles' Wi-Fi chip (`sprdwl`) sleeps between frames
  addressed to it and then drops broadcasts (`iw ... set power_save off` does not change that; on
  hardware an idle bridge received nothing for over a minute while unicast still worked). So after
  1 s without an answer the PC sends the request to each address of its networks of up to 1024
  addresses (/22), nearest to its own first, 160 a second; a frame to the goggles' own address
  wakes the chip. That takes up to about 9 s on a /22; `--host=ADDRESS` skips it. A
  `discovery_port` other than 47801 needs `--discover --discovery-port=PORT`. The PC takes only a
  reply whose address is the one it came from, so a responder cannot point it at another host.
- **Raw NV12 is limited**: 720x540 at 30 fps is about 125 Mbit/s, which Wi-Fi 4 does not carry.
  Over the network the bridge refuses `--scale=1` and `--scale=2` with "NV12 over the network
  needs --scale=4" (360x270, about 31 Mbit/s). The H.264 liveview (20 Mbit/s at most) is the default.
- **Security**: the stream has no authentication or encryption: anyone on the network can watch.
  Change the hotspot's default password, or use `join` on a network you trust. The TCP listener is
  bound to the link's address. The UDP discovery socket is bound to every address (a directed
  broadcast reaches no other), but it answers only requests that arrive on the link's interface and
  address; `discovery=0` closes it.
- Host tests: `test/net.test.ts` (discovery and the listener), `test/net_client.test.ts` (the PC
  side), `test/net_ask.test.ts` (reading the Network mod's link with `network status`, against its program); `test/bridge.test.ts` covers `--network` and `--stop`, `host/cli/test/serve.test.ts` the CLI side.

## The analog picture

With Analog FPV showing a picture, a browser gets that picture instead of the goggles' screen:
`GET /cast/stream?src=auto` (the viewer page asks for it) joins the **analog** source when the Analog
mod publishes one, and the liveview otherwise; `src=analog` asks only for it, `src=h264` (and no `src`,
for older pages) only for the liveview. The source is the decoded field the Analog mod hands over in a
shared-memory ring (its contract's `cast`; ours is `analog_api`), without DJI's UI, the HUD or menus,
at 640x480 (4:3) or 640x360 (16:9), as baseline JPEG frames (`bridge/jpeg.c`; INFO `pixfmt` 3).

- **Why**: the liveview is 1920x1080 H.264 at 14 to 19 Mbit/s, which a weak 2.4 GHz link cannot
  carry; the page then plays a slideshow seconds behind. Every JPEG frame stands alone, so a frame lost
  to the link costs one frame, never the picture until the next key frame.
- **Rate** (`bridge/rate.c`, contract `jpeg`): the bitrate starts at `start_kbps`, falls by a fifth when
  a viewer's link queues (a frame dropped on a full socket, or the round trip above its best of the last
  `rtt_window_ms` by more than `rtt_slack_ms` or `rtt_var_mult` times its variation) and climbs back while it stays calm, between `min_kbps` and `max_kbps`. Quality follows it; a
  grainy picture that does not fit at `quality_floor` goes to half size (which also averages grain away),
  and one that does not fit there either, such as snow, loses frames instead of shape. Snow therefore
  shows, at a few to ten frames a second, never above the bitrate. The best round trip ages: one kept
  for good read a longer path (a viewer walking away) as queueing and cut to `min_kbps`; in a simulation
  of a link that drops from loopback to 3 Mbit/s with 100 ms and jitter, JPEG now holds about 28 fps and
  1.7 Mbit/s there instead of 13 fps at 0.55 Mbit/s.
- **Sending**: an analog viewer gets the newest frame once the last one is nearly out of its socket
  (`TCP_NOTSENT_LOWAT`), so a slow link drops frames rather than queueing them.
- **Browser**: frames are decoded with `createImageBitmap` and drawn on a canvas at the stream's size
  (`web/jpeg.ts`), which needs neither MediaSource nor WebCodecs and so works on the plain-HTTP page; the
  status line shows the frames shown a second and the Mbit/s.
- **Cost**: frames are encoded on the goggles' JPEG core (VC8000EJ, through DJI's `lib_vc_encoder.so`) by
  `screencast_jpeghw`, a helper process beside the bridge (`bridge/hwjpeg_helper.c`): DJI's HAL and
  library never load into the bridge, and a helper that does not start or answer within
  `hardware_timeout_ms` is stopped and the frames go to the CPU encoder (`bridge/jpeg.c`, NEON). Both run at
  nice 10 beside the decoder's real-time threads. Measured on the goggles per 640x480 frame: hardware about
  0.6 ms of CPU and 1.6 ms in all, CPU encoder 4 to 7 ms.
- **H.264** (`bridge/encoder.h`, an encoder with `independent` 0): the same source can publish H.264 from the
  goggles' H.264 core, a second session beside DJI's liveview (measured on the goggles: 640x480 at 30 fps,
  1.5 Mbit/s, about 5 ms from frame to access unit, the liveview's frame rate and drops unchanged). The
  viewers join a source (liveview, drone, analog) and get its encoder's format; `/api/cast`'s `picture`
  says which. Every frame of it is encoded and the encoder holds rate.c's bitrate, which follows the
  links as for JPEG; a key frame every half second bounds what a lost frame costs, since a viewer whose
  socket is full drops the frame and resumes at the next key frame (as the liveview's viewers do, at the
  liveview's one a second). In the browser it plays like the liveview: WebCodecs where the page is a
  secure context, else MediaSource with one frame per fragment for pictures up to 1280x720.
  The encoder runs in `screencast_h264hw` (`bridge/venc.c`), which owns the session: when it ends, also
  by SIGKILL, the kernel frees the core for DJI. One that fails ends the source; the next source starts
  another, up to `h264.tries` per bridge run.
- **Which codec**: `/cast/stream?codec=jpeg|h264` (JPEG when absent); `/api/cast`'s `codec` says what
  viewers get. Pages with WebCodecs ask for H.264. The plain-HTTP page starts with JPEG, which plays with
  less delay than MediaSource adds, and asks for H.264 for the rest of its session once the source offered
  `h264.switch_fps` frames per second for `h264.switch_ms` and fewer reached it (a slow picture such as
  snow does not count). A viewer that asks for H.264 ends a JPEG analog source with `h264.switch_why`;
  its viewers come back at once and get H.264. A source that was asked for H.264 and runs JPEG is never
  restarted, so it cannot flap. The page's corner shows the codec and rate.
- **Picks and 60 fps**: a gear by the readout sets Codec (Auto, JPEG, H.264) and Frame rate (30, 60),
  kept per page. A picked codec is sent with `pick=1` and moves the source to it, unless another viewer
  picked the running codec first. The analog source runs at the highest rate a viewer asked (`fps=30|60`,
  60 from the page); at 60 Analog publishes every field, each at its own height. JPEG viewers that asked
  30 get every second frame. An unpicked 60 falls back to 30 for the page's session when its JPEG link
  delivers fewer than `jpeg.fps_fallback` frames for `h264.switch_ms`; H.264 keeps its bitrate at 60
  (half a second between key frames, `h264.key_ms`).

## Audience

With the Analog mod's Audience view running (its tile mosaic is the analog picture, a 640x480 frame), the
bridge lists the tiles and lets a browser pick one (`bridge/audience.c`, contract `audience_api`).

- `GET /cast/audience`: `200` with `{"tiles":[{"slot":0,"band":"R","ch":1,"mhz":5658,"state":"live","dbm":-52,"age_ms":140}],"selected":2}`
  read from `run/analog/audience.status` (state is `live`, `stale` or `none`); `404` when the file is absent,
  older than `stale_ms` (5 s: a child that died leaves it behind), or not what the Analog mod's contract describes.
  No thread and no cache: every request reads the file.
- `POST /cast/audience/pick?slot=N`: sends `pick N` on `run/analog/audience.sock` (the memfd greeting the child
  sends on connect is taken and dropped) and answers `204`; `400` for a slot that is not one of the tiles now
  listed, `404` with no audience, `503` when the child did not take it. It changes what the goggles show, so it
  asks what the Network mod's control routes ask of a browser: the header `X-Tinkerglass-Control: 1` and an
  `Origin`, when one is sent, that is the page's own (`http://<Host>`), else `403`. A page on another origin
  cannot send the header without a preflight, which the bridge never answers. The bridge has no PIN (its stream
  is open to the link by design), so anything on the link that sends the header can pick; that is as far as
  this goes without the Network mod's sessions.
- **Viewer** (`web/viewer/audience.ts`): while `/api/cast` says the analog picture is shown, the page asks
  `/cast/audience` once a second. On `200` each tile gets its label (`R5 5806`), a state dot (filled green
  live, amber last picture, ring no signal) and four signal bars over the picture, at the rectangles of the
  contract scaled to the letterboxed picture; the tile is one button (the whole tile is the tap target,
  keyboard works), and a tap posts the pick and steps the tiles aside for 3 s while the picture changes. A tap
  on a tile is not the page's full screen toggle. Text is 16 px at least (the page's chip scale). Nothing is
  drawn on `404`. The page on the goggles and the page the hosted app embeds are this one page; the hosted
  `/screen` player has no tiles (its own page, a cross-origin pick would need the bridge to answer a
  preflight).
- Host tests: `test/audience_test.c` (reader, malformed files, the pick against a fake child with the memfd
  greeting), `test/audience.test.ts` (the routes in the real bridge), `test/audience-viewer.test.ts` (tile
  geometry; with `TG_VIEWER_CHROMIUM`, a click inside tile 5 of an 8-tile mosaic posts `slot=5`).

## Phones in the browser

`assets/viewer.html` is the page a phone or a browser on the goggles' network opens at
`http://<goggles>:<http_port>/` (served by the bridge's HTTP listener). It reads `GET /cast/stream`
with `fetch()` (the same records as below, through `web/wire.ts`'s `Reader`), remuxes the H.264 access
units to fragmented MP4 in the page (`web/viewer/fmp4.ts`) and plays them with `MediaSource`, or
`ManagedMediaSource` on an iPhone (iOS 17.1 or newer; older iPhones get a card saying so). In a secure
context with WebCodecs (the https app) it decodes into a canvas instead; `#mse` in the address forces
MediaSource there. It stays at the live edge (more than 0.35 s ahead plays at 1.1x, more than 1 s
seeks, buffer older than 5 s is removed), ends a session whose picture stops for 6 s, reconnects by
itself (1 s, then up to 5 s; `/api/cast` every 2 s while nothing plays) and shows one chip plus
viewers, Mbit/s and its latency estimate (from the frames' stamps and `/api/ping`). A browser that
refuses the stream's level 5.2 gets it as 4.2.

- **Build**: the page is generated: edit `web/viewer/` (`main.ts`, `page.html`, ...), then
  `./tg dev viewer --dir=<mod checkout>` (esbuild from `node_modules`) and commit the new `assets/viewer.html`.
  `test/viewer-asset.test.ts` fails when the committed file is stale or over
  `viewer.bytes` in `contract.json`.
- **Without goggles**: `test/viewer_server.ts` speaks the bridge's endpoints from the clip in
  `test/fixtures/`. `node test/viewer_browser.ts <chromium> [shot.png] [/#mse]
  [--soak=<s>] [--drop=<frames>]` plays it in a headless Chromium (not on a laptop shared with other
  work) and prints one JSON line; `--soak` samples the buffer, JS heap and listeners every 10 s, `--drop`
  cuts the stream after that many frames to exercise the reconnect. `TG_VIEWER_CHROMIUM=<chromium>` makes
  `test/viewer-browser.test.ts` run the same.
- **Against the C server**: `test/http_driver.c` is the real bridge over fake sources whose liveview
  publishes `test/fixtures/clip.h264`; `test/http.test.ts` drives its HTTP side (every endpoint, the head
  limits, CORS, `Host`, the cap, the portal file), also under `TG_TEST_SANITIZE=thread|address`.
- Host tests: `test/fmp4.test.ts` (boxes against ISO BMFF; with ffmpeg, the pictures decoded from the
  remuxed file equal those of the Annex B clip), `test/mse.test.ts` (live edge, reconnect, watchdog,
  timeline, requests).
- **Not checked on a phone yet**: iPhone Safari, the iOS captive sheet, Android Chrome and its sign-in
  view, the level patch on a real refusal, an hour of play.

## Wire format

In [bridge/bridge.h](bridge/bridge.h): length-prefixed records with a 4-byte tag. The PC sends
`HELO` (version, a random nonce, its choices), `PING` and `QUIT`; the bridge answers `INFO`
(echoing the nonce, the actual size and rate), then `FRAM` records (with the NV12 format, one frame: Y plane, then interleaved UV, `w*h*3/2` bytes; with the H264 format, `FRAM` is one Annex-B access unit of the liveview stream),
`PONG`, `STAT` (once a second), and `DONE` with the
reason the session ended. Bytes an earlier session left in the endpoints are skipped on both
sides: the bridge waits for a `HELO`, the PC for the `INFO` with its nonce
([web/wire.ts](web/wire.ts), tested in [test/wire.test.ts](test/wire.test.ts)). A later `HELO`
for the same stream (defaults resolved) gets its own `INFO` (a stale one may have been answered
first); one with other choices ends the session. A PC sends `QUIT` only after its `INFO`, and a
`QUIT` followed by a `HELO` in what the bridge has read is the earlier session's
([test/bridge_test.c](test/bridge_test.c)).
