/*
 *  Holds the clock drift of a passed-through audio stream by dropping or repeating whole frames.
 *
 *  Kodi passes the audio of a realtime stream through (bitstream) when the item has the property
 *  realtimeaudiopassthrough=true (Kodi 23, inputstream API 3.4.2). It then neither resamples nor adjusts its clock
 *  to the source, and the difference between the server's rate and the playback rate adds up in Kodi's queues until
 *  they run dry (a stall) or keep growing. Kodi reads whenever its queues are not full, so the demuxer's own queue
 *  stays empty and shows nothing; the drift is measured instead as the offset between arrival time (monotonic clock)
 *  and media time: its lower envelope per window (the frames that came without network delay), smoothed. Once it has
 *  moved by one frame plus a margin, one frame is dropped (source faster) or repeated (source slower). A jump of the
 *  envelope between two windows (another network path, a splice) is taken as a new reference, not as drift. A
 *  difference between the monotonic clock and the audio device's clock is not visible here; it is left to Kodi (clock
 *  steps, stall handling).
 *
 *  No Kodi dependencies (host test: tests/audio-drift-test.cpp). Times in microseconds.
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */

#pragma once

#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <utility>

namespace whepis
{

class AudioDrift
{
public:
  enum class Action
  {
    None,
    Drop, ///< leave out one frame (the source runs faster than playback)
    Repeat ///< play one frame twice (the source runs slower)
  };

  static constexpr int64_t kWindowUs = 10000000; ///< lower envelope of the arrival offset per window
  static constexpr int kSettleWindows = 3; ///< not measured: the start (the server's fast start / prefill)
  static constexpr int64_t kMarginUs = 16000; ///< beyond one frame: a correction leaves at most this much
  static constexpr int64_t kMinGapUs = 30000000; ///< at most one correction per 30 s
  static constexpr int64_t kStepUs = 25000; ///< envelope jump between windows: a step, no drift
  static constexpr int64_t kGapUs = 2000000; ///< frames this far apart (arrival or media time): start anew

  void Reset() { *this = AudioDrift(); }
  /// Measure anew (pause, gap: the arrival times jump) but keep the level left by the last correction:
  /// Kodi keeps its queues over a pause.
  void Restart()
  {
    const int64_t level = LevelUs();
    const int count = m_count;
    Reset();
    m_corr = level;
    m_count = count;
  }

  /// One frame of the stream as it arrives. mayCorrect() is asked only when a correction is due: false leaves the drift
  /// to Kodi (it decodes and resamples the audio) and takes the current state as the new reference.
  template<class F>
  Action OnFrame(int64_t arrivalUs, int64_t ptsUs, F&& mayCorrect)
  {
    const int64_t off = arrivalUs - ptsUs;
    if (m_have)
    {
      const int64_t dp = ptsUs - m_lastPts, da = arrivalUs - m_lastArrival;
      if (dp < 0 || dp > kGapUs || da > kGapUs)
        Restart(); // pause, lost connection: another time line
      else if (dp >= 5000 && dp <= 200000 && (m_frameUs == 0 || dp < m_frameUs))
        m_frameUs = dp; // the smallest step: a lost frame does not count
    }
    Action a = Action::None;
    if (!m_have)
    {
      m_have = true;
      m_winStart = arrivalUs;
      m_winMin = off;
    }
    else if (off < m_winMin)
      m_winMin = off;
    if (arrivalUs - m_winStart >= kWindowUs)
    {
      a = CloseWindow(arrivalUs, std::forward<F>(mayCorrect));
      m_winStart = arrivalUs;
      m_winMin = off;
    }
    m_lastPts = ptsUs;
    m_lastArrival = arrivalUs;
    return a;
  }

  /// media buffered more (+) or less (-) than at the reference, after the corrections
  int64_t LevelUs() const { return m_ref ? static_cast<int64_t>(m_refOff - m_smooth) + m_corr : 0; }
  int64_t FrameUs() const { return m_frameUs; }
  /// source clock against the monotonic clock since the reference, in ppm (+: the source is faster)
  double Ppm() const
  {
    return m_ref && m_lastArrival > m_refAt ? (m_refOff - m_smooth) * 1e6 / static_cast<double>(m_lastArrival - m_refAt)
                                            : 0.0;
  }
  int Corrections() const { return m_count; }

private:
  template<class F>
  Action CloseWindow(int64_t now, F&& mayCorrect)
  {
    const double w = static_cast<double>(m_winMin);
    if (++m_windows <= kSettleWindows)
      return Action::None;
    if (!m_ref)
    {
      m_ref = true;
      m_smooth = m_refOff = m_prevWin = w;
      m_refAt = now;
      return Action::None;
    }
    const double prev = m_prevWin;
    m_prevWin = w;
    if (std::abs(w - prev) > kStepUs)
    {
      // drift moves the envelope by well under 1 ms per window: another path / splice, no drift
      m_refOff += w - m_smooth;
      m_smooth = w;
      return Action::None;
    }
    m_smooth += 0.25 * (w - m_smooth);
    const int64_t level = LevelUs();
    if (m_frameUs == 0 || (m_count > 0 && now - m_lastCorrAt < kMinGapUs) ||
        std::abs(level) <= m_frameUs + kMarginUs)
      return Action::None;
    if (!mayCorrect())
    {
      m_corr -= level;
      return Action::None;
    }
    m_count++;
    m_lastCorrAt = now;
    if (level > 0)
    {
      m_corr -= m_frameUs;
      return Action::Drop;
    }
    m_corr += m_frameUs;
    return Action::Repeat;
  }

  bool m_have = false;
  int64_t m_lastPts = 0, m_lastArrival = 0;
  int64_t m_frameUs = 0;
  int64_t m_winStart = 0, m_winMin = 0;
  int m_windows = 0;
  bool m_ref = false;
  double m_smooth = 0, m_refOff = 0, m_prevWin = 0;
  int64_t m_refAt = 0;
  int64_t m_corr = 0; ///< media added (+, repeats) or taken out (-, drops)
  int64_t m_lastCorrAt = 0;
  int m_count = 0;
};

} // namespace whepis
