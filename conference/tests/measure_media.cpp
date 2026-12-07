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

// Measurement tool: run the mix-minus media plane for N participants (N server
// webrtcbins + N client webrtcbins in-process) and report thread count, RSS and
// CPU, so we can see how the media plane scales.
//
// Usage: measure_media [N]   (N defaults to 3)
#include "media/gst_runtime.hpp"
#include "media/pcm_mixer.hpp"
#include "media/webrtc_peer.hpp"

#include <gst/app/gstappsrc.h>

#include <sys/resource.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <memory>
#include <string>
#include <thread>
#include <vector>

using namespace conf::media;

namespace {

long read_status_field(const char* key) {
  std::ifstream f("/proc/self/status");
  std::string line;
  while (std::getline(f, line)) {
    if (line.compare(0, strlen(key), key) == 0) {
      // value is after the key + colon + space
      return std::stol(line.substr(strlen(key) + 1));
    }
  }
  return -1;
}

double cpu_seconds() {
  struct rusage ru;
  getrusage(RUSAGE_SELF, &ru);
  return ru.ru_utime.tv_sec + ru.ru_utime.tv_usec / 1e6 +
         ru.ru_stime.tv_sec + ru.ru_stime.tv_usec / 1e6;
}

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

int main(int argc, char** argv) {
  int N = (argc > 1) ? std::atoi(argv[1]) : 3;
  if (N < 1) N = 1;

  std::printf("=== mix-minus media measurement, N=%d ===\n", N);
  std::printf("threads before: %ld, RSS: %ld kB, CPU: %.2f s\n",
              read_status_field("Threads:"), read_status_field("VmRSS:"),
              cpu_seconds());

  GstRuntime rt;

  auto mixer = std::make_shared<PcmMixer>();
  std::vector<std::shared_ptr<WebRtcPeer>> servers(N);
  std::vector<std::shared_ptr<WebRtcPeer>> clients(N);
  std::vector<GstElement*> appsrcs(N);

  for (int i = 0; i < N; ++i) {
    servers[i] = std::make_shared<WebRtcPeer>(rt);
    clients[i] = std::make_shared<WebRtcPeer>(rt);

    GstElement* appsrc = servers[i]->enable_audio_send();
    appsrcs[i] = appsrc;
    std::string id = "client-" + std::to_string(i);
    mixer->add_participant(id, appsrc);
    servers[i]->enable_audio_receive(
        [mixer, id](GstSample* s) { mixer->on_pcm(id, s); });

    clients[i]->add_audio_source(i == 0 ? "sine" : "silence");
    clients[i]->enable_audio_receive([](GstSample*) {});
  }

  // Silence filler so the send chains emit caps (bootstrap only). Once the
  // mixer starts emitting (after clients' audio flows), the filler stops so
  // steady-state CPU is not inflated by a redundant encode path.
  std::atomic<bool> filler_stop{false};
  std::thread filler([&] {
    auto start = std::chrono::steady_clock::now();
    while (!filler_stop.load()) {
      for (int i = 0; i < N; ++i) push_silence(appsrcs[i]);
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
      if (std::chrono::steady_clock::now() - start >
          std::chrono::milliseconds(1500)) {
        break;
      }
    }
  });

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

  // Let negotiation (DTLS/ICE) and the bootstrap filler settle before we start
  // measuring, so the number reflects steady-state, not one-time setup cost.
  std::this_thread::sleep_for(std::chrono::seconds(3));

  double cpu_before = cpu_seconds();
  long threads = read_status_field("Threads:");
  long rss = read_status_field("VmRSS:");
  std::this_thread::sleep_for(std::chrono::seconds(5));
  double cpu_after = cpu_seconds();

  std::printf("threads:        %ld\n", threads);
  std::printf("RSS:            %ld kB (%.1f MB)\n", rss, rss / 1024.0);
  std::printf("steady CPU:     %.2f s (over 5s wall) = %.2f cores\n",
              cpu_after - cpu_before, (cpu_after - cpu_before) / 5.0);
  std::printf("threads/participant: %.1f\n", threads / (double)N);
  std::printf("cores/participant:   %.3f\n",
              (cpu_after - cpu_before) / 5.0 / N);

  filler_stop.store(true);
  filler.join();
  return 0;
}
