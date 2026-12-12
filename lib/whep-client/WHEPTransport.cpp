/*
 *  WHEP (WebRTC-HTTP egress) client transport for tvheadend live TV.
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "WHEPTransport.h"

#include <algorithm>
#include <cerrno>
#include <cinttypes>
#include <cstdio>
#include <cstring>
#include <deque>
#include <set>
#include <tuple>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <BaseTsd.h>
#include <filesystem>
#include <mutex>
typedef SSIZE_T ssize_t;
#else
#include <arpa/inet.h>
#include <dirent.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include "whep_bwe.h"

#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/ssl.h>
#include <openssl/x509_vfy.h>
#include <openssl/x509v3.h>
#include <rtc/rtc.hpp>

namespace tvheadend
{
namespace whep
{
// ---------------------------------------------------------------- socket portability (POSIX / Winsock)
#ifdef _WIN32
typedef SOCKET sock_t;
static const sock_t kNoSock = INVALID_SOCKET;
static void SockInit()
{
  static std::once_flag once;
  std::call_once(once,
                 []()
                 {
                   WSADATA d;
                   WSAStartup(MAKEWORD(2, 2), &d);
                 });
}
static int SockPoll(struct pollfd* pf, int timeoutMs) { return WSAPoll(pf, 1, timeoutMs); }
static void SockClose(sock_t fd) { closesocket(fd); }
static void SockNonBlock(sock_t fd)
{
  u_long on = 1;
  ioctlsocket(fd, FIONBIO, &on);
}
static bool SockWouldBlock() { return WSAGetLastError() == WSAEWOULDBLOCK || WSAGetLastError() == WSAEINTR; }
static bool SockInProgress() { return WSAGetLastError() == WSAEWOULDBLOCK || WSAGetLastError() == WSAEINPROGRESS; }
static const int kSendFlags = 0;
#else
typedef int sock_t;
static const sock_t kNoSock = -1;
static void SockInit() {}
static int SockPoll(struct pollfd* pf, int timeoutMs) { return poll(pf, 1, timeoutMs); }
static void SockClose(sock_t fd) { close(fd); }
static void SockNonBlock(sock_t fd) { fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK); }
static bool SockWouldBlock() { return errno == EAGAIN || errno == EINTR; }
static bool SockInProgress() { return errno == EINPROGRESS; }
static const int kSendFlags = MSG_NOSIGNAL;
#endif

static const int64_t kSrPlausibleUs = 3000000; // max disagreement of the SR clocks of two tracks (see EnsureSync)

namespace
{
constexpr int LOG_ERR = 0, LOG_WARN = 1, LOG_INFO = 2, LOG_DBG = 3;

// ---------------------------------------------------------------- JSON (control channel)

} // namespace

struct Json
{
  enum Type { Null, Bool, Num, Str, Arr, Obj } type = Null;
  bool b = false;
  double n = 0;
  std::string s;
  std::vector<Json> a;
  std::vector<std::pair<std::string, Json>> o;

  const Json* Get(const std::string& k) const
  {
    for (const auto& kv : o)
      if (kv.first == k)
        return &kv.second;
    return nullptr;
  }
  std::string Str_(const std::string& k, const std::string& def = "") const
  {
    const Json* j = Get(k);
    return j && j->type == Str ? j->s : def;
  }
  bool Bool_(const std::string& k, bool def = false) const
  {
    const Json* j = Get(k);
    return j && j->type == Bool ? j->b : def;
  }
  double Num_(const std::string& k, double def = 0) const
  {
    const Json* j = Get(k);
    return j && j->type == Num ? j->n : def;
  }
};

namespace
{

struct JsonParser
{
  const std::string& t;
  size_t p = 0;
  explicit JsonParser(const std::string& s) : t(s) {}
  void Ws()
  {
    while (p < t.size() && (t[p] == ' ' || t[p] == '\t' || t[p] == '\n' || t[p] == '\r'))
      p++;
  }
  bool Lit(const char* l)
  {
    size_t n = strlen(l);
    if (t.compare(p, n, l) == 0)
    {
      p += n;
      return true;
    }
    return false;
  }
  bool ParseString(std::string& out)
  {
    if (p >= t.size() || t[p] != '"')
      return false;
    p++;
    out.clear();
    while (p < t.size() && t[p] != '"')
    {
      char c = t[p++];
      if (c == '\\' && p < t.size())
      {
        char e = t[p++];
        switch (e)
        {
          case 'n': out += '\n'; break;
          case 't': out += '\t'; break;
          case 'r': out += '\r'; break;
          case 'b': out += '\b'; break;
          case 'f': out += '\f'; break;
          case 'u':
          {
            if (p + 4 > t.size())
              return false;
            unsigned cp = static_cast<unsigned>(strtoul(t.substr(p, 4).c_str(), nullptr, 16));
            p += 4;
            if (cp < 0x80)
              out += static_cast<char>(cp);
            else if (cp < 0x800)
            {
              out += static_cast<char>(0xC0 | (cp >> 6));
              out += static_cast<char>(0x80 | (cp & 0x3F));
            }
            else
            {
              out += static_cast<char>(0xE0 | (cp >> 12));
              out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
              out += static_cast<char>(0x80 | (cp & 0x3F));
            }
            break;
          }
          default: out += e;
        }
      }
      else
        out += c;
    }
    if (p >= t.size())
      return false;
    p++;
    return true;
  }
  bool Value(Json& j, int depth = 0)
  {
    if (depth > 16)
      return false;
    Ws();
    if (p >= t.size())
      return false;
    char c = t[p];
    if (c == '{')
    {
      p++;
      j.type = Json::Obj;
      Ws();
      if (p < t.size() && t[p] == '}')
      {
        p++;
        return true;
      }
      for (;;)
      {
        Ws();
        std::string k;
        if (!ParseString(k))
          return false;
        Ws();
        if (p >= t.size() || t[p++] != ':')
          return false;
        Json v;
        if (!Value(v, depth + 1))
          return false;
        j.o.emplace_back(std::move(k), std::move(v));
        Ws();
        if (p >= t.size())
          return false;
        if (t[p] == ',')
        {
          p++;
          continue;
        }
        if (t[p] == '}')
        {
          p++;
          return true;
        }
        return false;
      }
    }
    if (c == '[')
    {
      p++;
      j.type = Json::Arr;
      Ws();
      if (p < t.size() && t[p] == ']')
      {
        p++;
        return true;
      }
      for (;;)
      {
        Json v;
        if (!Value(v, depth + 1))
          return false;
        j.a.push_back(std::move(v));
        Ws();
        if (p >= t.size())
          return false;
        if (t[p] == ',')
        {
          p++;
          continue;
        }
        if (t[p] == ']')
        {
          p++;
          return true;
        }
        return false;
      }
    }
    if (c == '"')
    {
      j.type = Json::Str;
      return ParseString(j.s);
    }
    if (Lit("true"))
    {
      j.type = Json::Bool;
      j.b = true;
      return true;
    }
    if (Lit("false"))
    {
      j.type = Json::Bool;
      return true;
    }
    if (Lit("null"))
      return true;
    char* end = nullptr;
    j.n = strtod(t.c_str() + p, &end);
    if (end == t.c_str() + p)
      return false;
    j.type = Json::Num;
    p = static_cast<size_t>(end - t.c_str());
    return true;
  }
};

bool ParseJson(const std::string& s, Json& out)
{
  JsonParser jp(s);
  out = Json();
  return jp.Value(out);
}

std::string JsonEscape(const std::string& s)
{
  std::string o = "\"";
  for (unsigned char c : s)
  {
    if (c == '"' || c == '\\')
    {
      o += '\\';
      o += static_cast<char>(c);
    }
    else if (c < 0x20)
    {
      char b[8];
      snprintf(b, sizeof(b), "\\u%04x", c);
      o += b;
    }
    else
      o += static_cast<char>(c);
  }
  return o + "\"";
}

// ---------------------------------------------------------------- crypto helpers

std::string Md5Hex(const std::string& in)
{
  unsigned char md[EVP_MAX_MD_SIZE];
  unsigned int mdl = 0;
  EVP_Digest(in.data(), in.size(), md, &mdl, EVP_md5(), nullptr);
  static const char hex[] = "0123456789abcdef";
  std::string o;
  for (unsigned i = 0; i < mdl; i++)
  {
    o += hex[md[i] >> 4];
    o += hex[md[i] & 15];
  }
  return o;
}

std::string Base64(const std::string& in)
{
  static const char tbl[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::string o;
  size_t i = 0;
  while (i + 2 < in.size())
  {
    uint32_t v = (static_cast<uint8_t>(in[i]) << 16) | (static_cast<uint8_t>(in[i + 1]) << 8) |
                 static_cast<uint8_t>(in[i + 2]);
    o += tbl[v >> 18];
    o += tbl[(v >> 12) & 63];
    o += tbl[(v >> 6) & 63];
    o += tbl[v & 63];
    i += 3;
  }
  if (i + 1 == in.size())
  {
    uint32_t v = static_cast<uint8_t>(in[i]) << 16;
    o += tbl[v >> 18];
    o += tbl[(v >> 12) & 63];
    o += "==";
  }
  else if (i + 2 == in.size())
  {
    uint32_t v = (static_cast<uint8_t>(in[i]) << 16) | (static_cast<uint8_t>(in[i + 1]) << 8);
    o += tbl[v >> 18];
    o += tbl[(v >> 12) & 63];
    o += tbl[(v >> 6) & 63];
    o += '=';
  }
  return o;
}

std::string DigestResponse(const std::string& user, const std::string& pass, const std::string& realm,
                           const std::string& nonce, const std::string& method, const std::string& uri,
                           const std::string& qop, const std::string& nc, const std::string& cnonce)
{
  std::string ha1 = Md5Hex(user + ":" + realm + ":" + pass);
  std::string ha2 = Md5Hex(method + ":" + uri);
  if (qop.empty())
    return Md5Hex(ha1 + ":" + nonce + ":" + ha2);
  return Md5Hex(ha1 + ":" + nonce + ":" + nc + ":" + cnonce + ":" + qop + ":" + ha2);
}

// parse key=value, key="value" pairs of an auth challenge
std::map<std::string, std::string> ParseAuthParams(const std::string& s)
{
  std::map<std::string, std::string> m;
  size_t p = 0;
  while (p < s.size())
  {
    while (p < s.size() && (s[p] == ' ' || s[p] == ','))
      p++;
    size_t eq = s.find('=', p);
    if (eq == std::string::npos)
      break;
    std::string k = s.substr(p, eq - p);
    std::transform(k.begin(), k.end(), k.begin(), [](unsigned char c) { return std::tolower(c); });
    p = eq + 1;
    std::string v;
    if (p < s.size() && s[p] == '"')
    {
      p++;
      while (p < s.size() && s[p] != '"')
      {
        if (s[p] == '\\' && p + 1 < s.size())
          p++;
        v += s[p++];
      }
      p++;
    }
    else
    {
      while (p < s.size() && s[p] != ',')
        v += s[p++];
    }
    m[k] = v;
  }
  return m;
}

std::string Lower(std::string s)
{
  std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return std::tolower(c); });
  return s;
}

// ---------------------------------------------------------------- H.264 helpers

struct BitReader
{
  std::vector<uint8_t> d; // unescaped
  size_t pos = 0; // bit position
  BitReader(const uint8_t* p, size_t n)
  {
    d.reserve(n);
    int zeros = 0;
    for (size_t i = 0; i < n; i++)
    {
      if (zeros >= 2 && p[i] == 3)
      {
        zeros = 0;
        continue;
      }
      zeros = p[i] == 0 ? zeros + 1 : 0;
      d.push_back(p[i]);
    }
  }
  bool Eof() const { return pos >= d.size() * 8; }
  uint32_t U1()
  {
    if (Eof())
      return 0;
    uint32_t v = (d[pos >> 3] >> (7 - (pos & 7))) & 1;
    pos++;
    return v;
  }
  uint32_t U(int n)
  {
    uint32_t v = 0;
    while (n-- > 0)
      v = (v << 1) | U1();
    return v;
  }
  uint32_t Ue()
  {
    int z = 0;
    while (!Eof() && U1() == 0 && z < 32)
      z++;
    if (z == 0)
      return 0;
    if (z >= 32) // 1u << 32 is undefined: no valid value is that large
      return 0xffffffffu;
    return ((1u << z) - 1) + U(z);
  }
  int32_t Se()
  {
    uint32_t k = Ue();
    return (k & 1) ? static_cast<int32_t>((k + 1) / 2) : -static_cast<int32_t>(k / 2);
  }
};

bool ParseSps(const uint8_t* sps, size_t n, VideoInfo& vi)
{
  if (n < 4)
    return false;
  BitReader br(sps + 1, n - 1); // skip the NAL header
  int profile = static_cast<int>(br.U(8));
  br.U(8);
  int level = static_cast<int>(br.U(8));
  br.Ue(); // sps id
  uint32_t chroma = 1;
  switch (profile)
  {
    case 100: case 110: case 122: case 244: case 44: case 83: case 86: case 118: case 128:
    case 138: case 139: case 134: case 135:
    {
      chroma = br.Ue();
      if (chroma == 3)
        br.U1();
      br.Ue();
      br.Ue();
      br.U1();
      if (br.U1())
      {
        for (uint32_t i = 0; i < (chroma != 3 ? 8u : 12u); i++)
          if (br.U1())
          {
            int size = i < 6 ? 16 : 64, last = 8, next = 8;
            for (int j = 0; j < size; j++)
            {
              if (next != 0)
              {
                next = (last + br.Se() + 256) % 256;
              }
              last = next == 0 ? last : next;
            }
          }
      }
      break;
    }
    default: break;
  }
  br.Ue(); // log2_max_frame_num
  uint32_t poc = br.Ue();
  if (poc == 0)
    br.Ue();
  else if (poc == 1)
  {
    br.U1();
    br.Se();
    br.Se();
    uint32_t cnt = br.Ue();
    for (uint32_t i = 0; i < cnt && i < 256; i++)
      br.Se();
  }
  br.Ue(); // max_num_ref_frames
  br.U1();
  uint32_t wmb = br.Ue() + 1, hmu = br.Ue() + 1;
  uint32_t fmo = br.U1();
  if (!fmo)
    br.U1();
  br.U1();
  uint32_t cl = 0, cr = 0, ct = 0, cb = 0;
  if (br.U1())
  {
    cl = br.Ue();
    cr = br.Ue();
    ct = br.Ue();
    cb = br.Ue();
  }
  if (br.Eof() || wmb > 1000 || hmu > 1000)
    return false;
  // VUI: aspect ratio, timing
  vi.sarNum = vi.sarDen = vi.fpsNum = vi.fpsDen = 0;
  if (br.U1())
  {
    if (br.U1())
    {
      static const int sar[17][2] = {{0, 0},  {1, 1},   {12, 11}, {10, 11}, {16, 11}, {40, 33},
                                     {24, 11}, {20, 11}, {32, 11}, {80, 33}, {18, 11}, {15, 11},
                                     {64, 33}, {160, 99}, {4, 3},   {3, 2},   {2, 1}};
      uint32_t idc = br.U(8);
      if (idc == 255)
      {
        vi.sarNum = static_cast<int>(br.U(16));
        vi.sarDen = static_cast<int>(br.U(16));
      }
      else if (idc >= 1 && idc <= 16)
      {
        vi.sarNum = sar[idc][0];
        vi.sarDen = sar[idc][1];
      }
    }
    if (br.U1())
      br.U1(); // overscan
    if (br.U1())
    {
      br.U(4); // video_format, full range
      if (br.U1())
        br.U(24);
    }
    if (br.U1())
    {
      br.Ue();
      br.Ue();
    }
    if (br.U1())
    {
      uint32_t units = br.U(32), scale = br.U(32);
      if (!br.Eof() && units > 0 && scale > 0 && units <= 0x3fffffffu && scale <= 0x7fffffffu)
      {
        vi.fpsNum = static_cast<int>(scale);
        vi.fpsDen = static_cast<int>(units) * 2;
      }
    }
    if (br.Eof() || vi.sarNum <= 0 || vi.sarDen <= 0)
      vi.sarNum = vi.sarDen = 0;
  }
  uint32_t cux = (chroma == 1 || chroma == 2) ? 2 : 1;
  uint32_t cuy = (chroma == 1 ? 2 : 1) * (2 - fmo);
  const int64_t w64 = static_cast<int64_t>(wmb) * 16 - static_cast<int64_t>(cux) * (static_cast<int64_t>(cl) + cr);
  const int64_t h64 = static_cast<int64_t>(2 - fmo) * hmu * 16 - static_cast<int64_t>(cuy) * (static_cast<int64_t>(ct) + cb);
  if (w64 < 16 || h64 < 16 || w64 > 16384 || h64 > 16384) // crop outside the picture / absurd size
    return false;
  vi.width = static_cast<int>(w64);
  vi.height = static_cast<int>(h64);
  vi.profileIdc = profile;
  vi.levelIdc = level;
  return true;
}

// H.265 SPS (NAL with its 2 byte header): picture size
bool ParseHevcSps(const uint8_t* sps, size_t n, VideoInfo& vi)
{
  if (n < 16)
    return false;
  BitReader br(sps + 2, n - 2);
  br.U(4); // vps id
  uint32_t maxSub = br.U(3);
  br.U1(); // temporal id nesting
  // profile_tier_level(1, maxSub): general part is 88 bits, then the level
  vi.profileIdc = 0;
  br.U(2);
  br.U1();
  vi.profileIdc = static_cast<int>(br.U(5));
  br.U(32);
  br.U(16);
  br.U(16);
  br.U(16); // 4 flags + 43 reserved + 1: 48 bits in total after the 32 compat flags
  vi.levelIdc = static_cast<int>(br.U(8));
  uint32_t subProfile = 0, subLevel = 0;
  for (uint32_t i = 0; i < maxSub; i++)
  {
    subProfile |= br.U1() << i;
    subLevel |= br.U1() << i;
  }
  if (maxSub > 0)
    for (uint32_t i = maxSub; i < 8; i++)
      br.U(2);
  for (uint32_t i = 0; i < maxSub; i++)
  {
    if (subProfile & (1u << i))
    {
      br.U(32);
      br.U(32);
      br.U(24);
    }
    if (subLevel & (1u << i))
      br.U(8);
  }
  br.Ue(); // sps id
  uint32_t chroma = br.Ue();
  if (chroma == 3)
    br.U1();
  uint32_t w = br.Ue(), h = br.Ue();
  uint32_t cl = 0, cr = 0, ct = 0, cb = 0;
  if (br.U1())
  {
    cl = br.Ue();
    cr = br.Ue();
    ct = br.Ue();
    cb = br.Ue();
  }
  if (br.Eof() || w == 0 || h == 0 || w > 16384 || h > 16384)
    return false;
  uint32_t sx = (chroma == 1 || chroma == 2) ? 2 : 1, sy = chroma == 1 ? 2 : 1;
  const int64_t w64 = static_cast<int64_t>(w) - static_cast<int64_t>(sx) * (static_cast<int64_t>(cl) + cr);
  const int64_t h64 = static_cast<int64_t>(h) - static_cast<int64_t>(sy) * (static_cast<int64_t>(ct) + cb);
  if (w64 < 16 || h64 < 16 || w64 > 16384)
    return false;
  vi.width = static_cast<int>(w64);
  vi.height = static_cast<int>(h64);
  return true;
}

// slice_type: 0 P, 1 B, 2 I, 3 SP, 4 SI (+5)
int SliceType(const uint8_t* nal, size_t n)
{
  if (n < 2)
    return -1;
  BitReader br(nal + 1, std::min<size_t>(n - 1, 16));
  br.Ue();
  uint32_t st = br.Ue();
  return static_cast<int>(st % 5);
}

} // namespace

// ---------------------------------------------------------------- internal types

// Receiving RTCP session that remembers the send callback of the track, so that
// our own RTCP (generic NACK) can be sent as control messages: libdatachannel
// refuses ordinary binary messages on a recvonly track.
#define WHEP_TWCC_URI "http://www.ietf.org/id/draft-holmer-rmcat-transport-wide-cc-extensions-01"

class NackSession : public rtc::RtcpReceivingSession
{
public:
  void incoming(rtc::message_vector& messages, const rtc::message_callback& send) override
  {
    {
      std::lock_guard<std::mutex> lk(m_sendMutex);
      if (!m_send)
        m_send = send;
    }
    rtc::RtcpReceivingSession::incoming(messages, send);
  }
  bool SendRaw(const std::vector<uint8_t>& pkt)
  {
    rtc::message_callback cb;
    {
      std::lock_guard<std::mutex> lk(m_sendMutex);
      cb = m_send;
    }
    if (!cb)
      return false;
    const rtc::byte* b = reinterpret_cast<const rtc::byte*>(pkt.data());
    cb(rtc::make_message(b, b + pkt.size(), rtc::Message::Control));
    return true;
  }

private:
  std::mutex m_sendMutex;
  rtc::message_callback m_send;
};

struct WHEPTransport::Pending
{
  bool done = false;
  Json reply;
};

struct RtpPacket
{
  uint16_t seq = 0;
  uint32_t ts = 0;
  int pt = 0;
  bool marker = false;
  bool hasPtsOff = false;
  int32_t ptsOff = 0;
  int64_t arrival = 0;
  std::vector<uint8_t> payload;
};

struct WHEPTransport::Track
{
  StreamType type = StreamType::Video;
  Codec codec = Codec::Unknown;
  int clock = 90000;
  std::shared_ptr<rtc::Track> track;
  std::shared_ptr<NackSession> rr;
  StreamStats* st = nullptr;
  std::atomic<uint32_t> ssrc{0};
  std::atomic<bool> haveSsrc{false};
  // RFC 3550 A.1: probation of a new SSRC / of a sequence number jump (a restarted source)
  bool dropAu = false; ///< the rest of an access unit dropped for its size (RTP timestamp dropTs) is skipped
  uint32_t dropTs = 0;
  uint32_t candSsrc = 0;
  uint16_t candSeq = 0;
  int candCount = 0;
  uint16_t badSeq = 0;
  int badCount = 0;

  // reorder buffer
  bool started = false;
  int64_t highExt = 0, nextExt = 0;
  std::map<int64_t, RtpPacket> buf;
  int64_t gapSince = 0, lastNack = 0;
  struct NackState
  {
    int64_t last = 0;
    int tries = 0;
  };
  std::map<int64_t, NackState> nacks; ///< requested sequence numbers (extended)
  std::set<int64_t> givenUp; ///< skipped sequence numbers: a late arrival tells the buffer is too small
  int64_t waitUs = 60000; ///< adaptive reorder buffer: how long a gap is waited for
  // inter-arrival jitter (RFC 3550 style: change of the transit time between consecutive in-order packets)
  bool jHave = false;
  uint32_t jLastTs = 0;
  uint16_t jNextSeq = 0;
  int64_t jTsExt = 0, jPrevTransit = 0;
  std::vector<int32_t> jSamples; ///< |D| in us, one window
  int64_t dynMinUs = 0; ///< wait the jitter asks for (lower bound of waitUs)
  int64_t rttUs = 20000; ///< NACK -> retransmit round trip (smoothed)
  uint64_t delivered = 0;
  bool disc = false;
  std::unique_ptr<RtpPacket> held; // simulate-reorder
  // simulate-loss: SRTP replay protection rejects a retransmission of a packet we saw (and dropped
  // only after decryption), so the dropped packets are kept and "retransmitted" on NACK
  std::map<uint16_t, RtpPacket> simStash;
  std::vector<std::pair<int64_t, RtpPacket>> simDue;
  int64_t lastMarkerExt = -100;
  int simBurstLeft = 0;

  // time
  bool haveTs = false;
  uint32_t lastTs = 0, firstTs = 0;
  int64_t extTs = 0;
  bool haveSync = false;
  int64_t t0us = 0;
  int64_t firstArrival = 0;
  struct Out
  {
    EsPacket pkt;
    int64_t ext;
    bool hasOff;
    int32_t off;
  };
  std::deque<Out> pending; // waiting for the time sync
  const char* syncSrc = "none";
  bool loggedFirst = false;
  bool loggedRx = false;
  int64_t lastTicks = NOPTS;
  uint32_t lastSeg = 0;
  int64_t lastTl = NOPTS; ///< timeline position of the last unit emitted (server anchors)
  int64_t holdSince = 0; ///< a unit of a not yet announced timeline segment is held back since
  int64_t lastResyncCheck = 0;
  uint64_t lastSrNtp = 0;
  int64_t resyncCand = 0;
  // server anchor (start / audio event): RTP timestamp of timeline 0 and the clock of the track
  bool anchorValid = false;
  uint32_t anchorTs0 = 0;
  int anchorClock = 0;
  int anchorPt = -1; ///< audio: the payload type the anchor is for (-1: any)

  // audio
  int curPt = -1;
  uint32_t audioGen = 0;
  std::vector<uint8_t> abuf; ///< reassembly
  uint32_t abufTs = 0;
  bool abufOk = false;
  int fragTotal = 0, fragGot = 0;
  size_t auSize = 0;
  int aot = 2, sri = 3, achans = 2;
  int audioIndex = -1;
  int cfgChannels = 0;
  std::string mid; ///< audio: SDP mid of the m-line

  // video access unit
  std::vector<uint8_t> au;
  bool auActive = false, auCorrupt = false, auKey = false, auHasSps = false, auClean = false;
  bool auAllI = true, auAnySlice = false;
  char auType = '_';
  uint32_t auTs = 0;
  bool auHasOff = false;
  int32_t auOff = 0;
  bool fuActive = false;
  size_t fuStart = 0;
  int64_t auExt = 0, auArrival = 0;
  int64_t lastPli = 0;
  int64_t keyWaitSince = 0;
  uint32_t sdpSsrc = 0; ///< a=ssrc of the answer (PLI before the first packet), 0 unknown
  bool firstPli = false;
  // MPV: sequence header of the picture being assembled (geometry)
  bool auSeq = false;
  // AV1: the OBU being reassembled over RTP packets
  std::vector<uint8_t> obuFrag;
  bool obuFragActive = false;
  bool auTdWritten = false;
};

// Transport stream demultiplexer of the MP2T track: PAT / PMT, PES packets of the subtitle and teletext PIDs and the
// private sections (AIT) of the others. Fed with the 188 byte packets of the RTP payloads (RFC 2250 section 2).
struct WHEPTransport::DataCtx
{
  enum Kind { None, Sub, Tt, Ait };
  struct Es
  {
    Kind kind = None;
    int cc = -1;
    std::vector<uint8_t> buf;
    bool active = false;
    int64_t rtpTl = 0, arrival = 0;
  };
  int pmtPid = -1;
  int pmtVer = -1;
  std::map<int, Es> es; ///< PIDs the PMT announced (kind) and their assembly state
  std::map<int, int> cc; ///< continuity counter per PID (all PIDs)
  std::vector<uint8_t> pat, pmt; ///< section assembly
  bool patActive = false, pmtActive = false;
  void Reset()
  {
    pmtPid = -1;
    pmtVer = -1;
    es.clear();
    cc.clear();
    pat.clear();
    pmt.clear();
    patActive = pmtActive = false;
  }
  void Gap() ///< packets were lost: partial units are damaged
  {
    for (auto& kv : es)
    {
      kv.second.buf.clear();
      kv.second.active = false;
    }
    pat.clear();
    pmt.clear();
    patActive = pmtActive = false;
    cc.clear();
  }
};

// Outgoing RTCP, sent after m_mutex is released
struct OutBox
{
  std::vector<uint32_t> nackV;
  std::vector<std::pair<void*, std::vector<uint32_t>>> nackA; ///< per audio track
  bool pli = false;
};

int64_t WHEPTransport::NowUs()
{
  return std::chrono::duration_cast<std::chrono::microseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

void WHEPTransport::InitTracks()
{
  std::lock_guard<std::mutex> lk(m_mutex);
  m_video.reset(new Track);
  m_video->type = StreamType::Video;
  m_video->codec = m_sessionVideo;
  m_video->clock = 90000;
  m_video->st = &m_stats.video;
  m_video->waitUs = int64_t(std::max(m_cfg.reorderWaitMs, m_cfg.reorderInitMs)) * 1000;
  m_mpv.reset();
  m_mp2t.reset();
  m_data.reset(new DataCtx);
  m_dataPending.clear();
  m_videoOnMpv = false;
  if (!m_cfg.generic && m_cfg.offerMpeg2)
  {
    m_mpv.reset(new Track);
    m_mpv->type = StreamType::Video;
    m_mpv->codec = Codec::Mpeg2;
    m_mpv->clock = 90000;
    m_mpv->st = &m_stats.mpv;
    m_mpv->waitUs = int64_t(std::max(m_cfg.reorderWaitMs, m_cfg.reorderInitMs)) * 1000;
    m_mpv->mid = "mpv";
  }
  if (!m_cfg.generic && m_cfg.offerMp2t)
  {
    m_mp2t.reset(new Track);
    m_mp2t->type = StreamType::Subtitle; // the data track
    m_mp2t->codec = Codec::Unknown;
    m_mp2t->clock = 90000;
    m_mp2t->st = &m_stats.mp2t;
    m_mp2t->waitUs = int64_t(std::max(m_cfg.reorderWaitMs, m_cfg.reorderInitMs)) * 1000;
    m_mp2t->mid = "mp2t";
  }
  m_audioTrks.clear();
  m_audioTrks.push_back(std::make_shared<Track>());
  m_audio = m_audioTrks[0].get();
  m_audio->type = StreamType::Audio;
  m_audio->codec = Codec::Opus;
  m_audio->clock = 48000;
  m_audio->st = &m_stats.audio;
  m_audio->waitUs = int64_t(std::max(m_cfg.reorderWaitMs, m_cfg.reorderInitMs)) * 1000;
  m_audio->mid = "audio";
  m_stats = Stats();
  m_prevStats = Stats();
  m_haveBase = false;
  m_haveBaseTl = false;
  m_serverAnchors = 0;
  m_waitKey = true;
  m_curEpoch = m_wantEpoch = 0;
  m_epoch = 0;
  m_videoInfo = VideoInfo();
  m_lastDts = NOPTS;
}

WHEPTransport::~WHEPTransport()
{
  Close();
}

void WHEPTransport::Log(int level, const std::string& msg) const
{
  if (m_log)
    m_log(level, msg);
}

// ---------------------------------------------------------------- URL / TLS helpers

namespace
{
struct UrlParts
{
  bool https = false;
  std::string host; ///< without brackets
  int port = 80;
  std::string path = "/"; ///< with the query
};

bool IsIpLiteral(const std::string& h)
{
  unsigned char buf[16];
  return inet_pton(AF_INET, h.c_str(), buf) == 1 || inet_pton(AF_INET6, h.c_str(), buf) == 1;
}

bool ParseUrl(const std::string& u, UrlParts& out)
{
  size_t p;
  if (u.compare(0, 8, "https://") == 0)
  {
    out.https = true;
    p = 8;
  }
  else if (u.compare(0, 7, "http://") == 0)
  {
    out.https = false;
    p = 7;
  }
  else
    return false;
  size_t sl = u.find_first_of("/?#", p);
  std::string hp = u.substr(p, sl == std::string::npos ? std::string::npos : sl - p);
  std::string rest = sl == std::string::npos ? "" : u.substr(sl);
  size_t hash = rest.find('#');
  if (hash != std::string::npos)
    rest.resize(hash);
  if (rest.empty() || rest[0] == '?')
    rest = "/" + rest;
  out.path = rest;
  size_t at = hp.rfind('@'); // user info is not used
  if (at != std::string::npos)
    hp.erase(0, at + 1);
  out.port = out.https ? 443 : 80;
  if (!hp.empty() && hp[0] == '[')
  {
    size_t e = hp.find(']');
    if (e == std::string::npos)
      return false;
    out.host = hp.substr(1, e - 1);
    if (e + 1 < hp.size() && hp[e + 1] == ':')
      out.port = atoi(hp.c_str() + e + 2);
  }
  else
  {
    size_t c = hp.rfind(':');
    if (c != std::string::npos)
    {
      out.host = hp.substr(0, c);
      out.port = atoi(hp.c_str() + c + 1);
    }
    else
      out.host = hp;
  }
  return !out.host.empty() && out.port > 0 && out.port < 65536;
}

std::string HostPort(const UrlParts& u, bool forceDefault)
{
  std::string h = u.host.find(':') != std::string::npos ? "[" + u.host + "]" : u.host;
  if (forceDefault || u.port != (u.https ? 443 : 80))
    h += ":" + std::to_string(u.port);
  return h;
}

std::string UrlString(const UrlParts& u)
{
  return std::string(u.https ? "https://" : "http://") + HostPort(u, false) + u.path;
}

// RFC 3986 5.2 (reference resolution) for the references a Location header carries
std::string ResolveRef(const UrlParts& base, const std::string& ref)
{
  if (ref.compare(0, 7, "http://") == 0 || ref.compare(0, 8, "https://") == 0)
    return ref;
  UrlParts u = base;
  if (ref.compare(0, 2, "//") == 0)
    return std::string(base.https ? "https:" : "http:") + ref;
  if (!ref.empty() && ref[0] == '/')
    u.path = ref;
  else if (!ref.empty() && ref[0] == '?')
  {
    size_t q = u.path.find('?');
    u.path = (q == std::string::npos ? u.path : u.path.substr(0, q)) + ref;
  }
  else
  {
    std::string dir = u.path.substr(0, u.path.find('?'));
    dir = dir.substr(0, dir.rfind('/') + 1);
    u.path = dir + ref;
  }
  // dot segments
  size_t q = u.path.find('?');
  std::string pth = u.path.substr(0, q), query = q == std::string::npos ? "" : u.path.substr(q);
  std::vector<std::string> segs;
  size_t i = 0;
  while (i <= pth.size())
  {
    size_t e = pth.find('/', i);
    std::string s = pth.substr(i, e == std::string::npos ? std::string::npos : e - i);
    if (s == "..")
    {
      if (segs.size() > 1)
        segs.pop_back();
    }
    else if (s != ".")
      segs.push_back(s);
    if (e == std::string::npos)
      break;
    i = e + 1;
  }
  std::string out;
  for (size_t k = 0; k < segs.size(); k++)
    out += (k ? "/" : "") + segs[k];
  if (out.empty() || out[0] != '/')
    out = "/" + out;
  u.path = out + query;
  return UrlString(u);
}

std::vector<uint8_t> Base64Decode(const std::string& in)
{
  std::vector<uint8_t> out;
  uint32_t acc = 0;
  int bits = 0;
  for (char c : in)
  {
    int v;
    if (c >= 'A' && c <= 'Z')
      v = c - 'A';
    else if (c >= 'a' && c <= 'z')
      v = c - 'a' + 26;
    else if (c >= '0' && c <= '9')
      v = c - '0' + 52;
    else if (c == '+' || c == '-')
      v = 62;
    else if (c == '/' || c == '_')
      v = 63;
    else
      continue;
    acc = (acc << 6) | static_cast<uint32_t>(v);
    bits += 6;
    if (bits >= 8)
    {
      bits -= 8;
      out.push_back(static_cast<uint8_t>(acc >> bits));
    }
  }
  return out;
}

// Process wide TLS client contexts: one verifying (system CA store), one not (self-signed LAN servers).
// The CA store: SSL_CERT_FILE / SSL_CERT_DIR (Kodi sets SSL_CERT_FILE to its cacert.pem on Android), else the Linux
// bundles / /etc/ssl/certs. Only the host test tools get here: inside Kodi the generic mode uses Kodi's own HTTP
// client (Config::http), which brings Kodi's CA bundle, proxy and network settings along.
size_t LoadCaFile(X509_STORE* st, const std::string& f)
{
  const size_t before = sk_X509_OBJECT_num(X509_STORE_get0_objects(st));
  X509_STORE_load_file(st, f.c_str());
  ERR_clear_error();
  return sk_X509_OBJECT_num(X509_STORE_get0_objects(st)) - before;
}

size_t LoadCaDir(X509_STORE* st, const std::string& dir)
{
  size_t n = 0;
#ifdef _WIN32
  std::error_code ec;
  for (std::filesystem::directory_iterator it(std::filesystem::u8path(dir), ec), end; !ec && it != end; it.increment(ec))
  {
    if (it->path().filename().string().compare(0, 1, ".") == 0 || !it->is_regular_file(ec))
      continue;
    n += LoadCaFile(st, it->path().u8string());
  }
#else
  DIR* d = opendir(dir.c_str());
  if (!d)
    return 0;
  while (struct dirent* e = readdir(d))
  {
    if (e->d_name[0] == '.')
      continue;
    std::string f = dir + "/" + e->d_name;
    struct stat sb;
    if (stat(f.c_str(), &sb) != 0 || !S_ISREG(sb.st_mode))
      continue;
    n += LoadCaFile(st, f);
  }
  closedir(d);
#endif
  return n;
}

// caFile (verify only): a PEM file with the trusted certificate(s) (self-signed server, private CA) which is then the
// only trust anchor; a server certificate in it is trusted without its issuer (partial chain). Empty: the CA store.
SSL_CTX* TlsContext(bool verify, const std::string& caFile, std::string* caInfo)
{
  static std::mutex m;
  static std::map<std::string, SSL_CTX*> ctxs; // "" (no verification), "v" + caFile
  static std::map<std::string, std::string> infos;
  std::lock_guard<std::mutex> lk(m);
  const std::string key = verify ? "v" + caFile : std::string();
  SSL_CTX*& c = ctxs[key];
  std::string& info = infos[key];
  if (!c)
  {
    c = SSL_CTX_new(TLS_client_method());
    if (!c)
      return nullptr;
    SSL_CTX_set_min_proto_version(c, TLS1_2_VERSION);
    SSL_CTX_set_mode(c, SSL_MODE_ENABLE_PARTIAL_WRITE | SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER);
    if (verify && !caFile.empty())
    {
      X509_STORE* st = SSL_CTX_get_cert_store(c);
      const size_t n = LoadCaFile(st, caFile);
      if (!n)
      {
        SSL_CTX_free(c);
        c = nullptr;
        info = "cannot read a certificate from " + caFile;
        if (caInfo)
          *caInfo = info;
        ctxs.erase(key); // not cached: the file may appear later
        return nullptr;
      }
      X509_STORE_set_flags(st, X509_V_FLAG_PARTIAL_CHAIN);
      info = std::to_string(n) + " trusted certificates from " + caFile;
      SSL_CTX_set_verify(c, SSL_VERIFY_PEER, nullptr);
    }
    else if (verify)
    {
      X509_STORE* st = SSL_CTX_get_cert_store(c);
      size_t n = 0;
      const char* ef = getenv("SSL_CERT_FILE");
      const char* ed = getenv("SSL_CERT_DIR");
      if (ef && *ef)
        n += LoadCaFile(st, ef);
      if (ed && *ed)
        n += LoadCaDir(st, ed);
      if (!n)
      {
        for (const char* f : {"/etc/ssl/certs/ca-certificates.crt", "/etc/pki/tls/certs/ca-bundle.crt", "/etc/ssl/cert.pem"})
          if ((n = LoadCaFile(st, f)) > 0)
          {
            info = f;
            break;
          }
      }
      if (!n)
        for (const char* dd : {"/etc/ssl/certs"}) // host tools; in Kodi the HTTP client of Kodi is used (Config::http)
        {
          size_t k = LoadCaDir(st, dd);
          if (k)
          {
            n += k;
            info += (info.empty() ? "" : ", ") + std::string(dd);
          }
        }
      info = std::to_string(n) + " CA certificates from " + (info.empty() ? "env" : info);
      SSL_CTX_set_verify(c, SSL_VERIFY_PEER, nullptr);
    }
    else
      SSL_CTX_set_verify(c, SSL_VERIFY_NONE, nullptr);
  }
  if (caInfo && verify)
    *caInfo = info;
  return c;
}

// poll() in short slices so that Config::cancel ends the wait quickly; returns like poll (0: timeout or cancelled)
static int PollCancel(struct pollfd* pf, int timeoutMs, const std::function<bool()>& cancel)
{
  if (!cancel)
    return SockPoll(pf, timeoutMs);
  int left = timeoutMs;
  for (;;)
  {
    if (cancel())
      return 0;
    const int slice = left < 50 ? left : 50;
    const int r = SockPoll(pf, slice);
    if (r != 0)
      return r;
    left -= slice;
    if (left <= 0)
      return 0;
  }
}

// condition variable wait in short slices so that Config::cancel ends it quickly
template <class Pred>
static bool WaitSliced(std::condition_variable& cv, std::unique_lock<std::mutex>& lk, int ms,
                       const std::function<bool()>& cancel, Pred pred)
{
  if (!cancel)
    return cv.wait_for(lk, std::chrono::milliseconds(ms), pred);
  const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
  while (!pred())
  {
    if (cancel())
      return false;
    const auto now = std::chrono::steady_clock::now();
    if (now >= until)
      return pred();
    cv.wait_until(lk, std::min(until, now + std::chrono::milliseconds(50)), pred);
  }
  return true;
}

// A connection (plain or TLS) of one HTTP exchange
struct Conn
{
  const std::function<bool()>* cancel = nullptr;
  sock_t fd = kNoSock;
  SSL* ssl = nullptr;
  int timeoutMs = 5000;
  ~Conn()
  {
    if (ssl)
    {
      SSL_set_quiet_shutdown(ssl, 1);
      SSL_free(ssl);
    }
    if (fd != kNoSock)
      SockClose(fd);
  }
  bool Wait(short ev)
  {
    struct pollfd pf = {fd, ev, 0};
    return (cancel ? PollCancel(&pf, timeoutMs, *cancel) : SockPoll(&pf, timeoutMs)) == 1;
  }
  bool WriteAll(const std::string& s)
  {
    size_t off = 0;
    while (off < s.size())
    {
      if (ssl)
      {
        int r = SSL_write(ssl, s.data() + off, static_cast<int>(s.size() - off));
        if (r > 0)
        {
          off += static_cast<size_t>(r);
          continue;
        }
        int e = SSL_get_error(ssl, r);
        if ((e == SSL_ERROR_WANT_WRITE && Wait(POLLOUT)) || (e == SSL_ERROR_WANT_READ && Wait(POLLIN)))
          continue;
        return false;
      }
      if (!Wait(POLLOUT))
        return false;
      ssize_t n = send(fd, s.data() + off, static_cast<int>(s.size() - off), kSendFlags);
      if (n < 0 && !SockWouldBlock())
        return false;
      if (n > 0)
        off += static_cast<size_t>(n);
    }
    return true;
  }
  /// >0 bytes, 0 end of stream, -1 error / timeout
  ssize_t Read(char* b, size_t n)
  {
    for (;;)
    {
      if (ssl)
      {
        int r = SSL_read(ssl, b, static_cast<int>(n));
        if (r > 0)
          return r;
        int e = SSL_get_error(ssl, r);
        if (e == SSL_ERROR_ZERO_RETURN)
          return 0;
        if (e == SSL_ERROR_WANT_READ)
        {
          if (!Wait(POLLIN))
            return -1;
          continue;
        }
        if (e == SSL_ERROR_WANT_WRITE)
        {
          if (!Wait(POLLOUT))
            return -1;
          continue;
        }
        if (e == SSL_ERROR_SYSCALL && r == 0)
          return 0; // peer closed without close_notify (Connection: close servers)
        return -1;
      }
      if (!Wait(POLLIN))
        return -1;
      ssize_t r = recv(fd, b, static_cast<int>(n), 0);
      if (r < 0 && SockWouldBlock())
        continue;
      return r;
    }
  }
};

bool ConnOpen(Conn& c, const UrlParts& u, int timeoutMs, bool verify, const std::string& caFile, std::string& error,
              const std::function<bool()>* cancel = nullptr)
{
  SockInit();
  c.timeoutMs = timeoutMs;
  c.cancel = cancel;
  struct addrinfo hints = {}, *res = nullptr;
  hints.ai_socktype = SOCK_STREAM;
  char ps[16];
  snprintf(ps, sizeof(ps), "%d", u.port);
  if (getaddrinfo(u.host.c_str(), ps, &hints, &res) != 0 || !res)
  {
    error = "cannot resolve " + u.host;
    return false;
  }
  for (struct addrinfo* ai = res; ai; ai = ai->ai_next)
  {
    sock_t fd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
    if (fd == kNoSock)
      continue;
    SockNonBlock(fd);
    int r = connect(fd, ai->ai_addr, static_cast<int>(ai->ai_addrlen));
    if (r != 0 && SockInProgress())
    {
      struct pollfd pf = {fd, POLLOUT, 0};
      if ((cancel ? PollCancel(&pf, timeoutMs, *cancel) : SockPoll(&pf, timeoutMs)) == 1)
      {
        int err = 0;
        socklen_t el = sizeof(err);
        getsockopt(fd, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&err), &el);
        r = err ? -1 : 0;
      }
      else
        r = -1;
    }
    if (r == 0)
    {
      c.fd = fd;
      break;
    }
    SockClose(fd);
  }
  freeaddrinfo(res);
  if (c.fd == kNoSock)
  {
    error = "cannot connect to " + u.host + ":" + std::to_string(u.port);
    return false;
  }
  int one = 1;
  setsockopt(c.fd, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&one), sizeof(one));
  if (!u.https)
    return true;

  std::string caInfo;
  SSL_CTX* ctx = TlsContext(verify, caFile, &caInfo);
  if (!ctx || !(c.ssl = SSL_new(ctx)))
  {
    error = ctx || caInfo.empty() ? "TLS initialisation failed" : caInfo;
    return false;
  }
  SSL_set_fd(c.ssl, static_cast<int>(c.fd));
  const bool ip = IsIpLiteral(u.host);
  if (!ip)
    SSL_set_tlsext_host_name(c.ssl, u.host.c_str());
  if (verify)
  {
    if (ip)
      X509_VERIFY_PARAM_set1_ip_asc(SSL_get0_param(c.ssl), u.host.c_str());
    else
      SSL_set1_host(c.ssl, u.host.c_str());
  }
  const auto t0 = std::chrono::steady_clock::now();
  for (;;)
  {
    int r = SSL_connect(c.ssl);
    if (r == 1)
      break;
    int e = SSL_get_error(c.ssl, r);
    const bool timeout = std::chrono::steady_clock::now() - t0 > std::chrono::milliseconds(timeoutMs * 2);
    if (!timeout && ((e == SSL_ERROR_WANT_READ && c.Wait(POLLIN)) || (e == SSL_ERROR_WANT_WRITE && c.Wait(POLLOUT))))
      continue;
    long vr = SSL_get_verify_result(c.ssl);
    error = "TLS handshake with " + u.host + " failed";
    if (vr != X509_V_OK)
      error += std::string(": certificate not trusted (") + X509_verify_cert_error_string(vr) +
               "), set inputstream.whep.ca_file (or tls_verify=false) for self-signed servers";
    ERR_clear_error();
    return false;
  }
  return true;
}
} // namespace

// ---------------------------------------------------------------- HTTP

WHEPTransport::WHEPTransport(const Config& cfg) : m_cfg(cfg), m_rng(cfg.simulateSeed)
{
  m_cancelFn = [this]()
  {
    const int64_t dl = m_deleteDeadlineUs.load();
    return m_abortHttp.load() || (dl != 0 && NowUs() > dl) || (m_cfg.cancel && m_cfg.cancel());
  };
  InitTracks();
  // generic: the endpoint URL; tvheadend: http[s]://host[:port][/webroot]
  UrlParts u;
  std::string src = cfg.generic ? cfg.url : cfg.baseUrl;
  if (src.find("://") == std::string::npos)
    src = "http://" + src;
  if (ParseUrl(src, u))
  {
    m_https = u.https;
    m_host = u.host;
    m_port = u.port;
    m_webroot = cfg.generic ? "" : u.path;
    while (!m_webroot.empty() && m_webroot.back() == '/')
      m_webroot.pop_back();
    if (m_webroot == "/")
      m_webroot.clear();
    m_lastUrl = UrlString(u);
  }
}

std::string WHEPTransport::ResolveUrl(const std::string& ref) const
{
  UrlParts base;
  if (!ParseUrl(m_lastUrl, base))
  {
    base.https = m_https;
    base.host = m_host;
    base.port = m_port;
  }
  return ResolveRef(base, ref);
}

// One HTTP exchange (with Digest/Basic challenge handling and 307/308 redirects). path: a path of the configured
// server, or an absolute http(s) URL. The Bearer token (and the other credentials) only go to the origin they were
// meant for.
bool WHEPTransport::HttpExchange(const std::string& method, const std::string& path,
                                 const std::string& contentType, const std::string& body, int& status,
                                 std::string& respBody, std::map<std::string, std::string>& respHeaders,
                                 std::string& error, const std::string& extraHeaders)
{
  const int64_t dl = m_deleteDeadlineUs.load();
  if (dl != 0 && NowUs() > dl)
  {
    error = "timeout"; // the session DELETE of Close() is out of time
    return false;
  }
  UrlParts u;
  if (!ParseUrl(path, u))
  {
    u.https = m_https;
    u.host = m_host;
    u.port = m_port;
    u.path = path.empty() ? "/" : path;
  }
  // Credentials only ever go to the origin (scheme, host, port) of the configured endpoint, never to the host a
  // server-supplied Location / redirect names (RFC 9110 practice)
  const std::string endpointOrigin = std::string(m_https ? "https://" : "http://") + m_host + ":" + std::to_string(m_port);
  auto originOf = [](const UrlParts& x) { return std::string(x.https ? "https://" : "http://") + x.host + ":" + std::to_string(x.port); };
  // The embedding application's HTTP client (redirects, CA store, proxy are its business): generic servers, and the
  // https:// signalling of tvheadend (plain http:// keeps the built-in client: Digest, tickets, no VFS round trip)
  if (m_cfg.http && (m_cfg.generic || u.https) && !(u.https && m_cfg.tlsVerify && !m_cfg.caFile.empty()))
  {
    // The redirects are followed here (307 / 308: same method and body; 301 / 302 / 303 for GET / HEAD / OPTIONS), not by the
    // HTTP client, so that credentials never go to another origin or to http:// after an https:// request
    for (int hop = 0;; hop++)
    {
      const bool same = originOf(u) == endpointOrigin;
      HttpRequest rq;
      rq.method = method;
      rq.url = UrlString(u);
      rq.followRedirects = false;
      if (!m_cfg.generic && !m_cfg.user.empty() && m_cfg.bearer.empty() && same)
      {
        // tvheadend without a ticket: HTTP Digest / Basic credentials in the URL (user:pass@host), the HTTP stack answers the challenge
        auto enc = [](const std::string& in)
        {
          std::string o;
          for (unsigned char ch : in)
          {
            if (isalnum(ch) || ch == '-' || ch == '_' || ch == '.' || ch == '~')
              o += static_cast<char>(ch);
            else
            {
              char b[4];
              snprintf(b, sizeof(b), "%%%02X", ch);
              o += b;
            }
          }
          return o;
        };
        const size_t se = rq.url.find("://");
        if (se != std::string::npos && rq.url.find('@') == std::string::npos)
          rq.url.insert(se + 3, enc(m_cfg.user) + ":" + enc(m_cfg.pass) + "@");
      }
      rq.contentType = contentType;
      rq.body = body;
      rq.timeoutMs = m_cfg.httpTimeoutMs;
      rq.verifyTls = m_cfg.tlsVerify;
      if (same && !m_cfg.bearer.empty())
        rq.headers.emplace_back("Authorization", "Bearer " + m_cfg.bearer);
      else if (same && !m_cfg.user.empty() && m_cfg.generic)
        rq.headers.emplace_back("Authorization", "Basic " + Base64(m_cfg.user + ":" + m_cfg.pass));
      for (const auto& h : m_cfg.headers)
        if (same && !(Lower(h.first) == "authorization" && !rq.headers.empty())) // none to another origin
          rq.headers.push_back(h);
      size_t ep = 0;
      while (ep < extraHeaders.size())
      {
        size_t e = extraHeaders.find("\r\n", ep);
        std::string line = extraHeaders.substr(ep, e == std::string::npos ? std::string::npos : e - ep);
        size_t c = line.find(':');
        if (c != std::string::npos)
          rq.headers.emplace_back(line.substr(0, c), line.substr(c + 1 + (line.size() > c + 1 && line[c + 1] == ' ' ? 1 : 0)));
        if (e == std::string::npos)
          break;
        ep = e + 2;
      }
      HttpResponse rs;
      if (!m_cfg.http(rq, rs, error))
        return false;
      status = rs.status;
      respBody = rs.body;
      respHeaders = rs.headers;
      m_lastUrl = UrlString(u);
      const bool idem = method == "GET" || method == "HEAD" || method == "OPTIONS";
      const bool redir = status == 307 || status == 308 || (idem && (status == 301 || status == 302 || status == 303));
      if (redir && respHeaders.count("location") && hop < 5)
      {
        UrlParts nu;
        if (!ParseUrl(ResolveRef(u, respHeaders["location"]), nu))
        {
          error = "bad redirect target";
          return false;
        }
        Log(LOG_INFO, "HTTP " + std::to_string(status) + " redirect to " + (nu.host == u.host ? nu.path.substr(0, nu.path.find('?')) : nu.host));
        u = nu;
        continue;
      }
      return true;
    }
  }
  int attempt = 0, hops = 0;
  for (;;)
  {
    const bool sameOrigin = originOf(u) == endpointOrigin;
    // authorization header
    std::string auth;
    if (sameOrigin && !m_cfg.bearer.empty())
      auth = "Authorization: Bearer " + m_cfg.bearer + "\r\n";
    else if (sameOrigin && !m_cfg.user.empty() && !m_authScheme.empty())
    {
      if (m_authScheme == "basic")
        auth = "Authorization: Basic " + Base64(m_cfg.user + ":" + m_cfg.pass) + "\r\n";
      else
      {
        char nc[16];
        snprintf(nc, sizeof(nc), "%08x", ++m_authNc);
        char cn[24];
        snprintf(cn, sizeof(cn), "%08x%08x", static_cast<unsigned>(m_rng()), static_cast<unsigned>(m_rng()));
        const std::string& uri = u.path; // includes the query string
        std::string resp = DigestResponse(m_cfg.user, m_cfg.pass, m_authRealm, m_authNonce, method, uri,
                                          m_authQop, nc, cn);
        auth = "Authorization: Digest username=\"" + m_cfg.user + "\", realm=\"" + m_authRealm +
               "\", nonce=\"" + m_authNonce + "\", uri=\"" + uri + "\", response=\"" + resp + "\"";
        if (!m_authQop.empty())
          auth += ", qop=" + m_authQop + ", nc=" + nc + ", cnonce=\"" + cn + "\"";
        if (!m_authOpaque.empty())
          auth += ", opaque=\"" + m_authOpaque + "\"";
        auth += "\r\n";
      }
    }
    std::string extra;
    if (sameOrigin)
      for (const auto& h : m_cfg.headers)
        if (!(h.first.size() == 13 && Lower(h.first) == "authorization" && !m_cfg.bearer.empty()))
          extra += h.first + ": " + h.second + "\r\n";
    std::string req = method + " " + u.path + " HTTP/1.1\r\nHost: " + HostPort(u, !m_cfg.generic) +
                      "\r\nUser-Agent: " + (m_cfg.generic ? "inputstream.whep" : "pvr.hts-whep") +
                      "\r\nConnection: close\r\nAccept: " + (m_cfg.generic ? "application/sdp, */*" : "application/sdp") +
                      "\r\n" + auth + extra + extraHeaders;
    if (!contentType.empty())
      req += "Content-Type: " + contentType + "\r\n";
    req += "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body;

    Conn c;
    if (!ConnOpen(c, u, m_cfg.httpTimeoutMs, m_cfg.tlsVerify, m_cfg.caFile, error, &m_cancelFn))
      return false;
    bool ok = c.WriteAll(req);
    // receive
    std::string raw;
    size_t hdrEnd = std::string::npos;
    size_t contentLen = std::string::npos;
    bool chunked = false;
    while (ok)
    {
      if (hdrEnd != std::string::npos && !chunked && contentLen != std::string::npos &&
          raw.size() >= hdrEnd + contentLen)
        break;
      if (hdrEnd != std::string::npos && chunked && raw.size() >= 5 && raw.compare(raw.size() - 5, 5, "0\r\n\r\n") == 0)
        break;
      char tmp[4096];
      ssize_t n = c.Read(tmp, sizeof(tmp));
      if (n < 0)
      {
        ok = false;
        break;
      }
      if (n == 0)
        break;
      raw.append(tmp, static_cast<size_t>(n));
      if (hdrEnd == std::string::npos)
      {
        size_t e = raw.find("\r\n\r\n");
        if (e != std::string::npos)
        {
          hdrEnd = e + 4;
          std::string h = Lower(raw.substr(0, e));
          size_t cl = h.find("\r\ncontent-length:");
          if (cl != std::string::npos)
            contentLen = static_cast<size_t>(atol(h.c_str() + cl + 17));
          chunked = h.find("transfer-encoding: chunked") != std::string::npos;
          if (method == "HEAD" || h.compare(0, 12, "http/1.1 204") == 0 || h.compare(0, 12, "http/1.1 304") == 0)
            contentLen = 0;
        }
      }
    }
    if (!ok || hdrEnd == std::string::npos)
    {
      error = "HTTP request failed (timeout or connection closed)";
      return false;
    }

    // parse
    status = atoi(raw.c_str() + (raw.find(' ') == std::string::npos ? 0 : raw.find(' ') + 1));
    respHeaders.clear();
    std::string wwwAuth;
    {
      size_t p = raw.find("\r\n");
      while (p != std::string::npos && p < hdrEnd - 2)
      {
        size_t e = raw.find("\r\n", p + 2);
        std::string line = raw.substr(p + 2, e - p - 2);
        size_t cpos = line.find(':');
        if (cpos != std::string::npos)
        {
          std::string k = Lower(line.substr(0, cpos));
          std::string v = line.substr(cpos + 1);
          while (!v.empty() && (v[0] == ' ' || v[0] == '\t'))
            v.erase(0, 1);
          if (k == "www-authenticate")
            wwwAuth += (wwwAuth.empty() ? "" : "\n") + v;
          else if (respHeaders.count(k))
            respHeaders[k] += ", " + v; // RFC 9110 5.3
          else
            respHeaders[k] = v;
        }
        p = e;
      }
    }
    respBody = raw.substr(hdrEnd);
    if (chunked)
    {
      std::string dec;
      size_t p = 0;
      while (p < respBody.size())
      {
        size_t e = respBody.find("\r\n", p);
        if (e == std::string::npos)
          break;
        size_t len = strtoul(respBody.c_str() + p, nullptr, 16);
        if (len == 0)
          break;
        dec.append(respBody, e + 2, len);
        p = e + 2 + len + 2;
      }
      respBody = dec;
    }
    else if (contentLen != std::string::npos && respBody.size() > contentLen)
      respBody.resize(contentLen);
    m_lastUrl = UrlString(u);

    if ((status == 307 || status == 308) && respHeaders.count("location") && hops < 5)
    {
      // RFC 9110 15.4.8: the same method and body again at the new location
      const std::string next = ResolveRef(u, respHeaders["location"]);
      UrlParts nu;
      if (!ParseUrl(next, nu))
      {
        error = "bad redirect target";
        return false;
      }
      Log(LOG_INFO, "HTTP " + std::to_string(status) + " redirect to " + (nu.host == u.host ? nu.path : next));
      u = nu;
      hops++;
      continue;
    }
    if (status == 401 && attempt == 0 && sameOrigin && m_cfg.bearer.empty() && !m_noChallenge && !m_cfg.user.empty() && !wwwAuth.empty())
    {
      // pick Digest if offered, else Basic
      std::string digest, basic;
      size_t p = 0;
      while (p < wwwAuth.size())
      {
        size_t e = wwwAuth.find('\n', p);
        std::string l = wwwAuth.substr(p, e == std::string::npos ? std::string::npos : e - p);
        if (Lower(l.substr(0, 6)) == "digest")
          digest = l.substr(6);
        else if (Lower(l.substr(0, 5)) == "basic")
          basic = l.substr(5);
        if (e == std::string::npos)
          break;
        p = e + 1;
      }
      if (!digest.empty())
      {
        auto pr = ParseAuthParams(digest);
        m_authScheme = "digest";
        m_authRealm = pr["realm"];
        m_authNonce = pr["nonce"];
        m_authOpaque = pr["opaque"];
        std::string qop = pr["qop"];
        m_authQop = qop.find("auth") != std::string::npos ? "auth" : "";
        m_authNc = 0;
        attempt++;
        continue;
      }
      if (!basic.empty())
      {
        m_authScheme = "basic";
        attempt++;
        continue;
      }
    }
    return true;
  }
}

