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

#include "gui_client.hpp"

#include "client_settings.hpp"

#include <gst/video/video.h>

#include <QApplication>
#include <QKeyEvent>
#include <QInputDialog>
#include <QCheckBox>
#include <QComboBox>
#include <QHBoxLayout>
#include <QKeySequence>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMessageBox>
#include <QDateTime>
#include <QPainter>
#include <QPointer>
#include <QTimer>
#include <QPushButton>
#include <QSplitter>
#include <QTabBar>
#include <QTabWidget>
#include <QTextBrowser>
#include <QSignalBlocker>
#include <QSlider>
#include <QVBoxLayout>
#include <QWidget>

#include <chrono>
#include <thread>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace conf_gui {

using conf::Message;
using conf::MessageType;
using conf::kClientPingIntervalMs;

namespace {

// Auto-reconnect backoff: start at 1 s and double up to 30 s. Reset after a
// successful connect.
constexpr int kReconnectInitialMs = 1000;
constexpr int kReconnectMaxMs = 30000;

struct DeviceInfo {
  std::string name;     // device identifier: PulseAudio name (Linux) or
                        // WASAPI device id (Windows)
  std::string display;  // human-readable name
};

[[maybe_unused]] std::string trim_ws(const std::string& s) {
  std::size_t b = s.find_first_not_of(" \t\r\n");
  if (b == std::string::npos) return "";
  std::size_t e = s.find_last_not_of(" \t\r\n");
  return s.substr(b, e - b + 1);
}

#ifdef _WIN32
// Windows: WASAPI endpoints from GStreamer's device monitor (the wasapi2
// provider only; loopback "sources" of the speakers are left out).
std::vector<DeviceInfo> enumerate_devices(bool sources) {
  std::vector<DeviceInfo> out;
  GstDeviceMonitor* mon = gst_device_monitor_new();
  gst_device_monitor_add_filter(mon, sources ? "Audio/Source" : "Audio/Sink",
                                nullptr);
  if (gst_device_monitor_start(mon)) {
    GList* devs = gst_device_monitor_get_devices(mon);
    for (GList* l = devs; l; l = l->next) {
      GstDevice* d = GST_DEVICE(l->data);
      GstStructure* props = gst_device_get_properties(d);
      if (!props) continue;
      const char* api = gst_structure_get_string(props, "device.api");
      const char* id = gst_structure_get_string(props, "device.id");
      gboolean loopback = FALSE;
      gst_structure_get_boolean(props, "wasapi2.device.loopback", &loopback);
      if (api && std::string(api) == "wasapi2" && id && *id && !loopback) {
        gchar* name = gst_device_get_display_name(d);
        out.push_back({id, name ? name : id});
        g_free(name);
      }
      gst_structure_free(props);
    }
    g_list_free_full(devs, gst_object_unref);
    gst_device_monitor_stop(mon);
  }
  gst_object_unref(mon);
  return out;
}
#else
// Enumerate PulseAudio sources (sources=true) or sinks (sources=false) via
// `pactl list`, returning (name, description) pairs. Linux/PulseAudio-specific;
// the default audio path is cross-platform (autoaudiosrc/autoaudiosink).
std::vector<DeviceInfo> enumerate_devices(bool sources) {
  std::vector<DeviceInfo> out;
  std::string cmd = sources ? "pactl list sources" : "pactl list sinks";
  FILE* f = popen(cmd.c_str(), "r");
  if (!f) return out;

  std::string name, desc;
  auto flush = [&]() {
    if (!name.empty()) out.push_back({name, desc.empty() ? name : desc});
    name.clear();
    desc.clear();
  };

  char line[512];
  while (fgets(line, sizeof(line), f)) {
    std::string s = trim_ws(line);
    if (s.rfind("Name: ", 0) == 0) {
      flush();
      name = trim_ws(s.substr(6));
    } else if (s.rfind("Description: ", 0) == 0) {
      desc = trim_ws(s.substr(13));
    }
  }
  flush();
  pclose(f);
  return out;
}
#endif

}  // namespace

namespace {
void clog(const std::string& msg);  // timestamped log on stderr (below)

// Decoded I420 sample -> RGB32 QImage (BT.601 limited range).
QImage i420_to_image(GstSample* s) {
  GstVideoInfo info;
  GstCaps* caps = gst_sample_get_caps(s);
  if (!caps || !gst_video_info_from_caps(&info, caps)) return {};
  GstVideoFrame f;
  if (!gst_video_frame_map(&f, &info, gst_sample_get_buffer(s), GST_MAP_READ))
    return {};
  const int w = GST_VIDEO_FRAME_WIDTH(&f), h = GST_VIDEO_FRAME_HEIGHT(&f);
  const auto* Y = static_cast<const guint8*>(GST_VIDEO_FRAME_PLANE_DATA(&f, 0));
  const auto* U = static_cast<const guint8*>(GST_VIDEO_FRAME_PLANE_DATA(&f, 1));
  const auto* V = static_cast<const guint8*>(GST_VIDEO_FRAME_PLANE_DATA(&f, 2));
  const int ys = GST_VIDEO_FRAME_PLANE_STRIDE(&f, 0);
  const int us = GST_VIDEO_FRAME_PLANE_STRIDE(&f, 1);
  const int vs = GST_VIDEO_FRAME_PLANE_STRIDE(&f, 2);
  QImage img(w, h, QImage::Format_RGB32);
  auto clamp = [](int v) { return v < 0 ? 0 : (v > 255 ? 255 : v); };
  for (int y = 0; y < h; ++y) {
    auto* line = reinterpret_cast<QRgb*>(img.scanLine(y));
    const guint8* yr = Y + y * ys;
    const guint8* ur = U + (y / 2) * us;
    const guint8* vr = V + (y / 2) * vs;
    for (int x = 0; x < w; ++x) {
      const int c = 298 * (yr[x] - 16);
      const int d = ur[x / 2] - 128;
      const int e = vr[x / 2] - 128;
      line[x] = qRgb(clamp((c + 409 * e + 128) >> 8),
                     clamp((c - 100 * d - 208 * e + 128) >> 8),
                     clamp((c + 516 * d + 128) >> 8));
    }
  }
  gst_video_frame_unmap(&f);
  return img;
}
}  // namespace

// --- VideoWidget ---------------------------------------------------------------

VideoWidget::VideoWidget(QWidget* parent) : QWidget(parent) {
  setMinimumSize(320, 180);
  setAttribute(Qt::WA_OpaquePaintEvent);
}

void VideoWidget::setFrame(const QImage& frame) {
  frame_ = frame;
  update();
}

void VideoWidget::clear() {
  frame_ = QImage();
  update();
}

