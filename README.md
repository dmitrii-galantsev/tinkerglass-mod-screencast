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
tg run screencast                       # the liveview in an ffplay window (needs ffmpeg)
tg run screencast --source=drone        # the camera picture, no OSD, raw NV12 in ffplay
tg run screencast --source=drone --scale=1 --fps=10   # 1440x1080, what USB 2.0 carries of it
tg run screencast --source=drone --out=cam.nv12       # record; play with: ffplay -f rawvideo -pixel_format nv12 -video_size 720x540 cam.nv12
tg run screencast --tcp=7878            # serve 127.0.0.1:7878 to players (OBS, ffplay)
tg run screencast --out=lv.h264         # record; play with: ffplay -f h264 lv.h264
tg run screencast --stdout | ffmpeg -f h264 -i - -c copy lv.mp4
```

`tg run` downloads this program from the mod's release the first time. Its other options are in
`tg run screencast --help`.

Or the Screen Cast panel in the web app (format "H.264 liveview", the default; "Drone camera"
is shown with a canvas conversion of the NV12 frames). The liveview decodes with WebCodecs, so
it needs a browser that has them, e.g. Chrome or Edge, and says so when it does not. Both start
the bridge through the control link and read its link stream, so the mods must be running. The
panel works over a USB link interface in the tinkerglass USB mode or over ADB; `tg run screencast`
needs the USB mode and takes the second link interface when it is free, leaving the first to the
web app.

The Goggles N3 (firmware 01.00.1500) have no Wi-Fi, so nothing under "Over the network" applies to them. What
the default source shows there depends on **Camera View Recording** in DJI's settings: on, the whole screen with
the OSD; off, the drone's picture alone, so without a drone there is no picture ("no frame within 4 s").

On the goggles, More → tinkerglass → Mods → Screen Cast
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
and `tg run screencast` refuses `--scale` and `--fps` with it. It is a
plain H.264 stream (High profile, IDR every 30 frames, SPS/PPS in front of every IDR), so any
player takes it; the first frame the PC gets is an IDR frame. The PC sees no gap inside a GOP:
when it reads too slowly the bridge drops what is queued and resumes at the next IDR frame
(under a second) instead of sending broken pictures.

The PC sends its source and frame settings in HELO. The goggles store only the network listener settings below.

## Stream health

Every second the bridge sends a `STAT` record (frames the source made, sent and dropped, queue
depth, bytes, smallest and largest frame, key frames, mean delay from a frame's stamp to the end
of its socket write, longest such write). On the link this is the socket to core.link, before its
USB write; on TCP it is the client socket, not delivery to the PC. The PC adds frames received
and shown, Mbit/s of video and of all reads, frame sizes, key-frame interval, frames its decoder
skipped, the decoder queue, and a latency estimate (the bridge's stamp to the picture on the
page; the offset between the two clocks comes from PING/PONG round trips, the shortest one
wins; the encoder's own delay and the display's are not included). The panel shows it with two
sparklines and one of five states: connecting, waiting (for a key frame), live, stalled (no
frame for 1 s), ended (with the reason). `tg run screencast` prints the same as one line every 5 s.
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

- **The bridge** connects only once a PC has said HELO and disconnects when the PC goes. Started
  for the link, it offers a stream (`tg_stream.h`, `run/screencast/stream.sock`) and serves the
  first PC that opens it (`StreamOpen "screencast"` on the client's connection: the web app's, or
  the one `tg run screencast` holds as a program of its own). A newer Screen Cast
  bridge replaces an older one through `bridge.lock`: it signals the holder through a pidfd, only
  after checking that the lock's holder is a live process running the Screen Cast bridge binary.
  A bridge that cannot write its `ready` marker offers no stream and exits at once. PC Display
  streams on the link too, so both can run at the same time.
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
gets a thread from `connections_max` (8) and reads the frames from a shared ring of reference-counted
frames (`bridge/fanout.c`). `viewers_max` network viewers (4) watch at once, and a USB PC is one
more. A slow viewer jumps to the next key frame alone, counted in its own `dropped`; the source
stays open `linger_ms` (2 s) after the last viewer leaves, so a reconnecting page does not
resubscribe, and a new viewer starts at the next key frame. Every bridge, also one that serves only
USB, watches its run directory for request files (`run/screencast/req-<writer>-<pid>-<n>`, one line
`usb` or `net`, taken by renaming it away; one older than a minute is ignored). `usb` waits up to
`first_client_s` for a link stream and again for HELO, then serves that PC as one more viewer
without ending the others. One PC at a time has the link stream: another that opens it takes its place once it
said HELO and the bridge can serve it beside that one (so not for the other source), and the earlier one's `DONE` says "a newer viewer took the USB stream". A program that is
told so must not open the stream again by itself: two that do would take it from each other for ever. `net` starts serving the network link (the log says why when it is not up). A
bridge with no network ends with its USB PC; one that serves the network stays. `bridge.lock` says
`usb`, `net` or `usb+net`. A stop, or the link going, gives every viewer a `DONE` within `stop_ms`
(2 s), after which no thread or descriptor of the bridge is left. Listeners for other transports
(the HTTP viewer page) come from `bridge_listen` (`bridge/bridge.h`): bound on the link's address
by the same loop, moved on a config change, closed with the link, their connections served from the
same `connections_max`. The `status` file lists every viewer (`viewer=<address>\t<format> <USB|TCP|web>`)
and its `value` is `USB`, `LAN` or `USB + LAN`. One source at a time: a drone (NV12) viewer is
refused while the liveview runs and the other way round. NV12 viewers share one shape (the first
fixes scale and fps, `nv12_viewers_max` 2). A new viewer is refused below `mem_floor_mb` (32 MB)
of `MemAvailable`.

## Over the network

The link is the [Network mod](https://github.com/tinkerglass-org/tinkerglass-mod-network/blob/main/README.md)'s (Screen Cast requires it: a build or install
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
bridge exits. A tap in the menu serves the network; a launch request (`tg run screencast` without
`--host` or `--discover`, the panel, `tg dev open`) starts the bridge for USB, unless it carries an
argument: `--network` serves the network link and fails, without falling back to USB, when the link
is not up; `--stop` only stops a running bridge. The panel and `tg run screencast` launch without
replacing: when a bridge already runs they write a `usb` request file for it instead, and
`tg run screencast --serve` writes `net` to a running bridge (its USB viewer stays). A launch that does
replace (an older host) still takes over a running bridge, as before, and ends its viewers.
`tg run screencast --serve` and `--stop` send those requests over USB or ADB, so a cast can be started and
ended from a script:

```sh
tg network --mode=hotspot --ap_psk='a long passphrase'  # or --mode=join --ssid=home --psk='…'
# on the goggles: More → tinkerglass → Mods → Network on, then Mods → Screen Cast on; on the PC:
tg run screencast --host=192.168.4.1                    # hotspot, once the PC has joined the hotspot
tg run screencast --discover                            # hotspot or join: finds the goggles
tg run screencast --find                                # only print its address (the panel's "Discover on Wi-Fi" in the desktop app)
tg run screencast --serve                               # start the network cast from the PC, instead of the switch on its page
tg run screencast --stop                                # end it (a watching PC gets DONE; the link stays up)
```

A web page cannot play the TCP stream (a browser opens no raw TCP or UDP connections):
`tg run screencast` receives it (ffplay, `--tcp` for OBS, `--out` to record). The standalone
Screen Cast panel watches over USB or the bridge's HTTP stream, and browsers use the HTTP stream
("Phones in the browser" below).

- **In a browser** (`bridge/http.c`, port `http_port`, 47802, on the link's address): the bridge
  answers read-only HTTP, one request per connection. `GET /` is the viewer page
  (`assets/viewer.html`), `GET /api/cast` and `GET /api/ping?t=` are JSON, `GET
  /cast/stream?nonce=` is the wire stream above and `GET /cast/live.h264` is the stream as raw
  Annex B for ffplay, VLC or OBS, from the next key frame. HTTP viewers count toward
  `viewers_max` and appear in the status file as `web`. Every answer requires `Host` to be the
  link's address (else `421`), accepts only `GET` (`405`), answers `404` for other paths, and
  drops a head over `http_head_bytes` (2048) or slower than `http_head_ms` (2 s). CORS is echoed
  only for the sites in `viewer.origins` ([contract.json](contract.json)) and `http://localhost` / `http://127.0.0.1`. While the listener is
  bound the bridge writes `run/screencast/portal` (the port it really is bound to) for the captive
  portal and removes it when the listener closes. Home's waiting line is `http://<address> or tg run
  screencast --discover`, with `:<http_port>` unless the Network mod reports `portal=`.

### Phones in the browser

Open `http://<address>:47802/` (on the goggles' hotspot `http://192.168.4.1:47802/`). The analog picture comes as JPEG and
changes to H.264 when the link cannot carry it. The goggles' own liveview is always H.264, and the page plays it one of two ways:

- **WebCodecs**, where the browser has `VideoDecoder` and it takes the stream's codec. Safari has it on this plain HTTP page too:
  WebKit 27.2 was checked on Linux, an iPhone was not yet. Chrome and Firefox have it only on secure pages.
- **MediaSource** everywhere else (ManagedMediaSource on an iPhone). It holds back at least 0.15 s so that the picture does not
  stop, and collects up to 8 pictures of the liveview before it hands them on.

When the decoder does not start, gives no picture within 3 s or fails in the first second after its first one, the page goes on
with MediaSource by itself, without a new connection, until it is loaded again. `#mse` behind the address skips WebCodecs, to compare.

The line at the bottom says which way plays (`JPEG`, `WebCodecs` or `MediaSource`), the pictures a second, the bitrate and the
delay. The delay runs from the moment the bridge got the picture to its drawing, for MediaSource to its play position, as the
median of 2 s. DJI's encoder before the bridge and the phone's screen are not in it.

### The secure page

Chrome has its video decoder only on https pages. The same page on a site (`viewer.secure_page`) therefore plays there with
WebCodecs and reads the stream from the goggles across the network. When it is set, the goggles' own page shows Chrome from 142 on
a line with the address for 20 s, and so browsers that name themselves exactly like Chrome. Others do not see it, and an iPhone
does not need it.

- **Publish:** `assets/viewer.html` as `index.html` and `web/secure/sw.js` beside it, in one folder over https. The worker keeps the
  page, so that it opens on the hotspot, which has no internet. It must have been open once with internet; when the goggles
  are newer than the kept page, it asks for that again.
- **Chrome asks once** whether the site may access other devices on the local network, and keeps the answer. The page
  waits for it however long it takes, and connects by itself; a browser that does not tell its permission needs a second press then. That also lifts its
  ban on http from an https page, for private addresses only. The page asks `192.168.4.1`, or `#goggles=<private address>[:port]`.
- **Try it without a site:** the two files behind any web server on `http://localhost`, which is a secure page too. The bridge's own
  page does not open there: the bridge answers only to its address.
- **Who may read the picture:** of the web's sites those in `viewer.origins`, each after the person allowed it. Up to 0.10.3 it was
  every https site. Programs and people on the same network are not held back by this: see Security.
- **A phone and mobile data:** Android sends everything over mobile data while the Wi-Fi has no internet, and then neither page
  reaches the goggles. Turn mobile data off, or choose to stay connected (on a sign-in window: use this network as it is).
  Android 17 may also want "Nearby devices" allowed for Chrome.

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
