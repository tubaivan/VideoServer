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

/*
 * Spike: loopback Opus over two in-process webrtcbin peers.
 *
 * De-risks the media architecture (architecture.md "Media architecture"):
 * verifies that webrtcbin can negotiate SDP/ICE, complete DTLS-SRTP, and flow
 * Opus end-to-end with no external ICE server and no UI.
 *
 * Offerer: audiotestsrc -> audioconvert -> audioresample -> capsfilter(48k mono)
 *          -> opusenc -> rtpopuspay -> webrtcbin
 * Answerer: webrtcbin -> (pad-added) rtpopusdepay -> opusdec -> audioconvert
 *           -> appsink (count buffers)
 *
 * Not part of the CMake build. Build with:
 *   gcc spike/webrtc_loopback.c -o /tmp/webrtc_loopback \
 *     $(pkg-config --cflags --libs gstreamer-1.0 gstreamer-webrtc-1.0 gstreamer-sdp-1.0)
 * Run: /tmp/webrtc_loopback   (exit code 0 = Opus flowed)
 */

#define GST_USE_UNSTABLE_API

#include <gst/gst.h>
#include <gst/sdp/sdp.h>
#include <gst/webrtc/webrtc.h>

#include <glib.h>
#include <stdio.h>
#include <string.h>

typedef struct _Peer Peer;

typedef struct {
  guint mline;
  gchar *cand;
} IceCandidate;

struct _Peer {
  gboolean offerer;
  GstElement *webrtc;
  GstElement *pipeline;
  Peer *other;
  gboolean remote_set;
  GList *pending_ice;
  gint audio_buffers;
};

static GMainLoop *loop;
static Peer offerer_peer;
static Peer answerer_peer;

static void on_remote_set (GstPromise * p, gpointer user_data);
static void on_answer_created (GstPromise * p, gpointer user_data);

/* --- SDP signaling (in-process) ------------------------------------------ */

static void
send_sdp_to_peer (Peer * self, GstWebRTCSessionDescription * desc)
{
  Peer *other = self->other;
  GstPromise *p = gst_promise_new_with_change_func (on_remote_set, other, NULL);
  g_signal_emit_by_name (other->webrtc, "set-remote-description", desc, p);
}

static void
set_local_description (Peer * self, GstWebRTCSessionDescription * desc)
{
  GstPromise *p = gst_promise_new ();
  g_signal_emit_by_name (self->webrtc, "set-local-description", desc, p);
  gst_promise_interrupt (p);
  gst_promise_unref (p);
}

static void
on_offer_created (GstPromise * promise, gpointer user_data)
{
  Peer *self = user_data;
  GstWebRTCSessionDescription *offer = NULL;
  const GstStructure *reply = gst_promise_get_reply (promise);

  gst_structure_get (reply, "offer", GST_TYPE_WEBRTC_SESSION_DESCRIPTION,
      &offer, NULL);
  gst_promise_unref (promise);

  set_local_description (self, offer);
  send_sdp_to_peer (self, offer);
  gst_webrtc_session_description_free (offer);
}

static void
on_answer_created (GstPromise * promise, gpointer user_data)
{
  Peer *self = user_data;
  GstWebRTCSessionDescription *answer = NULL;
  const GstStructure *reply = gst_promise_get_reply (promise);

  gst_structure_get (reply, "answer", GST_TYPE_WEBRTC_SESSION_DESCRIPTION,
      &answer, NULL);
  gst_promise_unref (promise);

  set_local_description (self, answer);
  send_sdp_to_peer (self, answer);
  gst_webrtc_session_description_free (answer);
}

static void
flush_pending_ice (Peer * self)
{
  for (GList * l = self->pending_ice; l; l = l->next) {
    IceCandidate *ic = l->data;
    g_signal_emit_by_name (self->webrtc, "add-ice-candidate", ic->mline,
        ic->cand);
    g_free (ic->cand);
    g_free (ic);
  }
  g_list_free (self->pending_ice);
  self->pending_ice = NULL;
}

static void
on_remote_set (GstPromise * promise, gpointer user_data)
{
  Peer *self = user_data;
  gst_promise_unref (promise);
  self->remote_set = TRUE;
  flush_pending_ice (self);

  if (!self->offerer) {
    GstPromise *p =
        gst_promise_new_with_change_func (on_answer_created, self, NULL);
    g_signal_emit_by_name (self->webrtc, "create-answer", NULL, p);
  }
}

static void
on_negotiation_needed (GstElement * webrtc, gpointer user_data)
{
  Peer *self = user_data;
  GstPromise *p =
      gst_promise_new_with_change_func (on_offer_created, self, NULL);
  g_signal_emit_by_name (webrtc, "create-offer", NULL, p);
}

static void
on_ice_candidate (GstElement * webrtc, guint mlineindex, gchar * candidate,
    gpointer user_data)
{
  Peer *self = user_data;
  Peer *other = self->other;

  if (!other->remote_set) {
    IceCandidate *ic = g_new0 (IceCandidate, 1);
    ic->mline = mlineindex;
    ic->cand = g_strdup (candidate);
    other->pending_ice = g_list_append (other->pending_ice, ic);
    return;
  }
  g_signal_emit_by_name (other->webrtc, "add-ice-candidate", mlineindex,
      candidate);
}

/* --- receive side (answerer) -------------------------------------------- */

static GstFlowReturn
on_new_sample (GstElement * sink, gpointer user_data)
{
  Peer *self = user_data;
  self->audio_buffers++;
  return GST_FLOW_OK;
}

