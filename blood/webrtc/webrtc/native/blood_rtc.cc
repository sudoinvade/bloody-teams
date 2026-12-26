// See blood_rtc.h for the contract.
//
// Lock rule: calls into WebRTC may block until the signaling thread is free, and
// the signaling thread takes our locks in its callbacks. So no lock of ours is
// ever held while calling into WebRTC.

#include "blood_rtc.h"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "api/audio/builtin_audio_processing_builder.h"
#include "api/audio/create_audio_device_module.h"
#include "api/audio_codecs/builtin_audio_decoder_factory.h"
#include "api/audio_codecs/builtin_audio_encoder_factory.h"
#include "api/audio_options.h"
#include "api/create_modular_peer_connection_factory.h"
#include "api/data_channel_interface.h"
#include "api/enable_media.h"
#include "api/environment/environment_factory.h"
#include "api/jsep.h"
#include "api/make_ref_counted.h"
#include "api/media_stream_interface.h"
#include "api/peer_connection_interface.h"
#include "api/set_local_description_observer_interface.h"
#include "api/set_remote_description_observer_interface.h"
#include "api/stats/rtc_stats_collector_callback.h"
#include "api/stats/rtc_stats_report.h"
#include "api/task_queue/task_queue_base.h"
#include "modules/audio_device/include/audio_device_default.h"
#include "rtc_base/logging.h"
#include "rtc_base/ssl_adapter.h"
#include "rtc_base/task_utils/repeating_task.h"
#include "rtc_base/thread.h"

namespace {

using webrtc::scoped_refptr;
using PC = webrtc::PeerConnectionInterface;

constexpr auto kCallTimeout = std::chrono::seconds(20);
constexpr size_t kMaxQueuedMessageBytes = 64u * 1024u * 1024u;
constexpr size_t kMaxQueuedMessages = 65536;
constexpr size_t kMaxAudioFrames = 100;  // one second of 10 ms frames
constexpr int kPlayoutRate = 48000;
constexpr size_t kPlayoutChannels = 2;

std::string Str(const uint8_t* p, size_t n) {
  return n == 0 ? std::string() : std::string(reinterpret_cast<const char*>(p), n);
}

// Returns how much fitted.
size_t CopyOut(absl::string_view s, uint8_t* out, size_t cap) {
  const size_t n = std::min(s.size(), cap);
  if (n > 0) memcpy(out, s.data(), n);
  return n;
}

// ---------------------------------------------------------------- audio out

// An audio source fed by the program. The queue is drained by a clock, so the
// caller may write whole seconds at once and need not keep time itself.
class PushSource : public webrtc::AudioSourceInterface {
 public:
  PushSource(int rate, size_t channels) : rate_(rate), channels_(channels) {
    frame_.resize(static_cast<size_t>(rate / 100) * channels);
  }

  size_t Write(const int16_t* pcm, size_t len) {
    std::lock_guard<std::mutex> lock(mu_);
    const size_t cap = static_cast<size_t>(rate_) * channels_;  // one second
    size_t n = std::min(len, cap - std::min(cap, queue_.size()));
    n -= n % channels_;
    queue_.insert(queue_.end(), pcm, pcm + n);
    return n;
  }

  size_t Queued() {
    std::lock_guard<std::mutex> lock(mu_);
    return queue_.size();
  }

  size_t channels() const { return channels_; }

  // Every 10 ms. Silence is sent when nothing is queued, so that the other side
  // hears a pause and not a broken stream.
  void Tick() {
    {
      std::lock_guard<std::mutex> lock(mu_);
      const size_t n = std::min(queue_.size(), frame_.size());
      std::copy_n(queue_.begin(), n, frame_.begin());
      std::fill(frame_.begin() + n, frame_.end(), 0);
      queue_.erase(queue_.begin(), queue_.begin() + n);
    }
    std::lock_guard<std::mutex> lock(sinks_mu_);
    for (auto* sink : sinks_) {
      sink->OnData(frame_.data(), 16, rate_, channels_, frame_.size() / channels_);
    }
  }

  void AddSink(webrtc::AudioTrackSinkInterface* sink) override {
    std::lock_guard<std::mutex> lock(sinks_mu_);
    sinks_.push_back(sink);
  }
  void RemoveSink(webrtc::AudioTrackSinkInterface* sink) override {
    std::lock_guard<std::mutex> lock(sinks_mu_);
    sinks_.erase(std::remove(sinks_.begin(), sinks_.end(), sink), sinks_.end());
  }
  const webrtc::AudioOptions options() const override {
    // The samples come from the program, not from a microphone in a room.
    webrtc::AudioOptions options;
    options.echo_cancellation = false;
    options.noise_suppression = false;
    options.auto_gain_control = false;
    options.highpass_filter = false;
    return options;
  }
  SourceState state() const override { return kLive; }
  bool remote() const override { return false; }
  // Otherwise WebRTC would mix the microphone into this track.
  bool is_external_source() const override { return true; }
  void RegisterObserver(webrtc::ObserverInterface*) override {}
  void UnregisterObserver(webrtc::ObserverInterface*) override {}

