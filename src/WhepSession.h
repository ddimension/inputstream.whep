/*
 *  Playback engine of inputstream.whep: one WHEP session of a tvheadend recording (or live channel),
 *  turned into a demuxed packet stream with a Kodi-style stream list.
 *
 *  No Kodi dependencies (the Kodi adapter is WhepInputStream.cpp), so the logic can be run by the host
 *  test tool tests/whep-is-probe. Times handed out are in Kodi's STREAM_TIME_BASE (microseconds).
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */

#pragma once

#include "AudioDrift.h"
#include "WHEPTransport.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <vector>

namespace whepis
{

namespace w = tvheadend::whep;

struct Link; ///< a kept WHEP session (transport + callback routing), see WhepSession.cpp

/// What the playing addon hands over per playback (listitem properties "inputstream.whep.<name>", see addon.xml and
/// README.md); nothing is configured in this addon. pvr.hts uses url/ticket/user/pass/audio_*/prepare.
struct Params
{
  /// WHEP endpoint. Generic WHEP (RFC 9725): http://, https://, whep:// (= http://), wheps:// (= https://), optionally
  /// "|Header=Value&Header2=Value2" (Kodi's URL header syntax). tvheadend: http://host:port[/webroot]/whep/recording/<id>
  /// (or .../whep/channel/<n>)
  std::string url;
  /// auto: tvheadend for its /whep/channel|recording/ URLs, else generic. tvheadend: control DataChannel, timeline,
  /// timeshift, renegotiation. generic: a plain WHEP client without any extension.
  std::string mode = "auto";
  std::string ticket; ///< tvheadend: WHEP ticket (HTSP getTicket whep=1), may be empty
  std::string user, pass; ///< HTTP Digest / Basic credentials
  std::string bearer; ///< Authorization: Bearer <token>
  w::HttpFn http; ///< the HTTP client of the embedding application (Kodi VFS); empty: built-in (host tests)
  bool tlsVerify = true; ///< verify the certificate of https:// servers against the system CA store
  std::string caFile; ///< PEM file with the trusted server certificate(s) (self-signed / private CA), instead of the CA store
  std::vector<std::string> iceServers; ///< overrides the ICE servers of the server's Link headers
  bool lowLatency = false;
  bool offerH265 = true; ///< offer H.265 besides H.264 (tvheadend mode: the server then passes HEVC through)
  bool bandwidthAdaptation = true; ///< false: no transport-cc / REMB (opt-out of the server's bandwidth adaptation)
  std::vector<std::string> videoCodecs; ///< generic: offered video codecs in order (default h264 h265 vp8 vp9 av1)
  int trickle = -1; ///< generic: -1 auto, 0 never, 1 always (PATCH trickle-ice-sdpfrag)
  bool allTracks = true; ///< tvheadend: all audio tracks (false: only the best one)
  std::string audioLang; ///< tvheadend: preferred language, ISO 639-2
  std::string profile; ///< tvheadend: stream profile of the POST / tune ("" / "auto": the server chooses)
  std::vector<std::string> prepare; ///< tvheadend: channel numbers the server should keep ready (predicted zaps)
  long long startMs = 0; ///< recording: start playing at this position (catch-up of an EPG entry that begins inside the recording)
  /// The item allows passthrough of the realtime audio (Kodi: realtimeaudiopassthrough, see AudioDrift.h): AC-3 and
  /// E-AC-3 frames are dropped / repeated to hold the clock drift while this returns true for the codec (argument:
  /// E-AC-3) (Kodi passes the audio through). Empty: the drift is left to Kodi.
  std::function<bool(bool)> audioPassedThrough;
  int openTimeoutMs = 12000;
  int idleCloseS = 30; ///< a live tvheadend session is kept this long after the stream was closed (fast zapping)
};

struct StreamInfo
{
  unsigned id = 0;
  bool video = false;
  bool subtitle = false; ///< DVB subtitles (codec dvbsub, extradata composition / ancillary page ids)
  bool teletext = false; ///< teletext (Kodi's own teletext decoder; no codec)
  std::string codec; ///< FFmpeg codec name: h264, hevc, mpeg2video, vp8, vp9, av1, opus, pcm_mulaw, pcm_alaw, adpcm_g722, mp2, ac3, eac3, aac, dvbsub
  int width = 0, height = 0;
  float aspect = 0.0f;
  int fpsRate = 0, fpsScale = 0;
  int channels = 0, sampleRate = 0;
  std::string lang; ///< ISO 639-2
  std::string name; ///< title of the server's offer (i= line), e.g. "Deutsch - Audiodeskription (MP2 1.0)"
  bool visualImpaired = false, hearingImpaired = false, isDefault = false;
  bool accepted = true; ///< the answer takes the track
  std::vector<uint8_t> extradata; ///< video: decoder configuration (AV1: av1C), else empty
};

struct Packet
{
  enum Kind
  {
    Data,
    StreamChange ///< the stream list changed: ask for it again
  } kind = Data;
  int streamId = 0;
  double dts = 0, pts = 0; ///< STREAM_TIME_BASE units, NaN-free: ptsValid tells
  bool ptsValid = false;
  std::vector<uint8_t> data;
};

enum class ReadResult
{
  Packet,
  Idle, ///< nothing yet (the caller hands Kodi an empty packet)
  End ///< end of the recording / connection lost for good
};

class Session
{
public:
  using LogFn = std::function<void(int level, const std::string& msg)>; // 0 error .. 3 debug
  Session(const Params& p, LogFn log);
  ~Session();

