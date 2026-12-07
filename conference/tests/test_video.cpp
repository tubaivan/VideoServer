// M6 video spike: two in-process webrtcbin peers exchange a VP8 video stream
// (presenter sends videotestsrc, viewer decodes and counts frames). Verifies the
// video send/receive chains and offer/answer negotiation with a video m-line.
#include "media/gst_runtime.hpp"
#include "media/webrtc_peer.hpp"
#include "test_support.hpp"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <memory>
#include <thread>

using namespace conf::media;
using namespace test_support;

int main() {
  GstRuntime rt;

  auto presenter = std::make_shared<WebRtcPeer>(rt);
  auto viewer = std::make_shared<WebRtcPeer>(rt);

  std::atomic<long long> frames{0};
  presenter->add_video_source("test");  // videotestsrc
  viewer->enable_video_receive([&](GstSample*) {
    frames.fetch_add(1, std::memory_order_relaxed);
  });

  // Wire SDP/ICE: presenter <-> viewer.
  presenter->set_on_sdp([&](const std::string& t, const std::string& s) {
    viewer->set_remote_description(t, s);
  });
  viewer->set_on_sdp([&](const std::string& t, const std::string& s) {
    presenter->set_remote_description(t, s);
  });
  presenter->set_on_ice([&](int m, const std::string& c) {
    viewer->add_ice_candidate(m, c);
  });
  viewer->set_on_ice([&](int m, const std::string& c) {
    presenter->add_ice_candidate(m, c);
  });

  presenter->create_offer();

  std::this_thread::sleep_for(std::chrono::seconds(6));

  std::printf("viewer received %lld frames\n", frames.load());
  CHECK(frames.load() > 0);

  return finish();
}