void VideoWidget::paintEvent(QPaintEvent*) {
  QPainter p(this);
  p.fillRect(rect(), Qt::black);
  if (frame_.isNull()) {
    p.setPen(Qt::gray);
    p.drawText(rect(), Qt::AlignCenter, "No video (join a room)");
    return;
  }
  QSize s = frame_.size().scaled(size(), Qt::KeepAspectRatio);
  QRect r(QPoint((width() - s.width()) / 2, (height() - s.height()) / 2), s);
  p.setRenderHint(QPainter::SmoothPixmapTransform);
  p.drawImage(r, frame_);
}

ClientController::ClientController(conf::ClientConfig cfg, QObject* parent)
    : QObject(parent),
      cfg_(std::move(cfg)),
      client_(std::make_unique<conf::ConferenceClient>(cfg_)),
      name_(cfg_.client_name) {
  // Video: the room view (decoded I420 -> QImage, queued to the UI thread)
  // and a screen stream we can switch on when we get the presenter lease.
  client_->set_room_view_callback([this](GstSample* s) {
    QImage img = i420_to_image(s);
    if (!img.isNull()) emit roomViewFrame(img);
  });
  client_->enable_screen_send();
  client_->enable_camera_send();
  client_->set_mic_volume(cfg_.mic_volume / 100.0);
  client_->set_speaker_volume(cfg_.speaker_volume / 100.0);
}

ClientController::~ClientController() {
  chat_.stop();  // its callbacks emit our signals
  running_.store(false);
  if (client_) client_->shutdown();
  if (worker_.joinable()) worker_.join();
}

void ClientController::start() {
  if (running_.load()) return;  // already connected; ignore duplicate Connect
  running_.store(true);
  if (worker_.joinable()) worker_.join();  // drain any previous worker
  worker_ = std::thread([this] { run(); });
}

void ClientController::disconnect() {
  running_.store(false);
  if (client_) client_->shutdown();  // unblocks a pending receive/read
}

void ClientController::joinRoom(const QString& room) {
  if (!room.isEmpty()) {
    {
      std::lock_guard<std::mutex> lk(room_mutex_);
      last_room_ = room.toStdString();  // rejoin it after a reconnect
    }
    Message m;
    m.type = MessageType::RoomJoin;
    m.payload = {{"room", room.toStdString()}};
    client_->send(m);
    chat_.join_room(room.toStdString());  // the room's chat goes with it
  }
}

void ClientController::leaveRoom() {
  {
    std::lock_guard<std::mutex> lk(room_mutex_);
    last_room_.clear();
  }
  if (sharing_.exchange(false)) {  // the server drops the lease on leave
    client_->set_screen_source("");
    emit screenShareState(false);
  }
  share_pending_.store(false);
  reshare_.store(false);
  Message m;
  m.type = MessageType::RoomLeave;
  client_->send(m);
  chat_.leave_room();
}

void ClientController::sendChat(const QString& text) {
  chat_.send_room(text.toStdString());
}

void ClientController::sendPrivate(const QString& nick, const QString& text) {
  chat_.send_private(nick.toStdString(), text.toStdString());
}

void ClientController::applyChatNick() { chat_.set_nick(name_); }

void ClientController::startScreenShare() {
  if (sharing_.load() || share_pending_.exchange(true)) return;
  Message m;
  m.type = MessageType::ScreenRequest;  // current room (server side)
  client_->send(m);
}

void ClientController::startCamera(const QString& source) {
  if (source.isEmpty()) return;
  client_->set_camera_source(source.toStdString());
  clog("camera: " + source.toStdString());
  if (!camera_on_.exchange(true)) {
    Message m;
    m.type = MessageType::MediaState;
    m.payload = {{"camera", true}};
    client_->send(m);
    emit cameraState(true);
  }
}

void ClientController::stopCamera() {
  client_->set_camera_source("");
  if (camera_on_.exchange(false)) {
    clog("camera: off");
    Message m;
    m.type = MessageType::MediaState;
    m.payload = {{"camera", false}};
    client_->send(m);
    emit cameraState(false);
  }
}

void ClientController::stopScreenShare() {
  share_pending_.store(false);
  reshare_.store(false);  // an explicit stop must not reshare after a reconnect
  if (!sharing_.exchange(false)) return;
  client_->set_screen_source("");
  Message m;
  m.type = MessageType::ScreenRelease;
  client_->send(m);
  emit screenShareState(false);
}

void ClientController::startChat(const Message& welcome) {
  if (!welcome.payload.contains("chat") ||
      !welcome.payload["chat"].is_object()) {
    clog("chat: not configured on this server");
    emit chatAvailable(false);
    return;
  }
  const auto& c = welcome.payload["chat"];
  conf::ChatSettings s;
  s.domain = c.value("domain", "");
  s.muc = c.value("muc", "");
  s.port = static_cast<std::uint16_t>(c.value("port", 5222));
  s.host = c.value("host", "");
  if (s.host.empty()) s.host = cfg_.server_vpn_ip;  // same server
  s.pin = cfg_.server_spki_sha256;  // Prosody uses the server's certificate
  s.nick = name_;
  if (s.domain.empty() || s.muc.empty()) {
    emit chatAvailable(false);
    return;
  }
  emit chatAvailable(true);
  clog("chat: " + s.domain + " at " + s.host + ":" + std::to_string(s.port));

  conf::ChatClient::Callbacks cb;
  cb.on_state = [this](bool connected, const std::string& detail) {
    clog(std::string("chat: ") + (connected ? "connected" : "disconnected: ") +
         (connected ? "" : detail));
    emit chatState(connected, QString::fromStdString(detail));
  };
  cb.on_joined = [this](const std::string& room, const std::string& nick) {
    clog("chat: joined #" + room + " as '" + nick + "'");
    emit chatJoined(QString::fromStdString(room), QString::fromStdString(nick));
  };
  cb.on_left = [this](const std::string& room) {
    emit chatLeft(QString::fromStdString(room));
  };
  cb.on_occupants = [this](const std::string& room,
                           const std::vector<std::string>& nicks) {
    std::string all;
    for (const auto& n : nicks) all += (all.empty() ? "" : ", ") + n;
    clog("chat: in #" + room + ": " + all);
    QStringList l;
    for (const auto& n : nicks) l << QString::fromStdString(n);
    emit chatOccupants(QString::fromStdString(room), l);
  };
  cb.on_message = [this](const conf::ChatMessage& m) {
    QVariantMap v;
    v["room"] = QString::fromStdString(m.room);
    v["from"] = QString::fromStdString(m.from);
    v["to"] = QString::fromStdString(m.to);
    v["body"] = QString::fromStdString(m.body);
    v["stamp"] = QString::fromStdString(m.stamp);
    v["private"] = m.is_private;
    v["outgoing"] = m.outgoing;
    v["history"] = m.history;
    v["self"] = m.self;
    emit chatMessage(v);
  };
  cb.on_error = [this](const std::string& e) {
    clog("chat error: " + e);
    emit chatError(QString::fromStdString(e));
  };
  chat_.start(std::move(s), std::move(cb));
}

