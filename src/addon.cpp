/*
 *  inputstream.whep: plays tvheadend recordings (and live TV) over WHEP / WebRTC.
 *  A pure playback engine: it has no settings; pvr.hts hands over everything per playback through the stream
 *  properties of GetRecordingStreamProperties (see addon.xml listitemprops).
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "WhepInputStream.h"

#include <kodi/AddonBase.h>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <dlfcn.h>
#endif

namespace
{
// Keep this library mapped after Kodi dlcloses it. The statically linked OpenSSL and libdatachannel register
// pthread key destructors (thread-local state) on Kodi's player threads; when Kodi unloads the addon after a
// playback, those threads exit later and would call destructors in unmapped code (SIGSEGV in
// pthread_key_clean_all, seen on the Fire TV). RTLD_NODELETE is supported by glibc and Android bionic.
// On Windows the module is pinned (GET_MODULE_HANDLE_EX_FLAG_PIN) for the same reason (fiber local storage
// destructors, thread exit callbacks).
void PinSelf()
{
  static bool pinned = false;
  if (pinned)
    return;
#ifdef _WIN32
  HMODULE mod = nullptr;
  pinned = GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                              reinterpret_cast<LPCWSTR>(&PinSelf), &mod) != 0;
#else
  Dl_info info{};
  if (dladdr(reinterpret_cast<void*>(&PinSelf), &info) && info.dli_fname)
    pinned = dlopen(info.dli_fname, RTLD_NOW | RTLD_NODELETE) != nullptr;
#endif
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
