// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Ivan Stoev
//
// This file is part of VideoServer.
//
// VideoServer is free software: you can redistribute it and/or modify it under
// the terms of the GNU General Public License as published by the Free Software
// Foundation, either version 3 of the License, or (at your option) any later
// version.
//
// VideoServer is distributed in the hope that it will be useful, but WITHOUT
// ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS
// FOR A PARTICULAR PURPOSE. See the GNU General Public License for more details.
//
// You should have received a copy of the GNU General Public License along with
// VideoServer. If not, see <https://www.gnu.org/licenses/>.

// M4 mix-minus test (N clients): each client hears the sum of the OTHER
// clients' audio, not its own. A sends a loud sine, B and C send silence, so A
// hears silence while B and C hear A's tone.
//
// Uses separate pipelines per peer and mixes PCM in code (PcmMixer), avoiding
// the graph cycle a single shared pipeline would create.
#include "media/gst_runtime.hpp"
#include "media/pcm_mixer.hpp"
#include "media/webrtc_peer.hpp"
#include "test_support.hpp"

#include <gst/app/gstappsrc.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
#include <thread>
#include <vector>

using namespace conf::media;
using namespace test_support;

namespace {

// Push 20ms of silence into an appsrc, so the send side emits caps + data even
// before any mix is available.
void push_silence(GstElement* appsrc) {
  constexpr int samples = 48000 * 20 / 1000;
  GstBuffer* buf = gst_buffer_new_allocate(nullptr, samples * 2, nullptr);
  GstMapInfo map;
  if (gst_buffer_map(buf, &map, GST_MAP_WRITE)) {
    memset(map.data, 0, map.size);
    gst_buffer_unmap(buf, &map);
  }
  gst_app_src_push_buffer(GST_APP_SRC(appsrc), buf);
}

}  // namespace

int main() {
  GstRuntime rt;

  constexpr int N = 3;
  const std::array<const char*, N> waves = {"sine", "silence", "silence"};

  // Shared ownership: the peers' receive callbacks hold a shared_ptr, keeping
  // the mixer alive exactly as long as any callback references it.
  auto mixer = std::make_shared<PcmMixer>();

  std::vector<std::shared_ptr<WebRtcPeer>> servers(N);
  std::vector<std::shared_ptr<WebRtcPeer>> clients(N);
  std::array<std::atomic<double>, N> energies;
  std::array<std::atomic<long long>, N> counts;
  for (int i = 0; i < N; ++i) {
    energies[i].store(0.0);
    counts[i].store(0);
  }

  std::array<GstElement*, N> appsrcs{};
  for (int i = 0; i < N; ++i) {
    servers[i] = std::make_shared<WebRtcPeer>(rt);
    clients[i] = std::make_shared<WebRtcPeer>(rt);

    // Server: send via appsrc (the mix), receive -> feed the mixer.
    GstElement* appsrc = servers[i]->enable_audio_send();
    appsrcs[i] = appsrc;
    std::string id = "client-" + std::to_string(i);
    mixer->add_participant(id, appsrc);
    servers[i]->enable_audio_receive(
        [mixer, id](GstSample* s) { mixer->on_pcm(id, s); });

    // Client: send a waveform, receive and track energy.
    clients[i]->add_audio_source(waves[i]);
    clients[i]->enable_audio_receive([&, i](GstSample* s) {
      GstBuffer* b = gst_sample_get_buffer(s);
      GstMapInfo m;
      if (gst_buffer_map(b, &m, GST_MAP_READ)) {
        const gint16* pcm = reinterpret_cast<const gint16*>(m.data);
        int n = static_cast<int>(m.size / 2);
        double sum = 0.0;
        for (int k = 0; k < n; ++k) {
          double v = pcm[k] / 32768.0;
          sum += v * v;
        }
        energies[i].fetch_add(sum, std::memory_order_relaxed);
        counts[i].fetch_add(n, std::memory_order_relaxed);
        gst_buffer_unmap(b, &m);
      }
    });
  }

  // Keep the appsrcs fed with silence so the send chains emit caps (bootstrap
  // the offer); the mixer pushes real audio on top.
  std::atomic<bool> filler_stop{false};
  std::thread filler([&] {
    while (!filler_stop.load(std::memory_order_relaxed)) {
      for (int i = 0; i < N; ++i) push_silence(appsrcs[i]);
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
  });

  // Wire SDP/ICE: servers[i] <-> clients[i].
  for (int i = 0; i < N; ++i) {
    servers[i]->set_on_sdp([&, i](const std::string& t, const std::string& s) {
      clients[i]->set_remote_description(t, s);
    });
    clients[i]->set_on_sdp([&, i](const std::string& t, const std::string& s) {
      servers[i]->set_remote_description(t, s);
    });
    servers[i]->set_on_ice(
        [&, i](int m, const std::string& c) { clients[i]->add_ice_candidate(m, c); });
    clients[i]->set_on_ice(
        [&, i](int m, const std::string& c) { servers[i]->add_ice_candidate(m, c); });
  }

  for (int i = 0; i < N; ++i) servers[i]->create_offer();

  std::this_thread::sleep_for(std::chrono::seconds(6));

  std::array<double, N> rms;
  for (int i = 0; i < N; ++i) {
    rms[i] = counts[i] > 0 ? std::sqrt(energies[i].load() / counts[i].load())
                           : 0.0;
    std::printf("client %d (%s) received RMS = %.4f\n", i, waves[i], rms[i]);
  }

  CHECK(counts[0].load() > 0);
  CHECK(counts[1].load() > 0);
  CHECK(counts[2].load() > 0);
  CHECK(rms[0] < 0.05);  // A (sine) hears B+C silence, not itself
  CHECK(rms[1] > 0.05);  // B (silence) hears A's tone
  CHECK(rms[2] > 0.05);  // C (silence) hears A's tone

  filler_stop.store(true);
  filler.join();

  return finish();
}
