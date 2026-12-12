/*
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "WhepInputStream.h"

#include <kodi/AudioEngine.h>
#include <kodi/Filesystem.h>
#include <kodi/General.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>

namespace
{
// listitemprops of addon.xml arrive as "inputstream.whep.<name>"; pvr.hts sets them per playback
std::string Prop(const std::map<std::string, std::string>& m, const std::string& name)
{
  auto it = m.find("inputstream.whep." + name);
  if (it == m.end())
    it = m.find(name);
  return it == m.end() ? std::string() : it->second;
}

bool IsFalse(std::string v)
{
  std::transform(v.begin(), v.end(), v.begin(), [](unsigned char c) { return std::tolower(c); });
  return v == "false" || v == "0" || v == "no" || v == "off";
}

bool IsTrue(std::string v)
{
  std::transform(v.begin(), v.end(), v.begin(), [](unsigned char c) { return std::tolower(c); });
  return v == "true" || v == "1" || v == "yes" || v == "on";
}

std::vector<std::string> Split(const std::string& s, const char* seps)
{
  std::vector<std::string> out;
  std::string cur;
  for (char c : s)
  {
    if (std::strchr(seps, c))
    {
      if (!cur.empty())
        out.push_back(cur);
      cur.clear();
    }
    else
      cur += c;
  }
  if (!cur.empty())
    out.push_back(cur);
  return out;
}

std::string Base64Encode(const std::string& in)
{
  static const char tbl[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::string o;
  size_t i = 0;
  for (; i + 2 < in.size(); i += 3)
  {
    uint32_t v = (uint8_t(in[i]) << 16) | (uint8_t(in[i + 1]) << 8) | uint8_t(in[i + 2]);
    o += tbl[v >> 18];
    o += tbl[(v >> 12) & 63];
    o += tbl[(v >> 6) & 63];
    o += tbl[v & 63];
  }
  if (i + 1 == in.size())
  {
    uint32_t v = uint8_t(in[i]) << 16;
    o += tbl[v >> 18];
    o += tbl[(v >> 12) & 63];
    o += "==";
  }
  else if (i + 2 == in.size())
  {
    uint32_t v = (uint8_t(in[i]) << 16) | (uint8_t(in[i + 1]) << 8);
    o += tbl[v >> 18];
    o += tbl[(v >> 12) & 63];
    o += tbl[(v >> 6) & 63];
    o += '=';
  }
  return o;
}

// The WHEP signalling over Kodi's own HTTP stack (libcurl behind kodi::vfs::CFile): Kodi's CA bundle, proxy and
// network settings, redirects (307 keeps method and body). Options as in Kodi's CurlFile: "postdata" (base64),
// "customrequest", request headers, "failonerror=false" (a 4xx / 5xx answer is a response, not an open error).
bool KodiHttp(const tvheadend::whep::HttpRequest& rq, tvheadend::whep::HttpResponse& rs, std::string& error)
{
  kodi::vfs::CFile f;
  if (!f.CURLCreate(rq.url))
  {
    error = "cannot create the HTTP request";
    return false;
  }
  f.CURLAddOption(ADDON_CURL_OPTION_PROTOCOL, "failonerror", "false");
  f.CURLAddOption(ADDON_CURL_OPTION_PROTOCOL, "seekable", "0");
  // redirects are followed by the transport (same-origin rule for the credentials), not by libcurl
  f.CURLAddOption(ADDON_CURL_OPTION_PROTOCOL, "redirect-limit", rq.followRedirects ? "5" : "0");
  f.CURLAddOption(ADDON_CURL_OPTION_PROTOCOL, "connection-timeout", std::to_string(std::max(1, rq.timeoutMs / 1000)));
  if (!rq.verifyTls)
    f.CURLAddOption(ADDON_CURL_OPTION_PROTOCOL, "verifypeer", "false");
  if (rq.method != "POST" && rq.method != "GET")
    f.CURLAddOption(ADDON_CURL_OPTION_PROTOCOL, "customrequest", rq.method);
  if (!rq.body.empty())
    f.CURLAddOption(ADDON_CURL_OPTION_PROTOCOL, "postdata", Base64Encode(rq.body));
  else if (rq.method == "POST")
    f.CURLAddOption(ADDON_CURL_OPTION_PROTOCOL, "postdata", "");
  if (!rq.contentType.empty())
    f.CURLAddOption(ADDON_CURL_OPTION_HEADER, "Content-Type", rq.contentType);
  f.CURLAddOption(ADDON_CURL_OPTION_HEADER, "Accept", "application/sdp, */*");
  for (const auto& h : rq.headers)
    f.CURLAddOption(ADDON_CURL_OPTION_HEADER, h.first, h.second);
  if (!f.CURLOpen(ADDON_READ_NO_CACHE))
  {
    error = "HTTP request failed (" + rq.method + ", see the Kodi log)";
    return false;
  }
  const auto proto = f.GetPropertyValues(ADDON_FILE_PROPERTY_RESPONSE_PROTOCOL, "");
  rs.status = 0;
  if (!proto.empty())
  {
    size_t sp = proto[0].find(' ');
    if (sp != std::string::npos)
      rs.status = std::atoi(proto[0].c_str() + sp + 1);
  }
  for (const char* name : {"Location", "Link", "ETag", "Accept-Patch", "Content-Type"})
  {
    std::string joined;
    for (const auto& v : f.GetPropertyValues(ADDON_FILE_PROPERTY_RESPONSE_HEADER, name))
      joined += (joined.empty() ? "" : ", ") + v;
    if (!joined.empty())
    {
      std::string key = name;
      std::transform(key.begin(), key.end(), key.begin(), [](unsigned char c) { return std::tolower(c); });
      rs.headers[key] = joined;
    }
  }
  const auto eff = f.GetPropertyValues(ADDON_FILE_PROPERTY_EFFECTIVE_URL, "");
  if (!eff.empty())
    rs.effectiveUrl = eff[0];
  char buf[4096];
  int64_t n;
  while ((n = f.Read(buf, sizeof(buf))) > 0 && rs.body.size() < (1u << 20))
    rs.body.append(buf, static_cast<size_t>(n));
  return true;
}

