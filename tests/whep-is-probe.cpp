// Exercises the inputstream.whep playback engine like Kodi's VideoPlayer would, without Kodi:
//   Open -> GetStreamIds/GetStream -> OpenStream(selected) + EnableStream(false) for the rest -> DemuxRead loop,
//   optional PosTime (seek), pause/resume, stream change handling. SPDX-License-Identifier: GPL-2.0-or-later
#include "WhepSession.h"
#include <memory>
#include <atomic>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <thread>

using namespace whepis;

static void ListStreams(Session& s, std::vector<StreamInfo>& st)
{
  st = s.Streams();
  for (const auto& i : st)
    printf("  stream %u %s %s %dx%d aspect %.3f ch %d lang '%s' name '%s'%s%s%s%s\n", i.id,
           i.video ? "video" : (i.subtitle ? "subtitle" : (i.teletext ? "teletext" : "audio")),
           i.codec.c_str(), i.width, i.height, i.aspect, i.channels, i.lang.c_str(), i.name.c_str(),
           i.isDefault ? " [default]" : "", i.visualImpaired ? " [visual-impaired]" : "",
           i.hearingImpaired ? " [hearing-impaired]" : "", i.accepted ? "" : " [declined]");
  for (const auto& i : st)
    if (!i.extradata.empty())
    {
      printf("    stream %u extradata %zu bytes:", i.id, i.extradata.size());
      for (size_t k = 0; k < i.extradata.size() && k < 8 && !i.video; k++)
        printf(" %02x", i.extradata[k]);
      printf("\n");
    }
}

