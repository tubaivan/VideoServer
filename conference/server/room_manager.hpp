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

// Authoritative in-memory room/participant registry (server-side). Thread-safe.
// The server registers each control connection as a participant and delegates
// room join/leave here; participant snapshots and updates are broadcast over
// the registered send functions.

#include "message.hpp"
#include "sqlite.hpp"

#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <vector>

namespace conf {

struct ParticipantInfo {
  std::string id;
  std::string name;
  bool muted = false;
};

struct RoomInfo {
  std::string name;
  int capacity = 0;
  int participant_count = 0;
};

class RoomManager {
 public:
  // Load rooms (name, enabled, capacity) from the database.
  void load_rooms(SqliteDb& db);

  // Register/unregister a control connection as a participant.
  void register_participant(const std::string& id, std::string name,
                            int client_id,
                            std::function<void(const Message&)> send);
  void unregister_participant(const std::string& id);

  // Update a participant's display name (e.g., after hello).
  void set_name(const std::string& id, std::string name);

  // Set a participant's mute state and broadcast the change to their room.
  void set_muted(const std::string& id, bool muted);

  // Update a participant's audio level (RMS of the latest decoded frame) and,
  // when their speaking state crosses the threshold, broadcast a
  // `participant.update {event:"speaking"}` to their room.
  void update_speaking(const std::string& id, double level);

  std::vector<RoomInfo> list_rooms() const;

  // Join a room. On success returns true (and broadcasts a snapshot to the
  // joiner plus updates to existing members); on failure returns false and sets
  // `error`.
  bool join(const std::string& id, const std::string& room_name,
            std::string& error);

  // Leave the current room (if any), broadcasting a leave update to the rest.
  void leave(const std::string& id);

  // Presenter lease: one presenter per room (screen sharing). Requests the lease
  // for `id` in `room_name`; returns true and sets the presenter if the room has
  // none (or it is already `id`), else returns false with `error`. On success a
  // `participant.update {event:"presenter"}` is broadcast.
  bool request_presenter(const std::string& id, const std::string& room_name,
                         std::string& error);

  // Release the lease held by `id` (no-op if none), broadcasting a
  // `participant.update {event:"presenter_leave"}`.
  void release_presenter(const std::string& id);

  // The participant id currently presenting in `room_name` (empty if none).
  std::string presenter(const std::string& room_name) const;

  // True for an echo (self-test) room: each participant hears only their own
  // audio, delayed.
  bool is_echo_room(const std::string& room_name) const;

 private:
  struct Room {
    std::string name;
    int capacity = 0;
    bool enabled = true;
    bool echo = false;  // rooms.kind = 'echo' 
    std::vector<std::string> participants;  // participant ids, in join order
    std::string presenter;                  // participant id holding the lease
  };
  struct Participant {
    std::string name;
    std::function<void(const Message&)> send;
    std::string room;  // current room name (empty if none)
    int client_id = -1;  // the authorized client (certificate), not the session
    bool muted = false;
    bool speaking = false;
  };

  Room* find_room(const std::string& name);
  void leave_locked(const std::string& id);

  mutable std::mutex mutex_;
  std::map<std::string, Room> rooms_;
  std::map<std::string, Participant> participants_;
};

}  // namespace conf
