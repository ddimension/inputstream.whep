/*
 *  WHEP (WebRTC-HTTP egress) client transport for tvheadend live TV.
 *
 *  No Kodi dependencies: used by the PVR addon (WHEPDemuxer) and by the
 *  host test tool tools/whep-cli.
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */

#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <vector>

namespace rtc
{
class PeerConnection;
class DataChannel;
class Track;
class RtcpReceivingSession;
} // namespace rtc

namespace tvheadend
{
namespace whep
{

constexpr int64_t NOPTS = INT64_MIN;

enum class StreamType
{
  Video,
  Audio,
  Subtitle, ///< DVB subtitles (EsPacket::pid = the broadcast PID), from the MP2T track
  Teletext, ///< teletext (EN 301 775 data field), from the MP2T track
  Ait ///< HbbTV AIT section (without CRC_32, like the HTSP HBBTV packet), from the MP2T track
};
enum class Codec
{
  Unknown,
  H264,
  H265,
  Opus,
  Mpa, ///< MPEG-1/2 audio (layer I-III)
  Ac3,
  Eac3,
  Aac, ///< ADTS framed (also the MP4A-LATM source is converted to ADTS)
  Latm,
  Mpeg2, ///< MPEG-1/2 video (RFC 2250 section 3, MPV): one picture in elementary stream form per packet
  // generic WHEP (RFC 9725) servers
  Vp8, ///< RFC 7741, frames as the VP8 bitstream
  Vp9, ///< RFC 9628, frames as the VP9 bitstream
  Av1, ///< AOM RTP spec, temporal units as low-overhead OBU stream (Section 5, with size fields)
  Pcmu, ///< G.711 mu-law, 8 kHz mono
  Pcma, ///< G.711 A-law, 8 kHz mono
  G722 ///< G.722, 16 kHz mono (RTP clock 8 kHz)
};

/// One elementary stream packet (video: one access unit in Annex-B, audio: one Opus packet).
struct EsPacket
{
  StreamType stream = StreamType::Video;
  Codec codec = Codec::Unknown;
  std::vector<uint8_t> data;
  int64_t dts = NOPTS; ///< 90 kHz, common timeline of both streams
  int64_t pts = NOPTS; ///< 90 kHz, NOPTS when the server gives no PTS information
  bool keyframe = false;
  char frameType = '_'; ///< video: 'I', 'P', 'B' (from the first slice), '_' unknown
  uint32_t epoch = 0;
  int64_t arrivalUs = 0; ///< monotonic arrival time of the last RTP packet of the unit
  int width = 0, height = 0; ///< video keyframes: picture size from the SPS
  int sarNum = 0, sarDen = 0; ///< video keyframes: sample aspect ratio from the VUI (0: unknown)
  int fpsNum = 0, fpsDen = 0; ///< video keyframes: frame rate from the VUI timing info (0: unknown)
  int channels = 0; ///< audio: channel count of the frame (from the bit stream, else the server's start event)
  int sampleRate = 0; ///< audio: sample rate of the frame
  int audioIndex = -1; ///< audio: server stream index of the track the frame belongs to
  std::string mid; ///< audio: SDP mid of the m-line (track) the frame came on ("audio": the first m-line)
  int audioPt = -1;
  uint32_t seg = 0; ///< timeline segment (bumped by every seek / return to live: the dts domain jumps there)
  std::vector<uint8_t> extradata; ///< video keyframes: decoder configuration (H.264/H.265: Annex-B parameter sets, AV1: av1C box), else empty
  int pid = 0; ///< subtitle / teletext / AIT: the PID of the stream in the server's MP2T track (= the broadcast PID)
};

/// One stream of the server's MP2T track (start event member mp2t.streams): DVB subtitles, teletext, HbbTV AIT
struct DataStream
{
  enum Kind
  {
    Subtitle,
    Teletext,
    Ait
  };
  struct Page
  {
    std::string lang; ///< ISO 639-2
    int type = 0; ///< teletext_type: 1 initial page, 2 subtitle page, 5 subtitle page for the hearing impaired
    int page = 0; ///< magazine * 100 + page as decimal digits (e.g. 888)
  };
  Kind kind = Subtitle;
  int index = -1; ///< server stream index (es_index)
  int pid = 0;
  std::string lang; ///< DVB subtitles: ISO 639-2
  int subtitlingType = 0; ///< EN 300 468 subtitling_type (0x20..0x25: for the hearing impaired)
  int compositionId = 0, ancillaryId = 0;
  std::vector<Page> pages; ///< teletext
  int applicationType = 0; ///< AIT
};

struct AudioTrack
{
  int index = -1;
  std::string codec; ///< MPEG2AUDIO, AC3, EAC3, AAC, ...
  std::string lang; ///< ISO 639-2
  std::string type; ///< normal, clean, hearing-impaired, visually-impaired
  int channels = 0;
};

/// One audio track (m-line) the client takes over the renegotiation (or the single fast-start track)
struct AudioStream
{
  std::string mid; ///< "audio" (the first m-line of the initial offer), "tvh-aN"
  Codec codec = Codec::Unknown;
  int channels = 0; ///< from the title of the offer, replaced by the bit stream's value once frames arrive
  int sampleRate = 48000;
  std::string lang; ///< ISO 639-2 (a=lang of the offer, or the server's event)
  std::string title; ///< i= line of the offer, e.g. "Deutsch - Audiodeskription (MP2 1.0)"
  std::string type; ///< normal, clean, hearing-impaired, visually-impaired
  int index = -1; ///< server stream index (audio event), -1 unknown
  int rank = 0; ///< 0 = best
  bool accepted = true; ///< the answer takes the m-line (false: listed by the offer only, with Config::audioAccept)
};

struct VideoInfo
{
  Codec codec = Codec::Unknown;
  int width = 0;
  int height = 0;
  int profileIdc = 0;
  int levelIdc = 0;
  int sarNum = 0, sarDen = 0;
  int fpsNum = 0, fpsDen = 0;
  std::vector<uint8_t> vps; ///< H.265 only
  std::vector<uint8_t> sps; ///< without start code
  std::vector<uint8_t> pps;
  std::vector<uint8_t> extradata; ///< Annex-B SPS+PPS (H.265: VPS+SPS+PPS)
};

struct StartEvent
{
  uint32_t epoch = 0;
  std::string channel;
  std::string profile;
  std::string videoCodec;
  bool videoPassthrough = false;
  bool videoTranscoded = false;
  std::string audioCodec;
  std::string audioSource;
  bool audioTranscoded = false;
  bool audioEvent = false; ///< this is an "audio" switch event, not a start
  int audioPt = -1, audioRate = 0, audioChannels = 0, audioIndex = -1;
  std::string audioLang, audioType, audioPayload, audioConfig;
  std::string audioMid; ///< SDP mid of the m-line the audio is sent on (empty: the server does not say, "audio")
  std::vector<AudioTrack> audioTracks;
  std::string videoMid; ///< SDP mid of the m-line the video is sent on ("video", "mpv")
  std::vector<DataStream> dataStreams; ///< subtitles / teletext / AIT of the MP2T track (empty: none)
  bool timeshift = false; ///< the subscription has a timeshift buffer
  bool recording = false; ///< start event of a recording session (WHEP recording endpoint)
  std::string recordingUuid, recordingTitle;
  int64_t recordingDurationMs = 0;
};

/// Server "signal" event (tvheadend signal_status_t): value -2 = not available; scale 1 = relative (0..65535 = 0..100 %),
/// 2 = dB * 1000, 0 = unknown. Rate limited by the server to one event per 2 s.
struct SignalEvent
{
  int snr = -2, snrScale = 0, signal = -2, signalScale = 0, ber = -2, unc = -2;
};

/// Server "descramble" event (what HTSP descrambleInfo carries); ecmtime in milliseconds, 0 caid / ecmtime = no key
struct DescrambleEvent
{
  uint32_t epoch = 0;
  int pid = 0, caid = 0, provid = 0, ecmtime = 0, hops = 0;
  std::string cardsystem, reader, from, protocol;
};

/// Server "status" event (the HTSP subscriptionStatus / subscriptionGrace of the subscription of a tune): status is a
/// token (tuning, grace, noDescrambler, scrambled, noInput, retrying, packets), subscriptionError the HTSP error name.
/// progress: the server keeps working on the tune (tuning, descrambling, retrying on another adapter), the client waits.
struct StatusEvent
{
  uint32_t epoch = 0;
  std::string status, subscriptionError, text;
  int graceTimeout = -1; ///< seconds, -1 if not given
  bool progress = true;
};

/// Timeshift state, positions in the 90 kHz ticks of the emitted EsPacket::dts timeline
struct TimeshiftInfo
{
  bool available = false; ///< the active subscription has a timeshift buffer
  bool valid = false; ///< a timeshift event has been received
  int64_t beginTicks = 0, endTicks = 0, posTicks = 0;
  int64_t shiftMs = 0; ///< time behind live
  int speed = 100; ///< percent
  bool full = false;
};

/// One HTTP request of the WHEP signalling and its response, for a pluggable HTTP client
struct HttpRequest
{
  std::string method, url, contentType, body; ///< absolute http(s) URL
  std::vector<std::pair<std::string, std::string>> headers; ///< incl. Authorization
  int timeoutMs = 5000;
  bool verifyTls = true;
  bool followRedirects = true; ///< false: a 3xx answer is returned as it is (the caller follows it, see HttpExchange)
};
struct HttpResponse
{
  int status = 0;
  std::string body;
  std::map<std::string, std::string> headers; ///< lower case names (location, link, etag, accept-patch, ...)
  std::string effectiveUrl; ///< URL after redirects, base of a relative Location
};
using HttpFn = std::function<bool(const HttpRequest&, HttpResponse&, std::string& error)>;

struct Config
{
  std::string baseUrl; ///< http://host:port[/webroot]  (tvheadend: the server; https:// works as well)
  /// Generic WHEP (RFC 9725): the full endpoint URL (http:// or https://). No tvheadend extensions are used:
  /// no control DataChannel, no pts-offset header extension, no query parameters; the transport only does what
  /// a plain WHEP server understands. baseUrl / recordingId / channelPost are ignored then.
  std::string url;
  bool generic = false;
  /// Generic mode: the HTTP client to use (Kodi's VFS / libcurl in the addon: Kodi's CA bundle, proxy and network
  /// settings, redirects). Without it the built-in client (sockets + OpenSSL) is used, which the host test tools use.
  /// The tvheadend mode always uses the built-in client.
  HttpFn http;
  std::string bearer; ///< Authorization: Bearer <token> (RFC 9725 4.1), not forwarded to another host on a redirect
  bool tlsVerify = true; ///< verify the server certificate of https:// (system CA store); false: self-signed LAN servers
  /// PEM file with the trusted certificate(s) of the server (self-signed / private CA): the only trust anchor then,
  /// instead of the system CA store. Only the built-in HTTP client can do this: it is used for https:// when set
  /// (Config::http is ignored, Kodi's VFS has no option for a CA file).
  std::string caFile;
  std::vector<std::pair<std::string, std::string>> headers; ///< extra HTTP request headers (e.g. from url|Header=Value)
  /// Overrides the ICE servers (RFC 9725 4.6 Link headers are used otherwise): "stun:host:port",
  /// "turn:user:pass@host:port?transport=udp"
  std::vector<std::string> iceServers;
  std::vector<std::string> videoCodecs; ///< generic: offer order / selection of h264 h265 vp8 vp9 av1 (empty: all)
  int srWaitMs = 1500; ///< wait for the first RTCP sender report (A/V sync) before falling back to the arrival time
  int trickle = -1; ///< generic: -1 auto (PATCH trickle-ice-sdpfrag if the server announces it), 0 never, 1 always
  /// false: opt out of the server's bandwidth adaptation (standards-based: no transport-cc header extension /
  /// rtcp-fb in the offer and the answers, no transport-cc or REMB feedback sent; NACK / PLI stay)
  bool bandwidthAdaptation = true;
  bool lowLatency = false; ///< smaller reorder buffer, shorter waits for ICE gathering and RTCP sender reports
  std::string user;
  std::string pass;
  std::string ticket; ///< optional fixed ?ticket= (tests)
  /// Returns a fresh WHEP ticket (HTSP getTicket whep=1), empty if the server does not support it.
  /// Called before every POST/DELETE once the cached ticket is older than ticketMaxAgeS. A ticket the
  /// server rejects makes the transport fall back to Digest/Basic with user/pass.
  std::function<std::string()> ticketProvider;
  int ticketMaxAgeS = 120; ///< server ticket lifetime is 300 s by default (min 30 s)
  bool offerH265 = true; ///< offer H265 besides H264 (the server picks by the source codec)
  /// tvheadend: offer MPEG-1/2 video (RFC 2250 MPV, own m-line "mpv"): MPEG-2 channels are then passed through (B frames
  /// included, the pictures reach the player as Codec::Mpeg2) instead of being transcoded to H.264
  bool offerMpeg2 = true;
  /// tvheadend: offer the MP2T m-line (RFC 2250, "mp2t"): DVB subtitles, teletext and HbbTV AIT arrive as
  /// StreamType::Subtitle / Teletext / Ait packets (see StartEvent::dataStreams)
  bool offerMp2t = true;
  /// Play a recording: POST /whep/recording/<id> instead of a channel. The control channel then carries the
  /// timeshift events with a fixed range (start 0, end = duration), pause/resume/seek/speed work as for
  /// timeshift (a seek to the end clamps, there is no live), "eof" ends it.
  std::string recordingId;
  /// Decide per audio m-line of the server's offer whether the answer takes it (overrides audioAllTracks). All
  /// m-lines stay listed in the track set (AudioStream::accepted tells). Called from the negotiation thread.
  std::function<bool(const AudioStream&)> audioAccept;
  /// tvheadend stream profile of the POST (?profile=) ("" / "auto": the server chooses by the offer)
  std::string profile;
  bool channelPost = false; ///< POST /whep/channel/<ch> (first channel) instead of POST /whep/session + tune
  std::vector<std::string> caps{"bframes", "noidr", "audio-passthrough", "audio-tracks", "timeshift", "status"};
  /// announce "renegotiation": the server then offers one audio m-line per audio stream (SDP offer/answer over the
  /// control channel) and the client chooses by its answer which of them are sent
  bool renegotiation = true;
  bool audioAllTracks = true; ///< take every m-line the addon can handle (false: only the best one)
  std::string audioLang; ///< preferred audio language (ISO 639-2 or 639-1), empty: none
  bool renegDropAnswer = false; ///< test: never answer the offers (the server falls back to fast-start audio)
  bool useAnchors = true; ///< take the timeline from the server's ts0/clock anchors (false: test, RTCP SR only)
  bool audioPassthrough = true; ///< offer MPA/AC3/EAC3/AAC/LATM besides Opus
  int nackDelayMs = 25; ///< wait for reordering before the first NACK
  int reorderMaxMs = 300; ///< upper bound of the adaptive reorder buffer
  int gatherTimeoutMs = 1000;
  int reorderWaitMs = 40; ///< minimum time a gap is waited for (NACK) before it is skipped
  int reorderInitMs = 60; ///< initial wait; then it follows the measured jitter (p99) and the late arrivals, between reorderWaitMs and reorderMaxMs
  /// Polled while the transport waits (HTTP, connection, control replies): true ends the wait early (the
  /// caller is being closed or aborted). The failed operation reports an error as for a timeout.
  std::function<bool()> cancel;
  int connectTimeoutMs = 5000;
  int httpTimeoutMs = 5000;
  bool sendNack = true;
  double simulateLoss = 0.0; ///< test: probability of dropping an incoming RTP packet
  double simulateReorder = 0.0; ///< test: probability of delaying an RTP packet by one packet
  int simulateReorderMs = 15; ///< test: how long a delayed packet is held at most
  int simulateBurst = 0; ///< test: a loss event drops this many consecutive packets
  uint32_t simulateSeed = 1;
};

struct StreamStats
{
  uint64_t rtpPackets = 0;
  uint64_t rtpBytes = 0;
  uint64_t simDropped = 0;
  uint64_t simReordered = 0;
  uint64_t reorderedRecovered = 0; ///< arrived late but in time (reorder buffer)
  uint64_t nackSent = 0; ///< sequence numbers requested
  uint64_t retransmitsReceived = 0;
  uint64_t lost = 0; ///< sequence numbers skipped for good
  uint64_t late = 0; ///< duplicates / too late (sum of dups and lateDropped)
  uint64_t dups = 0; ///< duplicate packets
  uint64_t lateDropped = 0; ///< arrived after the gap had been given up
  int waitMs = 0; ///< current reorder buffer wait
  int jitterMs = 0; ///< p99 of the inter-arrival jitter of the last window
  uint64_t units = 0; ///< access units / opus packets delivered
  uint64_t droppedUnits = 0; ///< damaged or waiting-for-keyframe access units
  uint64_t keyframes = 0;
  uint64_t bframes = 0;
  uint64_t pliSent = 0;
};

struct Stats
{
  StreamStats video;
  StreamStats audio;
  StreamStats mpv; ///< the MPV m-line (RTP level; units = pictures)
  StreamStats mp2t; ///< the MP2T m-line (units = PES packets / sections)
};

/// Minimal JSON value (control channel).
struct Json;
struct RtpPacket;
struct OutBox;

class WHEPTransport
{
public:
  explicit WHEPTransport(const Config& cfg);
  ~WHEPTransport();

