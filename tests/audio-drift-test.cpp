/*
 *  Offline test of the drift control (src/AudioDrift.h): simulated AC-3 frames (32 ms) whose arrival follows a source
 *  clock that runs off the local one, with network jitter. Checks the direction and number of corrections, their
 *  spacing and the remaining level deviation.
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "AudioDrift.h"

#include <cmath>
#include <cstdio>
#include <random>

using whepis::AudioDrift;

namespace
{
struct Result
{
  int drops = 0, repeats = 0;
  int64_t minGapUs = INT64_MAX;
  int64_t maxDevUs = 0; ///< largest |buffered level change| after the settling time
};

struct Scenario
{
  const char* name;
  double ppm = 0; ///< + : the source is faster
  double seconds = 7200;
  double jitterMs = 15; ///< mean of the exponential network delay
  bool burst = false; ///< the first 2 s of media arrive within 0.5 s
  double stepAtS = -1, stepMs = 0; ///< a lasting change of the network delay
  double pauseAtS = -1, pauseS = 0; ///< no frames for a while (pause), media time continues
  double congestAtS = -1, congestS = 0, congestMs = 0; ///< a passing rise of the network delay
  bool passthrough = true;
  double passthroughFromS = 0; ///< Kodi decodes before this time (mayCorrect false)
  int group = 1; ///< frames per RTP packet (they arrive together)
};

Result Run(const Scenario& sc)
{
  AudioDrift d;
  Result r;
  std::mt19937_64 rng(42);
  std::exponential_distribution<double> jitter(1.0 / (sc.jitterMs * 1000.0));
  const int64_t frame = 32000;
  int64_t corrUs = 0, lastCorr = -1;
  const double rate = 1.0 + sc.ppm * 1e-6; // media seconds per local second
  double pauseShift = 0;
  for (int64_t pts = 0; pts < static_cast<int64_t>(sc.seconds * 1e6); pts += frame)
  {
    double sent = pts / rate; // local time the server sends the frame at
    if (sc.burst && pts < 2000000)
      sent = pts / 4.0;
    else if (sc.burst)
      sent = pts / rate - 1500000.0 / rate;
    if (sc.pauseAtS >= 0 && pts >= sc.pauseAtS * 1e6)
      pauseShift = sc.pauseS * 1e6;
    if (sc.group > 1)
      sent = (pts / frame / sc.group) * sc.group * frame / rate; // sent with the first frame of the packet
    double delay = 5000 + jitter(rng);
    if (sc.congestAtS >= 0 && pts >= sc.congestAtS * 1e6 && pts < (sc.congestAtS + sc.congestS) * 1e6)
      delay += sc.congestMs * 1000;
    if (sc.stepAtS >= 0 && pts >= sc.stepAtS * 1e6)
      delay += sc.stepMs * 1000;
    const int64_t arrival = 1000000000 + static_cast<int64_t>(sent + delay + pauseShift);
    const auto a =
        d.OnFrame(arrival, pts, [&] { return sc.passthrough && pts >= sc.passthroughFromS * 1e6; });
    if (a != AudioDrift::Action::None)
    {
      if (a == AudioDrift::Action::Drop)
      {
        r.drops++;
        corrUs -= frame;
      }
      else
      {
        r.repeats++;
        corrUs += frame;
      }
      if (lastCorr >= 0 && arrival - lastCorr < r.minGapUs)
        r.minGapUs = arrival - lastCorr;
      lastCorr = arrival;
    }
    // level change of Kodi's queues since the start: media received minus media played at the local rate
    const double t = static_cast<double>(arrival - 1000000000);
    if (t > 60e6)
    {
      // source ahead of the local clock; a pause stops both ends
      const double drift = (t - pauseShift) * (rate - 1.0);
      const int64_t level = static_cast<int64_t>(drift) + corrUs;
      if (std::llabs(level) > r.maxDevUs)
        r.maxDevUs = std::llabs(level);
    }
  }
  return r;
}

bool Check(const Scenario& sc, int drops, int repeats, int64_t maxDevMs)
{
  const Result r = Run(sc);
  const bool ok = r.drops == drops && r.repeats == repeats &&
                  (r.drops + r.repeats < 2 || r.minGapUs >= AudioDrift::kMinGapUs) && r.maxDevUs <= maxDevMs * 1000;
  std::printf("%-34s drops %3d (want %3d) repeats %3d (want %3d) min gap %6.1f s max dev %5.1f ms (<= %lld) %s\n",
              sc.name, r.drops, drops, r.repeats, repeats, r.minGapUs == INT64_MAX ? 0.0 : r.minGapUs / 1e6,
              r.maxDevUs / 1000.0, static_cast<long long>(maxDevMs), ok ? "ok" : "FAILED");
  return ok;
}
} // namespace

int main()
{
  bool ok = true;
  // 100 ppm over 2 h: 720 ms, one frame per ~320 s once 48 ms are reached; the deviation stays near frame + margin
  // (+ smoothing lag)
  Scenario fast{"source +100 ppm, 2 h"};
  fast.ppm = 100;
  ok &= Check(fast, 21, 0, 60);
  Scenario slow{"source -50 ppm, 2 h"};
  slow.ppm = -50;
  ok &= Check(slow, 0, 10, 60);
  Scenario grouped{"+100 ppm, 3 frames per packet"};
  grouped.ppm = 100;
  grouped.group = 3;
  ok &= Check(grouped, 21, 0, 60);
  Scenario none{"source 0 ppm, 2 h, 15 ms jitter"};
  ok &= Check(none, 0, 0, 10);
  Scenario rough{"source 0 ppm, 40 ms jitter"};
  rough.jitterMs = 40;
  ok &= Check(rough, 0, 0, 10);
  Scenario burst{"fast start burst, 0 ppm"};
  burst.burst = true;
  ok &= Check(burst, 0, 0, 10);
  Scenario step{"network delay +300 ms after 30 min"};
  step.stepAtS = 1800;
  step.stepMs = 300;
  ok &= Check(step, 0, 0, 10);
  Scenario smallStep{"network delay +100 ms after 30 min"};
  smallStep.stepAtS = 1800;
  smallStep.stepMs = 100;
  ok &= Check(smallStep, 0, 0, 10);
  Scenario congest{"delay +120 ms for 30 s"};
  congest.congestAtS = 1800;
  congest.congestS = 30;
  congest.congestMs = 120;
  ok &= Check(congest, 0, 0, 10);
  Scenario pause{"pause of 20 s after 30 min"};
  pause.pauseAtS = 1800;
  pause.pauseS = 20;
  ok &= Check(pause, 0, 0, 10);
  Scenario fastPause{"source +100 ppm, pause of 20 s"};
  fastPause.ppm = 100;
  fastPause.pauseAtS = 1800;
  fastPause.pauseS = 20;
  // the level left by the last correction is kept over the pause
  ok &= Check(fastPause, 21, 0, 70);
  Scenario decoded{"+100 ppm, Kodi decodes"};
  decoded.ppm = 100;
  decoded.passthrough = false;
  ok &= Check(decoded, 0, 0, 1000);
  // decoded for the first hour (the drift is Kodi's then), passed through after it: corrected from there on
  Scenario later{"+100 ppm, passthrough after 1 h"};
  later.ppm = 100;
  later.passthroughFromS = 3600;
  ok &= Check(later, 11, 0, 400);
  std::printf(ok ? "all ok\n" : "FAILED\n");
  return ok ? 0 : 1;
}
