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

#pragma once

// A WebRTC peer wrapping a webrtcbin, encapsulating the offer/answer/ICE
// negotiation and the GStreamer promise machinery. All GStreamer operations run
// on the GstRuntime's GLib thread; public methods marshal there and block.
//
// A peer owns its pipeline by default (for a standalone client or a 1:1
// server/test source). For multi-party mix-minus, pass a shared pipeline so
// the peer's webrtcbin, decoded-audio tee and encoder can be linked to a mixer.

#include "dtls_policy.hpp"
#include "gst_runtime.hpp"

#include <gst/gst.h>

#include <atomic>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace conf::media {

// Owned via std::shared_ptr; GStreamer promise/appsink callbacks hold a weak
// reference (weak_from_this) so they can detect teardown without blocking it.
class WebRtcPeer : public std::enable_shared_from_this<WebRtcPeer> {
 public:
  GstRuntime& runtime() const { return rt_; }

  using SdpFn = std::function<void(const std::string& type,
                                   const std::string& sdp)>;
  using IceFn = std::function<void(int mline, const std::string& candidate)>;
  // Called per decoded audio buffer (on the GLib thread). `sample` is owned by
  // the callee for the duration of the call.
  using AudioBufferFn = std::function<void(GstSample* sample)>;
  // Called (on the GLib thread) once the decoded-audio tee is ready.
  using AudioReadyFn = std::function<void(GstElement* tee)>;
  // Called per decoded video frame (on the GLib thread).
  using VideoBufferFn = std::function<void(GstSample* sample)>;
  // Called when an incoming RTP pad is available (media = "audio"/"video"),
  // before depayload/decode. If set, the default decode chain is NOT built for
  // that pad — the callee links the RTP pad elsewhere (SFU relay).
  using RtpPadFn = std::function<void(GstPad* pad, const std::string& media)>;

  // `shared_pipeline` != nullptr makes the peer share an existing pipeline
  // (the caller owns its state/lifetime).
  explicit WebRtcPeer(GstRuntime& rt, GstElement* shared_pipeline = nullptr);
  ~WebRtcPeer();

  WebRtcPeer(const WebRtcPeer&) = delete;
  WebRtcPeer& operator=(const WebRtcPeer&) = delete;

  // Add a synthetic Opus source. `wave` selects the audiotestsrc waveform
  // ("sine", "silence", ...).
  void add_audio_source(const std::string& wave = "sine");

  // Add a real microphone capture source. `device` is a PulseAudio source name;
  // empty selects the system default (autoaudiosrc). Point `device` at the
  // module-echo-cancel source for acoustic echo cancellation.
  void add_mic_source(const std::string& device = "");

  // Microphone send level as a linear gain (1.0 = unchanged, 0.5 = -6 dB,
  // 0 = silent, max 4.0). Applied after echo cancellation / noise
  // suppression, so the DSP's gain control does not undo it. May be called
  // before or after add_mic_source(), from any thread.
  void set_mic_volume(double gain);

  // Speaker playback level as a linear gain (1.0 = unchanged, max 4.0).
  // Applied before the echo-cancel probe, so the canceller's reference is
  // what is actually played. Any thread, before or after enable_speaker().
  void set_speaker_volume(double gain);

  // Play received audio to the default speaker. `device` is a PulseAudio sink
  // name; empty selects the system default (autoaudiosink). Point `device` at
  // the module-echo-cancel sink so the canceller has the playback reference.
  void enable_speaker(const std::string& device = "");

  // Enable acoustic echo cancellation, noise suppression, gain control and a
  // high-pass filter on the microphone path (webrtcdsp / WebRTC AudioProcessing,
  // cross-platform). Must be called before add_mic_source() and negotiation.
  void enable_echo_cancellation();

  // Link a custom source element (e.g. an audiomixer output) to the Opus
  // encoder -> webrtcbin. Replaces add_audio_source for mixing.
  void set_send_source(GstElement* src);

  // Create an appsrc -> encode -> webrtcbin send chain. Returns the appsrc
  // element; push raw PCM buffers (S16LE 48k mono) into it to send audio.
  GstElement* enable_audio_send();

  // Receive audio: decode incoming Opus into an appsink; `fn` is called per
  // decoded buffer.
  void enable_audio_receive(AudioBufferFn fn);