  /// Connect, wait for the start event, the first picture (or audio for radio) and the negotiated audio tracks.
  bool Open(std::string& error);
  void Close();

  std::vector<StreamInfo> Streams();
  /// Kodi's selection: a disabled stream's packets are dropped, and a track which is not wanted is not taken by the
  /// next audio answer (the server re-offers when its stream set changes).
  void EnableStream(unsigned id, bool enable);
  bool OpenStream(unsigned id);

  ReadResult Read(Packet& out);
  void Flush(); ///< drop what is buffered
  void Abort(); ///< make a blocked Read return
  void Reset(); ///< clear the abort

  /// ms in the stream's time domain (0 .. duration). startPts: where the stream continues (STREAM_TIME_BASE).
  bool SeekMs(double ms, double& startPts);
  void SetSpeed(int speed); ///< Kodi's DVD_PLAYSPEED (1000 normal, 0 pause)

  int TotalTimeMs();
  int TimeMs();
  bool CanSeek();
  bool IsRecording() const { return m_recording; }
  bool IsLive() const { return !m_recording; }
  bool IsGeneric() const { return m_generic; } ///< a plain WHEP server (no tvheadend extensions)
  /// live timeshift: buffer range (STREAM_TIME_BASE) and the wall clock time of the live edge
  bool GetTimes(double& ptsBegin, double& ptsEnd, long long& startTime);
  bool IsTimeshifting();
  bool WasReused() const { return m_reused; }
  /// close every kept session (addon unload)
  static void ShutdownPool();
  w::WHEPTransport* Transport() { return m_tr; }
  /// the track set decision as the answer applied it (mid -> accepted), for tests
  std::set<std::string> RejectedMids();

