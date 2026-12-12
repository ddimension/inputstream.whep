// A small standards-only WHEP server (RFC 9725) for testing the generic mode of inputstream.whep without any third
// party server: libdatachannel as the WebRTC stack, plain HTTP (TLS is added by a proxy, see tests/README.md), RTP
// forwarded from UDP (ffmpeg -f rtp) or packetized from an AV1 .obu file. It logs what a server would see:
// OPTIONS / POST / PATCH / DELETE, Authorization, If-Match, PLI / NACK received.
//
//   whep-test-server --port 8890 [--path /whep/test] [--bearer TOKEN] [--redirect] [--abs-location] [--trickle]
//       [--link-ice stun:127.0.0.1:3478] --video h264|h265|vp8|vp9|av1|none --audio opus|pcmu|pcma|g722|none
//       --rtp-video 5004 --rtp-audio 5006      (UDP ports ffmpeg sends to)
//       [--no-sr-audio|--no-sr-video] [--sr-delay-audio S] [--sr-skew-audio S]   (RTCP sender report cases)
//       [--restart-after S] [--seq-jump-after S] [--big-au-after S]                (receive path cases)
//       [--redirect-to URL]                                                        (POST /entry -> 307 to another origin)
//       [--obu file.obu --fps 25]              (AV1: packetized by libdatachannel from a low-overhead OBU file)
//
// SPDX-License-Identifier: GPL-2.0-or-later
#include <rtc/rtc.hpp>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <csignal>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

using namespace std::chrono;

static std::atomic<bool> g_run{true};
static auto g_t0 = steady_clock::now();

static void Log(const std::string& m)
{
  printf("[%6.2f] %s\n", duration<double>(steady_clock::now() - g_t0).count(), m.c_str());
  fflush(stdout);
}

static std::string Lower(std::string s)
{
  for (auto& c : s)
    c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
  return s;
}

struct Opts
{
  int port = 8890;
  std::string path = "/whep/test", bearer, linkIce, video = "h264", audio = "opus", obu;
  bool noSsrc = false;
  bool noSrAudio = false, noSrVideo = false; ///< no RTCP sender reports for that track
  int srDelayAudio = 0, srDelayVideo = 0; ///< sender reports of the track start only after this many seconds (late SR)
  int restartAfter = 0; ///< seconds: the sender restarts (new SSRC, new sequence base, new timestamp base)
  int seqJumpAfter = 0; ///< seconds: the sequence numbers jump forward by 20000 (same SSRC)
  int bigAuAfter = 0; ///< seconds: each video packet is repeated 40 times with the same timestamp for bigAuSecs (an endless access unit)
  int bigAuSecs = 4;
  std::string redirectTo; ///< POST /entry answers 307 to this absolute URL (another origin)
  int srSkewAudio = 0; ///< seconds added to the NTP time of the audio sender reports (camera with a wrong audio SR clock)
  bool redirect = false, absLocation = false, trickle = false, noOptions = false, noLocation = false;
  int rtpVideo = 5004, rtpAudio = 5006, fps = 25;
} O;

struct Fwd
{
  std::shared_ptr<rtc::Track> track;
  std::atomic<bool> open{false};
  std::atomic<bool> warned{false};
  std::atomic<uint32_t> lastTs{0};
  std::atomic<uint32_t> pktCount{0}, octets{0};
  std::atomic<int64_t> lastArrivalUs{0};
  int clock = 90000;
  int pt = 0;
  uint32_t ssrc = 0;
  bool video = false;
  std::atomic<uint32_t> seqOff{0}, tsOff{0}, ssrcCur{0};
};

struct Resource
{
  int id = 0;
  std::shared_ptr<rtc::PeerConnection> pc;
  std::shared_ptr<Fwd> v, a;
  int etag = 1;
  std::string mid;
};

static std::mutex g_mu;
static std::map<int, std::shared_ptr<Resource>> g_res;
static int g_next = 1;
static std::atomic<bool> g_havePc{false};
static std::shared_ptr<Fwd> g_fv, g_fa; // the forward targets of the current session