int main(int argc, char** argv)
{
  int stress = 0;
  Params p;
  int secs = 6, verbose = 1;
  std::string select; // language of the audio track Kodi "selects"
  double seekMs = -1;
  int seekAfter = 2;
  bool pause = false;
  int expectAudio = -1;
  std::string zap, prepare, expectVideo, expectAudioCodec, dumpFile, dumpData;
  bool wantSubs = true;
  for (int i = 1; i < argc; i++)
  {
    std::string a = argv[i];
    auto nx = [&]() { return std::string(i + 1 < argc ? argv[++i] : ""); };
    if (a == "--url") p.url = nx();
    else if (a == "--user") p.user = nx();
    else if (a == "--pass") p.pass = nx();
    else if (a == "--ticket") p.ticket = nx();
    else if (a == "--mode") p.mode = nx(); // auto | generic | tvheadend
    else if (a == "--token") p.bearer = nx();
    else if (a == "--no-tls-verify") p.tlsVerify = false;
    else if (a == "--ca-file") p.caFile = nx();
    else if (a == "--ice") p.iceServers.push_back(nx());
    else if (a == "--low-latency") p.lowLatency = true;
    else if (a == "--trickle") p.trickle = atoi(nx().c_str()); // 0 / 1
    else if (a == "--codecs") { std::string l = nx(), it; for (char c : l + ",") { if (c == ',') { if (!it.empty()) p.videoCodecs.push_back(it); it.clear(); } else it += c; } }
    else if (a == "--dump") dumpFile = nx(); // video packets: raw (Annex-B / OBU) or .ivf (VP8 / VP9 / AV1)
    else if (a == "--dump-data") dumpData = nx(); // subtitle / teletext packets: <prefix>.<stream id>.bin (payloads) and .idx (dts ms, size)
    else if (a == "--no-data") wantSubs = false;
    else if (a == "--start-ms") p.startMs = atoll(nx().c_str());
    else if (a == "--expect-video") expectVideo = nx();
    else if (a == "--expect-audio-codec") expectAudioCodec = nx();
    else if (a == "--no-encrypt") p.encrypt = false;
    else if (a == "--no-bwa") p.bandwidthAdaptation = false;
    else if (a == "--best") p.allTracks = false;
    else if (a == "--lang") p.audioLang = nx();
    else if (a == "--secs") secs = atoi(nx().c_str());
    else if (a == "--select") select = nx();
    else if (a == "--seek") seekMs = atof(nx().c_str());
    else if (a == "--pause") pause = true;
    else if (a == "--expect-audio") expectAudio = atoi(nx().c_str());
    else if (a == "--zap") zap = nx();
    else if (a == "--prepare") prepare = nx();
    else if (a == "--stress") stress = atoi(nx().c_str());
    else if (a == "-v") verbose = 3;
  }
  if (p.url.empty())
  {
    fprintf(stderr, "usage: whep-is-probe --url http://host:port/whep/channel/14 [--select deu] [--seek ms] [--pause] [--secs N] [--best] [-v]\n");
    return 2;
  }
  if (stress > 0)
  {
    // fast open / close loop with a second thread poking the session the way Kodi's other threads do (abort during the
    // open, GetTimes / GetTime from the UI): crashes and sanitizer reports are the result
    int okc = 0, abortedc = 0;
    unsigned seed = 12345;
    auto rnd = [&](int n) { seed = seed * 1103515245u + 12345u; return static_cast<int>((seed >> 16) % static_cast<unsigned>(n)); };
    auto t00 = std::chrono::steady_clock::now();
    for (int i = 0; i < stress; i++)
    {
      auto s2 = std::make_shared<Session>(p, [&](int lvl, const std::string& m) { if (lvl <= verbose) fprintf(stderr, "[%d] %s\n", lvl, m.c_str()); });
      std::atomic<bool> stop{false};
      const int abortAfter = rnd(3) == 0 ? rnd(1200) : -1;
      std::thread poker(
          [&]
          {
            auto t0 = std::chrono::steady_clock::now();
            bool done = false;
            while (!stop)
            {
              double b, e;
              long long st;
              s2->GetTimes(b, e, st);
              s2->TimeMs();
              s2->TotalTimeMs();
              s2->CanSeek();
              s2->IsTimeshifting();
              if (!done && abortAfter >= 0 && std::chrono::steady_clock::now() - t0 > std::chrono::milliseconds(abortAfter))
              {
                s2->Abort();
                done = true;
              }
              std::this_thread::sleep_for(std::chrono::milliseconds(2));
            }
          });
      std::string e;
      bool ok = s2->Open(e);
      if (ok)
      {
        okc++;
        auto st0 = std::chrono::steady_clock::now();
        const int ms = rnd(400);
        while (std::chrono::steady_clock::now() - st0 < std::chrono::milliseconds(ms))
        {
          Packet pk;
          s2->Read(pk);
        }
      }
      else
        abortedc++;
      auto c0 = std::chrono::steady_clock::now();
      s2->Close();
      const double cms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - c0).count();
      if (cms > 500)
        printf("iteration %d: Close took %.0f ms\n", i, cms);
      stop = true;
      poker.join();
      s2.reset();
    }
    printf("stress: %d iterations (%d opened, %d failed / aborted) in %.1f s\n", stress, okc, abortedc,
           std::chrono::duration<double>(std::chrono::steady_clock::now() - t00).count());
    Session::ShutdownPool();
    return 0;
  }
  if (!zap.empty())
  {
    // channel switches like Kodi does them: close the inputstream, open the next one (one kept session)
    std::string base = p.url.substr(0, p.url.find("/whep/"));
    for (char c : prepare + ",") { static std::string it; if (c == ',') { if (!it.empty()) p.prepare.push_back(it); it.clear(); } else it += c; }
    std::string ch;
    int rc = 0;
    for (char c : zap + ",")
    {
      if (c != ',') { ch += c; continue; }
      p.url = base + "/whep/channel/" + ch;
      auto t0 = std::chrono::steady_clock::now();
      Session z(p, [&](int lvl, const std::string& m) { if (lvl <= verbose) fprintf(stderr, "[%d] %s\n", lvl, m.c_str()); });
      std::string e;
      bool ok = z.Open(e);
      double ms = std::chrono::duration<double, std::milli>(t0 == t0 ? std::chrono::steady_clock::now() - t0 : t0 - t0).count();
      long n = 0;
      auto st0 = std::chrono::steady_clock::now();
      while (ok && std::chrono::steady_clock::now() - st0 < std::chrono::milliseconds(1500))
      {
        Packet pk;
        if (z.Read(pk) == ReadResult::Packet && pk.kind == Packet::Data) n++;
      }
      printf("zap to %s: %s in %.0f ms (%s), %zu streams, %ld packets in 1.5 s\n", ch.c_str(), ok ? "ok" : ("FAILED " + e).c_str(), ms,
             z.WasReused() ? "kept session, tune" : "new session", z.Streams().size(), n);
      if (!ok) rc = 1;
      z.Close();
      ch.clear();
    }
    printf("(sessions kept 30 s; exiting)\n");
    Session::ShutdownPool();
    return rc;
  }
  Session s(p, [&](int lvl, const std::string& m) { if (lvl <= verbose) fprintf(stderr, "[%d] %s\n", lvl, m.c_str()); });
  std::string err;
  if (!s.Open(err))
  {
    printf("OPEN FAILED: %s\n", err.c_str());
    return 1;
  }
  printf("open ok, recording=%d generic=%d total %d ms seekable=%d\n", s.IsRecording(), s.IsGeneric(), s.TotalTimeMs(), s.CanSeek());
  std::vector<StreamInfo> st;
  ListStreams(s, st);
  int nAudio = 0;
  for (auto& i : st) nAudio += !i.video && !i.subtitle && !i.teletext;

  // Kodi: OpenStream for the chosen video / audio track, EnableStream(false) for the others
  auto choose = [&]() {
    unsigned chosen = 0;
    for (auto& i : st)
      if (!i.video && !i.subtitle && !i.teletext && (select.empty() ? chosen == 0 : i.lang == select) && !chosen) chosen = i.id;
    for (auto& i : st)
    {
      if (i.video || i.id == chosen || ((i.subtitle || i.teletext) && wantSubs)) s.OpenStream(i.id);
      else s.EnableStream(i.id, false);
    }
    printf("selected audio stream %u\n", chosen);
  };
  choose();

  FILE* dump = nullptr;
  bool ivf = dumpFile.size() > 4 && dumpFile.substr(dumpFile.size() - 4) == ".ivf";
  long dumpFrames = 0;
  if (!dumpFile.empty())
  {
    dump = fopen(dumpFile.c_str(), "wb");
    if (dump && ivf)
    {
      std::string fcc = "VP80";
      for (auto& i : st) if (i.video) fcc = i.codec == "vp9" ? "VP90" : (i.codec == "av1" ? "AV01" : "VP80");
      unsigned char h[32] = {'D','K','I','F',0,0,32,0}; memcpy(h + 8, fcc.c_str(), 4);
      for (auto& i : st) if (i.video) { h[12] = i.width & 255; h[13] = i.width >> 8; h[14] = i.height & 255; h[15] = i.height >> 8; }
      h[16] = 25; h[20] = 1; fwrite(h, 1, 32, dump);
    }
  }
  std::map<int, long> count;
  std::map<int, double> first, last;
  int changes = 0, idle = 0;
  auto t0 = std::chrono::steady_clock::now();
  bool seeked = false, paused = false;
  while (std::chrono::steady_clock::now() - t0 < std::chrono::seconds(secs))
  {
    double el = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    if (seekMs >= 0 && !seeked && el > seekAfter)
    {
      double sp = 0;
      bool ok = s.SeekMs(seekMs, sp);
      printf("seek %.0f ms: %s start pts %.0f ms, time %d ms\n", seekMs, ok ? "ok" : "FAILED", sp / 1000, s.TimeMs());
      seeked = true;
      count.clear(); first.clear(); last.clear();
    }
    if (pause && !paused && el > seekAfter)
    {
      s.SetSpeed(0);
      printf("paused at %d ms\n", s.TimeMs());
      paused = true;
      std::map<int, long> c0 = count;
      std::this_thread::sleep_for(std::chrono::milliseconds(1500));
      Packet q; long got = 0;
      while (s.Read(q) == ReadResult::Packet && q.kind == Packet::Data && got < 100000) got++;
      printf("while paused ~1.5 s: %ld packets drained, time %d ms\n", got, s.TimeMs());
      s.SetSpeed(1000);
      printf("resumed\n");
    }
    Packet pk;
    switch (s.Read(pk))
    {
      case ReadResult::End: printf("END of stream after %.1f s\n", el); goto done;
      case ReadResult::Idle: idle++; break;
      case ReadResult::Packet:
        if (pk.kind == Packet::StreamChange)
        {
          changes++;
          printf("stream change at %.1f s, new list:\n", el);
          ListStreams(s, st);
          choose();
        }
        else
        {
          count[pk.streamId]++;
          if (!dumpData.empty() && pk.streamId >= 2000)
          {
            static std::map<int, FILE*> bin, idx;
            if (!bin.count(pk.streamId))
            {
              bin[pk.streamId] = fopen((dumpData + "." + std::to_string(pk.streamId) + ".bin").c_str(), "wb");
              idx[pk.streamId] = fopen((dumpData + "." + std::to_string(pk.streamId) + ".idx").c_str(), "w");
            }
            fwrite(pk.data.data(), 1, pk.data.size(), bin[pk.streamId]);
            fprintf(idx[pk.streamId], "%.1f %.1f %zu\n", pk.dts / 1000, pk.ptsValid ? pk.pts / 1000 : -1.0, pk.data.size());
            fflush(bin[pk.streamId]);
            fflush(idx[pk.streamId]);
          }
          if (dump && pk.streamId == 1000)
          {
            if (ivf) { unsigned char fh[12] = {0}; uint32_t n = (uint32_t)pk.data.size(); memcpy(fh, &n, 4); uint64_t ts = dumpFrames; memcpy(fh + 4, &ts, 8); fwrite(fh, 1, 12, dump); }
            fwrite(pk.data.data(), 1, pk.data.size(), dump);
            dumpFrames++;
          }
          if (!first.count(pk.streamId)) first[pk.streamId] = pk.dts / 1000;
          last[pk.streamId] = pk.dts / 1000;
        }
    }
  }