  using PacketCb = std::function<void(EsPacket&&)>;
  using StartCb = std::function<void(const StartEvent&)>;
  using StopCb = std::function<void(const std::string& reason)>;
  /// The audio track set changed (fast-start track at a start event, the accepted m-lines after an answer).
  /// Called from the control / negotiation thread, tracks best first.
  using AudioSetCb = std::function<void(const std::vector<AudioStream>&)>;
  using LogCb = std::function<void(int level, const std::string& msg)>; // 0 error .. 3 debug
  using SignalCb = std::function<void(const SignalEvent&)>;
  using DescrambleCb = std::function<void(const DescrambleEvent&)>;
  using StatusCb = std::function<void(const StatusEvent&)>;

  void SetPacketCallback(PacketCb cb) { m_onPacket = std::move(cb); }
  void SetStartCallback(StartCb cb) { m_onStart = std::move(cb); }
  void SetStopCallback(StopCb cb) { m_onStop = std::move(cb); }
  /// tvheadend control channel events "signal" / "descramble" (called from the control thread)
  void SetSignalCallback(SignalCb cb) { m_onSignal = std::move(cb); }
  void SetDescrambleCallback(DescrambleCb cb) { m_onDescramble = std::move(cb); }
  /// tvheadend control channel event "status" (progress of the subscription of a tune, see StatusEvent)
  void SetStatusCallback(StatusCb cb) { m_onStatus = std::move(cb); }
  void SetLogCallback(LogCb cb) { m_log = std::move(cb); }
  void SetAudioSetCallback(AudioSetCb cb) { m_onAudioSet = std::move(cb); }
  /// Feed a control channel message as if the server had sent it (host tests of the event parsing)
  void InjectControlMessage(const std::string& json) { OnControl(json); }
  /// The current audio track set (see AudioSetCb)
  std::vector<AudioStream> AudioStreams();
  /// true if the server accepted the "renegotiation" capability
  bool RenegotiationActive();