// ---------------------------------------------------------------- ticket authorization

std::string WHEPTransport::CurrentTicket(bool refresh)
{
  if (m_ticketOff)
    return "";
  if (!m_cfg.ticketProvider)
    return m_cfg.ticket;
  if (m_closing)
    return m_ticket; // the cached ticket only: the provider may block (Close() must not hang)
  int64_t now = NowUs();
  if (!refresh && !m_ticket.empty() && now - m_ticketAt < int64_t(m_cfg.ticketMaxAgeS) * 1000000)
    return m_ticket;
  m_ticket = m_cfg.ticketProvider();
  m_ticketAt = now;
  if (m_ticket.empty())
  {
    Log(LOG_INFO, "no WHEP ticket from the server, using HTTP authentication");
    m_ticketOff = true;
  }
  return m_ticket;
}

// Ticket first (?ticket=), the Digest/Basic credentials as the fallback (older server, ticket
// rejected or expired and not renewable).
bool WHEPTransport::AuthExchange(const std::string& method, const std::string& path,
                                 const std::string& contentType, const std::string& body, int& status,
                                 std::string& respBody, std::map<std::string, std::string>& respHeaders,
                                 std::string& error, const std::string& extraHeaders)
{
  m_usedTicket = false;
  for (int pass = 0; pass < 2; pass++)
  {
    if (pass == 1 && m_closing)
      break; // no ticket round trip while closing
    std::string t = CurrentTicket(pass == 1);
    if (t.empty())
      break;
    std::string p = path + (path.find('?') == std::string::npos ? "?" : "&") + "ticket=" + t;
    m_noChallenge = true;
    bool ok = HttpExchange(method, p, contentType, body, status, respBody, respHeaders, error, extraHeaders);
    m_noChallenge = false;
    if (!ok)
      return false;
    if (status != 401)
    {
      m_usedTicket = true;
      return true;
    }
    Log(LOG_INFO, pass == 0 && m_cfg.ticketProvider ? "WHEP ticket rejected, asking for a new one"
                                                    : "WHEP ticket rejected, falling back to HTTP authentication");
    if (!m_cfg.ticketProvider)
      break;
  }
  m_ticketOff = true;
  return HttpExchange(method, path, contentType, body, status, respBody, respHeaders, error, extraHeaders);
}

void WHEPTransport::SendNoWait(const std::string& type, const std::string& fields)
{
  int64_t id;
  {
    std::lock_guard<std::mutex> lk(m_ctlMutex);
    id = m_nextId++;
  }
  std::string msg = "{\"id\":" + std::to_string(id) + ",\"type\":" + JsonEscape(type);
  if (!fields.empty())
    msg += "," + fields;
  msg += "}";
  auto dc = Dc();
  if (!dc || !dc->isOpen())
    return;
  Log(LOG_DBG, "ctl tx: " + msg);
  try
  {
    dc->send(msg);
  }
  catch (const std::exception& e)
  {
    Log(LOG_DBG, std::string("ctl send: ") + e.what());
  }
}

// ---------------------------------------------------------------- session

namespace
{
std::once_flag g_logInit;
std::mutex g_logMutex;
WHEPTransport::LogCb* g_logCb = nullptr;
} // namespace

// receive handler (reorder / NACK / RTP callback) of a track
void WHEPTransport::SetupTrack(Track& t, std::shared_ptr<rtc::Track> rt)
{
  t.track = rt;
  t.rr = std::make_shared<NackSession>();
  t.track->setMediaHandler(t.rr);
  Track* tp = &t;
  t.track->onMessage([this, tp](rtc::binary msg) { OnRtp(*tp, reinterpret_cast<const uint8_t*>(msg.data()), msg.size()); },
                     nullptr);
}

// an ICE server spec for the log: scheme and host only, never the TURN credentials
static std::string MaskIceSpec(const std::string& spec)
{
  size_t sc = spec.find(':');
  std::string scheme = sc == std::string::npos ? "?" : spec.substr(0, sc);
  size_t at = spec.rfind('@');
  std::string rest = spec.substr(at == std::string::npos ? (sc == std::string::npos ? 0 : sc + 1) : at + 1);
  size_t q = rest.find('?');
  if (q != std::string::npos)
    rest.resize(q);
  return scheme + ":" + rest + (at != std::string::npos ? " (credentials hidden)" : "");
}

// "stun:host[:port]", "turn[s]:[user:pass@]host[:port][?transport=udp|tcp]" (RFC 7064 / 7065 URIs, as in the Link
// headers of RFC 9725 4.6 and the inputstream.whep.ice_servers property); credentials may be percent-encoded
static bool MakeIceServer(const std::string& spec, const std::string& userArg, const std::string& passArg,
                          rtc::IceServer& out)
{
  auto dec = [](const std::string& in)
  {
    std::string o;
    for (size_t i = 0; i < in.size(); i++)
      if (in[i] == '%' && i + 2 < in.size() + 0 && isxdigit(static_cast<unsigned char>(in[i + 1])) &&
          isxdigit(static_cast<unsigned char>(in[i + 2])))
      {
        o += static_cast<char>(strtol(in.substr(i + 1, 2).c_str(), nullptr, 16));
        i += 2;
      }
      else
        o += in[i];
    return o;
  };
  std::string s = spec;
  size_t c = s.find(':');
  if (c == std::string::npos)
    return false;
  const std::string scheme = Lower(s.substr(0, c));
  if (scheme != "stun" && scheme != "stuns" && scheme != "turn" && scheme != "turns")
    return false;
  s.erase(0, c + 1);
  if (s.compare(0, 2, "//") == 0)
    s.erase(0, 2);
  std::string query;
  size_t q = s.find('?');
  if (q != std::string::npos)
  {
    query = Lower(s.substr(q + 1));
    s.resize(q);
  }
  std::string user = userArg, pass = passArg;
  size_t at = s.rfind('@');
  if (at != std::string::npos)
  {
    std::string ui = s.substr(0, at);
    s.erase(0, at + 1);
    size_t cc = ui.find(':');
    user = dec(ui.substr(0, cc));
    pass = cc == std::string::npos ? "" : dec(ui.substr(cc + 1));
  }
  std::string host = s;
  int port = (scheme == "stuns" || scheme == "turns") ? 5349 : 3478;
  if (!s.empty() && s[0] == '[')
  {
    size_t e = s.find(']');
    if (e == std::string::npos)
      return false;
    host = s.substr(1, e - 1);
    if (e + 1 < s.size() && s[e + 1] == ':')
      port = atoi(s.c_str() + e + 2);
  }
  else if (s.find(':') != std::string::npos)
  {
    host = s.substr(0, s.find(':'));
    port = atoi(s.c_str() + s.find(':') + 1);
  }
  if (host.empty() || port <= 0 || port > 65535)
    return false;
  if (scheme == "stun" || scheme == "stuns")
    out = rtc::IceServer(host, static_cast<uint16_t>(port));
  else
  {
    rtc::IceServer::RelayType rt = scheme == "turns"                         ? rtc::IceServer::RelayType::TurnTls
                                   : query.find("transport=tcp") != std::string::npos ? rtc::IceServer::RelayType::TurnTcp
                                                                                  : rtc::IceServer::RelayType::TurnUdp;
    out = rtc::IceServer(host, static_cast<uint16_t>(port), user, pass, rt);
  }
  return true;
}

// RFC 9725 4.6: Link: <stun:host>; rel="ice-server"
//               Link: <turn:host?transport=udp>; rel="ice-server"; username="u"; credential="p"; credential-type="password"
// (several link-values may share one header, separated by commas outside <> and quotes)
void WHEPTransport::ParseLinks(const std::string& hdr)
{
  size_t i = 0;
  while (i < hdr.size())
  {
    size_t lt = hdr.find('<', i);
    if (lt == std::string::npos)
      break;
    size_t gt = hdr.find('>', lt);
    if (gt == std::string::npos)
      break;
    std::string target = hdr.substr(lt + 1, gt - lt - 1);
    // parameters up to the next comma outside quotes
    size_t e = gt + 1;
    bool inq = false;
    while (e < hdr.size() && (inq || hdr[e] != ','))
    {
      if (hdr[e] == '"')
        inq = !inq;
      e++;
    }
    const std::string params = hdr.substr(gt + 1, e - gt - 1);
    i = e + 1;
    std::map<std::string, std::string> pm;
    size_t p = 0;
    while (p < params.size())
    {
      size_t sc = params.find(';', p);
      if (sc == std::string::npos)
        break;
      size_t nx = sc + 1;
      bool q2 = false;
      size_t end = nx;
      while (end < params.size() && (q2 || params[end] != ';'))
      {
        if (params[end] == '"')
          q2 = !q2;
        end++;
      }
      std::string kv = params.substr(nx, end - nx);
      p = end;
      size_t eq = kv.find('=');
      std::string k = Lower(kv.substr(0, eq)), v = eq == std::string::npos ? "" : kv.substr(eq + 1);
      while (!k.empty() && k[0] == ' ')
        k.erase(0, 1);
      while (!k.empty() && k.back() == ' ')
        k.pop_back();
      while (!v.empty() && v[0] == ' ')
        v.erase(0, 1);
      while (!v.empty() && v.back() == ' ')
        v.pop_back();
      if (v.size() >= 2 && v[0] == '"' && v.back() == '"')
        v = v.substr(1, v.size() - 2);
      pm[k] = v;
    }
    if (Lower(pm["rel"]).find("ice-server") == std::string::npos)
      continue;
    // an ice-server link carries its credentials in parameters, not in the URI: keep them with the URI in one spec
    std::string spec = target;
    if (!pm["username"].empty())
    {
      size_t c = spec.find(':');
      if (c != std::string::npos && spec.find('@') == std::string::npos)
      {
        auto enc = [](const std::string& in)
        {
          std::string o;
          char b[4];
          for (unsigned char ch : in)
          {
            if (isalnum(ch) || ch == '-' || ch == '_' || ch == '.' || ch == '~')
              o += static_cast<char>(ch);
            else
            {
              snprintf(b, sizeof(b), "%%%02X", ch);
              o += b;
            }
          }
          return o;
        };
        spec = spec.substr(0, c + 1) + enc(pm["username"]) + ":" + enc(pm["credential"]) + "@" + spec.substr(c + 1);
      }
    }
    if (std::find(m_linkIce.begin(), m_linkIce.end(), spec) == m_linkIce.end())
      m_linkIce.push_back(spec);
  }
}

// OPTIONS on the endpoint (RFC 9725 4.6, 4.4): ICE servers (Link) and trickle support (Accept-Patch). Failures are
// not an error: many servers do not implement it.
void WHEPTransport::Preflight()
{
  int status = 0;
  std::string body, err;
  std::map<std::string, std::string> hdr;
  const int saved = m_cfg.httpTimeoutMs;
  m_cfg.httpTimeoutMs = std::min(saved, 2500);
  const int64_t t0 = NowUs();
  bool ok = HttpExchange("OPTIONS", m_cfg.url, "", "", status, body, hdr, err);
  m_cfg.httpTimeoutMs = saved;
  if (!ok)
  {
    Log(LOG_INFO, "WHEP OPTIONS: " + err + " (continuing)");
    return;
  }
  if (status >= 200 && status < 300)
  {
    if (hdr.count("link"))
      ParseLinks(hdr["link"]);
    std::string ap = Lower(hdr.count("accept-patch") ? hdr["accept-patch"] : "");
    m_serverTrickle = ap.find("application/trickle-ice-sdpfrag") != std::string::npos;
  }
  Log(LOG_INFO, "WHEP OPTIONS -> " + std::to_string(status) + " in " + std::to_string((NowUs() - t0) / 1000) +
                    " ms, " + std::to_string(m_linkIce.size()) + " ICE server(s), trickle " +
                    (m_serverTrickle ? "supported" : "not announced"));
}