done:
  printf("--- packets per stream (dts ms first..last), stream changes %d, idle %d, time %d ms\n", changes, idle, s.TimeMs());
  int audioWithData = 0;
  for (auto& kv : count)
  {
    printf("  stream %d: %ld packets, dts %.0f .. %.0f ms\n", kv.first, kv.second, first[kv.first], last[kv.first]);
    if (kv.first != 1000 && kv.first < 2000) audioWithData++;
  }
  auto rej = s.RejectedMids();
  printf("declined mids:");
  for (auto& m : rej) printf(" %s", m.c_str());
  printf("\n");
  if (dump) fclose(dump);
  if (s.Transport())
  {
    auto st = s.Transport()->GetStats();
    printf("transport: resource '%s' trickle %d | video rtp %llu lost %llu nack %llu pli %llu units %llu key %llu dropped %llu | audio rtp %llu units %llu\n",
           s.Transport()->ResourceUrl().c_str(), s.Transport()->TrickleUsed(), (unsigned long long)st.video.rtpPackets,
           (unsigned long long)st.video.lost, (unsigned long long)st.video.nackSent, (unsigned long long)st.video.pliSent,
           (unsigned long long)st.video.units, (unsigned long long)st.video.keyframes, (unsigned long long)st.video.droppedUnits,
           (unsigned long long)st.audio.rtpPackets, (unsigned long long)st.audio.units);
  }
  s.Close();
  Session::ShutdownPool(); // the teardown (DELETE) runs on a helper thread: wait for it
  for (auto& i : st)
  {
    if (!expectVideo.empty() && i.video && i.codec != expectVideo)
    {
      printf("FAIL: video codec %s, expected %s\n", i.codec.c_str(), expectVideo.c_str());
      return 1;
    }
    if (!expectAudioCodec.empty() && !i.video && i.codec != expectAudioCodec)
    {
      printf("FAIL: audio codec %s, expected %s\n", i.codec.c_str(), expectAudioCodec.c_str());
      return 1;
    }
  }
  if (expectAudio >= 0 && audioWithData != expectAudio)
  {
    printf("FAIL: expected %d audio streams with data, got %d\n", expectAudio, audioWithData);
    return 1;
  }
  return 0;
}