  /// Create the session: POST the offer, wait for the connection and the control channel, hello.
  /// With Config::channelPost and a non-empty firstChannel the channel is subscribed by the POST.
  bool Open(const std::string& firstChannel, std::string& error);

  /// Tune (or retune) over the control channel; waits for the reply.
  bool Tune(const std::string& channel, const std::string& profile, std::string& error,
            int timeoutMs = 3000, bool* prepared = nullptr, bool wantTimeshift = false,
            bool* sameEpoch = nullptr); ///< sameEpoch: the server kept the running subscription (no new start event)

  /// Select the audio track (server stream index) of the running subscription.
  bool SetAudioTrack(int index, std::string& error);
  /// Timeshift control (only with a timeshift buffer: see GetTimeshift().available)
  bool Pause(std::string& error);
  bool SetSpeed(int percent, std::string& error);
  /// Seek to an absolute position in emitted-dts ticks (90 kHz); landed: where the server went
  bool SeekTicks(int64_t ticks, int64_t& landedTicks, std::string& error);
  bool Live(std::string& error);
  TimeshiftInfo GetTimeshift();
  /// true if the server offers timeshift in this session (hello reply)
  bool ServerHasTimeshift() const { return m_serverTimeshift; }
  /// recording: duration from the start event (ms, 0 unknown) / the server sent "eof"
  int64_t RecordingDurationMs();
  bool Eof() const { return m_eof; }
  /// the server's audio offer has been answered (the track set is the negotiated one, not the fast-start track)
  bool AudioAnswered() const { return m_renegAnswered; }
  std::vector<AudioTrack> AudioTracks();
  int ActiveAudioIndex();

