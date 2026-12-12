/*
 *  inputstream.whep: plays tvheadend recordings (and live TV) over WHEP / WebRTC.
 *  A pure playback engine: it has no settings; pvr.hts hands over everything per playback through the stream
 *  properties of GetRecordingStreamProperties (see addon.xml listitemprops).
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "WhepInputStream.h"

#include <kodi/AddonBase.h>

#include <dlfcn.h>

namespace
{
// Keep this library mapped after Kodi dlcloses it. The statically linked OpenSSL and libdatachannel register
// pthread key destructors (thread-local state) on Kodi's player threads; when Kodi unloads the addon after a
// playback, those threads exit later and would call destructors in unmapped code (SIGSEGV in
// pthread_key_clean_all, seen on the Fire TV). RTLD_NODELETE is supported by glibc and Android bionic.
void PinSelf()
{
  static bool pinned = false;
  if (pinned)
    return;
  Dl_info info{};
  if (dladdr(reinterpret_cast<void*>(&PinSelf), &info) && info.dli_fname)
    pinned = dlopen(info.dli_fname, RTLD_NOW | RTLD_NODELETE) != nullptr;
}
} // namespace

class ATTR_DLL_LOCAL CWhepAddon : public kodi::addon::CAddonBase
{
public:
  CWhepAddon() { PinSelf(); }

  ADDON_STATUS CreateInstance(const kodi::addon::IInstanceInfo& instance,
                              KODI_ADDON_INSTANCE_HDL& hdl) override
  {
    if (instance.IsType(ADDON_INSTANCE_INPUTSTREAM))
    {
      hdl = new CWhepInputStream(instance);
      return ADDON_STATUS_OK;
    }
    return ADDON_STATUS_UNKNOWN;
  }
};

ADDONCREATOR(CWhepAddon)