 private:
  const int rate_;
  const size_t channels_;
  std::mutex mu_;
  std::deque<int16_t> queue_;
  std::vector<int16_t> frame_;  // clock thread only
  std::mutex sinks_mu_;
  std::vector<webrtc::AudioTrackSinkInterface*> sinks_;
};

// ----------------------------------------------------------------- audio in

class PullSink : public webrtc::AudioTrackSinkInterface {
 public:
  void OnData(const void* data, int bits, int rate, size_t channels, size_t frames) override {
    if (bits != 16) return;
    const auto* pcm = static_cast<const int16_t*>(data);
    {
      std::lock_guard<std::mutex> lock(mu_);
      if (frames_.size() == kMaxAudioFrames) {
        frames_.pop_front();
        ++dropped_;
      }
      frames_.push_back({static_cast<uint32_t>(rate), static_cast<uint32_t>(channels),
                         std::vector<int16_t>(pcm, pcm + channels * frames)});
    }
    cv_.notify_one();
  }

  int32_t Read(uint32_t timeout_ms, int16_t* out, size_t cap, brtc_audio_info* info) {
    std::unique_lock<std::mutex> lock(mu_);
    if (!cv_.wait_for(lock, std::chrono::milliseconds(timeout_ms),
                      [this] { return !frames_.empty(); })) {
      return 0;
    }
    const Frame& f = frames_.front();
    *info = {f.rate, f.channels, static_cast<uint32_t>(f.pcm.size()), dropped_};
    if (f.pcm.size() > cap) return BRTC_ERR_BUF_TOO_SMALL;
    std::copy(f.pcm.begin(), f.pcm.end(), out);
    frames_.pop_front();
    dropped_ = 0;
    return 1;
  }

 private:
  struct Frame {
    uint32_t rate;
    uint32_t channels;
    std::vector<int16_t> pcm;
  };
  std::mutex mu_;
  std::condition_variable cv_;
  std::deque<Frame> frames_;
  uint32_t dropped_ = 0;
};

// -------------------------------------------------------------------- clock

// Calls back every 10 ms on a thread of its own.
class Clock {
 public:
  Clock(const webrtc::Environment& env, const char* name, std::function<void()> tick)
      : tick_(std::move(tick)),
        queue_(env.task_queue_factory().CreateTaskQueue(
            name, webrtc::TaskQueueFactory::Priority::HIGH)) {
    webrtc::RepeatingTaskHandle::Start(
        queue_.get(),
        [this] {
          tick_();
          return webrtc::TimeDelta::Millis(10);
        },
        webrtc::TaskQueueBase::DelayPrecision::kHigh);
  }

 private:
  const std::function<void()> tick_;
  // Last, so that it goes first: its destructor waits for a running tick.
  std::unique_ptr<webrtc::TaskQueueBase, webrtc::TaskQueueDeleter> queue_;
};

// Drives every push source.
class Sources {
 public:
  explicit Sources(const webrtc::Environment& env)
      : clock_(env, "blood_rtc_push", [this] { Tick(); }) {}

  void Add(scoped_refptr<PushSource> source) {
    std::lock_guard<std::mutex> lock(mu_);
    sources_.push_back(std::move(source));
  }
  void Remove(const PushSource* source) {
    std::lock_guard<std::mutex> lock(mu_);
    std::erase_if(sources_, [&](const auto& s) { return s.get() == source; });
  }

 private:
  void Tick() {
    std::vector<scoped_refptr<PushSource>> sources;
    {
      std::lock_guard<std::mutex> lock(mu_);
      sources = sources_;
    }
    for (auto& s : sources) s->Tick();
  }

  std::mutex mu_;
  std::vector<scoped_refptr<PushSource>> sources_;
  Clock clock_;
};

// ------------------------------------------------------------ sound devices

// Stands in for a sound card: asks WebRTC for 10 ms of sound every 10 ms, which
// is what makes it decode and hand out what the remote side sends.
class ProgramDevice
    : public webrtc::webrtc_impl::AudioDeviceModuleDefault<webrtc::AudioDeviceModule> {
 public:
  explicit ProgramDevice(const webrtc::Environment& env)
      : clock_(env, "blood_rtc_play", [this] { Tick(); }) {}

  int32_t RegisterAudioCallback(webrtc::AudioTransport* transport) override {
    std::lock_guard<std::mutex> lock(mu_);
    transport_ = transport;
    return 0;
  }
  int32_t StartPlayout() override { return SetPlaying(true); }
  int32_t StopPlayout() override { return SetPlaying(false); }
  bool Playing() const override {
    std::lock_guard<std::mutex> lock(mu_);
    return playing_;
  }
  int32_t PlayoutIsAvailable(bool* available) override {
    *available = true;
    return 0;
  }
  int32_t StereoPlayoutIsAvailable(bool* available) const override {
    *available = true;
    return 0;
  }

 private:
  int32_t SetPlaying(bool on) {
    std::lock_guard<std::mutex> lock(mu_);
    playing_ = on;
    return 0;
  }
  void Tick() {
    std::lock_guard<std::mutex> lock(mu_);
    if (!playing_ || !transport_) return;
    int16_t buf[kPlayoutRate / 100 * kPlayoutChannels];
    size_t got = 0;
    int64_t elapsed = -1, ntp = -1;
    transport_->NeedMorePlayData(kPlayoutRate / 100, kPlayoutChannels * sizeof(int16_t),
                                 kPlayoutChannels, kPlayoutRate, buf, got, &elapsed, &ntp);
  }

  mutable std::mutex mu_;
  webrtc::AudioTransport* transport_ = nullptr;
  bool playing_ = false;
  Clock clock_;
};

// ------------------------------------------------------------------ factory

struct Factory {
  std::unique_ptr<webrtc::Thread> network;
  std::unique_ptr<webrtc::Thread> worker;
  std::unique_ptr<webrtc::Thread> signaling;
  std::unique_ptr<Sources> sources;
  scoped_refptr<webrtc::AudioDeviceModule> device;  // worker thread only
  scoped_refptr<webrtc::PeerConnectionFactoryInterface> pcf;
  bool system_sound = false;

