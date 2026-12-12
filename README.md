# inputstream.whep

Kodi InputStream add-on that plays **WHEP** streams (WebRTC-HTTP Egress Protocol, RFC 9725) from any standard WHEP
server, and tvheadend recordings / live TV for pvr.hts. It has no settings: the playing add-on (or the playlist)
configures every playback through listitem properties.

Not a user-facing add-on: it only shows up under "VideoPlayer InputStream" and is installed as a dependency.

## Using it from another add-on

addon.xml of the video add-on:

```xml
<requires>
  <import addon="xbmc.python" version="3.0.0"/>
  <import addon="inputstream.whep" version="1.3.0"/>   <!-- optional="true" if it is only a nice-to-have -->
</requires>
```

Python:

```python
import xbmcgui, xbmcplugin

li = xbmcgui.ListItem(path="https://whep.example.com/live/cam1/whep")
li.setProperty("inputstream", "inputstream.whep")                  # Kodi's standard selector
li.setProperty("inputstream.whep.token", "my-bearer-token")        # optional, see the table below
li.setProperty("inputstream.whep.low_latency", "true")             # optional
li.setMimeType("application/sdp")                                  # optional
li.setContentLookup(False)                                         # do not let Kodi probe the URL with a request
xbmcplugin.setResolvedUrl(handle, True, li)
```

`.strm` file / m3u playlist (Kodi evaluates `#KODIPROP` lines of m3u playlists and .strm files):

```
#KODIPROP:inputstream=inputstream.whep
#KODIPROP:inputstream.whep.token=my-bearer-token
#KODIPROP:inputstream.whep.tls_verify=false
https://whep.example.com/live/cam1/whep
```

Convenience without a property: the add-on declares the protocols `whep` and `wheps`, so
`whep://host:8889/cam1/whep` (= `http://...`) and `wheps://host/cam1/whep` (= `https://...`) select it by themselves.
HTTP headers in Kodi's URL syntax work too: `https://host/whep|Authorization=Bearer%20token`.

## Properties (`inputstream.whep.<name>`)

| name | value | meaning |
|---|---|---|
| `token` | string | `Authorization: Bearer <token>` (RFC 9725 4.1) on POST / PATCH / DELETE; not sent to another host after a redirect |
| `tls_verify` | `true` (default) / `false` | certificate check of https:// servers. `false` for self-signed LAN servers |
| `ca_file` | path of a PEM file | the trusted certificate(s) of the server (self-signed server or private CA): the only trust anchor, instead of Kodi's / the system CA bundle. A server certificate in the file is trusted without its issuer. Host name (SAN / CN, IP SANs) is still checked. Uses the built-in OpenSSL client instead of Kodi's VFS (which has no CA file option). Ignored with `tls_verify=false` |
| `ice_servers` | `stun:host:port turn:user:pass@host:port?transport=udp ...` (space separated) | replaces the ICE servers the server announces (`Link: <...>; rel="ice-server"`, RFC 9725 4.6) |
| `low_latency` | `true` / `false` (default) | small jitter buffer, short waits for ICE gathering and for the first RTCP sender report |
| `bandwidth_adaptation` | `true` (default) / `false` | `false` opts out of the server's bandwidth adaptation: no transport-wide-cc header extension / `rtcp-fb transport-cc` / `goog-remb` in the offer and answers, no TWCC or REMB feedback is sent (NACK / PLI stay). The tvheadend server then never lowers the bitrate for a slow link |
| `offer_h265` | `true` (default) / `false` | `false` leaves H.265 out of the offer (a device which cannot decode HEVC): the tvheadend server then transcodes HEVC channels to H.264. With both offered the answer lists both payload types and the server sends each channel in its own codec (the payload type changes at a tune) |
| `video_codecs` | e.g. `h264 vp9` | offered video codecs in order of preference (default `h264 h265 vp8 vp9 av1`) |
| `trickle` | `auto` (default) / `true` / `false` | trickle ICE (PATCH `application/trickle-ice-sdpfrag`); auto: only if the server announces `Accept-Patch` |
| `mode` | `auto` (default) / `generic` / `tvheadend` | auto: tvheadend for `/whep/channel/<n>` and `/whep/recording/<id>` URLs, else generic |
| `user`, `pass` | string | HTTP Basic / Digest credentials (tvheadend; Basic in generic mode) |
| `audio_passthrough` | `true` / `false` (default) | set it together with Kodi's `realtimeaudiopassthrough=true` (Kodi 23): Kodi then passes AC-3 / E-AC-3 through instead of decoding it, and the add-on holds the clock drift between server and device by dropping or repeating one frame when needed (only while Kodi's audio output is a bitstream) |
| `ticket`, `audio_tracks`, `audio_lang`, `prepare`, `start_ms` | | tvheadend extensions, set by pvr.hts |

## What the client does (generic mode)

* `OPTIONS` on the endpoint (ICE servers from `Link`, trickle support from `Accept-Patch`), then `POST application/sdp`
  with a recvonly video + audio offer; `201 Created` + `Location` (absolute or relative) is the session resource.
* 307/308 redirects, https (Kodi's HTTP stack: Kodi's CA bundle, proxy and network settings), `ETag` / `If-Match` for the
  trickle PATCH, `DELETE` of the resource when playback ends (also when the connection never came up).
* Without trickle support the offer is sent with all local candidates (gathering is waited for, at most 1 s, 0.4 s in
  low latency mode). With it the POST goes out at once and the candidates follow as PATCH.
* Receiver: jitter buffer, NACK, PLI at the start and after losses (keyframe), A/V sync from RTCP sender reports (arrival
  time if the server sends none), RTCP receiver reports.
