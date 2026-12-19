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

#include "client.hpp"

#include "net.hpp"
#include "socket_compat.hpp"
#include "tls_transport.hpp"

#include <openssl/ssl.h>


#include <cstdio>
#include <cstdlib>
#include <stdexcept>
#include <utility>

namespace conf {

ConferenceClient::ConferenceClient(ClientConfig cfg) : cfg_(std::move(cfg)) {}

ConferenceClient::~ConferenceClient() { close(); }

void ConferenceClient::connect() {
  // Reset any previous connection/peer (reconnect support).
  close();
  {
    std::lock_guard<std::mutex> lk(peer_mutex_);
    peer_.reset();
  }
  offer_received_ = false;
  set_error("");

  fd_ = net::tcp_connect(cfg_.server_vpn_ip, cfg_.control_port,
                         cfg_.source_ip);
  net::set_socket_timeouts(fd_, 10);

  ssl_ctx_ = make_client_ssl_context(cfg_.client_cert_path, cfg_.client_key_path);
  ssl_ = SSL_new(ssl_ctx_.get());
  if (!ssl_) {
    close();
    throw std::runtime_error("SSL_new failed");
  }
  SSL_set_fd(ssl_, fd_);
  // Allow concurrent read (receive on caller thread) + write (media callbacks
  // on GStreamer threads).
  SSL_set_mode(ssl_, SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER |
                         SSL_MODE_ENABLE_PARTIAL_WRITE);
  ssl_enforce_pin(ssl_, cfg_.server_spki_sha256);

  if (SSL_connect(ssl_) != 1) {
    SSL_free(ssl_);
    ssl_ = nullptr;
    net::close_socket(fd_);
    fd_ = -1;
    throw std::runtime_error(
        "TLS handshake failed (pin mismatch or server unavailable)");
  }
}

std::string ConferenceClient::last_error() const {
  std::lock_guard<std::mutex> lk(error_mutex_);
  return last_error_.empty() ? "unknown" : last_error_;
}

void ConferenceClient::set_error(std::string why) {
  std::lock_guard<std::mutex> lk(error_mutex_);
  last_error_ = std::move(why);
}

bool ConferenceClient::send(const Message& msg) {
  if (!ssl_) return false;
  std::lock_guard<std::mutex> lk(io_mutex_);
  if (ssl_write_frame(ssl_, msg.serialize())) return true;
  set_error("write (" + std::string(to_string(msg.type)) +
            "): " + last_ssl_io_error());
  return false;
}

bool ConferenceClient::wait_readable(int timeout_ms) {
  if (!ssl_ || fd_ < 0) return true;  // receive() reports the closed state
  {
    std::lock_guard<std::mutex> lk(io_mutex_);
    if (SSL_pending(ssl_) > 0) return true;
  }
  // >0 readable/error, <0 EINTR etc.
  return net::wait_readable(fd_, timeout_ms) != 0;
}

bool ConferenceClient::receive(Message& out) {
  if (!ssl_) return false;
  // Wait for data without holding io_mutex_ (senders keep working), then read
  // the frame under it.
  {
    bool pending;
    {
      std::lock_guard<std::mutex> lk(io_mutex_);
      pending = SSL_pending(ssl_) > 0;
    }
    if (!pending) {
      int r = net::wait_readable(fd_, 10000);
      if (r == 0) {
        set_error("read: timed out (no data from the server for 10 s)");
        return false;
      }
    }
  }
  std::string payload;
  std::lock_guard<std::mutex> lk(io_mutex_);
  if (!ssl_read_frame(ssl_, kMaxFrameSize, payload)) {
    set_error("read: " + last_ssl_io_error());
    return false;
  }
  out = Message::parse(payload);
  return true;
}

void ConferenceClient::recreate_media() {
  {
    auto fresh = std::make_shared<media::WebRtcPeer>(rt_);
    std::lock_guard<std::mutex> lk(peer_mutex_);
    peer_ = std::move(fresh);
  }
  peer_->set_on_sdp([this](const std::string& type, const std::string& sdp) {
    if (std::getenv("CONF_MEDIA_DEBUG"))
      std::fprintf(stderr, "=== local %s\n%s\n", type.c_str(), sdp.c_str());
    if (type == "answer") {
      Message m;
      m.type = MessageType::MediaAnswer;
      m.payload = {{"sdp", sdp}};
      send(m);
    }
  });
  peer_->set_on_ice([this](int mline, const std::string& cand) {
    Message m;
    m.type = MessageType::MediaIce;
    m.payload = {{"mline", mline}, {"candidate", cand}};
    send(m);
  });

  if (real_audio_) {
    peer_->set_speaker_volume(speaker_volume_.load());
    peer_->enable_speaker(cfg_.audio_sink);
    peer_->enable_echo_cancellation();
    peer_->set_mic_volume(mic_volume_.load());
    peer_->add_mic_source(cfg_.audio_source);
  } else {
    peer_->enable_audio_receive(audio_fn_);
    if (!audio_wave_.empty()) peer_->add_audio_source(audio_wave_);
  }

  // Video channels (see WebRtcPeer: m-line 1 room view, 2 screen).
  if (room_view_fn_)
    peer_->set_video_receiver(media::WebRtcPeer::kMlineRoomView, room_view_fn_);
  if (screen_send_) {
    peer_->attach_video_sender(media::WebRtcPeer::kMlineScreen, kScreenWidth,
                               kScreenHeight, kScreenFps);
    std::string src;
    {
      std::lock_guard<std::mutex> lk(peer_mutex_);
      src = screen_source_;
    }
    if (!src.empty())
      peer_->set_video_source(media::WebRtcPeer::kMlineScreen, src);
  }
  if (camera_send_) {
    peer_->attach_video_sender(media::WebRtcPeer::kMlineCamera, kCameraWidth,
                               kCameraHeight, kCameraFps);
    std::string src;
    {
      std::lock_guard<std::mutex> lk(peer_mutex_);
      src = camera_source_;
    }
    if (!src.empty())
      peer_->set_video_source(media::WebRtcPeer::kMlineCamera, src);
  }
}

void ConferenceClient::enable_camera_send() { camera_send_ = true; }

void ConferenceClient::set_camera_source(const std::string& source) {
  std::lock_guard<std::mutex> lk(peer_mutex_);
  camera_source_ = source;
  if (peer_ && camera_send_)
    peer_->set_video_source(media::WebRtcPeer::kMlineCamera, source);
}

void ConferenceClient::set_room_view_callback(
    media::WebRtcPeer::VideoBufferFn fn) {
  room_view_fn_ = std::move(fn);
}

void ConferenceClient::enable_screen_send() { screen_send_ = true; }

void ConferenceClient::set_screen_source(const std::string& source) {
  std::lock_guard<std::mutex> lk(peer_mutex_);
  screen_source_ = source;
  if (peer_ && screen_send_)
    peer_->set_video_source(media::WebRtcPeer::kMlineScreen, source);
}

void ConferenceClient::start_media(media::WebRtcPeer::AudioBufferFn fn) {
  audio_fn_ = std::move(fn);
  real_audio_ = false;
  recreate_media();
}

void ConferenceClient::add_media_source(const std::string& wave) {
  audio_wave_ = wave;
  if (peer_) peer_->add_audio_source(wave);
}

void ConferenceClient::set_audio_devices(const std::string& source,
                                         const std::string& sink) {
  cfg_.audio_source = source;
  cfg_.audio_sink = sink;
}

void ConferenceClient::set_mic_volume(double gain) {
  mic_volume_.store(gain);
  std::lock_guard<std::mutex> lk(peer_mutex_);
  if (peer_ && real_audio_) peer_->set_mic_volume(gain);
}

void ConferenceClient::set_speaker_volume(double gain) {
  speaker_volume_.store(gain);
  std::lock_guard<std::mutex> lk(peer_mutex_);
  if (peer_ && real_audio_) peer_->set_speaker_volume(gain);
}

void ConferenceClient::start_real_audio() {
  real_audio_ = true;
  if (!peer_) recreate_media();
}

bool ConferenceClient::route_media(const Message& msg) {
  if (!peer_) return false;
  if (msg.type == MessageType::MediaOffer) {
    if (msg.payload.contains("sdp") && msg.payload["sdp"].is_string()) {
      // A fresh offer on an already-negotiated peer is a re-join: the server
      // creates a new offerer per join, so tear down our old answerer and
      // recreate it (a single webrtcbin can't cleanly renegotiate a new DTLS
      // session).
      if (offer_received_) {
        {
          std::lock_guard<std::mutex> lk(peer_mutex_);
          peer_.reset();
        }
        recreate_media();
      }
      offer_received_ = true;
      if (std::getenv("CONF_MEDIA_DEBUG"))
        std::fprintf(stderr, "=== remote offer\n%s\n",
                     msg.payload["sdp"].get<std::string>().c_str());
      peer_->set_remote_description("offer",
                                    msg.payload["sdp"].get<std::string>());
    }
    return true;
  }
  if (msg.type == MessageType::MediaIce) {
    if (msg.payload.contains("mline") &&
        msg.payload["mline"].is_number_integer() &&
        msg.payload.contains("candidate") &&
        msg.payload["candidate"].is_string()) {
      peer_->add_ice_candidate(msg.payload["mline"].get<int>(),
                               msg.payload["candidate"].get<std::string>());
    }
    return true;
  }
  return false;
}

void ConferenceClient::shutdown() {
  if (fd_ >= 0) {
    net::shutdown_socket(fd_);
  }
}

void ConferenceClient::close() {
  if (ssl_) {
    SSL_free(ssl_);
    ssl_ = nullptr;
  }
  if (fd_ >= 0) {
    net::close_socket(fd_);
    fd_ = -1;
  }
}

}  // namespace conf