  // Returns what went wrong, or nothing.
  std::string Init(bool loopback, bool system) {
    // WebRTC logs every step to stderr by default, ICE passwords included.
    webrtc::LogMessage::SetLogToStderr(false);
    webrtc::LogMessage::LogToDebug(webrtc::LS_NONE);
    static const bool ssl = webrtc::InitializeSSL();
    if (!ssl) return "could not start BoringSSL";

    network = webrtc::Thread::CreateWithSocketServer();
    worker = webrtc::Thread::Create();
    signaling = webrtc::Thread::Create();
    network->SetName("blood_rtc_net", nullptr);
    worker->SetName("blood_rtc_work", nullptr);
    signaling->SetName("blood_rtc_sig", nullptr);
    if (!network->Start() || !worker->Start() || !signaling->Start()) {
      return "could not start WebRTC's threads";
    }

    const webrtc::Environment env = webrtc::CreateEnvironment();
    system_sound = system;
    const bool device_ok = worker->BlockingCall([&] {
      if (!system) {
        device = webrtc::make_ref_counted<ProgramDevice>(env);
        return true;
      }
      device = webrtc::CreateAudioDeviceModule(env, webrtc::AudioDeviceModule::kPlatformDefaultAudio);
      return device && device->Init() == 0;
    });
    if (!device_ok) return "no sound system found";

    webrtc::PeerConnectionFactoryDependencies deps;
    deps.network_thread = network.get();
    deps.worker_thread = worker.get();
    deps.signaling_thread = signaling.get();
    deps.socket_factory = network->socketserver();
    deps.env = env;
    deps.adm = device;
    deps.audio_encoder_factory = webrtc::CreateBuiltinAudioEncoderFactory();
    deps.audio_decoder_factory = webrtc::CreateBuiltinAudioDecoderFactory();
    if (system) {
      deps.audio_processing_builder = std::make_unique<webrtc::BuiltinAudioProcessingBuilder>();
    }
    webrtc::EnableMedia(deps);
    pcf = webrtc::CreateModularPeerConnectionFactory(std::move(deps));
    if (!pcf) return "could not start WebRTC";
    sources = std::make_unique<Sources>(env);

    if (loopback) {
      webrtc::PeerConnectionFactoryInterface::Options options;
      options.network_ignore_mask = 0;
      pcf->SetOptions(options);
    }
    return "";
  }

  ~Factory() {
    sources = nullptr;
    pcf = nullptr;
    if (device) worker->BlockingCall([this] { device = nullptr; });
  }

  int32_t DeviceCount(bool speakers) {
    return worker->BlockingCall([&]() -> int32_t {
      const int n = speakers ? device->PlayoutDevices() : device->RecordingDevices();
      return std::max(0, n);
    });
  }

  std::optional<std::string> DeviceName(bool speakers, uint16_t index) {
    return worker->BlockingCall([&]() -> std::optional<std::string> {
      char name[webrtc::kAdmMaxDeviceNameSize] = {};
      char guid[webrtc::kAdmMaxGuidSize] = {};
      const int rc = speakers ? device->PlayoutDeviceName(index, name, guid)
                              : device->RecordingDeviceName(index, name, guid);
      if (rc != 0) return std::nullopt;
      return std::string(name, strnlen(name, sizeof(name)));
    });
  }