void ClientController::setMuted(bool muted) {
  // Send only real changes (push-to-talk and the checkbox both land here).
  if (last_muted_.exchange(muted ? 1 : 0) == (muted ? 1 : 0)) return;
  Message m;
  m.type = MessageType::MediaState;
  m.payload = {{"muted", muted}};
  client_->send(m);
}

void ClientController::refreshRooms() {
  Message m;
  m.type = MessageType::RoomList;
  client_->send(m);
}

void ClientController::setAudioDevice(const QString& source, const QString& sink) {
  client_->set_audio_devices(source.toStdString(), sink.toStdString());
}

void ClientController::setMicVolume(int percent) {
  client_->set_mic_volume(percent / 100.0);
}

void ClientController::setSpeakerVolume(int percent) {
  client_->set_speaker_volume(percent / 100.0);
}

void ClientController::setName(const QString& name) {
  name_ = name.toStdString();
}

void ClientController::enumerateDevices() {
  // Device providers can block (a slow driver; under Wine the Windows ones
  // never return), so enumerate off the GUI thread and hand the lists back to
  // it. Until then the selectors offer only "Default" / no camera.
  QPointer<ClientController> self(this);
  std::thread([self] {
    QVariantList sources, sinks, cameras;
    collect_devices(sources, sinks, cameras);
    clog("devices: " + std::to_string(sources.size()) + " microphones, " +
         std::to_string(sinks.size()) + " speakers, " +
         std::to_string(cameras.size()) + " cameras");
    QMetaObject::invokeMethod(
        qApp,
        [self, sources, sinks, cameras] {
          if (!self) return;
          emit self->devicesEnumerated(sources, sinks);
          emit self->camerasEnumerated(cameras);
        },
        Qt::QueuedConnection);
  }).detach();
}

void ClientController::collect_devices(QVariantList& sources,
                                       QVariantList& sinks,
                                       QVariantList& cameras) {
  for (const auto& d : enumerate_devices(true)) {
    QVariantMap m;
    m["name"] = QString::fromStdString(d.name);
    m["display"] = QString::fromStdString(d.display);
    sources << m;
  }
  for (const auto& d : enumerate_devices(false)) {
    QVariantMap m;
    m["name"] = QString::fromStdString(d.name);
    m["display"] = QString::fromStdString(d.display);
    sinks << m;
  }

  // Cameras (V4L2 / Media Foundation), via GStreamer's device monitor.
  QStringList seen;
  GstDeviceMonitor* mon = gst_device_monitor_new();
  gst_device_monitor_add_filter(mon, "Video/Source", nullptr);
  if (gst_device_monitor_start(mon)) {
    GList* devs = gst_device_monitor_get_devices(mon);
    for (GList* l = devs; l; l = l->next) {
      GstDevice* d = GST_DEVICE(l->data);
      GstStructure* props = gst_device_get_properties(d);
      const char* path = nullptr;
      [[maybe_unused]] const char* api = nullptr;
      if (props) {
        api = gst_structure_get_string(props, "device.api");
        path = gst_structure_get_string(props, "api.v4l2.path");
        if (!path) path = gst_structure_get_string(props, "device.path");
      }
#ifdef _WIN32
      // Media Foundation cameras: source "mf:<device path>".
      if (path && api && std::string(api) == "mediafoundation" && *path &&
          !seen.contains(QString(path))) {
        seen << path;
        gchar* name = gst_device_get_display_name(d);
        QString label = name ? QString(name) : QString("Camera");
        const int colon = label.indexOf(": ");  // "Model: Model" -> "Model"
        if (colon > 0 && label.left(colon) == label.mid(colon + 2))
          label = label.left(colon);
        QVariantMap m;
        m["display"] = label;
        m["source"] = QString("mf:") + path;
        cameras << m;
        g_free(name);
      }
#endif
      if (path && g_str_has_prefix(path, "/dev/video") &&
          !seen.contains(QString(path))) {
        seen << path;
        gchar* name = gst_device_get_display_name(d);
        // V4L2 names are often "Model: Model"; keep one.
        QString label = name ? QString(name) : QString("Camera");
        const int colon = label.indexOf(": ");
        if (colon > 0 && label.left(colon) == label.mid(colon + 2))
          label = label.left(colon);
        QVariantMap m;
        m["display"] = QString("%1 (%2)").arg(label, path);
        m["source"] = QString("v4l2:") + path;
        cameras << m;
        g_free(name);
      }
      if (props) gst_structure_free(props);
    }
    g_list_free_full(devs, gst_object_unref);
    gst_device_monitor_stop(mon);
  }
  gst_object_unref(mon);
}

namespace {

// Timestamped connection log on stderr (run the client from a terminal to see
// why it disconnected).
void clog(const std::string& msg) {
  using namespace std::chrono;
  const auto now = system_clock::now();
  const std::time_t t = system_clock::to_time_t(now);
  const int ms = static_cast<int>(
      duration_cast<milliseconds>(now.time_since_epoch()).count() % 1000);
  std::tm tm{};
#ifdef _WIN32
  localtime_s(&tm, &t);
#else
  localtime_r(&t, &tm);
#endif
  char ts[32];
  std::strftime(ts, sizeof(ts), "%Y-%m-%d %H:%M:%S", &tm);
  std::fprintf(stderr, "[%s.%03d] %s\n", ts, ms, msg.c_str());
}

long long secs_since(std::chrono::steady_clock::time_point t) {
  return std::chrono::duration_cast<std::chrono::seconds>(
             std::chrono::steady_clock::now() - t)
      .count();
}

}  // namespace

