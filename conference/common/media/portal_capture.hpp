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

// Screen capture for a Wayland session. On Wayland there is no X11 root window
// to capture with ximagesrc, so the screen comes from the XDG Desktop Portal
// (ScreenCast) over PipeWire.

#include <gst/gst.h>

namespace conf::media {

// True on a Wayland session (a Wayland display is set; a pure-X11 session has
// none). On XWayland (Wayland + X11 compatibility) this is still true, because
// ximagesrc would only see X11 windows, not the desktop.
bool is_wayland_session();

// Request a screen cast from the XDG Desktop Portal and return a pipewiresrc
// configured with the resulting PipeWire fd and node path. Returns nullptr on
// any failure (no portal/session bus, user cancelled, timeout, ...); the caller
// reports the failure and falls back to a test pattern or nothing.
//
// Runs on the GstRuntime's GLib thread and drives its main context while it
// waits for the portal's replies (so a pending receive loop keeps running).
GstElement* make_wayland_screen_source();

}  // namespace conf::media
