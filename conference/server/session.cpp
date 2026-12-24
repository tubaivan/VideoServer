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

#include "session.hpp"

#include "logging.hpp"
#include "server.hpp"
#include "version.hpp"

#include <gst/app/gstappsrc.h>

#include <boost/asio/redirect_error.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/this_coro.hpp>
#include <boost/asio/use_awaitable.hpp>

#include <chrono>
#include <cmath>
#include <cstring>
#include <memory>
#include <string>
#include <utility>

namespace conf {

namespace {

// Push a 20 ms silence buffer into an appsrc (see server.cpp's note about the
// passive mix-minus send appsrc needing data to emit caps).
void push_silence(GstElement* appsrc) {
  constexpr int samples = 48000 * 20 / 1000;
  GstBuffer* buf = gst_buffer_new_allocate(nullptr, samples * 2, nullptr);
  GstMapInfo map;
  if (gst_buffer_map(buf, &map, GST_MAP_WRITE)) {
    std::memset(map.data, 0, map.size);
    gst_buffer_unmap(buf, &map);
  }
  gst_app_src_push_buffer(GST_APP_SRC(appsrc), buf);
}

// RMS of a decoded S16LE mono frame (0..1), for the speaking indicator.
double sample_rms(GstSample* sample) {
  GstBuffer* b = gst_sample_get_buffer(sample);
  GstMapInfo m;
  if (!gst_buffer_map(b, &m, GST_MAP_READ)) return 0.0;
  const gint16* pcm = reinterpret_cast<const gint16*>(m.data);
  int n = static_cast<int>(m.size / 2);
  double sum = 0.0;
  for (int i = 0; i < n; ++i) {
    const double v = pcm[i] / 32768.0;
    sum += v * v;
  }
  gst_buffer_unmap(b, &m);
  return n > 0 ? std::sqrt(sum / n) : 0.0;
}

}  // namespace

Session::Session(ConferenceServer& server, std::string session_id, int client_id,
                 std::string peer_ip, std::function<void(std::string_view)> send)
    : server_(server),
      session_id_(std::move(session_id)),
      client_id_(client_id),
      peer_ip_(std::move(peer_ip)),
      send_(std::move(send)),
      client_name_("client-" + std::to_string(client_id)) {}

Session::~Session() { destroy_media(); }

void Session::destroy_media() {
  if (!peer_) return;
  if (!current_room_.empty()) {
    auto mixer = server_.get_mixer(current_room_);
    if (mixer) mixer->remove_participant(session_id_);
    auto comp = server_.get_compositor(current_room_);
    comp->remove_viewer(session_id_);
    comp->remove_camera(session_id_);
    if (comp->presenter() == session_id_) comp->set_presenter("");
    comp.reset();
    server_.release_compositor_if_unused(current_room_);
  }
  peer_.reset();
  current_room_.clear();
}

boost::asio::awaitable<void> Session::create_media(std::string room) {
  log("create_media: " + session_id_ + " room=" + room);
  peer_ = std::make_shared<media::WebRtcPeer>(server_.rt_);

  // The SDP/ICE callbacks run on GStreamer threads: capture the session id and
  // the send callback (which holds the transport's write queue) by value, so
  // they stay valid after the session is gone.
  const std::string sid = session_id_;
  const auto send = send_;
  peer_->set_on_sdp([send, sid](const std::string& type, const std::string& sdp) {
    if (type == "offer") {
      log("media.offer sent to " + sid);
      Message m;
      m.type = MessageType::MediaOffer;
      m.session_id = sid;
      m.payload = {{"sdp", sdp}};
      send(m.serialize());
    }
  });
  peer_->set_on_ice([send, sid](int mline, const std::string& cand) {
    Message m;
    m.type = MessageType::MediaIce;
    m.session_id = sid;
    m.payload = {{"mline", mline}, {"candidate", cand}};
    send(m.serialize());
  });

  GstElement* appsrc = peer_->enable_audio_send();
  auto mixer = server_.get_mixer(room);
  mixer->add_participant(session_id_, appsrc);
  // A client muted before joining (e.g. push-to-talk) must stay muted.
  mixer->set_muted(session_id_, muted_);

  // Video: m-line 1 = the room view, m-line 2 = screen, m-line 3 = camera.
  auto comp = server_.get_compositor(room);
  GstElement* view_src = peer_->add_encoded_video_sender(
      media::WebRtcPeer::kMlineRoomView, media::RoomCompositor::kWidth,
      media::RoomCompositor::kHeight, media::RoomCompositor::kFps);
  comp->add_viewer(session_id_, view_src);
  peer_->add_video_receive_channel(
      media::WebRtcPeer::kMlineScreen,
      [comp, sid](GstSample* s) { comp->on_screen_frame(sid, s); });
  comp->add_camera(session_id_, client_name_);
  comp->set_camera_on(session_id_, camera_on_);
  peer_->add_video_receive_channel(
      media::WebRtcPeer::kMlineCamera,
      [comp, sid](GstSample* s) { comp->on_camera_frame(sid, s); });
  if (server_.room_manager_.presenter(room) == session_id_)
    comp->set_presenter(session_id_);

  ConferenceServer* srv = &server_;
  peer_->enable_audio_receive([mixer, sid, srv](GstSample* s) {
    const int n =
        srv->received_buffers_.fetch_add(1, std::memory_order_relaxed) + 1;
    const double rms = sample_rms(s);
    if (n == 1) {
      log("first audio from " + sid + " (rms=" + std::to_string(rms) + ")");
    } else if (n % 100 == 0) {
      log("audio " + sid + " bufs=" + std::to_string(n) +
          " rms=" + std::to_string(rms));
    }
    mixer->on_pcm(sid, s);
    srv->room_manager_.update_speaking(sid, rms);
  });

  // Bootstrap the passive send appsrc with silence so the encode chain emits
  // caps and assigns an SSRC before the offer is created.
  peer_->play();
  boost::asio::steady_timer bootstrap(
      co_await boost::asio::this_coro::executor);
  for (int i = 0; i < 20; ++i) {
    push_silence(appsrc);
    bootstrap.expires_after(std::chrono::milliseconds(20));
    boost::system::error_code ec;
    co_await bootstrap.async_wait(
        boost::asio::redirect_error(boost::asio::use_awaitable, ec));
    if (ec) break;  // shutting down
  }
  peer_->create_offer();
  current_room_ = room;
  co_return;
}

void Session::disconnect(const std::string& reason) {
  log("disconnected: " + client_name_ + " (" + peer_ip_ + ", client " +
      std::to_string(client_id_) + ", " + session_id_ + ") reason: " + reason +
      (current_room_.empty() ? "" : ", room " + current_room_));
  server_.room_manager_.unregister_participant(session_id_);
  destroy_media();
}

boost::asio::awaitable<bool> Session::handle(Message msg) {
  switch (msg.type) {
    case MessageType::Hello: {
      if (msg.payload.contains("name") && msg.payload["name"].is_string() &&
          !msg.payload["name"].get<std::string>().empty()) {
        client_name_ = msg.payload["name"].get<std::string>();
      }
      server_.room_manager_.set_name(session_id_, client_name_);
      if (peer_ && !current_room_.empty())
        server_.get_compositor(current_room_)->set_name(session_id_, client_name_);
      log("hello: " + client_name_ + " (" + peer_ip_ + ", client " +
          std::to_string(client_id_) + ")");
      Message w;
      w.type = MessageType::Welcome;
      w.session_id = session_id_;
      w.payload = {{"name", client_name_}, {"server", build_version()}};
      if (!server_.settings_.xmpp_domain.empty()) {
        w.payload["chat"] = {{"domain", server_.settings_.xmpp_domain},
                             {"muc", server_.settings_.xmpp_muc_domain},
                             {"port", server_.settings_.xmpp_port},
                             {"host", server_.settings_.xmpp_host}};
        // The browser speaks XMPP over wss://<server>:<web_port>/xmpp with
        // this ticket; each hello issues a fresh one (chat reconnects).
        if (web_ && server_.settings_.xmpp_ws_port != 0) {
          w.payload["chat"]["ws"] = "/xmpp";
          w.payload["chat"]["ticket"] =
              server_.issue_chat_ticket(client_id_, peer_ip_);
        }
      }
      send(w);
      break;
    }
    case MessageType::MediaAnswer: {
      log("media.answer from " + client_name_);
      if (peer_ && msg.payload.contains("sdp") &&
          msg.payload["sdp"].is_string()) {
        peer_->set_remote_description("answer",
                                      msg.payload["sdp"].get<std::string>());
      }
      break;
    }
    case MessageType::MediaIce: {
      if (peer_ && msg.payload.contains("mline") &&
          msg.payload["mline"].is_number_integer() &&
          msg.payload.contains("candidate") &&
          msg.payload["candidate"].is_string()) {
        peer_->add_ice_candidate(msg.payload["mline"].get<int>(),
                                 msg.payload["candidate"].get<std::string>());
      }
      break;
    }
    case MessageType::MediaState: {
      if (msg.payload.contains("muted") && msg.payload["muted"].is_boolean()) {
        muted_ = msg.payload["muted"].get<bool>();
        log("media.state: " + client_name_ + " muted=" + (muted_ ? "1" : "0"));
        server_.room_manager_.set_muted(session_id_, muted_);
        if (!current_room_.empty()) {
          auto mixer = server_.get_mixer(current_room_);
          if (mixer) mixer->set_muted(session_id_, muted_);
        }
      }
      if (msg.payload.contains("camera") && msg.payload["camera"].is_boolean()) {
        camera_on_ = msg.payload["camera"].get<bool>();
        log("media.state: " + client_name_ + " camera=" +
            (camera_on_ ? "on" : "off"));
        if (peer_ && !current_room_.empty())
          server_.get_compositor(current_room_)
              ->set_camera_on(session_id_, camera_on_);
      }
      break;
    }
    case MessageType::ScreenRequest: {
      std::string room_name = current_room_;
      if (msg.payload.contains("room") && msg.payload["room"].is_string()) {
        room_name = msg.payload["room"].get<std::string>();
      }
      std::string err;
      if (server_.room_manager_.request_presenter(session_id_, room_name, err)) {
        log("screen.request granted: " + client_name_ + " in " + room_name);
        if (peer_ && room_name == current_room_)
          server_.get_compositor(room_name)->set_presenter(session_id_);
        Message g;
        g.type = MessageType::ScreenGrant;
        g.session_id = session_id_;
        g.request_id = msg.request_id;
        g.payload = {{"room", room_name}};
        send(g);
      } else {
        log("screen.request rejected: " + client_name_ + " (" + err + ")");
        Message e;
        e.type = MessageType::Error;
        e.session_id = session_id_;
        e.request_id = msg.request_id;
        e.payload = {{"reason", err}};
        send(e);
      }
      break;
    }
    case MessageType::ScreenRelease: {
      log("screen.release: " + client_name_);
      server_.room_manager_.release_presenter(session_id_);
      if (!current_room_.empty()) {
        auto comp = server_.get_compositor(current_room_);
        if (comp->presenter() == session_id_) comp->set_presenter("");
      }
      break;
    }
    case MessageType::RoomList: {
      Message r;
      r.type = MessageType::RoomList;
      r.session_id = session_id_;
      r.request_id = msg.request_id;
      nlohmann::json arr = nlohmann::json::array();
      for (const auto& room : server_.room_manager_.list_rooms()) {
        arr.push_back({{"name", room.name},
                       {"capacity", room.capacity},
                       {"participants", room.participant_count}});
      }
      r.payload = {{"rooms", arr}};
      send(r);
      break;
    }
    case MessageType::RoomJoin: {
      std::string room_name;
      if (msg.payload.contains("room") && msg.payload["room"].is_string()) {
        room_name = msg.payload["room"].get<std::string>();
      }
      std::string err;
      if (!server_.room_manager_.join(session_id_, room_name, err)) {
        log("room.join rejected: " + client_name_ + " -> " + room_name + " (" +
            err + ")");
        Message e;
        e.type = MessageType::Error;
        e.session_id = session_id_;
        e.request_id = msg.request_id;
        e.payload = {{"reason", err}};
        send(e);
      } else {
        log("room.join: " + client_name_ + " -> " + room_name);
        destroy_media();
        co_await create_media(room_name);
      }
      break;
    }
    case MessageType::RoomLeave: {
      log("room.leave: " + client_name_);
      server_.room_manager_.leave(session_id_);
      destroy_media();
      break;
    }
    case MessageType::Ping: {
      Message p;
      p.type = MessageType::Pong;
      p.session_id = session_id_;
      p.request_id = msg.request_id;
      send(p);
      break;
    }
    default: {
      log("unsupported message type from " + client_name_);
      Message e;
      e.type = MessageType::Error;
      e.session_id = session_id_;
      e.payload = {{"reason", "unsupported"}};
      send(e);
      break;
    }
  }
  co_return true;
}

}  // namespace conf