  // Register a callback invoked when the decoded-audio tee is available.
  void set_on_audio_ready(AudioReadyFn fn);

  // Add a VP8 video source (send side). `source` selects the capture element:
  //   "screen" -> ximagesrc (X11 screen capture)
  //   anything else -> videotestsrc (synthetic, for tests)
  void add_video_source(const std::string& source = "screen");

  // Receive video: decode incoming VP8 into an appsink; `fn` is called per
  // decoded frame.
  void enable_video_receive(VideoBufferFn fn);

  // --- Video channels --------------------------------------------------------
  // A conference peer connection has a fixed m-line layout, negotiated once
  // per room join (no renegotiation afterwards):
  //   0 audio (both ways), 1 room view (server -> client),
  //   2 screen (client -> server), 3 camera (client -> server, later).
  // Each video m-line uses payload type kVideoPtBase + m-line.
  static constexpr int kMlineRoomView = 1;
  static constexpr int kMlineScreen = 2;
  static constexpr int kMlineCamera = 3;
  static constexpr int kVideoPtBase = 96;

  // Send a switchable VP8 stream on m-line `mline`: a black placeholder until
  // set_video_source() picks a real source, so the m-line is negotiated once
  // and sources change without renegotiation.
  // Offerer: add_video_sender(), in m-line order, before create_offer().
  void add_video_sender(int mline, int width, int height, int fps);
  // Answerer: attach_video_sender() before the offer arrives; the stream is
  // attached to the offered m-line `mline` (which the offer must have as
  // recvonly) when the offer is applied, before the answer is created.
  void attach_video_sender(int mline, int width, int height, int fps);

  // Select the source of the sender on `mline`. Takes effect immediately; no
  // renegotiation. Sources:
  //   ""                 placeholder (black)
  //   "screen"           X11 screen (ximagesrc)
  //   "v4l2:/dev/videoN" built-in / USB camera (any format decodebin knows)
  //   "rtp:PORT[:CODEC]" RTP over UDP on PORT, CODEC h264 (default) | vp8 |
  //                      jpeg (e.g. an IP camera, or ffmpeg/OBS sending to us)
  //   "test[:PATTERN]"   videotestsrc (smpte by default; tests)
  void set_video_source(int mline, const std::string& source);
  static bool is_valid_video_source(const std::string& source);

  // Offerer: add a receive-only VP8 m-line (the next one); `fn` gets every
  // decoded frame (I420).
  void add_video_receive_channel(int mline, VideoBufferFn fn);

  // Offerer: send already-encoded VP8 on m-line `mline` (the server's room
  // view, encoded once per room by RoomCompositor). Returns the appsrc: push
  // VP8 frames (caps video/x-vp8 WxH@fps) without timestamps.
  GstElement* add_encoded_video_sender(int mline, int width, int height,
                                       int fps);

  // Answerer: decode what the remote sends on its m-line `mline` (I420).
  void set_video_receiver(int mline, VideoBufferFn fn);

  // Register a callback for incoming RTP pads (SFU relay source). When set, the
  // peer exposes raw RTP instead of building a decode chain.
  void set_on_rtp_pad(RtpPadFn fn);

  // Request a send-side RTP pad ("sink_%u") for injecting relayed RTP. Must be
  // called before negotiation so the SDP includes the send direction.
  GstPad* request_rtp_sink();

  // Begin negotiation as the offerer.
  void create_offer();

  // Transition the pipeline to PLAYING (media flows). Call this before pushing
  // into the send appsrc so caps/SSRC are established before the offer.
  void play();

  // Set a remote description ("offer" or "answer"). After receiving an offer,
  // this peer automatically creates and reports an answer.
  void set_remote_description(const std::string& type, const std::string& sdp);

  // Add a remote ICE candidate (buffered until the remote description is set).
  void add_ice_candidate(int mline, const std::string& candidate);

  // Callbacks (invoked on the GLib thread). Set before negotiation begins.
  void set_on_sdp(SdpFn fn);
  void set_on_ice(IceFn fn);

  GstElement* webrtc() const { return webrtc_; }
  GstElement* pipeline() const { return pipeline_; }

