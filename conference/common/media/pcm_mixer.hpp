#pragma once

// Per-room mix-minus PCM mixer (the architecture's "shared PCM mixing"). Each
// participant registers an appsrc (send target) and feeds decoded PCM frames;
// the mixer sums the OTHER participants' latest frames with a saturating clip
// and pushes the result to each participant's appsrc.
//
// Participants are keyed by a stable string id (the control session id), so
// they can be added/removed dynamically as rooms gain and lose members.
//
// Emission is coalesced to the audio frame period (~20 ms): a full round of
// mixes is pushed at most once per period, regardless of how many participants'
// frames arrive in that window. This keeps the mixer O(N) (one mix per
// participant per round) instead of O(N^2) (re-mixing on every incoming frame).

#include <gst/gst.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <map>
#include <mutex>
#include <string>
#include <vector>

namespace conf::media {

class PcmMixer {
 public:
  // Register a participant's appsrc (the send target), keyed by `id`.
  void add_participant(const std::string& id, GstElement* appsrc);

  // Remove a participant (no-op if unknown). Its appsrc stops receiving mixes.
  void remove_participant(const std::string& id);

  // Mute/unmute a participant. A muted participant's audio is excluded from
  // everyone else's mix (others hear silence from them), but they still receive
  // a mix (they hear everyone else). No-op if unknown.
  void set_muted(const std::string& id, bool muted);

  // Handle an incoming decoded PCM frame from participant `id` (S16LE mono
  // 48 kHz). Mixes the OTHER participants' latest frames and pushes each mix.
  void on_pcm(const std::string& id, GstSample* sample);

  std::size_t participant_count() const;

 private:
  // Emit one mix per participant from the current `latest` snapshots.
  void emit_mixes(std::size_t n, GstClockTime pts);

  struct Participant {
    GstElement* appsrc = nullptr;
    std::vector<std::int16_t> latest;
    bool has_data = false;
    bool muted = false;
  };

  mutable std::mutex mutex_;
  std::map<std::string, Participant> participants_;
  std::vector<std::int32_t> scratch_;  // reused sum accumulator (avoids per-call alloc)

  std::chrono::steady_clock::time_point last_emit_{};
  bool emitted_ = false;
};

}  // namespace conf::media