std::string WHEPTransport::BuildOffer(bool& ok, std::string& error)
{
  rtc::Configuration config;
  config.disableAutoNegotiation = true;
  const bool generic = m_cfg.generic;
  bool trickle = false;
  if (generic)
  {
    const auto& ice = !m_cfg.iceServers.empty() ? m_cfg.iceServers : m_linkIce;
    m_iceUsed = ice.size();
    for (const auto& spec : ice)
    {
      rtc::IceServer is("stun.invalid", uint16_t(3478));
      if (MakeIceServer(spec, "", "", is))
        config.iceServers.push_back(is);
      else
        Log(LOG_WARN, "ignoring unusable ICE server '" + MaskIceSpec(spec) + "'");
    }
    trickle = m_cfg.trickle == 1 || (m_cfg.trickle == -1 && m_serverTrickle);
    if (!config.iceServers.empty())
      Log(LOG_INFO, std::to_string(config.iceServers.size()) + " ICE server(s) configured");
  }
  m_trickleOn = trickle;
  {
    std::lock_guard<std::mutex> lk(m_trickleMutex);
    m_candQueue.clear();
    m_candDone = false;
    m_candPostDone = false;
    m_stopTrickle = false;
  }
  auto pc = std::make_shared<rtc::PeerConnection>(config);
  {
    std::lock_guard<std::mutex> plk(m_ptrMutex);
    m_pc = pc;
  }

  pc->onStateChange(
      [this](rtc::PeerConnection::State s)
      {
        Log(LOG_DBG, "pc state " + std::to_string(static_cast<int>(s)));
        if (s == rtc::PeerConnection::State::Connected && !m_connected)
        {
          m_tConnected = NowUs();
          m_connected = true;
        }
        if (s == rtc::PeerConnection::State::Failed || s == rtc::PeerConnection::State::Closed)
        {
          if (!m_connected)
            m_failedEarly = true;
          else if (!m_closing && m_open)
          {
            m_open = false;
            if (m_onStop)
              m_onStop("connection lost");
          }
        }
        {
          std::lock_guard<std::mutex> lk(m_ctlMutex); // a waiter between its predicate check and its wait gets the wakeup
        }
        m_ctlCv.notify_all();
      });
  pc->onGatheringStateChange(
      [this](rtc::PeerConnection::GatheringState s)
      {
        if (s == rtc::PeerConnection::GatheringState::Complete)
        {
          m_gatherDone = true;
          {
            std::lock_guard<std::mutex> lk(m_trickleMutex);
            m_candDone = true;
          }
          m_trickleCv.notify_all();
          {
            std::lock_guard<std::mutex> lk(m_ctlMutex);
          }
          m_ctlCv.notify_all();
        }
      });
  if (trickle)
    pc->onLocalCandidate(
        [this](rtc::Candidate c)
        {
          {
            std::lock_guard<std::mutex> lk(m_trickleMutex);
            m_candQueue.push_back(c.candidate());
            if (m_candMid.empty())
              m_candMid = c.mid();
          }
          m_trickleCv.notify_all();
        });

  rtc::Description::Video video("video", rtc::Description::Direction::RecvOnly);
  rtc::Description::Audio audio("audio", rtc::Description::Direction::RecvOnly);
  if (!generic)
  {
    // control channel first: the application m-line
    auto dc = pc->createDataChannel("tvh-control");
    {
      std::lock_guard<std::mutex> plk(m_ptrMutex);
      m_dc = dc;
    }
    dc->onOpen(
        [this]()
        {
          m_tControl = NowUs();
          {
            std::lock_guard<std::mutex> lk(m_ctlMutex);
            m_dcOpen = true;
          }
          m_ctlCv.notify_all();
        });
    dc->onMessage([](rtc::binary) {}, [this](std::string s) { OnControl(s); });
    dc->onClosed(
        [this]()
        {
          // the control channel is gone (server restart / SCTP abort): the session is dead, the demuxer reconnects
          if (m_dcOpen && !m_closing && m_open.exchange(false))
          {
            Log(LOG_INFO, "control channel closed");
            if (m_onStop)
              m_onStop("connection lost");
          }
        });

    video.addH264Codec(96);
    if (m_cfg.offerH265)
      video.addH265Codec(98);
    video.addExtMap(rtc::Description::Entry::ExtMap(4, "urn:tvheadend:rtp-hdrext:pts-offset"));
    if (m_cfg.audioPassthrough)
    {
      // native formats first (the server passes the source codec through if it is offered), Opus last
      audio.addRtpMap(rtc::Description::Media::RtpMap("14 MPA/90000"));
      audio.addRtpMap(rtc::Description::Media::RtpMap("100 ac3/48000"));
      audio.addRtpMap(rtc::Description::Media::RtpMap("101 eac3/48000"));
      audio.addRtpMap(rtc::Description::Media::RtpMap("102 mpeg4-generic/48000/2"));
      audio.addRtpMap(rtc::Description::Media::RtpMap("103 MP4A-LATM/48000/2"));
    }
    audio.addOpusCodec(111);
  }
  else
  {
    // what Kodi (Android / Linux) decodes; the server picks. Every video codec carries nack / nack pli / goog-remb.
    std::vector<std::string> order = m_cfg.videoCodecs;
    if (order.empty())
      order = {"h264", "h265", "vp8", "vp9", "av1"};
    int pt = 96;
    for (const auto& name : order)
    {
      if (name == "h264")
      {
        // the profiles WebRTC servers distinguish (constrained baseline, main, high; packetization-mode 1, then 0)
        for (const char* prof : {"level-asymmetry-allowed=1;packetization-mode=1;profile-level-id=42e01f",
                                 "level-asymmetry-allowed=1;packetization-mode=1;profile-level-id=4d001f",
                                 "level-asymmetry-allowed=1;packetization-mode=1;profile-level-id=640c1f",
                                 "level-asymmetry-allowed=1;packetization-mode=0;profile-level-id=42e01f"})
          video.addH264Codec(pt++, prof);
      }
      else if (name == "h265" || name == "hevc")
        video.addH265Codec(pt++);
      else if (name == "vp8")
        video.addVP8Codec(pt++);
      else if (name == "vp9")
        video.addVP9Codec(pt++, "profile-id=0");
      else if (name == "av1")
        video.addAV1Codec(pt++);
    }
    audio.addOpusCodec(111);
    audio.addRtpMap(rtc::Description::Media::RtpMap("0 PCMU/8000"));
    audio.addRtpMap(rtc::Description::Media::RtpMap("8 PCMA/8000"));
    audio.addRtpMap(rtc::Description::Media::RtpMap("9 G722/8000"));
  }

  if (m_cfg.bandwidthAdaptation)
  {
    // transport-wide congestion control: the server numbers its packets and we report their arrival times
    // (RTCP transport-cc feedback); the sending side learns the bandwidth of the path from that
    video.addExtMap(rtc::Description::Entry::ExtMap(3, WHEP_TWCC_URI));
    for (int pt : video.payloadTypes())
    {
      auto* rm = video.rtpMap(pt);
      if (rm && Lower(rm->format) != "rtx")
        rm->addFeedback("transport-cc");
    }
  }
  else
  {
    // opt-out of bandwidth adaptation: no transport-cc extension / feedback and no REMB offered (NACK / PLI stay)
    for (int pt : video.payloadTypes())
      if (auto* rm = video.rtpMap(pt))
      {
        rm->removeFeedback("goog-remb");
        rm->removeFeedback("transport-cc");
      }
    video.removeFeedback("goog-remb");
    video.removeFeedback("transport-cc");
  }
  SetupTrack(*m_video, pc->addTrack(video));
  SetupTrack(*m_audio, pc->addTrack(audio));
  if (m_mpv)
  {
    // MPEG-1/2 video, RFC 2250 section 3 (static payload type 32) on its own m-line; the PTS - DTS offset (B pictures)
    // comes in the same header extension as for H.264
    rtc::Description::Video mpv("mpv", rtc::Description::Direction::RecvOnly);
    mpv.addVideoCodec(32, "MPV");
    mpv.addExtMap(rtc::Description::Entry::ExtMap(4, "urn:tvheadend:rtp-hdrext:pts-offset"));
    if (!m_cfg.bandwidthAdaptation)
      if (auto* rm = mpv.rtpMap(32))
        rm->removeFeedback("goog-remb");
    SetupTrack(*m_mpv, pc->addTrack(mpv));
  }
  if (m_mp2t)
  {
    // MPEG-2 transport stream, RFC 2250 section 2 (static payload type 33): DVB subtitles, teletext, HbbTV AIT
    rtc::Description::Video ts("mp2t", rtc::Description::Direction::RecvOnly);
    ts.addVideoCodec(33, "MP2T");
    if (!m_cfg.bandwidthAdaptation)
      if (auto* rm = ts.rtpMap(33))
        rm->removeFeedback("goog-remb");
    SetupTrack(*m_mp2t, pc->addTrack(ts));
  }

  pc->setLocalDescription(rtc::Description::Type::Offer);
  int64_t t0 = NowUs();
  if (!trickle)
  {
    const int waitMs = m_cfg.lowLatency ? std::min(m_cfg.gatherTimeoutMs, 400) : m_cfg.gatherTimeoutMs;
    std::unique_lock<std::mutex> lk(m_ctlMutex);
    WaitSliced(m_ctlCv, lk, waitMs, m_cfg.cancel, [this] { return m_gatherDone.load(); });
  }
  Log(LOG_DBG, "ICE gathering " + std::string(m_gatherDone ? "complete" : (trickle ? "running (trickle)" : "timed out")) +
                   " after " + std::to_string((NowUs() - t0) / 1000) + " ms");
  auto desc = pc->localDescription();
  if (!desc)
  {
    ok = false;
    error = "no local description";
    return "";
  }
  ok = true;
  std::string sdp = std::string(*desc);
  if (trickle)
  {
    // the ICE credentials of the sdpfrag (RFC 8840) and the candidates already in the offer (not sent again)
    auto grab = [&](const char* key) -> std::string
    {
      size_t p = sdp.find(key);
      if (p == std::string::npos)
        return "";
      size_t e = sdp.find_first_of("\r\n", p);
      return sdp.substr(p + strlen(key), e - p - strlen(key));
    };
    std::lock_guard<std::mutex> lk(m_trickleMutex);
    m_iceUfrag = grab("a=ice-ufrag:");
    m_icePwd = grab("a=ice-pwd:");
    std::string mid = grab("a=mid:");
    if (!mid.empty())
      m_candMid = mid;
    m_candQueue.erase(std::remove_if(m_candQueue.begin(), m_candQueue.end(),
                                     [&](const std::string& c) { return sdp.find("a=" + c) != std::string::npos; }),
                      m_candQueue.end());
  }
  return sdp;
}

bool WHEPTransport::Open(const std::string& firstChannel, std::string& error)
{
  if (m_open)
  {
    error = "already open";
    return false;
  }
  if (m_cfg.generic && m_cfg.iceServers.empty() && !m_cfg.url.empty())
    Preflight();
  if (OpenOnce(firstChannel, error))
    return true;
  if (m_cfg.generic && m_cfg.iceServers.empty() && m_linkIce.size() > m_iceUsed)
  {
    // the ICE servers came with the 201 (no OPTIONS support): too late for the first PeerConnection, try again with them
    Log(LOG_INFO, "retrying with the ICE servers of the Link headers of the first answer");
    error.clear();
    return OpenOnce(firstChannel, error);
  }
  return false;
}

bool WHEPTransport::OpenOnce(const std::string& firstChannel, std::string& error)
{
  // a clean slate (also for the retry)
  {
    std::lock_guard<std::mutex> lk(m_workMutex);
    m_stopWorker = false;
  }
  m_connected = false;
  m_dcOpen = false;
  m_lastRtpUs = 0;
  m_srImplausibleLogged = false;
  m_syncDom = 0;
  m_srDistrust = false;
  m_domOff = 0;
  m_gatherDone = false;
  m_failedEarly = false;
  m_serverTimeshift = false;
  m_eof = false;
  m_renegAnswered = false;
  m_recDurationMs = 0;
  m_tuned = false;
  m_audioPts.clear();
  m_audioPtOrder.clear();
  m_ptsExtId = 0;
  m_sessionVideo = Codec::H264;
  InitTracks();
  if (m_cfg.generic)
  {
    std::lock_guard<std::mutex> lk(m_mutex);
    m_serverAnchors = -1; // no tvheadend timeline anchors: RTCP sender reports / arrival time
  }
  m_renegOn = false;
  m_rtcAudio.clear();
  {
    std::lock_guard<std::mutex> lk(m_renegMutex);
    m_offers.clear();
    m_stopReneg = false;
  }
  {
    std::lock_guard<std::mutex> lk(m_setMutex);
    m_audioSet.clear();
    m_setSig.clear();
  }
  {
    std::lock_guard<std::mutex> lk(m_infoMutex);
    m_meta.clear();
    m_audioTracks.clear();
    m_audioIndex = -1;
    m_audioConfig.clear();
    m_subTimeshift = false;
    m_haveTs = false;
    m_segs.clear();
    m_awaitSeg = false;
    m_dropBeforeTl = INT64_MIN;
    m_dtsShift = 0;
    m_mapEpoch = 0xffffffffu;
    m_mapKind = -1;
    m_segCounter = 0;
  }
  {
    std::lock_guard<std::mutex> lk(m_ctlMutex);
    m_pending.clear();
    m_accepted.clear();
  }
  m_sessionPath.clear();
  m_etag.clear();
  {
    std::lock_guard<std::mutex> lk(m_mutex);
    m_videoPts.clear();
    m_offeredCodecs = 0;
  }
  std::call_once(g_logInit,
                 []()
                 {
                   rtc::InitLogger(getenv("WHEP_RTC_DEBUG") ? rtc::LogLevel::Verbose : rtc::LogLevel::Warning,
                                   [](rtc::LogLevel l, std::string m)
                                   {
                                     std::lock_guard<std::mutex> lk(g_logMutex);
                                     if (g_logCb && *g_logCb)
                                       (*g_logCb)(l <= rtc::LogLevel::Error ? LOG_ERR : (l <= rtc::LogLevel::Warning ? LOG_WARN : LOG_DBG), "libdatachannel: " + m);
                                   });
                 });
  {
    std::lock_guard<std::mutex> lk(g_logMutex);
    static LogCb s_cb;
    s_cb = m_log;
    g_logCb = &s_cb;
  }
  m_closing = false;
  m_tPost = NowUs();
  bool ok = false;
  std::string offer;
  try
  {
    offer = BuildOffer(ok, error);
  }
  catch (const std::exception& e)
  {
    error = std::string("PeerConnection: ") + e.what();
    ok = false;
  }
  if (!ok)
  {
    Close();
    return false;
  }

  std::string path;
  if (m_cfg.generic)
    path = m_cfg.url;
  else
  {
    path = m_webroot + "/whep/";
    bool chPost = m_cfg.channelPost && !firstChannel.empty();
    if (!m_cfg.recordingId.empty())
      path += "recording/" + m_cfg.recordingId;
    else
      path += chPost ? "channel/" + firstChannel : "session";
    // the caps ride on the POST as well (before the DataChannel hello): the server then picks
    // passthrough right away instead of detecting B-frames first. AuthExchange appends ticket= with '&'.
    // the caps the server reads from the POST query (before the DataChannel hello): bframes, timeshift,
    // all audio tracks in the start event (early_start=0), no IDR rewrite
    std::string q;
    for (const auto& c : m_cfg.caps)
    {
      if (c == "bframes")
        q += "&bframes=1";
      else if (c == "timeshift")
        q += "&timeshift=1";
      else if (c == "audio-tracks")
        q += "&early_start=0";
      else if (c == "noidr")
        q += "&h264_idr_rewrite=0";
    }
    if (!m_cfg.profile.empty())
    {
      std::string enc;
      for (unsigned char ch : m_cfg.profile)
      {
        if (isalnum(ch) || ch == '-' || ch == '_' || ch == '.' || ch == '~')
          enc += static_cast<char>(ch);
        else
        {
          char b[4];
          snprintf(b, sizeof(b), "%%%02X", ch);
          enc += b;
        }
      }
      q += "&profile=" + enc;
    }
    if (!q.empty())
      path += "?" + q.substr(1);
  }
  int status = 0;
  std::string resp;
  std::map<std::string, std::string> hdr;
  if (!AuthExchange("POST", path, "application/sdp", offer, status, resp, hdr, error))
  {
    Close();
    return false;
  }
  m_tPostDone = NowUs();
  if (status != 201 && status != 200)
  {
    error = "WHEP POST failed: HTTP " + std::to_string(status);
    if (m_cfg.generic && !resp.empty() && resp.size() < 200 && resp.find('<') == std::string::npos)
      error += " (" + resp + ")";
    Close();
    return false;
  }
  if (m_cfg.generic)
  {
    // RFC 9725 4.2: Location is the WHEP session resource (absolute or relative to the final request URL)
    if (hdr.count("location") && !hdr["location"].empty())
      m_sessionPath = ResolveUrl(hdr["location"]);
    if (hdr.count("etag"))
      m_etag = hdr["etag"];
    if (hdr.count("link"))
    {
      const size_t before = m_linkIce.size();
      ParseLinks(hdr["link"]);
      if (m_linkIce.size() != before && m_cfg.iceServers.empty())
        Log(LOG_INFO, "the 201 lists ICE servers (Link): only used if the connection fails");
    }
    if (m_sessionPath.empty())
      Log(LOG_WARN, "the 201 Created has no Location: the session cannot be deleted");
    if (resp.find("m=") == std::string::npos)
    {
      error = "WHEP answer is not an SDP";
      Close();
      return false;
    }
  }
  else
    m_sessionPath = hdr["location"];
  Log(LOG_INFO, "WHEP session " + m_sessionPath.substr(0, m_sessionPath.find('?')) + " created in " +
                    std::to_string((m_tPostDone - m_tPost) / 1000) + " ms");

  // the video codec the server chose (one codec in the answer)
  m_sessionVideo = resp.find("H265/90000") != std::string::npos ? Codec::H265 : Codec::H264;
  ParseVideoAnswer(resp);
  m_video->codec = m_sessionVideo;
  Log(LOG_INFO, std::string("session video codec ") + (m_sessionVideo == Codec::H265 ? "H265" : "H264") +
                    (m_usedTicket ? ", ticket auth" : ", http auth"));

  // pts-offset extension id from the answer
  m_ptsExtId = 0;
  if (!m_cfg.generic)
  {
    size_t p = resp.find("urn:tvheadend:rtp-hdrext:pts-offset");
    if (p != std::string::npos)
    {
      size_t ls = resp.rfind("a=extmap:", p);
      if (ls != std::string::npos)
        m_ptsExtId = atoi(resp.c_str() + ls + 9);
    }
  }
  ParseAudioAnswer(resp);
  // bandwidth feedback the server accepted: the transport-cc header extension of the video section, or goog-remb
  {
    m_twccId = 0;
    m_rembOn = false;
    size_t vm = resp.find("m=video");
    size_t ve = vm == std::string::npos ? vm : resp.find("\nm=", vm + 1);
    std::string vsec = vm == std::string::npos ? std::string() : resp.substr(vm, ve == std::string::npos ? ve : ve - vm);
    size_t tp = vsec.find(WHEP_TWCC_URI);
    if (tp != std::string::npos)
    {
      size_t ls = vsec.rfind("a=extmap:", tp);
      if (ls != std::string::npos && vsec.find("transport-cc") != std::string::npos)
        m_twccId = atoi(vsec.c_str() + ls + 9);
    }
    if (!m_cfg.bandwidthAdaptation)
      m_twccId = 0;
    m_rembOn = m_cfg.bandwidthAdaptation && m_twccId == 0 && vsec.find("goog-remb") != std::string::npos;
    {
      std::lock_guard<std::mutex> lk(m_bweMutex);
      m_twcc.reset();
      m_twccLastUs = m_rembLastUs = 0;
      m_rxWinBytes = 0;
      m_rxWinPackets = 0;
      m_rxHighExt = m_rxWinBase = -1;
      m_rembBps = 0;
    }
    Log(LOG_INFO, std::string("bandwidth feedback: ") +
                      (m_twccId ? "transport-wide-cc (extension " + std::to_string(m_twccId) + ")"
                                : (m_rembOn ? std::string("REMB") : std::string("none"))));
  }
  try
  {
    auto pc = Pc();
    if (!pc)
      throw std::runtime_error("closed");
    pc->setRemoteDescription(rtc::Description(resp, rtc::Description::Type::Answer));
  }
  catch (const std::exception& e)
  {
    error = std::string("answer rejected: ") + e.what();
    Close();
    return false;
  }

  m_open = true;
  m_worker = std::thread([this] { WorkerLoop(); });

  if (m_cfg.generic)
  {
    if (m_trickleOn)
      m_trickleThread = std::thread([this] { TrickleLoop(); });
    {
      std::unique_lock<std::mutex> lk(m_ctlMutex);
      bool up = m_ctlCv.wait_for(lk, std::chrono::milliseconds(m_cfg.connectTimeoutMs),
                                 [this] { return m_connected || m_closing || m_failedEarly; });
      if (!up || !m_connected)
      {
        error = m_failedEarly ? "WebRTC connection failed (ICE / DTLS)" : "WebRTC connection timed out";
        lk.unlock();
        Close();
        return false;
      }
    }
    return OpenGenericRest(resp, error);
  }
  {
    std::unique_lock<std::mutex> lk(m_ctlMutex);
    bool up = WaitSliced(m_ctlCv, lk, m_cfg.connectTimeoutMs, m_cfg.cancel,
                               [this] { return (m_connected && m_dcOpen) || m_closing || m_failedEarly; });
    if (!up || !m_connected || !m_dcOpen)
    {
      error = m_failedEarly ? "WebRTC connection failed"
                            : (m_connected ? "control channel did not open" : "WebRTC connection timed out");
      lk.unlock();
      Close();
      return false;
    }
  }

  // hello
  std::vector<std::string> capList = m_cfg.caps;
  if (m_cfg.renegotiation && std::find(capList.begin(), capList.end(), "renegotiation") == capList.end())
    capList.push_back("renegotiation");
  if (!m_cfg.renegotiation)
    capList.erase(std::remove(capList.begin(), capList.end(), std::string("renegotiation")), capList.end());
  const bool wantReneg = std::find(capList.begin(), capList.end(), "renegotiation") != capList.end();
  std::string caps = "\"caps\":[";
  for (size_t i = 0; i < capList.size(); i++)
    caps += (i ? "," : "") + JsonEscape(capList[i]);
  caps += "]";
  if (!m_cfg.audioLang.empty())
    caps += ",\"lang\":" + JsonEscape(m_cfg.audioLang);
  // the server's first offer can follow its reply to the hello at once: be ready for it
  m_renegOn = wantReneg;
  if (wantReneg)
    m_renegThread = std::thread([this] { RenegLoop(); });
  Json reply;
  std::string err;
  if (!Request("hello", "\"version\":1," + caps, reply, err, 3000))
  {
    error = "hello failed: " + err;
    Close();
    return false;
  }
  {
    std::lock_guard<std::mutex> lk(m_ctlMutex);
    m_accepted.clear();
    if (const Json* a = reply.Get("accepted"))
      for (const auto& e : a->a)
        m_accepted.push_back(e.s);
  }
  if (const Json* c = reply.Get("caps"))
    for (const auto& e : c->a)
      if (e.s == "timeshift")
        m_serverTimeshift = true;
  {
    std::lock_guard<std::mutex> lk(m_ctlMutex);
    m_statusOn = std::find(m_accepted.begin(), m_accepted.end(), "status") != m_accepted.end();
  }
  if (!m_cfg.recordingId.empty())
    m_serverTimeshift = true; // a recording is seekable / pausable by definition
  if (wantReneg)
  {
    bool acc = false;
    {
      std::lock_guard<std::mutex> lk(m_ctlMutex);
      acc = std::find(m_accepted.begin(), m_accepted.end(), "renegotiation") != m_accepted.end();
    }
    m_renegOn = acc;
    Log(LOG_INFO, std::string("audio renegotiation: ") + (acc ? "accepted by the server" : "not accepted (fast-start audio only)"));
  }
  return true;
}

bool WHEPTransport::SessionOffersCodec(Codec c)
{
  // lock-free: called from wait predicates under the caller's mutex, which m_onPacket (called with m_mutex held) takes
  return (m_offeredCodecs.load() >> static_cast<unsigned>(c)) & 1u;
}

std::string WHEPTransport::TuneStatusText()
{
  std::lock_guard<std::mutex> lk(m_infoMutex);
  return m_statusText;
}

void WHEPTransport::ResetTuneProgress()
{
  m_tuneProgress = 0;
  std::lock_guard<std::mutex> lk(m_infoMutex);
  m_statusText.clear();
}

std::vector<std::string> WHEPTransport::AcceptedCaps()
{
  std::lock_guard<std::mutex> lk(m_ctlMutex);
  return m_accepted;
}

bool WHEPTransport::Request(const std::string& type, const std::string& fields, Json& reply,
                            std::string& error, int timeoutMs)
{
  auto pend = std::make_shared<Pending>();
  int64_t id;
  {
    std::lock_guard<std::mutex> lk(m_ctlMutex);
    id = m_nextId++;
    m_pending[id] = pend;
  }
  std::string msg = "{\"id\":" + std::to_string(id) + ",\"type\":" + JsonEscape(type);
  if (!fields.empty())
    msg += "," + fields;
  msg += "}";
  auto drop = [&]
  {
    std::lock_guard<std::mutex> lk(m_ctlMutex);
    m_pending.erase(id);
  };
  auto dc = Dc();
  if (!dc || !dc->isOpen())
  {
    drop();
    error = "control channel closed";
    return false;
  }
  Log(LOG_DBG, "ctl tx: " + msg);
  try
  {
    dc->send(msg);
  }
  catch (const std::exception& e)
  {
    drop();
    error = e.what();
    return false;
  }
  std::unique_lock<std::mutex> lk(m_ctlMutex);
  bool got = WaitSliced(m_ctlCv, lk, timeoutMs, m_cfg.cancel, [&] { return pend->done || m_closing; });
  m_pending.erase(id);
  if (!got || !pend->done)
  {
    error = "timeout";
    return false;
  }
  reply = pend->reply;
  if (!reply.Bool_("ok"))
  {
    error = reply.Str_("error", "request failed");
    return false;
  }
  return true;
}

static void ParseAudioJson(const Json& a, StartEvent& ev)
{
  ev.audioCodec = a.Str_("codec");
  ev.audioSource = a.Str_("source");
  ev.audioTranscoded = a.Bool_("transcoded");
  ev.audioPayload = a.Str_("payload");
  ev.audioPt = static_cast<int>(a.Num_("pt", -1));
  ev.audioRate = static_cast<int>(a.Num_("rate"));
  ev.audioChannels = static_cast<int>(a.Num_("channels"));
  ev.audioIndex = static_cast<int>(a.Num_("index", -1));
  ev.audioLang = a.Str_("lang");
  ev.audioType = a.Str_("type");
  ev.audioConfig = a.Str_("config");
  ev.audioMid = a.Str_("mid");
}

// codec named by the server's audio event ("AC3", "MPEG2AUDIO", "AAC", ...)
static Codec CodecOfName(const std::string& n)
{
  std::string u = Lower(n);
  if (u == "mpa" || u == "mp2" || u.find("mpeg2audio") != std::string::npos || u.find("mpeg1audio") != std::string::npos)
    return Codec::Mpa;
  if (u == "eac3" || u == "e-ac-3")
    return Codec::Eac3;
  if (u == "ac3")
    return Codec::Ac3;
  if (u == "latm" || u == "mp4a")
    return Codec::Latm;
  if (u.find("aac") != std::string::npos)
    return Codec::Aac;
  if (u == "opus")
    return Codec::Opus;
  return Codec::Unknown;
}

void WHEPTransport::ApplyAudioMeta(const std::string& mid, const Json& a)
{
  std::lock_guard<std::mutex> lk(m_infoMutex);
  if (m_meta.size() >= 64 && !m_meta.count(mid))
    return; // the mids are the server's choice: bounded
  AudioMeta& m = m_meta[mid];
  m.index = static_cast<int>(a.Num_("index", -1));
  m.codec = a.Str_("codec");
  m.config = a.Str_("config");
  m.lang = a.Str_("lang");
  m.type = a.Str_("type");
  m.channels = static_cast<int>(a.Num_("channels"));
  m.rate = static_cast<int>(a.Num_("rate"));
}

static const char* CodecLogName(Codec c)
{
  switch (c)
  {
    case Codec::H264: return "H264";
    case Codec::H265: return "H265";
    case Codec::Vp8: return "VP8";
    case Codec::Vp9: return "VP9";
    case Codec::Av1: return "AV1";
    case Codec::Opus: return "Opus";
    case Codec::Pcmu: return "PCMU";
    case Codec::Pcma: return "PCMA";
    case Codec::G722: return "G722";
    case Codec::Mpa: return "MPA";
    case Codec::Ac3: return "AC3";
    case Codec::Eac3: return "EAC3";
    case Codec::Aac: return "AAC";
    case Codec::Latm: return "LATM";
    case Codec::Mpeg2: return "MPV";
    default: return "?";
  }
}

// payload type -> codec of the answer's video m-line (rtpmap names), the server's first choice is the session codec;
// SPS / PPS of sprop-parameter-sets (RFC 6184 8.1) / sprop-vps,sps,pps (RFC 7798 7.1) seed the parameter sets
void WHEPTransport::ParseVideoAnswer(const std::string& sdp)
{
  std::map<int, VideoFmt> pts;
  Codec first = Codec::Unknown;
  size_t ms = sdp.find("m=video");
  if (ms != std::string::npos)
  {
    size_t me = sdp.find("\nm=", ms + 7);
    std::string sec = sdp.substr(ms, me == std::string::npos ? std::string::npos : me - ms);
    std::string ml = sec.substr(0, sec.find('\n'));
    std::vector<int> order;
    bool rejected = false;
    {
      size_t sp = ml.find(' ');
      rejected = sp != std::string::npos && atoi(ml.c_str() + sp + 1) == 0;
      for (int k = 0; k < 2 && sp != std::string::npos; k++)
        sp = ml.find(' ', sp + 1);
      while (sp != std::string::npos && sp < ml.size())
      {
        order.push_back(atoi(ml.c_str() + sp + 1));
        sp = ml.find(' ', sp + 1);
      }
    }
    std::map<int, std::string> names;
    std::map<int, std::string> fmtp;
    size_t p = 0;
    while ((p = sec.find("a=rtpmap:", p)) != std::string::npos)
    {
      int pt = atoi(sec.c_str() + p + 9);
      size_t sp = sec.find(' ', p), eol = sec.find_first_of("\r\n", p);
      if (sp != std::string::npos && sp < eol)
      {
        std::string enc = Lower(sec.substr(sp + 1, eol - sp - 1));
        names[pt] = enc.substr(0, enc.find('/'));
      }
      p += 9;
    }
    p = 0;
    while ((p = sec.find("a=fmtp:", p)) != std::string::npos)
    {
      int pt = atoi(sec.c_str() + p + 7);
      size_t sp = sec.find(' ', p), eol = sec.find_first_of("\r\n", p);
      if (sp != std::string::npos && sp < eol)
        fmtp[pt] = sec.substr(sp + 1, eol - sp - 1);
      p += 7;
    }
    if (!rejected)
      for (int pt : order)
      {
        auto it = names.find(pt);
        if (it == names.end())
          continue;
        const std::string& n = it->second;
        Codec c = n == "h264" ? Codec::H264
                  : (n == "h265" || n == "hevc") ? Codec::H265
                  : n == "vp8" ? Codec::Vp8
                  : n == "vp9" ? Codec::Vp9
                  : n == "av1" ? Codec::Av1
                               : Codec::Unknown;
        if (c == Codec::Unknown || (!m_cfg.generic && c != Codec::H264 && c != Codec::H265))
          continue;
        pts[pt].codec = c;
        if (first == Codec::Unknown)
          first = c;
      }
    // a=ssrc of the answer (for a PLI before the first RTP packet)
    {
      size_t sp = sec.find("a=ssrc:");
      if (sp != std::string::npos)
        m_video->sdpSsrc = static_cast<uint32_t>(strtoul(sec.c_str() + sp + 7, nullptr, 10));
    }
    // parameter sets from the fmtp line of the chosen codec
    if (first == Codec::H264 || first == Codec::H265)
    {
      std::lock_guard<std::mutex> lk(m_mutex);
      for (const auto& kv : pts)
      {
        if (kv.second.codec != first)
          continue;
        auto fi = fmtp.find(kv.first);
        if (fi == fmtp.end())
          continue;
        auto param = [&](const std::string& key) -> std::string
        {
          size_t k = fi->second.find(key + "=");
          if (k == std::string::npos)
            return "";
          size_t e = fi->second.find_first_of("; \r\n", k);
          return fi->second.substr(k + key.size() + 1, e == std::string::npos ? std::string::npos : e - k - key.size() - 1);
        };
        if (first == Codec::H264)
        {
          std::string v = param("sprop-parameter-sets");
          size_t c = v.find(',');
          while (!v.empty())
          {
            auto nal = Base64Decode(v.substr(0, c));
            if (!nal.empty() && (nal[0] & 0x1f) == 7)
            {
              VideoInfo vi = m_videoInfo;
              if (ParseSps(nal.data(), nal.size(), vi))
              {
                vi.codec = Codec::H264;
                vi.sps = nal;
                m_videoInfo = vi;
              }
            }
            else if (!nal.empty() && (nal[0] & 0x1f) == 8)
              m_videoInfo.pps = nal;
            if (c == std::string::npos)
              break;
            v.erase(0, c + 1);
            c = v.find(',');
          }
        }
        else
        {
          auto vps = Base64Decode(param("sprop-vps")), sps = Base64Decode(param("sprop-sps")), pps = Base64Decode(param("sprop-pps"));
          if (!vps.empty())
            m_videoInfo.vps = vps;
          if (!pps.empty())
            m_videoInfo.pps = pps;
          if (!sps.empty())
          {
            VideoInfo vi = m_videoInfo;
            if (ParseHevcSps(sps.data(), sps.size(), vi))
            {
              vi.codec = Codec::H265;
              vi.sps = sps;
              m_videoInfo = vi;
            }
          }
        }
        break;
      }
    }
  }
  {
    std::lock_guard<std::mutex> lk(m_mutex);
    m_videoPts = pts;
    uint32_t mask = 0;
    for (const auto& kv : pts)
      mask |= 1u << static_cast<unsigned>(kv.second.codec);
    m_offeredCodecs = mask;
  }
  if (first != Codec::Unknown)
    m_sessionVideo = first;
  std::string l;
  for (const auto& kv : pts)
    l += " " + std::to_string(kv.first) + "=" + CodecLogName(kv.second.codec);
  Log(LOG_DBG, "video payload types of the answer:" + (l.empty() ? " none" : l));
}

// PLI (RFC 4585 6.3.1): the sender ssrc is ours, the media ssrc the one the media arrives with (else the answer's a=ssrc)
void WHEPTransport::SendPli(Track& t)
{
  const uint32_t media = t.haveSsrc ? t.ssrc.load() : t.sdpSsrc;
  bool sent = false;
  if (media && t.rr)
  {
    std::vector<uint8_t> pkt = {0x81, 206, 0, 2, 0x74, 0x76, 0x68, 0x63};
    for (int sh = 24; sh >= 0; sh -= 8)
      pkt.push_back(static_cast<uint8_t>(media >> sh));
    try
    {
      sent = t.rr->SendRaw(pkt);
    }
    catch (...)
    {
    }
  }
  if (!sent)
    RequestKeyframe(t, true);
}