  /// Ask the server to keep these channels (max 2) ready for a quick tune. Fire and forget.
  void Prepare(const std::vector<std::string>& channels);
  /// liveness probe of the control channel: false when the server does not answer within timeoutMs
  bool Ping(int timeoutMs);

  /// Stop the subscription (the session stays). Does not wait for the reply.
  void Stop();

  /// DELETE the session and tear down the PeerConnection. Safe to call twice.
  void Close();

  bool IsOpen() const { return m_open; }
  uint32_t Epoch() const { return m_epoch; }
  /// The caps the server accepted in hello (empty if it did not say).
  std::vector<std::string> AcceptedCaps();
  bool PtsOffsetNegotiated() const { return m_ptsExtId > 0; }
  /// Video codec the session starts with (the first one of the answer's video m-line). The server may switch to
  /// another payload type of the m-line at any tune (RFC 3264 / RFC 8829), see SessionOffersCodec().
  Codec SessionVideoCodec() const { return m_sessionVideo; }
  /// true if the answer's video m-line carries the codec
  bool SessionOffersCodec(Codec c);
  /// Subscription progress of the current tune (event "status"): the longest a tune is waited for while the server
  /// reports progress.
  static constexpr int kTuneWaitCapMs = 20000;
  /// true if the server sends "status" events (accepted in hello, or one has arrived)
  bool StatusSupported() const { return m_statusOn; }
  /// 1: the server reports it is working on the tune, -1: it gave up, 0: nothing reported (an old server, or no status yet)
  int TuneProgress() const { return m_tuneProgress; }
  /// the last status token / text of the tune ("" if none)
  std::string TuneStatusText();
  /// forget the status of the previous tune (before a tune request)
  void ResetTuneProgress();
  /// true if the last POST/DELETE was authorized by a ticket
  bool UsedTicket() const { return m_usedTicket; }
  /// generic WHEP session: the resource URL (Location of the 201, absolute), the ETag, the ICE servers of the Link headers
  std::string ResourceUrl() const { return m_sessionPath; }
  bool IsGeneric() const { return m_cfg.generic; }
  bool TrickleUsed() const { return m_trickleOn; }
  /// monotonic time (NowUs) of the last RTP packet of any track, 0: none yet (watchdog of the demuxer)
  int64_t LastRtpUs() const { return m_lastRtpUs; }