void ClientController::run() {
  clog("connecting to " + cfg_.server_vpn_ip + ":" +
       std::to_string(cfg_.control_port) + " as '" + name_ + "'");
  int backoff_ms = kReconnectInitialMs;
  while (running_.load()) {
    // --- Connect (retry on failure with backoff) ---
    bool connect_ok = false;
    try {
      client_->connect();
      connect_ok = true;
    } catch (const std::exception& e) {
      clog(std::string("connect failed: ") + e.what());
      emit connectionFailed(QString::fromStdString(e.what()));
    }
    if (!connect_ok) {
      if (!wait_backoff(backoff_ms)) break;
      backoff_ms = std::min(backoff_ms * 2, kReconnectMaxMs);
      continue;
    }
    if (!running_.load()) break;  // disconnect() during connect
    backoff_ms = kReconnectInitialMs;  // a successful connect resets the timer

    clog("connected (TLS established)");
    last_muted_.store(-1);  // new session: the server starts unmuted
    if (camera_on_.load()) {  // new session: the server starts camera-off
      Message cam;
      cam.type = MessageType::MediaState;
      cam.payload = {{"camera", true}};
      client_->send(cam);
    }
    emit connected();
    const auto connected_at = std::chrono::steady_clock::now();
    auto last_rx = connected_at;

    Message hello;
    hello.type = MessageType::Hello;
    hello.payload = {{"name", name_}};
    client_->send(hello);

    // Media: real microphone capture + speaker playback.
    client_->start_real_audio();

    refreshRooms();
    restore_session();  // rejoin the previous room / re-request the lease

    // Keepalive: a ping every kClientPingIntervalMs, whatever arrives: the
    // server closes a connection that sent nothing for client_timeout (three
    // missed pings), and our socket has a 10 s read timeout. Pings go from this
    // same thread (no concurrent SSL use).
    std::string reason;
    auto next_ping = std::chrono::steady_clock::now() +
                     std::chrono::milliseconds(kClientPingIntervalMs);
    while (running_.load()) {
      const auto now = std::chrono::steady_clock::now();
      if (now >= next_ping) {
        Message ping;
        ping.type = MessageType::Ping;
        if (!client_->send(ping)) {
          reason = client_->last_error();
          break;
        }
        next_ping = now + std::chrono::milliseconds(kClientPingIntervalMs);
        continue;
      }
      const int wait_ms = static_cast<int>(
          std::chrono::duration_cast<std::chrono::milliseconds>(next_ping - now)
              .count()) + 1;
      if (!client_->wait_readable(wait_ms)) continue;  // time to ping
      Message m;
      try {
        if (!client_->receive(m)) {
          reason = client_->last_error();
          break;
        }
      } catch (const std::exception& e) {
        reason = std::string("bad message from server: ") + e.what();
        break;
      }
      last_rx = std::chrono::steady_clock::now();
      handle(m);
    }
    if (!running_.load()) reason = "closed by this client";
    clog("disconnected: " + reason + "; connected " +
         std::to_string(secs_since(connected_at)) + " s, last message from "
         "server " + std::to_string(secs_since(last_rx)) + " s ago");
    chat_.stop();  // restarted by the next welcome
    const bool was_sharing = sharing_.exchange(false);
    if (was_sharing) {
      client_->set_screen_source("");
      emit screenShareState(false);
    }
    share_pending_.store(false);

    if (!running_.load()) {  // user stopped: do not reconnect
      emit disconnected(QString::fromStdString(reason));
      break;
    }
    // The connection dropped on its own: re-request the presenter lease after
    // the reconnect (the server released it when we vanished).
    reshare_.store(was_sharing);
    emit reconnecting();
    if (!wait_backoff(backoff_ms)) {
      emit disconnected("closed by this client");
      break;
    }
    backoff_ms = std::min(backoff_ms * 2, kReconnectMaxMs);
  }
  running_.store(false);
}

void ClientController::restore_session() {
  // Room membership is per connection: a reconnect starts outside any room.
  std::string room;
  {
    std::lock_guard<std::mutex> lk(room_mutex_);
    room = last_room_;
  }
  if (!room.empty()) {
    clog("rejoining room '" + room + "'");
    Message m;
    m.type = MessageType::RoomJoin;
    m.payload = {{"room", room}};
    client_->send(m);
    chat_.join_room(room);
  }
  if (reshare_.exchange(false)) {
    clog("re-requesting the presenter lease");
    share_pending_.store(true);
    Message m;
    m.type = MessageType::ScreenRequest;
    client_->send(m);
  }
}

bool ClientController::wait_backoff(int ms) {
  for (int waited = 0; waited < ms && running_.load(); waited += 100)
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
  return running_.load();
}

void ClientController::handle(const Message& msg) {
  switch (msg.type) {
    case MessageType::Welcome:
      if (msg.payload.contains("name") && msg.payload["name"].is_string()) {
        emit statusChanged(QString("Connected as %1")
                               .arg(QString::fromStdString(msg.payload["name"].get<std::string>())));
      }
      startChat(msg);
      break;
    case MessageType::RoomList: {
      QStringList rooms;
      if (msg.payload.contains("rooms") && msg.payload["rooms"].is_array()) {
        for (const auto& r : msg.payload["rooms"]) {
          if (r.contains("name") && r["name"].is_string()) {
            rooms << QString::fromStdString(r["name"].get<std::string>());
          }
        }
      }
      emit roomsReceived(rooms);
      break;
    }
    case MessageType::ParticipantSnapshot: {
      QString room;
      if (msg.payload.contains("room") && msg.payload["room"].is_string()) {
        room = QString::fromStdString(msg.payload["room"].get<std::string>());
      }
      QVariantList list;
      if (msg.payload.contains("participants") && msg.payload["participants"].is_array()) {
        for (const auto& p : msg.payload["participants"]) {
          QVariantMap pm;
          if (p.contains("id") && p["id"].is_string())
            pm["id"] = QString::fromStdString(p["id"].get<std::string>());
          if (p.contains("name") && p["name"].is_string())
            pm["name"] = QString::fromStdString(p["name"].get<std::string>());
          pm["muted"] = (p.contains("muted") && p["muted"].is_boolean()) ? p["muted"].get<bool>() : false;
          list << pm;
        }
      }
      emit participantSnapshot(room, list);
      {
        QString presenter;
        if (msg.payload.contains("presenter") &&
            msg.payload["presenter"].is_object())
          presenter = QString::fromStdString(
              msg.payload["presenter"].value("name", std::string("someone")));
        emit presenterChanged(presenter);
      }
      break;
    }
    case MessageType::ParticipantUpdate: {
      QString room;
      if (msg.payload.contains("room") && msg.payload["room"].is_string()) {
        room = QString::fromStdString(msg.payload["room"].get<std::string>());
      }
      QString event;
      if (msg.payload.contains("event") && msg.payload["event"].is_string()) {
        event = QString::fromStdString(msg.payload["event"].get<std::string>());
      }
      QVariantMap pm;
      if (msg.payload.contains("participant") && msg.payload["participant"].is_object()) {
        const auto& p = msg.payload["participant"];
        if (p.contains("id") && p["id"].is_string())
          pm["id"] = QString::fromStdString(p["id"].get<std::string>());
        if (p.contains("name") && p["name"].is_string())
          pm["name"] = QString::fromStdString(p["name"].get<std::string>());
        pm["muted"] = (p.contains("muted") && p["muted"].is_boolean()) ? p["muted"].get<bool>() : false;
        pm["speaking"] = (p.contains("speaking") && p["speaking"].is_boolean()) ? p["speaking"].get<bool>() : false;
      }
      // The speaking flag rides at the top level of the payload.
      if (msg.payload.contains("speaking") && msg.payload["speaking"].is_boolean()) {
        pm["speaking"] = msg.payload["speaking"].get<bool>();
      }
      if ((event == "presenter" || event == "presenter_leave") &&
          msg.payload.contains("presenter") &&
          msg.payload["presenter"].is_object()) {
        emit presenterChanged(
            event == "presenter"
                ? QString::fromStdString(msg.payload["presenter"].value(
                      "name", std::string("someone")))
                : QString());
      }
      emit participantUpdate(room, event, pm);
      break;
    }
    case MessageType::ScreenGrant:
      if (share_pending_.exchange(false)) {
        // CONF_SCREEN_SOURCE=test: a test pattern instead of the real screen
        // (tests / demos without exposing the desktop).
        const char* src = std::getenv("CONF_SCREEN_SOURCE");
        const std::string source = src && *src ? src : "screen";
        clog("screen sharing: granted, capturing '" + source + "'");
        client_->set_screen_source(source);
        sharing_.store(true);
        emit screenShareState(true);
      }
      break;
    case MessageType::MediaOffer:
    case MessageType::MediaAnswer:
    case MessageType::MediaIce:
      client_->route_media(msg);
      break;
    case MessageType::Error:
      clog("server error: " + msg.payload.dump());
      if (share_pending_.exchange(false)) {
        const std::string r = msg.payload.value("reason", std::string());
        emit screenShareError(QString::fromStdString(
            r == "presenter exists" ? "someone else is sharing"
            : r == "not in room"    ? "join a room first"
                                    : r));
      }
      if (msg.payload.contains("reason") && msg.payload["reason"].is_string()) {
        emit errorReceived(QString::fromStdString(msg.payload["reason"].get<std::string>()));
      }
      break;
    default:
      break;
  }
}