  // transport callbacks (via the Link, which survives the Session)
  void OnPacket(w::EsPacket&& p);
  void OnStart(const w::StartEvent& ev);
  void OnStop(const std::string& reason);
  void OnTuneStatus();
  void OnAudioSet(const std::vector<w::AudioStream>& set);
  bool AcceptAudio(const w::AudioStream& s);
  void LogLine(int level, const std::string& msg) { if (m_log) m_log(level, msg); }

private:
  bool OpenLive(const std::string& base, const std::string& channel, std::string& error);
  bool Tune(const std::string& channel, bool& cold, std::string& error);
  bool StartLink(const std::string& base, const std::string& firstChannel, std::string& error);
  bool WaitForMedia(int timeoutMs, bool allowReconnect, bool& codecMismatch);
  bool EnsureTimeshift();
  void ResetStream();
  void Detach();
  std::string PoolKey(const std::string& base) const;
  std::shared_ptr<Link> LinkRef(); ///< copy for threads other than the one which opens / closes
  w::WHEPTransport* Tr() { return m_tr; }
  unsigned PidOfMid(const std::string& mid);
  void Rebuild(const w::EsPacket* video);
  void BuildVideo(const w::EsPacket& v);
  void Push(Packet&& pkt, size_t bytes);
  void ClearBuffer();
  bool DriftFilter(unsigned pid, const w::EsPacket& p, const Packet& pk);
  bool EnsureStarted(std::string& error);
  void Log(int level, const std::string& msg) { if (m_log) m_log(level, msg); }

  Params m_p;
  LogFn m_log;
  std::mutex m_linkMutex; ///< guards m_link (writers: Open / Close / Detach; readers on other threads: LinkRef)
  std::shared_ptr<Link> m_link;
  w::WHEPTransport* m_tr = nullptr; ///< the link's transport
  std::string m_recId, m_channel, m_base;
  uint32_t m_openEpoch = 0;
  bool m_reused = false;
  std::chrono::steady_clock::time_point m_lastTimesLog;

  std::mutex m_mutex;
  std::condition_variable m_cv;
  std::deque<Packet> m_buf;
  size_t m_bufBytes = 0;
  std::vector<StreamInfo> m_streams;
  struct Drift ///< drift control of one audio stream (DriftFilter)
  {
    AudioDrift ctl;
    uint32_t epoch = 0, seg = 0;
    bool dropping = false; ///< a dropped frame: its dependent E-AC-3 frames go too
    std::vector<Packet> copies; ///< a repeated frame (with its dependent frames), sent before the next one
  };
  std::map<unsigned, Drift> m_drift;
  std::vector<w::AudioStream> m_aset;
  std::vector<w::DataStream> m_dataStreams; ///< subtitles / teletext of the MP2T track (start event)
  void OnData(w::EsPacket&& p);
  std::map<std::string, unsigned> m_midPid;
  std::set<unsigned> m_disabled; ///< streams Kodi disabled
  std::set<std::string> m_unwanted; ///< audio mids Kodi does not use (declined by the next answer)
  bool m_selectionKnown = false; ///< Kodi made its first stream choice (OpenStream)
  bool m_accepting = false;
  bool m_streamsReady = false;
  bool m_dropVideoUntilKey = false;
  bool m_videoStartPending = false;
  bool m_audioOnly = false;
  bool m_noVideoStart = false;
  int64_t m_videoStart = w::NOPTS;
  uint32_t m_epoch = 0;
  w::Codec m_codec = w::Codec::Unknown;
  int m_width = 0, m_height = 0, m_fpsRate = 0, m_fpsScale = 0;
  float m_aspect = 0.0f;
  std::string m_signalledSig, m_audioSig;
  std::chrono::steady_clock::time_point m_changeDue;
  bool m_firstLogged[2] = {false, false};
  int64_t m_durationMs = 0;
  int64_t m_lastDts = w::NOPTS; ///< last dts handed to Kodi (ticks)
  bool m_recording = false;
  std::chrono::steady_clock::time_point m_audioSeenAt{}; ///< generic: first audio before the first picture
  bool m_generic = false;
  std::string m_genericUrl;
  std::vector<std::pair<std::string, std::string>> m_headers;
  std::vector<uint8_t> m_extra; ///< video extradata of the current picture format
  bool m_eof = false;
  bool m_failed = false;
  bool m_reconnected = false;
  std::atomic<bool> m_aborted{false};
  std::atomic<bool> m_open{false};
};

} // namespace whepis
