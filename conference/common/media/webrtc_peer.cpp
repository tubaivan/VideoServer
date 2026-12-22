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

#include "portal_capture.hpp"

#include <gst/app/gstappsink.h>
#include <gst/sdp/sdp.h>
#include <gst/webrtc/webrtc.h>

#include <atomic>
#include <cstdio>
#include <cstdlib>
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

// The strong reference a callback takes from its WeakSelf, for the duration
// of the call. Callbacks run on GStreamer threads (streaming, webrtcbin's own
// thread). If the owner drops the peer meanwhile, this can be the last
// reference — and ~WebRtcPeer stops the pipeline, which waits for the
// streaming threads, including the one running this callback: a deadlock
// (seen as an intermittent hang when a participant leaves). So a reference
// that may be the last is handed to the GLib thread to be released there.
class CallbackRef {
 public:
  explicit CallbackRef(std::shared_ptr<WebRtcPeer> p) : p_(std::move(p)) {}
  ~CallbackRef() {
    // <= 2: also covers another callback dropping its reference concurrently.
    if (p_ && p_.use_count() <= 2) {
      GstRuntime& rt = p_->runtime();
      rt.post([p = std::move(p_)]() mutable { p.reset(); });
    }
  }
  CallbackRef(const CallbackRef&) = delete;
  CallbackRef& operator=(const CallbackRef&) = delete;
  explicit operator bool() const { return static_cast<bool>(p_); }
  WebRtcPeer* operator->() const { return p_.get(); }
  WebRtcPeer* get() const { return p_.get(); }

 private:
  std::shared_ptr<WebRtcPeer> p_;
};

WeakSelf* make_weak(WebRtcPeer* self) {
  return new WeakSelf(self->weak_from_this());
}

// GDestroyNotify (promise user_data).
void free_weak(gpointer d) { delete static_cast<WeakSelf*>(d); }

// GClosureNotify for the SignalCtx user_data of the webrtcbin signals.
void free_signal_ctx(gpointer d, GClosure*) {
  delete static_cast<std::shared_ptr<WebRtcPeer::SignalCtx>*>(d);
}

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

// Log every bus ERROR/WARNING (caps negotiation failures, broken sinks, ...)
// to stderr so they end up in the client log instead of silently dropping the
// stream. Runs on the posting thread (streaming), so it only prints.
GstBusSyncReply s_bus_sync_handler(GstBus*, GstMessage* msg, gpointer) {
  switch (GST_MESSAGE_TYPE(msg)) {
    case GST_MESSAGE_ERROR: {
      GError* err = nullptr;
      gchar* dbg = nullptr;
      gst_message_parse_error(msg, &err, &dbg);
      g_printerr("webrtc_peer: bus ERROR: %s (%s)\n",
                 err ? err->message : "unknown", dbg ? dbg : "");
      g_clear_error(&err);
      g_free(dbg);
      break;
    }
    case GST_MESSAGE_WARNING: {
      GError* err = nullptr;
      gchar* dbg = nullptr;
      gst_message_parse_warning(msg, &err, &dbg);
      g_printerr("webrtc_peer: bus WARNING: %s (%s)\n",
                 err ? err->message : "unknown", dbg ? dbg : "");
      g_clear_error(&err);
      g_free(dbg);
      break;
    }
    default:
      break;
  }
  return GST_BUS_PASS;
}

}  // namespace

WebRtcPeer::WebRtcPeer(GstRuntime& rt, GstElement* shared_pipeline)
    : rt_(rt),
      pipeline_(shared_pipeline),
      owns_pipeline_(shared_pipeline == nullptr) {
  rt_.invoke([this] { do_init(); });
}

