
// Disconnects from ElevenLabs and resets protocol state.
// See ElevenLabs API docs: https://docs.elevenlabs.io/api-reference/convai
#include "esphome/core/application.h"
#include "esphome/core/log.h"
#include "esphome/core/helpers.h"
#include "esphome/components/speaker/speaker.h"
#include "esphome/components/microphone/microphone.h"
#include "esphome/components/audio/audio.h"
#include "esphome/components/network/util.h"

#include "elevenlabs_stream.h"
#include "json.h"
#include "base64.h"
#include "elevenlabs_client.h"

#include <esp_task_wdt.h>
#include <esp_heap_caps.h>
#include <freertos/FreeRTOS.h>  // pdMS_TO_TICKS for the blocking speaker write
#include <inttypes.h>
#include <cstring>  // memcmp, memchr for the audio fast path

namespace esphome {
namespace elevenlabs_stream {

using namespace esphome::json;

static const char* TAG = "elevenlabs_stream";

// How long a single blocking write waits for ring buffer space before returning 0.
// Short enough to keep the websocket task responsive, long enough to avoid spinning.
static const uint32_t SPEAKER_WRITE_WAIT_MS = 100;

// How long to keep retrying with NO progress at all before giving up on a chunk. The
// speaker drains in real time, so any healthy buffer frees space well inside this;
// only a genuinely wedged speaker reaches it.
static const uint32_t SPEAKER_WRITE_STALL_TIMEOUT_MS = 5000;

// How long to wait for the speaker to reach STATE_RUNNING before the first write.
// It normally comes up in a few milliseconds; this only bounds a pathological case.
static const uint32_t SPEAKER_START_TIMEOUT_MS = 500;

// How long to let the activation chime finish before queueing reply audio. The chime
// is well under a second; this only stops a stuck one from delaying the reply.
static const uint32_t ACTIVATION_CHIME_TIMEOUT_MS = 2000;

// Settle time after the chime reports finished, to let the shared i2s peripheral drain
// before reply audio is queued behind it.
static const uint32_t I2S_DRAIN_SETTLE_MS = 200;

// How much decoded audio to hold before playback starts.
//
// Must exceed a single frame or it buys nothing. The first frame measured 18192 bytes,
// so an earlier 16000-byte threshold was satisfied immediately, flushed on frame one,
// and left no cushion at all -- the gap inside the opening word persisted unchanged.
//
// 48000 bytes is 1.5s at 16 kHz 16-bit mono and spans two to three frames, so playback
// only begins once there is enough queued to ride out the wait for the next one.
// ElevenLabs then streams faster than real time and the buffer stays ahead.
static const uint32_t REPLY_PREBUFFER_BYTES = 48000;

// What the agent is told about where this conversation is happening, as a contextual
// update: a note that starts no turn. The agent is shared with the phone, the watch, the
// headset and telephone calls, and only on this speaker does a finished command end the
// call at once -- there is no screen to dismiss and nobody holding a phone, so the line
// would otherwise stay open until the silence hangs up on it. The routing instructions
// for a finished command (COMMAND_DONE_INSTRUCTIONS in
// mcp/mastra/verticals/routing/workflows.ts) name this note word for word.
static const char *const DEVICE_NOTE = "This conversation is on the Home Assistant Voice speaker.";

// Hard ceiling on how long audio may sit in the prebuffer. Whatever is held is released
// once this elapses, even if the size threshold was never met, so a short turn can never
// be swallowed. Comfortably under the point where a listener notices a delayed reply.
static const uint32_t REPLY_PREBUFFER_MAX_MS = 400;

// Capacity reserved for the prebuffer once, at setup, so a reply never allocates. The
// threshold can be overshot by up to one frame before it is released, and frames have
// been seen at ~15 KB decoded; 32 KB of headroom covers that with margin.
static const size_t REPLY_PREBUFFER_CAPACITY = REPLY_PREBUFFER_BYTES + 32 * 1024;

// How long to let a short reply finish playing before the speaker is stopped.
static const uint32_t SPEAKER_DRAIN_TIMEOUT_MS = 3000;

// vad_score above which an announcement treats the room as occupied and keeps waiting.
// The service documents the score as the probability that the user is speaking, so this
// is "more likely than not". See the VAD handler for why it sits above the LED's 0.25.
static const float ANNOUNCEMENT_SPEECH_THRESHOLD = 0.5f;

// How long an announcement waits for the agent's first audio before giving up on it.
static const uint32_t ANNOUNCEMENT_FIRST_AUDIO_TIMEOUT_MS = 20000;

// After the agent invokes end_call, how long to let its farewell start arriving before
// treating an empty speaker as "finished talking".
static const uint32_t END_CALL_SPEECH_GRACE_MS = 1500;

// Hard ceiling on that wait, in case the farewell never stops or never comes.
static const uint32_t END_CALL_MAX_WAIT_MS = 20000;

// Finds a quoted JSON key in [begin, end) by scanning, without parsing (see the audio
// fast path in parse_json_message_from_buffer). Hand-rolled rather than memmem(), which
// is a GNU extension and not dependable on ESP-IDF.
static const char *find_json_key(const char *begin, const char *end, const char *key, size_t key_len) {
  for (const char *p = begin; p + key_len <= end; p++) {
    if (*p == '"' && memcmp(p, key, key_len) == 0) {
      return p;
    }
  }
  return nullptr;
}

// Reads the unsigned integer value of `key` in [begin, end), or -1 if it is absent.
static int64_t find_json_integer(const char *begin, const char *end, const char *key, size_t key_len) {
  const char *p = find_json_key(begin, end, key, key_len);
  if (p == nullptr) {
    return -1;
  }
  p += key_len;
  while (p < end && (*p == ':' || *p == ' ')) p++;
  if (p >= end || *p < '0' || *p > '9') {
    return -1;
  }
  int64_t value = 0;
  while (p < end && *p >= '0' && *p <= '9') {
    value = value * 10 + (*p - '0');
    p++;
  }
  return value;
}

// Helper to convert StreamState enum to string
static const char* stream_state_to_string(StreamState state) {
  switch (state) {
    case StreamState::OFF: return "OFF";
    case StreamState::ON: return "ON";
    default: return "UNKNOWN";
  }
}


// The connection closed. Runs on the main loop (see start_stream).
//
// ElevenLabs closes it itself straight after the agent invokes end_call, usually before
// the farewell has finished playing. This used to only set the state to OFF and fire
// on_end, from the websocket's task: the microphone kept running, the end_call hang-up
// in loop() never ran because the state was no longer ON, and when the farewell
// finished, the speaker callback turned the LEDs back to listening, where they stayed.
// Now a close is a hang-up like end_call: loop() lets the queued audio play, then
// stop_stream() stops the microphone and the speaker and fires on_end.
void ElevenLabsStream::handle_websocket_disconnected_(uint32_t generation) {
  if (generation != this->connection_generation_) {
    ESP_LOGD(TAG, "WS_EVENT: Ignoring the close of an earlier connection");
    return;
  }
  if (this->state_ == StreamState::OFF && !this->starting_) {
    // stop_stream() or handle_error() closed it, and has already hung up.
    ESP_LOGD(TAG, "WS_EVENT: Connection closed after the stream was stopped");
    return;
  }
  if (this->connection_closed_) {
    return;  // The close frame and the close event both report it.
  }

  if (this->state_ != StreamState::ON) {
    ESP_LOGW(TAG, "WS_EVENT: Connection closed before the conversation started, ending it");
    this->stop_stream();
    return;
  }

  ESP_LOGI(TAG, "WS_EVENT: ElevenLabs closed the connection; ending the conversation once the agent stops speaking");
  this->connection_closed_ = true;
  this->connection_closed_ms_ = millis();
}

bool ElevenLabsStream::decode_and_play_base64_audio(const char* base64_data) {

  if (!base64_data) {
    ESP_LOGW(TAG, "DECODE_B64: No base64 data provided");
    return false;
  }
  size_t input_len = strlen(base64_data);
  if (input_len == 0) {
    ESP_LOGW(TAG, "DECODE_B64: Input base64 string is empty");
    return false;
  }

  // Both audio paths -- the fast path and the JSON one -- come through here, so this is
  // the one place that knows the agent has started talking. Until it does, an
  // announcement's reply window must stay shut: connecting, fetching a signed URL and
  // synthesising the first message can easily outlast three seconds of "silence".
  this->agent_has_spoken_ = true;

  // speaker_is_active_ is set here for the same reason, and this is a fix rather than a
  // tidy-up. It used to be set only in the JSON audio branch -- but the fast path was
  // added precisely so that audio frames would stop going through the parser, and it
  // never set the flag. Since essentially every frame takes the fast path, the flag
  // stayed false for entire replies, and four things quietly depended on it:
  //
  //   - the microphone echo gate (since removed; see handle_microphone_data)
  //   - the vad_score echo guard, so the agent's own voice scored as the user speaking
  //   - the announcement window's "is the agent still talking" test, which is why an
  //     announcement hung up around the time it started speaking instead of after
  //   - the LED's replying state, which never came on
  if (!this->speaker_is_active_) {
    ESP_LOGI(TAG, "DECODE_B64: Setting speaker_is_active_ = true");
    this->speaker_is_active_ = true;
    for (auto *trigger : this->on_replying_triggers_) {
      trigger->trigger();
    }
  }

  // Log PSRAM before decode
  size_t psram_before_decode = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
  ESP_LOGD(TAG, "DECODE_B64: Starting decode, input_len=%zu, PSRAM Free=%zuKB", 
           input_len, psram_before_decode / 1024);
  
  size_t decoded_len = 0;
  uint8_t* decoded = base64_decode(base64_data, decoded_len);
  if (!decoded || decoded_len == 0) {
    ESP_LOGE(TAG, "DECODE_B64: Failed to decode base64 audio data (input len: %zu)", input_len);
    return false;
  }
  
  // Log PSRAM after allocation
  size_t psram_after_decode = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
  size_t psram_decode_delta = psram_before_decode - psram_after_decode;
  ESP_LOGD(TAG, "DECODE_B64: Decoded %zu bytes of audio (PSRAM), PSRAM Free=%zuKB (-%zuKB)", 
           decoded_len, psram_after_decode / 1024, psram_decode_delta / 1024);
  
  if (psram_after_decode < 1024 * 1024) {
    ESP_LOGW(TAG, "DECODE_B64: LOW MEMORY WARNING: PSRAM Free=%zuKB", psram_after_decode / 1024);
  }

  // Build a cushion before playback starts.
  //
  // The opening of a reply was unreliable in a way that ordering fixes could not
  // settle: sometimes the first syllable was chopped ("urally"), sometimes doubled
  // ("Na- Naturally"), sometimes a gap between the first two words. Starting the
  // speaker earlier, waiting for it to run, waiting for the activation chime and
  // reapplying the stream info each conversation all reduced it without removing it.
  //
  // The cause is not the ordering, it is that the first fragment plays into a pipeline
  // with nothing behind it, so any gap before the next one is immediately audible.
  // ElevenLabs opens every reply with a few 1516-byte frames, 47 ms of audio each, sent
  // more than 250 ms apart, and only then streams faster than real time.
  //
  // So whenever audio would start into an empty speaker -- every reply, not only the
  // first, and a reply that ran dry part way -- hold it back and release it together.
  // Arming this only for a conversation's first reply left every later one to stutter
  // through its opening frames, three times in one reply of a ten-turn run.
  {
    LockGuard lock(this->reply_prebuffer_lock_);
    const bool speaker_is_empty =
        !this->elevenlabs_speaker_->is_running() || !this->elevenlabs_speaker_->has_buffered_data();
    if (this->reply_held_ || speaker_is_empty) {
      if (!this->reply_held_) {
        this->reply_prebuffer_started_ms_ = millis();
        this->reply_held_ = true;
      }
      this->reply_prebuffer_.insert(this->reply_prebuffer_.end(), decoded, decoded + decoded_len);
      heap_caps_free(decoded);

      // Release on size OR on age, whichever comes first. Size alone once held a
      // 31836-byte turn to its end and the device fell silent for whole replies; the
      // age limit, which loop() also enforces when no further audio arrives, makes sure
      // every reply reaches the speaker.
      uint32_t held_ms = millis() - this->reply_prebuffer_started_ms_;
      if (this->reply_prebuffer_.size() < REPLY_PREBUFFER_BYTES && held_ms < REPLY_PREBUFFER_MAX_MS) {
        ESP_LOGD(TAG, "DECODE_B64: Prebuffering, %zu/%" PRIu32 " bytes held for %" PRIu32 "ms", this->reply_prebuffer_.size(),
                 REPLY_PREBUFFER_BYTES, held_ms);
        return true;
      }
      return this->release_reply_prebuffer_();
    }
  }

  bool written = this->write_to_speaker_(decoded, decoded_len);
  heap_caps_free(decoded);
  return written;
}

// Plays what the prebuffer holds and empties it. The caller holds reply_prebuffer_lock_.
bool ElevenLabsStream::release_reply_prebuffer_() {
  ESP_LOGD(TAG, "PREBUFFER: Starting playback with %zu bytes held for %" PRIu32 "ms", this->reply_prebuffer_.size(),
           millis() - this->reply_prebuffer_started_ms_);
  bool written = this->write_to_speaker_(this->reply_prebuffer_.data(), this->reply_prebuffer_.size());
  // clear(), not shrink_to_fit(): the PSRAM capacity is kept for the next reply.
  this->reply_prebuffer_.clear();
  this->reply_held_ = false;
  return written;
}

// Releases a held reply once it has waited REPLY_PREBUFFER_MAX_MS. Only arriving audio
// checked the age, so a reply whose last frame had come stayed held until the next one
// spoke or the call ended: a short answer would have gone unheard.
void ElevenLabsStream::release_overdue_reply_prebuffer_() {
  if (!this->reply_held_ || millis() - this->reply_prebuffer_started_ms_ < REPLY_PREBUFFER_MAX_MS) {
    return;
  }
  // try_lock: while the websocket task holds the lock it is handling audio itself, and
  // the main loop must not wait on a speaker write.
  if (!this->reply_prebuffer_lock_.try_lock()) {
    return;
  }
  if (this->reply_held_) {
    this->release_reply_prebuffer_();
  }
  this->reply_prebuffer_lock_.unlock();
}

void ElevenLabsStream::discard_reply_prebuffer_() {
  LockGuard lock(this->reply_prebuffer_lock_);
  this->reply_prebuffer_.clear();
  this->reply_held_ = false;
}

bool ElevenLabsStream::write_to_speaker_(const uint8_t *data, size_t length) {
  // Make sure the speaker is actually running before handing it the first chunk.
  //
  // Speaker::play() does start the speaker implicitly, but asynchronously, and the
  // audio written during that transition is lost. The serial log shows the order
  // plainly: "Audio fast path, payload=18192 bytes" and only then
  // "resampler_speaker: Starting". Those 18192 bytes are ~0.57s at 16 kHz, which is
  // why the reply consistently began mid-word -- "Naturally" arriving as "urally".
  //
  // Starting it explicitly and waiting for STATE_RUNNING costs a few milliseconds once
  // per reply and keeps the opening syllable. The wait is bounded so a speaker that
  // never comes up cannot wedge the calling task.
  if (!elevenlabs_speaker_->is_running()) {
    ESP_LOGD(TAG, "SPEAKER_WRITE: Speaker not running; starting it before the first write");
    elevenlabs_speaker_->start();
    uint32_t start_deadline = millis() + SPEAKER_START_TIMEOUT_MS;
    while (!elevenlabs_speaker_->is_running() && millis() < start_deadline) {
      delay(2);
    }
    if (!elevenlabs_speaker_->is_running()) {
      ESP_LOGW(TAG, "SPEAKER_WRITE: Speaker did not reach running state within %" PRIu32 "ms; writing anyway",
               SPEAKER_START_TIMEOUT_MS);
    }
  }

  // Speaker::play() is NON-BLOCKING: it copies only what currently fits in the ring
  // buffer and returns how much it took. ElevenLabs streams audio faster than it plays
  // back, so the buffer fills routinely and short writes are normal, not exceptional.
  //
  // This used to write once, free the buffer, and return false on a short write --
  // silently discarding the remainder. That is audible as whole clauses vanishing
  // mid-sentence while the rest plays cleanly, which is exactly what a room recording
  // of a reply showed: about three quarters of it never reached the speaker.
  //
  // Retry the remainder with the blocking overload instead, so the socket is throttled
  // by playback rather than audio being dropped. The stall timer only advances while no
  // progress is made, so a slow-but-moving speaker is never treated as stuck.
  size_t total_written = 0;
  uint32_t last_progress = millis();

  while (total_written < length) {
    size_t written = elevenlabs_speaker_->play(data + total_written, length - total_written,
                                               pdMS_TO_TICKS(SPEAKER_WRITE_WAIT_MS));
    if (written > 0) {
      total_written += written;
      last_progress = millis();
      continue;
    }

    if (millis() - last_progress >= SPEAKER_WRITE_STALL_TIMEOUT_MS) {
      // Give up rather than block the calling task forever; losing the tail of one
      // chunk beats wedging the connection.
      ESP_LOGE(TAG, "DECODE_B64: Speaker stalled for %" PRIu32 "ms, dropping %zu of %zu bytes",
               SPEAKER_WRITE_STALL_TIMEOUT_MS, length - total_written, length);
      return false;
    }
  }

  ESP_LOGD(TAG, "DECODE_B64: Played %zu bytes from decoded buffer (expected %zu)", total_written, length);
  return true;
}

// Sets the speaker's audio stream info based on the agent output format, if available.
void ElevenLabsStream::set_speaker_stream_info_to_elevenlabs_format() {
  // Example: parse format string and set speaker stream info
  // Supported formats: "pcm_16000", "pcm_22050", "pcm_24000", "pcm_44100", "pcm_48000"
  int sample_rate = 16000; // default
  if (this->agent_output_audio_format_ == "pcm_16000") sample_rate = 16000;
  else if (this->agent_output_audio_format_ == "pcm_22050") sample_rate = 22050;
  else if (this->agent_output_audio_format_ == "pcm_24000") sample_rate = 24000;
  else if (this->agent_output_audio_format_ == "pcm_44100") sample_rate = 44100;
  else if (this->agent_output_audio_format_ == "pcm_48000") sample_rate = 48000;

  esphome::audio::AudioStreamInfo info(16, 1, sample_rate);
  elevenlabs_speaker_->set_audio_stream_info(info);
}

void ElevenLabsStream::setup() {
  ESP_LOGCONFIG(TAG, "=== SETUP START ===");
  ESP_LOGCONFIG(TAG, "Setting up ElevenLabs Stream...");
  ESP_LOGD(TAG, "SETUP: Component instance created at %p", this);
  ESP_LOGD(TAG, "SETUP: Agent ID: '%s'", this->agent_id_.c_str());
  ESP_LOGD(TAG, "SETUP: API Key configured: %s", this->api_key_.empty() ? "NO" : "YES");
  
  // Track PSRAM baseline for memory monitoring
  this->psram_baseline_ = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
  size_t psram_total = heap_caps_get_total_size(MALLOC_CAP_SPIRAM);
  size_t heap_free = heap_caps_get_free_size(MALLOC_CAP_8BIT);
  size_t heap_total = heap_caps_get_total_size(MALLOC_CAP_8BIT);
  ESP_LOGCONFIG(TAG, "SETUP: PSRAM Total=%zuKB, Free=%zuKB", psram_total / 1024, this->psram_baseline_ / 1024);
  ESP_LOGCONFIG(TAG, "SETUP: Regular Heap Total=%zuKB, Free=%zuKB", heap_total / 1024, heap_free / 1024);
  
  if (this->agent_id_.empty()) {
    ESP_LOGE(TAG, "SETUP: Agent ID not configured - SETUP FAILED");
    this->mark_failed();
    return;
  }

  if (!this->client_) {
    this->client_ = new ElevenLabsClient(this->agent_id_, this->api_key_);
  }

  this->reply_prebuffer_.reserve(REPLY_PREBUFFER_CAPACITY);
  if (this->reply_prebuffer_.capacity() < REPLY_PREBUFFER_CAPACITY) {
    ESP_LOGE(TAG, "SETUP: Could not reserve %zu bytes for the reply prebuffer", REPLY_PREBUFFER_CAPACITY);
  }

  elevenlabs_speaker_->add_audio_output_callback([this](uint32_t _a, int64_t _b) {
    this->cancel_timeout("audio_output_callback");
    this->set_timeout("audio_output_callback", 250, [this]() {
      // A reply being held has not played yet, so the speaker that went quiet was the
      // previous reply's, or an interrupted one's. Ending this one here turned the LED
      // back to listening while Jarvis was about to speak, and read as a stutter.
      if (!this->speaker_is_active_ || this->reply_held_) {
        return;
      }

      // If the speaker session that ended is from ElevenLabs, we need to reset the speaker stream info to the wake sound format.
      ESP_LOGI(TAG, "Speaker session ended, resetting to wake word format");

      ESP_LOGI(TAG, "SPEAKER_CALLBACK: Setting speaker_is_active_ = false");
      this->speaker_is_active_ = false;
      this->opening_line_done_ = true;

      // That was the farewell. The conversation is over, not listening: loop() hangs up
      // next, and on_end sets the LEDs to idle.
      if (this->end_call_requested_ || this->connection_closed_) {
        return;
      }

      for (auto *trigger : this->on_listening_triggers_) {
          trigger->trigger();
      }
    });

  });
  
  ESP_LOGD(TAG, "SETUP: Initial state set to %d (IDLE)", static_cast<int>(this->state_));
  ESP_LOGCONFIG(TAG, "=== SETUP COMPLETE ===");
}

void ElevenLabsStream::dump_config() {
  ESP_LOGCONFIG(TAG, "ElevenLabs Stream:");
  ESP_LOGCONFIG(TAG, "  Agent ID: %s", this->agent_id_.c_str());
  
  // Report PSRAM status
  size_t psram_free = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
  size_t psram_total = heap_caps_get_total_size(MALLOC_CAP_SPIRAM);
  ESP_LOGCONFIG(TAG, "  PSRAM: Total=%zuKB, Free=%zuKB, Used=%zuKB", 
                psram_total / 1024, psram_free / 1024, (psram_total - psram_free) / 1024);
}

void ElevenLabsStream::loop() {
  // Feed watchdog regularly during operation
  static uint32_t last_watchdog_feed = 0;
  static uint32_t loop_count = 0;
  loop_count++;

  this->release_overdue_reply_prebuffer_();

  if(this->speaker_is_active_) {
    if (!this->activation_speaker_->is_running()) {
      ESP_LOGD(TAG, "LOOP: Activation speaker not running, starting it now");
      this->activation_speaker_->start();
      return;
    }

    if (!this->elevenlabs_speaker_->is_running()) {
      ESP_LOGD(TAG, "LOOP: ElevenLabs speaker not running, starting it now");
      this->elevenlabs_speaker_->start();
      return;
    }
  }
  
  if (millis() - last_watchdog_feed > 1000) { // Feed every second
    esp_task_wdt_reset();
    last_watchdog_feed = millis();
    ESP_LOGV(TAG, "LOOP: Watchdog fed at loop count %d, state=%s", 
             loop_count, this->state_ == StreamState::OFF ? "OFF" : "ON");
  }
  
  // Log PSRAM status every 10 seconds
  static uint32_t last_psram_log = 0;
  if (millis() - last_psram_log > 10000) {
    size_t psram_free = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
    size_t psram_used = this->psram_baseline_ - psram_free;
    int percent_remaining = (psram_free * 100) / this->psram_baseline_;
    // Internal RAM too: it is the scarcer of the two, and the one a reply ran out of.
    size_t internal_free = heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    size_t internal_largest = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    ESP_LOGI(TAG, "LOOP: PSRAM Free=%zuKB, Used=%zuKB (%d%% of baseline remaining), Internal Free=%zuKB, Largest=%zuKB",
             psram_free / 1024, psram_used / 1024, percent_remaining, internal_free / 1024,
             internal_largest / 1024);
    
    if (psram_free < 1024 * 1024) {
      ESP_LOGW(TAG, "LOOP: LOW MEMORY WARNING: PSRAM Free=%zuKB", psram_free / 1024);
    }
    
    last_psram_log = millis();
  }
  
  // Is the agent's voice still coming out of the speaker?
  //
  // has_buffered_data(), not is_running(): the speaker is started once per conversation
  // and stopped only at the end, so is_running() is true throughout and would never let
  // either of the checks below fire.
  const bool agent_speaking = this->speaker_is_active_ ||
                              (this->elevenlabs_speaker_ != nullptr &&
                               this->elevenlabs_speaker_->has_buffered_data());

  // The agent invoked end_call, or ElevenLabs closed the connection, which it does right
  // after end_call. Hang up -- but only once the agent has stopped talking.
  //
  // Nothing did this before: end_call arrives as an agent_tool_response, which was
  // logged and discarded, so asking Jarvis to end the call did nothing on the device.
  // ElevenLabs has no "conversation ended" client event to fall back on either; the
  // tool response and the close are the whole signal.
  if ((this->end_call_requested_ || this->connection_closed_) && this->state_ == StreamState::ON) {
    const uint32_t requested_ms =
        this->end_call_requested_ ? this->end_call_requested_ms_ : this->connection_closed_ms_;
    const uint32_t waited = millis() - requested_ms;
    // The grace is for a farewell that may still be on its way. A closed connection
    // brings no more audio, so only what is already queued is left to play.
    const bool no_more_audio = this->connection_closed_ || waited >= END_CALL_SPEECH_GRACE_MS;
    const bool farewell_done = !agent_speaking && no_more_audio;
    if (farewell_done || waited >= END_CALL_MAX_WAIT_MS) {
      ESP_LOGI(TAG, "LOOP: %s%s, ending conversation",
               this->end_call_requested_ ? "Agent invoked end_call" : "ElevenLabs closed the connection",
               farewell_done ? " and the agent has finished speaking" : " (gave up waiting for it to finish)");
      this->stop_stream();
      return;
    }
  }

  // An announcement hangs up if nobody answers it.
  //
  // The clock is held at zero, rather than merely reset, for as long as there is any
  // reason to believe the exchange is still alive: the agent has yet to say anything,
  // its audio is still playing, or the speaker has only just fallen quiet. It starts
  // running at the first moment none of that is true, and vad_score pushes it back
  // whenever the service thinks it can hear somebody (see parse_json_message_from_buffer).
  // So the window measures silence in the room after the announcement, which is the
  // thing actually being asked about.
  if (this->awaiting_response_ && this->response_window_ms_ > 0 && this->state_ == StreamState::ON) {
    // Nothing else bounds an announcement that never gets off the ground -- if the agent
    // produces no audio at all, "the agent is still busy" stays true forever and the
    // socket is left open on a conversation nobody in the room is aware of. The bound is
    // loose on purpose: it has to cover the signed URL round trip, the LLM and the first
    // sentence of speech, and it only exists to catch outright failure.
    if (!this->agent_has_spoken_ &&
        millis() - this->connection_start_time_ >= ANNOUNCEMENT_FIRST_AUDIO_TIMEOUT_MS) {
      ESP_LOGW(TAG, "LOOP: Announcement produced no audio within %" PRIu32 "ms, ending conversation",
               ANNOUNCEMENT_FIRST_AUDIO_TIMEOUT_MS);
      this->awaiting_response_ = false;
      this->silence_started_ms_ = 0;
      this->stop_stream();
      return;
    }

    const bool agent_busy = !this->agent_has_spoken_ || agent_speaking;
    if (agent_busy) {
      this->silence_started_ms_ = 0;
    } else if (this->silence_started_ms_ == 0) {
      this->silence_started_ms_ = millis();
      ESP_LOGD(TAG, "LOOP: Room is quiet, giving a reply %" PRIu32 "ms before hanging up",
               this->response_window_ms_);
    } else if (millis() - this->silence_started_ms_ >= this->response_window_ms_) {
      ESP_LOGI(TAG, "LOOP: No reply within %" PRIu32 "ms of the announcement, ending conversation",
               this->response_window_ms_);
      this->awaiting_response_ = false;
      this->silence_started_ms_ = 0;
      this->stop_stream();
      return;
    }
  }

  // Send periodic heartbeat when connected
  if (this->client_ && this->state_ == StreamState::ON && !this->speaker_is_active_) {
    uint32_t heartbeat_elapsed = millis() - this->last_heartbeat_;
    if (heartbeat_elapsed > 10000) {  // 10 seconds instead of 20
      ESP_LOGD(TAG, "LOOP: Sending heartbeat ping after %" PRIu32 "ms", heartbeat_elapsed);
      this->send_ping();
      this->last_heartbeat_ = millis();
    }
  }
  
  // Renew signed URL periodically for fast connections
  this->renew_signed_url_if_needed();
}

bool ElevenLabsStream::start_stream() {
  return start_stream("", 0);
}

bool ElevenLabsStream::start_stream(const std::string &initial_message) {
  return start_stream(initial_message, 0);
}

bool ElevenLabsStream::start_stream(const std::string &initial_message, uint32_t timeout_ms) {
  ESP_LOGI(TAG, "=== START_STREAM CALLED ===");
  ESP_LOGD(TAG, "START_STREAM: Current state=%s", stream_state_to_string(this->state_));
  ESP_LOGD(TAG, "START_STREAM: Agent ID='%s'", this->agent_id_.c_str());
  ESP_LOGD(TAG, "START_STREAM: Initial message='%s', timeout=%" PRIu32 " ms", initial_message.c_str(), timeout_ms);

  // Refuse before touching any state.
  //
  // These checks used to sit below the assignments, so a rejected start still reset
  // agent_has_spoken_, re-armed the reply window and moved connection_start_time_ on
  // the conversation already in progress -- leaving a live call convinced the agent had
  // never spoken, which stalls its window until the no-audio timeout kills it.
  //
  // `starting_` covers the gap the state enum does not. StreamState is OFF/ON only, and
  // ON is not reached until about 1.75s after the socket opens, so a second announce
  // inside that window would otherwise reach connect() again and destroy the websocket
  // client from this task while the websocket task is still using it.
  if (this->state_ == StreamState::ON) {
    ESP_LOGW(TAG, "START_STREAM: Cannot start stream - already ON");
    return false;
  }
  if (this->starting_) {
    ESP_LOGW(TAG, "START_STREAM: Cannot start stream - a connection is already being established");
    return false;
  }

  // Store the initial message and response window for this session
  this->initial_message_ = initial_message;
  this->response_window_ms_ = timeout_ms;
  this->awaiting_response_ = timeout_ms > 0;
  this->agent_has_spoken_ = false;
  this->silence_started_ms_ = 0;
  this->end_call_requested_ = false;
  this->connection_closed_ = false;
  const uint32_t generation = ++this->connection_generation_;
  // Event ids count up from the start of each conversation.
  this->interrupted_event_id_ = -1;
  this->opening_line_done_ = false;
  this->starting_ = true;

  this->connection_start_time_ = millis();
  ESP_LOGD(TAG, "START_STREAM: Connection start time set to %" PRIu32, this->connection_start_time_);

  ESP_LOGD(TAG, "SET_STATE: Triggering replying events (%zu triggers)", this->on_replying_triggers_.size());
  for (auto *trigger : this->on_replying_triggers_) {
    trigger->trigger();
  }

  ESP_LOGI(TAG, "START_STREAM: Starting ElevenLabs stream...");

  ESP_LOGD(TAG, "START_STREAM: Connecting to ElevenLabs...");
  bool connected = this->client_->connect(
    this->signed_url_,
    [this](uint8_t* buffer, size_t length) { 
      this->parse_json_message_from_buffer(buffer, length); 
    },
    [this]() { 
      this->set_timeout(
        "send_conversation_init", 
        1,
        [this]() {
          this->send_conversation_init();
        });
      
      int current_time = millis();
      int time_since_connect_start = current_time - this->connection_start_time_;
      int grace_period = 1750;
      int timeout_duration = std::max(1, grace_period - time_since_connect_start);

      ESP_LOGD(TAG, "WS_EVENT: Starting microphone enable timeout: %u ms, %u ms grace period, %u ms since connection start, %u ms current time", timeout_duration, grace_period, time_since_connect_start, current_time);

      this->set_timeout(
        "enable_microphone", 
        timeout_duration,
        [this]() {
          ESP_LOGD(TAG, "WS_EVENT: Setting state to ON");

          this->set_state(StreamState::ON);
          this->starting_ = false;  // Connection established; start_stream may be called again
          this->speaker_is_active_ = false; // Mark speaker as inactive
          
          ESP_LOGD(TAG, "SET_STATE: Starting microphone capture");
          this->microphone_->start();

          ESP_LOGD(TAG, "SET_STATE: Triggering start events (%zu triggers)", this->on_start_triggers_.size());
          for (auto *trigger : this->on_start_triggers_) {
            trigger->trigger();
          }
        });
    },
    // Reported on the websocket's own task, like an error, and hanging up stops and
    // destroys the client, so it is handled on the main loop too.
    [this, generation]() {
      this->defer([this, generation]() { this->handle_websocket_disconnected_(generation); });
    },
    // A websocket error is reported on the websocket's own task, and handle_error
    // disconnects, which destroys the client. Done from that task, it freed the event
    // loop while the client was still dispatching the event: ESP-IDF refused the stop
    // ("Client cannot be stopped from websocket task") but the destroy went ahead, and
    // the next event-loop call asserted on freed memory and rebooted the device. That
    // is what a dropped connection did mid-reply. So handle it on the main loop.
    [this, generation](const std::string& err) {
      this->defer([this, generation, err]() {
        // An error from a connection that was stopped and replaced must not end the new one.
        if (generation == this->connection_generation_) {
          this->handle_error(err);
        }
      });
    }
  );
  if (!connected) {
    ESP_LOGE(TAG, "START_STREAM: Failed to connect to ElevenLabs WebSocket");
    this->handle_error("Failed to connect to ElevenLabs WebSocket");
    return false;
  }
  ESP_LOGD(TAG, "=== START_STREAM COMPLETE ===");
  return true;
}

// The user talked over the agent, and it abandoned the reply it was giving.
//
// The reply's audio is already on its way -- part of it queued in the speaker's 60 s
// buffer, the rest still arriving -- and nothing is ever sent to take it back. The
// device has to drop it itself, or Jarvis talks on over the user and the abandoned
// reply plays in full before the one that answers them.
void ElevenLabsStream::stop_interrupted_reply_(int64_t event_id) {
  if (event_id > this->interrupted_event_id_) {
    this->interrupted_event_id_ = event_id;
  }

  // Stopping is the speaker's only way to discard what it has queued. It restarts on the
  // next reply's first write (see decode_and_play_base64_audio), and that reply gets a
  // fresh prebuffer, because it starts into an empty pipeline just as the first one does.
  this->discard_reply_prebuffer_();
  if (this->elevenlabs_speaker_ != nullptr && this->elevenlabs_speaker_->is_running()) {
    this->elevenlabs_speaker_->stop();
  }

  if (this->speaker_is_active_) {
    ESP_LOGI(TAG, "INTERRUPTED: Setting speaker_is_active_ = false");
    this->speaker_is_active_ = false;
    this->opening_line_done_ = true;
    for (auto *trigger : this->on_listening_triggers_) {
      trigger->trigger();
    }
  }
}

void ElevenLabsStream::stop_stream() {
  ESP_LOGI(TAG, "=== STOP_STREAM CALLED ===");
  ESP_LOGI(TAG, "STOP_STREAM: Stopping ElevenLabs stream...");
  
  // Cancel any pending timeouts to prevent issues on restart
  this->cancel_timeout("enable_microphone");
  this->cancel_timeout("audio_output_callback");
  
  // Stop microphone first to prevent any interference during cleanup
  if (this->microphone_ && this->microphone_->is_running()) {
    ESP_LOGD(TAG, "STOP_STREAM: Stopping microphone capture");
    this->microphone_->stop();
    ESP_LOGD(TAG, "STOP_STREAM: Microphone stopped");
  }
  
  // Stop the speaker so the next conversation starts from an empty buffer.
  //
  // This only reset the bookkeeping below and left the speaker running, so whatever
  // was still queued -- plus the resampler's filter state -- carried into the next
  // conversation. The next reply then appended behind that residue and its opening
  // syllable came out doubled: "Na- Naturally". It was intermittent, roughly one run
  // in ten, which is exactly how a leftover-buffer bug behaves: it depends on how much
  // was still queued when the previous conversation happened to end.
  //
  // The conversation is over, so discarding anything still queued is correct.
  // Release anything still held in the prebuffer first. A reply shorter than the
  // prebuffer threshold would otherwise never be played at all -- held back waiting
  // for a cushion that never arrives, then discarded here.
  bool flushed = false;
  if (this->elevenlabs_speaker_ != nullptr) {
    LockGuard lock(this->reply_prebuffer_lock_);
    if (this->reply_held_) {
      ESP_LOGD(TAG, "STOP_STREAM: Flushing %zu prebuffered bytes before stopping",
               this->reply_prebuffer_.size());
      this->release_reply_prebuffer_();
      flushed = true;
    }
  }
  if (flushed) {
    uint32_t drain_deadline = millis() + SPEAKER_DRAIN_TIMEOUT_MS;
    while (this->elevenlabs_speaker_->has_buffered_data() && millis() < drain_deadline) {
      delay(10);
    }
  }

  if (this->elevenlabs_speaker_ != nullptr && this->elevenlabs_speaker_->is_running()) {
    ESP_LOGD(TAG, "STOP_STREAM: Stopping speaker to discard leftover audio");
    this->elevenlabs_speaker_->stop();
  }

  this->discard_reply_prebuffer_();

  // Reset speaker state completely
  this->speaker_is_active_ = false;
  this->speaker_start_time_ = 0;
  this->speaker_end_time_ = 0;
  this->accumulated_duration_ms_ = 0;
  ESP_LOGD(TAG, "STOP_STREAM: Speaker activity tracking reset");

  // Clear the announcement window too, so a conversation started afterwards by the wake
  // word cannot inherit a stale one and hang itself up mid-sentence.
  this->awaiting_response_ = false;
  this->agent_has_spoken_ = false;
  this->silence_started_ms_ = 0;
  this->response_window_ms_ = 0;
  this->end_call_requested_ = false;
  this->connection_closed_ = false;
  this->starting_ = false;
  
  // Disconnect WebSocket client
  if (this->client_) {
    this->client_->disconnect();
  }
  
  this->set_state(StreamState::OFF);
  ESP_LOGD(TAG, "STOP_STREAM: Triggering end events (%zu triggers)", this->on_end_triggers_.size());
  for (auto *trigger : this->on_end_triggers_) {
    trigger->trigger();
  }
  ESP_LOGD(TAG, "=== STOP_STREAM COMPLETE ===");
}

void ElevenLabsStream::renew_signed_url_if_needed() {
  if (!this->client_) {
    return;
  }
  
  // Check if WiFi is connected before attempting HTTP requests
  if (!network::is_connected()) {
    ESP_LOGV(TAG, "RENEW: Skipping renewal - WiFi not connected");
    return;
  }
  
  uint32_t current_time = millis();
  bool should_renew = false;
  if (this->signed_url_.empty()) {
    ESP_LOGD(TAG, "RENEW: No signed URL available, will renew");
    should_renew = true;
  } else if (current_time - this->last_signed_url_renewal_ >= this->signed_url_renewal_interval_) {
    uint32_t elapsed_minutes = (current_time - this->last_signed_url_renewal_) / 60000;
    ESP_LOGI(TAG, "RENEW: Signed URL renewal interval reached (%" PRIu32 " minutes elapsed)", elapsed_minutes);
    should_renew = true;
  }
  if (should_renew) {
    ESP_LOGI(TAG, "RENEW: Renewing signed URL for fast connections...");
    std::string signed_url;
    if (this->client_->get_signed_url(signed_url)) {
      this->last_signed_url_renewal_ = current_time;
      this->signed_url_ = signed_url;
      ESP_LOGI(TAG, "RENEW: Signed URL renewed successfully");
    } else {
      ESP_LOGW(TAG, "RENEW: Failed to renew signed URL");
      this->signed_url_.clear();
    }
  }
}

bool ElevenLabsStream::send_websocket_message(const std::string &message) {
  if (!this->client_ || !this->client_->is_connected() || message.empty()) {
    ESP_LOGW(TAG, "SEND_WS_MSG: Cannot send message - WebSocket not connected or message empty");
    return false;
  }
  if (!this->client_->send_message(message)) {
    ESP_LOGE(TAG, "SEND_WS_MSG: Failed to send WebSocket message");
    return false;
  }
  return true;
}

void ElevenLabsStream::parse_json_message_from_buffer(uint8_t *buffer, size_t length) {
  // Log PSRAM before parsing
  size_t psram_free_before = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
  ESP_LOGD(TAG, "PARSE_JSON_BUF: Processing message, length=%zu, PSRAM Free=%zuKB", 
           length, psram_free_before / 1024);
  
  // Fast path for audio frames: extract the base64 payload without parsing the JSON.
  //
  // Audio arrives as {"type":"audio","audio_event":{"audio_base_64":"<~100KB>",...}}.
  // Handing that to ArduinoJson reliably failed with NoMemory and threw the frame
  // away -- each loss being a chunk of speech the speaker never got, which is what
  // made replies stutter. Measured: a 105KB frame, a 211KB pool that allocated in
  // full, and 2176KB contiguous PSRAM still free, yet deserialization reported
  // NoMemory. The payload is copied into the pool regardless of the zero-copy cast.
  //
  // The payload is a base64 string with no escapes, so its bounds can be found by
  // scanning. That avoids allocating any document for the largest, most frequent
  // messages. Everything else -- small control frames -- still goes through the
  // parser below, where correctness matters more than bytes.
  static const char AUDIO_KEY[] = "\"audio_base_64\"";
  const size_t AUDIO_KEY_LEN = sizeof(AUDIO_KEY) - 1;
  static const char EVENT_ID_KEY[] = "\"event_id\"";
  const size_t EVENT_ID_KEY_LEN = sizeof(EVENT_ID_KEY) - 1;
  const char* haystack = reinterpret_cast<const char*>(buffer);
  const char* end = haystack + length;
  // The key appears early in the frame, so this scans a few bytes in practice.
  const char* key_pos = find_json_key(haystack, end, AUDIO_KEY, AUDIO_KEY_LEN);
  if (key_pos != nullptr) {
    const char* p = key_pos + AUDIO_KEY_LEN;
    while (p < end && *p != ':') p++;          // key -> colon
    while (p < end && *p != '"') p++;          // colon -> opening quote
    if (p < end) {
      const char* value_start = p + 1;
      const char* value_end = static_cast<const char*>(memchr(value_start, '"', end - value_start));
      if (value_end != nullptr && value_end > value_start) {
        // decode_and_play_base64_audio takes a C string; terminate in place. The
        // buffer belongs to the websocket assembler and is reset after this returns.
        size_t payload_len = value_end - value_start;
        // The event_id sits on either side of the payload; skip the payload itself.
        int64_t event_id = find_json_integer(value_end, end, EVENT_ID_KEY, EVENT_ID_KEY_LEN);
        if (event_id < 0) {
          event_id = find_json_integer(haystack, key_pos, EVENT_ID_KEY, EVENT_ID_KEY_LEN);
        }
        if (this->is_from_interrupted_reply_(event_id)) {
          ESP_LOGD(TAG, "PARSE_JSON_BUF: Dropping audio of interrupted reply (event %" PRId64 ")", event_id);
          return;
        }
        *const_cast<char*>(value_end) = '\0';
        ESP_LOGD(TAG, "PARSE_JSON_BUF: Audio fast path, payload=%zu bytes, event %" PRId64 " (frame %zu)",
                 payload_len, event_id, length);
        this->last_audio_time_ = millis();
        this->decode_and_play_base64_audio(value_start);
        return;
      }
    }
    ESP_LOGW(TAG, "PARSE_JSON_BUF: audio_base_64 present but unparseable; falling back to JSON");
  }

  // Use new JsonDeserializer class
  auto json_doc = JsonDeserializer::parse(buffer, length);
  if (!json_doc) {
    ESP_LOGE(TAG, "PARSE_JSON_BUF: Failed to parse JSON buffer of length %zu", length);
    return;
  }
  
  // Log PSRAM after parsing
  size_t psram_free_after = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
  size_t psram_delta = psram_free_before - psram_free_after;
  ESP_LOGD(TAG, "PARSE_JSON_BUF: JSON parsed, PSRAM Free=%zuKB (-%zuKB)", 
           psram_free_after / 1024, psram_delta / 1024);
  JsonObject root = json_doc->as<JsonObject>();
  const char* type = root["type"];
  if (!type) {
    ESP_LOGW(TAG, "PARSE_JSON_BUF: Message missing type field");
    ESP_LOGD(TAG, "PARSE_JSON_BUF: Available root fields:");
    for (JsonPair kv : root) {
      ESP_LOGD(TAG, "PARSE_JSON_BUF:   - %s", kv.key().c_str());
    }
    return;
  }
  
  ESP_LOGV(TAG, "PARSE_JSON_BUF: Message type: '%s'", type);
  
  // Handle conversation_initiation_metadata
  if (strcmp(type, "conversation_initiation_metadata") == 0) {
    ESP_LOGD(TAG, "PARSE_JSON_BUF: Processing conversation_initiation_metadata");
    JsonObject metadata = root["conversation_initiation_metadata_event"];
    if (metadata) {
      ESP_LOGD(TAG, "PARSE_JSON_BUF: Found conversation_initiation_metadata_event");
      const char* conversation_id = metadata["conversation_id"];
      const char* agent_output_format = metadata["agent_output_audio_format"];
      const char* user_input_format = metadata["user_input_audio_format"];
      
      ESP_LOGD(TAG, "PARSE_JSON_BUF: conversation_id=%s", conversation_id ? conversation_id : "NULL");
      ESP_LOGD(TAG, "PARSE_JSON_BUF: agent_output_format=%s", agent_output_format ? agent_output_format : "NULL");
      ESP_LOGD(TAG, "PARSE_JSON_BUF: user_input_format=%s", user_input_format ? user_input_format : "NULL");
      
      if (conversation_id) { //we don't listen right now temporarily - this has always been disabled, since we are only testing playback for the initial message right now.
        this->conversation_id_ = conversation_id;
        ESP_LOGI(TAG, "PARSE_JSON_BUF: Conversation initiated: %s", conversation_id);
        this->send_device_note();
        
        // Store audio formats
        if (agent_output_format) {
          this->agent_output_audio_format_ = agent_output_format;
          ESP_LOGD(TAG, "PARSE_JSON_BUF: Agent output format: %s", agent_output_format);
        }
        if (user_input_format) {
          this->user_input_audio_format_ = user_input_format;
          ESP_LOGD(TAG, "PARSE_JSON_BUF: User input format: %s", user_input_format);
        }
          
        // Configure the speaker with the correct input format
        if (!this->activation_speaker_audio_stream_infoset_) {
          this->activation_speaker_audio_stream_info = this->activation_speaker_->get_audio_stream_info();
          this->activation_speaker_audio_stream_infoset_ = true;

          ESP_LOGI(TAG, 
            "PARSE_JSON_BUF: Initial audio stream info set: %" PRIu32 " Hz, %d channels, %d bits per sample", 
            this->activation_speaker_audio_stream_info.get_sample_rate(),
            this->activation_speaker_audio_stream_info.get_channels(),
            this->activation_speaker_audio_stream_info.get_bits_per_sample());
        
          // while the speaker is running, do not change the audio stream info
          while (this->activation_speaker_->is_running() || this->elevenlabs_speaker_->is_running() || this->activation_speaker_->has_buffered_data() || 
                 this->elevenlabs_speaker_->has_buffered_data())
          {
            ESP_LOGD(TAG, "PARSE_JSON_BUF: Waiting for activation speaker to stop before changing audio stream info");
            delay(100); // Wait until the speaker is stopped
          }
          
          // The stream info is applied unconditionally just below, on every
          // conversation. Setting it here as well meant two calls in quick succession
          // on the first conversation after boot, and a second set_audio_stream_info()
          // can restart a speaker that already has audio queued -- which is heard as
          // the opening syllable played twice ("Na- Naturally"). One call, one place.
        }

        // Let the activation chime finish before any reply audio is queued.
        //
        // The chime plays on activation_speaker while the reply plays on
        // elevenlabs_speaker, and both feed the same i2s output. Overlapping them
        // costs the first moment of speech: observed as a gap between "Naturally" and
        // "sir", or a doubled opening syllable, always inside the first second and
        // roughly one run in five.
        //
        // The block above waits for exactly this, but it is guarded by
        // activation_speaker_audio_stream_infoset_, which is set on the first
        // conversation after boot and never cleared -- so every subsequent
        // conversation raced the chime. Wait here on every conversation.
        {
          uint32_t chime_deadline = millis() + ACTIVATION_CHIME_TIMEOUT_MS;
          bool waited = false;
          while ((this->activation_speaker_->is_running() || this->activation_speaker_->has_buffered_data()) &&
                 millis() < chime_deadline) {
            waited = true;
            delay(10);
          }
          if (waited) {
            ESP_LOGD(TAG, "PARSE_JSON_BUF: Waited for the activation chime to finish before playing the reply");
          }

          // Then give the i2s peripheral time to actually drain.
          //
          // The loop above asks the RESAMPLER whether it is done, but both speakers
          // feed one shared i2s_audio_speaker, and i2s keeps emitting for a short
          // while after the resampler reports empty. Reply audio starting inside that
          // window collides with the chime tail, which is heard as a gap partway
          // through the first word -- the last artifact still failing 2 runs in 10,
          // with an identical signature every time.
          //
          // There is no handle on the shared i2s device from here, so this is a fixed
          // settle time rather than a state check. It costs the same delay on every
          // reply, which is the price of not having something better to poll.
          delay(I2S_DRAIN_SETTLE_MS);
        }

        // Bring the speaker up NOW, before any audio arrives, and do it on every
        // conversation rather than only the first.
        //
        // Starting it lazily on the first chunk is inherently racy and the race is
        // audible either way: writing before it is running loses the opening syllable
        // ("Naturally" as "urally"), while starting and waiting inside the write path
        // instead produced a repeat ("Na-naturally"). Doing it here removes the
        // transition from the audio path entirely -- by the time the first frame
        // lands, the speaker has been running for a while.
        //
        // Deliberately outside the infoset_ guard above, which only fires once per
        // boot; every conversation needs a running speaker.
        if (this->elevenlabs_speaker_ != nullptr) {
          // Reapply the stream info every conversation, not just the first.
          //
          // stop_stream() now stops the speaker between conversations, and a stopped
          // speaker does not necessarily retain the input rate configured for it. The
          // original call sits inside the infoset_ guard above, which fires once per
          // boot, so every later conversation started a speaker that had never been
          // told the agent's format again. Reconfiguring before start() is cheap and
          // removes the guesswork.
          this->set_speaker_stream_info_to_elevenlabs_format();

          if (!this->elevenlabs_speaker_->is_running()) {
            ESP_LOGI(TAG, "PARSE_JSON_BUF: Starting elevenlabs speaker ahead of the first audio frame");
            this->elevenlabs_speaker_->start();
          }
        }
      } else {
        ESP_LOGW(TAG, "PARSE_JSON_BUF: No conversation_id in metadata");
      }
    } else {
      ESP_LOGW(TAG, "PARSE_JSON_BUF: No conversation_initiation_metadata_event found");
    }
    return;
  }
  
  // Handle audio events (corrected type name)
  if (strcmp(type, "audio") == 0) {
    JsonObject audio = root["audio_event"];
    if (audio) {
      const char* audio_base64 = audio["audio_base_64"];
      int64_t event_id = audio["event_id"] | static_cast<int64_t>(-1);
      if (this->is_from_interrupted_reply_(event_id)) {
        ESP_LOGD(TAG, "AUDIO_EVENT: Dropping audio of interrupted reply (event %" PRId64 ")", event_id);
        return;
      }

      if (audio_base64) {
        size_t base64_len = strlen(audio_base64);
        size_t psram_before_audio = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
        ESP_LOGD(TAG, "AUDIO_EVENT: Processing audio chunk, base64_len=%zu, PSRAM Free=%zuKB", 
                 base64_len, psram_before_audio / 1024);
        
        // Update timing for state management
        this->last_audio_response_time_ = millis();

        // speaker_is_active_ and the replying triggers are handled inside
        // decode_and_play_base64_audio, which both this branch and the fast path share.

        // Decode base64 audio data and play it immediately
        bool decode_success = this->decode_and_play_base64_audio(audio_base64);
        if (!decode_success) {
          ESP_LOGW(TAG, "PARSE_JSON_BUF: Failed to decode audio data");
        }
        
        // Log PSRAM after audio processing
        size_t psram_after_audio = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
        size_t psram_audio_delta = psram_before_audio - psram_after_audio;
        ESP_LOGD(TAG, "AUDIO_EVENT: Audio processed, PSRAM Free=%zuKB (-%zuKB)", 
                 psram_after_audio / 1024, psram_audio_delta / 1024);
      }
    }
    return;
  }
  
  // Handle user transcript
  if (strcmp(type, "user_transcript") == 0) {
    ESP_LOGD(TAG, "PARSE_JSON_BUF: Processing user_transcript");
    JsonObject transcript = root["user_transcription_event"];
    if (transcript) {
      const char* user_transcript = transcript["user_transcript"];
      if (user_transcript) {
        ESP_LOGI(TAG, "PARSE_JSON_BUF: User transcript: '%s'", user_transcript);

        // Somebody answered the announcement, so stop policing it. A transcript is the
        // one unambiguous signal available -- vad_score only ever says something
        // speech-shaped was heard -- and past this point the exchange is an ordinary
        // conversation that should live or die by the agent's own settings, not by a
        // three second window meant to catch an empty room.
        if (this->awaiting_response_ && user_transcript[0] != '\0') {
          ESP_LOGI(TAG, "PARSE_JSON_BUF: Announcement was answered, dropping the reply window");
          this->awaiting_response_ = false;
          this->silence_started_ms_ = 0;
        }
      } else {
        ESP_LOGW(TAG, "PARSE_JSON_BUF: No user_transcript in user_transcription_event");
      }
    } else {
      ESP_LOGW(TAG, "PARSE_JSON_BUF: No user_transcription_event found");
    }
    return;
  }
  
  // Handle agent response
  if (strcmp(type, "agent_response") == 0) {
    ESP_LOGD(TAG, "PARSE_JSON_BUF: Processing agent_response");
    JsonObject response = root["agent_response_event"];
    if (response) {
      const char* agent_response = response["agent_response"];
      if (agent_response) {
        ESP_LOGI(TAG, "PARSE_JSON_BUF: Agent response: '%s'", agent_response);
        // Could trigger an event here for response handling
      } else {
        ESP_LOGW(TAG, "PARSE_JSON_BUF: No agent_response in agent_response_event");
      }
    } else {
      ESP_LOGW(TAG, "PARSE_JSON_BUF: No agent_response_event found");
    }
    return;
  }
  
  // Handle VAD score
  if (strcmp(type, "vad_score") == 0) {
    JsonObject vad = root["vad_score_event"];
    if (vad) {
      float vad_score = vad["vad_score"] | 0.0f;
      if(this->speaker_is_active_) {
        return; // Skip invalid scores
      }

      float led_threshold = 0.25f;
      if(vad_score > led_threshold) {
        if(this->last_vad_score_ <= led_threshold) {
          for (auto *trigger : this->on_listening_triggers_) {
              trigger->trigger();
          }
        }
      } else {
        if(this->last_vad_score_ > led_threshold) {
          for (auto *trigger : this->on_processing_triggers_) {
              trigger->trigger();
          }
        }
      }

      this->last_vad_score_ = vad_score;

      // Hold off the announcement hang-up while the service thinks it can hear someone.
      //
      // Deliberately a stricter threshold than the ring's 0.25. The LED is meant to be
      // twitchy -- lighting up early feels responsive and costs nothing if it is wrong
      // -- but the same twitchiness applied here would let a fridge hum or a passing car
      // hold the call open indefinitely. This only needs to catch a person starting to
      // answer, and a false negative merely ends a conversation nobody was having.
      if (this->awaiting_response_ && vad_score >= ANNOUNCEMENT_SPEECH_THRESHOLD) {
        if (this->silence_started_ms_ != 0) {
          ESP_LOGD(TAG, "PARSE_JSON_BUF: Speech detected (VAD %.2f), holding the announcement open",
                   vad_score);
        }
        this->silence_started_ms_ = 0;
      }

      ESP_LOGD(TAG, "PARSE_JSON_BUF: VAD score: %.2f", vad_score);
    } else {
      ESP_LOGD(TAG, "PARSE_JSON_BUF: No vad_score_event found");
    }
    return;
  }
  
  // Handle interruption
  if (strcmp(type, "interruption") == 0) {
    ESP_LOGD(TAG, "PARSE_JSON_BUF: Processing interruption event");
    JsonObject interruption = root["interruption_event"];
    if (interruption) {
      int64_t event_id = interruption["event_id"] | static_cast<int64_t>(-1);
      ESP_LOGI(TAG, "PARSE_JSON_BUF: Agent was interrupted (event %" PRId64 ")", event_id);
      this->stop_interrupted_reply_(event_id);
    } else {
      ESP_LOGW(TAG, "PARSE_JSON_BUF: No interruption_event found");
    }
    return;
  }
  
  // Handle ping with proper response
  if (strcmp(type, "ping") == 0) {
    JsonObject ping = root["ping_event"];
    if (ping) {
      uint32_t event_id = ping["event_id"] | 0;
      uint32_t ping_ms = ping["ping_ms"] | 0;
      
      // Send pong response with event_id
      std::string pong_message = json::build_json([event_id](JsonObject root) {
        root["type"] = "pong";
        root["event_id"] = event_id;
      });
      this->send_websocket_message(pong_message);
    } else {
      ESP_LOGW(TAG, "PARSE_JSON_BUF: No ping_event found");
    }
    return;
  }
  
  // MCP tool calls are sent to every client, because the agent's client events include them
  // for the apps, which show Jarvis thinking while one runs. The speaker has no use for
  // them, and their results carry whatever the tools returned -- email summaries, calendar
  // entries -- so they are handled before json_str below and logged by tool name and state
  // only, never in full, which the unknown-type fallback would otherwise do at WARN.
  if (strcmp(type, "mcp_tool_call") == 0) {
    JsonObject mcp_tool_call = root["mcp_tool_call"];
    const char* tool_name = mcp_tool_call ? mcp_tool_call["tool_name"].as<const char*>() : nullptr;
    const char* state = mcp_tool_call ? mcp_tool_call["state"].as<const char*>() : nullptr;
    ESP_LOGD(TAG, "PARSE_JSON_BUF: Ignoring mcp_tool_call (%s, %s)", tool_name ? tool_name : "NULL",
             state ? state : "NULL");
    return;
  }

  // The reply's text, streamed a few words at a time alongside its audio. The speaker
  // only plays the audio, and agent_response carries the finished text anyway. The
  // unknown-type fallback below logged every part in full at WARN, dozens per reply,
  // and the logger stalled for 100 ms at a time writing them out mid-playback.
  if (strcmp(type, "agent_chat_response_part") == 0) {
    return;
  }

  std::string json_str = JsonDeserializer::to_string(root);
  if (strcmp(type, "mcp_connection_status") == 0) {
    ESP_LOGD(TAG, "PARSE_JSON_BUF: Processing MCP connection status: '%s'", json_str.c_str());
    JsonObject status = root["mcp_connection_status"];
    //TODO: handle MCP processing
    return;
  }

  if(strcmp(type, "agent_tool_response") == 0) {
    ESP_LOGD(TAG, "PARSE_JSON_BUF: Processing agent_tool_response: '%s'", json_str.c_str());
    JsonObject tool_response = root["agent_tool_response"];
    if (tool_response) {
      const char* tool_name = tool_response["tool_name"];
      ESP_LOGD(TAG, "PARSE_JSON_BUF: Tool response - Name: %s", 
               tool_name ? tool_name : "NULL");

      // end_call is the agent agreeing to hang up, and it is the only notice given:
      // ElevenLabs sends no conversation-ended event. Record it and let loop() do the
      // teardown once the farewell has played -- stop_stream() destroys the websocket
      // client, and this runs on the websocket's own task.
      if (tool_name != nullptr && strcmp(tool_name, "end_call") == 0) {
        ESP_LOGI(TAG, "PARSE_JSON_BUF: Agent invoked end_call; will end the conversation once it stops speaking");
        this->end_call_requested_ = true;
        this->end_call_requested_ms_ = millis();
      }
    } else {
      ESP_LOGW(TAG, "PARSE_JSON_BUF: No agent_tool_response_event found");
    }
    return;
  }
  
  // Log unknown message types for debugging
  ESP_LOGW(TAG, "PARSE_JSON_BUF: Unknown message type: '%s', JSON: %s", type, json_str.c_str());
}

// Handles errors, logs details, and triggers error automations.
void ElevenLabsStream::handle_error(const std::string &error_message) {
  ESP_LOGE(TAG, "=== ERROR HANDLER CALLED ===");
  ESP_LOGE(TAG, "ERROR: %s", error_message.c_str());
  
  // Invalidate signed URL on connection errors - it might be expired
  if (error_message.find("Failed to") != std::string::npos || 
      error_message.find("timeout") != std::string::npos ||
      error_message.find("connection") != std::string::npos) {
    ESP_LOGW(TAG, "ERROR: Connection-related error detected, invalidating signed URL");
    this->signed_url_.clear();
  }
  
  // A failed or dropped connection ends the conversation, so it is hung up in full.
  // This only disconnected and set the state to OFF, leaving the microphone running and
  // on_end unfired -- that came from the close event, which no longer hangs up a stream
  // that is already OFF -- so the LEDs stayed on and the wake word stayed off.
  this->stop_stream();
  ESP_LOGD(TAG, "ERROR: Triggering error events (%zu triggers)", this->on_error_triggers_.size());
  for (auto *trigger : this->on_error_triggers_) {
    ESP_LOGD(TAG, "ERROR: Triggering error event at %p with message: '%s'", trigger, error_message.c_str());
    trigger->trigger(error_message);
  }
  ESP_LOGD(TAG, "ERROR: All error events triggered");
  ESP_LOGE(TAG, "=== ERROR HANDLER COMPLETE ===");
}

// Sends the initial conversation setup message to ElevenLabs.
// See ElevenLabs API docs: https://docs.elevenlabs.io/api-reference/convai
void ElevenLabsStream::send_conversation_init() {
  ESP_LOGD(TAG, "SEND_CONV_INIT: Sending conversation initialization");
  
  // Send initial conversation setup message using ESPHome's JSON builder
  std::string message = json::build_json([this](JsonObject root) {
    root["type"] = "conversation_initiation_client_data";
    
    // Add conversation_config_override as specified in the documentation
    JsonObject conversation_config = root["conversation_config_override"].to<JsonObject>();
    
    // Agent configuration
    JsonObject agent = conversation_config["agent"].to<JsonObject>();
    
    // TTS configuration
    JsonObject tts = conversation_config["tts"].to<JsonObject>();
    
    // Language configuration
    // Use custom initial message if provided, otherwise use empty string
    agent["first_message"] = this->initial_message_.empty() ? "" : this->initial_message_.c_str();

    // Nothing about the silence window is sent here. turn.silence_end_call_timeout is
    // not in the overridable set, and ElevenLabs errors a conversation that arrives with
    // an override it does not accept -- so asking for it would not merely be ignored, it
    // would take the announcement down with it. The window is timed on the device
    // instead, off the vad_score events the agent already sends. See loop().
  });
  
  ESP_LOGD(TAG, "SEND_CONV_INIT: Sending conversation init: %s", message.c_str());
  this->send_websocket_message(message);
  ESP_LOGD(TAG, "SEND_CONV_INIT: Conversation init sent");
}

// Tells the agent which device it is talking through (see DEVICE_NOTE). Sent once the
// conversation exists, since a contextual update before it has nowhere to go.
void ElevenLabsStream::send_device_note() {
  std::string message = json::build_json([](JsonObject root) {
    root["type"] = "contextual_update";
    root["text"] = DEVICE_NOTE;
  });
  this->send_websocket_message(message);
}

// Sends a ping message to the ElevenLabs WebSocket for keepalive.
void ElevenLabsStream::send_ping() {
  // Send WebSocket ping frame using ESPHome's JSON builder with proper event_id and timing
  static uint32_t ping_event_id = 1;
  uint32_t ping_ms = millis();
  
  uint32_t current_event_id = ping_event_id++;
  
  std::string message = json::build_json([current_event_id, ping_ms](JsonObject root) {
    root["type"] = "ping";
    JsonObject ping_event = root["ping_event"].to<JsonObject>();
    ping_event["event_id"] = current_event_id;
    ping_event["ping_ms"] = ping_ms;
  });
  
  this->send_websocket_message(message);
}

void ElevenLabsStream::handle_microphone_data(const std::vector<uint8_t> &data) {
  // Periodic logging to debug microphone state
  static uint32_t last_debug_log = 0;
  if (millis() - last_debug_log > 5000) { // Log every 5 seconds
    ESP_LOGD(TAG, "HANDLE_MIC: Debug - state=%s, speaker_is_active_=%s, activation_speaker_running=%s",
             this->state_ == StreamState::ON ? "ON" : "OFF",
             this->speaker_is_active_ ? "true" : "false",
             (this->activation_speaker_ && this->activation_speaker_->is_running()) ? "true" : "false");
    last_debug_log = millis();
  }

  // Only process microphone data if stream is ON, websocket is connected, and data is present
  if (this->state_ != StreamState::ON || !this->client_ || !this->client_->is_connected() || data.empty()) {
    ESP_LOGD(TAG, "HANDLE_MIC: Skipping - state=%s, client=%s, client connected=%s, data_empty=%s",
             this->state_ == StreamState::ON ? "ON" : "OFF",
             this->client_ ? "EXISTS" : "NULL",
             this->client_ && this->client_->is_connected() ? "YES" : "NO",
             data.empty() ? "YES" : "NO");
    return;
  }

  // The microphone stays open while the agent speaks.
  //
  // It used to be shut for as long as the speaker played. The agent's turn detection
  // can start a reply at a pause between two of the user's sentences, and the user
  // carries on talking -- but with the microphone shut, whatever they said while the
  // reply played never reached the agent. Its next answer was to half a sentence
  // ("Make it about six sentences long" arrived as "make sentences longer"), and a
  // reply that started after "Interesting." swallowed the actual question.
  //
  // With the microphone open, the agent hears the user carry on, abandons its reply
  // and sends an interruption (see stop_interrupted_reply_), exactly as on the phone.
  // Jarvis's own voice does not come back in: the XMOS front end cancels the speaker's
  // echo, using the audio this device sends it as the reference.
  //
  // That goes for the activation chime too. A second gate shut the microphone while
  // the chime's speaker had buffered data, but a resampler speaker reports its output
  // speaker's buffer as its own, and both resamplers feed the same i2s speaker -- so it
  // was shut whenever Jarvis spoke as well, and the user's words were still lost.
  //
  // The one exception is the conversation's first line. The front end does not cancel
  // it: in three runs out of three the greeting came back as the user's turn ("Hello,
  // Sam. How can I help?") and Jarvis answered himself, while not one later reply
  // leaked. Whatever state the XMOS is in as a call begins is beyond this firmware, but
  // the opening line is spoken before the user has had a turn, so shutting the
  // microphone for it alone loses nothing a reply could cut off.
  if (this->speaker_is_active_ && !this->opening_line_done_) {
    return;
  }

  // Validate input data size (must be multiple of 4 for 32-bit samples)
  if (data.size() % 4 != 0) {
    ESP_LOGW(TAG, "HANDLE_MIC: Invalid data size %zu, not multiple of 4", data.size());
    return;
  }

  size_t num_samples_32bit = data.size() / 4;
  const int32_t* samples_32bit = reinterpret_cast<const int32_t*>(data.data());
  
  // Pre-allocate or reuse buffers to avoid repeated allocations
  std::vector<int16_t> audio_samples;
  audio_samples.reserve(num_samples_32bit);
  
  // Convert 32-bit samples to 16-bit
  for (size_t i = 0; i < num_samples_32bit; i++) {
    int16_t sample16 = static_cast<int16_t>(samples_32bit[i] >> 16);
    audio_samples.push_back(sample16);
  }

  // Keep channel 0 of the XMOS front end's two, the one voice_assistant sends for
  // speech-to-text. It is the cleaned-up stream, with the speaker's echo cancelled.
  // Averaging it with channel 1, which feeds the wake word, let Jarvis's voice back in
  // once the microphone stayed open while he spoke: his greeting was transcribed as
  // the user's turn, and the tails of his replies interrupted him.
  std::vector<int16_t> mono_samples;
  size_t stereo_pairs = audio_samples.size() / 2;
  mono_samples.reserve(stereo_pairs);

  for (size_t i = 0; i < stereo_pairs; i++) {
    mono_samples.push_back(audio_samples[i * 2]);
  }

  // Log warning if we had odd number of samples (data loss)
  if (audio_samples.size() % 2 != 0) {
    ESP_LOGW(TAG, "HANDLE_MIC: Odd number of samples (%zu), last sample dropped", audio_samples.size());
  }

  // Validate we have processed samples
  if (mono_samples.empty()) {
    ESP_LOGW(TAG, "HANDLE_MIC: No mono samples produced from %zu input samples", audio_samples.size());
    return;
  }

  // Convert audio data to bytes
  const uint8_t* audio_bytes = reinterpret_cast<const uint8_t*>(mono_samples.data());
  size_t audio_size = mono_samples.size() * sizeof(int16_t);

  // Encode audio as base64 for WebSocket transmission
  std::string audio_base64 = base64_encode(audio_bytes, audio_size);
  if (audio_base64.empty()) {
    ESP_LOGE(TAG, "HANDLE_MIC: Failed to encode %zu bytes of audio data to base64", audio_size);
    return;
  }

  ESP_LOGV(TAG, "HANDLE_MIC: Encoded %zu mono samples (%zu bytes) to base64 (%zu chars)", 
           mono_samples.size(), audio_size, audio_base64.length());

  // Send as user_audio_chunk according to protocol
  std::string message = json::build_json([&audio_base64](JsonObject root) {
    root["user_audio_chunk"] = audio_base64;
  });
  
  if (!this->send_websocket_message(message)) {
    ESP_LOGW(TAG, "HANDLE_MIC: Failed to send audio message via websocket");
  }
  // Nothing is stamped here on success. A timestamp taken at this point only records
  // that the microphone is streaming, which it does continuously from the moment the
  // socket opens -- it says nothing about whether anyone spoke. Treating it as "last
  // user input" is what made the original silence timeout never fire.
}

void ElevenLabsStream::set_state(StreamState new_state) {
  this->state_ = new_state;
  ESP_LOGD(TAG, "SET_STATE: State changed to %s", stream_state_to_string(new_state));
}

}  // namespace elevenlabs_stream
}  // namespace esphome