// Kodi passes the audio of a realtime stream through when the item allows it (realtimeaudiopassthrough, inputstream
// API 3.4.2); before that it always decodes and resamples it
bool KodiAllowsRealtimePassthrough()
{
  int v[3] = {0, 0, 0};
  std::sscanf(kodi::addon::GetKodiTypeVersion(ADDON_INSTANCE_INPUTSTREAM).c_str(), "%d.%d.%d", &v[0], &v[1], &v[2]);
  return v[0] > 3 || (v[0] == 3 && (v[1] > 4 || (v[1] == 4 && v[2] >= 2)));
}

// Kodi passes the audio through right now (a bitstream sink). Kodi's AC-3 encoder (transcoding, then Kodi resamples
// itself) is a RAW sink too, at 48 kHz: E-AC-3 counts as passed through only at the 192 kHz of its IEC 61937 bursts
// (a sink that takes E-AC-3 unpacked at 48 kHz is therefore left to Kodi as well).
bool SinkIsBitstream(bool eac3)
{
  kodi::audioengine::AudioEngineFormat f;
  return kodi::audioengine::GetCurrentSinkFormat(f) && f.GetDataFormat() == AUDIOENGINE_FMT_RAW &&
         (!eac3 || f.GetSampleRate() > 48000);
}

void Log(int level, const std::string& msg)
{
  ADDON_LOG l = level <= 0   ? ADDON_LOG_ERROR
                : level == 1 ? ADDON_LOG_WARNING
                : level == 2 ? ADDON_LOG_INFO
                             : ADDON_LOG_DEBUG;
  kodi::Log(l, "%s", msg.c_str());
}
} // namespace