* Live stream: no seeking, no pausing, no duration (the capabilities say so).

## Codecs

| | RTP payload format | Kodi codec name |
|---|---|---|
| H.264 | RFC 6184 (single NAL, STAP-A, FU-A), Annex-B out | `h264` |
| H.265 | RFC 7798 (single, AP, FU) | `hevc` |
| VP8 | RFC 7741 | `vp8` |
| VP9 | RFC 9628 (non-scalable use; spatial layers are not combined) | `vp9` |
| AV1 | AOMedia RTP payload spec, output as low-overhead OBU stream with `av1C` extradata | `av1` |
| Opus | RFC 7587 | `opus` |
| G.711 mu-law / A-law | RFC 3551 | `pcm_mulaw`, `pcm_alaw` (8 kHz mono) |
| G.722 | RFC 3551 | `adpcm_g722` (16 kHz mono) |
| MPA, AC-3, E-AC-3, AAC | tvheadend extension (tvheadend mode only) | `mp2`, `ac3`, `eac3`, `aac` |

The server picks one video and one audio codec from the offer. What Kodi can actually decode depends on the device.

## Tested servers

| Server | Source | Result |
|---|---|---|
| tvheadend (WHEP output) | live TV, timeshift, recordings | full feature set (see below) |
| MediaMTX (WHEP) | IP camera, H.264 3840x2160 25 fps + Opus stereo | plays on a Fire TV Stick (Kodi 22, armv7) |

Example for a camera behind MediaMTX: put a `.strm` file such as `Camera.strm` on the device

```
#KODIPROP:inputstream=inputstream.whep
http://mediamtx-host:8889/cam1/whep
```

add its folder as a video source in Kodi and open the file. If the server's RTCP sender reports of audio and video
disagree by more than 3 s (seen with MediaMTX relaying a camera), the add-on aligns the tracks by arrival time instead.

## tvheadend

Only with tvheadend servers (auto-detected by the URL, or `mode=tvheadend`) the tvheadend extensions are used: the
`tvh-control` DataChannel, timeline anchors (`ts0`), pts-offset header extension, audio track renegotiation,
timeshift / pause / seek, recordings, tickets. pvr.hts hands over everything with these listitem
properties; the recording path is unchanged.

## Limitations

* The WebRTC stack (libdatachannel) routes incoming media by the `a=ssrc` lines of the **answer**; a server whose answer
  has none cannot be played. WebRTC stacks normally write them for sendonly sections (MediaMTX does).
* Receive only; no simulcast / SVC layer selection; VP9 with several spatial layers and AV1 with several operating
  points are not combined.
* The server's `ice-server` Link headers of the 201 are too late for the first PeerConnection: they are only used for a
  second attempt after a failed connection (servers should answer them on OPTIONS).
* Trickle ICE: local candidates are sent, candidates a server sends later (the WHEP draft has no server-to-client trickle
  apart from ICE restart / SSE) are not handled; ICE restart is not implemented.
* `tls_verify=false` uses the HTTP client of Kodi (`verifypeer=false`); `ca_file` uses the built-in OpenSSL client (Kodi has no CA file option for its VFS).
* Hardware decoding of VP8 / VP9 / AV1 depends on the device; AV1 needs Kodi 22 with a decoder.

## Host tests

```
cmake -S tests -B build && make -C build -j6   # WHEP_DEPS_PREFIX=<deps prefix from ci/build-deps.sh linux-x86_64>
whep-test-server --port 8890 --video vp8 --audio opus --bearer TOKEN --trickle --rtp-video 5004 --rtp-audio 5006   # RTP from ffmpeg -f rtp
whep-is-probe --url http://127.0.0.1:8890/whep/test --mode generic --token TOKEN --secs 6 --expect-video vp8 [--dump out.ivf]
```
`whep-test-server` is a standards-only WHEP server built on libdatachannel (OPTIONS / POST / PATCH / DELETE, Bearer, 307,
absolute or relative Location, ETag, Link ice-server, SR, PLI logging); `--obu file.obu` streams AV1 through
libdatachannel's packetizer. `whep-is-probe` runs the playback engine like Kodi's VideoPlayer would. The probe and test
server use the built-in HTTP client (sockets + OpenSSL, `SSL_CERT_FILE` for the CA bundle); in Kodi the add-on uses
Kodi's VFS (libcurl) for the signalling.

## Building

Kodi's addon build system (branch `Q`, builds against Kodi master): OpenSSL and libdatachannel (with libjuice, libsrtp,
usrsctp) are built statically from `depends/common` (`openssl`, `libdatachannel` + `0001-rtp-extension-srtp-profile.patch`),
no system packages are needed besides a compiler, cmake, perl, patch and git:

```
cmake -DADDONS_TO_BUILD=inputstream.whep -DADDON_SRC_PREFIX=<parent of this checkout> \
      -DADDONS_DEFINITION_DIR=<dir with inputstream.whep/inputstream.whep.txt and platforms.txt> \
      -DCMAKE_INSTALL_PREFIX=<out> -DPACKAGE_ZIP=1 <kodi>/cmake/addons && make
```

The project's own CI (`.github/workflows/ci.yml`, `ci/`) builds the same dependencies with `ci/build-deps.sh` (reading
versions, hashes and the patch from `depends/common`, one source of truth) for Android armeabi-v7a and passes them
through `WHEP_DEPS_PREFIX`; `.github/workflows/build.yml` is Kodi's standard addon build check. Releases: tags `v1.*`
from `main` are the Kodi 22 builds, tags `v23.*` from `Q` the Kodi 23 (master) builds, whose add-on version is `23.` +
the version of `addon.xml.in`.

License: GPL-2.0-or-later (LICENSE.md).