WebRtcPeer::~WebRtcPeer() {
  {
    // Handlers with raw user_data stop here (see SignalCtx).
    std::lock_guard<std::mutex> lk(signal_ctx_->m);
    signal_ctx_->self = nullptr;
  }
  GstElement* retired = nullptr;
  rt_.invoke([this, &retired] {
    // Stopped off the GLib thread: a stuck teardown must not stall every
    // other peer. Every handler reaches this peer through a weak reference
    // or SignalCtx, so nothing touches it once it is gone.
    if (owns_pipeline_ && pipeline_) retired = pipeline_;
    pipeline_ = nullptr;
    webrtc_ = nullptr;
    recv_tee_ = nullptr;
    for (GList* l = pending_ice_; l; l = l->next) {
      delete static_cast<IceEntry*>(l->data);
    }
    g_list_free(pending_ice_);
    pending_ice_ = nullptr;
  });
  if (retired) rt_.retire(retired);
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

// --- video channels -----------------------------------------------------------

namespace {

// Per-appsink user data for a video channel: the peer (weak) + its callback.
// GStreamer < 1.22: webrtcbin maps a bundled incoming RTP stream to its
// m-line only through the a=ssrc lines of the remote SDP (an unknown SSRC
// falls to m-line 0 and the video is lost). It writes a=ssrc into its own
// offer/answer only from caps that have already flowed into the send pad, or
// from the transceiver's codec-preferences — so a sender whose first frame
// comes later is announced without an SSRC. Pin the payloader's SSRC and put
// it in codec-preferences: the SDP then always carries it. Newer webrtcbin
// assigns SSRCs itself; CONF_PIN_SSRC=1 forces this path for tests.
bool need_ssrc_pin() {
  static const bool need = [] {
    if (std::getenv("CONF_PIN_SSRC")) return true;
    guint major = 0, minor = 0, micro = 0, nano = 0;
    gst_version(&major, &minor, &micro, &nano);
    return major == 1 && minor < 22;
  }();
  return need;
}

void pin_video_ssrc(GstElement* pay, GstWebRTCRTPTransceiver* trans, int pt) {
  if (!need_ssrc_pin() || !pay || !trans) return;
  guint32 ssrc = 0;
  while (ssrc == 0) ssrc = g_random_int();
  g_object_set(pay, "ssrc", ssrc, nullptr);
  GstCaps* prefs = gst_caps_new_simple(
      "application/x-rtp", "media", G_TYPE_STRING, "video", "encoding-name",
      G_TYPE_STRING, "VP8", "payload", G_TYPE_INT, pt, "clock-rate",
      G_TYPE_INT, 90000, "ssrc", G_TYPE_UINT, ssrc, nullptr);
  g_object_set(trans, "codec-preferences", prefs, nullptr);
  gst_caps_unref(prefs);
}

struct ChannelSink {
  std::weak_ptr<WebRtcPeer> self;
  WebRtcPeer::VideoBufferFn fn;
  int mline = -1;
  bool first_logged = false;  // streaming thread only
};
void free_channel_sink(gpointer d, GClosure*) {
  delete static_cast<ChannelSink*>(d);
}

int vp8_bitrate(int w, int h, int fps) {
  // ~1/12 bit per pixel per frame: 640x360@20 ~ 384 kbps, 1280x720@10 ~ 768.
  long long b = static_cast<long long>(w) * h * fps / 12;
  if (b < 100000) b = 100000;
  if (b > 4000000) b = 4000000;
  return static_cast<int>(b);
}

}  // namespace

void WebRtcPeer::add_video_sender(int mline, int width, int height, int fps) {
  rt_.invoke([this, mline, width, height, fps] {
    VideoSender& vs = video_senders_[mline];
    vs.width = width;
    vs.height = height;
    vs.fps = fps;
    build_video_sender(mline, vs);  // offerer: now, in m-line order
  });
}

void WebRtcPeer::attach_video_sender(int mline, int width, int height,
                                     int fps) {
  rt_.invoke([this, mline, width, height, fps] {
    VideoSender& vs = video_senders_[mline];
    vs.width = width;
    vs.height = height;
    vs.fps = fps;
    // Built in s_on_remote_set, once the offer has created the transceiver
    // of that m-line (requesting "sink_N" earlier would create a new one that
    // the answer then maps to the first free video m-line).
    if (remote_set_ && is_answerer_) build_video_sender(mline, vs);
  });
}

void WebRtcPeer::set_video_source(int mline, const std::string& source) {
  rt_.invoke([this, mline, source] {
    auto it = video_senders_.find(mline);
    if (it == video_senders_.end()) return;
    it->second.source = source;
    if (it->second.built) apply_video_source(it->second);
  });
}

void WebRtcPeer::add_video_receive_channel(int mline, VideoBufferFn fn) {
  rt_.invoke([this, mline, fn = std::move(fn)]() mutable {
    video_receivers_[mline] = std::move(fn);
    GstCaps* caps = gst_caps_new_simple(
        "application/x-rtp", "media", G_TYPE_STRING, "video", "encoding-name",
        G_TYPE_STRING, "VP8", "payload", G_TYPE_INT, kVideoPtBase + mline,
        "clock-rate", G_TYPE_INT, 90000, nullptr);
    GstWebRTCRTPTransceiver* trans = nullptr;
    g_signal_emit_by_name(webrtc_, "add-transceiver",
                          GST_WEBRTC_RTP_TRANSCEIVER_DIRECTION_RECVONLY, caps,
                          &trans);
    gst_caps_unref(caps);
    if (trans) gst_object_unref(trans);
  });
}

GstElement* WebRtcPeer::add_encoded_video_sender(int mline, int width,
                                                 int height, int fps) {
  GstElement* appsrc = nullptr;
  rt_.invoke([&] {
    appsrc = gst_element_factory_make("appsrc", nullptr);
    GstElement* pay = gst_element_factory_make("rtpvp8pay", nullptr);
    if (!appsrc || !pay) return;
    GstCaps* caps = gst_caps_new_simple(
        "video/x-vp8", "width", G_TYPE_INT, width, "height", G_TYPE_INT,
        height, "framerate", GST_TYPE_FRACTION, fps, 1, nullptr);
    // Live, stamped on push (the frames come from another pipeline).
    g_object_set(appsrc, "caps", caps, "is-live", TRUE, "format",
                 GST_FORMAT_TIME, "do-timestamp", TRUE, "max-bytes",
                 G_GUINT64_CONSTANT(4000000), nullptr);
    gst_caps_unref(caps);
    g_object_set(pay, "pt", kVideoPtBase + mline, nullptr);
    gst_util_set_object_arg(G_OBJECT(pay), "picture-id-mode", "15-bit");
    gst_bin_add_many(GST_BIN(pipeline_), appsrc, pay, nullptr);
    gst_element_link(appsrc, pay);
    const std::string pad_name = "sink_" + std::to_string(mline);
    GstPad* wsink = gst_element_request_pad_simple(webrtc_, pad_name.c_str());
    GstPad* psrc = gst_element_get_static_pad(pay, "src");
    if (!wsink || gst_pad_link(psrc, wsink) != GST_PAD_LINK_OK)
      g_printerr("webrtc_peer: cannot link encoded video to %s\n",
                 pad_name.c_str());
    gst_object_unref(psrc);
    if (wsink) {
      GstWebRTCRTPTransceiver* trans = nullptr;
      g_object_get(wsink, "transceiver", &trans, nullptr);
      if (trans) {
        g_object_set(trans, "direction",
                     GST_WEBRTC_RTP_TRANSCEIVER_DIRECTION_SENDONLY, nullptr);
        pin_video_ssrc(pay, trans, kVideoPtBase + mline);
        gst_object_unref(trans);
      }
      gst_object_unref(wsink);
    }
    gst_element_sync_state_with_parent(pay);
    gst_element_sync_state_with_parent(appsrc);
  });
  return appsrc;
}

void WebRtcPeer::set_video_receiver(int mline, VideoBufferFn fn) {
  rt_.invoke([this, mline, fn = std::move(fn)]() mutable {
    video_receivers_[mline] = std::move(fn);
  });
}

// videoconvert ! videoscale ! videorate ! I420 WxH@fps (aspect kept, borders
// added). Returns the first element; `out` gets all of them, in order.
GstElement* WebRtcPeer::make_normalizer(const VideoSender& vs,
                                        std::vector<GstElement*>& out) {
  GstElement* conv = gst_element_factory_make("videoconvert", nullptr);
  GstElement* scale = gst_element_factory_make("videoscale", nullptr);
  GstElement* rate = gst_element_factory_make("videorate", nullptr);
  GstElement* capf = gst_element_factory_make("capsfilter", nullptr);
  if (!conv || !scale || !rate || !capf) return nullptr;
  g_object_set(scale, "add-borders", TRUE, nullptr);
  GstCaps* caps = gst_caps_new_simple(
      "video/x-raw", "format", G_TYPE_STRING, "I420", "width", G_TYPE_INT,
      vs.width, "height", G_TYPE_INT, vs.height, "framerate",
      GST_TYPE_FRACTION, vs.fps, 1, "pixel-aspect-ratio", GST_TYPE_FRACTION, 1,
      1, nullptr);
  g_object_set(capf, "caps", caps, nullptr);
  gst_caps_unref(caps);
  out = {conv, scale, rate, capf};
  return conv;
}

void WebRtcPeer::build_video_sender(int mline, VideoSender& vs) {
  if (vs.built) return;
  // Placeholder: black, live, normalized to the stream format.
  GstElement* black = gst_element_factory_make("videotestsrc", nullptr);
  GstElement* selector = gst_element_factory_make("input-selector", nullptr);
  GstElement* enc = gst_element_factory_make("vp8enc", nullptr);
  GstElement* pay = gst_element_factory_make("rtpvp8pay", nullptr);
  std::vector<GstElement*> norm;
  GstElement* norm_head = make_normalizer(vs, norm);
  if (!black || !selector || !enc || !pay || !norm_head) {
    g_printerr("webrtc_peer: cannot create video sender (VP8 plugins?)\n");
    return;
  }
  gst_util_set_object_arg(G_OBJECT(black), "pattern", "black");
  g_object_set(black, "is-live", TRUE, nullptr);
  // Live sources must not wait for each other at the selector.
  g_object_set(selector, "sync-streams", FALSE, nullptr);

  // Real-time VP8: constant bitrate, keyframe every 2 s (new viewers and
  // packet loss recover quickly), error resilient.
  g_object_set(enc, "deadline", G_GINT64_CONSTANT(1), "cpu-used", 8,
               "target-bitrate", vp8_bitrate(vs.width, vs.height, vs.fps),
               "keyframe-max-dist", vs.fps * 2, "threads", 2, nullptr);
  gst_util_set_object_arg(G_OBJECT(enc), "end-usage", "cbr");
  gst_util_set_object_arg(G_OBJECT(enc), "error-resilient", "default");
  g_object_set(pay, "pt", kVideoPtBase + mline, nullptr);
  gst_util_set_object_arg(G_OBJECT(pay), "picture-id-mode", "15-bit");

  gst_bin_add_many(GST_BIN(pipeline_), black, selector, enc, pay, nullptr);
  for (GstElement* e : norm) gst_bin_add(GST_BIN(pipeline_), e);
  gst_element_link(black, norm.front());
  for (std::size_t i = 0; i + 1 < norm.size(); ++i)
    gst_element_link(norm[i], norm[i + 1]);
  vs.placeholder_pad = gst_element_request_pad_simple(selector, "sink_%u");
  GstPad* nsrc = gst_element_get_static_pad(norm.back(), "src");
  gst_pad_link(nsrc, vs.placeholder_pad);
  gst_object_unref(nsrc);
  g_object_set(selector, "active-pad", vs.placeholder_pad, nullptr);
  gst_element_link_many(selector, enc, pay, nullptr);

  // Answerer: the offer created this m-line's transceiver as recvonly, and
  // webrtcbin refuses a send pad for a recvonly transceiver. Make it
  // sendonly first.
  if (is_answerer_) {
    GArray* all = nullptr;
    g_signal_emit_by_name(webrtc_, "get-transceivers", &all);
    for (guint i = 0; all && i < all->len; ++i) {
      auto* t = g_array_index(all, GstWebRTCRTPTransceiver*, i);
      guint idx = G_MAXUINT;
      g_object_get(t, "mlineindex", &idx, nullptr);
      if (static_cast<int>(idx) == mline)
        g_object_set(t, "direction",
                     GST_WEBRTC_RTP_TRANSCEIVER_DIRECTION_SENDONLY, nullptr);
    }
    if (all) g_array_unref(all);
  }

  // The send pad of exactly this m-line.
  const std::string pad_name = "sink_" + std::to_string(mline);
  GstPad* wsink = gst_element_request_pad_simple(webrtc_, pad_name.c_str());
  GstPad* psrc = gst_element_get_static_pad(pay, "src");
  if (!wsink || gst_pad_link(psrc, wsink) != GST_PAD_LINK_OK)
    g_printerr("webrtc_peer: cannot link video sender to %s\n",
               pad_name.c_str());
  gst_object_unref(psrc);
  if (wsink) {
    GstWebRTCRTPTransceiver* trans = nullptr;
    g_object_get(wsink, "transceiver", &trans, nullptr);
    if (trans) {
      // Send only: what we receive comes on other m-lines.
      g_object_set(trans, "direction",
                   GST_WEBRTC_RTP_TRANSCEIVER_DIRECTION_SENDONLY, nullptr);
      pin_video_ssrc(pay, trans, kVideoPtBase + mline);
      gst_object_unref(trans);
    }
    gst_object_unref(wsink);
  }

  for (GstElement* e : {black, selector, enc, pay})
    gst_element_sync_state_with_parent(e);
  for (GstElement* e : norm) gst_element_sync_state_with_parent(e);
  vs.selector = selector;
  vs.built = true;
  if (!vs.source.empty()) apply_video_source(vs);
}

void WebRtcPeer::remove_source_branch(VideoSender& vs) {
  if (vs.source_branch.empty()) return;
  g_object_set(vs.selector, "active-pad", vs.placeholder_pad, nullptr);
  // Stop the live source first (no more pushes), then unlink and drop all.
  for (GstElement* e : vs.source_branch) gst_element_set_state(e, GST_STATE_NULL);
  GstPad* last_src =
      gst_element_get_static_pad(vs.source_branch.back(), "src");
  if (last_src && vs.source_pad) gst_pad_unlink(last_src, vs.source_pad);
  if (last_src) gst_object_unref(last_src);
  for (GstElement* e : vs.source_branch) gst_bin_remove(GST_BIN(pipeline_), e);
  vs.source_branch.clear();
  if (vs.source_pad) {
    gst_element_release_request_pad(vs.selector, vs.source_pad);
    gst_object_unref(vs.source_pad);
    vs.source_pad = nullptr;
  }
}

namespace {

// decodebin "pad-added": link the decoded video to the normalizer.
void link_decoded(GstElement*, GstPad* pad, gpointer head) {
  GstCaps* caps = gst_pad_get_current_caps(pad);
  if (!caps) caps = gst_pad_query_caps(pad, nullptr);
  const bool video =
      caps && g_str_has_prefix(
                  gst_structure_get_name(gst_caps_get_structure(caps, 0)),
                  "video/");
  if (caps) gst_caps_unref(caps);
  if (!video) return;
  GstPad* sink = gst_element_get_static_pad(GST_ELEMENT(head), "sink");
  if (!gst_pad_is_linked(sink) && gst_pad_link(pad, sink) != GST_PAD_LINK_OK)
    g_printerr("webrtc_peer: cannot link decoded video source\n");
  gst_object_unref(sink);
}

struct RtpCodec {
  const char* name;      // in the source string
  const char* encoding;  // RTP encoding-name
  const char* depay;
  const char* parse;     // optional parser before decodebin
  int payload;           // default payload type
};
constexpr RtpCodec kRtpCodecs[] = {
    {"h264", "H264", "rtph264depay", "h264parse", 96},
    {"vp8", "VP8", "rtpvp8depay", nullptr, 96},
    {"jpeg", "JPEG", "rtpjpegdepay", nullptr, 26},
};

const RtpCodec* find_rtp_codec(const std::string& n) {
  for (const auto& c : kRtpCodecs)
    if (n == c.name) return &c;
  return nullptr;
}

// "rtp:PORT[:CODEC]" -> port, codec. False if malformed.
bool parse_rtp_source(const std::string& s, int& port, const RtpCodec*& codec) {
  if (s.rfind("rtp:", 0) != 0) return false;
  std::string rest = s.substr(4);
  std::string codec_name = "h264";
  if (std::size_t c = rest.find(':'); c != std::string::npos) {
    codec_name = rest.substr(c + 1);
    rest = rest.substr(0, c);
  }
  if (rest.empty() || rest.size() > 5 ||
      rest.find_first_not_of("0123456789") != std::string::npos)
    return false;
  port = std::stoi(rest);
  codec = find_rtp_codec(codec_name);
  return port >= 1 && port <= 65535 && codec;
}

// Platform elements. A device name given in the settings is the platform's
// own identifier: a PulseAudio name on Linux, a WASAPI device id on Windows.
const char* audio_capture_factory() {
#ifdef _WIN32
  return "wasapi2src";
#else
  return "pulsesrc";
#endif
}

const char* audio_playback_factory() {
#ifdef _WIN32
  return "wasapi2sink";
#else
  return "pulsesink";
#endif
}

// The whole primary screen, with the mouse pointer.
GstElement* make_screen_source() {
#ifdef _WIN32
  GstElement* src = gst_element_factory_make("d3d11screencapturesrc", nullptr);
  if (src) g_object_set(src, "show-cursor", TRUE, nullptr);
  return src;
#else
  // Wayland has no X11 root window to capture: go through the desktop portal.
  if (is_wayland_session()) {
    if (GstElement* src = make_wayland_screen_source()) return src;
    // Fall back to ximagesrc (an XWayland desktop shows X11 windows only).
  }
  GstElement* src = gst_element_factory_make("ximagesrc", nullptr);
  if (src)
    g_object_set(src, "use-damage", FALSE, "show-pointer", TRUE, nullptr);
  return src;
#endif
}

}  // namespace

bool WebRtcPeer::is_valid_video_source(const std::string& s) {
  if (s.empty() || s == "screen" || s == "test" || s.rfind("test:", 0) == 0)
    return true;
  if (s.rfind("v4l2:/dev/", 0) == 0 && s.size() > 10) return true;
  // Media Foundation camera (Windows): its device path, e.g.
  // \\?\usb#vid_046d&pid_0825#...#{e5323777-...}\global
  if (s.rfind("mf:", 0) == 0 && s.size() > 3) {
    for (unsigned char c : s)
      if (c < 0x20) return false;
    return true;
  }
  int port = 0;
  const RtpCodec* codec = nullptr;
  return parse_rtp_source(s, port, codec);
}

void WebRtcPeer::apply_video_source(VideoSender& vs) {
  remove_source_branch(vs);
  if (vs.source.empty()) return;  // placeholder

  // capture: statically linked elements; `dynamic` = ends in decodebin,
  // whose video pad is linked to the normalizer when it appears.
  std::vector<GstElement*> capture;
  bool dynamic = false;
  auto make = [&](const char* factory) {
    GstElement* e = gst_element_factory_make(factory, nullptr);
    if (e) capture.push_back(e);
    return e;
  };
  bool ok = true;
  const std::string& s = vs.source;
  int port = 0;
  const RtpCodec* codec = nullptr;
  if (s == "screen") {
    GstElement* src = make_screen_source();
    if ((ok = src)) capture.push_back(src);
  } else if (s == "test" || s.rfind("test:", 0) == 0) {
    GstElement* src = make("videotestsrc");
    if ((ok = src)) {
      gst_util_set_object_arg(G_OBJECT(src), "pattern",
                              s == "test" ? "smpte" : s.substr(5).c_str());
      g_object_set(src, "is-live", TRUE, nullptr);
    }
  } else if (s.rfind("v4l2:", 0) == 0) {
    // Built-in / USB camera; decodebin handles MJPEG, YUYV, H.264, ...
    GstElement* src = make("v4l2src");
    ok = src && make("decodebin");
    if (ok) g_object_set(src, "device", s.substr(5).c_str(), nullptr);
    dynamic = true;
  } else if (s.rfind("mf:", 0) == 0) {
    // Windows camera (Media Foundation); decodebin as for V4L2 (MJPEG, ...).
    GstElement* src = make("mfvideosrc");
    ok = src && make("decodebin");
    if (ok) g_object_set(src, "device-path", s.substr(3).c_str(), nullptr);
    dynamic = true;
  } else if (parse_rtp_source(s, port, codec)) {
    // Plain RTP over UDP (e.g. an IP camera or ffmpeg/OBS sending to us).
    GstElement* src = make("udpsrc");
    GstElement* jb = make("rtpjitterbuffer");
    GstElement* depay = make(codec->depay);
    ok = src && jb && depay && (!codec->parse || make(codec->parse)) &&
         make("decodebin");
    if (ok) {
      GstCaps* caps = gst_caps_new_simple(
          "application/x-rtp", "media", G_TYPE_STRING, "video", "clock-rate",
          G_TYPE_INT, 90000, "encoding-name", G_TYPE_STRING, codec->encoding,
          "payload", G_TYPE_INT, codec->payload, nullptr);
      g_object_set(src, "port", port, "caps", caps, nullptr);
      gst_caps_unref(caps);
      g_object_set(jb, "latency", 200u, nullptr);
    }
    dynamic = true;
  } else {
    ok = false;
  }

  std::vector<GstElement*> norm;
  if (!ok || !make_normalizer(vs, norm)) {
    g_printerr("webrtc_peer: cannot create video source '%s'\n", s.c_str());
    for (GstElement* e : capture) gst_object_unref(e);
    for (GstElement* e : norm) gst_object_unref(e);
    return;
  }
  vs.source_branch = capture;
  vs.source_branch.insert(vs.source_branch.end(), norm.begin(), norm.end());
  for (GstElement* e : vs.source_branch) gst_bin_add(GST_BIN(pipeline_), e);
  for (std::size_t i = 0; i + 1 < capture.size(); ++i)
    gst_element_link(capture[i], capture[i + 1]);
  if (dynamic)
    g_signal_connect(capture.back(), "pad-added", G_CALLBACK(link_decoded),
                     norm.front());
  else
    gst_element_link(capture.back(), norm.front());
  for (std::size_t i = 0; i + 1 < norm.size(); ++i)
    gst_element_link(norm[i], norm[i + 1]);
  vs.source_pad = gst_element_request_pad_simple(vs.selector, "sink_%u");
  GstPad* last = gst_element_get_static_pad(norm.back(), "src");
  gst_pad_link(last, vs.source_pad);
  gst_object_unref(last);
  for (GstElement* e : vs.source_branch) gst_element_sync_state_with_parent(e);
  g_object_set(vs.selector, "active-pad", vs.source_pad, nullptr);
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
    GstBus* bus = gst_pipeline_get_bus(GST_PIPELINE(pipeline_));
    gst_bus_set_sync_handler(bus, s_bus_sync_handler, nullptr, nullptr);
    gst_object_unref(bus);
  }
  webrtc_ = gst_element_factory_make("webrtcbin", nullptr);
  // A browser's WebRTC audio clock drifts slightly vs. GStreamer's; give the
  // jitter buffers more latency so the drift does not chop the audio (the
  // default 200 ms is not enough for Chrome/Firefox).
  g_object_set(webrtc_, "latency", 500u, nullptr);
  gst_bin_add(GST_BIN(pipeline_), webrtc_);
  gst_element_sync_state_with_parent(webrtc_);

  signal_ctx_->self = this;
  auto connect = [this](const char* signal, GCallback cb) {
    g_signal_connect_data(webrtc_, signal, cb,
                          new std::shared_ptr<SignalCtx>(signal_ctx_),
                          free_signal_ctx, GConnectFlags(0));
  };
  connect("on-negotiation-needed", G_CALLBACK(s_on_negotiation_needed));
  connect("on-ice-candidate", G_CALLBACK(s_on_ice_candidate));
  connect("pad-added", G_CALLBACK(s_on_pad_added));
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
  // A specific device (PulseAudio source on Linux, WASAPI device id on
  // Windows); otherwise the system default (autoaudiosrc), then the platform
  // source with its default device.
  GstElement* src = nullptr;
  if (!device.empty()) {
    src = gst_element_factory_make(audio_capture_factory(), nullptr);
    if (src) g_object_set(src, "device", device.c_str(), nullptr);
  } else {
    src = gst_element_factory_make("autoaudiosrc", nullptr);
    if (!src) src = gst_element_factory_make(audio_capture_factory(), nullptr);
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
    src = make_screen_source();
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
  const gchar* media_str = gst_structure_get_string(s, "media");
  const std::string media_s = media_str ? media_str : "";
  const gchar* media = media_s.empty() ? nullptr : media_s.c_str();
  gint payload = -1;
  gst_structure_get_int(s, "payload", &payload);
  gst_caps_unref(caps);

  // SFU relay source: hand the raw RTP pad to the caller instead of decoding.
  if (on_rtp_pad_) {
    on_rtp_pad_(pad, media ? media : "");
    return;
  }

  if (media && g_strcmp0(media, "audio") == 0) {
    do_on_audio_pad(pad);
  } else if (media && g_strcmp0(media, "video") == 0) {
    // A registered channel for this m-line gets its own decoder + callback.
    GstWebRTCRTPTransceiver* trans = nullptr;
    g_object_get(pad, "transceiver", &trans, nullptr);
    guint mline = G_MAXUINT;
    if (trans) {
      g_object_get(trans, "mlineindex", &mline, nullptr);
      gst_object_unref(trans);
    }
    // Fallback: the payload type encodes the m-line (kVideoPtBase + m-line;
    // the server always offers, the answer keeps its PTs). Older webrtcbin
    // (1.20) can report no or another m-line for transceivers it created
    // itself from the offer, which used to send the stream to a fakesink.
    int target = static_cast<int>(mline);
    if (video_receivers_.find(target) == video_receivers_.end() &&
        payload >= kVideoPtBase) {
      const int by_pt = payload - kVideoPtBase;
      if (video_receivers_.count(by_pt)) target = by_pt;
    }
    auto it = video_receivers_.find(target);
    g_printerr("webrtc_peer: incoming video %s: transceiver m-line %d, pt %d"
               " -> %s\n",
               GST_PAD_NAME(pad), mline == G_MAXUINT ? -1 : static_cast<int>(mline),
               payload,
               it != video_receivers_.end()
                   ? ("channel " + std::to_string(target)).c_str()
                   : "not used (discarded)");
    if (it != video_receivers_.end())
      do_on_channel_video_pad(pad, target, it->second);
    else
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
      sink = gst_element_factory_make(audio_playback_factory(), nullptr);
      if (sink) g_object_set(sink, "device", speaker_device_.c_str(), nullptr);
    } else {
#ifdef _WIN32
      // wasapi2sink handles the default device directly; autoaudiosink may
      // select a deprecated/broken sink on Windows.
      sink = gst_element_factory_make(audio_playback_factory(), nullptr);
      if (!sink) sink = gst_element_factory_make("autoaudiosink", nullptr);
#else
      sink = gst_element_factory_make("autoaudiosink", nullptr);
      if (!sink) sink = gst_element_factory_make(audio_playback_factory(), nullptr);
#endif
    }
    if (sink) {
      gst_bin_add(GST_BIN(pipeline_), sink);
      gst_element_sync_state_with_parent(sink);

      // The tee links to this element's "sink" pad (the probe when echo
      // cancellation is on, otherwise the converter before the sink).
      GstElement* head = sink;

      // The decoded stream is 48 kHz S16LE mono; convert to the sink's
      // preferred format (a WASAPI sink mixes to stereo/float and does not
      // take the mono stream, so without this the caps negotiation fails and
      // nothing plays). PulseAudio accepts the mono stream directly.
      if (GstElement* pconv = gst_element_factory_make("audioconvert", nullptr)) {
        if (GstElement* presample = gst_element_factory_make("audioresample", nullptr)) {
          gst_bin_add_many(GST_BIN(pipeline_), pconv, presample, nullptr);
          gst_element_link_many(pconv, presample, sink, nullptr);
          gst_element_sync_state_with_parent(pconv);
          gst_element_sync_state_with_parent(presample);
          head = pconv;
        }
      }

      if (echo_cancel_enabled_ && echo_probe_) {
        // Link the pre-created probe into the playback path (probe.src -> conv).
        GstPad* psrc = gst_element_get_static_pad(echo_probe_, "src");
        GstPad* hsink = gst_element_get_static_pad(head, "sink");
        gst_pad_link(psrc, hsink);
        gst_object_unref(hsink);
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
  if (!on_video_buffer_) {
    // Nobody wants this video: terminate it without decoding. Leaving the pad
    // unlinked returns NOT_LINKED into the shared (bundled) transport, which
    // can stop the audio on the same connection too.
    GstElement* sink = gst_element_factory_make("fakesink", nullptr);
    g_object_set(sink, "sync", FALSE, "async", FALSE, nullptr);
    gst_bin_add(GST_BIN(pipeline_), sink);
    GstPad* sinkpad = gst_element_get_static_pad(sink, "sink");
    gst_pad_link(pad, sinkpad);
    gst_object_unref(sinkpad);
    gst_element_sync_state_with_parent(sink);
    return;
  }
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

void WebRtcPeer::do_on_channel_video_pad(GstPad* pad, int mline,
                                         VideoBufferFn fn) {
  GstElement* depay = gst_element_factory_make("rtpvp8depay", nullptr);
  GstElement* dec = gst_element_factory_make("vp8dec", nullptr);
  GstElement* conv = gst_element_factory_make("videoconvert", nullptr);
  GstElement* sink = gst_element_factory_make("appsink", nullptr);
  if (!depay || !dec || !conv || !sink) {
    g_printerr("webrtc_peer: failed to create video channel receive chain\n");
    return;
  }
  GstCaps* caps = gst_caps_new_simple("video/x-raw", "format", G_TYPE_STRING,
                                      "I420", nullptr);
  g_object_set(sink, "emit-signals", TRUE, "sync", FALSE, "caps", caps,
               "max-buffers", 2, "drop", TRUE, nullptr);
  gst_caps_unref(caps);
  g_signal_connect_data(sink, "new-sample",
                        G_CALLBACK(s_on_channel_video_sample),
                        new ChannelSink{weak_from_this(), std::move(fn), mline},
                        free_channel_sink, GConnectFlags(0));
  gst_bin_add_many(GST_BIN(pipeline_), depay, dec, conv, sink, nullptr);
  gst_element_link_many(depay, dec, conv, sink, nullptr);
  GstPad* sinkpad = gst_element_get_static_pad(depay, "sink");
  if (gst_pad_link(pad, sinkpad) != GST_PAD_LINK_OK)
    g_printerr("webrtc_peer: failed to link incoming video channel\n");
  gst_object_unref(sinkpad);
  for (GstElement* e : {depay, dec, conv, sink})
    gst_element_sync_state_with_parent(e);
}

/* --- static signal / promise handlers ------------------------------------ */

void WebRtcPeer::s_on_negotiation_needed(GstElement*, gpointer data) {
  SignalCtx& ctx = **static_cast<std::shared_ptr<SignalCtx>*>(data);
  std::lock_guard<std::mutex> lk(ctx.m);
  WebRtcPeer* self = ctx.self;
  if (!self) return;
  self->negotiation_needed_ = true;
  if (self->is_offerer_ && !self->offer_created_) {
    self->offer_created_ = true;
    self->do_create_offer();
  }
}

void WebRtcPeer::s_on_ice_candidate(GstElement*, guint mline, gchar* candidate,
                                    gpointer data) {
  SignalCtx& ctx = **static_cast<std::shared_ptr<SignalCtx>*>(data);
  std::lock_guard<std::mutex> lk(ctx.m);
  WebRtcPeer* self = ctx.self;
  if (!self) return;
  if (self->on_ice_)
    self->on_ice_(static_cast<int>(mline), candidate ? candidate : "");
}

void WebRtcPeer::s_on_pad_added(GstElement*, GstPad* pad, gpointer data) {
  SignalCtx& ctx = **static_cast<std::shared_ptr<SignalCtx>*>(data);
  std::lock_guard<std::mutex> lk(ctx.m);
  WebRtcPeer* self = ctx.self;
  if (!self) return;
  self->do_on_pad_added(pad);
}

void WebRtcPeer::s_on_offer_created(GstPromise* promise, gpointer data) {
  CallbackRef self(static_cast<WeakSelf*>(data)->lock());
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
  CallbackRef self(static_cast<WeakSelf*>(data)->lock());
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
  CallbackRef self(static_cast<WeakSelf*>(data)->lock());
  gst_promise_unref(promise);  // frees the weak_ptr via the notify
  if (!self) return;

  self->remote_set_ = true;
  self->flush_pending_ice();

  if (self->is_answerer_) {
    // Attach our video senders to the offered m-lines before answering, so
    // the answer sends on them.
    for (auto& [mline, vs] : self->video_senders_)
      self->build_video_sender(mline, vs);
    GstPromise* p = gst_promise_new_with_change_func(
        s_on_answer_created, make_weak(self.get()), free_weak);
    g_signal_emit_by_name(self->webrtc_, "create-answer", nullptr, p);
  }
}

GstFlowReturn WebRtcPeer::s_on_new_sample(GstElement* sink, gpointer data) {
  CallbackRef self(static_cast<WeakSelf*>(data)->lock());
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

GstFlowReturn WebRtcPeer::s_on_channel_video_sample(GstElement* sink,
                                                    gpointer data) {
  auto* cs = static_cast<ChannelSink*>(data);
  CallbackRef self(cs->self.lock());
  if (!self) return GST_FLOW_OK;
  GstSample* sample = gst_app_sink_pull_sample(GST_APP_SINK(sink));
  if (sample) {
    if (!cs->first_logged) {
      cs->first_logged = true;
      int w = 0, h = 0;
      if (GstCaps* c = gst_sample_get_caps(sample)) {
        const GstStructure* st = gst_caps_get_structure(c, 0);
        gst_structure_get_int(st, "width", &w);
        gst_structure_get_int(st, "height", &h);
      }
      g_printerr("webrtc_peer: first decoded frame on video channel %d (%dx%d)\n",
                 cs->mline, w, h);
    }
    if (cs->fn) cs->fn(sample);
    gst_sample_unref(sample);
  }
  return GST_FLOW_OK;
}

GstFlowReturn WebRtcPeer::s_on_new_video_sample(GstElement* sink, gpointer data) {
  CallbackRef self(static_cast<WeakSelf*>(data)->lock());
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