  VideoInfo GetVideoInfo();
  Stats GetStats();
  /// Microseconds (monotonic clock) of events, for latency measurement. 0 = did not happen.
  int64_t PostStartUs() const { return m_tPost; }
  int64_t PostDoneUs() const { return m_tPostDone; }
  int64_t ConnectedUs() const { return m_tConnected; }
  int64_t ControlOpenUs() const { return m_tControl; }
  static int64_t NowUs();

  /// Self tests (digest vector, SPS parser, JSON). Returns the number of failures.
  static int SelfTest(std::string& out);

private:
  struct Track;
  struct Pending;
  static bool AnchorUsable(const Track& t);

  void Log(int level, const std::string& msg) const;
  bool AuthExchange(const std::string& method, const std::string& path, const std::string& contentType,
                    const std::string& body, int& status, std::string& respBody,
                    std::map<std::string, std::string>& respHeaders, std::string& error,
                    const std::string& extraHeaders = std::string());
  std::string CurrentTicket(bool refresh);
  void SendNoWait(const std::string& type, const std::string& fieldsJson);
  bool OpenOnce(const std::string& firstChannel, std::string& error);
  bool OpenGenericRest(const std::string& answer, std::string& error);
  void Preflight();
  void ParseLinks(const std::string& linkHeader);
  void ParseVideoAnswer(const std::string& sdp);
  void TrickleLoop();
  bool SendPatch(const std::string& body, std::string& error);
  std::string ResolveUrl(const std::string& ref) const;
  void SendPli(Track& t);
  void InitTracks();
  void ParseAudioAnswer(const std::string& sdp);
  void DepacketizeAudio(Track& t, RtpPacket& p, int64_t ext, OutBox& out, int64_t now);
  void EmitAudioFrame(Track& t, std::vector<uint8_t>&& frame, int64_t ext, int64_t arrival, int64_t now);
  void SetAudioPt(Track& t, int pt);
  // audio renegotiation (server offers, client answers; the negotiation thread does the work)
  void HandleOffer(const std::string& sdp);
  void RenegLoop();
  void SetupTrack(Track& t, std::shared_ptr<rtc::Track> rt);
  std::vector<Track*> AllTracks(); ///< needs m_mutex
  Track* AudioTrackByMid(const std::string& mid); ///< needs m_mutex
  void PublishAudioSet(const std::vector<AudioStream>& set, const char* why, bool force = false);
  void ApplyAudioMeta(const std::string& mid, const Json& a);
  void LogStats(int64_t now);
  bool TimeshiftReq(const std::string& type, const std::string& fields, Json& reply, std::string& error);
  void OnNalH265(Track& t, size_t nalStart, size_t nalLen);
  void DepacketizeH265(Track& t, RtpPacket& p);
  void DepacketizeMpv(Track& t, RtpPacket& p, int64_t ext, bool disc, OutBox& out, int64_t now);
  void FinishMpvUnit(Track& t, OutBox& out, int64_t now);
  void DepacketizeTs(Track& t, RtpPacket& p, int64_t ext, bool disc, OutBox& out, int64_t now);
  void EmitData(StreamType st, int pid, std::vector<uint8_t>&& data, int64_t tl, int64_t arrival);
  bool MapTimeline(int64_t tl, int64_t& ticks, uint32_t& seg);
  void FlushData(int64_t now);
  void ParseDataStreams(const Json& j, StartEvent& ev);
  void DepacketizeVp8(Track& t, RtpPacket& p);
  void DepacketizeVp9(Track& t, RtpPacket& p);
  void DepacketizeAv1(Track& t, RtpPacket& p);
  bool HttpExchange(const std::string& method, const std::string& path, const std::string& contentType,
                    const std::string& body, int& status, std::string& respBody,
                    std::map<std::string, std::string>& respHeaders, std::string& error,
                    const std::string& extraHeaders = std::string());
  std::string BuildOffer(bool& ok, std::string& error);
  void OnRtp(Track& t, const uint8_t* data, size_t len);
  void OnControl(const std::string& text);
  bool Request(const std::string& type, const std::string& fieldsJson, Json& reply, std::string& error,
               int timeoutMs);
  void WorkerLoop();
  void SendNack(Track& t, const std::vector<uint32_t>& seqs);
  void RequestKeyframe(Track& t, bool direct = false);
  void FlushOut(OutBox& out);

