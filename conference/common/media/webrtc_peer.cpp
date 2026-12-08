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

#define GST_USE_UNSTABLE_API

#include "webrtc_peer.hpp"

#include <gst/app/gstappsink.h>
#include <gst/sdp/sdp.h>
#include <gst/webrtc/webrtc.h>

#include <atomic>
#include <cstdio>
#include <string>
#include <utility>

namespace conf::media {

namespace {

struct IceEntry {
  guint mline;
  std::string cand;
};

GstElement* make_audio_encode_chain(GstElement* pipeline, GstElement* src,
                                    GstElement* webrtc) {
  GstElement* conv = gst_element_factory_make("audioconvert", nullptr);
  GstElement* resample = gst_element_factory_make("audioresample", nullptr);
  GstElement* capf = gst_element_factory_make("capsfilter", nullptr);
  GstElement* enc = gst_element_factory_make("opusenc", nullptr);
  GstElement* pay = gst_element_factory_make("rtpopuspay", nullptr);
  if (!conv || !resample || !capf || !enc || !pay) return nullptr;

  GstCaps* caps = gst_caps_new_simple("audio/x-raw", "rate", G_TYPE_INT, 48000,
                                      "channels", G_TYPE_INT, 1, nullptr);
  g_object_set(capf, "caps", caps, nullptr);
  gst_caps_unref(caps);

  gst_bin_add_many(GST_BIN(pipeline), conv, resample, capf, enc, pay, nullptr);
  if (!gst_element_link_many(src, conv, resample, capf, enc, pay, webrtc,
                             nullptr)) {
    return nullptr;
  }
  gst_element_sync_state_with_parent(conv);
  gst_element_sync_state_with_parent(resample);
  gst_element_sync_state_with_parent(capf);
  gst_element_sync_state_with_parent(enc);
  gst_element_sync_state_with_parent(pay);
  return pay;
}

GstElement* make_video_encode_chain(GstElement* pipeline, GstElement* src,
                                    GstElement* webrtc) {
  GstElement* conv = gst_element_factory_make("videoconvert", nullptr);
  GstElement* scale = gst_element_factory_make("videoscale", nullptr);
  GstElement* capf = gst_element_factory_make("capsfilter", nullptr);
  GstElement* enc = gst_element_factory_make("vp8enc", nullptr);
  GstElement* pay = gst_element_factory_make("rtpvp8pay", nullptr);
  if (!conv || !scale || !capf || !enc || !pay) return nullptr;

  // Target resolution + framerate. VP8 at 1080p10 is the initial M6 target;
  // keep a modest default that's still readable for screen text.
  GstCaps* caps = gst_caps_new_simple(
      "video/x-raw", "width", G_TYPE_INT, 1920, "height", G_TYPE_INT, 1080,
      "framerate", GST_TYPE_FRACTION, 10, 1, nullptr);
  g_object_set(capf, "caps", caps, nullptr);
  gst_caps_unref(caps);

  gst_bin_add_many(GST_BIN(pipeline), conv, scale, capf, enc, pay, nullptr);
  if (!gst_element_link_many(src, conv, scale, capf, enc, pay, webrtc, nullptr)) {
    return nullptr;
  }
  gst_element_sync_state_with_parent(conv);
  gst_element_sync_state_with_parent(scale);
  gst_element_sync_state_with_parent(capf);
  gst_element_sync_state_with_parent(enc);
  gst_element_sync_state_with_parent(pay);
  return pay;
}

// Weak-ownership holder for GStreamer callback user_data. Handlers lock() it to
// check the peer is still alive without keeping it alive (so teardown isn't
// blocked by a pending callback).
using WeakSelf = std::weak_ptr<WebRtcPeer>;

WeakSelf* make_weak(WebRtcPeer* self) {
  return new WeakSelf(self->weak_from_this());
}

// GDestroyNotify (promise user_data).
void free_weak(gpointer d) { delete static_cast<WeakSelf*>(d); }

// GClosureNotify (signal user_data via g_signal_connect_data).
void free_weak_closure(gpointer d, GClosure*) { delete static_cast<WeakSelf*>(d); }

using FingerprintsRef = std::shared_ptr<dtls_policy::RemoteFingerprints>;

void free_fingerprints_ref(gpointer d, GClosure*) {
  delete static_cast<FingerprintsRef*>(d);
}

// notify::peer-pem on a dtlssrtpdec: emitted synchronously from inside
// OpenSSL's verify callback during the handshake. Check the certificate
// against the remote SDP fingerprint; dtls_policy's verify hook then accepts
// or fails the handshake on that verdict.
void s_on_peer_pem(GObject* dec, GParamSpec*, gpointer data) {
  const auto& expected = *static_cast<FingerprintsRef*>(data);
  gchar* pem = nullptr;
  g_object_get(dec, "peer-pem", &pem, nullptr);
  std::string why;
  const bool ok = pem && dtls_policy::certificate_matches(
                             pem, expected->get(), why);
  g_free(pem);
  if (!ok) std::fprintf(stderr, "[dtls] REJECTED: %s\n", why.c_str());
  dtls_policy::report_peer_verdict(ok);
}

// GstBin::deep-element-added on webrtcbin: watch the peer certificate every
// DTLS-SRTP decoder receives (the encoder shares the decoder's connection).
void s_on_deep_element_added(GstBin*, GstBin*, GstElement* element,
                             gpointer data) {
  GstElementFactory* f = gst_element_get_factory(element);
  if (!f || std::string(GST_OBJECT_NAME(f)) != "dtlssrtpdec") return;
  g_signal_connect_data(
      element, "notify::peer-pem", G_CALLBACK(s_on_peer_pem),
      new FingerprintsRef(*static_cast<FingerprintsRef*>(data)),
      free_fingerprints_ref, GConnectFlags(0));
}

}  // namespace

WebRtcPeer::WebRtcPeer(GstRuntime& rt, GstElement* shared_pipeline)
    : rt_(rt),
      pipeline_(shared_pipeline),
      owns_pipeline_(shared_pipeline == nullptr) {
  rt_.invoke([this] { do_init(); });
}

WebRtcPeer::~WebRtcPeer() {
  rt_.invoke([this] {
    if (owns_pipeline_ && pipeline_) {
      gst_element_set_state(pipeline_, GST_STATE_NULL);
      gst_object_unref(pipeline_);
    }
    pipeline_ = nullptr;
    webrtc_ = nullptr;
    recv_tee_ = nullptr;
    for (GList* l = pending_ice_; l; l = l->next) {
      delete static_cast<IceEntry*>(l->data);
    }
    g_list_free(pending_ice_);
    pending_ice_ = nullptr;
  });
}

void WebRtcPeer::add_audio_source(const std::string& wave) {
  rt_.invoke([this, wave] { do_add_audio_source(wave); });
}

void WebRtcPeer::add_mic_source(const std::string& device) {
  rt_.invoke([this, device] { do_add_mic_source(device); });
}

void WebRtcPeer::set_speaker_volume(double gain) {
  if (gain < 0.0) gain = 0.0;
  if (gain > 4.0) gain = 4.0;
  speaker_volume_.store(gain);
  rt_.invoke([this, gain] {
    if (speaker_volume_el_)
      g_object_set(speaker_volume_el_, "volume", gain, nullptr);
  });
}

void WebRtcPeer::set_mic_volume(double gain) {
  if (gain < 0.0) gain = 0.0;
  if (gain > 4.0) gain = 4.0;
  mic_volume_.store(gain);
  rt_.invoke([this, gain] {
    if (mic_volume_el_) g_object_set(mic_volume_el_, "volume", gain, nullptr);
  });
}

void WebRtcPeer::add_video_source(const std::string& source) {
  rt_.invoke([this, source] { do_add_video_source(source); });
}

void WebRtcPeer::enable_video_receive(VideoBufferFn fn) {
  rt_.invoke([this, fn = std::move(fn)]() mutable {
    on_video_buffer_ = std::move(fn);
  });
}

void WebRtcPeer::set_on_rtp_pad(RtpPadFn fn) {
  rt_.invoke([this, fn = std::move(fn)]() mutable {
    on_rtp_pad_ = std::move(fn);
  });
}

GstPad* WebRtcPeer::request_rtp_sink() {
  GstPad* pad = nullptr;
  rt_.invoke([this, &pad] {
    pad = gst_element_request_pad_simple(webrtc_, "sink_%u");
  });
  return pad;
}

void WebRtcPeer::enable_speaker(const std::string& device) {
  rt_.invoke([this, device] {
    speaker_enabled_ = true;
    speaker_device_ = device;
  });
}

void WebRtcPeer::enable_echo_cancellation() {
  rt_.invoke([this] {
    echo_cancel_enabled_ = true;
    static std::atomic<int> seq{0};
    echo_probe_name_ = "conf_echo_probe" + std::to_string(seq++);
    // Create the probe eagerly: the webrtcdsp looks it up by name when the
    // pipeline reaches PAUSED and errors if it does not exist yet (the receive
    // tee it links into is only created later, on pad-added).
    echo_probe_ = gst_element_factory_make("webrtcechoprobe", nullptr);
    if (echo_probe_) {
      gst_object_set_name(GST_OBJECT(echo_probe_), echo_probe_name_.c_str());
      gst_bin_add(GST_BIN(pipeline_), echo_probe_);
      gst_element_sync_state_with_parent(echo_probe_);
    } else {
      echo_cancel_enabled_ = false;  // no probe available; disable AEC
    }
  });
}

void WebRtcPeer::set_send_source(GstElement* src) {
  rt_.invoke([this, src] { do_set_send_source(src); });
}

GstElement* WebRtcPeer::enable_audio_send() {
  GstElement* appsrc = nullptr;
  rt_.invoke([this, &appsrc] {
    appsrc = gst_element_factory_make("appsrc", nullptr);
    GstCaps* caps = gst_caps_new_simple("audio/x-raw", "rate", G_TYPE_INT,
                                        48000, "channels", G_TYPE_INT, 1,
                                        "format", G_TYPE_STRING, "S16LE",
                                        "layout", G_TYPE_STRING, "interleaved",
                                        nullptr);
    g_object_set(appsrc, "caps", caps, "is-live", TRUE, "format",
                 GST_FORMAT_TIME, "do-timestamp", TRUE, nullptr);
    gst_caps_unref(caps);
    gst_bin_add(GST_BIN(pipeline_), appsrc);
    make_audio_encode_chain(pipeline_, appsrc, webrtc_);
    gst_element_sync_state_with_parent(appsrc);
  });
  return appsrc;
}

void WebRtcPeer::enable_audio_receive(AudioBufferFn fn) {
  rt_.invoke([this, fn = std::move(fn)]() mutable {
    on_audio_buffer_ = std::move(fn);
  });
}

void WebRtcPeer::set_on_audio_ready(AudioReadyFn fn) {
  rt_.invoke([this, fn = std::move(fn)]() mutable {
    on_audio_ready_ = std::move(fn);
    if (recv_tee_ && on_audio_ready_) on_audio_ready_(recv_tee_);
  });
}

void WebRtcPeer::create_offer() {
  rt_.invoke([this] {
    is_offerer_ = true;
    maybe_play();
    if (negotiation_needed_ && !offer_created_) {
      offer_created_ = true;
      do_create_offer();
    }
  });
}

void WebRtcPeer::play() {
  rt_.invoke([this] { maybe_play(); });
}

void WebRtcPeer::set_remote_description(const std::string& type,
                                        const std::string& sdp) {
  rt_.invoke([this, type, sdp] { do_set_remote(type, sdp); });
}

void WebRtcPeer::add_ice_candidate(int mline, const std::string& candidate) {
  rt_.invoke([this, mline, candidate] { do_add_ice(mline, candidate); });
}

void WebRtcPeer::set_on_sdp(SdpFn fn) {
  rt_.invoke([this, fn = std::move(fn)]() mutable { on_sdp_ = std::move(fn); });
}

void WebRtcPeer::set_on_ice(IceFn fn) {
  rt_.invoke([this, fn = std::move(fn)]() mutable { on_ice_ = std::move(fn); });
}

/* --- GLib-thread implementations ---------------------------------------- */

void WebRtcPeer::do_init() {
  if (owns_pipeline_) {
    pipeline_ = gst_pipeline_new(nullptr);
  }
  webrtc_ = gst_element_factory_make("webrtcbin", nullptr);
  gst_bin_add(GST_BIN(pipeline_), webrtc_);
  gst_element_sync_state_with_parent(webrtc_);

  g_signal_connect(webrtc_, "on-negotiation-needed",
                   G_CALLBACK(s_on_negotiation_needed), this);
  g_signal_connect(webrtc_, "on-ice-candidate", G_CALLBACK(s_on_ice_candidate),
                   this);
  g_signal_connect(webrtc_, "pad-added", G_CALLBACK(s_on_pad_added), this);
  // Check every DTLS peer certificate against the remote SDP fingerprint
  // (dtls_policy); the dtlssrtpdec is added before any DTLS packet arrives.
  g_signal_connect_data(webrtc_, "deep-element-added",
                        G_CALLBACK(s_on_deep_element_added),
                        new FingerprintsRef(remote_fingerprints_),
                        free_fingerprints_ref, GConnectFlags(0));
}

void WebRtcPeer::maybe_play() {
  if (owns_pipeline_) gst_element_set_state(pipeline_, GST_STATE_PLAYING);
}

void WebRtcPeer::do_add_audio_source(const std::string& wave) {
  GstElement* src = gst_element_factory_make("audiotestsrc", nullptr);
  if (!src) return;
  int wave_val = 0;  // sine
  if (wave == "silence") wave_val = 4;
  else if (wave == "square") wave_val = 1;
  else if (wave == "saw") wave_val = 2;
  else if (wave == "triangle") wave_val = 3;
  g_object_set(src, "wave", wave_val, nullptr);

  gst_bin_add(GST_BIN(pipeline_), src);
  make_audio_encode_chain(pipeline_, src, webrtc_);
  gst_element_sync_state_with_parent(src);
}

void WebRtcPeer::do_add_mic_source(const std::string& device) {
  // Prefer a specific PulseAudio source (e.g. the module-echo-cancel source);
  // otherwise fall back to the system default (autoaudiosrc) and then pulsesrc.
  GstElement* src = nullptr;
  if (!device.empty()) {
    src = gst_element_factory_make("pulsesrc", nullptr);
    if (src) g_object_set(src, "device", device.c_str(), nullptr);
  } else {
    src = gst_element_factory_make("autoaudiosrc", nullptr);
    if (!src) src = gst_element_factory_make("pulsesrc", nullptr);
  }
  if (!src) {
    g_printerr("webrtc_peer: no audio capture source available\n");
    return;
  }

  gst_bin_add(GST_BIN(pipeline_), src);

  GstElement* send_src = src;
  if (echo_cancel_enabled_) {
    GstElement* dsp = gst_element_factory_make("webrtcdsp", nullptr);
    if (dsp) {
      g_object_set(dsp, "echo-cancel", TRUE, "noise-suppression", TRUE,
                   "gain-control", TRUE, "high-pass-filter", TRUE, "probe",
                   echo_probe_name_.c_str(), nullptr);
      gst_bin_add(GST_BIN(pipeline_), dsp);

      // Normalize to 48 kHz S16LE mono before the DSP (it only accepts
      // 8/16/32/48 kHz S16LE/F32LE).
      GstElement* conv = gst_element_factory_make("audioconvert", nullptr);
      GstElement* resample = gst_element_factory_make("audioresample", nullptr);
      GstElement* capf = gst_element_factory_make("capsfilter", nullptr);
      GstCaps* caps = gst_caps_new_simple(
          "audio/x-raw", "rate", G_TYPE_INT, 48000, "channels", G_TYPE_INT, 1,
          "format", G_TYPE_STRING, "S16LE", nullptr);
      g_object_set(capf, "caps", caps, nullptr);
      gst_caps_unref(caps);

      gst_bin_add_many(GST_BIN(pipeline_), conv, resample, capf, nullptr);
      gst_element_link_many(src, conv, resample, capf, dsp, nullptr);
      gst_element_sync_state_with_parent(conv);
      gst_element_sync_state_with_parent(resample);
      gst_element_sync_state_with_parent(capf);
      gst_element_sync_state_with_parent(dsp);
      send_src = dsp;
    }
  }

  // Send level (GUI slider): after the DSP so its gain control can't undo it.
  if (GstElement* vol = gst_element_factory_make("volume", nullptr)) {
    g_object_set(vol, "volume", mic_volume_.load(), nullptr);
    gst_bin_add(GST_BIN(pipeline_), vol);
    if (gst_element_link(send_src, vol)) {
      gst_element_sync_state_with_parent(vol);
      mic_volume_el_ = vol;
      send_src = vol;
    } else {
      gst_bin_remove(GST_BIN(pipeline_), vol);
    }
  }

  make_audio_encode_chain(pipeline_, send_src, webrtc_);
  gst_element_sync_state_with_parent(src);
}

void WebRtcPeer::do_add_video_source(const std::string& source) {
  GstElement* src = nullptr;
  if (source == "screen") {
    src = gst_element_factory_make("ximagesrc", nullptr);
    if (src) g_object_set(src, "use-damage", FALSE, nullptr);
  } else {
    src = gst_element_factory_make("videotestsrc", nullptr);
  }
  if (!src) {
    g_printerr("webrtc_peer: no video source available\n");
    return;
  }
  gst_bin_add(GST_BIN(pipeline_), src);
  make_video_encode_chain(pipeline_, src, webrtc_);
  gst_element_sync_state_with_parent(src);
}

void WebRtcPeer::do_set_send_source(GstElement* src) {
  make_audio_encode_chain(pipeline_, src, webrtc_);
}

void WebRtcPeer::do_create_offer() {
  GstPromise* p = gst_promise_new_with_change_func(s_on_offer_created,
                                                   make_weak(this), free_weak);
  g_signal_emit_by_name(webrtc_, "create-offer", nullptr, p);
}

void WebRtcPeer::do_set_remote(const std::string& type, const std::string& sdp) {
  // The remote SDP arrives over the authenticated control channel; its
  // fingerprints are what the DTLS peer certificate must match.
  remote_fingerprints_->set(dtls_policy::parse_sdp_fingerprints(sdp));
  GstSDPMessage* msg = nullptr;
  if (gst_sdp_message_new_from_text(sdp.c_str(), &msg) != GST_SDP_OK) {
    g_printerr("webrtc_peer: failed to parse SDP\n");
    return;
  }
  GstWebRTCSDPType t = (type == "offer") ? GST_WEBRTC_SDP_TYPE_OFFER
                                         : GST_WEBRTC_SDP_TYPE_ANSWER;
  // gst_webrtc_session_description_new takes ownership of the sdp message.
  GstWebRTCSessionDescription* desc = gst_webrtc_session_description_new(t, msg);

  if (t == GST_WEBRTC_SDP_TYPE_OFFER) is_answerer_ = true;

  maybe_play();

  GstPromise* p = gst_promise_new_with_change_func(s_on_remote_set,
                                                   make_weak(this), free_weak);
  g_signal_emit_by_name(webrtc_, "set-remote-description", desc, p);
  gst_webrtc_session_description_free(desc);
}

void WebRtcPeer::do_add_ice(int mline, const std::string& candidate) {
  if (!remote_set_) {
    auto* e = new IceEntry{static_cast<guint>(mline), candidate};
    pending_ice_ = g_list_append(pending_ice_, e);
    return;
  }
  g_signal_emit_by_name(webrtc_, "add-ice-candidate", mline, candidate.c_str());
}

void WebRtcPeer::flush_pending_ice() {
  for (GList* l = pending_ice_; l; l = l->next) {
    auto* e = static_cast<IceEntry*>(l->data);
    g_signal_emit_by_name(webrtc_, "add-ice-candidate", e->mline,
                          e->cand.c_str());
    delete e;
  }
  g_list_free(pending_ice_);
  pending_ice_ = nullptr;
}

void WebRtcPeer::do_on_pad_added(GstPad* pad) {
  GstCaps* caps = gst_pad_get_current_caps(pad);
  if (!caps) caps = gst_pad_query_caps(pad, nullptr);
  if (!caps) return;

  const GstStructure* s = gst_caps_get_structure(caps, 0);
  const gchar* media = gst_structure_get_string(s, "media");
  gst_caps_unref(caps);

  // SFU relay source: hand the raw RTP pad to the caller instead of decoding.
  if (on_rtp_pad_) {
    on_rtp_pad_(pad, media ? media : "");
    return;
  }

  if (media && g_strcmp0(media, "audio") == 0) {
    do_on_audio_pad(pad);
  } else if (media && g_strcmp0(media, "video") == 0) {
    do_on_video_pad(pad);
  }
}

void WebRtcPeer::do_on_audio_pad(GstPad* pad) {
  GstElement* depay = gst_element_factory_make("rtpopusdepay", nullptr);
  GstElement* dec = gst_element_factory_make("opusdec", nullptr);
  GstElement* conv = gst_element_factory_make("audioconvert", nullptr);
  GstElement* resample = gst_element_factory_make("audioresample", nullptr);
  GstElement* capf = gst_element_factory_make("capsfilter", nullptr);
  GstElement* tee = gst_element_factory_make("tee", nullptr);
  if (!depay || !dec || !conv || !resample || !capf || !tee) {
    g_printerr("webrtc_peer: failed to create receive chain\n");
    return;
  }

  GstCaps* pcm = gst_caps_new_simple("audio/x-raw", "rate", G_TYPE_INT, 48000,
                                     "channels", G_TYPE_INT, 1, "format",
                                     G_TYPE_STRING, "S16LE", nullptr);
  g_object_set(capf, "caps", pcm, nullptr);
  gst_caps_unref(pcm);

  gst_bin_add_many(GST_BIN(pipeline_), depay, dec, conv, resample, capf, tee,
                   nullptr);
  gst_element_link_many(depay, dec, conv, resample, capf, tee, nullptr);

  GstPad* sinkpad = gst_element_get_static_pad(depay, "sink");
  if (gst_pad_link(pad, sinkpad) != GST_PAD_LINK_OK) {
    g_printerr("webrtc_peer: failed to link incoming pad\n");
  }
  gst_object_unref(sinkpad);

  gst_element_sync_state_with_parent(depay);
  gst_element_sync_state_with_parent(dec);
  gst_element_sync_state_with_parent(conv);
  gst_element_sync_state_with_parent(resample);
  gst_element_sync_state_with_parent(capf);
  gst_element_sync_state_with_parent(tee);

  recv_tee_ = tee;

  if (on_audio_buffer_) {
    GstElement* sink = gst_element_factory_make("appsink", nullptr);
    g_object_set(sink, "emit-signals", TRUE, "sync", FALSE, nullptr);
    g_signal_connect_data(sink, "new-sample", G_CALLBACK(s_on_new_sample),
                          make_weak(this), free_weak_closure, (GConnectFlags)0);
    gst_bin_add(GST_BIN(pipeline_), sink);
    gst_element_sync_state_with_parent(sink);
    GstPad* tspad = gst_element_request_pad_simple(tee, "src_%u");
    GstPad* spad = gst_element_get_static_pad(sink, "sink");
    gst_pad_link(tspad, spad);
    gst_object_unref(spad);
    gst_object_unref(tspad);
  }

  if (speaker_enabled_) {
    GstElement* sink = nullptr;
    if (!speaker_device_.empty()) {
      sink = gst_element_factory_make("pulsesink", nullptr);
      if (sink) g_object_set(sink, "device", speaker_device_.c_str(), nullptr);
    } else {
      sink = gst_element_factory_make("autoaudiosink", nullptr);
      if (!sink) sink = gst_element_factory_make("pulsesink", nullptr);
    }
    if (sink) {
      gst_bin_add(GST_BIN(pipeline_), sink);
      gst_element_sync_state_with_parent(sink);

      // The tee links to this element's "sink" pad (the probe when echo
      // cancellation is on, otherwise the speaker sink directly).
      GstElement* head = sink;

      if (echo_cancel_enabled_ && echo_probe_) {
        // Link the pre-created probe into the playback path (probe.src -> sink).
        GstPad* psrc = gst_element_get_static_pad(echo_probe_, "src");
        GstPad* ssink = gst_element_get_static_pad(sink, "sink");
        gst_pad_link(psrc, ssink);
        gst_object_unref(ssink);
        gst_object_unref(psrc);
        head = echo_probe_;
      }

      // Playback level (GUI slider): tee -> volume -> [probe ->] sink.
      if (GstElement* vol = gst_element_factory_make("volume", nullptr)) {
        g_object_set(vol, "volume", speaker_volume_.load(), nullptr);
        gst_bin_add(GST_BIN(pipeline_), vol);
        if (gst_element_link(vol, head)) {
          gst_element_sync_state_with_parent(vol);
          speaker_volume_el_ = vol;
          head = vol;
        } else {
          gst_bin_remove(GST_BIN(pipeline_), vol);
        }
      }

      GstPad* tspad = gst_element_request_pad_simple(tee, "src_%u");
      GstPad* hpad = gst_element_get_static_pad(head, "sink");
      gst_pad_link(tspad, hpad);
      gst_object_unref(hpad);
      gst_object_unref(tspad);
    }
  }

  if (on_audio_ready_) on_audio_ready_(tee);
}

void WebRtcPeer::do_on_video_pad(GstPad* pad) {
  GstElement* depay = gst_element_factory_make("rtpvp8depay", nullptr);
  GstElement* dec = gst_element_factory_make("vp8dec", nullptr);
  GstElement* conv = gst_element_factory_make("videoconvert", nullptr);
  if (!depay || !dec || !conv) {
    g_printerr("webrtc_peer: failed to create video receive chain\n");
    return;
  }

  gst_bin_add_many(GST_BIN(pipeline_), depay, dec, conv, nullptr);
  gst_element_link_many(depay, dec, conv, nullptr);

  GstPad* sinkpad = gst_element_get_static_pad(depay, "sink");
  if (gst_pad_link(pad, sinkpad) != GST_PAD_LINK_OK) {
    g_printerr("webrtc_peer: failed to link incoming video pad\n");
  }
  gst_object_unref(sinkpad);

  gst_element_sync_state_with_parent(depay);
  gst_element_sync_state_with_parent(dec);
  gst_element_sync_state_with_parent(conv);

  if (on_video_buffer_) {
    GstElement* sink = gst_element_factory_make("appsink", nullptr);
    g_object_set(sink, "emit-signals", TRUE, "sync", FALSE, nullptr);
    g_signal_connect_data(sink, "new-sample",
                          G_CALLBACK(s_on_new_video_sample), make_weak(this),
                          free_weak_closure, (GConnectFlags)0);
    gst_bin_add(GST_BIN(pipeline_), sink);
    gst_element_sync_state_with_parent(sink);
    GstPad* csrc = gst_element_get_static_pad(conv, "src");
    GstPad* ssink = gst_element_get_static_pad(sink, "sink");
    gst_pad_link(csrc, ssink);
    gst_object_unref(ssink);
    gst_object_unref(csrc);
  }
}

/* --- static signal / promise handlers ------------------------------------ */

void WebRtcPeer::s_on_negotiation_needed(GstElement*, gpointer data) {
  auto* self = static_cast<WebRtcPeer*>(data);
  self->negotiation_needed_ = true;
  if (self->is_offerer_ && !self->offer_created_) {
    self->offer_created_ = true;
    self->do_create_offer();
  }
}

void WebRtcPeer::s_on_ice_candidate(GstElement*, guint mline, gchar* candidate,
                                    gpointer data) {
  auto* self = static_cast<WebRtcPeer*>(data);
  if (self->on_ice_)
    self->on_ice_(static_cast<int>(mline), candidate ? candidate : "");
}

void WebRtcPeer::s_on_pad_added(GstElement*, GstPad* pad, gpointer data) {
  auto* self = static_cast<WebRtcPeer*>(data);
  self->do_on_pad_added(pad);
}

void WebRtcPeer::s_on_offer_created(GstPromise* promise, gpointer data) {
  auto self = static_cast<WeakSelf*>(data)->lock();
  GstWebRTCSessionDescription* offer = nullptr;
  const GstStructure* reply = gst_promise_get_reply(promise);
  gst_structure_get(reply, "offer", GST_TYPE_WEBRTC_SESSION_DESCRIPTION, &offer,
                    nullptr);
  gst_promise_unref(promise);  // frees the weak_ptr via the notify

  if (!self) {
    if (offer) gst_webrtc_session_description_free(offer);
    return;
  }

  GstPromise* lp = gst_promise_new();
  g_signal_emit_by_name(self->webrtc_, "set-local-description", offer, lp);
  gst_promise_interrupt(lp);
  gst_promise_unref(lp);

  gchar* text = gst_sdp_message_as_text(offer->sdp);
  std::string sdp = text ? text : "";
  g_free(text);

  if (self->on_sdp_) self->on_sdp_("offer", sdp);
  gst_webrtc_session_description_free(offer);
}

void WebRtcPeer::s_on_answer_created(GstPromise* promise, gpointer data) {
  auto self = static_cast<WeakSelf*>(data)->lock();
  GstWebRTCSessionDescription* answer = nullptr;
  const GstStructure* reply = gst_promise_get_reply(promise);
  gst_structure_get(reply, "answer", GST_TYPE_WEBRTC_SESSION_DESCRIPTION,
                    &answer, nullptr);
  gst_promise_unref(promise);  // frees the weak_ptr via the notify

  if (!self) {
    if (answer) gst_webrtc_session_description_free(answer);
    return;
  }

  GstPromise* lp = gst_promise_new();
  g_signal_emit_by_name(self->webrtc_, "set-local-description", answer, lp);
  gst_promise_interrupt(lp);
  gst_promise_unref(lp);

  gchar* text = gst_sdp_message_as_text(answer->sdp);
  std::string sdp = text ? text : "";
  g_free(text);

  if (self->on_sdp_) self->on_sdp_("answer", sdp);
  gst_webrtc_session_description_free(answer);
}

void WebRtcPeer::s_on_remote_set(GstPromise* promise, gpointer data) {
  auto self = static_cast<WeakSelf*>(data)->lock();
  gst_promise_unref(promise);  // frees the weak_ptr via the notify
  if (!self) return;

  self->remote_set_ = true;
  self->flush_pending_ice();

  if (self->is_answerer_) {
    GstPromise* p = gst_promise_new_with_change_func(
        s_on_answer_created, make_weak(self.get()), free_weak);
    g_signal_emit_by_name(self->webrtc_, "create-answer", nullptr, p);
  }
}

GstFlowReturn WebRtcPeer::s_on_new_sample(GstElement* sink, gpointer data) {
  auto self = static_cast<WeakSelf*>(data)->lock();
  if (!self) return GST_FLOW_OK;
  if (self->on_audio_buffer_) {
    GstSample* sample = gst_app_sink_pull_sample(GST_APP_SINK(sink));
    if (sample) {
      self->on_audio_buffer_(sample);
      gst_sample_unref(sample);
    }
  }
  return GST_FLOW_OK;
}

GstFlowReturn WebRtcPeer::s_on_new_video_sample(GstElement* sink, gpointer data) {
  auto self = static_cast<WeakSelf*>(data)->lock();
  if (!self) return GST_FLOW_OK;
  if (self->on_video_buffer_) {
    GstSample* sample = gst_app_sink_pull_sample(GST_APP_SINK(sink));
    if (sample) {
      self->on_video_buffer_(sample);
      gst_sample_unref(sample);
    }
  }
  return GST_FLOW_OK;
}

}  // namespace conf::media