MainWindow::MainWindow(ClientController& controller, QWidget* parent)
    : QMainWindow(parent), controller_(controller) {
  auto* central = new QWidget(this);
  auto* vbox = new QVBoxLayout(central);

  status_label_ = new QLabel("Disconnected", central);
  vbox->addWidget(status_label_);

  vbox->addWidget(new QLabel("Your name:", central));
  auto* name_edit = new QLineEdit(controller_.displayName(), central);
  vbox->addWidget(name_edit);

  connect_button_ = new QPushButton("Connect", central);
  vbox->addWidget(connect_button_);

  vbox->addWidget(new QLabel("Rooms:", central));
  room_list_ = new QListWidget(central);
  vbox->addWidget(room_list_);

  auto* row = new QHBoxLayout();
  join_button_ = new QPushButton("Join", central);
  leave_button_ = new QPushButton("Leave", central);
  row->addWidget(join_button_);
  row->addWidget(leave_button_);
  vbox->addLayout(row);

  vbox->addWidget(new QLabel("Participants:", central));
  participant_list_ = new QListWidget(central);
  vbox->addWidget(participant_list_);

  mute_check_ = new QCheckBox("Mute microphone", central);
  vbox->addWidget(mute_check_);
  ptt_mode_check_ =
      new QCheckBox("Push-to-talk mode (mic only while holding Space)", central);
  vbox->addWidget(ptt_mode_check_);

  // Level sliders, 0-200 %: microphone (sent, after echo cancellation) and
  // speaker (playback).
  auto add_level = [&](const QString& title, int initial, QLabel*& label,
                       QSlider*& out, void (ClientController::*apply)(int)) {
    auto* row = new QHBoxLayout();
    label = new QLabel(central);
    label->setMinimumWidth(130);
    auto* slider = new QSlider(Qt::Horizontal, central);
    slider->setRange(0, 200);
    slider->setSingleStep(5);
    slider->setPageStep(10);
    slider->setValue(initial);
    out = slider;
    QLabel* l = label;
    auto show = [l, title](int v) { l->setText(QString("%1: %2%").arg(title).arg(v)); };
    show(slider->value());
    connect(slider, &QSlider::valueChanged, this, show);
    connect(slider, &QSlider::valueChanged, &controller_, apply);
    row->addWidget(label);
    row->addWidget(slider, 1);
    vbox->addLayout(row);
  };
  add_level("Mic level", controller_.micVolume(), mic_level_label_,
            mic_slider_, &ClientController::setMicVolume);
  add_level("Speaker level", controller_.speakerVolume(), speaker_level_label_,
            speaker_slider_, &ClientController::setSpeakerVolume);
  {
    auto* hint = new QLabel(
        "Tip: join an echo room (e.g. echo-test) to hear yourself ~2 s later "
        "as others hear you; adjust, then Save.",
        central);
    hint->setWordWrap(true);
    vbox->addWidget(hint);
    auto* save = new QPushButton("Save levels and devices", central);
    connect(save, &QPushButton::clicked, this, &MainWindow::saveLevels);
    vbox->addWidget(save);
  }

  vbox->addWidget(new QLabel("Microphone:", central));
  source_combo_ = new QComboBox(central);
  vbox->addWidget(source_combo_);

  vbox->addWidget(new QLabel("Speaker:", central));
  sink_combo_ = new QComboBox(central);
  vbox->addWidget(sink_combo_);

  talk_button_ = new QPushButton("Push to Talk (hold, or hold Space)", central);
  // Space is handled by eventFilter (a button shortcut fires repeated
  // press/release pairs while the key auto-repeats, toggling mute rapidly).
  qApp->installEventFilter(this);
  vbox->addWidget(talk_button_);

  auto_join_ = controller_.autoJoin();
  if (controller_.autoConnect())
    QMetaObject::invokeMethod(this, "onConnect", Qt::QueuedConnection);

  // Conference controls on the left, video in the middle, chat on the right.
  auto* split = new QSplitter(Qt::Horizontal, this);
  split->addWidget(central);
  split->addWidget(buildVideoPanel(split));
  split->addWidget(buildChatPanel(split));
  split->setStretchFactor(0, 0);
  split->setStretchFactor(1, 3);
  split->setStretchFactor(2, 1);
  split->setSizes({330, 760, 310});  // most of the width for the video
  setCentralWidget(split);
  setWindowTitle("Conference");

  connect(connect_button_, &QPushButton::clicked, this, &MainWindow::onConnect);
  connect(name_edit, &QLineEdit::textChanged, &controller_, &ClientController::setName);
  connect(name_edit, &QLineEdit::editingFinished, &controller_,
          &ClientController::applyChatNick);
  connect(join_button_, &QPushButton::clicked, this, &MainWindow::onJoin);
  connect(leave_button_, &QPushButton::clicked, this, &MainWindow::onLeave);
  connect(mute_check_, &QCheckBox::toggled, this, &MainWindow::onMute);
  connect(ptt_mode_check_, &QCheckBox::toggled, this, [this] { updateMute(); });
  // A new connection starts unmuted on the server: send the current state.
  connect(&controller_, &ClientController::connected, this, [this] {
    updateMute();
    connect_button_->setText("Disconnect");
  });
  connect(talk_button_, &QPushButton::pressed, this, &MainWindow::onTalkPressed);
  connect(talk_button_, &QPushButton::released, this, &MainWindow::onTalkReleased);

  // Device selection.
  connect(&controller_, &ClientController::devicesEnumerated, this,
          [this](const QVariantList& sources, const QVariantList& sinks) {
            // Select the configured device (client.conf), not "Default".
            auto fill = [](QComboBox* box, const QVariantList& devices,
                           const QString& configured) {
              QSignalBlocker block(box);
              box->clear();
              box->addItem("Default", QString());
              for (const auto& d : devices) {
                const QVariantMap m = d.toMap();
                box->addItem(m.value("display").toString(),
                             m.value("name").toString());
              }
              if (!configured.isEmpty()) {
                int i = box->findData(configured);
                if (i < 0) {
                  box->addItem(configured + " (not found)", configured);
                  i = box->count() - 1;
                }
                box->setCurrentIndex(i);
              }
            };
            fill(source_combo_, sources, controller_.audioSource());
            fill(sink_combo_, sinks, controller_.audioSink());
          });
  auto deviceChanged = [this]() {
    controller_.setAudioDevice(source_combo_->currentData().toString(),
                               sink_combo_->currentData().toString());
  };
  connect(source_combo_, QOverload<int>::of(&QComboBox::currentIndexChanged),
          this, [deviceChanged](int) { deviceChanged(); });
  connect(sink_combo_, QOverload<int>::of(&QComboBox::currentIndexChanged),
          this, [deviceChanged](int) { deviceChanged(); });

  connect(&controller_, &ClientController::statusChanged, this,
          [this](const QString& s) { status_label_->setText(s); });
  connect(&controller_, &ClientController::connectionFailed, this,
          [this](const QString& r) {
            status_label_->setText("Connect failed: " + r +
                                   " (retrying…)");
            connect_button_->setText("Disconnect");
          });
  connect(&controller_, &ClientController::reconnecting, this,
          [this] {
            status_label_->setText("Reconnecting…");
            video_->clear();
            presenter_label_->setText("Nobody is sharing");
          });
  connect(&controller_, &ClientController::disconnected, this,
          [this](const QString& reason) {
            status_label_->setText("Disconnected: " + reason);
            connect_button_->setText("Connect");
            video_->clear();
            presenter_label_->setText("Nobody is sharing");
          });
  connect(&controller_, &ClientController::roomsReceived, this,
          [this](const QStringList& rooms) {
            room_list_->clear();
            room_list_->addItems(rooms);
            if (!auto_join_.isEmpty()) {
              const auto found = room_list_->findItems(auto_join_, Qt::MatchExactly);
              if (!found.isEmpty()) {
                room_list_->setCurrentItem(found.first());
                onJoin();
              } else {
                status_label_->setText("No room named " + auto_join_);
              }
              auto_join_.clear();
            }
          });
  connect(&controller_, &ClientController::participantSnapshot, this,
          [this](const QString&, const QVariantList& list) { rebuildParticipants(list); });
  connect(&controller_, &ClientController::participantUpdate, this,
          [this](const QString&, const QString& event, const QVariantMap& p) {
            if (event == "join") {
              participants_.append(p);
            } else if (event == "leave") {
              const QString id = p.value("id").toString();
              for (int i = 0; i < participants_.size(); ++i) {
                if (participants_[i].toMap().value("id").toString() == id) {
                  participants_.removeAt(i);
                  break;
                }
              }
            } else if (event == "mute") {
              const QString id = p.value("id").toString();
              const bool muted = p.value("muted").toBool();
              for (int i = 0; i < participants_.size(); ++i) {
                QVariantMap m = participants_[i].toMap();
                if (m.value("id").toString() == id) {
                  m["muted"] = muted;
                  participants_[i] = m;
                  break;
                }
              }
            } else if (event == "speaking") {
              const QString id = p.value("id").toString();
              const bool speaking = p.value("speaking").toBool();
              for (int i = 0; i < participants_.size(); ++i) {
                QVariantMap m = participants_[i].toMap();
                if (m.value("id").toString() == id) {
                  m["speaking"] = speaking;
                  participants_[i] = m;
                  break;
                }
              }
            }
            rebuildParticipants(participants_);
          });
  connect(&controller_, &ClientController::errorReceived, this,
          [this](const QString& r) { status_label_->setText("Error: " + r); });
}