  void PushRtp(Track& t, RtpPacket&& p, OutBox& out, int64_t now);
  void DrainTrack(Track& t, OutBox& out, int64_t now);
  void UpdateJitterWait(Track& t);
  void DeliverRtp(Track& t, RtpPacket&& p, bool disc, OutBox& out, int64_t now);
  void DepacketizeVideo(Track& t, RtpPacket& p, int64_t ext, bool disc, OutBox& out, int64_t now);
  void OnNal(Track& t, size_t nalStart, size_t nalLen);
  void FinishVideoUnit(Track& t, OutBox& out, int64_t now);
  void EmitUnit(Track& t, EsPacket&& pkt, int64_t ext, bool hasOff, int32_t off, int64_t now);
  bool EnsureSync(Track& t, int64_t now);
  bool HoldForSegment(Track& t, int64_t ext, int64_t now);
  bool Ready(Track& t, int64_t now);
  void ApplyAnchors(const Json& j, bool isStart);
  int m_serverAnchors = 0; ///< 0 unknown, 1 the server sends timeline anchors, -1 it does not (guarded by m_mutex)
  bool m_haveBaseTl = false;
  int64_t m_baseTl = 0;
  void FinalizeUnit(Track& t, EsPacket&& pkt, int64_t ext, bool hasOff, int32_t off);
  void NewEpoch(uint32_t epoch);
  bool m_haveBase = false;
  int64_t m_baseUs = 0;

  Config m_cfg;
  PacketCb m_onPacket;
  StartCb m_onStart;
  SignalCb m_onSignal;
  DescrambleCb m_onDescramble;
  StatusCb m_onStatus;
  std::atomic<bool> m_statusOn{false};
  std::atomic<int> m_tuneProgress{0};
  std::string m_statusText; ///< guarded by m_infoMutex
  StopCb m_onStop;
  LogCb m_log;
  AudioSetCb m_onAudioSet;