CWhepInputStream::CWhepInputStream(const kodi::addon::IInstanceInfo& instance)
  : CInstanceInputStream(instance)
{
}

CWhepInputStream::~CWhepInputStream() = default;

bool CWhepInputStream::Open(const kodi::addon::InputstreamProperty& props)
{
  const auto pm = props.GetProperties();
  whepis::Params p;
  p.url = props.GetURL();
  p.http = KodiHttp;
  p.mode = Prop(pm, "mode");
  if (p.mode.empty())
    p.mode = "auto";
  p.ticket = Prop(pm, "ticket");
  p.user = Prop(pm, "user");
  p.pass = Prop(pm, "pass");
  p.bearer = Prop(pm, "token");
  p.tlsVerify = !IsFalse(Prop(pm, "tls_verify"));
  p.caFile = Prop(pm, "ca_file");
  p.lowLatency = IsTrue(Prop(pm, "low_latency"));
  p.bandwidthAdaptation = !IsFalse(Prop(pm, "bandwidth_adaptation"));
  p.offerH265 = !IsFalse(Prop(pm, "offer_h265"));
  p.allTracks = Prop(pm, "audio_tracks") != "best";
  p.audioLang = Prop(pm, "audio_lang");
  p.profile = Prop(pm, "profile");
  p.startMs = std::atoll(Prop(pm, "start_ms").c_str());
  // the playing addon set realtimeaudiopassthrough=true on the item as well (Kodi does not hand that one over)
  if (IsTrue(Prop(pm, "audio_passthrough")))
  {
    if (KodiAllowsRealtimePassthrough())
      p.audioPassedThrough = SinkIsBitstream;
    else
      kodi::Log(ADDON_LOG_INFO, "whep: audio_passthrough ignored, Kodi decodes realtime audio (inputstream API %s)",
                kodi::addon::GetKodiTypeVersion(ADDON_INSTANCE_INPUTSTREAM).c_str());
  }
  {
    const std::string t = Prop(pm, "trickle");
    p.trickle = IsTrue(t) ? 1 : (IsFalse(t) ? 0 : -1);
  }
  p.iceServers = Split(Prop(pm, "ice_servers"), " ,\t\r\n");
  p.videoCodecs = Split(Prop(pm, "video_codecs"), " ,|;");
  for (auto& c : p.videoCodecs)
    std::transform(c.begin(), c.end(), c.begin(), [](unsigned char ch) { return std::tolower(ch); });
  // channels the server should keep ready for a quick zap (predicted by pvr.hts)
  p.prepare = Split(Prop(pm, "prepare"), ",");
  auto session = std::make_shared<whepis::Session>(p, Log);
  {
    std::lock_guard<std::mutex> lk(m_sessMutex);
    m_sess = session; // visible for DemuxAbort while Open waits
  }
  std::string err;
  if (!session->Open(err))
  {
    kodi::Log(ADDON_LOG_ERROR, "whep: open failed: %s", err.c_str());
    std::lock_guard<std::mutex> lk(m_sessMutex);
    m_sess.reset();
    return false;
  }
  return true;
}

void CWhepInputStream::Close()
{
  std::shared_ptr<whepis::Session> s;
  {
    std::lock_guard<std::mutex> lk(m_sessMutex);
    s = m_sess;
  }
  if (s)
    s->Close();
  std::lock_guard<std::mutex> lk(m_sessMutex);
  m_sess.reset();
}