// The rest of the generic WHEP session after the PeerConnection connected: no control channel, no hello.
bool WHEPTransport::OpenGenericRest(const std::string& answer, std::string& error)
{
  (void)answer;
  {
    std::lock_guard<std::mutex> lk(m_mutex);
    m_serverAnchors = -1; // the timeline comes from RTCP sender reports (or the arrival time), not from tvheadend anchors
  }
  // the audio track of the answer (the first payload type of its m-line the client can decode)
  std::vector<AudioStream> set;
  for (int pt : m_audioPtOrder)
  {
    auto it = m_audioPts.find(pt);
    if (it == m_audioPts.end())
      continue;
    AudioStream a;
    a.mid = "audio";
    a.codec = it->second.codec;
    a.channels = (a.codec == Codec::Opus) ? 2 : 1;
    a.sampleRate = a.codec == Codec::Opus ? 48000 : (a.codec == Codec::G722 ? 16000 : 8000);
    a.index = 0;
    set.push_back(a);
    break;
  }
  PublishAudioSet(set, "answer", true);
  StartEvent ev;
  ev.epoch = 0;
  {
    std::lock_guard<std::mutex> lk(m_mutex);
    ev.videoCodec = m_videoPts.empty() ? "" : CodecLogName(m_sessionVideo);
  }
  ev.audioCodec = set.empty() ? "" : CodecLogName(set[0].codec);
  if (m_onStart)
    m_onStart(ev);
  Log(LOG_INFO, std::string("generic WHEP media: video ") + (ev.videoCodec.empty() ? "none" : ev.videoCodec) + ", audio " +
                    (ev.audioCodec.empty() ? "none" : ev.audioCodec) +
                    (m_trickleOn ? ", trickle ICE" : ", complete ICE offer"));
  (void)error;
  return true;
}

bool WHEPTransport::SendPatch(const std::string& body, std::string& error)
{
  int status = 0;
  std::string resp;
  std::map<std::string, std::string> hdr;
  const std::string ifMatch = "If-Match: " + (m_etag.empty() ? std::string("*") : m_etag) + "\r\n";
  if (!AuthExchange("PATCH", m_sessionPath, "application/trickle-ice-sdpfrag", body, status, resp, hdr, error, ifMatch))
    return false;
  if (hdr.count("etag"))
    m_etag = hdr["etag"];
  Log(LOG_DBG, "PATCH (trickle ICE) -> " + std::to_string(status));
  if (status < 200 || status >= 300)
  {
    error = "HTTP " + std::to_string(status);
    return false;
  }
  return true;
}

// Trickle ICE (RFC 8840 / RFC 9725 4.4): the local candidates follow the POST as PATCH application/trickle-ice-sdpfrag
void WHEPTransport::TrickleLoop()
{
  for (;;)
  {
    std::vector<std::string> cands;
    bool done;
    std::string ufrag, pwd, mid;
    {
      std::unique_lock<std::mutex> lk(m_trickleMutex);
      m_trickleCv.wait(lk, [this] { return m_stopTrickle || !m_candQueue.empty() || m_candDone; });
      if (m_stopTrickle)
        return;
      cands.swap(m_candQueue);
      done = m_candDone;
      ufrag = m_iceUfrag;
      pwd = m_icePwd;
      mid = m_candMid.empty() ? "video" : m_candMid;
    }
    if (cands.empty() && !done)
      continue;
    std::string body = "a=ice-ufrag:" + ufrag + "\r\na=ice-pwd:" + pwd + "\r\nm=video 9 UDP/TLS/RTP/SAVPF 0\r\na=mid:" + mid + "\r\n";
    for (const auto& c : cands)
      body += (c.compare(0, 2, "a=") == 0 ? "" : "a=") + c + "\r\n";
    if (done)
      body += "a=end-of-candidates\r\n";
    std::string err;
    if (!SendPatch(body, err))
    {
      Log(LOG_WARN, "trickle ICE PATCH failed: " + err);
      return;
    }
    if (done)
      return;
  }
}

// payload type -> codec from the rtpmap lines of the answer's audio m-line
void WHEPTransport::ParseAudioAnswer(const std::string& sdp)
{
  m_audioPts.clear();
  size_t ms = sdp.find("m=audio");
  if (ms == std::string::npos)
    return;
  size_t me = sdp.find("\nm=", ms + 7);
  std::string sec = sdp.substr(ms, me == std::string::npos ? std::string::npos : me - ms);
  m_audioPtOrder.clear();
  // the m= line lists the payload types: static ones without rtpmap (14 = MPA, 0 PCMU, 8 PCMA, 9 G.722)
  {
    size_t e = sec.find('\n');
    std::string ml = sec.substr(0, e);
    size_t sp = ml.find(' ');
    if (m_cfg.generic && sp != std::string::npos && atoi(ml.c_str() + sp + 1) == 0)
    {
      Log(LOG_INFO, "the server rejected the audio m-line");
      return;
    }
    for (int k = 0; k < 2 && sp != std::string::npos; k++)
      sp = ml.find(' ', sp + 1);
    while (sp != std::string::npos && sp < ml.size())
    {
      int pt = atoi(ml.c_str() + sp + 1);
      if (pt == 14 && !m_cfg.generic)
        m_audioPts[14] = AudioFmt{Codec::Mpa, 90000};
      else if (m_cfg.generic && pt == 0)
        m_audioPts[0] = AudioFmt{Codec::Pcmu, 8000};
      else if (m_cfg.generic && pt == 8)
        m_audioPts[8] = AudioFmt{Codec::Pcma, 8000};
      else if (m_cfg.generic && pt == 9)
        m_audioPts[9] = AudioFmt{Codec::G722, 8000};
      m_audioPtOrder.push_back(pt);
      sp = ml.find(' ', sp + 1);
    }
  }
  size_t p = 0;
  while ((p = sec.find("a=rtpmap:", p)) != std::string::npos)
  {
    int pt = atoi(sec.c_str() + p + 9);
    size_t sp = sec.find(' ', p);
    size_t eol = sec.find_first_of("\r\n", p);
    if (sp == std::string::npos || sp > eol)
    {
      p += 9;
      continue;
    }
    std::string enc = Lower(sec.substr(sp + 1, eol - sp - 1));
    std::string name = enc.substr(0, enc.find('/'));
    int clock = 48000;
    size_t sl = enc.find('/');
    if (sl != std::string::npos)
      clock = atoi(enc.c_str() + sl + 1);
    if (clock <= 0 || clock > 1000000)
    {
      // the clock is a divisor of the timing: a bogus value is not usable
      Log(LOG_WARN, "audio payload type " + std::to_string(pt) + ": invalid clock rate, ignored");
      p = eol;
      continue;
    }
    AudioFmt f;
    f.clock = clock;
    if (name == "mpa")
      f.codec = Codec::Mpa;
    else if (name == "ac3")
      f.codec = Codec::Ac3;
    else if (name == "eac3")
      f.codec = Codec::Eac3;
    else if (name == "mpeg4-generic")
      f.codec = Codec::Aac;
    else if (name == "mp4a-latm")
      f.codec = Codec::Latm;
    else if (name == "opus")
      f.codec = Codec::Opus;
    else if (m_cfg.generic && name == "pcmu")
      f.codec = Codec::Pcmu;
    else if (m_cfg.generic && name == "pcma")
      f.codec = Codec::Pcma;
    else if (m_cfg.generic && name == "g722")
      f.codec = Codec::G722;
    if (f.codec != Codec::Unknown)
      m_audioPts[pt] = f;
    p = eol;
  }
  std::string l;
  for (const auto& kv : m_audioPts)
    l += " " + std::to_string(kv.first) + "=" + std::to_string(static_cast<int>(kv.second.codec)) + "/" +
         std::to_string(kv.second.clock);
  Log(LOG_DBG, "audio payload types of the answer (pt=codec/clock):" + l);
}

// ---------------------------------------------------------------- audio renegotiation (SDP offer / answer)
//
// The server offers one sendonly audio m-line per audio stream of the channel (JSEP, RFC 8829; best first, a=lang,
// title in i=) over the control channel; the answer says which of them are sent: recvonly (port != 0) takes it,
// a=inactive does not. Every taken m-line gets its own rtc::Track and receiver state (Track); the answer only
// keeps the native payload type (the first one of the offer's m= line).

namespace
{
struct OfferLine
{
  std::string mid, title, lang, type;
  int port = 9;
  bool inactive = false;
  std::vector<int> pts; ///< payload types in the order of the m= line
  std::map<int, std::string> names; ///< payload type -> lower case encoding name
  int nativePt = -1;
  Codec native = Codec::Unknown;
  std::vector<int> keep; ///< payload types the answer keeps (all the passthrough formats, Opus only if there is nothing else)
  int channels = 0;
  int order = 0;
};

Codec CodecOfRtpName(const std::string& n)
{
  if (n == "mpa")
    return Codec::Mpa;
  if (n == "ac3")
    return Codec::Ac3;
  if (n == "eac3")
    return Codec::Eac3;
  if (n == "mpeg4-generic")
    return Codec::Aac;
  if (n == "mp4a-latm")
    return Codec::Latm;
  if (n == "opus")
    return Codec::Opus;
  return Codec::Unknown;
}

// ISO 639-1 -> ISO 639-2 (terminologic, like the server's es_lang) for the languages DVB / IPTV carry
const char* const kLangTable[][2] = {
    {"de", "deu"}, {"en", "eng"}, {"fr", "fra"}, {"es", "spa"}, {"it", "ita"}, {"nl", "nld"}, {"pt", "por"},
    {"pl", "pol"}, {"cs", "ces"}, {"sk", "slk"}, {"sv", "swe"}, {"da", "dan"}, {"no", "nor"}, {"nb", "nob"},
    {"fi", "fin"}, {"tr", "tur"}, {"ru", "rus"}, {"el", "ell"}, {"hu", "hun"}, {"ro", "ron"}, {"bg", "bul"},
    {"hr", "hrv"}, {"sr", "srp"}, {"sl", "slv"}, {"uk", "ukr"}, {"ar", "ara"}, {"ja", "jpn"}, {"zh", "zho"},
    {"ko", "kor"}, {"he", "heb"}, {"hi", "hin"}, {"ca", "cat"}, {"eu", "eus"}, {"is", "isl"}, {"lt", "lit"},
    {"lv", "lav"}, {"et", "est"}, {"ga", "gle"}, {"sq", "sqi"}, {"mk", "mkd"}, {"bs", "bos"}};
// ISO 639-2/B spellings of the terminologic codes above
const char* const kLangB[][2] = {{"deu", "ger"}, {"fra", "fre"}, {"nld", "dut"}, {"ces", "cze"}, {"slk", "slo"},
                                 {"ell", "gre"}, {"ron", "rum"}, {"zho", "chi"}, {"eus", "baq"}, {"isl", "ice"},
                                 {"sqi", "alb"}, {"mkd", "mac"}};

// the ISO 639-2/T code of a language tag of any of the usual spellings ("de", "ger", "deu", "de-AT"), "" if unknown
std::string Lang3(std::string tag)
{
  tag = Lower(tag.substr(0, tag.find_first_of("-_")));
  if (tag.size() == 2)
  {
    for (const auto& e : kLangTable)
      if (tag == e[0])
        return e[1];
    return "";
  }
  if (tag.size() != 3)
    return "";
  for (const auto& e : kLangB)
    if (tag == e[1])
      return e[0];
  return tag;
}

std::string NormLang(const std::string& l)
{
  std::string n = Lang3(l);
  return n.empty() ? l : n;
}

std::string TypeOfTitle(const std::string& title)
{
  // the server's titles: "<language> - Audiodeskription (MP2 2.0)", "... - Clean Audio ...", "... - H\xc3\xb6rgesch\xc3\xa4" "digte ..."
  if (title.find("Audiodeskription") != std::string::npos || title.find("Audio Description") != std::string::npos)
    return "visually-impaired";
  if (title.find("Clean Audio") != std::string::npos)
    return "clean";
  if (title.find("rgesch") != std::string::npos)
    return "hearing-impaired";
  return "normal";
}

// the format the title names: "Deutsch (AC3 5.1)" -> "ac3"
std::string FormatOfTitle(const std::string& title)
{
  size_t o = title.rfind('('), c = title.rfind(')');
  if (o == std::string::npos || c == std::string::npos || c < o)
    return "";
  std::string in = Lower(title.substr(o + 1, c - o - 1));
  in = in.substr(0, in.find(' '));
  return in;
}

// "(AC3 5.1)" -> 6, "(MP2 1.0)" -> 1, "(AAC 4ch)" -> 4
int ChannelsOfTitle(const std::string& title)
{
  size_t o = title.rfind('('), c = title.rfind(')');
  if (o == std::string::npos || c == std::string::npos || c < o)
    return 0;
  std::string in = title.substr(o + 1, c - o - 1);
  size_t sp = in.rfind(' ');
  if (sp == std::string::npos)
    return 0;
  const char* p = in.c_str() + sp + 1;
  int a = atoi(p);
  const char* dot = strchr(p, '.');
  if (dot)
    return a + atoi(dot + 1);
  return a;
}

std::vector<OfferLine> ParseOfferLines(const std::string& sdp)
{
  std::vector<OfferLine> v;
  OfferLine* m = nullptr;
  size_t pos = 0;
  int order = 0;
  while (pos < sdp.size())
  {
    size_t e = sdp.find('\n', pos);
    std::string l = sdp.substr(pos, e == std::string::npos ? std::string::npos : e - pos);
    pos = e == std::string::npos ? sdp.size() : e + 1;
    while (!l.empty() && (l.back() == '\r' || l.back() == ' '))
      l.pop_back();
    if (l.compare(0, 8, "m=audio ") == 0)
    {
      v.emplace_back();
      m = &v.back();
      m->order = order++;
      m->port = atoi(l.c_str() + 8);
      // m=audio <port> <proto> <pt>...
      size_t sp = l.find(' ', 8);
      sp = sp == std::string::npos ? sp : l.find(' ', sp + 1);
      while (sp != std::string::npos && sp < l.size())
      {
        m->pts.push_back(atoi(l.c_str() + sp + 1));
        sp = l.find(' ', sp + 1);
      }
    }
    else if (l.compare(0, 2, "m=") == 0)
      m = nullptr;
    else if (!m)
      continue;
    else if (l.compare(0, 2, "i=") == 0)
      m->title = l.substr(2);
    else if (l.compare(0, 6, "a=mid:") == 0)
      m->mid = l.substr(6);
    else if (l.compare(0, 7, "a=lang:") == 0)
      m->lang = l.substr(7);
    else if (l == "a=inactive")
      m->inactive = true;
    else if (l.compare(0, 9, "a=rtpmap:") == 0)
    {
      int pt = atoi(l.c_str() + 9);
      size_t sp = l.find(' ');
      if (sp != std::string::npos)
      {
        std::string n = Lower(l.substr(sp + 1));
        m->names[pt] = n.substr(0, n.find('/'));
      }
    }
  }
  for (auto& m2 : v)
  {
    if (m2.names.find(14) == m2.names.end() &&
        std::find(m2.pts.begin(), m2.pts.end(), 14) != m2.pts.end())
      m2.names[14] = "mpa"; // static payload type 14 (RFC 3551)
    // The format of the m-line: the server lists its stream's format first, but the title ("(AC3 5.1)") is
    // the more reliable hint (the first m-line can list Opus first). The answer keeps every passthrough
    // format of the offer (RFC 3264: it says what the client can receive, the offerer picks what it sends).
    const std::string tf = FormatOfTitle(m2.title);
    auto titleMatches = [&](const std::string& rtpName)
    {
      if (tf == "mp2" || tf == "mp3")
        return rtpName == "mpa";
      if (tf == "aac")
        return rtpName == "mpeg4-generic" || rtpName == "mp4a-latm";
      return !tf.empty() && rtpName == tf;
    };
    for (int pt : m2.pts)
    {
      auto it = m2.names.find(pt);
      if (it == m2.names.end())
        continue;
      Codec c = CodecOfRtpName(it->second);
      if (c == Codec::Unknown || (c == Codec::Opus && !titleMatches(it->second)))
        continue; // (Opus is taken below, unless the title says the stream is Opus: then it is the format of the track)
      m2.keep.push_back(pt);
      if (m2.nativePt < 0 || (titleMatches(it->second) && !titleMatches(m2.names[m2.nativePt])))
      {
        m2.nativePt = pt;
        m2.native = c;
      }
    }
    // RFC 3264: the answer lists every offered format the client can decode, Opus included (a server which transcodes
    // the audio, e.g. profile webrtc-opus, sends only formats of the answer); the passthrough formats stay first
    for (int pt : m2.pts)
    {
      auto it = m2.names.find(pt);
      if (it == m2.names.end() || CodecOfRtpName(it->second) != Codec::Opus)
        continue;
      if (m2.nativePt < 0)
      {
        m2.nativePt = pt;
        m2.native = Codec::Opus;
      }
      if (std::find(m2.keep.begin(), m2.keep.end(), pt) == m2.keep.end())
        m2.keep.push_back(pt);
    }
    m2.type = TypeOfTitle(m2.title);
    m2.channels = ChannelsOfTitle(m2.title);
    m2.lang = m2.lang.empty() ? "" : m2.lang;
  }
  return v;
}

// smaller is better: preferred language, normal over description / clean / hearing impaired, richer codec, channels, order
std::tuple<int, int, int, int, int> RankKey(const OfferLine& l, const std::string& pref3)
{
  int lang = (!pref3.empty() && Lang3(l.lang) == pref3) ? 0 : 1;
  int type = l.type == "normal" ? 0 : (l.type == "clean" ? 1 : (l.type == "hearing-impaired" ? 2 : 3));
  int codec = l.native == Codec::Eac3 ? 0
              : l.native == Codec::Ac3  ? 1
              : (l.native == Codec::Aac || l.native == Codec::Latm) ? 2
              : l.native == Codec::Mpa  ? 3
                                        : 4;
  return std::make_tuple(lang, type, codec, -l.channels, l.order);
}
} // namespace

std::vector<AudioStream> WHEPTransport::AudioStreams()
{
  std::lock_guard<std::mutex> lk(m_setMutex);
  return m_audioSet;
}

bool WHEPTransport::RenegotiationActive()
{
  return m_renegOn;
}

// Store the track set and tell the application if the tracks (mid / codec / language) differ from before.
void WHEPTransport::PublishAudioSet(const std::vector<AudioStream>& set, const char* why, bool force)
{
  std::string sig;
  for (const auto& s : set)
    sig += s.mid + "/" + std::to_string(static_cast<int>(s.codec)) + "/" + s.lang + (s.accepted ? "" : "/x") + ";";
  bool changed;
  {
    std::lock_guard<std::mutex> lk(m_setMutex);
    changed = force || sig != m_setSig;
    m_audioSet = set;
    m_setSig = sig;
  }
  if (changed)
  {
    std::string l;
    for (const auto& s : set)
      l += " [" + s.mid + " codec " + std::to_string(static_cast<int>(s.codec)) + " ch " + std::to_string(s.channels) +
           " '" + s.lang + "' " + s.type + " '" + s.title + "']";
    Log(LOG_INFO, std::string("audio track set (") + why + "):" + (l.empty() ? " none" : l));
    if (m_onAudioSet)
      m_onAudioSet(set);
  }
}

void WHEPTransport::RenegLoop()
{
  for (;;)
  {
    std::string sdp;
    {
      std::unique_lock<std::mutex> lk(m_renegMutex);
      m_renegCv.wait(lk, [this] { return m_stopReneg || !m_offers.empty(); });
      if (m_stopReneg)
        return;
      // a newer offer supersedes the older ones (the server always offers the complete set)
      sdp = m_offers.back();
      m_offers.clear();
    }
    try
    {
      HandleOffer(sdp);
    }
    catch (const std::exception& e)
    {
      Log(LOG_WARN, std::string("audio renegotiation failed: ") + e.what());
    }
  }
}

void WHEPTransport::HandleOffer(const std::string& sdp)
{
  std::shared_ptr<rtc::PeerConnection> pc = Pc();
  if (m_closing || !pc)
    return;
  std::vector<OfferLine> lines = ParseOfferLines(sdp);
  const std::string pref3 = Lang3(m_cfg.audioLang);
  Log(LOG_DBG, "offer of the server: " + std::to_string(lines.size()) + " audio m-lines");

  // the payload types of the offer (same numbers as the first answer in practice)
  {
    std::lock_guard<std::mutex> lk(m_mutex);
    for (const auto& l : lines)
      for (const auto& kv : l.names)
      {
        Codec c = CodecOfRtpName(kv.second);
        if (c == Codec::Unknown || m_audioPts.count(kv.first))
          continue;
        AudioFmt f;
        f.codec = c;
        f.clock = c == Codec::Mpa ? 90000 : 48000;
        m_audioPts[kv.first] = f;
      }
  }

  // decision: which m-lines are taken
  std::vector<const OfferLine*> cand;
  for (const auto& l : lines)
    if (!l.inactive && l.port != 0 && l.native != Codec::Unknown && !l.mid.empty())
      cand.push_back(&l);
  std::stable_sort(cand.begin(), cand.end(), [&](const OfferLine* a, const OfferLine* b)
                   { return RankKey(*a, pref3) < RankKey(*b, pref3); });
  if (!m_cfg.audioAccept && !m_cfg.audioAllTracks && cand.size() > 1)
    cand.resize(1);
  // With audioAccept the application decides per m-line (it lists all of them, the answer takes the wanted ones).
  std::map<std::string, const OfferLine*> accepted;
  std::map<std::string, bool> acceptFlag;
  for (const OfferLine* l : cand)
  {
    bool take = true;
    if (m_cfg.audioAccept)
    {
      AudioStream q;
      q.mid = l->mid;
      q.codec = l->native;
      q.channels = l->channels;
      q.title = l->title;
      q.type = l->type;
      q.lang = NormLang(l->lang);
      q.rank = static_cast<int>(acceptFlag.size());
      take = m_cfg.audioAccept(q);
    }
    acceptFlag[l->mid] = take;
    if (take)
      accepted[l->mid] = l;
  }

  if (m_cfg.renegDropAnswer)
  {
    Log(LOG_INFO, "test: the offer is not answered");
    return;
  }

  // the m-lines of the offer, reciprocated (the answer's m-lines)
  rtc::Description off(sdp, rtc::Description::Type::Offer);
  std::map<std::string, rtc::Description::Media> recip;
  for (int i = 0; i < off.mediaCount(); i++)
  {
    auto e = off.media(i);
    if (std::holds_alternative<rtc::Description::Media*>(e))
    {
      auto* mm = std::get<rtc::Description::Media*>(e);
      if (mm->type() == "audio")
        recip.emplace(mm->mid(), mm->reciprocate());
    }
  }
  auto describe = [&](const std::string& mid) -> rtc::Description::Media
  {
    rtc::Description::Media d = recip.at(mid);
    if (!m_cfg.bandwidthAdaptation)
    {
      // opt-out: the answer carries neither the transport-cc extension nor transport-cc / REMB feedback
      for (int id = 1; id <= 14; id++)
        if (const auto* em = d.extMap(id))
          if (em->uri == WHEP_TWCC_URI)
            d.removeExtMap(id);
      for (int p : d.payloadTypes())
        if (auto* rm = d.rtpMap(p))
        {
          rm->removeFeedback("transport-cc");
          rm->removeFeedback("goog-remb");
        }
      d.removeFeedback("transport-cc");
      d.removeFeedback("goog-remb");
    }
    auto it = accepted.find(mid);
    if (it != accepted.end())
    {
      for (int p : d.payloadTypes())
        if (std::find(it->second->keep.begin(), it->second->keep.end(), p) == it->second->keep.end())
          d.removeRtpMap(p);
      d.setDirection(rtc::Description::Direction::RecvOnly);
    }
    else
      d.setDirection(rtc::Description::Direction::Inactive);
    return d;
  };
  // receiver state for the taken m-lines
  auto ensureState = [&](const std::string& mid, std::shared_ptr<rtc::Track> rt)
  {
    std::shared_ptr<Track> nt;
    {
      std::lock_guard<std::mutex> lk(m_mutex);
      if (AudioTrackByMid(mid))
        return;
      nt = std::make_shared<Track>();
      nt->type = StreamType::Audio;
      nt->codec = Codec::Opus;
      nt->clock = 48000;
      nt->st = &m_stats.audio;
      nt->waitUs = int64_t(std::max(m_cfg.reorderWaitMs, m_cfg.reorderInitMs)) * 1000;
      nt->mid = mid;
      m_audioTrks.push_back(nt);
    }
    SetupTrack(*nt, rt);
    Log(LOG_INFO, "audio track " + mid + ": receiving");
  };
  m_rtcAudio["audio"] = m_audio->track;
  for (auto& kv : m_rtcAudio)
    if (recip.count(kv.first))
    {
      kv.second->setDescription(describe(kv.first));
      if (accepted.count(kv.first))
        ensureState(kv.first, kv.second);
    }
  // the handler captures locals: it is removed again before they go away (also when the negotiation throws)
  struct OnTrackGuard
  {
    std::shared_ptr<rtc::PeerConnection> pc;
    ~OnTrackGuard()
    {
      try
      {
        pc->onTrack(nullptr);
      }
      catch (...)
      {
      }
    }
  } onTrackGuard{pc};
  pc->onTrack(
      [&](std::shared_ptr<rtc::Track> t)
      {
        const std::string mid = t->mid();
        if (t->description().type() != "audio" || !recip.count(mid))
          return;
        t->setDescription(describe(mid));
        m_rtcAudio[mid] = t;
        if (accepted.count(mid))
          ensureState(mid, t);
      });
  pc->setRemoteDescription(rtc::Description(sdp, rtc::Description::Type::Offer));
  pc->setLocalDescription(rtc::Description::Type::Answer);
  auto la = pc->localDescription();
  if (!la)
    throw std::runtime_error("no local description");
  const std::string answer = std::string(*la);

  // the track set (best first), before the media of the new m-lines can arrive
  std::vector<AudioStream> set;
  {
    for (const OfferLine* l : cand)
    {
      AudioStream as;
      as.mid = l->mid;
      as.codec = l->native;
      as.sampleRate = l->native == Codec::Mpa ? 48000 : 48000;
      as.channels = l->channels;
      as.title = l->title;
      as.type = l->type;
      as.lang = NormLang(l->lang);
      as.rank = static_cast<int>(set.size());
      as.accepted = acceptFlag[l->mid];
      set.push_back(as);
    }
  }
  {
    // formats already known from the stream (channels of the bit stream) are kept by the application
    std::string l;
    for (const auto& ln : lines)
      l += " " + ln.mid + (accepted.count(ln.mid) ? ":take" : ":no");
    Log(LOG_INFO, "audio offer answered:" + l);
  }
  PublishAudioSet(set, "answer");
  m_renegAnswered = true;

  std::string js = "{\"type\":\"answer\",\"sdp\":\"";
  for (char c : answer)
  {
    if (c == '\r')
      js += "\\r";
    else if (c == '\n')
      js += "\\n";
    else if (c == '"')
      js += "\\\"";
    else if (c == '\\')
      js += "\\\\";
    else
      js += c;
  }
  js += "\"}";
  if (auto dc = Dc())
    if (dc->isOpen())
      dc->send(js);
  Log(LOG_DBG, "ctl tx: answer (" + std::to_string(answer.size()) + " bytes)");
}

int64_t WHEPTransport::RecordingDurationMs()
{
  std::lock_guard<std::mutex> lk(m_infoMutex);
  return m_recDurationMs;
}

std::vector<AudioTrack> WHEPTransport::AudioTracks()
{
  std::lock_guard<std::mutex> lk(m_infoMutex);
  return m_audioTracks;
}

int WHEPTransport::ActiveAudioIndex()
{
  std::lock_guard<std::mutex> lk(m_infoMutex);
  return m_audioIndex;
}

bool WHEPTransport::SetAudioTrack(int index, std::string& error)
{
  Json reply;
  return Request("audio", "\"index\":" + std::to_string(index), reply, error, 3000);
}

// ---------------------------------------------------------------- timeshift

TimeshiftInfo WHEPTransport::GetTimeshift()
{
  TimeshiftInfo t;
  std::lock_guard<std::mutex> lk(m_infoMutex);
  t.available = m_subTimeshift;
  // valid: a timeshift event of the current subscription is in, the dts domain of it is known (first
  // unit emitted) and no seek is waiting for its first frame
  t.valid = m_haveTs && m_mapEpoch == m_epoch.load() && m_mapKind == 1 && !m_awaitSeg;
  if (!t.valid)
    return t;
  int64_t last = m_lastDts;
  int64_t elapsed = last == NOPTS ? 0 : last - m_tsDtsAtStatus;
  if (elapsed < 0)
    elapsed = 0;
  t.beginTicks = m_tsStartMs * 90 + m_dtsShift;
  t.endTicks = m_tsEndMs * 90 + m_dtsShift + (m_tsSpeed == 100 ? elapsed : 0); // the buffer grows with live
  t.posTicks = last == NOPTS ? m_tsPosMs * 90 + m_dtsShift : last;
  if (t.endTicks < t.posTicks)
    t.endTicks = t.posTicks;
  if (t.beginTicks > t.posTicks)
    t.beginTicks = t.posTicks;
  t.shiftMs = m_tsShiftMs;
  t.speed = m_tsSpeed;
  t.full = m_tsFull;
  return t;
}

bool WHEPTransport::TimeshiftReq(const std::string& type, const std::string& fields, Json& reply,
                                 std::string& error)
{
  if (!m_open)
  {
    error = "not connected";
    return false;
  }
  return Request(type, fields, reply, error, 3000);
}

bool WHEPTransport::Pause(std::string& error)
{
  Json r;
  bool ok = TimeshiftReq("pause", "", r, error);
  Log(ok ? LOG_INFO : LOG_WARN, std::string("ctl pause: ") + (ok ? "ok speed " + std::to_string(static_cast<int>(r.Num_("speed", 0))) : error));
  if (ok)
  {
    std::lock_guard<std::mutex> lk(m_infoMutex);
    m_tsSpeed = 0;
  }
  return ok;
}

bool WHEPTransport::SetSpeed(int percent, std::string& error)
{
  Json r;
  bool ok = percent == 100 ? TimeshiftReq("resume", "", r, error)
                           : TimeshiftReq("speed", "\"speed\":" + std::to_string(percent), r, error);
  Log(ok ? LOG_INFO : LOG_WARN, std::string("ctl ") + (percent == 100 ? "resume" : "speed " + std::to_string(percent)) + ": " +
                                    (ok ? "ok speed " + std::to_string(static_cast<int>(r.Num_("speed", percent))) : error));
  if (ok)
  {
    int sp = static_cast<int>(r.Num_("speed", percent));
    std::lock_guard<std::mutex> lk(m_infoMutex);
    m_tsSpeed = sp;
  }
  return ok;
}

// seek / live: the reply carries the position the server continues at (stream time, ms). The dts domain
// is that stream time, so landed (the start pts for Kodi) is exactly that position. Media which is
// still on its way from before the seek is dropped (by its timeline position) until the timeline
// event of the new segment arrives.
bool WHEPTransport::SeekTicks(int64_t ticks, int64_t& landed, std::string& error)
{
  int64_t target, shift;
  {
    std::lock_guard<std::mutex> lk(m_infoMutex);
    if (!m_haveTs || m_mapEpoch != m_epoch.load())
    {
      error = "no timeshift position yet";
      return false;
    }
    shift = m_dtsShift;
    target = (ticks - shift) / 90;
    int64_t endMs = m_tsEndMs, startMs = m_tsStartMs;
    if (target < startMs)
      target = startMs;
    if (!m_cfg.recordingId.empty())
    {
      if (target >= endMs)
        target = endMs > 0 ? endMs - 1 : 0; // a recording has no live edge
    }
    else if (target >= endMs - 1500)
      target = INT64_MIN; // the end: live
    m_awaitSeg = true;
    m_awaitReplied = false;
    m_awaitSegCount = m_segCounter;
    m_awaitSegUntilUs = NowUs() + 4000000;
  }
  Json r;
  bool ok = target == INT64_MIN ? TimeshiftReq("live", "", r, error)
                                : TimeshiftReq("seek", "\"time\":" + std::to_string(target), r, error);
  if (!ok)
  {
    std::lock_guard<std::mutex> lk(m_infoMutex);
    m_awaitSeg = false;
    Log(LOG_WARN, std::string("ctl ") + (target == INT64_MIN ? "live" : "seek " + std::to_string(target) + " ms") + ": " + error);
    return false;
  }
  std::lock_guard<std::mutex> lk(m_infoMutex);
  if (m_awaitSeg)
  {
    if (m_segCounter != m_awaitSegCount && !m_segs.empty())
    {
      // its timeline event was faster than this thread
      m_awaitSeg = false;
      m_dropBeforeTl = m_segs.back().fromTl - 3000;
    }
    else if (r.Num_("pos", -1) < 0)
      m_awaitSeg = false; // already live: the server restarts nothing
    else
    {
      m_awaitReplied = true;
      m_awaitSegUntilUs = NowUs() + 1500000;
    }
  }
  int64_t posMs = static_cast<int64_t>(r.Num_("pos", -1));
  if (posMs < 0)
    posMs = target == INT64_MIN ? m_tsEndMs : target;
  landed = posMs * 90 + m_dtsShift;
  Log(LOG_INFO, std::string("ctl ") + (target == INT64_MIN ? "live" : "seek " + std::to_string(target) + " ms") + ": ok, server position " +
                    std::to_string(posMs) + " ms (buffer " + std::to_string(m_tsStartMs) + ".." + std::to_string(m_tsEndMs) +
                    " ms), landed dts " + std::to_string(landed / 90) + " ms");
  return true;
}

bool WHEPTransport::Live(std::string& error)
{
  int64_t landed;
  return SeekTicks(INT64_MAX / 4, landed, error);
}