  // A device cannot be exchanged while it runs, so a running one is stopped and
  // started again.
  bool SelectDevice(bool speakers, uint16_t index) {
    return worker->BlockingCall([&] {
      auto& d = *device;
      if (speakers) {
        const bool on = d.Playing();
        if (d.PlayoutIsInitialized()) d.StopPlayout();
        if (d.SetPlayoutDevice(index) != 0 || d.InitSpeaker() != 0) return false;
        bool stereo = false;
        d.StereoPlayoutIsAvailable(&stereo);
        d.SetStereoPlayout(stereo);
        return !on || (d.InitPlayout() == 0 && d.StartPlayout() == 0);
      }
      const bool on = d.Recording();
      if (d.RecordingIsInitialized()) d.StopRecording();
      if (d.SetRecordingDevice(index) != 0 || d.InitMicrophone() != 0) return false;
      bool stereo = false;
      d.StereoRecordingIsAvailable(&stereo);
      d.SetStereoRecording(stereo);
      return !on || (d.InitRecording() == 0 && d.StartRecording() == 0);
    });
  }
};

// ------------------------------------------------------------------- events

struct Event {
  brtc_event head{};
  std::string text1;
  std::string text2;
};

class EventQueue {
 public:
  void Push(uint32_t kind, uint32_t id, uint32_t a, std::string text1 = {},
            std::string text2 = {}) {
    {
      std::lock_guard<std::mutex> lock(mu_);
      if (kind == BRTC_EV_MESSAGE) {
        if (messages_ >= kMaxQueuedMessages || bytes_ + text1.size() > kMaxQueuedMessageBytes) {
          ++dropped_;
          return;
        }
        ++messages_;
        bytes_ += text1.size();
      }
      Event e;
      e.head = {kind, id, a, static_cast<uint32_t>(text1.size()),
                static_cast<uint32_t>(text2.size())};
      e.text1 = std::move(text1);
      e.text2 = std::move(text2);
      events_.push_back(std::move(e));
    }
    cv_.notify_one();
  }

  int32_t Pop(uint32_t timeout_ms, brtc_event* head, uint8_t* out, size_t cap) {
    std::unique_lock<std::mutex> lock(mu_);
    if (!cv_.wait_for(lock, std::chrono::milliseconds(timeout_ms),
                      [this] { return !events_.empty() || dropped_ != 0; })) {
      return 0;
    }
    if (events_.empty()) {  // told after everything that did arrive
      *head = {BRTC_EV_DROPPED, 0, dropped_, 0, 0};
      dropped_ = 0;
      return 1;
    }
    Event& e = events_.front();
    *head = e.head;
    if (e.text1.size() + e.text2.size() > cap) return BRTC_ERR_BUF_TOO_SMALL;
    if (!e.text1.empty()) memcpy(out, e.text1.data(), e.text1.size());
    if (!e.text2.empty()) memcpy(out + e.text1.size(), e.text2.data(), e.text2.size());
    if (e.head.kind == BRTC_EV_MESSAGE) {
      --messages_;
      bytes_ -= e.text1.size();
    }
    events_.pop_front();
    return 1;
  }

 private:
  std::mutex mu_;
  std::condition_variable cv_;
  std::deque<Event> events_;
  size_t messages_ = 0;
  size_t bytes_ = 0;
  uint32_t dropped_ = 0;
};

class Channel : public webrtc::DataChannelObserver {
 public:
  Channel(EventQueue* events, uint32_t id, scoped_refptr<webrtc::DataChannelInterface> dc)
      : events_(events), id_(id), dc_(std::move(dc)) {}

  // On the signaling thread, or before the channel can change state.
  void Start() {
    dc_->RegisterObserver(this);
    OnStateChange();
  }
  void Stop() { dc_->UnregisterObserver(); }
  webrtc::DataChannelInterface* dc() const { return dc_.get(); }

  void OnStateChange() override {
    const uint32_t state = static_cast<uint32_t>(dc_->state());
    {
      std::lock_guard<std::mutex> lock(mu_);
      if (state == last_) return;
      last_ = state;
    }
    events_->Push(BRTC_EV_CHANNEL_STATE, id_, state);
  }
  void OnMessage(const webrtc::DataBuffer& b) override {
    events_->Push(BRTC_EV_MESSAGE, id_, b.binary ? 1 : 0, Str(b.data.cdata(), b.data.size()));
  }

 private:
  EventQueue* const events_;
  const uint32_t id_;
  const scoped_refptr<webrtc::DataChannelInterface> dc_;
  std::mutex mu_;
  uint32_t last_ = 0;  // connecting is where every channel starts: not worth an event
};

// ------------------------------------------------------- waiting for WebRTC

// The result of an asynchronous WebRTC call. Shared with the observer, which may
// still fire after a timeout.
struct Waiter {
  std::mutex mu;
  std::condition_variable cv;
  bool done = false;
  bool ok = false;
  std::string text;

  void Finish(bool success, std::string t) {
    {
      std::lock_guard<std::mutex> lock(mu);
      done = true;
      ok = success;
      text = std::move(t);
    }
    cv.notify_one();
  }
  void Finish(const webrtc::RTCError& e) { Finish(e.ok(), e.ok() ? "" : e.message()); }
};

class CreateObserver : public webrtc::CreateSessionDescriptionObserver {
 public:
  explicit CreateObserver(std::shared_ptr<Waiter> w) : w_(std::move(w)) {}
  void OnSuccess(webrtc::SessionDescriptionInterface* raw) override {
    std::unique_ptr<webrtc::SessionDescriptionInterface> desc(raw);
    std::string sdp;
    const bool ok = desc->ToString(&sdp);
    w_->Finish(ok, ok ? std::move(sdp) : "could not write the SDP");
  }
  void OnFailure(webrtc::RTCError e) override { w_->Finish(false, e.message()); }

