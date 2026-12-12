// Host test of the control channel events the transport turns into callbacks (signal, descramble), no network.
// SPDX-License-Identifier: GPL-2.0-or-later
#include "WHEPTransport.h"

#include <cstdio>

using namespace tvheadend::whep;

static int fails = 0;
#define CHECK(c)                                                    \
  do                                                                \
  {                                                                 \
    if (!(c))                                                       \
    {                                                               \
      printf("FAIL line %d: %s\n", __LINE__, #c);                   \
      fails++;                                                      \
    }                                                               \
  } while (0)

int main()
{
  Config cfg;
  WHEPTransport t(cfg);
  SignalEvent s;
  DescrambleEvent d;
  int ns = 0, nd = 0;
  t.SetSignalCallback([&](const SignalEvent& e) { s = e; ns++; });
  t.SetDescrambleCallback([&](const DescrambleEvent& e) { d = e; nd++; });
  t.InjectControlMessage(R"({"type":"signal","snr":52428,"snr_scale":1,"signal":39321,"signal_scale":1,"ber":7,"unc":3})");
  CHECK(ns == 1 && s.snr == 52428 && s.snrScale == 1 && s.signal == 39321 && s.ber == 7 && s.unc == 3);
  t.InjectControlMessage(R"({"type":"signal","snr":-2,"snr_scale":0,"signal":-30000,"signal_scale":2,"ber":-2,"unc":-2})");
  CHECK(ns == 2 && s.snr == -2 && s.signal == -30000 && s.signalScale == 2 && s.ber == -2);
  t.InjectControlMessage(R"({"type":"descramble","epoch":3,"pid":291,"caid":2816,"provid":4,"ecmtime":100,"hops":2,"cardsystem":"Conax","reader":"myreader","from":"10.1.2.3","protocol":"cs378x"})");
  CHECK(nd == 1 && d.epoch == 3 && d.pid == 291 && d.caid == 2816 && d.provid == 4 && d.ecmtime == 100 && d.hops == 2);
  CHECK(d.cardsystem == "Conax" && d.reader == "myreader" && d.from == "10.1.2.3" && d.protocol == "cs378x");
  t.InjectControlMessage(R"({"type":"descramble","epoch":3,"pid":291,"caid":0,"provid":0,"ecmtime":0,"hops":0})");
  CHECK(nd == 2 && d.caid == 0 && d.cardsystem.empty());
  {
    std::string st;
    int sf = WHEPTransport::SelfTest(st);
    printf("%s", st.c_str());
    fails += sf;
  }
  printf(fails ? "FAILED (%d)\n" : "ok\n", fails);
  return fails ? 1 : 0;
}