MainWindow::~MainWindow() = default;

void MainWindow::onConnect() {
  if (controller_.running()) {
    controller_.disconnect();
  } else {
    controller_.start();
    connect_button_->setText("Disconnect");
  }
}

void MainWindow::onJoin() {
  if (auto* item = room_list_->currentItem()) {
    current_room_ = item->text();
    controller_.joinRoom(current_room_);
  }
}

void MainWindow::onLeave() {
  controller_.leaveRoom();
  video_->clear();
  presenter_label_->setText("Nobody is sharing");
  current_room_.clear();
  participants_.clear();
  participant_list_->clear();
}

void MainWindow::onMute(bool) { updateMute(); }

QString MainWindow::selectedCamera() {
  const QString d = camera_combo_->currentData().toString();
  return d == "rtp" ? QString() : d;
}

void MainWindow::saveLevels() {
  const QString path = controller_.configFile();
  if (path.isEmpty()) return;
  std::string err;
  const bool ok = conf::save_client_settings(
      path.toStdString(),
      {{"mic_volume", std::to_string(mic_slider_->value())},
       {"speaker_volume", std::to_string(speaker_slider_->value())},
       {"audio_source", source_combo_->currentData().toString().toStdString()},
       {"audio_sink", sink_combo_->currentData().toString().toStdString()},
       {"camera", selectedCamera().toStdString()}},
      err);
  if (ok)
    status_label_->setText("Saved to " + path);
  else
    QMessageBox::warning(this, "Save levels", QString::fromStdString(err));
}

void MainWindow::updateMute() {
  const bool muted =
      (mute_check_->isChecked() || ptt_mode_check_->isChecked()) && !talking_;
  controller_.setMuted(muted);
}

// Push-to-talk (button or Space) unmutes while held.
void MainWindow::onTalkPressed() {
  talking_ = true;
  updateMute();
}

void MainWindow::onTalkReleased() {
  talking_ = false;
  updateMute();
}

bool MainWindow::eventFilter(QObject* obj, QEvent* event) {
  if (event->type() == QEvent::KeyPress || event->type() == QEvent::KeyRelease) {
    auto* key = static_cast<QKeyEvent*>(event);
    if (key->key() == Qt::Key_Space && isActiveWindow() &&
        !qobject_cast<QLineEdit*>(QApplication::focusWidget())) {
      if (!key->isAutoRepeat()) {
        const bool press = event->type() == QEvent::KeyPress;
        if (press && !talking_) {
          onTalkPressed();
        } else if (!press && talking_) {
          onTalkReleased();
        }
      }
      return true;  // don't let Space also "click" the focused button
    }
  }
  return QMainWindow::eventFilter(obj, event);
}