 private:
  std::shared_ptr<Waiter> w_;
};

class SetObserver : public webrtc::SetLocalDescriptionObserverInterface,
                    public webrtc::SetRemoteDescriptionObserverInterface {
 public:
  explicit SetObserver(std::shared_ptr<Waiter> w) : w_(std::move(w)) {}
  void OnSetLocalDescriptionComplete(webrtc::RTCError e) override { w_->Finish(e); }
  void OnSetRemoteDescriptionComplete(webrtc::RTCError e) override { w_->Finish(e); }

 private:
  std::shared_ptr<Waiter> w_;
};

class StatsObserver : public webrtc::RTCStatsCollectorCallback {
 public:
  explicit StatsObserver(std::shared_ptr<Waiter> w) : w_(std::move(w)) {}
  void OnStatsDelivered(const scoped_refptr<const webrtc::RTCStatsReport>& r) override {
    w_->Finish(true, r->ToJson());
  }

 private:
  std::shared_ptr<Waiter> w_;
};

}  // namespace

// ------------------------------------------------------------------ handles

struct brtc_factory {
  std::shared_ptr<Factory> impl;
};

struct brtc_config {
  PC::RTCConfiguration rtc;
};

struct brtc_peer : public webrtc::PeerConnectionObserver {
  struct LocalAudio {
    scoped_refptr<PushSource> source;
    scoped_refptr<webrtc::AudioTrackInterface> track;
  };
  struct RemoteAudio {
    scoped_refptr<webrtc::AudioTrackInterface> track;
    std::shared_ptr<PullSink> sink;
  };

  std::shared_ptr<Factory> factory;
  scoped_refptr<PC> pc;
  EventQueue events;

  std::mutex mu;  // the three maps and next_id
  uint32_t next_id = 1;
  std::map<uint32_t, std::shared_ptr<Channel>> channels;
  std::map<uint32_t, LocalAudio> local_audio;
  std::map<uint32_t, RemoteAudio> remote_audio;

  std::mutex text_mu;
  std::string text;

  ~brtc_peer() override {
    if (pc) pc->Close();
    // No callback adds to the maps once the connection is closed.
    for (auto& [id, c] : channels) c->Stop();
    for (auto& [id, r] : remote_audio) r.track->RemoveSink(r.sink.get());
    for (auto& [id, l] : local_audio) {
      if (l.source) factory->sources->Remove(l.source.get());
    }
    local_audio.clear();
    remote_audio.clear();
    pc = nullptr;  // blocks until the signaling thread has let go of `this`
    channels.clear();
  }

  void SetText(std::string t) {
    std::lock_guard<std::mutex> lock(text_mu);
    text = std::move(t);
  }
  int32_t Fail(int32_t code, std::string why) {
    SetText(std::move(why));
    return code;
  }
  int32_t Await(const std::shared_ptr<Waiter>& w) {
    std::unique_lock<std::mutex> lock(w->mu);
    if (!w->cv.wait_for(lock, kCallTimeout, [&] { return w->done; })) {
      return Fail(BRTC_ERR_TIMEOUT, "WebRTC did not answer in time");
    }
    SetText(w->text);
    return w->ok ? BRTC_OK : BRTC_ERR_REFUSED;
  }

  uint32_t AddChannel(scoped_refptr<webrtc::DataChannelInterface> dc, bool remote) {
    std::shared_ptr<Channel> c;
    uint32_t id;
    std::string label = dc->label();
    {
      std::lock_guard<std::mutex> lock(mu);
      id = next_id++;
      c = std::make_shared<Channel>(&events, id, std::move(dc));
      channels[id] = c;
    }
    if (remote) events.Push(BRTC_EV_DATA_CHANNEL, id, 0, std::move(label));
    c->Start();
    return id;
  }
  std::shared_ptr<Channel> FindChannel(uint32_t id) {
    std::lock_guard<std::mutex> lock(mu);
    auto it = channels.find(id);
    return it == channels.end() ? nullptr : it->second;
  }
  LocalAudio FindLocal(uint32_t id) {
    std::lock_guard<std::mutex> lock(mu);
    auto it = local_audio.find(id);
    return it == local_audio.end() ? LocalAudio{} : it->second;
  }