// keep one payload type (by codec name) in an m-section of the offer
static std::string FilterOffer(const std::string& offer, const std::string& vcodec, const std::string& acodec)
{
  std::vector<std::string> lines;
  {
    std::istringstream is(offer);
    std::string l;
    while (std::getline(is, l))
    {
      if (!l.empty() && l.back() == '\r')
        l.pop_back();
      lines.push_back(l);
    }
  }
  std::string out;
  size_t i = 0;
  while (i < lines.size())
  {
    if (lines[i].compare(0, 2, "m=") != 0 || (lines[i].compare(0, 8, "m=video ") != 0 && lines[i].compare(0, 8, "m=audio ") != 0))
    {
      out += lines[i++] + "\r\n";
      continue;
    }
    const bool video = lines[i].compare(0, 8, "m=video ") == 0;
    size_t j = i + 1;
    while (j < lines.size() && lines[j].compare(0, 2, "m=") != 0)
      j++;
    const std::string want = video ? vcodec : acodec;
    std::map<int, std::string> names;
    for (size_t k = i + 1; k < j; k++)
      if (lines[k].compare(0, 9, "a=rtpmap:") == 0)
      {
        int pt = atoi(lines[k].c_str() + 9);
        std::string enc = Lower(lines[k].substr(lines[k].find(' ') + 1));
        names[pt] = enc.substr(0, enc.find('/'));
      }
    // static payload types without rtpmap
    int keep = -1;
    {
      std::istringstream ms(lines[i]);
      std::string tok;
      int n = 0;
      while (ms >> tok)
        if (n++ >= 3)
        {
          int pt = atoi(tok.c_str());
          std::string nm = names.count(pt) ? names[pt] : (pt == 0 ? "pcmu" : pt == 8 ? "pcma" : pt == 9 ? "g722" : "");
          if (keep < 0 && nm == want)
            keep = pt;
        }
    }
    if (keep < 0)
    {
      // not offered / not wanted: reject the section (port 0)
      std::istringstream ms(lines[i]);
      std::string t0, t1, t2, t3;
      ms >> t0 >> t1 >> t2 >> t3;
      out += t0 + " 0 " + t2 + " " + t3 + "\r\n";
      for (size_t k = i + 1; k < j; k++)
        if (lines[k].compare(0, 6, "a=mid:") == 0)
          out += lines[k] + "\r\n";
    }
    else
    {
      std::istringstream ms(lines[i]);
      std::string t0, t1, t2;
      ms >> t0 >> t1 >> t2;
      out += t0 + " " + t1 + " " + t2 + " " + std::to_string(keep) + "\r\n";
      for (size_t k = i + 1; k < j; k++)
      {
        const std::string& l = lines[k];
        if (l.compare(0, 9, "a=rtpmap:") == 0 || l.compare(0, 7, "a=fmtp:") == 0 || l.compare(0, 12, "a=rtcp-fb:") == 0)
        {
          if (atoi(l.c_str() + l.find(':') + 1) != keep)
            continue;
        }
        out += l + "\r\n";
      }
    }
    i = j;
  }
  return out;
}

static std::string Resp(int code, const char* text, const std::string& headers = "", const std::string& body = "",
                        const char* ctype = nullptr)
{
  std::string r = "HTTP/1.1 " + std::to_string(code) + " " + text + "\r\n" + headers;
  if (ctype)
    r += std::string("Content-Type: ") + ctype + "\r\n";
  r += "Content-Length: " + std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
  return r;
}