static void
on_pad_added (GstElement * webrtc, GstPad * pad, gpointer user_data)
{
  Peer *self = user_data;
  GstCaps *caps = gst_pad_get_current_caps (pad);
  if (!caps)
    caps = gst_pad_query_caps (pad, NULL);
  if (!caps)
    return;

  const gchar *name = gst_structure_get_name (gst_caps_get_structure (caps, 0));
  gboolean is_rtp =
      (name != NULL && g_str_has_prefix (name, "application/x-rtp"));
  gst_caps_unref (caps);
  if (!is_rtp)
    return;

  GstElement *depay = gst_element_factory_make ("rtpopusdepay", NULL);
  GstElement *dec = gst_element_factory_make ("opusdec", NULL);
  GstElement *conv = gst_element_factory_make ("audioconvert", NULL);
  GstElement *sink = gst_element_factory_make ("appsink", NULL);
  if (!depay || !dec || !conv || !sink) {
    g_printerr ("failed to create receive chain\n");
    return;
  }

  g_object_set (sink, "emit-signals", TRUE, "sync", FALSE, NULL);
  g_signal_connect (sink, "new-sample", G_CALLBACK (on_new_sample), self);

  gst_bin_add_many (GST_BIN (self->pipeline), depay, dec, conv, sink, NULL);
  gst_element_link_many (depay, dec, conv, sink, NULL);

  GstPad *sinkpad = gst_element_get_static_pad (depay, "sink");
  if (gst_pad_link (pad, sinkpad) != GST_PAD_LINK_OK) {
    g_printerr ("failed to link incoming pad\n");
  }
  gst_object_unref (sinkpad);

  gst_element_sync_state_with_parent (depay);
  gst_element_sync_state_with_parent (dec);
  gst_element_sync_state_with_parent (conv);
  gst_element_sync_state_with_parent (sink);
}

/* --- main ---------------------------------------------------------------- */

static gboolean
timeout_cb (gpointer user_data)
{
  g_main_loop_quit (loop);
  return G_SOURCE_REMOVE;
}

int
main (int argc, char **argv)
{
  gst_init (&argc, &argv);
  loop = g_main_loop_new (NULL, FALSE);

  /* Offerer pipeline */
  GstElement *p1 = gst_pipeline_new ("offerer");
  GstElement *src = gst_element_factory_make ("audiotestsrc", NULL);
  GstElement *conv = gst_element_factory_make ("audioconvert", NULL);
  GstElement *resample = gst_element_factory_make ("audioresample", NULL);
  GstElement *capf = gst_element_factory_make ("capsfilter", "audio-caps");
  GstElement *enc = gst_element_factory_make ("opusenc", NULL);
  GstElement *pay = gst_element_factory_make ("rtpopuspay", NULL);
  GstElement *webrtc1 = gst_element_factory_make ("webrtcbin", "webrtc1");
  GstCaps *caps =
      gst_caps_new_simple ("audio/x-raw", "rate", G_TYPE_INT, 48000,
      "channels", G_TYPE_INT, 1, NULL);
  g_object_set (capf, "caps", caps, NULL);
  gst_caps_unref (caps);
  gst_bin_add_many (GST_BIN (p1), src, conv, resample, capf, enc, pay, webrtc1,
      NULL);
  if (!gst_element_link_many (src, conv, resample, capf, enc, pay, webrtc1,
          NULL)) {
    g_printerr ("failed to link offerer pipeline\n");
    return 2;
  }

  /* Answerer pipeline */
  GstElement *p2 = gst_pipeline_new ("answerer");
  GstElement *webrtc2 = gst_element_factory_make ("webrtcbin", "webrtc2");
  gst_bin_add (GST_BIN (p2), webrtc2);

  offerer_peer.offerer = TRUE;
  offerer_peer.webrtc = webrtc1;
  offerer_peer.pipeline = p1;
  offerer_peer.other = &answerer_peer;
  offerer_peer.remote_set = FALSE;
  offerer_peer.pending_ice = NULL;
  offerer_peer.audio_buffers = 0;

  answerer_peer.offerer = FALSE;
  answerer_peer.webrtc = webrtc2;
  answerer_peer.pipeline = p2;
  answerer_peer.other = &offerer_peer;
  answerer_peer.remote_set = FALSE;
  answerer_peer.pending_ice = NULL;
  answerer_peer.audio_buffers = 0;

  g_signal_connect (webrtc1, "on-negotiation-needed",
      G_CALLBACK (on_negotiation_needed), &offerer_peer);
  g_signal_connect (webrtc1, "on-ice-candidate",
      G_CALLBACK (on_ice_candidate), &offerer_peer);
  g_signal_connect (webrtc2, "on-ice-candidate",
      G_CALLBACK (on_ice_candidate), &answerer_peer);
  g_signal_connect (webrtc2, "pad-added", G_CALLBACK (on_pad_added),
      &answerer_peer);

  gst_element_set_state (p1, GST_STATE_PLAYING);
  gst_element_set_state (p2, GST_STATE_PLAYING);

  g_timeout_add_seconds (4, timeout_cb, NULL);
  g_main_loop_run (loop);

  g_print ("answerer received %d audio buffers\n", answerer_peer.audio_buffers);

  gst_element_set_state (p1, GST_STATE_NULL);
  gst_element_set_state (p2, GST_STATE_NULL);
  gst_object_unref (p1);
  gst_object_unref (p2);
  g_main_loop_unref (loop);

  return answerer_peer.audio_buffers > 0 ? 0 : 1;
}