  // PeerConnectionObserver, on the signaling thread.
  void OnConnectionChange(PC::PeerConnectionState s) override {
    events.Push(BRTC_EV_CONNECTION_STATE, 0, static_cast<uint32_t>(s));
  }
  void OnIceGatheringChange(PC::IceGatheringState s) override {
    events.Push(BRTC_EV_GATHERING_STATE, 0, static_cast<uint32_t>(s));
  }
  void OnSignalingChange(PC::SignalingState s) override {
    events.Push(BRTC_EV_SIGNALING_STATE, 0, static_cast<uint32_t>(s));
  }
  void OnNegotiationNeededEvent(uint32_t) override {
    events.Push(BRTC_EV_NEGOTIATION_NEEDED, 0, 0);
  }
  void OnIceCandidate(const webrtc::IceCandidate* c) override {
    events.Push(BRTC_EV_ICE_CANDIDATE, 0, static_cast<uint32_t>(std::max(0, c->sdp_mline_index())),
                c->ToString(), c->sdp_mid());
  }
  void OnDataChannel(scoped_refptr<webrtc::DataChannelInterface> dc) override {
    AddChannel(std::move(dc), true);
  }
  void OnTrack(scoped_refptr<webrtc::RtpTransceiverInterface> t) override {
    auto track = t->receiver()->track();
    const bool audio = track->kind() == webrtc::MediaStreamTrackInterface::kAudioKind;
    uint32_t id;
    std::shared_ptr<PullSink> sink;
    webrtc::AudioTrackInterface* audio_track = nullptr;
    {
      std::lock_guard<std::mutex> lock(mu);
      id = next_id++;
      if (audio) {
        sink = std::make_shared<PullSink>();
        audio_track = static_cast<webrtc::AudioTrackInterface*>(track.get());
        remote_audio[id] = {scoped_refptr<webrtc::AudioTrackInterface>(audio_track), sink};
      }
    }
    if (audio) audio_track->AddSink(sink.get());
    events.Push(BRTC_EV_TRACK, id, audio ? 0 : 1, track->id(), t->mid().value_or(""));
  }
};

// -------------------------------------------------------------------- C ABI

