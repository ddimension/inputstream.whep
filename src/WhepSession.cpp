/*
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "WhepSession.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <ctime>
#include <thread>

namespace whepis
{

namespace
{
constexpr unsigned PID_VIDEO = 1000;
constexpr unsigned PID_AUDIO_BASE = 1100; // m-line "audio" = 1100, "tvh-aN" = 1100 + N
constexpr unsigned PID_DATA_BASE = 2000; // subtitle / teletext streams of the MP2T track: 2000 + the PID of the transport stream
constexpr size_t MAX_BUFFER_BYTES = 24 * 1024 * 1024;
constexpr int RECONNECT_WINDOW_S = 60; // a lost connection is retried this long (network drop, server restart / update)

// an answer which a retry does not change: not authorized (ticket gone), forbidden, the recording / channel is gone
bool NonRetryable(const std::string& err)
{
  for (const char* c : {"HTTP 401", "HTTP 403", "HTTP 404"})
  {
    const size_t p = err.find(c);
    if (p != std::string::npos && (p + 8 == err.size() || !std::isdigit(static_cast<unsigned char>(err[p + 8]))))
      return true;
  }
  return false;
}

inline double TicksToStreamTime(int64_t t90k)
{
  return static_cast<double>(t90k) * 1000000.0 / 90000.0; // STREAM_TIME_BASE
}

const char* CodecName(w::Codec c)
{
  switch (c)
  {
    case w::Codec::H264: return "h264";
    case w::Codec::H265: return "hevc";
    case w::Codec::Mpeg2: return "mpeg2video";
    case w::Codec::Mpa: return "mp2";
    case w::Codec::Ac3: return "ac3";
    case w::Codec::Eac3: return "eac3";
    case w::Codec::Aac:
    case w::Codec::Latm: return "aac";
    case w::Codec::Opus: return "opus";
    case w::Codec::Vp8: return "vp8";
    case w::Codec::Vp9: return "vp9";
    case w::Codec::Av1: return "av1";
    case w::Codec::Pcmu: return "pcm_mulaw";
    case w::Codec::Pcma: return "pcm_alaw";
    case w::Codec::G722: return "adpcm_g722";
    default: return "";
  }
}
} // namespace

Session::Session(const Params& p, LogFn log) : m_p(p), m_log(std::move(log)) {}

Session::~Session()
{
  Close();
}

unsigned Session::PidOfMid(const std::string& mid)
{
  auto it = m_midPid.find(mid);
  if (it != m_midPid.end())
    return it->second;
  unsigned pid;
  if (mid == "audio")
    pid = PID_AUDIO_BASE;
  else if (mid.compare(0, 5, "tvh-a") == 0 && std::atoi(mid.c_str() + 5) > 0 && std::atoi(mid.c_str() + 5) < 90)
    pid = PID_AUDIO_BASE + static_cast<unsigned>(std::atoi(mid.c_str() + 5));
  else
  {
    pid = 1200;
    for (const auto& kv : m_midPid)
      pid = std::max(pid, kv.second + 1);
  }
  m_midPid[mid] = pid;
  return pid;
}

// The answer's decision for an audio m-line of the server's offer (called by the negotiation thread).
bool Session::AcceptAudio(const w::AudioStream& s)
{
  std::lock_guard<std::mutex> lk(m_mutex);
  if (!m_p.allTracks)
    return s.rank == 0;
  // Kodi's selection: tracks it does not play are declined by the answer (at the first offer Kodi has not
  // chosen yet: all are taken, which is what lets it list them)
  return !(m_selectionKnown && m_unwanted.count(s.mid));
}

// ------------------------------------------------------------ session pool
//
// One live WHEP session per server+user stays in this addon process after the stream was closed: Kodi closes
// and reopens the inputstream on every channel switch, the next Open attaches to the kept session and tunes it
// (no new SDP / ICE / DTLS). The Link owns the transport and routes its callbacks to the attached Session.

struct Link
{
  std::string key;
  std::unique_ptr<w::WHEPTransport> tr;
  std::atomic<Session*> owner{nullptr};
  std::mutex callMutex; ///< held while a callback runs: Detach waits for it
  std::atomic<time_t> idleSince{0};
  int idleCloseS = 30;
  std::atomic<bool> failed{false};
};

namespace
{
// Teardown of a transport (DELETE of the session, threads, peer connection) runs on a helper thread: the Kodi thread
// which closes a stream (stop, zap) must not wait for a network round trip. ShutdownPool waits for the helpers.
std::mutex g_tdMutex;
std::condition_variable g_tdCv;
int g_tdRunning = 0;

void CloseLinkAsync(std::shared_ptr<Link> l)
{
  if (!l || !l->tr)
    return;
  {
    std::lock_guard<std::mutex> lk(g_tdMutex);
    g_tdRunning++;
  }
  try
  {
    std::thread(
        [l]() mutable
        {
          l->tr->Close();
          l.reset();
          std::lock_guard<std::mutex> lk(g_tdMutex);
          g_tdRunning--;
          g_tdCv.notify_all();
        })
        .detach();
  }
  catch (...)
  {
    l->tr->Close(); // no thread: synchronous (Close is bounded)
    std::lock_guard<std::mutex> lk(g_tdMutex);
    g_tdRunning--;
  }
}

void WaitTeardowns(int ms)
{
  std::unique_lock<std::mutex> lk(g_tdMutex);
  g_tdCv.wait_for(lk, std::chrono::milliseconds(ms), [] { return g_tdRunning == 0; });
}

struct Pool
{
  std::mutex m;
  std::condition_variable cv;
  std::map<std::string, std::shared_ptr<Link>> links;
  std::thread reaper;
  bool stop = false;

  void Start()
  {
    if (reaper.joinable())
      return;
    stop = false;
    reaper = std::thread(
        [this]
        {
          std::unique_lock<std::mutex> lk(m);
          while (!stop)
          {
            cv.wait_for(lk, std::chrono::seconds(2));
            const time_t now = std::time(nullptr);
            for (auto it = links.begin(); it != links.end();)
            {
              Link& l = *it->second;
              const time_t since = l.idleSince;
              if (!l.owner.load() && since != 0 && now - since >= l.idleCloseS)
              {
                std::shared_ptr<Link> dead = it->second;
                it = links.erase(it);
                lk.unlock();
                dead->tr->Close();
                dead.reset();
                lk.lock();
                it = links.begin(); // the map changed while unlocked
              }
              else
                ++it;
            }
          }
        });
  }
  ~Pool() { Shutdown(); }
  void Shutdown()
  {
    std::map<std::string, std::shared_ptr<Link>> all;
    {
      std::lock_guard<std::mutex> lk(m);
      stop = true;
      all.swap(links);
    }
    cv.notify_all();
    if (reaper.joinable())
      reaper.join();
    for (auto& kv : all)
      if (kv.second->tr)
        kv.second->tr->Close();
    all.clear();
    WaitTeardowns(3000);
  }
};
Pool& ThePool()
{
  static Pool p;
  return p;
}
} // namespace

void Session::ShutdownPool()
{
  ThePool().Shutdown();
}

std::shared_ptr<Link> Session::LinkRef()
{
  std::lock_guard<std::mutex> lk(m_linkMutex);
  return m_link;
}

std::set<std::string> Session::RejectedMids()
{
  std::set<std::string> r;
  auto l = LinkRef();
  if (!l)
    return r;
  for (const auto& a : l->tr->AudioStreams())
    if (!a.accepted)
      r.insert(a.mid);
  return r;
}

void Session::ResetStream()
{
  std::lock_guard<std::mutex> lk(m_mutex);
  m_streams.clear();
  m_aset.clear();
  m_dataStreams.clear();
  m_disabled.clear();
  m_unwanted.clear();
  m_selectionKnown = false;
  m_streamsReady = false;
  m_dropVideoUntilKey = false;
  m_videoStartPending = false;
  m_audioOnly = false;
  m_noVideoStart = false;
  m_videoStart = w::NOPTS;
  m_epoch = 0;
  m_openEpoch = 0;
  m_codec = w::Codec::Unknown;
  m_signalledSig.clear();
  m_audioSig.clear();
  m_firstLogged[0] = m_firstLogged[1] = false;
  m_audioSeenAt = {};
  m_durationMs = 0;
  m_lastDts = w::NOPTS;
  m_eof = false;
  m_failed = false;
  ClearBuffer();
}

// the transport's callbacks reach the attached session, a detached link drops them
static w::Config LinkConfig(const Params& p, const std::shared_ptr<Link>& link, const std::string& base, bool recording,
                            const std::string& recId, bool generic, const std::string& genericUrl,
                            const std::vector<std::pair<std::string, std::string>>& headers)
{
  w::Config cfg;
  cfg.baseUrl = base;
  cfg.user = p.user;
  cfg.pass = p.pass;
  cfg.ticket = p.ticket;
  cfg.renegotiation = true;
  cfg.audioAllTracks = p.allTracks;
  cfg.audioLang = p.audioLang;
  cfg.channelPost = !recording;
  cfg.recordingId = recId;
  cfg.bearer = p.bearer;
  cfg.http = p.http;
  cfg.tlsVerify = p.tlsVerify;
  cfg.caFile = p.caFile;
  cfg.iceServers = p.iceServers;
  cfg.videoCodecs = p.videoCodecs;
  cfg.trickle = p.trickle;
  cfg.lowLatency = p.lowLatency;
  cfg.bandwidthAdaptation = p.bandwidthAdaptation;
  cfg.offerH265 = p.offerH265;
  cfg.profile = p.profile;
  cfg.headers = headers;
  if (p.lowLatency)
  {
    cfg.reorderWaitMs = 30;
    cfg.reorderMaxMs = 100;
    cfg.nackDelayMs = 15;
    cfg.srWaitMs = 600;
  }
  if (generic)
  {
    cfg.generic = true;
    cfg.url = genericUrl;
    cfg.renegotiation = false;
  }
  Link* l = link.get();
  cfg.audioAccept = [l](const w::AudioStream& s)
  {
    std::lock_guard<std::mutex> lk(l->callMutex);
    Session* o = l->owner;
    return o ? o->AcceptAudio(s) : true;
  };
  return cfg;
}

// the log goes to the attached session (a kept session without one does not log: no dangling Session)
static void SetLinkLog(Link* l)
{
  l->tr->SetLogCallback([l](int lvl, const std::string& m)
                        {
                          std::lock_guard<std::mutex> lk(l->callMutex);
                          if (Session* o = l->owner)
                            o->LogLine(lvl, "whep: " + m);
                        });
}

static void RouteCallbacks(Link* l)
{
  w::WHEPTransport& t = *l->tr;
  t.SetPacketCallback([l](w::EsPacket&& p)
                      {
                        std::lock_guard<std::mutex> lk(l->callMutex);
                        if (Session* o = l->owner)
                          o->OnPacket(std::move(p));
                      });
  t.SetStartCallback([l](const w::StartEvent& e)
                     {
                       std::lock_guard<std::mutex> lk(l->callMutex);
                       if (Session* o = l->owner)
                         o->OnStart(e);
                     });
  t.SetStopCallback([l](const std::string& r)
                    {
                      if (r == "connection lost")
                        l->failed = true;
                      std::lock_guard<std::mutex> lk(l->callMutex);
                      if (Session* o = l->owner)
                        o->OnStop(r);
                    });
  t.SetStatusCallback([l](const w::StatusEvent&)
                      {
                        // a tune the server gave up wakes the waiting open
                        std::lock_guard<std::mutex> lk(l->callMutex);
                        if (Session* o = l->owner)
                          o->OnTuneStatus();
                      });
  t.SetAudioSetCallback([l](const std::vector<w::AudioStream>& s)
                        {
                          std::lock_guard<std::mutex> lk(l->callMutex);
                          if (Session* o = l->owner)
                            o->OnAudioSet(s);
                        });
}

void Session::Detach()
{
  if (!m_link)
    return;
  m_link->owner = nullptr;
  { std::lock_guard<std::mutex> lk(m_link->callMutex); } // a callback in flight is done
  std::lock_guard<std::mutex> ll(m_linkMutex);
  m_link.reset();
  m_tr = nullptr;
}

// A kept session is reused only by a playback with the same server, user, credentials and transport settings
// (TLS verification / CA file, profile, tracks, ICE servers, ...): otherwise a session built with
// tls_verify=false, an old CA file or another user would be handed to a caller which asked for something else.
std::string Session::PoolKey(const std::string& base) const
{
  std::string k = base + "|" + m_p.user + "|" + m_p.bearer + "|" + m_p.pass + "|" + (m_p.tlsVerify ? "v" : "n") + "|" +
                  m_p.caFile + "|" + m_p.audioLang + "|" + m_p.profile + "|" +
                  (m_p.allTracks ? "all" : "best") + "|" + (m_p.bandwidthAdaptation ? "b" : "-") + (m_p.offerH265 ? "h" : "-") + "|" +
                  (m_p.lowLatency ? "l" : "-") + "|" + m_p.mode;
  for (const auto& i : m_p.iceServers)
    k += "|" + i;
  for (const auto& h : m_headers)
    k += "|" + h.first + "=" + h.second;
  // the key stays in memory only; the credentials are folded into a hash, not kept as such
  return base + "|" + m_p.user + "|" + std::to_string(std::hash<std::string>()(k));
}

bool Session::StartLink(const std::string& base, const std::string& firstChannel, std::string& error)
{
  auto link = std::make_shared<Link>();
  link->key = PoolKey(base);
  link->idleCloseS = m_p.idleCloseS;
  w::Config cfg = LinkConfig(m_p, link, base, m_recording, m_recId, m_generic, m_genericUrl, m_headers);
  link->tr.reset(new w::WHEPTransport(cfg));
  RouteCallbacks(link.get());
  SetLinkLog(link.get());
  {
    std::lock_guard<std::mutex> lk(m_mutex);
    m_accepting = true; // the first media can precede Open's return
  }
  link->owner = this;
  {
    std::lock_guard<std::mutex> ll(m_linkMutex);
    m_link = link;
    m_tr = link->tr.get();
  }
  if (!link->tr->Open(firstChannel, error))
  {
    Detach();
    CloseLinkAsync(link);
    return false;
  }
  return true;
}

// Tune the kept session, or start one with the channel. cold: the server did not have it prepared.
bool Session::Tune(const std::string& channel, bool& cold, std::string& error)
{
  const std::string key = PoolKey(m_base);
  std::shared_ptr<Link> kept;
  {
    Pool& pool = ThePool();
    std::lock_guard<std::mutex> lk(pool.m);
    auto it = pool.links.find(key);
    if (it != pool.links.end() && !it->second->owner.load())
    {
      kept = it->second;
      pool.links.erase(it);
    }
  }
  if (kept && kept->tr->IsOpen() && !kept->failed)
  {
    ResetStream();
    kept->owner = this;
    kept->idleSince = 0;
    {
      std::lock_guard<std::mutex> ll(m_linkMutex);
      m_link = kept;
      m_tr = kept->tr.get();
    }
    {
      std::lock_guard<std::mutex> lk(m_mutex);
      m_openEpoch = m_tr->Epoch() + 1; // media of the previous channel is ignored
      m_accepting = true;
    }
    bool prepared = false;
    if (m_tr->Tune(channel, m_p.profile, error, 3000, &prepared))
    {
      cold = !prepared;
      m_reused = true;
      Log(2, "whep: channel " + channel + " tuned on the kept session (" + (prepared ? "prepared" : "cold") + ")");
      return true;
    }
    Log(1, "whep: tune of channel " + channel + " failed (" + error + "), new session");
    Detach();
    ResetStream(); // the epoch filter of the failed tune must not drop the media of the new session
    CloseLinkAsync(kept);
  }
  else if (kept)
    CloseLinkAsync(kept);
  cold = true;
  m_reused = false;
  return StartLink(m_base, channel, error);
}

bool Session::WaitForMedia(int timeoutMs, bool allowReconnect, bool& codecMismatch)
{
  std::unique_lock<std::mutex> lk(m_mutex);
  codecMismatch = false;
  // A server which answered with H.265 only cannot carry an H.264 channel (the start event has no video): a new
  // session (new POST) lets it choose the codec again. With both codecs in the answer there is no mismatch: the
  // server switches the payload type.
  auto mismatch = [&] {
    return allowReconnect && m_noVideoStart && !m_streamsReady && m_tr && m_tr->SessionVideoCodec() == w::Codec::H265 &&
           !m_tr->SessionOffersCodec(w::Codec::H264);
  };
  auto done = [&] { return mismatch() || m_streamsReady || m_aborted.load() || m_failed || (m_tr && m_tr->TuneProgress() < 0); };
  // While the server reports progress for the tune (tuning, grace period, descrambler / tuner retries: event
  // "status"), the wait goes on up to kTuneWaitCapMs. An old server (no status) is waited for timeoutMs.
  const auto t0 = std::chrono::steady_clock::now();
  auto deadline = t0 + std::chrono::milliseconds(timeoutMs);
  bool logged = false;
  for (;;)
  {
    m_cv.wait_until(lk, deadline, done);
    if (done())
      break;
    const auto now = std::chrono::steady_clock::now();
    if (now < deadline)
      continue;
    const auto cap = t0 + std::chrono::milliseconds(w::WHEPTransport::kTuneWaitCapMs);
    if (!m_tr || m_tr->TuneProgress() <= 0 || now >= cap)
      break;
    if (!logged)
    {
      logged = true;
      Log(2, "whep: no media after " + std::to_string(timeoutMs) + " ms, the server reports: " + m_tr->TuneStatusText() +
                 ": waiting (up to " + std::to_string(w::WHEPTransport::kTuneWaitCapMs) + " ms)");
    }
    deadline = std::min(cap, now + std::chrono::milliseconds(1000));
  }
  if (m_streamsReady)
    return true;
  codecMismatch = mismatch();
  return false;
}

bool Session::Open(std::string& error)
{
  Close();
  // m_aborted is cleared by Reset() only (Kodi's DemuxReset): an abort issued while a reconnect runs must survive it
  std::string url = m_p.url;
  // Kodi's URL header syntax: "<url>|Header=Value&Header2=Value2" (values percent-encoded)
  m_headers.clear();
  {
    const size_t bar = url.find('|');
    if (bar != std::string::npos)
    {
      std::string hs = url.substr(bar + 1);
      url.resize(bar);
      auto dec = [](const std::string& in)
      {
        std::string o;
        for (size_t i = 0; i < in.size(); i++)
          if (in[i] == '%' && i + 2 < in.size() + 0 && std::isxdigit(static_cast<unsigned char>(in[i + 1])) &&
              std::isxdigit(static_cast<unsigned char>(in[i + 2])))
          {
            o += static_cast<char>(std::strtol(in.substr(i + 1, 2).c_str(), nullptr, 16));
            i += 2;
          }
          else
            o += in[i];
        return o;
      };
      size_t p = 0;
      while (p < hs.size())
      {
        size_t e = hs.find('&', p);
        std::string kv = hs.substr(p, e == std::string::npos ? std::string::npos : e - p);
        size_t eq = kv.find('=');
        if (eq != std::string::npos && eq > 0)
          m_headers.emplace_back(dec(kv.substr(0, eq)), dec(kv.substr(eq + 1)));
        if (e == std::string::npos)
          break;
        p = e + 1;
      }
    }
  }
  // whep:// and wheps:// are the (optional) protocol names of this addon: http / https underneath
  if (url.compare(0, 7, "whep://") == 0)
    url = "http://" + url.substr(7);
  else if (url.compare(0, 8, "wheps://") == 0)
    url = "https://" + url.substr(8);
  std::string mode = m_p.mode;
  std::transform(mode.begin(), mode.end(), mode.begin(), [](unsigned char c) { return std::tolower(c); });
  const bool tvhUrl = url.find("/whep/recording/") != std::string::npos || url.find("/whep/channel/") != std::string::npos;
  m_generic = mode == "generic" || (mode != "tvheadend" && !tvhUrl);
  std::string channel;
  m_recording = false;
  m_recId.clear();
  m_channel.clear();
  m_extra.clear();
  if (url.compare(0, 7, "http://") != 0 && url.compare(0, 8, "https://") != 0)
  {
    error = "not a WHEP URL (http://, https://, whep://, wheps://): " + url.substr(0, url.find('?'));
    return false;
  }
  if (m_generic)
  {
    m_genericUrl = url;
    m_base = url;
  }
  else
  {
    // tvheadend: <base>/whep/recording/<id> or <base>/whep/channel/<n>
    const size_t q = url.find('?');
    if (q != std::string::npos)
      url.resize(q);
    size_t pos;
    if ((pos = url.find("/whep/recording/")) != std::string::npos)
    {
      m_base = url.substr(0, pos);
      m_recId = url.substr(pos + 16);
      m_recording = true;
    }
    else if ((pos = url.find("/whep/channel/")) != std::string::npos)
    {
      m_base = url.substr(0, pos);
      channel = url.substr(pos + 14);
      m_channel = channel;
    }
    else
    {
      error = "tvheadend mode needs a /whep/recording/<id> or /whep/channel/<n> URL: " + url;
      return false;
    }
    if (m_recording && m_recId.empty())
    {
      error = "no recording id in the URL";
      return false;
    }
  }
  ResetStream();
  m_reused = false;

  bool ok;
  if (m_generic)
    ok = StartLink(m_genericUrl, "", error) && EnsureStarted(error);
  else if (m_recording)
    ok = StartLink(m_base, "", error) && EnsureStarted(error);
  else
  {
    bool cold = true, mismatch = false;
    ok = Tune(channel, cold, error);
    if (ok)
    {
      ok = WaitForMedia(cold ? 5000 : 3000, true, mismatch);
      if (!ok && mismatch && !m_aborted)
      {
        Log(2, "whep: channel " + channel + " is not H.265 but the session is: new session");
        Detach();
        ResetStream();
        ok = StartLink(m_base, channel, error) && WaitForMedia(5000, false, mismatch);
      }
      if (!ok && error.empty())
        error = m_aborted ? "aborted" : "no media from the server";
      if (ok)
        ok = EnsureStarted(error);
    }
  }
  if (!ok)
  {
    if (m_tr)
      m_tr->Stop();
    // a session which does not work is not kept
    if (m_link)
    {
      std::shared_ptr<Link> l = m_link;
      Detach();
      CloseLinkAsync(l);
    }
    return false;
  }
  m_open = true;
  if (!m_recording && !m_generic && !m_p.prepare.empty())
    m_tr->Prepare(m_p.prepare);
  if (m_recording && m_p.startMs > 0)
  {
    // catch-up: the programme starts inside the recording (pre-padding): continue there, before Kodi reads the first packet
    double sp = 0;
    bool ok = false;
    for (int i = 0; i < 30 && !ok && !m_aborted.load(); i++)
    {
      if (m_tr->GetTimeshift().valid || i >= 25)
        ok = SeekMs(static_cast<double>(m_p.startMs), sp);
      if (!ok)
        std::this_thread::sleep_for(std::chrono::milliseconds(100)); // the first timeline event of the stream
    }
    Log(ok ? 2 : 1, std::string("whep: start offset ") + std::to_string(m_p.startMs) + " ms: " + (ok ? "ok" : "seek failed, playing from the start"));
  }
  return true;
}

// the negotiated audio tracks (the offer comes with the start of the stream): Kodi should see them at once
bool Session::EnsureStarted(std::string& error)
{
  const auto t0 = std::chrono::steady_clock::now();
  std::unique_lock<std::mutex> lk(m_mutex);
  if (m_generic)
  {
    // a server which negotiated video but only sends audio (an audio-only source): after a while play the audio
    while (!m_streamsReady && !m_aborted.load() && !m_failed &&
           std::chrono::steady_clock::now() - t0 < std::chrono::milliseconds(m_p.openTimeoutMs))
    {
      m_cv.wait_for(lk, std::chrono::milliseconds(100), [&] { return m_streamsReady || m_aborted.load() || m_failed; });
      if (!m_streamsReady && m_audioSeenAt.time_since_epoch().count() != 0 &&
          std::chrono::steady_clock::now() - m_audioSeenAt > std::chrono::seconds(3))
      {
        Log(2, "whep: audio but no video from the server: audio only");
        m_noVideoStart = true;
        w::EsPacket none;
        BuildVideo(none);
        m_audioOnly = true;
        m_streamsReady = true;
      }
    }
    if (!m_streamsReady)
    {
      error = m_aborted ? "aborted" : "no media from the server";
      return false;
    }
    m_signalledSig = m_audioSig;
    return true;
  }
  if (!m_streamsReady && (!m_cv.wait_for(lk, std::chrono::milliseconds(m_p.openTimeoutMs),
                                         [&] { return m_streamsReady || m_aborted.load() || m_failed; }) ||
                          !m_streamsReady))
  {
    error = m_aborted ? "aborted" : "no media from the server";
    return false;
  }
  if (m_recording && m_tr->RenegotiationActive())
  {
    m_cv.wait_until(lk, t0 + std::chrono::milliseconds(1500),
                    [&] { return m_tr->AudioAnswered() || m_aborted.load() || m_failed; });
    if (m_tr->AudioAnswered())
      m_cv.wait_for(lk, std::chrono::milliseconds(150), [&] { return m_aborted.load(); }); // let the set settle
    m_signalledSig = m_audioSig;
  }
  if (m_recording)
    m_durationMs = m_tr->RecordingDurationMs();
  return true;
}

void Session::Close()
{
  m_open = false;
  {
    std::lock_guard<std::mutex> lk(m_mutex);
    m_accepting = false;
    m_streamsReady = false;
    ClearBuffer();
  }
  m_cv.notify_all();
  if (!m_link)
    return;
  std::shared_ptr<Link> l = m_link;
  const bool keep = !m_recording && !m_generic && l->tr->IsOpen() && !l->failed && m_p.idleCloseS > 0;
  if (keep)
    l->tr->Stop(); // end the subscription, keep the session
  Detach();
  if (keep)
  {
    l->idleSince = std::time(nullptr);
    Pool& pool = ThePool();
    std::shared_ptr<Link> old;
    {
      std::lock_guard<std::mutex> lk(pool.m);
      auto it = pool.links.find(l->key);
      if (it != pool.links.end())
        old = it->second;
      pool.links[l->key] = l;
      pool.Start();
    }
    if (old && old != l)
      CloseLinkAsync(old);
    pool.cv.notify_all();
  }
  else
    CloseLinkAsync(l);
}

void Session::ClearBuffer()
{
  m_buf.clear();
  m_bufBytes = 0;
  m_drift.clear();
}

void Session::Flush()
{
  std::lock_guard<std::mutex> lk(m_mutex);
  ClearBuffer();
}

void Session::Abort()
{
  m_aborted = true;
  m_cv.notify_all();
}

void Session::Reset()
{
  m_aborted = false;
}

std::vector<StreamInfo> Session::Streams()
{
  std::lock_guard<std::mutex> lk(m_mutex);
  return m_streams;
}

void Session::EnableStream(unsigned id, bool enable)
{
  std::lock_guard<std::mutex> lk(m_mutex);
  std::string mid;
  for (const auto& kv : m_midPid)
    if (kv.second == id)
      mid = kv.first;
  m_drift.erase(id); // a pending repeat must not come back with a later frame
  if (enable)
  {
    m_disabled.erase(id);
    m_unwanted.erase(mid);
  }
  else
  {
    m_disabled.insert(id);
    if (!mid.empty())
      m_unwanted.insert(mid);
  }
  Log(2, "whep: stream " + std::to_string(id) + (enable ? " enabled" : " disabled") + (mid.empty() ? "" : " (" + mid + ")"));
}

bool Session::OpenStream(unsigned id)
{
  std::lock_guard<std::mutex> lk(m_mutex);
  m_selectionKnown = true;
  m_disabled.erase(id);
  for (const auto& kv : m_midPid)
    if (kv.second == id)
      m_unwanted.erase(kv.first);
  for (const auto& s : m_streams)
    if (s.id == id)
      return true;
  return false;
}

// ------------------------------------------------------------ stream list

void Session::BuildVideo(const w::EsPacket& v)
{
  m_codec = v.codec;
  m_width = v.width;
  m_height = v.height;
  m_aspect = 0.0f;
  if (v.codec != w::Codec::Unknown && v.height > 0)
  {
    if (v.sarNum > 0 && v.sarDen > 0)
      m_aspect = static_cast<float>(static_cast<double>(v.width) * v.sarNum / (static_cast<double>(v.height) * v.sarDen));
    else if (v.height >= 720)
      m_aspect = static_cast<float>(v.width) / static_cast<float>(v.height);
  }
  m_fpsRate = v.fpsNum;
  m_fpsScale = v.fpsDen;
  m_extra = v.extradata;
  Rebuild(&v);
}

// the stream list from the current state: video and one audio stream per track (best first)
void Session::Rebuild(const w::EsPacket*)
{
  m_streams.clear();
  if (m_codec != w::Codec::Unknown)
  {
    StreamInfo v;
    v.id = PID_VIDEO;
    v.video = true;
    v.codec = CodecName(m_codec);
    v.width = m_width;
    v.height = m_height;
    v.aspect = m_aspect;
    v.fpsRate = m_fpsRate;
    v.fpsScale = m_fpsScale;
    v.extradata = m_extra;
    m_streams.push_back(v);
  }
  bool first = true;
  for (const auto& t : m_aset)
  {
    const std::string cn = CodecName(t.codec);
    if (cn.empty())
      continue;
    // tracks the answer did not take are not offered (no data would come), except those Kodi itself dropped
    if (!t.accepted && !m_unwanted.count(t.mid))
      continue;
    StreamInfo a;
    a.id = PidOfMid(t.mid);
    a.codec = cn;
    a.channels = t.channels > 0 ? t.channels : 2;
    a.sampleRate = t.sampleRate > 0 ? t.sampleRate : 48000;
    a.lang = t.lang.substr(0, 3);
    a.name = t.title;
    a.visualImpaired = t.type == "visually-impaired";
    a.hearingImpaired = t.type == "hearing-impaired";
    a.accepted = t.accepted;
    a.isDefault = first;
    first = false;
    m_streams.push_back(a);
  }
  // DVB subtitles and teletext of the MP2T track (the AIT has no Kodi stream type: HbbTV is not supported by Kodi)
  for (const auto& d : m_dataStreams)
  {
    if (d.kind == w::DataStream::Ait)
      continue;
    StreamInfo s;
    s.id = PID_DATA_BASE + static_cast<unsigned>(d.pid);
    if (d.kind == w::DataStream::Subtitle)
    {
      s.subtitle = true;
      s.codec = "dvbsub";
      s.lang = d.lang.substr(0, 3);
      s.hearingImpaired = d.subtitlingType >= 0x20 && d.subtitlingType <= 0x25;
      // FFmpeg's dvbsub decoder: composition_page_id and ancillary_page_id, 16 bit big endian each
      s.extradata = {static_cast<uint8_t>(d.compositionId >> 8), static_cast<uint8_t>(d.compositionId),
                     static_cast<uint8_t>(d.ancillaryId >> 8), static_cast<uint8_t>(d.ancillaryId)};
    }
    else
    {
      s.teletext = true;
      s.codec = "teletext";
      if (!d.pages.empty())
        s.lang = d.pages.front().lang.substr(0, 3);
    }
    m_streams.push_back(s);
  }
  std::string sig;
  for (const auto& s : m_streams)
    if (!s.video)
      sig += std::to_string(s.id) + "/" + s.codec + "/" + s.lang + "/" + s.name + ";";
  m_audioSig = sig;
}

void Session::OnAudioSet(const std::vector<w::AudioStream>& set)
{
  {
    std::lock_guard<std::mutex> lk(m_mutex);
    if (!m_accepting)
      return;
    std::vector<w::AudioStream> n = set;
    for (auto& t : n)
      for (const auto& o : m_aset)
        if (o.mid == t.mid && o.codec == t.codec && o.channels > 0)
          t.channels = o.channels; // channels refined from the bit stream are kept
    m_aset = n;
    const std::string before = m_audioSig;
    if (m_streamsReady)
    {
      Rebuild(nullptr);
      if (m_audioSig != before)
        m_changeDue = std::chrono::steady_clock::now() + std::chrono::milliseconds(250);
    }
  }
  m_cv.notify_all();
}

void Session::OnStart(const w::StartEvent& ev)
{
  {
    std::lock_guard<std::mutex> lk(m_mutex);
    if (!m_accepting || (!ev.audioEvent && ev.epoch < m_openEpoch))
      return;
    if (!ev.audioEvent)
    {
      m_noVideoStart = ev.videoCodec.empty();
      if (ev.recording && ev.recordingDurationMs > 0)
        m_durationMs = ev.recordingDurationMs;
    }
    m_firstLogged[1] = false;
    if (!ev.audioEvent)
    {
      // the subtitle / teletext streams of this start (a later start replaces the list)
      m_dataStreams = ev.dataStreams;
      if (m_streamsReady)
      {
        const std::string before = m_audioSig;
        Rebuild(nullptr);
        if (m_audioSig != before)
          m_changeDue = std::chrono::steady_clock::now() + std::chrono::milliseconds(250);
      }
    }
  }
  m_cv.notify_all();
}

void Session::OnTuneStatus()
{
  std::lock_guard<std::mutex> lk(m_mutex);
  m_cv.notify_all();
}

void Session::OnStop(const std::string& reason)
{
  Log(2, "whep: stream stopped by the server: " + reason);
  {
    std::lock_guard<std::mutex> lk(m_mutex);
    if (reason == "eof")
      m_eof = true;
    else if (reason == "connection lost")
      m_failed = true;
  }
  m_cv.notify_all();
}

void Session::Push(Packet&& pkt, size_t bytes)
{
  m_bufBytes += bytes;
  m_buf.push_back(std::move(pkt));
  if (m_bufBytes > MAX_BUFFER_BYTES)
  {
    Log(1, "whep: demux buffer full, discarding " + std::to_string(m_buf.size()) + " packets");
    ClearBuffer();
    m_dropVideoUntilKey = true;
  }
  m_cv.notify_all();
}

void Session::OnPacket(w::EsPacket&& p)
{
  std::lock_guard<std::mutex> lk(m_mutex);
  if (!m_accepting || p.epoch < m_openEpoch)
    return;
  if (p.stream == w::StreamType::Subtitle || p.stream == w::StreamType::Teletext || p.stream == w::StreamType::Ait)
  {
    OnData(std::move(p));
    return;
  }
  const bool video = p.stream == w::StreamType::Video;

  if (!video && !m_streamsReady && m_noVideoStart)
  {
    // radio recording: audio only
    w::EsPacket none;
    BuildVideo(none);
    m_audioOnly = true;
    m_epoch = p.epoch;
    m_streamsReady = true;
  }
  if (video && p.keyframe)
  {
    bool changed = false;
    const int64_t start = p.pts != w::NOPTS ? p.pts : p.dts;
    if (m_videoStartPending)
    {
      m_videoStart = start;
      m_videoStartPending = false;
    }
    if (!m_streamsReady)
    {
      BuildVideo(p);
      m_epoch = p.epoch;
      m_streamsReady = true;
      m_videoStart = start;
    }
    else
    {
      const bool aspectChanged = p.sarNum > 0 && p.sarDen > 0 && p.height > 0 &&
                                 std::fabs(static_cast<float>(static_cast<double>(p.width) * p.sarNum /
                                                              (static_cast<double>(p.height) * p.sarDen)) -
                                           m_aspect) > 0.005f;
      if (p.width != m_width || p.height != m_height || p.codec != m_codec || aspectChanged ||
          (!p.extradata.empty() && p.extradata != m_extra) ||
          (p.fpsNum > 0 && p.fpsDen > 0 && (p.fpsNum != m_fpsRate || p.fpsDen != m_fpsScale)))
      {
        BuildVideo(p);
        m_epoch = p.epoch;
        m_videoStart = start;
        changed = true;
      }
      else if (p.epoch != m_epoch)
      {
        m_epoch = p.epoch;
        m_videoStart = start;
      }
    }
    m_dropVideoUntilKey = false;
    if (changed)
    {
      Packet sc;
      sc.kind = Packet::StreamChange;
      Push(std::move(sc), 0);
    }
  }
  if (!m_streamsReady)
  {
    if (!video && m_generic && m_audioSeenAt.time_since_epoch().count() == 0)
      m_audioSeenAt = std::chrono::steady_clock::now();
    return;
  }
  if (video && m_dropVideoUntilKey)
    return;

  unsigned pid = PID_VIDEO;
  if (!video)
  {
    // audio from before the first picture would only make Kodi wait with a skewed clock
    if (!m_audioOnly && (m_videoStartPending || (m_videoStart != w::NOPTS && p.dts < m_videoStart)))
      return;
    const std::string mid = p.mid.empty() ? "audio" : p.mid;
    const std::string cn = CodecName(p.codec);
    w::AudioStream* st = nullptr;
    for (auto& t : m_aset)
      if (t.mid == mid)
        st = &t;
    if (!st)
    {
      if (cn.empty() || (m_tr && m_tr->RenegotiationActive() && !m_aset.empty()))
        return; // not a track we took
      w::AudioStream n;
      n.mid = mid;
      n.codec = p.codec == w::Codec::Latm ? w::Codec::Aac : p.codec;
      n.channels = p.channels;
      n.sampleRate = p.sampleRate;
      m_aset.push_back(n);
      st = &m_aset.back();
      Rebuild(nullptr);
      m_changeDue = std::chrono::steady_clock::now() + std::chrono::milliseconds(250);
    }
    else if (!cn.empty() && cn != CodecName(st->codec))
    {
      st->codec = p.codec == w::Codec::Latm ? w::Codec::Aac : p.codec;
      if (p.channels > 0)
        st->channels = p.channels;
      if (p.sampleRate > 0)
        st->sampleRate = p.sampleRate;
      Rebuild(nullptr);
      m_changeDue = std::chrono::steady_clock::now() + std::chrono::milliseconds(250);
    }
    else if ((p.channels > 0 && p.channels != st->channels) || (p.sampleRate > 0 && p.sampleRate != st->sampleRate))
    {
      // in-band layout change: the decoder follows it, only the list is updated (no stream change)
      st->channels = p.channels > 0 ? p.channels : st->channels;
      st->sampleRate = p.sampleRate > 0 ? p.sampleRate : st->sampleRate;
      const std::string keep = m_audioSig;
      Rebuild(nullptr);
      m_audioSig = keep;
    }
    pid = PidOfMid(mid);
  }
  if (m_disabled.count(pid))
    return;
  bool& logged = m_firstLogged[video ? 0 : 1];
  if (!logged)
  {
    logged = true;
    Log(2, std::string("whep: first ") + (video ? "video" : "audio") + " packet: dts " + std::to_string(p.dts / 90) +
               " ms (stream " + std::to_string(pid) + ")");
  }
  Packet pk;
  pk.kind = Packet::Data;
  pk.streamId = static_cast<int>(pid);
  pk.dts = TicksToStreamTime(p.dts);
  pk.ptsValid = p.pts != w::NOPTS;
  pk.pts = pk.ptsValid ? TicksToStreamTime(p.pts) : 0;
  const size_t n = p.data.size();
  pk.data = std::move(p.data);
  if (!video && !DriftFilter(pid, p, pk))
    return;
  m_lastDts = p.dts;
  Push(std::move(pk), n);
}

// Drift control of a passed-through AC-3 / E-AC-3 stream (AudioDrift.h), m_mutex is held. false: the frame is dropped.
// Kodi passes the audio through with "clock feedback" (SYNC_DISCON): ActiveAE leaves errors below 100 ms alone in that
// mode (no pause bursts, no skipped frames), and the audio player moves the player clock to the audio once the error
// exceeds 50 ms (maxpassthroughoffsyncduration); video follows the clock. So the frames after a dropped one keep their
// own pts (a gap of one frame): the audio is one frame ahead of the clock until Kodi's next clock step (A/V within
// 50 ms + one frame). Closing the gap instead would move the audio against the video for good, by one frame per
// correction. A repeated frame keeps the pts of the original (no step back in time, which ActiveAE would take for
// messy timestamps), and the audio lags by one frame, taken up the same way.
bool Session::DriftFilter(unsigned pid, const w::EsPacket& p, const Packet& pk)
{
  if (!m_p.audioPassedThrough || (p.codec != w::Codec::Ac3 && p.codec != w::Codec::Eac3) || !pk.ptsValid)
    return true;
  Drift& d = m_drift[pid];
  if (d.epoch != p.epoch || d.seg != p.seg)
  {
    d = Drift();
    d.epoch = p.epoch;
    d.seg = p.seg;
  }
  // E-AC-3: a dependent substream (strmtyp 1) belongs to the independent frame in front of it
  const bool independent = p.codec == w::Codec::Ac3 || pk.data.size() < 3 || pk.data[0] != 0x0b ||
                           pk.data[1] != 0x77 || (pk.data[2] >> 6) != 1;
  if (!independent)
  {
    if (d.dropping)
      return false;
    if (!d.copies.empty())
      d.copies.push_back(pk);
    return true;
  }
  // a repeated frame (set) goes in front of the next independent frame; pushed last, as Push() can clear m_drift
  std::vector<Packet> due;
  due.swap(d.copies);
  d.dropping = false;
  bool keep = true;
  const bool eac3 = p.codec == w::Codec::Eac3;
  const auto a =
      d.ctl.OnFrame(p.arrivalUs, static_cast<int64_t>(pk.pts), [&] { return m_p.audioPassedThrough(eac3); });
  if (a != AudioDrift::Action::None)
  {
    const bool drop = a == AudioDrift::Action::Drop;
    Log(2, std::string("whep: audio drift: ") + (drop ? "dropped" : "repeated") + " one " + CodecName(p.codec) +
               " frame (" + std::to_string(d.ctl.FrameUs() / 1000) + " ms) of stream " + std::to_string(pid) +
               ", source " + std::to_string(static_cast<int>(std::lround(d.ctl.Ppm()))) + " ppm, correction " +
               std::to_string(d.ctl.Corrections()));
    if (drop)
    {
      d.dropping = true;
      keep = false;
    }
    else
      d.copies.push_back(pk);
  }
  for (auto& c : due)
  {
    const size_t n = c.data.size();
    Push(std::move(c), n);
  }
  return keep;
}

// a unit of the MP2T track (m_mutex is held): its time is on the stream time of the video and audio
void Session::OnData(w::EsPacket&& p)
{
  if (!m_streamsReady || p.stream == w::StreamType::Ait)
    return;
  if (!m_audioOnly && m_videoStartPending)
    return;
  const unsigned id = PID_DATA_BASE + static_cast<unsigned>(p.pid);
  bool known = false;
  for (const auto& s : m_streams)
    if (s.id == id && (s.subtitle || s.teletext))
      known = true;
  if (!known || m_disabled.count(id))
    return;
  Packet pk;
  pk.kind = Packet::Data;
  pk.streamId = static_cast<int>(id);
  pk.dts = TicksToStreamTime(p.dts);
  pk.ptsValid = p.pts != w::NOPTS;
  pk.pts = pk.ptsValid ? TicksToStreamTime(p.pts) : 0;
  const size_t n = p.data.size();
  pk.data = std::move(p.data);
  Push(std::move(pk), n);
}

ReadResult Session::Read(Packet& out)
{
  std::unique_lock<std::mutex> lk(m_mutex);
  if (m_buf.empty() && !m_aborted && !m_eof)
    m_cv.wait_for(lk, std::chrono::milliseconds(100), [this] { return !m_buf.empty() || m_aborted || m_failed || m_eof; });
  if (m_streamsReady && !m_aborted && m_audioSig != m_signalledSig && std::chrono::steady_clock::now() >= m_changeDue)
  {
    Log(3, "whep: audio streams changed: stream change to Kodi");
    m_signalledSig = m_audioSig;
    out = Packet();
    out.kind = Packet::StreamChange;
    return ReadResult::Packet;
  }
  if (!m_buf.empty())
  {
    out = std::move(m_buf.front());
    m_buf.pop_front();
    m_bufBytes -= std::min(m_bufBytes, out.data.size());
    return ReadResult::Packet;
  }
  if (m_eof)
    return ReadResult::End;
  if (m_failed && !m_aborted && !m_reconnected)
  {
    // (Kodi's abort during the reconnect: Open() ends early, m_aborted stays set)
    // connection lost: one new session, resumed at the position
    const double pos = m_lastDts == w::NOPTS ? 0 : m_lastDts / 90.0;
    lk.unlock();
    Log(1, "whep: connection lost, reconnecting");
    std::string err;
    Params p = m_p;
    Session* self = this;
    (void)self;
    m_reconnected = true;
    // the server may be restarting (an update takes some seconds): retry for a while, with growing pauses
    const auto giveUp = std::chrono::steady_clock::now() + std::chrono::seconds(RECONNECT_WINDOW_S);
    bool opened = false;
    for (int attempt = 0;; attempt++)
    {
      err.clear();
      opened = Open(err); // Close()s the failed link first
      if (opened || m_aborted || NonRetryable(err) || std::chrono::steady_clock::now() >= giveUp)
        break;
      Log(2, "whep: reconnect attempt " + std::to_string(attempt + 1) + " failed: " + err + ", retrying");
      const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(std::min(500 << std::min(attempt, 3), 4000));
      while (!m_aborted && std::chrono::steady_clock::now() < until)
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    if (m_aborted)
    {
      m_reconnected = false;
      return ReadResult::Idle; // stop / zap while reconnecting: Kodi closes the stream next
    }
    if (opened)
    {
      double sp;
      if (m_recording && pos > 0)
        SeekMs(pos, sp);
      out = Packet();
      out.kind = Packet::StreamChange;
      m_reconnected = false;
      return ReadResult::Packet;
    }
    Log(0, "whep: reconnect failed: " + err);
    return ReadResult::End;
  }
  if (m_failed)
    return ReadResult::End;
  return ReadResult::Idle;
}

// ------------------------------------------------------------ position / seek

bool Session::CanSeek()
{
  auto l = LinkRef();
  return l && l->tr->IsOpen() && l->tr->ServerHasTimeshift() && !m_failed;
}

// A prepared subscription has no timeshift buffer: tune the channel again with one (the picture restarts at live:
// a gap of the tune round trip plus the wait for the next keyframe). Recordings always have the range.
bool Session::EnsureTimeshift()
{
  w::WHEPTransport* tr = m_tr;
  if (!tr || !tr->IsOpen())
    return false;
  if (tr->GetTimeshift().available || m_recording)
    return true;
  if (!tr->ServerHasTimeshift())
    return false;
  Log(2, "whep: the subscription has no timeshift buffer, tuning channel " + m_channel + " again with one");
  const auto t0 = std::chrono::steady_clock::now();
  std::string err;
  bool prep = false, same = false;
  if (!tr->Tune(m_channel, m_p.profile, err, 3000, &prep, true, &same))
  {
    Log(1, "whep: timeshift tune failed: " + err);
    return false;
  }
  if (!same)
  {
    // a new subscription: media of the old one is ignored, its first picture restarts the audio gate
    std::lock_guard<std::mutex> lk(m_mutex);
    m_openEpoch = tr->Epoch();
    m_accepting = true;
    m_videoStartPending = true;
    ClearBuffer();
  }
  for (int i = 0; i < 40 && !tr->GetTimeshift().valid; i++)
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
  Log(2, "whep: timeshift subscription ready after " +
             std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count()) +
             " ms (available " + std::to_string(tr->GetTimeshift().available) + ")");
  return tr->GetTimeshift().available;
}

bool Session::SeekMs(double ms, double& startPts)
{
  if (!CanSeek() || !EnsureTimeshift())
    return false;
  w::TimeshiftInfo before = m_tr->GetTimeshift();
  Log(2, "whep: seek to " + std::to_string(static_cast<long long>(ms)) + " ms (range " + std::to_string(before.beginTicks / 90) +
             ".." + std::to_string(before.endTicks / 90) + " ms, position " + std::to_string(before.posTicks / 90) + " ms)");
  int64_t landed = 0;
  std::string err;
  if (!m_tr->SeekTicks(static_cast<int64_t>(ms * 90.0), landed, err))
  {
    Log(1, "whep: seek failed: " + err);
    return false;
  }
  {
    // Kodi flushes its own queues but not this buffer: what was read ahead belongs to the old position
    std::lock_guard<std::mutex> lk(m_mutex);
    ClearBuffer();
    m_videoStartPending = true;
    m_firstLogged[0] = m_firstLogged[1] = false;
    m_eof = false;
  }
  startPts = TicksToStreamTime(landed);
  Log(2, "whep: seek -> start pts " + std::to_string(startPts / 1000.0) + " ms");
  return true;
}

void Session::SetSpeed(int speed)
{
  {
    std::lock_guard<std::mutex> lk(m_mutex);
    for (auto& d : m_drift)
      d.second.ctl.Restart(); // a pause is a gap in the arrival times
  }
  if (!CanSeek())
    return;
  w::TimeshiftInfo ti = m_tr->GetTimeshift();
  // pause or play; fast forward / rewind are Kodi's own seeks at normal speed
  const int percent = speed == 0 ? 0 : 100;
  if (ti.available && ti.speed == percent)
    return;
  if (percent == 100 && !ti.available)
    return; // nothing to resume
  if (!EnsureTimeshift())
    return;
  std::string err;
  bool ok = percent == 0 ? m_tr->Pause(err) : m_tr->SetSpeed(percent, err);
  Log(ok ? 2 : 1, "whep: speed " + std::to_string(percent) + "%: " + (ok ? "ok" : err));
}

// Kodi ITimes of a live stream: buffer range in the stream time domain, wall clock time of the live edge
bool Session::GetTimes(double& ptsBegin, double& ptsEnd, long long& startTime)
{
  auto l = LinkRef();
  if (!l || m_recording)
    return false;
  w::TimeshiftInfo ti = l->tr->GetTimeshift();
  if (!ti.available || !ti.valid)
    return false;
  startTime = static_cast<long long>(std::time(nullptr)) - ti.endTicks / 90000;
  ptsBegin = TicksToStreamTime(ti.beginTicks);
  ptsEnd = TicksToStreamTime(ti.endTicks);
  const auto t = std::chrono::steady_clock::now();
  if (t - m_lastTimesLog > std::chrono::seconds(5))
  {
    m_lastTimesLog = t;
    Log(2, "whep: times: buffer " + std::to_string(ti.beginTicks / 90000.0) + ".." + std::to_string(ti.endTicks / 90000.0) +
               " s, position " + std::to_string(ti.posTicks / 90000.0) + " s, speed " + std::to_string(ti.speed) + "%");
  }
  return true;
}

bool Session::IsTimeshifting()
{
  auto l = LinkRef();
  if (!l || m_recording)
    return false;
  w::TimeshiftInfo ti = l->tr->GetTimeshift();
  return ti.available && ti.valid && (ti.speed != 100 || ti.shiftMs > 1000);
}

int Session::TotalTimeMs()
{
  auto l = LinkRef();
  if (!l)
    return 0;
  if (m_durationMs > 0)
    return static_cast<int>(m_durationMs);
  w::TimeshiftInfo ti = l->tr->GetTimeshift();
  return ti.valid ? static_cast<int>((ti.endTicks - ti.beginTicks) / 90) : 0;
}

int Session::TimeMs()
{
  auto l = LinkRef();
  if (!l)
    return 0;
  w::TimeshiftInfo ti = l->tr->GetTimeshift();
  if (!ti.valid)
    return 0;
  return static_cast<int>((ti.posTicks - ti.beginTicks) / 90);
}

} // namespace whepis