 private:
  void do_init();
  void do_add_audio_source(const std::string& wave);
  void do_add_mic_source(const std::string& device);
  void do_add_video_source(const std::string& source);
  void do_set_send_source(GstElement* src);
  void do_create_offer();
  void do_set_remote(const std::string& type, const std::string& sdp);
  void do_add_ice(int mline, const std::string& candidate);
  void do_on_pad_added(GstPad* pad);
  void do_on_audio_pad(GstPad* pad);
  void do_on_video_pad(GstPad* pad);
  void do_on_channel_video_pad(GstPad* pad, int mline, VideoBufferFn fn);

  struct VideoSender {
    int width = 0, height = 0, fps = 0;
    bool built = false;
    GstElement* selector = nullptr;
    GstPad* placeholder_pad = nullptr;          // selector sink pad
    GstPad* source_pad = nullptr;               // selector sink pad (live source)
    std::vector<GstElement*> source_branch;     // elements of the live source
    std::string source;                         // current / pending source
  };
  void build_video_sender(int mline, VideoSender& vs);
  void apply_video_source(VideoSender& vs);
  void remove_source_branch(VideoSender& vs);
  GstElement* make_normalizer(const VideoSender& vs,
                              std::vector<GstElement*>& out);
  void flush_pending_ice();
  void maybe_play();

  static void s_on_negotiation_needed(GstElement*, gpointer);
  static void s_on_ice_candidate(GstElement*, guint, gchar*, gpointer);
  static void s_on_pad_added(GstElement*, GstPad*, gpointer);
  static void s_on_offer_created(GstPromise*, gpointer);
  static void s_on_answer_created(GstPromise*, gpointer);
  static void s_on_remote_set(GstPromise*, gpointer);
  static GstFlowReturn s_on_new_sample(GstElement*, gpointer);
  static GstFlowReturn s_on_new_video_sample(GstElement*, gpointer);
  static GstFlowReturn s_on_channel_video_sample(GstElement*, gpointer);

  // user_data of the webrtcbin signals connected in the constructor, where
  // weak_from_this() is still empty. The destructor clears `self` under `m`,
  // so a handler running on a webrtcbin thread either finishes first or sees
  // nullptr: the pipeline is stopped later, off the GLib thread
  // (GstRuntime::retire), so handlers can fire after the destructor.
 public:
  struct SignalCtx {
    std::mutex m;
    WebRtcPeer* self = nullptr;
  };

 private:
  std::shared_ptr<SignalCtx> signal_ctx_ = std::make_shared<SignalCtx>();

  GstRuntime& rt_;
  GstElement* pipeline_ = nullptr;
  bool owns_pipeline_ = true;
  GstElement* webrtc_ = nullptr;
  // a=fingerprint values from the remote SDP; the DTLS handshake is refused
  // unless the peer's certificate matches one (see dtls_policy.hpp).
  std::shared_ptr<dtls_policy::RemoteFingerprints> remote_fingerprints_ =
      std::make_shared<dtls_policy::RemoteFingerprints>();
  bool is_offerer_ = false;
  bool is_answerer_ = false;
  bool offer_created_ = false;
  bool negotiation_needed_ = false;
  bool remote_set_ = false;
  GList* pending_ice_ = nullptr;
  GstElement* recv_tee_ = nullptr;
  bool speaker_enabled_ = false;
  std::string speaker_device_;
  bool echo_cancel_enabled_ = false;
  std::atomic<double> mic_volume_{1.0};
  GstElement* mic_volume_el_ = nullptr;  // owned by pipeline_
  std::atomic<double> speaker_volume_{1.0};
  GstElement* speaker_volume_el_ = nullptr;  // owned by pipeline_
  std::string echo_probe_name_;
  GstElement* echo_probe_ = nullptr;  // created eagerly (before PAUSED)

  SdpFn on_sdp_;
  IceFn on_ice_;
  AudioBufferFn on_audio_buffer_;
  AudioReadyFn on_audio_ready_;
  VideoBufferFn on_video_buffer_;
  RtpPadFn on_rtp_pad_;

  std::map<int, VideoSender> video_senders_;            // by m-line (GLib thread)
  std::map<int, VideoBufferFn> video_receivers_;        // by m-line
};

}  // namespace conf::media