void WHEPTransport::OnControl(const std::string& text)
{
  Json j;
  if (!ParseJson(text, j) || j.type != Json::Obj)
  {
    Log(LOG_WARN, "invalid control message");
    return;
  }
  Log(LOG_DBG, "ctl rx: " + text);
  std::string type = j.Str_("type");
  if (type == "reply")
  {
    std::lock_guard<std::mutex> lk(m_ctlMutex);
    auto it = m_pending.find(static_cast<int64_t>(j.Num_("id", -1)));
    if (it != m_pending.end())
    {
      it->second->reply = j;
      it->second->done = true;
      m_ctlCv.notify_all();
    }
    // an epoch in the tune reply is known before the first media of that channel
    if (j.Get("epoch") && j.Get("channel"))
      NewEpoch(static_cast<uint32_t>(j.Num_("epoch")));
  }
  else if (type == "signal")
  {
    SignalEvent s;
    s.snr = static_cast<int>(j.Num_("snr", -2));
    s.snrScale = static_cast<int>(j.Num_("snr_scale", 0));
    s.signal = static_cast<int>(j.Num_("signal", -2));
    s.signalScale = static_cast<int>(j.Num_("signal_scale", 0));
    s.ber = static_cast<int>(j.Num_("ber", -2));
    s.unc = static_cast<int>(j.Num_("unc", -2));
    if (m_onSignal)
      m_onSignal(s);
  }
  else if (type == "status")
  {
    StatusEvent s;
    s.epoch = static_cast<uint32_t>(j.Num_("epoch", 0));
    s.status = j.Str_("status");
    s.subscriptionError = j.Str_("subscriptionError");
    s.text = j.Str_("text");
    s.graceTimeout = static_cast<int>(j.Num_("graceTimeout", -1));
    s.progress = j.Get("progress") ? j.Bool_("progress") : true;
    m_statusOn = true;
    {
      std::lock_guard<std::mutex> lk(m_infoMutex);
      m_statusText = s.status + (s.subscriptionError.empty() ? "" : " (" + s.subscriptionError + ")");
    }
    m_tuneProgress = s.progress ? 1 : -1;
    Log(LOG_INFO, "subscription status: " + s.status + (s.subscriptionError.empty() ? "" : " / " + s.subscriptionError) +
                      (s.graceTimeout >= 0 ? ", grace " + std::to_string(s.graceTimeout) + " s" : "") +
                      (s.progress ? " (the server is working on it)" : " (the server gave up)"));
    if (m_onStatus)
      m_onStatus(s);
  }
  else if (type == "descramble")
  {
    DescrambleEvent d;
    d.epoch = static_cast<uint32_t>(j.Num_("epoch", 0));
    d.pid = static_cast<int>(j.Num_("pid", 0));
    d.caid = static_cast<int>(j.Num_("caid", 0));
    d.provid = static_cast<int>(j.Num_("provid", 0));
    d.ecmtime = static_cast<int>(j.Num_("ecmtime", 0));
    d.hops = static_cast<int>(j.Num_("hops", 0));
    d.cardsystem = j.Str_("cardsystem");
    d.reader = j.Str_("reader");
    d.from = j.Str_("from");
    d.protocol = j.Str_("protocol");
    if (m_onDescramble)
      m_onDescramble(d);
  }
  else if (type == "start")
  {
    StartEvent ev;
    ev.epoch = static_cast<uint32_t>(j.Num_("epoch"));
    ev.channel = j.Str_("channel");
    ev.profile = j.Str_("profile");
    if (const Json* v = j.Get("video"))
    {
      ev.videoCodec = v->Str_("codec");
      ev.videoPassthrough = v->Bool_("passthrough");
      ev.videoTranscoded = v->Bool_("transcoded");
      ev.videoMid = v->Str_("mid", "video");
    }
    ParseDataStreams(j, ev);
    m_videoOnMpv = m_mpv && ev.videoCodec == "MPV";
    if (const Json* a = j.Get("audio"))
      ParseAudioJson(*a, ev);
    if (const Json* tr = j.Get("audio_tracks"))
      for (const auto& e : tr->a)
      {
        AudioTrack at;
        at.index = static_cast<int>(e.Num_("index", -1));
        at.codec = e.Str_("codec");
        at.lang = e.Str_("lang");
        at.type = e.Str_("type");
        at.channels = static_cast<int>(e.Num_("channels"));
        ev.audioTracks.push_back(at);
      }
    ev.timeshift = j.Bool_("timeshift");
    if (const Json* rc = j.Get("recording"))
      if (rc->type == Json::Obj)
      {
        ev.recording = true;
        ev.recordingUuid = rc->Str_("uuid");
        ev.recordingTitle = rc->Str_("title");
        ev.recordingDurationMs = static_cast<int64_t>(rc->Num_("duration_ms"));
        ev.timeshift = true; // position / range come as timeshift events (start 0, end duration)
        std::lock_guard<std::mutex> lk(m_infoMutex);
        m_recDurationMs = ev.recordingDurationMs;
      }
    {
      std::lock_guard<std::mutex> lk(m_infoMutex);
      m_audioTracks = ev.audioTracks;
      m_audioIndex = ev.audioIndex;
      m_audioConfig = ev.audioConfig;
      m_audioChannels = ev.audioChannels;
      m_audioRate = ev.audioRate;
      m_subTimeshift = ev.timeshift;
      m_haveTs = false;
      m_tsSpeed = 100;
      m_dataStreams = ev.dataStreams;
    }
 {
      const Json* a = j.Get("audio");
      if (a && a->type == Json::Obj)
        ApplyAudioMeta(ev.audioMid.empty() ? "audio" : ev.audioMid, *a);
    }
    ApplyAnchors(j, true);
    m_audioGen++;
    Log(LOG_INFO, "start: epoch " + std::to_string(ev.epoch) + " channel " + ev.channel + " video " +
                      (ev.videoCodec.empty() ? "none" : ev.videoCodec) + (ev.videoTranscoded ? " (transcoded)" : "") +
                      ", audio " + (ev.audioCodec.empty() ? "none" : ev.audioCodec + " pt " + std::to_string(ev.audioPt) +
                                                                          " ch " + std::to_string(ev.audioChannels) +
                                                                          " lang '" + ev.audioLang + "'" +
                                                                          (ev.audioTranscoded ? " (transcoded)" : " (passthrough)")) +
                      ", " + std::to_string(ev.audioTracks.size()) + " audio tracks, timeshift " +
                      (ev.timeshift ? "yes" : "no"));
    NewEpoch(ev.epoch);
    if (m_onStart)
      m_onStart(ev);
    // the fast-start track (the only one until the renegotiation is through)
    {
      std::vector<AudioStream> one;
      Codec c = CodecOfName(ev.audioCodec);
      if (c != Codec::Unknown)
      {
        AudioStream as;
        as.mid = ev.audioMid.empty() ? "audio" : ev.audioMid;
        as.codec = c;
        as.channels = ev.audioChannels;
        as.sampleRate = (ev.audioRate == 0 || ev.audioRate == 90000) ? 48000 : ev.audioRate;
        as.lang = NormLang(ev.audioLang);
        as.type = ev.audioType;
        as.index = ev.audioIndex;
        one.push_back(as);
      }
      PublishAudioSet(one, "start", true);
    }
  }
  else if (type == "audio")
  {
    StartEvent ev;
    ev.audioEvent = true;
    ev.epoch = static_cast<uint32_t>(j.Num_("epoch"));
    if (const Json* a = j.Get("audio"))
      ParseAudioJson(*a, ev);
    {
      std::lock_guard<std::mutex> lk(m_infoMutex);
      m_audioIndex = ev.audioIndex;
      m_audioConfig = ev.audioConfig;
      m_audioChannels = ev.audioChannels;
      m_audioRate = ev.audioRate;
      ev.audioTracks = m_audioTracks;
      ev.timeshift = m_subTimeshift;
    }
 {
      const Json* a = j.Get("audio");
      if (a && a->type == Json::Obj)
        ApplyAudioMeta(ev.audioMid.empty() ? "audio" : ev.audioMid, *a);
    }
    ApplyAnchors(j, false);
    m_audioGen++;
    Log(LOG_INFO, "audio switched: " + ev.audioCodec + " pt " + std::to_string(ev.audioPt) + " index " +
                      std::to_string(ev.audioIndex) + " lang '" + ev.audioLang + "' ch " +
                      std::to_string(ev.audioChannels));
    if (m_onStart)
      m_onStart(ev);
    // a track of the set changed (format / language): the set is updated, a change of the set is reported
    {
      std::vector<AudioStream> set;
      {
        std::lock_guard<std::mutex> lk(m_setMutex);
        set = m_audioSet;
      }
      const std::string mid = ev.audioMid.empty() ? "audio" : ev.audioMid;
      Codec c = CodecOfName(ev.audioCodec);
      bool found = false;
      for (auto& as : set)
        if (as.mid == mid)
        {
          found = true;
          if (c != Codec::Unknown)
            as.codec = c;
          if (!ev.audioLang.empty())
            as.lang = NormLang(ev.audioLang);
          as.type = ev.audioType;
          as.index = ev.audioIndex;
          if (ev.audioChannels > 0)
            as.channels = ev.audioChannels;
        }
      if (!found && c != Codec::Unknown && !m_renegOn)
      {
        AudioStream as;
        as.mid = mid;
        as.codec = c;
        as.channels = ev.audioChannels;
        as.sampleRate = (ev.audioRate == 0 || ev.audioRate == 90000) ? 48000 : ev.audioRate;
        as.lang = NormLang(ev.audioLang);
        as.type = ev.audioType;
        as.index = ev.audioIndex;
        set.clear(); // without renegotiation: one track at a time
        set.push_back(as);
      }
      if (found || !m_renegOn)
        PublishAudioSet(set, "audio event");
    }
  }
  else if (type == "offer")
  {
    if (!m_renegOn)
      Log(LOG_WARN, "offer of the server ignored (renegotiation was not accepted)");
    else
    {
      {
        std::lock_guard<std::mutex> lk(m_renegMutex);
        m_offers.push_back(j.Str_("sdp"));
      }
      m_renegCv.notify_all();
    }
  }
  else if (type == "timeshift")
  {
    std::lock_guard<std::mutex> lk(m_infoMutex);
    auto ms = [&](const char* k, int64_t& v) -> bool
    {
      const Json* x = j.Get(k);
      if (!x || x->type != Json::Num)
        return false;
      v = static_cast<int64_t>(x->n);
      return true;
    };
    int64_t pos = 0;
    ms("start", m_tsStartMs);
    ms("end", m_tsEndMs);
    ms("shift", m_tsShiftMs);
    m_tsFull = j.Bool_("full");
    m_tsSpeed = static_cast<int>(j.Num_("speed", 100));
    int64_t last = m_lastDts;
    if (ms("pos", pos))
      m_tsPosMs = pos;
    m_tsDtsAtStatus = last == NOPTS ? 0 : last;
    m_haveTs = true;
    Log(LOG_DBG, "timeshift event: buffer " + std::to_string(m_tsStartMs) + ".." + std::to_string(m_tsEndMs) + " ms pos " +
                     std::to_string(m_tsPosMs) + " shift " + std::to_string(m_tsShiftMs) + " speed " + std::to_string(m_tsSpeed));
  }
  else if (type == "seeked")
  {
    std::lock_guard<std::mutex> lk(m_infoMutex);
    m_tsPosMs = static_cast<int64_t>(j.Num_("pos"));
    Log(LOG_INFO, "event seeked: server position " + std::to_string(m_tsPosMs) + " ms");
  }
  else if (type == "timeline")
  {
    TlSeg sg;
    sg.epoch = static_cast<uint32_t>(j.Num_("epoch"));
    sg.fromTl = static_cast<int64_t>(j.Num_("from_tl"));
    sg.pts0 = static_cast<int64_t>(j.Num_("pts0"));
    sg.rate = static_cast<int>(j.Num_("rate", 100));
    sg.dir = static_cast<int>(j.Num_("dir", 1));
    if (sg.rate <= 0)
      sg.rate = 100;
    if (sg.dir == 0)
      sg.dir = 1;
    std::lock_guard<std::mutex> lk(m_infoMutex);
    sg.id = ++m_segCounter;
    m_segs.push_back(sg);
    if (m_segs.size() > 16)
      m_segs.erase(m_segs.begin());
    if (m_awaitSeg && m_awaitReplied)
    {
      // the first frame of the position after the seek: everything on the timeline before it is stale
      m_awaitSeg = false;
      m_dropBeforeTl = sg.fromTl - 3000;
    }
    Log(LOG_INFO, "event timeline: epoch " + std::to_string(sg.epoch) + " from_tl " + std::to_string(sg.fromTl / 90) +
                      " ms, source time at tl 0: " + std::to_string(sg.pts0 / 90) + " ms, rate " + std::to_string(sg.rate) + " dir " +
                      std::to_string(sg.dir) + " (segment " + std::to_string(sg.id) + ")");
  }
  else if (type == "speed")
  {
    int sp = static_cast<int>(j.Num_("speed", 100));
    {
      std::lock_guard<std::mutex> lk(m_infoMutex);
      m_tsSpeed = sp;
    }
    Log(LOG_INFO, "event speed: " + std::to_string(sp));
  }
  else if (type == "stop")
  {
    if (m_onStop)
      m_onStop(j.Str_("reason"));
  }
  else if (type == "eof")
  {
    Log(LOG_INFO, "event eof: end of the recording");
    m_eof = true;
    if (m_onStop)
      m_onStop("eof");
  }
}

void WHEPTransport::NewEpoch(uint32_t epoch)
{
  std::lock_guard<std::mutex> lk(m_mutex);
  if (epoch == m_curEpoch)
    return;
  m_curEpoch = epoch;
  m_epoch = epoch;
  // restart the video at the next keyframe of the new channel
  Track& t = *m_video;
  t.au.clear();
  t.auActive = false;
  t.fuActive = false;
  t.pending.clear();
  m_waitKey = true;
  t.keyWaitSince = NowUs();
  m_video->loggedFirst = false;
  for (auto& a : m_audioTrks)
    a->loggedFirst = false;
  if (m_mpv)
  {
    m_mpv->au.clear();
    m_mpv->auActive = false;
    m_mpv->pending.clear();
    m_mpv->loggedFirst = false;
  }
  if (m_mp2t)
  {
    m_mp2t->loggedFirst = false;
    if (m_data)
      m_data->Reset();
    m_dataPending.clear();
  }
}

std::vector<WHEPTransport::Track*> WHEPTransport::AllTracks()
{
  std::vector<Track*> v{m_video.get()};
  if (m_mpv)
    v.push_back(m_mpv.get());
  if (m_mp2t)
    v.push_back(m_mp2t.get());
  for (auto& a : m_audioTrks)
    v.push_back(a.get());
  return v;
}

WHEPTransport::Track* WHEPTransport::AudioTrackByMid(const std::string& mid)
{
  for (auto& a : m_audioTrks)
    if (a->mid == mid)
      return a.get();
  return nullptr;
}

bool WHEPTransport::Tune(const std::string& channel, const std::string& profile, std::string& error,
                         int timeoutMs, bool* prepared, bool wantTimeshift, bool* sameEpoch)
{
  if (sameEpoch)
    *sameEpoch = false;
  const uint32_t prevEpoch = m_epoch;
  bool prevWaitKey;
  std::string f = "\"channel\":" + JsonEscape(channel);
  if (wantTimeshift)
    f += ",\"timeshift\":true";
  if (!profile.empty())
    f += ",\"profile\":" + JsonEscape(profile);
  Json reply;
  m_tuned = true;
  ResetTuneProgress();
  int64_t prevKeyWait;
  {
    std::lock_guard<std::mutex> lk(m_mutex);
    prevWaitKey = m_waitKey;
    prevKeyWait = m_video->keyWaitSince;
    m_waitKey = true;
    m_video->keyWaitSince = NowUs();
  }
  bool ok = Request("tune", f, reply, error, timeoutMs);
  if (ok && wantTimeshift && reply.Get("epoch") && static_cast<uint32_t>(reply.Num_("epoch")) == prevEpoch && prevEpoch != 0)
  {
    // The channel plays already with a timeshift buffer: the server keeps the subscription (same epoch,
    // no start event, the media goes on). Nothing to wait for.
    {
      std::lock_guard<std::mutex> lk(m_mutex);
      m_waitKey = prevWaitKey;
      m_video->keyWaitSince = prevKeyWait;
    }
    {
      std::lock_guard<std::mutex> lk(m_infoMutex);
      m_subTimeshift = true;
    }
    if (sameEpoch)
      *sameEpoch = true;
    Log(LOG_INFO, "tune with timeshift: the subscription goes on (same epoch " + std::to_string(prevEpoch) + ")");
  }
  if (prepared)
    *prepared = ok && reply.Bool_("prepared");
  return ok;
}

void WHEPTransport::Prepare(const std::vector<std::string>& channels)
{
  if (!m_open)
    return; // (an empty list withdraws the prepared channels)
  std::string f = "\"channels\":[";
  for (size_t i = 0; i < channels.size() && i < 2; i++)
    f += (i ? "," : "") + JsonEscape(channels[i]);
  f += "]";
  SendNoWait("prepare", f);
}

bool WHEPTransport::Ping(int timeoutMs)
{
  Json reply;
  std::string err;
  if (Request("ping", "", reply, err, timeoutMs))
    return true;
  // an error reply (unknown request) is an answer too
  return err != "timeout" && err != "control channel closed" && m_open;
}

void WHEPTransport::Stop()
{
  if (m_open)
    SendNoWait("stop", "");
}

void WHEPTransport::Close()
{
  if (m_closing.exchange(true))
    return;
  bool wasOpen = m_open.exchange(false);
  m_abortHttp = true; // a PATCH / POST of a helper thread ends at once (the session DELETE below is separate)
  {
    std::lock_guard<std::mutex> lk(m_ctlMutex); // a Request() / Open() waiter cannot miss m_closing
  }
  m_ctlCv.notify_all();
  {
    std::lock_guard<std::mutex> lk(m_workMutex);
    m_stopWorker = true;
  }
  m_workCv.notify_all();
  if (m_worker.joinable())
    m_worker.join();
  {
    std::lock_guard<std::mutex> lk(m_renegMutex);
    m_stopReneg = true;
  }
  m_renegCv.notify_all();
  if (m_renegThread.joinable())
    m_renegThread.join();
  m_renegOn = false;
  {
    std::lock_guard<std::mutex> lk(m_trickleMutex);
    m_stopTrickle = true;
  }
  m_trickleCv.notify_all();
  if (m_trickleThread.joinable())
    m_trickleThread.join();
  // RFC 9725 4.2: the client DELETEs the session resource when it is done (also when the connection never came up)
  // (short timeout, the cached ticket only: Close() must not hang on a lost network; the server expires the session)
  m_abortHttp = false;
  if (!m_sessionPath.empty() && (wasOpen || m_cfg.generic))
  {
    int status = 0;
    std::string resp, err;
    std::map<std::string, std::string> hdr;
    const int savedTimeout = m_cfg.httpTimeoutMs;
    m_cfg.httpTimeoutMs = std::min(savedTimeout, 400);
    m_deleteDeadlineUs = NowUs() + 450000; // bounds all attempts (ticket, Digest challenge) via m_cancelFn
    AuthExchange("DELETE", m_sessionPath, "", "", status, resp, hdr, err);
    m_deleteDeadlineUs = 0;
    m_cfg.httpTimeoutMs = savedTimeout;
    Log(LOG_DBG, "DELETE session -> " + std::to_string(status));
  }
  m_sessionPath.clear();
  // The callbacks are removed first; the objects the Kodi thread may still be using (data channel, peer connection,
  // tracks) are not reset here but released with the transport (copies of the shared pointers are taken under
  // m_ptrMutex by their users)
  std::shared_ptr<rtc::PeerConnection> pc;
  std::shared_ptr<rtc::DataChannel> dc;
  {
    std::lock_guard<std::mutex> plk(m_ptrMutex);
    pc = m_pc;
    dc = m_dc;
  }
  try
  {
    if (pc)
    {
      pc->onTrack(nullptr);
      pc->onStateChange(nullptr);
      pc->onGatheringStateChange(nullptr);
      pc->onLocalCandidate(nullptr);
    }
    if (m_video->track)
      m_video->track->onMessage(nullptr);
    if (m_mpv && m_mpv->track)
      m_mpv->track->onMessage(nullptr);
    if (m_mp2t && m_mp2t->track)
      m_mp2t->track->onMessage(nullptr);
    for (auto& a : m_audioTrks)
      if (a->track)
        a->track->onMessage(nullptr);
    if (dc)
    {
      dc->onMessage(nullptr);
      dc->onOpen(nullptr);
      dc->onClosed(nullptr);
    }
    if (pc)
      pc->close();
  }
  catch (...)
  {
  }
  m_rtcAudio.clear();
  {
    std::lock_guard<std::mutex> lk(g_logMutex);
    g_logCb = nullptr;
  }
}

VideoInfo WHEPTransport::GetVideoInfo()
{
  std::lock_guard<std::mutex> lk(m_mutex);
  return m_videoInfo;
}

Stats WHEPTransport::GetStats()
{
  std::lock_guard<std::mutex> lk(m_mutex);
  return m_stats;
}

// ---------------------------------------------------------------- RTP receive path

void WHEPTransport::SendNack(Track& t, const std::vector<uint32_t>& seqs)
{
  if (seqs.empty() || !t.haveSsrc || !t.track)
    return;
  std::vector<uint8_t> pkt = {0x81, 205, 0, 0};
  auto put32 = [&](uint32_t v)
  {
    pkt.push_back(static_cast<uint8_t>(v >> 24));
    pkt.push_back(static_cast<uint8_t>(v >> 16));
    pkt.push_back(static_cast<uint8_t>(v >> 8));
    pkt.push_back(static_cast<uint8_t>(v));
  };
  put32(0x74766863); // our (receiver) ssrc
  put32(t.ssrc);
  size_t i = 0, fci = 0;
  while (i < seqs.size() && fci < 16)
  {
    uint16_t pid = static_cast<uint16_t>(seqs[i]);
    uint16_t blp = 0;
    size_t j = i + 1;
    while (j < seqs.size())
    {
      uint16_t d = static_cast<uint16_t>(seqs[j] - pid);
      if (d < 1 || d > 16)
        break;
      blp |= static_cast<uint16_t>(1u << (d - 1));
      j++;
    }
    pkt.push_back(pid >> 8);
    pkt.push_back(pid & 0xff);
    pkt.push_back(blp >> 8);
    pkt.push_back(blp & 0xff);
    fci++;
    i = j;
  }
  size_t words = pkt.size() / 4 - 1;
  pkt[2] = static_cast<uint8_t>(words >> 8);
  pkt[3] = static_cast<uint8_t>(words);
  try
  {
    if (t.rr)
      t.rr->SendRaw(pkt);
  }
  catch (...)
  {
  }
}

void WHEPTransport::RequestKeyframe(Track& t, bool direct)
{
  if (m_cfg.generic && !direct)
  {
    SendPli(t);
    return;
  }
  try
  {
    if (t.track)
      t.track->requestKeyframe();
  }
  catch (...)
  {
  }
}

void WHEPTransport::OnRtp(Track& t, const uint8_t* d, size_t len)
{
  if (m_closing || len < 12 || (d[0] >> 6) != 2)
    return;
  uint8_t pt = d[1] & 0x7f;
  if (pt >= 72 && pt <= 76) // RTCP that slipped through
    return;
  RtpPacket p;
  p.pt = pt;
  p.marker = (d[1] & 0x80) != 0;
  p.seq = static_cast<uint16_t>((d[2] << 8) | d[3]);
  p.ts = (static_cast<uint32_t>(d[4]) << 24) | (static_cast<uint32_t>(d[5]) << 16) | (d[6] << 8) | d[7];
  uint32_t ssrc = (static_cast<uint32_t>(d[8]) << 24) | (static_cast<uint32_t>(d[9]) << 16) | (d[10] << 8) | d[11];
  size_t hl = 12 + 4 * static_cast<size_t>(d[0] & 0x0f);
  if (hl > len)
    return;
  if (d[0] & 0x10)
  {
    if (hl + 4 > len)
      return;
    uint16_t prof = static_cast<uint16_t>((d[hl] << 8) | d[hl + 1]);
    size_t el = 4 * static_cast<size_t>((d[hl + 2] << 8) | d[hl + 3]);
    if (hl + 4 + el > len)
      return;
    if (prof == 0xBEDE && m_ptsExtId > 0 && t.type == StreamType::Video)
    {
      size_t q = hl + 4, e = q + el;
      while (q < e)
      {
        if (d[q] == 0)
        {
          q++;
          continue;
        }
        int id = d[q] >> 4, l = (d[q] & 15) + 1;
        if (q + 1 + static_cast<size_t>(l) > e)
          break;
        if (id == m_ptsExtId && l == 3)
        {
          int32_t v = (d[q + 1] << 16) | (d[q + 2] << 8) | d[q + 3];
          if (v & 0x800000)
            v -= 0x1000000;
          p.hasPtsOff = true;
          p.ptsOff = v;
        }
        q += 1 + static_cast<size_t>(l);
      }
    }
    hl += 4 + el;
  }
  size_t padding = (d[0] & 0x20) ? d[len - 1] : 0;
  if (hl + padding > len)
    return;
  p.payload.assign(d + hl, d + len - padding);
  p.arrival = NowUs();
  if (!t.loggedRx)
  {
    t.loggedRx = true;
    Log(LOG_DBG, std::string("first RTP packet on ") + (t.type == StreamType::Video ? "video" : "audio") + ": pt " + std::to_string(pt) + " ssrc " + std::to_string(ssrc) + " seq " + std::to_string(p.seq));
  }
  m_lastRtpUs = p.arrival;

  OutBox out;
  bool bwe = false, gap = false;
  {
    std::lock_guard<std::mutex> lk(m_mutex);
    int64_t now = p.arrival;
    if (AcceptRtp(t, ssrc, p, out, now))
    {
      bwe = &t == m_video.get() && (m_twccId > 0 || m_rembOn);
      if (m_cfg.simulateLoss > 0 &&
          (t.simBurstLeft > 0 || std::uniform_real_distribution<double>(0, 1)(m_rng) < m_cfg.simulateLoss))
      {
        if (t.simBurstLeft > 0)
          t.simBurstLeft--;
        else if (m_cfg.simulateBurst > 1)
          t.simBurstLeft = m_cfg.simulateBurst - 1;
        t.st->simDropped++;
        t.st->rtpPackets++;
        if (t.simStash.size() > 1024)
          t.simStash.erase(t.simStash.begin());
        t.simStash[p.seq] = std::move(p);
      }
      else if (m_cfg.simulateReorder > 0 && !t.held &&
               std::uniform_real_distribution<double>(0, 1)(m_rng) < m_cfg.simulateReorder)
      {
        t.st->simReordered++;
        t.held.reset(new RtpPacket(std::move(p)));
      }
      else
      {
        PushRtp(t, std::move(p), out, now);
        if (t.held)
        {
          std::unique_ptr<RtpPacket> h = std::move(t.held);
          PushRtp(t, std::move(*h), out, now);
        }
      }
      gap = !t.buf.empty() || t.held || !t.pending.empty() || !out.nackV.empty();
    }
  }
  if (bwe)
    BweOnPacket(d, len, ssrc, NowUs());
  if (gap)
  {
    std::lock_guard<std::mutex> lk(m_workMutex);
    m_workKick = true;
    m_workCv.notify_one();
  }
  FlushOut(out);
}

// SSRC lock and RFC 3550 A.1 style resynchronisation (caller holds m_mutex). The first packet of a payload type of the
// answer locks the SSRC (RTX, FEC, ... never do). Another SSRC, or a jump of the sequence number by more than
// MAX_DROPOUT, is dropped until kProbation packets with consecutive sequence numbers confirm a restarted source; then the
// track restarts on it.
bool WHEPTransport::AcceptRtp(Track& t, uint32_t ssrc, RtpPacket& p, OutBox& out, int64_t now)
{
  static const int kProbation = 3;
  static const int kMaxDropout = 3000;
  bool ptOk = true;
  if (&t == m_video.get())
    ptOk = m_videoPts.empty() || m_videoPts.count(p.pt);
  else if (t.type == StreamType::Audio)
    ptOk = m_audioPts.empty() || m_audioPts.count(p.pt);
  if (!t.haveSsrc)
  {
    if (!ptOk)
      return false;
    t.ssrc = ssrc;
    t.haveSsrc = true;
    return true;
  }
  const bool same = ssrc == t.ssrc;
  if (same)
  {
    if (!t.started)
      return true;
    int16_t dd = static_cast<int16_t>(p.seq - static_cast<uint16_t>(t.highExt));
    if (dd <= kMaxDropout && dd >= -kMaxDropout)
    {
      t.badCount = 0;
      return true;
    }
    if (t.badCount > 0 && p.seq == static_cast<uint16_t>(t.badSeq + 1))
      t.badCount++;
    else
      t.badCount = 1;
    t.badSeq = p.seq;
    if (t.badCount < kProbation)
      return false;
  }
  else
  {
    if (!ptOk)
      return false;
    if (t.candCount > 0 && t.candSsrc == ssrc && p.seq == static_cast<uint16_t>(t.candSeq + 1))
      t.candCount++;
    else
    {
      t.candSsrc = ssrc;
      t.candCount = 1;
    }
    t.candSeq = p.seq;
    if (t.candCount < kProbation)
      return false;
  }
  // restart on this source
  Log(LOG_WARN, std::string(t.type == StreamType::Video ? "video" : "audio") + (same ? " sequence number jump" : " new SSRC") +
                    ": resynchronizing on a restarted stream (ssrc " + std::to_string(ssrc) + ", seq " + std::to_string(p.seq) + ")");
  t.ssrc = ssrc;
  t.started = false;
  t.buf.clear();
  t.nacks.clear();
  t.givenUp.clear();
  t.gapSince = 0;
  t.lastNack = 0;
  t.held.reset();
  t.simStash.clear();
  t.simDue.clear();
  t.jHave = false;
  t.disc = true;
  t.badCount = t.candCount = 0;
  if (t.haveTs && t.clock > 0)
  {
    // a restarted sender usually starts a new RTP timestamp base: keep the media time continuous
    int32_t dts = static_cast<int32_t>(p.ts - t.lastTs);
    if (std::llabs(static_cast<int64_t>(dts)) > 5LL * t.clock)
    {
      t.firstTs += p.ts - t.lastTs;
      t.lastTs = p.ts;
    }
  }
  t.abuf.clear();
  t.abufOk = false;
  if (&t == m_video.get())
  {
    t.au.clear();
    t.auActive = false;
    t.fuActive = false;
    t.obuFragActive = false;
    m_waitKey = true;
    t.keyWaitSince = now;
    t.st->pliSent++;
    out.pli = true;
  }
  return true;
}

void WHEPTransport::FlushOut(OutBox& out)
{
  if (m_closing)
    return;
  SendNack(*m_video, out.nackV);
  for (auto& n : out.nackA)
    SendNack(*static_cast<Track*>(n.first), n.second);
  if (out.pli)
    RequestKeyframe(*m_video);
}

// one compact line per minute (info level), also useful on the device
void WHEPTransport::LogStats(int64_t now)
{
  if (!m_lastStatsUs)
  {
    m_lastStatsUs = now;
    return;
  }
  if (now - m_lastStatsUs < 60000000)
    return;
  m_lastStatsUs = now;
  auto line = [](const char* n, const StreamStats& c, const StreamStats& p)
  {
    char b[256];
    snprintf(b, sizeof(b),
             " %s: rx %" PRIu64 " lost %" PRIu64 " recovered(nack) %" PRIu64 " reordered %" PRIu64 " dup %" PRIu64
             " late %" PRIu64 " nack-sent %" PRIu64 " drop-units %" PRIu64 " pli %" PRIu64 " jitter-buf %d ms (p99 jitter %d ms);",
             n, c.rtpPackets - p.rtpPackets, c.lost - p.lost, c.retransmitsReceived - p.retransmitsReceived,
             c.reorderedRecovered - p.reorderedRecovered, c.dups - p.dups, c.lateDropped - p.lateDropped,
             c.nackSent - p.nackSent, c.droppedUnits - p.droppedUnits, c.pliSent - p.pliSent, c.waitMs, c.jitterMs);
    return std::string(b);
  };
  Log(LOG_INFO, "rx stats (last 60 s):" + line("video", m_stats.video, m_prevStats.video) +
                    line("audio", m_stats.audio, m_prevStats.audio));
  m_prevStats = m_stats;
}

// the extension of an RTP packet of the video track: record its arrival for the transport-cc feedback; without
// transport-cc count what arrives for the REMB estimate
void WHEPTransport::BweOnPacket(const uint8_t* d, size_t len, uint32_t ssrc, int64_t arrivalUs)
{
  std::lock_guard<std::mutex> lk(m_bweMutex);
  if (m_twccId > 0)
  {
    const uint8_t* v = nullptr;
    if (whep_rtp_ext(d, len, m_twccId, &v) == 2)
    {
      if (!m_twcc)
      {
        m_twcc = std::shared_ptr<void>(new whep_twcc_rx_t, [](void* q) { delete static_cast<whep_twcc_rx_t*>(q); });
        whep_twcc_rx_init(static_cast<whep_twcc_rx_t*>(m_twcc.get()), 0x74766863u, ssrc);
      }
      whep_twcc_rx_packet(static_cast<whep_twcc_rx_t*>(m_twcc.get()), static_cast<uint16_t>((v[0] << 8) | v[1]), arrivalUs);
    }
    return;
  }
  uint16_t seq = static_cast<uint16_t>((d[2] << 8) | d[3]);
  if (m_rxHighExt < 0)
    m_rxHighExt = m_rxWinBase = seq;
  else
  {
    int16_t dd = static_cast<int16_t>(seq - static_cast<uint16_t>(m_rxHighExt));
    if (dd > 0)
      m_rxHighExt += dd;
  }
  m_rxWinBytes += len;
  m_rxWinPackets++;
}

// feedback to the server: transport-cc every 50 ms; REMB once a second (rate of what arrived, +15 % while nothing is
// lost, with loss above 2 % -15 % but not above the rate that arrived, never below the rate of arrival of the last second times 0.85)
void WHEPTransport::BweTick(int64_t now)
{
  if (m_twccId <= 0 && !m_rembOn)
    return;
  if (!m_video || !m_video->rr || !m_video->haveSsrc)
    return;
  std::vector<uint8_t> pkt;
  {
    std::lock_guard<std::mutex> lk(m_bweMutex);
    if (m_twccId > 0)
    {
      if (!m_twcc || now - m_twccLastUs < 50000)
        return;
      m_twccLastUs = now;
      uint8_t buf[1400];
      size_t n = whep_twcc_rx_feedback(static_cast<whep_twcc_rx_t*>(m_twcc.get()), buf, sizeof(buf));
      if (!n)
        return;
      pkt.assign(buf, buf + n);
      m_twccFeedbacks++;
    }
    else
    {
      if (!m_rembLastUs)
      {
        m_rembLastUs = now;
        return;
      }
      if (now - m_rembLastUs < 1000000 || m_rxWinPackets < 10)
        return;
      double secs = double(now - m_rembLastUs) / 1e6, rate = double(m_rxWinBytes) * 8 / secs;
      double expected = double(m_rxHighExt - m_rxWinBase), loss = expected > 0 ? 1.0 - double(m_rxWinPackets) / expected : 0;
      if (loss < 0)
        loss = 0;
      if (m_rembBps <= 0)
        m_rembBps = std::max(rate * 1.5, 1000000.0);
      else if (loss > 0.02)
        m_rembBps = std::max(std::min(m_rembBps * 0.85, rate * 0.95), 100000.0);
      else
        m_rembBps = std::min(m_rembBps * 1.15, 100e6);
      double lo = rate * 0.85;
      if (m_rembBps < lo)
        m_rembBps = lo;
      m_rembLastUs = now;
      m_rxWinBytes = 0;
      m_rxWinPackets = 0;
      m_rxWinBase = m_rxHighExt;
      uint32_t br = static_cast<uint32_t>(m_rembBps), mant = br;
      int exp = 0;
      while (mant >= (1u << 18))
      {
        mant >>= 1;
        exp++;
      }
      uint32_t media = m_video->ssrc;
      pkt = {0x8f, 206, 0, 5, 0x74, 0x76, 0x68, 0x63, 0, 0, 0, 0, 'R', 'E', 'M', 'B', 1,
             static_cast<uint8_t>((exp << 2) | (mant >> 16)), static_cast<uint8_t>(mant >> 8),
             static_cast<uint8_t>(mant), static_cast<uint8_t>(media >> 24), static_cast<uint8_t>(media >> 16),
             static_cast<uint8_t>(media >> 8), static_cast<uint8_t>(media)};
      m_rembSent++;
    }
  }
  try
  {
    m_video->rr->SendRaw(pkt);
  }
  catch (...)
  {
  }
}