void CWhepInputStream::GetCapabilities(kodi::addon::InputstreamCapabilities& caps)
{
  auto m_session = Sess();
  // asked by Kodi after Open. tvheadend: recordings have a position / duration, live TV a timeshift buffer range, both
  // seek / pause. A generic WHEP server is a live stream: no seeking, no pausing, no position (the demuxer interface only).
  uint32_t mask = INPUTSTREAM_SUPPORTS_IDEMUX;
  if (m_session && m_session->IsRecording())
    mask |= INPUTSTREAM_SUPPORTS_IPOSTIME | INPUTSTREAM_SUPPORTS_IDISPLAYTIME;
  else if (m_session && !m_session->IsGeneric())
    mask |= INPUTSTREAM_SUPPORTS_ITIME;
  if (m_session && m_session->CanSeek())
    mask |= INPUTSTREAM_SUPPORTS_SEEK | INPUTSTREAM_SUPPORTS_PAUSE;
  caps.SetMask(mask);
}

// The server paces the stream at 1x, a recording is not read ahead of the clock. For Kodi "not real time"
// would mean the demuxer can run ahead (queues expected to be full: an empty audio queue then makes it flush
// and re-seek), a real time stream is buffered / speed adjusted instead (see pvr.hts' WHEPDemuxer).
// Kodi decodes the audio of a realtime stream unless the item has realtimeaudiopassthrough=true; with
// audio_passthrough=true besides it the session holds the drift itself (AudioDrift.h).
bool CWhepInputStream::IsRealTimeStream()
{
  auto m_session = Sess();
  return true;
}

bool CWhepInputStream::GetStreamIds(std::vector<unsigned int>& ids)
{
  auto m_session = Sess();
  if (!m_session)
    return false;
  for (const auto& s : m_session->Streams())
  {
    if (ids.size() >= INPUTSTREAM_MAX_STREAM_COUNT) // Kodi refuses the whole list above this
      break;
    ids.push_back(s.id);
  }
  return !ids.empty();
}

bool CWhepInputStream::GetStream(int streamid, kodi::addon::InputstreamInfo& stream)
{
  auto m_session = Sess();
  if (!m_session)
    return false;
  for (const auto& s : m_session->Streams())
  {
    if (static_cast<int>(s.id) != streamid)
      continue;
    stream.SetStreamType(s.video      ? INPUTSTREAM_TYPE_VIDEO
                         : s.subtitle ? INPUTSTREAM_TYPE_SUBTITLE
                         : s.teletext ? INPUTSTREAM_TYPE_TELETEXT
                                      : INPUTSTREAM_TYPE_AUDIO);
    stream.SetCodecName(s.codec);
    stream.SetPhysicalIndex(s.id);
    if (s.subtitle || s.teletext)
    {
      uint32_t flags = INPUTSTREAM_FLAG_NONE;
      if (s.hearingImpaired)
        flags |= INPUTSTREAM_FLAG_HEARING_IMPAIRED;
      stream.SetFlags(flags);
      if (!s.extradata.empty())
        stream.SetExtraData(s.extradata.data(), s.extradata.size());
      if (!s.lang.empty())
        stream.SetLanguage(s.lang);
    }
    else if (s.video)
    {
      // parameter sets travel in-band in front of every keyframe: Kodi's demuxer client parses them
      if (!s.extradata.empty())
        stream.SetExtraData(s.extradata.data(), s.extradata.size());
      stream.SetWidth(static_cast<unsigned>(s.width));
      stream.SetHeight(static_cast<unsigned>(s.height));
      if (s.aspect > 0)
        stream.SetAspect(s.aspect);
      if (s.fpsRate > 0 && s.fpsScale > 0)
      {
        stream.SetFpsRate(static_cast<unsigned>(s.fpsRate));
        stream.SetFpsScale(static_cast<unsigned>(s.fpsScale));
      }
    }
    else
    {
      uint32_t flags = INPUTSTREAM_FLAG_NONE;
      if (s.isDefault)
        flags |= INPUTSTREAM_FLAG_DEFAULT;
      if (s.visualImpaired)
        flags |= INPUTSTREAM_FLAG_VISUAL_IMPAIRED;
      if (s.hearingImpaired)
        flags |= INPUTSTREAM_FLAG_HEARING_IMPAIRED;
      stream.SetFlags(flags);
      stream.SetChannels(static_cast<unsigned>(s.channels));
      stream.SetSampleRate(static_cast<unsigned>(s.sampleRate));
      if (!s.lang.empty())
        stream.SetLanguage(s.lang);
      if (!s.name.empty())
        stream.SetName(s.name);
    }
    return true;
  }
  return false;
}