static void SendReports()
{
  // RTCP sender reports (RFC 3550 6.4.1) so the client can synchronize audio and video
  while (g_run)
  {
    std::this_thread::sleep_for(milliseconds(1000));
    for (auto& f : {g_fv, g_fa})
    {
      if (!f || !f->open || !f->pktCount)
        continue;
      {
        const bool aud = f == g_fa;
        const double up = duration<double>(steady_clock::now() - g_t0).count();
        if ((aud ? O.noSrAudio : O.noSrVideo) || up < (aud ? O.srDelayAudio : O.srDelayVideo))
          continue;
      }
      auto nowUs = duration_cast<microseconds>(system_clock::now().time_since_epoch()).count();
      if (f == g_fa)
        nowUs += static_cast<int64_t>(O.srSkewAudio) * 1000000;
      uint64_t ntp = (static_cast<uint64_t>(nowUs / 1000000 + 2208988800ull) << 32) |
                     static_cast<uint64_t>((nowUs % 1000000) * 4294.967296);
      int64_t sinceUs = duration_cast<microseconds>(steady_clock::now().time_since_epoch()).count() - f->lastArrivalUs;
      uint32_t rtpTs = f->lastTs + static_cast<uint32_t>(sinceUs * f->clock / 1000000); // lastTs is the sent (offset) timestamp
      uint8_t b[28] = {0x80, 200, 0, 6};
      auto put = [&](int off, uint32_t v) { b[off] = v >> 24; b[off + 1] = v >> 16; b[off + 2] = v >> 8; b[off + 3] = v; };
      put(4, f->ssrcCur ? f->ssrcCur.load() : f->ssrc);
      put(8, static_cast<uint32_t>(ntp >> 32));
      put(12, static_cast<uint32_t>(ntp));
      put(16, rtpTs);
      put(20, f->pktCount);
      put(24, f->octets);
      try
      {
        f->track->send(reinterpret_cast<const std::byte*>(b), sizeof(b));
      }
      catch (...)
      {
      }
    }
  }
}

static void ForwardLoop(int vport, int aport)
{
  auto mk = [](int port) -> int
  {
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a.sin_port = htons(static_cast<uint16_t>(port));
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    if (port <= 0 || bind(fd, reinterpret_cast<sockaddr*>(&a), sizeof(a)) != 0)
    {
      close(fd);
      return -1;
    }
    return fd;
  };
  int fv = mk(vport), fa = mk(aport);
  Log("RTP in: video udp/" + std::to_string(vport) + (fv < 0 ? " (unavailable)" : "") + " audio udp/" + std::to_string(aport) +
      (fa < 0 ? " (unavailable)" : ""));
  uint8_t buf[2048];
  while (g_run)
  {
    pollfd pf[2] = {{fv, POLLIN, 0}, {fa, POLLIN, 0}};
    if (poll(pf, 2, 200) <= 0)
      continue;
    for (int k = 0; k < 2; k++)
    {
      if (!(pf[k].revents & POLLIN))
        continue;
      ssize_t n = recv(pf[k].fd, buf, sizeof(buf), 0);
      if (n < 12)
        continue;
      auto f = k == 0 ? g_fv : g_fa;
      if (!f || !f->open)
        continue;
      buf[1] = static_cast<uint8_t>((buf[1] & 0x80) | f->pt);
      const double up = duration<double>(steady_clock::now() - g_t0).count();
      if (O.restartAfter && up >= O.restartAfter && !f->ssrcCur)
      {
        f->ssrcCur = f->ssrc ^ 0x00a5a500u; // the sender restarted: new SSRC, new sequence and timestamp base
        f->seqOff += 31000;
        f->tsOff += 0x40000000u;
        Log(std::string("RESTART ") + (f->video ? "video" : "audio") + ": new ssrc " + std::to_string(f->ssrcCur.load()));
      }
      if (O.seqJumpAfter && up >= O.seqJumpAfter && f->seqOff.load() == 0)
      {
        f->seqOff += 20000;
        Log(std::string("SEQ JUMP ") + (f->video ? "video" : "audio"));
      }
      const uint32_t ssrcOut = f->ssrcCur ? f->ssrcCur.load() : f->ssrc;
      uint32_t ts0 = (static_cast<uint32_t>(buf[4]) << 24) | (buf[5] << 16) | (buf[6] << 8) | buf[7];
      ts0 += f->tsOff;
      const bool big = f->video && O.bigAuAfter && up >= O.bigAuAfter && up < O.bigAuAfter + O.bigAuSecs;
      int copies = big ? 300 : 1;
      static uint32_t bigTs = 0;
      static bool bigOn = false;
      if (big && !bigOn)
      {
        bigOn = true;
        bigTs = ts0;
        Log("BIG AU video starts");
      }
      if (big)
        ts0 = bigTs, buf[1] &= 0x7f; // no marker: the unit never ends
      else if (bigOn && f->video)
      {
        bigOn = false;
        f->tsOff += 90000; // the next picture is a new one
        ts0 += 90000;
        Log("BIG AU video ends");
      }
      for (int c = 0; c < copies; c++)
      {
        uint16_t sq = static_cast<uint16_t>(((buf[2] << 8) | buf[3]) + f->seqOff.load());
        if (c > 0)
          sq = static_cast<uint16_t>(sq + 0), f->seqOff += 1, sq = static_cast<uint16_t>(((buf[2] << 8) | buf[3]) + f->seqOff.load());
        uint8_t out[2048];
        memcpy(out, buf, static_cast<size_t>(n));
        out[2] = sq >> 8;
        out[3] = sq;
        out[4] = ts0 >> 24;
        out[5] = ts0 >> 16;
        out[6] = ts0 >> 8;
        out[7] = ts0;
        out[8] = ssrcOut >> 24;
        out[9] = ssrcOut >> 16;
        out[10] = ssrcOut >> 8;
        out[11] = ssrcOut;
        f->lastTs = ts0;
        f->lastArrivalUs = duration_cast<microseconds>(steady_clock::now().time_since_epoch()).count();
        if (f->pktCount++ == 0)
          Log(std::string("first RTP forwarded on ") + (f->video ? "video" : "audio"));
        f->octets += static_cast<uint32_t>(n - 12);
        try
        {
          if (!f->track->send(reinterpret_cast<const std::byte*>(out), static_cast<size_t>(n)) && !f->warned.exchange(true))
            Log("send returned false (track direction / not open?)");
        }
        catch (const std::exception& e)
        {
          if (!f->warned.exchange(true))
            Log(std::string("send: ") + e.what());
        }
      }
      continue;
    }
  }
}

