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

#include <QApplication>
#include <QKeyEvent>
#include <QCheckBox>
#include <QComboBox>
#include <QHBoxLayout>
#include <QKeySequence>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMessageBox>
#include <QPushButton>
#include <QSignalBlocker>
#include <QSlider>
#include <QVBoxLayout>
#include <QWidget>

#include <chrono>
#include <cstdio>
#include <ctime>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace conf_gui {

using conf::Message;
using conf::MessageType;

namespace {

struct DeviceInfo {
  std::string name;     // PulseAudio device name (for pulsesrc/pulsesink)
  std::string display;  // human-readable name
};

std::string trim_ws(const std::string& s) {
  std::size_t b = s.find_first_not_of(" \t\r\n");
  if (b == std::string::npos) return "";
  std::size_t e = s.find_last_not_of(" \t\r\n");
  return s.substr(b, e - b + 1);
}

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

}  // namespace

ClientController::ClientController(conf::ClientConfig cfg, QObject* parent)
    : QObject(parent),
      cfg_(std::move(cfg)),
      client_(std::make_unique<conf::ConferenceClient>(cfg_)),
      name_(cfg_.client_name) {
  client_->set_mic_volume(cfg_.mic_volume / 100.0);
  client_->set_speaker_volume(cfg_.speaker_volume / 100.0);
}

ClientController::~ClientController() {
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

void ClientController::joinRoom(const QString& room) {
  if (!room.isEmpty()) {
    Message m;
    m.type = MessageType::RoomJoin;
    m.payload = {{"room", room.toStdString()}};
    client_->send(m);
  }
}

void ClientController::leaveRoom() {
  Message m;
  m.type = MessageType::RoomLeave;
  client_->send(m);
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
  QVariantList sources;
  QVariantList sinks;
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
  emit devicesEnumerated(sources, sinks);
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
  localtime_r(&t, &tm);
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
  try {
    client_->connect();
  } catch (const std::exception& e) {
    clog(std::string("connect failed: ") + e.what());
    running_.store(false);  // allow another attempt
    emit connectionFailed(QString::fromStdString(e.what()));
    return;
  }
  clog("connected (TLS established)");
  last_muted_.store(-1);  // new session: the server starts unmuted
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

  // Keepalive: the socket has a 10 s read timeout, so a quiet connection
  // (e.g. before joining a room) would otherwise be dropped. When nothing
  // arrives for 4 s, ping from this same thread (no concurrent SSL_read).
  std::string reason;
  while (running_.load()) {
    if (!client_->wait_readable(4000)) {
      Message ping;
      ping.type = MessageType::Ping;
      if (!client_->send(ping)) {
        reason = client_->last_error();
        break;
      }
      continue;
    }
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
  running_.store(false);  // allow a later reconnect
  emit disconnected(QString::fromStdString(reason));
}

void ClientController::handle(const Message& msg) {
  switch (msg.type) {
    case MessageType::Welcome:
      if (msg.payload.contains("name") && msg.payload["name"].is_string()) {
        emit statusChanged(QString("Connected as %1")
                               .arg(QString::fromStdString(msg.payload["name"].get<std::string>())));
      }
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
      emit participantUpdate(room, event, pm);
      break;
    }
    case MessageType::MediaOffer:
    case MessageType::MediaAnswer:
    case MessageType::MediaIce:
      client_->route_media(msg);
      break;
    case MessageType::Error:
      clog("server error: " + msg.payload.dump());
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

  setCentralWidget(central);
  setWindowTitle("Conference");

  connect(connect_button_, &QPushButton::clicked, this, &MainWindow::onConnect);
  connect(name_edit, &QLineEdit::textChanged, &controller_, &ClientController::setName);
  connect(join_button_, &QPushButton::clicked, this, &MainWindow::onJoin);
  connect(leave_button_, &QPushButton::clicked, this, &MainWindow::onLeave);
  connect(mute_check_, &QCheckBox::toggled, this, &MainWindow::onMute);
  connect(ptt_mode_check_, &QCheckBox::toggled, this, [this] { updateMute(); });
  // A new connection starts unmuted on the server: send the current state.
  connect(&controller_, &ClientController::connected, this,
          [this] { updateMute(); });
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
            status_label_->setText("Connect failed: " + r);
            connect_button_->setEnabled(true);
          });
  connect(&controller_, &ClientController::disconnected, this,
          [this](const QString& reason) {
            status_label_->setText("Disconnected: " + reason);
            connect_button_->setEnabled(true);  // allow reconnect
          });
  connect(&controller_, &ClientController::roomsReceived, this,
          [this](const QStringList& rooms) {
            room_list_->clear();
            room_list_->addItems(rooms);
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
  connect_button_->setEnabled(false);
  controller_.start();
}

void MainWindow::onJoin() {
  if (auto* item = room_list_->currentItem()) {
    current_room_ = item->text();
    controller_.joinRoom(current_room_);
  }
}

void MainWindow::onLeave() {
  controller_.leaveRoom();
  current_room_.clear();
  participants_.clear();
  participant_list_->clear();
}

void MainWindow::onMute(bool) { updateMute(); }

void MainWindow::saveLevels() {
  const QString path = controller_.configFile();
  if (path.isEmpty()) return;
  std::string err;
  const bool ok = conf::save_client_settings(
      path.toStdString(),
      {{"mic_volume", std::to_string(mic_slider_->value())},
       {"speaker_volume", std::to_string(speaker_slider_->value())},
       {"audio_source", source_combo_->currentData().toString().toStdString()},
       {"audio_sink", sink_combo_->currentData().toString().toStdString()}},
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