void WHEPTransport::WorkerLoop()
{
  // 2 ms while something is in flight (a gap, queued units, a held packet), else 25 ms; OnRtp kicks the worker when a
  // gap opens. (A fixed 2 ms tick is 500 wake-ups a second on an idle Fire TV.)
  int waitMs = 2;
  for (;;)
  {
    {
      std::unique_lock<std::mutex> lk(m_workMutex);
      m_workCv.wait_for(lk, std::chrono::milliseconds(waitMs), [this] { return m_stopWorker || m_workKick; });
      m_workKick = false;
      if (m_stopWorker)
        break;
    }
    OutBox out;
    BweTick(NowUs());
    {
      std::lock_guard<std::mutex> lk(m_mutex);
      int64_t now = NowUs();
      LogStats(now);
      TrySrSwitch(now);
      for (Track* t : AllTracks())
      {
        // a new sender report: re-sync the time base if it moved by more than 20 ms
        if (t->haveSync && t->rr && now - t->lastResyncCheck > 500000)
        {
          t->lastResyncCheck = now;
          auto sy = t->rr->getSyncTimestamps();
          if (sy.ntpTimestamp != 0 && m_syncDom == 1 && std::string(t->syncSrc) == "arrival (NO SR)")
          {
            // the first sender report came late: the shared wall clock replaces the arrival time base (once); the
            // track already is in the SR domain (placed with the offset of its peer), so d is a real skew
            int64_t ntpUs = static_cast<int64_t>(sy.ntpTimestamp >> 32) * 1000000 +
                            static_cast<int64_t>(((sy.ntpTimestamp & 0xffffffffull) * 1000000) >> 32);
            int32_t dts = static_cast<int32_t>(t->firstTs - static_cast<uint32_t>(sy.rtpTimestamp));
            int64_t t0 = ntpUs + static_cast<int64_t>(dts) * 1000000 / t->clock + m_domOff;
            int64_t d = t0 - t->t0us;
            if (std::llabs(d) < kSrPlausibleUs)
            {
              Log(LOG_INFO, std::string(t->type == StreamType::Video ? "video" : "audio") +
                                " time base moved to the RTCP sender report by " + std::to_string(d / 1000) + " ms");
              t->t0us = t0;
              t->syncSrc = "RTCP SR";
              t->lastSrNtp = sy.ntpTimestamp;
            }
          }
          else if (sy.ntpTimestamp != 0 && std::string(t->syncSrc) == "RTCP SR" && sy.ntpTimestamp != t->lastSrNtp)
          {
            t->lastSrNtp = sy.ntpTimestamp;
            int64_t ntpUs = static_cast<int64_t>(sy.ntpTimestamp >> 32) * 1000000 +
                            static_cast<int64_t>(((sy.ntpTimestamp & 0xffffffffull) * 1000000) >> 32);
            int32_t dts = static_cast<int32_t>(t->firstTs - static_cast<uint32_t>(sy.rtpTimestamp));
            int64_t t0 = ntpUs + static_cast<int64_t>(dts) * 1000000 / t->clock + m_domOff;
            int64_t d = t0 - t->t0us;
            // only a shift that two consecutive reports agree on (a single SR is noisy: it carries the
            // time of sending of the last packet)
            if (std::llabs(d) > 20000 && std::llabs(d) < 500000)
            {
              if (t->resyncCand != 0 && std::llabs(d - t->resyncCand) < 15000)
              {
                Log(LOG_INFO, std::string(t->type == StreamType::Video ? "video" : "audio") +
                                  " time base re-synchronized by " + std::to_string(d / 1000) + " ms (RTCP SR)");
                t->t0us = t0;
                t->resyncCand = 0;
              }
              else
                t->resyncCand = d;
            }
            else
              t->resyncCand = 0;
          }
        }
        if (t->held && now - t->held->arrival > int64_t(m_cfg.simulateReorderMs) * 1000)
        {
          std::unique_ptr<RtpPacket> h = std::move(t->held);
          PushRtp(*t, std::move(*h), out, now);
        }
        for (size_t i = 0; i < t->simDue.size();)
        {
          if (t->simDue[i].first <= now)
          {
            RtpPacket rp = std::move(t->simDue[i].second);
            t->simDue.erase(t->simDue.begin() + static_cast<long>(i));
            PushRtp(*t, std::move(rp), out, now);
          }
          else
            i++;
        }
        if (t->started)
          DrainTrack(*t, out, now);
        if (!t->pending.empty() && Ready(*t, now))
          DrainPending(*t, now);
      }
      FlushData(now);
      bool busy = !m_dataPending.empty();
      for (Track* t : AllTracks())
        if (!t->buf.empty() || t->held || !t->simDue.empty() || !t->pending.empty() || !t->nacks.empty())
          busy = true;
      waitMs = busy ? 2 : 25;
      Track& v = *m_video;
      if (m_waitKey && !m_videoOnMpv && v.keyWaitSince && now - v.keyWaitSince > 300000 && now - v.lastPli >= 500000 && v.started)
      {
        v.lastPli = now;
        v.st->pliSent++;
        out.pli = true;
      }
    }
    FlushOut(out);
  }
}

void WHEPTransport::PushRtp(Track& t, RtpPacket&& p, OutBox& out, int64_t now)
{
  StreamStats& st = *t.st;
  st.rtpPackets++;
  st.rtpBytes += p.payload.size();
  // jitter: only in-order packets, one sample per RTP timestamp (a video frame arrives in several packets)
  if (t.jHave && p.seq == t.jNextSeq)
  {
    if (p.ts != t.jLastTs)
    {
      t.jTsExt += static_cast<int32_t>(p.ts - t.jLastTs);
      t.jLastTs = p.ts;
      const int64_t transit = now - t.jTsExt * 1000000 / std::max(1, t.clock);
      const int64_t d = std::llabs(transit - t.jPrevTransit);
      t.jPrevTransit = transit;
      t.jSamples.push_back(static_cast<int32_t>(std::min<int64_t>(d, 2000000)));
      if (t.jSamples.size() >= 400)
        UpdateJitterWait(t);
    }
    t.jNextSeq = static_cast<uint16_t>(p.seq + 1);
  }
  else
  {
    t.jHave = true;
    t.jLastTs = p.ts;
    t.jTsExt = 0;
    t.jPrevTransit = now;
    t.jSamples.clear();
    t.jNextSeq = static_cast<uint16_t>(p.seq + 1);
  }
  if (!t.firstArrival)
    t.firstArrival = now;
  if (&t == m_video.get() && !m_video->keyWaitSince)
    m_video->keyWaitSince = now;
  if (m_cfg.generic && t.type == StreamType::Video && !t.firstPli && m_waitKey)
  {
    // a generic server sends its keyframes when it wants to: ask for one as soon as the media flows
    t.firstPli = true;
    t.lastPli = now;
    st.pliSent++;
    out.pli = true;
  }
  int64_t ext;
  if (!t.started)
  {
    t.started = true;
    ext = (int64_t(16) << 16) + p.seq;
    t.highExt = t.nextExt = ext;
  }
  else
  {
    int16_t dd = static_cast<int16_t>(p.seq - static_cast<uint16_t>(t.highExt));
    ext = t.highExt + dd;
    if (ext > t.highExt)
      t.highExt = ext;
  }
  if (ext < t.nextExt || t.buf.count(ext))
  {
    if (t.givenUp.erase(ext))
    {
      // it came after the gap was skipped: the reorder buffer was too short
      st.lateDropped++;
      t.waitUs = std::min<int64_t>(t.waitUs + 20000, int64_t(m_cfg.reorderMaxMs) * 1000);
    }
    else
      st.dups++;
    st.late = st.dups + st.lateDropped;
    return;
  }
  auto nit = t.nacks.find(ext);
  if (nit != t.nacks.end())
  {
    st.retransmitsReceived++;
    int64_t rtt = now - nit->second.last;
    if (rtt > 0 && rtt < 1000000)
      t.rttUs = (t.rttUs * 7 + rtt) / 8;
    t.nacks.erase(nit);
  }
  else if (ext != t.nextExt)
  {
    // arrives ahead of order: a gap opens
  }
  else if (!t.buf.empty())
  {
    st.reorderedRecovered++;
    if (t.gapSince && now - t.gapSince > t.waitUs * 3 / 4) // nearly too late: wait longer next time
      t.waitUs = std::min<int64_t>(t.waitUs + 10000, int64_t(m_cfg.reorderMaxMs) * 1000);
  }
  t.buf.emplace(ext, std::move(p));
  DrainTrack(t, out, now);
}

// The reorder buffer has to cover what a retransmission costs (first NACK delay + round trip) plus the
// arrival jitter, otherwise a gap is given up while its packet is still on the way. The jitter is the p99 of
// the transit time changes of a window of packets; the wait follows it up at once and down slowly.
void WHEPTransport::UpdateJitterWait(Track& t)
{
  auto& v = t.jSamples;
  const size_t k = std::min(v.size() - 1, v.size() * 99 / 100);
  std::nth_element(v.begin(), v.begin() + static_cast<std::ptrdiff_t>(k), v.end());
  const int64_t p99 = v[k];
  v.clear();
  int64_t target = int64_t(m_cfg.nackDelayMs) * 1000 + t.rttUs + p99;
  target = std::min<int64_t>(std::max<int64_t>(target, int64_t(m_cfg.reorderWaitMs) * 1000),
                             int64_t(m_cfg.reorderMaxMs) * 1000);
  t.dynMinUs = target > t.dynMinUs ? target : t.dynMinUs - (t.dynMinUs - target) / 8;
  t.st->jitterMs = static_cast<int>(p99 / 1000);
}

void WHEPTransport::DrainTrack(Track& t, OutBox& out, int64_t now)
{
  StreamStats& st = *t.st;
  const int64_t minWait = std::min<int64_t>(std::max<int64_t>(int64_t(m_cfg.reorderWaitMs) * 1000, t.dynMinUs),
                                            int64_t(m_cfg.reorderMaxMs) * 1000);
  if (t.waitUs < minWait)
    t.waitUs = minWait;
  for (;;)
  {
    while (!t.buf.empty() && t.buf.begin()->first == t.nextExt)
    {
      auto it = t.buf.begin();
      RtpPacket pk = std::move(it->second);
      t.buf.erase(it);
      t.nextExt++;
      t.gapSince = 0;
      bool disc = t.disc;
      t.disc = false;
      if ((++t.delivered & 255) == 0 && t.waitUs > minWait) // shrink slowly
        t.waitUs = std::max(minWait, t.waitUs - 2000);
      DeliverRtp(t, std::move(pk), disc, out, now);
    }
    st.waitMs = static_cast<int>(t.waitUs / 1000);
    if (t.buf.empty())
    {
      t.gapSince = 0;
      break;
    }
    int64_t first = t.buf.begin()->first;
    int64_t missing = first - t.nextExt;
    if (!t.gapSince)
    {
      t.gapSince = now;
      t.lastNack = 0;
    }
    const int64_t age = now - t.gapSince;
    bool giveUp = missing > 2000 || t.buf.size() > 1000 || age >= t.waitUs;
    if (!giveUp)
    {
      // NACK only after the reordering window, each number at most twice, the second try after a
      // retransmit timeout (round trip + 20 ms)
      if (m_cfg.sendNack && age >= int64_t(m_cfg.nackDelayMs) * 1000)
      {
        const int64_t rto = t.rttUs + 20000;
        std::vector<uint32_t>* vp = &out.nackV;
        if (&t != m_video.get())
        {
          for (auto& n : out.nackA)
            if (n.first == &t)
              vp = &n.second;
          if (vp == &out.nackV)
          {
            out.nackA.emplace_back(&t, std::vector<uint32_t>());
            vp = &out.nackA.back().second;
          }
        }
        auto& v = *vp;
        for (int64_t e = t.nextExt; e < first && e < t.nextExt + 64; e++)
        {
          auto nit = t.nacks.find(e);
          if (nit != t.nacks.end() && (nit->second.tries >= 2 || now - nit->second.last < rto))
            continue;
          Track::NackState& ns = t.nacks[e];
          ns.tries++;
          ns.last = now;
          v.push_back(static_cast<uint16_t>(e));
          st.nackSent++;
          auto sit = t.simStash.find(static_cast<uint16_t>(e));
          if (sit != t.simStash.end() &&
              std::uniform_real_distribution<double>(0, 1)(m_rng) >= m_cfg.simulateLoss)
          {
            t.simDue.emplace_back(now + 8000, std::move(sit->second)); // 8 ms "round trip"
            t.simStash.erase(sit);
          }
        }
      }
      break;
    }
    st.lost += static_cast<uint64_t>(missing);
    for (int64_t e = t.nextExt; e < first && t.givenUp.size() < 4096; e++)
      t.givenUp.insert(e);
    while (t.givenUp.size() > 512)
      t.givenUp.erase(t.givenUp.begin());
    t.nextExt = first;
    t.disc = true;
    t.gapSince = 0;
    t.nacks.erase(t.nacks.begin(), t.nacks.lower_bound(first));
  }
}

void WHEPTransport::DeliverRtp(Track& t, RtpPacket&& p, bool disc, OutBox& out, int64_t now)
{
  if (t.type == StreamType::Audio && p.pt != t.curPt)
  {
    if (!m_audioPts.count(p.pt))
      return; // not a payload type of the answer
    SetAudioPt(t, p.pt);
  }
  if (&t == m_video.get() && !m_videoPts.empty())
  {
    auto vit = m_videoPts.find(p.pt);
    if (vit == m_videoPts.end())
      return; // not a payload type of the answer (RTX, RED, FEC, ...)
    if (vit->second.codec != t.codec)
    {
      // the server changed the codec in the middle of the stream: start over at the next keyframe
      Log(LOG_INFO, "video payload type " + std::to_string(p.pt) + ": codec changed");
      t.codec = vit->second.codec;
      t.auActive = false;
      t.fuActive = false;
      t.obuFragActive = false;
      m_videoInfo = VideoInfo();
      m_waitKey = true;
      t.keyWaitSince = now;
    }
  }
  // unwrapped RTP time
  int64_t ext;
  if (!t.haveTs)
  {
    t.haveTs = true;
    t.firstTs = t.lastTs = p.ts;
    t.extTs = 0;
  }
  else
  {
    t.extTs += static_cast<int32_t>(p.ts - t.lastTs);
    t.lastTs = p.ts;
  }
  ext = t.extTs;
  if (t.dropAu)
  {
    if (p.ts == t.dropTs)
      return; // the rest of an access unit which was dropped for its size
    t.dropAu = false;
  }
  if (&t == m_mpv.get())
  {
    DepacketizeMpv(t, p, ext, disc, out, now);
    CapBuffers(t, p.ts, out, now);
    return;
  }
  if (&t == m_mp2t.get())
  {
    DepacketizeTs(t, p, ext, disc, out, now);
    return;
  }
  if (t.type == StreamType::Video)
  {
    DepacketizeVideo(t, p, ext, disc, out, now);
    CapBuffers(t, p.ts, out, now);
    return;
  }
  if (p.payload.empty())
    return;
  if (disc)
  {
    // a lost packet: drop the partial frame, no stall (the next frame starts cleanly)
    t.abuf.clear();
    t.abufOk = false;
    t.fragGot = t.fragTotal = 0;
    t.auSize = 0;
  }
  DepacketizeAudio(t, p, ext, out, now);
  CapBuffers(t, p.ts, out, now);
}

// Access unit / reassembly buffers are bounded (a broken or hostile sender): on overflow the unit is dropped, the
// rest of it is skipped, video waits for the next keyframe (PLI)
void WHEPTransport::CapBuffers(Track& t, uint32_t ts, OutBox& out, int64_t now)
{
  static const size_t kMaxVideoAu = 16u << 20, kMaxAudioBuf = 1u << 20;
  const bool video = t.type == StreamType::Video;
  if (video ? (t.au.size() <= kMaxVideoAu && t.obuFrag.size() <= kMaxVideoAu) : t.abuf.size() <= kMaxAudioBuf)
    return;
  Log(LOG_WARN, std::string(video ? "video access unit" : "audio frame") + " exceeds the size limit: dropped");
  t.st->droppedUnits++;
  t.dropAu = true;
  t.dropTs = ts;
  if (video)
  {
    t.au.clear();
    t.au.shrink_to_fit();
    t.obuFrag.clear();
    t.obuFrag.shrink_to_fit();
    t.auActive = false;
    t.fuActive = false;
    t.obuFragActive = false;
    m_waitKey = true;
    t.keyWaitSince = now;
    if (now - t.lastPli >= 500000)
    {
      t.lastPli = now;
      t.st->pliSent++;
      out.pli = true;
    }
  }
  else
  {
    t.abuf.clear();
    t.abuf.shrink_to_fit();
    t.abufOk = false;
    t.fragGot = t.fragTotal = 0;
    t.auSize = 0;
  }
}

// ---- audio

namespace
{
const int kAacRates[13] = {96000, 88200, 64000, 48000, 44100, 32000, 24000, 22050, 16000, 12000, 11025, 8000, 7350};

int HexVal(char c)
{
  return c >= '0' && c <= '9' ? c - '0' : (c >= 'a' && c <= 'f' ? c - 'a' + 10 : (c >= 'A' && c <= 'F' ? c - 'A' + 10 : 0));
}

std::vector<uint8_t> FromHex(const std::string& h)
{
  std::vector<uint8_t> v;
  for (size_t i = 0; i + 1 < h.size(); i += 2)
    v.push_back(static_cast<uint8_t>(HexVal(h[i]) * 16 + HexVal(h[i + 1])));
  return v;
}

uint32_t GetBits(const uint8_t* d, size_t n, size_t pos, int cnt)
{
  uint32_t v = 0;
  for (int i = 0; i < cnt; i++)
  {
    size_t b = pos + static_cast<size_t>(i);
    v = (v << 1) | (b / 8 < n ? (d[b / 8] >> (7 - (b & 7))) & 1u : 0u);
  }
  return v;
}

// AC-3 frame header: channels (incl. LFE), sample rate, frame size (bytes, 0 unknown)
bool Ac3Info(const uint8_t* d, size_t n, int& ch, int& rate, size_t& size)
{
  static const int chTab[8] = {2, 1, 2, 3, 3, 4, 4, 5};
  static const uint16_t w48[38] = {64,  64,  80,  80,  96,  96,  112, 112, 128, 128, 160, 160, 192, 192, 224,
                                   224, 256, 256, 320, 320, 384, 384, 448, 448, 512, 512, 640, 640, 768, 768,
                                   896, 896, 1024, 1024, 1152, 1152, 1280, 1280};
  if (n < 8 || d[0] != 0x0b || d[1] != 0x77)
    return false;
  int fscod = d[4] >> 6, frmsiz = d[4] & 63;
  if (fscod == 3 || frmsiz > 37)
    return false;
  size_t bit = 5 * 8 + 0; // byte 5: bsid(5) bsmod(3); acmod follows at byte 6
  uint32_t acmod = GetBits(d, n, 48, 3);
  size_t pos = 51;
  if ((acmod & 1) && acmod != 1)
    pos += 2;
  if (acmod & 4)
    pos += 2;
  if (acmod == 2)
    pos += 2;
  uint32_t lfe = GetBits(d, n, pos, 1);
  (void)bit;
  ch = chTab[acmod] + static_cast<int>(lfe);
  rate = fscod == 0 ? 48000 : (fscod == 1 ? 44100 : 32000);
  size = fscod == 0 ? w48[frmsiz] * 2u : 0; // other rates: no split
  return true;
}

// E-AC-3: independent substream header
bool Eac3Info(const uint8_t* d, size_t n, int& ch, int& rate, size_t& size, bool& indep)
{
  static const int chTab[8] = {2, 1, 2, 3, 3, 4, 4, 5};
  if (n < 6 || d[0] != 0x0b || d[1] != 0x77)
    return false;
  int strmtyp = d[2] >> 6;
  indep = strmtyp != 1;
  size = ((static_cast<size_t>(d[2] & 7) << 8 | d[3]) + 1) * 2;
  int fscod = d[4] >> 6;
  uint32_t acmod = (d[4] >> 1) & 7, lfe = d[4] & 1;
  if (fscod == 3)
  {
    int f2 = (d[4] >> 4) & 3;
    rate = f2 == 0 ? 24000 : (f2 == 1 ? 22050 : 16000);
    acmod = (d[4] >> 1) & 7;
  }
  else
    rate = fscod == 0 ? 48000 : (fscod == 1 ? 44100 : 32000);
  ch = chTab[acmod] + static_cast<int>(lfe);
  return true;
}

// MPEG audio: sample rate, channels, frame size
bool MpaInfo(const uint8_t* d, size_t n, int& ch, int& rate, size_t& size)
{
  static const int br1[3][15] = {{0, 32, 64, 96, 128, 160, 192, 224, 256, 288, 320, 352, 384, 416, 448},
                                 {0, 32, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 384},
                                 {0, 32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320}};
  static const int br2[2][15] = {{0, 32, 48, 56, 64, 80, 96, 112, 128, 144, 160, 176, 192, 224, 256},
                                 {0, 8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160}};
  static const int rates[3] = {44100, 48000, 32000};
  if (n < 4 || d[0] != 0xff || (d[1] & 0xe0) != 0xe0)
    return false;
  int ver = (d[1] >> 3) & 3; // 3 MPEG1, 2 MPEG2, 0 MPEG2.5
  int layer = 4 - ((d[1] >> 1) & 3); // 1..3
  int bri = d[2] >> 4, sri = (d[2] >> 2) & 3, pad = (d[2] >> 1) & 1;
  if (ver == 1 || layer == 4 || bri == 0 || bri == 15 || sri == 3)
    return false;
  rate = rates[sri] >> (ver == 3 ? 0 : (ver == 2 ? 1 : 2));
  int br = ver == 3 ? br1[layer - 1][bri] : br2[layer == 1 ? 0 : 1][bri];
  if (layer == 1)
    size = static_cast<size_t>((12 * br * 1000 / rate + pad) * 4);
  else if (layer == 3 && ver != 3)
    size = static_cast<size_t>(72 * br * 1000 / rate + pad);
  else
    size = static_cast<size_t>(144 * br * 1000 / rate + pad);
  ch = ((d[3] >> 6) == 3) ? 1 : 2;
  return true;
}
} // namespace

void WHEPTransport::SetAudioPt(Track& t, int pt)
{
  const AudioFmt& f = m_audioPts[pt];
  const bool first = t.curPt < 0;
  if (!first && t.haveSync && f.clock != t.clock)
  {
    // the RTP clock changes with the format (the server continues the timestamps): keep the time line
    t.t0us += t.extTs * 1000000 / t.clock;
    t.extTs = 0;
    t.firstTs = t.lastTs;
  }
  else if (!first && t.anchorValid && f.clock != t.clock)
  {
    t.extTs = 0;
    t.firstTs = t.lastTs; // the anchor of the audio event is relative to the new clock
  }
  Log(LOG_INFO, "audio payload type " + std::to_string(pt) + ": codec " + std::to_string(static_cast<int>(f.codec)) +
                    " clock " + std::to_string(f.clock) + (first ? "" : " (changed)"));
  t.curPt = pt;
  t.codec = f.codec;
  t.clock = f.clock;
  t.abuf.clear();
  t.abufOk = false;
  t.fragGot = t.fragTotal = 0;
  t.auSize = 0;
  t.audioGen = ~m_audioGen.load(); // re-read the config of the event
}

void WHEPTransport::EmitAudioFrame(Track& t, std::vector<uint8_t>&& frame, int64_t ext, int64_t arrival, int64_t now)
{
  if (frame.empty())
    return;
  EsPacket e;
  e.stream = StreamType::Audio;
  e.codec = t.codec == Codec::Latm ? Codec::Aac : t.codec;
  e.keyframe = true;
  e.arrivalUs = arrival;
  e.audioIndex = t.audioIndex;
  e.audioPt = t.curPt;
  e.mid = t.mid;
  switch (t.codec)
  {
    case Codec::Opus:
      e.channels = t.cfgChannels ? t.cfgChannels : 2;
      e.sampleRate = 48000;
      break;
    case Codec::Pcmu:
    case Codec::Pcma:
      e.channels = 1;
      e.sampleRate = 8000;
      break;
    case Codec::G722:
      e.channels = 1;
      e.sampleRate = 16000; // the RTP clock is 8 kHz for historical reasons (RFC 3551 4.5.2)
      break;
    case Codec::Mpa:
    {
      int ch = 2, rate = 48000;
      size_t sz;
      if (MpaInfo(frame.data(), frame.size(), ch, rate, sz))
      {
        e.channels = ch;
        e.sampleRate = rate;
      }
      else
      {
        e.channels = 2;
        e.sampleRate = 48000;
      }
      break;
    }
    case Codec::Ac3:
    case Codec::Eac3:
    {
      int ch = 2, rate = 48000;
      size_t sz;
      bool ind = true;
      bool ok = t.codec == Codec::Ac3 ? Ac3Info(frame.data(), frame.size(), ch, rate, sz)
                                      : Eac3Info(frame.data(), frame.size(), ch, rate, sz, ind);
      e.channels = ok ? ch : (t.cfgChannels ? t.cfgChannels : 2);
      e.sampleRate = ok ? rate : 48000;
      break;
    }
    case Codec::Aac:
    case Codec::Latm:
    {
      // ADTS header from the AudioSpecificConfig (Kodi's PVR interface has no extradata)
      size_t fl = frame.size() + 7;
      uint8_t h[7] = {0xff,
                      0xf1,
                      static_cast<uint8_t>(((t.aot - 1) << 6) | (t.sri << 2) | ((t.achans >> 2) & 1)),
                      static_cast<uint8_t>(((t.achans & 3) << 6) | ((fl >> 11) & 3)),
                      static_cast<uint8_t>((fl >> 3) & 0xff),
                      static_cast<uint8_t>(((fl & 7) << 5) | 0x1f),
                      0xfc};
      frame.insert(frame.begin(), h, h + 7);
      e.channels = t.achans == 7 ? 8 : t.achans;
      e.sampleRate = t.sri < 13 ? kAacRates[t.sri] : 48000;
      break;
    }
    default: break;
  }
  e.data = std::move(frame);
  t.st->units++;
  EmitUnit(t, std::move(e), ext, false, 0, now);
}

void WHEPTransport::DepacketizeAudio(Track& t, RtpPacket& p, int64_t ext, OutBox& out, int64_t now)
{
  (void)out;
  uint32_t gen = m_audioGen.load();
  if (gen != t.audioGen)
  {
    // new start / audio event: config of the track, no partial frame of the previous one
    t.audioGen = gen;
    t.abuf.clear();
    t.abufOk = false;
    t.fragGot = t.fragTotal = 0;
    t.auSize = 0;
    std::string cfg;
    {
      std::lock_guard<std::mutex> lk(m_infoMutex);
      auto mi = m_meta.find(t.mid);
      if (mi != m_meta.end())
      {
        cfg = mi->second.config;
        t.audioIndex = mi->second.index;
        t.cfgChannels = mi->second.channels;
      }
    }
    std::vector<uint8_t> c = FromHex(cfg);
    if (t.codec == Codec::Aac && c.size() >= 2)
    {
      t.aot = c[0] >> 3;
      t.sri = ((c[0] & 7) << 1) | (c[1] >> 7);
      t.achans = (c[1] >> 3) & 15;
    }
    else if (t.codec == Codec::Latm && c.size() >= 4)
    {
      // StreamMuxConfig: 15 bits, then the AudioSpecificConfig
      t.aot = static_cast<int>(GetBits(c.data(), c.size(), 15, 5));
      t.sri = static_cast<int>(GetBits(c.data(), c.size(), 20, 4));
      t.achans = static_cast<int>(GetBits(c.data(), c.size(), 24, 4));
    }
    else if (t.codec == Codec::Aac || t.codec == Codec::Latm)
    {
      t.aot = 2;
      t.sri = 3;
      t.achans = 2;
    }
    if (t.achans == 0 || t.aot == 0)
    {
      t.aot = 2;
      t.achans = 2;
    }
  }
  const std::vector<uint8_t>& pl = p.payload;
  const size_t pn = pl.size();
  const uint8_t* d = pl.data();
  auto frameOut = [&](const uint8_t* b, size_t n, int64_t e)
  { EmitAudioFrame(t, std::vector<uint8_t>(b, b + n), e, p.arrival, now); };
  switch (t.codec)
  {
    case Codec::Opus: frameOut(d, pn, ext); break;
    case Codec::Pcmu:
    case Codec::Pcma:
    case Codec::G722: frameOut(d, pn, ext); break; // RFC 3551: samples of the packet, no framing
    case Codec::Mpa:
    {
      // RFC 2250: 2 bytes MBZ, 2 bytes fragment offset
      if (pn < 4)
        break;
      size_t off = (static_cast<size_t>(d[2]) << 8) | d[3];
      if (!t.abuf.empty() && t.abufOk && p.ts != t.abufTs)
      {
        frameOut(t.abuf.data(), t.abuf.size(), ext); // an unterminated frame: still better than nothing
        t.abuf.clear();
        t.abufOk = false;
      }
      if (off == 0)
      {
        t.abuf.clear();
        t.abufOk = true;
        t.abufTs = p.ts;
      }
      else if (off != t.abuf.size() || !t.abufOk)
      {
        t.abufOk = false;
        t.abuf.clear();
        break;
      }
      t.abuf.insert(t.abuf.end(), d + 4, d + pn);
      int ch, rate;
      size_t sz = 0;
      bool hdr = MpaInfo(t.abuf.data(), t.abuf.size(), ch, rate, sz);
      if ((hdr && sz && t.abuf.size() >= sz) || (!hdr && p.marker))
      {
        frameOut(t.abuf.data(), t.abuf.size(), ext);
        t.abuf.clear();
        t.abufOk = false;
      }
      break;
    }
    case Codec::Ac3:
    case Codec::Eac3:
    {
      // RFC 4184 / 4598: 2 byte header (frame type / frame count)
      if (pn < 2)
        break;
      const bool ac3 = t.codec == Codec::Ac3;
      int ft = ac3 ? (d[0] & 3) : (d[0] & 1);
      int nf = d[1];
      auto emitFrames = [&](const uint8_t* b, size_t n, int count)
      {
        // several complete frames in one packet: one access unit each
        size_t o = 0;
        int i = 0;
        while (o < n)
        {
          int ch, rate;
          size_t sz = 0;
          bool ind = true;
          bool ok = ac3 ? Ac3Info(b + o, n - o, ch, rate, sz) : Eac3Info(b + o, n - o, ch, rate, sz, ind);
          if (!ok || sz == 0 || sz > n - o || count <= 1)
            sz = n - o;
          if (ac3 || ind || sz == n - o)
          {
            if (!ac3 && !ind)
              ;
            else
              frameOut(b + o, sz, ext + static_cast<int64_t>(i) * 1536 * t.clock / 48000);
            if (ac3 || ind)
              i++;
          }
          o += sz;
        }
      };
      if (ft == 0)
      {
        t.abuf.clear();
        t.abufOk = false;
        emitFrames(d + 2, pn - 2, nf);
        break;
      }
      bool first = ac3 ? (ft == 1 || ft == 2) : (t.fragGot == 0 || p.ts != t.abufTs);
      if (first)
      {
        t.abuf.clear();
        t.abufOk = true;
        t.abufTs = p.ts;
        t.fragTotal = nf;
        t.fragGot = 0;
      }
      else if (!t.abufOk || p.ts != t.abufTs)
      {
        t.abufOk = false;
        break;
      }
      t.abuf.insert(t.abuf.end(), d + 2, d + pn);
      if (++t.fragGot == t.fragTotal)
      {
        if (t.abufOk)
          frameOut(t.abuf.data(), t.abuf.size(), ext);
        t.abuf.clear();
        t.abufOk = false;
        t.fragGot = 0;
      }
      break;
    }
    case Codec::Aac:
    {
      // RFC 3640 AAC-hbr: AU-headers-length (bits), 16 bit AU headers (13 bit size + 3 bit index)
      if (pn < 2)
        break;
      size_t hbits = (static_cast<size_t>(d[0]) << 8) | d[1], hb = (hbits + 7) / 8;
      if (pn < 2 + hb)
        break;
      size_t nau = hbits / 16, o = 2 + hb;
      const int64_t dur = 1024LL * t.clock / (t.sri < 13 ? kAacRates[t.sri] : 48000);
      for (size_t i = 0; i < nau; i++)
      {
        size_t sz = (((static_cast<size_t>(d[2 + 2 * i]) << 8) | d[3 + 2 * i]) >> 3);
        if (t.abuf.empty() && t.auSize == 0 && sz <= pn - o)
        {
          frameOut(d + o, sz, ext + static_cast<int64_t>(i) * dur);
          o += sz;
          continue;
        }
        // fragment of one access unit
        if (t.abuf.empty())
        {
          t.auSize = sz;
          t.abufTs = p.ts;
        }
        if (p.ts != t.abufTs)
        {
          t.abuf.clear();
          t.auSize = 0;
          break;
        }
        t.abuf.insert(t.abuf.end(), d + o, d + pn);
        if (t.abuf.size() >= t.auSize)
        {
          frameOut(t.abuf.data(), t.auSize, ext);
          t.abuf.clear();
          t.auSize = 0;
        }
        break;
      }
      break;
    }
    case Codec::Latm:
    {
      // RFC 6416, cpresent=0: PayloadLengthInfo + frame; fragments until the marker
      if (!t.abuf.empty() && p.ts != t.abufTs)
        t.abuf.clear();
      t.abufTs = p.ts;
      t.abuf.insert(t.abuf.end(), d, d + pn);
      if (!p.marker)
        break;
      size_t o = 0, sz = 0;
      while (o < t.abuf.size())
      {
        sz += t.abuf[o];
        if (t.abuf[o++] != 255)
          break;
      }
      if (o + sz <= t.abuf.size())
        frameOut(t.abuf.data() + o, sz, ext);
      t.abuf.clear();
      break;
    }
    default: break;
  }
}

// ---- video access units

namespace
{
const uint8_t kStart[4] = {0, 0, 0, 1};
}

void WHEPTransport::OnNal(Track& t, size_t s, size_t n)
{
  if (n < 1)
    return;
  const uint8_t* nal = t.au.data() + s;
  int type = nal[0] & 0x1f;
  if (type == 1 || type == 5)
  {
    int st = SliceType(nal, n);
    if (!t.auAnySlice)
    {
      t.auType = st == 2 || st == 4 ? 'I' : (st == 1 ? 'B' : 'P');
      t.auAnySlice = true;
    }
    else if (st == 1)
      t.auType = 'B';
    if (type == 5)
      t.auKey = true;
    if (!(st == 2 || st == 4))
      t.auAllI = false;
  }
  else if (type == 7)
  {
    t.auHasSps = true;
    std::vector<uint8_t> sps(nal, nal + n);
    if (sps != m_videoInfo.sps)
    {
      VideoInfo vi = m_videoInfo;
      if (ParseSps(nal, n, vi))
      {
        vi.codec = Codec::H264;
        vi.sps = std::move(sps);
        m_videoInfo = vi;
      }
    }
  }
  else if (type == 8)
  {
    if (std::vector<uint8_t>(nal, nal + n) != m_videoInfo.pps)
      m_videoInfo.pps.assign(nal, nal + n);
  }
}

void WHEPTransport::OnNalH265(Track& t, size_t s, size_t n)
{
  if (n < 3)
    return;
  const uint8_t* nal = t.au.data() + s;
  int type = (nal[0] >> 1) & 0x3f;
  if (type <= 9 || (type >= 16 && type <= 21))
  {
    bool irap = type >= 16;
    if (!t.auAnySlice)
    {
      t.auType = irap ? 'I' : 'P';
      t.auAnySlice = true;
    }
    if (irap)
      t.auKey = true;
    else
      t.auAllI = false;
  }
  else if (type == 32)
  {
    if (std::vector<uint8_t>(nal, nal + n) != m_videoInfo.vps)
      m_videoInfo.vps.assign(nal, nal + n);
  }
  else if (type == 33)
  {
    t.auHasSps = true;
    std::vector<uint8_t> sps(nal, nal + n);
    if (sps != m_videoInfo.sps)
    {
      VideoInfo vi = m_videoInfo;
      if (ParseHevcSps(nal, n, vi))
      {
        vi.codec = Codec::H265;
        vi.sps = std::move(sps);
        m_videoInfo = vi;
      }
    }
  }
  else if (type == 34)
  {
    if (std::vector<uint8_t>(nal, nal + n) != m_videoInfo.pps)
      m_videoInfo.pps.assign(nal, nal + n);
  }
}

