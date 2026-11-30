#include "a2dp.h"

#if defined(USE_ESP32) && defined(USE_A2DP)

#include "esphome/core/log.h"
#include <algorithm>
#include <cstring>
#include <memory>

#include "esp_heap_caps.h"

#ifdef USE_SOFTWARE_COEXISTENCE
#if defined(CONFIG_SW_COEXIST_ENABLE) || defined(CONFIG_ESP_COEX_SW_COEXIST_ENABLE) || \
    defined(CONFIG_BTDM_COEX_SUPPORT) || defined(CONFIG_BTDM_CONTROLLER_MODEM_SLEEP_EXT_WAKEUP)
#include "esp_coexist.h"
#define HAS_COEX_API
#endif
#include "esp_wifi.h"
#endif

#if defined(USE_A2DP_WIFI_PAUSE) || defined(USE_A2DP_ROAMING_SUPPRESSION)
#include "esphome/components/wifi/wifi_component.h"
#endif

static const char *const TAG = "a2dp";

static unsigned dma_largest_free_() {
  return (unsigned) heap_caps_get_largest_free_block(MALLOC_CAP_DMA);
}

namespace esphome::a2dp {

A2DP *global_a2dp = nullptr;

struct SavedPeer {
  uint8_t valid;
  esp_bd_addr_t bda;
};

static constexpr uint32_t A2DP_PEER_PREF_HASH = 0xA2D90001UL;
static constexpr uint32_t RECONNECT_INITIAL_DELAY_MS = 1000;
// Spacing between reconnect attempts. Long enough for an in-flight connection
// attempt to complete before the next one is issued, so retries don't spam the
// controller with ESP_ERR_INVALID_STATE while a connect is still in progress.
static constexpr uint32_t RECONNECT_RETRY_DELAY_MS = 3000;
static constexpr uint8_t RECONNECT_MAX_ATTEMPTS = 5;
static constexpr uint32_t DIAGNOSTICS_LOG_INTERVAL_MS = 10000;
static constexpr uint32_t BT_DISCONNECT_WARNING_MS = 8000;
// HCI/AVRCP commands issued in the same loop as "A2DP audio started" race
// Bluedroid's HCI filter (filter_incoming_event) and reboot. Wait until SBC
// is past the sniff→active transition.
static constexpr uint32_t AVRCP_AFTER_AUDIO_MS = 1000;
// Window after a watchdog-reported pause in which a link loss still counts as streaming.
static constexpr uint32_t RECENT_STALL_WINDOW_MS = 10000;

// Defined in a2dp_second.cpp: true when its silence watchdog reported a pause within window_ms.
extern "C" bool a2dp_second_recent_stall(uint32_t window_ms);
static constexpr uint32_t COEX_AFTER_AUDIO_MS = 250;

static void format_bda_(const esp_bd_addr_t bda, char *buf, size_t len) {
  snprintf(buf, len, "%02X:%02X:%02X:%02X:%02X:%02X", bda[0], bda[1], bda[2], bda[3], bda[4], bda[5]);
}

static uint16_t sbc_sample_rate_(uint8_t samp_freq) {
  if (samp_freq <= 3) {
    static constexpr uint16_t rates[] = {16000, 32000, 44100, 48000};
    return rates[samp_freq];
  }
  if (samp_freq & 0x80)
    return 16000;
  if (samp_freq & 0x40)
    return 32000;
  if (samp_freq & 0x20)
    return 44100;
  if (samp_freq & 0x10)
    return 48000;
  return 0;
}

static uint8_t sbc_channels_(uint8_t ch_mode) {
  return (ch_mode & 0x08) ? 1 : 2;
}

static const char *sbc_channel_mode_name_(uint8_t ch_mode) {
  if (ch_mode & 0x08)
    return "mono";
  if (ch_mode & 0x04)
    return "dual_channel";
  if (ch_mode & 0x02)
    return "stereo";
  if (ch_mode & 0x01)
    return "joint_stereo";
  return "unknown";
}

static uint8_t sbc_block_length_(uint8_t block_len) {
  if (block_len & 0x08)
    return 4;
  if (block_len & 0x04)
    return 8;
  if (block_len & 0x02)
    return 12;
  if (block_len & 0x01)
    return 16;
  return 0;
}

static uint8_t sbc_subbands_(uint8_t num_subbands) {
  if (num_subbands & 0x02)
    return 4;
  if (num_subbands & 0x01)
    return 8;
  return 0;
}

static const char *sbc_allocation_name_(uint8_t alloc_mthd) {
  if (alloc_mthd & 0x02)
    return "snr";
  if (alloc_mthd & 0x01)
    return "loudness";
  return "unknown";
}

static uint32_t sbc_bitrate_(uint16_t sample_rate, uint8_t channels, uint8_t channel_mode, uint8_t blocks,
                             uint8_t subbands, uint8_t bitpool) {
  if (sample_rate == 0 || channels == 0 || blocks == 0 || subbands == 0 || bitpool == 0)
    return 0;
  uint16_t frame_bits = 32 + 4 * subbands * channels;
  if (channel_mode & 0x01) {
    frame_bits += subbands + blocks * bitpool;
  } else if ((channel_mode & 0x08) || (channel_mode & 0x02)) {
    frame_bits += blocks * bitpool;
  } else {
    frame_bits += blocks * bitpool * channels;
  }
  uint32_t frame_len = 4 + ((frame_bits + 7) / 8);
  return (8 * frame_len * sample_rate) / (subbands * blocks);
}

// ---------------------------------------------------------------------------
// ESP-IDF static callbacks
// ---------------------------------------------------------------------------

void A2DP::s_a2d_callback_(esp_a2d_cb_event_t event, esp_a2d_cb_param_t *param) {
  if (global_a2dp != nullptr)
    global_a2dp->handle_a2d_event_(event, param);
}

void A2DP::s_a2d_data_callback_(const uint8_t *data, uint32_t len) {
  if (global_a2dp != nullptr)
    global_a2dp->handle_audio_data_(data, len);
}

void A2DP::s_gap_callback_(esp_bt_gap_cb_event_t event, esp_bt_gap_cb_param_t *param) {
  if (global_a2dp != nullptr)
    global_a2dp->handle_gap_event_(event, param);
}

#ifdef USE_A2DP_AVRCP
void A2DP::s_avrc_tg_callback_(esp_avrc_tg_cb_event_t event, esp_avrc_tg_cb_param_t *param) {
  if (global_a2dp != nullptr)
    global_a2dp->handle_avrc_tg_event_(event, param);
}

void A2DP::s_avrc_ct_callback_(esp_avrc_ct_cb_event_t event, esp_avrc_ct_cb_param_t *param) {
  if (global_a2dp != nullptr)
    global_a2dp->handle_avrc_ct_event_(event, param);
}
#endif

// ---------------------------------------------------------------------------
// Component lifecycle
// ---------------------------------------------------------------------------

void A2DP::setup() {
  ESP_LOGCONFIG(TAG, "Setting up A2DP hub...");

  global_a2dp = this;

  this->event_queue_ = xQueueCreate(EVENT_QUEUE_LEN, sizeof(A2DPEventRecord));
  if (this->event_queue_ == nullptr) {
    ESP_LOGE(TAG, "Failed to create event queue");
    this->mark_failed();
    return;
  }

  auto pref = this->use_psram_ ? ring_buffer::RingBuffer::MemoryPreference::EXTERNAL_FIRST
                                : ring_buffer::RingBuffer::MemoryPreference::INTERNAL_FIRST;
  this->ring_buffer_ = ring_buffer::RingBuffer::create(this->ring_buffer_size_, pref);
  if (this->ring_buffer_ == nullptr) {
    ESP_LOGE(TAG, "Failed to allocate ring buffer (%u bytes)", (unsigned) this->ring_buffer_size_);
    this->mark_failed();
    return;
  }

  this->peer_pref_ = global_preferences->make_preference<SavedPeer>(A2DP_PEER_PREF_HASH, true);
  SavedPeer saved_peer{};
  if (this->peer_pref_.load(&saved_peer) && saved_peer.valid == 1) {
    memcpy(this->last_peer_bda_, saved_peer.bda, sizeof(this->last_peer_bda_));
    this->has_last_peer_ = true;
  }

  if (this->auto_start_) {
    this->enable();
  }
}

void A2DP::loop() {
  if (this->audio_suspend_requested_.exchange(false, std::memory_order_relaxed) && this->enabled_ &&
      this->connected_ && this->audio_streaming_) {
    esp_err_t ret = esp_a2d_media_ctrl(ESP_A2D_MEDIA_CTRL_SUSPEND);
    if (ret != ESP_OK)
      ESP_LOGW(TAG, "esp_a2d_media_ctrl(SUSPEND) failed: %s", esp_err_to_name(ret));
  }

  if (this->discoverable_ && this->discoverable_duration_ms_ > 0 &&
      (millis() - this->discoverable_started_at_) >= this->discoverable_duration_ms_) {
    this->stop_discovery_();
  }

  if (this->enabled_ && !this->connected_ && this->reconnect_at_ != 0 && millis() >= this->reconnect_at_) {
    this->reconnect_to_last_peer_();
  }

#ifdef USE_A2DP_AVRCP
  if (this->metadata_refresh_at_ != 0 && millis() >= this->metadata_refresh_at_) {
    this->metadata_refresh_at_ = 0;
    this->request_avrcp_metadata();
    this->request_avrcp_track_change_notification();
  }
#endif

#ifdef USE_SOFTWARE_COEXISTENCE
  if (this->coex_apply_at_ != 0 && millis() >= this->coex_apply_at_) {
    this->coex_apply_at_ = 0;
    this->set_coex_preference_(this->pending_coex_prefer_bt_);
  }
#endif

  if (this->diagnostics_enabled_ && (millis() - this->diag_last_log_at_) >= DIAGNOSTICS_LOG_INTERVAL_MS) {
    this->diag_last_log_at_ = millis();
    size_t fill = this->get_ring_buffer_fill();
    size_t hw = this->diag_fill_high_water_.load(std::memory_order_relaxed);
    size_t cap = this->ring_buffer_size_ > 0 ? this->ring_buffer_size_ : 1;
    ESP_LOGD(TAG,
             "diag: streaming=%s fill=%u/%u B (%u%%) hw=%u B rx=%llu KB dropped=%llu KB | "
             "heap_internal=%u B dma_largest=%u B psram=%u B",
             this->audio_streaming_ ? "yes" : "no", (unsigned) fill, (unsigned) this->ring_buffer_size_,
             (unsigned) ((fill * 100) / cap), (unsigned) hw,
             (unsigned long long) (this->diag_bytes_received_.load(std::memory_order_relaxed) / 1024),
             (unsigned long long) (this->diag_bytes_dropped_.load(std::memory_order_relaxed) / 1024),
             (unsigned) heap_caps_get_free_size(MALLOC_CAP_INTERNAL), dma_largest_free_(),
             (unsigned) heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
  }

  A2DPEventRecord ev;
  while (xQueueReceive(this->event_queue_, &ev, 0) == pdTRUE) {
    switch (ev.type) {
      case A2DPEvent::CONNECTED:
        if (!this->connected_) {
          this->connected_ = true;
          this->reconnect_at_ = 0;
          this->reconnect_attempts_ = 0;
          this->save_peer_(ev.remote_bda);
          if (!this->keep_discoverable_after_connect_)
            this->stop_discovery_();
          ESP_LOGI(TAG, "BT connected");
          this->connection_callback_.call(true);
          // Do not prefer BT / disable Wi-Fi PS here. That used to run because
          // prefer_bt_while_discoverable is false, and it killed the API/web
          // server as soon as a phone connected — before audio even started.
          // Coexistence is applied from AUDIO_STARTED (deferred).
          this->apply_wifi_pause_(true);
        }
        break;

      case A2DPEvent::DISCONNECTED:
        if (this->pending_deinit_) {
          this->connected_ = false;
          this->audio_streaming_ = false;
#ifdef USE_SOFTWARE_COEXISTENCE
          this->coex_apply_at_ = 0;
#endif
#ifdef USE_A2DP_AVRCP
          this->metadata_refresh_at_ = 0;
#endif
          this->connection_callback_.call(false);
          this->audio_state_callback_.call(false);
          break;
        }
        if (this->connected_) {
          bool was_streaming = this->audio_streaming_;
          // The silence watchdog in a2dp_second.cpp reports a paused phone after 5 s. Before it
          // existed, the phone's own AVDT suspend (5-10 s) decided that, so a link loss in that
          // window still counted as "streaming". Keep that behaviour for the reconnect decision.
          const bool recently_paused_by_watchdog = a2dp_second_recent_stall(RECENT_STALL_WINDOW_MS);
          this->connected_ = false;
          this->audio_streaming_ = false;
          this->audio_suspend_requested_.store(false, std::memory_order_relaxed);
          ESP_LOGI(TAG, "BT disconnected (reason=%s)",
                   ev.disc_rsn == ESP_A2D_DISC_RSN_ABNORMAL ? "abnormal" : "normal");
#ifdef USE_SOFTWARE_COEXISTENCE
          this->coex_apply_at_ = 0;
          if (this->software_coexistence_)
            this->set_coex_preference_(false);
#endif
#ifdef USE_A2DP_AVRCP
          this->metadata_refresh_at_ = 0;
#endif
          this->apply_wifi_pause_(false);
          this->connection_callback_.call(false);
          this->audio_state_callback_.call(false);
          // Proactively reconnect after an unexpected link loss (e.g. supervision
          // timeout during WiFi activity) instead of passively waiting for the
          // source. Remember whether audio was playing so it can be resumed.
          //
          // Gate on BOTH signals:
          //  - disc_rsn == ABNORMAL: the ESP-IDF/Bluedroid-reported reason. In
          //    practice this is NOT fully reliable — some phones (e.g. Nokia G60
          //    5G) trigger a Bluedroid-internal race when exiting sniff mode
          //    ("bta_dm_act no entry for connected service cbs") even on an
          //    explicit, graceful phone-initiated disconnect, which gets reported
          //    as ABNORMAL anyway.
          //  - was_streaming: audio was actually flowing when the link dropped.
          //    This is the one case the reconnect feature was built for
          //    (mid-playback WiFi-interference drop). A connection that was just
          //    sitting idle (ACL/AVRCP up, no SBC data) when it dropped is far
          //    more likely an explicit disconnect the phone/user wanted — do not
          //    fight that just because Bluedroid mislabels the reason.
          if (ev.disc_rsn == ESP_A2D_DISC_RSN_ABNORMAL && (was_streaming || recently_paused_by_watchdog) &&
              this->enabled_ && this->auto_reconnect_ && this->has_last_peer_) {
            // Only resume playback if audio was really flowing, not merely paused a moment ago.
            this->resume_playback_on_reconnect_ = was_streaming;
            this->reconnect_attempts_ = 0;
            this->reconnect_at_ = millis() + RECONNECT_INITIAL_DELAY_MS;
            ESP_LOGI(TAG, "Will attempt to reconnect to last source");
          } else if (this->enabled_ && this->auto_reconnect_ && this->has_last_peer_) {
            ESP_LOGI(TAG, "Disconnected while idle or gracefully — not auto-reconnecting");
          }
          this->start_discovery_();
        }
        break;

      case A2DPEvent::AUDIO_STARTED:
        if (!this->audio_streaming_) {
          this->audio_streaming_ = true;
          // Playback resumed (either the source restarted on its own or via the
          // AVRCP PLAY we sent on reconnect) — no further resume action needed.
          this->resume_playback_on_reconnect_ = false;
          ESP_LOGI(TAG, "A2DP audio started (heap_internal=%u B dma_largest=%u B psram=%u B)",
                   (unsigned) heap_caps_get_free_size(MALLOC_CAP_INTERNAL), dma_largest_free_(),
                   (unsigned) heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
#ifdef USE_SOFTWARE_COEXISTENCE
          if (this->software_coexistence_ && this->prefer_bt_while_streaming_) {
            this->pending_coex_prefer_bt_ = true;
            this->coex_apply_at_ = millis() + COEX_AFTER_AUDIO_MS;
          }
#endif
#ifdef USE_A2DP_AVRCP
          this->metadata_refresh_at_ = millis() + AVRCP_AFTER_AUDIO_MS;
#endif
          this->audio_state_callback_.call(true);
        }
        break;

      case A2DPEvent::AUDIO_STOPPED:
        if (this->audio_streaming_) {
          this->audio_streaming_ = false;
          this->audio_suspend_requested_.store(false, std::memory_order_relaxed);
          ESP_LOGI(TAG, "A2DP audio stopped");
#ifdef USE_SOFTWARE_COEXISTENCE
          this->coex_apply_at_ = 0;
          if (this->software_coexistence_ && this->prefer_bt_while_streaming_)
            this->set_coex_preference_(false);
#endif
#ifdef USE_A2DP_AVRCP
          this->metadata_refresh_at_ = 0;
#endif
          this->audio_state_callback_.call(false);
        }
        break;

      case A2DPEvent::AUDIO_CFG_UPDATED:
        ESP_LOGI(TAG,
                 "A2DP audio config: SBC, %u Hz, %u-bit, %u ch, %s, %u blocks, %u subbands, %s, bitpool %u-%u, "
                 "estimated max bitrate %u bps",
                 (unsigned) ev.sample_rate, (unsigned) ev.bits_per_sample, (unsigned) ev.channels,
                 sbc_channel_mode_name_(ev.channel_mode), (unsigned) ev.block_length, (unsigned) ev.subbands,
                 sbc_allocation_name_(ev.allocation_method), (unsigned) ev.min_bitpool, (unsigned) ev.max_bitpool,
                 (unsigned) ev.bitrate);
        this->audio_cfg_callback_.call(ev.sample_rate, ev.channels, ev.bitrate, ev.bits_per_sample);
        break;

      case A2DPEvent::EXTRA_ACL:
        if (this->connected_ && memcmp(ev.remote_bda, this->last_peer_bda_, sizeof(esp_bd_addr_t)) != 0) {
          char extra[18];
          char current[18];
          format_bda_(ev.remote_bda, extra, sizeof(extra));
          format_bda_(this->last_peer_bda_, current, sizeof(current));
          // A second stream slot (a2dp_second.cpp) accepts this device. Whichever device plays owns
          // the speaker; the other one is asked to pause.
          if (this->peer_name_[0] != '\0') {
            ESP_LOGI(TAG, "Second Bluetooth device %s linked while %s (%s) is connected. It can connect too; "
                          "the device that plays owns the speaker.",
                     extra, this->peer_name_, current);
          } else {
            ESP_LOGI(TAG, "Second Bluetooth device %s linked while %s is connected. It can connect too; "
                          "the device that plays owns the speaker.",
                     extra, current);
          }
        }
        break;

      case A2DPEvent::PEER_NAME_UPDATED:
        strncpy(this->peer_name_, ev.peer_name, sizeof(this->peer_name_) - 1);
        this->peer_name_[sizeof(this->peer_name_) - 1] = '\0';
        ESP_LOGI(TAG, "BT peer name: %s", this->peer_name_);
        this->peer_name_callback_.call(this->peer_name_);
        break;

#ifdef USE_A2DP_AVRCP
      case A2DPEvent::AVRCP_VOLUME_CHANGED:
        this->avrcp_volume_ = ev.volume;
        ESP_LOGI(TAG, "Phone set volume %u/127", ev.volume);
        this->avrcp_volume_callback_.call(ev.volume);
        break;

      case A2DPEvent::AVRCP_CT_CONNECTED:
        this->avrcp_ct_connected_ = true;
        ESP_LOGD(TAG, "AVRCP CT connected");
        this->avrcp_ct_state_callback_.call(true);
        this->metadata_refresh_at_ = millis() + AVRCP_AFTER_AUDIO_MS;
        if (this->resume_playback_on_reconnect_ && !this->audio_streaming_) {
          ESP_LOGI(TAG, "Resuming playback after reconnect");
          this->send_avrc_passthrough(ESP_AVRC_PT_CMD_PLAY);
        }
        this->resume_playback_on_reconnect_ = false;
        break;

      case A2DPEvent::AVRCP_CT_DISCONNECTED:
        this->avrcp_ct_connected_ = false;
        ESP_LOGD(TAG, "AVRCP CT disconnected");
        this->avrcp_ct_state_callback_.call(false);
        break;

      case A2DPEvent::AVRCP_METADATA_UPDATED:
        this->avrcp_metadata_callback_.call(ev.metadata_attr, ev.metadata);
        break;

      case A2DPEvent::AVRCP_TRACK_CHANGED:
        this->avrcp_track_change_callback_.call();
        this->metadata_refresh_at_ = millis() + 500;
        this->request_avrcp_track_change_notification();
        break;
#endif

      default:
        break;
    }
  }

  if (this->pending_deinit_) {
    const unsigned acl_links = this->active_acl_links_.load(std::memory_order_relaxed);
    if (!this->connected_ && acl_links == 0) {
      this->finish_disable_();
    } else if (this->deinit_deadline_ != 0 && static_cast<int32_t>(millis() - this->deinit_deadline_) >= 0) {
      ESP_LOGW(TAG, "BT disconnect still pending (%u ACL links); waiting to shut down Bluedroid", acl_links);
      this->deinit_deadline_ = 0;
    }
  }
}

void A2DP::dump_config() {
  ESP_LOGCONFIG(TAG, "A2DP Hub:");
  ESP_LOGCONFIG(TAG, "  Device Name:   %s", this->device_name_);
  ESP_LOGCONFIG(TAG, "  Ring Buffer:   %u bytes (%s)", (unsigned) this->ring_buffer_size_,
                this->use_psram_ ? "PSRAM" : "internal");
  ESP_LOGCONFIG(TAG, "  Auto Start:    %s", this->auto_start_ ? "yes" : "no");
  ESP_LOGCONFIG(TAG, "  Reconnect:     %s", this->auto_reconnect_ ? "yes" : "no");
  ESP_LOGCONFIG(TAG, "  Preferred PCM: %u-bit", (unsigned) this->preferred_bits_per_sample_);
  ESP_LOGCONFIG(TAG, "  Diagnostics:   %s", this->diagnostics_enabled_ ? "enabled" : "disabled");
#ifdef USE_SOFTWARE_COEXISTENCE
  if (this->software_coexistence_) {
    ESP_LOGCONFIG(TAG, "  Coexistence:   software");
    ESP_LOGCONFIG(TAG, "    Prefer BT while streaming:     %s",
                  this->prefer_bt_while_streaming_ ? "yes" : "no");
    ESP_LOGCONFIG(TAG, "    Prefer BT while discoverable:  %s",
                  this->prefer_bt_while_discoverable_ ? "yes" : "no");
    ESP_LOGCONFIG(TAG, "    Pause WiFi sources on connect: %s",
                  this->pause_wifi_sources_on_connect_ ? "yes" : "no");
  }
#endif
}

// ---------------------------------------------------------------------------
// Control: enable / disable
// ---------------------------------------------------------------------------

void A2DP::enable() {
  if (this->enabled_) {
    ESP_LOGD(TAG, "enable() called but already enabled");
    return;
  }
  if (this->pending_deinit_) {
    this->pending_deinit_ = false;
    this->deinit_deadline_ = 0;
    ESP_LOGI(TAG, "A2DP enable: cancelling pending BT teardown");
  } else if (!this->init_bt_()) {
    ESP_LOGE(TAG, "BT init failed");
    return;
  }
  this->enabled_ = true;
  ESP_LOGI(TAG, "A2DP hub enabled");
  if (!this->connected_ && this->auto_reconnect_ && this->has_last_peer_) {
    this->reconnect_attempts_ = 0;
    this->reconnect_at_ = millis() + RECONNECT_INITIAL_DELAY_MS;
  }
  if (!this->connected_ || this->keep_discoverable_after_connect_) {
    this->start_discovery_();
  } else {
    esp_bt_gap_set_scan_mode(ESP_BT_CONNECTABLE, ESP_BT_NON_DISCOVERABLE);
  }
#ifdef USE_SOFTWARE_COEXISTENCE
  if (this->software_coexistence_ && this->prefer_bt_while_discoverable_ && this->discoverable_)
    this->set_coex_preference_(true);
#endif
  this->apply_wifi_pause_(this->connected_);
}

void A2DP::disable() {
  if (!this->enabled_) {
    ESP_LOGD(TAG, "disable() called but already disabled");
    return;
  }
  this->enabled_ = false;
  this->reconnect_at_ = 0;
  this->reconnect_attempts_ = 0;
  this->resume_playback_on_reconnect_ = false;
  this->discoverable_ = false;
  const esp_err_t scan_result = esp_bt_gap_set_scan_mode(ESP_BT_NON_CONNECTABLE, ESP_BT_NON_DISCOVERABLE);
  if (scan_result != ESP_OK)
    ESP_LOGW(TAG, "Setting BT non-connectable failed: %s", esp_err_to_name(scan_result));
#ifdef USE_SOFTWARE_COEXISTENCE
  this->coex_apply_at_ = 0;
  if (this->software_coexistence_)
    this->set_coex_preference_(false);
#endif
#ifdef USE_A2DP_AVRCP
  this->metadata_refresh_at_ = 0;
#endif
  this->apply_wifi_pause_(false);

  // The A2DP disconnect event can precede ACL disconnect by several seconds.
  // Keep the loop running until both layers are down before disabling Bluedroid.
  this->pending_deinit_ = true;
  this->deinit_deadline_ = millis() + BT_DISCONNECT_WARNING_MS;
  if (this->connected_) {
    ESP_LOGI(TAG, "A2DP disable: disconnecting before stack teardown");
    esp_err_t ret = esp_a2d_sink_disconnect(this->last_peer_bda_);
    if (ret != ESP_OK)
      ESP_LOGW(TAG, "esp_a2d_sink_disconnect failed: %s", esp_err_to_name(ret));
  }
}

void A2DP::finish_disable_() {
  this->pending_deinit_ = false;
  this->deinit_deadline_ = 0;
  this->deinit_bt_();
  if (this->ring_buffer_ != nullptr)
    this->ring_buffer_->reset();
  ESP_LOGI(TAG, "A2DP hub disabled");
}

void A2DP::disconnect(bool restart_discovery_after) {
  if (!this->enabled_) {
    ESP_LOGD(TAG, "disconnect() called but A2DP not enabled");
    return;
  }
  if (!this->connected_) {
    ESP_LOGD(TAG, "disconnect() called but not connected");
    return;
  }
  ESP_LOGI(TAG, "A2DP disconnect requested");
  esp_err_t ret = esp_a2d_sink_disconnect(this->last_peer_bda_);
  if (ret != ESP_OK)
    ESP_LOGW(TAG, "esp_a2d_sink_disconnect failed: %s", esp_err_to_name(ret));

  // Don't wait for the (async) ESP_A2D_CONNECTION_STATE_EVT DISCONNECTED event —
  // callers such as disable() may tear down the whole BT stack right after this
  // call returns, so update local state and notify subscribers synchronously.
  // The real event, if/when it arrives, finds connected_ already false and is a
  // no-op.
  this->resume_playback_on_reconnect_ = false;
  this->reconnect_at_ = 0;
  this->reconnect_attempts_ = 0;
  this->connected_ = false;
  this->audio_streaming_ = false;
  this->audio_suspend_requested_.store(false, std::memory_order_relaxed);
#ifdef USE_SOFTWARE_COEXISTENCE
  if (this->software_coexistence_)
    this->set_coex_preference_(false);
#endif
  this->connection_callback_.call(false);
  this->audio_state_callback_.call(false);
  if (restart_discovery_after)
    this->start_discovery_();
}

void A2DP::restart_discovery() {
  if (!this->enabled_) {
    ESP_LOGW(TAG, "restart_discovery() called but BT not enabled — calling enable()");
    this->enable();
    return;
  }
  if (this->connected_) {
    ESP_LOGD(TAG, "restart_discovery() called but device is connected — ignoring");
    return;
  }
  this->start_discovery_();
}

void A2DP::request_audio_suspend() {
  this->audio_suspend_requested_.store(true, std::memory_order_relaxed);
}

// ---------------------------------------------------------------------------
// BT stack init / deinit
// ---------------------------------------------------------------------------

bool A2DP::init_bt_() {
  esp_err_t ret;

  if (esp_bt_controller_get_status() == ESP_BT_CONTROLLER_STATUS_IDLE) {
    esp_bt_controller_config_t cfg = BT_CONTROLLER_INIT_CONFIG_DEFAULT();
    ret = esp_bt_controller_init(&cfg);
    if (ret != ESP_OK) {
      ESP_LOGE(TAG, "esp_bt_controller_init failed: %s", esp_err_to_name(ret));
      return false;
    }
  }

  if (esp_bt_controller_get_status() == ESP_BT_CONTROLLER_STATUS_INITED) {
#ifdef USE_A2DP_BTDM
    ret = esp_bt_controller_enable(ESP_BT_MODE_BTDM);
#else
    // Classic-only: do not enable the BLE controller or host APIs.
    ret = esp_bt_controller_enable(ESP_BT_MODE_CLASSIC_BT);
#endif
    if (ret != ESP_OK) {
      ESP_LOGE(TAG, "esp_bt_controller_enable failed: %s", esp_err_to_name(ret));
      return false;
    }
  }

  if (esp_bluedroid_get_status() == ESP_BLUEDROID_STATUS_UNINITIALIZED) {
    ret = esp_bluedroid_init();
    if (ret != ESP_OK) {
      ESP_LOGE(TAG, "esp_bluedroid_init failed: %s", esp_err_to_name(ret));
      return false;
    }
  }

  if (esp_bluedroid_get_status() == ESP_BLUEDROID_STATUS_INITIALIZED) {
    ret = esp_bluedroid_enable();
    if (ret != ESP_OK) {
      ESP_LOGE(TAG, "esp_bluedroid_enable failed: %s", esp_err_to_name(ret));
      return false;
    }
  }

  ret = esp_bt_gap_register_callback(s_gap_callback_);
  if (ret != ESP_OK) {
    ESP_LOGE(TAG, "esp_bt_gap_register_callback failed: %s", esp_err_to_name(ret));
    return false;
  }
  ret = esp_bt_gap_set_device_name(this->device_name_);
  if (ret != ESP_OK) {
    ESP_LOGE(TAG, "esp_bt_gap_set_device_name failed: %s", esp_err_to_name(ret));
    return false;
  }
  if (this->pairing_pin_len_ > 0) {
    ESP_LOGI(TAG, "Setting fixed pairing PIN: %s", this->pairing_pin_);
    esp_bt_pin_type_t pin_type = ESP_BT_PIN_TYPE_FIXED;
    esp_bt_gap_set_pin(pin_type, this->pairing_pin_len_, reinterpret_cast<uint8_t *>(this->pairing_pin_));
  }

#ifdef USE_A2DP_AVRCP
  esp_avrc_ct_register_callback(s_avrc_ct_callback_);
  ret = esp_avrc_ct_init();
  if (ret != ESP_OK) {
    ESP_LOGW(TAG, "esp_avrc_ct_init failed: %s (CT transport control unavailable)", esp_err_to_name(ret));
  }

  esp_avrc_tg_register_callback(s_avrc_tg_callback_);
  ret = esp_avrc_tg_init();
  if (ret != ESP_OK) {
    ESP_LOGE(TAG, "esp_avrc_tg_init failed: %s", esp_err_to_name(ret));
    return false;
  }
  // Without this the phone keeps its own volume and only scales the audio
  // inside the speaker's master volume. Skip it unless sync_volume is set.
  if (this->sync_avrcp_volume_) {
    esp_avrc_rn_evt_cap_mask_t evt_set{};
    esp_avrc_rn_evt_bit_mask_operation(ESP_AVRC_BIT_MASK_OP_SET, &evt_set, ESP_AVRC_RN_VOLUME_CHANGE);
    ret = esp_avrc_tg_set_rn_evt_cap(&evt_set);
    if (ret != ESP_OK)
      ESP_LOGW(TAG, "esp_avrc_tg_set_rn_evt_cap failed: %s", esp_err_to_name(ret));
    else
      ESP_LOGI(TAG, "AVRCP absolute volume advertised");
  }
#endif

  esp_a2d_register_callback(s_a2d_callback_);

  ret = esp_a2d_sink_init();
  if (ret != ESP_OK) {
    ESP_LOGE(TAG, "esp_a2d_sink_init failed: %s", esp_err_to_name(ret));
    return false;
  }

  esp_a2d_sink_register_data_callback(s_a2d_data_callback_);

  // Android sends volume commands only to an Audio/Video device (headphones, loudspeaker, hi-fi).
  // The stack default is unclassified, so the phone keeps the volume itself and sends nothing.
  // Profiles overwrite an earlier value, so this runs after they are initialized.
  // Minor 0x05 is the Bluetooth assigned number for a loudspeaker.
  esp_bt_cod_t cod{};
  cod.major = ESP_BT_COD_MAJOR_DEV_AV;
  cod.minor = 0x05;
  cod.service = ESP_BT_COD_SRVC_AUDIO | ESP_BT_COD_SRVC_RENDERING;
  ret = esp_bt_gap_set_cod(cod, ESP_BT_INIT_COD);
  if (ret != ESP_OK)
    ESP_LOGW(TAG, "esp_bt_gap_set_cod failed: %s", esp_err_to_name(ret));
  else
    ESP_LOGI(TAG, "Bluetooth class set to loudspeaker");

  return true;
}

void A2DP::deinit_bt_() {
  this->discoverable_ = false;
  esp_bt_gap_set_scan_mode(ESP_BT_NON_CONNECTABLE, ESP_BT_NON_DISCOVERABLE);

#ifdef USE_A2DP_AVRCP
  esp_avrc_ct_deinit();
  esp_avrc_tg_deinit();
  this->avrcp_ct_connected_ = false;
#endif
  esp_a2d_sink_deinit();

  esp_bluedroid_disable();
  esp_bluedroid_deinit();
  esp_bt_controller_disable();
  esp_bt_controller_deinit();
}

// ---------------------------------------------------------------------------
// Discovery helpers
// ---------------------------------------------------------------------------

void A2DP::start_discovery_() {
  esp_err_t ret = esp_bt_gap_set_scan_mode(ESP_BT_CONNECTABLE, ESP_BT_GENERAL_DISCOVERABLE);
  if (ret != ESP_OK) {
    ESP_LOGE(TAG, "esp_bt_gap_set_scan_mode(discoverable) failed: %s", esp_err_to_name(ret));
    return;
  }
  this->discoverable_ = true;
  this->discoverable_started_at_ = millis();
  if (this->discoverable_duration_ms_ > 0) {
    ESP_LOGI(TAG, "BT discoverable for %u ms", (unsigned) this->discoverable_duration_ms_);
  } else {
    ESP_LOGI(TAG, "BT discoverable (indefinite)");
  }
}

void A2DP::stop_discovery_() {
  if (!this->discoverable_)
    return;
  esp_bt_gap_set_scan_mode(ESP_BT_CONNECTABLE, ESP_BT_NON_DISCOVERABLE);
  this->discoverable_ = false;
  ESP_LOGI(TAG, "BT discovery stopped");
}

void A2DP::reconnect_to_last_peer_() {
  this->reconnect_at_ = 0;
  this->reconnect_attempts_++;
  char bda[18];
  format_bda_(this->last_peer_bda_, bda, sizeof(bda));
  esp_err_t ret = esp_a2d_sink_connect(this->last_peer_bda_);
  if (ret != ESP_OK) {
    ESP_LOGW(TAG, "Reconnect to %s failed to start: %s", bda, esp_err_to_name(ret));
  } else {
    ESP_LOGI(TAG, "Reconnect to last A2DP source requested: %s (attempt %u/%u)", bda,
             (unsigned) this->reconnect_attempts_, (unsigned) RECONNECT_MAX_ATTEMPTS);
  }
  // Schedule another attempt while retries remain. A successful CONNECTED event
  // cancels this by clearing reconnect_at_ and resetting the attempt counter, so
  // this only keeps firing until the link is actually restored (or attempts run out).
  if (this->reconnect_attempts_ < RECONNECT_MAX_ATTEMPTS) {
    this->reconnect_at_ = millis() + RECONNECT_RETRY_DELAY_MS;
  } else if (ret != ESP_OK) {
    ESP_LOGW(TAG, "Giving up reconnect after %u attempts", (unsigned) this->reconnect_attempts_);
  }
}

void A2DP::save_peer_(const esp_bd_addr_t remote_bda) {
  memcpy(this->last_peer_bda_, remote_bda, sizeof(this->last_peer_bda_));
  this->has_last_peer_ = true;
  SavedPeer saved_peer{};
  saved_peer.valid = 1;
  memcpy(saved_peer.bda, remote_bda, sizeof(saved_peer.bda));
  if (this->peer_pref_.save(&saved_peer)) {
    global_preferences->sync();
  }
}

// ---------------------------------------------------------------------------
// WiFi/BT coexistence
// ---------------------------------------------------------------------------

void A2DP::set_coex_preference_(bool prefer_bt) {
#ifdef USE_SOFTWARE_COEXISTENCE
#ifdef HAS_COEX_API
  // IDF 5.1+ renamed esp_coex_preference_t -> esp_coex_prefer_t and deprecated
  // esp_coex_preference_set in favour of A2DP/BLE scenario status bits.
  esp_err_t ret;
#if defined(ESP_COEX_BT_ST_A2DP_STREAMING)
  if (prefer_bt) {
    (void) esp_coex_status_bit_clear(ESP_COEX_ST_TYPE_BT, ESP_COEX_BT_ST_A2DP_PAUSED);
    ret = esp_coex_status_bit_set(ESP_COEX_ST_TYPE_BT, ESP_COEX_BT_ST_A2DP_STREAMING);
  } else {
    (void) esp_coex_status_bit_clear(ESP_COEX_ST_TYPE_BT, ESP_COEX_BT_ST_A2DP_STREAMING);
    ret = esp_coex_status_bit_set(ESP_COEX_ST_TYPE_BT, ESP_COEX_BT_ST_A2DP_PAUSED);
  }
  if (ret != ESP_OK) {
    ESP_LOGW(TAG, "esp_coex_status_bit_set failed: %s", esp_err_to_name(ret));
  }
#else
  ret = esp_coex_preference_set(prefer_bt ? ESP_COEX_PREFER_BT : ESP_COEX_PREFER_WIFI);
  if (ret != ESP_OK) {
    ESP_LOGW(TAG, "esp_coex_preference_set failed: %s", esp_err_to_name(ret));
  }
#endif
#endif
  // Wi-Fi modem-sleep parks the shared 2.4 GHz radio and starves A2DP. Disable it
  // while BT is prioritised, then restore the previous power-save mode.
  if (prefer_bt) {
    if (!this->wifi_ps_saved_) {
      if (esp_wifi_get_ps(&this->saved_wifi_ps_) == ESP_OK)
        this->wifi_ps_saved_ = true;
    }
    if (this->saved_wifi_ps_ != WIFI_PS_NONE) {
      esp_err_t ps_ret = esp_wifi_set_ps(WIFI_PS_NONE);
      if (ps_ret != ESP_OK && ps_ret != ESP_ERR_WIFI_NOT_INIT)
        ESP_LOGW(TAG, "esp_wifi_set_ps(NONE) failed: %s", esp_err_to_name(ps_ret));
    }
  } else if (this->wifi_ps_saved_) {
    esp_err_t ps_ret = esp_wifi_set_ps(this->saved_wifi_ps_);
    if (ps_ret != ESP_OK && ps_ret != ESP_ERR_WIFI_NOT_INIT)
      ESP_LOGW(TAG, "esp_wifi_set_ps(restore) failed: %s", esp_err_to_name(ps_ret));
    this->wifi_ps_saved_ = false;
  }
#else
  (void) prefer_bt;
#endif
}

void A2DP::apply_wifi_pause_(bool pause) {
#ifdef USE_A2DP_ROAMING_SUPPRESSION
  if (wifi::global_wifi_component != nullptr && pause != this->roaming_suppressed_) {
    this->roaming_suppressed_ = pause;
    if (pause) {
      wifi::global_wifi_component->request_roaming_suppression();
    } else {
      wifi::global_wifi_component->release_roaming_suppression();
    }
  }
#endif
#ifdef USE_A2DP_WIFI_PAUSE
  if (!this->pause_wifi_sources_on_connect_ || wifi::global_wifi_component == nullptr)
    return;
  if (pause == this->wifi_paused_)
    return;
  this->wifi_paused_ = pause;
#ifdef USE_WIFI_RUNTIME_POWER_SAVE
  if (pause) {
    wifi::global_wifi_component->release_high_performance();
  } else {
    wifi::global_wifi_component->request_high_performance();
  }
#endif
#else
  (void) pause;
#endif
}

// ---------------------------------------------------------------------------
// A2DP callback handler
// ---------------------------------------------------------------------------

void A2DP::handle_a2d_event_(esp_a2d_cb_event_t event, esp_a2d_cb_param_t *param) {
  A2DPEventRecord ev{};

  switch (event) {
    case ESP_A2D_CONNECTION_STATE_EVT: {
      auto state = param->conn_stat.state;
      if (state == ESP_A2D_CONNECTION_STATE_CONNECTED) {
        ev.type = A2DPEvent::CONNECTED;
        memcpy(ev.remote_bda, param->conn_stat.remote_bda, sizeof(ev.remote_bda));
        esp_bt_gap_read_remote_name(param->conn_stat.remote_bda);
        xQueueSend(this->event_queue_, &ev, 0);
      } else if (state == ESP_A2D_CONNECTION_STATE_DISCONNECTED) {
        ev.type = A2DPEvent::DISCONNECTED;
        ev.disc_rsn = param->conn_stat.disc_rsn;
        xQueueSend(this->event_queue_, &ev, 0);
      }
      break;
    }

    case ESP_A2D_AUDIO_STATE_EVT: {
      auto state = param->audio_stat.state;
      if (state == ESP_A2D_AUDIO_STATE_STARTED) {
        ev.type = A2DPEvent::AUDIO_STARTED;
      } else if (state == ESP_A2D_AUDIO_STATE_SUSPEND) {
        ev.type = A2DPEvent::AUDIO_STOPPED;
      } else {
        break;
      }
      xQueueSend(this->event_queue_, &ev, 0);
      break;
    }

    case ESP_A2D_AUDIO_CFG_EVT: {
      if (param->audio_cfg.mcc.type == ESP_A2D_MCT_SBC) {
        auto &sbc = param->audio_cfg.mcc.cie.sbc_info;
        ev.sample_rate = sbc_sample_rate_(sbc.samp_freq);
        ev.channels = sbc_channels_(sbc.ch_mode);
        ev.bits_per_sample = 16;
        ev.channel_mode = sbc.ch_mode;
        ev.block_length = sbc_block_length_(sbc.block_len);
        ev.subbands = sbc_subbands_(sbc.num_subbands);
        ev.allocation_method = sbc.alloc_mthd;
        ev.min_bitpool = sbc.min_bitpool;
        ev.max_bitpool = sbc.max_bitpool;
        ev.bitrate = sbc_bitrate_(ev.sample_rate, ev.channels, ev.channel_mode, ev.block_length, ev.subbands,
                                  ev.max_bitpool);
        ev.type = A2DPEvent::AUDIO_CFG_UPDATED;
        xQueueSend(this->event_queue_, &ev, 0);
      }
      break;
    }

    default:
      break;
  }
}

void A2DP::handle_audio_data_(const uint8_t *data, uint32_t len) {
  if (!this->audio_output_enabled_.load(std::memory_order_relaxed) || this->ring_buffer_ == nullptr)
    return;

  // Determine how much of this packet will be dropped due to overflow before
  // writing. RingBuffer::write() makes room by discarding the OLDEST queued PCM,
  // so a full buffer silently drops audio — track it so stutter is observable.
  if (this->diagnostics_enabled_) {
    size_t free_before = this->ring_buffer_->free();
    if (free_before < len)
      this->diag_bytes_dropped_.fetch_add(len - free_before, std::memory_order_relaxed);
    this->diag_bytes_received_.fetch_add(len, std::memory_order_relaxed);
  }

  this->ring_buffer_->write(data, len);

  if (this->diagnostics_enabled_) {
    size_t fill = this->ring_buffer_->available();
    // Monotonic high-water update (relaxed CAS loop; contention here is negligible).
    size_t hw = this->diag_fill_high_water_.load(std::memory_order_relaxed);
    while (fill > hw &&
           !this->diag_fill_high_water_.compare_exchange_weak(hw, fill, std::memory_order_relaxed)) {
    }
  }
}

void A2DP::handle_gap_event_(esp_bt_gap_cb_event_t event, esp_bt_gap_cb_param_t *param) {
  if (event == ESP_BT_GAP_READ_REMOTE_NAME_EVT && param->read_rmt_name.stat == ESP_BT_STATUS_SUCCESS) {
    A2DPEventRecord ev{};
    ev.type = A2DPEvent::PEER_NAME_UPDATED;
    strncpy(ev.peer_name, reinterpret_cast<const char *>(param->read_rmt_name.rmt_name),
            sizeof(ev.peer_name) - 1);
    ev.peer_name[sizeof(ev.peer_name) - 1] = '\0';
    xQueueSend(this->event_queue_, &ev, 0);
  } else if (event == ESP_BT_GAP_ACL_CONN_CMPL_STAT_EVT &&
             param->acl_conn_cmpl_stat.stat == ESP_BT_STATUS_SUCCESS) {
    this->active_acl_links_.fetch_add(1, std::memory_order_relaxed);
    A2DPEventRecord ev{};
    ev.type = A2DPEvent::EXTRA_ACL;
    memcpy(ev.remote_bda, param->acl_conn_cmpl_stat.bda, sizeof(ev.remote_bda));
    xQueueSend(this->event_queue_, &ev, 0);
  } else if (event == ESP_BT_GAP_ACL_DISCONN_CMPL_STAT_EVT) {
    // Both ACL events run in the GAP callback task. Only this task updates the count.
    if (this->active_acl_links_.load(std::memory_order_relaxed) != 0)
      this->active_acl_links_.fetch_sub(1, std::memory_order_relaxed);
  } else if (event == ESP_BT_GAP_PIN_REQ_EVT) {
    if (this->pairing_pin_len_ > 0) {
      char bda[18];
      format_bda_(param->pin_req.bda, bda, sizeof(bda));
      ESP_LOGI(TAG, "PIN request from %s, replying with fixed PIN: %s", bda, this->pairing_pin_);
      esp_bt_pin_code_t pin_code{};
      memcpy(pin_code, this->pairing_pin_, this->pairing_pin_len_);
      esp_bt_gap_pin_reply(param->pin_req.bda, true, this->pairing_pin_len_, pin_code);
    } else {
      ESP_LOGW(TAG, "PIN request received but no pairing_pin configured");
    }
  }
}

#ifdef USE_A2DP_AVRCP
void A2DP::set_avrcp_volume(uint8_t volume) {
  if (volume > 127)
    volume = 127;
  if (volume == this->avrcp_volume_)
    return;
  // Phones quantize the volume (about 15 steps) and the speaker volume may be rounded to whole percent elsewhere.
  // Small differences would otherwise bounce between both sides.
  const int diff = volume > this->avrcp_volume_ ? volume - this->avrcp_volume_ : this->avrcp_volume_ - volume;
  if (diff < AVRCP_VOLUME_DEADBAND && volume != 0 && volume != 127)
    return;
  this->avrcp_volume_ = volume;
  // The stack drops a CHANGED answer unless the phone has an open volume registration.
  if (!this->avrcp_volume_registered_)
    return;
  this->avrcp_volume_registered_ = false;
  ESP_LOGI(TAG, "Reporting speaker volume %u/127 to the phone", volume);
  esp_avrc_rn_param_t rn_param;
  rn_param.volume = volume;
  esp_avrc_tg_send_rn_rsp(ESP_AVRC_RN_VOLUME_CHANGE, ESP_AVRC_RN_RSP_CHANGED, &rn_param);
}

void A2DP::handle_avrc_tg_event_(esp_avrc_tg_cb_event_t event, esp_avrc_tg_cb_param_t *param) {
  switch (event) {
    case ESP_AVRC_TG_SET_ABSOLUTE_VOLUME_CMD_EVT: {
      uint8_t vol = param->set_abs_vol.volume;
      A2DPEventRecord ev{};
      ev.type = A2DPEvent::AVRCP_VOLUME_CHANGED;
      ev.volume = vol;
      xQueueSend(this->event_queue_, &ev, 0);
      break;
    }
    case ESP_AVRC_TG_REGISTER_NOTIFICATION_EVT: {
      if (param->reg_ntf.event_id == ESP_AVRC_RN_VOLUME_CHANGE) {
        if (this->avrcp_volume_source_ != nullptr)
          this->avrcp_volume_ = this->avrcp_volume_source_(this->avrcp_volume_source_ctx_);
        this->avrcp_volume_registered_ = true;
        ESP_LOGI(TAG, "Phone registered for volume changes; current volume %u/127", this->avrcp_volume_);
        esp_avrc_rn_param_t rn_param;
        rn_param.volume = this->avrcp_volume_;
        esp_avrc_tg_send_rn_rsp(ESP_AVRC_RN_VOLUME_CHANGE, ESP_AVRC_RN_RSP_INTERIM, &rn_param);
      }
      break;
    }
    default:
      break;
  }
}

void A2DP::handle_avrc_ct_event_(esp_avrc_ct_cb_event_t event, esp_avrc_ct_cb_param_t *param) {
  switch (event) {
    case ESP_AVRC_CT_CONNECTION_STATE_EVT: {
      A2DPEventRecord ev{};
      ev.type = param->conn_stat.connected ? A2DPEvent::AVRCP_CT_CONNECTED : A2DPEvent::AVRCP_CT_DISCONNECTED;
      xQueueSend(this->event_queue_, &ev, 0);
      break;
    }
    case ESP_AVRC_CT_METADATA_RSP_EVT: {
      A2DPEventRecord ev{};
      ev.type = A2DPEvent::AVRCP_METADATA_UPDATED;
      ev.metadata_attr = param->meta_rsp.attr_id;
      size_t len = 0;
      if (param->meta_rsp.attr_text != nullptr && param->meta_rsp.attr_length > 0) {
        len = std::min<size_t>(param->meta_rsp.attr_length, sizeof(ev.metadata) - 1);
        memcpy(ev.metadata, param->meta_rsp.attr_text, len);
      }
      ev.metadata[len] = '\0';
      xQueueSend(this->event_queue_, &ev, 0);
      break;
    }
    case ESP_AVRC_CT_CHANGE_NOTIFY_EVT: {
      if (param->change_ntf.event_id == ESP_AVRC_RN_TRACK_CHANGE) {
        A2DPEventRecord ev{};
        ev.type = A2DPEvent::AVRCP_TRACK_CHANGED;
        xQueueSend(this->event_queue_, &ev, 0);
      }
      break;
    }
    default:
      break;
  }
}
#endif

}  // namespace esphome::a2dp

#endif  // USE_ESP32 && USE_A2DP