  // http
  std::string m_host;
  int m_port = 80;
  std::string m_webroot;
  bool m_https = false;
  std::string m_sessionPath; ///< tvheadend: path of the session; generic: absolute URL of the WHEP resource
  std::string m_etag; ///< generic: ETag of the resource (If-Match of the trickle PATCH)
  std::string m_lastUrl; ///< URL the last HTTP exchange ended at (after redirects), base of a relative Location
  int m_syncDom = 0; ///< session time base: 0 undecided, 1 RTCP SR domain, 2 arrival domain (guarded by m_mutex)
  bool m_srDistrust = false;
  int64_t m_domOff = 0; ///< SR domain: offset added to the NTP time of a report
  void TrySrSwitch(int64_t now);
  void CapBuffers(Track& t, uint32_t ts, OutBox& out, int64_t now);
  void PushPending(Track& t, EsPacket&& pkt, int64_t ext, bool hasOff, int32_t off);
  void DrainPending(Track& t, int64_t now);
  bool AcceptRtp(Track& t, uint32_t ssrc, RtpPacket& p, OutBox& out, int64_t now);
  bool m_srImplausibleLogged = false; ///< the RTCP SR plausibility warning is logged once per session
  std::atomic<bool> m_trickleOn{false};
  std::atomic<bool> m_serverTrickle{false}; ///< OPTIONS: Accept-Patch lists application/trickle-ice-sdpfrag
  std::vector<std::string> m_linkIce; ///< ICE servers of the Link headers (rel="ice-server")
  struct VideoFmt
  {
    Codec codec = Codec::Unknown;
  };
  std::map<int, VideoFmt> m_videoPts; ///< payload type -> codec of the answer's video m-line (guarded by m_mutex)
  std::atomic<uint32_t> m_offeredCodecs{0}; ///< bit (1 << Codec) per codec in m_videoPts: read without m_mutex
  // trickle ICE (generic, PATCH): local candidates are sent after the POST returned
  std::mutex m_trickleMutex;
  std::vector<std::string> m_candQueue;
  std::string m_iceUfrag, m_icePwd, m_candMid;
  bool m_candDone = false;
  bool m_candPostDone = false;
  std::thread m_trickleThread;
  std::condition_variable m_trickleCv;
  bool m_stopTrickle = false;
  size_t m_iceUsed = 0; ///< ICE servers the PeerConnection was built with
  std::string m_authRealm, m_authNonce, m_authOpaque, m_authQop, m_authScheme;
  unsigned m_authNc = 0;
  bool m_noChallenge = false; ///< do not answer a 401 with credentials (ticket attempt)
  std::string m_ticket;
  int64_t m_ticketAt = 0;
  bool m_ticketOff = false; ///< the server rejected / does not know tickets
  std::atomic<bool> m_usedTicket{false};
  Codec m_sessionVideo = Codec::H264;

  // webrtc
  std::shared_ptr<rtc::PeerConnection> m_pc; ///< guarded by m_ptrMutex (copy with Pc())
  std::shared_ptr<rtc::DataChannel> m_dc; ///< guarded by m_ptrMutex (copy with Dc())
  std::mutex m_ptrMutex;
  std::shared_ptr<rtc::PeerConnection> Pc()
  {
    std::lock_guard<std::mutex> lk(m_ptrMutex);
    return m_pc;
  }
  std::shared_ptr<rtc::DataChannel> Dc()
  {
    std::lock_guard<std::mutex> lk(m_ptrMutex);
    return m_dc;
  }
  std::atomic<bool> m_abortHttp{false}; ///< cancels the HTTP exchanges in flight (Close)
  std::atomic<int64_t> m_deleteDeadlineUs{0};
  std::function<bool()> m_cancelFn; ///< Config::cancel or m_abortHttp
  std::unique_ptr<Track> m_video;
  std::unique_ptr<Track> m_mpv; ///< the "mpv" m-line (MPEG-1/2 video), null if not offered
  std::unique_ptr<Track> m_mp2t; ///< the "mp2t" m-line (subtitles, teletext, AIT), null if not offered
  std::atomic<bool> m_videoOnMpv{false}; ///< the video of the current start event is on the MPV m-line
  struct DataCtx; ///< transport stream demultiplexer of the MP2T track (needs m_mutex)
  std::unique_ptr<DataCtx> m_data;
  struct DataOut
  {
    StreamType st;
    int pid;
    std::vector<uint8_t> data;
    int64_t tl;
    int64_t arrival;
    uint32_t epoch;
  };
  std::deque<DataOut> m_dataPending; ///< units waiting for the video to define the stream time of the epoch (m_mutex)
  std::vector<DataStream> m_dataStreams; ///< of the last start event (m_infoMutex)
  Track* m_audio = nullptr; ///< the track of the first audio m-line (mid "audio"), m_audioTrks[0]
  std::vector<std::shared_ptr<Track>> m_audioTrks; ///< all audio tracks (guarded by m_mutex; never shrinks during a session)
  int m_ptsExtId = 0;