static void ObuLoop()
{
  // AV1: temporal units of a low-overhead OBU file (ffmpeg -c:v libsvtav1 -f obu), packetized by libdatachannel
  std::ifstream in(O.obu, std::ios::binary);
  std::vector<uint8_t> data((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  std::vector<std::pair<size_t, size_t>> tus;
  size_t o = 0, start = 0;
  bool have = false;
  while (o < data.size())
  {
    uint8_t h = data[o];
    int type = (h >> 3) & 15;
    bool ext = h & 4;
    size_t p = o + 1 + (ext ? 1 : 0), sz = 0;
    int sh = 0;
    while (p < data.size())
    {
      uint8_t b = data[p++];
      sz |= static_cast<size_t>(b & 0x7f) << sh;
      sh += 7;
      if (!(b & 0x80))
        break;
    }
    if (type == 2 && have)
      tus.emplace_back(start, o - start), start = o;
    else if (type == 2)
      start = o, have = true;
    o = p + sz;
  }
  if (have && start < data.size())
    tus.emplace_back(start, data.size() - start);
  Log("AV1: " + std::to_string(tus.size()) + " temporal units from " + O.obu);
  size_t idx = 0;
  rtc::SSRC ssrc = 0;
  std::shared_ptr<rtc::RtpPacketizationConfig> cfg;
  std::shared_ptr<rtc::AV1RtpPacketizer> pk;
  std::shared_ptr<Fwd> cur;
  while (g_run)
  {
    auto f = g_fv;
    if (!f || !f->open)
    {
      std::this_thread::sleep_for(milliseconds(50));
      continue;
    }
    if (f != cur)
    {
      cur = f;
      ssrc = f->ssrc;
      cfg = std::make_shared<rtc::RtpPacketizationConfig>(ssrc, "video", static_cast<uint8_t>(f->pt), 90000);
      pk = std::make_shared<rtc::AV1RtpPacketizer>(rtc::AV1RtpPacketizer::Packetization::TemporalUnit, cfg, 1200);
      auto sr = std::make_shared<rtc::RtcpSrReporter>(cfg);
      pk->addToChain(sr);
      f->track->setMediaHandler(pk);
      idx = 0;
    }
    auto& tu = tus[idx++ % tus.size()];
    cfg->timestamp = cfg->timestamp + 90000 / static_cast<uint32_t>(O.fps);
    try
    {
      f->track->send(reinterpret_cast<const std::byte*>(data.data() + tu.first), tu.second);
    }
    catch (const std::exception& e)
    {
      Log(std::string("av1 send: ") + e.what());
    }
    std::this_thread::sleep_for(milliseconds(1000 / O.fps));
  }
}

static std::shared_ptr<Fwd> MakeFwd(const std::shared_ptr<rtc::Track>& t, bool video, int pt, int clock, uint32_t ssrc)
{
  auto f = std::make_shared<Fwd>();
  f->track = t;
  f->video = video;
  f->pt = pt;
  f->clock = clock;
  f->ssrc = ssrc;
  t->onOpen([f, video]() { f->open = true; Log(std::string(video ? "video" : "audio") + " track open"); });
  t->onMessage(
      [video](rtc::binary b)
      {
        // RTCP of the client: RR (201), RTPFB (205: NACK = fmt 1), PSFB (206: PLI = fmt 1, FIR = 4)
        size_t o = 0;
        const uint8_t* d = reinterpret_cast<const uint8_t*>(b.data());
        while (o + 4 <= b.size())
        {
          int fmt = d[o] & 31, pt = d[o + 1];
          size_t len = (static_cast<size_t>(d[o + 2]) << 8 | d[o + 3]) * 4 + 4;
          if (pt == 206 && fmt == 1)
            Log(std::string("RTCP PLI received on ") + (video ? "video" : "audio"));
          else if (pt == 206 && fmt == 4)
            Log("RTCP FIR received");
          else if (pt == 205 && fmt == 1)
            Log("RTCP NACK received");
          if (len == 0)
            break;
          o += len;
        }
      },
      nullptr);
  return f;
}

static std::string HandleRequest(const std::string& method, const std::string& target,
                                 const std::map<std::string, std::string>& h, const std::string& body)
{
  Log(method + " " + target + (h.count("authorization") ? "  [Authorization present]" : "") +
      (h.count("if-match") ? "  [If-Match " + h.at("if-match") + "]" : ""));
  const bool isRes = target.compare(0, 10, "/resource/") == 0;
  if (method == "OPTIONS" && !O.noOptions && (target == O.path || isRes))
  {
    std::string hd = "Allow: OPTIONS, POST, PATCH, DELETE\r\n";
    if (O.trickle)
      hd += "Accept-Patch: application/trickle-ice-sdpfrag\r\n";
    if (!O.linkIce.empty())
      hd += "Link: <" + O.linkIce + ">; rel=\"ice-server\"\r\n";
    return Resp(204, "No Content", hd);
  }
  if (!O.bearer.empty())
  {
    auto it = h.find("authorization");
    if (it == h.end() || it->second != "Bearer " + O.bearer)
    {
      Log("  -> 401 (bearer missing or wrong)");
      return Resp(401, "Unauthorized", "WWW-Authenticate: Bearer realm=\"whep\"\r\n");
    }
  }
  if (method == "POST" && O.redirect && target == "/entry")
  {
    Log("  -> 307 to " + O.path);
    return Resp(307, "Temporary Redirect", "Location: " + O.path + "\r\n");
  }
  if (method == "POST" && !O.redirectTo.empty() && target == "/entry")
  {
    Log("  -> 307 to " + O.redirectTo);
    return Resp(307, "Temporary Redirect", "Location: " + O.redirectTo + "\r\n");
  }
  if (method == "POST" && target.compare(0, O.path.size(), O.path) == 0)
  {
    auto ct = h.find("content-type");
    if (ct == h.end() || Lower(ct->second).find("application/sdp") != 0)
      return Resp(415, "Unsupported Media Type");
    auto res = std::make_shared<Resource>();
    {
      std::lock_guard<std::mutex> lk(g_mu);
      res->id = g_next++;
    }
    try
    {
      rtc::Configuration cfg;
      res->pc = std::make_shared<rtc::PeerConnection>(cfg);
      std::mutex m;
      std::condition_variable cv;
      bool gathered = false;
      std::weak_ptr<Resource> wr = res;
      res->pc->onGatheringStateChange(
          [&](rtc::PeerConnection::GatheringState s)
          {
            if (s == rtc::PeerConnection::GatheringState::Complete)
            {
              std::lock_guard<std::mutex> lk(m);
              gathered = true;
              cv.notify_all();
            }
          });
      res->pc->onStateChange([id = res->id](rtc::PeerConnection::State s) { Log("pc " + std::to_string(id) + " state " + std::to_string(static_cast<int>(s))); });
      res->pc->onTrack(
          [res](std::shared_ptr<rtc::Track> t)
          {
            auto d = t->description();
            const bool video = d.type() == "video";
            int pt = 0, clock = video ? 90000 : 48000;
            std::string codec;
            if (auto* mm = dynamic_cast<rtc::Description::Media*>(&d))
              for (int p : mm->payloadTypes())
              {
                pt = p;
                if (auto* rm = mm->rtpMap(p))
                {
                  clock = rm->clockRate;
                  codec = rm->format;
                }
              }
            Log(std::string("track ") + d.type() + " mid " + d.mid() + " pt " + std::to_string(pt) + " " + codec + "/" + std::to_string(clock));
            auto f = MakeFwd(t, video, pt, clock, video ? 0x11110001u : 0x22220002u);
            (video ? res->v : res->a) = f;
            (video ? g_fv : g_fa) = f;
          });
      std::string offer = FilterOffer(body, O.video, O.audio);
      res->pc->setRemoteDescription(rtc::Description(offer, rtc::Description::Type::Offer));
      {
        std::unique_lock<std::mutex> lk(m);
        cv.wait_for(lk, seconds(3), [&] { return gathered; });
      }
      auto ld = res->pc->localDescription();
      if (!ld)
        return Resp(500, "Internal Server Error");
      std::string answer = std::string(*ld);
      if (!O.noSsrc)
      {
        // like every WebRTC stack: a=ssrc lines in the sendonly sections (libdatachannel routes media by SSRC)
        std::string out2;
        std::istringstream is(answer);
        std::string l, kind;
        std::vector<std::string> lines;
        while (std::getline(is, l))
        {
          if (!l.empty() && l.back() == '\r')
            l.pop_back();
          lines.push_back(l);
        }
        for (size_t i = 0; i < lines.size(); i++)
        {
          out2 += lines[i] + "\r\n";
          bool last = i + 1 == lines.size() || lines[i + 1].compare(0, 2, "m=") == 0;
          if (last && !kind.empty())
            out2 += "a=ssrc:" + std::string(kind == "video" ? "286326785" : "572653570") + " cname:whep-test\r\n";
          if (lines[i].compare(0, 8, "m=video ") == 0)
            kind = "video";
          else if (lines[i].compare(0, 8, "m=audio ") == 0)
            kind = "audio";
          else if (lines[i].compare(0, 2, "m=") == 0)
            kind = "";
          if (last)
            kind.clear();
        }
        answer = out2;
      }
      std::string loc = "/resource/" + std::to_string(res->id);
      if (O.absLocation)
        loc = "http://127.0.0.1:" + std::to_string(O.port) + loc;
      std::string hd = O.noLocation ? "" : "Location: " + loc + "\r\n";
      hd += "ETag: \"e" + std::to_string(res->id) + "-1\"\r\n";
      if (O.trickle)
        hd += "Accept-Patch: application/trickle-ice-sdpfrag\r\n";
      if (!O.linkIce.empty())
        hd += "Link: <" + O.linkIce + ">; rel=\"ice-server\"\r\n";
      {
        std::lock_guard<std::mutex> lk(g_mu);
        g_res[res->id] = res;
      }
      Log("  -> 201 " + loc);
      return Resp(201, "Created", hd, answer, "application/sdp");
    }
    catch (const std::exception& e)
    {
      Log(std::string("  -> 400: ") + e.what());
      return Resp(400, "Bad Request", "", e.what(), "text/plain");
    }
  }
  if (isRes)
  {
    int id = atoi(target.c_str() + 10);
    std::shared_ptr<Resource> res;
    {
      std::lock_guard<std::mutex> lk(g_mu);
      auto it = g_res.find(id);
      if (it != g_res.end())
        res = it->second;
    }
    if (!res)
      return Resp(404, "Not Found");
    if (method == "DELETE")
    {
      Log("  -> DELETE session " + std::to_string(id) + " (closing the PeerConnection)");
      if (res->v && g_fv == res->v)
        g_fv.reset();
      if (res->a && g_fa == res->a)
        g_fa.reset();
      try
      {
        res->pc->close();
      }
      catch (...)
      {
      }
      std::lock_guard<std::mutex> lk(g_mu);
      g_res.erase(id);
      return Resp(200, "OK");
    }
    if (method == "PATCH")
    {
      auto im = h.find("if-match");
      std::string cur = "\"e" + std::to_string(id) + "-" + std::to_string(res->etag) + "\"";
      if (im != h.end() && im->second != "*" && im->second != cur)
      {
        Log("  -> 412 (If-Match " + im->second + " != " + cur + ")");
        return Resp(412, "Precondition Failed");
      }
      std::istringstream is(body);
      std::string l;
      int n = 0;
      bool end = false;
      std::string mid = "video";
      while (std::getline(is, l))
      {
        if (!l.empty() && l.back() == '\r')
          l.pop_back();
        if (l.compare(0, 6, "a=mid:") == 0)
          mid = l.substr(6);
        if (l.compare(0, 12, "a=candidate:") == 0)
        {
          try
          {
            res->pc->addRemoteCandidate(rtc::Candidate(l.substr(2), mid));
            n++;
          }
          catch (const std::exception& e)
          {
            Log(std::string("candidate: ") + e.what());
          }
        }
        if (l == "a=end-of-candidates")
          end = true;
      }
      res->etag++;
      Log("  -> 204 trickle: " + std::to_string(n) + " candidate(s)" + (end ? ", end-of-candidates" : ""));
      return Resp(204, "No Content", "ETag: \"e" + std::to_string(id) + "-" + std::to_string(res->etag) + "\"\r\n");
    }
  }
  return Resp(404, "Not Found");
}

int main(int argc, char** argv)
{
  for (int i = 1; i < argc; i++)
  {
    std::string a = argv[i];
    auto nx = [&]() { return std::string(i + 1 < argc ? argv[++i] : ""); };
    if (a == "--port") O.port = atoi(nx().c_str());
    else if (a == "--path") O.path = nx();
    else if (a == "--bearer") O.bearer = nx();
    else if (a == "--redirect") O.redirect = true;
    else if (a == "--abs-location") O.absLocation = true;
    else if (a == "--trickle") O.trickle = true;
    else if (a == "--no-options") O.noOptions = true;
    else if (a == "--no-ssrc") O.noSsrc = true;
    else if (a == "--no-sr-audio") O.noSrAudio = true;
    else if (a == "--no-sr-video") O.noSrVideo = true;
    else if (a == "--sr-delay-audio") O.srDelayAudio = atoi(nx().c_str());
    else if (a == "--sr-delay-video") O.srDelayVideo = atoi(nx().c_str());
    else if (a == "--restart-after") O.restartAfter = atoi(nx().c_str());
    else if (a == "--seq-jump-after") O.seqJumpAfter = atoi(nx().c_str());
    else if (a == "--big-au-after") O.bigAuAfter = atoi(nx().c_str());
    else if (a == "--redirect-to") O.redirectTo = nx();
    else if (a == "--sr-skew-audio") O.srSkewAudio = atoi(nx().c_str());
    else if (a == "--link-ice") O.linkIce = nx();
    else if (a == "--video") O.video = Lower(nx());
    else if (a == "--audio") O.audio = Lower(nx());
    else if (a == "--rtp-video") O.rtpVideo = atoi(nx().c_str());
    else if (a == "--rtp-audio") O.rtpAudio = atoi(nx().c_str());
    else if (a == "--obu") O.obu = nx();
    else if (a == "--fps") O.fps = atoi(nx().c_str());
  }
  signal(SIGPIPE, SIG_IGN);
  signal(SIGTERM, [](int) { g_run = false; });
  signal(SIGINT, [](int) { g_run = false; });
  int ls = socket(AF_INET, SOCK_STREAM, 0);
  int one = 1;
  setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
  sockaddr_in a{};
  a.sin_family = AF_INET;
  a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  a.sin_port = htons(static_cast<uint16_t>(O.port));
  if (bind(ls, reinterpret_cast<sockaddr*>(&a), sizeof(a)) != 0 || listen(ls, 8) != 0)
  {
    perror("bind");
    return 1;
  }
  Log("WHEP test server on http://127.0.0.1:" + std::to_string(O.port) + O.path + " video " + O.video + " audio " + O.audio);
  std::thread fw;
  if (O.obu.empty())
    fw = std::thread(ForwardLoop, O.rtpVideo, O.rtpAudio);
  else
    fw = std::thread(ObuLoop);
  std::thread sr(SendReports);
  while (g_run)
  {
    pollfd pf = {ls, POLLIN, 0};
    if (poll(&pf, 1, 200) <= 0)
      continue;
    int c = accept(ls, nullptr, nullptr);
    if (c < 0)
      continue;
    std::string raw;
    size_t he = std::string::npos;
    size_t cl = 0;
    char tmp[4096];
    while (true)
    {
      pollfd p2 = {c, POLLIN, 0};
      if (poll(&p2, 1, 3000) <= 0)
        break;
      ssize_t n = recv(c, tmp, sizeof(tmp), 0);
      if (n <= 0)
        break;
      raw.append(tmp, static_cast<size_t>(n));
      if (he == std::string::npos && (he = raw.find("\r\n\r\n")) != std::string::npos)
      {
        he += 4;
        std::string lh = Lower(raw.substr(0, he));
        size_t p = lh.find("\r\ncontent-length:");
        if (p != std::string::npos)
          cl = static_cast<size_t>(atol(lh.c_str() + p + 17));
      }
      if (he != std::string::npos && raw.size() >= he + cl)
        break;
    }
    if (he != std::string::npos)
    {
      std::istringstream is(raw.substr(0, he));
      std::string method, target, ver, l;
      is >> method >> target >> ver;
      std::getline(is, l);
      std::map<std::string, std::string> h;
      while (std::getline(is, l) && l != "\r" && !l.empty())
      {
        if (l.back() == '\r')
          l.pop_back();
        size_t cp = l.find(':');
        if (cp == std::string::npos)
          continue;
        std::string v = l.substr(cp + 1);
        while (!v.empty() && v[0] == ' ')
          v.erase(0, 1);
        h[Lower(l.substr(0, cp))] = v;
      }
      std::string resp = HandleRequest(method, target, h, raw.substr(he, cl));
      send(c, resp.data(), resp.size(), MSG_NOSIGNAL);
    }
    close(c);
  }
  g_run = false;
  fw.join();
  sr.join();
  return 0;
}
