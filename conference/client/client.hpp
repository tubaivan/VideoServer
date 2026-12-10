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

// Console client for the pinned-TLS control channel. The configuration is
// compiled in (see ClientConfig): server VPN IP, control port, the server SPKI
// pin and this client's certificate. All failures fail closed.
//
// Beyond the control protocol (hello/welcome/ping/pong), it hosts a WebRtcPeer
// (answerer) that receives audio and exchanges SDP/ICE over the control channel
// via media.offer/answer/ice messages.

#include "config.hpp"
#include "message.hpp"
#include "tls.hpp"
#include "media/gst_runtime.hpp"
#include "media/webrtc_peer.hpp"

#include <memory>
#include <atomic>
#include <mutex>
#include <string>

namespace conf {

class ConferenceClient {
 public:
  // Screen stream sent to the server (scaled, aspect kept).
  static constexpr int kScreenWidth = 1280;
  static constexpr int kScreenHeight = 720;
  static constexpr int kScreenFps = 10;
  static constexpr int kCameraWidth = 640;
  static constexpr int kCameraHeight = 360;
  static constexpr int kCameraFps = 20;

  explicit ConferenceClient(ClientConfig cfg);
  ~ConferenceClient();

  ConferenceClient(const ConferenceClient&) = delete;
  ConferenceClient& operator=(const ConferenceClient&) = delete;

  // Connect to the server from any local address (or cfg.source_ip if set)
  // and complete the mutual-TLS handshake with server SPKI pin enforcement.
  // Throws std::runtime_error on any failure (bind, connect, client
  // certificate, handshake, pin mismatch).
  void connect();

  // Send a framed message. Thread-safe. Returns false on write failure.
  bool send(const Message& msg);

  // Receive a framed message (waits up to 10 s for it). Returns false on
  // EOF/close/timeout (see last_error()). Throws ProtocolError on an oversize
  // frame. Thread-safe with respect to send().
  bool receive(Message& out);

  // Wait up to `timeout_ms` for incoming data. Returns true when receive() has
  // something to read (or the connection is gone, so receive() will report
  // it), false on timeout. The socket has a 10 s read timeout, so a reader
  // must not sit in receive() through a quiet period: on timeout it sends a
  // ping (the server answers with pong) to keep the connection alive.
  bool wait_readable(int timeout_ms);

  // Why the connection failed: the reason for the last failed send() or
  // receive() ("read: connection closed by peer (TCP EOF)", "write: Broken
  // pipe", ...). Thread-safe.
  std::string last_error() const;

  // Create the media peer (answerer) with an audio receive chain; `fn` is
  // called for each decoded audio buffer. Answers are sent as media.answer,
  // ICE candidates as media.ice.
  void start_media(media::WebRtcPeer::AudioBufferFn fn);

  // Start media with real audio: microphone capture (autoaudiosrc) for the send
  // side and speaker playback (autoaudiosink) for the receive side. Replaces
  // start_media() + add_media_source() for an interactive client.
  void start_real_audio();

  // Override the audio capture/playback devices (PulseAudio names) used by the
  // next start_real_audio(). Empty strings mean "system default".
  void set_audio_devices(const std::string& source, const std::string& sink);

  // Microphone send level (linear gain, 1.0 = unchanged). Thread-safe; kept
  // across re-joins.
  void set_mic_volume(double gain);
  void set_speaker_volume(double gain);

  // Video (applies to the current media peer and every one created on a
  // later join). The room view arrives on m-line 1: `fn` gets decoded I420
  // frames (on a GStreamer thread). Call before joining.
  void set_room_view_callback(media::WebRtcPeer::VideoBufferFn fn);
  // Offer a screen stream on m-line 2 (black until a source is set). Call
  // before joining.
  void enable_screen_send();
  // Screen source: "" = none (black), "screen" = X11 screen, "test" = test
  // pattern. Only shown to others while holding the presenter lease
  // (screen.request -> screen.grant). Thread-safe, no renegotiation.
  void set_screen_source(const std::string& source);

  // Camera on m-line 3 (640x360 @ 20 fps). enable before joining; the source
  // ("" = off/black, "v4l2:/dev/video0", "rtp:5004:h264", "test", ...) can be
  // switched any time. Tell the server whether to show it with media.state
  // {"camera": true/false}.
  void enable_camera_send();
  void set_camera_source(const std::string& source);

  // Add a synthetic audio source to the media peer (for bidirectional audio).
  // Must be called after start_media() and before the offer is answered.
  // `wave` selects the audiotestsrc waveform ("sine", "silence", ...).
  void add_media_source(const std::string& wave = "sine");

  // Route an incoming control message to the media peer. Returns true if the
  // message was consumed (media.offer / media.ice).
  bool route_media(const Message& msg);

  media::WebRtcPeer* peer() const { return peer_.get(); }
  bool connected() const { return ssl_ != nullptr; }

  // Shut down the socket (unblocks a pending receive) without freeing the SSL
  // object; call close() once the reader has exited.
  void shutdown();

  void close();

 private:
  // (Re)create the answerer peer with the media mode chosen by start_media() or
  // start_real_audio(). Used for the first join and again on re-join.
  void recreate_media();

  ClientConfig cfg_;
  SslContext ssl_ctx_;
  SSL* ssl_ = nullptr;
  int fd_ = -1;

  // Serializes every SSL_read/SSL_write on ssl_: OpenSSL forbids concurrent
  // use of one SSL from several threads (receive thread vs. GUI/GStreamer
  // senders). receive() waits for data with poll() *before* taking it, so a
  // quiet connection never blocks senders.
  std::mutex io_mutex_;
  std::mutex peer_mutex_;  // guards peer_ replacement vs. set_mic_volume()
  std::atomic<double> mic_volume_{1.0};
  std::atomic<double> speaker_volume_{1.0};
  mutable std::mutex error_mutex_;
  std::string last_error_;
  void set_error(std::string why);
  media::GstRuntime rt_;
  std::shared_ptr<media::WebRtcPeer> peer_;
  bool offer_received_ = false;  // set after the first media offer (for re-join)

  media::WebRtcPeer::AudioBufferFn audio_fn_;  // synthetic-audio receive callback
  std::string audio_wave_;                     // synthetic-audio waveform
  bool real_audio_ = false;                    // start_real_audio() was used
  media::WebRtcPeer::VideoBufferFn room_view_fn_;
  bool screen_send_ = false;
  std::string screen_source_;                  // guarded by peer_mutex_
  bool camera_send_ = false;
  std::string camera_source_;                  // guarded by peer_mutex_
};

}  // namespace conf