  // bandwidth feedback to the server: transport-wide congestion control (draft-holmer-rmcat-transport-wide-cc-
  // extensions, RTCP PT 205 FMT 15) when the answer carries the header extension, else REMB
  // (draft-alvestrand-rmcat-remb) when the answer has goog-remb
  int m_twccId = 0;
  bool m_rembOn = false;
  std::mutex m_bweMutex;
  std::shared_ptr<void> m_twcc; ///< whep_twcc_rx_t
  int64_t m_twccLastUs = 0;
  uint64_t m_twccFeedbacks = 0;
  uint64_t m_rembSent = 0;
  int64_t m_rembLastUs = 0;
  uint64_t m_rxWinBytes = 0;
  uint32_t m_rxWinPackets = 0;
  int64_t m_rxHighExt = -1, m_rxWinBase = -1;
  double m_rembBps = 0;
  void BweOnPacket(const uint8_t* d, size_t len, uint32_t ssrc, int64_t arrivalUs);
  void BweTick(int64_t now);
  struct AudioFmt
  {
    Codec codec = Codec::Unknown;
    int clock = 48000;
  };
  std::vector<int> m_audioPtOrder; ///< payload types of the answer's audio m-line in the server's order
  std::map<int, AudioFmt> m_audioPts; ///< payload type -> codec of the answer's / offers' audio m-lines (guarded by m_mutex)
  // renegotiation
  std::atomic<bool> m_renegOn{false}; ///< the server accepted the capability
  std::thread m_renegThread;
  std::mutex m_renegMutex;
  std::condition_variable m_renegCv;
  std::deque<std::string> m_offers;
  bool m_stopReneg = false;
  std::map<std::string, std::shared_ptr<rtc::Track>> m_rtcAudio; ///< remote m-lines (negotiation thread, Close)
  std::mutex m_setMutex;
  std::vector<AudioStream> m_audioSet; ///< the track set as last published (guarded by m_setMutex)
  std::string m_setSig;
  struct AudioMeta
  {
    int index = -1;
    std::string codec, config, lang, type;
    int channels = 0, rate = 0;
  };
  std::map<std::string, AudioMeta> m_meta; ///< per mid, from the start / audio events (guarded by m_infoMutex)
  std::atomic<bool> m_serverTimeshift{false};
  std::atomic<bool> m_eof{false};
  std::atomic<bool> m_renegAnswered{false};
  int64_t m_recDurationMs = 0; ///< guarded by m_infoMutex
  std::atomic<bool> m_failedEarly{false}; ///< PeerConnection failed before it connected
  std::atomic<bool> m_open{false};
  std::atomic<bool> m_closing{false};
  std::atomic<bool> m_connected{false};
  std::atomic<bool> m_dcOpen{false};
  std::atomic<int64_t> m_lastRtpUs{0};
  std::atomic<bool> m_gatherDone{false};
  std::atomic<int64_t> m_tPost{0}, m_tPostDone{0}, m_tConnected{0}, m_tControl{0};

  // control channel
  std::mutex m_ctlMutex;
  std::condition_variable m_ctlCv;
  std::map<int64_t, std::shared_ptr<Pending>> m_pending;
  int64_t m_nextId = 1;
  std::vector<std::string> m_accepted;
  std::atomic<uint32_t> m_epoch{0};
  // audio / timeshift state from the control channel (guarded by m_infoMutex; lock order: m_mutex -> m_infoMutex)
  std::vector<AudioTrack> m_audioTracks;
  int m_audioIndex = -1;
  std::string m_audioConfig;
  int m_audioChannels = 0, m_audioRate = 0;
  bool m_subTimeshift = false;
  bool m_haveTs = false;
  int64_t m_tsStartMs = 0, m_tsEndMs = 0, m_tsPosMs = 0, m_tsShiftMs = 0;
  bool m_tsFull = false;
  int m_tsSpeed = 100;
  int64_t m_tsDtsAtStatus = 0;
  std::atomic<int64_t> m_lastDts{NOPTS}; ///< last emitted dts of any stream
  std::atomic<uint32_t> m_audioGen{0}; ///< bumped by start/audio events
  // The emitted dts/pts are the server's stream (source) time: the same domain as the position / start /
  // end of the timeshift events, like the HTSP demuxer (a seek jumps in it, a pause does not). The
  // server's timeline events (source time = pts0 + dir * timeline * rate / 100, from the timeline
  // position from_tl on) give the mapping. m_dtsShift continues the domain over a new subscription
  // (epoch), whose source time starts anew. guarded by m_infoMutex.
  struct TlSeg
  {
    uint32_t epoch = 0;
    int64_t fromTl = 0, pts0 = 0;
    int rate = 100, dir = 1;
    uint32_t id = 0;
  };
  std::vector<TlSeg> m_segs;
  uint32_t m_segCounter = 0;
  bool m_awaitSeg = false; ///< a seek / live request is out: drop media until its timeline event
  bool m_awaitReplied = false; ///< the request is answered: the next timeline event is the one of the seek
  uint32_t m_awaitSegCount = 0; ///< m_segCounter at the request
  int64_t m_awaitSegUntilUs = 0;
  int64_t m_dropBeforeTl = INT64_MIN; ///< media of the timeline before this belongs to the position before the seek
  int64_t m_dtsShift = 0;
  uint32_t m_mapEpoch = 0xffffffffu; ///< epoch the shift was computed for
  int m_mapKind = -1; ///< 1: the timeline events map, 0: the legacy base
  uint32_t m_seqSeg = 0; ///< segment id of the last emitted unit
  std::atomic<uint32_t> m_emitSeg{0};
  std::mutex m_infoMutex;
  std::condition_variable m_infoCv;
  int64_t m_lastStatsUs = 0;
  Stats m_prevStats;
  std::atomic<bool> m_tuned{false};

  // media state (guarded by m_mutex)
  std::mutex m_mutex;
  Stats m_stats;
  VideoInfo m_videoInfo;
  bool m_waitKey = true; ///< drop video until a clean keyframe
  uint32_t m_curEpoch = 0;
  uint32_t m_wantEpoch = 0;
  std::mt19937 m_rng;

  // timers
  std::thread m_worker;
  std::condition_variable m_workCv;
  std::mutex m_workMutex;
  bool m_stopWorker = false;
  bool m_workKick = false; ///< wake the worker early (guarded by m_workMutex)
};

} // namespace whep
} // namespace tvheadend