extern "C" {

brtc_factory* blood_rtc_factory_new(uint32_t include_loopback, uint32_t system_sound,
                                    uint8_t* err, size_t err_cap, size_t* err_len) {
  *err_len = 0;
  auto impl = std::make_shared<Factory>();
  const std::string why = impl->Init(include_loopback != 0, system_sound != 0);
  if (!why.empty()) {
    *err_len = CopyOut(why, err, err_cap);
    return nullptr;
  }
  return new brtc_factory{std::move(impl)};
}

int32_t blood_rtc_device_count(brtc_factory* factory, uint32_t direction) {
  if (!factory->impl->system_sound) return 0;
  return factory->impl->DeviceCount(direction != 0);
}

int32_t blood_rtc_device_name(brtc_factory* factory, uint32_t direction, uint32_t index,
                              uint8_t* out, size_t cap) {
  if (index >= static_cast<uint32_t>(blood_rtc_device_count(factory, direction))) {
    return BRTC_ERR_NOT_FOUND;
  }
  const auto name = factory->impl->DeviceName(direction != 0, static_cast<uint16_t>(index));
  if (!name) return BRTC_ERR_NOT_FOUND;
  CopyOut(*name, out, cap);
  return static_cast<int32_t>(name->size());
}

int32_t blood_rtc_device_select(brtc_factory* factory, uint32_t direction, uint32_t index) {
  if (index >= static_cast<uint32_t>(blood_rtc_device_count(factory, direction))) {
    return BRTC_ERR_NOT_FOUND;
  }
  return factory->impl->SelectDevice(direction != 0, static_cast<uint16_t>(index))
             ? BRTC_OK
             : BRTC_ERR_REFUSED;
}

void blood_rtc_factory_free(brtc_factory* factory) { delete factory; }

brtc_config* blood_rtc_config_new(uint32_t relay_only) {
  auto* c = new brtc_config;
  c->rtc.sdp_semantics = webrtc::SdpSemantics::kUnifiedPlan;
  c->rtc.type = relay_only ? PC::kRelay : PC::kAll;
  c->rtc.bundle_policy = PC::kBundlePolicyMaxBundle;
  return c;
}

void blood_rtc_config_add_ice_server(brtc_config* config, const uint8_t* url, size_t url_len,
                                     const uint8_t* user, size_t user_len,
                                     const uint8_t* password, size_t password_len) {
  PC::IceServer s;
  s.urls.push_back(Str(url, url_len));
  s.username = Str(user, user_len);
  s.password = Str(password, password_len);
  config->rtc.servers.push_back(std::move(s));
}

void blood_rtc_config_free(brtc_config* config) { delete config; }

brtc_peer* blood_rtc_peer_new(brtc_factory* factory, brtc_config* config, uint8_t* err,
                              size_t err_cap, size_t* err_len) {
  *err_len = 0;
  auto peer = std::make_unique<brtc_peer>();
  peer->factory = factory->impl;
  auto made = factory->impl->pcf->CreatePeerConnectionOrError(
      config->rtc, webrtc::PeerConnectionDependencies(peer.get()));
  if (!made.ok()) {
    *err_len = CopyOut(made.error().message(), err, err_cap);
    return nullptr;
  }
  peer->pc = made.MoveValue();
  return peer.release();
}

void blood_rtc_peer_close(brtc_peer* peer) {
  peer->pc->Close();
}

void blood_rtc_peer_free(brtc_peer* peer) { delete peer; }

size_t blood_rtc_peer_text(brtc_peer* peer, uint8_t* out, size_t cap) {
  std::lock_guard<std::mutex> lock(peer->text_mu);
  CopyOut(peer->text, out, cap);
  return peer->text.size();
}

int32_t blood_rtc_peer_create_description(brtc_peer* peer, uint32_t kind) {
  auto w = std::make_shared<Waiter>();
  auto obs = webrtc::make_ref_counted<CreateObserver>(w);
  PC::RTCOfferAnswerOptions options;
  if (kind == 0) {
    peer->pc->CreateOffer(obs.get(), options);
  } else if (kind == 1) {
    peer->pc->CreateAnswer(obs.get(), options);
  } else {
    return peer->Fail(BRTC_ERR_INVALID_ARG, "unknown description kind");
  }
  return peer->Await(w);
}

int32_t blood_rtc_peer_set_description(brtc_peer* peer, uint32_t side, uint32_t kind,
                                       const uint8_t* sdp, size_t sdp_len) {
  constexpr webrtc::SdpType kTypes[] = {webrtc::SdpType::kOffer, webrtc::SdpType::kAnswer,
                                        webrtc::SdpType::kPrAnswer, webrtc::SdpType::kRollback};
  if (side > 1 || kind > 3) return peer->Fail(BRTC_ERR_INVALID_ARG, "unknown description kind");
  webrtc::SdpParseError bad;
  auto desc = webrtc::CreateSessionDescription(kTypes[kind], Str(sdp, sdp_len), &bad);
  if (!desc) {
    return peer->Fail(BRTC_ERR_REFUSED,
                      "invalid SDP: " + bad.description + " in \"" + bad.line + "\"");
  }
  auto w = std::make_shared<Waiter>();
  auto obs = webrtc::make_ref_counted<SetObserver>(w);
  if (side == 0) {
    peer->pc->SetLocalDescription(
        std::move(desc), scoped_refptr<webrtc::SetLocalDescriptionObserverInterface>(obs.get()));
  } else {
    peer->pc->SetRemoteDescription(
        std::move(desc), scoped_refptr<webrtc::SetRemoteDescriptionObserverInterface>(obs.get()));
  }
  return peer->Await(w);
}

int32_t blood_rtc_peer_add_ice_candidate(brtc_peer* peer, uint32_t mline, const uint8_t* mid,
                                         size_t mid_len, const uint8_t* candidate,
                                         size_t candidate_len) {
  if (mline > 0xffff) return peer->Fail(BRTC_ERR_INVALID_ARG, "m-line index out of range");
  webrtc::SdpParseError bad;
  auto c = webrtc::IceCandidate::Create(Str(mid, mid_len), static_cast<int>(mline),
                                        Str(candidate, candidate_len), &bad);
  if (!c) return peer->Fail(BRTC_ERR_REFUSED, "invalid ICE candidate: " + bad.description);
  auto w = std::make_shared<Waiter>();
  peer->pc->AddIceCandidate(std::move(c), [w](webrtc::RTCError e) { w->Finish(e); });
  return peer->Await(w);
}

int32_t blood_rtc_peer_stats(brtc_peer* peer) {
  auto w = std::make_shared<Waiter>();
  auto obs = webrtc::make_ref_counted<StatsObserver>(w);
  peer->pc->GetStats(obs.get());
  return peer->Await(w);
}

int32_t blood_rtc_peer_next_event(brtc_peer* peer, uint32_t timeout_ms, brtc_event* event,
                                  uint8_t* out, size_t cap) {
  *event = {};
  return peer->events.Pop(timeout_ms, event, out, cap);
}

int32_t blood_rtc_channel_open(brtc_peer* peer, const uint8_t* label, size_t label_len,
                               uint32_t ordered, int32_t max_retransmits) {
  webrtc::DataChannelInit init;
  init.ordered = ordered != 0;
  if (max_retransmits >= 0) init.maxRetransmits = max_retransmits;
  auto made = peer->pc->CreateDataChannelOrError(Str(label, label_len), &init);
  if (!made.ok()) return peer->Fail(BRTC_ERR_REFUSED, made.error().message());
  return static_cast<int32_t>(peer->AddChannel(made.MoveValue(), false));
}

int32_t blood_rtc_channel_send(brtc_peer* peer, uint32_t id, const uint8_t* data, size_t len,
                               uint32_t binary) {
  auto c = peer->FindChannel(id);
  if (!c) return peer->Fail(BRTC_ERR_NOT_FOUND, "no such data channel");
  if (c->dc()->state() != webrtc::DataChannelInterface::kOpen) {
    return peer->Fail(BRTC_ERR_NOT_OPEN, "the data channel is not open");
  }
  if (c->dc()->buffered_amount() + len > webrtc::DataChannelInterface::MaxSendQueueSize()) {
    return peer->Fail(BRTC_ERR_WOULD_BLOCK, "the send queue is full");
  }
  auto w = std::make_shared<Waiter>();
  c->dc()->SendAsync(
      webrtc::DataBuffer(webrtc::CopyOnWriteBuffer(data, len), binary != 0),
      [w](webrtc::RTCError e) { w->Finish(e); });
  return peer->Await(w);
}

int32_t blood_rtc_channel_close(brtc_peer* peer, uint32_t id) {
  auto c = peer->FindChannel(id);
  if (!c) return peer->Fail(BRTC_ERR_NOT_FOUND, "no such data channel");
  c->dc()->Close();
  return BRTC_OK;
}

int32_t blood_rtc_audio_add(brtc_peer* peer, const uint8_t* label, size_t label_len,
                            uint32_t sample_rate, uint32_t channels) {
  const bool rate_ok = sample_rate == 8000 || sample_rate == 16000 || sample_rate == 24000 ||
                       sample_rate == 32000 || sample_rate == 44100 || sample_rate == 48000;
  if (!rate_ok || channels < 1 || channels > 2) {
    return peer->Fail(BRTC_ERR_INVALID_ARG, "unsupported sample rate or channel count");
  }
  brtc_peer::LocalAudio a;
  a.source = webrtc::make_ref_counted<PushSource>(static_cast<int>(sample_rate), channels);
  a.track = peer->factory->pcf->CreateAudioTrack(Str(label, label_len), a.source.get());
  auto sender = peer->pc->AddTrack(a.track, {"blood"});
  if (!sender.ok()) return peer->Fail(BRTC_ERR_REFUSED, sender.error().message());
  peer->factory->sources->Add(a.source);
  std::lock_guard<std::mutex> lock(peer->mu);
  const uint32_t id = peer->next_id++;
  peer->local_audio[id] = std::move(a);
  return static_cast<int32_t>(id);
}

int32_t blood_rtc_microphone_add(brtc_peer* peer, const uint8_t* label, size_t label_len,
                                 uint32_t echo_cancellation, uint32_t noise_suppression,
                                 uint32_t gain_control) {
  if (!peer->factory->system_sound) {
    return peer->Fail(BRTC_ERR_REFUSED, "the factory was made without system sound");
  }
  if (peer->factory->DeviceCount(false) == 0) {
    return peer->Fail(BRTC_ERR_REFUSED, "no microphone found");
  }
  webrtc::AudioOptions options;
  options.echo_cancellation = echo_cancellation != 0;
  options.noise_suppression = noise_suppression != 0;
  options.auto_gain_control = gain_control != 0;
  options.highpass_filter = true;
  brtc_peer::LocalAudio a;
  auto source = peer->factory->pcf->CreateAudioSource(options);
  a.track = peer->factory->pcf->CreateAudioTrack(Str(label, label_len), source.get());
  auto sender = peer->pc->AddTrack(a.track, {"blood"});
  if (!sender.ok()) return peer->Fail(BRTC_ERR_REFUSED, sender.error().message());
  std::lock_guard<std::mutex> lock(peer->mu);
  const uint32_t id = peer->next_id++;
  peer->local_audio[id] = std::move(a);
  return static_cast<int32_t>(id);
}

int32_t blood_rtc_audio_write(brtc_peer* peer, uint32_t id, const int16_t* pcm, size_t len) {
  auto a = peer->FindLocal(id);
  if (!a.source) return peer->Fail(BRTC_ERR_NOT_FOUND, "no such local audio track");
  if (len % a.source->channels() != 0) {
    return peer->Fail(BRTC_ERR_INVALID_ARG, "half a stereo sample");
  }
  return static_cast<int32_t>(a.source->Write(pcm, len));
}

int32_t blood_rtc_audio_queued(brtc_peer* peer, uint32_t id) {
  auto a = peer->FindLocal(id);
  if (!a.source) return peer->Fail(BRTC_ERR_NOT_FOUND, "no such local audio track");
  return static_cast<int32_t>(a.source->Queued());
}

int32_t blood_rtc_audio_enable(brtc_peer* peer, uint32_t id, uint32_t enabled) {
  auto a = peer->FindLocal(id);
  if (!a.track) return peer->Fail(BRTC_ERR_NOT_FOUND, "no such local audio track");
  a.track->set_enabled(enabled != 0);
  return BRTC_OK;
}

int32_t blood_rtc_audio_read(brtc_peer* peer, uint32_t id, uint32_t timeout_ms, int16_t* out,
                             size_t cap, brtc_audio_info* info) {
  *info = {};
  std::shared_ptr<PullSink> sink;
  {
    std::lock_guard<std::mutex> lock(peer->mu);
    auto it = peer->remote_audio.find(id);
    if (it != peer->remote_audio.end()) sink = it->second.sink;
  }
  if (!sink) return peer->Fail(BRTC_ERR_NOT_FOUND, "no such remote audio track");
  return sink->Read(timeout_ms, out, cap, info);
}

}  // extern "C"