// --- video panel --------------------------------------------------------------

QWidget* MainWindow::buildVideoPanel(QWidget* parent) {
  auto* panel = new QWidget(parent);
  auto* v = new QVBoxLayout(panel);
  auto* row = new QHBoxLayout();
  presenter_label_ = new QLabel("Nobody is sharing", panel);
  share_button_ = new QPushButton("Share screen", panel);
  share_button_->setToolTip(
      "Show your screen to the room (one person at a time)");
  camera_combo_ = new QComboBox(panel);
  camera_combo_->setSizeAdjustPolicy(QComboBox::AdjustToContents);
  camera_combo_->setToolTip("Camera: a device, a test pattern, or an RTP "
                            "stream received on a UDP port");
  camera_button_ = new QPushButton("Start camera", panel);
  row->addWidget(presenter_label_, 1);
  row->addWidget(camera_combo_);
  row->addWidget(camera_button_);
  row->addWidget(share_button_);
  v->addLayout(row);

  // Camera list: Off / devices / Test pattern / RTP stream...
  auto fill_cameras = [this](const QVariantList& cams) {
    QSignalBlocker block(camera_combo_);
    camera_combo_->clear();
    camera_combo_->addItem("Camera: none", QString());
    for (const auto& c : cams) {
      const QVariantMap m = c.toMap();
      camera_combo_->addItem(m.value("display").toString(),
                             m.value("source").toString());
    }
    camera_combo_->addItem("Test pattern", QString("test:ball"));
    camera_combo_->addItem("RTP stream...", QString("rtp"));
    const QString want = controller_.cameraSource();
    if (!want.isEmpty()) {
      int i = camera_combo_->findData(want);
      if (i < 0) {
        camera_combo_->insertItem(camera_combo_->count() - 1,
                                  want.startsWith("rtp:")
                                      ? "RTP " + want.mid(4)
                                      : want + " (not found)",
                                  want);
        i = camera_combo_->findData(want);
      }
      camera_combo_->setCurrentIndex(i);
    } else if (cams.size() > 0) {
      camera_combo_->setCurrentIndex(1);  // the first camera
    }
  };
  fill_cameras({});
  connect(&controller_, &ClientController::camerasEnumerated, this, fill_cameras);
  connect(camera_combo_, QOverload<int>::of(&QComboBox::activated), this,
          [this](int) {
            if (camera_combo_->currentData().toString() == "rtp") {
              bool ok = false;
              const QString spec = QInputDialog::getText(
                  this, "RTP stream",
                  "UDP port and codec (h264, vp8 or jpeg), e.g. 5004:h264:",
                  QLineEdit::Normal, "5004:h264", &ok);
              const QString src = "rtp:" + spec.trimmed();
              if (!ok || !conf::media::WebRtcPeer::is_valid_video_source(
                             src.toStdString())) {
                if (ok)
                  QMessageBox::warning(this, "RTP stream",
                                       "Expected PORT or PORT:CODEC, e.g. "
                                       "5004:h264");
                camera_combo_->setCurrentIndex(0);
                return;
              }
              camera_combo_->insertItem(camera_combo_->count() - 1,
                                        "RTP " + spec.trimmed(), src);
              camera_combo_->setCurrentIndex(camera_combo_->findData(src));
            }
            // Switch live while the camera is on.
            if (camera_on_) {
              const QString src = selectedCamera();
              if (src.isEmpty())
                controller_.stopCamera();
              else
                controller_.startCamera(src);
            }
          });
  connect(camera_button_, &QPushButton::clicked, this, [this] {
    if (camera_on_) {
      controller_.stopCamera();
    } else {
      const QString src = selectedCamera();
      if (src.isEmpty()) {
        presenter_label_->setText("Choose a camera first");
        return;
      }
      controller_.startCamera(src);
    }
  });
  connect(&controller_, &ClientController::cameraState, this, [this](bool on) {
    camera_on_ = on;
    camera_button_->setText(on ? "Stop camera" : "Start camera");
  });
  video_ = new VideoWidget(panel);
  v->addWidget(video_, 1);

  connect(share_button_, &QPushButton::clicked, this, [this] {
    if (sharing_) {
      controller_.stopScreenShare();
    } else {
      share_button_->setEnabled(false);  // until granted / refused
      controller_.startScreenShare();
    }
  });
  // CONF_GUI_AUTOCAMERA=SOURCE (testing): start that camera once in a room.
  if (const char* cam = std::getenv("CONF_GUI_AUTOCAMERA")) {
    const QString src = QString::fromLocal8Bit(cam);
    connect(&controller_, &ClientController::participantSnapshot, this,
            [this, src](const QString&, const QVariantList&) {
              QTimer::singleShot(1000, this, [this, src] {
                if (!camera_on_) controller_.startCamera(src);
              });
            });
  }
  // CONF_GUI_AUTOSHARE=1 (testing): start sharing once in a room.
  if (std::getenv("CONF_GUI_AUTOSHARE")) {
    connect(&controller_, &ClientController::participantSnapshot, this,
            [this](const QString&, const QVariantList&) {
              if (!sharing_)
                QTimer::singleShot(1500, this, [this] {
                  if (!sharing_) controller_.startScreenShare();
                });
            });
  }
  connect(&controller_, &ClientController::roomViewFrame, this,
          [this](const QImage& f) { video_->setFrame(f); });
  connect(&controller_, &ClientController::screenShareState, this,
          [this](bool on) {
            sharing_ = on;
            share_button_->setEnabled(true);
            share_button_->setText(on ? "Stop sharing" : "Share screen");
            if (on) presenter_label_->setText("You are sharing your screen");
          });
  connect(&controller_, &ClientController::presenterChanged, this,
          [this](const QString& name) {
            if (sharing_) return;  // our own label stays
            presenter_label_->setText(name.isEmpty()
                                          ? "Nobody is sharing"
                                          : name + " is sharing the screen");
          });
  connect(&controller_, &ClientController::screenShareError, this,
          [this](const QString& e) {
            share_button_->setEnabled(true);
            presenter_label_->setText("Cannot share: " + e);
          });
  return panel;
}

// --- chat panel ---------------------------------------------------------------