// RFC 7798: single NAL unit, aggregation packet (48), fragmentation unit (49); no DONL.
void WHEPTransport::DepacketizeH265(Track& t, RtpPacket& p)
{
  const auto& pl = p.payload;
  if (pl.size() < 3)
  {
    t.auCorrupt = true;
    return;
  }
  int type = (pl[0] >> 1) & 0x3f;
  if (type < 48)
  {
    size_t s = t.au.size() + 4;
    t.au.insert(t.au.end(), kStart, kStart + 4);
    t.au.insert(t.au.end(), pl.begin(), pl.end());
    OnNalH265(t, s, pl.size());
  }
  else if (type == 48)
  {
    size_t o = 2;
    while (o + 2 <= pl.size())
    {
      size_t sz = (static_cast<size_t>(pl[o]) << 8) | pl[o + 1];
      o += 2;
      if (sz < 3 || o + sz > pl.size())
      {
        t.auCorrupt = true;
        break;
      }
      size_t s = t.au.size() + 4;
      t.au.insert(t.au.end(), kStart, kStart + 4);
      t.au.insert(t.au.end(), pl.begin() + static_cast<long>(o), pl.begin() + static_cast<long>(o + sz));
      OnNalH265(t, s, sz);
      o += sz;
    }
  }
  else if (type == 49)
  {
    uint8_t fuh = pl[2];
    if (fuh & 0x80)
    {
      t.au.insert(t.au.end(), kStart, kStart + 4);
      t.fuStart = t.au.size();
      t.au.push_back(static_cast<uint8_t>((pl[0] & 0x81) | ((fuh & 0x3f) << 1)));
      t.au.push_back(pl[1]);
      t.au.insert(t.au.end(), pl.begin() + 3, pl.end());
      t.fuActive = true;
    }
    else if (!t.fuActive)
      t.auCorrupt = true;
    else
      t.au.insert(t.au.end(), pl.begin() + 3, pl.end());
    if ((fuh & 0x40) && t.fuActive)
    {
      t.fuActive = false;
      OnNalH265(t, t.fuStart, t.au.size() - t.fuStart);
    }
  }
  // type 50 (PACI) and others: ignored
}

// ---- VP8 / VP9 / AV1 (RFC 7741, RFC 9628, AV1 RTP payload format of the AOMedia)

namespace
{
// VP8 key frame header (RFC 6386 9.1): 3 byte frame tag, start code 9d 01 2a, 14 bit width / height + scale
bool Vp8KeyInfo(const uint8_t* d, size_t n, int& w, int& h)
{
  if (n < 10 || (d[0] & 1) != 0 || d[3] != 0x9d || d[4] != 0x01 || d[5] != 0x2a)
    return false;
  w = ((d[7] << 8) | d[6]) & 0x3fff;
  h = ((d[9] << 8) | d[8]) & 0x3fff;
  return w > 0 && h > 0;
}

// VP9 uncompressed header of a key frame (VP9 bitstream spec 6.2)
bool Vp9KeyInfo(const uint8_t* d, size_t n, int& w, int& h)
{
  size_t pos = 0;
  auto bits = [&](int c) { uint32_t v = GetBits(d, n, pos, c); pos += static_cast<size_t>(c); return v; };
  if (n < 10 || bits(2) != 2) // frame_marker
    return false;
  uint32_t lo = bits(1), hi = bits(1);
  uint32_t profile = (hi << 1) | lo;
  if (profile == 3)
    bits(1);
  if (bits(1)) // show_existing_frame
    return false;
  if (bits(1) != 0) // frame_type: 0 = key frame
    return false;
  bits(1); // show_frame
  bits(1); // error_resilient_mode
  if (bits(8) != 0x49 || bits(8) != 0x83 || bits(8) != 0x42) // sync code
    return false;
  // color_config
  if (profile >= 2)
    bits(1); // ten_or_twelve_bit
  uint32_t cs = bits(3);
  if (cs != 7) // not CS_RGB
  {
    bits(1); // color_range
    if (profile == 1 || profile == 3)
      bits(3); // subsampling x, y, reserved
  }
  else if (profile == 1 || profile == 3)
    bits(1);
  w = static_cast<int>(bits(16)) + 1;
  h = static_cast<int>(bits(16)) + 1;
  return true;
}

int Leb128(const uint8_t* d, size_t n, size_t& used, uint64_t& v)
{
  v = 0;
  used = 0;
  for (int i = 0; i < 8; i++)
  {
    if (used >= n)
      return -1;
    uint8_t b = d[used++];
    v |= static_cast<uint64_t>(b & 0x7f) << (7 * i);
    if (!(b & 0x80))
      return 0;
  }
  return -1;
}

void PutLeb128(std::vector<uint8_t>& o, uint64_t v)
{
  do
  {
    uint8_t b = v & 0x7f;
    v >>= 7;
    if (v)
      b |= 0x80;
    o.push_back(b);
  } while (v);
}

// AV1 sequence header OBU payload: maximum frame size and the fields of the av1C configuration record
struct Av1Seq
{
  int width = 0, height = 0;
  int profile = 0, level = 0, tier = 0;
  int highBitdepth = 0, twelveBit = 0, mono = 0, subX = 1, subY = 1, chromaPos = 0;
};

bool ParseAv1Seq(const uint8_t* d, size_t n, Av1Seq& s)
{
  size_t pos = 0;
  auto f = [&](int c) { uint32_t v = GetBits(d, n, pos, c); pos += static_cast<size_t>(c); return v; };
  s.profile = static_cast<int>(f(3));
  f(1); // still_picture
  const bool reduced = f(1) != 0;
  bool decoderModel = false, initialDelay = false;
  int bufDelayLen = 0;
  if (reduced)
    s.level = static_cast<int>(f(5));
  else
  {
    if (f(1)) // timing_info_present_flag
    {
      f(32);
      f(32);
      if (f(1)) // equal_picture_interval: uvlc
      {
        int z = 0;
        while (z < 32 && f(1) == 0)
          z++;
        if (z < 32)
          f(z);
      }
      decoderModel = f(1) != 0;
      if (decoderModel)
      {
        bufDelayLen = static_cast<int>(f(5)) + 1;
        f(32);
        f(5);
        f(5);
      }
    }
    initialDelay = f(1) != 0;
    const uint32_t cnt = f(5) + 1;
    for (uint32_t i = 0; i < cnt; i++)
    {
      f(12);
      int lvl = static_cast<int>(f(5));
      int tier = lvl > 7 ? static_cast<int>(f(1)) : 0;
      if (i == 0)
      {
        s.level = lvl;
        s.tier = tier;
      }
      if (decoderModel && f(1))
      {
        f(bufDelayLen);
        f(bufDelayLen);
        f(1);
      }
      if (initialDelay && f(1))
        f(4);
    }
  }
  const int wb = static_cast<int>(f(4)) + 1, hb = static_cast<int>(f(4)) + 1;
  s.width = static_cast<int>(f(wb)) + 1;
  s.height = static_cast<int>(f(hb)) + 1;
  if (!reduced && f(1)) // frame_id_numbers_present_flag
  {
    f(4);
    f(3);
  }
  f(3); // use_128x128_superblock, enable_filter_intra, enable_intra_edge_filter
  if (!reduced)
  {
    f(4); // interintra, masked compound, warped motion, dual filter
    const bool orderHint = f(1) != 0;
    if (orderHint)
      f(2); // jnt_comp, ref_frame_mvs
    uint32_t force = 2;
    if (!f(1)) // seq_choose_screen_content_tools
      force = f(1);
    if (force > 0 && !f(1)) // seq_choose_integer_mv
      f(1);
    if (orderHint)
      f(3);
  }
  f(3); // enable_superres, enable_cdef, enable_restoration
  // color_config
  s.highBitdepth = static_cast<int>(f(1));
  int bitDepth = 8;
  if (s.profile == 2 && s.highBitdepth)
  {
    s.twelveBit = static_cast<int>(f(1));
    bitDepth = s.twelveBit ? 12 : 10;
  }
  else if (s.highBitdepth)
    bitDepth = 10;
  s.mono = s.profile == 1 ? 0 : static_cast<int>(f(1));
  uint32_t cp = 2, tc = 2, mc = 2;
  if (f(1))
  {
    cp = f(8);
    tc = f(8);
    mc = f(8);
  }
  if (s.mono)
  {
    f(1);
    s.subX = s.subY = 1;
  }
  else if (cp == 1 && tc == 13 && mc == 0)
    s.subX = s.subY = 0;
  else
  {
    f(1); // color_range
    if (s.profile == 0)
      s.subX = s.subY = 1;
    else if (s.profile == 1)
      s.subX = s.subY = 0;
    else if (bitDepth == 12)
    {
      s.subX = static_cast<int>(f(1));
      s.subY = s.subX ? static_cast<int>(f(1)) : 0;
    }
    else
    {
      s.subX = 1;
      s.subY = 0;
    }
    if (s.subX && s.subY)
      s.chromaPos = static_cast<int>(f(2));
  }
  (void)bitDepth;
  return s.width > 0 && s.height > 0 && pos <= n * 8 + 8;
}
} // namespace

// RFC 7741 4.2 payload descriptor: X R N S R PID, [I L T/K: PictureID (7 / 15 bit), TL0PICIDX, TID|Y|KEYIDX]
void WHEPTransport::DepacketizeVp8(Track& t, RtpPacket& p)
{
  const auto& pl = p.payload;
  const size_t n = pl.size();
  size_t o = 0;
  const uint8_t b0 = pl[o++];
  const bool X = (b0 & 0x80) != 0, S = (b0 & 0x10) != 0;
  const int pid = b0 & 7;
  if (X)
  {
    if (o >= n)
    {
      t.auCorrupt = true;
      return;
    }
    const uint8_t ext = pl[o++];
    if (ext & 0x80) // I: PictureID
    {
      if (o >= n)
      {
        t.auCorrupt = true;
        return;
      }
      o += (pl[o] & 0x80) ? 2 : 1;
    }
    if (ext & 0x40) // L: TL0PICIDX
      o++;
    if (ext & 0x30) // T / K
      o++;
  }
  if (o >= n)
  {
    t.auCorrupt = true;
    return;
  }
  if (S && pid == 0)
  {
    if (!t.au.empty())
      t.auCorrupt = true; // a new frame start inside one timestamp
    const bool key = (pl[o] & 1) == 0; // P bit of the frame tag: 0 = key frame
    t.auAnySlice = true;
    t.auKey = key;
    t.auAllI = key;
    t.auType = key ? 'I' : 'P';
    int w, h;
    if (key && Vp8KeyInfo(pl.data() + o, n - o, w, h))
    {
      m_videoInfo.codec = Codec::Vp8;
      m_videoInfo.width = w;
      m_videoInfo.height = h;
    }
  }
  else if (t.au.empty())
  {
    t.auCorrupt = true; // the start of the frame is missing
    return;
  }
  t.au.insert(t.au.end(), pl.begin() + static_cast<long>(o), pl.end());
}

// RFC 9628 4.2 payload descriptor: I P L F B E V Z, [PictureID], [layer indices], [P_DIFF], [scalability structure]
void WHEPTransport::DepacketizeVp9(Track& t, RtpPacket& p)
{
  const auto& pl = p.payload;
  const size_t n = pl.size();
  size_t o = 0;
  const uint8_t b0 = pl[o++];
  const bool I = b0 & 0x80, P = b0 & 0x40, L = b0 & 0x20, F = b0 & 0x10, B = b0 & 0x08, V = b0 & 0x02;
  int sid = 0;
  auto bad = [&]() { t.auCorrupt = true; };
  if (I)
  {
    if (o >= n)
      return bad();
    o += (pl[o] & 0x80) ? 2 : 1;
  }
  if (L)
  {
    if (o >= n)
      return bad();
    sid = (pl[o] >> 1) & 7;
    o++;
    if (!F)
      o++; // TL0PICIDX (non-flexible mode)
  }
  if (F && P)
  {
    for (int i = 0; i < 3; i++) // up to 3 reference indices
    {
      if (o >= n)
        return bad();
      bool more = pl[o++] & 1;
      if (!more)
        break;
    }
  }
  if (V)
  {
    if (o >= n)
      return bad();
    const uint8_t ss = pl[o++];
    const int ns = (ss >> 5) & 7;
    const bool Y = ss & 0x10, G = ss & 0x08;
    if (Y)
      o += 4u * static_cast<size_t>(ns + 1);
    if (G)
    {
      if (o >= n)
        return bad();
      int ng = pl[o++];
      for (int i = 0; i < ng; i++)
      {
        if (o >= n)
          return bad();
        int r = (pl[o++] >> 2) & 3;
        o += static_cast<size_t>(r);
      }
    }
  }
  if (o > n)
    return bad();
  if (B && t.au.empty())
  {
    // the key frame decision comes from the frame header itself (frame_type 0 + sync code), not from the P bit: some
    // packetizers do not set it reliably
    int w = 0, h = 0;
    const bool key = sid == 0 && o < n && Vp9KeyInfo(pl.data() + o, n - o, w, h);
    (void)P;
    t.auAnySlice = true;
    t.auKey = key;
    t.auAllI = key;
    t.auType = key ? 'I' : 'P';
    if (key)
    {
      m_videoInfo.codec = Codec::Vp9;
      m_videoInfo.width = w;
      m_videoInfo.height = h;
    }
  }
  else if (t.au.empty())
  {
    t.auCorrupt = true; // the start of the frame is missing
    return;
  }
  t.au.insert(t.au.end(), pl.begin() + static_cast<long>(o), pl.end());
}

// AV1 RTP payload (AOM): aggregation header Z Y W(2) N, OBU elements (leb128 length prefixed, the last one of a
// W>0 packet is not). The output is the temporal unit as low-overhead bitstream (Section 5: every OBU with its size
// field, temporal delimiter first), which FFmpeg's AV1 decoders (and Android MediaCodec) take.
void WHEPTransport::DepacketizeAv1(Track& t, RtpPacket& p)
{
  const auto& pl = p.payload;
  const size_t n = pl.size();
  const uint8_t agg = pl[0];
  const bool Z = agg & 0x80, Y = agg & 0x40, N = agg & 0x08;
  const int W = (agg >> 4) & 3;
  size_t o = 1;
  std::vector<std::pair<size_t, size_t>> els; // offset, length
  if (W == 0)
  {
    while (o < n)
    {
      uint64_t len;
      size_t used;
      if (Leb128(pl.data() + o, n - o, used, len) != 0 || o + used + len > n)
      {
        t.auCorrupt = true;
        return;
      }
      o += used;
      els.emplace_back(o, static_cast<size_t>(len));
      o += static_cast<size_t>(len);
    }
  }
  else
  {
    for (int i = 0; i < W; i++)
    {
      if (i == W - 1)
      {
        els.emplace_back(o, n - o);
        o = n;
      }
      else
      {
        uint64_t len;
        size_t used;
        if (Leb128(pl.data() + o, n - o, used, len) != 0 || o + used + len > n)
        {
          t.auCorrupt = true;
          return;
        }
        o += used;
        els.emplace_back(o, static_cast<size_t>(len));
        o += static_cast<size_t>(len);
      }
    }
  }
  if (N)
  {
    // first packet of a coded video sequence: a key frame, the previous unit (if any) was cut
    t.auKey = true;
  }
  if (!t.auTdWritten)
  {
    t.au.push_back(0x12); // temporal delimiter OBU with size field
    t.au.push_back(0x00);
    t.auTdWritten = true;
    t.auAnySlice = false;
  }
  auto finishObu = [&](const std::vector<uint8_t>& obu)
  {
    if (obu.empty())
      return;
    const uint8_t h = obu[0];
    const int type = (h >> 3) & 15;
    const bool ext = h & 4, hasSize = h & 2;
    const size_t hl = ext ? 2 : 1;
    if (obu.size() < hl)
      return;
    if (type == 2) // temporal delimiter: written once per unit
      return;
    if (type == 1)
    {
      t.auKey = true; // a sequence header starts a coded video sequence
      // sequence header: size, config record for the decoder
      size_t po = hl;
      uint64_t psz = 0;
      if (hasSize)
      {
        size_t used;
        if (Leb128(obu.data() + po, obu.size() - po, used, psz) == 0)
          po += used;
      }
      else
        psz = obu.size() - po;
      Av1Seq sq;
      if (po + psz <= obu.size() && ParseAv1Seq(obu.data() + po, static_cast<size_t>(psz), sq))
      {
        m_videoInfo.codec = Codec::Av1;
        m_videoInfo.width = sq.width;
        m_videoInfo.height = sq.height;
        std::vector<uint8_t> cfg = {0x81, static_cast<uint8_t>((sq.profile << 5) | sq.level),
                                    static_cast<uint8_t>((sq.tier << 7) | (sq.highBitdepth << 6) | (sq.twelveBit << 5) |
                                                         (sq.mono << 4) | (sq.subX << 3) | (sq.subY << 2) | sq.chromaPos),
                                    0x00};
        cfg.push_back(static_cast<uint8_t>((h & 0x84) | 0x0a)); // OBU header with has_size_field
        if (ext)
          cfg.push_back(obu[1]);
        PutLeb128(cfg, psz);
        cfg.insert(cfg.end(), obu.begin() + static_cast<long>(po), obu.begin() + static_cast<long>(po + psz));
        m_videoInfo.extradata = std::move(cfg);
      }
    }
    if (type == 3 || type == 6 || type == 7) // frame header / frame / (redundant) frame header
      t.auAnySlice = true;
    if (hasSize)
      t.au.insert(t.au.end(), obu.begin(), obu.end());
    else
    {
      t.au.push_back(static_cast<uint8_t>(h | 2));
      if (ext)
        t.au.push_back(obu[1]);
      PutLeb128(t.au, obu.size() - hl);
      t.au.insert(t.au.end(), obu.begin() + static_cast<long>(hl), obu.end());
    }
  };
  for (size_t i = 0; i < els.size(); i++)
  {
    const uint8_t* e = pl.data() + els[i].first;
    const size_t el = els[i].second;
    const bool first = i == 0, last = i + 1 == els.size();
    if (first && Z)
    {
      // continuation of the OBU the previous packet ended with
      if (!t.obuFragActive)
      {
        t.auCorrupt = true;
        continue;
      }
      t.obuFrag.insert(t.obuFrag.end(), e, e + el);
    }
    else
    {
      if (t.obuFragActive)
        t.auCorrupt = true; // the previous OBU was never completed
      t.obuFrag.assign(e, e + el);
    }
    if (last && Y)
      t.obuFragActive = true; // continues in the next packet
    else
    {
      t.obuFragActive = false;
      finishObu(t.obuFrag);
      t.obuFrag.clear();
    }
  }
  t.auAllI = t.auKey;
  t.auType = t.auKey ? 'I' : 'P';
}

void WHEPTransport::DepacketizeVideo(Track& t, RtpPacket& p, int64_t ext, bool disc, OutBox& out, int64_t now)
{
  const bool hevc = t.codec == Codec::H265;
  if (disc)
  {
    t.fuActive = false;
    if (t.auActive)
      t.auCorrupt = true;
    if (!m_waitKey)
    {
      m_waitKey = true;
      t.keyWaitSince = now;
    }
    if (now - t.lastPli >= 500000)
    {
      t.lastPli = now;
      t.st->pliSent++;
      out.pli = true;
    }
  }
  if (t.auActive && p.ts != t.auTs)
    FinishVideoUnit(t, out, now);
  const auto& pl = p.payload;
  if (pl.empty())
    return;
  if (!t.auActive)
  {
    t.auActive = true;
    t.au.clear();
    t.auTs = p.ts;
    t.auCorrupt = false;
    t.auKey = t.auHasSps = t.auAnySlice = false;
    t.auAllI = true;
    t.auType = '_';
    t.auHasOff = false;
    t.auOff = 0;
    t.auClean = true;
    t.auExt = ext;
    t.auTdWritten = false;
    // does the access unit start cleanly (nothing of it lost before this packet)
    if (t.codec == Codec::Vp8)
      t.auClean = !disc || ((pl[0] & 0x10) && (pl[0] & 7) == 0);
    else if (t.codec == Codec::Vp9)
      t.auClean = !disc || (pl[0] & 0x08); // B: beginning of a frame
    else if (t.codec == Codec::Av1)
    {
      t.auClean = !disc || !(pl[0] & 0x80); // Z: continuation of an OBU of the previous packet
      if (t.obuFragActive)
      {
        t.obuFragActive = false; // the previous unit ended inside an OBU
        t.obuFrag.clear();
      }
    }
    else if (hevc)
    {
      int ft = (pl[0] >> 1) & 0x3f;
      if (ft == 48 && pl.size() > 4)
        ft = (pl[4] >> 1) & 0x3f;
      t.auClean = !disc || ft == 32 || ft == 35;
    }
    else
    {
      int ft = pl[0] & 0x1f;
      if (ft == 24 && pl.size() > 3)
        ft = pl[3] & 0x1f;
      t.auClean = !disc || ft == 7 || ft == 9;
    }
  }
  if (p.hasPtsOff)
  {
    t.auHasOff = true;
    t.auOff = p.ptsOff;
  }
  t.auArrival = p.arrival;
  if (t.codec == Codec::Vp8 || t.codec == Codec::Vp9 || t.codec == Codec::Av1)
  {
    if (t.codec == Codec::Vp8)
      DepacketizeVp8(t, p);
    else if (t.codec == Codec::Vp9)
      DepacketizeVp9(t, p);
    else
      DepacketizeAv1(t, p);
    if (p.marker)
      FinishVideoUnit(t, out, now);
    return;
  }
  if (hevc)
  {
    DepacketizeH265(t, p);
    if (p.marker)
      FinishVideoUnit(t, out, now);
    return;
  }
  int type = pl[0] & 0x1f;
  if (type >= 1 && type <= 23)
  {
    size_t s = t.au.size() + 4;
    t.au.insert(t.au.end(), kStart, kStart + 4);
    t.au.insert(t.au.end(), pl.begin(), pl.end());
    OnNal(t, s, pl.size());
  }
  else if (type == 24)
  {
    size_t o = 1;
    while (o + 2 <= pl.size())
    {
      size_t sz = (static_cast<size_t>(pl[o]) << 8) | pl[o + 1];
      o += 2;
      if (sz == 0 || o + sz > pl.size())
      {
        t.auCorrupt = true;
        break;
      }
      size_t s = t.au.size() + 4;
      t.au.insert(t.au.end(), kStart, kStart + 4);
      t.au.insert(t.au.end(), pl.begin() + static_cast<long>(o), pl.begin() + static_cast<long>(o + sz));
      OnNal(t, s, sz);
      o += sz;
    }
  }
  else if (type == 28 && pl.size() >= 2)
  {
    uint8_t fuh = pl[1];
    if (fuh & 0x80)
    {
      t.au.insert(t.au.end(), kStart, kStart + 4);
      t.fuStart = t.au.size();
      t.au.push_back(static_cast<uint8_t>((pl[0] & 0xe0) | (fuh & 0x1f)));
      t.au.insert(t.au.end(), pl.begin() + 2, pl.end());
      t.fuActive = true;
    }
    else if (!t.fuActive)
      t.auCorrupt = true;
    else
      t.au.insert(t.au.end(), pl.begin() + 2, pl.end());
    if ((fuh & 0x40) && t.fuActive)
    {
      t.fuActive = false;
      OnNal(t, t.fuStart, t.au.size() - t.fuStart);
    }
  }
  if (p.marker)
    FinishVideoUnit(t, out, now);
}

void WHEPTransport::FinishVideoUnit(Track& t, OutBox& out, int64_t now)
{
  if (!t.auActive)
    return;
  t.auActive = false;
  if (t.fuActive)
  {
    t.fuActive = false;
    t.auCorrupt = true;
  }
  StreamStats& st = *t.st;
  bool drop = t.auCorrupt || t.au.empty() || !t.auAnySlice;
  bool key = t.auKey || (t.auAnySlice && t.auAllI);
  if (!drop && m_waitKey)
  {
    if (key && t.auClean)
    {
      m_waitKey = false;
      Log(LOG_DBG, "video resumes at a keyframe");
    }
    else
      drop = true;
  }
  if (drop)
  {
    st.droppedUnits++;
    if (t.auCorrupt && !m_waitKey)
    {
      m_waitKey = true;
      t.keyWaitSince = now;
    }
    if (t.auCorrupt && now - t.lastPli >= 500000)
    {
      t.lastPli = now;
      st.pliSent++;
      out.pli = true;
    }
    return;
  }
  EsPacket e;
  e.stream = StreamType::Video;
  const bool hevc = t.codec == Codec::H265;
  e.codec = t.codec;
  e.keyframe = key;
  e.frameType = key ? 'I' : t.auType;
  e.arrivalUs = t.auArrival;
  if (key)
  {
    st.keyframes++;
    e.width = m_videoInfo.width;
    e.height = m_videoInfo.height;
    e.sarNum = m_videoInfo.sarNum;
    e.sarDen = m_videoInfo.sarDen;
    e.fpsNum = m_videoInfo.fpsNum;
    e.fpsDen = m_videoInfo.fpsDen;
    if (!t.auHasSps && !m_videoInfo.sps.empty() && !m_videoInfo.pps.empty() &&
        (!hevc || !m_videoInfo.vps.empty()))
    {
      std::vector<uint8_t> pre;
      if (hevc)
      {
        pre.insert(pre.end(), kStart, kStart + 4);
        pre.insert(pre.end(), m_videoInfo.vps.begin(), m_videoInfo.vps.end());
      }
      pre.insert(pre.end(), kStart, kStart + 4);
      pre.insert(pre.end(), m_videoInfo.sps.begin(), m_videoInfo.sps.end());
      pre.insert(pre.end(), kStart, kStart + 4);
      pre.insert(pre.end(), m_videoInfo.pps.begin(), m_videoInfo.pps.end());
      t.au.insert(t.au.begin(), pre.begin(), pre.end());
    }
    if (!m_videoInfo.sps.empty() && !m_videoInfo.pps.empty())
    {
      m_videoInfo.extradata.clear();
      if (hevc && !m_videoInfo.vps.empty())
      {
        m_videoInfo.extradata.insert(m_videoInfo.extradata.end(), kStart, kStart + 4);
        m_videoInfo.extradata.insert(m_videoInfo.extradata.end(), m_videoInfo.vps.begin(), m_videoInfo.vps.end());
      }
      m_videoInfo.extradata.insert(m_videoInfo.extradata.end(), kStart, kStart + 4);
      m_videoInfo.extradata.insert(m_videoInfo.extradata.end(), m_videoInfo.sps.begin(), m_videoInfo.sps.end());
      m_videoInfo.extradata.insert(m_videoInfo.extradata.end(), kStart, kStart + 4);
      m_videoInfo.extradata.insert(m_videoInfo.extradata.end(), m_videoInfo.pps.begin(), m_videoInfo.pps.end());
    }
    e.extradata = m_videoInfo.extradata;
  }
  else if (t.auType == 'B')
    st.bframes++;
  st.units++;
  e.data = std::move(t.au);
  t.au.clear();
  EmitUnit(t, std::move(e), t.auExt, t.auHasOff, t.auOff, now);
}

// ---- MPEG-1/2 video (RFC 2250 section 3, payload type MPV) and the MP2T track (RFC 2250 section 2)

namespace
{
// MPEG-1/2 sequence header (ISO 13818-2 6.2.2.1) at the start of an access unit: picture size, aspect and frame rate
bool MpegSeqInfo(const std::vector<uint8_t>& d, int& w, int& h, int& ar, int& fr)
{
  const size_t n = std::min<size_t>(d.size(), 512);
  for (size_t i = 0; i + 8 < n; i++)
  {
    if (d[i] != 0 || d[i + 1] != 0 || d[i + 2] != 1)
      continue;
    if (d[i + 3] == 0x00)
      return false; // picture header first: no sequence header in this unit
    if (d[i + 3] != 0xb3)
      continue;
    w = (d[i + 4] << 4) | (d[i + 5] >> 4);
    h = ((d[i + 5] & 15) << 8) | d[i + 6];
    ar = d[i + 7] >> 4;
    fr = d[i + 7] & 15;
    return w > 0 && h > 0;
  }
  return false;
}

int Gcd(int a, int b)
{
  while (b)
  {
    int t = a % b;
    a = b;
    b = t;
  }
  return a ? a : 1;
}

// the parts of a PES packet (EN 300 743 / EN 301 775 carry their data in PES packets, stream_id private_stream_1)
bool PesParse(const std::vector<uint8_t>& b, size_t& payload, bool& hasPts, int64_t& pts)
{
  if (b.size() < 9 || b[0] || b[1] || b[2] != 1)
    return false;
  const size_t hdl = b[8];
  if (b.size() < 9 + hdl)
    return false;
  payload = 9 + hdl;
  hasPts = (b[7] & 0x80) && hdl >= 5;
  if (hasPts)
    pts = (static_cast<int64_t>((b[9] >> 1) & 7) << 30) | (static_cast<int64_t>(b[10]) << 22) |
          (static_cast<int64_t>(b[11] >> 1) << 15) | (static_cast<int64_t>(b[12]) << 7) | (b[13] >> 1);
  return true;
}

// PSI / private section assembly over transport packets; done() gets each complete section (without the pointer field)
template<class F>
void FeedSection(std::vector<uint8_t>& buf, bool& active, const uint8_t* pl, size_t n, bool pusi, F done)
{
  auto check = [&]()
  {
    while (active && buf.size() >= 3)
    {
      const size_t len = 3 + (static_cast<size_t>(buf[1] & 15) << 8 | buf[2]);
      if (buf[0] == 0xff) // stuffing
      {
        buf.clear();
        active = false;
        return;
      }
      if (buf.size() < len)
        return;
      done(buf.data(), len);
      buf.erase(buf.begin(), buf.begin() + static_cast<long>(len));
      if (buf.empty() || buf[0] == 0xff)
      {
        buf.clear();
        active = false;
      }
    }
  };
  if (pusi)
  {
    if (n < 1 || static_cast<size_t>(pl[0]) + 1 > n)
    {
      buf.clear();
      active = false;
      return;
    }
    const size_t ptr = pl[0];
    if (active && ptr)
    {
      buf.insert(buf.end(), pl + 1, pl + 1 + ptr); // the tail of the section in progress
      check();
    }
    buf.assign(pl + 1 + ptr, pl + n);
    active = true;
    check();
  }
  else if (active)
  {
    buf.insert(buf.end(), pl, pl + n);
    check();
  }
}
} // namespace

void WHEPTransport::DepacketizeMpv(Track& t, RtpPacket& p, int64_t ext, bool disc, OutBox& out, int64_t now)
{
  if (disc)
  {
    // a lost packet: the picture is damaged; there is no way to ask for an I picture (every GOP has one)
    if (t.auActive)
      t.auCorrupt = true;
    if (!m_waitKey)
      m_waitKey = true;
  }
  if (t.auActive && p.ts != t.auTs)
    FinishMpvUnit(t, out, now);
  const auto& pl = p.payload;
  if (pl.size() < 4)
    return;
  size_t off = 4;
  if (pl[0] & 0x04) // T: MPEG-2 video-specific header extension (4 bytes)
    off += 4;
  if (pl.size() <= off)
    return;
  if (!t.auActive)
  {
    t.auActive = true;
    t.au.clear();
    t.auTs = p.ts;
    t.auCorrupt = false;
    t.auKey = false;
    t.auSeq = false;
    t.auAnySlice = true;
    t.auType = '_';
    t.auHasOff = false;
    t.auOff = 0;
    t.auExt = ext;
    // clean start: nothing of the picture was lost before this packet (it begins with a sequence / GOP / picture header)
    const bool hdr = pl.size() >= off + 4 && pl[off] == 0 && pl[off + 1] == 0 && pl[off + 2] == 1 &&
                     (pl[off + 3] == 0xb3 || pl[off + 3] == 0xb8 || pl[off + 3] == 0x00);
    t.auClean = !disc || hdr;
    if (!hdr && disc)
      t.auCorrupt = true;
    const int pt = pl[2] & 7; // picture_coding_type: 1 I, 2 P, 3 B
    t.auType = pt == 1 ? 'I' : (pt == 2 ? 'P' : (pt == 3 ? 'B' : '_'));
    t.auKey = pt == 1;
  }
  if (pl[2] & 0x20) // S: sequence header present
    t.auSeq = true;
  if (p.hasPtsOff)
  {
    t.auHasOff = true;
    t.auOff = p.ptsOff;
  }
  t.auArrival = p.arrival;
  t.au.insert(t.au.end(), pl.begin() + static_cast<long>(off), pl.end());
  if (p.marker)
    FinishMpvUnit(t, out, now);
}

void WHEPTransport::FinishMpvUnit(Track& t, OutBox&, int64_t now)
{
  if (!t.auActive)
    return;
  t.auActive = false;
  StreamStats& st = *t.st;
  bool drop = t.auCorrupt || t.au.empty();
  const bool key = t.auKey;
  int w = 0, h = 0, ar = 0, fr = 0;
  const bool seq = MpegSeqInfo(t.au, w, h, ar, fr);
  if (!drop && m_waitKey)
  {
    // resume at an I picture with its sequence header (the decoder needs it, the picture size comes from it)
    if (key && t.auClean && (seq || m_videoInfo.codec == Codec::Mpeg2))
    {
      m_waitKey = false;
      Log(LOG_DBG, "MPEG-2 video resumes at an I picture");
    }
    else
      drop = true;
  }
  if (drop)
  {
    st.droppedUnits++;
    if (t.auCorrupt && !m_waitKey)
      m_waitKey = true;
    return;
  }
  EsPacket e;
  e.stream = StreamType::Video;
  e.codec = Codec::Mpeg2;
  e.keyframe = key;
  e.frameType = t.auType;
  e.arrivalUs = t.auArrival;
  if (seq)
  {
    VideoInfo& vi = m_videoInfo;
    vi.codec = Codec::Mpeg2;
    vi.width = w;
    vi.height = h;
    // aspect_ratio_information: 1 square samples, 2 / 3 / 4 the display aspect 4:3, 16:9, 2.21:1
    int dn = 0, dd = 0;
    if (ar == 1)
      vi.sarNum = vi.sarDen = 1;
    else if (ar >= 2 && ar <= 4)
    {
      dn = ar == 2 ? 4 : (ar == 3 ? 16 : 221);
      dd = ar == 4 ? 100 : (ar == 2 ? 3 : 9);
      int sn = dn * h, sd = dd * w, g = Gcd(sn, sd);
      vi.sarNum = sn / g;
      vi.sarDen = sd / g;
    }
    static const int kRate[9][2] = {{0, 0}, {24000, 1001}, {24, 1}, {25, 1}, {30000, 1001}, {30, 1}, {50, 1}, {60000, 1001}, {60, 1}};
    if (fr >= 1 && fr <= 8)
    {
      vi.fpsNum = kRate[fr][0];
      vi.fpsDen = kRate[fr][1];
    }
  }
  if (key)
  {
    st.keyframes++;
    e.width = m_videoInfo.width;
    e.height = m_videoInfo.height;
    e.sarNum = m_videoInfo.sarNum;
    e.sarDen = m_videoInfo.sarDen;
    e.fpsNum = m_videoInfo.fpsNum;
    e.fpsDen = m_videoInfo.fpsDen;
  }
  else if (t.auType == 'B')
    st.bframes++;
  st.units++;
  e.data = std::move(t.au);
  t.au.clear();
  EmitUnit(t, std::move(e), t.auExt, t.auHasOff, t.auOff, now);
}

