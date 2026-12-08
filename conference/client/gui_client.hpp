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

// Qt5 GUI client (M5). A thin bridge between the console ConferenceClient (control
// + WebRTC media) and a QWidgets UI. The controller runs the blocking connect and
// receive loop on a worker thread and forwards control events to the UI thread
// via queued signal/slot connections (the Qt UI runs on the main thread only).

#include "client.hpp"
#include "config.hpp"
#include "message.hpp"

#include <QMainWindow>
#include <QObject>
#include <QString>
#include <QStringList>
#include <QVariantList>
#include <QVariantMap>

#include <atomic>
#include <memory>
#include <thread>

class QLabel;
class QListWidget;
class QPushButton;
class QCheckBox;
class QComboBox;
class QSlider;

namespace conf_gui {

// Owns the ConferenceClient and its worker thread; emits events for the UI.
class ClientController : public QObject {
  Q_OBJECT
 public:
  explicit ClientController(conf::ClientConfig cfg, QObject* parent = nullptr);
  ~ClientController() override;

  // Begin connect + receive on the worker thread. Safe to call once.
  void start();

  // Enumerate audio capture/playback devices (GstDeviceMonitor) and emit
  // devicesEnumerated. Call on the main thread before start().
  void enumerateDevices();

  // Current display name (defaults to the compiled-in CONF_CLIENT_NAME).
  QString displayName() const { return QString::fromStdString(name_); }

  // Initial microphone level in percent (client.conf mic_volume).
  int micVolume() const { return cfg_.mic_volume; }
  int speakerVolume() const { return cfg_.speaker_volume; }
  // Configured devices (client.conf audio_source / audio_sink).
  QString audioSource() const { return QString::fromStdString(cfg_.audio_source); }
  QString audioSink() const { return QString::fromStdString(cfg_.audio_sink); }
  QString configFile() const { return QString::fromStdString(cfg_.config_file); }

 public slots:
  void joinRoom(const QString& room);
  void leaveRoom();
  void setMuted(bool muted);
  void refreshRooms();
  void setAudioDevice(const QString& source, const QString& sink);
  void setName(const QString& name);
  void setMicVolume(int percent);
  void setSpeakerVolume(int percent);

 signals:
  void statusChanged(const QString& status);
  void connected();
  void connectionFailed(const QString& reason);
  void disconnected(const QString& reason);
  void roomsReceived(const QStringList& rooms);
  void participantSnapshot(const QString& room, const QVariantList& participants);
  void participantUpdate(const QString& room, const QString& event,
                         const QVariantMap& participant);
  void errorReceived(const QString& reason);
  void devicesEnumerated(const QVariantList& sources, const QVariantList& sinks);

 private:
  void run();  // worker thread: connect, hello, media, then the receive loop
  void handle(const conf::Message& msg);

  conf::ClientConfig cfg_;
  std::unique_ptr<conf::ConferenceClient> client_;
  std::thread worker_;
  std::atomic<bool> running_{false};
  std::string name_;
  std::atomic<int> last_muted_{-1};  // last sent mute state (-1 = none yet)
};

// The main window: connection status, room selector, participant list, mute.
class MainWindow : public QMainWindow {
  Q_OBJECT
 public:
  explicit MainWindow(ClientController& controller, QWidget* parent = nullptr);
  ~MainWindow() override;

 protected:
  // Push-to-talk on the space bar: press/release only (auto-repeat ignored),
  // and not while typing in a text field.
  bool eventFilter(QObject* obj, QEvent* event) override;

 private slots:
  void onConnect();
  void onJoin();
  void onLeave();
  void onMute(bool muted);
  void onTalkPressed();
  void onTalkReleased();
  // Effective mute = (Mute checked || push-to-talk mode) && not holding PTT.
  void updateMute();
  // Write levels + selected devices to client.conf.
  void saveLevels();

 private:
  void rebuildParticipants(const QVariantList& participants);

  ClientController& controller_;
  QLabel* status_label_ = nullptr;
  QListWidget* room_list_ = nullptr;
  QListWidget* participant_list_ = nullptr;
  QCheckBox* mute_check_ = nullptr;
  QCheckBox* ptt_mode_check_ = nullptr;
  QLabel* mic_level_label_ = nullptr;
  QLabel* speaker_level_label_ = nullptr;
  QSlider* mic_slider_ = nullptr;
  QSlider* speaker_slider_ = nullptr;
  QPushButton* connect_button_ = nullptr;
  QPushButton* join_button_ = nullptr;
  QPushButton* leave_button_ = nullptr;
  QPushButton* talk_button_ = nullptr;
  QComboBox* source_combo_ = nullptr;
  QComboBox* sink_combo_ = nullptr;

  QString current_room_;
  bool talking_ = false;
  QVariantList participants_;
};

}  // namespace conf_gui
