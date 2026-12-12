/*
 *  Kodi adapter of the WHEP playback engine (Session): the binary InputStream addon instance.
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */

#pragma once

#include "WhepSession.h"

#include <kodi/addon-instance/Inputstream.h>

#include <memory>
#include <mutex>

class ATTR_DLL_LOCAL CWhepInputStream : public kodi::addon::CInstanceInputStream
{
public:
  explicit CWhepInputStream(const kodi::addon::IInstanceInfo& instance);
  ~CWhepInputStream() override;

  bool Open(const kodi::addon::InputstreamProperty& props) override;
  void Close() override;
  void GetCapabilities(kodi::addon::InputstreamCapabilities& caps) override;
  bool IsRealTimeStream() override;

  bool GetStreamIds(std::vector<unsigned int>& ids) override;
  bool GetStream(int streamid, kodi::addon::InputstreamInfo& stream) override;
  void EnableStream(int streamid, bool enable) override;
  bool OpenStream(int streamid) override;

  void DemuxReset() override;
  void DemuxAbort() override;
  void DemuxFlush() override;
  DEMUX_PACKET* DemuxRead() override;
  bool DemuxSeekTime(double time, bool backwards, double& startpts) override;
  void DemuxSetSpeed(int speed) override;

  bool GetTimes(kodi::addon::InputstreamTimes& times) override;
  int GetTotalTime() override;
  int GetTime() override;
  bool PosTime(int ms) override;

private:
  // the Kodi threads (player, demuxer, UI: GetTimes / GetTime) call in concurrently: Close() must not free the session
  // under one of them, every entry takes a reference
  std::shared_ptr<whepis::Session> Sess()
  {
    std::lock_guard<std::mutex> lk(m_sessMutex);
    return m_sess;
  }
  std::mutex m_sessMutex;
  std::shared_ptr<whepis::Session> m_sess;
};