// MP2T track: the RTP payloads are transport stream packets (1..7 per RTP packet); the marker bit tells that the stream
// restarted (new start event / PMT)
void WHEPTransport::DepacketizeTs(Track& t, RtpPacket& p, int64_t ext, bool disc, OutBox&, int64_t now)
{
  if (!m_data)
    return;
  DataCtx& dc = *m_data;
  if (p.marker)
    dc.Reset();
  else if (disc)
    dc.Gap();
  if (!AnchorUsable(t))
    return; // no timeline of the server: the units cannot be placed
  const auto& pl = p.payload;
  if (pl.empty() || pl.size() % 188)
  {
    t.st->droppedUnits++;
    return;
  }
  const int64_t rtpTl = (static_cast<int64_t>(static_cast<int32_t>(t.firstTs - t.anchorTs0)) + ext) * 90000 / t.anchorClock;
  std::vector<DataStream> known;
  {
    std::lock_guard<std::mutex> lk(m_infoMutex);
    known = m_dataStreams;
  }
  auto emit = [&](DataCtx::Kind k, int pid, std::vector<uint8_t>&& data, bool hasPts, int64_t pts)
  {
    int64_t tl = rtpTl;
    if (hasPts)
    {
      // the 33 bit PTS closest to the RTP time of the unit
      int64_t d = (pts - rtpTl) & ((int64_t(1) << 33) - 1);
      if (d >= (int64_t(1) << 32))
        d -= int64_t(1) << 33;
      tl = rtpTl + d;
    }
    t.st->units++;
    EmitData(k == DataCtx::Sub ? StreamType::Subtitle : (k == DataCtx::Tt ? StreamType::Teletext : StreamType::Ait), pid,
             std::move(data), tl, p.arrival);
  };
  for (size_t o = 0; o + 188 <= pl.size(); o += 188)
  {
    const uint8_t* b = &pl[o];
    if (b[0] != 0x47 || (b[1] & 0x80)) // sync lost / transport error
    {
      t.st->droppedUnits++;
      continue;
    }
    const int pid = ((b[1] & 0x1f) << 8) | b[2];
    const bool pusi = (b[1] & 0x40) != 0;
    const int afc = (b[3] >> 4) & 3;
    const int cc = b[3] & 15;
    if (!(afc & 1))
      continue; // adaptation field only (the PCR packets)
    size_t pos = 4;
    if (afc & 2)
      pos += 1 + b[4];
    if (pos >= 188)
      continue;
    auto es = dc.es.find(pid);
    if (pid != 0 && pid != dc.pmtPid && es == dc.es.end())
      continue;
    auto cit = dc.cc.find(pid);
    if (cit != dc.cc.end())
    {
      if (cc == cit->second)
        continue; // duplicate
      if (cc != ((cit->second + 1) & 15))
      {
        // continuity error: what was being assembled on this PID is damaged
        if (pid == 0)
          dc.patActive = false, dc.pat.clear();
        else if (pid == dc.pmtPid)
          dc.pmtActive = false, dc.pmt.clear();
        else if (es != dc.es.end())
          es->second.active = false, es->second.buf.clear();
        t.st->lost++;
      }
    }
    dc.cc[pid] = cc;
    const uint8_t* pay = b + pos;
    const size_t pn = 188 - pos;
    if (pid == 0)
    {
      FeedSection(dc.pat, dc.patActive, pay, pn, pusi,
                  [&](const uint8_t* s, size_t n)
                  {
                    if (s[0] != 0 || n < 12)
                      return;
                    for (size_t i = 8; i + 4 + 4 <= n; i += 4)
                      if ((s[i] << 8 | s[i + 1]) != 0)
                      {
                        const int pm = ((s[i + 2] & 0x1f) << 8) | s[i + 3];
                        if (pm != dc.pmtPid)
                        {
                          dc.pmtPid = pm;
                          dc.pmtVer = -1;
                        }
                        break;
                      }
                  });
      continue;
    }
    if (pid == dc.pmtPid)
    {
      FeedSection(dc.pmt, dc.pmtActive, pay, pn, pusi,
                  [&](const uint8_t* s, size_t n)
                  {
                    if (s[0] != 2 || n < 16)
                      return;
                    const int ver = (s[5] >> 1) & 31;
                    if (ver == dc.pmtVer)
                      return;
                    dc.pmtVer = ver;
                    size_t i = 12 + (((s[10] & 15) << 8) | s[11]);
                    std::string desc;
                    while (i + 5 <= n - 4)
                    {
                      const int st = s[i], ep = ((s[i + 1] & 0x1f) << 8) | s[i + 2];
                      const size_t il = ((s[i + 3] & 15) << 8) | s[i + 4];
                      DataCtx::Kind k = DataCtx::None;
                      for (size_t d = i + 5; d + 2 <= i + 5 + il && d + 2 <= n - 4; d += 2 + s[d + 1])
                      {
                        if (s[d] == 0x59)
                          k = DataCtx::Sub;
                        else if (s[d] == 0x56)
                          k = DataCtx::Tt;
                        else if (s[d] == 0x6f && k == DataCtx::None)
                          k = DataCtx::Ait;
                      }
                      if (k == DataCtx::None && st == 0x05)
                        k = DataCtx::Ait;
                      for (const auto& ds : known) // the start event's list is authoritative
                        if (ds.pid == ep)
                          k = ds.kind == DataStream::Subtitle ? DataCtx::Sub
                              : ds.kind == DataStream::Teletext ? DataCtx::Tt : DataCtx::Ait;
                      if (k != DataCtx::None)
                      {
                        dc.es[ep].kind = k;
                        desc += " " + std::to_string(ep) + (k == DataCtx::Sub ? "=dvbsub" : (k == DataCtx::Tt ? "=teletext" : "=ait"));
                      }
                      i += 5 + il;
                    }
                    Log(LOG_DBG, "MP2T PMT version " + std::to_string(ver) + ":" + desc);
                  });
      continue;
    }
    DataCtx::Es& e = es->second;
    if (e.kind == DataCtx::Ait)
    {
      FeedSection(e.buf, e.active, pay, pn, pusi,
                  [&](const uint8_t* s, size_t n)
                  {
                    if (n < 8)
                      return;
                    // the section without its CRC_32, like the HTSP HBBTV packet
                    emit(DataCtx::Ait, pid, std::vector<uint8_t>(s, s + n - 4), false, 0);
                  });
      continue;
    }
    // PES packets (DVB subtitles, teletext)
    auto deliver = [&]() // e.buf holds one whole PES packet
    {
      size_t payload = 0;
      bool hasPts = false;
      int64_t pts = 0;
      if (PesParse(e.buf, payload, hasPts, pts) && payload < e.buf.size())
      {
        std::vector<uint8_t> data(e.buf.begin() + static_cast<long>(payload), e.buf.end());
        if (e.kind == DataCtx::Sub)
        {
          // EN 300 743: data_identifier 0x20, subtitle_stream_id 0x00, segments, end_of_PES_data_field_marker 0xff;
          // the decoder gets the segments (as FFmpeg's demuxer delivers them)
          if (data.size() >= 2 && data[0] == 0x20 && data[1] == 0x00)
            data.erase(data.begin(), data.begin() + 2);
          if (!data.empty() && data.back() == 0xff)
            data.pop_back();
        }
        if (!data.empty())
          emit(e.kind, pid, std::move(data), hasPts, pts);
      }
      e.buf.clear();
      e.active = false;
    };
    if (pusi)
    {
      if (e.active && !e.buf.empty())
        deliver(); // an unbounded PES (length 0) ends where the next one starts
      e.buf.assign(pay, pay + pn);
      e.active = true;
    }
    else if (e.active)
      e.buf.insert(e.buf.end(), pay, pay + pn);
    else
      continue;
    if (e.buf.size() > (1u << 20)) // a PES packet which never ends (length 0): bounded
    {
      e.buf.clear();
      e.active = false;
      t.st->droppedUnits++;
      continue;
    }
    if (e.active && e.buf.size() >= 6 && (e.buf[4] || e.buf[5]))
    {
      const size_t want = 6 + ((static_cast<size_t>(e.buf[4]) << 8) | e.buf[5]);
      if (e.buf.size() >= want)
      {
        e.buf.resize(want);
        deliver();
      }
    }
  }
  (void)now;
}

// a unit of the MP2T track, ready to go to the application once the stream time of its epoch is known
void WHEPTransport::EmitData(StreamType st, int pid, std::vector<uint8_t>&& data, int64_t tl, int64_t arrival)
{
  if (m_dataPending.size() > 512)
    m_dataPending.pop_front();
  m_dataPending.push_back(DataOut{st, pid, std::move(data), tl, arrival, m_curEpoch});
  FlushData(arrival);
}

// timeline position (90 kHz, 0 = the RTP timestamp ts0 of the start event) -> the emitted stream time of the video and
// audio units (same mapping as FinalizeUnit). false: not possible yet (the first unit of the epoch has not been emitted)
bool WHEPTransport::MapTimeline(int64_t tl, int64_t& ticks, uint32_t& segId)
{
  std::lock_guard<std::mutex> lk(m_infoMutex);
  if (m_mapEpoch != m_curEpoch)
    return false;
  const TlSeg* sg = nullptr;
  for (auto it = m_segs.rbegin(); it != m_segs.rend(); ++it)
  {
    if (it->epoch != m_curEpoch)
      continue;
    sg = &*it;
    if (it->fromTl - 90000 <= tl)
      break;
  }
  int64_t raw;
  if (sg)
  {
    raw = sg->pts0 + sg->dir * tl * sg->rate / 100;
    segId = sg->id;
  }
  else
  {
    raw = tl - m_baseTl;
    segId = 0;
  }
  ticks = raw + m_dtsShift;
  return true;
}

void WHEPTransport::FlushData(int64_t)
{
  while (!m_dataPending.empty())
  {
    DataOut& d = m_dataPending.front();
    if (d.epoch != m_curEpoch)
    {
      m_dataPending.pop_front();
      continue;
    }
    {
      std::lock_guard<std::mutex> lk(m_infoMutex);
      if (m_awaitSeg || d.tl < m_dropBeforeTl)
      {
        // before a seek: not for the player (a seek that never gets its timeline event: the video side times out)
        if (!(m_awaitSeg && m_awaitReplied && NowUs() > m_awaitSegUntilUs))
        {
          m_dataPending.pop_front();
          continue;
        }
      }
    }
    int64_t ticks = 0;
    uint32_t seg = 0;
    if (!MapTimeline(d.tl, ticks, seg))
      return; // wait for the video / audio of the epoch
    EsPacket e;
    e.stream = d.st;
    e.pid = d.pid;
    e.data = std::move(d.data);
    e.dts = e.pts = ticks;
    e.epoch = d.epoch;
    e.seg = seg;
    e.arrivalUs = d.arrival;
    e.mid = "mp2t";
    e.keyframe = true;
    m_dataPending.pop_front();
    if (m_mp2t && !m_mp2t->loggedFirst)
    {
      m_mp2t->loggedFirst = true;
      Log(LOG_INFO, std::string("first MP2T unit emitted: ") + (e.stream == StreamType::Subtitle ? "subtitle" : (e.stream == StreamType::Teletext ? "teletext" : "AIT")) +
                        " pid " + std::to_string(e.pid) + " dts " + std::to_string(ticks / 90) + " ms");
    }
    if (m_onPacket)
      m_onPacket(std::move(e));
  }
}

// start event member "mp2t": the streams of the transport stream
void WHEPTransport::ParseDataStreams(const Json& j, StartEvent& ev)
{
  const Json* ts = j.Get("mp2t");
  if (!ts || ts->type != Json::Obj)
    return;
  if (const Json* st = ts->Get("streams"))
    for (const auto& e : st->a)
    {
      DataStream d;
      const std::string c = e.Str_("codec");
      d.index = static_cast<int>(e.Num_("index", -1));
      d.pid = static_cast<int>(e.Num_("pid"));
      if (c == "DVBSUB")
      {
        d.kind = DataStream::Subtitle;
        d.lang = e.Str_("lang");
        d.subtitlingType = static_cast<int>(e.Num_("subtitling_type"));
        d.compositionId = static_cast<int>(e.Num_("composition_id"));
        d.ancillaryId = static_cast<int>(e.Num_("ancillary_id"));
      }
      else if (c == "TELETEXT")
      {
        d.kind = DataStream::Teletext;
        if (const Json* pg = e.Get("pages"))
          for (const auto& x : pg->a)
          {
            DataStream::Page pp;
            pp.lang = x.Str_("lang");
            pp.type = static_cast<int>(x.Num_("type"));
            pp.page = static_cast<int>(x.Num_("page"));
            d.pages.push_back(pp);
          }
      }
      else if (c == "AIT")
      {
        d.kind = DataStream::Ait;
        d.applicationType = static_cast<int>(e.Num_("application_type"));
      }
      else
        continue;
      ev.dataStreams.push_back(d);
    }
}

// ---- timeline

// The server's anchors (timeline 0 <-> RTP timestamp) of the start / audio events give the original
// timeline of both tracks: DTS = (ts - ts0) / clock, no RTCP SR needed. Without them (older server) the
// sender reports are the time base.
bool WHEPTransport::AnchorUsable(const Track& t)
{
  return t.anchorValid && t.anchorClock > 0 && (t.type == StreamType::Video || t.anchorPt < 0 || t.anchorPt == t.curPt);
}

void WHEPTransport::ApplyAnchors(const Json& j, bool isStart)
{
  std::lock_guard<std::mutex> lk(m_mutex);
  if (!m_cfg.useAnchors)
  {
    m_serverAnchors = -1;
    return;
  }
  bool any = false;
  auto num = [](const Json* o, const char* k, double& v) -> bool
  {
    const Json* x = o ? o->Get(k) : nullptr;
    if (!x || x->type != Json::Num)
      return false;
    v = x->n;
    return true;
  };
  double ts0, clock;
  const Json* v = j.Get("video");
  if (v && v->type == Json::Obj && num(v, "ts0", ts0))
  {
    // the video of this epoch is on the "video" (H.264 / H.265) or the "mpv" (MPEG-1/2) m-line
    Track* vt = (m_mpv && v->Str_("mid", "video") == "mpv") ? m_mpv.get() : m_video.get();
    vt->anchorValid = true;
    vt->anchorTs0 = static_cast<uint32_t>(static_cast<int64_t>(ts0));
    vt->anchorClock = num(v, "clock", clock) ? static_cast<int>(clock) : 90000;
    any = true;
  }
  const Json* ts = j.Get("mp2t");
  if (ts && ts->type == Json::Obj && m_mp2t && num(ts, "ts0", ts0))
  {
    m_mp2t->anchorValid = true;
    m_mp2t->anchorTs0 = static_cast<uint32_t>(static_cast<int64_t>(ts0));
    m_mp2t->anchorClock = num(ts, "clock", clock) ? static_cast<int>(clock) : 90000;
  }
  const Json* a = j.Get("audio");
  if (a && a->type == Json::Obj && num(a, "ts0", ts0))
  {
    // the anchor belongs to the track of the event's mid (the first m-line when the server names none)
    Track* at = AudioTrackByMid(a->Str_("mid", "audio"));
    if (at)
    {
      at->anchorValid = true;
      at->anchorTs0 = static_cast<uint32_t>(static_cast<int64_t>(ts0));
      at->anchorClock = num(a, "clock", clock) ? static_cast<int>(clock) : (num(a, "rate", clock) ? static_cast<int>(clock) : 48000);
      at->anchorPt = static_cast<int>(a->Num_("pt", -1));
      any = true;
    }
    else
      Log(LOG_WARN, "anchor of the unknown audio track " + a->Str_("mid", "audio"));
  }
  if (isStart)
    m_serverAnchors = any ? 1 : (m_serverAnchors == 1 ? 1 : -1);
  if (any)
    Log(LOG_DBG, "server timeline anchors received");
}

// can the unit of this track be given its timestamp now?
bool WHEPTransport::Ready(Track& t, int64_t now)
{
  if (AnchorUsable(t))
  {
    // the dts is the server's stream time: wait (briefly) for the first timeline event of the session
    if (now - t.firstArrival < 300000)
    {
      std::lock_guard<std::mutex> lk(m_infoMutex);
      if (m_segs.empty())
        return false;
    }
    return true;
  }
  if (!t.haveTs)
    return false;
  if (m_serverAnchors == -1)
    return EnsureSync(t, now); // older server: sender reports
  if (now - t.firstArrival > int64_t(m_cfg.srWaitMs) * 1000)
    return EnsureSync(t, now); // the anchors did not come in time: SR (or arrival) as the fallback
  return t.haveSync && m_serverAnchors == 0 ? true : false;
}

// SR-derived wall time of the first unit of a track (NTP of the report + the RTP distance), 0: no report yet
static int64_t SrTime0Impl(rtc::RtcpReceivingSession* rr, uint32_t firstTs, int clock)
{
  if (!rr)
    return 0;
  auto s = rr->getSyncTimestamps();
  if (s.ntpTimestamp == 0)
    return 0;
  int64_t ntpUs = static_cast<int64_t>(s.ntpTimestamp >> 32) * 1000000 +
                  static_cast<int64_t>(((s.ntpTimestamp & 0xffffffffull) * 1000000) >> 32);
  int32_t dts = static_cast<int32_t>(firstTs - static_cast<uint32_t>(s.rtpTimestamp));
  return ntpUs + static_cast<int64_t>(dts) * 1000000 / clock;
}
#define SrTime0(T) SrTime0Impl((T).rr.get(), (T).firstTs, (T).clock)

// Sender reports of different tracks can carry unrelated NTP clocks (seen with a MediaMTX camera: video and audio
// differed by ~165 s). Two tracks of one session are in sync only if (SR time - arrival time) of their first units
// agrees; if it differs by more than kSrPlausibleUs the reports are distrusted and the tracks are aligned by their
// arrival times instead.

// One time base per session. m_syncDom: 0 undecided, 1 "SR domain" (the report NTP clock, shifted by m_domOff), 2 "arrival
// domain" (local monotonic arrival time of the first unit). A track without a report in the SR domain is placed with the
// arrival offset of an already running peer (t0 = firstArrival + refOff), so all tracks of a session always share one domain.
// In the arrival domain every track uses its arrival time until ALL tracks have a report; then TrySrSwitch moves them all
// to the SR domain at once (the first track keeps its position, the others get the relative skew of the reports).
bool WHEPTransport::EnsureSync(Track& t, int64_t now)
{
  if (t.haveSync)
    return true;
  if (!t.haveTs)
    return false;
  const char* name = t.type == StreamType::Video ? "video" : "audio";
  const int64_t tusSr = SrTime0(t); // NTP domain, 0: no report yet
  const bool timedOut = now - t.firstArrival > int64_t(m_cfg.srWaitMs) * 1000;
  bool allSr = tusSr != 0; // every track which received packets has a report
  bool implausible = false;
  bool haveRef = false;
  int64_t refOff = 0;
  const int64_t offT = tusSr - t.firstArrival; // SR clock minus the local monotonic clock
  for (Track* o : AllTracks())
  {
    if (o == &t || !o->haveTs || o == m_mp2t.get())
      continue;
    if (o->haveSync)
    {
      if (!haveRef)
      {
        haveRef = true;
        refOff = o->t0us - o->firstArrival;
      }
      continue;
    }
    int64_t so = SrTime0(*o);
    if (so == 0)
      allSr = false;
    else if (tusSr != 0 && std::llabs((so - o->firstArrival) - offT) > kSrPlausibleUs)
      implausible = true;
  }
  if (m_syncDom == 0)
  {
    if (allSr)
    {
      if (implausible)
      {
        m_syncDom = 2;
        m_srDistrust = true;
        Log(LOG_WARN, "RTCP sender reports of the tracks disagree by more than " + std::to_string(kSrPlausibleUs / 1000000) +
                          " s: distrusting them, tracks aligned by arrival time");
      }
      else
        m_syncDom = 1;
    }
    else if (!timedOut)
      return false; // wait (bounded by the SR wait) for the report of every track
    else
      m_syncDom = 2;
  }
  int64_t tus;
  if (m_syncDom == 1)
  {
    int64_t cand = tusSr != 0 ? tusSr + m_domOff : 0;
    if (cand != 0 && haveRef && std::llabs((cand - t.firstArrival) - refOff) > kSrPlausibleUs)
    {
      Log(LOG_WARN, std::string(name) + " RTCP sender report disagrees with the other track(s) by more than " +
                        std::to_string(kSrPlausibleUs / 1000000) + " s: aligned by arrival time");
      tus = t.firstArrival + refOff;
      t.syncSrc = "arrival (SR implausible)";
    }
    else if (cand != 0)
    {
      tus = cand;
      t.syncSrc = "RTCP SR";
      Log(LOG_INFO, std::string(name) + " time base from RTCP sender report after " +
                        std::to_string((now - t.firstArrival) / 1000) + " ms");
    }
    else
    {
      // same domain as the running peer; the late report moves it (WorkerLoop)
      tus = haveRef ? t.firstArrival + refOff : t.firstArrival;
      t.syncSrc = "arrival (NO SR)";
      Log(LOG_WARN, std::string(name) + " time base from arrival time (no RTCP sender report in time)");
    }
  }
  else
  {
    tus = t.firstArrival;
    t.syncSrc = tusSr != 0 ? "arrival (SR pending)" : "arrival (NO SR)";
    if (tusSr == 0)
      Log(LOG_WARN, std::string(name) + " time base from arrival time (no RTCP sender report in time): all tracks use arrival "
                                        "time until every track has a report");
  }
  t.t0us = tus;
  t.haveSync = true;
  return true;
}

// Arrival domain -> SR domain, once every synchronised track has a sender report: all tracks at once, so that no two
// tracks are ever in different clock domains. Caller holds m_mutex.
void WHEPTransport::TrySrSwitch(int64_t now)
{
  if (m_syncDom != 2 || m_srDistrust)
    return;
  std::vector<Track*> ts;
  for (Track* o : AllTracks())
    if (o->haveSync && o != m_mp2t.get() && std::string(o->syncSrc).rfind("arrival", 0) == 0)
      ts.push_back(o);
  if (ts.empty())
    return;
  std::vector<int64_t> sr;
  int64_t lo = INT64_MAX, hi = INT64_MIN;
  for (Track* o : ts)
  {
    int64_t v = SrTime0(*o);
    if (v == 0)
      return; // not all reports there yet
    sr.push_back(v);
    int64_t off = v - o->firstArrival;
    lo = std::min(lo, off);
    hi = std::max(hi, off);
  }
  if (hi - lo > kSrPlausibleUs)
  {
    m_srDistrust = true;
    Log(LOG_WARN, "RTCP sender reports of the tracks disagree by more than " + std::to_string(kSrPlausibleUs / 1000000) +
                      " s: staying with arrival time");
    return;
  }
  const int64_t refSrOff = sr[0] - ts[0]->firstArrival;
  m_domOff = -refSrOff;
  for (size_t i = 0; i < ts.size(); i++)
  {
    Track* o = ts[i];
    int64_t nt0 = sr[i] + m_domOff;
    Log(LOG_INFO, std::string(o->type == StreamType::Video ? "video" : "audio") +
                      " time base moved to the RTCP sender report by " + std::to_string((nt0 - o->t0us) / 1000) + " ms");
    o->t0us = nt0;
    o->syncSrc = "RTCP SR";
    auto sy = o->rr ? o->rr->getSyncTimestamps() : rtc::RtcpReceivingSession::SyncTimestamps{};
    o->lastSrNtp = sy.ntpTimestamp;
  }
  m_syncDom = 1;
  (void)now;
}

// A unit far ahead of the last one on the timeline, without a new timeline segment announced yet
// (pause -> resume, seek): the control channel can be slower than the media. Hold it back briefly
// until the timeline event arrives, its stream time depends on it.
bool WHEPTransport::HoldForSegment(Track& t, int64_t ext, int64_t now)
{
  if (!AnchorUsable(t))
    return false;
  int64_t d = static_cast<int64_t>(static_cast<int32_t>(t.firstTs - t.anchorTs0)) + ext;
  int64_t tl = d * 90000 / t.anchorClock;
  uint32_t id = 0;
  bool epochSeg = false;
  {
    std::lock_guard<std::mutex> lk(m_infoMutex);
    for (auto it = m_segs.rbegin(); it != m_segs.rend(); ++it)
    {
      if (it->epoch != m_curEpoch)
        continue;
      epochSeg = true;
      if (it->fromTl - 90000 <= tl)
      {
        id = it->id;
        break;
      }
    }
  }
  const char* why = nullptr;
  if (!epochSeg)
    why = "no timeline event of the subscription";
  else if (t.lastTl != NOPTS && tl > t.lastTl + 22500 && id == t.lastSeg)
    why = "jumps ahead without a timeline event";
  if (!why)
    return false;
  if (!t.holdSince)
    t.holdSince = now;
  if (now - t.holdSince > 300000)
  {
    Log(LOG_WARN, std::string(t.type == StreamType::Video ? "video " : "audio ") + why + ", continuing");
    return false;
  }
  return true;
}

// Units waiting for the time base or a timeline segment: bounded in count and bytes (the oldest go first)
void WHEPTransport::PushPending(Track& t, EsPacket&& pkt, int64_t ext, bool hasOff, int32_t off)
{
  static const size_t kMaxPendingBytes = 32u << 20;
  t.pending.push_back(Track::Out{std::move(pkt), ext, hasOff, off});
  size_t bytes = 0;
  if (t.pending.size() > 16)
    for (const auto& q : t.pending)
      bytes += q.pkt.data.size();
  while (t.pending.size() > 600 || (bytes > kMaxPendingBytes && t.pending.size() > 1))
  {
    bytes -= std::min(bytes, t.pending.front().pkt.data.size());
    t.pending.pop_front();
    t.st->droppedUnits++;
  }
}

// the one routine which hands queued units on (EmitUnit and the worker): honours HoldForSegment
void WHEPTransport::DrainPending(Track& t, int64_t now)
{
  while (!t.pending.empty())
  {
    if (HoldForSegment(t, t.pending.front().ext, now))
      break;
    Track::Out o = std::move(t.pending.front());
    t.pending.pop_front();
    t.holdSince = 0;
    FinalizeUnit(t, std::move(o.pkt), o.ext, o.hasOff, o.off);
  }
}

void WHEPTransport::EmitUnit(Track& t, EsPacket&& pkt, int64_t ext, bool hasOff, int32_t off, int64_t now)
{
  if (!Ready(t, now))
  {
    PushPending(t, std::move(pkt), ext, hasOff, off);
    return;
  }
  DrainPending(t, now);
  if (!t.pending.empty() || HoldForSegment(t, ext, now))
  {
    PushPending(t, std::move(pkt), ext, hasOff, off);
    return;
  }
  t.holdSince = 0;
  FinalizeUnit(t, std::move(pkt), ext, hasOff, off);
}

void WHEPTransport::FinalizeUnit(Track& t, EsPacket&& pkt, int64_t ext, bool hasOff, int32_t off)
{
  int64_t ticks;
  const bool anchored = AnchorUsable(t);
  int64_t tl = 0, tus = 0;
  uint32_t segId = 0;
  if (anchored)
  {
    // the server's own timeline: (ts - ts0) / clock
    int64_t d = static_cast<int64_t>(static_cast<int32_t>(t.firstTs - t.anchorTs0)) + ext;
    tl = d * 90000 / t.anchorClock;
    if (!m_haveBaseTl)
    {
      m_haveBaseTl = true;
      m_baseTl = tl - 3600LL * 90000; // legacy base (no timeline events): headroom for a start before 0
    }
    t.syncSrc = "server anchor (ts0, clock)";
    std::lock_guard<std::mutex> lk(m_infoMutex);
    if (m_awaitSeg && m_awaitReplied && NowUs() > m_awaitSegUntilUs)
    {
      Log(LOG_WARN, "no timeline event after the seek reply, continuing");
      m_awaitSeg = false;
    }
    if (m_awaitSeg || tl < m_dropBeforeTl)
      return; // media of before the seek (or still in flight): not for Kodi
    const TlSeg* sg = nullptr;
    for (auto it = m_segs.rbegin(); it != m_segs.rend(); ++it)
    {
      if (it->epoch != m_curEpoch)
        continue;
      sg = &*it; // (the earliest one of the epoch is kept for units before it)
      if (it->fromTl - 90000 <= tl)
        break;
    }
    int64_t raw;
    int kind;
    if (sg)
    {
      raw = sg->pts0 + sg->dir * tl * sg->rate / 100;
      segId = sg->id;
      kind = 1;
    }
    else
    {
      raw = tl - m_baseTl;
      kind = 0;
    }
    if (m_mapEpoch != m_curEpoch || m_mapKind != kind)
    {
      // first unit of a subscription (or of the timeline events): its stream time starts anew, continue
      // the emitted time where the last unit stopped
      int64_t last = m_lastDts;
      m_dtsShift = (last != NOPTS && m_mapEpoch != 0xffffffffu) ? (last + 3600) - raw : 0;
      if (m_mapEpoch != m_curEpoch || m_mapKind < 0)
        Log(LOG_INFO, "dts domain: epoch " + std::to_string(m_curEpoch) + " stream time " + std::to_string(raw / 90) +
                          " ms, shift " + std::to_string(m_dtsShift / 90) + " ms (" + (kind ? "timeline events" : "legacy base") + ")");
      m_mapEpoch = m_curEpoch;
      m_mapKind = kind;
    }
    ticks = raw + m_dtsShift;
  }
  else
  {
    tus = t.t0us + ext * 1000000 / t.clock;
    if (!m_haveBase)
    {
      m_haveBase = true;
      m_baseUs = tus - 3600LL * 1000000;
    }
    ticks = (tus - m_baseUs) * 9 / 100;
    std::lock_guard<std::mutex> lk(m_infoMutex);
    m_mapEpoch = m_curEpoch; // no stream time without the server's anchors: the timeshift position is not usable
    m_mapKind = 0;
  }
  if (segId != t.lastSeg)
  {
    // a new timeline segment (seek / live / resume / subscription): the time may jump
    Log(LOG_INFO, std::string(t.type == StreamType::Video ? "video" : "audio") + " timeline segment " + std::to_string(t.lastSeg) + " -> " +
                      std::to_string(segId) + ": tl " + std::to_string(tl / 90) + " ms (last " + std::to_string(t.lastTl == NOPTS ? -1 : t.lastTl / 90) +
                      "), dts " + std::to_string(ticks / 90) + " ms");
    if (t.lastSeg != 0 && segId != 0)
      t.lastTicks = NOPTS;
    t.lastSeg = segId;
  }
  if (t.lastTicks != NOPTS && ticks <= t.lastTicks)
    ticks = t.lastTicks + 1; // never backwards
  t.lastTicks = ticks;
  if (anchored)
    t.lastTl = tl;
  pkt.seg = segId;
  pkt.dts = ticks;
  pkt.pts = (t.type == StreamType::Video) ? (hasOff ? ticks + off : (m_cfg.generic && pkt.frameType != 'B' ? ticks : NOPTS)) : ticks;
  pkt.epoch = m_curEpoch;
  m_lastDts = ticks;
  if (!t.loggedFirst)
  {
    t.loggedFirst = true;
    Log(LOG_INFO, std::string("first ") + (t.type == StreamType::Video ? "video" : "audio") + " unit emitted: dts " +
                      std::to_string(ticks / 90) + " ms pts " +
                      (pkt.pts == NOPTS ? std::string("-") : std::to_string(pkt.pts / 90) + " ms") + " (time base: " +
                      t.syncSrc + ", rtp ts " + std::to_string(ext) + ", clock " + std::to_string(t.clock) + ")");
  }
  if (m_onPacket)
    m_onPacket(std::move(pkt));
}

// ---------------------------------------------------------------- self test

int WHEPTransport::SelfTest(std::string& out)
{
  int fails = 0;
  char b[256], line[400];
  auto check = [&](bool ok, const char* what)
  {
    snprintf(line, sizeof(line), "  %-40.100s %s\n", what, ok ? "ok" : "FAILED");
    out += line;
    if (!ok)
      fails++;
  };
  check(DigestResponse("Mufasa", "Circle Of Life", "testrealm@host.com", "dcd98b7102dd2f0e8b11d0f600bfb0c093",
                       "GET", "/dir/index.html", "auth", "00000001", "0a4f113b") ==
            "6629fae49393a05397450978507c4ef1",
        "digest (RFC 2617 vector)");
  check(Base64("Aladdin:open sesame") == "QWxhZGRpbjpvcGVuIHNlc2FtZQ==", "basic base64");
  Json j;
  check(ParseJson("{\"id\":3,\"type\":\"reply\",\"ok\":true,\"caps\":[\"a\",\"b\"],\"x\":{\"y\":\"z\\n\"}}", j) &&
            j.Num_("id") == 3 && j.Bool_("ok") && j.Get("caps")->a.size() == 2 && j.Get("x")->Str_("y") == "z\n",
        "json parser");
  // x264 1280x720 High@3.1 SPS
  static const uint8_t sps[] = {0x67, 0x64, 0x00, 0x1f, 0xac, 0xd9, 0x40, 0x50, 0x05, 0xbb, 0x01, 0x6c,
                                0x80, 0x00, 0x00, 0x03, 0x00, 0x80, 0x00, 0x00, 0x1e, 0x07, 0x8c, 0x18, 0xcb};
  VideoInfo vi;
  bool ok = ParseSps(sps, sizeof(sps), vi);
  snprintf(b, sizeof(b), "sps parser (%dx%d)", vi.width, vi.height);
  check(ok && vi.width == 1280 && vi.height == 720, b);
  static const uint8_t slB[] = {0x41, 0x9a, 0x24}; // slice: first_mb 0, slice_type ue
  (void)slB;
  // SPS sanity: a crop larger than the picture is rejected, not handed on as a negative / huge size
  {
    static const uint8_t cropSps[] = {0x67, 0x64, 0x00, 0x1f, 0xac, 0xd9, 0x40, 0x50, 0x05, 0xbb, 0x01, 0x6c,
                                      0x80, 0x00, 0x00, 0x03, 0x00, 0x80, 0x00, 0x00, 0x1e, 0x07, 0x8c, 0x18, 0xcb};
    uint8_t bad[sizeof(cropSps)];
    memcpy(bad, cropSps, sizeof(bad));
    for (size_t i = 8; i < 14; i++) // garbage in the size / crop fields
      bad[i] = 0xff;
    VideoInfo v2;
    check(!ParseSps(bad, sizeof(bad), v2) || (v2.width >= 16 && v2.height >= 16), "sps with garbage: no negative size");
  }
  // RTP receive path: SSRC lock, RFC 3550 A.1 probation, access unit caps
  {
    Config cfg;
    WHEPTransport t(cfg);
    OutBox out;
    RtpPacket p;
    Track& v = *t.m_video;
    auto pk = [&](uint32_t ssrc, uint16_t seq, int pt = 96)
    {
      p = RtpPacket();
      p.pt = static_cast<uint8_t>(pt);
      p.seq = seq;
      return t.AcceptRtp(v, ssrc, p, out, 1000);
    };
    t.m_videoPts[96] = VideoFmt();
    check(!pk(0x77, 1, 97) && !v.haveSsrc, "rtp: RTX payload type does not lock the SSRC");
    check(pk(0xA, 100) && v.haveSsrc && v.ssrc == 0xA, "rtp: first packet locks the SSRC");
    check(!pk(0xB, 5) && !pk(0xB, 6) && v.ssrc == 0xA, "rtp: new SSRC is on probation");
    check(!pk(0xB, 5) && !pk(0xB, 9) && !pk(0xB, 10) && v.ssrc == 0xA, "rtp: probation needs consecutive numbers");
    check(pk(0xB, 11) && v.ssrc == 0xB && !v.started && out.pli, "rtp: restarted stream is taken after 3 packets");
    v.started = true;
    v.highExt = (int64_t(16) << 16) + 200;
    check(pk(0xB, 190) && pk(0xB, 250), "rtp: reordering / small gaps stay on the track");
    check(!pk(0xB, 40000) && !pk(0xB, 40001), "rtp: a sequence jump is on probation");
    check(pk(0xB, 40002) && !v.started, "rtp: sequence jump resynchronizes");
    v.started = true;
    v.highExt = (int64_t(16) << 16) + 40002;
    check(!pk(0xB, 30000) && !pk(0xB, 30001) && pk(0xB, 30002) && !v.started, "rtp: backward jump resynchronizes too");
    // buffer caps
    v.au.assign((16u << 20) + 10, 1);
    v.auActive = true;
    OutBox o2;
    t.CapBuffers(v, 1234, o2, 5000000);
    check(v.au.empty() && !v.auActive && v.dropAu && v.dropTs == 1234 && o2.pli, "caps: oversized video AU dropped, PLI");
    Track& a = *t.m_audio;
    a.abuf.assign((1u << 20) + 10, 1);
    t.CapBuffers(a, 77, o2, 5000000);
    check(a.abuf.empty() && a.dropAu, "caps: oversized audio buffer dropped");
  }
  return fails;
}

} // namespace whep
} // namespace tvheadend

// transport-wide-cc / REMB helpers (plain C, shared with the server; included so every build target of this file needs no extra source)
#include "whep_bwe.c"