void CWhepInputStream::EnableStream(int streamid, bool enable)
{
  auto m_session = Sess();
  if (m_session)
    m_session->EnableStream(static_cast<unsigned>(streamid), enable);
}

bool CWhepInputStream::OpenStream(int streamid)
{
  auto m_session = Sess();
  return m_session && m_session->OpenStream(static_cast<unsigned>(streamid));
}

void CWhepInputStream::DemuxReset()
{
  auto m_session = Sess();
  if (m_session)
    m_session->Reset();
}

void CWhepInputStream::DemuxAbort()
{
  auto m_session = Sess();
  if (m_session)
    m_session->Abort();
}

void CWhepInputStream::DemuxFlush()
{
  auto m_session = Sess();
  if (m_session)
    m_session->Flush();
}

DEMUX_PACKET* CWhepInputStream::DemuxRead()
{
  auto m_session = Sess();
  if (!m_session)
    return nullptr;
  whepis::Packet pk;
  switch (m_session->Read(pk))
  {
    case whepis::ReadResult::End:
      return nullptr; // end of the recording (or the connection is gone for good)
    case whepis::ReadResult::Idle:
      return AllocateDemuxPacket(0);
    case whepis::ReadResult::Packet:
      break;
  }
  if (pk.kind == whepis::Packet::StreamChange)
  {
    DEMUX_PACKET* sc = AllocateDemuxPacket(0);
    if (sc)
      sc->iStreamId = DEMUX_SPECIALID_STREAMCHANGE;
    return sc ? sc : AllocateDemuxPacket(0);
  }
  DEMUX_PACKET* d = AllocateDemuxPacket(static_cast<int>(pk.data.size()));
  if (!d)
    return AllocateDemuxPacket(0); // out of memory: an empty packet, a nullptr would end the stream
  std::copy(pk.data.begin(), pk.data.end(), d->pData);
  d->iSize = static_cast<int>(pk.data.size());
  d->iStreamId = pk.streamId;
  d->dts = pk.dts;
  d->pts = pk.ptsValid ? pk.pts : STREAM_NOPTS_VALUE;
  return d;
}

// With INPUTSTREAM_SUPPORTS_IPOSTIME Kodi seeks through PosTime() (ms) and flushes the demuxer itself; this entry
// is only the fallback and does the same.
bool CWhepInputStream::DemuxSeekTime(double time, bool backwards, double& startpts)
{
  auto m_session = Sess();
  return m_session && m_session->SeekMs(time, startpts);
}

void CWhepInputStream::DemuxSetSpeed(int speed)
{
  auto m_session = Sess();
  if (m_session)
    m_session->SetSpeed(speed);
}

bool CWhepInputStream::GetTimes(kodi::addon::InputstreamTimes& times)
{
  auto m_session = Sess();
  double b, e;
  long long start;
  if (!m_session || !m_session->GetTimes(b, e, start))
    return false;
  times.SetStartTime(static_cast<time_t>(start));
  times.SetPtsStart(0);
  times.SetPtsBegin(b);
  times.SetPtsEnd(e);
  return true;
}

int CWhepInputStream::GetTotalTime()
{
  auto m_session = Sess();
  return m_session ? m_session->TotalTimeMs() : 0;
}

int CWhepInputStream::GetTime()
{
  auto m_session = Sess();
  return m_session ? m_session->TimeMs() : 0;
}

bool CWhepInputStream::PosTime(int ms)
{
  auto m_session = Sess();
  double startPts = 0;
  return m_session && m_session->SeekMs(ms, startPts);
}
