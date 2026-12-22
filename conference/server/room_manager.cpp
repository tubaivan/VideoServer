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

#include "room_manager.hpp"

#include <algorithm>
#include <utility>

namespace conf {

void RoomManager::load_rooms(SqliteDb& db) {
  std::lock_guard<std::mutex> lk(mutex_);
  rooms_.clear();
  Statement st(db, "SELECT name, enabled, capacity, kind FROM rooms;");
  while (st.step()) {
    Room r;
    r.name = st.column_text(0);
    r.enabled = st.column_int(1) != 0;
    r.capacity = st.column_int(2);
    r.echo = st.column_text(3) == "echo";
    rooms_[r.name] = std::move(r);
  }
}

bool RoomManager::is_echo_room(const std::string& room_name) const {
  std::lock_guard<std::mutex> lk(mutex_);
  auto it = rooms_.find(room_name);
  return it != rooms_.end() && it->second.echo;
}

void RoomManager::register_participant(const std::string& id, std::string name,
                                       int client_id,
                                       std::function<void(const Message&)> send) {
  std::lock_guard<std::mutex> lk(mutex_);
  Participant p;
  p.name = std::move(name);
  p.client_id = client_id;
  p.send = std::move(send);
  participants_[id] = std::move(p);
}

void RoomManager::unregister_participant(const std::string& id) {
  std::lock_guard<std::mutex> lk(mutex_);
  leave_locked(id);
  participants_.erase(id);
}

void RoomManager::set_name(const std::string& id, std::string name) {
  std::lock_guard<std::mutex> lk(mutex_);
  auto it = participants_.find(id);
  if (it != participants_.end()) it->second.name = std::move(name);
}

void RoomManager::set_muted(const std::string& id, bool muted) {
  std::lock_guard<std::mutex> lk(mutex_);
  auto it = participants_.find(id);
  if (it == participants_.end()) return;
  Participant& p = it->second;
  if (p.muted == muted) return;

  p.muted = muted;
  if (p.room.empty()) return;

  Room* room = find_room(p.room);
  if (!room) return;
  for (const auto& pid : room->participants) {
    if (pid == id) continue;
    Message u;
    u.type = MessageType::ParticipantUpdate;
    u.payload = {{"room", p.room},
                 {"event", "mute"},
                 {"muted", muted},
                 {"participant",
                  {{"id", id}, {"name", p.name}, {"muted", muted}}}};
    participants_[pid].send(u);
  }
}

void RoomManager::update_speaking(const std::string& id, double level) {
  // Hysteresis: a speaker is "speaking" above the high threshold and stops below
  // the low threshold, to avoid flickering around the boundary. (Real speech
  // after webrtcdsp AGC is ~0.05-0.3 RMS; keep the on-threshold low enough to
  // catch quiet speech but above typical background noise.)
  constexpr double kSpeakOn = 0.02;
  constexpr double kSpeakOff = 0.005;

  std::lock_guard<std::mutex> lk(mutex_);
  auto it = participants_.find(id);
  if (it == participants_.end()) return;
  Participant& p = it->second;

  bool now = p.speaking;
  if (p.muted) {
    now = false;
  } else if (level >= kSpeakOn) {
    now = true;
  } else if (level <= kSpeakOff) {
    now = false;
  }
  if (now == p.speaking) return;
  p.speaking = now;

  if (p.room.empty()) return;
  Room* room = find_room(p.room);
  if (!room) return;
  for (const auto& pid : room->participants) {
    // Broadcast to everyone including the speaker, so a lone client can still
    // see its own speaking indicator.
    Message u;
    u.type = MessageType::ParticipantUpdate;
    u.payload = {{"room", p.room},
                 {"event", "speaking"},
                 {"speaking", now},
                 {"participant", {{"id", id}, {"name", p.name}}}};
    participants_[pid].send(u);
  }
}

std::vector<RoomInfo> RoomManager::list_rooms() const {
  std::lock_guard<std::mutex> lk(mutex_);
  std::vector<RoomInfo> out;
  out.reserve(rooms_.size());
  for (const auto& [name, room] : rooms_) {
    RoomInfo info;
    info.name = name;
    info.capacity = room.capacity;
    info.participant_count = static_cast<int>(room.participants.size());
    out.push_back(std::move(info));
  }
  return out;
}

RoomManager::Room* RoomManager::find_room(const std::string& name) {
  auto it = rooms_.find(name);
  return it == rooms_.end() ? nullptr : &it->second;
}

bool RoomManager::join(const std::string& id, const std::string& room_name,
                       std::string& error) {
  std::lock_guard<std::mutex> lk(mutex_);

  auto pit = participants_.find(id);
  if (pit == participants_.end()) {
    error = "not registered";
    return false;
  }
  Participant& p = pit->second;

  Room* room = find_room(room_name);
  if (!room || !room->enabled) {
    error = "no such room";
    return false;
  }
  if (p.room == room_name) {
    error = "already in room";
    return false;
  }

  // Reject a full room before leaving the current one, so a failed join never
  // evicts the participant from their current room.
  if (static_cast<int>(room->participants.size()) >= room->capacity) {
    error = "room full";
    return false;
  }

  // Leave any current room first (broadcasts a leave update).
  if (!p.room.empty()) {
    leave_locked(id);
  }

  room->participants.push_back(id);
  p.room = room_name;

  // Snapshot to the joiner.
  Message snap;
  snap.type = MessageType::ParticipantSnapshot;
  snap.payload = {{"room", room_name}};
  nlohmann::json arr = nlohmann::json::array();
  for (const auto& pid : room->participants) {
    arr.push_back({{"id", pid},
                   {"name", participants_[pid].name},
                   {"muted", participants_[pid].muted}});
  }
  snap.payload["participants"] = arr;
  // Who is presenting, so a late joiner knows whose screen the view shows.
  if (!room->presenter.empty()) {
    auto pr = participants_.find(room->presenter);
    snap.payload["presenter"] = {
        {"id", room->presenter},
        {"name", pr != participants_.end() ? pr->second.name : std::string()}};
  }
  p.send(snap);

  // Update to the other members.
  for (const auto& pid : room->participants) {
    if (pid == id) continue;
    Message u;
    u.type = MessageType::ParticipantUpdate;
    u.payload = {{"room", room_name},
                 {"event", "join"},
                 {"participant", {{"id", id}, {"name", p.name}, {"muted", p.muted}}}};
    participants_[pid].send(u);
  }

  return true;
}

void RoomManager::leave(const std::string& id) {
  std::lock_guard<std::mutex> lk(mutex_);
  leave_locked(id);
}

void RoomManager::leave_locked(const std::string& id) {
  auto pit = participants_.find(id);
  if (pit == participants_.end()) return;
  Participant& p = pit->second;
  if (p.room.empty()) return;

  Room* room = find_room(p.room);
  std::string room_name = p.room;
  p.room.clear();

  // Release the presenter lease if this participant held it.
  if (room && room->presenter == id) {
    room->presenter.clear();
    for (const auto& pid : room->participants) {
      if (pid == id) continue;
      Message u;
      u.type = MessageType::ParticipantUpdate;
      u.payload = {{"room", room_name},
                   {"event", "presenter_leave"},
                   {"presenter", {{"id", id}, {"name", p.name}}}};
      participants_[pid].send(u);
    }
  }

  if (room) {
    auto& v = room->participants;
    v.erase(std::remove(v.begin(), v.end(), id), v.end());

    for (const auto& pid : v) {
      Message u;
      u.type = MessageType::ParticipantUpdate;
      u.payload = {{"room", room_name},
                   {"event", "leave"},
                   {"participant", {{"id", id}, {"name", p.name}, {"muted", p.muted}}}};
      participants_[pid].send(u);
    }
  }
}

bool RoomManager::request_presenter(const std::string& id,
                                    const std::string& room_name,
                                    std::string& error) {
  std::lock_guard<std::mutex> lk(mutex_);
  auto pit = participants_.find(id);
  if (pit == participants_.end()) {
    error = "not registered";
    return false;
  }
  if (pit->second.room != room_name) {
    error = "not in room";
    return false;
  }
  Room* room = find_room(room_name);
  if (!room) {
    error = "no such room";
    return false;
  }
  if (!room->presenter.empty() && room->presenter != id) {
    // A reconnecting client gets a fresh session id: let a new session of the
    // same authorized client take over the lease from its (ghost) old session,
    // which the server has not timed out yet (client_timeout, default 13 s).
    auto old = participants_.find(room->presenter);
    const bool same_client =
        pit->second.client_id >= 0 && old != participants_.end() &&
        old->second.client_id == pit->second.client_id;
    if (!same_client) {
      error = "presenter exists";
      return false;
    }
  }

  room->presenter = id;
  for (const auto& pid : room->participants) {
    Message u;
    u.type = MessageType::ParticipantUpdate;
    u.payload = {{"room", room_name},
                 {"event", "presenter"},
                 {"presenter", {{"id", id}, {"name", pit->second.name}}}};
    participants_[pid].send(u);
  }
  return true;
}

void RoomManager::release_presenter(const std::string& id) {
  std::lock_guard<std::mutex> lk(mutex_);
  auto pit = participants_.find(id);
  if (pit == participants_.end()) return;
  if (pit->second.room.empty()) return;
  Room* room = find_room(pit->second.room);
  if (!room || room->presenter != id) return;

  room->presenter.clear();
  for (const auto& pid : room->participants) {
    if (pid == id) continue;
    Message u;
    u.type = MessageType::ParticipantUpdate;
    u.payload = {{"room", pit->second.room},
                 {"event", "presenter_leave"},
                 {"presenter", {{"id", id}, {"name", pit->second.name}}}};
    participants_[pid].send(u);
  }
}

std::string RoomManager::presenter(const std::string& room_name) const {
  std::lock_guard<std::mutex> lk(mutex_);
  auto it = rooms_.find(room_name);
  return it == rooms_.end() ? std::string() : it->second.presenter;
}

}  // namespace conf
