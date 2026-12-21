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

#include "chat_client.hpp"
#include "client.hpp"
#include "config.hpp"
#include "message.hpp"

#include <QImage>
#include <QMainWindow>
#include <QWidget>
#include <QMap>
#include <QObject>
#include <QString>
#include <QStringList>
#include <QVariantList>
#include <QVariantMap>

#include <atomic>
#include <memory>
#include <mutex>
#include <thread>

class QLabel;
class QLineEdit;
class QTabWidget;
class QTextBrowser;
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

  // Begin connect + receive on the worker thread. Safe to call once. Once
  // started the controller keeps (re)connecting until disconnect() is called:
  // a dropped or unreachable server is retried with exponential backoff.
  void start();

  // Stop the connection and disable auto-reconnect. Safe from any thread; the
  // worker thread notices, closes the socket and exits (emitting disconnected()).
  void disconnect();

  // True while the controller is connected or trying to (re)connect.
  bool running() const { return running_.load(); }

  // Enumerate audio capture/playback devices (GstDeviceMonitor) and emit
  // devicesEnumerated / camerasEnumerated (asynchronously, on the main thread).
  // Call on the main thread before start().
  void enumerateDevices();

  // Current display name (defaults to the compiled-in CONF_CLIENT_NAME).
  QString displayName() const { return QString::fromStdString(name_); }

  // Initial microphone level in percent (client.conf mic_volume).
  int micVolume() const { return cfg_.mic_volume; }
  int speakerVolume() const { return cfg_.speaker_volume; }
  // Configured devices (client.conf audio_source / audio_sink).
  QString audioSource() const { return QString::fromStdString(cfg_.audio_source); }
  QString audioSink() const { return QString::fromStdString(cfg_.audio_sink); }
  QString cameraSource() const { return QString::fromStdString(cfg_.camera); }
  QString configFile() const { return QString::fromStdString(cfg_.config_file); }
  bool autoConnect() const { return cfg_.auto_connect; }
  QString autoJoin() const { return QString::fromStdString(cfg_.auto_join); }

 public slots:
  void joinRoom(const QString& room);
  void leaveRoom();
  void setMuted(bool muted);
  void refreshRooms();
  void setAudioDevice(const QString& source, const QString& sink);
  void setName(const QString& name);
  void setMicVolume(int percent);
  // Chat (XMPP): room message / private message to a chat nick in the room.
  void sendChat(const QString& text);
  void sendPrivate(const QString& nick, const QString& text);
  // Apply the current name as the chat nick (call when editing is finished).
  void applyChatNick();
  // Screen sharing: ask for the presenter lease; on screen.grant the screen
  // (X11) is captured and shown to the room. stop releases it.
  void startScreenShare();
  void stopScreenShare();
  // Camera: start with / switch to `source` (v4l2:..., rtp:..., test) and
  // show it in the room; stop turns it off.
  void startCamera(const QString& source);
  void stopCamera();
  void setSpeakerVolume(int percent);

 signals:
  void statusChanged(const QString& status);
  void connected();
  void connectionFailed(const QString& reason);
  // A connection dropped and the controller is about to retry (auto-reconnect).
  void reconnecting();
  void disconnected(const QString& reason);
  void roomsReceived(const QStringList& rooms);
  void participantSnapshot(const QString& room, const QVariantList& participants);
  void participantUpdate(const QString& room, const QString& event,
                         const QVariantMap& participant);
  void errorReceived(const QString& reason);
  void devicesEnumerated(const QVariantList& sources, const QVariantList& sinks);

  // Chat. available=false: the server has no chat configured.
  void chatAvailable(bool available);
  void chatState(bool connected, const QString& detail);
  void chatJoined(const QString& room, const QString& nick);
  void chatLeft(const QString& room);
  void chatOccupants(const QString& room, const QStringList& nicks);
  // Keys: room, from, to, body, stamp, private, outgoing, history, self.
  void chatMessage(const QVariantMap& message);
  void chatError(const QString& error);

  // Video: a decoded room-view frame (GStreamer thread -> queued).
  void roomViewFrame(const QImage& frame);
  // Our own screen sharing started / stopped.
  void screenShareState(bool sharing);
  // Who presents in the room ("" = nobody).
  void presenterChanged(const QString& name);
  void screenShareError(const QString& error);
  // Video capture devices: [{display, source}] (source = "v4l2:/dev/...").
  void camerasEnumerated(const QVariantList& cameras);
  void cameraState(bool on);

 private:
  // Blocking device enumeration (runs on a worker thread).
  static void collect_devices(QVariantList& sources, QVariantList& sinks,
                              QVariantList& cameras);
  void run();  // worker thread: connect, hello, media, then the receive loop
  void handle(const conf::Message& msg);
  void startChat(const conf::Message& welcome);
  // Rejoin the room we were in and re-request the presenter lease after a
  // reconnect (both are per-connection on the server and lost on drop).
  void restore_session();
  // Sleep in small steps, stopping early if disconnect() is called. Returns
  // false when stopped.
  bool wait_backoff(int ms);

  conf::ClientConfig cfg_;
  std::unique_ptr<conf::ConferenceClient> client_;
  std::thread worker_;
  std::atomic<bool> running_{false};
  std::string name_;
  std::atomic<int> last_muted_{-1};  // last sent mute state (-1 = none yet)
  conf::ChatClient chat_;
  std::atomic<bool> sharing_{false};       // we hold the lease, screen on
  std::atomic<bool> share_pending_{false}; // screen.request sent
  std::atomic<bool> reshare_{false};       // re-request the lease after reconnect
  std::atomic<bool> camera_on_{false};
  std::mutex room_mutex_;
  std::string last_room_;  // room to rejoin after a reconnect (room_mutex_)
};

// Shows the latest video frame, scaled to fit with the aspect ratio kept.
class VideoWidget : public QWidget {
 public:
  explicit VideoWidget(QWidget* parent = nullptr);
  void setFrame(const QImage& frame);
  void clear();

 protected:
  void paintEvent(QPaintEvent*) override;

 private:
  QImage frame_;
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

  // Chat panel.
  QWidget* buildChatPanel(QWidget* parent);
  QTextBrowser* privateView(const QString& nick, bool focus);
  void appendChat(QTextBrowser* view, const QVariantMap& m);
  void sendChatInput();
  void markUnread(QWidget* tab);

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

  QLabel* chat_status_ = nullptr;
  QTabWidget* chat_tabs_ = nullptr;
  QTextBrowser* room_view_ = nullptr;
  QListWidget* chat_people_ = nullptr;
  QLineEdit* chat_input_ = nullptr;
  QMap<QString, QTextBrowser*> private_views_;  // by nick
  QString chat_nick_;
  QString auto_join_;  // --join: room to enter when the list arrives

  // Video panel.
  QWidget* buildVideoPanel(QWidget* parent);
  VideoWidget* video_ = nullptr;
  QPushButton* share_button_ = nullptr;
  QLabel* presenter_label_ = nullptr;
  QComboBox* camera_combo_ = nullptr;
  QPushButton* camera_button_ = nullptr;
  bool camera_on_ = false;
  QString selectedCamera();  // source of the combo selection ("" = none)
  bool sharing_ = false;
  bool talking_ = false;
  QVariantList participants_;
};

}  // namespace conf_gui