QWidget* MainWindow::buildChatPanel(QWidget* parent) {
  auto* panel = new QWidget(parent);
  auto* v = new QVBoxLayout(panel);
  chat_status_ = new QLabel("Chat: not connected", panel);
  v->addWidget(chat_status_);

  auto* row = new QHBoxLayout();
  chat_tabs_ = new QTabWidget(panel);
  room_view_ = new QTextBrowser(chat_tabs_);
  room_view_->setOpenExternalLinks(false);
  chat_tabs_->addTab(room_view_, "Room");
  row->addWidget(chat_tabs_, 1);

  auto* people = new QVBoxLayout();
  people->addWidget(new QLabel("In chat (double-click\nfor private):", panel));
  chat_people_ = new QListWidget(panel);
  chat_people_->setMaximumWidth(170);
  people->addWidget(chat_people_);
  row->addLayout(people);
  v->addLayout(row, 1);

  auto* input_row = new QHBoxLayout();
  chat_input_ = new QLineEdit(panel);
  chat_input_->setPlaceholderText("Write a message, Enter to send");
  chat_input_->setEnabled(false);
  auto* send = new QPushButton("Send", panel);
  input_row->addWidget(chat_input_, 1);
  input_row->addWidget(send);
  v->addLayout(input_row);

  connect(chat_input_, &QLineEdit::returnPressed, this, &MainWindow::sendChatInput);
  connect(send, &QPushButton::clicked, this, &MainWindow::sendChatInput);
  connect(chat_people_, &QListWidget::itemDoubleClicked, this,
          [this](QListWidgetItem* item) {
            const QString nick = item->text();
            if (nick != chat_nick_) privateView(nick, true);
          });
  connect(chat_tabs_, &QTabWidget::currentChanged, this, [this](int i) {
    // Clear the unread marker of the tab being looked at.
    QString t = chat_tabs_->tabText(i);
    if (t.startsWith("* ")) chat_tabs_->setTabText(i, t.mid(2));
    chat_input_->setFocus();
  });
  chat_tabs_->setTabsClosable(true);
  connect(chat_tabs_, &QTabWidget::tabCloseRequested, this, [this](int i) {
    QWidget* w = chat_tabs_->widget(i);
    if (w == room_view_) return;  // the room tab stays
    for (auto it = private_views_.begin(); it != private_views_.end(); ++it) {
      if (it.value() == w) {
        private_views_.erase(it);
        break;
      }
    }
    chat_tabs_->removeTab(i);
    w->deleteLater();
  });
  // The room tab has no close button.
  chat_tabs_->tabBar()->setTabButton(0, QTabBar::RightSide, nullptr);

  // Controller events.
  connect(&controller_, &ClientController::chatAvailable, this, [this](bool ok) {
    chat_status_->setText(ok ? "Chat: connecting..."
                             : "Chat: not available on this server");
  });
  connect(&controller_, &ClientController::chatState, this,
          [this](bool connected, const QString& detail) {
            chat_status_->setText(connected ? "Chat: connected (join a room)"
                                            : "Chat: disconnected (" + detail + ")");
            if (!connected) {
              chat_input_->setEnabled(false);
              chat_people_->clear();
            }
          });
  connect(&controller_, &ClientController::chatJoined, this,
          [this](const QString& room, const QString& nick) {
            chat_nick_ = nick;
            chat_status_->setText("Chat: #" + room + " as " + nick);
            chat_tabs_->setTabText(chat_tabs_->indexOf(room_view_), "#" + room);
            room_view_->clear();  // history follows
            chat_input_->setEnabled(true);
          });
  connect(&controller_, &ClientController::chatLeft, this,
          [this](const QString&) {
            chat_status_->setText("Chat: connected (join a room)");
            chat_tabs_->setTabText(chat_tabs_->indexOf(room_view_), "Room");
            chat_people_->clear();
            chat_input_->setEnabled(false);
          });
  connect(&controller_, &ClientController::chatOccupants, this,
          [this](const QString&, const QStringList& nicks) {
            chat_people_->clear();
            chat_people_->addItems(nicks);
          });
  connect(&controller_, &ClientController::chatMessage, this,
          [this](const QVariantMap& m) {
            QTextBrowser* view = room_view_;
            if (m.value("private").toBool()) {
              const QString peer = m.value("outgoing").toBool()
                                       ? m.value("to").toString()
                                       : m.value("from").toString();
              view = privateView(peer, false);
            }
            appendChat(view, m);
            markUnread(view);
          });
  connect(&controller_, &ClientController::chatError, this,
          [this](const QString& e) {
            room_view_->append("<i style='color:#b00'>" + e.toHtmlEscaped() +
                               "</i>");
          });
  return panel;
}

QTextBrowser* MainWindow::privateView(const QString& nick, bool focus) {
  QTextBrowser* view = private_views_.value(nick, nullptr);
  if (!view) {
    view = new QTextBrowser(chat_tabs_);
    private_views_.insert(nick, view);
    chat_tabs_->addTab(view, "@" + nick);
  }
  if (focus) chat_tabs_->setCurrentWidget(view);
  return view;
}

void MainWindow::appendChat(QTextBrowser* view, const QVariantMap& m) {
  QDateTime when = QDateTime::currentDateTime();
  const QString stamp = m.value("stamp").toString();
  if (!stamp.isEmpty()) {
    QDateTime t = QDateTime::fromString(stamp, Qt::ISODate);
    if (t.isValid()) when = t.toLocalTime();
  }
  const bool history = m.value("history").toBool();
  const bool mine = m.value("self").toBool() || m.value("outgoing").toBool();
  QString who = m.value("from").toString().toHtmlEscaped();
  if (mine) who = "<b>" + who + "</b>";
  QString body = m.value("body").toString().toHtmlEscaped();
  body.replace("\n", "<br>");
  const QString color = history ? "#888" : (mine ? "#225" : "#000");
  view->append(QString("<span style='color:%1'>[%2] %3: %4</span>")
                   .arg(color, when.toString("HH:mm"), who, body));
}

void MainWindow::markUnread(QWidget* tab) {
  const int i = chat_tabs_->indexOf(tab);
  if (i < 0 || i == chat_tabs_->currentIndex()) return;
  const QString t = chat_tabs_->tabText(i);
  if (!t.startsWith("* ")) chat_tabs_->setTabText(i, "* " + t);
}

void MainWindow::sendChatInput() {
  const QString text = chat_input_->text().trimmed();
  if (text.isEmpty()) return;
  QWidget* cur = chat_tabs_->currentWidget();
  if (cur == room_view_) {
    controller_.sendChat(text);
  } else {
    for (auto it = private_views_.begin(); it != private_views_.end(); ++it) {
      if (it.value() == cur) {
        controller_.sendPrivate(it.key(), text);
        break;
      }
    }
  }
  chat_input_->clear();
}

void MainWindow::rebuildParticipants(const QVariantList& participants) {
  participants_ = participants;
  participant_list_->clear();
  for (const auto& p : participants) {
    const QVariantMap m = p.toMap();
    QString label = m.value("name").toString();
    if (m.value("speaking").toBool()) {
      label = "🔊 " + label;  // speaking indicator
    }
    if (m.value("muted").toBool()) label += "  (muted)";
    participant_list_->addItem(label);
  }
}

}  // namespace conf_gui
